#include "Limiter.h"
#include <cmath>

namespace Limiter
{
    namespace
    {
        // A gain this close to 1 (in nepers: about 1e-8 dB) has recovered.
        constexpr double kRecovered = 1.0e-9;

        // index, already below 2 x capacity, brought back into the ring - no division per sample.
        inline int wrap(int index, int capacity) noexcept
        {
            return index >= capacity ? index - capacity : index;
        }
    }

    int lookaheadSamples(double lookaheadMs, double sampleRate) noexcept
    {
        return juce::jmax(0, juce::roundToInt(juce::jlimit(0.0, (double) kMaxLookaheadMs, lookaheadMs) * 0.001 * sampleRate));
    }

    juce::String decibelText(double db)
    {
        const double rounded = std::round(db * 10.0) / 10.0;
        if (juce::exactlyEqual(rounded, 0.0))
            return "0.0 dB";
        return (rounded > 0.0 ? "+" : "") + juce::String(rounded, 1) + " dB";
    }

    juce::String millisecondText(double ms)
    {
        if (ms >= 999.5)
            return juce::String(ms / 1000.0, 2) + " s";
        if (ms >= 99.95)
            return juce::String(juce::roundToInt(ms)) + " ms";
        if (ms >= 9.995)
            return juce::String(ms, 1) + " ms";
        return juce::String(juce::jmax(0.0, ms), 2) + " ms";
    }

    double millisecondsFromText(const juce::String& text)
    {
        const auto t = text.trim().toLowerCase();
        const double value = t.getDoubleValue();
        const bool seconds = t.endsWith("s") && ! t.endsWith("ms");
        return seconds ? value * 1000.0 : value;
    }

    juce::String outputLevelText(double gain)
    {
        if (gain <= 0.0)
            return "-inf dB";
        return decibelText(20.0 * std::log10(gain));
    }

    double outputLevelFromText(const juce::String& text)
    {
        const auto t = text.trim().toLowerCase();
        if (t.startsWith("-inf"))
            return 0.0;
        return juce::jlimit(0.0, 1.0, (double) juce::Decibels::decibelsToGain((float) t.getDoubleValue()));
    }

    // ── Meters ────────────────────────────────────────────────────────────────

    void Meters::raise(std::atomic<float>& value, float candidate) noexcept
    {
        auto current = value.load(std::memory_order_relaxed);
        while (candidate > current && ! value.compare_exchange_weak(current, candidate, std::memory_order_relaxed)) {}
    }

    void Meters::lower(std::atomic<float>& value, float candidate) noexcept
    {
        auto current = value.load(std::memory_order_relaxed);
        while (candidate < current && ! value.compare_exchange_weak(current, candidate, std::memory_order_relaxed)) {}
    }

    void Meters::publish(float input, float minGain, float outputLeft, float outputRight, bool clipped) noexcept
    {
        raise(inputPeak, input);
        lower(gain, minGain);
        raise(leftPeak, outputLeft);
        raise(rightPeak, outputRight);
        if (clipped)
            clip.store(true, std::memory_order_relaxed);
    }

    Meters::Reading Meters::take() noexcept
    {
        Reading r;
        r.input       = inputPeak.exchange(0.0f, std::memory_order_relaxed);
        r.minGain     = gain.exchange(1.0f, std::memory_order_relaxed);
        r.outputLeft  = leftPeak.exchange(0.0f, std::memory_order_relaxed);
        r.outputRight = rightPeak.exchange(0.0f, std::memory_order_relaxed);
        return r;
    }

    // ── Engine ────────────────────────────────────────────────────────────────

    void Engine::prepare(double rate, const Params& params)
    {
        sampleRate = rate;

        const int maxLookahead = lookaheadSamples(kMaxLookaheadMs, rate);
        const int maxHold = juce::roundToInt(kMaxHoldMs * 0.001 * rate);

        delayCapacity = maxLookahead + 1;
        for (auto* buffer : { &drivenLeft, &drivenRight, &dryLeft, &dryRight })
            buffer->assign((size_t) delayCapacity, 0.0f);

        minCapacity = maxLookahead + maxHold + 2;
        minIndex.assign((size_t) minCapacity, 0);
        minValue.assign((size_t) minCapacity, 1.0);

        boxcarCapacity = maxLookahead + 1;
        boxcar.assign((size_t) boxcarCapacity, 0.0);

        drive.reset(rate, kGlideSeconds);
        output.reset(rate, kGlideSeconds);
        presence.reset(rate, kSwitchSeconds);

        lookahead = lookaheadSamples(params.lookaheadMs, rate);
        latency.store(lookahead, std::memory_order_relaxed);
        reset();
    }

    void Engine::clearGainState() noexcept
    {
        minHead = 0;
        minSize = 0;
        std::fill(boxcar.begin(), boxcar.end(), 0.0);
        boxcarWrite = 0;
        nonZero = 0;
        boxcarSum = 0.0;
        gain = 1.0;
        logGain = 0.0;
        lastTarget = 1.0;
        lastLogTarget = 0.0;
    }

    void Engine::reset() noexcept
    {
        for (auto* buffer : { &drivenLeft, &drivenRight, &dryLeft, &dryRight })
            std::fill(buffer->begin(), buffer->end(), 0.0f);
        delayWrite = 0;
        sampleIndex = 0;
        clamped = 0;
        clearGainState();
        jumpNext = true;
    }

    void Engine::updateTargets(const Params& params) noexcept
    {
        // A new lookahead moves the delay, which no fade can hide (it isn't automatable, user
        // decision 2026-12-08). The gain state is rebuilt from here; until the window has filled
        // again, the final clamp keeps the limit.
        if (const int newLookahead = lookaheadSamples(params.lookaheadMs, sampleRate); newLookahead != lookahead)
        {
            lookahead = newLookahead;
            latency.store(lookahead, std::memory_order_relaxed);
            clearGainState();
        }

        hold = juce::roundToInt(juce::jlimit(0.0f, kMaxHoldMs, params.holdMs) * 0.001 * sampleRate);
        releaseCoefficient = std::exp(-1.0 / (juce::jlimit(kMinReleaseMs, kMaxReleaseMs, params.releaseMs) * 0.001 * sampleRate));

        const float driveGain = juce::Decibels::decibelsToGain(juce::jlimit(kMinDriveDb, kMaxDriveDb, params.driveDb));
        const float outputGain = juce::jmax(0.0f, params.outputGain);
        onTarget = params.on;

        if (jumpNext)
        {
            drive.setCurrentAndTargetValue(driveGain);
            output.setCurrentAndTargetValue(outputGain);
            presence.setCurrentAndTargetValue(onTarget ? 1.0f : 0.0f);
            jumpNext = false;
        }
        else
        {
            drive.setTargetValue(driveGain);
            output.setTargetValue(outputGain);
            presence.setTargetValue(onTarget ? 1.0f : 0.0f);
        }
    }

    void Engine::process(float* left, float* right, int numSamples, const Params& params) noexcept
    {
        if (numSamples <= 0)
            return;

        updateTargets(params);

        const int window = lookahead + hold + 1;           // samples the minimum looks across
        const double boxcarLength = (double) (lookahead + 1);
        float inputPeak = 0.0f, outputLeft = 0.0f, outputRight = 0.0f;
        double lowestGain = 1.0;
        bool clipped = false;

        for (int i = 0; i < numSamples; ++i)
        {
            const float driveGain = drive.getNextValue();
            const float level = output.getNextValue();
            const float mix = presence.getNextValue();

            const float inLeft = left[i], inRight = right[i];
            const float drivenL = inLeft * driveGain, drivenR = inRight * driveGain;

            drivenLeft[(size_t) delayWrite] = drivenL;
            drivenRight[(size_t) delayWrite] = drivenR;
            dryLeft[(size_t) delayWrite] = inLeft;
            dryRight[(size_t) delayWrite] = inRight;

            inputPeak = juce::jmax(inputPeak, onTarget ? juce::jmax(std::abs(drivenL), std::abs(drivenR))
                                                       : juce::jmax(std::abs(inLeft), std::abs(inRight)));

            // The gain this sample needs, linked across the channels.
            const double peak = (double) juce::jmax(std::abs(drivenL), std::abs(drivenR));
            const double needed = peak > 1.0 ? 1.0 / peak : 1.0;

            // The deepest need in the window [now - lookahead - hold, now].
            while (minSize > 0 && minValue[(size_t) wrap(minHead + minSize - 1, minCapacity)] >= needed)
                --minSize;
            const int back = wrap(minHead + minSize, minCapacity);
            minIndex[(size_t) back] = sampleIndex;
            minValue[(size_t) back] = needed;
            ++minSize;
            while (minIndex[(size_t) minHead] <= sampleIndex - window)
            {
                minHead = wrap(minHead + 1, minCapacity);
                --minSize;
            }
            const double deepest = minValue[(size_t) minHead];

            // Eased down across the lookahead: the average of the last lookahead + 1 minima.
            const double reduction = 1.0 - deepest;
            const int leaving = wrap(boxcarWrite + boxcarCapacity - (lookahead + 1), boxcarCapacity);
            const double oldest = boxcar[(size_t) leaving];
            boxcar[(size_t) boxcarWrite] = reduction;
            boxcarWrite = wrap(boxcarWrite + 1, boxcarCapacity);
            boxcarSum += reduction - oldest;
            nonZero += (reduction > 0.0 ? 1 : 0) - (oldest > 0.0 ? 1 : 0);
            if (nonZero == 0)
                boxcarSum = 0.0;
            const double target = nonZero == 0 ? 1.0 : 1.0 - boxcarSum / boxcarLength;

            // Down at once, up with the release time constant on the gain in dB.
            if (logGain < 0.0)
            {
                logGain *= releaseCoefficient;
                if (logGain > -kRecovered)
                    logGain = 0.0;
            }
            if (target < 1.0)
            {
                // While the gain holds, the target stays put: its log is worked out once.
                if (! juce::exactlyEqual(target, lastTarget))
                {
                    lastTarget = target;
                    lastLogTarget = std::log(target);
                }
                if (lastLogTarget < logGain)
                    logGain = lastLogTarget;
            }
            gain = logGain < 0.0 ? std::exp(logGain) : 1.0;
            if (target < gain)
                gain = target;   // the boxcar's own value wins any rounding between log and exp

            lowestGain = juce::jmin(lowestGain, gain);

            // The sample leaving the delay.
            const int read = wrap(delayWrite + delayCapacity - lookahead, delayCapacity);
            const double rawL = (double) drivenLeft[(size_t) read] * gain;
            const double rawR = (double) drivenRight[(size_t) read] * gain;
            if (std::abs(rawL) > 1.0 + 1.0e-9 || std::abs(rawR) > 1.0 + 1.0e-9)
                ++clamped;
            const auto limitedL = (float) juce::jlimit(-1.0, 1.0, rawL);
            const auto limitedR = (float) juce::jlimit(-1.0, 1.0, rawR);

            float outL, outR;
            if (mix >= 1.0f)
            {
                outL = limitedL;
                outR = limitedR;
            }
            else if (mix <= 0.0f)
            {
                outL = dryLeft[(size_t) read];
                outR = dryRight[(size_t) read];
            }
            else
            {
                outL = mix * limitedL + (1.0f - mix) * dryLeft[(size_t) read];
                outR = mix * limitedR + (1.0f - mix) * dryRight[(size_t) read];
            }

            outL *= level;
            outR *= level;
            left[i] = outL;
            right[i] = outR;

            outputLeft = juce::jmax(outputLeft, std::abs(outL));
            outputRight = juce::jmax(outputRight, std::abs(outR));
            clipped = clipped || std::abs(outL) > 1.0f || std::abs(outR) > 1.0f;

            delayWrite = wrap(delayWrite + 1, delayCapacity);
            ++sampleIndex;
        }

        meters.publish(inputPeak, onTarget ? (float) lowestGain : 1.0f, outputLeft, outputRight, clipped);
    }
}

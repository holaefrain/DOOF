// Phase 9 — the limiter on its own: the limit, transparency, the bass, hold and release, latency,
// bypass, click-free changes and the meters. The processor, the pages and the §6 verify pass are in
// IntegrationTests.cpp.

#include <juce_core/juce_core.h>
#include "Limiter.h"
#include <cmath>
#include <functional>
#include <vector>

namespace Phase9LimiterHelpers
{
    constexpr double kPi = 3.14159265358979323846;

    struct Stereo
    {
        std::vector<float> left, right;
    };

    inline Stereo mono(const std::vector<float>& x) { return { x, x }; }

    // Runs input through the engine in blocks, calling perBlock(blockIndex, params) before each. With
    // gains, records the gain applied to each output sample (it needs block == 1).
    inline Stereo run(Limiter::Engine& engine, const Stereo& input, Limiter::Params params,
                      const std::function<void(int, Limiter::Params&)>& perBlock = nullptr, int block = 256,
                      std::vector<double>* gains = nullptr)
    {
        Stereo out = input;
        const int total = (int) input.left.size();
        for (int start = 0, index = 0; start < total; start += block, ++index)
        {
            if (perBlock)
                perBlock(index, params);
            const int n = std::min(block, total - start);
            engine.process(out.left.data() + start, out.right.data() + start, n, params);
            if (gains != nullptr)
                gains->push_back(engine.getCurrentGain());
        }
        return out;
    }

    inline std::vector<float> sine(double hz, double sampleRate, int samples, double amplitude)
    {
        std::vector<float> v((size_t) samples);
        for (int n = 0; n < samples; ++n)
            v[(size_t) n] = (float) (amplitude * std::sin(2.0 * kPi * hz * n / sampleRate));
        return v;
    }

    // A kick-like hit: a sine falling from 150 to 50 Hz under a fast decay, every period samples.
    inline std::vector<float> kicks(double sampleRate, int samples, double amplitude, int period)
    {
        std::vector<float> v((size_t) samples);
        double phase = 0.0;
        for (int n = 0; n < samples; ++n)
        {
            const double t = (double) (n % period) / sampleRate;
            if (n % period == 0)
                phase = 0.0;
            const double hz = 50.0 + 100.0 * std::exp(-t / 0.03);
            phase += 2.0 * kPi * hz / sampleRate;
            v[(size_t) n] = (float) (amplitude * std::exp(-t / 0.15) * std::sin(phase));
        }
        return v;
    }

    // Hann-windowed Goertzel amplitude at hz.
    inline double amplitudeAt(const std::vector<float>& x, double hz, double sampleRate, size_t from, size_t length)
    {
        const double coeff = 2.0 * std::cos(2.0 * kPi * hz / sampleRate);
        double s1 = 0.0, s2 = 0.0, windowSum = 0.0;
        for (size_t n = 0; n < length; ++n)
        {
            const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * (double) n / (double) (length - 1)));
            const double v = x[from + n] * w + coeff * s1 - s2;
            s2 = s1;
            s1 = v;
            windowSum += w;
        }
        return 2.0 * std::sqrt(std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / windowSum;
    }

    // Harmonics 2-9 against the fundamental, in percent.
    inline double thdPercent(const std::vector<float>& x, double hz, double sampleRate, size_t from, size_t length)
    {
        const double fundamental = amplitudeAt(x, hz, sampleRate, from, length);
        double sum = 0.0;
        for (int h = 2; h <= 9; ++h)
            if (hz * h < 0.5 * sampleRate)
                sum += std::pow(amplitudeAt(x, hz * h, sampleRate, from, length), 2.0);
        return 100.0 * std::sqrt(sum) / fundamental;
    }

    inline float worstStep(const std::vector<float>& x, size_t from = 1)
    {
        float worst = 0.0f;
        for (size_t i = std::max<size_t>(1, from); i < x.size(); ++i)
            worst = std::max(worst, std::abs(x[i] - x[i - 1]));
        return worst;
    }

    inline Limiter::Params params(float driveDb = 0.0f, float holdMs = Limiter::kDefaultHoldMs,
                                  float releaseMs = Limiter::kDefaultReleaseMs,
                                  float lookaheadMs = Limiter::kDefaultLookaheadMs, float outputGain = 1.0f)
    {
        Limiter::Params p;
        p.driveDb = driveDb;
        p.holdMs = holdMs;
        p.releaseMs = releaseMs;
        p.lookaheadMs = lookaheadMs;
        p.outputGain = outputGain;
        return p;
    }

    inline double db(double gain) { return 20.0 * std::log10(gain); }
}

class Phase9LimiterTest : public juce::UnitTest
{
public:
    Phase9LimiterTest() : juce::UnitTest("Phase9Limiter") {}

    void runTest() override
    {
        using namespace Phase9LimiterHelpers;
        constexpr double sr = 48000.0;

        beginTest("(a) A kick that never reaches the limit passes bit-identically, on or off, one lookahead later");
        {
            for (float lookaheadMs : { 0.0f, 2.0f, 10.0f })
            {
                const auto input = mono(kicks(sr, 24000, 0.95, 9000));
                const int delay = Limiter::lookaheadSamples(lookaheadMs, sr);

                for (bool on : { true, false })
                {
                    Limiter::Engine engine;
                    auto p = params(0.0f, 20.0f, 50.0f, lookaheadMs, 0.8f);
                    p.on = on;
                    engine.prepare(sr, p);
                    const auto out = run(engine, input, p);

                    bool identical = true;
                    for (size_t n = 0; n < out.left.size(); ++n)
                    {
                        const float expected = n < (size_t) delay ? 0.0f : input.left[n - (size_t) delay] * 0.8f;
                        identical = identical && juce::exactlyEqual(out.left[n], expected) && juce::exactlyEqual(out.right[n], expected);
                    }
                    expect(identical, "Lookahead " + juce::String(lookaheadMs) + " ms, " + (on ? "on" : "off"));
                    expect(engine.getMeters().take().minGain >= 1.0f, "No gain reduction");
                }
            }

            // After it has acted and recovered, it is exactly transparent again.
            Limiter::Engine engine;
            const auto p = params(0.0f, 20.0f, 10.0f, 2.0f, 1.0f);
            engine.prepare(sr, p);
            auto signal = kicks(sr, 96000, 0.9, 96000);
            for (int n = 0; n < 4800; ++n)
                signal[(size_t) n] *= 3.0f;   // a hot first 100 ms
            const auto out = run(engine, mono(signal), p);
            const int delay = Limiter::lookaheadSamples(2.0, sr);
            bool identical = true;
            for (size_t n = 48000; n < out.left.size(); ++n)
                identical = identical && juce::exactlyEqual(out.left[n], signal[n - (size_t) delay]);
            expect(identical, "Exactly transparent a second after limiting");
            expect(juce::exactlyEqual(engine.getCurrentGain(), 1.0), "Gain back to exactly 1");

            // Even after a long stretch of heavy limiting, where rounding in the running average
            // would otherwise leave a trace behind.
            // Hold 0, so the average's inputs change every sample.
            const auto longParams = params(0.0f, 0.0f, 10.0f, 2.0f, 1.0f);
            Limiter::Engine longEngine;
            longEngine.prepare(sr, longParams);
            juce::Random random(3);
            std::vector<float> noise((size_t) (sr * 30.0));
            for (auto& v : noise)
                v = 12.0f * (2.0f * random.nextFloat() - 1.0f);
            run(longEngine, mono(noise), longParams, nullptr, 512);
            const auto quiet = kicks(sr, 48000, 0.9, 48000);
            const auto after = run(longEngine, mono(quiet), longParams, nullptr, 512);
            bool clean = true;
            for (size_t n = 24000; n < after.left.size(); ++n)
                clean = clean && juce::exactlyEqual(after.left[n], quiet[n - (size_t) delay]);
            expect(clean, "Exactly transparent after 30 s of limiting");
            expect(juce::exactlyEqual(longEngine.getCurrentGain(), 1.0), "With the gain back to exactly 1, not just within a float's reach");
        }

        beginTest("(b) The limit is never passed: every rate, drive, release, hold, lookahead, output level and block size, on six hard signals");
        {
            // Every combination in the optimised build, where the verify pass is judged; in Debug,
            // where it would take a minute, every setting at 48 kHz in 37-sample blocks.
           #if JUCE_DEBUG
            const std::vector<double> rates { 48000.0 };
            const std::vector<int> blocks { 37 };
           #else
            const std::vector<double> rates { 44100.0, 48000.0, 96000.0 };
            const std::vector<int> blocks { 1, 37, 512, 4096 };
           #endif
            int runs = 0, failures = 0, clampedRuns = 0;
            float worstRatio = 0.0f;

            for (double rate : rates)
            {
                const int length = (int) (rate * 0.15);
                juce::Random random(9);

                std::vector<Stereo> signals;
                {
                    Stereo square { std::vector<float>((size_t) length), {} };
                    for (int n = 0; n < length; ++n)
                        square.left[(size_t) n] = ((n * 100 / (int) rate) % 2 == 0) ? 1.0f : -1.0f;
                    square.right = square.left;
                    signals.push_back(square);

                    Stereo noise { std::vector<float>((size_t) length), std::vector<float>((size_t) length) };
                    for (int n = 0; n < length; ++n)
                    {
                        noise.left[(size_t) n] = 15.85f * (2.0f * random.nextFloat() - 1.0f);   // +24 dB
                        noise.right[(size_t) n] = 15.85f * (2.0f * random.nextFloat() - 1.0f);
                    }
                    signals.push_back(noise);

                    Stereo impulses { std::vector<float>((size_t) length, 0.0f), std::vector<float>((size_t) length, 0.0f) };
                    for (int n = 0, k = 0; n < length; n += 397, ++k)
                    {
                        const float a = (k % 2 == 0 ? 4.0f : -6.0f);
                        if (k % 3 != 1) impulses.left[(size_t) n] = a;
                        if (k % 3 != 2) impulses.right[(size_t) n] = -a;
                    }
                    signals.push_back(impulses);

                    Stereo chirp { std::vector<float>((size_t) length), {} };   // 30 Hz to 15 kHz
                    double phase = 0.0;
                    for (int n = 0; n < length; ++n)
                    {
                        const double hz = 30.0 * std::pow(500.0, (double) n / length);
                        phase += 2.0 * kPi * hz / rate;
                        chirp.left[(size_t) n] = (float) (2.0 * std::sin(phase));
                    }
                    chirp.right = chirp.left;
                    signals.push_back(chirp);

                    signals.push_back(mono(kicks(rate, length, 3.0, (int) (rate * 0.03))));   // fast retriggers

                    Stereo split { kicks(rate, length, 2.5, (int) (rate * 0.07)), std::vector<float>((size_t) length) };
                    for (int n = 0; n < length; ++n)
                        split.right[(size_t) n] = (n % 1000 < 50) ? 3.0f * (2.0f * random.nextFloat() - 1.0f) : 0.0f;
                    signals.push_back(split);
                }

                for (float driveDb : { 0.0f, 12.0f, 24.0f })
                for (float releaseMs : { 1.0f, 50.0f, 1000.0f })
                for (float holdMs : { 0.0f, 20.0f, 100.0f })
                for (float lookaheadMs : { 0.0f, 2.0f, 10.0f })
                for (int levelCase = 0; levelCase < 4; ++levelCase)   // 0 dB, -1.9 dB, -12 dB, gliding
                for (int block : blocks)
                for (const auto& signal : signals)
                {
                    const float levels[] { 1.0f, 0.8f, 0.25f };
                    auto levelFor = [&](int blockIndex)
                    {
                        if (levelCase < 3)
                            return levels[levelCase];
                        return ((blockIndex * block) / 1500) % 2 == 0 ? 1.0f : 0.25f;
                    };

                    Limiter::Engine engine;
                    auto p = params(driveDb, holdMs, releaseMs, lookaheadMs, levelFor(0));
                    engine.prepare(rate, p);
                    const auto out = run(engine, signal, p, [&](int b, Limiter::Params& q) { q.outputGain = levelFor(b); }, block);

                    // The output level at each sample, glide included, by the same smoother.
                    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> level;
                    level.reset(rate, Limiter::kGlideSeconds);
                    level.setCurrentAndTargetValue(levelFor(0));
                    bool ok = true;
                    for (int start = 0, b = 0; start < length; start += block, ++b)
                    {
                        level.setTargetValue(levelFor(b));
                        for (int n = start; n < std::min(length, start + block); ++n)
                        {
                            const float limit = level.getNextValue();
                            const float peak = std::max(std::abs(out.left[(size_t) n]), std::abs(out.right[(size_t) n]));
                            if (peak > limit)
                                ok = false;
                            if (limit > 0.0f)
                                worstRatio = std::max(worstRatio, peak / limit);
                        }
                    }
                    ++runs;
                    failures += ok ? 0 : 1;
                    clampedRuns += engine.getClampedCount() > 0 ? 1 : 0;
                }
            }

            expectEquals(failures, 0, "Runs with a sample over the output level");
            expectEquals(clampedRuns, 0, "Runs where the final clamp did more than round: the gain itself must keep the limit");
            expect(runs == (int) rates.size() * 3 * 3 * 3 * 3 * 4 * (int) blocks.size() * 6, "Every combination ran");
            logMessage("  " + juce::String(runs) + " runs; loudest sample " + juce::String(worstRatio, 7) + " x the output level");
        }

        beginTest("(c) The bass: with Hold 20 ms or more, steady 30-100 Hz sines 6 dB over the limit get under 0.1 dB of ripple and 0.1% THD at every Release");
        {
            juce::String holdZero;
            for (float holdMs : { 0.0f, 20.0f, 50.0f, 100.0f })
                for (double hz : { 30.0, 40.0, 60.0, 100.0 })
                    for (float releaseMs : { 1.0f, 10.0f, 50.0f, 200.0f, 1000.0f })
                    {
                        Limiter::Engine engine;
                        const auto p = params(0.0f, holdMs, releaseMs, 2.0f, 1.0f);
                        engine.prepare(sr, p);
                        const auto input = mono(sine(hz, sr, (int) (sr * 1.4), 2.0));
                        std::vector<double> gains;
                        const auto out = run(engine, input, p, nullptr, 1, &gains);

                        const size_t from = (size_t) (sr * 0.9), length = (size_t) (sr * 0.5);
                        double lowest = 1.0, highest = 0.0;
                        for (size_t n = from; n < from + length; ++n)
                        {
                            lowest = std::min(lowest, gains[n]);
                            highest = std::max(highest, gains[n]);
                        }
                        const double ripple = db(highest / lowest);
                        const double thd = thdPercent(out.left, hz, sr, from, length);

                        if (holdMs >= 20.0f)
                        {
                            expectLessThan(ripple, 0.1, juce::String(hz) + " Hz, hold " + juce::String(holdMs) + ", release " + juce::String(releaseMs));
                            expectLessThan(thd, 0.1, juce::String(hz) + " Hz, hold " + juce::String(holdMs) + ", release " + juce::String(releaseMs));
                        }
                        else
                        {
                            holdZero << "\n    " << hz << " Hz, release " << releaseMs << " ms: ripple "
                                     << juce::String(ripple, 2) << " dB, THD " << juce::String(thd, 2) << "%";
                        }
                    }
            logMessage("  Hold 0 (measured, not gated):" + holdZero);
        }

        beginTest("(d) Hold and Release do what they say: full depth for the hold time, then 37% of the depth (in dB) after the release time");
        {
            struct Case { float holdMs, releaseMs, lookaheadMs; };
            const Case cases[] { { 0.0f, 10.0f, 2.0f }, { 20.0f, 50.0f, 2.0f }, { 100.0f, 1000.0f, 2.0f },
                                 { 20.0f, 10.0f, 10.0f }, { 20.0f, 1.0f, 0.0f }, { 50.0f, 200.0f, 2.0f } };
            for (const auto& c : cases)
            {
                Limiter::Engine engine;
                const auto p = params(0.0f, c.holdMs, c.releaseMs, c.lookaheadMs, 1.0f);
                engine.prepare(sr, p);
                std::vector<float> x((size_t) (sr * 6.0), 0.0f);
                const size_t peakAt = 4800;
                x[peakAt] = 2.0f;   // needs 6.02 dB
                std::vector<double> gains;
                run(engine, mono(x), p, nullptr, 1, &gains);

                const int delay = Limiter::lookaheadSamples(c.lookaheadMs, sr);
                const double depth = db(gains[peakAt + (size_t) delay]);
                expectWithinAbsoluteError(depth, -6.0206, 0.001, "Full depth at the peak");

                // Full depth from the peak for the hold time.
                size_t heldUntil = peakAt + (size_t) delay;
                while (heldUntil + 1 < gains.size() && db(gains[heldUntil + 1]) <= depth + 1.0e-9)
                    ++heldUntil;
                const double heldMs = 1000.0 * (double) (heldUntil - (peakAt + (size_t) delay)) / sr;
                expectWithinAbsoluteError(heldMs, (double) c.holdMs, 0.1, "Hold " + juce::String(c.holdMs) + " ms");

                // From the end of the hold, down to 37% of the depth after the release time.
                size_t released = heldUntil;
                while (released + 1 < gains.size() && db(gains[released]) < depth * std::exp(-1.0))
                    ++released;
                const double releaseMs = 1000.0 * (double) (released - heldUntil) / sr;
                expectWithinAbsoluteError(releaseMs, (double) c.releaseMs, 0.05 * c.releaseMs,
                                          "Release " + juce::String(c.releaseMs) + " ms (lookahead " + juce::String(c.lookaheadMs) + ")");
            }
        }

        beginTest("(e) Latency is the lookahead in samples, on or off, and a sample comes out exactly that late");
        {
            for (double rate : { 44100.0, 48000.0, 96000.0 })
                for (float lookaheadMs : { 0.0f, 2.0f, 10.0f })
                    for (bool on : { true, false })
                    {
                        Limiter::Engine engine;
                        auto p = params(0.0f, 20.0f, 50.0f, lookaheadMs, 1.0f);
                        p.on = on;
                        engine.prepare(rate, p);
                        const int expected = juce::roundToInt(lookaheadMs * 0.001 * rate);
                        expectEquals(engine.getLatencySamples(), expected);

                        std::vector<float> x(4096, 0.0f);
                        x[100] = 0.5f;
                        const auto out = run(engine, mono(x), p, nullptr, 64);
                        expect(juce::exactlyEqual(out.left[(size_t) (100 + expected)], 0.5f), "The impulse lands at the latency");
                    }

            // A new lookahead moves the latency; the limit holds through the change.
            Limiter::Engine engine;
            auto p = params(12.0f, 20.0f, 50.0f, 2.0f, 1.0f);
            engine.prepare(sr, p);
            const auto input = mono(kicks(sr, 48000, 1.0, 4000));
            const auto out = run(engine, input, p, [](int b, Limiter::Params& q) { q.lookaheadMs = b < 40 ? 2.0f : 10.0f; });
            expectEquals(engine.getLatencySamples(), Limiter::lookaheadSamples(10.0, sr));
            float loudest = 0.0f;
            for (float v : out.left)
                loudest = std::max(loudest, std::abs(v));
            expect(loudest <= 1.0f, "No sample over the limit across the change");
            expect(engine.getClampedCount() > 0, "Where the clamp is what keeps it");
        }

        beginTest("(f) Off bypasses the drive and the limiter together; the output level still applies");
        {
            const auto input = mono(kicks(sr, 24000, 0.9, 24000));
            Limiter::Engine engine;
            auto p = params(24.0f, 20.0f, 50.0f, 2.0f, 0.5f);
            p.on = false;
            engine.prepare(sr, p);
            const auto out = run(engine, input, p);
            const int delay = Limiter::lookaheadSamples(2.0, sr);
            bool identical = true;
            for (size_t n = (size_t) delay; n < out.left.size(); ++n)
                identical = identical && juce::exactlyEqual(out.left[n], input.left[n - (size_t) delay] * 0.5f);
            expect(identical, "Off: the input, one lookahead later, times the output level");

            Limiter::Engine onEngine;
            p.on = true;
            onEngine.prepare(sr, p);
            const auto limited = run(onEngine, input, p);
            float loudest = 0.0f;
            for (float v : limited.left)
                loudest = std::max(loudest, std::abs(v));
            expectWithinAbsoluteError(loudest, 0.5f, 0.001f, "On: driven 24 dB into the limit, which is the output level");
        }

        beginTest("(g) Click-free: moving Drive, Output, Hold or Release, and switching on and off");
        {
            const auto input = mono(sine(80.0, sr, 48000, 0.5));
            const auto base = params(12.0f, 20.0f, 50.0f, 2.0f, 1.0f);

            struct Change { const char* name; std::function<void(int, Limiter::Params&)> apply; };
            const Change changes[] {
                { "drive",   [](int b, Limiter::Params& q) { q.driveDb = (b / 7) % 2 == 0 ? 0.0f : 18.0f; } },
                { "output",  [](int b, Limiter::Params& q) { q.outputGain = (b / 7) % 2 == 0 ? 1.0f : 0.25f; } },
                { "hold",    [](int b, Limiter::Params& q) { q.holdMs = (b / 7) % 2 == 0 ? 0.0f : 100.0f; } },
                { "release", [](int b, Limiter::Params& q) { q.releaseMs = (b / 7) % 2 == 0 ? 1.0f : 1000.0f; } },
                { "on/off",  [](int b, Limiter::Params& q) { q.on = (b / 7) % 2 == 0; } },
            };

            for (const auto& change : changes)
            {
                float reference = 0.0f;
                for (int state : { 0, 7 })
                {
                    Limiter::Engine held;
                    auto p = base;
                    change.apply(state, p);
                    held.prepare(sr, p);
                    reference = std::max(reference, worstStep(run(held, input, p, [&](int, Limiter::Params& q) { change.apply(state, q); }).left, 4800));
                }

                Limiter::Engine engine;
                auto p = base;
                change.apply(0, p);
                engine.prepare(sr, p);
                const auto out = run(engine, input, p, change.apply);
                const float step = worstStep(out.left, 4800);
                expectLessThan(step, reference * 1.5f, juce::String(change.name) + ": worst step " + juce::String(step, 5)
                                                       + " vs the tone's own " + juce::String(reference, 5));
            }
        }

        beginTest("(h) The meters: a full-scale sine reads 0 dB in and out; gain reduction matches the gain applied; the clip light latches");
        {
            {
                Limiter::Engine engine;
                const auto p = params(0.0f, 20.0f, 50.0f, 2.0f, 1.0f);
                engine.prepare(sr, p);
                run(engine, mono(sine(1000.0, sr, 9600, 1.0)), p);
                const auto r = engine.getMeters().take();
                expectWithinAbsoluteError(db(r.input), 0.0, 0.1, "Input");
                expectWithinAbsoluteError(db(r.outputLeft), 0.0, 0.1, "Output left");
                expectWithinAbsoluteError(db(r.outputRight), 0.0, 0.1, "Output right");
                expect(! engine.getMeters().hasClipped(), "A full-scale sine never passes 0 dBFS");

                const auto next = engine.getMeters().take();
                expect(juce::exactlyEqual(next.input, 0.0f) && juce::exactlyEqual(next.minGain, 1.0f), "take() starts again");
            }
            {
                Limiter::Engine engine;
                const auto p = params(9.0f, 20.0f, 50.0f, 2.0f, 1.0f);
                engine.prepare(sr, p);
                std::vector<double> gains;
                const auto hit = kicks(sr, 24000, 1.0, 24000);
                run(engine, mono(hit), p, nullptr, 1, &gains);
                float hitPeak = 0.0f;
                for (float v : hit)
                    hitPeak = std::max(hitPeak, std::abs(v));
                double lowest = 1.0;
                for (double g : gains)
                    lowest = std::min(lowest, g);
                const auto r = engine.getMeters().take();
                expectWithinAbsoluteError(db(r.minGain), db(lowest), 0.1, "Gain reduction reads what was applied");
                expectGreaterThan(-db(r.minGain), 6.0, "And it is real reduction");
                expectWithinAbsoluteError(db(r.input), 9.0 + db(hitPeak), 0.1, "Input reads after the drive");
            }
            {
                Limiter::Engine engine;
                auto p = params(24.0f, 20.0f, 50.0f, 2.0f, 1.0f);
                engine.prepare(sr, p);
                run(engine, mono(kicks(sr, 9600, 1.0, 9600)), p);
                expect(! engine.getMeters().hasClipped(), "On: driven 24 dB, the output never clips");

                p.on = false;
                p.driveDb = 0.0f;
                std::vector<float> x(9600, 0.0f);
                x[5000] = 1.0f;
                Limiter::Engine off;
                off.prepare(sr, p);
                run(off, mono(x), p);
                expect(! off.getMeters().hasClipped(), "Exactly full scale is not a clip");

                x[6000] = 1.01f;
                run(off, mono(x), p);
                expect(off.getMeters().hasClipped(), "Off: a sample over 0 dBFS lights it");
                off.getMeters().take();
                run(off, mono(std::vector<float>(9600, 0.0f)), p);
                expect(off.getMeters().hasClipped(), "It stays lit");
                off.getMeters().clearClip();
                expect(! off.getMeters().hasClipped(), "Until cleared");
            }
        }

        beginTest("(i) Cost: a second of hot kicks at 48 kHz, default and costliest settings (logged; the budget is gated in the verify pass)");
        {
            const auto input = mono(kicks(sr, 48000, 2.0, 24000));
            for (int costly = 0; costly < 2; ++costly)
            {
                const auto p = costly == 0 ? params(6.0f) : params(6.0f, 100.0f, 1000.0f, 10.0f);
                double best = 1.0e9;
                for (int attempt = 0; attempt < 5; ++attempt)
                {
                    Limiter::Engine engine;
                    engine.prepare(sr, p);
                    auto work = input;
                    const auto start = juce::Time::getHighResolutionTicks();
                    for (int at = 0; at < 48000; at += 512)
                        engine.process(work.left.data() + at, work.right.data() + at, std::min(512, 48000 - at), p);
                    best = std::min(best, juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - start));
                }
                logMessage(juce::String("  ") + (costly == 0 ? "default" : "costliest") + ": " + juce::String(100.0 * best, 3)
                           + "% of a core (" + juce::String(best * 1.0e9 / 48000.0, 1) + " ns per sample)");
            }
        }
    }
};

static Phase9LimiterTest phase9LimiterTest;

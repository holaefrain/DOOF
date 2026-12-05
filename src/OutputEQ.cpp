#include "OutputEQ.h"

namespace OutputEQ
{
Engine::Engine()
{
    for (int b = 0; b < kMaxBands; ++b)
    {
        auto& band = bands[(size_t) b];
        const auto defaults = defaultBand(b);
        band.type = defaults.type;
        band.slope = defaults.slope;

        // Multiplicative smoothing needs a non-zero starting point.
        band.frequency.setCurrentAndTargetValue(defaults.frequency);
        band.q.setCurrentAndTargetValue(defaults.q);
        band.gainDb.setCurrentAndTargetValue(0.0);
        band.presence.setCurrentAndTargetValue(0.0);
    }

    prepare(sampleRate);
}

void Engine::prepare(double newSampleRate) noexcept
{
    sampleRate = newSampleRate;

    for (auto& band : bands)
    {
        band.frequency.reset(sampleRate, kGlideSeconds);
        band.q.reset(sampleRate, kGlideSeconds);
        band.gainDb.reset(sampleRate, kGlideSeconds);
        band.presence.reset(sampleRate, kFadeSeconds);
    }

    reset();
}

void Engine::reset() noexcept
{
    for (auto& band : bands)
        band.clearState();

    jumpNext = true;
}

void Engine::Band::clearState() noexcept
{
    for (auto& s : stateL) s = { 0.0, 0.0 };
    for (auto& s : stateR) s = { 0.0, 0.0 };
}

void Engine::Band::redesign(double rate) noexcept
{
    BandSettings settings;
    settings.type = type;
    settings.slope = slope;
    settings.frequency = frequency.getCurrentValue();
    settings.gainDb = gainDb.getCurrentValue();
    settings.q = q.getCurrentValue();
    design = OutputEQ::design(settings, rate);
}

bool Engine::Band::isGliding() const noexcept
{
    return frequency.isSmoothing() || gainDb.isSmoothing() || q.isSmoothing();
}

bool Engine::Band::isRunning() const noexcept
{
    return presence.isSmoothing() || presence.getCurrentValue() > 0.0;
}

bool Engine::isBandActive(int band) const noexcept
{
    return juce::isPositiveAndBelow(band, kMaxBands) && bands[(size_t) band].isRunning();
}

bool Engine::isActive() const noexcept
{
    for (const auto& band : bands)
        if (band.isRunning())
            return true;
    return false;
}

void Engine::updateTargets(const Params& params) noexcept
{
    for (int b = 0; b < kMaxBands; ++b)
    {
        auto& band = bands[(size_t) b];
        const auto& p = params.bands[(size_t) b];

        BandSettings target;
        target.type = p.type;
        target.slope = p.slope;
        target.frequency = juce::jlimit(kMinFrequency, kMaxFrequency, p.frequency);
        target.gainDb = juce::jlimit(-kMaxGainDb, kMaxGainDb, p.gainDb);
        target.q = juce::jlimit(kMinQ, kMaxQ, p.q);

        const bool engaged = params.on && b < params.bandCount && p.on && ! isFlat(target);

        // A slope only shapes a cut; for any other type it is remembered but changes nothing.
        const bool structureChanges = target.type != band.type
                                   || (usesSlope(target.type) && target.slope != band.slope);

        // A band out of the path has nothing to glide from: it takes its targets at once and, if it
        // is coming into use, fades in from dry already at them.
        if (jumpNext || ! band.isRunning())
        {
            band.type = target.type;
            band.slope = target.slope;
            band.structureChangePending = false;
            band.frequency.setCurrentAndTargetValue(target.frequency);
            band.gainDb.setCurrentAndTargetValue(target.gainDb);
            band.q.setCurrentAndTargetValue(target.q);

            band.engaged = engaged;

            if (jumpNext)
                band.presence.setCurrentAndTargetValue(engaged ? 1.0 : 0.0);
            else
                band.presence.setTargetValue(engaged ? 1.0 : 0.0);

            if (engaged)
            {
                band.clearState();
                band.redesign(sampleRate);
            }
            continue;
        }

        band.frequency.setTargetValue(target.frequency);
        band.gainDb.setTargetValue(target.gainDb);
        band.q.setTargetValue(target.q);

        if (! structureChanges)
            band.slope = target.slope;   // harmless for a type the slope does not shape

        band.structureChangePending = structureChanges;
        band.pendingType = target.type;
        band.pendingSlope = target.slope;

        // Fade out for a pending type or slope change; fade in or out as the band comes into or
        // out of use otherwise.
        band.presence.setTargetValue(engaged && ! structureChanges ? 1.0 : 0.0);
        band.engaged = engaged;
    }

    jumpNext = false;
}

void Engine::runSections(Band& band, double& l, double& r) noexcept
{
    for (int s = 0; s < band.design.numSections; ++s)
    {
        const auto& c = band.design.sections[(size_t) s];
        auto& sl = band.stateL[(size_t) s];
        auto& sr = band.stateR[(size_t) s];

        const double yl = c.b0 * l + sl[0];
        sl[0] = c.b1 * l - c.a1 * yl + sl[1];
        sl[1] = c.b2 * l - c.a2 * yl;
        l = yl;

        const double yr = c.b0 * r + sr[0];
        sr[0] = c.b1 * r - c.a1 * yr + sr[1];
        sr[1] = c.b2 * r - c.a2 * yr;
        r = yr;
    }
}

void Engine::process(float* left, float* right, int numSamples, const Params& params) noexcept
{
    updateTargets(params);

    if (! isActive())
        return;

    for (int start = 0; start < numSamples; start += kRedesignInterval)
    {
        const int length = juce::jmin(kRedesignInterval, numSamples - start);

        for (auto& band : bands)
        {
            if (! band.isRunning())
                continue;

            if (band.isGliding())
            {
                band.frequency.skip(length);
                band.gainDb.skip(length);
                band.q.skip(length);
                band.redesign(sampleRate);
            }

            const bool fading = band.presence.isSmoothing();

            for (int i = start; i < start + length; ++i)
            {
                const double dryL = left[i], dryR = right[i];
                double l = dryL, r = dryR;
                runSections(band, l, r);

                if (fading)
                {
                    const double m = band.presence.getNextValue();
                    l = dryL + m * (l - dryL);
                    r = dryR + m * (r - dryR);
                }

                left[i]  = (float) l;
                right[i] = (float) r;
            }

            // At the bottom of a fade-out, a pending type or slope change takes effect, on a clean
            // filter, and the band fades back in if it is still in use.
            if (band.structureChangePending && ! band.presence.isSmoothing())
            {
                band.type = band.pendingType;
                band.slope = band.pendingSlope;
                band.structureChangePending = false;
                band.frequency.setCurrentAndTargetValue(band.frequency.getTargetValue());
                band.gainDb.setCurrentAndTargetValue(band.gainDb.getTargetValue());
                band.q.setCurrentAndTargetValue(band.q.getTargetValue());
                band.clearState();
                band.redesign(sampleRate);
                band.presence.setTargetValue(band.engaged ? 1.0 : 0.0);
            }
        }
    }
}
}

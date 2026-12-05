#include "Analyzer.h"
#include <cmath>
#include <limits>

namespace
{
    constexpr int kReadChunk = 4096;

    // A local maximum's top, by a parabola through it and its neighbours in dB - for a Hann
    // window's main lobe, close to exact in both frequency and level.
    struct Peak
    {
        double frequency;
        float level;
    };
}

Analyzer::Analyzer(AnalyzerTap& source) : tap(source)
{
    for (auto& buffer : readBuffers)
        buffer.assign((size_t) kReadChunk, 0.0f);

    configure(tap.getSampleRate());
    streamPosition = tap.nextReadPosition();
}

int Analyzer::fftOrderFor(double rate) noexcept
{
    return rate <= 50000.0 ? 13 : (rate <= 100000.0 ? 14 : 15);
}

void Analyzer::configure(double rate)
{
    sampleRate = rate;
    const int order = fftOrderFor(rate);
    fftSize = 1 << order;
    hop = fftSize / 8;
    fft = std::make_unique<juce::dsp::FFT>(order);

    // Periodic Hann, the standard analysis window.
    window.resize((size_t) fftSize);
    double sum = 0.0;
    for (int n = 0; n < fftSize; ++n)
    {
        window[(size_t) n] = (float) (0.5 - 0.5 * std::cos(juce::MathConstants<double>::twoPi * n / fftSize));
        sum += window[(size_t) n];
    }
    levelScale = (float) (2.0 / sum);

    fftData.assign((size_t) (2 * fftSize), 0.0f);
    for (auto& ring : rings)
        ring.assign((size_t) fftSize, 0.0f);

    const auto bins = (size_t) (fftSize / 2 + 1);
    for (auto* trace : { &inputTrace, &outputTrace, &peakHold, &frameLevels, &scratchLeft, &scratchRight })
        trace->assign(bins, kFloorDb);

    ringPosition = 0;
    samplesSinceFrame = 0;
    pendingHits.clear();
    currentHit = -1;
}

void Analyzer::restart()
{
    float* destinations[AnalyzerTap::kNumChannels];
    for (int c = 0; c < AnalyzerTap::kNumChannels; ++c)
        destinations[c] = readBuffers[(size_t) c].data();

    while (tap.getNumReady() > 0)
        tap.read(destinations, kReadChunk);

    std::int64_t discarded = 0;
    while (tap.popHit(discarded)) {}

    configure(tap.getSampleRate());
    streamPosition = tap.nextReadPosition();
}

void Analyzer::update(double elapsedSeconds)
{
    if (! juce::exactlyEqual(tap.getSampleRate(), sampleRate))
        restart();

    const float fall = (float) (kFallDbPerSecond * juce::jmax(0.0, elapsedSeconds));
    if (fall > 0.0f)
        for (auto* trace : { &inputTrace, &outputTrace })
            for (auto& level : *trace)
                level = juce::jmax(kFloorDb, level - fall);

    std::int64_t hit = 0;
    while (tap.popHit(hit))
        pendingHits.push_back(hit);

    float* destinations[AnalyzerTap::kNumChannels];
    for (int c = 0; c < AnalyzerTap::kNumChannels; ++c)
        destinations[c] = readBuffers[(size_t) c].data();

    for (;;)
    {
        jassert(streamPosition == tap.nextReadPosition());
        const int count = tap.read(destinations, kReadChunk);
        if (count <= 0)
            break;
        consume(destinations, count);
    }
}

void Analyzer::consume(const float* const* channels, int numSamples)
{
    for (int i = 0; i < numSamples;)
    {
        const int count = juce::jmin(numSamples - i, hop - samplesSinceFrame, fftSize - ringPosition);

        for (int c = 0; c < AnalyzerTap::kNumChannels; ++c)
            std::copy(channels[c] + i, channels[c] + i + count, rings[(size_t) c].data() + ringPosition);

        ringPosition = (ringPosition + count) % fftSize;
        samplesSinceFrame += count;
        streamPosition += count;
        i += count;

        if (samplesSinceFrame == hop)
        {
            samplesSinceFrame = 0;
            analyseFrame();
        }
    }
}

// One channel's spectrum over the current window, the last fftSize samples consumed, in dB per
// bin. Samples before stream position zeroBefore are taken as silence.
void Analyzer::spectrumOf(int channel, std::int64_t zeroBefore, std::vector<float>& levelsDb)
{
    const auto& ring = rings[(size_t) channel];
    const std::int64_t windowStart = streamPosition - fftSize;

    for (int n = 0; n < fftSize; ++n)
    {
        const float sample = windowStart + n < zeroBefore ? 0.0f : ring[(size_t) ((ringPosition + n) % fftSize)];
        fftData[(size_t) n] = sample * window[(size_t) n];
    }
    std::fill(fftData.begin() + fftSize, fftData.end(), 0.0f);

    fft->performFrequencyOnlyForwardTransform(fftData.data(), true);

    for (size_t b = 0; b < levelsDb.size(); ++b)
        levelsDb[b] = juce::Decibels::gainToDecibels(fftData[b] * levelScale, kFloorDb);
}

void Analyzer::analyseFrame()
{
    constexpr auto noZeroing = std::numeric_limits<std::int64_t>::min();
    const auto louder = [](const std::vector<float>& a, const std::vector<float>& b, std::vector<float>& out)
    {
        for (size_t i = 0; i < out.size(); ++i)
            out[i] = juce::jmax(a[i], b[i]);
    };
    const auto raise = [](std::vector<float>& trace, const std::vector<float>& frame)
    {
        for (size_t i = 0; i < trace.size(); ++i)
            trace[i] = juce::jmax(trace[i], frame[i]);
    };

    spectrumOf(0, noZeroing, scratchLeft);
    spectrumOf(1, noZeroing, scratchRight);
    louder(scratchLeft, scratchRight, frameLevels);
    raise(inputTrace, frameLevels);

    spectrumOf(2, noZeroing, scratchLeft);
    spectrumOf(3, noZeroing, scratchRight);
    louder(scratchLeft, scratchRight, frameLevels);
    raise(outputTrace, frameLevels);

    // A hit this frame has reached starts a new peak hold. If several have, the last one wins.
    const std::int64_t windowEnd = streamPosition, windowStart = windowEnd - fftSize;
    bool newHit = false;
    size_t passed = 0;
    while (passed < pendingHits.size() && pendingHits[passed] < windowEnd)
    {
        currentHit = pendingHits[passed++];
        newHit = true;
    }
    pendingHits.erase(pendingHits.begin(), pendingHits.begin() + (std::ptrdiff_t) passed);

    if (newHit)
        std::fill(peakHold.begin(), peakHold.end(), kFloorDb);

    if (currentHit < 0)
        return;

    if (currentHit <= windowStart)
    {
        raise(peakHold, frameLevels);
        return;
    }

    // The window still holds audio from before this hit: analysed again without it.
    spectrumOf(2, currentHit, scratchLeft);
    spectrumOf(3, currentHit, scratchRight);
    louder(scratchLeft, scratchRight, frameLevels);
    raise(peakHold, frameLevels);
}

const std::vector<float>& Analyzer::getBins(Trace trace) const noexcept
{
    if (trace == Trace::input)
        return inputTrace;
    if (trace == Trace::output)
        return outputTrace;
    return peakHold;
}

void Analyzer::buildCurve(Trace trace, const double* frequencies, int numPoints, float* levelsDb) const
{
    const auto& bins = getBins(trace);
    const int numBins = (int) bins.size();
    const double binWidth = getBinWidth();

    if (numPoints <= 0)
        return;

    std::vector<Peak> peaks;
    for (int b = 1; b < numBins - 1; ++b)
    {
        const float alpha = bins[(size_t) b - 1], beta = bins[(size_t) b], gamma = bins[(size_t) b + 1];
        if (! (beta > alpha && beta >= gamma && beta > kFloorDb))
            continue;

        const float curvature = alpha - 2.0f * beta + gamma;
        const float offset = curvature < 0.0f ? juce::jlimit(-0.5f, 0.5f, 0.5f * (alpha - gamma) / curvature) : 0.0f;
        peaks.push_back({ (b + offset) * binWidth, beta - 0.25f * (alpha - gamma) * offset });
    }

    size_t nextPeak = 0;
    int nextBin = 0;

    for (int i = 0; i < numPoints; ++i)
    {
        const double f = frequencies[i];
        const double below = i > 0 ? frequencies[i - 1] : f * f / frequencies[juce::jmin(1, numPoints - 1)];
        const double above = i < numPoints - 1 ? frequencies[i + 1] : f * f / frequencies[juce::jmax(0, numPoints - 2)];
        const double low = std::sqrt(juce::jmax(1.0e-9, below * f)), high = std::sqrt(juce::jmax(1.0e-9, above * f));

        if (f >= 0.5 * sampleRate)
        {
            levelsDb[i] = kFloorDb;
            continue;
        }

        // Between bins: a parabola through the nearest three, kept within their range.
        const double k = f / binWidth;
        const int centre = juce::jlimit(1, numBins - 2, juce::roundToInt(k));
        const float alpha = bins[(size_t) centre - 1], beta = bins[(size_t) centre], gamma = bins[(size_t) centre + 1];
        const float delta = (float) (k - centre);
        float level = beta + 0.5f * delta * (gamma - alpha) + 0.5f * delta * delta * (alpha - 2.0f * beta + gamma);
        level = juce::jlimit(juce::jmin(alpha, beta, gamma), juce::jmax(alpha, beta, gamma), level);

        // Every bin, and every peak top, inside this point's span.
        while (nextBin < numBins && nextBin * binWidth < low)
            ++nextBin;
        for (int b = nextBin; b < numBins && b * binWidth < high; ++b)
            level = juce::jmax(level, bins[(size_t) b]);

        while (nextPeak < peaks.size() && peaks[nextPeak].frequency < low)
            ++nextPeak;
        for (size_t p = nextPeak; p < peaks.size() && peaks[p].frequency < high; ++p)
            level = juce::jmax(level, peaks[p].level);

        levelsDb[i] = level;
    }
}

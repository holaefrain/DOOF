#include "AnalyzerTap.h"

AnalyzerTap::AnalyzerTap()
{
    for (auto& buffer : buffers)
        buffer.assign((size_t) kCapacity, 0.0f);
}

void AnalyzerTap::push(const float* inputLeft, const float* inputRight, const float* outputLeft, const float* outputRight,
                       int numSamples, const int* hitOffsets, int numHits) noexcept
{
    if (! isActive() || numSamples <= 0)
        return;

    // Hits first, at the position the span starts at, so a hit is never queued after a frame that
    // has already passed it.
    for (int h = 0; h < numHits; ++h)
    {
        if (hitFifo.getFreeSpace() < 1)
            break;

        const auto scope = hitFifo.write(1);
        const int index = scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2;
        hits[(size_t) index] = written + hitOffsets[h];
    }

    if (fifo.getFreeSpace() < numSamples)
    {
        dropped.fetch_add(numSamples, std::memory_order_relaxed);
        return;
    }

    const float* sources[kNumChannels] { inputLeft, inputRight, outputLeft, outputRight };
    const auto scope = fifo.write(numSamples);

    for (int c = 0; c < kNumChannels; ++c)
    {
        auto* destination = buffers[(size_t) c].data();
        if (scope.blockSize1 > 0)
            std::copy(sources[c], sources[c] + scope.blockSize1, destination + scope.startIndex1);
        if (scope.blockSize2 > 0)
            std::copy(sources[c] + scope.blockSize1, sources[c] + scope.blockSize1 + scope.blockSize2,
                      destination + scope.startIndex2);
    }

    written += numSamples;
}

int AnalyzerTap::read(float* const* destinations, int maxSamples) noexcept
{
    const auto scope = fifo.read(juce::jmin(maxSamples, fifo.getNumReady()));

    for (int c = 0; c < kNumChannels; ++c)
    {
        const auto* source = buffers[(size_t) c].data();
        if (scope.blockSize1 > 0)
            std::copy(source + scope.startIndex1, source + scope.startIndex1 + scope.blockSize1, destinations[c]);
        if (scope.blockSize2 > 0)
            std::copy(source + scope.startIndex2, source + scope.startIndex2 + scope.blockSize2,
                      destinations[c] + scope.blockSize1);
    }

    const int count = scope.blockSize1 + scope.blockSize2;
    readPosition += count;
    return count;
}

bool AnalyzerTap::popHit(std::int64_t& position) noexcept
{
    if (hitFifo.getNumReady() < 1)
        return false;

    const auto scope = hitFifo.read(1);
    position = hits[(size_t) (scope.blockSize1 > 0 ? scope.startIndex1 : scope.startIndex2)];
    return true;
}

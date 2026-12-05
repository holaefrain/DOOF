#pragma once
#include <juce_core/juce_core.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

// AnalyzerTap — how the analyzer's audio leaves the audio thread (Phase 8, §7.2).
//
// The audio thread only copies samples in: the Output EQ's input and output, both channels, into
// a lock-free single-producer single-consumer queue, plus the stream position of every hit (a
// note-on, from Phase 10 a TRIGGER detection). The FFTs and everything else happen on the message
// thread, in Analyzer. When the queue is full - the GUI stalled, say - the audio thread drops that
// span and carries on; it never waits (§2's cardinal rule, and §6 Phase 8's "no audio-thread
// blocking"). It costs nothing while inactive, which it is unless the EQ page is showing.
//
// Positions are counted in samples written: the consumer counts samples read, so the two agree
// on where a hit falls however the reads and writes interleave. A dropped span is not counted,
// so a hit inside one lands a span early - harmless, and only when the GUI has fallen behind.
//
// Owned by the processor, which outlives every editor; the queue is allocated once, at
// construction, and never reallocated, so a reader can never see it move.
class AnalyzerTap
{
public:
    static constexpr int kNumChannels = 4;   // input L, input R, output L, output R
    static constexpr int kCapacity    = 1 << 16;
    static constexpr int kMaxHits     = 64;

    AnalyzerTap();

    // Message thread: switched on by the EQ page while it shows. The audio thread sees it at its
    // next push.
    void setActive(bool shouldBeActive) noexcept { active.store(shouldBeActive, std::memory_order_release); }
    bool isActive() const noexcept               { return active.load(std::memory_order_acquire); }

    // Set by prepareToPlay; the analyzer sizes its FFT from it.
    void setSampleRate(double rate) noexcept { sampleRate.store(rate, std::memory_order_release); }
    double getSampleRate() const noexcept    { return sampleRate.load(std::memory_order_acquire); }

    // Audio thread. One span of the Output EQ's input and output, and the hits in it as offsets
    // from the span's first sample (the caller adds any latency between the note-on and the tap).
    void push(const float* inputLeft, const float* inputRight, const float* outputLeft, const float* outputRight,
              int numSamples, const int* hitOffsets, int numHits) noexcept;

    // Message thread (the one consumer). read() copies up to maxSamples per channel into the four
    // destinations and returns how many; nextReadPosition() is the stream position of the next
    // sample read() will return. popHit() hands back hit positions in the order they were pushed.
    int read(float* const* destinations, int maxSamples) noexcept;
    int getNumReady() const noexcept { return fifo.getNumReady(); }
    std::int64_t nextReadPosition() const noexcept { return readPosition; }
    bool popHit(std::int64_t& position) noexcept;

    // Audio-thread counters, for tests: samples dropped because the queue was full.
    std::int64_t getNumDropped() const noexcept { return dropped.load(std::memory_order_relaxed); }

private:
    juce::AbstractFifo fifo { kCapacity };
    std::array<std::vector<float>, kNumChannels> buffers;

    juce::AbstractFifo hitFifo { kMaxHits };
    std::array<std::int64_t, kMaxHits> hits {};

    std::atomic<bool> active { false };
    std::atomic<double> sampleRate { 44100.0 };
    std::atomic<std::int64_t> dropped { 0 };

    std::int64_t written = 0;        // audio thread only
    std::int64_t readPosition = 0;   // consumer only

    JUCE_DECLARE_NON_COPYABLE(AnalyzerTap)
};

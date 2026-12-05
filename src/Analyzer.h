#pragma once
#include "AnalyzerTap.h"
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <memory>
#include <vector>

// Analyzer — the EQ page's spectrum, computed on the message thread (Phase 8, §7.2).
//
// Reads what AnalyzerTap queued and keeps three traces, each a level in dB per FFT bin:
//   - the output trace: what leaves the Output EQ.
//   - the input trace: what enters it.
//   - the peak hold: the highest level the output reached at each frequency during the current
//     hit, cleared at each new hit, built only from that hit's own audio (user decision
//     2026-12-05) - a frame that straddles the hit's start is analysed again with everything
//     before the start zeroed, so the previous hit's tail never leaks in.
// Each trace takes, per bin, the louder of left and right, so out-of-phase or one-sided content
// (a reverb, a ping-pong delay) never cancels or reads low.
//
// Resolution (user decision 2026-12-05): 8192 points at 44.1/48 kHz, doubled at 88.2/96 kHz and
// again above, so the spacing stays ~6 Hz; Hann window; a new frame every eighth of that (~21 ms,
// 87.5% overlap). Calibrated so a sine reads its own peak level: full scale is 0 dB.
//
// Ballistics: the live traces rise at once and fall at kFallDbPerSecond, on wall-clock time, so they
// also fall when no audio arrives at all; the peak hold doesn't fall.
//
// Created and owned by the EQ page, so it exists only while an editor does (§2's editor lifecycle).
class Analyzer
{
public:
    enum class Trace { input, output, peakHold };

    static constexpr float kFloorDb = -120.0f;
    static constexpr float kFallDbPerSecond = 40.0f;

    explicit Analyzer(AnalyzerTap& tap);

    // Throws away whatever is queued and empties every trace: the page has just been shown, and
    // what was queued before is stale.
    void restart();

    // Reads everything new from the tap, analyses every frame it completes, and lets the live
    // traces fall by elapsedSeconds' worth.
    void update(double elapsedSeconds);

    // A trace's level at each of numPoints frequencies (ascending), for drawing. Each point covers
    // the span half-way to its neighbours and shows the highest level in it - a bin, or a peak's
    // interpolated top - so a narrow peak is never drawn short whatever the display's width.
    void buildCurve(Trace trace, const double* frequencies, int numPoints, float* levelsDb) const;

    double getSampleRate() const noexcept { return sampleRate; }
    int getFftSize() const noexcept { return fftSize; }
    double getBinWidth() const noexcept { return sampleRate / fftSize; }

    // The last analysed level per bin, for tests.
    const std::vector<float>& getBins(Trace trace) const noexcept;

    // FFT order for a sample rate: 13 (8192) up to 50 kHz, 14 up to 100 kHz, 15 above.
    static int fftOrderFor(double sampleRate) noexcept;

private:
    void configure(double rate);
    void consume(const float* const* channels, int numSamples);
    void analyseFrame();
    void spectrumOf(int channel, std::int64_t zeroBefore, std::vector<float>& levelsDb);

    AnalyzerTap& tap;

    double sampleRate = 0.0;
    int fftSize = 0, hop = 0;
    std::unique_ptr<juce::dsp::FFT> fft;
    std::vector<float> window, fftData, scratchLeft, scratchRight;
    float levelScale = 1.0f;   // 2 / sum(window): a sine's bin reads its amplitude

    // The last fftSize samples of each tap channel, as a ring.
    std::array<std::vector<float>, AnalyzerTap::kNumChannels> rings;
    int ringPosition = 0;
    int samplesSinceFrame = 0;
    std::int64_t streamPosition = 0;   // of the next sample consumed

    std::vector<float> inputTrace, outputTrace, peakHold, frameLevels;
    std::vector<std::int64_t> pendingHits;
    std::int64_t currentHit = -1;      // the hit the peak hold belongs to; -1 before the first

    std::array<std::vector<float>, AnalyzerTap::kNumChannels> readBuffers;

    JUCE_DECLARE_NON_COPYABLE(Analyzer)
};

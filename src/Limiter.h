#pragma once
#include <juce_audio_basics/juce_audio_basics.h>
#include <atomic>
#include <cstdint>
#include <vector>

// Limiter — the output stage's brickwall limiter (Phase 9, §3.9), the last stage of the kick.
//
// In order, on the stereo signal after the Output EQ and the DC blocker:
//   - Limiter drive pushes the kick into the limiter.
//   - The limiter holds (drive x kick) at or below full scale. Sample peaks, both channels sharing
//     one gain (user decisions 2026-12-08). The gain eases down across the lookahead so it is fully
//     down exactly at the peak, stays down for the limiter hold, then recovers with the release
//     time constant, in dB. A final clamp at full scale catches rounding and the moment after a
//     lookahead change.
//   - The output level scales the result, so with the limiter fully on no output sample is ever
//     louder than the output level at that moment.
//
// Turning the limiter off bypasses the drive and the limiter together; the output level always
// applies. On/off crossfades over 20 ms, so switching mid-kick doesn't click; the guarantee holds
// whenever the limiter is fully on. Both paths are delayed by the lookahead, so on/off never moves
// the kick in time: the latency is the lookahead, on or off.
//
// A kick that never reaches the limit passes bit-identically: the gain stays exactly 1 until the
// limiter has to act, and comes back to exactly 1 once it has recovered.
namespace Limiter
{
    // Ranges and defaults (user decisions 2026-12-08 and 2026-12-11).
    constexpr float kMinDriveDb = -12.0f, kMaxDriveDb = 24.0f, kDefaultDriveDb = 0.0f;
    constexpr float kMaxHoldMs = 100.0f, kDefaultHoldMs = 20.0f;
    constexpr float kMinReleaseMs = 1.0f, kMaxReleaseMs = 1000.0f, kDefaultReleaseMs = 50.0f;
    constexpr float kMaxLookaheadMs = 10.0f, kDefaultLookaheadMs = 2.0f;

    constexpr double kGlideSeconds = 0.02;   // drive and output level, like the FX controls
    constexpr double kSwitchSeconds = 0.02;  // the on/off crossfade

    // The lookahead in whole samples: the limiter's latency.
    int lookaheadSamples(double lookaheadMs, double sampleRate) noexcept;

    // Display text for the limiter's controls and the output level, as their parameters report it.
    // The parsers accept what the text functions print, and bare numbers.
    juce::String decibelText(double db);                      // "+3.0 dB", "0.0 dB", "-12.0 dB"
    juce::String millisecondText(double ms);                  // "2.00 ms", "20.0 ms", "100 ms", "1.00 s"
    double millisecondsFromText(const juce::String& text);    // "20", "20 ms", "1 s"
    juce::String outputLevelText(double gain);                // the linear output level in dB: "-1.9 dB", "-inf dB"
    double outputLevelFromText(const juce::String& text);     // dB back to a gain, 0 to 1

    struct Params
    {
        bool on = true;
        float driveDb = kDefaultDriveDb;
        float holdMs = kDefaultHoldMs;
        float releaseMs = kDefaultReleaseMs;
        float lookaheadMs = kDefaultLookaheadMs;
        float outputGain = 0.8f;   // linear, the output level (sub.gain)
    };

    // What the meters show, handed from the audio thread to the editor's poll. The audio thread
    // folds each block into the running maxima; take() returns them and starts again. The clip light
    // latches until clearClip().
    class Meters
    {
    public:
        struct Reading
        {
            float input = 0.0f;        // the loudest sample reaching the limiter (after drive when on)
            float minGain = 1.0f;      // the deepest gain reduction applied, as a gain
            float outputLeft = 0.0f, outputRight = 0.0f;
        };

        void publish(float input, float minGain, float outputLeft, float outputRight, bool clipped) noexcept;
        Reading take() noexcept;

        bool hasClipped() const noexcept { return clip.load(std::memory_order_relaxed); }
        void clearClip() noexcept { clip.store(false, std::memory_order_relaxed); }

    private:
        static void raise(std::atomic<float>& value, float candidate) noexcept;
        static void lower(std::atomic<float>& value, float candidate) noexcept;

        std::atomic<float> inputPeak { 0.0f }, gain { 1.0f }, leftPeak { 0.0f }, rightPeak { 0.0f };
        std::atomic<bool> clip { false };
    };

    class Engine
    {
    public:
        // Message thread, audio stopped: sizes every buffer for this rate's longest lookahead and
        // hold, and sets the latency from params. The first block after it starts where its
        // parameters say, with no glide or fade.
        void prepare(double sampleRate, const Params& params);

        // Clears the delay and every gain state.
        void reset() noexcept;

        // Audio thread. Processes left/right in place. Allocates nothing, waits on nothing.
        void process(float* left, float* right, int numSamples, const Params& params) noexcept;

        // The lookahead in use, in samples - the limiter's latency. Readable from any thread.
        int getLatencySamples() const noexcept { return latency.load(std::memory_order_relaxed); }

        Meters& getMeters() noexcept { return meters; }

        // The gain the limiter applied to the last sample (1 = none), for tests.
        double getCurrentGain() const noexcept { return gain; }

        // How many samples the final clamp has changed by more than rounding since prepare - only
        // ever right after a lookahead change. For tests: the gain itself keeps the limit.
        std::int64_t getClampedCount() const noexcept { return clamped; }

    private:
        void updateTargets(const Params& params) noexcept;
        void clearGainState() noexcept;

        double sampleRate = 44100.0;
        bool jumpNext = true;

        // The lookahead (L) and hold (H) in samples. The gain for a sample is the boxcar average,
        // over the L+1 samples ending at it, of the deepest gain the window [it - H, it + L] needs.
        int lookahead = 0, hold = 0;
        std::atomic<int> latency { 0 };
        double releaseCoefficient = 0.0;    // per sample, on the gain's natural log

        juce::SmoothedValue<float, juce::ValueSmoothingTypes::Multiplicative> drive;
        juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> output, presence;   // presence: 0 off, 1 on
        bool onTarget = true;

        // The delay: what was driven into the limiter, and what bypasses it.
        std::vector<float> drivenLeft, drivenRight, dryLeft, dryRight;
        int delayCapacity = 1, delayWrite = 0;

        // The sliding minimum of the needed gain over the hold-and-lookahead window, as a ring of
        // (sample index, gain) kept in ascending order of gain.
        std::vector<std::int64_t> minIndex;
        std::vector<double> minValue;
        int minCapacity = 1, minHead = 0, minSize = 0;
        std::int64_t sampleIndex = 0;

        // The boxcar over the lookahead, of each window minimum's reduction (1 - gain). nonZero
        // counts the reductions in it, so the sum is exactly zero, and the gain exactly 1, once
        // they have all left.
        std::vector<double> boxcar;
        int boxcarCapacity = 1, boxcarWrite = 0, nonZero = 0;
        double boxcarSum = 0.0;

        double gain = 1.0, logGain = 0.0;
        double lastTarget = 1.0, lastLogTarget = 0.0;
        std::int64_t clamped = 0;

        Meters meters;
    };
}

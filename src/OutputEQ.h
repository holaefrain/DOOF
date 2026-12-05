#pragma once
#include "OutputEQDesign.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <array>

// OutputEQ::Engine — the Output EQ on the audio thread (Phase 8, §7.2).
//
// Up to eight bands in series, run on the stereo signal after the Master channel; both channels
// get the same filters (user decision 2026-12-05). Filters run in double precision: a 20 Hz shelf
// at 192 kHz needs more than float's 24 bits to keep its pole where the design put it.
//
// Every change is click-free:
//   - frequency, gain and Q glide over 20 ms (the FX controls' kSmoothingSeconds); while one is
//     moving, the band's filter is redesigned every 16 samples.
//   - a band coming into or out of use - switched on or off, the band count or the EQ's On
//     switch, a bell or shelf leaving or reaching 0 dB - fades against the dry signal over 10 ms.
//   - a change of type or slope, which no glide can bridge, fades the band out to dry, swaps the
//     filter, and fades it back in.
//
// A band out of use costs nothing and touches nothing. With every band out of use - the default,
// since a new patch's bands are all flat - process() returns without reading the samples, so the
// output is bit-identical to no EQ at all.
namespace OutputEQ
{
    struct BandParams
    {
        bool on = true;
        BandType type = BandType::bell;
        double frequency = 1000.0;
        double gainDb = 0.0;
        double q = 1.0;
        Slope slope = Slope::db24;
    };

    struct Params
    {
        bool on = true;
        int bandCount = 4;
        std::array<BandParams, kMaxBands> bands {};
    };

    class Engine
    {
    public:
        Engine();

        // Message thread, audio stopped. Allocates nothing; the first block after it starts every
        // band where its parameters say, with no glide or fade.
        void prepare(double sampleRate) noexcept;

        // Clears every filter's state and jumps to the targets on the next block.
        void reset() noexcept;

        // Audio thread. Filters left/right in place.
        void process(float* left, float* right, int numSamples, const Params& params) noexcept;

        // Whether a band is in the signal path (in use, or fading). For tests and the CPU check.
        bool isBandActive(int band) const noexcept;
        bool isActive() const noexcept;

        static constexpr double kGlideSeconds = 0.02;
        static constexpr double kFadeSeconds  = 0.01;
        static constexpr int kRedesignInterval = 16;

    private:
        struct Band
        {
            // What the running filter is built from. Type and slope change only at the bottom of a
            // fade, which is also when a pending change is applied.
            BandType type = BandType::bell;
            Slope slope = Slope::db24;
            bool engaged = false;               // in use, per this block's parameters
            bool structureChangePending = false;
            BandType pendingType = BandType::bell;
            Slope pendingSlope = Slope::db24;

            juce::SmoothedValue<double, juce::ValueSmoothingTypes::Multiplicative> frequency, q;
            juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> gainDb;
            juce::SmoothedValue<double, juce::ValueSmoothingTypes::Linear> presence;  // 0 = dry, 1 = filtered

            Design design;
            std::array<std::array<double, 2>, kMaxSections> stateL {}, stateR {};

            void clearState() noexcept;
            void redesign(double sampleRate) noexcept;
            bool isGliding() const noexcept;
            bool isRunning() const noexcept;   // in the path: present, or fading in or out
        };

        void updateTargets(const Params& params) noexcept;
        static void runSections(Band& band, double& l, double& r) noexcept;

        std::array<Band, kMaxBands> bands;
        double sampleRate = 44100.0;
        bool jumpNext = true;
    };
}

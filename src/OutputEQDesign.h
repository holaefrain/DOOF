#pragma once
#include <juce_core/juce_core.h>
#include <array>

// OutputEQDesign — the Output EQ's band catalogue and its filter design (Phase 8, §7.2).
//
// The Output EQ sits after the Master channel and shapes the whole kick (GLOSSARY.md). It has
// eight bands, of which its band count (3, 4 or 8) are in use. Every band has the same controls:
// a type, frequency, gain, Q and, for the cuts, a slope.
//
// Bells and shelves are analog-matched ("decramped", user decision 2026-12-05): their poles are
// the analog prototype's mapped exactly (impulse invariance), and the numerator is matched in
// magnitude to the analog curve at DC, at the band frequency, and at Nyquist (a bell) or the
// shelf's own zero frequency (a shelf). Plain bilinear
// ("cookbook") biquads squeeze a bell or shelf narrower and lopsided as it nears Nyquist; these
// follow the analog curve up there instead. The design is a cut's reciprocal where that puts the
// filter's narrow feature in its poles rather than in its matched numerator - a cut bell is the
// inverse of the boost, a high shelf is built from its cut side - which is what keeps the match
// close. Measured at 44.1 kHz (dev-log 2026-12-05): bells within 1 dB of analog set below 10 kHz
// and 2 dB to 16 kHz; shelves within 1 dB up to Q 1.4 and 2 dB at Q 2; and every bell and shelf
// closer to analog than the cookbook's.
//
// The cuts are Butterworth cascades by the bilinear transform: a cut has no top-octave shape to
// lose, and at Q 0.71 every slope is -3 dB at its corner. The notch has exactly mapped poles and its
// zeros on the unit circle at the band frequency, so it is fully deep there.
//
// Everything here is minimum phase and adds no latency. juce_core only, so DOOFTests can use it.
namespace OutputEQ
{
    constexpr int kMaxBands    = 8;
    constexpr int kMaxSections = 4;   // a 48 dB/octave cut: four second-order sections

    // A band's type. Stored as a choice index, so the list is append-only and never reordered
    // (user decision 2026-12-05).
    enum class BandType { bell, lowShelf, highShelf, lowCut, highCut, notch };
    constexpr int kNumBandTypes = 6;
    juce::StringArray bandTypeChoices();

    // A cut's slope, likewise a stored choice index.
    enum class Slope { db12, db24, db48 };
    constexpr int kNumSlopes = 3;
    juce::StringArray slopeChoices();

    // The band count's choices and their values; a new patch starts at 4 (user decision 2026-12-05).
    juce::StringArray bandCountChoices();
    int bandCountFromIndex(int choiceIndex) noexcept;
    constexpr int kDefaultBandCountIndex = 1;

    constexpr double kMinFrequency = 20.0;
    constexpr double kMaxFrequency = 20000.0;
    constexpr double kMaxGainDb    = 18.0;
    constexpr double kMinQ         = 0.1;
    constexpr double kMaxQ         = 18.0;
    constexpr double kFlatQ        = 0.70710678118654752; // a shelf with no bump, a cut with no peak

    struct BandSettings
    {
        BandType type    = BandType::bell;
        double frequency = 1000.0;
        double gainDb    = 0.0;
        double q         = 1.0;
        Slope slope      = Slope::db24;
    };

    // Each band's fixed starting point, ordered so the first three and the first four are each a
    // sensible EQ on their own (user decision 2026-12-05): Low Shelf 60 Hz, Bell 250 Hz, High Shelf
    // 8 kHz, Bell 2.5 kHz, then Bells at 120 Hz, 600 Hz, 1.2 kHz and 5 kHz - all flat.
    BandSettings defaultBand(int band) noexcept;

    bool usesGain(BandType type) noexcept;    // bells and shelves
    bool usesSlope(BandType type) noexcept;   // the two cuts

    // A band that would change nothing at all: a bell or shelf at exactly 0 dB. The engine skips
    // such a band entirely, which is what keeps a flat Output EQ bit-identical to no EQ.
    bool isFlat(const BandSettings& band) noexcept;

    int numSections(BandType type, Slope slope) noexcept;

    // One second-order section, normalised so a0 = 1:
    //   H(z) = (b0 + b1 z^-1 + b2 z^-2) / (1 + a1 z^-1 + a2 z^-2)
    struct Section
    {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    };

    struct Design
    {
        std::array<Section, kMaxSections> sections {};
        int numSections = 0;
    };

    // The digital filter for one band at this sample rate. Pure and allocation-free: the engine
    // calls it on the audio thread while a control glides, and the EQ page to draw the curve.
    // The frequency is clamped to [20 Hz, 0.48 x sample rate].
    Design design(const BandSettings& band, double sampleRate) noexcept;

    // |H| of a design at hz, and in dB.
    double magnitude(const Design& design, double hz, double sampleRate) noexcept;
    double magnitudeDb(const Design& design, double hz, double sampleRate) noexcept;

    // |H| of the analog prototype a band describes, at hz - what the design is measured against.
    double analogMagnitude(const BandSettings& band, double hz) noexcept;

    // Display text, shared by the parameters (and so the host's automation lanes) and the EQ page:
    // "60.0 Hz" / "2.50 kHz", "+3.0 dB", "0.71". The parsers accept what the text functions print,
    // and bare numbers ("2.5k", "2500").
    juce::String frequencyText(double hz);
    juce::String gainText(double db);
    juce::String qText(double q);
    double frequencyFromText(const juce::String& text);
}

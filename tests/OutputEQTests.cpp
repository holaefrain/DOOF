// Phase 8 — the Output EQ: its band catalogue, the analog-matched filter design, and the engine.
// The analyzer's own tests are in AnalyzerTests.cpp; the processor, page and §6 verify checks are
// in IntegrationTests.cpp.

#include <juce_core/juce_core.h>
#include "OutputEQ.h"
#include <cmath>
#include <vector>

namespace Phase8Helpers
{
    constexpr double kPi = 3.14159265358979323846;

    inline std::vector<double> logSpaced(double from, double to, int count)
    {
        std::vector<double> v;
        for (int i = 0; i < count; ++i)
            v.push_back(from * std::pow(to / from, (double) i / (count - 1)));
        return v;
    }

    inline OutputEQ::BandSettings band(OutputEQ::BandType type, double hz, double gainDb = 0.0, double q = 1.0,
                                       OutputEQ::Slope slope = OutputEQ::Slope::db24)
    {
        OutputEQ::BandSettings b;
        b.type = type;
        b.frequency = hz;
        b.gainDb = gainDb;
        b.q = q;
        b.slope = slope;
        return b;
    }

    // The cookbook (bilinear) bell and shelves - what the matched design is measured against.
    inline OutputEQ::Design cookbook(const OutputEQ::BandSettings& b, double sampleRate)
    {
        const double A = std::pow(10.0, b.gainDb / 40.0);
        const double w0 = 2.0 * kPi * b.frequency / sampleRate;
        const double c = std::cos(w0), alpha = std::sin(w0) / (2.0 * b.q);
        double b0, b1, b2, a0, a1, a2;

        if (b.type == OutputEQ::BandType::bell)
        {
            b0 = 1.0 + alpha * A; b1 = -2.0 * c; b2 = 1.0 - alpha * A;
            a0 = 1.0 + alpha / A; a1 = -2.0 * c; a2 = 1.0 - alpha / A;
        }
        else
        {
            const double t = 2.0 * std::sqrt(A) * alpha;
            const double s = b.type == OutputEQ::BandType::lowShelf ? 1.0 : -1.0;
            b0 = A * ((A + 1.0) - s * (A - 1.0) * c + t);
            b1 = s * 2.0 * A * ((A - 1.0) - s * (A + 1.0) * c);
            b2 = A * ((A + 1.0) - s * (A - 1.0) * c - t);
            a0 = (A + 1.0) + s * (A - 1.0) * c + t;
            a1 = -s * 2.0 * ((A - 1.0) + s * (A + 1.0) * c);
            a2 = (A + 1.0) + s * (A - 1.0) * c - t;
        }

        OutputEQ::Design d;
        d.numSections = 1;
        d.sections[0] = { b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0 };
        return d;
    }

    // The worst |design - analog| in dB across 20 Hz - 20 kHz.
    inline double worstAnalogError(const OutputEQ::Design& d, const OutputEQ::BandSettings& b, double sampleRate)
    {
        static const auto frequencies = logSpaced(20.0, 20000.0, 300);
        double worst = 0.0;
        for (double f : frequencies)
            worst = std::max(worst, std::abs(OutputEQ::magnitudeDb(d, f, sampleRate)
                                             - 20.0 * std::log10(OutputEQ::analogMagnitude(b, f))));
        return worst;
    }

    inline bool isStable(const OutputEQ::Section& s)
    {
        return std::isfinite(s.b0) && std::isfinite(s.b1) && std::isfinite(s.b2)
            && std::isfinite(s.a1) && std::isfinite(s.a2)
            && std::abs(s.a2) < 1.0 && std::abs(s.a1) < 1.0 + s.a2;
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

    inline std::vector<float> sine(double hz, double sampleRate, int samples, double amplitude = 0.5)
    {
        std::vector<float> v((size_t) samples);
        for (int n = 0; n < samples; ++n)
            v[(size_t) n] = (float) (amplitude * std::sin(2.0 * kPi * hz * n / sampleRate));
        return v;
    }

    inline OutputEQ::Params defaultParams()
    {
        OutputEQ::Params p;
        for (int b = 0; b < OutputEQ::kMaxBands; ++b)
        {
            const auto d = OutputEQ::defaultBand(b);
            auto& bp = p.bands[(size_t) b];
            bp.type = d.type;
            bp.frequency = d.frequency;
            bp.gainDb = d.gainDb;
            bp.q = d.q;
            bp.slope = d.slope;
        }
        return p;
    }

    struct Stereo
    {
        std::vector<float> left, right;
    };

    // Runs input through the engine in blocks, calling perBlock(blockIndex, params) before each.
    inline Stereo run(OutputEQ::Engine& eq, const std::vector<float>& input, OutputEQ::Params params,
                      const std::function<void(int, OutputEQ::Params&)>& perBlock = nullptr, int block = 256)
    {
        Stereo out { input, input };
        for (int start = 0, index = 0; start < (int) input.size(); start += block, ++index)
        {
            if (perBlock)
                perBlock(index, params);
            const int n = std::min(block, (int) input.size() - start);
            eq.process(out.left.data() + start, out.right.data() + start, n, params);
        }
        return out;
    }

    inline float worstStep(const std::vector<float>& x, size_t from = 1)
    {
        float worst = 0.0f;
        for (size_t i = std::max<size_t>(1, from); i < x.size(); ++i)
            worst = std::max(worst, std::abs(x[i] - x[i - 1]));
        return worst;
    }
}

// Phase8DesignTest — the band catalogue and the filter design, checked against the analog curves.
class Phase8DesignTest : public juce::UnitTest
{
public:
    Phase8DesignTest() : juce::UnitTest("Phase8Design") {}

    void runTest() override
    {
        using namespace Phase8Helpers;
        using OutputEQ::BandType;
        using OutputEQ::Slope;

        beginTest("(a) The catalogue: six band types and three slopes for good, band counts 3/4/8, and each band's starting point");
        {
            // Stored choice indices: these lists can grow but never reorder.
            expect(OutputEQ::bandTypeChoices() == juce::StringArray { "Bell", "Low Shelf", "High Shelf", "Low Cut", "High Cut", "Notch" });
            expect(OutputEQ::slopeChoices() == juce::StringArray { "12 dB/oct", "24 dB/oct", "48 dB/oct" });
            expect(OutputEQ::bandCountChoices() == juce::StringArray { "3", "4", "8" });
            expectEquals(OutputEQ::bandCountFromIndex(0), 3);
            expectEquals(OutputEQ::bandCountFromIndex(1), 4);
            expectEquals(OutputEQ::bandCountFromIndex(2), 8);
            expectEquals(OutputEQ::bandCountFromIndex(OutputEQ::kDefaultBandCountIndex), 4);

            const BandType types[] { BandType::lowShelf, BandType::bell, BandType::highShelf, BandType::bell,
                                     BandType::bell, BandType::bell, BandType::bell, BandType::bell };
            const double hz[] { 60.0, 250.0, 8000.0, 2500.0, 120.0, 600.0, 1200.0, 5000.0 };
            for (int b = 0; b < OutputEQ::kMaxBands; ++b)
            {
                const auto d = OutputEQ::defaultBand(b);
                expect(d.type == types[b], "Band " + juce::String(b + 1) + " type");
                expectWithinAbsoluteError(d.frequency, hz[b], 1.0e-9);
                expect(OutputEQ::isFlat(d), "Every band starts flat");
                expectWithinAbsoluteError(d.q, d.type == BandType::bell ? 1.0 : OutputEQ::kFlatQ, 1.0e-12);
                expect(d.slope == Slope::db24);
            }
        }

        beginTest("(b) At each band's frequency the gain is what the control says, within 0.1 dB, at 44.1, 48 and 96 kHz");
        {
            int checked = 0;
            for (double sr : { 44100.0, 48000.0, 96000.0 })
                for (double f : logSpaced(20.0, 20000.0, 25))
                    for (double q : { 0.1, 0.3, 0.71, 1.0, 2.0, 4.0, 10.0, 18.0 })
                    {
                        for (double g : { -18.0, -12.0, -6.0, -1.0, 1.0, 6.0, 12.0, 18.0 })
                        {
                            const auto bell = band(BandType::bell, f, g, q);
                            expectWithinAbsoluteError(OutputEQ::magnitudeDb(OutputEQ::design(bell, sr), f, sr), g, 0.1,
                                                      "Bell " + juce::String(f) + " Hz Q " + juce::String(q) + " " + juce::String(g) + " dB");

                            // A shelf's corner is where it reaches half its gain.
                            for (auto type : { BandType::lowShelf, BandType::highShelf })
                            {
                                const auto shelf = band(type, f, g, q);
                                expectWithinAbsoluteError(OutputEQ::magnitudeDb(OutputEQ::design(shelf, sr), f, sr), g / 2.0, 0.1,
                                                          (type == BandType::lowShelf ? "Low" : "High") + juce::String(" shelf ")
                                                              + juce::String(f) + " Hz Q " + juce::String(q) + " " + juce::String(g) + " dB");
                            }
                            checked += 3;
                        }

                        const auto notch = band(BandType::notch, f, 0.0, q);
                        expectLessThan(OutputEQ::magnitudeDb(OutputEQ::design(notch, sr), f, sr), -40.0, "Notch at its frequency");
                        ++checked;
                    }

            // Cuts at Q 0.71: Butterworth, so -3 dB at the corner at every slope.
            for (double sr : { 44100.0, 48000.0, 96000.0 })
                for (double f : logSpaced(20.0, 20000.0, 25))
                    for (auto type : { BandType::lowCut, BandType::highCut })
                        for (auto slope : { Slope::db12, Slope::db24, Slope::db48 })
                        {
                            const auto cut = band(type, f, 0.0, OutputEQ::kFlatQ, slope);
                            expectWithinAbsoluteError(OutputEQ::magnitudeDb(OutputEQ::design(cut, sr), f, sr), -3.0103, 0.1);
                            ++checked;
                        }

            logMessage("  " + juce::String(checked) + " band settings checked at their frequency");
        }

        beginTest("(c) Bells and shelves follow the analog curve: the accepted limits (dev-log 2026-12-05), and always closer than the cookbook");
        {
            constexpr double sr = 44100.0;
            const auto bandFrequencies = logSpaced(20.0, 16000.0, 30);
            const double qs[] { 0.1, 0.3, 0.71, 1.0, 1.4, 2.0, 4.0 };
            const double gains[] { -18.0, -12.0, -6.0, -1.0, 1.0, 6.0, 12.0, 18.0 };

            double worstBellLow = 0.0, worstBellHigh = 0.0, worstShelfQ14 = 0.0, worstShelfQ2 = 0.0, worstShelfQ4 = 0.0;
            double worstCookbook = 0.0;
            int notCloser = 0, cases = 0;

            for (auto type : { BandType::bell, BandType::lowShelf, BandType::highShelf })
                for (double f : bandFrequencies)
                    for (double q : qs)
                        for (double g : gains)
                        {
                            const auto b = band(type, f, g, q);
                            const double matched = worstAnalogError(OutputEQ::design(b, sr), b, sr);
                            const double plain = worstAnalogError(cookbook(b, sr), b, sr);
                            worstCookbook = std::max(worstCookbook, plain);
                            ++cases;

                            // Closer than the cookbook wherever the cookbook is off by more than a
                            // hair; below that both are exact for any practical purpose.
                            if (plain > 0.05 && matched > plain)
                            {
                                ++notCloser;
                                logMessage("  not closer: " + OutputEQ::bandTypeChoices()[(int) type] + " " + juce::String(f, 0)
                                           + " Hz Q " + juce::String(q) + " " + juce::String(g) + " dB: matched "
                                           + juce::String(matched, 2) + ", cookbook " + juce::String(plain, 2));
                            }

                            if (type == BandType::bell)
                                (f <= 10000.0 ? worstBellLow : worstBellHigh) = std::max(f <= 10000.0 ? worstBellLow : worstBellHigh, matched);
                            else if (q <= 1.4)
                                worstShelfQ14 = std::max(worstShelfQ14, matched);
                            else if (q <= 2.0)
                                worstShelfQ2 = std::max(worstShelfQ2, matched);
                            else
                                worstShelfQ4 = std::max(worstShelfQ4, matched);
                        }

            logMessage("  worst error vs analog (dB): bells to 10 kHz " + juce::String(worstBellLow, 2)
                       + ", bells 10-16 kHz " + juce::String(worstBellHigh, 2)
                       + ", shelves Q <= 1.4 " + juce::String(worstShelfQ14, 2)
                       + ", shelves Q 2 " + juce::String(worstShelfQ2, 2)
                       + ", shelves Q 4 (reported, not gated) " + juce::String(worstShelfQ4, 2)
                       + "; cookbook worst " + juce::String(worstCookbook, 2) + " over " + juce::String(cases) + " cases");

            expectLessOrEqual(worstBellLow, 1.0, "Bells set up to 10 kHz");
            expectLessOrEqual(worstBellHigh, 2.0, "Bells set 10-16 kHz");
            expectLessOrEqual(worstShelfQ14, 1.0, "Shelves up to Q 1.4");
            expectLessOrEqual(worstShelfQ2, 2.0, "Shelves at Q 2");
            expectEquals(notCloser, 0, "Every case closer to analog than the cookbook");
        }

        beginTest("(d) Every band stays stable everywhere: all types, slopes, the full ranges, 22.05 to 192 kHz");
        {
            int unstable = 0, total = 0;
            for (double sr : { 22050.0, 32000.0, 44100.0, 48000.0, 88200.0, 96000.0, 192000.0 })
                for (double f : logSpaced(20.0, 20000.0, 40))
                    for (double q : { 0.1, 0.3, 0.71, 2.0, 6.0, 18.0 })
                        for (double g : { -18.0, -6.0, -0.1, 0.1, 6.0, 18.0 })
                            for (int t = 0; t < OutputEQ::kNumBandTypes; ++t)
                                for (auto slope : { Slope::db12, Slope::db24, Slope::db48 })
                                {
                                    const auto b = band((BandType) t, f, g, q, slope);
                                    const auto d = OutputEQ::design(b, sr);
                                    bool ok = d.numSections == OutputEQ::numSections(b.type, slope);
                                    for (int s = 0; s < d.numSections; ++s)
                                        ok = ok && isStable(d.sections[(size_t) s]);
                                    ok = ok && std::isfinite(OutputEQ::magnitude(d, 1000.0, sr));
                                    if (! ok && unstable++ < 10)
                                        logMessage("  unstable: type " + juce::String(t) + " " + juce::String(f) + " Hz Q "
                                                   + juce::String(q) + " " + juce::String(g) + " dB at " + juce::String(sr));
                                    ++total;
                                }
            expectEquals(unstable, 0, juce::String(total) + " designs");
        }

        beginTest("(e) The low end keeps its precision: a 20 Hz bell and shelf at 192 kHz land exactly");
        {
            constexpr double sr = 192000.0;
            for (double q : { 0.1, 1.0, 18.0 })
            {
                const auto bell = band(BandType::bell, 20.0, 12.0, q);
                const auto d = OutputEQ::design(bell, sr);
                expectWithinAbsoluteError(OutputEQ::magnitudeDb(d, 20.0, sr), 12.0, 0.01, "Bell at its frequency, Q " + juce::String(q));
                expectWithinAbsoluteError(OutputEQ::magnitudeDb(d, 2000.0, sr), 20.0 * std::log10(OutputEQ::analogMagnitude(bell, 2000.0)), 0.01);
            }

            const auto shelf = band(BandType::lowShelf, 20.0, -12.0, OutputEQ::kFlatQ);
            const auto d = OutputEQ::design(shelf, sr);
            expectWithinAbsoluteError(OutputEQ::magnitudeDb(d, 20.0, sr), -6.0, 0.01, "Low shelf at its corner");
            expectWithinAbsoluteError(OutputEQ::magnitudeDb(d, 1.0, sr), -12.0, 0.05, "Low shelf's plateau");
        }

        beginTest("(f) The text the knobs and automation lanes show reads back as the same value");
        {
            expectEquals(OutputEQ::frequencyText(60.0), juce::String("60.0 Hz"));
            expectEquals(OutputEQ::frequencyText(2500.0), juce::String("2.50 kHz"));
            expectEquals(OutputEQ::frequencyText(250.0), juce::String("250 Hz"));
            expectEquals(OutputEQ::gainText(3.0), juce::String("+3.0 dB"));
            expectEquals(OutputEQ::gainText(-6.26), juce::String("-6.3 dB"));
            expectEquals(OutputEQ::gainText(0.0), juce::String("0.0 dB"));
            expectEquals(OutputEQ::qText(OutputEQ::kFlatQ), juce::String("0.71"));
            expectWithinAbsoluteError(OutputEQ::frequencyFromText("2.50 kHz"), 2500.0, 1.0e-9);
            expectWithinAbsoluteError(OutputEQ::frequencyFromText("2.5k"), 2500.0, 1.0e-9);
            expectWithinAbsoluteError(OutputEQ::frequencyFromText("60 Hz"), 60.0, 1.0e-9);
        }
    }
};

static Phase8DesignTest phase8DesignTest;

// Phase8EngineTest — the Output EQ running: bit-identical when flat, the response it was designed
// for when not, the band count, and every change click-free.
class Phase8EngineTest : public juce::UnitTest
{
public:
    Phase8EngineTest() : juce::UnitTest("Phase8Engine") {}

    void runTest() override
    {
        using namespace Phase8Helpers;
        using OutputEQ::BandType;
        using OutputEQ::Slope;
        constexpr double sr = 44100.0;

        juce::Random random(8);
        std::vector<float> noise(44100);
        for (auto& s : noise)
            s = random.nextFloat() - 0.5f;

        beginTest("(a) A new patch's Output EQ - every band flat - changes nothing, bit for bit, and costs nothing");
        {
            OutputEQ::Engine eq;
            eq.prepare(sr);
            const auto out = run(eq, noise, defaultParams());
            expect(out.left == noise && out.right == noise, "Bit-identical");
            expect(! eq.isActive(), "No band in the path");

            // Every band count, EQ on or off.
            for (int count : { 3, 4, 8 })
                for (bool on : { true, false })
                {
                    auto p = defaultParams();
                    p.bandCount = count;
                    p.on = on;
                    OutputEQ::Engine fresh;
                    fresh.prepare(sr);
                    expect(run(fresh, noise, p).left == noise);
                }
        }

        beginTest("(b) A band set to +6 dB at 1 kHz measures +6 dB at 1 kHz on a running sine, the same on both channels");
        {
            for (double rate : { 44100.0, 48000.0, 96000.0 })
            {
                OutputEQ::Engine eq;
                eq.prepare(rate);
                auto p = defaultParams();
                p.bands[1].frequency = 1000.0;
                p.bands[1].gainDb = 6.0;
                const auto input = sine(1000.0, rate, (int) rate);
                const auto out = run(eq, input, p);
                const size_t from = (size_t) (rate * 0.5), length = (size_t) (rate * 0.4);
                const double gain = 20.0 * std::log10(amplitudeAt(out.left, 1000.0, rate, from, length)
                                                      / amplitudeAt(input, 1000.0, rate, from, length));
                expectWithinAbsoluteError(gain, 6.0, 0.05, "At " + juce::String(rate));
                expect(out.left == out.right, "Linked: identical channels");
            }
        }

        beginTest("(c) The band count decides which bands play: band 5 is silent at 4 bands and plays at 8");
        {
            auto p = defaultParams();
            p.bands[4].gainDb = 12.0;   // band 5: Bell 120 Hz

            OutputEQ::Engine eq;
            eq.prepare(sr);
            p.bandCount = 4;
            expect(run(eq, noise, p).left == noise, "Hidden at 4 bands");

            OutputEQ::Engine eight;
            eight.prepare(sr);
            p.bandCount = 8;
            const auto input = sine(120.0, sr, 44100);
            const auto out = run(eight, input, p);
            const double gain = 20.0 * std::log10(amplitudeAt(out.left, 120.0, sr, 22050, 17640) / amplitudeAt(input, 120.0, sr, 22050, 17640));
            expectWithinAbsoluteError(gain, 12.0, 0.05, "Playing at 8 bands");

            // Dropping back to 3 hides band 5 again and, once its fade is over, leaves the signal
            // exactly as it was.
            OutputEQ::Engine back;
            back.prepare(sr);
            const auto faded = run(back, noise, p, [](int block, OutputEQ::Params& params) { params.bandCount = block < 20 ? 8 : 3; });
            bool exact = true;
            for (size_t i = 20 * 256 + 1024; i < noise.size(); ++i)
                exact = exact && juce::exactlyEqual(faded.left[i], noise[i]);
            expect(exact, "Bit-identical again 10 ms after band 5 leaves");
            expect(! back.isActive());
        }

        beginTest("(d) Every change is click-free: on/off, the EQ's On, band count, type, slope, and gliding controls");
        {
            const auto input = sine(80.0, sr, 44100, 0.5);
            OutputEQ::Engine baseEngine;
            baseEngine.prepare(sr);
            auto base = defaultParams();
            base.bandCount = 8;
            base.bands[0].gainDb = 9.0;    // low shelf +9 at 60 Hz
            base.bands[4].gainDb = 12.0;   // bell +12 at 120 Hz
            // The loudest steady state any of the changes below can reach bounds the tone's own slope.
            const float steadyStep = worstStep(run(baseEngine, input, base).left, 4410);

            struct Change { const char* name; std::function<void(int, OutputEQ::Params&)> apply; };
            const Change changes[] {
                { "band on/off",  [](int b, OutputEQ::Params& p) { p.bands[4].on = (b / 7) % 2 == 0; } },
                { "EQ on/off",    [](int b, OutputEQ::Params& p) { p.on = (b / 7) % 2 == 0; } },
                { "band count",   [](int b, OutputEQ::Params& p) { p.bandCount = (b / 7) % 2 == 0 ? 8 : 4; } },
                { "type",         [](int b, OutputEQ::Params& p) { p.bands[4].type = (b / 7) % 2 == 0 ? BandType::bell : BandType::highCut; } },
                { "slope",        [](int b, OutputEQ::Params& p) { p.bands[4].type = BandType::lowCut;
                                                                   p.bands[4].frequency = 40.0;
                                                                   p.bands[4].slope = (b / 7) % 2 == 0 ? Slope::db12 : Slope::db48; } },
                { "frequency",    [](int b, OutputEQ::Params& p) { p.bands[4].frequency = (b / 7) % 2 == 0 ? 60.0 : 400.0; } },
                { "gain",         [](int b, OutputEQ::Params& p) { p.bands[4].gainDb = (b / 7) % 2 == 0 ? 12.0 : -18.0; } },
                { "Q",            [](int b, OutputEQ::Params& p) { p.bands[4].q = (b / 7) % 2 == 0 ? 0.3 : 8.0; } },
            };

            for (const auto& change : changes)
            {
                // The tone's own slope in each of the two states the change flips between, held
                // steady: a change may move the level, but never step faster than the louder state.
                float reference = steadyStep;
                for (int state : { 0, 7 })
                {
                    OutputEQ::Engine held;
                    held.prepare(sr);
                    reference = std::max(reference, worstStep(run(held, input, base, [&](int, OutputEQ::Params& p) { change.apply(state, p); }).left, 4410));
                }

                OutputEQ::Engine eq;
                eq.prepare(sr);
                const auto out = run(eq, input, base, change.apply);
                const float step = worstStep(out.left, 4410);
                expectLessThan(step, reference * 1.5f, juce::String(change.name) + ": worst step " + juce::String(step, 5)
                                                       + " vs the tone's own " + juce::String(reference, 5));
            }
        }

        beginTest("(e) A type change lands: a bell switched to a high cut ends up as the high cut, not a blend");
        {
            auto p = defaultParams();
            p.bands[1].gainDb = 6.0;
            p.bands[1].frequency = 1000.0;

            OutputEQ::Engine eq;
            eq.prepare(sr);
            const auto input = sine(4000.0, sr, 44100);
            const auto out = run(eq, input, p, [](int block, OutputEQ::Params& params)
            {
                if (block >= 10)
                {
                    params.bands[1].type = BandType::highCut;
                    params.bands[1].slope = Slope::db48;
                }
            });
            const double gain = 20.0 * std::log10(amplitudeAt(out.left, 4000.0, sr, 22050, 17640) / amplitudeAt(input, 4000.0, sr, 22050, 17640));
            const auto expected = OutputEQ::magnitudeDb(OutputEQ::design(band(BandType::highCut, 1000.0, 6.0, 1.0, Slope::db48), sr), 4000.0, sr);
            expectWithinAbsoluteError(gain, expected, 0.1, "A 48 dB high cut at 1 kHz, two octaves up");
        }

        beginTest("(f) The low end in double precision: a +12 dB bell at 20 Hz measures +12 dB at 192 kHz");
        {
            constexpr double rate = 192000.0;
            OutputEQ::Engine eq;
            eq.prepare(rate);
            auto p = defaultParams();
            p.bands[1].frequency = 20.0;
            p.bands[1].gainDb = 12.0;
            p.bands[1].q = 4.0;
            const auto input = sine(20.0, rate, (int) (rate * 3.0));
            const auto out = run(eq, input, p, nullptr, 1024);
            const size_t from = (size_t) (rate * 1.5), length = (size_t) (rate * 1.0);
            const double gain = 20.0 * std::log10(amplitudeAt(out.left, 20.0, rate, from, length) / amplitudeAt(input, 20.0, rate, from, length));
            expectWithinAbsoluteError(gain, 12.0, 0.1);
        }
    }
};

static Phase8EngineTest phase8EngineTest;

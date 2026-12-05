// Phase 8 — the analyzer: the tap that carries audio off the audio thread, and the analysis on the
// message thread - calibration, the traces, peak hold per hit, ballistics, restart. The Output EQ's
// own tests are in OutputEQTests.cpp; the processor and page checks are in IntegrationTests.cpp.

#include <juce_core/juce_core.h>
#include "Analyzer.h"
#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace Phase8AnalyzerHelpers
{
    constexpr double kTwoPi = 6.28318530717958647692;

    // The four channels the tap carries, as whole signals indexed by stream position.
    struct Signals
    {
        explicit Signals(int numSamples)
            : inL((size_t) numSamples), inR((size_t) numSamples), outL((size_t) numSamples), outR((size_t) numSamples) {}

        std::vector<float> inL, inR, outL, outR;
        int length() const { return (int) outL.size(); }
    };

    // Adds a sine at a peak level in dBFS from sample `from` up to `to`, starting at zero phase - the
    // way a kick starts.
    inline void addSine(std::vector<float>& channel, double rate, double hz, double levelDb, int from, int to,
                        float sign = 1.0f)
    {
        const double amplitude = std::pow(10.0, levelDb / 20.0);
        for (int n = from; n < to; ++n)
            channel[(size_t) n] += sign * (float) (amplitude * std::sin(kTwoPi * hz * (n - from) / rate));
    }

    inline void addSineEverywhere(Signals& s, double rate, double hz, double levelDb, int from, int to)
    {
        for (auto* channel : { &s.inL, &s.inR, &s.outL, &s.outR })
            addSine(*channel, rate, hz, levelDb, from, to);
    }

    inline std::vector<double> logGrid(int count, double from = 20.0, double to = 20000.0)
    {
        std::vector<double> grid;
        for (int i = 0; i < count; ++i)
            grid.push_back(from * std::pow(to / from, (double) i / (count - 1)));
        return grid;
    }

    // A tap and its analyzer, as the EQ page has them: active, restarted, read after every block.
    struct Rig
    {
        explicit Rig(double rate)
        {
            tap.setSampleRate(rate);
            tap.setActive(true);
            analyzer = std::make_unique<Analyzer>(tap);
            analyzer->restart();
        }

        // Pushes [from, to) of the signals in audio-sized blocks, with the hits (stream positions)
        // that fall in each block. With update, the analyzer reads after each block, as if the
        // page's timer kept up; no wall-clock time passes, so nothing falls.
        void feed(const Signals& s, const std::vector<int>& hits, int from, int to, bool update = true, int block = 512)
        {
            for (int start = from; start < to; start += block)
            {
                const int count = std::min(block, to - start);
                std::vector<int> offsets;
                for (const int h : hits)
                    if (h >= start && h < start + count)
                        offsets.push_back(h - start);

                const auto index = (size_t) start;
                tap.push(s.inL.data() + index, s.inR.data() + index, s.outL.data() + index, s.outR.data() + index,
                         count, offsets.data(), (int) offsets.size());
                if (update)
                    analyzer->update(0.0);
            }
        }

        // A steady signal, as calibration needs it: the first FFT length fills the window and is
        // then let fall away - the live traces keep the loudest frame, and the frames where the
        // signal switches on spread it across the spectrum - and the rest is analysed whole.
        void feedSteady(const Signals& s)
        {
            const int settle = analyzer->getFftSize();
            feed(s, {}, 0, settle);
            analyzer->update(10.0);
            feed(s, {}, settle, s.length());
        }

        AnalyzerTap tap;
        std::unique_ptr<Analyzer> analyzer;
    };

    struct Found
    {
        double frequency;
        float level;
    };

    // The loudest point of a trace drawn on a grid: where the display would show the peak.
    inline Found peakOf(const Analyzer& analyzer, Analyzer::Trace trace, const std::vector<double>& grid)
    {
        std::vector<float> levels(grid.size());
        analyzer.buildCurve(trace, grid.data(), (int) grid.size(), levels.data());
        const auto loudest = std::max_element(levels.begin(), levels.end());
        return { grid[(size_t) (loudest - levels.begin())], *loudest };
    }

    // The loudest bin of a trace between two frequencies.
    inline float loudestBetween(const Analyzer& analyzer, Analyzer::Trace trace, double low, double high)
    {
        const auto& bins = analyzer.getBins(trace);
        float loudest = Analyzer::kFloorDb;
        for (size_t b = 0; b < bins.size(); ++b)
        {
            const double f = (double) b * analyzer.getBinWidth();
            if (f >= low && f <= high)
                loudest = std::max(loudest, bins[b]);
        }
        return loudest;
    }

    inline bool isAllFloor(const std::vector<float>& bins)
    {
        return std::all_of(bins.begin(), bins.end(), [](float level) { return ! (level > Analyzer::kFloorDb); });
    }
}

// Phase8AnalyzerTest — the analyzer's tap and analysis, fed exactly as the processor and page will.
class Phase8AnalyzerTest : public juce::UnitTest
{
public:
    Phase8AnalyzerTest() : juce::UnitTest("Phase8Analyzer") {}

    void runTest() override
    {
        using namespace Phase8AnalyzerHelpers;
        using Trace = Analyzer::Trace;

        const auto fine = logGrid(4000), display = logGrid(760), narrow = logGrid(100);

        beginTest("(a) A sine reads its own level and frequency: 0, -20 and -40 dBFS at 50 Hz and 1 kHz, 44.1/48/96 kHz, at any display width");
        {
            double worstLevel = 0.0, worstFrequency = 0.0;

            const auto check = [&](double rate, double hz, double levelDb)
            {
                Rig rig(rate);
                const int length = 3 * rig.analyzer->getFftSize();
                Signals s(length);
                addSineEverywhere(s, rate, hz, levelDb, 0, length);
                rig.feedSteady(s);

                for (const auto trace : { Trace::input, Trace::output })
                    for (const auto* grid : { &fine, &display, &narrow })
                    {
                        const auto found = peakOf(*rig.analyzer, trace, *grid);
                        const double levelError = std::abs(found.level - levelDb);
                        worstLevel = std::max(worstLevel, levelError);
                        expect(levelError < 0.5, juce::String(hz) + " Hz at " + juce::String(levelDb) + " dB, "
                                                     + juce::String(rate) + " Hz: reads " + juce::String(found.level, 2)
                                                     + " dB on " + juce::String(grid->size()) + " points");

                        // A 100-point display is too coarse to place a peak within 1%; it still shows its level.
                        if (grid == &narrow)
                            continue;

                        const double frequencyError = std::abs(found.frequency / hz - 1.0);
                        worstFrequency = std::max(worstFrequency, frequencyError);
                        expect(frequencyError < 0.01, juce::String(hz) + " Hz at " + juce::String(rate)
                                                          + " Hz: peak drawn at " + juce::String(found.frequency, 2)
                                                          + " Hz on " + juce::String(grid->size()) + " points");
                    }
            };

            for (const double rate : { 44100.0, 48000.0, 96000.0 })
                for (const double hz : { 50.0, 1000.0 })
                    for (const double levelDb : { 0.0, -20.0, -40.0 })
                        check(rate, hz, levelDb);

            // And everywhere between, wherever the sine falls between bins.
            for (const double hz : logGrid(30, 30.0, 15000.0))
                check(48000.0, hz, -6.0);

            logMessage("  worst level error " + juce::String(worstLevel, 3) + " dB, worst frequency error "
                       + juce::String(100.0 * worstFrequency, 3) + "%");

            // Above Nyquist there is nothing: the curve sits at the floor.
            Rig rig(44100.0);
            Signals s(3 * rig.analyzer->getFftSize());
            addSineEverywhere(s, 44100.0, 1000.0, -6.0, 0, s.length());
            rig.feed(s, {}, 0, s.length());
            const std::vector<double> high { 22050.0, 24000.0, 30000.0 };
            std::vector<float> levels(high.size());
            rig.analyzer->buildCurve(Trace::output, high.data(), (int) high.size(), levels.data());
            for (const float level : levels)
                expect(! (level > Analyzer::kFloorDb), "above Nyquist reads the floor");
        }

        beginTest("(b) Each trace shows the louder of left and right: one-sided and anti-phase content reads its full level");
        {
            constexpr double rate = 48000.0;

            const auto levelFor = [&](double leftDb, double rightDb, float rightSign)
            {
                Rig rig(rate);
                Signals s(3 * rig.analyzer->getFftSize());
                if (leftDb > -200.0)
                {
                    addSine(s.inL, rate, 1000.0, leftDb, 0, s.length());
                    addSine(s.outL, rate, 1000.0, leftDb, 0, s.length());
                }
                if (rightDb > -200.0)
                {
                    addSine(s.inR, rate, 1000.0, rightDb, 0, s.length(), rightSign);
                    addSine(s.outR, rate, 1000.0, rightDb, 0, s.length(), rightSign);
                }
                rig.feedSteady(s);
                return std::make_pair(peakOf(*rig.analyzer, Trace::input, display).level,
                                      peakOf(*rig.analyzer, Trace::output, display).level);
            };

            const auto expectReads = [&](std::pair<float, float> levels, const juce::String& label)
            {
                expectWithinAbsoluteError(levels.first, -6.0f, 0.5f, label + ", input trace");
                expectWithinAbsoluteError(levels.second, -6.0f, 0.5f, label + ", output trace");
            };

            expectReads(levelFor(-6.0, -999.0, 1.0f), "left only");
            expectReads(levelFor(-999.0, -6.0, 1.0f), "right only");
            expectReads(levelFor(-6.0, -6.0, -1.0f), "left and right in anti-phase");
            expectReads(levelFor(-12.0, -6.0, 1.0f), "right louder");
        }

        beginTest("(c) The input trace is what enters the Output EQ and the output trace what leaves it");
        {
            constexpr double rate = 48000.0;
            Rig rig(rate);
            Signals s(3 * rig.analyzer->getFftSize());
            addSine(s.inL, rate, 1000.0, -6.0, 0, s.length());
            addSine(s.inR, rate, 1000.0, -6.0, 0, s.length());
            addSine(s.outL, rate, 3000.0, -12.0, 0, s.length());
            addSine(s.outR, rate, 3000.0, -12.0, 0, s.length());
            rig.feedSteady(s);

            const auto in = peakOf(*rig.analyzer, Trace::input, display);
            const auto out = peakOf(*rig.analyzer, Trace::output, display);
            expectWithinAbsoluteError(in.frequency, 1000.0, 10.0);
            expectWithinAbsoluteError(in.level, -6.0f, 0.5f);
            expectWithinAbsoluteError(out.frequency, 3000.0, 30.0);
            expectWithinAbsoluteError(out.level, -12.0f, 0.5f);

            expectLessThan(loudestBetween(*rig.analyzer, Trace::input, 2500.0, 3500.0), -90.0f);
            expectLessThan(loudestBetween(*rig.analyzer, Trace::output, 500.0, 1500.0), -90.0f);
        }

        beginTest("(d) The peak hold starts again at each hit and holds only that hit's own audio - the last hit's tail never leaks in");
        {
            constexpr double rate = 48000.0;

            // No hit yet: the peak hold has nothing to belong to, and stays empty.
            {
                Rig rig(rate);
                Signals s(3 * rig.analyzer->getFftSize());
                addSineEverywhere(s, rate, 200.0, 0.0, 0, s.length());
                rig.feed(s, {}, 0, s.length());
                expect(isAllFloor(rig.analyzer->getBins(Trace::peakHold)), "a peak hold before any hit");
                expectWithinAbsoluteError(peakOf(*rig.analyzer, Trace::output, display).level, 0.0f, 0.5f);
            }

            // Hit 1 plays a loud 200 Hz; hit 2, three FFT lengths later, a quieter 2 kHz. The
            // reference saw only hit 2's audio - silence before it - so its peak hold is what hit
            // 2's must be, bit for bit, however the frames fall across the hit.
            Rig rig(rate), reference(rate), twoHitsInOneFrame(rate);
            const int n = rig.analyzer->getFftSize();
            const int hit1 = 1000, hit2 = hit1 + 3 * n, end = hit2 + 3 * n;

            Signals both(end), secondOnly(end);
            addSineEverywhere(both, rate, 200.0, 0.0, hit1, hit2);
            addSineEverywhere(both, rate, 2000.0, -20.0, hit2, end);
            addSineEverywhere(secondOnly, rate, 2000.0, -20.0, hit2, end);

            const std::vector<int> hits { hit1, hit2 };
            const std::vector<int> crowded { hit1, hit2 - 100, hit2 };   // the frame reaching hit2 also passes hit2 - 100

            rig.feed(both, hits, 0, hit2);
            reference.feed(secondOnly, hits, 0, hit2);
            twoHitsInOneFrame.feed(both, crowded, 0, hit2);

            const auto first = peakOf(*rig.analyzer, Trace::peakHold, display);
            expectWithinAbsoluteError(first.level, 0.0f, 0.5f, "hit 1's peak hold");
            expectWithinAbsoluteError(first.frequency, 200.0, 2.0);

            // Frames that still hold some of hit 1: the peak hold is only hit 2's.
            const int straddling = hit2 + 3000;
            rig.feed(both, hits, hit2, straddling);
            reference.feed(secondOnly, hits, hit2, straddling);
            twoHitsInOneFrame.feed(both, crowded, hit2, straddling);

            expect(rig.analyzer->getBins(Trace::peakHold) == reference.analyzer->getBins(Trace::peakHold),
                   "the peak hold while frames straddle hit 2 matches one that never heard hit 1");
            expect(twoHitsInOneFrame.analyzer->getBins(Trace::peakHold) == reference.analyzer->getBins(Trace::peakHold),
                   "of two hits one frame reaches, the later one owns the peak hold");
            const float tail = loudestBetween(*rig.analyzer, Trace::peakHold, 100.0, 400.0);
            const float onset = loudestBetween(*rig.analyzer, Trace::peakHold, 1800.0, 2200.0);
            logMessage("  straddling hit 2: hit 1's 200 Hz reads " + juce::String(tail, 1) + " dB, hit 2's 2 kHz "
                       + juce::String(onset, 1) + " dB");
            expectLessThan(tail, -60.0f);
            expectGreaterThan(onset, -60.0f);

            // Once whole windows are hit 2's, it holds hit 2's full level.
            rig.feed(both, hits, straddling, end);
            reference.feed(secondOnly, hits, straddling, end);
            expect(rig.analyzer->getBins(Trace::peakHold) == reference.analyzer->getBins(Trace::peakHold));
            const auto second = peakOf(*rig.analyzer, Trace::peakHold, display);
            expectWithinAbsoluteError(second.level, -20.0f, 0.5f, "hit 2's peak hold");
            expectWithinAbsoluteError(second.frequency, 2000.0, 20.0);
            expectLessThan(loudestBetween(*rig.analyzer, Trace::peakHold, 100.0, 400.0), -60.0f);
        }

        beginTest("(e) The live traces rise at once and fall at 40 dB a second, even with no audio arriving; the peak hold doesn't fall");
        {
            constexpr double rate = 48000.0;
            Rig rig(rate);
            const int n = rig.analyzer->getFftSize();
            Signals s(5 * n);
            addSineEverywhere(s, rate, 1000.0, -6.0, 0, 3 * n);   // then two FFT lengths of silence
            rig.feed(s, { 0 }, 0, s.length());

            const auto inputBefore = rig.analyzer->getBins(Trace::input);
            const auto outputBefore = rig.analyzer->getBins(Trace::output);
            const auto holdBefore = rig.analyzer->getBins(Trace::peakHold);
            expectWithinAbsoluteError(peakOf(*rig.analyzer, Trace::output, display).level, -6.0f, 0.5f);

            const auto worstFall = [](const std::vector<float>& before, const std::vector<float>& after, float fall)
            {
                float worst = 0.0f;
                for (size_t b = 0; b < before.size(); ++b)
                    worst = std::max(worst, std::abs(after[b] - std::max(Analyzer::kFloorDb, before[b] - fall)));
                return worst;
            };

            rig.analyzer->update(0.5);
            expectLessThan(worstFall(inputBefore, rig.analyzer->getBins(Trace::input), 20.0f), 1.0e-3f);
            expectLessThan(worstFall(outputBefore, rig.analyzer->getBins(Trace::output), 20.0f), 1.0e-3f);
            expect(rig.analyzer->getBins(Trace::peakHold) == holdBefore, "the peak hold doesn't fall");

            rig.analyzer->update(2.0);
            expectLessThan(worstFall(outputBefore, rig.analyzer->getBins(Trace::output), 100.0f), 1.0e-3f);

            rig.analyzer->update(5.0);
            expect(isAllFloor(rig.analyzer->getBins(Trace::input)), "the input trace has fallen to the floor");
            expect(isAllFloor(rig.analyzer->getBins(Trace::output)), "the output trace has fallen to the floor");
            expect(rig.analyzer->getBins(Trace::peakHold) == holdBefore, "the peak hold still hasn't fallen");

            // Sound again: back at its level the moment a window holds it, no attack.
            Signals again(n + 1024);
            addSineEverywhere(again, rate, 1000.0, -6.0, 0, again.length());
            rig.feed(again, {}, 0, again.length());
            expectWithinAbsoluteError(peakOf(*rig.analyzer, Trace::output, display).level, -6.0f, 0.5f);
        }

        beginTest("(f) The audio thread never waits: with nobody reading, a full queue drops whole spans and counts them; inactive, the tap takes nothing");
        {
            AnalyzerTap tap;
            tap.setSampleRate(48000.0);
            constexpr int block = 512;
            const std::vector<float> audio((size_t) block, 0.25f);
            const int hitOffset = 0;
            const auto pushBlock = [&]
            {
                tap.push(audio.data(), audio.data(), audio.data(), audio.data(), block, &hitOffset, 1);
            };

            pushBlock();   // a tap starts inactive
            expectEquals(tap.getNumReady(), 0);
            expect(tap.getNumDropped() == 0);
            std::int64_t position = 0;
            expect(! tap.popHit(position), "an inactive tap queues no hits");

            tap.setActive(true);
            const int pushes = 2 * AnalyzerTap::kCapacity / block;
            for (int i = 0; i < pushes; ++i)
                pushBlock();

            const int ready = tap.getNumReady();
            expect(ready % block == 0, "only whole spans are queued");
            expect(ready > AnalyzerTap::kCapacity - 2 * block);
            expect(tap.getNumDropped() == (std::int64_t) pushes * block - ready, "every dropped sample is counted");

            int hitsQueued = 0;
            while (tap.popHit(position))
                ++hitsQueued;
            expectEquals(hitsQueued, AnalyzerTap::kMaxHits - 1);

            // Once the reader catches up, spans are queued again.
            Analyzer analyzer(tap);
            analyzer.update(0.0);
            expectEquals(tap.getNumReady(), 0);
            const auto droppedBefore = tap.getNumDropped();
            pushBlock();
            expectEquals(tap.getNumReady(), block);
            expect(tap.getNumDropped() == droppedBefore);

            tap.setActive(false);
            pushBlock();
            expectEquals(tap.getNumReady(), block);
        }

        beginTest("(g) Restart throws away what was queued and empties every trace; a new sample rate re-sizes the FFT");
        {
            expectEquals(Analyzer::fftOrderFor(44100.0), 13);
            expectEquals(Analyzer::fftOrderFor(48000.0), 13);
            expectEquals(Analyzer::fftOrderFor(88200.0), 14);
            expectEquals(Analyzer::fftOrderFor(96000.0), 14);
            expectEquals(Analyzer::fftOrderFor(176400.0), 15);
            expectEquals(Analyzer::fftOrderFor(192000.0), 15);

            Rig rig(48000.0);
            const int n = rig.analyzer->getFftSize();
            expectEquals(n, 8192);
            Signals s(3 * n);
            addSineEverywhere(s, 48000.0, 1000.0, -6.0, 0, s.length());
            rig.feed(s, { 0 }, 0, s.length());
            expectWithinAbsoluteError(peakOf(*rig.analyzer, Trace::peakHold, display).level, -6.0f, 0.5f);

            // Audio and a hit the analyzer hasn't read yet: stale once the page is shown again.
            rig.feed(s, { 0 }, 0, n, false);
            expect(rig.tap.getNumReady() > 0);
            rig.analyzer->restart();
            expectEquals(rig.tap.getNumReady(), 0);
            for (const auto trace : { Trace::input, Trace::output, Trace::peakHold })
                expect(isAllFloor(rig.analyzer->getBins(trace)), "every trace is empty after a restart");

            // The stale hit went with it: new audio with no hit leaves the peak hold empty.
            rig.feed(s, {}, 0, s.length());
            expect(isAllFloor(rig.analyzer->getBins(Trace::peakHold)), "the stale hit was thrown away");
            expectWithinAbsoluteError(peakOf(*rig.analyzer, Trace::output, display).level, -6.0f, 0.5f);

            // The host switches to 96 kHz.
            rig.tap.setSampleRate(96000.0);
            rig.analyzer->update(0.0);
            expectEquals(rig.analyzer->getFftSize(), 16384);
            expect(juce::exactlyEqual(rig.analyzer->getSampleRate(), 96000.0));
            expect(isAllFloor(rig.analyzer->getBins(Trace::output)), "a new sample rate starts the traces again");

            Signals fast(3 * 16384);
            addSineEverywhere(fast, 96000.0, 1000.0, -6.0, 0, fast.length());
            rig.feed(fast, {}, 0, fast.length());
            const auto found = peakOf(*rig.analyzer, Trace::output, display);
            expectWithinAbsoluteError(found.level, -6.0f, 0.5f);
            expectWithinAbsoluteError(found.frequency, 1000.0, 10.0);
        }
    }
};

static Phase8AnalyzerTest phase8AnalyzerTest;

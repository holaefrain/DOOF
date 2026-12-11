#include "PluginProcessor.h"
#include "ParamIDs.h"
#include "LayerAudibility.h"
#include "LayerViewPrefs.h"
#include "LayerStrip.h"
#include "EnvelopeCanvas.h"
#include "PluginEditor.h"
#include "ClickPanel.h"
#include "SubPanel.h"
#include "PitchSnap.h"
#include "FXEngine.h"
#include "FXPage.h"
#include "Analyzer.h"
#include "OutputEQ.h"
#include "EQPage.h"
#include "LimiterPage.h"
#include "LimiterMeters.h"

#include <juce_dsp/juce_dsp.h> // FFT for Phase5VerifyTest (c)

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <thread>
#include <chrono>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <vector>

// IntegrationTests — full-engine tests that need the real PluginProcessor
// (and therefore PluginEditor/EnvelopeCanvas, since PluginProcessor::
// createEditor() references them, and the full audio_utils/audio_processors/
// gui_basics/dsp chain they require). Kept in a separate binary/CTest entry
// from DOOFTests, which is deliberately kept lean (juce_core/data_structures/
// events only) for fast day-to-day iteration — see DOOFTests' own CMakeLists.txt
// comments. Run this target before a phase's final verify pass, or whenever
// changing PluginProcessor-level behaviour (state serialisation, the full
// signal path end to end, etc).

// ── Allocation counting, for Phase 8's "never allocates" check ───────────────
//
// The global operator new is replaced in this test binary so a test can count the allocations one
// thread makes between start() and stop() - the audio thread's, in Phase8VerifyTest. Counting is
// per thread, so the message thread and other threads allocating meanwhile are not counted.
namespace AllocationCounter
{
    thread_local bool counting = false;
    thread_local std::int64_t counted = 0;

    inline void reset() noexcept { counted = 0; }
    inline void start() noexcept { counting = true; }
    inline void stop() noexcept { counting = false; }
    inline std::int64_t count() noexcept { return counted; }
}

void* operator new(std::size_t size)
{
    if (AllocationCounter::counting)
        ++AllocationCounter::counted;
    if (void* p = std::malloc(size == 0 ? 1 : size))
        return p;
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// Phase3PresetRoundTripTest — Phase 3 §6 Verify: "Save to .doof, alter the
// patch, reload — the reloaded render null-matches the original." Exercises
// the real getStateInformation/setStateInformation path (not just the
// EnvelopeModel data) end to end through actual audio rendering. This is
// what caught a real bug during Phase 3 Step 7: EnvelopeModel::setState()
// used to reassign its tree (`tree = newState`) instead of mutating it in
// place, which silently orphaned EnvelopePublisher's ValueTree::Listener
// (attached once, in its constructor) — after any preset load, the audio
// thread would stop receiving snapshot updates entirely, even though
// EnvelopeModel::getNode() kept reading correctly (so the canvas looked
// fine). A model-data-only round-trip check wouldn't have caught this;
// only rendering through the real engine does.
// Phase 9 put a limiter with a 2 ms lookahead at the end of the signal path, on for a new patch.
// The tests written before it measure the path without one; this puts a processor's output stage
// back as it was - limiter off, no lookahead - which matches Phase 8 to rounding (the DC blocker
// now runs before the output level rather than after). Before prepareToPlay, so the latency the
// processor reports there already leaves the lookahead out.
namespace Phase9Compat
{
    inline void withoutLimiter(DOOFAudioProcessor& processor)
    {
        processor.apvts.getParameter(ParamIDs::limiterOn)->setValueNotifyingHost(0.0f);
        auto* lookahead = processor.apvts.getParameter(ParamIDs::limiterLookahead);
        lookahead->setValueNotifyingHost(lookahead->convertTo0to1(0.0f));
    }

    // Just the limiter off, the lookahead left at its default: how a state older than version 7
    // loads, for comparing one against a processor that never left the present.
    inline void limiterOff(DOOFAudioProcessor& processor)
    {
        processor.apvts.getParameter(ParamIDs::limiterOn)->setValueNotifyingHost(0.0f);
    }

    // A state as a phase before 9 wrote it: no limiter parameters.
    inline void stripLimiter(juce::ValueTree apvtsState)
    {
        for (int i = apvtsState.getNumChildren(); --i >= 0;)
            if (apvtsState.getChild(i).getProperty("id").toString().startsWith("limiter."))
                apvtsState.removeChild(i, nullptr);
    }
}

class Phase3PresetRoundTripTest : public juce::UnitTest
{
public:
    Phase3PresetRoundTripTest() : juce::UnitTest("Phase3PresetRoundTrip") {}

    void runTest() override
    {
        beginTest("Render at state A, save, alter to state B, reload A, render again: null-matches original A render");

        DOOFAudioProcessor processor;
        processor.prepareToPlay(44100.0, 512);

        // State A: deliberately reshaped away from the defaults.
        processor.getLayer(0).pitchModel.moveNode(0, 0.0, 200.0);
        processor.getLayer(0).ampModel.moveNode(1, 0.002, 0.9);

        auto renderNote = [&](int numSamples)
        {
            std::vector<float> out((size_t) numSamples);
            juce::AudioBuffer<float> buffer(2, numSamples);
            juce::MidiBuffer midi;
            midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
            processor.processBlock(buffer, midi);
            auto* ch = buffer.getReadPointer(0);
            for (int i = 0; i < numSamples; ++i)
                out[(size_t) i] = ch[i];
            return out;
        };

        const int numSamples = 2048;
        const auto renderA = renderNote(numSamples);

        juce::MemoryBlock saved;
        processor.getStateInformation(saved);

        // State B: a different alteration, made after saving.
        processor.getLayer(0).pitchModel.moveNode(0, 0.0, 50.0);
        processor.getLayer(0).ampModel.deleteNode(0);

        processor.setStateInformation(saved.getData(), (int) saved.getSize());

        // Re-prepare so the second render starts from a clean Idle voice
        // state, same as the first — without this, the second noteOn()
        // arrives while the first note is still decaying (2048 samples is
        // only ~46 ms, well inside the amp envelope's ~400 ms tail) and
        // triggers a choke-retrigger transition instead of a fresh Body
        // start, so the two renders would never match regardless of whether
        // the save/reload itself is correct.
        processor.prepareToPlay(44100.0, 512);
        const auto renderAReloaded = renderNote(numSamples);

        bool identical = true;
        int firstMismatch = -1;
        for (int i = 0; i < numSamples; ++i)
        {
            if (std::abs(renderA[(size_t) i] - renderAReloaded[(size_t) i]) > 1.0e-7f)
            {
                identical = false;
                firstMismatch = i;
                break;
            }
        }

        expect(identical, "Reloaded state A render should null-match the original state A render"
                           + (identical ? juce::String() : (" (first mismatch at sample " + juce::String(firstMismatch) + ")")));
    }
};

static Phase3PresetRoundTripTest phase3PresetRoundTripTest;

// Phase4ParameterLayoutTest — pins the APVTS parameter contract for the mixer
// (§3.2, §3.3): every expected ID exists, and the out-of-the-box defaults are
// what the engine and every earlier phase's render assertions assume.
//
// The expected IDs are written out as literal strings rather than obtained
// from ParamIDs' builder functions, deliberately. §2 forbids ever renaming a
// parameter ID once a preset has been saved against it; a test that asked the
// builder for the ID would follow any rename along and keep passing, proving
// nothing. Spelling them out means changing the format breaks this test, which
// is exactly the alarm we want.
class Phase4ParameterLayoutTest : public juce::UnitTest
{
public:
    Phase4ParameterLayoutTest() : juce::UnitTest("Phase4ParameterLayout") {}

    void runTest() override
    {
        testAllExpectedParametersExist();
        testDefaultsPreserveThePrePhase4Patch();
        testClickDefaultsAndRanges();
        testTuningDefaultsAndRanges();
        testHarmonicsDefaultsAndRanges();
    }

private:
    // Layer count is spelled out here for the same reason as the IDs below.
    static constexpr int kExpectedLayers = 5;
    static_assert(kExpectedLayers == LayerAudibility::kNumLayers,
                  "This test's hardcoded layer count has drifted from LayerAudibility::kNumLayers");

    void testAllExpectedParametersExist()
    {
        beginTest("(a) All 297 expected parameter IDs exist, and nothing extra");

        DOOFAudioProcessor processor;

        // Phase 6's two globals beside the master gain.
        juce::StringArray expected { "sub.gain", "master.tune", "master.keyRoot" };
        for (int i = 1; i <= kExpectedLayers; ++i)
        {
            const auto n = juce::String(i);
            expected.add("layer" + n + ".type");
            expected.add("layer" + n + ".level");
            expected.add("layer" + n + ".mute");
            expected.add("layer" + n + ".solo");

            // Phase 5. Spelled out here for the same reason as the four above: a test that asked
            // ParamIDs for the string would follow a rename along and never notice.
            expected.add("layer" + n + ".click.type");
            expected.add("layer" + n + ".click.tone");
            expected.add("layer" + n + ".click.decay");

            // Phase 6.
            expected.add("layer" + n + ".sub.sustain");
            expected.add("layer" + n + ".sub.harmGain");
            expected.add("layer" + n + ".sub.harmRatio");
            expected.add("layer" + n + ".sub.harmDecay");
            expected.add("layer" + n + ".sub.harmPreset");
            expected.add("layer" + n + ".sub.phase");
        }

        // Phase 7: a route per layer, then the FX section - oversampling, two insert levels, four
        // macros, and 18 slots of nine controls each, named by channel and one-based slot.
        for (int i = 1; i <= kExpectedLayers; ++i)
            expected.add("layer" + juce::String(i) + ".route");

        expected.add("fx.oversampling");
        expected.add("fx.insertA.level");
        expected.add("fx.insertB.level");
        for (int m = 1; m <= 4; ++m)
            expected.add("fx.macro" + juce::String(m));

        for (const auto* channel : { "insertA", "insertB", "master" })
        {
            for (int slot = 1; slot <= 6; ++slot)
            {
                const auto prefix = juce::String("fx.") + channel + ".slot" + juce::String(slot);
                for (const auto* suffix : { ".type", ".on", ".mix", ".p1", ".p2", ".p3", ".p4", ".p5", ".p6" })
                    expected.add(prefix + suffix);
            }
        }

        // Phase 8: the Output EQ - its On switch, the band count, and eight bands of six controls.
        expected.add("eq.on");
        expected.add("eq.bands");
        for (int band = 1; band <= 8; ++band)
            for (const auto* suffix : { ".on", ".type", ".freq", ".gain", ".q", ".slope" })
                expected.add("eq.band" + juce::String(band) + suffix);

        // Phase 9: the limiter. The output level is sub.gain, already listed.
        for (const auto* id : { "limiter.on", "limiter.drive", "limiter.hold", "limiter.release", "limiter.lookahead" })
            expected.add(id);

        expectEquals(expected.size(), 297,
                     "3 globals + 5 layers x (4 mixer + 3 click + 6 sub + 1 route) + 7 FX globals + 18 slots x 9"
                     " + 2 EQ globals + 8 bands x 6 + 5 limiter");

        for (const auto& id : expected)
            expect(processor.apvts.getParameter(id) != nullptr,
                   "Missing expected parameter ID: " + id);

        // Catches an accidentally *added* or duplicated parameter too, not just
        // a missing one.
        expectEquals(processor.getParameters().size(), expected.size(),
                     "Processor exposes a different number of parameters than expected");
    }

    void testDefaultsPreserveThePrePhase4Patch()
    {
        beginTest("(b) Defaults: layer 1 Sub at unity, layers 2-5 Off, master still 0.8");

        DOOFAudioProcessor processor;

        auto raw = [&processor](const juce::String& id)
        {
            auto* value = processor.apvts.getRawParameterValue(id);
            return value != nullptr ? value->load() : std::numeric_limits<float>::quiet_NaN();
        };

        // The single gain that existed before the mixer, unchanged — so every
        // Phase 1/2/3 render assertion still describes the default patch.
        expectWithinAbsoluteError(raw("sub.gain"), 0.8f, 1.0e-6f);

        expectWithinAbsoluteError(raw("layer1.type"), (float) (int) ParamIDs::LayerType::sub, 1.0e-6f);
        for (int i = 2; i <= kExpectedLayers; ++i)
            expectWithinAbsoluteError(raw("layer" + juce::String(i) + ".type"),
                                       (float) (int) ParamIDs::LayerType::off, 1.0e-6f);

        // Unity per layer, so the master gain remains the only attenuation in
        // the default path and one enabled layer sounds exactly as it used to.
        for (int i = 1; i <= kExpectedLayers; ++i)
        {
            const auto n = juce::String(i);
            expectWithinAbsoluteError(raw("layer" + n + ".level"), 1.0f, 1.0e-6f);
            expectWithinAbsoluteError(raw("layer" + n + ".mute"),  0.0f, 1.0e-6f);
            expectWithinAbsoluteError(raw("layer" + n + ".solo"),  0.0f, 1.0e-6f);
        }
    }

    // (c) The click parameters' contract, which is what every future preset is stored against.
    // The choice list in particular: it is permanently eight entries, because a Choice's entry
    // list is part of its range and growing it later would silently change what a stored value
    // means. Asserting the count here is what stops Step 4 from "just adding a slot".
    void testClickDefaultsAndRanges()
    {
        beginTest("(c) Click parameters: fixed 8-entry type list, tone 0-1, skewed decay range");

        DOOFAudioProcessor processor;

        for (int i = 1; i <= kExpectedLayers; ++i)
        {
            const auto n = juce::String(i);

            auto* type = dynamic_cast<juce::AudioParameterChoice*>(
                processor.apvts.getParameter("layer" + n + ".click.type"));

            expect(type != nullptr, "layer" + n + ".click.type is not a Choice parameter");
            if (type == nullptr)
                return;

            expectEquals(type->choices.size(), 8,
                         "layer" + n + ".click.type must stay at 8 entries - 4 synth types plus 4 "
                         "permanently reserved sample slots");
            expectEquals(type->getIndex(), (int) ParamIDs::ClickType::tick,
                         "layer" + n + ".click.type should default to Tick");

            auto* tone = dynamic_cast<juce::AudioParameterFloat*>(
                processor.apvts.getParameter("layer" + n + ".click.tone"));
            auto* decay = dynamic_cast<juce::AudioParameterFloat*>(
                processor.apvts.getParameter("layer" + n + ".click.decay"));

            expect(tone != nullptr && decay != nullptr,
                   "layer" + n + "'s click tone/decay are not float parameters");
            if (tone == nullptr || decay == nullptr)
                return;

            expectWithinAbsoluteError(tone->range.start, 0.0f, 1.0e-6f);
            expectWithinAbsoluteError(tone->range.end,   1.0f, 1.0e-6f);
            expectWithinAbsoluteError(tone->get(),       0.5f, 1.0e-6f);

            expectWithinAbsoluteError(decay->range.start, ParamIDs::clickDecayMinSeconds, 1.0e-9f);
            expectWithinAbsoluteError(decay->range.end,   ParamIDs::clickDecayMaxSeconds, 1.0e-9f);
            expectWithinAbsoluteError(decay->get(), ParamIDs::clickDecayDefaultSeconds, 1.0e-9f);

            // The skew is the point of the range, so it is asserted rather than assumed: half
            // travel must land on the default, not on the arithmetic midpoint of 1 and 50 ms.
            const float atHalfTravel = decay->range.convertFrom0to1(0.5f);
            expectWithinAbsoluteError(atHalfTravel, ParamIDs::clickDecayDefaultSeconds, 1.0e-4f);
        }
    }

    // (d) Phase 6's tuning pair. The defaults are what keep the factory patch unchanged: 0 cents,
    // and a root that only matters once a node is flagged - and C3 because that is what Ableton's
    // Drum Rack sends a pad's instrument by default.
    void testTuningDefaultsAndRanges()
    {
        beginTest("(d) Tuning: master.tune +/-100 cents at 0, master.keyRoot 0-127 at C3");

        DOOFAudioProcessor processor;

        auto* tune = dynamic_cast<juce::AudioParameterFloat*>(processor.apvts.getParameter("master.tune"));
        auto* root = dynamic_cast<juce::AudioParameterInt*>(processor.apvts.getParameter("master.keyRoot"));

        expect(tune != nullptr, "master.tune is not a float parameter");
        expect(root != nullptr, "master.keyRoot is not an int parameter");
        if (tune == nullptr || root == nullptr)
            return;

        expectWithinAbsoluteError(tune->range.start, -100.0f, 1.0e-6f);
        expectWithinAbsoluteError(tune->range.end,    100.0f, 1.0e-6f);
        expectWithinAbsoluteError(tune->get(),          0.0f, 1.0e-6f);

        expectEquals(root->getRange().getStart(), 0);
        expectEquals(root->getRange().getEnd(),   127);
        expectEquals(root->get(), 60, "The key root should default to C3 (MIDI 60)");

        // Named as Ableton names them, so the control reads the same as the piano roll beside it.
        expectEquals(root->getCurrentValueAsText(), juce::String("C3"));
        expectEquals(ParamIDs::noteName(36), juce::String("C1"));
        expectEquals(ParamIDs::noteName(0),  juce::String("C-2"));
        expectEquals(ParamIDs::noteName(69), juce::String("A3"));
    }

    // (e) Harmonics: gain defaulting to 0 is what keeps the factory patch a clean sine, and the
    // preset list is fixed at four entries for the same reason the click list is fixed at eight.
    void testHarmonicsDefaultsAndRanges()
    {
        beginTest("(e) Sub controls: harmonics ranges and presets, sustain off, phase 0-360 at 0");

        DOOFAudioProcessor processor;

        for (int i = 1; i <= kExpectedLayers; ++i)
        {
            const auto n = juce::String(i);
            auto* gain   = dynamic_cast<juce::AudioParameterFloat*>(processor.apvts.getParameter("layer" + n + ".sub.harmGain"));
            auto* ratio  = dynamic_cast<juce::AudioParameterFloat*>(processor.apvts.getParameter("layer" + n + ".sub.harmRatio"));
            auto* decay  = dynamic_cast<juce::AudioParameterFloat*>(processor.apvts.getParameter("layer" + n + ".sub.harmDecay"));
            auto* preset = dynamic_cast<juce::AudioParameterChoice*>(processor.apvts.getParameter("layer" + n + ".sub.harmPreset"));
            auto* sustain = dynamic_cast<juce::AudioParameterBool*>(processor.apvts.getParameter("layer" + n + ".sub.sustain"));

            expect(gain != nullptr && ratio != nullptr && decay != nullptr && preset != nullptr && sustain != nullptr,
                   "layer" + n + "'s sub parameters have the wrong types");
            if (gain == nullptr || ratio == nullptr || decay == nullptr || preset == nullptr || sustain == nullptr)
                return;

            expectWithinAbsoluteError(gain->get(),  0.0f, 1.0e-6f, "Harmonics must default off");
            expectWithinAbsoluteError(gain->range.end, 1.0f, 1.0e-6f);
            expectWithinAbsoluteError(ratio->get(), 0.5f, 1.0e-6f);
            expectWithinAbsoluteError(decay->get(), ParamIDs::subHarmDecayDefaultSeconds, 1.0e-6f);
            expectWithinAbsoluteError(decay->range.convertFrom0to1(0.5f), ParamIDs::subHarmDecayDefaultSeconds, 1.0e-4f,
                                      "Half travel of Decay should land on its default");

            expectEquals(preset->choices.size(), 4, "The harmonics preset list must stay at 4 entries");
            expectEquals(preset->choices[0], juce::String("All"));
            expectEquals(preset->choices[3], juce::String("Octaves"));
            expectEquals(preset->getIndex(), 0);

            expect(! sustain->get(), "Sustain must default off");

            auto* phase = dynamic_cast<juce::AudioParameterFloat*>(processor.apvts.getParameter("layer" + n + ".sub.phase"));
            expect(phase != nullptr, "layer" + n + ".sub.phase is not a float parameter");
            if (phase == nullptr)
                return;

            expectWithinAbsoluteError(phase->range.start, 0.0f,   1.0e-6f);
            expectWithinAbsoluteError(phase->range.end,   360.0f, 1.0e-6f);
            expectWithinAbsoluteError(phase->get(),       0.0f,   1.0e-6f, "Phase must default to 0 degrees");
        }
    }
};

static Phase4ParameterLayoutTest phase4ParameterLayoutTest;

// Phase4LayerConstructionTest — verifies the five-layer array itself (§3.2):
// every layer is really constructed, seeded, and publishing its own snapshot,
// including the four that default to Off.
//
// The Off layers matter as much as layer 0 here: they're seeded precisely so
// that switching one to Sub produces a kick immediately rather than silence
// from an empty envelope, and that only holds if construction seeded all five.
class Phase4LayerConstructionTest : public juce::UnitTest
{
public:
    Phase4LayerConstructionTest() : juce::UnitTest("Phase4LayerConstruction") {}

    void runTest() override
    {
        testEveryLayerIsSeededAndPublishing();
        testUndoHistoryStartsEmpty();
        testLayersAreIndependent();
    }

private:
    void testEveryLayerIsSeededAndPublishing()
    {
        beginTest("(a) All five layers are seeded with the default envelopes and publishing");

        DOOFAudioProcessor processor;
        processor.prepareToPlay(44100.0, 512);

        const int expectedPitchNodes = processor.getLayer(0).pitchModel.getNumNodes();
        const int expectedAmpNodes   = processor.getLayer(0).ampModel.getNumNodes();
        expect(expectedPitchNodes > 0, "Layer 0's pitch envelope should have been seeded");
        expect(expectedAmpNodes   > 0, "Layer 0's amp envelope should have been seeded");

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto& layer = processor.getLayer(i);
            const auto which = " (layer " + juce::String(i) + ")";

            expectEquals(layer.pitchModel.getNumNodes(), expectedPitchNodes,
                         "Pitch envelope not seeded identically" + which);
            expectEquals(layer.ampModel.getNumNodes(), expectedAmpNodes,
                         "Amp envelope not seeded identically" + which);

            // A layer that isn't publishing would hand its voice a null
            // snapshot and render silence even once switched to Sub.
            const auto* snapshot = layer.publisher.getSnapshot();
            expect(snapshot != nullptr, "Publisher has no snapshot" + which);

            if (snapshot != nullptr)
                expect(snapshot->pitchTable[0] > 0.0f,
                       "Seeded pitch table should start above 0 Hz" + which);
        }
    }

    void testUndoHistoryStartsEmpty()
    {
        beginTest("(b) The factory patch is not sitting in the undo history");

        DOOFAudioProcessor processor;

        // Seeding ten models goes through the normal undoable edit path, which
        // would otherwise leave ~70 transactions queued up: enough to fill the
        // whole 30-step cap with factory setup, and to let Cmd+Z at startup
        // start dismantling the default patch.
        //
        // This asks the UndoManager directly rather than calling undo() and
        // watching for a changed node count. The manager is shared across all
        // ten models, so the newest transaction after seeding belongs to the
        // *last* model seeded — an undo() would pop that one and leave layer 0
        // untouched, making a node-count check pass while the history was still
        // full. (Confirmed: the node-count version of this test did not fail
        // when clearUndoHistory() was temporarily removed.)
        expect(! processor.getLayer(0).pitchModel.canUndo(),
               "Undo history is not empty at startup, so seeding left transactions behind");
        expect(! processor.getLayer(0).pitchModel.canRedo(),
               "Redo history is not empty at startup");
    }

    void testLayersAreIndependent()
    {
        beginTest("(c) Editing one layer's envelope does not touch another's");

        DOOFAudioProcessor processor;
        processor.prepareToPlay(44100.0, 512);

        const auto valueOnLayer = [&processor](int index)
        {
            return processor.getLayer(index).pitchModel.getNode(0).value;
        };

        const double originalOnLayer1 = valueOnLayer(1);
        processor.getLayer(0).pitchModel.moveNode(0, 0.0, 999.0);

        expectWithinAbsoluteError(valueOnLayer(0), 999.0, 1.0e-9, "Layer 0's own edit did not apply");
        expectWithinAbsoluteError(valueOnLayer(1), originalOnLayer1, 1.0e-9,
                                   "Editing layer 0 also changed layer 1 - the layers share state");

        // The edited layer must republish; the untouched one must not be forced to.
        const auto* snapshot = processor.getLayer(0).publisher.getSnapshot();
        expect(snapshot != nullptr && snapshot->pitchTable[0] > 900.0f,
               "Layer 0's snapshot did not pick up its own edit");
    }
};

static Phase4LayerConstructionTest phase4LayerConstructionTest;

// Phase4MixerTest — Phase 4 §6 Verify: "Set all layers to unity and render —
// assert no unexpected clipping", plus the engine half of "solo layers 1 and 3
// — only those are audible" and "add a mute to a soloed layer — it goes silent".
//
// On "no unexpected clipping": five layers at unity necessarily sum past full
// scale, which is arithmetic, not a defect — DOOF sums layers straight, since
// dividing by the number of active layers would change every other layer's
// sound whenever one was enabled, and the master limiter that tames the sum is
// Phase 9. So what's actually asserted here is that the engine doesn't clamp,
// wrap, or go non-finite in that regime: the mixed render must equal the sum of
// the layers rendered individually, exactly the property clipping would break.
//
// Each layer is given a *different* pitch before mixing. With the identical
// seeded envelopes they ship with, "sum of the individual renders" would just be
// five times any one of them, and the test would still pass if the mixer read
// the wrong layer's voice or gain.
class Phase4MixerTest : public juce::UnitTest
{
public:
    Phase4MixerTest() : juce::UnitTest("Phase4Mixer") {}

    void runTest() override
    {
        testSuperpositionAndNoClipping();
        testMultiSoloIsolatesTheSoloedLayers();
        testMuteBeatsSoloThroughTheEngine();
        testMuteMidTailDoesNotClick();
    }

private:
    static constexpr int kNumSamples = 4096;
    static constexpr int kBlockSize  = 256;
    static constexpr double kSampleRate = 44100.0;

    // Writes a parameter by its real-world value (a choice index for type, 0/1
    // for the bools), letting the parameter do its own normalisation rather than
    // hardcoding normalised constants that would silently rot if a range or
    // choice list changed.
    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    static juce::String layerId(int index, const juce::String& suffix)
    {
        return "layer" + juce::String(index + 1) + "." + suffix;
    }

    // Sign changes over the opening of a render — a cheap stand-in for pitch,
    // used to tie each layer's output to the pitch that layer was actually
    // given. Counted over the first window only, where the seeded pitch
    // envelope is still near its starting node and the layers are furthest apart.
    static int zeroCrossings(const std::vector<float>& samples)
    {
        static constexpr int window = 2048;
        const int limit = juce::jmin(window, (int) samples.size());

        int count = 0;
        for (int i = 1; i < limit; ++i)
            if ((samples[(size_t) i - 1] < 0.0f) != (samples[(size_t) i] < 0.0f))
                ++count;

        return count;
    }

    static void makeAllLayersSubAtUnity(DOOFAudioProcessor& processor)
    {
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            setParamValue(processor, layerId(i, "type"), (float) (int) ParamIDs::LayerType::sub);
            setParamValue(processor, layerId(i, "level"), 1.0f);
            setParamValue(processor, layerId(i, "mute"),  0.0f);
            setParamValue(processor, layerId(i, "solo"),  0.0f);
        }
    }

    // Distinct starting pitch per layer, so each layer's contribution is
    // individually recognisable in the mix.
    static void giveLayersDistinctPitches(DOOFAudioProcessor& processor)
    {
        for (int i = 0; i < processor.getNumLayers(); ++i)
            processor.getLayer(i).pitchModel.moveNode(0, 0.0, 60.0 + 25.0 * i);
    }

    // prepareToPlay is called each time so the voices start Idle and the gain
    // smoothers jump straight to their targets — otherwise a ramp at the start
    // of one render but not another would show up as a mismatch that has
    // nothing to do with the mixing itself.
    static std::vector<float> render(DOOFAudioProcessor& processor)
    {
        processor.prepareToPlay(kSampleRate, 512);

        juce::AudioBuffer<float> buffer(2, kNumSamples);
        juce::MidiBuffer midi;
        midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
        processor.processBlock(buffer, midi);

        std::vector<float> out((size_t) kNumSamples);
        const auto* channel = buffer.getReadPointer(0);
        for (int i = 0; i < kNumSamples; ++i)
            out[(size_t) i] = channel[i];
        return out;
    }

    // Renders one layer alone by soloing it, which also exercises the solo path
    // rather than sidestepping it by switching the others Off.
    static std::vector<float> renderLayerAlone(DOOFAudioProcessor& processor, int index)
    {
        for (int i = 0; i < processor.getNumLayers(); ++i)
            setParamValue(processor, layerId(i, "solo"), i == index ? 1.0f : 0.0f);

        auto out = render(processor);

        for (int i = 0; i < processor.getNumLayers(); ++i)
            setParamValue(processor, layerId(i, "solo"), 0.0f);

        return out;
    }

    // Renders block by block so a parameter can change between blocks with the note still ringing.
    // render() can't: it re-prepares each time, so the smoothers jump and skip the ramp (d) measures.
    // muteAfterSamples must land on a block boundary, as a host change would; -1 means never mute.
    static std::vector<float> renderInBlocks(DOOFAudioProcessor& processor,
                                              int layerIndex, int muteAfterSamples)
    {
        jassert(muteAfterSamples < 0 || muteAfterSamples % kBlockSize == 0);

        setParamValue(processor, layerId(layerIndex, "mute"), 0.0f);
        processor.prepareToPlay(kSampleRate, kBlockSize);

        std::vector<float> out;
        out.reserve((size_t) kNumSamples);

        juce::AudioBuffer<float> buffer(2, kBlockSize);

        for (int start = 0; start < kNumSamples; start += kBlockSize)
        {
            if (start == muteAfterSamples)
                setParamValue(processor, layerId(layerIndex, "mute"), 1.0f);

            juce::MidiBuffer midi;
            if (start == 0)
                midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);

            processor.processBlock(buffer, midi);

            const auto* channel = buffer.getReadPointer(0);
            for (int i = 0; i < kBlockSize; ++i)
                out.push_back(channel[i]);
        }

        return out;
    }

    void testSuperpositionAndNoClipping()
    {
        beginTest("(a) Five layers at unity: mix equals the sum of the parts, stays finite");

        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        makeAllLayersSubAtUnity(processor);
        giveLayersDistinctPitches(processor);

        const auto mixed = render(processor);

        std::vector<std::vector<float>> individual;
        std::vector<double> summed((size_t) kNumSamples, 0.0);
        for (int layerIndex = 0; layerIndex < processor.getNumLayers(); ++layerIndex)
        {
            individual.push_back(renderLayerAlone(processor, layerIndex));
            for (int i = 0; i < kNumSamples; ++i)
                summed[(size_t) i] += individual.back()[(size_t) i];
        }

        // Each layer was given its own pitch, so no two layers may render the
        // same signal. Without this, a mixer that read one single layer's voice
        // for every layer would still satisfy the superposition check below —
        // both the mix and the sum of the parts would be wrong in the same way,
        // and cancel out. This is the assertion that pins each layer to its own
        // voice.
        // Absolute check, not a self-consistent one: each layer was given a
        // higher starting pitch than the last, so each layer-alone render must
        // show strictly more sign changes than the one before it.
        //
        // The pairwise-difference check below is not sufficient on its own. If
        // the mixer read a single layer's voice for every layer, that voice
        // would be advanced once per layer per sample, so each layer-alone
        // render would pick off a different one of five consecutive samples —
        // genuinely different signals, summing consistently, passing both the
        // superposition and pairwise checks. (Verified: that exact break went
        // undetected until this assertion existed.) Tying the output back to the
        // pitch each layer was configured with is what closes it.
        juce::String crossingReport;
        for (size_t a = 0; a < individual.size(); ++a)
            crossingReport << " layer" << (int) a << "=" << zeroCrossings(individual[a]);

        for (size_t a = 1; a < individual.size(); ++a)
            expect(zeroCrossings(individual[a]) > zeroCrossings(individual[a - 1]),
                   "Layer " + juce::String((int) a) + " should sound higher than layer "
                     + juce::String((int) a - 1) + " given the pitches assigned, but does not - "
                       "the mixer is not reading each layer's own voice ("
                     + crossingReport.trim() + ")");

        for (size_t a = 0; a < individual.size(); ++a)
            for (size_t b = a + 1; b < individual.size(); ++b)
            {
                double biggestDifference = 0.0;
                for (int i = 0; i < kNumSamples; ++i)
                    biggestDifference = juce::jmax(biggestDifference,
                                                    std::abs((double) individual[a][(size_t) i]
                                                               - (double) individual[b][(size_t) i]));

                expect(biggestDifference > 1.0e-3,
                       "Layers " + juce::String((int) a) + " and " + juce::String((int) b)
                         + " rendered the same signal despite having different pitches, so the "
                           "mixer is not reading each layer's own voice");
            }

        double worstError = 0.0;
        int worstIndex = -1;
        float peak = 0.0f;
        bool allFinite = true;

        for (int i = 0; i < kNumSamples; ++i)
        {
            if (! std::isfinite(mixed[(size_t) i]))
                allFinite = false;

            peak = juce::jmax(peak, std::abs(mixed[(size_t) i]));

            const double error = std::abs((double) mixed[(size_t) i] - summed[(size_t) i]);
            if (error > worstError) { worstError = error; worstIndex = i; }
        }

        expect(allFinite, "Mixed output contains a NaN or infinity");

        // Both paths are linear (per-layer gain, master gain and the one-pole DC
        // blocker all superpose), so the only difference is float accumulation
        // order — hence a tolerance rather than a bit-exact comparison.
        expect(worstError < 1.0e-4,
               "Mix does not equal the sum of the individual layers, so something clamped, "
               "wrapped, or read the wrong layer (worst error " + juce::String(worstError)
                 + " at sample " + juce::String(worstIndex) + ")");

        // Confirms the test is actually exercising the regime it claims to: if
        // the sum stayed under full scale there would be no clipping question to
        // answer, and (a) would be vacuous.
        expect(peak > 1.0f,
               "Five layers at unity did not exceed full scale (peak " + juce::String(peak)
                 + "), so this test is not exercising the clipping regime");
    }

    void testMultiSoloIsolatesTheSoloedLayers()
    {
        beginTest("(b) Soloing layers 1 and 3 leaves exactly those two in the mix");

        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        makeAllLayersSubAtUnity(processor);
        giveLayersDistinctPitches(processor);

        const auto layer1Alone = renderLayerAlone(processor, 0);
        const auto layer3Alone = renderLayerAlone(processor, 2);

        // §3.3's multi-solo: any number soloed at once.
        setParamValue(processor, layerId(0, "solo"), 1.0f);
        setParamValue(processor, layerId(2, "solo"), 1.0f);
        const auto soloed = render(processor);

        double worstError = 0.0;
        for (int i = 0; i < kNumSamples; ++i)
            worstError = juce::jmax(worstError,
                                     std::abs((double) soloed[(size_t) i]
                                                - ((double) layer1Alone[(size_t) i]
                                                    + (double) layer3Alone[(size_t) i])));

        expect(worstError < 1.0e-4,
               "Multi-solo output is not exactly layers 1 + 3, so a non-soloed layer is "
               "leaking in or a soloed one is missing (worst error " + juce::String(worstError) + ")");
    }

    void testMuteBeatsSoloThroughTheEngine()
    {
        beginTest("(c) A layer that is both soloed and muted is silent, and silences the rest");

        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        makeAllLayersSubAtUnity(processor);

        // Solo one layer and mute that same layer: mute wins for it (§3.3), and
        // its solo still suppresses everyone else, so the mix goes fully silent.
        setParamValue(processor, layerId(1, "solo"), 1.0f);
        setParamValue(processor, layerId(1, "mute"), 1.0f);

        const auto rendered = render(processor);

        float peak = 0.0f;
        for (int i = 0; i < kNumSamples; ++i)
            peak = juce::jmax(peak, std::abs(rendered[(size_t) i]));

        expectWithinAbsoluteError(peak, 0.0f, 1.0e-7f,
                                   "Expected silence: mute beats solo on the soloed layer, and its "
                                   "solo keeps every other layer out of the mix");
    }

    // Muting a ringing layer must not click: without the gain ramp its output would drop to zero
    // between two adjacent samples, leaving a step the size of whatever it was putting out.
    // Threshold and method are Phase 1's choke test - a step past 0.1 is audible whatever caused it.
    void testMuteMidTailDoesNotClick()
    {
        beginTest("(d) Muting mid-tail ramps down instead of clicking");

        static constexpr float kMaxJump = 0.1f;   // Phase 1's choke-test threshold
        static constexpr int   kMuteAt  = 2048;   // ~46 ms in: attack over, tail still loud

        // One audible layer, so muting it drops the whole output rather than a fifth of it.
        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        setParamValue(processor, layerId(0, "type"), (float) (int) ParamIDs::LayerType::sub);
        setParamValue(processor, layerId(0, "level"), 1.0f);
        for (int i = 1; i < processor.getNumLayers(); ++i)
            setParamValue(processor, layerId(i, "type"), (float) (int) ParamIDs::LayerType::off);

        const auto rendered = renderInBlocks(processor, 0, kMuteAt);

        // Near a zero crossing an unramped cut leaves no step, so the check below would pass
        // with no smoothing at all. This pins down that a hard cut here really would breach kMaxJump.
        const float atFlip = std::abs(rendered[(size_t) kMuteAt - 1]);
        expect(atFlip > kMaxJump,
               "Layer was only at " + juce::String(atFlip, 4) + " when muted, below the "
               + juce::String(kMaxJump, 2) + " click threshold, so this test would pass "
                 "without any smoothing at all - move kMuteAt");

        float worstJump = 0.0f;
        int   worstAt   = -1;

        for (size_t i = 1; i < rendered.size(); ++i)
        {
            const float jump = std::abs(rendered[i] - rendered[i - 1]);
            if (jump > worstJump) { worstJump = jump; worstAt = (int) i; }
        }

        expect(worstJump <= kMaxJump,
               "Sample jump " + juce::String(worstJump, 4) + " at sample "
                 + juce::String(worstAt) + " exceeds the " + juce::String(kMaxJump, 2)
                 + " click threshold - the mute is stepping, not ramping");

        // The mute must actually land, or the no-click result above holds trivially.
        // Measured against an unmuted baseline, not as absolute silence: the DC blocker is a
        // one-pole high-pass, so when its input stops it rings down over ~16 ms rather than dead.
        const auto baseline = renderInBlocks(processor, 0, -1);

        auto peakOverLastQuarter = [](const std::vector<float>& samples)
        {
            float peak = 0.0f;
            for (size_t i = samples.size() * 3 / 4; i < samples.size(); ++i)
                peak = juce::jmax(peak, std::abs(samples[i]));
            return peak;
        };

        const float mutedPeak    = peakOverLastQuarter(rendered);
        const float baselinePeak = peakOverLastQuarter(baseline);

        expect(mutedPeak < baselinePeak * 0.05f,
               "Muted render is still at " + juce::String(mutedPeak, 4) + " against an unmuted "
                 + juce::String(baselinePeak, 4) + " over the same window, so the mute never took "
                   "effect and the no-click result above is meaningless");
    }
};

static Phase4MixerTest phase4MixerTest;

// Phase4StateTest — Phase 4 §6 Verify: a preset carries all five layers, and presets written
// before the mixer existed still load.
//
// Every schema string below is written out as a literal rather than taken from PluginProcessor's
// PresetIDs. Those names can never be renamed once a preset has shipped (§2), and a test that
// asked the production code for the name would follow a rename along and keep passing. Spelling
// them out means changing the format breaks this test, which is the alarm we want. PresetIDs has
// internal linkage anyway, so this is also the only option.
class Phase4StateTest : public juce::UnitTest
{
public:
    Phase4StateTest() : juce::UnitTest("Phase4State") {}

    void runTest() override
    {
        testAllFiveLayersSurviveARoundTrip();
        testViewPrefsSurviveARoundTrip();
        testVersion2PresetLoadsWithDefaultViewPrefs();
        testPhase3PresetStillLoads();
    }

private:
    static constexpr int kNumSamples = 4096;
    static constexpr double kSampleRate = 44100.0;

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    static float rawParam(DOOFAudioProcessor& processor, const juce::String& id)
    {
        auto* value = processor.apvts.getRawParameterValue(id);
        return value != nullptr ? value->load() : std::numeric_limits<float>::quiet_NaN();
    }

    static juce::String layerId(int index, const juce::String& suffix)
    {
        return "layer" + juce::String(index + 1) + "." + suffix;
    }

    // prepareToPlay before every render, so both renders start from an Idle voice with the gains
    // already at target - otherwise the second noteOn would land mid-tail and choke-retrigger.
    static std::vector<float> render(DOOFAudioProcessor& processor)
    {
        processor.prepareToPlay(kSampleRate, 512);

        juce::AudioBuffer<float> buffer(2, kNumSamples);
        juce::MidiBuffer midi;
        midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
        processor.processBlock(buffer, midi);

        std::vector<float> out((size_t) kNumSamples);
        const auto* channel = buffer.getReadPointer(0);
        for (int i = 0; i < kNumSamples; ++i)
            out[(size_t) i] = channel[i];
        return out;
    }

    void testAllFiveLayersSurviveARoundTrip()
    {
        beginTest("(a) Save, alter every layer, reload: the render null-matches and every parameter returns");

        DOOFAudioProcessor processor;

        // State A. Three audible Sub layers at different pitches and levels, one muted, one Off
        // but soloed - so the render depends on type, level and mute all surviving the trip.
        const int types[]  { 1, 1, 1, 0, 0 };      // Sub, Sub, Sub, Off, Off
        const float levels[] { 0.7f, 0.5f, 0.3f, 0.9f, 0.2f };
        const float mutes[]  { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f };
        const float solos[]  { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
        const double pitches[] { 90.0, 140.0, 200.0, 250.0, 300.0 };
        const double lengths[] { 0.20, 0.25, 0.30, 0.35, 0.40 };

        // Phase 5's click controls ride along here rather than in a test of their own, precisely
        // because the claim being made about them is that they need no special handling: they are
        // ordinary APVTS parameters, so apvts.copyState() already carries them and the state
        // schema stays at version 3. That claim is worth nothing until a preset actually
        // round-trips them. A sample slot is included among the types so a value the engine has
        // no content for still survives the trip intact.
        const int clickTypes[] { 0, 1, 2, 3, 7 };
        const float clickTones[]  { 0.1f, 0.3f, 0.5f, 0.7f, 0.9f };
        const float clickDecays[] { 0.002f, 0.005f, 0.012f, 0.020f, 0.040f };

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            setParamValue(processor, layerId(i, "type"),  (float) types[i]);
            setParamValue(processor, layerId(i, "level"), levels[i]);
            setParamValue(processor, layerId(i, "mute"),  mutes[i]);
            setParamValue(processor, layerId(i, "solo"),  solos[i]);

            setParamValue(processor, layerId(i, "click.type"),  (float) clickTypes[i]);
            setParamValue(processor, layerId(i, "click.tone"),  clickTones[i]);
            setParamValue(processor, layerId(i, "click.decay"), clickDecays[i]);

            processor.getLayer(i).pitchModel.moveNode(0, 0.0, pitches[i]);
            processor.getLayer(i).ampModel.setLength(lengths[i]);
        }

        const auto renderA = render(processor);

        juce::MemoryBlock saved;
        processor.getStateInformation(saved);

        // State B. Everything the preset describes is changed, so reloading has real work to do
        // and cannot pass by leaving the processor untouched.
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            setParamValue(processor, layerId(i, "type"),  (float) (int) ParamIDs::LayerType::off);
            setParamValue(processor, layerId(i, "level"), 0.0f);
            setParamValue(processor, layerId(i, "mute"),  1.0f);
            setParamValue(processor, layerId(i, "solo"),  1.0f);

            setParamValue(processor, layerId(i, "click.type"),  (float) (int) ParamIDs::ClickType::sample3);
            setParamValue(processor, layerId(i, "click.tone"),  0.05f);
            setParamValue(processor, layerId(i, "click.decay"), 0.033f);

            processor.getLayer(i).pitchModel.moveNode(0, 0.0, 777.0);
            processor.getLayer(i).ampModel.setLength(1.9);
        }

        processor.setStateInformation(saved.getData(), (int) saved.getSize());

        // Checked per layer as well as through the render: an Off layer's solo is inaudible by
        // design (section 3.3 ignores Off layers when deciding whether anything is soloed), so
        // the null-match alone could not tell whether solo came back.
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto where = " on layer " + juce::String(i + 1);

            expectWithinAbsoluteError(rawParam(processor, layerId(i, "type")),  (float) types[i], 1.0e-6f,
                                       "type did not survive the round trip" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "level")), levels[i], 1.0e-6f,
                                       "level did not survive the round trip" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "mute")),  mutes[i], 1.0e-6f,
                                       "mute did not survive the round trip" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "solo")),  solos[i], 1.0e-6f,
                                       "solo did not survive the round trip" + where);

            // Looser than the others: the decay range is skewed, so its value goes through a pow()
            // in each direction and comes back within float precision rather than exactly.
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "click.type")), (float) clickTypes[i], 1.0e-6f,
                                       "click type did not survive the round trip" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "click.tone")), clickTones[i], 1.0e-6f,
                                       "click tone did not survive the round trip" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "click.decay")), clickDecays[i], 1.0e-5f,
                                       "click decay did not survive the round trip" + where);

            expectWithinAbsoluteError(processor.getLayer(i).pitchModel.getNode(0).value, pitches[i], 1.0e-6,
                                       "pitch envelope did not survive the round trip" + where);
            expectWithinAbsoluteError(processor.getLayer(i).ampModel.getLength(), lengths[i], 1.0e-9,
                                       "amp envelope Length did not survive the round trip" + where);
        }

        const auto renderReloaded = render(processor);

        double worstError = 0.0;
        int worstAt = -1;
        for (int i = 0; i < kNumSamples; ++i)
        {
            const double error = std::abs((double) renderA[(size_t) i] - (double) renderReloaded[(size_t) i]);
            if (error > worstError) { worstError = error; worstAt = i; }
        }

        expect(worstError < 1.0e-7,
               "Reloaded render does not null-match the original (worst error "
                 + juce::String(worstError) + " at sample " + juce::String(worstAt) + ")");

        // Guards the null-match above from passing on silence, which every mute/Off combination
        // here would happily produce if the mixer parameters had come back wrong.
        float peak = 0.0f;
        for (int i = 0; i < kNumSamples; ++i)
            peak = juce::jmax(peak, std::abs(renderA[(size_t) i]));

        expect(peak > 0.1f, "State A renders near-silence (peak " + juce::String(peak)
                              + "), so the null-match proves nothing");
    }

    // Builds a Phase 3 preset by hand rather than shipping a binary fixture: the expected bytes
    // stay readable in a diff, and the format is pinned by construction instead of by a blob
    // nobody can inspect. This is the layout preset1.doof was actually written in.
    static juce::MemoryBlock buildPhase3Preset()
    {
        juce::ValueTree root { juce::Identifier("DOOFState") };   // deliberately no version property

        juce::ValueTree apvtsState { juce::Identifier("DOOF_State") };
        juce::ValueTree gain { juce::Identifier("PARAM") };
        gain.setProperty("id", "sub.gain", nullptr);
        gain.setProperty("value", 0.55, nullptr);
        apvtsState.addChild(gain, -1, nullptr);
        root.addChild(apvtsState, -1, nullptr);

        // Both envelopes sat straight on the root, told apart only by curve.
        juce::ValueTree pitch { juce::Identifier("ENVELOPE") };
        pitch.setProperty("curve", "pitch", nullptr);
        pitch.setProperty("length", 0.2145988110107726, nullptr);
        pitch.addChild(makeNode(0.0, 111.0), -1, nullptr);
        pitch.addChild(makeNode(0.3,  44.0), -1, nullptr);
        root.addChild(pitch, -1, nullptr);

        // No length property at all, matching preset1.doof - it must fall back to kDefaultLength.
        juce::ValueTree amp { juce::Identifier("ENVELOPE") };
        amp.setProperty("curve", "amp", nullptr);
        amp.addChild(makeNode(0.0, 0.0), -1, nullptr);
        amp.addChild(makeNode(0.5, 1.0), -1, nullptr);
        root.addChild(amp, -1, nullptr);

        juce::MemoryBlock block;
        juce::AudioProcessor::copyXmlToBinary(*root.createXml(), block);
        return block;
    }

    static juce::ValueTree makeNode(double time, double value)
    {
        juce::ValueTree node { juce::Identifier("NODE") };
        node.setProperty("time", time, nullptr);
        node.setProperty("value", value, nullptr);
        node.setProperty("cpOutTime", time, nullptr);
        node.setProperty("cpOutValue", value, nullptr);
        node.setProperty("cpInTime", time, nullptr);
        node.setProperty("cpInValue", value, nullptr);
        return node;
    }

    // Same hand-built approach as the Phase 3 blob below, one schema version on: LAYER children,
    // but none of the view-preference properties version 3 adds.
    static juce::MemoryBlock buildVersion2Preset()
    {
        juce::ValueTree root { juce::Identifier("DOOFState") };
        root.setProperty("version", 2, nullptr);

        juce::ValueTree apvtsState { juce::Identifier("DOOF_State") };
        juce::ValueTree gain { juce::Identifier("PARAM") };
        gain.setProperty("id", "sub.gain", nullptr);
        gain.setProperty("value", 0.65, nullptr);
        apvtsState.addChild(gain, -1, nullptr);
        root.addChild(apvtsState, -1, nullptr);

        for (int i = 0; i < LayerAudibility::kNumLayers; ++i)
        {
            juce::ValueTree layerNode { juce::Identifier("LAYER") };
            layerNode.setProperty("index", i, nullptr);

            juce::ValueTree pitch { juce::Identifier("ENVELOPE") };
            pitch.setProperty("curve", "pitch", nullptr);
            pitch.addChild(makeNode(0.0, 120.0 + 5.0 * i), -1, nullptr);
            pitch.addChild(makeNode(0.3,  40.0), -1, nullptr);
            layerNode.addChild(pitch, -1, nullptr);

            juce::ValueTree amp { juce::Identifier("ENVELOPE") };
            amp.setProperty("curve", "amp", nullptr);
            amp.addChild(makeNode(0.0, 0.0), -1, nullptr);
            amp.addChild(makeNode(0.5, 1.0), -1, nullptr);
            layerNode.addChild(amp, -1, nullptr);

            root.addChild(layerNode, -1, nullptr);
        }

        juce::MemoryBlock block;
        juce::AudioProcessor::copyXmlToBinary(*root.createXml(), block);
        return block;
    }

    void testViewPrefsSurviveARoundTrip()
    {
        beginTest("(c) Each layer's log scale and editing curve survive save and reload");

        DOOFAudioProcessor processor;

        // A different combination per layer, so a swap between layers cannot pass unnoticed and
        // neither can a single field being written for all five.
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            processor.getLayerViewPrefs(i).pitchLogScale = (i % 2 == 0);
            processor.getLayerViewPrefs(i).editingPitch  = (i < 2);
        }

        juce::MemoryBlock saved;
        processor.getStateInformation(saved);

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            processor.getLayerViewPrefs(i).pitchLogScale = false;
            processor.getLayerViewPrefs(i).editingPitch  = false;
        }

        processor.setStateInformation(saved.getData(), (int) saved.getSize());

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto where = " on layer " + juce::String(i + 1);
            expect(processor.getLayerViewPrefs(i).pitchLogScale == (i % 2 == 0),
                   "Log scale did not survive the round trip" + where);
            expect(processor.getLayerViewPrefs(i).editingPitch == (i < 2),
                   "Editing curve did not survive the round trip" + where);
        }
    }

    void testVersion2PresetLoadsWithDefaultViewPrefs()
    {
        beginTest("(d) A version 2 preset loads, taking the default view for every layer");

        DOOFAudioProcessor processor;

        // Dirtied first, so "took the default" is distinguishable from "was never touched".
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            processor.getLayerViewPrefs(i).pitchLogScale = true;
            processor.getLayerViewPrefs(i).editingPitch  = false;
        }

        const auto preset = buildVersion2Preset();
        processor.setStateInformation(preset.getData(), (int) preset.getSize());

        const LayerViewPrefs expected;

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto where = " on layer " + juce::String(i + 1);

            // The envelopes must still arrive, or this would pass on a preset that failed to load
            // at all rather than on one that loaded without view preferences.
            expectWithinAbsoluteError(processor.getLayer(i).pitchModel.getNode(0).value,
                                       120.0 + 5.0 * i, 1.0e-9,
                                       "A version 2 preset's envelopes did not load" + where);

            expect(processor.getLayerViewPrefs(i).pitchLogScale == expected.pitchLogScale,
                   "A version 2 preset should leave log scale at its default" + where);
            expect(processor.getLayerViewPrefs(i).editingPitch == expected.editingPitch,
                   "A version 2 preset should leave the editing curve at its default" + where);
        }

        expectWithinAbsoluteError(rawParam(processor, "sub.gain"), 0.65f, 1.0e-6f,
                                   "A version 2 preset's master gain did not load");
    }

    void testPhase3PresetStillLoads()
    {
        beginTest("(e) A preset written before the mixer loads as the single-layer patch it described");

        DOOFAudioProcessor processor;

        // Dirtied first, so "reset to factory" is distinguishable from "never touched at all".
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            setParamValue(processor, layerId(i, "type"), (float) (int) ParamIDs::LayerType::sub);
            setParamValue(processor, layerId(i, "level"), 0.123f);
            setParamValue(processor, layerId(i, "solo"), 1.0f);
            processor.getLayer(i).pitchModel.moveNode(0, 0.0, 999.0);
            processor.getLayer(i).ampModel.setLength(1.234);
            processor.getLayerViewPrefs(i).pitchLogScale = true;
            processor.getLayerViewPrefs(i).editingPitch  = false;
        }

        const auto preset = buildPhase3Preset();
        processor.setStateInformation(preset.getData(), (int) preset.getSize());

        // Layer 1 gets the preset's own envelopes.
        expectEquals(processor.getLayer(0).pitchModel.getNumNodes(), 2);
        expectWithinAbsoluteError(processor.getLayer(0).pitchModel.getNode(0).value, 111.0, 1.0e-9,
                                   "Layer 1 did not receive the preset's pitch envelope");
        expectWithinAbsoluteError(processor.getLayer(0).pitchModel.getLength(), 0.2145988110107726, 1.0e-12,
                                   "Layer 1 did not receive the preset's pitch Length");

        // The preset carries no Length for amp, so the default must apply rather than the 1.234
        // left over from the outgoing patch.
        expectWithinAbsoluteError(processor.getLayer(0).ampModel.getLength(),
                                   EnvelopeModel::kDefaultLength, 1.0e-9,
                                   "A missing Length must fall back to the default, not persist");

        expectWithinAbsoluteError(rawParam(processor, "sub.gain"), 0.55f, 1.0e-6f,
                                   "Master gain did not come from the preset");

        // The preset described one layer, so the mixer returns to factory rather than keeping the
        // outgoing patch - otherwise the same file would load differently every session.
        expectWithinAbsoluteError(rawParam(processor, "layer1.type"),
                                   (float) (int) ParamIDs::LayerType::sub, 1.0e-6f);
        expectWithinAbsoluteError(rawParam(processor, "layer1.level"), 1.0f, 1.0e-6f);
        expectWithinAbsoluteError(rawParam(processor, "layer1.solo"), 0.0f, 1.0e-6f);

        for (int i = 1; i < processor.getNumLayers(); ++i)
        {
            const auto where = " on layer " + juce::String(i + 1);

            expectWithinAbsoluteError(rawParam(processor, layerId(i, "type")),
                                       (float) (int) ParamIDs::LayerType::off, 1.0e-6f,
                                       "A pre-mixer preset must leave later layers Off" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "solo")), 0.0f, 1.0e-6f,
                                       "A pre-mixer preset must clear solo" + where);
            expectWithinAbsoluteError(processor.getLayer(i).pitchModel.getNode(0).value, 150.0, 1.0e-9,
                                       "A pre-mixer preset must reseed later layers" + where);
            expectWithinAbsoluteError(processor.getLayer(i).ampModel.getLength(),
                                       EnvelopeModel::kDefaultLength, 1.0e-9,
                                       "Reseeding must clear the stale Length" + where);
        }

        // The view preferences go back to factory for the same reason the mixer parameters do:
        // the preset predates them entirely, so keeping the outgoing patch's would make the same
        // file load differently depending on what was open before it. Nothing resets these for
        // us - unlike the APVTS parameters, which JUCE defaults on replaceState.
        const LayerViewPrefs expectedPrefs;
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto where = " on layer " + juce::String(i + 1);
            expect(processor.getLayerViewPrefs(i).pitchLogScale == expectedPrefs.pitchLogScale,
                   "A pre-mixer preset must reset log scale" + where);
            expect(processor.getLayerViewPrefs(i).editingPitch == expectedPrefs.editingPitch,
                   "A pre-mixer preset must reset the editing curve" + where);
        }

        // A freshly loaded preset is not a user edit, so there must be nothing to undo back from.
        expect(! processor.getLayer(0).pitchModel.canUndo(),
               "Loading a preset left its own edits in the undo history");
    }
};

static Phase4StateTest phase4StateTest;

// Phase4LayerStripTest — that each strip drives its own layer's parameters, in both directions.
//
// The bug worth guarding against is an off-by-one: a strip is constructed with a zero-based index
// but the parameter IDs are one-based, so a strip wired to the neighbouring layer would look
// entirely normal on screen and only misbehave. Every check below therefore confirms both that
// the intended layer moved and that no other layer did.
class Phase4LayerStripTest : public juce::UnitTest
{
public:
    Phase4LayerStripTest() : juce::UnitTest("Phase4LayerStrip") {}

    void runTest() override
    {
        testStripsShowCurrentStateOnConstruction();
        testParameterMovesItsOwnStrip();
        testStripMovesItsOwnParameters();
        testSoloLightsAndDimsTheOtherStrips();
    }

private:
    static juce::String layerId(int index, const juce::String& suffix)
    {
        return "layer" + juce::String(index + 1) + "." + suffix;
    }

    static float rawParam(DOOFAudioProcessor& processor, const juce::String& id)
    {
        auto* value = processor.apvts.getRawParameterValue(id);
        return value != nullptr ? value->load() : std::numeric_limits<float>::quiet_NaN();
    }

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    // Reaches a control by the component ID the strip publishes, so this test does not force
    // LayerStrip to expose its children just to be testable.
    template <typename ControlType>
    static ControlType* control(LayerStrip& strip, const char* componentID)
    {
        return dynamic_cast<ControlType*>(strip.findChildWithID(componentID));
    }

    static std::vector<std::unique_ptr<LayerStrip>> makeStrips(DOOFAudioProcessor& processor)
    {
        std::vector<std::unique_ptr<LayerStrip>> strips;
        for (int i = 0; i < processor.getNumLayers(); ++i)
            strips.push_back(std::make_unique<LayerStrip>(processor.apvts, i));
        return strips;
    }

    // The editor is created after the state already exists - on plugin open, on preset load, on
    // reopening a saved session - so a strip has to show the current values immediately rather
    // than only once something moves. A combo box populated after its attachment was made, for
    // instance, ends up blank until the parameter next changes, which nothing else here notices.
    void testStripsShowCurrentStateOnConstruction()
    {
        beginTest("(a) A strip shows its layer's current values the moment it is built");

        DOOFAudioProcessor processor;

        // Set before the strips exist, and deliberately not the defaults, so this cannot pass by
        // a control simply happening to start where the parameter did.
        setParamValue(processor, layerId(2, "type"),  (float) (int) ParamIDs::LayerType::click);
        setParamValue(processor, layerId(2, "level"), 0.61f);
        setParamValue(processor, layerId(2, "mute"),  1.0f);

        auto strips = makeStrips(processor);

        auto* type  = control<juce::ComboBox>  (*strips[2], LayerStrip::typeBoxID);
        auto* level = control<juce::Slider>    (*strips[2], LayerStrip::levelSliderID);
        auto* mute  = control<juce::TextButton>(*strips[2], LayerStrip::muteButtonID);

        expect(type != nullptr && level != nullptr && mute != nullptr, "A strip is missing a control");
        if (type == nullptr || level == nullptr || mute == nullptr)
            return;

        expectEquals(type->getSelectedItemIndex(), (int) ParamIDs::LayerType::click,
                     "Type combo did not show the existing value on construction");
        expectWithinAbsoluteError(level->getValue(), 0.61, 1.0e-5,
                                   "Level slider did not show the existing value on construction");
        expect(mute->getToggleState(), "Mute button did not show the existing value on construction");

        // The out-of-the-box patch must show up correctly too, since that is what a user opening
        // the plugin for the first time actually sees.
        auto* firstType = control<juce::ComboBox>(*strips[0], LayerStrip::typeBoxID);
        expectEquals(firstType->getSelectedItemIndex(), (int) ParamIDs::LayerType::sub,
                     "Layer 1's type combo does not show Sub on a fresh instance");

        for (int i = 1; i < processor.getNumLayers(); ++i)
            if (i != 2)
                expectEquals(control<juce::ComboBox>(*strips[(size_t) i], LayerStrip::typeBoxID)
                               ->getSelectedItemIndex(),
                             (int) ParamIDs::LayerType::off,
                             "Layer " + juce::String(i + 1) + "'s type combo does not show Off");
    }

    void testParameterMovesItsOwnStrip()
    {
        beginTest("(b) Moving a layer's parameter moves that strip's controls and no other's");

        DOOFAudioProcessor processor;
        auto strips = makeStrips(processor);

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            setParamValue(processor, layerId(i, "type"),  (float) (int) ParamIDs::LayerType::click);
            setParamValue(processor, layerId(i, "level"), 0.33f);
            setParamValue(processor, layerId(i, "mute"),  1.0f);
            setParamValue(processor, layerId(i, "solo"),  1.0f);

            for (int j = 0; j < processor.getNumLayers(); ++j)
            {
                const auto where = " (moved layer " + juce::String(i + 1)
                                     + ", inspected strip " + juce::String(j + 1) + ")";

                auto* type  = control<juce::ComboBox>  (*strips[(size_t) j], LayerStrip::typeBoxID);
                auto* level = control<juce::Slider>    (*strips[(size_t) j], LayerStrip::levelSliderID);
                auto* mute  = control<juce::TextButton>(*strips[(size_t) j], LayerStrip::muteButtonID);
                auto* solo  = control<juce::TextButton>(*strips[(size_t) j], LayerStrip::soloButtonID);

                expect(type != nullptr && level != nullptr && mute != nullptr && solo != nullptr,
                       "A strip is missing one of its controls" + where);
                if (type == nullptr || level == nullptr || mute == nullptr || solo == nullptr)
                    return;

                if (i == j)
                {
                    expectEquals(type->getSelectedItemIndex(), (int) ParamIDs::LayerType::click,
                                 "Type combo did not follow its parameter" + where);
                    expectWithinAbsoluteError(level->getValue(), 0.33, 1.0e-5,
                                               "Level slider did not follow its parameter" + where);
                    expect(mute->getToggleState(), "Mute button did not follow its parameter" + where);
                    expect(solo->getToggleState(), "Solo button did not follow its parameter" + where);
                }
                else
                {
                    expect(type->getSelectedItemIndex() != (int) ParamIDs::LayerType::click,
                           "Strip followed another layer's type, so it is wired to the wrong layer" + where);
                    expect(! mute->getToggleState(),
                           "Strip followed another layer's mute, so it is wired to the wrong layer" + where);
                    expect(! solo->getToggleState(),
                           "Strip followed another layer's solo, so it is wired to the wrong layer" + where);
                }
            }

            // Restored so the next iteration's "every other strip is at its default" still holds.
            setParamValue(processor, layerId(i, "type"),
                          (float) (i == 0 ? (int) ParamIDs::LayerType::sub
                                          : (int) ParamIDs::LayerType::off));
            setParamValue(processor, layerId(i, "level"), 1.0f);
            setParamValue(processor, layerId(i, "mute"),  0.0f);
            setParamValue(processor, layerId(i, "solo"),  0.0f);
        }
    }

    void testStripMovesItsOwnParameters()
    {
        beginTest("(c) Operating a strip's controls moves that layer's parameters and no other's");

        DOOFAudioProcessor processor;
        auto strips = makeStrips(processor);

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            auto* type  = control<juce::ComboBox>  (*strips[(size_t) i], LayerStrip::typeBoxID);
            auto* level = control<juce::Slider>    (*strips[(size_t) i], LayerStrip::levelSliderID);
            auto* solo  = control<juce::TextButton>(*strips[(size_t) i], LayerStrip::soloButtonID);

            expect(type != nullptr && level != nullptr && solo != nullptr, "A strip is missing a control");
            if (type == nullptr || level == nullptr || solo == nullptr)
                return;

            // sendNotificationSync, so the attachment has written through before we read back.
            type->setSelectedItemIndex((int) ParamIDs::LayerType::click, juce::sendNotificationSync);
            level->setValue(0.42, juce::sendNotificationSync);
            solo->setToggleState(true, juce::sendNotificationSync);

            const auto where = " (drove strip " + juce::String(i + 1) + ")";

            expectWithinAbsoluteError(rawParam(processor, layerId(i, "type")),
                                       (float) (int) ParamIDs::LayerType::click, 1.0e-6f,
                                       "Type combo did not reach its parameter" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "level")), 0.42f, 1.0e-5f,
                                       "Level slider did not reach its parameter" + where);
            expectWithinAbsoluteError(rawParam(processor, layerId(i, "solo")), 1.0f, 1.0e-6f,
                                       "Solo button did not reach its parameter" + where);

            for (int j = 0; j < processor.getNumLayers(); ++j)
                if (j != i)
                    expectWithinAbsoluteError(rawParam(processor, layerId(j, "level")), 1.0f, 1.0e-6f,
                                               "Driving one strip changed layer " + juce::String(j + 1)
                                                 + "'s level" + where);

            type->setSelectedItemIndex(i == 0 ? (int) ParamIDs::LayerType::sub
                                              : (int) ParamIDs::LayerType::off, juce::sendNotificationSync);
            level->setValue(1.0, juce::sendNotificationSync);
            solo->setToggleState(false, juce::sendNotificationSync);
        }
    }

    // §6's GUI check: "solo layers 1 and 3 - only those are audible, the rest visibly dim".
    // Driven through refreshAppearance() rather than the poll timer, since a unit test has no
    // message loop running; the timer's only job is to call this, which (a) already proves is
    // wired by showing the correct appearance the moment a strip is built.
    void testSoloLightsAndDimsTheOtherStrips()
    {
        beginTest("(d) Soloing layers 1 and 3 lights those two and dims the other Sub layers");

        DOOFAudioProcessor processor;

        // All five audible to start, so any dimming that appears is caused by solo alone.
        for (int i = 0; i < processor.getNumLayers(); ++i)
            setParamValue(processor, layerId(i, "type"), (float) (int) ParamIDs::LayerType::sub);

        auto strips = makeStrips(processor);
        auto refreshAll = [&strips] { for (auto& strip : strips) strip->refreshAppearance(); };

        refreshAll();
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            expect(! strips[(size_t) i]->isSoloLit(),
                   "Layer " + juce::String(i + 1) + " is lit with nothing soloed");
            expect(! strips[(size_t) i]->isDimmed(),
                   "Layer " + juce::String(i + 1) + " is dimmed with nothing soloed");
        }

        setParamValue(processor, layerId(0, "solo"), 1.0f);
        setParamValue(processor, layerId(2, "solo"), 1.0f);
        refreshAll();

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const bool soloed = (i == 0 || i == 2);
            const auto where  = " on layer " + juce::String(i + 1);

            expect(strips[(size_t) i]->isSoloLit() == soloed,
                   juce::String(soloed ? "A soloed layer is not lit" : "A non-soloed layer is lit") + where);
            expect(strips[(size_t) i]->isDimmed() == ! soloed,
                   juce::String(soloed ? "A soloed layer is dimmed"
                                       : "A layer silenced by another's solo is not dimmed") + where);
        }

        // Muting a soloed layer silences it, but it is silent for its own reason and keeps its
        // solo, so it stays lit and must not dim - dimming is reserved for having no local cause.
        setParamValue(processor, layerId(0, "mute"), 1.0f);
        refreshAll();

        expect(strips[0]->isSoloLit(), "A soloed layer stopped being lit once it was also muted");
        expect(! strips[0]->isDimmed(), "A muted layer was dimmed, but its mute is the visible cause");

        // An Off layer is not in the mix, so it neither lights nor dims however solo is set.
        setParamValue(processor, layerId(4, "type"), (float) (int) ParamIDs::LayerType::off);
        setParamValue(processor, layerId(4, "solo"), 1.0f);
        refreshAll();

        expect(! strips[4]->isSoloLit(), "An Off layer lit up when soloed");
        expect(! strips[4]->isDimmed(), "An Off layer was dimmed");

        // With every solo cleared the whole strip returns to plain, so dimming is genuinely tied
        // to the solo state and not latched by the first refresh that set it.
        for (int i = 0; i < processor.getNumLayers(); ++i)
            setParamValue(processor, layerId(i, "solo"), 0.0f);
        refreshAll();

        for (int i = 0; i < processor.getNumLayers(); ++i)
            expect(! strips[(size_t) i]->isDimmed() && ! strips[(size_t) i]->isSoloLit(),
                   "Layer " + juce::String(i + 1) + " did not return to plain once solo was cleared");
    }
};

static Phase4LayerStripTest phase4LayerStripTest;

// Phase4CanvasRetargetTest — selecting a layer points the canvas at that layer's curves, and
// doing so mid-drag does not leave an envelope model stuck inside an undo transaction.
//
// That second half is the reason setModels cancels first. A gesture is begun in mouseDown on one
// model and ended in mouseUp on whatever the canvas is pointing at by then, so a naive swap
// orphans the open transaction on the outgoing model - after which every later edit on that layer
// silently coalesces into it, and one undo throws away an unbounded amount of work.
class Phase4CanvasRetargetTest : public juce::UnitTest
{
public:
    Phase4CanvasRetargetTest() : juce::UnitTest("Phase4CanvasRetarget") {}

    void runTest() override
    {
        testSelectingALayerRetargetsTheCanvas();
        testSwappingMidDragLeavesNoOpenTransaction();
        testSwitchingLayersWhileANoteRingsDoesNotDisturbTheAudio();
    }

private:
    // The canvas maps pitch onto the range [20, 220] over its height, so the seeded first node at
    // (t=0, 150 Hz) lands 130/200 of the way up. Computed from the live height rather than hunted
    // for, so a mapping change shows up as this test missing the node instead of quietly hitting
    // something else - and a layout change (Phase 6 put a panel under the canvas) cannot.
    static juce::Point<float> pitchNodeZeroPixel(const juce::Component& canvas)
    {
        return { 0.0f, (float) canvas.getHeight() * (1.0f - 130.0f / 200.0f) };
    }

    static juce::MouseEvent mouseEventAt(juce::Component* c, juce::Point<float> position,
                                          int clicks = 1, bool wasDragged = false)
    {
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position,
                                 juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                 c, c, juce::Time::getCurrentTime(), position,
                                 juce::Time::getCurrentTime(), clicks, wasDragged);
    }

    template <typename ChildType>
    static juce::Array<ChildType*> childrenOfType(juce::Component& parent)
    {
        juce::Array<ChildType*> found;
        for (auto* child : parent.getChildren())
            if (auto* typed = dynamic_cast<ChildType*>(child))
                found.add(typed);
        return found;
    }

    void testSelectingALayerRetargetsTheCanvas()
    {
        beginTest("(a) Selecting a layer points the canvas at that layer's curves");

        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> editor(processor.createEditor());
        editor->setBounds(0, 0, 800, 600);

        auto canvases = childrenOfType<EnvelopeCanvas>(*editor);
        auto strips   = childrenOfType<LayerStrip>(*editor);

        expect(canvases.size() == 1 && strips.size() == processor.getNumLayers(),
               "Editor does not hold one canvas and one strip per layer");
        if (canvases.size() != 1 || strips.size() != processor.getNumLayers())
            return;

        const int before1 = processor.getLayer(0).pitchModel.getNumNodes();
        const int before3 = processor.getLayer(2).pitchModel.getNumNodes();

        // Select layer 3 the way a user would, then add a node on the canvas.
        strips[2]->mouseDown(mouseEventAt(strips[2], {}));
        canvases[0]->mouseDoubleClick(mouseEventAt(canvases[0], { 300.0f, 200.0f }, 2));

        expectEquals(processor.getLayer(2).pitchModel.getNumNodes(), before3 + 1,
                     "Editing the canvas after selecting layer 3 did not reach layer 3");
        expectEquals(processor.getLayer(0).pitchModel.getNumNodes(), before1,
                     "Editing the canvas after selecting layer 3 still reached layer 1");
    }

    // §6's "click between layers while a note rings - no audio dropout". Stated as a null test
    // rather than as a click/glitch threshold: selecting a layer is a GUI action that must not
    // reach the audio thread at all, so the rendered block should come out bit-identical to the
    // same render with nobody touching the interface. Anything weaker would tolerate a small
    // disturbance, and there is no reason to allow one.
    void testSwitchingLayersWhileANoteRingsDoesNotDisturbTheAudio()
    {
        beginTest("(c) Clicking between layers while a note rings leaves the audio untouched");

        static constexpr int blockSize  = 256;
        static constexpr int numBlocks  = 16;
        static constexpr double sampleRate = 44100.0;

        // withSwitching renders the same note while clicking through the layer strips between
        // blocks, exactly as a user auditioning layers mid-tail would.
        auto render = [](bool withSwitching)
        {
            DOOFAudioProcessor processor;
            std::unique_ptr<juce::AudioProcessorEditor> editor(processor.createEditor());
            editor->setBounds(0, 0, 800, 600);

            auto strips = childrenOfType<LayerStrip>(*editor);

            processor.prepareToPlay(sampleRate, blockSize);

            std::vector<float> out;
            juce::AudioBuffer<float> buffer(2, blockSize);

            for (int block = 0; block < numBlocks; ++block)
            {
                if (withSwitching && strips.size() > 0)
                {
                    auto* strip = strips[block % strips.size()];
                    strip->mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                                                       {}, juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                                       strip, strip, juce::Time::getCurrentTime(), {},
                                                       juce::Time::getCurrentTime(), 1, false));
                }

                juce::MidiBuffer midi;
                if (block == 0)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);

                processor.processBlock(buffer, midi);

                const auto* channel = buffer.getReadPointer(0);
                for (int i = 0; i < blockSize; ++i)
                    out.push_back(channel[i]);
            }

            return out;
        };

        const auto quiet    = render(false);
        const auto switched = render(true);

        expectEquals((int) switched.size(), (int) quiet.size(), "Renders are different lengths");
        if (switched.size() != quiet.size())
            return;

        double worstDifference = 0.0;
        int worstAt = -1;
        for (size_t i = 0; i < quiet.size(); ++i)
        {
            const double difference = std::abs((double) switched[i] - (double) quiet[i]);
            if (difference > worstDifference) { worstDifference = difference; worstAt = (int) i; }
        }

        expect(worstDifference == 0.0,
               "Switching layers changed the audio (worst difference " + juce::String(worstDifference)
                 + " at sample " + juce::String(worstAt) + "), so a GUI action is reaching the "
                   "audio thread");

        // Guards against both renders being silent, which would satisfy the comparison above
        // while proving nothing about dropouts.
        float peak = 0.0f;
        for (const auto sample : quiet)
            peak = juce::jmax(peak, std::abs(sample));

        expect(peak > 0.1f, "The reference render is near-silent (peak " + juce::String(peak)
                              + "), so there was no ringing note to interrupt");
    }

    void testSwappingMidDragLeavesNoOpenTransaction()
    {
        beginTest("(b) Switching layers mid-drag leaves the outgoing model's undo history intact");

        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> editor(processor.createEditor());
        editor->setBounds(0, 0, 800, 600);

        auto canvases = childrenOfType<EnvelopeCanvas>(*editor);
        auto strips   = childrenOfType<LayerStrip>(*editor);
        if (canvases.size() != 1 || strips.size() != processor.getNumLayers())
            return;

        auto& pitch = processor.getLayer(0).pitchModel;
        const double originalValue = pitch.getNode(0).value;

        // Begin a node drag on layer 1 and leave it open.
        canvases[0]->mouseDown(mouseEventAt(canvases[0], pitchNodeZeroPixel(*canvases[0])));
        canvases[0]->mouseDrag(mouseEventAt(canvases[0], { 40.0f, 220.0f }, 1, true));

        // Without this the rest of the test is vacuous: if the press missed the node handle no
        // gesture was ever opened, and there would be nothing for the swap to mishandle.
        expect(std::abs(pitch.getNode(0).value - originalValue) > 1.0e-9,
               "The drag never moved a node, so no gesture was open and this test proves nothing");

        // Switch layers with the drag still in progress.
        strips[2]->mouseDown(mouseEventAt(strips[2], {}));

        // Two further edits on the layer just left. If its transaction were still open they would
        // both fall inside it, and one undo would discard both plus the drag.
        const int afterSwap = pitch.getNumNodes();
        pitch.addNode(0.11, 100.0);
        pitch.addNode(0.12, 101.0);
        expectEquals(pitch.getNumNodes(), afterSwap + 2, "The two edits did not both land");

        pitch.undo();
        expectEquals(pitch.getNumNodes(), afterSwap + 1,
                     "One undo removed more than the last edit, so the drag's transaction was "
                     "left open when the canvas switched layers");
    }
};

static Phase4CanvasRetargetTest phase4CanvasRetargetTest;

// Phase4ContextualPanelTest — §4.6: the contextual panel swaps with the selected layer's type.
// Sub shows the canvas and its toolbar; Click and Off replace both with a placeholder.
//
// Subtest (c) is the one worth having. The type can move with no click anywhere in this editor -
// host automation and preset loads both do it - so the panel is driven by a poll, and a poll that
// was never started fails in exactly the way the click path cannot reveal.
class Phase4ContextualPanelTest : public juce::UnitTest
{
public:
    Phase4ContextualPanelTest() : juce::UnitTest("Phase4ContextualPanel") {}

    void runTest() override
    {
        testPanelFollowsTheSelectedLayersType();
        testToolbarHidesWithTheCanvas();
        testToolbarFollowsTheSelectedLayer();
        testLengthFieldsFollowTheSelectedLayer();
        testAutomatingTheTypeSwapsThePanelWithoutAClick();
    }

private:
    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    template <typename ChildType>
    static juce::Array<ChildType*> childrenOfType(juce::Component& parent)
    {
        juce::Array<ChildType*> found;
        for (auto* child : parent.getChildren())
            if (auto* typed = dynamic_cast<ChildType*>(child))
                found.add(typed);
        return found;
    }

    struct Editor
    {
        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> editor;
        EnvelopeCanvas* canvas = nullptr;
        juce::Label* placeholder = nullptr;
        juce::Array<LayerStrip*> strips;
    };

    // Built after the caller has set any parameters it needs, since the editor reads the state
    // it is constructed against.
    static void open(Editor& e)
    {
        e.editor.reset(e.processor.createEditor());
        e.editor->setBounds(0, 0, 800, 600);
        e.canvas = childrenOfType<EnvelopeCanvas>(*e.editor).getFirst();
        e.strips = childrenOfType<LayerStrip>(*e.editor);
        e.placeholder = dynamic_cast<juce::Label*>(
            e.editor->findChildWithID(DOOFAudioProcessorEditor::placeholderID));
    }

    static void clickStrip(Editor& e, int index)
    {
        auto* strip = e.strips[index];
        strip->mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {},
                                           juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                           strip, strip, juce::Time::getCurrentTime(), {},
                                           juce::Time::getCurrentTime(), 1, false));
    }

    void testPanelFollowsTheSelectedLayersType()
    {
        beginTest("(a) Sub shows the canvas, Click the click panel, Off a placeholder");

        Editor e;
        setParamValue(e.processor, "layer2.type", (float) (int) ParamIDs::LayerType::click);
        open(e);

        expect(e.canvas != nullptr && e.placeholder != nullptr && e.strips.size() == 5,
               "Editor is missing the canvas, the placeholder or the strips");
        if (e.canvas == nullptr || e.placeholder == nullptr || e.strips.size() != 5)
            return;

        // Layer 1 is Sub out of the box, and is selected on open.
        expect(e.canvas->isVisible(), "The canvas is hidden for a Sub layer");
        expect(! e.placeholder->isVisible(), "The placeholder is showing over a Sub layer");

        // Phase 5 replaced the Click placeholder with a real panel.
        auto* clickPanel = e.editor->findChildWithID(ClickPanel::panelID);
        expect(clickPanel != nullptr, "Editor has no click panel");
        if (clickPanel == nullptr)
            return;

        expect(! clickPanel->isVisible(), "The click panel is showing over a Sub layer");

        clickStrip(e, 1);
        expect(! e.canvas->isVisible(), "The canvas is still showing for a Click layer");
        expect(clickPanel->isVisible(), "No click panel for a Click layer");
        expect(! e.placeholder->isVisible(), "The placeholder is showing over the click panel");

        clickStrip(e, 2);
        expect(! e.canvas->isVisible(), "The canvas is still showing for an Off layer");
        expect(! clickPanel->isVisible(), "The click panel is still showing for an Off layer");
        expect(e.placeholder->isVisible(), "No placeholder for an Off layer");
        expect(e.placeholder->getText().containsIgnoreCase("off"),
               "The Off placeholder does not say the layer is off, it says: "
                 + e.placeholder->getText());

        clickStrip(e, 0);
        expect(e.canvas->isVisible(), "The canvas did not come back on returning to a Sub layer");
        expect(! e.placeholder->isVisible(), "The placeholder outlived the return to a Sub layer");
    }

    void testToolbarHidesWithTheCanvas()
    {
        beginTest("(b) The canvas toolbar hides with the canvas, but the global controls stay");

        Editor e;
        open(e);
        if (e.canvas == nullptr)
            return;

        // Every button and combo in the editor, by their visible text, before and after.
        auto visibleTexts = [&e]
        {
            juce::StringArray names;
            for (auto* child : e.editor->getChildren())
                if (child->isVisible())
                    if (auto* button = dynamic_cast<juce::Button*>(child))
                        names.add(button->getButtonText());
            return names;
        };

        const auto whenSub = visibleTexts();
        expect(whenSub.contains("Log Scale (Pitch)"), "The log toggle is missing for a Sub layer");
        expect(whenSub.contains("Undo") && whenSub.contains("Save..."),
               "The global controls are missing for a Sub layer");

        clickStrip(e, 2); // an Off layer
        const auto whenOff = visibleTexts();

        expect(! whenOff.contains("Log Scale (Pitch)"),
               "The log toggle still edits a curve that is no longer on screen");

        // These are not per-layer, so hiding them would be wrong: undo spans every layer's edits
        // and the preset buttons act on the whole patch.
        expect(whenOff.contains("Undo") && whenOff.contains("Redo"),
               "Undo/redo were hidden with the canvas, but they are global");
        expect(whenOff.contains("Save...") && whenOff.contains("Load..."),
               "The preset buttons were hidden with the canvas, but they are global");
    }

    // Finds a control by the text it displays, since the editor publishes a component ID only for
    // the placeholder. Buttons and combo boxes are named distinctly enough for this to be exact.
    template <typename ControlType>
    static ControlType* controlNamed(juce::Component& parent, const juce::String& name)
    {
        for (auto* child : parent.getChildren())
            if (auto* typed = dynamic_cast<ControlType*>(child))
                if (typed->getName() == name || typed->getComponentID() == name)
                    return typed;
        return nullptr;
    }

    void testToolbarFollowsTheSelectedLayer()
    {
        beginTest("(d) The log toggle and editing curve are remembered per layer");

        Editor e;
        // Every layer Sub, so the toolbar is visible whichever one is selected.
        for (int i = 0; i < e.processor.getNumLayers(); ++i)
            setParamValue(e.processor, "layer" + juce::String(i + 1) + ".type",
                          (float) (int) ParamIDs::LayerType::sub);
        open(e);

        auto* logToggle = controlNamed<juce::ToggleButton>(*e.editor, "Log Scale (Pitch)");
        expect(logToggle != nullptr, "Could not find the log toggle");
        if (logToggle == nullptr)
            return;

        // Layer 1: turn log on, the way a user would.
        logToggle->setToggleState(true, juce::sendNotificationSync);
        expect(e.processor.getLayerViewPrefs(0).pitchLogScale,
               "Toggling log did not reach the selected layer's preferences");

        // Layer 2 has never been touched, so it must show the default rather than layer 1's.
        clickStrip(e, 1);
        expect(! logToggle->getToggleState(),
               "Switching layers carried the previous layer's log setting across");
        expect(! e.processor.getLayerViewPrefs(1).pitchLogScale,
               "Merely selecting a layer wrote a preference onto it");

        // The write-back is the hazard: pushing a preference into the toggle fires its callback
        // unless suppressed, which would have layer 2 overwrite itself with layer 1's value.
        expect(e.processor.getLayerViewPrefs(0).pitchLogScale,
               "Selecting layer 2 clobbered layer 1's stored log setting");

        // And back again restores it.
        clickStrip(e, 0);
        expect(logToggle->getToggleState(),
               "Returning to layer 1 did not restore its log setting");
    }

    void testLengthFieldsFollowTheSelectedLayer()
    {
        beginTest("(e) The Length fields read and write the selected layer's models");

        Editor e;
        for (int i = 0; i < e.processor.getNumLayers(); ++i)
            setParamValue(e.processor, "layer" + juce::String(i + 1) + ".type",
                          (float) (int) ParamIDs::LayerType::sub);

        // Distinct lengths set before the editor exists, so the fields must read them on open.
        e.processor.getLayer(0).pitchModel.setLength(0.11);
        e.processor.getLayer(2).pitchModel.setLength(0.33);
        open(e);

        auto* pitchLength = controlNamed<juce::Label>(*e.editor, "");
        juce::Array<juce::Label*> editableLabels;
        for (auto* child : e.editor->getChildren())
            if (auto* label = dynamic_cast<juce::Label*>(child))
                if (label->isEditable())
                    editableLabels.add(label);

        expect(editableLabels.size() == 2, "Expected exactly two editable Length fields, found "
                                             + juce::String(editableLabels.size()));
        if (editableLabels.size() != 2)
            return;

        pitchLength = editableLabels[0];

        expectWithinAbsoluteError(pitchLength->getText().getDoubleValue(), 0.11, 1.0e-3,
                                   "The pitch Length field did not show layer 1's length on open");

        clickStrip(e, 2);
        expectWithinAbsoluteError(pitchLength->getText().getDoubleValue(), 0.33, 1.0e-3,
                                   "The pitch Length field did not follow the selection to layer 3");

        // Editing the field must reach layer 3, and must leave layer 1 alone.
        pitchLength->setText("0.44", juce::sendNotificationSync);
        expectWithinAbsoluteError(e.processor.getLayer(2).pitchModel.getLength(), 0.44, 1.0e-9,
                                   "Editing the Length field did not reach the selected layer");
        expectWithinAbsoluteError(e.processor.getLayer(0).pitchModel.getLength(), 0.11, 1.0e-9,
                                   "Editing the Length field reached layer 1 as well");
    }

    void testAutomatingTheTypeSwapsThePanelWithoutAClick()
    {
        beginTest("(f) Automating the selected layer's type swaps the panel with no click");

        Editor e;
        open(e);
        if (e.canvas == nullptr || e.placeholder == nullptr)
            return;

        expect(e.canvas->isVisible(), "The canvas should start visible on the default Sub layer");

        // Exactly what a host automating the parameter does: nothing touches the editor.
        setParamValue(e.processor, "layer1.type", (float) (int) ParamIDs::LayerType::off);

        expect(e.canvas->isVisible(),
               "The panel changed before the poll could have run, so this test is not measuring "
               "the poll at all");

        // Long enough for a 30 Hz timer to have fired several times.
        juce::MessageManager::getInstance()->runDispatchLoopUntil(200);

        expect(! e.canvas->isVisible(),
               "The canvas is still showing after the layer was automated to Off, so the poll "
               "never ran");
        expect(e.placeholder->isVisible() && e.placeholder->getText().containsIgnoreCase("off"),
               "The placeholder did not appear after the layer was automated to Off");
    }
};

static Phase4ContextualPanelTest phase4ContextualPanelTest;

// Phase5MidiDispatchTest — Phase 5 §6 Verify: "Render and assert the click onset is sample-aligned
// to note-on." Pins the sample-accurate dispatch added in Step 1a, which replaced a loop that
// drained the whole MidiBuffer before rendering anything and so fired every note-on at sample 0 —
// up to 11 ms early on a 512-sample block. Inaudible on the sub's slow attack, which is how it
// survived four phases; audible timing slop on a click transient.
//
// Deliberately not phrased as "the first non-zero sample is at N". SubVoice::startBody sets
// phase = 0, so sin(0) = 0 makes the sample at the note-on itself exactly zero and the first
// audible one land at N+1 — an assertion on the first non-zero index would encode that off-by-one
// and would break the moment a click type starts on a non-zero sample. The two halves asserted
// here say the same thing exactly and without depending on any voice's starting waveform:
//   1. every sample before the event is exactly zero, and
//   2. from the event onward the render is bit-identical to the same note taken at sample 0.
class Phase5MidiDispatchTest : public juce::UnitTest
{
public:
    Phase5MidiDispatchTest() : juce::UnitTest("Phase5MidiDispatch") {}

    void runTest() override
    {
        testNoteOnSoundsAtItsSamplePosition();
        testLaterEventDoesNotReachBackwards();
    }

private:
    static constexpr double kSampleRate = 44100.0;
    static constexpr int kBlockSize = 512;
    static constexpr int kTail = 4096;

    // Renders `totalSamples` of the default patch in kBlockSize blocks, placing a note-on at the
    // given absolute sample offset. prepareToPlay is called per render, so the voices start Idle
    // and the gain smoothers sit on their targets — a ramp in one render but not another would
    // show up as a mismatch that has nothing to do with dispatch timing.
    static std::vector<float> renderWithNoteAt(int offset, int totalSamples)
    {
        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        processor.prepareToPlay(kSampleRate, kBlockSize);

        std::vector<float> out;
        out.reserve((size_t) totalSamples);

        juce::AudioBuffer<float> buffer(2, kBlockSize);
        for (int blockStart = 0; blockStart < totalSamples; blockStart += kBlockSize)
        {
            juce::MidiBuffer midi;
            if (offset >= blockStart && offset < blockStart + kBlockSize)
                midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), offset - blockStart);

            processor.processBlock(buffer, midi);

            const auto* channel = buffer.getReadPointer(0);
            for (int i = 0; i < kBlockSize; ++i)
                out.push_back(channel[i]);
        }

        return out;
    }

    // First index at which the two spans differ bit-for-bit, or -1 if they are identical.
    // Compared as raw bytes because bit-identical is the actual claim, and it also keeps the
    // compiler's float-equality warning out of the build.
    static int firstDifference(const float* a, const float* b, int count)
    {
        for (int i = 0; i < count; ++i)
            if (std::memcmp(a + i, b + i, sizeof(float)) != 0)
                return i;

        return -1;
    }

    // The core check: a note-on at sample N is silent before N and, from N onward, produces
    // exactly the render it would have produced had it arrived at sample 0.
    void testNoteOnSoundsAtItsSamplePosition()
    {
        beginTest("A note-on at sample N sounds at sample N, not at the start of the block");

        const auto reference = renderWithNoteAt(0, kTail);

        // 1 and 511 sit at the extremes of a block; 37 and 128 are ordinary interior positions.
        // 1 is included even though it can only prove one sample of silence, because it is the
        // offset most likely to be lost to an off-by-one in the cursor arithmetic.
        for (const int offset : { 1, 37, 128, 511 })
        {
            const auto shifted = renderWithNoteAt(offset, kTail + kBlockSize);

            const std::vector<float> silence((size_t) offset, 0.0f);
            const int soundedEarly = firstDifference(shifted.data(), silence.data(), offset);
            expect(soundedEarly < 0,
                   "Note-on at sample " + juce::String(offset) + " produced output at sample "
                       + juce::String(soundedEarly) + ", before the event");

            const int diverged = firstDifference(shifted.data() + offset, reference.data(), kTail);
            expect(diverged < 0,
                   "Note-on at sample " + juce::String(offset)
                       + " does not render identically to the same note at sample 0; they first "
                         "differ "
                       + juce::String(diverged) + " samples after the note-on");
        }
    }

    // A second event later in the same block must not disturb what was already rendered before it.
    // Under the old drain-the-buffer-first dispatch both note-ons landed on sample 0, so the first
    // note never sounded at all: the second arrived while the voice was still at envTime 0 and
    // choked it immediately. Rendering in spans is what makes the first note's span independent.
    void testLaterEventDoesNotReachBackwards()
    {
        beginTest("A second note-on later in the block leaves the samples before it untouched");

        const auto single = renderWithNoteAt(0, kTail);

        for (const int secondOffset : { 64, 300 })
        {
            DOOFAudioProcessor processor;
            Phase9Compat::withoutLimiter(processor);
            processor.prepareToPlay(kSampleRate, kBlockSize);

            juce::AudioBuffer<float> buffer(2, kBlockSize);
            juce::MidiBuffer midi;
            midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
            midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), secondOffset);
            processor.processBlock(buffer, midi);

            const int diverged = firstDifference(buffer.getReadPointer(0), single.data(), secondOffset);
            expect(diverged < 0,
                   "A note-on at sample " + juce::String(secondOffset)
                       + " changed sample " + juce::String(diverged)
                       + ", which was rendered before it arrived");

            // Without this the test above would still pass on a buffer that had gone silent, which
            // is exactly the failure the old dispatch produced.
            expect(single[(size_t) secondOffset / 2] != 0.0f,
                   "The first note is silent halfway to the second event, so the check above is "
                   "comparing silence against silence and proving nothing");
        }
    }
};

static Phase5MidiDispatchTest phase5MidiDispatchTest;

// Phase5ClickRoutingTest — that a layer's type actually selects which voice it is mixed from.
//
// (a) exists to pin a bug that was live for the whole of Phase 4 and was invisible from the GUI.
// getLayerFlags only ever asked whether a layer's type was Off, so a Click layer read as audible,
// received its level, and rendered its SubVoice: setting a layer to Click made it sound exactly
// like a Sub. Nothing in Phase 4 could catch that, because Click was a label with no engine
// behind it and no test asserted the two produced different audio.
//
// The rest of the class checks that adding a second voice per layer did not disturb what §3.3
// already guarantees — superposition and the mute/solo rules have to hold across mixed types, not
// just across five Sub layers.
class Phase5ClickRoutingTest : public juce::UnitTest
{
public:
    Phase5ClickRoutingTest() : juce::UnitTest("Phase5ClickRouting") {}

    void runTest() override
    {
        testClickDoesNotSoundLikeSub();
        testEachClickTypeIsDistinct();
        testEmptySampleSlotsAreSilent();
        testSuperpositionAcrossMixedTypes();
        testMixerRulesApplyToClickLayers();
    }

private:
    static constexpr int kNumSamples = 4096;
    static constexpr double kSampleRate = 44100.0;

    // Written by real-world value so the parameter does its own normalisation, rather than
    // hardcoding normalised constants that would rot silently if a range changed. Same helper the
    // Phase 4 mixer and state tests use.
    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    static juce::String layerId(int index, const juce::String& suffix)
    {
        return "layer" + juce::String(index + 1) + "." + suffix;
    }

    // prepareToPlay per render, so every voice starts idle and the gain smoothers sit on their
    // targets — a ramp in one render but not another would look like a routing difference.
    static std::vector<float> render(DOOFAudioProcessor& processor)
    {
        processor.prepareToPlay(kSampleRate, kNumSamples);

        juce::AudioBuffer<float> buffer(2, kNumSamples);
        juce::MidiBuffer midi;
        midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
        processor.processBlock(buffer, midi);

        std::vector<float> out((size_t) kNumSamples);
        const auto* channel = buffer.getReadPointer(0);
        for (int i = 0; i < kNumSamples; ++i)
            out[(size_t) i] = channel[i];
        return out;
    }

    // Layer 1 only, set to Click with the given choice index; layers 2-5 stay Off.
    static std::vector<float> renderClick(int clickTypeIndex)
    {
        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        setParamValue(processor, layerId(0, "type"), (float) (int) ParamIDs::LayerType::click);
        setParamValue(processor, layerId(0, "click.type"), (float) clickTypeIndex);
        return render(processor);
    }

    static float peakOf(const std::vector<float>& samples)
    {
        float peak = 0.0f;
        for (const auto s : samples)
            peak = juce::jmax(peak, std::abs(s));
        return peak;
    }

    static double biggestDifference(const std::vector<float>& a, const std::vector<float>& b)
    {
        double worst = 0.0;
        for (size_t i = 0; i < a.size(); ++i)
            worst = juce::jmax(worst, std::abs((double) a[i] - (double) b[i]));
        return worst;
    }

    // (a) The Phase 4 bug, pinned. Both halves are needed: a Click layer that rendered silence
    // would also "differ from a Sub", and would be just as wrong.
    void testClickDoesNotSoundLikeSub()
    {
        beginTest("(a) A Click layer does not render its SubVoice");

        DOOFAudioProcessor subProcessor;
        Phase9Compat::withoutLimiter(subProcessor);
        const auto sub = render(subProcessor); // the factory patch: layer 1 Sub, the rest Off

        const auto click = renderClick((int) ParamIDs::ClickType::tick);

        expect(peakOf(click) > 0.0f,
               "A Click layer rendered pure silence, so it is audible per section 3.3 but has no "
               "voice behind it");

        expect(biggestDifference(sub, click) > 0.1,
               "A Click layer renders the same audio as a Sub layer - the type is not selecting "
               "which voice the layer is mixed from");
    }

    // (b) Selecting a type must change the sound, not merely be stored. Without this, routing
    // every Click layer to a single hardcoded flavour would pass (a) unnoticed.
    void testEachClickTypeIsDistinct()
    {
        beginTest("(b) Each synthesised click type renders its own sound");

        std::vector<std::vector<float>> rendered;
        for (int type = 0; type < ClickVoice::kNumTypes; ++type)
        {
            rendered.push_back(renderClick(type));

            expect(peakOf(rendered.back()) > 0.0f,
                   "Click type " + juce::String(type) + " rendered silence");
        }

        for (size_t a = 0; a < rendered.size(); ++a)
            for (size_t b = a + 1; b < rendered.size(); ++b)
                expect(biggestDifference(rendered[a], rendered[b]) > 1.0e-3,
                       "Click types " + juce::String((int) a) + " and " + juce::String((int) b)
                         + " render the same audio, so click.type is not reaching the voice");
    }

    // (c) The four reserved sample slots have no content behind them yet. §2's fixed-range
    // reasoning only works if an empty slot is genuinely silent — falling back to a synthesised
    // type would mean a preset saved against a slot changed sound depending on which build opened
    // it, which is exactly what fixing the choice list at eight entries exists to prevent.
    void testEmptySampleSlotsAreSilent()
    {
        beginTest("(c) A click sample slot with no content behind it is silent, not a fallback");

        for (int slot = ParamIDs::firstClickSampleSlot;
             slot < ParamIDs::firstClickSampleSlot + ParamIDs::numClickSampleSlots; ++slot)
        {
            // Only an empty slot can be checked. A build with license-clear samples in
            // resources/clicks/ legitimately fills some, and this test must keep passing then.
            DOOFAudioProcessor probe;
            Phase9Compat::withoutLimiter(probe);
            if (probe.getClickSamples().slots()[slot - ParamIDs::firstClickSampleSlot].isLoaded())
                continue;

            const auto rendered = renderClick(slot);

            int soundedAt = -1;
            for (int i = 0; i < kNumSamples; ++i)
                if (rendered[(size_t) i] != 0.0f)
                {
                    soundedAt = i;
                    break;
                }

            expect(soundedAt < 0,
                   "Empty sample slot " + juce::String(slot) + " produced output at sample "
                     + juce::String(soundedAt) + " - an absent sample must be silent, not a "
                       "fallback to some other sound");
        }
    }

    // (d) §3.3's superposition, now across mixed types. The Phase 4 version of this check used
    // five Sub layers, so it could not have noticed a second voice being summed twice, or a
    // layer's click leaking into a neighbour.
    void testSuperpositionAcrossMixedTypes()
    {
        beginTest("(d) A mix of Sub and Click layers equals the sum of the parts");

        // Alternating types, and a different click flavour on each Click layer, so no two layers
        // render the same signal. Layer 5 stays Off.
        const int types[] {
            (int) ParamIDs::LayerType::sub,   (int) ParamIDs::LayerType::click,
            (int) ParamIDs::LayerType::sub,   (int) ParamIDs::LayerType::click,
            (int) ParamIDs::LayerType::off
        };
        const int clickTypes[] {
            0, (int) ParamIDs::ClickType::noise, 0, (int) ParamIDs::ClickType::thump, 0
        };

        auto configure = [&](DOOFAudioProcessor& processor)
        {
            for (int i = 0; i < processor.getNumLayers(); ++i)
            {
                setParamValue(processor, layerId(i, "type"),  (float) types[i]);
                setParamValue(processor, layerId(i, "level"), 1.0f);
                setParamValue(processor, layerId(i, "click.type"), (float) clickTypes[i]);

                // Distinct pitches, so a mixer reading one layer's sub voice for every layer
                // cannot pass by rendering the same signal five times.
                processor.getLayer(i).pitchModel.moveNode(0, 0.0, 60.0 + 25.0 * i);
            }
        };

        DOOFAudioProcessor processor;
        Phase9Compat::withoutLimiter(processor);
        configure(processor);
        const auto mixed = render(processor);

        // Each audible layer alone, via solo, so the solo path is exercised rather than sidestepped
        // by switching the others Off. Layer 5 is Off and section 3.3 ignores an Off layer's solo,
        // so it is left out rather than rendered as a silent part.
        std::vector<double> summed((size_t) kNumSamples, 0.0);
        for (int layerIndex = 0; layerIndex < 4; ++layerIndex)
        {
            DOOFAudioProcessor alone;
            Phase9Compat::withoutLimiter(alone);
            configure(alone);
            setParamValue(alone, layerId(layerIndex, "solo"), 1.0f);

            const auto part = render(alone);

            expect(peakOf(part) > 0.0f,
                   "Layer " + juce::String(layerIndex + 1) + " is silent when soloed, so this "
                     "superposition check is summing nothing for it");

            for (int i = 0; i < kNumSamples; ++i)
                summed[(size_t) i] += (double) part[(size_t) i];
        }

        double worstError = 0.0;
        int worstIndex = -1;
        for (int i = 0; i < kNumSamples; ++i)
        {
            const double error = std::abs((double) mixed[(size_t) i] - summed[(size_t) i]);
            if (error > worstError) { worstError = error; worstIndex = i; }
        }

        // Both paths are linear, so the only difference is float accumulation order — hence a
        // tolerance rather than a bit-exact comparison, matching the Phase 4 mixer test.
        expect(worstError < 1.0e-4,
               "A mix of Sub and Click layers does not equal the sum of its parts (worst error "
                 + juce::String(worstError) + " at sample " + juce::String(worstIndex) + ")");
    }

    // (e) A Click layer is a full participant in §3.3, not a special case. Worth asserting
    // separately because the audibility rule keys off Off alone: a Click layer that was
    // accidentally treated as Off would go silent here while still looking correct in the GUI.
    void testMixerRulesApplyToClickLayers()
    {
        beginTest("(e) Mute and solo apply to a Click layer the same as to a Sub layer");

        auto twoLayers = [](DOOFAudioProcessor& processor)
        {
            setParamValue(processor, layerId(0, "type"), (float) (int) ParamIDs::LayerType::sub);
            setParamValue(processor, layerId(1, "type"), (float) (int) ParamIDs::LayerType::click);
            setParamValue(processor, layerId(1, "click.type"), (float) (int) ParamIDs::ClickType::noise);
        };

        // Muting the Click layer must leave exactly the Sub layer.
        {
            DOOFAudioProcessor processor;
            Phase9Compat::withoutLimiter(processor);
            twoLayers(processor);
            setParamValue(processor, layerId(1, "mute"), 1.0f);
            const auto withClickMuted = render(processor);

            DOOFAudioProcessor subOnly;
            Phase9Compat::withoutLimiter(subOnly);
            const auto sub = render(subOnly);

            expect(biggestDifference(withClickMuted, sub) < 1.0e-4,
                   "Muting a Click layer did not remove it from the mix");
        }

        // Soloing the Click layer must remove the Sub layer — which only happens if the Click
        // layer counts as soloed at all.
        {
            DOOFAudioProcessor processor;
            Phase9Compat::withoutLimiter(processor);
            twoLayers(processor);
            setParamValue(processor, layerId(1, "solo"), 1.0f);
            const auto clickSoloed = render(processor);

            const auto clickAlone = renderClick((int) ParamIDs::ClickType::noise);

            expect(peakOf(clickSoloed) > 0.0f,
                   "Soloing a Click layer silenced everything, so the click is being treated as an "
                   "Off layer by the audibility rule");

            expect(biggestDifference(clickSoloed, clickAlone) < 1.0e-4,
                   "Soloing a Click layer did not leave exactly that layer - the Sub layer is "
                   "still leaking into the mix");
        }
    }
};

static Phase5ClickRoutingTest phase5ClickRoutingTest;

// Shared by the two sample tests below. resources/clicks/ is empty in this repo, so the only way to
// exercise the decoder or a loaded slot at all is to encode a WAV here and hand it to
// ClickSampleLibrary::loadSlotFromMemory — the same function the constructor feeds BinaryData
// through, not a parallel path that could drift from it.
namespace ClickSampleFixtures
{
    // Encodes audio as an in-memory WAV. 32 bits means IEEE float, so a decode can be compared for
    // exact equality; anything else is integer PCM.
    inline juce::MemoryBlock encodeWav(const juce::AudioBuffer<float>& audio, double rate, int bits)
    {
        juce::MemoryBlock block;
        std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::MemoryOutputStream>(block, false);

        const auto format = bits == 32 ? juce::AudioFormatWriterOptions::SampleFormat::floatingPoint
                                       : juce::AudioFormatWriterOptions::SampleFormat::integral;

        juce::WavAudioFormat wav;
        {
            auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}
                                                          .withSampleRate(rate)
                                                          .withNumChannels(audio.getNumChannels())
                                                          .withBitsPerSample(bits)
                                                          .withSampleFormat(format));
            jassert(writer != nullptr);
            writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples());
        } // the writer owns the stream; destroying it finalises the header into `block`

        return block;
    }

    // A mono buffer of a decaying sine — shaped like a click, and non-zero from its first sample so
    // an onset check has something to find.
    inline juce::AudioBuffer<float> decayingTone(double freqHz, double rate, int numSamples)
    {
        juce::AudioBuffer<float> audio(1, numSamples);
        for (int i = 0; i < numSamples; ++i)
            audio.setSample(0, i, (float) (std::cos(juce::MathConstants<double>::twoPi * freqHz * i / rate)
                                           * std::exp(-6.0 * i / numSamples)));
        return audio;
    }

    inline bool load(ClickSampleLibrary& library, int slot, const juce::AudioBuffer<float>& audio,
                     double rate, int bits, const juce::String& name)
    {
        const auto wav = encodeWav(audio, rate, bits);
        return library.loadSlotFromMemory(slot, wav.getData(), (int) wav.getSize(), name);
    }
}

// ClickSampleLibraryTest — the decoder behind click.type's Sample 1-4 entries.
//   (a) A fresh library holds exactly what this build embedded - nothing, in this repo.
//   (b) A float WAV decodes sample-exact, keeping its rate and name.
//   (c) 16-bit PCM decodes to within its own quantisation step.
//   (d) Stereo folds to the average of its channels, so dual-mono is not 6 dB hot.
//   (e) Unreadable input is refused and leaves the slot exactly as it was.
//   (f) An absurdly long file is capped at ten seconds.
class ClickSampleLibraryTest : public juce::UnitTest
{
public:
    ClickSampleLibraryTest() : juce::UnitTest("ClickSampleLibrary") {}

    void runTest() override
    {
        testFreshLibraryMatchesTheBuild();
        testFloatWavDecodesExactly();
        testPcmWavDecodesWithinQuantisation();
        testStereoFoldsToTheAverage();
        testBadInputLeavesTheSlotAlone();
        testLongFileIsCapped();
    }

private:
    static constexpr double kRate = 44100.0;

    // (a) Written against both build configurations, so it does not start failing the day a
    // license-clear sample is dropped into resources/clicks/.
    void testFreshLibraryMatchesTheBuild()
    {
        beginTest("(a) A fresh library holds exactly what this build embedded");

        ClickSampleLibrary library;

       #if DOOF_HAS_CLICK_SAMPLES
        expect(library.numLoaded() >= 1 && library.numLoaded() <= ClickVoice::kNumSampleSlots,
               "This build embeds click samples but the library loaded "
                   + juce::String(library.numLoaded()));

        // Loaded slots fill from the front in filename order, which is what a preset's slot means.
        for (int slot = 1; slot < library.numLoaded(); ++slot)
            expect(library.nameOf(slot - 1) < library.nameOf(slot),
                   "Slots " + juce::String(slot - 1) + " and " + juce::String(slot)
                       + " are not in filename order");
       #else
        expectEquals(library.numLoaded(), 0, "This build embeds no samples, yet a slot loaded");
       #endif

        for (int slot = 0; slot < ClickVoice::kNumSampleSlots; ++slot)
            expect(library.slots()[slot].isLoaded() == library.nameOf(slot).isNotEmpty(),
                   "Slot " + juce::String(slot) + "'s name and content disagree about whether it "
                       "is loaded");

        expect(library.nameOf(-1).isEmpty() && library.nameOf(ClickVoice::kNumSampleSlots).isEmpty(),
               "nameOf answers for a slot that does not exist");
    }

    // (b) 32-bit float survives a WAV round trip bit for bit, so anything other than an exact match
    // is the decoder's doing. Loaded into a slot other than the first, so slot addressing is
    // checked as well as decoding.
    void testFloatWavDecodesExactly()
    {
        beginTest("(b) A float WAV decodes sample-exact, keeping its rate and name");

        const double rate = 48000.0;
        const auto audio = ClickSampleFixtures::decayingTone(2000.0, rate, 500);

        ClickSampleLibrary library;
        const int before = library.numLoaded();
        const bool slotWasLoaded = library.slots()[2].isLoaded(); // only in a build that embeds samples

        expect(ClickSampleFixtures::load(library, 2, audio, rate, 32, "3-test.wav"),
               "A valid float WAV was refused");

        const auto& slot = library.slots()[2];
        expect(slot.isLoaded(), "The slot reads as empty after a successful load");
        expectEquals(slot.numSamples, audio.getNumSamples(), "Decoded length differs from the file");
        expectEquals(slot.sourceSampleRate, rate, "The file's own sample rate was not kept");
        expectEquals(library.nameOf(2), juce::String("3-test.wav"), "The slot's name was not kept");
        expectEquals(library.numLoaded(), before + (slotWasLoaded ? 0 : 1),
                     "numLoaded did not count the new slot");

        int mismatch = -1;
        for (int i = 0; i < audio.getNumSamples() && slot.isLoaded(); ++i)
            if (std::memcmp(slot.data + i, audio.getReadPointer(0) + i, sizeof(float)) != 0)
            {
                mismatch = i;
                break;
            }

        expect(mismatch < 0, "Decoded float audio differs from the file at sample "
                                 + juce::String(mismatch));
    }

    // (c) Factory clicks are far more likely to arrive as 16- or 24-bit PCM than float, so the
    // integer path gets its own check. Exactness is not possible here; one quantisation step is
    // the honest tolerance.
    void testPcmWavDecodesWithinQuantisation()
    {
        beginTest("(c) 16-bit PCM decodes to within its own quantisation step");

        const auto audio = ClickSampleFixtures::decayingTone(1500.0, kRate, 400);

        ClickSampleLibrary library;
        expect(ClickSampleFixtures::load(library, 0, audio, kRate, 16, "pcm.wav"),
               "A valid 16-bit WAV was refused");

        const auto& slot = library.slots()[0];
        expectEquals(slot.numSamples, audio.getNumSamples(), "Decoded length differs from the file");

        double worst = 0.0;
        for (int i = 0; i < audio.getNumSamples() && slot.isLoaded(); ++i)
            worst = juce::jmax(worst, std::abs((double) slot.data[i] - (double) audio.getSample(0, i)));

        expect(worst <= 1.0 / 32768.0,
               "16-bit decode is off by " + juce::String(worst, 8) + ", more than one step");
    }

    // (d) DOOF's core is mono until Phase 7, so a stereo file is folded down. Averaged, not summed:
    // a click saved as dual-mono must play at the level the same click saved as mono does.
    void testStereoFoldsToTheAverage()
    {
        beginTest("(d) Stereo folds to the average of its channels, so dual-mono is not 6 dB hot");

        const int length = 300;
        const auto mono = ClickSampleFixtures::decayingTone(1000.0, kRate, length);

        juce::AudioBuffer<float> dualMono(2, length);
        dualMono.copyFrom(0, 0, mono, 0, 0, length);
        dualMono.copyFrom(1, 0, mono, 0, 0, length);

        // Different content on each side, so the fold's weighting is visible rather than hidden by
        // identical channels.
        juce::AudioBuffer<float> wide(2, length);
        for (int i = 0; i < length; ++i)
        {
            wide.setSample(0, i, 0.8f);
            wide.setSample(1, i, -0.2f);
        }

        ClickSampleLibrary library;
        expect(ClickSampleFixtures::load(library, 0, mono,     kRate, 32, "mono.wav"), "Mono refused");
        expect(ClickSampleFixtures::load(library, 1, dualMono, kRate, 32, "dual.wav"), "Dual-mono refused");
        expect(ClickSampleFixtures::load(library, 2, wide,     kRate, 32, "wide.wav"), "Stereo refused");

        double worstDual = 0.0, worstWide = 0.0;
        for (int i = 0; i < length; ++i)
        {
            worstDual = juce::jmax(worstDual, std::abs((double) library.slots()[1].data[i]
                                                       - (double) library.slots()[0].data[i]));
            worstWide = juce::jmax(worstWide, std::abs((double) library.slots()[2].data[i] - 0.3));
        }

        expect(worstDual < 1.0e-6, "Dual-mono decodes " + juce::String(worstDual, 8)
                                       + " away from the same audio saved as mono");
        expect(worstWide < 1.0e-6, "0.8 left and -0.2 right fold to something other than 0.3 "
                                   "(off by " + juce::String(worstWide, 8) + ")");
    }

    // (e) One bad file must not take the plugin down, and must not damage what is already loaded.
    void testBadInputLeavesTheSlotAlone()
    {
        beginTest("(e) Unreadable input is refused and leaves the slot exactly as it was");

        ClickSampleLibrary library;

        const auto audio = ClickSampleFixtures::decayingTone(1000.0, kRate, 200);
        expect(ClickSampleFixtures::load(library, 0, audio, kRate, 32, "good.wav"), "Setup load refused");

        const ClickSample before = library.slots()[0];

        const char garbage[] = "this is not a wav file, not even close";
        expect(! library.loadSlotFromMemory(0, garbage, (int) sizeof(garbage), "garbage.wav"),
               "Garbage bytes were accepted as audio");

        // A file isLoaded() would reject anyway: one sample leaves nothing to interpolate toward.
        juce::AudioBuffer<float> single(1, 1);
        single.setSample(0, 0, 0.5f);
        expect(! ClickSampleFixtures::load(library, 0, single, kRate, 32, "single.wav"),
               "A one-sample file was accepted");

        const auto& after = library.slots()[0];
        expect(after.data == before.data && after.numSamples == before.numSamples
                   && juce::exactlyEqual(after.sourceSampleRate, before.sourceSampleRate),
               "A refused load changed the slot it was refused for");
        expectEquals(library.nameOf(0), juce::String("good.wav"), "A refused load renamed the slot");

        for (const int badSlot : { -1, ClickVoice::kNumSampleSlots })
            expect(! ClickSampleFixtures::load(library, badSlot, audio, kRate, 32, "nowhere.wav"),
                   "A load into slot " + juce::String(badSlot) + ", which does not exist, succeeded");
    }

    // (f) A guard against an accidentally embedded long file. 8 kHz keeps the test file small.
    void testLongFileIsCapped()
    {
        beginTest("(f) An absurdly long file is capped at ten seconds");

        const double rate = 8000.0;
        juce::AudioBuffer<float> longFile(1, (int) (rate * 11.0));
        longFile.clear();
        longFile.setSample(0, 0, 1.0f);

        ClickSampleLibrary library;
        expect(ClickSampleFixtures::load(library, 0, longFile, rate, 16, "long.wav"),
               "An 11-second file was refused rather than capped");
        expectEquals(library.slots()[0].numSamples, (int) (rate * 10.0),
                     "An 11-second file was not capped at ten seconds");
    }
};

static ClickSampleLibraryTest clickSampleLibraryTest;

// Phase5ClickSampleEngineTest — a loaded sample slot played through the real processor.
//   (a) Each Sample N choice plays slot N and only slot N.
//   (b) A sample note-on is sample-aligned, with the same two-part claim as Phase5MidiDispatchTest.
//
// Phase5ClickRoutingTest (c) proves an empty slot is silent; this is the other half, that a loaded
// one is actually reached. Both are needed: hasContentFor answering false for everything would
// pass (c) on its own.
class Phase5ClickSampleEngineTest : public juce::UnitTest
{
public:
    Phase5ClickSampleEngineTest() : juce::UnitTest("Phase5ClickSampleEngine") {}

    void runTest() override
    {
        testEachChoiceReachesItsOwnSlot();
        testSampleOnsetIsSampleAligned();
    }

private:
    static constexpr double kSampleRate = 44100.0;
    static constexpr int kBlockSize = 512;

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    // Layer 1 to Click on the given choice, everything else at its default (layers 2-5 Off).
    static void selectClick(DOOFAudioProcessor& processor, int choice)
    {
        setParamValue(processor, ParamIDs::layerType(0), (float) (int) ParamIDs::LayerType::click);
        setParamValue(processor, ParamIDs::layerClickType(0), (float) choice);
    }

    // Renders `totalSamples` in kBlockSize blocks with one note-on at `offset`. prepareToPlay per
    // render, so every voice starts idle and the smoothers sit on their targets.
    static std::vector<float> render(DOOFAudioProcessor& processor, int offset, int totalSamples)
    {
        processor.prepareToPlay(kSampleRate, kBlockSize);

        std::vector<float> out;
        juce::AudioBuffer<float> buffer(2, kBlockSize);
        for (int blockStart = 0; blockStart < totalSamples; blockStart += kBlockSize)
        {
            juce::MidiBuffer midi;
            if (offset >= blockStart && offset < blockStart + kBlockSize)
                midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), offset - blockStart);

            processor.processBlock(buffer, midi);
            out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + kBlockSize);
        }

        return out;
    }

    static bool anySound(const std::vector<float>& samples)
    {
        for (const auto s : samples)
            if (s != 0.0f)
                return true;
        return false;
    }

    // (a) Slot k loaded and the other three left empty, for each k in turn. A choice-to-slot
    // off-by-one, or every choice reading slot 0, shows up as the wrong choice sounding.
    void testEachChoiceReachesItsOwnSlot()
    {
        beginTest("(a) Each Sample N choice plays slot N and only slot N");

        const auto audio = ClickSampleFixtures::decayingTone(3000.0, kSampleRate, 600);

        for (int loaded = 0; loaded < ParamIDs::numClickSampleSlots; ++loaded)
        {
            for (int slot = 0; slot < ParamIDs::numClickSampleSlots; ++slot)
            {
                DOOFAudioProcessor processor;
                Phase9Compat::withoutLimiter(processor);

                // A build that embeds samples would have this slot filled already, and nothing
                // here can empty it again; the claim is only checkable against an empty one.
                if (slot != loaded && processor.getClickSamples().slots()[slot].isLoaded())
                    continue;

                if (slot == loaded)
                    expect(ClickSampleFixtures::load(processor.getClickSamples(), loaded, audio,
                                                     kSampleRate, 32, "slot.wav"),
                           "Setup load refused");

                selectClick(processor, ParamIDs::firstClickSampleSlot + slot);
                const bool sounded = anySound(render(processor, 0, 2048));

                expect(sounded == (slot == loaded),
                       "With only slot " + juce::String(loaded + 1) + " loaded, Sample "
                           + juce::String(slot + 1) + (sounded ? " sounded" : " was silent"));
            }
        }
    }

    // (b) A sample is the click most likely to start on a non-zero value, so it is the strictest
    // test of Step 1's sample-accurate dispatch reaching through to a click layer.
    void testSampleOnsetIsSampleAligned()
    {
        beginTest("(b) A sample note-on is silent before its position and identical from it");

        const auto audio = ClickSampleFixtures::decayingTone(3000.0, kSampleRate, 600);
        const int tail = 2048;

        auto renderAt = [&](int offset)
        {
            DOOFAudioProcessor processor;
            Phase9Compat::withoutLimiter(processor);
            ClickSampleFixtures::load(processor.getClickSamples(), 0, audio, kSampleRate, 32, "s.wav");
            selectClick(processor, (int) ParamIDs::ClickType::sample1);
            return render(processor, offset, tail + kBlockSize);
        };

        const auto reference = renderAt(0);
        expect(reference[0] != 0.0f, "A loaded sample is silent on its own note-on sample");

        for (const int offset : { 1, 37, 511 })
        {
            const auto shifted = renderAt(offset);

            int early = -1;
            for (int i = 0; i < offset; ++i)
                if (shifted[(size_t) i] != 0.0f) { early = i; break; }

            expect(early < 0, "Sample note-on at " + juce::String(offset)
                                  + " sounded early, at sample " + juce::String(early));

            int diverged = -1;
            for (int i = 0; i < tail; ++i)
                if (std::memcmp(&shifted[(size_t) (offset + i)], &reference[(size_t) i], sizeof(float)) != 0)
                {
                    diverged = i;
                    break;
                }

            expect(diverged < 0, "Sample note-on at " + juce::String(offset) + " differs from the "
                                     "same note at sample 0, " + juce::String(diverged)
                                     + " samples in");
        }
    }
};

static Phase5ClickSampleEngineTest phase5ClickSampleEngineTest;

// Phase5ClickPanelTest — the Click layer's contextual panel.
//   (a) Its controls drive the selected layer's parameters and no other layer's.
//   (b) Selecting another Click layer re-points every control at that layer.
//   (c) Automation moves the controls with no gesture in the panel.
//   (d) The type list names each sample slot's file, or says it is empty.
//   (e) The status line and Decay's enabled state follow the type, including under automation.
//   (f) Decay is shown and typed in milliseconds, Tone and Level in percent; storage is unchanged.
class Phase5ClickPanelTest : public juce::UnitTest
{
public:
    Phase5ClickPanelTest() : juce::UnitTest("Phase5ClickPanel") {}

    void runTest() override
    {
        testControlsDriveOnlyTheSelectedLayer();
        testSelectingAnotherLayerRepointsTheControls();
        testAutomationMovesTheControls();
        testTypeListNamesTheSampleSlots();
        testStatusFollowsTheType();
        testDecayIsShownInMilliseconds();
    }

private:
    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    static float paramValue(DOOFAudioProcessor& processor, const juce::String& id)
    {
        return processor.apvts.getRawParameterValue(id)->load();
    }

    struct Editor
    {
        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> editor;
        juce::Component* panel = nullptr;
        juce::ComboBox* type = nullptr;
        juce::Slider* tone = nullptr;
        juce::Slider* decay = nullptr;
        juce::Slider* level = nullptr;
        juce::Label* status = nullptr;
        juce::Array<LayerStrip*> strips;

        bool complete() const
        {
            return panel != nullptr && type != nullptr && tone != nullptr && decay != nullptr
                && level != nullptr && status != nullptr && strips.size() == 5;
        }
    };

    // Layers 2 and 4 are made Click before the editor opens, since it reads the state it is built
    // against. Callers set anything else they need first.
    static void open(Editor& e)
    {
        for (const int i : { 1, 3 })
            setParamValue(e.processor, ParamIDs::layerType(i), (float) (int) ParamIDs::LayerType::click);

        e.editor.reset(e.processor.createEditor());
        e.editor->setBounds(0, 0, 800, 600);

        for (auto* child : e.editor->getChildren())
            if (auto* strip = dynamic_cast<LayerStrip*>(child))
                e.strips.add(strip);

        e.panel = e.editor->findChildWithID(ClickPanel::panelID);
        if (e.panel == nullptr)
            return;

        e.type   = dynamic_cast<juce::ComboBox*>(e.panel->findChildWithID(ClickPanel::typeBoxID));
        e.tone   = dynamic_cast<juce::Slider*>  (e.panel->findChildWithID(ClickPanel::toneSliderID));
        e.decay  = dynamic_cast<juce::Slider*>  (e.panel->findChildWithID(ClickPanel::decaySliderID));
        e.level  = dynamic_cast<juce::Slider*>  (e.panel->findChildWithID(ClickPanel::levelSliderID));
        e.status = dynamic_cast<juce::Label*>   (e.panel->findChildWithID(ClickPanel::statusLabelID));
    }

    static void clickStrip(Editor& e, int index)
    {
        auto* strip = e.strips[index];
        strip->mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {},
                                           juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                           strip, strip, juce::Time::getCurrentTime(), {},
                                           juce::Time::getCurrentTime(), 1, false));
    }

    // (a) The hazard is the attachment being bound to the wrong layer's ID - most likely layer 1,
    // where the panel's attachments would land if setLayer were never called.
    void testControlsDriveOnlyTheSelectedLayer()
    {
        beginTest("(a) The panel's controls drive the selected layer and no other");

        Editor e;
        open(e);
        expect(e.complete(), "Editor is missing the click panel, one of its controls, or the strips");
        if (! e.complete())
            return;

        clickStrip(e, 1);
        expect(e.panel->isVisible(), "The click panel is not showing for Click layer 2");

        const auto toneBefore4 = paramValue(e.processor, ParamIDs::layerClickTone(3));
        const auto typeBefore4 = paramValue(e.processor, ParamIDs::layerClickType(3));

        e.tone->setValue(0.9, juce::sendNotificationSync);
        e.type->setSelectedItemIndex((int) ParamIDs::ClickType::snap, juce::sendNotificationSync);
        e.level->setValue(0.25, juce::sendNotificationSync);

        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerClickTone(1)), 0.9f, 1.0e-4f,
                                  "The Tone knob did not reach layer 2");
        expectEquals((int) paramValue(e.processor, ParamIDs::layerClickType(1)),
                     (int) ParamIDs::ClickType::snap, "The type list did not reach layer 2");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerLevel(1)), 0.25f, 1.0e-4f,
                                  "The Level knob did not reach layer 2");

        expectEquals(paramValue(e.processor, ParamIDs::layerClickTone(3)), toneBefore4,
                     "Layer 2's Tone knob also moved layer 4");
        expectEquals(paramValue(e.processor, ParamIDs::layerClickType(3)), typeBefore4,
                     "Layer 2's type list also moved layer 4");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerClickTone(0)), 0.5f, 1.0e-4f,
                                  "Layer 2's Tone knob also moved layer 1");
    }

    // (b) Both directions: the controls must show the incoming layer's values, and the outgoing
    // attachments must be gone, so the next edit cannot reach back into the previous layer.
    void testSelectingAnotherLayerRepointsTheControls()
    {
        beginTest("(b) Selecting another Click layer re-points every control at it");

        Editor e;
        setParamValue(e.processor, ParamIDs::layerClickTone(3),  0.2f);
        setParamValue(e.processor, ParamIDs::layerClickDecay(3), 0.03f);
        setParamValue(e.processor, ParamIDs::layerClickType(3),  (float) (int) ParamIDs::ClickType::thump);
        setParamValue(e.processor, ParamIDs::layerLevel(3),      0.6f);
        open(e);
        if (! e.complete())
            return;

        clickStrip(e, 1);
        e.tone->setValue(0.8, juce::sendNotificationSync);

        clickStrip(e, 3);
        expectWithinAbsoluteError((float) e.tone->getValue(), 0.2f, 1.0e-4f,
                                  "The Tone knob still shows layer 2 after selecting layer 4");
        expectWithinAbsoluteError((float) e.decay->getValue(), 0.03f, 1.0e-4f,
                                  "The Decay knob does not show layer 4's decay");
        expectEquals(e.type->getSelectedItemIndex(), (int) ParamIDs::ClickType::thump,
                     "The type list does not show layer 4's type");
        expectWithinAbsoluteError((float) e.level->getValue(), 0.6f, 1.0e-4f,
                                  "The Level knob does not show layer 4's level");

        e.tone->setValue(0.4, juce::sendNotificationSync);
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerClickTone(3)), 0.4f, 1.0e-4f,
                                  "After switching, the Tone knob does not drive layer 4");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerClickTone(1)), 0.8f, 1.0e-4f,
                                  "Editing layer 4 reached back into layer 2");
    }

    // (c) Attachments do this, but only if they are bound to the right parameter - a panel showing
    // a stale value under automation would read as the automation not working.
    void testAutomationMovesTheControls()
    {
        beginTest("(c) Automation moves the panel's controls");

        Editor e;
        open(e);
        if (! e.complete())
            return;

        clickStrip(e, 1);
        setParamValue(e.processor, ParamIDs::layerClickTone(1), 0.33f);
        setParamValue(e.processor, ParamIDs::layerClickType(1), (float) (int) ParamIDs::ClickType::noise);

        expectWithinAbsoluteError((float) e.tone->getValue(), 0.33f, 1.0e-4f,
                                  "The Tone knob did not follow automation");
        expectEquals(e.type->getSelectedItemIndex(), (int) ParamIDs::ClickType::noise,
                     "The type list did not follow automation");
    }

    // (d) The choice's own "Sample N" is kept in front because that is what a preset stores; the
    // file name is extra information, and "(empty)" explains a silent layer before it is played.
    void testTypeListNamesTheSampleSlots()
    {
        beginTest("(d) The type list names each sample slot's file, or says it is empty");

        Editor e;
        const auto audio = ClickSampleFixtures::decayingTone(3000.0, 44100.0, 300);
        expect(ClickSampleFixtures::load(e.processor.getClickSamples(), 1, audio, 44100.0, 32,
                                         "2-rim.wav"),
               "Setup load refused");
        open(e);
        if (! e.complete())
            return;

        const auto choices = ParamIDs::clickTypeChoices();
        expectEquals(e.type->getNumItems(), choices.size(),
                     "The type list does not have one entry per click.type choice");

        for (int i = 0; i < e.type->getNumItems(); ++i)
        {
            const auto text = e.type->getItemText(i);
            expect(text.startsWith(choices[i]),
                   "Entry " + juce::String(i) + " reads \"" + text + "\", not the choice it stands for");

            const int slot = i - ParamIDs::firstClickSampleSlot;
            if (slot < 0)
                continue;

            if (e.processor.getClickSamples().slots()[slot].isLoaded())
                expect(text.contains(e.processor.getClickSamples().nameOf(slot)),
                       "Loaded slot " + juce::String(slot + 1) + " does not name its file: " + text);
            else
                expect(text.contains("empty"),
                       "Empty slot " + juce::String(slot + 1) + " does not say so: " + text);
        }

        expect(e.type->getItemText(ParamIDs::firstClickSampleSlot + 1).contains("2-rim.wav"),
               "The slot loaded for this test is not named in the list");
    }

    // (e) A user gesture updates the status at once; automation only through the editor's poll,
    // which is what the dispatch loop is pumped for at the end.
    void testStatusFollowsTheType()
    {
        beginTest("(e) The status line and Decay's enabled state follow the type");

        Editor e;
        const auto audio = ClickSampleFixtures::decayingTone(3000.0, 44100.0, 300);
        ClickSampleFixtures::load(e.processor.getClickSamples(), 0, audio, 44100.0, 32, "1-kick.wav");
        open(e);
        if (! e.complete())
            return;

        clickStrip(e, 1);

        e.type->setSelectedItemIndex((int) ParamIDs::ClickType::tick, juce::sendNotificationSync);
        expect(e.status->getText().isEmpty(), "A synthesised type shows a status: " + e.status->getText());
        expect(e.decay->isEnabled(), "Decay is disabled for a synthesised type, which it shapes");

        e.type->setSelectedItemIndex((int) ParamIDs::ClickType::sample1, juce::sendNotificationSync);
        expect(e.status->getText().contains("1-kick.wav"),
               "A loaded slot's status does not name its file: " + e.status->getText());
        expect(! e.decay->isEnabled(), "Decay is enabled for a sample, which it does not affect");

        // Slot 4 is empty unless this build embeds four samples, in which case there is no empty
        // slot to show and the remaining checks have nothing to measure.
        if (e.processor.getClickSamples().slots()[3].isLoaded())
            return;

        e.type->setSelectedItemIndex((int) ParamIDs::ClickType::sample4, juce::sendNotificationSync);
        expect(e.status->getText().containsIgnoreCase("empty")
                   && e.status->getText().containsIgnoreCase("silent"),
               "An empty slot does not say the layer is silent: " + e.status->getText());

        // Automation back to a synthesised type. Nothing in the panel sees this directly.
        setParamValue(e.processor, ParamIDs::layerClickType(1), (float) (int) ParamIDs::ClickType::snap);
        juce::MessageManager::getInstance()->runDispatchLoopUntil(200);

        expect(e.status->getText().isEmpty(),
               "The status still reads \"" + e.status->getText() + "\" after automation moved the "
               "type to Snap, so the poll never reached the panel");
        expect(e.decay->isEnabled(), "Decay stayed disabled after automation moved off a sample slot");
    }

    // (f) The text conversion is installed after the attachment, which would otherwise overwrite it
    // with the parameter's own seconds formatting - so it is checked through the live slider.
    void testDecayIsShownInMilliseconds()
    {
        beginTest("(f) Decay is shown in milliseconds and Tone/Level in percent, stored unchanged");

        Editor e;
        open(e);
        if (! e.complete())
            return;

        clickStrip(e, 1);

        expectEquals(e.decay->getTextFromValue(0.008), juce::String("8.0 ms"),
                     "Decay does not display in milliseconds");

        for (const auto& typed : { juce::String("20"), juce::String("20 ms"), juce::String("20ms") })
        {
            e.decay->setValue(e.decay->getValueFromText(typed), juce::sendNotificationSync);
            expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerClickDecay(1)), 0.020f,
                                      1.0e-5f, "Typing \"" + typed + "\" did not store 20 ms");
        }

        // Tone and Level get the same treatment as a percentage, for the same reason.
        expectEquals(e.tone->getTextFromValue(0.5), juce::String("50%"), "Tone does not display as a percentage");
        e.level->setValue(e.level->getValueFromText("40%"), juce::sendNotificationSync);
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerLevel(1)), 0.4f, 1.0e-5f,
                                  "Typing 40% into Level did not store 0.4");

        // Past the 50 ms ceiling: the slider clamps rather than storing an out-of-range value.
        e.decay->setValue(e.decay->getValueFromText("500"), juce::sendNotificationSync);
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerClickDecay(1)),
                                  ParamIDs::clickDecayMaxSeconds, 1.0e-5f,
                                  "Typing 500 ms was not clamped to the decay ceiling");
    }
};

static Phase5ClickPanelTest phase5ClickPanelTest;

// Phase5VerifyTest — §6 Phase 5's verify list, as far as it can be measured:
//   (a) "Render and assert the click onset is sample-aligned to note-on" - for every synthesised
//       type, stacked on a sub, including note-ons that land on a block boundary.
//   (b) "Fast-trigger repeatedly - no clicks at sample boundaries" - a dense retrigger pattern
//       renders bit-identically at any block size, so where the host cuts its buffers is inaudible.
//       That the outgoing hit ramps rather than cuts is the voice-level half, pinned by
//       Phase5ClickVoiceTest (d) and Phase5ClickSamplePlaybackTest (g).
//   (c) "FFT the render and assert transient energy is in the high band, sub energy in the low
//       band" - with a real FFT, for every synthesised type at its default settings.
//
// "Stack a click on a sub - it sounds like one cohesive kick" is a listening judgement and stays
// manual; see the dev log's Phase 5 verify entry.
class Phase5VerifyTest : public juce::UnitTest
{
public:
    Phase5VerifyTest() : juce::UnitTest("Phase5Verify") {}

    void runTest() override
    {
        testStackedOnsetIsSampleAligned();
        testFastRetriggerIsBlockSizeInvariant();
        testSpectralSplit();
    }

private:
    static constexpr double kSampleRate = 44100.0;

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    // The kick §6 asks about: layer 1 the factory Sub, layer 2 a Click of the given type on top.
    // Everything else at its default.
    static void stack(DOOFAudioProcessor& processor, int clickType)
    {
        setParamValue(processor, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
        setParamValue(processor, ParamIDs::layerClickType(1), (float) clickType);
    }

    // Renders `totalSamples` in blocks of `blockSize`, with a note-on at every position in `hits`.
    // prepareToPlay per render, so every voice starts idle and the smoothers sit on their targets.
    static std::vector<float> render(DOOFAudioProcessor& processor, const std::vector<int>& hits,
                                     int totalSamples, int blockSize)
    {
        processor.prepareToPlay(kSampleRate, blockSize);

        std::vector<float> out;
        out.reserve((size_t) totalSamples);

        juce::AudioBuffer<float> buffer(2, blockSize);
        for (int blockStart = 0; blockStart < totalSamples; blockStart += blockSize)
        {
            const int length = juce::jmin(blockSize, totalSamples - blockStart);
            buffer.setSize(2, length, false, false, true);

            juce::MidiBuffer midi;
            for (const int hit : hits)
                if (hit >= blockStart && hit < blockStart + length)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), hit - blockStart);

            processor.processBlock(buffer, midi);
            out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + length);
        }

        return out;
    }

    static int firstDifference(const float* a, const float* b, int count)
    {
        for (int i = 0; i < count; ++i)
            if (std::memcmp(a + i, b + i, sizeof(float)) != 0)
                return i;
        return -1;
    }

    static juce::String typeName(int type) { return ParamIDs::clickTypeChoices()[type]; }

    // (a) Stricter than Phase5MidiDispatchTest, which used the Sub alone: the sub's first sample is
    // sin(0) = 0, so a dispatch that landed one sample late could still pass there. Every click type
    // is non-zero on its very first sample (Phase5ClickVoiceTest (a)), so here the note-on sample
    // itself must sound - one sample late is a failure.
    void testStackedOnsetIsSampleAligned()
    {
        beginTest("(a) A stacked kick's click lands exactly on its note-on sample, for every type");

        const int blockSize = 512;
        const int tail = 4096;

        for (int type = 0; type < ClickVoice::kNumTypes; ++type)
        {
            DOOFAudioProcessor referenceProcessor;
            Phase9Compat::withoutLimiter(referenceProcessor);
            stack(referenceProcessor, type);
            const auto reference = render(referenceProcessor, { 0 }, tail, blockSize);

            // 512 is the first sample of the second block - the boundary case a per-block
            // dispatch would get right by accident and a cursor off-by-one would get wrong.
            for (const int offset : { 1, 37, 511, 512, 700 })
            {
                DOOFAudioProcessor processor;
                Phase9Compat::withoutLimiter(processor);
                stack(processor, type);
                const auto shifted = render(processor, { offset }, tail + offset, blockSize);

                int early = -1;
                for (int i = 0; i < offset; ++i)
                    if (shifted[(size_t) i] != 0.0f) { early = i; break; }

                expect(early < 0, typeName(type) + ": note-on at " + juce::String(offset)
                                      + " sounded early, at sample " + juce::String(early));

                expect(shifted[(size_t) offset] != 0.0f,
                       typeName(type) + ": note-on at " + juce::String(offset)
                           + " is silent on its own sample, so the click arrives late");

                const int diverged = firstDifference(shifted.data() + offset, reference.data(), tail);
                expect(diverged < 0, typeName(type) + ": note-on at " + juce::String(offset)
                                         + " differs from the same note at sample 0, "
                                         + juce::String(diverged) + " samples in");
            }
        }
    }

    // (b) Any audible artefact at a buffer boundary - a voice skipping or repeating a sample, a
    // smoother stepping, the DC blocker losing state, an event being dropped or moved - would make
    // the render depend on where the boundaries fall. So the same performance is rendered at a
    // spread of block sizes, including one sample and one odd size, and must be bit-identical.
    //
    // The pattern is deliberately hostile: a burst of retriggers 37 samples apart (faster than any
    // click's own decay, and than the 5 ms retrigger ramp), hits placed exactly on multiples of 64
    // and 512, two hits on the same sample, then a slower run that lets each tail overlap the next.
    void testFastRetriggerIsBlockSizeInvariant()
    {
        beginTest("(b) Fast retriggering renders bit-identically at every block size");

        std::vector<int> hits;
        for (int i = 0; i < 40; ++i)
            hits.push_back(100 + 37 * i);
        for (const int boundary : { 2048, 2560, 3072, 3072, 4096 })
            hits.push_back(boundary);
        for (int i = 0; i < 20; ++i)
            hits.push_back(4200 + 211 * i);
        std::sort(hits.begin(), hits.end());

        const int totalSamples = 16384;

        for (const int type : { (int) ParamIDs::ClickType::tick, (int) ParamIDs::ClickType::noise })
        {
            DOOFAudioProcessor referenceProcessor;
            Phase9Compat::withoutLimiter(referenceProcessor);
            stack(referenceProcessor, type);
            const auto reference = render(referenceProcessor, hits, totalSamples, totalSamples);

            bool finite = true;
            for (const auto s : reference)
                finite = finite && std::isfinite(s);
            expect(finite, typeName(type) + ": the retrigger burst produced a non-finite sample");

            for (const int blockSize : { 1, 64, 333, 512, 1024 })
            {
                DOOFAudioProcessor processor;
                Phase9Compat::withoutLimiter(processor);
                stack(processor, type);
                const auto rendered = render(processor, hits, totalSamples, blockSize);

                const int diverged = firstDifference(rendered.data(), reference.data(), totalSamples);
                expect(diverged < 0, typeName(type) + ": at " + juce::String(blockSize)
                                         + "-sample blocks the render departs from a single block at "
                                           "sample " + juce::String(diverged));
            }
        }
    }

    // Energy below and above a split frequency, from a zero-padded FFT of the whole render.
    struct BandEnergy { double low = 0.0, high = 0.0; double total() const { return low + high; } };

    static BandEnergy bandEnergy(const std::vector<float>& signal, double splitHz)
    {
        constexpr int order = 16; // 65536 points, 1.5 s at 44.1 kHz - longer than the sub's tail
        juce::dsp::FFT fft(order);

        std::vector<float> data((size_t) fft.getSize() * 2, 0.0f);
        std::copy_n(signal.begin(), juce::jmin((int) signal.size(), fft.getSize()), data.begin());
        fft.performFrequencyOnlyForwardTransform(data.data(), true);

        BandEnergy energy;
        for (int bin = 1; bin <= fft.getSize() / 2; ++bin)
        {
            const double freq = bin * kSampleRate / fft.getSize();
            const double power = (double) data[(size_t) bin] * (double) data[(size_t) bin];
            (freq < splitHz ? energy.low : energy.high) += power;
        }
        return energy;
    }

    static double dB(double ratio) { return 10.0 * std::log10(ratio); }

    // (c) Each layer of the stack is rendered alone, via solo so the real mixer path is used, and
    // split at 300 Hz: above the sub's 150 Hz start pitch with room for its falling sweep's
    // sidebands, and well below where any click type's energy is centred at its default tone.
    //
    // Two claims per type, matching the two halves of §6's sentence. Each layer's own energy sits
    // in its own band; and in the stack, each band is owned by the layer meant to fill it - the
    // click is not muddying the low end, nor the sub leaking into the top.
    void testSpectralSplit()
    {
        beginTest("(c) FFT: transient energy in the high band, sub energy in the low band");

        const double splitHz = 300.0;
        const int totalSamples = 65536;

        auto renderLayer = [&](int type, int soloLayer)
        {
            DOOFAudioProcessor processor;
            Phase9Compat::withoutLimiter(processor);
            stack(processor, type);
            setParamValue(processor, ParamIDs::layerSolo(soloLayer), 1.0f);
            return render(processor, { 0 }, totalSamples, 512);
        };

        const auto sub = bandEnergy(renderLayer(0, 0), splitHz);
        const double subLowShare = sub.low / sub.total();

        logMessage("Sub: " + juce::String(subLowShare * 100.0, 2) + "% of energy below "
                   + juce::String(splitHz, 0) + " Hz");

        for (int type = 0; type < ClickVoice::kNumTypes; ++type)
        {
            const auto click = bandEnergy(renderLayer(type, 1), splitHz);
            const double clickHighShare = click.high / click.total();
            const double highOwnership = dB(click.high / sub.high);
            const double lowOwnership  = dB(sub.low / click.low);

            logMessage(typeName(type) + ": " + juce::String(clickHighShare * 100.0, 2)
                       + "% above split; high band click/sub " + juce::String(highOwnership, 1)
                       + " dB; low band sub/click " + juce::String(lowOwnership, 1) + " dB");

            expect(clickHighShare > kClickHighShare,
                   typeName(type) + " has only " + juce::String(clickHighShare * 100.0, 1)
                       + "% of its energy above " + juce::String(splitHz, 0) + " Hz");
            expect(highOwnership > kHighOwnershipDb,
                   typeName(type) + " is only " + juce::String(highOwnership, 1)
                       + " dB above the sub in the high band");
            expect(lowOwnership > kLowOwnershipDb,
                   "The sub is only " + juce::String(lowOwnership, 1) + " dB above "
                       + typeName(type) + " in the low band");
        }

        expect(subLowShare > kSubLowShare,
               "The sub has only " + juce::String(subLowShare * 100.0, 1) + "% of its energy below "
                   + juce::String(splitHz, 0) + " Hz");
    }

    // Thresholds set from measurement with margin, not guessed. Measured at 44.1 kHz on the factory
    // patch: the sub keeps 99.96% of its energy below 300 Hz; the clicks keep 97.6% (tick) to 99.8%
    // (snap) above it; in the low band the sub leads every click by 45-53 dB.
    static constexpr double kSubLowShare     = 0.995;
    static constexpr double kClickHighShare  = 0.95;
    static constexpr double kLowOwnershipDb  = 30.0;

    // The weakest margin, and deliberately only "the click leads". Above 300 Hz the click leads the
    // sub by just 2.4 dB (tick) to 9.8 dB (thump), because the sub has a transient of its own: its
    // factory amp envelope rises 0 to 1 in 2 ms, and 98% of the sub's energy above 300 Hz lands in
    // its first 10 ms. Nothing leaks at the tail - the envelope's end contributes none. The sub is
    // 32 dB louder overall than a tick, so even 0.04% of it is comparable. That is a property of
    // the default patch, not a defect; this asserts the click still owns the top end in spite of it.
    static constexpr double kHighOwnershipDb = 0.0;
};

static Phase5VerifyTest phase5VerifyTest;

// Phase6SustainEngineTest — sustain mode through the real processor: the parameter reaches the
// voice, and note-offs - ignored by the engine until Phase 6 - are dispatched at their sample.
//   (a) With sustain off, a note-off leaves the render bit-identical to one without it.
//   (b) With sustain on, a held note outlives its envelope, and a release lands on its sample at
//       any block size.
class Phase6SustainEngineTest : public juce::UnitTest
{
public:
    Phase6SustainEngineTest() : juce::UnitTest("Phase6SustainEngine") {}

    void runTest() override
    {
        testNoteOffIsInertWithoutSustain();
        testSustainedReleaseIsSampleAccurate();
    }

private:
    static constexpr double kSampleRate = 44100.0;

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    // Layer 1's factory sweep with its two nodes flagged, so the loop runs over the whole
    // 150 -> 50 Hz sweep, 0 -> 0.3 s.
    static void flagFactoryNodes(DOOFAudioProcessor& processor)
    {
        auto& pitch = processor.getLayer(0).pitchModel;
        pitch.setKeytrack(0, true);
        pitch.setKeytrack(1, true);
    }

    struct Event { int sample; bool on; };

    static std::vector<float> render(DOOFAudioProcessor& processor, const std::vector<Event>& events,
                                     int totalSamples, int blockSize)
    {
        processor.prepareToPlay(kSampleRate, blockSize);

        std::vector<float> out;
        juce::AudioBuffer<float> buffer(2, blockSize);
        for (int start = 0; start < totalSamples; start += blockSize)
        {
            const int length = juce::jmin(blockSize, totalSamples - start);
            buffer.setSize(2, length, false, false, true);

            juce::MidiBuffer midi;
            for (const auto& e : events)
                if (e.sample >= start && e.sample < start + length)
                    midi.addEvent(e.on ? juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100)
                                       : juce::MidiMessage::noteOff(1, 60),
                                  e.sample - start);

            processor.processBlock(buffer, midi);
            out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + length);
        }
        return out;
    }

    static int firstDifference(const std::vector<float>& a, const std::vector<float>& b)
    {
        for (size_t i = 0; i < juce::jmin(a.size(), b.size()); ++i)
            if (std::memcmp(&a[i], &b[i], sizeof(float)) != 0)
                return (int) i;
        return -1;
    }

    static double rms(const std::vector<float>& buf, int from, int to)
    {
        double sum = 0.0;
        for (int i = from; i < to; ++i)
            sum += (double) buf[(size_t) i] * buf[(size_t) i];
        return std::sqrt(sum / (to - from));
    }

    // (a) Even with flagged nodes - so the loop exists and only the parameter keeps it shut.
    void testNoteOffIsInertWithoutSustain()
    {
        beginTest("(a) With sustain off, a note-off changes nothing");

        const int total = (int) (kSampleRate * 1.0);

        DOOFAudioProcessor plain;
        flagFactoryNodes(plain);
        const auto withoutOff = render(plain, { { 0, true } }, total, 512);

        DOOFAudioProcessor released;
        flagFactoryNodes(released);
        const auto withOff = render(released, { { 0, true }, { 2000, false } }, total, 512);

        expectEquals(firstDifference(withoutOff, withOff), -1,
                     "A note-off changed the render with sustain off");
    }

    // (b) The release is placed mid-block at 0.9 s, deep in the third or fourth pass.
    void testSustainedReleaseIsSampleAccurate()
    {
        beginTest("(b) Sustained, a held note outlives its envelope and releases on its exact sample");

        const int total = (int) (kSampleRate * 2.5);
        const int release = (int) (kSampleRate * 0.9) + 37;

        auto renderAt = [&](int blockSize)
        {
            DOOFAudioProcessor processor;
            flagFactoryNodes(processor);
            setParamValue(processor, ParamIDs::layerSubSustain(0), 1.0f);
            return render(processor, { { 0, true }, { release, false } }, total, blockSize);
        };

        DOOFAudioProcessor unsustained;
        flagFactoryNodes(unsustained);
        const auto plain = render(unsustained, { { 0, true } }, total, 512);

        const auto reference = renderAt(512);

        // The factory amp envelope is all but gone by 0.6 s; looped, it is still sounding at 0.85.
        expect(rms(plain, (int) (kSampleRate * 0.80), (int) (kSampleRate * 0.88)) < 0.01,
               "The unsustained note is still loud at 0.8 s, so this check proves nothing");
        expect(rms(reference, (int) (kSampleRate * 0.80), (int) (kSampleRate * 0.88)) > 0.05,
               "The sustained note is not still sounding at 0.8 s - the parameter is not reaching the voice");

        // Without this, a note-off that never reached the voice would still be block-size
        // invariant. Released, the note dies away within its 0.4 s envelope; never released, it is
        // still looping at the end.
        DOOFAudioProcessor neverReleased;
        flagFactoryNodes(neverReleased);
        setParamValue(neverReleased, ParamIDs::layerSubSustain(0), 1.0f);
        const auto held = render(neverReleased, { { 0, true } }, total, 512);

        expect(rms(held, (int) (kSampleRate * 2.2), (int) (kSampleRate * 2.4)) > 0.05,
               "A note that was never released has stopped looping");
        expect(rms(reference, release + (int) (kSampleRate * 0.5), release + (int) (kSampleRate * 0.7)) < 1.0e-3,
               "The released note is still sounding 0.5 s after its note-off - the release never arrived");

        for (const int blockSize : { 64, 333, 1024 })
            expectEquals(firstDifference(renderAt(blockSize), reference), -1,
                         "At " + juce::String(blockSize) + "-sample blocks the release lands differently");
    }
};

static Phase6SustainEngineTest phase6SustainEngineTest;

// Phase6HarmonicsEngineTest — the harmonics parameters reach the voice through the processor. The
// series itself is pinned in the lean target (Phase6HarmonicsTest); this proves the wiring, which a
// voice-level test cannot.
class Phase6HarmonicsEngineTest : public juce::UnitTest
{
public:
    Phase6HarmonicsEngineTest() : juce::UnitTest("Phase6HarmonicsEngine") {}

    void runTest() override
    {
        beginTest("Each harmonics parameter, and phase rotation, changes the render of the layer it belongs to");

        auto render = [](std::function<void(DOOFAudioProcessor&)> configure)
        {
            DOOFAudioProcessor processor;
            configure(processor);
            processor.prepareToPlay(44100.0, 4096);

            juce::AudioBuffer<float> buffer(2, 4096);
            juce::MidiBuffer midi;
            midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
            processor.processBlock(buffer, midi);
            return std::vector<float>(buffer.getReadPointer(0), buffer.getReadPointer(0) + 4096);
        };

        auto set = [](DOOFAudioProcessor& p, const juce::String& id, float value)
        {
            auto* param = p.apvts.getParameter(id);
            param->setValueNotifyingHost(param->convertTo0to1(value));
        };

        auto differs = [](const std::vector<float>& a, const std::vector<float>& b)
        {
            for (size_t i = 0; i < a.size(); ++i)
                if (std::abs(a[i] - b[i]) > 1.0e-4f)
                    return true;
            return false;
        };

        const auto factory = render([](DOOFAudioProcessor&) {});
        const auto withGain = render([&](DOOFAudioProcessor& p) { set(p, ParamIDs::layerSubHarmGain(0), 0.5f); });

        expect(differs(factory, withGain), "Raising layer 1's harmonics gain did not change its sound");

        // The other three only act through gain, so each is compared against gain alone.
        expect(differs(withGain, render([&](DOOFAudioProcessor& p) {
                   set(p, ParamIDs::layerSubHarmGain(0), 0.5f); set(p, ParamIDs::layerSubHarmRatio(0), 0.1f); })),
               "Ratio did not reach the voice");
        expect(differs(withGain, render([&](DOOFAudioProcessor& p) {
                   set(p, ParamIDs::layerSubHarmGain(0), 0.5f); set(p, ParamIDs::layerSubHarmDecay(0), 0.01f); })),
               "Decay did not reach the voice");
        expect(differs(withGain, render([&](DOOFAudioProcessor& p) {
                   set(p, ParamIDs::layerSubHarmGain(0), 0.5f); set(p, ParamIDs::layerSubHarmPreset(0), 1.0f); })),
               "The preset did not reach the voice");

        // Phase rotation acts on its own, gain or not.
        expect(differs(factory, render([&](DOOFAudioProcessor& p) { set(p, ParamIDs::layerSubPhase(0), 90.0f); })),
               "Phase rotation did not reach the voice");

        // Layer 2's gain must not reach layer 1.
        expect(! differs(factory, render([&](DOOFAudioProcessor& p) { set(p, ParamIDs::layerSubHarmGain(1), 0.5f); })),
               "Layer 2's harmonics gain changed layer 1, the only one sounding");
    }
};

static Phase6HarmonicsEngineTest phase6HarmonicsEngineTest;

// Phase6CanvasSnapTest — the canvas applies pitch snap to real mouse gestures: a double-click add
// and a node drag both land a pitch node exactly on a note while snap is on, and do not while it
// is off. Amp nodes are never snapped.
class Phase6CanvasSnapTest : public juce::UnitTest
{
public:
    Phase6CanvasSnapTest() : juce::UnitTest("Phase6CanvasSnap") {}

    void runTest() override
    {
        testAddSnaps();
        testDragSnaps();
    }

private:
    static juce::MouseEvent mouseEventAt(juce::Component* c, juce::Point<float> position,
                                          int clicks = 1, bool wasDragged = false)
    {
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position,
                                 juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                 c, c, juce::Time::getCurrentTime(), position,
                                 juce::Time::getCurrentTime(), clicks, wasDragged);
    }

    static EnvelopeCanvas* canvasIn(juce::Component& editor)
    {
        for (auto* child : editor.getChildren())
            if (auto* canvas = dynamic_cast<EnvelopeCanvas*>(child))
                return canvas;
        return nullptr;
    }

    // Whether hz sits on a note to within a thousandth of a cent - i.e. it was snapped, since an
    // unsnapped mouse position lands there by chance with negligible probability.
    static bool onANote(double hz) { return std::abs(PitchSnap::centsFromNearest(hz)) < 1.0e-3; }

    // The new pitch node is whichever one is not one of the two factory nodes.
    static int addedNodeIndex(const EnvelopeModel& model)
    {
        for (int i = 0; i < model.getNumNodes(); ++i)
        {
            const auto n = model.getNode(i);
            if (n.time > 0.01 && n.time < 0.29)
                return i;
        }
        return -1;
    }

    void testAddSnaps()
    {
        beginTest("(a) A double-click add lands on a note with snap on, and not with it off");

        for (const bool snap : { true, false })
        {
            DOOFAudioProcessor processor;
            std::unique_ptr<juce::AudioProcessorEditor> editor(processor.createEditor());
            editor->setBounds(0, 0, 800, 600);

            auto* canvas = canvasIn(*editor);
            expect(canvas != nullptr, "No canvas in the editor");
            if (canvas == nullptr)
                return;

            canvas->setPitchSnap(snap);
            canvas->mouseDoubleClick(mouseEventAt(canvas, { canvas->getWidth() * 0.3f, canvas->getHeight() * 0.43f }, 2));

            const auto& pitch = processor.getLayer(0).pitchModel;
            const int added = addedNodeIndex(pitch);
            expect(added >= 0, "The double-click did not add a pitch node");
            if (added < 0)
                return;

            const double value = pitch.getNode(added).value;
            expect(onANote(value) == snap, juce::String(snap ? "Snap on" : "Snap off") + ": the added node is at "
                                               + juce::String(value, 4) + " Hz, "
                                               + juce::String(PitchSnap::centsFromNearest(value), 3) + " cents from a note");
        }
    }

    // The factory pitch node 0 sits at (0 s, 150 Hz). The canvas maps 20-220 Hz linearly over its
    // height, so it is at y = height * (1 - 130/200) - computed from the live height rather than
    // a constant, so a layout change cannot make this quietly miss the node.
    void testDragSnaps()
    {
        beginTest("(b) Dragging a pitch node lands it on a note with snap on");

        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> editor(processor.createEditor());
        editor->setBounds(0, 0, 800, 600);

        auto* canvas = canvasIn(*editor);
        if (canvas == nullptr)
            return;

        canvas->setPitchSnap(true);

        const juce::Point<float> node { 0.0f, canvas->getHeight() * (1.0f - 130.0f / 200.0f) };
        canvas->mouseDown(mouseEventAt(canvas, node));
        canvas->mouseDrag(mouseEventAt(canvas, { 10.0f, canvas->getHeight() * 0.47f }, 1, true));
        canvas->mouseUp(mouseEventAt(canvas, { 10.0f, canvas->getHeight() * 0.47f }, 1, true));

        const auto& pitch = processor.getLayer(0).pitchModel;
        const double value = pitch.getNode(0).value;

        expect(std::abs(value - 150.0) > 1.0, "The drag did not move node 0 - the test missed the node");
        expect(onANote(value), "The dragged node is at " + juce::String(value, 4) + " Hz, "
                                   + juce::String(PitchSnap::centsFromNearest(value), 3) + " cents from a note");

        // Amp nodes are never snapped: the amp factory node 1 at (2 ms, 1.0) must move freely.
        const auto& amp = processor.getLayer(0).ampModel;
        expectWithinAbsoluteError(amp.getNode(1).value, 1.0, 1.0e-12, "An amp node was touched by a pitch drag");
    }
};

static Phase6CanvasSnapTest phase6CanvasSnapTest;

// Phase6EditorTest — the Phase 6 controls in the editor.
//   (a) A Sub layer shows the canvas with its SubPanel and the snap toggle; Click and Off do not.
//   (b) SubPanel drives the selected layer's parameters only, and re-points on selection.
//   (c) SubPanel reads in units: percent, ms (s from a second up), degrees - typed back too.
//   (d) The global Tune and Key Root controls drive their parameters; Key Root reads and parses
//       note names.
//   (e) Snap to Note is remembered per layer and reaches the canvas.
//   (f) The node-menu actions keytrack and lock the selected layer's nodes, undoably.
//   (g) The canvas shows the sustain loop band exactly while the layer's sustain is on.
class Phase6EditorTest : public juce::UnitTest
{
public:
    Phase6EditorTest() : juce::UnitTest("Phase6Editor") {}

    void runTest() override
    {
        testPanelsFollowTheType();
        testSubPanelTargetsTheSelectedLayer();
        testSubPanelUnits();
        testGlobalTuningControls();
        testSnapTogglePerLayer();
        testNodeMenuActions();
        testLoopBandFollowsSustain();
    }

private:
    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    static float paramValue(DOOFAudioProcessor& processor, const juce::String& id)
    {
        return processor.apvts.getRawParameterValue(id)->load();
    }

    struct Editor
    {
        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> editor;
        juce::Component* subPanel = nullptr;
        juce::Component* clickPanel = nullptr;
        EnvelopeCanvas* canvas = nullptr;
        juce::Array<LayerStrip*> strips;

        template <typename T> T* sub(const char* id) const
        {
            return subPanel != nullptr ? dynamic_cast<T*>(subPanel->findChildWithID(id)) : nullptr;
        }

        template <typename T> T* top(const char* id) const { return dynamic_cast<T*>(editor->findChildWithID(id)); }

        juce::Button* buttonNamed(const juce::String& text) const
        {
            for (auto* child : editor->getChildren())
                if (auto* button = dynamic_cast<juce::Button*>(child))
                    if (button->getButtonText() == text)
                        return button;
            return nullptr;
        }
    };

    // Layers 1 and 3 Sub, 2 Click, 4 and 5 Off - set before the editor opens.
    static void open(Editor& e)
    {
        setParamValue(e.processor, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
        setParamValue(e.processor, ParamIDs::layerType(2), (float) (int) ParamIDs::LayerType::sub);

        e.editor.reset(e.processor.createEditor());
        e.editor->setBounds(0, 0, 800, 700);

        for (auto* child : e.editor->getChildren())
        {
            if (auto* strip = dynamic_cast<LayerStrip*>(child))   e.strips.add(strip);
            if (auto* canvas = dynamic_cast<EnvelopeCanvas*>(child)) e.canvas = canvas;
        }

        e.subPanel   = e.editor->findChildWithID(SubPanel::panelID);
        e.clickPanel = e.editor->findChildWithID(ClickPanel::panelID);
    }

    static void clickStrip(Editor& e, int index)
    {
        auto* strip = e.strips[index];
        strip->mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {},
                                           juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                           strip, strip, juce::Time::getCurrentTime(), {},
                                           juce::Time::getCurrentTime(), 1, false));
    }

    bool ready(const Editor& e)
    {
        const bool ok = e.subPanel != nullptr && e.clickPanel != nullptr && e.canvas != nullptr && e.strips.size() == 5;
        expect(ok, "The editor is missing the Sub panel, the click panel, the canvas or a strip");
        return ok;
    }

    // (a)
    void testPanelsFollowTheType()
    {
        beginTest("(a) Sub shows the canvas with its panel and snap toggle; Click and Off do not");

        Editor e;
        open(e);
        if (! ready(e))
            return;

        auto* snap = e.buttonNamed("Snap to Note");
        expect(snap != nullptr, "No Snap to Note toggle");
        if (snap == nullptr)
            return;

        expect(e.canvas->isVisible() && e.subPanel->isVisible() && snap->isVisible(),
               "A Sub layer does not show the canvas, its Sub panel and the snap toggle together");

        // The panel sits under the canvas, not over it.
        expect(e.subPanel->getY() >= e.canvas->getBottom(), "The Sub panel overlaps the canvas");

        clickStrip(e, 1);
        expect(! e.subPanel->isVisible() && ! snap->isVisible() && e.clickPanel->isVisible(),
               "A Click layer still shows Sub controls, or not its own panel");

        clickStrip(e, 3);
        expect(! e.subPanel->isVisible() && ! e.canvas->isVisible(), "An Off layer shows Sub controls");

        clickStrip(e, 2);
        expect(e.subPanel->isVisible(), "Returning to a Sub layer did not bring its panel back");
    }

    // (b)
    void testSubPanelTargetsTheSelectedLayer()
    {
        beginTest("(b) The Sub panel drives the selected layer only, and re-points on selection");

        Editor e;
        setParamValue(e.processor, ParamIDs::layerSubHarmGain(2), 0.3f);
        setParamValue(e.processor, ParamIDs::layerSubPhase(2), 45.0f);
        open(e);
        if (! ready(e))
            return;

        auto* gain    = e.sub<juce::Slider>(SubPanel::harmGainID);
        auto* ratio   = e.sub<juce::Slider>(SubPanel::harmRatioID);
        auto* decay   = e.sub<juce::Slider>(SubPanel::harmDecayID);
        auto* phase   = e.sub<juce::Slider>(SubPanel::phaseID);
        auto* preset  = e.sub<juce::ComboBox>(SubPanel::presetBoxID);
        auto* sustain = e.sub<juce::Button>(SubPanel::sustainID);
        expect(gain && ratio && decay && phase && preset && sustain, "The Sub panel is missing a control");
        if (! (gain && ratio && decay && phase && preset && sustain))
            return;

        // Layer 1 is selected on open.
        gain->setValue(0.7, juce::sendNotificationSync);
        ratio->setValue(0.2, juce::sendNotificationSync);
        decay->setValue(0.5, juce::sendNotificationSync);
        phase->setValue(120.0, juce::sendNotificationSync);
        preset->setSelectedItemIndex(2, juce::sendNotificationSync);
        sustain->setToggleState(true, juce::sendNotificationSync);

        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmGain(0)),  0.7f, 1.0e-4f, "Gain missed layer 1");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmRatio(0)), 0.2f, 1.0e-4f, "Ratio missed layer 1");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmDecay(0)), 0.5f, 1.0e-4f, "Decay missed layer 1");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubPhase(0)),   120.0f, 1.0e-3f, "Phase missed layer 1");
        expectEquals((int) paramValue(e.processor, ParamIDs::layerSubHarmPreset(0)), 2, "The preset missed layer 1");
        expect(paramValue(e.processor, ParamIDs::layerSubSustain(0)) > 0.5f, "Sustain missed layer 1");

        // Layer 3 untouched by all of that, and shown as itself once selected.
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmGain(2)), 0.3f, 1.0e-4f, "Layer 1's gain reached layer 3");

        clickStrip(e, 2);
        expectWithinAbsoluteError((float) gain->getValue(),  0.3f,  1.0e-4f, "Gain still shows layer 1 after selecting layer 3");
        expectWithinAbsoluteError((float) phase->getValue(), 45.0f, 1.0e-3f, "Phase still shows layer 1 after selecting layer 3");
        expect(! sustain->getToggleState(), "Sustain still shows layer 1 after selecting layer 3");

        gain->setValue(0.9, juce::sendNotificationSync);
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmGain(2)), 0.9f, 1.0e-4f, "After switching, Gain does not drive layer 3");
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmGain(0)), 0.7f, 1.0e-4f, "Editing layer 3 reached back into layer 1");
    }

    // (c)
    void testSubPanelUnits()
    {
        beginTest("(c) The Sub panel reads in percent, ms or s, and degrees, and parses them back");

        expectEquals(SubPanel::percentToText(0.5),  juce::String("50%"));
        expectEquals(SubPanel::timeToText(0.15),    juce::String("150 ms"));
        expectEquals(SubPanel::timeToText(1.25),    juce::String("1.25 s"));
        expectEquals(SubPanel::degreesToText(90.0), juce::String("90 deg"));

        expectWithinAbsoluteError(SubPanel::timeFromText("40"),    0.040, 1.0e-12, "A bare number is not milliseconds");
        expectWithinAbsoluteError(SubPanel::timeFromText("40 ms"), 0.040, 1.0e-12);
        expectWithinAbsoluteError(SubPanel::timeFromText("1.5 s"), 1.5,   1.0e-12, "\"1.5 s\" was not read as seconds");
        expectWithinAbsoluteError(SubPanel::percentFromText("25%"), 0.25, 1.0e-12);

        // And through a live slider, where the attachment would otherwise have installed its own.
        Editor e;
        open(e);
        if (! ready(e))
            return;

        auto* decay = e.sub<juce::Slider>(SubPanel::harmDecayID);
        auto* phase = e.sub<juce::Slider>(SubPanel::phaseID);
        if (decay == nullptr || phase == nullptr)
            return;

        expectEquals(decay->getTextFromValue(0.15), juce::String("150 ms"), "The live Decay knob is not showing ms");
        decay->setValue(decay->getValueFromText("40"), juce::sendNotificationSync);
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::layerSubHarmDecay(0)), 0.040f, 1.0e-5f, "Typing 40 did not store 40 ms");
        expectEquals(phase->getTextFromValue(90.0), juce::String("90 deg"));
    }

    // (d)
    void testGlobalTuningControls()
    {
        beginTest("(d) Tune and Key Root drive their parameters; Key Root reads and parses note names");

        Editor e;
        open(e);
        if (! ready(e))
            return;

        auto* tune = e.top<juce::Slider>(DOOFAudioProcessorEditor::tuneSliderID);
        auto* root = e.top<juce::Slider>(DOOFAudioProcessorEditor::keyRootSliderID);
        expect(tune != nullptr && root != nullptr, "The editor has no Tune or Key Root control");
        if (tune == nullptr || root == nullptr)
            return;

        tune->setValue(-25.0, juce::sendNotificationSync);
        expectWithinAbsoluteError(paramValue(e.processor, ParamIDs::masterTune), -25.0f, 1.0e-3f, "Tune did not reach master.tune");
        expectEquals(tune->getTextFromValue(12.0), juce::String("+12.0 c"));

        expectEquals(root->getTextFromValue(60.0), juce::String("C3"), "Key Root does not read as a note name");

        struct Typed { const char* text; int note; };
        for (const auto t : { Typed { "A2", 57 }, Typed { "f#1", 42 }, Typed { "Bb-1", 22 },
                              Typed { "48", 48 }, Typed { "nonsense", 60 } })
        {
            root->setValue(root->getValueFromText(t.text), juce::sendNotificationSync);
            expectEquals((int) paramValue(e.processor, ParamIDs::masterKeyRoot), t.note,
                         juce::String("Typing \"") + t.text + "\" into Key Root");
        }
    }

    // (e)
    void testSnapTogglePerLayer()
    {
        beginTest("(e) Snap to Note is remembered per layer and reaches the canvas");

        Editor e;
        open(e);
        if (! ready(e))
            return;

        auto* snap = e.buttonNamed("Snap to Note");
        if (snap == nullptr)
            return;

        snap->setToggleState(true, juce::sendNotificationSync);
        expect(e.processor.getLayerViewPrefs(0).pitchSnap, "The toggle did not reach layer 1's preference");
        expect(e.canvas->isPitchSnapOn(), "The toggle did not reach the canvas");

        clickStrip(e, 2);
        expect(! snap->getToggleState() && ! e.canvas->isPitchSnapOn(),
               "Layer 3 shows layer 1's snap setting");
        expect(e.processor.getLayerViewPrefs(0).pitchSnap, "Selecting layer 3 cleared layer 1's preference");

        clickStrip(e, 0);
        expect(snap->getToggleState() && e.canvas->isPitchSnapOn(), "Returning to layer 1 lost its snap setting");
    }

    // (f) The menu itself is a popup that cannot be clicked headless; these are the actions it calls.
    void testNodeMenuActions()
    {
        beginTest("(f) The node menu's Keytrack and Lock Phase actions edit the selected layer, undoably");

        Editor e;
        open(e);
        if (! ready(e))
            return;

        clickStrip(e, 2); // layer 3, a Sub
        auto& pitch = e.processor.getLayer(2).pitchModel;

        e.canvas->toggleKeytrack(1);
        expect(pitch.getNode(1).keytrack, "Keytrack did not flag layer 3's node");
        expect(! e.processor.getLayer(0).pitchModel.getNode(1).keytrack, "Keytrack reached layer 1");

        e.canvas->togglePhaseLock(0);
        e.canvas->togglePhaseLock(1);
        expect(! pitch.getNode(0).phaseLock && pitch.getNode(1).phaseLock, "Locking a second node did not move the lock");

        e.canvas->togglePhaseLock(1);
        expectEquals(EnvelopeEvaluator::phaseLockTime(pitch), -1.0, "Toggling the locked node did not remove the lock");

        // Undo walks back through all of it, one step each, via the editor's own Undo button.
        auto* undo = e.buttonNamed("Undo");
        if (undo == nullptr || undo->onClick == nullptr)
            return;

        undo->onClick();
        expect(pitch.getNode(1).phaseLock, "Undo did not restore the removed lock");
        undo->onClick();
        expect(pitch.getNode(0).phaseLock && ! pitch.getNode(1).phaseLock, "Undo did not move the lock back in one step");
        undo->onClick();
        undo->onClick();
        expect(! pitch.getNode(1).keytrack, "Undo did not clear the keytrack flag");
    }

    // (g)
    void testLoopBandFollowsSustain()
    {
        beginTest("(g) The canvas shows the sustain loop band exactly while the layer's sustain is on");

        Editor e;
        open(e);
        if (! ready(e))
            return;

        juce::MessageManager::getInstance()->runDispatchLoopUntil(100);
        expect(! e.canvas->isSustainLoopShown(), "The loop band shows with sustain off");

        // Automated, so only the poll can notice.
        setParamValue(e.processor, ParamIDs::layerSubSustain(0), 1.0f);
        juce::MessageManager::getInstance()->runDispatchLoopUntil(200);
        expect(e.canvas->isSustainLoopShown(), "The loop band did not appear when sustain was switched on");

        // Layer 3's sustain is off: selecting it hides the band again.
        clickStrip(e, 2);
        juce::MessageManager::getInstance()->runDispatchLoopUntil(200);
        expect(! e.canvas->isSustainLoopShown(), "The loop band follows layer 1 while layer 3 is selected");
    }
};

static Phase6EditorTest phase6EditorTest;

// Phase6StateTest — every Phase 6 setting survives a save and reload, and a preset from before
// Phase 6 loads with all of them at their defaults.
//   (a) Round trip: master tune, key root, each layer's harmonics/sustain/phase, the keytrack and
//       phase-lock node flags, and the snap preference - checked one by one and by a null-matched
//       render that exercises them (an off-root note, a held-then-released sustain).
//   (b) A version 3 preset resets every Phase 6 setting to its default, rather than inheriting the
//       outgoing patch's.
class Phase6StateTest : public juce::UnitTest
{
public:
    Phase6StateTest() : juce::UnitTest("Phase6State") {}

    void runTest() override
    {
        testRoundTrip();
        testVersion3PresetLoadsWithDefaults();
    }

private:
    static constexpr double kSampleRate = 44100.0;
    static constexpr int kNumSamples = (int) (kSampleRate * 1.5);

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    static float paramValue(DOOFAudioProcessor& processor, const juce::String& id)
    {
        return processor.apvts.getRawParameterValue(id)->load();
    }

    // Note 67 against the default root of 60, held to 0.9 s, so keytracking, sustain and the release
    // all shape the render.
    static std::vector<float> render(DOOFAudioProcessor& processor)
    {
        processor.prepareToPlay(kSampleRate, 512);
        std::vector<float> out;
        juce::AudioBuffer<float> buffer(2, 512);
        const int release = (int) (kSampleRate * 0.9);

        for (int start = 0; start < kNumSamples; start += 512)
        {
            juce::MidiBuffer midi;
            if (start == 0)
                midi.addEvent(juce::MidiMessage::noteOn(1, 67, (juce::uint8) 100), 0);
            if (release >= start && release < start + 512)
                midi.addEvent(juce::MidiMessage::noteOff(1, 67), release - start);

            processor.processBlock(buffer, midi);
            out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + 512);
        }
        return out;
    }

    struct LayerSettings { float gain, ratio, decay, preset, sustain, phase; };
    static constexpr LayerSettings kSaved[] {
        { 0.6f, 0.3f, 0.05f, 1.0f, 1.0f, 90.0f },
        { 0.2f, 0.7f, 0.40f, 2.0f, 0.0f, 10.0f },
        { 0.0f, 0.5f, 0.15f, 3.0f, 1.0f, 300.0f },
        { 0.9f, 0.1f, 1.20f, 0.0f, 0.0f, 180.0f },
        { 0.4f, 0.9f, 0.01f, 3.0f, 1.0f, 45.0f },
    };

    static void applySavedState(DOOFAudioProcessor& p)
    {
        setParamValue(p, ParamIDs::masterTune, 23.0f);
        setParamValue(p, ParamIDs::masterKeyRoot, 55.0f);

        for (int i = 0; i < p.getNumLayers(); ++i)
        {
            const auto& c = kSaved[i];
            setParamValue(p, ParamIDs::layerType(i), (float) (int) ParamIDs::LayerType::sub);
            setParamValue(p, ParamIDs::layerLevel(i), 0.3f);
            setParamValue(p, ParamIDs::layerSubHarmGain(i),   c.gain);
            setParamValue(p, ParamIDs::layerSubHarmRatio(i),  c.ratio);
            setParamValue(p, ParamIDs::layerSubHarmDecay(i),  c.decay);
            setParamValue(p, ParamIDs::layerSubHarmPreset(i), c.preset);
            setParamValue(p, ParamIDs::layerSubSustain(i),    c.sustain);
            setParamValue(p, ParamIDs::layerSubPhase(i),      c.phase);

            // Factory pitch nodes are (0, 150) and (0.3, 50). Add a foundation node and give each
            // layer a different flag layout: both keytracked (a loop) on even layers, a phase lock
            // on the foundation on odd ones.
            auto& pitch = p.getLayer(i).pitchModel;
            const int foundation = pitch.addNode(0.5, 45.0 + i);
            if (i % 2 == 0) { pitch.setKeytrack(0, true); pitch.setKeytrack(1, true); }
            else            { pitch.setPhaseLock(foundation); }

            p.getLayerViewPrefs(i).pitchSnap = (i % 2 == 1);
        }
    }

    void testRoundTrip()
    {
        beginTest("(a) Every Phase 6 setting survives save and reload, and the render null-matches");

        DOOFAudioProcessor processor;
        applySavedState(processor);
        const auto before = render(processor);

        juce::MemoryBlock saved;
        processor.getStateInformation(saved);

        // Scramble everything the preset describes.
        setParamValue(processor, ParamIDs::masterTune, -80.0f);
        setParamValue(processor, ParamIDs::masterKeyRoot, 30.0f);
        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            setParamValue(processor, ParamIDs::layerSubHarmGain(i), 1.0f);
            setParamValue(processor, ParamIDs::layerSubHarmPreset(i), 0.0f);
            setParamValue(processor, ParamIDs::layerSubSustain(i), 0.0f);
            setParamValue(processor, ParamIDs::layerSubPhase(i), 359.0f);
            auto& pitch = processor.getLayer(i).pitchModel;
            for (int n = 0; n < pitch.getNumNodes(); ++n)
                pitch.setKeytrack(n, ! pitch.getNode(n).keytrack);
            pitch.setPhaseLock(0);
            processor.getLayerViewPrefs(i).pitchSnap = ! processor.getLayerViewPrefs(i).pitchSnap;
        }

        processor.setStateInformation(saved.getData(), (int) saved.getSize());

        expectWithinAbsoluteError(paramValue(processor, ParamIDs::masterTune), 23.0f, 1.0e-3f, "master.tune did not come back");
        expectEquals((int) paramValue(processor, ParamIDs::masterKeyRoot), 55, "master.keyRoot did not come back");

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto& c = kSaved[i];
            const auto where = " on layer " + juce::String(i + 1);

            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubHarmGain(i)),  c.gain,  1.0e-5f, "harmGain" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubHarmRatio(i)), c.ratio, 1.0e-5f, "harmRatio" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubHarmDecay(i)), c.decay, 1.0e-4f, "harmDecay" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubHarmPreset(i)), c.preset, 1.0e-6f, "harmPreset" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubSustain(i)), c.sustain, 1.0e-6f, "sustain" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubPhase(i)), c.phase, 1.0e-3f, "phase" + where);

            const auto& pitch = processor.getLayer(i).pitchModel;
            expectEquals(pitch.getNumNodes(), 3, "Node count" + where);
            expect(pitch.getNode(0).keytrack == (i % 2 == 0) && pitch.getNode(1).keytrack == (i % 2 == 0)
                       && ! pitch.getNode(2).keytrack,
                   "Keytrack flags did not come back" + where);
            expect(! pitch.getNode(0).phaseLock && pitch.getNode(2).phaseLock == (i % 2 == 1),
                   "The phase lock did not come back" + where);
            expect(processor.getLayerViewPrefs(i).pitchSnap == (i % 2 == 1), "Snap to Note did not come back" + where);
        }

        const auto after = render(processor);
        double worst = 0.0;
        for (size_t n = 0; n < before.size(); ++n)
            worst = juce::jmax(worst, std::abs((double) before[n] - after[n]));

        expect(worst < 1.0e-7, "The reloaded render does not null-match (worst " + juce::String(worst) + ")");

        float peak = 0.0f;
        for (const auto v : before)
            peak = juce::jmax(peak, std::abs(v));
        expect(peak > 0.1f, "The render is near-silent, so the null-match proves little");
    }

    // A version 3 file, made the honest way: save, then strip exactly what version 4 added.
    void testVersion3PresetLoadsWithDefaults()
    {
        beginTest("(b) A version 3 preset loads with every Phase 6 setting at its default");

        juce::MemoryBlock v3;
        {
            DOOFAudioProcessor writer;
            juce::MemoryBlock saved;
            writer.getStateInformation(saved);

            auto xml = juce::AudioProcessor::getXmlFromBinary(saved.getData(), (int) saved.getSize());
            auto root = juce::ValueTree::fromXml(*xml);
            root.setProperty("version", 3, nullptr);

            // The APVTS child loses every Phase 6 parameter; each LAYER loses pitchSnap.
            auto params = root.getChildWithName("DOOF_State");
            for (int i = params.getNumChildren() - 1; i >= 0; --i)
            {
                const auto id = params.getChild(i).getProperty("id").toString();
                if (id.startsWith("master.") || id.contains(".sub."))
                    params.removeChild(i, nullptr);
            }
            Phase9Compat::stripLimiter(params);
            for (auto layer : root)
                layer.removeProperty("pitchSnap", nullptr);

            auto stripped = root.createXml();
            juce::AudioProcessor::copyXmlToBinary(*stripped, v3);
        }

        // Load it over a processor carrying non-default Phase 6 settings everywhere.
        DOOFAudioProcessor processor;
        applySavedState(processor);
        processor.setStateInformation(v3.getData(), (int) v3.getSize());

        expectWithinAbsoluteError(paramValue(processor, ParamIDs::masterTune), 0.0f, 1.0e-6f, "master.tune was not reset");
        expectEquals((int) paramValue(processor, ParamIDs::masterKeyRoot), 60, "master.keyRoot was not reset to C3");

        for (int i = 0; i < processor.getNumLayers(); ++i)
        {
            const auto where = " on layer " + juce::String(i + 1);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubHarmGain(i)), 0.0f, 1.0e-6f, "Harmonics left on" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubSustain(i)), 0.0f, 1.0e-6f, "Sustain left on" + where);
            expectWithinAbsoluteError(paramValue(processor, ParamIDs::layerSubPhase(i)), 0.0f, 1.0e-6f, "Phase not reset" + where);
            expect(! processor.getLayerViewPrefs(i).pitchSnap, "Snap to Note left on" + where);

            const auto& pitch = processor.getLayer(i).pitchModel;
            for (int n = 0; n < pitch.getNumNodes(); ++n)
                expect(! pitch.getNode(n).keytrack && ! pitch.getNode(n).phaseLock,
                       "A node flag survived a preset that predates them" + where);
        }

        // And it sounds like the factory patch it describes - as it sounded then, with no limiter.
        DOOFAudioProcessor factory;
        Phase9Compat::limiterOff(factory);
        const auto expected = render(factory);
        const auto loaded = render(processor);
        double worst = 0.0;
        for (size_t n = 0; n < expected.size(); ++n)
            worst = juce::jmax(worst, std::abs((double) expected[n] - loaded[n]));
        expect(worst < 1.0e-7, "A version 3 factory preset does not sound like the factory patch (worst "
                                   + juce::String(worst) + ")");
    }
};

static Phase6StateTest phase6StateTest;

// Phase6VerifyTest — §6 Phase 6's verify list, through the real processor (and, for snap, the real
// editor). Each behaviour is pinned at voice level already; this is the end-to-end measurement §6
// asks for, with the DC blocker, master gain, mixer and MIDI dispatch all in the path.
//   (a) "Flag two nodes as keytracked, play C1 then C2 - only the flagged nodes shift pitch; the
//       unflagged foundation stays put (measure their frequencies)."
//   (b) "Hold a note with sustain mode on - the sound loops between the keytracked nodes, then
//       completes the tail on release."
//   (c) "Engage pitch snap and drag - nodes land exactly on harmonic note frequencies."
//   (d) "Phase-lock at a node, edit an earlier node, measure correlation against a reference bass
//       tone - downstream phase alignment unchanged."
class Phase6VerifyTest : public juce::UnitTest
{
public:
    Phase6VerifyTest() : juce::UnitTest("Phase6Verify") {}

    void runTest() override
    {
        testKeytrackC1ThenC2();
        testSustainLoopsThenFinishes();
        testSnapDragPlaysANote();
        testPhaseLockHoldsAlignment();
    }

private:
    static constexpr double kSr = 44100.0;

    static void setParamValue(DOOFAudioProcessor& processor, const juce::String& id, float value)
    {
        auto* param = processor.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(value));
    }

    // Layer 1's envelopes replaced wholesale: a pitch shape per test, and a full-level amp that
    // holds to 0.6 s and fades out by 1 s.
    static void shapeLayer1(DOOFAudioProcessor& p, std::initializer_list<std::pair<double, double>> pitchNodes)
    {
        auto& layer = p.getLayer(0);
        layer.pitchModel.setState(juce::ValueTree(EnvelopeIDs::envelopeType));
        layer.ampModel.setState(juce::ValueTree(EnvelopeIDs::envelopeType));
        for (const auto& n : pitchNodes)
            layer.pitchModel.addNode(n.first, n.second);

        layer.ampModel.addNode(0.0, 1.0);
        layer.ampModel.addNode(0.6, 1.0);
        layer.ampModel.addNode(1.0, 0.0);
    }

    struct Event { int sample; bool on; int note; };

    static std::vector<float> render(DOOFAudioProcessor& p, const std::vector<Event>& events, int total)
    {
        p.prepareToPlay(kSr, 512);
        std::vector<float> out;
        juce::AudioBuffer<float> buffer(2, 512);
        for (int start = 0; start < total; start += 512)
        {
            juce::MidiBuffer midi;
            for (const auto& e : events)
                if (e.sample >= start && e.sample < start + 512)
                    midi.addEvent(e.on ? juce::MidiMessage::noteOn(1, e.note, (juce::uint8) 100)
                                       : juce::MidiMessage::noteOff(1, e.note), e.sample - start);
            p.processBlock(buffer, midi);
            out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + 512);
        }
        return out;
    }

    // Interpolated positive zero crossings, as in the lean target's Phase6Fixtures.
    static double frequency(const std::vector<float>& buf, double fromSec, double toSec)
    {
        double first = -1.0, last = -1.0;
        int crossings = 0;
        for (int i = juce::jmax(1, (int) (fromSec * kSr)); i < (int) (toSec * kSr); ++i)
        {
            const double a = buf[(size_t) i - 1], b = buf[(size_t) i];
            if (a < 0.0 && b >= 0.0)
            {
                const double at = (i - 1) + (-a / (b - a));
                if (first < 0.0) first = at;
                last = at;
                ++crossings;
            }
        }
        return crossings < 2 ? 0.0 : (crossings - 1) * kSr / (last - first);
    }

    static double rms(const std::vector<float>& buf, double fromSec, double toSec)
    {
        double sum = 0.0;
        const int from = (int) (fromSec * kSr), to = (int) (toSec * kSr);
        for (int i = from; i < to; ++i)
            sum += (double) buf[(size_t) i] * buf[(size_t) i];
        return std::sqrt(sum / (to - from));
    }

    // Within 0.05%, just under one cent. Looser than the voice-level tests' 0.01% because the output
    // DC blocker is in the path here: its settling after the note starts shifts the early zero
    // crossings of a low tone very slightly (0.016% measured on 100 Hz). Any real error these
    // checks look for - a wrong keytrack shift, a missed tuning - is a semitone (6%) or tens of cents.
    void expectHz(double measured, double expected, const juce::String& what)
    {
        expect(std::abs(measured - expected) <= expected * 5.0e-4,
               what + ": " + juce::String(measured, 4) + " Hz, expected " + juce::String(expected, 4) + " Hz");
    }

    // (a) The flagged plateau is drawn at 400 Hz; with the key root at C3, C1 is 24 semitones below
    // (100 Hz) and C2 12 below (200 Hz). The unflagged foundation is 50 Hz on both.
    void testKeytrackC1ThenC2()
    {
        beginTest("(a) C1 then C2: only the flagged nodes shift; the foundation stays at 50 Hz");

        for (const auto& [note, flaggedHz] : { std::pair<int, double> { 36, 100.0 }, { 48, 200.0 } })
        {
            DOOFAudioProcessor p;
            shapeLayer1(p, { { 0.0, 400.0 }, { 0.2, 400.0 }, { 0.3, 50.0 }, { 1.0, 50.0 } });
            p.getLayer(0).pitchModel.setKeytrack(0, true);
            p.getLayer(0).pitchModel.setKeytrack(1, true);

            const auto out = render(p, { { 0, true, note } }, (int) (kSr * 1.0));
            const auto name = PitchSnap::noteName(note);

            expectHz(frequency(out, 0.02, 0.18), flaggedHz, name + ", flagged plateau");
            expectHz(frequency(out, 0.35, 0.58), 50.0,      name + ", unflagged foundation");
        }
    }

    // (b) The same patch with sustain on, held for 2 s. Unsustained it would be silent by 1 s.
    void testSustainLoopsThenFinishes()
    {
        beginTest("(b) Held with sustain, it loops between the keytracked nodes, then finishes the tail");

        DOOFAudioProcessor p;
        shapeLayer1(p, { { 0.0, 400.0 }, { 0.2, 400.0 }, { 0.3, 50.0 }, { 1.0, 50.0 } });
        p.getLayer(0).pitchModel.setKeytrack(0, true);
        p.getLayer(0).pitchModel.setKeytrack(1, true);
        setParamValue(p, ParamIDs::layerSubSustain(0), 1.0f);

        // Released 37 samples into a pass, so the playhead is at 37 samples of envelope time.
        const int release = (int) (kSr * 2.0) + 37;
        const auto out = render(p, { { 0, true, 60 }, { release, false, 60 } }, (int) (kSr * 3.5));
        const double r = release / kSr, offset = 37.0 / kSr;

        expect(rms(out, 1.7, 1.95) > 0.3, "Held past where the envelope ends, the note has stopped - it is not looping");
        expectHz(frequency(out, 1.42, 1.58), 400.0, "While held, the loop");

        // After release: through the rest of the loop and the 0.2 -> 0.3 s sweep into the foundation.
        expectHz(frequency(out, r + 0.35 - offset, r + 0.58 - offset), 50.0, "After release, the tail");
        expect(rms(out, r + 1.10 - offset, r + 1.30 - offset) < 1.0e-3, "The tail never finished after release");
    }

    // (c) A one-node, flat pitch envelope at 100 Hz, dragged with snap on through the canvas, then
    // played: the measured pitch is a note's - at 0 cents, and at +20 cents of master tuning.
    void testSnapDragPlaysANote()
    {
        beginTest("(c) Snap on, a dragged node plays exactly a note, at the master-tuned reference");

        for (const float cents : { 0.0f, 20.0f })
        {
            DOOFAudioProcessor p;
            shapeLayer1(p, { { 0.0, 100.0 } });
            setParamValue(p, ParamIDs::masterTune, cents);

            std::unique_ptr<juce::AudioProcessorEditor> editor(p.createEditor());
            editor->setBounds(0, 0, 800, 700);

            EnvelopeCanvas* canvas = nullptr;
            juce::Button* snap = nullptr;
            for (auto* child : editor->getChildren())
            {
                if (auto* c = dynamic_cast<EnvelopeCanvas*>(child)) canvas = c;
                if (auto* b = dynamic_cast<juce::Button*>(child); b != nullptr && b->getButtonText() == "Snap to Note") snap = b;
            }
            expect(canvas != nullptr && snap != nullptr, "No canvas or snap toggle");
            if (canvas == nullptr || snap == nullptr)
                return;

            snap->setToggleState(true, juce::sendNotificationSync);

            auto event = [canvas](juce::Point<float> pos, bool dragged)
            {
                return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), pos, juce::ModifierKeys(),
                                        1.0f, 0.0f, 0.0f, 0.0f, 0.0f, canvas, canvas, juce::Time::getCurrentTime(),
                                        pos, juce::Time::getCurrentTime(), 1, dragged);
            };

            const float h = (float) canvas->getHeight();
            canvas->mouseDown(event({ 0.0f, h * (1.0f - 80.0f / 200.0f) }, false)); // the node at 100 Hz
            canvas->mouseDrag(event({ 0.0f, h * 0.52f }, true));
            canvas->mouseUp(event({ 0.0f, h * 0.52f }, true));
            editor.reset();

            const double drawn = p.getLayer(0).pitchModel.getNode(0).value;
            expect(std::abs(drawn - 100.0) > 1.0, "The drag missed the node");
            expect(std::abs(PitchSnap::centsFromNearest(drawn)) < 1.0e-6, "The dragged node is not on a note: " + juce::String(drawn, 4));

            const auto out = render(p, { { 0, true, 60 } }, (int) (kSr * 0.6));
            expectHz(frequency(out, 0.05, 0.55), drawn * std::exp2(cents / 1200.0),
                     PitchSnap::noteName(PitchSnap::nearestNote(drawn)) + " at " + juce::String(cents, 0) + " cents");
        }
    }

    // The phase of buf against a reference bass tone - a sine at `hz` starting at sample `zero` -
    // over [from, from + count), in degrees, plus how well the window fits a pure tone at all.
    struct Fit { double phaseDegrees, correlation; };

    static Fit fitToReference(const std::vector<float>& buf, double hz, int zero, int from, int count)
    {
        double s = 0.0, c = 0.0, xx = 0.0;
        for (int i = from; i < from + count; ++i)
        {
            const double w = juce::MathConstants<double>::twoPi * hz * (i - zero) / kSr;
            s += buf[(size_t) i] * std::sin(w);
            c += buf[(size_t) i] * std::cos(w);
            xx += (double) buf[(size_t) i] * buf[(size_t) i];
        }
        // For an exact number of cycles, sin and cos are orthogonal with energy count/2 each, so the
        // best-fit tone's energy is (s^2 + c^2) * 2 / count.
        const double fitted = (s * s + c * c) * 2.0 / count;
        return { std::atan2(c, s) * 180.0 / juce::MathConstants<double>::pi, std::sqrt(fitted / xx) };
    }

    static double angleBetween(double a, double b)
    {
        return std::abs(std::remainder(a - b, 360.0));
    }

    // (d) Locked at 0.15 s on the 60 Hz foundation, rendered, then the two nodes before the lock are
    // edited and it is rendered again. Measured from 0.1 s after the lock - long enough for the DC
    // blocker's memory of the (different) attacks to have died away - over 24 whole cycles.
    void testPhaseLockHoldsAlignment()
    {
        beginTest("(d) Phase-locked, editing an earlier node leaves the tail's phase against a reference tone unchanged");

        const int lockSample = (int) std::lround(0.15 * kSr);
        const int from = lockSample + (int) (0.1 * kSr);
        const int count = 735 * 24; // 24 cycles of 60 Hz exactly

        auto phaseOf = [&](bool lock, double attack, double knee)
        {
            DOOFAudioProcessor p;
            shapeLayer1(p, { { 0.0, attack }, { 0.08, knee }, { 0.15, 60.0 }, { 0.8, 60.0 } });
            if (lock)
                p.getLayer(0).pitchModel.setPhaseLock(2);
            setParamValue(p, ParamIDs::layerSubPhase(0), 90.0f);

            const auto out = render(p, { { 0, true, 60 } }, from + count + 512);
            return fitToReference(out, 60.0, lockSample, from, count);
        };

        const auto original = phaseOf(true, 150.0, 90.0);
        const auto edited   = phaseOf(true, 175.0, 97.0);

        expect(original.correlation > 0.999 && edited.correlation > 0.999,
               "The tail is not a clean 60 Hz tone (correlation " + juce::String(original.correlation, 5)
                   + " / " + juce::String(edited.correlation, 5) + ")");

        const double moved = angleBetween(original.phaseDegrees, edited.phaseDegrees);
        expect(moved < 0.2, "Locked, the edit moved the tail's phase by " + juce::String(moved, 3) + " degrees");

        // And the same edit without the lock does move it, so the check above is measuring the lock.
        const auto unlockedOriginal = phaseOf(false, 150.0, 90.0);
        const auto unlockedEdited   = phaseOf(false, 175.0, 97.0);
        const double unlockedMoved = angleBetween(unlockedOriginal.phaseDegrees, unlockedEdited.phaseDegrees);
        expect(unlockedMoved > 5.0, "Unlocked, the edit moved the tail by only " + juce::String(unlockedMoved, 3)
                                        + " degrees, so this check cannot tell a lock from no lock");

        logMessage("Phase lock: tail moved " + juce::String(moved, 4) + " deg locked, "
                   + juce::String(unlockedMoved, 2) + " deg unlocked");
    }
};

static Phase6VerifyTest phase6VerifyTest;




// ── Phase 7: FX section, through the real processor ─────────────────────────

namespace Phase7Fixtures
{
    constexpr double kSr = 44100.0;
    constexpr int kBlock = 512;

    // By real value (a choice index, 0/1, a level), letting the parameter normalise.
    inline void set(DOOFAudioProcessor& p, const juce::String& id, float realValue)
    {
        auto* param = p.apvts.getParameter(id);
        jassert(param != nullptr);
        param->setValueNotifyingHost(param->convertTo0to1(realValue));
    }

    inline float raw(DOOFAudioProcessor& p, const juce::String& id)
    {
        auto* value = p.apvts.getRawParameterValue(id);
        return value != nullptr ? value->load() : std::numeric_limits<float>::quiet_NaN();
    }

    // A slot control by its value in the module's own units ("1000" Hz, "-12" dB).
    inline void setControl(DOOFAudioProcessor& p, int slot, int index, float realValue)
    {
        const auto type = (FX::ModuleType) juce::roundToInt(raw(p, ParamIDs::fxSlotType(slot)));
        set(p, ParamIDs::fxSlotParam(slot, index), FX::toNormalised(FX::getInfo(type).params[(size_t) index], realValue));
    }

    // Layer `layer` plays a steady sine at hz, at full level, for the envelopes' whole 4 s domain.
    inline void steadyTone(DOOFAudioProcessor& p, int layer, double hz)
    {
        auto& l = p.getLayer(layer);
        l.pitchModel.setState(juce::ValueTree(EnvelopeIDs::envelopeType));
        l.ampModel.setState(juce::ValueTree(EnvelopeIDs::envelopeType));
        l.pitchModel.addNode(0.0, hz);
        l.pitchModel.addNode(3.9, hz);
        l.ampModel.addNode(0.0, 1.0);
        l.ampModel.addNode(3.9, 1.0);
        l.pitchModel.setLength(3.9);
        l.ampModel.setLength(3.9);
    }

    struct Render
    {
        std::vector<float> left, right;
    };

    // Prepares (so the slots' modules are installed directly, with no crossfade), then renders
    // `seconds` after a note-on at sample 0. `perBlock` runs before each block, for automation.
    inline Render render(DOOFAudioProcessor& p, double seconds, int block = kBlock,
                         const std::function<void(int)>& perBlock = nullptr, int note = 60, int noteAt = 0)
    {
        p.prepareToPlay(kSr, block);
        const int total = (int) (seconds * kSr);
        Render out;
        for (int start = 0, index = 0; start < total; start += block, ++index)
        {
            if (perBlock)
                perBlock(index);

            const int n = juce::jmin(block, total - start);
            juce::AudioBuffer<float> buffer(2, n);
            juce::MidiBuffer midi;
            if (noteAt >= start && noteAt < start + n)
                midi.addEvent(juce::MidiMessage::noteOn(1, note, (juce::uint8) 100), noteAt - start);
            p.processBlock(buffer, midi);
            out.left.insert(out.left.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + n);
            out.right.insert(out.right.end(), buffer.getReadPointer(1), buffer.getReadPointer(1) + n);
        }
        return out;
    }

    inline bool identical(const std::vector<float>& expected, const std::vector<float>& actual, size_t offset = 0)
    {
        if (expected.size() != actual.size())
            return false;
        for (size_t i = 0; i < actual.size(); ++i)
            if (! juce::exactlyEqual(i < offset ? 0.0f : expected[i - offset], actual[i]))
                return false;
        return true;
    }

    inline float worstDifference(const std::vector<float>& a, const std::vector<float>& b)
    {
        float worst = 0.0f;
        for (size_t i = 0; i < std::min(a.size(), b.size()); ++i)
            worst = std::max(worst, std::abs(a[i] - b[i]));
        return worst;
    }

    // Hann-windowed Goertzel amplitude at exactly hz over [from, to) seconds.
    inline double amplitudeAt(const std::vector<float>& x, double hz, double fromSec, double toSec)
    {
        const int start = (int) (fromSec * kSr), length = (int) ((toSec - fromSec) * kSr);
        const double coeff = 2.0 * std::cos(juce::MathConstants<double>::twoPi * hz / kSr);
        double s1 = 0.0, s2 = 0.0, windowSum = 0.0;
        for (int n = 0; n < length; ++n)
        {
            const double w = 0.5 * (1.0 - std::cos(juce::MathConstants<double>::twoPi * n / (length - 1)));
            const double v = x[(size_t) (start + n)] * w + coeff * s1 - s2;
            s2 = s1;
            s1 = v;
            windowSum += w;
        }
        return 2.0 * std::sqrt(juce::jmax(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / windowSum;
    }

    inline double toDb(double ratio) { return 20.0 * std::log10(juce::jmax(1.0e-12, ratio)); }

    // A module run offline over a rendered signal - the reference a processor render through that
    // module is compared against.
    inline std::vector<float> processOffline(FX::ModuleType type, const FX::SlotValues& values,
                                             const std::vector<float>& input, int oversampling = 0)
    {
        auto module = FX::createModule(type, oversampling);
        module->prepare(kSr, kBlock);
        std::vector<float> l = input, r = input;
        for (size_t start = 0; start < l.size(); start += kBlock)
        {
            const int n = (int) std::min<size_t>(kBlock, l.size() - start);
            module->setParameters(values, {});
            module->process(l.data() + start, r.data() + start, n);
        }
        return l;
    }

    inline FX::SlotValues slotValues(DOOFAudioProcessor& p, int slot)
    {
        FX::SlotValues v {};
        for (int k = 0; k < FX::kNumSlotParams; ++k)
            v[(size_t) k] = raw(p, ParamIDs::fxSlotParam(slot, k));
        return v;
    }

    constexpr int kInsertA1 = 0;   // Insert A, slot 1
    constexpr int kInsertB1 = 6;   // Insert B, slot 1
    constexpr int kMaster1  = 12;  // Master, slot 1
}

// Phase7ProcessorTest — the FX section as the processor drives it: routing, the slot helpers the FX
// page uses, latency and tail reporting, and host blocks larger than announced.
class Phase7ProcessorTest : public juce::UnitTest
{
public:
    Phase7ProcessorTest() : juce::UnitTest("Phase7Processor") {}

    void runTest() override
    {
        using namespace Phase7Fixtures;

        beginTest("(a) Routing through an empty insert changes nothing, at any insert; Both doubles exactly");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            const auto dry = render(p, 0.5);

            for (int route : { 1, 2 })
            {
                set(p, ParamIDs::layerRoute(0), (float) route);
                expect(identical(dry.left, render(p, 0.5).left), "Route " + FX::routeChoices()[route]);
            }

            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::both);
            const auto both = render(p, 0.5);
            bool doubled = true;
            for (size_t i = 0; i < dry.left.size(); ++i)
                doubled = doubled && juce::exactlyEqual(both.left[i], 2.0f * dry.left[i]);
            expect(doubled, "Both is parallel at full level: exactly twice the dry signal");

            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::insertA);
            set(p, ParamIDs::fxInsertLevel(0), 0.5f);
            const auto half = render(p, 0.5);
            bool halved = true;
            for (size_t i = 0; i < dry.left.size(); ++i)
                halved = halved && juce::exactlyEqual(half.left[i], 0.5f * dry.left[i]);
            expect(halved, "Insert A's level scales it from the very first sample");
        }

        beginTest("(b) Each route reaches its own insert, and Both is the sum of the two");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            p.setFXSlotModule(kInsertA1, FX::ModuleType::filter);
            setControl(p, kInsertA1, 0, 1.0f);      // high pass
            setControl(p, kInsertA1, 1, 2000.0f);   // well above the sub

            const auto dry = render(p, 0.4);
            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::insertA);
            const auto viaA = render(p, 0.4);
            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::insertB);
            const auto viaB = render(p, 0.4);
            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::both);
            const auto viaBoth = render(p, 0.4);

            expect(identical(dry.left, viaB.left), "Insert B is empty");
            expectLessThan(amplitudeAt(viaA.left, 100.0, 0.05, 0.25), amplitudeAt(dry.left, 100.0, 0.05, 0.25) * 0.01,
                           "Insert A's high pass removes the sub");

            std::vector<float> sum(dry.left.size());
            for (size_t i = 0; i < sum.size(); ++i)
                sum[i] = viaA.left[i] + viaB.left[i];
            expectLessThan(worstDifference(sum, viaBoth.left), 1.0e-6f);
        }

        beginTest("(c) Picking a module loads its defaults, switched on, and drops the slot's old macro assignments");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            p.getMacroAssignments().assign(0, kInsertB1, 1, 0.5f);
            p.getMacroAssignments().assign(1, kMaster1, 0, 0.5f);

            p.setFXSlotModule(kInsertB1, FX::ModuleType::delay);
            const auto& info = FX::getInfo(FX::ModuleType::delay);

            expectEquals(juce::roundToInt(raw(p, ParamIDs::fxSlotType(kInsertB1))), (int) FX::ModuleType::delay);
            expectEquals(raw(p, ParamIDs::fxSlotOn(kInsertB1)), 1.0f);
            expectWithinAbsoluteError(raw(p, ParamIDs::fxSlotMix(kInsertB1)), info.defaultMix, 1.0e-6f);
            for (int k = 0; k < FX::kNumSlotParams; ++k)
                expectWithinAbsoluteError(raw(p, ParamIDs::fxSlotParam(kInsertB1, k)),
                                          FX::defaultNormalised(info.params[(size_t) k]), 1.0e-6f);

            expect(! p.getMacroAssignments().isAssigned(0, kInsertB1, 1), "The old module's assignment is gone");
            expect(p.getMacroAssignments().isAssigned(1, kMaster1, 0), "Other slots' assignments stay");

            // The host sees the controls in the module's own terms.
            auto* time = p.apvts.getParameter(ParamIDs::fxSlotParam(kInsertB1, 0));
            expectEquals(time->getCurrentValueAsText(), juce::String("250 ms"));
            expectWithinAbsoluteError(FX::toValue(info.params[0], time->getValueForText("1.5 s")), 1500.0f, 0.5f);
            auto* unused = p.apvts.getParameter(ParamIDs::fxSlotParam(kInsertA1, 5));
            expectEquals(unused->getCurrentValueAsText(), juce::String("-"), "An empty slot's controls read as unused");
        }

        beginTest("(d) Swapping two slots swaps all nine controls and the macro assignments");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            p.setFXSlotModule(kInsertA1, FX::ModuleType::filter);
            setControl(p, kInsertA1, 1, 777.0f);
            set(p, ParamIDs::fxSlotMix(kInsertA1), 0.4f);
            set(p, ParamIDs::fxSlotOn(kInsertA1), 0.0f);
            p.getMacroAssignments().assign(2, kInsertA1, 1, -0.3f);

            p.setFXSlotModule(kMaster1 + 3, FX::ModuleType::reverb);
            p.getMacroAssignments().assign(0, kMaster1 + 3, 0, 0.6f);

            const auto filterValues = slotValues(p, kInsertA1);
            const auto reverbValues = slotValues(p, kMaster1 + 3);

            p.swapFXSlots(kInsertA1, kMaster1 + 3);

            expectEquals(juce::roundToInt(raw(p, ParamIDs::fxSlotType(kInsertA1))), (int) FX::ModuleType::reverb);
            expectEquals(juce::roundToInt(raw(p, ParamIDs::fxSlotType(kMaster1 + 3))), (int) FX::ModuleType::filter);
            expectWithinAbsoluteError(raw(p, ParamIDs::fxSlotMix(kMaster1 + 3)), 0.4f, 1.0e-6f);
            expectEquals(raw(p, ParamIDs::fxSlotOn(kMaster1 + 3)), 0.0f);
            expectEquals(raw(p, ParamIDs::fxSlotOn(kInsertA1)), 1.0f);
            for (int k = 0; k < FX::kNumSlotParams; ++k)
            {
                expectWithinAbsoluteError(raw(p, ParamIDs::fxSlotParam(kMaster1 + 3, k)), filterValues[(size_t) k], 1.0e-6f);
                expectWithinAbsoluteError(raw(p, ParamIDs::fxSlotParam(kInsertA1, k)), reverbValues[(size_t) k], 1.0e-6f);
            }

            expect(p.getMacroAssignments().isAssigned(2, kMaster1 + 3, 1));
            expect(p.getMacroAssignments().isAssigned(0, kInsertA1, 0));
            expect(! p.getMacroAssignments().isAssigned(2, kInsertA1, 1));
        }

        beginTest("(e) The host is told the FX latency and tail, and both follow the slots");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            p.prepareToPlay(kSr, kBlock);
            expectEquals(p.getLatencySamples(), 0, "No FX, no latency");
            expectEquals(p.getTailLengthSeconds(), 0.0);

            p.setFXSlotModule(kInsertA1, FX::ModuleType::clip);
            set(p, ParamIDs::fxOversampling, 1.0f); // 2x
            p.prepareToPlay(kSr, kBlock);
            const int oneAt2x = FX::oversamplingLatency(1, kBlock);
            expectEquals(p.getLatencySamples(), oneAt2x);

            // While running: offered on the poll, swapped in by the next block, reported on the next poll.
            set(p, ParamIDs::fxOversampling, 2.0f); // 4x
            p.updateFXModules();
            juce::AudioBuffer<float> buffer(2, kBlock);
            juce::MidiBuffer midi;
            p.processBlock(buffer, midi);
            p.updateFXModules();
            expectEquals(p.getLatencySamples(), FX::oversamplingLatency(2, kBlock));

            p.setFXSlotModule(kMaster1, FX::ModuleType::reverb);
            setControl(p, kMaster1, 0, 2.0f);
            setControl(p, kMaster1, 1, 50.0f);
            p.setFXSlotModule(kInsertB1, FX::ModuleType::delay);
            setControl(p, kInsertB1, 0, 100.0f);
            setControl(p, kInsertB1, 1, 50.0f);
            p.updateFXModules();
            const double delayTail = 0.1 * (1.0 + std::log(0.001) / std::log(0.5));
            expectWithinAbsoluteError(p.getTailLengthSeconds(), delayTail + 2.05, 1.0e-3);
        }

        beginTest("(f) A host block bigger than prepareToPlay announced renders exactly as if it had been announced");
        {
            auto renderWith = [](int prepared)
            {
                DOOFAudioProcessor p;
                Phase9Compat::withoutLimiter(p);
                set(p, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
                set(p, ParamIDs::layerRoute(1), (float) (int) FX::Route::insertA);
                p.setFXSlotModule(kInsertA1, FX::ModuleType::filter);
                p.setFXSlotModule(kMaster1, FX::ModuleType::compressor);
                p.prepareToPlay(kSr, prepared);

                std::vector<float> out;
                for (int start = 0; start < 6000; start += 1000)
                {
                    juce::AudioBuffer<float> buffer(2, 1000);
                    juce::MidiBuffer midi;
                    if (start == 0)
                        midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 700); // lands in a later chunk
                    if (start == 2000)
                        midi.addEvent(juce::MidiMessage::noteOn(1, 64, (juce::uint8) 100), 131);
                    p.processBlock(buffer, midi);
                    out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + 1000);
                }
                return out;
            };

            const auto announced = renderWith(1000);
            const auto chunked = renderWith(128);
            expect(identical(announced, chunked), "Chunked rendering must not change a sample");
            expect(Phase7Fixtures::toDb(*std::max_element(announced.begin(), announced.end())) > -40.0, "...and must not be silent");
        }
    }
};

static Phase7ProcessorTest phase7ProcessorTest;

// Phase7StateTest — state version 5: the FX section and the macro assignments survive a save and
// reload exactly, and an older preset loads with an empty FX section.
class Phase7StateTest : public juce::UnitTest
{
public:
    Phase7StateTest() : juce::UnitTest("Phase7State") {}

    void runTest() override
    {
        using namespace Phase7Fixtures;

        auto configure = [](DOOFAudioProcessor& p)
        {
            set(p, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::both);
            set(p, ParamIDs::layerRoute(1), (float) (int) FX::Route::insertB);
            p.setFXSlotModule(kInsertA1 + 2, FX::ModuleType::tube);
            setControl(p, kInsertA1 + 2, 0, 20.0f);
            p.setFXSlotModule(kInsertB1, FX::ModuleType::eq);
            setControl(p, kInsertB1, 2, 9.0f);
            p.setFXSlotModule(kMaster1 + 5, FX::ModuleType::reverb);
            set(p, ParamIDs::fxSlotMix(kMaster1 + 5), 0.2f);
            set(p, ParamIDs::fxInsertLevel(1), 0.7f);
            set(p, ParamIDs::fxOversampling, 2.0f);
            set(p, ParamIDs::fxMacro(1), 0.4f);
            p.getMacroAssignments().assign(1, kInsertA1 + 2, 0, -0.5f);
            p.getMacroAssignments().assign(3, kMaster1 + 5, FX::kMixTarget, 0.25f);
        };

        beginTest("(a) Round trip: every FX setting and assignment restores, and the render null-matches");
        {
            DOOFAudioProcessor p;
            configure(p);
            const auto before = render(p, 0.6);

            juce::MemoryBlock saved;
            p.getStateInformation(saved);

            // Change everything, then load.
            set(p, ParamIDs::layerRoute(0), 0.0f);
            p.setFXSlotModule(kInsertA1 + 2, FX::ModuleType::none);
            p.setFXSlotModule(kInsertB1, FX::ModuleType::delay);
            set(p, ParamIDs::fxOversampling, 0.0f);
            p.getMacroAssignments().clear();

            p.setStateInformation(saved.getData(), (int) saved.getSize());
            expectEquals(juce::roundToInt(raw(p, ParamIDs::fxSlotType(kInsertA1 + 2))), (int) FX::ModuleType::tube);
            expectEquals(juce::roundToInt(raw(p, ParamIDs::layerRoute(0))), (int) FX::Route::both);
            expectWithinAbsoluteError(p.getMacroAssignments().getDepth(1, kInsertA1 + 2, 0), -0.5f, 1.0e-6f);
            expectWithinAbsoluteError(p.getMacroAssignments().getDepth(3, kMaster1 + 5, FX::kMixTarget), 0.25f, 1.0e-6f);

            const auto after = render(p, 0.6);
            expect(identical(before.left, after.left) && identical(before.right, after.right), "Reloaded render differs");
        }

        beginTest("(b) A version 4 preset loads with an empty FX section, every layer Dry, and no assignments");
        {
            DOOFAudioProcessor pristine;
            Phase9Compat::limiterOff(pristine);   // Phase 6 had no limiter
            const auto expected = render(pristine, 0.4);

            juce::MemoryBlock blob;
            pristine.getStateInformation(blob);
            auto xml = juce::AudioProcessor::getXmlFromBinary(blob.getData(), (int) blob.getSize());
            auto tree = juce::ValueTree::fromXml(*xml);

            // What Phase 6 wrote: version 4, no MACROS, and no FX parameters at all.
            tree.setProperty("version", 4, nullptr);
            tree.removeChild(tree.getChildWithName("MACROS"), nullptr);
            auto params = tree.getChildWithName(pristine.apvts.state.getType());
            for (int i = params.getNumChildren(); --i >= 0;)
            {
                const auto id = params.getChild(i).getProperty("id").toString();
                if (id.startsWith("fx.") || id.endsWith(".route"))
                    params.removeChild(i, nullptr);
            }
            Phase9Compat::stripLimiter(params);
            juce::MemoryBlock old;
            juce::AudioProcessor::copyXmlToBinary(*tree.createXml(), old);

            DOOFAudioProcessor p;
            configure(p);
            p.setStateInformation(old.getData(), (int) old.getSize());

            for (int slot = 0; slot < FX::kNumSlots; ++slot)
                expectEquals(juce::roundToInt(raw(p, ParamIDs::fxSlotType(slot))), (int) FX::ModuleType::none);
            for (int layer = 0; layer < 5; ++layer)
                expectEquals(juce::roundToInt(raw(p, ParamIDs::layerRoute(layer))), (int) FX::Route::dry);
            expectEquals((int) p.getMacroAssignments().getSnapshot()->assignments.size(), 0);
            expectEquals(juce::roundToInt(raw(p, ParamIDs::fxOversampling)), 1, "Oversampling back at its 2x default");

            const auto loaded = render(p, 0.4);
            expect(identical(expected.left, loaded.left), "Sounds exactly as Phase 6 did");
        }
    }
};

static Phase7StateTest phase7StateTest;


// Phase7EditorTest — the FX page and the page tabs, driven the way a person would through the
// real editor.
class Phase7EditorTest : public juce::UnitTest
{
public:
    Phase7EditorTest() : juce::UnitTest("Phase7Editor") {}

    // findChildWithID only looks one level down; the assignment rows sit inside a viewport.
    static juce::Component* findDeep(juce::Component& root, const juce::String& id)
    {
        if (root.getComponentID() == id)
            return &root;
        for (auto* child : root.getChildren())
            if (auto* found = findDeep(*child, id))
                return found;
        return nullptr;
    }

    template <typename T>
    static T* find(juce::Component& root, const juce::String& id) { return dynamic_cast<T*>(findDeep(root, id)); }

    // The canvas and the layer strips carry no IDs; they are the editor's only children of their type.
    template <typename T>
    static T* firstOfType(juce::Component& root)
    {
        for (auto* child : root.getChildren())
            if (auto* typed = dynamic_cast<T*>(child))
                return typed;
        return nullptr;
    }

    struct Rig
    {
        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> owned { processor.createEditor() };
        DOOFAudioProcessorEditor& editor { *dynamic_cast<DOOFAudioProcessorEditor*>(owned.get()) };
        FXPage& page { *dynamic_cast<FXPage*>(editor.findChildWithID(FXPage::pageID)) };
    };

    static void pump(int ms) { juce::MessageManager::getInstance()->runDispatchLoopUntil(ms); }

    void runTest() override
    {
        using namespace Phase7Fixtures;

        beginTest("(a) The FX tab swaps the whole editing area for the FX page and back, and the poll leaves it alone");
        {
            Rig r;
            auto* canvas = firstOfType<EnvelopeCanvas>(r.editor);
            auto* strip  = firstOfType<LayerStrip>(r.editor);
            auto* fxTab  = find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::fxTabID);
            auto* edit   = find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::editTabID);
            expect(canvas != nullptr && strip != nullptr && fxTab != nullptr && edit != nullptr);
            if (canvas == nullptr || strip == nullptr || fxTab == nullptr || edit == nullptr)
                return;

            expect(canvas->isVisible() && ! r.page.isVisible(), "Opens on the Edit page");

            fxTab->onClick();
            expect(r.page.isVisible() && ! canvas->isVisible() && ! strip->isVisible());
            expect(r.editor.getPage() == DOOFAudioProcessorEditor::Page::fx && fxTab->getToggleState());

            // Layer 1 becomes a Click while the FX page shows: the poll must not paint the click panel
            // over it - and the Edit page must come back showing the click panel, not the canvas.
            set(r.processor, ParamIDs::layerType(0), (float) (int) ParamIDs::LayerType::click);
            pump(120);
            auto* clickPanel = r.editor.findChildWithID(ClickPanel::panelID);
            expect(! clickPanel->isVisible() && ! canvas->isVisible(), "Nothing from the Edit page shows through");

            edit->onClick();
            expect(! r.page.isVisible() && strip->isVisible());
            expect(clickPanel->isVisible() && ! canvas->isVisible(), "Back on Edit, the panel matches the layer's new type");

            // And with nothing changed in between, the panel still comes back.
            fxTab->onClick();
            expect(! clickPanel->isVisible());
            edit->onClick();
            expect(clickPanel->isVisible(), "A round trip with no type change restores the panel");
        }

        beginTest("(b) Each layer's route box follows its parameter both ways, and so does oversampling");
        {
            Rig r;
            auto* route3 = find<juce::ComboBox>(r.page, FXPage::routeID(2));
            auto* oversampling = find<juce::ComboBox>(r.page, FXPage::oversamplingID);
            expect(route3 != nullptr && oversampling != nullptr);
            if (route3 == nullptr || oversampling == nullptr)
                return;

            expectEquals(route3->getText(), juce::String("Dry"));
            route3->setSelectedId((int) FX::Route::both + 1, juce::sendNotificationSync);
            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::layerRoute(2))), (int) FX::Route::both);

            set(r.processor, ParamIDs::layerRoute(2), (float) (int) FX::Route::insertB);
            pump(50);
            expectEquals(route3->getText(), juce::String("Insert B"));

            expectEquals(oversampling->getText(), juce::String("2x"));
            oversampling->setSelectedId(4, juce::sendNotificationSync);
            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::fxOversampling)), 3);
        }

        beginTest("(c) Picking a module loads its defaults, names its tile, and shows only its controls, in its units");
        {
            Rig r;
            r.page.selectSlot(7); // Insert B, slot 2
            auto* typeBox = find<juce::ComboBox>(r.page, FXPage::slotTypeID);
            typeBox->setSelectedId((int) FX::ModuleType::filter + 1, juce::sendNotificationSync);

            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::fxSlotType(7))), (int) FX::ModuleType::filter);
            expect(r.page.getTileType(7) == FX::ModuleType::filter, "The tile names the module");

            auto* cutoff = find<juce::Slider>(r.page, FXPage::slotParamID(1));
            auto* fifth  = find<juce::Slider>(r.page, FXPage::slotParamID(4));
            expect(cutoff->isVisible() && ! fifth->isVisible(), "Filter uses four controls");
            expectEquals(cutoff->getTextFromValue(cutoff->getValue()), juce::String("2.00 kHz"));

            // The knob drives this slot...
            cutoff->setValue(FX::toNormalised(FX::getInfo(FX::ModuleType::filter).params[1], 500.0f), juce::sendNotificationSync);
            expectWithinAbsoluteError(FX::toValue(FX::getInfo(FX::ModuleType::filter).params[1], raw(r.processor, ParamIDs::fxSlotParam(7, 1))),
                                      500.0f, 1.0f);

            // ...and, once another slot is selected, that one instead - leaving this one alone.
            r.page.selectSlot(0);
            const float before = raw(r.processor, ParamIDs::fxSlotParam(7, 1));
            cutoff->setValue(0.1, juce::sendNotificationSync);
            expectEquals(raw(r.processor, ParamIDs::fxSlotParam(7, 1)), before);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::fxSlotParam(0, 1)), 0.1f, 1.0e-6f);
        }

        beginTest("(d) A type changed by the host is followed: the editor re-labels, the tile renames");
        {
            Rig r;
            r.page.selectSlot(12);
            set(r.processor, ParamIDs::fxSlotType(12), (float) (int) FX::ModuleType::delay);
            r.page.refresh();

            auto* typeBox = find<juce::ComboBox>(r.page, FXPage::slotTypeID);
            expectEquals(typeBox->getText(), juce::String("Delay"));
            expect(find<juce::Slider>(r.page, FXPage::slotParamID(5))->isVisible(), "Delay uses all six");
            expect(r.page.getTileType(12) == FX::ModuleType::delay);
        }

        beginTest("(e) Dropping one tile on another swaps the two slots, assignments included");
        {
            Rig r;
            r.processor.setFXSlotModule(0, FX::ModuleType::drive);
            r.processor.getMacroAssignments().assign(0, 0, 0, 0.4f);
            r.page.refresh();

            auto* target = dynamic_cast<juce::DragAndDropTarget*>(find<juce::Component>(r.page, FXPage::slotTileID(15)));
            auto* source = find<juce::Component>(r.page, FXPage::slotTileID(0));
            expect(target != nullptr && source != nullptr);
            if (target == nullptr || source == nullptr)
                return;

            const juce::DragAndDropTarget::SourceDetails drop { "fxslot:0", source, {} };
            expect(target->isInterestedInDragSource(drop));
            target->itemDropped(drop);

            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::fxSlotType(15))), (int) FX::ModuleType::drive);
            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::fxSlotType(0))), (int) FX::ModuleType::none);
            expect(r.processor.getMacroAssignments().isAssigned(0, 15, 0));
            expectEquals(r.page.getSelectedSlot(), 15, "The dropped module is selected");

            // Something that is not a slot tile is not accepted.
            expect(! target->isInterestedInDragSource({ "somethingElse", source, {} }));
        }

        beginTest("(f) Assigning from a knob sweeps to the far end; the list shows it, edits its depth, and removes it");
        {
            Rig r;
            r.processor.setFXSlotModule(3, FX::ModuleType::filter); // cutoff defaults to 2 kHz, two-thirds up
            r.page.selectSlot(3);
            r.page.assignToMacro(1, 1);

            auto& model = r.processor.getMacroAssignments();
            const float base = FX::defaultNormalised(FX::getInfo(FX::ModuleType::filter).params[1]);
            expectWithinAbsoluteError(model.getDepth(1, 3, 1), -base, 1.0e-6f, "Above halfway, so it sweeps down to the bottom");
            expectEquals(r.page.getSelectedMacro(), 1);
            expectEquals(find<juce::TextButton>(r.page, FXPage::macroSelectID(1))->getButtonText(), juce::String("Macro 2 (1)"));

            auto* row = find<juce::Component>(r.page, "fxAssignRow0");
            expect(row != nullptr, "The list shows the assignment");
            if (row == nullptr)
                return;

            find<juce::Slider>(*row, "depth")->setValue(25.0, juce::sendNotificationSync);
            expectWithinAbsoluteError(model.getDepth(1, 3, 1), 0.25f, 1.0e-6f);

            // The mix is assignable too, and the editor marks what each macro drives.
            r.page.assignToMacro(1, FX::kMixTarget);
            expect(model.isAssigned(1, 3, FX::kMixTarget));

            // A second assignment rebuilds the list, so the first row is a new component: find it again.
            row = find<juce::Component>(r.page, "fxAssignRow0");
            expect(row != nullptr && find<juce::Component>(r.page, "fxAssignRow1") != nullptr, "Two rows now");
            if (row == nullptr)
                return;

            find<juce::Button>(*row, "remove")->onClick();
            r.page.refresh();
            expect(! model.isAssigned(1, 3, 1));
            expect(find<juce::Component>(r.page, "fxAssignRow1") == nullptr, "One row left");

            r.page.removeFromMacro(1, FX::kMixTarget);
            expectEquals((int) model.getAssignments(1).size(), 0);
        }
    }
};

static Phase7EditorTest phase7EditorTest;


// Phase7VerifyTest — §6's Phase 7 verify list, end to end through the real processor:
//   - every module: bypass is a bit-identical null; engaged, the response matches spec
//   - route only layer 2 to Insert A and solo it: only layer 2, processed, is present
//   - assign a macro to a cutoff and sweep it: the cutoff tracks
//   - oversampled vs not, by FFT: less aliasing oversampled
//   - automate parameters fast: no zipper noise
// The signal is a Sub layer held at a steady pitch and level, so responses can be read at a
// frequency rather than off a kick's sweep.
class Phase7VerifyTest : public juce::UnitTest
{
public:
    Phase7VerifyTest() : juce::UnitTest("Phase7Verify") {}

    void runTest() override
    {
        testBypassNulls();
        testEngagedResponses();
        testRoutedSolo();
        testMacroSweep();
        testOversampling();
        testFastAutomation();
    }

private:
    // Layer 1 at a steady tone, routed through Insert A.
    static void toneThroughInsertA(DOOFAudioProcessor& p, double hz)
    {
        Phase7Fixtures::steadyTone(p, 0, hz);
        Phase7Fixtures::set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::insertA);
    }

    // The tone's amplitude at hz with the given module in Insert A against the same render with the
    // slot empty, in dB.
    static double insertGainDb(DOOFAudioProcessor& p, double hz)
    {
        using namespace Phase7Fixtures;
        const auto withModule = render(p, 0.6);
        const int type = juce::roundToInt(raw(p, ParamIDs::fxSlotType(kInsertA1)));
        set(p, ParamIDs::fxSlotType(kInsertA1), 0.0f);
        const auto without = render(p, 0.6);
        set(p, ParamIDs::fxSlotType(kInsertA1), (float) type);
        return toDb(amplitudeAt(withModule.left, hz, 0.2, 0.6) / amplitudeAt(without.left, hz, 0.2, 0.6));
    }

    void testBypassNulls()
    {
        beginTest("Every module, bypassed in the processor, is a bit-identical null - and exactly one latency late when oversampled");
        using namespace Phase7Fixtures;

        for (int os : { 0, 2 })
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            set(p, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
            set(p, ParamIDs::layerRoute(0), (float) (int) FX::Route::insertA);
            set(p, ParamIDs::layerRoute(1), (float) (int) FX::Route::both);
            set(p, ParamIDs::fxOversampling, (float) os);
            const auto reference = render(p, 0.3);

            for (int t = 1; t < FX::kNumModuleTypes; ++t)
            {
                const auto type = (FX::ModuleType) t;
                p.setFXSlotModule(kInsertA1 + 2, type);
                set(p, ParamIDs::fxSlotOn(kInsertA1 + 2), 0.0f);
                const auto bypassed = render(p, 0.3);

                const int latency = p.getLatencySamples();
                const bool oversampled = os > 0 && FX::getInfo(type).oversampled;
                expectEquals(latency, oversampled ? FX::oversamplingLatency(os, kBlock) : 0);
                expect(identical(reference.left, bypassed.left, (size_t) latency)
                       && identical(reference.right, bypassed.right, (size_t) latency),
                       juce::String(FX::getInfo(type).name) + (os > 0 ? " at 4x" : " at Off") + ": not a null");
            }
        }
    }

    void testEngagedResponses()
    {
        beginTest("Engaged, each module measures to spec: the filter is -3 dB at its cutoff, the bit crusher's steps show in the waveform");
        using namespace Phase7Fixtures;

        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            toneThroughInsertA(p, 1000.0);
            p.setFXSlotModule(kInsertA1, FX::ModuleType::filter);
            setControl(p, kInsertA1, 1, 1000.0f);
            expectWithinAbsoluteError(insertGainDb(p, 1000.0), -3.01, 0.05, "Low pass at its cutoff");
            setControl(p, kInsertA1, 3, 1.0f); // 24 dB
            expectWithinAbsoluteError(insertGainDb(p, 1000.0), -3.01, 0.05, "24 dB low pass at its cutoff");
        }

        {
            // The output stage's DC blocker tilts each held step very slightly, so the steps are read
            // from sample-to-sample differences: every one is a whole number of quantisation steps,
            // give or take the blocker's drift (at most 0.15% of full scale per sample).
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            steadyTone(p, 0, 220.0);
            set(p, ParamIDs::subGain, 1.0f);
            p.setFXSlotModule(kMaster1, FX::ModuleType::bitCrusher);
            setControl(p, kMaster1, 0, 3.0f);
            const auto out = render(p, 0.3);

            const float step = 0.25f; // 3 bits
            int jumps = 0;
            bool onGrid = true;
            for (size_t i = (size_t) (0.05 * kSr); i < out.left.size(); ++i)
            {
                const float delta = out.left[i] - out.left[i - 1];
                const float steps = std::round(delta / step);
                onGrid = onGrid && std::abs(delta - steps * step) < 0.002f;
                jumps += steps != 0.0f ? 1 : 0;
            }
            expect(onGrid, "A sample-to-sample change off the 3-bit grid");
            expectGreaterThan(jumps, 200, "The steps should actually be there");
        }

        // Every module, engaged at its defaults on the tone, changes it and stays finite.
        for (int t = 1; t < FX::kNumModuleTypes; ++t)
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            toneThroughInsertA(p, 220.0);
            const auto dry = render(p, 0.3);
            p.setFXSlotModule(kInsertA1, (FX::ModuleType) t);
            if ((FX::ModuleType) t == FX::ModuleType::eq)
                setControl(p, kInsertA1, 2, 6.0f); // a flat EQ is, correctly, an identity
            const auto wet = render(p, 0.3);

            bool finite = true;
            for (float v : wet.left)
                finite = finite && std::isfinite(v);
            expect(finite, juce::String(FX::getInfo((FX::ModuleType) t).name) + " produced a non-finite sample");
            expectGreaterThan(worstDifference(dry.left, wet.left), 1.0e-3f,
                              juce::String(FX::getInfo((FX::ModuleType) t).name) + " changed nothing");
        }
    }

    void testRoutedSolo()
    {
        beginTest("Route only layer 2 to Insert A and solo it: only layer 2's processed signal is present");
        using namespace Phase7Fixtures;

        DOOFAudioProcessor p;
        Phase9Compat::withoutLimiter(p);
        set(p, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
        set(p, ParamIDs::layerClickType(1), (float) (int) ParamIDs::ClickType::noise);
        set(p, ParamIDs::layerSolo(1), 1.0f);

        // Reference: layer 2 alone, unprocessed, then run through the same filter offline. The filter
        // is linear and time-invariant, so it commutes with the output stage's gain and DC blocker.
        const auto layer2Dry = render(p, 0.3);

        set(p, ParamIDs::layerRoute(1), (float) (int) FX::Route::insertA);
        p.setFXSlotModule(kInsertA1, FX::ModuleType::filter);
        setControl(p, kInsertA1, 1, 800.0f);
        const auto routed = render(p, 0.3);
        const auto expected = processOffline(FX::ModuleType::filter, slotValues(p, kInsertA1), layer2Dry.left);

        expectLessThan(worstDifference(expected, routed.left), 1.0e-5f);
        expectGreaterThan(worstDifference(layer2Dry.left, routed.left), 0.05f, "...and it is processed");

        // Unsoloed, layer 1 (Dry) adds back in, unprocessed.
        set(p, ParamIDs::layerSolo(1), 0.0f);
        const auto both = render(p, 0.3);
        set(p, ParamIDs::layerSolo(0), 1.0f);
        const auto layer1 = render(p, 0.3);
        std::vector<float> sum(both.left.size());
        for (size_t i = 0; i < sum.size(); ++i)
            sum[i] = layer1.left[i] + expected[i];
        expectLessThan(worstDifference(sum, both.left), 1.0e-5f);
    }

    void testMacroSweep()
    {
        beginTest("A macro assigned to a cutoff and swept: the cutoff tracks, measured at a fixed tone");
        using namespace Phase7Fixtures;

        DOOFAudioProcessor p;
        Phase9Compat::withoutLimiter(p);
        toneThroughInsertA(p, 2000.0);
        p.setFXSlotModule(kInsertA1, FX::ModuleType::filter);
        set(p, ParamIDs::fxSlotParam(kInsertA1, 1), 0.0f); // the base cutoff at its 20 Hz bottom
        p.getMacroAssignments().assign(0, kInsertA1, 1, 1.0f);

        const auto& cutoffSpec = FX::getInfo(FX::ModuleType::filter).params[1];
        for (float target : { 1000.0f, 2000.0f, 5000.0f })
        {
            const float macro = FX::toNormalised(cutoffSpec, target);
            set(p, ParamIDs::fxMacro(0), macro);

            // The bilinear transform's warping, so the expectation is the filter's exact digital response.
            const double ratio = std::tan(juce::MathConstants<double>::pi * 2000.0 / kSr)
                               / std::tan(juce::MathConstants<double>::pi * target / kSr);
            const double expectedDb = -10.0 * std::log10(1.0 + std::pow(ratio, 4.0));

            const double measured = insertGainDb(p, 2000.0);
            expectWithinAbsoluteError(measured, expectedDb, 0.05,
                                      "Macro " + juce::String(macro, 3) + " should put the cutoff at " + juce::String(target) + " Hz");
            expectWithinAbsoluteError(p.getFXEngine().getEffectiveValue(kInsertA1, 1), macro, 1.0e-6f);
        }
    }

    // Off-harmonic power against the total, in dB (the FX unit tests' measure).
    static double aliasDb(const std::vector<float>& x, double hz)
    {
        constexpr int order = 15, size = 1 << order;
        juce::dsp::FFT fft(order);
        std::vector<float> data((size_t) size * 2, 0.0f);
        const size_t start = x.size() - (size_t) size;
        for (int i = 0; i < size; ++i)
        {
            const double t = juce::MathConstants<double>::twoPi * i / (size - 1);
            data[(size_t) i] = x[start + (size_t) i]
                             * (float) (0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2.0 * t) - 0.01168 * std::cos(3.0 * t));
        }
        fft.performFrequencyOnlyForwardTransform(data.data());

        double harmonic = 0.0, alias = 0.0;
        for (int bin = 2; bin < size / 2; ++bin)
        {
            const double freq = bin * Phase7Fixtures::kSr / size;
            const double nearest = std::round(freq / hz) * hz;
            const double power = (double) data[(size_t) bin] * data[(size_t) bin];
            (std::abs(freq - nearest) < 6.0 * Phase7Fixtures::kSr / size ? harmonic : alias) += power;
        }
        return 10.0 * std::log10(alias / (harmonic + alias));
    }

    void testOversampling()
    {
        beginTest("Distortion oversampled vs not, by FFT through the processor: less aliasing oversampled");
        using namespace Phase7Fixtures;

        auto measure = [](int os)
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            toneThroughInsertA(p, 3123.0);
            p.setFXSlotModule(kInsertA1, FX::ModuleType::clip);
            setControl(p, kInsertA1, 0, 30.0f);
            setControl(p, kInsertA1, 2, 0.0f);
            set(p, ParamIDs::fxOversampling, (float) os);
            return aliasDb(render(p, 1.0).left, 3123.0);
        };

        const double off = measure(0), four = measure(2);
        logMessage("Hard clip on a 3123 Hz tone, alias power: Off " + juce::String(off, 1) + " dB, 4x " + juce::String(four, 1) + " dB");
        expectLessThan(four, off - 15.0);
    }

    void testFastAutomation()
    {
        beginTest("Automating a module's output, an insert level and a macro every block: no zipper noise");
        using namespace Phase7Fixtures;

        DOOFAudioProcessor p;
        Phase9Compat::withoutLimiter(p);
        toneThroughInsertA(p, 100.0);
        p.setFXSlotModule(kInsertA1, FX::ModuleType::clip);
        setControl(p, kInsertA1, 0, 0.0f);
        setControl(p, kInsertA1, 2, 100.0f);
        p.getMacroAssignments().assign(0, kInsertA1, FX::kMixTarget, -1.0f);

        const auto& outputSpec = FX::getInfo(FX::ModuleType::clip).params[4];
        const auto out = render(p, 1.0, 64, [&](int block)
        {
            const bool up = (block % 2) == 0;
            set(p, ParamIDs::fxSlotParam(kInsertA1, 4), FX::toNormalised(outputSpec, up ? 6.0f : -12.0f));
            set(p, ParamIDs::fxInsertLevel(0), up ? 1.0f : 0.2f);
            set(p, ParamIDs::fxMacro(0), up ? 0.0f : 0.8f);
        });

        // A 100 Hz tone at this level moves at most ~0.03 a sample; an unsmoothed step in any of
        // the three would jump by an order of magnitude more.
        float worst = 0.0f;
        for (size_t i = (size_t) (0.1 * kSr); i < out.left.size(); ++i)
            worst = std::max(worst, std::abs(out.left[i] - out.left[i - 1]));
        expectLessThan(worst, 0.04f);
    }
};

static Phase7VerifyTest phase7VerifyTest;

// ── Phase 8: the Output EQ and the analyzer, through the real processor ──────

namespace Phase8Fixtures
{
    using namespace Phase7Fixtures;

    // A band by real values: type, frequency in Hz, gain in dB, Q.
    inline void setBand(DOOFAudioProcessor& p, int band, OutputEQ::BandType type, float hz, float gainDb, float q = 1.0f)
    {
        set(p, ParamIDs::eqBandType(band), (float) (int) type);
        set(p, ParamIDs::eqBandFreq(band), hz);
        set(p, ParamIDs::eqBandGain(band), gainDb);
        set(p, ParamIDs::eqBandQ(band), q);
    }

    inline void setBandCount(DOOFAudioProcessor& p, int count)
    {
        set(p, ParamIDs::eqBands, (float) OutputEQ::bandCountChoices().indexOf(juce::String(count)));
    }

    // What the analyzer tap carried during a render.
    struct TapRender
    {
        std::vector<float> inL, inR, outL, outR;
        std::vector<std::int64_t> hits;
    };

    // Renders like Phase7Fixtures::render with the tap switched on, reading it after every block as
    // the EQ page would. Notes at the given absolute positions; blocks of `block`, prepared at
    // `prepared` (smaller, to force chunking).
    inline TapRender renderTapped(DOOFAudioProcessor& p, int totalSamples, const std::vector<int>& notes,
                                  int block = kBlock, int prepared = kBlock, Render* output = nullptr)
    {
        p.prepareToPlay(kSr, prepared);
        auto& tap = p.getAnalyzerTap();
        tap.setActive(true);

        TapRender carried;
        std::vector<float> scratch[AnalyzerTap::kNumChannels];
        float* destinations[AnalyzerTap::kNumChannels];
        for (int c = 0; c < AnalyzerTap::kNumChannels; ++c)
        {
            scratch[c].resize((size_t) AnalyzerTap::kCapacity);
            destinations[c] = scratch[c].data();
        }

        for (int start = 0; start < totalSamples; start += block)
        {
            const int n = juce::jmin(block, totalSamples - start);
            juce::AudioBuffer<float> buffer(2, n);
            juce::MidiBuffer midi;
            for (const int note : notes)
                if (note >= start && note < start + n)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), note - start);
            p.processBlock(buffer, midi);

            if (output != nullptr)
            {
                output->left.insert(output->left.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + n);
                output->right.insert(output->right.end(), buffer.getReadPointer(1), buffer.getReadPointer(1) + n);
            }

            const int count = tap.read(destinations, AnalyzerTap::kCapacity);
            carried.inL.insert(carried.inL.end(), scratch[0].begin(), scratch[0].begin() + count);
            carried.inR.insert(carried.inR.end(), scratch[1].begin(), scratch[1].begin() + count);
            carried.outL.insert(carried.outL.end(), scratch[2].begin(), scratch[2].begin() + count);
            carried.outR.insert(carried.outR.end(), scratch[3].begin(), scratch[3].begin() + count);

            std::int64_t hit = 0;
            while (tap.popHit(hit))
                carried.hits.push_back(hit);
        }

        tap.setActive(false);
        return carried;
    }
}

// Phase8ProcessorTest — the Output EQ and the analyzer tap as the processor runs them: the
// parameters, bit-identity when flat, the response, the band count, and what the tap carries.
class Phase8ProcessorTest : public juce::UnitTest
{
public:
    Phase8ProcessorTest() : juce::UnitTest("Phase8Processor") {}

    void runTest() override
    {
        using namespace Phase8Fixtures;
        using OutputEQ::BandType;

        beginTest("(a) The Output EQ's parameters: every band's starting point, the ranges, the text, and the band count kept out of automation");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            expectEquals(raw(p, ParamIDs::eqOn), 1.0f);
            expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBands)), 1, "A new patch starts at 4 bands");

            for (int band = 0; band < OutputEQ::kMaxBands; ++band)
            {
                const auto defaults = OutputEQ::defaultBand(band);
                expectEquals(raw(p, ParamIDs::eqBandOn(band)), 1.0f);
                expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBandType(band))), (int) defaults.type);
                expectWithinAbsoluteError(raw(p, ParamIDs::eqBandFreq(band)), (float) defaults.frequency, 1.0e-3f);
                expect(juce::exactlyEqual(raw(p, ParamIDs::eqBandGain(band)), 0.0f), "Every band starts at exactly 0 dB");
                expectWithinAbsoluteError(raw(p, ParamIDs::eqBandQ(band)), (float) defaults.q, 1.0e-6f);
                expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBandSlope(band))), (int) OutputEQ::Slope::db24);
            }

            const auto* bands = p.apvts.getParameter(ParamIDs::eqBands);
            expect(! bands->isAutomatable(), "The band count is saved with the patch but not automatable");
            expect(p.apvts.getParameter(ParamIDs::eqBandFreq(0))->isAutomatable());
            expect(p.apvts.getParameter(ParamIDs::eqOn)->isAutomatable());

            auto* freq = p.apvts.getParameter(ParamIDs::eqBandFreq(2));
            expectEquals(freq->getName(100), juce::String("Output EQ Band 3 Freq"));
            expectEquals(freq->getCurrentValueAsText(), juce::String("8.00 kHz"));
            expectWithinAbsoluteError(freq->convertFrom0to1(0.0f), 20.0f, 1.0e-3f);
            expectWithinAbsoluteError(freq->convertFrom0to1(1.0f), 20000.0f, 0.5f);
            expectWithinAbsoluteError(freq->convertFrom0to1(0.5f), std::sqrt(20.0f * 20000.0f), 0.05f,
                                      "Equal travel per octave: halfway is the geometric middle");
            expectWithinAbsoluteError(freq->convertFrom0to1(freq->getValueForText("2.5 kHz")), 2500.0f, 0.1f);

            auto* gain = p.apvts.getParameter(ParamIDs::eqBandGain(0));
            expectEquals(gain->getCurrentValueAsText(), juce::String("0.0 dB"));
            expectWithinAbsoluteError(gain->convertFrom0to1(gain->getValueForText("-4.5 dB")), -4.5f, 1.0e-4f);
            expectWithinAbsoluteError(gain->convertFrom0to1(0.0f), -18.0f, 1.0e-6f);
            expectWithinAbsoluteError(gain->convertFrom0to1(1.0f), 18.0f, 1.0e-6f);

            auto* q = p.apvts.getParameter(ParamIDs::eqBandQ(1));
            expectEquals(q->getCurrentValueAsText(), juce::String("1.00"));
            expectWithinAbsoluteError(q->convertFrom0to1(0.0f), 0.1f, 1.0e-6f);
            expectWithinAbsoluteError(q->convertFrom0to1(1.0f), 18.0f, 1.0e-3f);

            expect(p.apvts.getParameter(ParamIDs::eqBandType(0))->getAllValueStrings() == OutputEQ::bandTypeChoices());
            expect(p.apvts.getParameter(ParamIDs::eqBandSlope(0))->getAllValueStrings() == OutputEQ::slopeChoices());
            expectEquals(FX::moduleTypeChoices()[(int) FX::ModuleType::eq], juce::String("3-Band EQ"),
                         "The FX module is shown as the 3-Band EQ, beside the Output EQ");
        }

        beginTest("(b) A new patch's Output EQ changes nothing, bit for bit; a band returned to 0 dB is out of the path again once it fades");
        {
            DOOFAudioProcessor flat, off;
            Phase9Compat::withoutLimiter(flat);
            Phase9Compat::withoutLimiter(off);
            set(off, ParamIDs::eqOn, 0.0f);
            const auto withEQ = render(flat, 0.5);
            const auto withoutEQ = render(off, 0.5);
            expect(identical(withoutEQ.left, withEQ.left) && identical(withoutEQ.right, withEQ.right),
                   "A flat Output EQ is no Output EQ");
            expect(! flat.getOutputEQ().isActive(), "...and it isn't running at all");

            // Raised, then returned to 0 dB at block 20: after the 10 ms fade the tap's output is
            // its input, sample for sample.
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            steadyTone(p, 0, 200.0);
            setBand(p, 1, BandType::bell, 200.0f, 6.0f);
            const int total = 40 * kBlock;
            p.prepareToPlay(kSr, kBlock);
            auto& tap = p.getAnalyzerTap();
            tap.setActive(true);
            std::vector<float> channels[AnalyzerTap::kNumChannels];
            float* destinations[AnalyzerTap::kNumChannels];
            for (int c = 0; c < AnalyzerTap::kNumChannels; ++c)
            {
                channels[c].resize((size_t) total);
                destinations[c] = channels[c].data();
            }
            for (int block = 0; block < 40; ++block)
            {
                if (block == 20)
                    set(p, ParamIDs::eqBandGain(1), 0.0f);
                juce::AudioBuffer<float> buffer(2, kBlock);
                juce::MidiBuffer midi;
                if (block == 0)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
                p.processBlock(buffer, midi);
            }
            expectEquals(tap.read(destinations, total), total);
            tap.setActive(false);

            const auto from = (size_t) (20 * kBlock + juce::roundToInt(OutputEQ::Engine::kFadeSeconds * kSr) + 1);
            bool same = true, differedBefore = false;
            for (size_t i = 0; i < (size_t) total; ++i)
            {
                const bool equal = juce::exactlyEqual(channels[0][i], channels[2][i]) && juce::exactlyEqual(channels[1][i], channels[3][i]);
                if (i >= from)
                    same = same && equal;
                else if (! equal)
                    differedBefore = true;
            }
            expect(differedBefore, "the band was boosting before");
            expect(same, "after its fade, a band at 0 dB leaves the signal untouched");
            expect(! p.getOutputEQ().isActive());
        }

        beginTest("(c) A +6 dB bell at 200 Hz measures +6 dB at 200 Hz through the processor, on both channels");
        {
            DOOFAudioProcessor flat, boosted;
            Phase9Compat::withoutLimiter(flat);
            Phase9Compat::withoutLimiter(boosted);
            steadyTone(flat, 0, 200.0);
            steadyTone(boosted, 0, 200.0);
            setBand(boosted, 1, BandType::bell, 200.0f, 6.0f);

            const auto reference = render(flat, 0.5);
            const auto out = render(boosted, 0.5);
            for (const auto* channels : { &out.left, &out.right })
            {
                const auto& flatChannel = channels == &out.left ? reference.left : reference.right;
                const double gainDb = toDb(amplitudeAt(*channels, 200.0, 0.2, 0.45) / amplitudeAt(flatChannel, 200.0, 0.2, 0.45));
                expectWithinAbsoluteError(gainDb, 6.0, 0.1);
            }
        }

        beginTest("(d) The band count decides which bands play: band 5 is silent at 4 bands and plays at 8; band 4 is silent at 3");
        {
            DOOFAudioProcessor flat;
            Phase9Compat::withoutLimiter(flat);
            steadyTone(flat, 0, 200.0);
            const auto reference = render(flat, 0.5);

            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            steadyTone(p, 0, 200.0);
            setBand(p, 4, BandType::bell, 200.0f, 12.0f);
            expect(identical(reference.left, render(p, 0.5).left), "band 5 at 4 bands");

            setBandCount(p, 8);
            const double gainDb = toDb(amplitudeAt(render(p, 0.5).left, 200.0, 0.2, 0.45) / amplitudeAt(reference.left, 200.0, 0.2, 0.45));
            expectWithinAbsoluteError(gainDb, 12.0, 0.1, "band 5 at 8 bands");

            DOOFAudioProcessor three;
            Phase9Compat::withoutLimiter(three);
            steadyTone(three, 0, 200.0);
            setBand(three, 3, BandType::bell, 200.0f, 12.0f);
            setBandCount(three, 3);
            expect(identical(reference.left, render(three, 0.5).left), "band 4 at 3 bands");
        }

        beginTest("(e) The analyzer tap: nothing while inactive; active, the EQ's input and output and each note-on at its own sample, chunked or not");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            render(p, 0.2);
            expectEquals(p.getAnalyzerTap().getNumReady(), 0, "the tap is off until the EQ page shows");

            // A host block bigger than announced: chunks of 128 inside blocks of 1000.
            DOOFAudioProcessor q;
            Phase9Compat::withoutLimiter(q);
            steadyTone(q, 0, 200.0);
            setBand(q, 1, BandType::bell, 200.0f, 6.0f);
            const auto carried = renderTapped(q, 6000, { 700, 2131 }, 1000, 128);
            expectEquals((int) carried.outL.size(), 6000, "every sample reaches the tap");
            expect(carried.hits == std::vector<std::int64_t> { 700, 2131 }, "hits at their own samples");

            // Input is what entered the EQ: the same as the output of a flat EQ.
            DOOFAudioProcessor unboosted;
            Phase9Compat::withoutLimiter(unboosted);
            steadyTone(unboosted, 0, 200.0);
            const auto flatCarried = renderTapped(unboosted, 6000, { 700, 2131 }, 1000, 128);
            expect(identical(flatCarried.outL, carried.inL) && identical(flatCarried.outR, carried.inR),
                   "the input channels are the EQ's input");
            expect(identical(flatCarried.inL, flatCarried.outL), "with a flat EQ the two are the same");
            expectGreaterThan(worstDifference(carried.inL, carried.outL), 0.01f, "with a boost they differ");
        }

        beginTest("(f) A hit is placed where its audio leaves the FX: the FX latency is added");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            p.setFXSlotModule(kMaster1, FX::ModuleType::clip);   // oversampled at the default 2x
            p.prepareToPlay(kSr, kBlock);
            const int latency = p.getLatencySamples();
            expectGreaterThan(latency, 0);

            const auto carried = renderTapped(p, 4 * kBlock, { 100, 1500 });
            expect(carried.hits == std::vector<std::int64_t> { 100 + latency, 1500 + latency },
                   "hits at " + juce::String(carried.hits.empty() ? -1 : carried.hits[0]) + ", latency " + juce::String(latency));
        }

        beginTest("(g) The analyzer, fed by the processor, shows the boost: the output trace 6 dB above the input at 200 Hz, and a peak hold for the hit");
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            steadyTone(p, 0, 200.0);
            setBand(p, 1, BandType::bell, 200.0f, 6.0f);

            auto& tap = p.getAnalyzerTap();
            tap.setActive(true);
            Analyzer analyzer(tap);
            analyzer.restart();
            render(p, 0.6, kBlock, [&](int) { analyzer.update(0.0); });
            analyzer.update(0.0);
            tap.setActive(false);

            const std::vector<double> at200 { 200.0 };
            float input = 0.0f, output = 0.0f, held = 0.0f;
            analyzer.buildCurve(Analyzer::Trace::input, at200.data(), 1, &input);
            analyzer.buildCurve(Analyzer::Trace::output, at200.data(), 1, &output);
            analyzer.buildCurve(Analyzer::Trace::peakHold, at200.data(), 1, &held);
            logMessage("  at 200 Hz: input " + juce::String(input, 2) + " dB, output " + juce::String(output, 2)
                       + " dB, peak hold " + juce::String(held, 2) + " dB");
            expectWithinAbsoluteError(output - input, 6.0f, 0.3f);
            expectWithinAbsoluteError(held, output, 0.3f);
        }
    }
};

static Phase8ProcessorTest phase8ProcessorTest;

// Phase8StateTest — state version 6: the Output EQ and the analyzer's switches survive a save and
// reload exactly, and an older preset loads with a flat EQ and both switches on.
class Phase8StateTest : public juce::UnitTest
{
public:
    Phase8StateTest() : juce::UnitTest("Phase8State") {}

    void runTest() override
    {
        using namespace Phase8Fixtures;
        using OutputEQ::BandType;

        auto configure = [](DOOFAudioProcessor& p)
        {
            steadyTone(p, 0, 200.0);
            setBandCount(p, 8);
            setBand(p, 0, BandType::lowShelf, 80.0f, 4.0f, 0.9f);
            setBand(p, 2, BandType::lowCut, 30.0f, 0.0f, 0.71f);
            set(p, ParamIDs::eqBandSlope(2), (float) (int) OutputEQ::Slope::db48);
            setBand(p, 4, BandType::bell, 200.0f, -5.0f, 2.0f);
            setBand(p, 7, BandType::notch, 3000.0f, 0.0f, 4.0f);
            set(p, ParamIDs::eqBandOn(5), 0.0f);
            p.getAnalyzerViewPrefs().inputTrace = false;
            p.getAnalyzerViewPrefs().peakHold = false;
        };

        beginTest("(a) Round trip: every Output EQ setting and both analyzer switches restore, and the render null-matches");
        {
            DOOFAudioProcessor p;
            configure(p);
            const auto before = render(p, 0.5);

            juce::MemoryBlock saved;
            p.getStateInformation(saved);
            auto xml = juce::AudioProcessor::getXmlFromBinary(saved.getData(), (int) saved.getSize());
            expectEquals((int) juce::ValueTree::fromXml(*xml).getProperty("version"), 7);

            // Change everything, then load.
            setBandCount(p, 3);
            setBand(p, 4, BandType::highShelf, 5000.0f, 9.0f);
            set(p, ParamIDs::eqBandSlope(2), 0.0f);
            set(p, ParamIDs::eqBandOn(5), 1.0f);
            p.getAnalyzerViewPrefs() = {};

            p.setStateInformation(saved.getData(), (int) saved.getSize());
            expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBands)), 2);
            expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBandType(4))), (int) BandType::bell);
            expectWithinAbsoluteError(raw(p, ParamIDs::eqBandGain(4)), -5.0f, 1.0e-4f);
            expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBandSlope(2))), (int) OutputEQ::Slope::db48);
            expectEquals(raw(p, ParamIDs::eqBandOn(5)), 0.0f);
            expect(! p.getAnalyzerViewPrefs().inputTrace && ! p.getAnalyzerViewPrefs().peakHold);

            const auto after = render(p, 0.5);
            expect(identical(before.left, after.left) && identical(before.right, after.right), "Reloaded render differs");
        }

        beginTest("(b) A version 5 preset loads with a flat Output EQ at 4 bands, every band at its default, and both analyzer switches on");
        {
            DOOFAudioProcessor pristine;
            Phase9Compat::limiterOff(pristine);   // Phase 7 had no limiter
            steadyTone(pristine, 0, 200.0);
            const auto expected = render(pristine, 0.4);

            juce::MemoryBlock blob;
            pristine.getStateInformation(blob);
            auto xml = juce::AudioProcessor::getXmlFromBinary(blob.getData(), (int) blob.getSize());
            auto tree = juce::ValueTree::fromXml(*xml);

            // What Phase 7 wrote: version 5, no ANALYZER, and no Output EQ parameters at all.
            tree.setProperty("version", 5, nullptr);
            tree.removeChild(tree.getChildWithName("ANALYZER"), nullptr);
            auto params = tree.getChildWithName(pristine.apvts.state.getType());
            for (int i = params.getNumChildren(); --i >= 0;)
                if (params.getChild(i).getProperty("id").toString().startsWith("eq."))
                    params.removeChild(i, nullptr);
            Phase9Compat::stripLimiter(params);
            juce::MemoryBlock old;
            juce::AudioProcessor::copyXmlToBinary(*tree.createXml(), old);

            DOOFAudioProcessor p;
            configure(p);
            p.setStateInformation(old.getData(), (int) old.getSize());

            expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBands)), OutputEQ::kDefaultBandCountIndex);
            for (int band = 0; band < OutputEQ::kMaxBands; ++band)
            {
                const auto defaults = OutputEQ::defaultBand(band);
                expectEquals(juce::roundToInt(raw(p, ParamIDs::eqBandType(band))), (int) defaults.type);
                expect(juce::exactlyEqual(raw(p, ParamIDs::eqBandGain(band)), 0.0f));
                expectEquals(raw(p, ParamIDs::eqBandOn(band)), 1.0f);
            }
            expect(p.getAnalyzerViewPrefs().inputTrace && p.getAnalyzerViewPrefs().peakHold);

            const auto loaded = render(p, 0.4);
            expect(identical(expected.left, loaded.left), "Sounds exactly as Phase 7 did");
        }
    }
};

static Phase8StateTest phase8StateTest;

// Phase8EditorTest — the EQ page and its tab, driven the way a person would through the real editor:
// the analyzer's lifecycle, the controls, the tiles, and the graph's handles.
class Phase8EditorTest : public juce::UnitTest
{
public:
    Phase8EditorTest() : juce::UnitTest("Phase8Editor") {}

    struct Rig
    {
        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> owned { processor.createEditor() };
        DOOFAudioProcessorEditor& editor { *dynamic_cast<DOOFAudioProcessorEditor*>(owned.get()) };
        EQPage& page { *dynamic_cast<EQPage*>(editor.findChildWithID(EQPage::pageID)) };
        EQPage::Graph& graph { *dynamic_cast<EQPage::Graph*>(page.findChildWithID(EQPage::graphID)) };

        void show() { editor.showPage(DOOFAudioProcessorEditor::Page::eq); }
    };

    // Counts gestures per parameter, to check the graph brackets its edits the way a host expects.
    struct GestureCounter : public juce::AudioProcessorListener
    {
        std::map<int, int> begun, ended;
        void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override {}
        void audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails&) override {}
        void audioProcessorParameterChangeGestureBegin(juce::AudioProcessor*, int index) override { ++begun[index]; }
        void audioProcessorParameterChangeGestureEnd(juce::AudioProcessor*, int index) override { ++ended[index]; }
    };

    static juce::MouseEvent mouseAt(juce::Component& c, juce::Point<float> position, int clicks = 1, bool dragged = false)
    {
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position, juce::ModifierKeys(),
                                1.0f, 0.0f, 0.0f, 0.0f, 0.0f, &c, &c, juce::Time::getCurrentTime(), position,
                                juce::Time::getCurrentTime(), clicks, dragged);
    }

    static int indexOf(DOOFAudioProcessor& p, const juce::String& id)
    {
        return p.apvts.getParameter(id)->getParameterIndex();
    }

    // The curve's value at the pixel column nearest hz.
    static float curveAt(const EQPage::Graph& graph, double hz)
    {
        int nearest = 0;
        for (int i = 1; i < graph.getNumColumns(); ++i)
            if (std::abs(std::log(graph.getColumnFrequency(i) / hz)) < std::abs(std::log(graph.getColumnFrequency(nearest) / hz)))
                nearest = i;
        return graph.getCurve()[(size_t) nearest];
    }

    void runTest() override
    {
        using namespace Phase8Fixtures;
        using Phase7EditorTest = ::Phase7EditorTest;
        using OutputEQ::BandType;

        beginTest("(a) The EQ tab swaps in the EQ page, which runs the analyzer only while it shows - not on another page, not once the editor closes");
        {
            Rig r;
            auto& tap = r.processor.getAnalyzerTap();
            auto* eqTab = Phase7EditorTest::find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::eqTabID);
            auto* fxTab = Phase7EditorTest::find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::fxTabID);
            auto* editTab = Phase7EditorTest::find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::editTabID);
            expect(eqTab != nullptr && fxTab != nullptr && editTab != nullptr);
            if (eqTab == nullptr || fxTab == nullptr || editTab == nullptr)
                return;

            expect(! r.page.isVisible() && ! tap.isActive(), "Opens on the Edit page with the analyzer idle");

            eqTab->onClick();
            expect(r.page.isVisible() && tap.isActive() && eqTab->getToggleState());
            expect(r.editor.getPage() == DOOFAudioProcessorEditor::Page::eq);
            expect(! Phase7EditorTest::firstOfType<EnvelopeCanvas>(r.editor)->isVisible(), "Nothing from the Edit page shows through");

            fxTab->onClick();
            expect(! r.page.isVisible() && ! tap.isActive(), "Another page: the analyzer stops");
            expect(r.editor.findChildWithID(FXPage::pageID)->isVisible());

            eqTab->onClick();
            expect(! r.editor.findChildWithID(FXPage::pageID)->isVisible() && tap.isActive());
            editTab->onClick();
            expect(! tap.isActive());

            eqTab->onClick();
            r.owned.reset();
            expect(! tap.isActive(), "Closing the editor on the EQ page stops the analyzer");
        }

        beginTest("(b) The top row follows its parameters both ways; the Input and Peak Hold switches write the patch's analyzer settings");
        {
            Rig r;
            r.show();
            auto* on = Phase7EditorTest::find<juce::ToggleButton>(r.page, EQPage::eqOnID);
            auto* count = Phase7EditorTest::find<juce::ComboBox>(r.page, EQPage::bandCountID);
            auto* input = Phase7EditorTest::find<juce::ToggleButton>(r.page, EQPage::inputTraceID);
            auto* hold = Phase7EditorTest::find<juce::ToggleButton>(r.page, EQPage::peakHoldID);

            expect(on->getToggleState() && input->getToggleState() && hold->getToggleState());
            expectEquals(count->getText(), juce::String("4 Bands"));

            count->setSelectedId(3, juce::sendNotificationSync);
            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::eqBands)), 2);
            set(r.processor, ParamIDs::eqBands, 0.0f);
            Phase7EditorTest::pump(50);
            expectEquals(count->getText(), juce::String("3 Bands"));

            on->setToggleState(false, juce::sendNotificationSync);
            expectEquals(raw(r.processor, ParamIDs::eqOn), 0.0f);

            input->setToggleState(false, juce::sendNotificationSync);
            expect(! r.processor.getAnalyzerViewPrefs().inputTrace);
            hold->setToggleState(false, juce::sendNotificationSync);
            expect(! r.processor.getAnalyzerViewPrefs().peakHold);

            // A preset load puts them back; the page follows.
            r.processor.getAnalyzerViewPrefs() = {};
            r.page.refresh();
            expect(input->getToggleState() && hold->getToggleState());
        }

        beginTest("(c) A tile per band in use; clicking one points the editor at that band; lowering the count moves the selection");
        {
            Rig r;
            r.show();
            auto visibleTiles = [&]
            {
                int n = 0;
                for (int band = 0; band < OutputEQ::kMaxBands; ++band)
                    n += r.page.findChildWithID(EQPage::bandTileID(band))->isVisible() ? 1 : 0;
                return n;
            };
            expectEquals(visibleTiles(), 4);

            setBandCount(r.processor, 8);
            r.page.refresh();
            expectEquals(visibleTiles(), 8);

            r.page.findChildWithID(EQPage::bandTileID(6))->mouseDown(mouseAt(*r.page.findChildWithID(EQPage::bandTileID(6)), {}));
            expectEquals(r.page.getSelectedBand(), 6);

            auto* freq = Phase7EditorTest::find<juce::Slider>(r.page, EQPage::bandFreqID);
            expectEquals(freq->getTextFromValue(freq->getValue()), juce::String("1.20 kHz"), "Band 7 starts at 1.2 kHz");
            freq->setValue(3000.0, juce::sendNotificationSync);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandFreq(6)), 3000.0f, 1.0f);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandFreq(5)), 600.0f, 0.01f, "Band 6 untouched");

            freq->setValue(freq->getDoubleClickReturnValue(), juce::sendNotificationSync);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandFreq(6)), 1200.0f, 0.1f, "Double-click returns to the band's own start");

            setBandCount(r.processor, 3);
            r.page.refresh();
            expectEquals(visibleTiles(), 3);
            expectEquals(r.page.getSelectedBand(), 2, "Band 7 left use: the selection moves to band 3");
        }

        beginTest("(d) The editor greys what a type doesn't use - gain on cuts and the notch, slope on all but the cuts - and follows the host");
        {
            Rig r;
            r.show();
            r.page.selectBand(1);
            auto* gain = Phase7EditorTest::find<juce::Slider>(r.page, EQPage::bandGainID);
            auto* slope = Phase7EditorTest::find<juce::ComboBox>(r.page, EQPage::bandSlopeID);
            auto* type = Phase7EditorTest::find<juce::ComboBox>(r.page, EQPage::bandTypeID);
            expect(gain->isEnabled() && ! slope->isEnabled(), "A bell has gain and no slope");

            type->setSelectedId((int) BandType::lowCut + 1, juce::sendNotificationSync);
            r.page.refresh();
            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::eqBandType(1))), (int) BandType::lowCut);
            expect(! gain->isEnabled() && slope->isEnabled(), "A cut has a slope and no gain");

            set(r.processor, ParamIDs::eqBandType(1), (float) (int) BandType::notch);
            r.page.refresh();
            expectEquals(type->getText(), juce::String("Notch"));
            expect(! gain->isEnabled() && ! slope->isEnabled(), "A notch has neither");
        }

        beginTest("(e) The handles: drag for frequency and gain as one gesture each, scroll for Q, double-click to reset, right-click for the type");
        {
            Rig r;
            r.show();
            GestureCounter gestures;
            r.processor.addListener(&gestures);
            auto& g = r.graph;

            const auto start = g.handlePosition(1);
            expectWithinAbsoluteError(start.x, g.xForFrequency(250.0), 0.01f);
            expectWithinAbsoluteError(start.y, g.yForGain(0.0), 0.01f);
            expectEquals(g.bandAt(start), 1);
            expectEquals(g.bandAt(start + juce::Point<float>(40.0f, 40.0f)), -1);

            const juce::Point<float> target { g.xForFrequency(1000.0), g.yForGain(6.0) };
            g.mouseDown(mouseAt(g, start));
            g.mouseDrag(mouseAt(g, (start + target) * 0.5f, 1, true));
            g.mouseDrag(mouseAt(g, target, 1, true));
            g.mouseUp(mouseAt(g, target, 1, true));
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandFreq(1)), 1000.0f, 2.0f);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandGain(1)), 6.0f, 0.02f);
            expectEquals(r.page.getSelectedBand(), 1);
            const int freqIndex = indexOf(r.processor, ParamIDs::eqBandFreq(1)), gainIndex = indexOf(r.processor, ParamIDs::eqBandGain(1));
            expect(gestures.begun[freqIndex] == 1 && gestures.ended[freqIndex] == 1, "One gesture for the frequency");
            expect(gestures.begun[gainIndex] == 1 && gestures.ended[gainIndex] == 1, "One gesture for the gain");

            // A cut's handle moves its frequency only.
            set(r.processor, ParamIDs::eqBandType(0), (float) (int) BandType::lowCut);
            r.page.refresh();
            const auto cut = g.handlePosition(0);
            g.mouseDown(mouseAt(g, cut));
            g.mouseDrag(mouseAt(g, { g.xForFrequency(100.0), g.yForGain(10.0) }, 1, true));
            g.mouseUp(mouseAt(g, {}, 1, true));
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandFreq(0)), 100.0f, 0.5f);
            expect(juce::exactlyEqual(raw(r.processor, ParamIDs::eqBandGain(0)), 0.0f), "A cut has no gain to drag");

            // Scroll up over band 2: narrower.
            const juce::MouseWheelDetails wheel { 0.0f, 0.5f, false, false, false };
            g.mouseWheelMove(mouseAt(g, g.handlePosition(1)), wheel);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandQ(1)), 2.0f, 0.01f);

            // Double-click: frequency, gain and Q back where band 2 starts.
            const auto moved = g.handlePosition(1);
            g.mouseDown(mouseAt(g, moved, 2));
            g.mouseDoubleClick(mouseAt(g, moved, 2));
            g.mouseUp(mouseAt(g, moved, 2));
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandFreq(1)), 250.0f, 0.01f);
            expect(juce::exactlyEqual(raw(r.processor, ParamIDs::eqBandGain(1)), 0.0f), "Reset lands on exactly 0 dB, out of the signal path");
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::eqBandQ(1)), 1.0f, 1.0e-6f);
            expect(gestures.begun[freqIndex] == gestures.ended[freqIndex], "Every gesture begun was ended");

            // The right-click menu.
            g.applyTypeMenuResult(1, (int) BandType::highShelf + 1);
            expectEquals(juce::roundToInt(raw(r.processor, ParamIDs::eqBandType(1))), (int) BandType::highShelf);
            g.applyTypeMenuResult(1, EQPage::Graph::kMenuToggleOn);
            expectEquals(raw(r.processor, ParamIDs::eqBandOn(1)), 0.0f);

            r.processor.removeListener(&gestures);
        }

        beginTest("(f) The graph draws the EQ the parameters describe: a band's boost at its frequency, nothing from a band out of use or switched off");
        {
            Rig r;
            r.show();
            auto& g = r.graph;

            float flattest = 0.0f;
            for (const float db : g.getCurve())
                flattest = std::max(flattest, std::abs(db));
            expect(juce::exactlyEqual(flattest, 0.0f), "A new patch's EQ is a flat line");

            setBand(r.processor, 1, BandType::bell, 1000.0f, 6.0f);
            r.page.refresh();
            expectWithinAbsoluteError(curveAt(g, 1000.0), 6.0f, 0.05f);

            setBand(r.processor, 4, BandType::bell, 200.0f, 12.0f, 4.0f);
            r.page.refresh();
            const float withoutBand5 = curveAt(g, 200.0);
            setBandCount(r.processor, 8);
            r.page.refresh();
            expectWithinAbsoluteError(curveAt(g, 200.0) - withoutBand5, 12.0f, 0.2f, "Band 5 at 8 bands");

            set(r.processor, ParamIDs::eqBandOn(4), 0.0f);
            r.page.refresh();
            expectWithinAbsoluteError(curveAt(g, 200.0), withoutBand5, 1.0e-4f, "Band 5 switched off");
        }

        beginTest("(g) The analyzer through the page: the processor's audio shows on the graph's traces while the page shows, and stops when it doesn't");
        {
            Rig r;
            steadyTone(r.processor, 0, 200.0);
            setBand(r.processor, 1, BandType::bell, 200.0f, 6.0f);
            r.processor.prepareToPlay(kSr, kBlock);
            r.show();

            for (int block = 0; block < (int) (0.6 * kSr) / kBlock; ++block)
            {
                juce::AudioBuffer<float> buffer(2, kBlock);
                juce::MidiBuffer midi;
                if (block == 0)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
                r.processor.processBlock(buffer, midi);
                r.page.tick(0.0);
            }

            const std::vector<double> at200 { 200.0 };
            float input = 0.0f, output = 0.0f;
            r.page.getAnalyzer().buildCurve(Analyzer::Trace::input, at200.data(), 1, &input);
            r.page.getAnalyzer().buildCurve(Analyzer::Trace::output, at200.data(), 1, &output);
            expectWithinAbsoluteError(output - input, 6.0f, 0.3f);

            r.editor.showPage(DOOFAudioProcessorEditor::Page::edit);
            juce::AudioBuffer<float> buffer(2, kBlock);
            juce::MidiBuffer midi;
            r.processor.processBlock(buffer, midi);
            expectEquals(r.processor.getAnalyzerTap().getNumReady(), 0, "Hidden, the page takes nothing from the audio thread");
        }
    }
};

static Phase8EditorTest phase8EditorTest;

// Phase8VerifyTest — §6's Phase 8 verify list, end to end through the real processor, against the
// thresholds fixed before the build (dev-log 2026-12-05, round 2):
//   - a band swept with a sine: the measured gain follows the design, and at the band's frequency
//     is what the control says within 0.1 dB - bells, shelves (half their gain at the corner), cuts
//     (-3 dB at Q 0.71, every slope), the notch (below -40 dB) - at 44.1, 48 and 96 kHz, at 3, 4
//     and 8 bands
//   - a 1 kHz and a 50 Hz sine read on the analyzer at their own frequency and level, at 0, -20 and
//     -40 dBFS, 44.1 to 96 kHz
//   - with the analyzer active - its consumer stalled, or busy on another thread - the audio thread
//     never waits and never allocates
//   - CPU within round 1 and 3's budget (gated in an optimised build; a Debug build only reports it)
//   - a flat Output EQ leaves the output bit-identical, with the analyzer running or not
class Phase8VerifyTest : public juce::UnitTest
{
public:
    Phase8VerifyTest() : juce::UnitTest("Phase8Verify") {}

    void runTest() override
    {
        testSweep();
        testAnalyzerReadsSines();
        testFlatIsBitIdentical();
        testNoBlockingNoAllocation();
        testCpu();
    }

private:
    // Renders `seconds` at a sample rate after a note-on at sample 0.
    static std::vector<float> renderAt(DOOFAudioProcessor& p, double rate, double seconds)
    {
        constexpr int block = 512;
        p.prepareToPlay(rate, block);
        const int total = (int) (seconds * rate);
        std::vector<float> left;
        for (int start = 0; start < total; start += block)
        {
            const int n = juce::jmin(block, total - start);
            juce::AudioBuffer<float> buffer(2, n);
            juce::MidiBuffer midi;
            if (start == 0)
                midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
            p.processBlock(buffer, midi);
            left.insert(left.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + n);
        }
        return left;
    }

    // Hann-windowed Goertzel amplitude at exactly hz over [fromSec, toSec), at any rate.
    static double amplitudeAt(const std::vector<float>& x, double rate, double hz, double fromSec, double toSec)
    {
        const int start = (int) (fromSec * rate), length = (int) ((toSec - fromSec) * rate);
        const double coeff = 2.0 * std::cos(juce::MathConstants<double>::twoPi * hz / rate);
        double s1 = 0.0, s2 = 0.0, windowSum = 0.0;
        for (int n = 0; n < length; ++n)
        {
            const double w = 0.5 * (1.0 - std::cos(juce::MathConstants<double>::twoPi * n / (length - 1)));
            const double v = x[(size_t) (start + n)] * w + coeff * s1 - s2;
            s2 = s1;
            s1 = v;
            windowSum += w;
        }
        return 2.0 * std::sqrt(juce::jmax(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / windowSum;
    }

    struct SweepCase
    {
        juce::String label;
        OutputEQ::BandType type;
        OutputEQ::Slope slope;
        float gainDb, q;
        int band, bandCount;
        double atBandDb;   // what the control says at the band's frequency; NaN = a notch
    };

    void testSweep()
    {
        beginTest("A band swept with a sine through the processor: the gain follows the design, and is the control's at the band frequency");
        using namespace Phase8Fixtures;
        using OutputEQ::BandType;
        using OutputEQ::Slope;

        const double notch = std::numeric_limits<double>::quiet_NaN();
        const std::vector<SweepCase> cases {
            { "Bell +6 dB, band 1 of 3",       BandType::bell,      Slope::db24,  6.0f, 1.0f,  0, 3,  6.0 },
            { "Low Shelf +6 dB, band 4 of 4",  BandType::lowShelf,  Slope::db24,  6.0f, 0.71f, 3, 4,  3.0 },
            { "High Shelf -6 dB, band 8 of 8", BandType::highShelf, Slope::db24, -6.0f, 0.71f, 7, 8, -3.0 },
            { "Low Cut 12 dB/oct",             BandType::lowCut,    Slope::db12,  0.0f, (float) OutputEQ::kFlatQ, 4, 8, -3.0103 },
            { "Low Cut 24 dB/oct",             BandType::lowCut,    Slope::db24,  0.0f, (float) OutputEQ::kFlatQ, 4, 8, -3.0103 },
            { "Low Cut 48 dB/oct",             BandType::lowCut,    Slope::db48,  0.0f, (float) OutputEQ::kFlatQ, 4, 8, -3.0103 },
            { "High Cut 12 dB/oct",            BandType::highCut,   Slope::db12,  0.0f, (float) OutputEQ::kFlatQ, 5, 8, -3.0103 },
            { "High Cut 24 dB/oct",            BandType::highCut,   Slope::db24,  0.0f, (float) OutputEQ::kFlatQ, 5, 8, -3.0103 },
            { "High Cut 48 dB/oct",            BandType::highCut,   Slope::db48,  0.0f, (float) OutputEQ::kFlatQ, 5, 8, -3.0103 },
            { "Notch Q 4",                     BandType::notch,     Slope::db24,  0.0f, 4.0f,  6, 8,  notch },
        };

        constexpr double bandHz = 1000.0;
        const double sweep[] { 500.0, 707.0, 1000.0, 1414.0, 2000.0 };
        double worstFollow = 0.0, worstAtBand = 0.0;
        int measured = 0;

        for (const double rate : { 44100.0, 48000.0, 96000.0 })
        {
            std::map<double, std::vector<float>> flat;
            for (const double hz : sweep)
            {
                DOOFAudioProcessor p;
                Phase9Compat::withoutLimiter(p);
                steadyTone(p, 0, hz);
                flat[hz] = renderAt(p, rate, 0.3);
            }

            for (const auto& c : cases)
            {
                OutputEQ::BandSettings settings;
                settings.type = c.type;
                settings.frequency = bandHz;
                settings.gainDb = c.gainDb;
                settings.q = c.q;
                settings.slope = c.slope;
                const auto design = OutputEQ::design(settings, rate);

                for (const double hz : sweep)
                {
                    DOOFAudioProcessor p;
                    Phase9Compat::withoutLimiter(p);
                    steadyTone(p, 0, hz);
                    setBandCount(p, c.bandCount);
                    setBand(p, c.band, c.type, (float) bandHz, c.gainDb, c.q);
                    set(p, ParamIDs::eqBandSlope(c.band), (float) (int) c.slope);
                    const auto out = renderAt(p, rate, 0.3);

                    const double gainDb = toDb(amplitudeAt(out, rate, hz, 0.15, 0.3) / amplitudeAt(flat[hz], rate, hz, 0.15, 0.3));
                    const auto where = c.label + " at " + juce::String(hz) + " Hz, " + juce::String(rate) + " Hz";
                    ++measured;

                    if (std::isnan(c.atBandDb) && juce::exactlyEqual(hz, bandHz))
                    {
                        expectLessThan(gainDb, -40.0, where);
                        continue;
                    }

                    const double designed = OutputEQ::magnitudeDb(design, hz, rate);
                    worstFollow = juce::jmax(worstFollow, std::abs(gainDb - designed));
                    expectWithinAbsoluteError(gainDb, designed, 0.1, where + ": follows the design");

                    if (juce::exactlyEqual(hz, bandHz))
                    {
                        worstAtBand = juce::jmax(worstAtBand, std::abs(gainDb - c.atBandDb));
                        expectWithinAbsoluteError(gainDb, c.atBandDb, 0.1, where + ": what the control says");
                    }
                }
            }
        }

        logMessage("  " + juce::String(measured) + " points measured; worst difference from the design "
                   + juce::String(worstFollow, 3) + " dB, from the control at the band frequency " + juce::String(worstAtBand, 3) + " dB");

        // Bite: the sweep resolves a mistuned band. A bell 10% off its frequency, measured against the
        // design at the right frequency, misses by well over the tolerance on its shoulders.
        DOOFAudioProcessor p, reference;
        Phase9Compat::withoutLimiter(p);
        Phase9Compat::withoutLimiter(reference);
        steadyTone(p, 0, 707.0);
        steadyTone(reference, 0, 707.0);
        setBand(p, 1, BandType::bell, 1100.0f, 6.0f);
        OutputEQ::BandSettings intended;
        intended.type = BandType::bell;
        intended.frequency = bandHz;
        intended.gainDb = 6.0;
        intended.q = 1.0;
        const double measuredDb = toDb(amplitudeAt(renderAt(p, 44100.0, 0.3), 44100.0, 707.0, 0.15, 0.3)
                                       / amplitudeAt(renderAt(reference, 44100.0, 0.3), 44100.0, 707.0, 0.15, 0.3));
        expectGreaterThan(std::abs(measuredDb - OutputEQ::magnitudeDb(OutputEQ::design(intended, 44100.0), 707.0, 44100.0)), 0.3,
                          "a 10% mistuning is caught");
    }

    void testAnalyzerReadsSines()
    {
        beginTest("A 1 kHz and a 50 Hz sine through the processor read on the analyzer at their frequency and level, 0 to -40 dBFS, 44.1 to 96 kHz");
        using namespace Phase8Fixtures;

        std::vector<double> grid;
        for (int i = 0; i < 760; ++i)
            grid.push_back(20.0 * std::pow(1000.0, i / 759.0));

        double worstLevel = 0.0, worstFrequency = 0.0;
        for (const double rate : { 44100.0, 48000.0, 96000.0 })
            for (const double hz : { 1000.0, 50.0 })
                for (const float levelDb : { 0.0f, -20.0f, -40.0f })
                {
                    DOOFAudioProcessor p;
                    Phase9Compat::withoutLimiter(p);
                    steadyTone(p, 0, hz);
                    set(p, ParamIDs::layerLevel(0), juce::Decibels::decibelsToGain(levelDb));
                    p.prepareToPlay(rate, kBlock);

                    auto& tap = p.getAnalyzerTap();
                    tap.setActive(true);
                    Analyzer analyzer(tap);
                    analyzer.restart();

                    // The first window takes in the note's start; it is let fall away, and what follows
                    // is the steady sine.
                    const int window = analyzer.getFftSize();
                    juce::AudioBuffer<float> buffer(2, kBlock);
                    for (int done = 0, block = 0; done < 3 * window; done += kBlock, ++block)
                    {
                        juce::MidiBuffer midi;
                        if (block == 0)
                            midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
                        p.processBlock(buffer, midi);
                        analyzer.update(0.0);
                        if (done < window && done + kBlock >= window)
                            analyzer.update(10.0);
                    }
                    tap.setActive(false);

                    std::vector<float> levels(grid.size());
                    analyzer.buildCurve(Analyzer::Trace::output, grid.data(), (int) grid.size(), levels.data());
                    const auto loudest = std::max_element(levels.begin(), levels.end());
                    const double peakHz = grid[(size_t) (loudest - levels.begin())];

                    worstLevel = juce::jmax(worstLevel, (double) std::abs(*loudest - levelDb));
                    worstFrequency = juce::jmax(worstFrequency, std::abs(peakHz / hz - 1.0));
                    const auto where = juce::String(hz) + " Hz at " + juce::String(levelDb) + " dBFS, " + juce::String(rate) + " Hz";
                    expectWithinAbsoluteError(*loudest, levelDb, 0.5f, where + ": level");
                    expectWithinAbsoluteError(peakHz / hz, 1.0, 0.01, where + ": frequency");
                }

        logMessage("  worst level error " + juce::String(worstLevel, 3) + " dB, worst frequency error "
                   + juce::String(100.0 * worstFrequency, 3) + "%");
    }

    void testFlatIsBitIdentical()
    {
        beginTest("A flat Output EQ leaves a full kick bit-identical, whether the analyzer is running or not");
        using namespace Phase8Fixtures;

        auto kick = [](DOOFAudioProcessor& p)
        {
            set(p, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::click);
            set(p, ParamIDs::layerRoute(1), (float) (int) FX::Route::insertA);
            p.setFXSlotModule(kInsertA1, FX::ModuleType::tube);
            p.setFXSlotModule(kMaster1, FX::ModuleType::compressor);
        };

        DOOFAudioProcessor off, flat, tapped;
        Phase9Compat::withoutLimiter(off);
        Phase9Compat::withoutLimiter(flat);
        Phase9Compat::withoutLimiter(tapped);
        for (auto* p : { &off, &flat, &tapped })
            kick(*p);
        set(off, ParamIDs::eqOn, 0.0f);
        setBandCount(flat, 8);   // eight flat bands are still no EQ

        const auto reference = render(off, 0.5);
        const auto withEQ = render(flat, 0.5);
        Render withAnalyzer;
        renderTapped(tapped, (int) (0.5 * kSr), { 0 }, kBlock, kBlock, &withAnalyzer);

        expect(identical(reference.left, withEQ.left) && identical(reference.right, withEQ.right), "Flat EQ");
        expect(identical(reference.left, withAnalyzer.left) && identical(reference.right, withAnalyzer.right), "Analyzer running");
    }

    void testNoBlockingNoAllocation()
    {
        beginTest("With the analyzer active - its reader stalled, or busy on another thread - the audio thread never waits and never allocates");
        using namespace Phase8Fixtures;
        constexpr double rate = 48000.0;
        const double blockMs = 1000.0 * kBlock / rate;

        auto prepared = [](DOOFAudioProcessor& p)
        {
            steadyTone(p, 0, 200.0);
            setBand(p, 1, OutputEQ::BandType::bell, 200.0f, 6.0f);
            setBand(p, 2, OutputEQ::BandType::highShelf, 4000.0f, -3.0f);
            p.prepareToPlay(rate, kBlock);
        };

        juce::AudioBuffer<float> buffer(2, kBlock);
        juce::MidiBuffer silence, hit;
        hit.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 17);

        // Runs `count` blocks as the audio thread: a hit every ~0.5 s, each block timed, allocations
        // on this thread counted. paced = in real time, as a host would call it.
        struct Run { double worstMs = 0.0, medianMs = 0.0; std::int64_t allocations = 0; };
        auto runAudio = [&](DOOFAudioProcessor& p, int count, bool paced)
        {
            std::vector<double> times;
            times.reserve((size_t) count);
            for (int i = 0; i < 4; ++i)
                p.processBlock(buffer, silence);   // warmed up first

            const auto start = std::chrono::steady_clock::now();
            AllocationCounter::reset();
            for (int i = 0; i < count; ++i)
            {
                if (paced)
                    std::this_thread::sleep_until(start + std::chrono::microseconds((std::int64_t) (i * blockMs * 1000.0)));

                const auto t0 = juce::Time::getHighResolutionTicks();
                AllocationCounter::start();
                p.processBlock(buffer, i % 47 == 0 ? hit : silence);
                AllocationCounter::stop();
                times.push_back(juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0) * 1000.0);
            }

            Run run;
            run.allocations = AllocationCounter::count();
            run.worstMs = *std::max_element(times.begin(), times.end());
            std::nth_element(times.begin(), times.begin() + (std::ptrdiff_t) times.size() / 2, times.end());
            run.medianMs = times[times.size() / 2];
            return run;
        };

        // Stalled: the EQ page is open but its timer never runs. 20 s of audio into a queue that
        // holds about 1.4 s - it fills, and the audio thread drops spans rather than wait.
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            prepared(p);
            p.getAnalyzerTap().setActive(true);
            const auto run = runAudio(p, (int) (20.0 * rate) / kBlock, false);
            p.getAnalyzerTap().setActive(false);

            logMessage("  reader stalled: median block " + juce::String(run.medianMs, 3) + " ms, worst " + juce::String(run.worstMs, 3)
                       + " ms of " + juce::String(blockMs, 1) + " ms, " + juce::String(p.getAnalyzerTap().getNumDropped())
                       + " samples dropped, " + juce::String(run.allocations) + " allocations");
            expectGreaterThan(p.getAnalyzerTap().getNumDropped(), (std::int64_t) 0, "the queue filled");
            expectEquals(run.allocations, (std::int64_t) 0, "no allocation on the audio thread");
           #if ! JUCE_DEBUG
            // Timed in the optimised build only: in Debug, on a loaded machine, the OS alone can
            // pause a block for tens of ms (seen while Phase 9 was built), which says nothing about
            // waiting. The allocation count above holds in both.
            expectLessThan(run.worstMs, 0.5 * blockMs, "no block waited");
           #endif
        }

        // Busy: the analyzer reads continuously on another thread - FFTs and all - while the audio
        // thread runs in real time for 2 s. Nothing is dropped, nothing waits, and the analyzer sees
        // the boost.
        {
            DOOFAudioProcessor p;
            Phase9Compat::withoutLimiter(p);
            prepared(p);
            auto& tap = p.getAnalyzerTap();
            tap.setActive(true);
            Analyzer analyzer(tap);
            analyzer.restart();

            std::atomic<bool> running { true };
            std::thread reader([&]
            {
                while (running.load())
                {
                    analyzer.update(0.0);
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                analyzer.update(0.0);
            });

            const auto run = runAudio(p, (int) (2.0 * rate) / kBlock, true);
            running = false;
            reader.join();
            tap.setActive(false);

            const std::vector<double> at200 { 200.0 };
            float input = 0.0f, output = 0.0f;
            analyzer.buildCurve(Analyzer::Trace::input, at200.data(), 1, &input);
            analyzer.buildCurve(Analyzer::Trace::output, at200.data(), 1, &output);

            logMessage("  reader busy: median block " + juce::String(run.medianMs, 3) + " ms, worst " + juce::String(run.worstMs, 3)
                       + " ms, " + juce::String(tap.getNumDropped()) + " samples dropped, " + juce::String(run.allocations)
                       + " allocations; boost read as " + juce::String(output - input, 2) + " dB");
            expect(tap.getNumDropped() == 0, "a reader that keeps up loses nothing");
            expectEquals(run.allocations, (std::int64_t) 0, "no allocation on the audio thread");
           #if ! JUCE_DEBUG
            // Timed in the optimised build only: in Debug, on a loaded machine, the OS alone can
            // pause a block for tens of ms (seen while Phase 9 was built), which says nothing about
            // waiting. The allocation count above holds in both.
            expectLessThan(run.worstMs, 0.5 * blockMs, "no block waited");
           #endif
            expectWithinAbsoluteError(output - input, 6.0f, 0.3f);
        }

        // Bite: the counter does count - a block that allocates is caught.
        AllocationCounter::reset();
        AllocationCounter::start();
        std::vector<float> allocates(16);
        AllocationCounter::stop();
        expectGreaterThan(AllocationCounter::count(), (std::int64_t) 0, "the allocation counter sees an allocation");
    }

    void testCpu()
    {
        beginTest("CPU within budget: the EQ under 1% of a core typically and 3% at worst at 48 kHz; the tap unmeasurable; under 2 ms per analyzer frame");
        constexpr double rate = 48000.0;
        constexpr int block = 512;
        constexpr double seconds = 10.0;
        const int blocks = (int) (seconds * rate) / block;

#if JUCE_DEBUG
        constexpr bool gated = false;
        logMessage("  Debug build: measured and reported only; the budget is checked by the optimised build");
#else
        constexpr bool gated = true;
#endif

        juce::Random random(8);
        std::vector<float> left((size_t) block), right((size_t) block), noiseL((size_t) block), noiseR((size_t) block);
        for (int i = 0; i < block; ++i)
        {
            noiseL[(size_t) i] = 0.5f * (random.nextFloat() - 0.5f);
            noiseR[(size_t) i] = 0.5f * (random.nextFloat() - 0.5f);
        }

        // Percent of one core: processing time over the audio's duration.
        auto timeEQ = [&](OutputEQ::Engine& engine, const std::function<const OutputEQ::Params&(int)>& paramsFor)
        {
            double total = 0.0;
            for (int b = 0; b < blocks; ++b)
            {
                std::copy(noiseL.begin(), noiseL.end(), left.begin());
                std::copy(noiseR.begin(), noiseR.end(), right.begin());
                const auto& params = paramsFor(b);
                const auto t0 = juce::Time::getHighResolutionTicks();
                engine.process(left.data(), right.data(), block, params);
                total += juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0);
            }
            return 100.0 * total / seconds;
        };

        // Typical: eight bells and shelves, settings still.
        OutputEQ::Params typical;
        typical.bandCount = 8;
        const float gains[] { 3.0f, -4.0f, 2.0f, 5.0f, -2.5f, 1.5f, -6.0f, 4.0f };
        for (int b = 0; b < 8; ++b)
        {
            auto& band = typical.bands[(size_t) b];
            const auto defaults = OutputEQ::defaultBand(b);
            band.type = defaults.type;
            band.frequency = defaults.frequency;
            band.q = defaults.q;
            band.gainDb = gains[b];
        }
        OutputEQ::Engine typicalEngine;
        typicalEngine.prepare(rate);
        const double typicalPercent = timeEQ(typicalEngine, [&](int) -> const OutputEQ::Params& { return typical; });

        // Worst: eight 48 dB cuts, all gliding all the time - the targets swap every two blocks.
        std::array<OutputEQ::Params, 2> gliding;
        for (int set = 0; set < 2; ++set)
        {
            gliding[(size_t) set].bandCount = 8;
            for (int b = 0; b < 8; ++b)
            {
                auto& band = gliding[(size_t) set].bands[(size_t) b];
                band.type = b % 2 == 0 ? OutputEQ::BandType::lowCut : OutputEQ::BandType::highCut;
                band.slope = OutputEQ::Slope::db48;
                band.frequency = (b % 2 == 0 ? 40.0 + 10.0 * b : 18000.0 - 1000.0 * b) * (set == 0 ? 1.0 : 1.5);
                band.q = set == 0 ? 0.71 : 1.2;
            }
        }
        OutputEQ::Engine worstEngine;
        worstEngine.prepare(rate);
        const double worstPercent = timeEQ(worstEngine, [&](int b) -> const OutputEQ::Params& { return gliding[(size_t) ((b / 2) % 2)]; });

        // The tap's cost to the audio thread: its copy into the queue, with a reader draining it.
        AnalyzerTap tap;
        tap.setActive(true);
        std::vector<float> drained((size_t) block);
        float* destinations[AnalyzerTap::kNumChannels] { drained.data(), drained.data(), drained.data(), drained.data() };
        double tapSeconds = 0.0;
        for (int b = 0; b < blocks; ++b)
        {
            const auto t0 = juce::Time::getHighResolutionTicks();
            tap.push(noiseL.data(), noiseR.data(), noiseL.data(), noiseR.data(), block, nullptr, 0);
            tapSeconds += juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0);
            tap.read(destinations, block);
        }
        const double tapPercent = 100.0 * tapSeconds / seconds;

        // The analyzer's work per frame on the message thread, a hit in the middle so some frames are
        // analysed twice for the peak hold.
        AnalyzerTap analyzerTap;
        analyzerTap.setSampleRate(rate);
        analyzerTap.setActive(true);
        Analyzer analyzer(analyzerTap);
        analyzer.restart();
        const int frames = 48;
        const int hop = analyzer.getFftSize() / 8;
        const int hitAt = 20 * hop + 100;
        for (int done = 0; done < frames * hop; done += block)
        {
            const int hitOffset = hitAt - done;
            const bool hitHere = hitOffset >= 0 && hitOffset < block;
            analyzerTap.push(noiseL.data(), noiseR.data(), noiseL.data(), noiseR.data(), block, &hitOffset, hitHere ? 1 : 0);
        }
        const auto t0 = juce::Time::getHighResolutionTicks();
        analyzer.update(0.0);
        const double msPerFrame = 1000.0 * juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0) / frames;

        logMessage("  EQ typical " + juce::String(typicalPercent, 3) + "% of a core, worst " + juce::String(worstPercent, 3)
                   + "%; tap " + juce::String(tapPercent, 4) + "%; analyzer " + juce::String(msPerFrame, 3) + " ms per frame");

        if (gated)
        {
            expectLessThan(typicalPercent, 1.0, "typical EQ");
            expectLessThan(worstPercent, 3.0, "worst-case EQ");
            expectLessThan(tapPercent, 0.1, "the tap");
            expectLessThan(msPerFrame, 2.0, "analyzer frame");
        }
    }
};

static Phase8VerifyTest phase8VerifyTest;

// ── Phase 9: the limiter and the output level, through the real processor ────

namespace Phase9Fixtures
{
    using namespace Phase8Fixtures;

    // Every layer a Sub at full level: well over full scale.
    inline void fiveLayersAtFullLevel(DOOFAudioProcessor& p)
    {
        for (int i = 0; i < p.getNumLayers(); ++i)
        {
            set(p, ParamIDs::layerType(i), (float) (int) ParamIDs::LayerType::sub);
            set(p, ParamIDs::layerLevel(i), 1.0f);
        }
    }

    inline void setLimiter(DOOFAudioProcessor& p, bool on, float driveDb = 0.0f, float holdMs = Limiter::kDefaultHoldMs,
                           float releaseMs = Limiter::kDefaultReleaseMs, float lookaheadMs = Limiter::kDefaultLookaheadMs)
    {
        set(p, ParamIDs::limiterOn, on ? 1.0f : 0.0f);
        set(p, ParamIDs::limiterDrive, driveDb);
        set(p, ParamIDs::limiterHold, holdMs);
        set(p, ParamIDs::limiterRelease, releaseMs);
        set(p, ParamIDs::limiterLookahead, lookaheadMs);
    }

    inline float peakOf(const Render& r)
    {
        float peak = 0.0f;
        for (size_t i = 0; i < r.left.size(); ++i)
            peak = std::max({ peak, std::abs(r.left[i]), std::abs(r.right[i]) });
        return peak;
    }

    inline int lookaheadAt44k(float ms) { return Limiter::lookaheadSamples(ms, kSr); }
}

// Phase9ProcessorTest — the limiter as the processor runs it: a new patch's settings and what the
// host sees, the limit, the latency, off and on below the limit, the meters, and the analyzer still
// hearing the Output EQ before the limiter.
class Phase9ProcessorTest : public juce::UnitTest
{
public:
    Phase9ProcessorTest() : juce::UnitTest("Phase9Processor") {}

    void runTest() override
    {
        using namespace Phase9Fixtures;

        beginTest("(a) A new patch: the limiter on at Drive 0 dB, Hold 20 ms, Release 50 ms, Lookahead 2 ms, output level 80%; what the host sees");
        {
            DOOFAudioProcessor p;
            expectEquals(raw(p, ParamIDs::limiterOn), 1.0f);
            expect(juce::exactlyEqual(raw(p, ParamIDs::limiterDrive), 0.0f));
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterHold), 20.0f, 1.0e-4f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterRelease), 50.0f, 1.0e-3f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterLookahead), 2.0f, 1.0e-4f);
            expectWithinAbsoluteError(raw(p, ParamIDs::outputLevel), 0.8f, 1.0e-6f);

            auto* level = p.apvts.getParameter(ParamIDs::outputLevel);
            expectEquals(level->getName(64), juce::String("Output Level"), "Renamed from Sub Gain");
            expectEquals(level->getCurrentValueAsText(), juce::String("-1.9 dB"));
            expectWithinAbsoluteError(level->getValueForText("-6 dB"), 0.5012f, 1.0e-3f);
            expect(juce::exactlyEqual(level->getValueForText("-inf dB"), 0.0f));

            const char* names[] { "Limiter On", "Limiter Drive", "Limiter Hold", "Limiter Release", "Limiter Lookahead" };
            const juce::String ids[] { ParamIDs::limiterOn, ParamIDs::limiterDrive, ParamIDs::limiterHold,
                                       ParamIDs::limiterRelease, ParamIDs::limiterLookahead };
            for (int i = 0; i < 5; ++i)
            {
                auto* param = p.apvts.getParameter(ids[i]);
                expectEquals(param->getName(64), juce::String(names[i]));
                expect(param->isAutomatable() == (ids[i] != ParamIDs::limiterLookahead),
                       ids[i] + ": automatable unless it moves the latency");
            }
            expect(level->isAutomatable());

            auto* hold = p.apvts.getParameter(ParamIDs::limiterHold);
            expectWithinAbsoluteError(hold->convertTo0to1(20.0f), 0.5f, 1.0e-4f, "20 ms at the centre of the Hold knob");
            expectEquals(hold->getCurrentValueAsText(), juce::String("20.0 ms"));
            expectEquals(p.apvts.getParameter(ParamIDs::limiterRelease)->getText(1.0f, 32), juce::String("1.00 s"));
            expectEquals(p.apvts.getParameter(ParamIDs::limiterDrive)->getText(p.apvts.getParameter(ParamIDs::limiterDrive)->convertTo0to1(6.0f), 32),
                         juce::String("+6.0 dB"));
            expectEquals(p.apvts.getParameter(ParamIDs::limiterLookahead)->getCurrentValueAsText(), juce::String("2.00 ms"));
        }

        beginTest("(b) Five layers at full level, driven 12 dB: no output sample above the output level; off, the same kick is far over it");
        {
            DOOFAudioProcessor on, off;
            for (auto* p : { &on, &off })
                fiveLayersAtFullLevel(*p);
            setLimiter(on, true, 12.0f);
            setLimiter(off, false, 12.0f);

            const auto limited = render(on, 0.5);
            const float level = raw(on, ParamIDs::outputLevel);
            expect(peakOf(limited) <= level, "Peak " + juce::String(peakOf(limited), 6) + " vs the output level " + juce::String(level, 6));
            expectGreaterThan(peakOf(limited), 0.99f * level, "And it reaches it");
            expectGreaterThan(peakOf(render(off, 0.5)), 3.0f * level, "Off: no limit at all (and no drive)");
        }

        beginTest("(c) Latency: the FX's plus the lookahead, the same on or off; a new lookahead is reported by the next poll");
        {
            DOOFAudioProcessor p;
            p.prepareToPlay(kSr, kBlock);
            expectEquals(p.getLatencySamples(), lookaheadAt44k(2.0f), "No FX: the lookahead alone");

            set(p, ParamIDs::limiterOn, 0.0f);
            p.prepareToPlay(kSr, kBlock);
            expectEquals(p.getLatencySamples(), lookaheadAt44k(2.0f), "Off: the same");

            p.setFXSlotModule(kInsertA1, FX::ModuleType::clip);
            set(p, ParamIDs::fxOversampling, 2.0f);
            p.prepareToPlay(kSr, kBlock);
            const int fxLatency = p.getFXEngine().getLatencySamples();
            expectGreaterThan(fxLatency, 0);
            expectEquals(p.getLatencySamples(), fxLatency + lookaheadAt44k(2.0f), "FX + lookahead");

            set(p, ParamIDs::limiterLookahead, 10.0f);
            juce::AudioBuffer<float> buffer(2, kBlock);
            juce::MidiBuffer midi;
            p.processBlock(buffer, midi);   // the audio thread takes it up
            p.updateFXModules();            // the poll reports it
            expectEquals(p.getLatencySamples(), fxLatency + lookaheadAt44k(10.0f), "A new lookahead");
            expectEquals(p.getTotalLatencySamples(), p.getLatencySamples());
        }

        beginTest("(d) Off: the kick exactly as it was, one lookahead later, through the output level");
        {
            DOOFAudioProcessor off, without;
            Phase9Compat::withoutLimiter(without);
            for (auto* p : { &off, &without })
            {
                fiveLayersAtFullLevel(*p);
                set(*p, ParamIDs::outputLevel, 0.5f);
            }
            setLimiter(off, false, 24.0f);   // the drive is bypassed too

            const auto reference = render(without, 0.4);
            const auto delayed = render(off, 0.4);
            const auto shift = (size_t) lookaheadAt44k(2.0f);
            expect(identical(reference.left, delayed.left, shift) && identical(reference.right, delayed.right, shift),
                   "Bit-identical, " + juce::String((int) shift) + " samples later");
        }

        beginTest("(e) On, below the limit: bit-identical to off");
        {
            DOOFAudioProcessor on, off;
            for (auto* p : { &on, &off })
                set(*p, ParamIDs::layerLevel(0), 0.7f);   // the factory kick, well under full scale
            setLimiter(off, false);

            const auto a = render(on, 0.5), b = render(off, 0.5);
            expect(identical(b.left, a.left) && identical(b.right, a.right));
            expect(juce::exactlyEqual(on.getLimiterMeters().take().minGain, 1.0f), "No gain reduction");
        }

        beginTest("(f) The meters through the processor: the output peak is the render's; gain reduction when driven; the clip light when off and hot");
        {
            DOOFAudioProcessor p;
            fiveLayersAtFullLevel(p);
            setLimiter(p, true, 6.0f);
            p.getLimiterMeters().take();
            const auto out = render(p, 0.3);
            const auto reading = p.getLimiterMeters().take();
            float left = 0.0f;
            for (float v : out.left)
                left = std::max(left, std::abs(v));
            expect(juce::exactlyEqual(reading.outputLeft, left), "Output meter = the loudest sample out");
            expectLessThan(reading.minGain, 0.5f, "Gain reduction while limiting");
            expectGreaterThan(reading.input, 1.0f, "Input, after the drive, is over full scale");
            expect(! p.getLimiterMeters().hasClipped(), "On: never clips");

            setLimiter(p, false);
            set(p, ParamIDs::outputLevel, 1.0f);
            render(p, 0.3);
            expect(p.getLimiterMeters().hasClipped(), "Off and hot: the clip light");
            p.getLimiterMeters().clearClip();
            expect(! p.getLimiterMeters().hasClipped());
        }

        beginTest("(g) The analyzer still hears the Output EQ before the limiter");
        {
            DOOFAudioProcessor p;
            fiveLayersAtFullLevel(p);
            setLimiter(p, true, 24.0f);
            Render out;
            const auto carried = renderTapped(p, (int) (0.3 * kSr), { 0 }, kBlock, kBlock, &out);
            float eqOut = 0.0f;
            for (float v : carried.outL)
                eqOut = std::max(eqOut, std::abs(v));
            expectGreaterThan(eqOut, 2.0f, "The tap carries the unlimited EQ output");
            expect(peakOf(out) <= raw(p, ParamIDs::outputLevel), "While the output is limited");
        }
    }
};

static Phase9ProcessorTest phase9ProcessorTest;

// Phase9StateTest — the limiter's settings in a saved state, and how older states load.
class Phase9StateTest : public juce::UnitTest
{
public:
    Phase9StateTest() : juce::UnitTest("Phase9State") {}

    static juce::ValueTree stateOf(DOOFAudioProcessor& p)
    {
        juce::MemoryBlock blob;
        p.getStateInformation(blob);
        return juce::ValueTree::fromXml(*juce::AudioProcessor::getXmlFromBinary(blob.getData(), (int) blob.getSize()));
    }

    static void load(DOOFAudioProcessor& p, const juce::ValueTree& state)
    {
        juce::MemoryBlock blob;
        juce::AudioProcessor::copyXmlToBinary(*state.createXml(), blob);
        p.setStateInformation(blob.getData(), (int) blob.getSize());
    }

    void runTest() override
    {
        using namespace Phase9Fixtures;

        beginTest("(a) Round trip: every limiter setting and the output level restore, and the render nulls");
        {
            DOOFAudioProcessor saved;
            fiveLayersAtFullLevel(saved);
            setLimiter(saved, true, 6.0f, 50.0f, 200.0f, 5.0f);
            set(saved, ParamIDs::outputLevel, 0.5f);
            const auto state = stateOf(saved);
            expectEquals((int) state.getProperty("version"), 7);
            const auto before = render(saved, 0.4);

            DOOFAudioProcessor p;
            setLimiter(p, false, -6.0f, 0.0f, 1.0f, 0.0f);
            load(p, state);
            expectEquals(raw(p, ParamIDs::limiterOn), 1.0f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterDrive), 6.0f, 1.0e-4f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterHold), 50.0f, 1.0e-3f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterRelease), 200.0f, 1.0e-2f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterLookahead), 5.0f, 1.0e-4f);
            expectWithinAbsoluteError(raw(p, ParamIDs::outputLevel), 0.5f, 1.0e-6f);
            const auto after = render(p, 0.4);
            expect(identical(before.left, after.left) && identical(before.right, after.right), "Reloaded render differs");

            // Off saves as off.
            set(saved, ParamIDs::limiterOn, 0.0f);
            DOOFAudioProcessor q;
            load(q, stateOf(saved));
            expectEquals(raw(q, ParamIDs::limiterOn), 0.0f);
        }

        beginTest("(b) A version 6 state loads with the limiter off, its master gain as the output level, the rest at defaults");
        {
            DOOFAudioProcessor writer;
            set(writer, ParamIDs::outputLevel, 0.35f);
            auto state = stateOf(writer);
            state.setProperty("version", 6, nullptr);
            Phase9Compat::stripLimiter(state.getChildWithName(writer.apvts.state.getType()));

            DOOFAudioProcessor p;
            setLimiter(p, true, 12.0f, 80.0f, 500.0f, 8.0f);
            load(p, state);
            expectEquals(raw(p, ParamIDs::limiterOn), 0.0f, "Off: it sounded with no limiter");
            expect(juce::exactlyEqual(raw(p, ParamIDs::limiterDrive), 0.0f));
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterHold), 20.0f, 1.0e-4f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterRelease), 50.0f, 1.0e-3f);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterLookahead), 2.0f, 1.0e-4f);
            expectWithinAbsoluteError(raw(p, ParamIDs::outputLevel), 0.35f, 1.0e-6f, "Its master gain, unchanged");

            // Even one carrying a limiter.on of 1 (no real version 6 state does) loads off.
            auto odd = stateOf(writer);
            odd.setProperty("version", 6, nullptr);
            load(p, odd);
            expectEquals(raw(p, ParamIDs::limiterOn), 0.0f);
        }

        beginTest("(c) Phase 3's unversioned layout loads with the limiter off too");
        {
            DOOFAudioProcessor writer;
            auto state = stateOf(writer);
            state.removeProperty("version", nullptr);
            for (int i = state.getNumChildren(); --i >= 0;)
                if (state.getChild(i).hasType("LAYER"))
                    state.removeChild(i, nullptr);
            Phase9Compat::stripLimiter(state.getChildWithName(writer.apvts.state.getType()));

            DOOFAudioProcessor p;
            load(p, state);
            expectEquals(raw(p, ParamIDs::limiterOn), 0.0f);
        }
    }
};

static Phase9StateTest phase9StateTest;

// Phase9EditorTest — the limiter on screen: the Limiter tab and page, the strip in the tab row on
// every page, the controls' attachments and units, and the meters - what they read from a render,
// how they fall and hold, and the clip light.
class Phase9EditorTest : public juce::UnitTest
{
public:
    Phase9EditorTest() : juce::UnitTest("Phase9Editor") {}

    struct Rig
    {
        DOOFAudioProcessor processor;
        std::unique_ptr<juce::AudioProcessorEditor> owned { processor.createEditor() };
        DOOFAudioProcessorEditor& editor { *dynamic_cast<DOOFAudioProcessorEditor*>(owned.get()) };
        LimiterPage& page { *dynamic_cast<LimiterPage*>(editor.findChildWithID(LimiterPage::pageID)) };
        LimiterMeters::Strip& strip { *dynamic_cast<LimiterMeters::Strip*>(editor.findChildWithID(LimiterMeters::Strip::stripID)) };
    };

    static juce::Component* findDeep(juce::Component& root, const juce::String& id)
    {
        if (root.getComponentID() == id)
            return &root;
        for (auto* child : root.getChildren())
            if (auto* found = findDeep(*child, id))
                return found;
        return nullptr;
    }

    template <typename T>
    static T* find(juce::Component& root, const juce::String& id) { return dynamic_cast<T*>(findDeep(root, id)); }

    static float renderPeakDb(const std::vector<float>& x)
    {
        float peak = 0.0f;
        for (float v : x)
            peak = std::max(peak, std::abs(v));
        return LimiterMeters::toDb(peak);
    }

    void runTest() override
    {
        using namespace Phase9Fixtures;
        using Page = DOOFAudioProcessorEditor::Page;

        beginTest("(a) The Limiter tab after EQ shows the Limiter page and only it; the other tabs take it away");
        {
            Rig r;
            auto* eqTab = find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::eqTabID);
            auto* tab = find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::limiterTabID);
            expect(tab != nullptr && eqTab != nullptr);
            if (tab == nullptr || eqTab == nullptr)
                return;
            expectEquals(tab->getButtonText(), juce::String("Limiter"));
            expectEquals(tab->getX(), eqTab->getRight() + 4, "Next after EQ");

            expect(! r.page.isVisible());
            tab->triggerClick();
            juce::MessageManager::getInstance()->runDispatchLoopUntil(20);
            expect(r.editor.getPage() == Page::limiter);
            expect(r.page.isVisible() && tab->getToggleState());
            expect(! findDeep(r.editor, FXPage::pageID)->isVisible() && ! findDeep(r.editor, EQPage::pageID)->isVisible());
            expect(r.page.getBounds() == r.editor.getLocalBounds().withTrimmedTop(28), "Everything under the tab row: " + r.page.getBounds().toString());

            for (auto other : { Page::edit, Page::fx, Page::eq })
            {
                r.editor.showPage(other);
                expect(! r.page.isVisible());
                r.editor.showPage(Page::limiter);
                expect(r.page.isVisible());
            }
        }

        beginTest("(b) The strip sits in the tab row on every page, between the tabs and Save/Load, and its On switch is the limiter's");
        {
            Rig r;
            auto* tab = find<juce::TextButton>(r.editor, DOOFAudioProcessorEditor::limiterTabID);
            const auto strip = r.strip.getBounds();
            expect(strip.getY() >= 0 && strip.getBottom() <= 28, "In the tab row");
            expect(strip.getX() >= tab->getRight(), "After the tabs");
            for (auto* child : r.editor.getChildren())
                if (auto* button = dynamic_cast<juce::TextButton*>(child); button != nullptr && button->getButtonText().startsWith("Save"))
                    expect(strip.getRight() <= button->getX(), "Before Save/Load");
            for (auto* id : { LimiterMeters::Strip::onID, LimiterMeters::Strip::reductionID, LimiterMeters::Strip::outputLeftID,
                              LimiterMeters::Strip::outputRightID, LimiterMeters::Strip::clipID })
            {
                auto* c = findDeep(r.strip, id);
                expect(c != nullptr && ! c->getBounds().isEmpty() && r.strip.getLocalBounds().contains(c->getBounds()), juce::String(id) + " laid out");
            }

            for (auto page : { Page::edit, Page::fx, Page::eq, Page::limiter })
            {
                r.editor.showPage(page);
                expect(r.strip.isVisible(), "On every page");
            }

            auto* on = find<juce::ToggleButton>(r.strip, LimiterMeters::Strip::onID);
            expect(on->getToggleState(), "On, as a new patch is");
            on->setToggleState(false, juce::sendNotificationSync);
            expectEquals(raw(r.processor, ParamIDs::limiterOn), 0.0f, "The switch turns the limiter off");
            set(r.processor, ParamIDs::limiterOn, 1.0f);
            expect(on->getToggleState(), "And follows the host");
            expect(find<juce::ToggleButton>(r.page, LimiterPage::onID)->getToggleState(), "As does the page's");
        }

        beginTest("(c) The page's controls drive their parameters and read in their units");
        {
            Rig r;
            r.editor.showPage(Page::limiter);
            auto* drive = find<juce::Slider>(r.page, LimiterPage::driveID);
            auto* output = find<juce::Slider>(r.page, LimiterPage::outputID);
            auto* hold = find<juce::Slider>(r.page, LimiterPage::holdID);
            auto* release = find<juce::Slider>(r.page, LimiterPage::releaseID);
            auto* lookahead = find<juce::Slider>(r.page, LimiterPage::lookaheadID);
            expect(drive && output && hold && release && lookahead);
            if (! (drive && output && hold && release && lookahead))
                return;

            for (auto* knob : { drive, output, hold, release, lookahead })
                expect(! knob->getBounds().isEmpty() && r.page.getLocalBounds().contains(knob->getBounds()), knob->getComponentID());

            expectEquals(output->getTextFromValue(output->getValue()), juce::String("-1.9 dB"));
            expectEquals(drive->getTextFromValue(drive->getValue()), juce::String("0.0 dB"));
            expectEquals(hold->getTextFromValue(hold->getValue()), juce::String("20.0 ms"));
            expectEquals(release->getTextFromValue(release->getValue()), juce::String("50.0 ms"));
            expectEquals(lookahead->getTextFromValue(lookahead->getValue()), juce::String("2.00 ms"));

            drive->setValue(6.0, juce::sendNotificationSync);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::limiterDrive), 6.0f, 1.0e-4f);
            expectEquals(drive->getTextFromValue(drive->getValue()), juce::String("+6.0 dB"));
            output->setValue(0.5, juce::sendNotificationSync);
            expectWithinAbsoluteError(raw(r.processor, ParamIDs::outputLevel), 0.5f, 1.0e-6f);
            expectEquals(output->getTextFromValue(output->getValue()), juce::String("-6.0 dB"));
            release->setValue(1000.0, juce::sendNotificationSync);
            expectEquals(release->getTextFromValue(release->getValue()), juce::String("1.00 s"));

            set(r.processor, ParamIDs::limiterHold, 50.0f);
            expectWithinAbsoluteError((float) hold->getValue(), 50.0f, 1.0e-3f, "Follows the host");
            set(r.processor, ParamIDs::limiterLookahead, 10.0f);
            expectEquals(lookahead->getTextFromValue(lookahead->getValue()), juce::String("10.0 ms"));
        }

        beginTest("(d) The meters read the render: Output its loudest sample per side, Input and Gain Reduction what the limiter saw and did");
        {
            Rig r;
            fiveLayersAtFullLevel(r.processor);
            setLimiter(r.processor, true, 12.0f);
            r.editor.showPage(Page::limiter);
            const auto out = render(r.processor, 0.3);
            r.editor.tickMeters(1.0 / 30.0);

            const auto& display = r.editor.getMeterDisplay();
            expectWithinAbsoluteError(display.outputDb(0), renderPeakDb(out.left), 0.01f);
            expectWithinAbsoluteError(display.outputDb(1), renderPeakDb(out.right), 0.01f);
            expectWithinAbsoluteError(display.outputDb(0), LimiterMeters::toDb(0.8f), 0.05f, "At the output level: the limit");
            expectGreaterThan(display.inputDb(), 12.0f, "Driven well over full scale");
            expectLessThan(display.reductionDb(), -12.0f, "Deep reduction");

            auto* stripLeft = find<LimiterMeters::Bar>(r.strip, LimiterMeters::Strip::outputLeftID);
            auto* stripReduction = find<LimiterMeters::Bar>(r.strip, LimiterMeters::Strip::reductionID);
            auto* pageLeft = find<LimiterMeters::Bar>(r.page, LimiterPage::outputLeftMeterID);
            auto* pageInput = find<LimiterMeters::Bar>(r.page, LimiterPage::inputMeterID);
            expectWithinAbsoluteError(stripLeft->getShownDb(), display.outputDb(0), 0.03f, "The strip shows it");
            expectWithinAbsoluteError(stripReduction->getShownDb(), display.reductionDb(), 0.03f);
            expectWithinAbsoluteError(pageLeft->getShownDb(), display.outputDb(0), 0.03f, "The page shows it");
            expectWithinAbsoluteError(pageInput->getShownDb(), display.inputDb(), 0.03f);

            const float heldOut = std::max(display.outputHoldDb(0), display.outputHoldDb(1));
            expectEquals(find<juce::Label>(r.page, LimiterPage::outputReadoutID)->getText(), Limiter::decibelText(heldOut));
            expectEquals(find<juce::Label>(r.page, LimiterPage::outputReadoutID)->getText(), juce::String("-1.9 dB"));
            expectEquals(find<juce::Label>(r.page, LimiterPage::reductionReadoutID)->getText(), Limiter::decibelText(display.reductionHoldDb()));
        }

        beginTest("(e) Then silence: the bars fall at 20 dB a second; the peak hold stays 1.5 s, then drops to the bar");
        {
            Rig r;
            fiveLayersAtFullLevel(r.processor);
            setLimiter(r.processor, true, 12.0f);
            render(r.processor, 0.3);
            r.editor.tickMeters(1.0 / 30.0);
            const auto& display = r.editor.getMeterDisplay();
            const float peak = display.outputDb(0), reduction = display.reductionDb();

            r.editor.tickMeters(0.5);
            expectWithinAbsoluteError(display.outputDb(0), peak - 10.0f, 1.0e-3f);
            expectWithinAbsoluteError(display.reductionDb(), reduction + 10.0f, 1.0e-3f, "Gain reduction returns at the same rate");
            expectWithinAbsoluteError(display.outputHoldDb(0), peak, 1.0e-6f, "Held");

            r.editor.tickMeters(0.9);
            expectWithinAbsoluteError(display.outputHoldDb(0), peak, 1.0e-6f, "Still held at 1.4 s");
            r.editor.tickMeters(0.2);
            expectWithinAbsoluteError(display.outputHoldDb(0), peak - 32.0f, 1.0e-3f, "At 1.6 s, down to the bar");

            r.editor.tickMeters(5.0);
            expect(display.outputDb(0) < LimiterMeters::kLevelBottomDb && display.outputHoldDb(0) < LimiterMeters::kLevelBottomDb, "Empty");
            expect(juce::exactlyEqual(display.reductionDb(), 0.0f), "No reduction");
            r.editor.showPage(Page::limiter);
            expectEquals(find<juce::Label>(r.page, LimiterPage::outputReadoutID)->getText(), juce::String("-inf"), "Shown on arrival, not a poll later");
            expectEquals(find<juce::Label>(r.page, LimiterPage::reductionReadoutID)->getText(), juce::String("0.0 dB"));
        }

        beginTest("(f) The clip light: lit by an output over 0 dBFS, on the strip and the page alike, until either is clicked; never with the limiter on");
        {
            Rig r;
            fiveLayersAtFullLevel(r.processor);
            setLimiter(r.processor, true, 24.0f);
            set(r.processor, ParamIDs::outputLevel, 1.0f);
            r.editor.showPage(Page::limiter);
            auto* stripClip = find<LimiterMeters::ClipLight>(r.strip, LimiterMeters::Strip::clipID);
            auto* pageClip = find<LimiterMeters::ClipLight>(r.page, LimiterPage::clipID);

            render(r.processor, 0.3);
            r.editor.tickMeters(1.0 / 30.0);
            expect(! stripClip->isLit() && ! pageClip->isLit(), "On, at full scale and driven 24 dB: no clip");

            set(r.processor, ParamIDs::limiterOn, 0.0f);
            render(r.processor, 0.3);
            r.editor.tickMeters(1.0 / 30.0);
            expect(stripClip->isLit() && pageClip->isLit(), "Off and hot: lit on both");

            render(r.processor, 0.05);   // nothing after the kick's start... still over: stays lit
            r.editor.tickMeters(3.0);
            expect(stripClip->isLit(), "Latched");

            const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(), {}, juce::ModifierKeys(), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                         stripClip, stripClip, juce::Time::getCurrentTime(), {}, juce::Time::getCurrentTime(), 1, false);
            stripClip->mouseDown(click);
            expect(! stripClip->isLit() && ! r.processor.getLimiterMeters().hasClipped(), "Cleared by a click");
            r.editor.tickMeters(1.0 / 30.0);
            expect(! pageClip->isLit(), "On the page too");
        }

        beginTest("(g) While the Limiter page is hidden only the strip redraws; the page catches up when shown");
        {
            Rig r;
            fiveLayersAtFullLevel(r.processor);
            auto* pageLeft = find<LimiterMeters::Bar>(r.page, LimiterPage::outputLeftMeterID);
            const float before = pageLeft->getShownDb();
            render(r.processor, 0.2);
            r.editor.tickMeters(1.0 / 30.0);
            expect(juce::exactlyEqual(pageLeft->getShownDb(), before), "Hidden: untouched");
            expectWithinAbsoluteError(find<LimiterMeters::Bar>(r.strip, LimiterMeters::Strip::outputLeftID)->getShownDb(),
                                      r.editor.getMeterDisplay().outputDb(0), 0.03f, "The strip moved");
            r.editor.showPage(Page::limiter);
            expectWithinAbsoluteError(pageLeft->getShownDb(), r.editor.getMeterDisplay().outputDb(0), 0.03f);
        }
    }
};

static Phase9EditorTest phase9EditorTest;

// ── Phase 9 verify: §6's list, end to end through the real processor ──────────

namespace Phase9VerifyFixtures
{
    using namespace Phase9Fixtures;

    // Renders `seconds` at `rate`: prepared for `prepared`-sample blocks but called with `block`
    // (more, when the host breaks its word). A note every `noteEvery` samples from sample 0; just one
    // at 0 when it is 0; none when negative. perBlock(startSample) runs before each block, for
    // automation; after(n) after it. prepare = false carries on from where the last render left off.
    inline Render renderAt(DOOFAudioProcessor& p, double rate, double seconds, int block, int prepared,
                           int noteEvery = 0, const std::function<void(int)>& perBlock = nullptr,
                           const std::function<void(int)>& after = nullptr, bool prepare = true)
    {
        if (prepare)
            p.prepareToPlay(rate, prepared);
        const int total = (int) (seconds * rate);
        Render out;
        out.left.reserve((size_t) total);
        out.right.reserve((size_t) total);
        juce::AudioBuffer<float> storage(2, block);
        juce::MidiBuffer midi;
        for (int start = 0; start < total; start += block)
        {
            if (perBlock)
                perBlock(start);
            const int n = juce::jmin(block, total - start);
            juce::AudioBuffer<float> buffer(storage.getArrayOfWritePointers(), 2, n);
            midi.clear();
            if (noteEvery > 0)
            {
                for (int at = ((start + noteEvery - 1) / noteEvery) * noteEvery; at < start + n; at += noteEvery)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), at - start);
            }
            else if (noteEvery == 0 && start == 0)
            {
                midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
            }
            p.processBlock(buffer, midi);
            out.left.insert(out.left.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + n);
            out.right.insert(out.right.end(), buffer.getReadPointer(1), buffer.getReadPointer(1) + n);
            if (after)
                after(n);
        }
        return out;
    }

    inline float peak(const std::vector<float>& x, size_t from = 0, size_t to = SIZE_MAX)
    {
        float worst = 0.0f;
        for (size_t i = from; i < std::min(to, x.size()); ++i)
            worst = std::max(worst, std::abs(x[i]));
        return worst;
    }

    inline float worstStep(const std::vector<float>& x, size_t from)
    {
        float worst = 0.0f;
        for (size_t i = std::max<size_t>(1, from); i < x.size(); ++i)
            worst = std::max(worst, std::abs(x[i] - x[i - 1]));
        return worst;
    }

    // Hann-windowed Goertzel amplitude at exactly hz over [fromSec, toSec), at any rate.
    inline double amplitudeAtRate(const std::vector<float>& x, double rate, double hz, double fromSec, double toSec)
    {
        const int start = (int) (fromSec * rate), length = (int) ((toSec - fromSec) * rate);
        const double coeff = 2.0 * std::cos(juce::MathConstants<double>::twoPi * hz / rate);
        double s1 = 0.0, s2 = 0.0, windowSum = 0.0;
        for (int i = 0; i < length; ++i)
        {
            const double w = 0.5 - 0.5 * std::cos(juce::MathConstants<double>::twoPi * i / (length - 1));
            windowSum += w;
            const double s0 = w * x[(size_t) (start + i)] + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        return 2.0 * std::sqrt(juce::jmax(0.0, power)) / windowSum;
    }

    // Total harmonic distortion in percent, harmonics 2-10 below Nyquist.
    inline double thdPercent(const std::vector<float>& x, double rate, double hz, double fromSec, double toSec)
    {
        const double fundamental = amplitudeAtRate(x, rate, hz, fromSec, toSec);
        double sum = 0.0;
        for (int h = 2; h <= 10 && hz * h < 0.45 * rate; ++h)
            sum += std::pow(amplitudeAtRate(x, rate, hz * h, fromSec, toSec), 2.0);
        return 100.0 * std::sqrt(sum) / fundamental;
    }

    // Layer 1 a single burst: hz for the first `ms` milliseconds, falling to silence.
    inline void burst(DOOFAudioProcessor& p, double hz, double ms)
    {
        auto& l = p.getLayer(0);
        l.pitchModel.setState(juce::ValueTree(EnvelopeIDs::envelopeType));
        l.ampModel.setState(juce::ValueTree(EnvelopeIDs::envelopeType));
        l.pitchModel.addNode(0.0, hz);
        l.pitchModel.addNode(3.9, hz);
        l.pitchModel.setLength(3.9);
        l.ampModel.addNode(0.0, 1.0);
        l.ampModel.addNode(ms / 1000.0, 0.0);
        l.ampModel.addNode(3.9, 0.0);
        l.ampModel.setLength(3.9);
    }

    inline double db(double gain) { return 20.0 * std::log10(gain); }
}

// Phase9VerifyTest — §6's Phase 9 verify list, the nine thresholds fixed before the build, end to end
// through the real processor (the engine on its own is LimiterTests):
//   1 the limit is never passed      2 latency                 3 transparent below the limit
//   4 the bass                       5 hold and release        6 older presets and sessions
//   7 click-free                     8 the meters              9 CPU, no allocation, no waiting
class Phase9VerifyTest : public juce::UnitTest
{
public:
    Phase9VerifyTest() : juce::UnitTest("Phase9Verify") {}

    void runTest() override
    {
        testLimitNeverPassed();
        testLatency();
        testTransparentBelowTheLimit();
        testBass();
        testHoldAndRelease();
        testOlderPresetsAndSessions();
        testClickFree();
        testMeters();
        testNoAllocationNoWaiting();
        testCpu();
    }

private:
   #if JUCE_DEBUG
    static constexpr bool kFull = false;
   #else
    static constexpr bool kFull = true;
   #endif

    void testLimitNeverPassed()
    {
        beginTest("1. The limit is never passed: no sample over the output level, exactly, at every rate, Drive, Release, Hold, Lookahead, output level and block size, on kicks through Clip, sines and a square");
        using namespace Phase9VerifyFixtures;

        enum class Signal { kick, sine, square };
        const Signal signals[] { Signal::kick, Signal::sine, Signal::square };
        DOOFAudioProcessor processors[3];
        for (int s = 0; s < 3; ++s)
        {
            auto& p = processors[s];
            if (signals[s] == Signal::kick)
            {
                fiveLayersAtFullLevel(p);
                p.setFXSlotModule(kMaster1, FX::ModuleType::clip);
            }
            else
            {
                steadyTone(p, 0, 100.0);
                if (signals[s] == Signal::square)
                {
                    p.setFXSlotModule(kMaster1, FX::ModuleType::clip);
                    setControl(p, kMaster1, 0, 36.0f);   // Clip's Drive at the top: a full-scale square
                }
            }
        }

        const std::vector<double> rates = kFull ? std::vector<double> { 44100.0, 48000.0, 96000.0 } : std::vector<double> { 48000.0 };
        const std::vector<float> drives = kFull ? std::vector<float> { 0.0f, 12.0f, 24.0f } : std::vector<float> { 0.0f, 24.0f };
        const std::vector<float> releases = kFull ? std::vector<float> { 1.0f, 50.0f, 1000.0f } : std::vector<float> { 1.0f, 1000.0f };
        const std::vector<float> holds = kFull ? std::vector<float> { 0.0f, 20.0f, 100.0f } : std::vector<float> { 0.0f, 100.0f };
        const std::vector<float> lookaheads = kFull ? std::vector<float> { 0.0f, 2.0f, 10.0f } : std::vector<float> { 0.0f, 10.0f };
        const float gliding = -1.0f;
        const std::vector<float> outputs = kFull ? std::vector<float> { 0.0f, 0.8f, juce::Decibels::decibelsToGain(-12.0f), gliding }
                                                 : std::vector<float> { 0.8f, gliding };
        const int blockSizes[] { 1, 37, 512, 2048 };   // 2048: called with more than the announced 512
        const double sineHz[] { 30.0, 200.0, 1000.0, 5000.0, 15000.0 };

        int runs = 0, failures = 0, combo = 0;
        std::int64_t clamped = 0;
        double closest = 0.0;   // the loudest sample as a fraction of its limit
        juce::String firstFailure;

        for (double rate : rates)
          for (float drive : drives)
            for (float release : releases)
              for (float hold : holds)
                for (float lookahead : lookaheads)
                  for (float output : outputs)
                  {
                      const int block = blockSizes[combo % 4];
                      const int prepared = block == 2048 ? 512 : block;
                      ++combo;

                      for (int s = 0; s < 3; ++s)
                      {
                          auto& p = processors[s];
                          setLimiter(p, true, drive, hold, release, lookahead);
                          if (signals[s] == Signal::sine)
                              steadyTone(p, 0, sineHz[combo % 5]);
                          set(p, ParamIDs::outputLevel, juce::exactlyEqual(output, gliding) ? 0.8f : output);

                          // Gliding: between -1.9 dB and -12 dB every 10 ms, so it is always on the move.
                          float lastSet = -2.0f;
                          std::function<void(int)> automate;
                          if (juce::exactlyEqual(output, gliding))
                              automate = [&p, &lastSet, rate](int start)
                              {
                                  const float level = ((int) (start / (rate * 0.01))) % 2 == 0 ? 0.8f : 0.25f;
                                  if (! juce::exactlyEqual(level, lastSet))
                                      set(p, ParamIDs::outputLevel, lastSet = level);
                              };

                          const double seconds = block == 1 ? 0.08 : 0.2;
                          const auto out = renderAt(p, rate, seconds, block, prepared,
                                                    signals[s] == Signal::kick ? (int) (0.03 * rate) : 0, automate);
                          const float limit = juce::exactlyEqual(output, gliding) ? 0.8f : output;
                          const float loudest = std::max(peak(out.left), peak(out.right));
                          ++runs;
                          clamped += p.getLimiter().getClampedCount() > 0 ? 1 : 0;
                          if (limit > 0.0f)
                              closest = std::max(closest, (double) loudest / limit);
                          if (! (loudest <= limit))
                          {
                              if (failures++ == 0)
                                  firstFailure = "signal " + juce::String(s) + " at " + juce::String(rate) + " Hz, drive " + juce::String(drive)
                                                 + ", release " + juce::String(release) + ", hold " + juce::String(hold) + ", lookahead "
                                                 + juce::String(lookahead) + ", output " + juce::String(output) + ", block " + juce::String(block)
                                                 + ": " + juce::String(loudest, 8) + " over " + juce::String(limit, 8);
                          }
                      }
                  }

        logMessage("  " + juce::String(runs) + " runs" + (kFull ? "" : " (Debug: a reduced set; the optimised build runs every combination)")
                   + "; the loudest sample reached " + juce::String(closest, 7) + " of its limit; the final clamp acted in "
                   + juce::String(clamped) + " runs");
        expectEquals(failures, 0, firstFailure);
        expectEquals(clamped, (std::int64_t) 0, "The gain keeps the limit; the clamp is never what does");
        expectGreaterThan(closest, 0.999, "And the limit is reached, not undershot");
        for (auto& p : processors)
            expect(! p.getLimiterMeters().hasClipped(), "Never over 0 dBFS, so never the clip light");
    }

    void testLatency()
    {
        beginTest("2. Latency: the FX's plus the lookahead, on or off, oversampled FX too; a note's first sample comes out exactly there; a new lookahead is reported by the next poll");
        using namespace Phase9VerifyFixtures;

        for (double rate : { 44100.0, 48000.0, 96000.0 })
            for (bool withFX : { false, true })
                for (float lookahead : { 0.0f, 2.0f, 10.0f })
                {
                    DOOFAudioProcessor reference, on, off;
                    Phase9Compat::withoutLimiter(reference);
                    for (auto* p : { &reference, &on, &off })
                    {
                        set(*p, ParamIDs::layerLevel(0), 0.5f);   // well under the limit
                        if (withFX)
                        {
                            p->setFXSlotModule(kMaster1, FX::ModuleType::clip);
                            setControl(*p, kMaster1, 0, 0.0f);    // no drive: linear at this level
                            set(*p, ParamIDs::fxOversampling, 2.0f);
                        }
                    }
                    setLimiter(on, true, 0.0f, 20.0f, 50.0f, lookahead);
                    setLimiter(off, false, 0.0f, 20.0f, 50.0f, lookahead);

                    const auto ref = renderAt(reference, rate, 0.3, 512, 512);
                    const auto a = renderAt(on, rate, 0.3, 512, 512);
                    const auto b = renderAt(off, rate, 0.3, 512, 512);
                    const int fx = reference.getLatencySamples();
                    const int expected = fx + Limiter::lookaheadSamples(lookahead, rate);
                    const auto label = juce::String(rate) + " Hz, " + (withFX ? "Clip at 4x" : "no FX") + ", lookahead " + juce::String(lookahead) + " ms";
                    if (withFX)
                        expectGreaterThan(fx, 0, label);
                    expectEquals(on.getLatencySamples(), expected, label + ": on");
                    expectEquals(off.getLatencySamples(), expected, label + ": off");

                    const auto shift = (size_t) (expected - fx);
                    expect(identical(ref.left, a.left, shift) && identical(ref.right, a.right, shift), label + ": on, the same kick exactly that late");
                    expect(identical(ref.left, b.left, shift) && identical(ref.right, b.right, shift), label + ": off, likewise");

                    size_t first = 0;
                    while (first < ref.left.size() && juce::exactlyEqual(ref.left[first], 0.0f))
                        ++first;
                    size_t firstOn = 0;
                    while (firstOn < a.left.size() && juce::exactlyEqual(a.left[firstOn], 0.0f))
                        ++firstOn;
                    expectEquals((int) firstOn, (int) first + (int) shift, label + ": the first sample");
                }

        for (double rate : { 44100.0, 48000.0, 96000.0 })
        {
            DOOFAudioProcessor p;
            p.setFXSlotModule(kMaster1, FX::ModuleType::clip);
            p.prepareToPlay(rate, 512);
            const int fx = p.getFXEngine().getLatencySamples();
            set(p, ParamIDs::limiterLookahead, 10.0f);
            juce::AudioBuffer<float> buffer(2, 512);
            juce::MidiBuffer midi;
            p.processBlock(buffer, midi);
            p.updateFXModules();
            expectEquals(p.getLatencySamples(), fx + Limiter::lookaheadSamples(10.0, rate), "By the next poll at " + juce::String(rate) + " Hz");
        }
    }

    void testTransparentBelowTheLimit()
    {
        beginTest("3. Transparent below the limit: a kick that never reaches it is bit-identical with the limiter on or off");
        using namespace Phase9VerifyFixtures;

        int cases = 0;
        for (bool withEQ : { false, true })
            for (float release : { 1.0f, 50.0f, 1000.0f })
                for (float hold : { 0.0f, 20.0f, 100.0f })
                    for (float lookahead : { 0.0f, 2.0f, 10.0f })
                        for (float output : { 1.0f, 0.8f, 0.25f })
                        {
                            DOOFAudioProcessor on, off;
                            for (auto* p : { &on, &off })
                            {
                                set(*p, ParamIDs::layerLevel(0), 0.7f);
                                set(*p, ParamIDs::outputLevel, output);
                                if (withEQ)
                                    setBand(*p, 1, OutputEQ::BandType::bell, 60.0f, 3.0f);
                            }
                            setLimiter(on, true, 0.0f, hold, release, lookahead);
                            setLimiter(off, false, 0.0f, hold, release, lookahead);

                            const int block = cases % 2 == 0 ? 37 : 512;
                            const auto a = renderAt(on, 48000.0, 0.4, block, block, (int) (0.1 * 48000.0));
                            const auto b = renderAt(off, 48000.0, 0.4, block, block, (int) (0.1 * 48000.0));
                            expectLessThan(std::max(peak(b.left), peak(b.right)) / output, 1.0f, "A valid case: under the limit");
                            expect(identical(b.left, a.left) && identical(b.right, a.right),
                                   "Release " + juce::String(release) + ", hold " + juce::String(hold) + ", lookahead " + juce::String(lookahead)
                                   + ", output " + juce::String(output) + (withEQ ? ", EQ" : ""));
                            ++cases;
                        }
        logMessage("  " + juce::String(cases) + " settings, every one bit-identical");
    }

    void testBass()
    {
        beginTest("4. The bass: Hold 20 ms or more, 30/40/60/100 Hz sines 6 dB over the limit - ripple under 0.1 dB and added THD under 0.1% at every Release (Hold 0 reported)");
        using namespace Phase9VerifyFixtures;
        constexpr double rate = 48000.0;
        const double from = 0.5, to = 1.1;

        for (double hz : { 30.0, 40.0, 60.0, 100.0 })
        {
            DOOFAudioProcessor p;
            steadyTone(p, 0, hz);
            set(p, ParamIDs::outputLevel, 1.0f);

            // The tone's own level at the limiter, and its own distortion, with the limiter off.
            setLimiter(p, false);
            const auto dry = renderAt(p, rate, to + 0.05, 512, 512);
            const float level = peak(dry.left, (size_t) (from * rate), (size_t) (to * rate));
            const float driveDb = (float) db(2.0 / level);   // 6.02 dB over the limit
            const double dryThd = thdPercent(dry.left, rate, hz, from, to);

            for (float hold : { 0.0f, 20.0f, 50.0f, 100.0f })
            {
                double worstRipple = 0.0, worstThd = 0.0;
                for (float release : { 1.0f, 10.0f, 50.0f, 200.0f, 1000.0f })
                {
                    setLimiter(p, true, driveDb, hold, release);
                    const auto out = renderAt(p, rate, to + 0.05, 512, 512);

                    // The gain applied, wherever the tone is big enough to read it from.
                    double lowest = 1.0e9, highest = 0.0;
                    const double drive = juce::Decibels::decibelsToGain((double) driveDb);
                    for (size_t i = (size_t) (from * rate); i < (size_t) (to * rate); ++i)
                        if (std::abs(dry.left[i]) > 0.5f * level)
                        {
                            const double gain = (double) out.left[i] / (drive * dry.left[i]);
                            lowest = std::min(lowest, gain);
                            highest = std::max(highest, gain);
                        }
                    worstRipple = std::max(worstRipple, db(highest / lowest));
                    worstThd = std::max(worstThd, thdPercent(out.left, rate, hz, from, to) - dryThd);
                }

                const auto line = juce::String(hz, 0) + " Hz, Hold " + juce::String(hold, 0) + " ms: worst ripple " + juce::String(worstRipple, 4)
                                  + " dB, added THD " + juce::String(worstThd, 4) + "%";
                logMessage("  " + line);
                if (hold >= 20.0f)
                {
                    expectLessThan(worstRipple, 0.1, line);
                    expectLessThan(worstThd, 0.1, line);
                }
            }
        }
    }

    void testHoldAndRelease()
    {
        beginTest("5. Hold and Release: after a single peak the reduction holds for the Hold time within 0.1 ms, then shrinks to 37% of its depth (in dB) in the Release time within 5%");
        using namespace Phase9VerifyFixtures;
        constexpr double rate = 48000.0;

        struct Case { float holdMs, releaseMs; };
        const std::vector<Case> cases = kFull ? std::vector<Case> { { 0.0f, 10.0f }, { 20.0f, 50.0f }, { 50.0f, 200.0f }, { 100.0f, 1000.0f } }
                                              : std::vector<Case> { { 20.0f, 50.0f }, { 50.0f, 200.0f } };
        for (const auto& c : cases)
        {
            DOOFAudioProcessor p;
            burst(p, 1000.0, 1.0);   // one crest far over the rest
            set(p, ParamIDs::outputLevel, 1.0f);
            setLimiter(p, false);
            const float level = peak(renderAt(p, rate, 0.05, 512, 512).left);

            setLimiter(p, true, (float) db(2.0 / level), c.holdMs, c.releaseMs);
            std::vector<double> gains;
            const double seconds = 0.02 + (c.holdMs + 2.5f * c.releaseMs) / 1000.0;
            gains.reserve((size_t) (seconds * rate));
            renderAt(p, rate, seconds, 1, 1, 0, nullptr, [&](int) { gains.push_back(p.getLimiter().getCurrentGain()); });

            const auto deepest = (size_t) std::distance(gains.begin(), std::min_element(gains.begin(), gains.end()));
            const double depth = db(gains[deepest]);
            expectWithinAbsoluteError(depth, -6.02, 0.05, "Full depth at the peak");

            size_t heldUntil = deepest;
            while (heldUntil + 1 < gains.size() && db(gains[heldUntil + 1]) <= depth + 1.0e-9)
                ++heldUntil;
            const double heldMs = 1000.0 * (double) (heldUntil - deepest) / rate;

            size_t released = heldUntil;
            while (released + 1 < gains.size() && db(gains[released]) < depth * std::exp(-1.0))
                ++released;
            const double releaseMs = 1000.0 * (double) (released - heldUntil) / rate;

            logMessage("  Hold " + juce::String(c.holdMs) + " ms held " + juce::String(heldMs, 3) + " ms; Release " + juce::String(c.releaseMs)
                       + " ms reached 37% in " + juce::String(releaseMs, 3) + " ms");
            expectWithinAbsoluteError(heldMs, (double) c.holdMs, 0.1, "Hold " + juce::String(c.holdMs) + " ms");
            expectWithinAbsoluteError(releaseMs, (double) c.releaseMs, 0.05 * c.releaseMs, "Release " + juce::String(c.releaseMs) + " ms");
        }
    }

    // A version 6 state, as Phase 8 saved it, with no limiter parameters. Hot: two layers, one through
    // Clip in Insert A, an EQ bell and a master gain of 0.6 - over 0 dBFS, so a limiter left on would
    // change it. Otherwise the factory patch.
    static juce::MemoryBlock versionSixState(bool hot)
    {
        using namespace Phase9VerifyFixtures;
        DOOFAudioProcessor writer;
        if (hot)
        {
            set(writer, ParamIDs::layerType(1), (float) (int) ParamIDs::LayerType::sub);
            set(writer, ParamIDs::layerRoute(1), (float) (int) FX::Route::insertA);
            writer.setFXSlotModule(kInsertA1, FX::ModuleType::clip);
            setBand(writer, 1, OutputEQ::BandType::bell, 60.0f, 4.0f);
            set(writer, ParamIDs::outputLevel, 0.6f);
        }

        juce::MemoryBlock blob;
        writer.getStateInformation(blob);
        auto state = juce::ValueTree::fromXml(*juce::AudioProcessor::getXmlFromBinary(blob.getData(), (int) blob.getSize()));
        state.setProperty("version", 6, nullptr);
        Phase9Compat::stripLimiter(state.getChildWithName(writer.apvts.state.getType()));
        juce::MemoryBlock old;
        juce::AudioProcessor::copyXmlToBinary(*state.createXml(), old);
        return old;
    }

    void testOlderPresetsAndSessions()
    {
        beginTest("6. Older presets and sessions: a version 6 state loads with the limiter off, its master gain as the output level, the rest at defaults, and renders like Phase 8 one lookahead later - no further from Phase 8 than Phase 8's own rounding (the design's -120 dB is below it: see the dev-log)");
        using namespace Phase9VerifyFixtures;

        // Phase 8's output stage, exactly: the master gain, then the 10 Hz DC blocker, in float.
        auto phaseEight = [](const std::vector<float>& eqOut, double rate, float gain)
        {
            const float r = 1.0f - static_cast<float>(juce::MathConstants<double>::twoPi * 10.0 / rate);
            float x1 = 0.0f, y1 = 0.0f;
            std::vector<float> out(eqOut.size());
            for (size_t i = 0; i < eqOut.size(); ++i)
            {
                const float sample = eqOut[i] * gain;
                const float blocked = sample - x1 + r * y1;
                x1 = sample;
                y1 = blocked;
                out[i] = blocked;
            }
            return out;
        };

        // The same, in exact (double) arithmetic: how far Phase 8's own rounding took it from the maths.
        auto exactly = [](const std::vector<float>& eqOut, double rate, double gain)
        {
            const double r = 1.0 - juce::MathConstants<double>::twoPi * 10.0 / rate;
            double x1 = 0.0, y1 = 0.0;
            std::vector<double> out(eqOut.size());
            for (size_t i = 0; i < eqOut.size(); ++i)
            {
                const double sample = eqOut[i] * gain;
                out[i] = sample - x1 + r * y1;
                x1 = sample;
                y1 = out[i];
            }
            return out;
        };

        auto check = [&](DOOFAudioProcessor& p, const TapRender& tapped, const Render& out, const juce::String& how, float gain, bool hot)
        {
            expectEquals(raw(p, ParamIDs::limiterOn), 0.0f, how + ": off");
            expect(juce::exactlyEqual(raw(p, ParamIDs::limiterDrive), 0.0f), how);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterHold), 20.0f, 1.0e-4f, how);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterRelease), 50.0f, 1.0e-3f, how);
            expectWithinAbsoluteError(raw(p, ParamIDs::limiterLookahead), 2.0f, 1.0e-4f, how);
            expectWithinAbsoluteError(raw(p, ParamIDs::outputLevel), gain, 1.0e-6f, how + ": its master gain");

            const auto L = (size_t) Limiter::lookaheadSamples(2.0, kSr);
            expectEquals(tapped.outL.size(), out.left.size(), how + ": the tap carried every sample");
            const auto left = phaseEight(tapped.outL, kSr, gain), right = phaseEight(tapped.outR, kSr, gain);
            const auto exactLeft = exactly(tapped.outL, kSr, gain), exactRight = exactly(tapped.outR, kSr, gain);
            double worst = 0.0, ownRounding = 0.0;
            float loudest = 0.0f;
            for (size_t i = 0; i + L < out.left.size() && i < left.size(); ++i)
            {
                worst = std::max({ worst, (double) std::abs(out.left[i + L] - left[i]), (double) std::abs(out.right[i + L] - right[i]) });
                ownRounding = std::max({ ownRounding, std::abs(left[i] - exactLeft[i]), std::abs(right[i] - exactRight[i]) });
                loudest = std::max(loudest, std::abs(left[i]));
            }
            expect(peak(out.left, 0, L) == 0.0f && peak(out.right, 0, L) == 0.0f, how + ": silence for the lookahead");

            auto dB = [](double v) { return juce::String(20.0 * std::log10(juce::jmax(1.0e-15, v)), 1) + " dB"; };
            logMessage("  " + how + ": worst difference from Phase 8 " + dB(worst) + "; Phase 8's own rounding (its float output against exact "
                       "arithmetic) " + dB(ownRounding) + "; the kick peaks at " + dB(loudest));
            expectLessThan(worst, ownRounding, how + ": no further from Phase 8 than Phase 8 was from the maths");
            if (hot)
                expectGreaterThan(loudest, 1.0f, how + ": a kick hot enough that a limiter would have changed it");
        };

        for (bool hot : { true, false })
        {
        const auto old = versionSixState(hot);
        const float gain = hot ? 0.6f : 0.8f;
        const juce::String which = hot ? "hot patch" : "factory patch";

        // A session: the host restores the state, then prepares.
        {
            DOOFAudioProcessor p;
            p.setStateInformation(old.getData(), (int) old.getSize());
            Render out;
            const auto tapped = renderTapped(p, (int) (0.5 * kSr), { 0 }, kBlock, kBlock, &out);
            check(p, tapped, out, "Session, " + which, gain, hot);
        }

        // A preset: a .doof file, loaded while the plugin runs.
        {
            const auto file = juce::File::createTempFile(".doof");
            file.replaceWithData(old.getData(), old.getSize());

            DOOFAudioProcessor p;
            p.prepareToPlay(kSr, kBlock);
            juce::AudioBuffer<float> buffer(2, kBlock);
            juce::MidiBuffer none;
            for (int i = 0; i < 8; ++i)
                p.processBlock(buffer, none);

            juce::MemoryBlock loaded;
            expect(file.loadFileAsData(loaded));
            file.deleteFile();
            p.setStateInformation(loaded.getData(), (int) loaded.getSize());

            // The poll installs the preset's module; silence while it and the switch off settle.
            for (int i = 0; i < 40; ++i)
            {
                p.processBlock(buffer, none);
                p.updateFXModules();
            }

            auto& tap = p.getAnalyzerTap();
            tap.setActive(true);
            TapRender tapped;
            Render out;
            std::vector<float> scratch[AnalyzerTap::kNumChannels];
            float* destinations[AnalyzerTap::kNumChannels];
            for (int c = 0; c < AnalyzerTap::kNumChannels; ++c)
            {
                scratch[c].resize((size_t) AnalyzerTap::kCapacity);
                destinations[c] = scratch[c].data();
            }
            for (int start = 0; start < (int) (0.5 * kSr); start += kBlock)
            {
                juce::MidiBuffer midi;
                if (start == 0)
                    midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 0);
                p.processBlock(buffer, midi);
                out.left.insert(out.left.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + kBlock);
                out.right.insert(out.right.end(), buffer.getReadPointer(1), buffer.getReadPointer(1) + kBlock);
                const int count = tap.read(destinations, AnalyzerTap::kCapacity);
                tapped.outL.insert(tapped.outL.end(), scratch[2].begin(), scratch[2].begin() + count);
                tapped.outR.insert(tapped.outR.end(), scratch[3].begin(), scratch[3].begin() + count);
            }
            tap.setActive(false);
            check(p, tapped, out, "Preset, " + which, gain, hot);
        }
        }
    }

    void testClickFree()
    {
        beginTest("7. Click-free: moving Drive, Output, Hold or Release, and switching On/Off, steps no more than the tone's own (x1.5) with the setting held at either end");
        using namespace Phase9VerifyFixtures;
        const auto from = (size_t) (0.1 * kSr);

        struct Change { const char* name; juce::String id; float a, b; };
        const Change changes[] {
            { "Drive", ParamIDs::limiterDrive, 0.0f, 18.0f },
            { "Output", ParamIDs::outputLevel, 1.0f, 0.25f },
            { "Hold", ParamIDs::limiterHold, 0.0f, 100.0f },
            { "Release", ParamIDs::limiterRelease, 1.0f, 1000.0f },
            { "On/Off", ParamIDs::limiterOn, 1.0f, 0.0f },
        };

        for (const auto& change : changes)
        {
            auto prepared = [&](DOOFAudioProcessor& p)
            {
                steadyTone(p, 0, 80.0);
                setLimiter(p, true, 12.0f);
                set(p, ParamIDs::outputLevel, 1.0f);
            };

            float reference = 0.0f;
            for (float held : { change.a, change.b })
            {
                DOOFAudioProcessor p;
                prepared(p);
                set(p, change.id, held);
                reference = std::max(reference, worstStep(renderAt(p, kSr, 0.6, kBlock, kBlock).left, from));
            }

            DOOFAudioProcessor p;
            prepared(p);
            set(p, change.id, change.a);
            const auto out = renderAt(p, kSr, 0.6, kBlock, kBlock, 0, [&](int start)
            {
                set(p, change.id, (start / kBlock / 7) % 2 == 0 ? change.a : change.b);
            });
            const float step = worstStep(out.left, from);
            expectLessThan(step, reference * 1.5f, juce::String(change.name) + ": worst step " + juce::String(step, 5)
                                                   + " vs the tone's own " + juce::String(reference, 5));
        }
    }

    void testMeters()
    {
        beginTest("8. The meters: a full-scale sine reads 0 dB within 0.1 dB; Gain Reduction is the gain applied within 0.1 dB; the clip light latches until cleared");
        using namespace Phase9VerifyFixtures;

        DOOFAudioProcessor p;
        steadyTone(p, 0, 1000.0);
        set(p, ParamIDs::outputLevel, 1.0f);
        setLimiter(p, true, 6.0f);   // held at full scale by the limiter: a full-scale sine
        std::unique_ptr<juce::AudioProcessorEditor> owned { p.createEditor() };
        auto& editor = *dynamic_cast<DOOFAudioProcessorEditor*>(owned.get());

        renderAt(p, kSr, 0.3, kBlock, kBlock);
        editor.tickMeters(10.0);   // the attack's reading, then let it all fall away
        editor.tickMeters(10.0);
        const auto out = renderAt(p, kSr, 0.2, kBlock, kBlock, -1, nullptr, nullptr, false);
        editor.tickMeters(1.0 / 30.0);
        const auto& display = editor.getMeterDisplay();

        expectWithinAbsoluteError(peak(out.left), 1.0f, 1.0e-6f, "A full-scale sine");
        expectWithinAbsoluteError(display.outputDb(0), 0.0f, 0.1f, "Output reads 0 dB");
        expectWithinAbsoluteError(display.outputDb(1), 0.0f, 0.1f);
        const float applied = (float) db(p.getLimiter().getCurrentGain());
        expectWithinAbsoluteError(display.reductionDb(), applied, 0.1f, "Gain reduction is the gain applied");
        expectWithinAbsoluteError(display.inputDb() + display.reductionDb(), display.outputDb(0), 0.1f, "Input less the reduction is the output");
        expect(! p.getLimiterMeters().hasClipped(), "At full scale, not over it");

        setLimiter(p, false, 6.0f);
        set(p, ParamIDs::outputLevel, 1.0f);
        set(p, ParamIDs::layerLevel(0), 1.0f);
        fiveLayersAtFullLevel(p);
        renderAt(p, kSr, 0.2, kBlock, kBlock);
        expect(p.getLimiterMeters().hasClipped(), "Off and over 0 dBFS: lit");
        renderAt(p, kSr, 0.2, kBlock, kBlock, -1);   // no note: silence
        expect(p.getLimiterMeters().hasClipped(), "Latched through silence");
        p.getLimiterMeters().clearClip();
        expect(! p.getLimiterMeters().hasClipped(), "Until cleared");
    }

    void testNoAllocationNoWaiting()
    {
        beginTest("9a. The audio thread never allocates and never waits: every limiter setting moving, the lookahead changing, the meters read continuously from another thread");
        using namespace Phase9VerifyFixtures;
        constexpr double rate = 48000.0;
        const double blockMs = 1000.0 * kBlock / rate;

        DOOFAudioProcessor p;
        fiveLayersAtFullLevel(p);
        p.setFXSlotModule(kMaster1, FX::ModuleType::clip);
        p.prepareToPlay(rate, kBlock);

        std::atomic<bool> running { true };
        std::thread poll([&]
        {
            while (running.load())
            {
                auto reading = p.getLimiterMeters().take();
                juce::ignoreUnused(reading);
                if (p.getLimiterMeters().hasClipped())
                    p.getLimiterMeters().clearClip();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

        juce::AudioBuffer<float> buffer(2, kBlock);
        juce::MidiBuffer silence, hit;
        hit.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8) 100), 17);
        for (int i = 0; i < 4; ++i)
            p.processBlock(buffer, silence);

        const int count = (int) (4.0 * rate) / kBlock;
        std::vector<double> times;
        times.reserve((size_t) count);
        std::int64_t allocations = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < count; ++i)
        {
            // The message thread's work, between blocks (not counted): settings moving.
            set(p, ParamIDs::limiterDrive, (float) (i % 37));
            set(p, ParamIDs::limiterRelease, i % 2 == 0 ? 1.0f : 1000.0f);
            set(p, ParamIDs::limiterHold, (float) (i % 101));
            set(p, ParamIDs::outputLevel, i % 3 == 0 ? 0.3f : 1.0f);
            set(p, ParamIDs::limiterOn, (i / 13) % 2 == 0 ? 1.0f : 0.0f);
            set(p, ParamIDs::limiterLookahead, (float) ((i / 29) % 11));

            std::this_thread::sleep_until(start + std::chrono::microseconds((std::int64_t) (i * blockMs * 1000.0)));
            const auto t0 = juce::Time::getHighResolutionTicks();
            AllocationCounter::reset();
            AllocationCounter::start();
            p.processBlock(buffer, i % 23 == 0 ? hit : silence);
            AllocationCounter::stop();
            allocations += AllocationCounter::count();
            times.push_back(juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0) * 1000.0);
        }
        running = false;
        poll.join();

        const double worst = *std::max_element(times.begin(), times.end());
        logMessage("  " + juce::String(count) + " blocks: worst " + juce::String(worst, 3) + " ms of " + juce::String(blockMs, 1) + " ms, "
                   + juce::String(allocations) + " allocations");
        expectEquals(allocations, (std::int64_t) 0, "No allocation on the audio thread");
       #if ! JUCE_DEBUG
        expectLessThan(worst, 0.5 * blockMs, "No block waited");
       #endif
    }

    void testCpu()
    {
        beginTest("9b. CPU: the limiter under 0.5% of a core at 48 kHz, default and costliest settings; the metering unmeasurable");
        constexpr double rate = 48000.0;
        constexpr int block = 512;
        constexpr double seconds = 10.0;
        const int blocks = (int) (seconds * rate) / block;

        // Hot kicks four times a second: a falling sweep at four times full scale.
        std::vector<float> kick((size_t) (seconds * rate));
        double phase = 0.0;
        for (size_t i = 0; i < kick.size(); ++i)
        {
            const double t = std::fmod((double) i / rate, 0.25);
            phase += juce::MathConstants<double>::twoPi * (50.0 + 150.0 * std::exp(-t / 0.03)) / rate;
            kick[i] = (float) (4.0 * std::exp(-t / 0.2) * std::sin(phase));
        }

        auto time = [&](const std::function<const Limiter::Params&(int)>& paramsFor)
        {
            Limiter::Engine engine;
            engine.prepare(rate, paramsFor(0));
            std::vector<float> left((size_t) block), right((size_t) block);
            double total = 0.0;
            for (int b = 0; b < blocks; ++b)
            {
                std::copy_n(kick.begin() + (std::ptrdiff_t) b * block, block, left.begin());
                std::copy_n(kick.begin() + (std::ptrdiff_t) b * block, block, right.begin());
                const auto& params = paramsFor(b);
                const auto t0 = juce::Time::getHighResolutionTicks();
                engine.process(left.data(), right.data(), block, params);
                total += juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0);
            }
            return 100.0 * total / seconds;
        };

        const Limiter::Params defaults;
        const double typical = time([&](int) -> const Limiter::Params& { return defaults; });

        // Costliest: the longest lookahead and hold, the fastest release, and Drive and the output
        // level always gliding.
        std::array<Limiter::Params, 2> moving;
        for (int s = 0; s < 2; ++s)
        {
            auto& m = moving[(size_t) s];
            m.lookaheadMs = Limiter::kMaxLookaheadMs;
            m.holdMs = Limiter::kMaxHoldMs;
            m.releaseMs = Limiter::kMinReleaseMs;
            m.driveDb = s == 0 ? 24.0f : 6.0f;
            m.outputGain = s == 0 ? 1.0f : 0.3f;
        }
        const double costliest = time([&](int b) -> const Limiter::Params& { return moving[(size_t) ((b / 2) % 2)]; });

        // The metering: one publish per block, the poll's take thirty times a second.
        Limiter::Meters meters;
        const auto t0 = juce::Time::getHighResolutionTicks();
        for (int b = 0; b < blocks; ++b)
        {
            meters.publish(0.5f + 0.001f * (float) (b % 7), 0.9f, 0.4f, 0.4f, false);
            if (b % 3 == 0)
                juce::ignoreUnused(meters.take());
        }
        const double metering = 100.0 * juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - t0) / seconds;

        logMessage("  limiter default " + juce::String(typical, 3) + "% of a core, costliest " + juce::String(costliest, 3)
                   + "%; metering " + juce::String(metering, 5) + "%");
       #if JUCE_DEBUG
        logMessage("  Debug build: measured and reported only; the budget is checked by the optimised build");
       #else
        expectLessThan(typical, 0.5, "Default settings");
        expectLessThan(costliest, 0.5, "Costliest settings");
        expectLessThan(metering, 0.005, "Metering: unmeasurable beside the limiter");
       #endif
    }
};

static Phase9VerifyTest phase9VerifyTest;

// ── Test runner entry point ────────────────────────────────────────────────────

int main()
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    juce::UnitTestRunner runner;
    runner.runAllTests();

    int failures = 0;
    for (int i = 0; i < runner.getNumResults(); ++i)
        failures += runner.getResult(i)->failures;

    return failures > 0 ? 1 : 0;
}


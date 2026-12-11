#pragma once
#include "PluginProcessor.h"
#include "LimiterMeters.h"
#include <array>
#include <memory>

// LimiterPage — the Limiter tab (Phase 9, §4): large Input, Gain Reduction and Output meters with
// the clip light, and every limiter control - On, Drive, Output (the output level), Hold, Release
// and Lookahead. Meters and controls only; a per-hit view is a Phase 12 candidate.
//
// The page reads nothing itself: the editor's poll advances one LimiterMeters::Display and hands it
// to refresh() while the page shows, the same Display the tab row's strip draws.
class LimiterPage : public juce::Component
{
public:
    explicit LimiterPage(DOOFAudioProcessor& processor);
    ~LimiterPage() override;

    void refresh(const LimiterMeters::Display& display);

    static const char* const pageID;
    static const char* const onID;
    static const char* const driveID;
    static const char* const outputID;
    static const char* const holdID;
    static const char* const releaseID;
    static const char* const lookaheadID;
    static const char* const inputMeterID;
    static const char* const reductionMeterID;
    static const char* const outputLeftMeterID;
    static const char* const outputRightMeterID;
    static const char* const clipID;
    static const char* const inputReadoutID;
    static const char* const reductionReadoutID;
    static const char* const outputReadoutID;

    // A held peak as the readouts write it: "-3.2 dB", "+1.0 dB", "-inf" below the meters' floor.
    static juce::String readoutText(float db);

    void paint(juce::Graphics& g) override;
    void resized() override;

private:
    juce::AudioProcessorValueTreeState& apvts;

    juce::Label title { {}, "Limiter" };
    juce::ToggleButton onButton { "On" };

    // The meters, captioned above and read out below.
    juce::Label inputCaption { {}, "Input" }, reductionCaption { {}, "Gain Reduction" }, outputCaption { {}, "Output" };
    LimiterMeters::Bar inputBar { LimiterMeters::Bar::Kind::level, LimiterMeters::kLevelBottomDb, LimiterMeters::kInputTopDb, true };
    LimiterMeters::Bar reductionBar { LimiterMeters::Bar::Kind::reduction, LimiterMeters::kReductionBottomDb, 0.0f, true };
    LimiterMeters::Bar outputLeftBar { LimiterMeters::Bar::Kind::level, LimiterMeters::kLevelBottomDb, LimiterMeters::kOutputTopDb, true };
    LimiterMeters::Bar outputRightBar { LimiterMeters::Bar::Kind::level, LimiterMeters::kLevelBottomDb, LimiterMeters::kOutputTopDb, true };
    LimiterMeters::ClipLight clip;
    juce::Label inputReadout, reductionReadout, outputReadout;

    // The controls, in the order the page lays them out.
    struct Control
    {
        juce::Label caption;
        juce::Slider knob;
        std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;
    };
    std::array<Control, 5> controls;   // Drive, Output, Hold, Release, Lookahead
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> onAttachment;

    juce::Rectangle<int> meterPanel, controlPanel;   // set by resized(), filled by paint()

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(LimiterPage)
};

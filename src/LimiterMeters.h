#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include "Limiter.h"
#include <memory>

// The limiter's meters as the editor shows them (Phase 9): what the poll does with each reading
// (LimiterMeters::Display), and the widgets that draw it - a level bar, the clip light, and the
// compact strip that sits in the tab row on every page. The Limiter page draws the same Display
// larger.
//
// One Display per editor, fed once per poll: Limiter::Meters::take() empties what it returns, so a
// second reader would steal readings from the first.
namespace LimiterMeters
{
    // Scales, in dB. Output and Gain Reduction are the design's; Input reaches higher because the
    // drive exists to push it over the limit, and the large meter should show by how much.
    constexpr float kOutputTopDb = 6.0f;
    constexpr float kInputTopDb = 24.0f;
    constexpr float kLevelBottomDb = -60.0f;
    constexpr float kReductionBottomDb = -24.0f;

    // Up at once, down at kFallDbPerSecond, so a kick's peak stays readable at a ~30 Hz poll. The
    // peak hold keeps the highest value for kHoldSeconds, then drops to the bar.
    constexpr float kFallDbPerSecond = 20.0f;
    constexpr double kHoldSeconds = 1.5;

    // dB for a linear peak, with silence at -infinity (shown as an empty bar).
    float toDb(float linear) noexcept;

    // One meter's movement, in dB. For gain reduction the value is the reduction as a positive
    // number of dB, so "more" is still "up".
    class Ballistics
    {
    public:
        explicit Ballistics(float floorDb) : floor(floorDb), level(floorDb), hold(floorDb) {}

        void update(float newDb, double elapsedSeconds) noexcept;
        void reset() noexcept { level = hold = floor; holdAge = 0.0; }

        float getLevel() const noexcept { return level; }
        float getHold() const noexcept { return hold; }

    private:
        float floor, level, hold;
        double holdAge = 0.0;
    };

    // Everything the meters show, advanced once per poll.
    class Display
    {
    public:
        void update(const Limiter::Meters::Reading& reading, double elapsedSeconds) noexcept;

        // Levels in dB; reduction in dB as a negative number (0 = none).
        float inputDb() const noexcept       { return input.getLevel(); }
        float inputHoldDb() const noexcept   { return input.getHold(); }
        float reductionDb() const noexcept   { return -reduction.getLevel(); }
        float reductionHoldDb() const noexcept { return -reduction.getHold(); }
        float outputDb(int channel) const noexcept     { return output[channel & 1].getLevel(); }
        float outputHoldDb(int channel) const noexcept { return output[channel & 1].getHold(); }

    private:
        Ballistics input { kLevelBottomDb - 1.0f };
        Ballistics reduction { 0.0f };
        Ballistics output[2] { Ballistics { kLevelBottomDb - 1.0f }, Ballistics { kLevelBottomDb - 1.0f } };
    };

    // A bar between two dB values. Vertical bars fill upwards; horizontal ones from the left. A
    // reduction bar fills from the 0 dB end instead (downwards, or from the right), the way gain
    // reduction is usually read.
    class Bar : public juce::Component
    {
    public:
        enum class Kind { level, reduction };

        Bar(Kind kind, float bottomDb, float topDb, bool vertical);

        // Repaints only when what it shows has moved.
        void show(float db, float holdDb, bool drawHold);

        float getShownDb() const noexcept { return shownDb; }
        float getShownHoldDb() const noexcept { return shownHoldDb; }

        void paint(juce::Graphics& g) override;

    private:
        // 0 at bottomDb, 1 at topDb, clamped.
        float proportion(float db) const noexcept;

        Kind kind;
        float bottom, top;
        bool vertical;
        float shownDb = -1000.0f, shownHoldDb = -1000.0f;
        bool holdShown = false;
    };

    // The clip light: lit once any output sample has gone over 0 dBFS, until it is clicked. The latch
    // lives in the processor's meters, so every light shows the same and a click on any clears it.
    class ClipLight : public juce::Component,
                      public juce::SettableTooltipClient
    {
    public:
        explicit ClipLight(Limiter::Meters& meters);

        void refresh();
        bool isLit() const noexcept { return lit; }

        void paint(juce::Graphics& g) override;
        void mouseDown(const juce::MouseEvent&) override;

    private:
        Limiter::Meters& meters;
        bool lit = false;
    };

    // The tab row's share (on every page): the limiter's On switch, the gain reduction, the left and
    // right output and the clip light.
    class Strip : public juce::Component
    {
    public:
        Strip(juce::AudioProcessorValueTreeState& apvts, Limiter::Meters& meters);

        void refresh(const Display& display);

        static const char* const stripID;
        static const char* const onID;
        static const char* const reductionID;
        static const char* const outputLeftID;
        static const char* const outputRightID;
        static const char* const clipID;

        void resized() override;

    private:
        juce::ToggleButton onButton { "Limiter" };
        juce::Label reductionCaption { {}, "GR" };
        Bar reductionBar { Bar::Kind::reduction, kReductionBottomDb, 0.0f, false };
        juce::Label outputCaption { {}, "Out" };
        Bar outputLeft  { Bar::Kind::level, kLevelBottomDb, kOutputTopDb, false };
        Bar outputRight { Bar::Kind::level, kLevelBottomDb, kOutputTopDb, false };
        ClipLight clip;
        std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> onAttachment;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Strip)
    };
}

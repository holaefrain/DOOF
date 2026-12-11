#include "LimiterMeters.h"
#include "ParamIDs.h"

namespace LimiterMeters
{
    namespace
    {
        const juce::Colour trough    { 0xff111111 };
        const juce::Colour levelFill { 0xff4aa3df };
        const juce::Colour overFill  { 0xffe04848 };
        const juce::Colour reductionFill { 0xffe0a030 };
        const juce::Colour holdMark  { 0xfff0e08a };
        const juce::Colour zeroMark  = juce::Colours::white.withAlpha(0.35f);

        // Below every scale, so silence is an empty bar without carrying -infinity around.
        constexpr float kSilenceDb = -100.0f;

        // Smaller moves than this don't repaint: under a tenth of a pixel on the largest bar.
        constexpr float kRepaintDb = 0.02f;

        bool differs(float a, float b) noexcept { return std::abs(a - b) > kRepaintDb; }
    }

    const char* const Strip::stripID       = "limiterStrip";
    const char* const Strip::onID          = "limiterStripOn";
    const char* const Strip::reductionID   = "limiterStripReduction";
    const char* const Strip::outputLeftID  = "limiterStripOutputLeft";
    const char* const Strip::outputRightID = "limiterStripOutputRight";
    const char* const Strip::clipID        = "limiterStripClip";

    float toDb(float linear) noexcept
    {
        return linear > 0.0f ? juce::jmax(kSilenceDb, 20.0f * std::log10(linear)) : kSilenceDb;
    }

    // ── Ballistics ──────────────────────────────────────────────────────────────

    void Ballistics::update(float newDb, double elapsedSeconds) noexcept
    {
        newDb = juce::jmax(floor, newDb);
        const float fallen = level - kFallDbPerSecond * (float) juce::jmax(0.0, elapsedSeconds);
        level = juce::jmax(newDb, fallen, floor);

        if (newDb >= hold)
        {
            hold = newDb;
            holdAge = 0.0;
            return;
        }

        // Once the hold has run out the marker rides on the bar until a new peak passes it.
        holdAge += juce::jmax(0.0, elapsedSeconds);
        if (holdAge >= kHoldSeconds)
            hold = level;
    }

    // ── Display ─────────────────────────────────────────────────────────────────

    void Display::update(const Limiter::Meters::Reading& reading, double elapsedSeconds) noexcept
    {
        input.update(toDb(reading.input), elapsedSeconds);
        reduction.update(juce::jmax(0.0f, -toDb(reading.minGain)), elapsedSeconds);
        output[0].update(toDb(reading.outputLeft), elapsedSeconds);
        output[1].update(toDb(reading.outputRight), elapsedSeconds);
    }

    // ── Bar ─────────────────────────────────────────────────────────────────────

    Bar::Bar(Kind k, float bottomDb, float topDb, bool isVertical)
        : kind(k), bottom(bottomDb), top(topDb), vertical(isVertical)
    {
        setInterceptsMouseClicks(false, false);
    }

    void Bar::show(float db, float holdDb, bool drawHold)
    {
        if (! differs(db, shownDb) && ! differs(holdDb, shownHoldDb) && drawHold == holdShown)
            return;

        shownDb = db;
        shownHoldDb = holdDb;
        holdShown = drawHold;
        repaint();
    }

    float Bar::proportion(float db) const noexcept
    {
        return juce::jlimit(0.0f, 1.0f, (db - bottom) / (top - bottom));
    }

    void Bar::paint(juce::Graphics& g)
    {
        const auto area = getLocalBounds().toFloat();
        g.setColour(trough);
        g.fillRoundedRectangle(area, 2.0f);

        const float length = vertical ? area.getHeight() : area.getWidth();

        // The span between two proportions along the bar, as a rectangle.
        auto span = [&](float from, float to)
        {
            const float a = juce::jmin(from, to) * length, b = juce::jmax(from, to) * length;
            return vertical ? juce::Rectangle<float>(area.getX(), area.getBottom() - b, area.getWidth(), b - a)
                            : juce::Rectangle<float>(area.getX() + a, area.getY(), b - a, area.getHeight());
        };

        const float zero = proportion(0.0f);
        const float shown = proportion(shownDb);

        if (kind == Kind::reduction)
        {
            // From the 0 dB end towards the deepest reduction.
            g.setColour(reductionFill);
            g.fillRect(span(shown, zero));
        }
        else
        {
            g.setColour(levelFill);
            g.fillRect(span(0.0f, juce::jmin(shown, zero)));
            if (shown > zero)
            {
                g.setColour(overFill);
                g.fillRect(span(zero, shown));
            }

            // Full scale marked wherever the scale goes above it.
            if (zero < 1.0f)
            {
                g.setColour(zeroMark);
                g.fillRect(span(zero, zero).expanded(vertical ? 0.0f : 0.5f, vertical ? 0.5f : 0.0f));
            }
        }

        if (holdShown && shownHoldDb > bottom)
        {
            const float at = proportion(shownHoldDb);
            g.setColour(holdMark);
            g.fillRect(span(at, at).expanded(vertical ? 0.0f : 1.0f, vertical ? 1.0f : 0.0f));
        }
    }

    // ── ClipLight ───────────────────────────────────────────────────────────────

    ClipLight::ClipLight(Limiter::Meters& m) : meters(m)
    {
        setTooltip("Lit once any output sample went over 0 dBFS. Click to clear.");
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }

    void ClipLight::refresh()
    {
        const bool now = meters.hasClipped();
        if (now != lit)
        {
            lit = now;
            repaint();
        }
    }

    void ClipLight::paint(juce::Graphics& g)
    {
        const auto area = getLocalBounds().toFloat().reduced(1.0f);
        g.setColour(lit ? overFill : trough);
        g.fillRoundedRectangle(area, 3.0f);
        g.setColour(lit ? juce::Colours::white : juce::Colours::grey);
        g.setFont(juce::FontOptions(10.0f, juce::Font::bold));
        g.drawText("CLIP", area, juce::Justification::centred, false);
    }

    void ClipLight::mouseDown(const juce::MouseEvent&)
    {
        meters.clearClip();
        refresh();
    }

    // ── Strip ───────────────────────────────────────────────────────────────────

    Strip::Strip(juce::AudioProcessorValueTreeState& apvts, Limiter::Meters& meters) : clip(meters)
    {
        setComponentID(stripID);

        onButton.setComponentID(onID);
        onButton.setColour(juce::ToggleButton::textColourId, juce::Colours::white);
        onButton.setTooltip("Limiter on or off");
        addAndMakeVisible(onButton);
        onAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(apvts, ParamIDs::limiterOn, onButton);

        for (auto* caption : { &reductionCaption, &outputCaption })
        {
            caption->setColour(juce::Label::textColourId, juce::Colours::grey);
            caption->setFont(juce::FontOptions(11.0f));
            caption->setJustificationType(juce::Justification::centredRight);
            addAndMakeVisible(*caption);
        }

        reductionBar.setComponentID(reductionID);
        outputLeft.setComponentID(outputLeftID);
        outputRight.setComponentID(outputRightID);
        clip.setComponentID(clipID);
        for (juce::Component* c : { (juce::Component*) &reductionBar, (juce::Component*) &outputLeft,
                                    (juce::Component*) &outputRight, (juce::Component*) &clip })
            addAndMakeVisible(*c);
    }

    void Strip::refresh(const Display& display)
    {
        reductionBar.show(display.reductionDb(), 0.0f, false);
        outputLeft.show(display.outputDb(0), display.outputHoldDb(0), true);
        outputRight.show(display.outputDb(1), display.outputHoldDb(1), true);
        clip.refresh();
    }

    void Strip::resized()
    {
        auto area = getLocalBounds().reduced(0, 4);

        onButton.setBounds(area.removeFromLeft(74));
        reductionCaption.setBounds(area.removeFromLeft(24));
        area.removeFromLeft(3);
        reductionBar.setBounds(area.removeFromLeft(64).reduced(0, 4));
        area.removeFromLeft(4);

        clip.setBounds(area.removeFromRight(36));
        area.removeFromRight(4);
        outputCaption.setBounds(area.removeFromLeft(28));
        area.removeFromLeft(3);

        // Left above right, a pixel apart.
        auto bars = area.reduced(0, 2);
        const int half = (bars.getHeight() - 1) / 2;
        outputLeft.setBounds(bars.removeFromTop(half));
        outputRight.setBounds(bars.removeFromBottom(half));
    }
}

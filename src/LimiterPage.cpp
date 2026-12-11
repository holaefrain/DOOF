#include "LimiterPage.h"
#include "ParamIDs.h"

namespace
{
    const juce::Colour background { 0xff1a1a1a };
    const juce::Colour panel = juce::Colours::white.withAlpha(0.05f);
    const juce::Colour tickText = juce::Colours::grey;

    void styleCaption(juce::Label& label, juce::Justification justification = juce::Justification::centred)
    {
        label.setColour(juce::Label::textColourId, juce::Colours::white);
        label.setJustificationType(justification);
    }

    // dB marks down the left of a vertical bar.
    void drawScale(juce::Graphics& g, juce::Rectangle<int> bar, float bottomDb, float topDb, std::initializer_list<float> marks)
    {
        g.setFont(juce::FontOptions(10.0f));
        for (const float db : marks)
        {
            const float y = (float) bar.getBottom() - (db - bottomDb) / (topDb - bottomDb) * (float) bar.getHeight();
            const auto text = db > 0.0f ? "+" + juce::String((int) db) : juce::String((int) db);
            g.setColour(tickText);
            g.drawText(text, juce::Rectangle<float>((float) bar.getX() - 30.0f, y - 6.0f, 26.0f, 12.0f), juce::Justification::centredRight, false);
            g.setColour(tickText.withAlpha(0.5f));
            g.drawHorizontalLine(juce::roundToInt(y), (float) bar.getX() - 3.0f, (float) bar.getX());
        }
    }
}

const char* const LimiterPage::pageID             = "limiterPage";
const char* const LimiterPage::onID               = "limiterOn";
const char* const LimiterPage::driveID            = "limiterDrive";
const char* const LimiterPage::outputID           = "limiterOutput";
const char* const LimiterPage::holdID             = "limiterHold";
const char* const LimiterPage::releaseID          = "limiterRelease";
const char* const LimiterPage::lookaheadID        = "limiterLookahead";
const char* const LimiterPage::inputMeterID       = "limiterInputMeter";
const char* const LimiterPage::reductionMeterID   = "limiterReductionMeter";
const char* const LimiterPage::outputLeftMeterID  = "limiterOutputLeftMeter";
const char* const LimiterPage::outputRightMeterID = "limiterOutputRightMeter";
const char* const LimiterPage::clipID             = "limiterClip";
const char* const LimiterPage::inputReadoutID     = "limiterInputReadout";
const char* const LimiterPage::reductionReadoutID = "limiterReductionReadout";
const char* const LimiterPage::outputReadoutID    = "limiterOutputReadout";

LimiterPage::LimiterPage(DOOFAudioProcessor& p)
    : apvts(p.apvts), clip(p.getLimiterMeters())
{
    setComponentID(pageID);
    using APVTS = juce::AudioProcessorValueTreeState;

    styleCaption(title, juce::Justification::centredLeft);
    title.setFont(juce::FontOptions(15.0f, juce::Font::bold));
    addAndMakeVisible(title);

    onButton.setComponentID(onID);
    onButton.setColour(juce::ToggleButton::textColourId, juce::Colours::white);
    addAndMakeVisible(onButton);
    onAttachment = std::make_unique<APVTS::ButtonAttachment>(apvts, ParamIDs::limiterOn, onButton);

    for (auto* caption : { &inputCaption, &reductionCaption, &outputCaption })
    {
        styleCaption(*caption);
        addAndMakeVisible(*caption);
    }

    inputBar.setComponentID(inputMeterID);
    reductionBar.setComponentID(reductionMeterID);
    outputLeftBar.setComponentID(outputLeftMeterID);
    outputRightBar.setComponentID(outputRightMeterID);
    clip.setComponentID(clipID);
    for (juce::Component* c : { (juce::Component*) &inputBar, (juce::Component*) &reductionBar,
                                (juce::Component*) &outputLeftBar, (juce::Component*) &outputRightBar, (juce::Component*) &clip })
        addAndMakeVisible(*c);

    inputReadout.setComponentID(inputReadoutID);
    reductionReadout.setComponentID(reductionReadoutID);
    outputReadout.setComponentID(outputReadoutID);
    for (auto* readout : { &inputReadout, &reductionReadout, &outputReadout })
    {
        styleCaption(*readout);
        readout->setFont(juce::FontOptions(13.0f));
        readout->setText(readoutText(LimiterMeters::kLevelBottomDb - 1.0f), juce::dontSendNotification);
        addAndMakeVisible(*readout);
    }
    reductionReadout.setText(readoutText(0.0f), juce::dontSendNotification);

    const std::array<std::pair<const char*, juce::String>, 5> layout { {
        { driveID, ParamIDs::limiterDrive }, { outputID, ParamIDs::outputLevel }, { holdID, ParamIDs::limiterHold },
        { releaseID, ParamIDs::limiterRelease }, { lookaheadID, ParamIDs::limiterLookahead } } };
    const char* names[] { "Drive", "Output", "Hold", "Release", "Lookahead" };

    for (size_t i = 0; i < controls.size(); ++i)
    {
        auto& control = controls[i];
        control.caption.setText(names[i], juce::dontSendNotification);
        styleCaption(control.caption);
        addAndMakeVisible(control.caption);

        control.knob.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        control.knob.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 76, 16);
        control.knob.setComponentID(layout[i].first);
        addAndMakeVisible(control.knob);
        control.attachment = std::make_unique<APVTS::SliderAttachment>(apvts, layout[i].second, control.knob);
    }

    controls[4].knob.setTooltip("Moves the plugin's latency, so it is not automatable");
}

LimiterPage::~LimiterPage() = default;

juce::String LimiterPage::readoutText(float db)
{
    if (db < LimiterMeters::kLevelBottomDb)
        return "-inf";
    return Limiter::decibelText(db);
}

void LimiterPage::refresh(const LimiterMeters::Display& display)
{
    inputBar.show(display.inputDb(), display.inputHoldDb(), false);
    reductionBar.show(display.reductionDb(), display.reductionHoldDb(), false);
    outputLeftBar.show(display.outputDb(0), display.outputHoldDb(0), true);
    outputRightBar.show(display.outputDb(1), display.outputHoldDb(1), true);
    clip.refresh();

    // The readouts are the held values, so a single hit stays legible for the hold time.
    inputReadout.setText(readoutText(display.inputHoldDb()), juce::dontSendNotification);
    reductionReadout.setText(readoutText(display.reductionHoldDb()), juce::dontSendNotification);
    outputReadout.setText(readoutText(juce::jmax(display.outputHoldDb(0), display.outputHoldDb(1))), juce::dontSendNotification);
}

void LimiterPage::paint(juce::Graphics& g)
{
    // Opaque, like the other pages: the editor paints its name behind everything.
    g.fillAll(background);

    g.setColour(panel);
    g.fillRoundedRectangle(meterPanel.toFloat(), 6.0f);
    g.fillRoundedRectangle(controlPanel.toFloat(), 6.0f);

    using namespace LimiterMeters;
    drawScale(g, inputBar.getBounds(), kLevelBottomDb, kInputTopDb, { 24.0f, 12.0f, 0.0f, -12.0f, -24.0f, -36.0f, -48.0f, -60.0f });
    drawScale(g, reductionBar.getBounds(), kReductionBottomDb, 0.0f, { 0.0f, -3.0f, -6.0f, -9.0f, -12.0f, -18.0f, -24.0f });
    drawScale(g, outputLeftBar.getBounds(), kLevelBottomDb, kOutputTopDb, { 6.0f, 0.0f, -6.0f, -12.0f, -24.0f, -36.0f, -48.0f, -60.0f });
}

void LimiterPage::resized()
{
    auto bounds = getLocalBounds().reduced(10);

    auto top = bounds.removeFromTop(26);
    title.setBounds(top.removeFromLeft(96));
    onButton.setBounds(top.removeFromLeft(56));
    bounds.removeFromTop(8);

    // The meters at the left, the controls at the right.
    meterPanel = bounds.removeFromLeft(360);
    bounds.removeFromLeft(12);
    controlPanel = bounds;

    // Three columns, each a caption, a row for the clip light (the Output column's), the bars with
    // their scale to the left, and a readout. Every column keeps the clip row so the bars line up.
    auto meters = meterPanel.reduced(10);
    const int column = meters.getWidth() / 3;
    auto layoutColumn = [&](juce::Label& caption, juce::Label& readout, std::initializer_list<juce::Component*> bars, int barWidth)
    {
        auto area = meters.removeFromLeft(column);
        caption.setBounds(area.removeFromTop(20));
        auto clipRow = area.removeFromTop(22);
        readout.setBounds(area.removeFromBottom(20));
        area.reduce(0, 6);

        // The scale's labels take the left 34 pixels; the bars sit to their right.
        area.removeFromLeft(34);
        clipRow.removeFromLeft(34);
        const int barsWidth = (int) bars.size() * (barWidth + 3) - 3;
        for (auto* bar : bars)
        {
            bar->setBounds(area.removeFromLeft(barWidth));
            area.removeFromLeft(3);
        }
        return clipRow.withWidth(barsWidth).reduced(0, 2);
    };

    layoutColumn(inputCaption, inputReadout, { &inputBar }, 26);
    layoutColumn(reductionCaption, reductionReadout, { &reductionBar }, 26);
    clip.setBounds(layoutColumn(outputCaption, outputReadout, { &outputLeftBar, &outputRightBar }, 16).expanded(4, 0));

    // The controls: Drive and Output, then Hold, Release and Lookahead.
    auto knobs = controlPanel.reduced(10);
    const int rowHeight = juce::jmin(130, knobs.getHeight() / 2);
    auto layoutRow = [&](size_t first, size_t count)
    {
        auto row = knobs.removeFromTop(rowHeight);
        const int width = row.getWidth() / 3;
        for (size_t i = first; i < first + count; ++i)
        {
            auto cell = row.removeFromLeft(width).reduced(6, 0);
            controls[i].caption.setBounds(cell.removeFromTop(20));
            controls[i].knob.setBounds(cell);
        }
    };
    layoutRow(0, 2);
    knobs.removeFromTop(12);
    layoutRow(2, 3);
}

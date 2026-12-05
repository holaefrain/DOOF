#include "EQPage.h"
#include <cmath>

const char* const EQPage::pageID       = "eqPage";
const char* const EQPage::graphID      = "eqGraph";
const char* const EQPage::eqOnID       = "eqOn";
const char* const EQPage::bandCountID  = "eqBandCount";
const char* const EQPage::inputTraceID = "eqInputTrace";
const char* const EQPage::peakHoldID   = "eqPeakHold";
const char* const EQPage::bandTypeID   = "eqBandType";
const char* const EQPage::bandOnID     = "eqBandOn";
const char* const EQPage::bandFreqID   = "eqBandFreq";
const char* const EQPage::bandGainID   = "eqBandGain";
const char* const EQPage::bandQID      = "eqBandQ";
const char* const EQPage::bandSlopeID  = "eqBandSlope";

namespace
{
    const juce::Colour background   { 0xff1a1a1a };
    const juce::Colour graphFill    { 0xff111111 };
    const juce::Colour panel        = juce::Colours::white.withAlpha(0.05f);
    const juce::Colour accent       { 0xffe0a030 };
    const juce::Colour outputColour { 0xff4aa3df };
    const juce::Colour peakColour   { 0xfff0e08a };

    // One colour per band, so a handle, its tile and its curve read as one thing.
    juce::Colour bandColour(int band)
    {
        static const juce::uint32 colours[] { 0xffe06a5a, 0xffe0a030, 0xffd8d040, 0xff70c860,
                                              0xff50c0b0, 0xff5a9ee0, 0xff9a7ae0, 0xffd070c0 };
        return juce::Colour(colours[(size_t) band % 8]);
    }

    void styleCaption(juce::Label& label, juce::Justification justification = juce::Justification::centred)
    {
        label.setColour(juce::Label::textColourId, juce::Colours::white);
        label.setJustificationType(justification);
    }

    bool sameSettings(const OutputEQ::BandSettings& a, const OutputEQ::BandSettings& b)
    {
        return a.type == b.type && a.slope == b.slope && juce::exactlyEqual(a.frequency, b.frequency)
            && juce::exactlyEqual(a.gainDb, b.gainDb) && juce::exactlyEqual(a.q, b.q);
    }

    // The EQ's own scale reaches a little past ±18 dB, so a handle at full boost isn't on the edge.
    constexpr double kGainScaleDb = 20.0;
}

// ── A band tile ──────────────────────────────────────────────────────────────

// One band in use: its number, its type, and an LED for on/off. Click to edit it.
class EQPage::BandTile : public juce::Component
{
public:
    BandTile(EQPage& owner, int bandIndex) : page(owner), band(bandIndex)
    {
        setComponentID(EQPage::bandTileID(bandIndex));
    }

    void update(OutputEQ::BandType newType, bool newOn, bool newSelected)
    {
        if (newType == type && newOn == on && newSelected == selected)
            return;

        type = newType;
        on = newOn;
        selected = newSelected;
        repaint();
    }

    void paint(juce::Graphics& g) override
    {
        const auto bounds = getLocalBounds().toFloat().reduced(1.0f);
        g.setColour(selected ? accent.withAlpha(0.25f) : juce::Colours::white.withAlpha(0.06f));
        g.fillRoundedRectangle(bounds, 4.0f);
        if (selected)
        {
            g.setColour(accent);
            g.drawRoundedRectangle(bounds, 4.0f, 1.5f);
        }

        auto area = getLocalBounds().reduced(8, 0);
        const auto led = area.removeFromLeft(10).withSizeKeepingCentre(8, 8).toFloat();
        g.setColour(on ? bandColour(band) : juce::Colours::darkgrey);
        g.fillEllipse(led);

        g.setColour(on ? juce::Colours::white : juce::Colours::grey);
        g.setFont(juce::FontOptions(13.0f));
        g.drawText(juce::String(band + 1) + "  " + OutputEQ::bandTypeChoices()[(int) type], area.reduced(6, 0),
                   juce::Justification::centredLeft);
    }

    void mouseDown(const juce::MouseEvent&) override { page.selectBand(band); }

private:
    EQPage& page;
    const int band;
    OutputEQ::BandType type = OutputEQ::BandType::bell;
    bool on = true, selected = false;
};

// ── The graph ────────────────────────────────────────────────────────────────

EQPage::Graph::Graph(EQPage& owner) : page(owner)
{
    setComponentID(EQPage::graphID);
}

juce::Rectangle<float> EQPage::Graph::plotArea() const
{
    // Room for the spectrum's scale at the left, the EQ's at the right, and the frequencies below.
    return getLocalBounds().toFloat().withTrimmedLeft(30.0f).withTrimmedRight(30.0f)
                                     .withTrimmedTop(8.0f).withTrimmedBottom(18.0f);
}

float EQPage::Graph::xForFrequency(double hz) const
{
    const auto area = plotArea();
    return area.getX() + area.getWidth() * (float) (std::log(hz / kMinHz) / std::log(kMaxHz / kMinHz));
}

double EQPage::Graph::frequencyAtX(float x) const
{
    const auto area = plotArea();
    const double proportion = (double) ((x - area.getX()) / juce::jmax(1.0f, area.getWidth()));
    return juce::jlimit(kMinHz, kMaxHz, kMinHz * std::pow(kMaxHz / kMinHz, proportion));
}

float EQPage::Graph::yForGain(double db) const
{
    const auto area = plotArea();
    return area.getCentreY() - (float) (db / kGainScaleDb) * 0.5f * area.getHeight();
}

double EQPage::Graph::gainAtY(float y) const
{
    const auto area = plotArea();
    const double db = -(double) ((y - area.getCentreY()) / (0.5f * juce::jmax(1.0f, area.getHeight()))) * kGainScaleDb;
    return juce::jlimit(-OutputEQ::kMaxGainDb, OutputEQ::kMaxGainDb, db);
}

float EQPage::Graph::yForLevel(float db) const
{
    const auto area = plotArea();
    return area.getY() + area.getHeight() * (kSpectrumTopDb - db) / (kSpectrumTopDb - kSpectrumBottomDb);
}

juce::Point<float> EQPage::Graph::handlePosition(int band) const
{
    const auto settings = page.bandSettings(band);
    const double gain = OutputEQ::usesGain(settings.type) ? settings.gainDb : 0.0;
    return { xForFrequency(settings.frequency), yForGain(gain) };
}

int EQPage::Graph::bandAt(juce::Point<float> position) const
{
    const float reach = kHandleRadius + 3.0f;
    const int count = page.bandCount();

    // The selected band first, since it is drawn on top; then the others, last drawn first.
    if (page.selectedBand < count && handlePosition(page.selectedBand).getDistanceFrom(position) <= reach)
        return page.selectedBand;

    for (int band = count; --band >= 0;)
        if (handlePosition(band).getDistanceFrom(position) <= reach)
            return band;

    return -1;
}

void EQPage::Graph::resized()
{
    // One point per pixel column across the plot.
    const auto area = plotArea();
    const int columns = juce::jmax(2, (int) area.getWidth());
    columnFrequencies.resize((size_t) columns);
    for (int i = 0; i < columns; ++i)
        columnFrequencies[(size_t) i] = frequencyAtX(area.getX() + (float) i + 0.5f);

    for (auto* levels : { &outputLevels, &inputLevels, &peakLevels })
        levels->assign((size_t) columns, Analyzer::kFloorDb);

    curveSettings.clear();   // forces the curves to be computed again at the new width
    update();
}

void EQPage::Graph::update()
{
    const int columns = (int) columnFrequencies.size();
    if (columns == 0)
        return;

    const auto& spectrum = *page.analyzer;
    const auto& prefs = page.processor.getAnalyzerViewPrefs();
    spectrum.buildCurve(Analyzer::Trace::output, columnFrequencies.data(), columns, outputLevels.data());
    if (prefs.inputTrace)
        spectrum.buildCurve(Analyzer::Trace::input, columnFrequencies.data(), columns, inputLevels.data());
    if (prefs.peakHold)
        spectrum.buildCurve(Analyzer::Trace::peakHold, columnFrequencies.data(), columns, peakLevels.data());

    // The EQ's curve, from the parameters - where the controls are set, not where a glide is.
    const int count = page.bandCount();
    std::vector<OutputEQ::BandSettings> settings;
    std::vector<bool> bandsOn;
    for (int band = 0; band < count; ++band)
    {
        settings.push_back(page.bandSettings(band));
        bandsOn.push_back(page.isBandOn(band));
    }
    const double rate = page.sampleRate();

    bool unchanged = settings.size() == curveSettings.size() && bandsOn == curveBandsOn
                  && juce::exactlyEqual(rate, curveRate) && page.selectedBand == curveSelected;
    for (size_t b = 0; unchanged && b < settings.size(); ++b)
        unchanged = sameSettings(settings[b], curveSettings[b]);

    if (! unchanged)
    {
        curveSettings = settings;
        curveBandsOn = bandsOn;
        curveRate = rate;
        curveSelected = page.selectedBand;

        curveDb.assign((size_t) columns, 0.0f);
        selectedCurveDb.assign((size_t) columns, 0.0f);

        for (int band = 0; band < count; ++band)
        {
            if (! bandsOn[(size_t) band] || OutputEQ::isFlat(settings[(size_t) band]))
                continue;

            const auto design = OutputEQ::design(settings[(size_t) band], rate);
            for (int i = 0; i < columns; ++i)
            {
                const auto db = (float) juce::jlimit(-60.0, 60.0, OutputEQ::magnitudeDb(design, columnFrequencies[(size_t) i], rate));
                curveDb[(size_t) i] += db;
                if (band == page.selectedBand)
                    selectedCurveDb[(size_t) i] = db;
            }
        }
    }

    repaint();
}

juce::Path EQPage::Graph::tracePath(const std::vector<float>& levels, bool closed) const
{
    const auto area = plotArea();
    juce::Path path;
    for (size_t i = 0; i < columnFrequencies.size(); ++i)
    {
        const float x = xForFrequency(columnFrequencies[i]);
        const float y = juce::jlimit(area.getY(), area.getBottom(), yForLevel(levels[i]));
        if (i == 0)
            path.startNewSubPath(x, y);
        else
            path.lineTo(x, y);
    }

    if (closed && ! path.isEmpty())
    {
        path.lineTo(xForFrequency(columnFrequencies.back()), area.getBottom());
        path.lineTo(xForFrequency(columnFrequencies.front()), area.getBottom());
        path.closeSubPath();
    }
    return path;
}

juce::Path EQPage::Graph::curvePath(const std::vector<float>& db) const
{
    const auto area = plotArea();
    juce::Path path;
    for (size_t i = 0; i < columnFrequencies.size() && i < db.size(); ++i)
    {
        const float x = xForFrequency(columnFrequencies[i]);
        const float y = juce::jlimit(area.getY() - 4.0f, area.getBottom() + 4.0f, yForGain(db[i]));
        if (i == 0)
            path.startNewSubPath(x, y);
        else
            path.lineTo(x, y);
    }
    return path;
}

void EQPage::Graph::paint(juce::Graphics& g)
{
    const auto area = plotArea();
    g.fillAll(graphFill);
    g.setFont(juce::FontOptions(11.0f));

    // Frequency grid: a line at 1-2-3-...-9 of each decade, labels at 20-50-100-200-500 and so on.
    for (double decade = 10.0; decade <= 10000.0; decade *= 10.0)
        for (int step = 1; step <= 9; ++step)
        {
            const double hz = decade * step;
            if (hz < kMinHz || hz > kMaxHz)
                continue;
            const float x = xForFrequency(hz);
            g.setColour(juce::Colours::white.withAlpha(step == 1 ? 0.14f : 0.05f));
            g.drawVerticalLine(juce::roundToInt(x), area.getY(), area.getBottom());
        }

    g.setColour(juce::Colours::grey);
    for (const double hz : { 20.0, 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 20000.0 })
    {
        const auto text = hz >= 1000.0 ? juce::String(juce::roundToInt(hz / 1000.0)) + "k" : juce::String(juce::roundToInt(hz));
        g.drawText(text, juce::Rectangle<float>(xForFrequency(hz) - 20.0f, area.getBottom() + 2.0f, 40.0f, 14.0f),
                   juce::Justification::centred);
    }

    // The EQ's scale, at the right.
    for (int db = -18; db <= 18; db += 6)
    {
        const float y = yForGain(db);
        g.setColour(juce::Colours::white.withAlpha(db == 0 ? 0.22f : 0.06f));
        g.drawHorizontalLine(juce::roundToInt(y), area.getX(), area.getRight());
        g.setColour(juce::Colours::grey);
        g.drawText((db > 0 ? "+" : "") + juce::String(db), juce::Rectangle<float>(area.getRight() + 2.0f, y - 7.0f, 28.0f, 14.0f),
                   juce::Justification::centredLeft);
    }

    // The spectrum's scale, at the left, in the output trace's colour.
    g.setColour(outputColour.withAlpha(0.8f));
    for (const float level : { 0.0f, -24.0f, -48.0f, -72.0f })
        g.drawText(juce::String(juce::roundToInt(level)), juce::Rectangle<float>(0.0f, yForLevel(level) - 7.0f, 27.0f, 14.0f),
                   juce::Justification::centredRight);

    {
        juce::Graphics::ScopedSaveState clip(g);
        g.reduceClipRegion(area.toNearestInt());

        // The analyzer, behind the EQ.
        g.setColour(outputColour.withAlpha(0.22f));
        g.fillPath(tracePath(outputLevels, true));
        g.setColour(outputColour.withAlpha(0.75f));
        g.strokePath(tracePath(outputLevels, false), juce::PathStrokeType(1.0f));

        const auto& prefs = page.processor.getAnalyzerViewPrefs();
        if (prefs.inputTrace)
        {
            g.setColour(juce::Colours::white.withAlpha(0.3f));
            g.strokePath(tracePath(inputLevels, false), juce::PathStrokeType(1.0f));
        }
        if (prefs.peakHold)
        {
            g.setColour(peakColour.withAlpha(0.8f));
            g.strokePath(tracePath(peakLevels, false), juce::PathStrokeType(1.2f));
        }

        // The selected band's own curve, faintly, then the EQ as a whole.
        if (! selectedCurveDb.empty())
        {
            auto own = curvePath(selectedCurveDb);
            own.lineTo(xForFrequency(columnFrequencies.back()), yForGain(0.0));
            own.lineTo(xForFrequency(columnFrequencies.front()), yForGain(0.0));
            own.closeSubPath();
            g.setColour(bandColour(page.selectedBand).withAlpha(0.18f));
            g.fillPath(own);
        }

        g.setColour(page.isEQOn() ? accent : juce::Colours::grey);
        g.strokePath(curvePath(curveDb), juce::PathStrokeType(2.0f));
    }

    // The handles, the selected band's on top.
    const int count = page.bandCount();
    auto drawHandle = [&](int band)
    {
        const auto centre = handlePosition(band);
        const auto circle = juce::Rectangle<float>(2.0f * kHandleRadius, 2.0f * kHandleRadius).withCentre(centre);
        const bool on = page.isBandOn(band);

        if (band == page.selectedBand)
        {
            g.setColour(juce::Colours::white);
            g.drawEllipse(circle.expanded(3.0f), 1.5f);
        }

        g.setColour(bandColour(band).withAlpha(on ? 1.0f : 0.35f));
        g.fillEllipse(circle);
        g.setColour(juce::Colours::black);
        g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
        g.drawText(juce::String(band + 1), circle, juce::Justification::centred);
    };

    for (int band = 0; band < count; ++band)
        if (band != page.selectedBand)
            drawHandle(band);
    if (page.selectedBand < count)
        drawHandle(page.selectedBand);
}

void EQPage::Graph::mouseDown(const juce::MouseEvent& e)
{
    const int band = bandAt(e.position);
    if (band < 0)
        return;

    page.selectBand(band);

    if (e.mods.isPopupMenu())
    {
        showTypeMenu(band);
        return;
    }

    // Frequency always; gain only for the types that have one. Grabbed where the click landed
    // relative to the handle's centre, so the handle doesn't jump to the pointer.
    draggingBand = band;
    draggingGain = OutputEQ::usesGain(page.bandSettings(band).type);
    dragOffset = handlePosition(band) - e.position;

    page.apvts.getParameter(ParamIDs::eqBandFreq(band))->beginChangeGesture();
    if (draggingGain)
        page.apvts.getParameter(ParamIDs::eqBandGain(band))->beginChangeGesture();
}

void EQPage::Graph::mouseDrag(const juce::MouseEvent& e)
{
    if (draggingBand < 0)
        return;

    const auto target = e.position + dragOffset;
    auto* freq = page.apvts.getParameter(ParamIDs::eqBandFreq(draggingBand));
    freq->setValueNotifyingHost(freq->convertTo0to1((float) frequencyAtX(target.x)));

    if (draggingGain)
    {
        auto* gain = page.apvts.getParameter(ParamIDs::eqBandGain(draggingBand));
        gain->setValueNotifyingHost(gain->convertTo0to1((float) gainAtY(target.y)));
    }

    update();
}

void EQPage::Graph::mouseUp(const juce::MouseEvent&)
{
    endDrag();
}

void EQPage::Graph::endDrag()
{
    if (draggingBand < 0)
        return;

    page.apvts.getParameter(ParamIDs::eqBandFreq(draggingBand))->endChangeGesture();
    if (draggingGain)
        page.apvts.getParameter(ParamIDs::eqBandGain(draggingBand))->endChangeGesture();
    draggingBand = -1;
}

void EQPage::Graph::mouseDoubleClick(const juce::MouseEvent& e)
{
    const int band = bandAt(e.position);
    if (band < 0)
        return;

    // The second click's mouseDown began a drag; it ends here, before the reset's own gestures.
    endDrag();

    // Back where the band starts - the three things a handle edits. Type and slope stay.
    const auto defaults = OutputEQ::defaultBand(band);
    page.setAsGesture(ParamIDs::eqBandFreq(band), (float) defaults.frequency);
    page.setAsGesture(ParamIDs::eqBandGain(band), (float) defaults.gainDb);
    page.setAsGesture(ParamIDs::eqBandQ(band), (float) defaults.q);
    update();
}

void EQPage::Graph::mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    const int band = bandAt(e.position);
    if (band < 0)
    {
        juce::Component::mouseWheelMove(e, wheel);
        return;
    }

    // Up narrows, down widens: about an octave of Q for a full notch of a typical wheel.
    const double delta = wheel.isReversed ? -wheel.deltaY : wheel.deltaY;
    const double q = juce::jlimit(OutputEQ::kMinQ, OutputEQ::kMaxQ, page.bandSettings(band).q * std::pow(2.0, 2.0 * delta));
    page.setAsGesture(ParamIDs::eqBandQ(band), (float) q);
    update();
}

void EQPage::Graph::showTypeMenu(int band)
{
    juce::PopupMenu menu;
    const auto names = OutputEQ::bandTypeChoices();
    const int current = (int) page.bandSettings(band).type;
    for (int t = 0; t < names.size(); ++t)
        menu.addItem(t + 1, names[t], true, t == current);
    menu.addSeparator();
    menu.addItem(kMenuToggleOn, "On", true, page.isBandOn(band));

    menu.showMenuAsync(juce::PopupMenu::Options(),
                       [safe = juce::Component::SafePointer<Graph>(this), band](int result)
                       {
                           if (safe != nullptr)
                               safe->applyTypeMenuResult(band, result);
                       });
}

void EQPage::Graph::applyTypeMenuResult(int band, int result)
{
    if (result == kMenuToggleOn)
        page.setAsGesture(ParamIDs::eqBandOn(band), page.isBandOn(band) ? 0.0f : 1.0f);
    else if (result >= 1 && result <= OutputEQ::kNumBandTypes)
        page.setAsGesture(ParamIDs::eqBandType(band), (float) (result - 1));
    else
        return;

    page.refresh();
}

// ── The page ─────────────────────────────────────────────────────────────────

EQPage::EQPage(DOOFAudioProcessor& p)
    : processor(p), apvts(p.apvts), analyzer(std::make_unique<Analyzer>(p.getAnalyzerTap()))
{
    setComponentID(pageID);
    using APVTS = juce::AudioProcessorValueTreeState;

    // The top row.
    styleCaption(title, juce::Justification::centredLeft);
    title.setFont(juce::FontOptions(15.0f, juce::Font::bold));
    addAndMakeVisible(title);

    eqOnButton.setComponentID(eqOnID);
    eqOnButton.setColour(juce::ToggleButton::textColourId, juce::Colours::white);
    addAndMakeVisible(eqOnButton);
    eqOnAttachment = std::make_unique<APVTS::ButtonAttachment>(apvts, ParamIDs::eqOn, eqOnButton);

    for (const auto& count : OutputEQ::bandCountChoices())
        bandCountBox.addItem(count + " Bands", bandCountBox.getNumItems() + 1); // IDs line up with indices
    bandCountBox.setComponentID(bandCountID);
    addAndMakeVisible(bandCountBox);
    bandCountAttachment = std::make_unique<APVTS::ComboBoxAttachment>(apvts, ParamIDs::eqBands, bandCountBox);

    for (auto* toggle : { &inputTraceButton, &peakHoldButton })
    {
        toggle->setColour(juce::ToggleButton::textColourId, juce::Colours::white);
        addAndMakeVisible(*toggle);
    }
    inputTraceButton.setComponentID(inputTraceID);
    peakHoldButton.setComponentID(peakHoldID);
    inputTraceButton.onClick = [this]
    {
        processor.getAnalyzerViewPrefs().inputTrace = inputTraceButton.getToggleState();
        graph->update();
    };
    peakHoldButton.onClick = [this]
    {
        processor.getAnalyzerViewPrefs().peakHold = peakHoldButton.getToggleState();
        graph->update();
    };

    graph = std::make_unique<Graph>(*this);
    addAndMakeVisible(*graph);

    for (int band = 0; band < OutputEQ::kMaxBands; ++band)
    {
        tiles[(size_t) band] = std::make_unique<BandTile>(*this, band);
        addChildComponent(*tiles[(size_t) band]);   // refresh shows the ones in use
    }

    // The selected band's editor.
    styleCaption(bandTitle, juce::Justification::centredLeft);
    bandTitle.setFont(juce::FontOptions(15.0f, juce::Font::bold));
    addAndMakeVisible(bandTitle);

    for (auto* caption : { &typeCaption, &freqCaption, &gainCaption, &qCaption, &slopeCaption })
    {
        styleCaption(*caption);
        addAndMakeVisible(*caption);
    }

    typeBox.addItemList(OutputEQ::bandTypeChoices(), 1);
    typeBox.setComponentID(bandTypeID);
    addAndMakeVisible(typeBox);
    slopeBox.addItemList(OutputEQ::slopeChoices(), 1);
    slopeBox.setComponentID(bandSlopeID);
    addAndMakeVisible(slopeBox);

    bandOnButton.setComponentID(bandOnID);
    bandOnButton.setColour(juce::ToggleButton::textColourId, juce::Colours::white);
    addAndMakeVisible(bandOnButton);

    for (auto [knob, id] : { std::pair { &freqKnob, bandFreqID }, std::pair { &gainKnob, bandGainID }, std::pair { &qKnob, bandQID } })
    {
        knob->setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        knob->setTextBoxStyle(juce::Slider::TextBoxBelow, false, 76, 16);
        knob->setComponentID(id);
        addAndMakeVisible(*knob);
    }

    selectBand(0);
}

EQPage::~EQPage()
{
    stopTimer();
    processor.getAnalyzerTap().setActive(false);
}

int EQPage::bandCount() const
{
    return OutputEQ::bandCountFromIndex(juce::roundToInt(apvts.getRawParameterValue(ParamIDs::eqBands)->load()));
}

OutputEQ::BandSettings EQPage::bandSettings(int band) const
{
    auto value = [this](const juce::String& id) { return apvts.getRawParameterValue(id)->load(); };

    OutputEQ::BandSettings settings;
    settings.type      = (OutputEQ::BandType) juce::jlimit(0, OutputEQ::kNumBandTypes - 1, juce::roundToInt(value(ParamIDs::eqBandType(band))));
    settings.frequency = (double) value(ParamIDs::eqBandFreq(band));
    settings.gainDb    = (double) value(ParamIDs::eqBandGain(band));
    settings.q         = (double) value(ParamIDs::eqBandQ(band));
    settings.slope     = (OutputEQ::Slope) juce::jlimit(0, OutputEQ::kNumSlopes - 1, juce::roundToInt(value(ParamIDs::eqBandSlope(band))));
    return settings;
}

bool EQPage::isBandOn(int band) const
{
    return apvts.getRawParameterValue(ParamIDs::eqBandOn(band))->load() > 0.5f;
}

bool EQPage::isEQOn() const
{
    return apvts.getRawParameterValue(ParamIDs::eqOn)->load() > 0.5f;
}

double EQPage::sampleRate() const
{
    const double rate = processor.getSampleRate();
    return rate > 0.0 ? rate : 44100.0;
}

void EQPage::setAsGesture(const juce::String& id, float realValue)
{
    auto* param = apvts.getParameter(id);
    param->beginChangeGesture();
    param->setValueNotifyingHost(param->convertTo0to1(realValue));
    param->endChangeGesture();
}

void EQPage::selectBand(int band)
{
    jassert(juce::isPositiveAndBelow(band, OutputEQ::kMaxBands));
    selectedBand = juce::jlimit(0, bandCount() - 1, band);
    attachBandEditor();
    refresh();
}

// Re-points the editor's attachments at the selected band - the old ones first, so the outgoing
// band can never be written through a stale attachment. Each knob's double-click returns it to
// the band's own starting value, which the attachment takes from the parameter's default.
void EQPage::attachBandEditor()
{
    typeAttachment.reset();
    slopeAttachment.reset();
    bandOnAttachment.reset();
    freqAttachment.reset();
    gainAttachment.reset();
    qAttachment.reset();

    using APVTS = juce::AudioProcessorValueTreeState;
    typeAttachment   = std::make_unique<APVTS::ComboBoxAttachment>(apvts, ParamIDs::eqBandType(selectedBand), typeBox);
    slopeAttachment  = std::make_unique<APVTS::ComboBoxAttachment>(apvts, ParamIDs::eqBandSlope(selectedBand), slopeBox);
    bandOnAttachment = std::make_unique<APVTS::ButtonAttachment>(apvts, ParamIDs::eqBandOn(selectedBand), bandOnButton);
    freqAttachment   = std::make_unique<APVTS::SliderAttachment>(apvts, ParamIDs::eqBandFreq(selectedBand), freqKnob);
    gainAttachment   = std::make_unique<APVTS::SliderAttachment>(apvts, ParamIDs::eqBandGain(selectedBand), gainKnob);
    qAttachment      = std::make_unique<APVTS::SliderAttachment>(apvts, ParamIDs::eqBandQ(selectedBand), qKnob);
}

void EQPage::tick(double elapsedSeconds)
{
    analyzer->update(elapsedSeconds);
    refresh();
}

void EQPage::refresh()
{
    const int count = bandCount();
    if (selectedBand >= count)
    {
        selectBand(count - 1);   // which refreshes
        return;
    }

    if (count != tilesLaidOutFor)
        layoutTiles();

    for (int band = 0; band < OutputEQ::kMaxBands; ++band)
    {
        auto& tile = *tiles[(size_t) band];
        tile.setVisible(band < count);
        tile.update(bandSettings(band).type, isBandOn(band), band == selectedBand);
    }

    refreshBandEditor();

    const auto& prefs = processor.getAnalyzerViewPrefs();
    inputTraceButton.setToggleState(prefs.inputTrace, juce::dontSendNotification);
    peakHoldButton.setToggleState(prefs.peakHold, juce::dontSendNotification);

    graph->update();
}

void EQPage::refreshBandEditor()
{
    const auto type = bandSettings(selectedBand).type;
    bandTitle.setText("Band " + juce::String(selectedBand + 1), juce::dontSendNotification);
    bandTitle.setColour(juce::Label::textColourId, bandColour(selectedBand));

    // Greyed rather than hidden, so the row keeps its shape as the type changes.
    const bool hasGain = OutputEQ::usesGain(type), hasSlope = OutputEQ::usesSlope(type);
    gainKnob.setEnabled(hasGain);
    gainCaption.setEnabled(hasGain);
    slopeBox.setEnabled(hasSlope);
    slopeCaption.setEnabled(hasSlope);
}

void EQPage::visibilityChanged()
{
    // The analyzer works only while the page can be seen. What was queued before is stale, so it
    // starts from empty traces.
    auto& tap = processor.getAnalyzerTap();
    if (isVisible())
    {
        analyzer->restart();
        tap.setActive(true);
        lastTickMs = juce::Time::getMillisecondCounterHiRes();
        refresh();
        startTimerHz(kPollHz);
    }
    else
    {
        stopTimer();
        tap.setActive(false);
    }
}

void EQPage::timerCallback()
{
    // Wall-clock time, so the live traces fall even when no audio arrives at all.
    const double now = juce::Time::getMillisecondCounterHiRes();
    const double elapsed = juce::jmax(0.0, (now - lastTickMs) / 1000.0);
    lastTickMs = now;
    tick(elapsed);
}

void EQPage::paint(juce::Graphics& g)
{
    // Opaque, like the other pages: the editor paints its name behind everything.
    g.fillAll(background);

    g.setColour(panel);
    const auto editorArea = bandTitle.getBounds().getUnion(qKnob.getBounds()).getUnion(slopeBox.getBounds());
    g.fillRoundedRectangle(editorArea.expanded(6, 4).toFloat(), 6.0f);
}

void EQPage::layoutTiles()
{
    const int count = bandCount();
    tilesLaidOutFor = count;

    auto row = tileArea;
    const int width = row.getWidth() / juce::jmax(1, count);
    for (int band = 0; band < count; ++band)
        tiles[(size_t) band]->setBounds((band == count - 1 ? row : row.removeFromLeft(width)).reduced(2, 0));
}

void EQPage::resized()
{
    auto bounds = getLocalBounds().reduced(10);

    auto top = bounds.removeFromTop(26);
    title.setBounds(top.removeFromLeft(96));
    eqOnButton.setBounds(top.removeFromLeft(56));
    bandCountBox.setBounds(top.removeFromLeft(100).reduced(0, 1));
    peakHoldButton.setBounds(top.removeFromRight(100));
    inputTraceButton.setBounds(top.removeFromRight(70));
    bounds.removeFromTop(8);

    // The editor at the bottom, the band tiles above it, and the graph takes the rest.
    auto editor = bounds.removeFromBottom(128);
    bounds.removeFromBottom(12);
    tileArea = bounds.removeFromBottom(30);
    bounds.removeFromBottom(8);
    graph->setBounds(bounds);
    layoutTiles();

    auto editorTop = editor.removeFromTop(26);
    bandTitle.setBounds(editorTop.removeFromLeft(80));
    typeCaption.setBounds(editorTop.removeFromLeft(44));
    typeBox.setBounds(editorTop.removeFromLeft(130).reduced(0, 1));
    editorTop.removeFromLeft(12);
    bandOnButton.setBounds(editorTop.removeFromLeft(56));
    slopeBox.setBounds(editorTop.removeFromRight(130).reduced(0, 1));
    slopeCaption.setBounds(editorTop.removeFromRight(50));
    editor.removeFromTop(6);

    for (auto [caption, knob] : { std::pair<juce::Label*, juce::Slider*> { &freqCaption, &freqKnob },
                                  std::pair<juce::Label*, juce::Slider*> { &gainCaption, &gainKnob },
                                  std::pair<juce::Label*, juce::Slider*> { &qCaption, &qKnob } })
    {
        auto area = editor.removeFromLeft(110);
        caption->setBounds(area.removeFromTop(18));
        knob->setBounds(area.reduced(4, 0));
    }
}

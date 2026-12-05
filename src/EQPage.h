#pragma once
#include "PluginProcessor.h"
#include "ParamIDs.h"
#include "Analyzer.h"
#include "OutputEQDesign.h"
#include <array>
#include <memory>
#include <vector>

// EQPage — the EQ page (§4's page tabs: Edit · FX · EQ · ...), Phase 8.
//
// Top to bottom: the Output EQ's On switch and band count, with the analyzer's Input and Peak Hold
// switches; the graph - the analyzer's traces behind the EQ's curve and a handle per band in use;
// a tile per band in use; and the selected band's editor (type, on, frequency, gain, Q, slope),
// the same pattern as the FX page's slot editor (user decision 2026-12-05).
//
// On the graph: drag a handle for frequency and gain, scroll over it for Q, double-click it to put
// its frequency, gain and Q back where the band starts, right-click it for its type. Clicking a
// handle or a tile selects that band for the editor.
//
// The analyzer runs only while the page shows: the page switches the processor's tap on, owns the
// Analyzer that reads it, and switches the tap off again when hidden or destroyed (user decision
// 2026-12-05: no analyzer work while the EQ page is hidden or the editor closed). Every control
// follows host automation and preset loads: the knobs and boxes through their attachments,
// everything else through the ~30 fps poll that also runs the analyzer.
class EQPage : public juce::Component,
               private juce::Timer
{
public:
    explicit EQPage(DOOFAudioProcessor& processor);
    ~EQPage() override;

    // Which band the editor shows, 0-7. A band beyond the band count is never selected: lowering
    // the count moves the selection to the last band still in use.
    void selectBand(int band);
    int  getSelectedBand() const { return selectedBand; }

    // Analyses whatever the tap has queued, lets the live traces fall by elapsedSeconds, and
    // re-reads everything with no attachment. The poll calls it with wall-clock time; tests call it
    // directly.
    void tick(double elapsedSeconds);

    // Re-reads everything with no attachment, without touching the analyzer.
    void refresh();

    const Analyzer& getAnalyzer() const { return *analyzer; }

    // Component IDs, so tests can reach the controls without this class exposing its children.
    static const char* const pageID;
    static const char* const graphID;
    static const char* const eqOnID;
    static const char* const bandCountID;
    static const char* const inputTraceID;
    static const char* const peakHoldID;
    static const char* const bandTypeID;
    static const char* const bandOnID;
    static const char* const bandFreqID;
    static const char* const bandGainID;
    static const char* const bandQID;
    static const char* const bandSlopeID;
    static juce::String bandTileID(int band) { return "eqBandTile" + juce::String(band + 1); }

    // The graph. Public so tests can read its geometry and drive its mouse handlers.
    class Graph;

    void paint(juce::Graphics& g) override;
    void resized() override;
    void visibilityChanged() override;

private:
    class BandTile;

    void timerCallback() override;
    void attachBandEditor();
    void refreshBandEditor();
    void layoutTiles();

    // The band count in use, and a band's settings and On switch, as the parameters hold them.
    int bandCount() const;
    OutputEQ::BandSettings bandSettings(int band) const;
    bool isBandOn(int band) const;
    bool isEQOn() const;

    // Sets a parameter by its real value as one host gesture - for the graph's double-click, wheel
    // and type menu, which have no attachment.
    void setAsGesture(const juce::String& id, float realValue);

    double sampleRate() const;

    DOOFAudioProcessor& processor;
    juce::AudioProcessorValueTreeState& apvts;
    std::unique_ptr<Analyzer> analyzer;
    double lastTickMs = 0.0;

    int selectedBand = 0;
    int tilesLaidOutFor = -1;          // the band count the tiles were last laid out for
    juce::Rectangle<int> tileArea;     // where the tiles go, set by resized()

    // The top row.
    juce::Label title { {}, "Output EQ" };
    juce::ToggleButton eqOnButton { "On" };
    juce::ComboBox bandCountBox;
    juce::ToggleButton inputTraceButton { "Input" };
    juce::ToggleButton peakHoldButton { "Peak Hold" };

    std::unique_ptr<Graph> graph;
    std::array<std::unique_ptr<BandTile>, OutputEQ::kMaxBands> tiles;

    // The selected band's editor.
    juce::Label bandTitle;
    juce::Label typeCaption { {}, "Type" }, freqCaption { {}, "Freq" }, gainCaption { {}, "Gain" },
                qCaption { {}, "Q" }, slopeCaption { {}, "Slope" };
    juce::ComboBox typeBox, slopeBox;
    juce::ToggleButton bandOnButton { "On" };
    juce::Slider freqKnob, gainKnob, qKnob;

    // Attachments last, so each is destroyed before the control it drives.
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> eqOnAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> bandCountAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> typeAttachment, slopeAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> bandOnAttachment;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> freqAttachment, gainAttachment, qAttachment;

    static constexpr int kPollHz = 30;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(EQPage)
};

// EQPage::Graph — log frequency across, 20 Hz to 20 kHz. Down the same height, two scales: the
// EQ's ±18 dB for its curve and handles, and the spectrum's -90 to +6 dB, calibrated so a sine
// reads its own peak level (user decision 2026-12-05).
class EQPage::Graph : public juce::Component
{
public:
    explicit Graph(EQPage& owner);

    static constexpr double kMinHz = 20.0, kMaxHz = 20000.0;
    static constexpr float kSpectrumTopDb = 6.0f, kSpectrumBottomDb = -90.0f;
    static constexpr float kHandleRadius = 8.0f;

    float xForFrequency(double hz) const;
    double frequencyAtX(float x) const;
    float yForGain(double db) const;
    double gainAtY(float y) const;
    float yForLevel(float db) const;

    // Where a band's handle sits - frequency across, gain down (0 dB for the types without one) -
    // and which band's handle is under a point, the selected band first; -1 for none.
    juce::Point<float> handlePosition(int band) const;
    int bandAt(juce::Point<float> position) const;

    // Re-reads the traces and the EQ's curve; the page calls it each poll.
    void update();

    // The combined EQ curve, in dB, at each pixel column's frequency - for tests.
    const std::vector<float>& getCurve() const { return curveDb; }
    double getColumnFrequency(int column) const { return columnFrequencies[(size_t) column]; }
    int getNumColumns() const { return (int) columnFrequencies.size(); }

    void paint(juce::Graphics& g) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent& e) override;
    void mouseDrag(const juce::MouseEvent& e) override;
    void mouseUp(const juce::MouseEvent& e) override;
    void mouseDoubleClick(const juce::MouseEvent& e) override;
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override;

    // What picking an entry from a handle's right-click menu does: 1-6 picks a type (the choice
    // index plus one), kMenuToggleOn switches the band on or off. Public for tests, since a test
    // can't click a popup menu.
    void applyTypeMenuResult(int band, int result);
    static constexpr int kMenuToggleOn = 100;

private:
    juce::Rectangle<float> plotArea() const;
    void showTypeMenu(int band);
    void endDrag();
    juce::Path tracePath(const std::vector<float>& levels, bool closed) const;
    juce::Path curvePath(const std::vector<float>& db) const;

    EQPage& page;
    std::vector<double> columnFrequencies;
    std::vector<float> outputLevels, inputLevels, peakLevels;
    std::vector<float> curveDb, selectedCurveDb;

    // What the curves were last computed from, so a poll with nothing changed computes nothing.
    std::vector<OutputEQ::BandSettings> curveSettings;
    std::vector<bool> curveBandsOn;
    double curveRate = 0.0;
    int curveSelected = -1;

    int draggingBand = -1;
    bool draggingGain = false;
    juce::Point<float> dragOffset;
};

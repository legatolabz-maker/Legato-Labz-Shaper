#include <JuceHeader.h>
#include <array>
#include <atomic>

// 16 original curves: hold at floor, then recover by 'end' with shape 'power'
struct Curve { const char* name; float hold, end, power, floor; };
static const Curve curves[16] = {
  {"Classic",.02f,.60f,1.0f,0},   {"Tight",.01f,.35f,1.0f,0},   {"Punch",.08f,.45f,.7f,0},    {"Long",.05f,.95f,1.0f,0},
  {"Soft",.0f,.60f,1.0f,.35f},    {"Gentle",.0f,.45f,.8f,.55f}, {"Late",.20f,.75f,1.0f,0},    {"Pump",.05f,.90f,2.2f,0},
  {"Snap",.02f,.30f,.45f,0},      {"Swell",.0f,1.0f,3.0f,0},    {"Gate",.45f,.55f,1.0f,0},    {"Half",.30f,.70f,1.0f,0},
  {"Rounded",.10f,.80f,1.4f,.1f}, {"Deep",.15f,.90f,1.6f,0},    {"Bounce",.0f,.50f,.6f,.15f}, {"Ramp",.0f,1.0f,1.0f,0}};

static float curveGain (int index, float x, float slope)
{
    if (x < 0.0f || x >= 1.0f) return 1.0f;
    const auto& c = curves[index];
    float t = juce::jlimit (0.0f, 1.0f, (x - c.hold) / (c.end - c.hold));
    t = std::pow (t, c.power * slope);
    return c.floor + (1.0f - c.floor) * t * t * (3.0f - 2.0f * t);
}

using APVTS = juce::AudioProcessorValueTreeState;

static APVTS::ParameterLayout layout()
{
    using namespace juce;
    APVTS::ParameterLayout p;
    StringArray names;
    for (auto& c : curves) names.add (c.name);
    auto id = [] (const char* s) { return ParameterID { s, 1 }; };
    p.add (std::make_unique<AudioParameterChoice> (id ("curve"), "Curve", names, 0),
           std::make_unique<AudioParameterChoice> (id ("rate"), "Rate", StringArray { "1/1", "1/2", "1/4", "1/8" }, 2),
           std::make_unique<AudioParameterChoice> (id ("mode"), "Trigger", StringArray { "Sync", "MIDI", "Audio" }, 0),
           std::make_unique<AudioParameterFloat> (id ("mix"), "Mix", 0.0f, 100.0f, 100.0f),
           std::make_unique<AudioParameterFloat> (id ("slope"), "Slope", NormalisableRange<float> (0.25f, 4.0f, 0.01f, 0.5f), 1.0f),
           std::make_unique<AudioParameterFloat> (id ("shift"), "Shift", -0.25f, 0.25f, 0.0f),
           std::make_unique<AudioParameterFloat> (id ("thresh"), "Threshold dB", -48.0f, 0.0f, -24.0f),
           std::make_unique<AudioParameterBool> (id ("split"), "Band Split", false),
           std::make_unique<AudioParameterFloat> (id ("freq"), "Split Hz", NormalisableRange<float> (40.0f, 2000.0f, 1.0f, 0.4f), 200.0f));
    return p;
}

class Shaper : public juce::AudioProcessor
{
public:
    Shaper() : AudioProcessor (BusesProperties()
        .withInput ("Input", juce::AudioChannelSet::stereo(), true)
        .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
        .withInput ("Sidechain", juce::AudioChannelSet::mono(), true)),
        state (*this, nullptr, "STATE", layout()) {}

    APVTS state;
    std::array<std::atomic<float>, 128> scope {};
    std::atomic<float> position { 0.0f };

    float value (const char* id) const { return state.getRawParameterValue (id)->load(); }

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        auto in = l.getMainInputChannelSet();
        auto side = l.getChannelSet (true, 1);
        return in == l.getMainOutputChannelSet()
            && (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo())
            && (side.isDisabled() || side.size() <= 2);
    }

    void prepareToPlay (double rate, int block) override
    {
        sr = rate;
        filter.prepare ({ rate, (juce::uint32) block, 2 });
        smooth = 1.0f - std::exp (-1.0f / (float) (0.001 * rate));
        gain = 1.0f; elapsed = 1.0e12; freePpq = 0.0; armed = true;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals noDenormals;
        auto main = getBusBuffer (buffer, true, 0);
        auto side = getBusBuffer (buffer, true, 1);

        double bpm = 120.0, ppq = freePpq;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
            {
                bpm = pos->getBpm().orFallback (120.0);
                if (pos->getIsPlaying()) ppq = pos->getPpqPosition().orFallback (freePpq);
            }

        const int curve = (int) value ("curve"), mode = (int) value ("mode");
        const double quarters = 4.0 / (double) (1 << (int) value ("rate"));
        const double length = quarters * 60.0 * sr / bpm, step = bpm / (60.0 * sr);
        const float mix = value ("mix") * 0.01f, slope = value ("slope"), shift = value ("shift");
        const float level = juce::Decibels::decibelsToGain (value ("thresh"));
        const bool split = value ("split") > 0.5f;
        filter.setCutoffFrequency (value ("freq"));

        auto event = midi.begin();
        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            for (; event != midi.end() && (*event).samplePosition <= i; ++event)
                if (mode == 1 && (*event).getMessage().isNoteOn()) elapsed = 0.0;

            float key = 0.0f;
            for (int ch = 0; ch < side.getNumChannels(); ++ch)
                key = juce::jmax (key, std::abs (side.getSample (ch, i)));
            envelope = juce::jmax (key, envelope * 0.999f);
            if (mode == 2 && armed && key > level && elapsed > 0.06 * sr) { elapsed = 0.0; armed = false; }
            if (envelope < level * 0.5f) armed = true;

            double x;
            if (mode == 0) { x = (ppq + i * step) / quarters - shift; x -= std::floor (x); }
            else           { x = elapsed / length - shift; elapsed += 1.0; }

            const float target = 1.0f - mix * (1.0f - curveGain (curve, (float) x, slope));
            gain += smooth * (target - gain);

            float peak = 0.0f;
            for (int ch = 0; ch < main.getNumChannels(); ++ch)
            {
                const float in = main.getSample (ch, i);
                float low, high;
                filter.processSample (ch, in, low, high);
                main.setSample (ch, i, split ? low * gain + high : in * gain);
                peak = juce::jmax (peak, std::abs (in));
            }

            const float view = (float) juce::jlimit (0.0, 0.999, x);
            const int bin = (int) (view * 128.0f);
            if (bin != lastBin) { scope[(size_t) bin] = 0.0f; lastBin = bin; }
            scope[(size_t) bin] = juce::jmax (scope[(size_t) bin].load(), mode == 2 ? key : peak);
            position = view;
        }
        freePpq = ppq + buffer.getNumSamples() * step;
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override                   { return true; }
    const juce::String getName() const override       { return JucePlugin_Name; }
    bool acceptsMidi() const override                 { return JucePlugin_WantsMidiInput; }
    bool producesMidi() const override                { return false; }
    double getTailLengthSeconds() const override      { return 0.0; }
    int getNumPrograms() override                     { return 1; }
    int getCurrentProgram() override                  { return 0; }
    void setCurrentProgram (int) override             {}
    const juce::String getProgramName (int) override  { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& data) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            state.replaceState (juce::ValueTree::fromXml (*xml));
    }

private:
    juce::dsp::LinkwitzRileyFilter<float> filter;
    double sr = 44100.0, elapsed = 1.0e12, freePpq = 0.0;
    float gain = 1.0f, smooth = 0.02f, envelope = 0.0f;
    bool armed = true;
    int lastBin = -1;
};

// Drag left/right = slope, up/down = shift
class Display : public juce::Component, private juce::Timer
{
public:
    explicit Display (Shaper& s) : proc (s) { startTimerHz (30); }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour (juce::Colour (0xff111827));
        g.fillRoundedRectangle (r, 10.0f);
        const float w = r.getWidth(), h = r.getHeight();

        g.setColour (juce::Colour (0x55f59e0b));
        for (int i = 0; i < 128; ++i)
        {
            const float a = juce::jmin (1.0f, proc.scope[(size_t) i].load()) * h;
            g.fillRect (i * w / 128.0f, h - a, w / 128.0f, a);
        }
        juce::Path path;
        for (int i = 0; i <= 300; ++i)
        {
            float x = i / 300.0f - proc.value ("shift");
            if ((int) proc.value ("mode") == 0) x -= std::floor (x);
            const float v = curveGain ((int) proc.value ("curve"), x, proc.value ("slope"));
            const float y = h - 6.0f - v * (h - 12.0f);
            if (i == 0) path.startNewSubPath (0.0f, y); else path.lineTo (i * w / 300.0f, y);
        }
        g.setColour (juce::Colour (0xff5eead4));
        g.strokePath (path, juce::PathStrokeType (3.0f));
        g.setColour (juce::Colours::white.withAlpha (0.5f));
        g.fillRect (proc.position.load() * w, 0.0f, 1.5f, h);
    }
    void mouseDown (const juce::MouseEvent&) override
    {
        startSlope = proc.value ("slope"); startShift = proc.value ("shift");
        for (auto* id : { "slope", "shift" }) proc.state.getParameter (id)->beginChangeGesture();
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        set ("slope", startSlope * std::pow (2.0f, e.getDistanceFromDragStartX() / 150.0f));
        set ("shift", startShift - e.getDistanceFromDragStartY() / 600.0f);
    }
    void mouseUp (const juce::MouseEvent&) override
    {
        for (auto* id : { "slope", "shift" }) proc.state.getParameter (id)->endChangeGesture();
    }

private:
    void set (const char* id, float v)
    {
        auto* p = proc.state.getParameter (id);
        p->setValueNotifyingHost (p->convertTo0to1 (v));
    }
    void timerCallback() override { repaint(); }
    Shaper& proc;
    float startSlope = 1.0f, startShift = 0.0f;
};

class Editor : public juce::AudioProcessorEditor
{
public:
    explicit Editor (Shaper& s) : AudioProcessorEditor (s), proc (s), display (s)
    {
        addAndMakeVisible (display);
        const char* boxIds[] = { "curve", "rate", "mode" };
        for (int i = 0; i < 3; ++i)
        {
            auto* p = dynamic_cast<juce::AudioParameterChoice*> (s.state.getParameter (boxIds[i]));
            boxes[i].addItemList (p->choices, 1);
            addAndMakeVisible (boxes[i]);
            boxLinks[i] = std::make_unique<APVTS::ComboBoxAttachment> (s.state, boxIds[i], boxes[i]);
        }
        const char* ids[] = { "mix", "slope", "shift", "thresh", "freq" };
        for (int i = 0; i < 5; ++i)
        {
            knobs[i].setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            knobs[i].setTextBoxStyle (juce::Slider::TextBoxBelow, false, 72, 18);
            labels[i].setText (s.state.getParameter (ids[i])->getName (20), juce::dontSendNotification);
            labels[i].setJustificationType (juce::Justification::centred);
            addAndMakeVisible (knobs[i]);
            addAndMakeVisible (labels[i]);
            knobLinks[i] = std::make_unique<APVTS::SliderAttachment> (s.state, ids[i], knobs[i]);
        }
        addAndMakeVisible (split);
        splitLink = std::make_unique<APVTS::ButtonAttachment> (s.state, "split", split);
        setSize (640, 440);
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff1f2937));
        g.setColour (juce::Colours::white);
        g.setFont (22.0f);
        g.drawText ("LEGATO LABZ  SHAPER", 16, 8, 400, 30, juce::Justification::centredLeft);
    }
    void resized() override
    {
        split.setBounds (510, 10, 120, 28);
        display.setBounds (16, 46, 608, 220);
        for (int i = 0; i < 3; ++i) boxes[i].setBounds (16 + i * 205, 278, 198, 28);
        for (int i = 0; i < 5; ++i)
        {
            labels[i].setBounds (16 + i * 122, 316, 120, 20);
            knobs[i].setBounds (16 + i * 122, 336, 120, 94);
        }
    }
private:
    Shaper& proc;
    Display display;
    juce::ComboBox boxes[3];
    juce::Slider knobs[5];
    juce::Label labels[5];
    juce::ToggleButton split { "Band Split" };
    std::unique_ptr<APVTS::ComboBoxAttachment> boxLinks[3];
    std::unique_ptr<APVTS::SliderAttachment> knobLinks[5];
    std::unique_ptr<APVTS::ButtonAttachment> splitLink;
};

juce::AudioProcessorEditor* Shaper::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Shaper(); }

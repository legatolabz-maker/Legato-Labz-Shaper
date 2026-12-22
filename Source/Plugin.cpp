#include <JuceHeader.h>
#include <algorithm>
#include <functional>
#include <vector>
#include "Logo.h"
#include <array>
#include <atomic>
#include <cmath>

// ---------------------------------------------------------------- curve model
// A curve is up to 16 points (x 0..1 across the cycle, y 0..1 gain).
// c[i] bends the segment that starts at point i (-1..1, 0 = straight).
struct ShapeCurve { int n = 0; float x[16] {}, y[16] {}, c[16] {}; };

static float evalCurve (const ShapeCurve& d, float x)
{
    if (d.n < 2 || x <= d.x[0]) return d.n > 0 ? d.y[0] : 1.0f;
    for (int i = 0; i < d.n - 1; ++i)
        if (x < d.x[i + 1])
        {
            float t = (x - d.x[i]) / juce::jmax (1.0e-5f, d.x[i + 1] - d.x[i]);
            t = std::pow (t, std::pow (2.0f, 2.0f * d.c[i]));
            return d.y[i] + (d.y[i + 1] - d.y[i]) * t;
        }
    return d.y[d.n - 1];
}

struct Preset { const char* name; float hold, end, power, floor; };
static const Preset presets[16] = {
  {"Classic",.02f,.60f,1.0f,0},   {"Tight",.01f,.35f,1.0f,0},   {"Punch",.08f,.45f,.7f,0},    {"Long",.05f,.95f,1.0f,0},
  {"Soft",.0f,.60f,1.0f,.35f},    {"Gentle",.0f,.45f,.8f,.55f}, {"Late",.20f,.75f,1.0f,0},    {"Pump",.05f,.90f,2.2f,0},
  {"Snap",.02f,.30f,.45f,0},      {"Swell",.0f,1.0f,3.0f,0},    {"Gate",.45f,.55f,1.0f,0},    {"Half",.30f,.70f,1.0f,0},
  {"Rounded",.10f,.80f,1.4f,.1f}, {"Deep",.15f,.90f,1.6f,0},    {"Bounce",.0f,.50f,.6f,.15f}, {"Ramp",.0f,1.0f,1.0f,0}};

static ShapeCurve presetCurve (int index)
{
    const auto& p = presets[juce::jlimit (0, 15, index)];
    ShapeCurve d;
    auto add = [&d] (float x, float y, float c = 0.0f) { d.x[d.n] = x; d.y[d.n] = y; d.c[d.n] = c; ++d.n; };
    add (0.0f, p.floor);
    if (p.hold > 0.0f) add (p.hold, p.floor);
    d.c[d.n - 1] = 0.5f * std::log2 (p.power);
    add (p.end, 1.0f);
    if (p.end < 0.999f) add (1.0f, 1.0f);
    d.x[d.n - 1] = (p.end >= 0.999f) ? 1.0f : d.x[d.n - 1];
    return d;
}

static juce::String curveToString (const ShapeCurve& d)
{
    juce::StringArray s;
    for (int i = 0; i < d.n; ++i) s.add (juce::String (d.x[i], 4) + "," + juce::String (d.y[i], 4) + "," + juce::String (d.c[i], 4));
    return s.joinIntoString (";");
}

static bool curveFromString (const juce::String& text, ShapeCurve& out)
{
    ShapeCurve d;
    for (auto& item : juce::StringArray::fromTokens (text, ";", ""))
    {
        auto f = juce::StringArray::fromTokens (item, ",", "");
        if (f.size() != 3 || d.n >= 16) return false;
        d.x[d.n] = juce::jlimit (0.0f, 1.0f, f[0].getFloatValue());
        d.y[d.n] = juce::jlimit (0.0f, 1.0f, f[1].getFloatValue());
        d.c[d.n] = juce::jlimit (-1.0f, 1.0f, f[2].getFloatValue());
        ++d.n;
    }
    if (d.n < 2) return false;
    out = d;
    return true;
}

// ----------------------------------------------------------------- parameters
using APVTS = juce::AudioProcessorValueTreeState;

static APVTS::ParameterLayout layout()
{
    using namespace juce;
    APVTS::ParameterLayout p;
    auto id = [] (const char* s) { return ParameterID { s, 1 }; };
    p.add (std::make_unique<AudioParameterChoice> (id ("rate"), "Rate", StringArray { "1/1", "1/2", "1/4", "1/8", "1/16", "1/32", "1 bar", "2 bar", "4 bar" }, 2),
           std::make_unique<AudioParameterChoice> (id ("mode"), "Trigger", StringArray { "Sync", "MIDI", "Audio" }, 0),
           std::make_unique<AudioParameterFloat> (id ("mix"), "Mix", 0.0f, 100.0f, 100.0f),
           std::make_unique<AudioParameterFloat> (id ("shift"), "Shift", -0.25f, 0.25f, 0.0f),
           std::make_unique<AudioParameterFloat> (id ("thresh"), "Threshold", -48.0f, 0.0f, -24.0f),
           std::make_unique<AudioParameterBool> (id ("split"), "Band Split", false),
           std::make_unique<AudioParameterFloat> (id ("freq"), "Split", NormalisableRange<float> (40.0f, 2000.0f, 1.0f, 0.4f), 200.0f),
           std::make_unique<AudioParameterFloat> (id ("hp"), "High-Pass", NormalisableRange<float> (20.0f, 2000.0f, 1.0f, 0.4f), 20.0f),
           std::make_unique<AudioParameterFloat> (id ("lp"), "Low-Pass", NormalisableRange<float> (1000.0f, 20000.0f, 1.0f, 0.4f), 20000.0f));
    return p;
}

// ------------------------------------------------------------------ processor
class Shaper : public juce::AudioProcessor
{
public:
    Shaper() : AudioProcessor (BusesProperties()
        .withInput ("Input", juce::AudioChannelSet::stereo(), true)
        .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
        .withInput ("Sidechain", juce::AudioChannelSet::mono(), true)),
        state (*this, nullptr, "STATE", layout())
    {
        shared = presetCurve (0);
    }

    APVTS state;
    std::array<std::atomic<float>, 128> scope {};
    std::atomic<float> position { 0.0f };
    juce::String presetName { "Classic" };

    float value (const char* id) const { return state.getRawParameterValue (id)->load(); }

    void setCurve (const ShapeCurve& d)
    {
        { juce::SpinLock::ScopedLockType l (curveLock); shared = d; }
        dirty = true;
    }
    ShapeCurve getCurve() const { juce::SpinLock::ScopedLockType l (curveLock); return shared; }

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
        juce::dsp::ProcessSpec spec { rate, (juce::uint32) block, 2 };
        for (auto* f : { &split, &hpFilter, &lpFilter }) f->prepare (spec);
        hpFilter.setType (juce::dsp::LinkwitzRileyFilterType::highpass);
        lpFilter.setType (juce::dsp::LinkwitzRileyFilterType::lowpass);
        smooth = 1.0f - std::exp (-1.0f / (float) (0.001 * rate));
        gain = 1.0f; elapsed = 1.0e12; freePpq = 0.0; armed = true; dirty = true;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals noDenormals;
        auto main = getBusBuffer (buffer, true, 0);
        auto side = getBusBuffer (buffer, true, 1);

        if (dirty.load())
        {
            juce::SpinLock::ScopedTryLockType l (curveLock);
            if (l.isLocked())
            {
                for (int i = 0; i <= 1024; ++i) table[(size_t) i] = evalCurve (shared, (float) i / 1024.0f);
                dirty = false;
            }
        }

        double bpm = 120.0, ppq = freePpq, barQ = 4.0;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
            {
                bpm = pos->getBpm().orFallback (120.0);
                if (auto ts = pos->getTimeSignature()) barQ = ts->numerator * 4.0 / (double) juce::jmax (1, ts->denominator);
                if (pos->getIsPlaying()) ppq = pos->getPpqPosition().orFallback (freePpq);
            }

        const int mode = (int) value ("mode");
        const int rateIdx = (int) value ("rate");
        const double quarters = rateIdx <= 5 ? 4.0 / (double) (1 << rateIdx)
                                              : barQ * (rateIdx == 6 ? 1.0 : rateIdx == 7 ? 2.0 : 4.0);
        const double length = quarters * 60.0 * sr / bpm, step = bpm / (60.0 * sr);
        const float mix = value ("mix") * 0.01f, shift = value ("shift");
        const float level = juce::Decibels::decibelsToGain (value ("thresh"));
        const bool doSplit = value ("split") > 0.5f;
        const float hp = value ("hp"), lp = value ("lp");
        const bool hpOn = hp > 21.0f, lpOn = lp < 19900.0f;
        const float nyq = (float) sr * 0.45f;
        split.setCutoffFrequency (juce::jmin (value ("freq"), nyq));
        hpFilter.setCutoffFrequency (juce::jmin (hp, nyq));
        lpFilter.setCutoffFrequency (juce::jmin (lp, nyq));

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

            float shaped = 1.0f;
            if (x >= 0.0 && x < 1.0)
            {
                const float pos = (float) x * 1024.0f;
                const int k = (int) pos;
                shaped = table[(size_t) k] + (table[(size_t) k + 1] - table[(size_t) k]) * (pos - (float) k);
            }
            const float target = 1.0f - mix * (1.0f - shaped);
            gain += smooth * (target - gain);

            float peak = 0.0f;
            for (int ch = 0; ch < main.getNumChannels(); ++ch)
            {
                const float in = main.getSample (ch, i);
                float low, high, a, b;
                split.processSample (ch, in, low, high);
                float v = doSplit ? low * gain + high : in * gain;
                hpFilter.processSample (ch, v, a, b);
                if (hpOn) v = b;
                lpFilter.processSample (ch, v, a, b);
                if (lpOn) v = a;
                main.setSample (ch, i, v);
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

    juce::ValueTree currentTree()
    {
        auto tree = state.copyState();
        tree.setProperty ("curve", curveToString (getCurve()), nullptr);
        tree.setProperty ("preset", presetName, nullptr);
        return tree;
    }
    void loadTree (juce::ValueTree tree)
    {
        state.replaceState (tree);
        ShapeCurve d;
        if (curveFromString (tree.getProperty ("curve").toString(), d)) setCurve (d);
        presetName = tree.getProperty ("preset", "Classic").toString();
    }

    void getStateInformation (juce::MemoryBlock& data) override
    {
        if (auto xml = currentTree().createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) loadTree (juce::ValueTree::fromXml (*xml));
    }

private:
    juce::dsp::LinkwitzRileyFilter<float> split, hpFilter, lpFilter;
    mutable juce::SpinLock curveLock;
    ShapeCurve shared;
    std::atomic<bool> dirty { true };
    std::array<float, 1026> table {};
    double sr = 44100.0, elapsed = 1.0e12, freePpq = 0.0;
    float gain = 1.0f, smooth = 0.02f, envelope = 0.0f;
    bool armed = true;
    int lastBin = -1;
};

// ------------------------------------------------------------------------ look
namespace Labz
{
    const juce::Colour bg    { 0xff0e1014 };
    const juce::Colour panel { 0xff161a21 };
    const juce::Colour edge  { 0xff2a303a };
    const juce::Colour gold  { 0xffd0a939 };
    const juce::Colour ivory { 0xffece6d8 };
    const juce::Colour muted { 0xff8b919c };
}

struct LabzLook : juce::LookAndFeel_V4
{
    LabzLook()
    {
        using namespace Labz;
        setColour (juce::ComboBox::backgroundColourId, panel);
        setColour (juce::ComboBox::outlineColourId, edge);
        setColour (juce::ComboBox::textColourId, ivory);
        setColour (juce::ComboBox::arrowColourId, gold);
        setColour (juce::PopupMenu::backgroundColourId, panel);
        setColour (juce::PopupMenu::textColourId, ivory);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, gold.withAlpha (0.25f));
        setColour (juce::PopupMenu::highlightedTextColourId, ivory);
        setColour (juce::Slider::textBoxTextColourId, ivory);
        setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
        setColour (juce::ToggleButton::textColourId, ivory);
        setColour (juce::ToggleButton::tickColourId, gold);
        setColour (juce::ToggleButton::tickDisabledColourId, muted);
        setColour (juce::Label::textColourId, muted);
    }

    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, juce::Slider&) override
    {
        auto r = juce::Rectangle<float> ((float) x, (float) y, (float) w, (float) h).reduced (6.0f);
        const float d = juce::jmin (r.getWidth(), r.getHeight());
        r = r.withSizeKeepingCentre (d, d);
        const auto c = r.getCentre();
        const float rad = d * 0.5f, ang = a0 + pos * (a1 - a0);

        juce::Path track, val;
        track.addCentredArc (c.x, c.y, rad, rad, 0.0f, a0, a1, true);
        val.addCentredArc (c.x, c.y, rad, rad, 0.0f, a0, ang, true);
        g.setColour (Labz::edge);
        g.strokePath (track, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        g.setColour (Labz::gold);
        g.strokePath (val, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        auto body = r.reduced (9.0f);
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xff262c36), body.getX(), body.getY(),
                                                 juce::Colour (0xff12151b), body.getRight(), body.getBottom(), false));
        g.fillEllipse (body);
        g.setColour (Labz::edge);
        g.drawEllipse (body, 1.0f);

        juce::Path p;
        p.addRoundedRectangle (-1.4f, -(body.getHeight() * 0.5f - 3.0f), 2.8f, body.getHeight() * 0.28f, 1.2f);
        g.setColour (Labz::ivory);
        g.fillPath (p, juce::AffineTransform::rotation (ang).translated (c.x, c.y));
    }
};

// -------------------------------------------------------------- curve display
class Display : public juce::Component, private juce::Timer
{
public:
    explicit Display (Shaper& s) : proc (s), d (s.getCurve()) { startTimerHz (30); }

    void paint (juce::Graphics& g) override
    {
        auto full = getLocalBounds().toFloat();
        g.setColour (Labz::panel);
        g.fillRoundedRectangle (full, 12.0f);
        g.setColour (Labz::edge);
        g.drawRoundedRectangle (full.reduced (0.5f), 12.0f, 1.0f);

        const auto a = area();
        for (int i = 0; i <= 8; ++i)
        {
            g.setColour (juce::Colours::white.withAlpha (i % 2 == 0 ? 0.07f : 0.03f));
            const float gx = a.getX() + a.getWidth() * (float) i / 8.0f;
            g.drawVerticalLine ((int) gx, a.getY(), a.getBottom());
        }
        for (int i = 0; i <= 4; ++i)
        {
            g.setColour (juce::Colours::white.withAlpha (i % 2 == 0 ? 0.07f : 0.03f));
            g.drawHorizontalLine ((int) (a.getY() + a.getHeight() * (float) i / 4.0f), a.getX(), a.getRight());
        }

        g.setColour (Labz::gold.withAlpha (0.14f));
        for (int i = 0; i < 128; ++i)
        {
            const float v = juce::jmin (1.0f, proc.scope[(size_t) i].load()) * a.getHeight();
            g.fillRect (a.getX() + i * a.getWidth() / 128.0f, a.getBottom() - v, a.getWidth() / 128.0f + 0.5f, v);
        }

        juce::Path line, fill;
        for (int i = 0; i <= 320; ++i)
        {
            const float x = (float) i / 320.0f;
            const auto p = toPix (x, evalCurve (d, x));
            if (i == 0) { line.startNewSubPath (p); fill.startNewSubPath (a.getX(), a.getBottom()); fill.lineTo (p); }
            else        { line.lineTo (p); fill.lineTo (p); }
        }
        fill.lineTo (a.getRight(), a.getBottom());
        fill.closeSubPath();
        g.setGradientFill (juce::ColourGradient (Labz::gold.withAlpha (0.30f), 0.0f, a.getY(),
                                                 Labz::gold.withAlpha (0.0f), 0.0f, a.getBottom(), false));
        g.fillPath (fill);
        g.setColour (Labz::gold);
        g.strokePath (line, juce::PathStrokeType (2.4f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        g.setColour (Labz::ivory.withAlpha (0.55f));
        g.fillRect (a.getX() + proc.position.load() * a.getWidth(), a.getY(), 1.5f, a.getHeight());

        for (int i = 0; i < d.n; ++i)
        {
            const auto p = toPix (d.x[i], d.y[i]);
            const float r = (i == hover || i == drag) ? 7.0f : 5.5f;
            g.setColour (Labz::bg);
            g.fillEllipse (p.x - r - 2.0f, p.y - r - 2.0f, 2.0f * r + 4.0f, 2.0f * r + 4.0f);
            g.setColour (Labz::ivory);
            g.fillEllipse (p.x - r, p.y - r, 2.0f * r, 2.0f * r);
            g.setColour (Labz::gold);
            g.drawEllipse (p.x - r, p.y - r, 2.0f * r, 2.0f * r, 1.6f);
        }

        g.setColour (Labz::muted);
        g.setFont (juce::Font (juce::FontOptions (10.5f)));
        g.drawText ("double-click: add / remove point    drag: move    option-drag: bend    right-click: remove",
                    getLocalBounds().reduced (16, 6), juce::Justification::bottomLeft);
    }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const int h = hit (e.position);
        if (h != hover) { hover = h; repaint(); }
    }
    void mouseExit (const juce::MouseEvent&) override { hover = -1; repaint(); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        const int h = hit (e.position);
        if (e.mods.isPopupMenu()) { removePoint (h); return; }
        if (e.mods.isAltDown()) { bend = segmentAt (e.position.x); if (bend >= 0) startC = d.c[bend]; return; }
        drag = h;
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (drag >= 0)
        {
            const auto p = fromPix (e.position);
            float x = p.x;
            if (drag == 0) x = 0.0f;
            else if (drag == d.n - 1) x = 1.0f;
            else x = juce::jlimit (d.x[drag - 1] + 0.01f, d.x[drag + 1] - 0.01f, x);
            d.x[drag] = x;
            d.y[drag] = juce::jlimit (0.0f, 1.0f, p.y);
            proc.setCurve (d);
        }
        else if (bend >= 0)
        {
            d.c[bend] = juce::jlimit (-1.0f, 1.0f, startC - (float) e.getDistanceFromDragStartY() / 80.0f);
            proc.setCurve (d);
        }
        repaint();
    }
    void mouseUp (const juce::MouseEvent&) override { drag = -1; bend = -1; }

    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        const int h = hit (e.position);
        if (h >= 0) { removePoint (h); return; }
        if (d.n >= 16 || ! area().contains (e.position)) return;
        const auto p = fromPix (e.position);
        int j = 1;
        while (j < d.n - 1 && d.x[j] < p.x) ++j;
        for (int k = d.n; k > j; --k) { d.x[k] = d.x[k - 1]; d.y[k] = d.y[k - 1]; d.c[k] = d.c[k - 1]; }
        d.x[j] = juce::jlimit (d.x[j - 1] + 0.01f, d.x[j + 1] - 0.01f, p.x);
        d.y[j] = juce::jlimit (0.0f, 1.0f, p.y);
        d.c[j] = 0.0f;
        ++d.n;
        proc.setCurve (d);
        repaint();
    }

private:
    juce::Rectangle<float> area() const { return getLocalBounds().toFloat().reduced (18.0f, 18.0f).withTrimmedBottom (12.0f); }
    juce::Point<float> toPix (float x, float y) const
    {
        const auto a = area();
        return { a.getX() + x * a.getWidth(), a.getBottom() - y * a.getHeight() };
    }
    juce::Point<float> fromPix (juce::Point<float> p) const
    {
        const auto a = area();
        return { juce::jlimit (0.0f, 1.0f, (p.x - a.getX()) / a.getWidth()), juce::jlimit (0.0f, 1.0f, (a.getBottom() - p.y) / a.getHeight()) };
    }
    int hit (juce::Point<float> p) const
    {
        for (int i = 0; i < d.n; ++i)
            if (toPix (d.x[i], d.y[i]).getDistanceFrom (p) <= 11.0f) return i;
        return -1;
    }
    int segmentAt (float px) const
    {
        const float x = fromPix ({ px, 0.0f }).x;
        for (int i = 0; i < d.n - 1; ++i)
            if (x < d.x[i + 1]) return i;
        return -1;
    }
    void removePoint (int i)
    {
        if (i <= 0 || i >= d.n - 1) return;
        for (int k = i; k < d.n - 1; ++k) { d.x[k] = d.x[k + 1]; d.y[k] = d.y[k + 1]; d.c[k] = d.c[k + 1]; }
        --d.n;
        hover = -1;
        proc.setCurve (d);
        repaint();
    }
    void timerCallback() override
    {
        if (drag < 0 && bend < 0) d = proc.getCurve();
        repaint();
    }

    Shaper& proc;
    ShapeCurve d;
    int drag = -1, bend = -1, hover = -1;
    float startC = 0.0f;
};

// -------------------------------------------------------------------- presets
static juce::File presetDir()
{
    auto base = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory);
   #if JUCE_MAC
    base = base.getChildFile ("Application Support");
   #endif
    auto dir = base.getChildFile ("Legato Labz").getChildFile ("Shaper").getChildFile ("Presets");
    dir.createDirectory();
    return dir;
}

struct PresetItem { juce::String name; int factory = -1; juce::File file; };

static std::vector<PresetItem> allPresets()
{
    std::vector<PresetItem> v, users;
    for (int i = 0; i < 16; ++i) v.push_back ({ juce::String (presets[i].name), i, juce::File() });
    for (auto& f : presetDir().findChildFiles (juce::File::findFiles, false, "*.lshp"))
        users.push_back ({ f.getFileNameWithoutExtension(), -1, f });
    std::sort (users.begin(), users.end(), [] (const PresetItem& a, const PresetItem& b) { return a.name.compareIgnoreCase (b.name) < 0; });
    v.insert (v.end(), users.begin(), users.end());
    return v;
}

class PresetBar : public juce::Component
{
public:
    std::function<void()> onClick;
    juce::String text;

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (Labz::panel);
        g.fillRoundedRectangle (r, 7.0f);
        g.setColour (Labz::edge);
        g.drawRoundedRectangle (r, 7.0f, 1.0f);
        g.setColour (Labz::ivory);
        g.setFont (juce::Font (juce::FontOptions (13.0f)));
        g.drawText (text, getLocalBounds().withTrimmedLeft (12).withTrimmedRight (28), juce::Justification::centredLeft, true);
        juce::Path tri;
        const float cx = r.getRight() - 15.0f, cy = r.getCentreY();
        tri.addTriangle (cx - 4.5f, cy - 2.5f, cx + 4.5f, cy - 2.5f, cx, cy + 3.0f);
        g.setColour (Labz::gold);
        g.fillPath (tri);
    }
    void mouseUp (const juce::MouseEvent& e) override { if (contains (e.getPosition()) && onClick) onClick(); }
};

// ---------------------------------------------------------------------- editor
class Editor : public juce::AudioProcessorEditor
{
public:
    explicit Editor (Shaper& s) : AudioProcessorEditor (s), proc (s), display (s)
    {
        setLookAndFeel (&look);
        markImg = juce::ImageCache::getFromMemory (LogoData::mark, LogoData::markSize);
        wordImg = juce::ImageCache::getFromMemory (LogoData::word, LogoData::wordSize);
        addAndMakeVisible (display);

        const char* boxIds[] = { "mode", "rate" };
        for (int i = 0; i < 2; ++i)
        {
            auto* p = dynamic_cast<juce::AudioParameterChoice*> (s.state.getParameter (boxIds[i]));
            boxes[i].addItemList (p->choices, 1);
            addAndMakeVisible (boxes[i]);
            boxLinks[i] = std::make_unique<APVTS::ComboBoxAttachment> (s.state, boxIds[i], boxes[i]);
        }

        const char* ids[]   = { "mix", "shift", "thresh", "freq", "hp", "lp" };
        const char* names[] = { "MIX", "SHIFT", "THRESHOLD", "SPLIT", "HIGH-PASS", "LOW-PASS" };
        for (int i = 0; i < 6; ++i)
        {
            knobs[i].setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            knobs[i].setTextBoxStyle (juce::Slider::TextBoxBelow, false, 90, 18);
            knobs[i].setDoubleClickReturnValue (true, s.state.getParameter (ids[i])->convertFrom0to1 (s.state.getParameter (ids[i])->getDefaultValue()));
            labels[i].setText (names[i], juce::dontSendNotification);
            labels[i].setJustificationType (juce::Justification::centred);
            labels[i].setFont (juce::Font (juce::FontOptions (11.0f)).withExtraKerningFactor (0.18f));
            addAndMakeVisible (knobs[i]);
            addAndMakeVisible (labels[i]);
            knobLinks[i] = std::make_unique<APVTS::SliderAttachment> (s.state, ids[i], knobs[i]);
        }
        auto hz = [] (double v) { return v >= 1000.0 ? juce::String (v / 1000.0, 1) + " kHz" : juce::String (juce::roundToInt (v)) + " Hz"; };
        knobs[0].textFromValueFunction = [] (double v) { return juce::String (juce::roundToInt (v)) + " %"; };
        knobs[1].textFromValueFunction = [] (double v) { return juce::String (v * 100.0, 1) + " %"; };
        knobs[2].textFromValueFunction = [] (double v) { return juce::String (v, 1) + " dB"; };
        knobs[3].textFromValueFunction = hz;
        knobs[4].textFromValueFunction = [hz] (double v) { return v <= 21.0 ? juce::String ("Off") : hz (v); };
        knobs[5].textFromValueFunction = [hz] (double v) { return v >= 19900.0 ? juce::String ("Off") : hz (v); };
        for (auto& k : knobs) k.updateText();

        addAndMakeVisible (split);
        splitLink = std::make_unique<APVTS::ButtonAttachment> (s.state, "split", split);

        addAndMakeVisible (prev);
        addAndMakeVisible (next);
        addAndMakeVisible (presetBar);
        addAndMakeVisible (saveButton);
        prev.onClick = [this] { step (-1); };
        next.onClick = [this] { step (1); };
        presetBar.onClick = [this] { showMenu(); };
        saveButton.onClick = [this] { askSave(); };
        saveButton.setColour (juce::TextButton::buttonColourId, Labz::panel);
        saveButton.setColour (juce::TextButton::textColourOffId, Labz::gold);
        refreshName();
        setSize (720, 504);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xff171b23), 0.0f, 0.0f, Labz::bg, 0.0f, (float) getHeight(), false));
        g.fillAll();

        if (markImg.isValid() && wordImg.isValid())
        {
            g.setImageResamplingQuality (juce::Graphics::highResamplingQuality);
            const float lh = 60.0f, y = 14.0f;
            const float mw = lh * (float) markImg.getWidth() / (float) markImg.getHeight();
            const float ww = lh * (float) wordImg.getWidth() / (float) wordImg.getHeight();
            g.drawImage (markImg, juce::Rectangle<float> (22.0f, y, mw, lh), juce::RectanglePlacement::centred);
            g.drawImage (wordImg, juce::Rectangle<float> (22.0f + mw + 14.0f, y, ww, lh), juce::RectanglePlacement::centred);
        }
        g.setColour (Labz::gold.withAlpha (0.35f));
        g.fillRect (20.0f, 86.0f, (float) getWidth() - 40.0f, 1.0f);
    }

    void resized() override
    {
        prev.setBounds (424, 32, 24, 24);
        presetBar.setBounds (452, 30, 156, 28);
        next.setBounds (612, 32, 24, 24);
        saveButton.setBounds (644, 30, 56, 28);
        display.setBounds (20, 98, 680, 218);
        boxes[0].setBounds (20, 330, 150, 28);
        boxes[1].setBounds (182, 330, 130, 28);
        split.setBounds (326, 330, 150, 28);
        for (int i = 0; i < 6; ++i)
        {
            const int x = 20 + i * 113;
            labels[i].setBounds (x, 370, 113, 16);
            knobs[i].setBounds (x, 386, 113, 104);
        }
    }

private:
    void refreshName() { presetBar.text = proc.presetName; presetBar.repaint(); }

    void loadItem (const PresetItem& it)
    {
        if (it.factory >= 0)
        {
            proc.setCurve (presetCurve (it.factory));
            proc.presetName = it.name;
        }
        else if (auto xml = juce::XmlDocument::parse (it.file))
        {
            proc.loadTree (juce::ValueTree::fromXml (*xml));
            proc.presetName = it.name;
        }
        refreshName();
    }

    void step (int dir)
    {
        auto v = allPresets();
        int idx = 0;
        for (size_t i = 0; i < v.size(); ++i) if (v[i].name == proc.presetName) idx = (int) i;
        idx = (idx + dir + (int) v.size()) % (int) v.size();
        loadItem (v[(size_t) idx]);
    }

    void savePreset (const juce::String& rawName)
    {
        const auto name = juce::File::createLegalFileName (rawName.trim());
        if (name.isEmpty()) return;
        proc.presetName = name;
        if (auto xml = proc.currentTree().createXml())
            presetDir().getChildFile (name + ".lshp").replaceWithText (xml->toString());
        refreshName();
    }

    void askSave()
    {
        auto* w = new juce::AlertWindow ("Save preset", "Name your preset:", juce::MessageBoxIconType::NoIcon, this);
        w->addTextEditor ("name", proc.presetName);
        w->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
        w->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        juce::Component::SafePointer<Editor> safe (this);
        w->enterModalState (true, juce::ModalCallbackFunction::create ([safe, w] (int r)
        {
            if (r == 1 && safe != nullptr) safe->savePreset (w->getTextEditorContents ("name"));
        }), true);
    }

    void showMenu()
    {
        auto v = allPresets();
        juce::PopupMenu menu, factory, del;
        menu.addSectionHeader ("User presets");
        int users = 0;
        for (size_t i = 0; i < v.size(); ++i)
        {
            const bool tick = v[i].name == proc.presetName;
            if (v[i].factory >= 0) factory.addItem ((int) i + 1, v[i].name, true, tick);
            else { menu.addItem ((int) i + 1, v[i].name, true, tick); del.addItem ((int) i + 1001, v[i].name); ++users; }
        }
        if (users == 0) menu.addItem (9999, "No user presets yet", false, false);
        menu.addSeparator();
        menu.addSubMenu ("Factory curves", factory);
        menu.addSeparator();
        menu.addItem (2000, "Save preset...");
        if (users > 0) menu.addSubMenu ("Delete preset", del);
        menu.addItem (2001, "Show presets folder");

        juce::Component::SafePointer<Editor> safe (this);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&presetBar), [safe, v] (int r)
        {
            if (safe == nullptr || r == 0 || r == 9999) return;
            if (r >= 1001 && r < 2000)      v[(size_t) (r - 1001)].file.moveToTrash();
            else if (r == 2000)             safe->askSave();
            else if (r == 2001)             presetDir().revealToUser();
            else if (r >= 1 && r <= (int) v.size()) safe->loadItem (v[(size_t) (r - 1)]);
        });
    }

    Shaper& proc;
    LabzLook look;
    Display display;
    PresetBar presetBar;
    juce::ArrowButton prev { "prev", 0.5f, Labz::gold }, next { "next", 0.0f, Labz::gold };
    juce::TextButton saveButton { "Save" };
    juce::ComboBox boxes[2];
    juce::Slider knobs[6];
    juce::Label labels[6];
    juce::ToggleButton split { "Band Split" };
    juce::Image markImg, wordImg;
    std::unique_ptr<APVTS::ComboBoxAttachment> boxLinks[2];
    std::unique_ptr<APVTS::SliderAttachment> knobLinks[6];
    std::unique_ptr<APVTS::ButtonAttachment> splitLink;
};

juce::AudioProcessorEditor* Shaper::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Shaper(); }

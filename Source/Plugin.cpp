#include <JuceHeader.h>

enum Fx { ST8, ST16, ST32, STACC, STOP, START, REV, HALF, GLITCH, GATE, TRANCE, PUMP, PAN, LPDOWN, RISER, WAH,
          OPEN, FREEZE, DUB, PING, PHONE, LOFI, DIST, VOCODER, ROBOT, FLANGER, PHASER, CHORUS, OCTUP, OCTDOWN, SHIMMER, NUM };
static const char* names[NUM] = { "Stutter 1/8", "Stutter 1/16", "Stutter 1/32", "Stutter acelerando", "Tape stop", "Tape start",
    "Al revés", "Media velocidad", "Glitch aleatorio", "Gate 1/16", "Gate trance", "Bombeo sidechain", "Autopan",
    "Filtro que se cierra", "Riser (corta graves)", "Wah rítmico", "Abre y cierra con reverb", "Reverb congelada", "Delay dub",
    "Eco ping-pong", "Teléfono", "Lo-fi 8 bits", "Distorsión", "Vocoder (acordes por sidechain)", "Robot", "Flanger", "Phaser",
    "Chorus ancho", "Octava arriba", "Octava abajo", "Shimmer" };
static juce::StringArray presetNames()
{
    juce::StringArray a;
    for (auto* n : names) a.add(juce::String::fromUTF8(n));
    return a;
}

class Magister : public juce::AudioProcessor
{
public:
    juce::AudioProcessorValueTreeState state;
    Magister() : AudioProcessor(BusesProperties().withInput("In", juce::AudioChannelSet::stereo())
                                                 .withOutput("Out", juce::AudioChannelSet::stereo())
                                                 .withInput("Sidechain", juce::AudioChannelSet::stereo(), false)),
                 state(*this, nullptr, "magister", layout()) {}
    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        juce::AudioProcessorValueTreeState::ParameterLayout l;
        l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID{"mix", 1}, "Mix", 0.0f, 1.0f, 0.0f));
        l.add(std::make_unique<juce::AudioParameterChoice>(juce::ParameterID{"preset", 1}, "Efecto", presetNames(), 0));
        return l;
    }

    void prepareToPlay(double rate, int) override
    {
        sr = (float) rate;
        for (int c = 0; c < 2; ++c)
        {
            ring[c].assign((size_t) (rate * 12), 0.0f);
            echo[c].assign((size_t) (rate * 3), 0.0f);
            cap[c].assign((size_t) (rate * 4), 0.0f);
        }
        juce::dsp::ProcessSpec spec { rate, 1, 2 };
        filter.prepare(spec);
        for (int b = 0; b < bands; ++b)
        {
            const float f = 150.0f * std::pow(50.0f, (float) b / (bands - 1));
            for (auto* v : { &analysis[b], &synth[b] })
            {
                v->prepare(spec);
                v->setType(juce::dsp::StateVariableTPTFilterType::bandpass);
                v->setCutoffFrequency(juce::jmin(f, sr * 0.45f));
                v->setResonance(6.0f);
            }
        }
        reverb.setSampleRate(rate);
        mix.reset(rate, 0.01);
        w = ew = 0; active = false; current = -1;
        restart();
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& b) const override
    {
        const auto side = b.getChannelSet(true, 1);
        return b.getMainInputChannelSet() == juce::AudioChannelSet::stereo()
            && b.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
            && (side.isDisabled() || side == juce::AudioChannelSet::mono() || side == juce::AudioChannelSet::stereo());
    }
    // Cada vez que el Mix sube desde cero, el efecto empieza desde el principio
    void restart()
    {
        t = 0; lag = 0; shift = 0; glitchLen = 1; glitchMode = 0;
        filter.reset(); reverb.reset();
        for (int b = 0; b < bands; ++b) { analysis[b].reset(); synth[b].reset(); env[b] = 0; }
        for (int c = 0; c < 2; ++c)
        {
            std::fill(echo[c].begin(), echo[c].end(), 0.0f);
            held[c] = damp[c] = 0;
            for (auto& z : ap[c]) z = 0;
        }
    }

    static float read(const std::vector<float>& b, int head, float delay)
    {
        const int n = (int) b.size();
        float p = (float) head - delay;
        while (p < 0) p += (float) n;
        const int i = (int) p;
        const float f = p - (float) i;
        return b[(size_t) (i % n)] * (1 - f) + b[(size_t) ((i + 1) % n)] * f;
    }
    // Repite el primer trozo capturado, con fundidos para evitar clics
    float repeat(int c, int len, float in) const
    {
        len = juce::jlimit(64, (int) cap[c].size(), len);
        const int p = t % len;
        const float fade = juce::jmin(1.0f, (float) juce::jmin(p, len - p) / (0.002f * sr));
        return t < len ? in : cap[c][(size_t) p] * fade;
    }
    // Cambio de tono con dos cabezales cruzados
    float pitched(int c) const
    {
        const float window = 0.06f * sr, a = shift, b = std::fmod(shift + 0.5f, 1.0f);
        return read(ring[c], w, a * window + 1) * std::sin(juce::MathConstants<float>::pi * a)
             + read(ring[c], w, b * window + 1) * std::sin(juce::MathConstants<float>::pi * b);
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        double bpm = 120.0;
        // acordes que llegan por sidechain (portadora del vocoder)
        auto side = getBusCount(true) > 1 ? getBusBuffer(buffer, true, 1) : juce::AudioBuffer<float>();
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
                if (auto b = pos->getBpm()) bpm = juce::jlimit(50.0, 300.0, *b);
        const float beat = (float) (60.0 / bpm) * sr;
        const int fx = (int) *state.getRawParameterValue("preset");
        const float target = *state.getRawParameterValue("mix");
        mix.setTargetValue(target);
        if (fx != current) { current = fx; restart(); }

        juce::Reverb::Parameters rp;
        rp.roomSize = 0.88f; rp.damping = 0.3f; rp.wetLevel = 0.4f; rp.dryLevel = 0.0f; rp.width = 1.0f;
        rp.freezeMode = 0.0f;

        using Type = juce::dsp::StateVariableTPTFilterType;
        filter.setType(fx == RISER ? Type::highpass : (fx == WAH || fx == PHONE) ? Type::bandpass : Type::lowpass);
        filter.setResonance(fx == WAH ? 4.0f : fx == PHONE ? 1.2f : 0.9f);

        for (int s = 0; s < buffer.getNumSamples(); ++s)
        {
            if (target > 0.001f && ! active) { active = true; restart(); }
            const float m = mix.getNextValue();
            if (target <= 0.001f && m <= 0.001f) active = false;

            float in[2] { buffer.getSample(0, s), buffer.getSample(1, s) };
            for (int c = 0; c < 2; ++c)
            {
                ring[c][(size_t) w] = in[c];
                if (t < (int) cap[c].size()) cap[c][(size_t) t] = in[c];
            }
            float out[2] { in[0], in[1] };

            if (active)
            {
                const float beats = (float) t / beat;
                const float lfo = 0.5f - 0.5f * std::cos(juce::MathConstants<float>::twoPi * beats); // 1 ciclo por pulso
                const float step = std::fmod(beats * 4.0f, 1.0f);                                  // semicorcheas
                const float twoBars = 0.5f - 0.5f * std::cos(juce::MathConstants<float>::twoPi * beats / 8.0f);

                if (fx == GLITCH && t % juce::jmax(1, (int) (beat / 2)) == 0)
                {
                    glitchMode = random.nextInt(4);
                    glitchLen = (int) (beat / (float) (4 << random.nextInt(3)));
                }
                if (fx == STOP)  lag += juce::jmin(1.0f, beats / 2.0f);
                if (fx == START) lag = beats < 2.0f ? lag + 1.0f - beats / 2.0f : 0.0f;

                float cutoff = 0;
                if (fx == LPDOWN) cutoff = 18000.0f * std::pow(0.012f, juce::jmin(1.0f, beats / 8.0f));
                if (fx == RISER)  cutoff = 30.0f * std::pow(150.0f, juce::jmin(1.0f, beats / 8.0f));
                if (fx == WAH)    cutoff = 350.0f * std::pow(8.0f, lfo);
                if (fx == PHONE)  cutoff = 1600.0f;
                if (fx == OPEN)   cutoff = 300.0f * std::pow(60.0f, twoBars);
                if (cutoff > 0) filter.setCutoffFrequency(juce::jmin(cutoff, sr * 0.45f));

                const float ratio = (fx == OCTDOWN) ? 0.5f : 2.0f;
                shift = std::fmod(shift + (1.0f - ratio) / (0.06f * sr) + 1.0f, 1.0f);

                float carrier = 0, voc = 0;
                if (fx == VOCODER)
                {
                    for (int c = 0; c < side.getNumChannels(); ++c)
                        carrier += side.getSample(c, s) / (float) side.getNumChannels();
                    // saturar añade armónicos; el ruido ayuda a que se entiendan las consonantes
                    const float noise = std::abs(carrier) > 0.001f ? 0.05f * (random.nextFloat() * 2 - 1) : 0.0f;
                    carrier = std::tanh(carrier * 5.0f) + noise;
                    const float mono = 0.5f * (in[0] + in[1]);
                    for (int b = 0; b < bands; ++b)
                    {
                        const float a = std::abs(analysis[b].processSample(0, mono));
                        env[b] += (a - env[b]) * (a > env[b] ? 200.0f : 40.0f) / sr;
                        voc += synth[b].processSample(0, carrier) * env[b];
                    }
                }

                for (int c = 0; c < 2; ++c)
                {
                    const float x = in[c];
                    float y = x;
                    switch (fx)
                    {
                        case ST8:   y = repeat(c, (int) (beat / 2), x); break;
                        case ST16:  y = repeat(c, (int) (beat / 4), x); break;
                        case ST32:  y = repeat(c, (int) (beat / 8), x); break;
                        case STACC: y = repeat(c, (int) (beat / (float) (2 << juce::jmin(4, (int) beats))), x); break;
                        case STOP:  y = read(ring[c], w, lag) * juce::jlimit(0.0f, 1.0f, (2.0f - beats) * 3.0f); break;
                        case START: y = read(ring[c], w, lag) * juce::jmin(1.0f, beats * 3.0f); break;
                        case REV:   y = read(ring[c], w, 2.0f * (float) (t % (int) beat) + 1); break;
                        case HALF:  y = read(ring[c], w, 0.5f * (float) (t % (int) (beat * 2))); break;
                        case GLITCH:
                            if (glitchMode == 1) y = read(ring[c], w, (float) glitchLen);
                            if (glitchMode == 2) y = read(ring[c], w, 2.0f * (float) (t % glitchLen) + 1);
                            if (glitchMode == 3) y = std::round(x * 6.0f) / 6.0f;
                            break;
                        case GATE:   y = x * juce::jlimit(0.0f, 1.0f, juce::jmin(step * 30.0f, (0.55f - step) * 30.0f)); break;
                        case TRANCE: y = x * ((0xB6DB >> ((int) (beats * 4) % 16)) & 1 ? juce::jmin(1.0f, step * 20.0f, (1 - step) * 20.0f) : 0.0f); break;
                        case PUMP:   y = x * std::pow(std::fmod(beats, 1.0f), 0.7f); break;
                        case PAN:    y = x * std::sqrt(c == 0 ? 1 - lfo : lfo) * 1.4f; break;
                        case LPDOWN: case RISER: y = filter.processSample(c, x); break;
                        case WAH:    y = filter.processSample(c, x) * 0.6f; break;
                        case PHONE:  y = std::tanh(filter.processSample(c, x) * 4.0f) * 0.5f; break;
                        case OPEN:   y = filter.processSample(c, x); break;
                        case DUB: case PING:
                        {
                            const float d = read(echo[c], ew, beat * (fx == DUB ? 0.75f : 0.5f));
                            damp[c] += (fx == DUB ? 0.2f : 0.8f) * (d - damp[c]);
                            // ping-pong: la realimentación cruza de un lado al otro
                            const float feed = fx == DUB ? x + std::tanh(damp[c] * 1.2f) * 0.65f
                                                         : (c == 0 ? 0.5f * (in[0] + in[1]) : 0.0f);
                            echo[c][(size_t) ew] = feed;
                            y = x + damp[c];
                            break;
                        }
                        case LOFI:
                            if (t % juce::jmax(1, (int) (sr / 8000.0f)) == 0) held[c] = std::round(x * 64.0f) / 64.0f;
                            y = held[c]; break;
                        case DIST:    y = std::tanh(x * 15.0f) * 0.5f; break;
                        case VOCODER: y = std::tanh(voc * 25.0f); break;
                        case ROBOT:   y = x * std::sin(juce::MathConstants<float>::twoPi * 80.0f * (float) t / sr) * 1.4f; break;
                        case FLANGER: y = 0.6f * (x + read(ring[c], w, sr * (0.0005f + 0.004f * twoBars))); break;
                        case CHORUS:  y = 0.6f * (x + read(ring[c], w, sr * (0.015f + 0.006f * (c == 0 ? lfo : 1 - lfo)))); break;
                        case PHASER:
                        {
                            const float f = 200.0f * std::pow(20.0f, twoBars);
                            const float k = std::tan(juce::MathConstants<float>::pi * f / sr), a = (k - 1) / (k + 1);
                            float v = x;
                            for (auto& z : ap[c]) { const float o = a * v + z; z = v - a * o; v = o; }
                            y = 0.5f * (x + v); break;
                        }
                        case OCTUP: case OCTDOWN: y = pitched(c); break;
                        default: break;
                    }
                    out[c] = y;
                }

                if (fx == OPEN || fx == FREEZE || fx == SHIMMER)
                {
                    float l = out[0], r = out[1];
                    if (fx == SHIMMER) { l = 0.5f * (in[0] + pitched(0)); r = 0.5f * (in[1] + pitched(1)); }
                    if (fx == FREEZE && beats > 1.0f) { rp.freezeMode = 1.0f; l = r = 0; }
                    else rp.freezeMode = 0.0f;
                    reverb.setParameters(rp);
                    reverb.processStereo(&l, &r, 1);
                    const float amount = fx == OPEN ? twoBars : 1.0f;
                    const float dryAmount = fx == FREEZE ? 0.0f : fx == SHIMMER ? 0.8f : 1.0f - 0.3f * amount;
                    const float* base = fx == SHIMMER ? in : out;
                    out[0] = base[0] * dryAmount + l * amount;
                    out[1] = base[1] * dryAmount + r * amount;
                }
                ++t;
                ew = (ew + 1) % (int) echo[0].size();
            }
            for (int c = 0; c < 2; ++c) buffer.setSample(c, s, in[c] + m * (out[c] - in[c]));
            w = (w + 1) % (int) ring[0].size();
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Magister Effects"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 4.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& d) override { if (auto x = state.copyState().createXml()) copyXmlToBinary(*x, d); }
    void setStateInformation(const void* d, int n) override
    {
        if (auto x = getXmlFromBinary(d, n)) state.replaceState(juce::ValueTree::fromXml(*x));
    }
private:
    static constexpr int bands = 16;
    float sr = 44100, lag = 0, shift = 0, env[bands] {}, held[2] {}, damp[2] {}, ap[2][4] {};
    int w = 0, ew = 0, t = 0, current = -1, glitchLen = 1, glitchMode = 0;
    bool active = false;
    std::vector<float> ring[2], echo[2], cap[2];
    juce::dsp::StateVariableTPTFilter<float> filter, analysis[bands], synth[bands];
    juce::Reverb reverb;
    juce::Random random;
    juce::SmoothedValue<float> mix;
};

class Editor : public juce::AudioProcessorEditor
{
public:
    explicit Editor(Magister& p) : AudioProcessorEditor(p)
    {
        presets.addItemList(presetNames(), 1);
        knob.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        knob.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 80, 24);
        knob.setColour(juce::Slider::rotarySliderFillColourId, juce::Colour(0xffd9b65d));
        addAndMakeVisible(presets);
        addAndMakeVisible(knob);
        pa = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(p.state, "preset", presets);
        ka = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(p.state, "mix", knob);
        knob.textFromValueFunction = [](double v) { return "Mix " + juce::String(juce::roundToInt(v * 100)) + " %"; };
        knob.updateText();
        setSize(360, 400);
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff2b2150));
        g.setColour(juce::Colour(0xfff3ecd9));
        g.setFont(juce::Font(juce::FontOptions(28.0f, juce::Font::bold)));
        g.drawText("Magister Effects", 0, 16, getWidth(), 40, juce::Justification::centred);
    }
    void resized() override
    {
        presets.setBounds(40, 72, 280, 34);
        knob.setBounds(60, 126, 240, 250);
    }
private:
    juce::ComboBox presets;
    juce::Slider knob;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> pa;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> ka;
};

juce::AudioProcessorEditor* Magister::createEditor() { return new Editor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Magister(); }

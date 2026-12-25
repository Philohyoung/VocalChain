#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

struct Spec { const char* id; const char* name; float lo, hi, def; const char* unit; };
static const Spec specs[] = {
  {"hpf","Low Cut",20,300,80," Hz"},        {"gate","Gate",-80,-20,-60," dB"},
  {"thresh","Comp Thresh",-40,0,-18," dB"}, {"ratio","Comp Ratio",1,10,3,":1"},
  {"makeup","Comp Makeup",0,18,4," dB"},    {"deess","De-ess Thresh",-50,0,-28," dB"},
  {"body","Body 250Hz",-9,9,-2," dB"},      {"pres","Presence 4k",-9,9,2," dB"},
  {"air","Air 12k",-9,9,3," dB"},           {"sat","Saturation",0,100,15," %"},
  {"delay","Delay Mix",0,50,8," %"},        {"time","Delay Time",50,800,320," ms"},
  {"verb","Reverb Mix",0,60,12," %"},       {"out","Output",-18,18,0," dB"}};

class VocalChain : public AudioProcessor {
public:
  AudioProcessorValueTreeState params { *this, nullptr, "P", layout() };
  VocalChain() : AudioProcessor(BusesProperties()
      .withInput("In", AudioChannelSet::stereo()).withOutput("Out", AudioChannelSet::stereo())) {}

  static AudioProcessorValueTreeState::ParameterLayout layout() {
    AudioProcessorValueTreeState::ParameterLayout l;
    for (auto& s : specs)
      l.add(std::make_unique<AudioParameterFloat>(ParameterID{s.id,1}, s.name,
            NormalisableRange<float>(s.lo, s.hi, 0.1f), s.def,
            AudioParameterFloatAttributes().withLabel(s.unit)));
    return l;
  }
  float v(const char* id) const { return params.getRawParameterValue(id)->load(); }

  bool isBusesLayoutSupported(const BusesLayout& b) const override {
    auto o = b.getMainOutputChannelSet();
    return o == b.getMainInputChannelSet() && (o == AudioChannelSet::mono() || o == AudioChannelSet::stereo());
  }
  void prepareToPlay(double rate, int block) override {
    sr = rate;
    dsp::ProcessSpec spec { rate, (uint32) block, (uint32) getTotalNumOutputChannels() };
    updateFilters();
    for (auto* f : {&hpf,&body,&pres,&air}) { f->prepare(spec); f->reset(); }
    gate.prepare(spec); comp.prepare(spec); ess.prepare(spec); split.prepare(spec); verb.prepare(spec);
    gate.setRatio(4); gate.setAttack(2); gate.setRelease(150);
    comp.setAttack(8); comp.setRelease(90);
    ess.setRatio(6); ess.setAttack(1); ess.setRelease(60);
    split.setCutoffFrequency(6000);
    line.setMaximumDelayInSamples((int) rate);
    line.prepare(spec);
    outGain.reset(rate, 0.05);
  }
  void releaseResources() override {}

  void updateFilters() {
    using C = dsp::IIR::ArrayCoefficients<float>;
    *hpf.state  = C::makeHighPass(sr, v("hpf"));
    *body.state = C::makePeakFilter(sr, 250.0f, 1.0f, Decibels::decibelsToGain(v("body")));
    *pres.state = C::makePeakFilter(sr, 4000.0f, 0.8f, Decibels::decibelsToGain(v("pres")));
    *air.state  = C::makeHighShelf(sr, 12000.0f, 0.7f, Decibels::decibelsToGain(v("air")));
  }

  void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override {
    ScopedNoDenormals noDenormals;
    dsp::AudioBlock<float> block(buf);
    dsp::ProcessContextReplacing<float> ctx(block);
    const int chans = buf.getNumChannels(), n = buf.getNumSamples();
    updateFilters();
    gate.setThreshold(v("gate"));
    comp.setThreshold(v("thresh")); comp.setRatio(v("ratio"));
    ess.setThreshold(v("deess"));

    hpf.process(ctx); gate.process(ctx); comp.process(ctx);
    buf.applyGain(Decibels::decibelsToGain(v("makeup")));

    for (int c = 0; c < chans; ++c) {            // split-band de-esser
      auto* d = buf.getWritePointer(c);
      for (int i = 0; i < n; ++i) {
        float low, high;
        split.processSample(c, d[i], low, high);
        d[i] = low + ess.processSample(c, high);
      }
    }
    body.process(ctx); pres.process(ctx); air.process(ctx);

    const float amt = v("sat") / 100.0f, drive = 1.0f + 4.0f * amt;
    const float wet = v("delay") / 100.0f;
    const float samples = (float) (v("time") * 0.001 * sr);
    for (int c = 0; c < chans; ++c) {            // saturation, then delay
      auto* d = buf.getWritePointer(c);
      for (int i = 0; i < n; ++i) {
        const float x = d[i] + amt * (std::tanh(drive * d[i]) / drive - d[i]);
        const float echo = line.popSample(c, jmin(samples, (float) sr - 1.0f));
        line.pushSample(c, x + echo * 0.3f);
        d[i] = x + echo * wet;
      }
    }
    Reverb::Parameters r;
    r.roomSize = 0.55f; r.damping = 0.5f; r.width = 1.0f;
    r.wetLevel = v("verb") / 100.0f; r.dryLevel = 0.5f;   // 0.5 = unity in JUCE reverb
    verb.setParameters(r); verb.process(ctx);

    outGain.setTargetValue(Decibels::decibelsToGain(v("out")));
    outGain.applyGain(buf, n);
  }

  AudioProcessorEditor* createEditor() override;
  bool hasEditor() const override { return true; }
  const String getName() const override { return "Vocal Chain"; }
  bool acceptsMidi() const override { return false; }
  bool producesMidi() const override { return false; }
  double getTailLengthSeconds() const override { return 5.0; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram(int) override {}
  const String getProgramName(int) override { return {}; }
  void changeProgramName(int, const String&) override {}
  void getStateInformation(MemoryBlock& m) override {
    if (auto xml = params.copyState().createXml()) copyXmlToBinary(*xml, m);
  }
  void setStateInformation(const void* data, int size) override {
    if (auto xml = getXmlFromBinary(data, size)) params.replaceState(ValueTree::fromXml(*xml));
  }
private:
  using Filter = dsp::ProcessorDuplicator<dsp::IIR::Filter<float>, dsp::IIR::Coefficients<float>>;
  Filter hpf, body, pres, air;
  dsp::NoiseGate<float> gate;
  dsp::Compressor<float> comp, ess;
  dsp::LinkwitzRileyFilter<float> split;
  dsp::DelayLine<float, dsp::DelayLineInterpolationTypes::Linear> line;
  dsp::Reverb verb;
  SmoothedValue<float> outGain { 1.0f };
  double sr = 44100;
};

class Editor : public AudioProcessorEditor {
public:
  explicit Editor(VocalChain& p) : AudioProcessorEditor(p) {
    for (auto& s : specs) {
      auto* k = knobs.add(new Slider(Slider::RotaryHorizontalVerticalDrag, Slider::TextBoxBelow));
      auto* t = names.add(new Label({}, s.name));
      k->setColour(Slider::rotarySliderFillColourId, Colour(0xffe0a458));
      t->setJustificationType(Justification::centred);
      addAndMakeVisible(k); addAndMakeVisible(t);
      links.add(new AudioProcessorValueTreeState::SliderAttachment(p.params, s.id, *k));
      k->setTextValueSuffix(s.unit);
    }
    setSize(770, 330);
  }
  void paint(Graphics& g) override {
    g.fillAll(Colour(0xff17191d));
    g.setColour(Colours::white); g.setFont(22.0f);
    g.drawText("VOCAL CHAIN", getLocalBounds().removeFromTop(50), Justification::centred);
  }
  void resized() override {
    for (int i = 0; i < knobs.size(); ++i) {
      Rectangle<int> cell((i % 7) * 110, 55 + (i / 7) * 135, 110, 130);
      names[i]->setBounds(cell.removeFromTop(22));
      knobs[i]->setBounds(cell.reduced(5));
    }
  }
private:
  OwnedArray<Slider> knobs;
  OwnedArray<Label> names;
  OwnedArray<AudioProcessorValueTreeState::SliderAttachment> links;
};

AudioProcessorEditor* VocalChain::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new VocalChain(); }

// SPDX-License-Identifier: GPL-3.0-only
// Use the same Steinberg SDK sources as the host, from the JUCE submodule.
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

// JUCE's SDK wrapper requires these platform and warning macros first.
#include <juce_core/system/juce_TargetPlatform.h>

#include <juce_core/system/juce_CompilerSupport.h>
#include <juce_core/system/juce_CompilerWarnings.h>

#include <juce_audio_processors/format_types/juce_VST3Headers.h>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {
const FUID ids[] = {{0x4ea8da00, 0xf1234095, 0xb90fdca0, 0x343bf003},
                    {0x4ea8da01, 0xf1234095, 0xb90fdca0, 0x343bf003},
                    {0x4ea8da02, 0xf1234095, 0xb90fdca0, 0x343bf003}};
const char *names[] = {"ClockEffect", "ClockInstrument", "Controller"};

class Probe final : public Component, public IAudioProcessor {
public:
  explicit Probe(bool instrument) {
    setControllerClass(ids[2]);
    if (instrument)
      eventInputs.push_back(owned(
          new EventBus(STR16("MIDI"), kMain, BusInfo::kDefaultActive, 16)));
    else
      audioInputs.push_back(owned(new AudioBus(
          STR16("In"), kMain, BusInfo::kDefaultActive, SpeakerArr::kStereo)));
    audioOutputs.push_back(owned(new AudioBus(
        STR16("Out"), kMain, BusInfo::kDefaultActive, SpeakerArr::kStereo)));
  }

  tresult PLUGIN_API queryInterface(const TUID iid, void **obj) override {
    if (FUnknownPrivate::iidEqual(iid, IAudioProcessor::iid)) {
      *obj = static_cast<IAudioProcessor *>(this);
      addRef();
      return kResultOk;
    }
    return Component::queryInterface(iid, obj);
  }
  REFCOUNT_METHODS(Component)

  tresult PLUGIN_API setBusArrangements(SpeakerArrangement *in, int32 ni,
                                        SpeakerArrangement *out,
                                        int32 no) override {
    return ni == (int32)audioInputs.size() &&
                   (!ni || *in == SpeakerArr::kStereo) && no == 1 &&
                   *out == SpeakerArr::kStereo
               ? kResultOk
               : kResultFalse;
  }
  tresult PLUGIN_API getBusArrangement(BusDirection, int32,
                                       SpeakerArrangement &a) override {
    a = SpeakerArr::kStereo;
    return kResultOk;
  }
  tresult PLUGIN_API canProcessSampleSize(int32 size) override {
    return size == kSample32 ? kResultOk : kResultFalse;
  }
  uint32 PLUGIN_API getLatencySamples() override { return 0; }
  uint32 PLUGIN_API getTailSamples() override { return 0; }
  tresult PLUGIN_API setupProcessing(ProcessSetup &) override {
    return kResultOk;
  }
  tresult PLUGIN_API setProcessing(TBool) override { return kResultOk; }

  tresult PLUGIN_API process(ProcessData &data) override {
    if (!data.numOutputs || !data.numSamples || !data.processContext)
      return kResultOk;
    const auto &ctx = *data.processContext;
    auto **out = data.outputs[0].channelBuffers32;
    data.outputs[0].silenceFlags = 0;
    // The overflow test only checks for a host exception. Avoid narrowing
    // its extreme double-precision values into the float audio channels.
    if (ctx.tempo > std::numeric_limits<float>::max()) {
      std::fill_n(out[0], data.numSamples, 0.f);
      std::fill_n(out[1], data.numSamples, 0.f);
      return kResultOk;
    }
    // Return the raw host fields at the start of every block.
    const float fields[] = {float(ctx.tempo),
                            float(ctx.sampleRate),
                            float(ctx.projectTimeSamples),
                            float(ctx.projectTimeMusic),
                            float(ctx.barPositionMusic),
                            float(ctx.state),
                            float(ctx.timeSigNumerator),
                            float(ctx.timeSigDenominator),
                            float(ctx.frameRate.framesPerSecond),
                            float(ctx.frameRate.flags)};
    std::fill_n(out[0], data.numSamples, 0.f);
    std::copy_n(fields, std::min<int32>(std::size(fields), data.numSamples),
                out[0]);

    // Pulse at the nearest sample to each quarter note. No internal clock.
    const double step = ctx.tempo / (60.0 * ctx.sampleRate);
    for (int32 i = 0; i < data.numSamples; ++i) {
      const double beat = ctx.projectTimeMusic + i * step;
      out[1][i] = std::abs(beat - std::round(beat)) < step * 0.5 ? 1.f : 0.f;
    }
    if (auto *events = data.inputEvents) {
      for (int32 i = 0; i < events->getEventCount(); ++i) {
        Event event{};
        if (events->getEvent(i, event) == kResultOk &&
            event.type == Event::kNoteOnEvent && event.sampleOffset >= 0 &&
            event.sampleOffset < data.numSamples)
          out[1][event.sampleOffset] += 2.f;
      }
    }
    return kResultOk;
  }
};

class ParameterController final : public EditController {
public:
  tresult PLUGIN_API initialize(FUnknown *context) override {
    auto rc = EditController::initialize(context);
    if (rc == kResultOk)
      parameters.addParameter(STR16("Host BPM"), nullptr, 0, 0.25,
                              ParameterInfo::kCanAutomate, 19);
    return rc;
  }
};
class Factory final : public FObject, public IPluginFactory2 {
public:
  tresult PLUGIN_API queryInterface(const TUID iid, void **obj) override {
    if (FUnknownPrivate::iidEqual(iid, IPluginFactory::iid) ||
        FUnknownPrivate::iidEqual(iid, IPluginFactory2::iid)) {
      *obj = static_cast<IPluginFactory2 *>(this);
      addRef();
      return kResultOk;
    }
    return FObject::queryInterface(iid, obj);
  }
  REFCOUNT_METHODS(FObject)

  tresult PLUGIN_API getFactoryInfo(PFactoryInfo *info) override {
    *info = PFactoryInfo("Pedalboard tests", "", "", 0);
    return kResultOk;
  }
  int32 PLUGIN_API countClasses() override { return 3; }
  tresult PLUGIN_API getClassInfo(int32 i, PClassInfo *info) override {
    PClassInfo2 full;
    if (getClassInfo2(i, &full) != kResultOk)
      return kInvalidArgument;
    *info = PClassInfo(full.cid, full.cardinality, full.category, full.name);
    return kResultOk;
  }
  tresult PLUGIN_API getClassInfo2(int32 i, PClassInfo2 *info) override {
    if (i < 0 || i >= countClasses())
      return kInvalidArgument;
    *info = PClassInfo2(ids[i], PClassInfo::kManyInstances,
                        i == 2 ? kVstComponentControllerClass
                               : kVstAudioEffectClass,
                        names[i], 0, i == 1 ? "Instrument" : "Fx",
                        "Pedalboard tests", "1", kVstVersionString);
    return kResultOk;
  }
  tresult PLUGIN_API createInstance(FIDString cid, FIDString iid,
                                    void **obj) override {
    for (int i = 0; i < countClasses(); ++i) {
      if (FUnknownPrivate::iidEqual(cid, ids[i])) {
        IPtr<FObject> instance =
            owned(i == 2 ? static_cast<FObject *>(new ParameterController)
                         : static_cast<FObject *>(new Probe(i == 1)));
        return instance->queryInterface(iid, obj);
      }
    }
    return kNoInterface;
  }
};
} // namespace

extern "C" {
SMTG_EXPORT_SYMBOL IPluginFactory *PLUGIN_API GetPluginFactory() {
  return new Factory;
}
#if JUCE_WINDOWS
SMTG_EXPORT_SYMBOL bool InitDll() { return true; }
SMTG_EXPORT_SYMBOL bool ExitDll() { return true; }
#elif JUCE_MAC
SMTG_EXPORT_SYMBOL bool bundleEntry(void *) { return true; }
SMTG_EXPORT_SYMBOL bool bundleExit() { return true; }
#else
SMTG_EXPORT_SYMBOL bool ModuleEntry(void *) { return true; }
SMTG_EXPORT_SYMBOL bool ModuleExit() { return true; }
#endif
}

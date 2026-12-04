#pragma once

#include "BqtGritLabModel.h"
#include "BqtFrameLog.h"

#include <array>
#include <atomic>

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>

#include "BqtCompareSlots.h"
#include "BqtDrivePath.h"
#include "BqtDsp.h"
#include "BqtLegacyGrit.h"
#include "BqtMetering.h"
#include "BqtTubeModel.h"

// Set by the BqstChainTests target, which links the processor without the editor or its binary
// assets so DSP behaviour can be asserted headlessly.
#ifndef BQST_HEADLESS_TESTS
 #define BQST_HEADLESS_TESTS 0
#endif

class BqtAudioProcessor final : public juce::AudioProcessor,
                                private juce::Timer
{
public:
    bqt::FrameLogAudio frameLogAudio;

    BqtAudioProcessor();
    ~BqtAudioProcessor() override = default;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return ! BQST_HEADLESS_TESTS; }

    // Designate our own "bypass" parameter as the host bypass. Without this the wrapper supplies
    // its own hidden bypass, so the host's bypass button sidesteps the latency-compensated
    // crossfade in processBlock and the plugin ends up exposing two separate bypasses.
    juce::AudioProcessorParameter* getBypassParameter() const override
    {
        return parameters.getParameter("bypass");
    }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    // Deliberately a single program. Serving the factory presets as host programs was
    // tried and reverted: setCurrentProgram has to write parameters, which then races APVTS
    // state restore, and pluginval caught it as parameters not being restored by
    // setStateInformation. A host calling setCurrentProgram around session load could clobber
    // saved settings, so the Logic factory-preset menu is not worth the risk here.
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return "Default"; }
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState& state() { return parameters; }
    // A/B compare slots (message thread). Live with the processor so they survive the editor closing.
    bqt::CompareSlots& compare() { return compareSlots; }
    // Physical needle deflection relative to 0 VU (1.0 = -18 dBFS RMS sine): the movement after the
    // audio processed so far, so it changes once per host block.
    float getMeterLevel(int sideIndex) const;
    // The same movement as a needle on screen shows it now: played back on the wall clock, so it
    // changes at every call at any host block size (bqt::MeterCapture::displayLevel). Any thread;
    // lock-free. This is what the VU meters draw.
    float getMeterDisplayLevel(int sideIndex) const;

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    // Grit runs in double from coefficient design to the final branch sum: in float
    // the low tone filters lost accuracy (and stability) at high oversampled rates.
    using LegacyGrit = bqt::LegacyGrit<double>;

private:
    using Filter = juce::dsp::IIR::Filter<float>;
    using GritFilter = juce::dsp::IIR::Filter<LegacyGrit::Value>;
    using Coefficients = juce::dsp::IIR::Coefficients<float>;

    struct SideFilters
    {
        Filter lowShelf;
        Filter highShelf;
        // Vintage for Cream.
        Filter vintage;
        // The same Vintage shelf inside the original Grit path, and on its captured
        // branch, in Grit's precision.
        GritFilter gritVintage;
        GritFilter hybridCapturedVintage;
        LegacyGrit legacy;

        // Every filter the saturation stage uses. Keep this the single list: prepare, reset on
        // structural change and reset on oversampling change all go through it.
        template <typename Fn>
        void forEachSaturationFilter(Fn&& fn)
        {
            fn(vintage);
            fn(gritVintage);
            fn(hybridCapturedVintage);
            legacy.forEachFilter(fn);
        }

        template <typename Fn>
        void forEachFilter(Fn&& fn)
        {
            fn(lowShelf);
            fn(highShelf);
            forEachSaturationFilter(fn);
        }
    };

    // The discrete switches, latched. Changing any of them steps filter coefficients or reroutes
    // the signal with live filter state, which clicks. The DSP reads these latched values rather
    // than the parameters directly, so a change can be adopted at the bottom of a short fade
    // instead of mid-signal.
    struct StructuralConfig
    {
        int eqMode = 0;
        int satMode = 0;
        bool eqBypassed = false;
        bool satBypassed = false;
        bool vintage = false;
        // Effective bqt::SaturationType per side: Tube when satTube is on, otherwise that side's
        // SatType. So a Tube on/off change is adopted through the fade like a Cream/Grit change.
        std::array<int, 2> satType { 0, 0 };
        // Effective shelf frequency indices, with EQ Link already applied (side B = side A's), so
        // a link toggle that changes B's frequency is adopted through the fade like any switch.
        std::array<int, 2> lowFreq { 0, 0 };
        std::array<int, 2> highFreq { 0, 0 };
        // Active oversampler (-1 = off). A factor change swaps in an oversampler with zero state
        // and a different latency, so it is adopted at the bottom of the fade like the rest.
        int oversamplingIndex = -1;
        // A/B recalls begun so far, as last seen by refreshParameterView (CompareSlots::recallCount). A switch always
        // goes through the fade, the old sound is held while it fades out, and the complete recalled sound lands at
        // its bottom instead of ramping (see landRecalledSound).
        std::uint32_t recall = 0;

        bool operator==(const StructuralConfig& other) const
        {
            return eqMode == other.eqMode && satMode == other.satMode
                && eqBypassed == other.eqBypassed && satBypassed == other.satBypassed
                && vintage == other.vintage && satType == other.satType
                && lowFreq == other.lowFreq && highFreq == other.highFreq
                && oversamplingIndex == other.oversamplingIndex
                && recall == other.recall;
        }
        bool operator!=(const StructuralConfig& other) const { return ! (*this == other); }
    };

    enum class StructuralTransition { idle, fadingOut, fadingIn };

    StructuralConfig readStructuralConfig() const;
    void adoptPendingStructuralConfig(const StructuralConfig& pending, double hostSampleRate);
    void advanceStructuralTransition(double hostSampleRate);
    void applyStructuralTransitionGain(float* left, float* right, int numSamples);
    int samplesUntilFadeBottom() const;
    // A/B: samples the musical parameters into parameterView, once per sub-block; see parameterView.
    void refreshParameterView();
    void showParameterView(const float* values);

    void updateFilters();
    void updateSaturationToneFilters();
    void resetSaturationState();
    void cacheParameterPointers();
    // Returns how many samples it consumed: never more than numSamples, fewer when a structural
    // fade bottoms out first.
    int processSubBlock(float* left, float* right, int numSamples);
    void processEqStage(float* left, float* right, int numSamples);
    void processSaturationStage(float* left, float* right, int numSamples);
    void processEq(float* samples, int numSamples, int sideIndex);
    void processSide(float* samples, int numSamples, int sideIndex);
    float drivePathValue(size_t side, float linear) const noexcept;
    void restartDriveMove(size_t side, const bqt::DriveTaper* taper);
    void applyLatencyDelay(float* samples, int numSamples, int sideIndex);
    void updateMeter(int sideIndex, const float* samples, int numSamples);
    int getActiveOversamplingIndex() const;
    void applyOversamplingFactorChange(int oversamplingIndex, double hostSampleRate, bool resetState);
    int computeLatencySamples() const;
    void updateLatency();
    // Message-thread poll for the latency flag raised on the audio thread; see updateLatency().
    // Lives on the processor rather than the editor so it still runs with no editor open.
    void timerCallback() override;


    juce::AudioProcessorValueTreeState parameters;
    bqt::CompareSlots compareSlots { parameters };
    std::array<SideFilters, 2> filters;
    // Cream's model (tone shaping, colour ramp and DC blocker are internal), one per side.
    std::array<bqt::CreamModel, 2> creamModels;
    std::array<bqt::GritLabModel, 2> gritLabModels;
    // Tube's model, one per side (double precision, oversampled rate), and its per-rate tables for every
    // rate the saturation can run at, built in prepareToPlay so the audio thread only selects.
    std::array<bqt::TubeModel, 2> tubeModels;
    // Tube's compensation rise slew per side (control rate). Restarts at its target whenever the side's Tube path
    // did not run in a block.
    std::array<bqt::TubeCompSlew, 2> tubeCompSlew;
    // The per-sample compensation ramp and control-block phase per side, for every saturation type, kept across host
    // blocks so the control blocks (knob updates, glides and Tube's slew steps) stay fixed in host time for any host
    // block size. Restarts whenever the side's wet path did not run in a block.
    std::array<bqt::TubeAutoGainRamp, 2> autoGainRamp;
    // Grit: the alignment and colour of its captured path ({alignment, colour}), moved per sample across each control
    // block like the models' controls.
    std::array<bqt::ControlGlide<2>, 2> gritCapturedGlide;
    bqt::TubeRateTables tubeTables;
    std::array<std::unique_ptr<juce::dsp::Oversampling<float>>, 3> oversamplers;
    std::array<juce::AudioBuffer<float>, 2> dryBuffers;
    juce::AudioBuffer<float> bypassDryBuffer;
    std::array<juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::None>, 2> dryMixDelays;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Multiplicative> inputTrimGain;
    juce::SmoothedValue<float> globalBypassMix;
    std::array<juce::SmoothedValue<float>, 2> eqLowGainDb;
    std::array<juce::SmoothedValue<float>, 2> eqHighGainDb;
    // The Drive knob (0..1), ramped linearly over 20 ms. Cream takes the ramp's progress along its taper's drive
    // instead (driveMove, bqt::DriveMove: no taper for Grit and bloom, the linear ramp itself).
    std::array<juce::SmoothedValue<float>, 2> driveAmount;
    std::array<bqt::DriveMove, 2> driveMove;
    std::array<juce::SmoothedValue<float, juce::ValueSmoothingTypes::Multiplicative>, 2> driveGain;
    std::array<juce::SmoothedValue<float>, 2> saturationMix;
    std::array<juce::SmoothedValue<float, juce::ValueSmoothingTypes::Multiplicative>, 2> outputTrimGain;
    // 0..1 blend from unity toward the drive-derived autogain, so toggling autoGain ramps.
    std::array<juce::SmoothedValue<float>, 2> autoGainBlend;
    std::array<bqt::MeterCapture, 2> meterCapture;
    // Audio thread: the plugin's bypass is on, so the meters are driven to rest (see updateMeter).
    bool metersResting = false;
    double currentSampleRate = 44100.0;
    // The block size prepareToPlay sized every internal buffer and oversampler from. processBlock
    // splits anything larger into chunks of this size, which makes those sizes provable ceilings
    // and removes the need to ever grow a buffer on the audio thread.
    int preparedBlockSize = 1;
    StructuralConfig activeConfig;
    StructuralTransition structuralTransition = StructuralTransition::idle;
    float structuralGain = 1.0f;
    float structuralStep = 1.0f;
    // Set at the bottom of a fade that adopts an A/B switch: the next sub-block sets every smoother to its new
    // target at once (no 20 ms glide from the old slot's values while fading back in), then clears it.
    bool landRecalledSound = false;
    // A/B: at the bottom of a recall fade whose recall is not yet committed (the message thread is still writing):
    // the fade holds there, silent, until it is, instead of adopting a partial sound.
    bool recallHolding = false;
    std::atomic<int> currentLatencySamples { 0 };
    std::atomic<bool> latencyNeedsReporting { false };

    // Raw parameter pointers cached once after construction so the audio thread never
    // builds juce::Strings or does map lookups to read parameter values.
    struct ParameterPointers
    {
        std::array<std::atomic<float>*, 2> lowGain { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> highGain { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> lowFreq { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> highFreq { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> drive { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> satType { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> mix { nullptr, nullptr };
        std::array<std::atomic<float>*, 2> outputTrim { nullptr, nullptr };
        std::atomic<float>* inputTrim = nullptr;
        std::atomic<float>* eqMode = nullptr;
        std::atomic<float>* satMode = nullptr;
        std::atomic<float>* eqBypass = nullptr;
        std::atomic<float>* satBypass = nullptr;
        std::atomic<float>* autoGain = nullptr;
        std::atomic<float>* vintage = nullptr;
        std::atomic<float>* bypass = nullptr;
        std::atomic<float>* osRealtime = nullptr;
        std::atomic<float>* osRender = nullptr;
        std::atomic<float>* eqLink = nullptr;
        std::atomic<float>* satLink = nullptr;
        std::atomic<float>* satTube = nullptr;
    };
    // What the DSP reads. The musical parameters (the A/B slot set: everything except bypass, oversampling and the
    // stage bypasses) point into parameterView, the workflow ones at the live parameters.
    ParameterPointers paramPtrs;

    // A/B: the musical parameters as the audio thread sees them, sampled once per sub-block by refreshParameterView.
    // Outside an A/B recall that is just the live values. While a recall is in progress (begun, not yet adopted) the
    // view holds the last values sampled before it began, so the old sound fades out unchanged, and the complete
    // recalled values are taken only at the bottom of the fade, once the recall is committed (CompareSlots::Recall).
    // Fixed size, filled in cacheParameterPointers; nothing here allocates or locks.
    static constexpr size_t maxViewedParameters = 40;
    std::array<std::atomic<float>*, maxViewedParameters> viewSources {};
    std::array<std::atomic<float>, maxViewedParameters> parameterView;
    std::array<float, maxViewedParameters> freshView {};
    std::array<float, maxViewedParameters> heldView {}; // last values sampled with no recall in progress
    size_t numViewed = 0;
    std::uint32_t recallSeen = 0;    // CompareSlots::recallCount() as of the last refresh
    bool recallCommitted = true;     // the seen recall's writes were all complete when freshView was sampled

    // Linking happens here rather than in the editor: while a group is linked, side B reads side
    // A's parameters for it and its own are ignored. So a linked knob move writes one parameter
    // (one host undo step), and B's stored values come back when the group is unlinked.
    size_t eqSourceSide(size_t side) const;
    size_t satSourceSide(size_t side) const;

    // The saturation tone filters depend only on the sample rate and the vintage flag,
    // so they are rebuilt only when one of those actually changes (never per block).
    double satToneSampleRate = 0.0;
    int satToneVintage = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BqtAudioProcessor)
};

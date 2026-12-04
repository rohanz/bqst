#include "PluginProcessor.h"
#include "BqtParameterIds.h"
#include "BqtGritHybrid.h"

#include <limits>

namespace
{
constexpr auto numOversamplingFactors = 3;
constexpr auto parameterSmoothingSeconds = 0.02;
using bqt::baxShelfQ;
// Grit's pre-drive gain (dB of gain per dB of Drive). Cream maps Drive through its own taper.
constexpr auto saturationDriveScale = 0.40f;
// Grit's linear coloration fades in over the first third of the drive range, reaching full
// strength at 6 dB of the 18 dB range. bqt::CreamModel uses the same ramp internally for its net
// tilt and DC blocker. Vintage, when on, is not ramped: its full shelf applies at every Drive.
constexpr auto colorationRampScale = 3.0f;
// Control-rate subdivision for the expensive per-sample recomputations (shelf coefficient
// redesign and the autogain pow). Smoothers still advance every sample, so ramp timing is
// unchanged; only the derived values are refreshed every N samples. At 48 kHz this is ~3 kHz,
// which is ~60 updates across a 20 ms ramp -- far finer than anything audible.
constexpr auto controlRateInterval = 16;
// Length of the fade applied when a discrete switch (routing, stage bypass, saturation type,
// shelf frequency, vintage) changes. Short enough to read as an instant switch, long enough that
// the coefficient/routing change underneath it is inaudible.
constexpr auto structuralFadeSeconds = 0.004;

// Ends a smoother's ramp at its target (used where an A/B switch lands at the bottom of the fade).
template <typename Smoother>
void snapToTarget(Smoother& smoother)
{
    smoother.setCurrentAndTargetValue(smoother.getTargetValue());
}

// Starts a linear ramp from `from` to `to` (exactly `to` at its end, or at once if they are equal).
template <typename Smoother>
void startRamp(Smoother& smoother, float from, float to)
{
    smoother.setCurrentAndTargetValue(from);
    if (juce::approximatelyEqual(from, to))
        smoother.setCurrentAndTargetValue(to);
    else
        smoother.setTargetValue(to);
}

// Stack-based coefficient factory: returns a std::array by value, so assigning it into
// an already-sized Filter coefficients object updates it in place with no heap allocation
// (unlike Coefficients::makeXxx, which news a ref-counted object every call).
using ArrayCoeffs = juce::dsp::IIR::ArrayCoefficients<float>;

float dbToGain(float db)
{
    return juce::Decibels::decibelsToGain(db);
}

float loadValue(const std::atomic<float>* parameter)
{
    return parameter->load();
}

int loadChoice(const std::atomic<float>* parameter)
{
    return static_cast<int>(parameter->load());
}

bool loadFlag(const std::atomic<float>* parameter)
{
    return parameter->load() > 0.5f;
}

float clampShelfFrequency(double sampleRate, float frequency)
{
    return juce::jlimit(10.0f, static_cast<float>(sampleRate * 0.42), frequency);
}
} // namespace

void BqtAudioProcessor::cacheParameterPointers()
{
    const auto get = [this](const juce::String& id) { return parameters.getRawParameterValue(id); };

    for (int side = 0; side < 2; ++side)
    {
        const auto prefix = bqt::sidePrefix(side);
        const auto index = static_cast<size_t>(side);
        paramPtrs.lowGain[index]    = get(prefix + "LowGain");
        paramPtrs.highGain[index]   = get(prefix + "HighGain");
        paramPtrs.lowFreq[index]    = get(prefix + "LowFreq");
        paramPtrs.highFreq[index]   = get(prefix + "HighFreq");
        paramPtrs.drive[index]      = get(prefix + "Drive");
        paramPtrs.satType[index]    = get(prefix + "SatType");
        paramPtrs.mix[index]        = get(prefix + "Mix");
        paramPtrs.outputTrim[index] = get(prefix + "OutputTrim");
    }

    paramPtrs.inputTrim  = get("inputTrim");
    paramPtrs.eqMode     = get("eqMode");
    paramPtrs.satMode    = get("satMode");
    paramPtrs.eqBypass   = get("eqBypass");
    paramPtrs.satBypass  = get("satBypass");
    paramPtrs.autoGain   = get("autoGain");
    paramPtrs.vintage    = get("vintage");
    paramPtrs.bypass     = get("bypass");
    paramPtrs.osRealtime = get("osRealtime");
    paramPtrs.osRender   = get("osRender");
    paramPtrs.eqLink     = get("eqLink");
    paramPtrs.satLink    = get("satLink");
    paramPtrs.satTube    = get("satTube");

    // The DSP reads the musical parameters through the per-sub-block view (refreshParameterView); bypass,
    // oversampling and the stage bypasses are not part of an A/B slot and stay live.
    numViewed = 0;
    const auto view = [this](std::atomic<float>*& pointer)
    {
        if (pointer == nullptr)
            return;
        jassert(numViewed < maxViewedParameters);
        viewSources[numViewed] = pointer;
        parameterView[numViewed].store(pointer->load());
        pointer = &parameterView[numViewed];
        ++numViewed;
    };
    for (size_t side = 0; side < 2; ++side)
        for (auto* pointers : { &paramPtrs.lowGain, &paramPtrs.highGain, &paramPtrs.lowFreq, &paramPtrs.highFreq,
                                &paramPtrs.drive, &paramPtrs.satType, &paramPtrs.mix, &paramPtrs.outputTrim })
            view((*pointers)[side]);
    for (auto** pointer : { &paramPtrs.inputTrim, &paramPtrs.eqMode, &paramPtrs.satMode, &paramPtrs.autoGain,
                            &paramPtrs.vintage, &paramPtrs.eqLink, &paramPtrs.satLink, &paramPtrs.satTube })
        view(*pointer);
}

// A/B, audio thread, once per sub-block (and from prepareToPlay). Samples every musical parameter into freshView
// between two reads of the recall counters, so it knows whether the sample can contain writes of a recall that has
// not been committed. With no recall in progress the view is that sample, exactly the live values as before. While
// one is in progress (begun and not yet adopted at the bottom of its fade) the view stays at the last sample taken
// before it began: the old sound fades out as it was. advanceStructuralTransition swaps in freshView at the bottom,
// once the recall is committed, so the complete new sound lands at once.
void BqtAudioProcessor::refreshParameterView()
{
    // Committed first, begun last: if committed == begun, every write of that recall finished before the sample,
    // and a later recall's writes only start after its begin, i.e. after the sample.
    const auto committed = compareSlots.committedRecallCount();
    for (size_t index = 0; index < numViewed; ++index)
        freshView[index] = viewSources[index]->load();
    recallSeen = compareSlots.recallCount();
    recallCommitted = committed == recallSeen;

    if (recallSeen == activeConfig.recall)
    {
        heldView = freshView;
        showParameterView(freshView.data());
    }
    else
    {
        showParameterView(heldView.data());
    }
}

void BqtAudioProcessor::showParameterView(const float* values)
{
    for (size_t index = 0; index < numViewed; ++index)
        parameterView[index].store(values[index], std::memory_order_relaxed);
}

size_t BqtAudioProcessor::eqSourceSide(size_t side) const
{
    return side == 1 && loadFlag(paramPtrs.eqLink) ? 0 : side;
}

size_t BqtAudioProcessor::satSourceSide(size_t side) const
{
    return side == 1 && loadFlag(paramPtrs.satLink) ? 0 : side;
}

void BqtAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    // Start from the live parameters with no A/B recall in progress.
    refreshParameterView();
    activeConfig.recall = recallSeen;
    refreshParameterView();
    // Some hosts probe with a zero block size; clamp so the chunk loop in processBlock can
    // never fail to advance and every buffer below is sized to at least one sample.
    preparedBlockSize = juce::jmax(1, samplesPerBlock);
    samplesPerBlock = preparedBlockSize;

    const juce::dsp::ProcessSpec spec { sampleRate, static_cast<juce::uint32>(samplesPerBlock), 1 };
    for (auto& side : filters)
        side.forEachFilter(
            [&spec](auto& filter)
            {
                filter.prepare(spec);
                filter.reset();
            });

    for (auto& dryBuffer : dryBuffers)
        dryBuffer.setSize(1, samplesPerBlock * 8, false, false, true);
    bypassDryBuffer.setSize(2, samplesPerBlock, false, false, true);

    for (auto& delay : dryMixDelays)
    {
        delay.prepare(spec);
        delay.setMaximumDelayInSamples(4096);
        delay.reset();
    }

    inputTrimGain.reset(sampleRate, parameterSmoothingSeconds);
    inputTrimGain.setCurrentAndTargetValue(1.0f);
    globalBypassMix.reset(sampleRate, parameterSmoothingSeconds);
    globalBypassMix.setCurrentAndTargetValue(0.0f);

    for (int side = 0; side < 2; ++side)
    {
        const auto index = static_cast<size_t>(side);
        eqLowGainDb[index].reset(sampleRate, parameterSmoothingSeconds);
        eqHighGainDb[index].reset(sampleRate, parameterSmoothingSeconds);
        driveAmount[index].reset(sampleRate, parameterSmoothingSeconds);
        driveGain[index].reset(sampleRate, parameterSmoothingSeconds);
        saturationMix[index].reset(sampleRate, parameterSmoothingSeconds);
        outputTrimGain[index].reset(sampleRate, parameterSmoothingSeconds);
        autoGainBlend[index].reset(sampleRate, parameterSmoothingSeconds);

        eqLowGainDb[index].setCurrentAndTargetValue(0.0f);
        eqHighGainDb[index].setCurrentAndTargetValue(0.0f);
        driveAmount[index].setCurrentAndTargetValue(0.0f);
        driveMove[index].begin(driveMove[index].along(), 0.0f, 0.0f);
        driveGain[index].setCurrentAndTargetValue(1.0f);
        saturationMix[index].setCurrentAndTargetValue(1.0f);
        outputTrimGain[index].setCurrentAndTargetValue(1.0f);
        autoGainBlend[index].setCurrentAndTargetValue(loadFlag(paramPtrs.autoGain) ? 1.0f : 0.0f);
    }

    for (int factorIndex = 0; factorIndex < numOversamplingFactors; ++factorIndex)
    {
        oversamplers[static_cast<size_t>(factorIndex)] = std::make_unique<juce::dsp::Oversampling<float>>(
            2,
            static_cast<size_t>(factorIndex + 1),
            juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR,
            true,
            true);
        oversamplers[static_cast<size_t>(factorIndex)]->initProcessing(static_cast<size_t>(samplesPerBlock));
        oversamplers[static_cast<size_t>(factorIndex)]->reset();
    }

    // Latch the discrete switches so the first block does not look like a change.
    activeConfig = readStructuralConfig();
    structuralTransition = StructuralTransition::idle;
    recallHolding = false;
    structuralGain = 1.0f;
    structuralStep = static_cast<float>(1.0 / juce::jmax(1.0, structuralFadeSeconds * sampleRate));

    updateFilters();
    // Tube: tables for host x 1/2/4/8 here (message thread). updateSaturationToneFilters, here and on the
    // audio thread at structural changes, calls TubeModel::prepare, which only selects from them.
    tubeTables.build(sampleRate);
    for (auto& model : tubeModels)
        model.useTables(&tubeTables);
    updateSaturationToneFilters();

    // Set the saturation-side smoothers to the oversampled rate they will actually be consumed
    // at. State is already reset above, so no second reset is needed here.
    applyOversamplingFactorChange(activeConfig.oversamplingIndex, sampleRate, false);

    // prepareToPlay runs on the message thread, so set the host latency directly here.
    currentLatencySamples.store(computeLatencySamples());
    setLatencySamples(currentLatencySamples.load());
    for (auto& meter : meterCapture)
        meter.prepare(sampleRate, samplesPerBlock / sampleRate);
    resetSaturationState();
}

void BqtAudioProcessor::updateFilters()
{
    for (int side = 0; side < 2; ++side)
    {
        const auto sideIndex = static_cast<size_t>(side);
        // Linked gains just retarget the smoothers, so a link toggle ramps like any knob move.
        const auto source = eqSourceSide(sideIndex);
        const auto lowGainDb = loadValue(paramPtrs.lowGain[source]);
        const auto highGainDb = loadValue(paramPtrs.highGain[source]);
        const auto lowFreq = clampShelfFrequency(currentSampleRate, bqt::lowShelfFrequenciesHz[static_cast<size_t>(activeConfig.lowFreq[sideIndex])]);
        const auto highFreq = clampShelfFrequency(currentSampleRate, bqt::highShelfFrequenciesHz[static_cast<size_t>(activeConfig.highFreq[sideIndex])]);

        eqLowGainDb[sideIndex].setTargetValue(lowGainDb);
        eqHighGainDb[sideIndex].setTargetValue(highGainDb);

        if (! eqLowGainDb[sideIndex].isSmoothing())
            *filters[sideIndex].lowShelf.coefficients = bqt::makeMatchedShelf(currentSampleRate, lowFreq, baxShelfQ, dbToGain(lowGainDb), false);

        if (! eqHighGainDb[sideIndex].isSmoothing())
            *filters[sideIndex].highShelf.coefficients = bqt::makeMatchedShelf(currentSampleRate, highFreq, baxShelfQ, dbToGain(highGainDb), true);
    }
}

void BqtAudioProcessor::updateSaturationToneFilters()
{
    const auto vintageEnabled = activeConfig.vintage ? 1 : 0;

    // These coefficients only change with the sample rate or the vintage flag, so skip the
    // rebuild (and its trig) on every block where neither moved. currentSampleRate already
    // reflects the active oversampling factor when this runs inside the oversampled chain.
    if (juce::exactlyEqual(satToneSampleRate, currentSampleRate) && satToneVintage == vintageEnabled)
        return;

    satToneSampleRate = currentSampleRate;
    satToneVintage = vintageEnabled;

    for (int side = 0; side < 2; ++side)
    {
        const auto sideIndex = static_cast<size_t>(side);
        // Fitted broad top shelf (tools/cream_model), shared by all three saturation types.
        *filters[sideIndex].vintage.coefficients = ArrayCoeffs::makeHighShelf(
            currentSampleRate, static_cast<float>(bqt::cream::vintageHz), static_cast<float>(bqt::cream::vintageQ),
            dbToGain(vintageEnabled != 0 ? static_cast<float>(bqt::cream::vintageDb) : 0.0f));
        // The same shelf for the Grit path, designed in Grit's precision.
        using GritValue = LegacyGrit::Value;
        const auto gritVintage = juce::dsp::IIR::ArrayCoefficients<GritValue>::makeHighShelf(
            currentSampleRate, static_cast<GritValue>(bqt::cream::vintageHz),
            static_cast<GritValue>(bqt::cream::vintageQ),
            juce::Decibels::decibelsToGain(vintageEnabled != 0 ? static_cast<GritValue>(bqt::cream::vintageDb)
                                                               : GritValue(0)));
        *filters[sideIndex].gritVintage.coefficients = gritVintage;
        *filters[sideIndex].hybridCapturedVintage.coefficients = gritVintage;
        creamModels[sideIndex].prepare(currentSampleRate);
        gritLabModels[sideIndex].prepare(currentSampleRate);
        tubeModels[sideIndex].prepare(currentSampleRate);
        filters[sideIndex].legacy.configure(currentSampleRate, false);
    }
}

void BqtAudioProcessor::resetSaturationState()
{
    for (auto& model : gritLabModels)
        model.reset();
    for (auto& side : filters)
        side.forEachSaturationFilter(
            [](auto& filter)
            {
                filter.reset();
            });

    for (auto& model : creamModels)
        model.reset();
    for (auto& model : tubeModels)
        model.reset();
    for (auto& slew : tubeCompSlew)
        slew.reset();
    for (auto& ramp : autoGainRamp)
        ramp.reset();

    for (auto& side : filters)
        side.legacy.resetDC();
}

BqtAudioProcessor::StructuralConfig BqtAudioProcessor::readStructuralConfig() const
{
    StructuralConfig config;
    config.eqMode = loadChoice(paramPtrs.eqMode);
    config.satMode = loadChoice(paramPtrs.satMode);
    config.eqBypassed = loadFlag(paramPtrs.eqBypass);
    config.satBypassed = loadFlag(paramPtrs.satBypass);
    config.vintage = loadFlag(paramPtrs.vintage);
    config.oversamplingIndex = getActiveOversamplingIndex();
    const auto tube = loadFlag(paramPtrs.satTube);
    config.recall = recallSeen;

    for (size_t side = 0; side < 2; ++side)
    {
        const auto eqSource = eqSourceSide(side);
        config.satType[side] = tube ? static_cast<int>(bqt::SaturationType::tube)
                                    : juce::jlimit(0, static_cast<int>(bqt::SaturationType::transformer),
                                                   loadChoice(paramPtrs.satType[side]));
        config.lowFreq[side] = juce::jlimit(0, static_cast<int>(bqt::lowShelfFrequenciesHz.size()) - 1,
                                            loadChoice(paramPtrs.lowFreq[eqSource]));
        config.highFreq[side] = juce::jlimit(0, static_cast<int>(bqt::highShelfFrequenciesHz.size()) - 1,
                                             loadChoice(paramPtrs.highFreq[eqSource]));
    }

    return config;
}

void BqtAudioProcessor::adoptPendingStructuralConfig(const StructuralConfig& pending, double hostSampleRate)
{
    const auto oversamplingChanged = pending.oversamplingIndex != activeConfig.oversamplingIndex;
    landRecalledSound = landRecalledSound || pending.recall != activeConfig.recall;
    activeConfig = pending;

    // Covers both a user change to the oversampling control and the realtime -> render
    // transition, which switches from osRealtime to osRender without a prepareToPlay in hosts
    // that do not re-prepare for offline bounces.
    if (oversamplingChanged)
    {
        applyOversamplingFactorChange(activeConfig.oversamplingIndex, hostSampleRate, true);
        updateLatency();
    }

    // Adopt at the bottom of the fade, and clear the filter state that the old configuration
    // accumulated. Without this the new routing/coefficients would ring out the old state as a
    // transient, which is the second half of the click.
    for (auto& side : filters)
    {
        side.lowShelf.reset();
        side.highShelf.reset();
    }
    resetSaturationState();

    // Force a coefficient rebuild for the new frequency/vintage selection.
    satToneSampleRate = 0.0;
    satToneVintage = -1;
    updateFilters();
}

void BqtAudioProcessor::advanceStructuralTransition(double hostSampleRate)
{
    const auto pending = readStructuralConfig();
    const auto fadeSamples = juce::jmax(1.0, structuralFadeSeconds * hostSampleRate);
    structuralStep = static_cast<float>(1.0 / fadeSamples);

    switch (structuralTransition)
    {
        case StructuralTransition::idle:
            if (pending != activeConfig)
                structuralTransition = StructuralTransition::fadingOut;
            break;

        case StructuralTransition::fadingOut:
            recallHolding = false;
            if (structuralGain <= 0.0f)
            {
                if (pending.recall == activeConfig.recall)
                {
                    adoptPendingStructuralConfig(pending, hostSampleRate);
                }
                else if (! recallCommitted)
                {
                    // A/B: the message thread is still writing the recalled values. Stay at the bottom, silent,
                    // rather than adopt part of them; refreshParameterView sees the commit on a later sub-block.
                    recallHolding = true;
                    break;
                }
                else
                {
                    // A/B: the complete recalled sound, sampled after the recall was committed.
                    heldView = freshView;
                    showParameterView(freshView.data());
                    adoptPendingStructuralConfig(readStructuralConfig(), hostSampleRate);
                }
                structuralTransition = StructuralTransition::fadingIn;
            }
            break;

        case StructuralTransition::fadingIn:
            if (structuralGain >= 1.0f)
                structuralTransition = pending != activeConfig ? StructuralTransition::fadingOut
                                                               : StructuralTransition::idle;
            break;
    }
}

// While fading out, the number of samples until the gain reaches zero; otherwise INT_MAX.
// processSubBlock stops there so the new config is adopted at the bottom of the fade rather than
// at the next host block, which left the output silent for the rest of a large block.
int BqtAudioProcessor::samplesUntilFadeBottom() const
{
    if (structuralTransition != StructuralTransition::fadingOut || recallHolding)
        return std::numeric_limits<int>::max();

    return juce::jmax(1, static_cast<int>(std::ceil(structuralGain / structuralStep)));
}

void BqtAudioProcessor::applyStructuralTransitionGain(float* left, float* right, int numSamples)
{
    if (structuralTransition == StructuralTransition::idle && structuralGain >= 1.0f)
        return;

    const auto direction = structuralTransition == StructuralTransition::fadingOut ? -1.0f : 1.0f;

    for (int sample = 0; sample < numSamples; ++sample)
    {
        structuralGain = juce::jlimit(0.0f, 1.0f, structuralGain + direction * structuralStep);
        // Raised cosine, so the dip has no corner at either end.
        const auto shaped = 0.5f - 0.5f * std::cos(structuralGain * juce::MathConstants<float>::pi);
        left[sample] *= shaped;
        right[sample] *= shaped;
    }
}

void BqtAudioProcessor::processEq(float* samples, int numSamples, int sideIndex)
{
    const auto filterIndex = static_cast<size_t>(sideIndex);
    const auto lowFreq = clampShelfFrequency(currentSampleRate, bqt::lowShelfFrequenciesHz[static_cast<size_t>(activeConfig.lowFreq[filterIndex])]);
    const auto highFreq = clampShelfFrequency(currentSampleRate, bqt::highShelfFrequenciesHz[static_cast<size_t>(activeConfig.highFreq[filterIndex])]);

    for (int sample = 0; sample < numSamples; ++sample)
    {
        // Advance the smoothers every sample so ramp timing is exact, but redesign the biquads
        // only at the control rate. A full matched-shelf redesign is ~10 sqrt plus exp/cos/cosh
        // in double, and doing it per sample for two shelves on two sides meant ~200k redesigns
        // a second for the entire duration of an EQ knob drag.
        const auto lowSmoothing = eqLowGainDb[filterIndex].isSmoothing();
        const auto highSmoothing = eqHighGainDb[filterIndex].isSmoothing();
        const auto lowGainDb = lowSmoothing ? eqLowGainDb[filterIndex].getNextValue() : 0.0f;
        const auto highGainDb = highSmoothing ? eqHighGainDb[filterIndex].getNextValue() : 0.0f;

        if (sample % controlRateInterval == 0)
        {
            if (lowSmoothing)
                *filters[filterIndex].lowShelf.coefficients = bqt::makeMatchedShelf(currentSampleRate, lowFreq, baxShelfQ, dbToGain(lowGainDb), false);

            if (highSmoothing)
                *filters[filterIndex].highShelf.coefficients = bqt::makeMatchedShelf(currentSampleRate, highFreq, baxShelfQ, dbToGain(highGainDb), true);
        }

        auto value = samples[sample];
        value = filters[filterIndex].lowShelf.processSample(value);
        value = filters[filterIndex].highShelf.processSample(value);
        samples[sample] = value;
    }
}

void BqtAudioProcessor::processSide(float* samples, int numSamples, int sideIndex)
{
    const auto smoothIndex = static_cast<size_t>(sideIndex);
    const auto dryBufferIndex = smoothIndex;
    // Linked drive/mix/trim go through the same smoothers, so a link toggle ramps.
    const auto source = satSourceSide(smoothIndex);
    const auto driveDb = loadValue(paramPtrs.drive[source]);
    const auto satType = static_cast<bqt::SaturationType>(activeConfig.satType[smoothIndex]);
    // Cream moves the Drive at an even pace in its own drive (bqt::DriveMove), Grit and bloom along the knob. On
    // Cream's path a new target starts a new 20 ms move from the knob the current one has reached, so a reversed or
    // interrupted move has no step; a type switch during a move continues it from there likewise.
    const auto pathTaper = satType == bqt::SaturationType::density ? &bqt::creamDriveTaper : nullptr;
    if (pathTaper != driveMove[smoothIndex].along())
        restartDriveMove(smoothIndex, pathTaper);
    const auto driveTarget = driveDb / 18.0f;
    if (pathTaper == nullptr)
        driveAmount[smoothIndex].setTargetValue(driveTarget);
    else if (! juce::approximatelyEqual(driveTarget, driveAmount[smoothIndex].getTargetValue()))
    {
        const auto at = drivePathValue(smoothIndex, driveAmount[smoothIndex].getCurrentValue());
        startRamp(driveAmount[smoothIndex], at, driveTarget);
        driveMove[smoothIndex].begin(pathTaper, at, driveAmount[smoothIndex].getTargetValue());
    }
    autoGainBlend[smoothIndex].setTargetValue(loadFlag(paramPtrs.autoGain) ? 1.0f : 0.0f);
    driveGain[smoothIndex].setTargetValue(dbToGain(driveDb * saturationDriveScale));
    saturationMix[smoothIndex].setTargetValue(loadValue(paramPtrs.mix[source]) / 100.0f);
    outputTrimGain[smoothIndex].setTargetValue(dbToGain(loadValue(paramPtrs.outputTrim[source])));
    if (landRecalledSound)
    {
        for (auto* smoother : { &driveAmount[smoothIndex], &autoGainBlend[smoothIndex], &saturationMix[smoothIndex] })
            snapToTarget(*smoother);
        snapToTarget(driveGain[smoothIndex]);
        snapToTarget(outputTrimGain[smoothIndex]);
    }

    // Engage the saturation path when drive and mix are non-zero now or by the end of the
    // block, so the wet signal is processed across the whole transition rather than snapping
    // on/off at a block boundary.
    const auto driveActive = driveAmount[smoothIndex].getCurrentValue() > 0.0f
                          || driveAmount[smoothIndex].getTargetValue() > 0.0f;
    const auto mixActive = saturationMix[smoothIndex].getCurrentValue() > 0.0f
                        || saturationMix[smoothIndex].getTargetValue() > 0.0f;
    // Vintage applies its full shelf at every Drive, so with Vintage on the wet path also runs at
    // Drive 0. There the model, tone filters, shapers and DC blockers are exact identities and the
    // autogain is exactly unity, so the wet signal is exactly the shelf.
    const auto vintageOn = activeConfig.vintage;
    const auto wetPathRuns = (driveActive || vintageOn) && mixActive;
    // The compensation ramp and control-block phase restart after any block without the wet path; Tube's
    // compensation slew after any block without the Tube path.
    if (! wetPathRuns || satType != bqt::SaturationType::tube)
        tubeCompSlew[smoothIndex].reset();
    if (! wetPathRuns)
        autoGainRamp[smoothIndex].reset();

    if (wetPathRuns)
    {
        // Sized to preparedBlockSize * 8 in prepareToPlay, and processBlock chunks to
        // preparedBlockSize, so 8x oversampling is an exact ceiling. No audio-thread realloc.
        auto& dryBuffer = dryBuffers[dryBufferIndex];
        jassert(dryBuffer.getNumSamples() >= numSamples);

        dryBuffer.copyFrom(0, 0, samples, numSamples);
        const auto* dry = dryBuffer.getReadPointer(0);

        auto& sideFilters = filters[smoothIndex];
        const auto isDensity = satType == bqt::SaturationType::density;
        const auto isTube = satType == bqt::SaturationType::tube;

        // Grit's coloration filters are blended toward their input by a drive-derived amount so
        // the stage converges to unity as drive -> 0: the branch is gated on drive being non-zero,
        // and applying them at full strength would snap a tilt into place the instant Drive leaves
        // 0.0. The filters still process every sample, so their state stays warm and the blend can
        // rise without a transient. Cream ramps its own tone shaping and DC blocker inside
        // bqt::CreamModel. The Vintage shelves are the exception: when Vintage is on they apply at
        // full strength (the path runs at Drive 0 too, so there is no step). When it is off they
        // are 0 dB shelves and keep the ramp only so Vintage-off output stays byte-identical.
        // Drive-dependent controls, all three types alike: the control block is fixed in host time (16 host
        // samples, i.e. 16 x the oversampling factor at the oversampled rate), so the per-block knob work does not
        // grow with oversampling. The control-block phase persists across host blocks (in autoGainRamp), so knob
        // updates fall on the same host samples whatever the host block size. At each block start the model's
        // controls are recomputed for the Drive predicted at the next block's start and move there per sample
        // across the block (with the Drive held: exactly the held values, nothing moves), and the compensation
        // ramps linearly per sample from where the previous ramp was heading to its value there. The first block
        // after the ramp restarts begins at the current Drive's values. Tube's compensation also goes through the
        // rise slew once per block (bqt::TubeCompSlew, in host time, one full control block per step).
        const auto oversamplingFactor = activeConfig.oversamplingIndex >= 0 ? 2 << activeConfig.oversamplingIndex : 1;
        const auto controlInterval = controlRateInterval * oversamplingFactor;
        const auto hostRate = currentSampleRate / static_cast<double>(oversamplingFactor);
        auto& gainRamp = autoGainRamp[smoothIndex];
        if (gainRamp.phase >= controlInterval)
            gainRamp.phase = 0;
        auto& capturedGlide = gritCapturedGlide[smoothIndex];
        const auto capturedControls = [](float driveValue) -> bqt::ControlGlide<2>::Values
        {
            const auto knob = bqt::GritHybrid::capturedKnob(driveValue * 18.0);
            return { static_cast<double>(bqt::GritHybrid::capturedAlignment(driveValue * 18.0)),
                     static_cast<double>(static_cast<float>(std::min(1.0, knob / 6.0))) };
        };

        for (int sample = 0; sample < numSamples; ++sample)
        {
            // Smooth drive, pre-drive gain, mix and the drive-derived autogain per sample so
            // automating them ramps within the block instead of stepping once per block.
            const auto drive = drivePathValue(smoothIndex, driveAmount[smoothIndex].getNextValue());
            const auto driveGainValue = driveGain[smoothIndex].getNextValue();
            const auto mix = saturationMix[smoothIndex].getNextValue();
            const auto autoGainAmount = autoGainBlend[smoothIndex].getNextValue();

            // Refresh drive-dependent controls and the wet compensation at the control rate.
            if (gainRamp.phase == 0)
            {
                auto ahead = driveAmount[smoothIndex];
                const auto driveNext = drivePathValue(smoothIndex, ahead.skip(controlInterval));
                auto fromGain = 1.0f, toGain = 1.0f;
                if (isTube)
                {
                    auto& slew = tubeCompSlew[smoothIndex];
                    const auto fromDb = slew.advance(
                        bqt::TubeModel::compDbForKnob(static_cast<double>(drive) * 18.0),
                        controlRateInterval, hostRate);
                    const auto toDb = slew.peek(
                        bqt::TubeModel::compDbForKnob(static_cast<double>(driveNext) * 18.0),
                        controlRateInterval, hostRate);
                    fromGain = static_cast<float>(std::pow(10.0, fromDb / 20.0));
                    toGain = static_cast<float>(std::pow(10.0, toDb / 20.0));
                    tubeModels[smoothIndex].setKnob(static_cast<double>(driveNext) * 18.0, controlInterval);
                }
                else if (isDensity)
                {
                    fromGain = bqt::saturationAutoGain(drive, satType);
                    toGain = bqt::saturationAutoGain(driveNext, satType);
                    if (! gainRamp.started)
                        creamModels[smoothIndex].setKnob(static_cast<double>(drive) * 18.0);
                    creamModels[smoothIndex].setKnob(static_cast<double>(driveNext) * 18.0, controlInterval);
                }
                else
                {
                    fromGain = bqt::GritHybrid::autoGain(drive * 18.0f);
                    toGain = bqt::GritHybrid::autoGain(driveNext * 18.0f);
                    auto& lab = gritLabModels[smoothIndex];
                    if (! gainRamp.started)
                    {
                        lab.setKnob(bqt::GritHybrid::capturedKnob(drive * 18.0));
                        capturedGlide.jump(capturedControls(drive));
                    }
                    lab.setKnob(bqt::GritHybrid::capturedKnob(driveNext * 18.0), controlInterval);
                    capturedGlide.start(capturedControls(driveNext), controlInterval);
                }
                // The first block after a restart starts at the current Drive's value; later ones continue the
                // previous ramp's end point exactly.
                gainRamp.start(gainRamp.started ? gainRamp.target : fromGain, toGain, controlInterval);
            }
            if (++gainRamp.phase == controlInterval)
                gainRamp.phase = 0;
            const auto autoGain = gainRamp.next();

            const auto color = juce::jmin(1.0f, drive * colorationRampScale);
            const auto vintageAmount = vintageOn ? 1.0f : color;

            auto value = samples[sample];
            if (isDensity)
            {
                value = static_cast<float>(creamModels[smoothIndex].process(value));
                value += (sideFilters.vintage.processSample(value) - value) * vintageAmount;
            }
            else if (isTube)
            {
                // The model runs in double. Vintage is the same shared top shelf as Cream's, on the
                // saturated signal only, but at full strength at every Drive (no colour ramp). Vintage
                // and type changes are structural, so switching either goes through the fade.
                value = static_cast<float>(tubeModels[smoothIndex].process(static_cast<double>(value)));
                if (vintageOn)
                    value = sideFilters.vintage.processSample(value);
            }
            else
            {
                // Both Grit branches stay in double until the final wet sample.
                using GritValue = LegacyGrit::Value;
                const auto input = static_cast<GritValue>(value);
                const auto gritDrive = static_cast<GritValue>(drive);
                const auto gritVintageAmount = vintageOn ? GritValue(1)
                    : std::min(GritValue(1), gritDrive * GritValue(colorationRampScale));
                capturedGlide.advance();
                const auto capturedAlignment = capturedGlide.values()[0];
                const auto capturedColor = capturedGlide.values()[1];
                const auto capturedVintageAmount = vintageOn ? GritValue(1) : static_cast<GritValue>(capturedColor);
                auto capturedValue = static_cast<GritValue>(gritLabModels[smoothIndex].process(input));
                capturedValue += (sideFilters.hybridCapturedVintage.processSample(capturedValue)
                                  - capturedValue) * capturedVintageAmount;
                sideFilters.legacy.setDrive(gritDrive);
                auto gritValue = sideFilters.legacy.process(
                    input, gritDrive, static_cast<GritValue>(driveGainValue),
                    [&](GritValue sampleValue)
                    {
                        return sampleValue
                             + (sideFilters.gritVintage.processSample(sampleValue) - sampleValue) * gritVintageAmount;
                    });
                gritValue = bqt::GritHybrid::blend(gritValue, capturedValue,
                                                 static_cast<GritValue>(capturedAlignment));
                value = static_cast<float>(gritValue);
            }

            // Blend toward the autogain rather than smoothing the gain itself: the toggle ramps,
            // while drive automation still tracks the autogain without an extra lag.
            const auto compensation = 1.0f + (autoGain - 1.0f) * autoGainAmount;
            const auto wet = value * compensation;
            samples[sample] = dry[sample] + (wet - dry[sample]) * mix;
        }
    }
    else
    {
        gritLabModels[smoothIndex].reset();
        // Tube restarts from rest after its wet path stops (Mix 0, or Drive 0 with Vintage off), as the reference
        // does at knob 0: the Drive ramp may never hand the model knob 0, and its charge must not replay on
        // re-entry. Its compensation slew is reset above.
        tubeModels[smoothIndex].reset();
        // Saturation inactive this block: still advance the smoothers so re-engaging is smooth.
        driveAmount[smoothIndex].skip(numSamples);
        driveGain[smoothIndex].skip(numSamples);
        saturationMix[smoothIndex].skip(numSamples);
        autoGainBlend[smoothIndex].skip(numSamples);
    }

    for (int sample = 0; sample < numSamples; ++sample)
        samples[sample] *= outputTrimGain[smoothIndex].getNextValue();

    updateMeter(sideIndex, samples, numSamples);
}

float BqtAudioProcessor::drivePathValue(size_t side, float linear) const noexcept
{
    return driveMove[side].knob(linear);
}

// The side's Drive moves along `taper` from now on (a type change). A move in progress continues from the knob it has
// reached. Coming from the linear knob ramp (Grit, bloom), it keeps its remaining time and the rest of it runs along
// the new taper; coming from Cream's path, the linear ramp's value is not the knob reached, so it restarts from there
// as a new 20 ms move.
void BqtAudioProcessor::restartDriveMove(size_t side, const bqt::DriveTaper* taper)
{
    auto& smoother = driveAmount[side];
    const auto at = drivePathValue(side, smoother.getCurrentValue());
    if (smoother.isSmoothing() && driveMove[side].along() != nullptr)
        startRamp(smoother, at, smoother.getTargetValue());
    driveMove[side].begin(taper, at, smoother.getTargetValue());
}

void BqtAudioProcessor::applyLatencyDelay(float* samples, int numSamples, int sideIndex)
{
    const auto latencySamples = currentLatencySamples.load();
    if (latencySamples <= 0)
        return;

    auto& delay = dryMixDelays[static_cast<size_t>(sideIndex)];
    delay.setDelay(static_cast<float>(latencySamples));

    for (int sample = 0; sample < numSamples; ++sample)
    {
        delay.pushSample(0, samples[sample]);
        samples[sample] = delay.popSample(0);
    }
}

void BqtAudioProcessor::updateMeter(int sideIndex, const float* samples, int numSamples)
{
    meterCapture[static_cast<size_t>(sideIndex)].push(
        samples, numSamples, currentSampleRate, juce::Time::getMillisecondCounterHiRes() * 0.001, metersResting);
}


float BqtAudioProcessor::getMeterLevel(int sideIndex) const
{
    return meterCapture[static_cast<size_t>(juce::jlimit(0, 1, sideIndex))].level(juce::Time::getMillisecondCounterHiRes() * 0.001);
}

float BqtAudioProcessor::getMeterDisplayLevel(int sideIndex) const
{
    return meterCapture[static_cast<size_t>(juce::jlimit(0, 1, sideIndex))].displayLevel(juce::Time::getMillisecondCounterHiRes() * 0.001);
}

// Runs at the host sample rate, before any upsampling. The shelves are linear, so oversampling
// them bought nothing but CPU -- and because their coefficients were designed at whatever the
// oversampled rate happened to be, the EQ curve moved when the oversampling control moved.
// bqt::makeMatchedShelf now tracks the analog prototype at the host rate, so the curve is fixed.
void BqtAudioProcessor::processEqStage(float* left, float* right, int numSamples)
{
    updateFilters();

    const auto eqMidSide = activeConfig.eqMode == static_cast<int>(bqt::ChannelMode::midSide);
    const auto eqBypassed = activeConfig.eqBypassed;

    inputTrimGain.setTargetValue(dbToGain(loadValue(paramPtrs.inputTrim)));
    if (landRecalledSound)
    {
        snapToTarget(inputTrimGain);
        for (size_t side = 0; side < 2; ++side)
        {
            snapToTarget(eqLowGainDb[side]);
            snapToTarget(eqHighGainDb[side]);
        }
        updateFilters(); // the shelves at their new gains now that nothing is smoothing
    }
    for (int sample = 0; sample < numSamples; ++sample)
    {
        const auto gain = inputTrimGain.getNextValue();
        left[sample] *= gain;
        right[sample] *= gain;
    }

    if (!eqBypassed && eqMidSide)
        bqt::encodeMidSide(left, right, numSamples);

    if (!eqBypassed)
    {
        processEq(left, numSamples, 0);
        processEq(right, numSamples, 1);
    }

    if (!eqBypassed && eqMidSide)
        bqt::decodeMidSide(left, right, numSamples);
}

// Runs inside the oversampled region: this is the stage that actually generates harmonics.
void BqtAudioProcessor::processSaturationStage(float* left, float* right, int numSamples)
{
    updateSaturationToneFilters();

    const auto satMidSide = activeConfig.satMode == static_cast<int>(bqt::ChannelMode::midSide);
    const auto satBypassed = activeConfig.satBypassed;

    if (!satBypassed && satMidSide)
        bqt::encodeMidSide(left, right, numSamples);

    if (!satBypassed)
    {
        processSide(left, numSamples, 0);
        processSide(right, numSamples, 1);
    }
    else
    {
        updateMeter(0, left, numSamples);
        updateMeter(1, right, numSamples);
    }

    if (!satBypassed && satMidSide)
        bqt::decodeMidSide(left, right, numSamples);
}

int BqtAudioProcessor::getActiveOversamplingIndex() const
{
    const auto choice = loadChoice(isNonRealtime() ? paramPtrs.osRender : paramPtrs.osRealtime);

    if (choice <= 0)
        return -1;

    return juce::jlimit(0, numOversamplingFactors - 1, choice - 1);
}

void BqtAudioProcessor::applyOversamplingFactorChange(int oversamplingIndex, double hostSampleRate, bool resetState)
{
    const auto factor = oversamplingIndex >= 0
                      ? static_cast<double>(oversamplers[static_cast<size_t>(oversamplingIndex)]->getOversamplingFactor())
                      : 1.0;
    const auto effectiveRate = hostSampleRate * factor;

    // These smoothers are consumed once per OVERSAMPLED sample inside processSide, so their ramp
    // length has to be derived from the oversampled rate. Resetting them at the base rate made a
    // 20 ms ramp finish in 2.5 ms at 8x, and made the same automation move sound different
    // depending on the oversampling setting. Preserve both the current and target value so
    // re-rating mid-ramp continues the ramp rather than snapping (SmoothedValue::reset() would
    // jump straight to the target).
    const auto rerate = [effectiveRate](auto& smoother)
    {
        const auto current = smoother.getCurrentValue();
        const auto target = smoother.getTargetValue();
        smoother.reset(effectiveRate, parameterSmoothingSeconds);
        smoother.setCurrentAndTargetValue(current);
        smoother.setTargetValue(target);
    };

    for (int side = 0; side < 2; ++side)
    {
        const auto index = static_cast<size_t>(side);
        // On Cream's path the Drive restarts from the knob its move has reached (not the linear ramp's value).
        if (driveMove[index].along() == nullptr)
            rerate(driveAmount[index]);
        else
        {
            auto& smoother = driveAmount[index];
            const auto at = drivePathValue(index, smoother.getCurrentValue());
            const auto target = smoother.getTargetValue();
            smoother.reset(effectiveRate, parameterSmoothingSeconds);
            startRamp(smoother, at, target);
            driveMove[index].begin(driveMove[index].along(), at, smoother.getTargetValue());
        }
        rerate(driveGain[index]);
        rerate(saturationMix[index]);
        rerate(outputTrimGain[index]);
        rerate(autoGainBlend[index]);
    }

    if (resetState)
    {
        // The selected oversampler may not have run for minutes, and the saturation filters were
        // designed for the previous rate while holding state accumulated at it. The dry delay
        // lines are also misaligned because the reported latency just changed.
        if (oversamplingIndex >= 0)
            oversamplers[static_cast<size_t>(oversamplingIndex)]->reset();

        resetSaturationState();

        for (auto& delay : dryMixDelays)
            delay.reset();
    }
}

int BqtAudioProcessor::computeLatencySamples() const
{
    // The running oversampler, which only changes at the bottom of a structural fade.
    const auto oversamplingIndex = activeConfig.oversamplingIndex;

    if (oversamplingIndex >= 0 && oversamplers[static_cast<size_t>(oversamplingIndex)] != nullptr)
        return static_cast<int>(std::round(oversamplers[static_cast<size_t>(oversamplingIndex)]->getLatencyInSamples()));

    return 0;
}

void BqtAudioProcessor::updateLatency()
{
    const auto latency = computeLatencySamples();

    if (latency != currentLatencySamples.load())
    {
        currentLatencySamples.store(latency);
        // Only raise a flag here. setLatencySamples() notifies the host and can take locks, so it
        // cannot run on the audio thread -- but neither can triggerAsyncUpdate(), which posts to
        // the message queue behind a CriticalSection and may reallocate. The processor's own timer
        // (timerCallback) polls this flag, and prepareToPlay reports directly since it runs on
        // the message thread.
        latencyNeedsReporting.store(true);
    }
}

void BqtAudioProcessor::timerCallback()
{
    if (latencyNeedsReporting.exchange(false))
        setLatencySamples(currentLatencySamples.load());
    // Seeds the slots of a fresh instance, or after a restore (from the sound captured by setStateInformation).
    compareSlots.synchronize();
}

void BqtAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    frameLogAudio.record(static_cast<unsigned>(buffer.getNumSamples()));
    juce::ScopedNoDenormals noDenormals;

    // Supported layout is stereo-in/stereo-out, but never index channel 1 blindly: clear
    // any outputs past the inputs and bail if a host hands us fewer than two channels (e.g.
    // a layout probe), since the chain writes left/right pointers directly.
    for (int channel = getTotalNumInputChannels(); channel < getTotalNumOutputChannels(); ++channel)
        buffer.clear(channel, 0, buffer.getNumSamples());

    if (buffer.getNumChannels() < 2)
        return;

    // A host is not obliged to honour the samplesPerBlock it passed to prepareToPlay, and every
    // internal buffer plus each oversampler's internal storage is sized from that value.
    // juce::dsp::Oversampling guards its bounds with jassert only, which compiles out in release,
    // so an oversized block would write past the end of its buffer. Split into prepared-size
    // chunks instead: that makes those sizes provable ceilings and keeps the audio thread free of
    // any reallocation. A zero-length block falls straight out of the loop.
    auto* left = buffer.getWritePointer(0);
    auto* right = buffer.getWritePointer(1);
    const auto totalSamples = buffer.getNumSamples();
    const auto meterTime = juce::Time::getMillisecondCounterHiRes() * 0.001;
    for (auto& meter : meterCapture)
        meter.beginCallback(meterTime, totalSamples / getSampleRate(), isNonRealtime());

    for (int offset = 0; offset < totalSamples;)
        offset += processSubBlock(left + offset, right + offset, juce::jmin(preparedBlockSize, totalSamples - offset));

    // The block is the host's from now: one instant for both needles' display clocks.
    const auto audioDone = juce::Time::getMillisecondCounterHiRes() * 0.001;
    for (auto& meter : meterCapture)
        meter.endCallback(audioDone);
}

int BqtAudioProcessor::processSubBlock(float* left, float* right, int numSamples)
{
    const auto hostSampleRate = getSampleRate();
    currentSampleRate = hostSampleRate;
    refreshParameterView();
    updateLatency();

    const auto bypassEnabled = loadFlag(paramPtrs.bypass);
    globalBypassMix.setTargetValue(bypassEnabled ? 1.0f : 0.0f);
    // While bypassed the needles fall to rest and stay there, from the moment bypass is switched
    // on; on release they rise from rest with the processed signal. Meters only, never audio.
    metersResting = bypassEnabled;
    const auto needsBypassCrossfade = bypassEnabled || globalBypassMix.isSmoothing() || globalBypassMix.getCurrentValue() > 0.0f;
    const auto fullyBypassed = bypassEnabled && ! globalBypassMix.isSmoothing() && globalBypassMix.getCurrentValue() >= 1.0f;

    if (! fullyBypassed)
    {
        // A discrete switch changing mid-signal steps coefficients or reroutes channels with live
        // filter state, which clicks. Adopt any change at the bottom of a short fade instead, and
        // stop this chunk there so the adoption happens at the next sample rather than after the
        // rest of the host block has been faded to silence.
        advanceStructuralTransition(hostSampleRate);
        numSamples = juce::jmin(numSamples, samplesUntilFadeBottom());
    }

    // Feed the latency-compensating dry delay lines on every block, not just while a crossfade
    // is running. If they are only fed during a crossfade they hold reset() zeros the first time
    // bypass is engaged (so the crossfade dips toward silence) and stale audio from the previous
    // un-bypass every time after that. The delayed copy is still only *consumed* when crossfading.
    // processBlock chunks to preparedBlockSize, which is what this buffer was sized from.
    jassert(bypassDryBuffer.getNumSamples() >= numSamples);
    auto* dryLeft = bypassDryBuffer.getWritePointer(0);
    auto* dryRight = bypassDryBuffer.getWritePointer(1);
    juce::FloatVectorOperations::copy(dryLeft, left, numSamples);
    juce::FloatVectorOperations::copy(dryRight, right, numSamples);
    applyLatencyDelay(dryLeft, numSamples, 0);
    applyLatencyDelay(dryRight, numSamples, 1);

    if (fullyBypassed)
    {
        updateMeter(0, dryLeft, numSamples);
        updateMeter(1, dryRight, numSamples);
        juce::FloatVectorOperations::copy(left, dryLeft, numSamples);
        juce::FloatVectorOperations::copy(right, dryRight, numSamples);
        return numSamples;
    }

    const auto oversamplingIndex = activeConfig.oversamplingIndex;

    // The EQ is linear, so it runs at the host rate outside the oversampled region: cheaper, and
    // its curve no longer depends on the oversampling factor. Only the saturation, which is what
    // actually generates harmonics, needs the oversampled region.
    processEqStage(left, right, numSamples);

    if (oversamplingIndex >= 0)
    {
        auto& oversampler = *oversamplers[static_cast<size_t>(oversamplingIndex)];
        float* channels[2] { left, right };
        juce::dsp::AudioBlock<float> block(channels, 2, static_cast<size_t>(numSamples));
        const auto upsampledBlock = oversampler.processSamplesUp(block);
        currentSampleRate = hostSampleRate * static_cast<double>(oversampler.getOversamplingFactor());
        processSaturationStage(upsampledBlock.getChannelPointer(0),
                               upsampledBlock.getChannelPointer(1),
                               static_cast<int>(upsampledBlock.getNumSamples()));
        oversampler.processSamplesDown(block);
        currentSampleRate = hostSampleRate;
    }
    else
    {
        processSaturationStage(left, right, numSamples);
    }

    landRecalledSound = false;

    // Applied to the processed signal only, so the bypass dry path below stays untouched.
    applyStructuralTransitionGain(left, right, numSamples);

    if (needsBypassCrossfade)
    {
        for (int sample = 0; sample < numSamples; ++sample)
        {
            const auto bypassMix = globalBypassMix.getNextValue();
            left[sample] = left[sample] + (dryLeft[sample] - left[sample]) * bypassMix;
            right[sample] = right[sample] + (dryRight[sample] - right[sample]) * bypassMix;
        }
    }

    return numSamples;
}

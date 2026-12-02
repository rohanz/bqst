// Tube type through the real processor: selection, bypass and continuity at zero drive, bounds at
// every oversampling factor, the click-free switch, state/preset compatibility and the parameter
// layout. Linked into BqstChainTests and called from its main().

#include "../src/BqtParameterIds.h"
#include "../src/BqtPresetManager.h"
#include "../src/PluginProcessor.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <vector>

int runTubeTests();

namespace
{
int tubeFailures = 0;

void check(bool condition, const char* what)
{
    if (! condition)
    {
        std::printf("FAIL: %s\n", what);
        ++tubeFailures;
    }
}

constexpr double sampleRate = 48000.0;
constexpr int blockSize = 256;

void setParam(BqtAudioProcessor& processor, const juce::String& id, float plainValue)
{
    auto* parameter = processor.state().getParameter(id);
    jassert(parameter != nullptr);
    parameter->setValueNotifyingHost(parameter->convertTo0to1(plainValue));
}

// Plain value of a discrete (bool/choice) parameter.
int choiceValue(BqtAudioProcessor& processor, const juce::String& id)
{
    auto* parameter = processor.state().getParameter(id);
    jassert(parameter != nullptr);
    return juce::roundToInt(parameter->convertFrom0to1(parameter->getValue()));
}

std::unique_ptr<BqtAudioProcessor> makeProcessor()
{
    auto processor = std::make_unique<BqtAudioProcessor>();
    processor->setPlayConfigDetails(2, 2, sampleRate, blockSize);
    processor->prepareToPlay(sampleRate, blockSize);
    return processor;
}

// Runs `seconds` of a sine into both channels and returns the left output.
std::vector<float> render(BqtAudioProcessor& processor, double frequency, float amplitude, double seconds)
{
    const auto total = static_cast<int>(sampleRate * seconds);
    std::vector<float> out;
    out.reserve(static_cast<size_t>(total));
    juce::AudioBuffer<float> buffer(2, blockSize);
    juce::MidiBuffer midi;
    auto phase = 0.0;
    const auto increment = 2.0 * juce::MathConstants<double>::pi * frequency / sampleRate;

    for (int done = 0; done < total; done += blockSize)
    {
        const auto count = juce::jmin(blockSize, total - done);
        buffer.setSize(2, count, false, false, true);
        for (int i = 0; i < count; ++i)
        {
            const auto value = amplitude * static_cast<float>(std::sin(phase));
            buffer.setSample(0, i, value);
            buffer.setSample(1, i, value);
            phase += increment;
        }
        processor.processBlock(buffer, midi);
        for (int i = 0; i < count; ++i)
            out.push_back(buffer.getSample(0, i));
    }
    return out;
}

bool sameBytes(const std::vector<float>& a, const std::vector<float>& b)
{
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

float worstDifference(const std::vector<float>& a, const std::vector<float>& b, size_t from)
{
    auto worst = 0.0f;
    for (auto i = from; i < a.size() && i < b.size(); ++i)
        worst = std::fmax(worst, std::abs(a[i] - b[i]));
    return worst;
}

float worstStep(const std::vector<float>& out)
{
    auto worst = 0.0f;
    for (size_t i = 1; i < out.size(); ++i)
        worst = std::isfinite(out[i]) ? std::fmax(worst, std::abs(out[i] - out[i - 1])) : 1.0e9f;
    return worst;
}

std::unique_ptr<juce::XmlElement> savedStateXml(BqtAudioProcessor& processor)
{
    juce::MemoryBlock block;
    processor.getStateInformation(block);
    return juce::AudioProcessor::getXmlFromBinary(block.getData(), static_cast<int>(block.getSize()));
}

void loadStateXml(BqtAudioProcessor& processor, const juce::XmlElement& xml)
{
    juce::MemoryBlock block;
    juce::AudioProcessor::copyXmlToBinary(xml, block);
    processor.setStateInformation(block.getData(), static_cast<int>(block.getSize()));
}

juce::XmlElement* findParamChild(juce::XmlElement& xml, const juce::String& id)
{
    for (auto* child : xml.getChildIterator())
        if (child->hasTagName("PARAM") && child->getStringAttribute("id") == id)
            return child;
    return nullptr;
}

void selectType(BqtAudioProcessor& p, int type) // 0 Cream, 1 Grit, 2 Tube (the editor's three states)
{
    setParam(p, "aSatType", type == 1 ? 1.0f : 0.0f);
    setParam(p, "bSatType", type == 1 ? 1.0f : 0.0f);
    setParam(p, "satTube", type == 2 ? 1.0f : 0.0f);
}

void setDrive(BqtAudioProcessor& p, float knob)
{
    setParam(p, "aDrive", knob);
    setParam(p, "bDrive", knob);
}

// Runs `samples` of a 220 Hz sine (continuing `phase`) into both channels in host blocks of `block` and appends the
// left output to `left` (and the right output to `right` when given).
void renderSine(BqtAudioProcessor& p, int block, int samples, float amplitude, double& phase, std::vector<float>& left,
                std::vector<float>* right = nullptr)
{
    juce::AudioBuffer<float> buffer(2, block);
    juce::MidiBuffer midi;
    for (int done = 0; done < samples; done += block)
    {
        const auto count = juce::jmin(block, samples - done);
        buffer.setSize(2, count, false, false, true);
        for (int i = 0; i < count; ++i)
        {
            const auto v = amplitude * static_cast<float>(std::sin(phase));
            buffer.setSample(0, i, v);
            buffer.setSample(1, i, v);
            phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
        }
        p.processBlock(buffer, midi);
        for (int i = 0; i < count; ++i)
        {
            left.push_back(buffer.getSample(0, i));
            if (right != nullptr)
                right->push_back(buffer.getSample(1, i));
        }
    }
}

void runLayoutTests()
{
    auto processor = makeProcessor();

    // satTube: global bool shown as "Bloom", default off, appended after every existing parameter.
    auto* tube = dynamic_cast<juce::AudioParameterBool*>(processor->state().getParameter("satTube"));
    check(tube != nullptr, "satTube exists as a bool parameter");
    if (tube != nullptr)
    {
        check(tube->getName(64) == "Bloom", "satTube's host name is Bloom");
        check(! tube->get() && static_cast<juce::AudioProcessorParameter*>(tube)->getDefaultValue() < 0.5f,
              "satTube defaults to off");
        const auto& all = processor->getParameters();
        const auto tubeIndex = all.indexOf(tube);
        const auto lastExisting = all.indexOf(processor->state().getParameter("bOutputTrim"));
        check(tubeIndex == lastExisting + 1, "satTube is appended after every existing parameter");
    }

    // SatType stays the two-choice Cream/Grit, so automation and saved values keep their meaning.
    for (const char* id : { "aSatType", "bSatType" })
    {
        auto* type = dynamic_cast<juce::AudioParameterChoice*>(processor->state().getParameter(id));
        check(type != nullptr && type->choices == juce::StringArray { "Cream", "Grit" },
              "SatType keeps exactly the Cream and Grit choices");
        if (type != nullptr)
        {
            auto& host = static_cast<juce::RangedAudioParameter&>(*type);
            check(host.getNumSteps() == 2 && host.getDefaultValue() < 1.0e-6f, "SatType keeps two steps, default Cream");
            check(host.convertFrom0to1(0.0f) < 0.5f && host.convertFrom0to1(1.0f) > 0.5f
                      && host.convertFrom0to1(0.49f) < 0.5f && host.convertFrom0to1(0.51f) > 0.5f,
                  "SatType normalised automation values map as before");
            check(host.getText(0.0f, 16) == "Cream" && host.getText(1.0f, 16) == "Grit",
                  "SatType automation text is unchanged");
        }
    }

    check(! bqt::workflowParameterIds().contains("satTube"), "satTube is musical state (presets and undo carry it)");
}

void runSoundTests()
{
    const auto settled = static_cast<size_t>(0.15 * sampleRate);

    // Selecting Tube changes the output, against both Cream and Grit, at several drives.
    for (float knob : { 3.0f, 9.0f, 18.0f })
    {
        std::vector<float> outputs[3];
        for (int type = 0; type < 3; ++type)
        {
            auto p = makeProcessor();
            selectType(*p, type);
            setDrive(*p, knob);
            p->prepareToPlay(sampleRate, blockSize);
            outputs[type] = render(*p, 220.0, 0.5f, 0.3);
        }
        const auto vsCream = worstDifference(outputs[2], outputs[0], settled);
        const auto vsGrit = worstDifference(outputs[2], outputs[1], settled);
        check(vsCream > 1.0e-3f && vsGrit > 1.0e-3f, "selecting Tube changes the output");
        std::printf("tube drive %.0f: worst difference vs Cream %.5f, vs Grit %.5f\n", knob, vsCream, vsGrit);
    }

    // satTube overrides each side's SatType: with Tube on, a Grit SatType sounds exactly like Cream's.
    {
        auto overGrit = makeProcessor();
        auto overCream = makeProcessor();
        selectType(*overGrit, 1);
        setParam(*overGrit, "satTube", 1.0f);
        selectType(*overCream, 2);
        for (auto* p : { overGrit.get(), overCream.get() })
        {
            setDrive(*p, 9.0f);
            p->prepareToPlay(sampleRate, blockSize);
        }
        check(sameBytes(render(*overGrit, 220.0, 0.5f, 0.2), render(*overCream, 220.0, 0.5f, 0.2)),
              "satTube selects Tube whatever SatType holds");
    }

    // Knob 0 with Vintage off is an exact bypass: byte-identical to Cream at 0.
    {
        auto cream = makeProcessor();
        auto tube = makeProcessor();
        selectType(*tube, 2);
        for (auto* p : { cream.get(), tube.get() })
        {
            setDrive(*p, 0.0f);
            p->prepareToPlay(sampleRate, blockSize);
        }
        check(sameBytes(render(*cream, 1000.0, 0.5f, 0.2), render(*tube, 1000.0, 0.5f, 0.2)),
              "Tube at knob 0 is an exact bypass");
    }

    // Vintage is full strength at every Drive, knob 0 included: Tube at knob 0 with Vintage on is the
    // shelf alone, the same as Cream at knob 0 with Vintage on; at Mix 0 it is still an exact bypass.
    {
        auto bypassRef = makeProcessor(); // Drive 0, Vintage off: exact bypass
        auto cream = makeProcessor();
        auto tube = makeProcessor();
        auto tubeDry = makeProcessor();
        selectType(*tube, 2);
        selectType(*tubeDry, 2);
        setParam(*tubeDry, "aMix", 0.0f);
        for (auto* p : { bypassRef.get(), cream.get(), tube.get(), tubeDry.get() })
        {
            setDrive(*p, 0.0f);
            setParam(*p, "vintage", p == bypassRef.get() ? 0.0f : 1.0f);
            p->prepareToPlay(sampleRate, blockSize);
        }
        const auto bypass = render(*bypassRef, 8000.0, 0.5f, 0.2);
        const auto tubeOut = render(*tube, 8000.0, 0.5f, 0.2);
        check(worstDifference(bypass, tubeOut, bypass.size() / 2) > 1.0e-2f,
              "Tube applies Vintage at knob 0");
        check(worstDifference(render(*cream, 8000.0, 0.5f, 0.2), tubeOut, bypass.size() / 2) < 1.0e-6f,
              "Tube and Cream apply the same Vintage shelf at knob 0");
        // Compared after the start-up smoothing of the parameters has settled.
        const auto dryOut = render(*tubeDry, 8000.0, 0.5f, 0.2);
        check(worstDifference(bypass, dryOut, bypass.size() / 2) <= 0.0f, "Tube at Mix 0 is an exact bypass with Vintage on");
    }

    // Continuity: 0 -> 0.1 dB changes the output only slightly (no colour snapping in).
    for (float vintage : { 0.0f, 1.0f })
        for (float autoGain : { 0.0f, 1.0f })
        {
            std::vector<float> out[2];
            const float knobs[] { 0.0f, 0.1f };
            for (int k = 0; k < 2; ++k)
            {
                auto p = makeProcessor();
                selectType(*p, 2);
                setDrive(*p, knobs[k]);
                setParam(*p, "vintage", vintage);
                setParam(*p, "autoGain", autoGain);
                p->prepareToPlay(sampleRate, blockSize);
                out[k] = render(*p, 220.0, 0.4f, 0.35);
            }
            const auto worst = worstDifference(out[0], out[1], out[0].size() / 2);
            check(worst < 0.002f, "Tube is continuous from knob 0 to 0.1 dB");
            if (worst >= 0.002f)
                std::printf("  (vintage %.0f, autogain %.0f: peak difference %.5f)\n", vintage, autoGain, worst);
        }

    // Vintage applies to Tube like the other types: it changes the top end of the wet signal.
    {
        std::vector<float> out[2];
        for (int v = 0; v < 2; ++v)
        {
            auto p = makeProcessor();
            selectType(*p, 2);
            setDrive(*p, 12.0f);
            setParam(*p, "vintage", static_cast<float>(v));
            p->prepareToPlay(sampleRate, blockSize);
            out[v] = render(*p, 3000.0, 0.5f, 0.2);
        }
        check(worstDifference(out[0], out[1], out[0].size() / 2) > 1.0e-3f, "Vintage changes Tube");
    }

    // Bounded and finite at every oversampling factor with hot input, and decays to silence.
    for (float os : { 0.0f, 1.0f, 2.0f, 3.0f })
        for (float vintage : { 0.0f, 1.0f })
        {
            auto p = makeProcessor();
            selectType(*p, 2);
            setDrive(*p, 18.0f);
            setParam(*p, "inputTrim", 12.0f);
            setParam(*p, "vintage", vintage);
            setParam(*p, "osRealtime", os);
            p->prepareToPlay(sampleRate, blockSize);
            const auto hot = render(*p, 50.0, 1.0f, 0.5);
            auto peak = 0.0f;
            auto finite = true;
            for (auto v : hot)
            {
                finite = finite && std::isfinite(v);
                peak = std::fmax(peak, std::abs(v));
            }
            check(finite && peak < 4.0f, "hot input through Tube stays bounded at every oversampling factor");
            // The circuit's 1 Hz corrective high-passes settle slowly after an overload (about 2 s to below 1e-3),
            // so look 2.9-3 s after the burst.
            const auto tail = render(*p, 50.0, 0.0f, 3.0);
            auto last = 0.0f;
            for (size_t i = tail.size() - 4800; i < tail.size(); ++i)
                last = std::fmax(last, std::abs(tail[i]));
            check(std::isfinite(last) && last < 1.0e-4f, "Tube state decays to silence");
            std::printf("tube OS %.0f vintage %.0f: peak %.3f, tail %.3g\n", os, vintage, peak, last);
        }

    // No DC offset on the output at full drive. The sub-audio high-passes ring for a few hundred ms after the
    // start (a slow settling wave, not a static offset), so average over 2-3 s.
    {
        auto p = makeProcessor();
        selectType(*p, 2);
        setDrive(*p, 18.0f);
        const auto out = render(*p, 110.0, 0.9f, 3.0);
        auto sum = 0.0;
        const auto from = out.size() * 2 / 3;
        for (auto i = from; i < out.size(); ++i)
            sum += out[i];
        const auto offset = std::abs(sum / static_cast<double>(out.size() - from));
        std::printf("tube DC offset at full drive (2-3 s): %.3g\n", offset);
        check(offset < 2.0e-3, "Tube leaves no DC offset");
    }

    // Autogain uses the Tube model's own table: wet level with autogain on / off at 100% mix tracks
    // TubeModel::autoGainForKnob. The Drive ramps up from 0 after prepare (20 ms smoothing) and the compensation rises
    // toward the table value with its rise slew (one-pole, tube::compRiseMs = 15 ms), so compare from 0.5 s, when the
    // slew has settled.
    {
        std::vector<float> out[2];
        for (int on = 0; on < 2; ++on)
        {
            auto p = makeProcessor();
            selectType(*p, 2);
            setDrive(*p, 12.0f);
            setParam(*p, "autoGain", static_cast<float>(on));
            p->prepareToPlay(sampleRate, blockSize);
            out[on] = render(*p, 220.0, 0.3f, 0.8);
        }
        const auto expected = bqt::TubeModel::autoGainForKnob(12.0f);
        auto worst = 0.0f;
        for (auto i = static_cast<size_t>(0.5 * sampleRate); i < out[0].size(); ++i)
            worst = std::fmax(worst, std::abs(out[1][i] - out[0][i] * expected));
        check(worst < 1.0e-5f, "Tube autogain applies TubeModel::autoGainForKnob");
    }

    // Type changes into and out of Tube go through the structural fade: click-free, bounded silence,
    // at small and large host blocks.
    for (const auto& [from, to] : { std::pair<int, int> { 0, 2 }, { 1, 2 }, { 2, 0 }, { 2, 1 } })
        for (int hostBlock : { 256, 2048 })
        {
            BqtAudioProcessor p;
            p.setPlayConfigDetails(2, 2, sampleRate, hostBlock);
            selectType(p, from);
            setDrive(p, 9.0f);
            setParam(p, "aHighGain", 4.0f);
            p.prepareToPlay(sampleRate, hostBlock);
            juce::AudioBuffer<float> buffer(2, hostBlock);
            juce::MidiBuffer midi;
            std::vector<float> out;
            auto phase = 0.0;
            for (int done = 0; done < static_cast<int>(sampleRate * 0.5); done += hostBlock)
            {
                if (done >= static_cast<int>(sampleRate * 0.2) && done < static_cast<int>(sampleRate * 0.2) + hostBlock)
                    selectType(p, to);
                for (int i = 0; i < hostBlock; ++i)
                {
                    const auto v = 0.5f * static_cast<float>(std::sin(phase));
                    buffer.setSample(0, i, v);
                    buffer.setSample(1, i, v);
                    phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
                }
                p.processBlock(buffer, midi);
                for (int i = 0; i < hostBlock; ++i)
                    out.push_back(buffer.getSample(0, i));
            }
            size_t longest = 0, run = 0;
            for (auto v : out)
            {
                run = std::abs(v) < 1.0e-6f ? run + 1 : 0;
                longest = std::max(longest, run);
            }
            const auto step = worstStep(out);
            check(step < 0.05f, "switching to or from Tube is click-free");
            check(static_cast<double>(longest) < 0.006 * sampleRate, "switching to or from Tube is a short fade");
            std::printf("tube switch %d->%d @%d: worst step %.4f, longest silence %zu\n", from, to, hostBlock, step, longest);
        }

    // A fast downward Drive sweep (18 -> 2 dB over 0.2 s, a new host target every 64 samples, each restarting the
    // processor's 20 ms Drive smoothing; autogain on with its rise slew) on silence and on a 220 Hz sine at 0.5. The release
    // limits (fast downward sweep): with silence the output stays
    // below -80 dBFS; with the sine the 50 ms RMS level never exceeds the louder of the two ends held (Drive 18 and 2
    // from the start) by more than 0.1 dB, and the sample peak from the start of the sweep to 20 ms after its end
    // exceeds the louder held end's peak by at most 0.5 dB.
    {
        constexpr int hostBlock = 64;
        const auto lead = static_cast<size_t>(0.5 * sampleRate) / hostBlock * hostBlock; // settle at the start Drive
        const auto sweepBlocks = static_cast<int>(0.2 * sampleRate) / hostBlock;
        const auto totalBlocks = sweepBlocks + static_cast<int>(1.0 * sampleRate) / hostBlock;
        // mode 0: the sweep; 1: Drive 18 held; 2: Drive 2 held. Channel 0 of the output from the start.
        const auto run = [&](float os, float amplitude, int mode)
        {
            auto p = makeProcessor();
            selectType(*p, 2);
            setDrive(*p, mode == 2 ? 2.0f : 18.0f);
            setParam(*p, "osRealtime", os);
            p->prepareToPlay(sampleRate, blockSize);
            std::vector<float> out;
            auto phase = 0.0;
            juce::AudioBuffer<float> buffer(2, hostBlock);
            juce::MidiBuffer midi;
            const auto leadBlocks = static_cast<int>(lead) / hostBlock;
            for (int b = 0; b < leadBlocks + totalBlocks; ++b)
            {
                if (mode == 0 && b >= leadBlocks)
                {
                    const auto u = static_cast<float>(std::min(b - leadBlocks, sweepBlocks)) / static_cast<float>(sweepBlocks);
                    setDrive(*p, 18.0f - 16.0f * u);
                }
                for (int i = 0; i < hostBlock; ++i)
                {
                    const auto x = amplitude * static_cast<float>(std::sin(phase));
                    buffer.setSample(0, i, x);
                    buffer.setSample(1, i, x);
                    phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
                }
                p->processBlock(buffer, midi);
                for (int i = 0; i < hostBlock; ++i)
                    out.push_back(buffer.getSample(0, i));
            }
            return out;
        };
        const auto peakIn = [](const std::vector<float>& y, size_t from, size_t to)
        {
            auto peak = 0.0f;
            for (auto i = from; i < std::min(to, y.size()); ++i)
                peak = std::fmax(peak, std::isfinite(y[i]) ? std::abs(y[i]) : 1.0e9f);
            return static_cast<double>(peak);
        };
        // 50 ms RMS level (dB), centred box, as the reference's trajectory.env.
        const auto envelope = [](const std::vector<float>& y)
        {
            const auto n = static_cast<size_t>(0.05 * sampleRate);
            std::vector<double> prefix(y.size() + 1, 0.0), e(y.size());
            for (size_t i = 0; i < y.size(); ++i)
                prefix[i + 1] = prefix[i] + static_cast<double>(y[i]) * static_cast<double>(y[i]);
            for (size_t i = 0; i < y.size(); ++i)
            {
                const auto lo = i >= (n - 1) / 2 ? i - (n - 1) / 2 : 0;
                const auto hi = std::min(y.size(), i + (n - 1) / 2 + 1);
                e[i] = 10.0 * std::log10((prefix[hi] - prefix[lo]) / static_cast<double>(n) + 1.0e-20);
            }
            return e;
        };
        auto worstEnvDb = -100.0, worstPeakDb = -100.0, worstSilence = 0.0;
        for (float os : { 0.0f, 3.0f }) // oversampling Off and 8x (a control block spans 128 samples there)
        {
            const auto silence = peakIn(run(os, 0.0f, 0), lead, std::numeric_limits<size_t>::max());
            worstSilence = std::fmax(worstSilence, silence);
            check(silence < 1.0e-4, "a fast Drive sweep on silence stays below -80 dBFS");
            const auto y = run(os, 0.5f, 0), y18 = run(os, 0.5f, 1), y2 = run(os, 0.5f, 2);
            const auto e = envelope(y), e18 = envelope(y18), e2 = envelope(y2);
            auto envDb = -100.0;
            for (auto i = lead - static_cast<size_t>(0.05 * sampleRate); i + static_cast<size_t>(0.1 * sampleRate) < y.size(); ++i)
                envDb = std::fmax(envDb, e[i] - std::fmax(e18[i], e2[i]));
            const auto end = lead + static_cast<size_t>((0.2 + 0.02) * sampleRate);
            const auto peakDb = 20.0 * std::log10(peakIn(y, lead, end) / std::fmax(peakIn(y18, lead, end), peakIn(y2, lead, end)));
            worstEnvDb = std::fmax(worstEnvDb, envDb);
            worstPeakDb = std::fmax(worstPeakDb, peakDb);
            std::printf("tube Drive sweep 18->2 dB in 0.2 s, OS index %.0f: silence peak %.3g; 220 Hz at 0.5: level %+.3f dB, "
                        "sample peak %+.3f dB over the louder held end\n", os, silence, envDb, peakDb);
            check(envDb <= 0.1, "a fast Drive sweep: 50 ms level at most 0.1 dB over the louder held end");
            check(peakDb <= 0.5, "a fast Drive sweep: sample peak during the move at most 0.5 dB over the louder held end");
        }
        // Measured (release data, OS Off / 8x): level +0.004 / +0.004 dB (bound 0.1 dB), sample peak +0.182 / +0.185 dB
        // (bound 0.5 dB), silence peak 4.4e-7 / 4.5e-7 (bound 1e-4).
        std::printf("tube Drive sweep worst: level %+.3f dB, sample peak %+.3f dB, silence %.3g\n", worstEnvDb, worstPeakDb,
                    worstSilence);
    }

    // When the wet path stops (Mix 0, or Drive 0 with Vintage off) Tube's circuit restarts from rest, as in the
    // reference (knob 0 bypasses and clears it), so re-entry never replays charge left from before the stop.
    {
        // Mix down to 0 while a hot tone plays, the tone stops, then Mix comes back on silence: silence.
        for (int hostBlock : { 16, 256 })
        {
            BqtAudioProcessor p;
            p.setPlayConfigDetails(2, 2, sampleRate, hostBlock);
            selectType(p, 2);
            setDrive(p, 18.0f);
            setParam(p, "autoGain", 1.0f);
            p.prepareToPlay(sampleRate, hostBlock);
            std::vector<float> out;
            auto phase = 0.0;
            renderSine(p, hostBlock, static_cast<int>(sampleRate), 0.5f, phase, out);
            setParam(p, "aMix", 0.0f);
            setParam(p, "bMix", 0.0f);
            renderSine(p, hostBlock, static_cast<int>(0.1 * sampleRate), 0.5f, phase, out);
            renderSine(p, hostBlock, static_cast<int>(0.5 * sampleRate), 0.0f, phase, out);
            setParam(p, "aMix", 100.0f);
            setParam(p, "bMix", 100.0f);
            out.clear();
            renderSine(p, hostBlock, static_cast<int>(0.5 * sampleRate), 0.0f, phase, out);
            auto peak = 0.0f;
            for (auto v : out)
                peak = std::fmax(peak, std::isfinite(v) ? std::abs(v) : 1.0e9f);
            std::printf("tube Mix 0 re-entry on silence @%d: peak %.3g\n", hostBlock, peak);
            check(peak < 1.0e-5f, "Tube re-entering from Mix 0 on silence is silent (< -100 dBFS)");
        }

        // Drive 18 -> 0 (the ramp at 16-sample blocks never hands the model knob 0), then back up: the same as a
        // processor that sat at Drive 0 all along.
        for (int hostBlock : { 16, 256 })
        {
            BqtAudioProcessor used, fresh;
            for (auto* p : { &used, &fresh })
            {
                p->setPlayConfigDetails(2, 2, sampleRate, hostBlock);
                selectType(*p, 2);
                setDrive(*p, p == &used ? 18.0f : 0.0f);
                setParam(*p, "autoGain", 1.0f);
                p->prepareToPlay(sampleRate, hostBlock);
            }
            std::vector<float> out[2];
            double phase[2] {};
            BqtAudioProcessor* ps[2] { &used, &fresh };
            for (int k = 0; k < 2; ++k)
                renderSine(*ps[k], hostBlock, static_cast<int>(sampleRate), 0.5f, phase[k], out[k]);
            setDrive(used, 0.0f);
            for (int k = 0; k < 2; ++k)
            {
                renderSine(*ps[k], hostBlock, static_cast<int>(0.2 * sampleRate), 0.5f, phase[k], out[k]);
                out[k].clear();
                setDrive(*ps[k], 18.0f);
                renderSine(*ps[k], hostBlock, static_cast<int>(0.3 * sampleRate), 0.5f, phase[k], out[k]);
            }
            const auto worst = worstDifference(out[0], out[1], 0);
            std::printf("tube Drive 18->0->18 re-entry vs fresh @%d: worst difference %.3g\n", hostBlock, worst);
            check(worst < 1.0e-6f, "Tube re-entering from Drive 0 matches a fresh processor");
        }
    }

}

// Re-preparing at another sample rate and block size resets Tube completely: the output equals a fresh
// processor's at that configuration. The reported latency is the same for every type, Drive 0 included.
void runPrepareTests()
{
    const auto renderAt = [](BqtAudioProcessor& p, double rate, int block, double seconds)
    {
        std::vector<float> out;
        juce::AudioBuffer<float> buffer(2, block);
        juce::MidiBuffer midi;
        auto phase = 0.0;
        for (int done = 0; done < static_cast<int>(rate * seconds); done += block)
        {
            for (int i = 0; i < block; ++i)
            {
                const auto v = 0.5f * static_cast<float>(std::sin(phase));
                buffer.setSample(0, i, v);
                buffer.setSample(1, i, 0.7f * v);
                phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / rate;
            }
            p.processBlock(buffer, midi);
            for (int i = 0; i < block; ++i)
                out.push_back(buffer.getSample(0, i));
        }
        return out;
    };
    const auto configure = [](BqtAudioProcessor& p, double rate, int block)
    {
        p.setPlayConfigDetails(2, 2, rate, block);
        p.prepareToPlay(rate, block);
    };

    for (const auto& [rate, block] : { std::pair<double, int> { 96000.0, 512 }, { 44100.0, 64 } })
    {
        BqtAudioProcessor used, fresh;
        for (auto* p : { &used, &fresh })
        {
            selectType(*p, 2);
            setDrive(*p, 14.0f);
        }
        configure(used, sampleRate, blockSize);
        renderAt(used, sampleRate, blockSize, 0.2);
        configure(used, rate, block);
        configure(fresh, rate, block);
        check(sameBytes(renderAt(used, rate, block, 0.2), renderAt(fresh, rate, block, 0.2)),
              "re-preparing at another rate and block size resets Tube to a fresh start");
    }

    // The host reports another rate than prepareToPlay was given (the tables are built for prepareToPlay's rate,
    // processing runs at getSampleRate() x factor): Tube must not build a table on the audio thread, and stays
    // finite and bounded at every oversampling factor, including after a structural change re-prepares it.
    for (float os : { 0.0f, 1.0f, 2.0f, 3.0f })
    {
        const auto builds = bqt::TubeModel::ownTableBuilds.load();
        BqtAudioProcessor p;
        selectType(p, 2);
        setDrive(p, 12.0f);
        setParam(p, "osRealtime", os);
        p.setPlayConfigDetails(2, 2, 44100.0, blockSize);
        p.prepareToPlay(sampleRate, blockSize);
        auto out = renderAt(p, 44100.0, blockSize, 0.2);
        setParam(p, "vintage", 1.0f);
        const auto more = renderAt(p, 44100.0, blockSize, 0.2);
        out.insert(out.end(), more.begin(), more.end());
        auto bounded = true;
        for (auto v : out)
            bounded = bounded && std::isfinite(v) && std::abs(v) < 4.0f;
        check(bounded, "Tube stays bounded when the host rate differs from prepareToPlay's");
        check(bqt::TubeModel::ownTableBuilds.load() == builds,
              "a host rate mismatch never builds a Tube table on the audio thread");
    }

    for (float os : { 0.0f, 1.0f, 2.0f, 3.0f })
    {
        int latency[2][3] {};
        for (int drive = 0; drive < 2; ++drive)
            for (int type = 0; type < 3; ++type)
            {
                BqtAudioProcessor p;
                selectType(p, type);
                setDrive(p, drive == 0 ? 0.0f : 18.0f);
                setParam(p, "osRealtime", os);
                configure(p, sampleRate, blockSize);
                renderAt(p, sampleRate, blockSize, 0.05);
                latency[drive][type] = p.getLatencySamples();
            }
        auto same = true;
        for (const auto& row : latency)
            for (auto value : row)
                same = same && value == latency[0][0];
        check(same, "latency is the same for every type and at Drive 0");
    }
}

void runStateTests()
{
    // Round trip: satTube survives get -> set and the restored processor sounds the same.
    {
        auto source = makeProcessor();
        selectType(*source, 2);
        setDrive(*source, 10.0f);
        auto xml = savedStateXml(*source);
        check(xml != nullptr && findParamChild(*xml, "satTube") != nullptr, "saved state carries satTube");
        auto target = makeProcessor();
        loadStateXml(*target, *xml);
        check(choiceValue(*target, "satTube") == 1, "satTube round-trips through host state");
        source->prepareToPlay(sampleRate, blockSize);
        target->prepareToPlay(sampleRate, blockSize);
        check(sameBytes(render(*source, 110.0, 0.6f, 0.1), render(*target, 110.0, 0.6f, 0.1)),
              "restored Tube state renders identically");
    }

    // An old session (no satTube node) loads as its Cream or Grit, unchanged, even into a processor
    // that currently has Tube on.
    for (int type : { 0, 1 })
    {
        auto source = makeProcessor();
        selectType(*source, type);
        setDrive(*source, 12.0f);
        auto xml = savedStateXml(*source);
        xml->removeChildElement(findParamChild(*xml, "satTube"), true);
        xml->setAttribute("bqstStateVersion", 3);
        auto target = makeProcessor();
        selectType(*target, 2);
        loadStateXml(*target, *xml);
        check(choiceValue(*target, "satTube") == 0, "an old session without satTube loads with Tube off");
        check(choiceValue(*target, "aSatType") == type, "an old session keeps its SatType");
        source->prepareToPlay(sampleRate, blockSize);
        target->prepareToPlay(sampleRate, blockSize);
        check(sameBytes(render(*source, 110.0, 0.6f, 0.1), render(*target, 110.0, 0.6f, 0.1)),
              "an old Cream/Grit session renders as before");
    }
}

void runPresetTests()
{
    auto processor = makeProcessor();
    BqtPresetManager presets(processor->state());

    // Factory presets: the Tube ones turn Tube on; any other preset afterwards turns it off again.
    int tubePresets = 0;
    for (int i = 0; i < presets.getPresets().size() && presets.getPresets()[i].factory; ++i)
    {
        presets.loadPreset(i);
        const auto name = presets.getPresets()[i].name;
        const auto isTube = name.startsWith("Bloom");
        tubePresets += isTube ? 1 : 0;
        check(choiceValue(*processor, "satTube") == (isTube ? 1 : 0),
              "factory presets set satTube exactly when they are Tube presets");
    }
    check(tubePresets >= 1, "there is at least one Tube factory preset");

    // User presets: written with satTube; an old preset without it loads with Tube off.
    const auto overrideDirectory = juce::SystemStats::getEnvironmentVariable("BQST_TEST_PRESET_DIR", {});
    const auto root = overrideDirectory.isEmpty() ? juce::File::getSpecialLocation(juce::File::tempDirectory)
                                                  : juce::File(overrideDirectory);
    const auto directory = root.getChildFile("BqstTubeTests-" + juce::String::toHexString(juce::Random::getSystemRandom().nextInt64()));
    check(directory.createDirectory().wasOk(), "tube preset test directory is writable");

    selectType(*processor, 2);
    setDrive(*processor, 7.0f);
    const auto written = directory.getChildFile("tube.bqstpreset");
    check(presets.saveUserPreset(written), "a Tube user preset saves");
    if (auto xml = juce::parseXML(written))
        check(findParamChild(*xml, "satTube") != nullptr, "user presets carry satTube");
    selectType(*processor, 0);
    check(presets.loadPresetFile(written) && choiceValue(*processor, "satTube") == 1, "a Tube user preset recalls Tube");

    juce::XmlElement old(processor->state().state.getType());
    old.setAttribute("bqstPresetVersion", 2);
    for (const auto& [id, value] : { std::pair<const char*, const char*> { "aSatType", "1" }, { "bSatType", "1" }, { "aDrive", "6" } })
    {
        auto* child = old.createNewChildElement("PARAM");
        child->setAttribute("id", id);
        child->setAttribute("value", value);
    }
    const auto oldFile = directory.getChildFile("old.bqstpreset");
    old.writeTo(oldFile);
    check(presets.loadPresetFile(oldFile) && choiceValue(*processor, "satTube") == 0
              && choiceValue(*processor, "aSatType") == 1,
          "an old preset without satTube loads as before (Grit, Tube off)");

    directory.deleteRecursively();
}
// Tube's control blocks (knob updates, compensation slew and ramp) are fixed in host time, independent of how the
// host splits the audio into blocks: a Drive move rendered in blocks of 16, 17, 31, 1, 256 or a varying sequence gives
// the same output, and the compensation (autogain on / off) moves smoothly for every partition.
void runPartitionTests()
{
    const auto renderBlocks = [](BqtAudioProcessor& p, const std::vector<int>& blocks, int samples)
    {
        std::vector<float> out;
        juce::AudioBuffer<float> buffer(2, blockSize);
        juce::MidiBuffer midi;
        auto phase = 0.0;
        size_t next = 0;
        for (int done = 0; done < samples;)
        {
            const auto count = juce::jmin(blocks[next++ % blocks.size()], samples - done);
            buffer.setSize(2, count, false, false, true);
            for (int i = 0; i < count; ++i)
            {
                const auto v = 0.3f * static_cast<float>(std::sin(phase));
                buffer.setSample(0, i, v);
                buffer.setSample(1, i, v);
                phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
            }
            p.processBlock(buffer, midi);
            for (int i = 0; i < count; ++i)
                out.push_back(buffer.getSample(0, i));
            done += count;
        }
        return out;
    };
    // Drive 0 -> `to` from the first sample (prepareToPlay starts the Drive smoother at 0), `samples` long.
    const auto renderMove = [&](float os, bool autoGain, float to, const std::vector<int>& blocks, int samples = 12000)
    {
        auto p = makeProcessor();
        selectType(*p, 2);
        setParam(*p, "osRealtime", os);
        setParam(*p, "autoGain", autoGain ? 1.0f : 0.0f);
        p->prepareToPlay(sampleRate, blockSize);
        setDrive(*p, to);
        return renderBlocks(*p, blocks, samples);
    };
    // Largest step (dB) of the per-sample compensation between adjacent samples, read as output(autogain on) /
    // output(autogain off) where the signal is clear of its zero crossings.
    const auto worstCompStep = [](const std::vector<float>& on, const std::vector<float>& off)
    {
        auto worst = 0.0;
        for (size_t i = 1; i < on.size(); ++i)
            if (std::abs(off[i]) > 1.0e-2f && std::abs(off[i - 1]) > 1.0e-2f)
            {
                const auto a = 20.0 * std::log10(std::abs(static_cast<double>(on[i - 1]) / off[i - 1]));
                const auto b = 20.0 * std::log10(std::abs(static_cast<double>(on[i]) / off[i]));
                worst = std::fmax(worst, std::isfinite(a - b) ? std::abs(a - b) : 1.0e9);
            }
        return worst;
    };

    const std::vector<std::vector<int>> partitions { { 17 }, { 31 }, { 1 }, { 256 }, { 64 },
                                                     { 1, 17, 64, 3, 256, 16, 31, 100, 2, 255, 5 } };
    for (float os : { 0.0f, 1.0f })
    {
        const auto onRef = renderMove(os, true, 18.0f, { 16 });
        const auto offRef = renderMove(os, false, 18.0f, { 16 });
        const auto refStep = worstCompStep(onRef, offRef);
        auto identical = true;
        auto worstRatio = 0.0;
        for (const auto& blocks : partitions)
        {
            const auto on = renderMove(os, true, 18.0f, blocks);
            const auto off = renderMove(os, false, 18.0f, blocks);
            identical = identical && sameBytes(on, onRef) && sameBytes(off, offRef);
            const auto step = worstCompStep(on, off);
            worstRatio = std::fmax(worstRatio, step / refStep);
            std::printf("tube partition os %.0f first block %d: worst compensation step %.4f dB (16-sample blocks %.4f dB)\n",
                        os, blocks.front(), step, refStep);
        }
        check(identical, "a Drive move through Tube gives the same output for every host block partition");
        check(worstRatio < 1.5, "Tube's compensation moves as smoothly for any host block partition as for 16-sample blocks");

        // Held Drive: every partition gives the same output and, once the Drive smoother and the rise slew have
        // settled, the compensation is the table value.
        const auto heldOn = renderMove(os, true, 9.0f, { 16 }, 36000);
        const auto heldOff = renderMove(os, false, 9.0f, { 16 }, 36000);
        auto heldIdentical = true;
        for (const auto& blocks : partitions)
            heldIdentical = heldIdentical && sameBytes(renderMove(os, true, 9.0f, blocks, 36000), heldOn);
        const auto g = static_cast<double>(bqt::TubeModel::autoGainForKnob(9.0f));
        auto worstGain = 0.0;
        for (size_t i = 24000; i < heldOn.size(); ++i)
            if (std::abs(heldOff[i]) > 1.0e-2f)
                worstGain = std::fmax(worstGain, std::abs(static_cast<double>(heldOn[i]) / heldOff[i] / g - 1.0));
        std::printf("tube partition os %.0f held Drive 9: identical %d, worst gain error vs table %.3g\n", os, heldIdentical ? 1 : 0, worstGain);
        check(heldIdentical && worstGain < 1.0e-5,
              "with the Drive held Tube's compensation is the table value for every host block partition");
    }
}
} // namespace

int runTubeTests()
{
    runPartitionTests();
    runLayoutTests();
    runSoundTests();
    runPrepareTests();
    runStateTests();
    runPresetTests();
    if (tubeFailures == 0)
        std::printf("Tube tests passed.\n");
    return tubeFailures;
}

// Chain-level tests: these drive the real BqtAudioProcessor through processBlock.
//
// tests/dsp_tests.cpp covers the pure helpers in BqtDsp.h and deliberately does not link JUCE.
// That left the actual processing chain untested, which is how the drive -> 0 coloration step
// hid for so long: the bare curve function really does return its input at zero drive, so the
// "zero-drive bypass" assertion passed while the chain around it snapped roughly 1.9 dB of tilt
// into place the instant drive left zero. Everything here exercises the chain, not the helpers.

#include "../src/BqtEditorLogic.h"
#include "../src/BqtEditorSize.h"
#include "../src/BqtPresetManager.h"
#include "../src/PluginProcessor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <vector>

int runGritPrecisionTests();
int runTubeTests();
int runDriveSweepTests();
int runDriveJumpTests();
int runCompareTests();

namespace
{
int failures = 0;

void check(bool condition, const char* what)
{
    if (! condition)
    {
        std::printf("FAIL: %s\n", what);
        ++failures;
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

// Runs `seconds` of a sine through the processor and returns the output of the left channel.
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

std::unique_ptr<BqtAudioProcessor> makeProcessor()
{
    auto processor = std::make_unique<BqtAudioProcessor>();
    processor->setPlayConfigDetails(2, 2, sampleRate, blockSize);
    processor->prepareToPlay(sampleRate, blockSize);
    return processor;
}

double rms(const std::vector<float>& samples, size_t from)
{
    auto sum = 0.0;
    for (auto i = from; i < samples.size(); ++i)
        sum += static_cast<double>(samples[i]) * samples[i];
    return std::sqrt(sum / static_cast<double>(samples.size() - from));
}

double mean(const std::vector<float>& samples, size_t from)
{
    auto sum = 0.0;
    for (auto i = from; i < samples.size(); ++i)
        sum += samples[i];
    return sum / static_cast<double>(samples.size() - from);
}

// ============================================================================================
// State and preset persistence tests (host state round trip, factory and user presets).
// Kept in their own block, called once from main, so they stay apart from the DSP tests.
// ============================================================================================

const auto& workflowParameterIds = bqt::workflowParameterIds();

juce::Array<juce::RangedAudioParameter*> rangedParameters(BqtAudioProcessor& processor)
{
    juce::Array<juce::RangedAudioParameter*> result;
    for (auto* p : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p))
            result.add(ranged);
    return result;
}

float plainValue(BqtAudioProcessor& processor, const juce::String& id)
{
    auto* parameter = processor.state().getParameter(id);
    jassert(parameter != nullptr);
    return parameter->convertFrom0to1(parameter->getValue());
}

bool isAtDefault(BqtAudioProcessor& processor, const juce::String& id)
{
    auto* parameter = processor.state().getParameter(id);
    return parameter != nullptr && std::abs(parameter->getValue() - parameter->getDefaultValue()) < 1.0e-6f;
}

// Moves every parameter to a distinct non-default position. `seed` varies the pattern so two
// processors can be put in different states. Discrete parameters snap via the range.
void scrambleParameters(BqtAudioProcessor& processor, int seed)
{
    auto index = 0;
    for (auto* ranged : rangedParameters(processor))
    {
        // Snap through the range: AudioParameterBool keeps an unsnapped normalised value as-is.
        const auto raw = std::fmod(0.137f * static_cast<float>(index + 1 + seed * 7) + 0.21f, 1.0f);
        auto snapped = ranged->convertTo0to1(ranged->convertFrom0to1(raw));
        if (std::abs(snapped - ranged->getDefaultValue()) < 1.0e-6f)
            snapped = ranged->getDefaultValue() < 0.5f ? 1.0f : 0.0f;
        ranged->setValueNotifyingHost(snapped);
        ++index;
    }
}

bool parametersMatch(BqtAudioProcessor& a, BqtAudioProcessor& b, const juce::StringArray& skip = {})
{
    auto same = true;
    for (auto* ranged : rangedParameters(a))
    {
        const auto id = ranged->getParameterID();
        if (skip.contains(id))
            continue;
        auto* other = b.state().getParameter(id);
        same = same && other != nullptr && std::abs(ranged->getValue() - other->getValue()) < 1.0e-6f;
        if (other != nullptr && std::abs(ranged->getValue() - other->getValue()) >= 1.0e-6f)
            std::printf("  (%s: %.4f vs %.4f)\n", id.toRawUTF8(), ranged->getValue(), other->getValue());
    }
    return same;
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

void runStateTests()
{
    // Every historical choice (and absent/invalid choices) now recalls the current Grit.
    // Compare rendered bytes, including smoothing/structural startup, rather than only params.
    for (int version : { 0, 1, 2, 3 })
        for (const char* revision : { "", "0", "1", "2", "-99", "99", "nan" })
            for (float vintage : { 0.f, 1.f })
            {
                auto source = makeProcessor();
                setParam(*source, "aSatType", 1.f);
                setParam(*source, "bSatType", 1.f);
                setParam(*source, "aDrive", 12.f);
                setParam(*source, "bDrive", 12.f);
                setParam(*source, "vintage", vintage);
                check(source->state().getParameter("gritRevision") == nullptr, "Grit Model host parameter is removed");
                auto xml = savedStateXml(*source);
                xml->setAttribute("bqstStateVersion", version);
                if (*revision != '\0')
                {
                    auto* child = xml->createNewChildElement("PARAM");
                    child->setAttribute("id", "gritRevision");
                    child->setAttribute("value", revision);
                }
                auto target = makeProcessor();
                loadStateXml(*target, *xml);
                // Both start from the same freshly prepared state, with identical settings.
                source->prepareToPlay(sampleRate, blockSize);
                target->prepareToPlay(sampleRate, blockSize);
                const auto expected = render(*source, 110., .6f, .1);
                const auto actual = render(*target, 110., .6f, .1);
                check(actual.size() == expected.size()
                          && std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(float)) == 0,
                      "old Grit state renders byte-identically to fresh current Grit");
                auto resaved = savedStateXml(*target);
                check(resaved->getIntAttribute("bqstStateVersion") == 3, "state writes v3");
                check(findParamChild(*resaved, "gritRevision") == nullptr, "state discards obsolete Grit revision");
            }
    // Host state round trip: every parameter survives get -> set into a fresh processor.
    {
        auto source = makeProcessor();
        scrambleParameters(*source, 0);
        juce::MemoryBlock block;
        source->getStateInformation(block);

        auto target = makeProcessor();
        target->setStateInformation(block.getData(), static_cast<int>(block.getSize()));
        check(parametersMatch(*source, *target), "host state round-trips every parameter");
    }

    // Non-finite values in host state are stripped: the parameter gets its default, never NaN.
    {
        auto source = makeProcessor();
        auto xml = savedStateXml(*source);
        check(xml != nullptr, "host state parses as XML");
        if (xml != nullptr)
        {
            findParamChild(*xml, "aDrive")->setAttribute("value", "nan");
            findParamChild(*xml, "bMix")->setAttribute("value", "inf");
            findParamChild(*xml, "aSatType")->setAttribute("value", "-inf");

            auto target = makeProcessor();
            scrambleParameters(*target, 1);
            loadStateXml(*target, *xml);

            check(isAtDefault(*target, "aDrive") && isAtDefault(*target, "bMix") && isAtDefault(*target, "aSatType"),
                  "non-finite host state values fall back to the parameter default");

            auto allFinite = true;
            for (auto* ranged : rangedParameters(*target))
                allFinite = allFinite && std::isfinite(ranged->getValue())
                         && std::isfinite(ranged->convertFrom0to1(ranged->getValue()));
            check(allFinite, "no NaN/Inf reaches a parameter from host state");
        }
    }

    // State missing some parameters: those get their defaults, not the previous session's value.
    {
        auto source = makeProcessor();
        scrambleParameters(*source, 0);
        auto xml = savedStateXml(*source);
        if (xml != nullptr)
        {
            const juce::StringArray dropped { "aDrive", "vintage", "bHighFreq", "osRender" };
            for (const auto& id : dropped)
                xml->removeChildElement(findParamChild(*xml, id), true);

            auto target = makeProcessor();
            scrambleParameters(*target, 2);
            loadStateXml(*target, *xml);

            auto droppedDefault = true;
            for (const auto& id : dropped)
                droppedDefault = droppedDefault && isAtDefault(*target, id);
            check(droppedDefault, "parameters missing from host state load their defaults");
            check(parametersMatch(*source, *target, dropped), "parameters present in host state still load");
        }
    }

    // A foreign root tag is rejected outright; the current state is left unchanged.
    {
        auto source = makeProcessor();
        auto xml = savedStateXml(*source);
        if (xml != nullptr)
        {
            xml->setTagName("NOTBQST");
            findParamChild(*xml, "aDrive")->setAttribute("value", 12.0);

            auto target = makeProcessor();
            scrambleParameters(*target, 3);
            auto reference = makeProcessor();
            scrambleParameters(*reference, 3);
            loadStateXml(*target, *xml);
            check(parametersMatch(*reference, *target), "host state with a foreign root tag is rejected");
        }
    }
}

void runFactoryPresetTests()
{
    // setParameter silently ignores unknown IDs, so a typo in factoryPresets[] would ship unnoticed.
    auto processor = makeProcessor();
    const auto ids = BqtPresetManager::getFactoryPresetParameterIds();
    check(! ids.isEmpty(), "factory presets reference parameters");
    for (const auto& id : ids)
    {
        const auto exists = processor->state().getParameter(id) != nullptr;
        check(exists, "every factory preset parameter ID exists in the layout");
        if (! exists)
            std::printf("  (unknown factory preset parameter '%s')\n", id.toRawUTF8());
        check(! workflowParameterIds.contains(id), "factory presets do not set workflow parameters");
    }
}

void writePresetFile(const juce::File& file, const juce::String& rootTag, int version,
                     std::initializer_list<std::pair<const char*, const char*>> params)
{
    juce::XmlElement xml(rootTag);
    if (version >= 0)
        xml.setAttribute("bqstPresetVersion", version);
    for (const auto& [id, value] : params)
    {
        auto* child = xml.createNewChildElement("PARAM");
        child->setAttribute("id", id);
        child->setAttribute("value", value);
    }
    xml.writeTo(file);
}

void runUserPresetTests()
{
    const auto overrideDirectory = juce::SystemStats::getEnvironmentVariable("BQST_TEST_PRESET_DIR", {});
    const auto testRoot = overrideDirectory.isEmpty()
        ? juce::File::getSpecialLocation(juce::File::tempDirectory) : juce::File(overrideDirectory);
    const auto directory = testRoot.getChildFile("BqstChainTests-" + juce::String::toHexString(juce::Random::getSystemRandom().nextInt64()));
    check(directory.createDirectory().wasOk(), "preset test directory is writable");

    // Round trip: musical parameters travel; workflow parameters are neither stored nor changed.
    {
        auto source = makeProcessor();
        scrambleParameters(*source, 0);
        bqt::editor::storeWidth(source->state().state, 997);
        BqtPresetManager sourcePresets(source->state());
        const auto file = directory.getChildFile("RoundTrip.bqstpreset");
        check(sourcePresets.saveUserPreset(file), "user preset saves");

        if (auto xml = juce::parseXML(file))
        {
            auto storesWorkflow = false;
            for (const auto& id : workflowParameterIds)
                storesWorkflow = storesWorkflow || findParamChild(*xml, id) != nullptr;
            check(! storesWorkflow, "user preset does not store workflow parameters");
            check(! xml->hasAttribute("editorWidth"), "user preset does not store free editor size");
            check(xml->getIntAttribute("bqstPresetVersion", 0) == 2, "user preset stays v2 so 1.3.0 can load it");
        }
        else
        {
            check(false, "saved user preset parses as XML");
        }

        auto target = makeProcessor();
        scrambleParameters(*target, 4);
        std::vector<float> workflowBefore;
        for (const auto& id : workflowParameterIds)
            workflowBefore.push_back(plainValue(*target, id));

        bqt::editor::storeWidth(target->state().state, 1103);
        BqtPresetManager targetPresets(target->state());
        check(targetPresets.loadPresetFile(file), "user preset loads");
        check(bqt::editor::restoredWidth(target->state().state) == 1103,
              "loading a user preset preserves current editor width");
        check(parametersMatch(*source, *target, workflowParameterIds), "user preset round-trips every musical parameter");

        auto workflowKept = true;
        for (int i = 0; i < workflowParameterIds.size(); ++i)
            workflowKept = workflowKept && plainValue(*target, workflowParameterIds[i]) == workflowBefore[static_cast<size_t>(i)];
        check(workflowKept, "loading a user preset leaves workflow parameters unchanged");
    }

    // Rejections: a preset from a newer format, and a file with a foreign root tag.
    {
        auto processor = makeProcessor();
        const auto rootTag = processor->state().state.getType().toString();
        const auto future = directory.getChildFile("Future.bqstpreset");
        const auto foreign = directory.getChildFile("Foreign.bqstpreset");
        writePresetFile(future, rootTag, 99, { { "aDrive", "12" } });
        writePresetFile(foreign, "NOTBQST", 1, { { "aDrive", "12" } });

        scrambleParameters(*processor, 5);
        auto reference = makeProcessor();
        scrambleParameters(*reference, 5);

        BqtPresetManager presets(processor->state());
        check(! presets.loadPresetFile(future), "a preset from a newer format version is rejected");
        check(parametersMatch(*reference, *processor), "a rejected newer preset changes nothing");
        check(! presets.loadPresetFile(foreign), "a preset with a foreign root tag is rejected");
        check(parametersMatch(*reference, *processor), "a rejected foreign preset changes nothing");
    }

    // Workflow parameters inside a (hand-edited) preset are ignored; out-of-range and non-finite
    // values are clamped / dropped rather than reaching the DSP.
    {
        auto processor = makeProcessor();
        const auto rootTag = processor->state().state.getType().toString();
        const auto file = directory.getChildFile("Hostile.bqstpreset");
        writePresetFile(file, rootTag, 1,
                        { { "osRealtime", "0" }, { "bypass", "1" }, { "eqBypass", "1" },
                          { "aDrive", "1000" }, { "bDrive", "-50" }, { "aMix", "250" },
                          { "aSatType", "7" }, { "inputTrim", "-99" }, { "bMix", "nan" } });

        setParam(*processor, "osRealtime", 3.0f);
        setParam(*processor, "bMix", 20.0f);
        BqtPresetManager presets(processor->state());
        check(presets.loadPresetFile(file), "a hand-edited current-version preset loads");

        check(std::abs(plainValue(*processor, "osRealtime") - 3.0f) < 1.0e-4f
                  && plainValue(*processor, "bypass") < 0.5f && plainValue(*processor, "eqBypass") < 0.5f,
              "workflow parameters in a preset file are not applied");
        check(std::abs(plainValue(*processor, "aDrive") - 18.0f) < 1.0e-4f
                  && std::abs(plainValue(*processor, "bDrive")) < 1.0e-4f
                  && std::abs(plainValue(*processor, "aMix") - 100.0f) < 1.0e-4f
                  && std::abs(plainValue(*processor, "aSatType") - 1.0f) < 1.0e-4f
                  && std::abs(plainValue(*processor, "inputTrim") + 12.0f) < 1.0e-4f,
              "out-of-range preset values are clamped to the parameter range");
        check(isAtDefault(*processor, "bMix"), "a non-finite preset value leaves the parameter at its default");
    }

    for (int version : { 0, 1, 2 })
        for (const char* revision : { "0", "1", "2", "-99", "99", "nan" })
        {
            auto expected = makeProcessor();
            auto actual = makeProcessor();
            setParam(*expected, "aSatType", 1.f);
            setParam(*expected, "bSatType", 1.f);
            setParam(*expected, "aDrive", 12.f);
            setParam(*expected, "bDrive", 12.f);
            const auto file = directory.getChildFile("OldGrit.bqstpreset");
            writePresetFile(file, actual->state().state.getType().toString(), version,
                            { { "gritRevision", revision }, { "aSatType", "1" }, { "bSatType", "1" },
                              { "aDrive", "12" }, { "bDrive", "12" } });
            BqtPresetManager presets(actual->state());
            check(presets.loadPresetFile(file), "old Grit preset loads regardless of revision");
            expected->prepareToPlay(sampleRate, blockSize);
            actual->prepareToPlay(sampleRate, blockSize);
            const auto reference = render(*expected, 110., .6f, .1);
            const auto restored = render(*actual, 110., .6f, .1);
            check(restored.size() == reference.size()
                      && std::memcmp(restored.data(), reference.data(), restored.size() * sizeof(float)) == 0,
                  "old Grit preset renders byte-identically to fresh current Grit");
        }

    directory.deleteRecursively();
}

// ============================================================================================
// Editor decision logic (BqtEditorLogic.h): undo parameter list and diff, link-gesture rules.
// ============================================================================================

bqt::editor::ParameterSnapshot captureSnapshot(BqtAudioProcessor& processor, const juce::StringArray& ids)
{
    bqt::editor::ParameterSnapshot snapshot;
    for (const auto& id : ids)
        snapshot.emplace_back(id, processor.state().getParameter(id)->getValue());
    return snapshot;
}

void runEditorLogicTests()
{
    using namespace bqt::editor;

    {
        auto processor = std::make_unique<BqtAudioProcessor>();
        const auto ids = undoableParameterIds(*processor);

        auto noWorkflow = true;
        for (const auto& id : workflowParameterIds)
            noWorkflow = noWorkflow && ! ids.contains(id);
        check(noWorkflow, "undo never records workflow parameters");

        check(ids.size() + workflowParameterIds.size() == rangedParameters(*processor).size(),
              "undo records every non-workflow parameter");
        check(ids.contains("aSatType") && ids.contains("bSatType") && ids.contains("eqLink") && ids.contains("inputTrim"),
              "undo records musical and link parameters");

        // An undo step taken before a drive move and a bypass/oversampling change restores only
        // the drive: workflow state is not in the snapshot, and nothing else differs.
        const auto before = captureSnapshot(*processor, ids);
        setParam(*processor, "aDrive", 9.0f);
        setParam(*processor, "bypass", 1.0f);
        setParam(*processor, "osRealtime", 3.0f);
        const auto changed = changedSnapshotEntries(before, captureSnapshot(*processor, ids));
        check(changed.size() == 1 && changed[0].first == "aDrive", "undo restore writes only the changed parameter");
        check(changedSnapshotEntries(before, before).empty(), "undo restore of an unchanged state writes nothing");
    }

    {
        const ParameterSnapshot a { { "x", 0.5f }, { "y", 0.25f }, { "z", 1.0f } };
        const ParameterSnapshot b { { "x", 0.5f + snapshotTolerance * 0.5f }, { "y", 0.75f } };
        const auto changed = changedSnapshotEntries(a, b);
        check(changed.size() == 2 && changed[0].first == "y" && changed[1].first == "z",
              "snapshot diff ignores sub-tolerance noise and includes entries missing from the current state");
        check(snapshotsMatch(a, a) && ! snapshotsMatch(a, b), "snapshotsMatch compares ids and values");
    }

    {
        UserGestureTracker gestures;
        int knob = 0;
        int other = 0;
        check(! gestures.isActive(&knob), "no gesture before a drag starts");
        gestures.begin(&knob);
        gestures.begin(&knob); // double-click reset nested inside the mouse-down drag
        check(! gestures.end(&knob) && gestures.isActive(&knob), "a nested drag end keeps the outer gesture open");
        check(! gestures.isActive(&other), "a gesture belongs to its own control");
        check(gestures.end(&knob) && ! gestures.isActive(&knob), "the outermost drag end closes the gesture");
        check(gestures.end(&knob), "an unmatched drag end is harmless");

        check(shouldMirrorLinkedEdit(true, true, false), "a user gesture with mirroring active mirrors");
        check(! shouldMirrorLinkedEdit(true, false, false),
              "automation or state restore reaching a control (even under the mouse) does not mirror");
        check(! shouldMirrorLinkedEdit(false, true, false), "a gesture without mirroring active does not mirror");
        check(! shouldMirrorLinkedEdit(true, true, true), "the mirrored write does not mirror back");

        check(nextSatTypeIndex(0) == 1 && nextSatTypeIndex(1) == 2 && nextSatTypeIndex(2) == 0,
              "sat type cycles cream -> grit -> tube -> cream");
        check(displayedSatTypeIndex(false, 0) == 0 && displayedSatTypeIndex(false, 1) == 1
                  && displayedSatTypeIndex(true, 0) == 2 && displayedSatTypeIndex(true, 1) == 2,
              "the display reads Tube first, then side A's type");
        check(satTypeClickWrites(0) == ParameterSnapshot { { "aSatType", 1.0f }, { "bSatType", 1.0f } },
              "cream -> grit sets both sides to Grit");
        check(satTypeClickWrites(1) == ParameterSnapshot { { "satTube", 1.0f } }, "grit -> tube only turns Tube on");
        check(satTypeClickWrites(2) == ParameterSnapshot { { "satTube", 0.0f }, { "aSatType", 0.0f }, { "bSatType", 0.0f } },
              "tube -> cream turns Tube off and both sides to Cream");
        {
            // Applying each click's writes to a stored state lands on the next type every time.
            std::map<juce::String, float> stored { { "aSatType", 0.0f }, { "bSatType", 0.0f }, { "satTube", 0.0f } };
            auto shown = [&stored] { return displayedSatTypeIndex(stored["satTube"] > 0.5f, juce::roundToInt(stored["aSatType"])); };
            auto cycled = true;
            for (int click = 0; click < 6; ++click)
            {
                const auto before = shown();
                for (const auto& [id, value] : satTypeClickWrites(before))
                    stored[id] = value;
                cycled = cycled && shown() == nextSatTypeIndex(before)
                         && juce::exactlyEqual(stored["aSatType"], stored["bSatType"]);
            }
            check(cycled, "each click's writes land on the next type, both sides kept equal");
        }
    }

    // Linking lives in the processor; the editor only re-points side B's controls and mirrors
    // Ctrl-drags while unlinked.
    {
        check(ctrlMirrorsBothSides(false, true), "Ctrl while unlinked moves both sides");
        check(! ctrlMirrorsBothSides(false, false), "a plain drag while unlinked moves one side");
        check(! ctrlMirrorsBothSides(true, true), "Ctrl while linked no longer temporarily unlinks");
        check(! ctrlMirrorsBothSides(true, false), "a linked drag writes only side A (the processor links)");

        check(attachedParameterId(0, "Drive", true) == "aDrive" && attachedParameterId(0, "Drive", false) == "aDrive",
              "side A's controls always edit side A");
        check(attachedParameterId(1, "LowFreq", true) == "aLowFreq", "linked side B shows and edits side A");
        check(attachedParameterId(1, "LowFreq", false) == "bLowFreq", "unlinked side B edits its own parameter");

        check(linkGroupSuffixes(LinkGroup::eq) == juce::StringArray { "LowGain", "LowFreq", "HighGain", "HighFreq" },
              "eq link covers gains and shelf frequencies");
        check(linkGroupSuffixes(LinkGroup::sat) == juce::StringArray { "Drive", "Mix", "OutputTrim" },
              "sat link covers drive, mix and trim but not sat type");
        check(juce::String(linkParameterId(LinkGroup::eq)) == "eqLink" && juce::String(linkParameterId(LinkGroup::sat)) == "satLink",
              "link groups map to their parameters");

        // Unlinking from the UI copies A into B so R/S keeps sounding the same.
        auto processor = std::make_unique<BqtAudioProcessor>();
        setParam(*processor, "aDrive", 9.0f);
        setParam(*processor, "bDrive", 0.0f);
        setParam(*processor, "aMix", 40.0f);
        const auto writes = unlinkCopyWrites(LinkGroup::sat, [&processor](const juce::String& id)
                                             { return processor->state().getParameter(id)->getValue(); });
        auto copied = writes.size() == 3;
        for (const auto& [id, value] : writes)
        {
            copied = copied && id.startsWith("b");
            processor->state().getParameter(id)->setValueNotifyingHost(value);
        }
        check(copied && std::abs(plainValue(*processor, "bDrive") - 9.0f) < 1.0e-4f
                  && std::abs(plainValue(*processor, "bMix") - 40.0f) < 1.0e-4f,
              "unlinking copies side A's group values into side B");
    }
}
} // namespace

// ============================================================================================
// Linking happens in the processor: while a group is linked, side B (R or S) runs on side A's
// values for that group and its own parameters are ignored, so a linked knob move writes one
// parameter (one host undo step).
namespace
{
// Renders a 220 Hz 0.5 sine into both channels for `seconds`, applying `change` once `switchAt`
// seconds have elapsed (never, if switchAt < 0). Returns { left, right }.
std::pair<std::vector<float>, std::vector<float>> renderStereoWithSwitch(
    BqtAudioProcessor& processor, double seconds, double switchAt,
    const std::function<void(BqtAudioProcessor&)>& change)
{
    juce::AudioBuffer<float> buffer(2, blockSize);
    juce::MidiBuffer midi;
    auto phase = 0.0;
    const auto increment = 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
    const auto total = static_cast<int>(sampleRate * seconds);
    const auto switchSample = switchAt < 0.0 ? total : static_cast<int>(sampleRate * switchAt);
    auto switched = false;
    std::vector<float> left, right;

    for (int done = 0; done < total; done += blockSize)
    {
        if (! switched && done >= switchSample)
        {
            change(processor);
            switched = true;
        }

        for (int i = 0; i < blockSize; ++i)
        {
            const auto v = 0.5f * static_cast<float>(std::sin(phase));
            buffer.setSample(0, i, v);
            buffer.setSample(1, i, v);
            phase += increment;
        }
        processor.processBlock(buffer, midi);
        for (int i = 0; i < blockSize; ++i)
        {
            left.push_back(buffer.getSample(0, i));
            right.push_back(buffer.getSample(1, i));
        }
    }

    return { left, right };
}

float worstChannelDifference(const std::pair<std::vector<float>, std::vector<float>>& out, size_t from)
{
    auto worst = 0.0f;
    for (auto i = from; i < out.first.size(); ++i)
        worst = std::fmax(worst, std::abs(out.first[i] - out.second[i]));
    return worst;
}

float worstStereoStep(const std::pair<std::vector<float>, std::vector<float>>& out)
{
    auto worst = 0.0f;
    for (const auto* channel : { &out.first, &out.second })
        for (size_t i = 1; i < channel->size(); ++i)
            worst = std::isfinite((*channel)[i]) ? std::fmax(worst, std::abs((*channel)[i] - (*channel)[i - 1])) : 1.0e9f;
    return worst;
}

void runLinkTests()
{
    const auto noChange = [](BqtAudioProcessor&) {};
    const auto settled = static_cast<size_t>(0.1 * sampleRate);

    const auto setupSat = [](BqtAudioProcessor& p, bool linked)
    {
        setParam(p, "eqLink", 0.0f);
        setParam(p, "satLink", linked ? 1.0f : 0.0f);
        setParam(p, "aDrive", 9.0f);
        setParam(p, "bDrive", 0.0f);
    };

    const auto setupEq = [](BqtAudioProcessor& p, bool linked)
    {
        setParam(p, "satLink", 0.0f);
        setParam(p, "eqLink", linked ? 1.0f : 0.0f);
        setParam(p, "aHighGain", 4.0f);
        setParam(p, "bHighGain", 0.0f);
        // A's shelf low enough (1.6 kHz) that its +4 dB reaches the 220 Hz test tone.
        setParam(p, "aHighFreq", 0.0f);
        setParam(p, "bHighFreq", 7.0f);
        setParam(p, "aLowFreq", 3.0f);
        setParam(p, "bLowFreq", 0.0f);
    };

    // (a) Sat link: R runs on A's drive/mix/trim; unlinked, R keeps its own.
    for (const bool linked : { true, false })
    {
        auto processor = makeProcessor();
        setupSat(*processor, linked);
        const auto diff = worstChannelDifference(renderStereoWithSwitch(*processor, 0.3, -1.0, noChange), settled);
        check(linked ? diff < 1.0e-6f : diff > 0.01f,
              linked ? "sat link: R follows A's drive (L == R)" : "sat unlinked: R uses its own drive (L != R)");
        std::printf("sat link %s: worst L/R difference %.6f\n", linked ? "on" : "off", diff);
    }

    // (b) EQ link: R runs on A's gains and shelf frequencies; unlinked, R keeps its own.
    for (const bool linked : { true, false })
    {
        auto processor = makeProcessor();
        setupEq(*processor, linked);
        const auto diff = worstChannelDifference(renderStereoWithSwitch(*processor, 0.3, -1.0, noChange), settled);
        check(linked ? diff < 1.0e-6f : diff > 0.01f,
              linked ? "eq link: R follows A's gains and frequencies (L == R)" : "eq unlinked: R uses its own EQ (L != R)");
        std::printf("eq link %s: worst L/R difference %.6f\n", linked ? "on" : "off", diff);
    }

    // (c) Toggling sat link with differing sides retargets the smoothers: no click.
    for (const bool from : { false, true })
    {
        auto processor = makeProcessor();
        setupSat(*processor, from);
        const auto out = renderStereoWithSwitch(*processor, 0.5, 0.2,
            [from](BqtAudioProcessor& p) { setParam(p, "satLink", from ? 0.0f : 1.0f); });
        const auto step = worstStereoStep(out);
        check(step < 0.05f, "toggling sat link with differing sides is click-free");
        std::printf("sat link %s: worst step %.4f\n", from ? "on->off" : "off->on", step);
    }

    // (d) Toggling eq link with differing shelf frequencies goes through the structural fade.
    for (const bool from : { false, true })
    {
        auto processor = makeProcessor();
        setupEq(*processor, from);
        const auto out = renderStereoWithSwitch(*processor, 0.5, 0.2,
            [from](BqtAudioProcessor& p) { setParam(p, "eqLink", from ? 0.0f : 1.0f); });
        const auto step = worstStereoStep(out);
        check(step < 0.05f, "toggling eq link with differing frequencies is click-free");
        std::printf("eq link %s: worst step %.4f\n", from ? "on->off" : "off->on", step);
    }
}

// ============================================================================================
// Vintage at Drive 0. Vintage applies its full shelf whenever it is on, at any Drive including
// 0, so there is no tonal step as Drive leaves 0. With Vintage off, Drive 0 stays an exact bypass.
// ============================================================================================

// Parameters are set before prepareToPlay, so the run starts in the requested structural state
// without a structural fade.
std::unique_ptr<BqtAudioProcessor> makeProcessorWith(std::initializer_list<std::pair<const char*, float>> params)
{
    auto processor = std::make_unique<BqtAudioProcessor>();
    for (const auto& [id, value] : params)
        setParam(*processor, id, value);
    processor->setPlayConfigDetails(2, 2, sampleRate, blockSize);
    processor->prepareToPlay(sampleRate, blockSize);
    return processor;
}

// A low tone with real top-end content (so the Vintage shelf has something to act on).
std::vector<float> vintageTestSignal(int numSamples, double lowLevel = 0.3, double highLevel = 0.2,
                                     double highHz = 9000.0)
{
    std::vector<float> in(static_cast<size_t>(numSamples));
    for (int i = 0; i < numSamples; ++i)
    {
        const auto t = static_cast<double>(i) / sampleRate;
        in[static_cast<size_t>(i)] = static_cast<float>(lowLevel * std::sin(2.0 * juce::MathConstants<double>::pi * 220.0 * t)
                                                      + highLevel * std::sin(2.0 * juce::MathConstants<double>::pi * highHz * t));
    }
    return in;
}

// Runs `in` through both channels, calling `beforeBlock(blockIndex)` before each host block.
std::vector<float> renderSignal(BqtAudioProcessor& processor, const std::vector<float>& in,
                                const std::function<void(int)>& beforeBlock = {})
{
    std::vector<float> out;
    out.reserve(in.size());
    juce::AudioBuffer<float> buffer(2, blockSize);
    juce::MidiBuffer midi;
    const auto total = static_cast<int>(in.size());
    for (int done = 0, block = 0; done < total; done += blockSize, ++block)
    {
        if (beforeBlock)
            beforeBlock(block);
        const auto count = juce::jmin(blockSize, total - done);
        buffer.setSize(2, count, false, false, true);
        for (int i = 0; i < count; ++i)
        {
            buffer.setSample(0, i, in[static_cast<size_t>(done + i)]);
            buffer.setSample(1, i, in[static_cast<size_t>(done + i)]);
        }
        processor.processBlock(buffer, midi);
        for (int i = 0; i < count; ++i)
            out.push_back(buffer.getSample(0, i));
    }
    return out;
}

float worstStep(const std::vector<float>& out)
{
    auto worst = 0.0f;
    for (size_t i = 1; i < out.size(); ++i)
        worst = std::fmax(worst, std::abs(out[i] - out[i - 1]));
    return worst;
}

float worstDifference(const std::vector<float>& a, const std::vector<float>& b, size_t from = 0)
{
    auto worst = 0.0f;
    for (auto i = from; i < std::min(a.size(), b.size()); ++i)
        worst = std::fmax(worst, std::abs(a[i] - b[i]));
    return worst;
}

void runVintageAtZeroDriveTests()
{
    const auto in = vintageTestSignal(static_cast<int>(sampleRate * 0.3));
    // For the click checks: a quieter top so the tone itself moves at most ~0.038 per sample and a
    // click of ~0.01 stands out.
    const auto clickIn = vintageTestSignal(static_cast<int>(sampleRate * 0.3), 0.4, 0.04, 5000.0);
    const auto clickSignalStep = worstStep(clickIn);

    for (const float type : { 0.0f, 1.0f })
    {
        const auto* name = type == 0.0f ? "Cream" : "Grit";

        // Drive 0 with Vintage off is a bit-exact bypass (Oversampling Off, EQ bypassed).
        {
            auto processor = makeProcessorWith({ { "osRealtime", 0.0f }, { "eqBypass", 1.0f },
                                                 { "aSatType", type }, { "bSatType", type },
                                                 { "aDrive", 0.0f }, { "bDrive", 0.0f }, { "vintage", 0.0f } });
            const auto out = renderSignal(*processor, in);
            check(out == in, "Drive 0 with Vintage off is a bit-exact bypass");
            if (out != in)
                std::printf("  (%s: worst difference %.3g)\n", name, worstDifference(out, in));
        }

        // Drive 0 with Vintage on is exactly the Vintage shelf on the wet signal: unity autogain,
        // no other colour, same coefficients and precision as the processor.
        {
            auto processor = makeProcessorWith({ { "osRealtime", 0.0f }, { "eqBypass", 1.0f },
                                                 { "aSatType", type }, { "bSatType", type },
                                                 { "aDrive", 0.0f }, { "bDrive", 0.0f }, { "vintage", 1.0f } });
            const auto out = renderSignal(*processor, in);

            std::vector<float> expected(in.size());
            if (type == 0.0f)
            {
                juce::dsp::IIR::Filter<float> shelf;
                *shelf.coefficients = juce::dsp::IIR::ArrayCoefficients<float>::makeHighShelf(
                    sampleRate, static_cast<float>(bqt::cream::vintageHz), static_cast<float>(bqt::cream::vintageQ),
                    juce::Decibels::decibelsToGain(static_cast<float>(bqt::cream::vintageDb)));
                for (size_t i = 0; i < in.size(); ++i)
                    expected[i] = shelf.processSample(in[i]);
            }
            else
            {
                juce::dsp::IIR::Filter<double> shelf;
                *shelf.coefficients = juce::dsp::IIR::ArrayCoefficients<double>::makeHighShelf(
                    sampleRate, bqt::cream::vintageHz, bqt::cream::vintageQ,
                    juce::Decibels::decibelsToGain(bqt::cream::vintageDb));
                for (size_t i = 0; i < in.size(); ++i)
                    expected[i] = static_cast<float>(shelf.processSample(static_cast<double>(in[i])));
            }

            const auto error = worstDifference(out, expected);
            check(error < 1.0e-6f, "Vintage on at Drive 0 equals the Vintage shelf on the wet signal");
            // And the shelf really is engaged: the 9 kHz content is pulled down by about a dB.
            const auto effect = worstDifference(out, in, in.size() / 2);
            check(effect > 0.01f, "Vintage on at Drive 0 audibly shapes the top end");
            std::printf("vintage at drive 0 (%s): error vs shelf %.3g, effect %.4f\n", name, error, effect);
        }

        // Drive 0 -> 0.1 dB with Vintage on is continuous: the shelf is already at full strength.
        {
            const auto settled = [&](float drive)
            {
                auto processor = makeProcessorWith({ { "osRealtime", 0.0f }, { "eqBypass", 1.0f },
                                                     { "aSatType", type }, { "bSatType", type },
                                                     { "aDrive", drive }, { "bDrive", drive }, { "vintage", 1.0f } });
                return renderSignal(*processor, in);
            };
            const auto atZero = settled(0.0f);
            const auto nudged = settled(0.1f);
            const auto jump = worstDifference(atZero, nudged, in.size() / 2);
            check(jump < 0.002f, "Vintage on: Drive 0 -> 0.1 dB is continuous");
            std::printf("vintage on, drive 0 vs 0.1 dB (%s): peak difference %.5f\n", name, jump);
        }

        // Click-free switching while audio runs (default oversampling): Vintage toggled at Drive 0,
        // and Drive moved 0 <-> 0.5 dB with Vintage on. A click shows as a sample step more than
        // 25% above the steepest step of the tone itself.
        for (const bool on : { false, true })
        {
            auto processor = makeProcessorWith({ { "aSatType", type }, { "bSatType", type },
                                                 { "aDrive", 0.0f }, { "bDrive", 0.0f }, { "vintage", on ? 1.0f : 0.0f } });
            const auto out = renderSignal(*processor, clickIn, [&](int block)
            {
                if (block == 20)
                    setParam(*processor, "vintage", on ? 0.0f : 1.0f);
            });
            const auto step = worstStep(out);
            check(step < clickSignalStep * 1.25f, "Vintage toggled at Drive 0 is click-free");
            std::printf("vintage %s at drive 0 (%s): worst step %.4f (signal %.4f)\n",
                        on ? "on->off" : "off->on", name, step, clickSignalStep);
        }
        for (const bool up : { true, false })
        {
            auto processor = makeProcessorWith({ { "aSatType", type }, { "bSatType", type },
                                                 { "aDrive", up ? 0.0f : 0.5f }, { "bDrive", up ? 0.0f : 0.5f },
                                                 { "vintage", 1.0f } });
            const auto out = renderSignal(*processor, clickIn, [&](int block)
            {
                if (block == 20)
                {
                    setParam(*processor, "aDrive", up ? 0.5f : 0.0f);
                    setParam(*processor, "bDrive", up ? 0.5f : 0.0f);
                }
            });
            // Compare the block around the move against an uninterrupted run at the start value:
            // the output may only drift by the (tiny) saturation added at 0.5 dB.
            auto steady = makeProcessorWith({ { "aSatType", type }, { "bSatType", type },
                                              { "aDrive", up ? 0.0f : 0.5f }, { "bDrive", up ? 0.0f : 0.5f },
                                              { "vintage", 1.0f } });
            const auto reference = renderSignal(*steady, clickIn);
            const auto drift = worstDifference(out, reference, static_cast<size_t>(blockSize) * 10);
            const auto step = worstStep(out);
            check(step < clickSignalStep * 1.25f && drift < 0.01f, "Vintage on: moving Drive 0 <-> 0.5 dB is click-free");
            std::printf("vintage on, drive %s (%s): worst step %.4f (signal %.4f), drift %.5f\n",
                        up ? "0 -> 0.5 dB" : "0.5 dB -> 0", name, step, clickSignalStep, drift);
        }

        // Mix 0 is still an exact bypass with Vintage on, at Drive 0 and with real drive (after the
        // mix smoother, which starts at 100% on prepare, has reached 0).
        for (const float drive : { 0.0f, 6.0f })
        {
            auto processor = makeProcessorWith({ { "osRealtime", 0.0f }, { "eqBypass", 1.0f },
                                                 { "aSatType", type }, { "bSatType", type },
                                                 { "aDrive", drive }, { "bDrive", drive },
                                                 { "aMix", 0.0f }, { "bMix", 0.0f }, { "vintage", 1.0f } });
            const auto out = renderSignal(*processor, in);
            const auto from = static_cast<size_t>(sampleRate * 0.05);
            const auto exact = std::equal(out.begin() + static_cast<std::ptrdiff_t>(from), out.end(),
                                          in.begin() + static_cast<std::ptrdiff_t>(from));
            check(exact, "Mix 0 with Vintage on is a bit-exact bypass");
            if (! exact)
                std::printf("  (%s, drive %.0f: worst difference %.3g)\n", name, drive, worstDifference(out, in, from));
        }
    }
}
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    // State and preset persistence (see the block above main).
    // Old menu IDs migrate to their exact former rounded pixel widths.
    for (int choice = 1; choice <= 4; ++choice)
    {
        auto processor = std::make_unique<BqtAudioProcessor>();
        processor->state().state.setProperty("editorScale", choice, nullptr);
        const int expected[] = { 649, 865, 1081, 1298 };
        check(bqt::editor::restoredWidth(processor->state().state) == expected[choice - 1],
              "legacy size choice migrates to equivalent width");
        bqt::editor::storeWidth(processor->state().state, 997);
        juce::MemoryBlock saved;
        processor->getStateInformation(saved);
        auto restored = std::make_unique<BqtAudioProcessor>();
        restored->setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
        check(bqt::editor::restoredWidth(restored->state().state) == 997,
              "free editor width round trips in host state and overrides legacy choice");
    }
    // Invalid widths use the legacy/default size; valid positive extremes clamp safely.
    for (const auto& value : { juce::var("garbage"), juce::var("997garbage"), juce::var("nan"), juce::var("inf"),
                              juce::var(std::numeric_limits<double>::quiet_NaN()),
                              juce::var(std::numeric_limits<double>::infinity()),
                              juce::var(0), juce::var(-100) })
    {
        juce::ValueTree state("PARAMETERS");
        state.setProperty("editorWidth", value, nullptr);
        check(bqt::editor::restoredWidth(state) == 865, "invalid width falls back to default");
        check(bqt::editor::heightForWidth(bqt::editor::widthFittingHeight(900.0)) <= 900
                  && bqt::editor::heightForWidth(bqt::editor::widthFittingHeight(900.0) + 2) > 900,
              "screen fit picks the largest width whose height fits");
        check(bqt::editor::widthFittingHeight(100.0) == bqt::editor::minimumWidth
                  && bqt::editor::widthFittingHeight(-50.0) == bqt::editor::minimumWidth
                  && bqt::editor::widthFittingHeight(1.0e6) == bqt::editor::maximumWidth,
              "screen fit stays inside the size limits");
        state.setProperty("editorScale", 3, nullptr);
        check(bqt::editor::restoredWidth(state) == 1081, "invalid width falls back to legacy choice");
        auto source = makeProcessor();
        source->state().state.setProperty("editorWidth", value, nullptr);
        auto restored = makeProcessor();
        auto xml = savedStateXml(*source);
        loadStateXml(*restored, *xml);
        check(bqt::editor::restoredWidth(restored->state().state) == 865,
              "invalid saved width falls back after host state restore");
    }
    for (const auto& [value, expected] : { std::pair<double, int>{1.0, 649},
                                          { 1.0e100, 1730 }, { 997.0, 997 } })
    {
        auto source = makeProcessor();
        source->state().state.setProperty("editorWidth", value, nullptr);
        auto xml = savedStateXml(*source);
        auto restored = makeProcessor();
        loadStateXml(*restored, *xml);
        check(bqt::editor::restoredWidth(restored->state().state) == expected,
              "saved width clamps before integer conversion");
    }
    runStateTests();
    runFactoryPresetTests();
    runUserPresetTests();
    runEditorLogicTests();

    // 1. Continuity of the FULL chain as drive -> 0. This is the regression that motivated the
    //    whole test target: the coloration filters used to engage at full strength the instant
    //    drive left zero. Checked for both curves and with vintage both off and on.
    for (auto vintage : { false, true })
        for (const char* type : { "Cream", "Grit" })
        {
            auto silent = makeProcessor();
            setParam(*silent, "vintage", vintage ? 1.0f : 0.0f);
            setParam(*silent, "aSatType", type[0] == 'C' ? 0.0f : 1.0f);
            setParam(*silent, "bSatType", type[0] == 'C' ? 0.0f : 1.0f);
            setParam(*silent, "aDrive", 0.0f);
            setParam(*silent, "bDrive", 0.0f);
            const auto atZero = render(*silent, 220.0, 0.4f, 0.35);

            auto nudged = makeProcessor();
            setParam(*nudged, "vintage", vintage ? 1.0f : 0.0f);
            setParam(*nudged, "aSatType", type[0] == 'C' ? 0.0f : 1.0f);
            setParam(*nudged, "bSatType", type[0] == 'C' ? 0.0f : 1.0f);
            setParam(*nudged, "aDrive", 0.05f);
            setParam(*nudged, "bDrive", 0.05f);
            const auto atEpsilon = render(*nudged, 220.0, 0.4f, 0.35);

            auto worst = 0.0f;
            for (size_t i = atZero.size() / 2; i < atZero.size(); ++i)
                worst = std::fmax(worst, std::abs(atZero[i] - atEpsilon[i]));

            check(worst < 0.002f, "chain is continuous as drive approaches zero");
            if (worst >= 0.002f)
                std::printf("  (%s, vintage %s: peak difference %.5f)\n", type, vintage ? "on" : "off", worst);
        }

    // 2. Zero drive is a true bypass of the saturation stage: unity gain, no coloration.
    {
        auto processor = makeProcessor();
        setParam(*processor, "aDrive", 0.0f);
        setParam(*processor, "bDrive", 0.0f);
        const auto out = render(*processor, 1000.0, 0.5f, 0.3);
        check(std::abs(rms(out, out.size() / 2) - 0.5 / std::sqrt(2.0)) < 0.002,
              "zero drive passes the signal at unity");
    }

    // 3. The asymmetric curves must not leave a DC offset on the output (fixed by the wet-path
    //    DC blocker). Measured -0.059 at full Cream drive before the fix.
    for (const char* type : { "Cream", "Grit" })
    {
        auto processor = makeProcessor();
        setParam(*processor, "aSatType", type[0] == 'C' ? 0.0f : 1.0f);
        setParam(*processor, "bSatType", type[0] == 'C' ? 0.0f : 1.0f);
        setParam(*processor, "aDrive", 18.0f);
        setParam(*processor, "bDrive", 18.0f);
        const auto out = render(*processor, 110.0, 0.9f, 0.6);
        const auto offset = std::abs(mean(out, out.size() / 2));
        check(offset < 2.0e-3, "saturation leaves no DC offset");
        if (offset >= 2.0e-3)
            std::printf("  (%s: DC offset %.5f)\n", type, offset);
    }

    // 4. A parameter ramp must take the same wall-clock time at every oversampling factor.
    //    The smoothers are consumed per oversampled sample, so before the fix a 20 ms ramp
    //    finished in 10 ms at 2x and 2.5 ms at 8x.
    {
        std::vector<double> rampSamples;
        for (float os : { 0.0f, 1.0f, 3.0f })
        {
            auto processor = makeProcessor();
            setParam(*processor, "osRealtime", os);
            setParam(*processor, "aOutputTrim", 0.0f);
            setParam(*processor, "bOutputTrim", 0.0f);
            render(*processor, 1000.0, 0.5f, 0.2); // settle

            setParam(*processor, "aOutputTrim", -12.0f);
            setParam(*processor, "bOutputTrim", -12.0f);
            const auto out = render(*processor, 1000.0, 0.5f, 0.12);

            // Find where the envelope has fallen 90% of the way to the new level.
            const auto startLevel = 0.5, endLevel = 0.5 * std::pow(10.0, -12.0 / 20.0);
            const auto threshold = static_cast<float>(startLevel - 0.9 * (startLevel - endLevel));
            size_t crossing = 0;
            for (size_t i = 0; i + 64 < out.size(); ++i)
            {
                auto peak = 0.0f;
                for (size_t j = i; j < i + 64; ++j)
                    peak = std::fmax(peak, std::abs(out[j]));
                if (peak < threshold) { crossing = i; break; }
            }
            rampSamples.push_back(static_cast<double>(crossing) / sampleRate);
        }

        const auto spread = *std::max_element(rampSamples.begin(), rampSamples.end())
                          - *std::min_element(rampSamples.begin(), rampSamples.end());
        check(spread < 0.006, "parameter ramp length does not depend on the oversampling factor");
        std::printf("ramp to -12 dB: OS off %.1f ms, 2x %.1f ms, 8x %.1f ms\n",
                    rampSamples[0] * 1000.0, rampSamples[1] * 1000.0, rampSamples[2] * 1000.0);
    }

    // 5. M/S encode -> decode must round-trip to unity. Both stages in M/S, everything neutral.
    {
        auto processor = makeProcessor();
        setParam(*processor, "eqMode", 1.0f);
        setParam(*processor, "satMode", 1.0f);
        setParam(*processor, "aDrive", 0.0f);
        setParam(*processor, "bDrive", 0.0f);
        const auto out = render(*processor, 440.0, 0.5f, 0.3);
        check(std::abs(rms(out, out.size() / 2) - 0.5 / std::sqrt(2.0)) < 0.002,
              "M/S encode and decode round-trip to unity");
    }

    // 6. A host block larger than the one prepareToPlay was given must not corrupt memory.
    //    juce::dsp::Oversampling only jasserts its bounds, so this used to write out of range.
    {
        auto processor = makeProcessor();
        setParam(*processor, "osRealtime", 3.0f); // 8x, the largest internal buffer
        juce::AudioBuffer<float> oversized(2, blockSize * 4);
        juce::MidiBuffer midi;
        oversized.clear();
        for (int i = 0; i < oversized.getNumSamples(); ++i)
        {
            const auto v = 0.4f * static_cast<float>(std::sin(0.05 * i));
            oversized.setSample(0, i, v);
            oversized.setSample(1, i, v);
        }
        processor->processBlock(oversized, midi);

        auto finite = true;
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < oversized.getNumSamples(); ++i)
                finite = finite && std::isfinite(oversized.getSample(ch, i));
        check(finite, "an oversized host block is handled without corruption");
    }

    // 7. A zero-length block must not poison the meters (0/0 used to latch NaN forever).
    {
        auto processor = makeProcessor();
        juce::AudioBuffer<float> empty(2, 0);
        juce::MidiBuffer midi;
        processor->processBlock(empty, midi);
        render(*processor, 1000.0, 0.5f, 0.1);
        check(std::isfinite(processor->getMeterLevel(0)) && std::isfinite(processor->getMeterLevel(1)),
              "a zero-length block does not latch NaN into the meters");
    }

    // Meter integration: real processBlock uses the same physical movement at all block sizes.
    {
        float reference = 0.0f;
        for (const int size : { 32, 512, 2048 })
        {
            auto processor = std::make_unique<BqtAudioProcessor>();
            setParam(*processor, "osRealtime", 0.0f);
            processor->setPlayConfigDetails(2, 2, sampleRate, size);
            processor->prepareToPlay(sampleRate, 32); // larger host blocks are split internally
            juce::AudioBuffer<float> audio(2, size);
            juce::MidiBuffer midi;
            for (int offset = 0; offset < 48000;)
            {
                const auto count = std::min(size, 48000 - offset);
                audio.setSize(2, count, false, false, true);
                for (int i = 0; i < count; ++i)
                    for (int ch = 0; ch < 2; ++ch)
                        audio.setSample(ch, i, static_cast<float>(0.5 * std::sin(
                            2.0 * juce::MathConstants<double>::pi * 1000.0 * (offset + i) / sampleRate)));
                processor->processBlock(audio, midi);
                offset += count;
            }
            const auto reading = processor->getMeterLevel(0);
            if (size == 32)
                reference = reading;
            check(reading == reference, "processor meter reading is independent of host block size");
            check(std::abs(reading - 0.5f / std::sqrt(2.0f) * bqt::MeterCapture::zeroVuGain) < 0.005f,
                  "processor movement retains sine calibration relative to 0 VU");
            processor->setNonRealtime(true);
            processor->processBlock(audio, midi);
            const auto offlineReading = processor->getMeterLevel(0);
            juce::Thread::sleep(120);
            check(processor->getMeterLevel(0) == offlineReading,
                  "non-realtime processor does not release its meter between render callbacks");
            processor->setNonRealtime(false);
            // Bypass: the needles fall to the left stop with the normal movement (no snap) and
            // stay there, whatever passes through; released, they rise from rest again.
            const auto calibrated = [](float amplitude) { return amplitude / std::sqrt(2.0f) * bqt::MeterCapture::zeroVuGain; };
            setParam(*processor, "bypass", 1.0f);
            render(*processor, 1000.0, 0.5f, 0.1);
            const auto falling = processor->getMeterLevel(0);
            check(falling > 0.2f * reading && falling < 0.8f * reading,
                  "bypass: the needle falls with the VU movement, not a snap");
            render(*processor, 1000.0, 0.5f, 2.0);
            check(processor->getMeterLevel(0) == 0.0f && processor->getMeterLevel(1) == 0.0f,
                  "bypass: both needles reach the left stop and rest there");
            render(*processor, 1000.0, 0.9f, 1.0);
            check(processor->getMeterLevel(0) == 0.0f && processor->getMeterLevel(1) == 0.0f,
                  "bypass: a needle at rest stays still with signal passing through");
            setParam(*processor, "bypass", 0.0f);
            render(*processor, 1000.0, 0.125f, 0.05);
            const auto rising = processor->getMeterLevel(0);
            check(rising > 0.0f && rising < 0.8f * calibrated(0.125f),
                  "after bypass: the needle rises from rest with the VU movement");
            render(*processor, 1000.0, 0.125f, 1.0);
            check(std::abs(processor->getMeterLevel(0) - calibrated(0.125f)) < 0.005f,
                  "after bypass: the needle reads the signal again");
            // Rapid bypass toggling mid-fall and mid-rise: the reading only ever moves by the
            // movement, never jumps (at most a full-scale step's 10 ms worth per 10 ms block).
            {
                auto last = processor->getMeterLevel(0);
                auto largest = 0.0f;
                for (int i = 0; i < 40; ++i)
                {
                    if (i % 4 == 0)
                        setParam(*processor, "bypass", (i / 4) % 2 == 0 ? 1.0f : 0.0f);
                    render(*processor, 1000.0, 0.5f, 0.01);
                    const auto now = processor->getMeterLevel(0);
                    largest = std::max(largest, std::abs(now - last));
                    last = now;
                }
                check(largest < 0.12f * calibrated(0.5f), "rapid bypass toggling: no jump in the reading");
                setParam(*processor, "bypass", 0.0f);
            }
            // The host stops calling mid-fall (bypassed): the shown needle keeps falling, and on
            // resume continues from there instead of jumping back up.
            {
                render(*processor, 1000.0, 0.5f, 1.0);
                setParam(*processor, "bypass", 1.0f);
                render(*processor, 1000.0, 0.5f, 0.02);
                juce::Thread::sleep(250);
                const auto shown = processor->getMeterLevel(0);
                render(*processor, 1000.0, 0.5f, 0.01);
                const auto resumed = processor->getMeterLevel(0);
                check(resumed <= shown + 1.0e-4f, "stopped mid-fall: resumed needle does not jump back up");
                setParam(*processor, "bypass", 0.0f);
            }
            processor->prepareToPlay(sampleRate, size);
            check(processor->getMeterLevel(0) == 0.0f, "processor prepare resets its published meters");
        }
    }

    // 8. Flipping a discrete switch mid-signal must not produce a step discontinuity. Each of
    //    these used to jump coefficients or reroute channels with live filter state.
    {
        struct Switch { const char* id; float from; float to; };
        const Switch switches[] {
            { "eqMode",    0.0f, 1.0f },   // L/R -> M/S
            { "satMode",   0.0f, 1.0f },
            { "eqBypass",  0.0f, 1.0f },
            { "satBypass", 0.0f, 1.0f },
            { "vintage",   0.0f, 1.0f },
            { "aHighFreq", 0.0f, 7.0f },   // 1.6 kHz -> 18 kHz
            { "aLowFreq",  0.0f, 7.0f },
            { "aSatType",  0.0f, 1.0f },
        };

        for (const auto& item : switches)
        {
            auto processor = makeProcessor();
            setParam(*processor, "aDrive", 6.0f);
            setParam(*processor, "bDrive", 6.0f);
            setParam(*processor, "aHighGain", 4.0f);
            setParam(*processor, "aLowGain", 4.0f);
            setParam(*processor, item.id, item.from);

            juce::AudioBuffer<float> buffer(2, blockSize);
            juce::MidiBuffer midi;
            auto phase = 0.0;
            const auto increment = 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
            std::vector<float> out;

            const auto totalBlocks = 60;
            for (int block = 0; block < totalBlocks; ++block)
            {
                if (block == totalBlocks / 3)
                    setParam(*processor, item.id, item.to);

                for (int i = 0; i < blockSize; ++i)
                {
                    const auto v = 0.5f * static_cast<float>(std::sin(phase));
                    buffer.setSample(0, i, v);
                    buffer.setSample(1, i, v);
                    phase += increment;
                }
                processor->processBlock(buffer, midi);
                for (int i = 0; i < blockSize; ++i)
                    out.push_back(buffer.getSample(0, i));
            }

            // Largest sample-to-sample jump. A 220 Hz sine at 0.5 moves at most ~0.015 per
            // sample, so anything much above that is a discontinuity rather than signal.
            auto worstStep = 0.0f;
            for (size_t i = 1; i < out.size(); ++i)
                worstStep = std::fmax(worstStep, std::abs(out[i] - out[i - 1]));

            check(worstStep < 0.05f, "discrete switch does not produce a step discontinuity");
            if (worstStep >= 0.05f)
                std::printf("  (%s: worst sample step %.4f)\n", item.id, worstStep);
        }
    }

    runVintageAtZeroDriveTests();

    // Grit round trips exercise both double Vintage states and the Cream/Grit transition.
    // Allow five seconds for the reset filters to settle before comparing to uninterrupted
    // output. EQ is bypassed because its float filter reset leaves a pre-existing ~1.1e-5 floor.
    {
        struct GritSwitch { const char* id; float from; float to; };
        for (int os : { 0, 3 })
            for (const auto& item : std::vector<GritSwitch> {
                     { "vintage", 0.f, 1.f }, { "vintage", 1.f, 0.f },
                     { "aSatType", 1.f, 0.f } })
            {
                auto changed = makeProcessor();
                auto reference = makeProcessor();
                for (auto* p : { changed.get(), reference.get() })
                {
                    // Isolate saturation state from the host-rate EQ filter reset.
                    setParam(*p, "eqBypass", 1.f);
                    setParam(*p, "aSatType", 1.f);
                    setParam(*p, "bSatType", 1.f);
                    setParam(*p, "aDrive", 6.f);
                    setParam(*p, "bDrive", 6.f);
                    setParam(*p, "osRealtime", static_cast<float>(os));
                    // Keep Vintage active during model/type changes to exercise its reset.
                    setParam(*p, "vintage", 1.f);
                    setParam(*p, item.id, item.from);
                }
                juce::AudioBuffer<float> actual(2, blockSize), expected(2, blockSize);
                juce::MidiBuffer midi;
                std::array<float, 2> previous {};
                double worstStep = 0, returnError = 0;
                bool finite = true;
                constexpr int leaveBlock = 100, returnBlock = 200, settleBlocks = 938;
                for (int block = 0; block < 1200; ++block)
                {
                    if (block == leaveBlock || block == returnBlock)
                    {
                        const auto value = block == leaveBlock ? item.to : item.from;
                        setParam(*changed, item.id, value);
                        if (juce::String(item.id) == "aSatType")
                            setParam(*changed, "bSatType", value);
                    }
                    for (int c = 0; c < 2; ++c)
                        for (int i = 0; i < blockSize; ++i)
                        {
                            const auto phase = 2.0 * juce::MathConstants<double>::pi * 220.0
                                             * (block * blockSize + i) / sampleRate + c * .37;
                            const auto x = .5f * static_cast<float>(std::sin(phase));
                            actual.setSample(c, i, x);
                            expected.setSample(c, i, x);
                        }
                    changed->processBlock(actual, midi);
                    reference->processBlock(expected, midi);
                    for (int c = 0; c < 2; ++c)
                        for (int i = 0; i < blockSize; ++i)
                        {
                            const auto x = actual.getSample(c, i);
                            finite = finite && std::isfinite(x) && std::isfinite(expected.getSample(c, i));
                            if (block >= leaveBlock)
                                worstStep = std::max(worstStep, static_cast<double>(std::abs(x - previous[static_cast<size_t>(c)])));
                            previous[static_cast<size_t>(c)] = x;
                            if (block >= returnBlock + settleBlocks)
                                returnError = std::max(returnError,
                                    static_cast<double>(std::abs(x - expected.getSample(c, i))));
                        }
                }
                check(finite && worstStep < .05, "Grit round-trip switch stays finite and click-free");
                check(returnError < 1e-6, "Grit round trip matches uninterrupted output after settling");
                std::printf("grit switch: OS %d, %s %.0f->%.0f->%.0f: step %.6g, return error %.3g\n",
                            os, item.id, item.from, item.to, item.from, worstStep, returnError);
            }
    }

    // Loading the Default factory preset restores every musical parameter to its layout default
    // and leaves workflow parameters (oversampling, bypass) untouched.
    {
        auto processor = makeProcessor();
        BqtPresetManager presets(processor->state());
        setParam(*processor, "aDrive", 11.0f);
        setParam(*processor, "vintage", 1.0f);
        setParam(*processor, "bMix", 30.0f);
        setParam(*processor, "osRealtime", 3.0f);
        presets.loadPreset(0);

        auto allDefault = true;
        for (auto* p : processor->getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p))
            {
                const auto id = ranged->getParameterID();
                if (id == "osRealtime")
                    check(std::abs(ranged->convertFrom0to1(ranged->getValue()) - 3.0f) < 1.0e-4f,
                          "loading a preset leaves oversampling alone");
                else if (id != "osRender" && id != "eqBypass" && id != "satBypass" && id != "bypass")
                    allDefault = allDefault && std::abs(ranged->getValue() - ranged->getDefaultValue()) < 1.0e-6f;
            }
        check(allDefault, "Default preset restores every musical parameter to its layout default");
    }

    // Review focus 1: switching the oversampling factor with Cream engaged stays click-free.
    {
        auto processor = makeProcessor();
        setParam(*processor, "aDrive", 9.0f);
        setParam(*processor, "bDrive", 9.0f);
        auto out = render(*processor, 220.0, 0.5f, 0.3);
        setParam(*processor, "osRealtime", 3.0f);
        const auto after = render(*processor, 220.0, 0.5f, 0.3);
        out.insert(out.end(), after.begin(), after.end());
        auto worstStep = 0.0f;
        auto finite = true;
        for (size_t i = 1; i < out.size(); ++i)
        {
            finite = finite && std::isfinite(out[i]);
            worstStep = std::fmax(worstStep, std::abs(out[i] - out[i - 1]));
        }
        check(finite && worstStep < 0.03f, "oversampling switch with Cream is click-free");
        if (worstStep >= 0.03f)
            std::printf("  (oversampling switch with Cream: worst sample step %.4f)\n", worstStep);
    }

    // Review focus 2: loud then silence decays to silence.
    {
        auto processor = makeProcessor();
        setParam(*processor, "aDrive", 18.0f);
        setParam(*processor, "bDrive", 18.0f);
        render(*processor, 60.0, 0.9f, 0.5);
        const auto tail = render(*processor, 60.0, 0.0f, 1.0);
        auto last = 0.0f;
        for (size_t i = tail.size() - 4800; i < tail.size(); ++i)
            last = std::fmax(last, std::abs(tail[i]));
        check(std::isfinite(last) && last < 1.0e-6f, "Cream state decays to silence");
    }

    // Review focus 3: very hot input stays bounded.
    {
        auto processor = makeProcessor();
        setParam(*processor, "inputTrim", 12.0f);
        setParam(*processor, "aDrive", 18.0f);
        setParam(*processor, "bDrive", 18.0f);
        const auto out = render(*processor, 50.0, 1.0f, 0.5);
        auto peak = 0.0f;
        auto finite = true;
        for (auto v : out)
        {
            finite = finite && std::isfinite(v);
            peak = std::fmax(peak, std::abs(v));
        }
        check(finite && peak < 4.0f, "hot input through Cream stays bounded");
    }

    // Review focus 4: M/S with mono input creates no side content.
    {
        auto processor = makeProcessor();
        setParam(*processor, "satMode", 1.0f);
        setParam(*processor, "aDrive", 9.0f);
        setParam(*processor, "bDrive", 9.0f);
        juce::AudioBuffer<float> buffer(2, blockSize);
        juce::MidiBuffer midi;
        auto worst = 0.0f;
        for (int b = 0; b < 200; ++b)
        {
            for (int i = 0; i < blockSize; ++i)
            {
                const auto v = 0.5f * std::sin(static_cast<float>(b * blockSize + i) * 0.03f);
                buffer.setSample(0, i, v);
                buffer.setSample(1, i, v);
            }
            processor->processBlock(buffer, midi);
            for (int i = 0; i < blockSize; ++i)
                worst = std::fmax(worst, std::abs(buffer.getSample(0, i) - buffer.getSample(1, i)));
        }
        check(worst < 1.0e-5f, "Cream in M/S keeps mono input mono");
    }

    // Review focus 5: fast drive automation across zero is click-free.
    {
        auto processor = makeProcessor();
        juce::AudioBuffer<float> buffer(2, blockSize);
        juce::MidiBuffer midi;
        auto phase = 0.0;
        auto previous = 0.0f, worstStep = 0.0f;
        const auto blocks = static_cast<int>(sampleRate) / blockSize;
        for (int b = 0; b < blocks; ++b)
        {
            const auto t = static_cast<float>(b) / static_cast<float>(blocks);
            const auto knob = 18.0f * (t < 0.5f ? 2.0f * t : 2.0f * (1.0f - t));
            setParam(*processor, "aDrive", knob);
            setParam(*processor, "bDrive", knob);
            for (int i = 0; i < blockSize; ++i)
            {
                const auto v = 0.5f * static_cast<float>(std::sin(phase));
                buffer.setSample(0, i, v);
                buffer.setSample(1, i, v);
                phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
            }
            processor->processBlock(buffer, midi);
            for (int i = 0; i < blockSize; ++i)
            {
                const auto v = buffer.getSample(0, i);
                if (b > 2)
                    worstStep = std::fmax(worstStep, std::abs(v - previous));
                previous = v;
            }
        }
        check(worstStep < 0.05f, "drive automation across zero is click-free");
    }

    // Structural fades, autogain toggle and oversampling switch at arbitrary host block sizes.
    // Renders a 220 Hz 0.5 sine in `hostBlock`-sized blocks, applying `change` to the processor
    // once `switchAt` seconds have elapsed.
    {
        const auto renderWithSwitch = [](int hostBlock, double seconds, double switchAt,
                                         const std::function<void(BqtAudioProcessor&)>& setup,
                                         const std::function<void(BqtAudioProcessor&)>& change)
        {
            BqtAudioProcessor processor;
            processor.setPlayConfigDetails(2, 2, sampleRate, hostBlock);
            processor.prepareToPlay(sampleRate, hostBlock);
            setup(processor);

            juce::AudioBuffer<float> buffer(2, hostBlock);
            juce::MidiBuffer midi;
            auto phase = 0.0;
            const auto increment = 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
            const auto total = static_cast<int>(sampleRate * seconds);
            const auto switchSample = static_cast<int>(sampleRate * switchAt);
            auto switched = false;
            std::vector<float> out;

            for (int done = 0; done < total; done += hostBlock)
            {
                if (! switched && done >= switchSample)
                {
                    change(processor);
                    switched = true;
                }

                for (int i = 0; i < hostBlock; ++i)
                {
                    const auto v = 0.5f * static_cast<float>(std::sin(phase));
                    buffer.setSample(0, i, v);
                    buffer.setSample(1, i, v);
                    phase += increment;
                }
                processor.processBlock(buffer, midi);
                for (int i = 0; i < hostBlock; ++i)
                    out.push_back(buffer.getSample(0, i));
            }
            return out;
        };

        const auto worstStepOf = [](const std::vector<float>& out)
        {
            auto worst = 0.0f;
            for (size_t i = 1; i < out.size(); ++i)
                worst = std::isfinite(out[i]) ? std::fmax(worst, std::abs(out[i] - out[i - 1])) : 1.0e9f;
            return worst;
        };

        const auto longestSilenceOf = [](const std::vector<float>& out)
        {
            size_t longest = 0, run = 0;
            for (auto v : out)
            {
                run = std::abs(v) < 1.0e-6f ? run + 1 : 0;
                longest = std::max(longest, run);
            }
            return longest;
        };

        // A discrete switch fades out, adopts and fades back in. The fade reached zero mid-block
        // but the new config was only adopted at the next block, so the output sat at exact
        // silence for the rest of the host block (1857 samples at 2048).
        for (const char* id : { "vintage", "aSatType" })
            for (int hostBlock : { 256, 1024, 2048 })
            {
                const auto out = renderWithSwitch(hostBlock, 0.5, 0.2,
                    [](BqtAudioProcessor& p) { setParam(p, "aDrive", 9.0f); setParam(p, "bDrive", 9.0f); },
                    [id](BqtAudioProcessor& p) { setParam(p, id, 1.0f); });
                const auto silence = longestSilenceOf(out);
                const auto step = worstStepOf(out);
                check(static_cast<double>(silence) < 0.006 * sampleRate,
                      "discrete switch silence is bounded by the fade at any host block size");
                check(step < 0.05f, "discrete switch at a large host block has no step discontinuity");
                std::printf("switch %s @%d: longest silence %zu samples, worst step %.4f\n",
                            id, hostBlock, silence, step);
            }

        // Toggling autogain at full drive used to jump the wet level instantly (worst step 0.53
        // on Grit, 0.095 on Cream). Grit at 18 dB with autogain off is driven hard enough that its
        // own waveform steps ~0.14 per sample, so the toggle is bounded by the steady-state step on
        // either side of it as well as by the absolute 0.05.
        for (float type : { 0.0f, 1.0f })
            for (float from : { 0.0f, 1.0f })
            {
                const auto out = renderWithSwitch(256, 0.5, 0.2,
                    [type, from](BqtAudioProcessor& p)
                    {
                        setParam(p, "aSatType", type); setParam(p, "bSatType", type);
                        setParam(p, "aDrive", 18.0f); setParam(p, "bDrive", 18.0f);
                        setParam(p, "autoGain", from);
                    },
                    [from](BqtAudioProcessor& p) { setParam(p, "autoGain", 1.0f - from); });
                const auto at = [&out](double seconds) { return out.begin() + static_cast<long>(seconds * sampleRate); };
                const auto steady = std::fmax(worstStepOf({ at(0.1), at(0.2) }), worstStepOf({ at(0.3), out.end() }));
                const auto step = worstStepOf(out);
                const auto limit = std::fmax(0.05f, 1.1f * steady);
                check(step < limit, "autogain toggle is smoothed");
                std::printf("autogain %s %s: worst step %.4f (steady-state %.4f)\n", type < 0.5f ? "Cream" : "Grit",
                            from < 0.5f ? "off->on" : "on->off", step, steady);
            }

        // Oversampling factor changes fade through the structural transition; the new oversampler
        // starts from zero state with a different latency, which clicked even at zero drive.
        struct OsCase { float drive; float from; float to; };
        for (const auto& item : { OsCase { 9.0f, 0.0f, 3.0f }, OsCase { 0.0f, 0.0f, 1.0f },
                                  OsCase { 0.0f, 1.0f, 3.0f }, OsCase { 0.0f, 3.0f, 0.0f } })
        {
            const auto out = renderWithSwitch(256, 0.6, 0.3,
                [item](BqtAudioProcessor& p)
                {
                    setParam(p, "aDrive", item.drive); setParam(p, "bDrive", item.drive);
                    setParam(p, "osRealtime", item.from);
                },
                [item](BqtAudioProcessor& p) { setParam(p, "osRealtime", item.to); });
            const auto step = worstStepOf(out);
            check(step < 0.03f, "oversampling switch is click-free");
            std::printf("oversampling %.0f->%.0f at drive %.0f: worst step %.4f\n",
                        item.from, item.to, item.drive, step);
        }
    }

    runLinkTests();
    failures += runGritPrecisionTests();
    failures += runTubeTests();
    failures += runCompareTests();
    failures += runDriveSweepTests();
    failures += runDriveJumpTests();

    if (failures == 0)
    {
        std::printf("All chain tests passed.\n");
        return 0;
    }

    std::printf("%d chain test(s) failed.\n", failures);
    return 1;
}

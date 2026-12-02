// A/B compare through the real processor: the slots (bqt::CompareSlots), their place in the editor's undo
// history (bqt::editor::EditHistory, driven here the way the editor drives it), state and preset behaviour,
// the unchanged parameter list, and click-free switching while audio runs. Linked into BqstChainTests and
// called from its main().

#include "../src/BqtEditorLogic.h"
#include "../src/BqtPresetManager.h"
#include "../src/PluginProcessor.h"

#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <thread>
#include <vector>

int runCompareTests();

namespace
{
int compareFailures = 0;

void check(bool condition, const char* what)
{
    if (! condition)
    {
        std::printf("FAIL: %s\n", what);
        ++compareFailures;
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

float plain(BqtAudioProcessor& processor, const juce::String& id)
{
    auto* parameter = processor.state().getParameter(id);
    jassert(parameter != nullptr);
    return parameter->convertFrom0to1(parameter->getValue());
}

std::unique_ptr<BqtAudioProcessor> makeProcessor(int block = blockSize)
{
    auto processor = std::make_unique<BqtAudioProcessor>();
    processor->setPlayConfigDetails(2, 2, sampleRate, block);
    processor->prepareToPlay(sampleRate, block);
    return processor;
}

// Every parameter's normalised value, in layout order.
std::vector<float> allValues(BqtAudioProcessor& processor)
{
    std::vector<float> values;
    for (auto* parameter : processor.getParameters())
        values.push_back(parameter->getValue());
    return values;
}

bool sameValues(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::abs(a[i] - b[i]) > 1.0e-6f)
            return false;
    return true;
}

juce::String stateText(BqtAudioProcessor& processor)
{
    juce::MemoryBlock block;
    processor.getStateInformation(block);
    auto xml = juce::AudioProcessor::getXmlFromBinary(block.getData(), static_cast<int>(block.getSize()));
    return xml != nullptr ? xml->toString() : juce::String();
}

void loadState(BqtAudioProcessor& processor, const juce::XmlElement& xml)
{
    juce::MemoryBlock block;
    juce::AudioProcessor::copyXmlToBinary(xml, block);
    processor.setStateInformation(block.getData(), static_cast<int>(block.getSize()));
}

void loadStateText(BqtAudioProcessor& processor, const juce::String& text)
{
    if (auto xml = juce::parseXML(text))
        loadState(processor, *xml);
}

// The editor's undo model without components: capture/restore exactly as BqtAudioProcessorEditor does
// (capturePluginEditState / restorePluginEditState), steps recorded through the same EditHistory.
struct EditorUndo
{
    explicit EditorUndo(BqtAudioProcessor& p) : processor(p) {}

    BqtAudioProcessor& processor;
    juce::StringArray ids = bqt::editor::undoableParameterIds(processor);
    bqt::editor::EditHistory history;
    std::optional<bqt::editor::EditState> pending;

    bqt::editor::EditState capture()
    {
        bqt::editor::EditState state;
        for (const auto& id : ids)
            state.parameters.emplace_back(id, processor.state().getParameter(id)->getValue());
        state.compare = processor.compare().frame();
        return state;
    }

    // Runs once, after the first parameter write of the next restore (a host restore landing mid-undo).
    std::function<void()> duringWrites;
    // Runs once, after the next undo/redo took its entry from the history and before it writes anything.
    std::function<void()> beforeWrites;

    // restorePluginEditState(state, history generation)
    void restore(const bqt::editor::EditState& state)
    {
        if (auto hook = std::exchange(beforeWrites, nullptr))
            hook();
        const auto generation = history.generation();
        if (processor.compare().seededRestoreGeneration() != generation)
            return;
        const auto current = capture();
        const auto changed = bqt::editor::changedSnapshotEntries(state.parameters, current.parameters);
        std::optional<bqt::CompareSlots::Recall> recall;
        if (state.compare.selected != current.compare.selected && ! changed.empty())
            recall.emplace(processor.compare());
        for (const auto& [id, value] : changed)
        {
            if (processor.compare().restoreGeneration() != generation)
                break;
            auto* parameter = processor.state().getParameter(id);
            parameter->beginChangeGesture();
            if (processor.compare().restoreGeneration() == generation)
                parameter->setValueNotifyingHost(value);
            parameter->endChangeGesture();
            if (auto hook = std::exchange(duringWrites, nullptr))
                hook();
        }
        recall.reset();
        processor.compare().restoreFrame(state.compare, generation);
    }

    // forgetHistoryIfRestored: before every use of the history, and from the editor's timer.
    bool forgetIfRestored()
    {
        if (! history.followRestoreGeneration(processor.compare().restoreGeneration()))
            return false;
        pending.reset();
        return true;
    }

    // beginUndoableEdit / finishUndoableEdit, for an edit that spans a host event.
    void begin()
    {
        forgetIfRestored();
        pending = capture();
    }
    void finish()
    {
        forgetIfRestored();
        if (pending)
            history.record(std::move(*pending), capture());
        pending.reset();
    }

    void step(const std::function<void()>& edit)
    {
        begin();
        edit();
        finish();
    }

    bool undo()
    {
        forgetIfRestored();
        const auto target = history.undo(capture());
        if (target)
            restore(*target);
        return target.has_value();
    }

    bool redo()
    {
        forgetIfRestored();
        const auto target = history.redo(capture());
        if (target)
            restore(*target);
        return target.has_value();
    }
};

// Counts host change gestures per parameter.
struct GestureCounter final : juce::AudioProcessorParameter::Listener
{
    explicit GestureCounter(BqtAudioProcessor& p) : processor(p)
    {
        for (auto* parameter : processor.getParameters())
            parameter->addListener(this);
    }
    ~GestureCounter() override
    {
        for (auto* parameter : processor.getParameters())
            parameter->removeListener(this);
    }
    void parameterValueChanged(int, float) override {}
    void parameterGestureChanged(int index, bool starting) override
    {
        if (starting)
            ++begins[index];
        else
            ++ends[index];
    }
    BqtAudioProcessor& processor;
    std::map<int, int> begins, ends;
};

void runParameterListTests()
{
    // A/B is not a host parameter: the list, its IDs and its order are exactly what they were.
    juce::StringArray expected { "eqMode", "satMode", "osRealtime", "osRender", "inputTrim", "autoGain", "eqBypass",
                                 "satBypass", "eqLink", "satLink", "bypass", "vintage" };
    for (const char* prefix : { "a", "b" })
        for (const char* name : { "LowGain", "LowFreq", "HighGain", "HighFreq", "Drive", "SatType", "Mix", "OutputTrim" })
            expected.add(juce::String(prefix) + name);
    expected.add("satTube");

    auto processor = makeProcessor();
    juce::StringArray ids;
    for (auto* parameter : processor->getParameters())
        if (auto* withId = dynamic_cast<juce::AudioProcessorParameterWithID*>(parameter))
            ids.add(withId->paramID);
    check(ids == expected, "parameter list, IDs and order are unchanged by A/B");
}

void runSlotTests()
{
    // A fresh instance has the current sound in both slots, A selected.
    {
        auto p = makeProcessor();
        setParam(*p, "aDrive", 5.0f);
        const auto before = allValues(*p);
        check(p->compare().selected() == 0, "a fresh instance starts on A");
        p->compare().select(1);
        check(p->compare().selected() == 1 && sameValues(allValues(*p), before),
              "a fresh instance has the current sound in B too");
    }

    // Each slot keeps its own edits; workflow state is never switched.
    {
        auto p = makeProcessor();
        p->compare().synchronize(); // the processor's timer does this within 50 ms of construction
        setParam(*p, "aDrive", 6.0f);
        setParam(*p, "vintage", 1.0f);
        check(p->compare().select(1), "selecting the other slot switches");
        check(! p->compare().select(1), "selecting the selected slot does nothing");
        check(plain(*p, "aDrive") == 0.0f && plain(*p, "vintage") == 0.0f,
              "B keeps the sound from when the comparison began");
        setParam(*p, "aDrive", 2.0f);
        setParam(*p, "satTube", 1.0f);
        setParam(*p, "osRealtime", 3.0f);
        setParam(*p, "bypass", 1.0f);
        p->compare().select(0);
        check(plain(*p, "aDrive") == 6.0f && plain(*p, "satTube") == 0.0f && plain(*p, "vintage") == 1.0f,
              "switching to A brings back A's sound");
        check(plain(*p, "osRealtime") == 3.0f && plain(*p, "bypass") == 1.0f,
              "switching leaves oversampling and bypass alone");
        p->compare().select(1);
        check(plain(*p, "aDrive") == 2.0f && plain(*p, "satTube") == 1.0f, "switching to B brings back B's edits");
    }

    // Copy: the other slot takes the current sound; nothing audible changes.
    {
        auto p = makeProcessor();
        p->compare().synchronize();
        setParam(*p, "aDrive", 7.0f);
        const auto before = allValues(*p);
        p->compare().copyToOther();
        check(sameValues(allValues(*p), before), "copy does not change the sound");
        p->compare().select(1);
        check(sameValues(allValues(*p), before), "a > b: B now holds A's sound");
        setParam(*p, "aMix", 40.0f);
        const auto edited = allValues(*p);
        p->compare().copyToOther();
        p->compare().select(0);
        check(sameValues(allValues(*p), edited), "b > a: A now holds B's sound");
    }

    // A switch writes only the parameters that differ, each as one complete host gesture.
    {
        auto p = makeProcessor();
        p->compare().synchronize();
        setParam(*p, "aDrive", 7.0f);
        setParam(*p, "vintage", 1.0f);
        GestureCounter gestures(*p);
        p->compare().select(1);
        const auto driveIndex = p->getParameters().indexOf(p->state().getParameter("aDrive"));
        const auto vintageIndex = p->getParameters().indexOf(p->state().getParameter("vintage"));
        check(gestures.begins.size() == 2 && gestures.begins[driveIndex] == 1 && gestures.ends[driveIndex] == 1
                  && gestures.begins[vintageIndex] == 1 && gestures.ends[vintageIndex] == 1,
              "a switch writes only the changed parameters, one gesture each");
    }
}

void runStateTests()
{
    // The slots are not saved: the state is the selected slot's sound, byte for byte as without A/B.
    {
        auto p = makeProcessor();
        p->compare().synchronize();
        setParam(*p, "aDrive", 4.0f);
        const auto plainState = stateText(*p);
        p->compare().select(1);
        setParam(*p, "aDrive", 9.0f);
        p->compare().select(0);
        check(stateText(*p) == plainState, "saved state carries no A/B data");
    }

    // Round trip with both slots in use: after a restore both slots are the restored sound, A selected.
    {
        auto p = makeProcessor();
        p->compare().synchronize();
        setParam(*p, "aDrive", 4.0f);
        setParam(*p, "vintage", 1.0f);
        p->compare().select(1);
        setParam(*p, "aDrive", 11.0f);
        setParam(*p, "satTube", 1.0f);
        const auto savedOnB = stateText(*p);
        const auto restoredValues = allValues(*p);

        for (int target = 0; target < 2; ++target)
        {
            // Into a fresh instance and back into the same one (still on B, A holding other values).
            auto fresh = makeProcessor();
            auto& into = target == 0 ? *fresh : *p;
            loadStateText(into, savedOnB);
            check(into.compare().selected() == 0, "a restored state selects A");
            check(sameValues(allValues(into), restoredValues), "a restored state is the saved sound in A");
            into.compare().select(1);
            check(sameValues(allValues(into), restoredValues), "a restored state is the saved sound in B");
            into.compare().select(0);
            check(sameValues(allValues(into), restoredValues), "switching back after a restore keeps the saved sound");
        }
    }

    // An old session (saved before bloom existed, no state version) loads unchanged into A and B.
    {
        auto source = makeProcessor();
        setParam(*source, "aDrive", 8.0f);
        setParam(*source, "aSatType", 1.0f);
        setParam(*source, "bSatType", 1.0f);
        auto xml = juce::parseXML(stateText(*source));
        xml->removeAttribute("bqstStateVersion");
        for (int i = xml->getNumChildElements(); --i >= 0;)
            if (auto* child = xml->getChildElement(i))
                if (child->getStringAttribute("id") == "satTube" || child->getStringAttribute("id").startsWith("tube"))
                    xml->removeChildElement(child, true);

        auto p = makeProcessor();
        p->compare().synchronize();
        setParam(*p, "aDrive", 1.0f);
        p->compare().select(1);
        setParam(*p, "satTube", 1.0f);
        loadState(*p, *xml);
        const auto loaded = allValues(*p);
        check(p->compare().selected() == 0 && plain(*p, "aDrive") == 8.0f && plain(*p, "aSatType") == 1.0f
                  && plain(*p, "satTube") == 0.0f,
              "an old session loads unchanged into A");
        p->compare().select(1);
        check(sameValues(allValues(*p), loaded), "an old session loads unchanged into B");
    }
}

void runPresetTests()
{
    // A preset load is an edit of the selected slot only: on B, A keeps its sound.
    auto p = makeProcessor();
    BqtPresetManager presets(p->state());
    p->compare().synchronize();
    setParam(*p, "aDrive", 3.0f);
    const auto soundA = allValues(*p);
    p->compare().select(1);

    auto presetIndex = -1;
    for (int i = 0; i < presets.getPresets().size(); ++i)
        if (presets.getPresets()[i].factory && presets.getPresets()[i].name == "Cream Glue")
            presetIndex = i;
    check(presetIndex >= 0 && presets.loadPreset(presetIndex), "factory preset loads");
    const auto soundB = allValues(*p);
    check(plain(*p, "aDrive") > 6.0f && plain(*p, "vintage") == 1.0f, "the preset lands in B");
    p->compare().select(0);
    check(sameValues(allValues(*p), soundA), "a preset loaded on B leaves A alone");
    p->compare().select(1);
    check(sameValues(allValues(*p), soundB), "B keeps the loaded preset");
}

void runUndoTests()
{
    auto p = makeProcessor();
    EditorUndo undo { *p };
    p->compare().synchronize();

    undo.step([&] { setParam(*p, "aDrive", 5.0f); });                 // edit on A
    undo.step([&] { p->compare().select(1); });                       // switch (aDrive back to 0)
    undo.step([&] { setParam(*p, "aDrive", 9.0f); });                 // edit on B
    undo.step([&] { p->compare().copyToOther(); });                   // b > a
    undo.step([] {});                                                 // nothing changed: no step
    undo.step([&] { p->compare().select(1); });                       // already on B: no step

    check(p->compare().selected() == 1 && plain(*p, "aDrive") == 9.0f, "undo setup");

    // Undo the copy: A goes back to holding 5; the sound is unchanged.
    check(undo.undo(), "undo the copy");
    check(p->compare().selected() == 1 && plain(*p, "aDrive") == 9.0f, "undoing a copy leaves the sound and B selected");
    // Undo the B edit, then the switch.
    check(undo.undo() && plain(*p, "aDrive") == 0.0f, "undo the edit on B");
    check(undo.undo() && p->compare().selected() == 0 && plain(*p, "aDrive") == 5.0f,
          "undoing a switch returns to A with its sound");
    // Redo the switch: B as it was (0), then its edit, then the copy.
    check(undo.redo() && p->compare().selected() == 1 && plain(*p, "aDrive") == 0.0f, "redo the switch");
    check(undo.redo() && plain(*p, "aDrive") == 9.0f, "redo the edit on B");
    check(undo.redo(), "redo the copy");
    p->compare().select(0);
    check(plain(*p, "aDrive") == 9.0f, "a redone copy is in A");

    // Undoing the copy restores the other slot's stored sound.
    {
        auto q = makeProcessor();
        EditorUndo history { *q };
        q->compare().synchronize();
        history.step([&] { setParam(*q, "aDrive", 5.0f); });
        history.step([&] { q->compare().select(1); });
        history.step([&] { setParam(*q, "aDrive", 9.0f); });
        history.step([&] { q->compare().copyToOther(); });
        check(history.undo(), "undo copy");
        q->compare().select(0);
        check(plain(*q, "aDrive") == 5.0f, "an undone copy leaves the other slot as it was");
    }

    // A host restore that lands while an undo of a switch is still writing: the restored slots stay (both hold the
    // restored sound, A selected); the undone step's stale selection and other slot are not put back.
    {
        auto r = makeProcessor();
        EditorUndo history { *r };
        r->compare().synchronize();
        setParam(*r, "aDrive", 7.0f);
        setParam(*r, "vintage", 1.0f);
        const auto saved = juce::parseXML(stateText(*r));
        setParam(*r, "aDrive", 0.0f);
        setParam(*r, "vintage", 0.0f);
        r->compare().synchronize();
        history.step([&] { setParam(*r, "aDrive", 3.0f); setParam(*r, "aSatType", 1.0f); }); // edit on A
        history.step([&] { r->compare().select(1); });                  // switch to B (aDrive 0, cream)
        history.step([&] { setParam(*r, "aDrive", 4.0f); });             // edit on B
        check(history.undo() && r->compare().selected() == 1, "restore-during-undo setup");
        history.duringWrites = [&] { loadState(*r, *saved); };
        history.undo();          // undo the switch (writes aDrive and aSatType); the restore lands after the first
        // Undoing the switch would leave B's stored sound (aDrive 0, vintage off) in the other slot; the restore
        // put the saved sound (aDrive 7, vintage on, cream) there and in the live parameters.
        auto otherIsRestored = true;
        for (const auto& [id, value] : r->compare().frame().other)
            if (id == "aDrive" || id == "vintage")
                otherIsRestored = otherIsRestored
                    && std::abs(value - r->state().getParameter(id)->convertTo0to1(id == "aDrive" ? 7.0f : 1.0f)) < 1.0e-6f;
        check(r->compare().selected() == 0 && otherIsRestored,
              "a restore during an undo keeps the restored slots, not the undone step's");
        check(plain(*r, "aDrive") == 7.0f && plain(*r, "aSatType") == 0.0f && plain(*r, "vintage") == 1.0f,
              "a restore during an undo keeps the restored sound: the undo's remaining writes are dropped");
    }

    // A host restore that lands after the undo took its entry but before it writes: nothing of the entry is applied.
    {
        auto r = makeProcessor();
        EditorUndo history { *r };
        r->compare().synchronize();
        setParam(*r, "aDrive", 7.0f);
        setParam(*r, "vintage", 1.0f);
        const auto saved = juce::parseXML(stateText(*r));
        setParam(*r, "aDrive", 0.0f);
        setParam(*r, "vintage", 0.0f);
        r->compare().synchronize();
        history.step([&] { setParam(*r, "aDrive", 3.0f); });             // edit on A
        history.step([&] { r->compare().select(1); });                  // switch to B
        history.beforeWrites = [&] { loadState(*r, *saved); };
        history.undo();
        auto otherIsRestored = true;
        for (const auto& [id, value] : r->compare().frame().other)
            if (id == "aDrive")
                otherIsRestored = std::abs(value - r->state().getParameter(id)->convertTo0to1(7.0f)) < 1.0e-6f;
        check(plain(*r, "aDrive") == 7.0f && plain(*r, "vintage") == 1.0f && r->compare().selected() == 0
                  && otherIsRestored,
              "a restore between taking an undo entry and writing it keeps the restored sound and slots");
    }

    // The same for a switch: a restore that lands from a parameter listener during the switch's writes wins, whether
    // the listener fires on a value change (after a write) or on a gesture start (before it).
    for (const auto onGesture : { false, true })
    {
        auto r = makeProcessor();
        r->compare().synchronize();
        setParam(*r, "aDrive", 7.0f);
        setParam(*r, "vintage", 1.0f);
        setParam(*r, "aSatType", 1.0f);
        const auto saved = juce::parseXML(stateText(*r));               // C: aDrive 7, vintage on, grit
        setParam(*r, "aDrive", 0.0f);
        setParam(*r, "vintage", 0.0f);
        setParam(*r, "aSatType", 0.0f);
        r->compare().synchronize();                                     // A: aDrive 0, cream
        r->compare().select(1);
        setParam(*r, "aDrive", 3.0f);
        setParam(*r, "aSatType", 1.0f);                                 // B: aDrive 3, grit
        // Switching back to A writes aDrive 0 and aSatType 0 (cream); the restore of C lands after the first, so a
        // stale second write would leave C's aDrive with A's type, whichever order the writes take.

        struct RestoreOnce final : juce::AudioProcessorParameter::Listener
        {
            bool onGesture = false;
            std::function<void()> fire;
            void parameterValueChanged(int, float) override
            {
                if (! onGesture)
                    if (auto f = std::exchange(fire, nullptr))
                        f();
            }
            void parameterGestureChanged(int, bool starting) override
            {
                if (onGesture && starting)
                    if (auto f = std::exchange(fire, nullptr))
                        f();
            }
        } listener;
        listener.onGesture = onGesture;
        listener.fire = [&] { loadState(*r, *saved); };
        std::vector<juce::AudioProcessorParameter*> watched;
        for (const auto* id : { "aDrive", "aSatType" })
            watched.push_back(r->state().getParameter(id));
        for (auto* parameter : watched)
            parameter->addListener(&listener);
        r->compare().select(0);                                         // back to A; the restore lands mid-write
        for (auto* parameter : watched)
            parameter->removeListener(&listener);
        check(plain(*r, "aDrive") == 7.0f && plain(*r, "aSatType") == 1.0f && plain(*r, "vintage") == 1.0f
                  && r->compare().selected() == 0,
              onGesture ? "a restore from a switch's gesture start keeps the restored sound"
                        : "a restore during a switch keeps the restored sound: the switch's remaining writes are dropped");
    }
}

// Renders a 220 Hz sine at 0.5 (both channels) in host blocks of `block`; `atBlock` runs before
// each block. Returns the left output.
std::vector<float> renderSwitching(BqtAudioProcessor& p, int block, double seconds,
                                   const std::function<void(int)>& atBlock)
{
    juce::AudioBuffer<float> buffer(2, block);
    juce::MidiBuffer midi;
    std::vector<float> out;
    auto phase = 0.0;
    const auto blocks = static_cast<int>(sampleRate * seconds) / block;
    for (int b = 0; b < blocks; ++b)
    {
        atBlock(b);
        for (int i = 0; i < block; ++i)
        {
            const auto v = 0.5f * static_cast<float>(std::sin(phase));
            buffer.setSample(0, i, v);
            buffer.setSample(1, i, v);
            phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
        }
        p.processBlock(buffer, midi);
        for (int i = 0; i < block; ++i)
            out.push_back(buffer.getSample(0, i));
    }
    return out;
}

float worstStep(const std::vector<float>& out)
{
    auto worst = 0.0f;
    for (size_t i = 1; i < out.size(); ++i)
        worst = std::isfinite(out[i]) ? std::fmax(worst, std::abs(out[i] - out[i - 1])) : 1.0e9f;
    return worst;
}

// Peak of |out| over [from, to) seconds.
float peakBetween(const std::vector<float>& out, double from, double to)
{
    auto peak = 0.0f;
    for (auto i = static_cast<size_t>(from * sampleRate); i < static_cast<size_t>(to * sampleRate) && i < out.size(); ++i)
        peak = std::fmax(peak, std::abs(out[i]));
    return peak;
}

void runFadeTests()
{
    // A switch is always one short structural fade (4 ms out, 4 ms in), and the recalled values land at its
    // bottom: Output -6 dB is there within ~10 ms instead of gliding over the 20 ms parameter smoothing.
    const auto switchAt = 0.3;
    for (int hostBlock : { 256, 2048 })
    {
        auto p = makeProcessor(hostBlock);
        p->compare().synchronize();
        p->compare().select(1);
        setParam(*p, "aOutputTrim", -6.0f);
        p->compare().select(0);
        p->prepareToPlay(sampleRate, hostBlock);
        const auto switchBlock = static_cast<int>(switchAt * sampleRate) / hostBlock;
        const auto switchedAt = static_cast<double>(switchBlock * hostBlock) / sampleRate;
        const auto out = renderSwitching(*p, hostBlock, 0.5, [&](int b)
        {
            if (b == switchBlock)
                p->compare().select(1);
        });
        auto quietest = 1.0f; // smallest 1 ms peak around the switch: the bottom of the fade
        for (auto t = switchedAt; t < switchedAt + 0.01; t += 0.0005)
            quietest = std::fmin(quietest, peakBetween(out, t, t + 0.001));
        const auto landed = peakBetween(out, switchedAt + 0.010, switchedAt + 0.020);
        const auto expected = 0.5f * juce::Decibels::decibelsToGain(-6.0f);
        std::printf("a/b fade @%d: quietest 1 ms peak %.4f, level 10-20 ms after %.4f (expected %.4f)\n",
                    hostBlock, quietest, landed, expected);
        check(quietest < 0.05f, "an A/B switch goes through the short fade");
        check(std::abs(landed - expected) < 0.01f, "the recalled values land at the bottom of the fade, not over 20 ms");
        check(worstStep(out) < 0.05f, "the A/B fade is click-free");
    }

    // Slots that sound the same: no fade at all.
    {
        auto p = makeProcessor();
        p->compare().synchronize();
        const auto out = renderSwitching(*p, blockSize, 0.5, [&](int b)
        {
            if (b == 60)
                p->compare().select(1);
        });
        check(p->compare().selected() == 1 && peakBetween(out, 0.25, 0.45) > 0.49f
                  && std::abs(peakBetween(out, 0.31, 0.32) - 0.5f) < 0.01f,
              "switching between identical slots does not fade");
    }

    // Undo of a switch fades like the switch.
    {
        auto p = makeProcessor();
        EditorUndo undo { *p };
        p->compare().synchronize();
        undo.step([&] { p->compare().select(1); });
        undo.step([&] { setParam(*p, "aOutputTrim", -6.0f); });
        undo.step([&] { p->compare().select(0); });
        const auto before = p->compare().recallCount();
        undo.undo();
        check(p->compare().selected() == 1 && p->compare().recallCount() == before + 1, "undoing a switch asks for the fade");
        undo.undo();
        check(p->compare().recallCount() == before + 1, "undoing an ordinary edit does not");
    }
}

void runClickTests()
{
    // A switch is ordinary parameter changes, so it goes through the existing smoothers (gains, Drive,
    // Mix, trims) and the structural fade (type, Tube on/off, Vintage, shelf frequencies, modes). Same
    // method and bound as the chain and Tube switch tests: a 220 Hz sine at 0.5 moves at most ~0.015 per
    // sample, so a step above 0.05 is a click. Each case switches A -> B and later B -> A.
    struct Sound
    {
        int type; // 0 cream, 1 grit, 2 bloom
        float drive;
        float vintage;
        float highGain;
    };
    struct Case
    {
        const char* name;
        Sound a, b;
        float oversampling;   // osRealtime while both slots play (not part of the slots)
        float hostOsAtSwitch; // < 0: unchanged; else the host also changes osRealtime in the switch's block
    };
    const Case cases[] {
        { "cream 3 -> bloom 12 vint", { 0, 3.0f, 0.0f, 0.0f }, { 2, 12.0f, 1.0f, 3.0f }, 1.0f, -1.0f },
        { "bloom 12 -> grit 9", { 2, 12.0f, 0.0f, 2.0f }, { 1, 9.0f, 0.0f, -2.0f }, 1.0f, -1.0f },
        { "bloom 0 -> bloom 15 (wet path re-entry)", { 2, 0.0f, 0.0f, 0.0f }, { 2, 15.0f, 0.0f, 0.0f }, 1.0f, -1.0f },
        { "bloom 0 vint -> bloom 12", { 2, 0.0f, 1.0f, 0.0f }, { 2, 12.0f, 0.0f, 4.0f }, 2.0f, -1.0f },
        { "grit 9 -> cream 0 vint", { 1, 9.0f, 0.0f, 0.0f }, { 0, 0.0f, 1.0f, 0.0f }, 0.0f, -1.0f },
        { "cream 6 -> bloom 9 at 8x", { 0, 6.0f, 1.0f, 0.0f }, { 2, 9.0f, 1.0f, 0.0f }, 3.0f, -1.0f },
        { "bloom 9 -> cream 6 with os change", { 2, 9.0f, 0.0f, 0.0f }, { 0, 6.0f, 1.0f, 0.0f }, 1.0f, 3.0f },
    };

    const auto apply = [](BqtAudioProcessor& p, const Sound& s)
    {
        setParam(p, "aSatType", s.type == 1 ? 1.0f : 0.0f);
        setParam(p, "bSatType", s.type == 1 ? 1.0f : 0.0f);
        setParam(p, "satTube", s.type == 2 ? 1.0f : 0.0f);
        setParam(p, "aDrive", s.drive);
        setParam(p, "bDrive", s.drive);
        setParam(p, "vintage", s.vintage);
        setParam(p, "aHighGain", s.highGain);
    };

    for (const auto& item : cases)
        for (int hostBlock : { 256, 2048 })
        {
            auto p = makeProcessor(hostBlock);
            setParam(*p, "osRealtime", item.oversampling);
            p->compare().synchronize();
            apply(*p, item.b);
            p->compare().select(1);
            apply(*p, item.b);
            p->compare().select(0);
            apply(*p, item.a);
            p->prepareToPlay(sampleRate, hostBlock);

            const auto blocks = static_cast<int>(sampleRate * 0.9) / hostBlock;
            auto switchedToB = false, switchedToA = false;
            const auto out = renderSwitching(*p, hostBlock, 0.9, [&](int b)
            {
                if (b == blocks / 3)
                {
                    switchedToB = p->compare().select(1);
                    if (item.hostOsAtSwitch >= 0.0f)
                        setParam(*p, "osRealtime", item.hostOsAtSwitch);
                }
                if (b == 2 * blocks / 3)
                    switchedToA = p->compare().select(0);
            });
            // A heavily driven sound can itself step more than 0.05 per sample: then the bound is that
            // steady sound's own worst step plus 10% (as for the autogain toggle in chain_tests.cpp).
            auto steady = 0.0f;
            for (int which = 0; which < 2; ++which)
            {
                const auto& sound = which == 0 ? item.a : item.b;
                auto held = makeProcessor(hostBlock);
                // B plays at the host's changed oversampling when the case changes it at the switch.
                setParam(*held, "osRealtime", which == 1 && item.hostOsAtSwitch >= 0.0f ? item.hostOsAtSwitch
                                                                                         : item.oversampling);
                apply(*held, sound);
                held->prepareToPlay(sampleRate, hostBlock);
                auto settled = renderSwitching(*held, hostBlock, 0.6, [](int) {});
                settled.erase(settled.begin(), settled.begin() + static_cast<long>(0.3 * sampleRate));
                steady = std::fmax(steady, worstStep(settled));
            }
            const auto step = worstStep(out);
            const auto limit = std::fmax(0.05f, 1.1f * steady);
            check(switchedToB && switchedToA, "the click test switched both ways");
            check(step < limit, "an A/B switch during playback is click-free");
            std::printf("a/b switch %s @%d: worst step %.4f (steady-state %.4f)\n", item.name, hostBlock, step, steady);
        }
}

// --- Recall atomicity, the held old sound, restore and history edges ------------------------------------------

// A 220 Hz sine at 0.5 on both channels, continuous across calls, so a processor can be rendered from
// anywhere (including from inside a parameter listener) and compared sample for sample with a twin.
struct SineSource
{
    double phase = 0.0;
    std::vector<float> out;

    void render(BqtAudioProcessor& p, int block, int blocks = 1)
    {
        juce::AudioBuffer<float> buffer(2, block);
        juce::MidiBuffer midi;
        for (int b = 0; b < blocks; ++b)
        {
            for (int i = 0; i < block; ++i)
            {
                const auto v = 0.5f * static_cast<float>(std::sin(phase));
                buffer.setSample(0, i, v);
                buffer.setSample(1, i, v);
                phase += 2.0 * juce::MathConstants<double>::pi * 220.0 / sampleRate;
            }
            p.processBlock(buffer, midi);
            for (int i = 0; i < block; ++i)
                out.push_back(buffer.getSample(0, i));
        }
    }
};

// The structural fade-out gain, exactly as applyStructuralTransitionGain computes it: sample k of the fade-out.
std::vector<float> fadeOutGains()
{
    const auto step = static_cast<float>(1.0 / juce::jmax(1.0, 0.004 * sampleRate));
    std::vector<float> gains;
    for (auto gain = 1.0f; gain > 0.0f;)
    {
        gain = juce::jlimit(0.0f, 1.0f, gain - step);
        gains.push_back(0.5f - 0.5f * std::cos(gain * juce::MathConstants<float>::pi));
    }
    return gains;
}

// True if `out`, from sample `from`, is `twin` (the same processor never switched) times the fade-out: the old
// sound, unchanged, fading out. Any new value reaching the DSP before the bottom breaks this.
bool fadesOutOldSound(const std::vector<float>& out, const std::vector<float>& twin, size_t from)
{
    const auto gains = fadeOutGains();
    for (size_t k = 0; k < gains.size(); ++k)
        if (from + k >= out.size() || from + k >= twin.size()
            || std::abs(out[from + k] - twin[from + k] * gains[k]) > 1.0e-6f)
            return false;
    return true;
}

// Calls `onWrite` for every host-visible parameter write, like a host's (slow) parameter listener.
struct WriteHook final : juce::AudioProcessorParameter::Listener
{
    WriteHook(BqtAudioProcessor& p, std::function<void()> callback) : processor(p), onWrite(std::move(callback))
    {
        for (auto* parameter : processor.getParameters())
            parameter->addListener(this);
    }
    ~WriteHook() override
    {
        for (auto* parameter : processor.getParameters())
            parameter->removeListener(this);
    }
    void parameterValueChanged(int, float) override
    {
        if (active)
        {
            ++writes;
            onWrite();
        }
    }
    void parameterGestureChanged(int, bool) override {}
    BqtAudioProcessor& processor;
    std::function<void()> onWrite;
    bool active = false;
    int writes = 0;
};

void runRecallAtomicityTests()
{
    // A: cream, Drive 0. B: bloom, Drive 18, Output -6, Vintage, a high shelf, M/S saturation. The writes go out
    // in parameter order: continuous ones first, the bloom switch (satTube) last.
    const auto soundA = [](BqtAudioProcessor& p) { setParam(p, "osRealtime", 0.0f); };
    const auto soundB = [](BqtAudioProcessor& p)
    {
        setParam(p, "osRealtime", 0.0f);
        setParam(p, "satMode", 1.0f);
        setParam(p, "vintage", 1.0f);
        setParam(p, "aHighGain", 3.0f);
        setParam(p, "aDrive", 18.0f);
        setParam(p, "bDrive", 18.0f);
        setParam(p, "aOutputTrim", -6.0f);
        setParam(p, "bOutputTrim", -6.0f);
        setParam(p, "satTube", 1.0f);
    };
    const auto makeSwitcher = [&](int hostBlock)
    {
        auto p = makeProcessor(hostBlock);
        p->compare().synchronize();
        p->compare().select(1);
        soundB(*p);
        p->compare().select(0); // back on A (the defaults); B holds soundB
        soundA(*p);
        p->prepareToPlay(sampleRate, hostBlock);
        return p;
    };

    for (int hostBlock : { 64, 256 })
    {
        auto p = makeSwitcher(hostBlock);
        auto twin = makeProcessor(hostBlock);
        soundA(*twin);
        twin->prepareToPlay(sampleRate, hostBlock);
        auto instant = makeSwitcher(hostBlock); // the same switch with an instant host

        SineSource source, twinSource, instantSource;
        const auto lead = static_cast<int>(0.1 * sampleRate) / hostBlock;
        source.render(*p, hostBlock, lead);
        twinSource.render(*twin, hostBlock, lead + static_cast<int>(0.05 * sampleRate) / hostBlock);
        instantSource.render(*instant, hostBlock, lead);
        instant->compare().select(1);
        instantSource.render(*instant, hostBlock, static_cast<int>(0.4 * sampleRate) / hostBlock);

        // A slow host listener: every write of the switch lets ~5 ms of audio run before the next write.
        WriteHook hook(*p, [&] { source.render(*p, hostBlock, juce::jmax(1, 256 / hostBlock)); });
        hook.active = true;
        const auto switchedAt = source.out.size();
        check(p->compare().select(1), "slow listener: the switch happens");
        hook.active = false;
        const auto committedAt = source.out.size();
        source.render(*p, hostBlock, static_cast<int>(0.4 * sampleRate) / hostBlock);

        const auto bottom = switchedAt + fadeOutGains().size();
        auto silentWhileWriting = true;
        for (auto i = bottom; i < committedAt; ++i)
            silentWhileWriting = silentWhileWriting && std::fpclassify(source.out[i]) == FP_ZERO;
        // After the bottom both land the same complete sound from reset state, at a different phase of the input:
        // compare their 10 ms envelopes. A late (partial) adoption would ramp the trim/drive or fade a second time.
        auto worstEnvelope = 0.0f;
        for (size_t offset = 0; offset + 480 <= static_cast<size_t>(0.3 * sampleRate); offset += 480)
        {
            const auto peakOf = [&](const std::vector<float>& out, size_t from)
            {
                auto peak = 0.0f;
                for (auto i = from + offset; i < from + offset + 480 && i < out.size(); ++i)
                    peak = std::fmax(peak, std::abs(out[i]));
                return peak;
            };
            const auto slow = peakOf(source.out, committedAt);
            const auto quick = peakOf(instantSource.out, bottom);
            worstEnvelope = std::fmax(worstEnvelope, std::abs(slow - quick) / std::fmax(quick, 1.0e-6f));
        }
        std::printf("a/b slow listener @%d: %d writes over %.1f ms; landed envelope vs an instant switch: worst %.2f%%\n",
                    hostBlock, hook.writes, 1000.0 * static_cast<double>(committedAt - switchedAt) / sampleRate,
                    100.0f * worstEnvelope);
        check(hook.writes >= 6 && committedAt > bottom, "slow listener: the fade reaches its bottom during the writes");
        check(fadesOutOldSound(source.out, twinSource.out, switchedAt),
              "slow listener: the fade-out is the old sound, untouched by the writes already made");
        check(silentWhileWriting, "slow listener: the fade holds at its bottom until the last write (no partial sound)");
        // 10 ms windows at different input phases differ by ~2%; a late trim or drive ramp is tens of percent.
        check(worstEnvelope < 0.05f,
              "slow listener: after the last write the complete sound lands as with an instant switch (no ramp, no second fade)");
        check(worstStep(source.out) < 0.05f, "slow listener: click-free");
    }
}

void runHeldOldSoundTests()
{
    // bloom Drive 0 -> 18: nothing of the new drive (or the wet path it starts) may be heard before the bottom.
    // Same for a pure continuous change (Output trim, EQ gain) and with oversampling on.
    struct Case
    {
        const char* name;
        std::function<void(BqtAudioProcessor&)> b;
        float oversampling;
    };
    const Case cases[] {
        { "bloom drive 0 -> 18", [](BqtAudioProcessor& p) { setParam(p, "aDrive", 18.0f); setParam(p, "bDrive", 18.0f); }, 0.0f },
        { "bloom drive 0 -> 18 at 2x", [](BqtAudioProcessor& p) { setParam(p, "aDrive", 18.0f); setParam(p, "bDrive", 18.0f); }, 1.0f },
        { "trims and gains", [](BqtAudioProcessor& p)
          {
              setParam(p, "inputTrim", 6.0f);
              setParam(p, "aLowGain", -4.0f);
              setParam(p, "bHighGain", 5.0f);
              setParam(p, "aMix", 50.0f);
              setParam(p, "aOutputTrim", -9.0f);
          }, 1.0f },
    };
    for (const auto& item : cases)
        for (int hostBlock : { 256, 2048 })
        {
            const auto soundA = [&](BqtAudioProcessor& p)
            {
                setParam(p, "osRealtime", item.oversampling);
                setParam(p, "satTube", 1.0f);
            };
            auto p = makeProcessor(hostBlock);
            p->compare().synchronize();
            soundA(*p);
            p->compare().copyToOther();
            p->compare().select(1);
            item.b(*p);
            p->compare().select(0);
            p->prepareToPlay(sampleRate, hostBlock);
            auto twin = makeProcessor(hostBlock);
            soundA(*twin);
            twin->prepareToPlay(sampleRate, hostBlock);

            SineSource source, twinSource;
            const auto lead = static_cast<int>(0.2 * sampleRate) / hostBlock;
            source.render(*p, hostBlock, lead);
            twinSource.render(*twin, hostBlock, lead + 2);
            const auto switchedAt = source.out.size();
            check(p->compare().select(1), "held sound: the switch happens");
            source.render(*p, hostBlock, static_cast<int>(0.2 * sampleRate) / hostBlock);
            const auto held = fadesOutOldSound(source.out, twinSource.out, switchedAt);
            std::printf("a/b held old sound %s @%d: %s\n", item.name, hostBlock, held ? "yes" : "NO");
            check(held, "a recall fades out the old sound; the new values wait for the bottom");
        }
}

void runRestoreHistoryTests()
{
    // The review's sequence: A drive 5, switch to B, edit B to 9, the host restores sound C (both slots C, A
    // selected). The history describes a sound that is gone: undo and redo do nothing; nothing stale comes back.
    {
        auto p = makeProcessor();
        EditorUndo undo { *p };
        p->compare().synchronize();
        auto c = makeProcessor();
        setParam(*c, "aDrive", 3.0f);
        const auto soundC = stateText(*c);

        undo.step([&] { setParam(*p, "aDrive", 5.0f); });
        undo.step([&] { p->compare().select(1); });
        undo.step([&] { setParam(*p, "aDrive", 9.0f); });
        check(undo.undo(), "restore/undo setup: one step undone (a redo exists)");
        loadStateText(*p, soundC);
        const auto restored = allValues(*p);
        check(! undo.undo() && ! undo.redo(), "after a host restore the plugin's undo and redo do nothing");
        check(p->compare().selected() == 0 && sameValues(allValues(*p), restored), "restore then undo: still C on A");
        p->compare().select(1);
        check(sameValues(allValues(*p), restored), "restore then undo: B holds C, not a revived old slot");

        // New edits after the restore are a fresh history.
        undo.step([&] { setParam(*p, "aDrive", 7.0f); });
        check(undo.undo() && plain(*p, "aDrive") == 3.0f && ! undo.undo(), "history restarts after a restore");
    }

    // An edit whose capture began before a restore and ended after it records nothing.
    {
        auto p = makeProcessor();
        EditorUndo undo { *p };
        p->compare().synchronize();
        undo.begin();
        setParam(*p, "aDrive", 4.0f);
        loadStateText(*p, stateText(*makeProcessor()));
        setParam(*p, "aDrive", 6.0f);
        undo.finish();
        check(undo.history.undoSteps() == 0 && ! undo.undo() && plain(*p, "aDrive") == 6.0f,
              "an edit spanning a restore is not recorded against the pre-restore sound");
    }

    // The editor's timer drops the history too (no use of it needed), and a restore on another thread counts.
    {
        auto p = makeProcessor();
        EditorUndo undo { *p };
        p->compare().synchronize();
        undo.step([&] { setParam(*p, "aDrive", 5.0f); });
        const auto text = stateText(*makeProcessor());
        std::thread restorer([&] { loadStateText(*p, text); });
        restorer.join();
        check(undo.forgetIfRestored() && undo.history.undoSteps() == 0, "the timer clears the history after a restore");
        check(! undo.forgetIfRestored(), "and only once per restore");
    }
}

void runRestoreSeedTests()
{
    // Automation between a restore and the slots' next message-thread use stays in A (the live parameters);
    // B holds exactly the restored sound. Restore from another thread, as some hosts do.
    for (int fromThread = 0; fromThread < 2; ++fromThread)
    {
        auto p = makeProcessor();
        p->compare().synchronize();
        setParam(*p, "aDrive", 1.0f);
        p->compare().select(1);
        setParam(*p, "aDrive", 2.0f);

        auto c = makeProcessor();
        setParam(*c, "aDrive", 3.0f);
        setParam(*c, "vintage", 1.0f);
        const auto soundC = stateText(*c);
        if (fromThread != 0)
        {
            std::thread restorer([&] { loadStateText(*p, soundC); });
            restorer.join();
        }
        else
        {
            loadStateText(*p, soundC);
        }
        const auto restored = allValues(*p);
        setParam(*p, "aDrive", 12.0f); // automation, before the timer
        setParam(*p, "aMix", 30.0f);
        const auto automated = allValues(*p);

        check(p->compare().selected() == 0, "restore then automation: A selected");
        p->compare().select(1);
        check(sameValues(allValues(*p), restored), "restore then automation: B holds exactly the restored sound");
        p->compare().select(0);
        check(sameValues(allValues(*p), automated), "restore then automation: A is the live (automated) sound");
    }
}

void runHistoryBoundaryTests()
{
    // 70 steps (edits and switches) into a 64-step history: exactly the last 64 undo, in order, with their slots;
    // then a redo branch is cut by a new edit.
    auto p = makeProcessor();
    EditorUndo undo { *p };
    p->compare().synchronize();
    std::vector<bqt::editor::EditState> states { undo.capture() };
    for (int i = 0; i < 70; ++i)
    {
        if (i % 5 == 4)
            undo.step([&] { p->compare().select(1 - p->compare().selected()); });
        else
            undo.step([&, i] { setParam(*p, "aDrive", static_cast<float>(i % 18) + 0.5f); });
        states.push_back(undo.capture());
    }
    check(undo.history.undoSteps() == bqt::editor::EditHistory::maxSteps, "the history holds 64 steps");

    auto ordered = true;
    for (int n = 1; n <= 64; ++n)
        ordered = ordered && undo.undo() && bqt::editor::editStatesMatch(undo.capture(), states[static_cast<size_t>(70 - n)]);
    check(ordered, "64 undos walk back step by step, slots and selection included");
    check(! undo.undo() && bqt::editor::editStatesMatch(undo.capture(), states[6]), "the 65th undo does nothing");

    for (int n = 1; n <= 3; ++n)
        undo.redo();
    check(bqt::editor::editStatesMatch(undo.capture(), states[9]), "redo walks forward");
    undo.step([&] { setParam(*p, "aMix", 25.0f); }); // a new branch
    check(! undo.redo(), "a new edit cuts the redo branch");
    check(undo.undo() && bqt::editor::editStatesMatch(undo.capture(), states[9]), "undo of the branch edit");
    check(undo.history.undoSteps() == 3 && undo.history.redoSteps() == 1, "the history after the branch");
}

void runFadeRaceTests()
{
    // Edits during a switch's fade-out are not heard before the bottom, so they land there together with the
    // switch: the output is sample for sample the same as making them at the moment of the switch. Covers a
    // preset load during the fade (an edit of the selected slot) and repeated switches within one fade.
    struct Case
    {
        const char* name;
        std::function<void(BqtAudioProcessor&)> setup;               // A live, B stored; before prepareToPlay
        std::function<void(BqtAudioProcessor&, int step)> during;    // step 0 at the switch, then once per block
        int steps;
    };
    const auto loadGlue = [](BqtAudioProcessor& p)
    {
        BqtPresetManager presets(p.state());
        for (int i = 0; i < presets.getPresets().size(); ++i)
            if (presets.getPresets()[i].factory && presets.getPresets()[i].name == "Cream Glue")
                return presets.loadPreset(i);
        return false;
    };
    const Case cases[] {
        { "preset load during the fade",
          [](BqtAudioProcessor& p)
          {
              setParam(p, "aDrive", 3.0f);
              p.compare().select(1);
              setParam(p, "aOutputTrim", -6.0f);
              p.compare().select(0);
          },
          [&](BqtAudioProcessor& p, int step)
          {
              if (step == 0)
                  p.compare().select(1);
              else
                  check(loadGlue(p), "preset during a fade: loads");
          },
          2 },
        { "repeated switches within the fade",
          [](BqtAudioProcessor& p)
          {
              p.compare().select(1);
              setParam(p, "satTube", 1.0f);
              setParam(p, "aDrive", 15.0f);
              setParam(p, "aOutputTrim", -6.0f); // B: bloom 15, -6 dB
              p.compare().select(0);
              setParam(p, "aDrive", 6.0f);
              setParam(p, "bDrive", 6.0f);
          },
          // B, A, B: all three before the bottom of the fade (4 ms = 192 samples) at either block size.
          [](BqtAudioProcessor& p, int step) { p.compare().select(step % 2 == 0 ? 1 : 0); },
          3 },
    };

    for (const auto& item : cases)
        for (int hostBlock : { 32, 64 })
        {
            // `spread` makes the steps once per block during the fade-out; the reference makes them all at once.
            std::vector<float> outputs[2];
            std::vector<float> stateAfter[2];
            for (int spread = 0; spread < 2; ++spread)
            {
                auto p = makeProcessor(hostBlock);
                p->compare().synchronize();
                item.setup(*p);
                p->prepareToPlay(sampleRate, hostBlock);
                SineSource source;
                source.render(*p, hostBlock, static_cast<int>(0.2 * sampleRate) / hostBlock);
                for (int step = 0; step < item.steps; ++step)
                {
                    item.during(*p, step);
                    if (spread != 0)
                        source.render(*p, hostBlock);
                }
                if (spread == 0)
                    source.render(*p, hostBlock, item.steps); // keep the two renders aligned
                source.render(*p, hostBlock, static_cast<int>(0.3 * sampleRate) / hostBlock);
                outputs[spread] = source.out;
                stateAfter[spread] = allValues(*p);
                p->compare().select(1 - p->compare().selected());
                stateAfter[spread].push_back(static_cast<float>(p->compare().selected()));
                const auto other = allValues(*p);
                stateAfter[spread].insert(stateAfter[spread].end(), other.begin(), other.end());
            }
            auto worst = 0.0f;
            for (size_t i = 0; i < std::min(outputs[0].size(), outputs[1].size()); ++i)
                worst = std::fmax(worst, std::abs(outputs[0][i] - outputs[1][i]));
            std::printf("a/b %s @%d: worst difference from the same edits at the switch %.3g, worst step %.4f\n",
                        item.name, hostBlock, worst, worstStep(outputs[1]));
            check(outputs[0].size() == outputs[1].size() && worst < 1.0e-6f,
                  "edits during a switch's fade-out land at its bottom, exactly as if made with the switch");
            check(sameValues(stateAfter[0], stateAfter[1]), "edits during a fade: the same slots afterwards");
            check(worstStep(outputs[1]) < 0.05f, "edits during a fade: click-free");
        }
}

} // namespace

int runCompareTests()
{
    runParameterListTests();
    runSlotTests();
    runStateTests();
    runPresetTests();
    runUndoTests();
    runFadeTests();
    runClickTests();
    runRecallAtomicityTests();
    runHeldOldSoundTests();
    runRestoreHistoryTests();
    runRestoreSeedTests();
    runHistoryBoundaryTests();
    runFadeRaceTests();
    if (compareFailures == 0)
        std::printf("A/B compare tests passed.\n");
    return compareFailures;
}

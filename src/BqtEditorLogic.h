#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include "BqtCompareSlots.h"
#include "BqtParameterIds.h"
#include "BqtParameterSnapshot.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

// Editor decisions kept free of components so the chain tests can cover them headlessly.
namespace bqt::editor
{
// Every parameter the editor's undo stack records: the processor's parameters minus workflow
// state, so undo never flips bypass or oversampling back under the user.
inline juce::StringArray undoableParameterIds(const juce::AudioProcessor& processor)
{
    juce::StringArray ids;
    for (const auto* parameter : processor.getParameters())
        if (const auto* withId = dynamic_cast<const juce::AudioProcessorParameterWithID*>(parameter))
            if (! workflowParameterIds().contains(withId->paramID))
                ids.add(withId->paramID);

    return ids;
}

// One entry of the editor's undo history: the undoable parameters and the A/B slots (which slot is
// selected and the other slot's stored values), so a switch or a copy is a step like any edit.
struct EditState
{
    ParameterSnapshot parameters;
    CompareSlots::Frame compare;
};

inline bool editStatesMatch(const EditState& a, const EditState& b)
{
    return snapshotsMatch(a.parameters, b.parameters) && a.compare == b.compare;
}

// The editor's undo/redo stacks (the editor captures and restores the states).
class EditHistory
{
public:
    static constexpr size_t maxSteps = 64;

    // Records one step if anything changed between `before` and `after`.
    void record(EditState before, const EditState& after)
    {
        if (editStatesMatch(before, after))
            return;
        undoStack.push_back(std::move(before));
        redoStack.clear();
        if (undoStack.size() > maxSteps)
            undoStack.erase(undoStack.begin());
    }

    // A host state restore replaces the sound and both A/B slots, so every recorded step (its parameters and its
    // slot frame) describes a sound that is gone: undoing one would bring back stale slots and a wrong selected
    // slot. The editor passes CompareSlots::restoreGeneration() before every use; on a change the history is
    // cleared and this returns true, so the editor also drops any capture opened before the restore.
    bool followRestoreGeneration(std::uint32_t generation)
    {
        if (generation == restoreGeneration)
            return false;
        restoreGeneration = generation;
        undoStack.clear();
        redoStack.clear();
        return true;
    }

    // The restore generation the entries belong to (see followRestoreGeneration).
    std::uint32_t generation() const { return restoreGeneration; }

    size_t undoSteps() const { return undoStack.size(); }
    size_t redoSteps() const { return redoStack.size(); }

    // The state to restore, or nothing if there is no step. `current` goes on the opposite stack.
    std::optional<EditState> undo(EditState current) { return step(undoStack, redoStack, std::move(current)); }
    std::optional<EditState> redo(EditState current) { return step(redoStack, undoStack, std::move(current)); }

private:
    static std::optional<EditState> step(std::vector<EditState>& from, std::vector<EditState>& to, EditState current)
    {
        if (from.empty())
            return std::nullopt;
        auto target = std::move(from.back());
        from.pop_back();
        to.push_back(std::move(current));
        return target;
    }

    std::vector<EditState> undoStack, redoStack;
    std::uint32_t restoreGeneration = 0;
};

// Text of the A/B copy button and its help: it copies the selected slot to the other one.
inline const char* compareCopyText(int selectedSlot)  { return selectedSlot == 0 ? "a > b" : "b > a"; }
inline const char* compareCopyTitle(int selectedSlot) { return selectedSlot == 0 ? "Copy A to B" : "Copy B to A"; }
inline const char* compareCopyHelp(int selectedSlot)
{
    return selectedSlot == 0 ? "Copies A to B." : "Copies B to A.";
}

// Tracks which controls are inside a genuine user gesture (drag, wheel step, double-click reset,
// accessibility set). JUCE nests these notifications -- a double-click reset arrives inside the
// mouse-down drag -- so this counts depth rather than holding a bool that would clear mid-drag.
class UserGestureTracker
{
public:
    void begin(const void* control) { ++depths[control]; }

    // Returns true when the outermost gesture on this control has ended.
    bool end(const void* control)
    {
        const auto found = depths.find(control);
        if (found == depths.end())
            return true;

        if (--found->second > 0)
            return false;

        depths.erase(found);
        return true;
    }

    bool isActive(const void* control) const { return depths.count(control) != 0; }

private:
    std::map<const void*, int> depths;
};

// A control is mirrored onto the other side only for a user gesture on the source itself. Value
// changes that arrive through the parameter attachment (host automation, preset loads,
// setStateInformation, undo) must not be mirrored or written back to the host, even while the
// mouse rests on the knob.
inline bool shouldMirrorLinkedEdit(bool mirrorActive, bool sourceInUserGesture, bool alreadyMirroring)
{
    return mirrorActive && sourceInUserGesture && ! alreadyMirroring;
}

// The two link groups. Sat type is not in either: its one button always sets both sides.
enum class LinkGroup { eq, sat };

inline const char* linkParameterId(LinkGroup group)
{
    return group == LinkGroup::eq ? "eqLink" : "satLink";
}

// Per-side parameter suffixes each link covers.
inline const juce::StringArray& linkGroupSuffixes(LinkGroup group)
{
    static const juce::StringArray eq { "LowGain", "LowFreq", "HighGain", "HighFreq" };
    static const juce::StringArray sat { "Drive", "Mix", "OutputTrim" };
    return group == LinkGroup::eq ? eq : sat;
}

// Linking happens in the processor (side B follows side A), so a linked edit writes only side A
// and the editor mirrors nothing. Ctrl-drag moves both sides only while the group is unlinked.
inline bool ctrlMirrorsBothSides(bool groupLinked, bool controlDown)
{
    return controlDown && ! groupLinked;
}

// The parameter a side's control is attached to: while linked, side B displays and edits side A's.
inline juce::String attachedParameterId(int sideIndex, const juce::String& suffix, bool groupLinked)
{
    return sidePrefix(groupLinked ? 0 : sideIndex) + suffix;
}

// Writes for unlinking a group from the UI: side B takes side A's current (normalised) values, so
// nothing jumps when B starts playing its own parameters again. A and B share ranges.
inline ParameterSnapshot unlinkCopyWrites(LinkGroup group, const std::function<float(const juce::String&)>& normalisedValueOf)
{
    ParameterSnapshot writes;
    for (const auto& suffix : linkGroupSuffixes(group))
        writes.emplace_back(sidePrefix(1) + suffix, normalisedValueOf(sidePrefix(0) + suffix));

    return writes;
}

// The sat type control shows one of three types: 0 cream, 1 grit, 2 tube. Tube is the global
// satTube switch; while it is off the type is side A's SatType (the sides' 2-choice parameters
// keep their meaning, so old sessions and automation are unchanged).
inline int displayedSatTypeIndex(bool tubeOn, int sideATypeIndex)
{
    return tubeOn ? 2 : (sideATypeIndex == 1 ? 1 : 0);
}

// Displayed names of the three types, indexed like displayedSatTypeIndex. The third type is "bloom"
// to the user; in code it is Tube (bqt::TubeModel, SaturationType::tube, the satTube parameter ID and
// state key). Display text only: change it here (the switch layout does not depend on label width).
inline constexpr const char* satTypeLabels[] { "cream", "grit", "bloom" };

// Each click steps cream -> grit -> tube -> cream.
inline int nextSatTypeIndex(int displayedIndex)
{
    return (displayedIndex + 1) % 3;
}

// Normalised parameter writes for one click from the displayed type (one undo step together).
// Cream -> grit sets both sides to Grit; grit -> tube only turns Tube on; tube -> cream turns it
// off and puts both sides back on Cream.
inline ParameterSnapshot satTypeClickWrites(int displayedIndex)
{
    switch (displayedIndex)
    {
        case 0:  return { { "aSatType", 1.0f }, { "bSatType", 1.0f } };
        case 1:  return { { "satTube", 1.0f } };
        default: return { { "satTube", 0.0f }, { "aSatType", 0.0f }, { "bSatType", 0.0f } };
    }
}
} // namespace bqt::editor

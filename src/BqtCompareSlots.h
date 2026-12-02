#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include "BqtParameterIds.h"
#include "BqtParameterSnapshot.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace bqt
{
// A/B compare: two working slots of the sound settings. Each slot holds what a preset holds (every
// parameter except workflowParameterIds), so oversampling, bypass and the editor size are never
// switched. The selected slot is always the live parameters; only the other slot is stored here.
//
// The slots are a working comparison and are not saved: a fresh instance, and every state restore,
// starts with the current sound in both slots and A selected. Not a host parameter, so automation and
// the parameter list are unchanged. Owned by the processor so they outlive the editor.
//
// Message thread only, except restored(), restoreGeneration() and the recall counters, which are any thread.
class CompareSlots final
{
public:
    // What the undo history records next to the parameters: which slot is selected and the stored
    // values of the other one.
    struct Frame
    {
        int selected = 0;
        editor::ParameterSnapshot other;

        bool operator==(const Frame& rhs) const
        {
            return selected == rhs.selected && editor::snapshotsMatch(other, rhs.other);
        }
        bool operator!=(const Frame& rhs) const { return ! (*this == rhs); }
    };

    // One recall (a switch, or the undo/redo of one) in progress on the message thread. The audio thread sees it
    // begin before any of its parameter writes, holds the sound it had (it stops reading the parameters) and fades
    // that out; it adopts the parameters only once the recall is committed, which this does when it goes out of
    // scope, after the last write. So the bottom of the fade always lands the complete new sound, however long the
    // host's parameter listeners take, and a late write can neither ramp nor start a second fade.
    class Recall final
    {
    public:
        explicit Recall(CompareSlots& slotsToUse) noexcept : slots(slotsToUse) { slots.recallsBegun.fetch_add(1); }
        ~Recall() { slots.recallsCommitted.store(slots.recallsBegun.load()); }
        Recall(const Recall&) = delete;
        Recall& operator=(const Recall&) = delete;

    private:
        CompareSlots& slots;
    };

    explicit CompareSlots(juce::AudioProcessorValueTreeState& stateToUse) : state(stateToUse)
    {
        for (auto* parameter : state.processor.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter))
                if (! workflowParameterIds().contains(ranged->getParameterID()))
                    parameters.push_back(ranged);
    }

    // A restored state starts a fresh comparison: `values` (live(), taken by setStateInformation right after the
    // restore) fill both slots, A selected. Any thread except the audio thread; the slots take it on their next
    // message-thread use, from exactly these values, whatever automation has moved since. Also bumps
    // restoreGeneration(), which tells the editor that its undo history describes a sound that is gone.
    void restored(editor::ParameterSnapshot values)
    {
        {
            const std::scoped_lock lock(restoredLock);
            restoredValues = std::move(values);
        }
        restores.fetch_add(1);
    }
    std::uint32_t restoreGeneration() const noexcept { return restores.load(); }

    void synchronize()
    {
        if (const auto generation = restores.load(); generation != seededGeneration)
        {
            const std::scoped_lock lock(restoredLock);
            seededGeneration = generation;
            seeded = true;
            selectedSlot = 0;
            other = restoredValues;
            return;
        }
        if (seeded)
            return;
        // A fresh instance: the current sound in both slots.
        seeded = true;
        selectedSlot = 0;
        other = live();
    }

    int selected()
    {
        synchronize();
        return selectedSlot;
    }

    Frame frame()
    {
        synchronize();
        return { selectedSlot, other };
    }

    // The restore the slots are seeded from now (message thread). Undo/redo takes it before its writes and hands it
    // to restoreFrame.
    std::uint32_t seededRestoreGeneration()
    {
        synchronize();
        return seededGeneration;
    }

    // Undo/redo: puts the slot bookkeeping back. The caller writes the frame's live parameters inside a Recall if
    // the step changes the selected slot, so it sounds like a switch. `generation` is seededRestoreGeneration() from
    // before those writes: if a host restore landed meanwhile, the frame describes a sound that is gone and the
    // restored slots are kept.
    void restoreFrame(const Frame& frame, std::uint32_t generation)
    {
        synchronize();
        if (seededGeneration != generation)
            return;
        selectedSlot = juce::jlimit(0, 1, frame.selected);
        other = frame.other;
    }

    // Recalls begun / committed so far (see Recall). The audio thread fades on a new begun count and adopts the
    // parameters at the bottom of the fade only when committed == begun. Any thread.
    std::uint32_t recallCount() const noexcept { return recallsBegun.load(); }
    std::uint32_t committedRecallCount() const noexcept { return recallsCommitted.load(); }

    // Switches to `slot`: the current sound is kept as the slot being left, and the chosen slot's
    // values are written as ordinary parameter changes. Returns false if `slot` is already selected.
    bool select(int slot)
    {
        synchronize();
        if (slot < 0 || slot > 1 || slot == selectedSlot)
            return false;
        auto target = std::exchange(other, live());
        selectedSlot = slot;
        // Nothing to fade when the slots sound the same.
        if (editor::changedSnapshotEntries(target, other).empty())
            return true;
        const Recall recall(*this);
        write(target, seededGeneration);
        return true;
    }

    // "a > b" / "b > a": the other slot takes the current sound. Nothing audible changes.
    void copyToOther()
    {
        synchronize();
        other = live();
    }

    // The current values of every slot parameter. Reads only the parameters' atomics, so any thread.
    editor::ParameterSnapshot live() const
    {
        editor::ParameterSnapshot values;
        values.reserve(parameters.size());
        for (auto* parameter : parameters)
            values.emplace_back(parameter->getParameterID(), parameter->getValue());
        return values;
    }

    // Writes the entries of `values` that differ from the live ones, each as its own complete host
    // gesture (like a preset load or an undo step). Unchanged parameters get no write and no gesture.
    // A host restore that lands meanwhile (e.g. from a parameter listener) wins: the remaining writes are dropped.
    // `generation`: the restore the values belong to (seededRestoreGeneration() when they were chosen).
    void write(const editor::ParameterSnapshot& values, std::uint32_t generation)
    {
        for (const auto& [id, value] : editor::changedSnapshotEntries(values, live()))
        {
            if (restores.load() != generation)
                return;
            if (auto* parameter = state.getParameter(id); parameter != nullptr && std::isfinite(value))
            {
                parameter->beginChangeGesture();
                // The host may restore from its gesture callback: then this write is stale too.
                if (restores.load() == generation)
                    parameter->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, value));
                parameter->endChangeGesture();
            }
        }
    }

private:
    juce::AudioProcessorValueTreeState& state;
    std::vector<juce::RangedAudioParameter*> parameters;
    editor::ParameterSnapshot other;
    int selectedSlot = 0;
    bool seeded = false;                 // message thread
    std::uint32_t seededGeneration = 0;  // message thread: the restore the slots were last seeded from
    std::mutex restoredLock;             // never taken on the audio thread
    editor::ParameterSnapshot restoredValues;
    std::atomic<std::uint32_t> restores { 0 };
    std::atomic<std::uint32_t> recallsBegun { 0 };
    std::atomic<std::uint32_t> recallsCommitted { 0 };
};
} // namespace bqt

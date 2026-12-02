# BQST Manual

## Overview

BQST is a stereo mastering EQ and saturation plugin inspired by a two-module 500-series rack. The left module is a broad Baxandall-style low/high shelf EQ. The right module is a saturation stage with three types, Cream, Grit and bloom, and VU-style output meters.

The signal flow is:

```text
Input Trim -> EQ -> Saturation -> Mix -> Output Trim
```

## Top Bar

**Input** adjusts the level feeding the EQ and saturation. Hold Control while dragging Input to compensate both Output controls in the opposite direction.

**EQ L/R or EQ M/S** selects how the EQ module is routed.

**EQ Link** links the two EQ sides (both gains and both frequencies). When linked, the R/S side follows the L/M side: both sets of knobs show and edit the L/M values, and any automation recorded on the R/S EQ controls is ignored. Turn EQ Link off to edit one side on its own; turning it off from the button copies the L/M settings to R/S first, so nothing jumps. With Link off, hold Control while dragging to move both sides together.

**Sat L/R or Sat M/S** selects how the saturation module is routed.

**Sat Link** links the two saturation sides (Drive, Mix and Output). When linked, the R/S side follows the L/M side: both sets of knobs show and edit the L/M values, and any automation recorded on the R/S saturation controls is ignored. Turn Sat Link off to edit one side on its own; turning it off from the button copies the L/M settings to R/S first, so nothing jumps. With Link off, hold Control while dragging to move both sides together. Sat Type always applies to both sides, linked or not.

**Realtime Oversampling** sets oversampling during normal playback.

**Render Oversampling** sets oversampling for offline export.

**Autogain** compensates saturation drive level so changes are easier to compare. It is a static, drive-based correction measured offline, not a live loudness follower, so the match varies with the source. Grit's correction is measured on full mixes and Cream's on several kinds of material. bloom's is calibrated for mastering-level material: quieter input comes out somewhat louder as Drive rises.

**A / B** (next to Save) keeps two versions of the sound to compare. Click a or b to switch; each keeps its own edits. **a > b** (or **b > a** while on b) copies the version you hear to the other one. Each switch is a very short fade out and back in, so it never clicks. The two versions hold what a preset holds, so oversampling, Bypass and the window size stay as they are; a preset you load goes into the version you are on. Switching and copying are undo steps like any other change. A / B is a working comparison and is not saved with the session: when you reopen a project, both versions are the sound it was saved with, and a is selected.

**Bypass** bypasses the whole plugin with a short fade and dimmed faceplate.

**Resizing:** drag the grip in the bottom-right corner to make the window any size from 75% to 200% of its normal size; it keeps its proportions and stops growing at the bottom of the screen. Double-click the grip to return to the normal size. The size is remembered with the project.

## Presets

Use the preset strip above the top bar to load factory or user presets. The arrow buttons step through presets. The Save button writes the current sound settings as a user preset.

User presets are saved as `.bqstpreset` files in:

```text
~/Library/BQST/Presets
```

Presets save sound settings only. Utility/session controls such as plugin size, realtime/render oversampling, and global bypass are not saved into presets.

## EQ Module

The EQ has independent controls for its two sides, the l/m and r/s columns. Depending on the top-bar mode, these represent either L/R or M/S.

**HF** boosts or cuts the high shelf from -6 dB to +6 dB.

**HF Freq** selects the high shelf frequency.

**LF Freq** selects the low shelf frequency.

**LF** boosts or cuts the low shelf from -6 dB to +6 dB.

The EQ is intentionally broad and smooth. It is meant for tonal shaping rather than narrow corrective work.

## Saturation Module

The saturation module has independent Drive, Mix, and Output controls for each side (the l/m and r/s columns).

**Saturation type** steps through Cream, Grit and bloom. It always sets both sides.

**Cream** is a smooth, dense saturation in the op-amp tradition: it thickens the low end, adds
harmonic density through the mids and top, and rounds peaks gently. It moves continuously from
transparent at 0 dB to heavily saturated at 18 dB, and each step of the knob adds a similar
amount of saturation, so subtle settings get plenty of travel.

**Grit** is a firmer transformer-style saturation character with more bite and a harder edge. It
suits drums, guitars and vocals that need to cut.

**bloom** is valve-style saturation, from gentle warmth to heavy drive. Low settings add a soft,
rounded warmth; higher up it thickens and drives harder. Like the others it is transparent at 0 dB
of Drive. Its loudness matching is calibrated for mastering-level material; quieter input comes out
somewhat louder as Drive rises, so trim Output to taste.

**Vintage** softens the top end after saturation with a broad, gentle shelf, for all three types. It works on the saturated signal at full strength whenever it is on, even with Drive at 0, so the tone does not shift as Drive leaves 0. It has no effect while Mix is at 0.

**Drive** controls how hard the saturation stage is pushed.

**Mix** blends the saturated signal with the dry signal. At 100%, the output is fully wet.

**Output** trims the final level for each side from -16 dB to +16 dB.

When Drive is at 0 dB, the saturation stage is effectively bypassed (with Vintage on, only the Vintage shelf remains).

## VU Meters

The VU meters show saturation-module output level. They are calibrated around:

```text
0 VU = -18 dBFS
```

They are designed to move like musical level meters rather than fast peak meters.

## Mouse And Keyboard

Drag a knob to adjust it.

Hold Shift while dragging for finer control.

Double-click the Input, HF, LF, Drive, Mix or Output knob to reset it to its default (0 dB, or 100% for Mix). The frequency knobs have no double-click reset.

Control-double-click the Input knob to reset both Output knobs to 0 dB.

Hover over a knob to see its current value.

Command-Z undoes the last plugin UI edit, including an A / B switch or copy. Shift-Command-Z redoes it.

## Format Notes

BQST builds as VST3, AU, and Standalone on macOS. Use VST3 for Ableton/Reaper-style workflows. Use AU for Logic.

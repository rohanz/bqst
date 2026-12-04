#pragma once

// The path a Drive move takes through a saturation type's own drive.
//
// The processor's Drive smoother ramps the knob linearly over 20 ms. Cream maps the knob through its taper, whose
// drive rises about ten times faster per knob dB below 1 dB than above (0 -> 0.43 over the first dB, then about 0.04
// per dB), so a linear knob ramp to or from 0 changes the sound much faster over its last or first 50 samples than over
// the rest, and the output bends there. Instead a Cream move runs at an even pace in Cream's drive (the gain the
// clipper sees): the linear ramp's progress is taken from the knob smoother and mapped back to the knob value at that
// drive, which then goes to the model and the autogain exactly as before. Both ends of a move are the exact knob
// values, so with the Drive held every value reaching the DSP is unchanged.
//
// Grit and bloom keep the linear knob ramp (no taper here). For bloom the same mapping through its internal drive
// (dB) was measured and left out: its remaining roughness on fast moves is the valve stages settling, which the path
// does not change, and the faster passes through the top of its range moved the output level further from the held
// levels (the compensation's rise slew lags behind).
//
// Real time: a binary search over the generated taper table, no allocation.

#include "BqtCreamModel.h"

#include <algorithm>
#include <functional>

namespace bqt
{
// A strictly increasing map between the knob (0..1) and a type's internal drive, and its inverse.
struct DriveTaper
{
    double (*toDrive)(double knob01);
    double (*toKnob)(double drive);
};

namespace drive_path_detail
{
inline double creamDrive(double knob01) { return CreamModel::driveForKnob(knob01 * 18.0); }

// The inverse of CreamModel::driveForKnob: the table is strictly increasing (BqstCreamTests and BqstDspTests check
// it), linearly interpolated on its knob grid.
inline double creamKnob(double drive)
{
    const auto* table = cream::knobDrive;
    const auto n = cream::knobPoints;
    if (! (drive > table[0]))
        return 0.0;
    if (! (drive < table[n - 1]))
        return 1.0;
    const auto upper = std::upper_bound(table, table + n, drive);
    const auto i = static_cast<int>(upper - table) - 1; // table[i] <= drive < table[i + 1]
    const auto t = (drive - table[i]) / (table[i + 1] - table[i]);
    return (static_cast<double>(i) + t) * cream::knobStepDb / 18.0;
}
} // namespace drive_path_detail

inline constexpr DriveTaper creamDriveTaper { drive_path_detail::creamDrive, drive_path_detail::creamKnob };

// One Drive move along a taper: from knob `from` to knob `to` (0..1), driven by the linear knob ramp's progress.
// knob(linear) is the knob the move has reached when the linear ramp is at `linear`: the same share of the way in the
// taper's drive. No taper, either end, or no move: `linear` itself, exactly.
class DriveMove
{
public:
    void begin(const DriveTaper* moveTaper, float fromKnob, float toKnob) noexcept
    {
        taper = moveTaper;
        from = fromKnob;
        to = toKnob;
        if (taper != nullptr)
        {
            start = taper->toDrive(from);
            end = taper->toDrive(to);
        }
    }

    const DriveTaper* along() const noexcept { return taper; }

    float knob(float linear) const noexcept
    {
        const std::equal_to<float> same;
        if (taper == nullptr || same(linear, to) || same(linear, from) || same(from, to))
            return linear;
        const auto share = std::clamp((static_cast<double>(linear) - from) / (static_cast<double>(to) - from), 0.0, 1.0);
        const auto value = static_cast<float>(taper->toKnob(start + (end - start) * share));
        return std::clamp(value, std::min(from, to), std::max(from, to));
    }

private:
    const DriveTaper* taper = nullptr;
    float from = 0.0f, to = 0.0f;
    double start = 0.0, end = 0.0;
};
} // namespace bqt

#pragma once

// Per-sample glide of a model's Drive-dependent control values between control blocks.
//
// The processor recomputes each saturation model's controls once per control block (16 host samples), for the Drive
// predicted at the next block's start. Applied at once, every block start would be a small step in the controls, and
// while the Drive ramps (a fast Drive move) those steps are corners in the output. Instead the values move linearly
// per sample from where they are to the new set, reaching it exactly at the last sample of the move. A new move
// started before the last one ended continues from where it has got to. With the Drive held the target equals the
// current values and nothing moves: the values are exactly the held ones.
//
// Real time: fixed arithmetic, no allocation.

#include <array>
#include <cstddef>

namespace bqt
{
template <size_t N>
class ControlGlide
{
public:
    using Values = std::array<double, N>;

    ControlGlide() = default;
    explicit ControlGlide(const Values& initial) noexcept : value(initial) {}

    // The values a model runs at this sample.
    const Values& values() const noexcept { return value; }
    bool moving() const noexcept { return left > 0; }

    // Land on `target` at once (prepare, reset, no glide).
    void jump(const Values& target) noexcept
    {
        value = target;
        left = 0;
    }

    // Move to `target` over `samples` samples (0: at once). Equal values do not move.
    void start(const Values& target, int samples) noexcept
    {
        if (samples <= 0 || value == target)
        {
            jump(target);
            return;
        }
        from = value;
        to = target;
        left = total = samples;
    }

    // One sample further; exactly the target at the move's last sample.
    void advance() noexcept
    {
        if (left <= 0)
            return;
        if (--left == 0)
        {
            value = to;
            return;
        }
        const auto t = static_cast<double>(total - left) / static_cast<double>(total);
        for (size_t i = 0; i < N; ++i)
            value[i] = from[i] + (to[i] - from[i]) * t;
    }

private:
    Values value {}, from {}, to {};
    int left = 0, total = 0;
};
} // namespace bqt

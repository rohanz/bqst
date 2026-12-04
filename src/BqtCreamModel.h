#pragma once

// Cream saturation: a soft-knee clipper between a high-shelf emphasis pair, with a low-passed
// even-harmonic path and its own DC blocker. Constants come from the generated BqtCreamParams.h
// (tools/cream_model). Per channel, at the oversampled rate, double precision, no allocation.
// Must stay sample-identical to tools/cream_model density/bqst_export.py:bqst_render (setKnob without a glide).
// In the plugin (setKnob with a glide length) the Drive-dependent values move per sample across each control block
// (bqt::ControlGlide): a fixed blend per sample while the knob moves, nothing while it is held.

#include "BqtControlGlide.h"
#include "BqtCreamParams.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace bqt
{
class CreamModel
{
public:
    struct FilterCoefficients
    {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    };
    struct DriveControls
    {
        double sampleRate = 176400.0;
        double knob = 0.0, drive = 0.0, color = 0.0, push = 0.0, biasOffset = 0.0, lowScale = 0.0;
        double appliedPostDb = 0.0, appliedPostRate = 0.0;
        FilterCoefficients postCoefficients;
    };
    void prepare(double sampleRate)
    {
        fs = sampleRate;
        setHighShelf(emphasis, cream::emphHz, cream::emphQ, cream::emphDb);
        setOnePoleLowpass(lowPath, cream::lf2Hz);
        setOnePoleHighpass(dcBlocker, cream::dcBlockerHz);
        applyKnob();
        landControls();
    }

    // Clears the filter state; a control move in progress lands at its end.
    void reset()
    {
        emphasis.reset();
        deemphasis.reset();
        lowPath.reset();
        dcBlocker.reset();
        landControls();
    }

    // Control rate. glideSamples 0 (the reference): the knob's values apply at once. glideSamples n > 0 (the plugin,
    // once per control block): they move per sample from where they are, reaching the knob's values at the n-th
    // following sample; a move not yet at its end continues from where it has got to. With the knob held nothing
    // moves: exactly the n = 0 output.
    void setKnob(double knobDb, int glideSamples = 0)
    {
        const auto changed = ! std::equal_to<double>{}(knobDb, controls.knob); // exact: only a real change recomputes
        if (changed)
        {
            controls.knob = knobDb;
            applyKnob();
        }
        if (changed || glide.moving())
        {
            glide.start(targetValues(), glideSamples);
            applyRunning();
        }
    }

    // Control values are separate from filter histories so stereo sharing cannot copy state.
    const DriveControls& driveControls() const noexcept { return controls; }
    void setDriveControls(const DriveControls& value)
    {
        if (! std::equal_to<double>{}(fs, value.sampleRate))
        {
            setKnob(value.knob);
            return;
        }
        controls = value;
        landControls();
    }
    void copyDriveFrom(const CreamModel& source) { setDriveControls(source.driveControls()); }

    double process(double x)
    {
        if (glide.moving())
        {
            glide.advance();
            applyRunning();
        }
        const auto& r = glide.values();
        if (r[vDrive] <= 0.0)
            return x;

        const auto push = r[vPush];
        const auto u = emphasis.process(x);
        const auto z = push * u;
        auto v = (clip(z + cream::bias) - controls.biasOffset) / push;
        const auto low = lowPath.process(z);
        v += r[vLowScale] * low * low;
        v = deemphasis.process(v);
        // Blended in with colour like the emphasis tilt: a full 5 Hz high-pass at knob 0.1 dB
        // would break continuity with the exact bypass.
        return v + (dcBlocker.process(v) - v) * r[vColor];
    }

    static double driveForKnob(double knobDb)
    {
        if (! std::isfinite(knobDb))
            return 0.0;
        const auto pos = std::clamp(knobDb / cream::knobStepDb, 0.0, static_cast<double>(cream::knobPoints - 1));
        const auto i = std::min(static_cast<int>(pos), cream::knobPoints - 2);
        const auto t = pos - i;
        return cream::knobDrive[i] * (1.0 - t) + cream::knobDrive[i + 1] * t;
    }

    // Same ramp as BQST's colorationRampScale: full strength at 6 dB of knob.
    static double colorForKnob(double knobDb) { return std::clamp(knobDb / 18.0 * 3.0, 0.0, 1.0); }

    static float autoGainForKnob(float knobDb)
    {
        if (knobDb <= 0.0f)
            return 1.0f;
        const auto pos = std::clamp(static_cast<double>(knobDb) / cream::autoGainStepDb, 0.0,
                                    static_cast<double>(cream::autoGainPoints - 1));
        const auto i = std::min(static_cast<int>(pos), cream::autoGainPoints - 2);
        const auto t = pos - i;
        const auto db = cream::autoGainDb[i] * (1.0 - t) + cream::autoGainDb[i + 1] * t;
        return static_cast<float>(std::pow(10.0, db / 20.0));
    }

private:
    // Transposed direct form II, matching scipy.signal.sosfilt.
    struct Biquad : FilterCoefficients
    {
        double z1 = 0.0, z2 = 0.0;
        double process(double x)
        {
            const auto y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
        void reset() { z1 = z2 = 0.0; }
    };

    static constexpr double pi = 3.14159265358979323846;

    static double clip(double x)
    {
        return x / std::pow(1.0 + std::pow(std::fabs(x), cream::knee), 1.0 / cream::knee);
    }

    void setHighShelf(Biquad& f, double f0, double q, double gainDb) const
    {
        const auto A = std::pow(10.0, gainDb / 40.0);
        const auto w0 = 2.0 * pi * f0 / fs;
        const auto cw = std::cos(w0), sw = std::sin(w0);
        const auto sq = 2.0 * std::sqrt(A) * (sw / (2.0 * q));
        const auto a0 = (A + 1.0) - (A - 1.0) * cw + sq;
        f.b0 = A * ((A + 1.0) + (A - 1.0) * cw + sq) / a0;
        f.b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw) / a0;
        f.b2 = A * ((A + 1.0) + (A - 1.0) * cw - sq) / a0;
        f.a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cw) / a0;
        f.a2 = ((A + 1.0) - (A - 1.0) * cw - sq) / a0;
    }

    void setOnePoleLowpass(Biquad& f, double fc) const
    {
        const auto k = std::tan(pi * fc / fs);
        f.b0 = f.b1 = k / (1.0 + k);
        f.b2 = f.a2 = 0.0;
        f.a1 = (k - 1.0) / (k + 1.0);
    }

    void setOnePoleHighpass(Biquad& f, double fc) const
    {
        const auto k = std::tan(pi * fc / fs);
        f.b0 = 1.0 / (1.0 + k);
        f.b1 = -f.b0;
        f.b2 = f.a2 = 0.0;
        f.a1 = (k - 1.0) / (k + 1.0);
    }

    void applyKnob()
    {
        controls.sampleRate = fs;
        controls.drive = driveForKnob(controls.knob);
        controls.push = controls.drive * cream::inputLevel;
        controls.biasOffset = clip(cream::bias);
        controls.lowScale = controls.push > 0.0 ? cream::lf2Gain * std::pow(controls.drive, cream::lf2Slope) / controls.push : 0.0;
        // The emphasis pair is not an exact inverse at full strength; blend the net tilt in with
        // drive so knob 0 -> 0.1 dB is continuous (de-emphasis = -pre at colour 0).
        controls.color = colorForKnob(controls.knob);
        const auto post = -cream::emphDb + (cream::deemphDb + cream::emphDb) * controls.color;
        // Above full colour the post shelf is identical for every drive value. Keep the
        // coefficient values (and history) untouched; rate changes still rebuild it.
        if (! std::equal_to<double>{}(post, controls.appliedPostDb) || ! std::equal_to<double>{}(fs, controls.appliedPostRate))
        {
            Biquad shelf;
            setHighShelf(shelf, cream::emphHz, cream::emphQ, post);
            controls.appliedPostDb = post;
            controls.appliedPostRate = fs;
            controls.postCoefficients = static_cast<const FilterCoefficients&>(shelf);
        }
    }

    // The Drive-dependent values the kernel runs, in glide order. biasOffset does not depend on the knob.
    enum : size_t { vDrive, vPush, vLowScale, vColor, vB0, vB1, vB2, vA1, vA2, numValues };
    using Glide = ControlGlide<numValues>;

    Glide::Values targetValues() const noexcept
    {
        const auto& c = controls.postCoefficients;
        return { controls.drive, controls.push, controls.lowScale, controls.color, c.b0, c.b1, c.b2, c.a1, c.a2 };
    }

    // The de-emphasis shelf runs the glide's coefficients (its history is kept).
    void applyRunning() noexcept
    {
        const auto& r = glide.values();
        deemphasis.b0 = r[vB0];
        deemphasis.b1 = r[vB1];
        deemphasis.b2 = r[vB2];
        deemphasis.a1 = r[vA1];
        deemphasis.a2 = r[vA2];
    }

    void landControls() noexcept
    {
        glide.jump(targetValues());
        applyRunning();
    }

    double fs = 176400.0;
    DriveControls controls;
    Biquad emphasis, deemphasis, lowPath, dcBlocker;
    Glide glide;
};
} // namespace bqt

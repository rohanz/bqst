#pragma once

// Tube saturation (user-facing name "bloom"). Per channel, at the oversampled rate, double precision.
//
// A port of the reference model (tools/cream_model, tube/fast/engine.py), sample-equivalent to it:
// tests/tube_model_tests.cpp checks it against a fixture rendered by the reference. Constants, tables, the
// knob->drive taper and the compensation table are generated into BqtTubeParams.h; never hand-edit them.
//
// Signal flow per sample: LF emphasis -> parallel stage (unity small-signal blend) -> input filter (two
// high-passes) -> valve stage A (pentode mode) -> valve stage B (triode mode); each stage = input coupling cap
// with grid conduction, table lookups against grid-cathode voltage, cathode bypass state, output coupling
// high-pass -> output transformer (one linearised step) -> transformer LF correction -> normalisation
// -> drive-dependent brightness (driven by the stage-B output envelope) -> colour shelves -> LF de-emphasis.
// There is no gain reduction: the stage-B output envelope only sets the brightness depth.
//
// Rates of work:
// - per sample rate: the parallel stage's grid-node table (TubeRateTables). Built off the audio thread for
//   every rate the plugin can run at (host rate x 1/2/4/8) and only selected by prepare().
// - per knob change (control rate): the Drive-0 fade, the heavy-end bias, the gentle-range layer
//   (LF emphasis, brightness-envelope time constant, parallel amount), all filter coefficients and gains. In the
//   plugin (setKnob with a glide length) these values then move per sample across the control block, from the
//   previous set to the new one, and the circuit follows them; while the knob moves that is fixed per-sample work
//   (a blend and the operating-point move), none while it is held.
// - per sample: fixed arithmetic and a fixed number of table lookups (more in the heavy end, where the push-pull
//   parallel stage runs twice); no allocation, no unbounded iteration.
//
// Knob 0 is an exact pass-through; leaving 0 starts the circuit from rest at the current operating point.

#include "BqtTubeParams.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

namespace bqt
{
namespace tube_detail
{
inline constexpr double pi = 3.14159265358979323846;

// np.interp on (xp, fp): the same index choice and arithmetic as numpy, so taper and compensation values
// match the reference exactly. xp non-decreasing: at a repeated point the search settles on its last copy, as
// numpy does, so no zero-width segment is ever divided by.
inline double interp(double x, const double* xp, const double* fp, int n)
{
    if (x < xp[0])
        return fp[0];
    if (x > xp[n - 1])
        return fp[n - 1];
    if (std::equal_to<double>{}(x, xp[n - 1])) // numpy's exact end case
        return fp[n - 1];
    int lo = 0, hi = n - 1; // xp[lo] <= x < xp[hi]
    while (hi - lo > 1)
    {
        const auto mid = (lo + hi) / 2;
        if (xp[mid] <= x)
            lo = mid;
        else
            hi = mid;
    }
    if (std::equal_to<double>{}(xp[lo], x))
        return fp[lo];
    const auto slope = (fp[lo + 1] - fp[lo]) / (xp[lo + 1] - xp[lo]);
    return std::fma(slope, x - xp[lo], fp[lo]); // numpy builds fuse this
}

// np.interp(x, np.linspace(x0, x1, n), fp): linspace points are i * step + x0 (the last one exactly x1).
inline double interpLinspace(double x, double x0, double x1, int n, const double* fp)
{
    const auto step = (x1 - x0) / static_cast<double>(n - 1);
    const auto at = [&](int i) { return i == n - 1 ? x1 : static_cast<double>(i) * step + x0; };
    if (x < x0)
        return fp[0];
    if (! (x < x1))
        return fp[n - 1];
    // Uniform grid: start from the arithmetic guess, then settle on xp[j] <= x < xp[j + 1] exactly.
    auto j = std::clamp(static_cast<int>((x - x0) / step), 0, n - 2);
    while (j > 0 && at(j) > x)
        --j;
    while (j < n - 2 && at(j + 1) <= x)
        ++j;
    const auto xj = at(j);
    if (std::equal_to<double>{}(xj, x))
        return fp[j];
    const auto slope = (fp[j + 1] - fp[j]) / (at(j + 1) - xj);
    return std::fma(slope, x - xj, fp[j]); // numpy builds fuse this
}

// Catmull-Rom lookup on a uniform table over x0..x1 (n points), clamped at the ends.
inline double cubic(const double* tab, double x0, double x1, double n, double x)
{
    const auto u = (x - x0) / (x1 - x0) * (n - 1.0);
    if (u <= 0.0)
        return tab[0];
    if (u >= n - 1.0)
        return tab[static_cast<int>(n) - 1];
    const auto i = static_cast<int>(u);
    const auto f = u - static_cast<double>(i);
    const auto p1 = tab[i];
    const auto p2 = tab[i + 1];
    const auto p0 = i > 0 ? tab[i - 1] : 2.0 * p1 - p2;
    const auto p3 = static_cast<double>(i + 2) < n ? tab[i + 2] : 2.0 * p2 - p1;
    return p1 + 0.5 * f * (p2 - p0 + f * (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3 + f * (3.0 * (p1 - p2) + p3 - p0)));
}

inline double lerp(const double* tab, double x0, double x1, double n, double x)
{
    const auto u = (x - x0) / (x1 - x0) * (n - 1.0);
    if (u <= 0.0)
        return tab[0];
    if (u >= n - 1.0)
        return tab[static_cast<int>(n) - 1];
    const auto i = static_cast<int>(u);
    const auto f = u - static_cast<double>(i);
    return tab[i] + f * (tab[i + 1] - tab[i]);
}

// Derivative of the Catmull-Rom interpolant at `at` (the small-signal slope the kernel sees).
inline double slope(const double* tab, double x0, double x1, int n, double at)
{
    const auto dx = (x1 - x0) / static_cast<double>(n - 1);
    const auto u = (at - x0) / dx;
    const auto i = std::min(std::max(static_cast<int>(std::floor(u)), 1), n - 3);
    const auto f = u - static_cast<double>(i);
    const auto p0 = tab[i - 1], p1 = tab[i], p2 = tab[i + 1], p3 = tab[i + 2];
    const auto d = 0.5 * (p2 - p0 + 2.0 * f * (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3)
                          + 3.0 * f * f * (3.0 * (p1 - p2) + p3 - p0));
    return d / dx;
}

// The reference's cathode bisection: 80 halvings of [0, 100] V on a monotone predicate `above(vk)` (true below
// the root), stopping early once the interval has collapsed (further halvings cannot change the result).
template <typename Above>
inline double bisectCathode(Above above)
{
    double lo = 0.0, hi = 100.0;
    for (int it = 0; it < 80; ++it)
    {
        const auto vk = 0.5 * (lo + hi);
        if (std::equal_to<double>{}(vk, lo) || std::equal_to<double>{}(vk, hi))
            break;
        if (above(vk))
            lo = vk;
        else
            hi = vk;
    }
    return 0.5 * (lo + hi);
}

inline double cathodeCurrent(const tube::Stage& s, double vk)
{
    return cubic(s.ik, s.vgk0, s.vgk1, static_cast<double>(s.points), -vk);
}

// Quiescent cathode voltage: rk * ik(-vk) = vk.
inline double cathodeQuiescent(const tube::Stage& s, double rk)
{
    return bisectCathode([&](double vk) { return rk * cathodeCurrent(s, vk) > vk; });
}

// Cathode voltage at which the stage's table current (cubic lookup, as the kernel) equals `current`.
inline double cathodeForCurrent(const tube::Stage& s, double current)
{
    return bisectCathode([&](double vk) { return cathodeCurrent(s, vk) > current; });
}

// The two bisections above, bit-identical but with far fewer function evaluations, given a guess near the root
// (the heavy tables). The guess is refined to near machine precision (Newton steps on the cubic); the bisection
// then runs from the same [0, 100] bracket through the same midpoints, but a midpoint farther than `window` from
// the refined root takes its comparison from monotonicity instead of evaluating the function. The final bracket
// is checked against the function; on any doubt the plain bisection runs.
template <typename Above>
inline double bisectWithGuess(Above above, int iterations, double guess, double window)
{
    double lo = 0.0, hi = 100.0;
    int it = 0;
    // far from the guess the decisions are known: branch-free updates (the up/down pattern is unpredictable)
    for (; it < iterations; ++it)
    {
        const auto mid = 0.5 * (lo + hi);
        if (std::equal_to<double>{}(mid, lo) || std::equal_to<double>{}(mid, hi) || std::abs(mid - guess) <= window)
            break;
        const auto up = mid < guess;
        lo = up ? mid : lo;
        hi = up ? hi : mid;
    }
    for (; it < iterations; ++it)
    {
        const auto mid = 0.5 * (lo + hi);
        if (std::equal_to<double>{}(mid, lo) || std::equal_to<double>{}(mid, hi))
            break;
        const auto up = mid < guess - window ? true : mid > guess + window ? false : above(mid);
        if (up)
            lo = mid;
        else
            hi = mid;
    }
    const auto consistent = (std::equal_to<double>{}(lo, 0.0) || above(lo)) && (std::equal_to<double>{}(hi, 100.0) || ! above(hi));
    return consistent ? 0.5 * (lo + hi) : std::numeric_limits<double>::quiet_NaN();
}

inline double cathodeForCurrentNear(const tube::Stage& s, double current, double guess)
{
    const auto n = static_cast<double>(s.points);
    auto v = guess;
    for (int it = 0; it < 2; ++it) // Newton on ik(-v) - current (the table guess is within ~1e-10 V)
    {
        const auto g = cubic(s.ik, s.vgk0, s.vgk1, n, -v) - current;
        const auto dg = -slope(s.ik, s.vgk0, s.vgk1, s.points, -v);
        if (! (std::abs(dg) > 0.0))
            break;
        v -= g / dg;
    }
    const auto r = bisectWithGuess([&](double vk) { return cathodeCurrent(s, vk) > current; }, 80,
                                   std::isfinite(v) ? v : guess, 3.0e-14);
    return std::isnan(r) ? cathodeForCurrent(s, current) : r;
}

inline double cathodeQuiescentNear(const tube::Stage& s, double rk, double guess)
{
    const auto n = static_cast<double>(s.points);
    auto v = guess;
    for (int it = 0; it < 2; ++it) // Newton on rk * ik(-v) - v (the table guess is within ~1e-10 V)
    {
        const auto g = rk * cubic(s.ik, s.vgk0, s.vgk1, n, -v) - v;
        const auto dg = -rk * slope(s.ik, s.vgk0, s.vgk1, s.points, -v) - 1.0;
        if (! (std::abs(dg) > 0.0))
            break;
        v -= g / dg;
    }
    const auto r = bisectWithGuess([&](double vk) { return rk * cathodeCurrent(s, vk) > vk; }, 80,
                                   std::isfinite(v) ? v : guess, 3.0e-14);
    return std::isnan(r) ? cathodeQuiescent(s, rk) : r;
}

inline double smoothstep01(double u)
{
    return u * u * (3.0 - 2.0 * u);
}

// One-pole sections and biquads, TDF-II (the reference's form).
struct OnePole
{
    double b0 = 1.0, b1 = 0.0, a1 = 0.0;
};

struct Biquad
{
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
};

// scipy.signal.butter(1, f, "high", fs) via its zpk path.
inline OnePole butterHigh1(double f, double fs)
{
    const auto wn = 2.0 * f / fs;
    const auto warped = 4.0 * std::tan(pi * wn / 2.0);
    const auto k = 4.0 / (4.0 + warped);
    const auto pz = (4.0 - warped) / (4.0 + warped);
    return { k, -k, -pz };
}

// scipy.signal.bilinear of a 2nd-order analog b(s)/a(s), normalised to a0 = 1.
inline void bilinear2(const double (&b)[3], const double (&a)[3], double fs, double (&bz)[3], double (&az)[3])
{
    static constexpr double comb[3][3] = { { 1.0, 0.0, 0.0 }, { 1.0, 1.0, 0.0 }, { 1.0, 2.0, 1.0 } };
    const auto fs2 = 2.0 * fs;
    const double pw[3] = { 1.0, fs2, fs2 * fs2 };
    auto transform = [&](const double (&c)[3], double (&out)[3])
    {
        constexpr int m = 2;
        for (int j = 0; j <= m; ++j)
        {
            double val = 0.0;
            for (int i = 0; i <= m; ++i)
                for (int k = 0; k <= i; ++k)
                    for (int l = 0; l <= m - i; ++l)
                        if (k + l == j)
                            val += comb[i][k] * comb[m - i][l] * c[m - i] * pw[i] * ((k % 2) != 0 ? -1.0 : 1.0);
            out[j] = val;
        }
    };
    double bp[3], ap[3];
    transform(b, bp);
    transform(a, ap);
    for (int j = 0; j < 3; ++j)
    {
        bz[j] = bp[j] / ap[0];
        az[j] = ap[j] / ap[0];
    }
}

// scipy.signal.butter(2, f, "high", fs): the same filter as its zpk path, in closed form.
inline Biquad butterHigh2(double f, double fs)
{
    const auto k = std::tan(pi * f / fs);
    const auto norm = 1.0 / (1.0 + std::sqrt(2.0) * k + k * k);
    return { norm, -2.0 * norm, norm, 2.0 * (k * k - 1.0) * norm, (1.0 - std::sqrt(2.0) * k + k * k) * norm };
}

inline OnePole shelfLow(double gainDb, double fc, double fs)
{
    const auto g = std::pow(10.0, gainDb / 20.0);
    const auto w = std::tan(pi * fc / fs);
    return { (w * g + 1.0) / (w + 1.0), (w * g - 1.0) / (w + 1.0), (w - 1.0) / (w + 1.0) };
}
} // namespace tube_detail

// Heavy-end operating points against the heavy fraction h (0..1); rate independent, built once per process
// (first use: the plugin's prepareToPlay). The reference finds them per knob change by bisection (cathode
// voltage for the standing current, then the quiescent voltage for the resulting cathode resistor, both on the
// cubic ik interpolant). The tables hold those at their nodes; on the audio thread an interpolated
// value is only the guess that lets the same bisections finish with a handful of function evaluations
// (tube_detail::cathodeForCurrentNear / cathodeQuiescentNear), so the results stay bit-identical. Columns: stage
// B cathode voltage, stage B quiescent voltage, stage A likewise.
struct TubeHeavyTables
{
    static constexpr int points = 1025;
    static constexpr int columns = 4;
    std::vector<double> data;
    // cathode voltage at the design standing current, stage B and A (the denominator of the heavy-end ratio)
    std::array<double, 2> vkAtIq {};

    const double* column(int c) const { return data.data() + static_cast<size_t>(c * points); }

    // The tables for the compiled-in voicing, built on first use.
    static const TubeHeavyTables& get()
    {
        static const TubeHeavyTables tables = build();
        return tables;
    }

    // The tables for the voicing at `voicingData` (default: the compiled-in one). Offline tools that load voicing
    // data at run time build their own with this (allocates; never on the audio thread).
    static TubeHeavyTables build(const tube::Voicing* voicingData = &tube::voicing)
    {
        TubeHeavyTables t;
        const auto& p = *voicingData;
        t.data.assign(static_cast<size_t>(columns * points), 0.0);
        t.vkAtIq = { tube_detail::cathodeForCurrent(p.stageB, p.stageB.iq),
                     tube_detail::cathodeForCurrent(p.stageA, p.stageA.iq) };
        for (int i = 0; i < points; ++i)
        {
            const auto h = static_cast<double>(i) / static_cast<double>(points - 1);
            const auto node = [&](const tube::Stage& s, double i1, int c)
            {
                const auto cur = s.iq * std::pow(i1 / s.iq, h);
                const auto vk = tube_detail::cathodeForCurrent(s, cur);
                t.data[static_cast<size_t>(c * points + i)] = vk;
                const auto r = h > 0.0 ? vk / tube_detail::cathodeForCurrent(s, s.iq) : 1.0;
                t.data[static_cast<size_t>((c + 1) * points + i)] = tube_detail::cathodeQuiescent(s, s.rk * r * s.iq / cur);
            };
            node(p.stageB, p.heavyI1, 0);
            node(p.stageA, p.heavyI1a, 2);
        }
        return t;
    }
};

// The parallel stage's grid-node table at every rate the plugin can process at (host rate
// times 1, 2, 4 and 8). Build it in prepareToPlay; models only select from it. Storage is allocated once and
// keeps its address across rebuilds, so models holding a pointer stay valid.
class TubeRateTables
{
public:
    static constexpr int numFactors = 4;

    void build(double hostRate, const tube::Voicing* voicingData = &tube::voicing)
    {
        TubeHeavyTables::get(); // built once per process, here off the audio thread
        if (storage == nullptr)
            storage = std::make_unique<double[]>(static_cast<size_t>(numFactors * tube::gridTablePoints));
        for (int f = 0; f < numFactors; ++f)
        {
            rates[static_cast<size_t>(f)] = hostRate * static_cast<double>(1 << f);
            fill(*voicingData, rates[static_cast<size_t>(f)], slot(f));
        }
        built = true;
    }

    // The table for fs: the built rate that matches it (relative tolerance, so rounding in how a caller forms
    // host rate x factor cannot miss), else the nearest built rate, so a caller whose rate differs from the
    // one the tables were built for (a host reporting another rate than prepareToPlay's) still gets a table
    // without building one. `exact` (optional) tells which. nullptr only before the first build().
    const double* find(double fs, bool* exact = nullptr) const
    {
        if (exact != nullptr)
            *exact = false;
        if (! built)
            return nullptr;
        auto best = 0;
        auto bestDistance = std::numeric_limits<double>::infinity();
        for (int f = 0; f < numFactors; ++f)
        {
            const auto distance = std::abs(std::log(fs / rates[static_cast<size_t>(f)]));
            if (distance < bestDistance) // NaN fs never wins: the first rate stays
            {
                best = f;
                bestDistance = distance;
            }
        }
        if (exact != nullptr)
            *exact = bestDistance <= 1.0e-12;
        return slot(best);
    }

    // Grid node vg against source voltage vs: (vs - vg) / rs' = vg / rg + ig(vg), rs' = rs + T / cin.
    static void fill(const tube::Voicing& v, double fs, double* out)
    {
        const auto& p = v.parallel;
        const auto rs = p.rs + (1.0 / fs) / p.cin;
        const auto n = tube::gridTablePoints;
        const auto step = (tube::gridTableVs1 - tube::gridTableVs0) / static_cast<double>(n - 1);
        for (int i = 0; i < n; ++i)
        {
            const auto vs = i == n - 1 ? tube::gridTableVs1 : static_cast<double>(i) * step + tube::gridTableVs0;
            auto lo = std::min(-80.0, vs), hi = std::max(vs, 1.0);
            for (int it = 0; it < 60; ++it)
            {
                const auto mid = 0.5 * (lo + hi);
                const auto f = (vs - mid) / rs - mid / p.rg - tube_detail::interpLinspace(mid, p.vg0, p.vg1, p.points, p.ig);
                if (f > 0.0)
                    lo = mid;
                else
                    hi = mid;
            }
            out[i] = 0.5 * (lo + hi);
        }
    }

private:
    double* slot(int f) const { return storage.get() + static_cast<size_t>(f * tube::gridTablePoints); }

    std::unique_ptr<double[]> storage;
    std::array<double, numFactors> rates {};
    bool built = false;
};

// The wet compensation's rise slew (the reference's comp_slew), one per side, updated once per control block of
// n host samples at host rate fs, in dB: a lower target applies at once; a higher one is approached with a one-pole
// of tube::compRiseMs. On a fast Drive rise the stages take tens of ms to build their heavy-drive offsets and
// squash less meanwhile, so a compensation that arrived at once would overshoot. The first block after reset()
// starts at its target, so a Drive held from the start gets exactly the table value.
struct TubeCompSlew
{
    double appliedDb = 0.0;
    bool started = false;

    void reset() { started = false; }

    static double step(double prevDb, double targetDb, int n, double fs)
    {
        if (targetDb <= prevDb)
            return targetDb;
        return prevDb + (targetDb - prevDb) * (1.0 - std::exp(-static_cast<double>(n) / (tube::compRiseMs * 1e-3 * fs)));
    }

    // Applied compensation (dB) for the next block, committed.
    double advance(double targetDb, int n, double fs)
    {
        appliedDb = started ? step(appliedDb, targetDb, n, fs) : targetDb;
        started = true;
        return appliedDb;
    }

    // What advance() would return for the block after the next one, given that block's target; not committed.
    double peek(double targetDb, int n, double fs) const { return started ? step(appliedDb, targetDb, n, fs) : targetDb; }
};

// The wet compensation ramp the processor runs for every saturation type (named for Tube, which had it first): the
// value at the block's start and at the next block's start (for Tube, slewed), moved linearly (in gain) per sample in
// between. With the Drive held and the slew settled both ends are equal, the step is exactly 0 and the gain is exactly
// the applied value. The processor keeps one per side across host blocks: `phase` is the position inside the current control block (so control blocks stay fixed in host time
// whatever the host block size), and each new ramp starts where the previous one was heading (`target`), so the gain
// stays continuous even when the Drive's path differs slightly from the one predicted a block earlier.
struct TubeAutoGainRamp
{
    float value = 1.0f, step = 0.0f, target = 1.0f;
    int phase = 0;
    bool started = false;

    void reset()
    {
        phase = 0;
        started = false;
    }

    void start(float from, float to, int samples)
    {
        value = from;
        target = to;
        step = (to - from) / static_cast<float>(samples);
        started = true;
    }

    float next()
    {
        const auto v = value;
        value += step;
        return v;
    }
};

class TubeModel
{
public:
    // Optional shared per-rate tables (the plugin's). Without them prepare() builds its own table, which
    // allocates: fine off the audio thread (tests, tools), never on it.
    void useTables(const TubeRateTables* tables) { shared = tables; }

    // Optional voicing data loaded at run time (offline tools only; the plugin always runs the compiled-in
    // tube::voicing): the voicing at `voicingData` and the heavy tables built from it
    // (TubeHeavyTables::build(voicingData)). Both must outlive the model. Call before prepare(); nullptr restores the
    // compiled-in data. Voicing data only: the global constants in BqtTubeParams.h stay the compiled ones.
    void useVoicingData(const tube::Voicing* voicingData, const TubeHeavyTables* heavyTables)
    {
        data = voicingData != nullptr ? voicingData : &tube::voicing;
        heavy = voicingData != nullptr ? heavyTables : nullptr;
        filtersValid = gentleFiltersValid = biasValid = false;
    }

    // Times any model built its own grid table (only models without shared tables do). Tests read it to check
    // the plugin never does.
    static inline std::atomic<int> ownTableBuilds { 0 };

    void prepare(double sampleRate)
    {
        fs = sampleRate;
        selectGridTable();
        applyKnob();
        glideToBypass = false;
        finishGlide();
    }

    // Clears all filter and nonlinear state; the next wet sample starts the circuit from rest. A move in progress
    // lands at its end.
    void reset()
    {
        st.fill(0.0);
        pendingInit = true;
        finishGlide();
    }

    // Control rate. knobDb is the Drive knob, 0..18 dB. Knob 0 is an exact bypass; the effect fades in
    // continuously from 0 (tube::fadeKnob).
    //
    // Call it once per control block (the processor does, every 16 host samples, i.e. 16 x the oversampling factor
    // here). It recomputes the controls when the knob changed.
    // - glideSamples 0 (the reference): the new controls apply at once and the running circuit moves to the new
    //   operating point (rebias), as the reference does at every block start.
    // - glideSamples n > 0 (the plugin): the controls move per sample from where they are to the new set, reaching it
    //   at the n-th following sample, and the circuit follows them per sample (rebias against the moving controls), so
    //   a fast Drive move has no corner at the block starts. Knob 0 is approached the same way: a move to 0 runs to
    //   knob 0's controls (wet weight 0, where the kernel returns its input exactly) and becomes the bypass at its
    //   end. Starting the circuit from rest (leaving knob 0, after a reset) is as with n = 0: it starts at the new
    //   knob's operating point at once, whatever the model ran before. With the knob held nothing moves: exactly the
    //   n = 0 output.
    void setKnob(double knobDb, int glideSamples = 0)
    {
        if (! std::isfinite(knobDb))
            knobDb = 0.0;
        const auto running = ! bypass && ! pendingInit;
        const auto changed = ! std::equal_to<double>{}(knobDb, knob);
        if (changed)
        {
            knob = knobDb;
            applyKnob();
            if (! bypass)
                glideToBypass = false;
        }
        // A move not yet at its end (fewer samples ran than announced) continues from where it has got to.
        if (changed || glideLeft > 0)
        {
            if (glideSamples > 0 && running && bypass) // to knob 0: run to its controls, bypass at the end
            {
                bypass = false;
                pendingInit = false;
                computeControls(0.0);
                glideToBypass = true;
                startGlide(glideSamples);
            }
            else if (glideSamples > 0 && running)
            {
                startGlide(glideSamples);
            }
            else // from rest (leaving knob 0, after a reset) or without a glide: the new controls at once
            {
                finishGlide();
            }
        }
        if (! bypass && ! pendingInit)
        {
            // Safety net: state that went non-finite anyway (it should not, see process()) restarts from rest
            // instead of staying poisoned.
            if (! stateIsFinite())
                reset();
            else
                rebias();
        }
    }

    // Finite inputs beyond +-inputLimit (+40 dBFS) are clamped, so no arithmetic in the kernel can overflow and an
    // absurd input is only a bounded overload. A non-finite input (or, never expected, output) resets the circuit:
    // it outputs 0 and starts again from rest with the next finite sample.
    static constexpr double inputLimit = 100.0;

    double process(double x)
    {
        if (bypass || grid == nullptr) // grid: no shared table built yet (see selectGridTable)
            return x;
        if (! (std::abs(x) <= inputLimit))
        {
            if (! std::isfinite(x))
            {
                reset();
                return 0.0;
            }
            x = std::copysign(inputLimit, x);
        }
        if (pendingInit)
            initState();
        if (glideLeft > 0)
            advanceGlide();
        const auto y = kernel(x);
        if (! std::isfinite(y))
        {
            reset();
            return 0.0;
        }
        return y;
    }

    // Static makeup gain for the wet signal at this knob position (linear, 1 at knob 0): the generated
    // compensation table, scaled in dB by the fade weight as in the reference.
    // voicingData: see useVoicingData (default: the compiled-in voicing).
    static float autoGainForKnob(float knobDb, const tube::Voicing* voicingData = &tube::voicing)
    {
        return static_cast<float>(std::pow(10.0, compDbForKnob(static_cast<double>(knobDb), voicingData) / 20.0));
    }

    // The same target in dB (0 at knob 0), the input of TubeCompSlew.
    static double compDbForKnob(double knobDb, const tube::Voicing* voicingData = &tube::voicing)
    {
        const auto k = knobDb / 18.0;
        if (k <= 0.0)
            return 0.0;
        const auto& v = *voicingData;
        return tube_detail::interp(k, v.compKnob, v.compDb, v.compPoints) * fadeWeight(k);
    }

    // Fade weight w = smoothstep(knob / fadeKnob), knob 0..1.
    static double fadeWeight(double knob01)
    {
        return tube_detail::smoothstep01(std::min(std::max(knob01 / tube::fadeKnob, 0.0), 1.0));
    }

private:
    using OnePole = tube_detail::OnePole;
    using Biquad = tube_detail::Biquad;

    enum : int
    {
        sEmph, sPhp, sPvc, sPout, sBhp1, sBhp2a, sBhp2b, sCvc, sCvk, sCout, sBenv, sIe, sImu, sIap, sIeqA, sIeqB,
        sClo, sChi, sDeemph, sAvc, sAvk, sAout, sPvc2, sPout2, sBrt,
        // per-block bookkeeping (written by rebias, never by the kernel): each stage's quiescent cathode
        // voltage and its output high-pass DC term b0 * dvp(-vkQ) as last applied
        sCq, sCdq, sAq, sAdq,
        // ... and the gains last applied (stage A input gain, x its stage gain, stage B likewise, parallel input
        // gain, output normalisation): rebias rescales the stage-internal offsets when these change
        sGa, sGas, sGc, sGcs, sGp, sNorm, numState
    };

    // One valve stage's per-knob values.
    struct StageControls
    {
        double rsEff = 1.0, rg = 1.0, cin = 1.0, ck = 1.0, rk = 1.0, vcm = 1.0, vq = 0.0;
        double x0 = 0.0, x1 = 1.0, n = 2.0;
        const double* dvp = nullptr;
        const double* ik = nullptr;
        OnePole out;
    };

    // Everything set per knob change (the reference's coeffs + scalars + heavy_k + knob_scalars).
    struct Controls
    {
        OnePole emph, deemph, php, pout, b1, cout, aout, lo, hi, brt;
        Biquad b2, ieq;
        double envA = 0.0, t = 1.0 / 48000.0;
        StageControls a, b;
        double rsP = 1.0, prg = 1.0, pcin = 1.0, pvg0 = 0.0, pvg1 = 1.0, pn = 2.0;
        const double* pdvp = nullptr;
        double iqrp = 1.0;
        double xfRs = 1.0, xfL0 = 1.0, xfLs = 1.0, xfRl = 1.0, rcI = 0.0;
        double brightMax = 0.0, brightRef = 1.0;
        double gp = 1.0, m = 0.0, bigG = 1.0, gpar = 1.0, gc = 1.0, gs = 1.0, idrive = 1.0, norm = 1.0, ga = 1.0,
               gsa = 1.0, hpp = 0.0, wet = 1.0;
        double fadeW = 1.0, gentleW = 0.0; // the keys of the fade- and gentle-dependent filters (see blendControls)
    };

    const tube::Voicing& params() const { return *data; }

    bool stateIsFinite() const
    {
        auto sum = 0.0; // any NaN or infinity makes the sum non-finite (35 adds per control block)
        for (auto v : st)
            sum += v * 0.0;
        return std::equal_to<double>{}(sum, 0.0);
    }

    // With shared tables (the plugin) this never allocates or builds, as prepare() can run on the audio thread: a rate that is not one of the built ones takes the nearest built rate's table (slightly off
    // for that rate, but stable and bounded), and before the tables are first built the model passes the signal
    // through. Only a model without shared tables (tests, tools; off the audio thread) builds its own table.
    void selectGridTable()
    {
        if (shared != nullptr)
        {
            grid = shared->find(fs);
            if (grid == nullptr)
            {
                parRestVg = 0.0;
                return;
            }
        }
        else
        {
            ownGrid.resize(static_cast<size_t>(tube::gridTablePoints));
            TubeRateTables::fill(params(), fs, ownGrid.data());
            grid = ownGrid.data();
            ownTableBuilds.fetch_add(1, std::memory_order_relaxed);
        }
        // Parallel stage at rest (zero input): the grid voltage where no cap current flows, vs = vg(vs) on the
        // grid-node table (fixed-point iteration, as the reference; a few mV from the grid's reverse leakage).
        auto vs = 0.0;
        for (int it = 0; it < 200; ++it)
        {
            const auto nxt = tube_detail::lerp(grid, tube::gridTableVs0, tube::gridTableVs1,
                                               static_cast<double>(tube::gridTablePoints), vs);
            if (std::abs(nxt - vs) < 1e-15)
                break;
            vs = nxt;
        }
        parRestVg = vs;
    }

    // Base small-signal gains (rate and knob independent): slopes at the quiescent points.
    static double stageGain(const tube::Stage& s, double vk)
    {
        return std::abs(tube_detail::slope(s.dvp, s.vgk0, s.vgk1, s.points, -vk)) * (s.rg / (s.rs + s.rg));
    }

    void applyKnob()
    {
        const auto k01 = knob / 18.0;
        if (k01 <= 0.0)
        {
            bypass = true;
            pendingInit = true; // leaving 0 starts from rest
            return;
        }
        bypass = false;
        computeControls(k01);
    }

    // The controls for knob k01 (0..1) into `next`. At k01 = 0 (used only by a move to or from knob 0, see setKnob)
    // the wet weight is 0 and the kernel returns its input exactly.
    void computeControls(double k01)
    {
        const auto& p = params();
        const auto dTaper = tube_detail::interp(k01, p.taperKnob, p.taperDriveDb, p.taperPoints);
        auto m = parallelAmount(p, dTaper);
        // Gentle-range layer: weight gw = 1 - h (the heavy-end smoothstep), from the taper drive. Each gentle step
        // runs only when gw > 0, as in the reference.
        const auto gw = gentleWeight(p, dTaper);
        if (gw > 0.0)
            m *= 1.0 - (1.0 - p.gentleParScale) * gw;
        const auto w = fadeWeight(k01);
        const auto wq = std::max(w, tube::fadeWMin); // conditioning floor, for the coefficients only
        auto d = dTaper; // the internal drive stays at the taper value through the fade

        // Faded parameters (fade_params): linear corners x wc and stage capacitances / wc, with
        // wc = cornerMin + (1 - cornerMin) w (corners never below cornerMin x nominal); colour and emphasis dB x w;
        // the output transformer and its LF correction are not faded; the kernel output is blended with its input
        // by the true w (wet). From w = 1 every factor is exactly 1, so the nominal values pass unchanged.
        const auto wc = tube::fadeCornerMin + (1.0 - tube::fadeCornerMin) * wq;
        const auto scaleDb = [&](double v) { return v * wq; };
        const auto scaleF = [&](double v) { return v * wc; };
        const auto scaleC = [&](double v) { return v / wc; };

        auto& c = next;
        const auto T = 1.0 / fs;
        // Filter coefficients depend only on the rate and the fade weight: in the heavy range (w = 1)
        // a Drive move recomputes gains and bias only.
        const auto& sb = p.stageB;
        const auto& sa = p.stageA;
        if (! (filtersValid && std::equal_to<double>{}(filterFs, fs) && std::equal_to<double>{}(filterW, wq)))
        {
            c.t = T;
            c.php = tube_detail::butterHigh1(scaleF(p.parallel.hpHz), fs);
            c.pout = tube_detail::butterHigh1(1.0 / (2.0 * tube_detail::pi * p.parallel.cout * p.parallel.rl), fs);
            c.b1 = tube_detail::butterHigh1(scaleF(p.inputHpHz), fs);
            c.b2 = tube_detail::butterHigh2(scaleF(p.inputEqHpHz), fs);
            c.cout = tube_detail::butterHigh1(1.0 / (2.0 * tube_detail::pi * scaleC(sb.cout) * (sb.rl + sb.rp)), fs);
            if (p.xfEq)
            {
                const auto w0 = 2.0 * tube_detail::pi * p.xfEqHpHz;
                const auto l0c = p.xfL0 * p.xfC;
                const double num[3] = { l0c * (p.xfRs + p.xfRl), p.xfL0 + p.xfRs * p.xfC * p.xfRl, p.xfRl };
                const double den[3] = { l0c * p.xfRl, l0c * p.xfRl * std::sqrt(2.0) * w0, l0c * p.xfRl * (w0 * w0) };
                double bz[3], az[3];
                tube_detail::bilinear2(num, den, fs, bz, az);
                const auto g = (p.xfRs + p.xfRl) / p.xfRl;
                c.ieq = { bz[0] / g, bz[1] / g, bz[2] / g, az[1], az[2] };
            }
            else
            {
                c.ieq = {};
            }
            c.lo = tube_detail::shelfLow(scaleDb(p.colourLowDb), p.colourLowHz, fs);
            {
                const auto highDb = scaleDb(p.colourHighDb);
                const auto sh = tube_detail::shelfLow(-highDb, p.colourHighHz, fs);
                const auto g = std::pow(10.0, highDb / 20.0);
                c.hi = { sh.b0 * g, sh.b1 * g, sh.a1 };
            }
            c.brt = tube_detail::butterHigh1(p.brightHz, fs);
            c.aout = tube_detail::butterHigh1(1.0 / (2.0 * tube_detail::pi * scaleC(sa.cout) * (sa.rl + sa.rp)), fs);

            // Scalars (sample-rate independent apart from T).
            c.prg = p.parallel.rg;
            c.pcin = p.parallel.cin;
            c.rsP = p.parallel.rs + T / c.pcin;
            c.pvg0 = p.parallel.vg0;
            c.pvg1 = p.parallel.vg1;
            c.pn = static_cast<double>(p.parallel.points);
            c.pdvp = p.parallel.dvp;
            c.iqrp = sb.iq * sb.rp;
            c.xfRs = p.xfRs;
            c.xfL0 = p.xfL0;
            c.xfLs = p.xfLamS;
            c.xfRl = p.xfRl;
            c.rcI = T / (2.0 * p.xfC);
            c.brightMax = p.brightMax;
            c.brightRef = p.brightEnvRef;
            filtersValid = true;
            filterFs = fs;
            filterW = wq;
        }
        // LF emphasis (undone exactly by the de-emphasis) and the brightness-envelope coefficient: as the
        // filters above, plus the gentle weight gw, which moves with the knob below the heavy end. A shelf, an
        // exp and a pow, recomputed only when (rate, fade, gw) changed.
        if (! (gentleFiltersValid && std::equal_to<double>{}(gentleFilterFs, fs) && std::equal_to<double>{}(gentleFilterW, wq)
               && std::equal_to<double>{}(gentleFilterG, gw)))
        {
            auto emphDb = scaleDb(p.emphDb);
            auto tauMs = p.envTauMs;
            if (gw > 0.0)
            {
                emphDb *= 1.0 - (1.0 - p.gentleLfEmphScale) * gw;
                tauMs = p.envTauMs * std::pow(p.gentleTauMs / p.envTauMs, gw);
            }
            c.emph = tube_detail::shelfLow(emphDb, p.emphHz, fs);
            c.deemph = { 1.0 / c.emph.b0, c.emph.a1 / c.emph.b0, c.emph.b1 / c.emph.b0 };
            c.envA = std::exp(-1.0 / (tauMs * 1e-3 * fs));
            gentleFiltersValid = true;
            gentleFilterFs = fs;
            gentleFilterW = wq;
            gentleFilterG = gw;
        }
        c.fadeW = wq;
        c.gentleW = gw;
        const auto setStage = [&](StageControls& s, const tube::Stage& src, double rk, double vcm, const OnePole& out)
        {
            s.cin = scaleC(src.cin);
            s.ck = scaleC(src.ck);
            s.rg = src.rg;
            s.rsEff = src.rs + T / s.cin;
            s.rk = rk;
            s.vcm = vcm;
            s.x0 = src.vgk0;
            s.x1 = src.vgk1;
            s.n = static_cast<double>(src.points);
            s.dvp = src.dvp;
            s.ik = src.ik;
            s.out = out;
        };

        // Heavy end: standing current, bias-shift knee, push-pull parallel stage, extra drive.
        const auto h = tube_detail::smoothstep01(std::min(std::max((d - p.heavyD0) / (p.heavyD1 - p.heavyD0), 0.0), 1.0));
        const auto& op = heavyBias(h);
        c.gpar = op.gpar;
        const auto gs = op.gs, gsa = op.gsa;
        if (h > 0.0) // extra drive linear in u (the ramp under the smoothstep), ahead of the change
        {
            const auto u = std::min((d - p.heavyD0) / (p.heavyD1 - p.heavyD0), 1.0);
            d = d + p.heavyBoostDb * u;
        }
        setStage(c.b, sb, op.rkB, op.vcmB, c.cout);
        c.b.vq = op.vqB;
        setStage(c.a, sa, op.rkA, op.vcmA, c.aout);
        c.a.vq = op.vqA;

        // Knob scalars.
        const auto bigG = std::pow(10.0, p.parallel.driveDb / 20.0);
        c.bigG = bigG;
        c.gp = std::abs(p.parallel.vgkQ) * std::pow(10.0, std::min(d, tube::parallelDriveCapDb) / 20.0) * bigG;
        c.m = m;
        c.idrive = p.xfDrive;
        c.wet = w;
        // The drive is shared by the blend b in dB (pad law): stage A at b d - pad max(0, 1 - 2b), stage B at
        // (1 - b) d - pad max(0, 2b - 1).
        const auto b = p.blend;
        const auto pad = p.padDb;
        c.ga = p.stageDrive * std::pow(10.0, (b * d - pad * std::max(0.0, 1.0 - 2.0 * b) + p.interstageDb) / 20.0);
        c.gc = p.stageDrive * std::pow(10.0, ((1.0 - b) * d - pad * std::max(0.0, 2.0 * b - 1.0)) / 20.0);
        const auto gIron = p.xfRl / (p.xfRs + p.xfRl);
        c.gs = gs;
        c.gsa = gsa;
        c.norm = 1.0 / (c.idrive * c.gc * gs * gIron);
        c.hpp = h;
    }

    // Operating point of both valve stages for heavy fraction h (the reference's heavy_k), their quiescent cathode
    // voltages and small-signal gains there. h = 0 is the design operating point; h > 0 reads the heavy tables.
    // Memoised on h; kept separate so the heavy-end law can be swapped in one place.
    struct Bias
    {
        double h = -1.0;
        double rkB = 1.0, vcmB = 1.0, vqB = 0.0, rkA = 1.0, vcmA = 1.0, vqA = 0.0, gs = 1.0, gsa = 1.0, gpar = 1.0;
    };

    const Bias& heavyBias(double h)
    {
        if (biasValid && std::equal_to<double>{}(bias.h, h))
            return bias;
        const auto& p = params();
        const auto& sb = p.stageB;
        const auto& sa = p.stageA;
        Bias b;
        b.h = h;
        b.gpar = -tube_detail::slope(p.parallel.dvp, p.parallel.vg0, p.parallel.vg1, p.parallel.points, 0.0)
                 * (p.parallel.rg / (p.parallel.rs + p.parallel.rg));
        if (h > 0.0)
        {
            const auto& tables = heavy != nullptr ? *heavy : TubeHeavyTables::get();
            const auto n = static_cast<double>(TubeHeavyTables::points);
            const auto at = [&](int c) { return tube_detail::cubic(tables.column(c), 0.0, 1.0, n, h); };
            const auto vkAtIqB = tables.vkAtIq[0];
            const auto vkAtIqA = tables.vkAtIq[1];
            // design rk and vk_q scaled by the table-solved ratio vk(I) / vk(Iq): h -> 0 meets the design values
            const auto kn = 1.0 - (1.0 - p.heavyKnee) * h;
            const auto stage = [&](const tube::Stage& st0, double i1, int column, double vkAtIq, double& rk, double& vcm,
                                   double& vq, double& gain)
            {
                const auto cur = st0.iq * std::pow(i1 / st0.iq, h);
                const auto r = tube_detail::cathodeForCurrentNear(st0, cur, at(column)) / vkAtIq;
                rk = st0.rk * r * st0.iq / cur;
                vcm = tube::biasShiftKnee * (st0.vkQ * r) * kn;
                vq = tube_detail::cathodeQuiescentNear(st0, rk, at(column + 1));
                gain = std::abs(tube_detail::slope(st0.dvp, st0.vgk0, st0.vgk1, st0.points, -vq)) * st0.rg
                       / (st0.rs + st0.rg);
            };
            stage(sb, p.heavyI1, 0, vkAtIqB, b.rkB, b.vcmB, b.vqB, b.gs);
            stage(sa, p.heavyI1a, 2, vkAtIqA, b.rkA, b.vcmA, b.vqA, b.gsa);
        }
        else
        {
            // design operating point; gains at the design quiescent cathode voltages
            b.rkB = sb.rk;
            b.vcmB = tube::biasShiftKnee * sb.vkQ;
            b.vqB = tube_detail::cathodeQuiescent(sb, sb.rk);
            b.gs = stageGain(sb, b.vqB);
            b.rkA = sa.rk;
            b.vcmA = tube::biasShiftKnee * sa.vkQ;
            b.vqA = tube_detail::cathodeQuiescent(sa, sa.rk);
            b.gsa = stageGain(sa, b.vqA);
        }
        bias = b;
        biasValid = true;
        return bias;
    }

    // Gentle-range weight g = 1 - smoothstep((d - heavyD0) / (heavyD1 - heavyD0)), d the taper drive (dB), before
    // the heavy boost (the reference's gentle_weight).
    static double gentleWeight(const tube::Voicing& p, double driveDb)
    {
        const auto u = std::min(std::max((driveDb - p.heavyD0) / (p.heavyD1 - p.heavyD0), 0.0), 1.0);
        return 1.0 - tube_detail::smoothstep01(u);
    }

    static double parallelAmount(const tube::Voicing& p, double driveDb)
    {
        if (p.parallel.amount <= 0.0)
            return 0.0;
        const auto u = std::min(std::max((driveDb + 12.0) / 36.0, 0.0), 1.0);
        const auto w = std::min(std::max((u - p.parallel.onset) / std::max(1.0 - p.parallel.onset, 1e-6), 0.0), 1.0);
        return p.parallel.amount * std::pow(w, 1.5);
    }

    // Cathodes at their operating points for the current knob, output coupling states pre-charged (no DC step).
    void initState()
    {
        st.fill(0.0);
        // parallel stage (both copies) at its rest point, output high-passes pre-charged: rest output exactly 0
        st[sPvc] = st[sPvc2] = -parRestVg;
        st[sPout] = -ctl.pout.b0 * tube_detail::cubic(ctl.pdvp, ctl.pvg0, ctl.pvg1, ctl.pn, parRestVg);
        st[sPout2] = st[sPout];
        st[sCvk] = ctl.b.vq;
        st[sCq] = st[sCvk];
        st[sCdq] = ctl.b.out.b0 * tube_detail::cubic(ctl.b.dvp, ctl.b.x0, ctl.b.x1, ctl.b.n, -st[sCvk]);
        st[sCout] = -st[sCdq];
        st[sAvk] = ctl.a.vq;
        st[sAq] = st[sAvk];
        st[sAdq] = ctl.a.out.b0 * tube_detail::cubic(ctl.a.dvp, ctl.a.x0, ctl.a.x1, ctl.a.n, -st[sAvk]);
        st[sAout] = -st[sAdq];
        st[sGa] = ctl.ga;
        st[sGas] = ctl.ga * ctl.gsa;
        st[sGc] = ctl.gc;
        st[sGcs] = ctl.gc * ctl.gs;
        st[sGp] = ctl.gp;
        st[sNorm] = ctl.norm;
        pendingInit = false;
    }

    // Per control block, before the kernel (the reference's rebias; with unchanged controls it is an exact no-op):
    // 1. Operating point: each stage's cathode moves by the change in its quiescent voltage and its output
    //    high-pass absorbs the change in the DC term b0 * dvp(-vkQ) (bias moves in the heavy end, b0 in the fade).
    // 2. Gains: an offset held inside a stage reaches the normalised output scaled by 1 / (that stage's input
    //    gain), so when the gains change every signal-driven offset is rescaled by the gain ratio: grid-cap charge
    //    and cathode deviation by the stage's input-gain ratio, the output high-pass deviation and the
    //    brightness envelope by the (input gain x stage gain) ratio, the parallel stage's offsets by its gp
    //    ratio, the transformer states by the inverse norm ratio. Without this a fast Drive drop out of the heavy
    //    end thumps.
    // Every ratio is clamped at 1: offsets are only ever scaled down (gain falls); scaling them up on a rise adds
    // to the settling transient. The guards keep an unchanged knob an exact no-op in floating point.
    void rebias()
    {
        const auto& c = ctl;
        const auto rA = std::min(c.ga / st[sGa], 1.0), rAs = std::min((c.ga * c.gsa) / st[sGas], 1.0);
        const auto rC = std::min(c.gc / st[sGc], 1.0), rCs = std::min((c.gc * c.gs) / st[sGcs], 1.0);
        const auto rP = std::min(c.gp / st[sGp], 1.0), rN = std::min(st[sNorm] / c.norm, 1.0);
        const auto move = [this](const StageControls& s, double r, double rs, int iVk, int iVc, int iOut, int iQ,
                                 int iDq)
        {
            const auto at = [this](int i) -> double& { return st[static_cast<size_t>(i)]; };
            const auto vq = s.vq;
            const auto dq = s.out.b0 * tube_detail::cubic(s.dvp, s.x0, s.x1, s.n, -vq);
            if (! std::equal_to<double>{}(vq, at(iQ)) || ! std::equal_to<double>{}(r, 1.0))
                at(iVk) = vq + r * (at(iVk) - at(iQ));
            at(iVc) *= r;
            if (! std::equal_to<double>{}(dq, at(iDq)) || ! std::equal_to<double>{}(rs, 1.0))
                at(iOut) = -dq + rs * (at(iOut) + at(iDq));
            at(iQ) = vq;
            at(iDq) = dq;
        };
        move(c.b, rC, rCs, sCvk, sCvc, sCout, sCq, sCdq);
        move(c.a, rA, rAs, sAvk, sAvc, sAout, sAq, sAdq);
        if (! std::equal_to<double>{}(rP, 1.0)) // parallel stage (both copies), about its rest point
        {
            const auto vcr = -parRestVg;
            const auto dqp = c.pout.b0 * tube_detail::cubic(c.pdvp, c.pvg0, c.pvg1, c.pn, parRestVg);
            st[sPvc] = vcr + rP * (st[sPvc] - vcr);
            st[sPvc2] = vcr + rP * (st[sPvc2] - vcr);
            st[sPout] = -dqp + rP * (st[sPout] + dqp);
            st[sPout2] = -dqp + rP * (st[sPout2] + dqp);
        }
        st[sBenv] *= rCs; // brightness envelope (plate units): follows the stage-B output gain down
        if (! std::equal_to<double>{}(rN, 1.0)) // transformer states, in plate units
        {
            st[sIe] *= rN;
            st[sImu] *= rN;
            st[sIap] *= rN;
            st[sIeqA] *= rN;
            st[sIeqB] *= rN;
        }
        st[sGa] = c.ga;
        st[sGas] = c.ga * c.gsa;
        st[sGc] = c.gc;
        st[sGcs] = c.gc * c.gs;
        st[sGp] = c.gp;
        st[sNorm] = c.norm;
    }

    // One sample of a control move (setKnob with glideSamples > 0): the controls a fraction further from glideFrom
    // to next (exactly next at the last sample), and the circuit moved with them. rebias against the moving controls
    // applies the operating-point and gain moves in per-sample pieces that add up to the block's whole move.
    void startGlide(int samples)
    {
        glideFrom = ctl;
        glideLeft = glideTotal = samples;
        startGlideRatios();
    }

    // The controls land at `next` now; a move to knob 0 becomes the bypass.
    void finishGlide()
    {
        glideLeft = 0;
        ctl = next;
        if (glideToBypass)
        {
            glideToBypass = false;
            bypass = true;
            pendingInit = true;
        }
    }

    void advanceGlide()
    {
        --glideLeft;
        if (glideLeft == 0)
        {
            const auto toBypass = glideToBypass;
            finishGlide();
            if (toBypass) // this last sample runs at wet weight 0 (the input exactly); from the next one, the bypass
                return;
        }
        else
        {
            const auto t = static_cast<double>(glideTotal - glideLeft) / static_cast<double>(glideTotal);
            blendControls(glideFrom, next, t, ctl);
            // the gains: one constant ratio further than the last sample's
            const auto gains = gainsOf(ctl), from = gainsOf(glideFrom), to = gainsOf(next);
            for (size_t i = 0; i < numGains; ++i)
                *gains[i] = glideRatio[i] > 0.0 ? *gains[i] * glideRatio[i] : *from[i] + (*to[i] - *from[i]) * t;
        }
        rebias();
    }

    // The gains that multiply or divide each other in the kernel (stage drives against the normalisation, the parallel
    // stage's drive against its make-up). A move takes them geometrically, by one constant ratio per sample, so their
    // products (e.g. ga x gsa x 1 / (ga x gsa), gc x gs x norm) stay exactly what they are at both ends; moved
    // linearly, those products would sag mid-block by up to about half a percent at the heavy-end onset (gains move
    // 15 % per block there), a corner at every block start.
    static constexpr size_t numGains = 8;

    static std::array<double*, numGains> gainsOf(Controls& c)
    {
        return { &c.ga, &c.gsa, &c.gc, &c.gs, &c.norm, &c.gp, &c.gpar, &c.bigG };
    }

    // Per-sample ratios of the gains for a move from glideFrom to next over glideTotal samples (1 for a gain that does
    // not move, so it stays exact). The gains are positive; a ratio that is not (never expected) is marked 0 and that
    // gain moves linearly with the other controls.
    void startGlideRatios()
    {
        const auto a = gainsOf(glideFrom), b = gainsOf(next);
        for (size_t i = 0; i < numGains; ++i)
        {
            const auto r = *b[i] / *a[i];
            glideRatio[i] = std::equal_to<double>{}(*a[i], *b[i]) ? 1.0
                          : r > 0.0 && std::isfinite(r)            ? std::pow(r, 1.0 / static_cast<double>(glideTotal))
                                                                   : 0.0;
        }
    }

    // out = a + (b - a) t for the controls that depend on the knob. The rest depend only on the rate, which a move
    // never changes, so `out` (which started the move as `a`) already holds them. Of the knob-dependent ones, the
    // fade-dependent filters and stage capacitances are functions of (rate, fadeW) and the gentle-range filters of
    // (rate, fadeW, gentleW): when those keys are the same at both ends (always in the heavy range) they are left alone.
    static void blendControls(const Controls& a, const Controls& b, double t, Controls& out)
    {
        const auto mix = [t](double x, double y) { return x + (y - x) * t; };
        const auto onePole = [&](const OnePole& x, const OnePole& y, OnePole& o)
        {
            o.b0 = mix(x.b0, y.b0);
            o.b1 = mix(x.b1, y.b1);
            o.a1 = mix(x.a1, y.a1);
        };
        const auto fadeMoves = ! std::equal_to<double>{}(a.fadeW, b.fadeW);
        if (fadeMoves)
        {
            onePole(a.php, b.php, out.php);
            onePole(a.b1, b.b1, out.b1);
            onePole(a.cout, b.cout, out.cout);
            onePole(a.aout, b.aout, out.aout);
            onePole(a.lo, b.lo, out.lo);
            onePole(a.hi, b.hi, out.hi);
            out.b2 = { mix(a.b2.b0, b.b2.b0), mix(a.b2.b1, b.b2.b1), mix(a.b2.b2, b.b2.b2), mix(a.b2.a1, b.b2.a1),
                       mix(a.b2.a2, b.b2.a2) };
            const auto stageFade = [&](const StageControls& x, const StageControls& y, StageControls& o)
            {
                o.rsEff = mix(x.rsEff, y.rsEff);
                o.cin = mix(x.cin, y.cin);
                o.ck = mix(x.ck, y.ck);
                onePole(x.out, y.out, o.out);
            };
            stageFade(a.a, b.a, out.a);
            stageFade(a.b, b.b, out.b);
        }
        if (fadeMoves || ! std::equal_to<double>{}(a.gentleW, b.gentleW))
        {
            onePole(a.emph, b.emph, out.emph);
            onePole(a.deemph, b.deemph, out.deemph);
            out.envA = mix(a.envA, b.envA);
        }
        const auto stageBias = [&](const StageControls& x, const StageControls& y, StageControls& o)
        {
            o.rk = mix(x.rk, y.rk);
            o.vcm = mix(x.vcm, y.vcm);
            o.vq = mix(x.vq, y.vq);
        };
        stageBias(a.a, b.a, out.a);
        stageBias(a.b, b.b, out.b);
        out.m = mix(a.m, b.m);
        out.hpp = mix(a.hpp, b.hpp);
        out.wet = mix(a.wet, b.wet);
        // the gains (gainsOf) are set by advanceGlide. A group on the way between two keys has neither: its key is NaN
        // (equal to nothing), so a move restarted from here blends it again; finishGlide (ctl = next) restores the keys.
        constexpr auto between = std::numeric_limits<double>::quiet_NaN();
        if (fadeMoves)
            out.fadeW = between;
        if (fadeMoves || ! std::equal_to<double>{}(a.gentleW, b.gentleW))
            out.gentleW = between;
    }

    double valve(double vin, int iVc, int iVk, int iOut, const StageControls& s)
    {
        const auto T = ctl.t;
        const auto ri = tube::gridDiodeROhm;
        const auto v0 = tube::gridDiodeKneeV;
        const auto vk = st[static_cast<size_t>(iVk)];
        const auto vs = vin - st[static_cast<size_t>(iVc)];
        auto vg = vs * s.rg / (s.rsEff + s.rg);
        auto ig = 0.0;
        if (vg - vk > v0)
        {
            vg = (vs / s.rsEff + (vk + v0) / ri) / (1.0 / s.rsEff + 1.0 / s.rg + 1.0 / ri);
            ig = (vg - vk - v0) / ri;
        }
        auto vc = st[static_cast<size_t>(iVc)] + (vs - vg) / s.rsEff * T / s.cin;
        if (vc > s.vcm)
        {
            const auto u = (vc - s.vcm) / s.vcm;
            vc = s.vcm * (1.0 + u / (1.0 + u));
        }
        st[static_cast<size_t>(iVc)] = vc;
        const auto vgk = vg - vk;
        const auto dvp = tube_detail::cubic(s.dvp, s.x0, s.x1, s.n, vgk);
        const auto ik = tube_detail::cubic(s.ik, s.x0, s.x1, s.n, vgk) + ig;
        const auto a = T / s.ck;
        st[static_cast<size_t>(iVk)] = (vk + a * ik) / (1.0 + a / s.rk);
        const auto yc = s.out.b0 * dvp + st[static_cast<size_t>(iOut)];
        st[static_cast<size_t>(iOut)] = s.out.b1 * dvp - s.out.a1 * yc;
        return yc;
    }

    double parallelStage(double xs, int iVc, int iOut)
    {
        const auto& c = ctl;
        const auto vs = xs - st[static_cast<size_t>(iVc)];
        double vg;
        if (vs <= tube::gridTableVs0)
            vg = vs * c.prg / (c.rsP + c.prg);
        else
            vg = tube_detail::lerp(grid, tube::gridTableVs0, tube::gridTableVs1,
                                   static_cast<double>(tube::gridTablePoints), vs);
        st[static_cast<size_t>(iVc)] += (vs - vg) / c.rsP * c.t / c.pcin;
        const auto dvp = tube_detail::cubic(c.pdvp, c.pvg0, c.pvg1, c.pn, vg);
        const auto yp = c.pout.b0 * dvp + st[static_cast<size_t>(iOut)];
        st[static_cast<size_t>(iOut)] = c.pout.b1 * dvp - c.pout.a1 * yp;
        return yp;
    }

    double kernel(double xi)
    {
        const auto& c = ctl;
        const auto T = c.t;
        // LF emphasis
        const auto xe = c.emph.b0 * xi + st[sEmph];
        st[sEmph] = c.emph.b1 * xi - c.emph.a1 * xe;
        // parallel stage
        auto xb = xe;
        if (c.m > 0.0)
        {
            const auto xh = c.php.b0 * xe + st[sPhp];
            st[sPhp] = c.php.b1 * xe - c.php.a1 * xh;
            auto yp = parallelStage(xh * c.gp, sPvc, sPout);
            if (c.hpp > 0.0)
            {
                const auto yp2 = parallelStage(-xh * c.gp, sPvc2, sPout2);
                yp = yp - c.hpp * 0.5 * (yp + yp2);
            }
            const auto ypn = -yp / (c.gp * c.gpar);
            xb = (xe + c.m * c.bigG * ypn) / (1.0 + c.m * c.bigG);
        }
        // input filter (linear)
        const auto b1 = c.b1.b0 * xb + st[sBhp1];
        st[sBhp1] = c.b1.b1 * xb - c.b1.a1 * b1;
        const auto b2 = c.b2.b0 * b1 + st[sBhp2a];
        st[sBhp2a] = c.b2.b1 * b1 - c.b2.a1 * b2 + st[sBhp2b];
        st[sBhp2b] = c.b2.b2 * b1 - c.b2.a2 * b2;
        // valve stages: pentode-mode stage A, then the triode-mode stage B
        const auto ya = valve(b2 * c.ga, sAvc, sAvk, sAout, c.a);
        const auto vin = ya / (c.ga * c.gsa) * c.gc;
        const auto yc = valve(vin, sCvc, sCvk, sCout, c.b);
        // brightness envelope of the stage-B output (plate units)
        st[sBenv] = c.envA * st[sBenv] + (1.0 - c.envA) * std::abs(yc) / c.iqrp;
        // output transformer: one linearised step
        const auto v = yc * c.idrive;
        const auto mu = st[sImu], ap = st[sIap], e = st[sIe];
        const auto l0 = c.xfL0, ls = c.xfLs;
        const auto mu0 = mu + T * ap;
        const auto r = mu0 / ls;
        const auto im0 = mu0 / l0 * (1.0 + r * r);
        const auto dim = (1.0 + 3.0 * r * r) / l0;
        const auto rt = c.xfRs + c.rcI;
        const auto av = ((v - e) / rt - im0 + dim * 0.5 * T * ap) / (1.0 / rt + 1.0 / c.xfRl + dim * 0.5 * T);
        const auto ic = (v - av - e) / rt;
        st[sIe] = (c.rcI * ic + e) + c.rcI * ic;
        st[sImu] = mu + 0.5 * T * (av + ap);
        st[sIap] = av;
        // transformer LF correction, normalisation
        const auto q = c.ieq.b0 * av + st[sIeqA];
        st[sIeqA] = c.ieq.b1 * av - c.ieq.a1 * q + st[sIeqB];
        st[sIeqB] = c.ieq.b2 * av - c.ieq.a2 * q;
        auto o = q * c.norm;
        // drive-dependent brightness: o + g(env) HP(o), g = brightMax min(env / brightRef, 1)
        const auto hb = c.brt.b0 * o + st[sBrt];
        st[sBrt] = c.brt.b1 * o - c.brt.a1 * hb;
        o = o + c.brightMax * std::min(st[sBenv] / c.brightRef, 1.0) * hb;
        // colour shelves, de-emphasis
        const auto lo = c.lo.b0 * o + st[sClo];
        st[sClo] = c.lo.b1 * o - c.lo.a1 * lo;
        const auto hi = c.hi.b0 * lo + st[sChi];
        st[sChi] = c.hi.b1 * lo - c.hi.a1 * hi;
        const auto de = c.deemph.b0 * hi + st[sDeemph];
        st[sDeemph] = c.deemph.b1 * hi - c.deemph.a1 * de;
        // wet amount (Drive-0 fade): blend with the input at the same rate; exactly wet from w = 1
        return c.wet >= 1.0 ? de : c.wet * de + (1.0 - c.wet) * xi;
    }

    const TubeRateTables* shared = nullptr;
    const tube::Voicing* data = &tube::voicing;
    const TubeHeavyTables* heavy = nullptr;
    std::vector<double> ownGrid;
    const double* grid = nullptr;
    double parRestVg = 0.0;
    double fs = 48000.0;
    double knob = 0.0;
    bool bypass = true;
    bool pendingInit = true;
    Controls next, ctl; // next: the knob's controls; ctl: the ones the kernel runs (next, or on the way to it)
    Controls glideFrom;
    int glideLeft = 0, glideTotal = 0;
    bool glideToBypass = false;
    std::array<double, numGains> glideRatio {};
    Bias bias;
    bool biasValid = false;
    bool filtersValid = false;
    double filterFs = 0.0, filterW = 0.0;
    bool gentleFiltersValid = false;
    double gentleFilterFs = 0.0, gentleFilterW = 0.0, gentleFilterG = 0.0;
    std::array<double, numState> st {};
};
} // namespace bqt

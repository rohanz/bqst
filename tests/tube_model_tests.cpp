// bqt::TubeModel: the port must match the Python reference sample-for-sample, and keep BQST's invariants
// (exact bypass at 0, continuity from 0, bounded output at every rate, rate independence, decay to silence).
#include "../src/BqtCreamParams.h"
#include "../src/BqtTubeModel.h"
#include "tube_runtime.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace
{
int failures = 0;
void check(bool ok, const char* what)
{
    if (! ok)
    {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

constexpr double pi = 3.14159265358979323846;
// Tolerance per case: 1e-9 x max(RMS of the expected case, 1e-3), as for Cream, or 10x the reference's own
// sensitivity to a 1-ulp change of one coefficient (stored per case by the exporter), whichever is larger. The heavy
// end is ill-conditioned enough that ulp-level differences between scipy/numpy and the C++ coefficient designs (or
// another platform's libm tan/exp/pow) move the output by more than 1e-9 x RMS; never loosen beyond this.
constexpr double fixtureTolerance = 1.0e-9;
constexpr double conditioningMargin = 10.0;
constexpr double hostRates[] { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };

// Fixture layout (doubles): see tools/cream_model tube/fast/bqst_export.py.
//   magic 7154, version 3, numCases, numAutoGain
//   per case: rate, n, numBlocks, conditioning, numBlocks x (length, knobDb), x[n], y[n]
//   per autogain entry: knobDb, gain
struct Block
{
    int length;
    double knobDb;
};

struct Case
{
    double rate = 0.0;
    double conditioning = 0.0;
    std::vector<Block> blocks;
    const double* x = nullptr;
    const double* y = nullptr;
    size_t n = 0;
};

struct AutoGainEntry
{
    double knobDb, gain;
};

bool isCount(double v, double limit)
{
    return v >= 0.0 && v <= limit && std::equal_to<double>{}(v, std::floor(v));
}

bool parseFixture(const std::vector<double>& d, std::vector<Case>& cases, std::vector<AutoGainEntry>& gains)
{
    const auto size = static_cast<double>(d.size());
    if (d.size() < 4 || ! std::equal_to<double>{}(d[0], 7154.0) || ! std::equal_to<double>{}(d[1], 3.0)
        || ! isCount(d[2], size) || ! isCount(d[3], size))
        return false;
    size_t at = 4;
    auto need = [&](size_t count) { return at + count <= d.size(); };
    for (int c = 0; c < static_cast<int>(d[2]); ++c)
    {
        if (! need(4) || ! (d[at] > 0.0) || ! isCount(d[at + 1], size) || ! isCount(d[at + 2], size)
            || ! (d[at + 3] >= 0.0 && d[at + 3] < 1.0e-3))
            return false;
        Case k;
        k.rate = d[at];
        k.n = static_cast<size_t>(d[at + 1]);
        const auto numBlocks = static_cast<size_t>(d[at + 2]);
        k.conditioning = d[at + 3];
        at += 4;
        if (! need(2 * numBlocks))
            return false;
        size_t total = 0;
        for (size_t b = 0; b < numBlocks; ++b, at += 2)
        {
            if (! isCount(d[at], size) || ! (d[at + 1] >= 0.0 && d[at + 1] <= 18.0))
                return false;
            k.blocks.push_back({ static_cast<int>(d[at]), d[at + 1] });
            total += static_cast<size_t>(d[at]);
        }
        if (total != k.n || ! need(2 * k.n))
            return false;
        k.x = d.data() + at;
        k.y = d.data() + at + k.n;
        at += 2 * k.n;
        cases.push_back(std::move(k));
    }
    for (int g = 0; g < static_cast<int>(d[3]); ++g, at += 2)
    {
        if (! need(2))
            return false;
        gains.push_back({ d[at], d[at + 1] });
    }
    return at == d.size();
}

void fixtureMatches(const char* path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    check(in.good(), "fixture file opens");
    if (! in.good())
        return;
    const auto bytes = static_cast<size_t>(in.tellg());
    std::vector<double> data(bytes / sizeof(double));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size() * sizeof(double)));
    std::vector<Case> cases;
    std::vector<AutoGainEntry> gains;
    const auto parsed = bytes % sizeof(double) == 0 && parseFixture(data, cases, gains);
    check(parsed, "fixture parses");
    if (! parsed)
        return;
    check(cases.size() >= 7 && gains.size() >= 20, "fixture has its cases");

    auto worstRatio = 0.0;
    for (const auto& k : cases)
    {
        bqt::TubeModel m;
        m.prepare(k.rate);
        m.reset();
        size_t i = 0;
        double worst = 0.0, energy = 0.0;
        for (const auto& b : k.blocks)
        {
            m.setKnob(b.knobDb);
            for (int s = 0; s < b.length; ++s, ++i)
            {
                const auto y = m.process(k.x[i]);
                worst = std::fmax(worst, std::fabs(y - k.y[i]));
                if (! std::isfinite(y))
                    worst = INFINITY;
                energy += k.y[i] * k.y[i];
            }
        }
        const auto scale = std::fmax(std::sqrt(energy / static_cast<double>(k.n)), 1.0e-3);
        const auto tolerance = std::fmax(fixtureTolerance * scale, conditioningMargin * k.conditioning);
        worstRatio = std::fmax(worstRatio, worst / scale);
        std::printf("  fixture @ %.0f Hz, %zu blocks: max |err| %.3g = %.3g x RMS (tolerance %.3g x RMS)\n", k.rate,
                    k.blocks.size(), worst, worst / scale, tolerance / scale);
        check(worst <= tolerance, "C++ model matches the reference fixture");
    }
    std::printf("  fixture worst: %.3g x RMS\n", worstRatio);

    for (const auto& g : gains)
    {
        const auto got = static_cast<double>(bqt::TubeModel::autoGainForKnob(static_cast<float>(g.knobDb)));
        // float API: the knob arrives as float, so compare at float precision.
        check(std::fabs(got - g.gain) <= 1.0e-6 * g.gain, "autogain matches the reference compensation");
    }
}

std::vector<double> testSignal(double rate, size_t n, double levelDb, unsigned seed)
{
    std::mt19937 rng(seed);
    std::normal_distribution<double> noise(0.0, 0.3);
    std::vector<double> x(n);
    const auto a = std::pow(10.0, levelDb / 20.0);
    for (size_t i = 0; i < n; ++i)
    {
        const auto t = static_cast<double>(i) / rate;
        x[i] = a * (0.6 * std::sin(2.0 * pi * 220.0 * t) + 0.3 * std::sin(2.0 * pi * 3100.0 * t) + noise(rng));
    }
    return x;
}

void knobZeroIsExactBypass()
{
    bqt::TubeModel m;
    m.prepare(96000.0);
    m.reset();
    const auto x = testSignal(96000.0, 4096, 0.0, 1);
    bool exact = true;
    for (auto s : x)
        exact = exact && std::equal_to<double>{}(m.process(s), s);
    // also after running wet: returning to 0 is exact again
    m.setKnob(12.0);
    for (auto s : x)
        m.process(s);
    m.setKnob(0.0);
    for (auto s : x)
        exact = exact && std::equal_to<double>{}(m.process(s), s);
    check(exact, "knob 0 is an exact pass-through");
}

// The effect grows continuously from 0: the deviation from the input shrinks with the knob and is tiny just
// above 0, with no fixed amount of colour snapping in, and it grows monotonically through the whole Drive-0 fade
// (knob 0 .. tube::fadeKnob = 0.1, Drive 0 .. 1.8 dB; release limit "fade and bypass: monotonic through 0..0.1").
void fadeIsContinuousFromZero()
{
    const auto fadeEndDb = 18.0 * bqt::tube::fadeKnob;
    const double knobs[] { 1.0e-4, 1.0e-3, 0.01, 0.1, 0.25 * fadeEndDb, 0.5 * fadeEndDb, 0.75 * fadeEndDb, fadeEndDb };
    double previous = 0.0;
    bool monotonic = true;
    double first = 0.0, atTenth = 0.0, last = 0.0;
    for (auto k : knobs)
    {
        bqt::TubeModel m;
        m.prepare(48000.0);
        m.reset();
        m.setKnob(k);
        const auto x = testSignal(48000.0, 48000, -12.0, 2);
        double dev = 0.0, ref = 0.0;
        for (size_t i = 0; i < x.size(); ++i)
        {
            const auto y = m.process(x[i]);
            if (i >= x.size() / 2)
            {
                dev = std::fmax(dev, std::fabs(y - x[i]));
                ref = std::fmax(ref, std::fabs(x[i]));
            }
        }
        const auto rel = dev / ref;
        monotonic = monotonic && rel >= previous;
        previous = rel;
        if (std::equal_to<double>{}(k, knobs[0]))
            first = rel;
        if (std::equal_to<double>{}(k, 0.1))
            atTenth = rel;
        last = rel;
    }
    std::printf("  deviation from input at 1e-4 dB %.2g, at 0.1 dB %.2g, at the fade end %.2g (re peak)\n", first,
                atTenth, last);
    // Measured (release data): monotonic; at 1e-4 dB 5.3e-10, at 0.1 dB 5.3e-4, at the fade end 0.12 (re peak).
    check(monotonic, "deviation from the input grows with the knob through the whole Drive-0 fade");
    // The wet amount is the true fade weight (about 2e-9 at 1e-4 dB), so the deviation is tiny but not zero.
    check(first < 1.0e-5, "deviation at 1e-4 dB is below -100 dB");
    check(atTenth < 0.05, "0.1 dB is still a gentle effect");
}

void boundedAtEveryRate()
{
    double worstPeak = 0.0;
    for (auto host : hostRates)
        for (int f = 1; f <= 8; f *= 2)
        {
            const auto rate = host * f;
            for (auto knob : { 0.1, 6.0, 12.0, 18.0 })
            {
                bqt::TubeModel m;
                m.prepare(rate);
                m.reset();
                m.setKnob(knob);
                // hot: +12 dBFS peaks
                const auto x = testSignal(rate, static_cast<size_t>(rate * 0.05), 12.0, 3);
                double peak = 0.0;
                bool finite = true;
                for (auto s : x)
                {
                    const auto y = m.process(s);
                    finite = finite && std::isfinite(y);
                    peak = std::fmax(peak, std::fabs(y));
                }
                check(finite, "finite output at every rate");
                worstPeak = std::fmax(worstPeak, peak);
            }
        }
    std::printf("  hot-input peak over all rates/knobs: %.3g\n", worstPeak);
    check(worstPeak < 64.0, "bounded output with hot input at every rate");
}

// Level and harmonic content do not depend on the processing rate.
void sampleRateIndependent()
{
    for (auto knob : { 3.0, 12.0 })
    {
        double ref = 0.0;
        for (auto rate : { 176400.0, 192000.0, 384000.0, 705600.0 })
        {
            bqt::TubeModel m;
            m.prepare(rate);
            m.reset();
            m.setKnob(knob);
            const auto n = static_cast<size_t>(rate * 0.6);
            double e = 0.0;
            for (size_t i = 0; i < n; ++i)
            {
                const auto y = m.process(0.25 * std::sin(2.0 * pi * 1000.0 * static_cast<double>(i) / rate));
                if (i >= n / 2)
                    e += y * y;
            }
            const auto db = 10.0 * std::log10(e / static_cast<double>(n - n / 2));
            if (rate == 176400.0)
                ref = db;
            check(std::fabs(db - ref) < 0.1, "output level is rate independent (within 0.1 dB)");
        }
    }
}

void stateDecaysToSilence()
{
    bqt::TubeModel m;
    m.prepare(44100.0);
    m.reset();
    m.setKnob(18.0);
    for (auto s : testSignal(44100.0, 44100, 6.0, 4))
        m.process(s);
    double tail = 0.0;
    for (int i = 0; i < 44100 * 12; ++i)
    {
        const auto y = m.process(0.0);
        if (i >= 44100 * 11)
            tail = std::fmax(tail, std::fabs(y));
    }
    std::printf("  peak 11-12 s after a hot full-drive burst: %.2g\n", tail);
    check(tail < 1.0e-5, "state decays to silence");
}

// Drive trajectories as the plugin runs them: the knob is a 20 ms-smoothed value read every 16 host samples, and the
// wet signal is scaled by the ramped autogain with the compensation rise slew. The release limits (// "Limits that define correct"): with silence in, the output stays below -80 dBFS for any trajectory; with music, the
// sample peak during the move (from its start to 20 ms after its end, against the louder of the two ends held) and
// after it (against the target held) is at most 1 dB over. (The sub-20 Hz, short-term level, sag and quiet-gap limits
// are defined on the reference drum/mix clips and checked there: BqstTubeBench --trajectory; this synthetic
// signal has almost no energy below 20 Hz, so a ratio against it measures nothing.) The set covers jumps and 0.01 / 0.2 / 2 s sweeps both ways across the Drive-0
// fade (it ends at knob tube::fadeKnob = 0.1, Drive 1.8 dB), from the fade end to the heavy-end onset (h > 0 from the
// internal drive heavyD0, Drive about 6.3 dB, inside the taper's bridge over 5.5-7.5 dB), through the heavy end and the top.
struct Trajectory
{
    double from, to, seconds; // seconds 0 = a jump (the processor's 20 ms smoothing still applies)
};

constexpr Trajectory trajectories[] {
    { 0.0, 1.8, 0.0 },   { 1.8, 0.0, 0.0 },   { 0.0, 18.0, 0.0 },  { 18.0, 0.0, 0.0 },  { 18.0, 2.0, 0.0 },
    { 2.0, 18.0, 0.0 },  { 0.0, 1.8, 0.01 },  { 1.8, 0.0, 0.2 },   { 1.8, 6.8, 0.2 },   { 6.8, 1.8, 2.0 },
    { 6.8, 12.0, 0.01 }, { 12.0, 6.8, 0.2 },  { 6.8, 12.0, 2.0 },  { 12.0, 18.0, 0.2 }, { 18.0, 12.0, 0.01 },
    { 18.0, 2.0, 0.2 },  { 2.0, 18.0, 2.0 },  { 18.0, 0.0, 2.0 },
};

// Knob (dB) at sample i of a trajectory that starts after `lead` samples, with the processor's linear 20 ms smoothing.
double knobAt(const Trajectory& t, double rate, size_t i, size_t lead)
{
    const auto time = (static_cast<double>(i) - static_cast<double>(lead)) / rate;
    if (time <= 0.0)
        return t.from;
    const auto ramp = std::max(t.seconds, 0.02);
    return t.from + (t.to - t.from) * std::min(time / ramp, 1.0);
}

// Runs a trajectory with the knob and the (ramped) autogain refreshed every `block` samples, as the processor does
// (16 host samples: 16 x the oversampling factor); returns the output (non-finite samples as infinity).
std::vector<double> runTrajectory(double rate, int block, const Trajectory& t, const std::vector<double>& x, size_t lead)
{
    std::vector<double> out(x.size());
    bqt::TubeModel m;
    m.prepare(rate);
    m.reset();
    bqt::TubeAutoGainRamp ramp;
    bqt::TubeCompSlew slew;
    const auto hostBlock = 16;
    const auto hostRate = rate * hostBlock / block;
    for (size_t i = 0; i < x.size(); ++i)
    {
        if (i % static_cast<size_t>(block) == 0)
        {
            const auto k = knobAt(t, rate, i, lead);
            const auto kNext = knobAt(t, rate, i + static_cast<size_t>(block), lead);
            m.setKnob(kNext, block); // controls move per sample across the block to the next block's knob
            const auto fromDb = slew.advance(bqt::TubeModel::compDbForKnob(k), hostBlock, hostRate);
            const auto toDb = slew.peek(bqt::TubeModel::compDbForKnob(kNext), hostBlock, hostRate);
            ramp.start(static_cast<float>(std::pow(10.0, fromDb / 20.0)), static_cast<float>(std::pow(10.0, toDb / 20.0)),
                       block);
        }
        const auto y = static_cast<double>(ramp.next()) * m.process(x[i]);
        out[i] = std::isfinite(y) ? y : INFINITY;
    }
    return out;
}

double peakOf(const std::vector<double>& y, size_t from, size_t to)
{
    double p = 0.0;
    for (size_t i = from; i < std::min(to, y.size()); ++i)
        p = std::fmax(p, std::fabs(y[i]));
    return p;
}

// Band-limited music-like test signal at `rate`: two tones plus noise low-passed at 15 kHz.
std::vector<double> musicSignal(double rate, size_t n)
{
    auto x = testSignal(rate, n, -6.0, 6);
    const auto a = std::exp(-2.0 * pi * 15000.0 / rate);
    double z = 0.0;
    for (auto& v : x)
        v = z = (1.0 - a) * v + a * z;
    return x;
}

void driveTrajectoriesStayClean()
{
    struct Rate
    {
        double rate;
        int block;
        bool allMusic;
    };
    // 44.1 kHz without oversampling and at 8x (each control block spans 128 processing samples there)
    for (const auto& r : { Rate { 44100.0, 16, true }, Rate { 352800.0, 128, false } })
    {
        const auto lead = static_cast<size_t>(r.rate * 0.5); // settle at the start knob first
        int silenceBad = 0, musicBad = 0;
        double worstSilence = 0.0, worstAfterDb = -100.0, worstDuringDb = -100.0;
        for (const auto& t : trajectories)
        {
            const auto n = lead + static_cast<size_t>(r.rate * (std::max(t.seconds, 0.02) + 1.5));
            const std::vector<double> silence(n, 0.0);
            const auto s = peakOf(runTrajectory(r.rate, r.block, t, silence, lead), lead, n);
            worstSilence = std::fmax(worstSilence, s);
            if (! (s < 1.0e-4))
            {
                ++silenceBad;
                std::printf("  silence @ %.0f Hz: %.1f -> %.1f dB in %.2f s: peak %.3g (%.1f dBFS)\n", r.rate, t.from,
                            t.to, t.seconds, s, 20.0 * std::log10(s));
            }
            if (! r.allMusic && t.seconds > 0.0)
                continue;
            // the move ends 20 ms after its last knob change (the smoothing); "after" runs from there
            const auto music = musicSignal(r.rate, n);
            const auto after = lead + static_cast<size_t>(r.rate * (std::max(t.seconds, 0.02) + 0.02));
            const auto y = runTrajectory(r.rate, r.block, t, music, lead);
            const auto heldTo = runTrajectory(r.rate, r.block, { t.to, t.to, 0.0 }, music, lead);
            const auto heldFrom = runTrajectory(r.rate, r.block, { t.from, t.from, 0.0 }, music, lead);
            const auto afterDb = 20.0 * std::log10(peakOf(y, after, n) / peakOf(heldTo, after, n));
            const auto duringDb = 20.0 * std::log10(peakOf(y, lead, after)
                                                    / std::fmax(peakOf(heldFrom, lead, after), peakOf(heldTo, lead, after)));
            worstAfterDb = std::fmax(worstAfterDb, afterDb);
            worstDuringDb = std::fmax(worstDuringDb, duringDb);
            if (! (afterDb <= 1.0 && duringDb <= 1.0))
            {
                ++musicBad;
                std::printf("  music @ %.0f Hz: %.1f -> %.1f dB in %.2f s: peak during %+.2f, after %+.2f dB\n", r.rate,
                            t.from, t.to, t.seconds, duringDb, afterDb);
            }
        }
        std::printf("  Drive trajectories @ %.0f Hz (blocks of %d): worst silence %.3g (%.1f dBFS); music: worst peak during "
                    "%+.2f dB, after %+.2f dB\n", r.rate, r.block, worstSilence,
                    20.0 * std::log10(std::fmax(worstSilence, 1.0e-30)), worstDuringDb, worstAfterDb);
        // Measured (release data, arm64 Release), 44.1 kHz / 8x, controls glided per sample as the plugin runs them:
        // silence -102.4 / -102.4 dBFS (bound -80 dBFS); music worst peak during +0.57 / +0.55 dB, after +0.22 / +0.22 dB
        // (bound +1 dB). With the controls switched once per block (1.4.0): silence -120.7 / -120.5 dBFS, peak during
        // +0.52 / +0.54 dB.
        check(silenceBad == 0, "silence stays below -80 dBFS for every Drive trajectory");
        check(musicBad == 0, "music under every Drive trajectory: sample peak during and after the move <= 1 dB over the held "
                             "ends");
    }
}

// Fast Drive moves without control-rate corners. The plugin recomputes the controls once per control block (16 host
// samples) and moves them per sample across the block (setKnob with a glide length). The ideal is a model whose
// controls follow the 20 ms-smoothed knob exactly at every sample (setKnob every sample, no glide), which has no block
// structure at all. A corner left at a block start is a slope change there: it shows up as output curvature (|second
// difference|) at the samples either side of the block start. Measured: a 110 Hz sine at 1.0 peak (the plugin's 0.4
// peak at Input +8 dB), Drive jumps 18 -> 6, 6 -> 18, 18 -> 0, 0 -> 9 dB through the 20 ms smoothing, at 48 kHz x 1, 2
// and 4 (blocks of 16, 32, 64 processing samples), over the 100 ms from the jump.
// Check: the largest curvature at block starts is at most 1.1 x the ideal's largest curvature anywhere. Measured with
// the glide at most 1.03 x; switched once per block (setKnob without a glide, the reference's own block behaviour)
// 9.7-100 x. The largest curvature anywhere is printed too (glide 0.86-1.29 x the ideal): where the knob path or the
// taper has a slope change (the move's start; the taper's breakpoints, which inside its bridge over Drive 5.5-7.5 dB
// a 20 ms move crosses within a few samples), the glide's straight path through the block and the ideal's per-sample
// path differ slightly, mid-block. Those features are in the ideal too (0 -> 9 dB: 0.0014 against 0.0002 held); they are
// the generated data, not the control rate.
void driveJumpsHaveNoControlRateCorners()
{
    struct Jump
    {
        double from, to;
    };
    constexpr Jump jumps[] { { 18.0, 6.0 }, { 6.0, 18.0 }, { 18.0, 0.0 }, { 0.0, 9.0 } };
    constexpr double hostRate = 48000.0;
    auto worstGlide = 0.0, worstStep = 0.0, worstGlideAnywhere = 0.0;
    for (const int factor : { 1, 2, 4 })
    {
        const auto rate = hostRate * factor;
        const auto block = static_cast<size_t>(16 * factor);
        const auto jumpAt = block * static_cast<size_t>(rate * 0.5 / static_cast<double>(block));
        const auto n = jumpAt + static_cast<size_t>(rate * 0.1);
        const auto ramp = 0.02 * rate;
        for (const auto& j : jumps)
        {
            const auto knob = [&](size_t i)
            {
                return i <= jumpAt ? j.from
                                   : j.from + (j.to - j.from) * std::min(static_cast<double>(i - jumpAt) / ramp, 1.0);
            };
            // mode 0: per-sample controls (the ideal), 1: glide across each block, 2: switched once per block.
            // anywhere: largest curvature over the window; atStarts: at the samples either side of a block start.
            double anywhere[3] {}, atStarts[3] {};
            for (int mode = 0; mode < 3; ++mode)
            {
                bqt::TubeModel m;
                m.prepare(rate);
                m.reset();
                double y0 = 0.0, y1 = 0.0;
                for (size_t i = 0; i < n; ++i)
                {
                    if (mode == 0)
                        m.setKnob(knob(i));
                    else if (i % block == 0)
                    {
                        if (mode == 1)
                            m.setKnob(knob(i + block), static_cast<int>(block));
                        else
                            m.setKnob(knob(i));
                    }
                    const auto y = m.process(std::sin(2.0 * bqt::tube_detail::pi * 110.0 * static_cast<double>(i) / rate));
                    if (i > jumpAt + 1) // curvature centred on sample i - 1
                    {
                        const auto c = std::isfinite(y) ? std::fabs(y - 2.0 * y1 + y0) : INFINITY;
                        anywhere[mode] = std::fmax(anywhere[mode], c);
                        const auto centre = (i - 1) % block;
                        if (centre == 0 || centre == block - 1)
                            atStarts[mode] = std::fmax(atStarts[mode], c);
                    }
                    y0 = y1;
                    y1 = y;
                }
            }
            const auto glide = atStarts[1] / anywhere[0], step = atStarts[2] / anywhere[0];
            worstGlide = std::fmax(worstGlide, glide);
            worstStep = std::fmax(worstStep, step);
            worstGlideAnywhere = std::fmax(worstGlideAnywhere, anywhere[1] / anywhere[0]);
            std::printf("  Drive jump %4.1f -> %4.1f dB @ %.0f Hz: ideal (per-sample controls) curvature %.5f; at block "
                        "starts glided %.2f x, switched per block %.2f x; anywhere glided %.2f x\n",
                        j.from, j.to, rate, anywhere[0], glide, step, anywhere[1] / anywhere[0]);
        }
    }
    std::printf("  Drive jumps: worst at block starts glided %.2f x, switched per block %.2f x the ideal; anywhere "
                "glided %.2f x\n", worstGlide, worstStep, worstGlideAnywhere);
    check(worstGlide <= 1.1, "a fast Drive move leaves no corner at the control-block starts (glided controls)");
}

// With the knob held, setKnob with a glide length (the plugin) is exactly setKnob without (the reference): nothing
// moves, bit for bit, at every rate the plugin runs and across the whole knob, including the fade and the heavy end.
void heldKnobIsUnchangedByTheGlide()
{
    bool identical = true;
    struct Setting
    {
        double hostRate;
        int factor;
    };
    for (const auto& setting : { Setting { 44100.0, 1 }, Setting { 48000.0, 2 }, Setting { 48000.0, 4 }, Setting { 44100.0, 8 } })
        for (const auto knob : { 0.5, 1.8, 4.0, 6.5, 9.0, 13.0, 18.0 })
        {
            const auto rate = setting.hostRate * setting.factor;
            const auto block = static_cast<size_t>(16 * setting.factor);
            bqt::TubeModel plain, glided;
            for (auto* m : { &plain, &glided })
            {
                m->prepare(rate);
                m->reset();
                m->setKnob(knob);
            }
            for (size_t i = 0; i < static_cast<size_t>(rate * 0.2); ++i)
            {
                if (i > 0 && i % block == 0)
                {
                    plain.setKnob(knob);
                    glided.setKnob(knob, static_cast<int>(block));
                }
                const auto x = 0.9 * std::sin(2.0 * bqt::tube_detail::pi * 110.0 * static_cast<double>(i) / rate)
                             + 0.3 * std::sin(2.0 * bqt::tube_detail::pi * 3100.0 * static_cast<double>(i) / rate);
                identical = identical && std::equal_to<double>{}(plain.process(x), glided.process(x));
            }
        }
    check(identical, "with the knob held the glided controls give bit-identical output to the reference path");
}

// After reset() the output depends only on what comes next, not on what the model ran before (prior knob held, moving,
// or 0), with or without a glide on the next setKnob.
void resetForgetsTheHistory()
{
    const double rate = 48000.0;
    const int block = 16;
    const auto run = [&](double prior, double priorNext, double knob, int glide)
    {
        bqt::TubeModel m;
        m.prepare(rate);
        m.reset();
        std::vector<double> out;
        // prior knob held for 2000 samples, then ramping to priorNext over 2000; stopped half-way through a block
        for (int i = 0; i < 3000; ++i)
        {
            if (i % block == 0)
                m.setKnob(prior + (priorNext - prior) * std::clamp((i - 2000) / 2000.0, 0.0, 1.0), block);
            m.process(0.4 * std::sin(2.0 * bqt::tube_detail::pi * 110.0 * i / rate));
        }
        m.reset();
        for (int i = 0; i < 4000; ++i)
        {
            if (i % block == 0)
                m.setKnob(knob, glide);
            out.push_back(m.process(0.4 * std::sin(2.0 * bqt::tube_detail::pi * 110.0 * i / rate)));
        }
        return out;
    };
    bool same = true;
    for (const auto knob : { 0.9, 6.5, 12.0 })
        for (const auto glide : { 0, block })
        {
            const auto reference = run(0.0, 0.0, knob, glide);
            for (const auto& [prior, priorNext] : { std::pair { 12.0, 12.0 }, std::pair { 6.0, 6.0 }, std::pair { knob, knob },
                                                    std::pair { 18.0, 0.0 }, std::pair { 3.0, 14.0 } })
                same = same && run(prior, priorNext, knob, glide) == reference;
        }
    check(same, "after reset() the output does not depend on what the model ran before");
}

// The plugin recomputes the autogain every 16 host samples from the 20 ms-smoothed drive and, for Tube, ramps it
// linearly per sample across each such block (BqtProcessorDsp.cpp). Worst per-block and per-sample steps for a jump
// (the smoothing's 20 ms ramp) and a 0.2 s sweep, at 44.1 kHz without oversampling (the coarsest case).
void autoGainStepsAreSmall()
{
    const auto rate = 44100.0;
    const int block = 16;
    double worstBlock[2] = { 0.0, 0.0 }, worstSample[2] = { 0.0, 0.0 };
    for (int j = 0; j < 2; ++j)
    {
        const auto seconds = j == 0 ? 0.2 : 0.02;
        const auto ramp = static_cast<int>(rate * seconds);
        for (auto dir : { 1, -1 })
        {
            const auto knobAtSample = [&](int i)
            {
                const auto u = std::min(static_cast<double>(i) / ramp, 1.0);
                return dir > 0 ? 18.0 * u : 18.0 * (1.0 - u);
            };
            const auto gain = [&](int i)
            { return static_cast<double>(bqt::TubeModel::autoGainForKnob(static_cast<float>(knobAtSample(i)))); };
            auto previousDb = 20.0 * std::log10(gain(0));
            for (int start = 0; start < ramp + block; start += block)
            {
                const auto g0 = gain(start), g1 = gain(start + block);
                worstBlock[j] = std::fmax(worstBlock[j], std::fabs(20.0 * std::log10(g1 / g0)));
                for (int k = 0; k < block; ++k)
                {
                    const auto db = 20.0 * std::log10(g0 + (g1 - g0) * k / block);
                    worstSample[j] = std::fmax(worstSample[j], std::fabs(db - previousDb));
                    previousDb = db;
                }
            }
        }
    }
    std::printf("  autogain per 16-sample block %.3f dB (0.2 s sweep) / %.3f dB (jump); per sample with the ramp %.4f / "
                "%.4f dB\n", worstBlock[0], worstBlock[1], worstSample[0], worstSample[1]);
    // release limit "compensation rate": at most 0.12 dB per host sample for the fastest move the
    // plugin delivers, a full 0 -> 18 dB jump through the 20 ms Drive smoothing (no rise slew here, so this is the
    // steepest case), at 44.1 kHz. Measured with the release table, per sample with the ramp on that jump: 0.0283 dB
    // (per 16-sample block 0.443 dB). The tables'
    // shape is the reference's to change, not this test's.
    check(worstSample[1] <= 0.12, "the ramped autogain moves at most 0.12 dB per sample even on a Drive jump");
}

// The heavy-end bias uses table-guided bisections on the audio thread; they must equal the reference's plain
// bisections bit for bit at any heavy fraction.
void guidedBisectionsAreExact()
{
    const auto& tables = bqt::TubeHeavyTables::get();
    const auto n = static_cast<double>(bqt::TubeHeavyTables::points);
    bool exact = true;
    const auto& p = bqt::tube::voicing;
    for (int i = 0; i <= 4000; ++i)
    {
        const auto h = i == 0 ? 1.0e-9 : static_cast<double>(i) / 4000.0 - 1.0e-7 * (i % 3);
        for (int stage = 0; stage < 2; ++stage)
        {
            const auto& s = stage == 0 ? p.stageB : p.stageA;
            const auto i1 = stage == 0 ? p.heavyI1 : p.heavyI1a;
            const auto current = s.iq * std::pow(i1 / s.iq, h);
            const auto* col = tables.column(2 * stage);
            const auto guess = bqt::tube_detail::cubic(col, 0.0, 1.0, n, h);
            const auto vk = bqt::tube_detail::cathodeForCurrent(s, current);
            exact = exact && std::equal_to<double>{}(bqt::tube_detail::cathodeForCurrentNear(s, current, guess), vk);
            const auto rk = s.rk * (vk / tables.vkAtIq[static_cast<size_t>(stage)]) * s.iq / current;
            const auto qGuess = bqt::tube_detail::cubic(tables.column(2 * stage + 1), 0.0, 1.0, n, h);
            exact = exact && std::equal_to<double>{}(bqt::tube_detail::cathodeQuiescentNear(s, rk, qGuess),
                                                     bqt::tube_detail::cathodeQuiescent(s, rk));
        }
    }
    check(exact, "table-guided heavy-end bisections equal the plain bisections bit for bit");
}

// With the Drive held the ramped compensation is exactly the table value on every sample.
void heldAutoGainIsTheTableValue()
{
    bool exact = true;
    for (float knob = 0.0f; knob <= 18.0f; knob += 0.37f)
    {
        const auto g = bqt::TubeModel::autoGainForKnob(knob);
        bqt::TubeAutoGainRamp ramp;
        for (int interval : { 16, 32, 64, 128 })
        {
            ramp.start(g, bqt::TubeModel::autoGainForKnob(knob), interval);
            for (int i = 0; i < 4 * interval; ++i)
                exact = exact && std::equal_to<float>{}(ramp.next(), g);
        }
    }
    check(exact, "with the Drive held the ramped autogain equals the table value exactly");
}

// NaN, +-inf and huge finite input never poison the model: every output stays finite, and once normal input returns
// the output settles back to what a fresh model gives.
void nonFiniteInputRecovers()
{
    const auto rate = 44100.0;
    const double poisons[] { std::numeric_limits<double>::quiet_NaN(), INFINITY, -INFINITY, -1.0e300, 1.0e300, -1.0e30,
                             3.0e5 };
    for (auto knob : { 1.0, 18.0 })
        for (auto poison : poisons)
        {
            bqt::TubeModel m, fresh;
            for (auto* model : { &m, &fresh })
            {
                model->prepare(rate);
                model->reset();
            }
            const auto x = testSignal(rate, static_cast<size_t>(rate * 4.0), -12.0, 9);
            const auto poisonFrom = static_cast<size_t>(rate * 0.5), poisonTo = poisonFrom + 300;
            bool finite = true;
            double err = 0.0, ref = 0.0;
            for (size_t i = 0; i < x.size(); ++i)
            {
                if (i % 16 == 0)
                {
                    m.setKnob(knob);
                    fresh.setKnob(knob);
                }
                const auto in = i >= poisonFrom && i < poisonTo ? poison : x[i];
                const auto y = m.process(in);
                const auto yf = fresh.process(x[i]);
                finite = finite && std::isfinite(y);
                if (i >= x.size() - static_cast<size_t>(rate * 0.5))
                {
                    err += (y - yf) * (y - yf);
                    ref += yf * yf;
                }
            }
            check(finite, "output stays finite through NaN / inf / huge input");
            if (! (err <= 1.0e-4 * ref))
                std::printf("  knob %.0f poison %g: recovery error %.3g re fresh\n", knob, poison, std::sqrt(err / ref));
            check(err <= 1.0e-4 * ref, "output recovers after NaN / inf / huge input (within -40 dB of a fresh model)");
        }
}

// The compensation rise slew (the reference's comp_slew): the first block is at its target, a held target stays
// exactly there, a lower target applies at once and a higher one closes 1 - exp(-n / (compRiseMs x fs)) of the gap
// per block (the rise time is generated data, bqt::tube::compRiseMs).
void compensationSlew()
{
    const auto fs = 44100.0;
    bqt::TubeCompSlew s;
    check(std::equal_to<double>{}(s.advance(7.25, 16, fs), 7.25), "slew: the first block starts at its target");
    bool held = true;
    for (int i = 0; i < 1000; ++i)
        held = held && std::equal_to<double>{}(s.advance(7.25, 16, fs), 7.25);
    check(held, "slew: a held target is applied exactly");
    check(std::equal_to<double>{}(s.peek(2.0, 16, fs), 2.0) && std::equal_to<double>{}(s.appliedDb, 7.25),
          "slew: peek does not commit");
    check(std::equal_to<double>{}(s.advance(2.0, 16, fs), 2.0), "slew: a fall applies at once");
    const auto tau = bqt::tube::compRiseMs * 1.0e-3 * fs; // rise time constant in samples
    const auto c = 1.0 - std::exp(-16.0 / tau);
    check(std::fabs(s.advance(12.0, 16, fs) - (2.0 + 10.0 * c)) < 1.0e-12, "slew: a rise closes the one-pole fraction");
    // After about one time constant, 1 - 1/e of the step has arrived.
    const auto blocks = static_cast<int>(std::lround(tau / 16.0));
    for (int i = 1; i < blocks; ++i)
        s.advance(12.0, 16, fs);
    check(std::fabs(s.appliedDb - (12.0 - 10.0 * std::exp(-blocks * 16.0 / tau))) < 1.0e-9,
          "slew: one-pole time constant compRiseMs");
    s.reset();
    check(std::equal_to<double>{}(s.advance(12.0, 16, fs), 12.0), "slew: reset restarts at the target");
}

// --- Acceptance against the reference's final test vectors ------------------------------------------------------------
// tools/cream_model data/tube/fast_vectors (manifest.json + one .npy per case). Large and private, so not committed:
// the test reads them from the private model checkout when present and skips with a message otherwise.

std::vector<double> readNpy(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    char magic[8] {};
    in.read(magic, 8);
    if (! in.good() || std::string(magic, 6) != "\x93NUMPY")
        return {};
    size_t headerLen = 0;
    if (magic[6] == 1)
    {
        unsigned char b[2] {};
        in.read(reinterpret_cast<char*>(b), 2);
        headerLen = static_cast<size_t>(b[0]) | (static_cast<size_t>(b[1]) << 8);
    }
    else
    {
        unsigned char b[4] {};
        in.read(reinterpret_cast<char*>(b), 4);
        headerLen = static_cast<size_t>(b[0]) | (static_cast<size_t>(b[1]) << 8) | (static_cast<size_t>(b[2]) << 16)
                  | (static_cast<size_t>(b[3]) << 24);
    }
    std::string header(headerLen, ' ');
    in.read(header.data(), static_cast<std::streamsize>(headerLen));
    if (header.find("'<f8'") == std::string::npos || header.find("'fortran_order': False") == std::string::npos)
        return {};
    const auto open = header.find("'shape': (");
    if (open == std::string::npos)
        return {};
    const auto n = static_cast<size_t>(std::stoull(header.substr(open + 10)));
    if (header.find(',', open + 10) > header.find(')', open + 10)) // 1-D only: "(N,)"
        return {};
    std::vector<double> v(n);
    in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * sizeof(double)));
    return in.good() ? v : std::vector<double> {};
}

struct VectorCase
{
    std::string file, input, voicing, label;
    double rate = 0.0, tolerance = 0.0;
    bool vintage = false, bitExact = false;
};

// The manifest is a flat JSON array of flat objects; read the fields this test needs.
std::vector<VectorCase> readManifest(const std::string& path)
{
    std::ifstream in(path);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<VectorCase> out;
    size_t at = 0;
    while ((at = text.find('{', at)) != std::string::npos)
    {
        const auto end = text.find('}', at);
        if (end == std::string::npos)
            break;
        const auto obj = text.substr(at, end - at);
        const auto raw = [&](const char* key) -> std::string
        {
            const auto k = obj.find(std::string("\"") + key + "\"");
            if (k == std::string::npos)
                return {};
            auto v = obj.find(':', k) + 1;
            while (v < obj.size() && std::isspace(static_cast<unsigned char>(obj[v])))
                ++v;
            auto e = v;
            if (obj[v] == '"')
                return obj.substr(v + 1, obj.find('"', v + 1) - v - 1);
            while (e < obj.size() && obj[e] != ',' && obj[e] != '\n')
                ++e;
            return obj.substr(v, e - v);
        };
        VectorCase c;
        c.file = raw("file");
        c.input = raw("input");
        c.voicing = raw("voicing");
        c.label = raw("case");
        c.rate = std::stod(raw("rate"));
        c.tolerance = std::stod(raw("tolerance_rel_rms"));
        c.vintage = raw("vintage").rfind("true", 0) == 0;
        c.bitExact = raw("bit_exact").rfind("true", 0) == 0;
        out.push_back(c);
        at = end + 1;
    }
    return out;
}

// The manifest also lists voicings BQST does not ship; BQST compiles only this one.
constexpr const char* compiledVoicing = "main";

// The reference's Vintage (tube/fast/vintage.py): JUCE's makeHighShelf formula in double at the processing rate,
// direct-form filtering (scipy lfilter).
void vintageShelf(std::vector<double>& y, double fs)
{
    const auto A = std::sqrt(std::pow(10.0, bqt::cream::vintageDb / 20.0));
    const auto am1 = A - 1.0, ap1 = A + 1.0;
    const auto w = 2.0 * pi * std::max(bqt::cream::vintageHz, 2.0) / fs;
    const auto cw = std::cos(w);
    const auto beta = std::sin(w) * std::sqrt(A) / bqt::cream::vintageQ;
    const auto am1c = am1 * cw;
    double b[3] { A * (ap1 + am1c + beta), A * -2.0 * (am1 + ap1 * cw), A * (ap1 + am1c - beta) };
    double a[3] { ap1 - am1c + beta, 2.0 * (am1 - ap1 * cw), ap1 - am1c - beta };
    for (int i = 2; i >= 0; --i)
    {
        b[i] /= a[0];
        a[i] /= a[0];
    }
    double z1 = 0.0, z2 = 0.0;
    for (auto& v : y)
    {
        const auto x = v;
        const auto out = b[0] * x + z1;
        z1 = b[1] * x - a[1] * out + z2;
        z2 = b[2] * x - a[2] * out;
        v = out;
    }
}

// tube.fast.trajectory.knob_path: the knob (dB) per block of `blk` samples as the plugin delivers it - host targets
// every 64 samples at rate fs over `total` s, or one jump, each new target restarting a 20 ms linear ramp from the
// current value; the move starts at 1.0 s.
std::vector<double> knobPath(double a, double b, size_t nb, bool ramp, double total, int blk, double fs)
{
    constexpr double t0 = 1.0, step = 64.0, smooth = 0.02;
    std::vector<double> out;
    double cur = a, start = a, tgt = a, ts = 0.0;
    for (size_t i = 0; i < nb; ++i)
    {
        const auto t = static_cast<double>(i * static_cast<size_t>(blk)) / fs;
        if (t >= t0)
        {
            const auto nt = ramp || std::equal_to<double>{}(total, 0.0)
                                ? b
                                : a + (b - a) * std::min(1.0, std::floor((t - t0) * fs / step) * step / fs / total);
            if (! std::equal_to<double>{}(nt, tgt))
            {
                tgt = nt;
                start = cur;
                ts = t;
            }
            cur = start + (tgt - start) * std::min(1.0, (t - ts) / smooth);
        }
        out.push_back(cur);
    }
    return out;
}

// Static cases (tube.fast.export.reference): knob held from the start, compensation applied, Vintage when on. The
// model's knob is refreshed every 16 samples (the plugin refreshes it every 16 host samples) (an unchanged knob must be an exact no-op).
// Moves (tube.fast.trajectory.plugin): knob per block of 16 from knobPath, compensation through the rise slew.
// rt: render with voicing data loaded at run time instead of the compiled-in data (the equality check below).
std::vector<double> renderVectorCase(const VectorCase& c, std::vector<double> x, const bqt::TubeRuntimeData* rt = nullptr)
{
    const auto* data = rt != nullptr ? &rt->voicing : &bqt::tube::voicing;
    bqt::TubeModel m;
    if (rt != nullptr)
        m.useVoicingData(&rt->voicing, &rt->heavy);
    m.prepare(c.rate);
    m.reset();
    constexpr int blk = 16;
    if (c.label.size() > 1 && c.label[0] == 'k' && std::isdigit(static_cast<unsigned char>(c.label[1])))
    {
        const auto knobDb = std::stod(c.label.substr(1)) * 18.0;
        const auto gain = std::pow(10.0, bqt::TubeModel::compDbForKnob(knobDb, data) / 20.0);
        std::vector<double> y(x.size());
        for (size_t i = 0; i < x.size(); ++i)
        {
            if (i % blk == 0)
                m.setKnob(knobDb);
            y[i] = knobDb > 0.0 ? m.process(x[i]) * gain : m.process(x[i]);
        }
        if (c.vintage)
            vintageShelf(y, c.rate);
        return y;
    }
    struct Move
    {
        const char* label;
        double a, b, total;
        bool ramp;
    };
    constexpr Move moves[] { { "up_stairs50ms", 0.2, 18.0, 0.05, false },
                             { "down_stairs50ms", 18.0, 2.0, 0.05, false },
                             { "from_bypass_ramp", 0.0, 18.0, 0.0, true } };
    for (const auto& mv : moves)
    {
        if (c.label != mv.label)
            continue;
        x.resize(x.size() / blk * blk);
        const auto nb = x.size() / blk;
        const auto ks = knobPath(mv.a, mv.b, nb, mv.ramp, mv.total, blk, c.rate);
        bqt::TubeCompSlew slew;
        std::vector<double> y(x.size());
        for (size_t b = 0; b < nb; ++b)
        {
            m.setKnob(ks[b]);
            const auto g = std::pow(10.0, slew.advance(bqt::TubeModel::compDbForKnob(ks[b], data), blk, c.rate) / 20.0);
            for (size_t i = b * blk; i < (b + 1) * blk; ++i)
                y[i] = m.process(x[i]) * g;
        }
        return y;
    }
    return {};
}

void vectorsMatch(const std::string& dir)
{
    const auto cases = readManifest(dir + "/manifest.json");
    if (cases.empty())
    {
        std::printf("  SKIPPED: reference test vectors not found at '%s' (manifest.json); the fixture test above still "
                    "pins the port. Pass the vector folder as the second argument (CMake: BQST_TUBE_VECTORS).\n",
                    dir.c_str());
        return;
    }
    check(cases.size() == 77, "vector manifest lists the 77 cases");
    std::map<std::string, std::vector<double>> inputs; // the manifest's input_<rate>.npy (authoritative, float64)
    double worstRatio = 0.0;
    int exactCases = 0, passed = 0, run = 0, skipped = 0;
    for (const auto& c : cases)
    {
        if (c.voicing != compiledVoicing)
        {
            ++skipped;
            continue;
        }
        ++run;
        auto& input = inputs[c.input];
        if (input.empty() && ! c.input.empty())
            input = readNpy(dir + "/" + c.input);
        const auto ref = readNpy(dir + "/" + c.file);
        const auto known = ! input.empty() && ! ref.empty();
        check(known, "vector case readable");
        if (! known)
            continue;
        const auto y = renderVectorCase(c, input);
        if (y.size() != ref.size())
        {
            std::printf("  %s: length %zu, reference %zu\n", c.file.c_str(), y.size(), ref.size());
            check(false, "vector case renders the reference's length");
            continue;
        }
        double err = 0.0, energy = 0.0;
        bool exact = true;
        for (size_t i = 0; i < y.size(); ++i)
        {
            const auto d = y[i] - ref[i];
            exact = exact && std::equal_to<double>{}(y[i], ref[i]);
            err += std::isfinite(d) ? d * d : INFINITY;
            energy += ref[i] * ref[i];
        }
        const auto rel = std::sqrt(err / std::fmax(energy, 1.0e-300));
        const auto ok = c.bitExact ? exact : rel <= c.tolerance;
        if (c.bitExact)
            exactCases += exact ? 1 : 0;
        else
            worstRatio = std::fmax(worstRatio, rel / c.tolerance);
        passed += ok ? 1 : 0;
        char tol[32];
        std::snprintf(tol, sizeof tol, "%.2g", c.tolerance);
        std::printf("  vector %-40s rel RMS err %.3g (tolerance %s)%s\n", c.file.c_str(), rel,
                    c.bitExact ? "bit-exact" : tol, ok ? "" : "  <-- FAIL");
        check(ok, c.bitExact ? "knob-0 vector is bit-exact" : "vector within its tolerance");
    }
    std::printf("  vectors: %d / %d %s pass, %d other voicings skipped (not compiled); bit-exact cases %d; worst error / "
                "tolerance %.3g\n", passed, run, compiledVoicing, skipped, exactCases, worstRatio);
    check(run > 0, "the manifest has cases for the compiled voicing");
}

// --- Runtime voicing data (BqstTubeRender) ------------------------------------------------------------------------
// A runtime voicing file exported from the SAME parameter file as src/BqtTubeParams.h must be the same data, and the
// model must give bit-identical output with it: field by field and table by table, then on every fixture case and every
// reference vector of the compiled voicing (compiled-in path vs runtime path, bit for bit), plus the compensation and the
// shared tables.
// Run with `BqstTubeTests <fixture> <vectors> --runtime <file>`; ctest runs without it (the file is not committed).
std::vector<double> renderFixtureCase(const Case& k, const bqt::TubeRuntimeData* rt)
{
    bqt::TubeModel m;
    if (rt != nullptr)
        m.useVoicingData(&rt->voicing, &rt->heavy);
    m.prepare(k.rate);
    m.reset();
    std::vector<double> y;
    size_t i = 0;
    for (const auto& b : k.blocks)
    {
        m.setKnob(b.knobDb);
        for (int s = 0; s < b.length; ++s, ++i)
            y.push_back(m.process(k.x[i]));
    }
    return y;
}

void runtimeDataMatchesCompiled(const std::string& runtimePath, const char* fixturePath, const std::string& vectorDir)
{
    bqt::TubeRuntimeData rt;
    std::string error;
    const auto loaded = rt.load(runtimePath, error);
    if (! loaded)
        std::printf("  runtime file: %s\n", error.c_str());
    check(loaded, "runtime voicing file loads");
    if (! loaded)
        return;
    std::printf("  runtime file %s (from %s, sha256 %s)\n", runtimePath.c_str(), rt.source.c_str(), rt.sha256.c_str());
    check(bqt::tube_runtime::sameBits(bqt::tube_runtime::flatten(rt.voicing), bqt::tube_runtime::flatten(bqt::tube::voicing)),
          "runtime voicing equals the compiled voicing, every field and table");
    const auto& h = bqt::TubeHeavyTables::get();
    check(rt.heavy.data == h.data && rt.heavy.vkAtIq == h.vkAtIq, "heavy tables from the runtime data equal the compiled ones");
    bool sameComp = true;
    for (int i = 0; i <= 1800; ++i)
    {
        const auto k = 0.01 * i;
        sameComp = sameComp
                && std::equal_to<double>{}(bqt::TubeModel::compDbForKnob(k, &rt.voicing),
                                           bqt::TubeModel::compDbForKnob(k));
    }
    check(sameComp, "compensation from the runtime data is bit-identical");
    {
        bqt::TubeRateTables compiled, runtime;
        compiled.build(44100.0);
        runtime.build(44100.0, &rt.voicing);
        bool same = true;
        for (int f = 0; f < 4; ++f)
        {
            const auto fs = 44100.0 * (1 << f);
            same = same && std::memcmp(compiled.find(fs), runtime.find(fs),
                                       sizeof(double) * static_cast<size_t>(bqt::tube::gridTablePoints)) == 0;
        }
        check(same, "per-rate tables from the runtime data are bit-identical");
    }

    std::ifstream in(fixturePath, std::ios::binary | std::ios::ate);
    const auto bytes = static_cast<size_t>(in.tellg());
    std::vector<double> data(bytes / sizeof(double));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size() * sizeof(double)));
    std::vector<Case> cases;
    std::vector<AutoGainEntry> gains;
    check(parseFixture(data, cases, gains), "fixture parses (runtime check)");
    int identical = 0;
    for (const auto& k : cases)
        identical += renderFixtureCase(k, nullptr) == renderFixtureCase(k, &rt) ? 1 : 0;
    std::printf("  runtime vs compiled, fixture: %d / %zu cases bit-identical\n", identical, cases.size());
    check(identical == static_cast<int>(cases.size()) && ! cases.empty(), "runtime data renders the fixture bit-identically");

    const auto vcases = readManifest(vectorDir + "/manifest.json");
    check(vcases.size() == 77, "runtime check: the 77 reference vectors are present");
    std::map<std::string, std::vector<double>> inputs;
    identical = 0;
    int compared = 0;
    for (const auto& c : vcases)
    {
        if (c.voicing != compiledVoicing)
            continue;
        ++compared;
        auto& input = inputs[c.input];
        if (input.empty())
            input = readNpy(vectorDir + "/" + c.input);
        const auto a = renderVectorCase(c, input), b = renderVectorCase(c, input, &rt);
        const auto same = ! a.empty() && a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(double)) == 0;
        identical += same ? 1 : 0;
        if (! same)
            std::printf("  runtime vs compiled differ: %s\n", c.file.c_str());
    }
    std::printf("  runtime vs compiled, vectors: %d / %d %s cases bit-identical\n", identical, compared, compiledVoicing);
    check(identical == compared && compared > 0, "runtime data renders every vector of the compiled voicing bit-identically");
}

void sharedTablesMatchOwnTables()
{
    bqt::TubeRateTables tables;
    tables.build(48000.0);
    check(tables.find(48000.0 * 8) != nullptr, "shared tables cover host x 8");
    bool exact = true;
    check(tables.find(44100.0, &exact) == tables.find(48000.0) && ! exact,
          "a rate that was not built gets the nearest built rate's table, flagged inexact");
    bqt::TubeModel own, shared;
    shared.useTables(&tables);
    for (auto* m : { &own, &shared })
    {
        m->prepare(192000.0);
        m->reset();
        m->setKnob(16.0);
    }
    bool same = true;
    for (auto s : testSignal(192000.0, 8192, 0.0, 5))
        same = same && std::equal_to<double>{}(own.process(s), shared.process(s));
    check(same, "shared per-rate tables give the same output as a model's own table");
}

// Prepare can run on the audio thread, so a model with shared tables never builds its own: a rate
// mismatch takes the nearest built rate's table, a rounded rate still matches exactly, and before the shared tables
// are built the model passes the signal through.
void sharedTablesNeverBuild()
{
    bqt::TubeRateTables tables;
    tables.build(48000.0);
    const auto x = testSignal(96000.0, 9600, 0.0, 7);
    const auto run = [&](bqt::TubeModel& m, double fs)
    {
        m.prepare(fs);
        m.reset();
        m.setKnob(14.0);
        std::vector<double> y;
        for (auto s : x)
            y.push_back(m.process(s));
        return y;
    };
    const auto builds = bqt::TubeModel::ownTableBuilds.load();

    bqt::TubeModel exactRate, roundedRate;
    exactRate.useTables(&tables);
    roundedRate.useTables(&tables);
    bool exact = false;
    check(tables.find(96000.0 * (1.0 + 4.0e-16), &exact) == tables.find(96000.0) && exact,
          "a rate within rounding of a built rate matches it exactly");
    {
        // Same table; the filter coefficients see the 1-ulp rate difference, so allow for that alone.
        const auto a = run(exactRate, 96000.0), b = run(roundedRate, 96000.0 * (1.0 + 4.0e-16));
        auto worst = 0.0;
        for (size_t i = 0; i < a.size(); ++i)
            worst = std::fmax(worst, std::abs(a[i] - b[i]));
        check(worst < 1.0e-6, "a rounded rate renders like the built rate");
    }

    for (const auto fs : { 88200.0, 50000.0, 1.0e6 })
    {
        bqt::TubeModel m;
        m.useTables(&tables);
        auto bounded = true;
        for (auto y : run(m, fs))
            bounded = bounded && std::isfinite(y) && std::abs(y) < 8.0;
        check(bounded, "a rate mismatch with shared tables stays finite and bounded");
    }

    bqt::TubeRateTables unbuilt;
    bqt::TubeModel waiting;
    waiting.useTables(&unbuilt);
    check(run(waiting, 96000.0) == x, "before the shared tables are built the model passes the signal through");

    check(bqt::TubeModel::ownTableBuilds.load() == builds, "a model with shared tables never builds its own table");
    bqt::TubeModel own;
    own.prepare(96000.0);
    check(bqt::TubeModel::ownTableBuilds.load() == builds + 1, "a model without shared tables builds its own (counted)");
}
} // namespace

int main(int argc, char** argv)
{
    // usage: BqstTubeTests <tube_fixture.bin> [reference vectors folder] [--runtime <runtime voicing file>]
    std::vector<std::string> args;
    std::string runtimePath;
    for (int i = 1; i < argc; ++i)
    {
        if (std::string(argv[i]) == "--runtime" && i + 1 < argc)
            runtimePath = argv[++i];
        else
            args.emplace_back(argv[i]);
    }
    if (args.empty())
    {
        std::printf("usage: BqstTubeTests <tube_fixture.bin> [reference vectors folder] [--runtime <file>]\n");
        return 2;
    }
    fixtureMatches(args[0].c_str());
    vectorsMatch(args.size() >= 2 ? args[1] : "");
    if (! runtimePath.empty())
        runtimeDataMatchesCompiled(runtimePath, args[0].c_str(), args.size() >= 2 ? args[1] : "");
    compensationSlew();
    nonFiniteInputRecovers();
    knobZeroIsExactBypass();
    fadeIsContinuousFromZero();
    boundedAtEveryRate();
    sampleRateIndependent();
    stateDecaysToSilence();
    sharedTablesMatchOwnTables();
    sharedTablesNeverBuild();
    guidedBisectionsAreExact();
    heldAutoGainIsTheTableValue();
    autoGainStepsAreSmall();
    driveJumpsHaveNoControlRateCorners();
    heldKnobIsUnchangedByTheGlide();
    resetForgetsTheHistory();
    driveTrajectoriesStayClean();
    if (failures == 0)
        std::printf("All Tube model tests passed.\n");
    return failures == 0 ? 0 : 1;
}

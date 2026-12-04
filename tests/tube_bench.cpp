// Tube benchmark tool (not a CTest).
//   BqstTubeBench [out.md]: CPU per instance, whole processor (Drive 0, Tube, Cream, Grit) and the model alone, at
//     44.1 / 48 kHz and every oversampling factor.
//   BqstTubeBench --trajectory clip.f64 [out.md]: Drive moves through the whole processor on a mono float64 clip at
//     44.1 kHz (the reference's trajectory protocol: peak during and after the move, sub-20 Hz, 50 ms short-term level
//     and sag against the Drive held), oversampling Off and 8x.
//     Exit 1 if a move breaks a release limit (run it
//     on the reference drum and mix clips, as the model checkout's evidence tool does with its limits part).
//   BqstTubeBench --silence [out.md]: Drive moves with silence in; exit 1 if any output reaches -80 dBFS.
#include "../src/PluginProcessor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace
{
using Clock = std::chrono::steady_clock;
constexpr double seconds = 3.0; // of audio per measurement (best of `repeats`)
constexpr int repeats = 3;
constexpr int block = 512;

void setParam(BqtAudioProcessor& p, const char* id, float plain)
{
    auto* parameter = p.state().getParameter(id);
    parameter->setValueNotifyingHost(parameter->convertTo0to1(plain));
}

volatile double sink = 0.0;

// Drive (dB) at time t of the sweeping case: a 1 Hz triangle over the heavy range, 9..18 dB.
double sweepKnob(double t)
{
    const auto u = t - std::floor(t);
    return 9.0 + 9.0 * (u < 0.5 ? 2.0 * u : 2.0 - 2.0 * u);
}

// Seconds of CPU per second of audio for `channels` models at host rate x factor; sweep = Drive moving.
double modelLoad(double host, int factor, int channels, bool sweep)
{
    const auto rate = host * factor;
    const auto n = static_cast<size_t>(rate * seconds);
    std::vector<double> x(4096);
    juce::Random random(7);
    for (auto& s : x)
        s = 0.3 * (random.nextDouble() * 2.0 - 1.0);
    std::vector<bqt::TubeModel> models(static_cast<size_t>(channels));
    for (auto& m : models)
    {
        m.prepare(rate);
        m.reset();
        m.setKnob(12.0);
    }
    double acc = 0.0;
    const auto start = Clock::now();
    for (size_t i = 0; i < n; ++i)
    {
        // knob refreshed at the processor's Tube control rate (every 16 host samples), as in the plugin: the controls
        // move per sample across the block to the next block's knob
        const auto interval = static_cast<size_t>(16 * factor);
        if (i % interval == 0)
            for (auto& m : models)
                m.setKnob(sweep ? sweepKnob(static_cast<double>(i + interval) / rate) : 12.0, static_cast<int>(interval));
        for (auto& m : models)
            acc += m.process(x[i & 4095]);
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    sink = sink + acc;
    return elapsed / seconds;
}

enum class Kind
{
    drive0, // Tube selected at Drive 0: EQ, oversampler and the rest of the chain, no saturation kernel
    tube,
    cream,
    grit
};

double pluginLoad(double host, int osIndex, Kind kind, bool sweep)
{
    BqtAudioProcessor processor;
    const auto drive = kind == Kind::drive0 ? 0.0f : 12.0f;
    setParam(processor, "aDrive", drive);
    setParam(processor, "bDrive", drive);
    setParam(processor, "satTube", kind == Kind::tube || kind == Kind::drive0 ? 1.0f : 0.0f);
    setParam(processor, "aSatType", kind == Kind::grit ? 1.0f : 0.0f);
    setParam(processor, "bSatType", kind == Kind::grit ? 1.0f : 0.0f);
    setParam(processor, "osRealtime", static_cast<float>(osIndex));
    processor.setPlayConfigDetails(2, 2, host, block);
    processor.prepareToPlay(host, block);
    juce::AudioBuffer<float> buffer(2, block);
    juce::MidiBuffer midi;
    juce::Random random(3);
    const auto blocks = static_cast<int>(host * seconds) / block;
    double busy = 0.0;
    for (int b = 0; b < blocks; ++b)
    {
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < block; ++i)
                buffer.setSample(c, i, 0.3f * (random.nextFloat() * 2.0f - 1.0f));
        if (sweep)
        {
            const auto k = static_cast<float>(sweepKnob(static_cast<double>(b * block) / host));
            setParam(processor, "aDrive", k);
            setParam(processor, "bDrive", k);
        }
        const auto start = Clock::now();
        processor.processBlock(buffer, midi);
        busy += std::chrono::duration<double>(Clock::now() - start).count();
    }
    return busy / (static_cast<double>(blocks * block) / host);
}

// --- Drive moves through the whole plugin (Tube, autogain on, mono signal in both channels) ----------------------
// The reference's Drive-move protocol, run on the plugin itself: host blocks of 64, the move starts at
// the first host block from 1 s; a jump is one new host target (the processor's 20 ms linear Drive smoothing
// applies), a stepped move sets a new target every host block (64 samples), each restarting the smoothing.
struct Move
{
    float from, to;
    double seconds; // 0 = jump
};

constexpr int trajectoryHostBlock = 64;

size_t moveStart(double host)
{
    const auto b = static_cast<size_t>(trajectoryHostBlock);
    return (static_cast<size_t>(host) + b - 1) / b * b;
}

// Channel 0 of the plugin output for x (mono, both channels) with Drive moved as `m`.
std::vector<double> renderMove(const std::vector<double>& x, double host, int osIndex, const Move& m)
{
    BqtAudioProcessor processor;
    setParam(processor, "satTube", 1.0f);
    setParam(processor, "aDrive", m.from);
    setParam(processor, "bDrive", m.from);
    setParam(processor, "osRealtime", static_cast<float>(osIndex));
    processor.setPlayConfigDetails(2, 2, host, trajectoryHostBlock);
    processor.prepareToPlay(host, trajectoryHostBlock);
    juce::AudioBuffer<float> buffer(2, trajectoryHostBlock);
    juce::MidiBuffer midi;
    const auto moveAt = moveStart(host);
    std::vector<double> y;
    y.reserve(x.size());
    for (size_t at = 0; at + trajectoryHostBlock <= x.size(); at += trajectoryHostBlock)
    {
        if (at >= moveAt)
        {
            const auto u = m.seconds <= 0.0 ? 1.0 : std::min(static_cast<double>(at - moveAt) / (m.seconds * host), 1.0);
            const auto d = static_cast<float>(m.from + (m.to - m.from) * u);
            setParam(processor, "aDrive", d);
            setParam(processor, "bDrive", d);
        }
        for (int i = 0; i < trajectoryHostBlock; ++i)
        {
            buffer.setSample(0, i, static_cast<float>(x[at + static_cast<size_t>(i)]));
            buffer.setSample(1, i, static_cast<float>(x[at + static_cast<size_t>(i)]));
        }
        processor.processBlock(buffer, midi);
        for (int i = 0; i < trajectoryHostBlock; ++i)
            y.push_back(static_cast<double>(buffer.getSample(0, i)));
    }
    return y;
}

// 50 ms RMS envelope in dB, centred (numpy convolve "same" with a 2205-point box at 44.1 kHz).
std::vector<double> envelopeDb(const std::vector<double>& y, size_t n)
{
    std::vector<double> prefix(y.size() + 1, 0.0);
    for (size_t i = 0; i < y.size(); ++i)
        prefix[i + 1] = prefix[i] + y[i] * y[i];
    std::vector<double> e(y.size());
    const auto left = (n - 1) / 2;
    for (size_t i = 0; i < y.size(); ++i)
    {
        const auto lo = i >= left ? i - left : 0;
        const auto hi = std::min(y.size(), i + left + 1);
        e[i] = 10.0 * std::log10((prefix[hi] - prefix[lo]) / static_cast<double>(n) + 1.0e-20);
    }
    return e;
}

// 4th-order Butterworth low-pass at 20 Hz (two bilinear biquads), as scipy butter(4, 20) + lfilter.
std::vector<double> lowpass20(const std::vector<double>& y, double fs)
{
    std::vector<double> out(y);
    const auto k = std::tan(juce::MathConstants<double>::pi * 20.0 / fs);
    for (auto q : { 0.54119610014619698, 1.3065629648763766 })
    {
        const auto norm = 1.0 / (1.0 + k / q + k * k);
        const double b0 = k * k * norm, b1 = 2.0 * b0, b2 = b0, a1 = 2.0 * (k * k - 1.0) * norm,
                     a2 = (1.0 - k / q + k * k) * norm;
        double z1 = 0.0, z2 = 0.0;
        for (auto& v : out)
        {
            const auto in = v;
            const auto o = b0 * in + z1;
            z1 = b1 * in - a1 * o + z2;
            z2 = b2 * in - a2 * o;
            v = o;
        }
    }
    return out;
}

struct MoveMetrics
{
    double peakMoveDb, peakDb, lfTargetDb, overDb, overMs, sagDb, sagMs, lfDb, overQuietDb;
};

// tube.fast.trajectory.measure: y moved, ya / yb held at the start / target Drive from the start.
MoveMetrics measure(const std::vector<double>& y, const std::vector<double>& ya, const std::vector<double>& yb, double fs,
                    size_t moveAt, double seconds)
{
    const auto n = std::min({ y.size(), ya.size(), yb.size() });
    const auto win = static_cast<size_t>(0.05 * fs);
    const auto e = envelopeDb(y, win), ea = envelopeDb(ya, win), eb = envelopeDb(yb, win);
    const auto s0 = moveAt - static_cast<size_t>(0.05 * fs), s1 = n - static_cast<size_t>(0.1 * fs);
    auto top = -1.0e30;
    for (size_t i = s0; i < s1; ++i)
        top = std::max(top, std::max(ea[i], eb[i]));
    MoveMetrics r { 0.0, 0.0, 0.0, -1.0e30, 0.0, 1.0e30, 0.0, 0.0, 0.0 };
    size_t over = 0, sag = 0;
    for (size_t i = s0; i < s1; ++i)
    {
        const auto hi = std::max(ea[i], eb[i]), lo = std::min(ea[i], eb[i]);
        if (! (hi > top - 20.0)) // quiet gaps (held level more than 20 dB below its peak): their own limit
        {
            r.overQuietDb = std::max(r.overQuietDb, e[i] - hi);
            continue;
        }
        r.overDb = std::max(r.overDb, e[i] - hi);
        over += e[i] - hi > 1.0 ? 1 : 0;
        r.sagDb = std::min(r.sagDb, e[i] - lo);
        sag += e[i] - lo < -1.0 ? 1 : 0;
    }
    r.overMs = 1000.0 * static_cast<double>(over) / fs;
    r.sagMs = 1000.0 * static_cast<double>(sag) / fs;
    const auto end = moveAt + static_cast<size_t>((seconds + 0.02) * fs);
    const auto lp = lowpass20(y, fs), lpa = lowpass20(ya, fs), lpb = lowpass20(yb, fs);
    const auto energy = [&](const std::vector<double>& v, size_t from, size_t to)
    {
        double s = 0.0;
        for (size_t i = from; i < to; ++i)
            s += v[i] * v[i];
        return s / static_cast<double>(to - from);
    };
    double peakMove = 0.0, peakHeld = 0.0;
    for (size_t i = moveAt; i < end; ++i)
    {
        peakMove = std::max(peakMove, std::abs(y[i]));
        peakHeld = std::max({ peakHeld, std::abs(ya[i]), std::abs(yb[i]) });
    }
    r.peakMoveDb = 20.0 * std::log10(peakMove / peakHeld);
    double peak = 0.0, peakB = 0.0;
    for (size_t i = end; i < n; ++i)
    {
        peak = std::max(peak, std::abs(y[i]));
        peakB = std::max(peakB, std::abs(yb[i]));
    }
    r.peakDb = 20.0 * std::log10(peak / peakB);
    r.lfTargetDb = 10.0 * std::log10(energy(lp, end, n) / energy(lpb, end, n));
    const auto late = end + static_cast<size_t>(0.2 * fs);
    r.lfDb = 10.0 * std::log10(energy(lp, late, s1) / std::max(energy(lpa, late, s1), energy(lpb, late, s1)));
    return r;
}

std::vector<double> readClip(const char* path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (! in.good())
        return {};
    const auto bytes = static_cast<size_t>(in.tellg());
    std::vector<double> clip(bytes / sizeof(double));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(clip.data()), static_cast<std::streamsize>(clip.size() * sizeof(double)));
    return clip;
}

void writeReport(const std::string& md, const char* outPath)
{
    if (outPath != nullptr)
        if (auto* f = std::fopen(outPath, "w"))
        {
            std::fputs(md.c_str(), f);
            std::fclose(f);
        }
}

std::string moveLabel(const Move& m)
{
    char buf[96];
    if (m.seconds <= 0.0)
        std::snprintf(buf, sizeof buf, "%g->%g jump", static_cast<double>(m.from), static_cast<double>(m.to));
    else
        std::snprintf(buf, sizeof buf, "%g->%g stairs %d ms", static_cast<double>(m.from), static_cast<double>(m.to),
                      static_cast<int>(std::lround(m.seconds * 1000.0)));
    return buf;
}

int trajectoryReport(const char* clipPath, const char* outPath)
{
    const auto x = readClip(clipPath);
    if (x.empty())
        return 2;
    std::string md;
    auto line = [&](const std::string& s)
    {
        std::printf("%s\n", s.c_str());
        std::fflush(stdout);
        md += s + "\n";
    };
    const auto host = 44100.0;
    char buf[640];
    line("# bloom Drive moves through the whole plugin");
    line("");
    line(std::string("Clip: ") + juce::File(clipPath).getFileName().toStdString()
         + " (4 s, mono in both channels, -6 dBFS peak), 44.1 kHz, autogain on (compensation rise slew), Mix 100 %,");
    line("host blocks of 64; the move starts at the first host block from 1 s. Jump = one new host target (the");
    line("processor's 20 ms Drive smoothing applies); stairs = a new host target every 64 samples over the time");
    line("given. Metrics as the reference's Drive-move protocol, against renders with the Drive held from the start:");
    line("- peak during: sample peak from the move's start to 20 ms after its end, vs the louder held end;");
    line("- peak after: sample peak from 20 ms after the move to the end, vs the target held;");
    line("- sub-20 Hz vs held: energy below 20 Hz (4th-order Butterworth) over the same span, vs the target held;");
    line("- sub-20 Hz after 200 ms: from 200 ms after that, vs the larger of the two held ends;");
    line("- short-term: largest excess of the 50 ms RMS level over the louder held end where that is within 20 dB of");
    line("  its peak (ms above 1 dB); sag: largest shortfall below the quieter held end (ms below -1 dB);");
    line("- quiet gap: the same excess where the held level is more than 20 dB below its peak.");
    line("release limits (exit 1 on a failure): peak during and after <= +1 dB, both sub-20 Hz columns");
    line("<= +3 dB, short-term <= +1 dB with 0 ms above 1 dB, sag >= -2 dB, quiet gap <= +3 dB.");
    line("");
    line("| OS | move | peak during dB | peak after dB | sub-20 Hz vs held dB | sub-20 Hz after 200 ms dB | short-term dB (ms > 1 dB) | sag dB (ms < -1 dB) | quiet gap dB | limits |");
    line("|---|---|---|---|---|---|---|---|---|---|");
    // the reference protocol's moves (incl. knob 0.7-0.8, 0.8-0.9, 0.9-1, 0.75-1, 0.3-0.6) x a jump and
    // stairs over 10 / 50 / 200 ms
    std::vector<Move> moves;
    for (auto ft : { std::pair<float, float> { 0.0f, 18.0f }, { 0.2f, 18.0f }, { 2.0f, 18.0f }, { 18.0f, 2.0f },
                     { 12.6f, 14.4f }, { 14.4f, 16.2f }, { 16.2f, 18.0f }, { 13.5f, 18.0f }, { 5.4f, 10.8f } })
        for (auto s : { 0.0, 0.01, 0.05, 0.2 })
            moves.push_back({ ft.first, ft.second, s });
    int failures = 0;
    MoveMetrics worst { -1.0e30, -1.0e30, -1.0e30, -1.0e30, 0.0, 1.0e30, 0.0, -1.0e30, -1.0e30 };
    const auto moveAt = moveStart(host);
    for (int osIndex : { 0, 3 })
        for (const auto& m : moves)
        {
            // 8x: the reference's 8x cases (0.2 -> 18 dB, jump and stairs over 10 ms) and the downward jump
            const auto at8x = (std::equal_to<float> {}(m.from, 0.2f) && m.seconds < 0.015)
                           || (std::equal_to<float> {}(m.from, 18.0f) && m.seconds <= 0.0);
            if (osIndex == 3 && ! at8x)
                continue;
            const auto y = renderMove(x, host, osIndex, m);
            const auto ya = renderMove(x, host, osIndex, { m.from, m.from, 0.0 });
            const auto yb = renderMove(x, host, osIndex, { m.to, m.to, 0.0 });
            const auto r = measure(y, ya, yb, host, moveAt, m.seconds);
            // release limits. Measured, whole plugin, reference mix / drum clip (worst over every move,
            // 1x and 8x): peak during +0.62 / +0.27 dB (<= 1), after +0.04 / +0.00 dB (<= 1); sub-20 Hz vs held
            // +0.14 / +0.06 dB, after 200 ms +0.01 / +0.01 dB (<= 3); short-term +0.58 / +0.94 dB, 0 ms above 1 dB
            // (<= 1, 0 ms); sag -1.72 / -0.17 dB (>= -2); quiet gap +0.00 / +0.01 dB (<= 3).
            const auto pass = r.peakMoveDb <= 1.0 && r.peakDb <= 1.0 && r.lfTargetDb <= 3.0 && r.lfDb <= 3.0
                           && r.overDb <= 1.0 && r.overMs <= 0.0 && r.sagDb >= -2.0 && r.overQuietDb <= 3.0;
            failures += pass ? 0 : 1;
            worst = { std::max(worst.peakMoveDb, r.peakMoveDb), std::max(worst.peakDb, r.peakDb),
                      std::max(worst.lfTargetDb, r.lfTargetDb), std::max(worst.overDb, r.overDb),
                      std::max(worst.overMs, r.overMs), std::min(worst.sagDb, r.sagDb), 0.0,
                      std::max(worst.lfDb, r.lfDb), std::max(worst.overQuietDb, r.overQuietDb) };
            std::snprintf(buf, sizeof buf,
                          "| %s | %s | %+.2f | %+.2f | %+.1f | %+.1f | %+.2f (%.0f) | %+.2f (%.0f) | %+.2f | %s |",
                          osIndex == 0 ? "1x" : "8x", moveLabel(m).c_str(), r.peakMoveDb, r.peakDb, r.lfTargetDb, r.lfDb,
                          r.overDb, r.overMs, r.sagDb, r.sagMs, r.overQuietDb, pass ? "pass" : "FAIL");
            line(buf);
        }
    line("");
    std::snprintf(buf, sizeof buf,
                  "worst: peak during %+.2f, after %+.2f dB; sub-20 Hz %+.2f / %+.2f dB; short-term %+.2f dB (%.0f ms > 1 dB); "
                  "sag %+.2f dB; quiet gap %+.2f dB; %d move(s) outside the release limits",
                  worst.peakMoveDb, worst.peakDb, worst.lfTargetDb, worst.lfDb, worst.overDb, worst.overMs, worst.sagDb,
                  worst.overQuietDb, failures);
    line(buf);
    writeReport(md, outPath);
    return failures == 0 ? 0 : 1;
}

// Silence in, Drive moved: the plugin output must stay below -80 dBFS.
int silenceReport(const char* outPath)
{
    std::string md;
    auto line = [&](const std::string& s)
    {
        std::printf("%s\n", s.c_str());
        std::fflush(stdout);
        md += s + "\n";
    };
    const auto host = 44100.0;
    const std::vector<double> silence(static_cast<size_t>(host * 3.5), 0.0);
    std::vector<Move> moves;
    for (auto ft : { std::pair<float, float> { 0.0f, 18.0f }, { 18.0f, 0.0f }, { 0.2f, 18.0f }, { 2.0f, 18.0f },
                     { 18.0f, 2.0f }, { 0.0f, 1.8f }, { 1.8f, 0.0f }, { 6.8f, 12.0f }, { 12.0f, 6.8f } })
        for (auto s : { 0.0, 0.01, 0.2, 2.0 })
            moves.push_back({ ft.first, ft.second, s });
    line("# bloom Drive moves in silence, whole plugin");
    line("");
    line("Silence in (3.5 s), 44.1 kHz, autogain on, Mix 100 %, host blocks of 64, move from 1 s (jump or stairs over");
    line("10 ms / 200 ms / 2 s). Peak of the output over the whole render, dBFS. Criterion: below -80 dBFS.");
    line("");
    line("| OS | worst peak dBFS | worst move | moves above -80 dBFS |");
    line("|---|---|---|---|");
    char buf[256];
    auto worstAll = 0.0;
    for (int osIndex : { 0, 3 })
    {
        auto worst = 0.0;
        std::string worstMove = "-";
        int bad = 0;
        for (const auto& m : moves)
        {
            auto peak = 0.0;
            for (auto s : renderMove(silence, host, osIndex, m))
                peak = std::max(peak, std::isfinite(s) ? std::abs(s) : INFINITY);
            if (peak > worst)
            {
                worst = peak;
                worstMove = moveLabel(m);
            }
            bad += peak >= 1.0e-4 ? 1 : 0;
        }
        worstAll = std::max(worstAll, worst);
        std::snprintf(buf, sizeof buf, "| %s | %.1f | %s | %d / %zu |", osIndex == 0 ? "1x" : "8x",
                      20.0 * std::log10(std::max(worst, 1.0e-30)), worstMove.c_str(), bad, moves.size());
        line(buf);
    }
    writeReport(md, outPath);
    return worstAll < 1.0e-4 ? 0 : 1;
}
} // namespace

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juce;
    if (argc > 2 && std::string(argv[1]) == "--trajectory")
        return trajectoryReport(argv[2], argc > 3 ? argv[3] : nullptr);
    if (argc > 1 && std::string(argv[1]) == "--silence")
        return silenceReport(argc > 2 ? argv[2] : nullptr);
    std::string md;
    auto line = [&](const std::string& s)
    {
        std::printf("%s\n", s.c_str());
        md += s + "\n";
    };
    char buf[640];
    const auto best = [](auto&& f)
    {
        auto b = f();
        for (int r = 1; r < repeats; ++r)
            b = std::min(b, f());
        return b;
    };
    line("# bloom (Tube) CPU, one plugin instance");
    line("");
    line("Release build, this machine, one thread, best of 3 runs of 3 s. Load = CPU seconds per second of audio");
    line("(100 % = one core). Whole plugin: processBlock, block 512, stereo, Drive 12 dB on both sides, EQ flat,");
    line("autogain on. Drive 0 = bloom selected at Drive 0 (the saturation kernel is skipped; EQ, oversampler and");
    line("the rest still run), so bloom minus Drive 0 is the kernel's share. Sweeping: Drive moving continuously");
    line("through the heavy range (1 Hz triangle 9..18 dB), so every control block (16 host samples) recomputes the");
    line("knob controls, the heavy-end bias and the operating-point move (worst case). Model alone: one channel,");
    line("ns per processed (oversampled) sample. Cream and Grit: the whole plugin with that type, steady and sweeping");
    line("(the same triangle), the sweep moving their controls per sample across every control block.");
    line("");
    line("| host | OS | Drive 0 | bloom steady | bloom sweeping | kernel share (steady) | Cream steady / sweeping | Grit steady / sweeping | model ns/sample steady / sweeping |");
    line("|---|---|---|---|---|---|---|---|---|");
    for (auto host : { 44100.0, 48000.0 })
        for (int osIndex = 0; osIndex < 4; ++osIndex)
        {
            const auto factor = 1 << osIndex;
            const auto one = best([&] { return modelLoad(host, factor, 1, false); });
            const auto oneSweep = best([&] { return modelLoad(host, factor, 1, true); });
            const auto ns = [&](double load) { return load / (host * factor) * 1.0e9; };
            const auto zero = best([&] { return pluginLoad(host, osIndex, Kind::drive0, false); });
            const auto bloom = best([&] { return pluginLoad(host, osIndex, Kind::tube, false); });
            const auto bloomSweep = best([&] { return pluginLoad(host, osIndex, Kind::tube, true); });
            const auto cream = best([&] { return pluginLoad(host, osIndex, Kind::cream, false); });
            const auto creamSweep = best([&] { return pluginLoad(host, osIndex, Kind::cream, true); });
            const auto grit = best([&] { return pluginLoad(host, osIndex, Kind::grit, false); });
            const auto gritSweep = best([&] { return pluginLoad(host, osIndex, Kind::grit, true); });
            std::snprintf(buf, sizeof(buf),
                          "| %.1f kHz | %s | %.2f %% | %.2f %% | %.2f %% | %.2f %% | %.2f / %.2f %% | %.2f / %.2f %% | %.0f / %.0f |",
                          host / 1000.0, osIndex == 0 ? "Off" : (std::to_string(factor) + "x").c_str(), 100.0 * zero,
                          100.0 * bloom, 100.0 * bloomSweep, 100.0 * (bloom - zero), 100.0 * cream, 100.0 * creamSweep, 100.0 * grit, 100.0 * gritSweep,
                          ns(one), ns(oneSweep));
            line(buf);
        }
    if (argc > 1)
    {
        if (auto* f = std::fopen(argv[1], "w"))
        {
            std::fputs(md.c_str(), f);
            std::fclose(f);
        }
    }
    return 0;
}

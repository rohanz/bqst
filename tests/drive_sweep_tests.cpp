// Whole-plugin Drive sweep: across the whole Drive knob the output must move smoothly. A step in generated data (the
// knob->drive taper, a compensation table) shows up as a jump between neighbouring Drive settings in the level of the
// fundamental, the low harmonics or the loudness of a broadband signal, with Autogain on or off.
//
// Drive is a 0.1 dB-step parameter, so the sweep visits every Drive a host can set: 0..18 dB in 0.1 dB steps, at 48 kHz
// with 4x oversampling, Autogain off and on. At each setting the processor holds that Drive, settles (100 ms: the
// 20 ms Drive smoother, the compensation slew and the DC blockers), then measures over an exact number of cycles: a
// 1 kHz sine at 0.55 peak (fundamental, H2, H3 by single-bin DFT) and a fixed pink-noise signal at about -16 dBFS RMS
// (output RMS, standing in for music).
//
// Two checks per neighbouring pair of settings (i.e. per 0.1 dB of Drive):
// - step: the change itself. Output level (fundamental and noise RMS) may move at most maxLevelStepDb.
// - kink: the change minus the mean of its two neighbouring changes (a second difference). A smooth curve, however
//   steep, has a small kink; a jump in the data makes one change stand out from both neighbours. Bounded for the
//   output level (dB) and for H2 and H3 as linear amplitude relative to the fundamental (so a harmonic passing
//   through a null, a cusp in dB, stays small).
// The bounds come from bloom's smooth range (largest values away from the one jump the earlier data had, both
// Autogain settings): level step 0.217 dB (Drive 17.9, the steepest part of the top end), level kink 0.046 dB, H2 kink
// 0.0039 (its null near 13.9 dB), H3 kink 0.0009. Each bound is about 1.6x (step) to 2-3.5x (kinks) that.
// Measured on the release data over the whole knob (worst of Autogain off / on): level step fundamental 0.217 dB at
// 17.9, noise 0.142 dB at 6.6; level kink 0.037 dB at 17.8 (fundamental), 0.026 dB at 6.2 (noise); H2 kink 0.0034 at
// 13.9; H3 kink 0.0008 at 13.8. bloom is asserted. Set BQST_DRIVE_SWEEP_ALL=1 to also sweep Cream and Grit (printed for information only),
// and BQST_DRIVE_SWEEP_DUMP=<file.csv> to write every measured point.
//
// Linked into BqstChainTests and called from its main().

#include "../src/PluginProcessor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <utility>
#include <vector>

int runDriveSweepTests();

namespace
{
int sweepFailures = 0;

constexpr double rate = 48000.0;
constexpr int block = 256;
constexpr double toneHz = 1000.0;
constexpr float toneAmplitude = 0.55f;
constexpr int settleSamples = 4800;   // 100 ms
constexpr int measureSamples = 2400;  // 50 ms = exactly 50 cycles of 1 kHz at 48 kHz
constexpr double floorDb = -120.0;

// Bounds per 0.1 dB of Drive (see the top of the file for where they come from).
constexpr double maxLevelStepDb = 0.35;
constexpr double maxLevelKinkDb = 0.15;
constexpr double maxH2Kink = 0.008; // linear, relative to the fundamental
constexpr double maxH3Kink = 0.003;

struct Point
{
    double drive = 0.0;
    double fundamentalDb = 0.0, h2Db = 0.0, h3Db = 0.0, noiseDb = 0.0;
};

void setParam(BqtAudioProcessor& p, const juce::String& id, float plain)
{
    auto* parameter = p.state().getParameter(id);
    parameter->setValueNotifyingHost(parameter->convertTo0to1(plain));
}

double toDb(double amplitude) { return std::max(floorDb, 20.0 * std::log10(std::max(amplitude, 1.0e-30))); }

// Amplitude of `hz` in x (an exact number of cycles), by a single-bin DFT.
double binAmplitude(const std::vector<float>& x, size_t from, double hz)
{
    double re = 0.0, im = 0.0;
    const auto w = 2.0 * juce::MathConstants<double>::pi * hz / rate;
    for (auto i = from; i < x.size(); ++i)
    {
        const auto n = static_cast<double>(i - from);
        re += x[i] * std::cos(w * n);
        im -= x[i] * std::sin(w * n);
    }
    return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(x.size() - from);
}

double rmsDb(const std::vector<float>& x, size_t from)
{
    double sum = 0.0;
    for (auto i = from; i < x.size(); ++i)
        sum += static_cast<double>(x[i]) * x[i];
    return toDb(std::sqrt(sum / static_cast<double>(x.size() - from)));
}

// A processor holding one type and Autogain setting; Drive is moved between measurements.
struct Rig
{
    std::unique_ptr<BqtAudioProcessor> p = std::make_unique<BqtAudioProcessor>();
    juce::AudioBuffer<float> buffer { 2, block };
    juce::MidiBuffer midi;

    Rig(int type, bool autoGain)
    {
        p->setPlayConfigDetails(2, 2, rate, block);
        setParam(*p, "aSatType", type == 1 ? 1.0f : 0.0f);
        setParam(*p, "bSatType", type == 1 ? 1.0f : 0.0f);
        setParam(*p, "satTube", type == 2 ? 1.0f : 0.0f);
        setParam(*p, "autoGain", autoGain ? 1.0f : 0.0f);
        setParam(*p, "osRealtime", 2.0f); // 4x
        p->prepareToPlay(rate, block);
    }

    // Runs `input` (mono, on both channels) and returns the left output.
    std::vector<float> run(const std::vector<float>& input)
    {
        std::vector<float> out;
        out.reserve(input.size());
        for (size_t done = 0; done < input.size(); done += block)
        {
            const auto count = static_cast<int>(std::min<size_t>(block, input.size() - done));
            buffer.setSize(2, count, false, false, true);
            for (int i = 0; i < count; ++i)
            {
                buffer.setSample(0, i, input[done + static_cast<size_t>(i)]);
                buffer.setSample(1, i, input[done + static_cast<size_t>(i)]);
            }
            p->processBlock(buffer, midi);
            for (int i = 0; i < count; ++i)
                out.push_back(buffer.getSample(0, i));
        }
        return out;
    }
};

std::vector<float> toneSignal()
{
    std::vector<float> x(settleSamples + measureSamples);
    for (size_t i = 0; i < x.size(); ++i)
        x[i] = toneAmplitude
               * static_cast<float>(std::sin(2.0 * juce::MathConstants<double>::pi * toneHz * static_cast<double>(i) / rate));
    return x;
}

// Pink-ish noise (Paul Kellet's filter on fixed-seed white noise), scaled to about -16 dBFS RMS.
std::vector<float> noiseSignal()
{
    std::mt19937 rng(1234);
    std::uniform_real_distribution<float> white(-1.0f, 1.0f);
    std::vector<float> x(settleSamples + measureSamples);
    float b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
    double sum = 0.0;
    for (auto& v : x)
    {
        const auto w = white(rng);
        b0 = 0.99886f * b0 + w * 0.0555179f;
        b1 = 0.99332f * b1 + w * 0.0750759f;
        b2 = 0.96900f * b2 + w * 0.1538520f;
        b3 = 0.86650f * b3 + w * 0.3104856f;
        b4 = 0.55000f * b4 + w * 0.5329522f;
        b5 = -0.7616f * b5 - w * 0.0168980f;
        v = b0 + b1 + b2 + b3 + b4 + b5 + b6 + w * 0.5362f;
        b6 = w * 0.115926f;
        sum += static_cast<double>(v) * v;
    }
    const auto gain = static_cast<float>(std::pow(10.0, -16.0 / 20.0) / std::sqrt(sum / static_cast<double>(x.size())));
    for (auto& v : x)
        v *= gain;
    return x;
}

std::vector<Point> sweep(int type, bool autoGain)
{
    static const auto tone = toneSignal();
    static const auto noise = noiseSignal();
    Rig toneRig(type, autoGain), noiseRig(type, autoGain);
    std::vector<Point> points;
    for (int step = 0; step <= 180; ++step) // every Drive a host can set (0.1 dB steps)
    {
        const auto d = 0.1 * step;
        for (auto* rig : { &toneRig, &noiseRig })
        {
            setParam(*rig->p, "aDrive", static_cast<float>(d));
            setParam(*rig->p, "bDrive", static_cast<float>(d));
        }
        Point pt;
        pt.drive = d;
        const auto y = toneRig.run(tone);
        pt.fundamentalDb = toDb(binAmplitude(y, settleSamples, toneHz));
        pt.h2Db = toDb(binAmplitude(y, settleSamples, 2.0 * toneHz));
        pt.h3Db = toDb(binAmplitude(y, settleSamples, 3.0 * toneHz));
        pt.noiseDb = rmsDb(noiseRig.run(noise), settleSamples);
        points.push_back(pt);
    }
    return points;
}

// (lower Drive of the pair, |change|) for each neighbouring pair, and (Drive of the pair's start, kink) for each
// pair with neighbours on both sides.
using Series = std::vector<std::pair<double, double>>;

void stepsAndKinks(const std::vector<Point>& pts, const std::vector<double>& v, Series& steps, Series& kinks)
{
    std::vector<double> d;
    for (size_t i = 1; i < v.size(); ++i)
        d.push_back(v[i] - v[i - 1]);
    for (size_t i = 0; i < d.size(); ++i)
    {
        steps.emplace_back(pts[i].drive, std::abs(d[i]));
        if (i > 0 && i + 1 < d.size())
            kinks.emplace_back(pts[i].drive, std::abs(d[i] - 0.5 * (d[i - 1] + d[i + 1])));
    }
}

std::pair<double, double> worstOf(const Series& s)
{
    std::pair<double, double> w { 0.0, 0.0 };
    for (const auto& [at, value] : s)
        if (value > w.second)
            w = { at, value };
    return w;
}

const char* typeName(int type) { return type == 0 ? "Cream" : type == 1 ? "Grit" : "bloom"; }
} // namespace

int runDriveSweepTests()
{
    FILE* dump = nullptr;
    if (const char* path = std::getenv("BQST_DRIVE_SWEEP_DUMP"); path != nullptr && *path != 0)
        if ((dump = std::fopen(path, "w")) != nullptr)
            std::fprintf(dump, "type,autogain,drive,fundamental_db,h2_db,h3_db,noise_db\n");
    const auto all = std::getenv("BQST_DRIVE_SWEEP_ALL") != nullptr;
    const auto started = std::chrono::steady_clock::now();

    for (const auto type : { 2, 0, 1 })
    {
        if (type != 2 && ! all)
            continue;
        for (const auto autoGain : { false, true })
        {
            const auto pts = sweep(type, autoGain);
            if (dump != nullptr)
                for (const auto& p : pts)
                    std::fprintf(dump, "%s,%d,%.4f,%.4f,%.4f,%.4f,%.4f\n", typeName(type), autoGain ? 1 : 0, p.drive,
                                 p.fundamentalDb, p.h2Db, p.h3Db, p.noiseDb);

            std::vector<double> fundamental, noise, h2, h3;
            for (const auto& p : pts)
            {
                fundamental.push_back(p.fundamentalDb);
                noise.push_back(p.noiseDb);
                h2.push_back(std::pow(10.0, (p.h2Db - p.fundamentalDb) / 20.0));
                h3.push_back(std::pow(10.0, (p.h3Db - p.fundamentalDb) / 20.0));
            }
            Series fS, fK, nS, nK, h2S, h2K, h3S, h3K;
            stepsAndKinks(pts, fundamental, fS, fK);
            stepsAndKinks(pts, noise, nS, nK);
            stepsAndKinks(pts, h2, h2S, h2K);
            stepsAndKinks(pts, h3, h3S, h3K);
            const auto a = worstOf(fS), b = worstOf(nS), c = worstOf(fK), e = worstOf(nK), g = worstOf(h2K),
                       h = worstOf(h3K);
            std::printf("drive sweep %s, autogain %s, per 0.1 dB of Drive: level step fundamental %.3f dB at %.1f, "
                        "noise %.3f dB at %.1f; level kink fundamental %.3f dB at %.1f, noise %.3f dB at %.1f; "
                        "H2 kink %.4f at %.1f, H3 kink %.4f at %.1f\n",
                        typeName(type), autoGain ? "on" : "off", a.second, a.first, b.second, b.first, c.second,
                        c.first, e.second, e.first, g.second, g.first, h.second, h.first);
            if (type != 2)
                continue; // Cream and Grit: information only

            // Every pair over a bound, so a failure says where.
            const auto report = [&](const char* what, double bound, const Series& list)
            {
                for (const auto& [at, value] : list)
                    if (value > bound)
                    {
                        std::printf("FAIL: bloom drive sweep (autogain %s): %s %.4f at Drive %.1f -> %.1f dB "
                                    "(bound %.4f)\n",
                                    autoGain ? "on" : "off", what, value, at, at + 0.1, bound);
                        ++sweepFailures;
                    }
            };
            report("fundamental level step (dB)", maxLevelStepDb, fS);
            report("noise level step (dB)", maxLevelStepDb, nS);
            report("fundamental level kink (dB)", maxLevelKinkDb, fK);
            report("noise level kink (dB)", maxLevelKinkDb, nK);
            report("H2 kink (re fundamental)", maxH2Kink, h2K);
            report("H3 kink (re fundamental)", maxH3Kink, h3K);
        }
    }
    if (dump != nullptr)
        std::fclose(dump);
    std::printf("drive sweep took %.1f s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    return sweepFailures;
}

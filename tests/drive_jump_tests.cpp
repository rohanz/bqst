// Fast Drive moves through the whole plugin: a Drive jump (the host sets a new value at once; the processor's 20 ms
// Drive smoother ramps it) must be as smooth as a held Drive. A model that switches its knob-dependent values once per
// control block (16 host samples) leaves a corner in the output at every block start while the Drive ramps; the
// corners show up in the output's curvature (largest |second difference|).
//
// Signal: 110 Hz sine at 0.4 peak, Input +8 dB, Mix 100 %, 48 kHz in host blocks of 256, both channels alike. Each run
// holds the start Drive for about 0.5 s, jumps, and holds the end Drive. On the left output:
// - move: the largest curvature over the 100 ms from the jump (the 20 ms ramp, the settling after it and room for the
//   oversampling latency);
// - steady: the largest curvature with the Drive held (settled, 200 ms) at each Drive the move passes (0.5 dB grid and
//   both ends), the worst of them: the curvature the output has anyway at those settings.
// Every jump (18 -> 6, 6 -> 18, 18 -> 0, 0 -> 9 dB), Autogain off and on, oversampling off, 2x and 4x: move / steady at
// most the jump's bound.
//
// Bounds. 18 -> 6, 6 -> 18, 18 -> 0: 1.25. The waveform really does change shape during the move, so the move may
// pass the held figures a little without any corner; measured at most 1.13 (6 -> 18, Autogain off, 2x), the bound
// leaves room above that for toolchain differences. 0 -> 9: 6.0. That move runs through the taper's bridge (Drive
// 5.5-7.5 dB), where the internal drive moves up to about 10 dB per knob dB and the taper is piecewise linear: a 20 ms
// move crosses its slope changes within a few samples, and the output shows them (as it would with the controls
// recomputed every sample; BqstTubeTests checks that against the model directly), while the held settings along this
// path are almost clean (steady about 0.0003). Measured at most 5.23 (Autogain off, oversampling off).
// Before the per-sample control moves (1.4.0) bloom measured 3.9-15 on the first three jumps and 45-92 on 0 -> 9.
//
// Cream runs the same protocol for comparison and is printed, not asserted: it switches its controls and its
// compensation every 16 samples too and measures 0.9-85 here (largest on moves to and from Drive 0).
//
// Linked into BqstChainTests and called from its main().

#include "../src/PluginProcessor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <tuple>
#include <vector>

int runDriveJumpTests();

namespace
{
int jumpFailures = 0;

void check(bool condition, const char* what)
{
    if (! condition)
    {
        std::printf("FAIL: %s\n", what);
        ++jumpFailures;
    }
}

constexpr double rate = 48000.0;
constexpr int block = 256;
constexpr double toneHz = 110.0;
constexpr float toneAmplitude = 0.4f;
constexpr float inputDb = 8.0f;
constexpr int jumpAt = 94 * block;   // about 0.5 s, on a host block start
constexpr int total = 188 * block;   // about 1.0 s
constexpr int moveWindow = 4800;     // 100 ms from the jump
constexpr int steadyWindow = 9600;   // 200 ms

void setParam(BqtAudioProcessor& p, const juce::String& id, float plain)
{
    auto* parameter = p.state().getParameter(id);
    parameter->setValueNotifyingHost(parameter->convertTo0to1(plain));
}

struct Jump
{
    float from, to;
    double bound; // move / steady (see the top of the file)
};

constexpr Jump jumps[] { { 18.0f, 6.0f, 1.25 }, { 6.0f, 18.0f, 1.25 }, { 18.0f, 0.0f, 1.25 }, { 0.0f, 9.0f, 6.0 } };

enum Type
{
    cream,
    bloom
};

// os: 0 off, 1 2x, 2 4x. Holds `from` until jumpAt, then `to`; returns `length` samples of the left output.
std::vector<float> run(Type type, bool autoGain, int os, float from, float to, int length)
{
    auto p = std::make_unique<BqtAudioProcessor>();
    p->setPlayConfigDetails(2, 2, rate, block);
    setParam(*p, "aSatType", 0.0f);
    setParam(*p, "bSatType", 0.0f);
    setParam(*p, "satTube", type == bloom ? 1.0f : 0.0f);
    setParam(*p, "autoGain", autoGain ? 1.0f : 0.0f);
    setParam(*p, "osRealtime", static_cast<float>(os));
    setParam(*p, "inputTrim", inputDb);
    setParam(*p, "aDrive", from);
    setParam(*p, "bDrive", from);
    p->prepareToPlay(rate, block);

    std::vector<float> out;
    out.reserve(static_cast<size_t>(length));
    juce::AudioBuffer<float> buffer(2, block);
    juce::MidiBuffer midi;
    auto phase = 0.0;
    const auto increment = 2.0 * juce::MathConstants<double>::pi * toneHz / rate;
    for (int done = 0; done < length; done += block)
    {
        if (done == jumpAt)
        {
            setParam(*p, "aDrive", to);
            setParam(*p, "bDrive", to);
        }
        for (int i = 0; i < block; ++i)
        {
            const auto v = toneAmplitude * static_cast<float>(std::sin(phase));
            buffer.setSample(0, i, v);
            buffer.setSample(1, i, v);
            phase += increment;
        }
        p->processBlock(buffer, midi);
        for (int i = 0; i < block; ++i)
            out.push_back(buffer.getSample(0, i));
    }
    return out;
}

// Largest |second difference| centred on samples from..to-1.
double maxCurvature(const std::vector<float>& y, int from, int to)
{
    auto worst = 0.0;
    for (int i = std::max(from, 1); i < to && i + 1 < static_cast<int>(y.size()); ++i)
    {
        const auto d2 = static_cast<double>(y[static_cast<size_t>(i + 1)]) - 2.0 * static_cast<double>(y[static_cast<size_t>(i)])
                      + static_cast<double>(y[static_cast<size_t>(i - 1)]);
        worst = std::isfinite(d2) ? std::max(worst, std::abs(d2)) : INFINITY;
    }
    return worst;
}

// Curvature with the Drive held (settled), memoised: the moves share their settings.
double heldCurvature(Type type, bool autoGain, int os, float drive)
{
    static std::map<std::tuple<int, bool, int, float>, double> memo;
    const auto key = std::make_tuple(static_cast<int>(type), autoGain, os, drive);
    const auto found = memo.find(key);
    if (found != memo.end())
        return found->second;
    const auto value = maxCurvature(run(type, autoGain, os, drive, drive, jumpAt), jumpAt - steadyWindow, jumpAt);
    memo[key] = value;
    return value;
}

// The worst held curvature at any Drive the move passes (0.5 dB grid plus both ends).
double steadyAlong(Type type, bool autoGain, int os, const Jump& j)
{
    const auto lo = std::min(j.from, j.to), hi = std::max(j.from, j.to);
    auto worst = std::max(heldCurvature(type, autoGain, os, lo), heldCurvature(type, autoGain, os, hi));
    for (auto d = std::floor(lo * 2.0f) / 2.0f + 0.5f; d < hi; d += 0.5f)
        worst = std::max(worst, heldCurvature(type, autoGain, os, d));
    return worst;
}
} // namespace

int runDriveJumpTests()
{
    const char* osNames[] { "off", "2x", "4x" };
    double worst[2] {}; // per type: the largest move / steady over all runs
    for (const auto type : { bloom, cream })
        for (int os = 0; os < 3; ++os)
            for (const bool autoGain : { false, true })
                for (const auto& j : jumps)
                {
                    const auto steady = steadyAlong(type, autoGain, os, j);
                    const auto move = maxCurvature(run(type, autoGain, os, j.from, j.to, total), jumpAt, jumpAt + moveWindow);
                    const auto ratio = move / steady;
                    worst[type] = std::max(worst[type], ratio);
                    std::printf("drive jump %-5s os %-3s autogain %-3s %4.1f -> %4.1f dB: steady %.5f, move %.5f, "
                                "ratio %.2f%s\n",
                                type == bloom ? "bloom" : "cream", osNames[os], autoGain ? "on" : "off",
                                static_cast<double>(j.from), static_cast<double>(j.to), steady, move, ratio,
                                type == bloom ? "" : " (comparison, not asserted)");
                    if (type == bloom)
                        check(ratio <= j.bound, "bloom: a fast Drive move is as smooth as the held Drive settings it "
                                                "passes (within the jump's bound)");
                }
    std::printf("drive jumps: worst move / steady curvature bloom %.2f, cream %.2f\n", worst[bloom], worst[cream]);
    if (jumpFailures == 0)
        std::printf("Drive jump tests passed.\n");
    return jumpFailures;
}

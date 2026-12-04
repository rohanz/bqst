#pragma once

#include "../src/BqtMetering.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <vector>

inline const char* resumeLabel(bool bypassed)
{
    return bypassed ? "resumed callbacks continue the bypassed needle from where it was shown"
                    : "resumed callbacks continue the needle from where it was shown";
}

template <typename Check>
void testMetering(Check check)
{
    bqt::VuBallistics step;
    double peak = 0.0;
    for (int tick = 1; tick <= 2000; ++tick)
    {
        step.tick(1.0);
        peak = std::max(peak, step.position);
        if (tick == 300)
            check(std::abs(step.position - 0.99) < 1.0e-9, "VU reaches 99% at 300 ms");
    }
    check(peak > 1.01 && peak < 1.015, "VU overshoot is between 1 and 1.5 percent");
    for (int tick = 0; tick < 2000; ++tick)
        step.tick(0.0);
    check(std::abs(step.position) < 1.0e-8, "physical movement returns to rest");

    std::array<float, 2048> samples {};
    // Identical samples must give identical movement despite slow render scheduling.
    for (const bool offline : { false, true })
    {
        bqt::MeterCapture fast, slow;
        fast.prepare(48000.0, 0.001);
        slow.prepare(48000.0, 0.001);
        samples.fill(static_cast<float>(1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
        for (int i = 1; i <= 2000; ++i)
        {
            fast.beginCallback(i * 0.001, 0.001, offline);
            slow.beginCallback(i * 0.010, 0.001, offline);
            fast.push(samples.data(), 48, 48000.0, i * 0.001);
            slow.push(samples.data(), 48, 48000.0, i * 0.010);
            check(fast.level(i * 0.001) == slow.level(i * 0.010), "wall-clock gaps never alter sample-time movement");
        }
        check(std::abs(slow.level(20.009) - 1.0f) < 1.0e-6f, "stop grace covers actual callback spacing");
        if (offline)
            check(slow.level(100.0) == slow.level(20.0), "offline render never projects wall-clock silence");
        else
            check(slow.level(25.0) == 0.0f, "realtime stop still returns displayed needle to rest");
        slow.beginCallback(21.0, 0.5, offline);
        slow.push(samples.data(), 48, 48000.0, 21.0);
        check(slow.level(21.49) == slow.level(21.0), "oversized host block grace survives internal chunking");
    }

    for (const double rate : { 44100.0, 96000.0 })
    {
        float referenceStep = 0.0f, referenceSine = 0.0f;
        for (const int blockSize : { 32, 512, 2048 })
        {
            bqt::MeterCapture capture;
            capture.prepare(rate, blockSize / rate);
            // A full-wave rectified step of exactly one calibrated VU.
            samples.fill(static_cast<float>(-1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
            int offset = 0;
            float maximum = 0.0f;
            for (const double endTime : { 0.3, 1.0 })
            {
                const auto end = static_cast<int>(std::round(rate * endTime));
                while (offset < end)
                {
                    const auto size = std::min(blockSize, end - offset);
                    offset += size;
                    capture.push(samples.data(), size, rate, offset / rate);
                    maximum = std::max(maximum, capture.level(offset / rate));
                }
                if (endTime < 1.0)
                {
                    const auto reading = capture.level(endTime);
                    check(std::abs(reading - 0.99f) < 1.0e-6f, "rectified step reaches 99% at 300 ms at every rate and block size");
                    if (blockSize == 32) referenceStep = reading;
                    check(std::abs(reading - referenceStep) < 1.0e-7f, "step deflection is block-size independent");
                }
            }
            check(maximum > 1.01f && maximum < 1.015f, "captured step overshoot meets VU standard");
            const auto grace = std::max(0.002, blockSize / rate);
            const auto stopped = capture.level(1.0 + grace + 0.3);
            check(stopped > 0.009f && stopped < 0.011f, "stopped callbacks release by the same 300 ms movement");
            check(capture.level(5.1) == 0.0f, "stopped callbacks fall fully to rest");

            samples.fill(0.0f);
            for (int i = 0; i < static_cast<int>(rate * 2);)
            {
                const auto size = std::min(blockSize, static_cast<int>(rate * 2) - i);
                i += size;
                capture.push(samples.data(), size, rate, 1.0 + i / rate);
            }
            check(capture.level(3.0) < 1.0e-7f, "silent callbacks return the audio movement to rest");

            capture.prepare(rate, blockSize / rate);
            // A -18 dBFS RMS sine must still read exactly 0 VU, including the
            // original average-responding sine calibration (not RMS detection).
            const auto amplitude = std::sqrt(2.0) / bqt::MeterCapture::zeroVuGain;
            for (int i = 0; i < static_cast<int>(rate * 2);)
            {
                const auto size = std::min(blockSize, static_cast<int>(rate * 2) - i);
                for (int j = 0; j < size; ++j)
                    samples[static_cast<size_t>(j)] = static_cast<float>(amplitude * std::sin(
                        2.0 * 3.14159265358979323846 * 1000.0 * (i + j) / rate));
                i += size;
                capture.push(samples.data(), size, rate, i / rate);
            }
            const auto sine = capture.level(2.0);
            if (blockSize == 32) referenceSine = sine;
            check(std::abs(sine - referenceSine) < 1.0e-7f, "steady sine calibration is identical across block sizes");
            check(std::abs(sine - 1.0f) < 0.0005f, "-18 dBFS RMS sine reads 0 VU at every rate");
            // Processing-rate changes (including oversampling/bypass) must preserve
            // the physical state rather than throw the needle back to its stop.
            samples.fill(static_cast<float>(1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
            capture.push(samples.data(), 48, 48000.0, 2.001);
            check(std::abs(capture.level(2.001) - 1.0f) < 0.0005f,
                  "processing-rate change preserves physical deflection");
            capture.prepare(rate, blockSize / rate);
            check(capture.level(2.0) == 0.0f, "prepare clears movement and partial rectifier integral");
        }
    }
    // Bypass rest: resting pushes move the needle to the left stop with the same movement as
    // losing the signal, then hold it there exactly; releasing it rises like a needle from rest.
    {
        const double rate = 48000.0;
        const int block = 48; // 1 ms
        std::array<float, 48> loud {}, silent {};
        loud.fill(static_cast<float>(1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
        bqt::MeterCapture resting, silenced, fresh;
        for (auto* c : { &resting, &silenced, &fresh })
        {
            c->prepare(rate, block / rate);
            c->beginCallback(0.0, block / rate, true);
        }
        double t = 0.0;
        for (int i = 0; i < 1000; ++i) // 1 s at 0 VU
        {
            t += 0.001;
            resting.push(loud.data(), block, rate, t);
            silenced.push(loud.data(), block, rate, t);
        }
        check(resting.level(t) > 0.99f, "fed meter reads 0 VU before bypass");

        bool sameAsSilence = true, straightToStop = true;
        int restTick = -1;
        float previous = resting.level(t);
        for (int i = 0; i < 3000; ++i) // 3 s bypassed, loud signal still arriving
        {
            t += 0.001;
            resting.push(loud.data(), block, rate, t, true);
            silenced.push(silent.data(), block, rate, t);
            const auto r = resting.level(t);
            if (restTick < 0 && r == 0.0f && silenced.level(t) != 0.0f
                && std::abs(silenced.level(t)) < bqt::MeterCapture::restPosition)
                restTick = i;
            if (restTick < 0)
            {
                sameAsSilence = sameAsSilence && r == silenced.level(t);
                // May touch the stop at the 1.25% undershoot, never swing back up visibly.
                straightToStop = straightToStop && (r <= previous || r < 2.0e-4f);
            }
            else if (r != 0.0f)
            {
                check(false, "bypassed needle stays exactly at rest despite the signal");
                break;
            }
            previous = r;
        }
        check(sameAsSilence, "bypass fall uses exactly the movement of losing the signal");
        check(straightToStop, "bypass fall goes straight to the stop");
        check(restTick > 300 && restTick < 1500, "bypass fall reaches exact rest in about a second");

        // Release: from rest, the same movement as a fresh meter fed the same signal.
        bool sameAsFresh = true;
        for (int i = 0; i < 1000; ++i)
        {
            t += 0.001;
            resting.push(loud.data(), block, rate, t);
            fresh.push(loud.data(), block, rate, t);
            sameAsFresh = sameAsFresh && resting.level(t) == fresh.level(t);
        }
        check(sameAsFresh && resting.level(t) > 0.99f, "after bypass the needle rises from rest normally");

        // Rapid toggling mid-fall and mid-rise: never faster than the movement itself allows.
        float fastestStep = 0.0f, fastestToggledStep = 0.0f;
        {
            bqt::MeterCapture step;
            step.prepare(rate, block / rate);
            step.beginCallback(0.0, block / rate, true);
            float last = 0.0f;
            for (int i = 0; i < 2000; ++i)
            {
                step.push(i < 1000 ? loud.data() : silent.data(), block, rate, 0.001 * (i + 1));
                const auto r = step.level(0.001 * (i + 1));
                fastestStep = std::max(fastestStep, std::abs(r - last));
                last = r;
            }
        }
        float last = resting.level(t);
        for (int i = 0; i < 2000; ++i)
        {
            t += 0.001;
            const auto bypassed = (i / 37) % 2 == 0; // toggles every 37 ms
            resting.push(loud.data(), block, rate, t, bypassed);
            const auto r = resting.level(t);
            fastestToggledStep = std::max(fastestToggledStep, std::abs(r - last));
            last = r;
        }
        check(fastestToggledStep <= fastestStep * 1.0001f, "rapid bypass toggling moves no faster than a full step and release");
    }

    // Callbacks that stop and resume (the host stops processing), bypassed or not: the needle
    // carries on from where it was shown, released by the movement, and never jumps back.
    for (const bool bypassed : { false, true })
        for (const double pause : { 0.05, 0.3, 1.0, 5.0 })
        {
            const double rate = 48000.0;
            std::array<float, 48> loud {}, silent {};
            loud.fill(static_cast<float>(1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
            bqt::MeterCapture capture;
            capture.prepare(rate, 0.001);
            double t = 100.0;
            for (int i = 0; i < 1000; ++i)
            {
                t += 0.001;
                capture.beginCallback(t, 0.001, false);
                capture.push(loud.data(), 48, rate, t);
            }
            // A few bypassed callbacks start the fall, then the host stops calling.
            for (int i = 0; i < (bypassed ? 20 : 0); ++i)
            {
                t += 0.001;
                capture.beginCallback(t, 0.001, false);
                capture.push(loud.data(), 48, rate, t, true);
            }
            t += pause;
            const auto shown = capture.level(t);
            if (pause >= 5.0)
                check(shown == 0.0f, "a long stop releases the shown needle to rest");
            // A callback that pushes nothing, then a real one 1 ms later.
            capture.beginCallback(t, 0.0, false);
            capture.push(silent.data(), 0, rate, t);
            check(capture.level(t) == shown, "an empty callback after a stop leaves the shown needle where it was");
            t += 0.001;
            capture.beginCallback(t, 0.001, false);
            capture.push(bypassed ? loud.data() : silent.data(), 48, rate, t, bypassed);
            const auto resumed = capture.level(t);
            check(resumed <= shown + 1.0e-4f && resumed >= shown - 0.02f,
                  resumeLabel(bypassed));
        }
    // Realtime -> offline render: the first offline block never depends on wall time, however
    // long the pause before it.
    {
        const double rate = 48000.0;
        std::array<float, 48> loud {};
        loud.fill(static_cast<float>(1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
        float firstOffline[2] {};
        for (const double pause : { 0.0, 1.0 })
        {
            bqt::MeterCapture capture;
            capture.prepare(rate, 0.001);
            double t = 100.0;
            for (int i = 0; i < 1000; ++i)
            {
                t += 0.001;
                capture.beginCallback(t, 0.001, false);
                capture.push(loud.data(), 48, rate, t);
            }
            t += 0.001 + pause;
            capture.beginCallback(t, 0.001, true);
            capture.push(loud.data(), 48, rate, t);
            firstOffline[pause > 0.0 ? 1 : 0] = capture.level(t);
        }
        check(firstOffline[0] == firstOffline[1] && firstOffline[0] > 0.99f,
              "offline render after a realtime pause is independent of wall time");
    }

    // A stop, one resumed block, then another stop: the stop grace comes from the callback
    // spacing (here unknown again), never from the length of the first stop.
    {
        const double rate = 48000.0;
        std::array<float, 48> loud {};
        loud.fill(static_cast<float>(1.0 / (bqt::MeterCapture::sineCalibration * bqt::MeterCapture::zeroVuGain)));
        bqt::MeterCapture capture;
        capture.prepare(rate, 0.001);
        double t = 100.0;
        for (int i = 0; i < 1000; ++i)
        {
            t += 0.001;
            capture.beginCallback(t, 0.001, false);
            capture.push(loud.data(), 48, rate, t);
        }
        t += 0.150;
        capture.beginCallback(t, 0.001, false);
        capture.push(loud.data(), 48, rate, t, true);
        const auto resumed = capture.level(t);
        const auto later = capture.level(t + bqt::MeterCapture::unknownSpacingGrace + 0.02);
        check(resumed > 0.05f && later < resumed - 0.01f,
              "a second stop right after a resume releases after the normal grace, not twice the first stop");
    }
}

// The display reading (MeterCapture::displayLevel): the 1 ms movement played back on the wall
// clock, so a needle moves at every display refresh whatever the host block size.
namespace meterdisplay
{
constexpr double rate = 44100.0;
constexpr double start = 100.0; // wall time of the first callback, seconds
constexpr double pi = 3.14159265358979323846;

// Program material for the needle: a 440 Hz tone whose level swings (about -15 to -1.5 VU), a gap
// (the fall) and a loud burst (the rise and its overshoot).
inline float program(double t)
{
    auto level = 0.03 + 0.12 * (0.5 + 0.5 * std::sin(2.0 * pi * 1.3 * t));
    if (t >= 3.0 && t < 3.6)
        level = 0.0;
    if (t >= 4.0 && t < 4.5)
        level = 0.3;
    return static_cast<float>(level * std::sin(2.0 * pi * 440.0 * t));
}

struct Signal
{
    std::vector<float> samples;
    std::vector<float> ideal; // the movement after each 1 ms tick, fed one sample at a time
    explicit Signal(double seconds)
    {
        const auto count = static_cast<size_t>(seconds * rate);
        samples.resize(count);
        for (size_t n = 0; n < count; ++n)
            samples[n] = program(static_cast<double>(n) / rate);
        auto reference = std::make_unique<bqt::MeterCapture>();
        reference->prepare(rate, 1.0 / rate);
        reference->beginCallback(0.0, 1.0 / rate, true);
        ideal.push_back(0.0f);
        for (size_t n = 0; n < count; ++n)
        {
            reference->push(&samples[n], 1, rate, 0.0);
            // Tick i completes inside the sample that crosses i ms.
            while (static_cast<double>(ideal.size()) * 0.001 * rate <= static_cast<double>(n + 1) + 1.0e-6)
                ideal.push_back(reference->level(0.0));
        }
    }
    // The movement at a fractional tick, linear between ticks as a display shows it.
    double at(double tick) const
    {
        if (tick <= 0.0)
            return ideal.front();
        const auto i = static_cast<size_t>(tick);
        if (i + 1 >= ideal.size())
            return ideal.back();
        const auto f = tick - static_cast<double>(i);
        return ideal[i] + (ideal[i + 1] - ideal[i]) * f;
    }
};

enum class Timing { steady, late, pairs, ahead3, ahead4, behind3, behind4, device };

struct Run
{
    std::vector<double> times;   // display refreshes
    std::vector<float> shown;    // displayLevel at each
    std::vector<float> movement; // level at each (the reading the needle showed before display playback)
    std::vector<double> ticks;   // displayTick at each: where the playback is
    std::vector<double> callbacks;
};

// A realtime host: callback k processes block k at its wall time; the display reads at every
// refresh in between. late: each callback up to half a block late; pairs: every two blocks arrive
// back to back, a block late and on time; ahead/behind 3/4: groups of blocks back to back, see
// below. bypassFrom: callbacks from then on push resting.
// processing: each callback's audio is pushed and complete that long after the callback starts.
inline Run run(const Signal& signal, int block, double refreshHz, double seconds, Timing timing,
               double stopAt = 1.0e9, double resumeAt = 1.0e9, double bypassFrom = 1.0e9, bool offline = false,
               double phase = 0.0003, double switchAt = 1.0e9, int blockAfter = 0, double processing = 0.0)
{
    Run result;
    // Callbacks in time order, each with its block length (it changes at switchAt).
    std::vector<int> sizes;
    uint32_t random = 12345u;
    {
        double t = 0.0;
        size_t used = 0;
        for (int k = 0;; ++k)
        {
            const auto size = t >= switchAt && blockAfter > 0 ? blockAfter : block;
            if (used + static_cast<size_t>(size) > signal.samples.size())
                break;
            const auto period = size / rate;
            auto at = t;
            if (timing == Timing::late)
            {
                random = random * 1664525u + 1013904223u;
                at += 0.5 * period * static_cast<double>(random >> 8) / 16777216.0;
            }
            else if (timing == Timing::pairs && k % 2 == 0)
                at += period;
            else if (timing != Timing::steady && timing != Timing::late && timing != Timing::pairs)
            {
                // Groups of three or four blocks back to back: all when the first is due (a host
                // rendering ahead), or all when the last is due.
                const auto group = timing == Timing::device ? 128 : timing == Timing::ahead3 || timing == Timing::behind3 ? 3 : 4;
                const auto ahead = timing == Timing::ahead3 || timing == Timing::ahead4 || timing == Timing::device;
                at -= (k % group) * period;
                if (! ahead)
                    at += (group - 1) * period;
            }
            t += period;
            if (at >= stopAt && at < resumeAt)
                continue;
            result.callbacks.push_back(start + at);
            sizes.push_back(size);
            used += static_cast<size_t>(size);
        }
    }
    auto capture = std::make_unique<bqt::MeterCapture>();
    capture->prepare(rate, block / rate);
    size_t next = 0, offset = 0;
    bool begun = false;
    for (int j = 0; j / refreshHz < seconds; ++j)
    {
        const auto now = start + phase + j / refreshHz;
        while (next < result.callbacks.size())
        {
            // The audio continues where it left off: a stop skips none of the signal.
            const auto at = result.callbacks[next];
            const auto size = sizes[next];
            if (! begun && at <= now)
            {
                capture->beginCallback(at, size / rate, offline);
                begun = true;
            }
            if (! begun || at + processing > now)
                break;
            capture->push(signal.samples.data() + offset, size, rate, at + processing, at - start >= bypassFrom);
            capture->endCallback(at + processing);
            offset += static_cast<size_t>(size);
            begun = false;
            ++next;
        }
        result.times.push_back(now);
        result.shown.push_back(capture->displayLevel(now));
        result.movement.push_back(capture->level(now));
        result.ticks.push_back(capture->displayTick(now));
    }
    return result;
}
} // namespace meterdisplay

template <typename Check>
void testMeterDisplay(Check check)
{
    using namespace meterdisplay;
    const Signal signal(6.0);
    const int blocks[] { 64, 512, 2048, 4096 };
    // With steady callbacks the needle shows the audio at the audio's own clock, block 0 arriving
    // at `start`, one 1 ms position late (the one being integrated when a block ends), whatever
    // the block size.
    const auto expected = [&](int, double now) { return signal.at(1000.0 * (now - start) - 1.0); };
    const auto inWindow = [](double now, double from, double to) { return now - start >= from && now - start < to; };

    // 1. Steady callbacks at 64, 512, 2048 and 4096, displays at 60 and 120 Hz: from the first
    // block on, the needle shows the 1 ms movement itself at the audio's clock, the same at every
    // block size, to within 1e-4 of 0 VU (float storage and linear interpolation between 1 ms
    // positions; the movement changes by up to about 8e-3 per ms, so 1e-4 is under a fiftieth of
    // one 1 ms step).
    double worst[4] {};
    for (const double refreshHz : { 60.0, 120.0 })
        for (size_t b = 0; b < 4; ++b)
        {
            const auto r = run(signal, blocks[b], refreshHz, 6.0, Timing::steady);
            for (size_t j = 0; j < r.times.size(); ++j)
                if (inWindow(r.times[j], 0.1, 5.8))
                    worst[b] = std::max(worst[b], std::abs(r.shown[j] - expected(blocks[b], r.times[j])));

            // Every refresh shows a new position while the signal moves the needle: the tone, the
            // start of the fall in the gap (by 3.3 s it reaches the stop) and the burst onwards.
            int still = 0, frames = 0;
            for (size_t j = 1; j < r.times.size(); ++j)
                if (inWindow(r.times[j], 2.5, 3.25) || inWindow(r.times[j], 4.15, 5.8))
                {
                    ++frames;
                    still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
                }
            check(frames > 0 && still == 0, "display reading changes at every refresh at any host block size");
        }
    for (size_t b = 0; b < 4; ++b)
    {
        std::printf("VU display: host block %4d at 44.1 kHz, steady callbacks: shown vs the 1 ms movement at the audio's clock, max |diff| %.2e (0 VU = 1)\n",
                    blocks[b], worst[b]);
        check(worst[b] < 1.0e-4, "display trajectory is the movement itself at every host block size");
    }
    // The same signal at the same wall times, 64 against 4096, directly.
    {
        const auto small = run(signal, 64, 120.0, 6.0, Timing::steady);
        const auto large = run(signal, 4096, 120.0, 6.0, Timing::steady);
        double apart = 0.0;
        for (size_t j = 0; j < small.times.size() && j < large.times.size(); ++j)
            if (inWindow(small.times[j], 0.1, 5.8))
                apart = std::max(apart, static_cast<double>(std::abs(small.shown[j] - large.shown[j])));
        std::printf("VU display: same signal, same 120 Hz refreshes, host block 64 against 4096: max |diff| %.2e\n", apart);
        check(apart < 1.0e-4, "display trajectory at 4096 is the one at 64, at the same moments");
    }

    // 2. Against the reading the needle showed before (level(), the newest position, which steps
    // once a block), at a small host block: the same values, one block (1.5 ms at 64) later.
    {
        const auto r = run(signal, 64, rate / 64.0, 6.0, Timing::steady, 1.0e9, 1.0e9, 1.0e9, false, 1.0e-7);
        double aligned = 0.0, unaligned = 0.0, largestTick = 0.0;
        for (size_t j = 2; j < r.times.size(); ++j)
            if (inWindow(r.times[j], 2.5, 5.8))
            {
                aligned = std::max(aligned, static_cast<double>(std::abs(r.shown[j] - r.movement[j - 1])));
                unaligned = std::max(unaligned, static_cast<double>(std::abs(r.shown[j] - r.movement[j])));
            }
        for (size_t i = 2500; i < 5800; ++i)
            largestTick = std::max(largestTick, static_cast<double>(std::abs(signal.ideal[i] - signal.ideal[i - 1])));
        std::printf("VU display: host block 64, against the previous reading: max |diff| %.2e one block later "
                    "(the previous reading stood up to 1 ms behind; largest 1 ms change %.2e), %.2e at the same instant\n",
                    aligned, largestTick, unaligned);
        // The previous reading showed the newest whole 1 ms position, up to one tick behind the
        // sample-exact point the playback interpolates to.
        check(aligned <= largestTick, "at a small host block the display shows what the previous reading showed, one block later");
    }

    // 3. The previous reading at a large block, for contrast: it stood still for most refreshes.
    {
        const auto r = run(signal, 4096, 60.0, 6.0, Timing::steady);
        int still = 0, frames = 0;
        for (size_t j = 1; j < r.times.size(); ++j)
            if (inWindow(r.times[j], 2.5, 3.25))
            {
                ++frames;
                still += r.movement[j] == r.movement[j - 1] ? 1 : 0;
            }
        std::printf("VU display: host block 4096 at 60 Hz: the previous reading stood still on %d of %d refreshes, the display reading on 0\n",
                    still, frames);
    }

    // 4. Late and back-to-back callbacks at 512 and 4096: still a new position every refresh, no
    // jump (a refresh never moves the needle more than twice the movement's own largest change per
    // refresh), and the needle stays on the movement's path within a block and a half of its
    // nominal place in time.
    for (const auto timing : { Timing::late, Timing::pairs })
        for (const int block : { 512, 4096 })
        {
            const auto r = run(signal, block, 120.0, 6.0, timing);
            double largestIdeal = 0.0, largest = 0.0;
            bool onPath = true;
            int still = 0;
            const auto ticks = 1000.0 * block / rate;
            for (size_t j = 1; j < r.times.size(); ++j)
            {
                if (! inWindow(r.times[j], 2.5, 5.8))
                    continue;
                largestIdeal = std::max(largestIdeal, std::abs(expected(block, r.times[j]) - expected(block, r.times[j - 1])));
                largest = std::max(largest, static_cast<double>(std::abs(r.shown[j] - r.shown[j - 1])));
                if (inWindow(r.times[j], 2.5, 3.25) || inWindow(r.times[j], 4.15, 5.8))
                    still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
                const auto nominal = 1000.0 * (r.times[j] - start) - 1.0;
                double low = 1.0e9, high = -1.0e9;
                for (auto c = nominal - 1.5 * ticks; c <= nominal + 1.5 * ticks; c += 0.25)
                {
                    low = std::min(low, signal.at(c));
                    high = std::max(high, signal.at(c));
                }
                onPath = onPath && r.shown[j] >= low - 1.0e-4 && r.shown[j] <= high + 1.0e-4;
            }
            std::printf("VU display: host block %4d, %s callbacks: largest step per 120 Hz refresh %.4f (movement's own %.4f), %d still refreshes\n",
                        block, timing == Timing::late ? "late" : "paired", largest, largestIdeal, still);
            // Read every 0.1 ms, so a step back of a fraction of a 1 ms position would show.
            const auto fine = run(signal, block, 10000.0, 6.0, timing);
            bool forward = true;
            for (size_t j = 1; j < fine.ticks.size(); ++j)
                forward = forward && fine.ticks[j] >= fine.ticks[j - 1];
            check(still == 0, "jittered or paired callbacks: a new position at every refresh");
            check(forward, "jittered or paired callbacks: the playback never goes back");
            check(largest <= 2.0 * largestIdeal, "jittered or paired callbacks: the needle never jumps");
            check(onPath, "jittered or paired callbacks: the needle stays on the movement's path");
        }

    // 4b. Blocks in groups of three or four back to back, from the very first, at 4096 and 120 Hz.
    // Rendered ahead (each group when its first block is due), the needle is exactly on the steady
    // path of 1; delivered late (when its last is due), it shows the same path that much later.
    // Either way no jump and a new position at every refresh.
    for (const auto timing : { Timing::ahead3, Timing::ahead4, Timing::behind3, Timing::behind4 })
    {
        const auto r = run(signal, 4096, 120.0, 6.0, timing);
        const auto group = timing == Timing::ahead3 || timing == Timing::behind3 ? 3 : 4;
        const auto behind = timing == Timing::behind3 || timing == Timing::behind4 ? (group - 1) * 4096 / rate : 0.0;
        double worst = 0.0, largest = 0.0, largestIdeal = 0.0;
        int still = 0;
        for (size_t j = 1; j < r.times.size(); ++j)
        {
            if (! inWindow(r.times[j], behind + 0.05, 5.8))
                continue;
            worst = std::max(worst, std::abs(r.shown[j] - expected(4096, r.times[j] - behind)));
            largest = std::max(largest, static_cast<double>(std::abs(r.shown[j] - r.shown[j - 1])));
            largestIdeal = std::max(largestIdeal, std::abs(expected(4096, r.times[j]) - expected(4096, r.times[j - 1])));
            if (inWindow(r.times[j], behind + 0.05, 3.25) || inWindow(r.times[j], 4.15 + behind, 5.8))
                still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
        }
        std::printf("VU display: host block 4096 in groups of %d %s: max |diff| from the steady path%s %.2e, largest step %.4f (movement's own %.4f), %d still\n",
                    group, behind > 0.0 ? "delivered late" : "rendered ahead", behind > 0.0 ? " that much later" : "", worst, largest, largestIdeal, still);
        check(worst < 1.0e-4 && largest <= 1.01 * largestIdeal && still == 0, "blocks in bursts: the same path, no jump, a new position at every refresh");
    }

    // 4c. A device buffer of 8192 samples (186 ms) split into 128 calls of 64, all at once when it
    // is due: the needle is on the same steady path as with any other block size, from the start.
    {
        const auto r = run(signal, 64, 120.0, 6.0, Timing::device);
        double worst = 0.0;
        int still = 0;
        for (size_t j = 1; j < r.times.size(); ++j)
            if (inWindow(r.times[j], 0.05, 5.8))
            {
                worst = std::max(worst, std::abs(r.shown[j] - expected(64, r.times[j])));
                if (inWindow(r.times[j], 2.5, 3.25) || inWindow(r.times[j], 4.15, 5.8))
                    still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
            }
        std::printf("VU display: device buffer of 8192 as 128 calls of 64 at once: max |diff| from the steady path %.2e, %d still\n", worst, still);
        check(worst < 1.0e-4 && still == 0, "device buffer split into many calls: the same path as steady callbacks");
    }

    // 5. Callbacks stop at 4.2 s (mid-burst) and resume at 5.2 s, at 4096: the playback runs into the
    // release exactly where level() starts it, from then on the two are the same, and the resume
    // carries on from the shown position.
    {
        const auto r = run(signal, 4096, 120.0, 6.0, Timing::steady, 4.2, 5.2);
        size_t last = 0;
        while (last + 1 < r.callbacks.size() && r.callbacks[last + 1] - start < 4.2)
            ++last;
        const auto lastCallback = r.callbacks[last];
        // Release starts at the grace after the last callback: two blocks (its spacing was one).
        const auto releaseAt = lastCallback + 2.0 * 4096.0 / rate;
        bool sameAsLevel = true;
        float junctionStep = 0.0f, neighbourStep = 0.0f, resumeStep = 0.0f, beforeResume = 0.0f;
        for (size_t j = 1; j + 1 < r.times.size(); ++j)
        {
            const auto t = r.times[j] - start;
            if (t >= 4.2 && t < 5.2)
            {
                if (r.times[j] >= releaseAt)
                    sameAsLevel = sameAsLevel && r.shown[j] == r.movement[j];
                if (r.times[j - 1] < releaseAt && r.times[j] >= releaseAt)
                {
                    junctionStep = std::abs(r.shown[j] - r.shown[j - 1]);
                    neighbourStep = std::max(std::abs(r.shown[j - 1] - r.shown[j - 2]), std::abs(r.shown[j + 1] - r.shown[j]));
                }
                beforeResume = r.shown[j];
            }
        }
        std::printf("VU display: stop at 4096: step into the release %.5f (refreshes either side %.5f)\n",
                    junctionStep, neighbourStep);
        check(sameAsLevel, "stopped callbacks: from the grace on, the display is level() exactly");
        check(junctionStep <= 1.5f * neighbourStep, "stopped callbacks: the playback runs into the release without a jump");
        (void) resumeStep;
        (void) beforeResume;
    }
    // The resume itself, read every 1 ms around the first resumed callback, after short and long
    // stops: the needle carries on from where it was shown (released), never back to where the
    // audio left it; across the resume it moves no more than the movement does in 1 ms.
    for (const double resumeAt : { 4.5, 5.2 })
    {
        const auto r = run(signal, 4096, 1000.0, 6.0, Timing::steady, 4.2, resumeAt);
        size_t first = 0;
        while (first < r.callbacks.size() && r.callbacks[first] - start < resumeAt)
            ++first;
        double resumeStep = -1.0, largestTick = 0.0;
        for (size_t j = 1; j < r.times.size(); ++j)
            if (r.times[j - 1] < r.callbacks[first] && r.times[j] >= r.callbacks[first])
                resumeStep = std::abs(r.shown[j] - r.shown[j - 1]);
        for (size_t i = 1; i < signal.ideal.size(); ++i)
            largestTick = std::max(largestTick, static_cast<double>(std::abs(signal.ideal[i] - signal.ideal[i - 1])));
        std::printf("VU display: resume after %.1f s at 4096: step across the first resumed callback %.5f (largest 1 ms change %.5f)\n",
                    resumeAt - 4.2, resumeStep, largestTick);
        check(resumeStep >= 0.0 && resumeStep <= largestTick, "resumed callbacks: the display carries on from the shown position");
    }

    // 6. Bypass from 2.0 s at 4096: the needle falls without swinging back up and then rests
    // exactly at the stop, committing nothing more.
    {
        const auto r = run(signal, 4096, 120.0, 6.0, Timing::steady, 1.0e9, 1.0e9, 2.0);
        bool falls = true, rests = true;
        int restFrom = -1;
        for (size_t j = 1; j < r.times.size(); ++j)
        {
            const auto t = r.times[j] - start;
            if (t < 2.2)
                continue;
            if (restFrom < 0 && r.shown[j] == 0.0f)
                restFrom = static_cast<int>(j);
            if (restFrom < 0)
                falls = falls && (r.shown[j] <= r.shown[j - 1] || r.shown[j] < 2.0e-4f);
            else
                rests = rests && r.shown[j] == 0.0f;
        }
        check(falls, "bypass at 4096: the displayed needle falls straight to the stop");
        check(restFrom > 0 && r.times[static_cast<size_t>(restFrom)] - start < 3.6 && rests,
              "bypass at 4096: the displayed needle rests exactly at the stop and stays");
    }

    // 8. The host changes its buffer mid-stream (4096 -> 64 and 64 -> 4096, at 120 Hz): the needle
    // carries on at the audio's clock as if nothing happened: never faster than real time, never
    // back, never still, and on the same path as in 1.
    for (const auto& sizes : { std::array<int, 2> { 4096, 64 }, std::array<int, 2> { 64, 4096 } })
    {
        const auto r = run(signal, sizes[0], 120.0, 6.0, Timing::steady, 1.0e9, 1.0e9, 1.0e9, false, 0.0003, 4.2, sizes[1]);
        double fastest = 0.0, slowest = 1.0e9, settled = 0.0;
        int still = 0;
        for (size_t j = 1; j < r.times.size(); ++j)
        {
            if (! inWindow(r.times[j], 4.15, 5.8))
                continue;
            const auto advance = (r.ticks[j] - r.ticks[j - 1]) / (1000.0 * (r.times[j] - r.times[j - 1]));
            fastest = std::max(fastest, advance);
            slowest = std::min(slowest, advance);
            still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
            if (inWindow(r.times[j], 4.15, 5.8))
                settled = std::max(settled, std::abs(r.shown[j] - expected(sizes[1], r.times[j])));
        }
        std::printf("VU display: host block %d -> %d at 4.2 s: playback speed %.3f to %.3f x real time, %d still refreshes, "
                    "max |diff| from the movement %.2e\n", sizes[0], sizes[1], slowest, fastest, still, settled);
        check(still == 0, "host buffer change: a new position at every refresh");
        check(slowest > 0.999 && fastest < 1.001, "host buffer change: the needle never jumps or waits");
        check(settled < 1.0e-4, "host buffer change: the needle stays on the movement at the audio's clock");
    }
    // The same after late or back-to-back callbacks, whose lateness allowance can be longer than
    // the stop grace of the new, smaller buffer: the needle still never runs ahead or stands still.
    for (const auto timing : { Timing::late, Timing::pairs })
        for (const auto& sizes : { std::array<int, 2> { 4096, 64 }, std::array<int, 2> { 4096, 512 } })
        {
            const auto r = run(signal, sizes[0], 120.0, 6.0, timing, 1.0e9, 1.0e9, 1.0e9, false, 0.0003, 4.2, sizes[1]);
            double fastest = 0.0;
            int still = 0;
            for (size_t j = 1; j < r.times.size(); ++j)
                if (inWindow(r.times[j], 4.15, 5.8))
                {
                    fastest = std::max(fastest, (r.ticks[j] - r.ticks[j - 1]) / (1000.0 * (r.times[j] - r.times[j - 1])));
                    still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
                }
            std::printf("VU display: host block %d -> %d at 4.2 s after %s callbacks: fastest playback %.3f x real time, %d still refreshes\n",
                        sizes[0], sizes[1], timing == Timing::late ? "late" : "paired", fastest, still);
            check(fastest < 1.001 && still == 0, "host buffer change after late callbacks: the needle never jumps or waits");
        }

    // 9. Processing time: each callback's audio is published 20 ms or 50 ms (over half its 93 ms
    // deadline) after the callback starts, at 4096 and 120 Hz. From the first block on, the needle
    // shows the same path, that much later, and still a new position at every refresh.
    for (const double processing : { 0.02, 0.05 })
    {
        const auto r = run(signal, 4096, 120.0, 6.0, Timing::steady, 1.0e9, 1.0e9, 1.0e9, false, 0.0003, 1.0e9, 0, processing);
        double worstPath = 0.0;
        int still = 0;
        for (size_t j = 1; j < r.times.size(); ++j)
        {
            if (inWindow(r.times[j], 0.0, 5.8))
                worstPath = std::max(worstPath, std::abs(r.shown[j] - expected(4096, r.times[j] - processing)));
            if (inWindow(r.times[j], 2.5, 3.25) || inWindow(r.times[j], 4.15, 5.8))
                still += r.shown[j] == r.shown[j - 1] ? 1 : 0;
        }
        std::printf("VU display: host block 4096 with %.0f ms processing: %d still refreshes, max |diff| from the movement %.0f ms later %.2e\n",
                    1000.0 * processing, still, 1000.0 * processing, worstPath);
        check(still == 0 && worstPath < 1.0e-4, "processing time: the same path, later by it, a new position at every refresh");
    }
    // And across a stop (4.2 s) and resume (the callback at 4.551 s, its audio 50 ms later), read
    // every 1 ms: the needle carries on from where it was shown, never moving more in 1 ms than the
    // released movement or the signal's own movement does, and from the resumed audio on it moves
    // at every refresh. (Between the resumed callback and its audio it holds where it was, as
    // level() always has.)
    {
        const auto r = run(signal, 4096, 1000.0, 6.0, Timing::steady, 4.2, 4.5, 1.0e9, false, 0.0003, 1.0e9, 0, 0.05);
        size_t first = 0;
        while (first < r.callbacks.size() && r.callbacks[first] - start < 4.5)
            ++first;
        const auto audioFrom = r.callbacks[first] + 0.05;
        double largestTick = 0.0, largestStep = 0.0;
        for (size_t i = 1; i < signal.ideal.size(); ++i)
            largestTick = std::max(largestTick, static_cast<double>(std::abs(signal.ideal[i] - signal.ideal[i - 1])));
        int still = 0;
        for (size_t j = 1; j < r.times.size(); ++j)
            if (inWindow(r.times[j], 4.45, 5.0))
            {
                largestTick = std::max(largestTick, static_cast<double>(std::abs(r.movement[j] - r.movement[j - 1])) * (r.times[j] < r.callbacks[first] ? 1.0 : 0.0));
                largestStep = std::max(largestStep, static_cast<double>(std::abs(r.shown[j] - r.shown[j - 1])));
                still += r.times[j - 1] > audioFrom && inWindow(r.times[j], 4.45, 5.0) && r.shown[j] == r.shown[j - 1] ? 1 : 0;
            }
        std::printf("VU display: resume at 4096 with 50 ms processing: largest step per 1 ms %.5f (largest 1 ms change of the signal or the release %.5f), %d still after the audio\n",
                    largestStep, largestTick, still);
        check(largestStep <= largestTick + 1.0e-6 && still == 0, "processing time: a resume carries on from the shown position");
    }

    // 10. Two channels processed one after the other in each 4096 callback (left pushed 20 ms in,
    // right 40 or 80 ms in, alternately) and the callback ending once for both, read every 1 ms
    // throughout, between the pushes too: identical signals give identical needles, the playback
    // never goes back, and it shows a callback's audio only once the callback has ended.
    {
        auto left = std::make_unique<bqt::MeterCapture>();
        auto right = std::make_unique<bqt::MeterCapture>();
        left->prepare(rate, 4096 / rate);
        right->prepare(rate, 4096 / rate);
        const auto period = 4096 / rate;
        size_t offset = 0;
        bool same = true, forward = true;
        int moving = 0;
        double lastTick = -1.0, t = start;
        float lastShown = 0.0f;
        const auto readUntil = [&](double until) {
            for (; t < until; t += 0.001)
            {
                const auto shown = left->displayLevel(t);
                const auto tick = left->displayTick(t);
                same = same && shown == right->displayLevel(t) && tick == right->displayTick(t);
                forward = forward && tick >= lastTick;
                moving += shown != lastShown ? 1 : 0;
                lastTick = tick;
                lastShown = shown;
            }
        };
        for (int k = 0; offset + 4096 <= signal.samples.size(); ++k, offset += 4096)
        {
            const auto at = start + k * period;
            const auto ends = at + (k % 2 == 0 ? 0.04 : 0.08);
            readUntil(at);
            left->beginCallback(at, period, false);
            right->beginCallback(at, period, false);
            readUntil(at + 0.02);
            left->push(signal.samples.data() + offset, 4096, rate, at + 0.02);
            readUntil(ends);
            right->push(signal.samples.data() + offset, 4096, rate, ends);
            left->endCallback(ends);
            right->endCallback(ends);
        }
        std::printf("VU display: two channels, pushed 20 ms and 40/80 ms into 4096 callbacks: identical %s, never back %s, %d changes in %.1f s\n",
                    same ? "yes" : "NO", forward ? "yes" : "NO", moving, t - start);
        check(same && forward && moving > 5000, "two channels whose callback ends once: identical needles that never go back");
    }

    // 11. A host that keeps calling with no audio after the music stops (parameter-only callbacks,
    // 60 a second): those change nothing, as before; the needle is released exactly as level() is.
    {
        auto capture = std::make_unique<bqt::MeterCapture>();
        capture->prepare(rate, 512 / rate);
        size_t offset = 0;
        double t = start;
        for (; offset + 512 <= static_cast<size_t>(rate); offset += 512, t += 512 / rate)
        {
            capture->beginCallback(t, 512 / rate, false);
            capture->push(signal.samples.data() + offset, 512, rate, t);
            capture->endCallback(t);
        }
        bool same = true;
        for (const auto end = t + 5.0; t < end; t += 1.0 / 60.0)
        {
            capture->beginCallback(t, 0.0, false);
            capture->endCallback(t);
            same = same && capture->displayLevel(t + 0.001) == capture->level(t + 0.001);
        }
        check(same && capture->displayLevel(t) == 0.0f, "callbacks without audio: the needle is released and rests");
    }

    // 12. Audio delivered far faster than real time while flagged realtime (60 blocks of 512 in a
    // few milliseconds, more than any burst): the release starts at the grace after the last
    // block, two blocks, as it always did, and from then on the display is level().
    {
        auto capture = std::make_unique<bqt::MeterCapture>();
        capture->prepare(rate, 512 / rate);
        double t = start;
        for (int k = 0; k < 60; ++k, t += 0.00003)
        {
            capture->beginCallback(t, 512 / rate, false);
            capture->push(signal.samples.data() + 512 * static_cast<size_t>(k), 512, rate, t);
            capture->endCallback(t);
        }
        const auto releaseAt = t - 0.00003 + 2.0 * 512 / rate;
        bool same = true;
        for (double now = releaseAt + 1.0e-6; now < releaseAt + 0.5; now += 0.001)
            same = same && capture->displayLevel(now) == capture->level(now);
        check(same && capture->level(releaseAt + 0.05) < capture->level(releaseAt - 0.001),
              "faster than real time: released at the grace after the last block, as before");
    }

    // 7. Offline render: the display shows the movement itself, as before.
    {
        const auto r = run(signal, 4096, 120.0, 6.0, Timing::steady, 1.0e9, 1.0e9, 1.0e9, true);
        bool same = true;
        for (size_t j = 0; j < r.times.size(); ++j)
            same = same && r.shown[j] == r.movement[j];
        check(same, "offline render: the display reading is the movement itself");
    }
}

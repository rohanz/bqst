#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

namespace bqt
{
// A damped moving-coil movement: x'' + 2*a*x' + w*w*x = w*w*input.
// zeta = 0.8127169864 gives 1.25% overshoot; w = 13.51191256 rad/s
// places the first 99% crossing at 300 ms. State is amplitude relative to 0 VU.
class VuBallistics
{
public:
    static constexpr double stepSeconds = 0.001;
    static constexpr double decay = 10.981360858709374;
    static constexpr double frequency = 7.872832704200884;
    // After this long without callbacks the released movement is treated as exactly at rest.
    static constexpr double releasedSeconds = 4.0;

    void tick(double target)
    {
        // Exact constant-input transition over 1 ms, precomputed once, no transcendentals.
        const auto error = position - target;
        const auto next = target + 0.9999093801283596 * error + 0.000989068496783596 * velocity;
        velocity = -0.18057599708523703 * error + 0.9781867439740358 * velocity;
        position = next;
    }

    // Used only when callbacks stop: the same differential equation with zero input.
    // This is a pure snapshot projection, never a second display smoothing stage.
    static double released(double x, double v, double seconds)
    {
        if (seconds <= 0.0)
            return x;
        if (seconds >= releasedSeconds)
            return 0.0;
        return std::exp(-decay * seconds) * (x * std::cos(frequency * seconds)
            + (v + decay * x) / frequency * std::sin(frequency * seconds));
    }

    // The velocity of that same released motion (the time derivative of released()).
    static double releasedVelocity(double x, double v, double seconds)
    {
        if (seconds <= 0.0)
            return v;
        if (seconds >= releasedSeconds)
            return 0.0;
        return std::exp(-decay * seconds) * (v * std::cos(frequency * seconds)
            - (decay * v + (decay * decay + frequency * frequency) * x) / frequency * std::sin(frequency * seconds));
    }

    // Carries the movement through `seconds` of released motion, exactly as level() showed it.
    void release(double seconds)
    {
        if (seconds <= 0.0)
            return;
        const auto x = released(position, velocity, seconds);
        velocity = releasedVelocity(position, velocity, seconds);
        position = x;
    }

    double position = 0.0, velocity = 0.0;
};

// Audio-thread-owned full-wave rectifier and movement. A 1 ms area-preserving
// integrator splits samples at tick boundaries, independent of rate and host blocks.
// Only atomic snapshots cross threads; neither side locks or allocates.
//
// Two readings. level(now) is the movement itself: where the coil is after the audio processed
// so far (a host block at a time), released by the movement once callbacks stop. displayLevel(now)
// is what a needle on screen shows: the same 1 ms movement played back on the wall clock, so it
// changes at every display refresh whatever the host block size.
//
// The audio thread only publishes: each 1 ms position into a fixed ring (one atomic store per
// millisecond) and, per push, a snapshot of the newest position, the release instant (as before,
// the last callback plus the stop grace, unless the playback needs longer, see below) and the
// audio's clock: when each host block arrived (its callback ended, after all its processing,
// endCallback: one instant for both channels) against where it starts in the audio, kept as the
// latest arrival seen. The reader shows the audio at that clock, and only audio whose callback
// has ended: a block's sound from the moment it arrives, at real-time pace, one 1 ms position
// late (the position being integrated when a block ends is recorded by the next), so with steady
// callbacks the needle follows the same signal along the same path at the same time whatever the
// block size. A block later than any before sets the clock back by its
// lateness: the needle waits at the newest position until it comes, then carries on from there,
// never jumping or going back, and later callbacks that are as late cost nothing. That allowance
// is kept until the host stops, so a host that delivers in bursts plays smoothly a burst late.
//
// From the release instant both readings are the same function, the release from the newest
// position, so a stop, a resume and a bypass rest behave exactly as level() defines them. The
// playback always reaches the newest position by then: if it needs longer than the grace (a burst
// delivered ahead, or the host shrank its buffer after late callbacks), the release instant waits
// for it, up to burstBlocks host blocks or burstSeconds (or the longest grace). Audio queued
// further ahead than that arrives faster than real time: the release is then as it always was and
// the clock moves on. With steady callbacks the release instant is exactly as before.
class MeterCapture
{
public:
    static constexpr double sineCalibration = 1.1107207345395915;
    static constexpr double zeroVuGain = 7.943282347242816; // -18 dBFS RMS = 0 VU
    static constexpr double unknownSpacingGrace = 0.1;
    // How far ahead of the audio's clock a host may deliver and still be played at real time:
    // this many of its own blocks, or burstSeconds of audio if that is longer (a device buffer
    // split into many small calls, or audio rendered ahead). Beyond it (audio arriving faster than
    // real time) the playback moves on.
    static constexpr double burstBlocks = 8.0, burstSeconds = 0.25;
    // 1 ms positions kept for the display: 8.192 s, far more than the playback ever trails by
    // (at most the burst allowance, capped at 4 s, or one stop grace).
    static constexpr int historyTicks = 1 << 13;

    MeterCapture() { clearHistory(); }

    void prepare(double rate, double maximumBlockSeconds)
    {
        sampleRate = rate;
        // Initial stop-detection grace; beginCallback uses the actual host block and spacing.
        idleGrace = std::max(0.002, maximumBlockSeconds);
        movement = {};
        area = 0.0;
        remaining = VuBallistics::stepSeconds;
        lastCallbackTime = 0.0;
        offline = false;
        clockKnown = false;
        // 1 ms positions keep counting across prepare, so an entry a display may be reading is
        // never confused with a new one; the newest becomes the rest position.
        recordFreshStart(0.0);
        playable = tickCount;
        publish(0.0);
    }

    // Once per host block, before internal splitting or oversampling. Wall time only
    // detects stopped realtime callbacks: within the grace (steady callbacks, any offline
    // render) it never touches the movement.
    void beginCallback(double now, double blockSeconds, bool nonRealtime)
    {
        // Callbacks that stopped and resumed: for the gap, level() showed the needle released by
        // the movement itself. Carry the movement through that same release first, so the needle
        // continues from where it was shown instead of jumping back to where audio left it.
        // An offline render never depends on wall time, so it never takes this release.
        const auto stoppedFor = nonRealtime ? 0.0 : now - releaseAt;
        movement.release(stoppedFor);
        offline = nonRealtime;
        // The newest position is now the released one, which the display showed.
        if (stoppedFor > 0.0)
            recordFreshStart(movement.position);
        // The grace follows the host's callback spacing. Until a second callback shows it, and
        // after a stop (whose gap is not a spacing), allow a generous one.
        const auto spacingKnown = lastCallbackTime > 0.0 && stoppedFor <= 0.0;
        idleGrace = nonRealtime ? std::numeric_limits<double>::infinity()
                                : std::max({ 0.002, 2.0 * blockSeconds,
                                             spacingKnown ? 2.0 * (now - lastCallbackTime) : unknownSpacingGrace });
        burstAllowance = std::min(std::max(burstBlocks * blockSeconds, burstSeconds), 4.0); // well inside the history
        lastCallbackTime = now;
        // The audio's clock: this block's audio starts where the movement is now, and arrives
        // when the callback ends (see endCallback). After a stop the clock starts afresh.
        blockArriving = false;
        if (stoppedFor > 0.0)
            clockKnown = false;
        // Published at once, so a callback that pushes nothing cannot have the gap released twice.
        if (stoppedFor > 0.0)
        {
            playable = tickCount;
            publish(now);
        }
        blockStartTicks = audioTicks();
        blockArriving = false;
        realtimeBlock = ! nonRealtime;
    }

    // resting drives the movement to the left stop instead of the signal, at the same sample
    // pace (the plugin's bypass): the needle falls exactly as it does when the signal stops, and
    // once it is within an invisible distance of the stop it is set there exactly and stays.
    void push(const float* samples, int size, double rate, double now, bool resting = false)
    {
        // A rate/oversampling change changes the integration clock, not the coil's
        // physical position or velocity. Preserve the partial tick as well.
        if (! std::isfinite(rate) || rate <= 0.0 || size <= 0)
            return;
        blockArriving = realtimeBlock;
        sampleRate = rate;
        const auto sampleSeconds = 1.0 / sampleRate;
        for (int i = 0; i < size; ++i)
        {
            const auto rectified = ! resting && std::isfinite(samples[i]) ? std::abs(samples[i]) : 0.0f;
            auto duration = sampleSeconds;
            while (duration > 0.0)
            {
                const auto part = std::min(duration, remaining);
                area += rectified * part;
                duration -= part;
                remaining -= part;
                if (remaining < 1.0e-12)
                {
                    movement.tick(area / VuBallistics::stepSeconds * sineCalibration * zeroVuGain);
                    if (resting && std::abs(movement.position) < restPosition && std::abs(movement.velocity) < restVelocity)
                        movement = {};
                    ++tickCount;
                    record(movement.position);
                    area = 0.0;
                    remaining = VuBallistics::stepSeconds;
                }
            }
        }
        publish(now);
    }

    // The callback's audio is complete (all of it processed and pushed): the host has it from now.
    // A callback that pushed no audio changes nothing, as before (it does not hold off the release).
    // Call once per callback, after the last push, with the same `now` for every capture that
    // shares a display (both channels), so their needles keep the same timing. The display reading
    // shows the block's start from now, one 1 ms position late, because the position being
    // integrated when the block ends is only recorded by the next one. Without this call a
    // realtime callback's audio never becomes playable: the display holds the last playable
    // position until the release instant, then is level().
    void endCallback(double now)
    {
        if (! blockArriving)
            return;
        blockArriving = false;
        if (offline || ! std::isfinite(idleGrace))
            return;
        const auto arrival = now - (blockStartTicks - 1.0) * VuBallistics::stepSeconds;
        if (! clockKnown)
        {
            clockGrace = 0.0;
            overrun = false;
        }
        // A later arrival sets the clock back, but never behind the playable position a display
        // may already be holding at (the arrival counts a fraction of a 1 ms position that is
        // not yet playable), so the needle never goes back.
        latestArrival = clockKnown ? std::max(latestArrival, std::min(arrival, now - static_cast<double>(playable) * VuBallistics::stepSeconds))
                                   : arrival;
        clockKnown = true;
        playable = tickCount;
        publish(now, true);
    }

    float level(double now) const
    {
        // Bounded reader: the audio writer never waits for the editor. Atomic fields
        // also make unsuccessful snapshot reads data-race-free.
        Snapshot::View view;
        if (! read(view))
            return unreadLevel();
        return static_cast<float>(std::max(0.0, VuBallistics::released(view.position, view.velocity, now - view.releaseAt)));
    }

    // What the needle shows at wall time `now`: the 1 ms movement played back at the audio's
    // clock (see the class comment), linear between two 1 ms positions. Bounded and lock-free like
    // level(); from the release instant on it returns exactly what level() does.
    float displayLevel(double now) const
    {
        Snapshot::View view;
        if (! read(view))
            return unreadLevel();
        if (now - view.releaseAt >= 0.0)
            return static_cast<float>(std::max(0.0, VuBallistics::released(view.position, view.velocity, now - view.releaseAt)));
        const auto cursor = playbackAt(view, now);
        float a = 0.0f, b = 0.0f;
        if (! (cursor < static_cast<double>(view.head)))
        {
            // The newest playable position: the newest one, or one whose callback is still running.
            if (view.head == view.newest || ! recorded(view.head, a))
                return static_cast<float>(std::max(0.0, view.position));
            return std::max(0.0f, a);
        }
        const auto tick = static_cast<uint64_t>(cursor);
        // An entry the audio thread has since overwritten (only a reader preempted for seconds)
        // shows the newest position instead.
        if (! recorded(tick, a) || ! recorded(tick + 1, b))
            return static_cast<float>(std::max(0.0, view.position));
        const auto fraction = static_cast<float>(cursor - static_cast<double>(tick));
        return std::max(0.0f, a + (b - a) * fraction);
    }

    // For tests: where the playback is at `now`, in 1 ms positions (from the release instant
    // on, the newest position); -1 if no snapshot could be read.
    double displayTick(double now) const
    {
        Snapshot::View view;
        if (! read(view))
            return -1.0;
        return now - view.releaseAt >= 0.0 ? static_cast<double>(view.head) : playbackAt(view, now);
    }

    // Snap distance to the stop: 1e-4 of 0 VU is under a tenth of a pixel at the largest editor
    // size; the velocity bound means the needle would not cover that again in the next 10 ms.
    static constexpr double restPosition = 1.0e-4, restVelocity = 1.0e-2;

private:
    // Two snapshots, written in turn: the audio thread writes the one readers are not pointed at,
    // then points them at it. A reader therefore only retries when a whole publish completes while
    // it reads (it was preempted for a host block); it never sees a half-written one.
    struct Snapshot
    {
        struct View
        {
            double position = 0.0, velocity = 0.0, releaseAt = 0.0, latestArrival = 0.0;
            uint64_t head = 0, newest = 0;
            bool clockKnown = false;
        };
        std::atomic<uint32_t> sequence { 0 };
        std::atomic<double> position { 0.0 }, velocity { 0.0 }, releaseAt { 0.002 }, latestArrival { 0.0 };
        std::atomic<uint64_t> head { 0 }, newest { 0 };
        std::atomic<bool> clockKnown { false };
    };

    bool read(Snapshot::View& view) const
    {
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            const auto& s = snapshots[latest.load() & 1u];
            const auto before = s.sequence.load();
            if ((before & 1u) != 0)
                continue;
            view.position = s.position.load();
            view.velocity = s.velocity.load();
            view.releaseAt = s.releaseAt.load();
            view.latestArrival = s.latestArrival.load();
            view.head = s.head.load();
            view.newest = s.newest.load();
            view.clockKnown = s.clockKnown.load();
            if (s.sequence.load() == before)
                return true;
        }
        return false; // only a reader preempted across eight publishes
    }

    // The playback position at `now`: the audio's clock, never past the newest playable position
    // (head: one whose callback has ended; offline, the newest). Without a clock (offline, or no
    // callback ended yet) it is that position.
    static double playbackAt(const Snapshot::View& view, double now)
    {
        const auto head = static_cast<double>(view.head);
        if (! view.clockKnown)
            return head;
        return std::clamp((now - view.latestArrival) / VuBallistics::stepSeconds, 0.0, head);
    }

    // The last resort of a reader that could not read a whole snapshot: the newest position.
    float unreadLevel() const
    {
        return static_cast<float>(std::max(0.0, snapshots[latest.load() & 1u].position.load()));
    }

    // Where the movement is in 1 ms positions, counting the part of the next one integrated so far.
    double audioTicks() const
    {
        return static_cast<double>(tickCount) + (VuBallistics::stepSeconds - remaining) / VuBallistics::stepSeconds;
    }

    void publish(double now, bool arrived = false)
    {
        releaseAt = now + idleGrace;
        if (offline || ! std::isfinite(idleGrace))
            clockKnown = false;
        // A callback's audio is played only once the callback has ended (see endCallback); offline
        // there is no playback and every position is shown as it comes.
        if (offline)
            playable = tickCount;
        if (clockKnown)
        {
            // The playback must reach the newest position by the release instant. When it needs
            // longer than the grace (a burst of blocks delivered ahead, or a lateness allowance
            // kept after the host shrank its buffer), the release waits for it, if that is within
            // the longest grace or burst allowance (burstBlocks host blocks or burstSeconds)
            // since the clock started. Audio queued further ahead than that arrives faster than real time: until
            // the host is back within its grace, the release is then as before and the clock
            // moves on to keep up with it.
            clockGrace = std::max({ clockGrace, idleGrace, burstAllowance });
            const auto playedOut = latestArrival + static_cast<double>(playable) * VuBallistics::stepSeconds;
            if (arrived)
                overrun = playedOut > now + clockGrace || (overrun && playedOut > releaseAt);
            if (! overrun)
                releaseAt = std::max(releaseAt, playedOut);
            latestArrival = std::min(latestArrival, releaseAt - static_cast<double>(playable) * VuBallistics::stepSeconds);
        }
        const auto next = (latest.load() + 1u) & 1u;
        auto& s = snapshots[next];
        s.sequence.fetch_add(1);
        s.position.store(movement.position);
        s.velocity.store(movement.velocity);
        s.releaseAt.store(releaseAt);
        s.latestArrival.store(latestArrival);
        s.head.store(playable);
        s.newest.store(tickCount);
        s.clockKnown.store(clockKnown);
        s.sequence.fetch_add(1);
        latest.store(next);
    }

    // A ring entry carries its tick number with the position, in one atomic word, so a reader
    // can tell a current entry from one the audio thread has since overwritten.
    static uint64_t pack(uint64_t tick, float position)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &position, sizeof bits);
        return (static_cast<uint64_t>(static_cast<uint32_t>(tick)) << 32) | bits;
    }

    void record(double position) { record(tickCount, position); }

    void record(uint64_t tick, double position)
    {
        history[static_cast<size_t>(tick % historyTicks)].store(pack(tick, static_cast<float>(position)),
                                                                std::memory_order_relaxed);
    }

    // A fresh start (prepare, or callbacks resuming after a stop): the newest position is where
    // the needle was shown, and so is the one before it, which the late clock starts from.
    void recordFreshStart(double position)
    {
        if (tickCount > 0)
            record(tickCount - 1, position);
        record(position);
    }

    bool recorded(uint64_t tick, float& position) const
    {
        const auto entry = history[static_cast<size_t>(tick % historyTicks)].load(std::memory_order_relaxed);
        if (static_cast<uint32_t>(entry >> 32) != static_cast<uint32_t>(tick))
            return false;
        const auto bits = static_cast<uint32_t>(entry);
        std::memcpy(&position, &bits, sizeof position);
        return true;
    }

    void clearHistory()
    {
        // Tick 0 is the rest position. Every other entry gets a tag no tick reaches before it is
        // written (readers only ask for ticks up to the newest).
        for (size_t i = 0; i < history.size(); ++i)
            history[i].store(i == 0 ? pack(0, 0.0f) : pack(0xffffffffu, 0.0f), std::memory_order_relaxed);
    }

    static_assert(std::atomic<double>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free
                  && std::atomic<uint64_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
    std::array<Snapshot, 2> snapshots;
    std::atomic<uint32_t> latest { 0 };
    std::array<std::atomic<uint64_t>, historyTicks> history;
    VuBallistics movement;
    double sampleRate = 44100.0, area = 0.0, remaining = VuBallistics::stepSeconds, idleGrace = 0.002, lastCallbackTime = 0.0;
    // Audio thread only: 1 ms positions so far (never reset), the release instant and the
    // audio's clock last published.
    uint64_t tickCount = 0;
    uint64_t playable = 0; // the newest 1 ms position the display may play
    double releaseAt = 0.002, latestArrival = 0.0, clockGrace = 0.0, blockStartTicks = 0.0, burstAllowance = 0.0;
    bool offline = false, clockKnown = false, blockArriving = false, realtimeBlock = false, overrun = false;
};
}

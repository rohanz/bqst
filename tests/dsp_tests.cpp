// Unit tests for the pure DSP helpers in BqtDsp.h.
//
// These cover the invariants the rest of the plugin (and AGENTS.md) rely on: saturation is an
// exact bypass at zero drive and ramps continuously from there, autogain is unity at zero drive
// and decreases monotonically, and nothing produces NaN/Inf or unbounded output for sane input.
//
// Deliberately dependency-free (BqtDsp.h only uses the standard library) so the test target builds
// and runs in milliseconds without linking JUCE.

#include "../src/BqtDrivePath.h"
#include "../src/BqtDsp.h"
#include "meter_tests.h"

#include <cmath>
#include <complex>
#include <cstdio>
#include <functional>
#include <iterator>
#include <limits>

namespace
{
int failures = 0;

void check(bool condition, const char* what)
{
    if (! condition)
    {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// Grit is a pure curve; Cream is the stateful bqt::CreamModel, covered by cream_model_tests.cpp.
float gritSaturate(float sample, float drive01)
{
    return bqt::transformerSaturate(sample, drive01);
}

// Magnitude of a biquad {b0,b1,b2,a0,a1,a2} at a given frequency.
double biquadMagnitude(const std::array<float, 6>& c, double frequency, double sampleRate)
{
    const std::complex<double> z = std::polar(1.0, -2.0 * 3.14159265358979323846 * frequency / sampleRate);
    const auto num = static_cast<double>(c[0]) + static_cast<double>(c[1]) * z + static_cast<double>(c[2]) * z * z;
    const auto den = static_cast<double>(c[3]) + static_cast<double>(c[4]) * z + static_cast<double>(c[5]) * z * z;
    return std::abs(num / den);
}

constexpr double shelfQ = bqt::baxShelfQ;
constexpr double testRates[] { 44100.0, 48000.0, 88200.0, 96000.0 };
constexpr double testGainsDb[] { -6.0, -3.0, -1.0, 1.0, 3.0, 6.0 };
} // namespace

int main()
{
    testMetering(check);
    testMeterDisplay(check);
    // Grit autogain: exactly unity at zero drive, finite, in (0, 1], monotonically non-increasing.
    {
        const auto grit = bqt::SaturationType::transformer;
        check(bqt::saturationAutoGain(0.0f, grit) == 1.0f, "Grit autogain is unity at zero drive");

        float previous = 1.0f;
        for (int i = 1; i <= 200; ++i)
        {
            const auto gain = bqt::saturationAutoGain(static_cast<float>(i) / 200.0f, grit);
            check(std::isfinite(gain), "Grit autogain is finite");
            check(gain > 0.0f && gain <= 1.0f, "Grit autogain stays in (0, 1]");
            check(gain <= previous + 1.0e-6f, "Grit autogain is monotonically non-increasing");
            previous = gain;
        }
    }

    // Cream autogain (generated table): unity at zero, finite, bounded and smooth. It may exceed 1
    // at low drive, where the model adds loudness before it compresses.
    {
        const auto cream = bqt::SaturationType::density;
        check(bqt::saturationAutoGain(0.0f, cream) == 1.0f, "Cream autogain is unity at zero drive");

        auto previous = 1.0f;
        for (int i = 1; i <= 200; ++i)
        {
            const auto gain = bqt::saturationAutoGain(static_cast<float>(i) / 200.0f, cream);
            check(std::isfinite(gain) && gain > 0.25f && gain < 4.0f, "Cream autogain is finite and bounded");
            check(std::abs(20.0f * std::log10(gain / previous)) < 0.25f, "Cream autogain is smooth");
            previous = gain;
        }
    }

    // Saturation is an exact bypass at zero drive (so 0 dB drive is truly transparent).
    for (float sample = -2.0f; sample <= 2.0f; sample += 0.05f)
        check(std::abs(gritSaturate(sample, 0.0f) - sample) == 0.0f, "saturation is exact bypass at zero drive");

    // Saturation output stays finite and bounded for finite input across the whole drive range.
    for (float drive01 = 0.0f; drive01 <= 1.0f; drive01 += 0.02f)
        for (float sample = -4.0f; sample <= 4.0f; sample += 0.02f)
        {
            const auto out = gritSaturate(sample, drive01);
            check(std::isfinite(out), "saturation output is finite");
            check(std::abs(out) < 100.0f, "saturation output is bounded");
        }

    // Curves ramp continuously from zero drive: a tiny drive must stay close to the input
    // (no abrupt minimum saturation switching on, per AGENTS.md).
    {
        const auto sample = 0.5f;
        check(std::abs(gritSaturate(sample, 0.001f) - sample) < 0.01f,
              "saturation ramps continuously from zero drive");
    }

    // NaN/Inf input must not crash and must not silently turn into a normal-looking number at
    // zero drive (it is a passthrough there).
    {
        const auto nan = std::numeric_limits<float>::quiet_NaN();
        check(std::isnan(gritSaturate(nan, 0.0f)), "zero-drive passthrough preserves NaN input");
    }

    // The decramped shelf must track the analog prototype at every host rate. This is the
    // property that makes the EQ curve independent of the oversampling setting: RBJ at the host
    // rate is off by up to 1.21 dB (the 18 kHz shelf at 44.1 kHz), which is exactly why the same
    // nominal curve used to measure differently at 2x than at 8x.
    {
        auto worstError = 0.0;
        auto worstUnity = 0.0;
        for (auto highShelf : { false, true })
        {
            const auto& positions = highShelf ? bqt::highShelfFrequenciesHz : bqt::lowShelfFrequenciesHz;
            for (auto centre : positions)
                for (auto rate : testRates)
                {
                    // A 0 dB shelf must be exactly transparent, at every position and rate.
                    const auto flat = bqt::makeMatchedShelf(rate, centre, shelfQ, 1.0, highShelf);
                    for (double f = 20.0; f < rate * 0.45; f *= 1.5)
                        worstUnity = std::fmax(worstUnity, std::abs(20.0 * std::log10(biquadMagnitude(flat, f, rate))));

                    for (auto gainDb : testGainsDb)
                    {
                        const auto gain = std::pow(10.0, gainDb / 20.0);
                        const auto coeffs = bqt::makeMatchedShelf(rate, centre, shelfQ, gain, highShelf);

                        for (auto value : coeffs)
                            check(std::isfinite(value), "shelf coefficients are finite");

                        // Poles strictly inside the unit circle.
                        const auto a1 = coeffs[4];
                        const auto a2 = coeffs[5];
                        check(std::abs(a2) < 1.0f && std::abs(a1) < 1.0f + a2, "shelf is stable");

                        for (double f = 20.0; f < std::fmin(19000.0, rate * 0.45); f *= 1.2)
                        {
                            const auto target = bqt::analogShelfMagnitude(f, centre, shelfQ, gain, highShelf);
                            const auto actual = biquadMagnitude(coeffs, f, rate);
                            worstError = std::fmax(worstError, std::abs(20.0 * std::log10(actual / target)));
                        }
                    }
                }
        }

        check(worstUnity < 1.0e-4, "0 dB shelf is exactly transparent");
        check(worstError < 0.30, "decramped shelf tracks the analog prototype within 0.3 dB");
        std::printf("shelf: worst deviation from analog target %.3f dB, worst 0 dB error %.2e dB\n",
                    worstError, worstUnity);
    }

    // The LowFreq/HighFreq choice names are generated from the shelf tables. They are what hosts
    // display (and what automation lanes show), so they must stay exactly these strings.
    {
        const char* const expectedLow[] { "74", "84", "98", "116", "131", "166", "230", "361" };
        const char* const expectedHigh[] { "1.6k", "1.8k", "2.1k", "2.5k", "3.4k", "4.8k", "7.1k", "18k" };
        static_assert(std::size(expectedLow) == bqt::lowShelfFrequenciesHz.size(), "one label per LF position");
        static_assert(std::size(expectedHigh) == bqt::highShelfFrequenciesHz.size(), "one label per HF position");

        for (size_t i = 0; i < bqt::lowShelfFrequenciesHz.size(); ++i)
            check(bqt::shelfFrequencyLabel(bqt::lowShelfFrequenciesHz[i]) == expectedLow[i],
                  "LF frequency label matches the host-visible choice name");
        for (size_t i = 0; i < bqt::highShelfFrequenciesHz.size(); ++i)
            check(bqt::shelfFrequencyLabel(bqt::highShelfFrequenciesHz[i]) == expectedHigh[i],
                  "HF frequency label matches the host-visible choice name");
    }

    // M/S encode then decode is the identity (to float rounding) and mono input has no side.
    {
        float left[64], right[64], l0[64], r0[64];
        for (int i = 0; i < 64; ++i)
        {
            l0[i] = left[i] = std::sin(0.1f * static_cast<float>(i));
            r0[i] = right[i] = 0.5f * std::cos(0.07f * static_cast<float>(i));
        }
        bqt::encodeMidSide(left, right, 64);
        bqt::decodeMidSide(left, right, 64);
        auto worst = 0.0f;
        for (int i = 0; i < 64; ++i)
            worst = std::fmax(worst, std::fmax(std::abs(left[i] - l0[i]), std::abs(right[i] - r0[i])));
        check(worst < 1.0e-6f, "mid/side round trip is the identity");

        float ml[8] { 1, 2, 3, 4, 5, 6, 7, 8 }, mr[8] { 1, 2, 3, 4, 5, 6, 7, 8 };
        bqt::encodeMidSide(ml, mr, 8);
        for (auto s : mr)
            check(s == 0.0f, "mono input has exactly zero side");
    }

    // Cream's Drive path (BqtDrivePath.h): a move runs linearly in Cream's drive, and its ends are the exact knobs.
    {
        const auto& taper = bqt::creamDriveTaper;
        for (int i = 1; i < bqt::cream::knobPoints; ++i)
            check(bqt::cream::knobDrive[i] > bqt::cream::knobDrive[i - 1], "Cream's taper is strictly increasing");
        auto worstRoundTrip = 0.0;
        for (int i = 0; i <= 18000; ++i)
        {
            const auto knob = i / 18000.0;
            worstRoundTrip = std::fmax(worstRoundTrip, std::abs(taper.toKnob(taper.toDrive(knob)) - knob));
        }
        check(worstRoundTrip < 1.0e-12, "Cream's inverse taper inverts the taper");
        check(taper.toKnob(-1.0) == 0.0 && taper.toKnob(100.0) == 1.0, "Cream's inverse taper clamps to the knob range");

        const float moves[][2] { { 1.0f, 0.0f }, { 0.0f, 0.5f }, { 1.0f, 1.0f / 3.0f }, { 0.02f, 0.03f } };
        auto worstPace = 0.0;
        auto ordered = true;
        for (const auto& move : moves)
        {
            const auto from = move[0], to = move[1];
            bqt::DriveMove path;
            path.begin(&taper, from, to);
            check(path.knob(from) == from && path.knob(to) == to,
                  "a Drive path starts and ends at the exact knobs");
            const auto start = taper.toDrive(from), end = taper.toDrive(to);
            auto previous = from;
            for (int step = 1; step < 960; ++step)
            {
                const auto share = step / 960.0;
                const auto linear = static_cast<float>(from + (to - from) * share);
                const auto knob = path.knob(linear);
                const auto shareTaken = (static_cast<double>(linear) - from) / (static_cast<double>(to) - from);
                worstPace = std::fmax(worstPace, std::abs(taper.toDrive(knob) - (start + (end - start) * shareTaken))
                                                     / std::abs(end - start));
                ordered = ordered && (to > from ? knob >= previous : knob <= previous);
                previous = knob;
            }
        }
        check(worstPace < 1.0e-6, "a Cream Drive move runs linearly in Cream's drive");
        check(ordered, "a Drive path moves monotonically");
        bqt::DriveMove linearPath;
        linearPath.begin(nullptr, 1.0f, 0.0f);
        check(linearPath.knob(0.25f) == 0.25f, "without a taper the path is the linear knob ramp");
    }

    if (failures == 0)
    {
        std::printf("All DSP tests passed.\n");
        return 0;
    }

    std::printf("%d DSP test(s) failed.\n", failures);
    return 1;
}

// BqstTubeRender: offline renderer of the Tube (bloom) model alone, with voicing data loaded at run time, for
// the reference's tuning fits. Not part of the plugin and not a CTest.
//
//   BqstTubeRender <runtime.bin> <in.wav> <out pattern> (--drive 3,6,9 | --drive 2:18:2 | --knob 0.25,0.5)
//                  [--no-comp] [--threads N]
//
// runtime.bin: `cd tools/cream_model && uv run python -m tube.fast.bqst_export --runtime out.bin [--params file]`.
// The model runs at the WAV's own rate (no oversampling; whole-plugin renders stay BqstRender), each channel through
// its own instance, Vintage off, the knob held for the whole file and refreshed every 16 samples (the plugin's 16 host samples at
// oversampling Off; this tool runs at the WAV's own rate).
// Compensation: the held-knob static gain 10^(compDb(knob) / 20) (table x fade weight), applied in double, as
// the reference's own renders and the static vector cases do; for a held knob that is
// also what the plugin's slew and ramp settle to from the first block. --no-comp leaves the kernel output as is.
// Output: one file per knob; "{drive}" (dB) or "{knob}" (0..1) in the pattern is replaced, else with several knobs
// "_d<drive>" goes before the extension. A .npy path gets float64 (n,) or (n, channels); anything else a 32-bit float
// WAV. Jobs (knob x channel) run on --threads threads (default: hardware threads).
#include "tube_runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
struct Audio
{
    double rate = 0.0;
    int channels = 0;
    std::vector<std::vector<double>> data; // per channel
};

uint32_t u32(const unsigned char* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t u16(const unsigned char* p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

// PCM 16/24/32-bit and IEEE float 32/64, plain or WAVE_FORMAT_EXTENSIBLE.
bool readWav(const std::string& path, Audio& a, std::string& error)
{
    std::ifstream in(path, std::ios::binary);
    const std::vector<unsigned char> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (b.size() < 12 || std::memcmp(b.data(), "RIFF", 4) != 0 || std::memcmp(b.data() + 8, "WAVE", 4) != 0)
    {
        error = path + ": not a RIFF/WAVE file";
        return false;
    }
    int format = 0, bits = 0;
    const unsigned char* pcm = nullptr;
    size_t pcmBytes = 0;
    for (size_t at = 12; at + 8 <= b.size();)
    {
        const auto size = static_cast<size_t>(u32(b.data() + at + 4));
        const auto* body = b.data() + at + 8;
        const auto avail = std::min(size, b.size() - at - 8);
        if (std::memcmp(b.data() + at, "fmt ", 4) == 0 && avail >= 16)
        {
            format = u16(body);
            a.channels = u16(body + 2);
            a.rate = static_cast<double>(u32(body + 4));
            bits = u16(body + 14);
            if (format == 0xFFFE && avail >= 26)
                format = u16(body + 24);
        }
        else if (std::memcmp(b.data() + at, "data", 4) == 0)
        {
            pcm = body;
            pcmBytes = avail;
        }
        at += 8 + size + (size & 1);
    }
    const auto ok = pcm != nullptr && a.channels > 0 && a.rate > 0.0
                 && ((format == 1 && (bits == 16 || bits == 24 || bits == 32)) || (format == 3 && (bits == 32 || bits == 64)));
    if (! ok)
    {
        error = path + ": unsupported WAV (PCM 16/24/32 or float 32/64 expected)";
        return false;
    }
    const auto bytesPer = static_cast<size_t>(bits / 8);
    const auto frames = pcmBytes / (bytesPer * static_cast<size_t>(a.channels));
    a.data.assign(static_cast<size_t>(a.channels), std::vector<double>(frames));
    for (size_t i = 0; i < frames; ++i)
        for (int c = 0; c < a.channels; ++c)
        {
            const auto* p = pcm + (i * static_cast<size_t>(a.channels) + static_cast<size_t>(c)) * bytesPer;
            double v = 0.0;
            if (format == 3 && bits == 32)
            {
                float f;
                std::memcpy(&f, p, 4);
                v = f;
            }
            else if (format == 3)
                std::memcpy(&v, p, 8);
            else if (bits == 16)
                v = static_cast<int16_t>(u16(p)) / 32768.0;
            else if (bits == 24)
                v = static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 8) | (static_cast<uint32_t>(p[1]) << 16)
                                         | (static_cast<uint32_t>(p[2]) << 24))
                  / 2147483648.0;
            else
                v = static_cast<int32_t>(u32(p)) / 2147483648.0;
            a.data[static_cast<size_t>(c)][i] = v;
        }
    return true;
}

void put32(std::string& s, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

void put16(std::string& s, uint16_t v)
{
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>(v >> 8));
}

bool writeOutput(const std::string& path, const Audio& a)
{
    const auto frames = a.data.empty() ? size_t { 0 } : a.data[0].size();
    const auto ch = static_cast<size_t>(a.channels);
    std::string s;
    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".npy") == 0)
    {
        std::string dict = "{'descr': '<f8', 'fortran_order': False, 'shape': (" + std::to_string(frames)
                         + (ch == 1 ? std::string(",") : ", " + std::to_string(ch)) + "), }";
        while ((10 + dict.size() + 1) % 64 != 0)
            dict.push_back(' ');
        dict.push_back('\n');
        s = std::string("\x93NUMPY\x01\x00", 8);
        put16(s, static_cast<uint16_t>(dict.size()));
        s += dict;
        for (size_t i = 0; i < frames; ++i)
            for (size_t c = 0; c < ch; ++c)
                s.append(reinterpret_cast<const char*>(&a.data[c][i]), 8);
    }
    else
    {
        const auto dataBytes = static_cast<uint32_t>(frames * ch * 4);
        s = "RIFF";
        put32(s, 36 + dataBytes);
        s += "WAVEfmt ";
        put32(s, 16);
        put16(s, 3);
        put16(s, static_cast<uint16_t>(ch));
        put32(s, static_cast<uint32_t>(a.rate));
        put32(s, static_cast<uint32_t>(a.rate) * static_cast<uint32_t>(ch) * 4);
        put16(s, static_cast<uint16_t>(ch * 4));
        put16(s, 32);
        s += "data";
        put32(s, dataBytes);
        for (size_t i = 0; i < frames; ++i)
            for (size_t c = 0; c < ch; ++c)
            {
                const auto f = static_cast<float>(a.data[c][i]);
                s.append(reinterpret_cast<const char*>(&f), 4);
            }
    }
    std::ofstream out(path, std::ios::binary);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
    return out.good();
}

// "3,6,9" or "2:18:2" (inclusive, step > 0), or a mix: "0.5,2:6:2".
bool parseList(const std::string& text, std::vector<double>& out)
{
    size_t at = 0;
    while (at <= text.size())
    {
        const auto end = std::min(text.find(',', at), text.size());
        const auto item = text.substr(at, end - at);
        try
        {
            const auto c1 = item.find(':');
            if (c1 == std::string::npos)
                out.push_back(std::stod(item));
            else
            {
                const auto c2 = item.find(':', c1 + 1);
                const auto a = std::stod(item.substr(0, c1));
                const auto b = std::stod(item.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1));
                const auto step = c2 == std::string::npos ? 1.0 : std::stod(item.substr(c2 + 1));
                if (! std::isfinite(a) || ! std::isfinite(b) || ! std::isfinite(step) || ! (step > 0.0) || b < a
                    || (b - a) / step > 100000.0)
                    return false;
                for (int i = 0;; ++i)
                {
                    const auto v = a + step * i;
                    if (v > b + 1.0e-9 * step)
                        break;
                    out.push_back(v);
                }
            }
        }
        catch (...)
        {
            return false;
        }
        at = end + 1;
    }
    return ! out.empty();
}

std::string number(double v)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", v);
    return buf;
}

std::string outputPath(const std::string& pattern, double driveDb, bool several)
{
    auto p = pattern;
    auto replaced = false;
    for (const auto& [key, value] : { std::pair<std::string, double> { "{drive}", driveDb }, { "{knob}", driveDb / 18.0 } })
        for (size_t at; (at = p.find(key)) != std::string::npos; replaced = true)
            p.replace(at, key.size(), number(value));
    if (! replaced && several)
    {
        const auto slash = p.find_last_of('/');
        auto dot = p.find_last_of('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
            dot = p.size();
        p.insert(dot, "_d" + number(driveDb));
    }
    return p;
}

int usage()
{
    std::fprintf(stderr, "usage: BqstTubeRender <runtime.bin> <in.wav> <out pattern> (--drive 3,6,9 | --drive 2:18:2 | --knob 0.25,0.5)\n"
                         "                      [--no-comp] [--threads N]\n");
    return 2;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 4)
        return usage();
    const std::string runtimePath = argv[1], inPath = argv[2], pattern = argv[3];
    std::vector<double> drives;
    bool comp = true;
    int threads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    for (int i = 4; i < argc; ++i)
    {
        const std::string a = argv[i];
        const auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--drive" || a == "--knob")
        {
            std::vector<double> list;
            if (! parseList(value(), list))
                return usage();
            for (auto v : list)
                drives.push_back(a == "--knob" ? v * 18.0 : v);
        }
        else if (a == "--no-comp")
            comp = false;
        else if (a == "--threads")
            threads = std::max(1, std::atoi(value().c_str()));
        else
            return usage();
    }
    if (drives.empty())
        return usage();
    for (auto d : drives)
        if (! (d >= 0.0 && d <= 18.0))
        {
            std::fprintf(stderr, "Drive %g dB is outside 0..18\n", d);
            return 2;
        }

    const auto t0 = std::chrono::steady_clock::now();
    bqt::TubeRuntimeData rt;
    std::string error;
    if (! rt.load(runtimePath, error))
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    Audio in;
    if (! readWav(inPath, in, error))
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    bqt::TubeRateTables tables; // the grid table at the file's rate, built once from the loaded voicing
    tables.build(in.rate, &rt.voicing);
    std::printf("%s (%s, sha256 %.12s): %d ch @ %.0f Hz, %zu samples, %zu knob(s), comp %s, %d thread(s)\n",
                runtimePath.c_str(), rt.source.c_str(), rt.sha256.c_str(), in.channels, in.rate, in.data[0].size(),
                drives.size(), comp ? "static (held knob)" : "off", threads);

    std::vector<Audio> outs(drives.size(), Audio { in.rate, in.channels, {} });
    for (auto& o : outs)
        o.data.assign(static_cast<size_t>(in.channels), {});
    const auto jobs = drives.size() * static_cast<size_t>(in.channels);
    std::atomic<size_t> nextJob { 0 };
    const auto worker = [&]()
    {
        for (size_t j; (j = nextJob.fetch_add(1)) < jobs;)
        {
            const auto k = j / static_cast<size_t>(in.channels), c = j % static_cast<size_t>(in.channels);
            const auto knobDb = drives[k];
            const auto& x = in.data[c];
            auto& y = outs[k].data[c];
            y.resize(x.size());
            bqt::TubeModel m;
            m.useVoicingData(&rt.voicing, &rt.heavy);
            m.useTables(&tables);
            m.prepare(in.rate);
            m.reset();
            const auto gain = comp ? std::pow(10.0, bqt::TubeModel::compDbForKnob(knobDb, &rt.voicing) / 20.0) : 1.0;
            for (size_t i = 0; i < x.size(); ++i)
            {
                if (i % 16 == 0)
                    m.setKnob(knobDb);
                y[i] = knobDb > 0.0 ? m.process(x[i]) * gain : m.process(x[i]);
            }
        }
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < std::min<int>(threads, static_cast<int>(jobs)); ++t)
        pool.emplace_back(worker);
    worker();
    for (auto& t : pool)
        t.join();
    const auto t1 = std::chrono::steady_clock::now();

    int failed = 0;
    for (size_t k = 0; k < drives.size(); ++k)
    {
        const auto path = outputPath(pattern, drives[k], drives.size() > 1);
        const auto ok = writeOutput(path, outs[k]);
        failed += ok ? 0 : 1;
        std::printf("  Drive %g dB (knob %.4g): %s%s\n", drives[k], drives[k] / 18.0, path.c_str(), ok ? "" : "  <-- write FAILED");
    }
    std::printf("rendered in %.2f s (load + model; writing excluded)\n", std::chrono::duration<double>(t1 - t0).count());
    return failed == 0 ? 0 : 1;
}

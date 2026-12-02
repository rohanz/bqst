#pragma once

// Tube voicing data loaded at run time, for offline tools (BqstTubeRender) and the test that proves it equal to the
// compiled-in data. Never used by the plugin. The file comes from the exporter
// (tools/cream_model: `python -m tube.fast.bqst_export --runtime out.bin [--params file]`), which fills it from the
// same code as src/BqtTubeParams.h; its layout is described there. Little-endian float64:
//   magic 7155, version 3 (single voicing), numGlobals, globals, numTables, per table (length, values), numFields,
//   the voicing's fields in tube::Voicing member order (bools 0/1, ints, tables as indices), textBytes, text.
// Only the voicing data is loaded: the global constants must equal the compiled ones (else load() fails, as the model
// reads those from BqtTubeParams.h and a rebuild is needed).
// load() checks structure (layout, counts, finite values, table lengths and grid order) so a damaged file fails
// cleanly; it does not check that the circuit values make physical sense. Only render files the exporter wrote from a
// parameter set that has been run through the reference model.

#include "../src/BqtTubeModel.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace bqt
{
namespace tube_runtime
{
// Every member of tube::Voicing in declaration order: f.d(double&), f.i(int&), f.b(bool&) and
// f.t(const double*& table, int expectedLength). The one field list, shared by the loader and the comparison.
template <typename F>
void visitStage(tube::Stage& s, F& f)
{
    for (auto* x : { &s.rs, &s.rg, &s.cin, &s.ck, &s.rk, &s.vkQ, &s.rl, &s.cout, &s.rp, &s.iq, &s.vgk0, &s.vgk1 })
        f.d(*x);
    f.i(s.points);
    f.t(s.dvp, s.points);
    f.t(s.ik, s.points);
}

template <typename F>
void visit(tube::Voicing& v, F& f)
{
    f.d(v.emphDb);
    f.d(v.emphHz);
    auto& p = v.parallel;
    for (auto* x : { &p.amount, &p.onset, &p.driveDb, &p.hpHz, &p.vgkQ, &p.rs, &p.rg, &p.cin, &p.rl, &p.cout, &p.vg0, &p.vg1 })
        f.d(*x);
    f.i(p.points);
    f.t(p.dvp, p.points);
    f.t(p.ig, p.points);
    f.d(v.inputHpHz);
    f.d(v.inputEqHpHz);
    visitStage(v.stageA, f);
    f.d(v.blend);
    f.d(v.padDb);
    visitStage(v.stageB, f);
    for (auto* x : { &v.stageDrive, &v.interstageDb, &v.envTauMs, &v.xfDrive, &v.xfLamS,
                     &v.xfL0, &v.xfC, &v.xfRs, &v.xfRl, &v.xfEqHpHz })
        f.d(*x);
    f.b(v.xfEq);
    for (auto* x : { &v.colourLowDb, &v.colourLowHz, &v.colourHighDb, &v.colourHighHz })
        f.d(*x);
    for (auto* x : { &v.heavyD0, &v.heavyD1, &v.heavyI1, &v.heavyI1a, &v.heavyKnee, &v.heavyBoostDb, &v.brightMax,
                     &v.brightEnvRef, &v.brightHz })
        f.d(*x);
    f.i(v.taperPoints);
    f.t(v.taperKnob, v.taperPoints);
    f.t(v.taperDriveDb, v.taperPoints);
    f.i(v.compPoints);
    f.t(v.compKnob, v.compPoints);
    f.t(v.compDb, v.compPoints);
    for (auto* x : { &v.gentleLfEmphScale, &v.gentleTauMs, &v.gentleParScale })
        f.d(*x);
}

// Every value of a voicing, tables expanded, as doubles: two voicings are the same data iff these are bit-equal.
inline std::vector<double> flatten(tube::Voicing v)
{
    struct
    {
        std::vector<double> out;
        void d(double& x) { out.push_back(x); }
        void i(int& x) { out.push_back(static_cast<double>(x)); }
        void b(bool& x) { out.push_back(x ? 1.0 : 0.0); }
        void t(const double*& p, int n)
        {
            out.push_back(static_cast<double>(n));
            out.insert(out.end(), p, p + n);
        }
    } f;
    visit(v, f);
    return f.out;
}

inline bool sameBits(const std::vector<double>& a, const std::vector<double>& b)
{
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(double)) == 0);
}

struct GlobalConstant
{
    const char* name;
    double compiled;
};

// The file's global constants, in the exporter's GLOBAL_ORDER.
inline const std::array<GlobalConstant, 11>& globals()
{
    static const std::array<GlobalConstant, 11> g { { { "gridDiodeKneeV", tube::gridDiodeKneeV },
                                                      { "gridDiodeROhm", tube::gridDiodeROhm },
                                                      { "biasShiftKnee", tube::biasShiftKnee },
                                                      { "fadeKnob", tube::fadeKnob },
                                                      { "fadeWMin", tube::fadeWMin },
                                                      { "fadeCornerMin", tube::fadeCornerMin },
                                                      { "compRiseMs", tube::compRiseMs },
                                                      { "parallelDriveCapDb", tube::parallelDriveCapDb },
                                                      { "gridTableVs0", tube::gridTableVs0 },
                                                      { "gridTableVs1", tube::gridTableVs1 },
                                                      { "gridTablePoints", static_cast<double>(tube::gridTablePoints) } } };
    return g;
}
} // namespace tube_runtime

// The loaded data: the voicing (pointing into owned tables), the heavy tables built from it and the parameter file's
// sha256. Use with TubeModel::useVoicingData(&voicing, &heavy) and the static compensation calls' voicingData argument.
// Not copyable or movable once loaded (the voicing points into `tables`).
struct TubeRuntimeData
{
    std::vector<std::vector<double>> tables;
    tube::Voicing voicing {};
    TubeHeavyTables heavy;
    std::string sha256, source;

    TubeRuntimeData() = default;
    TubeRuntimeData(const TubeRuntimeData&) = delete;
    TubeRuntimeData& operator=(const TubeRuntimeData&) = delete;

    // false with a message on any malformed file or a global constant that differs from the compiled one.
    bool load(const std::string& path, std::string& error)
    {
        std::ifstream in(path, std::ios::binary);
        if (! in.good())
            return fail(error, "cannot open " + path);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        size_t at = 0; // in doubles
        const auto count = bytes.size() / sizeof(double);
        bool ok = true;
        const auto next = [&]() -> double
        {
            if (at >= count)
            {
                ok = false;
                return 0.0;
            }
            double v;
            std::memcpy(&v, bytes.data() + at++ * sizeof(double), sizeof v); // little-endian host (macOS arm64/x86)
            return v;
        };
        const auto isCount = [](double v, double limit) { return v >= 0.0 && v <= limit && std::equal_to<double>{}(v, std::floor(v)); };
        if (! std::equal_to<double>{}(next(), 7155.0) || ! std::equal_to<double>{}(next(), 3.0))
            return fail(error, path + ": not a Tube runtime voicing file of version 3 (re-export with the current exporter)");
        const auto& g = tube_runtime::globals();
        if (! std::equal_to<double>{}(next(), static_cast<double>(g.size())))
            return fail(error, path + ": unexpected number of global constants");
        std::string differ;
        for (const auto& c : g)
        {
            const auto v = next();
            if (! std::equal_to<double>{}(v, c.compiled))
            {
                std::ostringstream s;
                s.precision(17);
                s << " " << c.name << " (file " << v << ", compiled " << c.compiled << ")";
                differ += s.str();
            }
        }
        if (! differ.empty())
            return fail(error, path + ": global constants differ from the compiled ones; rebuild with the new header:" + differ);
        const auto numTables = next();
        if (! ok || ! isCount(numTables, static_cast<double>(count)))
            return fail(error, path + ": bad table count");
        tables.assign(static_cast<size_t>(numTables), {});
        for (auto& t : tables)
        {
            const auto n = next();
            if (! ok || ! isCount(n, static_cast<double>(count - at)))
                return fail(error, path + ": bad table length");
            t.resize(static_cast<size_t>(n));
            for (auto& v : t)
                if (v = next(); ! std::isfinite(v))
                    return fail(error, path + ": non-finite table value");
        }
        struct Reader
        {
            std::function<double()> next;
            const std::vector<std::vector<double>>* tables;
            bool ok = true;
            int fields = 0;
            void d(double& x)
            {
                x = next();
                ok = ok && std::isfinite(x);
                ++fields;
            }
            void i(int& x)
            {
                const auto v = next();
                const auto valid = v >= 0.0 && v < 1.0e7 && std::equal_to<double>{}(v, std::floor(v));
                ok = ok && valid;
                x = valid ? static_cast<int>(v) : 0;
                ++fields;
            }
            void b(bool& x)
            {
                const auto v = next();
                ok = ok && (std::equal_to<double>{}(v, 0.0) || std::equal_to<double>{}(v, 1.0));
                x = std::equal_to<double>{}(v, 1.0);
                ++fields;
            }
            void t(const double*& p, int n)
            {
                const auto v = next();
                ++fields;
                if (! (v >= 0.0 && v < static_cast<double>(tables->size())) || ! std::equal_to<double>{}(v, std::floor(v))
                    || n < 2 || (*tables)[static_cast<size_t>(v)].size() != static_cast<size_t>(n))
                {
                    ok = false;
                    p = nullptr;
                    return;
                }
                p = (*tables)[static_cast<size_t>(v)].data();
            }
        };
        const auto numFields = next();
        Reader r { next, &tables };
        tube_runtime::visit(voicing, r);
        const auto& v = voicing;
        if (! r.ok || ! ok || ! std::equal_to<double>{}(static_cast<double>(r.fields), numFields))
            return fail(error, path + ": voicing fields do not match this build's tube::Voicing (re-export or rebuild)");
        // The stage and parallel tables are read with four-point Catmull-Rom slopes (tube_detail::slope).
        if (v.stageA.points < 4 || v.stageB.points < 4 || v.parallel.points < 4)
            return fail(error, path + ": stage and parallel tables need at least 4 points");
        // Their grids map an input to a table index; an empty or reversed range would divide by zero.
        if (! (v.stageA.vgk0 < v.stageA.vgk1) || ! (v.stageB.vgk0 < v.stageB.vgk1) || ! (v.parallel.vg0 < v.parallel.vg1))
            return fail(error, path + ": stage and parallel grid ranges must be increasing");
        const auto textBytes = next();
        if (! ok || ! isCount(textBytes, static_cast<double>(bytes.size() - at * sizeof(double))))
            return fail(error, path + ": bad text block");
        std::istringstream text(bytes.substr(at * sizeof(double), static_cast<size_t>(textBytes)));
        for (std::string line; std::getline(text, line);)
        {
            const auto sp = line.find(' ');
            const auto key = line.substr(0, sp), value = sp == std::string::npos ? std::string() : line.substr(sp + 1);
            if (key == "sha256")
                sha256 = value;
            else if (key == "source")
                source = value;
        }
        heavy = TubeHeavyTables::build(&voicing);
        return true;
    }

private:
    static bool fail(std::string& error, std::string message)
    {
        error = std::move(message);
        return false;
    }
};
} // namespace bqt

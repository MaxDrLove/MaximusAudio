#pragma once
#include "ParametricEqSettings.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <functional>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Auto EQ: fits parametric filters to a measured frequency response. The approach follows the open source AutoEQ
// project (pierreaubert/autoeq, GPL-3.0-or-later): a target curve, a model made of peaking filters with optional
// high-pass, low-pass or shelf filters, bounds on frequency, Q and gain, and a global optimizer. This is an independent
// implementation; no code of that project is used, only its documented defaults (see THIRD-PARTY-NOTICES.txt).
// Everything is deterministic and free of Windows calls. The error is measured with the filter design of the engine
// (maximus_peq), so the curve that is optimized, drawn and heard is the same one.
// Used by the studio only (Auto EQ page and headphone presets), never from the audio thread: the optimizer allocates
// freely and runs on a worker thread, reporting progress through a callback that can cancel it. The result is a
// MaximusParametricEq record that the engine then plays.
namespace maximus_autoeq {

// ---- Settings, curves and reports -------------------------------------------------------------------------------

// What the corrected response should look like: flat, a gentle house curve, or a curve supplied by the user.
enum class Target { Flat, HouseCurve, Custom };
// The set of filter kinds the optimizer may use; the special filters take the first and last slots.
enum class Model { Peaking, HighPassPeaking, HighPassPeakingLowPass, ShelvesPeaking };
// Outcome of an optimization; every value except Ok and NoCorrection means that no result was produced.
enum class Status { Ok, NoCorrection, TooFewPoints, NoCustomTarget, RangeTooNarrow, Cancelled };

// A curve needs enough points to fit a filter bank, and is capped so a huge file cannot exhaust time or memory.
inline constexpr size_t kMinPoints = 8;
inline constexpr size_t kMaxPoints = 200000;
// Bounds of a believable measurement line: anything beyond is a misread column (sample index, scientific overflow).
inline constexpr double kMaxCurveHz = 1.0e6, kMaxCurveDb = 400.0;
// Fitting grid: points per octave of the log-spaced frequency grid on which the error is measured.
inline constexpr int kGridPerOctave = 24;
inline constexpr double kHouseSlopeDbPerOctave = -0.8; // from 1 kHz: more bass, less treble
// Corner frequencies and Q of the bass and treble shelves the user can add to the target.
inline constexpr double kBassShelfHz = 105.0, kTrebleShelfHz = 10000.0, kShelfQ = 0.7;

// Defaults of the AutoEQ project for loudspeakers and rooms: 7 peaking filters between 60 Hz and 16 kHz, Q 1 to 3,
// gain from -12 to +3 dB (a measured dip cannot be filled, so boosts stay small).
struct Settings {
    Target target = Target::Flat;
    double bass_db = 0.0, treble_db = 0.0; // shelf added to the target (105 Hz and 10 kHz)
    Model model = Model::Peaking;
    int filters = 7;                       // all kinds included
    double min_hz = 60.0, max_hz = 16000.0;
    double min_q = 1.0, max_q = 3.0;
    double min_gain_db = -12.0, max_gain_db = 3.0;
    double smoothing_oct = 1.0 / 6.0;
    int effort = 400;                      // generations of the global search
    double fs = 48000.0;
};

// A measured frequency response: levels in dB at frequencies in Hz.
struct Curve {
    std::vector<double> hz, db; // hz strictly increasing
    bool empty() const { return hz.empty(); }
};

// At least kMinPoints finite points, as many levels as frequencies, frequencies positive and strictly increasing.
inline bool Valid(const Curve& curve) {
    if (curve.hz.size() < kMinPoints || curve.hz.size() != curve.db.size()) return false;
    for (size_t i = 0; i < curve.hz.size(); ++i)
        if (!std::isfinite(curve.hz[i]) || !std::isfinite(curve.db[i]) || curve.hz[i] <= 0.0 || (i && curve.hz[i] <= curve.hz[i - 1]))
            return false;
    return true;
}

struct ParseReport {
    size_t points = 0;
    size_t skipped = 0; // lines that are neither comments nor a "frequency level" pair
};

struct Result {
    MaximusParametricEq eq{};
    double deviation_before = 0.0; // RMS distance to the target over the fitted range, level removed (dB)
    double deviation_after = 0.0;
    double lo_hz = 0.0, hi_hz = 0.0;
    int generations = 0;
};

using Progress = std::function<bool(int step, int steps, double deviation_db)>; // false cancels

struct ImportReport {
    int filters = 0;
    int ignored = 0;  // lines of a type or form this equalizer does not have, and filters beyond the capacity
    int adjusted = 0; // filters and preamp whose values moved into the supported ranges
    bool preamp = false;
};

// ---- Parsing of measurement text --------------------------------------------------------------------------------

// Text helpers shared by the measurement parser and the Equalizer APO import and export; none depends on the C locale.
namespace detail {

inline std::string_view Trim(std::string_view s) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

// Length of a leading minus sign of typeset text: U+2212 and the hyphens and dashes U+2010, U+2011, U+2013, U+2014, U+FE63,
// U+FF0D (UTF-8); 0 if the text does not start with one.
inline size_t UnicodeMinus(std::string_view s) {
    static constexpr std::string_view signs[] = {"\xE2\x88\x92", "\xE2\x80\x90", "\xE2\x80\x91", "\xE2\x80\x93",
                                                 "\xE2\x80\x94", "\xEF\xB9\xA3", "\xEF\xBC\x8D"};
    for (const std::string_view sign : signs)
        if (s.starts_with(sign)) return sign.size();
    return 0;
}

// Locale-independent; a decimal comma and the minus sign of typeset text are accepted.
inline bool Number(std::string_view token, double& value) {
    token = Trim(token);
    bool negative = false;
    if (const size_t minus = UnicodeMinus(token)) {
        token.remove_prefix(minus);
        if (token.empty() || !(std::isdigit(static_cast<unsigned char>(token.front())) || token.front() == '.' || token.front() == ',')) return false;
        negative = true;
    } else if (!token.empty() && token.front() == '+') {
        token.remove_prefix(1);
    }
    if (token.empty() || token.size() > 40) return false;
    char text[48];
    for (size_t i = 0; i < token.size(); ++i) text[i] = token[i] == ',' ? '.' : token[i];
    const auto [end, error] = std::from_chars(text, text + token.size(), value);
    if (error != std::errc{} || end != text + token.size() || !std::isfinite(value)) return false;
    if (negative) value = -value;
    return true;
}

// A number with its unit stuck to it: "1000Hz", "-3dB", "1.5kHz" (kHz multiplies by 1000); case does not matter.
inline bool Quantity(std::string_view token, double& value) {
    token = Trim(token);
    const auto ends = [&](std::string_view unit) {
        if (token.size() <= unit.size()) return false;
        const std::string_view tail = token.substr(token.size() - unit.size());
        for (size_t i = 0; i < unit.size(); ++i)
            if ((tail[i] | 0x20) != unit[i]) return false; // unit is lowercase ASCII letters
        return true;
    };
    double scale = 1.0;
    if (ends("khz")) { scale = 1000.0; token.remove_suffix(3); }
    else if (ends("hz") || ends("db")) token.remove_suffix(2);
    if (!Number(token, value)) return false;
    value *= scale;
    return std::isfinite(value);
}

// The same text with every Unicode space (no-break, en, em, thin, narrow, ideographic...) replaced by a plain space, so
// that text copied from a web page splits into the same fields.
inline std::string PlainSpaces(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const auto at = [&](size_t k) { return i + k < text.size() ? static_cast<unsigned char>(text[i + k]) : 0u; };
        if (at(0) == 0xC2 && at(1) == 0xA0) { out += ' '; i += 1; }                                    // U+00A0
        else if (at(0) == 0xE2 && at(1) == 0x80 && ((at(2) >= 0x80 && at(2) <= 0x8A) || at(2) == 0xAF)) { out += ' '; i += 2; } // U+2000..200A, U+202F
        else if (at(0) == 0xE2 && at(1) == 0x81 && at(2) == 0x9F) { out += ' '; i += 2; }               // U+205F
        else if (at(0) == 0xE3 && at(1) == 0x80 && at(2) == 0x80) { out += ' '; i += 2; }               // U+3000
        else out += text[i];
    }
    return out;
}

// The first two fields of a line; mode 0 splits on ';' and tab, 1 on ',', 2 on blanks.
inline bool FirstTwo(std::string_view line, int mode, double& a, double& b) {
    const auto separator = [mode](char c) {
        return mode == 0 ? (c == ';' || c == '\t') : mode == 1 ? c == ',' : (c == ' ' || c == '\t');
    };
    std::string_view fields[2];
    int count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= line.size() && count < 2; ++i) {
        if (i < line.size() && !separator(line[i])) continue;
        if (mode == 2 && i == start) { start = i + 1; continue; }
        fields[count++] = line.substr(start, i - start);
        start = i + 1;
    }
    return count == 2 && Number(fields[0], a) && Number(fields[1], b);
}

// Next line of `text` from `position`: LF, CRLF and the CR alone of old Mac files all end a line.
inline std::string_view NextLine(std::string_view text, size_t& position) {
    const size_t start = position;
    size_t end = text.find_first_of("\r\n", start);
    if (end == std::string_view::npos) end = text.size();
    position = end + (end + 1 < text.size() && text[end] == '\r' && text[end + 1] == '\n' ? 2 : 1);
    return text.substr(start, end - start);
}

// Fixed number of decimals, written by std::to_chars so the result does not depend on the locale.
inline std::string Fixed(double value, int decimals) {
    char text[40];
    const auto result = std::to_chars(text, text + sizeof(text), value, std::chars_format::fixed, decimals);
    return std::string(text, result.ptr);
}

} // namespace detail

// Text of a measurement (UTF-8): "frequency level" per line, separated by ',' ';' tab or blanks, with a decimal point or
// comma. Comments (*, #, //) and header lines are skipped; further columns (phase, ...) are ignored, and so are lines
// beyond kMaxCurveHz or ±kMaxCurveDb.
inline bool ParseCurve(std::string_view text, Curve& curve, ParseReport* report = nullptr) {
    struct Row { double hz, db; };
    std::vector<Row> rows;
    size_t skipped = 0;
    if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    std::string plain;
    if (std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
        plain = detail::PlainSpaces(text);
        text = plain;
    }
    size_t position = 0;
    while (position < text.size() && rows.size() < kMaxPoints) {
        const std::string_view line = detail::Trim(detail::NextLine(text, position));
        if (line.empty() || line.front() == '*' || line.front() == '#' || line.substr(0, 2) == "//") continue;
        double hz = 0.0, db = 0.0;
        const bool ok = ((line.find(';') != std::string_view::npos || line.find('\t') != std::string_view::npos) &&
                         detail::FirstTwo(line, 0, hz, db)) ||
                        (line.find(',') != std::string_view::npos && detail::FirstTwo(line, 1, hz, db)) ||
                        detail::FirstTwo(line, 2, hz, db);
        if (ok && hz > 0.0 && hz <= kMaxCurveHz && std::abs(db) <= kMaxCurveDb) rows.push_back({hz, db});
        else ++skipped;
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.hz < b.hz; });
    curve = {};
    for (size_t i = 0; i < rows.size();) {
        size_t j = i;
        double sum = 0.0;
        while (j < rows.size() && rows[j].hz == rows[i].hz) sum += rows[j++].db;
        curve.hz.push_back(rows[i].hz);
        curve.db.push_back(sum / static_cast<double>(j - i));
        i = j;
    }
    if (report) *report = {curve.hz.size(), skipped};
    return curve.hz.size() >= kMinPoints;
}

// Linear in dB over the logarithm of the frequency; constant beyond the ends.
inline double Interpolate(const Curve& curve, double hz) {
    const auto above = std::upper_bound(curve.hz.begin(), curve.hz.end(), hz);
    if (above == curve.hz.begin()) return curve.db.front();
    if (above == curve.hz.end()) return curve.db.back();
    const size_t i = static_cast<size_t>(above - curve.hz.begin());
    const double t = std::log(hz / curve.hz[i - 1]) / std::log(curve.hz[i] / curve.hz[i - 1]);
    return curve.db[i - 1] + t * (curve.db[i] - curve.db[i - 1]);
}

// ---- Target curve and smoothing ---------------------------------------------------------------------------------

// Pulls every setting into its supported range; a non-finite value takes the default. The filter count is raised to
// what the chosen model needs for its special filters (one for peaking only, two with a high-pass, three otherwise).
inline void Normalize(Settings& s) {
    const auto clean = [](double& value, double fallback, double lo, double hi) {
        value = std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
    };
    clean(s.fs, 48000.0, 8000.0, 768000.0);
    clean(s.min_hz, 60.0, 20.0, 10000.0);
    clean(s.max_hz, 16000.0, s.min_hz * 2.0, 20000.0);
    clean(s.min_q, 1.0, 0.1, 20.0);
    clean(s.max_q, 3.0, s.min_q, 20.0);
    clean(s.min_gain_db, -12.0, -24.0, 0.0);
    clean(s.max_gain_db, 3.0, 0.0, 12.0);
    clean(s.bass_db, 0.0, -12.0, 12.0);
    clean(s.treble_db, 0.0, -12.0, 12.0);
    clean(s.smoothing_oct, 1.0 / 6.0, 0.0, 1.0);
    const int needed = s.model == Model::Peaking ? 1 : s.model == Model::HighPassPeaking ? 2 : 3;
    s.filters = std::clamp(s.filters, needed, static_cast<int>(MAXIMUS_PEQ_MAX_FILTERS));
    s.effort = std::clamp(s.effort, 10, 4000);
}

// Level the corrected response should have, in dB, up to a constant.
inline double TargetDb(const Settings& s, const Curve* custom, double hz) {
    double db = 0.0;
    if (s.target == Target::HouseCurve) db = kHouseSlopeDbPerOctave * std::log2(hz / 1000.0);
    else if (s.target == Target::Custom && custom && !custom->empty()) db = Interpolate(*custom, hz);
    if (s.bass_db != 0.0) {
        db += maximus_peq::magnitude_db(maximus_peq::design(MAXIMUS_PEQ_LOW_SHELF, kBassShelfHz, kShelfQ, s.bass_db, s.fs), hz, s.fs);
    }
    if (s.treble_db != 0.0) {
        db += maximus_peq::magnitude_db(maximus_peq::design(MAXIMUS_PEQ_HIGH_SHELF, kTrebleShelfHz, kShelfQ, s.treble_db, s.fs), hz, s.fs);
    }
    return db;
}

// Moving average in dB over `width` octaves, sampled at `hz`.
// The window is averaged with 48 taps per octave, which is finer than the fitting grid, so the result is smooth.
inline std::vector<double> Smooth(const Curve& curve, const std::vector<double>& hz, double width) {
    const int taps = width <= 0.0 ? 1 : std::max(1, static_cast<int>(std::lround(width * 48.0)));
    std::vector<double> out(hz.size());
    for (size_t i = 0; i < hz.size(); ++i) {
        double sum = 0.0;
        for (int t = 0; t < taps; ++t) {
            const double offset = taps == 1 ? 0.0 : (static_cast<double>(t) / (taps - 1) - 0.5) * width;
            sum += Interpolate(curve, hz[i] * std::exp2(offset));
        }
        out[i] = sum / taps;
    }
    return out;
}

// ---- Optimizer: model, loss and search --------------------------------------------------------------------------

namespace detail {

// Frequencies of the fitting grid with the sine and cosine of their angles precomputed, so that evaluating a filter
// at every point needs no trigonometry. The residual is what is left to correct, in dB.
struct Grid {
    std::vector<double> hz, cw, sw, c2w, s2w;
    std::vector<double> residual; // measurement minus target
};

// One filter of the model: its type and the bounds of (ln Hz, ln Q, dB). A bound pair with lo == hi is fixed.
struct Slot {
    int type = MAXIMUS_PEQ_PEAK;
    double lo[3]{}, hi[3]{};
};

// Points evenly spaced on a logarithmic axis from lo to hi (at least two), at the given density.
inline std::vector<double> LogGrid(double lo, double hi, int perOctave = kGridPerOctave) {
    const int points = std::max(2, static_cast<int>(std::ceil(std::log2(hi / lo) * perOctave)) + 1);
    std::vector<double> hz(static_cast<size_t>(points));
    for (int i = 0; i < points; ++i) hz[static_cast<size_t>(i)] = lo * std::pow(hi / lo, static_cast<double>(i) / (points - 1));
    return hz;
}

// Smooths the measurement on the grid and subtracts the target: what the filters must cancel out.
inline Grid MakeGrid(const Curve& measurement, const Curve* custom, const Settings& s, double lo, double hi) {
    Grid grid;
    grid.hz = LogGrid(lo, hi);
    const std::vector<double> measured = Smooth(measurement, grid.hz, s.smoothing_oct);
    for (size_t i = 0; i < grid.hz.size(); ++i) {
        const double w = 2.0 * std::numbers::pi * grid.hz[i] / s.fs;
        grid.cw.push_back(std::cos(w));
        grid.sw.push_back(std::sin(w));
        grid.c2w.push_back(std::cos(2.0 * w));
        grid.s2w.push_back(std::sin(2.0 * w));
        grid.residual.push_back(measured[i] - TargetDb(s, custom, grid.hz[i]));
    }
    return grid;
}

// Decides the kind and the search bounds of every filter from the model: the first slot may be a high-pass or a low
// shelf and the last a low-pass or a high shelf, the others are peaks. The pass filters keep a Butterworth Q and no
// gain (lo == hi), and every frequency stays under 0.45 of the sampling rate.
inline std::vector<Slot> MakeSlots(const Settings& s, double lo, double hi) {
    const double nyquist = std::min(20000.0, 0.45 * s.fs);
    std::vector<Slot> slots(static_cast<size_t>(s.filters));
    const auto set = [](Slot& slot, int type, double f0, double f1, double q0, double q1, double g0, double g1) {
        slot.type = type;
        slot.lo[0] = std::log(f0), slot.hi[0] = std::log(f1);
        slot.lo[1] = std::log(q0), slot.hi[1] = std::log(q1);
        slot.lo[2] = g0, slot.hi[2] = g1;
    };
    for (int i = 0; i < s.filters; ++i) {
        const bool first = i == 0, last = i == s.filters - 1;
        int type = MAXIMUS_PEQ_PEAK;
        if (s.model == Model::HighPassPeaking || s.model == Model::HighPassPeakingLowPass) {
            if (first) type = MAXIMUS_PEQ_HIGH_PASS;
            else if (last && s.model == Model::HighPassPeakingLowPass) type = MAXIMUS_PEQ_LOW_PASS;
        } else if (s.model == Model::ShelvesPeaking) {
            if (first) type = MAXIMUS_PEQ_LOW_SHELF;
            else if (last) type = MAXIMUS_PEQ_HIGH_SHELF;
        }
        Slot& slot = slots[static_cast<size_t>(i)];
        constexpr double q = maximus_peq::kButterworthQ;
        switch (type) {
        case MAXIMUS_PEQ_HIGH_PASS:
            set(slot, type, std::max(20.0, lo / 2.0), std::max(30.0, 1.5 * lo), q, q, 0.0, 0.0);
            break;
        case MAXIMUS_PEQ_LOW_PASS:
            set(slot, type, 0.7 * hi, std::min(1.5 * hi, nyquist), q, q, 0.0, 0.0);
            break;
        case MAXIMUS_PEQ_LOW_SHELF: {
            const double f0 = std::clamp(lo, 20.0, 400.0);
            set(slot, type, f0, std::max(2.0 * f0, 500.0), 0.5, 1.0, s.min_gain_db, s.max_gain_db);
            break;
        }
        case MAXIMUS_PEQ_HIGH_SHELF: {
            const double f1 = std::clamp(hi, 2000.0, nyquist);
            set(slot, type, std::min(2000.0, f1 / 2.0), f1, 0.5, 1.0, s.min_gain_db, s.max_gain_db);
            break;
        }
        default:
            set(slot, type, lo, hi, s.min_q, s.max_q, s.min_gain_db, s.max_gain_db);
            break;
        }
    }
    return slots;
}

// Distance to the target, level removed, for any set of filters. One log10 per grid point: the power gains of the
// filters are multiplied first. Not thread-safe (scratch buffer).
class Problem {
public:
    Problem(std::vector<Slot> slots, Grid grid, double fs)
        : slots_(std::move(slots)), grid_(std::move(grid)), fs_(fs), product_(grid_.hz.size()) {}

    size_t Dimensions() const { return slots_.size() * 3; }
    const std::vector<Slot>& Slots() const { return slots_; }
    const Grid& Points() const { return grid_; }

    double Loss(const double* x) const {
        std::fill(product_.begin(), product_.end(), 1.0);
        for (size_t k = 0; k < slots_.size(); ++k) {
            const int type = slots_[k].type;
            const double gain = x[3 * k + 2];
            if (maximus_peq::uses_gain(type) && std::abs(gain) < 1e-9) continue;
            const maximus_peq::Coefficients c = maximus_peq::design(type, std::exp(x[3 * k]), std::exp(x[3 * k + 1]), gain, fs_);
            for (size_t i = 0; i < product_.size(); ++i)
                product_[i] *= maximus_peq::power_gain(c, grid_.cw[i], grid_.sw[i], grid_.c2w[i], grid_.s2w[i]);
        }
        double sum = 0.0, squares = 0.0;
        for (size_t i = 0; i < product_.size(); ++i) {
            const double e = grid_.residual[i] + 10.0 * std::log10(product_[i]);
            sum += e;
            squares += e * e;
        }
        const double n = static_cast<double>(product_.size());
        return std::sqrt(std::max(0.0, squares / n - (sum / n) * (sum / n)));
    }

private:
    std::vector<Slot> slots_;
    Grid grid_;
    double fs_;
    mutable std::vector<double> product_;
};

// Small deterministic random generator: with a fixed seed, the same measurement and settings always give the same
// filters, which keeps results repeatable and testable.
struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) : state(seed) {}
    uint64_t Next() { // splitmix64
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double Uniform() { return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0); }
    size_t Below(size_t n) { return static_cast<size_t>(Next() % n); }
};

// Greedy start: the fixed-purpose filters begin neutral, then each peaking filter goes where the remaining error is
// largest, with the gain and the width of that error.
inline std::vector<double> Seed(const Problem& problem, double fs) {
    const std::vector<Slot>& slots = problem.Slots();
    const Grid& grid = problem.Points();
    const size_t n = grid.hz.size();
    std::vector<double> x(slots.size() * 3);
    double mean = 0.0;
    for (double r : grid.residual) mean += r;
    mean /= static_cast<double>(n);
    std::vector<double> error(n);
    for (size_t i = 0; i < n; ++i) error[i] = mean - grid.residual[i];
    for (size_t k = 0; k < slots.size(); ++k) {
        const Slot& slot = slots[k];
        double* p = &x[3 * k];
        p[0] = slot.type == MAXIMUS_PEQ_HIGH_PASS ? slot.lo[0] : slot.type == MAXIMUS_PEQ_LOW_PASS ? slot.hi[0] : 0.5 * (slot.lo[0] + slot.hi[0]);
        p[1] = 0.5 * (slot.lo[1] + slot.hi[1]);
        p[2] = std::clamp(0.0, slot.lo[2], slot.hi[2]);
        if (slot.type != MAXIMUS_PEQ_PEAK) continue;
        size_t peak = n;
        for (size_t i = 0; i < n; ++i) {
            const double l = std::log(grid.hz[i]);
            if (l < slot.lo[0] || l > slot.hi[0]) continue;
            if (peak == n || std::abs(error[i]) > std::abs(error[peak])) peak = i;
        }
        if (peak == n) continue;
        const double height = error[peak];
        size_t left = peak, right = peak;
        const auto inside = [&](size_t i) { return error[i] * height > 0.0 && std::abs(error[i]) >= 0.5 * std::abs(height); };
        while (left > 0 && inside(left - 1)) --left;
        while (right + 1 < n && inside(right + 1)) ++right;
        const double octaves = std::max(1.0, static_cast<double>(right - left + 1)) / kGridPerOctave;
        const double span = std::exp2(octaves);
        p[0] = std::log(grid.hz[peak]);
        p[1] = std::clamp(std::log(std::sqrt(span) / std::max(span - 1.0, 1e-3)), slot.lo[1], slot.hi[1]);
        p[2] = std::clamp(height, slot.lo[2], slot.hi[2]);
        if (std::abs(p[2]) < 1e-9) continue;
        const maximus_peq::Coefficients c = maximus_peq::design(slot.type, std::exp(p[0]), std::exp(p[1]), p[2], fs);
        for (size_t i = 0; i < n; ++i)
            error[i] -= 10.0 * std::log10(maximus_peq::power_gain(c, grid.cw[i], grid.sw[i], grid.c2w[i], grid.s2w[i]));
    }
    return x;
}

// Differential evolution: a population of candidate filter banks is mutated and recombined, a trial replaces its
// parent when it is not worse, and the search stops early once the best loss has stopped improving over 40 generations.
// Returns the best loss; sets cancelled if the progress callback asked to stop. best is both the seed and the output.
inline double Search(const Problem& problem, std::vector<double>& best, int generations, const Progress& progress, bool& cancelled) {
    const std::vector<Slot>& slots = problem.Slots();
    const size_t dim = problem.Dimensions();
    std::vector<double> lo(dim), hi(dim);
    for (size_t k = 0; k < slots.size(); ++k)
        for (size_t j = 0; j < 3; ++j) lo[3 * k + j] = slots[k].lo[j], hi[3 * k + j] = slots[k].hi[j];

    const size_t members = std::clamp<size_t>(8 * dim, 40, 160);
    Rng rng(0x4D41585541555445ull);
    std::vector<std::vector<double>> population(members, std::vector<double>(dim));
    std::vector<double> loss(members);
    // Member 0 is the greedy seed, a quarter of the others start close to it and the rest are spread over the bounds.
    population[0] = best;
    for (size_t m = 1; m < members; ++m) {
        for (size_t j = 0; j < dim; ++j) {
            const double range = hi[j] - lo[j];
            double value = m < members / 4 ? best[j] + 0.1 * range * (rng.Uniform() + rng.Uniform() + rng.Uniform() - 1.5) * 2.0
                                           : lo[j] + rng.Uniform() * range;
            population[m][j] = std::clamp(value, lo[j], hi[j]);
        }
    }
    size_t leader = 0;
    for (size_t m = 0; m < members; ++m) {
        loss[m] = problem.Loss(population[m].data());
        if (loss[m] < loss[leader]) leader = m;
    }

    std::vector<double> trial(dim);
    std::vector<double> history;
    int done = 0;
    for (int generation = 0; generation < generations; ++generation) {
        for (size_t m = 0; m < members; ++m) {
            size_t a, b;
            do {
                a = rng.Below(members);
            } while (a == m);
            do {
                b = rng.Below(members);
            } while (b == m || b == a);
            const double f = 0.4 + 0.5 * rng.Uniform();
            const size_t forced = rng.Below(dim);
            // The trial moves toward the leader plus a random difference; one coordinate is always taken from the
            // mutation, and a value that leaves the bounds is redrawn inside them.
            for (size_t j = 0; j < dim; ++j) {
                double value = population[m][j];
                if (j == forced || rng.Uniform() < 0.9) {
                    value += f * (population[leader][j] - population[m][j]) + f * (population[a][j] - population[b][j]);
                    if (value < lo[j] || value > hi[j]) value = lo[j] + rng.Uniform() * (hi[j] - lo[j]);
                }
                trial[j] = value;
            }
            const double l = problem.Loss(trial.data());
            if (l <= loss[m]) {
                population[m] = trial;
                loss[m] = l;
                if (l < loss[leader]) leader = m;
            }
        }
        ++done;
        history.push_back(loss[leader]);
        if (progress && !progress(done, generations, loss[leader])) {
            cancelled = true;
            break;
        }
        if (history.size() > 40 && history[history.size() - 41] - history.back() < 1e-5) break;
    }
    best = population[leader];
    return loss[leader];
}

// Coordinate search with shrinking steps: removes what the stochastic search leaves.
inline double Polish(const Problem& problem, std::vector<double>& x) {
    const std::vector<Slot>& slots = problem.Slots();
    const size_t dim = problem.Dimensions();
    std::vector<double> lo(dim), hi(dim), step(dim);
    for (size_t k = 0; k < slots.size(); ++k) {
        for (size_t j = 0; j < 3; ++j) {
            lo[3 * k + j] = slots[k].lo[j];
            hi[3 * k + j] = slots[k].hi[j];
            step[3 * k + j] = 0.02 * (hi[3 * k + j] - lo[3 * k + j]);
        }
    }
    double best = problem.Loss(x.data());
    for (int sweep = 0; sweep < 400; ++sweep) {
        bool improved = false;
        for (size_t j = 0; j < dim; ++j) {
            if (step[j] <= 0.0) continue;
            for (const double direction : {1.0, -1.0}) {
                const double old = x[j];
                x[j] = std::clamp(old + direction * step[j], lo[j], hi[j]);
                const double l = problem.Loss(x.data());
                if (l < best - 1e-12) {
                    best = l;
                    improved = true;
                    break;
                }
                x[j] = old;
            }
        }
        if (improved) continue;
        bool alive = false;
        for (size_t j = 0; j < dim; ++j) {
            step[j] *= 0.5;
            if (step[j] > 1e-4 * (hi[j] - lo[j])) alive = true;
            else step[j] = 0.0;
        }
        if (!alive) break;
    }
    return best;
}

// Orders the final bank for display and for the engine: high-pass and low shelf first, peaks in the middle, low-pass
// and high shelf last.
inline int Rank(const MaximusPeqFilter& f) {
    if (f.type == MAXIMUS_PEQ_HIGH_PASS || f.type == MAXIMUS_PEQ_LOW_SHELF) return 0;
    return f.type == MAXIMUS_PEQ_LOW_PASS || f.type == MAXIMUS_PEQ_HIGH_SHELF ? 2 : 1;
}

} // namespace detail

// ---- Preamp, evaluation and the optimizer entry point -----------------------------------------------------------

// Gain of the preamp that keeps the corrected signal under 0 dBFS: minus the highest point of the filters.
// The peak is searched on a 96 points per octave grid, then each local maximum is refined with a golden-section search
// so a narrow boost between grid points is not missed. The result is rounded up to a tenth of a dB.
inline void ApplyAutoPreamp(MaximusParametricEq& eq, double fs) {
    const double hi = std::min(20000.0, fs * (0.5 - 1e-9));
    if (!(hi > 20.0)) {
        eq.preamp_tenths = 0;
        return;
    }
    const auto response = [&](double hz) {
        double db = 0.0;
        for (int i = 0; i < eq.count; ++i)
            if (!maximus_peq::is_identity(eq.filter[i])) db += maximus_peq::magnitude_db(maximus_peq::design(eq.filter[i], fs), hz, fs);
        return db;
    };
    std::vector<double> grid = detail::LogGrid(20.0, hi, 96);
    for (int i = 0; i < eq.count; ++i) {
        const double center = eq.filter[i].hz;
        if (center >= 20.0 && center <= hi) grid.push_back(center);
    }
    std::sort(grid.begin(), grid.end());
    grid.erase(std::unique(grid.begin(), grid.end()), grid.end());

    std::vector<double> values;
    values.reserve(grid.size());
    double peak = 0.0;
    for (const double hz : grid) {
        values.push_back(response(hz));
        peak = std::max(peak, values.back());
    }
    for (size_t i = 1; i + 1 < grid.size(); ++i) {
        if (values[i] < values[i - 1] || values[i] < values[i + 1]) continue;
        double left = std::log(grid[i - 1]), right = std::log(grid[i + 1]);
        constexpr double ratio = 0.6180339887498948482;
        double x1 = right - ratio * (right - left), x2 = left + ratio * (right - left);
        double y1 = response(std::exp(x1)), y2 = response(std::exp(x2));
        for (int iteration = 0; iteration < 40; ++iteration) {
            if (y1 < y2) {
                left = x1;
                x1 = x2;
                y1 = y2;
                x2 = left + ratio * (right - left);
                y2 = response(std::exp(x2));
            } else {
                right = x2;
                x2 = x1;
                y2 = y1;
                x1 = right - ratio * (right - left);
                y1 = response(std::exp(x1));
            }
        }
        peak = std::max({peak, y1, y2});
    }
    eq.preamp_tenths = std::clamp(-static_cast<int>(std::ceil(peak * 10.0 - 1e-9)), maximus_peq::kMinPreampTenths, 0);
}

// Deviation from the target of the measurement alone and with `eq`, over the range [lo, hi].
inline void Evaluate(const Curve& measurement, const Curve* custom, Settings settings, const MaximusParametricEq& eq,
                     double lo, double hi, double& before, double& after) {
    Normalize(settings);
    const detail::Grid grid = detail::MakeGrid(measurement, custom, settings, lo, hi);
    const auto deviation = [&](bool corrected) {
        double sum = 0.0, squares = 0.0;
        for (size_t i = 0; i < grid.hz.size(); ++i) {
            const double e = grid.residual[i] + (corrected ? maximus_peq::response_db(eq, grid.hz[i], settings.fs) : 0.0);
            sum += e;
            squares += e * e;
        }
        const double n = static_cast<double>(grid.hz.size());
        return std::sqrt(std::max(0.0, squares / n - (sum / n) * (sum / n)));
    };
    before = deviation(false);
    after = deviation(true);
}

// Runs the whole fit: validates the input, restricts the range to what both curves and the sampling rate cover, seeds,
// searches, polishes, rounds the filters to the integer units of the settings record, drops identity filters, sorts
// them and sets the preamp. Blocking and CPU heavy: call it from a worker thread; progress may cancel it.
inline Status Optimize(const Curve& measurement, const Curve* custom, Settings settings, Result& result, const Progress& progress = {}) {
    result = {};
    Normalize(settings);
    if (!Valid(measurement)) return Status::TooFewPoints;
    const bool useCustom = settings.target == Target::Custom;
    if (useCustom && (!custom || !Valid(*custom))) return Status::NoCustomTarget;
    double lo = std::max(settings.min_hz, measurement.hz.front());
    double hi = std::min({settings.max_hz, measurement.hz.back(), 0.45 * settings.fs, 20000.0});
    if (useCustom) {
        lo = std::max(lo, custom->hz.front());
        hi = std::min(hi, custom->hz.back());
    }
    if (!(hi >= 2.0 * lo)) return Status::RangeTooNarrow;
    result.lo_hz = lo;
    result.hi_hz = hi;

    detail::Problem problem(detail::MakeSlots(settings, lo, hi), detail::MakeGrid(measurement, useCustom ? custom : nullptr, settings, lo, hi), settings.fs);
    std::vector<double> x = detail::Seed(problem, settings.fs);
    bool cancelled = false;
    detail::Search(problem, x, settings.effort, progress, cancelled);
    if (cancelled) return Status::Cancelled;
    detail::Polish(problem, x);
    if (progress) progress(settings.effort, settings.effort, problem.Loss(x.data()));

    MaximusParametricEq eq{};
    eq.enabled = 1;
    const std::vector<detail::Slot>& slots = problem.Slots();
    for (size_t k = 0; k < slots.size(); ++k) {
        MaximusPeqFilter f{};
        f.type = static_cast<uint16_t>(slots[k].type);
        f.hz = static_cast<uint32_t>(std::clamp(std::lround(std::exp(x[3 * k])), 1L * maximus_peq::kMinHz, 1L * maximus_peq::kMaxHz));
        f.q_hundredths = static_cast<uint16_t>(std::clamp(std::lround(std::exp(x[3 * k + 1]) * 100.0), 1L * maximus_peq::kMinQHundredths, 1L * maximus_peq::kMaxQHundredths));
        if (maximus_peq::uses_gain(f.type))
            f.gain_tenths = static_cast<int16_t>(std::clamp(std::lround(x[3 * k + 2] * 10.0), 1L * maximus_peq::kMinGainTenths, 1L * maximus_peq::kMaxGainTenths));
        if (maximus_peq::is_identity(f)) continue;
        eq.filter[eq.count++] = f;
    }
    std::stable_sort(eq.filter, eq.filter + eq.count, [](const MaximusPeqFilter& a, const MaximusPeqFilter& b) {
        return detail::Rank(a) != detail::Rank(b) ? detail::Rank(a) < detail::Rank(b) : a.hz < b.hz;
    });
    ApplyAutoPreamp(eq, settings.fs);
    result.eq = eq;
    Evaluate(measurement, useCustom ? custom : nullptr, settings, eq, lo, hi, result.deviation_before, result.deviation_after);
    result.generations = settings.effort;
    return eq.count == 0 && eq.preamp_tenths == 0 ? Status::NoCorrection : Status::Ok;
}

// ---- Equalizer APO text import and export -----------------------------------------------------------------------

// Equalizer APO text (the format of the AutoEQ results, also read by Peace and many players).
inline std::string ExportEqualizerApo(const MaximusParametricEq& eq) {
    std::string text = "Preamp: " + detail::Fixed(eq.preamp_tenths / 10.0, 1) + " dB\r\n";
    for (int i = 0; i < eq.count; ++i) {
        const MaximusPeqFilter& f = eq.filter[i];
        const char* name = f.type == MAXIMUS_PEQ_LOW_SHELF ? "LSC" : f.type == MAXIMUS_PEQ_HIGH_SHELF ? "HSC"
                         : f.type == MAXIMUS_PEQ_HIGH_PASS ? "HPQ" : f.type == MAXIMUS_PEQ_LOW_PASS ? "LPQ" : "PK";
        text += "Filter " + std::to_string(i + 1) + ": ON " + name + " Fc " + std::to_string(f.hz) + " Hz";
        if (maximus_peq::uses_gain(f.type)) text += " Gain " + detail::Fixed(f.gain_tenths / 10.0, 1) + " dB";
        text += " Q " + detail::Fixed(f.q_hundredths / 100.0, 2) + "\r\n";
    }
    return text;
}

// Reads the same text: filters of the types PK, PEQ, LS, LSC, HS, HSC, HP, HPQ, LP and LPQ (Q or bandwidth in octaves);
// "OFF" filters, other types and the filters beyond the capacity are counted as ignored. Without a "Preamp" line the
// preamp is computed.
inline bool ImportEqualizerApo(std::string_view text, MaximusParametricEq& eq, ImportReport* report = nullptr, double fs = 48000.0) {
    ImportReport local;
    MaximusParametricEq out{};
    out.enabled = 1;
    bool preamp = false;
    if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    std::string plain;
    if (std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
        plain = detail::PlainSpaces(text);
        text = plain;
    }
    size_t position = 0;
    const auto lower = [](std::string_view s) { // ASCII only: the bytes of UTF-8 text must stay as they are, whatever the C locale
        std::string out(s);
        for (char& c : out)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return out;
    };
    // Values far outside any supported range are pulled back before the rounding, which is undefined beyond the range of long.
    const auto bounded = [](double v) { return std::clamp(v, -1.0e6, 1.0e6); };
    while (position < text.size()) {
        const std::string line = lower(detail::Trim(detail::NextLine(text, position)));
        std::vector<std::string_view> tokens;
        for (size_t i = 0; i < line.size();) {
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            const size_t start = i;
            while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
            if (i > start) tokens.emplace_back(line.data() + start, i - start);
        }
        if (tokens.empty()) continue;
        if (tokens[0].starts_with("preamp")) {
            for (size_t i = 1; i < tokens.size(); ++i) {
                double db = 0.0;
                if (!detail::Quantity(tokens[i], db)) continue;
                db = bounded(db);
                out.preamp_tenths = std::clamp(static_cast<int>(std::lround(db * 10.0)), maximus_peq::kMinPreampTenths, maximus_peq::kMaxPreampTenths);
                if (out.preamp_tenths != static_cast<int>(std::lround(db * 10.0))) ++local.adjusted;
                preamp = true;
                break;
            }
            continue;
        }
        if (!tokens[0].starts_with("filter")) continue;
        size_t at = 1;
        while (at < tokens.size() && tokens[at] != "on" && tokens[at] != "off" && at < 3) ++at;
        if (at < tokens.size() && tokens[at] == "off") continue;
        if (at >= tokens.size() || tokens[at] != "on" || at + 1 >= tokens.size()) { ++local.ignored; continue; }
        const std::string_view kind = tokens[at + 1];
        int type = -1;
        if (kind == "pk" || kind == "peq") type = MAXIMUS_PEQ_PEAK;
        else if (kind == "ls" || kind == "lsc") type = MAXIMUS_PEQ_LOW_SHELF;
        else if (kind == "hs" || kind == "hsc") type = MAXIMUS_PEQ_HIGH_SHELF;
        else if (kind == "hp" || kind == "hpq") type = MAXIMUS_PEQ_HIGH_PASS;
        else if (kind == "lp" || kind == "lpq") type = MAXIMUS_PEQ_LOW_PASS;
        double hz = 0.0, gain = 0.0, q = type == MAXIMUS_PEQ_PEAK ? 1.0 : maximus_peq::kButterworthQ;
        bool haveHz = false;
        for (size_t i = at + 2; i + 1 < tokens.size() && type >= 0; ++i) {
            double value = 0.0;
            if (tokens[i] == "fc" && detail::Quantity(tokens[i + 1], value)) { hz = bounded(value); haveHz = true; }
            else if (tokens[i] == "gain" && detail::Quantity(tokens[i + 1], value)) gain = bounded(value);
            else if (tokens[i] == "q" && detail::Quantity(tokens[i + 1], value)) q = bounded(value);
            else if (tokens[i] == "bw" && i + 2 < tokens.size() && tokens[i + 1] == "oct" && detail::Number(tokens[i + 2], value) && value > 0.0) {
                const double span = std::exp2(std::clamp(value, 0.001, 24.0));
                q = std::sqrt(span) / (span - 1.0);
            }
        }
        if (type < 0 || !haveHz || out.count >= MAXIMUS_PEQ_MAX_FILTERS) { ++local.ignored; continue; }
        MaximusPeqFilter f{};
        f.type = static_cast<uint16_t>(type);
        const long fc = std::lround(hz), qh = std::lround(q * 100.0), gt = std::lround(gain * 10.0);
        f.hz = static_cast<uint32_t>(std::clamp(fc, 1L * maximus_peq::kMinHz, 1L * maximus_peq::kMaxHz));
        f.q_hundredths = static_cast<uint16_t>(std::clamp(qh, 1L * maximus_peq::kMinQHundredths, 1L * maximus_peq::kMaxQHundredths));
        if (maximus_peq::uses_gain(type)) f.gain_tenths = static_cast<int16_t>(std::clamp(gt, 1L * maximus_peq::kMinGainTenths, 1L * maximus_peq::kMaxGainTenths));
        if (static_cast<long>(f.hz) != fc || f.q_hundredths != qh || (maximus_peq::uses_gain(type) && f.gain_tenths != gt)) ++local.adjusted;
        out.filter[out.count++] = f;
    }
    local.filters = out.count;
    local.preamp = preamp;
    if (!preamp) ApplyAutoPreamp(out, fs);
    if (report) *report = local;
    if (out.count == 0 || !maximus_peq::valid(out)) return false;
    eq = out;
    return true;
}

} // namespace maximus_autoeq

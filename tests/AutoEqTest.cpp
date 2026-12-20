// Offline checks of Auto EQ: reading a measurement, fitting the filters (accuracy, bounds, models, targets, range,
// determinism, cancelling), the preamp, the Equalizer APO text, and the storage of the correction in the registry. The
// registry part runs on private hives: the real settings are never written.
#include <windows.h>

#include "AutoEq.h"
#include "AutoEqMeasurement.h"
#include "AutoEqWorkflow.h"
#include "EqualizerSettings.h"
#include "MaximusRoom.h"
#include "MaximusSettings.h"
#include "Network.h"
#include "ParametricEqSettings.h"
#include "PrivateRegistry.h"
#include "StudioCore.h"
#include "UnicodeText.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace {
namespace ae = maximus_autoeq;
namespace peq = maximus_peq;

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

// Measured values, shown when MAXIMUS_TEST_VERBOSE is set.
void Note(const char* format, ...) {
    if (!std::getenv("MAXIMUS_TEST_VERBOSE")) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(stdout, format, args);
    va_end(args);
    std::fputc('\n', stdout);
}

void Expect(bool ok, const char* what, const char* format, ...) {
    if (ok) return;
    char detail[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(detail, sizeof(detail), format, args);
    va_end(args);
    std::fprintf(stderr, "FAIL: %s (%s)\n", what, detail);
    ++g_failures;
}

constexpr double kFs = 48000.0;

MaximusPeqFilter Filter(int type, unsigned hz, double q, double gain_db) {
    MaximusPeqFilter f{};
    f.type = static_cast<uint16_t>(type);
    f.hz = hz;
    f.q_hundredths = static_cast<uint16_t>(std::lround(q * 100.0));
    f.gain_tenths = peq::uses_gain(type) ? static_cast<int16_t>(std::lround(gain_db * 10.0)) : int16_t{0};
    return f;
}

MaximusParametricEq Eq(std::initializer_list<MaximusPeqFilter> filters, int preamp_tenths = 0) {
    MaximusParametricEq eq{};
    eq.enabled = 1;
    eq.preamp_tenths = preamp_tenths;
    for (const MaximusPeqFilter& f : filters) eq.filter[eq.count++] = f;
    return eq;
}

bool Same(const MaximusParametricEq& a, const MaximusParametricEq& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

// A response sampled like a measurement: 24 points per octave, with a little deterministic jitter.
ae::Curve Measure(const std::function<double(double)>& level, double lo = 20.0, double hi = 20000.0, double jitter = 0.08) {
    ae::Curve curve;
    for (double hz = lo; hz <= hi * 1.0001; hz *= std::exp2(1.0 / 24.0)) {
        curve.hz.push_back(hz);
        curve.db.push_back(level(hz) + jitter * std::sin(hz * 0.37));
    }
    return curve;
}

double ResponseNoPreamp(const MaximusParametricEq& eq, double hz) {
    MaximusParametricEq bare = eq;
    bare.preamp_tenths = 0;
    return peq::response_db(bare, hz, kFs);
}

ae::Settings Quick(int effort = 120) {
    ae::Settings s;
    s.effort = effort;
    return s;
}

std::string Table(const std::function<double(double)>& level, const char* separator, bool comma, bool header) {
    std::string text;
    if (header) text += std::string("Freq(Hz)") + separator + "SPL(dB)\r\n";
    for (double hz = 20.0; hz < 20000.0; hz *= 1.3) {
        char row[96];
        std::snprintf(row, sizeof(row), "%.2f%s%.3f\r\n", hz, separator, level(hz));
        std::string line = row;
        if (comma) {
            for (char& c : line) {
                if (c == '.') c = ',';
            }
        }
        text += line;
    }
    return text;
}

void Parsing() {
    const auto shape = [](double hz) { return 3.0 * std::sin(std::log2(hz)) - 1.0; };
    ae::Curve ref;
    ae::ParseReport report;
    const std::string comma = Table(shape, ",", false, true);
    Check(ae::ParseCurve(comma, ref, &report), "a comma separated table with a header is read");
    Expect(report.skipped == 1 && report.points >= 20, "the header is the only skipped line", "points %zu, skipped %zu", report.points, report.skipped);
    bool sorted = true, exact = true;
    for (size_t i = 0; i < ref.hz.size(); ++i) {
        sorted = sorted && (i == 0 || ref.hz[i] > ref.hz[i - 1]);
        exact = exact && std::abs(ref.db[i] - shape(ref.hz[i])) < 0.003;
    }
    Check(sorted && exact, "the values are the ones of the table");

    struct Format { const char* name; std::string text; };
    const Format formats[] = {
        {"tab", Table(shape, "\t", false, false)},
        {"semicolon with decimal commas", Table(shape, ";", true, true)},
        {"blanks with decimal commas", Table(shape, " ", true, false)},
        {"comma and blank", Table(shape, ", ", false, false)},
        {"REW export", "* Measurement data measured by REW\r\n* Freq(Hz), SPL(dB), Phase(degrees)\r\n" + Table(shape, ", ", false, false)},
        {"byte order mark", "\xEF\xBB\xBF" + Table(shape, ",", false, true)},
        {"comments", "# comment\r\n// comment\r\n" + Table(shape, "\t", false, false)},
    };
    for (const Format& format : formats) {
        ae::Curve read;
        const bool ok = ae::ParseCurve(format.text, read);
        double worst = 0.0;
        const size_t n = std::min(read.hz.size(), ref.hz.size());
        for (size_t i = 0; i < n; ++i) worst = std::max({worst, std::abs(read.db[i] - ref.db[i]), std::abs(read.hz[i] - ref.hz[i])});
        Expect(ok && read.hz.size() == ref.hz.size() && worst < 1e-9, "the format gives the same curve", "%s: %zu points, worst %.6f", format.name, read.hz.size(), worst);
    }

    ae::Curve three;
    Check(ae::ParseCurve("20 -3 10\n100 0 20\n200 1 30\n400 2 40\n800 3 50\n1600 4 60\n3200 5 70\n6400 6 80\n", three) && three.hz.size() == 8 &&
              three.db[1] == 0.0 && three.db[7] == 6.0,
          "further columns (phase) are ignored");

    ae::Curve messy;
    ae::ParseReport messyReport;
    const bool ok = ae::ParseCurve("1000 5\n20 1\n20 3\nabc def\n0 5\n-10 3\nnan 4\n50 inf\n100 2\n200 2\n400 2\n800 2\n3200 2\n6400 2\n12800 2\n", messy, &messyReport);
    Check(ok && messy.hz.size() == 9, "unsorted rows are sorted, repeated frequencies merged and invalid rows dropped");
    Check(messy.hz.front() == 20.0 && messy.db.front() == 2.0, "repeated frequencies are averaged");
    Expect(messyReport.skipped == 5, "invalid rows are counted", "%zu", messyReport.skipped);

    ae::Curve few;
    Check(!ae::ParseCurve("20 1\n40 2\n80 3\n", few) && !ae::ParseCurve("", few) && !ae::ParseCurve("just text\nand more text\n", few),
          "too few points is a failure");
}

void Interpolation() {
    ae::Curve c;
    c.hz = {100.0, 400.0};
    c.db = {0.0, 6.0};
    Check(std::abs(ae::Interpolate(c, 200.0) - 3.0) < 1e-9, "interpolation is linear in dB over the log frequency");
    Check(ae::Interpolate(c, 10.0) == 0.0 && ae::Interpolate(c, 9000.0) == 6.0, "beyond the ends the level is held");
}

void SampledResponse() {
    namespace m = maximus_studio::measurement;
    const auto bands = m::Bands(48000, 22050);
    Check(bands.back() == 8000 && bands == m::Bands(22050, 48000), "both endpoints limit the test bands");
    constexpr size_t delay = 7319;
    const size_t first = m::kLead + m::kMarker + m::kGap;
    std::vector<float> raw(delay + first + bands.size() * m::kStep + m::kRate);
    for (size_t i = delay; i < raw.size(); ++i) {
        const auto t = i - delay;
        const auto band = t < first ? 0 : (t - first) / m::kStep;
        const float gain = band < bands.size() && bands[band] >= 1000 ? 0.5f : 1.0f;
        raw[i] = gain * m::Stimulus(t, bands) + 0.00001f * std::sin(i * 0.7f);
    }
    ae::Curve curve;
    const bool ok = m::Analyze(raw, bands, curve) == m::Take::Ok && curve.hz == bands;
    Check(ok, "a delayed stepped-tone recording synchronizes to the pilot and retains the measured bands");
    if (ok) {
        for (size_t i = 0; i < bands.size(); ++i)
            Check(std::abs(curve.db[i] - curve.db.front() + (bands[i] >= 1000 ? 6.0206 : 0.0)) < 0.12,
                  "measured relative levels recover a 6 dB step within 0.12 dB");
    }
    raw.back() = 1.0f;
    Check(m::Analyze(raw, bands, curve) == m::Take::Clipped, "clipped acquisition cannot become a measurement");
    raw.back() = 0;
    std::fill_n(raw.begin() + delay + first + 6 * m::kStep, m::kStep, 0.f);
    Check(m::Analyze(raw, bands, curve) == m::Take::PoorSignal, "an interior missing band is not silently interpolated");
    std::ranges::fill(raw, 0.f);
    Check(m::Analyze(raw, bands, curve) == m::Take::NoReference, "silence is not a flat response");
}

void CheckBounds(const MaximusParametricEq& eq, const ae::Settings& s, double lo, double hi, const char* what) {
    Expect(peq::valid(eq) && eq.enabled == 1, "the result is a valid, enabled record", "%s", what);
    Expect(eq.count <= s.filters, "the number of filters is respected", "%s: %d > %d", what, eq.count, s.filters);
    for (int i = 0; i < eq.count; ++i) {
        const MaximusPeqFilter& f = eq.filter[i];
        const double q = f.q_hundredths / 100.0, gain = f.gain_tenths / 10.0;
        bool ok = true;
        switch (f.type) {
        case MAXIMUS_PEQ_PEAK:
            ok = f.hz >= lo - 1 && f.hz <= hi + 1 && q >= s.min_q - 0.006 && q <= s.max_q + 0.006;
            break;
        case MAXIMUS_PEQ_HIGH_PASS:
            ok = f.hz >= 20 && f.hz <= std::max(30.0, 1.5 * lo) + 1 && f.q_hundredths == 71;
            break;
        case MAXIMUS_PEQ_LOW_PASS:
            ok = f.hz >= 0.7 * hi - 1 && f.hz <= 1.5 * hi + 1 && f.q_hundredths == 71;
            break;
        default:
            ok = q >= 0.5 - 0.006 && q <= 1.0 + 0.006;
            break;
        }
        if (peq::uses_gain(f.type)) ok = ok && gain >= s.min_gain_db - 0.051 && gain <= s.max_gain_db + 0.051;
        Expect(ok, "a filter stays inside the bounds", "%s: filter %d type %u %u Hz Q %.2f gain %.1f", what, i, static_cast<unsigned>(f.type), f.hz, q, gain);
    }
}

// The measured level is the opposite of a known correction: the optimum is that correction.
void Accuracy() {
    const MaximusParametricEq truth = Eq({Filter(MAXIMUS_PEQ_PEAK, 125, 2.0, -6.0), Filter(MAXIMUS_PEQ_PEAK, 1000, 1.5, -4.0),
                                          Filter(MAXIMUS_PEQ_PEAK, 4000, 2.0, 2.5)});
    const ae::Curve measurement = Measure([&](double hz) { return -peq::response_db(truth, hz, kFs); });
    const ae::Settings settings = Quick();
    ae::Result result;
    Check(ae::Optimize(measurement, nullptr, settings, result) == ae::Status::Ok, "a measurement is fitted");
    Note("fit deviation %.3f -> %.3f dB; filters=%d", result.deviation_before, result.deviation_after, result.eq.count);
    Expect(result.deviation_before > 1.5, "the measurement differs from the target", "%.2f dB", result.deviation_before);
    Expect(result.deviation_after < 0.35, "the fit comes close to the target", "%.3f dB", result.deviation_after);
    CheckBounds(result.eq, settings, result.lo_hz, result.hi_hz, "accuracy");
    Expect(std::abs(result.lo_hz - 60.0) < 1e-9 && std::abs(result.hi_hz - 16000.0) < 1e-6, "the fitted range is the one asked", "%.1f-%.1f", result.lo_hz, result.hi_hz);

    // What was optimized is what the engine plays: the loss of the search equals the deviation of the stored filters.
    ae::detail::Slot slot;
    std::vector<ae::detail::Slot> slots;
    std::vector<double> x;
    for (int i = 0; i < result.eq.count; ++i) {
        const MaximusPeqFilter& f = result.eq.filter[i];
        slot.type = f.type;
        slots.push_back(slot);
        x.push_back(std::log(static_cast<double>(f.hz)));
        x.push_back(std::log(f.q_hundredths / 100.0));
        x.push_back(f.gain_tenths / 10.0);
    }
    const ae::detail::Problem problem(slots, ae::detail::MakeGrid(measurement, nullptr, settings, result.lo_hz, result.hi_hz), kFs);
    Expect(std::abs(problem.Loss(x.data()) - result.deviation_after) < 1e-6, "the search and the drawn response agree",
           "%.9f against %.9f", problem.Loss(x.data()), result.deviation_after);

    ae::Result again;
    ae::Optimize(measurement, nullptr, settings, again);
    Check(Same(result.eq, again.eq) && result.deviation_after == again.deviation_after, "the same measurement and settings give the same filters");

    // A flat measurement against a flat target needs nothing.
    const ae::Curve flat = Measure([](double) { return 0.0; }, 20.0, 20000.0, 0.0);
    ae::Result nothing;
    Check(ae::Optimize(flat, nullptr, settings, nothing) == ae::Status::NoCorrection && peq::is_off(nothing.eq) &&
              nothing.deviation_before < 1e-9 && nothing.deviation_after < 1e-9,
          "a response that already is the target reports that no correction is needed");

    // More filters and more effort never fit worse than a single filter.
    ae::Settings one = settings;
    one.filters = 1;
    ae::Result single;
    ae::Optimize(measurement, nullptr, one, single);
    Expect(single.eq.count <= 1 && single.deviation_after > result.deviation_after, "seven filters fit better than one", "%.3f against %.3f", result.deviation_after, single.deviation_after);
}

void Models() {
    const ae::Curve tilt = Measure([](double hz) { return -3.0 * std::log2(hz / 1000.0) + 4.0 * std::exp(-std::pow(std::log2(hz / 2500.0), 2.0)); });
    ae::Settings s = Quick();
    s.min_hz = 20.0;
    s.max_hz = 10000.0;
    s.model = ae::Model::HighPassPeakingLowPass;
    s.filters = 5;
    ae::Result hpLp;
    Check(ae::Optimize(tilt, nullptr, s, hpLp) == ae::Status::Ok, "the high-pass, peaking and low-pass model runs");
    CheckBounds(hpLp.eq, s, hpLp.lo_hz, hpLp.hi_hz, "hp-pk-lp");
    Check(hpLp.eq.count >= 2 && hpLp.eq.filter[0].type == MAXIMUS_PEQ_HIGH_PASS && hpLp.eq.filter[hpLp.eq.count - 1].type == MAXIMUS_PEQ_LOW_PASS,
          "it starts with the high-pass and ends with the low-pass");
    int peaking = 0;
    for (int i = 0; i < hpLp.eq.count; ++i) peaking += hpLp.eq.filter[i].type == MAXIMUS_PEQ_PEAK;
    Expect(peaking <= 3, "the filters of the model are counted in the total", "%d peaking filters", peaking);

    s.model = ae::Model::HighPassPeaking;
    s.filters = 4;
    ae::Result hp;
    ae::Optimize(tilt, nullptr, s, hp);
    CheckBounds(hp.eq, s, hp.lo_hz, hp.hi_hz, "hp-pk");
    Check(hp.eq.count >= 1 && hp.eq.filter[0].type == MAXIMUS_PEQ_HIGH_PASS, "the high-pass comes first");
    for (int i = 0; i < hp.eq.count; ++i) Check(hp.eq.filter[i].type != MAXIMUS_PEQ_LOW_PASS, "the model without a low-pass has none");

    s.model = ae::Model::ShelvesPeaking;
    s.filters = 5;
    ae::Result shelves;
    ae::Optimize(tilt, nullptr, s, shelves);
    CheckBounds(shelves.eq, s, shelves.lo_hz, shelves.hi_hz, "ls-pk-hs");
    bool low = false, high = false;
    for (int i = 0; i < shelves.eq.count; ++i) {
        low = low || shelves.eq.filter[i].type == MAXIMUS_PEQ_LOW_SHELF;
        high = high || shelves.eq.filter[i].type == MAXIMUS_PEQ_HIGH_SHELF;
    }
    Check(low && high, "a tilted response gets both shelves");
    Expect(shelves.deviation_after < shelves.deviation_before * 0.3, "the shelves correct the tilt", "%.2f to %.2f dB", shelves.deviation_before, shelves.deviation_after);

    // Fewer slots than the model needs: the model is given what it needs.
    s.model = ae::Model::HighPassPeakingLowPass;
    s.filters = 1;
    ae::Result tiny;
    Check(ae::Optimize(tilt, nullptr, s, tiny) == ae::Status::Ok && tiny.eq.count <= 3 && tiny.eq.count >= 2, "a model with too few filters is raised to its minimum");
}

void Targets() {
    const ae::Curve flat = Measure([](double) { return 0.0; });
    ae::Settings s = Quick(200);
    s.target = ae::Target::HouseCurve;
    ae::Result house;
    Check(ae::Optimize(flat, nullptr, s, house) == ae::Status::Ok, "a flat response is fitted to the house curve");
    const double tilt = ResponseNoPreamp(house.eq, 125.0) - ResponseNoPreamp(house.eq, 8000.0);
    Note("house deviation %.3f -> %.3f dB; tilt %.3f dB", house.deviation_before, house.deviation_after, tilt);
    Expect(std::abs(tilt - 4.8) < 1.0, "the correction leans like the target", "%.2f dB between 125 Hz and 8 kHz, expected 4.8", tilt);
    Expect(house.deviation_after < 0.8 && house.deviation_before > 1.5, "the house curve is approached", "%.2f to %.2f dB", house.deviation_before, house.deviation_after);

    s.target = ae::Target::Flat;
    s.bass_db = 6.0;
    ae::Result bass;
    ae::Optimize(flat, nullptr, s, bass);
    const double lift = ResponseNoPreamp(bass.eq, 70.0) - ResponseNoPreamp(bass.eq, 2000.0);
    Note("bass deviation %.3f -> %.3f dB; lift %.3f dB", bass.deviation_before, bass.deviation_after, lift);
    Expect(lift > 3.5 && bass.deviation_after < bass.deviation_before * 0.5, "a bass offset lifts the low end against the rest", "%.2f dB, %.2f to %.2f", lift, bass.deviation_before, bass.deviation_after);

    s.bass_db = 0.0;
    s.treble_db = -6.0;
    ae::Result treble;
    ae::Optimize(flat, nullptr, s, treble);
    const double fall = ResponseNoPreamp(treble.eq, 1000.0) - ResponseNoPreamp(treble.eq, 14000.0);
    Note("treble deviation %.3f -> %.3f dB; fall %.3f dB", treble.deviation_before, treble.deviation_after, fall);
    Expect(fall > 3.5 && treble.deviation_after < treble.deviation_before * 0.5, "a treble offset lowers the high end", "%.2f dB", fall);

    s.treble_db = 0.0;
    s.target = ae::Target::Custom;
    const ae::Curve custom = Measure([](double hz) { return 4.0 * std::exp(-std::pow(std::log2(hz / 3000.0) / 0.8, 2.0)); }, 20.0, 20000.0, 0.0);
    ae::Result target;
    Check(ae::Optimize(flat, &custom, s, target) == ae::Status::Ok, "a flat response is fitted to a target curve");
    Note("custom deviation %.3f -> %.3f dB", target.deviation_before, target.deviation_after);
    Expect(target.deviation_after < target.deviation_before * 0.35, "the custom target is approached", "%.2f to %.2f dB", target.deviation_before, target.deviation_after);

    ae::Result none;
    Check(ae::Optimize(flat, nullptr, s, none) == ae::Status::NoCustomTarget, "a custom target needs its curve");
}

void Ranges() {
    const ae::Curve tight = Measure([](double hz) { return 5.0 * std::exp(-std::pow(std::log2(hz / 900.0) / 0.5, 2.0)); }, 100.0, 8000.0);
    ae::Settings s = Quick();
    s.min_hz = 20.0;
    s.max_hz = 20000.0;
    ae::Result result;
    Check(ae::Optimize(tight, nullptr, s, result) == ae::Status::Ok, "a measurement that is narrower than the range is fitted");
    Expect(result.lo_hz == tight.hz.front() && result.hi_hz == tight.hz.back(), "the range follows the measurement", "%.1f-%.1f", result.lo_hz, result.hi_hz);
    CheckBounds(result.eq, s, result.lo_hz, result.hi_hz, "tight range");
    Expect(result.deviation_after < result.deviation_before * 0.25, "the peak is flattened", "%.2f to %.2f dB", result.deviation_before, result.deviation_after);

    const ae::Curve narrow = Measure([](double) { return 0.0; }, 500.0, 900.0);
    ae::Result none;
    Check(ae::Optimize(narrow, nullptr, Quick(), none) == ae::Status::RangeTooNarrow, "less than an octave of data cannot be fitted");
    ae::Curve few;
    few.hz = {100.0, 200.0};
    few.db = {0.0, 1.0};
    Check(ae::Optimize(few, nullptr, Quick(), none) == ae::Status::TooFewPoints, "two points cannot be fitted");

    ae::Settings wild = Quick(40);
    wild.min_hz = std::numeric_limits<double>::quiet_NaN();
    wild.max_hz = 1e9;
    wild.min_q = 99.0;
    wild.max_gain_db = 400.0;
    wild.filters = 1000;
    wild.effort = -3;
    ae::Result survived;
    const ae::Curve wide = Measure([](double hz) { return 3.0 * std::sin(std::log2(hz)); });
    Check(ae::Optimize(wide, nullptr, wild, survived) == ae::Status::Ok && peq::valid(survived.eq), "absurd settings are brought back to valid ones");
}

void Progress() {
    const ae::Curve measurement = Measure([](double hz) { return 4.0 * std::sin(std::log2(hz) * 1.3); });
    ae::Settings s = Quick(60);
    int last = 0, calls = 0, total = 0;
    bool increasing = true;
    ae::Result result;
    const auto status = ae::Optimize(measurement, nullptr, s, result, [&](int step, int steps, double deviation) {
        increasing = increasing && step >= last && std::isfinite(deviation) && deviation >= 0.0;
        last = step;
        total = steps;
        ++calls;
        return true;
    });
    Check(status == ae::Status::Ok && increasing && calls >= 2, "progress is reported with increasing steps");
    Expect(total == 60 && last == 60, "and ends on the last step", "%d of %d", last, total);

    int seen = 0;
    ae::Result cancelled;
    const auto stopped = ae::Optimize(measurement, nullptr, s, cancelled, [&](int, int, double) { return ++seen < 3; });
    Check(stopped == ae::Status::Cancelled && seen == 3, "a search stops when asked");
    Check(peq::is_off(cancelled.eq), "a cancelled search leaves no filters");
}

void Preamp() {
    MaximusParametricEq boost = Eq({Filter(MAXIMUS_PEQ_PEAK, 1000, 1.0, 6.0)});
    ae::ApplyAutoPreamp(boost, kFs);
    double peak = -1000.0;
    for (double hz = 20.0; hz < 20000.0; hz *= 1.01) peak = std::max(peak, peq::response_db(boost, hz, kFs));
    Expect(boost.preamp_tenths <= -60 && boost.preamp_tenths >= -62 && peak <= 0.005 && peak > -0.25, "the preamp takes back the highest boost",
           "preamp %d, highest point %.3f dB", boost.preamp_tenths, peak);

    MaximusParametricEq cut = Eq({Filter(MAXIMUS_PEQ_PEAK, 1000, 1.0, -6.0)}, -50);
    ae::ApplyAutoPreamp(cut, kFs);
    Expect(cut.preamp_tenths == 0, "cuts alone need no preamp", "preamp %d", cut.preamp_tenths);

    MaximusParametricEq stacked{};
    stacked.enabled = 1;
    for (int i = 0; i < 16; ++i) stacked.filter[stacked.count++] = Filter(MAXIMUS_PEQ_PEAK, 1000, 1.0, 12.0);
    ae::ApplyAutoPreamp(stacked, kFs);
    Check(stacked.preamp_tenths == peq::kMinPreampTenths && peq::valid(stacked), "the preamp never leaves its range");

    const ae::Curve measurement = Measure([](double hz) { return -6.0 * std::exp(-std::pow(std::log2(hz / 400.0) / 0.6, 2.0)); });
    ae::Result result;
    ae::Optimize(measurement, nullptr, Quick(), result);
    double highest = -1000.0;
    for (double hz = 20.0; hz < 20000.0; hz *= 1.01) highest = std::max(highest, peq::response_db(result.eq, hz, kFs));
    Expect(highest <= 0.005 && highest > -0.25, "a fitted correction never exceeds 0 dB with its preamp", "%.3f dB", highest);
}

std::string Lines(const std::vector<std::string>& lines) {
    std::string text;
    for (const std::string& line : lines) text += line + "\r\n";
    return text;
}

void ApoText() {
    const MaximusParametricEq all = Eq({Filter(MAXIMUS_PEQ_HIGH_PASS, 20, 0.71, 0), Filter(MAXIMUS_PEQ_LOW_SHELF, 105, 0.7, 5.5),
                                        Filter(MAXIMUS_PEQ_PEAK, 1234, 3.17, -12.4), Filter(MAXIMUS_PEQ_PEAK, 20000, 20.0, 12.0),
                                        Filter(MAXIMUS_PEQ_HIGH_SHELF, 10000, 0.5, -24.0), Filter(MAXIMUS_PEQ_LOW_PASS, 18000, 0.71, 0)},
                                       -73);
    const std::string text = ae::ExportEqualizerApo(all);
    Check(text.starts_with("Preamp: -7.3 dB\r\nFilter 1: ON HPQ Fc 20 Hz Q 0.71\r\nFilter 2: ON LSC Fc 105 Hz Gain 5.5 dB Q 0.70\r\n"),
          "the text starts like an Equalizer APO file");
    Check(text.find("Filter 3: ON PK Fc 1234 Hz Gain -12.4 dB Q 3.17\r\n") != std::string::npos &&
              text.find("Filter 5: ON HSC Fc 10000 Hz Gain -24.0 dB Q 0.50\r\n") != std::string::npos &&
              text.find("Filter 6: ON LPQ Fc 18000 Hz Q 0.71\r\n") != std::string::npos,
          "every filter has its line");
    MaximusParametricEq back{};
    ae::ImportReport report;
    Check(ae::ImportEqualizerApo(text, back, &report) && Same(all, back), "an exported text is read back exactly");
    Expect(report.filters == 6 && report.ignored == 0 && report.adjusted == 0 && report.preamp, "without losses", "%d/%d/%d", report.filters, report.ignored, report.adjusted);

    const ae::Curve measurement = Measure([](double hz) { return 3.0 * std::sin(std::log2(hz) * 0.9); });
    ae::Result fitted;
    ae::Optimize(measurement, nullptr, Quick(), fitted);
    Check(ae::ImportEqualizerApo(ae::ExportEqualizerApo(fitted.eq), back) && Same(fitted.eq, back), "a fitted correction survives the text");

    // A file of the AutoEQ project, as it is distributed.
    const std::string foreign = Lines({"Preamp: -6,4 dB", "Filter 1: ON PK Fc 31 Hz Gain 1.6 dB Q 1.41", "Filter 2: ON LSC Fc 105 Hz Gain 5.0 dB Q 0.70",
                                       "Filter 3: ON PK Fc 2500 Hz Gain -3,4 dB Q 2,01", "Filter 4: OFF PK Fc 800 Hz Gain 2 dB Q 1",
                                       "filter 5: on hsc fc 10000 hz gain -2.0 db q 0.70", "Filter 6: ON BP Fc 500 Hz Q 2",
                                       "Filter 7: ON PK Fc 4000 Hz Gain 3 dB BW Oct 0.5", "Filter: ON LP Fc 20000 Hz", "# comment", "", "Channel: L"});
    MaximusParametricEq read{};
    ae::ImportReport foreignReport;
    Check(ae::ImportEqualizerApo(foreign, read, &foreignReport), "a file from another tool is read");
    Expect(foreignReport.filters == 6 && foreignReport.ignored == 1 && foreignReport.preamp && read.preamp_tenths == -64,
           "filters are kept, unknown ones counted and the preamp taken", "%d filters, %d ignored, preamp %d", foreignReport.filters, foreignReport.ignored, read.preamp_tenths);
    Check(read.filter[0].type == MAXIMUS_PEQ_PEAK && read.filter[0].hz == 31 && read.filter[0].q_hundredths == 141 && read.filter[0].gain_tenths == 16,
          "a peaking filter is read");
    Check(read.filter[1].type == MAXIMUS_PEQ_LOW_SHELF && read.filter[1].hz == 105 && read.filter[1].gain_tenths == 50, "a low shelf is read");
    Check(read.filter[2].type == MAXIMUS_PEQ_PEAK && read.filter[2].hz == 2500 && read.filter[2].gain_tenths == -34 && read.filter[2].q_hundredths == 201,
          "decimal commas are read");
    Check(read.filter[3].type == MAXIMUS_PEQ_HIGH_SHELF && read.filter[3].gain_tenths == -20, "keywords are case-insensitive");
    Expect(read.filter[4].type == MAXIMUS_PEQ_PEAK && read.filter[4].q_hundredths >= 284 && read.filter[4].q_hundredths <= 288, "a bandwidth in octaves becomes a Q",
           "Q %d", read.filter[4].q_hundredths);
    Check(read.filter[5].type == MAXIMUS_PEQ_LOW_PASS && read.filter[5].hz == 20000 && read.filter[5].q_hundredths == 71, "a low-pass without Q is Butterworth");
    Check(peq::valid(read), "what is read is a valid record");

    // Capacity and ranges.
    std::vector<std::string> many;
    for (int i = 0; i < 20; ++i) many.push_back("Filter " + std::to_string(i + 1) + ": ON PK Fc " + std::to_string(100 + 50 * i) + " Hz Gain -1.0 dB Q 2");
    MaximusParametricEq capped{};
    ae::ImportReport cappedReport;
    Check(ae::ImportEqualizerApo(Lines(many), capped, &cappedReport) && capped.count == MAXIMUS_PEQ_MAX_FILTERS && cappedReport.ignored == 4,
          "filters beyond the capacity are dropped and counted");
    MaximusParametricEq clamped{};
    ae::ImportReport clampedReport;
    Check(ae::ImportEqualizerApo("Preamp: -90 dB\nFilter 1: ON PK Fc 5 Hz Gain 30 dB Q 0.01\nFilter 2: ON PK Fc 90000 Hz Gain -80 dB Q 500\n", clamped, &clampedReport) &&
              peq::valid(clamped) && clamped.preamp_tenths == peq::kMinPreampTenths && clamped.filter[0].hz == 20 && clamped.filter[0].gain_tenths == 120 &&
              clamped.filter[1].hz == 20000 && clamped.filter[1].q_hundredths == 2000 && clampedReport.adjusted == 3,
          "values outside the ranges are moved in and counted");
    Note("import clamp adjusted=%d preamp=%d f0=(%u,%d,%d) f1=(%u,%d,%d)", clampedReport.adjusted, clamped.preamp_tenths,
         clamped.filter[0].hz, clamped.filter[0].q_hundredths, clamped.filter[0].gain_tenths,
         clamped.filter[1].hz, clamped.filter[1].q_hundredths, clamped.filter[1].gain_tenths);

    MaximusParametricEq untouched = all;
    ae::ImportReport nothing;
    Check(!ae::ImportEqualizerApo("hello\nFilter 1: ON NO Fc 100 Hz\nPreamp: -3 dB\n", untouched, &nothing) && Same(untouched, all) && nothing.ignored == 1,
          "a text without usable filters changes nothing");
    Check(!ae::ImportEqualizerApo("", untouched) && Same(untouched, all), "an empty text changes nothing");

    MaximusParametricEq computed{};
    Check(ae::ImportEqualizerApo("Filter 1: ON PK Fc 1000 Hz Gain 6 dB Q 1\n", computed) && computed.preamp_tenths <= -60 && computed.preamp_tenths >= -62,
          "without a preamp line the preamp is computed");

    for (const double fs : {44100.0, 48000.0, 96000.0}) {
        MaximusParametricEq narrow = Eq({Filter(MAXIMUS_PEQ_PEAK, 18000, 20.0, 12.0)});
        ae::ApplyAutoPreamp(narrow, fs);
        const double atCenter = peq::response_db(narrow, 18000.0, fs);
        Expect(atCenter <= 0.005 && narrow.preamp_tenths <= -120, "a narrow imported boost is covered at its center",
               "sample rate %.0f Hz, preamp %d, center %.3f dB", fs, narrow.preamp_tenths, atCenter);

        MaximusParametricEq combined = Eq({Filter(MAXIMUS_PEQ_PEAK, 17800, 20.0, 12.0), Filter(MAXIMUS_PEQ_PEAK, 18000, 20.0, 12.0)});
        ae::ApplyAutoPreamp(combined, fs);
        double maximum = -1000.0;
        for (double hz = 20.0; hz <= 20000.0 && hz < fs * 0.5; hz *= std::exp2(1.0 / 2400.0))
            maximum = std::max(maximum, peq::response_db(combined, hz, fs));
        Expect(maximum <= 0.005, "nearby narrow boosts stay below full scale between grid samples", "sample rate %.0f Hz, peak %.3f dB", fs, maximum);
    }
}

namespace net = maximus_studio::net;
namespace flow = maximus_studio::autoeq;

// Text as it comes from a web page, a word processor or a hostile file: typeset minus signs, no-break spaces, units stuck to the
// numbers, a byte order mark, and values that no range can hold.
void Typeset() {
    const std::string pasted =
        "\xEF\xBB\xBF" "Preamp: \xE2\x88\x92" "3,5 dB\r\n"
        "Filter 1: ON PK Fc 1000Hz Gain \xE2\x88\x92" "3.0dB Q 1.41\r\n"
        "Filter 2: ON LSC Fc\xC2\xA0" "105\xC2\xA0" "Hz Gain\xE2\x80\xAF" "+5,0 dB Q 0.70\r\n"
        "Filter 3: ON PK Fc 2kHz Gain \xE2\x80\x93" "1.5 dB Q 2\r\n";
    MaximusParametricEq read{};
    ae::ImportReport report;
    Check(ae::ImportEqualizerApo(pasted, read, &report) && report.filters == 3 && report.ignored == 0 && report.preamp,
          "a pasted Equalizer APO text is read: byte order mark, no-break spaces, glued units");
    Expect(read.preamp_tenths == -35 && read.filter[0].hz == 1000 && read.filter[0].gain_tenths == -30 && read.filter[0].q_hundredths == 141 &&
               read.filter[1].hz == 105 && read.filter[1].gain_tenths == 50 && read.filter[2].hz == 2000 && read.filter[2].gain_tenths == -15,
           "typeset minus signs make negative gains, kHz is a thousand Hz", "preamp %d, %u Hz %d, %u Hz %d, %u Hz %d", read.preamp_tenths,
           read.filter[0].hz, read.filter[0].gain_tenths, read.filter[1].hz, read.filter[1].gain_tenths, read.filter[2].hz, read.filter[2].gain_tenths);

    const char* hostile[] = {
        "Preamp: 1e308 dB\nFilter 1: ON PK Fc 1e300 Hz Gain -1e300 dB Q 1e300\n",
        "Filter 1: ON PK Fc 1000 Hz Gain 3 dB BW Oct 1e-300\nFilter 2: ON PK Fc 1000 Hz Gain 3 dB BW Oct 1e300\n",
        "Filter 1: ON PK Fc 500 Hz Gain 1 dB Q nan\nFilter 2: ON PK Fc inf Hz Gain 1 dB Q 1\nFilter 3: ON PK Fc 1e309 Hz\n",
        "Filter 1: ON PK Fc -1000 Hz Gain -0 dB Q -2\n",
    };
    for (const char* text : hostile) {
        MaximusParametricEq eq{};
        ae::ImportReport hostileReport;
        const bool ok = ae::ImportEqualizerApo(text, eq, &hostileReport);
        Expect(!ok || peq::valid(eq), "an absurd value never gives an invalid record", "%s", text);
    }
    MaximusParametricEq clamped{};
    ae::ImportReport clampedReport;
    Check(ae::ImportEqualizerApo(hostile[0], clamped, &clampedReport) && clamped.preamp_tenths == peq::kMaxPreampTenths &&
              clamped.filter[0].hz == peq::kMaxHz && clamped.filter[0].gain_tenths == peq::kMinGainTenths && clampedReport.adjusted >= 2,
          "values far beyond the ranges are moved in, not wrapped");
    MaximusParametricEq narrow{};
    Check(ae::ImportEqualizerApo(hostile[1], narrow) && narrow.count == 2 && narrow.filter[0].q_hundredths == peq::kMaxQHundredths &&
              narrow.filter[1].q_hundredths == peq::kMinQHundredths,
          "a vanishing bandwidth is the narrowest filter, an enormous one the widest");

    ae::Curve table;
    Check(ae::ParseCurve("20\xC2\xA0\xE2\x88\x92" "3,5\n40 -2\n80 -1\n160 0\n320 1\n640 2\n1280\xE2\x80\xAF" "3\n2560\xE3\x80\x80" "4\n", table) && table.hz.size() == 8 &&
              table.db[0] == -3.5 && table.hz[6] == 1280.0 && table.hz[7] == 2560.0,
          "a table with typeset minus signs and no-break spaces is read");

    namespace meq = maximus_eq;
    const int16_t tenths[8] = {0, 10, 20, 30, 40, 50, 60, 70};
    const double nothing = std::numeric_limits<double>::quiet_NaN();
    Check(meq::curve_db_points(tenths, 8, 20.0) == 0.0 && std::abs(meq::curve_db_points(tenths, 8, 20000.0) - 7.0) < 1e-9 &&
              meq::curve_db_points(tenths, 8, 0.0) == 0.0 && meq::curve_db_points(tenths, 8, -5.0) == 0.0 &&
              meq::curve_db_points(tenths, 8, nothing) == 0.0 && std::abs(meq::curve_db_points(tenths, 8, 1.0e12) - 7.0) < 1e-9 &&
              meq::curve_db_points(tenths, 1, 1000.0) == 0.0 && meq::curve_db_points(tenths, 0, 1000.0) == 0.0,
          "the equalizer curve reads zero, negative, NaN and huge frequencies without leaving its table");
}

namespace net = maximus_studio::net;
namespace flow = maximus_studio::autoeq;

std::string Replace(std::string text, std::string_view from, std::string_view to) {
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
    return text;
}

// UTF-16 bytes of `text`, little or big endian, with or without its byte order mark.
std::string Utf16(std::wstring_view text, bool big, bool bom) {
    std::string bytes;
    if (bom) bytes += big ? "\xFE\xFF" : "\xFF\xFE";
    for (const wchar_t c : text) {
        const char low = static_cast<char>(c & 0xFF), high = static_cast<char>(c >> 8);
        bytes += big ? high : low;
        bytes += big ? low : high;
    }
    return bytes;
}

// ---------------------------------------------------------------- The core against damaged or unusual input
void Robustness() {
    const auto shape = [](double hz) { return 2.0 * std::cos(std::log2(hz)); };
    const std::string crlf = Table(shape, "\t", false, true);
    ae::Curve a, b, c, d;
    ae::ParseReport ra, rb;
    std::string mixed;
    size_t line = 0;
    for (size_t at = 0, next = 0; (next = crlf.find("\r\n", at)) != std::string::npos; at = next + 2, ++line)
        mixed += crlf.substr(at, next - at) + (line % 3 == 0 ? "\n" : line % 3 == 1 ? "\r" : "\r\n");
    Check(ae::ParseCurve(crlf, a, &ra) && ae::ParseCurve(Replace(crlf, "\r\n", "\r"), b, &rb) && ae::ParseCurve(Replace(crlf, "\r\n", "\n"), c) &&
              ae::ParseCurve(mixed, d) && a.hz == b.hz && a.db == b.db && a.hz == c.hz && a.hz == d.hz && a.db == d.db && rb.skipped == ra.skipped,
          "CRLF, LF, the CR alone of old Mac files and a mix of them end lines alike");

    ae::Curve sane;
    ae::ParseReport saneReport;
    Check(ae::ParseCurve("20 1\n40 1\n80 1\n160 1e300\n320 1\n640 1\n1280 1\n2560 1\n5120 1\n10240 1\n2e7 1\n20000 -401\n20001 400\n", sane, &saneReport) &&
              sane.hz.size() == 10 && saneReport.skipped == 3 && sane.hz.back() == 20001.0 && sane.db.back() == 400.0,
          "levels beyond 400 dB and frequencies beyond 1 MHz are misread columns, skipped");

    const ae::Curve good = Measure([](double) { return 0.0; }, 100.0, 10000.0, 0.0);
    ae::Curve shortDb = good, unsorted = good, repeated = good, nan = good, negative = good, seven = good;
    shortDb.db.pop_back();
    std::swap(unsorted.hz[3], unsorted.hz[4]);
    repeated.hz[4] = repeated.hz[3];
    nan.db[5] = std::numeric_limits<double>::quiet_NaN();
    negative.hz[0] = -1.0;
    seven.hz.resize(7);
    seven.db.resize(7);
    Check(ae::Valid(good) && !ae::Valid(shortDb) && !ae::Valid(unsorted) && !ae::Valid(repeated) && !ae::Valid(nan) && !ae::Valid(negative) &&
              !ae::Valid(seven) && !ae::Valid(ae::Curve{}),
          "Valid: enough finite points, one level per frequency, frequencies positive and increasing");

    ae::Result result;
    for (const ae::Curve* broken : {&shortDb, &unsorted, &repeated, &nan, &negative, &seven})
        Check(ae::Optimize(*broken, nullptr, Quick(20), result) == ae::Status::TooFewPoints && peq::is_off(result.eq),
              "a damaged measurement is refused before the optimizer reads it");
    ae::Settings custom = Quick(20);
    custom.target = ae::Target::Custom;
    Check(ae::Optimize(good, &nan, custom, result) == ae::Status::NoCustomTarget && ae::Optimize(good, &seven, custom, result) == ae::Status::NoCustomTarget &&
              ae::Optimize(good, nullptr, custom, result) == ae::Status::NoCustomTarget,
          "a damaged or missing target curve is reported as such");
    Check(ae::Optimize(Measure([](double) { return 1.0; }, 100.0, 150.0), nullptr, Quick(20), result) == ae::Status::RangeTooNarrow,
          "less than an octave cannot be optimized");

    MaximusParametricEq crEq{};
    Check(ae::ImportEqualizerApo("Preamp: -3 dB\rFilter 1: ON PK Fc 1000 Hz Gain -3 dB Q 1\rFilter 2: ON HPQ Fc 30 Hz Q 0.71\r", crEq) &&
              crEq.count == 2 && crEq.preamp_tenths == -30 && crEq.filter[1].type == MAXIMUS_PEQ_HIGH_PASS,
          "the filters of a file with CR line endings are read");
}

// ---------------------------------------------------------------- Encodings of the files people bring
void Decoding() {
    const auto shape = [](double hz) { return 1.5 * std::sin(std::log2(hz) * 1.3); };
    const std::string table = "* Mesur\xC3\xA9 avec REW \xE2\x80\x93 micro \xC2\xAB UMIK-1 \xC2\xBB \xE2\x9C\x93 \xE6\xB8\xAC\xE5\xAE\x9A\r\n" +
                              Table(shape, ", ", false, false);
    ae::Curve reference;
    Check(ae::ParseCurve(table, reference), "the reference measurement reads");
    const std::wstring wide = net::Utf8ToWide(table);
    struct Case {
        const char* name;
        std::string bytes;
    };
    const Case cases[] = {{"UTF-8", table},
                          {"UTF-8 with BOM", "\xEF\xBB\xBF" + table},
                          {"UTF-16 LE with BOM", Utf16(wide, false, true)},
                          {"UTF-16 BE with BOM", Utf16(wide, true, true)},
                          {"UTF-16 LE without BOM", Utf16(wide, false, false)},
                          {"UTF-16 BE without BOM", Utf16(wide, true, false)}};
    for (const Case& test : cases) {
        const std::string utf8 = flow::DecodeText(test.bytes);
        ae::Curve read;
        Expect(utf8 == table && ae::ParseCurve(utf8, read) && read.hz == reference.hz && read.db == reference.db,
               "every encoding of a measurement gives the same text and the same curve", "%s", test.name);
    }
    const std::string ansi = "* Mesur\xE9 \xE0 1 m\r\n" + Table(shape, "\t", false, false);
    const std::string decoded = flow::DecodeText(ansi);
    ae::Curve ansiCurve;
    Check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, decoded.data(), static_cast<int>(decoded.size()), nullptr, 0) > 0 &&
              ae::ParseCurve(decoded, ansiCurve) && ansiCurve.hz == reference.hz,
          "a file in the ANSI code page (older REW, Java) becomes valid UTF-8 and keeps its numbers");
    Check(flow::DecodeText("").empty() && flow::DecodeText("\xEF\xBB\xBF").empty() && flow::DecodeText("\xFF\xFE").empty() &&
              flow::DecodeText("\xFE\xFF").empty(),
          "empty texts stay empty, whatever their byte order mark");
    Check(flow::DecodeText(Utf16(L"a\xD83D" L"b", false, true)) == "a\xEF\xBF\xBD" "b", "a lone surrogate of a UTF-16 file becomes U+FFFD");
    Check(flow::DecodeText("abc") == "abc" && flow::DecodeText("1 2\n") == "1 2\n" && flow::DecodeText("100 2\n") == "100 2\n",
          "short ASCII texts are not taken for UTF-16");

    const MaximusParametricEq eq = Eq({Filter(MAXIMUS_PEQ_HIGH_PASS, 25, 0.71, 0), Filter(MAXIMUS_PEQ_PEAK, 1000, 1.41, -3.5)}, -12);
    MaximusParametricEq back{};
    Check(ae::ImportEqualizerApo(flow::DecodeText(Utf16(net::Utf8ToWide(ae::ExportEqualizerApo(eq)), false, true)), back) && Same(back, eq),
          "Equalizer APO filters saved in UTF-16 (Peace, Notepad) are read back exactly");
}

// \\?\ form, to create the folders of a path beyond MAX_PATH.
bool MakeDirectories(const std::wstring& path) {
    for (size_t at = path.find(L'\\', 3); ; at = path.find(L'\\', at + 1)) {
        const std::wstring part = L"\\\\?\\" + path.substr(0, at);
        if (!CreateDirectoryW(part.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        if (at == std::wstring::npos) return true;
    }
}

void Files() {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / (L"maximus-autoeq-" + std::to_wstring(GetCurrentProcessId()) + L" \u00E9 \u2615");
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    const std::wstring file = (folder / L"Mesure \u2013 Caf\u00E9 \u2615 \u6E2C\u5B9A \U0001F3A7.txt").wstring();
    const std::string table = Table([](double hz) { return std::log2(hz) - 10.0; }, "\t", false, true);
    std::string read;
    Check(flow::WriteTextFile(file, table) == ERROR_SUCCESS && flow::ReadTextFile(file, read) == ERROR_SUCCESS && read == table,
          "a file with a Unicode name (accents, CJK, emoji) is written and read back");
    Check(flow::WriteTextFile(file, "short") == ERROR_SUCCESS && flow::ReadTextFile(file, read) == ERROR_SUCCESS && read == "short",
          "writing replaces the old content whole");
    Check(flow::WriteTextFile(file, Utf16(net::Utf8ToWide(table), false, true)) == ERROR_SUCCESS && flow::ReadTextFile(file, read) == ERROR_SUCCESS &&
              read == table,
          "a UTF-16 file is read as UTF-8");
    const auto entries = std::distance(std::filesystem::directory_iterator(folder, ignored), std::filesystem::directory_iterator());
    Expect(entries == 1, "no temporary file is left behind", "%lld entries", static_cast<long long>(entries));

    std::wstring deep = folder.wstring();
    while (deep.size() < 300) deep += L"\\Dossier tr\u00E8s long \u2013 \u00FCn\u00EFc\u00F6d\u00E9";
    const bool made = MakeDirectories(deep);
    Check(made, "the long test folder can be created");
    if (made) {
        const std::wstring longFile = deep + L"\\mesure \u00E9t\u00E9.txt";
        Expect(flow::WriteTextFile(longFile, table) == ERROR_SUCCESS && flow::ReadTextFile(longFile, read) == ERROR_SUCCESS && read == table,
               "a path beyond MAX_PATH is written and read", "%zu characters", longFile.size());
    }

    const std::wstring big = (folder / L"big.txt").wstring();
    const HANDLE handle = CreateFileW(big.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER size{};
    size.QuadPart = static_cast<LONGLONG>(flow::kMaxTextFile) + 1;
    const bool sized = handle != INVALID_HANDLE_VALUE && SetFilePointerEx(handle, size, nullptr, FILE_BEGIN) && SetEndOfFile(handle);
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    read = "unchanged";
    Check(sized && flow::ReadTextFile(big, read) == ERROR_FILE_TOO_LARGE && read == "unchanged", "a file beyond 32 MiB is refused, not loaded");
    Check(flow::ReadTextFile((folder / L"missing \u2603.txt").wstring(), read) == ERROR_FILE_NOT_FOUND, "a missing file is reported");
    Check(flow::WriteTextFile((folder / L"no folder" / L"x.txt").wstring(), "x") == ERROR_PATH_NOT_FOUND &&
              !std::filesystem::exists(folder / L"no folder", ignored),
          "a write into a missing folder fails cleanly");
    Check(flow::ReadTextFile(L"", read) == ERROR_INVALID_PARAMETER && flow::WriteTextFile(L"", "x") == ERROR_INVALID_PARAMETER, "an empty path is refused");
    std::filesystem::remove_all(std::filesystem::path(L"\\\\?\\" + folder.wstring()), ignored);
    Check(!std::filesystem::exists(folder, ignored), "the test folder is removed");
}

// ---------------------------------------------------------------- What the page shows and asks
void PageTexts() {
    ae::Result fitted;
    fitted.deviation_before = 3.456;
    fitted.deviation_after = 0.789;
    ae::Result constrained;
    constrained.deviation_before = 0.0;
    constrained.deviation_after = 0.007944;
    const std::wstring texts[] = {flow::StatusText(ae::Status::Ok, fitted), flow::StatusText(ae::Status::NoCorrection, {}),
                                  flow::StatusText(ae::Status::Ok, constrained), flow::StatusText(ae::Status::TooFewPoints, {}),
                                  flow::StatusText(ae::Status::NoCustomTarget, {}), flow::StatusText(ae::Status::RangeTooNarrow, {}),
                                  flow::StatusText(ae::Status::Cancelled, {})};
    Check(texts[0] == L"Optimized: deviation 3.46 to 0.79 dB.", "Ok: the two deviations");
    Check(texts[1] == L"No EQ correction is needed.", "a flat measurement is not reported as an optimization");
    Check(texts[2] == L"Completed with constraints: deviation 0.00 to 0.01 dB.", "a constrained fit reports that its deviation increased");
    Check(texts[3] == L"Not enough valid frequency points (8 required).", "too few points: the minimum");
    Check(texts[4] == L"Load a target curve before optimizing.", "no target: the page used to say the range was too narrow");
    Check(texts[5] == L"The measurement range is not wide enough to optimize.", "range too narrow");
    Check(texts[6] == L"Optimization cancelled.", "cancelled");
    Check(std::all_of(std::begin(texts), std::end(texts), [&](const std::wstring& t) { return std::count(std::begin(texts), std::end(texts), t) == 1; }),
          "every status has its own message");

    Check(flow::FilterRow(Filter(MAXIMUS_PEQ_PEAK, 1000, 1.41, -3.5)) == L"PK  1000 Hz   Q 1.41   -3.5 dB" &&
              flow::FilterRow(Filter(MAXIMUS_PEQ_LOW_SHELF, 105, 0.7, 5.5)) == L"LS  105 Hz   Q 0.70   +5.5 dB" &&
              flow::FilterRow(Filter(MAXIMUS_PEQ_HIGH_SHELF, 10000, 0.7, 0.0)) == L"HS  10000 Hz   Q 0.70   +0.0 dB",
          "peaking and shelf rows show their gain");
    Check(flow::FilterRow(Filter(MAXIMUS_PEQ_HIGH_PASS, 20, 0.71, 0)) == L"HP  20 Hz   Q 0.71" &&
              flow::FilterRow(Filter(MAXIMUS_PEQ_LOW_PASS, 18000, 0.71, 0)) == L"LP  18000 Hz   Q 0.71",
          "high- and low-pass rows show no gain: they have none");

    const ae::Settings defaults;
    const ae::Settings chosen = flow::MakeSettings(0, 0, flow::kDefaultFiltersIndex, 48000.0);
    Check(chosen.filters == defaults.filters && chosen.target == defaults.target && chosen.model == defaults.model && chosen.effort == defaults.effort &&
              chosen.min_hz == defaults.min_hz && chosen.max_hz == defaults.max_hz,
          "the default choices of the page are the AutoEQ defaults");
    struct Mapping {
        int target, model, filters;
        ae::Target wantTarget;
        ae::Model wantModel;
        int wantFilters;
    };
    const Mapping mappings[] = {{0, 0, 0, ae::Target::Flat, ae::Model::Peaking, 3},
                                {1, 1, 4, ae::Target::HouseCurve, ae::Model::HighPassPeaking, 7},
                                {2, 2, 7, ae::Target::Custom, ae::Model::HighPassPeakingLowPass, 10},
                                {57, 3, 5, ae::Target::Custom, ae::Model::ShelvesPeaking, 8},
                                {-1, 9, 99, ae::Target::Flat, ae::Model::ShelvesPeaking, 10},
                                {3, -4, -2, ae::Target::Custom, ae::Model::Peaking, 3}};
    for (const Mapping& m : mappings) {
        const ae::Settings s = flow::MakeSettings(m.target, m.model, m.filters, 44100.0);
        Expect(s.target == m.wantTarget && s.model == m.wantModel && s.filters == m.wantFilters && s.fs == 44100.0,
               "the combo indices map to the settings (catalog targets are custom curves)", "%d/%d/%d", m.target, m.model, m.filters);
    }
    Check(flow::MakeSettings(0, 0, 0, 0.0).fs == 48000.0 && flow::MakeSettings(0, 0, 0, -1.0).fs == 48000.0, "an unknown rate keeps 48 kHz");
    Check(flow::kMinFilters + flow::kFilterChoices - 1 == 10 && flow::kMinFilters + flow::kFilterChoices - 1 <= MAXIMUS_PEQ_MAX_FILTERS,
          "the filter count combo stays within the record");
}

// ---------------------------------------------------------------- Headphone catalog search, all Unicode
void PresetSearch() {
    Check(flow::ModelQuery(L"Headphones (2- WH-1000XM5 Stereo)") == L"WH-1000XM5" &&
          flow::ModelQuery(L"HD 650 (USB Audio)") == L"HD 650", "endpoint model without Windows prefixes");
    net::SetTransport([](const net::HttpRequest& request, net::HttpResult& result) -> HRESULT {
        const std::wstring base = L"https://raw.githubusercontent.com/jaakkopasanen/AutoEq/master/results/";
        if (request.url == base + L"INDEX.md")
            result.body = "# Index\n- [Bad](./abc/../test) by x\n- [Bad](./abc/test/%2e%2E) by x\n"
                          "- [HD 650](./oratory1990/over-ear/HD%20650) by oratory1990\r\n"
                          "- [Test (ANC)](./lab/test/Test%20(ANC)) by lab";
        else if (request.url == base + L"oratory1990/over-ear/HD%20650/HD%20650%20ParametricEQ.txt")
            result.body = "Preamp: -6.1 dB\nFilter 1: ON LSC Fc 105 Hz Gain 6.4 dB Q 0.70\n";
        else return E_INVALIDARG;
        result.status = 200;
        return S_OK;
    });
    net::Cancellation cancel;
    std::vector<flow::OnlinePreset> presets;
    std::string filters;
    MaximusParametricEq imported{};
    ae::ImportReport report;
    Check(SUCCEEDED(flow::OnlineIndex(presets, cancel)) && presets.size() == 2 && presets[1].name == L"Test (ANC)" &&
          presets[0].source == L"oratory1990" && SUCCEEDED(flow::OnlineFilters(presets[0].path, filters, cancel)) &&
          ae::ImportEqualizerApo(filters, imported, &report) && report.filters == 1 && !report.ignored,
          "online AutoEq paths, filters and invalid entries");
    cancel.Cancel();
    Check(flow::OnlineIndex(presets, cancel) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && presets.size() == 2,
          "cancelling a catalog refresh keeps the previous entries");
    net::SetTransport(nullptr);
    const auto finds = [](std::wstring_view query, std::wstring_view name) { return flow::PresetMatches(flow::PresetKey(name), flow::PresetTerms(query)); };
    struct Pair {
        const wchar_t* query;
        const wchar_t* name;
    };
    const Pair found[] = {{L"rode nth 100", L"R\u00D8DE NTH-100"},
                          {L"R\u00D8DE", L"R\u00D8DE NTH-100M"},
                          {L"ecoute th1", L"\u00E9coute Audio TH1 (passive)"},
                          {L"\u00C9COUTE", L"\u00E9coute Audio TH1 (passive)"},
                          {L"bohm b66", L"B\u00D6HM B-66"},
                          {L"gaudio todi", L"Gaudio T\u00F6di"},
                          {L"tripowin lea", L"Tripowin Le\u00E1"},
                          {L"aur aure", L"A\u00FCR Audio Aure"},
                          {L"phonix", L"Vision Ears PH\u00F6NIX"},
                          {L"mjo\u0308lnir", L"Linsoul x THOR Mj\u00F6lnir MKII"},
                          {L"erlkonig 2", L"Vision Ears Erlk\u00F6nig 2"},
                          {L"rosie 2 oclock", L"Astell & Kern Rosie (2 o\u2019clock) [AutoEq 2.0]"},
                          {L"quietcomfort 35 ii gaming headset", L"Bose QuietComfort 35 II Gaming Headset\u200B"},
                          {L"\uFF33\uFF25\uFF2E\uFF2E\uFF28\uFF25\uFF29\uFF33\uFF25\uFF32\u3000\uFF28\uFF24\uFF16\uFF15\uFF10", L"Sennheiser HD 650"},
                          {L"senheiser hd 650", L"Sennheiser HD 650"},
                          {L"HD650 sEnHeIsEr", L"Sennheiser HD 650"},
                          {L"sony wh1000xm5", L"Sony WH-1000XM5"},
                          {L"wh-1000xm5", L"Sony WH-1000XM5"},
                          {L"  sony\u00A0\u00A0xm5\u200B ", L"Sony WH-1000XM5"},
                          {L"beyerdinamic dt 770", L"Beyerdynamic DT 770 PRO 80 Ohm"},
                          {L"stra\u00DFe", L"Strasse One"},
                          {L"STRASSE", L"Stra\u00DFe One"},
                          {L"\u0142\u00F3d\u017A", L"Lodz Audio"},
                          {L"\u0395\u03BB\u03BB\u03B7\u03BD\u03B9\u03BA\u03AC", L"\u03B5\u03BB\u03BB\u03B7\u03BD\u03B9\u03BA\u03B1 One"},
                          {L"\u30BD\u30CB\u30FC", L"\u30BD\u30CB\u30FC WH-1000XM5"},
                          {L"\u0434\u0443\u0430 \u043B\u0438\u043F\u0430", L"\u0414\u0423\u0410 \u041B\u0418\u041F\u0410 Edition"}};
    for (const Pair& pair : found) Expect(finds(pair.query, pair.name), "a preset is found however its name is typed", "%ls -> %ls", pair.query, pair.name);
    const Pair missed[] = {{L"sony xm4", L"Sony WH-1000XM5"}, {L"hd 600", L"Sennheiser HD 650"}, {L"\u30AC", L"\u30AB"}, {L"zzz", L"Sennheiser HD 650"}};
    for (const Pair& pair : missed) Expect(!finds(pair.query, pair.name), "other words do not match", "%ls -> %ls", pair.query, pair.name);
    Check(flow::PresetTerms(L" - / & \U0001F3A7 ").empty() && finds(L" - ", L"Anything"), "a query of punctuation or emoji lists every preset");
    Check(flow::PresetTerms(L"senheiser") == std::vector<std::wstring>{L"sennheiser"} && flow::PresetTerms(L"Beyerdinamic") == std::vector<std::wstring>{L"beyerdynamic"},
          "common misspellings of brands are fixed");
    Check(flow::PresetKey(L"R\u00D8DE NTH-100") == L"rodenth100" && flow::PresetKey(L"\uFF33\uFF4F\uFF4E\uFF59") == L"sony" &&
              flow::PresetKey(L"Vision Ears PH\u00F6NIX") == L"visionearsphonix" && flow::PresetKey(L"\u00C6on \u0152uvre") == L"aeonoeuvre",
          "keys fold width, accents, Ø, Æ and Œ and drop punctuation");
    Check(flow::PresetKey(L"\U0001D412\U0001D428\U0001D427\U0001D432 \U0001F3A7\u2728\U0001F1EF\U0001F1F5") == L"sony" &&
              flow::PresetKey(L"\U00020BB7\u91CE\u5BB6 \U0001F3B5") == L"\U00020BB7\u91CE\u5BB6",
          "mathematical letters become letters, emoji are dropped and ideographs beyond the BMP are kept");

    // The whole catalog shipped with the studio: every preset is found by its own name.
    const auto tsv = std::filesystem::path(__FILE__).parent_path().parent_path() / L"resources" / L"HeadphonePresets.tsv";
    std::ifstream input(tsv, std::ios::binary);
    if (!input) {
        Note("headphone catalog not found at %ls: full catalog check skipped", tsv.c_str());
        return;
    }
    const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    size_t names = 0, own = 0, unicode = 0;
    for (size_t at = 0; at < bytes.size();) {
        size_t end = bytes.find('\n', at);
        if (end == std::string::npos) end = bytes.size();
        const std::string row = bytes.substr(at, end - at);
        at = end + 1;
        const std::wstring name = net::Utf8ToWide(row.substr(0, row.find('\t')));
        if (name.empty()) continue;
        ++names;
        unicode += std::any_of(name.begin(), name.end(), [](wchar_t ch) { return ch > 127; });
        if (finds(name, name)) ++own;
        else if (own + 5 > names) Note("not found by its own name: %ls", name.c_str());
    }
    Note("headphone catalog: %zu presets found by their own name, %zu with non-ASCII names", own, unicode);
    Expect(names >= 9183 && own == names && unicode >= 31, "every preset of the catalog is found by its own name", "%zu of %zu, %zu with non-ASCII names",
           own, names, unicode);
}

// ---------------------------------------------------------------- Names of measured devices
void DeviceNames() {
    Check(flow::CleanDeviceName(L"  Casque\u00A0Sony \u3000 WH-1000XM5 \u200B") == L"Casque Sony WH-1000XM5", "spaces of every kind are joined and trimmed");
    Check(flow::CleanDeviceName(L"Cafe\u0301 \u202Eabc\u202C\uFEFF") == L"Caf\u00E9 abc", "names are composed (NFC) and bidi controls removed");
    Check(flow::ValidDeviceName(L"\U0001F3A7 Studio \u2013 \u00C9couteurs \u65E5\u672C \u00D1") && flow::ValidDeviceName(std::wstring(80, L'\u00E9')),
          "names in any script, with emoji, are valid");
    Check(!flow::ValidDeviceName(std::wstring(81, L'a')) && !flow::ValidDeviceName(L"") && !flow::ValidDeviceName(L" a") && !flow::ValidDeviceName(L"a ") &&
              !flow::ValidDeviceName(L"a\\b") && !flow::ValidDeviceName(L"a\x01" L"b") && !flow::ValidDeviceName(L"a\u200Bb") &&
              !flow::ValidDeviceName(L"a\xD83D" L"b") && !flow::ValidDeviceName(L"a\u00A0b") && !flow::ValidDeviceName(L"\u3000a"),
          "too long, empty, padded, backslash, control, invisible, broken or odd spaces are refused");
    std::wstring headphones;
    for (int i = 0; i < 40; ++i) headphones += L"\U0001F3A7";
    Check(flow::ValidDeviceName(headphones) && !flow::ValidDeviceName(headphones + L"\U0001F3A7"), "the limit counts UTF-16 units, as the registry does");
    std::vector<std::wstring> names{L"Track 10", L"z\u00E8bre", L"Track 2", L"\u00C9couteurs", L"abc", L"Zulu"};
    flow::SortNames(names);
    const std::vector<std::wstring> expected{L"abc", L"\u00C9couteurs", L"Track 2", L"Track 10", L"z\u00E8bre", L"Zulu"};
    Expect(names == expected, "names sort like Explorer: accents with their letter, numbers by value", "%ls, %ls, %ls, %ls, %ls, %ls", names[0].c_str(),
           names[1].c_str(), names[2].c_str(), names[3].c_str(), names[4].c_str(), names[5].c_str());
}

// ---------------------------------------------------------------- Every target, model and size
void OptimizerMatrix() {
    const ae::Curve measurement = Measure([](double hz) {
        return -1.0 * std::log2(hz / 1000.0) + 3.0 * std::exp(-std::pow(std::log2(hz / 3000.0) * 2.0, 2.0)) -
               2.0 * std::exp(-std::pow(std::log2(hz / 150.0) * 1.5, 2.0));
    });
    const ae::Curve custom = Measure([](double hz) { return 4.0 / (1.0 + std::pow(hz / 120.0, 2.0)) - 0.5 * std::log2(std::max(1.0, hz / 2000.0)); },
                                     20.0, 20000.0, 0.0);
    int runs = 0;
    for (int target = 0; target < 3; ++target) {
        for (int model = 0; model < 4; ++model) {
            for (const int filtersIndex : {0, 2, flow::kFilterChoices - 1}) {
                ae::Settings s = flow::MakeSettings(target, model, filtersIndex, kFs);
                s.effort = 30;
                ae::Result r;
                char what[96];
                std::snprintf(what, sizeof(what), "target %d, model %d, %d filters", target, model, s.filters);
                const ae::Status status = ae::Optimize(measurement, target == 2 ? &custom : nullptr, s, r);
                Expect(status == ae::Status::Ok, "every target, model and size optimizes", "%s", what);
                if (status != ae::Status::Ok) continue;
                ++runs;
                CheckBounds(r.eq, s, r.lo_hz, r.hi_hz, what);
                Expect(r.deviation_after <= r.deviation_before + 1e-9, "a correction never fits worse than none", "%s: %.3f -> %.3f", what,
                       r.deviation_before, r.deviation_after);
                double highest = -1000.0;
                for (double hz = 20.0; hz < 20000.0; hz *= 1.02) highest = std::max(highest, peq::response_db(r.eq, hz, kFs));
                Expect(highest <= 0.005, "the preamp keeps the corrected signal under 0 dBFS", "%s: %.3f dB", what, highest);
                int passes = 0, shelves = 0;
                bool order = true;
                for (int i = 0; i < r.eq.count; ++i) {
                    const MaximusPeqFilter& f = r.eq.filter[i];
                    passes += f.type == MAXIMUS_PEQ_HIGH_PASS || f.type == MAXIMUS_PEQ_LOW_PASS;
                    shelves += f.type == MAXIMUS_PEQ_LOW_SHELF || f.type == MAXIMUS_PEQ_HIGH_SHELF;
                    if (f.type == MAXIMUS_PEQ_HIGH_PASS || f.type == MAXIMUS_PEQ_LOW_SHELF) order = order && i == 0;
                    if (f.type == MAXIMUS_PEQ_LOW_PASS || f.type == MAXIMUS_PEQ_HIGH_SHELF) order = order && i == r.eq.count - 1;
                    const std::wstring row = flow::FilterRow(f);
                    Expect(row.starts_with(flow::FilterKind(f)) && peq::uses_gain(f.type) == row.ends_with(L" dB"), "each filter has its row", "%s: %ls",
                           what, row.c_str());
                }
                const bool shape = s.model == ae::Model::Peaking ? passes + shelves == 0
                                   : s.model == ae::Model::HighPassPeaking ? passes <= 1 && shelves == 0
                                   : s.model == ae::Model::HighPassPeakingLowPass ? passes <= 2 && shelves == 0
                                                                                  : passes == 0 && shelves <= 2;
                Expect(shape && order, "the filters are those of the model, low ones first and high ones last", "%s: %d passes, %d shelves", what, passes, shelves);
                MaximusParametricEq back{};
                Expect(ae::ImportEqualizerApo(ae::ExportEqualizerApo(r.eq), back) && Same(back, r.eq), "the fitted filters survive an export", "%s", what);
            }
        }
    }
    Expect(runs == 36, "all 36 combinations ran", "%d", runs);
    Note("optimizer matrix: %d runs (3 targets, 4 models, 3 sizes)", runs);
    ae::Settings s = flow::MakeSettings(1, 3, 4, kFs);
    s.effort = 30;
    ae::Result first, second;
    ae::Optimize(measurement, nullptr, s, first);
    ae::Optimize(measurement, nullptr, s, second);
    Check(Same(first.eq, second.eq) && first.deviation_after == second.deviation_after, "the optimizer is deterministic");
}

// ---------------------------------------------------------------- 200 random corrections through the text format
void RoundTrips() {
    uint32_t state = 0x4D415841u;
    const auto next = [&state] {
        state = state * 1664525u + 1013904223u;
        return state >> 8;
    };
    constexpr int kTypes[] = {MAXIMUS_PEQ_PEAK, MAXIMUS_PEQ_LOW_SHELF, MAXIMUS_PEQ_HIGH_SHELF, MAXIMUS_PEQ_HIGH_PASS, MAXIMUS_PEQ_LOW_PASS};
    int exact = 0;
    for (int n = 0; n < 200; ++n) {
        MaximusParametricEq eq{};
        eq.enabled = 1;
        eq.count = 1 + static_cast<int>(next() % MAXIMUS_PEQ_MAX_FILTERS);
        for (int i = 0; i < eq.count; ++i) {
            MaximusPeqFilter& f = eq.filter[i];
            f.type = static_cast<uint16_t>(kTypes[next() % 5]);
            f.hz = peq::kMinHz + next() % (peq::kMaxHz - peq::kMinHz + 1);
            f.q_hundredths = static_cast<uint16_t>(peq::kMinQHundredths + next() % (peq::kMaxQHundredths - peq::kMinQHundredths + 1));
            f.gain_tenths = peq::uses_gain(f.type) ? static_cast<int16_t>(peq::kMinGainTenths + static_cast<int>(next() % (peq::kMaxGainTenths - peq::kMinGainTenths + 1)))
                                                   : int16_t{0};
        }
        eq.preamp_tenths = peq::kMinPreampTenths + static_cast<int>(next() % (peq::kMaxPreampTenths - peq::kMinPreampTenths + 1));
        if (!peq::valid(eq)) continue;
        const std::string text = ae::ExportEqualizerApo(eq);
        MaximusParametricEq back{}, wide{};
        ae::ImportReport report;
        const bool plain = ae::ImportEqualizerApo(text, back, &report) && Same(back, eq) && report.adjusted == 0 && report.ignored == 0 && report.preamp;
        const bool encoded = ae::ImportEqualizerApo(flow::DecodeText(Utf16(net::Utf8ToWide(Replace(text, "\r\n", n % 3 ? "\r" : "\n")), n % 2 == 1, n % 4 != 3)), wide) &&
                             Same(wide, eq);
        exact += plain && encoded;
        if (!(plain && encoded)) Note("round trip %d failed:\n%s", n, text.c_str());
    }
    Expect(exact == 200, "200 random corrections come back exactly, as UTF-8 or UTF-16 with any line ending", "%d of 200", exact);
}

// ---------------------------------------------------------------- Stepped-tone measurement at other rates and delays
void MeasurementRates() {
    namespace m = maximus_studio::measurement;
    struct Run {
        DWORD output, input;
        size_t delay;
    };
    for (const Run run : {Run{44100, 48000, 0}, Run{48000, 44100, 1}, Run{96000, 96000, 4410}, Run{22050, 22050, 30011}, Run{16000, 48000, 12345}}) {
        const auto bands = m::Bands(run.output, run.input);
        const double nyquist = 0.45 * std::min(run.output, run.input);
        Expect(bands.size() >= ae::kMinPoints && bands.back() <= nyquist && std::is_sorted(bands.begin(), bands.end()),
               "the test bands fit both devices", "%lu/%lu: %zu bands up to %.0f Hz", run.output, run.input, bands.size(), bands.empty() ? 0.0 : bands.back());
        const size_t first = m::kLead + m::kMarker + m::kGap;
        std::vector<float> raw(run.delay + first + bands.size() * m::kStep + m::kRate);
        for (size_t i = run.delay; i < raw.size(); ++i) {
            const size_t t = i - run.delay;
            const size_t band = t < first ? 0 : (t - first) / m::kStep;
            const float gain = band < bands.size() && bands[band] >= 1000 ? 0.5f : 1.0f;
            raw[i] = gain * m::Stimulus(t, bands) + 0.00001f * std::sin(static_cast<float>(i) * 0.7f);
        }
        ae::Curve curve;
        const bool ok = m::Analyze(raw, bands, curve) == m::Take::Ok && curve.hz == bands && ae::Valid(curve);
        double worst = 0.0;
        for (size_t i = 0; ok && i < bands.size(); ++i)
            worst = std::max(worst, std::abs(curve.db[i] - curve.db.front() + (bands[i] >= 1000 ? 6.0206 : 0.0)));
        Expect(ok && worst < 0.12, "a delayed recording gives back a 6 dB step at every rate", "%lu/%lu delay %zu: worst %.3f dB", run.output, run.input,
               run.delay, worst);
    }
}

constexpr wchar_t kUserKey[] = L"Software\\MaximusAudio\\Studio";

LSTATUS PutBytes(HKEY root, const wchar_t* path, const void* data, DWORD bytes, DWORD type = REG_BINARY) {
    HKEY key = nullptr;
    LSTATUS status = RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS) return status;
    status = RegSetValueExW(key, maximus_settings::kParametricEqValue, 0, type, static_cast<const BYTE*>(data), bytes);
    RegCloseKey(key);
    return status;
}

LSTATUS PutEq(HKEY root, const wchar_t* path, const MaximusParametricEq& eq) { return PutBytes(root, path, &eq, sizeof(eq)); }

void DropEq(HKEY root, const wchar_t* path) { RegDeleteKeyValueW(root, path, maximus_settings::kParametricEqValue); }

// What the effect does with the machine copy: strict, anything invalid is an error and no correction.
LSTATUS ReadByEffect(MaximusParametricEq& eq) {
    HKEY key = nullptr;
    LSTATUS status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (status != ERROR_SUCCESS) return status;
    status = maximus_settings::ReadParametricEq(key, eq);
    RegCloseKey(key);
    return status;
}

void Registry() {
    using maximus_studio::ReadParametricEq;
    using maximus_studio::RestoreDefaultComposition;
    using maximus_studio::WriteParametricEq;
    const MaximusParametricEq mine = Eq({Filter(MAXIMUS_PEQ_PEAK, 250, 1.4, -3.5), Filter(MAXIMUS_PEQ_HIGH_SHELF, 9000, 0.7, 2.0)}, -20);
    const MaximusParametricEq other = Eq({Filter(MAXIMUS_PEQ_LOW_SHELF, 90, 0.7, 4.0)}, -40);
    MaximusParametricEq read{};

    namespace m = maximus_studio::measurement;
    m::Device sampled{44100, {{80, 125, 250, 500, 1000, 2000, 4000, 8000}, {-5, -3, -1, 0, 1, 0, -2, -4}}}, recalled;
    std::vector<std::wstring> devices;
    Check(m::CreateDevice(L"My monitor", sampled) == ERROR_SUCCESS &&
          m::CreateDevice(L"my MONITOR", sampled) == ERROR_ALREADY_EXISTS &&
          m::ListDevices(devices) == ERROR_SUCCESS && devices == std::vector<std::wstring>{L"My monitor"} &&
          m::ReadDevice(devices.front(), recalled) == ERROR_SUCCESS && recalled.rate == sampled.rate &&
          recalled.response.hz == sampled.response.hz && recalled.response.db == sampled.response.db,
          "a personal device persists independently of live endpoints and cannot be overwritten by a duplicate");
    sampled.response.hz[5] = 12;
    Check(m::CreateDevice(L"Invalid", sampled) == ERROR_INVALID_DATA, "invalid measured bands cannot be saved");
    Check(ReadParametricEq(read) == ERROR_FILE_NOT_FOUND && Same(read, peq::off), "nothing stored: not found, and no correction");

    const LSTATUS unsaved = WriteParametricEq(mine);
    Expect(unsaved == ERROR_FILE_NOT_FOUND || unsaved == ERROR_PATH_NOT_FOUND, "saving without the effect tells that it is missing", "status %ld", static_cast<long>(unsaved));
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, mine), "the user's copy is read back");

    HKEY key = nullptr;
    const bool created = RegCreateKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, nullptr, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, nullptr, &key, nullptr) == ERROR_SUCCESS;
    Check(created, "the private machine key can be created");
    if (key) RegCloseKey(key);
    Check(ReadByEffect(read) == ERROR_SUCCESS && Same(read, peq::off), "the effect applies nothing until a correction is published");
    const LSTATUS restored = RestoreDefaultComposition();
    Expect(restored == ERROR_SUCCESS, "the default composition can be restored", "status %ld", static_cast<long>(restored));
    Check(ReadByEffect(read) == ERROR_SUCCESS && Same(read, mine), "the correction of the user is published to the effect again");

    Check(WriteParametricEq(other) == ERROR_SUCCESS, "saving with the effect installed succeeds");
    Check(ReadByEffect(read) == ERROR_SUCCESS && Same(read, other), "the effect reads the saved correction");
    PutEq(HKEY_CURRENT_USER, kUserKey, mine);
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, other), "the machine copy wins over the user's copy");
    RestoreDefaultComposition();
    Check(ReadByEffect(read) == ERROR_SUCCESS && Same(read, other), "a restore does not overwrite a correction the effect already has");
    DropEq(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath);
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, mine), "without a machine copy the user's copy is read");
    RestoreDefaultComposition();
    Check(ReadByEffect(read) == ERROR_SUCCESS && Same(read, mine), "a restore publishes the user's copy when the effect has none");

    // Switching the correction off is a stored state too: it must win over an older enabled copy.
    MaximusParametricEq disabled = mine;
    disabled.enabled = 0;
    Check(WriteParametricEq(disabled) == ERROR_SUCCESS && ReadParametricEq(read) == ERROR_SUCCESS && !read.enabled && Same(read, disabled), "a disabled correction is stored as it is");
    Check(ReadByEffect(read) == ERROR_SUCCESS && peq::is_off(read), "and the effect applies nothing");

    // Damaged values are ignored by the studio and refused by the effect.
    PutEq(HKEY_CURRENT_USER, kUserKey, other);
    const BYTE truncated[10] = {};
    PutBytes(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, truncated, sizeof(truncated));
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, other), "a value that is too short is ignored by the studio");
    Check(ReadByEffect(read) == ERROR_INVALID_DATA && Same(read, peq::off), "and refused by the effect");

    std::vector<BYTE> oversize(sizeof(MaximusParametricEq) + 8, 0);
    std::memcpy(oversize.data(), &mine, sizeof(mine));
    PutBytes(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, oversize.data(), static_cast<DWORD>(oversize.size()));
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, other), "a value that is too long is ignored by the studio");
    Check(ReadByEffect(read) != ERROR_SUCCESS && Same(read, peq::off), "and refused by the effect");

    const DWORD number = 7;
    PutBytes(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, &number, sizeof(number), REG_DWORD);
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, other), "a value of another type is ignored by the studio");
    Check(ReadByEffect(read) != ERROR_SUCCESS && Same(read, peq::off), "and refused by the effect");

    const auto broken = [&](const char* what, void (*damage)(MaximusParametricEq&)) {
        MaximusParametricEq bad = mine;
        damage(bad);
        PutEq(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, bad);
        Expect(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, other), "the studio ignores an invalid record", "%s", what);
        Expect(ReadByEffect(read) == ERROR_INVALID_DATA && Same(read, peq::off), "and the effect refuses it", "%s", what);
    };
    broken("too many filters", [](MaximusParametricEq& e) { e.count = 17; });
    broken("unknown type", [](MaximusParametricEq& e) { e.filter[0].type = 9; });
    broken("frequency out of range", [](MaximusParametricEq& e) { e.filter[1].hz = 5; });
    broken("gain on a pass filter", [](MaximusParametricEq& e) { e.filter[0].type = MAXIMUS_PEQ_HIGH_PASS; });
    broken("leftover filter", [](MaximusParametricEq& e) { e.filter[5].hz = 1000; });
    broken("preamp out of range", [](MaximusParametricEq& e) { e.preamp_tenths = 500; });
    broken("enabled flag", [](MaximusParametricEq& e) { e.enabled = 2; });

    // The studio never saves an invalid record: the effect would refuse it.
    MaximusParametricEq wrecked = mine;
    wrecked.count = 99;
    wrecked.filter[0].hz = 1;
    wrecked.filter[1].type = 12;
    wrecked.preamp_tenths = -9000;
    wrecked.filter[7].gain_tenths = 99;
    Check(WriteParametricEq(wrecked) == ERROR_SUCCESS, "a wrecked record can be saved");
    MaximusParametricEq expected = wrecked;
    peq::sanitize(expected);
    Check(ReadByEffect(read) == ERROR_SUCCESS && Same(read, expected) && peq::valid(read), "it is sanitized on the way, so the effect accepts it");
    Check(ReadParametricEq(read) == ERROR_SUCCESS && Same(read, expected), "and the studio reads the same record");

    // Neighbours in the same key are left alone.
    MaximusRoom room = maximus_room::Preset(3);
    Check(maximus_studio::WriteRoom(room) == ERROR_SUCCESS, "the room can be saved next to the correction");
    MaximusRoom roomRead{};
    Check(maximus_studio::ReadRoom(roomRead) == ERROR_SUCCESS && std::memcmp(&roomRead, &room, sizeof(room)) == 0 && ReadParametricEq(read) == ERROR_SUCCESS && Same(read, expected),
          "the room and the correction do not disturb each other");
}

// Measured devices named in any script: stored under their composed name, unique whatever the case, listed in order.
void UnicodeDevices() {
    namespace m = maximus_studio::measurement;
    const m::Device sampled{48000, {{80, 125, 250, 500, 1000, 2000, 4000, 8000}, {-4, -2, -1, 0, 1, 0, -1, -3}}};
    m::Device recalled;
    Check(m::CreateDevice(L"Cafe\u0301", sampled) == ERROR_INVALID_DATA && m::CreateDevice(L" Caf\u00E9", sampled) == ERROR_INVALID_DATA &&
              m::CreateDevice(L"Caf\u00E9\u200B", sampled) == ERROR_INVALID_DATA,
          "a name that is not clean (decomposed, padded, invisible character) is refused as typed");
    const std::wstring cafe = flow::CleanDeviceName(L" Cafe\u0301\u200B ");
    Check(cafe == L"Caf\u00E9" && m::CreateDevice(cafe, sampled) == ERROR_SUCCESS, "its clean form is saved");
    Check(m::CreateDevice(L"CAF\u00C9", sampled) == ERROR_ALREADY_EXISTS, "the same name in capitals is the same device");
    const std::wstring world = L"\U0001F3A7 \u30D8\u30C3\u30C9\u30DB\u30F3 \u2013 \u0633\u0645\u0627\u0639\u0629 \u00D1";
    Check(flow::ValidDeviceName(world) && m::CreateDevice(world, sampled) == ERROR_SUCCESS && m::ReadDevice(world, recalled) == ERROR_SUCCESS &&
              recalled.response.db == sampled.response.db,
          "a name with emoji, kana and Arabic is saved and read back");
    Check(m::CreateDevice(L"\u00C9couteurs 10", sampled) == ERROR_SUCCESS && m::CreateDevice(L"\u00C9couteurs 9", sampled) == ERROR_SUCCESS,
          "names that differ by a number are distinct");
    std::vector<std::wstring> names, sorted;
    Check(m::ListDevices(names) == ERROR_SUCCESS && names.size() == 5, "every device is listed");
    sorted = names;
    flow::SortNames(sorted);
    const auto at = [&](const std::wstring& name) { return std::find(names.begin(), names.end(), name) - names.begin(); };
    Check(names == sorted && at(L"\u00C9couteurs 9") + 1 == at(L"\u00C9couteurs 10") && at(L"Caf\u00E9") < at(L"\u00C9couteurs 9"),
          "the list is in the order of the user: accents with their letter, numbers by value");
}

struct StoredValue {
    bool present = false;
    std::vector<BYTE> bytes;
    bool operator==(const StoredValue&) const = default;
};

StoredValue ReadReal(HKEY root, const wchar_t* path, DWORD wowFlag) {
    StoredValue value;
    DWORD size = 0;
    const DWORD flags = RRF_RT_REG_BINARY | wowFlag;
    if (RegGetValueW(root, path, maximus_settings::kParametricEqValue, flags, nullptr, nullptr, &size) != ERROR_SUCCESS) return value;
    value.bytes.resize(size);
    value.present = RegGetValueW(root, path, maximus_settings::kParametricEqValue, flags, nullptr, value.bytes.data(), &size) == ERROR_SUCCESS;
    if (!value.present) value.bytes.clear();
    return value;
}
} // namespace

int wmain() {
    maximus_studio::SetUiLanguage(L"en");
    const auto started = std::chrono::steady_clock::now();
    Parsing();
    SampledResponse();
    Interpolation();
    Accuracy();
    Models();
    Targets();
    Ranges();
    Progress();
    Preamp();
    ApoText();
    Typeset();
    Robustness();
    Decoding();
    Files();
    PageTexts();
    PresetSearch();
    DeviceNames();
    OptimizerMatrix();
    RoundTrips();
    MeasurementRates();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    const StoredValue realUser = ReadReal(HKEY_CURRENT_USER, kUserKey, 0);
    const StoredValue realMachine = ReadReal(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, RRF_SUBKEY_WOW6464KEY);
    {
        PrivateHive machine, user;
        const bool hives = machine.Open(L"machine") && user.Open(L"user") &&
                           RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine.Root()) == ERROR_SUCCESS &&
                           RegOverridePredefKey(HKEY_CURRENT_USER, user.Root()) == ERROR_SUCCESS;
        Check(hives, "the private registry hives could not be set up");
        if (hives) {
            Registry();
            UnicodeDevices();
        }
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    }
    Check(ReadReal(HKEY_CURRENT_USER, kUserKey, 0) == realUser &&
              ReadReal(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, RRF_SUBKEY_WOW6464KEY) == realMachine,
          "the real correction values were left alone");

    if (!g_failures) std::printf("[OK Auto EQ] fits and checks in %.1f s\n", seconds);
    return g_failures ? 1 : 0;
}

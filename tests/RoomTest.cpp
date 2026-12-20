// Offline checks of the room of the "My room" ambience: the model (validation, clamping, reverberation time, speaker
// geometry), the logic of the room editor (grid, hit tests, keyboard and pointer moves, resizing, materials) and the
// storage of the room in the registry. The registry part runs on private hives: the real settings are never written.
#include <windows.h>

#include "MaximusRoom.h"
#include "MaximusSettings.h"
#include "PrivateRegistry.h"
#include "RoomEditor.h"
#include "StudioCore.h"

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace {
namespace model = maximus_room;
namespace editor = maximus_studio::room_editor;

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

// A check that reports the measured values.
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

bool Near(float a, float b, float tolerance = 0.01f) { return std::fabs(a - b) <= tolerance; }
bool SameBytes(const MaximusRoom& a, const MaximusRoom& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }
bool SameBytes(const MaximusRoomLayout& a, const MaximusRoomLayout& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

constexpr float kDegrees = 180.0f / model::kPi;
constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
constexpr float kInfinity = std::numeric_limits<float>::infinity();

// The living room with another size and the same absorption on every surface.
MaximusRoom Sized(float width, float depth, float height, float absorption) {
    MaximusRoom room = model::Default();
    room.width_m = width;
    room.depth_m = depth;
    room.height_m = height;
    for (float& coefficient : room.absorption) coefficient = absorption;
    return room;
}

void Presets() {
    for (int i = 0; i < model::kPresetCount; ++i) {
        const MaximusRoom room = model::Preset(i);
        Expect(model::Valid(room), "a preset is a valid room", "preset %d", i);
        MaximusRoom sanitized = room;
        model::Sanitize(sanitized);
        Expect(SameBytes(room, sanitized), "Sanitize leaves a valid room untouched", "preset %d", i);
        Expect(editor::MatchingPreset(room) == i, "a preset is recognized as itself", "preset %d: %d", i,
               editor::MatchingPreset(room));
        const float left = model::SpeakerAzimuthDeg(room, 0), right = model::SpeakerAzimuthDeg(room, 1);
        Expect(Near(left, -30.0f, 0.05f) && Near(right, 30.0f, 0.05f), "the speakers of a preset are at 30 degrees on each side",
               "preset %d: %.2f, %.2f", i, left, right);
        Expect(Near(model::SpeakerSpanDeg(room), 60.0f, 0.1f), "the span of a preset is 60 degrees", "preset %d: %.2f", i,
               model::SpeakerSpanDeg(room));
        Expect(Near(model::SpeakerElevationDeg(room, 0), 0.0f) && Near(model::SpeakerElevationDeg(room, 1), 0.0f),
               "the speakers of a preset are at the height of the ears", "preset %d", i);
        Expect(Near(model::SpeakerDistance(room, 0), model::SpeakerDistance(room, 1), 0.001f),
               "the speakers of a preset are at the same distance", "preset %d", i);
    }
    Check(editor::SameRoom(model::Default(), model::Preset(2)), "the default room is the living room");
    MaximusRoom edited = model::Preset(3);
    edited.absorption[4] += 0.1f;
    Check(editor::MatchingPreset(edited) == -1, "an edited preset is no preset any more");
}

void Reverberation() {
    // Eyring: 0.161 V / (-S ln(1 - a)); a cube of 5 m with an absorption of 0.2 gives 0.601 s.
    const float cube = model::Rt60(Sized(5.0f, 5.0f, 5.0f, 0.2f));
    Expect(Near(cube, 0.601f, 0.003f), "RT60 follows the Eyring formula", "%.4f s", cube);

    float previous = 1e9f;
    bool shorter = true;
    for (const float absorption : {0.03f, 0.1f, 0.3f, 0.6f, 0.95f}) {
        const float rt60 = model::Rt60(Sized(6.0f, 7.0f, 3.0f, absorption));
        shorter = shorter && rt60 < previous;
        previous = rt60;
    }
    Check(shorter, "RT60 falls when the surfaces absorb more");

    previous = 0.0f;
    bool longer = true;
    for (const float side : {2.0f, 4.0f, 8.0f, 16.0f}) {
        const float rt60 = model::Rt60(Sized(side, side, 3.0f, 0.2f));
        longer = longer && rt60 > previous;
        previous = rt60;
    }
    Check(longer, "RT60 grows with the size of the room");

    const float longest = model::Rt60(Sized(30.0f, 30.0f, 12.0f, 0.02f)), shortest = model::Rt60(Sized(1.5f, 1.5f, 1.8f, 0.99f));
    Expect(longest == 12.0f && shortest == 0.05f, "RT60 stays between 0.05 s and 12 s", "%.3f s, %.3f s", longest, shortest);
    Check(model::Rt60(model::Preset(0)) < model::Rt60(model::Preset(2)) && model::Rt60(model::Preset(2)) < model::Rt60(model::Preset(5)),
          "the desk rings less than the living room, which rings less than the hall");

    MaximusRoom padded = model::Default();
    padded.absorption[4] = padded.absorption[5] = 0.9f;
    Check(model::Rt60(padded) < model::Rt60(model::Default()), "an absorbing floor and ceiling shorten the reverberation");
}

void Geometry() {
    // Speakers on a line 2 m in front of a centered listener, at 30 degrees on each side.
    const float absorption[MAXIMUS_ROOM_SURFACES] = {0.2f, 0.2f, 0.2f, 0.2f, 0.2f, 0.2f};
    MaximusRoom room = model::Make(6.0f, 8.0f, 3.0f, absorption, 2.0f, 30.0f);
    Expect(Near(room.listener_m[0], 3.0f, 0.001f) && Near(room.listener_m[1], 2.6f, 0.001f) && Near(room.listener_m[2], 1.1f, 0.001f),
           "the listener is centered, 2 m from the line of the speakers", "%.3f, %.3f, %.3f", room.listener_m[0],
           room.listener_m[1], room.listener_m[2]);
    const float distance = 2.0f / std::cos(30.0f / kDegrees);
    Expect(Near(model::SpeakerDistance(room, 0), distance, 0.001f), "the distance to a speaker", "%.4f m instead of %.4f m",
           model::SpeakerDistance(room, 0), distance);

    room.speaker_m[0][2] += 1.0f;
    const float raised = std::atan2(1.0f, distance) * kDegrees;
    Expect(Near(model::SpeakerElevationDeg(room, 0), raised, 0.01f), "the elevation of a raised speaker", "%.3f instead of %.3f",
           model::SpeakerElevationDeg(room, 0), raised);

    room = model::Preset(2);
    room.listener_yaw_deg = 30.0f;
    Expect(Near(model::SpeakerAzimuthDeg(room, 0), -60.0f, 0.05f) && Near(model::SpeakerAzimuthDeg(room, 1), 0.0f, 0.05f),
           "turning the listener to the right moves the azimuths to the left", "%.2f, %.2f", model::SpeakerAzimuthDeg(room, 0),
           model::SpeakerAzimuthDeg(room, 1));
    room.listener_yaw_deg = -170.0f;
    Expect(Near(model::SpeakerAzimuthDeg(room, 1), -160.0f, 0.05f), "an azimuth wraps around at 180 degrees", "%.2f",
           model::SpeakerAzimuthDeg(room, 1));
    Expect(Near(model::SpeakerSpanDeg(room), 60.0f, 0.1f), "the span does not depend on where the listener looks", "%.2f",
           model::SpeakerSpanDeg(room));
}

void Validation() {
    const auto rejected = [](const char* what, auto&& spoil) {
        MaximusRoom room = model::Preset(2);
        spoil(room);
        Check(!model::Valid(room), what);
        model::Sanitize(room);
        Expect(model::Valid(room), "Sanitize makes the room valid", "after: %s", what);
    };
    rejected("a wrong version is rejected", [](MaximusRoom& r) { r.version = 2; });
    rejected("a width below the minimum is rejected", [](MaximusRoom& r) { r.width_m = 1.4f; });
    rejected("a width above the maximum is rejected", [](MaximusRoom& r) { r.width_m = 30.5f; });
    rejected("a height above the maximum is rejected", [](MaximusRoom& r) { r.height_m = 12.5f; });
    rejected("a non-finite size is rejected", [](MaximusRoom& r) { r.depth_m = kNan; });
    rejected("an absorption below the minimum is rejected", [](MaximusRoom& r) { r.absorption[3] = 0.01f; });
    rejected("an absorption above the maximum is rejected", [](MaximusRoom& r) { r.absorption[5] = 1.0f; });
    rejected("a non-finite absorption is rejected", [](MaximusRoom& r) { r.absorption[0] = kNan; });
    rejected("a direction above 180 degrees is rejected", [](MaximusRoom& r) { r.listener_yaw_deg = 180.5f; });
    rejected("a listener inside a wall is rejected", [](MaximusRoom& r) { r.listener_m[0] = 0.05f; });
    rejected("a speaker in the ceiling is rejected", [](MaximusRoom& r) { r.speaker_m[1][2] = r.height_m - 0.05f; });
    rejected("a non-finite position is rejected", [](MaximusRoom& r) { r.speaker_m[0][1] = kNan; });
    rejected("a reserved word is rejected", [](MaximusRoom& r) { r.reserved[7] = 1; });

    MaximusRoom wrecked = model::Preset(1);
    wrecked.width_m = kNan;
    wrecked.depth_m = 99.0f;
    wrecked.height_m = 0.1f;
    wrecked.absorption[0] = kInfinity;
    wrecked.absorption[1] = 7.0f;
    wrecked.absorption[2] = -1.0f;
    wrecked.listener_m[0] = kNan;
    wrecked.listener_m[1] = -5.0f;
    wrecked.listener_m[2] = 1000.0f;
    wrecked.speaker_m[0][0] = 500.0f;
    wrecked.speaker_m[1][2] = kNan;
    wrecked.listener_yaw_deg = 725.0f;
    wrecked.reserved[3] = 9;
    wrecked.version = 77;
    model::Sanitize(wrecked);
    const MaximusRoom fallback = model::Default();
    Expect(wrecked.width_m == fallback.width_m && wrecked.depth_m == 30.0f && Near(wrecked.height_m, 1.8f, 1e-4f),
           "a non-finite size takes the default, the others are clamped", "%.2f x %.2f x %.2f", wrecked.width_m, wrecked.depth_m,
           wrecked.height_m);
    Expect(wrecked.absorption[0] == fallback.absorption[0] && wrecked.absorption[1] == 0.99f && wrecked.absorption[2] == 0.02f,
           "absorptions are clamped, a non-finite one takes the default", "%.2f, %.2f, %.2f", wrecked.absorption[0],
           wrecked.absorption[1], wrecked.absorption[2]);
    Expect(wrecked.listener_m[0] == fallback.listener_m[0] && Near(wrecked.listener_m[1], 0.1f, 1e-4f) &&
               Near(wrecked.listener_m[2], 1.7f, 1e-4f),
           "positions are brought inside the walls", "%.2f, %.2f, %.2f", wrecked.listener_m[0], wrecked.listener_m[1],
           wrecked.listener_m[2]);
    Expect(Near(wrecked.speaker_m[0][0], 4.4f, 1e-4f) && wrecked.speaker_m[1][2] == fallback.speaker_m[1][2],
           "a speaker outside takes the nearest point, a non-finite coordinate the default", "%.2f, %.2f", wrecked.speaker_m[0][0],
           wrecked.speaker_m[1][2]);
    bool cleared = true;
    for (const uint32_t word : wrecked.reserved) cleared = cleared && word == 0;
    Check(cleared && wrecked.version == MAXIMUS_ROOM_VERSION, "Sanitize clears the reserved words and sets the version");
    MaximusRoom again = wrecked;
    model::Sanitize(again);
    Check(SameBytes(wrecked, again), "Sanitize does not change a room it has already repaired");

    const struct { float given, wanted; } turns[] = {{725.0f, 5.0f},  {-270.0f, 90.0f}, {270.0f, -90.0f}, {180.5f, -179.5f},
                                                    {kNan, 0.0f},    {180.0f, 180.0f}, {-180.0f, -180.0f}};
    for (const auto& turn : turns) {
        MaximusRoom room = model::Default();
        room.listener_yaw_deg = turn.given;
        model::Sanitize(room);
        Expect(Near(room.listener_yaw_deg, turn.wanted, 1e-3f), "a direction is brought into -180..180", "%.1f gives %.2f",
               turn.given, room.listener_yaw_deg);
    }
}

// Hostile input: some words of a valid room replaced by random bits (NaN, infinities, huge values, a wrong version...).
void SanitizeFuzz() {
    static_assert(sizeof(MaximusRoom) % sizeof(std::uint32_t) == 0);
    std::uint32_t state = 0x2545F491u;
    const auto next = [&state] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    constexpr int kRounds = 4000, kWords = static_cast<int>(sizeof(MaximusRoom) / sizeof(std::uint32_t));
    int broken = 0, repaired = 0;
    for (int round = 0; round < kRounds; ++round) {
        MaximusRoom room = model::Preset(round % model::kPresetCount);
        std::uint32_t words[kWords];
        std::memcpy(words, &room, sizeof(room));
        const int hits = 1 + static_cast<int>(next() % 12);
        for (int hit = 0; hit < hits; ++hit) words[next() % kWords] = next();
        std::memcpy(&room, words, sizeof(room));
        broken += model::Valid(room) ? 0 : 1;
        model::Sanitize(room);
        repaired += model::Valid(room) ? 1 : 0;
    }
    Expect(repaired == kRounds, "Sanitize always gives a valid room", "%d of %d", repaired, kRounds);
    Expect(broken > kRounds / 2, "the damaged rooms of the check are mostly invalid", "%d of %d", broken, kRounds);
}

void Grid() {
    Check(Near(editor::Snap(0.26f, 0.1f), 0.3f, 1e-4f) && Near(editor::Snap(0.24f, 0.1f), 0.2f, 1e-4f), "Snap goes to the nearest line");
    Check(editor::Snap(0.26f, 0.0f) == 0.26f, "Snap without a grid keeps the value");
    // A key press always moves one cell, also from between two lines (after a pointer drag on a finer grid).
    Check(Near(editor::NextLine(2.234f, 0.1f, 1), 2.3f, 1e-3f) && Near(editor::NextLine(2.234f, 0.1f, -1), 2.2f, 1e-3f),
          "NextLine from between two lines");
    Check(Near(editor::NextLine(2.3f, 0.1f, 1), 2.4f, 1e-3f) && Near(editor::NextLine(2.3f, 0.1f, -1), 2.2f, 1e-3f),
          "NextLine from a line moves one cell");
    Check(editor::Confine(-3.0f, 4.5f) == model::kWallMargin && Near(editor::Confine(99.0f, 4.5f), 4.4f, 1e-4f) &&
              editor::Confine(2.0f, 4.5f) == 2.0f,
          "Confine keeps a point out of the walls");
    Check(Near(editor::WrapDegrees(190.0f), -170.0f, 1e-3f) && Near(editor::WrapDegrees(-190.0f), 170.0f, 1e-3f) &&
              Near(editor::WrapDegrees(360.0f), 0.0f, 1e-3f) && Near(editor::WrapDegrees(-540.0f), -180.0f, 1e-3f),
          "WrapDegrees");
    Check(Near(editor::SnapYaw(1.4f), 0.0f, 1e-4f) && Near(editor::SnapYaw(-2.4f), 0.0f, 1e-4f) &&
              Near(editor::SnapYaw(3.4f), 3.0f, 1e-4f) && Near(editor::SnapYaw(44.6f), 45.0f, 1e-4f) &&
              Near(editor::SnapYaw(190.4f), -170.0f, 1e-4f),
          "SnapYaw: whole degrees, magnet on straight ahead");
    Check(editor::GridStep(20.0f) == 1.0f && editor::GridStep(16.0f) == 1.0f && editor::GridStep(15.9f) == 5.0f &&
              editor::GridStep(4.0f) == 5.0f && editor::GridStep(3.9f) == 0.0f,
          "GridStep follows the zoom of the plan");
}

void PlanView() {
    MaximusRoom room = model::Default(); // 4.5 x 5 m
    const editor::Plan plan = editor::FitPlan(room, 800.0f, 400.0f, 20.0f);
    Expect(Near(plan.scale, 72.0f, 1e-3f) && Near(plan.left, 238.0f, 1e-3f) && Near(plan.top, 20.0f, 1e-3f) &&
               Near(plan.right(), 562.0f, 1e-3f) && Near(plan.bottom(), 380.0f, 1e-3f),
           "the plan fills the height, keeps the aspect ratio and is centered", "scale %.3f, left %.2f, top %.2f", plan.scale, plan.left,
           plan.top);
    const editor::PointF pixel = plan.ToPixel(1.25f, 3.5f), back = plan.ToMetres(pixel.x, pixel.y);
    Check(Near(back.x, 1.25f, 1e-4f) && Near(back.y, 3.5f, 1e-4f), "ToMetres undoes ToPixel");
    const editor::Plan tiny = editor::FitPlan(room, 0.0f, 0.0f, 20.0f);
    Check(tiny.scale > 0.0f && std::isfinite(tiny.left) && std::isfinite(tiny.top), "a plan fits a window with no room to draw in");

    const editor::PointF left = plan.ToPixel(room.speaker_m[0][0], room.speaker_m[0][1]);
    const editor::PointF head = plan.ToPixel(room.listener_m[0], room.listener_m[1]);
    Check(editor::HitTest(room, plan, {left.x + 3.0f, left.y - 2.0f}, 10.0f) == editor::kLeftSpeaker, "a click on the left speaker");
    Check(editor::HitTest(room, plan, {head.x - 4.0f, head.y + 4.0f}, 10.0f) == editor::kListener, "a click on the listener");
    Check(editor::HitTest(room, plan, {0.0f, 0.0f}, 10.0f) == -1, "a click on nothing");
    Check(editor::HitTest(room, plan, {left.x + 11.0f, left.y}, 10.0f) == -1, "a click just outside the disc");

    // Overlapping items: the nearest center wins, and only an exact tie goes to the item that has the keyboard focus.
    MaximusRoom stacked = room;
    std::memcpy(stacked.speaker_m[1], stacked.speaker_m[0], sizeof(stacked.speaker_m[0]));
    Check(editor::HitTest(stacked, plan, left, 10.0f, editor::kRightSpeaker) == editor::kRightSpeaker &&
              editor::HitTest(stacked, plan, left, 10.0f, editor::kLeftSpeaker) == editor::kLeftSpeaker,
          "the focused item wins a tie");
    stacked.speaker_m[1][0] += 4.0f / plan.scale;
    Check(editor::HitTest(stacked, plan, {left.x + 3.5f, left.y}, 10.0f, editor::kLeftSpeaker) == editor::kRightSpeaker &&
              editor::HitTest(stacked, plan, {left.x + 0.5f, left.y}, 10.0f, editor::kRightSpeaker) == editor::kLeftSpeaker,
          "the nearest item wins, focused or not");

    const float yaws[] = {-150.0f, -90.0f, -30.0f, 0.0f, 45.0f, 90.0f, 135.0f};
    bool handles = true;
    for (const float yaw : yaws) {
        room.listener_yaw_deg = yaw;
        const editor::PointF handle = editor::YawHandle(room, plan, 40.0f);
        handles = handles && Near(editor::YawFromPixel(room, plan, handle), yaw, 0.01f) &&
                  Near(std::hypot(handle.x - head.x, handle.y - head.y), 40.0f, 0.01f);
    }
    Check(handles, "the direction handle and the angle read from it agree");
    room.listener_yaw_deg = 0.0f;
    const editor::PointF ahead = editor::YawHandle(room, plan, 40.0f);
    Check(Near(ahead.x, head.x, 0.01f) && ahead.y < head.y, "straight ahead is toward the front wall, at the top of the plan");

    // A short handle overlaps the disc of the listener: the closer center wins.
    Check(editor::Pick(room, plan, {head.x, head.y}, 12.0f, 10.0f, 12.0f) == editor::kListener &&
              editor::Pick(room, plan, {head.x, head.y - 8.0f}, 12.0f, 10.0f, 12.0f) == editor::kTurnHandle &&
              editor::Pick(room, plan, {head.x, head.y - 40.0f}, 12.0f, 40.0f, 12.0f) == editor::kTurnHandle &&
              editor::Pick(room, plan, left, 12.0f, 40.0f, 12.0f) == editor::kLeftSpeaker &&
              editor::Pick(room, plan, {0.0f, 0.0f}, 12.0f, 40.0f, 12.0f) == -1,
          "Pick: an item, the direction handle or nothing");
}

void Moves() {
    MaximusRoom room = model::Default();
    editor::Place(room, editor::kLeftSpeaker, 2.123f, 1.987f, 0.05f);
    Expect(Near(room.speaker_m[0][0], 2.10f, 1e-3f) && Near(room.speaker_m[0][1], 2.00f, 1e-3f), "Place snaps to the grid",
           "%.3f, %.3f", room.speaker_m[0][0], room.speaker_m[0][1]);
    editor::Place(room, editor::kListener, -3.0f, 100.0f, 0.05f);
    Expect(room.listener_m[0] == model::kWallMargin && Near(room.listener_m[1], room.depth_m - model::kWallMargin, 1e-4f),
           "Place keeps the item out of the walls", "%.3f, %.3f", room.listener_m[0], room.listener_m[1]);

    room = model::Default();
    room.listener_m[0] = 2.234f;
    Check(editor::Nudge(room, editor::kListener, editor::Move::Right, editor::Step::Normal) && Near(room.listener_m[0], 2.3f, 1e-3f),
          "a key press moves to the next line of the grid");
    Check(editor::Nudge(room, editor::kListener, editor::Move::Left, editor::Step::Normal) && Near(room.listener_m[0], 2.2f, 1e-3f),
          "and back");
    Check(editor::Nudge(room, editor::kListener, editor::Move::Left, editor::Step::Fine) && Near(room.listener_m[0], 2.19f, 1e-3f),
          "fine step: 1 cm");
    Check(editor::Nudge(room, editor::kListener, editor::Move::Right, editor::Step::Coarse) && Near(room.listener_m[0], 2.5f, 1e-3f),
          "coarse step: 50 cm");
    const float y = room.listener_m[1];
    Check(editor::Nudge(room, editor::kListener, editor::Move::Front, editor::Step::Normal) && room.listener_m[1] < y &&
              editor::Nudge(room, editor::kListener, editor::Move::Back, editor::Step::Normal) &&
              editor::Nudge(room, editor::kListener, editor::Move::Back, editor::Step::Normal) && room.listener_m[1] > y,
          "front is toward the top of the plan, back toward the bottom");
    const float z = room.listener_m[2];
    Check(editor::Nudge(room, editor::kListener, editor::Move::Up, editor::Step::Normal) && room.listener_m[2] > z &&
              editor::Nudge(room, editor::kListener, editor::Move::Down, editor::Step::Coarse) && room.listener_m[2] < z,
          "up and down change the height");

    room.speaker_m[0][0] = model::kWallMargin;
    Check(!editor::Nudge(room, editor::kLeftSpeaker, editor::Move::Left, editor::Step::Normal) && room.speaker_m[0][0] == model::kWallMargin,
          "a wall stops the move, and nothing is reported as changed");
    room.speaker_m[1][2] = room.height_m - model::kWallMargin;
    Check(!editor::Nudge(room, editor::kRightSpeaker, editor::Move::Up, editor::Step::Coarse), "the ceiling stops the move");
    Check(!editor::Nudge(room, -1, editor::Move::Left, editor::Step::Normal) &&
              !editor::Nudge(room, editor::kItemCount, editor::Move::Left, editor::Step::Normal),
          "no item, no move");

    room = model::Default();
    Check(editor::Nudge(room, editor::kListener, editor::Move::TurnRight, editor::Step::Normal) && Near(room.listener_yaw_deg, 5.0f, 1e-3f) &&
              editor::Nudge(room, editor::kListener, editor::Move::TurnRight, editor::Step::Fine) && Near(room.listener_yaw_deg, 6.0f, 1e-3f) &&
              editor::Nudge(room, editor::kListener, editor::Move::TurnLeft, editor::Step::Coarse) && Near(room.listener_yaw_deg, 0.0f, 1e-3f),
          "the listener turns by 5, 1 and 15 degrees");
    room.listener_yaw_deg = -175.0f;
    Check(editor::Nudge(room, editor::kListener, editor::Move::TurnLeft, editor::Step::Normal) && Near(room.listener_yaw_deg, -180.0f, 1e-3f) &&
              editor::Nudge(room, editor::kListener, editor::Move::TurnLeft, editor::Step::Normal) && Near(room.listener_yaw_deg, 175.0f, 1e-3f),
          "the direction wraps around");
    const float yaw = room.listener_yaw_deg;
    Check(!editor::Nudge(room, editor::kLeftSpeaker, editor::Move::TurnLeft, editor::Step::Normal) && room.listener_yaw_deg == yaw,
          "a speaker does not turn");
}

void Resetting() {
    for (int i = 0; i < model::kPresetCount; ++i) {
        MaximusRoom room = model::Preset(i);
        room.speaker_m[0][0] = 0.3f;
        room.speaker_m[0][1] = 2.0f;
        room.speaker_m[0][2] = 1.6f;
        room.speaker_m[1][0] = room.width_m - 0.2f;
        room.speaker_m[1][1] = 0.4f;
        room.speaker_m[1][2] = 0.5f;
        room.listener_yaw_deg = 40.0f;
        editor::ResetSpeakers(room);
        Expect(editor::SameRoom(room, model::Preset(i)), "Reset brings the standard triangle back around the listener",
               "preset %d: azimuths %.2f, %.2f, direction %.1f", i, model::SpeakerAzimuthDeg(room, 0), model::SpeakerAzimuthDeg(room, 1),
               room.listener_yaw_deg);
    }
    // A narrow room: the triangle narrows and stays inside.
    MaximusRoom narrow = Sized(1.6f, 4.0f, 2.5f, 0.2f);
    narrow.listener_m[0] = 0.8f;
    narrow.listener_m[1] = 2.0f;
    editor::ResetSpeakers(narrow);
    Expect(model::Valid(narrow) && model::SpeakerSpanDeg(narrow) < 60.0f && model::SpeakerSpanDeg(narrow) > 10.0f,
           "Reset narrows the triangle in a narrow room", "span %.1f", model::SpeakerSpanDeg(narrow));
    MaximusRoom close = model::Default();
    close.listener_m[1] = 0.3f;
    editor::ResetSpeakers(close);
    Check(model::Valid(close) && close.listener_m[1] >= model::kWallMargin + editor::kMinSpeakerLine - 1e-4f,
          "Reset moves a listener who is too close to the front wall");
    MaximusRoom wrecked = model::Default();
    wrecked.width_m = kNan;
    wrecked.listener_m[1] = kNan;
    editor::ResetSpeakers(wrecked);
    Check(model::Valid(wrecked), "Reset repairs a wrecked room");
}

void Sizes() {
    MaximusRoom room = model::Default(); // 4.5 x 5 x 2.6 m, centered setup
    const float line = room.speaker_m[0][1], seat = room.listener_m[1];
    editor::Resize(room, 0, 6.0f);
    Expect(room.width_m == 6.0f && Near(room.listener_m[0], 3.0f, 1e-3f) && Near(model::SpeakerSpanDeg(room), 60.0f, 0.1f),
           "a wider room keeps a centered setup centered, with the same triangle", "width %.2f, listener at %.3f, span %.2f", room.width_m,
           room.listener_m[0], model::SpeakerSpanDeg(room));
    editor::Resize(room, 1, 8.0f);
    Check(room.depth_m == 8.0f && room.speaker_m[0][1] == line && room.listener_m[1] == seat,
          "a deeper room keeps the distance of the setup from the front wall");
    editor::Resize(room, 1, 2.0f);
    Check(model::Valid(room) && room.depth_m == 2.0f, "a room too shallow for the setup is repaired, not refused");

    // A setup that fits the smaller room but sticks out of it slides forward as one block.
    room = model::Default();
    room.speaker_m[0][1] = room.speaker_m[1][1] = 3.0f;
    room.listener_m[1] = 4.0f;
    const float distance = model::SpeakerDistance(room, 0);
    editor::Resize(room, 1, 3.5f);
    Expect(model::Valid(room) && Near(room.listener_m[1], 3.4f, 1e-3f) && Near(room.speaker_m[0][1], 2.4f, 1e-3f) &&
               Near(model::SpeakerDistance(room, 0), distance, 1e-3f),
           "a setup that no longer fits slides inside as one block", "listener y %.3f, speaker y %.3f, distance %.3f instead of %.3f",
           room.listener_m[1], room.speaker_m[0][1], model::SpeakerDistance(room, 0), distance);

    room = model::Default();
    editor::Resize(room, 0, 0.2f);
    Check(model::Valid(room) && room.width_m == model::kMinSize[0], "a width below the minimum stops at the minimum");
    editor::Resize(room, 1, 99.0f);
    Check(model::Valid(room) && room.depth_m == model::kMaxSize[1], "a depth above the maximum stops at the maximum");
    room = model::Default();
    editor::Resize(room, 2, 12.0f);
    room.listener_m[2] = room.speaker_m[0][2] = room.speaker_m[1][2] = 5.0f;
    editor::Resize(room, 2, 1.8f);
    Expect(model::Valid(room) && room.height_m == model::kMinSize[2] && Near(room.listener_m[2], 1.7f, 1e-3f),
           "a low ceiling brings the setup under it", "height %.2f, listener z %.3f", room.height_m, room.listener_m[2]);
}

void Materials() {
    MaximusRoom room = model::Default(); // walls 0.20, 0.20, 0.15, 0.20; floor 0.30; ceiling 0.10
    Check(editor::MaterialOf(room, editor::kWalls) == -1, "walls with different coefficients are a mix");
    Check(editor::MaterialOf(room, editor::kFloor) == model::kCarpet, "a floor at 0.30 is carpet");
    Check(editor::MaterialOf(room, editor::kCeiling) == -1, "a ceiling at 0.10 is none of the listed materials");

    editor::SetMaterial(room, editor::kWalls, model::kWood);
    bool walls = true;
    for (int i = 0; i < 4; ++i) walls = walls && room.absorption[i] == model::kMaterialAbsorption[model::kWood];
    Check(walls && editor::MaterialOf(room, editor::kWalls) == model::kWood, "all four walls take the material");
    Check(room.absorption[4] == model::Default().absorption[4] && room.absorption[5] == model::Default().absorption[5],
          "the floor and the ceiling are left alone");

    bool everywhere = true;
    for (int group = 0; group < editor::kGroupCount; ++group) {
        for (int material = 0; material < model::kMaterialCount; ++material) {
            editor::SetMaterial(room, group, material);
            everywhere = everywhere && editor::MaterialOf(room, group) == material;
        }
    }
    Check(everywhere, "every material can be set and found again on every group of surfaces");

    const MaximusRoom before = room;
    editor::SetMaterial(room, editor::kFloor, -1);
    editor::SetMaterial(room, editor::kFloor, model::kMaterialCount);
    Check(SameBytes(room, before), "an unknown material changes nothing");

    MaximusRoom soft = model::Default(), hard = model::Default();
    editor::SetMaterial(soft, editor::kWalls, model::kCurtains);
    editor::SetMaterial(soft, editor::kCeiling, model::kAcousticPanel);
    for (int group = 0; group < editor::kGroupCount; ++group) editor::SetMaterial(hard, group, model::kConcrete);
    const float living = model::Rt60(model::Default());
    Expect(model::Rt60(soft) < living && living < model::Rt60(hard), "curtains and panels deaden the room, concrete makes it ring",
           "%.2f < %.2f < %.2f s", model::Rt60(soft), living, model::Rt60(hard));
}

void Comparing() {
    const MaximusRoom a = model::Default();
    MaximusRoom b = a;
    Check(editor::SameRoom(a, b, 0.0f), "a room is the same as its copy");
    b.listener_m[1] += 0.004f;
    Check(editor::SameRoom(a, b), "a difference under the tolerance is the same room");
    b.listener_m[1] += 0.01f;
    Check(!editor::SameRoom(a, b), "a difference above the tolerance is another room");
    b = a;
    b.absorption[3] += 0.05f;
    Check(!editor::SameRoom(a, b), "another absorption is another room");
    b = a;
    b.listener_yaw_deg = 10.0f;
    Check(!editor::SameRoom(a, b), "another direction is another room");
    b = a;
    b.speaker_m[1][2] += 0.2f;
    Check(!editor::SameRoom(a, b), "another speaker height is another room");
}

void Numbers() {
    Check(editor::FormatNumber(4.5f, 1) == L"4.5" && editor::FormatNumber(4.5f, 1, L',') == L"4,5" &&
              editor::FormatNumber(1.25f, 2, L',') == L"1,25" && editor::FormatNumber(12.0f, 0) == L"12" &&
              editor::FormatNumber(0.05f, 2) == L"0.05",
          "numbers are written with the decimal separator of the display language");
}

void Labels() {
    std::set<std::wstring> presets, materials;
    for (int i = 0; i < model::kPresetCount; ++i) presets.insert(maximus_studio::RoomPresetLabel(i));
    for (int i = 0; i < model::kMaterialCount; ++i) materials.insert(maximus_studio::RoomMaterialLabel(i));
    Check(presets.size() == static_cast<size_t>(model::kPresetCount) && presets.count(L"?") == 0, "every preset has its own name");
    Check(materials.size() == static_cast<size_t>(model::kMaterialCount) && materials.count(L"?") == 0, "every material has its own name");
    Check(std::wstring(maximus_studio::RoomPresetLabel(-1)) == L"?" && std::wstring(maximus_studio::RoomPresetLabel(model::kPresetCount)) == L"?" &&
              std::wstring(maximus_studio::RoomMaterialLabel(model::kMaterialCount)) == L"?",
          "an unknown preset or material is shown as a question mark");
}

void RoomLayouts() {
    const uint32_t expectedCounts[MAXIMUS_ROOM_LAYOUT_COUNT] = {2, 3, 4, 4, 6, 7, 8, 8, 10, 12, 16};
    MaximusRoom room = model::Default();
    bool valid = true;
    for (uint32_t id = 0; id < MAXIMUS_ROOM_LAYOUT_COUNT; ++id) {
        MaximusRoomLayout layout{};
        maximus_room_layout::AutoPlace(layout, room, id);
        valid = valid && layout.layout == id && layout.speaker_count == expectedCounts[id] &&
                layout.channel_mask == maximus_room_layout::Mask(id) && maximus_room_layout::Valid(layout, room);
        for (uint32_t i = 0; i < layout.speaker_count; ++i)
            valid = valid && maximus_room::Inside(room, layout.speaker_m[i]) &&
                    maximus_room_layout::SpeakerName(editor::LayoutSpeakerBit(layout, i))[0] != L'?';
    }
    Check(valid, "every supported channel layout has its channel count, labels and in-room auto-placement");

    MaximusRoomLayout stereo = maximus_room_layout::Default(room);
    Check(stereo.speaker_count == 2 && SameBytes(room, [&] {
              MaximusRoom copy = room;
              std::memcpy(copy.speaker_m, stereo.speaker_m, sizeof(copy.speaker_m));
              return copy;
          }()),
          "the default 2.0 layout reuses the room's existing stereo positions");

    MaximusRoomLayout layout{};
    maximus_room_layout::AutoPlace(layout, room, MAXIMUS_ROOM_LAYOUT_7_1_4);
    const editor::Plan plan = editor::FitPlan(room, 800.0f, 400.0f, 20.0f);
    const editor::PointF first = plan.ToPixel(layout.speaker_m[0][0], layout.speaker_m[0][1]);
    Check(editor::HitTestLayout(room, layout, plan, first, 10.0f) == 0 &&
              editor::PickLayout(room, layout, plan, first, 10.0f, 40.0f, 12.0f) == 0,
          "the multichannel editor can hit and select a speaker in mask order");
    const float oldX = layout.speaker_m[0][0];
    editor::PlaceLayoutItem(room, layout, 0, oldX + 0.3f, layout.speaker_m[0][1], editor::kMouseSnap);
    Check(Near(layout.speaker_m[0][0], oldX + 0.3f, 1e-3f), "dragging a speaker places it on the editor grid");
    const float oldZ = layout.speaker_m[0][2];
    Check(editor::NudgeLayout(room, layout, 0, editor::Move::Up, editor::Step::Normal) &&
              Near(layout.speaker_m[0][2], oldZ + editor::kNormalStep, 1e-3f),
          "keyboard height controls move a selected multichannel speaker");
    Check(!editor::NudgeLayout(room, layout, 0, editor::Move::TurnLeft, editor::Step::Normal),
          "a speaker cannot turn the listener");

    MaximusRoomLayout invalid = layout;
    invalid.layout = MAXIMUS_ROOM_LAYOUT_COUNT;
    invalid.speaker_m[0][0] = kNan;
    maximus_room_layout::Sanitize(invalid, room);
    Check(maximus_room_layout::Valid(invalid, room) && invalid.layout == MAXIMUS_ROOM_LAYOUT_2_0,
          "sanitizing a broken layout restores a valid in-room 2.0 layout");
}

constexpr wchar_t kUserKey[] = L"Software\\MaximusAudio\\Studio";

LSTATUS PutBytes(HKEY root, const wchar_t* path, const void* data, DWORD bytes, DWORD type = REG_BINARY,
                 const wchar_t* valueName = maximus_settings::kRoomValue) {
    HKEY key = nullptr;
    LSTATUS status = RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS) return status;
    status = RegSetValueExW(key, valueName, 0, type, static_cast<const BYTE*>(data), bytes);
    RegCloseKey(key);
    return status;
}

LSTATUS PutRoom(HKEY root, const wchar_t* path, const MaximusRoom& room) { return PutBytes(root, path, &room, sizeof(room)); }
LSTATUS PutLayout(HKEY root, const wchar_t* path, const MaximusRoomLayout& layout) {
    return PutBytes(root, path, &layout, sizeof(layout), REG_BINARY, maximus_settings::kRoomLayoutValue);
}

void DropRoom(HKEY root, const wchar_t* path) { RegDeleteKeyValueW(root, path, maximus_settings::kRoomValue); }
void DropLayout(HKEY root, const wchar_t* path) { RegDeleteKeyValueW(root, path, maximus_settings::kRoomLayoutValue); }

// What the effect does with the machine copy: strict, anything invalid is an error and the default room.
LSTATUS ReadByEffect(MaximusRoom& room) {
    HKEY key = nullptr;
    LSTATUS status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (status != ERROR_SUCCESS) return status;
    status = maximus_settings::ReadRoom(key, room);
    RegCloseKey(key);
    return status;
}

LSTATUS ReadByEffectLayout(MaximusRoomLayout& layout) {
    HKEY key = nullptr;
    LSTATUS status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (status != ERROR_SUCCESS) return status;
    MaximusRoom room{};
    status = maximus_settings::ReadRoom(key, room);
    if (status == ERROR_SUCCESS) status = maximus_settings::ReadRoomLayout(key, room, layout);
    RegCloseKey(key);
    return status;
}

void Registry() {
    using maximus_studio::ReadRoom;
    using maximus_studio::ReadRoomLayout;
    using maximus_studio::RestoreDefaultComposition;
    using maximus_studio::WriteRoom;
    using maximus_studio::WriteRoomLayout;
    const MaximusRoom fallback = model::Default();
    MaximusRoom mine = model::Preset(5);
    mine.listener_m[0] += 1.0f;
    mine.absorption[2] = 0.6f;
    mine.listener_yaw_deg = -20.0f;
    const MaximusRoom other = model::Preset(0);
    MaximusRoom read{};
    MaximusRoomLayout layout{};
    MaximusRoomLayout mineLayout{};
    maximus_room_layout::AutoPlace(mineLayout, mine, MAXIMUS_ROOM_LAYOUT_7_1_4);
    MaximusRoomLayout otherLayout{};
    maximus_room_layout::AutoPlace(otherLayout, other, MAXIMUS_ROOM_LAYOUT_5_1);

    Check(ReadRoom(read) == ERROR_FILE_NOT_FOUND && SameBytes(read, fallback), "nothing stored: not found, and the default room");
    Check(ReadRoomLayout(layout) == ERROR_FILE_NOT_FOUND && SameBytes(layout, maximus_room_layout::Default(fallback)),
          "nothing stored: not found, and the default 2.0 layout");

    // The effect is not installed: only the user's copy is saved, and the caller is told.
    const LSTATUS unsaved = WriteRoom(mine);
    Expect(unsaved == ERROR_FILE_NOT_FOUND || unsaved == ERROR_PATH_NOT_FOUND, "saving without the effect tells that it is missing",
           "status %ld", static_cast<long>(unsaved));
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, mine), "the user's copy is read back");
    const LSTATUS layoutUnsaved = WriteRoomLayout(mineLayout);
    Expect(layoutUnsaved == ERROR_FILE_NOT_FOUND || layoutUnsaved == ERROR_PATH_NOT_FOUND,
           "saving the room layout without the effect tells that it is missing", "status %ld", static_cast<long>(layoutUnsaved));
    Check(ReadRoomLayout(layout) == ERROR_SUCCESS && SameBytes(layout, mineLayout), "the user's multichannel layout is read back");

    // The effect is installed (again): its key exists but holds no room yet; the studio publishes the user's copy.
    HKEY key = nullptr;
    const bool created = RegCreateKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, nullptr, 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY,
                                         nullptr, &key, nullptr) == ERROR_SUCCESS;
    Check(created, "the private machine key can be created");
    if (key) RegCloseKey(key);
    Check(ReadByEffect(read) == ERROR_SUCCESS && SameBytes(read, fallback), "the effect sees the default room until one is published");
    Check(ReadByEffectLayout(layout) == ERROR_SUCCESS && SameBytes(layout, maximus_room_layout::Default(fallback)),
          "the effect uses the default 2.0 layout until one is published");
    const LSTATUS restored = RestoreDefaultComposition();
    Expect(restored == ERROR_SUCCESS, "the default composition can be restored", "status %ld", static_cast<long>(restored));
    Check(ReadByEffect(read) == ERROR_SUCCESS && SameBytes(read, mine), "the room of the user is published to the effect again");
    Check(ReadByEffectLayout(layout) == ERROR_SUCCESS && SameBytes(layout, mineLayout), "the user's layout is published too");
    DropLayout(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath);
    Check(ReadByEffectLayout(layout) == ERROR_SUCCESS && SameBytes(layout, maximus_room_layout::Default(mine)),
          "the effect defaults a missing machine layout to 2.0");
    RestoreDefaultComposition();
    Check(ReadByEffectLayout(layout) == ERROR_SUCCESS && SameBytes(layout, mineLayout), "a restore publishes the user's layout again");

    // Saving writes both copies; the machine copy is the one that counts.
    Check(WriteRoom(other) == ERROR_SUCCESS, "saving with the effect installed succeeds");
    Check(WriteRoomLayout(otherLayout) == ERROR_SUCCESS, "saving a new multichannel layout succeeds");
    Check(ReadByEffect(read) == ERROR_SUCCESS && SameBytes(read, other), "the effect reads the saved room");
    Check(ReadByEffectLayout(layout) == ERROR_SUCCESS && SameBytes(layout, otherLayout), "the effect reads the saved speaker layout");
    PutRoom(HKEY_CURRENT_USER, kUserKey, mine);
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, other), "the machine copy wins over the user's copy");
    RestoreDefaultComposition();
    Check(ReadByEffect(read) == ERROR_SUCCESS && SameBytes(read, other), "a restore does not overwrite a room the effect already has");
    DropRoom(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath);
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, mine), "without a machine copy the user's copy is read");
    RestoreDefaultComposition();
    Check(ReadByEffect(read) == ERROR_SUCCESS && SameBytes(read, mine), "a restore publishes the user's copy when the effect has none");
    DropRoom(HKEY_CURRENT_USER, kUserKey);
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, mine), "the machine copy alone is enough");

    // Damaged values: the studio ignores one of the wrong size, type or version and sanitizes a hand-edited one; the
    // effect refuses all of them and keeps the default room.
    PutRoom(HKEY_CURRENT_USER, kUserKey, other);
    const BYTE truncated[10] = {};
    PutBytes(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, truncated, sizeof(truncated));
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, other), "a value that is too short is ignored by the studio");
    Check(ReadByEffect(read) == ERROR_INVALID_DATA && SameBytes(read, fallback), "and refused by the effect");

    std::vector<BYTE> oversize(sizeof(MaximusRoom) + 16, 0);
    std::memcpy(oversize.data(), &mine, sizeof(mine));
    PutBytes(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, oversize.data(), static_cast<DWORD>(oversize.size()));
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, other), "a value that is too long is ignored by the studio");
    Check(ReadByEffect(read) != ERROR_SUCCESS && SameBytes(read, fallback), "and refused by the effect");

    const DWORD number = 7;
    PutBytes(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, &number, sizeof(number), REG_DWORD);
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, other), "a value of another type is ignored by the studio");
    Check(ReadByEffect(read) != ERROR_SUCCESS && SameBytes(read, fallback), "and refused by the effect");

    MaximusRoom damaged = mine;
    damaged.version = 2;
    PutRoom(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, damaged);
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, other), "a value of another version is ignored by the studio");
    Check(ReadByEffect(read) == ERROR_INVALID_DATA && SameBytes(read, fallback), "and refused by the effect");

    damaged = mine;
    damaged.width_m = 99.0f;
    damaged.absorption[1] = kNan;
    PutRoom(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, damaged);
    Check(ReadRoom(read) == ERROR_SUCCESS && model::Valid(read) && read.width_m == model::kMaxSize[0] &&
              read.absorption[1] == fallback.absorption[1],
          "a hand-edited value is sanitized by the studio");
    Check(ReadByEffect(read) == ERROR_INVALID_DATA && SameBytes(read, fallback), "and refused by the effect");

    // The studio never saves an invalid room: the effect would refuse it.
    MaximusRoom wrecked = other;
    wrecked.width_m = kNan;
    wrecked.listener_m[1] = -4.0f;
    wrecked.listener_yaw_deg = 725.0f;
    MaximusRoom expected = wrecked;
    model::Sanitize(expected);
    Check(WriteRoom(wrecked) == ERROR_SUCCESS, "a wrecked room can be saved");
    Check(ReadByEffect(read) == ERROR_SUCCESS && SameBytes(read, expected), "it is sanitized on the way, so the effect accepts it");
    Check(ReadRoom(read) == ERROR_SUCCESS && SameBytes(read, expected), "and the studio reads the same room");
}

// Bytes of a real Room value, to prove that the registry part did not touch them.
struct StoredValue {
    bool present = false;
    std::vector<BYTE> bytes;
    bool operator==(const StoredValue&) const = default;
};

StoredValue ReadReal(HKEY root, const wchar_t* path, DWORD wowFlag, const wchar_t* name = maximus_settings::kRoomValue) {
    StoredValue value;
    DWORD size = 0;
    const DWORD flags = RRF_RT_REG_BINARY | wowFlag;
    if (RegGetValueW(root, path, name, flags, nullptr, nullptr, &size) != ERROR_SUCCESS) return value;
    value.bytes.resize(size);
    value.present = RegGetValueW(root, path, name, flags, nullptr, value.bytes.data(), &size) == ERROR_SUCCESS;
    if (!value.present) value.bytes.clear();
    return value;
}
} // namespace

int wmain() {
    maximus_studio::SetUiLanguage(L"en");
    Presets();
    Reverberation();
    Geometry();
    Validation();
    SanitizeFuzz();
    Grid();
    PlanView();
    Moves();
    Resetting();
    Sizes();
    Materials();
    Comparing();
    Numbers();
    Labels();
    RoomLayouts();

    const StoredValue realUser = ReadReal(HKEY_CURRENT_USER, kUserKey, 0);
    const StoredValue realMachine = ReadReal(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, RRF_SUBKEY_WOW6464KEY);
    const StoredValue realUserLayout = ReadReal(HKEY_CURRENT_USER, kUserKey, 0, maximus_settings::kRoomLayoutValue);
    const StoredValue realMachineLayout = ReadReal(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, RRF_SUBKEY_WOW6464KEY,
                                                   maximus_settings::kRoomLayoutValue);
    {
        PrivateHive machine, user;
        const bool hives = machine.Open(L"machine") && user.Open(L"user") &&
                           RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine.Root()) == ERROR_SUCCESS &&
                           RegOverridePredefKey(HKEY_CURRENT_USER, user.Root()) == ERROR_SUCCESS;
        Check(hives, "the private registry hives could not be set up");
        if (hives) Registry();
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    }
    Check(ReadReal(HKEY_CURRENT_USER, kUserKey, 0) == realUser &&
              ReadReal(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, RRF_SUBKEY_WOW6464KEY) == realMachine &&
              ReadReal(HKEY_CURRENT_USER, kUserKey, 0, maximus_settings::kRoomLayoutValue) == realUserLayout &&
              ReadReal(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, RRF_SUBKEY_WOW6464KEY,
                       maximus_settings::kRoomLayoutValue) == realMachineLayout,
          "the real room and layout values were left alone");

    if (!g_failures) std::printf("[OK Room]\n");
    return g_failures ? 1 : 0;
}

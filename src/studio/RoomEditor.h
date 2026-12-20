#pragma once
// Pure logic behind the room editor of the Spatial page (no HWND, no drawing): this header is what the unit tests
// exercise and what RoomEditor.cpp calls from its window procedure.
// Coordinates: the room is a box with x = width (left to right), y = depth (front wall at 0, growing toward the back
// wall) and z = height (floor at 0), all in metres. The plan view maps x to the right and y downward on screen.
// The listener yaw is in degrees, 0 = looking at the front wall, positive = turning clockwise seen from above.
#include "MaximusRoom.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

// Logic of the room editor, without any window: the geometry of the plan view (front wall at the top, x to the right,
// y toward the back wall), the hit tests and the moves of the listener and of the speakers.
namespace maximus_studio::room_editor {

// Keyboard focus order: Tab goes from the left speaker to the right one, then to the listener.
enum Item { kLeftSpeaker, kRightSpeaker, kListener, kItemCount };
// Surface groups that share one material choice in the editor.
enum Group { kWalls, kFloor, kCeiling, kGroupCount };
enum class Move { Left, Right, Front, Back, Up, Down, TurnLeft, TurnRight };
// Keyboard step size: kFineStep, kNormalStep or kCoarseStep metres for a move, 1, 5 or 15 degrees for a turn.
enum class Step { Fine, Normal, Coarse };

inline constexpr int kTurnHandle = kItemCount; // what a pointer can also hit: the direction handle of the listener
// Multichannel layouts (more than two speakers) use their own item numbering: speakers 0..count-1 index
// MaximusRoomLayout::speaker_m, the listener comes right after the maximum speaker count.
inline constexpr int kLayoutListener = MAXIMUS_ROOM_MAX_SPEAKERS;
inline constexpr int kLayoutTurnHandle = kLayoutListener + 1;
inline constexpr float kFineStep = 0.01f, kNormalStep = 0.10f, kCoarseStep = 0.50f; // metres, keyboard
inline constexpr float kMouseSnap = 0.05f;                                           // metres, pointer
inline constexpr float kReferenceHalfAngleDeg = 30.0f;                               // standard stereo triangle
inline constexpr float kMinSpeakerLine = 0.5f; // listener to speaker line, after a reset

// Position (x, y, z in metres) of a stereo item: the listener, or the left or right speaker.
inline float* Position(MaximusRoom& room, int item) {
    return item == kListener ? room.listener_m : room.speaker_m[item == kLeftSpeaker ? 0 : 1];
}
inline const float* Position(const MaximusRoom& room, int item) {
    return item == kListener ? room.listener_m : room.speaker_m[item == kLeftSpeaker ? 0 : 1];
}

// Rounds to the nearest grid line; a step of 0 or less means free movement.
inline float Snap(float value, float step) { return step > 0.0f ? std::round(value / step) * step : value; }

// Next line of the `step` grid in a direction (-1 or +1), so that a key press always moves one cell, also from
// between two lines (after a mouse drag on a finer grid).
inline float NextLine(float value, float step, int direction) {
    const float cells = value / step;
    return (direction < 0 ? std::floor(cells - 0.001f) : std::ceil(cells + 0.001f)) * step;
}

// Keeps an item kWallMargin away from both walls of an axis of the given size.
inline float Confine(float value, float size) {
    return std::clamp(value, maximus_room::kWallMargin, size - maximus_room::kWallMargin);
}

// Normalizes an angle to -180..180 degrees.
inline float WrapDegrees(float degrees) {
    degrees = std::fmod(degrees, 360.0f);
    if (degrees > 180.0f) degrees -= 360.0f;
    if (degrees < -180.0f) degrees += 360.0f;
    return degrees;
}

struct PointF { float x = 0.0f, y = 0.0f; };

// The room drawn in a client rectangle: centered, aspect ratio kept, `inset` pixels left free on every side.
struct Plan {
    float left = 0.0f, top = 0.0f;  // front-left corner of the room, in pixels
    float scale = 1.0f;             // pixels per metre
    float width = 0.0f, depth = 0.0f; // metres
    float right() const { return left + width * scale; }
    float bottom() const { return top + depth * scale; }
    PointF ToPixel(float xMetres, float yMetres) const { return {left + xMetres * scale, top + yMetres * scale}; }
    PointF ToMetres(float xPixels, float yPixels) const { return {(xPixels - left) / scale, (yPixels - top) / scale}; }
};

// Largest scale that fits the whole room in the client area minus the inset, centered; the free sizes are floored
// at one pixel so a tiny window never produces a zero or negative scale.
inline Plan FitPlan(const MaximusRoom& room, float clientWidth, float clientHeight, float inset) {
    Plan plan;
    plan.width = room.width_m;
    plan.depth = room.depth_m;
    const float freeWidth = std::max(clientWidth - 2.0f * inset, 1.0f);
    const float freeHeight = std::max(clientHeight - 2.0f * inset, 1.0f);
    plan.scale = std::min(freeWidth / room.width_m, freeHeight / room.depth_m);
    plan.left = (clientWidth - plan.width * plan.scale) * 0.5f;
    plan.top = (clientHeight - plan.depth * plan.scale) * 0.5f;
    return plan;
}

// Nearest item whose center is within `radius` pixels, -1 if none; an item at the same distance as another one wins
// when it comes first starting from `preferred` (the item that has the keyboard focus).
inline int HitTest(const MaximusRoom& room, const Plan& plan, PointF pixel, float radius, int preferred = -1) {
    int best = -1;
    float bestSquared = 0.0f;
    for (int n = 0; n < kItemCount; ++n) {
        const int item = preferred >= 0 && preferred < kItemCount ? (preferred + n) % kItemCount : n;
        const float* p = Position(room, item);
        const PointF center = plan.ToPixel(p[0], p[1]);
        const float dx = pixel.x - center.x, dy = pixel.y - center.y;
        const float squared = dx * dx + dy * dy;
        if (squared <= radius * radius && (best < 0 || squared < bestSquared)) {
            best = item;
            bestSquared = squared;
        }
    }
    return best;
}

// Handle of the listener's direction: `length` pixels from the head, along the line of sight.
inline PointF YawHandle(const MaximusRoom& room, const Plan& plan, float length) {
    const PointF head = plan.ToPixel(room.listener_m[0], room.listener_m[1]);
    const float yaw = room.listener_yaw_deg * maximus_room::kPi / 180.0f;
    return {head.x + length * std::sin(yaw), head.y - length * std::cos(yaw)};
}

// Inverse of YawHandle: yaw in degrees of the line from the head to the pixel (0 = toward the front wall at the
// top of the plan, positive = clockwise, so atan2 takes the horizontal offset first).
inline float YawFromPixel(const MaximusRoom& room, const Plan& plan, PointF pixel) {
    const PointF head = plan.ToPixel(room.listener_m[0], room.listener_m[1]);
    return std::atan2(pixel.x - head.x, head.y - pixel.y) * 180.0f / maximus_room::kPi;
}

// Direction picked with the pointer: whole degrees, with a magnet on "straight ahead".
inline float SnapYaw(float degrees) {
    const float whole = std::round(degrees);
    return std::fabs(whole) <= 2.0f ? 0.0f : WrapDegrees(whole);
}

// What is under a pointer: an item, kTurnHandle, or -1. On the handle's disc the closer center wins.
inline int Pick(const MaximusRoom& room, const Plan& plan, PointF pixel, float itemRadius, float handleLength,
                float handleRadius, int preferred = -1) {
    const int item = HitTest(room, plan, pixel, itemRadius, preferred);
    const PointF handle = YawHandle(room, plan, handleLength);
    const float handleSquared = (pixel.x - handle.x) * (pixel.x - handle.x) + (pixel.y - handle.y) * (pixel.y - handle.y);
    if (handleSquared > handleRadius * handleRadius) return item;
    if (item < 0) return kTurnHandle;
    const float* p = Position(room, item);
    const PointF center = plan.ToPixel(p[0], p[1]);
    const float itemSquared = (pixel.x - center.x) * (pixel.x - center.x) + (pixel.y - center.y) * (pixel.y - center.y);
    return handleSquared < itemSquared ? kTurnHandle : item;
}

// Bit number in the speaker channel mask of the index-th speaker of a layout (speakers are numbered in mask order);
// 32 when the layout has fewer speakers.
inline uint32_t LayoutSpeakerBit(const MaximusRoomLayout& layout, uint32_t index) {
    uint32_t found = 0;
    for (uint32_t bit = 0; bit < 32; ++bit) {
        if (!(layout.channel_mask & (1u << bit))) continue;
        if (found++ == index) return bit;
    }
    return 32;
}

// Layout counterparts of Position, HitTest, Pick, Place and Nudge: the speakers come from the layout, the listener
// from the room, and an item is a speaker index or kLayoutListener.
inline float* LayoutPosition(MaximusRoom& room, MaximusRoomLayout& layout, int item) {
    return item == kLayoutListener ? room.listener_m : layout.speaker_m[item];
}
inline const float* LayoutPosition(const MaximusRoom& room, const MaximusRoomLayout& layout, int item) {
    return item == kLayoutListener ? room.listener_m : layout.speaker_m[item];
}

// Walks the speakers and then the listener, starting at `preferred` so ties go to the focused item (see HitTest).
inline int HitTestLayout(const MaximusRoom& room, const MaximusRoomLayout& layout, const Plan& plan, PointF pixel,
                         float radius, int preferred = -1) {
    const int count = static_cast<int>(layout.speaker_count) + 1;
    const int start = preferred == kLayoutListener ? static_cast<int>(layout.speaker_count)
                       : preferred >= 0 && preferred < static_cast<int>(layout.speaker_count) ? preferred : 0;
    int best = -1;
    float bestSquared = 0.0f;
    for (int n = 0; n < count; ++n) {
        const int ordinal = (start + n) % count;
        const int item = ordinal == static_cast<int>(layout.speaker_count) ? kLayoutListener : ordinal;
        const float* p = LayoutPosition(room, layout, item);
        const PointF center = plan.ToPixel(p[0], p[1]);
        const float dx = pixel.x - center.x, dy = pixel.y - center.y;
        const float squared = dx * dx + dy * dy;
        if (squared <= radius * radius && (best < 0 || squared < bestSquared)) {
            best = item;
            bestSquared = squared;
        }
    }
    return best;
}

// Pointer picking for layouts: same rule as Pick, but the direction handle answers kLayoutTurnHandle.
inline int PickLayout(const MaximusRoom& room, const MaximusRoomLayout& layout, const Plan& plan, PointF pixel,
                      float itemRadius, float handleLength, float handleRadius, int preferred = -1) {
    const int item = HitTestLayout(room, layout, plan, pixel, itemRadius, preferred);
    const PointF handle = YawHandle(room, plan, handleLength);
    const float handleSquared = (pixel.x - handle.x) * (pixel.x - handle.x) + (pixel.y - handle.y) * (pixel.y - handle.y);
    if (handleSquared > handleRadius * handleRadius) return item;
    if (item < 0) return kLayoutTurnHandle;
    const float* p = item == kLayoutListener ? room.listener_m : layout.speaker_m[item];
    const PointF center = plan.ToPixel(p[0], p[1]);
    const float itemSquared = (pixel.x - center.x) * (pixel.x - center.x) + (pixel.y - center.y) * (pixel.y - center.y);
    return handleSquared < itemSquared ? kLayoutTurnHandle : item;
}

// Pointer move for a layout item: snapped to the grid and kept inside the walls (the height is not touched).
inline void PlaceLayoutItem(MaximusRoom& room, MaximusRoomLayout& layout, int item, float xMetres, float yMetres, float snap) {
    float* position = item == kLayoutListener ? room.listener_m : layout.speaker_m[item];
    position[0] = Confine(Snap(xMetres, snap), room.width_m);
    position[1] = Confine(Snap(yMetres, snap), room.depth_m);
}

// Declared early because NudgeLayout delegates the listener to it; defined below.
inline bool Nudge(MaximusRoom& room, int item, Move move, Step step);

// Keyboard move of a layout item; the listener goes through Nudge, speakers never turn.
inline bool NudgeLayout(MaximusRoom& room, MaximusRoomLayout& layout, int item, Move move, Step step) {
    if (item == kLayoutListener) return Nudge(room, kListener, move, step);
    if (item < 0 || static_cast<uint32_t>(item) >= layout.speaker_count) return false;
    const float distance = step == Step::Fine ? kFineStep : step == Step::Coarse ? kCoarseStep : kNormalStep;
    float* position = layout.speaker_m[item];
    const float before[3] = {position[0], position[1], position[2]};
    switch (move) {
    case Move::Left: position[0] = Confine(NextLine(position[0], distance, -1), room.width_m); break;
    case Move::Right: position[0] = Confine(NextLine(position[0], distance, 1), room.width_m); break;
    case Move::Front: position[1] = Confine(NextLine(position[1], distance, -1), room.depth_m); break;
    case Move::Back: position[1] = Confine(NextLine(position[1], distance, 1), room.depth_m); break;
    case Move::Up: position[2] = Confine(NextLine(position[2], distance, 1), room.height_m); break;
    case Move::Down: position[2] = Confine(NextLine(position[2], distance, -1), room.height_m); break;
    case Move::TurnLeft:
    case Move::TurnRight: return false;
    }
    return position[0] != before[0] || position[1] != before[1] || position[2] != before[2];
}

// Spacing of the grid lines (metres) for a plan drawn at `pixelsPerMetre`; 0 = too small for a grid.
inline float GridStep(float pixelsPerMetre) { return pixelsPerMetre >= 16.0f ? 1.0f : pixelsPerMetre >= 4.0f ? 5.0f : 0.0f; }

// Pointer move: the item goes to the plan position (metres), on the snap grid, inside the walls.
inline void Place(MaximusRoom& room, int item, float xMetres, float yMetres, float snap) {
    float* p = Position(room, item);
    p[0] = Confine(Snap(xMetres, snap), room.width_m);
    p[1] = Confine(Snap(yMetres, snap), room.depth_m);
}

// Keyboard move on the step grid; false when nothing changed (wall reached, or a turn of a speaker).
inline bool Nudge(MaximusRoom& room, int item, Move move, Step step) {
    if (item < 0 || item >= kItemCount) return false;
    const float distance = step == Step::Fine ? kFineStep : step == Step::Coarse ? kCoarseStep : kNormalStep;
    const float turn = step == Step::Fine ? 1.0f : step == Step::Coarse ? 15.0f : 5.0f;
    float* p = Position(room, item);
    const float before[3] = {p[0], p[1], p[2]};
    const float yaw = room.listener_yaw_deg;
    switch (move) {
    case Move::Left: p[0] = Confine(NextLine(p[0], distance, -1), room.width_m); break;
    case Move::Right: p[0] = Confine(NextLine(p[0], distance, 1), room.width_m); break;
    case Move::Front: p[1] = Confine(NextLine(p[1], distance, -1), room.depth_m); break;
    case Move::Back: p[1] = Confine(NextLine(p[1], distance, 1), room.depth_m); break;
    case Move::Up: p[2] = Confine(NextLine(p[2], distance, 1), room.height_m); break;
    case Move::Down: p[2] = Confine(NextLine(p[2], distance, -1), room.height_m); break;
    case Move::TurnLeft:
    case Move::TurnRight:
        if (item != kListener) return false;
        room.listener_yaw_deg = WrapDegrees(NextLine(yaw, turn, move == Move::TurnRight ? 1 : -1));
        break;
    }
    return p[0] != before[0] || p[1] != before[1] || p[2] != before[2] || room.listener_yaw_deg != yaw;
}

// Standard stereo triangle around the listener, who stays where he is: facing the front wall, speakers at +/-30
// degrees on a line near that wall, at ear height. The triangle narrows when the side walls are too close.
inline void ResetSpeakers(MaximusRoom& room) {
    maximus_room::Sanitize(room);
    constexpr float kMargin = maximus_room::kWallMargin;
    constexpr float kLine = 0.6f, kMinHalf = 0.3f;
    float* listener = room.listener_m;
    listener[0] = std::clamp(listener[0], kMargin + kMinHalf, room.width_m - kMargin - kMinHalf);
    listener[1] = std::max(listener[1], kMargin + kMinSpeakerLine);
    const float line = std::min(kLine, listener[1] - kMinSpeakerLine);
    const float reach = std::min(listener[0] - kMargin, room.width_m - kMargin - listener[0]);
    const float half = std::min((listener[1] - line) * std::tan(kReferenceHalfAngleDeg * maximus_room::kPi / 180.0f), reach);
    room.listener_yaw_deg = 0.0f;
    for (int speaker = 0; speaker < 2; ++speaker) {
        room.speaker_m[speaker][0] = listener[0] + (speaker == 0 ? -half : half);
        room.speaker_m[speaker][1] = line;
        room.speaker_m[speaker][2] = listener[2];
    }
    maximus_room::Sanitize(room);
}

// True when every dimension, absorption, position and yaw agrees within `tolerance` (5 mm by default), so tiny
// float differences do not count as a different room (see MatchingPreset).
inline bool SameRoom(const MaximusRoom& a, const MaximusRoom& b, float tolerance = 0.005f) {
    const auto close = [tolerance](float x, float y) { return std::fabs(x - y) <= tolerance; };
    if (!close(a.width_m, b.width_m) || !close(a.depth_m, b.depth_m) || !close(a.height_m, b.height_m)) return false;
    for (int i = 0; i < MAXIMUS_ROOM_SURFACES; ++i)
        if (!close(a.absorption[i], b.absorption[i])) return false;
    for (int axis = 0; axis < 3; ++axis) {
        if (!close(a.listener_m[axis], b.listener_m[axis])) return false;
        for (int speaker = 0; speaker < 2; ++speaker)
            if (!close(a.speaker_m[speaker][axis], b.speaker_m[speaker][axis])) return false;
    }
    return close(a.listener_yaw_deg, b.listener_yaw_deg);
}

// Index of the maximus_room preset the room is, -1 for any other room.
inline int MatchingPreset(const MaximusRoom& room) {
    for (int preset = 0; preset < maximus_room::kPresetCount; ++preset)
        if (SameRoom(room, maximus_room::Preset(preset))) return preset;
    return -1;
}

// Room dimension by axis: 0 width, 1 depth, 2 height.
inline float Size(const MaximusRoom& room, int axis) {
    return axis == 0 ? room.width_m : axis == 1 ? room.depth_m : room.height_m;
}

// Slides the listener and the speakers along the width and the depth, as one block, until they are all inside the
// walls; a block wider than the room is left to Sanitize.
inline void KeepSetupInside(MaximusRoom& room) {
    for (int axis = 0; axis < 2; ++axis) {
        const float lowLimit = maximus_room::kWallMargin, highLimit = Size(room, axis) - maximus_room::kWallMargin;
        float low = highLimit, high = lowLimit;
        for (int item = 0; item < kItemCount; ++item) {
            low = std::min(low, Position(room, item)[axis]);
            high = std::max(high, Position(room, item)[axis]);
        }
        if (high - low > highLimit - lowLimit) continue;
        const float shift = low < lowLimit ? lowLimit - low : high > highLimit ? highLimit - high : 0.0f;
        for (int item = 0; item < kItemCount; ++item) Position(room, item)[axis] += shift;
    }
}

// New size of one axis (0 width, 1 depth, 2 height) with the setup keeping its triangle: along the width it follows
// the listener's relative position, so a centered setup stays centered; along the depth it keeps its distance from
// the front wall.
inline void Resize(MaximusRoom& room, int axis, float metres) {
    float* size[3] = {&room.width_m, &room.depth_m, &room.height_m};
    const float before = *size[axis];
    *size[axis] = std::clamp(metres, maximus_room::kMinSize[axis], maximus_room::kMaxSize[axis]);
    if (axis == 0 && before > 0.0f) {
        const float shift = (room.width_m - before) * room.listener_m[0] / before;
        for (int item = 0; item < kItemCount; ++item) Position(room, item)[0] += shift;
    }
    KeepSetupInside(room);
    maximus_room::Sanitize(room);
}

// Surfaces of a group, in the order of MaximusRoom::absorption: left, right, front and back walls, floor, ceiling.
inline int FirstSurface(int group) { return group == kWalls ? 0 : group == kFloor ? 4 : 5; }
inline int SurfaceCount(int group) { return group == kWalls ? 4 : 1; }

// Material whose coefficient is shared by every surface of the group, -1 for a mix (presets, older edits).
inline int MaterialOf(const MaximusRoom& room, int group) {
    for (int material = 0; material < maximus_room::kMaterialCount; ++material) {
        bool all = true;
        for (int i = 0; i < SurfaceCount(group); ++i)
            all = all && std::fabs(room.absorption[FirstSurface(group) + i] - maximus_room::kMaterialAbsorption[material]) < 0.001f;
        if (all) return material;
    }
    return -1;
}

// Applies one material to every surface of the group; an out-of-range index is ignored.
inline void SetMaterial(MaximusRoom& room, int group, int material) {
    if (material < 0 || material >= maximus_room::kMaterialCount) return;
    for (int i = 0; i < SurfaceCount(group); ++i)
        room.absorption[FirstSurface(group) + i] = maximus_room::kMaterialAbsorption[material];
}

// Number with a fixed count of decimals and the decimal separator of the display language.
inline std::wstring FormatNumber(float value, int decimals, wchar_t point = L'.') {
    wchar_t text[32]{};
    swprintf_s(text, L"%.*f", decimals, value);
    std::wstring result = text;
    std::replace(result.begin(), result.end(), L'.', point);
    return result;
}

} // namespace maximus_studio::room_editor

#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include "MaximusAudio.h"

// Geometry and acoustics of MaximusRoom, shared by the studio (room editor, validation, persistence) and the engine
// (reverberation, speaker angles). Pure functions: no allocation, no Windows dependency.
// Coordinates are in meters, as documented with MaximusRoom: x to the right, y from the front wall to the back wall,
// z up. Angles are in degrees, azimuth 0 straight ahead and positive to the right. A record from the registry or the
// editor must pass Valid before the engine sees it; Sanitize turns arbitrary input into a valid record.
namespace maximus_room {

// Interior size limits per axis (width, depth, height), the ranges documented with MaximusRoom.
inline constexpr float kMinSize[3] = {1.5f, 1.5f, 1.8f};
inline constexpr float kMaxSize[3] = {30.0f, 30.0f, 12.0f};
inline constexpr float kMinAbsorption = 0.02f, kMaxAbsorption = 0.99f;
// Closest distance between a wall and the listener or a speaker.
inline constexpr float kWallMargin = 0.10f;

// Typical broadband absorption coefficient of each material, used by the editor to fill a surface.
enum Material { kConcrete, kPlaster, kWood, kGlass, kCarpet, kCurtains, kAcousticPanel, kMaterialCount };
inline constexpr float kMaterialAbsorption[kMaterialCount] = {0.03f, 0.08f, 0.15f, 0.12f, 0.30f, 0.55f, 0.85f};

inline constexpr float kPi = 3.14159265358979f;

inline bool Finite(float value) { return std::isfinite(value); }

inline float Volume(const MaximusRoom& room) { return room.width_m * room.depth_m * room.height_m; }

// Area in square meters of one surface, indexed like MaximusRoom absorption:
// Left, right, front, back, floor, ceiling.
inline float SurfaceArea(const MaximusRoom& room, int surface) {
    switch (surface) {
    case 0: case 1: return room.depth_m * room.height_m;
    case 2: case 3: return room.width_m * room.height_m;
    default: return room.width_m * room.depth_m;
    }
}

// Eyring reverberation time (s), clamped to 0.05..12 s.
// Eyring rather than Sabine: it stays accurate when the walls are very absorbent (small, treated rooms).
// T60 = 0.161 V / (-S ln(1 - a)) with V the volume, S the total area and a the area-weighted mean absorption.
inline float Rt60(const MaximusRoom& room) {
    float area = 0.0f, absorbed = 0.0f;
    for (int i = 0; i < MAXIMUS_ROOM_SURFACES; ++i) {
        const float surface = SurfaceArea(room, i);
        area += surface;
        absorbed += surface * std::clamp(room.absorption[i], kMinAbsorption, kMaxAbsorption);
    }
    if (area <= 0.0f) return 0.05f;
    const float mean = std::min(absorbed / area, kMaxAbsorption);
    return std::clamp(0.161f * Volume(room) / (-area * std::log(1.0f - mean)), 0.05f, 12.0f);
}

// Straight-line distance in meters from the listener to a speaker (0 left, 1 right).
inline float SpeakerDistance(const MaximusRoom& room, int speaker) {
    const float dx = room.speaker_m[speaker][0] - room.listener_m[0];
    const float dy = room.speaker_m[speaker][1] - room.listener_m[1];
    const float dz = room.speaker_m[speaker][2] - room.listener_m[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Direction of a speaker as heard by the listener: 0 = straight ahead, positive = to the right, in degrees.
inline float SpeakerAzimuthDeg(const MaximusRoom& room, int speaker) {
    const float dx = room.speaker_m[speaker][0] - room.listener_m[0];
    const float dy = room.speaker_m[speaker][1] - room.listener_m[1];
    float degrees = std::atan2(dx, -dy) * 180.0f / kPi - room.listener_yaw_deg;
    while (degrees > 180.0f) degrees -= 360.0f;
    while (degrees < -180.0f) degrees += 360.0f;
    return degrees;
}

// Angle above the horizontal plane of the listener, in degrees; positive when the speaker is higher than the ears.
inline float SpeakerElevationDeg(const MaximusRoom& room, int speaker) {
    const float dx = room.speaker_m[speaker][0] - room.listener_m[0];
    const float dy = room.speaker_m[speaker][1] - room.listener_m[1];
    const float dz = room.speaker_m[speaker][2] - room.listener_m[2];
    return std::atan2(dz, std::sqrt(dx * dx + dy * dy)) * 180.0f / kPi;
}

// Angle between the two speakers seen from the listener.
inline float SpeakerSpanDeg(const MaximusRoom& room) {
    float span = SpeakerAzimuthDeg(room, 1) - SpeakerAzimuthDeg(room, 0);
    while (span > 180.0f) span -= 360.0f;
    while (span < -180.0f) span += 360.0f;
    return std::fabs(span);
}

// True when a point is finite and at least the wall margin away from every wall.
inline bool Inside(const MaximusRoom& room, const float point[3]) {
    const float size[3] = {room.width_m, room.depth_m, room.height_m};
    for (int axis = 0; axis < 3; ++axis)
        if (!Finite(point[axis]) || point[axis] < kWallMargin || point[axis] > size[axis] - kWallMargin) return false;
    return true;
}

// Canonical-form check, all or nothing: current version, every field in its documented range, positions inside the
// room and the reserved words zero. The studio, the engine and the registry reader all rely on it.
inline bool Valid(const MaximusRoom& room) {
    if (room.version != MAXIMUS_ROOM_VERSION) return false;
    const float size[3] = {room.width_m, room.depth_m, room.height_m};
    for (int axis = 0; axis < 3; ++axis)
        if (!Finite(size[axis]) || size[axis] < kMinSize[axis] || size[axis] > kMaxSize[axis]) return false;
    for (float coefficient : room.absorption)
        if (!Finite(coefficient) || coefficient < kMinAbsorption || coefficient > kMaxAbsorption) return false;
    if (!Finite(room.listener_yaw_deg) || room.listener_yaw_deg < -180.0f || room.listener_yaw_deg > 180.0f) return false;
    if (!Inside(room, room.listener_m) || !Inside(room, room.speaker_m[0]) || !Inside(room, room.speaker_m[1])) return false;
    for (uint32_t word : room.reserved)
        if (word) return false;
    return true;
}

// Builds a stereo room: the listener sits on the centerline facing the front wall at the given distance, seated
// (ears at 1.1 m), and the speakers are 0.6 m from the front wall at ear height, each at the half angle (degrees)
// from the listener's axis.
inline MaximusRoom Make(float width, float depth, float height, const float (&absorption)[MAXIMUS_ROOM_SURFACES],
                        float listenerDistance, float halfAngleDeg) {
    MaximusRoom room{};
    room.version = MAXIMUS_ROOM_VERSION;
    room.width_m = width;
    room.depth_m = depth;
    room.height_m = height;
    std::copy(std::begin(absorption), std::end(absorption), room.absorption);
    const float ear = 1.1f, speakerY = 0.6f;
    const float half = listenerDistance * std::tan(halfAngleDeg * kPi / 180.0f);
    room.listener_m[0] = width * 0.5f;
    room.listener_m[1] = speakerY + listenerDistance;
    room.listener_m[2] = ear;
    room.speaker_m[0][0] = width * 0.5f - half;
    room.speaker_m[1][0] = width * 0.5f + half;
    room.speaker_m[0][1] = room.speaker_m[1][1] = speakerY;
    room.speaker_m[0][2] = room.speaker_m[1][2] = ear;
    return room;
}

inline constexpr int kPresetCount = 6;
// Each preset lists its absorption in the order left, right, front, back, floor, ceiling.
// 0 desk (near field), 1 bedroom, 2 living room, 3 home theater, 4 studio control room, 5 large hall.
inline MaximusRoom Preset(int index) {
    static constexpr float desk[] = {0.15f, 0.15f, 0.12f, 0.20f, 0.25f, 0.10f};
    static constexpr float bedroom[] = {0.25f, 0.25f, 0.15f, 0.30f, 0.35f, 0.10f};
    static constexpr float living[] = {0.20f, 0.20f, 0.15f, 0.20f, 0.30f, 0.10f};
    static constexpr float theater[] = {0.35f, 0.35f, 0.30f, 0.35f, 0.40f, 0.30f};
    static constexpr float studio[] = {0.45f, 0.45f, 0.40f, 0.45f, 0.20f, 0.50f};
    static constexpr float hall[] = {0.12f, 0.12f, 0.10f, 0.12f, 0.15f, 0.10f};
    switch (index) {
    case 0: return Make(3.0f, 3.2f, 2.5f, desk, 0.9f, 30.0f);
    case 1: return Make(3.5f, 4.0f, 2.5f, bedroom, 1.8f, 30.0f);
    case 3: return Make(5.0f, 7.0f, 2.7f, theater, 3.0f, 30.0f);
    case 4: return Make(5.5f, 6.5f, 3.0f, studio, 2.0f, 30.0f);
    case 5: return Make(12.0f, 18.0f, 6.0f, hall, 4.0f, 30.0f);
    default: return Make(4.5f, 5.0f, 2.6f, living, 2.2f, 30.0f);
    }
}

// The room used until the user sets one: the living room preset (index 2).
inline MaximusRoom Default() { return Preset(2); }

// Brings any room (editor input, stored data) back to a valid one: non-finite values take the default, the rest is
// clamped so that the listener and the speakers stay inside the walls.
inline void Sanitize(MaximusRoom& room) {
    const MaximusRoom fallback = Default();
    room.version = MAXIMUS_ROOM_VERSION;
    float* size[3] = {&room.width_m, &room.depth_m, &room.height_m};
    const float defaults[3] = {fallback.width_m, fallback.depth_m, fallback.height_m};
    for (int axis = 0; axis < 3; ++axis)
        *size[axis] = std::clamp(Finite(*size[axis]) ? *size[axis] : defaults[axis], kMinSize[axis], kMaxSize[axis]);
    for (int i = 0; i < MAXIMUS_ROOM_SURFACES; ++i)
        room.absorption[i] = std::clamp(Finite(room.absorption[i]) ? room.absorption[i] : fallback.absorption[i],
                                        kMinAbsorption, kMaxAbsorption);
    const auto confine = [&](float point[3], const float preferred[3]) {
        for (int axis = 0; axis < 3; ++axis) {
            const float limit = *size[axis] - kWallMargin;
            point[axis] = std::clamp(Finite(point[axis]) ? point[axis] : preferred[axis], kWallMargin, limit);
        }
    };
    confine(room.listener_m, fallback.listener_m);
    confine(room.speaker_m[0], fallback.speaker_m[0]);
    confine(room.speaker_m[1], fallback.speaker_m[1]);
    float yaw = Finite(room.listener_yaw_deg) ? room.listener_yaw_deg : 0.0f;
    yaw = std::fmod(yaw, 360.0f);
    if (yaw > 180.0f) yaw -= 360.0f;
    if (yaw < -180.0f) yaw += 360.0f;
    room.listener_yaw_deg = yaw;
    std::memset(room.reserved, 0, sizeof(room.reserved));
}

} // namespace maximus_room

// Speaker layouts of a multichannel room. A layout is identified by MaximusRoomLayoutId and fixes the channel mask,
// so the positions stored in MaximusRoomLayout follow the order of the mask bits. Same purity rules as above.
namespace maximus_room_layout {

// Channel mask (SPEAKER_* bits, as in dwChannelMask) of each MaximusRoomLayoutId.
inline constexpr uint32_t kMasks[MAXIMUS_ROOM_LAYOUT_COUNT] = {
    0x00000003u, 0x0000000Bu, 0x0000000Fu, 0x00000033u, 0x0000003Fu, 0x0000013Fu,
    0x0000063Fu, 0x0000503Fu, 0x0000563Fu, 0x0002D63Fu, 0x000FF63Fu};

inline uint32_t SpeakerCount(uint32_t layout) {
    return layout < MAXIMUS_ROOM_LAYOUT_COUNT ? static_cast<uint32_t>(std::popcount(kMasks[layout])) : 0;
}

inline uint32_t Mask(uint32_t layout) { return layout < MAXIMUS_ROOM_LAYOUT_COUNT ? kMasks[layout] : 0; }
inline float RoomSize(const MaximusRoom& room, int axis) {
    return axis == 0 ? room.width_m : axis == 1 ? room.depth_m : room.height_m;
}

// Display names of the layouts, in MaximusRoomLayoutId order.
inline const wchar_t* Name(uint32_t layout) {
    static constexpr const wchar_t* names[] = {L"2.0", L"2.1", L"3.1", L"4.0", L"5.1", L"6.1",
                                               L"7.1", L"5.1.2", L"7.1.2", L"7.1.4", L"9.1.6"};
    return layout < MAXIMUS_ROOM_LAYOUT_COUNT ? names[layout] : L"?";
}

// Abbreviation of a speaker for each bit of the channel mask, in the usual SPEAKER_* order.
inline const wchar_t* SpeakerName(uint32_t maskBit) {
    switch (maskBit) {
    case 0: return L"FL";
    case 1: return L"FR";
    case 2: return L"FC";
    case 3: return L"LFE";
    case 4: return L"BL";
    case 5: return L"BR";
    case 6: return L"FLC";
    case 7: return L"FRC";
    case 8: return L"BC";
    case 9: return L"SL";
    case 10: return L"SR";
    case 11: return L"TC";
    case 12: return L"TFL";
    case 13: return L"TFC";
    case 14: return L"TFR";
    case 15: return L"TBL";
    case 16: return L"TBC";
    case 17: return L"TBR";
    case 18: return L"FWL";
    case 19: return L"FWR";
    default: return L"?";
    }
}

// Places every speaker of a layout around the listener at the usual angle for its mask bit (azimuth 0 ahead,
// positive to the right; elevation above the ears for the height speakers), on a radius of 1.8 m or less when the
// room is shallow. The subwoofer is kept close to the floor. Positions are clamped to stay inside the walls.
inline void AutoPlace(MaximusRoomLayout& layout, const MaximusRoom& room, uint32_t id) {
    const uint32_t selected = id < MAXIMUS_ROOM_LAYOUT_COUNT ? id : MAXIMUS_ROOM_LAYOUT_2_0;
    layout = {};
    layout.version = MAXIMUS_ROOM_LAYOUT_VERSION;
    layout.layout = selected;
    layout.channel_mask = Mask(selected);
    layout.speaker_count = SpeakerCount(selected);
    uint32_t index = 0;
    const float distance = std::min(1.8f, room.depth_m * 0.30f);
    for (uint32_t bit = 0; bit < 32; ++bit) {
        if (!(layout.channel_mask & (1u << bit))) continue;
        float azimuth = 0.0f, elevation = 0.0f, radius = distance;
        switch (bit) {
        case 0: azimuth = -30.0f; break;
        case 1: azimuth = 30.0f; break;
        case 2: azimuth = 0.0f; break;
        case 3: azimuth = 0.0f; radius = 0.45f; break;
        case 4: azimuth = -150.0f; break;
        case 5: azimuth = 150.0f; break;
        case 6: azimuth = -15.0f; break;
        case 7: azimuth = 15.0f; break;
        case 8: azimuth = 180.0f; break;
        case 9: azimuth = -110.0f; break;
        case 10: azimuth = 110.0f; break;
        case 11: azimuth = 0.0f; elevation = 70.0f; break;
        case 12: azimuth = -30.0f; elevation = 45.0f; break;
        case 13: azimuth = 0.0f; elevation = 45.0f; break;
        case 14: azimuth = 30.0f; elevation = 45.0f; break;
        case 15: azimuth = -150.0f; elevation = 45.0f; break;
        case 16: azimuth = 180.0f; elevation = 45.0f; break;
        case 17: azimuth = 150.0f; elevation = 45.0f; break;
        case 18: azimuth = -60.0f; break;
        case 19: azimuth = 60.0f; break;
        }
        float* p = layout.speaker_m[index++];
        const float angle = azimuth * maximus_room::kPi / 180.0f;
        p[0] = room.listener_m[0] + radius * std::sin(angle);
        p[1] = room.listener_m[1] - radius * std::cos(angle);
        p[2] = bit == 3 ? 0.3f : room.listener_m[2] + radius * std::sin(elevation * maximus_room::kPi / 180.0f);
        for (int axis = 0; axis < 3; ++axis)
            p[axis] = std::clamp(p[axis], maximus_room::kWallMargin, RoomSize(room, axis) - maximus_room::kWallMargin);
    }
}

// The stereo layout whose two speakers are the ones of the room itself, so both descriptions agree by default.
inline MaximusRoomLayout Default(const MaximusRoom& room) {
    MaximusRoomLayout result{};
    AutoPlace(result, room, MAXIMUS_ROOM_LAYOUT_2_0);
    result.speaker_m[0][0] = room.speaker_m[0][0];
    result.speaker_m[0][1] = room.speaker_m[0][1];
    result.speaker_m[0][2] = room.speaker_m[0][2];
    result.speaker_m[1][0] = room.speaker_m[1][0];
    result.speaker_m[1][1] = room.speaker_m[1][1];
    result.speaker_m[1][2] = room.speaker_m[1][2];
    return result;
}

// Declared here because Valid below uses it; the definition follows.
inline bool ValidShape(const MaximusRoomLayout& layout);

// Full check against the room the layout belongs to: every used speaker inside the walls, unused slots zero.
inline bool Valid(const MaximusRoomLayout& layout, const MaximusRoom& room) {
    if (!ValidShape(layout)) return false;
    for (uint32_t i = 0; i < MAXIMUS_ROOM_MAX_SPEAKERS; ++i) {
        const float* p = layout.speaker_m[i];
        if (i < layout.speaker_count) {
            if (!maximus_room::Inside(room, p)) return false;
        } else if (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f) return false;
    }
    return true;
}

// Checks the layout alone, without a room: version, identifier, mask and count agree with each other, positions are
// finite and within the largest allowed room, unused slots and reserved words are zero. This is what the engine
// can verify; Valid adds the actual room.
inline bool ValidShape(const MaximusRoomLayout& layout) {
    if (layout.version != MAXIMUS_ROOM_LAYOUT_VERSION || layout.layout >= MAXIMUS_ROOM_LAYOUT_COUNT ||
        layout.channel_mask != Mask(layout.layout) || layout.speaker_count != SpeakerCount(layout.layout)) return false;
    for (uint32_t i = 0; i < MAXIMUS_ROOM_MAX_SPEAKERS; ++i) {
        const float* p = layout.speaker_m[i];
        if (i < layout.speaker_count) {
            if (!maximus_room::Finite(p[0]) || !maximus_room::Finite(p[1]) || !maximus_room::Finite(p[2]) ||
                p[0] < maximus_room::kWallMargin || p[0] > maximus_room::kMaxSize[0] - maximus_room::kWallMargin ||
                p[1] < maximus_room::kWallMargin || p[1] > maximus_room::kMaxSize[1] - maximus_room::kWallMargin ||
                p[2] < maximus_room::kWallMargin || p[2] > maximus_room::kMaxSize[2] - maximus_room::kWallMargin) return false;
        } else if (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f) return false;
    }
    for (uint32_t word : layout.reserved)
        if (word) return false;
    return true;
}

// Brings any layout (editor input, stored data) back to a valid one for this room: the mask and count come from the
// identifier, non-finite positions take the automatic placement, the others are clamped inside the walls, and the
// unused slots are zeroed.
inline void Sanitize(MaximusRoomLayout& layout, const MaximusRoom& room) {
    if (layout.layout >= MAXIMUS_ROOM_LAYOUT_COUNT) layout.layout = MAXIMUS_ROOM_LAYOUT_2_0;
    MaximusRoomLayout fallback{};
    AutoPlace(fallback, room, layout.layout);
    layout.version = MAXIMUS_ROOM_LAYOUT_VERSION;
    layout.channel_mask = fallback.channel_mask;
    layout.speaker_count = fallback.speaker_count;
    for (uint32_t i = 0; i < layout.speaker_count; ++i)
        for (int axis = 0; axis < 3; ++axis) {
            float& value = layout.speaker_m[i][axis];
            const float size = RoomSize(room, axis);
            value = std::clamp(std::isfinite(value) ? value : fallback.speaker_m[i][axis],
                               maximus_room::kWallMargin, size - maximus_room::kWallMargin);
        }
    for (uint32_t i = layout.speaker_count; i < MAXIMUS_ROOM_MAX_SPEAKERS; ++i)
        std::fill(std::begin(layout.speaker_m[i]), std::end(layout.speaker_m[i]), 0.0f);
    std::fill(std::begin(layout.reserved), std::end(layout.reserved), 0u);
}

} // namespace maximus_room_layout

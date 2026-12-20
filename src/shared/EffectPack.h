#pragma once
// Identifiers of the Windows 11 audio effects pack: one pack for playback (render) and one for the microphone
// (capture). Shared by the APO DLL, which exposes one COM class per pack, and by the studio, which asks Windows
// whether a pack is selected on an endpoint. Constants only: no code runs at load time.
#include <guiddef.h>

namespace maximus_pack {
// Pack ids as text: the key under which the INF registers the pack and the id given to Windows to query it.
inline constexpr wchar_t renderId[] = L"{9CB53AC3-BB2C-483C-BBB0-D06263E743BB}";
inline constexpr wchar_t captureId[] = L"{182D1F8C-1EBB-44E8-A46C-EBA1BA834FCE}";
// COM class ids of the APO of each pack; the APO derives its render or capture mode from the class it was created as.
inline constexpr GUID renderApo{0xa524384b, 0x7beb, 0x4118, {0xa0,0x24,0x43,0xf2,0xfb,0xc0,0x57,0xa5}};
inline constexpr GUID captureApo{0x85e2ba6e, 0x27e7, 0x4871, {0xbc,0xaf,0x3d,0x62,0x62,0xc5,0xed,0x82}};
}

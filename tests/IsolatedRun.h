#pragma once
// Test helper shared by the studio test binaries that open real windows (StudioTest --gallery, StudioGallery,
// VisualizerTest). Include it instead of touching the registry directly.
// Isolation: RunIsolated redirects HKLM and HKCU of the whole process to two PrivateHive roots (see PrivateRegistry.h),
// so the studio code under test sees an empty configuration and never reads or writes the real audio settings or user
// profile. Everything is undone before RunIsolated returns.
#include "MaximusSettings.h"
#include "MediaFormats.h"
#include "PrivateRegistry.h"
#include <objbase.h>
#include <thread>

// Runs body in an STA, as in MaximusAudio.exe (Media Engine player, file properties), over private HKLM and HKCU: no
// audio setting or user profile of the real registry is read or modified.
template <typename Body>
bool RunIsolated(Body&& body) {
    // Graphics driver components loaded by the hardware decoder inventory (Settings window) cancel RegOverridePredefKey
    // on their first load: a first read-only inventory loads them before the isolation.
    std::thread([] {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
        (void)maximus_studio::formats::Inspect();
        CoUninitialize();
    }).join();
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return false;
    bool ok = false;
    {
        // The studio settings key is created up front in the private HKLM, so code that opens it for writing succeeds.
        PrivateHive machine, user;
        HKEY settings = nullptr;
        ok = machine.Open(L"machine") && user.Open(L"user") &&
             RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine.Root()) == ERROR_SUCCESS &&
             RegOverridePredefKey(HKEY_CURRENT_USER, user.Root()) == ERROR_SUCCESS &&
             RegCreateKeyExW(machine.Root(), maximus_settings::kKeyPath, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &settings,
                             nullptr) == ERROR_SUCCESS && body();
        // Both predefined roots are restored (override removed) before the hives are destroyed, even when the body fails.
        if (settings) RegCloseKey(settings);
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    }
    CoUninitialize();
    return ok;
}

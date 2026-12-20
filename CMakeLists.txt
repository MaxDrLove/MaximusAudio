cmake_minimum_required(VERSION 3.20)
# Binary and driver version. The Store has its own release sequence in Store.json.
project(MaximusAudio VERSION 1.0.0.0 DESCRIPTION "Audio studio, effects and spatial sound for Windows" LANGUAGES CXX)
# DriverVer date of the effect pack INFs (MM/DD/YYYY): advance it with the version on each release.
set(MAXIMUS_RELEASE_DATE "12/19/2026")
# Deliverables (package, effect pack, Store), separate from the build cache; same folders as scripts/MaximusAudio.ps1.
set(MAXIMUS_DIST_DIR "${PROJECT_SOURCE_DIR}/dist")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static CRT: the sAPO is loaded by audiodg.exe (a service), with no dependency on the VC++ redistributable.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(MAXIMUS_BUILD_APO "Also build the Windows sAPO COM wrapper (Windows SDK)" OFF)

# 1. Static DSP engine (src/engine, public API in include): embedded in the APO and the tests.
add_library(maximus_engine STATIC
    src/engine/MaximusAudio.cpp
    src/engine/EffectRack.h
    src/engine/OutputStage.h
    src/engine/ParametricEqualizer.h
    src/engine/ToneStage.h
    src/engine/UserEqualizer.h
    include/MaximusAudio.h
    include/EqualizerSettings.h
    include/OutputOptionsSettings.h
    include/ParametricEqSettings.h
)
target_compile_definitions(maximus_engine PUBLIC MAXIMUS_STATIC)
target_include_directories(maximus_engine PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# MaximusRoom.h (header-only room geometry helpers) is shared with the studio and the APO.
target_include_directories(maximus_engine PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/shared)
if(MSVC)
    target_compile_options(maximus_engine PRIVATE /W4 /fp:precise)
else()
    target_compile_options(maximus_engine PRIVATE -Wall -Wextra)
endif()

# enable_testing() rather than include(CTest): no CDash dashboard targets (Nightly, Continuous...).
option(BUILD_TESTING "Build the tests run by ctest" ON)
if(BUILD_TESTING)
    enable_testing()
    add_executable(maximus_engine_test tests/EngineTest.cpp)
    target_include_directories(maximus_engine_test PRIVATE src/shared)
    target_link_libraries(maximus_engine_test PRIVATE maximus_engine)
    add_test(NAME maximus_engine_dsp COMMAND maximus_engine_test)
endif()

if(WIN32)
    enable_language(RC)
    # Windows resources shared by the studio and the APO: icon, dialogs, manifest, version.
    set(MAXIMUS_GENERATED_DIR ${CMAKE_BINARY_DIR}/generated)
    configure_file(resources/MaximusVersion.h.in ${MAXIMUS_GENERATED_DIR}/MaximusVersion.h @ONLY)
    set(MAXIMUS_ICON_FILE ${CMAKE_CURRENT_SOURCE_DIR}/resources/MaximusAudio.ico)
    # Rebuild the .rc when the icon or the version changes (Ninja/Makefile generators; MSBuild already tracks the
    # files read by rc.exe).
    set_source_files_properties(resources/MaximusAudio.rc PROPERTIES
        OBJECT_DEPENDS "${MAXIMUS_ICON_FILE};${MAXIMUS_GENERATED_DIR}/MaximusVersion.h;${PROJECT_SOURCE_DIR}/resources/HeadphonePresets.tsv;${PROJECT_SOURCE_DIR}/resources/AutoEqTargets.tsv")

    # Interface languages: each locales/<tag>.po is embedded in the studio as an RCDATA resource named LOCALE_<tag>
    # (read by src/studio/I18n.cpp) and shipped next to the manager script, which reads the same files. A separate
    # .rc keeps a translation edit from rebuilding the resources of the APO.
    file(GLOB MAXIMUS_LOCALE_FILES CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/locales/*.po")
    set(MAXIMUS_LOCALES_RC "${MAXIMUS_GENERATED_DIR}/Locales.rc")
    set(locales_source "LANGUAGE 0x09, 0x01\n")
    foreach(po IN LISTS MAXIMUS_LOCALE_FILES)
        get_filename_component(tag "${po}" NAME_WLE)
        string(REGEX REPLACE "[^A-Za-z0-9]" "_" resource_name "${tag}")
        string(APPEND locales_source "LOCALE_${resource_name} RCDATA \"${po}\"\n")
    endforeach()
    set(locales_current "")
    if(EXISTS "${MAXIMUS_LOCALES_RC}")
        file(READ "${MAXIMUS_LOCALES_RC}" locales_current)
    endif()
    if(NOT locales_current STREQUAL locales_source)
        file(WRITE "${MAXIMUS_LOCALES_RC}" "${locales_source}")
    endif()
    set_source_files_properties("${MAXIMUS_LOCALES_RC}" PROPERTIES OBJECT_DEPENDS "${MAXIMUS_LOCALE_FILES}")

    find_program(MAXIMUS_POWERSHELL powershell.exe PATHS "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0")
    option(MAXIMUS_SIGN "Sign the studio, its APO and the manager (Authenticode SHA256)" ON)
    set(MAXIMUS_SIGN_CERT_THUMBPRINT "" CACHE STRING
        "Thumbprint of a code-signing certificate (CurrentUser\\My or LocalMachine\\My); empty = local self-signed certificate")
    set(MAXIMUS_SIGN_TIMESTAMP_URL "" CACHE STRING "RFC 3161 timestamp server for signing (optional)")
    set(MAXIMUS_SIGN_CERT_FILE ${CMAKE_BINARY_DIR}/MaximusAudio.cer)
    # Fails the build if icon group #101 is missing or does not load at 16-32 px.
    function(maximus_check_icon_resource target)
        if(MAXIMUS_POWERSHELL)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND "${MAXIMUS_POWERSHELL}" -NoProfile -NonInteractive -ExecutionPolicy Bypass
                        -File "${PROJECT_SOURCE_DIR}/scripts/Test-IconResource.ps1"
                        -Path "$<TARGET_FILE:${target}>"
                VERBATIM)
        else()
            message(WARNING "powershell.exe not found: the icon of ${target} will not be checked.")
        endif()
    endfunction()
    # Signs the binary after linking and exports the local certificate for the installer.
    function(maximus_sign_binary target)
        if(NOT MAXIMUS_SIGN)
            return()
        endif()
        if(NOT MAXIMUS_POWERSHELL)
            message(FATAL_ERROR "MAXIMUS_SIGN=ON: Windows PowerShell is required to sign ${target}.")
        endif()
        set(sign_args -Path "$<TARGET_FILE:${target}>" -CertificatePath "${MAXIMUS_SIGN_CERT_FILE}")
        if(MAXIMUS_SIGN_CERT_THUMBPRINT)
            list(APPEND sign_args -Thumbprint "${MAXIMUS_SIGN_CERT_THUMBPRINT}")
        endif()
        if(MAXIMUS_SIGN_TIMESTAMP_URL)
            list(APPEND sign_args -TimestampUrl "${MAXIMUS_SIGN_TIMESTAMP_URL}")
        endif()
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${MAXIMUS_POWERSHELL}" -NoProfile -NonInteractive -ExecutionPolicy Bypass
                    -File "${PROJECT_SOURCE_DIR}/scripts/Sign-MaximusAudio.ps1" ${sign_args}
            VERBATIM)
    endfunction()

    # WebView2 SDK (NuGet Microsoft.Web.WebView2, BSD license: notice reproduced in
    # docs/Licenses-and-Third-Party-Services.md): headers and static loader, no DLL to ship. The engine itself is the
    # Windows Evergreen WebView2 runtime. MAXIMUS_WEBVIEW2_PACKAGE: local copy of the .nupkg to build offline.
    set(MAXIMUS_WEBVIEW2_VERSION "1.0.4370.26")
    set(MAXIMUS_WEBVIEW2_SHA512 "eb2faf9a00433ffd5879266242df494528f7c397df7622ffbaefd2c08437852832bea727446ba784ebf01861b958eac3a75e741ba30ff098d11bc02d5b9159e7")
    set(MAXIMUS_WEBVIEW2_PACKAGE "" CACHE FILEPATH "Already downloaded microsoft.web.webview2.${MAXIMUS_WEBVIEW2_VERSION}.nupkg package (optional)")
    set(MAXIMUS_WEBVIEW2_DIR "${CMAKE_BINARY_DIR}/deps/webview2-${MAXIMUS_WEBVIEW2_VERSION}")
    if(NOT EXISTS "${MAXIMUS_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib")
        set(webview2_archive "${CMAKE_BINARY_DIR}/deps/microsoft.web.webview2.${MAXIMUS_WEBVIEW2_VERSION}.nupkg")
        if(MAXIMUS_WEBVIEW2_PACKAGE)
            configure_file("${MAXIMUS_WEBVIEW2_PACKAGE}" "${webview2_archive}" COPYONLY)
            file(SHA512 "${webview2_archive}" webview2_hash)
            if(NOT webview2_hash STREQUAL MAXIMUS_WEBVIEW2_SHA512)
                message(FATAL_ERROR "MAXIMUS_WEBVIEW2_PACKAGE: unexpected SHA-512 hash.")
            endif()
        else()
            file(DOWNLOAD
                "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${MAXIMUS_WEBVIEW2_VERSION}/microsoft.web.webview2.${MAXIMUS_WEBVIEW2_VERSION}.nupkg"
                "${webview2_archive}" EXPECTED_HASH "SHA512=${MAXIMUS_WEBVIEW2_SHA512}" TLS_VERIFY ON)
        endif()
        file(ARCHIVE_EXTRACT INPUT "${webview2_archive}" DESTINATION "${MAXIMUS_WEBVIEW2_DIR}"
            PATTERNS "LICENSE.txt" "build/native/include/*" "build/native/x64/WebView2LoaderStatic.lib")
    endif()
    add_library(maximus_webview2 INTERFACE)
    target_include_directories(maximus_webview2 SYSTEM INTERFACE "${MAXIMUS_WEBVIEW2_DIR}/build/native/include")
    target_link_libraries(maximus_webview2 INTERFACE "${MAXIMUS_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib")

    # TagLib (tags, cover art and audio properties of the media files; dual-licensed LGPL 2.1 / MPL 1.1, used under the
    # MPL: notice in THIRD-PARTY-NOTICES.txt). Built from the pinned release archive, statically, without zlib.
    # MAXIMUS_TAGLIB_PACKAGE: local copy of taglib-<version>.tar.gz to build offline.
    set(MAXIMUS_TAGLIB_VERSION "2.3.2")
    set(MAXIMUS_TAGLIB_SHA512 "d9f68d075c24cb3535e4ae5e5b062c05d732cbcd7c8a8c0fe4935da27dc7a01e897fd3158f2059e11e46a31b18c3a9caffc66510b7459e1e8c48f29d1ae84c82")
    set(MAXIMUS_TAGLIB_PACKAGE "" CACHE FILEPATH "Already downloaded taglib-${MAXIMUS_TAGLIB_VERSION}.tar.gz archive (optional)")
    set(MAXIMUS_TAGLIB_DIR "${CMAKE_BINARY_DIR}/deps/taglib-${MAXIMUS_TAGLIB_VERSION}")
    set(taglib_archive "${CMAKE_BINARY_DIR}/deps/taglib-${MAXIMUS_TAGLIB_VERSION}.tar.gz")
    if(NOT EXISTS "${taglib_archive}" OR NOT EXISTS "${MAXIMUS_TAGLIB_DIR}/CMakeLists.txt")
        if(MAXIMUS_TAGLIB_PACKAGE)
            configure_file("${MAXIMUS_TAGLIB_PACKAGE}" "${taglib_archive}" COPYONLY)
        else()
            file(DOWNLOAD
                "https://github.com/taglib/taglib/releases/download/v${MAXIMUS_TAGLIB_VERSION}/taglib-${MAXIMUS_TAGLIB_VERSION}.tar.gz"
                "${taglib_archive}" EXPECTED_HASH "SHA512=${MAXIMUS_TAGLIB_SHA512}" TLS_VERIFY ON)
        endif()
    endif()
    file(SHA512 "${taglib_archive}" taglib_hash)
    if(NOT taglib_hash STREQUAL MAXIMUS_TAGLIB_SHA512)
        message(FATAL_ERROR "TagLib: unexpected SHA-512 hash.")
    endif()
    if(NOT EXISTS "${MAXIMUS_TAGLIB_DIR}/CMakeLists.txt")
        file(ARCHIVE_EXTRACT INPUT "${taglib_archive}" DESTINATION "${CMAKE_BINARY_DIR}/deps")
    endif()
    # A function keeps the options of TagLib (BUILD_TESTING...) away from this project's own.
    function(maximus_add_taglib)
        set(BUILD_SHARED_LIBS OFF)
        set(BUILD_TESTING OFF)
        set(BUILD_EXAMPLES OFF)
        set(BUILD_BINDINGS OFF)
        set(WITH_ZLIB OFF)
        add_subdirectory("${MAXIMUS_TAGLIB_DIR}" "${CMAKE_BINARY_DIR}/taglib" EXCLUDE_FROM_ALL)
    endfunction()
    maximus_add_taglib()
    # The target of TagLib only exports its install-tree headers: list the source folders for this build tree.
    add_library(maximus_taglib INTERFACE)
    target_link_libraries(maximus_taglib INTERFACE tag)
    foreach(taglib_dir "" toolkit ape asf dsdiff dsf flac it matroska matroska/ebml mod mp4 mpc mpeg mpeg/id3v1 mpeg/id3v2
                       mpeg/id3v2/frames ogg ogg/flac ogg/opus ogg/speex ogg/vorbis riff riff/aiff riff/wav s3m shorten
                       trueaudio wavpack xm)
        target_include_directories(maximus_taglib SYSTEM INTERFACE "${MAXIMUS_TAGLIB_DIR}/taglib/${taglib_dir}")
    endforeach()
    target_include_directories(maximus_taglib SYSTEM INTERFACE "${CMAKE_BINARY_DIR}/taglib")

    # 2. Studio (src/studio): window, spatial sound, effects, equalizer, devices, mixer and preamp, Direct2D visualizer,
    # media player, karaoke, interface language (I18n) and settings. Library shared by MaximusAudio.exe and its test.
    add_library(maximus_studio_core STATIC
        src/studio/StudioCore.h
        src/studio/AudioDevices.h
        src/studio/AudioDevices.cpp
        src/studio/DevicesPage.cpp
        src/studio/EqualizerControl.cpp
        src/studio/I18n.cpp
        src/studio/Mixer.h
        src/studio/Mixer.cpp
        src/studio/PreampControls.cpp
        src/studio/Settings.cpp
        src/studio/SpatialSound.cpp
        src/studio/StudioLook.h
        src/studio/DialogLook.h
        src/studio/DialogLook.cpp
        src/studio/StudioPages.h
        src/studio/StudioLayout.h
        src/studio/StudioWindow.cpp
        src/studio/EqualizerPage.cpp
        src/studio/SpatialPage.cpp
        src/studio/RoomEditor.h
        src/studio/RoomEditor.cpp
        src/studio/EffectsPage.cpp
        src/studio/VisualizerPage.cpp
        src/studio/PlayerPage.cpp
        src/studio/FullScreenCursor.h
        src/studio/VideoPanel.h
        src/studio/VideoPanel.cpp
        src/studio/WebPlayer.h
        src/studio/WebPlayer.cpp
        src/studio/SettingsDialog.cpp
        src/studio/KaraokePage.cpp
        src/studio/AutoEqPage.cpp
        src/studio/AutoEqCatalog.h
        src/studio/AutoEqMeasurement.h
        src/studio/AutoEqMeasurement.cpp
        src/studio/AutoEqDevices.cpp
        src/studio/AutoEqWorkflow.h
        src/studio/AutoEqWorkflow.cpp
        src/studio/HeadphonePresets.cpp
        src/studio/LoopbackCapture.h
        src/studio/LoopbackCapture.cpp
        src/studio/SpectrumAnalysis.h
        src/studio/SpectrumAnalysis.cpp
        src/studio/FrameBudget.h
        src/studio/Visualizer.cpp
        src/studio/Network.h
        src/studio/Network.cpp
        src/studio/ProxyPool.h
        src/studio/ProxyPool.cpp
        src/studio/ProxyDialog.h
        src/studio/ProxyDialog.cpp
        src/studio/OutputOptionsDialog.h
        src/studio/OutputOptionsDialog.cpp
        src/studio/StreamRelay.h
        src/studio/StreamRelay.cpp
        src/studio/IcyMetadata.h
        src/studio/IcyMetadata.cpp
        src/studio/MediaLinks.h
        src/studio/MediaLinks.cpp
        src/studio/IptvLists.h
        src/studio/IptvLists.cpp
        src/studio/IptvUpdate.h
        src/studio/IptvUpdate.cpp
        src/studio/RadioUpdate.h
        src/studio/RadioUpdate.cpp
        src/studio/MediaMetadata.h
        src/studio/MediaMetadata.cpp
        src/studio/MediaTags.h
        src/studio/MediaTags.cpp
        src/studio/TagForm.h
        src/studio/TagForm.cpp
        src/studio/TagEditor.h
        src/studio/TagEditor.cpp
        src/studio/OnlineServices.h
        src/studio/OnlineServices.cpp
        src/studio/OpenCatalogs.h
        src/studio/OpenCatalogs.cpp
        src/studio/UnicodeText.h
        src/studio/UnicodeText.cpp
        src/studio/Subtitles.h
        src/studio/Subtitles.cpp
        src/studio/Casting.h
        src/studio/Casting.cpp
        src/studio/MediaFormats.h
        src/studio/MediaFormats.cpp
        src/studio/ExternalMedia.h
        src/studio/ExternalMedia.cpp
        src/studio/LocalMedia.h
        src/studio/LocalMedia.cpp
        src/studio/MediaDownload.h
        src/studio/MediaDownload.cpp
        src/studio/NetworkMedia.h
        src/studio/NetworkMedia.cpp
        src/studio/Lyrics.h
        src/studio/Lyrics.cpp
        src/studio/LyricsLook.h
        src/studio/LyricsLook.cpp
        src/studio/LyricsPainter.h
        src/studio/LyricsPainter.cpp
        src/studio/Karaoke.h
        src/studio/Karaoke.cpp
        src/shared/MaximusSettings.h
        src/shared/EffectPack.h
        src/shared/AutoEq.h
        src/shared/MaximusRoom.h
    )
    target_include_directories(maximus_studio_core PUBLIC src/studio src/shared resources include)
    target_include_directories(maximus_studio_core PRIVATE ${MAXIMUS_GENERATED_DIR}) # MaximusVersion.h: HTTP agent
    target_compile_definitions(maximus_studio_core PUBLIC UNICODE _UNICODE NOMINMAX)
    # WindowsApp: WinRT activation functions used by C++/WinRT (Windows.Media.Audio, media controls).
    # winhttp/dnsapi: lyrics (lrclib.net), radio directory and online services; mfplat/mf/mfuuid/mfreadwrite,
    # d3d11/dxgi: Media Foundation player (hardware decoding); crypt32: encrypted keys (DPAPI);
    # bcrypt/ws2_32/iphlpapi/oleaut32: DLNA casting (random token, local HTTP server, UPnP); WebView2: official players;
    # netapi32/mpr: shared folders and mapped drives of the Network source; normaliz: Unicode normalization (search text);
    # windowscodecs: cover art preview in the tag editor; taglib: tags and cover art of media files.
    target_link_libraries(maximus_studio_core PUBLIC ole32 oleaut32 uuid shell32 advapi32 user32 WindowsApp KtmW32 cfgmgr32 comctl32 comdlg32 dwmapi gdi32 msimg32 d2d1 dwrite
                                                 winhttp dnsapi mfplat mf mfuuid mfreadwrite propsys shlwapi d3d11 dxgi bcrypt crypt32
                                                 ws2_32 iphlpapi netapi32 mpr version normaliz windowscodecs maximus_webview2 maximus_taglib)
    # MaximusAudio.exe: entry point, notification icon and command line.
    add_executable(maximus_studio WIN32
        src/studio/Main.cpp
        src/studio/TrayIcon.cpp
        src/studio/TrayPromotion.cpp
        src/studio/CommandLine.cpp
        resources/MaximusAudio.rc
        resources/MaximusAudio.manifest
        ${MAXIMUS_LOCALES_RC}
    )
    set_target_properties(maximus_studio PROPERTIES OUTPUT_NAME MaximusAudio)
    target_include_directories(maximus_studio PRIVATE ${MAXIMUS_GENERATED_DIR})
    target_compile_definitions(maximus_studio PRIVATE MAXIMUS_STUDIO_RESOURCE)
    target_link_libraries(maximus_studio PRIVATE maximus_studio_core)
    if(BUILD_TESTING)
        # The test embeds the same catalogs as the studio: it checks them against the files on disk.
        add_executable(maximus_studio_test tests/StudioTest.cpp tests/StudioGallery.cpp resources/MaximusAudio.rc
                       resources/MaximusAudio.manifest ${MAXIMUS_LOCALES_RC})
        target_include_directories(maximus_studio_test PRIVATE ${MAXIMUS_GENERATED_DIR})
        target_compile_definitions(maximus_studio_test PRIVATE MAXIMUS_STUDIO_RESOURCE)
        target_link_libraries(maximus_studio_test PRIVATE maximus_studio_core maximus_engine windowscodecs)
        if(MSVC)
            target_compile_options(maximus_studio_test PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME maximus_studio_compositions COMMAND maximus_studio_test)
        add_test(NAME maximus_studio_autoeq_catalog COMMAND maximus_studio_test --autoeq-catalog)
        add_test(NAME maximus_studio_mixer COMMAND maximus_studio_test --mixer-session)
        # Language: detection, catalogs (embedded and on disk) and coverage of the texts of src/studio, the .rc dialogs
        # and the manager scripts.
        add_test(NAME maximus_studio_language COMMAND maximus_studio_test --language "${PROJECT_SOURCE_DIR}")
        # Capture and analysis: sample formats, equalizer bands and visualizer spectrum (synthesized signals).
        add_test(NAME maximus_studio_analysis COMMAND maximus_studio_test --analysis)
        # Player and karaoke, offline: JSON, LRC lyrics, playlists, links and radio directory.
        add_test(NAME maximus_studio_media COMMAND maximus_studio_test --media)
        # Layout of the eight pages, the frame and Settings at several window sizes: no clipped, overlapping or
        # out-of-view control (--gallery <dir> [--shots] [tags|all] also writes the log and PNG captures).
        add_test(NAME maximus_studio_gallery COMMAND maximus_studio_test --gallery "${PROJECT_BINARY_DIR}/gallery")
        set_tests_properties(maximus_studio_gallery PROPERTIES TIMEOUT 120)
        set_tests_properties(maximus_studio_language maximus_studio_analysis maximus_studio_media PROPERTIES TIMEOUT 20)
        # Drives the whole studio window (pages, search typing delays, a played test file).
        set_tests_properties(maximus_studio_compositions PROPERTIES TIMEOUT 90)
        # One offline test per feature: online search parsers, room model and editor, Auto EQ, visualizer pacing.
        add_executable(maximus_studio_search_test tests/SearchTest.cpp)
        add_executable(maximus_studio_room_test tests/RoomTest.cpp)
        add_executable(maximus_studio_autoeq_test tests/AutoEqTest.cpp)
        add_executable(maximus_studio_visualizer_test tests/VisualizerTest.cpp)
        add_executable(maximus_studio_tags_test tests/TagsTest.cpp)
        add_executable(maximus_studio_proxy_test tests/ProxyTest.cpp)
        foreach(feature_test maximus_studio_search_test maximus_studio_room_test maximus_studio_autoeq_test maximus_studio_visualizer_test maximus_studio_tags_test maximus_studio_proxy_test)
            target_link_libraries(${feature_test} PRIVATE maximus_studio_core)
            if(MSVC)
                target_compile_options(${feature_test} PRIVATE /utf-8 /EHsc)
            endif()
        endforeach()
        add_test(NAME maximus_studio_search COMMAND maximus_studio_search_test)
        add_test(NAME maximus_studio_room COMMAND maximus_studio_room_test)
        add_test(NAME maximus_studio_autoeq COMMAND maximus_studio_autoeq_test)
        add_test(NAME maximus_studio_visualizer COMMAND maximus_studio_visualizer_test)
        add_test(NAME maximus_studio_tags COMMAND maximus_studio_tags_test)
        add_test(NAME maximus_studio_proxy COMMAND maximus_studio_proxy_test)
        add_test(NAME maximus_studio_proxy_dialog COMMAND maximus_studio_test --proxy-dialog)
        add_test(NAME maximus_studio_output_dialog COMMAND maximus_studio_test --output-dialog)
        add_test(NAME maximus_studio_fullscreen COMMAND maximus_studio_visualizer_test --fullscreen)
        set_tests_properties(maximus_studio_fullscreen PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        set_tests_properties(maximus_studio_search maximus_studio_room PROPERTIES TIMEOUT 20)
        # Tag engine: generated files of every format, safe write, Windows property handlers, mutation fuzzing.
        set_tests_properties(maximus_studio_tags PROPERTIES TIMEOUT 60)
        # Free proxy fallback: candidate lists, tested pool and loopback relay against fake proxies (no Internet).
        set_tests_properties(maximus_studio_proxy PROPERTIES TIMEOUT 120)
        set_tests_properties(maximus_studio_proxy_dialog PROPERTIES TIMEOUT 20)
        set_tests_properties(maximus_studio_autoeq PROPERTIES TIMEOUT 90)
        # File formats, offline: subtitles, encodings, playlists, links, the XML reader of UPnP devices, lyrics files, extensions.
        add_executable(maximus_studio_formats_test tests/FormatsTest.cpp)
        target_link_libraries(maximus_studio_formats_test PRIVATE maximus_studio_core)
        if(MSVC)
            target_compile_options(maximus_studio_formats_test PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME maximus_studio_formats COMMAND maximus_studio_formats_test)
        set_tests_properties(maximus_studio_formats PROPERTIES TIMEOUT 60)
        # Radio update, offline: directory servers, tested streams, replaced and lost stations, cancellation.
        add_executable(maximus_studio_radio_test tests/RadioTest.cpp)
        target_link_libraries(maximus_studio_radio_test PRIVATE maximus_studio_core)
        if(MSVC)
            target_compile_options(maximus_studio_radio_test PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME maximus_studio_radio COMMAND maximus_studio_radio_test)
        set_tests_properties(maximus_studio_radio PROPERTIES TIMEOUT 60)
        # This computer source, on prepared folders: file rules, order, links, long paths, cancellation, and a real search.
        add_executable(maximus_studio_local_test tests/LocalMediaTest.cpp)
        target_link_libraries(maximus_studio_local_test PRIVATE maximus_studio_core)
        if(MSVC)
            target_compile_options(maximus_studio_local_test PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME maximus_studio_local COMMAND maximus_studio_local_test)
        set_tests_properties(maximus_studio_local PROPERTIES TIMEOUT 90)
        # Rules of the tag editor without a window (boxes, parsing, other fields, pictures), and the chain with the tag engine.
        add_executable(maximus_studio_tagform_test tests/TagFormTest.cpp)
        target_link_libraries(maximus_studio_tagform_test PRIVATE maximus_studio_core)
        if(MSVC)
            target_compile_options(maximus_studio_tagform_test PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME maximus_studio_tagform COMMAND maximus_studio_tagform_test)
        set_tests_properties(maximus_studio_tagform PROPERTIES TIMEOUT 60)
        # Media download and recording, on fake HTTP servers of the loopback interface: files, resume, redirects, HLS, web radio.
        add_executable(maximus_studio_download_test tests/DownloadTest.cpp)
        target_link_libraries(maximus_studio_download_test PRIVATE maximus_studio_core)
        if(MSVC)
            target_compile_options(maximus_studio_download_test PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME maximus_studio_download COMMAND maximus_studio_download_test)
        set_tests_properties(maximus_studio_download PROPERTIES TIMEOUT 180)
        # Cycles through every visualizer style on a real window: frame cost, idling, video stand-in.
        set_tests_properties(maximus_studio_visualizer PROPERTIES TIMEOUT 60)
        # Real playback (audio, generated H.264 video, WebView2 page): includes the startup of the system components.
        set_tests_properties(maximus_studio_mixer PROPERTIES TIMEOUT 90)
        set_tests_properties(maximus_studio_mixer PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    if(MSVC)
        target_compile_options(maximus_studio_core PRIVATE /W4 /utf-8 /permissive- /EHsc)
        target_compile_options(maximus_studio PRIVATE /W4 /utf-8 /permissive- /EHsc)
    endif()
    maximus_check_icon_resource(maximus_studio)
    maximus_sign_binary(maximus_studio)
endif()

# 3. Optional: Windows sAPO effect MaximusAPO.dll (src/apo, Windows SDK) and the effect pack (driver).
if(WIN32 AND MAXIMUS_BUILD_APO)
    add_library(maximus_apo SHARED
        src/apo/MaximusAPO.cpp
        src/apo/MaximusAPO.h
        src/apo/MaximusAPO.def
        resources/MaximusAudio.rc
    )
    set_target_properties(maximus_apo PROPERTIES OUTPUT_NAME MaximusAPO)
    target_include_directories(maximus_apo PRIVATE src/shared ${MAXIMUS_GENERATED_DIR})
    target_compile_definitions(maximus_apo PRIVATE MAXIMUS_APO_RESOURCE)
    target_link_libraries(maximus_apo PRIVATE
        maximus_engine
        AudioBaseProcessingObject
        audioeng
        legacy_stdio_definitions
        ole32
        uuid
        avrt
        advapi32
    )
    maximus_check_icon_resource(maximus_apo)
    maximus_sign_binary(maximus_apo)

    # Single source driver/MaximusAudioEffects.inx (a template, like stampinf): each INF starts at its ";@ <file>"
    # line and ends at the next one; DriverVer = MAXIMUS_RELEASE_DATE and the project version. file(READ) returns LF
    # line endings, which file(WRITE) turns back into CRLF on Windows.
    set(MAXIMUS_DRIVER_DIR "${CMAKE_BINARY_DIR}/driver")
    set(MAXIMUS_EFFECT_INFS MaximusAudioEffects.inf MaximusAudioEffectsExtension.inf)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS driver/MaximusAudioEffects.inx)
    file(READ "${PROJECT_SOURCE_DIR}/driver/MaximusAudioEffects.inx" inx_source)
    foreach(inf IN LISTS MAXIMUS_EFFECT_INFS)
        string(FIND "${inx_source}" "\n;@ ${inf}\n" inf_start)
        if(inf_start EQUAL -1)
            message(FATAL_ERROR "driver/MaximusAudioEffects.inx: line \";@ ${inf}\" not found.")
        endif()
        string(LENGTH "\n;@ ${inf}\n" inf_marker)
        math(EXPR inf_start "${inf_start} + ${inf_marker}")
        string(SUBSTRING "${inx_source}" ${inf_start} -1 inf_source)
        string(FIND "${inf_source}" "\n;@ " inf_end)
        if(NOT inf_end EQUAL -1)
            math(EXPR inf_end "${inf_end} + 1")
            string(SUBSTRING "${inf_source}" 0 ${inf_end} inf_source)
        endif()
        string(REGEX REPLACE "\n+$" "\n" inf_source "${inf_source}")
        if(NOT inf_source MATCHES "\nDriverVer[ \t]*=")
            message(FATAL_ERROR "driver/MaximusAudioEffects.inx (${inf}): DriverVer line not found.")
        endif()
        string(REGEX REPLACE "\nDriverVer[ \t]*=[^\r\n]*" "\nDriverVer=${MAXIMUS_RELEASE_DATE},${PROJECT_VERSION}"
               inf_stamped "${inf_source}")
        set(inf_current "")
        if(EXISTS "${MAXIMUS_DRIVER_DIR}/${inf}")
            file(READ "${MAXIMUS_DRIVER_DIR}/${inf}" inf_current)
        endif()
        if(NOT inf_current STREQUAL inf_stamped)
            file(WRITE "${MAXIMUS_DRIVER_DIR}/${inf}" "${inf_stamped}")
        endif()
    endforeach()

    # Windows effect pack (Computer node extension + APO component), installed by `Install`. The DLL comes from the
    # published package (dist/Installation): the same signed bytes as those shipped with the studio. Once built, the
    # INFs and the catalog are added to that package, next to the DLL, where `Install` looks for them.
    set(pack_dir "${MAXIMUS_DIST_DIR}/EffectPack")
    add_custom_target(maximus_effect_pack
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${pack_dir}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${pack_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${MAXIMUS_DRIVER_DIR}/MaximusAudioEffects.inf"
                "${MAXIMUS_DRIVER_DIR}/MaximusAudioEffectsExtension.inf" "${pack_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${MAXIMUS_DIST_DIR}/Installation/MaximusAPO.dll" "${pack_dir}"
        COMMAND "${CMAKE_COMMAND}" "-DPACKAGE=${pack_dir}" -P "${PROJECT_SOURCE_DIR}/driver/Kit.cmake"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        VERBATIM)
    if(MAXIMUS_SIGN)
        set(pack_sign -CertificatePath "${pack_dir}/MaximusAudio.cer")
        if(MAXIMUS_SIGN_CERT_THUMBPRINT)
            list(APPEND pack_sign -Thumbprint "${MAXIMUS_SIGN_CERT_THUMBPRINT}")
        endif()
        if(MAXIMUS_SIGN_TIMESTAMP_URL)
            list(APPEND pack_sign -TimestampUrl "${MAXIMUS_SIGN_TIMESTAMP_URL}")
        endif()
        # One catalog, shared by the component INF and the extension INF.
        add_custom_command(TARGET maximus_effect_pack POST_BUILD
            COMMAND "${MAXIMUS_POWERSHELL}" -NoProfile -NonInteractive -ExecutionPolicy Bypass
                    -File "${PROJECT_SOURCE_DIR}/scripts/Sign-MaximusAudio.ps1"
                    -Path "${pack_dir}/MaximusAudioEffects.cat" ${pack_sign} VERBATIM)
    endif()
    add_custom_command(TARGET maximus_effect_pack POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy
                "${pack_dir}/MaximusAudioEffects.inf" "${pack_dir}/MaximusAudioEffectsExtension.inf"
                "${pack_dir}/MaximusAudioEffects.cat" "${MAXIMUS_DIST_DIR}/Installation"
        VERBATIM)

    # COM test: aggregated creation (like audiodg) and non-aggregated creation of the built APO, settings channel.
    if(BUILD_TESTING)
        add_executable(maximus_apo_com_test tests/MaximusAPOComTest.cpp)
        target_include_directories(maximus_apo_com_test PRIVATE src/shared include)
        target_link_libraries(maximus_apo_com_test PRIVATE setupapi)
        add_dependencies(maximus_apo_com_test maximus_apo)
        add_test(NAME maximus_apo_com_aggregation COMMAND maximus_apo_com_test $<TARGET_FILE:maximus_apo>
            "${MAXIMUS_DRIVER_DIR}/MaximusAudioEffects.inf")
    endif()

    install(FILES "$<TARGET_FILE:maximus_apo>" DESTINATION . RENAME MaximusAPO.dll COMPONENT Installation)
    foreach(component IN ITEMS Installation Store)
        install(FILES "$<TARGET_FILE:maximus_studio>" DESTINATION . RENAME MaximusAudio.exe COMPONENT ${component})
        install(FILES THIRD-PARTY-NOTICES.txt DESTINATION . COMPONENT ${component})
        install(FILES "${taglib_archive}" DESTINATION . RENAME TagLib-source.tar.gz COMPONENT ${component})
        install(FILES "${MAXIMUS_TAGLIB_DIR}/COPYING.MPL" DESTINATION . RENAME TagLib-MPL.txt COMPONENT ${component})
    endforeach()
    install(DIRECTORY locales DESTINATION . COMPONENT Installation FILES_MATCHING PATTERN "*.po")
    # Standalone script: inline the shared helpers and use the script folder as the project root.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS scripts/MaximusAudio.ps1)
    file(READ "${PROJECT_SOURCE_DIR}/scripts/MaximusAudio.ps1" standalone)
    foreach(helper IN ITEMS UiLanguage WindowsAudio)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "scripts/${helper}.ps1")
        file(READ "${PROJECT_SOURCE_DIR}/scripts/${helper}.ps1" definitions)
        set(sourced "${standalone}")
        string(REPLACE ". (Join-Path $PSScriptRoot '${helper}.ps1')" "${definitions}" standalone "${sourced}")
        if(standalone STREQUAL sourced)
            message(FATAL_ERROR "Inclusion point for ${helper}.ps1 not found in the standalone manager.")
        endif()
    endforeach()
    set(sourced "${standalone}")
    string(REPLACE [[$script:Project = Split-Path -Parent $PSScriptRoot]] [[$script:Project = $PSScriptRoot]] standalone "${sourced}")
    if(standalone STREQUAL sourced)
        message(FATAL_ERROR "Root of the standalone manager not found.")
    endif()
    file(WRITE "${CMAKE_BINARY_DIR}/package/MaximusAudio.ps1" "${standalone}")
    install(FILES "${CMAKE_BINARY_DIR}/package/MaximusAudio.ps1" README.md
            DESTINATION . COMPONENT Installation)
    if(MAXIMUS_SIGN)
        # Also sign the script copies, without touching the sources. An incremental cache may hold binaries
        # linked before MAXIMUS_SIGN was enabled.
        string(CONFIGURE [=[
            set(sign_args)
            if(NOT "@MAXIMUS_SIGN_CERT_THUMBPRINT@" STREQUAL "")
                list(APPEND sign_args -Thumbprint "@MAXIMUS_SIGN_CERT_THUMBPRINT@")
            endif()
            if(NOT "@MAXIMUS_SIGN_TIMESTAMP_URL@" STREQUAL "")
                list(APPEND sign_args -TimestampUrl "@MAXIMUS_SIGN_TIMESTAMP_URL@")
            endif()
            execute_process(COMMAND "@MAXIMUS_POWERSHELL@" -NoProfile -NonInteractive -ExecutionPolicy Bypass
                -File "@PROJECT_SOURCE_DIR@/scripts/Sign-MaximusAudio.ps1"
                -PackageDirectory "${CMAKE_INSTALL_PREFIX}" ${sign_args}
                COMMAND_ERROR_IS_FATAL ANY)
        ]=] sign_package_code @ONLY)
        install(CODE "${sign_package_code}" COMPONENT Installation)
    endif()
endif()
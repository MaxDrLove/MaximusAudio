cmake_minimum_required(VERSION 3.20)
# Only the explicit effect pack target restores the Microsoft WDK (InfVerif, Inf2Cat).
set(wdk_version "10.0.26100.6584")
set(wdk_sha512 "8e175d6819e1303aaddc656bdf64554ed691d0a1e66438d8d09093327d74390a64e3e01285708af50034f6f05ace9f278b5323bbce2a3394865df21f9f2389fa")
set(cache "${CMAKE_CURRENT_BINARY_DIR}/driver-deps")
set(archive "${cache}/wdk-x64.nupkg")
file(MAKE_DIRECTORY "${cache}")
file(DOWNLOAD
    "https://api.nuget.org/v3-flatcontainer/microsoft.windows.wdk.x64/${wdk_version}/microsoft.windows.wdk.x64.${wdk_version}.nupkg"
    "${archive}" EXPECTED_HASH "SHA512=${wdk_sha512}" TLS_VERIFY ON)
set(tools "${cache}/effectpack-tools")
set(x86 "c/bin/10.0.26100.0/x86")
set(verifier "c/tools/10.0.26100.0/x64/infverif.exe")
file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${tools}"
    PATTERNS "${x86}/*" "${verifier}")
execute_process(COMMAND "${tools}/${verifier}" /w "${PACKAGE}/MaximusAudioEffects.inf" "${PACKAGE}/MaximusAudioEffectsExtension.inf"
    COMMAND_ERROR_IS_FATAL ANY)
file(TO_NATIVE_PATH "${PACKAGE}" package_native)
execute_process(COMMAND "${tools}/${x86}/Inf2Cat.exe" "/driver:${package_native}" /os:10_GE_X64 /uselocaltime
    COMMAND_ERROR_IS_FATAL ANY)

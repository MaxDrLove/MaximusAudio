// Process entry point of the studio executable (GUI subsystem, wide-character entry).
// With command-line arguments it runs as a console-style CLI (RunCli); with none it starts the tray application
// (RunTray), which hosts the studio pages on the UI thread. Both are implemented elsewhere in the studio sources.
#include "StudioCore.h"

#include <shellapi.h>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    // CommandLineToArgvW splits the raw command line; argv[0] is the executable, so the CLI gets the rest only.
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int result = 0;
    if (argv && argc > 1) {
        result = maximus_studio::RunCli(argc - 1, argv + 1);
    } else {
        result = maximus_studio::RunTray(instance);
    }
    if (argv) LocalFree(argv);
    return result;
}

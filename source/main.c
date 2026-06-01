#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <malloc.h>
#include <sys/stat.h>

#include <switch/crypto/aes_ctr.h>
#include <switch/services/set.h>
#include <switch.h>
#include "protobuf-c.h"
#include "conv.h"
#include "log.h"
#include "spotify/apresolve.h"
#include "spotify/handshake.h"
#include "spotify/session.h"
#include "spotify/mercury.h"
#include "spotify/idtool.h"
#include "spotify/audiokey.h"
#include "spotify/channelmgr.h"
#include "spotify/fetch.h"
#include "spotify/audiofetch.h"
#include "audioplay.h"
#include "graphics.hpp"
#include "spotifymgr.h"
#include "glob.h"

#include "spotify/proto/metadata.pb-c.h"

bool gfx_inited = false;

static AppletHookCookie f27_applet_hook_cookie;
static bool f27_applet_hook_installed = false;

static const char* f27_focus_state_name(AppletFocusState state)
{
    switch (state)
    {
        case AppletFocusState_InFocus:
            return "InFocus";
        case AppletFocusState_OutOfFocus:
            return "OutOfFocus";
        case AppletFocusState_Background:
            return "Background";
        default:
            return "Unknown";
    }
}

static void f27_applet_hook(AppletHookType hook, void* param)
{
    (void)param;

    if (hook != AppletHookType_OnFocusState)
        return;

    AppletFocusState focus_state = appletGetFocusState();

    log_info(
        "[APPLET] F27 focus state changed: %s (%d)\n",
        f27_focus_state_name(focus_state),
        (int)focus_state
    );

    if (
        focus_state == AppletFocusState_OutOfFocus ||
        focus_state == AppletFocusState_Background
    )
    {
        log_info("[APPLET] F28 HOME/out-of-focus/background detected; requesting Spotify/local pause.\n");
        spotifymgr_request_background_pause();
    }
    else if (focus_state == AppletFocusState_InFocus)
    {
        log_info("[APPLET] F27 returned to foreground; not auto-resuming.\n");
    }
}

static void ensure_switchspot_log_dir(void)
{
    // The SD card root already exposes /switch on regular homebrew setups.
    // Ignore mkdir errors here: opening the log file below will report a useful warning if needed.
    mkdir("/switch", 0777);
    mkdir("/switch/SwitchSpot", 0777);
}

int main(int argc, char* argv[])
{
    appletLockExit();

    // consoleInit(NULL);
    romfsInit();
    setsysInitialize();
    socketInitializeDefault();

    nxlinkStdio();

    time_t unixTime = time(NULL);

    ensure_switchspot_log_dir();

    char logfile_name[257];
    snprintf(logfile_name, 256, "/switch/SwitchSpot/SwitchSpot_%ld.log", unixTime);

    // Create the log file under /switch/SwitchSpot and copy stdout to it.
    FILE* logfd = fopen(logfile_name, "w");
    if (logfd == NULL)
    {
        log_warn("[LOG] WARNING: Failed to open '%s'! Not logging to file.\n", logfile_name);
    }
    else
    {
        log_set_fd(logfd);
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    
    PadState pad;
    padInitializeDefault(&pad);

    Result f27_focus_res =
        appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);
    if (R_FAILED(f27_focus_res))
    {
        log_warn(
            "[APPLET] F28 failed to set NoSuspend focus handling: %04X\n",
            f27_focus_res
        );
    }
    else
    {
        log_info("[APPLET] F28 focus handling mode set to NoSuspend for HOME pause publish.\n");
    }

    appletHook(&f27_applet_hook_cookie, f27_applet_hook, NULL);
    f27_applet_hook_installed = true;
    log_info("[APPLET] F27 focus hook installed.\n");

    _log("\x1b[32m", "SwitchSpot %s\n", _SWITCHSPOT_VERSION);
    struct tm* timeStruct = localtime((const time_t *)&unixTime);
    log_info("%i. %02i. %02i. %02i:%02i:%02i\n", timeStruct->tm_year + 1900, timeStruct->tm_mon + 1, timeStruct->tm_mday, timeStruct->tm_hour, timeStruct->tm_min, timeStruct->tm_sec);
    log_info("Bootstrapping...\n\n");

    if (spotifymgr_init() < 0)
        panic();

    if (gfx_init() < 0)
        panic();

    // Main loop
    while (appletMainLoop())
    {
        if (spotifymgr_update() < 0)
            panic();

        int gfx_res = gfx_update();
        if (gfx_res < 0)
            panic();
        if (gfx_res == 1)
        {
            log_info("[APP] Exit requested via + button.\n");
            break;
        }
    }

    if (f27_applet_hook_installed)
    {
        appletUnhook(&f27_applet_hook_cookie);
        f27_applet_hook_installed = false;
        log_info("[APPLET] F27 focus hook removed.\n");
    }

    log_info("[APP] Leaving main loop; starting shutdown.\n");
    destroy();
    log_info("[APP] Shutdown complete; unlocking exit.\n");
    appletUnlockExit();
    log_info("[APP] appletUnlockExit complete; closing log file.\n");
    log_close_fd();

    /*
     * The panic path already terminates through __libnx_exit().
     * Use the same explicit process-exit path for normal '+' shutdown so we do
     * not fall back through the problematic return-from-main path seen in the
     * Atmosphère crash reports.
     */
    void __attribute__((weak)) NX_NORETURN __libnx_exit(int rc);
    __libnx_exit(0);
}
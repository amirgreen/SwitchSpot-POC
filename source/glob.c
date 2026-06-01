#include "glob.h"

#include "spotifymgr.h"
#include "graphics.hpp"
#include "log.h"

void destroy(void)
{
    log_info("[APP] destroy(): spotifymgr_destroy begin.\n");
    spotifymgr_destroy();
    log_info("[APP] destroy(): spotifymgr_destroy done.\n");

    log_info("[APP] destroy(): gfx_clean begin.\n");
    gfx_clean();
    log_info("[APP] destroy(): gfx_clean done.\n");

    log_info("[APP] destroy(): socketExit begin.\n");
    socketExit();
    log_info("[APP] destroy(): socketExit done.\n");

    log_info("[APP] destroy(): setsysExit begin.\n");
    setsysExit();
    log_info("[APP] destroy(): setsysExit done.\n");

    log_info("[APP] destroy(): romfsExit begin.\n");
    romfsExit();
    log_info("[APP] destroy(): romfsExit done.\n");
}

void NX_NORETURN panic(void)
{
    log_info("\n\n[!] panic() called: press + button to exit gracefully\n");

    PadState pad;
    padInitializeDefault(&pad);

    while (appletMainLoop())
    {
        padUpdate(&pad);

        u64 kDown = padGetButtonsDown(&pad);

        if (kDown & HidNpadButton_Plus)
            break;
    }

    destroy();

    appletUnlockExit();
    log_close_fd();

    void __attribute__((weak)) NX_NORETURN __libnx_exit(int rc);
    __libnx_exit(0);
}
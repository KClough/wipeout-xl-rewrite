/* WipEout XL rewrite, Nintendo 3DS host: starts the game like platform/main.c does, without SDL. */
#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "platform.h"
#include "psx_io.h"
#include "settings.h"
#include "psx/pad.h"

#define XL_DIR "sdmc:/3ds/wipeoutxl/"

int PsxMain(void);
void N3dsTrace(const char *fmt, ...);
void PortRegionStart(void);

int main(int argc, char **argv)
{
    PsxIoConfig io;
    char error[256];

    (void)argc;
    (void)argv;
    osSetSpeedupEnable(true);
    {
        extern u32 n3dsMainThread;
        svcGetThreadId(&n3dsMainThread, CUR_THREAD_HANDLE); /* (the profile: the main thread's waits on the sound lock) */
    }
    {
        /* the PC renderer's precise vertices (float positions recorded per projection and found again per polygon
           corner): at the console's resolution the integer positions are what it drew, and the records cost much */
        extern int gtePrecision;
        FILE *on = fopen(XL_DIR "precise", "r");   /* (tests: compare) */
        gtePrecision = on != NULL;
        if (on) fclose(on);
    }
    {
        /* the game's two primitive buffers: their packets' projections found by offset, not by hash (gte.c) */
        extern void GteBindRegion(const void *start, size_t bytes);
        extern char PrimitiveBuffer0[], PrimitiveBuffer1[];
        GteBindRegion(PrimitiveBuffer0, 44032);
        GteBindRegion(PrimitiveBuffer1, 44032);
    }
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    printf("wipEout XL rewrite for 3DS\n\n");
    mkdir(XL_DIR "save", 0777);

    PortSettingsLoad();
    /* the console's picture: no frames between the game's, no wide screen, the console's draw distance */
    portSettings.frameRate = FRAME_RATE_CONSOLE;
    portSettings.widescreen = 0;
    portSettings.farView = 0;
    portSettings.fade = 0;
    portSettings.skipIntro = 1;
    portSettings.consoleDepth = 1;
    portSettings.hdTextures = 0;
    portSettings.recordFrames = 0;
    portSettings.recordReplays = 0;

    portConfig.discPath = XL_DIR "Wipeout XL (USA).cue";
    portConfig.discGiven = portConfig.discPath;
    portConfig.savePath = XL_DIR "save";

    memset(&io, 0, sizeof(io));
    io.discPath = portConfig.discPath;
    io.savePath = portConfig.savePath;
    io.cdSpeed = 1000.0;
    if (!PsxIoInit(&io, error, sizeof(error))) {
        printf("%s\n\nPress START to exit.\n", error);
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        gfxExit();
        return 1;
    }
    N3dsTrace("io ok");
    PsxPadSetType(0, PAD_DIGITAL);   /* the 3DS's buttons: a digital pad */
    PortRegionStart();
    N3dsTrace("region ok");
    PsxMain();
    PsxIoShutdown();
    gfxExit();
    return 0;
}

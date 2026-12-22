/* WipEout XL rewrite, Nintendo 3DS host: audio (NDSP, pulling the SPU's samples like audio_sdl.c), the pad, the
   button names, and the few platform functions the 3DS build needs for real. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"
#include "controls.h"
#include "psx/pad.h"
#include "psx/internal.h"

/* Audio ------------------------------------------------------------------------------------------------------- */

#define AUDIO_RATE 44100
#define AUDIO_FRAMES 512
#define AUDIO_BUFFERS 4

static ndspWaveBuf waveBufs[AUDIO_BUFFERS];
static int16_t *audioPcm;
static Thread audioThread;
void N3dsTrace(const char *fmt, ...);
static volatile bool audioRunning, audioPaused;
static LightEvent audioEvent;

static void AudioFrame(void *data)
{
    (void)data;
    LightEvent_Signal(&audioEvent);
}

static void AudioMain(void *arg)
{
    (void)arg;
    while (audioRunning) {
        for (int i = 0; i < AUDIO_BUFFERS; i++) {
            ndspWaveBuf *wb = &waveBufs[i];
            if (wb->status == NDSP_WBUF_DONE || wb->status == NDSP_WBUF_FREE) {
                int16_t *pcm = wb->data_pcm16;
                if (audioPaused) {
                    memset(pcm, 0, AUDIO_FRAMES * 4);
                } else {
                    static unsigned blocks;
                    static double spent;
                    u64 t0 = svcGetSystemTick();
                    /* in small pieces: the SPU's lock is the game's too, held only briefly at a time */
                    for (int k = 0; k < AUDIO_FRAMES; k += 128) {
                        PsxAudioRender(pcm + k * 2, 128);
                    }
                    spent += (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11;
                    if (++blocks % 86 == 0 && blocks < 86 * 1800) {
                        N3dsTrace("audio: %.0f%% of real time in PsxAudioRender", spent / (86.0 * AUDIO_FRAMES / AUDIO_RATE) * 100);
                        spent = 0;
                    }
                }
                {
                    /* test runs: the first 60 s of the mix, raw s16 stereo */
                    static FILE *capture;
                    static int tried;
                    static unsigned captured;
                    if (!tried) {
                        FILE *probe = fopen("sdmc:/3ds/wipeoutxl/test/script.txt", "r");
                        tried = 1;
                        if (probe) {
                            fclose(probe);
                            capture = fopen("sdmc:/3ds/wipeoutxl/test/audio.raw", "wb");
                        }
                    }
                    if (capture && captured < AUDIO_RATE * 60) {
                        fwrite(pcm, 4, AUDIO_FRAMES, capture);
                        captured += AUDIO_FRAMES;
                        if (captured >= AUDIO_RATE * 60) {
                            fclose(capture);
                            capture = NULL;
                        }
                    }
                }
                DSP_FlushDataCache(pcm, AUDIO_FRAMES * 4);
                ndspChnWaveBufAdd(0, wb);
            }
        }
        LightEvent_Wait(&audioEvent);
    }
}

bool PsxAudioDeviceOpen(bool queued)
{
    bool isNew = false;
    s32 priority = 0x30;

    if (queued || audioPcm) {
        return audioPcm != NULL;
    }
    {
        FILE *off = fopen("sdmc:/3ds/wipeoutxl/test/noaudio", "r");   /* test harness: no device */
        if (off) {
            fclose(off);
            return false;
        }
    }
    if (R_FAILED(ndspInit())) {
        printf("ndspInit failed (no /3ds/dspfirm.cdc?): no sound\n");
        return false;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_NONE);
    ndspChnSetRate(0, AUDIO_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    {
        float mix[12] = {1.0f, 1.0f};
        ndspChnSetMix(0, mix);
    }
    audioPcm = linearAlloc(AUDIO_BUFFERS * AUDIO_FRAMES * 4);
    memset(audioPcm, 0, AUDIO_BUFFERS * AUDIO_FRAMES * 4);
    memset(waveBufs, 0, sizeof(waveBufs));
    for (int i = 0; i < AUDIO_BUFFERS; i++) {
        waveBufs[i].data_pcm16 = audioPcm + i * AUDIO_FRAMES * 2;
        waveBufs[i].nsamples = AUDIO_FRAMES;
        waveBufs[i].status = NDSP_WBUF_FREE;
    }
    LightEvent_Init(&audioEvent, RESET_ONESHOT);
    ndspSetCallback(AudioFrame, NULL);
    audioRunning = true;
    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    APT_CheckNew3DS(&isNew);
    /* the SPU's mixing is the heaviest audio work: a core of its own on the New 3DS */
    audioThread = threadCreate(AudioMain, NULL, 64 * 1024, priority - 1, isNew ? 2 : 0, false);
    N3dsTrace("audio thread %p on core %d (new 3ds %d)", (void *)audioThread, isNew ? 2 : 0, isNew);
    return true;
}

void PsxAudioDeviceQueue(const int16_t *samples, uint32_t frames)
{
    (void)samples;
    (void)frames;
}

void PsxAudioDevicePause(bool paused)
{
    audioPaused = paused;
}

void PsxAudioDeviceClose(void)
{
    if (!audioPcm) {
        return;
    }
    audioRunning = false;
    LightEvent_Signal(&audioEvent);
    threadJoin(audioThread, U64_MAX);
    threadFree(audioThread);
    ndspChnWaveBufClear(0);
    ndspExit();
    linearFree(audioPcm);
    audioPcm = NULL;
}

/* Input ------------------------------------------------------------------------------------------------------- */

/* The 3DS's face buttons by position, as the port treats a Nintendo pad (docs/CONTROLS.md): B (south) is the
   console's cross, A (east) circle, Y (west) square, X (north) triangle. */
static const struct { u32 key; uint16_t button; } padMap[] = {
    {KEY_B, PAD_CROSS}, {KEY_A, PAD_CIRCLE}, {KEY_Y, PAD_SQUARE}, {KEY_X, PAD_TRIANGLE},
    {KEY_L, PAD_L1}, {KEY_R, PAD_R1}, {KEY_ZL, PAD_L2}, {KEY_ZR, PAD_R2},
    {KEY_START, PAD_START}, {KEY_SELECT, PAD_SELECT},
    {KEY_DUP, PAD_UP}, {KEY_DDOWN, PAD_DOWN}, {KEY_DLEFT, PAD_LEFT}, {KEY_DRIGHT, PAD_RIGHT},
    {KEY_CPAD_UP, PAD_UP}, {KEY_CPAD_DOWN, PAD_DOWN},
};

u32 n3dsTestKeys(void);
double n3dsTimeDisc;   /* the test harness's scripted buttons (test_3ds.c) */

/* the race frame's stages (racectrl.c PROF): the time since the last mark goes to the stage it began */
#define PROF_SLOTS 8
static double profTime[PROF_SLOTS];
double n3dsTimePace;   /* seconds Pace slept (libetc.c): ahead of the fields */
static double n3dsTimeGpuShown; /* (the second's recording time, for the drawing line) */
static int profSlot = -1;
static u64 profLast;
void N3dsProf(int slot)
{
    u64 now = svcGetSystemTick();
    if (profSlot >= 0) {
        profTime[profSlot] += (double)(now - profLast) / SYSCLOCK_ARM11;
    }
    profSlot = slot;
    profLast = now;
}

void N3dsPollInput(void)
{
    PadState state;
    u32 held;

    if (!aptMainLoop()) {
        exit(0);
    }
    hidScanInput();
    held = hidKeysHeld() | n3dsTestKeys();
    memset(&state, 0, sizeof(state));
    state.twist = 0x80;   /* centred (a NeGcon's twist; 0 would be full left) */
    for (size_t i = 0; i < sizeof(padMap) / sizeof(padMap[0]); i++) {
        if (held & padMap[i].key) {
            state.buttons |= padMap[i].button;
        }
    }
    {
        /* the Circle Pad steers in proportion (the port's modern-gamepad steering: PsxPadSteering) */
        circlePosition cp;
        hidCircleRead(&cp);
        if (cp.dx > 24 || cp.dx < -24) {
            int twist = 128 + cp.dx * 127 / 150;
            state.twist = (uint8_t)(twist < 0 ? 0 : twist > 255 ? 255 : twist);
            state.analogSteering = true;
        }
    }
    PsxPadSetSource(0, PAD_SRC_GAMEPAD, &state, true);
    if (held) {
        PsxPadNoteDevice(PAD_DEVICE_PLAYSTATION);
    }
}

void N3dsTrace(const char *fmt, ...);
int PortPumpEvents(void)
{
    static unsigned calls;
    static double last;
    extern double n3dsTimeGpu, n3dsTimePresent, n3dsTimeDisc, n3dsTimeOt, n3dsTimeRender;
    extern unsigned n3dsCopies, n3dsDecodes[5], n3dsChosen[5];
    if (++calls % 60 == 0 && calls < 60 * 1800) {
        double now = (double)svcGetSystemTick() / SYSCLOCK_ARM11;
        N3dsTrace("decodes 16:%u 32:%u 64:%u 128:%u 256:%u", n3dsDecodes[0], n3dsDecodes[1], n3dsDecodes[2],
                  n3dsDecodes[3], n3dsDecodes[4]);
        N3dsTrace("chosen 16:%u 32:%u 64:%u 128:%u 256:%u", n3dsChosen[0], n3dsChosen[1], n3dsChosen[2], n3dsChosen[3],
                  n3dsChosen[4]);
        memset(n3dsDecodes, 0, sizeof(n3dsDecodes));
        memset(n3dsChosen, 0, sizeof(n3dsChosen));
        N3dsTrace("pump %u: 60 fields in %.0f ms, %u new pictures; ot %.0f ms (raster %.0f), present %.0f ms, disc %.0f ms, render %.0f ms",
                  calls, (now - last) * 1000, n3dsCopies, n3dsTimeOt * 1000, n3dsTimeGpu * 1000, n3dsTimePresent * 1000, n3dsTimeDisc * 1000, n3dsTimeRender * 1000);
        n3dsTimeGpuShown = n3dsTimeGpu;
        n3dsTimeGpu = n3dsTimePresent = n3dsTimeDisc = n3dsTimeOt = n3dsTimeRender = 0;
        if (profSlot >= 0) {
            extern double n3dsTimeWaitRender, n3dsTimePace;
            extern unsigned n3dsAudioMisses, n3dsAudioRestarts;
            N3dsTrace("waits ms: render thread %.0f, pace %.0f; music sectors read late %u, read-ahead restarts %u",
                      n3dsTimeWaitRender * 1000, n3dsTimePace * 1000, n3dsAudioMisses, n3dsAudioRestarts);
            n3dsAudioMisses = n3dsAudioRestarts = 0;
            {
                extern u64 n3dsRenderTicks[4];
                extern unsigned n3dsDraws, n3dsTexBinds;
                double k = 1000.0 / SYSCLOCK_ARM11;
                N3dsTrace("render thread ms: waiting for the GPU %.0f, setup %.0f, draws %.0f, frame end %.0f; %u draws, %u texture binds",
                          n3dsRenderTicks[0] * k, n3dsRenderTicks[1] * k, n3dsRenderTicks[2] * k, n3dsRenderTicks[3] * k,
                          n3dsDraws, n3dsTexBinds);
                memset(n3dsRenderTicks, 0, sizeof(n3dsRenderTicks));
                n3dsDraws = n3dsTexBinds = 0;
            }
            extern uint64_t n3dsWalkTicks, n3dsSubmitTicks;
            extern unsigned n3dsPackets;
            N3dsTrace("drawing ms: walk %.0f, packets %.0f (of which recording %.0f, so decode %.0f); %u packets",
                      (double)n3dsWalkTicks * 1000 / SYSCLOCK_ARM11, (double)n3dsSubmitTicks * 1000 / SYSCLOCK_ARM11,
                      n3dsTimeGpuShown * 1000,
                      ((double)n3dsSubmitTicks / SYSCLOCK_ARM11 - n3dsTimeGpuShown) * 1000, n3dsPackets);
            {
                extern unsigned long long n3dsSwapTicks[8];
                extern unsigned n3dsLockWaits;
                double k = 1000.0 / SYSCLOCK_ARM11;
                N3dsTrace("swap ms: io field %.0f, vblank callback %.0f, show %.0f, pump %.0f, sfx %.0f, upcoming tables %.0f, "
                          "draw sync %.0f, main waiting for the sound lock %.0f (%u waits)",
                          n3dsSwapTicks[0] * k, n3dsSwapTicks[1] * k, n3dsSwapTicks[2] * k, n3dsSwapTicks[3] * k,
                          n3dsSwapTicks[4] * k, n3dsSwapTicks[5] * k, n3dsSwapTicks[6] * k, n3dsSwapTicks[7] * k,
                          n3dsLockWaits);
                memset(n3dsSwapTicks, 0, sizeof(n3dsSwapTicks));
                n3dsLockWaits = 0;
            }
            extern unsigned n3dsResolveCalls[5];
            N3dsTrace("resolve: cache hits %u, misses %u (bound %u, flat %u, by screen position %u)", n3dsResolveCalls[0],
                      n3dsResolveCalls[1], n3dsResolveCalls[2], n3dsResolveCalls[3], n3dsResolveCalls[4]);
            memset(n3dsResolveCalls, 0, sizeof(n3dsResolveCalls));
            extern uint64_t n3dsDecodeTicks[6];
            {
                double k = 16.0 * 1000 / SYSCLOCK_ARM11;
                N3dsTrace("decode ms: shadows/backdrop %.0f, packet %.0f (vertices %.0f, near cut %.0f, recording %.0f, "
                          "rest %.0f)", n3dsDecodeTicks[0] * k, n3dsDecodeTicks[4] * k, n3dsDecodeTicks[1] * k,
                          n3dsDecodeTicks[2] * k, n3dsDecodeTicks[3] * k,
                          ((double)n3dsDecodeTicks[4] - n3dsDecodeTicks[1] - n3dsDecodeTicks[2] - n3dsDecodeTicks[3]) * k);
                memset(n3dsDecodeTicks, 0, sizeof(n3dsDecodeTicks));
            }
            n3dsWalkTicks = n3dsSubmitTicks = 0;
            n3dsPackets = 0;
            n3dsTimeWaitRender = n3dsTimePace = 0;
            N3dsTrace("race ms: misc %.0f, update %.0f, hud %.0f, track %.0f, ships %.0f, scenery %.0f, effects %.0f, swap %.0f",
                      profTime[0] * 1000, profTime[1] * 1000, profTime[2] * 1000, profTime[3] * 1000, profTime[4] * 1000,
                      profTime[5] * 1000, profTime[6] * 1000, profTime[7] * 1000);
            memset(profTime, 0, sizeof(profTime));
        }
        n3dsCopies = 0;
        last = now;
    }
    N3dsPollInput();
    return 1;
}

/* the profile: parts of a game frame's swap (libetc.c, display.c, psx_io.c), ticks */
unsigned long long n3dsSwapTicks[8];
unsigned n3dsLockWaits;   /* (the times the main thread found the sound lock taken) */
unsigned long long N3dsTick(void)
{
    return svcGetSystemTick();
}
u32 n3dsMainThread;

/* bits that differ from one run to the next (the clock), for what the console left to chance (raceinit.c) */
unsigned int N3dsEntropy(void)
{
    u64 tick = svcGetSystemTick();
    u64 ms = osGetTime();
    return (unsigned int)(tick ^ (tick >> 32) ^ ms ^ (ms >> 20));
}

int PortGamepadSteering(void)
{
    return PsxPadSteering(0);
}

PadDevice PortInputLastDevice(void)
{
    return PAD_DEVICE_PLAYSTATION;
}

char *PortButtonLabel(PortButton button, char *console)
{
    (void)button;
    return console;
}

/* LZSS, literals only (region.c's repacked pictures), as original.c stores it */
uint8_t *PortLzssStore(const uint8_t *in, size_t length, size_t *size)
{
    uint8_t *out = calloc(1, length * 9 / 8 + 8);
    size_t bit = 0;

#define PUT(b) (out[bit >> 3] |= (uint8_t)((b) ? 0x80 >> (bit & 7) : 0), bit++)
    for (size_t i = 0; i < length; i++) {
        PUT(1);
        for (int k = 7; k >= 0; k--) {
            PUT((in[i] >> k) & 1);
        }
    }
    for (int k = 0; k < 14; k++) {
        PUT(0);
    }
#undef PUT
    *size = (bit + 7) / 8;
    return out;
}

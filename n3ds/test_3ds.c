/* WipEout XL 3DS port: the test harness. Only when sdmc:/3ds/wipeoutxl/test/script.txt exists.
   Lines: "<frame> <BUTTON> <frames held>", "<frame> shot", "<frame> quit"; frames are presented pictures.
   Buttons: A B X Y L R ZL ZR START SELECT UP DOWN LEFT RIGHT. Screenshots go to test/shot_<frame>.ppm;
   test/log.txt gets the time between pictures every 60 of them. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define TEST_DIR "sdmc:/3ds/wipeoutxl/test/"
#define EVENTS_MAX 512

typedef struct { uint32_t frame, hold; u32 key; int kind; } Event;   /* kind 0 key, 1 shot, 2 quit, 3 touch (key: x << 16 | y) */
static Event events[EVENTS_MAX];
static int eventsLen, testOn, testInitDone;
static uint32_t frame;
static FILE *logFile;
static u64 lastTick;
static double sum, worst;

/* The logs (trace.txt, log.txt) without stalls: a line goes to memory, and a thread of the lowest priority on the third
   core writes them out about once a second. Each line flushed straight to the card had cost the game ~80 ms in a burst
   each second, and a log growing into a new cluster of a big card stopped it for 2 s every half minute: now only the
   writer waits for that (the memory holds half a minute of lines). (Making the files full size at the start instead
   hung the start for minutes on a big card: each cluster found is that slow.) */
#define LOG_BYTES (64 * 1024)
#define LOG_FILE_BYTES (16 * 1024 * 1024)   /* (a bound) */
static struct {
    FILE *file;
    size_t len, written;
    unsigned dropped;
    char data[LOG_BYTES];
} logs[2];   /* 0 trace.txt, 1 log.txt */
static LightLock logLock;
static Thread logThread;

static FILE *LogOpen(const char *path)
{
    return fopen(path, "w");
}

static void LogWriter(void *arg)
{
    static char out[LOG_BYTES];
    (void)arg;
    for (;;) {
        svcSleepThread(1000000000LL);
        for (int i = 0; i < 2; i++) {
            LightLock_Lock(&logLock);
            size_t n = logs[i].len;
            memcpy(out, logs[i].data, n);
            logs[i].len = 0;
            LightLock_Unlock(&logLock);
            if (n && logs[i].file && logs[i].written + n <= LOG_FILE_BYTES) {
                fwrite(out, 1, n, logs[i].file);
                fflush(logs[i].file);
                logs[i].written += n;
            }
        }
    }
}

static void LogStart(void)
{
    LightLock_Init(&logLock);
    logs[0].file = LogOpen(TEST_DIR "trace.txt");
    logs[1].file = LogOpen(TEST_DIR "log.txt");
    logThread = threadCreate(LogWriter, NULL, 16 * 1024, 0x3F, 2, true);
    if (!logThread) {
        logThread = threadCreate(LogWriter, NULL, 16 * 1024, 0x3F, 0, true);   /* (an old 3DS) */
    }
}

/* (test runs' end: what is still in memory written now) */
static void LogFlush(void)
{
    LightLock_Lock(&logLock);
    for (int i = 0; i < 2; i++) {
        if (logs[i].file && logs[i].len) {
            fwrite(logs[i].data, 1, logs[i].len, logs[i].file);
            fflush(logs[i].file);
            logs[i].len = 0;
        }
    }
    LightLock_Unlock(&logLock);
}

static void LogLine(int which, const char *text, size_t n)
{
    if (!logs[which].file) return;
    LightLock_Lock(&logLock);
    if (logs[which].len + n <= LOG_BYTES) {
        memcpy(logs[which].data + logs[which].len, text, n);
        logs[which].len += n;
    } else {
        logs[which].dropped++;
    }
    LightLock_Unlock(&logLock);
}

static void TestInit(void)
{
    static const struct { const char *name; u32 key; } names[] = {
        {"A", KEY_A}, {"B", KEY_B}, {"X", KEY_X}, {"Y", KEY_Y}, {"L", KEY_L}, {"R", KEY_R}, {"ZL", KEY_ZL},
        {"ZR", KEY_ZR}, {"START", KEY_START}, {"SELECT", KEY_SELECT}, {"UP", KEY_DUP}, {"DOWN", KEY_DDOWN},
        {"LEFT", KEY_DLEFT}, {"RIGHT", KEY_DRIGHT},
    };
    char line[128], word[32];
    FILE *f;

    testInitDone = 1;
    f = fopen(TEST_DIR "script.txt", "r");
    if (!f) {
        /* profile mode: test/profile alone (no script): played by hand, timings to trace.txt and log.txt only */
        FILE *profile = fopen(TEST_DIR "profile", "r");
        if (profile) {
            fclose(profile);
            testOn = 1;
            LogStart();
            logFile = logs[1].file;
            lastTick = svcGetSystemTick();
        }
        return;
    }
    while (fgets(line, sizeof(line), f) && eventsLen < EVENTS_MAX) {
        unsigned at = 0, hold = 1;
        if (line[0] == '#' || sscanf(line, "%u %31s %u", &at, word, &hold) < 2) {
            continue;
        }
        Event *e = &events[eventsLen];
        *e = (Event){at, hold, 0, -1};
        if (!strcmp(word, "shot")) e->kind = 1;
        else if (!strcmp(word, "quit")) e->kind = 2;
        else if (!strncmp(word, "TOUCH:", 6)) {
            unsigned tx, ty;
            if (sscanf(word + 6, "%u,%u", &tx, &ty) == 2) { e->kind = 3; e->key = tx << 16 | ty; }
        } else {
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
                if (!strcmp(word, names[i].name)) { e->kind = 0; e->key = names[i].key; }
            }
        }
        if (e->kind >= 0) {
            eventsLen++;
        }
    }
    fclose(f);
    testOn = 1;
    LogStart();
    logFile = logs[1].file;
    lastTick = svcGetSystemTick();
}

/* test runs: a line per event, flushed (where a stall happens) */
void N3dsTrace(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    if (!testInitDone) {
        TestInit();
    }
    if (!testOn) {
        return;
    }
    u32 tid = 0;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);
    int n = snprintf(line, sizeof(line), "%.3f t%lu ", (double)svcGetSystemTick() / SYSCLOCK_ARM11, (unsigned long)tid);
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    LogLine(0, line, (size_t)n);
}

u32 n3dsTestKeys(void)
{
    u32 keys = 0;

    if (!testInitDone) {
        TestInit();
    }
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].kind == 0 && frame >= events[i].frame && frame < events[i].frame + events[i].hold) {
            keys |= events[i].key;
        }
    }
    return keys;
}

/* test runs: a touch of the bottom screen held now (script "TOUCH:x,y") */
int n3dsTestTouch(int *x, int *y)
{
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].kind == 3 && frame >= events[i].frame && frame < events[i].frame + events[i].hold) {
            *x = (int)(events[i].key >> 16), *y = (int)(events[i].key & 0xFFFF);
            return 1;
        }
    }
    return 0;
}

static void ScreenshotSide(gfx3dSide_t side, const char *suffix);
static void Screenshot(void)
{
    ScreenshotSide(GFX_LEFT, "");
    if (gfxIs3D()) {
        ScreenshotSide(GFX_RIGHT, "_r");
    }
    {
        /* the bottom screen (the race HUD), when it has the top's format */
        u16 fw, fh;
        u8 *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);
        char name[96];
        static u8 row[320 * 3];
        FILE *f;

        if (gfxGetScreenFormat(GFX_BOTTOM) != GSP_BGR8_OES) {
            return;
        }
        snprintf(name, sizeof(name), TEST_DIR "shot_%05lu_b.ppm", (unsigned long)frame);
        f = fopen(name, "wb");
        if (!f) {
            return;
        }
        fprintf(f, "P6\n320 240\n255\n");
        for (int y = 0; y < 240; y++) {
            for (int x = 0; x < 320; x++) {
                u8 *p = fb + (x * 240 + (239 - y)) * 3;   /* BGR8 */
                row[x * 3 + 0] = p[2];
                row[x * 3 + 1] = p[1];
                row[x * 3 + 2] = p[0];
            }
            fwrite(row, 1, sizeof(row), f);
        }
        fclose(f);
    }
}

static void ScreenshotSide(gfx3dSide_t side, const char *suffix)
{
    u16 fw, fh;
    u8 *fb = gfxGetFramebuffer(GFX_TOP, side, &fw, &fh);
    char name[96];
    static u8 row[400 * 3];
    FILE *f;

    snprintf(name, sizeof(name), TEST_DIR "shot_%05lu%s.ppm", (unsigned long)frame, suffix);
    f = fopen(name, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6\n400 240\n255\n");
    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < 400; x++) {
            u8 *p = fb + (x * 240 + (239 - y)) * 3;   /* BGR8 */
            row[x * 3 + 0] = p[2];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = p[0];
        }
        fwrite(row, 1, sizeof(row), f);
    }
    fclose(f);
}

void N3dsAfterPresent(void)
{
    u64 now;
    double dt;

    if (!testInitDone) {
        TestInit();
    }
    if (!testOn) {
        return;
    }
    now = svcGetSystemTick();
    dt = (double)(now - lastTick) / SYSCLOCK_ARM11;
    lastTick = now;
    sum += dt;
    worst = dt > worst ? dt : worst;
    frame++;
    if (frame < 400) N3dsTrace("present %lu", (unsigned long)frame);
    if (logFile && frame % 60 == 0) {
        char line[96];
        int n = snprintf(line, sizeof(line), "picture %lu: avg %.1f ms, max %.1f ms\n", (unsigned long)frame, sum / 60 * 1000,
                         worst * 1000);
        LogLine(1, line, (size_t)n);
        sum = worst = 0;
    }
    for (int i = 0; i < eventsLen; i++) {
        if (events[i].frame != frame) {
            continue;
        }
        if (events[i].kind == 1) {
            void N3dsGpuSettle(void);
            N3dsGpuSettle();
            Screenshot();
            if (frame == 5) {
                void N3dsPatternTest(const char *dir);
                N3dsPatternTest(TEST_DIR);
            }
            if (frame == 120) {
                void N3dsDumpVram(const char *dir);
                N3dsDumpVram(TEST_DIR);
            }
        } else if (events[i].kind == 2) {
            FILE *d = fopen(TEST_DIR "done", "w");
            if (d) fclose(d);
            LogFlush();
            exit(0);
        }
    }
}

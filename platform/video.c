/* The SDL window, graphics device and event pump. */
#include <SDL3/SDL.h>
#include "render/state.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug_ui.h"
#include "link.h"
#include "platform.h"
#include "psx/gpu.h"
#include "psx/psx_io.h"
#include "settings.h"
#include "updates.h"
#include "touch.h"
#include "trace.h"
#ifdef PORT_SECOND_GAME
#include "second/second.h"
#endif

static SDL_Window *window;
static SDL_GLContext context;

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
/* One visible presentation per browser refresh. Resume after its compositor
   turn, so another picture cannot overwrite it or accumulate extra GPU work.
   Field catch-up in libetc keeps simulation time separate from presentation. */
EM_ASYNC_JS(void, ShowPicture, (void), {
    Module.pictureUnseen = true;
    if (!document.hidden) await new Promise(requestAnimationFrame);
    await Module.gamePresentation.wait();
    await new Promise(function (resolve) { setTimeout(resolve, document.hidden ? 16 : 0); });
    Module.pictureUnseen = false;
});
#endif

/* Input events go to the pad emulation (platform/psx), which defines this. */

void PortLog(const char *format, ...)
{
    static int enabled = -1;
    va_list arguments;

    if (enabled < 0) {
        enabled = SDL_getenv("WIPEOUT_DEBUG") != NULL;
    }
    if (enabled) {
        va_start(arguments, format);
        vfprintf(stderr, format, arguments);
        va_end(arguments);
    }
}

#ifdef PORT_GLES
/* The display (by name, e.g. "DSI-2") of a handheld with more than one screen; 0: none of that name */
static SDL_DisplayID DisplayNamed(const char *wanted, int log)
{
    SDL_DisplayID chosen = 0;
    int count = 0;
    SDL_DisplayID *displays = SDL_GetDisplays(&count);

    for (int i = 0; displays && i < count; i++) {
        const char *name = SDL_GetDisplayName(displays[i]);
        if (log) SDL_Log("display %d: %s", i, name ? name : "?");
        if (wanted && name && SDL_strstr(name, wanted) && !chosen) chosen = displays[i];
    }
    SDL_free(displays);
    return chosen;
}

static SDL_Window *WindowOn(SDL_DisplayID display, const char *title, int width, int height, SDL_WindowFlags flags)
{
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_Window *made;

    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, flags);
    made = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    return made;
}
#endif

#ifdef PORT_DUAL_SCREEN
/* A second screen (WIPEOUT_BOTTOM_DISPLAY, by name): a full-screen window there, drawn with the game's context, for
   the race HUD (gpu_renderer.c); its touchscreen (WIPEOUT_TOUCH_DEVICE, an evdev node, or the first touchscreen
   found) taps the HUD's music buttons (hud.c). */
#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>
#include <dirent.h>
/* The bottom panel is driven directly (KMS), not through a second SDL window: SDL's KMSDRM sets up only its first
   display under atomic modesetting, and its legacy path (two windows) was slow and showed the picture across both
   panels. The top stays SDL's one window. Here: three dumb buffers on SDL's own DRM device (it is DRM master),
   each imported into EGL as a renderbuffer, the HUD drawn into one with the GPU (gpu_renderer.c's PresentBottom,
   through the window-framebuffer override) and flipped onto the bottom panel's CRTC; no CPU copies. */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <time.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
extern unsigned int portWindowFramebufferOverride; /* render/device_gl.c */
#define BOTTOM_BUFFERS 4 /* on the panel, on its way there (BottomFlipper), waiting, being drawn */
static struct {
    int fd;
    uint32_t crtc, connector, width, height;
    struct drm_mode_modeinfo mode;
    struct {
        uint32_t handle, pitch, fb;
        int prime;
        EGLImageKHR image;
        GLuint renderbuffer, framebuffer;
    } buf[BOTTOM_BUFFERS];
    int next, shown, pending, flipping, modeSet, open;
} bottom = {.fd = -1, .shown = -1, .pending = -1, .flipping = -1};
static int touchFd = -1, touchMinX, touchMaxX = 1, touchMinY, touchMaxY = 1, touchSwapXY, touchFlipX, touchFlipY;
static int touchDown, touchX, touchY, touchTapped, touchTapX, touchTapY, touchTapAge;

static int DrmIoctl(int fd, unsigned long request, void *arg)
{
    int r;
    do r = ioctl(fd, request, arg); while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

/* the connector named (DSI-1: type DSI, its first), its CRTC (bound now, or a free one), its first mode */
static int BottomFindOutput(const char *name)
{
    static const char *types[] = {"Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS",
                                  "Component", "DIN", "DP", "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI"};
    struct drm_mode_card_res res = {0};
    uint32_t connectors[16], crtcs[8], encoders[16];
    uint32_t usedCrtcs = 0, i;
    int found = -1;

    if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return 0;
    if (res.count_connectors > 16 || res.count_crtcs > 8 || res.count_encoders > 16) return 0;
    res.connector_id_ptr = (uintptr_t)connectors;
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.encoder_id_ptr = (uintptr_t)encoders;
    res.count_fbs = 0;
    if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return 0;
    for (i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector c = {.connector_id = connectors[i]};
        char cname[32];
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        SDL_snprintf(cname, sizeof(cname), "%s-%u", c.connector_type < SDL_arraysize(types) ? types[c.connector_type]
                                                                                         : "?", c.connector_type_id);
        if (c.encoder_id) {
            struct drm_mode_get_encoder e = {.encoder_id = c.encoder_id};
            if (!DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETENCODER, &e) && e.crtc_id) {
                for (uint32_t k = 0; k < res.count_crtcs; k++)
                    if (crtcs[k] == e.crtc_id && SDL_strcmp(cname, name)) usedCrtcs |= 1u << k;
            }
        }
        if (SDL_strcmp(cname, name)) continue;
        struct drm_mode_modeinfo modes[8];
        uint32_t encs[8];
        if (c.count_modes == 0 || c.count_modes > 8 || c.count_encoders > 8) continue;
        c.modes_ptr = (uintptr_t)modes; c.encoders_ptr = (uintptr_t)encs;
        c.count_props = 0; c.props_ptr = c.prop_values_ptr = 0;
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1) continue;
        bottom.connector = c.connector_id;
        bottom.mode = modes[0];
        for (uint32_t m = 0; m < c.count_modes; m++)
            if (modes[m].type & DRM_MODE_TYPE_PREFERRED) bottom.mode = modes[m];
        bottom.width = bottom.mode.hdisplay; bottom.height = bottom.mode.vdisplay;
        /* its CRTC: the encoder's now, else the first its encoders can drive that no other connector holds */
        for (uint32_t k = 0; k < c.count_encoders && !bottom.crtc; k++) {
            struct drm_mode_get_encoder e = {.encoder_id = encs[k]};
            if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETENCODER, &e)) continue;
            if (c.encoder_id == encs[k] && e.crtc_id) { bottom.crtc = e.crtc_id; break; }
        }
        found = (int)i;
        if (!bottom.crtc) {
            for (uint32_t k = 0; k < c.count_encoders && !bottom.crtc; k++) {
                struct drm_mode_get_encoder e = {.encoder_id = encs[k]};
                if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETENCODER, &e)) continue;
                for (uint32_t j = 0; j < res.count_crtcs; j++)
                    if ((e.possible_crtcs & (1u << j)) && !(usedCrtcs & (1u << j))) { bottom.crtc = crtcs[j]; break; }
            }
        }
    }
    return found >= 0 && bottom.crtc;
}

static int BottomBuffers(void)
{
    PFNEGLCREATEIMAGEKHRPROC createImage = (PFNEGLCREATEIMAGEKHRPROC)SDL_EGL_GetProcAddress("eglCreateImageKHR");
    PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC storage =
        (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)SDL_GL_GetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    EGLDisplay display = SDL_EGL_GetCurrentDisplay();

    if (!createImage || !storage || !display) {
        SDL_Log("bottom screen: no EGL image import (%p %p %p)", (void *)createImage, (void *)storage, display);
        return 0;
    }
    for (int i = 0; i < BOTTOM_BUFFERS; i++) {
        struct drm_mode_create_dumb create = {.width = bottom.width, .height = bottom.height, .bpp = 32};
        struct drm_mode_fb_cmd2 fb = {0};
        struct drm_prime_handle prime = {0};
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) { SDL_Log("bottom: create_dumb %d", errno); return 0; }
        bottom.buf[i].handle = create.handle;
        bottom.buf[i].pitch = create.pitch;
        fb.width = bottom.width; fb.height = bottom.height; fb.pixel_format = DRM_FORMAT_XRGB8888;
        fb.handles[0] = create.handle; fb.pitches[0] = create.pitch;
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_ADDFB2, &fb)) { SDL_Log("bottom: addfb2 %d", errno); return 0; }
        bottom.buf[i].fb = fb.fb_id;
        prime.handle = create.handle; prime.flags = DRM_CLOEXEC | DRM_RDWR;
        if (DrmIoctl(bottom.fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime)) { SDL_Log("bottom: prime %d", errno); return 0; }
        bottom.buf[i].prime = prime.fd;
        /* (cleared first: black until the first HUD) */
        struct drm_mode_map_dumb map = {.handle = create.handle};
        if (!DrmIoctl(bottom.fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) {
            void *p = mmap(NULL, create.size, PROT_WRITE, MAP_SHARED, bottom.fd, map.offset);
            if (p != MAP_FAILED) { memset(p, 0, create.size); munmap(p, create.size); }
        }
        EGLint attrs[] = {EGL_WIDTH, (EGLint)bottom.width, EGL_HEIGHT, (EGLint)bottom.height,
                          EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_XRGB8888, EGL_DMA_BUF_PLANE0_FD_EXT, prime.fd,
                          EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0, EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)create.pitch, EGL_NONE};
        bottom.buf[i].image = createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
        if (bottom.buf[i].image == EGL_NO_IMAGE_KHR) { PFNEGLGETERRORPROC err = (PFNEGLGETERRORPROC)SDL_EGL_GetProcAddress("eglGetError"); SDL_Log("bottom: eglCreateImage 0x%x", err ? err() : 0); return 0; }
        glGenRenderbuffers(1, &bottom.buf[i].renderbuffer);
        glBindRenderbuffer(GL_RENDERBUFFER, bottom.buf[i].renderbuffer);
        storage(GL_RENDERBUFFER, bottom.buf[i].image);
        glGenFramebuffers(1, &bottom.buf[i].framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, bottom.buf[i].framebuffer);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, bottom.buf[i].renderbuffer);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE) { SDL_Log("bottom: framebuffer 0x%x", status); return 0; }
    }
    return 1;
}

/* The top panel's refresh (its CRTC: the active one that is not the bottom's). */
static int PanelRefresh(uint64_t *when, uint32_t *sequence)
{
    static int pipe = -2;
    union drm_wait_vblank wait;

    if (bottom.fd < 0) return 0;
    if (pipe == -2) {
        struct drm_mode_card_res res = {0};
        uint32_t crtcs[8];

        pipe = -1;
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || res.count_crtcs > 8) return 0;
        res.crtc_id_ptr = (uintptr_t)crtcs;
        res.count_connectors = res.count_encoders = res.count_fbs = 0;
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return 0;
        for (uint32_t i = 0; i < res.count_crtcs; i++) {
            struct drm_mode_crtc c = {.crtc_id = crtcs[i]};
            if (crtcs[i] != bottom.crtc && !DrmIoctl(bottom.fd, DRM_IOCTL_MODE_GETCRTC, &c) && c.mode_valid) pipe = (int)i;
        }
        SDL_Log("top panel: pipe %d", pipe);
    }
    if (pipe < 0) return 0;
    memset(&wait, 0, sizeof(wait));
    wait.request.type = _DRM_VBLANK_RELATIVE | ((uint32_t)pipe << _DRM_VBLANK_HIGH_CRTC_SHIFT & _DRM_VBLANK_HIGH_CRTC_MASK);
    if (DrmIoctl(bottom.fd, DRM_IOCTL_WAIT_VBLANK, &wait)) {
        SDL_Log("top panel: no refresh times (%d)", errno);
        pipe = -1;
        return 0;
    }
    *when = (uint64_t)wait.reply.tval_sec * 1000000000ull + (uint64_t)wait.reply.tval_usec * 1000ull; /* CLOCK_MONOTONIC */
    *sequence = wait.reply.sequence;
    return 1;
}

static uint64_t Monotonic(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* The refresh's period measured over the refreshes since the first asked for. */
int PortPanelRefresh(uint64_t *when, uint32_t *sequence, double *period)
{
    static uint64_t firstWhen;
    static uint32_t firstSequence;

    if (!PanelRefresh(when, sequence)) return 0;
    if (!firstWhen || *sequence < firstSequence) {
        firstWhen = *when;
        firstSequence = *sequence;
    }
    *period = *sequence - firstSequence > 60 ? (double)(*when - firstWhen) / (*sequence - firstSequence) : 16666667.0;
    return 1;
}

int64_t PortPanelPhase(int64_t *period)
{
    uint64_t when;
    uint32_t sequence;
    double p;

    if (!bottom.open || !PortPanelRefresh(&when, &sequence, &p)) return -1;
    *period = (int64_t)p;
    return ((int64_t)(Monotonic() - when) % *period + *period) % *period;
}

static void BottomOpen(SDL_WindowFlags flags)
{
    const char *name = SDL_getenv("WIPEOUT_BOTTOM_DISPLAY");

    (void)flags;
    if (!name || !*name) return;
    bottom.fd = (int)SDL_GetNumberProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_KMSDRM_DRM_FD_NUMBER, -1);
    if (bottom.fd < 0) { SDL_Log("bottom screen: no DRM device (not KMSDRM?)"); return; }
    if (!BottomFindOutput(name)) { SDL_Log("bottom screen: %s not found", name); return; }
    if (!BottomBuffers()) return;
    bottom.open = 1;
    SDL_Log("bottom screen: %s, CRTC %u, %ux%u, %d buffers", name, bottom.crtc, bottom.width, bottom.height,
            BOTTOM_BUFFERS);
}

/* gpu_renderer.c: whether there is a bottom screen; with width, its next buffer is bound as the window's framebuffer
   (its size given) for drawing */
int PortBottomOpen(int *width, int *height)
{
    if (!bottom.open) return 0;
    if (width) {
        static int offscreen = -1;
        static GLuint offFb, offRb;
        if (offscreen < 0) offscreen = SDL_getenv("WIPEOUT_BOTTOM_OFFSCREEN") != NULL; /* (test) */
        if (offscreen) {
            if (!offFb) {
                glGenRenderbuffers(1, &offRb);
                glBindRenderbuffer(GL_RENDERBUFFER, offRb);
                glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)bottom.width, (GLsizei)bottom.height);
                glGenFramebuffers(1, &offFb);
                glBindFramebuffer(GL_FRAMEBUFFER, offFb);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, offRb);
            }
            portWindowFramebufferOverride = offFb;
            *width = (int)bottom.width;
            *height = (int)bottom.height;
            return 1;
        }
        portWindowFramebufferOverride = bottom.buf[bottom.next].framebuffer;
        *width = (int)bottom.width;
        *height = (int)bottom.height;
    }
    return 1;
}

/* ... its picture done: flipped onto the bottom CRTC by PortBottomCommit after the top's next swap (which sends
   the drawing to the GPU: no flush of its own, which cost the top a picture in ten at 60 a second), the window's own
   framebuffer bound again; the next buffer drawn is one neither shown nor waiting */
void PortBottomShow(void)
{
    int i;

    portWindowFramebufferOverride = 0;
    bottom.pending = bottom.next;
    for (i = 1; i <= BOTTOM_BUFFERS; i++) {
        int b = (bottom.pending + i) % BOTTOM_BUFFERS;
        if (b != bottom.shown && b != bottom.pending && b != bottom.flipping) break;
    }
    bottom.next = (bottom.pending + i) % BOTTOM_BUFFERS;
}

/* The flip on a thread of its own: the call waits for the top's picture still being drawn where that drew into the
   video memory's texture too (4 to 8 ms of the game's 33 in Valparaiso, whose texture changes in each frame). */
static struct { SDL_Semaphore *go; SDL_AtomicInt state; int result; } flipper; /* state: 0 idle, 1 asked, 2 done */

static int BottomFlip(int i)
{
    struct drm_mode_crtc_page_flip flip = {.crtc_id = bottom.crtc, .fb_id = bottom.buf[i].fb, .flags = 0};

    if (ioctl(bottom.fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip)) {
        static int logged;
        if (errno != EBUSY && logged++ < 10) SDL_Log("bottom: page flip %d", errno);
        return 0;
    }
    return 1;
}

static int SDLCALL BottomFlipper(void *unused)
{
    (void)unused;
    for (;;) {
        SDL_WaitSemaphore(flipper.go);
        if (SDL_GetAtomicInt(&flipper.state) != 1) continue;
        flipper.result = BottomFlip(bottom.flipping);
        SDL_SetAtomicInt(&flipper.state, 2);
    }
    return 0;
}

static int BottomThreaded(void)
{
    static int on = -1;

    if (on < 0) {
        const char *value = SDL_getenv("WIPEOUT_BOTTOM_THREAD");
        SDL_Thread *thread = NULL;

        if (!value || SDL_atoi(value)) {
            flipper.go = SDL_CreateSemaphore(0);
            thread = flipper.go ? SDL_CreateThread(BottomFlipper, "bottom flip", NULL) : NULL;
            if (thread) SDL_DetachThread(thread);
        }
        on = thread != NULL;
    }
    return on;
}

/* before the device is closed: no flip on its way */
static void BottomFlipsDone(void)
{
    for (int i = 0; i < 200 && SDL_GetAtomicInt(&flipper.state) == 1; i++) SDL_Delay(1);
}

/* gpu_renderer.c, after each top swap: the bottom's waiting picture to the panel at its next refresh (no event: SDL
   owns the DRM device's events; a flip still busy is tried again after the next swap) */
void PortBottomCommit(void)
{
    int i;

    if (SDL_GetAtomicInt(&flipper.state) == 1) return; /* (the flip before is still on its way: after the next swap) */
    if (SDL_GetAtomicInt(&flipper.state) == 2) {
        if (flipper.result) {
            bottom.shown = bottom.flipping;
        } else if (bottom.pending < 0) {
            bottom.pending = bottom.flipping; /* (refused: again, unless a newer picture waits) */
        }
        bottom.flipping = -1;
        SDL_SetAtomicInt(&flipper.state, 0);
    }
    i = bottom.pending;
    if (i < 0) return;
    if (!bottom.modeSet) {
        struct drm_mode_crtc crtc = {.crtc_id = bottom.crtc, .fb_id = bottom.buf[i].fb, .mode_valid = 1,
                                     .set_connectors_ptr = (uintptr_t)&bottom.connector, .count_connectors = 1};
        crtc.mode = bottom.mode;
        if (DrmIoctl(bottom.fd, DRM_IOCTL_MODE_SETCRTC, &crtc)) {
            SDL_Log("bottom: setcrtc %d", errno);
            bottom.pending = -1;
            return;
        }
        bottom.modeSet = 1;
    } else {
        static int noFlip = -1;
        if (noFlip < 0) noFlip = SDL_getenv("WIPEOUT_BOTTOM_NOFLIP") != NULL; /* (test) */
        if (noFlip) { bottom.pending = -1; return; }
        if (BottomThreaded()) {
            bottom.flipping = i;
            bottom.pending = -1;
            SDL_SetAtomicInt(&flipper.state, 1);
            SDL_SignalSemaphore(flipper.go);
            return;
        }
        if (!BottomFlip(i)) return;
    }
    bottom.shown = i;
    bottom.pending = -1;
}

static int TouchscreenNamed(const char *path)
{
    unsigned long abs[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct input_absinfo info;

    if (fd < 0) return -1;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) < 0 ||
        !(abs[ABS_MT_POSITION_X / (8 * sizeof(long))] & (1UL << (ABS_MT_POSITION_X % (8 * sizeof(long)))))) {
        close(fd);
        return -1;
    }
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &info) == 0) touchMinX = info.minimum, touchMaxX = info.maximum;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &info) == 0) touchMinY = info.minimum, touchMaxY = info.maximum;
    return fd;
}

static void TouchOpen(void)
{
    const char *path = SDL_getenv("WIPEOUT_TOUCH_DEVICE");
    const char *how = SDL_getenv("WIPEOUT_TOUCH_ORIENT"); /* any of "swap" "flipx" "flipy" */

    if (how) {
        touchSwapXY = SDL_strstr(how, "swap") != NULL;
        touchFlipX = SDL_strstr(how, "flipx") != NULL;
        touchFlipY = SDL_strstr(how, "flipy") != NULL;
    }
    if (path) {
        touchFd = TouchscreenNamed(path);
    } else {
        DIR *dir = opendir("/dev/input");
        struct dirent *entry;
        char node[300];

        while (dir && touchFd < 0 && (entry = readdir(dir))) {
            if (SDL_strncmp(entry->d_name, "event", 5)) continue;
            SDL_snprintf(node, sizeof(node), "/dev/input/%s", entry->d_name);
            touchFd = TouchscreenNamed(node);
        }
        if (dir) closedir(dir);
    }
    SDL_Log("touchscreen: %s (x %d-%d, y %d-%d)", touchFd >= 0 ? "found" : "none", touchMinX, touchMaxX, touchMinY,
            touchMaxY);
}

/* the touchscreen's events since the last frame: a new touch is a tap, at the bottom screen's console pixels
   (320 x 240) */
static void TouchPoll(void)
{
    struct input_event ev;

    if (touchFd < 0) return;
    while (read(touchFd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_X) touchX = ev.value;
        else if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_Y) touchY = ev.value;
        else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
            if (ev.value && !touchDown) touchTapped = 2; /* (its position may come after: taken at SYN_REPORT) */
            touchDown = ev.value;
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT && touchTapped == 2) {
            float fx = (float)(touchX - touchMinX) / (float)SDL_max(touchMaxX - touchMinX, 1);
            float fy = (float)(touchY - touchMinY) / (float)SDL_max(touchMaxY - touchMinY, 1);
            if (touchSwapXY) {
                float t = fx;
                fx = fy, fy = t;
            }
            if (touchFlipX) fx = 1 - fx;
            if (touchFlipY) fy = 1 - fy;
            touchTapX = (int)(fx * 320), touchTapY = (int)(fy * 240);
            touchTapped = 1;
            touchTapAge = 0;
            SDL_Log("tap %d,%d (raw %d,%d)", touchTapX, touchTapY, touchX, touchY);
        }
    }
}

/* a new touch of the bottom screen since the last call, and where (hud.c's music panel) */
int PortTouchTap(int *x, int *y)
{
    TouchPoll();
    if (touchTapped != 1 || touchTapAge > 4) return 0; /* (a tap a few fields old: in a menu, before the race) */
    touchTapped = 0;
    *x = touchTapX, *y = touchTapY;
    return 1;
}
#endif

int PortVideoInit(void)
{
    SDL_WindowFlags flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;

#ifdef PORT_SECOND_GAME
    if (portConfig.secondPlayer) {
        /* the second player's game: it draws with the hidden window the first game made for it (windows are the
           main thread's), on its own thread */
        window = PortSecondGameWindow();
        context = PortSecondGameContext();
        if (!window || !context || !SDL_GL_MakeCurrent(window, context)) {
            SDL_Log("second player: %s", SDL_GetError());
            return 0;
        }
        /* This offscreen producer uses the host's OpenGL context on its worker thread. */
        if (!RenderStartBackend(window, RENDER_OPENGL)) {
            SDL_Log("second player renderer: %s", RenderBackendError());
            return 0;
        }
        PortSwapInterval(0);
        return GpuInit();
    }
#endif
    /* Visible benchmarks still use test isolation for settings and saves. */
    if (portConfig.hidden && !SDL_getenv("WIPEOUT_SHOW_TEST_WINDOW")) {
        flags |= SDL_WINDOW_HIDDEN;
    } else if (portConfig.fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN;
    }
#if defined(__EMSCRIPTEN__) || defined(PORT_MOBILE) || defined(PORT_GLES)
#ifdef __EMSCRIPTEN__
    /* viewport.js owns CSS bounds; SDL's resizable window follows them at the current pixel density. */
    /* The game owns its offscreen depth and alpha buffers. The browser's
       presentation surface is opaque and needs neither attachment. */
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
#else
    flags |= SDL_WINDOW_FULLSCREEN; /* a phone or tablet: the whole screen */
#endif
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3); /* WebGL 2, OpenGL ES 3 */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
#ifdef PORT_MOBILE
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight"); /* (the game is wide, whichever way up) */
#endif
#ifdef PORT_GLES
    {
        /* WIPEOUT_DISPLAY: the display (by name, e.g. "DSI-2") a handheld with two screens draws on */
        SDL_DisplayID chosen = DisplayNamed(SDL_getenv("WIPEOUT_DISPLAY"), 1);
        window = chosen ? WindowOn(chosen, "Wipeout XL", portConfig.windowWidth, portConfig.windowHeight, flags)
                        : SDL_CreateWindow("Wipeout XL", portConfig.windowWidth, portConfig.windowHeight, flags);
    }
#else
    window = SDL_CreateWindow("Wipeout XL", portConfig.windowWidth, portConfig.windowHeight, flags);
#endif
    if (!window) {
        SDL_Log("window: %s", SDL_GetError());
        return 0;
    }
    context = SDL_GL_CreateContext(window);
    if (!context) {
        SDL_Log("OpenGL: %s", SDL_GetError());
        return 0;
    }
#ifdef PORT_DUAL_SCREEN
    BottomOpen(flags);
    if (bottom.open) {
        TouchOpen();
    }
#endif
    SDL_GL_MakeCurrent(window, context);
    SDL_SetPointerProperty(SDL_GetWindowProperties(window), "wipeout.opengl.context", context);
    RenderBackend preferred = (RenderBackend)portSettings.graphicsBackend;
    const char *renderer = SDL_getenv("WIPEOUT_RENDERER");
    if (renderer && !RenderFindBackend(renderer, &preferred))
        preferred = RenderDefaultBackend();
    if (!RenderBackendAvailable(preferred))
        preferred = RenderDefaultBackend();
    int useDefault = preferred == RenderDefaultBackend();
    int ready = useDefault ? RenderStart(window) : RenderStartBackend(window, preferred);
    if (!ready) {
        SDL_Log("renderer: %s", RenderBackendError());
        if (useDefault || !RenderStart(window))
            return 0;
    }
    portSettings.graphicsBackend = RenderActiveBackend();
#ifdef SDL_PLATFORM_IOS
    GpuSetWindowFramebuffer((unsigned int)SDL_GetNumberProperty(SDL_GetWindowProperties(window),
                                                                SDL_PROP_WINDOW_UIKIT_OPENGL_FRAMEBUFFER_NUMBER, 0));
#endif
    TouchInit(window);
    if (!portConfig.hidden || SDL_getenv("WIPEOUT_DEBUG_UI")) {
        DebugUiInit(window, context); /* WIPEOUT_DEBUG_UI: also in a hidden test run */
    }
    PortSwapInterval(1);
    return GpuInit();
}

SDL_Window *PortWindow(void)
{
    return window;
}

/* The game paces itself to the console's field rate (libetc.c). On screen each picture also waits for the
   display's refresh, so it never tears (adaptive where the driver offers it), unless the frame rate is
   uncapped or capped (the settings); tests run unthrottled. */
void PortSwapInterval(int vsync)
{
    if (portConfig.hidden || portConfig.fixedStep)
        vsync = 0;
    RenderSetVsync(vsync);
}

void PortVideoShutdown(void)
{
    DebugUiShutdown();
    RenderStop();
#ifdef PORT_SECOND_GAME
    if (portConfig.secondPlayer) {
        return; /* (its window and drawing context are the first game's to close: host.c) */
    }
#endif
    if (context) {
        SDL_GL_DestroyContext(context);
    }
    if (window) {
#ifdef PORT_DUAL_SCREEN
        BottomFlipsDone();
#endif
        SDL_DestroyWindow(window);
    }
}

int PortWindowFullscreen(void)
{
    return window && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
}

void PortWindowSize(int *width, int *height)
{
    SDL_GetWindowSize(window, width, height);
}

void PortDrawableSize(int *width, int *height)
{
    SDL_GetWindowSizeInPixels(window, width, height);
}

static int shown;

int PortShownFrames(void)
{
    return shown;
}

static void Capture(void)
{
    int width, height;
    unsigned char *pixels;
    char path[1024];
    FILE *file;
    int y;

    shown++;
    if (!portConfig.captureDir || portConfig.captureEvery <= 0 || shown < portConfig.captureFrom ||
        (portConfig.captureTo && shown > portConfig.captureTo) ||
        shown % portConfig.captureEvery) {
        return;
    }
    PortDrawableSize(&width, &height);
    /* The device contract returns window pixels in RGBA order. */
    pixels = SDL_malloc((size_t)width * height * 4);
    RgReadPixels(0, 0, width, height, RG_RGBA, RG_UNSIGNED_BYTE, pixels);
    if (SDL_getenv("WIPEOUT_ALPHA_CHECK")) {
        /* tests: pixels the window would show see-through */
        long low = 0, k;

        for (k = 0; k < (long)width * height; k++) {
            low += pixels[k * 4 + 3] < 255;
        }
        PortLog("alpha: frame %d has %ld see-through pixels\n", shown, low);
    }
    SDL_snprintf(path, sizeof(path), "%s/frame_%06d.ppm", portConfig.captureDir, shown);
    file = fopen(path, "wb");
    if (file) {
        fprintf(file, "P6\n%d %d\n255\n", width, height);
        size_t k;

        for (k = 0; k < (size_t)width * height; k++) { /* RGBA to RGB, in place */
            memmove(pixels + k * 3, pixels + k * 4, 3);
        }
        for (y = height - 1; y >= 0; y--) {
            fwrite(pixels + (size_t)y * width * 3, 1, (size_t)width * 3, file);
        }
        fclose(file);
    }
    SDL_free(pixels);
}

/* Tests (WIPEOUT_VRAM_DUMP=file.ppm): all of video memory as a picture. */
void PortDumpVram(void)
{
    const char *path = SDL_getenv("WIPEOUT_VRAM_DUMP");
    FILE *file;
    int x, y;

    if (!path || !(file = fopen(path, "wb"))) {
        return;
    }
    GpuReadBack(0, 0, 320, VRAM_HEIGHT); /* the drawn part; the rest is only ever uploaded */
    fprintf(file, "P6\n%d %d\n255\n", VRAM_WIDTH, VRAM_HEIGHT);
    for (y = 0; y < VRAM_HEIGHT; y++) {
        for (x = 0; x < VRAM_WIDTH; x++) {
            uint16_t v = psxVram[y][x];

            fputc((v & 31) * 255 / 31, file);
            fputc((v >> 5 & 31) * 255 / 31, file);
            fputc((v >> 10 & 31) * 255 / 31, file);
        }
    }
    fclose(file);
}

/* Optional local benchmark output: measured presentations and game updates, independent of each other. */
static void TimingLog(void)
{
    static int opened, wasRacing;
    static FILE *file, *intervals;
    static uint64_t previous;
    static uint64_t last, frames, fieldCount;
    static int pictures;
    uint64_t now;
    int racing;

    if (!opened) {
        const char *path = SDL_getenv("WIPEOUT_TIMING_LOG");
        const char *intervalPath = SDL_getenv("WIPEOUT_FRAME_TIMING_LOG");
        if (intervalPath && !portConfig.secondPlayer) intervals = fopen(intervalPath, "w");
        if (intervals) fprintf(intervals, "seconds,interval_ms,game_frame\n");
        opened = 1;
        if (path && !portConfig.secondPlayer) file = fopen(path, "w");
        if (file) fprintf(file, "seconds,display_fps,game_fps,field_hz,racing,cap,"
                                "arr_n,arr_kb,arr_ms,up_n,up_kb,up_ms,rd_n,rd_kb,rd_ms\n");
    }
    if (!file && !intervals) return;
    now = SDL_GetTicksNS();
    if (intervals && previous)
        fprintf(intervals, "%.6f,%.6f,%llu\n", now / 1e9, (now - previous) / 1e6,
                (unsigned long long)PortGameFrames());
    previous = now;
    if (!file) return;
    racing = PortLinkRaceActive() && PortLinkSplit();
    if (!last || racing != wasRacing) {
        last = now; frames = PortGameFrames(); fieldCount = PsxFieldCount(); pictures = shown;
        wasRacing = racing;
    } else if (now - last >= 1000000000ull) {
        double seconds = (now - last) / 1e9;
        extern unsigned long long portGlStats[3][3];
        fprintf(file, "%.3f,%.3f,%.3f,%.3f,%d,%d", now/1e9, (shown-pictures)/seconds,
                (PortGameFrames()-frames)/seconds, (PsxFieldCount()-fieldCount)/seconds, racing,
                portSettings.frameRate == FRAME_RATE_CAPPED ? portSettings.frameCap : 0);
        for (int k = 0; k < 3; k++) {
            fprintf(file, ",%llu,%llu,%.1f", portGlStats[k][0], portGlStats[k][1] / 1024, portGlStats[k][2] / 1e6);
            portGlStats[k][0] = portGlStats[k][1] = portGlStats[k][2] = 0;
        }
        fputc('\n', file);
        fflush(file);
        last = now; frames = PortGameFrames(); fieldCount = PsxFieldCount(); pictures = shown;
    }
}

/* Deterministic integration runs can exercise repeated switches while a race
   is running. Visible games use the console selector. */
static void TestBackendSwitch(void)
{
    static const char *next;
    static int checked;
    if (!portConfig.hidden)
        return;
    if (!checked) {
        next = SDL_getenv("WIPEOUT_RENDERER_SWITCH");
        checked = 1;
    }
    if (!next || !*next)
        return;
    unsigned frame;
    char name[24];
    int used = 0;
    if (SDL_sscanf(next, "%u:%23[^,]%n", &frame, name, &used) < 2 || !used) {
        next = NULL;
        return;
    }
    if (shown < (int)frame)
        return;
    RenderRequestBackendName(name);
    next += used;
    if (*next == ',')
        next++;
}

void PortVideoPresent(void)
{
    /* The picture is opaque: blending (the subtractive modes, the fade) also changes the alpha the
       framebuffer holds, and the window system composites the window with it, so such pixels showed
       what is behind the window (black holes where ship shadows were). */
    RgDisable(RG_SCISSOR_TEST); /* the presenters leave the window's framebuffer bound */
    DebugUiRender();
    RgDisable(RG_SCISSOR_TEST);
    RgColorMask(0, 0, 0, 1);
    RgClearColor(0,0,0,1);
    RgClear(RG_COLOR_BUFFER_BIT);
    RgColorMask(1, 1, 1, 1);
    Capture();
    RenderPresent();
    TestBackendSwitch();
    RenderBackend oldBackend = RenderActiveBackend();
    RenderApplyBackend();
    if (oldBackend != RenderActiveBackend()) {
        portSettings.graphicsBackend = RenderActiveBackend();
        PortSettingsSave();
    }
    PsxEndPresentation();
    TimingLog();
#ifdef __EMSCRIPTEN__
    ShowPicture();
#endif
}

/* Native swap pacing belongs to the device. Web pacing is completed by
   ShowPicture for both game and interpolated pictures. */
void PortVideoBetweenFrames(void)
{
}

/* The hidden test window never has the focus: it counts as focused unless its script says otherwise. */
static int scriptedFocus = 1;

int PortWindowFocused(void)
{
    if (portConfig.hidden) {
        return scriptedFocus;
    }
    return window && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
}

int PortFocusPause(void)
{
    return !portSettings.noFocusPause && !PortWindowFocused();
}

int PortSurround(void)
{
    return portSettings.surround != SURROUND_OFF || PortTracing();
}

void PortAutoSaveAtExit(void); /* (game/src/portsave.c) */

void PortQuit(void)
{
    SDL_Event event;

    if (portConfig.secondPlayer) {
        exit(0); /* the second player's game ends alone (its thread: platform/second/) */
    }
    SDL_zero(event);
    event.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&event); /* (the next PortPumpEvents closes the game) */
}

int PortPumpEvents(void)
{
    SDL_Event event;

    PortInputScript(PsxFieldCount());
    if (PortLinkRole() == LINK_SLAVE) {
        /* the second player's game: the window and its events are the first's */
        return !PortLinkQuitRequested();
    }
    PortUpdatesPoll();
    {
        static int headphones = -1;
        int now = portSettings.surround == SURROUND_HEADPHONES && !PortTracing();

        if (now != headphones) {
            headphones = now;
            PsxAudioSetSurround(now); /* (the setting can change in the debug console) */
        }
    }
#ifdef PORT_DUAL_SCREEN
    TouchPoll();
    touchTapAge++;
#endif
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT) {
            PortAutoSaveAtExit(); /* what changed since the last save (game/src/portsave.c) */
            return 0;
        }
        /* Alt+Enter and F11 switch between window and full screen */
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
            (event.key.scancode == SDL_SCANCODE_F11 ||
             (event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT)))) {
            SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
            continue;
        }
#if !defined(__EMSCRIPTEN__) && !defined(PORT_MOBILE)
        /* the next start is full screen or not as the window is now (F11, Alt+Enter or the title bar's button) */
        if ((event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) &&
            portSettings.fullscreen != (event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN)) {
            portSettings.fullscreen = event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
            PortSettingsSave();
        }
#endif
        if (DebugUiEvent(&event)) {
            continue; /* the debug console's (the ~ key) */
        }
        if (TouchEvent(&event)) {
            continue; /* the touch controls' */
        }
        if (portConfig.hidden && (event.type == SDL_EVENT_WINDOW_FOCUS_LOST || event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)) {
            scriptedFocus = event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        }
        PsxInputEvent(&event);
    }
    TouchUpdate();
    return 1;
}

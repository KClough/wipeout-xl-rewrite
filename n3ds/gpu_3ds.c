/* WipEout XL rewrite, Nintendo 3DS: the PlayStation's GPU (platform/psx/gpu.h) on the 3DS's GPU (citro3d).

   What the game does with video memory decides the design (measured with the software renderer, 2026-12-14): it
   draws its pictures into two buffers (320x240 at 0,0 and 0,256) and never reads back or textures from what it drew
   there; textures, palettes and the rare loading-screen pictures are written by the CPU (LoadImage), and fills
   clear areas.

   - Each picture buffer is a render target the size and orientation of the top screen; the console's 320 columns go
     in the middle of its 400. Presenting a buffer is citro3d's display transfer of its target to the screen.
   - Textures are the console's pages decoded through their palettes on the CPU into 256x256 RGBA5551 textures (the
     texture window baked in), cached by page, palette, depth, window and variant, dropped when the CPU writes video
     memory under them. Texel alpha: 0 for the transparent 0x0000. A semi-transparent textured primitive is drawn in
     two passes, its opaque texels (variant 1) and then its semi-transparent ones (variant 2) with the blend.
   - Fills write psxVram too (the CPU's copy, which textures come from) and clear the target where they cover it.
     Pictures the CPU writes into a buffer go to the target through a staging texture.
   - The frame's draws are recorded and replayed at the present inside one citro3d frame (as the WipEout 1 port does;
     stereo is a second replay with each vertex shifted by its depth, and the replay can move to another core).
   - A race's HUD (libgpu.c's psxHudLayer) goes to the bottom screen: each buffer has a 320x240 target for it beside
     its picture, cleared when the buffer is drawn into, shown with the buffer (sdmc:/3ds/wipeoutxl/hudtop keeps it
     on the top screen).
   - Quality (sdmc:/3ds/wipeoutxl/gfx.txt, "<aa> <bilinear>", changed by tapping the bottom screen's upper half:
     left third toggles bilinear, middle perspective, right cycles aa): aa 1 = none, 2 = targets twice as tall in landscape (480 rows, RGBA8) averaged down
     by the display transfer, 4 = 2x2 (RGB565, for video memory); bilinear filters the 3D scene's textures (not the HUD
     or 1:1 sprites), with transparent texels given a neighbour's colour and coordinates on texel centres.
   - Anything else (a drawing area that is not a buffer) is drawn by the software renderer into psxVram (gpu_soft.h),
     as is everything when sdmc:/3ds/wipeoutxl/softgpu exists (to compare). */
#include <citro3d.h>

/* the software renderer, its gpu.h functions under other names */
#define GpuInit SoftInit
#define GpuVramChanged SoftVramChanged
#define GpuSetDrawArea SoftSetDrawArea
#define GpuTriangles SoftTriangles
#define GpuLine SoftLine
#define GpuClearArea SoftClearArea
#define GpuFill SoftFill
#define GpuReadBack SoftReadBack
#define GpuWriteFramebuffer SoftWriteFramebuffer
#define GpuMoveFramebuffer SoftMoveFramebuffer
#define GpuInterpolating SoftInterpolating
#define GpuDisplayShake SoftDisplayShake
#define GpuPresent SoftPresent
#include "gpu_soft.h"
#undef GpuInit
#undef GpuVramChanged
#undef GpuSetDrawArea
#undef GpuTriangles
#undef GpuLine
#undef GpuClearArea
#undef GpuFill
#undef GpuReadBack
#undef GpuWriteFramebuffer
#undef GpuMoveFramebuffer
#undef GpuInterpolating
#undef GpuDisplayShake
#undef GpuPresent

#include "gpu_shbin.h"

#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

/* Quality (gfx.txt): anti-aliasing 1, 2 or 4, and bilinear filtering of the scene */
static int aaMode = 2, aaWanted = 2, aaX = 1, aaY = 2;   /* aaX landscape columns, aaY rows, per screen pixel */
static int bilinear = 1;
static int perspective = 1;        /* textures in perspective (the GTE's precise vertices on: their depths) */
static u32 TopTransferFlags(void)
{
    return GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
           GX_TRANSFER_IN_FORMAT(aaMode == 4 ? GX_TRANSFER_FMT_RGB565 : GX_TRANSFER_FMT_RGBA8) |
           GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
           GX_TRANSFER_SCALING(aaMode == 4 ? GX_TRANSFER_SCALE_XY : aaMode == 2 ? GX_TRANSFER_SCALE_X : GX_TRANSFER_SCALE_NO);
}

#define VERTS_MAX (3 * 24000)   /* a frame's */
#define CMDS_MAX 8192
/* cached texture blocks by size (16 << class). Those up to 128 share atlases, a few big textures per size: draws one
   after another with different blocks of a size are one draw (most draws were one primitive each, and the render
   thread could not keep up in the tunnels). */
#define CLASSES 5
static int classCount[CLASSES] = {1024, 1024, 512, 96, 32};
#define BLOCKS_MAX (1024 + 1024 + 512 + 96 + 32)
#define HASH_SIZE 2048
#define STAGING_MAX 4
#define BUFFERS_MAX 4
#define LEFT ((SCREEN_W - 320) / 2)

typedef struct {
    float x, y, z;
    float w;                      /* perspective: the depth (1: none, affine) */
    float s, t;
    uint8_t r, g, b, a;
} HwVertex;

typedef struct {
    uint64_t key;      /* 0: free */
    uint32_t used;     /* the last frame that drew with it */
    int16_t next;      /* the hash chain */
    uint8_t cls;
    uint16_t x0, y0;   /* its square in its texture: the first column, and the first row stored (rows from the bottom) */
    C3D_Tex *tex;      /* its texture: an atlas shared with others of its size, or own (256: repeats past the page) */
    C3D_Tex own;
} Block;

enum { KIND_FLAT, KIND_TEXTURED, KIND_RAW, KIND_UPLOAD };

/* a draw of the frame being recorded: vertices [first, first + count); buffer from BUFFERS_MAX on: that buffer's HUD
   (the bottom screen's target, HUD + BUFFERS_MAX) */
#define HUD(buffer) ((buffer) + BUFFERS_MAX)
#define HUD_BACKGROUND 0x000042FF   /* (RGBA) the menus' and loading screens' dark blue, 0,0,66 */
typedef struct {
    uint8_t buffer, kind, semi;   /* semi: -1 (255) opaque, 0-3 the console's modes */
    uint8_t twoPass;              /* textured semi: opaque texels then the blended ones */
    uint8_t filter;               /* bilinear */
    C3D_Tex *tex, *tex2;          /* (twoPass: tex the opaque texels', tex2 the semi-transparent ones') */
    int16_t sx0, sy0, sx1, sy1;   /* scissor, screen pixels (landscape) */
    uint32_t first, count;
} Cmd;

typedef struct {
    int x, y, w, h;               /* the area of video memory */
    C3D_RenderTarget *target[2];  /* left eye, right eye (made and used on the render thread) */
    int cleared[2];
    C3D_RenderTarget *hud;        /* the race HUD drawn with this picture, for the bottom screen (render thread) */
} Buffer;

static int soft;                  /* everything in software */
static DVLB_s *shaderDvlb;
static shaderProgram_s shader;
static int uProjection;
static C3D_AttrInfo attrInfo;
static C3D_Mtx projection, projectionBottom;
static int hudBottom;             /* the race HUD on the bottom screen */
extern int psxHudLayer;           /* (libgpu.c) a race HUD packet is being drawn */
static int putHud;                /* Put: a HUD vertex (bottom screen: no margin, no depth) */
extern int psxHudPacket;          /* (libgpu.c) any HUD packet */
extern int psxHudUpscaled;        /* (libgpu.c) the bottom screen's weapon: drawn at 3x its texels */
extern int psxHudKeptTop;         /* (libgpu.c) the speedometer: in widescreen, moved to the bottom-right corner */
static float putShift;            /* Put: columns added (the speedometer's move) */
static int recordFilter;          /* NewCmd: the draw is filtered */
/* Frames in flight: the one being recorded, the one the render thread replays, the one the GPU draws. */
#define SLOTS 3
static HwVertex *vbos[SLOTS];
static Cmd cmdStore[SLOTS][CMDS_MAX];
static int slot;                  /* being recorded */
static HwVertex *vbo;             /* ... its vertices */
static Cmd *cmds;                 /* ... and draws */
static uint32_t vertsLen;
static int cmdsLen;

/* what the render thread is handed */
typedef struct {
    const Cmd *cmds;
    int cmdsLen;
    HwVertex *vbo;
    int buffers;                  /* buffers in use (their targets are made on the render thread) */
    int shown;
    float eye;                    /* stereo: pixels of shift at factor 1 (0: 2D) */
    uint32_t bottom;              /* the bottom screen's background (RGBA) */
} Frame;
static uint32_t bottomWanted;     /* N3dsBottomColour's for the frame being built (0: HUD_BACKGROUND) */
static int titleSeen;             /* until the title screen, the bottom screen stays black */
static Frame posted;
double n3dsTimeWaitRender;        /* seconds the main thread waited for the render thread (the profile) */
static Thread renderThread;
static LightEvent renderWork, renderDone;
static volatile int renderBusy, renderQuit;
u64 n3dsRenderTicks[4];   /* the render thread: waiting for the GPU, setup, the draws, frame end (the profile) */
double n3dsTimeRender;            /* seconds the render thread spent (the profile) */

/* Stereo: a vertex's factor is 1 - STEREO_PLANE / depth (0 at the screen's plane, the HUD's); the slider gives up to
   STEREO_PIXELS of shift each side at factor 1. */
#define STEREO_PIXELS 10.0f
static float stereoPlane = 1000.0f;   /* (the ship's depth, about: it sits on the screen; /3ds/wipeoutxl/stereo_plane.txt overrides) */
extern int gtePrecision;
static Block blocks[BLOCKS_MAX];
#define ATLAS_MAX 8
static C3D_Tex atlases[ATLAS_MAX];
static int atlasesLen;
static int classFirst[CLASSES], classHand[CLASSES];
static int16_t hashHead[HASH_SIZE];
static C3D_Tex staging[STAGING_MAX];
static uint32_t stagingUsed[STAGING_MAX];
static Buffer buffers[BUFFERS_MAX];
static int buffersLen;
static uint32_t frame = 4;        /* pictures presented (from 4: a block's "used" 0 is long ago) */
static int lastShown = -1;

/* the drawing area: a buffer (and the clip within it), or -1 (software) */
static int areaBuffer = -1;
static int areaX0, areaY0, areaX1, areaY1;
static int areaRect[2][4], areaRectValid[2], areaRectRace;   /* GpuTriangles: the area's rectangle, 4:3 and wide */
static int hwInterpolating;

static inline uint16_t To5551(uint16_t c, int alpha)
{
    return (uint16_t)((c & 31) << 11 | ((c >> 5) & 31) << 6 | ((c >> 10) & 31) << 1 | (alpha ? 1 : 0));
}

/* Texture blocks ----------------------------------------------------------------------------------------------- */

/* A block: a square of a page's texels (size 16-256, from a 16-texel boundary), decoded through the palette, the texture
   window baked in. variant: 0 all texels but 0x0000, 1 those without the semi-transparency bit, 2 those with it. */
static uint64_t BlockKey(const GpuDrawState *s, int variant, int cls, int bu, int bv)
{
    uint64_t key = 1;
    key |= (uint64_t)(s->depth & 3) << 1;
    key |= (uint64_t)((s->pageX >> 6) & 15) << 3;
    key |= (uint64_t)((s->pageY >> 8) & 1) << 7;
    if (s->depth < 2) {
        key |= (uint64_t)((s->clutX >> 4) & 63) << 8;
        key |= (uint64_t)(s->clutY & 511) << 14;
    }
    key |= (uint64_t)(s->windowMaskX & 31) << 23 | (uint64_t)(s->windowMaskY & 31) << 28;
    key |= (uint64_t)(s->windowOffsetX & 31) << 33 | (uint64_t)(s->windowOffsetY & 31) << 38;
    key |= (uint64_t)variant << 43;
    key |= (uint64_t)cls << 45;
    key |= (uint64_t)((bu >> 4) & 15) << 48 | (uint64_t)((bv >> 4) & 15) << 52;
    return key;
}

static inline uint32_t HashOf(uint64_t key)
{
    key ^= key >> 31;
    key *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(key >> 40) & (HASH_SIZE - 1);
}

static void Unhash(int id)
{
    int16_t *link = &hashHead[HashOf(blocks[id].key)];
    while (*link >= 0) {
        if (*link == id) {
            *link = blocks[id].next;
            return;
        }
        link = &blocks[*link].next;
    }
}

static uint16_t lin[256 * 256];   /* the block decoded, untiled (bilinear's transparent texels, the upscaled weapon) */

/* a block decoded into lin, and into e's texture (none: lin only) */
static void Decode(Block *e, int size, const GpuDrawState *s, int variant, int bu, int bv)
{
    uint16_t *out = e ? e->tex->data : NULL;
    uint32_t tilesAcross = e ? (uint32_t)e->tex->width >> 3 : 0, x0 = e ? e->x0 : 0, y0 = e ? e->y0 : 0;
    unsigned mU = (unsigned)s->windowMaskX * 8, mV = (unsigned)s->windowMaskY * 8;
    unsigned oU = (unsigned)s->windowOffsetX * 8 & mU, oV = (unsigned)s->windowOffsetY * 8 & mV;
    const uint16_t *clut;
    {
        int cx = s->clutX & (VRAM_WIDTH - 1), n = s->depth == 0 ? 16 : 256;
        if (cx + n > VRAM_WIDTH) {
            cx = VRAM_WIDTH - n;
        }
        clut = &psxVram[s->clutY & (VRAM_HEIGHT - 1)][cx];
    }
    for (int y = 0; y < size; y++) {
        unsigned v = (unsigned)(bv + y) & 255, vv = (v & ~mV) | oV;
        const uint16_t *row = psxVram[(s->pageY + vv) & (VRAM_HEIGHT - 1)];
        uint32_t yb = (uint32_t)(size - 1 - y);   /* (rows from the bottom) */
        uint32_t ty = ((((y0 + yb) >> 3) * tilesAcross + (x0 >> 3)) << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
        uint16_t *linRow = &lin[y * size];
        for (int x = 0; x < size; x++) {
            unsigned u = (unsigned)(bu + x) & 255, uu = (u & ~mU) | oU;
            uint32_t m = (uint32_t)x & 7;
            uint32_t tx = (((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
            uint16_t c;
            if (s->depth == 0) {
                c = clut[(row[(s->pageX + (uu >> 2)) & (VRAM_WIDTH - 1)] >> ((uu & 3) * 4)) & 15];
            } else if (s->depth == 1) {
                c = clut[(row[(s->pageX + (uu >> 1)) & (VRAM_WIDTH - 1)] >> ((uu & 1) * 8)) & 255];
            } else {
                c = row[(s->pageX + uu) & (VRAM_WIDTH - 1)];
            }
            int a = c != 0 && (variant == 0 || (variant == 1 ? !(c & 0x8000) : (c & 0x8000)));
            linRow[x] = To5551(c, a);
            if (out) out[ty + tx] = linRow[x];
        }
    }
    if (!out) {
        return;
    }
    if (bilinear) {
        /* a transparent texel takes the colour of an opaque one beside it (filtering blends its colour into the
           edge: black fringes otherwise) */
        for (int y = 0; y < size; y++) {
            uint32_t yb = (uint32_t)(size - 1 - y);
            uint32_t ty = ((((y0 + yb) >> 3) * tilesAcross + (x0 >> 3)) << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
            const uint16_t *r = &lin[y * size];
            for (int x = 0; x < size; x++) {
                if (r[x] & 1) {
                    continue;
                }
                uint16_t n = 0;
                if (x > 0 && (r[x - 1] & 1)) n = r[x - 1];
                else if (x + 1 < size && (r[x + 1] & 1)) n = r[x + 1];
                else if (y > 0 && (r[x - size] & 1)) n = r[x - size];
                else if (y + 1 < size && (r[x + size] & 1)) n = r[x + size];
                if (n) {
                    uint32_t m = (uint32_t)x & 7;
                    uint32_t tx = (((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
                    out[ty + tx] = (uint16_t)(n & ~1);
                }
            }
        }
    }
    {
        /* (its rows of tiles across the texture) */
        uint32_t from = (((y0 >> 3) * tilesAcross + (x0 >> 3)) << 6) * 2;
        uint32_t to = ((((y0 + (uint32_t)size - 1) >> 3) * tilesAcross + ((x0 + (uint32_t)size - 1) >> 3) + 1) << 6) * 2;
        GSPGPU_FlushDataCache((uint8_t *)out + from, to - from);
    }
}

unsigned n3dsDecodes[CLASSES], n3dsChosen[CLASSES];   /* blocks decoded, and blocks drawn with, by size (the profile) */
static Block *BlockFor(const GpuDrawState *s, int variant, int cls, int bu, int bv)
{
    uint64_t key = BlockKey(s, variant, cls, bu, bv);
    /* the block of the last primitive (of this variant) again, most often: no hash walk (scattered reads) */
    static int lastId[3] = {-1, -1, -1};
    int last = lastId[variant];
    if (last >= 0 && blocks[last].key == key) {
        blocks[last].used = frame;
        return &blocks[last];
    }
    uint32_t h = HashOf(key);

    for (int id = hashHead[h]; id >= 0; id = blocks[id].next) {
        if (blocks[id].key == key) {
            blocks[id].used = frame;
            lastId[variant] = id;
            return &blocks[id];
        }
    }
    /* the class's next block not drawn with in the last two frames (round the class) */
    int first = classFirst[cls], n = classCount[cls], id = -1;
    for (int k = 0; k < n; k++) {
        int i = first + (classHand[cls] + k) % n;
        if (blocks[i].used + 3 <= frame) {
            id = i;
            classHand[cls] = (classHand[cls] + k + 1) % n;
            break;
        }
    }
    if (id < 0) {
        static int warned;
        if (!warned++) N3dsTrace("gpu: texture blocks of %d full", 16 << cls);
        return NULL;
    }
    Block *e = &blocks[id];
    if (e->key) {
        Unhash(id);
    }
    e->key = key;
    e->used = frame;
    e->next = hashHead[h];
    hashHead[h] = (int16_t)id;
    Decode(e, 16 << e->cls, s, variant, bu, bv);
    n3dsDecodes[cls]++;
    lastId[variant] = id;
    return e;
}

/* the CPU wrote video memory: blocks of pages and palettes under it are dropped (kept from reuse until the GPU is past
   them) */
/* whether the CPU's write to video memory touches a block's texels or palette */
static int KeyHit(uint64_t key, int x, int y, int w, int h)
{
    int depth = (int)(key >> 1) & 3;
    int px = (int)((key >> 3) & 15) << 6, py = (int)((key >> 7) & 1) << 8;
    int pw = depth == 0 ? 64 : depth == 1 ? 128 : 256, ph = 256;
    if (!((key >> 23) & 0xFFFFF)) {
        /* no texture window: only the block's own texels (an animated texture written each frame beside it on
           the page left the page's big blocks decoded again every picture) */
        int shift = 2 - depth, size = 16 << ((key >> 45) & 7);
        int bu = (int)((key >> 48) & 15) << 4, bv = (int)((key >> 52) & 15) << 4;
        px += bu >> shift;
        pw = size >> shift;
        py += bv;
        ph = size;
    }
    int hit = x < px + pw && x + w > px && y < py + ph && y + h > py;
    if (!hit && depth < 2) {
        int cx = (int)((key >> 8) & 63) << 4, cy = (int)((key >> 14) & 511);
        int cw = depth == 0 ? 16 : 256;
        hit = x < cx + cw && x + w > cx && y <= cy && y + h > cy;
    }
    return hit;
}

/* The bottom screen's weapon, drawn at three times its texels: its block upscaled with Scale3x (AdvMAME3x: edges
   and diagonals follow the art, every texel one of its own colours: no blur), once per texture, kept in a few
   256x256 textures (192 used) */
#define UP_MAX 8
static struct {
    uint64_t key;
    uint32_t used;
    C3D_Tex tex;
} ups[UP_MAX];
static uint16_t lin3[192 * 192];

static void Scale3x(const uint16_t *in, int size, uint16_t *out)
{
    int w3 = size * 3;
    for (int y = 0; y < size; y++) {
        int ym = y > 0 ? y - 1 : y, yp = y + 1 < size ? y + 1 : y;
        for (int x = 0; x < size; x++) {
            int xm = x > 0 ? x - 1 : x, xp = x + 1 < size ? x + 1 : x;
            uint16_t A = in[ym * size + xm], B = in[ym * size + x], C = in[ym * size + xp];
            uint16_t D = in[y * size + xm], E = in[y * size + x], F = in[y * size + xp];
            uint16_t G = in[yp * size + xm], H = in[yp * size + x], I = in[yp * size + xp];
            uint16_t e[9] = {E, E, E, E, E, E, E, E, E};
            if (B != H && D != F) {
                e[0] = D == B ? D : E;
                e[1] = (D == B && E != C) || (B == F && E != A) ? B : E;
                e[2] = B == F ? F : E;
                e[3] = (D == B && E != G) || (D == H && E != A) ? D : E;
                e[5] = (B == F && E != I) || (H == F && E != C) ? F : E;
                e[6] = D == H ? D : E;
                e[7] = (D == H && E != I) || (H == F && E != G) ? H : E;
                e[8] = H == F ? F : E;
            }
            uint16_t *o = &out[(y * 3) * w3 + x * 3];
            for (int j = 0; j < 3; j++) {
                o[j * w3 + 0] = e[j * 3 + 0];
                o[j * w3 + 1] = e[j * 3 + 1];
                o[j * w3 + 2] = e[j * 3 + 2];
            }
        }
    }
}

static C3D_Tex *UpscaledFor(const GpuDrawState *s, int cls, int bu, int bv)
{
    uint64_t key = BlockKey(s, 0, cls, bu, bv);
    int id = -1;

    for (int i = 0; i < UP_MAX; i++) {
        if (ups[i].key == key) {
            ups[i].used = frame;
            return &ups[i].tex;
        }
    }
    for (int i = 0; i < UP_MAX; i++) {
        if (ups[i].used + 3 <= frame && (id < 0 || ups[i].used < ups[id].used)) {
            id = i;
        }
    }
    if (id < 0) {
        return NULL;
    }
    if (!ups[id].tex.data) {
        if (!C3D_TexInit(&ups[id].tex, 256, 256, GPU_RGBA5551)) {
            return NULL;
        }
        C3D_TexSetFilter(&ups[id].tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&ups[id].tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }
    int size = 16 << cls, w3 = size * 3;
    Decode(NULL, size, s, 0, bu, bv);
    Scale3x(lin, size, lin3);
    uint16_t *out = ups[id].tex.data;
    for (int y = 0; y < w3; y++) {
        uint32_t yb = (uint32_t)(255 - y);   /* (rows from the bottom) */
        uint32_t ty = ((yb >> 3) * 32 << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
        for (int x = 0; x < w3; x++) {
            uint32_t m = (uint32_t)x & 7;
            uint32_t tx = (((uint32_t)x >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
            out[ty + tx] = lin3[y * w3 + x];
        }
    }
    C3D_TexFlush(&ups[id].tex);
    ups[id].key = key;
    ups[id].used = frame;
    return &ups[id].tex;
}

static void Invalidate(int x, int y, int w, int h)
{
    for (int i = 0; i < BLOCKS_MAX; i++) {
        Block *p = &blocks[i];
        if (p->key && KeyHit(p->key, x, y, w, h)) {
            Unhash(i);
            p->key = 0;   /* (p->used keeps it from reuse until the GPU is past it) */
        }
    }
    for (int i = 0; i < UP_MAX; i++) {
        if (ups[i].key && KeyHit(ups[i].key, x, y, w, h)) {
            ups[i].key = 0;
        }
    }
}

/* every block dropped (bilinear switched: the transparent texels' colours differ) */
static void InvalidateAll(void)
{
    for (int i = 0; i < BLOCKS_MAX; i++) {
        if (blocks[i].key) {
            Unhash(i);
            blocks[i].key = 0;
        }
    }
}

/* The block a primitive's texels are in, and its texture coordinates' origin and size */
static int BlockOf(const GpuVertex *v, int count, int *bu, int *bv)
{
    float u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v;
    for (int i = 1; i < count; i++) {
        u0 = v[i].u < u0 ? v[i].u : u0, u1 = v[i].u > u1 ? v[i].u : u1;
        v0 = v[i].v < v0 ? v[i].v : v0, v1 = v[i].v > v1 ? v[i].v : v1;
    }
    /* (floor, and ceiling less one, of coordinates that are never negative: no library calls) */
    int iu0 = u0 >= 0.0f ? (int)u0 : (int)floorf(u0), iv0 = v0 >= 0.0f ? (int)v0 : (int)floorf(v0);
    int iu1 = (int)u1, iv1 = (int)v1;
    iu1 -= u1 >= 0.0f && (float)iu1 == u1;
    iv1 -= v1 >= 0.0f && (float)iv1 == v1;
    if (u1 < 0.0f) iu1 = (int)ceilf(u1) - 1;
    if (v1 < 0.0f) iv1 = (int)ceilf(v1) - 1;
    if (iu1 < iu0) iu1 = iu0;
    if (iv1 < iv0) iv1 = iv0;
    if (iu0 >= 0 && iv0 >= 0 && iu1 < 256 && iv1 < 256) {
        /* the smallest size that holds it, from the 16-texel boundary at or before it (not aligned to its size: one
           across 128 took the whole page), moved back to stay inside the page */
        int span = (iu1 - (iu0 & ~15) > iv1 - (iv0 & ~15) ? iu1 - (iu0 & ~15) : iv1 - (iv0 & ~15)) + 1;
        for (int cls = 0; cls < CLASSES; cls++) {
            int size = 16 << cls;
            if (span <= size) {
                int au = iu0 & ~15, av = iv0 & ~15;
                *bu = au + size > 256 ? 256 - size : au;
                *bv = av + size > 256 ? 256 - size : av;
                n3dsChosen[cls]++;
                return cls;
            }
        }
    }
    n3dsChosen[CLASSES - 1]++;
    *bu = 0, *bv = 0;   /* (beyond the page: wraps, the whole page repeated) */
    return CLASSES - 1;
}

/* Buffers ------------------------------------------------------------------------------------------------------ */

/* the buffer the rectangle starts in */
static int BufferAt(int x, int y, int w, int h)
{
    (void)w;
    (void)h;
    for (int i = 0; i < buffersLen; i++) {
        Buffer *b = &buffers[i];
        if (x >= b->x && y >= b->y && x < b->x + b->w && y < b->y + b->h) {
            return i;
        }
    }
    return -1;
}

static int BufferNew(int x, int y, int w, int h)
{
    if (buffersLen == BUFFERS_MAX) {
        return -1;
    }
    Buffer *b = &buffers[buffersLen];
    b->x = x, b->y = y, b->w = w > 320 ? 320 : w, b->h = h > 240 ? 240 : h;
    b->target[0] = b->target[1] = NULL;
    b->hud = NULL;
    b->cleared[0] = b->cleared[1] = 0;
    N3dsTrace("gpu: buffer %d at %d,%d %dx%d", buffersLen, x, y, b->w, b->h);
    return buffersLen++;
}

/* Widescreen (gfx.txt's third number): the game draws its scene 40 columns wider each side (PortScreenMargin: it
   culls and projects for them), drawn across the top screen's whole 400 */
#define WIDE_MARGIN 40
static int wide;

int PortScreenMargin(void)
{
    return wide && !soft ? WIDE_MARGIN : 0;
}

static int ScreenRect(int buffer, int x, int y, int w, int h, int r[4]);
extern int PsxRaceFrame(void);

/* ScreenRect, a rectangle across the whole buffer reaching over the sides too with widescreen (the scene's drawing
   area, its clears) */
static int ScreenRectWide(int buffer, int x, int y, int w, int h, int r[4])
{
    if (!ScreenRect(buffer, x, y, w, h, r)) {
        return 0;
    }
    extern int PsxRaceFrame(void);
    if (wide && PsxRaceFrame() && r[0] == LEFT && r[2] == LEFT + buffers[buffer].w && buffers[buffer].w == 320) {
        r[0] = LEFT - WIDE_MARGIN;
        r[2] = LEFT + 320 + WIDE_MARGIN;
    }
    return 1;
}

/* the overlap of a rectangle of video memory with a buffer, in screen pixels; 0 if none */
static int ScreenRect(int buffer, int x, int y, int w, int h, int r[4])
{
    const Buffer *b = &buffers[buffer];
    int x0 = x > b->x ? x : b->x, y0 = y > b->y ? y : b->y;
    int x1 = x + w < b->x + b->w ? x + w : b->x + b->w, y1 = y + h < b->y + b->h ? y + h : b->y + b->h;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }
    r[0] = LEFT + x0 - b->x, r[1] = y0 - b->y, r[2] = LEFT + x1 - b->x, r[3] = y1 - b->y;
    return 1;
}

/* Recording ---------------------------------------------------------------------------------------------------- */

static Cmd *NewCmd(int buffer, int kind, int semi, const int scissor[4], uint32_t verts)
{
    if (cmdsLen == CMDS_MAX || vertsLen + verts > VERTS_MAX) {
        static int warned;
        if (!warned++) N3dsTrace("gpu: frame full (%d draws, %lu vertices)", cmdsLen, (unsigned long)vertsLen);
        return NULL;
    }
    Cmd *c = &cmds[cmdsLen];
    /* a draw like the last one, straight after it, joins it */
    if (cmdsLen > 0) {
        Cmd *l = &cmds[cmdsLen - 1];
        if (l->buffer == buffer && l->kind == kind && l->semi == (uint8_t)semi && l->first + l->count == vertsLen &&
            l->sx0 == scissor[0] && l->sy0 == scissor[1] && l->sx1 == scissor[2] && l->sy1 == scissor[3] &&
            l->filter == recordFilter && kind != KIND_UPLOAD) {
            return l;   /* (the caller checks the textures) */
        }
    }
    memset(c, 0, sizeof(*c));
    c->buffer = (uint8_t)buffer, c->kind = (uint8_t)kind, c->semi = (uint8_t)semi;
    c->sx0 = (int16_t)scissor[0], c->sy0 = (int16_t)scissor[1], c->sx1 = (int16_t)scissor[2], c->sy1 = (int16_t)scissor[3];
    c->filter = (uint8_t)recordFilter;
    c->first = vertsLen;
    cmdsLen++;
    return c;
}

static Cmd *Begin(int buffer, int kind, int semi, int twoPass, C3D_Tex *tex, C3D_Tex *tex2, const int scissor[4],
                  uint32_t verts)
{
    Cmd *c = NewCmd(buffer, kind, semi, scissor, verts);
    if (!c) {
        return NULL;
    }
    if (c->count && (c->tex != tex || c->tex2 != tex2 || c->twoPass != twoPass)) {
        /* (same kind, other texture: a draw of its own) */
        if (cmdsLen == CMDS_MAX) {
            return NULL;
        }
        Cmd *n = &cmds[cmdsLen++];
        *n = *c;
        n->first = vertsLen;
        n->count = 0;
        c = n;
    }
    c->tex = tex, c->tex2 = tex2, c->twoPass = (uint8_t)twoPass;
    return c;
}

static inline void Put(const Buffer *b, const GpuVertex *v, float s, float t)
{
    HwVertex *o = &vbo[vertsLen++];
    o->x = (float)(putHud ? 0 : LEFT) + putShift + v->x - (float)b->x;
    o->y = v->y - (float)b->y;
    if (putHud) {
        o->z = 0.0f;
    } else if (v->w > 0.0f) {
        float f = 1.0f - stereoPlane / v->w;
        o->z = f < 0.0f ? 0.0f : f;   /* (nothing in front of the screen: the ship and what is nearer on it) */
    } else {
        o->z = 0.0f;   /* no depth (the HUD, pictures, fills): on the screen's plane */
    }
    o->w = perspective && !putHud && v->w > 0.0f ? v->w * (1.0f / 256.0f) : 1.0f;
    o->s = s, o->t = t;
    o->r = v->r, o->g = v->g, o->b = v->b, o->a = 255;
}

static void ClearRect(int buffer, const int rect[4], uint8_t r, uint8_t g, uint8_t bl);

static void ClearBuffer(int buffer, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t bl)
{
    int rect[4];
    if (!ScreenRectWide(buffer, x, y, w, h, rect)) {
        return;
    }
    ClearRect(buffer, rect, r, g, bl);
}

/* a rectangle of a buffer's target (screen pixels) filled */
static void ClearRect(int buffer, const int rect[4], uint8_t r, uint8_t g, uint8_t bl)
{
    Cmd *c = Begin(buffer, KIND_FLAT, 255, 0, NULL, NULL, rect, 6);
    if (!c) {
        return;
    }
    const Buffer *b = &buffers[buffer];
    GpuVertex q[4];
    float xs[2] = {(float)(rect[0] - LEFT + b->x), (float)(rect[2] - LEFT + b->x)};
    float ys[2] = {(float)(rect[1] + b->y), (float)(rect[3] + b->y)};
    memset(q, 0, sizeof(q));
    for (int i = 0; i < 4; i++) {
        q[i].x = xs[i & 1], q[i].y = ys[i >> 1];
        q[i].r = r, q[i].g = g, q[i].b = bl;
    }
    Put(b, &q[0], 0, 0), Put(b, &q[1], 0, 0), Put(b, &q[2], 0, 0);
    Put(b, &q[1], 0, 0), Put(b, &q[3], 0, 0), Put(b, &q[2], 0, 0);
    c->count += 6;
}

/* pixels the CPU wrote into a buffer's area of video memory, to its target */
static void Upload(int buffer, int x, int y, int w, int h)
{
    int rect[4];
    if (!ScreenRect(buffer, x, y, w, h, rect)) {
        return;
    }
    const Buffer *b = &buffers[buffer];
    int x0 = rect[0] - LEFT + b->x, y0 = rect[1] + b->y, rw = rect[2] - rect[0], rh = rect[3] - rect[1];
    int slot = -1;
    for (int i = 0; i < STAGING_MAX; i++) {
        if (stagingUsed[i] + 3 <= frame) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        static int warned;
        if (!warned++) N3dsTrace("gpu: out of staging textures");
        return;
    }
    stagingUsed[slot] = frame;
    /* 512x256: rows from the bottom, 64 tiles across */
    uint16_t *out = staging[slot].data;
    for (int j = 0; j < rh; j++) {
        uint32_t yb = 255 - (uint32_t)j;
        uint32_t ty = ((yb >> 3) * 64 << 6) | ((yb & 1) << 1) | ((yb & 2) << 2) | ((yb & 4) << 3);
        const uint16_t *row = psxVram[(y0 + j) & (VRAM_HEIGHT - 1)];
        for (int i = 0; i < rw; i++) {
            uint32_t m = (uint32_t)i & 7;
            uint32_t tx = (((uint32_t)i >> 3) << 6) | (m & 1) | ((m & 2) << 1) | ((m & 4) << 2);
            out[ty + tx] = To5551(row[(x0 + i) & (VRAM_WIDTH - 1)], 1);
        }
    }
    C3D_TexFlush(&staging[slot]);
    Cmd *c = Begin(buffer, KIND_UPLOAD, 255, 0, &staging[slot], NULL, rect, 6);
    if (!c) {
        return;
    }
    GpuVertex q[4];
    memset(q, 0, sizeof(q));
    float ss[2] = {0.0f, (float)rw / 512.0f}, ts[2] = {0.0f, (float)rh / 256.0f};
    for (int i = 0; i < 4; i++) {
        q[i].x = (float)(x0 + (i & 1) * rw), q[i].y = (float)(y0 + (i >> 1) * rh);
        q[i].r = q[i].g = q[i].b = 128;
    }
    Put(b, &q[0], ss[0], ts[0]), Put(b, &q[1], ss[1], ts[0]), Put(b, &q[2], ss[0], ts[1]);
    Put(b, &q[1], ss[1], ts[0]), Put(b, &q[3], ss[1], ts[1]), Put(b, &q[2], ss[0], ts[1]);
    c->count += 6;
}

/* Replay ------------------------------------------------------------------------------------------------------- */

static void Scissor(const Cmd *c)
{
    /* a target is the screen's framebuffer: 240 wide, 400 high (the bottom's 320), landscape x down it from the top
       and y across it from the right */
    if (c->buffer >= BUFFERS_MAX) {
        C3D_SetScissor(GPU_SCISSOR_NORMAL, 240 - c->sy1, 320 - c->sx1, 240 - c->sy0, 320 - c->sx0);
    } else {
        C3D_SetScissor(GPU_SCISSOR_NORMAL, (240 - c->sy1) * aaY, (400 - c->sx1) * aaX, (240 - c->sy0) * aaY,
                       (400 - c->sx0) * aaX);
    }
}

static void HwBlend(int semi)
{
    switch (semi) {
    case 0: /* B/2 + F/2 */
        C3D_BlendingColor(0x80808080);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA, GPU_ONE_MINUS_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
        break;
    case 1: /* B + F */
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
        break;
    case 2: /* B - F */
        C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
        break;
    case 3: /* B + F/4 */
        C3D_BlendingColor(0x40404040);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA, GPU_ONE, GPU_ONE, GPU_ZERO);
        break;
    default:
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        break;
    }
}

static void TexEnvFor(int kind)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if (kind == KIND_FLAT) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else if (kind == KIND_TEXTURED) {
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);   /* (colour 128 is 1.0) */
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    } else {
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    }
}

static int uEye;

/* The GPU state of the draw being replayed. citro3d sends a state again whenever it is set, even to the same value, and
   a texture bound again also clears the GPU's texture cache: a draw sends only what changed from the draw before.
   (Each eye starts afresh.) */
static struct {
    C3D_Tex *tex;
    int filter, alpha, blend;
    int16_t sx0, sy0, sx1, sy1;
    uint8_t hud;
} replayState;
unsigned n3dsDraws, n3dsTexBinds;   /* (the profile) */

static void ReplayReset(void)
{
    replayState.tex = NULL;
    replayState.filter = replayState.alpha = replayState.blend = -100;
    replayState.sx0 = -1;
    replayState.hud = 2;
}

static void ReplayTex(C3D_Tex *tex, int filter)
{
    if (tex != replayState.tex || filter != replayState.filter) {
        GPU_TEXTURE_FILTER_PARAM f = filter ? GPU_LINEAR : GPU_NEAREST;
        C3D_TexSetFilter(tex, f, f);
        C3D_TexBind(0, tex);
        replayState.tex = tex;
        replayState.filter = filter;
        n3dsTexBinds++;
    }
}

/* alpha: -1 off, else the reference of a greater-than test */
static void ReplayAlpha(int alpha)
{
    if (alpha != replayState.alpha) {
        if (alpha < 0) {
            C3D_AlphaTest(false, GPU_ALWAYS, 0);
        } else {
            C3D_AlphaTest(true, GPU_GREATER, alpha);
        }
        replayState.alpha = alpha;
    }
}

static void ReplayBlend(int semi)
{
    if (semi != replayState.blend) {
        HwBlend(semi);
        replayState.blend = semi;
    }
}

static void ReplayScissor(const Cmd *c)
{
    uint8_t hud = c->buffer >= BUFFERS_MAX;
    if (c->sx0 != replayState.sx0 || c->sy0 != replayState.sy0 || c->sx1 != replayState.sx1 ||
        c->sy1 != replayState.sy1 || hud != replayState.hud) {
        Scissor(c);
        replayState.sx0 = c->sx0, replayState.sy0 = c->sy0, replayState.sx1 = c->sx1, replayState.sy1 = c->sy1;
        replayState.hud = hud;
    }
}

/* One frame's draws into one eye's targets (on the render thread) */
static void ReplayEye(const Frame *f, int eye)
{
    int target = -1, kind = -1;
    C3D_FVec shift = FVec4_New(eye ? f->eye : -f->eye, 0.0f, 0.0f, 0.0f);

    ReplayReset();
    for (int i = 0; i < f->cmdsLen; i++) {
        const Cmd *c = &f->cmds[i];
        if (!c->count) {
            continue;
        }
        if (c->buffer >= BUFFERS_MAX && eye) {
            continue;   /* (the bottom screen has one picture) */
        }
        if (c->buffer != target) {
            target = c->buffer;
            if (target >= BUFFERS_MAX) {
                C3D_FrameDrawOn(buffers[target - BUFFERS_MAX].hud);
                C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uProjection, &projectionBottom);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, uEye, 0.0f, 0.0f, 0.0f, 0.0f);
            } else {
                C3D_FrameDrawOn(buffers[target].target[eye]);
                C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uProjection, &projection);
                C3D_FVUnifSet(GPU_VERTEX_SHADER, uEye, shift.x, shift.y, shift.z, shift.w);
            }
        }
        if (c->kind != kind) {
            kind = c->kind;
            TexEnvFor(kind);
        }
        ReplayScissor(c);
        n3dsDraws++;
        if (c->kind == KIND_FLAT) {
            ReplayAlpha(-1);
            ReplayBlend(c->semi == 255 ? -1 : c->semi);
            C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
        } else if (c->kind == KIND_UPLOAD) {
            if (c->tex != replayState.tex || replayState.filter != -1) {
                C3D_TexBind(0, c->tex);   /* (with the filter it was made with) */
                replayState.tex = c->tex;
                replayState.filter = -1;
                n3dsTexBinds++;
            }
            ReplayAlpha(-1);
            ReplayBlend(-1);
            C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
        } else if (c->twoPass) {
            ReplayAlpha(c->filter ? 0x7F : 0);
            if (c->tex) {
                ReplayTex(c->tex, c->filter);
                ReplayBlend(-1);
                C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
            }
            if (c->tex2) {
                ReplayTex(c->tex2, c->filter);
                ReplayBlend(c->semi);
                C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
            }
        } else {
            ReplayTex(c->tex, c->filter);
            ReplayAlpha(c->filter ? 0x7F : 0);
            ReplayBlend(-1);
            C3D_DrawArrays(GPU_TRIANGLES, (int)c->first, (int)c->count);
        }
    }
}

/* A recorded frame drawn and shown (on the render thread, or the main one on an old 3DS) */
static void Render(const Frame *f)
{
    u64 t0 = svcGetSystemTick();
    int stereo = f->eye != 0.0f;

    C3D_FrameBegin(0);   /* (waits for the GPU to finish the last frame, not for the display: the game paces itself) */
    u64 t1 = svcGetSystemTick();
    n3dsRenderTicks[0] += t1 - t0;
    if (aaWanted != aaMode) {
        /* anti-aliasing switched: the pictures' targets made again at the new size (the GPU is past the old ones) */
        for (int i = 0; i < BUFFERS_MAX; i++) {
            for (int e = 0; e < 2; e++) {
                if (buffers[i].target[e]) {
                    C3D_RenderTargetDelete(buffers[i].target[e]);
                    buffers[i].target[e] = NULL;
                }
                buffers[i].cleared[e] = 0;
            }
        }
        aaMode = aaWanted;
        aaX = aaMode == 4 ? 2 : 1;
        aaY = aaMode == 1 ? 1 : 2;
    }
    for (int i = 0; i < f->buffers; i++) {
        for (int e = 0; e < 2; e++) {
            if (!buffers[i].target[e]) {
                buffers[i].target[e] = C3D_RenderTargetCreate(240 * aaY, 400 * aaX,
                                                              aaMode == 4 ? GPU_RB_RGB565 : GPU_RB_RGBA8, -1);
                if (!buffers[i].target[e]) {
                    N3dsTrace("gpu: no video memory for a %dx%d target", 240 * aaY, 400 * aaX);
                }
            }
        }
        if (hudBottom && !buffers[i].hud) {
            buffers[i].hud = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, -1);
        }
    }
    C3D_BindProgram(&shader);
    C3D_SetAttrInfo(&attrInfo);
    C3D_BufInfo *buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, f->vbo, sizeof(HwVertex), 3, 0x210);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    for (int i = 0; i < f->buffers; i++) {
        for (int e = 0; e < 2; e++) {
            if (!buffers[i].cleared[e] && buffers[i].target[e]) {
                C3D_RenderTargetClear(buffers[i].target[e], C3D_CLEAR_ALL, aaMode == 4 ? 0 : 0x000000FF, 0);
                buffers[i].cleared[e] = 1;
            }
        }
    }
    if (hudBottom) {
        /* a buffer drawn into has a new picture: its HUD starts afresh (none outside races) */
        unsigned drawn = 0;
        for (int i = 0; i < f->cmdsLen; i++) {
            drawn |= 1u << (f->cmds[i].buffer % BUFFERS_MAX);
        }
        for (int i = 0; i < f->buffers; i++) {
            if ((drawn >> i) & 1) {
                C3D_RenderTargetClear(buffers[i].hud, C3D_CLEAR_ALL, f->bottom, 0);
            }
        }
    }
    u64 t2 = svcGetSystemTick();
    ReplayEye(f, 0);
    if (stereo) {
        ReplayEye(f, 1);
    }
    u64 t3 = svcGetSystemTick();
    n3dsRenderTicks[1] += t2 - t1;
    n3dsRenderTicks[2] += t3 - t2;
    gfxSet3D(stereo);
    C3D_RenderTargetSetOutput(buffers[f->shown].target[0], GFX_TOP, GFX_LEFT, TopTransferFlags());
    C3D_FrameDrawOn(buffers[f->shown].target[0]);   /* (marks it for the transfer even when nothing was drawn on it) */
    if (stereo) {
        C3D_RenderTargetSetOutput(buffers[f->shown].target[1], GFX_TOP, GFX_RIGHT, TopTransferFlags());
        C3D_FrameDrawOn(buffers[f->shown].target[1]);
    }
    if (hudBottom) {
        C3D_RenderTargetSetOutput(buffers[f->shown].hud, GFX_BOTTOM, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
        C3D_FrameDrawOn(buffers[f->shown].hud);
    }
    C3D_FrameEnd(0);
    u64 t4 = svcGetSystemTick();
    n3dsRenderTicks[3] += t4 - t3;
    n3dsTimeRender += (double)(t4 - t0) / SYSCLOCK_ARM11;
}

static void RenderMain(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&renderWork);
        if (renderQuit) {
            break;
        }
        Render(&posted);
        renderBusy = 0;
        LightEvent_Signal(&renderDone);
    }
}

/* The recorded frame handed over, and the next slot to record into */
static void Submit(int shown, float eye)
{
    GSPGPU_FlushDataCache(vbo, sizeof(HwVertex) * vertsLen);
    if (renderThread) {
        double w0 = Now();
        while (renderBusy) {
            LightEvent_Wait(&renderDone);   /* (the frame before this one) */
        }
        n3dsTimeWaitRender += Now() - w0;
    }
    posted.cmds = cmds;
    posted.cmdsLen = cmdsLen;
    posted.vbo = vbo;
    posted.buffers = buffersLen;
    posted.shown = shown;
    posted.eye = eye;
    posted.bottom = !titleSeen ? 0x000000FF : bottomWanted ? bottomWanted : HUD_BACKGROUND;
    bottomWanted = 0;
    if (renderThread) {
        renderBusy = 1;
        LightEvent_Signal(&renderWork);
    } else {
        Render(&posted);
    }
    slot = (slot + 1) % SLOTS;
    vbo = vbos[slot];
    cmds = cmdStore[slot];
    cmdsLen = 0;
    vertsLen = 0;
}

/* test runs: the frames handed over drawn and shown (both eyes' framebuffers of one picture) */
void N3dsGpuSettle(void)
{
    if (soft) {
        return;
    }
    while (renderBusy) {
        LightEvent_Wait(&renderDone);
    }
    gspWaitForVBlank();
    gspWaitForVBlank();
}

static int fopen_exists(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f) fclose(f);
    return f != NULL;
}

/* a primitive drawn at its texels' size (a sprite, a 2D picture): not filtered */
static int OneToOne(const GpuVertex *v)
{
    float sa = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
    float ta = (v[1].u - v[0].u) * (v[2].v - v[0].v) - (v[2].u - v[0].u) * (v[1].v - v[0].v);
    if (sa < 0.0f) sa = -sa;
    if (ta < 0.0f) ta = -ta;
    return sa > 0.0f && ta > sa * 0.8f && ta < sa * 1.25f;
}

static void SaveGfx(void)
{
    FILE *g = fopen("sdmc:/3ds/wipeoutxl/gfx.txt", "w");
    if (g) {
        fprintf(g, "%d %d %d %d\n", aaWanted, bilinear, wide, perspective);
        fclose(g);
    }
    N3dsTrace("gpu: aa %d, bilinear %d, perspective %d", aaWanted, bilinear, perspective);
}

/* the race HUD is on the bottom screen (hud.c: its music panel) */
int N3dsHudBottom(void)
{
    return hudBottom;
}

/* the bottom screen's background for the screen being built, when not HUD_BACKGROUND: black under the title, the
   loading screens' blue under them (main.c, progress.c, menus.c call it each frame) */
void N3dsBottomColour(unsigned int rgba)
{
    bottomWanted = rgba;
}

/* the title screen is up (main.c): from now on the bottom screen takes its colours */
void N3dsTitleSeen(void)
{
    titleSeen = 1;
}

/* a new touch of the bottom screen since the last call, and where (hud.c's music panel) */
int N3dsTouchTap(int *x, int *y)
{
    extern int n3dsTestTouch(int *x, int *y);
    static int was;
    int tx, ty, test = n3dsTestTouch(&tx, &ty);
    int now = test || (hidKeysHeld() & KEY_TOUCH) != 0, tap = now && !was;
    was = now;
    if (tap && test) {
        *x = tx, *y = ty;
    } else if (tap) {
        touchPosition tp;
        hidTouchRead(&tp);
        *x = tp.px, *y = tp.py;
    }
    return tap;
}

/* gpu.h -------------------------------------------------------------------------------------------------------- */

int GpuInit(void)
{
    static int done;
    FILE *f;

    if (done) {
        return 1;   /* (ResetGraph calls it again) */
    }
    done = 1;
    f = fopen("sdmc:/3ds/wipeoutxl/softgpu", "r");
    SoftInit();
    if (f) {
        fclose(f);
        soft = 1;
        N3dsTrace("gpu: software");
        return 1;
    }
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 8);
    shaderDvlb = DVLB_ParseFile((u32 *)gpu_shbin, gpu_shbin_size);
    shaderProgramInit(&shader);
    shaderProgramSetVsh(&shader, &shaderDvlb->DVLE[0]);
    uProjection = shaderInstanceGetUniformLocation(shader.vertexShader, "projection");
    uEye = shaderInstanceGetUniformLocation(shader.vertexShader, "eye");
    AttrInfo_Init(&attrInfo);
    AttrInfo_AddLoader(&attrInfo, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&attrInfo, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(&attrInfo, 2, GPU_UNSIGNED_BYTE, 4);
    Mtx_OrthoTilt(&projection, 0.0f, 400.0f, 240.0f, 0.0f, -1.0f, 1.0f, true);
    Mtx_OrthoTilt(&projectionBottom, 0.0f, 320.0f, 240.0f, 0.0f, -1.0f, 1.0f, true);
    hudBottom = !fopen_exists("sdmc:/3ds/wipeoutxl/hudtop");
    {
        FILE *g = fopen("sdmc:/3ds/wipeoutxl/gfx.txt", "r");
        int aa, bi, wi, pe;
        if (g) {
            int n = fscanf(g, "%d %d %d %d", &aa, &bi, &wi, &pe);
            if (n >= 2) {
                aaWanted = aa == 1 || aa == 4 ? aa : 2;
                bilinear = bi != 0;
            }
            if (n >= 3) {
                wide = wi != 0;
            }
            if (n >= 4) {
                perspective = pe != 0;
            }
            fclose(g);
        }
        aaMode = aaWanted;
        aaX = aaMode == 4 ? 2 : 1;
        aaY = aaMode == 1 ? 1 : 2;
        N3dsTrace("gpu: aa %d, bilinear %d, wide %d, perspective %d", aaMode, bilinear, wide, perspective);
    }
    if (hudBottom) {
        /* the bottom screen is the GPU's from now on: the text console (main_3ds.c) writes elsewhere, and the screen
           takes the top's format (RGB565 showed rotated on hardware there) */
        static PrintConsole quiet;
        static u16 quietPixels[320 * 240];
        PrintConsole *was = consoleSelect(&quiet);
        quiet = *was;
        quiet.frameBuffer = quietPixels;
        gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
        gfxSetDoubleBuffering(GFX_BOTTOM, true);
    }
    for (int i = 0; i < SLOTS; i++) {
        vbos[i] = linearAlloc(sizeof(HwVertex) * VERTS_MAX);
    }
    slot = 0;
    vbo = vbos[0];
    cmds = cmdStore[0];
    memset(hashHead, 0xFF, sizeof(hashHead));
    for (int cls = 0, id = 0; cls < CLASSES; cls++) {
        int size = 16 << cls, wanted = classCount[cls];
        classFirst[cls] = id;
        classCount[cls] = 0;   /* (not const after all) */
        if (cls == CLASSES - 1) {
            for (int k = 0; k < wanted; k++, id++) {
                Block *e = &blocks[id];
                e->cls = (uint8_t)cls;
                e->next = -1;
                e->x0 = e->y0 = 0;
                e->tex = &e->own;
                if (!C3D_TexInit(&e->own, size, size, GPU_RGBA5551)) {
                    N3dsTrace("gpu: out of memory for texture blocks of %d", size);
                    break;
                }
                C3D_TexSetFilter(&e->own, GPU_NEAREST, GPU_NEAREST);
                C3D_TexSetWrap(&e->own, GPU_REPEAT, GPU_REPEAT);
                classCount[cls]++;
            }
            continue;
        }
        /* atlases 1024 wide, as tall as the blocks left need (up to 1024) */
        while (classCount[cls] < wanted && atlasesLen < ATLAS_MAX) {
            int across = 1024 / size, rows = (wanted - classCount[cls] + across - 1) / across, h = 8;
            if (rows > 1024 / size) rows = 1024 / size;
            while (h < rows * size) h <<= 1;
            C3D_Tex *a = &atlases[atlasesLen];
            if (!C3D_TexInit(a, 1024, (u16)h, GPU_RGBA5551)) {
                N3dsTrace("gpu: out of memory for texture blocks of %d", size);
                break;
            }
            atlasesLen++;
            C3D_TexSetFilter(a, GPU_NEAREST, GPU_NEAREST);
            C3D_TexSetWrap(a, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            for (int k = 0; k < across * (h / size) && classCount[cls] < wanted; k++, id++) {
                Block *e = &blocks[id];
                e->cls = (uint8_t)cls;
                e->next = -1;
                e->tex = a;
                e->x0 = (uint16_t)(k % across * size);
                e->y0 = (uint16_t)(k / across * size);
                classCount[cls]++;
            }
        }
    }
    for (int i = 0; i < STAGING_MAX; i++) {
        C3D_TexInit(&staging[i], 512, 256, GPU_RGBA5551);
        C3D_TexSetFilter(&staging[i], GPU_NEAREST, GPU_NEAREST);
    }
    {
        /* the render thread: on the New 3DS's third core (beside the sound's, which has priority over it) */
        bool isNew = false;
        s32 priority = 0x30;
        APT_CheckNew3DS(&isNew);
        svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
        LightEvent_Init(&renderWork, RESET_ONESHOT);
        LightEvent_Init(&renderDone, RESET_ONESHOT);
        if (isNew && !fopen_exists("sdmc:/3ds/wipeoutxl/onecore")) {
            renderThread = threadCreate(RenderMain, NULL, 64 * 1024, priority, 2, false);
        }
        N3dsTrace("gpu: render thread %p", (void *)renderThread);
    }
    {
        FILE *plane = fopen("sdmc:/3ds/wipeoutxl/stereo_plane.txt", "r");   /* (tuning) */
        if (plane) {
            if (fscanf(plane, "%f", &stereoPlane) != 1) stereoPlane = 1000.0f;
            fclose(plane);
        }
    }
    N3dsTrace("gpu: citro3d, %lu bytes of linear memory left", (unsigned long)linearSpaceFree());
    return 1;
}

void GpuVramChanged(int x, int y, int w, int h)
{
    SoftVramChanged(x, y, w, h);
    if (!soft) {
        Invalidate(x, y, w, h);
    }
}

void GpuSetDrawArea(int x, int y, int w, int h, int offsetX, int offsetY)
{
    SoftSetDrawArea(x, y, w, h, offsetX, offsetY);
    if (soft) {
        return;
    }
    areaBuffer = BufferAt(x, y, w, h);
    if (areaBuffer < 0 && w >= 256 && h >= 200) {
        areaBuffer = BufferNew(x, y, w, h);
    }
    areaX0 = x, areaY0 = y, areaX1 = x + w, areaY1 = y + h;
    areaRectValid[0] = areaRectValid[1] = 0;
}

void GpuTriangles(const GpuDrawState *s, const GpuVertex *v, int count)
{
    if (soft || areaBuffer < 0) {
        SoftTriangles(s, v, count);
        if (!soft) {
            Invalidate(areaX0, areaY0, areaX1 - areaX0, areaY1 - areaY0);
        }
        return;
    }
    if (hwInterpolating || (s->textured && s->depth == 3)) {
        return;
    }
    /* (the profile times one call in 16: two system calls each cost much of what is measured) */
    static unsigned rasterCalls;
    int timed = (++rasterCalls & 15) == 0;
    double t0 = timed ? Now() : 0.0;
    int rect[4];
    {
        /* the drawing area's rectangle, worked out once per area (and per race or not, for widescreen) */
        int which = !(hudBottom && psxHudLayer), race = PsxRaceFrame();
        if (race != areaRectRace) {
            areaRectValid[0] = areaRectValid[1] = 0;
            areaRectRace = race;
        }
        if (!areaRectValid[which]) {
            if (!(which ? ScreenRectWide : ScreenRect)(areaBuffer, areaX0, areaY0, areaX1 - areaX0, areaY1 - areaY0,
                                                       areaRect[which])) {
                areaRect[which][0] = areaRect[which][2] = 0;   /* (none) */
            }
            areaRectValid[which] = 1;
        }
        if (areaRect[which][0] >= areaRect[which][2]) {
            return;
        }
        memcpy(rect, areaRect[which], sizeof(rect));
    }
    int semi = s->semi < 0 ? 255 : s->semi == 4 ? 0 : s->semi;
    int kind = !s->textured ? KIND_FLAT : s->raw ? KIND_RAW : KIND_TEXTURED;
    Block *blk[2] = {NULL, NULL};
    int twoPass = 0;
    int bu = 0, bv = 0, size = 256, cls = 0;
    if (s->textured) {
        cls = BlockOf(v, count, &bu, &bv);
        size = 16 << cls;
        if (semi != 255) {
            twoPass = 1;
            blk[0] = BlockFor(s, 1, cls, bu, bv);
            blk[1] = BlockFor(s, 2, cls, bu, bv);
        } else {
            blk[0] = BlockFor(s, 0, cls, bu, bv);
        }
        if (!blk[0] && !blk[1]) {
            return;
        }
    }
    C3D_Tex *up = NULL;
    if (psxHudUpscaled && hudBottom && s->textured && !twoPass && cls <= 2) {
        /* the bottom screen's weapon: its texels upscaled three times, drawn one to one */
        up = UpscaledFor(s, cls, bu, bv);
    }
    float centre = 0.0f;
    recordFilter = bilinear && s->textured && !psxHudPacket && count >= 3 && !OneToOne(v);
    if (recordFilter) {
        centre = 0.5f;   /* (the corners' coordinates on texel centres: no texels beyond them blended in) */
    }
    int layer = areaBuffer;
    if (psxHudKeptTop == 1 && PortScreenMargin()) {
        putShift = (float)WIDE_MARGIN;   /* (the speedometer: the wide picture's corner, as the console's) */
    }
    if (hudBottom && psxHudLayer) {
        /* a race HUD packet: the bottom screen's, the console's 320 columns across it */
        layer = HUD(areaBuffer);
        rect[0] -= LEFT, rect[2] -= LEFT;
        putHud = 1;
    }
    const Buffer *b = &buffers[areaBuffer];
    GpuVertex wideV[3];
    if (!s->textured && layer == areaBuffer && !psxHudKeptTop && count == 3 && PortScreenMargin() && PsxRaceFrame()) {
        /* widescreen: an untextured triangle across the console's whole width (a flash of the picture, a fill) goes
           across the sides too */
        float lo = (float)b->x, hi = (float)(b->x + 320);
        int edge = 1, atLo = 0, atHi = 0;
        for (int k = 0; k < 3; k++) {
            edge &= v[k].x == lo || v[k].x == hi;
            atLo |= v[k].x == lo, atHi |= v[k].x == hi;
        }
        if (edge && atLo && atHi) {
            for (int k = 0; k < 3; k++) {
                wideV[k] = v[k];
                wideV[k].x += v[k].x == lo ? -(float)WIDE_MARGIN : (float)WIDE_MARGIN;
            }
            v = wideV;
        }
    }
    /* Two-pass (semi-transparent texels): the opaque texels' draw, then the others', each a draw of its own (their
       blocks are in different places), the polygon whole before the next as on the console */
    for (int pass = 0; pass < (twoPass ? 2 : 1); pass++) {
        const Block *k = blk[pass];
        C3D_Tex *tex = k ? k->tex : NULL;
        if (twoPass && !tex) {
            continue;
        }
        /* texture coordinates: s across, t down from the texture's first row (stored last); a block in an atlas is
           kept inside its square (lo, hi: no neighbour's texels sampled or blended at its edges) */
        float sScale = 1.0f / (float)size, tScale = sScale, sOff = 0.0f, tOff = 0.0f, lo = -1e9f, hi = 1e9f;
        if (up) {
            tex = up;
            sScale = tScale = 3.0f / 256.0f;
        } else if (k && tex != &k->own) {
            sScale = 1.0f / (float)tex->width;
            tScale = 1.0f / (float)tex->height;
            sOff = (float)k->x0 * sScale;
            tOff = (float)(tex->height - k->y0 - size) * tScale;
            lo = centre > 0.0f ? centre : 1.0f / 256.0f;
            hi = (float)size - (centre > 0.0f ? centre : 1.0f / 64.0f);
        }
        Cmd *c = Begin(layer, kind, s->textured && !twoPass ? 255 : semi, twoPass, pass == 0 ? tex : NULL,
                       pass == 1 ? tex : NULL, rect, (uint32_t)count);
        if (!c) {
            break;
        }
        for (int i = 0; i + 3 <= count; i += 3) {
            for (int j = 0; j < 3; j++) {
                float x = v[i + j].u - (float)bu + centre, y = v[i + j].v - (float)bv + centre;
                x = x < lo ? lo : x > hi ? hi : x;
                y = y < lo ? lo : y > hi ? hi : y;
                Put(b, &v[i + j], sOff + x * sScale, tOff + y * tScale);
            }
            c->count += 3;
        }
    }
    putHud = 0;
    putShift = 0.0f;
    recordFilter = 0;
    if (timed) {
        n3dsTimeGpu += (Now() - t0) * 16.0;
    }
}

void GpuLine(const GpuDrawState *state, const GpuVertex *a, const GpuVertex *b)
{
    GpuVertex q[4];
    float dx = b->x - a->x, dy = b->y - a->y;
    float length = sqrtf(dx * dx + dy * dy);
    float nx, ny;

    if (length < 0.001f) {
        dx = 1.0f;
        dy = 0.0f;
        length = 1.0f;
    }
    nx = -dy / length * 0.5f;
    ny = dx / length * 0.5f;
    q[0] = *a;
    q[1] = *a;
    q[2] = *b;
    q[3] = *b;
    q[0].x += nx + 0.5f; q[0].y += ny + 0.5f;
    q[1].x -= nx - 0.5f; q[1].y -= ny - 0.5f;
    q[2].x += nx + 0.5f; q[2].y += ny + 0.5f;
    q[3].x -= nx - 0.5f; q[3].y -= ny - 0.5f;
    GpuTriangles(state, q, 3);
    GpuTriangles(state, q + 1, 3);
}

void GpuClearArea(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    int buffer = soft ? -1 : BufferAt(x, y, 1, 1);
    if (buffer < 0) {
        SoftClearArea(x, y, w, h, r, g, b);
        if (!soft) {
            Invalidate(x, y, w, h);
        }
        return;
    }
    ClearBuffer(buffer, x, y, w, h, r, g, b);
}

void GpuFill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    SoftFill(x, y, w, h, r, g, b);   /* (video memory too: what is filled may be read or textured from) */
    if (soft) {
        return;
    }
    Invalidate(x, y, w, h);
    for (int i = 0; i < buffersLen; i++) {
        ClearBuffer(i, x, y, w, h, r, g, b);
    }
}

void GpuReadBack(int x, int y, int w, int h)
{
    if (!soft) {
        for (int i = 0; i < buffersLen; i++) {
            int rect[4];
            static int warned;
            if (ScreenRect(i, x, y, w, h, rect) && warned++ < 8) {
                N3dsTrace("gpu: read back %d,%d %dx%d from buffer %d (what the GPU drew there is not in psxVram)",
                          x, y, w, h, i);
            }
        }
    }
}

void GpuWriteFramebuffer(int x, int y, int w, int h)
{
    if (soft) {
        return;
    }
    for (int i = 0; i < buffersLen; i++) {
        Upload(i, x, y, w, h);
    }
}

void GpuMoveFramebuffer(int x, int y, int w, int h, int toX, int toY)
{
    (void)x;
    (void)y;
    GpuWriteFramebuffer(toX, toY, w, h);   /* (libgpu has moved it in psxVram) */
}

void GpuInterpolating(int on)
{
    SoftInterpolating(on);
    hwInterpolating = on;
}

void GpuDisplayShake(int x, int y)
{
    SoftDisplayShake(x, y);   /* (the GPU's picture does not shake) */
}

void GpuPresent(int x, int y, int w, int h)
{
    if (soft) {
        SoftPresent(x, y, w, h);
        return;
    }
    if (hwInterpolating) {
        return;
    }
    if (w <= 0 || h <= 0 || x < 0 || y < 0) {
        N3dsAfterPresent();
        return;
    }
    int shown = BufferAt(x, y, w > 320 ? 320 : w, h > 240 ? 240 : h);
    if (shown < 0) {
        /* a picture the CPU put in video memory (no drawing area there yet): a buffer for it */
        shown = BufferNew(x, y, w, h);
        if (shown < 0) {
            N3dsAfterPresent();
            return;
        }
        Upload(shown, x, y, w, h);
    }
    /* stereo: the slider's shift, and the GTE's precise vertices (their depths) for the frames after this one */
    float slider = osGet3DSliderState();
    {
        static int tested = -1;
        static float testSlider;
        if (tested < 0) {
            FILE *f = fopen("sdmc:/3ds/wipeoutxl/test/slider.txt", "r");   /* (test runs: Azahar's slider) */
            tested = f && fscanf(f, "%f", &testSlider) == 1;
            if (f) fclose(f);
        }
        if (tested) slider = testSlider;
    }
    {
        /* a tap on the bottom screen's upper half (the music panel has the lower right): left bilinear on/off, right the
           next anti-aliasing */
        static int touching;
        int now = (hidKeysHeld() & KEY_TOUCH) != 0;
        touchPosition tp;
        if (now) {
            hidTouchRead(&tp);
        }
        if (now && !touching && tp.py < 120) {
            if (tp.px < 107) {
                bilinear = !bilinear;
                InvalidateAll();
            } else if (tp.px < 213) {
                perspective = !perspective;
            } else {
                aaWanted = aaWanted == 1 ? 2 : aaWanted == 2 ? 4 : 1;
            }
            SaveGfx();
        }
        touching = now;
    }
    float eye = slider > 0.0f ? slider * STEREO_PIXELS : 0.0f;
    static float lastEye;
    gtePrecision = eye != 0.0f || perspective;
    if (wide && cmdsLen) {
        /* widescreen outside races (menus, loading): the 4:3 picture, the sides black. A menu's panels that slide
           out to the edges (the track selection's) drew over them in a race-wide frame before, and the menus never
           clear there: what they left stayed. */
        extern int PsxRaceFrame(void);
        if (!PsxRaceFrame()) {
            unsigned drawn = 0;
            for (int i = 0; i < cmdsLen; i++) {
                if (cmds[i].buffer < BUFFERS_MAX) {
                    drawn |= 1u << cmds[i].buffer;
                }
            }
            for (int i = 0; i < buffersLen; i++) {
                if ((drawn >> i) & 1) {
                    int left[4] = {LEFT - WIDE_MARGIN, 0, LEFT, 240}, right[4] = {LEFT + 320, 0, LEFT + 320 + WIDE_MARGIN, 240};
                    ClearRect(i, left, 0, 0, 0);
                    ClearRect(i, right, 0, 0, 0);
                }
            }
        }
    }
    if (cmdsLen || shown != lastShown || eye != lastEye) {
        double t0 = Now();
        Submit(shown, eye);
        n3dsTimePresent += Now() - t0;
        n3dsCopies++;
        lastShown = shown;
        lastEye = eye;
        frame++;
    }
    N3dsAfterPresent();
}

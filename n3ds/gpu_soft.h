/* WipEout XL rewrite, Nintendo 3DS: the PlayStation's GPU (platform/psx/gpu.h) in software.

   The primitives are drawn straight into psxVram, the console's video memory, as the console's GPU draws them:
   palettes and texture pages read from it, the four semi-transparency modes, the texture window, the drawing
   area's clip, affine texturing (the console's; the GTE's w is not used). So there is one copy of video memory and
   nothing to read back or upload: GpuReadBack, GpuWriteFramebuffer and GpuVramChanged have nothing to do.
   GpuPresent copies the shown rectangle to the top screen, the console's 320 columns in the middle of its 400.

   (A citro3d version, attic/gpu_citro3d.c, drew into a render target the size of video memory; reading it back
   for the game and for the screen did not work in Azahar, so it could not be tested.) */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "psx/gpu.h"

#pragma GCC optimize("O3")

#define SCREEN_W 400
#define SCREEN_H 240

void N3dsAfterPresent(void);   /* the test harness (test_3ds.c) */
void N3dsTrace(const char *fmt, ...);

static int clipX0, clipY0, clipX1 = 320, clipY1 = 240;   /* the drawing area, inclusive-exclusive */
static int interpolating;
static int shakeX, shakeY;
/* The game draws a picture every other field (30 a second, as the console) and shows each twice: the second showing
   needs no copy to the screen. Changes to the shown rectangle since the last copy, and the rectangle and shake: */
static int shownX = -1, shownY, shownW, shownH, shownShakeX, shownShakeY, shownDirty = 1;
static inline void Touched(int x0, int y0, int x1, int y1)
{
    if (x0 < shownX + shownW && x1 > shownX && y0 < shownY + shownH && y1 > shownY) {
        shownDirty = 1;
    }
}
unsigned n3dsCopies;   /* pictures copied to the screen (test harness) */
double n3dsTimeGpu, n3dsTimePresent;   /* test harness: seconds spent drawing and presenting */
static inline double Now(void) { return (double)svcGetSystemTick() / SYSCLOCK_ARM11; }

/* Pixels ------------------------------------------------------------------------------------------------------ */

static inline uint16_t Blend(uint16_t back, uint16_t front, int mode)
{
    int br = back & 31, bg = (back >> 5) & 31, bb = (back >> 10) & 31;
    int fr = front & 31, fg = (front >> 5) & 31, fb = (front >> 10) & 31;
    int r, g, b;

    switch (mode) {
    case 1: r = br + fr; g = bg + fg; b = bb + fb; break;
    case 2: r = br - fr; g = bg - fg; b = bb - fb; break;
    case 3: r = br + (fr >> 2); g = bg + (fg >> 2); b = bb + (fb >> 2); break;
    default: r = (br + fr) >> 1; g = (bg + fg) >> 1; b = (bb + fb) >> 1; break;
    }
    r = r < 0 ? 0 : r > 31 ? 31 : r;
    g = g < 0 ? 0 : g > 31 ? 31 : g;
    b = b < 0 ? 0 : b > 31 ? 31 : b;
    return (uint16_t)(r | (g << 5) | (b << 10) | (front & 0x8000));
}

/* Triangles ---------------------------------------------------------------------------------------------------- */

typedef struct Tex Tex;
typedef void (*SpanFn)(const Tex *t, uint16_t *out, int n, int32_t r, int32_t g, int32_t b, int32_t u, int32_t v,
                       int32_t dr, int32_t dg, int32_t db, int32_t du, int32_t dv);
struct Tex {
    int textured, raw, semi, depth;
    int pageX, pageY;
    unsigned maskU, maskV, offU, offV;   /* texture window, in texels */
    const uint16_t *clut;
    SpanFn span;
};

/* texel (5 bits) x vertex colour (128 = 1.0), clamped: modulate[colour][texel] */
static uint8_t modulate[256][32];

static inline int Clamp255(int32_t c)
{
    c >>= 16;
    return c < 0 ? 0 : c > 255 ? 255 : c;
}

/* One span, its kind fixed at compile time: TEX textured, RAW without colour, SEMI semi-transparent, GOUR colour
   varies, WIN texture window, DEPTH 0 (4-bit), 1 (8-bit), 2 (15-bit). */
static inline __attribute__((always_inline)) void SpanImpl(
    const Tex *t, uint16_t *out, int n, int32_t r, int32_t g, int32_t b, int32_t u, int32_t v, int32_t dr,
    int32_t dg, int32_t db, int32_t du, int32_t dv, const int TEX, const int RAW, const int SEMI, const int GOUR,
    const int WIN, const int DEPTH)
{
    const uint8_t *mr = modulate[Clamp255(r)], *mg = modulate[Clamp255(g)], *mb = modulate[Clamp255(b)];
    uint16_t flat = (uint16_t)((Clamp255(r) >> 3) | (Clamp255(g) >> 3) << 5 | (Clamp255(b) >> 3) << 10);

    for (; n > 0; n--, out++) {
        uint16_t pixel;
        if (TEX) {
            unsigned uu = (unsigned)(u >> 16), vv = (unsigned)(v >> 16);
            uint16_t c;
            if (WIN) {
                uu = (uu & ~t->maskU) | (t->offU & t->maskU);
                vv = (vv & ~t->maskV) | (t->offV & t->maskV);
            }
            uu &= 255;
            vv &= 255;
            {
                const uint16_t *row = psxVram[(t->pageY + vv) & (VRAM_HEIGHT - 1)];
                if (DEPTH == 0) {
                    uint16_t w = row[(t->pageX + (uu >> 2)) & (VRAM_WIDTH - 1)];
                    c = t->clut[(w >> ((uu & 3) * 4)) & 15];
                } else if (DEPTH == 1) {
                    uint16_t w = row[(t->pageX + (uu >> 1)) & (VRAM_WIDTH - 1)];
                    c = t->clut[(w >> ((uu & 1) * 8)) & 255];
                } else {
                    c = row[(t->pageX + uu) & (VRAM_WIDTH - 1)];
                }
            }
            if (c == 0) {
                goto next;
            }
            if (RAW) {
                pixel = c;
            } else {
                if (GOUR) {
                    mr = modulate[Clamp255(r)];
                    mg = modulate[Clamp255(g)];
                    mb = modulate[Clamp255(b)];
                }
                pixel = (uint16_t)(mr[c & 31] | mg[(c >> 5) & 31] << 5 | mb[(c >> 10) & 31] << 10 | (c & 0x8000));
            }
            if (SEMI && (c & 0x8000)) {
                pixel = Blend(*out, pixel, t->semi);
            }
        } else {
            pixel = GOUR ? (uint16_t)((Clamp255(r) >> 3) | (Clamp255(g) >> 3) << 5 | (Clamp255(b) >> 3) << 10) : flat;
            if (SEMI) {
                pixel = Blend(*out, pixel, t->semi);
            }
        }
        *out = pixel;
    next:
        if (TEX) {
            u += du;
            v += dv;
        }
        if (GOUR) {
            r += dr;
            g += dg;
            b += db;
        }
    }
}

#define SPAN_FN(TEX, RAW, SEMI, GOUR, WIN, DEPTH) \
    static void Span_##TEX##RAW##SEMI##GOUR##WIN##DEPTH(const Tex *t, uint16_t *out, int n, int32_t r, int32_t g, \
        int32_t b, int32_t u, int32_t v, int32_t dr, int32_t dg, int32_t db, int32_t du, int32_t dv) \
    { SpanImpl(t, out, n, r, g, b, u, v, dr, dg, db, du, dv, TEX, RAW, SEMI, GOUR, WIN, DEPTH); }
#define SPAN_DEPTHS(RAW, SEMI, GOUR, WIN) \
    SPAN_FN(1, RAW, SEMI, GOUR, WIN, 0) SPAN_FN(1, RAW, SEMI, GOUR, WIN, 1) SPAN_FN(1, RAW, SEMI, GOUR, WIN, 2)
#define SPAN_WINS(RAW, SEMI, GOUR) SPAN_DEPTHS(RAW, SEMI, GOUR, 0) SPAN_DEPTHS(RAW, SEMI, GOUR, 1)
#define SPAN_GOURS(RAW, SEMI) SPAN_WINS(RAW, SEMI, 0) SPAN_WINS(RAW, SEMI, 1)
#define SPAN_SEMIS(RAW) SPAN_GOURS(RAW, 0) SPAN_GOURS(RAW, 1)
SPAN_SEMIS(0)
SPAN_SEMIS(1)
SPAN_FN(0, 0, 0, 0, 0, 0)
SPAN_FN(0, 0, 0, 1, 0, 0)
SPAN_FN(0, 0, 1, 0, 0, 0)
SPAN_FN(0, 0, 1, 1, 0, 0)

#define SPAN_ROW(RAW, SEMI, GOUR, WIN) \
    {Span_1##RAW##SEMI##GOUR##WIN##0, Span_1##RAW##SEMI##GOUR##WIN##1, Span_1##RAW##SEMI##GOUR##WIN##2}
/* [raw][semi][gour][win][depth] */
static const SpanFn texturedSpans[2][2][2][2][3] = {
    {{{SPAN_ROW(0, 0, 0, 0), SPAN_ROW(0, 0, 0, 1)}, {SPAN_ROW(0, 0, 1, 0), SPAN_ROW(0, 0, 1, 1)}},
     {{SPAN_ROW(0, 1, 0, 0), SPAN_ROW(0, 1, 0, 1)}, {SPAN_ROW(0, 1, 1, 0), SPAN_ROW(0, 1, 1, 1)}}},
    {{{SPAN_ROW(1, 0, 0, 0), SPAN_ROW(1, 0, 0, 1)}, {SPAN_ROW(1, 0, 1, 0), SPAN_ROW(1, 0, 1, 1)}},
     {{SPAN_ROW(1, 1, 0, 0), SPAN_ROW(1, 1, 0, 1)}, {SPAN_ROW(1, 1, 1, 0), SPAN_ROW(1, 1, 1, 1)}}},
};
/* [semi][gour] */
static const SpanFn flatSpans[2][2] = {{Span_000000, Span_000100}, {Span_001000, Span_001100}};

typedef struct { float x, y, r, g, b, u, v; } V;

static void Triangle(Tex *t, const GpuVertex *in)
{
    V p[3];
    for (int i = 0; i < 3; i++) {
        p[i] = (V){in[i].x, in[i].y, in[i].r, in[i].g, in[i].b, in[i].u, in[i].v};
    }
    if (p[1].y < p[0].y) { V s = p[0]; p[0] = p[1]; p[1] = s; }
    if (p[2].y < p[1].y) { V s = p[1]; p[1] = p[2]; p[2] = s; }
    if (p[1].y < p[0].y) { V s = p[0]; p[0] = p[1]; p[1] = s; }

    float area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y);
    if (fabsf(area) < 1e-4f || p[2].y - p[0].y > 1024.0f || p[2].y - p[0].y <= 0.0f) {
        return;
    }
    {
        int gour = in[0].r != in[1].r || in[0].g != in[1].g || in[0].b != in[1].b || in[0].r != in[2].r ||
                   in[0].g != in[2].g || in[0].b != in[2].b;
        int semi = t->semi >= 0;
        if (t->textured) {
            int win = t->maskU || t->maskV;
            int depth = t->depth > 2 ? 2 : t->depth;
            t->span = texturedSpans[t->raw ? 1 : 0][semi][gour && !t->raw][win][depth];
        } else {
            t->span = flatSpans[semi][gour];
        }
    }
    float inv = 1.0f / area;
#define GRAD(a) \
    float a##dx = ((p[1].a - p[0].a) * (p[2].y - p[0].y) - (p[2].a - p[0].a) * (p[1].y - p[0].y)) * inv; \
    float a##dy = ((p[2].a - p[0].a) * (p[1].x - p[0].x) - (p[1].a - p[0].a) * (p[2].x - p[0].x)) * inv;
    GRAD(r) GRAD(g) GRAD(b) GRAD(u) GRAD(v)
#undef GRAD
    int32_t dr = (int32_t)(rdx * 65536.0f), dg = (int32_t)(gdx * 65536.0f), db = (int32_t)(bdx * 65536.0f);
    int32_t du = (int32_t)(udx * 65536.0f), dv = (int32_t)(vdx * 65536.0f);

    int y0 = (int)ceilf(p[0].y - 0.5f), y1 = (int)ceilf(p[1].y - 0.5f), y2 = (int)ceilf(p[2].y - 0.5f);
    float longSlope = (p[2].x - p[0].x) / (p[2].y - p[0].y);
    float topSlope = p[1].y > p[0].y ? (p[1].x - p[0].x) / (p[1].y - p[0].y) : 0.0f;
    float bottomSlope = p[2].y > p[1].y ? (p[2].x - p[1].x) / (p[2].y - p[1].y) : 0.0f;
    int yStart = y0 < clipY0 ? clipY0 : y0, yEnd = y2 > clipY1 ? clipY1 : y2;

    for (int y = yStart; y < yEnd; y++) {
        float fy = y + 0.5f;
        float xl = p[0].x + longSlope * (fy - p[0].y);
        float xs = y < y1 ? p[0].x + topSlope * (fy - p[0].y) : p[1].x + bottomSlope * (fy - p[1].y);
        float a = xl < xs ? xl : xs, b = xl < xs ? xs : xl;
        int x0 = (int)ceilf(a - 0.5f), x1 = (int)ceilf(b - 0.5f);
        if (x0 < clipX0) x0 = clipX0;
        if (x1 > clipX1) x1 = clipX1;
        if (x0 >= x1) {
            continue;
        }
        float fx = x0 + 0.5f - p[0].x, dy = fy - p[0].y;
#define AT(a) (int32_t)((p[0].a + a##dx * fx + a##dy * dy) * 65536.0f)
        t->span(t, &psxVram[y][x0], x1 - x0, AT(r), AT(g), AT(b), AT(u), AT(v), dr, dg, db, du, dv);
#undef AT
    }
}

/* gpu.h ---------------------------------------------------------------------------------------------------------- */

int GpuInit(void)
{
    for (int c = 0; c < 256; c++) {
        for (int x = 0; x < 32; x++) {
            int m = (x * c) >> 7;
            modulate[c][x] = (uint8_t)(m > 31 ? 31 : m);
        }
    }
    gfxSetDoubleBuffering(GFX_TOP, true);
    return 1;
}

int GpuScale(void) { return 1; }
int GpuMaxScale(void) { return 1; }
int GpuWindowScale(void) { return 1; }

void GpuVramChanged(int x, int y, int w, int h) { Touched(x, y, x + w, y + h); }
void GpuVramHighChanged(void) {}
void GpuSetGlyphMemory(const uint32_t *rgba) { (void)rgba; }
void GpuSetPortPage(int page, const uint32_t *rgba) { (void)page; (void)rgba; }

void GpuSetDrawArea(int x, int y, int w, int h, int offsetX, int offsetY)
{
    (void)offsetX;
    (void)offsetY;
    clipX0 = x < 0 ? 0 : x;
    clipY0 = y < 0 ? 0 : y;
    clipX1 = x + w > VRAM_WIDTH ? VRAM_WIDTH : x + w;
    clipY1 = y + h > VRAM_HEIGHT ? VRAM_HEIGHT : y + h;
}

void GpuTriangles(const GpuDrawState *s, const GpuVertex *v, int count)
{
    Tex t;

    if (interpolating || clipX0 >= clipX1 || clipY0 >= clipY1) {
        return;
    }
    if (s->textured && s->depth == 3) {
        return;   /* the port's glyph page: not on the 3DS */
    }
    t.textured = s->textured;
    t.raw = s->raw;
    t.semi = s->semi == 4 ? 0 : s->semi;
    t.depth = s->depth;
    t.pageX = s->pageX;
    t.pageY = s->pageY;
    t.maskU = (unsigned)s->windowMaskX * 8;
    t.maskV = (unsigned)s->windowMaskY * 8;
    t.offU = (unsigned)s->windowOffsetX * 8;
    t.offV = (unsigned)s->windowOffsetY * 8;
    {
        int cx = s->clutX & (VRAM_WIDTH - 1);
        int n = s->depth == 0 ? 16 : 256;
        if (cx + n > VRAM_WIDTH) {
            cx = VRAM_WIDTH - n;
        }
        t.clut = &psxVram[s->clutY & (VRAM_HEIGHT - 1)][cx];
    }
    Touched(clipX0, clipY0, clipX1, clipY1);
    double t0 = Now();
    for (int i = 0; i + 3 <= count; i += 3) {
        Triangle(&t, v + i);
    }
    n3dsTimeGpu += Now() - t0;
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
    uint16_t pixel = (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));

    Touched(x, y, x + w, y + h);

    for (int j = 0; j < h; j++) {
        uint16_t *row = psxVram[(y + j) & (VRAM_HEIGHT - 1)];
        for (int i = 0; i < w; i++) {
            row[(x + i) & (VRAM_WIDTH - 1)] = pixel;
        }
    }
}

void GpuFill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    GpuClearArea(x, y, w, h, r, g, b);
}

void GpuClearDepth(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void GpuReadBack(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void GpuWriteFramebuffer(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void GpuMoveFramebuffer(int x, int y, int w, int h, int toX, int toY)
{
    (void)x; (void)y; (void)w; (void)h; (void)toX; (void)toY;
}
void GpuFlush(void) {}

void GpuInterpolating(int on)
{
    interpolating = on;
}

void GpuDisplayShake(int x, int y)
{
    shakeX = x;
    shakeY = y;
}

/* The shown rectangle to the top screen, BGR8, stored rotated: column-major, bottom row first. In tiles of 8 rows:
   a column's 8 pixels are written together and the 8 rows' lines stay in the cache. (RGB565 looked right in Azahar
   but came out rotated on the console.) */
static inline void PutBgr(u8 *p, uint16_t c)
{
    p[0] = (u8)((c >> 7) & 0xF8);
    p[1] = (u8)((c >> 2) & 0xF8);
    p[2] = (u8)(c << 3);
}

static void Present(int x, int y, int w, int h)
{
    u16 fw, fh;
    u8 *out = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);
    int left = (SCREEN_W - 320) / 2 + shakeX * 320 / 256, top = shakeY;
    const uint16_t *rows[SCREEN_H];
    int vxs[320];

    if (top || shakeX || w <= 0 || h <= 0) {
        memset(out, 0, SCREEN_W * SCREEN_H * 3);
    } else {
        memset(out, 0, left * SCREEN_H * 3);   /* the borders only: the middle is all overwritten */
        memset(out + (left + 320) * SCREEN_H * 3, 0, (SCREEN_W - left - 320) * SCREEN_H * 3);
    }
    if (w > 0 && h > 0) {
        for (int dy = 0; dy < SCREEN_H; dy++) {
            int sy = dy - top;
            rows[dy] = sy >= 0 && sy < SCREEN_H ? psxVram[(y + sy * h / SCREEN_H) & (VRAM_HEIGHT - 1)] : NULL;
        }
        for (int sx = 0; sx < 320; sx++) {
            vxs[sx] = (x + sx * w / 320) & (VRAM_WIDTH - 1);
        }
        for (int dy0 = 0; dy0 < SCREEN_H; dy0 += 8) {
            const uint16_t *const *r = rows + dy0;
            for (int sx = 0; sx < 320; sx++) {
                int dx = sx + left, vx = vxs[sx];
                if (dx < 0 || dx >= SCREEN_W) {
                    continue;
                }
                u8 *p = out + (dx * SCREEN_H + (SCREEN_H - 1 - dy0)) * 3;   /* screen row dy at SCREEN_H-1-dy */
                for (int k = 0; k < 8; k++, p -= 3) {
                    if (r[k]) PutBgr(p, r[k][vx]);
                }
            }
        }
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
}

void GpuPresent(int x, int y, int w, int h)
{
    if (interpolating) {
        return;
    }
    if (shownDirty || x != shownX || y != shownY || w != shownW || h != shownH || shakeX != shownShakeX ||
        shakeY != shownShakeY) {
        double t0 = Now();
        Present(x, y, w, h);
        n3dsTimePresent += Now() - t0;
        n3dsCopies++;
        shownX = x, shownY = y, shownW = w, shownH = h, shownShakeX = shakeX, shownShakeY = shakeY, shownDirty = 0;
    }
    N3dsAfterPresent();
}

void GpuPresentInterpolated(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }

void GpuPresentSplit(int x, int y, int w, int h, const uint8_t *lower, int lowerW, int lowerH, int lowerNew)
{
    (void)lower; (void)lowerW; (void)lowerH; (void)lowerNew;
    GpuPresent(x, y, w, h);
}

int GpuRaceWide(void) { return 0; }
int GpuShownMargin(int x, int w) { (void)x; (void)w; return 0; }
void GpuWideMenu(void) {}
void GpuWideLoadScreen(void) {}
void GpuBackdrop(int on) { (void)on; }
void GpuPictureHandedOver(void) {}

uint8_t *GpuReadPicture(int x, int y, int w, int h, int margin, int outW, int outH)
{
    (void)x; (void)y; (void)w; (void)h; (void)margin; (void)outW; (void)outH;
    return NULL;
}
int GpuReadPictureStart(int reader, int x, int y, int w, int h, int margin, int outW, int outH)
{
    (void)reader; (void)x; (void)y; (void)w; (void)h; (void)margin; (void)outW; (void)outH;
    return 0;
}
int GpuReadPictureDone(int reader, int wait, void (*use)(const uint8_t *, int, int, void *), void *user)
{
    (void)reader; (void)wait; (void)use; (void)user;
    return 0;
}
int GpuReadPictureBusy(int reader) { (void)reader; return 0; }

/* test harness: video memory, raw */
void N3dsDumpVram(const char *dir)
{
    char name[128];
    FILE *f;
    snprintf(name, sizeof(name), "%svram.bin", dir);
    if ((f = fopen(name, "wb"))) {
        for (int row = 0; row < VRAM_HEIGHT; row++) fwrite(psxVram[row], 2, VRAM_WIDTH, f);
        fclose(f);
    }
}

void N3dsPatternTest(const char *dir) { (void)dir; }

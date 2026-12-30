// Turns the PlayStation's drawing into PICA200 triangles.
//
// The game's two frame buffers, in the top half of VRAM, live on the GPU only.
// Everything else (textures, and a small area where shadows are drawn to be used
// as textures) stays in the vram array.
#include "video.h"
#include "../psx/gpu.h"
#include "gpu.h"
#include "sys.h"
#include "texcache.h"

#include <string.h>

// The reference renderer, for the odd drawing outside of the frame buffers.
#define draw_triangle slow_triangle
#define draw_rectangle slow_rectangle
#define draw_line slow_line
#define draw_fill slow_fill
#define draw_vram_written slow_written
#define draw_vram_read slow_read
#define draw_polygon slow_polygon
#include "../pc/raster.c"
#undef draw_triangle
#undef draw_rectangle
#undef draw_line
#undef draw_fill
#undef draw_vram_written
#undef draw_vram_read
#undef draw_polygon

static struct {
    int valid, frame, left, top, right, bottom;
} target;
static int shown = -1; // frame on the screen
static int drawn;      // something was, since the last picture
static unsigned waited;
unsigned video_triangles, video_missed;

static void open_frame(void)
{
    if (gpu_begin()) {
        texcache_begin_frame();
        target.valid = 0;
    }
    drawn = 1;
}

// Returns 0 when drawing goes to the vram array instead.
static int aim(void)
{
    int frame = gpu.left >= FRAME_W;

    if (gpu.bottom >= FRAME_H)
        return 0;
    open_frame();
    if (!target.valid || target.frame != frame || target.left != gpu.left || target.top != gpu.top || target.right != gpu.right || target.bottom != gpu.bottom) {
        target.valid = 1;
        target.frame = frame;
        target.left = gpu.left;
        target.top = gpu.top;
        target.right = gpu.right;
        target.bottom = gpu.bottom;
        gpu_target(frame, gpu.left - frame * FRAME_W, gpu.top, gpu.right - frame * FRAME_W + 1, gpu.bottom + 1);
    }
    return 1;
}

static void put(enum GpuBlend blend, enum GpuSource source, const struct GpuPoint* const* p, int flags, int du, int dv)
{
    struct GpuVertex* v = gpu_triangles(blend, source, 3);
    int left = target.frame * FRAME_W;
    int i;

    if (v == NULL) {
        video_missed++;
        return;
    }
    video_triangles++;
    for (i = 0; i < 3; i++, v++) {
        v->x = (s16)((p[i]->x - left) * 16);
        v->y = (s16)(p[i]->y * 16);
        if (!(flags & DRAW_TEXTURED)) {
            // Without a texture 255 is white, but the GPU doubles colours.
            v->r = p[i]->r >> 1;
            v->g = p[i]->g >> 1;
            v->b = p[i]->b >> 1;
            v->u = (s16)du;
            v->v = (s16)dv;
        } else {
            if (flags & DRAW_RAW) {
                v->r = v->g = v->b = 128;
            } else {
                v->r = p[i]->r;
                v->g = p[i]->g;
                v->b = p[i]->b;
            }
            // A quarter in, so that rounding never reaches the texel before.
            v->u = (s16)(p[i]->u * 16 + du + 4);
            v->v = (s16)(p[i]->v * 16 + dv + 4);
        }
        v->a = blend == BLEND_AVERAGE ? 128 : 255;
    }
}

// Shadows: many small flat triangles, once a frame.
static void flat_triangle(const struct GpuPoint* a, const struct GpuPoint* b, const struct GpuPoint* c)
{
    u16 colour = (u16)(a->r >> 3 | a->g >> 3 << 5 | a->b >> 3 << 10);
    const struct GpuPoint* t;
    s32 y;

    if (b->y < a->y) { t = a; a = b; b = t; }
    if (c->y < a->y) { t = a; a = c; c = t; }
    if (c->y < b->y) { t = b; b = c; c = t; }
    for (y = a->y < gpu.top ? gpu.top : a->y; y < c->y && y <= gpu.bottom; y++) {
        // First pixels at or right of both edges, in 16.16
        s32 one = a->x * 65536 + (c->x - a->x) * 65536 / (c->y - a->y) * (y - a->y);
        s32 two = y < b->y ? a->x * 65536 + (b->x - a->x) * 65536 / (b->y - a->y) * (y - a->y)
                           : b->x * 65536 + (c->x - b->x) * 65536 / (c->y - b->y) * (y - b->y);
        s32 x = (one < two ? one : two) + 65535 >> 16;
        s32 end = (one < two ? two : one) + 65535 >> 16;

        x = x < gpu.left ? gpu.left : x;
        end = end > gpu.right + 1 ? gpu.right + 1 : end;
        for (; x < end; x++)
            vram[y << 10 | x] = colour;
    }
}

void draw_triangle(const struct GpuPoint* a, const struct GpuPoint* b, const struct GpuPoint* c, int flags)
{
    const struct GpuPoint* p[3] = { a, b, c };
    enum GpuBlend blend = flags & DRAW_BLEND ? (enum GpuBlend)(gpu.page >> 5 & 3) : BLEND_OPAQUE;
    s32 left = min3(a->x, b->x, c->x), right = max3(a->x, b->x, c->x);
    s32 top = min3(a->y, b->y, c->y), bottom = max3(a->y, b->y, c->y);

    if (right - left > 1023 || bottom - top > 511 || right < gpu.left || left > gpu.right || bottom < gpu.top || top > gpu.bottom)
        return;
    if (!aim()) {
        drawing_stage = STAGE_SHADOW;
        if (flags == 0)
            flat_triangle(a, b, c);
        else
            slow_triangle(a, b, c, flags);
        texcache_touch(left < gpu.left ? gpu.left : left, top < gpu.top ? gpu.top : top,
            (right > gpu.right ? gpu.right : right) - (left < gpu.left ? gpu.left : left) + 1,
            (bottom > gpu.bottom ? gpu.bottom : bottom) - (top < gpu.top ? gpu.top : top) + 1);
        drawing_stage = STAGE_LIST;
        return;
    }
    if (!(flags & DRAW_TEXTURED)) {
        put(blend, SOURCE_ATLAS, p, flags, 8, 8); // the white corner
        return;
    }
    if ((gpu.page >> 7 & 3) >= 2 && !(gpu.page & 0x10)) {
        // From a frame buffer. Which of its pixels may blend is not known: take all.
        int x = (int)(gpu.page & 15) * 64;

        put(blend, x >= FRAME_W ? SOURCE_FRAME_1 : SOURCE_FRAME_0, p, flags, x % FRAME_W * 16, 0);
        return;
    }
    {
        int u0 = min3(a->u, b->u, c->u), v0 = min3(a->v, b->v, c->v);
        int u1 = max3(a->u, b->u, c->u), v1 = max3(a->v, b->v, c->v);
        int translucent = flags & DRAW_BLEND;
        const struct Tex* tex = texcache_get(gpu.page, gpu.clut, u0, v0, u1, v1, translucent ? TEX_BLEND : TEX_ALL);

        if (tex == NULL) {
            video_missed++;
            return;
        }
        if (translucent && tex->has_opaque) {
            const struct Tex* solid = texcache_get(gpu.page, gpu.clut, u0, v0, u1, v1, TEX_OPAQUE);

            if (solid != NULL)
                put(BLEND_OPAQUE, SOURCE_ATLAS, p, flags, (solid->x - u0) * 16, (solid->y - v0) * 16);
        }
        if (!translucent || tex->has_blend)
            put(blend, SOURCE_ATLAS, p, flags, (tex->x - u0) * 16, (tex->y - v0) * 16);
    }
}

static void put_words(enum GpuBlend blend, int parts, const u32* place, const u32* colour, const u32* texel, u32 delta)
{
    const u32 alpha = blend == BLEND_AVERAGE ? 0x80000000 : 0xFF000000;
    int part, i;

    for (part = 0; part < 2; part++) {
        u32* v;

        if (!(parts >> part & 1))
            continue;
        v = (u32*)gpu_triangles(blend, SOURCE_ATLAS, 3);
        if (v == NULL) {
            video_missed++;
            return;
        }
        video_triangles++;
        for (i = part; i < part + 3; i++, v += 3) {
            u32 t = texel[i];

            v[0] = place[i];
            v[1] = (t + delta & 0xFFFF) | ((t & 0xFFFF0000) + (delta & 0xFFFF0000));
            v[2] = colour[i] | alpha;
        }
    }
}

// The usual case of all this, straight from the command to vertices.
static inline __attribute__((always_inline)) int polygon_kind(const u32* words, s32 offset_x, s32 offset_y, const int count, const int textured, const int smooth)
{
    const u32 op = words[0] >> 24;
    const int step = 1 + textured + smooth;
    const struct Tex* tex = NULL;
    const struct Tex* solid = NULL;
    enum GpuBlend blend = BLEND_OPAQUE;
    s32 x[4], y[4];
    u32 place[4], colour[4], texel[4];
    u32 delta = 8 | 8 << 16, solid_delta = 0; // the white corner
    int blended = 1;
    s32 left;
    int i, part;

    if (gpu.bottom >= FRAME_H)
        return 0;
    if (textured) {
        u32 page = (gpu.page & ~0x9FFu) | (words[2 + step] >> 16 & 0x9FF);

        if ((page >> 7 & 3) >= 2)
            return 0;
        gpu.page = page;
        gpu.clut = words[2] >> 16;
    }
    aim();
    left = target.frame * FRAME_W;
    for (i = 0; i < count; i++) {
        u32 word = words[1 + i * step];

        x[i] = ((s32)(word << 21) >> 21) + offset_x;
        y[i] = ((s32)(word << 5) >> 21) + offset_y;
    }
    part = 0;
    // Which of the two triangles can be seen
    for (i = 0; i <= count - 3; i++) {
        s32 x0 = min3(x[i], x[i + 1], x[i + 2]), x1 = max3(x[i], x[i + 1], x[i + 2]);
        s32 y0 = min3(y[i], y[i + 1], y[i + 2]), y1 = max3(y[i], y[i + 1], y[i + 2]);

        if (!(x1 - x0 > 1023 || y1 - y0 > 511 || x1 < gpu.left || x0 > gpu.right || y1 < gpu.top || y0 > gpu.bottom))
            part |= 1 << i;
    }
    if (part == 0)
        return 1;
    if (op & 2)
        blend = (enum GpuBlend)(gpu.page >> 5 & 3);
    if (textured) {
        u32 raw = op & 1;
        int u0 = 255, v0 = 255, u1 = 0, v1 = 0;

        for (i = 0; i < count; i++) {
            u32 word = words[2 + i * step];
            int u = word & 255, v = word >> 8 & 255;

            texel[i] = (u32)u << 4 | (u32)v << 20;
            colour[i] = raw ? 0x808080 : words[smooth ? i * step : 0] & 0xFFFFFF;
            u0 = u < u0 ? u : u0;
            u1 = u > u1 ? u : u1;
            v0 = v < v0 ? v : v0;
            v1 = v > v1 ? v : v1;
        }
        tex = texcache_get(gpu.page, gpu.clut, u0, v0, u1, v1, op & 2 ? TEX_BLEND : TEX_ALL);
        if (tex == NULL) {
            video_missed++;
            return 1;
        }
        // Texel u, v of the page is at u + delta. A quarter in, so that rounding
        // never reaches the texel before.
#define DELTA(tex) (((u32)(((tex)->x - u0) * 16 + 4) & 0xFFFF) | (u32)(((tex)->y - v0) * 16 + 4) << 16)
        delta = DELTA(tex);
        blended = !(op & 2) || tex->has_blend;
        if ((op & 2) && tex->has_opaque) {
            solid = texcache_get(gpu.page, gpu.clut, u0, v0, u1, v1, TEX_OPAQUE);
            if (solid != NULL)
                solid_delta = DELTA(solid);
        }
    } else {
        for (i = 0; i < count; i++) {
            // Without a texture 255 is white, but the GPU doubles colours.
            colour[i] = words[smooth ? i * step : 0] >> 1 & 0x7F7F7F;
            texel[i] = 0;
        }
    }
    for (i = 0; i < count; i++)
        place[i] = ((u32)((x[i] - left) * 16) & 0xFFFF) | (u32)(y[i] * 16) << 16;
    // Opaque texels first, then the others over them
    if (solid != NULL)
        put_words(BLEND_OPAQUE, part, place, colour, texel, solid_delta);
    if (blended)
        put_words(blend, part, place, colour, texel, delta);
    return 1;
}

int draw_polygon(const u32* words, s32 offset_x, s32 offset_y)
{
    // A copy of the code for each kind
    switch (words[0] >> 26 & 7) {
    case 0: return polygon_kind(words, offset_x, offset_y, 3, 0, 0);
    case 1: return polygon_kind(words, offset_x, offset_y, 3, 1, 0);
    case 2: return polygon_kind(words, offset_x, offset_y, 4, 0, 0);
    case 3: return polygon_kind(words, offset_x, offset_y, 4, 1, 0);
    case 4: return polygon_kind(words, offset_x, offset_y, 3, 0, 1);
    case 5: return polygon_kind(words, offset_x, offset_y, 3, 1, 1);
    case 6: return polygon_kind(words, offset_x, offset_y, 4, 0, 1);
    default: return polygon_kind(words, offset_x, offset_y, 4, 1, 1);
    }
}

void draw_rectangle(const struct GpuPoint* at, s32 w, s32 h, int flags)
{
    struct GpuPoint p[4];
    int i;

    for (i = 0; i < 4; i++) {
        p[i] = *at;
        p[i].x += i & 1 ? w : 0;
        p[i].y += i >> 1 ? h : 0;
        // The last texel, not the one after it, which may not exist.
        if (flags & DRAW_TEXTURED) {
            p[i].u = (u8)(at->u + (i & 1 ? w - 1 : 0));
            p[i].v = (u8)(at->v + (i >> 1 ? h - 1 : 0));
        }
    }
    draw_triangle(&p[0], &p[1], &p[2], flags);
    draw_triangle(&p[1], &p[2], &p[3], flags);
}

void draw_line(const struct GpuPoint* a, const struct GpuPoint* b, int flags)
{
    s32 dx = b->x - a->x, dy = b->y - a->y;
    int flat = (dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy);
    struct GpuPoint p[4] = { *a, *b, *a, *b };

    // A pixel longer and wider.
    if (flat) {
        p[dx < 0 ? 0 : 1].x++;
        p[dx < 0 ? 2 : 3].x++;
        p[2].y++;
        p[3].y++;
    } else {
        p[dy < 0 ? 0 : 1].y++;
        p[dy < 0 ? 2 : 3].y++;
        p[2].x++;
        p[3].x++;
    }
    draw_triangle(&p[0], &p[1], &p[2], flags & ~DRAW_TEXTURED);
    draw_triangle(&p[1], &p[2], &p[3], flags & ~DRAW_TEXTURED);
}

void draw_fill(s32 x, s32 y, s32 w, s32 h, u16 colour)
{
    drawing_stage = STAGE_FILL;
    slow_fill(x, y >= FRAME_H ? y : FRAME_H, w, y >= FRAME_H ? h : y + h - FRAME_H, colour);
    if (y + h > FRAME_H)
        texcache_touch(x, y >= FRAME_H ? y : FRAME_H, w, h);
    drawing_stage = STAGE_LIST;
    if (y < FRAME_H) {
        // Fills ignore the drawing area.
        struct GpuState saved = gpu;
        struct GpuPoint p = { 0 };
        int frame;

        p.r = (u8)((colour & 31) << 3);
        p.g = (u8)((colour >> 5 & 31) << 3);
        p.b = (u8)((colour >> 10 & 31) << 3);
        for (frame = 0; frame < 2; frame++) {
            gpu.left = frame * FRAME_W;
            gpu.right = gpu.left + FRAME_W - 1;
            gpu.top = 0;
            gpu.bottom = FRAME_H - 1;
            p.x = x > gpu.left ? x : gpu.left;
            p.y = y;
            if (x + w > p.x && p.x <= gpu.right)
                draw_rectangle(&p, x + w - p.x, y + h > FRAME_H ? FRAME_H - y : h, 0);
        }
        gpu = saved;
    }
}

// Pixels the CPU put in a frame buffer.
void draw_vram_written(s32 x, s32 y, s32 w, s32 h)
{
    static const u8 spread[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
    int frame;

    texcache_touch(x, y, w, h);
    if (y >= FRAME_H)
        return;
    h = y + h > FRAME_H ? FRAME_H - y : h;
    for (frame = 0; frame < 2; frame++) {
        s32 left = frame * FRAME_W;
        s32 from = x > left ? x : left;
        s32 end = x + w < left + FRAME_W ? x + w : left + FRAME_W;
        u16* image;
        s32 i, k;

        if (from >= end)
            continue;
        open_frame();
        image = gpu_image();
        for (i = y; i < y + h; i++) {
            u16* row = image + (i >> 3) * (FRAME_W * 8) + (spread[i & 7] << 1);

            for (k = from; k < end; k++) {
                u32 c = vram[i << 10 | k];

                row[(k - left >> 3) * 64 + spread[k & 7]] = (u16)((c & 0x1F) << 11 | (c & 0x3E0) << 1 | (c >> 9 & 0x3E) | 1);
            }
        }
        gpu_image_to_frame(frame, from - left, y, end - from, h);
        target.valid = 0;
    }
}

void draw_vram_read(s32 x, s32 y, s32 w, s32 h) { }

int draw_copy(s32 from_x, s32 from_y, s32 to_x, s32 to_y, s32 w, s32 h)
{
    if (from_y + h > FRAME_H || to_y + h > FRAME_H || from_x % FRAME_W != 0 || to_x % FRAME_W != 0 || from_x == to_x || w != FRAME_W)
        return 0;
    open_frame();
    gpu_copy_frame(from_x / FRAME_W, to_x / FRAME_W);
    target.valid = 0;
    return 1;
}

void video_init(void) { texcache_init(vram, gpu_atlas()); }

int video_vblank(void)
{
    int frame = !gpu.show || gpu.show_y >= FRAME_H ? -1 : gpu.show_x >= FRAME_W;

    // The game shows the buffer it has finished. If it draws without ever
    // changing buffers, show that now and then.
    if (frame == shown && !(drawn && ++waited > 12))
        return 0;
    open_frame();
    gpu_present(frame, gpu.show_w, gpu.show_h > FRAME_H ? FRAME_H : gpu.show_h);
    shown = frame;
    drawn = 0;
    waited = 0;
    return 1;
}

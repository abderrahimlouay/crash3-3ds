// Software renderer: the reference picture.
#include "../psx/gpu.h"

static s32 min3(s32 a, s32 b, s32 c) { return a < b ? (a < c ? a : c) : (b < c ? b : c); }
static s32 max3(s32 a, s32 b, s32 c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }

static u16 texel(u32 u, u32 v)
{
    u32 page_x = (gpu.page & 15) * 64;
    u32 page_y = (gpu.page >> 4 & 1) * 256;
    const u16* clut = vram + ((gpu.clut >> 6 & 511) << 10 | (gpu.clut & 63) * 16);

    u = (u & ~(u32)gpu.window_mask_x) | (gpu.window_x & gpu.window_mask_x);
    v = (v & ~(u32)gpu.window_mask_y) | (gpu.window_y & gpu.window_mask_y);
    v = (page_y + (v & 255)) << 10;
    u &= 255;
    switch (gpu.page >> 7 & 3) {
    case 0: return clut[vram[v | (page_x + u / 4 & 1023)] >> (u & 3) * 4 & 15];
    case 1: return clut[vram[v | (page_x + u / 2 & 1023)] >> (u & 1) * 8 & 255];
    default: return vram[v | (page_x + u & 1023)];
    }
}

static u16 blend(u16 back, u16 front)
{
    int mode = gpu.page >> 5 & 3;
    u16 out = 0;
    int i;

    for (i = 0; i < 15; i += 5) {
        s32 b = back >> i & 31, f = front >> i & 31, c;

        c = mode == 0 ? (b + f) >> 1 : mode == 1 ? b + f : mode == 2 ? b - f : b + (f >> 2);
        out |= (u16)((c < 0 ? 0 : c > 31 ? 31 : c) << i);
    }
    return out;
}

// Colours are 8 bit, with 128 as neutral for textures.
static void plot(s32 x, s32 y, s32 r, s32 g, s32 b, u32 u, u32 v, int flags)
{
    static const s8 dither[4][4] = { { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };
    u16* at = &vram[y << 10 | x];
    u16 colour;
    int translucent = flags & DRAW_BLEND;

    if (gpu.mask_check && (*at & 0x8000))
        return;
    if (flags & DRAW_TEXTURED) {
        colour = texel(u, v);
        if (colour == 0)
            return;
        translucent = translucent && (colour & 0x8000);
        if (!(flags & DRAW_RAW)) {
            r = (colour & 31) * r >> 4;
            g = (colour >> 5 & 31) * g >> 4;
            b = (colour >> 10 & 31) * b >> 4;
        }
    }
    if (!(flags & DRAW_RAW)) {
        int d = (gpu.page & 0x200) && (flags & (DRAW_SMOOTH | DRAW_TEXTURED)) ? dither[y & 3][x & 3] : 0;

        r = (r + d) >> 3; g = (g + d) >> 3; b = (b + d) >> 3;
        r = r < 0 ? 0 : r > 31 ? 31 : r;
        g = g < 0 ? 0 : g > 31 ? 31 : g;
        b = b < 0 ? 0 : b > 31 ? 31 : b;
        colour = (u16)((flags & DRAW_TEXTURED ? colour & 0x8000 : 0) | r | g << 5 | b << 10);
    }
    if (translucent)
        colour = blend(*at, colour) | (colour & 0x8000);
    *at = colour | (u16)(gpu.mask_set << 15);
}

void draw_triangle(const struct GpuPoint* a, const struct GpuPoint* b, const struct GpuPoint* c, int flags)
{
    s32 left = min3(a->x, b->x, c->x), right = max3(a->x, b->x, c->x);
    s32 top = min3(a->y, b->y, c->y), bottom = max3(a->y, b->y, c->y);
    s64 area = (s64)(b->x - a->x) * (c->y - a->y) - (s64)(b->y - a->y) * (c->x - a->x);
    s32 x, y;

    if (area == 0 || right - left > 1023 || bottom - top > 511)
        return;
    if (area < 0) {
        const struct GpuPoint* t = b;
        b = c;
        c = t;
        area = -area;
    }
    left = left < gpu.left ? gpu.left : left;
    top = top < gpu.top ? gpu.top : top;
    right = right > gpu.right ? gpu.right : right;
    bottom = bottom > gpu.bottom ? gpu.bottom : bottom;
#define EDGE(p, q) ((s64)((q)->x - (p)->x) * (y - (p)->y) - (s64)((q)->y - (p)->y) * (x - (p)->x))
#define TOP_LEFT(p, q) ((q)->y < (p)->y || ((q)->y == (p)->y && (q)->x > (p)->x))
    for (y = top; y <= bottom; y++) {
        for (x = left; x <= right; x++) {
            s64 wa = EDGE(b, c), wb = EDGE(c, a), wc = EDGE(a, b);

            if (wa < 0 || wb < 0 || wc < 0 || (wa == 0 && !TOP_LEFT(b, c)) || (wb == 0 && !TOP_LEFT(c, a)) || (wc == 0 && !TOP_LEFT(a, b)))
                continue;
#define MIX(field) (s32)((wa * a->field + wb * b->field + wc * c->field + area / 2) / area)
            plot(x, y, MIX(r), MIX(g), MIX(b), (u32)MIX(u), (u32)MIX(v), flags);
        }
    }
}

void draw_rectangle(const struct GpuPoint* at, s32 w, s32 h, int flags)
{
    s32 x, y;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            s32 px = at->x + x, py = at->y + y;

            if (px >= gpu.left && px <= gpu.right && py >= gpu.top && py <= gpu.bottom)
                plot(px, py, at->r, at->g, at->b, (u8)(at->u + x), (u8)(at->v + y), flags);
        }
    }
}

void draw_line(const struct GpuPoint* a, const struct GpuPoint* b, int flags)
{
    s32 dx = b->x - a->x, dy = b->y - a->y;
    s32 steps = dx < 0 ? -dx : dx;
    s32 i;

    steps = (dy < 0 ? -dy : dy) > steps ? (dy < 0 ? -dy : dy) : steps;
    if (steps > 1023)
        return;
    for (i = 0; i <= steps; i++) {
        s32 n = steps == 0 ? 1 : steps;
        s32 x = a->x + (dx * i * 2 + n) / (n * 2), y = a->y + (dy * i * 2 + n) / (n * 2);

        if (x >= gpu.left && x <= gpu.right && y >= gpu.top && y <= gpu.bottom)
            plot(x, y, a->r + (b->r - a->r) * i / n, a->g + (b->g - a->g) * i / n, a->b + (b->b - a->b) * i / n, 0, 0, flags);
    }
}

void draw_fill(s32 x, s32 y, s32 w, s32 h, u16 colour)
{
    s32 i, k;

    for (i = 0; i < h; i++)
        for (k = 0; k < w; k++)
            vram[(y + i & 511) << 10 | (x + k & 1023)] = colour;
}

void draw_vram_written(s32 x, s32 y, s32 w, s32 h) { }
void draw_vram_read(s32 x, s32 y, s32 w, s32 h) { }
#ifndef draw_triangle
int draw_polygon(const u32* words, s32 offset_x, s32 offset_y) { return 0; }
int draw_copy(s32 from_x, s32 from_y, s32 to_x, s32 to_y, s32 w, s32 h) { return 0; }
#endif

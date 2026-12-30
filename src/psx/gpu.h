// Drawing, as decoded by gpu.c and carried out by the host's renderer.
#ifndef GPU_H
#define GPU_H

#include "psx.h"

struct GpuPoint {
    s32 x, y; // with the drawing offset
    u8 u, v;
    u8 r, g, b;
};

struct GpuState {
    s32 left, top, right, bottom; // drawing area, inclusive
    u32 page;                     // GP0(E1): texture page, blending, dithering
    u32 clut;
    u8 window_mask_x, window_mask_y, window_x, window_y; // pixels
    int mask_set, mask_check;
    // Display
    s32 show_x, show_y, show_w, show_h;
    int show, deep; // 24 bit
};

enum { DRAW_TEXTURED = 1, DRAW_RAW = 2, DRAW_BLEND = 4, DRAW_SMOOTH = 8 };

extern u16 vram[512 * 1024];
extern struct GpuState gpu;

void draw_triangle(const struct GpuPoint* a, const struct GpuPoint* b, const struct GpuPoint* c, int flags);
void draw_rectangle(const struct GpuPoint* at, s32 w, s32 h, int flags);
void draw_line(const struct GpuPoint* a, const struct GpuPoint* b, int flags);
void draw_fill(s32 x, s32 y, s32 w, s32 h, u16 colour);
void draw_vram_written(s32 x, s32 y, s32 w, s32 h); // by the CPU; may wrap
void draw_vram_read(s32 x, s32 y, s32 w, s32 h);    // before the CPU looks at it

// A whole polygon command, colours, places and texture coordinates as they come.
// 0 if the host leaves it to draw_triangle.
int draw_polygon(const u32* words, s32 offset_x, s32 offset_y);
int draw_copy(s32 from_x, s32 from_y, s32 to_x, s32 to_y, s32 w, s32 h); // 0 if vram holds the source

extern u64 gpu_primitives;

#endif

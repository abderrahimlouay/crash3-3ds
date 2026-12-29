// Decoded textures for a GPU without palettes: each rectangle of a texture page
// a triangle uses is decoded once per palette and kept in one atlas.
#ifndef TEXCACHE_H
#define TEXCACHE_H

#include <stdint.h>

enum TexVariant {
    TEX_ALL,    // every visible texel
    TEX_OPAQUE, // only texels a translucent primitive draws opaque
    TEX_BLEND,  // only texels a translucent primitive blends
};

struct Tex {
    uint32_t key[2];
    uint32_t used;    // frame
    uint32_t checked; // writes to VRAM so far when last found valid
    uint32_t versions;
    uint16_t next;
    int16_t x, y; // in the atlas
    uint8_t has_opaque, has_blend, live;
};

void texcache_init(const uint16_t* vram, uint16_t* atlas);
void texcache_begin_frame(void); // the GPU has finished the last one
void texcache_touch(int x, int y, int w, int h); // VRAM changed; clipped
// Texels u0..u1, v0..v1 of a page. Texel (u0, v0) is at the result's x, y.
// NULL if everything is in use by this frame and the last.
const struct Tex* texcache_get(unsigned page, unsigned clut, int u0, int v0, int u1, int v1, enum TexVariant variant);
// Calls flush for each range of atlas texels written since the last call.
void texcache_flush(void (*flush)(uint16_t* at, unsigned count));

extern unsigned texcache_decoded; // textures so far

#endif

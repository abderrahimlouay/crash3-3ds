// The PICA200 behind plain C types. src/pc/gpu_sim.c does the same on a PC.
#ifndef N3DS_GPU_H
#define N3DS_GPU_H

#include <stdint.h>

#define FRAME_W 512 // the game's two frame buffers
#define FRAME_H 256
#define ATLAS_SIZE 1024

// Positions are 1/16 pixel, texture coordinates 1/16 texel from the top left.
// The colour multiplies the texel, with 128 as 1.0.
struct GpuVertex {
    int16_t x, y;
    int16_t u, v;
    uint8_t r, g, b, a;
};

// Averaging needs vertices with an alpha of 128 (255 for all others): it is then
// the same state as opaque drawing, and both can share a batch.
enum GpuBlend { BLEND_AVERAGE, BLEND_ADD, BLEND_SUBTRACT, BLEND_ADD_QUARTER, BLEND_OPAQUE };
enum GpuSource { SOURCE_ATLAS, SOURCE_FRAME_0, SOURCE_FRAME_1 };

int gpu_init(void);
void gpu_exit(void);
uint16_t* gpu_atlas(void); // RGBA5551 in the GPU's tiled order

// Starts a frame if none is open, once the GPU has finished the last one.
// Returns 1 if it did.
int gpu_begin(void);
// Where the following triangles go, and the area they are limited to.
void gpu_target(int frame, int left, int top, int right, int bottom);
// Room for count vertices, or NULL if the frame has too many.
struct GpuVertex* gpu_triangles(enum GpuBlend blend, enum GpuSource source, int count);
// A picture made by the CPU: FRAME_W x FRAME_H, RGBA5551, tiled.
uint16_t* gpu_image(void);
void gpu_image_to_frame(int frame, int x, int y, int w, int h);
void gpu_copy_frame(int from, int to);
// Ends the frame and shows one of the two, or black if frame is negative.
void gpu_present(int frame, int w, int h);

#endif

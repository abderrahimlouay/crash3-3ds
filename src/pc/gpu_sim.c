// Does what src/n3ds/gpu.c asks of the PICA200, on a PC, for tests. What is shown
// is copied to vram, where the host takes its pictures from.
#include "../n3ds/gpu.h"
#include "../n3ds/texcache.h"
#include "../psx/gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static u16 atlas[ATLAS_SIZE * ATLAS_SIZE], image[FRAME_W * FRAME_H];
static u16 visible_atlas[ATLAS_SIZE * ATLAS_SIZE]; // what was flushed
static u16 frames[2][FRAME_H][FRAME_W]; // PICA colours
static struct GpuVertex vertices[49152];
static struct Batch { int first, count, frame, left, top, right, bottom; enum GpuBlend blend; enum GpuSource source; } now;
static int used, open_;

volatile unsigned drawing_stage;

int gpu_init(void) { return 0; }
void gpu_exit(void) { }
uint16_t* gpu_atlas(void) { return atlas; }

static u16 tiled(const u16* data, int width, int x, int y)
{
    static const u8 spread[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };

    return data[(y / 8 * (width / 8) + x / 8) * 64 + (spread[x & 7] | spread[y & 7] << 1)];
}

static void flush(uint16_t* at, unsigned count)
{
    unsigned i;

    for (i = 0; i < count; i++)
        visible_atlas[at - atlas + i] = at[i];
}

static int channel(int back, int front, enum GpuBlend blend)
{
    int c = blend == BLEND_AVERAGE ? (back + front) / 2 : blend == BLEND_ADD ? back + front : blend == BLEND_SUBTRACT ? back - front : blend == BLEND_ADD_QUARTER ? back + front / 4 : front;

    return c < 0 ? 0 : c > 255 ? 255 : c;
}

static void triangle(const struct GpuVertex* v)
{
    long long area = (long long)(v[1].x - v[0].x) * (v[2].y - v[0].y) - (long long)(v[1].y - v[0].y) * (v[2].x - v[0].x);
    int left = 9999, right = 0, top = 9999, bottom = 0, i, x, y;

    if (area == 0)
        return;
    for (i = 0; i < 3; i++) {
        left = v[i].x / 16 < left ? v[i].x / 16 : left;
        right = v[i].x / 16 > right ? v[i].x / 16 : right;
        top = v[i].y / 16 < top ? v[i].y / 16 : top;
        bottom = v[i].y / 16 > bottom ? v[i].y / 16 : bottom;
    }
    left = left < now.left ? now.left : left;
    top = top < now.top ? now.top : top;
    right = right >= now.right ? now.right - 1 : right;
    bottom = bottom >= now.bottom ? now.bottom - 1 : bottom;
    for (y = top; y <= bottom; y++) {
        for (x = left; x <= right; x++) {
            int px = x * 16 + 8, py = y * 16 + 8;
            long long w[3];
            double f[3];
            int tu, tv, c[3], t[3];
            u16 texel, *at = &frames[now.frame][y][x];

            for (i = 0; i < 3; i++) {
                const struct GpuVertex *p = &v[(i + 1) % 3], *q = &v[(i + 2) % 3];

                w[i] = (long long)(q->x - p->x) * (py - p->y) - (long long)(q->y - p->y) * (px - p->x);
                if (area < 0)
                    w[i] = -w[i];
                if (w[i] < 0 || (w[i] == 0 && !(area > 0 ? q->y < p->y || (q->y == p->y && q->x > p->x) : q->y > p->y || (q->y == p->y && q->x < p->x))))
                    goto next;
                f[i] = (double)w[i] / (double)(area < 0 ? -area : area);
            }
#define MIX(m) (v[0].m * f[0] + v[1].m * f[1] + v[2].m * f[2])
            tu = (int)(MIX(u) / 16);
            tv = (int)(MIX(v) / 16);
            texel = now.source == SOURCE_ATLAS ? tiled(visible_atlas, ATLAS_SIZE, tu & 1023, tv & 1023) : frames[now.source - SOURCE_FRAME_0][tv & 255][tu & 511];
            if (!(texel & 1))
                continue;
            t[0] = texel >> 11; t[1] = texel >> 6 & 31; t[2] = texel >> 1 & 31;
            c[0] = (int)MIX(r); c[1] = (int)MIX(g); c[2] = (int)MIX(b);
            for (i = 0; i < 3; i++) {
                int shift = i == 0 ? 11 : i == 1 ? 6 : 1;
                int front = t[i] * 255 / 31 * c[i] * 2 / 255;

                c[i] = channel((*at >> shift & 31) * 255 / 31, front > 255 ? 255 : front, now.blend) >> 3;
            }
            *at = (u16)(c[0] << 11 | c[1] << 6 | c[2] << 1 | 1);
        next:;
        }
    }
}

static void run(void)
{
    int i;

    texcache_flush(flush);
    for (i = now.first; i + 2 < used; i += 3)
        triangle(&vertices[i]);
    now.first = used;
}

int gpu_begin(void)
{
    if (open_)
        return 0;
    open_ = 1;
    used = now.first = 0;
    return 1;
}

void gpu_target(int frame, int left, int top, int right, int bottom)
{
    run();
    now.frame = frame;
    now.left = left; now.top = top; now.right = right; now.bottom = bottom;
}

struct GpuVertex* gpu_triangles(enum GpuBlend blend, enum GpuSource source, int count)
{
    if (used + count > 49152)
        return NULL;
    if (blend != now.blend || source != now.source)
        run();
    now.blend = blend;
    now.source = source;
    used += count;
    return &vertices[used - count];
}

uint16_t* gpu_image(void) { return image; }

void gpu_image_to_frame(int frame, int x, int y, int w, int h)
{
    int i, k;

    run();
    for (i = y; i < y + h; i++)
        for (k = x; k < x + w; k++)
            frames[frame][i][k] = tiled(image, FRAME_W, k, i);
}

void gpu_copy_frame(int from, int to)
{
    run();
    memcpy(frames[to], frames[from], sizeof(frames[to]));
}

void gpu_present(int frame, int w, int h)
{
    int x, y;

    run();
    open_ = 0;
    for (y = 0; frame >= 0 && y < FRAME_H; y++)
        for (x = 0; x < FRAME_W; x++) {
            u16 c = frames[frame][y][x];

            vram[y << 10 | (frame * FRAME_W + x)] = (u16)(c >> 11 | (c >> 6 & 31) << 5 | (c >> 1 & 31) << 10);
        }
}

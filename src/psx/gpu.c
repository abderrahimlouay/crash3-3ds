// Graphics chip front end: commands, VRAM transfers, display settings.
#include "gpu.h"

#include <stdio.h>
#include <string.h>

u16 vram[512 * 1024];
struct GpuState gpu;
u64 gpu_primitives;

static u32 queue[16];
static const u32* fifo = queue; // the command being carried out
static int have, need;
static s32 offset_x, offset_y;
static struct {
    s32 x, y, w, h, at_x, at_y;
} in, out; // running transfers; w is 0 when none is
static u32 read_latch;
static u32 dma_direction, irq_bit;
static u32 display_mode;
static s32 range_y1 = 16, range_y2 = 256;
static int line_open; // a poly-line waits for more points
static struct GpuPoint line_last;
static u32 line_command;

static s32 sign11(u32 v) { return (s32)(v << 21) >> 21; }

static void set_colour(struct GpuPoint* p, u32 word)
{
    p->r = (u8)word;
    p->g = (u8)(word >> 8);
    p->b = (u8)(word >> 16);
}

static void set_place(struct GpuPoint* p, u32 word)
{
    p->x = sign11(word) + offset_x;
    p->y = sign11(word >> 16) + offset_y;
}

static void set_texture(struct GpuPoint* p, u32 word)
{
    p->u = (u8)word;
    p->v = (u8)(word >> 8);
}

static int draw_flags(u32 op)
{
    return (op & 4 ? DRAW_TEXTURED : 0) | (op & 1 && op & 4 ? DRAW_RAW : 0) | (op & 2 ? DRAW_BLEND : 0);
}

static void polygon(void)
{
    u32 op = fifo[0] >> 24;
    int count = op & 8 ? 4 : 3;
    int at = 0;
    int i;
    struct GpuPoint p[4];

    for (i = 0; i < count; i++) {
        if (op & 16 || i == 0)
            set_colour(&p[i], fifo[at++]);
        else
            set_colour(&p[i], fifo[0]);
        set_place(&p[i], fifo[at++]);
        if (op & 4) {
            u32 word = fifo[at++];

            set_texture(&p[i], word);
            if (i == 0)
                gpu.clut = word >> 16;
            else if (i == 1)
                gpu.page = (gpu.page & ~0x9FFu) | (word >> 16 & 0x9FF);
        }
    }
    gpu_primitives++;
    draw_triangle(&p[0], &p[1], &p[2], draw_flags(op) | (op & 16 ? DRAW_SMOOTH : 0));
    if (count == 4)
        draw_triangle(&p[1], &p[2], &p[3], draw_flags(op) | (op & 16 ? DRAW_SMOOTH : 0));
}

static void rectangle(void)
{
    u32 op = fifo[0] >> 24;
    struct GpuPoint p = { 0 };
    int at = 2;
    s32 w, h;

    set_colour(&p, fifo[0]);
    set_place(&p, fifo[1]);
    if (op & 4) {
        set_texture(&p, fifo[2]);
        gpu.clut = fifo[2] >> 16;
        at = 3;
    }
    switch (op >> 3 & 3) {
    case 0: w = fifo[at] & 0x3FF; h = fifo[at] >> 16 & 0x1FF; break;
    case 1: w = h = 1; break;
    case 2: w = h = 8; break;
    default: w = h = 16; break;
    }
    gpu_primitives++;
    if (w > 0 && h > 0)
        draw_rectangle(&p, w, h, draw_flags(op));
}

static void line_point(u32 colour, u32 place)
{
    struct GpuPoint p = { 0 };

    set_colour(&p, colour);
    set_place(&p, place);
    if (line_open)
        draw_line(&line_last, &p, (line_command >> 24 & 2 ? DRAW_BLEND : 0) | (line_command >> 24 & 16 ? DRAW_SMOOTH : 0));
    line_open = 1;
    line_last = p;
}

static int length_of(u32 word)
{
    u32 op = word >> 24;

    switch (op >> 5) {
    case 0: return op == 2 ? 3 : 1;
    case 1: return (op & 8 ? 4 : 3) * (1 + (op >> 2 & 1)) + (op & 16 ? (op & 8 ? 4 : 3) : 1);
    case 2: return op & 16 ? 4 : 3;
    case 3: return 2 + (op >> 2 & 1) + ((op >> 3 & 3) == 0);
    case 4: return 4;
    case 5: case 6: return 3;
    default: return 1;
    }
}

static void environment(u32 word)
{
    switch (word >> 24) {
    case 0xE1: gpu.page = word & 0x3FFF; break;
    case 0xE2:
        gpu.window_mask_x = (u8)((word & 31) * 8);
        gpu.window_mask_y = (u8)((word >> 5 & 31) * 8);
        gpu.window_x = (u8)((word >> 10 & 31) * 8);
        gpu.window_y = (u8)((word >> 15 & 31) * 8);
        break;
    case 0xE3: gpu.left = word & 0x3FF; gpu.top = word >> 10 & 0x1FF; break;
    case 0xE4: gpu.right = word & 0x3FF; gpu.bottom = word >> 10 & 0x1FF; break;
    case 0xE5: offset_x = sign11(word); offset_y = sign11(word >> 11); break;
    case 0xE6: gpu.mask_set = word & 1; gpu.mask_check = word >> 1 & 1; break;
    }
}

static void execute(void)
{
    u32 word = fifo[0];
    u32 op = word >> 24;
    s32 x, y;

    switch (op >> 5) {
    case 0:
        if (op == 2) {
            u16 colour = (u16)((word >> 3 & 31) | (word >> 11 & 31) << 5 | (word >> 19 & 31) << 10);

            draw_fill(fifo[1] & 0x3F0, fifo[1] >> 16 & 0x1FF, (s32)((fifo[2] & 0x3FF) + 15) & ~15, fifo[2] >> 16 & 0x1FF, colour);
        } else if (op == 0x1F) {
            irq_bit = 1;
            hw_irq(IRQ_GPU);
        }
        break;
    case 1:
        if (fifo == queue && draw_polygon(fifo, offset_x, offset_y))
            gpu_primitives++;
        else
            polygon();
        break;
    case 2:
        gpu_primitives++;
        line_command = word;
        line_open = 0;
        line_point(word, fifo[1]);
        line_point(op & 16 ? fifo[2] : word, fifo[op & 16 ? 3 : 2]);
        line_open = op >> 3 & 1;
        break;
    case 3: rectangle(); break;
    case 4: {
        s32 from_x = fifo[1] & 0x3FF, from_y = fifo[1] >> 16 & 0x1FF;
        s32 to_x = fifo[2] & 0x3FF, to_y = fifo[2] >> 16 & 0x1FF;
        s32 w = (s32)((fifo[3] - 1) & 0x3FF) + 1, h = (s32)((fifo[3] >> 16) - 1 & 0x1FF) + 1;

        if (draw_copy(from_x, from_y, to_x, to_y, w, h))
            break;
        draw_vram_read(from_x, from_y, w, h);
        for (y = 0; y < h; y++) {
            u16 row[1024];

            for (x = 0; x < w; x++)
                row[x] = vram[(from_y + y & 511) << 10 | (from_x + x & 1023)];
            for (x = 0; x < w; x++)
                vram[(to_y + y & 511) << 10 | (to_x + x & 1023)] = row[x] | (u16)(gpu.mask_set << 15);
        }
        draw_vram_written(to_x, to_y, w, h);
        break;
    }
    case 5:
    case 6:
        x = fifo[1] & 0x3FF;
        y = fifo[1] >> 16 & 0x1FF;
        if (op >> 5 == 5) {
            in.x = x; in.y = y;
            in.w = (s32)((fifo[2] - 1) & 0x3FF) + 1;
            in.h = (s32)((fifo[2] >> 16) - 1 & 0x1FF) + 1;
            in.at_x = in.at_y = 0;
        } else {
            out.x = x; out.y = y;
            out.w = (s32)((fifo[2] - 1) & 0x3FF) + 1;
            out.h = (s32)((fifo[2] >> 16) - 1 & 0x1FF) + 1;
            out.at_x = out.at_y = 0;
            draw_vram_read(out.x, out.y, out.w, out.h);
        }
        break;
    case 7: environment(word); break;
    }
}

static void put_pixel(u16 colour)
{
    if (in.w == 0)
        return;
    vram[(in.y + in.at_y & 511) << 10 | (in.x + in.at_x & 1023)] = colour | (u16)(gpu.mask_set << 15);
    if (++in.at_x == in.w) {
        in.at_x = 0;
        if (++in.at_y == in.h) {
            draw_vram_written(in.x, in.y, in.w, in.h);
            in.w = 0;
        }
    }
}

void gp0(u32 word)
{
    if (in.w != 0) {
        put_pixel((u16)word);
        put_pixel((u16)(word >> 16));
        return;
    }
    if (line_open) {
        static u32 colour;
        static int has_colour;

        if ((word & 0xF000F000) == 0x50005000 && !has_colour) {
            line_open = 0;
        } else if ((line_command >> 24 & 16) && !has_colour) {
            colour = word;
            has_colour = 1;
        } else {
            line_point(has_colour ? colour : line_command, word);
            has_colour = 0;
        }
        return;
    }
    if (have == 0)
        need = length_of(word);
    queue[have++] = word;
    if (have == need) {
        have = 0;
        execute();
    }
}

void gpu_dma_list(u32 address)
{
    static u8 lengths[256];
    const u8* const memory = ram;
    int limit = 0x100000;
    u32 i;

    if (lengths[0] == 0)
        for (i = 0; i < 256; i++)
            lengths[i] = (u8)length_of(i << 24);
    cpu.where |= 2;
    do {
        const u32* words = (const u32*)(memory + (address & 0x1FFFFC));
        const u32 header = words[0];
        const u32 count = header >> 24;

        // Most entries are empty.
        if (count != 0) {
            // The list jumps around in memory: have the next command on its way.
            __builtin_prefetch(memory + (header & 0x1FFFFC));
            __builtin_prefetch(memory + (header & 0x1FFFFC) + 32);
            i = 1;
            // Whole commands straight from memory.
            if ((address & 0x1FFFFC) + count * 4 < RAM_SIZE) {
                while (i <= count && have == 0 && in.w == 0 && !line_open) {
                    const u32 op = words[i] >> 24;
                    const u32 length = lengths[op];

                    if (i + length > count + 1)
                        break;
                    if (op >> 5 == 1 && draw_polygon(words + i, offset_x, offset_y)) {
                        gpu_primitives++;
                    } else {
                        fifo = words + i;
                        execute();
                        fifo = queue;
                    }
                    i += length;
                }
            }
            for (; i <= count; i++)
                gp0(*(const u32*)(memory + (address + i * 4 & 0x1FFFFC)));
        }
        address = header;
    } while (!(address & 0x800000) && --limit != 0);
    cpu.where &= ~2u;
}

static void display(void)
{
    static const s32 widths[] = { 256, 320, 512, 640 };

    gpu.show_w = display_mode & 0x40 ? 368 : widths[display_mode & 3];
    gpu.show_h = (range_y2 - range_y1) * ((display_mode & 0x24) == 0x24 ? 2 : 1);
    gpu.deep = display_mode >> 4 & 1;
}

void gp1(u32 word)
{
    switch (word >> 24) {
    case 0x00:
        have = 0;
        in.w = out.w = 0;
        line_open = 0;
        memset(&gpu, 0, sizeof(gpu));
        dma_direction = irq_bit = display_mode = 0;
        range_y1 = 16;
        range_y2 = 256;
        display();
        break;
    case 0x01: have = 0; in.w = 0; line_open = 0; break;
    case 0x02: irq_bit = 0; break;
    case 0x03: gpu.show = !(word & 1); break;
    case 0x04: dma_direction = word & 3; break;
    case 0x05: gpu.show_x = word & 0x3FF; gpu.show_y = word >> 10 & 0x1FF; break;
    case 0x07: range_y1 = word & 0x3FF; range_y2 = word >> 10 & 0x3FF; display(); break;
    case 0x08: display_mode = word & 0xFF; display(); break;
    case 0x10:
        switch (word & 7) {
        case 2: read_latch = gpu.window_mask_x / 8u | gpu.window_mask_y / 8u << 5 | gpu.window_x / 8u << 10 | gpu.window_y / 8u << 15; break;
        case 3: read_latch = (u32)(gpu.left | gpu.top << 10); break;
        case 4: read_latch = (u32)(gpu.right | gpu.bottom << 10); break;
        case 5: read_latch = (u32)((offset_x & 0x7FF) | (offset_y & 0x7FF) << 11); break;
        case 7: read_latch = 2; break;
        }
        break;
    }
}

u32 gpu_read(void)
{
    u32 value = 0;
    int i;

    if (out.w == 0)
        return read_latch;
    for (i = 0; i < 2 && out.w != 0; i++) {
        value |= (u32)vram[(out.y + out.at_y & 511) << 10 | (out.x + out.at_x & 1023)] << (i * 16);
        if (++out.at_x == out.w) {
            out.at_x = 0;
            if (++out.at_y == out.h)
                out.w = 0;
        }
    }
    return value;
}

u32 gpu_status(void)
{
    // Lines alternate; code waiting for the beam only needs it to move.
    u32 odd = (u32)(hw_now() / 2157) & 1;
    u32 status = (gpu.page & 0x7FF) | (u32)gpu.mask_set << 11 | (u32)gpu.mask_check << 12 | 0x2000;

    status |= (display_mode & 0x3F) << 17 | (display_mode >> 6 & 1) << 16 | (u32)!gpu.show << 23 | irq_bit << 24;
    status |= 0x14000000 | (out.w != 0 ? 0x08000000 : 0) | dma_direction << 29 | odd << 31;
    status |= (dma_direction == 0 ? 0 : 1u) << 25;
    if (display_mode & 0x20 && hw_frames & 1)
        status &= ~0x2000u;
    return status;
}

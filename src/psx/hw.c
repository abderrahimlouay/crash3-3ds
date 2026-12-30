// Clock, interrupts, timers and DMA.
#include "psx.h"
#include "recomp.h"

#include <stdio.h>
#include <string.h>

// PAL: 314 lines of 2157 cycles, about 50 a second.
#define LINE_CYCLES 2157
#define LINES 314
#define FRAME_CYCLES (LINE_CYCLES * LINES)

#define NEVER UINT64_MAX

u32 hw_frames;
u32 irq_status, irq_mask;
static u64 deadline; // the time when cpu.left reaches 0
static u64 due[EVENT_COUNT];

static struct {
    u32 mode, target;
    u64 base; // time at which it counted 0
    u32 held; // value while stopped
    u64 due; // when it next interrupts
} timers[3];

static struct {
    u32 address, block, control;
} dma[7];
static u32 dma_control, dma_irq;
static u32 dma_done; // channels to report as finished

u64 hw_now(void) { return deadline - (u64)(s64)cpu.left; }

static void set_deadline(void)
{
    u64 now = hw_now();
    u64 first = now + 1000000;
    int i;

    for (i = 0; i < EVENT_COUNT; i++)
        first = due[i] < first ? due[i] : first;
    if ((irq_status & irq_mask) && (cpu.sr & 0x401) == 0x401)
        first = now;
    if (first < now)
        first = now;
    deadline = first;
    cpu.left = (s32)(first - now);
}

void hw_check_soon(void) { set_deadline(); }

void hw_schedule(enum Event event, u32 cycles)
{
    due[event] = hw_now() + cycles;
    set_deadline();
}

void hw_cancel(enum Event event) { due[event] = NEVER; }

void hw_irq(enum Irq irq)
{
    irq_status |= 1u << irq;
    set_deadline();
}

void hw_init(void)
{
    int i;

    for (i = 0; i < EVENT_COUNT; i++)
        due[i] = NEVER;
    deadline = 0;
    cpu.left = 0;
    dma_control = 0x07654321;
    due[EVENT_VBLANK] = FRAME_CYCLES;
}

// ---- timers

static u32 timer_rate(int i) // cycles per count
{
    u32 source = timers[i].mode >> 8 & 3;

    if (i == 0 && (source & 1))
        return 5; // dot clock at 320 pixels, roughly
    if (i == 1 && (source & 1))
        return LINE_CYCLES;
    if (i == 2 && (source & 2))
        return 8;
    return 1;
}

static u32 timer_value(int i)
{
    const u64 cycles = hw_now() - timers[i].base;
    const u32 rate = timer_rate(i);
    u64 count;

    // The 3DS divides slowly, 64 bits even more so.
    if (rate == 1)
        count = cycles;
    else if (rate == 8)
        count = cycles >> 3;
    else
        count = cycles >> 32 == 0 ? (u32)cycles / rate : cycles / rate;

    if ((timers[i].mode & 8) && timers[i].target != 0)
        return count <= timers[i].target ? (u32)count : count >> 32 == 0 ? (u32)count % (timers[i].target + 1) : (u32)(count % (timers[i].target + 1));
    return (u32)(count & 0xFFFF);
}

static void timer_plan(void)
{
    u64 now = hw_now();
    u64 first = NEVER;
    int i;

    for (i = 0; i < 3; i++) {
        u32 mode = timers[i].mode;
        u32 value, goal;

        if (!(mode & 0x30))
            continue;
        value = timer_value(i);
        goal = (mode & 0x10) && timers[i].target > value ? timers[i].target : (mode & 0x20) || !(mode & 8) ? 0x10000 + ((mode & 0x20) ? 0 : timers[i].target) : timers[i].target * 2 + 1;
        // From when the count began, so being late does not add up.
        timers[i].due = timers[i].base + ((now - timers[i].base) / timer_rate(i) + (goal - value)) * timer_rate(i);
        if (timers[i].due < first)
            first = timers[i].due;
    }
    due[EVENT_TIMER] = first;
    set_deadline();
}

static void timer_event(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        u32 mode = timers[i].mode;

        if (!(mode & 0x30))
            continue;
        // Recompiled code looks at the time seldom: this may well be late.
        if (timers[i].due <= hw_now()) {
            irq_status |= 1u << (IRQ_TIMER0 + i);
            if (!(mode & 0x40))
                timers[i].mode &= ~0x30u;
        }
    }
    timer_plan();
}

// ---- DMA

static void dma_update_irq(void)
{
    u32 before = dma_irq >> 31;
    u32 active = (dma_irq >> 24 & 0x7F) != 0 && (dma_irq >> 23 & 1);

    dma_irq = (dma_irq & 0x7FFFFFFF) | (((dma_irq >> 15 & 1) || active) ? 0x80000000 : 0);
    if (!before && (dma_irq >> 31))
        hw_irq(IRQ_DMA);
}

static void dma_event(void)
{
    int i;
    u32 done = dma_done;

    dma_done = 0;
    for (i = 0; i < 7; i++) {
        if (done >> i & 1) {
            dma[i].control &= ~0x01000000u;
            if (dma_irq >> (16 + i) & 1)
                dma_irq |= 1u << (24 + i);
        }
    }
    dma_update_irq();
}

static void dma_start(int i)
{
    u32 address = dma[i].address & 0x1FFFFC;
    u32 sync = dma[i].control >> 9 & 3;
    u32 words = sync == 0 ? (dma[i].block & 0xFFFF ? dma[i].block & 0xFFFF : 0x10000) : (dma[i].block & 0xFFFF) * (dma[i].block >> 16);
    int from_ram = dma[i].control & 1;
    u32 n;

    dma[i].control &= ~0x10000000u;
    switch (i) {
    case 2:
        if (sync == 2) {
            gpu_dma_list(address);
            words = 300;
            dma[i].address = 0xFFFFFF;
        } else if (from_ram) {
            for (n = 0; n < words; n++)
                gp0(*(u32*)(ram + (address + n * 4 & 0x1FFFFC)));
        } else {
            for (n = 0; n < words; n++)
                *(u32*)(ram + (address + n * 4 & 0x1FFFFC)) = gpu_read();
        }
        break;
    case 3:
        cd_dma(address, words);
        break;
    case 4:
        spu_dma(address, words, from_ram);
        break;
    case 6:
        for (n = 0; n < words; n++, address -= 4)
            *(u32*)(ram + (address & 0x1FFFFC)) = n == words - 1 ? 0xFFFFFF : (address - 4) & 0x1FFFFC;
        break;
    default:
        fprintf(stderr, "DMA channel %d is not there\n", i);
    }
    if (sync == 1) {
        dma[i].address += words * 4;
        dma[i].block &= 0xFFFF;
    }
    if (i == 6) { // the CPU does not run meanwhile
        cpu.left -= (s32)words;
        dma_done |= 1u << i;
        dma_event();
    } else {
        dma_done |= 1u << i;
        hw_schedule(EVENT_DMA, words + 50);
    }
}

// ---- time

static void vblank(void)
{
    due[EVENT_VBLANK] += FRAME_CYCLES;
    hw_frames++;
    irq_status |= 1u << IRQ_VBLANK;
    host_vblank();
}

void hw_run(void)
{
    VERIFY_STOP();
    u64 now = hw_now();

#define DUE(event) (due[event] <= now && (due[event] = NEVER, 1))
    if (due[EVENT_VBLANK] <= now)
        vblank();
    if (DUE(EVENT_CD))
        cd_event();
    if (DUE(EVENT_CD_READ))
        cd_read_event();
    if (DUE(EVENT_SIO))
        sio_event();
    if (DUE(EVENT_DMA))
        dma_event();
    if (DUE(EVENT_TIMER))
        timer_event();
    set_deadline();
    if ((irq_status & irq_mask) && (cpu.sr & 0x401) == 0x401)
        bios_interrupt();
    set_deadline();
}

// ---- registers

u32 io_read(u32 address, int size)
{
    VERIFY_STOP();
    u32 a = address & 0x1FFFFFFF;
    int shift = (a & 3) * 8;

    if (a >= 0x1F801C00 && a < 0x1F802000)
        return size == 4 ? spu_read(a) | spu_read(a + 2) << 16 : size == 2 ? spu_read(a) : spu_read(a & ~1u) >> (a & 1) * 8 & 255;
    if (a >= 0x1F801800 && a < 0x1F801804)
        return size == 1 ? cd_read(a) : cd_read(a) | cd_read(a) << 8 | (size == 4 ? cd_read(a) << 16 | cd_read(a) << 24 : 0);
    if (a >= 0x1F801040 && a < 0x1F801050)
        return sio_read(a, size);
    if (a >= 0x1F801080 && a < 0x1F8010F0) {
        int i = a >> 4 & 7;

        return ((a & 12) == 0 ? dma[i].address : (a & 12) == 4 ? dma[i].block : dma[i].control) >> shift;
    }
    if (a >= 0x1F801100 && a < 0x1F801130) {
        int i = a >> 4 & 3;
        u32 mode = timers[i].mode;

        if ((a & 12) == 0)
            return timer_value(i);
        if ((a & 12) == 8)
            return timers[i].target;
        timers[i].mode &= ~0x1800u;
        return mode | 0x400;
    }
    switch (a & ~3u) {
    case 0x1F801070: return irq_status >> shift;
    case 0x1F801074: return irq_mask >> shift;
    case 0x1F8010F0: return dma_control >> shift;
    case 0x1F8010F4: return dma_irq >> shift;
    case 0x1F801810: return gpu_read();
    case 0x1F801814: return gpu_status();
    default: return a < 0x1F801000 || a >= 0x1F803000 ? (a >= 0x1FC00000 ? 0 : 0xFFFFFFFF) : 0;
    }
}

void io_write(u32 address, u32 value, int size)
{
    VERIFY_STOP();
    u32 a = address & 0x1FFFFFFF;

    if (a >= 0x1F801C00 && a < 0x1F802000) {
        spu_write(a & ~1u, value & 0xFFFF);
        if (size == 4)
            spu_write(a + 2, value >> 16);
        return;
    }
    if (a >= 0x1F801800 && a < 0x1F801804) {
        cd_write(a, value & 255);
        return;
    }
    if (a >= 0x1F801040 && a < 0x1F801050) {
        sio_write(a, value);
        return;
    }
    if (a >= 0x1F801080 && a < 0x1F8010F0) {
        int i = a >> 4 & 7;

        switch (a & 15) {
        case 0: dma[i].address = value & 0xFFFFFF; break;
        case 4: dma[i].block = size == 4 ? value : (dma[i].block & 0xFFFF0000) | (value & 0xFFFF); break;
        case 6: dma[i].block = (dma[i].block & 0xFFFF) | value << 16; break;
        case 8:
            dma[i].control = value;
            if ((value & 0x01000000) && ((value & 0x10000000) || (value >> 9 & 3)))
                dma_start(i);
            break;
        }
        return;
    }
    if (a >= 0x1F801100 && a < 0x1F801130) {
        int i = a >> 4 & 3;

        value &= 0xFFFF;
        if ((a & 12) == 0) {
            timers[i].base = hw_now() - (u64)value * timer_rate(i);
        } else if ((a & 12) == 4) {
            timers[i].mode = value & 0x3FF;
            timers[i].base = hw_now();
        } else {
            timers[i].target = value;
        }
        timer_plan();
        return;
    }
    switch (a) {
    case 0x1F801070: irq_status &= value; break;
    case 0x1F801074: irq_mask = value & 0x7FF; set_deadline(); break;
    case 0x1F8010F0: dma_control = value; break;
    case 0x1F8010F4:
        dma_irq = (dma_irq & 0x7F000000 & ~value) | (value & 0xFF803F) | (dma_irq & 0x80000000);
        dma_update_irq();
        break;
    case 0x1F8010F6:
        dma_irq = (dma_irq & 0x7F00FFFF & ~(value << 16)) | (value << 16 & 0xFF0000) | (dma_irq & 0x80000000);
        dma_update_irq();
        break;
    case 0x1F801810: gp0(value); break;
    case 0x1F801814: gp1(value); break;
    }
}

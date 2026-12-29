// Plays the game in the interpreter and, at the first calls of each recompiled
// function, runs it both ways from the same state and compares the results.
#include "../psx/recomp_code.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int verify_find, verify_running;
static jmp_buf out;
static u8 before[RAM_SIZE], expected[RAM_SIZE];
static u8 before_pad[1024], expected_pad[1024];
static u8 tried[0x80000];
static unsigned checked, wrong, skipped;
static u8 seen[0x80000];

void verify_abort(void) { longjmp(out, 1); }

static void check(u32 pc, recomp_function function)
{
    struct Cpu start = cpu, good;
    u32 stop = cpu.r[31], at = pc;
    u64 count = cpu_interpreted;
    int i;

    memcpy(before, ram, RAM_SIZE);
    memcpy(before_pad, scratchpad, 1024);
    verify_running = 1;
    if (setjmp(out) == 0) {
        cpu.left = 100000000;
        verify_find = 0;
        do {
            if (at < 0x100)
                verify_abort();
            at = cpu_interpret(at, stop);
        } while (at != stop);
        good = cpu;
        memcpy(expected, ram, RAM_SIZE);
        memcpy(expected_pad, scratchpad, 1024);
        cpu = start;
        cpu.left = 100000000;
        memcpy(ram, before, RAM_SIZE);
        memcpy(scratchpad, before_pad, 1024);
        verify_find = 1;
        // Code that borrows sp makes recomp_call leave early; go on as callers do.
        at = recomp_call(pc, stop);
        for (i = 0; at != stop && i < 100000; i++)
            at = recomp_call(at, stop);
        checked++;
        if (at != stop || memcmp(cpu.r, good.r, sizeof(good.r)) || cpu.hi != good.hi || cpu.lo != good.lo || memcmp(cpu.gte_d, good.gte_d, 256) || memcmp(ram, expected, RAM_SIZE) || memcmp(scratchpad, expected_pad, 1024)) {
            wrong++;
            tried[(pc & 0x1FFFFF) >> 2] = 255;
            printf("%08x differs (frame %u, %llu instructions, returned to %08x):", pc, hw_frames, (unsigned long long)(cpu_interpreted - count), at);
            for (i = 1; i < 32; i++)
                if (cpu.r[i] != good.r[i])
                    printf(" r%d %x/%x", i, cpu.r[i], good.r[i]);
            for (i = 0; i < 32; i++)
                if (cpu.gte_d[i] != good.gte_d[i] || cpu.gte_c[i] != good.gte_c[i])
                    printf(" gte%d", i);
            for (i = 0; i < RAM_SIZE; i += 4)
                if (memcmp(ram + i, expected + i, 4)) {
                    printf(" ram %x: %x/%x", i, *(u32*)(ram + i), *(u32*)(expected + i));
                    break;
                }
            printf("\n");
        }
    } else {
        skipped++;
    }
    verify_running = 0;
    verify_find = 0;
    cpu = start;
    memcpy(ram, before, RAM_SIZE);
    memcpy(scratchpad, before_pad, 1024);
}

static void report(void) { printf("%u checked, %u wrong, %u not checkable\n", checked, wrong, skipped); }

void verify_run(u32 pc)
{
    int samples = getenv("SAMPLES") != NULL ? atoi(getenv("SAMPLES")) : 3;

    atexit(report);
    for (;;) {
        recomp_function function;

        verify_find = 1;
        function = recomp_find(pc);
        verify_find = 0;
        // Joined assembly routines do not stop at returns inside their group.
        if (function != NULL && recomp_is_start(pc) && pc != cpu.r[31] && !(cpu.r[31] >= 0x80038C00 && cpu.r[31] < 0x80045800)) {
            u8* n = &tried[(pc & 0x1FFFFF) >> 2];
            u8* calls = &seen[(pc & 0x1FFFFF) >> 2];

            // Spread out: the 1st, 2nd, 4th, 8th... call.
            if (*n < samples && ++*calls >= (1 << *n) && *n < 7) {
                *calls = 0;
                ++*n;
                check(pc, function);
            }
        }
        // Up to the next place that could be a function.
        verify_find = 1;
        if (pc == 0xA0 || pc == 0xB0 || pc == 0xC0) {
            verify_find = 0;
            pc = cpu_bios(pc);
        } else {
            pc = verify_step(pc);
        }
    }
}

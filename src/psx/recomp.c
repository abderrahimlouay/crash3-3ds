#include "recomp.h"

#include <stdlib.h>

recomp_function* recomp_table;
u32 recomp_start, recomp_size;

void recomp_init(void)
{
    unsigned i;
    u32 low = 0xFFFFFFFF;
    u32 high = 0;

    for (i = 0; i < recomp_entry_count; i++) {
        low = recomp_entries[i].address < low ? recomp_entries[i].address : low;
        high = recomp_entries[i].address > high ? recomp_entries[i].address : high;
    }
    if (recomp_entry_count == 0)
        return;
    recomp_table = calloc((high - low) / 4 + 1, sizeof(*recomp_table));
    if (recomp_table == NULL)
        cpu_fatal("out of memory");
    for (i = 0; i < recomp_entry_count; i++)
        recomp_table[(recomp_entries[i].address - low) / 4] = recomp_entries[i].function;
    recomp_start = low;
    recomp_size = high - low + 4;
}

u32 recomp_call(u32 pc, u32 stop)
{
    u32 stack = cpu.r[29];

    // Until it is back, or has left for a caller further up.
    while (pc != stop && (s32)(cpu.r[29] - stack) <= 0) {
        recomp_function function = recomp_find(pc);

        if (function != NULL)
            pc = recomp_enter(pc, function);
        else if (pc == 0xA0 || pc == 0xB0 || pc == 0xC0)
            pc = cpu_bios(pc);
        else
            pc = cpu_interpret(pc, stop);
    }
    return pc;
}

#ifdef VERIFY
int recomp_is_start(u32 pc)
{
    // The table lists every entry; a function's own start is named in starts.
    unsigned low = 0, high = recomp_start_count;

    while (low < high) {
        unsigned middle = (low + high) / 2;

        if (recomp_starts[middle] == pc)
            return 1;
        if (recomp_starts[middle] < pc)
            low = middle + 1;
        else
            high = middle;
    }
    return 0;
}
#endif

#ifdef __arm__
__asm__(".text\n.arm\n.align 2\n.global recomp_enter\n.type recomp_enter, %function\n"
        "recomp_enter:\n"
        "    push {r4, r8, r9, lr}\n"
        "    ldr r8, =ram\n"
        "    ldr r8, [r8]\n"
        "    ldr r9, =cpu\n"
        "    blx r1\n"
        "    pop {r4, r8, r9, pc}\n"
        ".ltorg\n");
#endif

u32 slow_read8(u32 base, s32 offset) { return read8(base + (u32)offset); }
u32 slow_read16(u32 base, s32 offset) { return read16(base + (u32)offset); }
u32 slow_read32(u32 base, s32 offset) { return read32(base + (u32)offset); }
void slow_write8(u32 base, s32 offset, u32 value) { write8(base + (u32)offset, value); }
void slow_write16(u32 base, s32 offset, u32 value) { write16(base + (u32)offset, value); }
void slow_write32(u32 base, s32 offset, u32 value) { write32(base + (u32)offset, value); }

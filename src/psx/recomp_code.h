// Included by the generated code.
#ifndef RECOMP_CODE_H
#define RECOMP_CODE_H

#include "recomp.h"

#define R(n) cpu.r[n]
#define READ8 read8
#define READ16 read16
#define READ32 read32
#define WRITE8 write8
#define WRITE16 write16
#define WRITE32 write32

// Calls code at a computed address, which should come back to stop.
u32 recomp_call(u32 pc, u32 stop);

static inline void recomp_break(u32 pc) { cpu_fatal("break at %08x", pc); }

// A jump to a computed address: system calls return to their caller at once.
static inline u32 recomp_jump(u32 pc)
{
    return pc == 0xA0 || pc == 0xB0 || pc == 0xC0 ? cpu_bios(pc) : pc;
}

#endif

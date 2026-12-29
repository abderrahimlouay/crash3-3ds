// Included by the generated code.
#ifndef RECOMP_CODE_H
#define RECOMP_CODE_H

#include "recomp.h"

#define R(n) cpu.r[n]
// Each function keeps the address of RAM in m. The compiler must not know what it
// is: it would merge the game's addresses into it, and a 3dsx cannot hold pointers
// that far outside of the program (see tools/check3dsx.py).
#define MEMORY u8* m = ram; __asm__("" : "+r"(m))

static inline u8* recomp_direct(u8* m, u32 address)
{
    u32 physical = address & 0x1FFFFFFF;

    if (physical < 0x800000)
        return m + (physical & (RAM_SIZE - 1));
    if ((physical & ~0x3FFu) == 0x1F800000)
        return m + RAM_SIZE + 16 + (physical & 0x3FF);
    return NULL;
}

#define RECOMP_ACCESS(bits)                                                                         \
    static inline u##bits recomp_read##bits(u8* m, u32 address)                                     \
    {                                                                                               \
        const u8* at = recomp_direct(m, address);                                                   \
        return at != NULL ? *(const u##bits*)at : (u##bits)io_read(address, bits / 8);              \
    }                                                                                               \
    static inline void recomp_write##bits(u8* m, u32 address, u32 value)                            \
    {                                                                                               \
        u8* at = recomp_direct(m, address);                                                         \
        if (at != NULL)                                                                             \
            *(u##bits*)at = (u##bits)value;                                                         \
        else                                                                                        \
            io_write(address, value, bits / 8);                                                     \
    }
RECOMP_ACCESS(8)
RECOMP_ACCESS(16)
RECOMP_ACCESS(32)

#define READ8(address) recomp_read8(m, address)
#define READ16(address) recomp_read16(m, address)
#define READ32(address) recomp_read32(m, address)
#define WRITE8(address, value) recomp_write8(m, address, value)
#define WRITE16(address, value) recomp_write16(m, address, value)
#define WRITE32(address, value) recomp_write32(m, address, value)

// Calls code at a computed address, which should come back to stop.
u32 recomp_call(u32 pc, u32 stop);

static inline void recomp_break(u32 pc) { cpu_fatal("break at %08x", pc); }

// A jump to a computed address: system calls return to their caller at once.
static inline u32 recomp_jump(u32 pc)
{
    return pc == 0xA0 || pc == 0xB0 || pc == 0xC0 ? cpu_bios(pc) : pc;
}

#endif

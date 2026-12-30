// Included by the generated code only.
#ifndef RECOMP_CODE_H
#define RECOMP_CODE_H

#include "recomp.h"

// The address of RAM must be hidden from the compiler: it would merge the game's
// addresses into it, and a 3dsx cannot hold pointers that far outside of the
// program (see tools/check3dsx.py).
#ifdef __arm__
register u8* recomp_ram __asm__("r8");
register struct Cpu* recomp_cpu __asm__("r9");
#define cpu (*recomp_cpu)
#define M recomp_ram
#define MEMORY
#else
#define MEMORY u8* M = ram
#endif

#define R(n) cpu.r[n]
#ifdef __arm__
#define PROFILE(address) (cpu.where = (address))
#else
#define PROFILE(address) ((void)0)
#endif
// The offset is added last: accesses around one address then share the work, and
// ARM adds it for free. There is room before and after the window for it.
#define WINDOW(base, offset) (M + ((base) & 0xFFFFFF) + (offset))

#if defined(__arm__) || defined(NDEBUG)
#define CHECK(base, offset) ((void)0)
#else
// Code taken for not using the hardware's registers must not.
#define CHECK(base, offset)                                                                         \
    do {                                                                                            \
        u32 at_ = (base) + (u32)(offset) & 0x1FFFFFFF;                                                           \
        if (at_ >= RAM_SIZE && (at_ & ~0x3FFu) != 0x1F800000)                                       \
            cpu_fatal("%s is not in HARDWARE but uses %08x", __func__, (base) + (u32)(offset));     \
        if (((base) & 0xFFFFFF) + (u32)(offset) != ((base) + (u32)(offset) & 0xFFFFFF))             \
            cpu_fatal("%s: %08x %d", __func__, base, offset);                                       \
    } while (0)
#endif

#define FAST_ACCESS(bits)                                                                           \
    static inline u32 fast_read##bits(u8* M, u32 base, s32 offset)                                  \
    {                                                                                               \
        CHECK(base, offset);                                                                        \
        return *(const u##bits*)WINDOW(base, offset);                                               \
    }                                                                                               \
    static inline void fast_write##bits(u8* M, u32 base, s32 offset, u32 value)                     \
    {                                                                                               \
        CHECK(base, offset);                                                                        \
        *(u##bits*)WINDOW(base, offset) = (u##bits)value;                                           \
    }
#ifdef __arm__
#undef M
#endif
FAST_ACCESS(8)
FAST_ACCESS(16)
FAST_ACCESS(32)

static inline u32 merge_left(u32 word, u32 address, u32 old)
{
    u32 shift = (address & 3) * 8;

    return (old & 0xFFFFFFu >> shift) | word << (24 - shift);
}

static inline u32 merge_right(u32 word, u32 address, u32 old)
{
    u32 shift = (address & 3) * 8;

    return (old & 0xFFFFFF00u << (24 - shift)) | word >> shift;
}
#ifdef __arm__
#define M recomp_ram
#endif

#define READ8(base, offset) fast_read8(M, base, offset)
#define READ16(base, offset) fast_read16(M, base, offset)
#define READ32(base, offset) fast_read32(M, base, offset)
#define READ_LEFT(base, offset, old) merge_left(fast_read32(M, (base) + (offset) & ~3u, 0), (base) + (offset), old)
#define READ_RIGHT(base, offset, old) merge_right(fast_read32(M, (base) + (offset) & ~3u, 0), (base) + (offset), old)
#define WRITE8(base, offset, value) fast_write8(M, base, offset, value)
#define WRITE16(base, offset, value) fast_write16(M, base, offset, value)
#define WRITE32(base, offset, value) fast_write32(M, base, offset, value)
#define WRITE_LEFT(base, offset, value) write_left((base) + (offset), value)
#define WRITE_RIGHT(base, offset, value) write_right((base) + (offset), value)

// Functions that use the hardware's registers.
u32 slow_read8(u32 base, s32 offset);
u32 slow_read16(u32 base, s32 offset);
u32 slow_read32(u32 base, s32 offset);
void slow_write8(u32 base, s32 offset, u32 value);
void slow_write16(u32 base, s32 offset, u32 value);
void slow_write32(u32 base, s32 offset, u32 value);
#define slow_read_left(base, offset, old) read_left((base) + (offset), old)
#define slow_read_right(base, offset, old) read_right((base) + (offset), old)
#define slow_write_left WRITE_LEFT
#define slow_write_right WRITE_RIGHT

static inline void recomp_break(u32 pc) { cpu_fatal("break at %08x", pc); }

// A jump to a computed address: system calls return to their caller at once.
static inline u32 recomp_jump(u32 pc)
{
    return pc == 0xA0 || pc == 0xB0 || pc == 0xC0 ? cpu_bios(pc) : pc;
}

// The index is always known, so these become a load or a store.
static inline u32 recomp_mfc2(int i)
{
    switch (i) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11: return (u32)(s32)(s16)cpu.gte_d[i];
    case 7: case 16: case 17: case 18: case 19: return (u16)cpu.gte_d[i];
    case 15: return cpu.gte_d[14];
    case 28: case 29: return gte_read_data(i);
    default: return cpu.gte_d[i];
    }
}

static inline void recomp_mtc2(int i, u32 v)
{
    if (i == 15 || i >= 28)
        gte_write_data(i, v);
    else
        cpu.gte_d[i] = v;
}

static inline u32 recomp_cfc2(int i)
{
    switch (i) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30: return (u32)(s32)(s16)cpu.gte_c[i];
    default: return cpu.gte_c[i];
    }
}

static inline void recomp_ctc2(int i, u32 v)
{
    if (i == 31)
        gte_write_control(i, v);
    else
        cpu.gte_c[i] = v;
}

#endif

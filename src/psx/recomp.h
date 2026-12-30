// What recompiled code and the interpreter share.
#ifndef RECOMP_H
#define RECOMP_H

#include "psx.h"

// Runs from pc, which must be one of the function's entries, and returns where
// control went.
typedef u32 (*recomp_function)(u32 pc);

struct RecompEntry {
    u32 address;
    recomp_function function;
};
extern const struct RecompEntry recomp_entries[];
extern const unsigned recomp_entry_count;
extern const u32 recomp_starts[]; // functions, sorted
extern const unsigned recomp_start_count;

extern recomp_function* recomp_table; // by word of the main program, or NULL
extern u32 recomp_start, recomp_size;
void recomp_init(void);

#ifdef VERIFY
extern int verify_find; // 0 leaves everything to the interpreter
extern int verify_running;
_Noreturn void verify_abort(void);
void verify_run(u32 pc);
u32 verify_step(u32 pc); // interpret to the next recompiled address
int recomp_is_start(u32 pc);
#define VERIFY_STOP() do { if (verify_running) verify_abort(); } while (0)
#else
#define VERIFY_STOP() ((void)0)
#endif

static inline recomp_function recomp_find(u32 pc)
{
#ifdef VERIFY
    if (!verify_find)
        return NULL;
#endif
    u32 offset;

    offset = pc - recomp_start;
    return offset < recomp_size ? recomp_table[offset >> 2] : NULL;
}

// Calls code at a computed address, which should come back to stop.
u32 recomp_call(u32 pc, u32 stop);

#ifdef __arm__
// Recompiled code keeps two pointers in registers; this sets them.
u32 recomp_enter(u32 pc, recomp_function function);
#else
static inline u32 recomp_enter(u32 pc, recomp_function function) { return function(pc); }
#endif

static inline void recomp_div(u32 s, u32 t)
{
    if (t == 0) {
        cpu.lo = (s32)s < 0 ? 1 : 0xFFFFFFFF;
        cpu.hi = s;
    } else if (s == 0x80000000 && t == 0xFFFFFFFF) {
        cpu.lo = s;
        cpu.hi = 0;
    } else {
        cpu.lo = (u32)((s32)s / (s32)t);
        cpu.hi = (u32)((s32)s % (s32)t);
    }
}

static inline void recomp_divu(u32 s, u32 t)
{
    cpu.lo = t == 0 ? 0xFFFFFFFF : s / t;
    cpu.hi = t == 0 ? s : s % t;
}

static inline u32 recomp_mfc0(int index)
{
    return index == 12 ? cpu.sr : index == 13 ? cpu.cause : index == 14 ? cpu.epc : index == 15 ? 2 : 0;
}

static inline void recomp_mtc0(int index, u32 value)
{
    if (index == 12) {
        cpu.sr = value;
        hw_check_soon();
    } else if (index == 13) {
        cpu.cause = value;
    }
}

static inline void recomp_rfe(void)
{
    cpu.sr = (cpu.sr & ~15u) | (cpu.sr >> 2 & 15);
    hw_check_soon();
}

#endif

#include "psx.h"
#include "recomp.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

struct Cpu cpu;
u8* ram;

void mem_init(void)
{
    // Offsets from an address may point a little outside.
    ram = calloc(1, 0x10000 + MEMORY_SIZE + 0x10000);
    if (ram == NULL)
        cpu_fatal("not enough memory");
    ram += 0x10000;
}
u64 cpu_interpreted;

_Noreturn void cpu_fatal(const char* format, ...)
{
    char text[400];
    va_list args;
    int length;

    va_start(args, format);
    length = vsnprintf(text, 200, format, args);
    va_end(args);
    snprintf(text + length, 200, "\npc %08x ra %08x sp %08x frame %u", cpu.pc, cpu.r[31], cpu.r[29], hw_frames);
    host_fatal(text);
}

u32 read_left(u32 address, u32 old)
{
    u32 word = read32(address & ~3u);
    int shift = (address & 3) * 8;

    return shift == 24 ? word : (old & (0x00FFFFFFu >> shift)) | word << (24 - shift);
}

u32 read_right(u32 address, u32 old)
{
    u32 word = read32(address & ~3u);
    int shift = (address & 3) * 8;

    return shift == 0 ? word : (old & (0xFFFFFF00u << (24 - shift))) | word >> shift;
}

void write_left(u32 address, u32 value)
{
    int shift = (address & 3) * 8;

    address &= ~3u;
    write32(address, shift == 24 ? value : (read32(address) & (0xFFFFFF00u << shift)) | value >> (24 - shift));
}

void write_right(u32 address, u32 value)
{
    int shift = (address & 3) * 8;

    address &= ~3u;
    write32(address, shift == 0 ? value : (read32(address) & (0x00FFFFFFu >> (24 - shift))) | value << shift);
}

void cpu_run(u32 pc, u32 stop)
{
    while (pc != stop) {
        recomp_function function = recomp_find(pc);

        if (function != NULL)
            pc = recomp_enter(pc, function);
        else if (pc == 0xA0 || pc == 0xB0 || pc == 0xC0)
            pc = cpu_bios(pc);
        else
            pc = cpu_interpret(pc, stop);
    }
}

// Nothing is ever at this address, so only returning gets there.
#define CALL_RETURN 0xBFFFFFF0u

void cpu_call(u32 function)
{
    cpu.r[31] = CALL_RETURN;
    cpu_run(function, CALL_RETURN);
}

u32 cpu_interpret(u32 pc, u32 stop)
{
    u32* r = cpu.r;
    int load_reg = 0; // a load in the previous instruction, not visible yet
    u32 load_value = 0;
    u32 next = pc + 4;
    int first = 1;

    for (;;) {
        u32 op, address, target;
        int rs, rt, rd, new_reg = 0;
        u32 s, t, imm, new_value = 0;
        const u8* code;

        // Only leave between instructions, not in a delay slot.
        if (next == pc + 4 && load_reg == 0) {
            if (cpu.left <= 0) {
#ifdef VERIFY
                int find = verify_find;

                verify_find = 0;
#endif
                cpu.pc = pc;
                hw_run();
#ifdef VERIFY
                verify_find = find;
#endif
            }
            if (!first && (pc == stop || pc < 0x100 || recomp_find(pc) != NULL))
                return pc;
        }
        first = 0;
        code = mem_direct(pc);
        if (code == NULL || (pc & 3) || (pc & 0x1FFFFFFF) < 0x100)
            cpu_fatal("jump to %08x", pc);
        cpu.pc = pc;
        op = *(const u32*)code;
        pc = next;
        next = pc + 4;
        cpu.left -= 2;
        cpu_interpreted++;
        rs = op >> 21 & 31;
        rt = op >> 16 & 31;
        rd = op >> 11 & 31;
        s = r[rs];
        t = r[rt];
        imm = (u32)(s32)(s16)op;
        address = s + imm;
        target = pc + imm * 4;
        if (load_reg != 0) {
            r[load_reg] = load_value;
            load_reg = 0;
        }
#define SET(reg, value)                                                                             \
    do {                                                                                            \
        u32 result_ = (value);                                                                      \
        if ((reg) != 0)                                                                             \
            r[reg] = result_;                                                                       \
    } while (0)
#define LOAD(value) (new_value = (value), new_reg = rt)
        switch (op >> 26) {
        case 0:
            switch (op & 63) {
            case 0: SET(rd, t << (op >> 6 & 31)); break;
            case 2: SET(rd, t >> (op >> 6 & 31)); break;
            case 3: SET(rd, (u32)((s32)t >> (op >> 6 & 31))); break;
            case 4: SET(rd, t << (s & 31)); break;
            case 6: SET(rd, t >> (s & 31)); break;
            case 7: SET(rd, (u32)((s32)t >> (s & 31))); break;
            case 8: next = s; break;
            case 9: next = s; SET(rd, pc + 4); break;
            case 12: pc = cpu_syscall(pc); next = pc + 4; break;
            case 13: cpu_fatal("break %05x", op >> 6 & 0xFFFFF);
            case 16: SET(rd, cpu.hi); break;
            case 17: cpu.hi = s; break;
            case 18: SET(rd, cpu.lo); break;
            case 19: cpu.lo = s; break;
            case 24: { s64 p = (s64)(s32)s * (s32)t; cpu.lo = (u32)p; cpu.hi = (u32)(p >> 32); break; }
            case 25: { u64 p = (u64)s * t; cpu.lo = (u32)p; cpu.hi = (u32)(p >> 32); break; }
            case 26: recomp_div(s, t); break;
            case 27: recomp_divu(s, t); break;
            case 32: case 33: SET(rd, s + t); break;
            case 34: case 35: SET(rd, s - t); break;
            case 36: SET(rd, s & t); break;
            case 37: SET(rd, s | t); break;
            case 38: SET(rd, s ^ t); break;
            case 39: SET(rd, ~(s | t)); break;
            case 42: SET(rd, (s32)s < (s32)t); break;
            case 43: SET(rd, s < t); break;
            default: cpu_fatal("unknown instruction %08x", op);
            }
            break;
        case 1: {
            int taken = (rt & 1) ? (s32)s >= 0 : (s32)s < 0;

            if (rt & 16)
                r[31] = pc + 4;
            if (taken)
                next = target;
            break;
        }
        case 3: r[31] = pc + 4; // fall through
        case 2: next = (pc & 0xF0000000) | (op & 0x3FFFFFF) << 2; break;
        case 4: if (s == t) next = target; break;
        case 5: if (s != t) next = target; break;
        case 6: if ((s32)s <= 0) next = target; break;
        case 7: if ((s32)s > 0) next = target; break;
        case 8: case 9: SET(rt, address); break;
        case 10: SET(rt, (s32)s < (s32)imm); break;
        case 11: SET(rt, s < imm); break;
        case 12: SET(rt, s & (op & 0xFFFF)); break;
        case 13: SET(rt, s | (op & 0xFFFF)); break;
        case 14: SET(rt, s ^ (op & 0xFFFF)); break;
        case 15: SET(rt, op << 16); break;
        case 16:
            if (rs == 0) LOAD(recomp_mfc0(rd));
            else if (rs == 4) recomp_mtc0(rd, t);
            else if (rs == 16) recomp_rfe();
            break;
        case 18:
            if (rs & 16) gte_command(op);
            else if (rs == 0) LOAD(gte_read_data(rd));
            else if (rs == 2) LOAD(gte_read_control(rd));
            else if (rs == 4) gte_write_data(rd, t);
            else if (rs == 6) gte_write_control(rd, t);
            break;
        case 32: LOAD((u32)(s32)(s8)read8(address)); break;
        case 33: LOAD((u32)(s32)(s16)read16(address)); break;
        case 34: LOAD(read_left(address, r[rt])); break; // sees a load in flight
        case 35: LOAD(read32(address)); break;
        case 36: LOAD(read8(address)); break;
        case 37: LOAD(read16(address)); break;
        case 38: LOAD(read_right(address, r[rt])); break;
        case 40: write8(address, t); break;
        case 41: write16(address, t); break;
        case 42: write_left(address, t); break;
        case 43: write32(address, t); break;
        case 46: write_right(address, t); break;
        case 50: gte_write_data(rt, read32(address)); break;
        case 58: write32(address, gte_read_data(rt)); break;
        default: cpu_fatal("unknown instruction %08x", op);
        }
        load_reg = new_reg;
        load_value = new_value;
    }
}

#ifdef VERIFY
u32 verify_step(u32 pc) { return cpu_interpret(pc, 0); }
#endif

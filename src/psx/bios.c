// The system calls the game makes, in C. No BIOS image is needed.
#include "psx.h"
#include "recomp.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define A0 cpu.r[4]
#define A1 cpu.r[5]
#define A2 cpu.r[6]
#define A3 cpu.r[7]
#define V0 cpu.r[2]

static struct {
    u32 class, status, spec, mode, function;
} events[32];
enum { FREE = 0, DISABLED = 0x1000, BUSY = 0x2000, READY = 0x4000 };

static u32 handlers[4];  // SysEnqIntRP's lists
static u32 hook;         // HookEntryInt's jump buffer
static jmp_buf* interrupt_exit;
static int pad_started;
static u32 pad_buffer[2], pad_size[2];
static int clear_counter[4] = { 1, 1, 1, 1 }; // timers 0 to 2 and vblank: the BIOS acknowledges it itself
static u8 cards[2][0x20000];
static int card_there[2];
static struct {
    int used, slot, block;
    u32 at, size;
} files[8];
static struct {
    char pattern[24];
    int slot, next;
} search;

static char* text(u32 address) { return (char*)mem_direct(address); }

static void save_card(int slot)
{
    char name[32];
    FILE* file;

    snprintf(name, sizeof(name), "memcards/card%d.mcr", slot);
    file = fopen(name, "wb");
    if (file != NULL) {
        fwrite(cards[slot], sizeof(cards[slot]), 1, file);
        fclose(file);
    }
}

static void check_frame(u8* frame)
{
    int i;

    frame[127] = 0;
    for (i = 0; i < 127; i++)
        frame[127] ^= frame[i];
}

static void format_card(int slot)
{
    u8* card = cards[slot];
    int i;

    memset(card, 0, sizeof(cards[slot]));
    memcpy(card, "MC", 2);
    check_frame(card);
    for (i = 1; i < 16; i++) {
        u8* frame = card + i * 128;

        frame[0] = 0xA0;
        frame[8] = frame[9] = 0xFF;
        check_frame(frame);
    }
    for (i = 16; i < 36; i++) {
        memset(card + i * 128, 0xFF, 4);
        memset(card + i * 128 + 8, 0xFF, 2);
        check_frame(card + i * 128);
    }
}

void bios_init(void)
{
    int slot;

    for (slot = 0; slot < 1; slot++) {
        char name[32];
        FILE* file;

        snprintf(name, sizeof(name), "memcards/card%d.mcr", slot);
        file = fopen(name, "rb");
        if (file == NULL || fread(cards[slot], sizeof(cards[slot]), 1, file) != 1)
            format_card(slot);
        if (file != NULL)
            fclose(file);
        card_there[slot] = 1;
    }
}

// Libraries patch the real BIOS by looking up its routines in these tables. They
// get a kernel to patch where every routine just returns; none of it matters here.
#define TABLE_B0 0x80000800u
#define TABLE_C0 0x80000C00u
#define KERNEL 0x80002000u

static void make_kernel(void)
{
    u32 i;

    for (i = 0; i < 0x100; i++)
        write32(TABLE_B0 + i * 4, KERNEL);
    for (i = 0; i < 0x20; i++)
        write32(TABLE_C0 + i * 4, KERNEL);
    for (i = 0; i < 0x2000; i += 8)
        write32(KERNEL + i, 0x03E00008); // jr ra; nop
}

u32 bios_load_program(void)
{
    u8 raw[2352];
    char config[2049];
    char path[64];
    const char* at;
    u32 lba, size, entry, address, bytes, i;

    if (!disc_find("SYSTEM.CNF", &lba, &size) || !disc_sector(lba, raw))
        cpu_fatal("not a PlayStation disc");
    memcpy(config, raw + 24, 2048);
    config[2048] = '\0';
    at = strstr(config, "cdrom:");
    if (at == NULL)
        cpu_fatal("no program in SYSTEM.CNF");
    for (at += 6; *at == '\\' || *at == '/'; at++) { }
    for (i = 0; i < sizeof(path) - 1 && at[i] != '\0' && strchr("; \r\n", at[i]) == NULL; i++)
        path[i] = at[i];
    path[i] = '\0';
    if (!disc_find(path, &lba, &size) || !disc_sector(lba, raw) || memcmp(raw + 24, "PS-X EXE", 8) != 0)
        cpu_fatal("cannot read %s", path);
    entry = *(u32*)(raw + 24 + 16);
    address = *(u32*)(raw + 24 + 24);
    bytes = *(u32*)(raw + 24 + 28);
    for (i = 0; i < bytes; i += 2048) {
        disc_sector(lba + 1 + i / 2048, raw);
        memcpy(mem_direct(address + i), raw + 24, 2048);
    }
    make_kernel();
    cpu.r[29] = cpu.r[30] = 0x801FFFF0;
    cpu.sr = 0x40000401;
    return entry;
}

// ---- events

static void run_handler(u32 function)
{
    struct Cpu saved = cpu;

    cpu_call(function);
    saved.left = cpu.left;
    cpu = saved;
}

void bios_deliver(u32 class, u32 spec)
{
    int i;

    for (i = 0; i < 32; i++) {
        if (events[i].status != BUSY || events[i].class != class || events[i].spec != spec)
            continue;
        if (events[i].mode == 0x1000)
            run_handler(events[i].function);
        else
            events[i].status = READY;
    }
}

static int event_index(u32 descriptor) { return (int)(descriptor & 31); }

static u32 open_event(void)
{
    int i;

    for (i = 0; i < 32; i++) {
        if (events[i].status == FREE) {
            events[i].class = A0;
            events[i].spec = A1;
            events[i].mode = A2;
            events[i].function = A3;
            events[i].status = DISABLED;
            return 0xF1000000u | (u32)i;
        }
    }
    return 0xFFFFFFFF;
}

static u32 test_event(void)
{
    int i = event_index(A0);

    if (events[i].status != READY)
        return 0;
    events[i].status = BUSY;
    return 1;
}

// Lets time pass until the next event of the hardware.
static void idle(void)
{
    cpu.left = 0;
    hw_run();
}

// ---- interrupts

void bios_interrupt(void)
{
    struct Cpu saved = cpu;
    jmp_buf* outer = interrupt_exit;
    jmp_buf here;
    int i;

    cpu.cause = 0x400;
    cpu.epc = cpu.pc;
    cpu.sr = (cpu.sr & ~63u) | (cpu.sr << 2 & 63);
    // The game uses sp for other things in places, so handlers get their own stack.
    if (outer == NULL)
        cpu.r[29] = 0x8000FF00;
    interrupt_exit = &here;
    if (setjmp(here) == 0) {
        if (pad_started && (irq_status & irq_mask & 1)) {
            for (i = 0; i < 2; i++) {
                u8* buffer = pad_buffer[i] != 0 ? mem_direct(pad_buffer[i]) : NULL;

                if (buffer != NULL && i == 0) {
                    buffer[0] = 0;
                    buffer[1] = 0x41;
                    buffer[2] = (u8)pad_buttons;
                    buffer[3] = (u8)(pad_buttons >> 8);
                } else if (buffer != NULL) {
                    buffer[0] = 0xFF;
                }
            }
        }
        for (i = 0; i < 4; i++) {
            u32 bit = i == 3 ? 1 : 0x10u << i;

            if (irq_status & irq_mask & bit) {
                bios_deliver(0xF2000000 + (u32)i, 2);
                if (clear_counter[i])
                    irq_status &= ~bit;
            }
        }
        for (i = 0; i < 4; i++) {
            u32 at = handlers[i];

            while (at != 0) {
                u32 next = read32(at);
                u32 second = read32(at + 4);
                u32 first = read32(at + 8);

                if (first != 0) {
                    cpu_call(first);
                    if (V0 != 0 && second != 0) {
                        A0 = V0;
                        cpu_call(second);
                    }
                }
                at = next;
            }
        }
        if (hook != 0) {
            for (i = 0; i < 8; i++)
                cpu.r[16 + i] = read32(hook + 12 + (u32)i * 4);
            cpu.r[29] = read32(hook + 4);
            cpu.r[30] = read32(hook + 8);
            cpu.r[28] = read32(hook + 44);
            V0 = 1;
            cpu.r[31] = read32(hook);
            cpu_run(cpu.r[31], 0xBFFFFFF0u);
        } else {
            irq_status &= ~irq_mask;
        }
    }
    interrupt_exit = outer;
    saved.left = cpu.left;
    // The handler may use the GTE without restoring it, as on the real thing.
    memcpy(saved.gte_d, cpu.gte_d, sizeof(saved.gte_d));
    memcpy(saved.gte_c, cpu.gte_c, sizeof(saved.gte_c));
    cpu = saved;
}

u32 cpu_syscall(u32 next)
{
    VERIFY_STOP();
    switch (A0) {
    case 1:
        V0 = (cpu.sr & 0x401) == 0x401;
        cpu.sr &= ~0x401u;
        break;
    case 2:
        cpu.sr |= 0x401;
        hw_check_soon();
        break;
    default: cpu_fatal("syscall %u", A0);
    }
    return next;
}

// ---- memory card files

static u8* directory(int slot, int block) { return cards[slot] + block * 128; }

static int parse_device(const char** path)
{
    int slot;

    if (strncmp(*path, "bu", 2) != 0)
        return -1;
    slot = (*path)[2] - '0';
    *path += 5;
    return slot >= 0 && slot < 2 && card_there[slot] ? slot : -1;
}

static int find_file(int slot, const char* name)
{
    int i;

    for (i = 1; i < 16; i++) {
        if (directory(slot, i)[0] == 0x51 && strncmp((char*)directory(slot, i) + 10, name, 20) == 0)
            return i;
    }
    return 0;
}

static u32 open_file(const char* path, u32 mode)
{
    int slot = parse_device(&path);
    int block, i;

    if (slot < 0)
        return 0xFFFFFFFF;
    block = find_file(slot, path);
    if (mode & 0x200) {
        int need = (int)(mode >> 16);
        int found[16], count = 0;

        if (block != 0)
            return 0xFFFFFFFF;
        for (i = 1; i < 16 && count < need; i++) {
            if ((directory(slot, i)[0] & 0xF0) == 0xA0)
                found[count++] = i;
        }
        if (count < need || need == 0)
            return 0xFFFFFFFF;
        for (i = 0; i < need; i++) {
            u8* frame = directory(slot, found[i]);
            u32 size = (u32)need * 8192;

            memset(frame, 0, 128);
            frame[0] = i == 0 ? 0x51 : i == need - 1 ? 0x53 : 0x52;
            if (i == 0) {
                memcpy(frame + 4, &size, 4);
                strncpy((char*)frame + 10, path, 20);
            }
            frame[8] = i == need - 1 ? 0xFF : (u8)(found[i + 1] - 1);
            frame[9] = i == need - 1 ? 0xFF : 0;
            check_frame(frame);
        }
        block = found[0];
        save_card(slot);
    }
    if (block == 0)
        return 0xFFFFFFFF;
    for (i = 2; i < 8; i++) {
        if (!files[i].used) {
            files[i].used = 1;
            files[i].slot = slot;
            files[i].block = block;
            files[i].at = 0;
            files[i].size = *(u32*)(directory(slot, block) + 4);
            return (u32)i;
        }
    }
    return 0xFFFFFFFF;
}

static u32 transfer_file(u32 handle, u32 address, u32 length, int write)
{
    u32 done;

    if (handle >= 8 || !files[handle].used)
        return 0xFFFFFFFF;
    for (done = 0; done < length && files[handle].at < files[handle].size; done += 128, files[handle].at += 128) {
        int block = files[handle].block;
        u32 skip;
        u8* data;

        for (skip = files[handle].at / 8192; skip > 0; skip--)
            block = directory(files[handle].slot, block)[8] + 1;
        data = cards[files[handle].slot] + block * 8192 + files[handle].at % 8192;
        if (write)
            memcpy(data, mem_direct(address + done), 128);
        else
            memcpy(mem_direct(address + done), data, 128);
    }
    if (write)
        save_card(files[handle].slot);
    bios_deliver(0xF4000001, 4);
    bios_deliver(0xF0000011, 4);
    return done;
}

static u32 next_file(u32 entry)
{
    for (; search.next < 16; search.next++) {
        const u8* frame = directory(search.slot, search.next);
        const char* p = search.pattern;
        const char* n = (const char*)frame + 10;

        if (frame[0] != 0x51)
            continue;
        for (; *p != '\0' && *p != '*' && (*p == *n || (*p == '?' && *n != '\0')); p++, n++) { }
        if (*p != '*' && *p != *n)
            continue;
        memset(mem_direct(entry), 0, 40);
        memcpy(mem_direct(entry), frame + 10, 20);
        write32(entry + 24, *(const u32*)(frame + 4));
        search.next++;
        return entry;
    }
    return 0;
}

static u32 erase_file(const char* path)
{
    int slot = parse_device(&path);
    int block = slot < 0 ? 0 : find_file(slot, path);

    if (block == 0)
        return 0;
    while (block > 0 && block < 16) {
        u8* frame = directory(slot, block);
        int next = frame[9] == 0xFF ? 0 : frame[8] + 1;

        frame[0] = (u8)((frame[0] & 15) | 0xA0);
        check_frame(frame);
        block = next;
    }
    save_card(slot);
    return 1;
}

static void card_status(u32 port)
{
    int slot = (int)(port >> 4 & 1);

    bios_deliver(0xF4000001, card_there[slot] ? 4 : 0x100);
}

static void card_sector(u32 port, u32 sector, u32 address, int write)
{
    int slot = (int)(port >> 4 & 1);

    if (!card_there[slot]) {
        bios_deliver(0xF0000011, 0x100);
        return;
    }
    if (sector < 1024 && write) {
        memcpy(cards[slot] + sector * 128, mem_direct(address), 128);
        save_card(slot);
    } else if (sector < 1024) {
        memcpy(mem_direct(address), cards[slot] + sector * 128, 128);
    }
    bios_deliver(0xF0000011, 4);
}

// ---- text

static void print_format(void)
{
    const char* f = text(A0);
    int arg = 1;

    for (; *f != '\0'; f++) {
        char spec[16];
        int n = 0;
        u32 value;

        if (*f != '%') {
            fputc(*f, stderr);
            continue;
        }
        spec[n++] = *f++;
        while (*f != '\0' && strchr("0123456789-+ .l", *f) != NULL && n < 12) {
            if (*f != 'l')
                spec[n++] = *f;
            f++;
        }
        if (*f == '\0')
            break;
        if (*f == '%') {
            fputc('%', stderr);
            continue;
        }
        spec[n++] = *f;
        spec[n] = '\0';
        value = arg < 4 ? cpu.r[4 + arg] : read32(cpu.r[29] + (u32)arg * 4);
        arg++;
        if (*f == 's')
            fprintf(stderr, spec, mem_direct(value) != NULL ? text(value) : "?");
        else if (strchr("dixXuc", *f) != NULL)
            fprintf(stderr, spec, value);
        else
            fputc('?', stderr);
    }
}

// ---- dispatch

static void add_handler(u32 priority, u32 entry)
{
    write32(entry, handlers[priority & 3]);
    handlers[priority & 3] = entry;
}

static void remove_handler(u32 priority, u32 entry)
{
    u32 at = handlers[priority & 3];

    if (at == entry) {
        handlers[priority & 3] = read32(entry);
        return;
    }
    for (; at != 0; at = read32(at)) {
        if (read32(at) == entry) {
            write32(at, read32(entry));
            return;
        }
    }
}

u32 cpu_bios(u32 pc)
{
    VERIFY_STOP();
    u32 call = cpu.r[9] & 0xFF;
    u32 back = cpu.r[31];
    u32 i;

    cpu.left -= 60;
    switch (pc << 4 | call) {
    case 0xA10: V0 = (u32)atoi(text(A0)); break;
    case 0xA13: // setjmp
        write32(A0, back);
        write32(A0 + 4, cpu.r[29]);
        write32(A0 + 8, cpu.r[30]);
        for (i = 0; i < 8; i++)
            write32(A0 + 12 + i * 4, cpu.r[16 + i]);
        write32(A0 + 44, cpu.r[28]);
        V0 = 0;
        break;
    case 0xA15: strcat(text(A0), text(A1)); V0 = A0; break;
    case 0xA17: V0 = (u32)strcmp(text(A0), text(A1)); break;
    case 0xA18: V0 = (u32)strncmp(text(A0), text(A1), A2); break;
    case 0xA19: strcpy(text(A0), text(A1)); V0 = A0; break;
    case 0xA1A: strncpy(text(A0), text(A1), A2); V0 = A0; break;
    case 0xA1B: V0 = (u32)strlen(text(A0)); break;
    case 0xA27: memmove(mem_direct(A1), mem_direct(A0), A2); V0 = A0; break;
    case 0xA28: memset(mem_direct(A0), 0, A1); V0 = A0; break;
    case 0xA2A:
        if (A0 != 0)
            for (i = 0; i < A2; i++)
                write8(A0 + i, read8(A1 + i));
        V0 = A0;
        break;
    case 0xA2B:
        if (A0 != 0)
            for (i = 0; i < A2; i++)
                write8(A0 + i, A1);
        V0 = A0;
        break;
    case 0xA2E:
        V0 = 0;
        for (i = 0; i < A2 && V0 == 0; i++)
            if (read8(A0 + i) == (A1 & 255))
                V0 = A0 + i;
        break;
    case 0xA3F: print_format(); break;
    case 0xA44: break;
    case 0xA49: gp0(A0); break;
    case 0xA51: cpu_fatal("the game starts another program: %s", text(A0));
    case 0xA70: case 0xA71: case 0xA72: V0 = 1; break;
    case 0xAAB: V0 = 1; card_status(A0); break;
    case 0xAAC: V0 = 1; card_status(A0); break;

    case 0xB07: bios_deliver(A0, A1); break;
    case 0xB08: V0 = open_event(); break;
    case 0xB09: events[event_index(A0)].status = FREE; V0 = 1; break;
    case 0xB0A:
        while (events[event_index(A0)].status == BUSY)
            idle();
        V0 = test_event();
        break;
    case 0xB0B: V0 = test_event(); break;
    case 0xB0C: events[event_index(A0)].status = BUSY; V0 = 1; break;
    case 0xB0D: events[event_index(A0)].status = DISABLED; V0 = 1; break;
    case 0xB12: pad_buffer[0] = A0; pad_size[0] = A1; pad_buffer[1] = A2; pad_size[1] = A3; V0 = 1; break;
    case 0xB13: pad_started = 1; irq_mask |= 1; V0 = 1; break;
    case 0xB14: pad_started = 0; V0 = 1; break;
    case 0xB15: V0 = 1; break;
    case 0xB17: // ReturnFromException
        if (interrupt_exit == NULL)
            cpu_fatal("ReturnFromException outside of an interrupt");
        longjmp(*interrupt_exit, 1);
    case 0xB18: hook = 0; break;
    case 0xB19: hook = A0; break;
    case 0xB32: V0 = open_file(text(A0), A1); break;
    case 0xB34: V0 = transfer_file(A0, A1, A2, 0); break;
    case 0xB35:
        if (A0 == 1) {
            fwrite(text(A1), 1, A2, stderr);
            V0 = A2;
        } else {
            V0 = transfer_file(A0, A1, A2, 1);
        }
        break;
    case 0xB36: V0 = A0; if (A0 < 8) files[A0].used = 0; break;
    case 0xB38: cpu_fatal("the game quit");
    case 0xB3F: fprintf(stderr, "%s", text(A0)); break;
    case 0xB41: {
        const char* path = text(A0);
        int slot = parse_device(&path);

        V0 = slot >= 0;
        if (slot >= 0) {
            format_card(slot);
            save_card(slot);
        }
        break;
    }
    case 0xB42: {
        const char* path = text(A0);

        search.slot = parse_device(&path);
        search.next = 1;
        V0 = 0;
        if (search.slot >= 0) {
            snprintf(search.pattern, sizeof(search.pattern), "%s", path);
            V0 = next_file(A1);
        }
        break;
    }
    case 0xB43: V0 = next_file(A0); break;
    case 0xB45: V0 = erase_file(text(A0)); break;
    case 0xB4A: case 0xB4B: case 0xB4C: V0 = 1; break;
    case 0xB4E: card_sector(A0, A1, A2, 1); V0 = 1; break;
    case 0xB4F: card_sector(A0, A1, A2, 0); V0 = 1; break;
    case 0xB50: break;
    case 0xB56: V0 = TABLE_C0; break;
    case 0xB57: V0 = TABLE_B0; break;
    case 0xB5B: V0 = 1; break;

    case 0xC02: add_handler(A0, A1); V0 = 0; break;
    case 0xC03: remove_handler(A0, A1); V0 = 0; break;
    case 0xC0A:
        V0 = (u32)clear_counter[A0 & 3];
        clear_counter[A0 & 3] = A1 != 0;
        break;
    default: cpu_fatal("system call %X(%02x) from %08x", pc, call, back);
    }
    return back;
}

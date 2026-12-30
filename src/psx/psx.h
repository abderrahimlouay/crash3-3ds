// A PlayStation without its BIOS: memory, hardware, and system calls in C.
// Game code runs either recompiled to C or through the interpreter; both work on
// the same state and can call each other at any address.
#ifndef PSX_H
#define PSX_H

#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#define PSX_CLOCK 33868800
#define RAM_SIZE 0x200000

struct Cpu {
    u32 r[32];
    u32 hi, lo;
    u32 pc;
    s32 left;    // cycles until hw_run() is due
    u32 sr, cause, epc;
    u32 where; // for the profiler: the function last entered, + 1 in the GTE, + 2 drawing
    u32 gte_d[32]; // data registers
    u32 gte_c[32]; // control registers
};

extern struct Cpu cpu;
// Everything an address with its top byte dropped can reach: RAM first and the
// scratchpad at 8 MB, so that recompiled code can go without checks.
#define MEMORY_SIZE 0x1000010
extern u8* ram;
void mem_init(void);
#define scratchpad (ram + 0x800000)

// Memory (mem.c). Little endian hosts only.
u32 io_read(u32 address, int size);
void io_write(u32 address, u32 value, int size);

static inline u8* mem_direct(u32 address)
{
    u32 physical = address & 0x1FFFFFFF;

    if (physical < 0x800000)
        return ram + (physical & (RAM_SIZE - 1));
    if ((physical & ~0x3FFu) == 0x1F800000)
        return scratchpad + (physical & 0x3FF);
    return NULL;
}

#define MEM_READ(name, type, size)                                                                  \
    static inline type name(u32 address)                                                            \
    {                                                                                               \
        const u8* at = mem_direct(address);                                                         \
        return at != NULL ? *(const type*)at : (type)io_read(address, size);                        \
    }
MEM_READ(read8, u8, 1)
MEM_READ(read16, u16, 2)
MEM_READ(read32, u32, 4)

#define MEM_WRITE(name, type, size)                                                                 \
    static inline void name(u32 address, u32 value)                                                 \
    {                                                                                               \
        u8* at = mem_direct(address);                                                               \
        if (at != NULL)                                                                             \
            *(type*)at = (type)value;                                                               \
        else                                                                                        \
            io_write(address, value, size);                                                         \
    }
MEM_WRITE(write8, u8, 1)
MEM_WRITE(write16, u16, 2)
MEM_WRITE(write32, u32, 4)

u32 read_left(u32 address, u32 old); // lwl and friends
u32 read_right(u32 address, u32 old);
void write_left(u32 address, u32 value);
void write_right(u32 address, u32 value);

// Execution (cpu.c)
void cpu_run(u32 pc, u32 stop);        // until control reaches stop
u32 cpu_interpret(u32 pc, u32 stop);   // until stop or recompiled code; returns the pc
void cpu_call(u32 function);           // from C, with arguments in cpu.r
u32 cpu_bios(u32 pc);                  // for pc 0xA0, 0xB0, 0xC0; returns the next pc
u32 cpu_syscall(u32 next);
_Noreturn void cpu_fatal(const char* format, ...);
extern u64 cpu_interpreted;            // instructions

// Geometry coprocessor (gte.c)
u32 gte_read_data(int index);
void gte_write_data(int index, u32 value);
u32 gte_read_control(int index);
void gte_write_control(int index, u32 value);
void gte_command(u32 command);
void gte_rtps(void); // with a 12 bit shift, lm 0
void gte_rtpt(void);
void gte_nclip(void);
void gte_avsz3(void);
void gte_avsz4(void);
void gte_dpct(void);

// Hardware (hw.c). Time only advances when cpu.left runs out.
enum Irq { IRQ_VBLANK, IRQ_GPU, IRQ_CD, IRQ_DMA, IRQ_TIMER0, IRQ_TIMER1, IRQ_TIMER2, IRQ_SIO0, IRQ_SIO1, IRQ_SPU };
enum Event { EVENT_VBLANK, EVENT_CD, EVENT_CD_READ, EVENT_SIO, EVENT_DMA, EVENT_TIMER, EVENT_COUNT };
void hw_init(void);
void hw_run(void);       // events that are due, then interrupts
u64 hw_now(void);
void hw_schedule(enum Event event, u32 cycles);
void hw_cancel(enum Event event);
void hw_irq(enum Irq irq);
void hw_check_soon(void);
extern u32 hw_frames;    // vertical blanks
extern u32 irq_status, irq_mask;

// System calls (bios.c)
void bios_init(void);
void bios_interrupt(void);
void bios_deliver(u32 class, u32 spec);
u32 bios_load_program(void); // from the disc; returns the entry point

// CD-ROM drive (cd.c)
int disc_open(const char* path);
int disc_sector(u32 lba, u8* raw); // 2352 bytes
int disc_find(const char* path, u32* lba, u32* size);
u32 cd_read(u32 address);
void cd_write(u32 address, u32 value);
void cd_dma(u32 address, u32 words);
void cd_event(void);
void cd_read_event(void);
int cd_audio(s16* out, int frames); // XA at 44100 Hz; returns 0 when silent

// Controller port (sio.c)
extern u16 pad_buttons;  // active low, as on the wire
u32 sio_read(u32 address, int size);
void sio_write(u32 address, u32 value);
void sio_event(void);

// Sound chip (spu.c)
u32 spu_read(u32 address);
void spu_write(u32 address, u32 value);
void spu_dma(u32 address, u32 words, int from_ram);
void spu_mix(s16* out, int frames); // stereo, 44100 Hz

// Graphics (gpu.c)
u32 gpu_read(void);
u32 gpu_status(void);
void gp0(u32 word);
void gp1(u32 word);
void gpu_dma_list(u32 address);

// The host (pc/ or n3ds/)
void host_vblank(void);
void host_audio_lock(void); // held by whoever calls spu_mix in another thread
void host_audio_unlock(void);
_Noreturn void host_fatal(const char* message);

#endif

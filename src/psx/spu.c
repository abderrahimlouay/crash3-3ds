// Sound chip: 24 ADPCM voices with envelopes, noise and reverb.
#include "psx.h"

#include <string.h>

static u8 memory[0x80000];
static u16 regs[0x200];

enum Phase { OFF, ATTACK, DECAY, SUSTAIN, RELEASE };
struct Voice {
    u32 at, repeat;  // bytes
    u32 phase;       // 4.12 position within the block
    s32 old, older;
    s16 pcm[28 + 3]; // three samples from the block before
    s32 level;
    enum Phase envelope;
    u32 wait;
    int loaded, fixed_repeat;
};
static struct Voice voices[24];
static u32 endx;
static u32 transfer;
static u32 reverb_at;
static u32 noise_timer;
static s32 noise = 1;

#define REG(a) regs[((a) - 0x1F801C00) / 2]
#define VREG(v, n) regs[(v) * 8 + (n)]
#define MAIN(a) REG(0x1F801000 + (a))

static s32 clamp16(s32 v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

static u32 read_register(u32 address)
{
    u32 n = (address - 0x1F801C00) / 2;

    if (address >= 0x1F801C00 + sizeof(regs))
        return 0;
    if (n < 24 * 8 && (n & 7) == 6)
        return (u32)voices[n / 8].level;
    switch (address) {
    case 0x1F801D9C: return endx & 0xFFFF;
    case 0x1F801D9E: return endx >> 16;
    case 0x1F801DAE: return MAIN(0xDAA) & 0x3F;
    }
    return regs[n];
}

static void key_on(u32 mask)
{
    int i;

    for (i = 0; i < 24; i++) {
        struct Voice* v = &voices[i];

        if (!(mask >> i & 1))
            continue;
        memset(v, 0, sizeof(*v));
        v->at = v->repeat = (u32)VREG(i, 3) * 8;
        v->envelope = ATTACK;
        endx &= ~(1u << i);
    }
}

static void write_register(u32 address, u32 value)
{
    u32 n = (address - 0x1F801C00) / 2;
    int i;

    if (address >= 0x1F801C00 + sizeof(regs))
        return;
    regs[n] = (u16)value;
    if (n < 24 * 8) {
        if ((n & 7) == 7) {
            voices[n / 8].repeat = value * 8;
            voices[n / 8].fixed_repeat = 1;
        } else if ((n & 7) == 6) {
            voices[n / 8].level = (s16)value;
        }
        return;
    }
    switch (address) {
    case 0x1F801D88: key_on(value); break;
    case 0x1F801D8A: key_on(value << 16); break;
    case 0x1F801D8C:
    case 0x1F801D8E:
        for (i = 0; i < 16; i++) {
            int voice = i + (address == 0x1F801D8E ? 16 : 0);

            if ((value >> i & 1) && voice < 24 && voices[voice].envelope != OFF) {
                voices[voice].envelope = RELEASE;
                voices[voice].wait = 0;
            }
        }
        break;
    case 0x1F801DA2: reverb_at = value * 8; break;
    case 0x1F801DA6: transfer = value * 8; break;
    case 0x1F801DA8:
        memory[transfer & 0x7FFFF] = (u8)value;
        memory[(transfer + 1) & 0x7FFFF] = (u8)(value >> 8);
        transfer += 2;
        break;
    }
}

static void dma_transfer(u32 address, u32 words, int from_ram)
{
    u32 bytes = words * 4;

    for (; bytes > 0; bytes--, address++, transfer++) {
        if (from_ram)
            memory[transfer & 0x7FFFF] = ram[address & (RAM_SIZE - 1)];
        else
            ram[address & (RAM_SIZE - 1)] = memory[transfer & 0x7FFFF];
    }
}

// Sound may be mixed in another thread.
u32 spu_read(u32 address)
{
    u32 value;

    host_audio_lock();
    value = read_register(address);
    host_audio_unlock();
    return value;
}

void spu_write(u32 address, u32 value)
{
    host_audio_lock();
    write_register(address, value);
    host_audio_unlock();
}

void spu_dma(u32 address, u32 words, int from_ram)
{
    host_audio_lock();
    dma_transfer(address, words, from_ram);
    host_audio_unlock();
}

static void decode(struct Voice* v, int index)
{
    static const s32 pos[] = { 0, 60, 115, 98, 122 }, neg[] = { 0, 0, -52, -55, -60 };
    const u8* block = memory + (v->at & 0x7FFF0);
    int shift = block[0] & 15;
    int filter = block[0] >> 4 & 7;
    int flags = block[1];
    int i;

    filter = filter > 4 ? 4 : filter;
    shift = shift > 12 ? 9 : shift;
    memcpy(v->pcm, v->pcm + 28, 3 * sizeof(s16));
    for (i = 0; i < 28; i++) {
        s32 s = (s16)((block[2 + i / 2] >> (i & 1) * 4 & 15) << 12) >> shift;

        s = clamp16(s + ((v->old * pos[filter] + v->older * neg[filter] + 32) >> 6));
        v->older = v->old;
        v->old = s;
        v->pcm[3 + i] = (s16)s;
    }
    if ((flags & 4) && !v->fixed_repeat)
        v->repeat = v->at;
    v->at += 16;
    if (flags & 1) {
        endx |= 1u << index;
        v->at = v->repeat;
        if (!(flags & 2)) { // takes effect after this block, near enough
            v->envelope = OFF;
            v->level = 0;
        }
    }
}

static void envelope(struct Voice* v, u32 low, u32 high)
{
    int rate, exponential, down, step;
    u32 cycles;
    s32 target;

    if (v->envelope == OFF)
        return;
    if (v->wait > 0) {
        v->wait--;
        return;
    }
    switch (v->envelope) {
    case ATTACK: rate = low >> 8 & 0x7F; exponential = low >> 15; down = 0; target = 0x7FFF; break;
    case DECAY: rate = (low >> 4 & 15) * 4; exponential = 1; down = 1; target = (s32)((low & 15) + 1) * 0x800; break;
    case SUSTAIN: rate = high >> 6 & 0x7F; exponential = high >> 15; down = high >> 14 & 1; target = -1; break;
    default: rate = (high & 31) * 4; exponential = high >> 5 & 1; down = 1; target = 0; break;
    }
    if (rate == 0x7F)
        return;
    cycles = rate < 44 ? 1 : 1u << ((rate >> 2) - 11);
    step = down ? -8 + (rate & 3) : 7 - (rate & 3);
    if (rate < 44)
        step *= 1 << (11 - (rate >> 2));
    if (exponential && !down && v->level > 0x6000)
        cycles *= 4;
    if (exponential && down)
        step = step * v->level >> 15;
    v->wait = cycles - 1;
    v->level += step;
    v->level = v->level < 0 ? 0 : v->level > 0x7FFF ? 0x7FFF : v->level;
    if (v->envelope == ATTACK && v->level >= target)
        v->envelope = DECAY;
    else if (v->envelope == DECAY && v->level <= target)
        v->envelope = SUSTAIN;
    else if (v->envelope == RELEASE && v->level == 0)
        v->envelope = OFF;
}

static s32 volume(u16 v)
{
    // Sweeps are taken as their end value.
    if (v & 0x8000)
        return v & 0x2000 ? 0 : 0x7FFF;
    return (s16)(v << 1);
}

// ---- reverb, at 22050 Hz

static s16* cell(u32 offset)
{
    u32 base = (u32)MAIN(0xDA2) * 8;
    u32 size = 0x80000 - base;
    u32 at = reverb_at - base + offset;

    if (size == 0)
        size = 2;
    return (s16*)(memory + ((base + at % size) & 0x7FFFE));
}
#define RV(n) ((s32)(s16)MAIN(0xDC0 + (n) * 2))
#define RA(n) ((u32)MAIN(0xDC0 + (n) * 2) * 8)
#define MUL(a, b) ((a) * (b) >> 15)

static void reverb(s32 left, s32 right, s32* out_left, s32* out_right)
{
    int on = MAIN(0xDAA) >> 7 & 1;
    s32 in[2] = { MUL(left, RV(30)), MUL(right, RV(31)) };
    int side;
    s32 out[2];

    for (side = 0; side < 2; side++) {
        s32 same = clamp16(in[side] + MUL(*cell(RA(16 + side)), RV(7)));
        s32 old = *cell(RA(10 + side) - 2);
        s32 diff = clamp16(in[side] + MUL(*cell(RA(25 - side)), RV(7)));
        s32 old2 = *cell(RA(18 + side) - 2);
        s32 v;

        if (on) {
            *cell(RA(10 + side)) = (s16)clamp16(old + MUL(same - old, RV(2)));
            *cell(RA(18 + side)) = (s16)clamp16(old2 + MUL(diff - old2, RV(2)));
        }
        v = MUL(*cell(RA(12 + side)), RV(3)) + MUL(*cell(RA(14 + side)), RV(4)) + MUL(*cell(RA(20 + side)), RV(5)) + MUL(*cell(RA(22 + side)), RV(6));
        v = clamp16(v - MUL(*cell(RA(26 + side) - RA(0)), RV(8)));
        if (on)
            *cell(RA(26 + side)) = (s16)v;
        v = clamp16(MUL(v, RV(8)) + *cell(RA(26 + side) - RA(0)));
        v = clamp16(v - MUL(*cell(RA(28 + side) - RA(1)), RV(9)));
        if (on)
            *cell(RA(28 + side)) = (s16)v;
        out[side] = clamp16(MUL(v, RV(9)) + *cell(RA(28 + side) - RA(1)));
    }
    reverb_at += 2;
    if (reverb_at >= 0x80000)
        reverb_at = (u32)MAIN(0xDA2) * 8;
    *out_left = MUL(out[0], (s16)MAIN(0xD84));
    *out_right = MUL(out[1], (s16)MAIN(0xD86));
}

void spu_mix(s16* out, int frames)
{
    static s32 wet_left, wet_right;
    static int odd;
    s16 cd[2 * 2048];
    u32 pitch_mod = MAIN(0xD90) | (u32)MAIN(0xD92) << 16;
    u32 noise_on = MAIN(0xD94) | (u32)MAIN(0xD96) << 16;
    u32 echo_on = MAIN(0xD98) | (u32)MAIN(0xD9A) << 16;
    u16 control = MAIN(0xDAA);
    int f, i;

    cd_audio(cd, frames);
    for (f = 0; f < frames; f++) {
        s32 left = 0, right = 0, echo_left = 0, echo_right = 0, previous = 0;

        noise_timer += 4 + (control >> 8 & 3);
        if (noise_timer >= (0x20000u >> (control >> 10 & 15))) {
            noise_timer = 0;
            noise = (s16)(noise << 1 | (((noise >> 15) ^ (noise >> 12) ^ (noise >> 11) ^ (noise >> 10) ^ 1) & 1));
        }
        for (i = 0; i < 24; i++) {
            struct Voice* v = &voices[i];
            u32 step;
            s32 sample, l, r;

            if (v->envelope == OFF) {
                previous = 0;
                continue;
            }
            if (!v->loaded) {
                decode(v, i);
                v->loaded = 1;
            }
            if (noise_on >> i & 1) {
                sample = noise;
            } else {
                const s16* p = v->pcm + 2 + (v->phase >> 12);
                s32 t = (s32)(v->phase & 0xFFF);

                sample = p[0] + ((p[1] - p[0]) * t >> 12);
            }
            sample = sample * v->level >> 15;
            l = sample * volume(VREG(i, 0)) >> 15;
            r = sample * volume(VREG(i, 1)) >> 15;
            left += l;
            right += r;
            if (echo_on >> i & 1) {
                echo_left += l;
                echo_right += r;
            }
            step = VREG(i, 2);
            if (i > 0 && (pitch_mod >> i & 1))
                step = (u32)((s32)(s16)step * (previous + 0x8000) >> 15) & 0xFFFF;
            step = step > 0x4000 ? 0x4000 : step;
            v->phase += step;
            previous = sample;
            envelope(v, VREG(i, 4), VREG(i, 5));
            while (v->phase >= 28 << 12) {
                v->phase -= 28 << 12;
                decode(v, i);
            }
        }
        if (control & 1) {
            s32 l = cd[f * 2] * (s16)MAIN(0xDB0) >> 15, r = cd[f * 2 + 1] * (s16)MAIN(0xDB2) >> 15;

            left += l;
            right += r;
            if (control & 4) {
                echo_left += l;
                echo_right += r;
            }
        }
        if (!(control & 0x4000))
            left = right = 0;
        if (odd ^= 1)
            reverb(clamp16(echo_left), clamp16(echo_right), &wet_left, &wet_right);
        left = clamp16(left + wet_left) * volume(MAIN(0xD80)) >> 15;
        right = clamp16(right + wet_right) * volume(MAIN(0xD82)) >> 15;
        out[f * 2] = (s16)clamp16(left);
        out[f * 2 + 1] = (s16)clamp16(right);
    }
}

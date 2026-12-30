// Sound chip: 24 ADPCM voices with envelopes, noise and reverb.
#include "psx.h"

#include <string.h>

static u8 memory[0x80000];
static u16 regs[0x200]; // as the mixer sees them

// Writes wait in a ring until the next step is mixed, so that the game never
// waits for the mixer, which may run in another thread.
#define RING 2048
static struct { u16 n, value; } ring[RING];
static u32 ring_in, ring_out;
static u16 written[0x200]; // as the game sees them
static u32 starting;       // voices with a start in the ring...
static u32 started_by;     // ...until it has been read up to here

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
    u32 from = address & (RAM_SIZE - 1), to = transfer & 0x7FFFF;

    if (from + bytes <= RAM_SIZE && to + bytes <= sizeof(memory)) {
        memcpy(from_ram ? memory + to : ram + from, from_ram ? ram + from : memory + to, bytes);
        transfer += bytes;
        return;
    }
    for (; bytes > 0; bytes--, address++, transfer++) {
        if (from_ram)
            memory[transfer & 0x7FFFF] = ram[address & (RAM_SIZE - 1)];
        else
            ram[address & (RAM_SIZE - 1)] = memory[transfer & 0x7FFFF];
    }
}

// Carries out the waiting writes. With the audio lock held.
static void drain(void)
{
    u32 end = __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE);
    u32 at = ring_out;

    for (; at != end; at++)
        write_register(0x1F801C00 + ring[at % RING].n * 2u, ring[at % RING].value);
    __atomic_store_n(&ring_out, at, __ATOMIC_RELEASE);
}

static void drain_now(void)
{
    host_audio_lock();
    drain();
    host_audio_unlock();
}

u32 spu_read(u32 address)
{
    u32 n = (address - 0x1F801C00) / 2;

    if (n >= 0x200)
        return 0;
    if (n < 24 * 8 && (n & 7) == 6) {
        if (starting != 0 && (s32)(__atomic_load_n(&ring_out, __ATOMIC_ACQUIRE) - started_by) >= 0)
            starting = 0;
        return starting >> n / 8 & 1 ? 0 : (u32)voices[n / 8].level;
    }
    switch (address) {
    case 0x1F801D9C: drain_now(); return endx & 0xFFFF;
    case 0x1F801D9E: drain_now(); return endx >> 16;
    case 0x1F801DAE: return written[(0x1F801DAA - 0x1F801C00) / 2] & 0x3F;
    }
    return written[n];
}

void spu_write(u32 address, u32 value)
{
    u32 n = (address - 0x1F801C00) / 2;

    if (n >= 0x200)
        return;
    written[n] = (u16)value;
    if (ring_in - __atomic_load_n(&ring_out, __ATOMIC_ACQUIRE) == RING)
        drain_now();
    ring[ring_in % RING].n = (u16)n;
    ring[ring_in % RING].value = (u16)value;
    __atomic_store_n(&ring_in, ring_in + 1, __ATOMIC_RELEASE);
    if (address == 0x1F801D88 || address == 0x1F801D8A) {
        if ((s32)(__atomic_load_n(&ring_out, __ATOMIC_ACQUIRE) - started_by) >= 0)
            starting = 0;
        starting |= address == 0x1F801D88 ? value & 0xFFFF : value << 16;
        started_by = ring_in;
    }
}

void spu_dma(u32 address, u32 words, int from_ram)
{
    host_audio_lock();
    drain();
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
    // Almost always one turn at most, and the 3DS divides slowly.
    if ((s32)at < 0)
        at += size;
    if (at >= size) {
        at -= size;
        if (at >= size)
            at %= size;
    }
    return (s16*)(memory + ((base + at) & 0x7FFFE));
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

// One voice for a whole step. others: the samples of the voice before, for pitch modulation.
static void mix_voice(int i, int frames, s32* restrict left, s32* restrict right, s32* restrict echo_left, s32* restrict echo_right,
    const s32* noises, const s32* others, s32* mine)
{
    struct Voice* v = &voices[i];
    const s32 volume_left = volume(VREG(i, 0)), volume_right = volume(VREG(i, 1));
    const u32 low = VREG(i, 4), high = VREG(i, 5), pitch = VREG(i, 2);
    int f;

    for (f = 0; f < frames; f++) {
        s32 sample, l, r;
        u32 step = pitch;

        if (v->envelope == OFF)
            break;
        if (!v->loaded) {
            decode(v, i);
            v->loaded = 1;
        }
        if (noises != NULL) {
            sample = noises[f];
        } else {
            const s16* p = v->pcm + 2 + (v->phase >> 12);

            sample = p[0] + ((p[1] - p[0]) * (s32)(v->phase & 0xFFF) >> 12);
        }
        sample = sample * v->level >> 15;
        l = sample * volume_left >> 15;
        r = sample * volume_right >> 15;
        left[f] += l;
        right[f] += r;
        if (echo_left != NULL) {
            echo_left[f] += l;
            echo_right[f] += r;
        }
        if (others != NULL)
            step = (u32)((s32)(s16)step * (others[f] + 0x8000) >> 15) & 0xFFFF;
        v->phase += step > 0x4000 ? 0x4000 : step;
        if (mine != NULL)
            mine[f] = sample;
        if (v->wait > 0)
            v->wait--;
        else
            envelope(v, low, high);
        while (v->phase >= 28 << 12) {
            v->phase -= 28 << 12;
            decode(v, i);
        }
    }
    if (mine != NULL)
        for (; f < frames; f++)
            mine[f] = 0;
}

#define STEP 128

static void mix_step(s16* out, const s16* cd, int frames)
{
    static s32 left[STEP], right[STEP], echo_left[STEP], echo_right[STEP], noises[STEP], samples[2][STEP];
    static s32 wet_left, wet_right;
    static int odd;
    const u32 pitch_mod = (MAIN(0xD90) | (u32)MAIN(0xD92) << 16) & 0xFFFFFE;
    const u32 noise_on = MAIN(0xD94) | (u32)MAIN(0xD96) << 16;
    const u32 echo_on = MAIN(0xD98) | (u32)MAIN(0xD9A) << 16;
    const u16 control = MAIN(0xDAA);
    const s32 main_left = volume(MAIN(0xD80)), main_right = volume(MAIN(0xD82));
    int f, i;

    for (f = 0; f < frames; f++) {
        noise_timer += 4 + (control >> 8 & 3);
        if (noise_timer >= (0x20000u >> (control >> 10 & 15))) {
            noise_timer = 0;
            noise = (s16)(noise << 1 | (((noise >> 15) ^ (noise >> 12) ^ (noise >> 11) ^ (noise >> 10) ^ 1) & 1));
        }
        noises[f] = noise;
        left[f] = right[f] = echo_left[f] = echo_right[f] = 0;
    }
    for (i = 0; i < 24; i++) {
        int echo = echo_on >> i & 1, needed = pitch_mod >> (i + 1) & 1;

        if (voices[i].envelope == OFF && !needed)
            continue;
        mix_voice(i, frames, left, right, echo ? echo_left : NULL, echo ? echo_right : NULL, noise_on >> i & 1 ? noises : NULL,
            pitch_mod >> i & 1 ? samples[~i & 1] : NULL, needed ? samples[i & 1] : NULL);
    }
    for (f = 0; f < frames; f++) {
        s32 l = left[f], r = right[f];

        if (control & 1) {
            s32 cl = cd[f * 2] * (s16)MAIN(0xDB0) >> 15, cr = cd[f * 2 + 1] * (s16)MAIN(0xDB2) >> 15;

            l += cl;
            r += cr;
            if (control & 4) {
                echo_left[f] += cl;
                echo_right[f] += cr;
            }
        }
        if (!(control & 0x4000))
            l = r = 0;
        if (odd ^= 1)
            reverb(clamp16(echo_left[f]), clamp16(echo_right[f]), &wet_left, &wet_right);
        out[f * 2] = (s16)clamp16(clamp16(l + wet_left) * main_left >> 15);
        out[f * 2 + 1] = (s16)clamp16(clamp16(r + wet_right) * main_right >> 15);
    }
}

void spu_mix(s16* out, int frames)
{
    static s16 cd[2 * 2048];
    int at;

    drain();
    cd_audio(cd, frames);
    for (at = 0; at < frames; at += STEP)
        mix_step(out + at * 2, cd + at * 2, frames - at < STEP ? frames - at : STEP);
}

// The geometry coprocessor, bit exact including flags.
#include "psx.h"

#define D cpu.gte_d
#define C cpu.gte_c

static u32 flag;

#define LO16(x) ((s16)(x))
#define HI16(x) ((s16)((x) >> 16))

enum { F_IR0 = 12, F_SY = 13, F_SX = 14, F_MAC0_NEG = 15, F_MAC0_POS = 16, F_DIV = 17, F_SZ = 18, F_B = 19, F_G = 20, F_R = 21, F_IR3 = 22, F_IR2 = 23, F_IR1 = 24, F_MAC3_NEG = 25, F_MAC3_POS = 28 };

static s32 ir(int i) { return LO16(D[8 + i]); }

static s64 check44(int i, s64 v) // i = 1..3
{
    if (v > 0x7FFFFFFFFFFLL)
        flag |= 1u << (F_MAC3_POS + 3 - i);
    else if (v < -0x80000000000LL)
        flag |= 1u << (F_MAC3_NEG + 3 - i);
    return (s64)((u64)v << 20) >> 20;
}

static s32 limit(s32 v, s32 low, s32 high, int bit)
{
    if (v < low) {
        flag |= 1u << bit;
        return low;
    }
    if (v > high) {
        flag |= 1u << bit;
        return high;
    }
    return v;
}

static s64 mac0(s64 v)
{
    if (v > 0x7FFFFFFFLL)
        flag |= 1u << F_MAC0_POS;
    else if (v < -0x80000000LL)
        flag |= 1u << F_MAC0_NEG;
    D[24] = (u32)v;
    return v;
}

static void set_ir(int i, s32 v, int lm)
{
    static const u8 bit[] = { 0, F_IR1, F_IR2, F_IR3 };

    D[8 + i] = (u32)limit(v, lm ? 0 : -0x8000, 0x7FFF, bit[i]);
}

static void set_mac(int i, s64 v, int shift, int lm)
{
    D[24 + i] = (u32)(check44(i, v) >> shift);
    set_ir(i, (s32)D[24 + i], lm);
}

static s32 matrix(int base, int row, int column)
{
    int i = row * 3 + column;

    return i & 1 ? HI16(C[base + i / 2]) : LO16(C[base + i / 2]);
}

static void transform(int base, const s32* v, int translation, int shift, int lm)
{
    int i;

    for (i = 0; i < 3; i++) {
        s64 sum = translation < 0 ? 0 : (s64)(s32)C[translation + i] << 12;

        sum = check44(i + 1, sum + (s64)matrix(base, i, 0) * v[0]);
        sum = check44(i + 1, sum + (s64)matrix(base, i, 1) * v[1]);
        set_mac(i + 1, sum + (s64)matrix(base, i, 2) * v[2], shift, lm);
    }
}

static void push_z(s32 z)
{
    D[16] = D[17];
    D[17] = D[18];
    D[18] = D[19];
    D[19] = (u32)limit(z, 0, 0xFFFF, F_SZ);
}

static void push_colour(void)
{
    u32 r = (u32)limit((s32)D[25] >> 4, 0, 255, F_R);
    u32 g = (u32)limit((s32)D[26] >> 4, 0, 255, F_G);
    u32 b = (u32)limit((s32)D[27] >> 4, 0, 255, F_B);

    D[20] = D[21];
    D[21] = D[22];
    D[22] = r | g << 8 | b << 16 | (D[6] & 0xFF000000);
}

static const u8 unr[0x101] = {
    0xFF,0xFD,0xFB,0xF9,0xF7,0xF5,0xF3,0xF1,0xEF,0xEE,0xEC,0xEA,0xE8,0xE6,0xE4,0xE3,0xE1,0xDF,0xDD,0xDC,0xDA,0xD8,0xD6,0xD5,0xD3,0xD1,0xD0,0xCE,0xCD,0xCB,0xC9,0xC8,
    0xC6,0xC5,0xC3,0xC1,0xC0,0xBE,0xBD,0xBB,0xBA,0xB8,0xB7,0xB5,0xB4,0xB2,0xB1,0xB0,0xAE,0xAD,0xAB,0xAA,0xA9,0xA7,0xA6,0xA4,0xA3,0xA2,0xA0,0x9F,0x9E,0x9C,0x9B,0x9A,
    0x99,0x97,0x96,0x95,0x94,0x92,0x91,0x90,0x8F,0x8D,0x8C,0x8B,0x8A,0x89,0x87,0x86,0x85,0x84,0x83,0x82,0x81,0x7F,0x7E,0x7D,0x7C,0x7B,0x7A,0x79,0x78,0x77,0x75,0x74,
    0x73,0x72,0x71,0x70,0x6F,0x6E,0x6D,0x6C,0x6B,0x6A,0x69,0x68,0x67,0x66,0x65,0x64,0x63,0x62,0x61,0x60,0x5F,0x5E,0x5D,0x5D,0x5C,0x5B,0x5A,0x59,0x58,0x57,0x56,0x55,
    0x54,0x53,0x53,0x52,0x51,0x50,0x4F,0x4E,0x4D,0x4D,0x4C,0x4B,0x4A,0x49,0x48,0x48,0x47,0x46,0x45,0x44,0x43,0x43,0x42,0x41,0x40,0x3F,0x3F,0x3E,0x3D,0x3C,0x3C,0x3B,
    0x3A,0x39,0x39,0x38,0x37,0x36,0x36,0x35,0x34,0x33,0x33,0x32,0x31,0x31,0x30,0x2F,0x2E,0x2E,0x2D,0x2C,0x2C,0x2B,0x2A,0x2A,0x29,0x28,0x28,0x27,0x26,0x26,0x25,0x24,
    0x24,0x23,0x22,0x22,0x21,0x20,0x20,0x1F,0x1E,0x1E,0x1D,0x1D,0x1C,0x1B,0x1B,0x1A,0x19,0x19,0x18,0x18,0x17,0x16,0x16,0x15,0x15,0x14,0x14,0x13,0x12,0x12,0x11,0x11,
    0x10,0x0F,0x0F,0x0E,0x0E,0x0D,0x0D,0x0C,0x0C,0x0B,0x0A,0x0A,0x09,0x09,0x08,0x08,0x07,0x07,0x06,0x06,0x05,0x05,0x04,0x04,0x03,0x03,0x02,0x02,0x01,0x01,0x00,0x00,0x00,
};

static u32 divide(u32 h, u32 z)
{
    int shift;
    u32 d, u;
    u64 n;

    if (h >= z * 2) {
        flag |= 1u << F_DIV;
        return 0x1FFFF;
    }
    shift = __builtin_clz(z) - 16;
    n = (u64)h << shift;
    d = z << shift;
    u = unr[(d - 0x7FC0) >> 7] + 0x101u;
    d = (0x2000080 - d * u) >> 8;
    d = (0x80 + d * u) >> 8;
    n = (n * d + 0x8000) >> 16;
    return n > 0x1FFFF ? 0x1FFFF : (u32)n;
}

static void load_vector(int i, s32* v)
{
    v[0] = LO16(D[i * 2]);
    v[1] = HI16(D[i * 2]);
    v[2] = LO16(D[i * 2 + 1]);
}

static void project(int i, int shift, int lm, int last)
{
    s32 v[3];
    s64 z = 0;
    s64 q;
    s32 x, y;
    int k;

    load_vector(i, v);
    for (k = 0; k < 3; k++) {
        s64 sum = (s64)(s32)C[5 + k] << 12;

        sum = check44(k + 1, sum + (s64)matrix(0, k, 0) * v[0]);
        sum = check44(k + 1, sum + (s64)matrix(0, k, 1) * v[1]);
        sum = check44(k + 1, sum + (s64)matrix(0, k, 2) * v[2]);
        D[25 + k] = (u32)(sum >> shift);
        z = sum;
    }
    set_ir(1, (s32)D[25], lm);
    set_ir(2, (s32)D[26], lm);
    // IR3's flag ignores the shift.
    limit((s32)(z >> 12), -0x8000, 0x7FFF, F_IR3);
    x = (s32)D[27];
    D[11] = (u32)(x < (lm ? 0 : -0x8000) ? (lm ? 0 : -0x8000) : x > 0x7FFF ? 0x7FFF : x);
    push_z((s32)(z >> 12));
    q = divide((u16)C[26], (u16)D[19]);
    x = (s32)(mac0(q * ir(1) + (s32)C[24]) >> 16);
    y = (s32)(mac0(q * ir(2) + (s32)C[25]) >> 16);
    D[12] = D[13];
    D[13] = D[14];
    x = limit(x, -0x400, 0x3FF, F_SX);
    y = limit(y, -0x400, 0x3FF, F_SY);
    D[14] = (u16)x | (u32)(u16)y << 16;
    if (last)
        D[8] = (u32)limit((s32)(mac0(q * LO16(C[27]) + (s32)C[28]) >> 12), 0, 0x1000, F_IR0);
}

// MAC = IR * colour << 4, then towards the far colour if asked.
static void interpolate(const s64* in, int shift, int lm)
{
    int i;
    s32 before[3];

    for (i = 0; i < 3; i++) {
        s64 v = ((s64)(s32)C[21 + i] << 12) - in[i];

        set_mac(i + 1, v, shift, 0);
        before[i] = ir(i + 1);
    }
    for (i = 0; i < 3; i++)
        set_mac(i + 1, in[i] + (s64)before[i] * ir(0), shift, lm);
}

static void shade(int with_colour, int with_depth, int shift, int lm)
{
    s64 v[3];
    int i;

    if (with_colour) {
        for (i = 0; i < 3; i++)
            v[i] = (s64)(D[6] >> (i * 8) & 255) * ir(i + 1) * 16;
        if (with_depth)
            interpolate(v, shift, lm);
        else
            for (i = 0; i < 3; i++)
                set_mac(i + 1, v[i], shift, lm);
    }
    push_colour();
}

static void light(int i, int with_colour, int with_depth, int shift, int lm)
{
    s32 v[3];

    load_vector(i, v);
    transform(8, v, -1, shift, lm);
    v[0] = ir(1); v[1] = ir(2); v[2] = ir(3);
    transform(16, v, 13, shift, lm);
    shade(with_colour, with_depth, shift, lm);
}

static void cue(u32 colour, int shift, int lm)
{
    s64 v[3];
    int i;

    for (i = 0; i < 3; i++)
        v[i] = (s64)(colour >> (i * 8) & 255) << 16;
    interpolate(v, shift, lm);
    push_colour();
}

void gte_command(u32 op)
{
    int shift = (op >> 19 & 1) * 12;
    int lm = op >> 10 & 1;
    int i;
    s32 v[3];
    s64 w[3];

    flag = 0;
    switch (op & 63) {
    case 0x01: project(0, shift, lm, 1); break;
    case 0x30:
        project(0, shift, lm, 0);
        project(1, shift, lm, 0);
        project(2, shift, lm, 1);
        break;
    case 0x06: {
        s64 x0 = LO16(D[12]), y0 = HI16(D[12]), x1 = LO16(D[13]), y1 = HI16(D[13]), x2 = LO16(D[14]), y2 = HI16(D[14]);

        mac0(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1);
        break;
    }
    case 0x0C: {
        s64 d1 = LO16(C[0]), d2 = LO16(C[2]), d3 = LO16(C[4]);
        s64 a = ir(1), b = ir(2), c = ir(3);

        set_mac(1, c * d2 - b * d3, shift, lm);
        set_mac(2, a * d3 - c * d1, shift, lm);
        set_mac(3, b * d1 - a * d2, shift, lm);
        break;
    }
    case 0x10: cue(D[6], shift, lm); break;
    case 0x2A:
        for (i = 0; i < 3; i++)
            cue(D[20], shift, lm);
        break;
    case 0x11:
        for (i = 0; i < 3; i++)
            w[i] = (s64)ir(i + 1) << 12;
        interpolate(w, shift, lm);
        push_colour();
        break;
    case 0x29: shade(1, 1, shift, lm); break;
    case 0x12: {
        int mx = op >> 17 & 3, vx = op >> 15 & 3, cv = op >> 13 & 3;

        if (vx == 3) {
            v[0] = ir(1); v[1] = ir(2); v[2] = ir(3);
        } else {
            load_vector(vx, v);
        }
        if (mx == 3) { // garbage matrix
            s32 m[3][3] = { { -(s32)((D[6] & 255) << 4), (s32)((D[6] & 255) << 4), ir(0) }, { matrix(0, 0, 2), matrix(0, 0, 2), matrix(0, 0, 2) }, { matrix(0, 1, 1), matrix(0, 1, 1), matrix(0, 1, 1) } };

            for (i = 0; i < 3; i++) {
                static const u8 at[] = { 5, 13, 21 };
                s64 sum = cv == 3 ? 0 : (s64)(s32)C[at[cv] + i] << 12;

                set_mac(i + 1, sum + (s64)m[i][0] * v[0] + (s64)m[i][1] * v[1] + (s64)m[i][2] * v[2], shift, lm);
            }
        } else if (cv == 2) { // the far colour is dropped, but its flags are not
            for (i = 0; i < 3; i++) {
                s64 sum = ((s64)(s32)C[21 + i] << 12) + (s64)matrix(mx * 8, i, 0) * v[0];

                limit((s32)(check44(i + 1, sum) >> shift), -0x8000, 0x7FFF, F_IR1 - i);
                set_mac(i + 1, check44(i + 1, (s64)matrix(mx * 8, i, 1) * v[1]) + (s64)matrix(mx * 8, i, 2) * v[2], shift, lm);
            }
        } else {
            transform(mx * 8, v, cv == 0 ? 5 : cv == 1 ? 13 : -1, shift, lm);
        }
        break;
    }
    case 0x13: light(0, 1, 1, shift, lm); break;
    case 0x16: for (i = 0; i < 3; i++) light(i, 1, 1, shift, lm); break;
    case 0x1B: light(0, 1, 0, shift, lm); break;
    case 0x3F: for (i = 0; i < 3; i++) light(i, 1, 0, shift, lm); break;
    case 0x1E: light(0, 0, 0, shift, lm); break;
    case 0x20: for (i = 0; i < 3; i++) light(i, 0, 0, shift, lm); break;
    case 0x1C:
    case 0x14:
        v[0] = ir(1); v[1] = ir(2); v[2] = ir(3);
        transform(16, v, 13, shift, lm);
        shade(1, (op & 63) == 0x14, shift, lm);
        break;
    case 0x28:
        for (i = 1; i <= 3; i++)
            set_mac(i, (s64)ir(i) * ir(i), shift, lm);
        break;
    case 0x2D:
    case 0x2E: {
        s64 sum = (op & 63) == 0x2D ? (s64)(s16)C[29] * (s32)(D[17] + D[18] + D[19]) : (s64)(s16)C[30] * (s32)(D[16] + D[17] + D[18] + D[19]);

        D[7] = (u32)limit((s32)(mac0(sum) >> 12), 0, 0xFFFF, F_SZ);
        break;
    }
    case 0x3D:
    case 0x3E:
        for (i = 1; i <= 3; i++)
            set_mac(i, ((op & 63) == 0x3E ? (s64)((u64)(s64)(s32)D[24 + i] << shift) : 0) + (s64)ir(0) * ir(i), shift, lm);
        push_colour();
        break;
    default:
        cpu_fatal("GTE command %08x", op);
    }
    if (flag & 0x7F87E000)
        flag |= 0x80000000;
    C[31] = flag;
}

u32 gte_read_data(int i)
{
    switch (i) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11: return (u32)(s32)LO16(D[i]);
    case 7: case 16: case 17: case 18: case 19: return (u16)D[i];
    case 15: return D[14];
    case 28: case 29: {
        u32 out = 0;
        int k;

        for (k = 1; k <= 3; k++) {
            s32 v = ir(k) >> 7;

            out |= (u32)(v < 0 ? 0 : v > 31 ? 31 : v) << ((k - 1) * 5);
        }
        return out;
    }
    default: return D[i];
    }
}

void gte_write_data(int i, u32 v)
{
    switch (i) {
    case 15: D[12] = D[13]; D[13] = D[14]; D[14] = v; break;
    case 28:
        D[28] = v;
        D[9] = (v & 31) << 7;
        D[10] = (v >> 5 & 31) << 7;
        D[11] = (v >> 10 & 31) << 7;
        break;
    case 29: case 31: break;
    case 30:
        D[30] = v;
        v = (s32)v < 0 ? ~v : v;
        D[31] = v == 0 ? 32 : (u32)__builtin_clz(v);
        break;
    default: D[i] = v;
    }
}

u32 gte_read_control(int i)
{
    switch (i) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30: return (u32)(s32)LO16(C[i]);
    default: return C[i];
    }
}

void gte_write_control(int i, u32 v)
{
    if (i == 31) {
        v &= 0x7FFFF000;
        if (v & 0x7F87E000)
            v |= 0x80000000;
    }
    C[i] = v;
}

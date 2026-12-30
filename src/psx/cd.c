// CD-ROM controller over a raw 2352 bytes per sector image.
#include "psx.h"

#include <stdio.h>
#include <string.h>

#define SECTOR_CYCLES (PSX_CLOCK / 75)

struct Reply {
    u8 type, length, data[16];
    u64 at;
};

static FILE* image;
static u32 index_;
static u8 params[16];
static int param_count;
static u8 response[16];
static int response_count, response_at;
static u8 irq_flag, irq_enable = 0x1F; // as the BIOS leaves it
static struct Reply queue[8];
static int queued;
static u8 stat = 2;
static u8 mode;
static u8 filter_file, filter_channel;
static u32 target_lba, head_lba;
static int reading, seek_pending;
static u8 ready[2352], fifo[2352];
static int fifo_at, fifo_size;
static u8 volume[4] = { 0x80, 0, 0x80, 0 }, next_volume[4] = { 0x80, 0, 0x80, 0 };
static int muted;

// The 3DS has its own (src/n3ds/disc.c).
__attribute__((weak)) int disc_open(const char* path)
{
    image = fopen(path, "rb");
    return image != NULL;
}

__attribute__((weak)) int disc_sector(u32 lba, u8* raw)
{
    memset(raw, 0, 2352);
    return fseek(image, (long)lba * 2352, SEEK_SET) == 0 && fread(raw, 2352, 1, image) == 1;
}

int disc_find(const char* path, u32* lba, u32* size)
{
    u8 raw[2352];
    const u8* data = raw + 24;
    u32 at, left;

    if (!disc_sector(16, raw))
        return 0;
    at = *(u32*)(data + 158);
    left = *(u32*)(data + 166);
    while (left > 0) {
        size_t length = strcspn(path, "\\/");
        int found = 0;
        int offset;

        for (; left > 0 && !found; at++, left -= left < 2048 ? left : 2048) {
            if (!disc_sector(at, raw))
                return 0;
            for (offset = 0; offset < 2048 && data[offset] != 0; offset += data[offset]) {
                const u8* entry = data + offset;
                size_t name = entry[32];

                if ((name == length || (name == length + 2 && entry[33 + length] == ';')) && memcmp(entry + 33, path, length) == 0) {
                    memcpy(lba, entry + 2, 4);
                    memcpy(size, entry + 10, 4);
                    found = 1;
                    break;
                }
            }
        }
        if (!found)
            return 0;
        path += length;
        if (*path == '\0')
            return 1;
        path++;
        at = *lba;
        left = *size;
    }
    return 0;
}

// ---- XA audio

#define XA_RING 65536
static s16 xa_ring[XA_RING][2]; // resampled to 44100 Hz
static u32 xa_in, xa_out;
static s32 xa_old[2][2];
static u32 xa_phase;
static s16 xa_last[2];

static void xa_push(s16 left, s16 right, u32 rate)
{
    // Linear interpolation from rate to 44100.
    while (xa_phase < 44100) {
        if (xa_in - xa_out < XA_RING) {
            xa_ring[xa_in % XA_RING][0] = (s16)(xa_last[0] + (s32)(left - xa_last[0]) * (s32)(xa_phase >> 2) / (44100 >> 2));
            xa_ring[xa_in % XA_RING][1] = (s16)(xa_last[1] + (s32)(right - xa_last[1]) * (s32)(xa_phase >> 2) / (44100 >> 2));
            xa_in++;
        }
        xa_phase += rate;
    }
    xa_phase -= 44100;
    xa_last[0] = left;
    xa_last[1] = right;
}

static void xa_unit(const u8* group, int unit, int eight, s16* out, s32* old)
{
    static const s32 pos[] = { 0, 60, 115, 98 }, neg[] = { 0, 0, -52, -55 };
    int header = group[4 + unit];
    int shift = header & 15;
    int filter = header >> 4 & 3;
    int i;

    for (i = 0; i < 28; i++) {
        s32 t, s;

        if (eight)
            t = (s16)(group[16 + unit + i * 4] << 8);
        else
            t = (s16)((group[16 + unit / 2 + i * 4] >> (unit & 1) * 4 & 15) << 12);
        s = (t >> shift) + (old[0] * pos[filter] + old[1] * neg[filter] + 32) / 64;
        s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
        old[1] = old[0];
        old[0] = s;
        out[i] = (s16)s;
    }
}

static void xa_sector(const u8* raw)
{
    int coding = raw[19];
    int stereo = coding & 1;
    u32 rate = coding & 4 ? 18900 : 37800;
    int eight = coding >> 4 & 1;
    int units = eight ? 4 : 8;
    int g, u, i;
    s16 pcm[2][28];

    for (g = 0; g < 18; g++) {
        const u8* group = raw + 24 + g * 128;

        for (u = 0; u < units; u += 1 + stereo) {
            xa_unit(group, u, eight, pcm[0], xa_old[0]);
            if (stereo)
                xa_unit(group, u + 1, eight, pcm[1], xa_old[1]);
            for (i = 0; i < 28; i++)
                xa_push(pcm[0][i], pcm[stereo][i], rate);
        }
    }
}

int cd_audio(s16* out, int frames)
{
    int i;

    for (i = 0; i < frames; i++) {
        s32 left = 0, right = 0;

        if (xa_out != xa_in) {
            s32 l = xa_ring[xa_out % XA_RING][0], r = xa_ring[xa_out % XA_RING][1];

            xa_out++;
            if (!muted) {
                left = (l * volume[0] + r * volume[3]) >> 7;
                right = (r * volume[2] + l * volume[1]) >> 7;
            }
        }
        out[i * 2] = (s16)(left < -32768 ? -32768 : left > 32767 ? 32767 : left);
        out[i * 2 + 1] = (s16)(right < -32768 ? -32768 : right > 32767 ? 32767 : right);
    }
    return 1;
}

// ---- commands

static void plan(void)
{
    if (queued > 0 && irq_flag == 0) {
        u64 now = hw_now();

        hw_schedule(EVENT_CD, queue[0].at > now + 500 ? (u32)(queue[0].at - now) : 500);
    }
}

static void reply(int type, u32 delay, int length, const u8* data)
{
    struct Reply* r;

    if (queued == 8)
        return;
    r = &queue[queued++];
    r->type = (u8)type;
    r->length = (u8)length;
    memcpy(r->data, data, (size_t)length);
    r->at = hw_now() + delay;
    plan();
}

static void reply_stat(int type, u32 delay) { reply(type, delay, 1, &stat); }

static u32 bcd(u32 v) { return v / 10 << 4 | v % 10; }
static u32 unbcd(u32 v) { return (v >> 4) * 10 + (v & 15); }

static u32 sector_cycles(void) { return mode & 0x80 ? SECTOR_CYCLES / 2 : SECTOR_CYCLES; }

static void stop_reading(void)
{
    int i, out = 0;

    reading = 0;
    hw_cancel(EVENT_CD_READ);
    stat &= ~0xE0;
    for (i = 0; i < queued; i++) { // sectors nobody waits for any more
        if (queue[i].type != 1)
            queue[out++] = queue[i];
    }
    queued = out;
}

static void command(u8 c)
{
    static const u8 version[] = { 0x94, 0x09, 0x19, 0xC0 };
    static const u8 region[] = { 'S', 'C', 'E', 'E' };
    u8 data[8];

    response_count = response_at = 0;
    switch (c) {
    case 0x01: reply_stat(3, 20000); break;
    case 0x02:
        target_lba = (unbcd(params[0]) * 60 + unbcd(params[1])) * 75 + unbcd(params[2]) - 150;
        seek_pending = 1;
        reply_stat(3, 20000);
        break;
    case 0x06: // ReadN
    case 0x1B: // ReadS
        stop_reading();
        reading = 1;
        stat |= 0x22;
        reply_stat(3, 20000);
        hw_schedule(EVENT_CD_READ, sector_cycles() + (seek_pending ? (target_lba == head_lba ? 20000 : 400000) : 0));
        if (seek_pending)
            head_lba = target_lba;
        seek_pending = 0;
        break;
    case 0x03: // Play: this disc has one track
    case 0x08:
        stop_reading();
        reply_stat(3, 20000);
        if (c == 8) {
            stat &= ~2;
            reply_stat(2, 1000000);
        }
        break;
    case 0x09:
        reply_stat(3, 20000);
        stop_reading();
        reply_stat(2, 200000);
        break;
    case 0x07:
    case 0x0A:
        reply_stat(3, 20000);
        stop_reading();
        mode = c == 0x0A ? 0 : mode;
        stat = 2;
        reply_stat(2, 400000);
        break;
    case 0x0B: muted = 1; reply_stat(3, 20000); break;
    case 0x0C: muted = 0; reply_stat(3, 20000); break;
    case 0x0D: filter_file = params[0]; filter_channel = params[1]; reply_stat(3, 20000); break;
    case 0x0E: mode = params[0]; reply_stat(3, 20000); break;
    case 0x0F:
        data[0] = stat; data[1] = mode; data[2] = 0; data[3] = filter_file; data[4] = filter_channel;
        reply(3, 20000, 5, data);
        break;
    case 0x10: reply(3, 20000, 8, ready + 12); break;
    case 0x11: {
        u32 at = head_lba + 150;

        data[0] = 1; data[1] = 1;
        data[2] = (u8)bcd(head_lba / 4500); data[3] = (u8)bcd(head_lba / 75 % 60); data[4] = (u8)bcd(head_lba % 75);
        data[5] = (u8)bcd(at / 4500); data[6] = (u8)bcd(at / 75 % 60); data[7] = (u8)bcd(at % 75);
        reply(3, 20000, 8, data);
        break;
    }
    case 0x13: data[0] = stat; data[1] = 1; data[2] = 1; reply(3, 20000, 3, data); break;
    case 0x14: data[0] = stat; data[1] = 0; data[2] = 2; reply(3, 20000, 3, data); break;
    case 0x15:
    case 0x16:
        stop_reading();
        stat |= 0x40;
        reply_stat(3, 20000);
        stat &= ~0x40;
        head_lba = target_lba;
        seek_pending = 0;
        reply_stat(2, 400000);
        break;
    case 0x19:
        if (params[0] == 0x20)
            reply(3, 20000, 4, version);
        else if (params[0] == 0x22)
            reply(3, 20000, 10, (const u8*)"for Europe");
        else
            reply_stat(3, 20000);
        break;
    case 0x1A:
        reply_stat(3, 20000);
        data[0] = 2; data[1] = 0; data[2] = 0x20; data[3] = 0;
        memcpy(data + 4, region, 4);
        reply(2, 40000, 8, data);
        break;
    case 0x1E: reply_stat(3, 20000); reply_stat(2, 1000000); break;
    default:
        fprintf(stderr, "CD command %02x\n", c);
        data[0] = stat | 1; data[1] = 0x40;
        reply(5, 20000, 2, data);
    }
    param_count = 0;
}

void cd_event(void)
{
    if (queued == 0 || irq_flag != 0)
        return;
    irq_flag = queue[0].type;
    memcpy(response, queue[0].data, 16);
    response_count = queue[0].length;
    response_at = 0;
    memmove(queue, queue + 1, (size_t)--queued * sizeof(queue[0]));
    if (irq_flag & irq_enable)
        hw_irq(IRQ_CD);
}

void cd_read_event(void)
{
    u8 raw[2352];
    int i;

    if (!reading)
        return;
    disc_sector(head_lba++, raw);
    hw_schedule(EVENT_CD_READ, sector_cycles());
    if ((mode & 0x40) && (raw[18] & 0x44) == 0x44) {
        if (!(mode & 8) || (raw[16] == filter_file && raw[17] == filter_channel)) {
            host_audio_lock();
            xa_sector(raw);
            host_audio_unlock();
        }
        return;
    }
    if ((mode & 8) && (raw[18] & 0x44) == 0x44)
        return;
    memcpy(ready, raw, sizeof(ready));
    for (i = 0; i < queued; i++) {
        if (queue[i].type == 1) // still waiting to be reported; it gets this one
            return;
    }
    reply_stat(1, 0);
}

u32 cd_read(u32 address)
{
    switch (address & 3) {
    case 0:
        return index_ | (param_count == 0 ? 8 : 0) | (param_count < 16 ? 16 : 0) | (response_at < response_count ? 32 : 0) | (fifo_at < fifo_size ? 64 : 0);
    case 1: return response_at < response_count ? response[response_at++] : 0;
    case 2: return fifo_at < fifo_size ? fifo[fifo_at++] : 0;
    default: return index_ & 1 ? irq_flag | 0xE0u : irq_enable | 0xE0u;
    }
}

void cd_write(u32 address, u32 value)
{
    switch ((address & 3) * 4 + index_) {
    case 0: case 1: case 2: case 3: index_ = value & 3; break;
    case 4: command((u8)value); break;
    case 7: next_volume[2] = (u8)value; break;
    case 8:
        if (param_count < 16)
            params[param_count++] = (u8)value;
        break;
    case 9: irq_enable = value & 31; break;
    case 10: next_volume[0] = (u8)value; break;
    case 11: next_volume[3] = (u8)value; break;
    case 12:
        if (value & 0x80) {
            if (fifo_at >= fifo_size) {
                fifo_at = 0;
                fifo_size = mode & 0x20 ? 2340 : 2048;
                memcpy(fifo, ready + (mode & 0x20 ? 12 : 24), (size_t)fifo_size);
            }
        } else {
            fifo_at = fifo_size = 0;
        }
        break;
    case 13:
        irq_flag &= ~(value & 31);
        if (value & 0x40)
            param_count = 0;
        plan();
        break;
    case 14: next_volume[1] = (u8)value; break;
    case 15:
        if (value & 0x20)
            memcpy(volume, next_volume, 4);
        break;
    }
}

void cd_dma(u32 address, u32 words)
{
    u32 bytes = words * 4;

    for (; bytes > 0; bytes--, address++)
        ram[address & (RAM_SIZE - 1)] = fifo_at < fifo_size ? fifo[fifo_at++] : 0;
}

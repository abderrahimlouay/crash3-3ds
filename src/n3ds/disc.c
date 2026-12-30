// The disc image, read ahead in large blocks by a thread. The SD card takes about
// as long for one sector as for a whole block, and the game should not wait for it.
#include "../psx/psx.h"

#include <3ds.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SECTOR 2352
#define PER_BLOCK 32
#define BLOCKS 6
#define NOTHING 0xFFFFFFFFu

static struct {
    u32 number; // first sector / PER_BLOCK
    u32 used;
    int length; // bytes that could be read
    u8* data;
} blocks[BLOCKS];
static int file = -1;
static u32 uses;
static u32 wanted = NOTHING, ahead = NOTHING;
static LightLock lock;
static LightEvent work, arrived;
volatile unsigned disc_waits; // times the game had to wait

static int find(u32 number)
{
    int i;

    for (i = 0; i < BLOCKS; i++)
        if (blocks[i].number == number)
            return i;
    return -1;
}

static void loop(void* unused)
{
    while (1) {
        u32 number;
        int i, oldest = 0, length = 0;

        LightLock_Lock(&lock);
        number = wanted != NOTHING ? wanted : ahead;
        if (wanted != NOTHING)
            wanted = NOTHING;
        else
            ahead = NOTHING;
        if (number != NOTHING && find(number) >= 0)
            number = NOTHING;
        if (number != NOTHING) {
            for (i = 1; i < BLOCKS; i++)
                if (blocks[i].used < blocks[oldest].used)
                    oldest = i;
            blocks[oldest].number = NOTHING;
        }
        i = wanted != NOTHING || ahead != NOTHING;
        LightLock_Unlock(&lock);
        if (number == NOTHING) {
            LightEvent_Signal(&arrived);
            if (!i)
                LightEvent_Wait(&work);
            continue;
        }
        if (lseek(file, (off_t)number * PER_BLOCK * SECTOR, SEEK_SET) >= 0) {
            while (length < PER_BLOCK * SECTOR) {
                int got = read(file, blocks[oldest].data + length, (size_t)(PER_BLOCK * SECTOR - length));

                if (got <= 0)
                    break;
                length += got;
            }
        }
        LightLock_Lock(&lock);
        blocks[oldest].number = number;
        blocks[oldest].length = length;
        blocks[oldest].used = ++uses;
        LightLock_Unlock(&lock);
        LightEvent_Signal(&arrived);
    }
}

int disc_open(const char* path)
{
    int i;

    file = open(path, O_RDONLY);
    if (file < 0)
        return 0;
    LightLock_Init(&lock);
    LightEvent_Init(&work, RESET_ONESHOT);
    LightEvent_Init(&arrived, RESET_ONESHOT);
    for (i = 0; i < BLOCKS; i++) {
        blocks[i].number = NOTHING;
        blocks[i].data = malloc(PER_BLOCK * SECTOR);
        if (blocks[i].data == NULL)
            return 0;
    }
    return threadCreate(loop, NULL, 16 * 1024, 0x1A, -2, true) != NULL;
}

int disc_sector(u32 lba, u8* raw)
{
    u32 number = lba / PER_BLOCK;
    int at = (int)(lba % PER_BLOCK) * SECTOR;
    int waited = 0;

    while (1) {
        int i, ok = 0;

        LightLock_Lock(&lock);
        i = find(number);
        if (i >= 0) {
            ok = blocks[i].length >= at + SECTOR;
            if (ok)
                memcpy(raw, blocks[i].data + at, SECTOR);
            else
                memset(raw, 0, SECTOR);
            blocks[i].used = ++uses;
            if (find(number + 1) < 0)
                ahead = number + 1;
        } else {
            wanted = number;
        }
        waited |= i < 0;
        number = i < 0 ? number : NOTHING;
        i = wanted != NOTHING || ahead != NOTHING;
        LightLock_Unlock(&lock);
        if (i)
            LightEvent_Signal(&work);
        if (number == NOTHING) {
            disc_waits += (unsigned)waited;
            return ok;
        }
        LightEvent_Wait(&arrived);
    }
}

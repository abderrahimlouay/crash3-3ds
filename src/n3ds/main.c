// 3DS host: start-up, buttons, timing, and a record of the speed in perf.txt.
#include "../psx/gpu.h"
#include "../psx/recomp.h"
#include "gpu.h"
#include "sys.h"
#include "texcache.h"
#include "video.h"

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FOLDER "sdmc:/3ds/crash3"
#define DISC "crash3.eu.bin"
#define VBLANK_US 20000 // 50 Hz

u32 __stacksize__ = 1024 * 1024; // calls in the game are calls here

static char history[128 * 1024];
static size_t history_length;

uint64_t sys_time_us(void) { return (uint64_t)((double)svcGetSystemTick() / CPU_TICKS_PER_USEC); }

// ---- profiler: what runs, looked at about a thousand times a second

enum { AT_VBLANK = 1, AT_REST }; // in host_at, 0 is the game

static volatile u32 host_at;
static struct { u32 where, count; } samples[1024]; // by hash
static u32 sampled, sampled_vblank;

static void profile(void* unused)
{
    while (1) {
        u32 at;

        svcSleepThread(1000000);
        at = host_at;
        if (at == AT_REST)
            continue;
        sampled++;
        if (at == AT_VBLANK) {
            sampled_vblank++;
        } else {
            // Drawing shows as 2, 12, 22... by its stage.
            u32 where = cpu.where & 2 ? drawing_stage << 4 | 2 : cpu.where;
            u32 i = where * 0x9E3779B1u >> 22;
            int tries = 0;

            while (samples[i].count != 0 && samples[i].where != where && tries++ < 16)
                i = (i + 1) & 1023;
            if (samples[i].count == 0 || samples[i].where == where) {
                samples[i].where = where;
                samples[i].count++;
            }
        }
    }
}

// The functions that take the most time, in tenths of a percent.
static void save_profile(FILE* file)
{
    static u8 taken[1024];
    int n, i;

    if (sampled == 0)
        return;
    memset(taken, 0, sizeof(taken));
    fprintf(file, "\nprofile: %lu samples, vblank %lu\n", (unsigned long)sampled, (unsigned long)(sampled_vblank * 1000ull / sampled));
    for (n = 0; n < 60; n++) {
        int best = -1;

        for (i = 0; i < 1024; i++)
            if (!taken[i] && samples[i].count != 0 && (best < 0 || samples[i].count > samples[best].count))
                best = i;
        if (best < 0)
            break;
        taken[best] = 1;
        fprintf(file, "%08lx %lu\n", (unsigned long)samples[best].where, (unsigned long)(samples[best].count * 1000ull / sampled));
    }
}

static void save_history(void)
{
    FILE* file = fopen("perf.txt", "w");

    if (file != NULL) {
        fwrite(history, 1, history_length, file);
        save_profile(file);
        fclose(file);
    }
}

static _Noreturn void wait_and_exit(void)
{
    printf("\nPress START to exit.\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
    exit(1);
}

_Noreturn void host_fatal(const char* message)
{
    FILE* file = fopen("error.txt", "w");

    if (file != NULL) {
        fprintf(file, "%s\n", message);
        fclose(file);
    }
    printf("\n%s\n", message);
    wait_and_exit();
}

static u16 buttons(void)
{
    static const struct { u32 key; int bit; } map[] = {
        { KEY_SELECT, 0 }, { KEY_START, 3 }, { KEY_UP, 4 }, { KEY_RIGHT, 5 }, { KEY_DOWN, 6 }, { KEY_LEFT, 7 },
        { KEY_ZL, 8 }, { KEY_ZR, 9 }, { KEY_L, 10 }, { KEY_R, 11 }, { KEY_X, 12 }, { KEY_A, 13 }, { KEY_B, 14 }, { KEY_Y, 15 },
    };
    u32 held = hidKeysHeld();
    u16 result = 0xFFFF;
    size_t i;

    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (held & map[i].key)
            result &= (u16)~(1u << map[i].bit);
    return result;
}

static void measure(uint64_t busy, int picture)
{
    static uint64_t started, busy_sum, busy_max, waited_before;
    static u64 interpreted_before;
    static unsigned vblanks, pictures, seconds, triangles_before, decoded_before;
    static float drawing;
    uint64_t now = sys_time_us();
    char line[200];
    int length;

    if (started == 0)
        started = now;
    vblanks++;
    pictures += (unsigned)picture;
    busy_sum += busy;
    busy_max = busy > busy_max ? busy : busy_max;
    drawing += picture ? C3D_GetDrawingTime() : 0;
    if (now - started < 1000000)
        return;
    // vb: 50 is full speed. cpu: the game's work for each 20 ms vblank.
    length = snprintf(line, sizeof(line), "%4u: speed %3u%%  pictures %2u  cpu %5.1f max %5.1f (gpu wait %4.1f)  gpu %5.1f  tris %5u  new tex %3u  interp %6u  snd %2u%% core %d  missed %u  disc waits %u\n",
        seconds++, (unsigned)(vblanks * (uint64_t)VBLANK_US * 100 / (now - started)), pictures, busy_sum / 1000.0 / vblanks, busy_max / 1000.0,
        (gpu_waited - waited_before) / 1000.0 / vblanks, pictures ? drawing / pictures : 0, pictures ? (video_triangles - triangles_before) / pictures : 0,
        texcache_decoded - decoded_before, (unsigned)((cpu_interpreted - interpreted_before) / vblanks), audio_percent, audio_core, video_missed, disc_waits);
    if (length > 0 && history_length + (size_t)length < sizeof(history)) {
        memcpy(history + history_length, line, (size_t)length);
        history_length += (size_t)length;
    }
    if (seconds % 15 == 0) {
        save_history(); // in case the game does not end properly
        printf("speed %u%%, cpu %.1f ms\n", (unsigned)(vblanks * (uint64_t)VBLANK_US * 100 / (now - started)), busy_sum / 1000.0 / vblanks);
    }
    started = now;
    busy_sum = busy_max = 0;
    vblanks = pictures = 0;
    drawing = 0;
    waited_before = gpu_waited;
    triangles_before = video_triangles;
    decoded_before = texcache_decoded;
    interpreted_before = cpu_interpreted;
}

void host_vblank(void)
{
    static uint64_t due, resumed;
    uint64_t now;
    int picture;

    host_at = AT_VBLANK;
    picture = video_vblank();
    now = sys_time_us();
    measure(resumed == 0 ? 0 : now - resumed, picture);
    if (due == 0 || now > due + 100000)
        due = now; // too far behind to catch up
    if (now < due) {
        host_at = AT_REST;
        svcSleepThread((s64)(due - now) * 1000);
        host_at = AT_VBLANK;
    }
    due += VBLANK_US;
    if (!aptMainLoop())
        exit(0);
    hidScanInput();
    // START and SELECT together leave, saving perf.txt.
    if ((hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT))
        exit(0);
    pad_buttons = buttons();
    resumed = sys_time_us();
    host_at = 0;
}

int main(void)
{
    osSetSpeedupEnable(true);
    gfxInit(GSP_RGB5_A1_OES, GSP_RGB565_OES, false);
    atexit(gfxExit);
    consoleInit(GFX_BOTTOM, NULL);
    mkdir("sdmc:/3ds", 0777);
    mkdir(FOLDER, 0777);
    if (chdir(FOLDER) != 0 || !disc_open(DISC)) {
        printf("Game disc not found.\n\nCopy your own disc image of the\nEuropean version (SCES-01420) to\n" FOLDER "/" DISC "\n");
        wait_and_exit();
    }
    if (gpu_init() != 0) {
        printf("Cannot start the GPU.\n");
        wait_and_exit();
    }
    video_init();
    printf("Crash 3 for 3DS, test build\nSTART + SELECT: leave\n");
    if (!audio_init())
        printf("No sound: needs sdmc:/3ds/dspfirm.cdc\n");
    atexit(audio_exit);
    atexit(save_history);
    mem_init();
    hw_init();
    gp1(0);
    bios_init();
    recomp_init();
    threadCreate(profile, NULL, 4096, 0x19, -2, true);
    cpu_run(bios_load_program(), 0xFFFFFFFC);
    return 0;
}

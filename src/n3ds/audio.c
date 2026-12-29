// A thread that mixes the sound chip into NDSP buffers.
#include "../psx/psx.h"
#include "sys.h"

#include <3ds.h>
#include <string.h>

#define RATE 44100
#define FRAMES 1024
#define BUFFERS 3
#define STEP 64
#define BYTES (FRAMES * 2 * sizeof(s16))

static RecursiveLock lock;
static LightEvent done;
static ndspWaveBuf buffers[BUFFERS];
static s16* samples;
static Thread thread;
static volatile bool running;
volatile unsigned audio_percent;
volatile int audio_core = -1;

void host_audio_lock(void)
{
    if (running)
        RecursiveLock_Lock(&lock);
}

void host_audio_unlock(void)
{
    if (running)
        RecursiveLock_Unlock(&lock);
}

static void on_frame(void* unused) { LightEvent_Signal(&done); }

static void mix(s16* out)
{
    static uint64_t started, busy;
    uint64_t begin = sys_time_us();
    int at;

    // The game needs the lock too: hold it briefly.
    for (at = 0; at < FRAMES; at += STEP) {
        uint64_t from = sys_time_us();

        RecursiveLock_Lock(&lock);
        spu_mix(out + at * 2, STEP);
        RecursiveLock_Unlock(&lock);
        busy += sys_time_us() - from;
        svcSleepThread(20000);
    }
    if (begin - started > 1000000) {
        audio_percent = (unsigned)(busy * 100 / (begin - started));
        audio_core = svcGetProcessorID();
        started = begin;
        busy = 0;
    }
}

static void loop(void* unused)
{
    int next = 0;

    while (running) {
        ndspWaveBuf* buffer = &buffers[next];

        if (buffer->status != NDSP_WBUF_DONE && buffer->status != NDSP_WBUF_FREE) {
            LightEvent_Wait(&done);
            continue;
        }
        mix(buffer->data_pcm16);
        DSP_FlushDataCache(buffer->data_vaddr, BYTES);
        ndspChnWaveBufAdd(0, buffer);
        next = (next + 1) % BUFFERS;
    }
}

int audio_init(void)
{
    float volume[12] = { 1.0f, 1.0f };
    bool new_3ds = false;
    int i;

    if (R_FAILED(ndspInit()))
        return 0;
    samples = linearAlloc(BYTES * BUFFERS);
    if (samples == NULL)
        return 0;
    memset(samples, 0, BYTES * BUFFERS);
    RecursiveLock_Init(&lock);
    LightEvent_Init(&done, RESET_ONESHOT);
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    ndspChnSetMix(0, volume);
    for (i = 0; i < BUFFERS; i++) {
        buffers[i].data_vaddr = samples + i * FRAMES * 2;
        buffers[i].nsamples = FRAMES;
    }
    ndspSetCallback(on_frame, NULL);
    running = true;
    // Off the game's processor where the system allows it.
    APT_CheckNew3DS(&new_3ds);
    if (new_3ds)
        thread = threadCreate(loop, NULL, 32 * 1024, 0x18, 2, false);
    if (thread == NULL && R_SUCCEEDED(APT_SetAppCpuTimeLimit(70)))
        thread = threadCreate(loop, NULL, 32 * 1024, 0x18, 1, false);
    if (thread == NULL)
        thread = threadCreate(loop, NULL, 32 * 1024, 0x18, -2, false);
    if (thread == NULL)
        running = false;
    return running;
}

void audio_exit(void)
{
    if (!running)
        return;
    running = false;
    LightEvent_Signal(&done);
    threadJoin(thread, U64_MAX);
    threadFree(thread);
    ndspExit();
}

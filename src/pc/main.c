// Headless PC build, for tests. crash3 DISC FRAMES
//   PICTURES=DIR, EVERY=N, FROM=N  save the screen as PPM
//   INPUT=FRAME:button+button,...  held from that frame on; "none" for none
//   SOUND=FILE                     raw 44100 Hz stereo
//   VRAM=FILE                      VRAM at the end, as PPM
#include "../psx/gpu.h"
#include "../psx/recomp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static u32 last_frame;
static const char* pictures;
static u32 every = 100, from;
static FILE* sound;
static u64 before;

static void pixel(FILE* file, u16 c)
{
    fputc((c & 31) * 255 / 31, file);
    fputc((c >> 5 & 31) * 255 / 31, file);
    fputc((c >> 10 & 31) * 255 / 31, file);
}

#ifdef SIM // the 3DS renderer on a pretend GPU
int gpu_init(void);
void video_init(void);
int video_vblank(void);
#endif

static void save_screen(void)
{
    char name[512];
    FILE* file;
    s32 x, y;

    snprintf(name, sizeof(name), "%s/%05u.ppm", pictures, hw_frames);
    file = fopen(name, "wb");
    if (file == NULL)
        return;
    fprintf(file, "P6 %d %d 255\n", gpu.show_w, gpu.show_h);
    for (y = 0; y < gpu.show_h; y++)
        for (x = 0; x < gpu.show_w; x++)
            pixel(file, gpu.show ? vram[(gpu.show_y + y & 511) << 10 | (gpu.show_x + x & 1023)] : 0);
    fclose(file);
}

static u16 buttons_at(u32 frame)
{
    static const char* const names[] = { "select", "l3", "r3", "start", "up", "right", "down", "left", "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
    const char* at = getenv("INPUT");
    u16 held = 0;

    while (at != NULL && *at != '\0') {
        char* end;
        u32 when = (u32)strtoul(at, &end, 10);
        const char* next = strchr(end, ',');
        size_t length = next != NULL ? (size_t)(next - end) : strlen(end);
        int i;

        if (when > frame)
            break;
        held = 0;
        while (length > 0) {
            size_t word;

            end++;
            length--;
            word = strcspn(end, "+,");
            for (i = 0; i < 16; i++)
                if (strlen(names[i]) == word && memcmp(names[i], end, word) == 0)
                    held |= (u16)(1 << i);
            end += word;
            length -= word;
        }
        at = next != NULL ? next + 1 : NULL;
    }
    return held;
}

void host_audio_lock(void) { }
void host_audio_unlock(void) { }

void host_fatal(const char* message)
{
    fprintf(stderr, "%s\n", message);
    exit(1);
}

void host_vblank(void)
{
    static s16 buffer[882 * 2];

#ifdef SIM
    video_vblank();
#endif
    pad_buttons = (u16)~buttons_at(hw_frames);
    spu_mix(buffer, 882);
    if (sound != NULL)
        fwrite(buffer, sizeof(buffer), 1, sound);
    if (pictures != NULL && hw_frames >= from && (hw_frames - from) % every == 0)
        save_screen();
    if (hw_frames % 500 == 0) {
        fprintf(stderr, "[frame %u: pc %08x, %llu instructions a frame interpreted, %llu primitives]\n", hw_frames, cpu.pc,
            (unsigned long long)(cpu_interpreted - before) / 500, (unsigned long long)gpu_primitives);
        before = cpu_interpreted;
    }
    if (hw_frames >= last_frame) {
        const char* path = getenv("VRAM");
        FILE* file = path != NULL ? fopen(path, "wb") : NULL;
        int i;

        if (file != NULL) {
            fprintf(file, "P6 1024 512 255\n");
            for (i = 0; i < 1024 * 512; i++)
                pixel(file, vram[i]);
            fclose(file);
        }
        if (sound != NULL)
            fclose(sound);
        exit(0);
    }
}

int main(int argc, char** argv)
{
    if (argc < 3 || !disc_open(argv[1])) {
        fprintf(stderr, "usage: crash3 DISC.bin FRAMES\n");
        return 2;
    }
    last_frame = (u32)strtoul(argv[2], NULL, 10);
    pictures = getenv("PICTURES");
    if (getenv("EVERY") != NULL)
        every = (u32)strtoul(getenv("EVERY"), NULL, 10);
    if (getenv("FROM") != NULL)
        from = (u32)strtoul(getenv("FROM"), NULL, 10);
    if (getenv("SOUND") != NULL)
        sound = fopen(getenv("SOUND"), "wb");
#ifdef SIM
    gpu_init();
    video_init();
#endif
    mem_init();
    hw_init();
    gp1(0);
    bios_init();
    recomp_init();
#ifdef VERIFY
    verify_run(bios_load_program());
#else
    cpu_run(bios_load_program(), 0xFFFFFFFC);
#endif
    return 0;
}

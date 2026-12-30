#include "gpu.h"

#include <3ds.h>
#include <citro3d.h>
#include <stdlib.h>
#include <string.h>

#include "draw_shader_shbin.h"
#include "sys.h"
#include "texcache.h"

#define MAX_VERTICES 49152
#define COMMAND_BYTES (512 * 1024)
#define IMAGES 2
#define SCREEN_W 400
#define SCREEN_H 240
#define PICTURE_W 320 // 4:3

static C3D_Tex atlas;
static C3D_Tex frame_textures[2];
static C3D_RenderTarget* frame_targets[2];
static C3D_RenderTarget* screen;
static C3D_Tex images[IMAGES];
static int image_index;
static int images_used; // in this frame

static DVLB_s* shader_binary;
static shaderProgram_s program;
static int projection_uniform;
static int texture_uniform;

static struct GpuVertex* vertices;
static int vertex_count;
static int batch_start;
static enum GpuBlend batch_blend;
static enum GpuSource batch_source;
static int bound = -1; // enum GpuSource, or -1
static bool frame_open;
static bool ready;
uint64_t gpu_waited;
volatile unsigned drawing_stage;

static void set_blend(enum GpuBlend blend)
{
    GPU_BLENDEQUATION equation = GPU_BLEND_ADD;
    GPU_BLENDFACTOR source = GPU_ONE;
    GPU_BLENDFACTOR destination = GPU_ONE;

    switch (blend) {
    case BLEND_ADD:
        break;
    case BLEND_SUBTRACT:
        equation = GPU_BLEND_REVERSE_SUBTRACT;
        break;
    case BLEND_ADD_QUARTER:
        C3D_BlendingColor(0x40000000);
        source = GPU_CONSTANT_ALPHA;
        break;
    case BLEND_AVERAGE:
    case BLEND_OPAQUE:
        source = GPU_SRC_ALPHA;
        destination = GPU_ONE_MINUS_SRC_ALPHA;
        break;
    }
    // The alpha of what is drawn on stays 1.
    C3D_AlphaBlend(equation, GPU_BLEND_ADD, source, destination, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA);
}

static void bind_source(enum GpuSource source);

static void flush_batch(void)
{
    if (vertex_count > batch_start) {
        const unsigned before = drawing_stage;

        drawing_stage = STAGE_BATCH;
        set_blend(batch_blend);
        bind_source(batch_source);
        C3D_DrawArrays(GPU_TRIANGLES, batch_start, vertex_count - batch_start);
        drawing_stage = before;
    }
    batch_start = vertex_count;
}

static void bind_texture(C3D_Tex* texture, bool top_first)
{
    float u = 1.0f / (16.0f * texture->width);
    float v = 1.0f / (16.0f * texture->height);

    C3D_TexBind(0, texture);
    // Texture memory starts at t = 1. Frame buffers are drawn with y upwards,
    // which puts their first line at t = 0 instead.
    C3D_FVUnifSet(GPU_VERTEX_SHADER, texture_uniform, u, top_first ? -v : v, 0, top_first ? 1 : 0);
}

static void bind_source(enum GpuSource source)
{
    if (source == bound)
        return;
    bound = source;
    if (source == SOURCE_ATLAS)
        bind_texture(&atlas, true);
    else
        bind_texture(&frame_textures[source - SOURCE_FRAME_0], false);
}

static bool create_image(C3D_Tex* texture, int width, int height, bool vram)
{
    if (vram ? !C3D_TexInitVRAM(texture, width, height, GPU_RGBA5551) : !C3D_TexInit(texture, width, height, GPU_RGBA5551))
        return false;
    C3D_TexSetFilter(texture, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(texture, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    return true;
}

int gpu_init(void)
{
    C3D_AttrInfo* attributes;
    C3D_BufInfo* buffers;
    C3D_TexEnv* combiner;
    int i;

    if (!C3D_Init(COMMAND_BYTES))
        return -1;
    screen = C3D_RenderTargetCreate(SCREEN_H, SCREEN_W, GPU_RB_RGBA5551, -1);
    vertices = linearAlloc(MAX_VERTICES * sizeof(*vertices));
    if (screen == NULL || vertices == NULL || !create_image(&atlas, ATLAS_SIZE, ATLAS_SIZE, false))
        return -1;
    memset(atlas.data, 0, atlas.size);
    C3D_TexFlush(&atlas);
    for (i = 0; i < 2; i++) {
        if (!create_image(&frame_textures[i], FRAME_W, FRAME_H, true))
            return -1;
        frame_targets[i] = C3D_RenderTargetCreateFromTex(&frame_textures[i], GPU_TEXFACE_2D, 0, -1);
        if (frame_targets[i] == NULL)
            return -1;
        C3D_RenderTargetClear(frame_targets[i], C3D_CLEAR_COLOR, 0, 0);
    }
    for (i = 0; i < IMAGES; i++) {
        if (!create_image(&images[i], FRAME_W, FRAME_H, false))
            return -1;
        memset(images[i].data, 0, images[i].size);
    }
    C3D_RenderTargetSetOutput(screen, GFX_TOP, GFX_LEFT,
        GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0)
            | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB5A1) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB5A1)
            | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));

    shader_binary = DVLB_ParseFile((u32*)draw_shader_shbin, draw_shader_shbin_size);
    if (shader_binary == NULL)
        return -1;
    shaderProgramInit(&program);
    shaderProgramSetVsh(&program, &shader_binary->DVLE[0]);
    C3D_BindProgram(&program);
    projection_uniform = shaderInstanceGetUniformLocation(program.vertexShader, "projection");
    texture_uniform = shaderInstanceGetUniformLocation(program.vertexShader, "texture");

    attributes = C3D_GetAttrInfo();
    AttrInfo_Init(attributes);
    AttrInfo_AddLoader(attributes, 0, GPU_SHORT, 2);
    AttrInfo_AddLoader(attributes, 1, GPU_SHORT, 2);
    AttrInfo_AddLoader(attributes, 2, GPU_UNSIGNED_BYTE, 4);
    buffers = C3D_GetBufInfo();
    BufInfo_Init(buffers);
    BufInfo_Add(buffers, vertices, sizeof(*vertices), 3, 0x210);

    // texel * colour * 2, so that a colour of 128 leaves the texel as it is
    combiner = C3D_GetTexEnv(0);
    C3D_TexEnvInit(combiner);
    C3D_TexEnvSrc(combiner, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
    C3D_TexEnvFunc(combiner, C3D_RGB, GPU_MODULATE);
    C3D_TexEnvFunc(combiner, C3D_Alpha, GPU_MODULATE);
    C3D_TexEnvScale(combiner, C3D_RGB, GPU_TEVSCALE_2);

    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_AlphaTest(true, GPU_GREATER, 0);
    ready = true;
    atexit(gpu_exit);
    return 0;
}

void gpu_exit(void)
{
    if (!ready)
        return;
    ready = false;
    if (frame_open)
        C3D_FrameEnd(0);
    C3D_Fini();
}

uint16_t* gpu_atlas(void) { return atlas.data; }

int gpu_begin(void)
{
    uint64_t from;

    if (frame_open)
        return 0;
    from = sys_time_us();
    drawing_stage = STAGE_BEGIN;
    C3D_FrameBegin(0);
    drawing_stage = STAGE_LIST;
    gpu_waited += sys_time_us() - from;
    frame_open = true;
    bound = -1;
    vertex_count = batch_start = 0;
    images_used = 0;
    return 1;
}

static void flush_texels(uint16_t* at, unsigned count) { GSPGPU_FlushDataCache(at, count * sizeof(*at)); }

// Hands everything written by the CPU to the GPU and runs the commands so far.
static void end_frame(void)
{
    flush_batch();
    if (vertex_count > 0)
        GSPGPU_FlushDataCache(vertices, vertex_count * sizeof(*vertices));
    texcache_flush(flush_texels);
    C3D_FrameEnd(0);
}

void gpu_target(int frame, int left, int top, int right, int bottom)
{
    flush_batch();
    drawing_stage = STAGE_TARGET;
    C3D_FrameDrawOn(frame_targets[frame]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, projection_uniform, 2.0f / (16 * FRAME_W), 0, 0, -1);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, projection_uniform + 1, 0, 2.0f / (16 * FRAME_H), 0, -1);
    bound = -1;
    if (right > left && bottom > top)
        C3D_SetScissor(GPU_SCISSOR_NORMAL, left, top, right, bottom);
    else
        C3D_SetScissor(GPU_SCISSOR_NORMAL, FRAME_W - 1, FRAME_H - 1, FRAME_W, FRAME_H);
    drawing_stage = STAGE_LIST;
}

struct GpuVertex* gpu_triangles(enum GpuBlend blend, enum GpuSource source, int count)
{
    struct GpuVertex* result;

    if (vertex_count + count > MAX_VERTICES - 6 * 8) // some left for pictures
        return NULL;
    if (blend == BLEND_AVERAGE)
        blend = BLEND_OPAQUE;
    if (blend != batch_blend || source != batch_source) {
        flush_batch();
        batch_blend = blend;
        batch_source = source;
    }
    result = &vertices[vertex_count];
    vertex_count += count;
    return result;
}

uint16_t* gpu_image(void)
{
    if (images_used == IMAGES) {
        // The GPU has yet to read them all: let it finish.
        end_frame();
        C3D_FrameBegin(0);
        images_used = 0;
    }
    images_used++;
    image_index = (image_index + 1) % IMAGES;
    return images[image_index].data;
}

// Draws one textured rectangle at once, outside of batches.
static void draw_picture(int x, int y, int w, int h, int u, int v, int source_w, int source_h)
{
    static const u8 order[6] = { 0, 1, 2, 2, 1, 3 };
    int i;

    if (vertex_count + 6 > MAX_VERTICES)
        return;
    for (i = 0; i < 6; i++) {
        bool right = order[i] & 1;
        bool low = order[i] >> 1;

        vertices[vertex_count++] = (struct GpuVertex) {
            (x + (right ? w : 0)) * 16, (y + (low ? h : 0)) * 16,
            (u + (right ? source_w : 0)) * 16, (v + (low ? source_h : 0)) * 16,
            128, 128, 128, 255
        };
    }
    set_blend(BLEND_OPAQUE);
    C3D_DrawArrays(GPU_TRIANGLES, batch_start, 6);
    batch_start = vertex_count;
}

void gpu_image_to_frame(int frame, int x, int y, int w, int h)
{
    C3D_TexFlush(&images[image_index]);
    gpu_target(frame, 0, 0, FRAME_W, FRAME_H);
    bind_texture(&images[image_index], true);
    draw_picture(x, y, w, h, x, y, w, h);
}

void gpu_copy_frame(int from, int to)
{
    gpu_target(to, 0, 0, FRAME_W, FRAME_H);
    bind_texture(&frame_textures[from], false);
    draw_picture(0, 0, FRAME_W, FRAME_H, 0, 0, FRAME_W, FRAME_H);
}

void gpu_present(int frame, int w, int h)
{
    flush_batch();
    C3D_RenderTargetClear(screen, C3D_CLEAR_COLOR, 0, 0);
    C3D_FrameDrawOn(screen);
    if (frame >= 0) {
        C3D_Tex* texture = &frame_textures[frame];

        C3D_TexSetFilter(texture, GPU_LINEAR, GPU_LINEAR);
        // The panel is mounted sideways: its x runs up, its y from left to right.
        C3D_FVUnifSet(GPU_VERTEX_SHADER, projection_uniform, 0, -2.0f / (16 * SCREEN_H), 0, 1);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, projection_uniform + 1, -2.0f / (16 * SCREEN_W), 0, 0, 1);
        bind_texture(texture, false);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        draw_picture((SCREEN_W - PICTURE_W) / 2, 0, PICTURE_W, SCREEN_H, 0, 0, w, h);
        C3D_AlphaTest(true, GPU_GREATER, 0);
        C3D_TexSetFilter(texture, GPU_NEAREST, GPU_NEAREST);
    }
    bound = -1;
    end_frame();
    frame_open = false;
}

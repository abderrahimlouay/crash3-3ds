#include "texcache.h"
#include "gpu.h"
#include "sys.h"

#include <stddef.h>
#include <string.h>

// The atlas is cut in blocks, each holding slots of one size.
#define BLOCK_W 256
#define BLOCK_H 64
#define COLUMNS (ATLAS_SIZE / BLOCK_W)
#define ROWS (ATLAS_SIZE / BLOCK_H)
#define BLOCKS (COLUMNS * ROWS)
#define SLOTS 256 // of 8x8 in a block
#define HASH 4096
#define NONE 0xFFFF

struct Block {
    uint8_t log_w, log_h; // of its slots; 0 when free
    uint8_t part;         // of a taller slot that starts further up
    uint16_t count;       // slots
    uint16_t hand;
    uint32_t used;        // latest use of any slot
};

static const uint16_t* vram;
static uint16_t* atlas;
static struct Block blocks[BLOCKS];
static struct Tex slots[BLOCKS][SLOTS] __attribute__((aligned(32))); // index: block << 8 | slot
static uint16_t buckets[HASH];
static uint32_t versions[32][64]; // of 16x16 VRAM cells
static uint32_t writes = 1;
static uint32_t frame = 2;
static uint32_t dirty[ATLAS_SIZE / 8 / 32]; // rows of tiles
unsigned texcache_decoded;

static struct Tex* tex_at(unsigned index) { return &slots[index >> 8][index & 255]; }

static uint16_t* tile_at(int x, int y) { return atlas + (y / 8 * (ATLAS_SIZE / 8) + x / 8) * 64; }

void texcache_init(const uint16_t* source, uint16_t* destination)
{
    vram = source;
    atlas = destination;
    memset(blocks, 0, sizeof(blocks));
    memset(buckets, 0xFF, sizeof(buckets));
    // The first block stays white, for what has no texture.
    blocks[0].part = 1;
    blocks[0].log_h = 3;
    memset(tile_at(0, 0), 0xFF, 64 * sizeof(*atlas));
    dirty[0] = 1;
}

void texcache_begin_frame(void) { frame++; }

void texcache_touch(int x, int y, int w, int h)
{
    int right = x + w > 1024 ? 1024 : x + w;
    int bottom = y + h > 512 ? 512 : y + h;
    int i, k;

    if (x >= right || y >= bottom)
        return;
    writes++;
    for (i = y / 16; i <= (bottom - 1) / 16; i++)
        for (k = x / 16; k <= (right - 1) / 16; k++)
            versions[i][k]++;
}

void texcache_flush(void (*flush)(uint16_t* at, unsigned count))
{
    int row, end;

    for (row = 0; row < ATLAS_SIZE / 8; row = end + 1) {
        for (end = row; end < ATLAS_SIZE / 8 && (dirty[end / 32] >> (end % 32) & 1); end++) { }
        if (end > row)
            flush(atlas + row * ATLAS_SIZE * 8, (unsigned)(end - row) * ATLAS_SIZE * 8);
    }
    memset(dirty, 0, sizeof(dirty));
}

// Changes whenever VRAM under the texture or its palette does.
static uint32_t version_of(unsigned page, unsigned clut, int u0, int v0, int u1, int v1)
{
    unsigned depth = page >> 7 & 3;
    unsigned shift = depth > 2 ? 0 : 2 - depth;
    unsigned left = ((page & 15) * 64 + ((unsigned)u0 >> shift)) / 16;
    unsigned right = ((page & 15) * 64 + ((unsigned)u1 >> shift)) / 16;
    unsigned top = ((page >> 4 & 1) * 256 + (unsigned)v0) / 16;
    unsigned bottom = ((page >> 4 & 1) * 256 + (unsigned)v1) / 16;
    uint32_t sum = 0;
    unsigned x, y;

    for (y = top; y <= bottom; y++)
        for (x = left; x <= right; x++)
            sum += versions[y][x & 63];
    if (depth < 2) {
        const uint32_t* row = versions[(clut >> 6 & 511) / 16];

        for (x = 0; x < (depth == 0 ? 1u : 16u); x++)
            sum += row[(clut + x) & 63];
    }
    return sum;
}

// PS1 ABBBBBGGGGGRRRRR to PICA RRRRRGGGGGBBBBBA, visible.
static uint16_t to_pica(uint32_t p) { return (uint16_t)((p & 0x1F) << 11 | (p & 0x3E0) << 1 | (p >> 9 & 0x3E) | 1); }

static void decode(struct Tex* tex, unsigned page, unsigned clut, int u0, int v0, int u1, int v1, enum TexVariant variant)
{
    static const uint8_t spread[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
    unsigned depth = page >> 7 & 3;
    unsigned colours = depth == 0 ? 16 : depth == 1 ? 256 : 0;
    const uint16_t* palette = vram + (clut >> 6 & 511) * 1024;
    uint16_t converted[256];
    uint8_t kind[256]; // 1 opaque, 2 blended
    unsigned kinds = 0;
    unsigned seen = 0; // 4 bit colours
    unsigned i;
    int u, v;

#define CONVERT(raw, k) ((k) != 0 && (variant == TEX_ALL || (k) == (variant == TEX_BLEND ? 2 : 1)) ? to_pica(raw) : 0)
    for (i = 0; i < colours; i++) {
        uint16_t raw = palette[((clut & 63) * 16 + i) & 1023];

        kind[i] = raw == 0 ? 0 : raw >> 15 ? 2 : 1;
        converted[i] = CONVERT(raw, kind[i]);
    }
    for (v = v0; v <= v1; v++) {
        const uint16_t* line = vram + ((page >> 4 & 1) * 256 + (unsigned)v) * 1024;
        unsigned start = (page & 15) * 64;
        int y = tex->y + v - v0;
        uint16_t* row = tile_at(0, y) + (spread[y & 7] << 1);
        int x = tex->x;

        u = u0;
        // Slots begin at a multiple of 8: whole rows of tiles.
        if (depth == 0) {
            for (; u + 7 <= u1; u += 8, x += 8) {
                uint16_t* out = row + (x >> 3) * 64;
                unsigned at = start + ((unsigned)u >> 2);
                uint32_t bits = line[at & 1023] | (uint32_t)line[(at + 1) & 1023] << 16;

                if (u & 3)
                    bits = bits >> (u & 3) * 4 | (uint32_t)line[(at + 2) & 1023] << (32 - (u & 3) * 4);
                seen |= 1u << (bits & 15) | 1u << (bits >> 4 & 15) | 1u << (bits >> 8 & 15) | 1u << (bits >> 12 & 15)
                    | 1u << (bits >> 16 & 15) | 1u << (bits >> 20 & 15) | 1u << (bits >> 24 & 15) | 1u << (bits >> 28);
                out[0] = converted[bits & 15];
                out[1] = converted[bits >> 4 & 15];
                out[4] = converted[bits >> 8 & 15];
                out[5] = converted[bits >> 12 & 15];
                out[16] = converted[bits >> 16 & 15];
                out[17] = converted[bits >> 20 & 15];
                out[20] = converted[bits >> 24 & 15];
                out[21] = converted[bits >> 28];
            }
        } else if (depth == 1) {
            for (; u + 7 <= u1; u += 8, x += 8) {
                uint16_t* out = row + (x >> 3) * 64;
                unsigned at = start + ((unsigned)u >> 1);
                int k;

                for (k = 0; k < 4; k++, out += k & 1 ? 4 : 12) {
                    unsigned two = u & 1 ? line[(at + (unsigned)k) & 1023] >> 8 | (line[(at + (unsigned)k + 1) & 1023] & 255u) << 8 : line[(at + (unsigned)k) & 1023];

                    kinds |= kind[two & 255] | kind[two >> 8];
                    out[0] = converted[two & 255];
                    out[1] = converted[two >> 8];
                }
            }
        }
        for (; u <= u1; u++, x++) {
            uint16_t* out = row + (x >> 3) * 64 + spread[x & 7];

            if (depth == 0) {
                i = line[(start + ((unsigned)u >> 2)) & 1023] >> (u & 3) * 4 & 15;
                kinds |= kind[i];
                *out = converted[i];
            } else if (depth == 1) {
                i = line[(start + ((unsigned)u >> 1)) & 1023] >> (u & 1) * 8 & 255;
                kinds |= kind[i];
                *out = converted[i];
            } else {
                uint16_t raw = line[(start + (unsigned)u) & 1023];
                unsigned k = raw == 0 ? 0 : raw >> 15 ? 2 : 1;

                kinds |= k;
                *out = CONVERT(raw, k);
            }
        }
    }
    for (i = 0; i < 16; i++)
        kinds |= seen >> i & 1 ? kind[i] : 0u;
    tex->has_opaque = kinds & 1;
    tex->has_blend = kinds >> 1;
    for (i = (unsigned)tex->y / 8; i <= (unsigned)(tex->y + v1 - v0) / 8; i++)
        dirty[i / 32] |= 1u << (i % 32);
    texcache_decoded++;
}

static unsigned bucket_of(uint32_t a, uint32_t b)
{
    uint32_t hash = a * 2654435761u ^ b * 2246822519u;

    return (hash ^ hash >> 15) & (HASH - 1);
}

static void drop(unsigned index)
{
    struct Tex* tex = tex_at(index);
    uint16_t* link;

    if (!tex->live)
        return;
    link = &buckets[bucket_of(tex->key[0], tex->key[1])];
    while (*link != index)
        link = &tex_at(*link)->next;
    *link = tex->next;
    tex->live = 0;
}

static void free_block(unsigned b)
{
    unsigned i;

    for (i = 0; i < blocks[b].count; i++)
        drop(b << 8 | i);
    blocks[b].log_w = 0;
    blocks[b].count = 0;
    blocks[b].used = 0;
}

// A slot neither this frame nor the last one used, as the GPU may still read it.
static int take_slot(int log_w, int log_h)
{
    int rows = log_h > 6 ? 1 << (log_h - 6) : 1;
    unsigned best = BLOCKS;
    uint32_t best_used = frame - 1;
    unsigned b, i;

    for (b = 0; b < BLOCKS; b++) {
        struct Block* block = &blocks[b];

        if (block->log_w != log_w || block->log_h != log_h || block->part)
            continue;
        for (i = 0; i < block->count; i++) {
            unsigned slot = block->hand;

            block->hand = (uint16_t)(slot + 1 == block->count ? 0 : slot + 1);
            // Leave recently used ones alone while there may be free blocks.
            if (!slots[b][slot].live || frame - slots[b][slot].used > 60)
                return (int)(b << 8 | slot);
        }
    }
    // Another block (or a column of them), the one unused for longest.
    for (b = 0; b < BLOCKS; b++) {
        uint32_t used = 0;
        int whole = b / COLUMNS % (unsigned)rows == 0;

        for (i = 0; whole && i < (unsigned)rows; i++) {
            const struct Block* block = &blocks[b + i * COLUMNS];

            if (block->part || (block->log_h > 6 && (rows == 1 || block->log_h != log_h)))
                whole = rows > 1 && block->part && blocks[b].log_h == log_h;
            used = block->used > used ? block->used : used;
        }
        if (whole && used < best_used) {
            best = b;
            best_used = used;
        }
    }
    if (best < BLOCKS) {
        struct Block* block = &blocks[best];
        int across = BLOCK_W >> log_w;
        int count = rows > 1 ? across : across * (BLOCK_H >> log_h);

        for (i = 0; i < (unsigned)rows; i++) {
            free_block(best + i * COLUMNS);
            blocks[best + i * COLUMNS].part = i > 0;
            blocks[best + i * COLUMNS].log_h = (uint8_t)log_h;
        }
        block->log_w = (uint8_t)log_w;
        block->count = (uint16_t)count;
        block->hand = 0;
        for (i = 0; i < (unsigned)count; i++) {
            slots[best][i].live = 0;
            slots[best][i].x = (int16_t)(best % COLUMNS * BLOCK_W + (i % (unsigned)across << log_w));
            slots[best][i].y = (int16_t)(best / COLUMNS * BLOCK_H + (i / (unsigned)across << log_h));
        }
        return (int)(best << 8);
    }
    for (b = 0; b < BLOCKS; b++)
        if (blocks[b].log_w == log_w && blocks[b].log_h == log_h && !blocks[b].part)
            for (i = 0; i < blocks[b].count; i++)
                if (frame - slots[b][i].used > 1)
                    return (int)(b << 8 | i);
    return -1;
}

static int log_of(int size)
{
    return size <= 8 ? 3 : 32 - __builtin_clz((unsigned)size - 1);
}

const struct Tex* texcache_get(unsigned page, unsigned clut, int u0, int v0, int u1, int v1, enum TexVariant variant)
{
    int log_w = log_of(u1 - u0 + 1), log_h = log_of(v1 - v0 + 1);
    uint32_t a = (page & 0x19F) | (clut & 0x7FFF) << 9 | (uint32_t)variant << 24 | (uint32_t)(log_w - 3) << 26 | (uint32_t)(log_h - 3) << 29;
    uint32_t b = (uint32_t)u0 | (uint32_t)v0 << 8;
    uint16_t* bucket;
    uint32_t version;
    struct Tex* tex;
    unsigned index;
    int taken;

    if ((page >> 7 & 3) >= 2)
        a &= ~(0x7FFFu << 9);
    bucket = &buckets[bucket_of(a, b)];
    // The slot is filled whole, so that other triangles of this size find it.
    u1 = u0 + (1 << log_w) - 1 > 255 ? 255 : u0 + (1 << log_w) - 1;
    v1 = v0 + (1 << log_h) - 1 > 255 ? 255 : v0 + (1 << log_h) - 1;
    for (index = *bucket; index != NONE; index = tex->next) {
        tex = tex_at(index);
        if (tex->key[0] != a || tex->key[1] != b)
            continue;
        if (tex->checked != writes) {
            if (tex->versions != version_of(page, clut, u0, v0, u1, v1)) {
                // The GPU may be reading it: the new contents go elsewhere.
                drop(index);
                break;
            }
            tex->checked = writes;
        }
        if (tex->used != frame)
            tex->used = blocks[index >> 8].used = frame;
        return tex;
    }
    taken = take_slot(log_w, log_h);
    if (taken < 0)
        return NULL;
    version = version_of(page, clut, u0, v0, u1, v1);
    drop((unsigned)taken);
    tex = tex_at((unsigned)taken);
    tex->key[0] = a;
    tex->key[1] = b;
    tex->versions = version;
    tex->checked = writes;
    tex->used = blocks[taken >> 8].used = frame;
    tex->live = 1;
    tex->next = *bucket;
    *bucket = (uint16_t)taken;
    drawing_stage = STAGE_TEXTURE;
    decode(tex, page, clut, u0, v0, u1, v1, variant);
    drawing_stage = STAGE_LIST;
    return tex;
}

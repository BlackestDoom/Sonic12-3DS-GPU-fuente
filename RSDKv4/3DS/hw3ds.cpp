#include "RetroEngine.hpp"

#if RETRO_PLATFORM == RETRO_3DS && RETRO_HARDWARE_RENDER

#include <citro3d.h>
#include <cmath>
#include <cstring>
#include "vshader_shbin.h"

#define TRACE(...) n3ds_Trace(__VA_ARGS__)

// ---------------------------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------------------------
#define ATLAS_SIZE      (TEXTURE_SIZE)            // 1024
#define ATLAS_TEXELS    (ATLAS_SIZE * ATLAS_SIZE) // 1M
#define BLOCK_TEXELS    (512)                     // 8 consecutive 8x8 tiles in swizzled order
#define BLOCK_COUNT     (ATLAS_TEXELS / BLOCK_TEXELS)
#define BLOCK_WORDS     (BLOCK_COUNT / 32)

#define MAX_SEGMENTS    (512)
#define MAX_RUNS        (16)
#define MAX_RUNSETS     (64)

#define TOP_WIDTH       (400)
#define TOP_HEIGHT      (240)

#define DISPLAY_TRANSFER_FLAGS                                                                                                                      \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8)                   \
     | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

// ---------------------------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------------------------
struct PaletteRun {
    short start;
    short end;
    byte pal;
};

struct RunSet {
    byte count;
    PaletteRun runs[MAX_RUNS];
};

struct Segment {
    int indexStart;
    byte blend;
    byte runSet;
};

struct PaletteTexture {
    bool allocated;
    bool valid;
    bool failed;
    uint lastSyncFrame;
    C3D_Tex tex;
    ushort baked[PALETTE_SIZE];
    uint usedMask[BLOCK_WORDS]; // blocks of the texture that hold (non transparent) data from the last full bake
};

// ---------------------------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------------------------
static DVLB_s *vshaderDVLB = NULL;
static shaderProgram_s program;
static int ulocProj = -1, ulocModelView = -1, ulocTex = -1;
static C3D_RenderTarget *topTarget = NULL;

static HWDrawVertex *vbo2D   = NULL; // linear memory copies the GPU reads from
static HWDrawVertex3D *vbo3D = NULL;
static ushort *ibo         = NULL;
static HWDrawVertex *vboMask = NULL;

#define MAX_LIVE_PALETTES 3
static PaletteTexture palTex[PALETTE_COUNT];
static byte *atlasIndex = NULL;                // palette index per texel, in GPU (swizzled) order
static uint blockMask[PALETTE_SIZE][BLOCK_WORDS]; // which blocks contain each colour index
static uint blockUsed[BLOCK_WORDS];                // blocks of the atlas with anything in them (incl. the white square)

// --- timing (reported to the trace every PERF_INTERVAL presents)
#define PERF_INTERVAL 300
static uint perfSlow20 = 0, perfSlow33 = 0, perfWorstMs = 0, perfWorstLogicMs = 0;
static u64 perfLastEnter = 0;
static u64 perfLastEnd = 0, perfLogic = 0, perfWait = 0, perfBake = 0, perfSubmit = 0, perfEnd = 0;
static uint perfFrames = 0, perfFullBakes = 0, perfPartialBakes = 0, perfBlocks = 0, perfVerts = 0, perfSteps = 0, perfSegs = 0, perfVerts3D = 0;
static uint whiteTexels[TILE_SIZE * TILE_SIZE];    // swizzled offsets of the plain white 16x16 square
static bool atlasLoaded = false;
static uint hwFrameCounter = 1;

static Segment segments[MAX_SEGMENTS];
static int segmentCount = 0;
static RunSet runSets[MAX_RUNSETS];
static int runSetCount   = 0;
static int curBlend      = HW3DS_BLEND_ALPHA;
static int curRunSet     = 0;
static int boundBlend    = -1;
static int boundTexture  = -1;
static int maskedRunSet  = -1;

// saved lists (pause menu)
static HWDrawVertex *savedVerts     = NULL;
static HWDrawVertex3D *savedVerts3D = NULL;
static Segment *savedSegments     = NULL;
static RunSet *savedRunSets       = NULL;
static ushort savedVertexSize, savedIndexSize, savedIndexSizeOpaque, savedVertexSizeOpaque;
static ushort savedVertexSize3D, savedIndexSize3D;
static int savedSegmentCount, savedRunSetCount;
static bool savedRender3D;
static float savedFloor[4];

// ---------------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------------
static inline uint MortonInterleave(uint x, uint y)
{
    x = (x | (x << 2)) & 0x33;
    x = (x | (x << 1)) & 0x55;
    y = (y | (y << 2)) & 0x33;
    y = (y | (y << 1)) & 0x55;
    return x | (y << 1);
}

// Texel (x, y) of the atlas image (y = 0 is the top row) -> offset in the GPU texture.
// Same layout as the Sonic CD 3DS port, which stores the image upside down in 8x8 Morton tiles.
static inline uint SwizzledOffset(uint x, uint y)
{
    uint fy = (ATLAS_SIZE - 1) - y;
    return (((fy >> 3) * (ATLAS_SIZE >> 3) + (x >> 3)) << 6) + MortonInterleave(x & 7, fy & 7);
}

static void MtxMul(C3D_Mtx *out, const C3D_Mtx *a, const C3D_Mtx *b)
{
    C3D_Mtx r;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += a->r[i].c[3 - k] * b->r[k].c[3 - j];
            r.r[i].c[3 - j] = v;
        }
    }
    *out = r;
}

// C3D_FVec stores components as w,z,y,x in c[0..3]; these helpers keep the row-major maths readable.
static inline void MtxSet(C3D_Mtx *m, int row, int col, float v) { m->r[row].c[3 - col] = v; }

static void BuildRunSet(RunSet *set)
{
    set->count = 0;
    int start  = 0;
    for (int y = 1; y <= SCREEN_YSIZE; ++y) {
        if (y == SCREEN_YSIZE || gfxLineBuffer[y] != gfxLineBuffer[start]) {
            if (set->count < MAX_RUNS) {
                PaletteRun *run = &set->runs[set->count++];
                run->start      = start;
                run->end        = y;
                run->pal        = gfxLineBuffer[start] < PALETTE_COUNT ? gfxLineBuffer[start] : 0;
            }
            else {
                // too many palette splits, extend the last run (rare, and only a colour inaccuracy)
                set->runs[MAX_RUNS - 1].end = y;
            }
            start = y;
        }
    }
}

static bool RunSetsEqual(const RunSet *a, const RunSet *b)
{
    if (a->count != b->count)
        return false;
    for (int i = 0; i < a->count; ++i) {
        if (a->runs[i].start != b->runs[i].start || a->runs[i].end != b->runs[i].end || a->runs[i].pal != b->runs[i].pal)
            return false;
    }
    return true;
}

static void PushState()
{
    if (segmentCount > 0 && gfxIndexSize < segments[segmentCount - 1].indexStart) {
        // the lists were emptied somewhere without hw3ds_ListReset(), recover
        segmentCount = 0;
    }

    if (segmentCount == 0) {
        segments[0].indexStart = 0;
        segments[0].blend      = curBlend;
        segments[0].runSet     = curRunSet;
        segmentCount           = 1;
        return;
    }

    Segment *last = &segments[segmentCount - 1];
    if (last->blend == curBlend && last->runSet == curRunSet)
        return;

    if (last->indexStart == gfxIndexSize || segmentCount >= MAX_SEGMENTS) {
        last->blend  = curBlend;
        last->runSet = curRunSet;
    }
    else {
        Segment *seg    = &segments[segmentCount++];
        seg->indexStart = gfxIndexSize;
        seg->blend      = curBlend;
        seg->runSet     = curRunSet;
    }
}

// ---------------------------------------------------------------------------------------------
// Palette textures
// ---------------------------------------------------------------------------------------------
// Flushes the CPU cache for the blocks set in `blocks`, merging blocks that are close together.
static void FlushBlocks(ushort *dst, const uint *blocks)
{
    int runStart = -1, lastBlock = -1;
    for (int w = 0; w < BLOCK_WORDS; ++w) {
        uint bits = blocks[w];
        while (bits) {
            int b = (w << 5) + __builtin_ctz(bits);
            bits &= bits - 1;
            if (runStart >= 0 && b - lastBlock > 16) {
                GSPGPU_FlushDataCache(dst + runStart * BLOCK_TEXELS, (lastBlock - runStart + 1) * BLOCK_TEXELS * sizeof(ushort));
                runStart = -1;
            }
            if (runStart < 0)
                runStart = b;
            lastBlock = b;
        }
    }
    if (runStart >= 0)
        GSPGPU_FlushDataCache(dst + runStart * BLOCK_TEXELS, (lastBlock - runStart + 1) * BLOCK_TEXELS * sizeof(ushort));
}

// Writes the whole atlas through palette p, but only the blocks that contain something
// (the rest of the texture is kept at 0 = transparent).
static void FullBake(int p)
{
    PaletteTexture *pt = &palTex[p];
    ushort lut[PALETTE_SIZE];
    lut[0] = 0;
    for (int c = 1; c < PALETTE_SIZE; ++c) lut[c] = fullPalette[p][c] | 1;
    memcpy(pt->baked, lut, sizeof(lut));

    ushort *dst = (ushort *)pt->tex.data;
    uint touched[BLOCK_WORDS];
    for (int w = 0; w < BLOCK_WORDS; ++w) {
        touched[w] = blockUsed[w] | pt->usedMask[w]; // also clear what was used before but isn't any more
        uint bits  = touched[w];
        while (bits) {
            int b = (w << 5) + __builtin_ctz(bits);
            bits &= bits - 1;

            ushort *out = &dst[b * BLOCK_TEXELS];
            if (blockUsed[w] & (1u << (b & 31))) {
                const byte *src = &atlasIndex[b * BLOCK_TEXELS];
                for (int i = 0; i < BLOCK_TEXELS; i += 4) {
                    out[i + 0] = lut[src[i + 0]];
                    out[i + 1] = lut[src[i + 1]];
                    out[i + 2] = lut[src[i + 2]];
                    out[i + 3] = lut[src[i + 3]];
                }
            }
            else {
                memset(out, 0, BLOCK_TEXELS * sizeof(ushort));
            }
        }
        pt->usedMask[w] = blockUsed[w];
    }
    for (int i = 0; i < TILE_SIZE * TILE_SIZE; ++i) dst[whiteTexels[i]] = 0xFFFF;

    FlushBlocks(dst, touched);
    pt->valid = true;
    ++perfFullBakes;
}

static void SyncPalette(int p)
{
    PaletteTexture *pt = &palTex[p];
    bool changed[PALETTE_SIZE];
    ushort lut[PALETTE_SIZE];
    int changeCount = 0;

    changed[0] = false;
    lut[0]     = 0;
    for (int c = 1; c < PALETTE_SIZE; ++c) {
        lut[c]     = fullPalette[p][c] | 1;
        changed[c] = lut[c] != pt->baked[c];
        changeCount += changed[c];
    }
    if (!changeCount)
        return;

    uint blocks[BLOCK_WORDS];
    memset(blocks, 0, sizeof(blocks));
    uint blockCount = 0;
    for (int c = 1; c < PALETTE_SIZE; ++c) {
        if (changed[c]) {
            for (int w = 0; w < BLOCK_WORDS; ++w) blocks[w] |= blockMask[c][w];
        }
    }
    for (int w = 0; w < BLOCK_WORDS; ++w) blockCount += __builtin_popcount(blocks[w]);

    // rewriting most of the used blocks anyway: do it in one go
    if (changeCount > 160 || blockCount > BLOCK_COUNT / 2) {
        FullBake(p);
        return;
    }

    ushort *dst = (ushort *)pt->tex.data;
    for (int w = 0; w < BLOCK_WORDS; ++w) {
        uint bits = blocks[w];
        while (bits) {
            int b = __builtin_ctz(bits);
            bits &= bits - 1;

            uint base       = ((w << 5) + b) * BLOCK_TEXELS;
            const byte *src = &atlasIndex[base];
            ushort *out     = &dst[base];
            for (int i = 0; i < BLOCK_TEXELS; ++i) {
                byte idx = src[i];
                if (changed[idx])
                    out[i] = lut[idx];
            }
        }
    }
    // the white square only uses index 0, which never changes, so it needs no fix-up here
    memcpy(pt->baked, lut, sizeof(lut));
    FlushBlocks(dst, blocks);
    ++perfPartialBakes;
    perfBlocks += blockCount;
}

// Returns the texture to use for palette p (palette 0 if p could not be created)
static int PreparePalette(int p)
{
    if (p < 0 || p >= PALETTE_COUNT)
        p = 0;

    PaletteTexture *pt = &palTex[p];
    if (!pt->allocated) {
        // Each palette texture is 2MB of linear memory, and the Old 3DS has very little of it.
        // Keep at most MAX_LIVE_PALETTES alive and always leave headroom for the GPU/audio, evicting
        // the least recently used one (never palette 0, never one used this frame).
        const uint LINEAR_HEADROOM = 1536u * 1024u;
        for (;;) {
            int live = 0, victim = -1;
            for (int q = 0; q < PALETTE_COUNT; ++q) {
                if (!palTex[q].allocated) continue;
                ++live;
                if (q != 0 && palTex[q].lastSyncFrame != hwFrameCounter && (victim < 0 || palTex[q].lastSyncFrame < palTex[victim].lastSyncFrame))
                    victim = q;
            }
            bool roomy = live < MAX_LIVE_PALETTES && linearSpaceFree() >= ATLAS_TEXELS * sizeof(ushort) + LINEAR_HEADROOM;
            if (roomy) break;
            if (victim < 0) {
                TRACE("trace: no room for palette %d texture, using palette 0 (linear free %u KB)", p, (unsigned)(linearSpaceFree() >> 10));
                return p == 0 ? 0 : PreparePalette(0);
            }
            TRACE("trace: evicting palette texture %d for %d", victim, p);
            C3D_TexDelete(&palTex[victim].tex);
            palTex[victim].allocated = false;
            palTex[victim].valid     = false;
        }

        C3D_TexInitParams params = { (u16)ATLAS_SIZE, (u16)ATLAS_SIZE, 0, GPU_RGBA5551, GPU_TEX_2D, false };
        if (!C3D_TexInitWithParams(&pt->tex, NULL, params)) {
            printLog("hw3ds: not enough memory for palette %d texture", p);
            return p == 0 ? 0 : PreparePalette(0);
        }
        C3D_TexSetFilter(&pt->tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&pt->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        pt->allocated = true;
        pt->valid     = false;
        memset(pt->tex.data, 0, ATLAS_TEXELS * sizeof(ushort));
        GSPGPU_FlushDataCache(pt->tex.data, ATLAS_TEXELS * sizeof(ushort));
        memset(pt->usedMask, 0, sizeof(pt->usedMask));
        TRACE("trace: palette texture %d allocated (linear free %u KB)", p, (unsigned)(linearSpaceFree() >> 10));
    }

    if (pt->lastSyncFrame != hwFrameCounter) {
        pt->lastSyncFrame = hwFrameCounter;
        if (atlasLoaded) {
            u64 t0 = svcGetSystemTick();
            if (!pt->valid)
                FullBake(p);
            else
                SyncPalette(p);
            perfBake += svcGetSystemTick() - t0;
        }
    }
    return p;
}

// ---------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------
void hw3ds_Init()
{
    TRACE("trace: hw3ds_Init begin");
    gfxSetWide(false);
    gfxSet3D(false);

    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) {
        TRACE("trace: C3D_Init FAILED");
        n3ds_Warning("C3D_Init failed (out of linear memory).");
    }
    TRACE("trace: C3D_Init ok, linear free %u KB", (unsigned)(linearSpaceFree() >> 10));

    topTarget = C3D_RenderTargetCreate(TOP_HEIGHT, TOP_WIDTH, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    if (!topTarget)
        n3ds_Warning("Could not create the render target (out of VRAM).");
    C3D_RenderTargetSetOutput(topTarget, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
    TRACE("trace: render target ok");

    vshaderDVLB = DVLB_ParseFile((u32 *)vshader_shbin, vshader_shbin_size);
    if (!vshaderDVLB)
        n3ds_Warning("Could not parse the vertex shader.");
    shaderProgramInit(&program);
    shaderProgramSetVsh(&program, &vshaderDVLB->DVLE[0]);
    C3D_BindProgram(&program);
    ulocModelView = shaderInstanceGetUniformLocation(program.vertexShader, "mv");
    ulocProj      = shaderInstanceGetUniformLocation(program.vertexShader, "p");
    ulocTex       = shaderInstanceGetUniformLocation(program.vertexShader, "tex");
    TRACE("trace: shader ok (uniforms mv=%d p=%d tex=%d, shbin %u bytes)", ulocModelView, ulocProj, ulocTex, (unsigned)vshader_shbin_size);
    if (ulocModelView < 0 || ulocProj < 0 || ulocTex < 0)
        n3ds_Warning("Shader uniforms not found (mv=%d p=%d tex=%d).", ulocModelView, ulocProj, ulocTex);

    // texture colour * vertex colour
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);

    C3D_CullFace(GPU_CULL_NONE);

    vbo2D   = (HWDrawVertex *)linearAlloc(sizeof(HWDrawVertex) * (VERTEX_LIMIT + 4));
    vbo3D   = (HWDrawVertex3D *)linearAlloc(sizeof(HWDrawVertex3D) * (VERTEX3D_LIMIT + 4));
    ibo     = (ushort *)linearAlloc(sizeof(ushort) * INDEX_LIMIT);
    vboMask = (HWDrawVertex *)linearAlloc(sizeof(HWDrawVertex) * MAX_RUNS * 4);
    atlasIndex = (byte *)malloc(ATLAS_TEXELS);
    TRACE("trace: buffers vbo2D=%p vbo3D=%p ibo=%p mask=%p atlas=%p, linear free %u KB", vbo2D, vbo3D, ibo, vboMask, atlasIndex,
          (unsigned)(linearSpaceFree() >> 10));
    if (!vbo2D || !vbo3D || !ibo || !vboMask || !atlasIndex)
        n3ds_Warning("Not enough memory for the GPU buffers.");

    memcpy(ibo, gfxPolyListIndex, sizeof(ushort) * INDEX_LIMIT);
    GSPGPU_FlushDataCache(ibo, sizeof(ushort) * INDEX_LIMIT);
    memset(atlasIndex, 0, ATLAS_TEXELS);

    for (int y = 0; y < TILE_SIZE; ++y)
        for (int x = 0; x < TILE_SIZE; ++x) whiteTexels[x + y * TILE_SIZE] = SwizzledOffset(x, y);

    memset(palTex, 0, sizeof(palTex));
    for (int p = 0; p < PALETTE_COUNT; ++p) palTex[p].lastSyncFrame = 0;

    for (int y = 0; y < SCREEN_YSIZE; ++y) gfxLineBuffer[y] = 0;
    runSetCount = 0;
    hw3ds_ListReset();
    TRACE("trace: hw3ds_Init done");
}

void hw3ds_Exit()
{
    TRACE("trace: hw3ds_Exit begin (gpu right: %d)", (int)gspHasGpuRight());
    if (!gspHasGpuRight()) {
        // closed from the HOME menu: the GPU is already gone and citro3d would wait for it forever.
        // The system reclaims everything when the process ends.
        TRACE("trace: hw3ds_Exit skipped, no GPU right");
        return;
    }
    if (gspHasGpuRight())
        C3D_FrameSync(); // the GPU may still be reading the buffers below (never wait if we lost the GPU)
    hw3ds_FreeSavedLists();
    for (int p = 0; p < PALETTE_COUNT; ++p) {
        if (palTex[p].allocated)
            C3D_TexDelete(&palTex[p].tex);
        palTex[p].allocated = false;
    }
    if (atlasIndex)
        free(atlasIndex);
    atlasIndex = NULL;

    linearFree(vboMask);
    linearFree(ibo);
    linearFree(vbo3D);
    linearFree(vbo2D);

    shaderProgramFree(&program);
    DVLB_Free(vshaderDVLB);
    C3D_RenderTargetDelete(topTarget);
    C3D_Fini();
    TRACE("trace: hw3ds_Exit done");
}

void hw3ds_ListReset()
{
    RunSet current;
    BuildRunSet(&current);
    runSets[0]   = current;
    runSetCount  = 1;
    curRunSet    = 0;
    curBlend     = HW3DS_BLEND_ALPHA;
    segmentCount = 0;
    PushState();
}

void hw3ds_SetBlendMode(int mode)
{
    if (mode == curBlend && segmentCount)
        return;
    curBlend = mode;
    PushState();
}

void hw3ds_LinePalettesChanged()
{
    RunSet set;
    BuildRunSet(&set);
    if (runSetCount && RunSetsEqual(&set, &runSets[curRunSet]))
        return;

    // reuse an identical set from earlier in this frame if there is one
    for (int i = 0; i < runSetCount; ++i) {
        if (RunSetsEqual(&set, &runSets[i])) {
            curRunSet = i;
            PushState();
            return;
        }
    }

    if (runSetCount < MAX_RUNSETS) {
        runSets[runSetCount] = set;
        curRunSet            = runSetCount++;
    }
    else {
        runSets[MAX_RUNSETS - 1] = set;
        curRunSet                = MAX_RUNSETS - 1;
    }
    PushState();
}

void hw3ds_SetAtlas(const byte *linearIndices)
{
    memset(blockMask, 0, sizeof(blockMask));
    for (int y = 0; y < ATLAS_SIZE; ++y) {
        const byte *row = &linearIndices[y * ATLAS_SIZE];
        for (int x = 0; x < ATLAS_SIZE; ++x) {
            uint off        = SwizzledOffset(x, y);
            byte idx        = row[x];
            atlasIndex[off] = idx;
            uint block      = off / BLOCK_TEXELS;
            blockMask[idx][block >> 5] |= 1u << (block & 31);
        }
    }
    memset(blockUsed, 0, sizeof(blockUsed));
    for (int c = 1; c < PALETTE_SIZE; ++c)
        for (int w = 0; w < BLOCK_WORDS; ++w) blockUsed[w] |= blockMask[c][w];
    for (int i = 0; i < TILE_SIZE * TILE_SIZE; ++i) {
        uint block = whiteTexels[i] / BLOCK_TEXELS;
        blockUsed[block >> 5] |= 1u << (block & 31);
    }
    atlasLoaded = true;
    TRACE("trace: atlas set");

    for (int p = 0; p < PALETTE_COUNT; ++p) {
        palTex[p].valid         = false;
        palTex[p].lastSyncFrame = 0;
    }
    // the textures themselves are (re)baked by hw3ds_Present(), once the GPU is done with them
}

// ---------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------
static void BindVertexBuffer2D(void *vbo)
{
    C3D_AttrInfo *attrInfo = C3D_GetAttrInfo();
    AttrInfo_Init(attrInfo);
    AttrInfo_AddLoader(attrInfo, 0, GPU_SHORT, 2);         // v0 = position
    AttrInfo_AddLoader(attrInfo, 1, GPU_SHORT, 2);         // v1 = texcoord (pixels)
    AttrInfo_AddLoader(attrInfo, 2, GPU_UNSIGNED_BYTE, 4); // v2 = colour

    C3D_BufInfo *bufInfo = C3D_GetBufInfo();
    BufInfo_Init(bufInfo);
    BufInfo_Add(bufInfo, vbo, sizeof(HWDrawVertex), 3, 0x210);
}

static void BindVertexBuffer3D()
{
    C3D_AttrInfo *attrInfo = C3D_GetAttrInfo();
    AttrInfo_Init(attrInfo);
    AttrInfo_AddLoader(attrInfo, 0, GPU_FLOAT, 3);
    AttrInfo_AddLoader(attrInfo, 1, GPU_SHORT, 2);
    AttrInfo_AddLoader(attrInfo, 2, GPU_UNSIGNED_BYTE, 4);

    C3D_BufInfo *bufInfo = C3D_GetBufInfo();
    BufInfo_Init(bufInfo);
    BufInfo_Add(bufInfo, vbo3D, sizeof(HWDrawVertex3D), 3, 0x210);
}

static void SetBlend(int mode)
{
    if (mode == boundBlend)
        return;
    boundBlend = mode;
    switch (mode) {
        default:
        case HW3DS_BLEND_ALPHA:
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
            break;
        case HW3DS_BLEND_ADD: C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_SRC_ALPHA, GPU_ONE); break;
        case HW3DS_BLEND_SUB:
            C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_SRC_ALPHA, GPU_ONE);
            break;
    }
}

static void BindPaletteTexture(int p)
{
    if (p == boundTexture)
        return;
    boundTexture = p;
    C3D_TexBind(0, &palTex[p].tex);
}

static void DrawIndices(int start, int count)
{
    if (count >= 3)
        C3D_DrawElements(GPU_TRIANGLES, count, C3D_UNSIGNED_SHORT, ibo + start);
}

// Writes stencil value (run + 1) under each run of lines of the run set
static void DrawStencilMask(int set)
{
    if (maskedRunSet == set)
        return;
    maskedRunSet = set;

    RunSet *rs = &runSets[set];
    for (int r = 0; r < rs->count; ++r) {
        HWDrawVertex *v = &vboMask[r * 4];
        short x0 = -16 << 4, x1 = (SCREEN_XSIZE + 16) << 4;
        short y0 = rs->runs[r].start << 4, y1 = rs->runs[r].end << 4;
        v[0].x = x0, v[0].y = y0;
        v[1].x = x1, v[1].y = y0;
        v[2].x = x0, v[2].y = y1;
        v[3].x = x1, v[3].y = y1;
        for (int i = 0; i < 4; ++i) {
            v[i].u = v[i].v = 0;
            v[i].colour.r = v[i].colour.g = v[i].colour.b = v[i].colour.a = 0xFF;
        }
    }
    GSPGPU_FlushDataCache(vboMask, sizeof(HWDrawVertex) * MAX_RUNS * 4);

    BindVertexBuffer2D(vboMask);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_DepthTest(false, GPU_ALWAYS, (GPU_WRITEMASK)0); // no colour writes, stencil only
    C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
    for (int r = 0; r < rs->count; ++r) {
        C3D_StencilTest(true, GPU_ALWAYS, r + 1, 0xFF, 0xFF);
        DrawIndices(r * 6, 6);
    }

    C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(true, GPU_GREATER, 0);
    BindVertexBuffer2D(vbo2D);
}

static void DrawSpan(const Segment *seg, int start, int end)
{
    RunSet *rs = &runSets[seg->runSet < runSetCount ? seg->runSet : 0];
    SetBlend(seg->blend);

    if (rs->count <= 1) {
        C3D_StencilTest(false, GPU_ALWAYS, 0, 0xFF, 0x00);
        BindPaletteTexture(PreparePalette(rs->count ? rs->runs[0].pal : 0));
        DrawIndices(start, end - start);
        return;
    }

    for (int r = 0; r < rs->count; ++r) BindPaletteTexture(PreparePalette(rs->runs[r].pal)); // bake before masking
    DrawStencilMask(seg->runSet);
    for (int r = 0; r < rs->count; ++r) {
        C3D_StencilTest(true, GPU_EQUAL, r + 1, 0xFF, 0x00);
        BindPaletteTexture(PreparePalette(rs->runs[r].pal));
        DrawIndices(start, end - start);
    }
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0xFF, 0x00);
}

static void DrawRange(int start, int end)
{
    for (int s = 0; s < segmentCount; ++s) {
        int segStart = segments[s].indexStart;
        int segEnd   = s + 1 < segmentCount ? segments[s + 1].indexStart : gfxIndexSize;
        int a        = segStart > start ? segStart : start;
        int b        = segEnd < end ? segEnd : end;
        // keep whole quads together
        a -= a % 6;
        b -= b % 6;
        if (b > a)
            DrawSpan(&segments[s], a, b);
    }
}

static void Draw3DFloor(int viewX, int viewW)
{
    // Same transform as the GL code: perspective from CalcPerspective(1.8326f, viewAspect, 0.1f, 1000.0f),
    // then the PICA depth range fix-up and the 3DS screen rotation (see Mtx_PerspTilt).
    const float fov = 1.8326f, aspect = 0.75f, n = 0.1f, f = 1000.0f;
    float w  = 1.0f / tanf(fov * 0.5f);
    float h  = 1.0f / (w * aspect);
    float q  = (n + f) / (f - n);

    C3D_Mtx glPersp, fix, tilt, proj, tmp;
    Mtx_Zeros(&glPersp);
    MtxSet(&glPersp, 0, 0, w);
    MtxSet(&glPersp, 1, 1, h / 2);
    MtxSet(&glPersp, 2, 2, q);
    MtxSet(&glPersp, 2, 3, ((f * -2.0f) * n) / (f - n));
    MtxSet(&glPersp, 3, 2, 1.0f);

    Mtx_Identity(&fix);
    MtxSet(&fix, 2, 2, 0.5f);
    MtxSet(&fix, 2, 3, -0.5f);

    Mtx_Zeros(&tilt);
    MtxSet(&tilt, 0, 1, 1.0f);
    MtxSet(&tilt, 1, 0, -1.0f);
    MtxSet(&tilt, 2, 2, 1.0f);
    MtxSet(&tilt, 3, 3, 1.0f);

    MtxMul(&tmp, &fix, &glPersp);
    MtxMul(&proj, &tilt, &tmp);

    C3D_Mtx mv;
    Mtx_Identity(&mv);
    Mtx_Scale(&mv, 1.0f, -1.0f, -1.0f);
    Mtx_RotateY(&mv, C3D_AngleFromDegrees(180.0f + floor3DAngle), true);
    Mtx_Translate(&mv, floor3DXPos, floor3DYPos, floor3DZPos, true);

    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocProj, &proj);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocModelView, &mv);

    int pal = runSets[segments[0].runSet].count ? runSets[segments[0].runSet].runs[0].pal : 0;
    BindPaletteTexture(PreparePalette(pal));
    SetBlend(HW3DS_BLEND_ALPHA);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0xFF, 0x00);
    BindVertexBuffer3D();
    DrawIndices(0, indexSize3D);
    BindVertexBuffer2D(vbo2D);
}

static uint presentCount = 0;

void hw3ds_Present()
{
    if (!gspHasGpuRight())
        return; // suspended or closing: any GPU wait would never return
    const u64 tEnter = svcGetSystemTick();
    if (perfLastEnd)
        perfLogic += tEnter - perfLastEnd;
    if (perfLastEnter) {
        // frame-to-frame time: averages hide stutter, so count the frames that took too long
        uint dt = (uint)((tEnter - perfLastEnter) / 268112);
        if (dt > 20) ++perfSlow20;
        if (dt > 33) ++perfSlow33;
        if (dt > perfWorstMs) {
            perfWorstMs      = dt;
            perfWorstLogicMs = perfLastEnd ? (uint)((tEnter - perfLastEnd) / 268112) : 0;
        }
    }
    perfLastEnter = tEnter;
    const bool tr = presentCount < 6;
    if (tr) TRACE("trace: frame %u begin (verts %d idx %d)", presentCount, (int)gfxVertexSize, (int)gfxIndexSize);
    // Waits for the GPU to finish the previous frame, so the buffers below are free to be rewritten
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    const u64 tBegun = svcGetSystemTick();
    perfWait += tBegun - tEnter;
    if (tr) TRACE("trace: frame %u FrameBegin ok", presentCount);
    ++hwFrameCounter;
    boundBlend   = -1;
    boundTexture = -1;
    maskedRunSet = -1;

    if (segmentCount == 0 || segments[0].indexStart != 0)
        hw3ds_ListReset();

    int vertexCount = gfxVertexSize;
    if (vertexCount > VERTEX_LIMIT)
        vertexCount = VERTEX_LIMIT;
    int indexCount = gfxIndexSize;
    if (indexCount > vertexCount / 4 * 6)
        indexCount = vertexCount / 4 * 6;
    int opaqueCount = gfxIndexSizeOpaque < indexCount ? gfxIndexSizeOpaque : indexCount;

    memcpy(vbo2D, gfxPolyList, sizeof(HWDrawVertex) * vertexCount);
    GSPGPU_FlushDataCache(vbo2D, sizeof(HWDrawVertex) * vertexCount);

    bool draw3D = render3DEnabled && indexSize3D > 0;
    if (draw3D) {
        int count3D = vertexSize3D < VERTEX3D_LIMIT ? vertexSize3D : VERTEX3D_LIMIT;
        memcpy(vbo3D, polyList3D, sizeof(HWDrawVertex3D) * count3D);
        GSPGPU_FlushDataCache(vbo3D, sizeof(HWDrawVertex3D) * count3D);
    }

    // first seconds: dark purple instead of black, so it is obvious the GPU output works
    C3D_RenderTargetClear(topTarget, C3D_CLEAR_COLOR, presentCount < 240 ? 0x300030FF : 0x000000FF, 0);
    C3D_FrameDrawOn(topTarget);

    int viewW = SCREEN_XSIZE < TOP_WIDTH ? SCREEN_XSIZE : TOP_WIDTH;
    int viewX = (TOP_WIDTH - viewW) / 2;
    C3D_SetViewport(0, viewX, TOP_HEIGHT, viewW);

    C3D_Mtx proj, mv, texMtx;
    Mtx_OrthoTilt(&proj, 0.0f, (float)(SCREEN_XSIZE << 4), (float)(SCREEN_YSIZE << 4), 0.0f, 1.0f, -1.0f, true);
    Mtx_Identity(&mv);
    Mtx_Identity(&texMtx);
    Mtx_Scale(&texMtx, 1.0f / ATLAS_SIZE, 1.0f / ATLAS_SIZE, 1.0f);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocProj, &proj);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocModelView, &mv);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocTex, &texMtx);

    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(true, GPU_GREATER, 0); // transparent texels (alpha bit 0) are never drawn
    C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
    BindVertexBuffer2D(vbo2D);

    if (draw3D) {
        DrawRange(0, opaqueCount);
        Draw3DFloor(viewX, viewW);
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocProj, &proj);
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, ulocModelView, &mv);
        DrawRange(opaqueCount, indexCount);
    }
    else {
        DrawRange(0, indexCount);
    }

    if (tr) TRACE("trace: frame %u draws queued (%d segments)", presentCount, segmentCount);
    const u64 tQueued = svcGetSystemTick();
    perfSubmit += tQueued - tBegun;
    C3D_FrameEnd(0);
    perfEnd += svcGetSystemTick() - tQueued;
    if (tr) TRACE("trace: frame %u FrameEnd ok", presentCount);
    else if (presentCount % 120 == 0 && presentCount <= 3600)
        TRACE("trace: frame %u ok (verts %d idx %d segs %d runsets %d, linear free %u KB, heap %u of %u KB)", presentCount, (int)gfxVertexSize,
              (int)gfxIndexSize, segmentCount, runSetCount, (unsigned)(linearSpaceFree() >> 10), n3ds_HeapUsedKB(), n3ds_HeapTotalKB());
    ++presentCount;

    perfVerts += gfxVertexSize;
    perfSegs += segmentCount;
    perfVerts3D += (render3DEnabled && indexSize3D > 0) ? vertexSize3D : 0;
    ++perfFrames;
    if (perfFrames >= PERF_INTERVAL) {
        // averages per presented frame, in tenths of a millisecond. submit includes baking.
        const u64 T = 268112; // ticks per millisecond
        u64 n       = perfFrames;
        TRACE("trace: perf @%u: logic %u.%u wait %u.%u submit %u.%u (bake %u.%u) end %u.%u ms | steps/frame %u.%u verts %u (3d %u) segs %u | bakes full %u partial %u blocks %u",
              presentCount, (uint)(perfLogic * 10 / T / n / 10), (uint)(perfLogic * 10 / T / n % 10), (uint)(perfWait * 10 / T / n / 10),
              (uint)(perfWait * 10 / T / n % 10), (uint)(perfSubmit * 10 / T / n / 10), (uint)(perfSubmit * 10 / T / n % 10),
              (uint)(perfBake * 10 / T / n / 10), (uint)(perfBake * 10 / T / n % 10), (uint)(perfEnd * 10 / T / n / 10),
              (uint)(perfEnd * 10 / T / n % 10), (uint)(perfSteps * 10 / n / 10), (uint)(perfSteps * 10 / n % 10), (uint)(perfVerts / n),
              (uint)(perfVerts3D / n), (uint)(perfSegs / n), perfFullBakes, perfPartialBakes, perfBlocks);
        TRACE("trace: stutter @%u: frames >20ms %u, >33ms %u, worst %u ms (its logic part %u ms)", presentCount, perfSlow20, perfSlow33, perfWorstMs, perfWorstLogicMs);
        perfSlow20 = perfSlow33 = perfWorstMs = perfWorstLogicMs = 0;
        perfLogic = perfWait = perfBake = perfSubmit = perfEnd = 0;
        perfFrames = perfFullBakes = perfPartialBakes = perfBlocks = perfVerts = perfSteps = perfSegs = perfVerts3D = 0;
    }
    perfLastEnd = svcGetSystemTick();
}

void hw3ds_CountLogicStep() { ++perfSteps; }

// ---------------------------------------------------------------------------------------------
// Pause menu helpers
// ---------------------------------------------------------------------------------------------
void hw3ds_SaveLists()
{
    if (!savedVerts) {
        savedVerts    = (HWDrawVertex *)malloc(sizeof(HWDrawVertex) * (VERTEX_LIMIT + 4));
        savedVerts3D  = (HWDrawVertex3D *)malloc(sizeof(HWDrawVertex3D) * (VERTEX3D_LIMIT + 4));
        savedSegments = (Segment *)malloc(sizeof(segments));
        savedRunSets  = (RunSet *)malloc(sizeof(runSets));
        if (!savedVerts || !savedVerts3D || !savedSegments || !savedRunSets) {
            hw3ds_FreeSavedLists();
            return;
        }
    }
    savedVertexSize       = gfxVertexSize;
    savedIndexSize        = gfxIndexSize;
    savedIndexSizeOpaque  = gfxIndexSizeOpaque;
    savedVertexSizeOpaque = gfxVertexSizeOpaque;
    savedVertexSize3D     = vertexSize3D;
    savedIndexSize3D      = indexSize3D;
    savedRender3D         = render3DEnabled;
    savedFloor[0]         = floor3DXPos;
    savedFloor[1]         = floor3DYPos;
    savedFloor[2]         = floor3DZPos;
    savedFloor[3]         = floor3DAngle;
    savedSegmentCount     = segmentCount;
    savedRunSetCount      = runSetCount;
    memcpy(savedVerts, gfxPolyList, sizeof(HWDrawVertex) * (gfxVertexSize < VERTEX_LIMIT ? gfxVertexSize : VERTEX_LIMIT));
    memcpy(savedVerts3D, polyList3D, sizeof(HWDrawVertex3D) * (vertexSize3D < VERTEX3D_LIMIT ? vertexSize3D : VERTEX3D_LIMIT));
    memcpy(savedSegments, segments, sizeof(segments));
    memcpy(savedRunSets, runSets, sizeof(runSets));
}

void hw3ds_RestoreLists()
{
    if (!savedVerts)
        return;
    gfxVertexSize       = savedVertexSize;
    gfxIndexSize        = savedIndexSize;
    gfxIndexSizeOpaque  = savedIndexSizeOpaque;
    gfxVertexSizeOpaque = savedVertexSizeOpaque;
    vertexSize3D        = savedVertexSize3D;
    indexSize3D         = savedIndexSize3D;
    render3DEnabled     = savedRender3D;
    floor3DXPos         = savedFloor[0];
    floor3DYPos         = savedFloor[1];
    floor3DZPos         = savedFloor[2];
    floor3DAngle        = savedFloor[3];
    memcpy(gfxPolyList, savedVerts, sizeof(HWDrawVertex) * (gfxVertexSize < VERTEX_LIMIT ? gfxVertexSize : VERTEX_LIMIT));
    memcpy(polyList3D, savedVerts3D, sizeof(HWDrawVertex3D) * (vertexSize3D < VERTEX3D_LIMIT ? vertexSize3D : VERTEX3D_LIMIT));
    memcpy(segments, savedSegments, sizeof(segments));
    memcpy(runSets, savedRunSets, sizeof(runSets));
    segmentCount = savedSegmentCount;
    runSetCount  = savedRunSetCount;
    curBlend     = HW3DS_BLEND_ALPHA;
    // whatever is drawn next (the menu) uses the line palettes as they are now
    curRunSet = segmentCount ? segments[segmentCount - 1].runSet : 0;
    hw3ds_LinePalettesChanged();
}

void hw3ds_FreeSavedLists()
{
    free(savedVerts);
    free(savedVerts3D);
    free(savedSegments);
    free(savedRunSets);
    savedVerts    = NULL;
    savedVerts3D  = NULL;
    savedSegments = NULL;
    savedRunSets  = NULL;
}

#endif

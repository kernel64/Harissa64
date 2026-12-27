// Harissa64 V2 - Xenos renderer (see h64_xenos.h).
//
// Combiner inputs, blender modes and texture addressing follow the RDP
// description in the n64brew wiki and ParaLLEl-RDP (as ported in core/rdp);
// the mapping of blender modes onto GPU blending is modelled on GLideN64's
// approach (GPL v2, studied, not copied).
#include "h64_xenos.h"

#include <xtl.h>
#include <xgraphics.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../core/common/h64_endian.h"
#include "../../core/common/h64_log.h"
#include "../../core/rdp/h64_rdp.h"
#include "../../core/rdp/h64_rdp_state.h"
#include "../../core/rdp/h64_rdp_hires.h"
#include "../../core/rdp/h64_hdpack.h"
#include "../../core/system/h64_system.h"

// EDRAM layout (tiles of 5120 bytes, 80x16 pixels): the 1280x720 back
// buffer uses tiles 0..719, the 960x720 N64 colour target 720..1259 and its
// depth 1260..1799 (2048 in all). 960x720 is the 4:3 picture of the 720p
// output, so frames are shown 1:1.
// The N64 target is 1280x720 at most (resolution 4, 16:9); the lower
// resolutions use its top-left part (rtW x rtH). EDRAM holds 2048 tiles of
// 5120 bytes: the back buffer (720), the N64 colour target (720) and its depth
// (720) do not all fit, so the N64 colour target shares the back buffer's
// tiles: each present resolves it into its frame texture first, and the next
// draw restores it from there (select_framebuffer).
#define RT_WIDTH 1280
#define RT_HEIGHT 720
#define EDRAM_N64_COLOR 0
#define EDRAM_N64_DEPTH 720
#define EDRAM_READBACK 1440   // 640x480 colour (240 tiles): frames shrunk to the N64 size for copy-backs
#define RB_WIDTH 640
#define RB_HEIGHT 480
#define FB_SLOTS 8
#define MAX_TEXTURES 8000   // arena textures (4 KB each at least) are bounded by the arena
#define MAX_TEXTURE_BYTES (40u * 1024u * 1024u)
// Texture arena: small textures get their D3D header (XGSetTextureHeader) over
// this physical memory instead of CreateTexture (~400 us each on the console:
// GoldenEye's gun-barrel intro made ~300 new small textures a frame, 110 ms).
// Used in chunks; re-entering a chunk evicts its textures after a GPU fence.
#define ARENA_BYTES (24u * 1024u * 1024u)
#define ARENA_CHUNK (1024u * 1024u)
#define ARENA_CHUNKS (ARENA_BYTES / ARENA_CHUNK)
#define MAX_POOL_BYTES (24u * 1024u * 1024u)
#define BATCH_VERTICES 3000

// The colour as floats (0..1, clamped by the vertex shader): a D3DCOLOR took
// four float-to-integer conversions a vertex, each a load-hit-store stall on
// the Xbox 360's CPU.
struct XVtx
{
    float x, y, z, w;
    float col[4];
    float u0, v0, u1, v1;
};

struct FbSlot
{
    u32 addr;          // RDRAM colour image
    u32 width, height; // N64 pixels (height guessed from the width)
    u32 drawnH;        // lines the GPU drew into (scissor / fills): what a copy back may write
    u32 drawnAt;       // Xenos.presentCount when last selected for drawing
    u32 bytes;         // bytes per pixel (I4: 1, not copied back)
    int fmt;           // FB_*
    IDirect3DTexture9 *tex;   // resolved copy (RT_WIDTH x RT_HEIGHT)
    // The picture the VI still shows while the GPU draws the next frame into
    // this image (created when first needed): see select_framebuffer.
    IDirect3DTexture9 *front;
    int showFront;     // the VI shows `front` (until it shows another image)
    u32 splitAt;       // presentCount of the last swap of tex and front
    int valid;
    int gpuDirty;      // drawn by the GPU since the last copy back to RDRAM
    u32 cleanLo, cleanHi;   // while gpuDirty: the lines copied back since (a copy back of part of the image)
    int cleanSnap;          // they went into the RDRAM snapshot of job cleanGen only (not RDRAM)
    u32 cleanGen;
    u32 lastUse;
    int wide;          // last drawn in 16:9 widescreen (wsMain): the game's 4:3 picture is the middle 3/4
    int pillar;        // 16:9 smart pillarbox: drawn as 4:3 across the target, shown 4:3 with side bars
};

// A texture load kept for replay (resolve_loads).
struct LoadRec
{
    u32 w0, w1, op;
    int slot;          // a load from this GPU image, not copied back yet (-1: an ordinary load)
    H64RdpTile tile;   // the load tile's descriptor then
    u32 texAddr, texWidth;
    u8 texFmt, texSize;
};

struct TexEntry
{
    IDirect3DTexture9 *tex;
    u32 w, h;
    int chunk;         // arena chunk (-1: a CreateTexture texture)
};

struct TexBinding
{
    u32 w, h;          // decoded size (texels)
    s32 ox, oy;        // tile texel (before masking) at the decoded texture's origin (a window)
    int clampS, clampT, mirrorS, mirrorT, wrapS, wrapT;
};

// A mip chain (texture LOD): its levels side by side in one linear texture (an
// atlas; linear textures have no GPU mip levels on the Xbox 360), each at a
// horizontal offset, level 0's height. The shader addresses the texels itself.
// Per entry (tile): ea = (x offset, width, height, S addressing + 4 * T
// addressing), eb = (a.s, a.t, b.s, b.t) with entry coordinate = base tile
// coordinate * a + b (the tiles' shifts and lo); raw = units before the tile
// shift per base texel (S, T). Unused entries repeat the last one.
struct MipEntry { IDirect3DTexture9 *tex; u32 bytes; float ea[32], eb[32]; u32 aw, ah; float raw[2]; };

struct Xenos
{
    H64Renderer api;
    H64System *sys;
    u32 presentCount;  // VI presents so far (frame slots' age)
    IDirect3DDevice9 *dev;
    H64RdpState *st;

    IDirect3DSurface9 *backBuffer, *n64Color, *n64Depth;
    IDirect3DVertexDeclaration9 *decl;
    IDirect3DVertexShader9 *vs;
    IDirect3DPixelShader9 *psCopy, *psFill, *psFallback;
    IDirect3DPixelShader9 *psSmooth;   // edge smoothing at display (FXAA)
    int smooth;
    // Graphics settings (h64_xenos_set_options).
    int scale;          // internal resolution: 1 (320x240 for a 320-wide image), 2, 3 (960x720)
    u32 rtW, rtH;       // the part of the N64 target drawn at that scale (viewport)
    float uMax, vMax;   // rtW / RT_WIDTH, rtH / RT_HEIGHT: that part in a frame texture
    int texFilter;      // 0 the N64's 3-point filter, 1 bilinear, 2 nearest
    int sharpen, blur, screen;  // display: sharpening 0-2, blur 0-2, screen effect (H64XenosOptions)
    int brightness;             // display: 0-2 (H64XenosOptions)
    int vsync, vsyncSet;        // display: V-Sync wanted (H64XenosOptions), and what the device has (-1: unknown)
    int viGamma;                // the VI's gamma bit at this present (VI_CONTROL bit 3)
    int aspect;                 // 0 4:3, 1 16:9 widescreen (wider 3D), 2 16:9 stretched
    int wsMain;                 // 16:9 widescreen applies to the current colour image (select_framebuffer)
    int vpValid;                // 16:9: the HLE sent the viewport of the next triangles (H64Renderer.viewport)
    float vpX0, vpX1;           // its horizontal extent, N64 pixels
    int vpGameWide;             // 16:9: that view is anamorphic (the game draws it 16:9 itself): not narrowed
    // 16:9 Smart HUD (hud 0, docs-local/widescreen_plan.md phase 2): the 2D
    // elements drawn into the main image this frame, and the groups they
    // formed in the previous frame with the side each group is anchored to.
    int hud;                    // 0 anchored to the sides (Smart HUD), 1 gathered in the centre, 2 stretched
    // 16:9 smart pillarbox (docs-local/widescreen_plan.md phase 3): a frame
    // whose backdrop is a full-screen 2D picture (prerendered rooms, CPU-written
    // pictures, movies) is drawn 4:3 so 3D and picture line up, and shown 4:3
    // with ambient sides (pillar 0), black sides (1), or not at all (2: widened
    // as other frames).
    int pillarMode;
    int wsCand;                 // the current colour image is the one 16:9 applies to (ws_on)
    float frameBdRows;          // N64 lines of this frame covered by full-width 2D pictures
    int frameNarrowed;          // this frame drew something with the 16:9 mapping already
    int frameGameWide;          // this frame drew 3D the game made 16:9 itself (anamorphic projection): never pillarboxed
    int gameWideHold;           // frames the pillarbox stays off after such 3D (its backdrop may come first in a frame)
    int pillarHold;             // frames the pillarbox stays on without a backdrop (hysteresis)
    int shownPillar;            // the frame shown at the last present was pillarboxed
    IDirect3DPixelShader9 *psAmbient;
    struct HudBox { float x0, x1, y0, y1, L, R; };
    struct HudGroup { float x0, x1, y0, y1, L, R; int anchor; };
    enum { HUD_BOXES = 320, HUD_GROUPS = 96 };
    HudBox hudBox[HUD_BOXES];
    int hudN;
    HudGroup hudGroup[HUD_GROUPS];
    int hudGN;
    int hudSlot;                // the main image the boxes were drawn into
    u32 hudPresents;            // presents since the groups were last made
    std::map<int, IDirect3DPixelShader9 *> psDisplay;   // display pass variants, compiled on use
    IDirect3DTexture9 *dummy;
    IDirect3DTexture9 *cpuFb[2];
    // Profile gfxRdramCopy: what the copy-mode rectangles wrote (see
    // rdram_copy_rect), kept in an RDRAM-sized shadow since the frame may be
    // drawn by a later job (another snapshot); the range not yet used.
    u8 *ramShadow;
    u32 ramCopyLo, ramCopyHi, ramCopyGen;
    // The same for the depth image: the range the copies wrote that the EDRAM
    // depth has not taken yet (depth_from_ram), and the textures that carry it.
    u32 zCopyLo, zCopyHi;
    IDirect3DTexture9 *zUp[2];
    int zUpNext;
    IDirect3DPixelShader9 *psDepthUp;
    u32 freshGen, freshUsed;   // profile gfxCimgFromRdram: the job (loadRamGen) and its st->cimgFresh entries done
    int cpuFbNext;

    std::map<u64, IDirect3DPixelShader9 *> shaders;
    // The same keys with the combined alpha replaced by full coverage (ALPHA_CVG_SEL, see setup_combined).
    std::map<u64, IDirect3DPixelShader9 *> shadersCvg;
    int alphaCvg;   // the next combiner_shader: alpha = coverage (1.0)
    // Profile gfxScreenBlend: the same keys with the second cycle's
    // (1 - T) * COMBINED + T left to the GPU's blender (see setup_combined).
    std::map<u64, IDirect3DPixelShader9 *> shadersScreen;
    std::map<u64, int> shaderT1Screen;
    int screenBlend;   // the next combiner_shader: such a shader
    int frameTmem;     // TMEM offset of the last load from the colour image itself (-1: none)
    // Profile gfxScreenBlend: the last rectangle drawn into the depth image's
    // memory (Mario Tennis's glow mask), not drawn but kept with the state and
    // TMEM it had (maskSt), and where the last load from that memory went.
    int maskValid;
    u32 maskW[4];
    u64 maskComb;
    H64RdpState *maskSt, *maskTmp;
    int maskTmem;
    int forceScreen;   // setup_combined: screen blend whatever the combiner (draw_mask_screen)
    std::map<u64, int> shaderT1;   // per combiner shader: whether it samples t1 (unit 1)
    int usesT1;                    // the shader set by the last setup_combined
    // Texture LOD (mip-mapping): a chain of tiles (each half the previous)
    // decoded into one texture with mip levels, sampled per pixel at the
    // RDP's level (KEY_LOD). curLevels: the levels of the triangles the next
    // setup_combined draws (HLE triangles; 1 = no mip-mapping).
    u32 curLevels, batchLevels;
    int mipWarned;                 // the atlas creation failure is logged once
    u32 mipRejectLogs;             // chains not used, logged so far (8 at most)
    std::map<u64, MipEntry> mips;
    u32 mipBytes;
    struct { u32 gen, tile, levels, rf; IDirect3DTexture9 *tex; TexBinding b; u32 n; MipEntry e; } mipMemo;
    std::map<u64, TexEntry> textures;
    u32 textureBytes;   // memory held by the texture cache
    // Free textures by size (w << 16 | h), for reuse: CreateTexture is slow on
    // the console, and OoT's backgrounds (S2DEX, LLE) load ~90 strips a frame.
    std::map<u32, std::vector<IDirect3DTexture9 *> > pool;
    u8 *arena;                              // ARENA_BYTES of physical memory (NULL: CreateTexture only)
    u32 arenaHead;                          // next free byte
    // The present (presentCount) whose frame last bound a texture of each
    // chunk (0xFFFFFFFF: none), and a fence after each of the last 8
    // presents: re-entering a chunk waits for that frame only.
    u32 chunkUse[ARENA_CHUNKS];
    DWORD presentFence[8];
    u32 presentFenceSet;                    // bit n: presentFence[n] holds a fence
    std::vector<u64> arenaKeys[ARENA_CHUNKS];          // cache keys of the textures in each chunk
    std::vector<IDirect3DTexture9 *> arenaHeaders[ARENA_CHUNKS];
    u32 poolBytes;
    u32 retires;        // times the texture cache was emptied (it unbinds both texture units)
    u64 combineRaw;

    // Batching: triangles with the same state go to one draw.
    // Triangles waiting for one draw call (written in place: a vector's
    // push_back copied each 48-byte vertex byte by byte, ~6000 a frame in Conker).
    XVtx batch[BATCH_VERTICES];
    u32 batchN;
    int stateDirty;     // an RDP command arrived since the state was last set up
    u32 batchFlags, batchTile;
    TexBinding batchTb0, batchTb1;
    float batchA[4], batchB[4];   // u0, v0, u1, v1 = s or t * A + B for the batch's tiles
    int pointFloor;               // setup_combined: the GPU point-samples what the RDP point-samples (tc_affine)

    // Texture of each tile until TMEM or the tile changes.
    u32 tmemGen;
    // Texels loaded from an image the GPU drew (see fb_load / fb_rect_source):
    // rectangles that only show them sample that image directly.
    u32 tmemDataGen;   // TMEM loads so far
    struct
    {
        int valid, slot, block;
        u32 dataGen, slotAddr, slotUse;
        u32 tmemOff, stride;      // the load tile's TMEM offset and line stride (bytes)
        u32 startPix;             // LoadBlock: first texel's index in the image (y * width + x)
        u32 texels;               // LoadBlock: texels loaded
        u32 sl, tl, cols, rows;   // LoadTile: first texel and size of the area loaded
        u32 dxt;
    } fbLoad;
    // Loads from a GPU image whose texels only rectangles sampling the image
    // itself use (fb_rect_source) need no copy back: they are logged with the
    // loads after them, and replayed after the copy back only if a texture
    // must be decoded from TMEM (resolve_loads). Majora's Mask redraws its
    // previous frame (motion blur) every frame: copy backs took 18 ms.
    std::vector<LoadRec> loadLog;
    const u8 *logRam;   // the RDRAM snapshot the logged loads read
    u32 logGen;         // and its job (H64RdpState.loadRamGen)
    u8 staleTmem[512];  // per 64-bit TMEM word: written by a logged load from a GPU image, not since by another
    u32 staleCount;     // words set in staleTmem
    IDirect3DTexture9 *fbTex;   // set: bind_texture puts this image on unit 0 instead of decoding the tile
    IDirect3DTexture9 *bgTex;   // set: get_texture gives this picture for tile 0 (bg_whole)
    TexBinding bgBind;          // and its layout
    int bgSkip;                 // a background was drawn whole: its strips' loads and rectangles are skipped
    float fbTexels[2];          // its N64 texels across [0, 1] (3-point filter sizes)
    struct { u32 gen; u32 rasterFlags; IDirect3DTexture9 *tex; TexBinding b; int chunk; u64 key; } memo[8];
    u64 lastTexKey;     // the cache key of lookup_texture's last texture
    // Hi-res texture pack (h64_xenos_set_hd_pack, hd_texture): the pack's index,
    // its file, the textures loaded from it, and for each texture cache key
    // the pack entry it uses (-1: none).
    FILE *hdFile;
    std::vector<H64HdEntry> hdIndex;
    std::vector<IDirect3DTexture9 *> hdTex;
    std::vector<u8> hdState;     // per pack entry: HD_NONE, HD_QUEUED, HD_READY, HD_REFUSED
    std::vector<u32> hdUse;      // per pack entry: presentCount of its last use
    std::unordered_map<u64, int> hdMap;
    u32 hdBytes, hdBudget;
    // The loader thread (hd_thread) reads pictures from its own handle on the
    // pack; requests and finished reads go through these queues (hdLock).
    char hdPath[160];
    HANDLE hdThread, hdWake;
    CRITICAL_SECTION hdLock;
    volatile LONG hdQuit;
    std::vector<int> hdReq;                          // entries to read, oldest first
    std::vector<std::pair<int, u8 *> > hdDone;       // entries read, waiting for hd_pump
    u32 hdInFlight;              // bytes queued or read but not uploaded yet
    u64 hdReadTicks;             // time the loader spent reading (sys->profClock)
    int hdRefused;               // some entries are HD_REFUSED (budget full)
    int hdBound;        // the texture get_texture just gave is a hi-res one
    int hdOn;           // the menu's "HD textures" (H64XenosOptions.hdTextures)
    u32 hdHits, hdNoKey, hdSize, hdLoads, hdFull, hdEvicted;
    u64 hdLoadTicks, hdLoadMax;   // time uploading pictures on the graphics thread (sys->profClock): total, longest
    int lookupChunk;    // arena chunk of the texture lookup_texture returned last (-1: none)

    FbSlot fb[FB_SLOTS];
    int curSlot;        // slot whose image is in the N64 render target (-1: none)
    int edramOwner;     // slot whose colour the N64 EDRAM target holds (-1: none)
    // The depth image (RDRAM address) the EDRAM depth holds (0xFFFFFFFF:
    // unknown). As on the N64, where the Z buffer is an RDRAM image, the
    // depth stays when the game draws into another colour image; it is
    // cleared only when a primitive uses another depth image. Clearing it at
    // each change of colour image let the characters inside Conker's pub
    // show through the closed door (it draws small images mid-frame).
    u32 edramDepthAddr;
    std::vector<u32> copyBuf;
    IDirect3DSurface9 *rbSurf;     // EDRAM target at EDRAM_READBACK
    IDirect3DTexture9 *rbTex;      // its resolve, in CPU-cached memory (D3DUSAGE_CPU_CACHED_MEMORY)
    IDirect3DTexture9 *shotTex;    // screenshots: the shown frame resolved into CPU-cached memory (made on first use)
    int deflicker;                 // option: pictures mixed with the previous one (deflicker_pass)
    int zoom, offsetX, offsetY;    // option: picture size (percent) and position (output pixels)
    IDirect3DTexture9 *dfTex[2];   // the last two pictures shown, before the mix (made on first use)
    int dfCur, dfValid;
    IDirect3DPixelShader9 *psMix;
    u32 copyBacks;
    u32 useCounter;
    int debug;
    // Profile gfxDecalStencil: the current batch is a decal drawn in two passes
    // (draw_decal), and the stencil value marking its pixels.
    int decalStencil;
    u32 stencilRef;
    u32 debugFrom;
    u32 tallW, tallH;   // profile gfxTallFrame: an image this wide is this tall (from the game's scissor)
    u32 dzPrim, dzHigh, dzTris, dzLastPrim;   // xenosdebug=15: triangles with prim depth / a vertex z >= 32767 / all, last prim depth
    float dzMin, dzMax;                        // xenosdebug=15: vertex z range (N64 units, 32767 = far)
    u64 dbgPresentT;   // xenosdebug=7: clock at the previous present
    u32 debugLines;    // xenosdebug=9: lines logged so far     // xenosdebug=8: the first of the two presents logged (xenosdebug=8000+N: present N)
    IDirect3DTexture9 *shown;   // texture shown at the last present
    int shownSlot;              // frame slot the VI showed at the last present (-1: none)
    u32 shownOrigin;            // the VI origin it showed there
    float shownU, shownV;
    int shownTiled;
    void (*overlay)(void *user, IDirect3DDevice9 *dev);   // front-end messages, drawn before each present
    void *overlayUser;
    int drewFrame;      // the RDP has drawn a colour image (until then RDRAM frames are not shown)
    int loadHold;       // gfxNoOldFrame: a state was loaded and nothing drawn since: the first RDRAM image shown stays
    u32 loadOrigin;     // that image's origin (0: none yet)
    u32 blankPresents;  // presents left black waiting for that
    int targetBound;    // the N64 target is bound (not the back buffer)

    std::vector<u32> decodeBuf;
    std::map<u64, int> modeLog;   // xenosdebug=4
    int deferNotify;              // running on the graphics worker (h64_xenos_set_worker)
    u32 pendingLo, pendingHi;     // RDRAM written meanwhile (copy-backs), for the recompiler
    // Texels a rectangle samples on its tile (tile-relative, inclusive), so that
    // only that window is decoded: OoT's backgrounds (S2DEX, LLE) sample a strip
    // of tiles declared up to 1024x1024 (10 million texels decoded a frame).
    struct { int active; u32 tile; s32 s0, s1, t0, t1; } win;
    H64XenosStats stats;
};

static Xenos *X(H64Renderer *r) { return (Xenos *)r; }

// ---------------------------------------------------------------- shaders
static int s_logCompiles;   // xenosdebug=18: every pixel shader compile is logged first

// Compiles a pixel shader to microcode (any thread); NULL on error, logged with the source.
static LPD3DXBUFFER compile_ps_code(const char *src)
{
    LPD3DXBUFFER code = NULL, err = NULL;
    LARGE_INTEGER q0, q1, qf;
    HRESULT hr;
    if (s_logCompiles) H64_WARN("[xenos] compile_ps (%u bytes): %.200s", (u32)strlen(src), src + (strlen(src) > 600 ? strlen(src) - 600 : 0));
    QueryPerformanceCounter(&q0);
    hr = D3DXCompileShader(src, (UINT)strlen(src), NULL, NULL, "main", "ps_3_0", 0, &code, &err, NULL);
    QueryPerformanceCounter(&q1);
    {
        double ms;
        QueryPerformanceFrequency(&qf);
        ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
        if (ms > 20.0)   // the console's compiler is slow: a stutter the first time a mode is drawn
            H64_INFO("[xenos] pixel shader compiled in %.0f ms (%u bytes%s)", ms, (u32)strlen(src),
                     strstr(src, "#define LODMODE") ? ", texture LOD" : "");
    }
    if (FAILED(hr))
    {
        // The error and the source, line by line (the log sink takes one line at a time).
        char line[256];
        const char *p = src;
        H64_ERROR("[xenos] pixel shader compile failed (hr %08X): %s", (u32)hr,
                  err ? (const char *)err->GetBufferPointer() : "no message");
        while (*p)
        {
            size_t n = strcspn(p, "\n");
            if (n > sizeof(line) - 1) n = sizeof(line) - 1;
            memcpy(line, p, n);
            line[n] = 0;
            H64_ERROR("[xenos]   | %s", line);
            p += n;
            if (*p == '\n') p++;
        }
        if (err) err->Release();
        if (code) code->Release();
        return NULL;
    }
    if (err) err->Release();
    return code;
}

// ------------------------------------------------- pixel shader cache on disk
// The console's compiler takes 20-40 ms an ordinary shader and 150-500 ms a
// texture LOD one, so a drawing mode met for the first time stutters. Compiled
// shaders are kept in one file (h64_xenos_set_shader_cache), keyed by a hash of
// their source: the stutter happens once per mode, not once per session (as
// Dolphin's and Xenia's shader caches do). File: "H64PSC01" then records
// {u64 key, u32 bytes, microcode}, host order; a cut record ends the reading.
// Only the device's thread compiles, so no lock.
static const char s_cacheMagic[8] = { 'H', '6', '4', 'P', 'S', 'C', '0', '1' };
static const u32 SHADER_CACHE_MAX = 16u << 20;   // larger: started again (old modes pile up)
static char s_cachePath[160];
static int s_cacheLoaded;
static u32 s_cacheBytes, s_cacheHits, s_cacheAdds;
static std::map<u64, std::vector<u8> > s_cache;

static u64 shader_key(const char *src)
{
    u64 h = 0xCBF29CE484222325ull;
    const u8 *p = (const u8 *)src;
    while (*p) { h ^= *p++; h *= 0x100000001B3ull; }
    return h ^ ((u64)(p - (const u8 *)src) << 40);
}

static void shader_cache_load(void)
{
    FILE *f;
    long size;
    u8 *data;
    s_cacheLoaded = 1;
    if (!s_cachePath[0]) return;
    f = fopen(s_cachePath, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = size > 8 && size <= (long)SHADER_CACHE_MAX ? (u8 *)malloc(size) : NULL;
    if (data && fread(data, 1, size, f) == (size_t)size && !memcmp(data, s_cacheMagic, 8))
    {
        long at = 8;
        while (at + 12 <= size)
        {
            u64 key;
            u32 n;
            memcpy(&key, data + at, 8);
            memcpy(&n, data + at + 8, 4);
            if (n == 0 || n > (u32)(size - at - 12)) break;   // cut short (power off while writing)
            s_cache[key].assign(data + at + 12, data + at + 12 + n);
            at += 12 + n;
        }
        s_cacheBytes = (u32)at;
    }
    free(data);
    fclose(f);
    if (!s_cacheBytes) remove(s_cachePath);   // not ours, too large or damaged: start again
    H64_INFO("[xenos] shader cache %s: %u shaders, %u KB", s_cachePath, (u32)s_cache.size(), s_cacheBytes >> 10);
}

static void shader_cache_add(u64 key, const void *code, u32 n)
{
    FILE *f;
    if (!s_cachePath[0] || !n || s_cacheBytes + 12 + n > SHADER_CACHE_MAX) return;
    s_cache[key].assign((const u8 *)code, (const u8 *)code + n);
    // Appended with a seek to the end ("ab" is not trusted on the console:
    // FILE_APPEND_DATA writes landed at offset 0).
    f = s_cacheBytes ? fopen(s_cachePath, "r+b") : NULL;
    if (!f)
    {
        f = fopen(s_cachePath, "wb");
        if (!f) return;
        fwrite(s_cacheMagic, 1, 8, f);
        s_cacheBytes = 8;
    }
    fseek(f, 0, SEEK_END);
    if (fwrite(&key, 8, 1, f) == 1 && fwrite(&n, 4, 1, f) == 1 && fwrite(code, 1, n, f) == n)
        s_cacheBytes += 12 + n;
    fclose(f);
    s_cacheAdds++;
}

void h64_xenos_set_shader_cache(const char *path)
{
    if (!strcmp(s_cachePath, path ? path : "")) return;   // kept from the previous game
    strncpy(s_cachePath, path ? path : "", sizeof(s_cachePath) - 1);
    s_cachePath[sizeof(s_cachePath) - 1] = 0;
    s_cache.clear();
    s_cacheBytes = 0;
    s_cacheLoaded = 0;
}

static IDirect3DPixelShader9 *compile_ps(IDirect3DDevice9 *dev, const char *src)
{
    IDirect3DPixelShader9 *ps = NULL;
    LPD3DXBUFFER code;
    u64 key = shader_key(src);
    std::map<u64, std::vector<u8> >::iterator it;
    if (!s_cacheLoaded) shader_cache_load();
    it = s_cache.find(key);
    if (it != s_cache.end())
    {
        dev->CreatePixelShader((const DWORD *)&it->second[0], &ps);
        if (ps)
        {
            s_cacheHits++;
            return ps;
        }
        s_cache.erase(it);   // refused: compiled again below
    }
    code = compile_ps_code(src);
    if (!code) return NULL;
    dev->CreatePixelShader((const DWORD *)code->GetBufferPointer(), &ps);
    if (ps) shader_cache_add(key, code->GetBufferPointer(), (u32)code->GetBufferSize());
    code->Release();
    return ps;
}

static IDirect3DVertexShader9 *compile_vs(IDirect3DDevice9 *dev, const char *src)
{
    LPD3DXBUFFER code = NULL, err = NULL;
    IDirect3DVertexShader9 *vs = NULL;
    if (FAILED(D3DXCompileShader(src, (UINT)strlen(src), NULL, NULL, "main", "vs_3_0", 0, &code, &err, NULL)))
    {
        H64_ERROR("[xenos] vertex shader compile failed: %s", err ? (const char *)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return NULL;
    }
    dev->CreateVertexShader((const DWORD *)code->GetBufferPointer(), &vs);
    code->Release();
    if (err) err->Release();
    return vs;
}

// Vertex positions arrive in N64 pixels; c0 = (2 / fb width, -2 / fb height).
// The RDP interpolates shade linearly in screen space, the GPU perspective-
// correctly: the shade also goes out multiplied by w with w beside it, and the
// combiner divides, which gives the screen-linear value (texture coordinates
// stay perspective-correct, as the RDP's are). Fog in the shade alpha on large
// ground triangles (OoT's Kokiri paths) depends on it.
// Depth: the RDP clamps Z per pixel, the GPU clips a triangle at z = 0 and 1.
// The position's z is clamped here (nothing is clipped) and the real z goes
// along (lw.y / lw.x, screen-linear); triangles with a vertex out of range get
// a combiner variant (KEY_DEPTH) that writes the clamped per-pixel depth, with
// the decal bias of set_depth (c7) applied there.
static const char s_vsSource[] =
    "float4 scale : register(c0);\n"
    "struct VIN { float4 pos : POSITION; float4 col : COLOR0; float4 tc : TEXCOORD0; };\n"
    "struct VOUT { float4 pos : POSITION; float4 col : COLOR0; float4 tc : TEXCOORD0; float4 lcol : TEXCOORD1; float4 lw : TEXCOORD2; };\n"
    "VOUT main(VIN i) {\n"
    "  VOUT o; float w = i.pos.w;\n"
    "  o.pos = float4((i.pos.x * scale.x - 1.0) * w, (i.pos.y * scale.y + 1.0) * w, 0.0, w);\n"
    "  o.pos.z = saturate(i.pos.z) * w;\n"
    "  float4 c = saturate(i.col);\n"
    "  o.col = c; o.tc = i.tc; o.lcol = c * w; o.lw = float4(w, i.pos.z * w, o.pos.z, 0.0); return o; }\n";

// Anti-flicker: the average of two pictures.
static const char s_psMixSource[] =
    "sampler t0 : register(s0);\n"
    "sampler t1 : register(s1);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return (tex2D(t0, tc.xy) + tex2D(t1, tc.xy)) * 0.5; }\n";

// 16:9 pillarbox sides: the picture's edge columns, blurred (5 x 5 taps
// prm.xy apart, inside lim) and darkened (prm.z).
static const char s_psAmbientSource[] =
    "sampler t0 : register(s0);\n"
    "float4 prm : register(c0);\n"
    "float4 lim : register(c1);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR {\n"
    "  float3 s = 0;\n"
    "  for (int i = -2; i <= 2; i++)\n"
    "    for (int j = -2; j <= 2; j++)\n"
    "      s += tex2D(t0, clamp(tc.xy + float2(i, j) * prm.xy, lim.xy, lim.zw)).rgb;\n"
    "  return float4(s * (prm.z / 25.0), 1.0);\n"
    "}\n";

static const char s_psCopySource[] =
    "sampler t0 : register(s0);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return tex2D(t0, tc.xy); }\n";

// Writes a depth image decoded on the CPU (R32F) into the EDRAM depth.
static const char s_psDepthUpSource[] =
    "sampler t0 : register(s0);\n"
    "struct PSOUT { float4 c : COLOR; float d : DEPTH; };\n"
    "PSOUT main(float4 col : COLOR0, float4 tc : TEXCOORD0) { PSOUT o; float d = tex2D(t0, tc.xy).r; o.c = float4(d, frac(d * 16.0), 0.0, 1.0); o.d = d; return o; }\n";

// Edge smoothing at display time, in place of the VI's anti-aliasing filter
// (all three games run the VI in "AA and resample" mode, which blends the
// edges of polygons with the background using the coverage the RDP stored;
// Xenos has no coverage). This is FXAA 2 (Timothy Lottes, public domain, as
// in NVIDIA's FXAA_PC_CONSOLE path): luma-based edge direction, then a blend
// of 2 or 4 taps along the edge, kept only when it stays within the local
// luma range. c0 = (1/width, 1/height) of the frame texture.
static const char s_psSmoothSource[] =
    "sampler t0 : register(s0);\n"
    "float4 rcp : register(c0);\n"
    "float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR {\n"
    "  float2 uv = tc.xy;\n"
    "  float3 rgbM = tex2D(t0, uv).rgb;\n"
    "  float lNW = luma(tex2D(t0, uv + float2(-0.5, -0.5) * rcp.xy).rgb);\n"
    "  float lNE = luma(tex2D(t0, uv + float2( 0.5, -0.5) * rcp.xy).rgb);\n"
    "  float lSW = luma(tex2D(t0, uv + float2(-0.5,  0.5) * rcp.xy).rgb);\n"
    "  float lSE = luma(tex2D(t0, uv + float2( 0.5,  0.5) * rcp.xy).rgb);\n"
    "  float lM = luma(rgbM);\n"
    "  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));\n"
    "  float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));\n"
    "  float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));\n"
    "  float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);\n"
    "  float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);\n"
    "  dir = clamp(dir * rcpMin, -8.0, 8.0) * rcp.xy;\n"
    "  float3 a = 0.5 * (tex2D(t0, uv + dir * (1.0 / 3.0 - 0.5)).rgb + tex2D(t0, uv + dir * (2.0 / 3.0 - 0.5)).rgb);\n"
    "  float3 b = a * 0.5 + 0.25 * (tex2D(t0, uv - dir * 0.5).rgb + tex2D(t0, uv + dir * 0.5).rgb);\n"
    "  float lB = luma(b);\n"
    "  return float4((lB < lMin || lB > lMax) ? a : b, 1.0);\n"
    "}\n";

// Used when a combiner shader does not compile: texture times shade.
static const char s_psFallbackSource[] =
    "sampler t0 : register(s0);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return tex2D(t0, tc.xy) * col; }\n";

static const char s_psFillSource[] =
    "float4 fill : register(c0);\n"
    "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0) : COLOR { return fill; }\n";

// Combiner inputs. Constants: c0 primitive, c1 environment, c2 fog colour,
// c3 blend colour, c4 (prim LOD fraction, K4, K5, LOD fraction), c5 key centre, c6 key scale.
static const char *rgb_a(u32 s)
{
    static const char *t[16] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "1.0", "noise.rgb",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0" };
    return t[s & 15];
}
static const char *rgb_b(u32 s)
{
    static const char *t[16] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "keyc.rgb", "misc.yyy",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0" };
    return t[s & 15];
}
static const char *rgb_c(u32 s)
{
    static const char *t[32] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "keys.rgb", "comb.aaa",
                                 "t0.aaa", "t1.aaa", "prim.aaa", "shade.aaa", "env.aaa", "misc.www", "misc.xxx", "misc.zzz",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0",
                                 "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0", "0.0" };
    return t[s & 31];
}
static const char *rgb_d(u32 s)
{
    static const char *t[8] = { "comb.rgb", "t0.rgb", "t1.rgb", "prim.rgb", "shade.rgb", "env.rgb", "1.0", "0.0" };
    return t[s & 7];
}
static const char *a_abd(u32 s)
{
    static const char *t[8] = { "comb.a", "t0.a", "t1.a", "prim.a", "shade.a", "env.a", "1.0", "0.0" };
    return t[s & 7];
}
static const char *a_c(u32 s)
{
    static const char *t[8] = { "misc.w", "t0.a", "t1.a", "prim.a", "shade.a", "env.a", "misc.x", "0.0" };
    return t[s & 7];
}

// KEY_LODLIN: with KEY_LOD and without KEY_3POINT, bilinear (else point).
// KEY_FOG: fog by shade alpha; KEY_FOGC: fog by the combined alpha (2 cycles).
// Both (they exclude each other, and the key has no bit left): the fog colour
// itself, whatever the combiner gave (blend_fog_tint).
enum { KEY_TWO_CYCLE = 1, KEY_FOG = 2, KEY_DEPTH = 4, KEY_3POINT = 8, KEY_ADITHER = 16, KEY_LOD = 32, KEY_LODLIN = 64,
       KEY_FOGC = 128, KEY_FOGONLY = KEY_FOG | KEY_FOGC };
#define TRI_ZOUT 0x100   // batch flag beside H64_TRI_*: a vertex Z outside the RDP range

// In the second cycle the RDP's TEXEL0 input is texel 1 and TEXEL1 is the next
// pixel's texel 0 (pipelining; ParaLLEl-RDP's shading follows it): t0 and t1
// swap there. OoT's Kokiri paths take their alpha from "TEXEL1" in cycle 2,
// i.e. from the I4 mask in tile 0: with t1 they came out opaque.
// The RDP computes (a - b) * c + d in 9-bit signed arithmetic around 128
// (ParaLLEl-RDP combiner.h, clamping.h): a result over 383 wraps to dark
// values, under -128 to white, and only then is it clamped to 0..255 (the
// last cycle; the first of two passes its result on unclamped). Saturating
// instead turned (1 - PRIM) * TEXEL0 + 1 white where the RDP shows the wrapped
// texture (render tests, combiner_1cycle). In 0..1 units: 1.0 = 255.
static const char s_psWrap9Source[] =
    "float4 w9n(float4 x) { float4 t = x * 255.0 - 128.0; t -= 512.0 * floor((t + 256.0) / 512.0); return (t + 128.0) / 255.0; }\n"
    "float4 w9(float4 x) { return saturate(w9n(x)); }\n";

// Texture LOD (KEY_LOD), after the RDP (h64_rdp_compute_lod, ParaLLEl-RDP
// texture.h): lod = the largest of the four derivatives of the texture
// coordinates before the tile shift, in texels; level floor(log2(lod)),
// LOD fraction lod / 2^level - 1; past the last level: the last one, fraction
// 1; magnified (lod < 1): level 0 on both units and fraction 0 (1 with a
// single level), or with detail or sharpen the base tile and the next, the
// fraction max(min level, lod) (minus 1 for sharpen). Detail: the base tile is
// the detail texture, the chain starts at the next tile (TEXEL0 = level + 1).
// TEXEL0 and TEXEL1 are atlas entries k0 and k1.
// The tiles sit side by side in one texture (MipEntry), each entry with its
// own transform from the base tile's coordinates (p = sb * a + b: the tile's
// shift and lo), size and addressing, so the shader filters (point, bilinear
// or the RDP's 3-point) in each tile's own texel coordinates.
// Constants: c10 lodc = (last level, filter, mode, min level); c11..c18 per
// entry (x offset, width, height, S addressing + 4 * T addressing: 0 wrap,
// 1 clamp, 2 mirror); c19..c26 per entry (a.s, a.t, b.s, b.t); c27 = (atlas
// width, height, raw units per base texel S, T).
static const char s_psLodSource[] =
    "float4 mA0 : register(c11); float4 mA1 : register(c12); float4 mA2 : register(c13); float4 mA3 : register(c14);\n"
    "float4 mA4 : register(c15); float4 mA5 : register(c16); float4 mA6 : register(c17); float4 mA7 : register(c18);\n"
    "float4 mB0 : register(c19); float4 mB1 : register(c20); float4 mB2 : register(c21); float4 mB3 : register(c22);\n"
    "float4 mB4 : register(c23); float4 mB5 : register(c24); float4 mB6 : register(c25); float4 mB7 : register(c26);\n"
    "float4 atl : register(c27);\n"
    "float4 lodA(float k) {\n"
    "  return k < 0.5 ? mA0 : k < 1.5 ? mA1 : k < 2.5 ? mA2 : k < 3.5 ? mA3 : k < 4.5 ? mA4 : k < 5.5 ? mA5 : k < 6.5 ? mA6 : mA7;\n"
    "}\n"
    "float4 lodB(float k) {\n"
    "  return k < 0.5 ? mB0 : k < 1.5 ? mB1 : k < 2.5 ? mB2 : k < 3.5 ? mB3 : k < 4.5 ? mB4 : k < 5.5 ? mB5 : k < 6.5 ? mB6 : mB7;\n"
    "}\n"
    // Texel addresses inside an entry: columns b.x, b.x + 1 and rows b.y, b.y + 1
    // at once (one float4: the per-tap version took the console's compiler
    // 150-380 ms per shader), each wrapped, clamped or mirrored as its axis says.
    "float4 lodaddr(float2 b, float4 e) {\n"
    "  float mt = floor(e.w * 0.25), ms = e.w - 4.0 * mt;\n"
    "  float4 i = float4(b.x, b.x + 1.0, b.y, b.y + 1.0), sz = e.yyzz, md = float4(ms, ms, mt, mt);\n"
    "  float4 w = i - sz * floor(i / sz);\n"
    "  float4 m = i - 2.0 * sz * floor(i / (2.0 * sz));\n"
    "  m = m < sz ? m : 2.0 * sz - 1.0 - m;\n"
    "  float4 a = md < 0.5 ? w : (md < 1.5 ? clamp(i, 0.0, sz - 1.0) : m);\n"
    "  return float4((e.x + a.xy + 0.5) / atl.x, (a.zw + 0.5) / atl.y);\n"
    "}\n"
    // LODMODE (defined before this text by the shader key): 0 point, 1 bilinear,
    // 2 the RDP's 3-point; one filter per shader keeps it short.
    "float4 lodfetch(sampler s, float2 sb, float k) {\n"
    "  float4 e = lodA(k), t = lodB(k);\n"
    "  float2 p = sb * t.xy + t.zw;\n"
    "  float2 b = floor(p);\n"
    "  float4 uv = lodaddr(b, e);\n"
    "  float4 c00 = tex2Dlod(s, float4(uv.x, uv.z, 0.0, 0.0));\n"
    "#if LODMODE == 0\n"
    "  return c00;\n"
    "#else\n"
    "  float2 f = p - b;\n"
    "  float4 c10 = tex2Dlod(s, float4(uv.y, uv.z, 0.0, 0.0));\n"
    "  float4 c01 = tex2Dlod(s, float4(uv.x, uv.w, 0.0, 0.0));\n"
    "  float4 c11 = tex2Dlod(s, float4(uv.y, uv.w, 0.0, 0.0));\n"
    "#if LODMODE == 1\n"
    "  return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);\n"
    "#else\n"
    "  return (f.x + f.y < 1.0) ? c00 + f.x * (c10 - c00) + f.y * (c01 - c00)\n"
    "                           : c11 + (1.0 - f.x) * (c01 - c11) + (1.0 - f.y) * (c10 - c11);\n"
    "#endif\n"
    "#endif\n"
    "}\n";
// KEY_LOD's TEXEL0/TEXEL1; lodc2 (c28): x 0 plain, 1 detail, 2 sharpen.
static const char s_psLodMain[] =
    "  float2 sb = tc.xy * tsize0.xy - 0.5;\n"   // base tile texel coordinates (tex_coord adds half a texel)
    "  float2 ddxs = ddx(sb) * atl.zw, ddys = ddy(sb) * atl.zw;\n"   // in texels before the tile shift
    "  float lodm = max(max(abs(ddxs.x), abs(ddxs.y)), max(abs(ddys.x), abs(ddys.y)));\n"
    "  float lv0 = 0.0, k0 = 0.0, k1 = 0.0, lfr = lodc.x < 0.5 ? 1.0 : 0.0;\n"
    "  bool dist = false;\n"
    "  if (lodm >= 1.0) {\n"
    "    lv0 = floor(log2(lodm));\n"
    "    if (lv0 >= lodc.x) { lv0 = lodc.x; dist = true; lfr = 1.0; }\n"
    "    else lfr = saturate(lodm * exp2(-lv0) - 1.0);\n"
    "    k0 = lv0; k1 = dist ? lv0 : lv0 + 1.0;\n"
    "    if (lodc2.x > 0.5 && lodc2.x < 1.5) { k0 = lv0 + 1.0; k1 = dist ? lv0 + 1.0 : lv0 + 2.0; }\n"   // detail
    "  } else if (lodc2.x > 0.5) {\n"   // magnified, detail or sharpen
    "    k0 = 0.0; k1 = 1.0;\n"
    "    lfr = max(lodc.w, lodm) - (lodc2.x > 1.5 ? 1.0 : 0.0);\n"
    "  }\n"
    "  float4 t0 = lodfetch(s0, sb, k0);\n"
    "  float4 t1 = lodfetch(s1, sb, k1);\n"
    "  float4 lodv = lfr.xxxx;\n";

static void combiner_cycle(char *out, size_t len, const H64RdpCombiner *c, int second, int last)
{
    char *p;
    const char *ra = rgb_a(c->rgbMulAdd), *rb = rgb_b(c->rgbMulSub), *rc = rgb_c(c->rgbMul), *rd = rgb_d(c->rgbAdd);
    // Only constants (0.0, 1.0) make a scalar, which the XDK's float3() does
    // not take: the shader did not compile and the fallback drew instead.
    int scalar = isdigit((u8)ra[0]) && isdigit((u8)rb[0]) && isdigit((u8)rc[0]) && isdigit((u8)rd[0]);
    char fmt[128];
    sprintf_s(fmt, sizeof(fmt), scalar ? "  comb = %s(float4(((%%s - %%s) * %%s + %%s).xxx, (%%s - %%s) * %%s + %%s));\n"
                                       : "  comb = %s(float4(float3((%%s - %%s) * %%s + %%s), (%%s - %%s) * %%s + %%s));\n",
              last ? "w9" : "w9n");
    sprintf_s(out, len, fmt, ra, rb, rc, rd, a_abd(c->aMulAdd), a_abd(c->aMulSub), a_c(c->aMul), a_abd(c->aAdd));
    if (!second) return;
    for (p = out; *p; p++)
        if (p[0] == 't' && (p[1] == '0' || p[1] == '1') && p[2] == '.')
        {
            p[1] = p[1] == '0' ? '1' : '0';
            p += 2;
        }
}

// The RDP's bilinear filter is a 3-point one: of the 2x2 texels around the
// sample it blends the 3 of the triangle the sample falls in (the diagonal
// from the lower-left to the upper-right texel splits the square). Sampled
// with point filtering; tsize = (width, height, 1/width, 1/height).
static const char s_ps3PointSource[] =
    "float4 tex3p(sampler s, float2 uv, float4 tsize) {\n"
    "  float2 p = uv * tsize.xy - 0.5;\n"
    "  float2 f = frac(p);\n"
    "  float2 b = (floor(p) + 0.5) * tsize.zw;\n"
    "  float4 c00 = tex2D(s, b);\n"
    "  float4 c10 = tex2D(s, b + float2(tsize.z, 0.0));\n"
    "  float4 c01 = tex2D(s, b + float2(0.0, tsize.w));\n"
    "  float4 c11 = tex2D(s, b + tsize.zw);\n"
    "  return (f.x + f.y < 1.0) ? c00 + f.x * (c10 - c00) + f.y * (c01 - c00)\n"
    "                           : c11 + (1.0 - f.x) * (c01 - c11) + (1.0 - f.y) * (c10 - c11);\n"
    "}\n";

static IDirect3DPixelShader9 *combiner_shader(Xenos *x, u32 flags)
{
    u64 key = (x->combineRaw & 0x00FFFFFFFFFFFFFFull) | ((u64)flags << 56);
    std::map<u64, IDirect3DPixelShader9 *> &shaders = x->screenBlend ? x->shadersScreen : x->alphaCvg ? x->shadersCvg : x->shaders;
    std::map<u64, int> &t1map = x->screenBlend ? x->shaderT1Screen : x->shaderT1;
    std::map<u64, IDirect3DPixelShader9 *>::iterator it = shaders.find(key);
    // static: ~20 KB, too much for a worker thread's stack (one thread compiles shaders at a time)
    static char src[12288], c0[512], c1[512], dbg[256], texs[2048], lodsrc[6144];
    IDirect3DPixelShader9 *ps;
    if (it != shaders.end())
    {
        x->usesT1 = t1map[key];
        return it->second;
    }
    combiner_cycle(c0, sizeof(c0), &x->st->combiner[0], 0, !(flags & KEY_TWO_CYCLE));
    if (flags & KEY_TWO_CYCLE) combiner_cycle(c1, sizeof(c1), &x->st->combiner[1], 1, 1);
    else c1[0] = 0;
    // Profile gfxScreenBlend: the second cycle's (1 - T) * COMBINED + T, T the
    // frame behind the pixel, is done by the blender (src * (1 - dest) + dest):
    // the shader gives the first cycle's result, clamped.
    if (x->screenBlend) strcpy(c1, "  comb = saturate(comb);\n");
    // ALPHA_CVG_SEL without CVG_X_ALPHA: the RDP's alpha (blender, alpha
    // compare) is the pixel's coverage, full inside a primitive, whatever
    // the combiner gave (combiner_cycle1 in h64_rdp_render.cpp).
    if (x->alphaCvg)
    {
        char *last = (flags & KEY_TWO_CYCLE) ? c1 : c0;
        size_t n = strlen(last);
        if (n + 24 < sizeof(c0)) strcpy(last + n, "  comb.a = 1.0;\n");
    }
    x->usesT1 = strstr(c0, "t1.") || strstr(c1, "t1.");
    t1map[key] = x->usesT1;
    if (flags & KEY_LOD)
    {
        // The combiner's LOD fraction (misc.w, a constant) becomes the pixel's (lodv.w).
        char *p;
        for (p = strstr(c0, "misc.w"); p; p = strstr(p + 4, "misc.w")) memcpy(p, "lodv", 4);
        for (p = strstr(c1, "misc.w"); p; p = strstr(p + 4, "misc.w")) memcpy(p, "lodv", 4);
    }
    lodsrc[0] = 0;
    if (flags & KEY_LOD)
        sprintf_s(lodsrc, sizeof(lodsrc), "#define LODMODE %d\n%s",
                  (flags & KEY_3POINT) ? 2 : (flags & KEY_LODLIN) ? 1 : 0, s_psLodSource);
    {
        // TEXEL0/TEXEL1: one tile each, or (texture LOD) the pixel's levels of the mip chain.
        if (flags & KEY_LOD) strcpy(texs, s_psLodMain);
        else
            sprintf_s(texs, sizeof(texs), "  float4 t0 = %s;\n  float4 t1 = %s;\n",
                      (flags & KEY_3POINT) ? "tex3p(s0, tc.xy, tsize0)" : "tex2D(s0, tc.xy)",
                      (flags & KEY_3POINT) ? "tex3p(s1, tc.zw, tsize1)" : "tex2D(s1, tc.zw)");
    }
    if (x->debug == 1) { strcpy(c0, "  comb = float4(1.0, 0.0, 0.0, 1.0);\n"); c1[0] = 0; }
    if (x->debug == 2) { strcpy(c0, "  comb = float4(shade.rgb, 1.0);\n"); c1[0] = 0; }
    if (x->debug == 3) { strcpy(c0, "  comb = float4(t0.rgb, 1.0);\n"); c1[0] = 0; }
    // xenosdebug=13/14 (measuring tool): each pixel shows its depth, red the
    // value, green the value * 64 (fraction), blue 1 when the shader writes
    // the depth itself (KEY_DEPTH); 13 the N64 depth (screen-linear z), 14
    // the depth the GPU interpolates from the clamped vertex z.
    dbg[0] = 0;
    if (x->debug == 13 || x->debug == 14)
        sprintf_s(dbg, sizeof(dbg), "  { float zz = %s; o.c = float4(zz, frac(zz * 64.0), %s, 1.0) + t0 * zbias.w; }\n",
                  x->debug == 13 ? "lw.y / lw.x" : "lw.z / lw.x", (flags & KEY_DEPTH) ? "1.0" : "0.0");
    sprintf_s(src, sizeof(src),
              "sampler s0 : register(s0);\n"
              "sampler s1 : register(s1);\n"
              "float4 prim : register(c0);\n"
              "float4 env : register(c1);\n"
              "float4 fogc : register(c2);\n"
              "float4 blendc : register(c3);\n"
              "float4 misc : register(c4);\n"
              "float4 keyc : register(c5);\n"
              "float4 keys : register(c6);\n"
              "float4 zbias : register(c7);\n"
              "float4 tsize0 : register(c8);\n"
              "float4 tsize1 : register(c9);\n"
              "float4 lodc : register(c10);\n"
              "float4 lodc2 : register(c28);\n"
              "%s%s%s"
              "struct PSOUT { float4 c : COLOR; %s };\n"
              "PSOUT main(float4 col : COLOR0, float4 tc : TEXCOORD0, float4 lcol : TEXCOORD1, float4 lw : TEXCOORD2, float2 vpos : VPOS) {\n"
              "  PSOUT o;\n"
              "  float4 shade = saturate(lcol / lw.x);\n"
              "%s"
              "  float4 noise = frac(sin(dot(vpos, float2(12.9898, 78.233))) * 43758.5453);\n"
              "  float4 comb = float4(0.0, 0.0, 0.0, 0.0);\n"
              "%s%s%s%s"
              "  o.c = comb;\n"
              "%s%s"
              "  return o;\n"
              "}\n",
              s_psWrap9Source, (flags & KEY_3POINT) ? s_ps3PointSource : "", lodsrc,
              (flags & KEY_DEPTH) ? "float d : DEPTH;" : "",
              texs,
              c0, c1, (flags & KEY_FOGONLY) == KEY_FOGONLY ? "  comb.rgb = fogc.rgb;\n" :
                      (flags & KEY_FOG) ? "  comb.rgb = lerp(comb.rgb, fogc.rgb, shade.a);\n" :
                      (flags & KEY_FOGC) ? "  comb.rgb = lerp(comb.rgb, fogc.rgb, saturate(comb.a));\n" : "",
              // Dithered alpha compare: the RDP keeps a pixel whose alpha is at
              // least a random threshold (pixel noise): a grainy translucency.
              (flags & KEY_ADITHER) ? "  clip(comb.a - noise.x);\n" : "",
              // Xenos computes ddx/ddy with a texture unit: a shader whose
              // combiner reads no texture had no sampler left and failed to
              // compile (X3602, Banjo-Kazooie); t0 * zbias.w (always 0) keeps s0.
              (flags & KEY_DEPTH) ? "  float z = lw.y / lw.x;\n"
                                    "  o.d = saturate(z + zbias.x + zbias.y * max(abs(ddx(z)), abs(ddy(z))));\n"
                                    "  o.c += t0 * zbias.w;\n" : "", dbg);
    if (x->debug == 18)
    {
        // xenosdebug=18: the combiner part of each shader before it is compiled
        // (warnings reach the log file at once: a compile that crashes is seen).
        H64_WARN("[xenos] compiling shader %08X%08X flags %X:", (u32)(key >> 32), (u32)key, flags);
        H64_WARN("[xenos]   c0: %s", c0);
        H64_WARN("[xenos]   c1: %s", c1);
    }
    ps = compile_ps(x->dev, src);
    shaders[key] = ps;
    x->stats.shaderCompiles++;
    return ps;
}

// ---------------------------------------------------------------- textures
static void retire_all_textures(Xenos *x)
{
    std::map<u64, TexEntry>::iterator it;
    x->dev->SetTexture(0, x->dummy);
    x->dev->SetTexture(1, x->dummy);
    x->dev->BlockUntilIdle();
    // The GPU is idle: the textures can go back to the pool (or be released).
    for (it = x->textures.begin(); it != x->textures.end(); ++it)
    {
        TexEntry *e = &it->second;
        if (!e->tex || e->chunk >= 0) continue;   // arena headers: freed below
        if (x->poolBytes + e->w * e->h * 4 <= MAX_POOL_BYTES)
        {
            x->pool[(e->w << 16) | e->h].push_back(e->tex);
            x->poolBytes += e->w * e->h * 4;
        }
        else
            e->tex->Release();
    }
    x->textures.clear();
    x->textureBytes = 0;
    {
        std::map<u64, MipEntry>::iterator mi;
        for (mi = x->mips.begin(); mi != x->mips.end(); ++mi)
            if (mi->second.tex) mi->second.tex->Release();
        x->mips.clear();
        x->mipBytes = 0;
        x->mipMemo.gen = 0xFFFFFFFFu;
        x->mipMemo.tex = NULL;
    }
    {
        u32 c, k;
        for (c = 0; c < ARENA_CHUNKS; c++)
        {
            for (k = 0; k < x->arenaHeaders[c].size(); k++) delete x->arenaHeaders[c][k];
            x->arenaHeaders[c].clear();
            x->arenaKeys[c].clear();
            x->chunkUse[c] = 0xFFFFFFFFu;   // (after the wait for the GPU above)
        }
        x->arenaHead = 0;
    }
    x->tmemGen++;   // the memos point at released textures
    x->retires++;
}

static u64 fnv64(u64 h, const u8 *p, u32 n)
{
    u32 i;
    for (i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}

// Hash of TMEM bytes for the texture cache key: 8 bytes at a time in four
// independent lanes (the multiplies overlap on the in-order Xenon), instead of
// FNV byte by byte (up to 4 KB per lookup: 3-6 ms a frame in OoT).
static u64 mem_hash(u64 h, const u8 *p, u32 n)
{
    u64 a = h ^ 0x9E3779B97F4A7C15ull, b = h + 0xC2B2AE3D27D4EB4Full, c = h ^ 0x165667B19E3779F9ull, d = h - 0x85EBCA77C2B2AE63ull;
    u32 i = 0;
    for (; i + 32 <= n; i += 32)
    {
        u64 w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 0x100000001B3ull; b = (b ^ w1) * 0x100000001B3ull;
        c = (c ^ w2) * 0x100000001B3ull; d = (d ^ w3) * 0x100000001B3ull;
    }
    for (; i + 8 <= n; i += 8)
    {
        u64 w;
        memcpy(&w, p + i, 8);
        a = (a ^ w) * 0x100000001B3ull;
    }
    for (; i < n; i++) b = (b ^ p[i]) * 0x100000001B3ull;
    h = a ^ (b << 1) ^ (c << 2) ^ (d << 3) ^ n;
    h ^= h >> 31;
    h *= 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

static u32 tile_extent(u32 lo, u32 hi)
{
    s32 n = (s32)((hi >> 2) - (lo >> 2)) + 1;
    return n < 1 ? 1 : n > 1024 ? 1024 : (u32)n;
}

// Decoded texture size and addressing for one tile.
static void tile_layout(const H64RdpTile *t, TexBinding *b, int copy, int maskToTile, int tlut)
{
    u32 tw = tile_extent(t->slo, t->shi), th = tile_extent(t->tlo, t->thi);
    u32 ms = t->maskS ? 1u << (t->maskS > 10 ? 10 : t->maskS) : 0, mt = t->maskT ? 1u << (t->maskT > 10 ? 10 : t->maskT) : 0;
    b->ox = b->oy = 0;
    b->clampS = (t->flags & TILE_CLAMP_S) || !ms;
    b->clampT = (t->flags & TILE_CLAMP_T) || !mt;
    b->mirrorS = !b->clampS && (t->flags & TILE_MIRROR_S);
    b->mirrorT = !b->clampT && (t->flags & TILE_MIRROR_T);
    b->wrapS = !b->clampS && !b->mirrorS;
    b->wrapT = !b->clampT && !b->mirrorT;
    // Clamped: the whole tile (wrapped inside by the mask, if any). Wrapped or
    // mirrored: one period of the mask.
    b->w = b->clampS ? tw : ms;
    b->h = b->clampT ? th : mt;
    // Profile gfxMaskToTile: a wrapped axis whose mask is wider than the tile
    // repeats the tile itself. Mickey's Speedway declares 24x24 32-bit
    // textures (animated, 6 images) with 256x256 masks: each was decoded as
    // 65536 texels, its key hashing nearly all TMEM, so again every frame
    // (~3 a frame, 11-15 ms in a race). The same where the game samples the
    // tile's texels only.
    if (maskToTile && b->wrapS && ms > tw) b->w = tw;
    if (maskToTile && b->wrapT && mt > th) b->h = th;
    // A clamped tile can be declared far larger than TMEM holds (S2DEX strips:
    // up to 1024 texels a side): past the texels TMEM has, the sampler would
    // read the same words again. Decode at most what the tile can address.
    {
        u32 stride = t->stride ? t->stride : 8;
        // 32-bit: split halves (2 bytes a texel in each); YUV: one luma byte a
        // texel in the upper half (cut at half its width, Vigilante 8's
        // pictures repeated their middle column).
        int yuv = t->fmt == 1 && t->size == 2;
        u32 rowTexels = yuv ? stride : t->size == 0 ? stride * 2 : t->size == 1 ? stride : stride / 2;
        // CI textures: the lower half only when the TLUT (upper half) is on;
        // without it the RDP reads all of TMEM (Banjo-Tooie's shadow strips,
        // CI8 112 x 36: their lower half repeated the upper, vertical lines).
        int half = yuv || t->size == 3 || (t->fmt == 2 && t->size <= 1 && tlut);
        u32 rows = half ? 2048 / stride : 4096 / stride;
        if (rowTexels < 1) rowTexels = 1;
        if (rows < 1) rows = 1;
        // Not with a mask: the decode then wraps or mirrors inside it, and a
        // clamped, mirrored tile is wider than the TMEM rows (Smash Bros.'
        // Mario: half a face and half the cap's M, mirrored over 64 texels,
        // were cut at 32).
        if (b->clampS && !ms && b->w > rowTexels) b->w = rowTexels;
        if (b->clampT && !mt && b->h > rows) b->h = rows;
        // Copy mode does not clamp (ParaLLEl-RDP's copy sampling, the
        // software RDP): without a mask the texels run on past the tile's
        // size, over the TMEM rows. Tonic Trouble's menu draws 64x32 copy
        // rectangles with a 16x8 tile: blocks of the first texels.
        if (copy && !ms && b->w < rowTexels) b->w = rowTexels;
        if (copy && !mt && b->h < rows) b->h = rows;
        // Wrapped in T over more lines than TMEM holds: line y reads the same
        // TMEM words as line y mod (TMEM bytes / stride), so one such period is
        // the whole texture (a power of two dividing the mask; at least 2 for
        // the odd-line word swap).
        {
            u32 bytes = (t->size == 3 || (t->fmt == 2 && t->size <= 1 && tlut)) ? 2048 : 4096;
            if (b->wrapT && stride && bytes % stride == 0)
            {
                u32 p = bytes / stride;
                if (p < 2) p = 2;
                if ((p & (p - 1)) == 0 && b->h > p && b->h % p == 0) b->h = p;
            }
        }
    }
}

static s32 mask_coord(u32 mask, int mirror, s32 v)
{
    if (mask)
    {
        s32 m = 1 << mask;
        if (mirror && (v & m)) v = ~v;
        v &= m - 1;
    }
    return v;
}

static IDirect3DTexture9 *lookup_texture(Xenos *x, u32 tileIndex, TexBinding *b);

// The texture of a tile, from the memo while neither TMEM nor the tile changed.
// ---------------------------------------------------------------- hi-res textures
// A community texture pack converted by h64hdconv (core/rdp/h64_hdpack.h):
// when a tile's texture has a picture in the pack (same Rice key, same
// original size, the whole texture decoded), that picture is bound instead.
// Texture coordinates stay as they are: they are normalised to the original
// size, which the picture covers. Off (no pack) nothing here runs.

static int hd_cmp(const H64HdEntry &e, u32 tex, u32 pal, u32 fmt, u32 size, u32 flags)
{
    if (e.texCrc != tex) return e.texCrc < tex ? -1 : 1;
    if (e.palCrc != pal) return e.palCrc < pal ? -1 : 1;
    if (e.fmt != fmt) return e.fmt < fmt ? -1 : 1;
    if (e.size != size) return e.size < size ? -1 : 1;
    if (e.flags != flags) return e.flags < flags ? -1 : 1;
    return 0;
}

static int hd_search(const Xenos *x, u32 tex, u32 pal, u32 fmt, u32 size, u32 flags)
{
    int lo = 0, hi = (int)x->hdIndex.size() - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2, c = hd_cmp(x->hdIndex[mid], tex, pal, fmt, size, flags);
        if (!c) return mid;
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

static int hd_find(const Xenos *x, const H64HiresKey *k)
{
    int i = hd_search(x, k->texCrc, k->palCrc, k->fmt, k->size, k->hasPal ? H64HD_HAS_PAL : 0);
    if (i < 0 && k->hasPal)   // "#$#": any texture with this palette
        i = hd_search(x, 0, k->palCrc, k->fmt, k->size, H64HD_HAS_PAL | H64HD_WILDCARD);
    return i;
}

enum { HD_NONE = 0, HD_QUEUED, HD_READY, HD_REFUSED };
#define HD_IN_FLIGHT_MAX (16u << 20)   // pictures read ahead of their upload, at most
#define HD_PUMP_MS 2                   // upload time per frame, at most (graphics thread)

// The loader thread: reads the pictures hd_texture asks for, oldest request
// first, so the graphics thread never waits for the drive.
static DWORD WINAPI hd_thread(LPVOID arg)
{
    Xenos *x = (Xenos *)arg;
    FILE *f = fopen(x->hdPath, "rb");
    while (!x->hdQuit)
    {
        int i = -1;
        EnterCriticalSection(&x->hdLock);
        if (!x->hdReq.empty())
        {
            i = x->hdReq.front();
            x->hdReq.erase(x->hdReq.begin());
        }
        LeaveCriticalSection(&x->hdLock);
        if (i < 0)
        {
            WaitForSingleObject(x->hdWake, 100);
            continue;
        }
        {
            const H64HdEntry &e = x->hdIndex[i];
            u64 t0 = h64_prof_now(x->sys);
            u8 *data = (u8 *)malloc(e.bytes ? e.bytes : 1);
            if (data && (!f || fseek(f, (long)e.offset, SEEK_SET) || fread(data, 1, e.bytes, f) != e.bytes))
            {
                free(data);
                data = NULL;
            }
            EnterCriticalSection(&x->hdLock);
            x->hdDone.push_back(std::make_pair(i, data));
            x->hdReadTicks += h64_prof_now(x->sys) - t0;
            LeaveCriticalSection(&x->hdLock);
        }
    }
    if (f) fclose(f);
    return 0;
}

// Releases the least recently used picture the GPU is done with. Returns 0
// when there is none (every picture loaded was used in the last frames).
static int hd_evict(Xenos *x)
{
    u32 i, best = 0xFFFFFFFFu, bestUse = 0;
    for (i = 0; i < x->hdTex.size(); i++)
        if (x->hdState[i] == HD_READY && x->presentCount - x->hdUse[i] >= 8 &&
            (best == 0xFFFFFFFFu || (s32)(x->hdUse[i] - bestUse) < 0))
        {
            best = i;
            bestUse = x->hdUse[i];
        }
    if (best == 0xFFFFFFFFu) return 0;
    // Its last frame must be done on the GPU (fences of the last 8 presents).
    if (x->presentCount - bestUse <= 8 && (x->presentFenceSet & (1u << (bestUse & 7))) &&
        x->dev->IsFencePending(x->presentFence[bestUse & 7]))
        return 0;
    x->dev->SetTexture(0, x->dummy);   // (never release a texture still set on the device)
    x->dev->SetTexture(1, x->dummy);
    x->hdTex[best]->Release();
    x->hdTex[best] = NULL;
    x->hdState[best] = HD_NONE;
    x->hdBytes -= x->hdIndex[best].bytes;
    x->hdEvicted++;
    if (x->hdRefused)
    {
        // Room again: pictures refused for the budget may be asked for again.
        for (i = 0; i < x->hdState.size(); i++)
            if (x->hdState[i] == HD_REFUSED) x->hdState[i] = HD_NONE;
        x->hdRefused = 0;
    }
    return 1;
}

// The texture of pack entry i from its picture's data (DXT levels, rows of blocks).
static IDirect3DTexture9 *hd_upload(Xenos *x, int i, const u8 *data)
{
    const H64HdEntry &e = x->hdIndex[i];
    IDirect3DTexture9 *tex = NULL;
    u32 lvl, w = e.width, h = e.height, pos = 0, blockBytes = e.dxt == 1 ? 8 : 16;
    if (FAILED(x->dev->CreateTexture(w, h, e.mips, 0, e.dxt == 1 ? D3DFMT_LIN_DXT1 : D3DFMT_LIN_DXT4, 0, &tex, NULL)) || !tex)
        return NULL;
    for (lvl = 0; lvl < e.mips; lvl++)
    {
        D3DLOCKED_RECT lr;
        u32 rows = (h + 3) / 4, rowBytes = ((w + 3) / 4) * blockBytes, r;
        if (pos + rows * rowBytes > e.bytes) break;
        if (FAILED(tex->LockRect(lvl, &lr, NULL, 0))) break;
        for (r = 0; r < rows; r++) memcpy((u8 *)lr.pBits + r * lr.Pitch, data + pos + r * rowBytes, rowBytes);
        tex->UnlockRect(lvl);
        pos += rows * rowBytes;
        w = w > 4 ? w / 2 : 4;
        h = h > 4 ? h / 2 : 4;
    }
    return tex;
}

// At each present (graphics thread): turns the pictures read meanwhile into
// textures, for HD_PUMP_MS at most; the rest wait for the next frame. Until
// then the game's own texture is shown.
static void hd_pump(Xenos *x)
{
    LARGE_INTEGER qf;
    u64 start = h64_prof_now(x->sys), limit;
    size_t n = 0;
    if (!x->hdThread) return;
    QueryPerformanceFrequency(&qf);
    limit = (u64)qf.QuadPart * HD_PUMP_MS / 1000;   // (profClock is the QPC)
    for (;;)
    {
        std::pair<int, u8 *> d;
        u64 t0 = h64_prof_now(x->sys);
        if (t0 - start > limit) break;
        EnterCriticalSection(&x->hdLock);
        if (n >= x->hdDone.size()) { LeaveCriticalSection(&x->hdLock); break; }
        d = x->hdDone[n];
        LeaveCriticalSection(&x->hdLock);
        {
            const H64HdEntry &e = x->hdIndex[d.first];
            int fits = 1;
            while (x->hdBytes + e.bytes > x->hdBudget && (fits = hd_evict(x)) != 0) {}
            if (!fits)
            {
                // Every picture in memory is still in use: this one stays original for now.
                if (!x->hdFull) H64_WARN("[hd] texture budget of %u MB reached: some pictures stay original", x->hdBudget >> 20);
                x->hdFull++;
                x->hdState[d.first] = HD_REFUSED;
                x->hdRefused = 1;
            }
            else if (d.second && (x->hdTex[d.first] = hd_upload(x, d.first, d.second)) != NULL)
            {
                x->hdState[d.first] = HD_READY;
                x->hdBytes += e.bytes;
                x->hdLoads++;
            }
            else
                x->hdState[d.first] = HD_REFUSED;   // unreadable: never asked for again
            free(d.second);
            x->hdInFlight -= e.bytes;
        }
        n++;
        t0 = h64_prof_now(x->sys) - t0;
        x->hdLoadTicks += t0;
        if (t0 > x->hdLoadMax) x->hdLoadMax = t0;
    }
    if (n)
    {
        EnterCriticalSection(&x->hdLock);
        x->hdDone.erase(x->hdDone.begin(), x->hdDone.begin() + n);
        LeaveCriticalSection(&x->hdLock);
    }
}

// hdMap: a picture's index, -1 (none in the pack, for good), or a texture
// that had no key (its load was not tracked: made before the pack was opened
// in the middle of a game, or not a plain load), as -2 - the present it was
// seen at: asked again HD_RETRY_PRESENTS later, as the game may load it again.
#define HD_RETRY_PRESENTS 30u
#define HD_NO_KEY(present) (-2 - (int)((present) & 0x3FFFFFFFu))

// The hi-res picture for tile t's texture (cache key `key`, binding b), or
// NULL: no picture in the pack, or not loaded yet (then it is asked for).
static IDirect3DTexture9 *hd_texture(Xenos *x, u32 t, const TexBinding *b, u64 key)
{
    std::unordered_map<u64, int>::iterator it = x->hdMap.find(key);
    int i;
    if (it == x->hdMap.end() ||
        (it->second <= -2 && ((x->presentCount - (u32)(-2 - it->second)) & 0x3FFFFFFFu) >= HD_RETRY_PRESENTS))
    {
        H64HiresKey k;
        i = -1;
        if (b->ox || b->oy || !h64_rdp_hires_compute(x->sys, t, &k))
        {
            x->hdNoKey++;
            i = HD_NO_KEY(x->presentCount);
        }
        else if (k.width != b->w || k.height != b->h) x->hdSize++;
        else i = hd_find(x, &k);
        if (x->hdMap.size() > 200000) x->hdMap.clear();
        x->hdMap[key] = i;
        if (i >= 0) x->hdHits++;
    }
    else
        i = it->second;
    if (i < 0) return NULL;
    x->hdUse[i] = x->presentCount;
    if (x->hdState[i] == HD_READY) return x->hdTex[i];
    if (x->hdState[i] == HD_NONE && x->hdInFlight + x->hdIndex[i].bytes <= HD_IN_FLIGHT_MAX)
    {
        x->hdState[i] = HD_QUEUED;
        x->hdInFlight += x->hdIndex[i].bytes;
        EnterCriticalSection(&x->hdLock);
        x->hdReq.push_back(i);
        LeaveCriticalSection(&x->hdLock);
        SetEvent(x->hdWake);
    }
    return NULL;
}

static IDirect3DTexture9 *get_texture(Xenos *x, u32 tileIndex, TexBinding *b)
{
    u32 t = tileIndex & 7, rf = x->st->rasterFlags & (RS_TLUT | RS_TLUT_TYPE);
    IDirect3DTexture9 *tex;
    u64 key;
    x->hdBound = 0;
    if (x->bgTex && t == 0) { *b = x->bgBind; return x->bgTex; }   // bg_whole's picture
    if (x->win.active && x->win.tile == t) return lookup_texture(x, t, b);   // (lookup_texture marks the chunk)
    if (x->memo[t].gen == x->tmemGen && x->memo[t].rasterFlags == rf && x->memo[t].tex)
    {
        *b = x->memo[t].b;
        if (x->memo[t].chunk >= 0) x->chunkUse[x->memo[t].chunk] = x->presentCount;
        tex = x->memo[t].tex;
        key = x->memo[t].key;
    }
    else
    {
        x->memo[t].tex = lookup_texture(x, t, b);
        x->memo[t].chunk = x->lookupChunk;
        x->memo[t].b = *b;
        x->memo[t].gen = x->tmemGen;
        x->memo[t].rasterFlags = rf;
        x->memo[t].key = x->lastTexKey;
        tex = x->memo[t].tex;
        key = x->lastTexKey;
    }
    if (x->hdFile && x->hdOn && tex && tex != x->dummy)
    {
        IDirect3DTexture9 *hd = hd_texture(x, t, b, key);
        if (hd) { x->hdBound = 1; return hd; }
    }
    return tex;
}

// Whether the GPU is done with every frame that used chunk c (no wait needed).
static int chunk_idle(Xenos *x, u32 c)
{
    u32 last = x->chunkUse[c];
    if (x->arenaKeys[c].empty() || last == 0xFFFFFFFFu) return 1;
    if (last == x->presentCount) return 0;   // the frame being drawn
    if (x->presentCount - last <= 7)
        return (x->presentFenceSet & (1u << (last & 7))) && !x->dev->IsFencePending(x->presentFence[last & 7]);
    return (x->presentFenceSet & (1u << ((x->presentCount + 1) & 7))) &&
           !x->dev->IsFencePending(x->presentFence[(x->presentCount + 1) & 7]);
}

// Makes room for `size` bytes at arenaHead (moving to the next chunk when it
// does not fit), evicting what an earlier lap left in a chunk entered.
static int arena_alloc(Xenos *x, u32 size, u32 *offset)
{
    u32 c;
    if (!x->arena || size > ARENA_CHUNK) return 0;
    if (x->arenaHead / ARENA_CHUNK != (x->arenaHead + size - 1) / ARENA_CHUNK || x->arenaHead % ARENA_CHUNK == 0)
    {
        u32 next = x->arenaHead % ARENA_CHUNK == 0 ? x->arenaHead : (x->arenaHead / ARENA_CHUNK + 1) * ARENA_CHUNK;
        if (next >= ARENA_BYTES) next = 0;
        c = next / ARENA_CHUNK;
        // A chunk the GPU may still read (textures of the frame being drawn or
        // of frames still queued) is skipped for the next one it is done with:
        // waiting for it drained the queued frames, up to ~45 ms (Mario
        // Tennis at the start of each point). Its textures stay cached.
        if (!chunk_idle(x, c))
        {
            u32 i;
            for (i = 1; i < ARENA_CHUNKS; i++)
                if (chunk_idle(x, (c + i) % ARENA_CHUNKS)) { c = (c + i) % ARENA_CHUNKS; x->stats.arenaSkips += i; break; }
        }
        next = c * ARENA_CHUNK;
        x->arenaHead = next;
        if (!x->arenaKeys[c].empty())
        {
            // The GPU may still read this chunk's textures: unbind, wait for
            // everything issued so far, then drop them.
            u32 k, last = x->chunkUse[c];
            x->dev->SetTexture(0, x->dummy);
            x->dev->SetTexture(1, x->dummy);
            // Only the frame that used the chunk last must be done: it is
            // almost always several presents old and its fence passed already.
            // Waiting for everything issued drained the GPU at each re-entry
            // (Mario Tennis's replays: ~18 a second, ~8 ms a frame).
            u64 w0 = h64_prof_now(x->sys), dw;
            if (last == 0xFFFFFFFFu)
                ;
            else if (last == x->presentCount || !(x->presentFenceSet & (1u << (last & 7))))
                x->dev->BlockOnFence(x->dev->InsertFence());   // the frame being drawn
            else if (x->presentCount - last <= 7)
                x->dev->BlockOnFence(x->presentFence[last & 7]);
            else if (x->presentFenceSet & (1u << ((x->presentCount + 1) & 7)))
                x->dev->BlockOnFence(x->presentFence[(x->presentCount + 1) & 7]);   // the oldest fence kept, after that frame
            else
                x->dev->BlockOnFence(x->dev->InsertFence());
            dw = h64_prof_now(x->sys) - w0;
            x->stats.tArenaWait += dw;
            if (dw > x->stats.maxArenaWait) x->stats.maxArenaWait = dw;
            x->chunkUse[c] = 0xFFFFFFFFu;
            for (k = 0; k < x->arenaKeys[c].size(); k++)
            {
                std::map<u64, TexEntry>::iterator it = x->textures.find(x->arenaKeys[c][k]);
                if (it != x->textures.end() && it->second.chunk == (int)c) x->textures.erase(it);
            }
            for (k = 0; k < x->arenaHeaders[c].size(); k++) delete x->arenaHeaders[c][k];
            x->arenaKeys[c].clear();
            x->arenaHeaders[c].clear();
            x->dev->InvalidateGpuCache(x->arena + (size_t)c * ARENA_CHUNK, ARENA_CHUNK, 0);
            x->tmemGen++;      // memos may point at the dropped textures
            x->retires++;      // both units now hold the dummy: rebind (setup_combined)
            x->stats.arenaEvictions++;
        }
    }
    *offset = x->arenaHead;
    x->arenaHead += (size + 4095) & ~4095u;
    return 1;
}

static void resolve_loads(Xenos *x);

// Uploads x->decodeBuf (w x h ARGB texels) as a texture for cache key `key`:
// into the arena when it fits, else a pooled or new texture. 0: failed.
static int upload_decoded(Xenos *x, u64 key, u32 w, u32 h, TexEntry *e)
{
    u32 y;
    D3DLOCKED_RECT lr;
    {
        // Linear textures: rows 256-byte aligned, data 4 KB aligned.
        u32 pitch = (w * 4 + 255) & ~255u, offset;
        if (!(x->sys->options.gfxBigTexPool && pitch * h > ARENA_CHUNK / 2) && arena_alloc(x, pitch * h, &offset))
        {
            u64 c0 = h64_prof_now(x->sys);
            IDirect3DTexture9 *t9 = new D3DTexture;
            u8 *dst = x->arena + offset;
            XGSetTextureHeader(w, h, 1, 0, D3DFMT_LIN_A8R8G8B8, (D3DPOOL)0, 0, XGHEADER_CONTIGUOUS_MIP_OFFSET, pitch, t9, NULL, NULL);
            XGOffsetResourceAddress(t9, dst);
            for (y = 0; y < h; y++) memcpy(dst + y * pitch, &x->decodeBuf[y * w], w * 4);
            __sync();   // out of the write-combining buffers before the GPU reads it
            e->tex = t9;
            e->chunk = (int)(offset / ARENA_CHUNK);
            x->arenaKeys[e->chunk].push_back(key);
            x->arenaHeaders[e->chunk].push_back(t9);
            x->stats.arenaTextures++;
            x->stats.tCreate += h64_prof_now(x->sys) - c0;
        }
    }
    if (!e->tex)
    {
        std::map<u32, std::vector<IDirect3DTexture9 *> >::iterator pit = x->pool.find((w << 16) | h);
        if (pit != x->pool.end() && !pit->second.empty())
        {
            e->tex = pit->second.back();
            pit->second.pop_back();
            x->poolBytes -= w * h * 4;
        }
        else
        {
            u64 c0 = h64_prof_now(x->sys);
            if (FAILED(x->dev->CreateTexture(w, h, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &e->tex, NULL)) || !e->tex)
                return 0;
            x->stats.textureCreates++;
            x->stats.tCreate += h64_prof_now(x->sys) - c0;
        }
        {
            u64 l0 = h64_prof_now(x->sys);
            if (SUCCEEDED(e->tex->LockRect(0, &lr, NULL, 0)))
            {
                for (y = 0; y < h; y++)
                    memcpy((u8 *)lr.pBits + y * lr.Pitch, &x->decodeBuf[y * w], w * 4);
                e->tex->UnlockRect(0);
            }
            x->stats.tLock += h64_prof_now(x->sys) - l0;
        }
        x->textureBytes += w * h * 4;
    }
    return 1;
}

static IDirect3DTexture9 *lookup_texture(Xenos *x, u32 tileIndex, TexBinding *b)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *t = &st->tiles[tileIndex & 7];
    int tlut = (st->rasterFlags & RS_TLUT) != 0, tlutType = (st->rasterFlags & RS_TLUT_TYPE) != 0;
    u64 key = 0xCBF29CE484222325ull;
    u32 rowBytes, rows, i, y;
    std::map<u64, TexEntry>::iterator it;
    TexEntry e;
    tile_layout(t, b, (st->rasterFlags & RS_COPY) != 0, x->sys->options.gfxMaskToTile, (st->rasterFlags & RS_TLUT) != 0);
    if (x->win.active && x->win.tile == (tileIndex & 7))
    {
        // Per axis, decode only the texels sampled, when that is at most half
        // the texture. A clamped axis keeps the clamp (window inside [0, w)); a
        // wrapped or mirrored one is decoded through its mask over any range
        // (OoT's backgrounds: 1024x1024 mirrored tiles sampled by narrow strips)
        // and the window is then clamped.
        // A clamped axis without a mask spans the whole tile here, also past
        // what TMEM holds (tile_layout cuts the full decode there): its texels
        // read TMEM again from the start, as the RDP does. Knife Edge's font
        // (64x160 I4 tiles, 32-byte rows) showed glyphs below row 128 as bars
        // of the last row.
        s32 lo = x->win.s0, hi = x->win.s1;
        s32 fullS = b->clampS && !t->maskS ? (s32)tile_extent(t->slo, t->shi) : (s32)b->w;
        s32 fullT = b->clampT && !t->maskT ? (s32)tile_extent(t->tlo, t->thi) : (s32)b->h;
        if (b->clampS) { if (lo < 0) lo = 0; if (hi > fullS - 1) hi = fullS - 1; }
        if (lo <= hi && (u32)(hi - lo + 1) * 2 <= (u32)fullS)
        {
            b->ox = lo; b->w = (u32)(hi - lo + 1);
            b->clampS = 1; b->mirrorS = b->wrapS = 0;
        }
        lo = x->win.t0; hi = x->win.t1;
        if (b->clampT) { if (lo < 0) lo = 0; if (hi > fullT - 1) hi = fullT - 1; }
        if (lo <= hi && (u32)(hi - lo + 1) * 2 <= (u32)fullT)
        {
            b->oy = lo; b->h = (u32)(hi - lo + 1);
            b->clampT = 1; b->mirrorT = b->wrapT = 0;
        }
    }
    // Key: what the decode depends on (not the tile's position: the same texels
    // loaded for another place would be decoded again; GoldenEye's intro made
    // ~300 small new textures a frame), the TMEM rows it covers and the palette.
    {
        u32 k[5];
        k[0] = t->offset;
        k[1] = t->stride;
        k[2] = (u32)t->fmt | (u32)t->size << 8 | (u32)t->palette << 16;
        k[3] = (u32)t->maskS | (u32)t->maskT << 8 | (u32)t->flags << 16;
        k[4] = 0;
        if (t->fmt == 1 && t->size == 2)
            k[4] = 0x80000000u | (st->rasterFlags & RS_BILERP0 ? 1u : 0u) |
                   ((u32)(st->convert[0] & 0x3FF) << 1) ^ ((u32)(st->convert[1] & 0x3FF) << 11) ^ ((u32)(st->convert[2] & 0x3FF) << 21) ^
                   ((u32)(st->convert[3] & 0x3FF) << 7);
        key = fnv64(key, (const u8 *)k, sizeof(k));
    }
    key = fnv64(key, (const u8 *)&b->w, sizeof(b->w));
    key = fnv64(key, (const u8 *)&b->h, sizeof(b->h));
    key = fnv64(key, (const u8 *)&b->ox, sizeof(b->ox));
    key = fnv64(key, (const u8 *)&b->oy, sizeof(b->oy));
    i = (u32)(tlut | tlutType << 1);
    key = fnv64(key, (const u8 *)&i, sizeof(i));
    rowBytes = t->stride ? t->stride : 8;
    {
        // The TMEM rows the decode reads: [oy, oy + h] (+1: bilinear), or with
        // a T mask the masked rows from 0. Hashing all of TMEM for every
        // windowed rectangle cost GoldenEye ~30 ms per frame.
        u32 firstRow = 0;
        u64 h0 = h64_prof_now(x->sys);
        // A clamped axis never samples row h: hashing it made the key change
        // with whatever an earlier load left there (Quake II's paused frame,
        // 80 strips of 320x3: every strip decoded again every frame).
        if (t->maskT && b->h >= (1u << t->maskT)) rows = 1u << t->maskT;
        else if (t->maskT) rows = b->h + 1;   // gfxMaskToTile: the tile's rows (+1: bilinear)
        else { firstRow = b->oy; rows = b->h + (b->clampT ? 0 : 1); }
        // With a TLUT the texels are read from the low 2 KB only (addresses
        // masked with 0x7FF, h64_rdp_fetch_texel): Top Gear Rally's tail lights
        // use a 16-bit tile at 0x800 that reads the CI texture at 0. Hashing
        // 0x800.. (the palette) kept the first decode, transparent black.
        u32 span = tlut ? 2048 : 4096;
        if (rowBytes * rows > span) { rows = span / rowBytes; firstRow = 0; }
        {
            // The rows are contiguous in TMEM (wrapping at 4 KB, 2 KB with a TLUT): one or two ranges.
            u32 off = (t->offset + firstRow * rowBytes) & (span - 1), n = rows * rowBytes, first = n;
            if (off + first > span) first = span - off;
            key = mem_hash(key, st->tmem + off, first);
            if (first < n) key = mem_hash(key, st->tmem, n - first);
            if (t->size == 3 && t->fmt == 0)
            {
                // 32-bit textures: the other half of each texel is 2 KB further.
                for (y = firstRow; y < firstRow + rows; y++)
                {
                    u32 o = (t->offset + y * rowBytes) & 0xFFF, m = rowBytes;
                    if (o + m > 4096) m = 4096 - o;
                    key = mem_hash(key, st->tmem + ((o | 0x800) & 0xFFF), m);
                }
            }
        }
        x->stats.tHash += h64_prof_now(x->sys) - h0;
    }
    if (tlut)
    {
        // Only the palette the texture can use: 16 entries (4-bit, palette
        // number from the tile) or 256; each entry is written 4 times (8 bytes).
        if (t->size == 0) key = mem_hash(key, st->tmem + 0x800 + ((t->palette & 15) << 7), 128);
        else key = mem_hash(key, st->tmem + 0x800, 0x800);
    }
    it = x->textures.find(key);
    x->lastTexKey = key;
    x->lookupChunk = -1;
    if (it != x->textures.end() && x->debug != 12)   // xenosdebug=12: every texture decoded again (diagnosis)
    {
        x->lookupChunk = it->second.chunk;
        if (it->second.chunk >= 0) x->chunkUse[it->second.chunk] = x->presentCount;
        return it->second.tex;
    }
    if (it != x->textures.end()) x->textures.erase(it);
    if (x->debug == 8 && x->presentCount >= x->debugFrom && x->presentCount < x->debugFrom + 2)
    {
        // xenosdebug=8: every texture decoded during two frames (cache misses).
        u32 th = 0, k;
        for (k = 0; k < 4096; k += 4) th = th * 31 + h64_load_be32(st->tmem + k);
        H64_INFO("[xtex] miss at present %u: tile %u fmt %u size %u tlut %d/%d pal %u off %03X stride %u mask %u/%u flags %X "
                 "%ux%u at %d,%d win %d | last image %06X | key %08X%08X tmem %08X", x->presentCount, tileIndex & 7, t->fmt, t->size,
                 tlut, tlutType, t->palette, t->offset, t->stride, t->maskS, t->maskT, t->flags, b->w, b->h, b->ox, b->oy,
                 x->win.active && x->win.tile == (tileIndex & 7), st->texAddr, (u32)(key >> 32), (u32)key, th);
    }

    if (x->textures.size() >= MAX_TEXTURES || x->textureBytes + b->w * b->h * 4 > MAX_TEXTURE_BYTES)
    {
        retire_all_textures(x);
        x->stats.retires++;
    }
    u64 d0 = h64_prof_now(x->sys);
    e.tex = NULL;
    e.w = b->w;
    e.h = b->h;
    e.chunk = -1;
    {
        // Decode into a cached buffer first: texture memory is write-combined.
        u32 count = b->w * b->h, xx, pal[256];
        int ciRows = tlut && t->size <= 1 && !t->maskS;
        u64 f0 = h64_prof_now(x->sys);
        if (x->decodeBuf.size() < count) x->decodeBuf.resize(count);
        if (ciRows) h64_rdp_tlut_argb(st, tlutType, pal);
        for (y = 0; y < b->h; y++)
        {
            s32 ty = mask_coord(t->maskT, (t->flags & TILE_MIRROR_T) != 0, (s32)y + b->oy);
            if (ciRows && h64_rdp_fetch_row_ci(st, t, (u32)b->ox, (u32)ty, b->w, pal, &x->decodeBuf[y * b->w])) continue;
            if (h64_rdp_fetch_row_argb(st, t, (u32)b->ox, (u32)ty, b->w, tlut, &x->decodeBuf[y * b->w])) continue;
            if (t->fmt == 1 && t->size == 2 && !tlut)
            {
                // YUV: converted to RGB as the texture filter does without
                // bilinear filtering (SETCONVERT K0..K3; the combiner applies
                // K4/K5). Raw u/v/y showed Vigilante 8's menu green and pink.
                // With the filter on, the RDP blends first: same conversion.
                for (xx = 0; xx < b->w; xx++)
                {
                    H64RdpTexel yuv, rgb;
                    s32 sx = mask_coord(t->maskS, (t->flags & TILE_MIRROR_S) != 0, (s32)xx + b->ox), c[3], i;
                    h64_rdp_fetch_yuv(st, t, (u32)sx, (u32)ty, &yuv);
                    yuv.c[0] &= 0x1FF; yuv.c[1] &= 0x1FF;   // 9-bit as the filter passes them
                    h64_rdp_texture_convert(&yuv, st->convert, &rgb);
                    for (i = 0; i < 3; i++) c[i] = rgb.c[i] < 0 ? 0 : rgb.c[i] > 255 ? 255 : rgb.c[i];
                    x->decodeBuf[y * b->w + xx] = 0xFF000000u | ((u32)c[0] << 16) | ((u32)c[1] << 8) | (u32)c[2];
                }
                continue;
            }
            for (xx = 0; xx < b->w; xx++)
            {
                H64RdpTexel tx;
                s32 sx = mask_coord(t->maskS, (t->flags & TILE_MIRROR_S) != 0, (s32)xx + b->ox);
                h64_rdp_fetch_texel(st, t, (u32)sx, (u32)ty, tlut, tlutType, &tx);
                if (t->fmt == 2 && !tlut) tx.c[3] = tx.c[0];   // CI without TLUT: index as intensity
                x->decodeBuf[y * b->w + xx] = ((u32)(tx.c[3] & 0xFF) << 24) | ((u32)(tx.c[0] & 0xFF) << 16) |
                                             ((u32)(tx.c[1] & 0xFF) << 8) | (u32)(tx.c[2] & 0xFF);
            }
        }
        x->stats.tFill += h64_prof_now(x->sys) - f0;
        if ((x->debug == 17 || (x->debug == 19 && t->fmt == 2 && t->size == 1)) && x->debugLines < 60)
        {
            // xenosdebug=19: the same for 8-bit CI textures only.
            // xenosdebug=17: the first texels of each texture decoded (diagnosis).
            x->debugLines++;
            H64_INFO("[xtex] decoded tile %u fmt %u size %u tlut %d %ux%u at %d,%d: %08X %08X %08X %08X | mid %08X", tileIndex & 7, t->fmt,
                     t->size, tlut, b->w, b->h, b->ox, b->oy, x->decodeBuf[0], x->decodeBuf[1 % count], x->decodeBuf[2 % count],
                     x->decodeBuf[3 % count], x->decodeBuf[count / 2]);
        }
    }
    if (!upload_decoded(x, key, b->w, b->h, &e)) return x->dummy;
    x->textures[key] = e;
    x->lookupChunk = e.chunk;
    if (e.chunk >= 0) x->chunkUse[e.chunk] = x->presentCount;
    x->stats.tDecode += h64_prof_now(x->sys) - d0;
    x->stats.textureUploads++;
    x->stats.texelsDecoded += b->w * b->h;
    if (b->w * b->h >= 65536) x->stats.bigCount++;
    if (b->w * b->h > x->stats.bigW * x->stats.bigH)
    {
        x->stats.bigW = b->w; x->stats.bigH = b->h;
        x->stats.bigFmt = t->fmt; x->stats.bigSize = t->size; x->stats.bigStride = t->stride;
        x->stats.bigMaskS = t->maskS; x->stats.bigMaskT = t->maskT; x->stats.bigFlags = t->flags;
        x->stats.bigRect = x->win.active;
    }
    return e.tex;
}

// Texture LOD: tiles tile .. tile + n - 1 (n = levels, + 1 with detail: the
// detail tile first) decoded side by side into one atlas texture (MipEntry),
// each with its own coordinate transform, size and addressing, so any chain
// the RDP can sample is sampled the same way. Returns NULL (the caller keeps
// the per-tile path) for windows, YUV or an atlas over 4096 texels.
// *b: the base tile's layout; *n: the entries.
static float tile_scale(u32 shift)
{
    // Tile coordinate per unit before the shift: shift 1..10 divides, 11..15 multiplies by 2^(16 - shift).
    return shift == 0 ? 1.0f : shift <= 10 ? 1.0f / (float)(1 << shift) : (float)(1 << (16 - shift));
}

static IDirect3DTexture9 *get_mip_texture(Xenos *x, u32 tile, u32 levels, int detail, TexBinding *b, u32 *n)
{
    const H64RdpState *st = x->st;
    int tlut = (st->rasterFlags & RS_TLUT) != 0, tlutType = (st->rasterFlags & RS_TLUT_TYPE) != 0;
    u32 rf = (st->rasterFlags & (RS_TLUT | RS_TLUT_TYPE)) | (detail ? 0x80000000u : 0u), i, lv, count;
    const H64RdpTile *t0 = &st->tiles[tile & 7];
    TexBinding lb[8];
    u64 key = 0x84222325CBF29CE4ull;
    std::map<u64, MipEntry>::iterator it;
    IDirect3DTexture9 *tex = NULL;
    count = levels + (detail ? 1 : 0);
    if (count > 8) count = 8;
    if (count < 2) return NULL;
    if (x->mipMemo.gen == x->tmemGen && x->mipMemo.tile == (tile & 7) && x->mipMemo.levels == count && x->mipMemo.rf == rf)
    {
        if (!x->mipMemo.tex) return NULL;
        *b = x->mipMemo.b;
        *n = x->mipMemo.n;
        return x->mipMemo.tex;
    }
    x->mipMemo.gen = x->tmemGen;
    x->mipMemo.tile = tile & 7;
    x->mipMemo.levels = count;
    x->mipMemo.rf = rf;
    x->mipMemo.tex = NULL;
    for (lv = 0; lv < count; lv++)
    {
        const H64RdpTile *t = &st->tiles[(tile + lv) & 7];
        tile_layout(t, &lb[lv], 0, x->sys->options.gfxMaskToTile, tlut);
        if (lb[lv].ox || lb[lv].oy || t->fmt == 1 || lb[lv].w > 1024 || lb[lv].h > 1024)
        {
            if (x->mipRejectLogs < 8)
            {
                x->mipRejectLogs++;
                H64_INFO("[xenos] mip chain not used: tile %u entry %u of %u: fmt %u %ux%u window %d,%d", tile & 7, lv, count,
                         t->fmt, lb[lv].w, lb[lv].h, lb[lv].ox, lb[lv].oy);
            }
            return NULL;
        }
    }
    // Key: every entry's descriptor, the palette and detail modes and TMEM (4 KB:
    // the memo above keeps it to once per TMEM change).
    for (lv = 0; lv < count; lv++)
    {
        const H64RdpTile *t = &st->tiles[(tile + lv) & 7];
        u32 k[6];
        k[0] = t->offset | t->stride << 16;
        k[1] = (u32)t->fmt | (u32)t->size << 8 | (u32)t->palette << 16;
        k[2] = (u32)t->maskS | (u32)t->maskT << 8 | (u32)t->flags << 16;
        k[3] = lb[lv].w | lb[lv].h << 16;
        k[4] = t->slo | t->tlo << 16;
        k[5] = (u32)t->shiftS | (u32)t->shiftT << 8;
        key = fnv64(key, (const u8 *)k, sizeof(k));
    }
    key = fnv64(key, (const u8 *)&rf, sizeof(rf));
    {
        // Only the TMEM rows the entries decode (+ the palette): all 4 KB at
        // every TMEM change cost DK64 ~2 ms a frame (it loads textures all the time).
        u32 span = tlut ? 2048 : 4096;
        for (lv = 0; lv < count; lv++)
        {
            const H64RdpTile *t = &st->tiles[(tile + lv) & 7];
            u32 rowBytes = t->stride ? t->stride : 8;
            u32 rows = t->maskT && lb[lv].h >= (1u << t->maskT) ? (1u << t->maskT) : lb[lv].h;
            u32 nb = rows * rowBytes, off = t->offset & (span - 1), first;
            if (nb > span) nb = span;
            first = off + nb > span ? span - off : nb;
            key = mem_hash(key, st->tmem + off, first);
            if (first < nb) key = mem_hash(key, st->tmem, nb - first);
            if (t->size == 3 && t->fmt == 0)
                key = mem_hash(key, st->tmem + ((off | 0x800) & 0xFFF), first > 2048 ? 2048 : first);   // 32-bit: the other halves
        }
        if (tlut) key = mem_hash(key, st->tmem + 0x800, t0->size == 0 ? 2048 : 2048);
    }
    it = x->mips.find(key);
    if (it != x->mips.end() && x->debug != 12)
        x->mipMemo.e = it->second;
    else
    {
        MipEntry e;
        u32 aw = 0, ah = 0, y, xx;
        float fs0 = tile_scale(t0->shiftS), ft0 = tile_scale(t0->shiftT);
        u64 d0 = h64_prof_now(x->sys);
        D3DLOCKED_RECT lr;
        if (x->mips.size() >= 256 || x->mipBytes > 16u << 20) retire_all_textures(x);
        memset(&e, 0, sizeof(e));
        for (lv = 0; lv < count; lv++)
        {
            const H64RdpTile *t = &st->tiles[(tile + lv) & 7];
            float as = tile_scale(t->shiftS) / fs0, at = tile_scale(t->shiftT) / ft0;
            e.ea[lv * 4] = (float)aw;
            e.ea[lv * 4 + 1] = (float)lb[lv].w;
            e.ea[lv * 4 + 2] = (float)lb[lv].h;
            e.ea[lv * 4 + 3] = (float)((lb[lv].clampS ? 1 : lb[lv].mirrorS ? 2 : 0) + 4 * (lb[lv].clampT ? 1 : lb[lv].mirrorT ? 2 : 0));
            e.eb[lv * 4] = as;
            e.eb[lv * 4 + 1] = at;
            e.eb[lv * 4 + 2] = (float)t0->slo / 4.0f * as - (float)t->slo / 4.0f;
            e.eb[lv * 4 + 3] = (float)t0->tlo / 4.0f * at - (float)t->tlo / 4.0f;
            aw += lb[lv].w;
            if (lb[lv].h > ah) ah = lb[lv].h;
        }
        for (; lv < 8; lv++)
            for (i = 0; i < 4; i++)
            {
                e.ea[lv * 4 + i] = e.ea[(count - 1) * 4 + i];
                e.eb[lv * 4 + i] = e.eb[(count - 1) * 4 + i];
            }
        e.raw[0] = 1.0f / fs0;
        e.raw[1] = 1.0f / ft0;
        if (aw > 4096 || ah > 4096) return NULL;
        if (FAILED(x->dev->CreateTexture(aw, ah, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &tex, NULL)) || !tex)
        {
            if (!x->mipWarned) { x->mipWarned = 1; H64_WARN("[xenos] mip chain atlas %ux%u: CreateTexture failed", aw, ah); }
            return NULL;
        }
        if (x->decodeBuf.size() < aw * ah) x->decodeBuf.resize(aw * ah);
        memset(&x->decodeBuf[0], 0, aw * ah * 4);
        for (lv = 0; lv < count; lv++)
        {
            const H64RdpTile *t = &st->tiles[(tile + lv) & 7];
            u32 w = lb[lv].w, h = lb[lv].h, ox = (u32)e.ea[lv * 4];
            for (y = 0; y < h; y++)
            {
                u32 *row = &x->decodeBuf[y * aw + ox];
                s32 ty = mask_coord(t->maskT, (t->flags & TILE_MIRROR_T) != 0, (s32)y);
                if (h64_rdp_fetch_row_argb(st, t, 0, (u32)ty, w, tlut, row)) continue;
                for (xx = 0; xx < w; xx++)
                {
                    H64RdpTexel tx;
                    s32 sx = mask_coord(t->maskS, (t->flags & TILE_MIRROR_S) != 0, (s32)xx);
                    h64_rdp_fetch_texel(st, t, (u32)sx, (u32)ty, tlut, tlutType, &tx);
                    if (t->fmt == 2 && !tlut) tx.c[3] = tx.c[0];
                    row[xx] = ((u32)(tx.c[3] & 0xFF) << 24) | ((u32)(tx.c[0] & 0xFF) << 16) |
                              ((u32)(tx.c[1] & 0xFF) << 8) | (u32)(tx.c[2] & 0xFF);
                }
            }
        }
        if (SUCCEEDED(tex->LockRect(0, &lr, NULL, 0)))
        {
            for (y = 0; y < ah; y++) memcpy((u8 *)lr.pBits + y * lr.Pitch, &x->decodeBuf[y * aw], aw * 4);
            tex->UnlockRect(0);
        }
        e.tex = tex;
        e.bytes = aw * ah * 4;
        e.aw = aw;
        e.ah = ah;
        if (!x->mips.size())
            H64_INFO("[xenos] mip chain: %u entries from tile %u%s, atlas %ux%u", count, tile & 7, detail ? " (detail)" : "", aw, ah);
        x->mips[key] = e;
        x->mipMemo.e = e;
        x->mipBytes += e.bytes;
        x->stats.tDecode += h64_prof_now(x->sys) - d0;
        x->stats.textureUploads++;
    }
    *b = lb[0];
    *n = count;
    x->mipMemo.tex = x->mipMemo.e.tex;
    x->mipMemo.b = lb[0];
    x->mipMemo.n = count;
    return x->mipMemo.tex;
}

// The tile texel 1 is sampled from: tile + 1, or with texture LOD on
// (profile gfxLodTile) texel 0's tile, as the RDP does when the texture is
// magnified (h64_rdp_compute_lod); per-pixel LOD is not emulated here.
static u32 tile1_of(const Xenos *x, u32 tile)
{
    u32 f = x->st->rasterFlags;
    if (x->sys->options.gfxLodTile && (f & RS_TEX_LOD) && !(f & (RS_DETAIL_LOD | RS_SHARPEN_LOD))) return tile & 7;
    return (tile + 1) & 7;
}

static void bind_texture(Xenos *x, u32 stage, u32 tile, TexBinding *b)
{
    u64 t0 = h64_prof_now(x->sys);
    IDirect3DTexture9 *tex;
    if (stage == 0 && x->fbTex)
    {
        // A frame the GPU drew, sampled directly (fb_rect_source).
        memset(b, 0, sizeof(*b));
        b->w = (u32)x->fbTexels[0];
        b->h = (u32)x->fbTexels[1];
        b->clampS = b->clampT = 1;
        tex = x->fbTex;
    }
    else
        tex = get_texture(x, tile, b);
    x->stats.tTexture += h64_prof_now(x->sys) - t0;
    // YUV pictures are tiled in small blocks: filtered across their edges
    // they showed a green grid (Vigilante 8's menus); point sampled.
    DWORD filter = (x->st->rasterFlags & (RS_SAMPLE_QUAD)) && !(x->st->rasterFlags & RS_COPY) && x->texFilter == 1 &&
                   x->st->tiles[tile & 7].fmt != 1 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
    float sz[4];
    sz[0] = (float)(b->w ? b->w : 1);
    sz[1] = (float)(b->h ? b->h : 1);
    sz[2] = 1.0f / sz[0];
    sz[3] = 1.0f / sz[1];
    if (stage == 0 && x->fbTex)
    {
        sz[0] = x->fbTexels[0];
        sz[1] = x->fbTexels[1];
        sz[2] = 1.0f / sz[0];
        sz[3] = 1.0f / sz[1];
    }
    x->dev->SetPixelShaderConstantF(8 + stage, sz, 1);   // tsize0/tsize1 (3-point filter)
    x->dev->SetTexture(stage, tex ? tex : x->dummy);
    x->dev->SetSamplerState(stage, D3DSAMP_ADDRESSU, b->clampS ? D3DTADDRESS_CLAMP : b->mirrorS ? D3DTADDRESS_MIRROR : D3DTADDRESS_WRAP);
    x->dev->SetSamplerState(stage, D3DSAMP_ADDRESSV, b->clampT ? D3DTADDRESS_CLAMP : b->mirrorT ? D3DTADDRESS_MIRROR : D3DTADDRESS_WRAP);
    if (x->hdBound && tex)
    {
        // A hi-res picture: smoothed, with its mip levels (several of its
        // texels fall on one screen pixel where the original's did not).
        x->dev->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        x->dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        x->dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
        return;
    }
    x->dev->SetSamplerState(stage, D3DSAMP_MINFILTER, filter);
    x->dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, filter);
    x->dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
}

// Texture coordinate (s10.5 units) to normalised coordinates of the decoded tile.
static float tex_coord(float s, u32 shift, s32 lo, u32 size)
{
    float v = s / 32.0f;
    if (shift > 10) v *= (float)(1 << (16 - shift));
    else if (shift) v /= (float)(1 << shift);
    v -= (float)lo / 4.0f;
    return (v + 0.5f) / (float)size;
}

// tex_coord(s, shift, lo, size) = s * A + B. pointFloor: the RDP point-samples
// texel floor(s) (ParaLLEl: s >> 5) where the GPU takes floor(u * size): no
// half texel then (it made floor(s + 0.5): every texel edge of a point-sampled
// triangle half a texel off, render test tri_persp_point), only 1/64 texel so
// that an s exactly on a texel edge (s10.5 steps are 1/32) is not lost to rounding.
// Bilinear keeps the half texel: the GPU samples at u * size - 0.5 = s.
static void tc_affine(u32 shift, s32 lo, u32 size, int pointFloor, float *a, float *b)
{
    float scale = shift > 10 ? (float)(1 << (16 - shift)) : shift ? 1.0f / (float)(1 << shift) : 1.0f;
    float sz = (float)(size ? size : 1);
    *a = scale / 32.0f / sz;
    *b = ((pointFloor ? 1.0f / 64.0f : 0.5f) - (float)lo / 4.0f) / sz;
}

// ---------------------------------------------------------------- framebuffers
// The height of a colour image, guessed from its width (4:3); profile
// gfxTallFrame: the height the game's scissor gave an image of that width
// (Indiana Jones: 400 x 448, shown as its top 300 lines, zoomed in).
static u32 fb_height(const Xenos *x, u32 width)
{
    // gfxTallFrame: a VI line twice the image's width steps two image lines
    // (an interlaced 480-line frame; Star Wars Racer's intro, 320 x 480,
    // showed its top half stretched over the screen).
    // Or an interlaced picture whose VI steps two image lines per line (Y
    // scale 2.0): Duke Nukem: Zero Hour's 320 x 480 frames (guessed 240
    // lines, drawn at that scale: the bottom half fell outside the target).
    if (x->sys->options.gfxTallFrame && width <= 320 &&
        ((x->sys->vi.regs[2] & 0xFFF) == width * 2 || ((x->sys->vi.regs[0] & 0x40) && (x->sys->vi.regs[13] & 0xFFF) >= 0x800 &&
                                                         (x->sys->vi.regs[2] & 0xFFF) == width)))
        return 480;
    if (x->tallH && width == x->tallW) return x->tallH;
    return width <= 320 ? 240 : width * 3 / 4;
}

static void bind_n64_target(Xenos *x)
{
    D3DVIEWPORT9 vp;
    if (x->targetBound) return;
    x->dev->SetRenderTarget(0, x->n64Color);
    x->dev->SetDepthStencilSurface(x->n64Depth);
    // The internal resolution: the frame is drawn in the top-left rtW x rtH of the target.
    vp.X = 0; vp.Y = 0; vp.Width = x->rtW; vp.Height = x->rtH; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    x->dev->SetViewport(&vp);
    x->targetBound = 1;
}

// Draws `tex` (its [0, u1] x [0, v1] part) over the rectangle (x0, y0, w, h)
// of a target of tw x th pixels.
static void draw_textured_ps(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u1, float v1, float x0,
                             float y0, float w, float h, float tw, float th);

static void draw_textured(Xenos *x, IDirect3DTexture9 *tex, float u1, float v1, float x0, float y0, float w, float h,
                          float tw, float th)
{
    draw_textured_ps(x, x->psCopy, tex, u1, v1, x0, y0, w, h, tw, th);
}

static void draw_textured_uv(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u0, float v0, float u1,
                             float v1, float x0, float y0, float w, float h, float tw, float th);

static void draw_textured_ps(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u1, float v1, float x0,
                             float y0, float w, float h, float tw, float th)
{
    draw_textured_uv(x, ps, tex, 0.0f, 0.0f, u1, v1, x0, y0, w, h, tw, th);
}

// Draws the [u0, u1] x [v0, v1] part of `tex` over the rectangle (x0, y0, w, h)
// of a target of tw x th pixels.
static void draw_textured_uv(Xenos *x, IDirect3DPixelShader9 *ps, IDirect3DTexture9 *tex, float u0, float v0, float u1,
                             float v1, float x0, float y0, float w, float h, float tw, float th)
{
    XVtx q[4];
    float c[4];
    int i;
    c[0] = 2.0f / tw; c[1] = -2.0f / th; c[2] = 0; c[3] = 0;
    for (i = 0; i < 4; i++)
    {
        q[i].x = x0 + ((i & 1) ? w : 0.0f);
        q[i].y = y0 + ((i & 2) ? h : 0.0f);
        q[i].z = 0;
        q[i].w = 1;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 1.0f;
        q[i].u0 = (i & 1) ? u1 : u0;
        q[i].v0 = (i & 2) ? v1 : v0;
        q[i].u1 = q[i].v1 = 0;
    }
    x->dev->SetVertexShaderConstantF(0, c, 1);
    x->dev->SetPixelShader(ps ? ps : x->psCopy);
    x->dev->SetTexture(0, tex);
    x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
}

// Anti-flicker (option): the picture just drawn on the back buffer is kept
// (resolved), then the back buffer becomes its average with the previous
// one. Games that draw an effect every other frame (Smash Remix's disc under
// the character being looked at, shadows) looked translucent on a CRT, whose
// glow lasts; on a modern screen they flicker. Before the menus and the FPS.
static void deflicker_pass(Xenos *x)
{
    D3DSURFACE_DESC d;
    IDirect3DTexture9 *cur, *prev;
    XVtx q[4];
    float c[4], bw, bh;
    int i;
    if (!x->deflicker || !x->psMix) return;
    x->backBuffer->GetDesc(&d);
    if (d.Width > RT_WIDTH || d.Height > RT_HEIGHT) return;
    for (i = 0; i < 2; i++)
        if (!x->dfTex[i] && FAILED(x->dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &x->dfTex[i], NULL)))
        {
            x->dfTex[i] = NULL;
            return;
        }
    cur = x->dfTex[x->dfCur];
    prev = x->dfTex[x->dfCur ^ 1];
    x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, cur, NULL, 0, 0, NULL, 0.0f, 0, NULL);
    x->dfCur ^= 1;
    if (!x->dfValid) { x->dfValid = 1; return; }
    bw = (float)d.Width;
    bh = (float)d.Height;
    c[0] = 2.0f / bw; c[1] = -2.0f / bh; c[2] = 0; c[3] = 0;
    for (i = 0; i < 4; i++)
    {
        q[i].x = (i & 1) ? bw : 0.0f;
        q[i].y = (i & 2) ? bh : 0.0f;
        q[i].z = 0;
        q[i].w = 1;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 1.0f;
        q[i].u0 = (i & 1) ? bw / RT_WIDTH : 0.0f;
        q[i].v0 = (i & 2) ? bh / RT_HEIGHT : 0.0f;
        q[i].u1 = q[i].v1 = 0;
    }
    x->dev->SetVertexShaderConstantF(0, c, 1);
    x->dev->SetPixelShader(x->psMix);
    x->dev->SetTexture(0, cur);
    x->dev->SetTexture(1, prev);
    for (i = 0; i < 2; i++)
    {
        x->dev->SetSamplerState(i, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(i, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(i, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        x->dev->SetSamplerState(i, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    }
    x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
    // Both units back to the dummy: never leave one on a texture the next
    // Resolve writes (and the renderer binds its own before drawing).
    x->dev->SetTexture(0, x->dummy);
    x->dev->SetTexture(1, x->dummy);
    x->stateDirty = 1;
}

static void draw_fullscreen(Xenos *x, IDirect3DTexture9 *tex, float u1, float v1)
{
    draw_textured(x, tex, u1, v1, 0, 0, (float)RT_WIDTH, (float)RT_HEIGHT, (float)RT_WIDTH, (float)RT_HEIGHT);
}

// The display pass: the N64 picture on the back buffer, with the options of
// the menu's Graphics page, after what modern emulators offer (RetroArch's
// shader presets, GLideN64, ParaLLEl). One shader per combination, built on
// first use. Constants: c0 = (1/w, 1/h, w, h) of the frame texture; c1 = (u, v
// of the drawn part, N64 pixels across, N64 lines); c2 = (scanlines, 0, 0, 0).
// - Smoothing: FXAA 2 (as s_psSmoothSource).
// - Blur: a 3x3 Gaussian (1-2-1) over N64 pixels, 0.75 (soft) or 1.5
//   (strong) pixels apart: the soft picture of a composite cable.
// - Sharpening: contrast-adaptive, after the idea of AMD FidelityFX CAS (MIT):
//   the 4 neighbours subtracted with a weight that shrinks where the local
//   contrast is already high, so edges do not ring.
// - Screen: 1 scanlines, 5 light scanlines; 2 CRT and 3 curved CRT (without smoothing, blur or
//   sharpening), after Timothy Lottes's CRT
//   shader (public domain): each pixel is lit by the two nearest N64 lines
//   with a Gaussian beam that widens on bright colours, a horizontally soft
//   beam and a glow. No phosphor mask: the 1280x720 picture reaches the TV
//   scaled by the console (x1.5 for 1080p), and any mask finer than a few
//   pixels beat into coloured vertical bands (moire: the user saw them; 1-pixel
//   R/G/B columns and a smooth triad per N64 pixel alike, measured on the
//   console's front buffer), as modern CRT shaders advise at non-integer scales; 3 adds the tube's curvature, a
//   vignette and rounded corners; 4 LCD: dark gaps between the N64 pixels.
// Sampling is kept inside the drawn part (a column of the next frame bled in
// at the right edge).
static IDirect3DPixelShader9 *display_shader(Xenos *x)
{
    // The CRTs sample the picture itself, 6 times per pixel: smoothing,
    // sharpening or blur in each sample ran the Xenos microcode compiler out
    // of registers (20-40 s, then a failure: the console seemed frozen), and
    // the beam and mask would undo them anyway.
    int crt = x->screen == 2 || x->screen == 3;
    int smooth = crt ? 0 : x->smooth, sharpen = crt ? 0 : x->sharpen, blur = crt ? 0 : x->blur;
    int key = (smooth ? 1 : 0) | (sharpen << 1) | (blur << 3) | (x->screen << 5);
    std::map<int, IDirect3DPixelShader9 *>::iterator it = x->psDisplay.find(key);
    char head[160];
    std::string src;
    if (it != x->psDisplay.end()) return it->second;
    sprintf_s(head, sizeof(head), "#define SMOOTH %d\n#define SHARPEN %d\n#define BLUR %d\n#define SCREEN %d\n", smooth ? 1 : 0,
              sharpen, blur, x->screen);
    src = head;
    src +=
        "sampler t0 : register(s0);\n"
        "float4 rcp : register(c0);\n"
        "float4 prm : register(c1);\n"
        "float4 prm2 : register(c2);\n"
        "float4 prm3 : register(c3);\n"
        "float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
        "float3 tap(float2 uv) { return tex2D(t0, clamp(uv, prm3.xy + 0.5 * rcp.xy, prm.xy - 0.5 * rcp.xy)).rgb; }\n"
        "float3 base(float2 uv) {\n"
        "#if SMOOTH\n"
        "  uv = clamp(uv, prm3.xy + 0.5 * rcp.xy, prm.xy - 0.5 * rcp.xy);\n"
        "  float3 rgbM = tex2D(t0, uv).rgb;\n"
        "  float lNW = luma(tap(uv + float2(-0.5, -0.5) * rcp.xy));\n"
        "  float lNE = luma(tap(uv + float2( 0.5, -0.5) * rcp.xy));\n"
        "  float lSW = luma(tap(uv + float2(-0.5,  0.5) * rcp.xy));\n"
        "  float lSE = luma(tap(uv + float2( 0.5,  0.5) * rcp.xy));\n"
        "  float lM = luma(rgbM);\n"
        "  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));\n"
        "  float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));\n"
        "  float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));\n"
        "  float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);\n"
        "  float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);\n"
        "  dir = clamp(dir * rcpMin, -8.0, 8.0) * rcp.xy;\n"
        "  float3 a = 0.5 * (tap(uv + dir * (1.0 / 3.0 - 0.5)) + tap(uv + dir * (2.0 / 3.0 - 0.5)));\n"
        "  float3 b = a * 0.5 + 0.25 * (tap(uv - dir * 0.5) + tap(uv + dir * 0.5));\n"
        "  float lB = luma(b);\n"
        "  return (lB < lMin || lB > lMax) ? a : b;\n"
        "#else\n"
        "  return tap(uv);\n"
        "#endif\n"
        "}\n"
        "float3 picture(float2 uv) {\n"
        "  float3 c = base(uv);\n"
        "#if BLUR\n"
        "  float2 d = (prm.xy - prm3.xy) / prm.zw * (BLUR == 1 ? 0.75 : 1.5);\n"
        "  c = (4.0 * c + 2.0 * (tap(uv + float2(d.x, 0.0)) + tap(uv - float2(d.x, 0.0)) + tap(uv + float2(0.0, d.y)) + tap(uv - float2(0.0, d.y)))\n"
        "       + tap(uv + d) + tap(uv - d) + tap(uv + float2(d.x, -d.y)) + tap(uv + float2(-d.x, d.y))) / 16.0;\n"
        "#elif SHARPEN\n"
        "  float3 n = tap(uv - float2(0.0, rcp.y)), so = tap(uv + float2(0.0, rcp.y));\n"
        "  float3 w = tap(uv - float2(rcp.x, 0.0)), e = tap(uv + float2(rcp.x, 0.0));\n"
        "  float3 mn = min(c, min(min(n, so), min(w, e))), mx = max(c, max(max(n, so), max(w, e)));\n"
        "  float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 0.0001)));\n"
        "  float3 wt = amp * (SHARPEN == 1 ? -0.125 : -0.2);\n"
        "  c = saturate((c + wt * (n + so + w + e)) / (1.0 + 4.0 * wt));\n"
        "#endif\n"
        "  return c;\n"
        "}\n"
        "float4 main(float4 col : COLOR0, float4 tc : TEXCOORD0, float2 vpos : VPOS) : COLOR {\n"
        "  float2 n = (tc.xy - prm3.xy) / (prm.xy - prm3.xy);\n"
        "#if SCREEN == 3\n"
        "  float2 cc = n * 2.0 - 1.0;\n"
        "  cc *= 1.0 + float2(0.045, 0.06) * (cc.yx * cc.yx);\n"
        "  n = cc * 0.5 + 0.5;\n"
        "  float2 edge = saturate((0.5 - abs(n - 0.5)) * float2(80.0, 60.0));\n"
        "  if (edge.x * edge.y <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);\n"
        "#endif\n"
        "  float2 uv = prm3.xy + n * (prm.xy - prm3.xy);\n"
        "#if SCREEN == 2 || SCREEN == 3\n"
        "  float lines = prm2.x;\n"
        "  float y = n.y * lines - 0.5;\n"
        "  float y0 = floor(y), f = y - y0;\n"
        "  float2 px = float2((prm.x - prm3.x) / prm.z * 0.5, 0.0);\n"
        "  float2 uA = float2(uv.x, prm3.y + (y0 + 0.5) / lines * (prm.y - prm3.y));\n"
        "  float2 uB = float2(uv.x, prm3.y + (y0 + 1.5) / lines * (prm.y - prm3.y));\n"
        "  float3 cA = 0.25 * (tap(uA - px) + tap(uA + px)) + 0.5 * tap(uA);\n"
        "  float3 cB = 0.25 * (tap(uB - px) + tap(uB + px)) + 0.5 * tap(uB);\n"
        "  float kA = lerp(18.0, 6.0, luma(cA)), kB = lerp(18.0, 6.0, luma(cB));\n"
        "  float3 c = cA * exp(-f * f * kA) + cB * exp(-(1.0 - f) * (1.0 - f) * kB);\n"
        "  float3 glow = 0.25 * (tap(uv + float2(4.0, 0.0) * rcp.xy) + tap(uv - float2(4.0, 0.0) * rcp.xy) + tap(uv + float2(0.0, 4.0) * rcp.xy) + tap(uv - float2(0.0, 4.0) * rcp.xy));\n"
        "  c = c * 1.3 + glow * 0.12;\n"
        "#if SCREEN == 3\n"
        "  float2 v = n * (1.0 - n);\n"
        "  c *= pow(saturate(v.x * v.y * 24.0), 0.18) * edge.x * edge.y;\n"
        "#endif\n"
        "#elif SCREEN == 1\n"
        "  float3 c = picture(uv);\n"
        "  float d = frac(n.y * prm2.x) - 0.5;\n"
        "  c *= exp(-d * d * lerp(10.0, 4.0, luma(c))) * 1.3;\n"
        "#elif SCREEN == 5\n"
        "  float3 c = picture(uv);\n"
        "  float d = frac(n.y * prm2.x) - 0.5;\n"
        "  c *= lerp(0.78, 1.08, exp(-d * d * 8.0));\n"
        "#elif SCREEN == 4\n"
        "  float3 c = picture(uv);\n"
        "  float2 g = frac(n * prm.zw);\n"
        "  float2 gap = smoothstep(0.0, 0.18, g) * smoothstep(1.0, 0.82, g);\n"
        "  c *= lerp(0.55, 1.08, gap.x * gap.y);\n"
        "#else\n"
        "  float3 c = picture(uv);\n"
        "#endif\n"
        // The VI's gamma (the N64 output brightens dark tones when the game
        // sets VI_CONTROL bit 3: square root, h64_vi_gamma_table) and the
        // Brightness setting, as one power: prm2.y.
        "  return float4(pow(saturate(c), prm2.yyy), 1.0);\n"
        "}\n";
    x->psDisplay[key] = compile_ps(x->dev, src.c_str());
    return x->psDisplay[key];
}

// What the VI shows, as ParaLLEl-RDP's VI decodes its registers (as
// core/vi/h64_vi.cpp): the part of the output (640 x 240 NTSC, 288 PAL; [0, 1]
// fractions, dx/dy) covered by the picture (H_START/H_END, V_START/V_END) and
// the framebuffer area shown there (X/Y_START and X/Y_SCALE, in pixels from
// the origin). Showing the whole colour image instead put DK64's letterboxed
// cutscenes (fewer VI lines, centred by V_START) at the top of the screen.
struct ViGeom { float dx0, dy0, dx1, dy1, sx0, sy0, sx1, sy1; int lines, serrate; };

static int vi_geometry(const u32 *v, ViGeom *g)
{
    s32 vStart = (s32)((v[10] >> 16) & 0x3FF), vEnd = (s32)(v[10] & 0x3FF), vSync = (s32)(v[6] & 0x3FF);
    s32 yStart = (s32)((v[13] >> 16) & 0xFFF), yAdd = (s32)(v[13] & 0xFFF);
    s32 xStart = (s32)((v[12] >> 16) & 0xFFF), xAdd = (s32)(v[12] & 0xFFF);
    int isPal = vSync > 525 + 25;
    s32 vEndMax = isPal ? ((44 + 576) | 1) : ((34 + 480) | 1), vOffset = isPal ? 44 : 34, hOffset = isPal ? 128 : 108;
    s32 vRes, hStart, hEnd, outLines = isPal ? 288 : 240;
    if (vEnd > vEndMax) vEnd = vEndMax;
    if (vStart > vEndMax) vStart = vEndMax;
    vRes = (vEnd - vStart) >> 1;
    vStart = (vStart - vOffset) / 2;
    if (vStart < 0) { yStart -= yAdd * vStart; vStart = 0; }
    if (vRes > outLines - vStart) vRes = outLines - vStart;
    hStart = (s32)((v[9] >> 16) & 0x3FF) - hOffset;
    hEnd = (s32)(v[9] & 0x3FF) - hOffset;
    if (hStart < 0) { xStart -= xAdd * hStart; hStart = 0; }
    if (hEnd > 640) hEnd = 640;
    if (hEnd - hStart <= 0 || hStart >= 640 || vRes <= 0 || !xAdd || !yAdd) return 0;
    g->dx0 = hStart / 640.0f;
    g->dx1 = hEnd / 640.0f;
    g->dy0 = (float)vStart / outLines;
    g->dy1 = (float)(vStart + vRes) / outLines;
    g->sx0 = xStart / 1024.0f;
    g->sx1 = g->sx0 + (float)(hEnd - hStart) * xAdd / 1024.0f;
    g->sy0 = yStart / 1024.0f;
    g->sy1 = g->sy0 + (float)vRes * yAdd / 1024.0f;
    g->lines = vRes;
    g->serrate = (v[0] & 0x40) != 0;
    return 1;
}

// The N64 picture on the back buffer: 4:3 and centred, or the whole width
// (16:9 widescreen, whose 3D was drawn wider, or stretched). `g`: what the VI
// shows (NULL: the whole picture); ox/oy: the origin's offset in the image (N64
// pixels); u/v per N64 pixel and line of `tex`; `width`: N64 pixels across.
// Where the picture goes on the back buffer and which part of the texture it
// shows (draw_display's geometry). Returns the lines shown.
struct DisplayQuad { float bw, bh, u0, v0, u1, v1, px0, py0, pw, ph; };
static u32 display_quad(Xenos *x, const ViGeom *g, float ox, float oy, float uPer, float vPer, u32 width, u32 lines, DisplayQuad *q)
{
    D3DSURFACE_DESC d;
    float w, h;
    x->backBuffer->GetDesc(&d);
    q->bw = (float)d.Width;
    q->bh = (float)d.Height;
    h = q->bh;
    w = x->aspect && !x->shownPillar ? q->bw : q->bh * 4.0f / 3.0f;   // a pillarboxed frame is shown 4:3
    if (w > q->bw) { w = q->bw; h = q->bw * 3.0f / 4.0f; }
    // The player's calibration (GitHub issue #11): size and position.
    w *= x->zoom / 100.0f;
    h *= x->zoom / 100.0f;
    if (!lines) lines = 240;
    if (!width) width = 320;
    if (g)
    {
        q->u0 = (g->sx0 + ox) * uPer; q->u1 = (g->sx1 + ox) * uPer;
        q->v0 = (g->sy0 + oy) * vPer; q->v1 = (g->sy1 + oy) * vPer;
        q->px0 = (q->bw - w) / 2 + x->offsetX + g->dx0 * w; q->pw = (g->dx1 - g->dx0) * w;
        q->py0 = (q->bh - h) / 2 + x->offsetY + g->dy0 * h; q->ph = (g->dy1 - g->dy0) * h;
        lines = (u32)g->lines;
        // A VI line longer than the image (Resident Evil 2: 335 pixels of a
        // 328-pixel image) ends in black, as the software VI shows it: past
        // the image's width the texture holds whatever was there (a column of
        // garbage at the right edge).
        if (g->sx1 + ox > (float)width && g->sx1 > g->sx0 && (float)width > g->sx0 + ox)
        {
            float keep = ((float)width - (g->sx0 + ox)) / (g->sx1 - g->sx0);
            q->u1 = (float)width * uPer;
            q->pw *= keep;
        }
    }
    else
    {
        q->u0 = q->v0 = 0.0f;
        q->u1 = width * uPer; q->v1 = lines * vPer;
        q->px0 = (q->bw - w) / 2 + x->offsetX; q->pw = w;
        q->py0 = (q->bh - h) / 2 + x->offsetY; q->ph = h;
    }
    return lines;
}

static void draw_display(Xenos *x, IDirect3DTexture9 *tex, const ViGeom *g, float ox, float oy, float uPer, float vPer,
                         u32 width, u32 lines)
{
    DisplayQuad dq;
    float bw, bh, c[4], u0, v0, u1, v1, px0, py0, pw, ph;
    IDirect3DPixelShader9 *ps;
    if (!width) width = 320;
    lines = display_quad(x, g, ox, oy, uPer, vPer, width, lines, &dq);
    bw = dq.bw; bh = dq.bh; u0 = dq.u0; v0 = dq.v0; u1 = dq.u1; v1 = dq.v1;
    px0 = dq.px0; py0 = dq.py0; pw = dq.pw; ph = dq.ph;
    ps = display_shader(x);
    if (!ps) ps = x->smooth && x->psSmooth ? x->psSmooth : x->psCopy;
    c[0] = 1.0f / RT_WIDTH; c[1] = 1.0f / RT_HEIGHT; c[2] = (float)RT_WIDTH; c[3] = (float)RT_HEIGHT;
    x->dev->SetPixelShaderConstantF(0, c, 1);
    c[0] = u1; c[1] = v1; c[2] = (float)width; c[3] = (float)lines;
    x->dev->SetPixelShaderConstantF(1, c, 1);
    c[0] = (float)(lines > 300 ? lines / 2 : lines);
    {
        static const float bright[3] = { 1.0f, 0.8f, 0.65f };
        c[1] = (x->viGamma ? 0.5f : 1.0f) * bright[x->brightness];
    }
    c[2] = c[3] = 0;
    x->dev->SetPixelShaderConstantF(2, c, 1);
    c[0] = u0; c[1] = v0; c[2] = c[3] = 0;
    x->dev->SetPixelShaderConstantF(3, c, 1);
    draw_textured_uv(x, ps, tex, u0, v0, u1, v1, px0, py0, pw, ph, bw, bh);
    if (x->shownPillar && x->pillarMode == 0 && x->psAmbient && px0 > 1.0f)
    {
        // Ambient sides: the outer 1/12 of the picture on each side, spread
        // over the bar, blurred and at 40 % brightness.
        float du = (u1 - u0) / 12.0f, stepU = (u1 - u0) / 64.0f, stepV = (v1 - v0) / 48.0f;
        c[0] = stepU; c[1] = stepV; c[2] = 0.4f * (x->viGamma ? 0.5f : 1.0f); c[3] = 0;
        x->dev->SetPixelShaderConstantF(0, c, 1);
        c[0] = u0; c[1] = v0; c[2] = u0 + du; c[3] = v1;
        x->dev->SetPixelShaderConstantF(1, c, 1);
        draw_textured_uv(x, x->psAmbient, tex, u0, v0, u0 + du, v1, 0.0f, py0, px0, ph, bw, bh);
        c[0] = u1 - du; c[1] = v0; c[2] = u1; c[3] = v1;
        x->dev->SetPixelShaderConstantF(1, c, 1);
        draw_textured_uv(x, x->psAmbient, tex, u1 - du, v0, u1, v1, px0 + pw, py0, bw - (px0 + pw), ph, bw, bh);
    }
}

// 16:9 widescreen: N64 x coordinates of the 3D and of the small 2D elements
// move 3/4 of the way towards the centre, so the picture shown across 16:9
// keeps their proportions and shows more of the scene at the sides (what the
// game projects beyond the 4:3 screen, within the microcode's clip ratio; as
// GLideN64's widescreen hack, objects the game itself culls stay missing).
// As GLideN64 ("adjust" aspect ratio), only in the image the VI shows: other
// images (shadows, reflections, small pictures drawn for later) keep their
// geometry; and fills, rectangles, scissors and flat 2D triangles at least 90 %
// as wide as the image (backgrounds, a picture's border) stay full width.
static float ws_x(const Xenos *x, float px, float fbw)
{
    return x->wsMain ? fbw * 0.5f + (px - fbw * 0.5f) * 0.75f : px;
}

// Wide enough to stay full width in 16:9 widescreen.
static int ws_wide(float w, float fbw) { return w >= fbw * 0.9f; }

static float ws_edge(const Xenos *x, float e, float fbw, float tol);

// ---- 16:9 Smart HUD (docs-local/widescreen_plan.md, phase 2). A 2D element
// keeps its proportions (3/4 of its width on the stretched picture) and is
// anchored to the left side, the centre or the right side of its region (the
// scissor: the screen, or a split screen's view), as a 16:9 game places its
// HUD. Elements are anchored as groups (overlapping or close boxes: a line of
// text, a framed panel), so a group never comes apart; the groups are made at
// the end of each frame and the next frame's elements take their group's side
// (one frame late for a new element, decided alone until then). GLideN64 and
// RT64 (without game patches) gather the whole HUD in the centre (hud 1).
static int hud_side(float c, float L, float R)
{
    float f = (c - L) / (R - L);
    return f < 0.34f ? 0 : f > 0.66f ? 2 : 1;
}

static int hud_same_region(float L, float R, float L2, float R2)
{
    return L - L2 < 1.0f && L2 - L < 1.0f && R - R2 < 1.0f && R2 - R < 1.0f;
}

// The groups of the frame that ended (single-linkage over boxes at most 6
// pixels apart across, 3 down), each anchored by where its box lies; a group
// close to a boundary keeps the side the previous frame's group there had.
static void hud_make_groups(Xenos *x)
{
    int parent[Xenos::HUD_BOXES], i, j, k, n = x->hudN, gn = 0;
    Xenos::HudGroup old[Xenos::HUD_GROUPS], *g;
    int oldN = x->hudGN;
    if (!n) { x->hudPresents = 0; return; }
    memcpy(old, x->hudGroup, sizeof(old[0]) * oldN);
    for (i = 0; i < n; i++) parent[i] = i;
    for (i = 0; i < n; i++)
    {
        const Xenos::HudBox *a = &x->hudBox[i];
        for (j = i + 1; j < n; j++)
        {
            const Xenos::HudBox *b = &x->hudBox[j];
            int ra, rb;
            if (b->x0 > a->x1 + 6.0f || a->x0 > b->x1 + 6.0f || b->y0 > a->y1 + 3.0f || a->y0 > b->y1 + 3.0f) continue;
            if (!hud_same_region(a->L, a->R, b->L, b->R)) continue;
            ra = i; while (parent[ra] != ra) ra = parent[ra];
            rb = j; while (parent[rb] != rb) rb = parent[rb];
            if (ra != rb) parent[rb] = ra;
        }
    }
    for (i = 0; i < n; i++)
    {
        int r = i;
        const Xenos::HudBox *b = &x->hudBox[i];
        while (parent[r] != r) r = parent[r];
        for (k = 0; k < gn; k++)
            if ((int)x->hudGroup[k].anchor == -1 - r) break;   // anchor holds -1 - root while building
        if (k == gn)
        {
            if (gn == Xenos::HUD_GROUPS) continue;
            g = &x->hudGroup[gn++];
            g->x0 = b->x0; g->x1 = b->x1; g->y0 = b->y0; g->y1 = b->y1; g->L = b->L; g->R = b->R;
            g->anchor = -1 - r;
            continue;
        }
        g = &x->hudGroup[k];
        if (b->x0 < g->x0) g->x0 = b->x0;
        if (b->x1 > g->x1) g->x1 = b->x1;
        if (b->y0 < g->y0) g->y0 = b->y0;
        if (b->y1 > g->y1) g->y1 = b->y1;
    }
    for (k = 0; k < gn; k++)
    {
        float c, f;
        int side;
        g = &x->hudGroup[k];
        c = (g->x0 + g->x1) * 0.5f;
        side = hud_side(c, g->L, g->R);
        if (g->x1 - g->x0 > (g->R - g->L) * 0.6f) side = 1;   // a wide panel (dialog box): centred
        f = (c - g->L) / (g->R - g->L);
        if ((f > 0.28f && f < 0.40f) || (f > 0.60f && f < 0.72f))
        {
            // Near a boundary: the side of an overlapping group of the frame before.
            for (i = 0; i < oldN; i++)
                if (hud_same_region(old[i].L, old[i].R, g->L, g->R) && old[i].x0 <= g->x1 && g->x0 <= old[i].x1 &&
                    old[i].y0 <= g->y1 && g->y0 <= old[i].y1)
                {
                    side = old[i].anchor;
                    break;
                }
        }
        g->anchor = side;
    }
    x->hudGN = gn;
    x->hudN = 0;
    x->hudPresents = 0;
}

// The x mapping (x * a + b) of a 2D element (N64 pixels: x0..x1, y0..y1) in
// the current image; records it for the next frame's groups.
static void ws_2d_map(Xenos *x, float x0, float x1, float y0, float y1, float fbw, float *a, float *b)
{
    const H64RdpState *st = x->st;
    float L = 0.0f, R = fbw, L2, R2, cx, cy;
    int side = -1, i, best = -1;
    float bestArea = 0.0f;
    if (!x->wsMain || x->hud == 2) { *a = 1.0f; *b = 0.0f; return; }
    *a = 0.75f;
    x->frameNarrowed = 1;
    if (x->hud == 1 || x->sys->options.gfxWsHudCentre) { *b = fbw * 0.125f; return; }
    if (st->scissorXhi)
    {
        L = (float)(st->scissorXlo >> 2);
        R = (float)(st->scissorXhi >> 2);
        if (L < 0.0f) L = 0.0f;
        if (R > fbw) R = fbw;
        if (R - L < 8.0f) { L = 0.0f; R = fbw; }
    }
    L2 = ws_edge(x, L, fbw, 1.0f);
    R2 = ws_edge(x, R, fbw, 1.0f);
    cx = (x0 + x1) * 0.5f;
    cy = (y0 + y1) * 0.5f;
    for (i = 0; i < x->hudGN; i++)
    {
        const Xenos::HudGroup *g = &x->hudGroup[i];
        float area;
        if (cx < g->x0 - 6.0f || cx > g->x1 + 6.0f || cy < g->y0 - 3.0f || cy > g->y1 + 3.0f) continue;
        if (!hud_same_region(g->L, g->R, L, R)) continue;
        area = (g->x1 - g->x0) * (g->y1 - g->y0);
        if (best < 0 || area < bestArea) { best = i; bestArea = area; }
    }
    if (best >= 0) side = x->hudGroup[best].anchor;
    else
    {
        side = hud_side(cx, L, R);
        if (x1 - x0 > (R - L) * 0.6f) side = 1;
    }
    x->frameNarrowed = 1;
    if (side == 0) *b = L2 - L * 0.75f;
    else if (side == 2) *b = R2 - R * 0.75f;
    else *b = (L2 + R2) * 0.5f - (L + R) * 0.5f * 0.75f;
    if (x->hudN < Xenos::HUD_BOXES)
    {
        Xenos::HudBox *h = &x->hudBox[x->hudN++];
        h->x0 = x0; h->x1 = x1; h->y0 = y0; h->y1 = y1; h->L = L; h->R = R;
    }
}

// 16:9: where an edge of a region (viewport, scissor) goes. One on a side of
// the image stays there (the region reaches the side of the 16:9 screen),
// any other moves as ws_x: a split screen's halves and quarters fill 16:9,
// a small window stays proportioned (docs-local/widescreen_plan.md, phase 1).
static float ws_edge(const Xenos *x, float e, float fbw, float tol)
{
    if (!x->wsMain || e <= tol || e >= fbw - tol) return e;
    return ws_x(x, e, fbw);
}

// 16:9: the x mapping (x * a + b) of a perspective triangle drawn through the
// viewport the HLE sent: the view keeps its proportions around its own centre
// (the centre of its region once the region's edges are placed by ws_edge),
// and shows more of the scene at its sides. A full-width viewport gives ws_x.
static void ws_view_map(const Xenos *x, float fbw, float *a, float *b)
{
    float m, m2;
    // Not narrowed when the game's widescreen patch made its projection 16:9 (gfxWsNative).
    // Nor a view the game projects in 16:9 itself (its own 16:9 setting: vpGameWide).
    if (!x->wsMain || x->sys->options.gfxWsNative || x->vpGameWide)
    {
        *a = 1.0f; *b = 0.0f;
        return;
    }
    *a = 0.75f;
    if (!x->vpValid) { *b = fbw * 0.125f; return; }   // ws_x: around the image's centre
    m = (x->vpX0 + x->vpX1) * 0.5f;
    m2 = (ws_edge(x, x->vpX0, fbw, 1.0f) + ws_edge(x, x->vpX1, fbw, 1.0f)) * 0.5f;
    *b = m2 - m * 0.75f;
}

static int vi_geometry(const u32 *v, ViGeom *g);

// ---- 16:9 smart pillarbox (docs-local/widescreen_plan.md, phase 3). A frame
// of the main image that full-width 2D pictures cover (90 % of its lines:
// prerendered rooms drawn as strips or S2DEX backgrounds, a picture the CPU
// wrote and Xenos uploaded) before anything was drawn with the 16:9 mapping
// switches to 4:3 drawing at once (the backdrop stays as drawn: full-width
// elements are the same in both), and stays so for the next frames while
// backdrops come (pillarHold). The VI then shows it 4:3 with ambient or
// black sides. Not with the game's own 16:9 patch (gfxWsNative).
static int pillar_allowed(const Xenos *x)
{
    return x->pillarMode != 2 && !x->sys->options.gfxWsNative && !x->gameWideHold;
}

static void pillar_check(Xenos *x, float fbh)
{
    if (!x->wsCand || x->frameBdRows < fbh * 0.9f) return;
    x->pillarHold = 8;
    if (!x->wsMain || x->frameNarrowed || x->frameGameWide || !pillar_allowed(x) || x->curSlot < 0) return;
    x->wsMain = 0;
    x->fb[x->curSlot].wide = 0;
    x->fb[x->curSlot].pillar = 1;
    x->stateDirty = 1;   // the scissor goes back to 4:3
}

static void hud_make_groups(Xenos *x);

// The end of a frame of the main image (a new main image, or a few presents).
static void ws_frame_end(Xenos *x)
{
    if (x->pillarHold > 0 && x->frameBdRows <= 0.0f) x->pillarHold--;
    if (x->frameGameWide) x->gameWideHold = 8;
    else if (x->gameWideHold > 0) x->gameWideHold--;
    x->frameBdRows = 0.0f;
    x->frameNarrowed = 0;
    x->frameGameWide = 0;
    hud_make_groups(x);
}

// Whether 16:9 widescreen applies to the current colour image: one at least
// 98 % as wide as the picture the VI scans.
static int ws_on(const Xenos *x)
{
    ViGeom g;
    if (x->aspect != 1) return 0;
    if (!vi_geometry(x->sys->vi.regs, &g)) return 1;
    return (float)x->st->colorWidth >= (g.sx1 - g.sx0) * 0.98f;
}

static void resolve_current(Xenos *x)
{
    FbSlot *s;
    if (x->curSlot < 0 || !x->targetBound) return;
    s = &x->fb[x->curSlot];
    x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, s->tex, NULL, 0, 0, NULL, 0.0f, 0, NULL);
    s->valid = 1;
    x->drewFrame = 1;
    x->loadHold = 0;
}

static IDirect3DTexture9 *upload_rdram(Xenos *x, u32 origin, u32 width, int bpp32);
static IDirect3DTexture9 *upload_mem(Xenos *x, const u8 *ram, u32 origin, u32 width, int bpp32);

static void copy_back_rows(Xenos *x, int slot, u32 r0, u32 r1);

// Profile gfxSmallToRdram: a small colour image (narrower than 320) the GPU
// just drew goes back to RDRAM itself when the RDP leaves it, because the
// CPU reads it (Ocarina of Time draws Link into a 64-pixel image on the
// equipment screen and copies his pixels with the CPU: noise without). From a
// deferred job the write lands a little late: the CPU may copy the previous
// frame's picture, never garbage.
static void small_image_to_rdram(Xenos *x, int slot)
{
    const u8 *keep = x->st->loadRam;
    FbSlot *s = &x->fb[slot];
    if (!x->sys->options.gfxSmallToRdram || slot < 0 || !s->gpuDirty || !s->drawnH || s->width >= 320 || s->bytes < 2) return;
    x->st->loadRam = 0;   // copy_back_rows writes RDRAM when there is no snapshot
    copy_back_rows(x, slot, 0, 0xFFFFFFFFu);
    x->st->loadRam = keep;
    s->gpuDirty = 1;      // the snapshot (if any) still lacks it: later loads copy it there too
    s->cleanLo = s->cleanHi = 0;
}

// Profile gfxFrameToRdram: at a full sync, the image just drawn goes back to
// RDRAM. Castlevania copies its frame with the CPU into another image the VI
// shows (the book's page turns); the parse makes the CPU wait for this
// task's rendering (h64_gfx_parse_task), so the copy is there before the
// game reads it. Done at the present, it came too late on the console: noise.
static void frame_to_rdram(Xenos *x, int slot)
{
    const u8 *keep = x->st->loadRam;
    FbSlot *s = &x->fb[slot];
    if (slot < 0 || !s->gpuDirty || !s->drawnH || s->bytes < 2) return;
    u64 t0 = h64_prof_now(x->sys);
    x->st->loadRam = 0;   // copy_back_rows writes RDRAM when there is no snapshot
    copy_back_rows(x, slot, 0, 0xFFFFFFFFu);
    x->st->loadRam = keep;
    if (keep)
    {
        s->gpuDirty = 1;  // the snapshot still lacks it: later loads of this task copy it there too
        s->cleanLo = s->cleanHi = 0;
    }
    x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
}

// Makes the N64 target hold the colour image the RDP draws to now.
static void select_framebuffer(Xenos *x)
{
    u32 addr = x->st->colorAddr & 0xFFFFFF, i;
    int best = -1, ramFresh, fresh = -1;
    FbSlot *s;
    x->wsCand = ws_on(x);
    x->wsMain = x->wsCand && !(x->pillarHold > 0 && pillar_allowed(x));
    // Resident Evil 2 (profile gfxRdramCopy) copies its background into the
    // frame's memory through a wider image, then draws in the frame: the
    // frame starts from that memory, not from what the GPU last drew there.
    {
        u32 bytes = x->st->colorWidth * fb_height(x, x->st->colorWidth) * 2;
        ramFresh = x->ramShadow && x->ramCopyHi > x->ramCopyLo && addr < x->ramCopyHi && addr + bytes > x->ramCopyLo;
    }
    // Profile gfxCimgFromRdram: the CPU wrote this frame's memory since the
    // GPU drew it (h64_gfx.cpp, cimg_fresh): the frame starts from the snapshot,
    // once per job.
    if (x->st->loadRam && x->st->cimgFreshCount)
    {
        if (x->freshGen != x->st->loadRamGen) { x->freshGen = x->st->loadRamGen; x->freshUsed = 0; }
        for (i = 0; i < x->st->cimgFreshCount && i < 32 && fresh < 0; i++)
            if (x->st->cimgFresh[i] == addr && !(x->freshUsed & (1u << i))) fresh = (int)i;
    }
    if (!ramFresh && fresh < 0 && x->curSlot >= 0 && x->fb[x->curSlot].addr == addr && x->targetBound &&
        (!x->sys->options.gfxSlotByWidth || x->fb[x->curSlot].width == x->st->colorWidth))
        return;
    if (x->curSlot >= 0 && (x->fb[x->curSlot].addr != addr || x->fb[x->curSlot].width != x->st->colorWidth))
        small_image_to_rdram(x, x->curSlot);
    resolve_current(x);
    bind_n64_target(x);
    x->stats.fbSwitches++;
    // Profile gfxSlotByWidth: images of different widths at one address keep
    // their own slots (Ocarina of Time draws Link into a 64-pixel image at the
    // start of its 320-pixel frame: one slot took the last width, and the VI
    // showed the frame as 64 pixels wide, small in a corner).
    // Profile gfxKeepEdramSlot: the image the EDRAM target holds counts even
    // if it was never resolved (valid 0): its drawing is there. Pokemon
    // Stadium 2 draws the battling Pokemon's 32x32 picture in several passes;
    // a copy back in between unbinds the target (EDRAM kept), and selecting
    // the picture again took a fresh, black slot each time: the player's
    // picture stayed black.
    for (i = 0; i < FB_SLOTS; i++)
        if (x->fb[i].tex && x->fb[i].addr == addr && (x->fb[i].valid || (x->sys->options.gfxKeepEdramSlot && (int)i == x->edramOwner)) &&
            (!x->sys->options.gfxSlotByWidth || x->fb[i].width == x->st->colorWidth)) { best = (int)i; break; }
    if (best < 0)
    {
        // A colour image the GPU has not drawn yet: it starts black. (Loading
        // its RDRAM content made OoT, which switches between more images than
        // there were slots, wait for the GPU several times per frame.)
        u32 oldest = 0xFFFFFFFF;
        for (i = 0; i < FB_SLOTS; i++)
            if (x->fb[i].lastUse < oldest) { oldest = x->fb[i].lastUse; best = (int)i; }
        s = &x->fb[best];
        s->addr = addr;
        s->valid = 0;
        s->drawnH = 0;
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);   // Clear() keeps to the scissor
        x->stateDirty = 1;
        x->dev->Clear(0, NULL, D3DCLEAR_TARGET, x->debug == 1 ? 0xFF0000FF : 0xFF000000, 1.0f, 0);
    }
    else if (best != x->edramOwner)
    {
        // The EDRAM target holds another image: restore this one's colour
        // (the depth is the depth image's: kept, see edramDepthAddr).
        s = &x->fb[best];
        draw_fullscreen(x, s->tex, x->uMax, x->vMax);   // its rtW x rtH part onto the viewport
    }
    else
        s = &x->fb[best];   // still in EDRAM (presenting draws to the back buffer elsewhere in EDRAM)
    x->edramOwner = best;
    // The game starts the next frame in the image the VI still shows (DK64:
    // it swaps buffers when that frame's display list is done, and the real
    // RDP takes long enough for the VI to have moved on). Our GPU draws the
    // whole frame at once: the VI would show it a frame early, then the other
    // buffer's older frame (pictures back and forth: a "3D TV" shake). The
    // shown picture moves to `front` and the VI keeps showing it until it
    // shows another image; drawing goes on in a fresh texture. Once per
    // present (an image selected several times in a frame keeps one copy).
    if (best == x->shownSlot && s->valid && s->splitAt != x->presentCount + 1)
    {
        if (!s->front &&
            FAILED(x->dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s->front, NULL)))
            s->front = NULL;
        if (s->front)
        {
            IDirect3DTexture9 *t = s->tex;
            s->tex = s->front;
            s->front = t;
            s->showFront = 1;
            s->splitAt = x->presentCount + 1;
        }
    }
    if (ramFresh)
    {
        u32 wdt = x->st->colorWidth;
        IDirect3DTexture9 *t = upload_mem(x, x->ramShadow, addr, wdt, x->st->colorFmt == FB_RGBA8888);
        if (t)
            draw_fullscreen(x, t, (float)wdt / RT_WIDTH, (float)fb_height(x, wdt) / RT_HEIGHT);
        x->ramCopyLo = x->ramCopyHi = 0;
        x->stateDirty = 1;
    }
    else if (fresh >= 0)
    {
        u32 wdt = x->st->colorWidth;
        IDirect3DTexture9 *t = upload_mem(x, x->st->loadRam, addr, wdt, x->st->colorFmt == FB_RGBA8888);
        x->freshUsed |= 1u << fresh;
        if (t)
        {
            draw_fullscreen(x, t, (float)wdt / RT_WIDTH, (float)fb_height(x, wdt) / RT_HEIGHT);
            x->stats.cimgUploads++;
        }
        x->stateDirty = 1;
    }
    s->gpuDirty = 1;
    s->cleanLo = s->cleanHi = 0;
    s->cleanSnap = 0;
    s->drawnAt = x->presentCount;
    s->width = x->st->colorWidth;
    s->height = fb_height(x, s->width);
    s->fmt = x->st->colorFmt;
    s->bytes = s->fmt == FB_RGBA8888 ? 4 : (s->fmt == FB_RGBA5551 || s->fmt == FB_IA88) ? 2 : 1;
    s->lastUse = ++x->useCounter;
    x->curSlot = best;
    // Smart HUD: a new main image is a new frame; the last one's 2D elements become groups.
    if (x->wsCand && best != x->hudSlot)
    {
        ws_frame_end(x);
        x->hudSlot = best;
    }
    x->wsMain = x->wsCand && !(x->pillarHold > 0 && pillar_allowed(x));
    s->wide = x->wsMain;
    s->pillar = x->wsCand && !x->wsMain;
    if (x->wsCand && (ramFresh || fresh >= 0))
    {
        // A picture from memory under the whole frame (Resident Evil 2's rooms, CPU-drawn screens).
        x->frameBdRows = (float)s->height;
        pillar_check(x, (float)s->height);
    }
    // Profile gfxFrameReuse (StarCraft 64): the frames of its other screen
    // size lie in this image's memory. Their slots are dropped: nothing of
    // them is there any more, and they were shown by the VI (the mission's
    // first frame starts one line before the origin, which is the first menu
    // frame's address: the menus' last frame, black, every other picture),
    // found by texture loads and written into save states.
    if (x->sys->options.gfxFrameReuse)
    {
        u32 lo = s->addr, hi = s->addr + s->width * s->height * s->bytes;
        for (i = 0; i < FB_SLOTS; i++)
        {
            FbSlot *o = &x->fb[i];
            if ((int)i == best || (!o->valid && !o->gpuDirty)) continue;
            if (o->addr < hi && lo < o->addr + o->width * o->height * o->bytes)
            {
                o->valid = 0;
                o->gpuDirty = 0;
                o->showFront = 0;
            }
        }
    }
}

// Writes a GPU frame back into RDRAM (scaled to the N64 size, in the colour
// image's format), so that the RDP or the CPU can read it.
static void flush_batch(Xenos *x);

// One copied-back pixel (c = 0x00RRGGBB) in the colour image's format. 8-bit
// images took two bytes a pixel before, writing past them (Conker froze).
// keepAlpha (profile gfxCopyBackAlpha): a 16-bit pixel's alpha bit from the
// GPU's alpha, else 1.
static void store_pixel(u8 *p, int fmt, u32 c, int keepAlpha)
{
    u32 i = (((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF)) / 3;
    if (fmt == FB_RGBA8888) h64_store_be32(p, (c << 8) | 0xFF);
    else if (fmt == FB_RGBA5551)
        h64_store_be16(p, (u16)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07C0) | ((c >> 2) & 0x003E) | (keepAlpha ? c >> 31 : 1)));
    else if (fmt == FB_IA88) h64_store_be16(p, (u16)((i << 8) | 0xFF));
    else *p = (u8)i;   // I8
}

// Lines [r0, r1) of the image (all: 0, ~0): Majora's Mask reads a few lines
// of its previous frame as a texture several times a frame, and converting the
// whole frame each time took ~5 ms on the console.
static void copy_back_rows(Xenos *x, int slot, u32 r0, u32 r1)
{
    FbSlot *s = &x->fb[slot];
    D3DLOCKED_RECT lr;
    u32 y, xx, w = s->width ? s->width : 320, h = s->height ? s->height : 240, hc = h;
    // Deferred rendering (the graphics worker, after the CPU went on) reads a
    // snapshot of RDRAM: the copy goes there only. Written into RDRAM after
    // the task, it overwrote whatever the game had put there meanwhile:
    // Perfect Dark reuses its cutscene frames' memory when START skips the
    // cutscene, and hung for good. Without a snapshot: RDRAM.
    u8 *snap = (u8 *)x->st->loadRam;
    u8 *ram = snap ? NULL : x->sys->rdram;
    // Only the lines drawn (hc): an offscreen image (Conker's small render
    // targets) is not as tall as the guess h, which still sets the scale.
    if (s->drawnH && s->drawnH < h) hc = s->drawnH;
    if (s->fmt == FB_I4) { s->gpuDirty = 0; return; }   // 4-bit colour images: not copied back
    if (r1 > hc) r1 = hc;
    if (r0 >= r1) return;
    flush_batch(x);
    if (slot == x->curSlot && x->targetBound) resolve_current(x);
    if (!s->tex || !s->valid) return;
    if (x->rbSurf && x->rbTex && w <= RB_WIDTH && h <= RB_HEIGHT)
    {
        // Shrink the frame to the N64 size on the GPU (one texel per N64 pixel,
        // sampled at its centre), resolve that into CPU-cached memory and read
        // it: 9 times less data than the whole 960x720 frame, and cached reads
        // instead of write-combined ones (Paper Mario's file-select transition
        // copied 7 frames back per frame: 6 FPS).
        u32 wa = (w + 31) & ~31u, ha = (h + 7) & ~7u, i, y1 = r0 & ~7u, y2 = (r1 + 7) & ~7u;
        D3DRECT r;
        RECT ur;
        D3DPOINT dp;
        POINT up;
        if (y2 > ha) y2 = ha;
        x->dev->SetRenderTarget(0, x->rbSurf);
        x->dev->SetDepthStencilSurface(NULL);
        x->targetBound = 0;     // the N64 target is bound again (its EDRAM content kept) at the next draw
        x->stateDirty = 1;
        // 16:9 widescreen: the game reads back the picture it drew, the
        // middle 3/4 of the wide frame (as GLideN64's ColorBufferToRDRAM);
        // the whole width came back squeezed, with the sides in it.
        if (s->wide)
            draw_textured_uv(x, x->psCopy, s->tex, x->uMax * 0.125f, 0.0f, x->uMax * 0.875f, x->vMax, 0.0f, 0.0f, (float)w,
                             (float)h, (float)RB_WIDTH, (float)RB_HEIGHT);
        else
        draw_textured(x, s->tex, x->uMax, x->vMax, 0.0f, 0.0f, (float)w, (float)h, (float)RB_WIDTH, (float)RB_HEIGHT);
        r.x1 = 0; r.y1 = (LONG)y1; r.x2 = (LONG)wa; r.y2 = (LONG)y2;   // 32x8-aligned
        dp.x = 0; dp.y = (LONG)y1;
        x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, &r, x->rbTex, &dp, 0, 0, NULL, 0.0f, 0, NULL);
        {
            u64 w0 = h64_prof_now(x->sys);
            x->dev->BlockUntilIdle();
            x->stats.tCopyBackWait += h64_prof_now(x->sys) - w0;
        }
        if (FAILED(x->rbTex->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return;
        // The GPU wrote behind the CPU caches: drop any stale line first.
        for (i = 0; i < RB_WIDTH * RB_HEIGHT * 4; i += 128) __dcbf(i, lr.pBits);
        if (x->copyBuf.size() < RB_WIDTH * RB_HEIGHT) x->copyBuf.resize(RB_WIDTH * RB_HEIGHT);
        ur.left = 0; ur.top = (LONG)r0; ur.right = (LONG)w; ur.bottom = (LONG)r1;
        up.x = 0; up.y = (LONG)r0;
        XGUntileSurface(&x->copyBuf[0], w * 4, &up, lr.pBits, RB_WIDTH, RB_HEIGHT, &ur, 4);
        x->rbTex->UnlockRect(0);
        for (y = r0; y < r1; y++)
        {
            const u32 *src = &x->copyBuf[y * w];
            for (xx = 0; xx < w; xx++)
            {
                u32 a = s->addr + (y * w + xx) * s->bytes;
                if (a + s->bytes > H64_RDRAM_SIZE) break;
                store_pixel(snap ? snap + a : ram + a, s->fmt, src[xx], x->sys->options.gfxCopyBackAlpha);
            }
        }
    }
    else
    {
    x->dev->BlockUntilIdle();
    if (FAILED(s->tex->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return;
    if (x->copyBuf.size() < RT_WIDTH * RT_HEIGHT) x->copyBuf.resize(RT_WIDTH * RT_HEIGHT);
    XGUntileSurface(&x->copyBuf[0], RT_WIDTH * 4, NULL, lr.pBits, RT_WIDTH, RT_HEIGHT, NULL, 4);
    s->tex->UnlockRect(0);
    for (y = r0; y < r1; y++)
    {
        const u32 *src = &x->copyBuf[(y * x->rtH / h) * RT_WIDTH];
        for (xx = 0; xx < w; xx++)
        {
            u32 a = s->addr + (y * w + xx) * s->bytes;
            if (a + s->bytes > H64_RDRAM_SIZE) break;
            u32 sx = s->wide ? x->rtW / 8 + xx * (x->rtW * 3 / 4) / w : xx * x->rtW / w;   // 16:9: the middle 3/4
            store_pixel(snap ? snap + a : ram + a, s->fmt, src[sx], x->sys->options.gfxCopyBackAlpha);
        }
    }
    }
    if (snap)
        ;   // RDRAM unchanged: nothing for the recompiler
    else if (x->deferNotify)
    {
        // On the graphics worker: the recompiler is the CPU thread's; tell it later.
        u32 lo = s->addr + w * r0 * s->bytes, hi = s->addr + w * r1 * s->bytes;
        if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
        else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
    }
    else
        h64_jit_notify_write(x->sys, s->addr + w * r0 * s->bytes, w * (r1 - r0) * s->bytes);
    // The lines copied back so far (one range: a separate one replaces it),
    // for this snapshot only if it went into one.
    if (s->cleanSnap != (snap != NULL) || (snap && s->cleanGen != x->st->loadRamGen)) s->cleanLo = s->cleanHi = 0;
    s->cleanSnap = snap != NULL;
    s->cleanGen = x->st->loadRamGen;
    if (s->cleanHi > s->cleanLo && r0 <= s->cleanHi && r1 >= s->cleanLo)
    {
        if (r0 < s->cleanLo) s->cleanLo = r0;
        if (r1 > s->cleanHi) s->cleanHi = r1;
    }
    else
    {
        s->cleanLo = r0;
        s->cleanHi = r1;
    }
    if (!snap && s->cleanLo == 0 && s->cleanHi >= hc) s->gpuDirty = 0;
    x->stats.copyBacks++;
}

static void copy_back(Xenos *x, int slot)
{
    copy_back_rows(x, slot, 0, 0xFFFFFFFFu);
}

// The RDRAM a texture load reads (rounded up), from the texture image.
static void load_rdram_range(const H64RdpState *st, const u32 *w, u32 op, u32 *lo, u32 *hi)
{
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF;
    u32 size = st->texSize ? st->texSize : 1, bpl = (st->texWidth << size) >> 1, addr = st->texAddr & 0xFFFFFF;
    if (op == 0x33)   // LOAD_BLOCK: texels from (sl, tl) on
    {
        *lo = addr + tl * bpl + ((sl << size) >> 1);
        *hi = *lo + ((((sh - sl + 1) & 0xFFF) << size) >> 1) + 16;
    }
    else              // LOAD_TILE, LOAD_TLUT: lines tl..th
    {
        *lo = addr + (tl >> 2) * bpl;
        *hi = addr + ((th >> 2) + 1) * bpl + 16;
    }
}

// No copy backs: xenosdebug=5 (diagnosis), or the game's profile (Mario
// Golf and Mario Tennis: their courses, players and HUD were garbled or
// missing with them, and come out right without; Golf's pause menu then
// has a black background).
static int no_copy_back(const Xenos *x)
{
    return x->debug == 5 || x->sys->options.gfxNoCopyBack;
}

// Copies back the lines of a GPU image a load reads, unless done since it was drawn.
static void copy_back_timed(Xenos *x, int slot);
static void copy_back_for_load(Xenos *x, int slot, const u32 *w, u32 op)
{
    FbSlot *s;
    u32 lo, hi, rb, r0, r1;
    if (slot < 0 || !x->fb[slot].gpuDirty) return;
    s = &x->fb[slot];
    rb = (s->width ? s->width : 320) * (s->bytes ? s->bytes : 2);
    load_rdram_range(x->st, w, op, &lo, &hi);
    if (hi <= s->addr || no_copy_back(x)) { copy_back_timed(x, slot); return; }
    r0 = lo > s->addr ? (lo - s->addr) / rb : 0;
    r1 = (hi - s->addr + rb - 1) / rb;
    // Profile: the whole image at the first load (Dr. Mario reads its
    // background back six lines at a time, ~40 loads a frame, each waiting
    // for the GPU).
    if (x->sys->options.gfxCopyBackWhole)
    {
        r0 = 0;
        r1 = s->height ? s->height : 240;
        if (s->drawnH && s->drawnH < r1) r1 = s->drawnH;   // as copy_back_rows clamps it
    }
    if (s->cleanHi > s->cleanLo && r0 >= s->cleanLo && r1 <= s->cleanHi &&
        (!s->cleanSnap || (x->st->loadRam && s->cleanGen == x->st->loadRamGen)))
        return;   // copied back already (into this job's snapshot, if it was one)
    {
        u64 t0 = h64_prof_now(x->sys);
        copy_back_rows(x, slot, r0, r1);
        x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
    }
}

// Whether a load reads lines of a colour image the CPU wrote over since the GPU
// drew it (H64RdpState.cpuRanges): it reads the snapshot as it is then.
static int load_cpu_written(Xenos *x, const u32 *w, u32 op)
{
    const H64RdpState *st = x->st;
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF;
    u32 sz = st->texSize ? st->texSize : 1, width = st->texWidth, lo, hi, i;
    if (!st->loadRam || !st->cpuRangeCount) return 0;
    // The bytes read, exactly (the snapshot's ranges are rounded up: the
    // line after a 16x1 palette image may well hold the CPU's data).
    if (op == 0x33)
    {
        lo = (st->texAddr & 0xFFFFFF) + ((tl * width + sl) << (sz - 1));
        hi = lo + ((((sh - sl + 1) & 0xFFF) << sz) >> 1);
    }
    else
    {
        u32 lines = (th >> 2) >= (tl >> 2) ? (th >> 2) - (tl >> 2) + 1 : 1;
        u32 pixels = ((sh >> 2) - (sl >> 2) + 1) & 0xFFF;
        lo = (st->texAddr & 0xFFFFFF) + (((tl >> 2) * width + (sl >> 2)) << (sz - 1));
        hi = op == 0x30 ? lo + pixels * 2 : lo + (lines - 1) * (width << (sz - 1)) + (pixels << (sz - 1));
    }
    for (i = 0; i < st->cpuRangeCount; i++)
        if (lo < st->cpuRanges[2 * i + 1] && hi > st->cpuRanges[2 * i]) { x->stats.cpuWrittenLoads++; return 1; }
    return 0;
}

// The colour image (slot) a texture load reads, if the GPU drew it (-1: none).
static int find_texture_slot(Xenos *x)
{
    u32 a = x->st->texAddr & 0xFFFFFF, i;
    int found = -1;
    // The image holding the address that starts closest to it, as for the VI
    // (h64_xenos_present_vi): another image's guessed extent may cover it too.
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *s = &x->fb[i];
        if (s->tex && (s->valid || s->gpuDirty) && a >= s->addr && a < s->addr + s->width * s->height * s->bytes &&
            (found < 0 || s->addr > x->fb[found].addr ||
             (s->addr == x->fb[found].addr && s->lastUse > x->fb[found].lastUse)))
            found = (int)i;
    }
    return found;
}

static void copy_back_timed(Xenos *x, int slot)
{
    if (slot < 0 || !x->fb[slot].gpuDirty) return;
    {
        // Already copied whole into this job's snapshot.
        const FbSlot *s = &x->fb[slot];
        u32 h = s->height ? s->height : 240;
        if (s->drawnH && s->drawnH < h) h = s->drawnH;
        if (s->cleanSnap && x->st->loadRam && s->cleanGen == x->st->loadRamGen && s->cleanLo == 0 && s->cleanHi >= h) return;
    }
    if (!no_copy_back(x))
    {
        u64 t0 = h64_prof_now(x->sys);
        copy_back(x, slot);
        x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
    }
    else x->fb[slot].gpuDirty = 0;
}

static void log_load(Xenos *x, const u32 *w, u32 op, int slot)
{
    LoadRec r;
    const H64RdpState *st = x->st;
    if (x->loadLog.empty()) { x->logRam = st->loadRam; x->logGen = st->loadRamGen; }
    r.w0 = w[0];
    r.w1 = w[1];
    r.op = op;
    r.slot = slot;
    r.tile = st->tiles[(w[1] >> 24) & 7];
    r.texAddr = st->texAddr;
    r.texWidth = st->texWidth;
    r.texFmt = st->texFmt;
    r.texSize = st->texSize;
    x->loadLog.push_back(r);
}

// The TMEM words a load writes: [*lo, *lo + *n) in 64-bit words (wrapping at 512).
static void load_range(const H64RdpState *st, const u32 *w, u32 op, u32 *lo, u32 *n)
{
    const H64RdpTile *t = &st->tiles[(w[1] >> 24) & 7];
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF, size = st->texSize;
    *lo = t->offset >> 3;
    if (op == 0x30)        // LOAD_TLUT: each entry four times (8 bytes)
        *n = ((sh >> 2) - (sl >> 2) + 1) & 0x3FF;
    else if (op == 0x33)   // LOAD_BLOCK
        *n = ((((sh - sl + 1) & 0xFFF) << size) + 15) >> 4;
    else                   // LOAD_TILE: lines of `stride` bytes
    {
        u32 lines = (th >> 2) >= (tl >> 2) ? (th >> 2) - (tl >> 2) + 1 : 1;
        *n = lines * (t->stride >> 3);
    }
    if (*n > 512) *n = 512;
}

static void stale_mark(Xenos *x, u32 lo, u32 n, int on)
{
    u32 i;
    for (i = 0; i < n; i++)
    {
        u8 *m = &x->staleTmem[(lo + i) & 511];
        if (*m != (u8)on) { *m = (u8)on; x->staleCount += on ? 1 : (u32)-1; }
    }
}

// Whether a tile (and its palette) reads TMEM words a logged load left stale.
static int tile_reads_stale(Xenos *x, u32 tileIndex)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *t = &st->tiles[tileIndex & 7];
    // The rows of the tile's size (one more: bilinear), fewer if its T mask wraps sooner.
    u32 rows = (t->thi >> 2) >= (t->tlo >> 2) ? (t->thi >> 2) - (t->tlo >> 2) + 2 : 1;
    u32 n, lo = t->offset >> 3, i, p0, pn;
    if (!x->staleCount) return 0;
    if (t->maskT && rows > (1u << t->maskT)) rows = 1u << t->maskT;
    n = rows * ((t->stride ? t->stride : 8) >> 3);
    if (n > 512) n = 512;
    for (i = 0; i < n; i++)
        if (x->staleTmem[(lo + i) & 511]) return 1;
    if (st->rasterFlags & RS_TLUT)
    {
        // The palette the texture reads: 16 entries (4-bit) or 256, 8 bytes each.
        if (t->size == 0) { p0 = 256 + ((t->palette & 15) << 4); pn = 16; }
        else { p0 = 256; pn = 256; }
        for (i = 0; i < pn; i++)
            if (x->staleTmem[p0 + i]) return 1;
    }
    return 0;
}

// TMEM is about to be decoded: the images logged loads read are copied back
// and the loads run again, in order, as they were (tile descriptor and
// texture image of the time), then the descriptors are put back. A log from
// another task (another RDRAM snapshot) is dropped.
static void resolve_loads(Xenos *x)
{
    H64RdpState *st = x->sys->rdpState;
    H64RdpTile tiles[8];
    u32 texAddr, texWidth, i;
    u8 texFmt, texSize;
    if (x->loadLog.empty()) return;
    x->stats.loadResolves++;
    if (st->loadRam != x->logRam || st->loadRamGen != x->logGen)
    {
        x->loadLog.clear();
        memset(x->staleTmem, 0, sizeof(x->staleTmem));
        x->staleCount = 0;
        return;
    }
    for (i = 0; i < x->loadLog.size(); i++)
        if (x->loadLog[i].slot >= 0)
        {
            if (x->fb[x->loadLog[i].slot].gpuDirty) x->stats.resolveCopyBacks++;
            copy_back_timed(x, x->loadLog[i].slot);
        }
    memcpy(tiles, st->tiles, sizeof(tiles));
    texAddr = st->texAddr; texWidth = st->texWidth; texFmt = st->texFmt; texSize = st->texSize;
    for (i = 0; i < x->loadLog.size(); i++)
    {
        const LoadRec *r = &x->loadLog[i];
        u32 t = (r->w1 >> 24) & 7;
        st->tiles[t] = r->tile;
        st->texAddr = r->texAddr; st->texWidth = r->texWidth; st->texFmt = r->texFmt; st->texSize = r->texSize;
        h64_rdp_load(x->sys, t, (r->w0 >> 12) & 0xFFF, r->w0 & 0xFFF, (r->w1 >> 12) & 0xFFF, r->w1 & 0xFFF,
                     r->op == 0x34 ? 0 : r->op == 0x30 ? 1 : 2);
    }
    memcpy(st->tiles, tiles, sizeof(tiles));
    st->texAddr = texAddr; st->texWidth = texWidth; st->texFmt = texFmt; st->texSize = texSize;
    x->loadLog.clear();
    memset(x->staleTmem, 0, sizeof(x->staleTmem));
    x->staleCount = 0;
    x->tmemGen++;
}

// ---------------------------------------------------------------- render states
// The current colour image was drawn down to line `bottom`.
static void note_drawn(Xenos *x, u32 bottom)
{
    if (x->curSlot >= 0 && x->fb[x->curSlot].drawnH < bottom) x->fb[x->curSlot].drawnH = bottom;
}

static void set_scissor(Xenos *x, float sx, float sy)
{
    RECT r;
    float xlo = (float)(x->st->scissorXlo >> 2), xhi = (float)(x->st->scissorXhi >> 2);
    float fbw = (float)(x->st->colorWidth ? x->st->colorWidth : 320);
    if (x->sys->options.gfxTallFrame && x->st->colorWidth >= 256)
    {
        // A scissor taller than the 4:3 guess (up to 1.25 times the width):
        // the image's real height, kept for that width. Images up to 320
        // wide too (240 lines guessed): Banjo-Tooie's European frames are
        // 304 x 268.
        u32 w = x->st->colorWidth, h = (x->st->scissorYhi + 3) >> 2;
        if (h > fb_height(x, w) && h <= w * 5 / 4)
        {
            x->tallW = w;
            x->tallH = h;
            H64_INFO("[xenos] %u-wide images are %u lines tall (scissor)", w, h);
        }
    }
    note_drawn(x, (x->st->scissorYhi + 3) >> 2);
    // Not for a game that draws 16:9 itself (its patch, or anamorphic 3D seen
    // in this frame or the last ones): its views are not narrowed, so neither
    // is the scissor around them (Chameleon Twist's and F-Zero X's inset
    // scissors cut their wide scene to the middle of the screen).
    if (!ws_wide(xhi - xlo, fbw) && !(x->sys->options.gfxWsBorder && xlo <= 16 && xhi >= fbw - 16) &&
        !x->sys->options.gfxWsNative && !x->gameWideHold && !x->frameGameWide)
    {
        // An edge on a side of the image stays there (a split screen's
        // views reach the sides of the 16:9 screen), the others move.
        xlo = ws_edge(x, xlo, fbw, 1.0f);
        xhi = ws_edge(x, xhi, fbw, 1.0f);
    }
    r.left = (LONG)(xlo * sx);
    r.top = (LONG)((x->st->scissorYlo >> 2) * sy);
    r.right = (LONG)(xhi * sx);
    r.bottom = (LONG)((x->st->scissorYhi >> 2) * sy);
    if (r.right > (LONG)x->rtW) r.right = (LONG)x->rtW;
    if (r.bottom > (LONG)x->rtH) r.bottom = (LONG)x->rtH;
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right <= r.left || r.bottom <= r.top) { r.left = r.top = 0; r.right = r.bottom = 1; }
    x->dev->SetScissorRect(&r);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
}

static void set_color_const(Xenos *x, u32 reg, u32 rgba)
{
    float c[4];
    c[0] = (float)(rgba >> 24) / 255.0f;
    c[1] = (float)((rgba >> 16) & 0xFF) / 255.0f;
    c[2] = (float)((rgba >> 8) & 0xFF) / 255.0f;
    c[3] = (float)(rgba & 0xFF) / 255.0f;
    x->dev->SetPixelShaderConstantF(reg, c, 1);
}

// The last blender cycle is fog colour * fog alpha + mem * (1 - fog alpha): a
// tint over the picture, the combiner's colour unused (Banjo-Kazooie and
// Banjo-Tooie lay one over the whole screen underwater; drawn opaque with the
// combiner's black, the screen was black, GitHub issue #38).
static int blend_fog_tint(const H64RdpState *st, int lastCycle)
{
    const u8 *b = st->blend[lastCycle];
    return (st->depthBlendFlags & DB_FORCE_BLEND) && b[0] == 3 && b[1] == 1 && b[2] == 1 && b[3] == 0;
}

// Blender: the last cycle's (P * A + M * B) mapped to GPU blending.
static void set_blend(Xenos *x, int lastCycle)
{
    const H64RdpState *st = x->st;
    const u8 *b = st->blend[lastCycle];
    int force = (st->depthBlendFlags & DB_FORCE_BLEND) != 0;
    // P: 0 in, 1 mem, 2 blend colour, 3 fog; A: 0 combined alpha, 1 fog alpha, 2 shade alpha, 3 zero;
    // M: as P; B: 0 one minus A, 1 memory alpha, 2 one, 3 zero.
    if (force && b[0] == 0 && b[2] == 1 && (b[1] == 0 || b[1] == 2) && b[3] == 0)
    {
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    }
    else if (blend_fog_tint(st, lastCycle) || (force && b[0] == 0 && b[2] == 1 && b[3] == 0 && (b[1] == 1 || b[1] == 3)))
    {
        // in * A + mem * (1 - A) with A the fog colour's alpha (or zero): a
        // constant blend factor. Bomberman 64 fades its title with a
        // full-screen rectangle blended so; drawn opaque, the title was black.
        // Or the fog colour * A (the shader's KEY_FOGONLY gives the colour).
        u32 a = b[1] == 1 ? (st->fogColor & 0xFF) : 0;
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVBLENDFACTOR);
        x->dev->SetRenderState(D3DRS_BLENDFACTOR, D3DCOLOR_ARGB(a, a, a, a));
    }
    else if (force && b[0] == 0 && b[2] == 1 && b[3] == 2)
    {
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, b[1] == 3 ? D3DBLEND_ZERO : D3DBLEND_SRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    }
    else if (force && x->sys->options.gfxDecalStencil && b[1] == 3 && b[2] == 1 && b[3] == 2)
    {
        // Profile gfxDecalStencil: P * 0 + mem * 1 = mem, whatever P (ISS 64
        // draws its players' silhouettes on the pitch so, depth only; drawn
        // with the fog colour or the combiner's green they showed).
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    }
    else if (force && b[0] == 1 && b[2] == 0 && b[3] == 0)
    {
        // mem * A + in * (1 - A)
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_INVSRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
    }
    else
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
}

// Profile gfxRdramCopy: Resident Evil 2 copies its background's depth into
// the depth image with copy-mode rectangles (rdram_copy_rect), then draws
// its characters with the depth test against it. Clearing the EDRAM depth
// instead put Leon and the zombies in front of the cars. When a primitive
// tests or updates a depth image the copies wrote, that image is decoded
// (14-bit floating-point z, as the RDP's z_decompress, into the 0..1 range
// the vertices use: z / 32767 with z the 15-bit screen depth) and written
// into the EDRAM depth by a quad whose shader outputs DEPTH.
static void depth_from_ram(Xenos *x, int hasDepth)
{
    static float s_zTable[16384];
    static int s_zTableInit = 0;
    const H64RdpState *st = x->st;
    u32 addr = st->depthAddr & 0xFFFFFF, wdt = st->colorWidth, h, bytes, y, xx, lo, hi;
    const u8 *mem;
    IDirect3DTexture9 *tex;
    D3DLOCKED_RECT lr;
    XVtx q[4];
    float c[4];
    int i;
    if (!hasDepth || !(st->depthBlendFlags & (DB_DEPTH_TEST | DB_DEPTH_UPDATE)) || x->debug == 10) return;
    if (x->zCopyHi <= x->zCopyLo || !x->psDepthUp || addr == x->edramDepthAddr) return;
    if (wdt == 0 || wdt > 640) return;
    h = fb_height(x, wdt);
    if (h > 480) h = 480;
    bytes = wdt * h * 2;
    if (x->zCopyLo >= addr + bytes || x->zCopyHi <= addr || !x->ramShadow) return;   // the copies wrote elsewhere
    lo = x->zCopyLo;
    hi = x->zCopyHi;
    x->zCopyLo = x->zCopyHi = 0;
    if (!s_zTableInit)
    {
        for (i = 0; i < 16384; i++)
        {
            s32 e = i >> 11, m = i & 0x7FF, sh = 6 - e > 0 ? 6 - e : 0;
            s32 z18 = (m << sh) + (0x40000 - (0x40000 >> e));
            float d = (float)z18 / (8.0f * 32767.0f);
            s_zTable[i] = d > 1.0f ? 1.0f : d;
        }
        s_zTableInit = 1;
    }
    for (i = 0; i < 2; i++)
        if (!x->zUp[i] && FAILED(x->dev->CreateTexture(640, 480, 1, 0, D3DFMT_LIN_R32F, D3DPOOL_DEFAULT, &x->zUp[i], NULL)))
        {
            x->zUp[i] = NULL;
            return;
        }
    tex = x->zUp[x->zUpNext];
    x->zUpNext ^= 1;
    // The copies may have run in an earlier job, whose snapshot this job's
    // does not include (a job's snapshot holds only its texture loads): what
    // they wrote comes from the shadow, the rest from memory.
    mem = st->loadRam ? (const u8 *)st->loadRam : x->sys->rdram;
    flush_batch(x);
    tex->BlockUntilNotBusy();
    if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return;
    for (y = 0; y < h; y++)
    {
        float *row = (float *)((u8 *)lr.pBits + y * lr.Pitch);
        u32 a = addr + y * wdt * 2;
        if (a + wdt * 2 > H64_RDRAM_SIZE) { for (xx = 0; xx < wdt; xx++) row[xx] = 1.0f; continue; }
        for (xx = 0; xx < wdt; xx++)
        {
            u32 b = a + xx * 2;
            row[xx] = s_zTable[h64_load_be16((b >= lo && b < hi ? x->ramShadow : mem) + b) >> 2];
        }
    }
    tex->UnlockRect(0);
    // The image's wdt x h pixels over the whole N64 target (the viewport
    // scales it to rtW x rtH, as draw_fullscreen).
    c[0] = 2.0f / RT_WIDTH; c[1] = -2.0f / RT_HEIGHT; c[2] = 0; c[3] = 0;
    for (i = 0; i < 4; i++)
    {
        q[i].x = (i & 1) ? (float)RT_WIDTH : 0.0f;
        q[i].y = (i & 2) ? (float)RT_HEIGHT : 0.0f;
        q[i].z = 0;
        q[i].w = 1;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 0.0f;
        q[i].u0 = (i & 1) ? (float)wdt / 640.0f : 0.0f;
        q[i].v0 = (i & 2) ? (float)h / 480.0f : 0.0f;
        q[i].u1 = q[i].v1 = 0;
    }
    x->dev->SetVertexShaderConstantF(0, c, 1);
    x->dev->SetPixelShader(x->psDepthUp);
    x->dev->SetTexture(0, tex);
    x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    // xenosdebug=24 (diagnosis): the depth written is also shown, red = depth, green = depth * 16 (fraction).
    x->dev->SetRenderState(D3DRS_COLORWRITEENABLE, x->debug == 24 ? D3DCOLORWRITEENABLE_ALL : 0);
    x->dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    x->dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    x->dev->SetRenderState(D3DRS_DEPTHBIAS, 0);
    x->dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);
    x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
    x->dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    x->dev->SetTexture(0, x->dummy);   // never left on a texture the next lock writes
    x->edramDepthAddr = addr;
    x->stats.zUploads++;
}

static void set_depth(Xenos *x, int hasDepth)
{
    const H64RdpState *st = x->st;
    int test = hasDepth && (st->depthBlendFlags & DB_DEPTH_TEST) && x->debug != 10;   // xenosdebug=10: no depth (diagnosis)
    int update = hasDepth && (st->depthBlendFlags & DB_DEPTH_UPDATE) && x->debug != 10;
    if ((test || update) && (st->depthAddr & 0xFFFFFF) != x->edramDepthAddr)
    {
        // Another depth image than the one in EDRAM: its content is unknown.
        // (The scissor is set after this, see setup_combined.)
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->dev->Clear(0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        x->edramDepthAddr = st->depthAddr & 0xFFFFFF;
    }
    x->dev->SetRenderState(D3DRS_ZENABLE, test || update ? TRUE : FALSE);
    x->dev->SetRenderState(D3DRS_ZFUNC, test ? D3DCMP_LESSEQUAL : D3DCMP_ALWAYS);
    x->dev->SetRenderState(D3DRS_ZWRITEENABLE, update && st->zMode != 3 ? TRUE : FALSE);
    x->decalStencil = x->sys->options.gfxDecalStencil && test && st->zMode == 3;
    if (st->zMode == 3 || (st->zMode == 2 && !x->sys->options.gfxXluNoBias))
    {
        // Decal: the N64 passes a pixel whose depth is within the surface's
        // own slope (dz) of the stored one. Translucent surfaces (Z mode XLU)
        // also pass within dz: OoT draws its paths as translucent layers on
        // the ground mesh (Kokiri forest). A bias of a few depth slopes (the
        // N64 pixel is 3 render-target pixels wide) plus a constant keeps
        // them on their surface instead of fighting with it (Mario's shadow,
        // the paths appearing and vanishing as the camera moved).
        float bias = -0.0001f, slope = -6.0f, c[4] = { -0.0001f, -6.0f, 0.0f, 0.0f };
        x->dev->SetRenderState(D3DRS_DEPTHBIAS, *(DWORD *)&bias);
        x->dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *(DWORD *)&slope);
        x->dev->SetPixelShaderConstantF(7, c, 1);   // the same bias where the shader writes the depth (KEY_DEPTH)
    }
    else
    {
        float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        x->dev->SetRenderState(D3DRS_DEPTHBIAS, 0);
        x->dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);
        x->dev->SetPixelShaderConstantF(7, c, 1);
    }
}

static void set_alpha_test(Xenos *x)
{
    const H64RdpState *st = x->st;
    if (x->sys->options.gfxAlphaDither && (st->rasterFlags & (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER)) == (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER))
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);   // the shader's clip() does it (KEY_ADITHER)
    else if (st->rasterFlags & RS_ALPHA_TEST)
    {
        // The RDP drops a pixel whose alpha is below the blend colour's
        // alpha. Against 0 nothing is dropped; dropping alpha 0 there is the
        // default, profile gfxAlphaRef0Pass keeps it (Hot Wheels Turbo Racing
        // draws with alpha = texel alpha * fog factor: unfogged surfaces vanished).
        // With coverage times alpha as well, a pixel whose alpha leaves it no
        // coverage is still dropped (below): Top Gear Rally's wheel rims are
        // squares whose corner texels have alpha 0, kept as black corners by
        // gfxAlphaRef0Pass before.
        u32 ref = st->blendColor & 0xFF;
        int cvgDrop = (st->rasterFlags & RS_CVG_TIMES_ALPHA) && ref < 0x20;
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_ALPHAFUNC, ref || cvgDrop || x->sys->options.gfxAlphaRef0Pass ? D3DCMP_GREATEREQUAL : D3DCMP_GREATER);
        x->dev->SetRenderState(D3DRS_ALPHAREF, cvgDrop ? 0x20 : ref);
    }
    else if (st->rasterFlags & RS_CVG_TIMES_ALPHA)
    {
        // Coverage times alpha: the RDP's coverage becomes alpha * 8 / 256
        // subsamples and only a pixel left with none is dropped (colour and
        // depth): alpha below 32 (one half dropped parts of Conker's pub door).
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
        x->dev->SetRenderState(D3DRS_ALPHAREF, 0x20);
    }
    else
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
}

// Common setup of a combined (1/2-cycle) primitive. Returns the scales from
// N64 pixels to the render target.
// xenosdebug=4: log each new drawing mode once (combiner, other modes, depth,
// tiles), up to 300 lines, to find what a scene draws with (diagnosis).
static void log_mode(Xenos *x, int hasDepth, u32 tile)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *a = &st->tiles[tile & 7], *b = &st->tiles[(tile + 1) & 7];
    u64 key = 0xCBF29CE484222325ull;
    u32 v[8];
    if (x->modeLog.size() >= 300) return;
    v[0] = (u32)x->combineRaw; v[1] = (u32)(x->combineRaw >> 32); v[2] = st->rasterFlags; v[3] = st->depthBlendFlags;
    v[4] = st->zMode | (hasDepth << 4) | (tile << 8); v[5] = st->blend[0][0] | st->blend[0][1] << 4 | st->blend[0][2] << 8 | st->blend[0][3] << 12 |
                                       st->blend[1][0] << 16 | st->blend[1][1] << 20 | st->blend[1][2] << 24 | st->blend[1][3] << 28;
    v[6] = a->fmt | a->size << 4 | a->maskS << 8 | a->maskT << 12 | a->shiftS << 16 | a->shiftT << 20 | a->flags << 24;
    v[7] = b->fmt | b->size << 4 | b->maskS << 8 | b->maskT << 12 | b->shiftS << 16 | b->shiftT << 20 | b->flags << 24;
    key = fnv64(key, (const u8 *)v, sizeof(v));
    if (x->modeLog.find(key) != x->modeLog.end()) return;
    x->modeLog[key] = 1;
    H64_INFO("[mode] cc %08X%08X rf %08X db %08X z %u depth %d tile %u blend %08X t0 %07X t1 %07X prim %08X env %08X primlod %u",
             v[1], v[0], v[2], v[3], st->zMode, hasDepth, tile, v[5], v[6], v[7], st->primColor, st->envColor, st->primLodFrac);
}

static void depth_from_ram(Xenos *x, int hasDepth);

static void setup_combined(Xenos *x, int hasDepth, TexBinding *tb0, TexBinding *tb1, u32 tile, int zOut)
{
    // xenosdebug=20: the same for drawing into 8-bit colour images only.
    if (x->debug == 4 || (x->debug == 20 && x->st->colorFmt == FB_I8)) log_mode(x, hasDepth, tile);
    depth_from_ram(x, hasDepth);   // before any state of this draw is set: it draws a quad of its own
    const H64RdpState *st = x->st;
    int two = (st->rasterFlags & RS_MULTI_CYCLE) != 0;
    u32 flags = two ? KEY_TWO_CYCLE : 0;
    float c[4], fbw = (float)(st->colorWidth ? st->colorWidth : 320), fbh = (float)fb_height(x, st->colorWidth);
    const u8 *b0 = st->blend[0];
    IDirect3DPixelShader9 *ps;
    if (two && b0[0] == 3 && b0[1] == 2 && b0[2] == 0 && b0[3] == 0) flags |= KEY_FOG;
    if (!two && b0[0] == 3 && b0[1] == 2 && b0[2] == 0 && b0[3] == 0) flags |= KEY_FOG;
    // Two cycles, the first blender cycle fog * combined alpha + in * (1 - A)
    // (the second passing it on): ISS 64 lightens its pitch so (render test
    // iss64: the grass 15-17 % too dark). Not in one cycle, where the blender
    // without force blend gives the fog colour itself.
    if (two && b0[0] == 3 && b0[1] == 0 && b0[2] == 0 && b0[3] == 0) flags |= KEY_FOGC;
    if (blend_fog_tint(st, two ? 1 : 0)) flags |= KEY_FOGONLY;
    if (zOut && hasDepth && (st->depthBlendFlags & (DB_DEPTH_TEST | DB_DEPTH_UPDATE))) flags |= KEY_DEPTH;
    if (x->texFilter == 0 && (st->rasterFlags & RS_SAMPLE_QUAD) && !(st->rasterFlags & RS_COPY)) flags |= KEY_3POINT;
    if (x->sys->options.gfxAlphaDither && (st->rasterFlags & (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER)) == (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER))
        flags |= KEY_ADITHER;
    // Texture LOD with a mip chain the GPU can sample (get_mip_texture);
    // detail and sharpen modes keep the per-tile path.
    IDirect3DTexture9 *mipTex = NULL;
    TexBinding mipB;
    u32 mipN = 0;
    int lodMode = (st->rasterFlags & RS_DETAIL_LOD) ? 1 : (st->rasterFlags & RS_SHARPEN_LOD) ? 2 : 0;
    if ((st->rasterFlags & RS_TEX_LOD) && !(st->rasterFlags & RS_COPY) && x->curLevels > 1 &&
        !x->hdOn && x->debug != 21)   // xenosdebug=21: no mip-mapping (diagnosis)
        mipTex = get_mip_texture(x, tile, x->curLevels, lodMode == 1, &mipB, &mipN);
    ps = NULL;
    x->alphaCvg = (st->rasterFlags & (RS_ALPHA_CVG_SELECT | RS_CVG_TIMES_ALPHA)) == RS_ALPHA_CVG_SELECT;
    // Profile gfxScreenBlend (Mario Tennis's ball glow): the second cycle
    // computes (1 - T) * COMBINED + T (alpha: COMBINED) where T, its TEXEL0
    // (texel 1), is the frame behind the pixel, loaded from the colour image
    // itself. That is src * (1 - dest) + dest for the GPU's blender: no copy
    // back of the frame, no texture of it (copy-backs are off for the game:
    // the load read stale memory, a green trail).
    x->screenBlend = x->forceScreen;
    if (!x->screenBlend && x->sys->options.gfxScreenBlend && two && !x->alphaCvg && !mipTex && x->frameTmem >= 0)
    {
        const H64RdpCombiner *c1 = &st->combiner[1];
        if (c1->rgbMulAdd == 6 && c1->rgbMulSub == 1 && c1->rgbMul == 0 && c1->rgbAdd == 1 &&
            c1->aMulAdd == c1->aMulSub && c1->aAdd == 0 && st->tiles[tile1_of(x, tile)].offset == (u32)x->frameTmem)
            x->screenBlend = 1;
    }
    if (mipTex)
    {
        ps = combiner_shader(x, flags | KEY_LOD |
                             ((st->rasterFlags & RS_SAMPLE_QUAD) && x->texFilter == 1 ? KEY_LODLIN : 0));
        if (!ps) mipTex = NULL;   // its shader did not compile (logged): drawn without LOD
    }
    if (!ps) ps = combiner_shader(x, flags);
    // Point sampling as the game asked for it (the user's "nearest" over a
    // filtered texture keeps rounding: closer to the filtered picture).
    x->pointFloor = !mipTex && !(st->rasterFlags & (RS_SAMPLE_QUAD | RS_COPY)) && !(flags & KEY_3POINT);
    x->dev->SetPixelShader(ps ? ps : x->psFallback);
    set_color_const(x, 0, st->primColor);
    set_color_const(x, 1, st->envColor);
    set_color_const(x, 2, st->fogColor);
    set_color_const(x, 3, st->blendColor);
    c[0] = st->primLodFrac / 255.0f;
    c[1] = (float)st->convert[4] / 255.0f;
    c[2] = (float)st->convert[5] / 255.0f;
    c[3] = 0;
    x->dev->SetPixelShaderConstantF(4, c, 1);
    c[0] = st->keyCenter[0] / 255.0f; c[1] = st->keyCenter[1] / 255.0f; c[2] = st->keyCenter[2] / 255.0f; c[3] = 0;
    x->dev->SetPixelShaderConstantF(5, c, 1);
    c[0] = st->keyScale[0] / 255.0f; c[1] = st->keyScale[1] / 255.0f; c[2] = st->keyScale[2] / 255.0f; c[3] = 0;
    x->dev->SetPixelShaderConstantF(6, c, 1);
    c[0] = 2.0f / fbw; c[1] = -2.0f / fbh; c[2] = 0; c[3] = 0;
    x->dev->SetVertexShaderConstantF(0, c, 1);
    {
        // A full cache is emptied while a texture is looked up, which puts the
        // dummy (white) texture on both units: if that happened for unit 1,
        // unit 0 must be bound again (OoT's title logo: one white strip for a frame).
        u32 retires = x->retires;
        if (mipTex)
        {
            // Both units: the chain's atlas, point sampled and clamped: the
            // shader addresses (wrap, mirror, clamp) and filters each level itself.
            u32 u;
            const MipEntry *me = &x->mipMemo.e;
            float sz[4], lc[4], at[4], lc2[4];
            sz[0] = (float)mipB.w; sz[1] = (float)mipB.h; sz[2] = 1.0f / sz[0]; sz[3] = 1.0f / sz[1];
            lc[0] = (float)(x->curLevels - 1);   // the last mip level (the triangle's level count - 1)
            lc[1] = !(st->rasterFlags & RS_SAMPLE_QUAD) || x->texFilter == 2 ? 0.0f : x->texFilter == 0 ? 2.0f : 1.0f;
            lc[2] = 0.0f;
            lc[3] = (float)st->primMinLevel / 32.0f;   // in texels, as h64_rdp_compute_lod's minLod
            at[0] = (float)me->aw; at[1] = (float)me->ah; at[2] = me->raw[0]; at[3] = me->raw[1];
            lc2[0] = (float)lodMode; lc2[1] = lc2[2] = lc2[3] = 0.0f;
            for (u = 0; u < 2; u++)
            {
                x->dev->SetTexture(u, mipTex);
                x->dev->SetSamplerState(u, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                x->dev->SetSamplerState(u, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                x->dev->SetSamplerState(u, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                x->dev->SetSamplerState(u, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
                x->dev->SetSamplerState(u, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                x->dev->SetPixelShaderConstantF(8 + u, sz, 1);
            }
            x->dev->SetPixelShaderConstantF(10, lc, 1);
            x->dev->SetPixelShaderConstantF(11, me->ea, 8);   // c11..c18: each entry's place, size and addressing
            x->dev->SetPixelShaderConstantF(19, me->eb, 8);   // c19..c26: each entry's coordinate transform
            x->dev->SetPixelShaderConstantF(27, at, 1);
            x->dev->SetPixelShaderConstantF(28, lc2, 1);
            *tb0 = mipB;
            *tb1 = mipB;
            x->stats.mipDraws++;
        }
        else
        {
        bind_texture(x, 0, tile, tb0);
        if (x->usesT1)
            bind_texture(x, 1, tile1_of(x, tile), tb1);
        else
        {
            // Tile + 1 is not sampled: not decoded (PD's cutscene strips: one
            // useless texture each, filling the texture arena).
            *tb1 = *tb0;
            x->dev->SetTexture(1, x->dummy);
        }
        if (x->retires != retires) bind_texture(x, 0, tile, tb0);
        }
    }
    set_blend(x, two ? 1 : 0);
    if (x->screenBlend)
    {
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_INVDESTCOLOR);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
        x->screenBlend = 0;   // the next combiner_shader decides again
    }
    set_depth(x, hasDepth);
    set_alpha_test(x);
    set_scissor(x, x->rtW / fbw, x->rtH / fbh);
    x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
}


// ---------------------------------------------------------------- primitives
// Profile gfxDecalStencil (International Superstar Soccer 64): the RDP's decal
// test passes a pixel only within the surface's slope of the stored depth, on
// both sides (and never on the cleared, farthest depth). The GPU's one compare
// (LESS_EQUAL with a bias toward the camera, set_depth) only does the near side.
// ISS 64 draws each player's silhouette on the pitch as depth only, then a
// dark quad as a decal over it: the whole quad came out as a dark rectangle.
// Pass 1 marks in the stencil the pixels not farther than the stored depth
// (GREATER_EQUAL, bias away from the camera), colour off; pass 2 is the usual
// draw on the marked pixels. Each decal gets its own stencil value.
static void draw_decal(Xenos *x, D3DPRIMITIVETYPE type, UINT count, const void *v, UINT stride)
{
    IDirect3DDevice9 *d = x->dev;
    float bias = 0.0001f, slope = 6.0f, c[4] = { 0.0001f, 6.0f, 0.0f, 0.0f };
    // Pass 2's near side: the RDP's tolerance is the surfaces' depth slope
    // (ISS 64's shadow quads lie ~0.0007 behind the silhouettes they cover);
    // the stencil already keeps out what is farther.
    float nbias = -0.002f, nslope = -6.0f, nc[4] = { -0.002f, -6.0f, 0.0f, 0.0f };
    if (++x->stencilRef > 255)
    {
        DWORD sc = 0;
        d->GetRenderState(D3DRS_SCISSORTESTENABLE, &sc);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);   // Clear() keeps to the scissor
        d->Clear(0, NULL, D3DCLEAR_STENCIL, 0, 1.0f, 0);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, sc);
        x->stencilRef = 1;
    }
    d->SetRenderState(D3DRS_STENCILENABLE, TRUE);
    d->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
    d->SetRenderState(D3DRS_STENCILMASK, 0xFF);
    d->SetRenderState(D3DRS_STENCILREF, x->stencilRef);
    d->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
    d->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
    d->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
    d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_GREATEREQUAL);
    d->SetRenderState(D3DRS_DEPTHBIAS, *(DWORD *)&bias);
    d->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *(DWORD *)&slope);
    d->SetPixelShaderConstantF(7, c, 1);
    d->DrawPrimitiveUP(type, count, v, stride);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_DEPTHBIAS, *(DWORD *)&nbias);
    d->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *(DWORD *)&nslope);
    d->SetPixelShaderConstantF(7, nc, 1);
    d->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
    d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    d->DrawPrimitiveUP(type, count, v, stride);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
}

static void flush_batch(Xenos *x)
{
    u64 t0;
    if (!x->batchN) return;
    t0 = h64_prof_now(x->sys);
    if (x->decalStencil)
        draw_decal(x, D3DPT_TRIANGLELIST, x->batchN / 3, x->batch, sizeof(XVtx));
    else
        x->dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, x->batchN / 3, x->batch, sizeof(XVtx));
    x->stats.tDraw += h64_prof_now(x->sys) - t0;
    x->stats.draws++;
    x->batchN = 0;
}

static void xenos_rdp(void *user, const u64 *words, u32 count);
static int skip_zimage(const Xenos *x);

static void xenos_triangle(void *user, const H64RenderVertex *a, const H64RenderVertex *b, const H64RenderVertex *c,
                           u32 flags, u32 tile, u32 levels)
{
    Xenos *x = (Xenos *)user;
    const H64RdpState *st = x->st;
    const H64RenderVertex *v[3];
    const H64RdpTile *t0 = &st->tiles[tile & 7], *t1 = &st->tiles[tile1_of(x, tile)];
    XVtx *q;
    int i, persp = (st->rasterFlags & RS_PERSPECTIVE) != 0, wsFull;
    float wsA, wsB;   // 16:9: x mapping (x * wsA + wsB) when not full width
    // Profile gfxSoftSprites: the small 16-bit images are drawn in software
    // (xenos_rdp), triangles too. Not the triangles into the depth image's
    // memory: Mario Tennis draws big ones there in some shots (up to 90000
    // pixels a frame, 100 ms in software) that nothing reads.
    int sprite = x->sys->options.gfxSoftSprites && !skip_zimage(x) &&
                 st->colorFmt == FB_RGBA5551 && st->colorWidth && st->colorWidth <= 64;
    if (skip_zimage(x) && !sprite) return;
    if ((x->sys->options.gfxSoft8bit && st->colorFmt == FB_I8) || sprite || h64_rdp_small_image(x->sys, x->st, 0x08))
    {
        // Profile gfxSoft8bit: an HLE triangle into an 8-bit colour image goes
        // to the software RDP like the rectangles and fills (xenos_rdp), so the
        // image stays whole in memory. Banjo-Tooie draws Banjo's shadow so
        // (a fill, then triangles): drawn by the GPU, it was a dark square.
        u64 w[22];
        u32 n = h64_rdp_build_triangle(a, b, c, flags, tile, levels, w);
        xenos_rdp(user, w, n);
        return;
    }
    if (st->rasterFlags & (RS_FILL | RS_COPY)) return;
    if (!st->usePrimDepth)
        for (i = 0; i < 3; i++)
        {
            const H64RenderVertex *vv = i == 0 ? a : i == 1 ? b : c;
            if (vv->z < 0.0f || vv->z > 32767.0f) flags |= TRI_ZOUT;
        }
    if (x->debug == 15)
    {
        // xenosdebug=15 (measuring tool): the depths the triangles bring.
        x->dzTris++;
        if (st->usePrimDepth) { x->dzPrim++; x->dzLastPrim = st->primDepth; }
        else
            for (i = 0; i < 3; i++)
            {
                const H64RenderVertex *vv = i == 0 ? a : i == 1 ? b : c;
                if (vv->z >= 32767.0f) { x->dzHigh++; break; }
            }
        for (i = 0; i < 3 && !st->usePrimDepth; i++)
        {
            float vz = (i == 0 ? a : i == 1 ? b : c)->z;
            if (x->dzTris == 1 && i == 0) x->dzMin = x->dzMax = vz;
            if (vz < x->dzMin) x->dzMin = vz;
            if (vz > x->dzMax) x->dzMax = vz;
        }
    }
    if (levels < 1) levels = 1;
    if (x->stateDirty || flags != x->batchFlags || tile != x->batchTile || levels != x->batchLevels ||
        x->batchN + 3 > BATCH_VERTICES)
    {
        flush_batch(x);
        x->curLevels = levels;   // setup_combined: mip chain over `levels` tiles when texture LOD is on
        x->batchLevels = levels;
        // TMEM as the loads left it (copy backs put off) before a texture is decoded from it.
        if (x->staleCount && (tile_reads_stale(x, tile) || tile_reads_stale(x, tile + 1)))
            resolve_loads(x);
        select_framebuffer(x);
        // The RDP tests and updates the depth as the other modes say, with
        // or without the triangle's own depth: from the primitive's depth
        // it needs none. Rogue Squadron draws its sky so (update only, no
        // G_ZBUFFER), which clears the depth each frame; without it the
        // X-wing was tested against the last frame's depth and lost pieces
        // (GitHub issue #31).
        setup_combined(x, (flags & H64_TRI_ZBUFFER) != 0 || st->usePrimDepth, &x->batchTb0, &x->batchTb1, tile, (flags & TRI_ZOUT) != 0);
        x->batchFlags = flags;
        x->batchTile = tile;
        x->stateDirty = 0;
        // tex_coord as s * A + B, once a batch (it took int-to-float
        // conversions and divisions, four times a vertex).
        tc_affine(t0->shiftS, (s32)t0->slo, x->batchTb0.w, x->pointFloor, &x->batchA[0], &x->batchB[0]);
        tc_affine(t0->shiftT, (s32)t0->tlo, x->batchTb0.h, x->pointFloor, &x->batchA[1], &x->batchB[1]);
        tc_affine(t1->shiftS, (s32)t1->slo, x->batchTb1.w, x->pointFloor, &x->batchA[2], &x->batchB[2]);
        tc_affine(t1->shiftT, (s32)t1->tlo, x->batchTb1.h, x->pointFloor, &x->batchA[3], &x->batchB[3]);
    }
    v[0] = a; v[1] = b; v[2] = c;
    wsFull = 1;
    wsA = 1.0f;
    wsB = 0.0f;
    // 16:9: 3D the game draws 16:9 itself, also in a frame the pillarbox
    // took (its backdrop came first): the next frames are not pillarboxed.
    if (x->wsCand && x->vpGameWide && !(a->invw == 1.0f && b->invw == 1.0f && c->invw == 1.0f)) x->frameGameWide = 1;
    if (x->wsMain)
    {
        // 16:9 widescreen: a triangle from one screen edge exactly to the
        // other is a 2D background (MK64's sky gradient), stretched like the
        // full-width rectangles instead of narrowed; so is a flat one (w = 1,
        // an orthographic projection) at least 90 % as wide.
        float fbw = (float)(st->colorWidth ? st->colorWidth : 320), lo = v[0]->x, hi = v[0]->x;
        int flat = v[0]->invw == 1.0f && v[1]->invw == 1.0f && v[2]->invw == 1.0f;
        for (i = 1; i < 3; i++) { if (v[i]->x < lo) lo = v[i]->x; if (v[i]->x > hi) hi = v[i]->x; }
        wsFull = (lo > -0.6f && lo < 0.6f && hi > fbw - 0.6f && hi < fbw + 0.6f) || (flat && ws_wide(hi - lo, fbw));
        // Perspective: through its viewport (split screens); flat (2D): Smart HUD.
        if (flat)
        {
            float ylo = v[0]->y, yhi = v[0]->y;
            for (i = 1; i < 3; i++) { if (v[i]->y < ylo) ylo = v[i]->y; if (v[i]->y > yhi) yhi = v[i]->y; }
            if (!wsFull) ws_2d_map(x, lo, hi, ylo, yhi, fbw, &wsA, &wsB);
        }
        else ws_view_map(x, fbw, &wsA, &wsB);
        if (wsA != 1.0f) x->frameNarrowed = 1;
    }
    // The RDP evaluates a triangle's attributes at each pixel's top-left
    // corner, the GPU at its centre: each attribute plane (s/w, t/w, 1/w and
    // shade, all linear on the screen) is moved half an N64 pixel back, as the
    // rectangles' texture coordinates are; the edges stay. Without it, a
    // magnified or 1:1 texture was sampled on its texel boundaries (render
    // tests, tri_persp_point: every checker edge one pixel off). Not for
    // slivers (under half a square pixel), whose gradients are meaningless.
    // Scalars only (in registers): small arrays written then read back cost a
    // load-hit-store stall each on the in-order Xenon (+0.4 ms a frame on DK64).
    float k1 = 0.0f, k2 = 0.0f;   // half-pixel shift of a plane = k1 * (A1 - A0) + k2 * (A2 - A0)
    float dm = 0.0f, ds = 0.0f, dt = 0.0f, dr = 0.0f, dg = 0.0f, db = 0.0f, da = 0.0f;
    {
        float x0 = v[0]->x, y0 = v[0]->y;
        float dx1 = v[1]->x - x0, dy1 = v[1]->y - y0, dx2 = v[2]->x - x0, dy2 = v[2]->y - y0;
        float det = dx1 * dy2 - dx2 * dy1;
        if (fabsf(det) > 1.0f)
        {
            // dA/dx + dA/dy = ((A1-A0)(dy2-dx2) + (A2-A0)(dx1-dy1)) / det
            float inv = -0.5f / det;
            k1 = (dy2 - dx2) * inv;
            k2 = (dx1 - dy1) * inv;
            if (flags & H64_TRI_TEXTURE)
            {
                float m0 = persp && v[0]->invw > 0 ? v[0]->invw : 1.0f;
                float m1 = persp && v[1]->invw > 0 ? v[1]->invw : 1.0f;
                float m2 = persp && v[2]->invw > 0 ? v[2]->invw : 1.0f;
                float s0 = v[0]->s * m0, t0 = v[0]->t * m0;
                dm = k1 * (m1 - m0) + k2 * (m2 - m0);
                ds = k1 * (v[1]->s * m1 - s0) + k2 * (v[2]->s * m2 - s0);
                dt = k1 * (v[1]->t * m1 - t0) + k2 * (v[2]->t * m2 - t0);
                if (m0 + dm <= 0.0f || m1 + dm <= 0.0f || m2 + dm <= 0.0f) dm = ds = dt = 0.0f;
            }
            if (flags & H64_TRI_SHADE)
            {
                dr = k1 * (v[1]->r - v[0]->r) + k2 * (v[2]->r - v[0]->r);
                dg = k1 * (v[1]->g - v[0]->g) + k2 * (v[2]->g - v[0]->g);
                db = k1 * (v[1]->b - v[0]->b) + k2 * (v[2]->b - v[0]->b);
                da = k1 * (v[1]->a - v[0]->a) + k2 * (v[2]->a - v[0]->a);
            }
        }
    }
    q = &x->batch[x->batchN];
    x->batchN += 3;
    for (i = 0; i < 3; i++)
    {
        float m = persp && v[i]->invw > 0 ? v[i]->invw : 1.0f;
        float w = 1.0f / (m + dm);   // 1 without perspective (dm is 0 then)
        float vs = (v[i]->s * m + ds) * w, vt = (v[i]->t * m + dt) * w;
        float z = st->usePrimDepth ? (float)(st->primDepth >> 16) : v[i]->z;
        q[i].x = wsFull ? v[i]->x : v[i]->x * wsA + wsB;
        q[i].y = v[i]->y;
        q[i].z = z / 32767.0f;
        q[i].w = persp ? w : 1.0f;
        if (flags & H64_TRI_SHADE)
        {
            q[i].col[0] = (v[i]->r + dr) * (1.0f / 255.0f);
            q[i].col[1] = (v[i]->g + dg) * (1.0f / 255.0f);
            q[i].col[2] = (v[i]->b + db) * (1.0f / 255.0f);
            q[i].col[3] = (v[i]->a + da) * (1.0f / 255.0f);
        }
        else
            q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 0.0f;
        q[i].u0 = vs * x->batchA[0] + x->batchB[0];
        q[i].v0 = vt * x->batchA[1] + x->batchB[1];
        q[i].u1 = vs * x->batchA[2] + x->batchB[2];
        q[i].v1 = vt * x->batchA[3] + x->batchB[3];
    }
    x->stats.triangles++;
}

// Profile gfxDepthFillToRdram: a depth clear also fills the depth image in
// RDRAM, where the game reads it with the CPU (DK64's camera checks whether
// Kong is hidden; with the GPU's depth only, it read stale values).
static void depth_fill_rdram(Xenos *x, u32 x0, u32 x1, u32 y0, u32 y1)
{
    const H64RdpState *st = x->st;
    u32 w = st->colorWidth ? st->colorWidth : 320, base = st->depthAddr & 0xFFFFFE, y, xx, lo, hi;
    u8 *ram = x->sys->rdram;
    if (x1 >= w) x1 = w - 1;
    if (x0 > x1 || y0 > y1) return;
    for (y = y0; y <= y1; y++)
        for (xx = x0; xx <= x1; xx++)
        {
            u32 a = base + (y * w + xx) * 2;
            if (a + 2 > H64_RDRAM_SIZE) return;
            h64_store_be16(ram + a, (u16)((xx & 1) ? st->fillColor : st->fillColor >> 16));
        }
    lo = base + (y0 * w + x0) * 2;
    hi = base + (y1 * w + x1) * 2 + 2;
    if (x->deferNotify)
    {
        // On the graphics worker: the recompiler is the CPU thread's; tell it later.
        if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
        else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
    }
    else
        h64_jit_notify_write(x->sys, lo, hi - lo);
}

static void fill_rect(Xenos *x, const u32 *w)
{
    const H64RdpState *st = x->st;
    float fbw = (float)(st->colorWidth ? st->colorWidth : 320), fbh = (float)fb_height(x, st->colorWidth);
    float sx = x->rtW / fbw, sy = x->rtH / fbh;
    u32 xh = (w[0] >> 12) & 0xFFF, yh = w[0] & 0xFFF, xl = (w[1] >> 12) & 0xFFF, yl = w[1] & 0xFFF;
    D3DRECT r;
    u32 zRow = 0;   // a depth fill through an image that starts zRow lines into the depth image
    float fx1 = (float)(xl >> 2), fx2 = (float)((xh >> 2) + 1);
    // 16:9 pillarbox: a clear of most of the main image starts the frame's backdrop count again.
    if (x->wsCand && ws_wide(fx2 - fx1, fbw) && (float)((yh >> 2) + 1) - (float)(yl >> 2) >= fbh * 0.7f &&
        (st->colorAddr & 0xFFFFFF) != (st->depthAddr & 0xFFFFFF))
        x->frameBdRows = 0.0f;
    // Full width, or (profile gfxWsBorder) touching an edge: in place.
    if (!ws_wide(fx2 - fx1, fbw) && !(x->sys->options.gfxWsBorder && ((xl >> 2) == 0 || fx2 >= fbw)))
    {
        float ha, hb;
        ws_2d_map(x, fx1, fx2, (float)(yl >> 2), (float)((yh >> 2) + 1), fbw, &ha, &hb);
        fx1 = fx1 * ha + hb;
        fx2 = fx2 * ha + hb;
    }
    r.x1 = (LONG)(fx1 * sx);
    r.y1 = (LONG)((yl >> 2) * sy);
    r.x2 = (LONG)(fx2 * sx);
    r.y2 = (LONG)(((yh >> 2) + 1) * sy);
    if (r.x2 > (LONG)x->rtW) r.x2 = (LONG)x->rtW;
    if (r.y2 > (LONG)x->rtH) r.y2 = (LONG)x->rtH;
    if (r.x1 >= r.x2 || r.y1 >= r.y2) return;
    x->stats.fills++;
    {
        // A fill of the depth image, or of a 16-bit image as wide that starts
        // on one of its lines: GoldenEye clears player 2's half of the depth
        // image through an image 120 lines into it (missed, the bottom view
        // kept the previous frame's depth: walls vanished, black flashes).
        u32 ca = st->colorAddr & 0xFFFFFF, za = st->depthAddr & 0xFFFFFF, rowB = (u32)fbw * 2;
        // Only with the usual clear value (the farthest depth, 0xFFFC): a game
        // drawing a small colour image in that memory keeps its fill.
        if (ca != za && ca > za && st->colorFmt == FB_RGBA5551 && (ca - za) % rowB == 0 && (ca - za) / rowB < (u32)fbh &&
            (st->fillColor & 0xFFFCFFFCu) == 0xFFFCFFFCu)
        {
            zRow = (ca - za) / rowB;
            r.y1 += (LONG)(zRow * sy);
            r.y2 += (LONG)(zRow * sy);
            if (r.y2 > (LONG)x->rtH) r.y2 = (LONG)x->rtH;
            if (r.y1 >= r.y2) return;
        }
    }
    // Profile gfxDepthClearAsColor (Resident Evil 64, libdragon's depth
    // clear): the farthest depth filled into the depth image the EDRAM holds,
    // selected as the colour image while the depth image points elsewhere.
    if (x->sys->options.gfxDepthClearAsColor && x->edramDepthAddr != 0xFFFFFFFFu &&
        (st->colorAddr & 0xFFFFFF) == x->edramDepthAddr && (st->fillColor & 0xFFFCFFFCu) == 0xFFFCFFFCu)
    {
        flush_batch(x);
        bind_n64_target(x);
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->stateDirty = 1;
        x->dev->Clear(1, &r, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        return;
    }
    if ((st->colorAddr & 0xFFFFFF) == (st->depthAddr & 0xFFFFFF) || zRow)
    {
        // Filling the depth image: a depth clear of the frame being drawn.
        // Whatever colour image the EDRAM target holds (the depth is separate
        // EDRAM): it is bound again first (unbound after a present or a copy
        // back, which used to skip the clear; harmless while every change of
        // colour image cleared the depth too).
        // Clear() keeps to the scissor of the last draw: Mario Kart 64
        // clears each player's view after drawing the one beside it, and the
        // top-right view kept the previous frame's depth (holes in its walls).
        flush_batch(x);
        bind_n64_target(x);
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->stateDirty = 1;
        x->dev->Clear(1, &r, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        x->edramDepthAddr = st->depthAddr & 0xFFFFFF;
        if (x->sys->options.gfxDepthFillToRdram) depth_fill_rdram(x, xl >> 2, xh >> 2, (yl >> 2) + zRow, (yh >> 2) + zRow);
        return;
    }
    if (st->scissorXhi || st->scissorYhi)
    {
        // A colour fill keeps to the scissor, as the RDP's spans do (scissor
        // rounding as set_scissor). Star Fox 64 draws its stars as 1-pixel
        // fills, also outside its scissor: they piled up in the border the
        // game leaves alone, a dotted blue frame around the picture.
        float cx1 = (float)(xl >> 2), cx2 = (float)((xh >> 2) + 1);
        float sxlo = (float)(st->scissorXlo >> 2), sxhi = (float)(st->scissorXhi >> 2);
        u32 cy1 = yl >> 2, cy2 = (yh >> 2) + 1, sylo = st->scissorYlo >> 2, syhi = st->scissorYhi >> 2;
        if (cx1 < sxlo) cx1 = sxlo;
        if (cx2 > sxhi) cx2 = sxhi;
        if (cy1 < sylo) cy1 = sylo;
        if (cy2 > syhi) cy2 = syhi;
        if (cx1 >= cx2 || cy1 >= cy2) return;
        if (cx1 > (float)(xl >> 2) || cx2 < (float)((xh >> 2) + 1))
        {
            fx1 = cx1; fx2 = cx2;
            if (!ws_wide(fx2 - fx1, fbw) && !(x->sys->options.gfxWsBorder && (cx1 <= 0.0f || fx2 >= fbw)))
            {
                float ha, hb;
                ws_2d_map(x, fx1, fx2, (float)cy1, (float)cy2, fbw, &ha, &hb);
                fx1 = fx1 * ha + hb;
                fx2 = fx2 * ha + hb;
            }
            r.x1 = (LONG)(fx1 * sx);
            r.x2 = (LONG)(fx2 * sx);
        }
        r.y1 = (LONG)(cy1 * sy);
        r.y2 = (LONG)(cy2 * sy);
        if (r.x2 > (LONG)x->rtW) r.x2 = (LONG)x->rtW;
        if (r.y2 > (LONG)x->rtH) r.y2 = (LONG)x->rtH;
        if (r.x1 >= r.x2 || r.y1 >= r.y2) return;
    }
    select_framebuffer(x);
    {
        u32 bottom = (yh >> 2) + 1, sb = (st->scissorYhi + 3) >> 2;
        note_drawn(x, bottom < sb ? bottom : sb);
    }
    {
        u32 c = st->fillColor, argb;
        if (st->colorFmt == FB_RGBA8888)
            argb = ((c & 0xFF) << 24) | (c >> 8);
        else
        {
            u32 p = c >> 16, R = (p >> 11) & 31, G = (p >> 6) & 31, B = (p >> 1) & 31;
            argb = 0xFF000000u | ((R << 3 | R >> 2) << 16) | ((G << 3 | G >> 2) << 8) | (B << 3 | B >> 2);
            // Profile gfxCopyBackAlpha: the fill's alpha bit, as the RDP writes it.
            if (x->sys->options.gfxCopyBackAlpha && !(p & 1)) argb &= 0x00FFFFFFu;
        }
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->dev->Clear(1, &r, D3DCLEAR_TARGET, x->debug == 1 ? 0xFF00FF00 : argb, 1.0f, 0);
    }
}

// A texture load from a colour image the GPU drew (same texel size and
// width): where its texels came from, for fb_rect_source. Perfect Dark's
// cutscenes blend the previous frame over the new one, one LoadBlock and one
// rectangle per line: decoding those ~180 strips a frame on the CPU (after
// copying the frame back) took ~25 ms; the GPU samples its own frame instead.
static void fb_load(Xenos *x, const u32 *w, int block)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *lt = &st->tiles[(w[1] >> 24) & 7];
    u32 a = st->texAddr & 0xFFFFFF, i, bytes = st->texSize == 2 ? 2 : st->texSize == 3 ? 4 : 0;
    u32 sl = (w[0] >> 12) & 0xFFF, tl = w[0] & 0xFFF, sh = (w[1] >> 12) & 0xFFF, th = w[1] & 0xFFF;
    int found = -1;
    if (!bytes || st->texFmt != 0 || no_copy_back(x)) return;
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *s = &x->fb[i];
        if (s->valid && s->tex && s->bytes == bytes && s->width == st->texWidth && a >= s->addr &&
            a < s->addr + s->width * s->height * s->bytes && (found < 0 || s->addr > x->fb[found].addr))
            found = (int)i;
    }
    if (found < 0 || ((a - x->fb[found].addr) % bytes)) return;
    x->fbLoad.slot = found;
    x->fbLoad.slotAddr = x->fb[found].addr;
    x->fbLoad.slotUse = x->fb[found].lastUse;
    x->fbLoad.block = block;
    x->fbLoad.tmemOff = lt->offset;
    x->fbLoad.stride = lt->stride;
    if (block)
    {
        x->fbLoad.startPix = (a - x->fb[found].addr) / bytes + tl * st->texWidth + sl;
        x->fbLoad.texels = (sh - sl + 1) & 0xFFF;
        x->fbLoad.dxt = th;
    }
    else
    {
        x->fbLoad.startPix = (a - x->fb[found].addr) / bytes;
        x->fbLoad.sl = sl >> 2;
        x->fbLoad.tl = tl >> 2;
        x->fbLoad.cols = ((sh >> 2) - (sl >> 2) + 1) & 0xFFF;
        x->fbLoad.rows = (th >> 2) - (tl >> 2) + 1;
        x->fbLoad.dxt = 0;
    }
    x->fbLoad.dataGen = x->tmemDataGen;
    x->fbLoad.valid = 1;
}

// Whether a rectangle on `tile` shows texels of the last fb_load, mapped
// straight onto the source image (no flip, no shift, no palette, no wrap,
// one image row per tile row). If so, binds that image for bind_texture
// and gives map[0..1] = the source pixel of tile texel (0, 0), map[2..3] =
// texture units per source pixel.
static int fb_rect_source(Xenos *x, const H64RdpTile *t, int flip, float s, float tc, float dsdx, float dtdy, float spanX,
                          float spanY, float *map)
{
    const H64RdpState *st = x->st;
    const FbSlot *fs;
    float s0, s1, t0, t1;
    s32 rel, rb, row, xb, yb, width;
    int single, multi;
    if (!x->fbLoad.valid || x->fbLoad.dataGen != x->tmemDataGen || flip || dsdx <= 0.0f || dtdy < 0.0f) return 0;
    fs = &x->fb[x->fbLoad.slot];
    if (!fs->valid || !fs->tex || fs->addr != x->fbLoad.slotAddr || fs->lastUse != x->fbLoad.slotUse ||
        x->fbLoad.slot == x->curSlot)
        return 0;
    if (t->fmt != 0 || t->size != (fs->bytes == 2 ? 2 : 3) || (st->rasterFlags & RS_TLUT) || t->shiftS || t->shiftT) return 0;
    width = (s32)fs->width;
    s0 = s / 32.0f - t->slo / 4.0f;
    t0 = tc / 32.0f - t->tlo / 4.0f;
    s1 = s0 + spanX * dsdx;
    t1 = t0 + spanY * dtdy;
    if (s0 < 0.0f || t0 < 0.0f) return 0;
    if (t->maskS && s1 > (float)(1 << t->maskS)) return 0;
    if (t->maskT && t1 > (float)(1 << t->maskT)) return 0;
    row = (s32)floorf(t0);
    single = (s32)floorf(t1 - 0.001f) == row;   // one tile row
    rel = (s32)t->offset - (s32)x->fbLoad.tmemOff;
    if (rel < 0 || (rel & 1)) return 0;
    rb = single ? row : 0;
    if (x->fbLoad.block)
    {
        // Linear texels from startPix. Odd tile rows are read with swapped
        // words: only right when the load swapped them too (dxt).
        s32 p;
        multi = !single;
        if ((multi || (row & 1)) && !x->fbLoad.dxt) return 0;
        if (multi && t->stride != (u32)width * 2) return 0;
        p = rel / 2 + rb * (s32)t->stride / 2;
        if (p + (s32)ceilf(s1) > (s32)x->fbLoad.texels + (multi ? (s32)(t1 + 1.0f) * width : 0)) return 0;
        p += (s32)x->fbLoad.startPix;
        xb = p % width;
        yb = p / width;
    }
    else
    {
        // Lines of `cols` texels, `stride` bytes apart in TMEM, from (sl, tl).
        s32 r, c, b = rel + rb * (s32)t->stride, ls = (s32)x->fbLoad.stride;
        if (!ls) return 0;
        if (!single && t->stride != (u32)ls) return 0;
        r = b / ls;
        c = (b % ls) / 2;
        if (((r ^ rb) & 1) || c + (s32)ceilf(s1) > (s32)x->fbLoad.cols || r + (single ? 1 : (s32)ceilf(t1)) > (s32)x->fbLoad.rows)
            return 0;
        xb = (s32)(x->fbLoad.startPix % (u32)width) + (s32)x->fbLoad.sl + c;
        yb = (s32)(x->fbLoad.startPix / (u32)width) + (s32)x->fbLoad.tl + r;
    }
    if (xb + s1 > (float)width + 0.001f) return 0;   // a row of the tile must stay on one image row
    map[0] = (float)xb;
    map[1] = (float)(yb - rb);
    map[2] = x->uMax / (float)width;
    map[3] = x->vMax / (float)(fs->height ? fs->height : 240);
    x->fbTex = fs->tex;
    x->fbTexels[0] = (float)width / x->uMax;
    x->fbTexels[1] = (float)(fs->height ? fs->height : 240) / x->vMax;
    return 1;
}

// Profile gfxRdramCopy: a copy-mode rectangle drawing 16-bit texels 1:1 into
// a 16-bit image moves memory, as the RDP does: from the texture image
// (SETTIMG; the load used the same coordinates) to the colour image, in the
// job's snapshot (deferred rendering) or RDRAM. Resident Evil 2 copies its
// background and its depth this way through 512-pixel images and then draws
// in a 328-pixel frame at the same address (select_framebuffer). 0: not such
// a rectangle.
static int rdram_copy_rect(Xenos *x, const u32 *w)
{
    const H64RdpState *st = x->st;
    const H64RdpTile *t = &st->tiles[(w[1] >> 24) & 7];
    u32 ulx = ((w[1] >> 12) & 0xFFF) >> 2, uly = (w[1] & 0xFFF) >> 2, lrx = ((w[0] >> 12) & 0xFFF) >> 2, lry = (w[0] & 0xFFF) >> 2;
    s32 s0 = (s16)(w[2] >> 16) >> 5, t0 = (s16)w[2] >> 5;
    u32 src = st->texAddr & 0xFFFFFF, dst = st->colorAddr & 0xFFFFFF, tw = st->texWidth, cw = st->colorWidth, xx, yy, lo, hi;
    u8 *mem = st->loadRam ? (u8 *)st->loadRam : x->sys->rdram;
    if (!x->sys->options.gfxRdramCopy || !(st->rasterFlags & RS_COPY)) return 0;
    if (!x->ramShadow)
    {
        x->ramShadow = (u8 *)malloc(H64_RDRAM_SIZE);
        if (!x->ramShadow) return 0;
        memset(x->ramShadow, 0, H64_RDRAM_SIZE);
    }
    if ((u16)(w[3] >> 16) != 0x1000 || (u16)w[3] != 0x0400) return 0;   // 1:1 only
    if (st->texSize != 2 || t->size != 2 || (st->colorFmt != FB_RGBA5551 && st->colorFmt != FB_IA88)) return 0;
    if (lrx < ulx || lry < uly || s0 < 0 || t0 < 0) return 0;
    flush_batch(x);
    lo = dst + (uly * cw + ulx) * 2;
    hi = dst + (lry * cw + lrx) * 2 + 2;
    for (yy = uly; yy <= lry; yy++)
        for (xx = ulx; xx <= lrx; xx++)
        {
            u32 sa = src + (((u32)t0 + yy - uly) * tw + (u32)s0 + xx - ulx) * 2, da = dst + (yy * cw + xx) * 2;
            if (sa + 2 > H64_RDRAM_SIZE || da + 2 > H64_RDRAM_SIZE) continue;
            mem[da] = x->ramShadow[da] = mem[sa];
            mem[da + 1] = x->ramShadow[da + 1] = mem[sa + 1];
        }
    if (!st->loadRam)
    {
        if (x->deferNotify)
        {
            if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
            else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
        }
        else
            h64_jit_notify_write(x->sys, lo, hi - lo);
    }
    if (x->ramCopyHi <= x->ramCopyLo) { x->ramCopyLo = lo; x->ramCopyHi = hi; }
    else { if (lo < x->ramCopyLo) x->ramCopyLo = lo; if (hi > x->ramCopyHi) x->ramCopyHi = hi; }
    x->ramCopyGen = st->loadRamGen;
    if (x->zCopyHi <= x->zCopyLo) { x->zCopyLo = lo; x->zCopyHi = hi; }
    else { if (lo < x->zCopyLo) x->zCopyLo = lo; if (hi > x->zCopyHi) x->zCopyHi = hi; }
    // The depth image was written in memory: what EDRAM holds is stale (its
    // contents are not uploaded: cleared at the next draw with depth).
    if (lo < x->edramDepthAddr + 0x40000 && hi > x->edramDepthAddr) x->edramDepthAddr = 0xFFFFFFFFu;
    return 1;
}

// Point-sampled rectangles: the N64 takes texel floor(c) of each pixel's
// coordinate c = start + n * step; the GPU samples c + 0.5 at the centre of a
// native pixel (tex_coord's half texel) and up to half a native pixel's step
// either side of it at a higher resolution. With whole-texel coordinates that
// lands mid-texel. World Driver Championship draws its timer text upside
// down from t = 31.94 (its tile's last row, 31): c + 0.5 read row 32, past
// the clamp, black (a black line over each line of text). Returns the texels to add so that the fractional parts of the
// rectangle's coordinates sit around the middle of their texels (0 when they
// are all whole: unchanged).
static float point_rect_shift(float start, float step, float count)
{
    double fmin = 1.0, fmax = 0.0;
    int n, num = (int)count;
    if (num > 256) num = 256;
    for (n = 0; n < num; n++)
    {
        double v = (double)start + (double)n * step + 1e-6;
        double f = v - floor(v);
        if (f < fmin) fmin = f;
        if (f > fmax) fmax = f;
    }
    if (num <= 0 || fmax < 2e-6) return 0.0f;
    return (float)(-(fmin + fmax) * 0.5);
}

static void tex_rect(Xenos *x, const u32 *w, int flip)
{
    int fullWidth = 0;   // set below: a rectangle across the whole image (a background) stays full width
    float hudA = 1.0f, hudB = 0.0f;   // 16:9: x mapping of a narrower one (Smart HUD)
    const H64RdpState *st = x->st;
    int copy = (st->rasterFlags & RS_COPY) != 0;
    u32 tile = (w[1] >> 24) & 7;
    const H64RdpTile *t0 = &st->tiles[tile], *t1 = &st->tiles[tile1_of(x, tile)];
    float xh = ((w[0] >> 12) & 0xFFF) / 4.0f, yh = (w[0] & 0xFFF) / 4.0f;
    float xl = ((w[1] >> 12) & 0xFFF) / 4.0f, yl = (w[1] & 0xFFF) / 4.0f;
    float s = (float)(s16)(w[2] >> 16), t = (float)(s16)w[2];
    float dsdx = (float)(s16)(w[3] >> 16) / 1024.0f, dtdy = (float)(s16)w[3] / 1024.0f;
    float z = st->usePrimDepth ? (float)(st->primDepth >> 16) / 32767.0f : 0.0f;
    TexBinding tb0, tb1;
    XVtx q[4];
    int i, fbSrc;
    float fbMap[4];
    if (copy)
    {
        dsdx /= 4.0f;
        xh += 1.0f;
        yh += 1.0f;
    }
    else
    {
        // 1/2-cycle: every line and column the rectangle touches is drawn
        // (partial coverage still writes the pixel). GoldenEye draws its gun
        // barrel and blood screen as one-line rectangles 0.75 high: at 3x
        // they covered 2 rows of 3 (horizontal stripes).
        xh = ceilf(xh);
        yh = ceilf(yh);
    }
    if (xh <= xl || yh <= yl) return;
    select_framebuffer(x);
    x->win.active = 0;
    fbSrc = fb_rect_source(x, t0, flip, s, t, dsdx, dtdy, xh - xl, yh - yl, fbMap);
    if (!fbSrc && x->staleCount && (tile_reads_stale(x, tile) || tile_reads_stale(x, tile + 1)))
    {
        // Texels decoded from TMEM: the copy backs put off happen now, and
        // the target (unbound by them) is bound again.
        resolve_loads(x);
        select_framebuffer(x);
    }
    if (!fbSrc && !t0->shiftS && !t0->shiftT)
    {
        // The texels sampled, tile-relative, with a texel of margin (bilinear).
        float spanS = flip ? yh - yl : xh - xl, spanT = flip ? xh - xl : yh - yl;
        float sa = s / 32.0f - 0.5f * dsdx, sb = s / 32.0f + (spanS - 0.5f) * dsdx;
        float ta = t / 32.0f - 0.5f * dtdy, tb = t / 32.0f + (spanT - 0.5f) * dtdy;
        if (sa > sb) { float k = sa; sa = sb; sb = k; }
        if (ta > tb) { float k = ta; ta = tb; tb = k; }
        x->win.s0 = (s32)floorf(sa - t0->slo / 4.0f) - 1;
        x->win.s1 = (s32)floorf(sb - t0->slo / 4.0f) + 1;
        x->win.t0 = (s32)floorf(ta - t0->tlo / 4.0f) - 1;
        x->win.t1 = (s32)floorf(tb - t0->tlo / 4.0f) + 1;
        x->win.tile = tile;
        x->win.active = 1;
    }
    if (copy)
    {
        float c[4];
        float fbw = (float)(st->colorWidth ? st->colorWidth : 320), fbh = (float)fb_height(x, st->colorWidth);
        x->dev->SetPixelShader(x->psCopy);
        bind_texture(x, 0, tile, &tb0);
        tb1 = tb0;
        c[0] = 2.0f / fbw; c[1] = -2.0f / fbh; c[2] = 0; c[3] = 0;
        x->dev->SetVertexShaderConstantF(0, c, 1);
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        if (st->rasterFlags & RS_ALPHA_TEST)
        {
            x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
            x->dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
            x->dev->SetRenderState(D3DRS_ALPHAREF, 0);
        }
        else
            x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        set_scissor(x, x->rtW / fbw, x->rtH / fbh);
    }
    else
    {
        // Profile gfxRectPoint: a rectangle drawn 1:1 samples whole texels on
        // the N64, so its filter never blends; point sampled here (The New
        // Tetris: magenta transparent texels filtered into sprite edges).
        int filter = x->texFilter;
        if (x->sys->options.gfxRectPoint && !fbSrc && (dsdx == 1.0f || dsdx == -1.0f) && (dtdy == 1.0f || dtdy == -1.0f))
            x->texFilter = 2;
        x->curLevels = 1;   // rectangles: no mip chain
        x->batchLevels = 0; // the next triangle batch sets its state up again
        setup_combined(x, 1, &tb0, &tb1, tile, 0);
        x->texFilter = filter;
        if ((st->rasterFlags & RS_SAMPLE_QUAD) && !flip && !t0->shiftS && !t0->shiftT)
        {
            // Bilinear rectangles that stay inside their tile (MK64's title is
            // 2-line strips of a 320x240 picture, wrapped on a 2-line mask):
            // the N64 samples at whole texels there, so wrapping never shows;
            // at a higher resolution it would blend in the strip's other line.
            float s0 = s / 32.0f, t0v = t / 32.0f;
            float s1 = s0 + (xh - xl - 1.0f) * dsdx, t1v = t0v + (yh - yl - 1.0f) * dtdy;
            if (s0 >= t0->slo / 4.0f && s1 <= t0->shi / 4.0f && dsdx > 0)
                x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            if (t0v >= t0->tlo / 4.0f && t1v <= t0->thi / 4.0f && dtdy > 0)
                x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        }
    }
    fullWidth = ws_wide(xh - xl, (float)(st->colorWidth ? st->colorWidth : 320));
    if (fullWidth && x->wsCand && (st->colorAddr & 0xFFFFFF) != (st->depthAddr & 0xFFFFFF))
    {
        // 16:9 pillarbox: a textured one adds to the frame's backdrop; an
        // untextured one (a 1/2-cycle fill rectangle: no texture steps) over
        // most of the image is a clear.
        float fbh = (float)fb_height(x, st->colorWidth);
        if (w[3])
        {
            x->frameBdRows += yh - yl;
            pillar_check(x, fbh);
        }
        else if (yh - yl >= fbh * 0.7f)
            x->frameBdRows = 0.0f;
    }
    if (!fullWidth) ws_2d_map(x, xl, xh, yl, yh, (float)(st->colorWidth ? st->colorWidth : 320), &hudA, &hudB);
    {
        // Point sampled (as bind_texture decides): keep each pixel on the N64's texel.
        int linear = !copy && (st->rasterFlags & RS_SAMPLE_QUAD) && x->texFilter != 2 && t0->fmt != 1 &&
                     !(x->sys->options.gfxRectPoint && (dsdx == 1.0f || dsdx == -1.0f) && (dtdy == 1.0f || dtdy == -1.0f));
        if (!linear && !fbSrc && !x->hdBound)
        {
            // In the tile's texels (its shift scales the coordinates: World
            // Driver Championship's font has shift 15, x2).
            float spanS = flip ? yh - yl : xh - xl, spanT = flip ? xh - xl : yh - yl;
            float kS = t0->shiftS > 10 ? (float)(1 << (16 - t0->shiftS)) : t0->shiftS ? 1.0f / (float)(1 << t0->shiftS) : 1.0f;
            float kT = t0->shiftT > 10 ? (float)(1 << (16 - t0->shiftT)) : t0->shiftT ? 1.0f / (float)(1 << t0->shiftT) : 1.0f;
            s += 32.0f * point_rect_shift(s / 32.0f * kS, dsdx * kS, spanS) / kS;
            t += 32.0f * point_rect_shift(t / 32.0f * kT, dtdy * kT, spanT) / kT;
        }
    }
    for (i = 0; i < 4; i++)
    {
        // Texture coordinates half a pixel back: the N64 samples a pixel at its
        // top-left corner, the GPU at the centre of each (smaller) pixel, so the
        // middle of each N64 pixel gets exactly the N64's texel.
        float px = (i & 1) ? xh : xl, py = (i & 2) ? yh : yl;
        float ds = (px - xl - 0.5f) * dsdx, dt = (py - yl - 0.5f) * dtdy;
        float ss, tt;
        if (flip) { ss = s + (py - yl - 0.5f) * dsdx * 32.0f; tt = t + (px - xl - 0.5f) * dtdy * 32.0f; }
        else { ss = s + ds * 32.0f; tt = t + dt * 32.0f; }
        q[i].x = fullWidth ? px : px * hudA + hudB;
        q[i].y = py;
        q[i].z = z;
        q[i].w = 1.0f;
        q[i].col[0] = q[i].col[1] = q[i].col[2] = q[i].col[3] = 0.0f;
        q[i].u0 = tex_coord(ss, t0->shiftS, (s32)t0->slo + 4 * tb0.ox, tb0.w);
        q[i].v0 = tex_coord(tt, t0->shiftT, (s32)t0->tlo + 4 * tb0.oy, tb0.h);
        q[i].u1 = tex_coord(ss, t1->shiftS, t1->slo, tb1.w);
        q[i].v1 = tex_coord(tt, t1->shiftT, t1->tlo, tb1.h);
        if (fbSrc)
        {
            // Tile texel -> pixel of the source image -> its texture, with the
            // half texel tex_coord adds (N64 texels at integer coordinates, the
            // GPU's at their centres): without it the frame came out half a
            // texel up and left (render tests, rtt_texture: 16 % of pixels).
            q[i].u0 = (fbMap[0] + ss / 32.0f - t0->slo / 4.0f + 0.5f) * fbMap[2];
            q[i].v0 = (fbMap[1] + tt / 32.0f - t0->tlo / 4.0f + 0.5f) * fbMap[3];
        }
    }
    if (x->debug == 17 && x->debugLines < 120)
    {
        x->debugLines++;
        H64_INFO("[xtex] rect %.0f,%.0f-%.0f,%.0f tile %u fbSrc %d copy %d uv %.3f,%.3f-%.3f,%.3f tex %ux%u+%d,%d z %.3f image %06X", xl, yl, xh, yh,
                 tile, fbSrc, copy, q[0].u0, q[0].v0, q[3].u0, q[3].v0, tb0.w, tb0.h, tb0.ox, tb0.oy, z, st->colorAddr & 0xFFFFFF);
    }
    x->win.active = 0;
    x->fbTex = NULL;
    if (x->decalStencil)
        draw_decal(x, D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
    else
        x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(XVtx));
    x->stats.rects++;
    x->stats.draws++;
    if (fbSrc) x->stats.fbTexRects++;
}

// A raw RDP triangle (LLE graphics): drawn from its rebuilt vertices.
static void raw_triangle(Xenos *x, const u32 *w, u32 op)
{
    H64RenderVertex v[12];
    u32 n = h64_rdp_decode_polygon(w, (x->st->rasterFlags & RS_PERSPECTIVE) != 0, v), i;
    for (i = 0; i < n; i++)
        xenos_triangle(x, &v[3 * i], &v[3 * i + 1], &v[3 * i + 2], op & 7, (w[0] >> 16) & 7, ((w[0] >> 19) & 7) + 1);
}

// A save state was loaded: the frames and the N64 target describe the old
// RDRAM. Textures stay (their keys hash the texels they were made from).
static void xenos_reset(void *user)
{
    Xenos *x = (Xenos *)user;
    u32 i;
    x->batchN = 0;
    for (i = 0; i < FB_SLOTS; i++)
    {
        x->fb[i].valid = 0;
        x->fb[i].gpuDirty = 0;   // never copy the old frame back over the loaded RDRAM
    }
    x->zCopyLo = x->zCopyHi = 0;
    x->curSlot = -1;
    x->edramOwner = -1;
    x->hudN = x->hudGN = 0;
    x->hudSlot = -1;
    x->pillarHold = 0;
    x->frameBdRows = 0.0f;
    x->frameNarrowed = 0;
    x->frameGameWide = 0;
    x->gameWideHold = 0;
    x->vpGameWide = 0;
    x->edramDepthAddr = 0xFFFFFFFFu;
    x->shownSlot = -1;
    x->targetBound = 0;
    x->tmemGen++;
    x->fbLoad.valid = 0;
    x->loadLog.clear();
    memset(x->staleTmem, 0, sizeof(x->staleTmem));
    x->staleCount = 0;
    x->bgSkip = 0;
    x->stateDirty = 1;
    // A state was loaded: its RDRAM is a real machine's (with the picture on
    // screen since states carry it), shown until the game draws again, at
    // once (a game paused on a still picture draws nothing).
    x->drewFrame = 1;
    // Profile gfxFrameReuse (StarCraft 64): its states carry no picture (see
    // h64_xenos_shown_frame_to_rdram) and its frames' memory is not one (8-bit
    // data): black until the game draws, or for half a second (a state made
    // on a screen the CPU draws, as at boot: h64_xenos_present_vi).
    if (x->sys->options.gfxFrameReuse)
    {
        x->drewFrame = 0;
        x->blankPresents = 600 - 30;
    }
    x->loadHold = 1;
    x->loadOrigin = 0;
    x->maskValid = 0;
    x->maskTmem = x->frameTmem = -1;
}

// Profile gfxSkipZImage (Mario Tennis): ~50 times a frame it draws an effect's
// sprite into the depth image's memory (as a colour image), loads it, loads
// the frame's pixels behind the effect too and draws both into the frame.
// Each sprite made the GPU switch colour images and back (two resolves and
// two full-screen restores of the 960x720 target): up to ~60 ms a frame at
// the start of each point. Nothing read what the GPU drew there (the loads
// read memory, no copy backs), so those rectangles and triangles are not
// drawn at all: the same picture. (Drawn in software into memory, the
// sprites were real but the frame behind them is only on the GPU: black
// squares around the ball.) Fills there stay depth clears (fill_rect).
static int skip_zimage(const Xenos *x)
{
    const H64RdpState *st = x->st;
    return x->sys->options.gfxSkipZImage && (st->colorAddr & 0xFFFFFF) == (st->depthAddr & 0xFFFFFF);
}

// Profile gfxScreenBlend (Mario Tennis's ball glow): ~45 times a frame the
// game draws a glow sprite (a scaled CI texture) into the depth image's memory
// (the mask), loads the mask and the frame behind the glow, and draws
// (1 - frame) * mask * prim alpha + frame there (setup_combined). Drawn by the
// GPU, each mask switched colour images (two resolves and restores of the
// 960x720 target: ~60 ms a frame); in software up to 45000 pixels a frame
// (~100 ms on the console). Instead the mask rectangle is kept with its state
// (mask_record) and, at the glow, drawn by the GPU straight into the frame,
// moved to the glow's place, prim colour times the glow's prim alpha, the
// glow's alpha compare, blended src * (1 - dest) + dest. The mask's combiner
// is TEXEL0 * PRIM there, which makes that product right.
static void mask_record(Xenos *x, const u32 *w)
{
    if (!x->maskSt) x->maskSt = new H64RdpState;
    *x->maskSt = *x->st;
    memcpy(x->maskW, w, sizeof(x->maskW));
    x->maskComb = x->combineRaw;
    x->maskValid = 1;
}

static void tex_rect(Xenos *x, const u32 *w, int flip);

static int mask_composite(Xenos *x, const u32 *w, u32 op)
{
    const H64RdpState *st = x->st;
    const H64RdpCombiner *c1 = &st->combiner[1];
    u32 tile = (w[1] >> 24) & 7, cxl = (w[1] >> 12) & 0xFFF, cyl = w[1] & 0xFFF, cxh = (w[0] >> 12) & 0xFFF, cyh = w[0] & 0xFFF;
    u32 mw[4], pa = st->primColor & 0xFF, prim, k;
    H64RdpState *m;
    if (!x->maskValid || op != 0x24 || x->maskTmem < 0 || x->frameTmem < 0 || !(st->rasterFlags & RS_MULTI_CYCLE)) return 0;
    if (!(c1->rgbMulAdd == 6 && c1->rgbMulSub == 1 && c1->rgbMul == 0 && c1->rgbAdd == 1)) return 0;
    if (st->tiles[tile].offset != (u32)x->maskTmem || st->tiles[tile1_of(x, tile)].offset != (u32)x->frameTmem) return 0;
    if (w[2] != 0 || w[3] != 0x04000400u) return 0;   // the mask's pixels one to one from its corner
    if ((x->maskW[0] >> 24 & 0x3F) != 0x24) return 0;
    if (!x->maskTmp) x->maskTmp = new H64RdpState;
    m = x->maskTmp;
    *m = *x->maskSt;
    // The frame's image, scissor (cut to the glow's rectangle), alpha compare.
    m->colorAddr = st->colorAddr;
    m->colorWidth = st->colorWidth;
    m->colorFmt = st->colorFmt;
    m->depthAddr = st->depthAddr;
    m->loadRam = st->loadRam;
    m->loadRamGen = st->loadRamGen;
    m->scissorXlo = st->scissorXlo > cxl ? st->scissorXlo : cxl;
    m->scissorYlo = st->scissorYlo > cyl ? st->scissorYlo : cyl;
    m->scissorXhi = st->scissorXhi < cxh ? st->scissorXhi : cxh;
    m->scissorYhi = st->scissorYhi < cyh ? st->scissorYhi : cyh;
    m->rasterFlags = (m->rasterFlags & ~(u32)(RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER)) |
                     (st->rasterFlags & (RS_ALPHA_TEST | RS_ALPHA_TEST_DITHER));
    m->depthBlendFlags &= ~(u32)(DB_DEPTH_TEST | DB_DEPTH_UPDATE);
    m->blendColor = st->blendColor;
    prim = m->primColor & 0xFF;
    for (k = 8; k < 32; k += 8) prim |= ((((m->primColor >> k) & 0xFF) * pa + 127) / 255) << k;
    m->primColor = prim;
    // The mask rectangle moved by the glow's corner (10.2 units).
    mw[0] = x->maskW[0] + (cxl << 12) + cyl;
    mw[1] = x->maskW[1] + (cxl << 12) + cyl;
    mw[2] = x->maskW[2];
    mw[3] = x->maskW[3];
    {
        const H64RdpState *live = x->st;
        u64 comb = x->combineRaw;
        flush_batch(x);
        x->st = m;
        x->combineRaw = x->maskComb;
        x->forceScreen = 1;
        x->stateDirty = 1;
        x->tmemGen++;   // tile memos: this TMEM, then the live one again
        tex_rect(x, mw, 0);
        flush_batch(x);
        x->st = (H64RdpState *)live;
        x->combineRaw = comb;
        x->forceScreen = 0;
        x->stateDirty = 1;
        x->tmemGen++;
    }
    return 1;
}

// ---------------------------------------------------------------- whole backgrounds
// Profile gfxBgWhole (StarCraft 64): an S2DEX background announced by the
// graphics HLE is drawn as one rectangle with one texture, decoded from the
// picture in memory (the job's snapshot holds every line its strips load:
// only the sampled window is decoded), instead of its ~40 strips; the strips'
// loads and rectangles are then skipped (xenos_rdp, bgSkip). Returns 0 when
// it is not done here (the strips draw it as before): another format, a
// picture inside a frame the GPU drew (the strips copy it back), a hi-res pack.
static int bg_whole(Xenos *x, const H64RenderBg *bg)
{
    H64RdpState *st = x->st;
    const u8 *ram = st->loadRam ? st->loadRam : x->sys->rdram;
    int ci = bg->fmt == 2 && bg->siz == 1, tlutType = (st->rasterFlags & RS_TLUT_TYPE) != 0;
    u32 bpp = bg->siz == 1 ? 1 : 2, rowBytes = bg->strideW * bpp, i, y, xx, pal[256], k[6];
    s32 s0, s1, t0, t1;
    u64 key;
    TexEntry e;
    TexBinding tb;
    H64RdpTile saved, *tl;
    u32 w[4];
    std::map<u64, TexEntry>::iterator it;
    if (x->debug == 22) return 0;   // xenosdebug=22: strips as before (A/B)
    if (!(ci && (st->rasterFlags & RS_TLUT)) && !(bg->fmt == 0 && bg->siz == 2)) return 0;
    if (!bg->imageW || !bg->imageH || bg->imageW > 1024 || bg->imageH > 1024 || bg->strideW < bg->imageW) return 0;
    if (bg->frameX < 0 || bg->frameY < 0 || bg->frameW <= 0 || bg->frameH <= 0 || bg->frameX + bg->frameW > 4095 ||
        bg->frameY + bg->frameH > 4095 || bg->imageX < 0 || bg->imageY < 0 || bg->imageX > 32767 || bg->imageY > 32767 ||
        bg->scaleW <= 0 || bg->scaleH <= 0 || bg->scaleW > 32767 || bg->scaleH > 32767)
        return 0;
    if (x->hdFile && x->hdOn) return 0;   // hi-res packs know the strips' textures
    if (bg->addr + rowBytes * bg->imageH > H64_RDRAM_SIZE) return 0;
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *fs = &x->fb[i];
        if (fs->valid && fs->gpuDirty && bg->addr < fs->addr + fs->width * fs->height * fs->bytes &&
            fs->addr < bg->addr + rowBytes * bg->imageH)
            return 0;
    }
    // The texels sampled (10.2 pixels * 5.10 texels a pixel / 128 = 10.5), and
    // one more for the bilinear filter, within the picture.
    s0 = bg->imageX >> 5;
    t0 = bg->imageY >> 5;
    s1 = ((bg->imageX + (s32)(((s64)bg->frameW * bg->scaleW) / 128)) >> 5) + 1;
    t1 = ((bg->imageY + (s32)(((s64)bg->frameH * bg->scaleH) / 128)) >> 5) + 1;
    if (s1 > (s32)bg->imageW - 1) s1 = (s32)bg->imageW - 1;
    if (t1 > (s32)bg->imageH - 1) t1 = (s32)bg->imageH - 1;
    if (s0 > s1 || t0 > t1) return 0;
    memset(&tb, 0, sizeof(tb));
    tb.w = (u32)(s1 - s0 + 1);
    tb.h = (u32)(t1 - t0 + 1);
    tb.ox = s0;
    tb.oy = t0;
    tb.clampS = tb.clampT = 1;
    // Key: the window's bytes, the palette, the layout.
    k[0] = 0xB6000000u | bg->fmt | bg->siz << 8 | (u32)tlutType << 16;
    k[1] = bg->addr; k[2] = bg->strideW; k[3] = tb.w; k[4] = tb.h; k[5] = (u32)s0 << 16 | (u32)t0;
    key = fnv64(0xCBF29CE484222325ull, (const u8 *)k, sizeof(k));
    for (y = 0; y < tb.h; y++)
        key = mem_hash(key, ram + bg->addr + ((u32)t0 + y) * rowBytes + (u32)s0 * bpp, tb.w * bpp);
    if (ci)
    {
        h64_rdp_tlut_argb(st, tlutType, pal);
        key = mem_hash(key, (const u8 *)pal, sizeof(pal));
    }
    it = x->textures.find(key);
    if (it != x->textures.end())
    {
        e = it->second;
        if (e.chunk >= 0) x->chunkUse[e.chunk] = x->presentCount;
    }
    else
    {
        u64 d0 = h64_prof_now(x->sys);
        u32 count = tb.w * tb.h;
        if (x->textures.size() >= MAX_TEXTURES || x->textureBytes + count * 4 > MAX_TEXTURE_BYTES)
        {
            retire_all_textures(x);
            x->stats.retires++;
        }
        if (x->decodeBuf.size() < count) x->decodeBuf.resize(count);
        for (y = 0; y < tb.h; y++)
        {
            const u8 *src = ram + bg->addr + ((u32)t0 + y) * rowBytes + (u32)s0 * bpp;
            u32 *d = &x->decodeBuf[y * tb.w];
            if (ci)
                for (xx = 0; xx < tb.w; xx++) d[xx] = pal[src[xx]];
            else
                for (xx = 0; xx < tb.w; xx++)
                {
                    u32 v = (u32)src[xx * 2] << 8 | src[xx * 2 + 1];
                    u32 r = (v >> 11) & 31, g = (v >> 6) & 31, b = (v >> 1) & 31;
                    d[xx] = ((v & 1) ? 0xFF000000u : 0) | ((r << 3) | (r >> 2)) << 16 | ((g << 3) | (g >> 2)) << 8 | ((b << 3) | (b >> 2));
                }
        }
        e.tex = NULL;
        e.w = tb.w;
        e.h = tb.h;
        e.chunk = -1;
        if (!upload_decoded(x, key, tb.w, tb.h, &e)) return 0;
        x->textures[key] = e;
        if (e.chunk >= 0) x->chunkUse[e.chunk] = x->presentCount;
        x->stats.tDecode += h64_prof_now(x->sys) - d0;
        x->stats.textureUploads++;
        x->stats.texelsDecoded += count;
    }
    // Tile 0 stands for the whole picture while the rectangle is drawn.
    tl = &st->tiles[0];
    saved = *tl;
    memset(tl, 0, sizeof(*tl));
    tl->fmt = (u8)bg->fmt;
    tl->size = (u8)bg->siz;
    tl->palette = (u8)bg->pal;
    tl->stride = rowBytes;
    tl->flags = TILE_CLAMP_S | TILE_CLAMP_T;
    tl->shi = (bg->imageW - 1) << 2;
    tl->thi = (bg->imageH - 1) << 2;
    if (bg->copy)
    {
        // As the strips: copy mode, inclusive lower-right corner, dsdx 4.0.
        w[0] = 0x24000000u | (u32)((bg->frameX + bg->frameW - 4) & 0xFFF) << 12 | (u32)((bg->frameY + bg->frameH - 4) & 0xFFF);
        w[3] = 0x10000400u;
    }
    else
    {
        w[0] = 0x24000000u | (u32)((bg->frameX + bg->frameW) & 0xFFF) << 12 | (u32)((bg->frameY + bg->frameH) & 0xFFF);
        w[3] = (u32)(bg->scaleW & 0xFFFF) << 16 | (u32)(bg->scaleH & 0xFFFF);
    }
    w[1] = (u32)(bg->frameX & 0xFFF) << 12 | (u32)(bg->frameY & 0xFFF);
    w[2] = (u32)(bg->imageX & 0xFFFF) << 16 | (u32)(bg->imageY & 0xFFFF);
    x->bgTex = e.tex;
    x->bgBind = tb;
    x->fbLoad.valid = 0;
    x->tmemGen++;
    tex_rect(x, w, 0);
    x->bgTex = NULL;
    *tl = saved;
    x->tmemGen++;
    x->stateDirty = 1;
    x->stats.bgWhole++;
    return 1;
}

// 16:9 widescreen: the viewport of the next HLE triangles (render/api.h).
static void xenos_viewport(void *user, float x0, float x1)
{
    Xenos *x = (Xenos *)user;
    x->vpGameWide = x0 > x1;   // anamorphic: the extent is x1..x0 (render/api.h)
    if (x0 > x1) { float t = x0; x0 = x1; x1 = t; }
    x->vpValid = x1 > x0;
    x->vpX0 = x0;
    x->vpX1 = x1;
}

static void xenos_background(void *user, const H64RenderBg *bg)
{
    Xenos *x = (Xenos *)user;
    u64 t0 = h64_prof_now(x->sys);
    flush_batch(x);
    x->stateDirty = 1;
    if (bg) x->bgSkip = bg_whole(x, bg);
    else if (x->bgSkip)
    {
        x->bgSkip = 0;
        x->tmemGen++;
    }
    x->stats.tRdp += h64_prof_now(x->sys) - t0;
}

static void xenos_rdp(void *user, const u64 *words, u32 count)
{
    Xenos *x = (Xenos *)user;
    u32 w[44], i, op;
    u64 t0, tStart = h64_prof_now(x->sys);
    for (i = 0; i < count && i < 22; i++)
    {
        w[i * 2] = (u32)(words[i] >> 32);
        w[i * 2 + 1] = (u32)words[i];
    }
    op = (w[0] >> 24) & 0x3F;
    if (x->bgSkip && (op == 0x24 || op == 0x33 || op == 0x34))
    {
        // A background drawn whole (bg_whole): its strips' loads and rectangles.
        x->tmemGen++;
        x->stats.tRdp += h64_prof_now(x->sys) - tStart;
        return;
    }
    if (op != 0x26 && op != 0x27 && op != 0x28 && op != 0x29 && op != 0x00)
    {
        flush_batch(x);
        x->stateDirty = 1;
        // TMEM, tiles or the TLUT mode change: the tile memos are stale.
        if (op == 0x30 || op == 0x32 || op == 0x33 || op == 0x34 || op == 0x35 || op == 0x2F || op == 0x2C) x->tmemGen++;
    }
    if (op == 0x3C) x->combineRaw = words[0];
    // Loads from a colour image the GPU drew: copied back first (palettes
    // too: Paper Mario draws its characters' shaded palette into a 16x1 image
    // and loads it with LOAD_TLUT; they were black silhouettes at night),
    // unless only rectangles sampling the image itself may use them (logged
    // instead, see loadLog).
    if (op == 0x30 || op == 0x33 || op == 0x34)
    {
        int slot = find_texture_slot(x);
        if (slot >= 0 && load_cpu_written(x, w, op)) slot = -1;
        // Profile: only full-width images are copied back (Mario Golf keeps
        // its course picture in one; its narrow strips garbled the HUD).
        if (slot >= 0 && x->sys->options.gfxCopyBackFull && x->fb[slot].width < 320) slot = -1;
        // Profile: only loads as wide as the image read its picture (Vigilante
        // 8 keeps fonts and palettes in memory once drawn into).
        if (slot >= 0 && x->sys->options.gfxCopyBackSameWidth && x->st->texWidth != x->fb[slot].width) slot = -1;
        // Profile: only loads whose texels are as big as the image's pixels
        // read its picture (StarCraft 64 keeps 8-bit map data in its 16-bit frames).
        if (slot >= 0 && x->sys->options.gfxCopyBackSameSize && (1u << x->st->texSize) >> 1 != x->fb[slot].bytes) slot = -1;
        x->tmemDataGen++;
        x->fbLoad.valid = 0;
        if (op != 0x30)
        {
            // Profile gfxScreenBlend: where the last load from the colour image itself went.
            const H64RdpState *ls = x->st;
            u32 ta = ls->texAddr & 0xFFFFFF, ca = ls->colorAddr & 0xFFFFFF, off = ls->tiles[(w[1] >> 24) & 7].offset;
            if (ls->texSize == 2 && ls->colorFmt == FB_RGBA5551 && ls->texWidth == ls->colorWidth && ta >= ca &&
                ta < ca + ls->colorWidth * 2 * 480)
                x->frameTmem = (int)off;
            else if ((int)off == x->frameTmem)
                x->frameTmem = -1;
            // ... and from the depth image's memory (the glow mask).
            u32 da = ls->depthAddr & 0xFFFFFF;
            if (ta >= da && ta < da + ls->texWidth * 2 * 64)
                x->maskTmem = (int)off;
            else if ((int)off == x->maskTmem)
                x->maskTmem = -1;
        }
        if (op != 0x30) fb_load(x, w, op == 0x33);
        u32 lo, n;
        load_range(x->st, w, op, &lo, &n);
        if (!x->loadLog.empty() && (x->st->loadRam != x->logRam || x->st->loadRamGen != x->logGen))
        {
            x->loadLog.clear();   // another task's
            memset(x->staleTmem, 0, sizeof(x->staleTmem));
            x->staleCount = 0;
        }
        if (slot >= 0 && x->fb[slot].gpuDirty && op != 0x30 && x->fbLoad.valid && x->fbLoad.slot == slot && !no_copy_back(x) &&
            x->loadLog.size() < 64 && !(x->sys->options.gfxSoftSmall && n <= 16))   // Snap's 8x8 pixels: only their lines
        {
            log_load(x, w, op, slot);
            stale_mark(x, lo, n, 1);
        }
        else
        {
            if (x->loadLog.size() >= 64) resolve_loads(x);
            if (x->debug == 9 && slot >= 0 && x->fb[slot].gpuDirty && x->debugLines < 40 && x->presentCount >= x->debugFrom)
            {
                // xenosdebug=9: why a load copies a GPU image back (three presents).
                const FbSlot *fs = &x->fb[slot];
                H64_INFO("[xenos] copy back for load %02X: image %06X width %u size %u fmt %u | slot %d addr %06X %ux%u bytes %u valid %d | "
                         "fbLoad valid %d slot %d", op, x->st->texAddr, x->st->texWidth, x->st->texSize, x->st->texFmt, slot, fs->addr,
                         fs->width, fs->height, fs->bytes, fs->valid, x->fbLoad.valid, x->fbLoad.slot);
                x->debugLines++;
            }
            if (slot >= 0) copy_back_for_load(x, slot, w, op);
            if (!x->loadLog.empty())
            {
                log_load(x, w, op, -1);
                stale_mark(x, lo, n, 0);
                if (!x->staleCount) x->loadLog.clear();   // every stale word written again: nothing to replay
            }
        }
    }
    int tiny = x->sys->options.gfxSoftTiny && x->st->scissorXhi > x->st->scissorXlo && x->st->scissorXhi - x->st->scissorXlo <= 16 * 4 &&
               x->st->scissorYhi > x->st->scissorYlo && x->st->scissorYhi - x->st->scissorYlo <= 16 * 4;
    // Profile gfxSoft8bit also takes fills of 16-bit images at most 64 wide:
    // Mario Tennis clears its 64x64 8-bit shadow image as a 64x32 16-bit
    // image, then draws the shadows into it as 8-bit.
    int smallFill = x->sys->options.gfxSoft8bit && op == 0x36 && (x->st->rasterFlags & RS_FILL) &&
                    x->st->colorFmt == FB_RGBA5551 && x->st->colorWidth && x->st->colorWidth <= 64;
    int draws = op == 0x24 || op == 0x25 || op == 0x36 || (op >= 0x08 && op <= 0x0F);
    if (draws && h64_rdp_small_image(x->sys, x->st, op))
    {
        // Profile gfxSoftSmall: small images the CPU reads (Pokemon Snap),
        // drawn whole in RDRAM: the GPU never holds them.
        u32 lo, hi;
        if (x->staleCount && (op == 0x24 || op == 0x25)) resolve_loads(x);   // copy backs put off: texels needed now
        h64_rdp_draw_small(x->sys, words, count, &lo, &hi);
        if (x->deferNotify)
        {
            if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
            else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
        }
        else
            h64_jit_notify_write(x->sys, lo, hi - lo);
        x->stats.tRdp += h64_prof_now(x->sys) - tStart;
        return;
    }
    if (x->sys->options.gfxScreenBlend && (op == 0x24 || op == 0x25))
    {
        if (skip_zimage(x))
        {
            mask_record(x, w);   // not drawn: draw_mask_screen draws it where the glow goes
            x->stats.tRdp += h64_prof_now(x->sys) - tStart;
            return;
        }
        if (mask_composite(x, w, op))
        {
            x->stats.tRdp += h64_prof_now(x->sys) - tStart;
            return;
        }
    }
    // Profile gfxSoftSprites: 16-bit images at most 64 wide (Mario Tennis's
    // line judge, drawn there with its own depth clear, then used as a
    // cut-out texture) and, with gfxSkipZImage, the sprites drawn into the
    // depth image's memory are drawn in software into memory; depth clears
    // also fill memory (sprite = 2: drawn by the GPU too).
    int sprite = 0;
    if (x->sys->options.gfxSoftSprites && draws)
    {
        if (skip_zimage(x))
        {
            // Small depth clears only (the glow mask: draw_mask_screen).
            sprite = op == 0x36 ? 2 : 0;
            // Only small depth clears (the judge's: 384 x 11): the frame's
            // whole clear stays on the GPU alone.
            if (op == 0x36)
            {
                u32 cw = (((w[0] >> 12) & 0xFFF) >> 2) - (((w[1] >> 12) & 0xFFF) >> 2) + 1;
                u32 ch = ((w[0] & 0xFFF) >> 2) - ((w[1] & 0xFFF) >> 2) + 1;
                if (cw * ch > 8192) sprite = 0;
            }
        }
        // Triangles and fills only: the rectangles it draws into its 32-wide
        // image copy pieces of the frame (memory without copy-backs), ~130 a
        // frame for nothing.
        else if (x->st->colorFmt == FB_RGBA5551 && x->st->colorWidth && x->st->colorWidth <= 64 && op != 0x24 && op != 0x25)
            sprite = 1;
    }
    if ((op == 0x24 || op == 0x25 || (op >= 0x08 && op <= 0x0F)) && skip_zimage(x) && !sprite)
    {
        x->stats.tRdp += h64_prof_now(x->sys) - tStart;
        return;   // profile gfxSkipZImage: not drawn (skip_zimage)
    }
    if (((x->sys->options.gfxSoft8bit && x->st->colorFmt == FB_I8) || tiny || smallFill || sprite) && draws)
    {
        // (Profile gfxSoftTiny: the same for drawing within a scissor of at
        // most 16x16 pixels: Paper Mario draws each shaded palette as a 16x1
        // rectangle into its scratch image, then loads it as a TLUT.)
        // Profile gfxSoft8bit: drawing into an 8-bit colour image is done by
        // the software RDP, in the job's snapshot (where this job's loads
        // read) and in RDRAM (later jobs); the GPU never holds the image, so
        // loads of it copy nothing back. Yoshi's Story redraws its scenery
        // tiles so each frame while Yoshi moves.
        H64RdpState *st = x->sys->rdpState;
        u32 lo = st->colorAddr & 0xFFFFFF, hi = lo + (st->colorWidth ? st->colorWidth : 320) * (tiny || sprite ? (st->scissorYhi >> 2) + 1 : 240) *
                                               (st->colorFmt == FB_RGBA8888 ? 4 : st->colorFmt >= FB_RGBA5551 ? 2 : 1);
        t0 = h64_prof_now(x->sys);
        st->softDraw = 1;
        st->drawRam = (u8 *)st->loadRam;
        st->drawRam2 = st->loadRam ? x->sys->rdram : NULL;
        if (!h64_rdp_fill8_fast(x->sys, words, count))   // a whole-image fill: bytes, not the pixel pipeline
        {
            // No depth test or update: the depth image is the GPU's (EDRAM),
            // memory holds an old one. Banjo-Tooie draws Banjo's shadow with
            // a decal depth test: tested against that, it came out as
            // scattered dots instead of his silhouette.
            // (Profile gfxSoftSprites: a small image's own depth clear is in
            // memory, so its depth test is kept; not in the depth image itself.)
            u32 db = st->depthBlendFlags;
            if (!tiny && !(sprite && !skip_zimage(x))) st->depthBlendFlags &= ~(u32)(DB_DEPTH_TEST | DB_DEPTH_UPDATE);
            h64_rdp_command(x->sys, words, count);
            st->depthBlendFlags = db;
        }
        st->softDraw = 0;
        st->drawRam = st->drawRam2 = NULL;
        if (hi > H64_RDRAM_SIZE) hi = H64_RDRAM_SIZE;
        if (x->deferNotify)
        {
            if (x->pendingHi <= x->pendingLo) { x->pendingLo = lo; x->pendingHi = hi; }
            else { if (lo < x->pendingLo) x->pendingLo = lo; if (hi > x->pendingHi) x->pendingHi = hi; }
        }
        else
            h64_jit_notify_write(x->sys, lo, hi - lo);
        x->stats.tState += h64_prof_now(x->sys) - t0;
        // A small 16-bit fill also clears the GPU's image as before (the
        // game may draw there with the GPU too).
        if ((!smallFill && sprite != 2) || x->debug == 21)   // xenosdebug=21: software only (measure)
        {
            x->stats.tRdp += h64_prof_now(x->sys) - tStart;
            return;
        }
    }
    // State and TMEM: the software RDP (state only).
    t0 = h64_prof_now(x->sys);
    h64_rdp_command(x->sys, words, count);
    x->stats.tState += h64_prof_now(x->sys) - t0;
    if (op == 0x30 || op == 0x33 || op == 0x34) x->stats.tLoads += h64_prof_now(x->sys) - t0;
    switch (op)
    {
    case 0x24: if (!rdram_copy_rect(x, w)) tex_rect(x, w, 0); break;
    case 0x25: tex_rect(x, w, 1); break;
    case 0x36:
        if (x->st->rasterFlags & RS_FILL) fill_rect(x, w);
        else
        {
            // A combined rectangle: drawn as an untextured rect.
            u32 r[4];
            r[0] = w[0]; r[1] = w[1]; r[2] = 0; r[3] = 0;
            tex_rect(x, r, 0);
        }
        break;
    case 0x29:
        if (x->sys->options.gfxFrameToRdram && x->curSlot >= 0) frame_to_rdram(x, x->curSlot);
        break;
    default:
        if (op >= 0x08 && op <= 0x0F) raw_triangle(x, w, op);
        break;
    }
    x->stats.tRdp += h64_prof_now(x->sys) - tStart;
}

// ---------------------------------------------------------------- presentation
// Decodes an RDRAM colour image into one of the two CPU frame textures.
static IDirect3DTexture9 *upload_rdram(Xenos *x, u32 origin, u32 width, int bpp32)
{
    return upload_mem(x, x->sys->rdram, origin, width, bpp32);
}

// An image in `ram` (RDRAM or a job's snapshot) as a texture.
static IDirect3DTexture9 *upload_mem(Xenos *x, const u8 *ram, u32 origin, u32 width, int bpp32)
{
    IDirect3DTexture9 *tex = x->cpuFb[x->cpuFbNext];
    D3DLOCKED_RECT lr;
    u32 h = fb_height(x, width), y, xx;
    x->cpuFbNext ^= 1;
    if (!tex || width == 0 || width > RT_WIDTH) return NULL;
    tex->BlockUntilNotBusy();
    if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return NULL;
    for (y = 0; y < h && y < RT_HEIGHT; y++)
    {
        u32 *row = (u32 *)((u8 *)lr.pBits + y * lr.Pitch);
        for (xx = 0; xx < width; xx++)
        {
            u32 a = origin + (y * width + xx) * (bpp32 ? 4 : 2), c;
            if (a + 4 > H64_RDRAM_SIZE) { row[xx] = 0; continue; }
            if (bpp32)
            {
                c = h64_load_be32(ram + a);
                row[xx] = 0xFF000000u | (c >> 8);
            }
            else
            {
                u32 p = h64_load_be16(ram + a), R = (p >> 11) & 31, G = (p >> 6) & 31, B = (p >> 1) & 31;
                row[xx] = 0xFF000000u | ((R << 3 | R >> 2) << 16) | ((G << 3 | G >> 2) << 8) | (B << 3 | B >> 2);
            }
        }
    }
    tex->UnlockRect(0);
    return tex;
}

// Profile gfxCpuSprites: the pixels of the 16-bit frame on screen that the
// CPU changed in RDRAM since its graphics task was parsed (H64System.cpuSprite),
// drawn over the GPU's picture with the N64's pixel size. Dr. Mario draws its
// thrown capsules into the frame with the CPU once the RDP is done: the GPU's
// picture never had them (the capsule vanished from Mario's hand and appeared
// in the bottle).
static void cpu_sprite_overlay(Xenos *x, const u32 *vi, u32 origin, u32 width)
{
    const H64CpuSprite *c = 0;
    const u8 *ram = x->sys->rdram;
    IDirect3DTexture9 *tex;
    D3DLOCKED_RECT lr;
    DisplayQuad q;
    ViGeom g;
    u32 k, y, xx, h, rowBytes = width * 2, first = 0xFFFFFFFFu;
    for (k = 0; k < 4; k++)
    {
        const H64CpuSprite *s = &x->sys->cpuSprite[k];
        if (s->bytes && s->data && origin >= s->addr && origin < s->addr + s->bytes) c = s;
    }
    if (!c || !width || width > 640) return;
    h = (c->addr + c->bytes - origin) / rowBytes;
    if (h > 480) h = 480;
    for (y = 0; y < h && first == 0xFFFFFFFFu; y++)
        if (memcmp(ram + origin + y * rowBytes, c->data + (origin - c->addr) + y * rowBytes, rowBytes)) first = y;
    if (first == 0xFFFFFFFFu) return;   // the CPU drew nothing: the usual case
    tex = x->cpuFb[x->cpuFbNext];
    x->cpuFbNext ^= 1;
    if (!tex) return;
    tex->BlockUntilNotBusy();
    if (FAILED(tex->LockRect(0, &lr, NULL, 0))) return;
    for (y = 0; y < h; y++)
    {
        u32 *row = (u32 *)((u8 *)lr.pBits + y * lr.Pitch);
        const u8 *now = ram + origin + y * rowBytes, *was = c->data + (origin - c->addr) + y * rowBytes;
        if (y < first || !memcmp(now, was, rowBytes))
        {
            memset(row, 0, width * 4);
            continue;
        }
        for (xx = 0; xx < width; xx++)
        {
            u32 p = h64_load_be16(now + xx * 2), R, G, B;
            if (p == h64_load_be16(was + xx * 2)) { row[xx] = 0; continue; }
            R = (p >> 11) & 31; G = (p >> 6) & 31; B = (p >> 1) & 31;
            row[xx] = 0xFF000000u | ((R << 3 | R >> 2) << 16) | ((G << 3 | G >> 2) << 8) | (B << 3 | B >> 2);
        }
    }
    tex->UnlockRect(0);
    x->stats.cpuSprites++;
    // As show_rdram_frame places an RDRAM frame, blended, texel for texel.
    display_quad(x, vi_geometry(vi, &g) ? &g : NULL, 0.0f, 0.0f, 1.0f / RT_WIDTH, 1.0f / RT_HEIGHT, width, h, &q);
    {
        XVtx v[4];
        float cst[4];
        int i;
        cst[0] = 2.0f / q.bw; cst[1] = -2.0f / q.bh; cst[2] = 0; cst[3] = 0;
        for (i = 0; i < 4; i++)
        {
            v[i].x = q.px0 + ((i & 1) ? q.pw : 0.0f);
            v[i].y = q.py0 + ((i & 2) ? q.ph : 0.0f);
            v[i].z = 0;
            v[i].w = 1;
            v[i].col[0] = v[i].col[1] = v[i].col[2] = v[i].col[3] = 1.0f;
            v[i].u0 = (i & 1) ? q.u1 : q.u0;
            v[i].v0 = (i & 2) ? q.v1 : q.v0;
            v[i].u1 = v[i].v1 = 0;
        }
        x->dev->SetVertexShaderConstantF(0, cst, 1);
        x->dev->SetPixelShader(x->psCopy);
        x->dev->SetTexture(0, tex);
        x->dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        x->dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        x->dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        x->dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        x->dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        x->dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        x->dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(XVtx));
        x->dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        x->dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        x->dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    }
}

static void show_rdram_frame(Xenos *x, const u32 *vi, u32 origin, u32 width, int bpp32)
{
    u32 h = fb_height(x, width);
    ViGeom g;
    IDirect3DTexture9 *tex = upload_rdram(x, origin, width, bpp32);
    if (!tex) return;
    // A picture the CPU wrote (movies): 4:3 with pillarbox sides in 16:9.
    x->shownPillar = x->aspect == 1 && x->pillarMode != 2;
    // The upload starts at the origin: no offset.
    draw_display(x, tex, vi_geometry(vi, &g) ? &g : NULL, 0.0f, 0.0f, 1.0f / RT_WIDTH, 1.0f / RT_HEIGHT, width, h);
    x->shown = tex;
    x->shownTiled = 0;
    x->shownU = (float)width / RT_WIDTH;
    x->shownV = (float)h / RT_HEIGHT;
}

void h64_xenos_present(H64Renderer *r)
{
    h64_xenos_present_vi(r, X(r)->sys->vi.regs);
}

void h64_xenos_hd_stats(H64Renderer *r, u32 *hits, u32 *noKey, u32 *size, u32 *loads, u32 *mb)
{
    Xenos *x = X(r);
    *hits = x->hdHits; *noKey = x->hdNoKey; *size = x->hdSize; *loads = x->hdLoads; *mb = x->hdBytes >> 20;
}

void h64_xenos_hd_times(H64Renderer *r, u64 *total, u64 *longest, u32 *overBudget)
{
    Xenos *x = X(r);
    *total = x->hdLoadTicks; *longest = x->hdLoadMax; *overBudget = x->hdFull;
    x->hdLoadMax = 0;
}

void h64_xenos_hd_more(H64Renderer *r, u64 *readTicks, u32 *evicted, u32 *waiting)
{
    Xenos *x = X(r);
    EnterCriticalSection(&x->hdLock);
    *readTicks = x->hdReadTicks;
    *waiting = (u32)(x->hdReq.size() + x->hdDone.size());
    LeaveCriticalSection(&x->hdLock);
    *evicted = x->hdEvicted;
}

// Opens a hi-res texture pack (.h64hd): its index stays in memory, the
// pictures are read when first used, up to budgetMB of them. Returns the
// number of pictures (0: none, the file is not a pack, or it is unreadable).
u32 h64_xenos_set_hd_pack(H64Renderer *r, const char *path, u32 budgetMB)
{
    Xenos *x = X(r);
    u8 head[H64HD_HEADER_BYTES];
    u32 count, indexOff, i;
    std::vector<u8> idx;
    if (x->hdFile) return (u32)x->hdIndex.size();
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fread(head, 1, sizeof(head), f) != sizeof(head) || memcmp(head, H64HD_MAGIC, 8) || h64_load_be32(head + 8) != H64HD_VERSION)
    {
        H64_WARN("[hd] %s is not a Harissa64 HD pack (version %u)", path, H64HD_VERSION);
        fclose(f);
        return 0;
    }
    count = h64_load_be32(head + 12);
    indexOff = h64_load_be32(head + 16);
    if (!count || count > 1000000) { fclose(f); return 0; }
    idx.resize((size_t)count * H64HD_ENTRY_BYTES);
    if (fseek(f, (long)indexOff, SEEK_SET) || fread(&idx[0], 1, idx.size(), f) != idx.size()) { fclose(f); return 0; }
    x->hdIndex.resize(count);
    for (i = 0; i < count; i++)
    {
        const u8 *p = &idx[(size_t)i * H64HD_ENTRY_BYTES];
        H64HdEntry &e = x->hdIndex[i];
        e.texCrc = h64_load_be32(p);
        e.palCrc = h64_load_be32(p + 4);
        e.fmt = p[8]; e.size = p[9]; e.flags = p[10]; e.dxt = p[11];
        e.width = h64_load_be16(p + 12);
        e.height = h64_load_be16(p + 14);
        e.mips = p[16];
        e.offset = h64_load_be32(p + 20);
        e.bytes = h64_load_be32(p + 24);
    }
    x->hdTex.assign(count, (IDirect3DTexture9 *)NULL);
    x->hdState.assign(count, (u8)HD_NONE);
    x->hdUse.assign(count, 0u);
    x->hdMap.clear();
    x->hdBudget = (budgetMB ? budgetMB : 96) << 20;
    x->hdFile = f;
    strncpy(x->hdPath, path, sizeof(x->hdPath) - 1);
    x->hdPath[sizeof(x->hdPath) - 1] = 0;
    InitializeCriticalSection(&x->hdLock);
    x->hdWake = CreateEvent(NULL, FALSE, FALSE, NULL);
    x->hdQuit = 0;
    x->hdThread = CreateThread(NULL, 64 * 1024, hd_thread, x, CREATE_SUSPENDED, NULL);
    if (x->hdThread)
    {
        XSetThreadProcessor(x->hdThread, 3);   // (0 CPU, 2 graphics, 4 audio, 5 parse + log)
        ResumeThread(x->hdThread);
    }
    H64_INFO("[hd] %s: %u pictures, budget %u MB", path, count, x->hdBudget >> 20);
    return count;
}

// Profile gfxFrameReuse: whether the GPU drew a frame in the last few presents
// (the game draws with the RDP now, not with the CPU).
static int frame_drawn_lately(const Xenos *x)
{
    u32 i;
    for (i = 0; i < FB_SLOTS; i++)
        if (x->fb[i].valid && x->fb[i].tex && x->presentCount - x->fb[i].drawnAt <= 8) return 1;
    return 0;
}

void h64_xenos_present_vi(H64Renderer *r, const u32 *vi)
{
    Xenos *x = X(r);
    flush_batch(x);
    x->stateDirty = 1;
    // Smart HUD: a game drawing every frame into the same image makes its groups every few presents.
    if (++x->hudPresents >= 3) ws_frame_end(x);
    u32 origin = vi[1] & 0xFFFFFF, width = vi[2] & 0xFFF, type = vi[0] & 3, i;
    x->viGamma = (vi[0] & 8) != 0;
    int found = -1;
    if (x->curSlot >= 0 && x->targetBound) resolve_current(x);
    // The image holding the origin that starts closest to it (the most recently
    // drawn one at equal addresses): another image's guessed extent can cover
    // it too. DK64's stale 640x480 intro buffers span its 320x240 ones; the
    // first match showed a black frame every other game frame. Conker's
    // buffers are closer than a guessed 240 lines: the most recently drawn
    // one, which covered the other, gave the same black frames.
    // Only images of the VI's pixel size: Resident Evil 2's intro video, 32-bit
    // pixels the CPU writes, lies where a 16-bit logo frame was drawn earlier,
    // and the old frame (black) was shown instead of RDRAM.
    for (i = 0; i < FB_SLOTS; i++)
    {
        const FbSlot *s = &x->fb[i];
        if (s->valid && s->tex && s->bytes == (type == 3 ? 4u : 2u) && origin >= s->addr &&
            origin < s->addr + s->width * s->height * s->bytes &&
            (found < 0 || s->addr > x->fb[found].addr ||
             (s->addr == x->fb[found].addr && s->lastUse > x->fb[found].lastUse)))
            found = (int)i;
    }
    if (x->sys->options.gfxViLineStart && found >= 0)
    {
        // Profile gfxViLineStart: the slot where the origin starts a line (the
        // nearest such start); the closest start may put it mid-line.
        int best = -1;
        for (i = 0; i < FB_SLOTS; i++)
        {
            const FbSlot *s = &x->fb[i];
            u32 stride = s->width * s->bytes;
            if (s->valid && s->tex && stride && s->bytes == (type == 3 ? 4u : 2u) && origin >= s->addr &&
                origin < s->addr + stride * s->height && (origin - s->addr) % stride == 0 &&
                (best < 0 || s->addr > x->fb[best].addr))
                best = (int)i;
        }
        if (best >= 0) found = best;
    }
    if (x->sys->options.gfxSlotByWidth && found >= 0 && x->fb[found].width != width)
    {
        // Profile gfxSlotByWidth: at the same address, the image as wide as the VI line.
        for (i = 0; i < FB_SLOTS; i++)
        {
            const FbSlot *s = &x->fb[i];
            if (s->valid && s->tex && s->addr == x->fb[found].addr && s->width == width) { found = (int)i; break; }
        }
    }
    if (x->sys->options.gfxKeepShown && found < 0 && x->shownSlot >= 0 && x->fb[x->shownSlot].valid && x->fb[x->shownSlot].tex)
    {
        // Profile gfxKeepShown: the VI went to an image no frame slot holds,
        // one the CPU fills by copying the frame on screen (Fighting Force's
        // loading screens: noise, as that frame is only on the GPU). The
        // frame on screen stays, which is what the copy shows.
        found = x->shownSlot;
        origin = x->shownOrigin;
    }
    if (x->sys->options.gfxNoOldFrame && found >= 0 && x->shownSlot >= 0 && found != x->shownSlot &&
        x->fb[x->shownSlot].valid && x->fb[x->shownSlot].tex &&
        x->fb[found].drawnAt < x->fb[x->shownSlot].drawnAt && x->fb[x->shownSlot].drawnAt - x->fb[found].drawnAt <= 8)
    {
        // Profile gfxNoOldFrame: the VI went to a buffer whose new frame the
        // graphics worker has not drawn yet (it renders a little after the
        // CPU): its content is older than the frame on screen. The frame on
        // screen stays one more VI, as a 30 FPS game shows each frame twice.
        // A frame drawn long ago (a still menu) is shown as asked.
        origin = x->fb[x->shownSlot].addr + (origin - x->fb[found].addr);
        found = x->shownSlot;
    }
    if (x->debug == 7 && x->presentCount >= 600 && x->presentCount < 1000)
    {
        // xenosdebug=7: every present for a moment (frames shown out of order).
        u64 now = h64_prof_now(x->sys);
        H64_INFO("[xenos] present %u: origin %06X -> slot %d (addr %06X, last drawn at present %u, use %u), cur slot %d, vi %u, dt %u, vi regs %08X %08X %08X %08X %08X",
                 x->presentCount, origin, found, found >= 0 ? x->fb[found].addr : 0, found >= 0 ? x->fb[found].drawnAt : 0,
                 found >= 0 ? x->fb[found].lastUse : 0, x->curSlot, x->sys->vi.frames, (u32)(now - x->dbgPresentT), vi[9], vi[10], vi[12], vi[13], vi[2]);
        x->dbgPresentT = now;
    }
    if (x->debug == 15 && (x->presentCount % 60) == 0)
    {
        H64_INFO("[xenos] depth: %u triangles, %u with prim depth (last %08X), %u with a vertex at z >= 32767, vertex z %.1f..%.1f, "
                 "z source prim %d, z image %06X",
                 x->dzTris, x->dzPrim, x->dzLastPrim, x->dzHigh, x->dzMin, x->dzMax, x->st->usePrimDepth, x->st->depthAddr & 0xFFFFFF);
        x->dzTris = x->dzPrim = x->dzHigh = 0;
    }
    if (x->debug == 6 && (x->presentCount % 60) == 0)
    {
        // xenosdebug=6: what the VI shows, once a second.
        H64_INFO("[xenos] VI origin %06X width %u type %u -> slot %d", origin, width, type, found);
        for (i = 0; i < FB_SLOTS; i++)
            if (x->fb[i].tex)
                H64_INFO("[xenos]   slot %u: addr %06X %ux%u bytes %u valid %d drawnH %u lastUse %u", i, x->fb[i].addr, x->fb[i].width,
                         x->fb[i].height, x->fb[i].bytes, x->fb[i].valid, x->fb[i].drawnH, x->fb[i].lastUse);
    }
    if (x->sys->options.gfxFrameToRdram && !x->st->loadRam)
    {
        // The picture shown, or else the last one drawn: Castlevania copies
        // its frame with the CPU into another image the VI then shows (the
        // book's page turns: noise without).
        int src = found;
        if (src < 0)
            for (i = 0; i < FB_SLOTS; i++)
                if (x->fb[i].valid && x->fb[i].tex && x->fb[i].gpuDirty && (src < 0 || x->fb[i].lastUse > x->fb[src].lastUse)) src = (int)i;
        if (src >= 0 && x->fb[src].gpuDirty)
        {
        // Profile: the picture shown goes back to RDRAM, where the CPU reads it
        // (Castlevania's magnifying glass on the character select enlarges
        // what is on screen; it showed an empty frame).
            u64 t0 = h64_prof_now(x->sys);
            copy_back(x, src);
            x->stats.tCopyBack += h64_prof_now(x->sys) - t0;
        }
    }
    x->dev->SetRenderTarget(0, x->backBuffer);
    x->dev->SetDepthStencilSurface(NULL);
    x->targetBound = 0;
    x->dev->Clear(0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    x->edramOwner = -1;   // the back buffer shares the N64 target's EDRAM tiles (EDRAM_N64_COLOR)
    if (type < 2)
        ;
    else if (found >= 0)
    {
        const FbSlot *fs = &x->fb[found];
        ViGeom g;
        u32 bpr = (fs->width ? fs->width : 320) * (fs->bytes ? fs->bytes : 2), off = origin - fs->addr;
        float oy = (float)(off / bpr), ox = (float)((off % bpr) / (fs->bytes ? fs->bytes : 2));
        int haveGeom = vi_geometry(vi, &g);
        // The VI reads memory line after line: an origin in the second half
        // of a line is the next line, a few pixels to the left. Resident
        // Evil 2's origin is 324 pixels into its 328-pixel lines; read from
        // pixel 324 of one line, the picture became horizontal streaks.
        if (fs->width && ox > fs->width / 2) { ox -= (float)fs->width; oy += 1.0f; }
        if (haveGeom && fs->width && width > fs->width && width % fs->width == 0)
        {
            // The VI's line stride is several image lines (DK64's interlaced
            // 640x480 intro: VI width 1280, each field every other line): its
            // lines step that many lines of the image. Shown one line per VI
            // line, the top half of the picture filled the screen and the
            // logos sat at the bottom.
            float k = (float)(width / fs->width);
            g.sy0 *= k;
            g.sy1 *= k;
        }
        if (haveGeom && g.serrate) oy = (float)((u32)oy & ~1u);   // interlaced: both fields are in the image
        // 16:9: a frame not drawn wide (pillarboxed, or an image narrower than the
        // VI's scan, as Resident Evil 2's 328-pixel rooms) is shown 4:3 with
        // sides, never stretched (its rooms and characters stretched otherwise).
        x->shownPillar = (fs->pillar || (!fs->wide && x->pillarMode != 2)) && x->aspect == 1;
        draw_display(x, fs->showFront && fs->front ? fs->front : fs->tex, haveGeom ? &g : NULL, ox, oy,
                     x->uMax / (fs->width ? fs->width : 320), x->vMax / (fs->height ? fs->height : 240), fs->width, fs->height);
        if (x->sys->options.gfxCpuSprites && fs->bytes == 2) cpu_sprite_overlay(x, vi, origin, width);
        x->shown = fs->showFront && fs->front ? fs->front : fs->tex;
        x->shownU = x->uMax;
        x->shownV = x->vMax;
        x->shownTiled = 1;
    }
    else if (x->sys->options.gfxFrameReuse && frame_drawn_lately(x))
        ;   // the frames' memory is not their picture (8-bit data): black for the field or two before the GPU has this one
    else if (x->drewFrame || ++x->blankPresents > 600)
    {
        if (x->sys->options.gfxNoOldFrame && x->loadHold)
        {
            // Profile gfxNoOldFrame after a state load: the game flips the VI
            // between its two buffers while it draws nothing (Top Gear Rally
            // 2 paused); the picture first shown stays until it draws again.
            if (!x->loadOrigin) x->loadOrigin = origin;
            origin = x->loadOrigin;
        }
        show_rdram_frame(x, vi, origin, width, type == 3);
    }
    // else: at boot the VI often shows RDRAM the game still uses for other data
    // (noise); stay black until the RDP draws a frame, or for 600 VIs at most
    // (games that draw their first images with the CPU; DK64 draws its first
    // frame after more than 300: a second of noise at boot).
    {
        // The VI moved to another image: the slots it left show their newest picture again.
        u32 k;
        for (k = 0; k < FB_SLOTS; k++)
            if ((int)k != found) x->fb[k].showFront = 0;
        x->shownSlot = found;
        x->shownOrigin = origin;
    }
    deflicker_pass(x);
    if (x->overlay)
    {
        // The front end draws with its own shaders, declaration and texture:
        // the renderer's are bound again (they are set only once otherwise).
        x->overlay(x->overlayUser, x->dev);
        x->dev->SetVertexDeclaration(x->decl);
        x->dev->SetVertexShader(x->vs);
        x->dev->SetTexture(0, x->dummy);
        x->dev->SetTexture(1, x->dummy);
    }
    if (x->vsyncSet != x->vsync)
    {
        // V-Sync: a frame on time waits for the TV's refresh (no tearing); a
        // late one goes at once (adaptive: a tear on that frame only). With
        // late frames held to the next refresh (vsync=2: only within the top
        // 10 % of the scan), a game a little under 60 dropped to 30: Mario
        // Tennis's busy moments 27-43 VI/s, 52-60 in 2.0.1 (no V-Sync).
        x->dev->SetRenderState(D3DRS_PRESENTINTERVAL, x->vsync ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE);
        x->dev->SetRenderState(D3DRS_PRESENTIMMEDIATETHRESHOLD, x->vsync == 2 ? 10 : 100);
        x->vsyncSet = x->vsync;
    }
    x->dev->Present(NULL, NULL, NULL, NULL);
    x->presentFence[x->presentCount & 7] = x->dev->InsertFence();   // the end of frame presentCount
    x->presentFenceSet |= 1u << (x->presentCount & 7);
    x->stats.presents++;
    x->presentCount++;
    hd_pump(x);
    // The next draw rebinds the N64 target and restores its content.
    x->curSlot = -1;
}

void h64_xenos_set_overlay(H64Renderer *r, void (*fn)(void *user, IDirect3DDevice9 *dev), void *user)
{
    Xenos *x = X(r);
    x->overlay = fn;
    x->overlayUser = user;
}

// ---------------------------------------------------------------- creation
static IDirect3DTexture9 *make_dummy(IDirect3DDevice9 *dev)
{
    IDirect3DTexture9 *t = NULL;
    D3DLOCKED_RECT lr;
    int y;
    if (FAILED(dev->CreateTexture(4, 4, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &t, NULL)) || !t) return NULL;
    if (SUCCEEDED(t->LockRect(0, &lr, NULL, 0)))
    {
        for (y = 0; y < 4; y++) memset((u8 *)lr.pBits + y * lr.Pitch, 0xFF, 16);
        t->UnlockRect(0);
    }
    return t;
}

H64Renderer *h64_xenos_create(H64System *sys, IDirect3DDevice9 *dev)
{
    static const D3DVERTEXELEMENT9 decl[] = {
        { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
        { 0, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END()
    };
    D3DSURFACE_PARAMETERS sp;
    Xenos *x = new Xenos;
    int i;
    x->api.user = x;
    x->api.rdp = xenos_rdp;
    x->api.triangle = xenos_triangle;
    x->api.reset = xenos_reset;
    x->api.background = xenos_background;
    x->api.viewport = xenos_viewport;
    x->vpValid = 0;
    x->vpX0 = x->vpX1 = 0.0f;
    x->hud = 0;
    x->hudN = x->hudGN = 0;
    x->hudSlot = -1;
    x->hudPresents = 0;
    x->pillarMode = 0;
    x->wsCand = x->frameNarrowed = x->frameGameWide = x->gameWideHold = x->vpGameWide = x->pillarHold = x->shownPillar = 0;
    x->frameBdRows = 0.0f;
    for (i = 0; i < FB_SLOTS; i++) x->fb[i].pillar = x->fb[i].wide = 0;
    x->bgTex = NULL;
    x->bgSkip = 0;
    x->sys = sys;
    x->dev = dev;
    sys->options.rdpStateOnly = 1;
    x->st = h64_rdp_state(sys);
    x->combineRaw = 0;
    x->screenBlend = 0;
    x->frameTmem = -1;
    x->maskValid = 0;
    x->maskSt = x->maskTmp = NULL;
    x->maskTmem = -1;
    x->forceScreen = 0;
    x->curLevels = x->batchLevels = 1;
    x->mipWarned = 0;
    x->mipRejectLogs = 0;
    x->mipBytes = 0;
    memset(&x->mipMemo, 0, sizeof(x->mipMemo));
    x->mipMemo.gen = 0xFFFFFFFFu;
    x->textureBytes = 0;
    x->poolBytes = 0;
    x->retires = 0;
    x->presentCount = 0;
    x->tallW = x->tallH = 0;
    x->arenaHead = 0;
    {
        u32 c;
        for (c = 0; c < ARENA_CHUNKS; c++) x->chunkUse[c] = 0xFFFFFFFFu;
        x->presentFenceSet = 0;
        x->lookupChunk = -1;
    }
    x->arena = (u8 *)XPhysicalAlloc(ARENA_BYTES, MAXULONG_PTR, 4096, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!x->arena) H64_WARN("[xenos] no texture arena (%u MB): CreateTexture for every texture", ARENA_BYTES >> 20);
    x->stateDirty = 1;
    x->batchFlags = x->batchTile = 0xFFFFFFFF;
    x->tmemGen = 1;
    x->tmemDataGen = 0;
    memset(x->staleTmem, 0, sizeof(x->staleTmem));
    x->staleCount = 0;
    x->ramCopyLo = x->ramCopyHi = x->ramCopyGen = 0;
    x->zCopyLo = x->zCopyHi = 0;
    x->zUp[0] = x->zUp[1] = NULL;
    x->zUpNext = 0;
    x->psDepthUp = NULL;
    x->freshGen = x->freshUsed = 0;
    x->ramShadow = NULL;
    memset(&x->fbLoad, 0, sizeof(x->fbLoad));
    x->fbTex = NULL;
    x->usesT1 = 1;
    memset(x->memo, 0, sizeof(x->memo));
    x->batchN = 0;
    x->curSlot = -1;
    x->edramOwner = -1;
    x->edramDepthAddr = 0xFFFFFFFFu;
    x->decalStencil = 0;
    x->stencilRef = 0;
    x->shownSlot = -1;
    x->drewFrame = 0;
    x->lastTexKey = 0;
    x->hdFile = NULL;
    x->hdBytes = 0;
    x->hdBudget = 96u << 20;
    x->hdBound = 0;
    x->hdOn = 1;
    x->hdHits = x->hdNoKey = x->hdSize = x->hdLoads = x->hdFull = x->hdEvicted = 0;
    x->hdThread = x->hdWake = NULL;
    x->hdQuit = 0;
    x->hdInFlight = 0;
    x->hdReadTicks = 0;
    x->hdRefused = 0;
    x->hdPath[0] = 0;
    x->hdLoadTicks = x->hdLoadMax = 0;
    x->blankPresents = 0;
    x->loadHold = 0;
    x->loadOrigin = 0;
    x->overlay = NULL;
    x->overlayUser = NULL;
    x->copyBacks = 0;
    x->useCounter = 0;
    x->debug = 0;
    x->targetBound = 0;
    x->cpuFbNext = 0;
    x->shown = NULL;
    x->shownU = x->shownV = 0;
    memset(&x->stats, 0, sizeof(x->stats));
    memset(x->fb, 0, sizeof(x->fb));

    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &x->backBuffer);
    memset(&sp, 0, sizeof(sp));
    sp.Base = EDRAM_N64_COLOR;
    sp.HierarchicalZBase = 0xFFFFFFFF;
    dev->CreateRenderTarget(RT_WIDTH, RT_HEIGHT, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &x->n64Color, &sp);
    sp.Base = EDRAM_N64_DEPTH;
    sp.HierarchicalZBase = 0;
    dev->CreateDepthStencilSurface(RT_WIDTH, RT_HEIGHT, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &x->n64Depth, &sp);
    sp.Base = EDRAM_READBACK;
    sp.HierarchicalZBase = 0xFFFFFFFF;
    x->rbSurf = NULL;
    x->rbTex = NULL;
    x->shotTex = NULL;
    if (FAILED(dev->CreateRenderTarget(RB_WIDTH, RB_HEIGHT, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &x->rbSurf, &sp))) x->rbSurf = NULL;
    if (FAILED(dev->CreateTexture(RB_WIDTH, RB_HEIGHT, 1, D3DUSAGE_CPU_CACHED_MEMORY, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &x->rbTex, NULL)))
        x->rbTex = NULL;
    dev->CreateVertexDeclaration(decl, &x->decl);
    x->vs = compile_vs(dev, s_vsSource);
    x->psCopy = compile_ps(dev, s_psCopySource);
    x->psAmbient = compile_ps(dev, s_psAmbientSource);
    x->psMix = compile_ps(dev, s_psMixSource);
    x->deflicker = x->dfCur = x->dfValid = 0;
    x->dfTex[0] = x->dfTex[1] = NULL;
    x->psSmooth = compile_ps(dev, s_psSmoothSource);
    x->smooth = 1;
    x->scale = 3;
    x->rtW = 960;
    x->rtH = 720;
    x->uMax = (float)x->rtW / RT_WIDTH;
    x->vMax = (float)x->rtH / RT_HEIGHT;
    x->texFilter = 1;
    x->sharpen = x->blur = x->screen = x->aspect = x->wsMain = 0;
    x->brightness = x->viGamma = 0;
    x->vsync = 0;
    x->vsyncSet = -1;
    x->deferNotify = 0;
    x->pendingLo = x->pendingHi = 0;
    x->psFill = compile_ps(dev, s_psFillSource);
    x->psFallback = compile_ps(dev, s_psFallbackSource);
    x->psDepthUp = compile_ps(dev, s_psDepthUpSource);
    x->dummy = make_dummy(dev);
    for (i = 0; i < 2; i++)
        if (FAILED(dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &x->cpuFb[i], NULL)))
            x->cpuFb[i] = NULL;
    // Frame textures are tiled: Resolve writes the tiled layout, and the GPU
    // reads them back the same way (a linear destination came out scrambled).
    for (i = 0; i < FB_SLOTS; i++)
        if (FAILED(dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &x->fb[i].tex, NULL)))
            x->fb[i].tex = NULL;
    if (!x->n64Color || !x->n64Depth || !x->decl || !x->vs || !x->psCopy || !x->psFill || !x->psFallback || !x->dummy)
    {
        H64_ERROR("[xenos] initialisation failed (target %p depth %p decl %p vs %p ps %p/%p)", (void *)x->n64Color,
                  (void *)x->n64Depth, (void *)x->decl, (void *)x->vs, (void *)x->psCopy, (void *)x->psFill);
        delete x;
        return NULL;
    }
    dev->SetVertexDeclaration(x->decl);
    dev->SetVertexShader(x->vs);
    dev->SetTexture(0, x->dummy);
    dev->SetTexture(1, x->dummy);
    dev->SetRenderState(D3DRS_HALFPIXELOFFSET, TRUE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    H64_INFO("[xenos] renderer ready (EDRAM target %ux%u)", RT_WIDTH, RT_HEIGHT);
    return &x->api;
}

void h64_xenos_free(H64Renderer *r)
{
    Xenos *x = X(r);
    std::map<u64, IDirect3DPixelShader9 *>::iterator it;
    int i;
    if (!x) return;
    if (x->hdThread)
    {
        size_t k;
        x->hdQuit = 1;
        SetEvent(x->hdWake);
        WaitForSingleObject(x->hdThread, INFINITE);
        CloseHandle(x->hdThread);
        CloseHandle(x->hdWake);
        for (k = 0; k < x->hdDone.size(); k++) free(x->hdDone[k].second);
        x->hdDone.clear();
        DeleteCriticalSection(&x->hdLock);
        x->hdThread = NULL;
    }
    x->dev->SetRenderTarget(0, x->backBuffer);
    x->dev->SetDepthStencilSurface(NULL);
    retire_all_textures(x);   // waits for the GPU
    // Nothing of this renderer may stay bound to the device once released (the
    // 360 device keeps no reference): the next game's renderer, created on the
    // same device, crashed at its first draws.
    x->dev->SetTexture(0, NULL);
    x->dev->SetTexture(1, NULL);
    x->dev->SetPixelShader(NULL);
    x->dev->SetVertexShader(NULL);
    x->dev->SetVertexDeclaration(NULL);
    x->dev->BlockUntilIdle();
    {
        std::map<u32, std::vector<IDirect3DTexture9 *> >::iterator pit;
        size_t k;
        for (pit = x->pool.begin(); pit != x->pool.end(); ++pit)
            for (k = 0; k < pit->second.size(); k++) pit->second[k]->Release();
        x->pool.clear();
    }
    {
        u32 c, k;
        for (c = 0; c < ARENA_CHUNKS; c++)
            for (k = 0; k < x->arenaHeaders[c].size(); k++) delete x->arenaHeaders[c][k];
        if (x->arena) XPhysicalFree(x->arena);
        x->arena = NULL;
        for (c = 0; c < x->hdTex.size(); c++)
            if (x->hdTex[c]) x->hdTex[c]->Release();
        x->hdTex.clear();
        if (x->hdFile) fclose(x->hdFile);
        x->hdFile = NULL;
    }
    for (it = x->shaders.begin(); it != x->shaders.end(); ++it)
        if (it->second) it->second->Release();
    for (it = x->shadersCvg.begin(); it != x->shadersCvg.end(); ++it)
        if (it->second) it->second->Release();
    for (it = x->shadersScreen.begin(); it != x->shadersScreen.end(); ++it)
        if (it->second) it->second->Release();
    for (i = 0; i < FB_SLOTS; i++)
    {
        if (x->fb[i].tex) x->fb[i].tex->Release();
        if (x->fb[i].front) x->fb[i].front->Release();
    }
    for (i = 0; i < 2; i++)
    {
        if (x->cpuFb[i]) x->cpuFb[i]->Release();
        if (x->zUp[i]) x->zUp[i]->Release();
    }
    if (x->psDepthUp) x->psDepthUp->Release();
    if (x->dummy) x->dummy->Release();
    if (x->psCopy) x->psCopy->Release();
    if (x->psAmbient) x->psAmbient->Release();
    if (x->psFill) x->psFill->Release();
    if (x->psFallback) x->psFallback->Release();
    if (x->psSmooth) x->psSmooth->Release();
    {
        std::map<int, IDirect3DPixelShader9 *>::iterator d;
        for (d = x->psDisplay.begin(); d != x->psDisplay.end(); ++d) if (d->second) d->second->Release();
        x->psDisplay.clear();
    }
    if (x->vs) x->vs->Release();
    if (x->decl) x->decl->Release();
    if (x->n64Color) x->n64Color->Release();
    if (x->n64Depth) x->n64Depth->Release();
    if (x->rbSurf) x->rbSurf->Release();
    if (x->rbTex) x->rbTex->Release();
    if (x->shotTex) x->shotTex->Release();
    if (x->dfTex[0]) x->dfTex[0]->Release();
    if (x->dfTex[1]) x->dfTex[1]->Release();
    if (x->psMix) x->psMix->Release();
    if (x->backBuffer) x->backBuffer->Release();
    x->sys->options.rdpStateOnly = 0;
    free(x->ramShadow);
    delete x->maskSt;
    delete x->maskTmp;
    delete x;
}

u32 h64_xenos_copy_back_all(H64Renderer *r, u32 *addr, u32 *bytes, u32 max)
{
    Xenos *x = X(r);
    u32 i, n = 0;
    for (i = 0; i < FB_SLOTS; i++)
    {
        FbSlot *s = &x->fb[i];
        u32 w, h;
        if (!s->valid || !s->gpuDirty || s->fmt == FB_I4) continue;
        copy_back(x, (int)i);
        w = s->width ? s->width : 320;
        h = s->height ? s->height : 240;
        if (s->drawnH && s->drawnH < h) h = s->drawnH;
        if (n < max) { addr[n] = s->addr; bytes[n] = w * h * s->bytes; }
        n++;
    }
    return n < max ? n : max;
}

int h64_xenos_shown_frame_to_rdram(H64Renderer *r, u32 *addr, u32 *bytes, u8 *before, u32 beforeSize)
{
    // A game saved while it shows a still picture (Top Gear Rally 2's pause
    // messages: nothing is drawn while they show) loaded back black: the
    // state's RDRAM held no picture and the renderer has no frame after a load.
    // The picture on screen, and the game's other buffer (as wide, drawn
    // lately: it flips between the two), go to RDRAM, one range to restore.
    Xenos *x = X(r);
    int pick[2], np = 0, k, shown = x->shownSlot;
    u32 lo = 0xFFFFFFFFu, hi = 0, i;
    if (shown < 0) return 0;
    // Profile gfxFrameReuse (StarCraft 64): the frames' memory holds the
    // game's own data (its 8-bit pictures in the lower half of the mission
    // frames, the mission's data where the menu frames were): the state takes
    // RDRAM as it is. Two stale menu frames written there made states that
    // crashed when loaded.
    if (x->sys->options.gfxFrameReuse) return 0;
    pick[np++] = shown;
    {
        // The other buffer: the newest other image as wide (a paused game
        // draws nothing for a long while: no age limit).
        int other = -1;
        for (i = 0; i < FB_SLOTS; i++)
        {
            const FbSlot *o = &x->fb[i];
            if ((int)i == shown || !o->valid || !o->tex || o->width != x->fb[shown].width || o->bytes != x->fb[shown].bytes) continue;
            if (other < 0 || o->drawnAt > x->fb[other].drawnAt) other = (int)i;
        }
        if (other >= 0) pick[np++] = other;
    }
    for (k = 0; k < np; k++)
    {
        const FbSlot *fs = &x->fb[pick[k]];
        u32 rows = fs->drawnH && fs->drawnH < fs->height ? fs->drawnH : fs->height, a = fs->addr & 0xFFFFFF;
        if (!fs->valid || !fs->tex || !fs->gpuDirty || fs->bytes < 2 || !fs->width) { pick[k] = -1; continue; }
        if (a < lo) lo = a;
        if (a + fs->width * fs->bytes * rows > hi) hi = a + fs->width * fs->bytes * rows;
    }
    if (hi <= lo || hi > H64_RDRAM_SIZE || hi - lo > beforeSize) return 0;
    memcpy(before, x->sys->rdram + lo, hi - lo);
    for (k = 0; k < np; k++)
    {
        FbSlot *fs;
        u32 dirty, cl, ch;
        if (pick[k] < 0) continue;
        fs = &x->fb[pick[k]];
        dirty = fs->gpuDirty;
        cl = fs->cleanLo;
        ch = fs->cleanHi;
        frame_to_rdram(x, pick[k]);
        // RDRAM gets its own bytes back after the save: the slot's bookkeeping too.
        fs->gpuDirty = dirty;
        fs->cleanLo = cl;
        fs->cleanHi = ch;
    }
    *addr = lo;
    *bytes = hi - lo;
    return 1;
}

int h64_xenos_save_frame(H64Renderer *r, const char *path)
{
    Xenos *x = X(r);
    D3DLOCKED_RECT lr;
    u32 w, h, y, xx, rowBytes;
    u8 header[54], *row;
    const u8 *bits;
    u32 pitch;
    u32 *untiled = NULL;
    FILE *f;
    if (!x->shown) return -1;
    IDirect3DTexture9 *src = x->shown;
    w = (u32)(x->shownU * RT_WIDTH);
    h = (u32)(x->shownV * RT_HEIGHT);
    if (x->shownTiled)
    {
        // Read through a copy in CPU-cached memory: the frame textures are
        // write-combined, which Xenia (d3d12_readback_resolve_skip_write_
        // combined) no longer reads back from the GPU. Taken after the
        // present: the N64 target is restored at the next draw.
        if (!x->shotTex && FAILED(x->dev->CreateTexture(RT_WIDTH, RT_HEIGHT, 1, D3DUSAGE_CPU_CACHED_MEMORY, D3DFMT_A8R8G8B8,
                                                        D3DPOOL_DEFAULT, &x->shotTex, NULL)))
            x->shotTex = NULL;
        if (x->shotTex)
        {
            x->dev->SetRenderTarget(0, x->n64Color);
            x->edramOwner = -1;
            x->dev->SetDepthStencilSurface(NULL);
            x->targetBound = 0;
            x->stateDirty = 1;
            x->curSlot = -1;
            draw_textured(x, x->shown, 1.0f, 1.0f, 0.0f, 0.0f, (float)RT_WIDTH, (float)RT_HEIGHT, (float)RT_WIDTH, (float)RT_HEIGHT);
            x->dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, x->shotTex, NULL, 0, 0, NULL, 0.0f, 0, NULL);
            src = x->shotTex;
        }
    }
    x->dev->BlockUntilIdle();
    if (FAILED(src->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return -1;
    bits = (const u8 *)lr.pBits;
    pitch = lr.Pitch;
    if (src == x->shotTex)
    {
        u32 i;
        for (i = 0; i < RT_WIDTH * RT_HEIGHT * 4; i += 128) __dcbf(i, lr.pBits);   // the GPU wrote behind the caches
    }
    if (x->shownTiled)
    {
        untiled = (u32 *)malloc(RT_WIDTH * RT_HEIGHT * 4);
        if (!untiled) { src->UnlockRect(0); return -1; }
        XGUntileSurface(untiled, RT_WIDTH * 4, NULL, lr.pBits, RT_WIDTH, RT_HEIGHT, NULL, 4);
        bits = (const u8 *)untiled;
        pitch = RT_WIDTH * 4;
    }
    f = fopen(path, "wb");
    if (!f) { free(untiled); src->UnlockRect(0); return -1; }
    rowBytes = (w * 3 + 3) & ~3u;
    memset(header, 0, sizeof(header));
    header[0] = 'B'; header[1] = 'M';
    #define PUT32(o, v) do { header[o] = (u8)(v); header[o + 1] = (u8)((v) >> 8); header[o + 2] = (u8)((v) >> 16); header[o + 3] = (u8)((v) >> 24); } while (0)
    PUT32(2, 54 + rowBytes * h);
    PUT32(10, 54);
    PUT32(14, 40);
    PUT32(18, w);
    PUT32(22, h);
    header[26] = 1;
    header[28] = 24;
    PUT32(34, rowBytes * h);
    #undef PUT32
    fwrite(header, 1, sizeof(header), f);
    row = (u8 *)malloc(rowBytes);
    for (y = 0; y < h; y++)
    {
        // Bottom-up rows; the texture holds 0xAARRGGBB words.
        const u32 *src = (const u32 *)(bits + (h - 1 - y) * pitch);
        memset(row, 0, rowBytes);
        for (xx = 0; xx < w; xx++)
        {
            u32 c;
            if (x->shownPillar)
            {
                // Pillarboxed: the 4:3 picture in the middle 3/4, as shown (sides black here).
                if (xx < w / 8 || xx >= w - w / 8) continue;
                c = src[(xx - w / 8) * 4 / 3];
            }
            else c = src[xx];
            row[xx * 3] = (u8)c;
            row[xx * 3 + 1] = (u8)(c >> 8);
            row[xx * 3 + 2] = (u8)(c >> 16);
        }
        fwrite(row, 1, rowBytes, f);
    }
    free(row);
    free(untiled);
    fclose(f);
    src->UnlockRect(0);
    return 0;
}

void h64_xenos_set_worker(H64Renderer *r, int on)
{
    Xenos *x = X(r);
    x->deferNotify = on;
    if (!on && x->pendingHi > x->pendingLo)
    {
        h64_jit_notify_write(x->sys, x->pendingLo, x->pendingHi - x->pendingLo);
        x->pendingLo = x->pendingHi = 0;
    }
}

void h64_xenos_set_smooth(H64Renderer *r, int on)
{
    X(r)->smooth = on;
}

void h64_xenos_set_options(H64Renderer *r, const H64XenosOptions *o)
{
    Xenos *x = X(r);
    int scale = o->scale < 1 ? 1 : o->scale > 4 ? 4 : o->scale;
    x->smooth = o->smooth;
    x->sharpen = o->sharpen < 0 || o->sharpen > 2 ? 0 : o->sharpen;
    x->blur = o->blur < 0 || o->blur > 2 ? 0 : o->blur;
    x->screen = o->screen < 0 || o->screen > 5 ? 0 : o->screen;
    x->brightness = o->brightness < 0 || o->brightness > 2 ? 0 : o->brightness;
    x->vsync = o->vsync;
    if (!o->deflicker) x->dfValid = 0;
    x->deflicker = o->deflicker != 0;
    x->zoom = o->zoom < 50 || o->zoom > 200 ? 100 : o->zoom;
    x->offsetX = o->offsetX;
    x->offsetY = o->offsetY;
    if (o->aspect != x->aspect) x->stateDirty = 1;   // the scissor moves in widescreen
    x->aspect = o->aspect < 0 || o->aspect > 2 ? 0 : o->aspect;
    x->hud = o->hud < 0 || o->hud > 2 ? 0 : o->hud;
    x->pillarMode = o->pillar < 0 || o->pillar > 2 ? 0 : o->pillar;
    if (o->texFilter != x->texFilter)
    {
        x->texFilter = o->texFilter < 0 || o->texFilter > 2 ? 1 : o->texFilter;
        x->stateDirty = 1;
    }
    if ((o->hdTextures != 0) != x->hdOn)
    {
        // On or off at once: the next texture bound is the pack's picture or the game's.
        x->hdOn = o->hdTextures != 0;
        x->stateDirty = 1;
    }
    if (scale != x->scale)
    {
        x->scale = scale;
        // 1-3: 320x240 times scale; 4: 1280x720, square pixels in 16:9 widescreen.
        x->rtW = scale == 4 ? 1280 : 320 * (u32)scale;
        x->rtH = scale == 4 ? 720 : 240 * (u32)scale;
        x->uMax = (float)x->rtW / RT_WIDTH;
        x->vMax = (float)x->rtH / RT_HEIGHT;
        x->targetBound = 0;   // the viewport is set when the N64 target is bound again
        x->stateDirty = 1;
    }
}

void h64_xenos_internal_size(H64Renderer *r, u32 *w, u32 *h)
{
    Xenos *x = X(r);
    *w = x->rtW;
    *h = x->rtH;
}

void h64_xenos_set_debug(H64Renderer *r, int mode)
{
    Xenos *x = X(r);
    x->debugFrom = 2500;
    x->debugLines = 0;
    x->dzPrim = x->dzHigh = x->dzTris = x->dzLastPrim = 0;
    x->dzMin = x->dzMax = 0.0f;
    if (mode >= 9000) { x->debugFrom = (u32)(mode - 9000); mode = 9; }   // 9000 + N: copy-backs from present N
    else if (mode >= 8000) { x->debugFrom = (u32)(mode - 8000); mode = 8; }
    else if (mode == 9) x->debugFrom = 0;
    x->debug = mode;
    s_logCompiles = mode == 18;
    x->shaders.clear();   // leaks the compiled shaders: debug only
    x->shadersCvg.clear();
    x->shaderT1.clear();
    x->shadersScreen.clear();
    x->shaderT1Screen.clear();
}

void h64_xenos_stats(H64Renderer *r, H64XenosStats *out, int reset)
{
    Xenos *x = X(r);
    *out = x->stats;
    if (reset) memset(&x->stats, 0, sizeof(x->stats));
}

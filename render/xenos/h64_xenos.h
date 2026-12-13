// Harissa64 V2 - Xenos renderer (Xbox 360, Direct3D 9 of the XDK).
//
// Implements render/api.h with the GPU. The software RDP runs in "state
// only" mode (sys->options.rdpStateOnly) and keeps the RDP state and TMEM;
// this renderer reads them to draw:
//  - HLE triangles (screen-space vertices) and texture/fill rectangles,
//  - with pixel shaders generated from the colour combiner (compiled at run
//    time with D3DXCompileShader, cached per combiner mode),
//  - textures decoded texel by texel from TMEM (h64_rdp_fetch_texel), so
//    every format, palette, mask, mirror and clamp follows the RDP,
//  - blender modes mapped to GPU blending, depth test and alpha compare.
// N64 frames are drawn into an EDRAM render target of their own, resolved
// into one texture per RDRAM colour image, and the one the VI shows is
// drawn to the back buffer and presented at each VI interrupt. Frames the
// CPU wrote itself (no RDP drawing at that address) are shown from RDRAM.
//
// Xbox lessons applied (lessons from Harissa64 V1): never leave a texture unit empty,
// never release a texture the GPU may still read, DrawPrimitiveUP only,
// linear textures for CPU uploads (0xAARRGGBB words on the big-endian CPU).
#ifndef H64_XENOS_H
#define H64_XENOS_H

#include "../api.h"

struct H64System;
struct IDirect3DDevice9;

// Creates the renderer on an existing device (640x480 back buffer created
// without an automatic depth buffer), and puts the software RDP in state
// only mode. Returns NULL on failure.
H64Renderer *h64_xenos_create(H64System *sys, IDirect3DDevice9 *dev);
void h64_xenos_free(H64Renderer *r);

// At each VI interrupt: shows the frame the VI is scanning out and presents.
void h64_xenos_present(H64Renderer *r);

// Optional: called just before each present, with the back buffer bound
// (on-screen messages of the front end). NULL: nothing.
void h64_xenos_set_overlay(H64Renderer *r, void (*fn)(void *user, IDirect3DDevice9 *dev), void *user);

// Saves the frame shown at the last present as a 24-bit BMP (waits for the
// GPU). Returns 0 on success.
int h64_xenos_save_frame(H64Renderer *r, const char *path);

// For a save state: the picture on screen exists only on the GPU, its RDRAM
// is stale. Writes it into RDRAM (the caller restores those bytes after the
// state is taken, so the running game sees no change). Returns the RDRAM
// range written in *addr / *bytes, 0 when nothing was written. The graphics
// worker must be idle and the device this thread's.
int h64_xenos_shown_frame_to_rdram(H64Renderer *r, u32 *addr, u32 *bytes, u8 *before, u32 beforeSize);

// Render tests (rendertest=): every image the GPU drew since its last copy
// back is written into RDRAM in its own format (as copy backs do). Returns how
// many, with their RDRAM ranges in addr/bytes (at most max). Waits for the GPU.
u32 h64_xenos_copy_back_all(H64Renderer *r, u32 *addr, u32 *bytes, u32 max);

// Debug output of combined primitives: 0 normal, 1 solid red, 2 shade
// colour only, 3 texture 0 only.
void h64_xenos_set_debug(H64Renderer *r, int mode);
// Compiled pixel shaders are kept in this file (all games, all renderers) and
// read back instead of compiling again: a drawing mode met for the first time
// stutters once, not every session. "" (default): no cache.
void h64_xenos_set_shader_cache(const char *path);

struct H64XenosStats
{
    u32 triangles, rects, fills, draws;
    u32 textureUploads, textureCreates, shaderCompiles, presents, copyBacks, fbSwitches;
    u32 texelsDecoded;
    u32 fbTexRects;   // rectangles textured straight from a frame the GPU drew
    u32 mipDraws;     // state setups drawing with a mip chain (texture LOD)
    u64 tCopyBack;    // copy-backs (GPU wait, readback, conversion)
    u64 tCopyBackWait;   // inside tCopyBack: waiting for the GPU
    u64 tLoads;       // texture loads in the software RDP (inside tState)
    u32 loadResolves; // copy backs put off, then needed (resolve_loads)
    u32 resolveCopyBacks;   // copy backs those made
    u32 cpuWrittenLoads;    // loads from GPU frames the CPU wrote over since (no copy back)
    u32 cpuSprites;         // presents with pixels the CPU drew over the frame (profile gfxCpuSprites)
    u32 cimgUploads;        // frames started from the memory the CPU wrote (profile gfxCimgFromRdram)
    u32 zUploads;           // depth images written into the EDRAM depth from memory (profile gfxRdramCopy)
    // The largest texture decoded: its size, tile (fmt, size, stride, masks, flags) and source
    // (0 triangle, 1 rectangle).
    u32 bigW, bigH, bigFmt, bigSize, bigStride, bigMaskS, bigMaskT, bigFlags, bigRect, bigCount;
    // Time (sys->profClock ticks) in the software RDP state, texture lookups and
    // decoding, draw calls, and the RDP command handler as a whole.
    u64 tState, tTexture, tDraw, tRdp;
    u64 tHash, tDecode;   // inside tTexture: cache keys (TMEM hashing), decoding and upload
    u64 tCreate, tLock, tFill, tUnlock;   // inside tDecode: creation (or arena header), locking, decoding
    u32 arenaTextures, arenaEvictions;    // textures placed in the arena; arena chunks reused
    u64 tArenaWait, maxArenaWait;         // waiting for the GPU before reusing an arena chunk: total, longest
    u32 arenaSkips;                       // arena chunks skipped because the GPU still used them
    u32 retires;          // texture cache emptied (full)
    u32 bgWhole;          // S2DEX backgrounds drawn as one picture (profile gfxBgWhole)
};
// Presents with these VI registers (a copy taken at the VI, for the graphics worker).
void h64_xenos_present_vi(H64Renderer *r, const u32 *viRegs);
// The renderer is used by the graphics worker (on) or back on the CPU thread
// (off: RDRAM written meanwhile is reported to the recompiler now).
void h64_xenos_set_worker(H64Renderer *r, int on);
// Edge smoothing (FXAA) when the frame is shown, in place of the VI's anti-aliasing (on by default).
void h64_xenos_set_smooth(H64Renderer *r, int on);
// Hi-res texture pack (a .h64hd file, see core/rdp/h64_hdpack.h): pictures shown instead of the
// textures they replace (while H64XenosOptions.hdTextures is on), read on first use up to budgetMB.
// Returns the number of pictures (0: none).
// The core must track texture loads (h64_rdp_hires_enable).
u32 h64_xenos_set_hd_pack(H64Renderer *r, const char *path, u32 budgetMB);
// Hi-res statistics since the pack was opened: textures found, keys not computed, sizes not matching, pictures loaded, MB.
void h64_xenos_hd_stats(H64Renderer *r, u32 *hits, u32 *noKey, u32 *size, u32 *loads, u32 *mb);
// Time spent loading pictures since the pack was opened, the longest load since the last call
// (sys->profClock ticks), and the pictures left out because the budget was full.
void h64_xenos_hd_times(H64Renderer *r, u64 *total, u64 *longest, u32 *overBudget);
// Time the loader thread spent reading pictures (profClock ticks), pictures released for the budget,
// and pictures asked for but not shown yet.
void h64_xenos_hd_more(H64Renderer *r, u64 *readTicks, u32 *evicted, u32 *waiting);
// Graphics settings (the menu's Graphics page).
struct H64XenosOptions
{
    int scale;       // internal resolution: 1 native (320x240), 2 (640x480), 3 (960x720, default), 4 (1280x720, for 16:9)
    int texFilter;   // 0 the N64's 3-point filter, 1 bilinear (default), 2 nearest
    int smooth;      // edge smoothing (FXAA) at display
    int sharpen;     // contrast-adaptive sharpening at display: 0 off, 1 low, 2 high
    int blur;        // blur at display: 0 off, 1 soft, 2 strong (instead of sharpening)
    int screen;      // screen effect: 0 none, 1 scanlines, 2 CRT, 3 curved CRT, 4 LCD grid, 5 light scanlines
    int aspect;      // 0 4:3, 1 16:9 widescreen (3D drawn wider, no distortion), 2 16:9 stretched
    int hud;         // 16:9 widescreen's 2D: 0 anchored to the sides (Smart HUD), 1 gathered in the centre, 2 stretched
    int pillar;      // 16:9 frames over a full-screen 2D picture: 0 shown 4:3 with ambient sides, 1 black sides, 2 widened
    int brightness;  // 0 as the console, 1 lighter, 2 much lighter (dark tones lifted, white kept)
    int vsync;       // 1: frames on time wait for the TV's refresh, a late one goes at once; 2: late ones wait too (but near the top)
    int deflicker;   // 1: each picture shown is mixed half and half with the previous one
    int zoom;        // picture size in percent (100: as the aspect gives; more crops the border)
    int offsetX, offsetY;   // picture position on the 1280x720 output, in pixels
    int hdTextures;  // 1: a hi-res pack opened with h64_xenos_set_hd_pack is used, 0: the game's own textures
};
void h64_xenos_set_options(H64Renderer *r, const H64XenosOptions *o);
void h64_xenos_stats(H64Renderer *r, H64XenosStats *out, int reset);
// The internal resolution the games are drawn at (rtW x rtH).
void h64_xenos_internal_size(H64Renderer *r, u32 *w, u32 *h);

#endif

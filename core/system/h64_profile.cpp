// Harissa64 - per-game settings built into the emulator (see h64_profile.h).

#include "h64_profile.h"
#include "h64_system.h"
#include "../common/h64_log.h"
#include <string.h>

struct GameProfile
{
    const char *code;   // game code without the region letter
    const char *name;
    u32 flags;
};

static const GameProfile s_profiles[] = {
    // Late display list parse: Conker's cutscenes 50 -> 60 VI/s. SM64, MK64
    // and Majora's Mask rewrite their display lists right after a task ends:
    // never on for a game without a console check.
    { "NFU", "Conker's Bad Fur Day", H64_GP_LATE_PARSE },
    // Each player's view is drawn with a scissor wider than the view: the
    // microcode's viewport rejection and guard band clipping keep them apart.
    // Its trackside screens (Luigi Raceway, Wario Stadium...) show the race:
    // the CPU copies part of the frame on screen into their texture, a frame
    // only the GPU held (a black rectangle). The shown frame goes back to RDRAM.
    { "NKT", "Mario Kart 64", H64_GP_VIEWPORT_CLIP | H64_GP_FRAME_TO_RDRAM },
    // Textures and palettes kept where small images were drawn earlier.
    { "NMQ", "Paper Mario", H64_GP_CPU_WRITTEN },
    // A null pointer read at boot with the HLE boot: the game stopped. Its
    // sprites and backgrounds use S2DEX 1.06 (LLE: ~11 VI/s on the console),
    // whose tasks start from the default other modes.
    // Also: when Yoshi moves, the scenery is redrawn every frame into three
    // 336-wide 8-bit images (16x16 texture tiles) then loaded ~200 times as
    // textures: drawn by the GPU, each load copied a piece back (~120 copy
    // backs a frame, 12-23 VI/s). The software RDP draws them in memory
    // instead (~38000 pixels a frame), nothing to copy back.
    { "NYS", "Yoshi's Story", H64_GP_IPL3_BOOT | H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT | H64_GP_SOFT_8BIT },
    // Relies on the microcode's default other modes (texture conversion):
    // grey courses. Keeps its course picture in a full-size image and copies the
    // frame into narrow strips: copying those strips back garbled the HUD,
    // and no copy back at all left the course black once the camera stops.
    { "NMF", "Mario Golf", H64_GP_OTHERMODE_INIT | H64_GP_COPY_BACK_FULL },
    // As Mario Golf: it never sets texture perspective nor the bilinear /
    // convert bits and relies on F3DEX2's defaults (other mode H 08ACFF from
    // the LLE microcode, 00A0C0 from the HLE): grey, warped pictures.
    { "NYW", "Harvest Moon 64", H64_GP_OTHERMODE_INIT },
    // Missing players and net with copy backs; right without.
    // Players' shadows: drawn each frame into a 64x64 8-bit image (cleared
    // as a 64x32 16-bit one), then pasted: the software RDP draws it (they
    // were missing; issue #23). The ball's energy trail reads the frame and
    // needs copy backs (still missing: Mario vanished with them).
    { "NM8", "Mario Tennis", H64_GP_NO_COPY_BACK | H64_GP_SOFT_8BIT },
    // Never sets the texture conversion either (F3DLX 1.23): its legal
    // screens' 32-bit letters were read as YUV, almost invisible.
    { "N22", "Ready 2 Rumble Boxing: Round 2", H64_GP_OTHERMODE_INIT },
    // Its map and menus are S2DEX2 2D objects: on the LLE RSP ~100 ms a frame.
    { "NSQ", "StarCraft 64", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    // Its menus read the frame back in small pieces (~500 copy backs a
    // frame, 1-12 VI/s in Xenia): one whole copy instead, 60 VI/s.
    { "NBO", "Bottom of the 9th", H64_GP_COPY_BACK_WHOLE },
    // Loads its textures from memory where the intro's 640x480 frames were:
    // copying those old frames back over them drew the snow canyons black.
    // In flight its frames are 512 x ~442 (the 4:3 guess, 384 lines,
    // stretched the last line over the bottom of the screen; issue #16).
    { "NRS", "Star Wars: Rogue Squadron", H64_GP_COPY_BACK_SAME_WIDTH | H64_GP_TALL_FRAME },
    // The European version's frames are 304 x 268 (the 4:3 guess, 240 lines,
    // left a blurred band over the bottom of the screen; issue #23). The US
    // version's scissor stays within 240 lines: unchanged. Banjo's shadow is
    // drawn into an 8-bit image (a fill, then triangles) then pasted over the
    // ground: drawn by the GPU it was a dark square, the software RDP draws it.
    { "NB7", "Banjo-Tooie", H64_GP_TALL_FRAME | H64_GP_SOFT_8BIT },
    // 320 x 480 interlaced frames (VI Y scale 2.0): drawn as 240 lines tall,
    // the bottom half was broken.
    { "NDZ", "Duke Nukem: Zero Hour", H64_GP_TALL_FRAME },
    // Draws each battling Pokemon's picture once into a 32x32 image
    // (0x257F80, 0x258800) and shows it for the whole battle: when the GPU
    // slot holding the player's one was reused, its box went black. The
    // small images go back to memory as soon as they are drawn.
    // The player's picture is drawn in several passes with a copy back in
    // between; selecting it again took a fresh, black slot (extra flag
    // H64_GX_KEEP_EDRAM_SLOT). Keeping it, the menus' old 640-wide frames are
    // no longer pushed out of the slots, and the Pokemon's textures, loaded
    // from that memory, were copied back from them: black silhouettes. Only
    // loads as wide as the image read it (the pictures reach memory anyway).
    { "NP3", "Pokemon Stadium 2", H64_GP_SMALL_TO_RDRAM | H64_GP_COPY_BACK_SAME_WIDTH },
    // As Rogue Squadron: the intro draws 640x480 frames at 0x2D4000 and
    // 0x36A000, the fights load their text box and fighters' textures there
    // later. The old frames copied back over them drew both black (and cost
    // ~117 ms a frame on the console).
    { "NFD", "Flying Dragon", H64_GP_COPY_BACK_SAME_WIDTH },
    // As Rogue Squadron: the storm sky and rain of a fight are textures loaded
    // from memory where the intro and menus drew their larger frames. Those
    // old frames copied back over them drew grey rectangles over the whole
    // picture until a state load dropped them (the user's report; console
    // from boot, attract fight: fixed).
    { "NKI", "Killer Instinct Gold", H64_GP_COPY_BACK_SAME_WIDTH },
    // Never sets the texture conversion (F3DEX2 2.08): its textures were
    // read as YUV, a grey picture.
    { "NXO", "Cruis'n Exotica", H64_GP_OTHERMODE_INIT },
    // Its rink and crowd are 32-texel textures repeated over 512x512 masks:
    // ~35 textures of 1 MB a frame, more than the 24 MB texture arena holds,
    // so every frame decoded them again (~750 ms a frame in Xenia, 1 VI/s).
    { "NHO", "NHL Blades of Steel '99", H64_GP_BIG_TEX_POOL },
    // Copies its background into the frame's memory through 512-pixel
    // images with copy-mode rectangles, then draws in a 328-pixel frame at
    // the same address (one slot for both showed horizontal streaks).
    // Its intro frames are 436 x 383 (the 4:3 guess, 327 lines, left a band
    // of stripes at the bottom of the picture): the height from the scissor.
    { "NRE", "Resident Evil 2", H64_GP_RDRAM_COPY | H64_GP_SLOT_BY_WIDTH | H64_GP_TALL_FRAME },
    // Reads its background back six lines at a time (~40 copy backs a frame,
    // ~47 VI/s in a match): one whole copy instead, 60 VI/s. Draws the capsule
    // Mario throws into the frame with the CPU (H64_GP_CPU_SPRITES).
    { "NN6", "Dr. Mario 64", H64_GP_COPY_BACK_WHOLE | H64_GP_CPU_SPRITES },
    // The magnifying glass on the character select enlarges what is on
    // screen: it reads the frame shown with the CPU (empty without).
    // Both also need each task to start from the microcode's default other
    // modes: a 2D title card sets the depth source to the primitive's, the
    // real microcode drops it at the next task and the HLE kept it, so the
    // whole 3D was drawn at one depth (0x7FFF), a mesh of triangles through
    // the walls on the console until a state load reset the modes.
    { "ND3", "Castlevania", H64_GP_FRAME_TO_RDRAM | H64_GP_OTHERMODE_INIT },
    // Its intro fades compose the frame with the CPU in another image.
    { "ND4", "Castlevania: Legacy of Darkness", H64_GP_FRAME_TO_RDRAM | H64_GP_OTHERMODE_INIT },
    // Draws Link into a 64-pixel image at the start of its 320-pixel frame on
    // the pause screens and copies his pixels with the CPU (noise without;
    // one slot for both widths showed the pause screens small in a corner).
    { "CZL", "The Legend of Zelda: Ocarina of Time", H64_GP_SMALL_TO_RDRAM | H64_GP_SLOT_BY_WIDTH },
    { "NZL", "The Legend of Zelda: Ocarina of Time", H64_GP_SMALL_TO_RDRAM | H64_GP_SLOT_BY_WIDTH },
    // ROM hacks keep the game code. Some made on the old PC emulators DMA
    // from odd ROM addresses and expect the data from that byte (SM64 Last
    // Impact's MIO0 blocks: a black screen after the title). SM64 itself
    // never does. Some also run into enabled FPU exceptions the old
    // emulators never raised (Sunshine Secret Book 64: 0 times an infinite
    // distance at its star doors, the game stopped); SM64 itself never traps.
    // Super Mario 64 Land's own code leaves the stack only 4-byte aligned,
    // then saves FPU registers with SDC1 (an address error on the console;
    // the PC emulators it was made on write the two words): the game thread
    // stopped near 1-3's rail platforms (GitHub issue #8). Super Mario
    // Odyssey 64 adds two floats' bit patterns with ADD (0x802ACF8C) and
    // overflows: the game thread stopped in Cap Kingdom (GitHub issue #10).
    { "NSM", "Super Mario 64", H64_GP_PI_ODD_CART | H64_GP_FPU_NO_TRAPS | H64_GP_LAX_ALIGN64 | H64_GP_NO_OV_TRAP },
    // Fonts and palettes live in memory once drawn into as a colour image
    // (Vigilante 8: 360-wide image at 0x377EC0, palettes and fonts from
    // 0x397400; 2nd Offense: 320-wide at 0x3B6DC0, font at 0x3BD5C8). Loads
    // there copied the GPU's picture back over them: 2nd Offense's PRESS START
    // came out as dark stripes (GitHub issue #4). Vigilante 8's title text
    // and some picture tiles (YUV) are still missing for another reason.
    { "NV8", "Vigilante 8", H64_GP_COPY_BACK_SAME_WIDTH },
    { "NVG", "Vigilante 8: Second Offense", H64_GP_COPY_BACK_SAME_WIDTH },
    // A 10-pixel border around the picture: scissor x 10-309, the border
    // painted by fills from the edges. In 16:9 widescreen both moved towards
    // the centre and the scene stayed boxed at 4:3 (GitHub issue #2).
    // Swaps the VI to a buffer before the deferred renderer has drawn its
    // new frame there: every other VI showed that buffer's frame from two
    // frames before (shown order 600, 598, 602, 600...), the picture
    // jerking back while moving. Its camera reads the depth image with the
    // CPU (pc 80700BB8, around Kong) to tell whether he is hidden: the GPU
    // keeps the depth, RDRAM held stale values and the camera moved in and
    // out in a loop, even with Kong standing still; its depth clears now
    // fill RDRAM too.
    { "NDO", "Donkey Kong 64", H64_GP_WS_BORDER | H64_GP_NO_OLD_FRAME | H64_GP_DEPTH_FILL_RDRAM },
    // Its intro draws 560-wide 32-bit frames at 0x234A00 and 0x31A500; the
    // game then keeps textures there. Loads of them (1 texel wide) copied the
    // stale intro frame back over them: ~400 copy backs a frame in the attract
    // race (0.5 VI/s in Xenia) and a black screen.
    { "NRR", "Roadsters Trophy", H64_GP_COPY_BACK_SAME_WIDTH },
    // Keeps textures inside the guessed extent of a 640-wide image at
    // 0x2D4000: ~600 copy backs a frame once in game (1 VI/s in Xenia, the
    // first room's door and Mega Man black); without them 60 VI/s, textured.
    { "NM6", "Mega Man 64", H64_GP_COPY_BACK_SAME_WIDTH },
    // Smash Remix (a hack with the same code) loads character textures from
    // memory its intro screens drew into: copied back, the old frames
    // replaced them (Sonic dark with black stripes, his stock icons blue
    // bars) until a state load dropped the frames. The original game made
    // no copy back from its character select to a match.
    { "NAL", "Super Smash Bros.", H64_GP_COPY_BACK_SAME_WIDTH },
    // After Face Lift it draws one frame into 0x254080 (the still behind
    // "MARIO WINS"), then loads the winner's coins and later the boards'
    // textures into that memory: copied back, the old frame replaced them
    // (black boxes, a broken board until the game was restarted; GitHub
    // issue #32). Its frame reads are as wide as the frame.
    { "CLB", "Mario Party", H64_GP_COPY_BACK_SAME_WIDTH },
    // Calls osContInit before its timers exist: a cold boot with Count near
    // 0 armed a timer there and read a null pointer (nothing on screen).
    { "NBX", "BattleTanx", H64_GP_BOOT_TIME },
    // Same race: with Count near 0 its osContInit waits 0.5 s for the
    // controllers while another thread writes the EEPROM through libultra's
    // timer queue, which osContInit creates last: a null thread queue, the
    // game stopped after 16 frames (black screen).
    // Its 400-wide frames are 448 lines tall: the GPU renderer takes the
    // height from the scissor (only the top part showed, zoomed in).
    { "NIJ", "Indiana Jones and the Infernal Machine", H64_GP_BOOT_TIME | H64_GP_TALL_FRAME },
    // Same engine (Factor 5): 400-wide interlaced frames taller than the 4:3
    // guess (300 lines): the bottom half of the screen was garbled, menus
    // included (GitHub issue #27). As Rogue Squadron, its menus load their
    // text and frame pictures where the intro's frames were: those frames
    // copied back over them drew the menus without text or frame (the
    // user's state; console from boot, both fixed).
    { "NNA", "Star Wars Episode I: Battle for Naboo", H64_GP_TALL_FRAME | H64_GP_COPY_BACK_SAME_WIDTH },
    // Its init sets the refresh rate (50/60, for the audio frame size) only
    // if its VI counter is still 0 after osContInit; with Count near 0
    // osContInit waits 0.5 s, retraces count, the rate stays 0: frame size
    // 0x80000010, no sound task ever, and a match never started.
    { "N7I", "FIFA Soccer 64", H64_GP_BOOT_TIME },
    // 6106: with the HLE boot only its sound ran, never a graphics task.
    { "NCW", "Cruis'n World", H64_GP_IPL3_BOOT },
    // With the HLE boot, whole parts of rooms were missing depending on the
    // camera (Banjo's house: rug, floor, bed and armchair gone towards the
    // fireplace; the LLE microcode drew the same, so the game chose them):
    // it relies on something the real IPL3 leaves behind. V1 (mupen64plus)
    // and the real IPL3 boot draw the whole room.
    { "NBK", "Banjo-Kazooie", H64_GP_IPL3_BOOT },
    // S2DEX2 2D objects (rectangles, sprites, texture loads) in the graphics
    // HLE with the S2DEX 1.x code; those tasks ran on the LLE RSP.
    { "NBV", "Bomberman 64: The Second Attack!", H64_GP_S2DEX1 },
    // Its dialogue boxes (G_OBJ_MOVEMEM) sent the tasks to the LLE RSP; the
    // same images with the HLE (h64test, 4000 frames from boot).
    { "NOB", "Ogre Battle 64: Person of Lordly Caliber", H64_GP_S2DEX1 },
    { "NDE", "Destruction Derby 64", H64_GP_S2DEX1 },
    // Never sets the texture filter and relies on the microcode's default
    // other modes at each task: from 0 its textures were read as YUV (dark,
    // black ground and trees).
    { "NSV", "Space Station Silicon Valley", H64_GP_OTHERMODE_INIT },
    // Same: grey textures in the levels (its HUD thermometer, banners).
    { "NTT", "Tonic Trouble", H64_GP_OTHERMODE_INIT },
    // Same (h64test --gameflags 10 against no profile, then the LLE RSP):
    // Gex's floors and HUD, Bust-A-Move 2's menu pictures, Clay Fighter's
    // ground, Doom 64's menu icons, Elmo's grey logos.
    { "NX2", "Gex 64: Enter the Gecko", H64_GP_OTHERMODE_INIT },
    { "NBU", "Bust-A-Move 2", H64_GP_OTHERMODE_INIT },
    { "NC2", "Clay Fighter: Sculptor's Cut", H64_GP_OTHERMODE_INIT },
    { "NDM", "Doom 64", H64_GP_OTHERMODE_INIT },
    { "NEL", "Elmo's Letter Adventure", H64_GP_OTHERMODE_INIT },
    { "NSP", "Superman", H64_GP_OTHERMODE_INIT },   // its title pictures came out grey
    // Sets the primitive depth source for a few draws and leaves it set at
    // the end of a task: with no reset, the next frames drew everything at
    // depth 0 and the first surface drawn won (Jim hidden on the Xbox, HUD
    // missing with the software RDP). GitHub issue #7.
    { "NJM", "Earthworm Jim 3D", H64_GP_OTHERMODE_INIT },
    // Relies on the default perspective-corrected textures: without them the
    // balls' round outline came out as squares.
    { "NVR", "Virtual Pool 64", H64_GP_OTHERMODE_INIT },
    // Copies the frame on screen with the CPU into another image the VI
    // shows while a level loads: that frame is only on the GPU (noise).
    { "NFF", "Fighting Force 64", H64_GP_KEEP_SHOWN },
    // Its animated 24x24 32-bit textures are declared with 256x256 masks: each
    // was decoded as 65536 texels and again every frame (30-35 VI/s in races).
    { "NML", "Mickey's Speedway USA", H64_GP_MASK_TO_TILE },
    // Its intro video is a 320 x 480 interlaced frame (the VI line steps two
    // image lines): its top half was shown stretched over the screen.
    { "NEP", "Star Wars Episode I: Racer", H64_GP_TALL_FRAME },
    // Its backgrounds and sprites are filtered rectangles drawn 1:1 with an
    // alpha test, over magenta transparent texels: the N64 samples whole
    // texels there, a higher resolution filtered magenta into their edges.
    // Started from the ROM list, its game background lies where its menu
    // frames were drawn: ~400 copy backs a second wrote those old frames
    // over it (stone menu texture in the scene, 14 VI/s in Xenia, sound
    // cuts); after a state load (slots dropped) it was right. It never
    // samples its frames: no copy backs, 60 VI/s.
    { "NRI", "The New Tetris", H64_GP_RECT_POINT | H64_GP_NO_COPY_BACK },
    // Fast3D with no name string (now drawn here, ~20 ms a frame on the LLE
    // RSP before): its tasks rely on the default other modes (texture
    // conversion), else its panels' texel alpha came out as YUV.
    { "NT6", "Tetris 64", H64_GP_OTHERMODE_INIT },
    // Alpha test against 0 with alpha = texel alpha * fog factor: the cars,
    // the road and near scenery (no fog) vanished on the Xbox. GitHub issue #7.
    { "NHW", "Hot Wheels Turbo Racing", H64_GP_ALPHA_REF0_PASS },
    // Its pause messages (PRESS START) are drawn once into the last frame,
    // then the game keeps flipping the VI between its two buffers (with the
    // graphics worker's timing; the other one still holds the race without
    // the message): on the Xbox the message blinked, one line apart. The
    // older frame is not shown again. GitHub issue #27, the user's report.
    { "NL2", "Top Gear Rally 2", H64_GP_NO_OLD_FRAME },
    // Its menus draw their background every frame with an alpha test against
    // 0 and texel alpha 0 (the RDP keeps those pixels): on the Xbox the
    // background vanished, the title logo and old texts stayed under the
    // menus. GitHub issue #27.
    { "NGR", "Top Gear Rally", H64_GP_ALPHA_REF0_PASS },
    // After its Boss Game Studios logo, loads from memory an earlier frame
    // covered were copied back from the GPU's picture over what the game keeps
    // there: it ended in an endless loop in its exception handler (frame 365,
    // black screen). Same game on the hosts (no copy backs). GitHub issue #27.
    // Its title screen is a 320x474 frame: the GPU renderer took the height
    // from the scissor and showed it moved down, half cut off.
    { "NWO", "World Driver Championship", H64_GP_COPY_BACK_SAME_WIDTH | H64_GP_TALL_FRAME },
    // Stopped after its first logo with the graphics worker: a task that
    // keeps the RSP busy 200000 cycles or more (the worker's 400000) and the
    // game never starts another one (host: h64test --async 200000).
    { "NCS", "S.C.A.R.S.", H64_GP_SHORT_GFX_TASK },
    // Its intro rewrites the blood texture about 150000 cycles into each
    // graphics task. With the worker's 400000, the display list's parse
    // could copy the texture after the CPU had written the next frame's
    // blood: red lines and a red band at the bottom of the gun barrel (only
    // from the boot, in motion). Tasks end at 100000 cycles: the CPU waits for
    // the parse before it writes (h64test --async 100000: the snapshot and
    // RDRAM agree at each task end over the whole intro; 400000: up to 2000
    // bytes differ).
    { "NGE", "GoldenEye 007", H64_GP_SHORT_GFX_TASK },
    // Writes its display list while the RSP runs it: the list branches to
    // itself until the CPU writes more. The HLE ran into it and left every
    // such task to the LLE RSP (~12 M RSP instructions a second). The lists
    // are parsed on the CPU thread (~31 waits a frame in game) and each part
    // is drawn on the graphics worker (h64_hle.cpp stream_submit).
    { "NGX", "Gauntlet Legends", H64_GP_GFX_STREAM },
    // S2DEX 1.07 for its pictures and pieces (LLE before: garbled on the
    // console's renderer), tasks from the default other modes.
    { "NMT", "Magical Tetris Challenge", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    // S2DEX2 2D objects (G_OBJ_LOADTXTR 05 and the rest) went to the LLE RSP:
    // Kirby's menus and stage screens 7-10 VI/s in Xenia (53-61 with this),
    // Command & Conquer's briefings 6-7 (35-60). V-Rally 99 (G_OBJ_MOVEMEM
    // DC) also keeps textures inside a 640-wide image's guessed extent:
    // ~40 copy backs a frame once its 2D objects are drawn here.
    { "NK4", "Kirby 64: The Crystal Shards", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    { "NCC", "Command & Conquer", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    { "NVL", "V-Rally Edition 99", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT | H64_GP_COPY_BACK_SAME_WIDTH },
    // S2DEX 1.07 (Puzzle League, Star Soldier) and 1.03 (GT 64) went to the
    // LLE RSP. Star Soldier also keeps textures inside a wide image's guessed
    // extent: ~600 copy backs a frame in its stages (dark garbled floor,
    // 12-20 VI/s in Xenia); without them right and 60 VI/s.
    { "NPF", "Pokemon Snap", 0 },   // gfxSoftSmall (s_extras)
    { "NPN", "Pokemon Puzzle League", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
    { "NS6", "Star Soldier: Vanishing Earth", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT | H64_GP_COPY_BACK_SAME_WIDTH },
    { "NGC", "GT 64: Championship Edition", H64_GP_S2DEX1 | H64_GP_OTHERMODE_INIT },
};

// Options with no bit left in the flags above, set by h64_apply_game_profile.
enum { H64_GX_SOFT_TINY = 1,    // options.gfxSoftTiny
       H64_GX_COPYBACK_ALPHA = 2,     // options.gfxCopyBackAlpha
       H64_GX_MODIFY_ST_HALF = 4,     // options.gfxModStHalf
       H64_GX_CIMG_FROM_RDRAM = 8,    // options.gfxCimgFromRdram
       H64_GX_XLU_NO_BIAS = 16,       // options.gfxXluNoBias
       H64_GX_VI_LINE0 = 32,          // options.viIntrLine0
       H64_GX_VI_LINE_START = 64,     // options.gfxViLineStart
       H64_GX_SKIP_ZIMAGE = 128,      // options.gfxSkipZImage
       H64_GX_DECAL_STENCIL = 256,    // options.gfxDecalStencil
       H64_GX_ALPHA_DITHER = 512,     // options.gfxAlphaDither
       H64_GX_LOD_TILE = 1024,        // options.gfxLodTile
       H64_GX_SOFT_SPRITES = 2048,    // options.gfxSoftSprites
       H64_GX_SCREEN_BLEND = 4096,    // options.gfxScreenBlend
       H64_GX_COPY_BACK_SAME_SIZE = 8192,    // options.gfxCopyBackSameSize
       H64_GX_BG_WHOLE = 16384,              // options.gfxBgWhole
       H64_GX_FRAME_REUSE = 32768,           // options.gfxFrameReuse
       H64_GX_WS_HUD_CENTRE = 65536,         // options.gfxWsHudCentre
       H64_GX_WS_AUTO = 131072,              // options.gfxWsAuto
       H64_GX_KEEP_EDRAM_SLOT = 262144,      // options.gfxKeepEdramSlot
       H64_GX_SOFT_SMALL = 524288 };         // options.gfxSoftSmall
struct GameExtra { const char *code; u32 extra; };
static const GameExtra s_extras[] = {
    // Each character's shaded palette is drawn into a 16x1 image, then loaded
    // with LOAD_TLUT: drawn by the GPU, each load waited for the GPU and copied
    // it back (~10 a frame; Peach's castle in the prologue ran at ~20 VI/s).
    // The software RDP draws them in memory instead: nothing to copy back.
    { "NMQ", H64_GX_SOFT_TINY },
    // 16:9: the radar's backing is a 3D object in front of the camera, which
    // stays with the scene while Smart HUD moved the radar ring to the right
    // edge (console, rs_user): the 2D stays gathered in the centre.
    { "NRS", H64_GX_WS_HUD_CENTRE },
    // 16:9: the automatic guPerspective patch (h64_ws_auto_new) gives the game
    // a 16:9 projection (it culls with it: nothing missing at the sides);
    // checked on the host (2-player views, Kokiri forest). Ocarina of Time
    // versions with an entry in the built-in table use that one first.
    // The views it does not reach stay narrowed (GoldenEye's split screens
    // keep their own projection): the graphics HLE tells them apart.
    { "NGE", H64_GX_WS_AUTO },
    { "CZL", H64_GX_WS_AUTO },
    { "NZL", H64_GX_WS_AUTO },
    // The same, checked on the console from a title or demo scene each
    // (2026-12-12, docs-local/widescreen_plan.md): the patched projection is
    // the one their 3D uses and the picture is right. Not Chameleon Twist
    // (its backdrop stays a 4:3 box in the middle).
    { "NLC", H64_GX_WS_AUTO },   // Automobili Lamborghini
    { "NBC", H64_GX_WS_AUTO },   // Blast Corps
    { "NBL", H64_GX_WS_AUTO },   // Buck Bumble
    { "NEG", H64_GX_WS_AUTO },   // Extreme-G
    { "NGC", H64_GX_WS_AUTO },   // GT 64
    { "NGM", H64_GX_WS_AUTO },   // Goemon's Great Adventure
    { "NBA", H64_GX_WS_AUTO },   // NBA In the Zone '98
    { "NH5", H64_GX_WS_AUTO },   // Nagano Winter Olympics '98
    { "NSF", H64_GX_WS_AUTO },   // San Francisco Rush
    { "NRU", H64_GX_WS_AUTO },   // San Francisco Rush 2049
    { "NSK", H64_GX_WS_AUTO },   // Snowboard Kids
    { "NSB", H64_GX_WS_AUTO },   // Twisted Edge Extreme Snowboarding
    { "NWA", H64_GX_WS_AUTO },   // War Gods
    { "NW8", H64_GX_WS_AUTO },   // Wayne Gretzky's 3D Hockey '98
    { "NWG", H64_GX_WS_AUTO },   // Wayne Gretzky's 3D Hockey
    // Racers near the camera are drawn into 64x64 images first (filled with
    // a transparent colour, alpha bit 0), then shown as cut-out textures:
    // fills wrote alpha 1 and copy-backs forced it, black squares around them.
    // Before a race, the CPU writes the Grand Prix map into both frames and
    // the RDP only draws the title over it: the GPU's frame was black with
    // the title (the frame's memory goes to the GPU first now).
    { "NLG", H64_GX_COPYBACK_ALPHA | H64_GX_CIMG_FROM_RDRAM },
    // Its menus (character select: portrait, titles, help line) are in the
    // frame's memory before the RDP draws the car and the bars over them
    // (render test v8_quest: no RDP write there in 4 frames): the GPU's frame
    // was black but for the car and the bars.
    { "NV8", H64_GX_CIMG_FROM_RDRAM },
    // Builds its 2D pictures (title, menus, backgrounds) from quads whose
    // vertices only G_MODIFYVTX sets, without texture perspective: the
    // microcode halves their s, t as any vertex's (GitHub issue #22: textures
    // twice too big, pictures distorted beyond recognition; same as LLE now).
    { "NCY", H64_GX_MODIFY_ST_HALF },
    // ~50 times a frame it draws an effect's sprite into the depth image's
    // memory as a colour image: each one made the GPU switch colour images
    // and back (two resolves and two full-screen restores of the 960x720
    // target), up to ~60 ms a frame at the start of each point. Nothing read
    // what the GPU drew there: not drawn (h64_xenos.cpp, skip_zimage).
    // Those sprites are the ball's glow mask: drawn in software into memory
    // now, and the glow ((1 - frame) * mask + frame, the frame behind it
    // loaded from the colour image) blended by the GPU over its frame
    // (copy-backs are off: the glow read stale memory, a green trail). The
    // far line judge (and the far player on some courts) is drawn into a
    // 64x64 image with its own depth clear, then shown as a cut-out texture:
    // without copy-backs it was missing (GitHub issue #32). Drawn in
    // software, with the depth test.
    { "NM8", H64_GX_SKIP_ZIMAGE | H64_GX_SOFT_SPRITES | H64_GX_SCREEN_BLEND },
    // Each player's shadow: his silhouette drawn on the pitch as depth only,
    // then a dark quad as a decal (Z mode 3) over it. The GPU's decal test
    // only had the near side: the whole quad showed as a dark rectangle.
    // + 16:9: the automatic guPerspective patch (h64_ws_auto_new; checked on a match state).
    { "NJP", H64_GX_DECAL_STENCIL | H64_GX_WS_AUTO },
    // Stacked Deck: each card's shadow lies just under the card in Z mode
    // XLU; the depth bias that keeps OoT's paths on the ground brought the
    // shadows over the cards (dark cards; issue #23).
    { "NMV", H64_GX_XLU_NO_BIAS },
    // A boot race the console wins by being slow on code it runs for the
    // first time. osCreateViManager waits for the VI to start a field; the
    // game then makes its controller thread a client of its scheduler and only
    // later creates the queue osContInit uses. The VI interrupt at VI_V_INTR's
    // line 2 came ~6000 cycles after that wait, before the queue existed (this
    // core runs that code at 1-2 cycles an instruction, the VR4300 misses its
    // instruction cache there): the retrace woke the controller thread, which
    // read the controllers through the null queue (lw at 800D89E8), and the
    // game stopped on noise after two graphics tasks. With the interrupt at
    // the start of the field, as in mupen64plus, it is taken during the wait
    // and the next one comes a frame later. (h64test --cpi 4 boots it too.)
    { "N7I", H64_GX_VI_LINE0 },
    // Its two 320-pixel frames lie side by side in one 640-wide image (colour
    // images at 0x329A00 and 0x329C80, scissor x 16..304, VI origin one line
    // in). The VI took the slot starting closest to its origin, the right-hand
    // frame's, and showed its empty half: a black frame every other frame.
    { "NWZ", H64_GX_VI_LINE_START },
    // Its dust is a texture rectangle with the dithered alpha compare (a
    // grainy cloud); the GPU renderer took it as a plain alpha test against 0
    // and drew solid beige squares. GitHub issue #27.
    // Its tail lights take texel 1 in the second cycle with texture LOD on:
    // the RDP reads it from texel 0's tile when magnifying, tile + 1 (a mip
    // level, 0 there) drew them black (GitHub issue #27).
    { "NGR", H64_GX_ALPHA_DITHER | H64_GX_LOD_TILE },
    // At a mission's start the map (8-bit, 320 wide) is written by the CPU
    // into the lower half of the 16-bit frames and loaded from there: the
    // GPU picture was copied back over it (~2000 copy backs a frame), the map
    // was garbage, and copy backs without a snapshot overwrote the game's
    // data in RDRAM, which then crashed (the user's save states, 2026-12-02).
    // Its Advisor and briefing screens are ~16 animated-palette backgrounds a
    // frame, ~600 strips: 30 VI/s on the console; each drawn whole instead.
    // Its 640x480 menu frames (0x1767C0, 0x20CCC0) and its 320x240 mission
    // frames (0x176540, 0x19BFC0) share memory, and in a mission the rest of
    // the menu frames' memory holds game data. The renderer kept the menus'
    // last frames (black, after the fade): the VI's origin for the first
    // mission frame, 0x1767C0, is the first menu frame's address, so every
    // other picture shown was that black frame, and a save state wrote both
    // black frames (1.2 MB) into its RDRAM, over the mission's data: loading
    // it crashed the game at once (black screen).
    { "NSQ", H64_GX_COPY_BACK_SAME_SIZE | H64_GX_BG_WHOLE | H64_GX_FRAME_REUSE },
    // Pokemon Stadium 2: the player's battle picture (see its profile).
    { "NP3", H64_GX_KEEP_EDRAM_SLOT },
    // Reads small images with the CPU, pixel by pixel. On the rails, the 8x8
    // pixels at the cursor are copied from the frame into small images before
    // and after each Pokemon is drawn, to find the one aimed at: never found
    // with the images on the GPU only, so the Beach tutorial never gave the
    // control stick back. After a course, each photo
    // is drawn into 64x48 images, its depth compared with the scenery's (the
    // score), then the picture shown is drawn off screen (320 wide, its own
    // depth image) and copied by the CPU: black. GitHub
    // issue #41.
    { "NPF", H64_GX_SOFT_SMALL },
};

static void apply_idle_yield(H64System *sys);

u32 h64_game_profile(const char *gameCode, const char **name)
{
    u32 i;
    if (name) *name = NULL;
    if (!gameCode) return 0;
    for (i = 0; i < sizeof(s_profiles) / sizeof(s_profiles[0]); i++)
        if (!memcmp(gameCode, s_profiles[i].code, 3))
        {
            if (name) *name = s_profiles[i].name;
            return s_profiles[i].flags;
        }
    return 0;
}

void h64_apply_game_profile(H64System *sys)
{
    const char *name;
    u32 f = h64_game_profile(sys->rom.gameCode, &name), i, extra = 0;
    h64_apply_profile_flags(sys, f);
    apply_idle_yield(sys);
    for (i = 0; i < sizeof(s_extras) / sizeof(s_extras[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_extras[i].code, 3)) extra = s_extras[i].extra;
    sys->options.gfxSoftTiny = (extra & H64_GX_SOFT_TINY) != 0;
    sys->options.gfxCopyBackAlpha = (extra & H64_GX_COPYBACK_ALPHA) != 0;
    sys->options.gfxModStHalf = (extra & H64_GX_MODIFY_ST_HALF) != 0;
    sys->options.gfxCimgFromRdram = (extra & H64_GX_CIMG_FROM_RDRAM) != 0;
    sys->options.gfxXluNoBias = (extra & H64_GX_XLU_NO_BIAS) != 0;
    sys->options.viIntrLine0 = (extra & H64_GX_VI_LINE0) != 0;
    sys->options.gfxViLineStart = (extra & H64_GX_VI_LINE_START) != 0;
    sys->options.gfxSkipZImage = (extra & H64_GX_SKIP_ZIMAGE) != 0;
    sys->options.gfxDecalStencil = (extra & H64_GX_DECAL_STENCIL) != 0;
    sys->options.gfxAlphaDither = (extra & H64_GX_ALPHA_DITHER) != 0;
    sys->options.gfxLodTile = (extra & H64_GX_LOD_TILE) != 0;
    sys->options.gfxSoftSprites = (extra & H64_GX_SOFT_SPRITES) != 0;
    sys->options.gfxScreenBlend = (extra & H64_GX_SCREEN_BLEND) != 0;
    sys->options.gfxCopyBackSameSize = (extra & H64_GX_COPY_BACK_SAME_SIZE) != 0;
    sys->options.gfxBgWhole = (extra & H64_GX_BG_WHOLE) != 0;
    sys->options.gfxFrameReuse = (extra & H64_GX_FRAME_REUSE) != 0;
    sys->options.gfxSoftSmall = (extra & H64_GX_SOFT_SMALL) != 0;
    sys->options.gfxKeepEdramSlot = (extra & H64_GX_KEEP_EDRAM_SLOT) != 0;
    sys->options.gfxWsHudCentre = (extra & H64_GX_WS_HUD_CENTRE) != 0;
    sys->options.gfxWsAuto = (extra & H64_GX_WS_AUTO) != 0;
    // Star Revenge 4.9 (an SM64 hack, game code NSM like SM64 itself): ~40000
    // vertices and 18000 triangles a frame, the CPU waited ~15 ms a frame for
    // the display list's parse (41 VI/s on the user's state). Its lists live
    // in SM64's two graphics pools, so the next task's frame does not rewrite
    // the one being parsed: late parse, 41 -> 59 VI/s, checked on the console
    // running, jumping and in the pause menu (no wrong guess logged). Only this
    // ROM: SM64's own late parse was never checked again.
    if (!strcmp(sys->rom.name, "Star Revenge 4.9"))
    {
        sys->options.gfxLateParse = 1;
        H64_INFO("[profile] Star Revenge 4.9: late display list parse");
    }
    // Tomorrow Never Dies 64 (V4, a GoldenEye hack: header "GOLDENEYE", code
    // NGE, so GoldenEye's profile applies): heavier levels, the display list
    // parse takes ~5.4 ms a frame on the console and, with GoldenEye's short
    // graphics task, the CPU waited ~4.5 ms a frame for it (49.6 VI/s on the
    // user's state in Investigation). Late parse: 60.1 VI/s, no wrong guess
    // logged. Only this ROM (header CRCs): GoldenEye keeps the normal parse.
    if (sys->rom.crc1 == 0x7965FCBAu && sys->rom.crc2 == 0x8D4A1392u)
    {
        sys->options.gfxLateParse = 1;
        H64_INFO("[profile] Tomorrow Never Dies 64: late display list parse");
    }
    if (name) H64_INFO("[profile] %s: flags %X%s", name, f, extra ? " (+ extra options)" : "");
}

// Idle threads that call osYieldThread in a loop instead of spinning: when
// no other thread is ready, the recompiler lets the time pass up to the next
// event there (h64_jit.cpp). The loop's head and where __osRunQueue lives.
// CPU cycles per instruction the Xbox front end uses for a game (its default
// is 2, mupen64plus's CountPerOp 1; ini cpi= still wins). Games whose threads
// poll the clock spend fewer instructions a frame on it with more cycles each.
struct GameCpi { const char *code; u32 cpi; };
static const GameCpi s_gameCpi[] = {
    // Its intro's streaming thread polls Count over a list each time a
    // message arrives: 39-51 VI/s and the sound cut at 2 (the console's
    // recompiled code cannot keep up with that many instructions), 60 at 3.
    { "NNA", 3 },
    // Donald Duck Goin' Quackers / Quack Attack: after some nephews' dialogue
    // Donald never gets control back (GitHub issue #32; the "nephew softlock"
    // speedrunners know from Project64 at Counter Factor 1). Project64's
    // database gives the game Counter Factor 3 (= CountPerOp 3), which avoids
    // it: 6 cycles per instruction here.
    { "NDQ", 6 },
};

struct IdleYield { const char *code; u32 pc, runQueue; };
static const IdleYield s_idleYield[] = {
    // ~190 instructions a turn, 2700 turns a frame in its logos and menus
    // (COP0 moves, an ERET, MI_INTR_MASK writes): 34 VI/s on the console.
    { "NIJ", 0x40036DA0u, 0x000479F8u },
};

// Loops that only read Count until enough time has passed (frame limiters)
// or poll a message queue: the recompiler moves time on there (h64_jit.cpp).
// The loop's head, the most CPU cycles skipped at a time (0: up to the next
// event), the physical address of the queue (skipped only while empty).
struct CountWait { const char *code; u32 pc, step, queue; };
static const CountWait s_countWait[] = {
    // while (osGetCount() - start < limit) {}: half of the CPU time in
    // game, 42-44 VI/s on the console.
    { "NFF", 0x80022948u, 4096, 0 },
    // Its intro and menus poll a queue with osRecvMesg(NOBLOCK) (interrupts
    // off and on each turn): 23 ms of CPU a frame, 42 VI/s on the console.
    { "NVR", 0x800062ACu, 0, 0x00271C78u },
};

static void apply_idle_yield(H64System *sys)
{
    u32 i;
    sys->options.idleYieldPc = sys->options.idleRunQueue = 0;
    sys->options.gameCpi = 0;
    for (i = 0; i < sizeof(s_gameCpi) / sizeof(s_gameCpi[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_gameCpi[i].code, 3)) sys->options.gameCpi = s_gameCpi[i].cpi;
    sys->options.countWaitPc = sys->options.countWaitStep = sys->options.countWaitQueue = 0;
    // Homebrews made with libdragon keep its default game code "ED": its
    // wait loops are found by their code (h64_jit_gen.cpp).
    sys->options.libdragonWait = !memcmp(sys->rom.gameCode, "NED", 3);
    // rdpq sends ~40 small DPC batches a frame: merged into a few worker jobs.
    // Only with libdragon's own IPL3 (no known CIC): MK64 Amped Up keeps
    // "NEDE" but is a libultra game.
    sys->options.dpcMerge = sys->options.libdragonWait && sys->rom.cic == H64_CIC_UNKNOWN;
    // SSF2T 64 polls PI_STATUS while the RSP runs: each read made the RSP
    // catch up a few cycles (~2000 catch-ups a frame). Here the RSP falls
    // behind on those reads (not exact: its interrupts can arrive up to a
    // slice later); the user's choice for this game only (2026-11-27).
    sys->options.rspLazyPiRead = sys->options.dpcMerge && !strcmp(sys->rom.name, "SSF2T64");
    // Resident Evil 64 (libdragon) clears its depth buffer as libdragon does:
    // depth image set to a dummy address, the depth buffer selected as the
    // colour image, filled with 0xFFFC. The GPU took it for a colour fill and
    // never cleared its depth: the characters were tested against their own
    // earlier frames (missing limbs, holes, a character gone). Only this ROM
    // (2026-12-13, the user's state re64_user1).
    sys->options.gfxDepthClearAsColor = sys->options.dpcMerge && !strncmp(sys->rom.name, "RE64 MANSION", 12);
    for (i = 0; i < sizeof(s_countWait) / sizeof(s_countWait[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_countWait[i].code, 3))
        {
            sys->options.countWaitPc = s_countWait[i].pc;
            sys->options.countWaitStep = s_countWait[i].step;
            sys->options.countWaitQueue = s_countWait[i].queue;
        }
    for (i = 0; i < sizeof(s_idleYield) / sizeof(s_idleYield[0]); i++)
        if (!memcmp(sys->rom.gameCode, s_idleYield[i].code, 3))
        {
            sys->options.idleYieldPc = s_idleYield[i].pc;
            sys->options.idleRunQueue = s_idleYield[i].runQueue;
        }
}

void h64_apply_profile_flags(H64System *sys, u32 f)
{
    sys->options.gfxLateParse = (f & H64_GP_LATE_PARSE) != 0;
    sys->options.gfxViewportClip = (f & H64_GP_VIEWPORT_CLIP) != 0;
    sys->options.gfxCpuWritten = (f & H64_GP_CPU_WRITTEN) != 0;
    sys->options.gfxOtherModeInit = (f & H64_GP_OTHERMODE_INIT) != 0;
    sys->options.gfxNoCopyBack = (f & H64_GP_NO_COPY_BACK) != 0;
    sys->options.gfxS2dex1 = (f & H64_GP_S2DEX1) != 0;
    sys->options.gfxCopyBackFull = (f & H64_GP_COPY_BACK_FULL) != 0;
    sys->options.gfxRdramCopy = (f & H64_GP_RDRAM_COPY) != 0;
    sys->options.gfxCopyBackWhole = (f & H64_GP_COPY_BACK_WHOLE) != 0;
    sys->options.gfxFrameToRdram = (f & H64_GP_FRAME_TO_RDRAM) != 0;
    sys->options.gfxSmallToRdram = (f & H64_GP_SMALL_TO_RDRAM) != 0;
    sys->options.gfxSlotByWidth = (f & H64_GP_SLOT_BY_WIDTH) != 0;
    sys->options.piOddCart = (f & H64_GP_PI_ODD_CART) != 0;
    sys->options.gfxWsBorder = (f & H64_GP_WS_BORDER) != 0;
    sys->options.gfxCopyBackSameWidth = (f & H64_GP_COPY_BACK_SAME_WIDTH) != 0;
    sys->options.gfxShortTask = (f & H64_GP_SHORT_GFX_TASK) != 0;
    sys->options.gfxBigTexPool = (f & H64_GP_BIG_TEX_POOL) != 0;
    sys->options.gfxStream = (f & H64_GP_GFX_STREAM) != 0;
    sys->options.gfxNoOldFrame = (f & H64_GP_NO_OLD_FRAME) != 0;
    sys->options.gfxSoft8bit = (f & H64_GP_SOFT_8BIT) != 0;
    sys->options.gfxDepthFillToRdram = (f & H64_GP_DEPTH_FILL_RDRAM) != 0;
    sys->options.gfxAlphaRef0Pass = (f & H64_GP_ALPHA_REF0_PASS) != 0;
    sys->options.gfxTallFrame = (f & H64_GP_TALL_FRAME) != 0;
    sys->options.gfxRectPoint = (f & H64_GP_RECT_POINT) != 0;
    sys->options.gfxCpuSprites = (f & H64_GP_CPU_SPRITES) != 0;
    sys->options.gfxKeepShown = (f & H64_GP_KEEP_SHOWN) != 0;
    sys->options.gfxMaskToTile = (f & H64_GP_MASK_TO_TILE) != 0;
    if (f & H64_GP_FPU_NO_TRAPS) sys->cpu.fpuNoTraps = 1;
    sys->cpu.laxAlign64 = (f & H64_GP_LAX_ALIGN64) != 0;
    sys->cpu.laxAlign = 0;
    sys->cpu.noOvTrap = (f & H64_GP_NO_OV_TRAP) != 0;
    if (!sys->options.strictCpu)
    {
        // ROM hacks are made on PC emulators (Project64, mupen64plus) that
        // let through what stops the console: a ROM DMA from an odd address,
        // FPU exceptions, doubleword accesses 4 bytes off, halfword and word
        // accesses off alignment, integer overflows.
        // Games made for the console never do these (they would stop there),
        // so every game gets that tolerance; strictCpu keeps the console's way.
        sys->options.piOddCart = 1;
        sys->cpu.fpuNoTraps = 1;
        sys->cpu.laxAlign64 = 1;
        sys->cpu.laxAlign = 1;
        sys->cpu.noOvTrap = 1;
    }
}

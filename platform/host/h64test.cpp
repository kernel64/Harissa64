// h64test - Harissa64 V2 headless runner.
//
//   h64test --unit                       run the unit tests
//   h64test --rom FILE [options]         run a ROM
//     --frames N          stop after N VI frames (default 600)
//     --seconds S         stop after S emulated seconds (overrides --frames)
//     --dillon            stop when r30 becomes non-zero (Dillonb/n64-tests: -1 = pass)
//     --until TEXT        stop when an ISViewer line contains TEXT
//     --info              print the ROM header and exit
//     --game-db DIR       with --info: the ROM browser's game information from the database files in DIR
//     --state             print the CPU state at the end
//     --trace-exc N       print the first N exceptions (not interrupts)
//     --fb-png FILE       write the framebuffer the VI shows at the end (raw, no VI filtering)
//   --verbose             debug log level
// Exit code: 0 normally, 1 for a failed unit test or Dillonb test, 2 for bad usage.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "../../core/rdp/h64_rdp_hires.h"
#include "../../core/common/h64_types.h"
#include "../../core/common/h64_endian.h"
#include "../../core/cart/h64_zip.h"
#include "../../core/cart/h64_gameinfo.h"
#include "../../core/common/h64_log.h"
#include "../../core/common/h64_version.h"
#include "../../core/system/h64_system.h"
#include "../../core/system/h64_profile.h"
#include "../../core/dynarec/h64_lockstep.h"
#include "../../core/dynarec/h64_jit_internal.h"
#include "../../core/rsp/h64_rsp_jit.h"
#include "../../core/vi/h64_vi.h"
#include "../../core/rdp/h64_rdp.h"
#include "../../core/rdp/h64_rdp_state.h"
#include "../../core/pif/h64_input_script.h"
#include "../../core/savestate/h64_state.h"
#include "../../core/common/h64_fenv.h"
#include "../../render/api.h"
#include "png_write.h"
#include "h64_rtdump.h"
#include "h64_gfxcheck.h"
#include "../../core/cheat/h64_cheat.h"
#include "../../core/ra/h64_ra.h"
extern "C" {
#include "../../third_party/rcheevos/include/rc_runtime.h"
}

// --ra-trigger MEMADDR: RetroAchievements conditions (the site's "MemAddr"
// syntax) checked once a frame by rcheevos, as an achievement would be.
static rc_runtime_t s_raRuntime;
static H64System *s_raSys;
static uint32_t RC_CCONV ra_read(uint32_t address, uint8_t *buffer, uint32_t count, void *ud)
{
    return h64_ra_read((const H64System *)ud, address, buffer, count);
}
static void RC_CCONV ra_event(const rc_runtime_event_t *e)
{
    if (e->type == RC_RUNTIME_EVENT_ACHIEVEMENT_TRIGGERED)
        printf("[ra] achievement %u triggered at frame %u\n", (unsigned)e->id, s_raSys->vi.frames);
    else if (e->type == RC_RUNTIME_EVENT_ACHIEVEMENT_ACTIVATED)
        printf("[ra] achievement %u active from frame %u\n", (unsigned)e->id, s_raSys->vi.frames);
}
static void ra_frame(H64System *sys) { rc_runtime_do_frame(&s_raRuntime, ra_event, ra_read, sys, NULL); }
// --rdp-dump: the scene recorder sees every VI, after the achievements if any.
static int s_raOn;
static void vi_hooks(H64System *sys) { if (s_raOn) ra_frame(sys); h64_rtdump_vi(sys); }
#include "../../tests/unit/unit_tests.h"

#ifdef _WIN32
// A crash prints where it happened (function, file, line, then the callers;
// names need the PDB: build-msvc is RelWithDebInfo-like enough for functions).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *e)
{
    HANDLE proc = GetCurrentProcess(), thread = GetCurrentThread();
    CONTEXT ctx = *e->ContextRecord;
    STACKFRAME64 sf;
    int n;
    fflush(stdout);
    fprintf(stderr, "[crash] exception %08lX at %p\n", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    SymInitialize(proc, NULL, TRUE);
    memset(&sf, 0, sizeof(sf));
    sf.AddrPC.Offset = ctx.Rip; sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;
    for (n = 0; n < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &sf, &ctx, NULL, SymFunctionTableAccess64,
                                      SymGetModuleBase64, NULL) && sf.AddrPC.Offset; n++)
    {
        char buf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
        IMAGEHLP_LINE64 line;
        DWORD64 d64 = 0;
        DWORD d = 0;
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        line.SizeOfStruct = sizeof(line);
        if (SymFromAddr(proc, sf.AddrPC.Offset, &d64, sym))
        {
            if (SymGetLineFromAddr64(proc, sf.AddrPC.Offset, &d, &line))
                fprintf(stderr, "[crash]   %s (%s:%lu)\n", sym->Name, line.FileName, line.LineNumber);
            else
                fprintf(stderr, "[crash]   %s+0x%llX\n", sym->Name, (unsigned long long)d64);
        }
        else
            fprintf(stderr, "[crash]   %016llX\n", (unsigned long long)sf.AddrPC.Offset);
    }
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

static void stdout_sink(int level, const char *line)
{
    FILE *f = level <= H64_LOG_WARN ? stderr : stdout;
    fprintf(f, "%s\n", line);
    fflush(f);
}

// ---- Executable memory for the recompiler (ppc64 Linux, used under QEMU) ----
#if H64_JIT_CAN_RUN && defined(__linux__)
#include <sys/mman.h>
static void *exec_alloc(u32 size)
{
    void *p = mmap(0, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? 0 : p;
}
static void flush_icache(void *addr, u32 len) { __builtin___clear_cache((char *)addr, (char *)addr + len); }
#else
static void *exec_alloc(u32 size) { (void)size; return 0; }
static void flush_icache(void *addr, u32 len) { (void)addr; (void)len; }
#endif

#if defined(__linux__) && defined(__powerpc64__)
// Static ppc64 build: report where a stack-protector check failed (resolve
// the addresses with powerpc64-linux-gnu-addr2line -f -e build-ppc64/h64test).
extern "C" void __stack_chk_fail(void)
{
    fprintf(stderr, "STACK SMASH in the function returning to %p\n", __builtin_return_address(0));
    abort();
}
#endif

static int enable_jit(H64System *sys)
{
    const u32 size = 16u << 20;   // as on the Xbox
    void *mem = exec_alloc(size);
    if (!mem || h64_jit_init(sys, mem, size, flush_icache))
    {
        fprintf(stderr, "the recompiler needs a PowerPC host (ppc64 big-endian Linux or the Xbox 360)\n");
        return -1;
    }
    return 0;
}

// The RSP recompiler (--rsp-jit): 2 MB of code memory, as on the Xbox.
static int enable_rsp_jit(H64System *sys)
{
    const u32 size = 2u << 20;
    void *mem = exec_alloc(size);
    if (!mem || h64_rsp_jit_init(sys, mem, size, flush_icache))
    {
        fprintf(stderr, "the RSP recompiler needs a PowerPC host (ppc64 big-endian Linux or the Xbox 360)\n");
        return -1;
    }
    return 0;
}

static const char *s_untilText = 0;
static int s_untilHit = 0;

static void isv_sink(void *user, const char *line)
{
    H64System *sys = (H64System *)user;
    printf("[isv] %s\n", line);
    fflush(stdout);
    if (s_untilText && strstr(line, s_untilText))
    {
        s_untilHit = 1;
        sys->stop = 1;
    }
}

static int s_traceExc = 0;

// --trace-exc: prints the first N non-interrupt exceptions.
static unsigned long long s_excCount[32];   // every exception, by code (printed at the end)

// --jit-prof FILE: the blocks by PowerPC words fetched (entries x hot words),
// the hot code they cover, and the top blocks' MIPS and PowerPC words into
// FILE (vpc, MIPS count, PowerPC count, MIPS words, PowerPC words; host order).
static int prof_cmp(const void *a, const void *b)
{
    const H64JitBlock *x = *(const H64JitBlock *const *)a, *y = *(const H64JitBlock *const *)b;
    double wx = (double)x->execCount * x->hotWords, wy = (double)y->execCount * y->hotWords;
    return wx < wy ? 1 : wx > wy ? -1 : 0;
}

// --rsp-prof FILE: RSP instructions run, per (IMEM address, instruction word):
// overlays loaded at the same address count apart. Interpreter path only.
extern void (*h64_rsp_prof_hook)(u32 pc, u32 op);
static std::unordered_map<u64, u64> s_rspProf;
static void rsp_prof_hook(u32 pc, u32 op) { s_rspProf[(u64)pc << 32 | op]++; }

static void rsp_prof_report(const char *file)
{
    std::vector<std::pair<u64, u64> > v(s_rspProf.begin(), s_rspProf.end());
    u64 total = 0;
    size_t i;
    FILE *f = fopen(file, "w");
    if (!f) return;
    for (i = 0; i < v.size(); i++) total += v[i].second;
    std::sort(v.begin(), v.end());   // by address, then word
    fprintf(f, "# RSP instructions: %llu\n# pc word count\n", (unsigned long long)total);
    for (i = 0; i < v.size(); i++)
        fprintf(f, "%03X %08X %llu\n", (u32)(v[i].first >> 32), (u32)v[i].first, (unsigned long long)v[i].second);
    fclose(f);
    printf("[run] RSP profile: %llu instructions, %u (pc, word) pairs written to %s\n", (unsigned long long)total, (u32)v.size(), file);
}

static void jit_prof_report(H64System *sys, const char *file)
{
    H64Jit *j = sys->jit;
    H64JitBlock **v = (H64JitBlock **)malloc(sizeof(H64JitBlock *) * (j->blockCount + 1));
    u32 i, n = 0;
    double words = 0, insns = 0, hotSet = 0, liveHot = 0;
    FILE *f = fopen(file, "wb");
    for (i = 0; i < j->blockCount; i++)
    {
        H64JitBlock *b = &j->blocks[i];
        if (!b->execCount) continue;
        v[n++] = b;
        words += (double)b->execCount * b->hotWords;
        insns += (double)b->execCount * b->insns;
        hotSet += b->hotWords * 4.0;
    }
    for (i = 0; i < j->blockCount; i++) liveHot += j->blocks[i].hotWords * 4.0;
    qsort(v, n, sizeof(v[0]), prof_cmp);
    printf("[jprof] %u blocks entered (of %u), hot code entered %.0f KB (all %.0f KB); entries x MIPS instructions %.0f, x hot words %.0f (%.1f words per MIPS instruction)\n",
           n, j->blockCount, hotSet / 1024, liveHot / 1024, insns, words, insns ? words / insns : 0.0);
    for (i = 0; i < n && i < 40; i++)
    {
        H64JitBlock *b = v[i];
        printf("[jprof] %08X %2u insns %4u words (%.1f/insn) entered %8u  %.1f%% of fetched words\n", b->vpc, b->insns, b->hotWords,
               (double)b->hotWords / b->insns, b->execCount, 100.0 * b->execCount * b->hotWords / words);
        if (f)
        {
            u32 hdr[3], k;
            hdr[0] = b->vpc; hdr[1] = b->insns; hdr[2] = b->hotWords;
            fwrite(hdr, 4, 3, f);
            for (k = 0; k < b->insns; k++) { u32 w = h64_load_be32(sys->rdram + b->paddr + 4 * k); fwrite(&w, 4, 1, f); }
            fwrite(b->body, 4, b->hotWords, f);
        }
    }
    if (f) fclose(f);
    free(v);
}
static void exc_hook(void *user, int code)
{
    H64System *sys = (H64System *)user;
    H64Cpu *c = &sys->cpu;
    s_excCount[code & 31]++;
    if (code == 15 && s_excCount[15] <= 4)   // floating point: what trapped
        printf("[exc] FPE at pc %08X (delay slot %d), fcr31 %08X, last op %08X, instr #%llu\n", (u32)c->curPc, c->curInDelaySlot,
               (u32)c->fcr31, c->lastOp, (unsigned long long)c->instructions);
    if (s_traceExc <= 0) return;
    // Interrupts are only reported when EPC points outside RDRAM (a corrupted PC).
    if (code == EXC_INT && ((u32)c->cop0[CP0_EPC] & 0xFF800000u) == 0x80000000u) return;
    {
        u32 p, op = 0;
        if (h64_cpu_translate_debug(c, c->curPc, &p)) h64_bus_read32(sys, p, &op);
        printf("[exc] opcode %08X, last PCs:", op);
        {
            int k;
            for (k = 0; k < 32; k++)
                printf("%s%08X", (k % 8) ? " " : "\n[exc]   ", c->pcHistory[(c->pcHistoryPos + k) & 31]);
            printf("\n[exc]   last jumps:");
            for (k = 0; k < 16; k++)
                printf("%s%08X->%08X", (k % 4) ? " " : "\n[exc]   ", c->jumpFrom[(c->jumpPos + k) & 15], c->jumpTo[(c->jumpPos + k) & 15]);
            printf("\n");
        }
    }
    s_traceExc--;
    printf("[exc] code %d at pc %08X%s, badvaddr %08X%08X, ra %08X, sr %08X, instr #%llu\n", code, (u32)c->curPc,
           c->curInDelaySlot ? " (delay slot)" : "", (u32)(c->cop0[CP0_BADVADDR] >> 32), (u32)c->cop0[CP0_BADVADDR],
           (u32)c->gpr[31], (u32)c->cop0[CP0_STATUS], (unsigned long long)c->instructions);
}

static int s_watchCount = 0;
static H64System *s_sysForStop = 0;
static int s_jumpStop = 0;

// --watch-pc: prints GPRs and 0x40 bytes at k0+0x100 the first 6 times PC is reached.
// --log-pc: one line per execution of that pc (ra, a0..a3), up to 400.
static int s_logPcCount;
static u32 s_logPcA0;   // --log-pc PC:A0: only when a0 matches
static u32 s_logWord;   // --log-word ADDR: that RDRAM word on each --log-pc line
// --poke FIRST[-LAST]:ADDR=VALUE[:SIZE]: RDRAM written (big-endian, SIZE 1, 2 or 4 bytes, default 4) at
// every run slice of those VI frames (moving a character, setting a game variable for a check).
struct PokeEv { u32 first, last, addr, value, size; };
static PokeEv s_pokes[64];
static int s_pokeCount;
static void apply_pokes(H64System *sys)
{
    int k;
    for (k = 0; k < s_pokeCount; k++)
    {
        const PokeEv *p = &s_pokes[k];
        u32 a = p->addr & 0x7FFFFF;
        if (sys->vi.frames < p->first || sys->vi.frames > p->last || a + p->size > H64_RDRAM_SIZE) continue;
        if (p->size == 1) sys->rdram[a] = (u8)p->value;
        else if (p->size == 2) h64_store_be16(sys->rdram + a, (u16)p->value);
        else h64_store_be32(sys->rdram + a, p->value);
    }
}
static u32 s_logFrom;   // --log-from FRAME: --log-pc lines from that VI frame
static void log_pc_hook(void *user)
{
    H64System *sys = (H64System *)user;
    H64Cpu *c = &sys->cpu;
    if (sys->vi.frames < s_logFrom) return;
    if (s_logPcA0 && (u32)c->gpr[4] != s_logPcA0) return;
    if (s_logPcCount++ >= 400) return;
    printf("[logpc] %08X #%llu frame %u ra %08X a0 %08X a1 %08X a2 %08X a3 %08X sp %08X [%08X]\n", (u32)c->curPc, (unsigned long long)c->instructions,
           sys->vi.frames, (u32)c->gpr[31], (u32)c->gpr[4], (u32)c->gpr[5], (u32)c->gpr[6], (u32)c->gpr[7], (u32)c->gpr[29],
           s_logWord ? h64_load_be32(sys->rdram + (s_logWord & 0x7FFFFC)) : 0);
}

static void watch_hook(void *user)
{
    H64System *sys = (H64System *)user;
    H64Cpu *c = &sys->cpu;
    int i;
    {
        // Only report dispatches whose saved PC (k0+0x11C) is outside RDRAM.
        u32 p, epc = 0;
        if (h64_cpu_translate_debug(c, c->gpr[26] + 0x11C, &p)) h64_bus_read32(sys, p, &epc);
        if ((epc & 0xFF800000u) == 0x80000000u) return;
    }
    if (s_watchCount++ >= 3) return;
    printf("[watch] pc %08X #%llu:", (u32)c->curPc, (unsigned long long)c->instructions);
    for (i = 1; i < 32; i++)
        printf("%s r%d=%08X%08X", (i % 4) == 1 ? "\n[watch]  " : "", i, (u32)(c->gpr[i] >> 32), (u32)c->gpr[i]);
    printf("\n[watch]   mem[k0..k0+0x130]:");
    for (i = 0; i < 76; i++)
    {
        u32 p, v = 0;
        if (i % 8 == 0) printf("\n[watch]   +%03X:", 4 * i);
        if (h64_cpu_translate_debug(c, c->gpr[26] + 4 * i, &p)) h64_bus_read32(sys, p, &v);
        printf(" %08X", v);
    }
    printf("\n");
}

// --jump-limit: stops at the first jump/ERET to KSEG0 at or above the limit.
static void jump_hook(void *user, u32 from, u32 to)
{
    H64System *sys = (H64System *)user;
    H64Cpu *c = &sys->cpu;
    int k;
    printf("[jump] %08X -> %08X at instr #%llu, epc %08X, sr %08X, ra %08X, k0 %08X\n[jump] last PCs:", from, to,
           (unsigned long long)c->instructions, (u32)c->cop0[CP0_EPC], (u32)c->cop0[CP0_STATUS], (u32)c->gpr[31], (u32)c->gpr[26]);
    for (k = 0; k < 32; k++)
        printf("%s%08X", (k % 8) ? " " : "\n[jump]   ", c->pcHistory[(c->pcHistoryPos + k) & 31]);
    printf("\n");
    sys->stop = 1;
    s_jumpStop = 1;
    c->jumpHook = 0;
}

// --stop-on-nops: stops after 1000 consecutive NOPs (running through empty memory).
static void nop_hook(void *user)
{
    H64System *sys = (H64System *)user;
    H64Cpu *c = &sys->cpu;
    int k;
    printf("[nops] 1000 NOPs ending at %08X, instr #%llu; last jumps:", (u32)c->curPc, (unsigned long long)c->instructions);
    for (k = 0; k < 16; k++)
        printf("%s%08X->%08X", (k % 4) ? " " : "\n[nops]   ", c->jumpFrom[(c->jumpPos + k) & 15], c->jumpTo[(c->jumpPos + k) & 15]);
    printf("\n");
    sys->stop = 1;
    s_jumpStop = 1;
    c->nopHook = 0;
}

static u8 *read_file(const char *path, u32 *size);

// --game-db DIR: what the ROM browser would show for this ROM, from the
// database files in DIR (the console's art\games\db\ folder, or the one
// tools/fetch_game_art.py fills).
static void print_game_info(const char *dir, const H64Rom *rom, const char *romPath)
{
    H64GameDb *db = h64_gamedb_new();
    H64GameInfo gi;
    char covers[8][128], stem[256], key[16], text[4096];
    const char *base = romPath, *p;
    int i, n = 0;
    for (p = romPath; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    strncpy(stem, base, sizeof(stem) - 1);
    stem[sizeof(stem) - 1] = 0;
    if (strrchr(stem, '.')) *strrchr(stem, '.') = 0;
    for (i = 0; i < H64_GAMEDB_FILE_COUNT; i++)
    {
        char path[1024];
        u32 len;
        u8 *data;
        snprintf(path, sizeof(path), "%s/%s", dir, h64_gamedb_files[i].file);
        data = read_file(path, &len);
        if (!data) { printf("[gameinfo] missing %s\n", path); continue; }
        printf("[gameinfo] %s: %d games\n", h64_gamedb_files[i].file,
               h64_gamedb_files[i].json ? h64_gamedb_add_gamedb_json(db, (const char *)data, len) : h64_gamedb_add_dat(db, (const char *)data, len));
        free(data);
    }
    h64_gameinfo_key(rom->gameCode, rom->crc1, key);
    h64_gameinfo_clear(&gi);
    printf("[gameinfo] key %s, code %s, version %d: %s\n", key, rom->gameCode, rom->version,
           h64_gamedb_lookup(db, rom->gameCode, rom->version, stem, &gi, covers, 8, &n) ? "found" : "NOT FOUND");
    for (i = 0; i < n; i++) printf("[gameinfo] box art %d: %s\n", i + 1, covers[i]);
    h64_gameinfo_format(&gi, text, sizeof(text));
    printf("%s", text);
    h64_gamedb_free(db);
}

static u8 *read_file(const char *path, u32 *size)
{
    FILE *f = fopen(path, "rb");
    u8 *data;
    long len;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = (u8 *)malloc(len > 0 ? (size_t)len : 1);
    if (data && fread(data, 1, (size_t)len, f) != (size_t)len) { free(data); data = 0; }
    fclose(f);
    *size = (u32)len;
    return data;
}

// --async CYCLES: the Xbox's worker path (graphics tasks busy CYCLES, audio
// 100000), with each job run at once on this thread.
static u32 s_ticket;
static u32 async_start(void *user, void (*job)(void *arg), void *arg) { (void)user; job(arg); return ++s_ticket; }
static void async_wait(void *user) { (void)user; }
static void async_wait_ticket(void *user, u32 ticket) { (void)user; (void)ticket; }
static void async_audio_start(void *user, void (*job)(void *arg), void *arg) { (void)user; job(arg); }

static void print_state(H64System *sys)
{
    H64Cpu *c = &sys->cpu;
    int i;
    printf("pc=%08X%08X instructions=%llu cycles=%llu count=%08X frames=%u\n", (u32)(c->pc >> 32), (u32)c->pc,
           (unsigned long long)c->instructions, (unsigned long long)c->cycles, h64_cpu_count(c), sys->vi.frames);
    for (i = 0; i < 32; i++)
        printf("r%-2d=%08X%08X%s", i, (u32)(c->gpr[i] >> 32), (u32)c->gpr[i], (i % 4) == 3 ? "\n" : "  ");
    printf("status=%08X cause=%08X epc=%08X%08X badvaddr=%08X%08X mi_intr=%02X mi_mask=%02X\n",
           (u32)c->cop0[CP0_STATUS], (u32)c->cop0[CP0_CAUSE], (u32)(c->cop0[CP0_EPC] >> 32), (u32)c->cop0[CP0_EPC],
           (u32)(c->cop0[CP0_BADVADDR] >> 32), (u32)c->cop0[CP0_BADVADDR], sys->mi.intr, sys->mi.mask);
    printf("sp status=%08X pc=%03X | dpc start=%06X end=%06X current=%06X status=%08X hleSyncPending=%u\n", sys->rsp.status,
           sys->rsp.pc & 0xFFF, sys->dp.start, sys->dp.end, sys->dp.current, sys->dp.status, sys->dp.hleSyncPending);
    printf("si status=%08X pi status=%08X ai status=%08X | events (cycles from now, - none):", sys->si.status, sys->pi.regs[4], sys->ai.status);
    for (i = 0; i < H64_EV_COUNT; i++)
        if (sys->sched.when[i] == H64_NEVER) printf(" -");
        else printf(" %lld", (long long)(sys->sched.when[i] - sys->cpu.cycles));
    printf(" (COMPARE VI AI PI SI SP DP RSP)\n");
    printf("fcr31=%08X\n", sys->cpu.fcr31);
    printf("vi regs:");
    for (i = 0; i < 14; i++) printf(" %08X", sys->vi.regs[i]);
    printf("\n");
    printf("vi origin=%06X width=%u | colour image %06X width %u\n", sys->vi.regs[1] & 0xFFFFFF, sys->vi.regs[2] & 0xFFF,
           h64_rdp_state(sys)->colorAddr & 0xFFFFFF, h64_rdp_state(sys)->colorWidth);
    printf("last jumps:");
    for (i = 0; i < 16; i++)
        printf("%s%08X->%08X", (i % 4) ? " " : "\n  ", c->jumpFrom[(c->jumpPos + i) & 15], c->jumpTo[(c->jumpPos + i) & 15]);
    printf("\n");
}

// ---- Input script: "BUTTON@first[-last],..." in VI frames, e.g. "START@300-305,A@600".
// Buttons: A B Z START L R DU DD DL DR CU CD CL CR, or X=n / Y=n for the stick.


static H64InputScript s_script;

static int parse_input(const char *script) { return h64_input_script_parse(&s_script, script); }

// --null-renderer: the configuration of a GPU renderer without a GPU (the
// software RDP keeps state only; primitives are counted, not drawn).
// --render-hash: a hash of everything a GPU renderer receives (RDP commands
// and HLE triangles, vertex fields bit for bit): when it does not change, the
// Xbox renderer draws the same thing (tests/scripts/run_states.py).
static u32 s_nullTris, s_nullCmds, s_renderHash = 0x811C9DC5u;
static void hash_word(u32 v)
{
    u32 k;
    for (k = 0; k < 4; k++) s_renderHash = (s_renderHash ^ ((v >> (k * 8)) & 0xFF)) * 16777619u;
}
static void hash_vertex(const H64RenderVertex *v)
{
    u32 w[10];
    u32 k;
    memcpy(w, v, sizeof(w));
    for (k = 0; k < 10; k++) hash_word(w[k]);
}
// What a GPU renderer leaves to the software RDP in memory (profile
// gfxSoftSmall): off-screen images whole. Copies of the frame itself into
// them come out black here (there is no frame).
static void null_command(H64System *sys, const u64 *w, u32 n)
{
    H64RdpState *st = h64_rdp_state(sys);
    u32 op = (u32)(w[0] >> 56) & 0x3F, lo, hi;
    int draws = op == 0x24 || op == 0x25 || op == 0x36 || (op >= 0x08 && op <= 0x0F);
    if (draws && h64_rdp_small_image(sys, st, op))
    {
        h64_rdp_draw_small(sys, w, n, &lo, &hi);
        h64_jit_notify_write(sys, lo, hi - lo);
    }
    else
        h64_rdp_command(sys, w, n);
}
static void null_rdp(void *user, const u64 *w, u32 n)
{
    u32 k;
    for (k = 0; k < n; k++) { hash_word((u32)(w[k] >> 32)); hash_word((u32)w[k]); }
    s_nullCmds++;
    h64_rtdump_rdp((H64System *)user, w, n);
    null_command((H64System *)user, w, n);
}
static void null_triangle(void *user, const H64RenderVertex *a, const H64RenderVertex *b, const H64RenderVertex *c,
                          u32 flags, u32 tile, u32 levels)
{
    h64_rtdump_triangle((H64System *)user, a, b, c, flags, tile, levels);
    hash_vertex(a); hash_vertex(b); hash_vertex(c);
    hash_word(flags); hash_word(tile); hash_word(levels);
    s_nullTris++;
    if (h64_rdp_small_image((H64System *)user, h64_rdp_state((H64System *)user), 0x08))
    {
        u64 w[22];
        u32 n = h64_rdp_build_triangle(a, b, c, flags, tile, levels, w);
        null_command((H64System *)user, w, n);
    }
}
static void null_viewport(void *user, float x0, float x1)
{
    u32 b0, b1;
    memcpy(&b0, &x0, 4);
    memcpy(&b1, &x1, 4);
    h64_rtdump_viewport((H64System *)user, x0, x1);
    hash_word(0x49u); hash_word(b0); hash_word(b1);   // only sent in 16:9 (--keep-offscreen)
}
static H64Renderer s_nullRenderer;
// --rdp-dump-soft: records while the software RDP draws (diagnosis: RDRAM
// changes then include what the RDP drew, so a replay is not independent).
static void rec_rdp(void *user, const u64 *w, u32 n)
{
    h64_rtdump_rdp((H64System *)user, w, n);
    h64_rdp_command((H64System *)user, w, n);
}
static void rec_triangle(void *user, const H64RenderVertex *a, const H64RenderVertex *b, const H64RenderVertex *c,
                         u32 flags, u32 tile, u32 levels)
{
    u64 w[22];
    u32 n = h64_rdp_build_triangle(a, b, c, flags, tile, levels, w);
    h64_rtdump_triangle((H64System *)user, a, b, c, flags, tile, levels);
    h64_rdp_command((H64System *)user, w, n);
}
static void h64_rtdump_viewport_cb(void *user, float x0, float x1) { h64_rtdump_viewport((H64System *)user, x0, x1); }
static int s_recSoft;
static const char *s_gfxCheckDir;   // --hle-gfx-check DIR

// --pad-plug P:FIRST-LAST: port P (2-4) plugged in only during VI frames
// FIRST..LAST (a controller connected or removed while the game runs).
static int s_plugPort, s_plugFirst, s_plugLast = -1;

static const char *hiresKeysPath;   // --hires-keys FILE: the Rice texture keys seen (h64_rdp_hires.cpp)

static void apply_input(H64System *sys)
{
    h64_input_script_apply(&s_script, sys);
    if (s_plugPort >= 2 && s_plugPort <= 4)
    {
        u32 bit = 1u << (s_plugPort - 1);
        int f = (int)sys->vi.frames;
        if (f >= s_plugFirst && (s_plugLast < 0 || f <= s_plugLast)) sys->padMask |= bit;
        else sys->padMask &= ~bit;
    }
}

// ---- Audio capture to WAV ----
struct WavCapture { u8 *data; u32 size, cap, rate, buffers, maxLen, minLen; };

static void wav_sink(void *user, const u8 *samples, u32 len, u32 rate)
{
    WavCapture *w = (WavCapture *)user;
    u32 i;
    if (!w->rate) w->rate = rate;
    w->buffers++;
    if (len > w->maxLen) w->maxLen = len;
    if (!w->minLen || len < w->minLen) w->minLen = len;
    if (w->size + len > w->cap)
    {
        u32 cap = w->cap ? w->cap * 2 : 1 << 20;
        while (cap < w->size + len) cap *= 2;
        w->data = (u8 *)realloc(w->data, cap);
        w->cap = cap;
    }
    for (i = 0; i + 1 < len; i += 2)   // big-endian -> little-endian samples
    {
        w->data[w->size + i] = samples[i + 1];
        w->data[w->size + i + 1] = samples[i];
    }
    w->size += len & ~1u;
}

static void put_le32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static int wav_write(const char *path, const WavCapture *w)
{
    u8 h[44];
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    memcpy(h, "RIFF", 4); put_le32(h + 4, 36 + w->size); memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16); h[20] = 1; h[21] = 0; h[22] = 2; h[23] = 0;   // PCM, stereo
    put_le32(h + 24, w->rate); put_le32(h + 28, w->rate * 4); h[32] = 4; h[33] = 0; h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4); put_le32(h + 40, w->size);
    fwrite(h, 1, 44, f);
    if (w->size) fwrite(w->data, 1, w->size, f);
    fclose(f);
    return 0;
}

static int run_rom(const char *path, int argc, char **argv, int first)
{
    static WavCapture wav;
    static struct { u32 frame; const char *path; int done, raw; } shots[128];
    int shotCount = 0;
    const char *wavPath = 0;
    const char *saveDir = 0;
    const char *loadState = 0, *saveStatePath = 0;
    u32 pokeAddr[16], pokeVal[16], pokeCount = 0;
    u32 probeX = 0, probeY = 0, probeFrame = 0, probeCount = 2;
    int probe = 0;
    u32 saveStateFrame = 0;
    int stateSaved = 0;
    char saveDirSep[512];
    H64System *sys;
    u8 *file;
    u32 size;
    u32 watchPc = 0, jumpLimit = 0;
    int logPc = 0, gfxCostLog = 0, gfxTiming = 0, keepOffscreen = 0, noProfile = 0, padCount = 1, strictCpu = 0, noOmInit = 0; u32 gameFlags = 0;
    int profileInfo = 0, renderHash = 0, inputAfterLoad = 0; u32 moreFrames = 0;
    u32 rdpLogFrame = 0, peekVa = 0;
    const char *cheatFile = NULL, *cheatOn[16];
    int wsPatch = 0;
    int cheatOnCount = 0, cheatList = 0;
    const char *raTrigger[8];
    int raCount = 0, raHash = 0;
    u32 watchWord = 0, watchLast = 0, watchReports = 0;
    int stopOnNops = 0;
    const char *fbPng = 0, *rawPng = 0, *dumpRam = 0, *jitDump = 0, *jitProf = 0, *gameDb = 0, *rspProf = 0;
    int useJit = 0, lockstep = 0, noRdp = 0, hleAudio = 0, hleGfx = 0, nullRenderer = 0;
    u32 asyncCycles = 0;
    u32 traceFrames = 0, traceStep = 0;
    int noDpcMerge = 0, noLazyPi = 0;
    int jitOps = 0, noJitFpu = 0, cpi = 1, cpiGiven = 0, noLink = 0, noRegCache = 0, noFpCache = 0, fastFpu = 0, fullExits = 0, noSuper = 0, noRspLoopSkip = 0, rspJit = 0, rspJitCheck = 0, noRspVec = 0, noStatusFast = 0;
    H64System *ref = 0;
    int i, frames = 600, dillon = 0, info = 0, state = 0, result = 0;
    double seconds = 0;
    u64 limit;

    for (i = first; i < argc; i++)
    {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--dillon")) dillon = 1;
        else if (!strcmp(argv[i], "--until") && i + 1 < argc) s_untilText = argv[++i];
        else if (!strcmp(argv[i], "--info")) info = 1;
        else if (!strcmp(argv[i], "--game-db") && i + 1 < argc) { gameDb = argv[++i]; info = 1; }
        else if (!strcmp(argv[i], "--state")) state = 1;
        else if (!strcmp(argv[i], "--trace-exc") && i + 1 < argc) s_traceExc = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--watch-pc") && i + 1 < argc) watchPc = (u32)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "--gfx-cost-log")) gfxCostLog = 1;
        else if (!strcmp(argv[i], "--keep-offscreen")) keepOffscreen = 1;
        else if (!strcmp(argv[i], "--ws-patch")) keepOffscreen = wsPatch = 1;   // 16:9 with the game's widescreen patch
        else if (!strcmp(argv[i], "--ws-auto")) keepOffscreen = wsPatch = 2;    // 16:9 with the automatic guPerspective patch
        else if (!strcmp(argv[i], "--no-profile")) noProfile = 1;
        else if (!strcmp(argv[i], "--no-om-init")) noOmInit = 1;
        else if (!strcmp(argv[i], "--profile-info")) profileInfo = 1;
        else if (!strcmp(argv[i], "--more-frames") && i + 1 < argc) moreFrames = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--input-after-load")) inputAfterLoad = 1;
        else if (!strcmp(argv[i], "--strict")) strictCpu = 1;
        else if (!strcmp(argv[i], "--gameflags") && i + 1 < argc) { gameFlags = (u32)strtoul(argv[++i], 0, 16); noProfile = 2; }
        else if (!strcmp(argv[i], "--rdp-log") && i + 1 < argc) rdpLogFrame = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--jit-inval") && i + 1 < argc) h64_jit_log_invalidations((u32)atoi(argv[++i]));   // log writes that drop blocks
        else if (!strcmp(argv[i], "--peek") && i + 1 < argc) peekVa = (u32)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "--cheats") && i + 1 < argc) cheatFile = argv[++i];   // mupencheat.txt or a user's file
        else if (!strcmp(argv[i], "--cheat") && i + 1 < argc && cheatOnCount < 16) cheatOn[cheatOnCount++] = argv[++i];   // N or N:choice
        else if (!strcmp(argv[i], "--cheat-list")) cheatList = 1;
        else if (!strcmp(argv[i], "--ra-trigger") && i + 1 < argc && raCount < 8) raTrigger[raCount++] = argv[++i];
        else if (!strcmp(argv[i], "--ra-hash")) raHash = 1;
        else if (!strcmp(argv[i], "--gfx-timing")) gfxTiming = 1;
        else if (!strcmp(argv[i], "--log-word") && i + 1 < argc) s_logWord = (u32)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "--log-from") && i + 1 < argc) s_logFrom = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--poke") && i + 1 < argc && s_pokeCount < 64)
        {
            char *p;
            PokeEv *e = &s_pokes[s_pokeCount++];
            e->first = e->last = (u32)strtoul(argv[++i], &p, 10);
            if (*p == '-') e->last = (u32)strtoul(p + 1, &p, 10);
            e->addr = *p == ':' ? (u32)strtoul(p + 1, &p, 16) : 0;
            e->value = *p == '=' ? (u32)strtoul(p + 1, &p, 16) : 0;
            e->size = *p == ':' ? (u32)strtoul(p + 1, &p, 10) : 4;
            if (e->size != 1 && e->size != 2) e->size = 4;
        }
        else if (!strcmp(argv[i], "--watch-word") && i + 1 < argc) watchWord = (u32)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "--log-pc") && i + 1 < argc)
        {
            char *colon;
            watchPc = (u32)strtoul(argv[++i], &colon, 16);
            if (*colon == ':') s_logPcA0 = (u32)strtoul(colon + 1, 0, 16);
            logPc = 1;
        }
        else if (!strcmp(argv[i], "--jump-limit") && i + 1 < argc) jumpLimit = (u32)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "--stop-on-nops")) stopOnNops = 1;
        else if (!strcmp(argv[i], "--fb-png") && i + 1 < argc) fbPng = argv[++i];
        else if (!strcmp(argv[i], "--raw-png") && i + 1 < argc) rawPng = argv[++i];
        else if (!strcmp(argv[i], "--dump-ram") && i + 1 < argc) dumpRam = argv[++i];
        else if (!strcmp(argv[i], "--jit-dump") && i + 1 < argc) jitDump = argv[++i];
        else if (!strcmp(argv[i], "--jit-prof") && i + 1 < argc) jitProf = argv[++i];
        else if (!strcmp(argv[i], "--rsp-prof") && i + 1 < argc) rspProf = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wavPath = argv[++i];
        else if (!strcmp(argv[i], "--save-dir") && i + 1 < argc) saveDir = argv[++i];
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) loadState = argv[++i];
        else if (!strcmp(argv[i], "--poke") && i + 1 < argc && pokeCount < 16)   // ADDR:VALUE (hex): an RDRAM word, after --load-state
        {
            char *colon;
            pokeAddr[pokeCount] = (u32)strtoul(argv[++i], &colon, 16) & 0x7FFFFC;
            pokeVal[pokeCount++] = *colon == ':' ? (u32)strtoul(colon + 1, 0, 16) : 0;
        }
        else if (!strcmp(argv[i], "--probe") && i + 1 < argc)
        {
            // --probe X,Y,FRAME[,COUNT]: log every RDP pixel write at (X, Y) during COUNT VI frames from FRAME (default 2; software RDP).
            if (sscanf(argv[++i], "%u,%u,%u,%u", &probeX, &probeY, &probeFrame, &probeCount) < 3) { fprintf(stderr, "--probe takes X,Y,FRAME\n"); return 2; }
            probe = 1;
        }
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc)
        {
            char *colon;
            saveStateFrame = (u32)strtoul(argv[++i], &colon, 10);
            if (*colon != ':') { fprintf(stderr, "--save-state takes FRAME:file\n"); return 2; }
            saveStatePath = colon + 1;
        }
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) { if (parse_input(argv[++i])) return 2; }
        else if (!strcmp(argv[i], "--pads") && i + 1 < argc) padCount = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--hires-keys") && i + 1 < argc) hiresKeysPath = argv[++i];
        else if (!strcmp(argv[i], "--pad-plug") && i + 1 < argc)
        {
            // P:FIRST-LAST (LAST omitted: to the end)
            const char *a = argv[++i];
            s_plugPort = atoi(a);
            a = strchr(a, ':');
            if (a) { s_plugFirst = atoi(a + 1); a = strchr(a, '-'); s_plugLast = a && a[1] ? atoi(a + 1) : -1; }
        }
        else if ((!strcmp(argv[i], "--shot") || !strcmp(argv[i], "--raw-shot")) && i + 1 < argc && shotCount < 128)
        {
            char *colon;
            shots[shotCount].frame = (u32)strtoul(argv[++i], &colon, 10);
            shots[shotCount].path = *colon == ':' ? colon + 1 : 0;
            shots[shotCount].done = 0;
            shots[shotCount].raw = argv[i - 1][2] == 'r';   // --raw-shot: the framebuffer the VI points at
            if (!shots[shotCount].path) { fprintf(stderr, "--shot takes FRAME:file.png\n"); return 2; }
            shotCount++;
        }
        else if (!strcmp(argv[i], "--verbose")) h64_log_set_level(H64_LOG_DEBUG);
        else if (!strcmp(argv[i], "--cpu") && i + 1 < argc) { i++; useJit = !strcmp(argv[i], "dynarec"); }
        else if (!strcmp(argv[i], "--lockstep")) lockstep = 1;
        else if (!strcmp(argv[i], "--no-rdp")) noRdp = 1;
        else if (!strcmp(argv[i], "--hle-audio")) hleAudio = 1;
        else if (!strcmp(argv[i], "--hle-audio-check")) hleAudio = 2;
        else if (!strcmp(argv[i], "--hle-gfx")) hleGfx = 1;
        else if (!strcmp(argv[i], "--null-renderer")) nullRenderer = 1;
        else if (!strcmp(argv[i], "--render-hash")) nullRenderer = renderHash = 1;
        else if (!strcmp(argv[i], "--rdp-dump") && i + 1 < argc)
        {
            // FIRST:COUNT:FILE: a render test scene of COUNT VI frames from FIRST (h64_rtdump.h)
            unsigned dfirst = 0, dcount = 0; int pos = 0;
            if (sscanf(argv[++i], "%u:%u:%n", &dfirst, &dcount, &pos) < 2 || !pos || h64_rtdump_open(argv[i] + pos, dfirst, dcount))
            { fprintf(stderr, "bad --rdp-dump FIRST:COUNT:FILE\n"); return 2; }
            nullRenderer = 1;
        }
        else if (!strcmp(argv[i], "--rdp-dump-soft")) s_recSoft = 1;
        else if (!strcmp(argv[i], "--hle-gfx-check") && i + 1 < argc) s_gfxCheckDir = argv[++i];
        else if (!strcmp(argv[i], "--no-fpu-flags")) h64_fenv_disable_host_flags();
        else if (!strcmp(argv[i], "--jit-ops")) jitOps = 1;
        else if (!strcmp(argv[i], "--no-jit-fpu")) noJitFpu = 1;
        else if (!strcmp(argv[i], "--no-link")) noLink = 1;
        else if (!strcmp(argv[i], "--no-regcache")) noRegCache = 1;
        else if (!strcmp(argv[i], "--no-fp-cache")) noFpCache = 1;
        else if (!strcmp(argv[i], "--fast-fpu")) fastFpu = 1;
        else if (!strcmp(argv[i], "--full-exits")) fullExits = 1;
        else if (!strcmp(argv[i], "--no-status-fast")) noStatusFast = 1;
        else if (!strcmp(argv[i], "--no-superblocks")) noSuper = 1;
        else if (!strcmp(argv[i], "--no-rsp-loop-skip")) noRspLoopSkip = 1;
        else if (!strcmp(argv[i], "--rsp-jit")) rspJit = 1;
        else if (!strcmp(argv[i], "--no-dpc-merge")) noDpcMerge = 1;
        else if (!strcmp(argv[i], "--no-rsp-lazy-pi")) noLazyPi = 1;
        else if (!strcmp(argv[i], "--dpc-merge")) noDpcMerge = -1;
        else if (!strcmp(argv[i], "--rsp-jit-check")) { rspJit = 1; rspJitCheck = 1; }
        else if (!strcmp(argv[i], "--no-rsp-vec")) noRspVec = 1;   // RSP recompiler: vector multiplies, element loads/stores, moves interpreted
        else if (!strcmp(argv[i], "--cpi") && i + 1 < argc) { cpi = atoi(argv[++i]); cpiGiven = 1; }
        else if (!strcmp(argv[i], "--trace-frames") && i + 1 < argc) traceFrames = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--trace-step") && i + 1 < argc) traceStep = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--hle")) { hleGfx = 1; hleAudio = 1; }
        else if (!strcmp(argv[i], "--async") && i + 1 < argc) asyncCycles = (u32)atoi(argv[++i]);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }

    file = read_file(path, &size);
    if (!file) { fprintf(stderr, "cannot read %s\n", path); return 2; }
    if (size >= 4 && file[0] == 'P' && file[1] == 'K' && file[2] == 3 && file[3] == 4)
    {
        // A zip: the first N64 ROM inside.
        H64ZipMem zm;
        H64ZipReader zr;
        H64ZipEntry ze;
        u8 *rom;
        zm.data = file;
        zm.size = size;
        zr.user = &zm;
        zr.size = size;
        zr.read = h64_zip_mem_read;
        if (h64_zip_find_rom(&zr, &ze)) { fprintf(stderr, "no N64 ROM in %s\n", path); return 2; }
        rom = (u8 *)malloc(ze.size ? ze.size : 1);
        if (!rom || h64_zip_extract(&zr, &ze, rom, ze.size)) { fprintf(stderr, "cannot extract %s from %s\n", ze.name, path); return 2; }
        printf("[rom] %s: %s (%u bytes)\n", path, ze.name, ze.size);
        free(file);
        file = rom;
        size = ze.size;
    }
    sys =(H64System *)malloc(sizeof(H64System));
    if (!sys || h64_system_init(sys, file, size, 0)) { fprintf(stderr, "not an N64 ROM: %s\n", path); return 2; }
    if (lockstep)
    {
        // The reference system: same ROM, interpreter.
        ref = (H64System *)malloc(sizeof(H64System));
        if (!ref || h64_system_init(ref, file, size, 0)) { fprintf(stderr, "cannot create the reference system\n"); return 2; }
        ref->options.noRdpDraw = noRdp;
        ref->options.hleAudio = hleAudio == 1;
        ref->options.hleGfx = hleGfx;
        ref->padHook = apply_input;
        ref->padMask = padCount >= 1 && padCount <= 4 ? (1u << padCount) - 1u : 1u;
        ref->cpu.cpi = (u32)(cpi > 0 ? cpi : 1);
        useJit = 1;
    }
    sys->cpu.cpi = (u32)(cpi > 0 ? cpi : 1);
    free(file);
    if (info)
    {
        char folder[64];
        h64_save_folder_name(&sys->rom, folder, sizeof(folder));
        printf("[info] save folder name: %s\n", folder);
        printf("[info] rumble pak: %s\n", h64_rom_rumble(&sys->rom) ? "yes" : "no");
        printf("[info] header CRCs: %08X %08X\n", sys->rom.crc1, sys->rom.crc2);
        if (gameDb) print_game_info(gameDb, &sys->rom, path);
        h64_system_free(sys);
        free(sys);
        return 0;
    }
    if (saveDir)
    {
        // Save files (eeprom.bin, sram.bin, flash.bin, pak1.bin) read from and written back to that folder.
        size_t n = strlen(saveDir);
        if (n + 2 > sizeof(saveDirSep)) return 2;
        memcpy(saveDirSep, saveDir, n + 1);
        if (n && saveDir[n - 1] != '/' && saveDir[n - 1] != '\\') strcat(saveDirSep, "/");
        h64_save_load(sys->save, saveDirSep);
    }
    if (useJit && enable_jit(sys)) return 2;
    if (rspJit && enable_rsp_jit(sys)) return 2;
    if (rspJitCheck) h64_rsp_jit_set_check(sys, 1);
    if (noRspVec) h64_rsp_jit_set_vnative(sys, 0);
    if (jitOps && sys->jit) sys->jit->opHist = (u32 *)calloc(232 + 8192, sizeof(u32));
    if (noJitFpu && sys->jit) sys->jit->noFpu = 1;
    if (noLink && sys->jit) sys->jit->noLink = 1;
    if (noRegCache && sys->jit) sys->jit->noRegCache = 1;
    if (noFpCache && sys->jit) sys->jit->noFpCache = 1;
    if (fastFpu && sys->jit) { sys->jit->fastFpu = 1; sys->cpu.fpuNoTraps = 1; h64_jit_reset(sys); }
    if (fullExits && sys->jit) sys->jit->fullExits = 1;
    if (noStatusFast && sys->jit) { sys->jit->noStatusFast = 1; h64_jit_reset(sys); }
    if (noSuper && sys->jit) sys->jit->noSuper = 1;
    if (jitDump && sys->jit) sys->jit->dumpFile = fopen(jitDump, "wb");
    if (jitProf && sys->jit) { sys->jit->prof = 1; h64_jit_reset(sys); }
    sys->isvSink = isv_sink;
    sys->isvUser = sys;
    sys->cpu.excHook = exc_hook;
    sys->cpu.excUser = sys;
    if (watchPc) { sys->cpu.watchPc = watchPc; sys->cpu.watchHook = logPc ? log_pc_hook : watch_hook; }
    if (jumpLimit) { sys->cpu.jumpLimit = jumpLimit; sys->cpu.jumpHook = jump_hook; }
    s_sysForStop = sys;
    if (stopOnNops) sys->cpu.nopHook = nop_hook;
    if (wavPath) { sys->aiSink = wav_sink; sys->aiUser = &wav; }
    if (raHash)
    {
        char hash[33];
        h64_ra_rom_hash(&sys->rom, hash);
        printf("[ra] hash %s\n", hash);
    }
    if (raCount)
    {
        int k;
        rc_runtime_init(&s_raRuntime);
        for (k = 0; k < raCount; k++)
            printf("[ra] achievement %d \"%s\": %s\n", k + 1, raTrigger[k],
                   rc_runtime_activate_achievement(&s_raRuntime, (uint32_t)(k + 1), raTrigger[k], NULL, 0) == 0 ? "ok" : "NOT understood");
        s_raSys = sys;
        s_raOn = 1;
        sys->viHook = vi_hooks;
    }
    if (cheatFile)
    {
        // --cheats FILE: the game's cheats from mupen64plus's database, or a
        // user's file; --cheat-list prints them, --cheat N[:choice] turns one on.
        u32 clen = 0;
        u8 *ctext = read_file(cheatFile, &clen);
        int k, n = 0;
        sys->cheats = h64_cheat_new();
        if (ctext)
        {
            n = h64_cheat_load_db(sys->cheats, (const char *)ctext, clen, sys->rom.crc1, sys->rom.crc2, sys->rom.region);
            if (!n) n = h64_cheat_load_plain(sys->cheats, (const char *)ctext, clen);
            free(ctext);
        }
        printf("[cheat] %d cheats for %08X-%08X-C:%02X in %s\n", n, sys->rom.crc1, sys->rom.crc2, sys->rom.region, cheatFile);
        for (k = 0; k < cheatOnCount; k++)
        {
            const char *colon = strchr(cheatOn[k], ':');
            h64_cheat_set(sys->cheats, atoi(cheatOn[k]), colon ? atoi(colon + 1) : 1);
        }
        for (k = 0; k < n && (cheatList || cheatOnCount); k++)
        {
            H64CheatInfo ci;
            h64_cheat_info(sys->cheats, k, &ci);
            if (cheatList || ci.state) printf("[cheat] %3d %s %s%s\n", k, ci.state ? "ON " : "off", ci.name, ci.options ? " (choices)" : "");
        }
    }
    sys->options.noRdpDraw = noRdp;
    sys->options.hleAudio = hleAudio == 1;
    sys->options.hleAudioCheck = hleAudio == 2;
    sys->options.gfxCostLog = gfxCostLog;
    sys->options.strictCpu = strictCpu;   // --strict: no ROM hack tolerance (test ROMs)
    if (!noProfile) h64_apply_game_profile(sys);   // --no-profile: none of the per-game settings
    else if (noProfile == 2) h64_apply_profile_flags(sys, gameFlags);   // --gameflags HEX: these instead (as the ini's gameflags=)
    sys->options.gfxNoOmInitF3dex2 = noOmInit;   // --no-om-init: F3DEX2 tasks keep the previous modes (A/B)
    if (hiresKeysPath) h64_rdp_hires_enable(sys, 1);
    if (profileInfo)
    {
        // --profile-info: the options the per-game profile leaves, as 32-bit
        // words (tests/scripts/check_profiles.py compares them with
        // tests/expected/profiles.txt: the games a change affects).
        u32 w[sizeof(sys->options) / 4], k;
        memcpy(w, &sys->options, sizeof(w));
        printf("[profile-info] %.4s", sys->rom.gameCode);
        for (k = 0; k < sizeof(w) / 4; k++) printf(" %X", w[k]);
        printf("\n");
        h64_system_free(sys);
        free(sys);
        return 0;
    }
    sys->options.gfxKeepOffscreen = keepOffscreen;
    if (wsPatch == 2)
    {
        // --ws-auto: the automatic patch (h64_ws_auto_new), built at VI 30.
        sys->wsAuto = 1;
        printf("[ws] automatic 16:9 asked\n");
    }
    else if (wsPatch)
    {
        // --ws-patch: the built-in 16:9 patch (core/cheat/h64_wsdb.inc), as the
        // Xbox front end applies it in widescreen; the 4:3 picture h64test
        // draws then shows the wider scene squeezed.
        sys->wsPatch = h64_ws_patch_new(sys->rom.crc1, sys->rom.crc2, sys->rom.region);
        sys->options.gfxWsNative = sys->wsPatch != NULL;
        printf("[ws] widescreen patch: %s\n", sys->wsPatch ? "on" : "none for this cartridge");
    }
    sys->options.rdpLogFrame = rdpLogFrame;
    sys->padMask = padCount >= 1 && padCount <= 4 ? (1u << padCount) - 1u : 1u;   // --pads N: ports 1..N plugged in
    sys->options.gfxTiming = gfxTiming;
    sys->options.hleGfx = hleGfx;
    sys->options.rspNoLoopSkip = noRspLoopSkip;
    if (noDpcMerge) sys->options.dpcMerge = noDpcMerge < 0;   // --no-dpc-merge / --dpc-merge (A/B)
    if (noLazyPi) sys->options.rspLazyPiRead = 0;               // --no-rsp-lazy-pi (A/B)
    if (ref)
    {
        // --lockstep: the reference runs with the same settings, the game
        // profile included (HLE microcodes, CPU tolerances). Without it,
        // Yoshi's Story's S2DEX tasks went to the LLE RSP in the reference
        // only and ended at another time: a false divergence.
        ref->options = sys->options;
        ref->cpu.fpuNoTraps = sys->cpu.fpuNoTraps;
        ref->cpu.laxAlign = sys->cpu.laxAlign;
        ref->cpu.laxAlign64 = sys->cpu.laxAlign64;
        ref->cpu.noOvTrap = sys->cpu.noOvTrap;
    }
    if (asyncCycles)
    {
        sys->asyncStart = async_start;
        sys->asyncWait = async_wait;
        sys->asyncWaitTicket = async_wait_ticket;
        sys->asyncGfxCycles = asyncCycles;
        sys->asyncAudioStart = async_audio_start;
        sys->asyncAudioWait = async_wait;
        sys->asyncAudioCycles = 100000;
    }
    if (nullRenderer && s_recSoft)
    {
        s_nullRenderer.user = sys;
        s_nullRenderer.rdp = rec_rdp;
        s_nullRenderer.triangle = rec_triangle;
        s_nullRenderer.viewport = h64_rtdump_viewport_cb;
        sys->renderer = &s_nullRenderer;
    }
    else if (nullRenderer)
    {
        s_nullRenderer.user = sys;
        s_nullRenderer.rdp = null_rdp;
        s_nullRenderer.triangle = null_triangle;
        s_nullRenderer.viewport = null_viewport;
        sys->renderer = &s_nullRenderer;
        sys->options.rdpStateOnly = 1;
    }
    sys->padHook = apply_input;
    if (h64_rtdump_active() && !sys->viHook) sys->viHook = vi_hooks;
    if (s_gfxCheckDir)
    {
        // Graphics tasks on the LLE RSP, each also run by the HLE on a copy (h64_gfxcheck.h).
        if (nullRenderer || sys->options.hleGfx) { fprintf(stderr, "--hle-gfx-check runs the graphics on the LLE RSP: no --hle/--hle-gfx/--null-renderer\n"); return 2; }
        if (h64_gfxcheck_begin(sys, strcmp(s_gfxCheckDir, "-") ? s_gfxCheckDir : 0, 20)) return 2;
    }

    limit = seconds > 0 ? (u64)(seconds * 93750000.0) : (u64)frames * sys->vi.frameCycles;
    if (loadState)
    {
        u32 n;
        u8 *st = read_file(loadState, &n);
        if (!st || h64_state_load(sys, st, n)) { fprintf(stderr, "cannot load the state %s\n", loadState); return 2; }
        if (ref && h64_state_load(ref, st, n)) { fprintf(stderr, "cannot load the state into the reference system\n"); return 2; }   // --lockstep
        free(st);
        // A state keeps the cpi it was saved with; an explicit --cpi wins.
        if (cpiGiven) { sys->cpu.cpi = (u32)(cpi > 0 ? cpi : 1); if (ref) ref->cpu.cpi = sys->cpu.cpi; }
    }
    if (moreFrames) limit = sys->cpu.cycles + (u64)moreFrames * sys->vi.frameCycles;   // --more-frames N: N frames after the state
    if (rspProf) h64_rsp_prof_hook = rsp_prof_hook;   // counted from here (after --load-state)
    if (inputAfterLoad && loadState)
    {
        // --input-after-load: the --input frames count from the state's frame.
        int k;
        for (k = 0; k < s_script.count; k++)
        {
            s_script.events[k].first += sys->vi.frames;
            s_script.events[k].last += sys->vi.frames;
        }
    }
    {
        u32 k;
        for (k = 0; k < pokeCount; k++)
        {
            h64_store_be32(sys->rdram + pokeAddr[k], pokeVal[k]);
            if (ref) h64_store_be32(ref->rdram + pokeAddr[k], pokeVal[k]);
        }
    }
    if (traceFrames && traceStep >= 1000000000u)
    {
        // Instruction trace: --trace-step 1000000000+START runs to cycle START,
        // then logs --trace-frames instructions (pc, CPU hash).
        u32 n;
        h64_system_run_cycles(sys, traceStep - 1000000000u);
        for (n = 0; n < traceFrames; n++)
        {
            u32 ch, pc = (u32)sys->cpu.pc;
            h64_system_step(sys);
            h64_system_state_hash(sys, &ch, NULL);
            printf("[itrace] %u pc=%08X cyc=%llu cpu=%08X\n", n, pc, (unsigned long long)sys->cpu.cycles, ch);
        }
        return 0;
    }
    if (traceFrames)
    {
        // Same lines as the Xbox build's trace= option, to find where two hosts diverge.
        u32 n;
        u64 step = traceStep ? traceStep : sys->vi.frameCycles;
        for (n = 0; n < traceFrames; n++)
        {
            u32 ch, rh;
            h64_system_run_cycles(sys, step);
            h64_system_state_hash(sys, &ch, &rh);
            printf("[trace] %u cycles=%llu instr=%llu pc=%08X cpu=%08X ram=%08X\n", n, (unsigned long long)sys->cpu.cycles,
                   (unsigned long long)sys->cpu.instructions, (u32)sys->cpu.pc, ch, rh);
        }
        return 0;
    }
    if (lockstep)
    {
        H64LockstepResult ls;
        int bad = h64_lockstep_run(ref, sys, limit, &ls);
        if (bad)
            printf("LOCKSTEP DIVERGENCE after dispatch %llu at pc %08X (cycle %llu, frame %u): %s\n", (unsigned long long)ls.dispatches,
                   ls.pc, (unsigned long long)ls.cyclesBefore, ls.frame, ls.why);
        printf("[lockstep] %s: %llu dispatches, %llu blocks run, %llu interpreter steps, %llu blocks compiled, %llu invalidations, %llu cache flushes, %llu idle instructions skipped\n",
               bad ? "DIVERGED" : "OK, no divergence", (unsigned long long)ls.dispatches, (unsigned long long)sys->jit->stats.blocksRun,
               (unsigned long long)sys->jit->stats.interpSteps, (unsigned long long)sys->jit->stats.blocksCompiled,
               (unsigned long long)sys->jit->stats.invalidations, (unsigned long long)sys->jit->stats.flushes,
               (unsigned long long)sys->jit->stats.idleSkipped);
        if (bad) result = 1;
        h64_system_free(ref);
        free(ref);
        ref = 0;
    }
    while (sys->cpu.cycles < limit && !s_untilHit && !sys->exitRequested && !s_jumpStop)
    {
        {
            int k;
            for (k = 0; k < shotCount; k++)
                if (!shots[k].done && sys->vi.frames >= shots[k].frame)
                {
                    static u8 img[1024 * 1024 * 3];
                    int sw, sh;
                    shots[k].done = 1;
                    if ((shots[k].raw ? h64_vi_capture(sys, img, 1024, 1024, &sw, &sh) : h64_vi_render(sys, img, 1024, 1024, &sw, &sh)) == 0 &&
                        h64_png_write_rgb(shots[k].path, img, sw, sh) == 0)
                        printf("[shot] frame %u: %s\n", sys->vi.frames, shots[k].path);
                }
        }
        if (s_pokeCount) apply_pokes(sys);
        if (probe)
        {
            H64RdpState *ps = h64_rdp_state(sys);
            ps->probeOn = sys->vi.frames >= probeFrame && sys->vi.frames < probeFrame + probeCount;
            ps->probeX = probeX;
            ps->probeY = probeY;
        }
        if (saveStatePath && !stateSaved && sys->vi.frames >= saveStateFrame && h64_state_quiet(sys))
        {
            // At the first quiet point from that frame on (between two run slices).
            std::vector<u8> st;
            FILE *f;
            h64_state_save(sys, &st);
            f = fopen(saveStatePath, "wb");
            if (!f || fwrite(&st[0], 1, st.size(), f) != st.size()) { fprintf(stderr, "cannot write %s\n", saveStatePath); result = 1; }
            if (f) fclose(f);
            stateSaved = 1;
        }
        h64_system_run_cycles(sys, dillon ? 10000 : watchWord ? (sys->vi.frames >= 284 ? 2 : 200) : 1000000);
        if (watchWord)
        {
            // --watch-word: report every change of that RDRAM word (200-cycle steps).
            u32 v = h64_load_be32(sys->rdram + (watchWord & 0x7FFFFC));
            if (v != watchLast && watchReports < 200)
            {
                watchReports++;
                printf("[watchword] %08X: %08X -> %08X at pc %08X #%llu frame %u, %u RSP tasks (%u HLE)\n", watchWord, watchLast, v,
                       (u32)sys->cpu.pc, (unsigned long long)sys->cpu.instructions, sys->vi.frames, sys->rsp.tasks, sys->rsp.hleTasks);
            }
            watchLast = v;
        }
        if (dillon && sys->cpu.gpr[30] != 0)
            break;
    }

    if (dillon)
    {
        s64 r30 = (s64)sys->cpu.gpr[30];
        if (r30 == -1) printf("DILLON PASS\n");
        else if (r30 == 0) { printf("DILLON TIMEOUT\n"); result = 1; }
        else { printf("DILLON FAIL test %lld\n", (long long)r30); result = 1; }
    }
    if (s_untilText && !s_untilHit) { printf("UNTIL not reached: \"%s\"\n", s_untilText); result = 1; }
    if (sys->exitRequested) printf("[run] the ROM requested exit (EMUX)\n");
    printf("[run] %u frames, %.2f emulated s, %llu instructions, %u RSP tasks (%u HLE), %llu RSP instructions, %llu RDP commands\n",
           sys->vi.frames, (double)sys->cpu.cycles / 93750000.0, (unsigned long long)sys->cpu.instructions,
           sys->rsp.tasks, sys->rsp.hleTasks, (unsigned long long)sys->rsp.instructions, (unsigned long long)sys->dpCommands);
    if (sys->rsp.loopSkipped) printf("[run] RSP wait loops: %llu instructions skipped\n", (unsigned long long)sys->rsp.loopSkipped);
    if (sys->rsp.syncs) printf("[run] RSP catch-ups: %llu\n", (unsigned long long)sys->rsp.syncs);
    if (h64_rsp_jit_stats(sys))
    {
        const H64RspJitStats *rs = h64_rsp_jit_stats(sys);
        printf("[run] RSP recompiler: %llu entries, %llu blocks compiled, %llu links, %llu groups interpreted, %llu pools, %llu flushes, %llu loop instructions skipped\n",
               (unsigned long long)rs->entries, (unsigned long long)rs->compiles, (unsigned long long)rs->links,
               (unsigned long long)rs->interpGroups, (unsigned long long)rs->pools, (unsigned long long)rs->flushes,
               (unsigned long long)rs->loopSkipped);
        printf("[run] RSP recompiler: helpers vector %llu cop0 %llu unaligned %llu other %llu; interpreted: budget %llu inside %llu none %llu other %llu; exits jr %llu static %llu budget %llu\n",
               (unsigned long long)rs->helpers[0], (unsigned long long)rs->helpers[1], (unsigned long long)rs->helpers[2],
               (unsigned long long)rs->helpers[3], (unsigned long long)rs->interpWhy[0], (unsigned long long)rs->interpWhy[1],
               (unsigned long long)rs->interpWhy[2], (unsigned long long)rs->interpWhy[3], (unsigned long long)rs->exitsJr,
               (unsigned long long)rs->exitsStatic, (unsigned long long)rs->exitsBudget);
        {
            // The vector operations still interpreted, most frequent first.
            static const char *kind[3] = { "cop2", "lwc2", "swc2" };
            u32 t, n, k, best[12][2], nb = 0;
            for (t = 0; t < 3; t++)
                for (n = 0; n < 64; n++)
                {
                    u64 v = rs->vecOps[t][n];
                    if (!v || (nb == 12 && rs->vecOps[best[11][0]][best[11][1]] >= v)) continue;
                    k = nb < 12 ? nb++ : 11;
                    while (k > 0 && rs->vecOps[best[k - 1][0]][best[k - 1][1]] < v) { best[k][0] = best[k - 1][0]; best[k][1] = best[k - 1][1]; k--; }
                    best[k][0] = t; best[k][1] = n;
                }
            printf("[run] RSP COP0 helper calls (register: MFC0/MTC0):");
            for (n = 0; n < 16; n++)
                if (rs->cop0Ops[0][n] || rs->cop0Ops[1][n])
                    printf(" %u: %llu/%llu", n, (unsigned long long)rs->cop0Ops[0][n], (unsigned long long)rs->cop0Ops[1][n]);
            printf("\n");
            printf("[run] RSP vector ops interpreted:");
            for (n = 0; n < nb; n++) printf(" %s %02X %llu", kind[best[n][0]], best[n][1], (unsigned long long)rs->vecOps[best[n][0]][best[n][1]]);
            printf("\n");
        }
    }
    if (sys->dpcRuns) printf("[run] DPC runs %llu (%llu at once)\n", (unsigned long long)sys->dpcRuns, (unsigned long long)sys->dpcSyncRuns);
    {
        u32 ch, rh;
        h64_system_state_hash(sys, &ch, &rh);
        printf("[run] state hash cpu=%08X ram=%08X\n", ch, rh);
        if (hiresKeysPath)
        {
            // One line per texture, as a pack names it: NAME#TEXCRC#FMT#SIZE[#PALCRC]
            FILE *kf = fopen(hiresKeysPath, "w");
            u32 n = h64_rdp_hires_count(sys), k;
            for (k = 0; kf && k < n; k++)
            {
                const H64HiresKey *hk = h64_rdp_hires_key(sys, k);
                if (hk->hasPal) fprintf(kf, "%s#%08X#%d#%d#%08X\n", sys->rom.name, hk->texCrc, hk->fmt, hk->size, hk->palCrc);
                else fprintf(kf, "%s#%08X#%d#%d\n", sys->rom.name, hk->texCrc, hk->fmt, hk->size);
            }
            if (kf) fclose(kf);
            printf("[hires] %u texture keys -> %s\n", n, hiresKeysPath);
        }
#ifdef H64_BENCH8
        { extern unsigned long long g_bench8, g_bench8n, g_b8px, g_b8lines; printf("[bench8] %llu triangles, %.1f Mcycles, %llu lines, %llu span pixels\n", g_bench8n, g_bench8 / 1e6, g_b8lines, g_b8px); }
#endif
        if (peekVa)
        {
            // --peek VA: 48 words from VA - 0x40, through the current TLB.
            u32 k;
            for (k = 0; k < 48; k++)
            {
                u32 p, v = 0, va = peekVa - 0x40 + 4 * k;
                if (h64_cpu_translate_debug(&sys->cpu, (u64)(s64)(s32)va, &p)) h64_bus_read32(sys, p, &v);
                printf("[peek] %08X: %08X\n", va, v);
            }
        }
        if (sys->ai.statBuffers)
            printf("[run] AI: %u buffers, %.1f samples each; %llu AI_LEN reads, %.1f samples left on average\n", sys->ai.statBuffers,
                   sys->ai.statQueued / 4.0 / sys->ai.statBuffers, (unsigned long long)sys->ai.statReads,
                   sys->ai.statReads ? sys->ai.statReadSum / 4.0 / sys->ai.statReads : 0.0);
    }
    if (sys->jit)
        printf("[jit] %llu instructions executed, %llu skipped in idle loops, %llu blocks run, %llu interpreted\n",
               (unsigned long long)(sys->cpu.instructions - sys->jit->stats.idleSkipped),
               (unsigned long long)sys->jit->stats.idleSkipped, (unsigned long long)sys->jit->stats.blocksRun,
               (unsigned long long)sys->jit->stats.helperCalls);
    if (sys->jit)
        printf("[jit] code: %.1f bytes per instruction (%.1f before the slow paths), %u bytes in use for %u live blocks, %llu instructions compiled (%llu native), %llu flushes\n",
               (double)sys->jit->stats.codeBytes / (double)(sys->jit->stats.nativeInsns + sys->jit->stats.helperInsns + 1),
               (double)sys->jit->stats.hotBytes / (double)(sys->jit->stats.nativeInsns + sys->jit->stats.helperInsns + 1),
               sys->jit->memUsed, sys->jit->blockCount,
               (unsigned long long)(sys->jit->stats.nativeInsns + sys->jit->stats.helperInsns),
               (unsigned long long)sys->jit->stats.nativeInsns, (unsigned long long)sys->jit->stats.flushes);
    {
        int k;
        printf("[run] exceptions:");
        for (k = 0; k < 32; k++) if (s_excCount[k]) printf(" code %d: %llu", k, s_excCount[k]);
        printf("\n");
    }
    if (sys->jit && jitProf) jit_prof_report(sys, jitProf);
    if (rspProf) { h64_rsp_prof_hook = 0; rsp_prof_report(rspProf); }
    if (sys->jit)
        printf("[jit] links: %u of %u records used, %llu made; TLB checks failed %llu, remapped blocks unlinked %llu\n",
               sys->jit->linkCount, sys->jit->linkCap, (unsigned long long)sys->jit->stats.linksMade,
               (unsigned long long)sys->jit->stats.tlbStale, (unsigned long long)sys->jit->stats.tlbUnlinks);
    if (sys->jit && sys->jit->opHist)
    {
        // The most frequent instructions that ran through the interpreter helper.
        static const char *cls[4] = { "op", "special", "cop1", "cop1 rs" };
        printf("[jit-ops] memory slow path: not KSEG0/1 %u, unaligned %u, outside RDRAM %u, store to a code page %u, other %u\n",
               sys->jit->opHist[192], sys->jit->opHist[193], sys->jit->opHist[194], sys->jit->opHist[195],
               sys->jit->opHist[196]);
        u32 k, n;
        for (n = 0; n < 15; n++)
        {
            u32 best = 0, bi = 0;
            for (k = 0; k < 232; k++)
                if ((k < 192 || k >= 200) && sys->jit->opHist[k] > best) { best = sys->jit->opHist[k]; bi = k; }
            if (!best) break;
            if (bi >= 216) printf("[jit-ops] cvt.%c from W/L: %u\n", bi == 216 ? 's' : 'd', best);
            else if (bi >= 200) printf("[jit-ops] %-7s %02X: %u\n", cls[3], bi - 200, best);
            else printf("[jit-ops] %-7s %02X: %u\n", cls[bi / 64], bi % 64, best);
            sys->jit->opHist[bi] = 0;
        }
        for (n = 0; n < 20; n++)
        {
            // The pcs the helper ran most, with their instruction.
            u32 best = 0, bi = 0, w = 0;
            for (k = 0; k < 4096; k++)
                if (sys->jit->opHist[233 + 2 * k] > best) { best = sys->jit->opHist[233 + 2 * k]; bi = k; }
            if (!best) break;
            w = h64_load_be32(sys->rdram + (sys->jit->opHist[232 + 2 * bi] & 0x7FFFFC));
            printf("[jit-ops] pc %08X (%08X): %u\n", sys->jit->opHist[232 + 2 * bi], w, best);
            sys->jit->opHist[233 + 2 * bi] = 0;
        }
    }
    if (nullRenderer) printf("[run] null renderer: %u triangles\n", s_nullTris);
    h64_rtdump_close();
    if (s_gfxCheckDir) h64_gfxcheck_end(sys);
    if (renderHash) printf("[run] render hash %08X (%u commands, %u triangles)\n", s_renderHash, s_nullCmds, s_nullTris);
    printf("[run] interrupts raised: SP %u, SI %u, AI %u, VI %u, PI %u, DP %u\n", sys->miRaised[0], sys->miRaised[1],
           sys->miRaised[2], sys->miRaised[3], sys->miRaised[4], sys->miRaised[5]);
    printf("[run] VI control %08X, width %u, x scale %08X, y scale %08X, h video %08X, v video %08X\n", sys->vi.regs[0],
           sys->vi.regs[2], sys->vi.regs[12], sys->vi.regs[13], sys->vi.regs[9], sys->vi.regs[10]);
    if (state) print_state(sys);
    if (dumpRam)
    {
        FILE *f = fopen(dumpRam, "wb");   // RDRAM then SP DMEM/IMEM, at the end of the run
        if (f) { fwrite(sys->rdram, 1, H64_RDRAM_SIZE, f); fwrite(sys->spMem, 1, 0x2000, f); fclose(f); }
    }
    if (fbPng || rawPng)
    {
        static u8 rgb[1024 * 1024 * 3];
        int w = 0, h = 0, k;
        for (k = 0; k < 2; k++)
        {
            const char *out = k == 0 ? fbPng : rawPng;
            int ok;
            if (!out) continue;
            ok = k == 0 ? h64_vi_render(sys, rgb, 1024, 1024, &w, &h) : h64_vi_capture(sys, rgb, 1024, 1024, &w, &h);
            if (ok == 0 && h64_png_write_rgb(out, rgb, w, h) == 0)
                printf("[run] %s %dx%d written to %s\n", k == 0 ? "VI output" : "framebuffer", w, h, out);
            else
            {
                const u32 *v = sys->vi.regs;
                printf("[run] no %s (VI blank)\n", k == 0 ? "VI output" : "framebuffer");
                printf("[run] VI regs %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X\n",
                       v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13]);
            }
        }
    }
    if (wavPath)
    {
        if (wav_write(wavPath, &wav) == 0)
            printf("[run] audio: %u samples at %u Hz written to %s (%u buffers of %u..%u bytes)\n", wav.size / 4, wav.rate, wavPath, wav.buffers, wav.minLen, wav.maxLen);
        free(wav.data);
        memset(&wav, 0, sizeof(wav));
    }
    if (saveDir && h64_save_store(sys->save, saveDirSep) < 0) result = result ? result : 1;
    h64_system_free(sys);
    free(sys);
    return result;
}

static void usage(void)
{
    printf("usage: h64test --version | --unit | --rom FILE [--frames N] [--seconds S] [--dillon]\n"
           "               [--until TEXT] [--info] [--state] [--verbose]\n");
}

int main(int argc, char **argv)
{
    int i;
#ifdef _WIN32
    SetUnhandledExceptionFilter(crash_filter);
#endif
    h64_log_set_sink(stdout_sink);
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--verbose")) h64_log_set_level(H64_LOG_DEBUG);
    if (argc < 2) { usage(); return 2; }
    if (!strcmp(argv[1], "--rt-play")) return h64_rtdump_play(argc - 2, argv + 2);
    if (!strcmp(argv[1], "--rt-tris")) return h64_rtdump_tris(argc - 2, argv + 2);
    if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "--unit"))
    {
        printf("Harissa64 V2 %s, %s-endian host, %d-bit pointers\n", H64_VERSION_STRING,
               H64_HOST_BIG_ENDIAN ? "big" : "little", (int)(sizeof(void *) * 8));
        if (!strcmp(argv[1], "--unit"))
        {
            int tests = 0, checks = 0;
            int failures = h64_run_all_unit_tests(&tests, &checks);
            printf("UNIT %s: %d tests, %d checks, %d failures\n", failures ? "FAILED" : "PASSED", tests, checks,
                   failures);
            return failures ? 1 : 0;
        }
        return 0;
    }
    // --rom FILE may come anywhere among the options.
    for (i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--rom"))
        {
            static char *rest[256];
            int n = 1, k;
            const char *path = argv[i + 1];
            rest[0] = argv[0];
            for (k = 1; k < argc && n < 255; k++)
                if (k != i && k != i + 1) rest[n++] = argv[k];
            return run_rom(path, n, rest, 1);
        }
    usage();
    return 2;
}

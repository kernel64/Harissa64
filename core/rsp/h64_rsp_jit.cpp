// Harissa64 V2 - RSP recompiler (see h64_rsp_jit.h).
//
// Generated code (64-bit PowerPC, Xbox 360 and ppc64 big-endian Linux):
//   r31 = sys, r30 = &sys->rsp, r29 = DMEM, r28 = cycleFrac (CPU cycles x2
//   not yet spent), r27/r26/r25/r24 = clocks, instructions, stalls and dual
//   issues to add to H64Rsp when leaving, r23 = 0, r22 = a jr target,
//   r14..r21 = RSP scalar registers cached within a block, cr2 = a branch
//   condition. The shared entry saves the non-volatile registers and jumps
//   to a block; every exit leaves through rtExit with r3 = an exit record.
//
// Block: from its pc, issue group after issue group (as h64_rsp_issue
// forms them, from the pipeline state of the block's key), up to a branch
// and its delay slot, or an instruction left to the interpreter, or
// MAX_GROUPS. Entry: cycleFrac must cover all the groups but the last, as
// the interpreter starts a group whenever cycleFrac >= 3; else the block
// leaves at once (NOBUDGET) and the interpreter runs the rest of the
// catch-up. Exits with a fixed target are patched into direct branches to
// the next block (same pool, key = the pipeline state at that exit).
//
// IMEM: blocks live in a pool per IMEM content (hash + copy, as ares's RSP
// recompiler keys its pools by IMEM), so libdragon's overlays coming back
// find their code compiled. IMEM only changes between catch-ups (SP DMA
// events, CPU writes, halt): H64Rsp.imemDirty asks for the pool to be looked
// up again.
#include "h64_rsp_jit.h"
#include "h64_rsp.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "../common/h64_endian.h"
#include "../common/h64_log.h"
#include "../dynarec/h64_jit.h"
#include "../dynarec/h64_ppc_emit.h"
#include "../system/h64_system.h"

#define MAX_GROUPS 40
#define BLOCK_WORDS 4096
#define MAX_POOLS 128
#define MAX_BLOCKS 16384
#define N_SLOTS 8          // r14..r21
#define FRAME 288          // 0..111 ELFv1 area, 112 CR, 120..263 r14..r31, 264 LR
#define FRAME_CR 112
#define FRAME_GPR(r) (120 + 8 * ((s32)(r) - 14))
#define FRAME_LR 264

enum { JR_SYS = 31, JR_RSP = 30, JR_DMEM = 29, JR_FRAC = 28, JR_CLK = 27, JR_INS = 26, JR_STL = 25, JR_DUAL = 24,
       JR_ZERO = 23, JR_TARGET = 22 };

#define OFF(f) ((s32)offsetof(H64Rsp, f))
#define OFF_R(m) ((s32)(offsetof(H64Rsp, r) + 4 * (m)))

struct RspKey
{
    H64RspStage stage[3];
    int singleIssue;
};

enum { EX_STATIC = 0, EX_JR = 1, EX_NOBUDGET = 2, EX_BUDGET = 3 };
#define MAX_MID 65536   // EX_BUDGET records (one per group of every block)

struct RspBlock;

struct RspExit
{
    int kind;
    u32 target;         // EX_STATIC: the next pc
    RspKey key;         // pipeline state after the exit (EX_JR: without the target's bit 2)
    u32 *patch;         // EX_STATIC: the branch word to point at the next block
    RspBlock *block;
    int selfLoop;       // a pure loop back to its own start in the same state: not linked (wait loops)
    u32 clocks, insns, stalls, dual;
};

struct RspBlock
{
    u32 pc;
    RspKey key;
    u32 *body;
    u32 need;           // cycleFrac needed to run it all
    RspBlock *next;     // other variants at the same pc
    RspExit exits[2];
    RspExit entry;      // NOBUDGET
};

struct RspPool
{
    u32 hash;
    u8 imem[0x1000];
    RspBlock *head[1024];
    u32 inside[32];     // pcs inside a compiled block (not its start)
    u32 nocomp[32];     // pcs where no block can start
};

struct H64RspJit
{
    u8 *mem;
    u32 memSize, memUsed, runtimeEnd;
    void (*flushIcache)(void *addr, u32 len);
    void *enterFn;
    u32 *rtExit;
    RspPool *pools[MAX_POOLS];
    u32 nPools;
    RspPool *cur;
    RspBlock *blocks;
    u32 nBlocks;
    RspExit *mid;           // EX_BUDGET records
    u32 nMid;
    H64RspJitStats stats;
    RspBlock *loopBlock;    // the last pure self loop left in this catch-up, and the registers then
    u32 loopR[32];
    int check;
    u32 *mulFn[16];         // shared routines: the multiplies by function & 15 (emit_mul_routine)
    u32 *copyFn[4];         // element copies: [1..3] 2/4/8 bytes, [0] LPV (emit_copy_routine)
    int vnative;            // more of the vector unit natively (multiplies, loads/stores, moves); 0: the interpreter
    int vmx;                // the vector registers, accumulator and DMEM are 16-byte aligned: VMX code for the hot vector ops
    u8 *selMem, *sel;       // element-selector permute masks (16 x 16 bytes, 16-byte aligned)
};

typedef uintptr_t (*EnterFn)(H64System *, u32 *);

static int bit_get(const u32 *m, u32 pc) { return (int)((m[(pc >> 2) >> 5] >> ((pc >> 2) & 31)) & 1); }
static void bit_set(u32 *m, u32 pc) { m[(pc >> 2) >> 5] |= 1u << ((pc >> 2) & 31); }

static u64 fn_addr(void (*f)(H64System *, u32, u32)) { return (u64)(uintptr_t)f; }

// Generated code's interpreter calls (counted by kind).
static void helper_exec(H64System *sys, u32 op, u32 pc)
{
    u32 o = op >> 26;
    H64RspJitStats *s = (H64RspJitStats *)h64_rsp_jit_stats(sys);
    s->helpers[o == 0x12 || o == 0x32 || o == 0x3A ? 0 : o == 0x10 ? 1 : o >= 0x20 ? 2 : 3]++;
    if (o == 0x12) s->vecOps[0][(op & 0x02000000u) ? (op & 0x3F) : 0]++;
    else if (o == 0x32 || o == 0x3A) s->vecOps[o == 0x32 ? 1 : 2][(op >> 11) & 31]++;
    else if (o == 0x10) s->cop0Ops[((op >> 21) & 31) == 4][(op >> 11) & 31]++;
    h64_rsp_exec_op(sys, op, pc);
}

// ---- Code generation ----
struct Gen
{
    H64PpcCode c;
    H64System *sys;
    int owner[N_SLOTS];     // RSP register in each slot (-1: free)
    int dirty[N_SLOTS];
    int slotOf[32];         // slot of each RSP register (-1: memory)
    u32 locked;             // slots used by the instruction being generated
    u32 victim;
};

static u32 slot_reg(int s) { return 14u + (u32)s; }

static void put_ptr(Gen *g, u32 rt, const void *p)
{
#if defined(H64_JIT_ABI_ELFV1)
    ppc_li64(&g->c, rt, (u64)(uintptr_t)p);
#else
    ppc_li32u(&g->c, rt, (u32)(uintptr_t)p);
#endif
}

static void branch_to(H64PpcCode *c, const u32 *target)
{
    s32 off = (s32)((const u8 *)target - (const u8 *)(c->buf + c->pos));
    ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
}

static void rc_init(Gen *g)
{
    int i;
    for (i = 0; i < N_SLOTS; i++) { g->owner[i] = -1; g->dirty[i] = 0; }
    for (i = 0; i < 32; i++) g->slotOf[i] = -1;
    g->locked = 0;
    g->victim = 0;
}

// Stores the dirty slots; `keep`: the generator's view stays as it was (a
// path that joins back).
static void rc_store(Gen *g, int keep)
{
    int i;
    for (i = 0; i < N_SLOTS; i++)
        if (g->owner[i] >= 0 && g->dirty[i])
        {
            ppc_stw(&g->c, slot_reg(i), OFF_R(g->owner[i]), JR_RSP);
            if (!keep) g->dirty[i] = 0;
        }
}

static void rc_forget(Gen *g, u32 m)
{
    if (m && g->slotOf[m] >= 0)
    {
        g->owner[g->slotOf[m]] = -1;
        g->dirty[g->slotOf[m]] = 0;
        g->slotOf[m] = -1;
    }
}

static int rc_alloc(Gen *g)
{
    int i, s;
    for (i = 0; i < N_SLOTS; i++)
        if (g->owner[i] < 0 && !(g->locked & (1u << i))) return i;
    for (i = 0; i < N_SLOTS; i++)
    {
        s = (int)((g->victim + (u32)i) % N_SLOTS);
        if (!(g->locked & (1u << s))) break;
    }
    g->victim = (u32)(s + 1) % N_SLOTS;
    if (g->dirty[s]) ppc_stw(&g->c, slot_reg(s), OFF_R(g->owner[s]), JR_RSP);
    g->slotOf[g->owner[s]] = -1;
    g->owner[s] = -1;
    g->dirty[s] = 0;
    return s;
}

// A host register holding RSP register m (never r0).
static u32 rget(Gen *g, u32 m)
{
    int s;
    if (m == 0) return JR_ZERO;
    s = g->slotOf[m];
    if (s < 0)
    {
        s = rc_alloc(g);
        ppc_lwz(&g->c, slot_reg(s), OFF_R(m), JR_RSP);
        g->owner[s] = (int)m;
        g->slotOf[m] = s;
        g->dirty[s] = 0;
    }
    g->locked |= 1u << s;
    return slot_reg(s);
}

// The host register to write RSP register m into (r0 for $zero: discarded).
static u32 rdst(Gen *g, u32 m)
{
    int s;
    if (m == 0) return 0;
    s = g->slotOf[m];
    if (s < 0)
    {
        s = rc_alloc(g);
        g->owner[s] = (int)m;
        g->slotOf[m] = s;
    }
    g->dirty[s] = 1;
    g->locked |= 1u << s;
    return slot_reg(s);
}

static void emit_call(Gen *g, u64 fn)
{
#if defined(H64_JIT_ABI_ELFV1)
    ppc_li64(&g->c, 12, fn);
    ppc_ld(&g->c, 0, 0, 12);
    ppc_ld(&g->c, 2, 8, 12);
    ppc_mtctr(&g->c, 0);
#else
    ppc_li32u(&g->c, 12, (u32)fn);
    ppc_mtctr(&g->c, 12);
#endif
    ppc_bctrl(&g->c);
}

// The interpreter runs `op` (registers in memory first); the registers it
// writes are read again from H64Rsp afterwards.
static void call_exec(Gen *g, u32 op, u32 pc, u32 rdefs, int keep)
{
    u32 m;
    rc_store(g, keep);
    ppc_mr(&g->c, 3, JR_SYS);
    ppc_li32u(&g->c, 4, op);
    ppc_li(&g->c, 5, (s32)pc);
    emit_call(g, fn_addr(helper_exec));
    if (!keep)
        for (m = 1; m < 32; m++)
            if (rdefs & (1u << m)) rc_forget(g, m);
}

// The interpreter runs `op`, which reads only the scalar registers in
// `uses` and writes only those in `defs` (the decoder's masks): just those
// are stored first and read again afterwards.
static void call_exec_masked(Gen *g, u32 op, u32 pc, u32 uses, u32 defs)
{
    int i;
    for (i = 0; i < N_SLOTS; i++)
        if (g->owner[i] > 0 && g->dirty[i] && (uses & (1u << g->owner[i])))
        {
            ppc_stw(&g->c, slot_reg(i), OFF_R(g->owner[i]), JR_RSP);
            g->dirty[i] = 0;
        }
    ppc_mr(&g->c, 3, JR_SYS);
    ppc_li32u(&g->c, 4, op);
    ppc_li(&g->c, 5, (s32)pc);
    emit_call(g, fn_addr(helper_exec));
    for (i = 1; i < 32; i++)
        if (defs & (1u << i)) rc_forget(g, (u32)i);
}

#define RS(op) (((op) >> 21) & 31)
#define RT(op) (((op) >> 16) & 31)
#define RD(op) (((op) >> 11) & 31)
#define SA(op) (((op) >> 6) & 31)
#define SIMM(op) ((s32)(s16)(op))

// Whether the recompiler takes this instruction (else the interpreter runs its group).
static int compilable(u32 op)
{
    u32 o = op >> 26;
    if (o == 0x00) return (op & 0x3F) != 0x0D;     // not BREAK
    // MTC0 only to the DMA registers (0-3: the copy happens at its scheduler
    // event, outside RSP execution) and DPC_START/END (8, 9: the RDP takes the
    // commands); SP_STATUS (halt, single step), the semaphore and DPC_STATUS
    // stay with the interpreter. libdragon's queue writes these all the time:
    // ~1400 interpreted groups a frame in SSF2T 64.
    if (o == 0x10) return RS(op) != 0x04 || RD(op) <= 3 || RD(op) == 8 || RD(op) == 9;
    return 1;
}

static int is_branch(u32 op)
{
    H64RspOp o;
    h64_rsp_decode_op(op, &o);
    return (o.flags & H64_RSPOP_BRANCH) != 0;
}

// slt-style result: rd = cr0.lt (set by the caller's compare)
static void set_lt(Gen *g, u32 rd)
{
    u32 skip;
    ppc_li(&g->c, rd, 1);
    skip = ppc_bc_fwd(&g->c, 12, 0, PPC_LT);
    ppc_li(&g->c, rd, 0);
    ppc_patch_here(&g->c, skip);
}

// DMEM load/store with the aligned case inline, anything else through the interpreter.
static void emit_mem(Gen *g, u32 op, u32 pc)
{
    u32 o = op >> 26, base = rget(g, RS(op)), align = 0, slow = 0, done, rd = 0, rt = 0;
    int load = o < 0x28;
    ppc_addi(&g->c, 3, base, SIMM(op));
    ppc_rlwinm(&g->c, 3, 3, 0, 20, 31);
    if (o == 0x21 || o == 0x25 || o == 0x29) align = 1;
    if (o == 0x23 || o == 0x27 || o == 0x2B) align = 3;
    if (load) rd = rdst(g, RT(op));
    else rt = rget(g, RT(op));
    if (align)
    {
        ppc_andi_(&g->c, 0, 3, align);
        slow = ppc_bc_fwd(&g->c, 4, 0, PPC_EQ);
    }
    switch (o)
    {
    case 0x20: ppc_lbzx(&g->c, rd, JR_DMEM, 3); ppc_extsb(&g->c, rd, rd); break;
    case 0x24: ppc_lbzx(&g->c, rd, JR_DMEM, 3); break;
    case 0x21: ppc_lhax(&g->c, rd, JR_DMEM, 3); break;
    case 0x25: ppc_lhzx(&g->c, rd, JR_DMEM, 3); break;
    case 0x23: case 0x27: ppc_lwzx(&g->c, rd, JR_DMEM, 3); break;
    case 0x28: ppc_stbx(&g->c, rt, JR_DMEM, 3); break;
    case 0x29: ppc_sthx(&g->c, rt, JR_DMEM, 3); break;
    default: ppc_stwx(&g->c, rt, JR_DMEM, 3); break;
    }
    if (!align) return;
    done = ppc_b_fwd(&g->c);
    ppc_patch_here(&g->c, slow);
    call_exec(g, op, pc, 0, 1);
    if (load && rd) ppc_lwz(&g->c, rd, OFF_R(RT(op)), JR_RSP);
    ppc_patch_here(&g->c, done);
}

// ---- Vector unit in VMX (Xenon's VMX128 runs the plain VMX encodings) ----
// Each operation loads what it reads from H64Rsp (vr, acch/accm/accl,
// vcoh/vcol) into v0..v13 (volatile on both ABIs), computes the lanes as
// h64_rsp_vu.cpp does, and stores everything it writes. Element 0 is the
// first halfword in memory: lane 0 of a big-endian VMX register.
static void vx(H64PpcCode *c, u32 xo, u32 d, u32 a, u32 b) { ppc_put(c, (4u << 26) | (d << 21) | (a << 16) | (b << 11) | xo); }
static void va(H64PpcCode *c, u32 xo, u32 d, u32 a, u32 b, u32 cc) { ppc_put(c, (4u << 26) | (d << 21) | (a << 16) | (b << 11) | (cc << 6) | xo); }
enum { VADDUHM = 64, VADDUWM = 128, VADDCUW = 384, VAND = 1028, VANDC = 1092, VOR = 1156, VXOR = 1220,
       VMULESH = 840, VMULOSH = 328, VMULEUH = 584, VMULOUH = 72, VMRGHH = 76, VMRGLH = 332, VMRGHW = 140, VMRGLW = 396,
       VPKUWUM = 78, VPKSWSS = 462, VSRW = 644, VSRAW = 900, VSLW = 388, VSRH = 580, VSPLTISW = 908, VSPLTISH = 844,
       VCMPEQUW = 134, VCMPGTUH = 582, VPERM = 43, VSEL = 42 };
static void splt_w(H64PpcCode *c, u32 d, s32 imm) { vx(c, VSPLTISW, d, (u32)imm & 31, 0); }
static void splt_h(H64PpcCode *c, u32 d, s32 imm) { vx(c, VSPLTISH, d, (u32)imm & 31, 0); }

static void vld(Gen *g, u32 v, s32 off)
{
    ppc_li(&g->c, 11, off);
    ppc_put(&g->c, ppc_x(v, JR_RSP, 11, 103, 0));   // lvx
}

static void vst(Gen *g, u32 v, s32 off)
{
    ppc_li(&g->c, 11, off);
    ppc_put(&g->c, ppc_x(v, JR_RSP, 11, 231, 0));   // stvx
}

#define OFF_V(n) ((s32)(offsetof(H64Rsp, vr) + 16 * (n)))

// v = vr[vt] with element selector e applied.
static void v_sel(Gen *g, u32 v, u32 vt, u32 e)
{
    vld(g, v, OFF_V(vt));
    if (e >= 2)
    {
        put_ptr(g, 12, g->sys->rspJit->sel + 16 * e);
        ppc_put(&g->c, ppc_x(13, 0, 12, 103, 0));   // lvx v13, 0, r12
        va(&g->c, VPERM, v, v, v, 13);
    }
}

// Whether the operation has VMX code here.
static int vmx_op(const H64RspJit *j, u32 op)
{
    u32 o = op >> 26;
    if (!j->vmx) return 0;
    if (o == 0x12 && (op & 0x02000000u))
    {
        u32 f = op & 0x3F;
        // Not the multiplies: Xenon's VMX128 has no vmulesh/vmulosh/vmuleuh/
        // vmulouh (illegal instruction on the console; QEMU runs them). Their
        // code below stays for a float-based version.
        return f == 0x14 || f == 0x28 || f == 0x2A || f == 0x2C;
    }
    if ((o == 0x32 || o == 0x3A) && ((op >> 11) & 31) == 0x04 && ((op >> 7) & 15) == 0) return 1;   // LQV/SQV, element 0
    return 0;
}

static void emit_vmx(Gen *g, u32 op, u32 pc)
{
    H64PpcCode *c = &g->c;
    u32 o = op >> 26;
    if (o == 0x32 || o == 0x3A)
    {
        // LQV/SQV of a whole register at an aligned address, else the interpreter.
        u32 base = rget(g, RS(op)), vt = RT(op), slow, done;
        s32 imm = (s32)((op & 0x7F) ^ 0x40) - 0x40;
        ppc_addi(c, 3, base, imm * 16);
        ppc_rlwinm(c, 3, 3, 0, 20, 31);
        ppc_andi_(c, 0, 3, 15);
        slow = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        if (o == 0x32)
        {
            ppc_put(c, ppc_x(0, JR_DMEM, 3, 103, 0));   // lvx v0, dmem, addr
            vst(g, 0, OFF_V(vt));
        }
        else
        {
            vld(g, 0, OFF_V(vt));
            ppc_put(c, ppc_x(0, JR_DMEM, 3, 231, 0));   // stvx
        }
        done = ppc_b_fwd(c);
        ppc_patch_here(c, slow);
        call_exec(g, op, pc, 0, 1);
        ppc_patch_here(c, done);
        return;
    }
    {
        u32 e = (op >> 21) & 15, vt = (op >> 16) & 31, vs = (op >> 11) & 31, vd = (op >> 6) & 31, f = op & 0x3F;
        vld(g, 1, OFF_V(vs));
        v_sel(g, 2, vt, e);
        switch (f)
        {
        case 0x14:   // VADDC: sum, carry out into VCO low, VCO high cleared
            vx(c, VADDUHM, 3, 1, 2);
            vx(c, VCMPGTUH, 4, 1, 3);       // vs > sum (unsigned): carried
            vx(c, VXOR, 5, 5, 5);
            vst(g, 3, OFF(accl));
            vst(g, 4, OFF(vcol));
            vst(g, 5, OFF(vcoh));
            vst(g, 3, OFF_V(vd));
            return;
        case 0x28: case 0x2A: case 0x2C:   // VAND, VOR, VXOR
            vx(c, f == 0x28 ? VAND : f == 0x2A ? VOR : VXOR, 3, 1, 2);
            vst(g, 3, OFF(accl));
            vst(g, 3, OFF_V(vd));
            return;
        case 0x04:   // VMUDL: (vs * vte) >> 16 unsigned; accumulator = that
            vx(c, VMULEUH, 3, 1, 2);
            vx(c, VMULOUH, 4, 1, 2);
            vx(c, VMRGHW, 5, 3, 4);         // lanes 0-3 (32-bit products)
            vx(c, VMRGLW, 6, 3, 4);         // lanes 4-7
            splt_w(c, 7, -16);              // shift 16
            vx(c, VSRW, 5, 5, 7);
            vx(c, VSRW, 6, 6, 7);
            vx(c, VPKUWUM, 3, 5, 6);
            vx(c, VXOR, 4, 4, 4);
            vst(g, 3, OFF(accl));
            vst(g, 4, OFF(accm));
            vst(g, 4, OFF(acch));
            vst(g, 3, OFF_V(vd));
            return;
        case 0x00:   // VMULF: acc = vs * vte * 2 + 0x8000, result = acc >> 16 clamped
        {
            // p = vs * vte (32-bit); q = 2p + 0x8000 (mod 2^32). Only p =
            // 0x40000000 (-32768 * -32768) makes 2p + 0x8000 leave 32 bits:
            // then acch = 0 and the result clamps to 0x7FFF.
            vx(c, VMULESH, 3, 1, 2);
            vx(c, VMULOSH, 4, 1, 2);
            vx(c, VMRGHW, 5, 3, 4);         // p lanes 0-3
            vx(c, VMRGLW, 6, 3, 4);         // p lanes 4-7
            splt_w(c, 7, 1);
            splt_w(c, 8, 15);
            vx(c, VSLW, 7, 7, 8);           // 0x8000
            splt_w(c, 8, 1);
            splt_w(c, 9, -2);               // shift 30
            vx(c, VSLW, 8, 8, 9);           // 0x40000000
            vx(c, VCMPEQUW, 12, 5, 8);      // overflow lanes 0-3
            vx(c, VCMPEQUW, 13, 6, 8);      // 4-7
            vx(c, VADDUWM, 10, 5, 5);
            vx(c, VADDUWM, 10, 10, 7);      // q lanes 0-3
            vx(c, VADDUWM, 11, 6, 6);
            vx(c, VADDUWM, 11, 11, 7);      // q lanes 4-7
            vx(c, VPKUWUM, 3, 10, 11);
            vst(g, 3, OFF(accl));
            splt_w(c, 9, -16);              // shift 16
            vx(c, VSRW, 3, 10, 9);
            vx(c, VSRW, 4, 11, 9);
            vx(c, VPKUWUM, 3, 3, 4);
            vst(g, 3, OFF(accm));
            splt_w(c, 8, -1);               // shift 31
            vx(c, VSRAW, 3, 10, 8);
            vx(c, VSRAW, 4, 11, 8);
            vx(c, VANDC, 3, 3, 12);
            vx(c, VANDC, 4, 4, 13);
            vx(c, VPKUWUM, 3, 3, 4);
            vst(g, 3, OFF(acch));
            vx(c, VSRAW, 3, 10, 9);         // q >> 16 (signed)
            vx(c, VSRAW, 4, 11, 9);
            vx(c, VPKSWSS, 3, 3, 4);        // clamped to 16 bits
            vx(c, VPKUWUM, 12, 12, 13);     // overflow, halfwords
            splt_h(c, 5, -1);
            splt_h(c, 6, 1);
            vx(c, VSRH, 5, 5, 6);           // 0x7FFF
            va(c, VSEL, 3, 3, 5, 12);
            vst(g, 3, OFF_V(vd));
            return;
        }
        default:     // 0x08 VMACF: acc += vs * vte * 2, result = (acch:accm) clamped
        {
            u32 half;
            vx(c, VMULESH, 3, 1, 2);
            vx(c, VMULOSH, 4, 1, 2);
            vx(c, VMRGHW, 5, 3, 4);         // p lanes 0-3
            vx(c, VMRGLW, 6, 3, 4);         // p lanes 4-7
            vld(g, 1, OFF(accm));
            vld(g, 2, OFF(accl));
            vx(c, VMRGHH, 7, 1, 2);         // accm:accl lanes 0-3
            vx(c, VMRGLH, 8, 1, 2);         // lanes 4-7
            splt_w(c, 9, -1);               // shift 31
            // Adding 2p is adding p twice (2p may need 33 bits): each add's
            // carry out of the low 32 bits and p's sign go to acch.
            for (half = 0; half < 2; half++)
            {
                u32 lo = half ? 8 : 7, pr = half ? 6 : 5, d = half ? 11 : 10;
                vx(c, VADDCUW, d, lo, pr);  // carry 1
                vx(c, VADDUWM, lo, lo, pr);
                vx(c, VADDCUW, 3, lo, pr);  // carry 2
                vx(c, VADDUWM, lo, lo, pr);
                vx(c, VADDUWM, d, d, 3);
                vx(c, VSRAW, 3, pr, 9);     // sign: 0 or -1
                vx(c, VADDUWM, d, d, 3);
                vx(c, VADDUWM, d, d, 3);
            }
            vx(c, VPKUWUM, 3, 10, 11);      // acch increments (mod 2^16)
            vld(g, 4, OFF(acch));
            vx(c, VADDUHM, 4, 4, 3);
            vst(g, 4, OFF(acch));
            vx(c, VPKUWUM, 3, 7, 8);
            vst(g, 3, OFF(accl));
            splt_w(c, 9, -16);              // shift 16
            vx(c, VSRW, 5, 7, 9);
            vx(c, VSRW, 6, 8, 9);
            vx(c, VPKUWUM, 5, 5, 6);        // accm
            vst(g, 5, OFF(accm));
            vx(c, VMRGHH, 6, 4, 5);         // acch:accm lanes 0-3
            vx(c, VMRGLH, 7, 4, 5);
            vx(c, VPKSWSS, 3, 6, 7);
            vst(g, 3, OFF_V(vd));
            return;
        }
        }
    }
}

// ---- VMULF / VMACF in scalar PowerPC ----
// Xenon's VMX has no integer multiplies (d069569), and libdragon's mixer
// runs ~6000 of these a frame in the CPS2 ports (XvSF, SSF2T): each cost
// an interpreter call. Lane by lane as h64_rsp_vu.cpp's fast paths: the
// product in 64 bits, the 48-bit accumulator from its three halfwords, the
// result clamped to 16 bits (sat_mid). A lane writes vd[n] after reading
// vs[n] and vt[sel(n)]: when vd is vt with a selector that reads another
// lane, the interpreter keeps it.
static const u8 s_jsel[16][8] = {
    { 0, 1, 2, 3, 4, 5, 6, 7 }, { 0, 1, 2, 3, 4, 5, 6, 7 }, { 0, 0, 2, 2, 4, 4, 6, 6 }, { 1, 1, 3, 3, 5, 5, 7, 7 },
    { 0, 0, 0, 0, 4, 4, 4, 4 }, { 1, 1, 1, 1, 5, 5, 5, 5 }, { 2, 2, 2, 2, 6, 6, 6, 6 }, { 3, 3, 3, 3, 7, 7, 7, 7 },
    { 0, 0, 0, 0, 0, 0, 0, 0 }, { 1, 1, 1, 1, 1, 1, 1, 1 }, { 2, 2, 2, 2, 2, 2, 2, 2 }, { 3, 3, 3, 3, 3, 3, 3, 3 },
    { 4, 4, 4, 4, 4, 4, 4, 4 }, { 5, 5, 5, 5, 5, 5, 5, 5 }, { 6, 6, 6, 6, 6, 6, 6, 6 }, { 7, 7, 7, 7, 7, 7, 7, 7 },
};

static int mul_scalar_op(const H64RspJit *j, u32 op)
{
    u32 f = op & 0x3F, e = (op >> 21) & 15, vt = (op >> 16) & 31, vd = (op >> 6) & 31;
    (void)j;
    if ((op >> 26) != 0x12 || !(op & 0x02000000u) || (f != 0x00 && f != 0x08)) return 0;
    return !(vd == vt && e >= 2);
}

static void emit_mul_scalar(Gen *g, u32 op)
{
    H64PpcCode *c = &g->c;
    u32 e = (op >> 21) & 15, vt = (op >> 16) & 31, vs = (op >> 11) & 31, vd = (op >> 6) & 31, macf = (op & 0x3F) == 0x08, n;
    for (n = 0; n < 8; n++)
    {
        u32 hi, lo;
        // r3 = 2 * vs[n] * vt[sel] (64-bit)
        ppc_lha(c, 3, OFF_V(vs) + 2 * (s32)n, JR_RSP);
        ppc_lha(c, 4, OFF_V(vt) + 2 * (s32)s_jsel[e][n], JR_RSP);
        ppc_mulld(c, 3, 3, 4);
        ppc_add(c, 3, 3, 3);
        if (macf)
        {
            // r5 = acch:accm:accl (48 bits, unsigned as the interpreter builds it)
            ppc_lhz(c, 5, OFF(acch) + 2 * (s32)n, JR_RSP);
            ppc_lhz(c, 6, OFF(accm) + 2 * (s32)n, JR_RSP);
            ppc_lhz(c, 7, OFF(accl) + 2 * (s32)n, JR_RSP);
            ppc_sldi(c, 5, 5, 32);
            ppc_sldi(c, 6, 6, 16);
            ppc_or(c, 5, 5, 6);
            ppc_or(c, 5, 5, 7);
            ppc_add(c, 3, 3, 5);
        }
        else
        {
            ppc_li(c, 5, 0x4000);
            ppc_add(c, 5, 5, 5);   // 0x8000
            ppc_add(c, 3, 3, 5);
        }
        ppc_sth(c, 3, OFF(accl) + 2 * (s32)n, JR_RSP);
        ppc_srdi(c, 4, 3, 16);
        ppc_sth(c, 4, OFF(accm) + 2 * (s32)n, JR_RSP);
        ppc_srdi(c, 5, 3, 32);
        ppc_sth(c, 5, OFF(acch) + 2 * (s32)n, JR_RSP);
        // result: (s32)(acch:accm) clamped to 16 bits
        ppc_extsw(c, 4, 4);
        ppc_li(c, 6, 0x7FFF);
        ppc_cmpw(c, 0, 4, 6);
        hi = ppc_bc_fwd(c, 4, 0, PPC_GT);      // ble: in range above -> skip
        ppc_mr(c, 4, 6);
        ppc_patch_here(c, hi);
        ppc_cmpwi(c, 0, 4, -32768);
        lo = ppc_bc_fwd(c, 4, 0, PPC_LT);      // bge: skip
        ppc_li(c, 4, -32768);
        ppc_patch_here(c, lo);
        ppc_sth(c, 4, OFF_V(vd) + 2 * (s32)n, JR_RSP);
    }
}

// SSV of a whole element (even element): its two bytes stored at base +
// offset * 2, in any alignment (libdragon's mixer: ~1600 a frame in SSF2T 64);
// an address on DMEM's last byte (the store wraps) goes to the interpreter.
static void emit_ssv(Gen *g, u32 op, u32 pc)
{
    H64PpcCode *c = &g->c;
    u32 base = rget(g, RS(op)), vt = RT(op), e = (op >> 7) & 15, slow, done;
    s32 imm = (s32)((op & 0x7F) ^ 0x40) - 0x40;
    ppc_addi(c, 3, base, imm * 2);
    ppc_rlwinm(c, 3, 3, 0, 20, 31);
    ppc_cmplwi(c, 0, 3, 0xFFE);
    slow = ppc_bc_fwd(c, 12, 0, PPC_GT);   // bgt: the slow path
    ppc_lhz(c, 4, OFF_V(vt) + (s32)e, JR_RSP);
    ppc_rlwinm(c, 5, 4, 24, 24, 31);       // high byte
    ppc_stbx(c, 5, JR_DMEM, 3);
    ppc_addi(c, 3, 3, 1);
    ppc_stbx(c, 4, JR_DMEM, 3);
    done = ppc_b_fwd(c);
    ppc_patch_here(c, slow);
    call_exec(g, op, pc, 0, 1);
    ppc_patch_here(c, done);
}

// ---- More of the vector unit natively (2026-12-13, Resident Evil 64) ----
// RE64's RSP code (libdragon's rspq with its own 3D overlay) runs ~300000
// vector instructions a frame: each through the interpreter cost ~380 ns on
// the console. Exactly as h64_rsp_vu.cpp; `vnative` (ini rspvec=0, h64test
// --no-rsp-vec) leaves them to the interpreter (A/B checks).
enum { VADDSHS = 832, VSUBSHS = 1856, VSUBUHM = 1088, VCMPEQUH = 70, VNOR = 1284 };

// The multiplies (VMULF, VMACF, VMUDL/M/N/H, VMADL/M/N/H), lane by lane in
// scalar PowerPC (Xenon's VMX has no integer multiplies), in shared routines
// emitted once (emit_mul_routine): inline, ~200 words each filled RE64's
// 2 MB of RSP code within seconds (flushed 27 times in 2 s). The
// accumulator stays in H64Rsp: one lane's store and the next instruction's
// load of it are a whole vector op apart (no load-hit-store stall).
static int mad_scalar_op(const H64RspJit *j, u32 op)
{
    u32 f = op & 0x3F;
    if (!j->vnative || (op >> 26) != 0x12 || !(op & 0x02000000u)) return 0;
    return f == 0x00 || f == 0x08 || (f >= 0x04 && f <= 0x07) || (f >= 0x0C && f <= 0x0F);
}

// Routine for function f: r3 = &vs, r4 = &vt, r5 = &vd, r6 = 2 * the
// element each lane of vt reads (H64Rsp.jitSel[e]); uses r0, r7..r12, cr0.
static void emit_sat_lane(H64PpcCode *c, u32 in, u32 test, s32 neg, s32 pos, s32 vdOff)
{
    u32 bpos, bneg, d1, d2;
    ppc_cmpwi(c, 0, test, 32767);
    bpos = ppc_bc_fwd(c, 12, 0, PPC_GT);
    ppc_cmpwi(c, 0, test, -32768);
    bneg = ppc_bc_fwd(c, 12, 0, PPC_LT);
    ppc_sth(c, in, vdOff, 5);
    d1 = ppc_b_fwd(c);
    ppc_patch_here(c, bpos);
    ppc_li(c, 0, pos);
    ppc_sth(c, 0, vdOff, 5);
    d2 = ppc_b_fwd(c);
    ppc_patch_here(c, bneg);
    ppc_li(c, 0, neg);
    ppc_sth(c, 0, vdOff, 5);
    ppc_patch_here(c, d1);
    ppc_patch_here(c, d2);
}

static void emit_mul_routine(H64PpcCode *c, u32 f)
{
    u32 n, kind = f & 3, mad = (f & 8) != 0, frac = (f & 7) == 0;   // frac: VMULF / VMACF
    for (n = 0; n < 8; n++)
    {
        s32 o2 = 2 * (s32)n, hOff = OFF(acch) + o2, mOff = OFF(accm) + o2, lOff = OFF(accl) + o2;
        ppc_lbz(c, 7, (s32)n, 6);
        if (frac)
        {
            // acc = 2 * vs * vte + (VMULF 0x8000 | VMACF acc); result acch:accm clamped
            ppc_lha(c, 8, o2, 3);
            ppc_lhax(c, 9, 4, 7);
            ppc_mulld(c, 10, 8, 9);
            ppc_add(c, 10, 10, 10);
            if (!mad)
            {
                ppc_addi(c, 10, 10, 0x4000);
                ppc_addi(c, 10, 10, 0x4000);
            }
        }
        else if (kind == 3 && mad)
        {
            // VMADH: acch:accm += vs * vte (32 bits), accl kept; result clamped from accm
            ppc_lhz(c, 11, hOff, JR_RSP);
            ppc_lhz(c, 12, mOff, JR_RSP);
            ppc_lha(c, 8, o2, 3);
            ppc_lhax(c, 9, 4, 7);
            ppc_rlwinm(c, 11, 11, 16, 0, 15);
            ppc_or(c, 11, 11, 12);
            ppc_mullw(c, 10, 8, 9);
            ppc_add(c, 11, 11, 10);
            ppc_sth(c, 11, mOff, JR_RSP);
            ppc_rlwinm(c, 12, 11, 16, 16, 31);
            ppc_sth(c, 12, hOff, JR_RSP);
            ppc_extsw(c, 12, 11);
            emit_sat_lane(c, 11, 12, -32768, 0x7FFF, o2);
            continue;
        }
        else if (kind == 3)
        {
            // VMUDH: acc = (vs * vte) << 16; result clamped from accm
            ppc_lha(c, 8, o2, 3);
            ppc_lhax(c, 9, 4, 7);
            ppc_mullw(c, 10, 8, 9);
            ppc_sth(c, JR_ZERO, lOff, JR_RSP);
            ppc_sth(c, 10, mOff, JR_RSP);
            ppc_rlwinm(c, 11, 10, 16, 16, 31);
            ppc_sth(c, 11, hOff, JR_RSP);
            ppc_extsw(c, 11, 10);
            emit_sat_lane(c, 10, 11, -32768, 0x7FFF, o2);
            continue;
        }
        else if (kind == 0)
        {
            // L: (u16 * u16) >> 16
            ppc_lhz(c, 8, o2, 3);
            ppc_lhzx(c, 9, 4, 7);
            ppc_mullw(c, 10, 8, 9);
            ppc_rlwinm(c, 10, 10, 16, 16, 31);
        }
        else
        {
            // M: s16 * u16, N: u16 * s16 (64 bits)
            if (kind == 1) { ppc_lha(c, 8, o2, 3); ppc_lhzx(c, 9, 4, 7); }
            else { ppc_lhz(c, 8, o2, 3); ppc_lhax(c, 9, 4, 7); }
            ppc_mulld(c, 10, 8, 9);
        }
        if (mad)
        {
            // r10 += acch:accm:accl (only the low 48 bits are kept)
            ppc_lhz(c, 11, hOff, JR_RSP);
            ppc_lhz(c, 12, mOff, JR_RSP);
            ppc_lhz(c, 0, lOff, JR_RSP);
            ppc_sldi(c, 11, 11, 32);
            ppc_rlwinm(c, 12, 12, 16, 0, 15);
            ppc_or(c, 11, 11, 12);
            ppc_or(c, 11, 11, 0);
            ppc_add(c, 10, 10, 11);
        }
        ppc_sth(c, 10, lOff, JR_RSP);
        ppc_srdi(c, 11, 10, 16);
        ppc_sth(c, 11, mOff, JR_RSP);
        ppc_srdi(c, 12, 10, 32);
        ppc_sth(c, 12, hOff, JR_RSP);
        if (!mad && !frac)
        {
            ppc_sth(c, kind == 1 ? 11 : 10, o2, 5);   // VMUDL, VMUDN: accl; VMUDM: accm
            continue;
        }
        ppc_extsw(c, 11, 11);   // acch:accm as s32
        if (frac || kind == 1) emit_sat_lane(c, 11, 11, -32768, 0x7FFF, o2);   // accm, 0x8000 / 0x7FFF
        else emit_sat_lane(c, 10, 11, 0, -1, o2);                               // VMADL, VMADN: accl, 0x0000 / 0xFFFF
    }
    ppc_blr(c);
}

static void call_to(H64PpcCode *c, const u32 *target)
{
    s32 off = (s32)((const u8 *)target - (const u8 *)(c->buf + c->pos));
    ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));   // bl
}

static void emit_mad_scalar(Gen *g, u32 op)
{
    H64PpcCode *c = &g->c;
    u32 e = (op >> 21) & 15, vt = (op >> 16) & 31, vs = (op >> 11) & 31, vd = (op >> 6) & 31, f = op & 0x3F;
    if (vd == vt && e >= 2)
    {
        // vd written lane by lane while lanes read other elements of vt:
        // vt to the frame's parameter area first (48..63, no call runs meanwhile)
        ppc_ld(c, 3, OFF_V(vt), JR_RSP);
        ppc_ld(c, 4, OFF_V(vt) + 8, JR_RSP);
        ppc_std(c, 3, 48, 1);
        ppc_std(c, 4, 56, 1);
        ppc_addi(c, 4, 1, 48);
    }
    else ppc_addi(c, 4, JR_RSP, OFF_V(vt));
    ppc_addi(c, 3, JR_RSP, OFF_V(vs));
    ppc_addi(c, 5, JR_RSP, OFF_V(vd));
    ppc_addi(c, 6, JR_RSP, OFF(jitSel) + 8 * (s32)e);
    call_to(c, g->sys->rspJit->mulFn[f & 15]);
}

// LSV/LLV/LDV, SLV/SDV (and SSV of an odd element), LPV at an 8-byte aligned
// address with element 0: no DMEM wrap, the bytes of the register in range,
// else the interpreter. vr is in N64 byte order on these big-endian hosts.
// The copies are shared routines (emit_copy_routine): r3 = from, r4 = to.
static int lsd_op(const H64RspJit *j, u32 op)
{
    u32 o = op >> 26, t = (op >> 11) & 31, e = (op >> 7) & 15;
    if (!j->vnative || (o != 0x32 && o != 0x3A)) return 0;
    if (t >= 1 && t <= 3) return e + (1u << t) <= 16;
    return o == 0x32 && t == 0x06 && e == 0;   // LPV
}

// size 2, 4, 8: bytes r3 -> r4 (words when both are 4-byte aligned); size 0: LPV (8 bytes << 8 into halfwords)
static void emit_copy_routine(H64PpcCode *c, u32 size)
{
    u32 k, bytes;
    if (!size)
    {
        for (k = 0; k < 8; k++)
        {
            ppc_lbz(c, 0, (s32)k, 3);
            ppc_rlwinm(c, 0, 0, 8, 16, 23);
            ppc_sth(c, 0, 2 * (s32)k, 4);
        }
        ppc_blr(c);
        return;
    }
    if (size >= 4)
    {
        ppc_or(c, 0, 3, 4);
        ppc_andi_(c, 0, 0, 3);
        bytes = ppc_bc_fwd(c, 4, 0, PPC_EQ);   // bne: bytes
        for (k = 0; k < size; k += 4)
        {
            ppc_lwz(c, 0, (s32)k, 3);
            ppc_stw(c, 0, (s32)k, 4);
        }
        ppc_blr(c);
        ppc_patch_here(c, bytes);
    }
    for (k = 0; k < size; k++)
    {
        ppc_lbz(c, 0, (s32)k, 3);
        ppc_stb(c, 0, (s32)k, 4);
    }
    ppc_blr(c);
}

static void emit_lsd(Gen *g, u32 op, u32 pc)
{
    H64PpcCode *c = &g->c;
    H64RspJit *j = g->sys->rspJit;
    u32 o = op >> 26, t = (op >> 11) & 31, vt = RT(op), e = (op >> 7) & 15, base = rget(g, RS(op)), slow, done;
    u32 size = t == 0x06 ? 8 : 1u << t, dm = o == 0x32 ? 3 : 4;
    s32 imm = (s32)((op & 0x7F) ^ 0x40) - 0x40;
    ppc_addi(c, dm, base, imm * (s32)size);
    ppc_rlwinm(c, dm, dm, 0, 20, 31);
    if (t == 0x06)
    {
        ppc_andi_(c, 0, dm, 7);
        slow = ppc_bc_fwd(c, 4, 0, PPC_EQ);   // bne: not 8-byte aligned
    }
    else
    {
        ppc_cmplwi(c, 0, dm, 0x1000 - size);
        slow = ppc_bc_fwd(c, 12, 0, PPC_GT);
    }
    ppc_add(c, dm, dm, JR_DMEM);
    ppc_addi(c, dm == 3 ? 4 : 3, JR_RSP, OFF_V(vt) + (s32)e);
    call_to(c, j->copyFn[t == 0x06 ? 0 : t]);
    done = ppc_b_fwd(c);
    ppc_patch_here(c, slow);
    call_exec(g, op, pc, 0, 1);
    ppc_patch_here(c, done);
}

// MFC2/MTC2 of an even element (one aligned halfword).
static int mxc2_op(const H64RspJit *j, u32 op)
{
    u32 rs = (op >> 21) & 31;
    if (!j->vnative || (op >> 26) != 0x12 || (op & 0x02000000u)) return 0;
    return (rs == 0x00 || rs == 0x04) && !((op >> 7) & 1);
}

static void emit_mxc2(Gen *g, u32 op)
{
    H64PpcCode *c = &g->c;
    u32 rt = RT(op), rd = RD(op), e = (op >> 7) & 15;
    s32 off = OFF_V(rd) + (s32)e;
    if (RS(op) == 0x00)
    {
        if (rt) ppc_lha(c, rdst(g, rt), off, JR_RSP);
    }
    else ppc_sth(c, rget(g, rt), off, JR_RSP);
}

// VSAR, VMOV, VMRG, VADD, VSUB, VSUBC, VRCPH/VRSQH in VMX and a few scalar words.
static int vmx2_op(const H64RspJit *j, u32 op)
{
    u32 f = op & 0x3F;
    if (!j->vnative || !j->vmx || (op >> 26) != 0x12 || !(op & 0x02000000u)) return 0;
    return f == 0x1D || f == 0x33 || f == 0x27 || f == 0x10 || f == 0x11 || f == 0x15 || f == 0x32 || f == 0x36;
}

static void emit_vmx2(Gen *g, u32 op)
{
    H64PpcCode *c = &g->c;
    u32 e = (op >> 21) & 15, vt = (op >> 16) & 31, vs = (op >> 11) & 31, vd = (op >> 6) & 31, f = op & 0x3F, de = vs & 7;
    switch (f)
    {
    case 0x1D:   // VSAR: vd = acch / accm / accl (e 8, 9, 10), else 0
        if (e >= 8 && e <= 10) vld(g, 0, e == 8 ? OFF(acch) : e == 9 ? OFF(accm) : OFF(accl));
        else vx(c, VXOR, 0, 0, 0);
        vst(g, 0, OFF_V(vd));
        return;
    case 0x33:   // VMOV: vd[de] = vte[de], accl = vte
        ppc_lhz(c, 4, OFF_V(vt) + 2 * (s32)s_jsel[e][de], JR_RSP);
        v_sel(g, 0, vt, e);
        vst(g, 0, OFF(accl));
        ppc_sth(c, 4, OFF_V(vd) + 2 * (s32)de, JR_RSP);
        return;
    case 0x32: case 0x36:   // VRCPH, VRSQH: accl = vte, divin = vt[e & 7], divdp = 1, vd[de] = divout
        ppc_lha(c, 4, OFF_V(vt) + 2 * (s32)(e & 7), JR_RSP);
        ppc_lhz(c, 5, OFF(divout), JR_RSP);
        v_sel(g, 0, vt, e);
        vst(g, 0, OFF(accl));
        ppc_sth(c, 4, OFF(divin), JR_RSP);
        ppc_li(c, 6, 1);
        ppc_stw(c, 6, OFF(divdp), JR_RSP);
        ppc_sth(c, 5, OFF_V(vd) + 2 * (s32)de, JR_RSP);
        return;
    case 0x15:   // VSUBC: accl = vd = vs - vte; VCO low = borrow (vte > vs), VCO high = vs != vte
        vld(g, 1, OFF_V(vs));
        v_sel(g, 2, vt, e);
        vx(c, VSUBUHM, 3, 1, 2);
        vx(c, VCMPGTUH, 4, 2, 1);
        vx(c, VCMPEQUH, 5, 1, 2);
        vx(c, VNOR, 5, 5, 5);
        vst(g, 3, OFF(accl));
        vst(g, 3, OFF_V(vd));
        vst(g, 4, OFF(vcol));
        vst(g, 5, OFF(vcoh));
        return;
    case 0x27:   // VMRG: accl = vd = vccl ? vs : vte; VCO cleared
        vld(g, 1, OFF_V(vs));
        v_sel(g, 2, vt, e);
        vld(g, 3, OFF(vccl));
        va(c, VSEL, 4, 2, 1, 3);
        vx(c, VXOR, 5, 5, 5);
        vst(g, 4, OFF(accl));
        vst(g, 4, OFF_V(vd));
        vst(g, 5, OFF(vcoh));
        vst(g, 5, OFF(vcol));
        return;
    default:     // VADD / VSUB: vs +- vte +- carry (VCO low), accl wrapped, vd clamped; VCO cleared
    {
        u32 add = f == 0x10;
        vld(g, 1, OFF_V(vs));
        v_sel(g, 2, vt, e);
        vld(g, 3, OFF(vcol));               // 0 / 0xFFFF
        vx(c, add ? VADDUHM : VSUBUHM, 4, 1, 2);   // w: wrapped
        vx(c, add ? VADDSHS : VSUBSHS, 5, 1, 2);   // s: saturated
        vx(c, add ? VSUBUHM : VADDUHM, 6, 4, 3);   // accl = w +- carry
        splt_h(c, 7, 15);
        vx(c, VSRH, 7, 3, 7);               // carry 0 / 1
        vx(c, add ? VADDSHS : VSUBSHS, 8, 4, 7);   // w +- carry, clamped (right when w did not saturate)
        vx(c, VCMPEQUH, 9, 4, 5);           // no saturation in vs +- vte
        va(c, VSEL, 10, 5, 8, 9);           // saturated: s (the carry cannot bring it back in range)
        vx(c, VXOR, 11, 11, 11);
        vst(g, 6, OFF(accl));
        vst(g, 10, OFF_V(vd));
        vst(g, 11, OFF(vcoh));
        vst(g, 11, OFF(vcol));
        return;
    }
    }
}

// One non-branch instruction.
static void emit_op(Gen *g, u32 op, u32 pc)
{
    u32 o = op >> 26, f = op & 0x3F;
    H64PpcCode *c = &g->c;
    g->locked = 0;
    switch (o)
    {
    case 0x00:
    {
        u32 a, b, d;
        switch (f)
        {
        case 0x00: a = rget(g, RT(op)); d = rdst(g, RD(op)); ppc_rlwinm(c, d, a, SA(op), 0, 31 - SA(op)); return;
        case 0x02: a = rget(g, RT(op)); d = rdst(g, RD(op)); ppc_rlwinm(c, d, a, (32 - SA(op)) & 31, SA(op), 31); return;
        case 0x03: a = rget(g, RT(op)); d = rdst(g, RD(op)); ppc_srawi(c, d, a, SA(op)); return;
        case 0x04: case 0x06: case 0x07:
            a = rget(g, RT(op)); b = rget(g, RS(op));
            ppc_rlwinm(c, 0, b, 0, 27, 31);
            d = rdst(g, RD(op));
            if (f == 0x04) ppc_slw(c, d, a, 0);
            else if (f == 0x06) ppc_srw(c, d, a, 0);
            else ppc_sraw(c, d, a, 0);
            return;
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x2A: case 0x2B:
            a = rget(g, RS(op)); b = rget(g, RT(op));
            if (f == 0x2A || f == 0x2B)
            {
                if (f == 0x2A) ppc_cmpw(c, 0, a, b);
                else ppc_cmplw(c, 0, a, b);
                set_lt(g, rdst(g, RD(op)));
                return;
            }
            d = rdst(g, RD(op));
            if (f <= 0x21) ppc_add(c, d, a, b);
            else if (f <= 0x23) ppc_subf(c, d, b, a);
            else if (f == 0x24) ppc_and(c, d, a, b);
            else if (f == 0x25) ppc_or(c, d, a, b);
            else if (f == 0x26) ppc_xor(c, d, a, b);
            else ppc_nor(c, d, a, b);
            return;
        default:   // other encodings: SRLV rd, rs, rs (ares)
            a = rget(g, RS(op));
            ppc_rlwinm(c, 0, a, 0, 27, 31);
            d = rdst(g, RD(op));
            ppc_srw(c, d, a, 0);
            return;
        }
    }
    case 0x01: return;   // REGIMM other than the branches: nothing
    case 0x08: case 0x09: { u32 a = rget(g, RS(op)); ppc_addi(c, rdst(g, RT(op)), a, SIMM(op)); return; }
    case 0x0A: { u32 a = rget(g, RS(op)); ppc_cmpwi(c, 0, a, SIMM(op)); set_lt(g, rdst(g, RT(op))); return; }
    case 0x0B: { u32 a = rget(g, RS(op)); ppc_li(c, 0, SIMM(op)); ppc_cmplw(c, 0, a, 0); set_lt(g, rdst(g, RT(op))); return; }
    case 0x0C: { u32 a = rget(g, RS(op)); ppc_andi_(c, rdst(g, RT(op)), a, op & 0xFFFF); return; }
    case 0x0D: { u32 a = rget(g, RS(op)); ppc_ori(c, rdst(g, RT(op)), a, op & 0xFFFF); return; }
    case 0x0E: { u32 a = rget(g, RS(op)); ppc_xori(c, rdst(g, RT(op)), a, op & 0xFFFF); return; }
    case 0x0F: ppc_lis(c, rdst(g, RT(op)), SIMM(op)); return;
    case 0x10:
        if (RS(op) == 0x00 && RD(op) >= 4 && RD(op) <= 6)
        {
            // MFC0 SP_STATUS / DMA_FULL / DMA_BUSY, as h64_sp_read: no side
            // effect (libdragon's queue polls SP_STATUS ~2600 times a frame).
            H64PpcCode *c = &g->c;
            u32 d = rdst(g, RT(op));
            if (RD(op) == 4) ppc_lwz(c, 3, OFF(status), JR_RSP);
            if (RD(op) != 5)
            {
                ppc_lwz(c, 4, OFF(dmaBusy), JR_RSP);
                ppc_put(c, ppc_x(4, 4, 0, 26, 0));        // cntlzw r4, r4
                ppc_rlwinm(c, 4, 4, 27, 5, 31);           // srwi r4, r4, 5: 1 when zero
                ppc_xori(c, 4, 4, 1);                     // 1 when busy
            }
            if (RD(op) != 6)
            {
                ppc_lwz(c, 5, OFF(dmaFull), JR_RSP);
                ppc_put(c, ppc_x(5, 5, 0, 26, 0));
                ppc_rlwinm(c, 5, 5, 27, 5, 31);
                ppc_xori(c, 5, 5, 1);
            }
            if (RD(op) == 4)
            {
                ppc_rlwinm(c, 4, 4, 2, 0, 29);            // << 2: DMA_BUSY
                ppc_rlwinm(c, 5, 5, 3, 0, 28);            // << 3: DMA_FULL
                ppc_or(c, 3, 3, 4);
                ppc_or(c, d, 3, 5);
            }
            else ppc_mr(c, d, RD(op) == 5 ? 5 : 4);
        }
        else if (RS(op) == 0x00) call_exec_masked(g, op, pc, 0, 1u << RT(op));   // MFC0
        else if (RS(op) == 0x04) call_exec_masked(g, op, pc, 1u << RT(op), 0);   // MTC0 (compilable() keeps which)
        return;
    case 0x12: case 0x32: case 0x3A:
    {
        if (vmx_op(g->sys->rspJit, op))
        {
            emit_vmx(g, op, pc);
            return;
        }
        if (mad_scalar_op(g->sys->rspJit, op))
        {
            emit_mad_scalar(g, op);
            return;
        }
        if (mul_scalar_op(g->sys->rspJit, op))
        {
            emit_mul_scalar(g, op);
            return;
        }
        if (vmx2_op(g->sys->rspJit, op))
        {
            emit_vmx2(g, op);
            return;
        }
        if (mxc2_op(g->sys->rspJit, op))
        {
            emit_mxc2(g, op);
            return;
        }
        if ((op >> 26) == 0x3A && ((op >> 11) & 31) == 0x01 && !((op >> 7) & 1))
        {
            emit_ssv(g, op, pc);
            return;
        }
        if (lsd_op(g->sys->rspJit, op))
        {
            emit_lsd(g, op, pc);
            return;
        }
    }
    {
        // Vector unit: LWC2/SWC2 read their base, MTC2/CTC2 their source,
        // MFC2/CFC2 write a scalar register, the rest touch none.
        H64RspOp d;
        h64_rsp_decode_op(op, &d);
        call_exec_masked(g, op, pc, d.rUse, d.rDef);
        return;
    }
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: case 0x27: case 0x28: case 0x29: case 0x2B:
        emit_mem(g, op, pc);
        return;
    default:
        return;   // invalid encodings do nothing
    }
}

// A branch: its condition into cr2 (or its target into JR_TARGET), its link
// register. Returns the condition: BO for "taken" on cr2 (12 = bit set, 4 =
// clear) with *bit, or 0 when always taken.
static u32 emit_branch_head(Gen *g, u32 op, u32 pc, u32 *bit, int *dynamic, u32 *target)
{
    u32 o = op >> 26, a, b, bo = 0;
    H64PpcCode *c = &g->c;
    g->locked = 0;
    *dynamic = 0;
    *target = (pc + 4 + ((u32)SIMM(op) << 2)) & 0xFFF;
    switch (o)
    {
    case 0x00:   // JR, JALR
        a = rget(g, RS(op));
        ppc_rlwinm(c, JR_TARGET, a, 0, 20, 31);
        *dynamic = 1;
        *target = 0;   // known when it runs (the dispatcher adds its bit 2's single issue)
        if ((op & 0x3F) == 0x09) ppc_li(c, rdst(g, RD(op)), (s32)((pc + 8) & 0xFFF));
        return 0;
    case 0x01:
        a = rget(g, RS(op));
        ppc_cmpwi(c, 2, a, 0);
        *bit = PPC_LT;
        bo = (RT(op) & 1) ? 4 : 12;   // BGEZ(AL): lt clear; BLTZ(AL): lt set
        if (RT(op) & 0x10) ppc_li(c, rdst(g, 31), (s32)((pc + 8) & 0xFFF));
        return bo;
    case 0x02: case 0x03:
        *target = (op & 0x3FFFFFF) << 2 & 0xFFF;
        if (o == 0x03) ppc_li(c, rdst(g, 31), (s32)((pc + 8) & 0xFFF));
        return 0;
    case 0x04: case 0x05:
        a = rget(g, RS(op)); b = rget(g, RT(op));
        ppc_cmpw(c, 2, a, b);
        *bit = PPC_EQ;
        return o == 0x04 ? 12 : 4;
    default:   // 0x06 BLEZ, 0x07 BGTZ
        a = rget(g, RS(op));
        ppc_cmpwi(c, 2, a, 0);
        *bit = PPC_GT;
        return o == 0x06 ? 4 : 12;
    }
}

static void add_counts(Gen *g, u32 clocks, u32 insns, u32 stalls, u32 dual)
{
    if (clocks) { ppc_addi(&g->c, JR_FRAC, JR_FRAC, -(s32)(3 * clocks)); ppc_addi(&g->c, JR_CLK, JR_CLK, (s32)clocks); }
    if (insns) ppc_addi(&g->c, JR_INS, JR_INS, (s32)insns);
    if (stalls) ppc_addi(&g->c, JR_STL, JR_STL, (s32)stalls);
    if (dual) ppc_addi(&g->c, JR_DUAL, JR_DUAL, (s32)dual);
}

static void key_from_sim(RspKey *k, const H64RspSim *s)
{
    memset(k, 0, sizeof(*k));
    memcpy(k->stage, s->stage, sizeof(k->stage));
    k->singleIssue = s->singleIssue;
}

static void sim_from_key(H64RspSim *s, const RspKey *k)
{
    memset(s, 0, sizeof(*s));
    memcpy(s->stage, k->stage, sizeof(s->stage));
    s->singleIssue = k->singleIssue;
}

// Keys copied and compared a word at a time: the dispatcher does it ~5000
// times a frame in libdragon's ports, and the XDK compiler's memcpy/memcmp
// of a few bytes are byte loops (CLAUDE.md, Xbox 360 CPU lessons).
typedef char RspKeyWords[sizeof(RspKey) == 10 * 4 && sizeof(H64RspStage) == 3 * 4 ? 1 : -1];

static void stages_copy(H64RspStage *d, const H64RspStage *s)
{
    u32 i;
    for (i = 0; i < 3; i++) { d[i].rWrite = s[i].rWrite; d[i].vWrite = s[i].vWrite; d[i].load = s[i].load; }
}

static void key_from_rsp(RspKey *k, const H64Rsp *rsp)
{
    stages_copy(k->stage, rsp->stage);
    k->singleIssue = rsp->singleIssue;
}

static int key_equal(const RspKey *a, const RspKey *b)
{
    const u32 *x = (const u32 *)a, *y = (const u32 *)b;
    u32 i, d = 0;
    for (i = 0; i < 10; i++) d |= x[i] ^ y[i];
    return d == 0;
}

static RspBlock *find_block(RspPool *p, u32 pc, const RspKey *k)
{
    RspBlock *b;
    for (b = p->head[pc >> 2]; b; b = b->next)
        if (key_equal(&b->key, k)) return b;
    return 0;
}

static void flush_all(H64RspJit *j, H64System *sys)
{
    u32 i;
    for (i = 0; i < j->nPools; i++) free(j->pools[i]);
    j->nPools = 0;
    j->cur = 0;
    j->nBlocks = 0;
    j->nMid = 0;
    j->memUsed = j->runtimeEnd;
    j->loopBlock = 0;
    j->stats.flushes++;
    sys->rsp.imemDirty = 1;
}

// Exit tail: counts, then a branch (patched when linked) to a stub that
// leaves with the exit record.
static void emit_exit(Gen *g, RspExit *e, u32 *stubs, u32 *nStubs)
{
    add_counts(g, e->clocks, e->insns, e->stalls, e->dual);
    if (e->kind == EX_JR)
    {
        ppc_stw(&g->c, JR_TARGET, OFF(pc), JR_RSP);
        ppc_stw(&g->c, JR_TARGET, OFF(delayTarget), JR_RSP);
    }
    stubs[(*nStubs)++] = ppc_b_fwd(&g->c);
}

// A group whose start the catch-up may not reach: the block leaves there,
// with the registers it changed stored, in the state the interpreter would
// have stopped in (tails emitted after the block).
struct MidExit
{
    u32 at;             // the bc to patch
    RspExit *e;
    int owner[N_SLOTS], dirty[N_SLOTS];
};

static void mid_check(Gen *g, H64RspJit *j, MidExit *mids, u32 *nMids, RspBlock *b, u32 pc, const H64RspSim *cur,
                      u32 clkNeeded, u32 clk, u32 ins, u32 stl, u32 dl)
{
    MidExit *m = &mids[*nMids];
    RspExit *e = &j->mid[j->nMid + *nMids];
    memset(e, 0, sizeof(*e));
    e->kind = EX_BUDGET;
    e->target = pc;
    key_from_sim(&e->key, cur);
    e->block = b;
    e->clocks = clk;
    e->insns = ins;
    e->stalls = stl;
    e->dual = dl;
    m->e = e;
    memcpy(m->owner, g->owner, sizeof(m->owner));
    memcpy(m->dirty, g->dirty, sizeof(m->dirty));
    ppc_cmpwi(&g->c, 0, JR_FRAC, (s32)(3 + 3 * clkNeeded));
    m->at = ppc_bc_fwd(&g->c, 12, 0, PPC_LT);
    (*nMids)++;
}

static RspBlock *compile(H64System *sys, RspPool *p, u32 pc0, const RspKey *key)
{
    H64RspJit *j = sys->rspJit;
    const u8 *im = sys->spMem + 0x1000;
    Gen g;
    RspBlock *b;
    H64RspSim cur;
    u32 pc = pc0, groups = 0, clk = 0, ins = 0, stl = 0, dl = 0, clkBeforeLast = 0, needAt;
    u32 stubAt[3], nStubs = 0, k, words;
    int allPure = 1, ended = 0;
    u32 totalIns = 0, nMids = 0;
    MidExit mids[MAX_GROUPS + 2];
    if (j->nBlocks >= MAX_BLOCKS || j->nMid + MAX_GROUPS + 2 > MAX_MID || j->memUsed + BLOCK_WORDS * 4 + 256 > j->memSize)
        return 0;
    b = &j->blocks[j->nBlocks];
    memset(b, 0, sizeof(*b));
    b->pc = pc0;
    b->key = *key;
    memset(&g, 0, sizeof(g));
    g.sys = sys;
    g.c.buf = (u32 *)(j->mem + j->memUsed);
    g.c.cap = BLOCK_WORDS;
    rc_init(&g);
    sim_from_key(&cur, key);
    ppc_cmpwi(&g.c, 0, JR_FRAC, 3);   // the first group starts when cycleFrac >= 3
    needAt = 0;
    (void)needAt;
    stubAt[nStubs++] = ppc_bc_fwd(&g.c, 12, 0, PPC_LT);   // no budget
    while (!ended && groups < MAX_GROUPS)
    {
        u32 w0 = h64_load_be32(im + pc), w1 = h64_load_be32(im + ((pc + 4) & 0xFFC));
        u32 issued, s, d, cgrp, brWord = 0, brPc = 0, dsPc, ds, n;
        H64RspSim t = cur;
        H64RspOp o0, o1;
        if (!compilable(w0)) break;
        cgrp = h64_rsp_sim_group(&t, w0, w1, 0, 0, &issued, &s, &d);
        if (issued == 2 && !compilable(w1)) break;
        h64_rsp_decode_op(w0, &o0);
        h64_rsp_decode_op(w1, &o1);
        if (o0.flags & H64_RSPOP_BRANCH) { brWord = w0; brPc = pc; }
        else if (issued == 2 && (o1.flags & H64_RSPOP_BRANCH)) { brWord = w1; brPc = (pc + 4) & 0xFFF; }
        if (!brWord)
        {
            if (!(o0.flags & H64_RSPOP_PURE) || (issued == 2 && !(o1.flags & H64_RSPOP_PURE))) allPure = 0;
            if (groups) mid_check(&g, j, mids, &nMids, b, pc, &cur, clk, clk, ins, stl, dl);
            emit_op(&g, w0, pc);
            if (issued == 2) emit_op(&g, w1, (pc + 4) & 0xFFF);
            clkBeforeLast = clk;
            cur = t;
            clk += cgrp; ins += issued; stl += s; dl += d;
            pc = (pc + 4 * issued) & 0xFFF;
            groups++;
            if (g.c.pos > BLOCK_WORDS - 600) break;
            continue;
        }
        // A branch and its delay slot (a group of its own: a branch group
        // makes the next one single-issue).
        dsPc = (brPc + 4) & 0xFFF;
        ds = h64_load_be32(im + dsPc);
        if (!compilable(ds) || is_branch(ds)) break;
        {
            H64RspSim tT = cur, tN = cur;
            u32 bit = 0, target, bo, cT, cN, cdT, cdN, iT, iN, sT, sN, dT, dN, i2, s2, d2, dsNext;
            int dynamic, cond;
            RspExit *eT = &b->exits[0], *eN = &b->exits[1];
            H64RspOp od;
            {
                // The branch group and its delay slot both, or neither (the
                // interpreter then stops between them).
                H64RspSim tb = cur;
                u32 cb = h64_rsp_sim_group(&tb, w0, w1, 0, 0, &i2, &s2, &d2);
                mid_check(&g, j, mids, &nMids, b, pc, &cur, clk + cb, clk, ins, stl, dl);
            }
            if (issued == 2)
            {
                if (!(o0.flags & H64_RSPOP_PURE)) allPure = 0;
                emit_op(&g, w0, pc);
            }
            bo = emit_branch_head(&g, brWord, brPc, &bit, &dynamic, &target);
            cond = bo != 0;
            if (((brWord >> 26) == 0x01 && (RT(brWord) & 0x10)) || (brWord >> 26) == 0x03 ||
                ((brWord >> 26) == 0x00 && (brWord & 0x3F) == 0x09))
                allPure = 0;   // links: not a wait loop
            dsNext = h64_load_be32(im + ((dsPc + 4) & 0xFFC));
            cT = h64_rsp_sim_group(&tT, w0, w1, 1, target, &iT, &sT, &dT);
            cdT = h64_rsp_sim_group(&tT, ds, dsNext, 0, 0, &i2, &s2, &d2);
            sT += s2; dT += d2;
            cN = h64_rsp_sim_group(&tN, w0, w1, 0, 0, &iN, &sN, &dN);
            cdN = h64_rsp_sim_group(&tN, ds, dsNext, 0, 0, &i2, &s2, &d2);
            sN += s2; dN += d2;
            h64_rsp_decode_op(ds, &od);
            if (!(od.flags & H64_RSPOP_PURE)) allPure = 0;
            emit_op(&g, ds, dsPc);
            rc_store(&g, 0);
            clkBeforeLast = clk + (cT > cN ? cT : cN);
            n = ins + issued + 1;
            totalIns = n;
            // Taken path (always, for jumps), then the fallthrough.
            {
                u32 skip = 0;
                if (cond) skip = ppc_bc_fwd(&g.c, bo ^ 8, 2, bit);   // not taken: on to the fallthrough exit
                eT->kind = dynamic ? EX_JR : EX_STATIC;
                eT->target = target;
                key_from_sim(&eT->key, &tT);
                eT->block = b;
                eT->clocks = clk + cT + cdT;
                eT->insns = n;
                eT->stalls = stl + sT;
                eT->dual = dl + dT;
                eT->selfLoop = !dynamic && allPure && target == pc0 && !memcmp(&eT->key, key, sizeof(*key));
                if (!dynamic)
                {
                    ppc_li32u(&g.c, 0, target);
                    ppc_stw(&g.c, 0, OFF(delayTarget), JR_RSP);
                }
                emit_exit(&g, eT, stubAt, &nStubs);
                if (cond)
                {
                    ppc_patch_here(&g.c, skip);
                    eN->kind = EX_STATIC;
                    eN->target = (dsPc + 4) & 0xFFF;
                    key_from_sim(&eN->key, &tN);
                    eN->block = b;
                    eN->clocks = clk + cN + cdN;
                    eN->insns = n;
                    eN->stalls = stl + sN;
                    eN->dual = dl + dN;
                    emit_exit(&g, eN, stubAt, &nStubs);
                }
            }
            groups += 2;
            ended = cond ? 2 : 1;
        }
    }
    if (!groups)
    {
        bit_set(p->nocomp, pc0);
        return 0;
    }
    if (!ended)
    {
        // Stopped before an instruction left to the interpreter, or long enough.
        RspExit *e = &b->exits[0];
        rc_store(&g, 0);
        e->kind = EX_STATIC;
        e->target = pc;
        key_from_sim(&e->key, &cur);
        e->block = b;
        e->clocks = clk;
        e->insns = ins;
        e->stalls = stl;
        e->dual = dl;
        emit_exit(&g, e, stubAt, &nStubs);
        ended = 1;
        totalIns = ins;
    }
    b->need = 3 * clkBeforeLast + 3;
    if (b->need > 32767 || g.c.overflow)
    {
        bit_set(p->nocomp, pc0);
        return 0;
    }
    // Budget tails: the registers dirty at that point, the counts so far.
    for (k = 0; k < nMids; k++)
    {
        MidExit *m = &mids[k];
        int s;
        ppc_patch_here(&g.c, m->at);
        for (s = 0; s < N_SLOTS; s++)
            if (m->owner[s] > 0 && m->dirty[s]) ppc_stw(&g.c, slot_reg(s), OFF_R(m->owner[s]), JR_RSP);
        add_counts(&g, m->e->clocks, m->e->insns, m->e->stalls, m->e->dual);
        put_ptr(&g, 3, m->e);
        branch_to(&g.c, j->rtExit);
    }
    b->entry.kind = EX_NOBUDGET;
    b->entry.block = b;
    // Stubs: each leaves with its record in r3.
    for (k = 0; k < nStubs; k++)
    {
        RspExit *e = k == 0 ? &b->entry : &b->exits[k - 1];
        ppc_patch_here(&g.c, stubAt[k]);
        if (k) e->patch = g.c.buf + stubAt[k];
        put_ptr(&g, 3, e);
        branch_to(&g.c, j->rtExit);
    }
    if (g.c.overflow)
    {
        bit_set(p->nocomp, pc0);
        return 0;
    }
    b->body = g.c.buf;
    words = g.c.pos;
    if (j->flushIcache) j->flushIcache(b->body, words * 4);
    j->memUsed = (j->memUsed + words * 4 + 63) & ~63u;
    j->nBlocks++;
    j->nMid += nMids;
    j->stats.compiles++;
    b->next = p->head[pc0 >> 2];
    p->head[pc0 >> 2] = b;
    // The instructions after the first: a catch-up that ends inside the
    // block leaves the interpreter there, which runs on to a block start.
    for (k = 1; k < totalIns; k++) bit_set(p->inside, (pc0 + 4 * k) & 0xFFF);
    return b;
}

// ---- Runtime ----
static void emit_runtime(H64RspJit *j)
{
    H64PpcCode c;
    u8 *start = j->mem;
    u32 r;
#if defined(H64_JIT_ABI_ELFV1)
    start += 32;
#endif
    memset(&c, 0, sizeof(c));
    c.buf = (u32 *)start;
    c.cap = 32768;
#if defined(H64_JIT_ABI_XBOX)
    ppc_stwu(&c, 1, -FRAME, 1);
#else
    ppc_stdu(&c, 1, -FRAME, 1);
#endif
    ppc_mflr(&c, 0);
    ppc_std(&c, 0, FRAME_LR, 1);
    ppc_mfcr(&c, 0);
    ppc_stw(&c, 0, FRAME_CR, 1);
    for (r = 14; r < 32; r++) ppc_std(&c, r, FRAME_GPR(r), 1);
    ppc_mr(&c, JR_SYS, 3);
    ppc_li32u(&c, 0, (u32)offsetof(H64System, rsp));
    ppc_add(&c, JR_RSP, JR_SYS, 0);
    ppc_li32u(&c, 0, (u32)offsetof(H64System, spMem));
    ppc_add(&c, JR_DMEM, JR_SYS, 0);
    ppc_lwz(&c, JR_FRAC, OFF(cycleFrac), JR_RSP);
    ppc_extsw(&c, JR_FRAC, JR_FRAC);
    ppc_li(&c, JR_CLK, 0);
    ppc_li(&c, JR_INS, 0);
    ppc_li(&c, JR_STL, 0);
    ppc_li(&c, JR_DUAL, 0);
    ppc_li(&c, JR_ZERO, 0);
    ppc_mtctr(&c, 4);
    ppc_bctr(&c);
    j->rtExit = c.buf + c.pos;
    ppc_stw(&c, JR_FRAC, OFF(cycleFrac), JR_RSP);
    ppc_ld(&c, 0, OFF(clocks), JR_RSP);
    ppc_add(&c, 0, 0, JR_CLK);
    ppc_std(&c, 0, OFF(clocks), JR_RSP);
    ppc_ld(&c, 0, OFF(instructions), JR_RSP);
    ppc_add(&c, 0, 0, JR_INS);
    ppc_std(&c, 0, OFF(instructions), JR_RSP);
    ppc_ld(&c, 0, OFF(stalls), JR_RSP);
    ppc_add(&c, 0, 0, JR_STL);
    ppc_std(&c, 0, OFF(stalls), JR_RSP);
    ppc_ld(&c, 0, OFF(dualIssues), JR_RSP);
    ppc_add(&c, 0, 0, JR_DUAL);
    ppc_std(&c, 0, OFF(dualIssues), JR_RSP);
    ppc_lwz(&c, 0, FRAME_CR, 1);
    ppc_mtcrf(&c, 0x38, 0);   // cr2..cr4
    ppc_ld(&c, 0, FRAME_LR, 1);
    ppc_mtlr(&c, 0);
    for (r = 14; r < 32; r++) ppc_ld(&c, r, FRAME_GPR(r), 1);
    ppc_addi(&c, 1, 1, FRAME);
    ppc_blr(&c);
#if defined(H64_JIT_ABI_ELFV1)
    {
        u64 *desc = (u64 *)j->mem;
        desc[0] = (u64)(uintptr_t)start;
        desc[1] = 0;
        desc[2] = 0;
        j->enterFn = (void *)desc;
    }
#else
    j->enterFn = (void *)start;
#endif
    {
        static const u32 fns[10] = { 0x00, 0x04, 0x05, 0x06, 0x07, 0x08, 0x0C, 0x0D, 0x0E, 0x0F };
        u32 k;
        for (k = 0; k < 10; k++)
        {
            j->mulFn[fns[k]] = c.buf + c.pos;
            emit_mul_routine(&c, fns[k]);
        }
        for (k = 0; k < 4; k++)
        {
            j->copyFn[k] = c.buf + c.pos;
            emit_copy_routine(&c, k ? 1u << k : 0);
        }
    }
    j->runtimeEnd = ((u32)(start - j->mem) + c.pos * 4 + 63) & ~63u;
    j->memUsed = j->runtimeEnd;
    if (j->flushIcache) j->flushIcache(j->mem, j->runtimeEnd);
}

static u32 imem_hash(const u8 *im)
{
    u32 h = 2166136261u, i;
    for (i = 0; i < 0x1000; i += 4) h = (h ^ h64_load_be32(im + i)) * 16777619u;
    return h;
}

static RspPool *select_pool(H64System *sys)
{
    H64RspJit *j = sys->rspJit;
    const u8 *im = sys->spMem + 0x1000;
    u32 h = imem_hash(im), i;
    RspPool *p;
    sys->rsp.imemDirty = 0;
    for (i = 0; i < j->nPools; i++)
        if (j->pools[i]->hash == h && !memcmp(j->pools[i]->imem, im, 0x1000))
            return j->cur = j->pools[i];
    if (j->nPools >= MAX_POOLS) flush_all(j, sys);
    sys->rsp.imemDirty = 0;
    p = (RspPool *)calloc(1, sizeof(RspPool));
    if (!p) return j->cur = 0;
    p->hash = h;
    memcpy(p->imem, im, 0x1000);
    j->pools[j->nPools++] = p;
    j->stats.pools++;
    return j->cur = p;
}

static RspBlock *get_block(H64System *sys, u32 pc, const RspKey *k, int fromInterp)
{
    H64RspJit *j = sys->rspJit;
    RspPool *p = j->cur;
    RspBlock *b = find_block(p, pc, k);
    if (b) return b;
    (void)fromInterp;
    if (bit_get(p->nocomp, pc)) return 0;
    b = compile(sys, p, pc, k);
    if (!b && (j->nBlocks >= MAX_BLOCKS || j->memUsed + BLOCK_WORDS * 4 + 256 > j->memSize))
    {
        flush_all(j, sys);
        if (!select_pool(sys)) return 0;
        b = compile(sys, j->cur, pc, k);
    }
    return b;
}

static void link(H64RspJit *j, u32 *patch, const RspBlock *to)
{
    s32 off = (s32)((const u8 *)to->body - (const u8 *)patch);
    *patch = 0x48000000u | ((u32)off & 0x03FFFFFCu);
    if (j->flushIcache) j->flushIcache(patch, 4);
    j->stats.links++;
}

static void set_state(H64Rsp *rsp, u32 pc, const RspKey *k)
{
    rsp->pc = pc & 0xFFF;
    rsp->nextPc = (pc + 4) & 0xFFF;
    stages_copy(rsp->stage, k->stage);
    rsp->singleIssue = k->singleIssue;
    rsp->delaySlot = 0;
    rsp->branchTaken = 0;
}

// --rsp-jit-check: the block runs on its own, then the interpreter runs the
// same instructions from a copy of the state; any difference is reported.
static void check_block(H64System *sys, RspBlock *b)
{
    static H64Rsp before, after;
    static u8 dmemBefore[0x1000], dmemAfter[0x1000];
    H64Rsp *rsp = &sys->rsp;
    H64RspJit *j = sys->rspJit;
    RspExit *e;
    u64 insns;
    before = *rsp;
    memcpy(dmemBefore, sys->spMem, 0x1000);
    e = (RspExit *)((EnterFn)j->enterFn)(sys, b->body);
    if (e->kind == EX_NOBUDGET) set_state(rsp, e->block->pc, &e->block->key);
    else if (e->kind == EX_STATIC || e->kind == EX_BUDGET) set_state(rsp, e->target, &e->key);
    else { RspKey k = e->key; if (rsp->pc & 4) k.singleIssue = 1; set_state(rsp, rsp->pc, &k); }
    after = *rsp;
    memcpy(dmemAfter, sys->spMem, 0x1000);
    *rsp = before;
    memcpy(sys->spMem, dmemBefore, 0x1000);
    insns = after.instructions;
    while (rsp->instructions < insns && !(rsp->status & 1))
        rsp->cycleFrac -= 3 * (s32)h64_rsp_issue(sys);
    if (memcmp(rsp->r, after.r, sizeof(rsp->r)) || rsp->pc != after.pc || rsp->cycleFrac != after.cycleFrac ||
        rsp->clocks != after.clocks || memcmp(rsp->stage, after.stage, sizeof(rsp->stage)) ||
        rsp->singleIssue != after.singleIssue || rsp->delaySlot != after.delaySlot || rsp->delayTarget != after.delayTarget ||
        rsp->stalls != after.stalls || rsp->dualIssues != after.dualIssues || memcmp(sys->spMem, dmemAfter, 0x1000) ||
        memcmp(rsp->vr, after.vr, sizeof(rsp->vr)) || memcmp(rsp->acch, after.acch, 3 * sizeof(rsp->acch)) ||
        memcmp(rsp->vcoh, after.vcoh, 5 * sizeof(rsp->vcoh)) || rsp->divin != after.divin || rsp->divout != after.divout ||
        rsp->divdp != after.divdp)
    {
        u32 i;
        H64_WARN("[rspjit] check: block %03X (exit kind %d) differs: pc %03X/%03X frac %d/%d clocks %llu/%llu stalls %llu/%llu dual %llu/%llu single %d/%d slot %d/%d dt %03X/%03X",
                 b->pc, e->kind, rsp->pc, after.pc, rsp->cycleFrac, after.cycleFrac, (unsigned long long)rsp->clocks,
                 (unsigned long long)after.clocks, (unsigned long long)rsp->stalls, (unsigned long long)after.stalls,
                 (unsigned long long)rsp->dualIssues, (unsigned long long)after.dualIssues, rsp->singleIssue, after.singleIssue,
                 rsp->delaySlot, after.delaySlot, rsp->delayTarget, after.delayTarget);
        for (i = 0; i < 32; i++)
            if (rsp->r[i] != after.r[i]) H64_WARN("[rspjit]   r%u %08X (interpreter) %08X (recompiled)", i, rsp->r[i], after.r[i]);
        for (i = 0; i < 3; i++)
            if (memcmp(&rsp->stage[i], &after.stage[i], sizeof(rsp->stage[i])))
                H64_WARN("[rspjit]   stage %u: %08X %08X %u / %08X %08X %u", i, rsp->stage[i].rWrite, rsp->stage[i].vWrite,
                         rsp->stage[i].load, after.stage[i].rWrite, after.stage[i].vWrite, after.stage[i].load);
        if (memcmp(sys->spMem, dmemAfter, 0x1000)) H64_WARN("[rspjit]   DMEM differs");
        for (i = 0; i < 32; i++)
            if (memcmp(rsp->vr[i], after.vr[i], 16)) H64_WARN("[rspjit]   v%u differs", i);
        if (memcmp(rsp->acch, after.acch, 3 * sizeof(rsp->acch))) H64_WARN("[rspjit]   accumulator differs");
        if (memcmp(rsp->vcoh, after.vcoh, 5 * sizeof(rsp->vcoh))) H64_WARN("[rspjit]   flags differ");
    }
    // Go on from the interpreter's state (it is the reference).
}

void h64_rsp_jit_advance(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    H64RspJit *j = sys->rspJit;
    int fromInterp = 1;
    j->loopBlock = 0;
    while (rsp->cycleFrac >= 3)
    {
        RspKey k;
        RspBlock *b;
        RspExit *e;
        if ((rsp->status & 0x20) || rsp->delaySlot || (rsp->pc & 3))   // single step (SP_STATUS), mid-branch, odd pc
        {
            j->stats.interpGroups++;
            j->stats.interpWhy[3]++;
            if (h64_rsp_interp_group(sys)) return;
            fromInterp = 1;
            continue;
        }
        if (rsp->imemDirty || !j->cur)
            if (!select_pool(sys)) { if (h64_rsp_interp_group(sys)) return; continue; }
        key_from_rsp(&k, rsp);
        b = get_block(sys, rsp->pc, &k, fromInterp);
        if (!b)
        {
            j->stats.interpGroups++;
            j->stats.interpWhy[b ? 0 : bit_get(j->cur->inside, rsp->pc) && !bit_get(j->cur->nocomp, rsp->pc) ? 1 : 2]++;
            if (h64_rsp_interp_group(sys)) return;
            fromInterp = 1;
            continue;
        }
        j->stats.entries++;
        if (j->check)
        {
            check_block(sys, b);
            fromInterp = 1;
            continue;
        }
        {
            u64 t0 = h64_prof_now(sys);
            e = (RspExit *)((EnterFn)j->enterFn)(sys, b->body);
            j->stats.codeTicks += h64_prof_now(sys) - t0;
        }
        fromInterp = 0;
        if (e->kind == EX_NOBUDGET)
        {
            j->stats.exitsBudget++;
            set_state(rsp, e->block->pc, &e->block->key);
            continue;
        }
        if (e->kind == EX_BUDGET)
        {
            j->stats.exitsBudget++;
            set_state(rsp, e->target, &e->key);
            // Cycles left but not for a branch and its delay slot: the
            // interpreter runs the branch group and stops between them.
            if (rsp->cycleFrac >= 3)
            {
                j->stats.interpGroups++;
                j->stats.interpWhy[0]++;
                if (h64_rsp_interp_group(sys)) return;
                fromInterp = 1;
            }
            continue;
        }
        if (e->kind == EX_JR)
        {
            RspKey jk = e->key;
            j->stats.exitsJr++;
            if (rsp->pc & 4) jk.singleIssue = 1;
            set_state(rsp, rsp->pc, &jk);
            continue;
        }
        set_state(rsp, e->target, &e->key);
        j->stats.exitsStatic++;
        if (e->selfLoop)
        {
            // A wait loop: from the second time round in this catch-up with the
            // same registers, every further turn is the same until it ends.
            RspBlock *lb = e->block;
            if (!sys->options.rspNoLoopSkip && j->loopBlock == lb && !memcmp(j->loopR, rsp->r, sizeof(rsp->r)) &&
                rsp->cycleFrac >= (s32)lb->need)
            {
                u64 n = (u64)(rsp->cycleFrac - (s32)lb->need) / (3 * e->clocks);
                if (n)
                {
                    rsp->cycleFrac -= (s32)(3 * n * e->clocks);
                    rsp->clocks += n * e->clocks;
                    rsp->instructions += n * e->insns;
                    rsp->stalls += n * e->stalls;
                    rsp->dualIssues += n * e->dual;
                    rsp->loopSkipped += n * e->insns;
                    j->stats.loopSkipped += n * e->insns;
                }
            }
            j->loopBlock = lb;
            memcpy(j->loopR, rsp->r, sizeof(rsp->r));
            continue;
        }
        {
            // Link the exit to the block it leads to (a flush while compiling
            // it drops every block, this exit's too: copies first).
            u32 *patch = e->patch, target = e->target;
            u64 flushes = j->stats.flushes;
            RspKey tk = e->key;
            RspBlock *t = get_block(sys, target, &tk, 0);
            if (t && patch && flushes == j->stats.flushes) link(j, patch, t);
        }
    }
}

int h64_rsp_jit_init(H64System *sys, void *execMem, u32 size, void (*flushIcache)(void *addr, u32 len))
{
    H64RspJit *j;
    if (!H64_JIT_CAN_RUN || !execMem || size < 262144) return -1;
    j = (H64RspJit *)calloc(1, sizeof(H64RspJit));
    if (!j) return -1;
    j->blocks = (RspBlock *)calloc(MAX_BLOCKS, sizeof(RspBlock));
    j->mid = (RspExit *)calloc(MAX_MID, sizeof(RspExit));
    if (!j->blocks || !j->mid) { free(j->blocks); free(j->mid); free(j); return -1; }
    j->mem = (u8 *)execMem;
    j->memSize = size;
    j->flushIcache = flushIcache;
    j->vnative = 1;
    // VMX code for the vector unit needs 16-byte aligned registers (lvx/stvx).
    j->vmx = !((uintptr_t)sys->rsp.vr & 15) && !((uintptr_t)sys->rsp.acch & 15) && !((uintptr_t)sys->rsp.vcol & 15) &&
             !((uintptr_t)sys->spMem & 15);
    j->selMem = (u8 *)malloc(16 * 16 + 15);
    if (j->selMem)
    {
        static const u8 src[16][8] = {
            { 0, 1, 2, 3, 4, 5, 6, 7 }, { 0, 1, 2, 3, 4, 5, 6, 7 }, { 0, 0, 2, 2, 4, 4, 6, 6 }, { 1, 1, 3, 3, 5, 5, 7, 7 },
            { 0, 0, 0, 0, 4, 4, 4, 4 }, { 1, 1, 1, 1, 5, 5, 5, 5 }, { 2, 2, 2, 2, 6, 6, 6, 6 }, { 3, 3, 3, 3, 7, 7, 7, 7 },
            { 0, 0, 0, 0, 0, 0, 0, 0 }, { 1, 1, 1, 1, 1, 1, 1, 1 }, { 2, 2, 2, 2, 2, 2, 2, 2 }, { 3, 3, 3, 3, 3, 3, 3, 3 },
            { 4, 4, 4, 4, 4, 4, 4, 4 }, { 5, 5, 5, 5, 5, 5, 5, 5 }, { 6, 6, 6, 6, 6, 6, 6, 6 }, { 7, 7, 7, 7, 7, 7, 7, 7 },
        };
        u32 e, n;
        j->sel = (u8 *)(((uintptr_t)j->selMem + 15) & ~(uintptr_t)15);
        for (e = 0; e < 16; e++)
            for (n = 0; n < 8; n++)
            {
                j->sel[16 * e + 2 * n] = (u8)(2 * src[e][n]);
                j->sel[16 * e + 2 * n + 1] = (u8)(2 * src[e][n] + 1);
            }
    }
    else j->vmx = 0;
    if (!j->vmx) H64_INFO("[rspjit] vector unit interpreted (registers not 16-byte aligned or VMX off)");
    emit_runtime(j);
    sys->rspJit = j;
    sys->rsp.imemDirty = 1;
    return 0;
}

void h64_rsp_jit_free(H64System *sys)
{
    H64RspJit *j = sys->rspJit;
    u32 i;
    if (!j) return;
    for (i = 0; i < j->nPools; i++) free(j->pools[i]);
    free(j->blocks);
    free(j->mid);
    free(j->selMem);
    free(j);
    sys->rspJit = 0;
}

const H64RspJitStats *h64_rsp_jit_stats(const H64System *sys) { return sys->rspJit ? &sys->rspJit->stats : 0; }

void h64_rsp_jit_set_check(H64System *sys, int on)
{
    if (sys->rspJit) sys->rspJit->check = on;
}

void h64_rsp_jit_set_vnative(H64System *sys, int on)
{
    if (sys->rspJit) sys->rspJit->vnative = on;
}

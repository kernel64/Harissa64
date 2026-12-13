// Harissa64 V2 - RSP scalar unit, SP registers and SP DMA.
// Ported from ares (ISC licence): ares/n64/rsp/interpreter.cpp,
// interpreter-ipu.cpp, interpreter-scc.cpp, dma.cpp, io.cpp (commit a776c509);
// pipeline timing from rsp.cpp, rsp.hpp and decoder.cpp (commit 652d6537).
#include "h64_rsp.h"

#include <string.h>

#include "../common/h64_endian.h"
#include "../common/h64_log.h"
#include "../hle/h64_hle.h"
#include "../rdp/h64_rdp.h"
#include "../system/h64_system.h"

// SP_STATUS bits
#define ST_HALT     0x0001u
#define ST_BROKE    0x0002u
#define ST_DMABUSY  0x0004u
#define ST_DMAFULL  0x0008u
#define ST_IOFULL   0x0010u
#define ST_SSTEP    0x0020u
#define ST_INTBREAK 0x0040u

// ---- DMEM/IMEM ----
static u8 *dmem(H64System *sys) { return sys->spMem; }
static u8 *imem(H64System *sys) { return sys->spMem + 0x1000; }

static u8 dmem_r8(H64System *sys, u32 a) { return dmem(sys)[a & 0xFFF]; }
static void dmem_w8(H64System *sys, u32 a, u8 v) { dmem(sys)[a & 0xFFF] = v; }
// Unaligned accesses wrap around DMEM byte by byte.
static u32 dmem_r16u(H64System *sys, u32 a) { return (u32)dmem_r8(sys, a) << 8 | dmem_r8(sys, a + 1); }
static u32 dmem_r32u(H64System *sys, u32 a) { return dmem_r16u(sys, a) << 16 | dmem_r16u(sys, a + 2); }
static void dmem_w16u(H64System *sys, u32 a, u32 v) { dmem_w8(sys, a, (u8)(v >> 8)); dmem_w8(sys, a + 1, (u8)v); }
static void dmem_w32u(H64System *sys, u32 a, u32 v) { dmem_w16u(sys, a, v >> 16); dmem_w16u(sys, a + 2, v); }

// ---- Pipeline model (ares rsp.hpp OpInfo/Pipeline, decoder.cpp) ----
#define OPF_LOAD   0x01u
#define OPF_STORE  0x02u
#define OPF_BRANCH 0x04u
#define OPF_VECTOR 0x08u
#define OPF_VNOP   0x10u   // dual issue conflicts with VNOP
#define OPF_BYPASS 0x20u   // the result is forwarded: no stall for its readers
#define OPF_PURE   0x40u   // changes nothing but scalar registers and the pc, and reads nothing that
                           // changes while the rest of the machine waits (wait-loop skipping)

static void rsp_decode(u32 i, H64RspOp *o)
{
    u32 rd = i >> 11 & 31, rt = i >> 16 & 31, rs = i >> 21 & 31, vd = i >> 6 & 31, vs = rd, vt = rt, f = i & 0x3F;
    memset(o, 0, sizeof(*o));
#define RUSE(n)  (o->rUse |= 1u << (n))
#define RDEF(n)  (o->rDef |= 1u << (n))
#define RDEFB(n) (RDEF(n), o->flags |= OPF_BYPASS)
#define VUSE(n)  (o->vUse |= 1u << (n))
#define VDEF(n)  (o->vDef |= 1u << (n))
#define VCREF(n) (o->vcUse |= (u8)(1u << (n)), o->vcDef |= (u8)(1u << (n)))
#define FL(x)    (o->flags |= (x))
    switch (i >> 26)
    {
    case 0x00:   // SPECIAL
        if (f == 0x00 || f == 0x02 || f == 0x03) { RDEFB(rd); RUSE(rt); FL(OPF_PURE); }
        else if (f == 0x04 || f == 0x06 || f == 0x07) { RDEFB(rd); RUSE(rt); RUSE(rs); FL(OPF_PURE); }
        else if (f == 0x08) { RUSE(rs); FL(OPF_BRANCH | OPF_PURE); }
        else if (f == 0x09) { RDEFB(rd); RUSE(rs); FL(OPF_BRANCH | OPF_PURE); }
        else if (f == 0x0D) FL(OPF_BRANCH);
        else if ((f >= 0x20 && f <= 0x27) || f == 0x2A || f == 0x2B) { RDEFB(rd); RUSE(rs); RUSE(rt); FL(OPF_PURE); }
        break;
    case 0x01:   // REGIMM
        if (rt == 0x00 || rt == 0x01) { RUSE(rs); FL(OPF_BRANCH | OPF_PURE); }
        else if (rt == 0x10 || rt == 0x11) { RDEFB(31); RUSE(rs); FL(OPF_BRANCH | OPF_PURE); }
        break;
    case 0x02: FL(OPF_BRANCH | OPF_PURE); break;
    case 0x03: RDEFB(31); FL(OPF_BRANCH | OPF_PURE); break;
    case 0x04: case 0x05: RUSE(rs); RUSE(rt); FL(OPF_BRANCH | OPF_PURE); break;
    case 0x06: case 0x07: RUSE(rs); FL(OPF_BRANCH | OPF_PURE); break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: RDEFB(rt); RUSE(rs); FL(OPF_PURE); break;
    case 0x0F: RDEFB(rt); FL(OPF_PURE); break;
    case 0x10:   // COP0
        // MFC0: the SP and DPC registers hold still while the RSP catches up
        // (DMAs end and the RDP runs at scheduler events or CPU writes),
        // except the semaphore, which a read sets.
        if (rs == 0x00) { RDEF(rt); FL(OPF_LOAD | OPF_STORE); if (rd != 7) FL(OPF_PURE); }
        else if (rs == 0x04) { RUSE(rt); FL(OPF_LOAD | OPF_STORE); }
        break;
    case 0x12:   // COP2
        if (rs < 0x10)
        {
            if (rs == 0x00) { RDEF(rt); VUSE(vs); FL(OPF_LOAD | OPF_STORE); }                               // MFC2
            else if (rs == 0x02) { RDEF(rt); o->vcUse |= (u8)(1u << (rd & 3)); FL(OPF_LOAD | OPF_STORE); }  // CFC2
            else if (rs == 0x04) { RUSE(rt); VDEF(vs); FL(OPF_LOAD | OPF_STORE | OPF_VNOP); }                // MTC2
            else if (rs == 0x06) { RUSE(rt); o->vcDef |= (u8)(1u << (rd & 3)); FL(OPF_LOAD | OPF_STORE); }  // CTC2
            break;
        }
        FL(OPF_VECTOR);
        if (f <= 0x0F)
        {
            VDEF(vd);
            if (f == 0x0B) break;                         // VMACQ
            VUSE(vt);
            if (f != 0x02 && f != 0x0A) VUSE(vs);         // not VRNDP/VRNDN
        }
        else if (f == 0x10 || f == 0x11 || f == 0x13 || f == 0x14 || f == 0x15) { VDEF(vd); VUSE(vs); VUSE(vt); VCREF(0); }
        else if (f == 0x1D) VDEF(vd);                     // VSAR
        else if (f >= 0x20 && f <= 0x27)
        {
            VDEF(vd); VUSE(vs); VUSE(vt); VCREF(0); VCREF(1);
            if (f >= 0x24 && f <= 0x26) VCREF(2);         // VCL, VCH, VCR
        }
        else if (f >= 0x28 && f <= 0x2D) { VDEF(vd); VUSE(vs); VUSE(vt); }
        else if (f >= 0x30 && f <= 0x36) { VDEF(vd); o->vfake |= 1u << vs; VUSE(vt); }
        else if (f == 0x37) { o->vfake |= 1u << vd; FL(OPF_VNOP); }   // VNOP
        break;
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: case 0x27: RDEF(rt); RUSE(rs); FL(OPF_LOAD | OPF_PURE); break;
    case 0x28: case 0x29: case 0x2B: RUSE(rt); RUSE(rs); FL(OPF_STORE); break;
    case 0x32:   // LWC2
        if (rd <= 0x09) { VDEF(vt); RUSE(rs); FL(OPF_LOAD); }
        else if (rd == 0x0B) { o->vDef |= 0xFFu << (vt & ~7u); RUSE(rs); FL(OPF_LOAD | OPF_VNOP); }   // LTV
        break;
    case 0x3A:   // SWC2
        if (rd <= 0x0A) { VUSE(vt); RUSE(rs); FL(OPF_STORE); }
        else if (rd == 0x0B) { o->vUse |= 0xFFu << (vt & ~7u); RUSE(rs); FL(OPF_STORE); }             // STV
        break;
    }
#undef RUSE
#undef RDEF
#undef RDEFB
#undef VUSE
#undef VDEF
#undef VCREF
#undef FL
}

static const H64RspOp *rsp_op(H64System *sys, u32 pc, u32 word)
{
    H64RspDecode *c = &sys->rspDecode;
    u32 k = (pc >> 2) & 1023;
    if (c->word[k] != word)
    {
        c->word[k] = word;
        rsp_decode(word, &c->info[k]);
    }
    return &c->info[k];
}

static int can_dual_issue(const H64RspOp *a, const H64RspOp *b)
{
    return ((a->flags ^ b->flags) & OPF_VECTOR)                  // one scalar and one vector instruction
        && !(a->vDef & (b->vUse | b->vDef))                       // no vector register written by the first
        && !(a->vcDef & (b->vcUse | b->vcDef))                    // nor vector control register
        && !(((a->flags | ~b->flags) & OPF_VNOP) && (a->vDef & b->vfake));
}

struct RspGroup
{
    u32 rRead, rWrite, vRead, vWrite;
    int load, store, branch;
    u32 clocks;   // RCP cycles
};

static void pipe_stall(H64Rsp *rsp, RspGroup *g)
{
    rsp->stage[2] = rsp->stage[1];
    rsp->stage[1] = rsp->stage[0];
    memset(&rsp->stage[0], 0, sizeof(rsp->stage[0]));
    g->clocks++;
    rsp->stalls++;
}

static void pipe_issue(RspGroup *g, const H64RspOp *op)
{
    g->rRead |= op->rUse;
    if (!(op->flags & OPF_BYPASS)) g->rWrite |= op->rDef & ~1u;
    g->vRead |= op->vUse;
    g->vWrite |= op->vDef;
    if (op->flags & OPF_LOAD) g->load = 1;
    if (op->flags & OPF_STORE) g->store = 1;
    if (op->flags & OPF_BRANCH) g->branch = 1;
}

static void pipe_end(H64Rsp *rsp, RspGroup *g)
{
    if (g->rRead & rsp->stage[0].rWrite) { pipe_stall(rsp, g); pipe_stall(rsp, g); }
    else if (g->rRead & rsp->stage[1].rWrite) pipe_stall(rsp, g);
    if (g->vRead & rsp->stage[0].vWrite) { pipe_stall(rsp, g); pipe_stall(rsp, g); pipe_stall(rsp, g); }
    else if (g->vRead & rsp->stage[1].vWrite) { pipe_stall(rsp, g); pipe_stall(rsp, g); }
    else if (g->vRead & rsp->stage[2].vWrite) pipe_stall(rsp, g);
    if (g->store)
        while (rsp->stage[1].load) pipe_stall(rsp, g);
    rsp->singleIssue = g->branch;
    rsp->stage[2] = rsp->stage[1];
    rsp->stage[1] = rsp->stage[0];
    rsp->stage[0].rWrite = g->rWrite;
    rsp->stage[0].vWrite = g->vWrite;
    rsp->stage[0].load = (u32)g->load;
    g->clocks++;
}

// After each instruction (ares instructionBranchEpilogue): the delay slot of
// a taken branch costs a cycle, and a target that is not 8-byte aligned makes
// the next group single-issue.
static void pipe_branch_epilogue(H64Rsp *rsp, RspGroup *g)
{
    int taken = rsp->branchTaken;
    if (rsp->delaySlot)
    {
        pipe_stall(rsp, g);
        if (rsp->delayTarget & 4) rsp->singleIssue = 1;
        rsp->delaySlot = 0;
    }
    if (taken)
    {
        rsp->delaySlot = 1;
        rsp->delayTarget = rsp->nextPc;
    }
    rsp->branchTaken = 0;
}

// ---- Reset ----
void h64_rsp_reset(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    memset(rsp, 0, sizeof(*rsp));
    rsp->status = ST_HALT;
    rsp->nextPc = 4;
    rsp->imemDirty = 1;
    rsp->current.length = 0xFF8;
    rsp->pending.length = 0;
    h64_rsp_vu_init_tables(rsp);
    {
        H64RspOp nop;
        u32 i;
        rsp_decode(0, &nop);
        for (i = 0; i < 1024; i++) { sys->rspDecode.word[i] = 0; sys->rspDecode.info[i] = nop; }
    }
}

// ---- SP DMA (timed: one RCP cycle per 8 bytes, ares) ----
static u64 dma_cycles(const H64SpDma *d)
{
    u32 rcp = (d->length + 8) / 8;
    return (u64)rcp * 3 / 2 + 1;
}

static void dma_start(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    if (rsp->dmaBusy || !rsp->dmaFull) return;
    rsp->current = rsp->pending;
    rsp->dmaBusy = 1;
    rsp->dmaFull = 0;
    h64_sched_set(&sys->sched, H64_EV_SP, sys->cpu.cycles + dma_cycles(&rsp->current));
}

void h64_sp_dma_event(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    H64SpDma *d = &rsp->current;
    u32 i;
    if (!rsp->dmaBusy) return;
    if (d->toRdram) h64_jit_notify_write(sys, d->dramAddr & 0xFFFFF8, d->length + 8);
    else if (d->memAddr & 0x1000) rsp->imemDirty = 1;
    for (i = 0; i <= d->length; i += 8)
    {
        u32 m = (d->memAddr & 0x1000) | (d->memAddr & 0xFF8);
        u32 dram = d->dramAddr & 0xFFFFF8;
        u32 k;
        for (k = 0; k < 8; k++)
        {
            u32 dk = dram + k;
            if (d->toRdram) { if (dk < H64_RDRAM_SIZE) sys->rdram[dk] = sys->spMem[m + k]; }
            else sys->spMem[m + k] = dk < H64_RDRAM_SIZE ? sys->rdram[dk] : 0;
        }
        d->dramAddr = (d->dramAddr + 8) & 0xFFFFF8;
        d->memAddr = (d->memAddr & 0x1000) | ((d->memAddr + 8) & 0xFF8);
    }
    if (d->count)
    {
        d->count--;
        d->dramAddr = (d->dramAddr + d->skip) & 0xFFFFF8;
        h64_sched_set(&sys->sched, H64_EV_SP, sys->cpu.cycles + dma_cycles(d));
    }
    else
    {
        rsp->dmaBusy = 0;
        d->length = 0xFF8;
        dma_start(sys);
    }
}

static void dma_request(H64System *sys, u32 value, int toRdram)
{
    H64Rsp *rsp = &sys->rsp;
    rsp->pending.length = value & 0xFF8;
    rsp->pending.count = (value >> 12) & 0xFF;
    rsp->pending.skip = (value >> 20) & 0xFF8;
    rsp->pending.toRdram = toRdram;
    rsp->dmaFull = 1;
    dma_start(sys);
}

// ---- SP registers ----
static void log_task(H64System *sys)
{
    const u8 *t = sys->spMem + 0xFC0;   // OSTask, as libultra places it in DMEM
    sys->rsp.tasks++;
    if (sys->rsp.tasks <= 16 || (sys->rsp.tasks & 1023) == 0)
        H64_DEBUG("[rsp] start #%u at pc %03X: OSTask type %u, ucode %08X, data %08X size %u", sys->rsp.tasks,
                  sys->rsp.pc, h64_load_be32(t), h64_load_be32(t + 0x10), h64_load_be32(t + 0x30),
                  h64_load_be32(t + 0x34));
}

u32 h64_sp_read(H64System *sys, u32 reg)
{
    H64Rsp *rsp = &sys->rsp;
    switch (reg & 7)
    {
    case 0: return rsp->current.memAddr & 0x1FFF;
    case 1: return rsp->current.dramAddr & 0xFFFFFF;
    case 2: case 3: return rsp->current.length | rsp->current.count << 12 | rsp->current.skip << 20;
    case 4:
        return rsp->status | (rsp->dmaBusy ? ST_DMABUSY : 0) | (rsp->dmaFull ? ST_DMAFULL : 0);
    case 5: return rsp->dmaFull ? 1 : 0;
    case 6: return rsp->dmaBusy ? 1 : 0;
    default:
    {
        u32 v = rsp->semaphore;
        rsp->semaphore = 1;
        return v;
    }
    }
}

void h64_sp_write(H64System *sys, u32 reg, u32 v)
{
    H64Rsp *rsp = &sys->rsp;
    switch (reg & 7)
    {
    case 0: rsp->pending.memAddr = v & 0x1FF8; return;
    case 1: rsp->pending.dramAddr = v & 0xFFFFF8; return;
    case 2: dma_request(sys, v, 0); return;
    case 3: dma_request(sys, v, 1); return;
    case 4:
    {
        u32 s = rsp->status;
        int wasHalted = (s & ST_HALT) != 0, i;
        // Each clear/set pair: setting both bits at once changes nothing.
#define SP_PAIR(clr, set) ((v & (clr)) && !(v & (set)) ? -1 : (v & (set)) && !(v & (clr)) ? 1 : 0)
        if (SP_PAIR(0x0001, 0x0002) < 0) { s &= ~ST_HALT; rsp->imemDirty = 1; }
        if (SP_PAIR(0x0001, 0x0002) > 0) s |= ST_HALT;
        if (v & 0x0004) s &= ~ST_BROKE;
        if (SP_PAIR(0x0008, 0x0010) < 0) h64_mi_clear(sys, MI_INTR_SP);
        if (SP_PAIR(0x0008, 0x0010) > 0) h64_mi_raise(sys, MI_INTR_SP);
        if (SP_PAIR(0x0020, 0x0040) < 0) s &= ~ST_SSTEP;
        if (SP_PAIR(0x0020, 0x0040) > 0) s |= ST_SSTEP;
        if (SP_PAIR(0x0080, 0x0100) < 0) s &= ~ST_INTBREAK;
        if (SP_PAIR(0x0080, 0x0100) > 0) s |= ST_INTBREAK;
        for (i = 0; i < 8; i++)
        {
            int p = SP_PAIR(0x0200u << (2 * i), 0x0400u << (2 * i));
            if (p < 0) s &= ~(0x0080u << i);
            if (p > 0) s |= (0x0080u << i);
        }
#undef SP_PAIR
        rsp->status = s;
        if (rsp->hleWait)
        {
            // A Boss ZSort task waiting for a signal: on with its display list.
            int dp = 0;
            if (h64_hle_resume(sys, &dp))
            {
                rsp->hleWait = 0;
                rsp->hleDpInterrupt = dp;
                h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles + H64_HLE_GFX_CYCLES);
            }
            return;
        }
        if (rsp->hleBusy && rsp->hleExtended && (v & 0x0400))
        {
            // osSpTaskYield during a graphics task lengthened to its real
            // time (gfx timing): the task ends now, so the audio task the
            // game wants to run can (the real microcode would yield).
            rsp->hleExtended = 0;
            h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles);
        }
        if (wasHalted && !(s & ST_HALT))
        {
            u32 busy = 0;
            rsp->cycleFrac = 0;
            rsp->syncedCycles = sys->cpu.cycles;
            log_task(sys);
            if (h64_hle_try_task(sys, &rsp->hleStatus, &busy, &rsp->hleDpInterrupt))
            {
                // The HLE ran the whole task; the RSP looks busy until then.
                rsp->hleBusy = 1;
                rsp->hleTasks++;
                rsp->hleStart = sys->cpu.cycles;
                h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles + busy);
            }
            else
            {
                {
                    // Tasks left to the LLE RSP (h64test --verbose): what to implement in the HLE.
                    const u8 *t = sys->spMem + 0xFC0;
                    u32 lle = sys->rsp.tasks - sys->rsp.hleTasks;
                    if (lle <= 16 || (lle & 1023) == 0)
                        H64_DEBUG("[rsp] LLE task #%u (frame %u): OSTask type %u, ucode %08X, data %08X size %u, data_ptr %08X",
                                  lle, sys->vi.frames, h64_load_be32(t), h64_load_be32(t + 0x10), h64_load_be32(t + 0x18),
                                  h64_load_be32(t + 0x1C), h64_load_be32(t + 0x30));
                }
                if (sys->options.gfxCostLog &&
                    h64_hle_gfx_measure(sys, &rsp->gfxVerts, &rsp->gfxTris, &rsp->gfxCommands))
                {
                    rsp->gfxMeasure = 1;
                    rsp->gfxClocks0 = rsp->clocks;
                }
                if (sys->rspTaskHook) sys->rspTaskHook(sys, 1);
                h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles + H64_RSP_SLICE);
            }
        }
        return;
    }
    case 5: case 6: return;   // read-only
    default: rsp->semaphore = 0; return;
    }
}

u32 h64_sp_pc_read(H64System *sys) { return sys->rsp.pc & 0xFFF; }

void h64_sp_pc_write(H64System *sys, u32 value)
{
    sys->rsp.pc = value & 0xFFC;
    sys->rsp.nextPc = (sys->rsp.pc + 4) & 0xFFF;
}

// ---- Scalar unit ----
#define OP_RS(op) (((op) >> 21) & 31)
#define OP_RT(op) (((op) >> 16) & 31)
#define OP_RD(op) (((op) >> 11) & 31)
#define OP_SA(op) (((op) >> 6) & 31)
#define IMM16(op) ((u32)(s32)(s16)(op))

static void take_branch(H64Rsp *rsp, u32 target) { rsp->nextPc = target & 0xFFF; rsp->branchTaken = 1; }

static void do_break(H64System *sys)
{
    sys->rsp.status |= ST_HALT | ST_BROKE;
    if (sys->rsp.status & ST_INTBREAK)
        h64_mi_raise(sys, MI_INTR_SP);
}

// COP0: SP registers (0..7) and DP registers (8..15).
static u32 cop0_read(H64System *sys, u32 rd)
{
    if (rd & 8) return h64_dp_read(sys, rd & 7);
    return h64_sp_read(sys, rd & 7);
}

static void cop0_write(H64System *sys, u32 rd, u32 v)
{
    if (rd & 8) h64_dp_write(sys, rd & 7, v);
    else h64_sp_write(sys, rd & 7, v);
}

static void execute(H64System *sys, u32 op, u32 pc)
{
    H64Rsp *rsp = &sys->rsp;
    u32 *r = rsp->r;
    u32 rs = r[OP_RS(op)], rt = r[OP_RT(op)];
    int t = OP_RT(op), d = OP_RD(op);
    switch (op >> 26)
    {
    case 0x00:   // SPECIAL
        switch (op & 0x3F)
        {
        case 0x00: r[d] = rt << OP_SA(op); break;                          // SLL
        case 0x02: r[d] = rt >> OP_SA(op); break;                          // SRL
        case 0x03: r[d] = (u32)((s32)rt >> OP_SA(op)); break;              // SRA
        case 0x04: r[d] = rt << (rs & 31); break;                          // SLLV
        case 0x06: r[d] = rt >> (rs & 31); break;                          // SRLV
        case 0x07: r[d] = (u32)((s32)rt >> (rs & 31)); break;              // SRAV
        case 0x08: take_branch(rsp, rs); break;                            // JR
        case 0x09: take_branch(rsp, rs); r[d] = (pc + 8) & 0xFFF; break;   // JALR
        case 0x0D: do_break(sys); break;                                   // BREAK
        case 0x20: case 0x21: r[d] = rs + rt; break;                       // ADD(U)
        case 0x22: case 0x23: r[d] = rs - rt; break;                       // SUB(U)
        case 0x24: r[d] = rs & rt; break;
        case 0x25: r[d] = rs | rt; break;
        case 0x26: r[d] = rs ^ rt; break;
        case 0x27: r[d] = ~(rs | rt); break;
        case 0x2A: r[d] = (s32)rs < (s32)rt ? 1 : 0; break;
        case 0x2B: r[d] = rs < rt ? 1 : 0; break;
        default: r[d] = rs >> (rs & 31); break;   // other encodings behave as SRLV rd, rs, rs (ares)
        }
        break;
    case 0x01:   // REGIMM
        switch (t)
        {
        case 0x00: if ((s32)rs < 0) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); break;    // BLTZ
        case 0x01: if ((s32)rs >= 0) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); break;   // BGEZ
        case 0x10: if ((s32)rs < 0) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); r[31] = (pc + 8) & 0xFFF; break;
        case 0x11: if ((s32)rs >= 0) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); r[31] = (pc + 8) & 0xFFF; break;
        }
        break;
    case 0x02: take_branch(rsp, (op & 0x3FFFFFF) << 2); break;                                  // J
    case 0x03: r[31] = (pc + 8) & 0xFFF; take_branch(rsp, (op & 0x3FFFFFF) << 2); break;       // JAL
    case 0x04: if (rs == rt) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); break;               // BEQ
    case 0x05: if (rs != rt) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); break;               // BNE
    case 0x06: if ((s32)rs <= 0) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); break;           // BLEZ
    case 0x07: if ((s32)rs > 0) take_branch(rsp, pc + 4 + (IMM16(op) << 2)); break;            // BGTZ
    case 0x08: case 0x09: r[t] = rs + IMM16(op); break;                                         // ADDI(U)
    case 0x0A: r[t] = (s32)rs < (s32)IMM16(op) ? 1 : 0; break;                                  // SLTI
    case 0x0B: r[t] = rs < IMM16(op) ? 1 : 0; break;                                            // SLTIU
    case 0x0C: r[t] = rs & (op & 0xFFFF); break;
    case 0x0D: r[t] = rs | (op & 0xFFFF); break;
    case 0x0E: r[t] = rs ^ (op & 0xFFFF); break;
    case 0x0F: r[t] = (op & 0xFFFF) << 16; break;                                               // LUI
    case 0x10:   // COP0
        switch (OP_RS(op))
        {
        case 0x00: { u32 v = cop0_read(sys, d); r[t] = v; break; }   // MFC0
        case 0x04: cop0_write(sys, d, rt); break;                    // MTC0
        }
        break;
    case 0x12: h64_rsp_cop2(sys, op); break;
    case 0x20: r[t] = (u32)(s32)(s8)dmem_r8(sys, rs + IMM16(op)); break;          // LB
    case 0x21: r[t] = (u32)(s32)(s16)dmem_r16u(sys, rs + IMM16(op)); break;       // LH
    case 0x23: case 0x27: r[t] = dmem_r32u(sys, rs + IMM16(op)); break;           // LW, LWU
    case 0x24: r[t] = dmem_r8(sys, rs + IMM16(op)); break;                        // LBU
    case 0x25: r[t] = dmem_r16u(sys, rs + IMM16(op)); break;                      // LHU
    case 0x28: dmem_w8(sys, rs + IMM16(op), (u8)rt); break;                       // SB
    case 0x29: dmem_w16u(sys, rs + IMM16(op), rt); break;                         // SH
    case 0x2B: dmem_w32u(sys, rs + IMM16(op), rt); break;                         // SW
    case 0x32: h64_rsp_lwc2(sys, op); break;
    case 0x3A: h64_rsp_swc2(sys, op); break;
    default: break;   // invalid encodings do nothing
    }
    r[0] = 0;
}

#ifndef _XBOX
// h64test --rsp-prof: called with each instruction the interpreter runs (host builds only).
void (*h64_rsp_prof_hook)(u32 pc, u32 op);
#endif

static void exec_next(H64System *sys, u32 op)
{
    H64Rsp *rsp = &sys->rsp;
    u32 pc = rsp->pc;
    rsp->pc = rsp->nextPc;
    rsp->nextPc = (rsp->nextPc + 4) & 0xFFF;
    execute(sys, op, pc);
    rsp->instructions++;
#ifndef _XBOX
    if (h64_rsp_prof_hook) h64_rsp_prof_hook(pc, op);
#endif
}

void h64_rsp_step(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    exec_next(sys, h64_load_be32(imem(sys) + (rsp->pc & 0xFFC)));
    rsp->branchTaken = 0;
    if (rsp->status & ST_SSTEP)
        rsp->status |= ST_HALT;
}

// One issue group, as ares's RSP::instruction() (interpreter path).
u32 h64_rsp_issue(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    RspGroup g;
    u32 pc0 = rsp->pc & 0xFFC, w0 = h64_load_be32(imem(sys) + pc0);
    const H64RspOp *op0 = rsp_op(sys, pc0, w0);
    memset(&g, 0, sizeof(g));
    pipe_issue(&g, op0);
    rsp->loopImpure |= ~op0->flags & OPF_PURE;
    exec_next(sys, w0);
    if (!rsp->singleIssue && !(op0->flags & OPF_BRANCH) && !(rsp->status & (ST_SSTEP | ST_HALT)))
    {
        u32 pc1 = (pc0 + 4) & 0xFFC, w1 = h64_load_be32(imem(sys) + pc1);
        const H64RspOp *op1 = rsp_op(sys, pc1, w1);
        if (can_dual_issue(op0, op1))
        {
            rsp->dualIssues++;
            pipe_branch_epilogue(rsp, &g);
            pipe_issue(&g, op1);
            rsp->loopImpure |= ~op1->flags & OPF_PURE;
            exec_next(sys, w1);
        }
    }
    pipe_end(rsp, &g);
    pipe_branch_epilogue(rsp, &g);
    if (rsp->status & ST_SSTEP)
        rsp->status |= ST_HALT;
    rsp->clocks += g.clocks;
    return g.clocks;
}

// Wait loops. While the RSP catches up with the CPU (h64_rsp_sync), the rest
// of the machine holds still: SP DMAs end, the RDP runs and the CPU writes
// only at scheduler events or CPU instructions, which come after. A loop
// that changes nothing but scalar registers (OPF_PURE: no store, no vector
// unit, no MTC0, no semaphore read) and reaches its head again in the same
// state during one catch-up (a DMA may end between two: the snapshot is
// dropped at each h64_rsp_advance) repeats until the RSP has caught up:
// libdragon's rspq
// polls SP_STATUS for the end of each DMA (21 % of SSF2T 64's RSP
// instructions). Its remaining whole iterations are counted at once, with
// the same cycles, counters and pipeline state as running them.
static void loop_head(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    if (rsp->loopValid && rsp->loopImpure)
    {
        rsp->loopRejectPc = rsp->loopPc;   // a working loop: stop watching it
        rsp->loopPc = 0xFFFFFFFFu;
        rsp->loopValid = 0;
        return;
    }
    if (rsp->loopValid && rsp->loopSingleIssue == rsp->singleIssue && rsp->loopDelayTarget == rsp->delayTarget &&
        !memcmp(rsp->loopR, rsp->r, sizeof(rsp->r)) && !memcmp(rsp->loopStage, rsp->stage, sizeof(rsp->stage)))
    {
        u64 c = rsp->clocks - rsp->loopClocks;
        if (c && rsp->cycleFrac >= 3)
        {
            u64 k = (u64)(rsp->cycleFrac - 3) / (3 * c);
            if (k)
            {
                u64 n = k * (rsp->instructions - rsp->loopInsns);
                rsp->stalls += k * (rsp->stalls - rsp->loopStalls);
                rsp->dualIssues += k * (rsp->dualIssues - rsp->loopDual);
                rsp->instructions += n;
                rsp->clocks += k * c;
                rsp->cycleFrac -= (s32)(3 * k * c);
                rsp->loopSkipped += n;
            }
        }
    }
    rsp->loopValid = 1;
    rsp->loopImpure = 0;
    memcpy(rsp->loopR, rsp->r, sizeof(rsp->r));
    memcpy(rsp->loopStage, rsp->stage, sizeof(rsp->stage));
    rsp->loopSingleIssue = rsp->singleIssue;
    rsp->loopDelayTarget = rsp->delayTarget;
    rsp->loopClocks = rsp->clocks;
    rsp->loopInsns = rsp->instructions;
    rsp->loopStalls = rsp->stalls;
    rsp->loopDual = rsp->dualIssues;
}

// The RSP has just halted (break or SP_STATUS): end of task bookkeeping.
static void on_halt(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    rsp->cycleFrac = 0;
    if (rsp->gfxMeasure)
    {
        rsp->gfxMeasure = 0;
        H64_INFO("[gfxcost] rcp %llu verts %u tris %u commands %u", (unsigned long long)(rsp->clocks - rsp->gfxClocks0),
                 rsp->gfxVerts, rsp->gfxTris, rsp->gfxCommands);
    }
    if (sys->options.hleAudioCheck) h64_hle_check_end(sys);
    if (sys->rspTaskHook) sys->rspTaskHook(sys, 0);
}

int h64_rsp_interp_group(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    u32 pc0 = rsp->pc & 0xFFC;
    if (pc0 == rsp->loopPc && !rsp->delaySlot)
        loop_head(sys);
    rsp->cycleFrac -= 3 * (s32)h64_rsp_issue(sys);
    // A taken branch back: its target may be a wait loop's head.
    if (rsp->delaySlot && rsp->delayTarget <= pc0 && rsp->delayTarget != rsp->loopPc &&
        rsp->delayTarget != rsp->loopRejectPc && !sys->options.rspNoLoopSkip)
    {
        rsp->loopPc = rsp->delayTarget;
        rsp->loopValid = 0;
    }
    if (rsp->status & ST_HALT)
    {
        on_halt(sys);
        return 1;
    }
    return 0;
}

void h64_rsp_advance(H64System *sys, u32 cpuCycles)
{
    H64Rsp *rsp = &sys->rsp;
    if ((rsp->status & ST_HALT) || rsp->hleBusy) return;
    // 2 RCP cycles per 3 CPU cycles; a group of n RCP cycles costs 3n.
    rsp->cycleFrac += (s32)(cpuCycles * 2);
    rsp->loopValid = 0;   // the machine may have changed since the last catch-up
    if (sys->rspJit && !sys->options.rspNoJit)
    {
        h64_rsp_jit_advance(sys);
        return;
    }
    while (rsp->cycleFrac >= 3)
        if (h64_rsp_interp_group(sys)) return;
}

// ---- Recompiler support (h64_rsp_jit.cpp) ----
void h64_rsp_decode_op(u32 word, H64RspOp *op) { rsp_decode(word, op); }

void h64_rsp_exec_op(H64System *sys, u32 op, u32 pc) { execute(sys, op, pc); }

// The timing of one issue group as h64_rsp_issue gives it, without running
// anything: the same pipeline functions on a scratch H64Rsp. `taken`: the
// group's branch (if any) is taken, to `target`. No SP_STATUS single step or
// halt (the recompiler leaves the instructions that could set them to the
// interpreter).
u32 h64_rsp_sim_group(H64RspSim *s, u32 w0, u32 w1, int taken, u32 target, u32 *issued, u32 *stalls, u32 *dual)
{
    static H64Rsp sim;
    H64Rsp *rsp = &sim;
    RspGroup g;
    H64RspOp o0, o1;
    u64 st0;
    memcpy(rsp->stage, s->stage, sizeof(rsp->stage));
    rsp->singleIssue = s->singleIssue;
    rsp->delaySlot = s->delaySlot;
    rsp->delayTarget = s->delayTarget;
    rsp->stalls = 0;
    st0 = 0;
    rsp_decode(w0, &o0);
    memset(&g, 0, sizeof(g));
    pipe_issue(&g, &o0);
    rsp->branchTaken = (o0.flags & OPF_BRANCH) && taken;
    if (rsp->branchTaken) rsp->nextPc = target & 0xFFF;
    *issued = 1;
    *dual = 0;
    if (!rsp->singleIssue && !(o0.flags & OPF_BRANCH))
    {
        rsp_decode(w1, &o1);
        if (can_dual_issue(&o0, &o1))
        {
            *dual = 1;
            pipe_branch_epilogue(rsp, &g);
            pipe_issue(&g, &o1);
            rsp->branchTaken = (o1.flags & OPF_BRANCH) && taken;
            if (rsp->branchTaken) rsp->nextPc = target & 0xFFF;
            *issued = 2;
        }
    }
    pipe_end(rsp, &g);
    pipe_branch_epilogue(rsp, &g);
    memcpy(s->stage, rsp->stage, sizeof(rsp->stage));
    s->singleIssue = rsp->singleIssue;
    s->delaySlot = rsp->delaySlot;
    s->delayTarget = rsp->delayTarget;
    *stalls = (u32)(rsp->stalls - st0);
    return g.clocks;
}

void h64_rsp_sync(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    u64 now = sys->cpu.cycles, delta;
    if (rsp->inSync || now <= rsp->syncedCycles) return;
    delta = now - rsp->syncedCycles;
    rsp->syncedCycles = now;
    if (rsp->status & ST_HALT) return;
    rsp->syncs++;
    rsp->inSync = 1;
    {
        u64 t0 = h64_prof_now(sys);
        while (delta && !(rsp->status & ST_HALT))
        {
            u32 c = delta > 0x10000000u ? 0x10000000u : (u32)delta;
            h64_rsp_advance(sys, c);
            delta -= c;
        }
        sys->prof[H64_PROF_RSP_LLE] += h64_prof_now(sys) - t0;
    }
    rsp->inSync = 0;
}

void h64_rsp_slice_event(H64System *sys)
{
    H64Rsp *rsp = &sys->rsp;
    if (rsp->hleBusy && rsp->hleWait)
        return;   // ends when the CPU's signal lets the task finish (h64_sp_write)
    if (rsp->hleBusy)
    {
        int ran, fullSync, kind;
        u32 bits = 0;
        kind = h64_hle_async_finish(sys, &ran, &fullSync, &bits);
        if (kind)
        {
            if (!ran)
            {
                // The graphics HLE fell back (G_LOAD_UCODE to an unknown
                // microcode): the LLE RSP runs the task from now.
                rsp->hleBusy = 0;
                rsp->syncedCycles = sys->cpu.cycles;
                rsp->cycleFrac = 0;
                h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles + H64_RSP_SLICE);
                return;
            }
            rsp->hleDpInterrupt = fullSync;
            if (kind == 2) rsp->hleStatus = bits;
            if (kind == 1)
            {
                // A graphics task on the worker: it ends once the real
                // microcode would have (h64_gfx_cost), not before.
                u64 end = rsp->hleStart + h64_hle_gfx_cost(sys);
                if (end > sys->cpu.cycles)
                {
                    h64_sched_set(&sys->sched, H64_EV_RSP, end);
                    rsp->hleExtended = 1;
                    return;
                }
            }
        }
        {
            // A streamed display list still waiting for the CPU: look again later.
            u32 busy = 0;
            int dp = 0;
            if (h64_hle_stream_poll(sys, &busy, &dp))
            {
                h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles + busy);
                return;
            }
            if (dp) rsp->hleDpInterrupt = 1;
        }
        // End of an HLE task: halt with the bits the microcode would set.
        rsp->hleBusy = 0;
        rsp->hleExtended = 0;
        rsp->status |= rsp->hleStatus | ST_HALT;
        if ((rsp->hleStatus & ST_BROKE) && (rsp->status & ST_INTBREAK))
            h64_mi_raise(sys, MI_INTR_SP);
        if (rsp->hleDpInterrupt)
        {
            rsp->hleDpInterrupt = 0;
            h64_rdp_hle_full_sync(sys);
        }
        return;
    }
    h64_rsp_sync(sys);
    if (!(sys->rsp.status & ST_HALT))
        h64_sched_set(&sys->sched, H64_EV_RSP, sys->cpu.cycles + H64_RSP_SLICE);
}

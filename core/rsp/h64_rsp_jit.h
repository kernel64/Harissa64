// Harissa64 V2 - RSP recompiler (scalar unit to PowerPC).
//
// Blocks of RSP code become PowerPC code; the vector unit, COP0 reads and
// unaligned DMEM accesses call the interpreter for one instruction, and
// MTC0, BREAK and anything else that may halt or single-step the RSP is left
// to the interpreter (h64_rsp_interp_group). The results are the
// interpreter's: the timing model's cost of every issue group (stalls, dual
// issue, delay slots) is worked out when compiling, from the pipeline state
// the block starts with, which is part of the block's key. A block runs only
// when the cycles left in the current catch-up cover all of it.
#ifndef H64_RSP_JIT_H
#define H64_RSP_JIT_H

#include "../common/h64_types.h"

struct H64System;

struct H64RspJitStats
{
    u64 entries;        // runs of generated code started by the dispatcher
    u64 compiles;       // blocks compiled
    u64 interpGroups;   // issue groups run by the interpreter (budget, mid-block, unsupported)
    u64 flushes;        // code memory or pool table full
    u64 pools;          // IMEM contents seen (pools created)
    u64 links;          // exits patched into direct branches
    u64 loopSkipped;    // instructions of wait loops counted at once
    u64 helpers[4];     // interpreter calls from generated code: vector unit, COP0 reads, unaligned DMEM, other
    u64 interpWhy[4];   // groups interpreted: no budget left, inside a block, no block possible, mid-branch/odd pc
    u64 exitsJr, exitsStatic, exitsBudget;   // returns to the dispatcher by kind
    u64 cop0Ops[2][32]; // COP0 helper calls: [0] MFC0, [1] MTC0, by register
    u64 codeTicks;      // h64_prof_now time inside generated code (helpers included)
    u64 vecOps[3][32 * 2];   // vector helper calls by opcode: [0] COP2 function, [1] LWC2 / [2] SWC2 by type (rd field)
};

// Takes executable memory (and its icache flush) from the platform; returns 0 or -1.
int h64_rsp_jit_init(H64System *sys, void *execMem, u32 size, void (*flushIcache)(void *addr, u32 len));
void h64_rsp_jit_free(H64System *sys);
const H64RspJitStats *h64_rsp_jit_stats(const H64System *sys);
// Debugging: every block entered alone and checked against the interpreter (slow).
void h64_rsp_jit_set_check(H64System *sys, int on);
// 0: the multiplies, element loads/stores and moves of the vector unit are interpreted too (A/B checks).
void h64_rsp_jit_set_vnative(H64System *sys, int on);

#endif

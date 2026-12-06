# Critical Review of `codegen_new` (December 6, 2026)

**Date**: 2026-12-06  
**Commit**: `5eebbc858` (`master`)  
**Scope**: All files under `src/codegen_new/` (~49,009 LOC across 45+ `.c`/`.h` source and header files), plus direct integration boundaries in [`386_dynarec.c`](file:///home/marm/src/86Box/src/cpu/386_dynarec.c), [`codegen_timing_common.h`](file:///home/marm/src/86Box/src/cpu/codegen_timing_common.h), [`mem.c`](file:///home/marm/src/86Box/src/mem/mem.c), and [`qt_ipc_server.cpp`](file:///home/marm/src/86Box/src/qt/qt_ipc_server.cpp).

---

## Executive Summary

Over the past two months, `codegen_new` has evolved from a 3-register basic-block JIT into a persistent x86-64 dynamic recompiler with 9 allocatable GPRs (`EBX, EAX, EDX, R13, R15, R8, R9, R10, R11`), 15 XMM registers, canonical 32-bit IR sub-register lowering, a 2 MiB bump-slab code allocator, direct block chaining, a 16-entry epoch-validated Shadow RSB + 2-slot indirect inline cache, inlined soft-TLB memory fast paths with per-site live-mask cold slowpath spilling, event-driven cycle quanta, and comprehensive profiling/verification tooling. On **Linux x86-64**, this currently passes a 13m47s `BOX86_VERIFY_ALL=1` lockstep verification soak, the full DOS benchmark suite, and Windows 98 SE desktop boot (~32.1s).

However, a holistic adversarial audit across all subsystems reveals **severe latent correctness bugs on x86-64/shared code**, **multiple Win64 ABI violations**, **non-functional/broken ARM64 and LoongArch64 backends**, and **structural debt** that explains why many regressions are caught late.

### Summary Severity Matrix

| Domain | Critical | High | Medium | Low | Primary Risk Theme |
| :--- | :---: | :---: | :---: | :---: | :--- |
| **Core Engine & Allocator** | 1 | 4 | 1 | 1 | Slab reclaim deadlock under pressure; `codegen_reset()` dirty-list leak; x86-hardcoded chaining |
| **IR & Register Allocator** | 3 | 4 | 5 | 3 | `IREG_temp4`/`TOP_diff` stack collision; `reg_version[512]` OOB; broken transitive DCE (`reg_dead_list`); faulting-barrier flag elimination |
| **x86-64 Backend** | 5 | 5 | 6 | 2 | `dest == src_b` ALU aliasing clobbers; illegal `PSRAQ`; broken `offset < (1ULL << 32)` & `ABS` encodings; Win64 ABI/shadow-space collisions |
| **Frontend Opcodes** | 5 | 12 | 8 | 2 | `ropC0`/`ropC1` `imm==0` PC off-by-one; `ropFFREE` `TAG_EMPTY` bug; `ropSHLD_16_cl` diamond CFG; segment limit/NULL-check bypasses; missing CPU feature gates |
| **ARM64 & LoongArch64 Parity** | 8 | 8 | 4 | 3 | **Both backends crash immediately in BIOS POST** (`UOP_EXIT_BLOCK_RET`, `UOP_IMUL_IMM`, `UOP_STORE_P_IMM`); Win/macOS ARM64 fail to compile; AAPCS64 `D8`–`D15` corruption |
| **Telemetry, Dump & Timing** | 1 | 4 | 3 | 1 | Async-signal-unsafe hang handler; Qt IPC cross-thread UAF; `MOV SS` + `MAX_INSTRUCTION_COUNT` stack overflow; 16-bit timing regmask bug |

---

## 1. Critical Findings

### 1A. x86-64 & Shared Core

#### [C-1] `dest_reg == src_reg_b` Register-Aliasing Clobber in x86-64 `SUB`, `OR`, `AND`, `XOR`, `CMOV` (Live Data Corruption)
- **Locations**: [`codegen_backend_x86-64_uops.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c) (`codegen_AND` L311–326, `codegen_OR` L2114–2129, `codegen_SUB` L3426–3439, `codegen_XOR` L3502–3517, `codegen_CMOV` L3583–3612); [`codegen_reg.c:796-806`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L796-L806).
- **Root Cause**: `codegen_reg_alloc_write_reg()` reuses the host register holding the prior version of `dest_reg_a`. Whenever an IR uOp has `dest == src_b && dest != src_a`, `dest_reg == src_reg_b` at emit time. Emitting:
  ```c
  if (dest_reg != src_reg_a)
      host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
  host_x86_SUB32_REG_REG(block, dest_reg, src_reg_b);
  ```
  overwrites `src_reg_b` with `src_reg_a` before `src_reg_b` is read: `SUB` yields `0`, `OR`/`AND` yield `src_reg_a`, and `XOR` yields `0`. In `codegen_CMOV`, if `dest_reg == src_new` (or `dest_reg == cond_reg`), moving `src_old` into `dest_reg` destroys `src_new`/`cond_reg` before `TEST`/`CMOV`/`MOVQ` (and the FP path's `if (dest_reg != src_new)` then skips the conditional move completely). By contrast, `codegen_IMUL` explicitly handles `dest_reg == src_reg_b`.
- **Verified Live Triggers**:
  1. **16-bit `IDIV`** ([`codegen_ops_misc.c:311`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L311)): `uop_SUB(ir, IREG_temp3, IREG_temp2, IREG_temp3);` — `DX` remainder is **always `0`**.
  2. **16-bit `SHRD r/m16, r16, CL`** ([`codegen_ops_shift.c:1534,1545`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L1534-L1545)): `uop_OR(ir, IREG_temp1, IREG_flags_op1, IREG_temp1);` — `src_reg << 16` is wiped out, shifting in zeros.
- **Fix**: Guard `dest_reg == src_reg_b` (and `dest_reg == cond_reg` in `CMOV`) using scratch `REG_ECX`, or swap operands for commutative `AND`/`OR`/`XOR`.

#### [C-2] Stack-Slot Collisions: `IREG_temp4` Overwrites `IREG_TOP_diff_stack_offset` (All 3 Backends) & `IREG_temp1d` Overwrites `$s0` (LoongArch64)
- **Locations**: [`codegen_reg.h:245`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.h#L245), [`codegen_reg.c:195-204`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L195-L204), [`codegen_backend_x86-64.c:1245`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64.c#L1245), [`codegen_backend_arm64.c:368`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64.c#L368), [`codegen_backend_loongarch64.c:436`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64.c#L436), [`codegen_backend_loongarch64.h:31`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64.h#L31).
- **Evidence**:
  - `IREG_TOP_diff_stack_offset` is `#define`d as `32`, while `[IREG_temp4]` in `ireg_data[]` is also assigned stack offset `(void *) 32`. `codegen_ir_lower_subregs()` heavily emits `IREG_temp4` (`codegen_ir.c:709, 711, 783, 825, 952, 1041, 1054`). Any register-pressure spill or direct `codegen_reg_write_imm()` into `IREG_temp4` inside a `!CODEBLOCK_STATIC_TOP` FPU block overwrites `TOP_diff`, corrupting all subsequent `ST[]`/`MM[]`/`tag[]` accesses in that block.
  - On **LoongArch64**, `[IREG_temp1d]` sits at `(void *) 56` (bytes `56..63`), overlapping `LOONG64_STACKOFF_INT(REG_S0) == 56`, corrupting callee-saved `$s0` on spill.
- **Fix**: Relocate `IREG_TOP_diff_stack_offset` to an unused aligned slot (e.g. `64`, bumping frame sizes as needed) and widen LoongArch64's temp area below `REG_S0`, guarded by `_Static_assert`s.

#### [C-3] Slab Reclaim Predicate Bug Crashes With `fatal("Out of executable codegen slabs!")`
- **Locations**: [`codegen_allocator.c:189-199,202-264`](file:///home/marm/src/86Box/src/codegen_new/codegen_allocator.c#L189-L264).
- **Evidence**:
  ```c
  static bool
  slab_holds_block(uint16_t slab_idx, mem_block_t *parent, int code_block)
  {
      if (!parent)
          return false;

      for (mem_block_t *c = parent; c; c = c->next ? &mem_blocks[c->next - 1] : NULL) {
          if (c->slab_idx == slab_idx || c->code_block == (uint32_t) code_block)
              return true;
      }
      return false;
  }
  ```
  When `codegen_allocator_allocate()` is invoked with a non-NULL `parent` (any block exceeding `CODEGEN_RESERVE_MIN` and rotating slabs when all slabs are occupied), `parent->code_block == (uint32_t) code_block` is **always true**. `slab_holds_block()` therefore returns `true` for *every* slab `0..CODEGEN_SLAB_NR-1` in `reclaim_cold_slab()`, rejecting every candidate victim and immediately calling `fatal("Out of executable codegen slabs!\n")` at line 263.
- **Fix**: Check only `if (c->slab_idx == slab_idx) return true;` inside `slab_holds_block()` (the loop already protects every slab holding an existing chunk of the current block).

#### [C-4] Out-of-Bounds BSS Write on `reg_version[512][128]` (and `UOP_NR_MAX` Crash) From Subreg Lowering + Unrolling
- **Locations**: [`codegen_reg.h:342-345,437-447`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.h#L437-L447), [`codegen_ir.c:634-1119,1145-1171`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L1145-L1171), [`codegen_ops_helpers.c:38-82`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_helpers.c#L38-L82).
- **Evidence**: `codegen_reg_write()` increments `reg_last_version[reg]`, calls `CPU_BLOCK_END()` if `> REG_VERSION_MAX (250)`, and unconditionally indexes `reg_version[ireg.version][reg]` with **no bounds check** against `REG_VERSION_SLOTS (512)`. `CPU_BLOCK_END()` only stops frontend decoding — it has no effect during `codegen_ir_lower_subregs()` or post-lowering loop unrolling (`codegen_ir.c:1145` then `1163`). Because `codegen_can_unroll_full()` computes `max_unroll` (up to `10`) using **pre-lowering** `ir->wr_pos` and `max_version_refcount` (before `IREG_temp4..6` exist and before 3x–8x subreg uOp expansion), unrolling a narrow-op loop (or decoding 50 dense 8-bit ops like `ROL`) can push `reg_last_version[IREG_temp4]` past `511`, corrupting adjacent BSS globals, or exceed `UOP_NR_MAX (4096)` in `uop_alloc_unroll()` (`fatal`).
- **Fix**: Add bounds clamping/abort in `codegen_reg_write()` + `uop_alloc()`, and compute `max_unroll` against post-lowering IR size and version counts.

#### [C-5] `ropC0` / `ropC1_w` / `ropC1_l`: Off-by-One PC When `(imm & 0x1f) == 0`
- **Locations**: [`codegen_ops_shift.c:921-929`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L921-L929) (`ropC0`), [`L960-968`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L960-L968) (`ropC1_w`), [`L998-1006`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L998-L1006) (`ropC1_l`).
- **Evidence**: `shift_common_*` returns `op_pc + 1`, so the `if (imm)` branch returns `shift_common_*(...) + 1` (`op_pc + 2`, past ModR/M + `imm8`). When `(imm & 0x1f) == 0` (e.g., `SHL r/m, 0` or `SHL r/m, 32`), all three fall through to `return op_pc + 1;`, causing the JIT to decode and execute the `imm8` byte as the next x86 instruction.
- **Fix**: Return `op_pc + 2` (and emit `uop_NOP` / keep `new_pc = op_pc + 2`).

#### [C-6] `ropFFREE`: Passes `TAG_EMPTY` (`0 == IREG_EAX`) to `uop_MOV` Instead of `uop_MOV_IMM`
- **Locations**: [`codegen_ops_fpu_misc.c:96-104`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_misc.c#L96-L104); `src/cpu/x87.h:43` (`#define TAG_EMPTY 0`).
- **Evidence**: `uop_MOV(ir, IREG_tag(dest_reg), TAG_EMPTY);` treats `0` as `IREG_EAX` instead of an immediate, copying `EAX` into `cpu_state.tag[(TOP + i) & 7]` instead of clearing the tag to `TAG_EMPTY` (compare `ropFFREEP` at L813 and `ropFSTP` at L146 which correctly use `uop_MOV_IMM`).
- **Fix**: Replace `uop_MOV` with `uop_MOV_IMM`.

#### [C-7] `host_x86_PSRAQ_XREG_IMM` Emits an Illegal Opcode (`66 0F 73 /4 ib` -> Host `SIGILL`)
- **Locations**: [`codegen_backend_x86-64_ops_sse.c:572-575`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops_sse.c#L572-L575), [`codegen_backend_x86-64_uops.c:2782-2795`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L2782-L2795), [`codegen_ops_mmx_shift.c:84-85`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_mmx_shift.c#L84-L85).
- **Evidence**: SSE2 has no 64-bit packed arithmetic right shift (`PSRAQ` only arrived in AVX-512F). Encoding `66 0F 73 /4 ib` is an undefined opcode (`#UD`). A guest executing `0F 73 /4 ib` (which must raise guest `#UD`) compiles this encoding and kills the **host 86Box process with `SIGILL`**.
- **Fix**: Remove `PSRAQ` lowering from `ropPSxxQ_imm` (`0F 73 /4` must fall back to `#UD`).

#### [C-8] Mid-Instruction Slab-Switch Splitting in `emit_sse_pfx_2op_imm` & `host_x86_CMPPS_XREG_XREG`
- **Locations**: [`codegen_backend_x86-64_ops_sse.c:44-49,167-172`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops_sse.c#L44-L49).
- **Evidence**: Both call `emit_sse_pfx_2op(...)` (reserves `5`, writes up to `5` bytes when `dst_reg >= 8 || src_reg >= 8`), then call `codegen_alloc_bytes(block, 1)` before writing `imm8`. At the exact slab boundary, `codegen_alloc_bytes(block, 1)` switches slabs and emits `0xE9 rel32` **between ModR/M and `imm8`**, corrupting the instruction stream.
- **Fix**: Perform a single upfront `codegen_alloc_bytes(block, 6)` (or `5` for `CMPPS`).

#### [C-9] Broken `offset < (1ULL << 32)` Range Check & Broken `else` Encodings Across 12 x86-64 `ABS` Emitters
- **Locations**:
  - [`codegen_backend_x86-64_ops.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c): `host_x86_MOV{8,16,32}_ABS_IMM` (L722, 745, 768), `MOV{8,16,32,64}_ABS_REG` (L793, 805–807, 821, 828–831, 843, 855–857, 868), `MOV{8,16,32,64}_REG_ABS` (L952, 976, 1001, 1022).
  - [`codegen_backend_x86-64_ops_sse.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops_sse.c): `emit_sse_abs_xreg` (L81), `host_x86_LDMXCSR` (L258–266).
- **Evidence**:
  1. `int64_t offset < (1ULL << 32)` promotes `offset` to `uint64_t`: negative deltas (`< -128`) wrap to `~0ULL` and fail into `else` (triggering `fatal()` on 64-bit PIE/ASLR addresses in `MOV*_ABS_*`, `MOV64_REG_ABS`, `LDMXCSR`), while `[+2 GiB, +4 GiB)` passes and emits signed `disp32`, accessing **4 GiB below `p`** (live reachable via `codegen_MOV_REG_PTR` + `mmap`'d RAM).
  2. `MOV8_ABS_REG` (L805–807) and `MOV32_ABS_REG` (L855–857) emit ModR/M `0x05` (`[RIP + disp32]`) instead of `0x04, 0x25` (`[disp32]`).
  3. `MOV16_ABS_REG` (L828–831) emits **0 bytes** silently in the `else` branch when `p < 4 GiB`.
  4. `emit_sse_abs_xreg` and `host_x86_LDMXCSR` truncate the 64-bit pointer delta into `int offset` before checking range.
- **Fix**: Replace all checks with `offset >= INT32_MIN && offset <= INT32_MAX` (using `int64_t`), fix `0x04, 0x25` SIB encoding or use `[RDI]`/`[RSI]` scratch pointers for out-of-range globals.

#### [C-10] Win64 ABI Violations & Stack-Frame Collisions
- **Locations**: [`codegen_backend_x86-64_uops.c:377-442,949-991,1150-1165,1225-1246,4320`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L1150-L1165), [`codegen_backend_x86-64_ops.c:43-46`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c#L43-L46), [`codegen_reg.c:195-198`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L195-L198).
- **Evidence**:
  1. **`UOP_LOAD_FUNC_ARG_1` clobbers live dirty `REG_EDX` before barrier flush**: `REG_EDX` is an allocatable host GPR, and `UOP_LOAD_FUNC_ARG_0/1` lack `UOP_TYPE_BARRIER`. On Win64, `codegen_LOAD_FUNC_ARG1` emits `MOV EDX, src_reg`, overwriting whatever dirty guest register is cached in `EDX`; the following `CALL_FUNC` barrier (`codegen_reg_flush_invalidate()`) then writes `arg1` into that guest register in `cpu_state` (e.g., `codegen_ops_fpu_misc.c:766–769`, `codegen_ops_misc.c:520–523`). The same flush can also call `codegen_direct_write_st_double()`, clobbering Win64 arg0 `ECX` (`uops.c:4320`). (Symmetrically on SysV, `MOVZX_REG_ABS_*` in `ops.c:1485..1523` uses `RDI` and can clobber SysV arg0 if `LOAD_FUNC_ARG_1` reloads a byte/word past `cpu_state + 255`.)
  2. **Win64 32-byte shadow space `[RSP+0..31]` collides with `IREG_temp0..3` (`[RSP+16..31]`)**: `CALL_FUNC*`/`LOAD_SEG`/`FP_ENTER`/`MMX_ENTER` do not allocate a fresh 32-byte shadow frame; C callees may legally overwrite `[RSP+0..31]`, clobbering `IREG_temp2` across `loadcs` in `ropIRET_16`/`ropIRETD_32` (`codegen_ops_jump.c:417–420, 448–451`).
  3. **Far `call()` clobbers Win64 arg3 (`R9`)**: `call()` (`ops.c:43–46`) emits `MOV R9, func; CALL R9` when >2 GiB from `.text`, destroying arg3 loaded by `UOP_LOAD_FUNC_ARG_3_IMM`.
- **Fix**: Place Win64 `IREG_temp*` at `[RSP+32+]` (adjusting `CODEGEN_WIN64_FRAME`), flush registers *before* `LOAD_FUNC_ARG_*` (or treat arg setup + call as an atomic barrier sequence), use `R11` in far `call()`, and avoid `RDI` in `MOVZX_REG_ABS_*` (or use `[RBP+disp32]`).

#### [C-11] Soundness Hole in Dead Lazy-Flag Pruning Across Faulting Memory `ORDER_BARRIER`s
- **Locations**: [`codegen_ir_defs.h:527-535`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir_defs.h#L527-L535), [`codegen_ir.c:199-219`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L199-L219), [`386_dynarec.c:1898-1902`](file:///home/marm/src/86Box/src/cpu/386_dynarec.c#L1898-L1902).
- **Evidence**:
  1. `codegen_ir_optimize_liveness()` skips setting `flags_barrier_live = FLAGS_ALL_LIVE` and `cf_live = 1` across `uop_is_mem_access()` (`codegen_ir.c:200–205`), and `uop_mark_barrier_dirty_regs()` clears `IREG_flags_op/res/op1/op2` for memory accesses (`codegen_ir_defs.h:528–535`). If a flag-producing instruction (`add eax, ebx` or `inc eax` with `UOP_REBUILD_C`) precedes a faulting `UOP_MEM_*` (`#PF`/`#GP`/`#SS`) followed by a flag-overwriting instruction (`xor eax, eax`), the lazy flags (and `REBUILD_C`) are eliminated. On fault, `x86_doabrt()` -> `flags_rebuild()` pushes **stale or torn `EFLAGS`** onto the exception stack (observable by Win98 SEH, DPMI, VMM, or debuggers).
  2. Compounding bug at [`codegen_ir.c:218`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L218): `continue;` skips `liveness_mark_src_reg()` for memory accesses on x86-64, so a memory store directly reading `IREG_flags` (`PUSHF`, `codegen_ops_stack.c:473, 498`) does not mark `IREG_flags` live in backward liveness.
- **Fix**: Never skip `liveness_mark_src_reg()` for `uop_is_mem_access()`, and either preserve flag state across potentially-faulting memory accesses or restrict cross-memory flag pruning to known-safe contexts (or materialize flags in cold fault stubs).

#### [C-12] `ropSHLD_16_cl`: Diamond CFG Across `REG_VOLATILE` `IREG_temp0` Drops `(CL & 31) > 16` Results
- **Locations**: [`codegen_ops_shift.c:1402-1445`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L1402-L1445); [`codegen_reg.c:195,417-427`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L417-L427).
- **Evidence**: `ropSHLD_16_cl` branches around `IREG_temp0` `v1` (`> 16` path) and `v2` (`<= 16` path), then reads `IREG_temp0_W` (`v2` only) after the join. Under linear register versioning, `v1` gets `refcount == 0` and—because `IREG_temp0` is `REG_VOLATILE`—DSE / `codegen_reg_writeback()` discards `v1` completely. When `(CL & 31) > 16`, `SHLD r/m16, r16, CL` outputs stale garbage.
- **Fix**: Eliminate the intra-block diamond (compute `SHLD_16_cl` branchlessly via 32-bit shift + `UOP_CMOV`, or flush via a non-volatile temporary / `UOP_TYPE_BARRIER` — though branchless is strictly cleaner and faster).

#### [C-13] Segment Protection Gaps (`CHECK_SEG_LIMITS`, `seg->checked`, `codegen_check_seg_write`)
- **Locations**: [`codegen_ops_helpers.h:181-198`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_helpers.h#L181-L198), [`codegen.c:92-126`](file:///home/marm/src/86Box/src/codegen_new/codegen.c#L92-L126), [`codegen_ops_stack.c:228-284`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L228-L284), [`codegen_ops_mov.c:448-504`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_mov.c#L448-L504), [`codegen_ops_misc.c:712-778`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L712-L778).
- **Evidence**:
  1. `CHECK_SEG_LIMITS` short-circuits `if (seg->limit_low == 0 && seg->limit_high == 0xffffffff) return;` even though `ES`/`FS`/`GS`/`CS` limits are **not keyed** in `block->status`—and even for `DS`/`SS`, mid-block segment reloads do not update compile-time `seg->limit_low/high`, so subsequent instructions still elide limit checks after `codegen_flat_ds/ss` is cleared!
  2. When `end_offset != 0`, `addr_reg + end_offset` wraps in 32-bit arithmetic (`0xffffffff + 3 == 2`), bypassing `limit_high`.
  3. Mid-block `POP seg`, `MOV seg`, and `LDS/LES/LFS/LGS` fail to reset `rseg->checked = 0`, skipping NULL-selector `#GP(0)` checks for the rest of the block.
  4. `codegen_check_seg_write()` (`codegen.c:110–126`) never checks writable segment access permissions and explicitly returns early for `seg == &cpu_state.seg_cs` (allowing writes to `CS:` in protected mode).

#### [C-14] Frontend Decode/Atomicity & Signal-Handler Critical Bugs
1. **`ropPFRSQIT1`** ([`codegen_ops_3dnow.c:355-362`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_3dnow.c#L355-L362)): Never parses ModR/M memory operands (SIB/disp), returning `op_pc + 2` and executing displacement/`0xA7` bytes as instructions.
2. **`ropFF_16` / `ropFF_32` (`CALL SP` / `CALL ESP`)** ([`codegen_ops_misc.c:502-508,623-629`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L502-L508)): Calls `SUB_SP(ir, 4)` *before* `uop_MOV(ir, IREG_pc, src_reg)`, jumping to `ESP - 4` (`SP - 2`) instead of pre-decrement `ESP`/`SP`.
3. **Missing CPU feature gates for MMX, 3DNow!, 3DNow!+, `EMMS`, `FEMMS`, `PREFETCH`** ([`codegen.c:433,693-697`](file:///home/marm/src/86Box/src/codegen_new/codegen.c#L433), [`codegen_ops.c:87-242`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops.c#L87-L242), [`codegen_ops_misc.c:880-912`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L880-L912)): 386, 486, and non-MMX Pentium CPUs silently execute MMX/3DNow! opcodes instead of raising `#UD`.
4. **Async-signal-unsafe hang handler** ([`codegen_dump.c:295-296,1223-1335`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L1223-L1335)): `codegen_hang_sig_handler` calls `fprintf`, `fflush`, `fwrite`, `free`, `fclose`, and `fopen` directly inside a `SIGINT`/`SIGTERM` signal handler, risking deadlock or heap corruption.

---

### 1B. ARM64 & LoongArch64 Boot-Breaking & Compile-Breaking Parity

Cross-checking syntax (`aarch64-linux-gnu-gcc -fsyntax-only` and `clang --target=loongarch64-linux-gnu -mlsx -fsyntax-only`) and auditing all 184 `UOP_*` entries in `codegen_ir_defs.h`:
- **Linux ARM64 / LoongArch64** compile without syntax errors today, **but both crash immediately during BIOS POST at runtime** due to `CB-1`..`CB-7`.
- **Windows ARM64 (`_M_ARM64` / MSVC) and macOS ARM64** fail to compile/link (`CB-8`).

#### UOP Table Completeness Gap (`codegen_ir_defs.h` vs `uop_handlers[UOP_MAX]`)

| UOP (`code`) | x86-64 | ARM64 | LoongArch64 | Frontend Guarded? | Runtime Consequence |
| :--- | :---: | :---: | :---: | :---: | :--- |
| `UOP_IMUL_IMM` (`0x3d`) | OK | **MISSING (`NULL`)** | **MISSING (`fatal`)** | **NO** (`0x69`/`0x6B`) | Crash on any non-const `IMUL r, r/m, imm` |
| `UOP_STORE_P_IMM` (`0x12`) | OK | Broken (`fatal` on external ptr) | **MISSING (`fatal`)** | **NO** (`codegen_block.c:1430`) | Crash on `MOV SS` / `POP SS` |
| `UOP_STORE_P_IMM_8` (`0x13`) | OK | Broken (range check) | **MISSING (`fatal`)** | Unused currently | Latent crash |
| `UOP_EXIT_BLOCK_RET` (`0x1b`) | OK | **BROKEN** (aliased to `EXIT_BLOCK`) | **BROKEN** (aliased to `EXIT_BLOCK`) | **NO** (`RET` / `CALL r/m` / `JMP r/m`) | Overwrites `cpu_state.pc = 0xFFFFFFFF` |
| `UOP_PSRLW..PSLLQ` (`0xcf`–`0xd6`, 8 uOps) | OK | OK | **MISSING (`fatal`)** | **NO** (`codegen_ops.c:107-139`) | Crash on MMX reg/mem shift on LA64 |
| `UOP_PFADD..PFRSQRT` (`0xba`–`0xc5`, 12 uOps) | `#if` off | OK | **MISSING (`fatal`)** | **NO** (`codegen_ops.c:219-240`) | Crash on 3DNow! on LA64 |
| `UOP_RDTSC` / `UOP_RSB_PUSH` | OK | Missing | Missing | YES (`#if amd64`) | Parity fallback / none |
| `UOP_FP_ENTER` / `UOP_MMX_ENTER` | OK | Dead (macro -> C call) | Missing (macro -> C call) | YES | Slower C callout on every FP/MMX block |

- **[CB-1] `UOP_EXIT_BLOCK_RET` Clobbers `cpu_state.pc` With `0xFFFFFFFF` (ARM64 & LoongArch64):** [`codegen_ir_defs.h:1052-1059`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir_defs.h#L1052-L1059), [`codegen_backend_arm64_uops.c:835-842,2996-2998`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L835-L842), [`codegen_backend_loongarch64_uops.c:295-302,2130`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L295-L302). Both backends map `UOP_EXIT_BLOCK_RET` to `codegen_EXIT_BLOCK`, which unconditionally stores `uop->pc` (`0xFFFFFFFF`) into `cpu_state.pc`. Needs a `codegen_EXIT_BLOCK_RET` handler that jumps directly to `codegen_exit_rout` without overwriting `cpu_state.pc`.
- **[CB-2] Missing `UOP_IMUL_IMM` Handler (ARM64 & LoongArch64):** [`codegen_ops_arith.c:2396,2420,2453,2477`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_arith.c#L2396), [`codegen_backend_arm64_uops.c:2978-3530`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L2978), [`codegen_backend_loongarch64_uops.c:2116-2300`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L2116).
- **[CB-3] `UOP_STORE_P_IMM` Fails on `&cpu_end_block_after_ins` (`MOV SS` / `POP SS`):** [`codegen_block.c:1430`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c#L1430), [`codegen_backend_arm64_uops.c:2768-2778`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L2768-L2778), [`codegen_backend_loongarch64_uops.c:2116-2300`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L2116). ARM64 requires `&cpu_end_block_after_ins` within `[&cpu_state, &cpu_state + 16380]`; LoongArch64 lacks the handler entirely. (Moving `cpu_end_block_after_ins` inside `cpu_state_t` or emitting full 64-bit address fallback fixes both.)
- **[CB-4] LoongArch64 Missing 20 Registered MMX Shift & 3DNow! Handlers:** [`codegen_ops.c:107-139,219-240`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops.c#L107-L139).
- **[CB-5] LoongArch64 `codegen_SETCC` Inverted/Unnormalized for `COND_E` / `COND_NE`:** [`codegen_backend_loongarch64_uops.c:338-345,2032-2039`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L2032-L2039). Missing `SLTUI dest, res, 1` (`COND_E`) and `SLTU dest, REG_ZERO, res` (`COND_NE`), inverting/corrupting `SETcc`, `CMOVcc`, and `FCMOVcc`.
- **[CB-6] LoongArch64 Dynamic-TOP `ST(i)`/`MM(i)` Missing `<< 3` Scaling:** [`codegen_backend_loongarch64_ops.c:1195-1213,1288-1306`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_ops.c#L1195-L1213). Adds unscaled `0..7` bytes to `&ST[0]`/`&MM[0]` instead of `0..56` bytes (`ALSL_D(..., 3)`).
- **[CB-7] ARM64 AAPCS64 ABI Violation (`D8`–`D15` Not Saved/Restored):** [`codegen_backend_arm64.c:65-74,323-384`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64.c#L65-L74) allocates `V8`–`V15` in `codegen_host_fp_reg_list` without preserving `D8`–`D15` in prologue/epilogue/`codegen_exit_rout`.
- **[CB-8] Windows ARM64 (`_M_ARM64` / MSVC) & macOS ARM64 Compile/Link Failures:** [`codegen_allocator.c:430-448`](file:///home/marm/src/86Box/src/codegen_new/codegen_allocator.c#L430-L448) (`__clear_cache`), [`codegen_block.c:624-626`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c#L624-L626) (`__builtin___clear_cache`), [`codegen_backend_arm64.c:336-337`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64.c#L336-L337) (GCC inline `asm`), [`codegen_dump.h:196-201`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.h#L196-L201), `src/cpu/cpu.h:398`, and POSIX-only includes/functions in [`codegen_dump.c:4,183,237,816,1217`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L183).

---

## 2. High-Severity Findings

### Core Engine, Dispatch & Allocator
1. **Dead Duplicate `rsb_fill_cold` Stub in `codegen_backend_init()`** ([`codegen_backend_x86-64.c:969-983`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64.c#L969-L983) vs [`L1095-1109`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64.c#L1095-L1109)): `rsb_fill_cold` is patched twice; the first copy (`L969–983`) is dead unreachable code sitting immediately before `dispatch_miss` (`L1092`), wasting icache and stretching `JZ_short` margin.
2. **`codegen_reset()` Corrupts Dirty List & Stubs Bookkeeping** ([`codegen_block.c:317-353`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c#L317-L353)): Zeroes `block->phys`/`phys_2` *before* `delete_block()` (leaving `mem_flush_write_page` targeting page 0 and broken `remove_from_block_list` invariants), forgets to reset `block_dirty_list_head`/`block_dirty_list_tail`/`dirty_list_size`, and `memset(codeblock, 0, ...)` wipes `codeblock[0].head_mem_block` (breaking `slab_detach_chunk`'s Slab 0 stub-shrink check).
3. **`codegen_route_exit_to_dispatch()` Hardcodes x86 Bytes & Permanently Mutates Unlinked Stubs** ([`codegen_block.c:773-781`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c#L773-L781)): Writes `patch_at = unlinked_target + 7; patch_at[0] = 0xe9;` outside `pthread_jit_write_protect_np`, and never restores the original `MOV last_block_nr` when `codegen_unpatch_all_links()` or `codegen_link_set_policy(0, ...)` is called.
4. **`codegen_check_flush()` Eviction-List Bug on `BYTE_MASK`-Only Pages** ([`codegen_block.c:1088-1100`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c#L1088-L1100)): Sets `remove_from_evict_list = 0` inside the `byte_code_present_mask` loop even when all `BYTE_MASK` code was cleaned, leaving `BYTE_MASK` pages pinned on `purgable_page_list_head` indefinitely.

### IR & Register Allocator
5. **`codegen_reg_process_dead_list()` Pop-After-Push Bug Breaks Transitive DCE** ([`codegen_reg.c:1109-1146`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L1109-L1146)): Inside `while (reg_dead_list)`, `add_to_dead_list()` pushes newly-dead source registers onto the head of `reg_dead_list`, and then `reg_dead_list = regv->next;` overwrites `reg_dead_list` back to the old tail—dropping every cascaded dead producer past depth 1. It also fails to guard against already-dead entries (`!(regv->flags & REG_FLAGS_DEAD)`), double-counting `uops_reg_dead_killed`, and clears `uop->type = UOP_INVALID` without preserving `UOP_TYPE_JUMP_DEST`.
6. **Permanent Registers After `IREG_temp0` (`IREG_fpu_op..IREG_sf_exc`) Ignored by `REG_FLAGS_REQUIRED` Logic** ([`codegen_reg.h:141-152,427`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.h#L141-L152), [`codegen_reg.c:186-190,211`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L211)): Uses `< IREG_temp0` instead of `!ireg_data[reg].is_volatile`. Under `cpu_dyn_accurate_fpu_env` (`codegen.c:718–725, 833–841`), earlier writes to `IREG_fpu_op/CS/cs/pc` are killed as dead and final writes are skipped on non-x86-64 backends.
7. **`duplicate_uop()` Drops `is_a16` on x86-64 During Loop Unrolling** ([`codegen_ir.c:69-71`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L69-L71)): `#if`-gated away on x86-64, breaking 16-bit `(addr + offset) & 0xffff` wrapping in `codegen_MEM_LOAD_REG` (`uops.c:1612–1616`) on unrolled iterations `1..N-1`.
8. **`codegen_reg_rename()` Silently Drops `UOP_MOV` Involving `IREG_cycles`** ([`codegen_ir.c:1257-1263`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L1257-L1263), [`codegen_reg.c:846-851`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L846-L851)): `codegen_ir_compile()` routes single-use `UOP_MOV` into `codegen_reg_rename()`, which returns immediately if either operand is `IREG_cycles` under `CODEGEN_BACKEND_PINS_CYCLES`.

### x86-64 Backend
9. **Missing `codegen_alloc_bytes()` Before `JZ_short` in `codegen_CMOV` FP Path** ([`codegen_backend_x86-64_uops.c:3606-3611`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L3606-L3611)): A slab switch between `JZ_short` and `MOVQ_XREG_XREG` truncates a multi-MB jump delta into `uint8_t`.
10. **1-Byte `codegen_alloc_bytes()` Under-Reservations for `REG_R12`** ([`codegen_backend_x86-64_ops.c:338,349,362,373,391,401,2088,2099`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c#L338)): `CMP32_BASE_OFFSET_IMM`, `CMP8_BASE_OFFSET_IMM`, and `TEST16_BASE_OFFSET_IMM` omit 1 byte when `base_reg == REG_R12` (which needs both REX and SIB `0x24`).
11. **Missing `REG_R14` (`_cycles`) Sync Around C Callouts** ([`codegen_backend_x86-64_uops.c:962,982,1241`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L962), [`codegen_backend_x86-64.c:589-598`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64.c#L589-L598)): `codegen_FP_ENTER`, `codegen_MMX_ENTER`, `codegen_LOAD_SEG`, and `codegen_gpf_rout` do not sync `REG_R14` around `loadseg()` / `x86_int(7)` / `x86gpf()`, losing cycles deducted by exception/descriptor paths (Gotcha #6).
12. **Missing REX `0x40` for 8-Bit `SPL`/`BPL`/`SIL`/`DIL` (`reg` in `4..7`)** ([`codegen_backend_x86-64_ops.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c)): ~30 8-bit emitters check `(reg & 8)` instead of `(reg >= 4)`, silently encoding `AH`–`BH` if `RSI`/`RDI` scratch regs are passed.
13. **Missing SIB `0x24` for `(src_reg & 7) == 4` in `host_x86_LEA_REG_IMM`** ([`codegen_backend_x86-64_ops.c:667-678`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c#L667-L678)): Passing `RSP` or `R12` emits invalid encoding without SIB; delegating to `emit_base_offset_op(block, 0, 0x8d, ...)` fixes both SIB and `disp8` compaction.

### Frontend Opcodes
14. **Residual `new_pc == 0` / `-1` Sentinel Collisions** ([`codegen.c:726-728`](file:///home/marm/src/86Box/src/codegen_new/codegen.c#L726-L728), [`codegen_ops_branch.c:366,410,448,486`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_branch.c#L366)): `ropJCXZ`/`ropLOOP`/`ropLOOPE`/`ropLOOPNE` (and sequential ops) return raw `0` on `0xffff -> 0x0000` wrap (causing `fatal()` in debug / double execution in release) and skip `IREG_pc` updates on `0xffffffff`.
15. **`cpu_dyn_accurate_fpu_env && is_fpu` Emits uOps Before Fallback Check** ([`codegen.c:718-725,771-775`](file:///home/marm/src/86Box/src/codegen_new/codegen.c#L718-L725)): If an FPU rop returns `0` (e.g., `ropFRNDINT` without SSE4.1, `ropFSIN`/`FCOS` on unsupported CPU, `ropFADD` non-nearest RC on ARM64), 4–5 uOps are already emitted, hitting `fatal()` in debug and corrupting `fpu_op`/`fpu_pc` in release.
16. **`ropPSxx{W,D,Q}_imm` Emit `uop_MMX_ENTER` Before `default: return 0;` & Ignore `mod != 3`** ([`codegen_ops_mmx_shift.c:20-96`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_mmx_shift.c#L20-L96)): Triggers debug `fatal()` on invalid `/reg` and fails to `#UD` on memory encodings (`mod != 3`).
17. **`rop0F00` (`VERR`/`VERW`), `rop0F01` (`SMSW`), `ropLAR_LSL_common` Fault & Bounds Bugs** ([`codegen_ops_misc.c:1553-1609,1716-1758`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L1553-L1609), [`codegen_ops_jit_wrappers.h:154-607`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_jit_wrappers.h#L154-L607)): Missing/late `IREG_oldpc`, missing real/V86 `#UD` gate on `VERR`/`VERW`, unchecked `cpu_state.abrt` after GDT/LDT reads, OOB `readmemw` in `jit_verr`/`jit_verw` when `valid == 0`, and `< limit` instead of `((sel & ~7) | 7) <= limit`.
18. **`ropLEAVE_16` / `ropLEAVE_32` Stack-Size Mismatch** ([`codegen_ops_stack.c:352-382`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L352-L382)): Corrupts upper/lower 16 bits of `ESP` when `op32 != stack32`.
19. **`ropPUSHF` / `ropPUSHFD` / `ropPOPF` / `ropPOPFD` V86 `IOPL` & Block-End Bugs** ([`codegen_ops_stack.c:461-551`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L461-L551)): Unkeyed compile-time `(eflags & VM_FLAG) && (IOPL < 3)` check, plus `POPF`/`POPFD` omit `CPU_BLOCK_END()` (delaying `TF`/`IF`).
20. **Unchecked Illegal ModR/M `/reg` Fields** in `ropINCDEC` (`0xFE`, [`codegen_ops_arith.c:2329-2370`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_arith.c#L2329-L2370), also misses `codegen_flags_changed = 1`), `ropPOP_W/L` (`0x8F`, [`codegen_ops_stack.c:137-199`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L137-L199)), and `ropMOV_b/w/l_imm` (`0xC6`/`0xC7`, [`codegen_ops_mov.c:290-357`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_mov.c#L290-L357)).
21. **`ropJMP_far_32` Wrong `old_pc`** ([`codegen_ops_jump.c:94`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_jump.c#L94)): Passes `op_pc + 4` instead of `op_pc + 6` to `loadcsjmp` (corrupting saved TSS `EIP` on task-gate jumps).
22. **`MOV SS` / `POP SS` Shadow Stale `stack32`** ([`codegen_ops_stack.c:250,278`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L250), [`codegen_ops_mov.c:498`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_mov.c#L498), [`codegen.c:764`](file:///home/marm/src/86Box/src/codegen_new/codegen.c#L764)): If `SS.B` flips between 16-bit and 32-bit stack, the next instruction in the 1-instruction shadow compiles with the old `stack32`.
23. **`ropXLAT` Missing `codegen_check_seg_read`** ([`codegen_ops_mov.c:737-749`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_mov.c#L737-L749)): Bypasses NULL-selector `#GP(0)` check.
24. **`jit_fpu_write_env` Uses Protected-Mode Layout in V86 Mode** ([`codegen_ops_fpu_misc.c:575`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_misc.c#L575)): Switch on `(cr0 & 1) | (op_32 & 0x100)` omits `!(cpu_state.eflags & VM_FLAG)`.
25. **Fault-Atomicity Violations Across Multi-Access Instructions**: `ropBT_common` (`BTS`/`BTR`/`BTC`, [`codegen_ops_misc.c:1074-1146`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L1074-L1146)), `ropCMPXCHG_common` (`L1384–1429`, also skips write-cycle `#PF` on unequal compare), `ropSHLD/SHRD_*_cl` ([`codegen_ops_shift.c:1425..1593`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L1425)), `ropPOPA_16/32` ([`codegen_ops_stack.c:430-455`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L430-L455)), `ropFF` far `JMP` ([`codegen_ops_misc.c:535,656`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L535)), `jit_frstor_body` ([`codegen_ops_fpu_misc.c:643-652`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_misc.c#L643)), and `jit_fbld_body` ([`codegen_ops_fpu_loadstore.c:91-97`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_loadstore.c#L91)).

### ARM64, LoongArch64, Telemetry & Dump Tooling
26. **ARM64 & LoongArch64 `codegen_CMOV` Aliasing Clobbers + Unresolved `REVIEW3` Bugs** ([`codegen_backend_arm64_uops.c:2950-2976`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L2950-L2976), [`codegen_backend_loongarch64_uops.c:2083-2114`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L2083-L2114)): Both FP paths (and LA64 int path) overwrite `src_new` (or `cond_reg`) when `dest_reg == src_new && dest_reg != src_old`; LA64 also tests 64-bit `cond_reg` against `0` without 32-bit masking; `REVIEW3` C-1 (LA64 1-byte `*skip` instruction corruption) and C-2 (ARM64/LA64 16-bit `CMOVcc` upper-word clobber) remain open (Tasks #18, #19).
27. **ARM64 Far-Branch Skip Miscalculation in `host_arm64_BEQ` / `CBNZ`** ([`codegen_backend_arm64_ops.c:699-720,738-757`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_ops.c#L699-L720)): Skips `12` bytes over `MOVX_IMM` + `BR` (up to `20` bytes), jumping into the middle of the load sequence; `CBNZ` also reserves `12` bytes instead of `24`.
28. **ARM64 `CBNZ X0` on 32-Bit `int` Returns** ([`codegen_backend_arm64_ops.c:53-54`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_ops.c#L53-L54), [`codegen_backend_arm64_uops.c:228,922`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L228)): `CALL_INSTRUCTION_FUNC` and `LOAD_SEG` test 64-bit `X0` when AAPCS64 leaves bits `[63:32]` of `int` returns unspecified.
29. **LoongArch64 `codegen_direct_write_{8,16,32}_imm` Clobbers `REG_TEMP2` on Out-of-`si12` Offsets** ([`codegen_backend_loongarch64_ops.c:637-648,1332-1355`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_ops.c#L637-L648)): Stores the computed host address instead of `imm_data`.
30. **LoongArch64 `codegen_MOVZX` (`MOVD mm, r32`) Leaks Sign-Extended Upper 32 Bits** ([`codegen_backend_loongarch64_uops.c:1003-1005`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L1003-L1005)): `movgr2fr.d` copies bits `[63:32]` (sign-extended by `.w` ops) into the MMX register without `UBFX_D(..., 0, 32)`.
31. **LoongArch64 `is_a16` `MEM_LOAD_REG` OOB `readlookup2` SIGSEGV & `MEM_STORE_REG` Base Wipe** ([`codegen_backend_loongarch64_uops.c:807-820,870-884`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L807-L820)): `MEM_LOAD_REG` omits 32-bit zero-extension before `>> 12` in `build_load_routine`; `MEM_STORE_REG` masks `16` bits *after* adding `seg_reg`.
32. **ARM64 `codegen_FTST` Generates `NaN` When `V0` Holds `±Inf`/`NaN`** ([`codegen_backend_arm64_uops.c:663-666`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L663-L666)): Uses `FSUB_D(V0, V0, V0)` instead of `FMOV_D_ZERO` (`fmov d0, xzr`).
33. **LoongArch64 `codegen_FRNDINT` Saturates `|x| >= 2^63`/`±Inf` & Loses `-0.0`/`NaN`** ([`codegen_backend_loongarch64_uops.c:1547-1574`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_uops.c#L1547-L1574)).
34. **Cross-Thread Races & Use-After-Free in `codegen_dump.c` via Qt IPC** ([`qt_ipc_server.cpp:660,735,763,817`](file:///home/marm/src/86Box/src/qt/qt_ipc_server.cpp#L660), [`codegen_dump.c:671-807,1104-1209`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L671-L807)): `codegen_dump_stop()` frees buffers and closes `dump_fp` on the Qt thread while the CPU thread is actively writing; `codegen_dump_start()` sets `dump_active = 1` before writing the BDUMP header; `codegen_dump_close()` never resets `rt_series_len` (corrupting/dropping samples on a second IPC capture).
35. **`MAX_INSTRUCTION_COUNT` (50) + `MOV SS` Shadow Buffer Overflow** ([`codegen.c:622,766,859`](file:///home/marm/src/86Box/src/codegen_new/codegen.c#L622), [`codegen_dump.c:997-1013`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L997-L1013)): If the 50th instruction is `MOV SS`/`POP SS`, the 51st writes past `codegen_instructions[50]` and `resolved_lens[50]`.
36. **BDUMP v2 Stream Desynchronization (`> 32` Chunks) & Uninitialized Byte on `insn_count == 0`** ([`codegen_dump.c:909-917,1014-1018,1121-1142`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L909-L917)).
37. **`codegen_trigger_check_block` Calls Side-Effecting `readmembl()` in Block Execution Prologue** ([`codegen_dump.c:875-880`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L875-L880)): Reading up to 32 bytes past block end can trigger guest `#PF`, deduct `_cycles`, or touch MMIO registers.

---

## 3. Medium & Low Findings

### Medium
1. **Peephole `uint8_t const_version` Truncation & Signed-Multiply UB** ([`codegen_ir.c:296,436`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L296)): `const_version` drops bits `>= 256` after lowering/unrolling; line 436 multiplies as `int32_t` (C UB on overflow).
2. **`codegen_ir_lower_subregs()` Edge-Case Bugs** ([`codegen_ir.c:716-742,900-981`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L716-L742)): Uses `IREG_temp3` (which is live in frontend helpers) at L742 & L981; `UOP_MOVSX`/`MOVZX` ignores `d_width` for non-GPR sub-registers; `UOP_CMP_JO_DEST`/`JNO_DEST` and unordered `UOP_SETCC` conditions bypass subreg lowering; `is_subreg_int()` skips `IREG_tag_B(r)`.
3. **`codegen_reg.c` Version & Bounds Bugs** ([`codegen_reg.c:621-631,749-778,865-869`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L749-L778)): `codegen_reg_alloc_read_reg()` stops at the first `regs[c].version <= ir_reg.version` instead of preferring an exact version match (leaking `ir_reg`'s refcount); `codegen_reg_rename()` miss check is `#ifndef RELEASE_BUILD` (OOB write in release); `alloc_dest_reg()` doesn't check `prev_version == regs[c].version`.
4. **`UOP_LOOP_JMP` Lacks Barrier Semantics** ([`codegen_ir_defs.h:193`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir_defs.h#L193), [`codegen_ir.c:220-226,308-314`](file:///home/marm/src/86Box/src/codegen_new/codegen_ir.c#L220-L226)): No flush, `dirty_ir_regs`, `const_valid`, `zext_width`, or `oldpc_live` barrier on `UOP_LOOP_JMP` (only masked today by preceding `CMP_*_DEST`); `UOP_LOOP_LABEL` check at `L220` is dead.
5. **`host_reg_set_t.locked` `uint16_t` Overflow Boundary** ([`codegen_reg.c:36,597,678,768`](file:///home/marm/src/86Box/src/codegen_new/codegen_reg.c#L36)): `CODEGEN_HOST_FP_REGS` is already `15`; expanding any host pool to `>= 16` silently wraps `1 << c` in `uint16_t`.
6. **`host_x86_CMP64_REG_IMM` Truncates `uint64_t` via `is_imm8(uint32_t)`** ([`codegen_backend_x86-64_ops.c:324-331`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c#L324-L331)).
7. **Off-by-One `offset < 127` in `emit_sse_base_offset` & `host_x86_LDMXCSR`** ([`codegen_backend_x86-64_ops_sse.c:112,260`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops_sse.c#L112)): `offset == 127` hits `fatal()`.
8. **`codegen_STORE_PTR_IMM[_8]` Debug `fatal()` on 64-Bit Pointers & Missing/No-Op Handlers** ([`codegen_backend_x86-64_uops.c:1167-1181,3405-3423,3665-4201`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L3405-L3423)): Always `fatal()`s under `RECOMPILER_DEBUG` on 64-bit PIE/ASLR; `UOP_STORE_P_IMM_16` missing from `uop_handlers[]`; `LOAD_FUNC_ARG2/3` silent no-op in release.
9. **Inconsistent x87 RC & 3DNow! `PFRSQRT` Sign** ([`codegen_backend_x86-64_uops.c:746,848,883,906,925,2592`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L848)): Only `codegen_FADD` switches MXCSR for non-nearest RC (`FSUB`/`FMUL`/`FDIV`/`FSQRT`/`MEM_STORE_SINGLE` ignore it); `PFRSQRT` omits `abs(src)`.
10. **Unchecked 32-Bit Branch Displacements Bypassing `patch_disp32`** ([`codegen_backend_x86-64_ops.c:467,474`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_ops.c#L467), [`uops.c:565,586,964,984,2098,4413`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L4413)).
11. **Silent 0-Byte Drops in Release & Debug `fatal()` Format-String UB** ([`codegen_backend_x86-64_uops.c:719,741,758,2446,2587,2609,2649`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c#L719)): Wrong arg counts in 7 `fatal()` calls; release builds silently drop 0 bytes on mismatched uOp sizes.
12. **16-Bit `!stack32` Wraparound Bugs** in `RETF`/`IRET`/`PUSHA`/`POPA` ([`codegen_ops_jump.c:296-444`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_jump.c#L296), [`codegen_ops_stack.c:390-454`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L390)).
13. **`codegen_flags_changed` Drift**: `NOT` falsely sets `codegen_flags_changed = 1` ([`codegen_ops_misc.c:130,242,362`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L130)); `ropSHLD/SHRD_*_imm` omit `codegen_flags_changed = 1` and skip memory faults when `imm == 0` ([`codegen_ops_shift.c:1154-1372`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_shift.c#L1154)).
14. **Unsigned `offset < 0` Dead Unroll Check in `ropJMP_r8/16/32`** ([`codegen_ops_jump.c:23-62`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_jump.c#L23)).
15. **Double `codegen_mark_code_present()` in `OR/TEST/XOR_EAX_imm`** ([`codegen_ops_logic.c:270,478,601`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_logic.c#L270)) defeats `CODEBLOCK_NO_IMMEDIATES`.
16. **x87 Accuracy Gaps**: `ropWAIT` ignores unmasked pending ES exceptions (`npxs & ~npxc`); `jit_fxam_body` fails on `-0.0`/`-NaN`; `ropFPREM1` uses round-to-zero `jit_fprem` and `int64_t` overflow UB; `jit_fbstp_body` ignores RC and `abrt`; `ropF_arith_mem` RC fallback only covers `FADD`/`FIADD`; `ropFCLEX` masks `0xff00` instead of `0x7f00` ([`codegen_ops_fpu_misc.c:79,329,445,779,886`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_misc.c#L79), [`codegen_ops_fpu_loadstore.c:131`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_loadstore.c#L131), [`codegen_ops_fpu_arith.c:384`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_fpu_arith.c#L384)).
17. **`codegen_ops_string.c` Edge Cases** ([`L267,281,373,418`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_string.c#L418)): Unaligned pointer-cast UB in `do_rep_stos_bulk`; real/V86 `addr32` bypasses 64 KB limits; direct TLB path bypasses `dr[7]` watchpoints.
18. **`ropRDTSC` Unkeyed `CR4.TSD` & `ropSTI` Missing Interrupt-Shadow Block End** ([`codegen_ops_misc.c:919-967`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_misc.c#L919)); **`ropPUSHFD` 386 `AC` Bit Mismatch** ([`codegen_ops_stack.c:496`](file:///home/marm/src/86Box/src/codegen_new/codegen_ops_stack.c#L496)).
19. **`codegen_timing_common.h` Bugs** ([`codegen_timing_common.h:79-80,132-167`](file:///home/marm/src/86Box/src/cpu/codegen_timing_common.h#L132-L167)): 16-bit `get_addr_regmask()` uses raw register indices (`REG_BX | REG_SI = 7`) instead of `(1 << reg)` bitmasks; `base == 5` skips SIB index register; `REGMASK_SHIFTPACK` and `REGMASK_MULTIPLY` collide on `(1 << 9)`.
20. **`codegen_dump.c` `rt_speed_max` Negative Wrap & Telemetry Perturbation** ([`codegen_dump.c:270,1143,1579`](file:///home/marm/src/86Box/src/codegen_new/codegen_dump.c#L1579)): Per-block `fflush(dump_fp)` and auto-enabled hang detector perturb `BOX86_DUMP_BLOCKS`; negative `speed_percent` resets `rt_speed_max` to `0`.
21. **ARM64 & LoongArch64 Medium Hazards**: ARM64 `codegen_SETCC` maps `P`/`NP` to `VS`/`VC` ([`arm64_uops.c:2926`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L2926)); `x87_op` external global range `fatal()` ([`arm64_uops.c:777`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L777)); `host_*_branch_set_offset` reads `opcode[-1]` OOB ([`arm64_ops.c:633`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_ops.c#L633), [`loongarch64_ops.c:1070`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_ops.c#L1070)); `ADD_LSHIFT`/`MOV_PTR` skip `HOST_REG_GET()` ([`arm64_uops.c:68,1207`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_arm64_uops.c#L68)); LA64 `host_loong64_LDR_W_IMM` emits sign-extending `LDPTR.W` instead of zero-extending ([`loongarch64_ops.c:671`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_loongarch64_ops.c#L671)).
22. **Fragile `page_mask2` `+0x400` Assumption** ([`codegen_block.c:1581`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c#L1581), [`386_dynarec.c:1440`](file:///home/marm/src/86Box/src/cpu/386_dynarec.c#L1440)): Relies on every compiled block's instructions spanning `< 1024` bytes (no `assert` enforces `codegen_endpc - block->pc <= 0x400`).

### Low
- **Widespread omission of `CHECK_SEG_LIMITS`** across most integer/stack/FPU/MMX memory handlers (~15 callers total, and `CHECK_SEG_LIMITS` raises `#GP(0)` even for `SS`).
- **Dead / bitrotted definitions**: `#ifdef USE_ACYCS` (`IREG_acycs`), unused `UOP_TYPE_PARAMS_POINTER` / `UOP_TYPE_PARAMS_IMM`, `UOP_REG()`, `uop_gen_reg_src1_arg()`, `uop_gen_reg_src3()`, `IREG_x87_op`, `IREG_tag_B`, `IREG_fpu_op_b..IREG_sf_exc_b`, `extern int has_ea`, `HOST_X86_MULSS_XREG_XREG` (declared, undefined), `STACK_ARG0..3`, `codegen_direct_write_pointer` omitted on ARM64, duplicate `uop_alloc`/`uop_alloc_unroll`, `dirty_ir_regs[(reg >> 6) & 3]` on a 2-element array, `reg_victim_dirty_spills` inflated on dead writebacks, `static double jit_fpu_ld80_tmp` non-reentrant global, and dead `(fetchdat & 0x38) > 0x38` checks.
- **x86-64 code-size wins**: `host_x86_MOVZX_REG_ABS_*` lacks `[RBP+disp32]` branch (emitting 14–15B `MOV RDI, p` for `cpu_state` fields >+255); `ADD16`/`AND16`/`CMP16`/`OR16`/`SUB16`/`XOR16_REG_IMM` zero-extend `uint16_t` into `is_imm8(uint32_t)` missing `0x83 imm8`; `codegen_BFX` signed byte extract emits 3 insns instead of 2; `codegen_RSB_PUSH` lacks `_Static_assert(sizeof(cpu_state.rsb[0]) == 16)`.
- **Latent flat `DS`/`SS` guard** (`codegen_ir_defs.h:750–761`): ARM64 & LA64 do not check `ir_reg_is_invalid(uop->src_reg_a)` if the `#if amd64` guard is ever lifted (`HOST_REG_GET(-1) == 31`, which is `$s8` on LA64!). Also ARM64 & LA64 lack `codegen_profile_*`/`codegen_stats_*` wrappers.

---

## 4. Structural & Architectural Debt

1. **`codegen_ops_jit_wrappers.h` (~1,900 LOC of `static noinline used`)**: Included into almost every `codegen_ops_*.c` translation unit via `codegen_ops_helpers.h`, emitting duplicate copies of ~60 `noinline` functions per `.o` file, copy-pasting profiling branches instead of sharing inline bodies, and retaining dead legacy wrappers (`jit_mul*`, `jit_imul*`, `jit_idiv*`, `jit_rcl*`, `jit_rcr*`). Moving these into `codegen_ops_jit_wrappers.c` cuts compile time, binary bloat, and profiler symbol duplication.
2. **Copy-Paste Explosion Across Frontend Instruction Files**: `codegen_ops_arith.c` (2,554 LOC), `codegen_ops_shift.c` (1,611 LOC), `codegen_ops_mov.c` (804 LOC), and `codegen_ops_logic.c` (768 LOC) replicate identical 9-way patterns and 800-line shift switches—directly causing repeated drift bugs (`C-5`, `C-14`, `M-15`).
3. **`new_pc` Sentinel Overloading (`0` / `-1`)**: Mixing error/fallback (`0`), dynamic PC (`-1`), and valid guest PCs (`0x00000000`, `0xffffffff`) in one `uint32_t` return value guarantees edge-case bugs at segment wraparound.
4. **Mutable Global Compile-Time State**: Relying on `cpu_state.seg_*.checked`, `cpu_state.seg_*.limit_*`, `codegen_flat_ds/ss`, `codegen_last_flags_op`, `codegen_flags_changed`, and `cpu_state.TOP` across independent handlers causes recurring staleness bugs (`C-13`, `H-19`, `H-22`). Encapsulating these into a per-block `compile_ctx_t` invalidated centrally on IR segment/flag/callout emission would close this entire bug class.
5. **x86-64-Hardcoded Chaining & Non-Reentrant BSS State**: [`codegen_block.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_block.c) directly patches x86 `0xe9 rel32` bytes (`patch_jmp_disp`, `codegen_route_exit_to_dispatch`) instead of delegating to backend hooks, while ~640 KiB of static BSS globals (`ir_block`, `orig_uops_buf`, `reg_version`, `host_reg_set`) prevent multi-instance or reentrant compilation.

---

## 5. Prioritized Remediation Roadmap

### P0 — Immediate Quick Fixes (Live Corruption, Crashes & Dead Code)
1. Fix `dest_reg == src_reg_b` / `CMOV` aliasing in [`codegen_backend_x86-64_uops.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_backend_x86-64_uops.c) (**C-1**).
2. Fix `IREG_temp4` vs `IREG_TOP_diff_stack_offset` (`32`) and LoongArch64 `IREG_temp1d` vs `$s0` (`56`) stack collisions (**C-2**).
3. Fix `slab_holds_block()` (`c->slab_idx == slab_idx` only) in [`codegen_allocator.c`](file:///home/marm/src/86Box/src/codegen_new/codegen_allocator.c) (**C-3**).
4. Fix `ropC0`/`ropC1_w`/`ropC1_l` `imm == 0` returning `op_pc + 1` -> `op_pc + 2` (**C-5**); `ropFFREE` `uop_MOV` -> `uop_MOV_IMM` (**C-6**); remove illegal `PSRAQ` (**C-7**); merge `codegen_alloc_bytes` in `emit_sse_pfx_2op_imm`/`CMPPS` (**C-8**).
5. Fix `codegen_reg_process_dead_list()` pop-after-push (`H-5`), `IREG_fpu_*` required-flag `< IREG_temp0` bound (`H-6`), `duplicate_uop()` `is_a16` (`H-7`), `codegen_reset()` dirty-list & `phys` order (`H-2`), and delete duplicate dead `rsb_fill_cold` stub (`H-1`).

### P1 — x86-64 / Shared Soundness, Security & Win64 ABI
1. Bounds-check `reg_version[512]` and size loop unrolling post-lowering (**C-4**).
2. Fix `offset < (1ULL << 32)` signed/unsigned bug and broken `ABS` encodings in x86-64 `ops.c`/`ops_sse.c` (**C-9**).
3. Fix Win64 ABI issues (`IREG_temp0..3` vs 32B shadow space, `UOP_LOAD_FUNC_ARG_1` clobbering `EDX`/`ECX`, far `call()` using `R9`) (**C-10**).
4. Close dead-flag pruning soundness hole across potentially-faulting memory `ORDER_BARRIER`s and fix `PUSHF` `liveness_mark_src_reg()` skip (**C-11**).
5. Replace `ropSHLD_16_cl` diamond CFG with branchless lowering (**C-12**); fix `CHECK_SEG_LIMITS` keying/wraparound, mid-block `seg->checked` reset, and `codegen_check_seg_write()` (**C-13**).
6. Fix `ropPFRSQIT1`, `CALL SP`/`ESP`, MMX/3DNow! CPU feature gates, `cpu_dyn_accurate_fpu_env` fallback ordering, `MAX_INSTRUCTION_COUNT` + `MOV SS` overflow, async-signal-unsafe hang handler, and Qt IPC thread-safety on `codegen_dump.c` (**C-14**, **H-15**, **H-34**, **H-35**).

### P2 — Restore ARM64 / LoongArch64 Boot & Cross-Platform Builds
1. Implement `UOP_EXIT_BLOCK_RET`, `UOP_IMUL_IMM`, and non-range-restricted `UOP_STORE_P_IMM` on ARM64 & LoongArch64 (**CB-1**, **CB-2**, **CB-3**).
2. Fix LoongArch64 `codegen_SETCC` `COND_E`/`NE` (**CB-5**), `st_64`/`st_double` `<< 3` scaling (**CB-6**), `CMOV` aliasing + `REVIEW3` C-1/C-2 (**H-26**), `MOVZX` upper-32 leak (**H-30**), `is_a16` load/store (**H-31**), `direct_write_*_imm` (**H-29**), and missing MMX/3DNow! handlers (**CB-4**).
3. Fix ARM64 `D8`–`D15` callee-save (**CB-7**), `BEQ`/`CBNZ` skip offsets (**H-27**), `CBNZ X0` 32-bit return checks (**H-28**), `FTST` `V0` zeroing (**H-32**), and Windows/macOS ARM64 compile issues (**CB-8**).

### P3 — Structural & Maintainability Refactors
1. Extract `codegen_ops_jit_wrappers.h` definitions into a single `.c` compilation unit.
2. Replace `new_pc` sentinel values (`0`/`-1`) with an explicit struct/status enum.
3. Introduce `compile_ctx_t` for per-block mutable compile state (`seg->checked`, `flat_ds/ss`, `last_flags_op`, `flags_changed`, `TOP`).
4. Abstract `codegen_block.c` machine-code jump/exit patching behind backend interface hooks, and deduplicate `codegen_ops_{arith,logic,shift,mov}.c`.

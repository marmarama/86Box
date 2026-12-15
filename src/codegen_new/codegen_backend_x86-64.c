#if defined __amd64__ || defined _M_X64

#    include <inttypes.h>
#    include <stdlib.h>
#    include <stdint.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/pic.h>
#    include <86box/plat.h>

#    include "codegen.h"
#    include "codegen_allocator.h"
#    include "codegen_backend.h"
#    include "codegen_backend_x86-64_defs.h"
#    include "codegen_backend_x86-64_ops.h"
#    include "codegen_backend_x86-64_ops_helpers.h"
#    include "codegen_backend_x86-64_ops_sse.h"
#    include "codegen_dump.h"
#    include "codegen_reg.h"
#    include "x86.h"
#    include "x86seg_common.h"
#    include "x86seg.h"
#    include "x86_flags.h"
#    include "386_common.h"

#    if defined(__linux__) || defined(__APPLE__)
#        include <sys/mman.h>
#        include <unistd.h>
#    endif
#    if defined WIN32 || defined _WIN32 || defined _WIN32
#        include <windows.h>
#    endif
#    include <string.h>

void *codegen_mem_load_byte;
void *codegen_mem_load_word;
void *codegen_mem_load_long;
void *codegen_mem_load_quad;
void *codegen_mem_load_single;
void *codegen_mem_load_double;

void *codegen_mem_store_byte;
void *codegen_mem_store_word;
void *codegen_mem_store_long;
void *codegen_mem_store_quad;
void *codegen_mem_store_single;
void *codegen_mem_store_double;

void *codegen_de_rout;
void *codegen_gpf_rout;
void *codegen_exit_rout;
void *codegen_event_stub;
void *codegen_rebuild_c_rout;
int   host_has_sse41 = 0;

host_reg_def_t codegen_host_reg_list[CODEGEN_HOST_REGS] = {
    /* Note: while EAX, EDX, R8, R9, R10, R11 are volatile under x86-64 calling
       conventions, memory slowpaths save/restore only the live subset per site,
       and build_rebuild_c_routine / codegen_event_stub preserve all 6.
       EBX, R13, R15 are callee-saved and preserved across calls by ABI.
       R14 is pinned permanently across blocks to hold cpu_state._cycles. */
    { REG_EBX, 0 },
    { REG_EAX, 0 },
    { REG_EDX, 0 },
    { REG_R13, 0 },
    { REG_R15, 0 },
    { REG_R8,  0 },
    { REG_R9,  0 },
    { REG_R10, 0 },
    { REG_R11, 0 }
};

/* The Windows x64 frame: 0x58 bytes of block temporaries (including IREG_temp0..6
   and IREG_temp0d..1d), then XMM6-XMM15 (10 * 16 = 0xa0) as the caller left
   them. 0xf8 keeps RSP 16-byte aligned after the eight pushes and return addr. */
#define CODEGEN_WIN64_FRAME 0xf8
#define CODEGEN_XMM6_SAVE   0x58

_Static_assert(CODEGEN_XMM6_SAVE >= IREG_STACK_TEMP_END, "Win64 XMM6 save overlaps stack temp slots");
_Static_assert(0x68 >= IREG_STACK_TEMP_END, "SysV frame too small for stack temp slots");

host_reg_def_t codegen_host_fp_reg_list[CODEGEN_HOST_FP_REGS] = {
    /* XMM1-XMM15 (XMM1-XMM5 on Win64; XMM1-XMM15 on SysV) are explicitly
       saved/restored by slow-path memory helpers around C calls, and Win64
       preserves XMM6-XMM15 by ABI, so none are volatile across
       UOP_TYPE_ORDER_BARRIERs; UOP_TYPE_BARRIER calls
       codegen_reg_flush_invalidate() before invoking C helpers. */
    { REG_XMM6,  0 },
    { REG_XMM7,  0 },
    { REG_XMM8,  0 },
    { REG_XMM9,  0 },
    { REG_XMM10, 0 },
    { REG_XMM11, 0 },
    { REG_XMM12, 0 },
    { REG_XMM13, 0 },
    { REG_XMM14, 0 },
    { REG_XMM15, 0 },
    { REG_XMM1,  0 },
    { REG_XMM2,  0 },
    { REG_XMM3,  0 },
    { REG_XMM4,  0 },
    { REG_XMM5,  0 }
};

/* Slowpath C-call frame inside build_load_routine/build_store_routine and
   build_rebuild_c_routine:
   0 PUSHes (build_load/store_routine, where callers in codegen_mem_emit_slowpaths
   save/restore only their live volatile GPRs/XMMs) or 6 PUSHes (48 B,
   build_rebuild_c_routine, saving all 6 volatile GPRs and all caller-saved XMMs)
   both keep RSP%16 == 8 on entry; subtracting a multiple-of-16 + 8 keeps
   RSP%16 == 0 at CALL. */
#if _WIN64
#    define SLOWPATH_CALL_FRAME_NO_XMM 0x28
#    define SLOWPATH_CALL_FRAME_XMM    0x78
#    define SLOWPATH_XMM_COUNT         5
#    define SLOWPATH_XMM_BASE          0x20
#else
#    define SLOWPATH_CALL_FRAME_NO_XMM 0x08
#    define SLOWPATH_CALL_FRAME_XMM    0xf8
#    define SLOWPATH_XMM_COUNT         15
#    define SLOWPATH_XMM_BASE          0x00
#endif

static void
emit_slowpath_call_enter(codeblock_t *block, int save_all)
{
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;

    if (save_all) {
        host_x86_PUSH(block, REG_RAX);
        host_x86_PUSH(block, REG_RDX);
        host_x86_PUSH(block, REG_R8);
        host_x86_PUSH(block, REG_R9);
        host_x86_PUSH(block, REG_R10);
        host_x86_PUSH(block, REG_R11);
    }
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_SUB64_REG_IMM(block, REG_RSP, save_all ? SLOWPATH_CALL_FRAME_XMM : SLOWPATH_CALL_FRAME_NO_XMM);
    if (save_all) {
        for (int i = 0; i < SLOWPATH_XMM_COUNT; i++)
            host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, SLOWPATH_XMM_BASE + i * 16, REG_XMM1 + i);
    }
}

static void
emit_slowpath_call_leave(codeblock_t *block, int restore_all)
{
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    if (restore_all) {
        for (int i = 0; i < SLOWPATH_XMM_COUNT; i++)
            host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM1 + i, REG_RSP, SLOWPATH_XMM_BASE + i * 16);
    }
    host_x86_ADD64_REG_IMM(block, REG_RSP, restore_all ? SLOWPATH_CALL_FRAME_XMM : SLOWPATH_CALL_FRAME_NO_XMM);
    if (restore_all) {
        host_x86_POP(block, REG_R11);
        host_x86_POP(block, REG_R10);
        host_x86_POP(block, REG_R9);
        host_x86_POP(block, REG_R8);
        host_x86_POP(block, REG_RDX);
        host_x86_POP(block, REG_RAX);
    }
}

static void
build_load_routine(codeblock_t *block, int size, int is_float)
{
    /* In - ESI = address
       Out - ECX = data (or XMM_TEMP = float/double data), ESI = abrt.
       Callers only jump here after the inline TLB check already missed or detected a page crossing. */
    emit_slowpath_call_enter(block, 0);
#    if _WIN64
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
#    else
    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
#    endif
    if (size == 1 && !is_float) {
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_readmembl
                                                    : (codegen_stats_active ? (void *) codegen_stats_readmembl : (void *) readmembl));
        host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_EAX);
    } else if (size == 2 && !is_float) {
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_readmemwl
                                                    : (codegen_stats_active ? (void *) codegen_stats_readmemwl : (void *) readmemwl));
        host_x86_MOVZX_REG_32_16(block, REG_ECX, REG_EAX);
    } else if (size == 4 && !is_float) {
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_readmemll
                                                    : (codegen_stats_active ? (void *) codegen_stats_readmemll : (void *) readmemll));
        host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
    } else if (size == 4 && is_float) {
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_readmemll
                                                    : (codegen_stats_active ? (void *) codegen_stats_readmemll : (void *) readmemll));
        host_x86_MOVD_XREG_REG(block, REG_XMM_TEMP, REG_EAX);
        host_x86_CVTSS2SD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
    } else if (size == 8) {
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_readmemql
                                                    : (codegen_stats_active ? (void *) codegen_stats_readmemql : (void *) readmemql));
        host_x86_MOVQ_XREG_REG(block, REG_XMM_TEMP, REG_RAX);
    }
    emit_slowpath_call_leave(block, 0);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);
}

static void
emit_fastpath_store_write(codeblock_t *block, int size, int is_float, int base_reg, int index_reg)
{
    if (size == 1 && !is_float)
        host_x86_MOV8_BASE_INDEX_REG(block, base_reg, index_reg, REG_ECX);
    else if (size == 2 && !is_float)
        host_x86_MOV16_BASE_INDEX_REG(block, base_reg, index_reg, REG_ECX);
    else if (size == 4 && !is_float)
        host_x86_MOV32_BASE_INDEX_REG(block, base_reg, index_reg, REG_ECX);
    else if (size == 4 && is_float)
        host_x86_MOVD_BASE_INDEX_XREG(block, base_reg, index_reg, REG_XMM_TEMP);
    else if (size == 8)
        host_x86_MOVQ_BASE_INDEX_XREG(block, base_reg, index_reg, REG_XMM_TEMP);
    else
        fatal("build_store_routine: size=%i\n", size);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_RET(block);
}

static void
build_store_routine(codeblock_t *block, int size, int is_float)
{
    codegen_alloc_bytes(block, 440);

    /*In - ECX = data, ESI = address
      Out - ESI = abrt
      Corrupts EDI, R8, R9 (EDI & data preserved on slowpath entry).
      Callers only enter after the inline writelookup2 check missed or crossed a page,
      so skip redundant writelookup2 re-probing and check page_lookup[vpage] first so
      non-RAM MMIO/LFB stores bail to slowpath without loading mem_verify_force_slow. */
    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);

    /* Out-of-line sub-page fast path for pages tracked in page_lookup[] (e.g. stack/data
       sharing a 4KB page with compiled code in another 64-byte chunk). Safe when:
         - page != NULL, normal RAM (write_b == mem_write_ramb_page), !has_desc_table
         - store stays within a single 64-byte chunk (size == 1 or no 64B wrap)
         - mem_verify_force_slow == 0 (undo logging not required)
         - page->mem != NULL && page->mem != page_ff
         - no compiled code in that 64-byte chunk (code_present_mask bit == 0 and
           byte_code_present_mask[chunk] == 0) */
    host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
    host_x86_SHR32_IMM(block, REG_R8, 12);
    host_x86_MOV64_REG_IMM(block, REG_R9, (uint64_t) (uintptr_t) page_lookup);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RSI, REG_R9, REG_R8, 3);
    host_x86_TEST64_REG(block, REG_RSI, REG_RSI);
    uint32_t *miss_page_null = host_x86_JZ_long(block);

    uint32_t *miss_line_cross = NULL;
    if (size != 1) {
        host_x86_LEA_REG_IMM(block, REG_R8, REG_EDI, size - 1);
        host_x86_XOR32_REG_REG(block, REG_R8, REG_EDI);
        host_x86_TEST32_REG_IMM(block, REG_R8, 0xffffffc0u);
        miss_line_cross = host_x86_JNZ_long(block);
    }

    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) &mem_verify_force_slow);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_R8, 0);
    host_x86_TEST32_REG(block, REG_R8, REG_R8);
    uint32_t *miss_verify = host_x86_JNZ_long(block);

    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R8, REG_RSI, (int) offsetof(page_t, write_b));
    host_x86_MOV64_REG_IMM(block, REG_R9, (uint64_t) (uintptr_t) mem_write_ramb_page);
    host_x86_CMP64_REG_REG(block, REG_R8, REG_R9);
    uint32_t *miss_writeb = host_x86_JNZ_long(block);

    _Static_assert(offsetof(page_t, has_desc_table) + 4 <= sizeof(page_t),
                   "has_desc_table 32-bit load must stay within page_t");
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_RSI, (int) offsetof(page_t, has_desc_table));
    host_x86_TEST32_REG_IMM(block, REG_R8, 0xff);
    uint32_t *miss_desc = host_x86_JNZ_long(block);

    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, (int) offsetof(page_t, mem));
    host_x86_TEST64_REG(block, REG_R9, REG_R9);
    uint32_t *miss_mem_null = host_x86_JZ_long(block);
    host_x86_MOV64_REG_IMM(block, REG_R8, (uint64_t) (uintptr_t) page_ff);
    host_x86_CMP64_REG_REG(block, REG_R9, REG_R8);
    uint32_t *miss_mem_ff = host_x86_JZ_long(block);

    host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_R8, 0xfff);
    host_x86_SHR32_IMM(block, REG_R8, PAGE_BYTE_MASK_SHIFT);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, (int) offsetof(page_t, code_present_mask));
    host_x86_BT64_REG_REG(block, REG_R9, REG_R8);
    uint32_t *miss_code_mask = host_x86_JB_long(block);

    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, (int) offsetof(page_t, byte_code_present_mask));
    host_x86_TEST64_REG(block, REG_R9, REG_R9);
    uint8_t *no_bcpm = host_x86_JZ_short(block);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_R8, REG_R9, REG_R8, 3);
    host_x86_TEST64_REG(block, REG_R8, REG_R8);
    uint32_t *miss_byte_mask = host_x86_JNZ_long(block);
    *no_bcpm = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (no_bcpm + 1));

    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RSI, (int) offsetof(page_t, mem));
    host_x86_MOV32_REG_REG(block, REG_R8, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_R8, 0xfff);
    emit_fastpath_store_write(block, size, is_float, REG_R9, REG_R8);

    uint8_t *slowpath_target = &block_write_data[block_pos];
    patch_disp32(miss_page_null, slowpath_target);
    if (miss_line_cross)
        patch_disp32(miss_line_cross, slowpath_target);
    patch_disp32(miss_verify, slowpath_target);
    patch_disp32(miss_writeb, slowpath_target);
    patch_disp32(miss_desc, slowpath_target);
    patch_disp32(miss_mem_null, slowpath_target);
    patch_disp32(miss_mem_ff, slowpath_target);
    patch_disp32(miss_code_mask, slowpath_target);
    patch_disp32(miss_byte_mask, slowpath_target);
    emit_slowpath_call_enter(block, 0);
#    if _WIN64
    if (size == 4 && is_float)
        host_x86_MOVD_REG_XREG(block, REG_EDX, REG_XMM_TEMP); // data
    else if (size == 8)
        host_x86_MOVQ_REG_XREG(block, REG_RDX, REG_XMM_TEMP); // data
    else
        host_x86_MOV32_REG_REG(block, REG_EDX, REG_ECX); // data
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EDI);     // address
#    else
    if (size == 4 && is_float)
        host_x86_MOVD_REG_XREG(block, REG_ESI, REG_XMM_TEMP); // data
    else if (size == 8)
        host_x86_MOVQ_REG_XREG(block, REG_RSI, REG_XMM_TEMP); // data
    else
        host_x86_MOV32_REG_REG(block, REG_ESI, REG_ECX); // data
#    endif
    if (size == 1)
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_writemembl
                                                    : (codegen_stats_active ? (void *) codegen_stats_writemembl : (void *) writemembl));
    else if (size == 2)
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_writememwl
                                                    : (codegen_stats_active ? (void *) codegen_stats_writememwl : (void *) writememwl));
    else if (size == 4)
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_writememll
                                                    : (codegen_stats_active ? (void *) codegen_stats_writememll : (void *) writememll));
    else if (size == 8)
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_writememql
                                                    : (codegen_stats_active ? (void *) codegen_stats_writememql : (void *) writememql));
    emit_slowpath_call_leave(block, 0);
    host_x86_MOVZX_REG_ABS_32_8(block, REG_ESI, &cpu_state.abrt);
    host_x86_RET(block);
}

static void
build_loadstore_routines(codeblock_t *block)
{
    codegen_mem_load_byte = &block_write_data[block_pos];
    build_load_routine(block, 1, 0);
    codegen_mem_load_word = &block_write_data[block_pos];
    build_load_routine(block, 2, 0);
    codegen_mem_load_long = &block_write_data[block_pos];
    build_load_routine(block, 4, 0);
    codegen_mem_load_quad = &block_write_data[block_pos];
    build_load_routine(block, 8, 0);
    codegen_mem_load_single = &block_write_data[block_pos];
    build_load_routine(block, 4, 1);
    codegen_mem_load_double = &block_write_data[block_pos];
    build_load_routine(block, 8, 1);

    codegen_mem_store_byte = &block_write_data[block_pos];
    build_store_routine(block, 1, 0);
    codegen_mem_store_word = &block_write_data[block_pos];
    build_store_routine(block, 2, 0);
    codegen_mem_store_long = &block_write_data[block_pos];
    build_store_routine(block, 4, 0);
    codegen_mem_store_quad = &block_write_data[block_pos];
    build_store_routine(block, 8, 0);
    codegen_mem_store_single = &block_write_data[block_pos];
    build_store_routine(block, 4, 1);
    codegen_mem_store_double = &block_write_data[block_pos];
    build_store_routine(block, 8, 1);
}

static void
jit_flags_rebuild_c_helper(void)
{
    if (codegen_profile_active) {
        uint64_t t0 = host_rdtsc();
        flags_rebuild_c();
        codegen_profile_record_helper_tsc(host_rdtsc() - t0);
    } else {
        flags_rebuild_c();
    }
}

/* Shared CF materialization routine called directly from JIT blocks (RSP%16 == 8 on entry).
   Preserves all allocatable host GPRs (EBX, EAX, EDX, R13, R15, R8, R9, R10, R11, R14, RBP, R12)
   and all XMM registers; clobbers only scratch ECX, ESI, EDI (and falls back via
   emit_slowpath_call_enter/leave for rare SHL/SHR/SAR/ROL/ROR/ADC/SBC/SHRD/IMUL). */
static void
build_rebuild_c_routine(codeblock_t *block)
{
    _Static_assert(FLAGS_UNKNOWN == 0, "FLAGS_UNKNOWN must be 0");
    _Static_assert(FLAGS_ZN8 == 1 && FLAGS_ZN32 == 3, "FLAGS_ZN* range changed");
    _Static_assert(FLAGS_ADD8 == 4 && FLAGS_ADD16 == 5 && FLAGS_ADD32 == 6, "FLAGS_ADD* range changed");
    _Static_assert(FLAGS_SUB8 == 7 && FLAGS_SUB32 == 9, "FLAGS_SUB* range changed");
    _Static_assert(FLAGS_DEC32 - FLAGS_INC8 == 5, "FLAGS_INC/DEC range changed");

    int flags_op_disp  = (int) offsetof(cpu_state_t, flags_op) - 128;
    int flags_res_disp = (int) offsetof(cpu_state_t, flags_res) - 128;
    int flags_op1_disp = (int) offsetof(cpu_state_t, flags_op1) - 128;
    int flags_op2_disp = (int) offsetof(cpu_state_t, flags_op2) - 128;
    int flags_disp     = (int) offsetof(cpu_state_t, flags) - 128;

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RBP, flags_op_disp);
    host_x86_TEST32_REG(block, REG_ECX, REG_ECX);
    uint32_t *done_unk = host_x86_JZ_long(block);

    host_x86_LEA_REG_IMM(block, REG_ESI, REG_ECX, (uint32_t) -FLAGS_INC8);
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_DEC32 - FLAGS_INC8);
    uint32_t *done_incdec = host_x86_JBE_long(block);

    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_ZN32);
    uint32_t *to_clear_cf = host_x86_JBE_long(block);

    host_x86_LEA_REG_IMM(block, REG_ESI, REG_ECX, (uint32_t) -FLAGS_SUB8);
    host_x86_CMP32_REG_IMM(block, REG_ESI, FLAGS_SUB32 - FLAGS_SUB8);
    uint32_t *to_sub_cf = host_x86_JBE_long(block);

    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_ADD32);
    uint32_t *to_slow = host_x86_JNBE_long(block);

    /* Remaining: FLAGS_ADD8 (4), FLAGS_ADD16 (5), FLAGS_ADD32 (6). */
    uint32_t *to_add32 = host_x86_JZ_long(block);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RBP, flags_op1_disp);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ESI, REG_RBP, flags_op2_disp);
    host_x86_ADD32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_CMP32_REG_IMM(block, REG_ECX, FLAGS_ADD8);
    uint32_t *to_add8 = host_x86_JZ_long(block);
    host_x86_SHR32_IMM(block, REG_EDI, 16);
    uint32_t *from_add16 = host_x86_JMP_long(block);

    patch_disp32(to_add8, &block_write_data[block_pos]);
    host_x86_SHR32_IMM(block, REG_EDI, 8);
    patch_disp32(from_add16, &block_write_data[block_pos]);
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EDI);
    host_x86_AND32_REG_IMM(block, REG_ECX, 1);
    uint32_t *to_update_cf_from_add = host_x86_JMP_long(block);

    patch_disp32(to_add32, &block_write_data[block_pos]);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RBP, flags_res_disp);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ESI, REG_RBP, flags_op1_disp);
    host_x86_CMP32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_SETcc_REG(block, COND_B, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_ECX);
    uint32_t *to_update_cf_from_add32 = host_x86_JMP_long(block);

    patch_disp32(to_sub_cf, &block_write_data[block_pos]);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDI, REG_RBP, flags_op1_disp);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ESI, REG_RBP, flags_op2_disp);
    host_x86_CMP32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_SETcc_REG(block, COND_B, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, REG_ECX, REG_ECX);

    patch_disp32(to_update_cf_from_add, &block_write_data[block_pos]);
    patch_disp32(to_update_cf_from_add32, &block_write_data[block_pos]);
    host_x86_MOV16_REG_BASE_OFFSET(block, REG_SI, REG_RBP, flags_disp);
    host_x86_AND16_REG_IMM(block, REG_SI, (uint16_t) ~C_FLAG);
    host_x86_OR16_REG_REG(block, REG_SI, REG_CX);
    host_x86_MOV16_ABS_REG(block, &cpu_state.flags, REG_SI);
    host_x86_RET(block);

    patch_disp32(to_clear_cf, &block_write_data[block_pos]);
    host_x86_MOV16_REG_BASE_OFFSET(block, REG_SI, REG_RBP, flags_disp);
    host_x86_AND16_REG_IMM(block, REG_SI, (uint16_t) ~C_FLAG);
    host_x86_MOV16_ABS_REG(block, &cpu_state.flags, REG_SI);

    patch_disp32(done_unk, &block_write_data[block_pos]);
    patch_disp32(done_incdec, &block_write_data[block_pos]);
    host_x86_RET(block);

    patch_disp32(to_slow, &block_write_data[block_pos]);
    emit_slowpath_call_enter(block, 1);
    host_x86_CALL(block, (void *) jit_flags_rebuild_c_helper);
    emit_slowpath_call_leave(block, 1);
    host_x86_RET(block);
}

static inline int
dispatch_rbp_disp(const void *target_ptr, int32_t *out_disp)
{
    int64_t diff = (int64_t) ((uintptr_t) target_ptr - (((uintptr_t) &cpu_state) + 128));
    if (diff >= INT32_MIN && diff <= INT32_MAX) {
        *out_disp = (int32_t) diff;
        return 1;
    }
    return 0;
}

/* Address hot emulator globals via RBP+disp32 to avoid MOV64 imm64 Op-Cache bloat. */
static inline void
dispatch_mov32_global(codeblock_t *block, int dst_reg, const void *p)
{
    int32_t disp;
    if (dispatch_rbp_disp(p, &disp)) {
        host_x86_MOV32_REG_BASE_OFFSET(block, dst_reg, REG_RBP, disp);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
        host_x86_MOV32_REG_BASE_OFFSET(block, dst_reg, dst_reg, 0);
    }
}

static inline void
dispatch_movzx32_16_global(codeblock_t *block, int dst_reg, const void *p)
{
    int32_t disp;
    if (dispatch_rbp_disp(p, &disp)) {
        host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, dst_reg, REG_RBP, disp);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
        host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, dst_reg, dst_reg, 0);
    }
}

static inline void
dispatch_lea64_global(codeblock_t *block, int dst_reg, const void *p)
{
    int32_t disp;
    if (dispatch_rbp_disp(p, &disp)) {
        host_x86_LEA64_REG_OFFSET(block, dst_reg, REG_RBP, disp);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
    }
}

static inline void
dispatch_store32_global(codeblock_t *block, const void *p, int src_reg, int scratch_reg)
{
    int32_t disp;
    if (dispatch_rbp_disp(p, &disp)) {
        host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, disp, src_reg);
    } else {
        host_x86_MOV64_REG_IMM(block, scratch_reg, (uint64_t) (uintptr_t) p);
        host_x86_MOV32_BASE_OFFSET_REG(block, scratch_reg, 0, src_reg);
    }
}

void
codegen_backend_init(void)
{
    codeblock_t *block;
    int          c;
    uint8_t      large_block = 0;
    uint8_t      large_hash = 0;

    codeblock      = plat_mmap(BLOCK_SIZE * sizeof(codeblock_t), 0, &large_block);
    codeblock_hash = plat_mmap(HASH_SIZE * sizeof(*codeblock_hash), 0, &large_hash);

    cpu_state.jit_codeblock      = codeblock;
    cpu_state.jit_codeblock_hash = codeblock_hash;
    cpu_state.jit_ram            = ram;
    cpu_state.profile_active     = (uint8_t) codegen_profile_active;

    if (large_block)
        pclog("Allocated %" PRIu64 " bytes of large pages for codeblock pointers\n", (uint64_t) (BLOCK_SIZE * sizeof(codeblock_t)));
    if (large_hash)
        pclog("Allocated %" PRIu64 " bytes of large pages for codeblock hashes\n", (uint64_t) (HASH_SIZE * sizeof(*codeblock_hash)));

    for (c = 0; c < BLOCK_SIZE; c++)
        codeblock[c].valid = 0;

    block_current                           = 0;
    block_pos                               = 0;
    block                                   = &codeblock[block_current];
    codeblock[block_current].head_mem_block = codegen_allocator_allocate(NULL, block_current);
    codeblock[block_current].data           = codeblock_allocator_get_ptr(codeblock[block_current].head_mem_block);
    block_write_data                        = codeblock[block_current].data;

    codegen_alloc_bytes(block, 512);
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
    codegen_de_rout = &block_write_data[block_pos];
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
#    if _WIN64
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_EDX, REG_EDX);
#    else
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) x86de);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);

    uint8_t *de_to_exit = &block_write_data[block_pos];
    host_x86_JMP_long(block);

    codegen_gpf_rout = &block_write_data[block_pos];
#    if _WIN64
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_EDX, REG_EDX);
#    else
    host_x86_XOR32_REG_REG(block, REG_EDI, REG_EDI);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
#    endif
    host_x86_CALL(block, (void *) x86gpf);
    codegen_exit_rout = &block_write_data[block_pos];
    patch_disp32((uint32_t *) (de_to_exit + 1), codegen_exit_rout);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
#ifdef _WIN64
    /* XMM6-XMM15 hold guest FPU/MMX values in blocks, and the Windows
       x64 ABI makes them callee-saved: put back what the caller had. */
    for (int i = 0; i < 10; i++)
        host_x86_MOVDQU_XREG_BASE_OFFSET(block, REG_XMM6 + i, REG_RSP, CODEGEN_XMM6_SAVE + i * 16);
    host_x86_ADD64_REG_IMM(block, REG_RSP, CODEGEN_WIN64_FRAME);
#else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x68);
#endif
    host_x86_POP(block, REG_R15);
    host_x86_POP(block, REG_R14);
    host_x86_POP(block, REG_R13);
    host_x86_POP(block, REG_R12);
#ifdef _WIN64
    host_x86_POP(block, REG_RDI);
    host_x86_POP(block, REG_RSI);
#endif
    host_x86_POP(block, REG_RBP);
    host_x86_POP(block, REG_RBX);
    host_x86_RET(block);

    /* Continuous In-JIT Event Loop Stub:
       Invoked from UOP_EXIT_BLOCK / UOP_EXIT_BLOCK_RET when cycles <= 0 or an event occurs.
       Preserves volatile caller registers, aligns stack, calls codegen_handle_jit_event().
       If codegen_handle_jit_event() returns non-zero, resumes the JIT by returning to caller;
       if it returns zero (cold exit requested), jumps to codegen_exit_rout. */
    codegen_event_stub = &block_write_data[block_pos];
    host_x86_PUSH(block, REG_RAX);
    host_x86_PUSH(block, REG_RDX);
    host_x86_PUSH(block, REG_R8);
    host_x86_PUSH(block, REG_R9);
    host_x86_PUSH(block, REG_R10);
    host_x86_PUSH(block, REG_R11);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
#ifdef _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
#else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
#endif
    host_x86_CALL(block, (void *) codegen_handle_jit_event);
#ifdef _WIN64
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#else
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#endif
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
    uint8_t *cold_exit_branch = host_x86_JZ_short(block);

    /* Event handled in JIT: restore registers and return to continue execution */
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_R9);
    host_x86_POP(block, REG_R8);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_RET(block);

    /* Cold exit: drop saved registers and CALL return address, reset last_block_nr, and jump to exit routine */
    *cold_exit_branch = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (cold_exit_branch + 1));
    host_x86_POP(block, REG_R11);
    host_x86_POP(block, REG_R10);
    host_x86_POP(block, REG_R9);
    host_x86_POP(block, REG_R8);
    host_x86_POP(block, REG_RDX);
    host_x86_POP(block, REG_RAX);
    host_x86_ADD64_REG_IMM(block, REG_RSP, 8);
    int last_block_nr_disp = (int) offsetof(cpu_state_t, last_block_nr) - 128;
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, last_block_nr_disp, 0);
    host_x86_JMP(block, codegen_exit_rout);

    /* Polymorphic Return-Stack Cache Stub (Shadow RSB):
       Invoked from BLOCK_EXIT_RET after its 2-slot inline cache misses.
       EAX = cpu_state.pc, cycles > 0, exit_request == 0, !(pic_int_pending && I_FLAG).
       Validates top of 16-entry circular RSB ring + caller epoch/seq/CS/CPL/status,
       and jumps directly to caller->call_ret_host (ret_block->checked_entry_pos).
       On uncached epoch or mismatch, falls straight through to codegen_dispatch_stub. */
    codegen_alloc_bytes(block, 2560);
    codegen_ret_rsb_stub = &block_write_data[block_pos];

    int exit_disp               = (int) offsetof(cpu_state_t, exit_request) - 128;
    int prof_disp               = (int) offsetof(cpu_state_t, profile_active) - 128;
    int abrt_disp               = (int) offsetof(cpu_state_t, abrt) - 128;
    int flags_disp              = (int) offsetof(cpu_state_t, flags) - 128;
    int int_pending_disp        = (int) offsetof(cpu_state_t, pic_int_pending) - 128;
    int pc_disp                 = (int) offsetof(cpu_state_t, pc) - 128;
    int cs_base_disp            = (int) offsetof(cpu_state_t, seg_cs.base) - 128;
    int cs_acc_disp             = (int) offsetof(cpu_state_t, seg_cs.access) - 128;
    int cb_disp                 = (int) offsetof(cpu_state_t, jit_codeblock) - 128;
    int cbhash_disp             = (int) offsetof(cpu_state_t, jit_codeblock_hash) - 128;
    int ram_disp                = (int) offsetof(cpu_state_t, jit_ram) - 128;
    int rsb_top_disp            = (int) offsetof(cpu_state_t, rsb_top) - 128;
    int rsb_epoch_disp          = (int) offsetof(cpu_state_t, rsb_epoch) - 128;
    int rsb_pending_caller_disp = (int) offsetof(cpu_state_t, rsb_pending_caller) - 128;
    int rsb_pending_seq_disp    = (int) offsetof(cpu_state_t, rsb_pending_seq) - 128;
    int rsb_pending_pc_disp     = (int) offsetof(cpu_state_t, rsb_pending_pc) - 128;
    int rsb_disp                = (int) offsetof(cpu_state_t, rsb) - 128;
    int rsb_ret_pc_off          = rsb_disp + (int) offsetof(cpu_state_t, rsb[0].ret_pc) - (int) offsetof(cpu_state_t, rsb);
    int rsb_caller_nr_off       = rsb_disp + (int) offsetof(cpu_state_t, rsb[0].caller_nr) - (int) offsetof(cpu_state_t, rsb);
    int rsb_caller_seq_off      = rsb_disp + (int) offsetof(cpu_state_t, rsb[0].caller_seq) - (int) offsetof(cpu_state_t, rsb);

    host_x86_CMP8_BASE_OFFSET_IMM(block, REG_RBP, prof_disp, 0);
    uint32_t *rsb_miss_prof = host_x86_JNZ_long(block);
    host_x86_CMP8_BASE_OFFSET_IMM(block, REG_RBP, abrt_disp, 0);
    uint32_t *rsb_miss_abrt = host_x86_JNZ_long(block);
    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_RBP, flags_disp);
    host_x86_TEST32_REG_IMM(block, REG_ECX, T_FLAG);
    uint32_t *rsb_miss_tflag = host_x86_JNZ_long(block);
    host_x86_CMP32_BASE_OFFSET_IMM(block, REG_RBP, last_block_nr_disp, 0);
    uint32_t *rsb_miss_lbn = host_x86_JNZ_long(block);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RBP, rsb_top_disp);
    host_x86_AND32_REG_IMM(block, REG_ECX, CODEGEN_RSB_MASK);
    host_x86_MOV32_REG_REG(block, REG_R8, REG_ECX);
    host_x86_SHL32_IMM(block, REG_ECX, 4);
    host_x86_MOV64_REG_REG(block, REG_RSI, REG_RBP);
    host_x86_ADD64_REG_REG(block, REG_RSI, REG_RCX);
    host_x86_CMP32_BASE_OFFSET_REG(block, REG_RSI, rsb_ret_pc_off, REG_EAX);
    uint32_t *rsb_miss_pc = host_x86_JNZ_long(block);

    host_x86_SUB32_REG_IMM(block, REG_R8, 1);
    host_x86_AND32_REG_IMM(block, REG_R8, CODEGEN_RSB_MASK);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, rsb_top_disp, REG_R8);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDX, REG_RSI, rsb_caller_nr_off);
    host_x86_SHL32_IMM(block, REG_EDX, 8);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R10, REG_RBP, cb_disp);
    host_x86_ADD64_REG_REG(block, REG_RDX, REG_R10);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_RSI, rsb_caller_seq_off);
    host_x86_CMP32_BASE_OFFSET_REG(block, REG_RDX, offsetof(codeblock_t, gen_seq), REG_R8);
    uint32_t *rsb_miss_seq = host_x86_JNZ_long(block);
    host_x86_CMP32_BASE_OFFSET_IMM(block, REG_RDX, offsetof(codeblock_t, valid), 0);
    uint32_t *rsb_miss_val = host_x86_JZ_long(block);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R9, REG_RBP, rsb_epoch_disp);
    host_x86_TEST32_REG(block, REG_R9, REG_R9);
    uint32_t *rsb_miss_ep0 = host_x86_JZ_long(block);
    host_x86_CMP32_BASE_OFFSET_REG(block, REG_RDX, offsetof(codeblock_t, call_ret_epoch), REG_R9);
    uint8_t *rsb_need_fill1 = host_x86_JNZ_short(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R10, REG_RDX, offsetof(codeblock_t, call_ret_host));
    host_x86_TEST64_REG(block, REG_R10, REG_R10);
    uint8_t *rsb_need_fill2 = host_x86_JZ_short(block);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RBP, cs_base_disp);
    host_x86_CMP32_BASE_OFFSET_REG(block, REG_RDX, offsetof(codeblock_t, call_ret_cs), REG_ECX);
    uint32_t *rsb_miss_cs = host_x86_JNZ_long(block);

    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_RBP, cs_acc_disp);
    host_x86_SHR32_IMM(block, REG_ECX, 5);
    host_x86_AND32_REG_IMM(block, REG_ECX, 3);
    host_x86_MOVZX_REG_BASE_OFFSET_32_8(block, REG_R8, REG_RDX, offsetof(codeblock_t, call_ret_cpl));
    host_x86_CMP32_REG_REG(block, REG_ECX, REG_R8);
    uint32_t *rsb_miss_cpl = host_x86_JNZ_long(block);

    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_RDX, offsetof(codeblock_t, call_ret_status));
    dispatch_movzx32_16_global(block, REG_R8, &cpu_cur_status);
    host_x86_MOV32_REG_REG(block, REG_R9, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_R8);
    host_x86_TEST32_REG_IMM(block, REG_ECX, CPU_STATUS_FLAGS);
    uint32_t *rsb_miss_st1 = host_x86_JNZ_long(block);
    host_x86_AND32_REG_REG(block, REG_R9, REG_R8);
    host_x86_XOR32_REG_REG(block, REG_R9, REG_R8);
    host_x86_TEST32_REG_IMM(block, REG_R9, CPU_STATUS_MASK);
    uint32_t *rsb_miss_st2 = host_x86_JNZ_long(block);

    host_x86_JMP_REG(block, REG_R10);

    uint8_t *rsb_fill_lbl = &block_write_data[block_pos];
    *rsb_need_fill1 = (uint8_t) ((uintptr_t) rsb_fill_lbl - (uintptr_t) (rsb_need_fill1 + 1));
    *rsb_need_fill2 = (uint8_t) ((uintptr_t) rsb_fill_lbl - (uintptr_t) (rsb_need_fill2 + 1));
    host_x86_MOV64_BASE_OFFSET_REG(block, REG_RBP, rsb_pending_caller_disp, REG_RDX);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, rsb_pending_seq_disp, REG_R8);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, rsb_pending_pc_disp, REG_EAX);

    /* In-JIT Dispatch Stub (Proposal 2.2 / Phase 8.2):
       Invoked from block exits (unpredicted RET, indirect branches, block epilogue).
       Executes inlined native assembly hash probe on fast path without leaving JIT:
         1. Validates cycles > 0, exit_request == 0, and last_block_nr == 0.
         2. Verifies codegen_code_write_pending == 0 and codegen_profile_active == 0.
         3. Calculates target linear PC: cs + cpu_state.pc.
         4. Probes non-faulting TLB array readlookup2[pc >> 12] (or rammask in non-paged mode).
         5. Computes HASH(phys_addr) and fetches codeblock_hash[hash].
         6. Validates codeblock tags: valid, pc, _cs, phys, status, clean dirty mask,
            page 2 translation & dirty mask when page_mask2 != 0, and integer flags (no FPU / dirty list).
         7. On hit: direct jump to block->data + block->direct_entry_pos.
         8. On miss / event / compile needed: falls back to codegen_handle_dispatch(). */
    codegen_dispatch_stub = &block_write_data[block_pos];
    patch_disp32(rsb_miss_prof, codegen_dispatch_stub);
    patch_disp32(rsb_miss_abrt, codegen_dispatch_stub);
    patch_disp32(rsb_miss_tflag, codegen_dispatch_stub);
    patch_disp32(rsb_miss_lbn, codegen_dispatch_stub);
    patch_disp32(rsb_miss_pc, codegen_dispatch_stub);
    patch_disp32(rsb_miss_seq, codegen_dispatch_stub);
    patch_disp32(rsb_miss_val, codegen_dispatch_stub);
    patch_disp32(rsb_miss_ep0, codegen_dispatch_stub);
    patch_disp32(rsb_miss_cs, codegen_dispatch_stub);
    patch_disp32(rsb_miss_cpl, codegen_dispatch_stub);
    patch_disp32(rsb_miss_st1, codegen_dispatch_stub);
    patch_disp32(rsb_miss_st2, codegen_dispatch_stub);

    /* 1. Cycle & asynchronous event / state checks (halted/end_ins/flush/cwp folded into exit_request) */
    host_x86_CMP32_REG_IMM(block, REG_R14, 0);
    uint32_t *miss_cycles = host_x86_JLE_long(block);

    host_x86_CMP32_BASE_OFFSET_IMM(block, REG_RBP, exit_disp, 0);
    uint32_t *miss_exit_any = host_x86_JNZ_long(block);

    host_x86_CMP8_BASE_OFFSET_IMM(block, REG_RBP, prof_disp, 0);
    uint32_t *miss_prof = host_x86_JNZ_long(block);

    host_x86_CMP8_BASE_OFFSET_IMM(block, REG_RBP, abrt_disp, 0);
    uint32_t *miss_abrt = host_x86_JNZ_long(block);

    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_EAX, REG_RBP, flags_disp);
    host_x86_TEST32_REG_IMM(block, REG_EAX, T_FLAG);
    uint32_t *miss_tflag = host_x86_JNZ_long(block);
    host_x86_TEST32_REG_IMM(block, REG_EAX, I_FLAG);
    uint8_t *irq_disabled = host_x86_JZ_short(block);
    host_x86_CMP8_BASE_OFFSET_IMM(block, REG_RBP, int_pending_disp, 0);
    uint32_t *miss_irq = host_x86_JNZ_long(block);
    *irq_disabled = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (irq_disabled + 1));

    host_x86_CMP32_BASE_OFFSET_IMM(block, REG_RBP, last_block_nr_disp, 0);
    uint32_t *miss_last_block = host_x86_JNZ_long(block);

    /* 3. Compute linear PC: RDX = pc = cs + cpu_state.pc */
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EDX, REG_RBP, cs_base_disp);
    host_x86_ADD32_REG_BASE_OFFSET(block, REG_EDX, REG_RBP, pc_disp);

    /* 4. Physical address translation */
    dispatch_mov32_global(block, REG_EAX, &cr0);
    host_x86_TEST32_REG_IMM(block, REG_EAX, 0x80000000);
    uint8_t *is_not_paged = host_x86_JZ_short(block);

    /* Paged translation via readlookup2 (in R12) */
    host_x86_MOV32_REG_REG(block, REG_EAX, REG_EDX);
    host_x86_SHR32_IMM(block, REG_EAX, 12);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RAX, REG_R12, REG_RAX, 3);
    host_x86_CMP64_REG_IMM(block, REG_RAX, (uint64_t) -1);
    uint32_t *miss_tlb = host_x86_JZ_long(block);
    host_x86_ADD64_REG_REG(block, REG_RAX, REG_RDX);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RCX, REG_RBP, ram_disp);
    host_x86_SUB64_REG_REG(block, REG_RAX, REG_RCX);
    uint8_t *paged_done = host_x86_JMP_short(block);

    /* Real / unpaged mode */
    *is_not_paged = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (is_not_paged + 1));
    host_x86_MOV32_REG_REG(block, REG_EAX, REG_EDX);
    dispatch_mov32_global(block, REG_ECX, &rammask);
    host_x86_AND32_REG_REG(block, REG_EAX, REG_ECX);

    *paged_done = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (paged_done + 1));
    host_x86_MOV32_REG_REG(block, REG_EAX, REG_EAX);

    /* Guard against non-RAM / unexecutable memory mappings (matching codegen_handle_dispatch) */
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
    host_x86_SHR32_IMM(block, REG_ECX, MEM_GRANULARITY_BITS);
    dispatch_lea64_global(block, REG_R11, _mem_exec);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RCX, REG_R11, REG_RCX, 3);
    host_x86_TEST64_REG(block, REG_RCX, REG_RCX);
    uint32_t *miss_mem_exec = host_x86_JZ_long(block);

    /* 5. Compute HASH(phys_addr): must match HASH(l) in codegen_backend_x86-64.h */
    host_x86_MOV32_REG_REG(block, REG_ECX, REG_EAX);
    host_x86_AND32_REG_IMM(block, REG_ECX, HASH_MASK);

    /* 6. Probe codeblock_hash table (uint32_t entries) */
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R11, REG_RBP, cbhash_disp);
    host_x86_SHL32_IMM(block, REG_ECX, 2);
    host_x86_MOV32_REG_BASE_INDEX(block, REG_ECX, REG_R11, REG_ECX);

    /* 7. Load target codeblock */
    _Static_assert(sizeof(codeblock_t) == 256, "codeblock_t expected to be 256B aligned");
    _Static_assert(offsetof(codeblock_t, valid) < 64 &&
                   offsetof(codeblock_t, pc) < 64 &&
                   offsetof(codeblock_t, _cs) < 64 &&
                   offsetof(codeblock_t, phys) < 64 &&
                   offsetof(codeblock_t, status) < 64 &&
                   offsetof(codeblock_t, flags) < 64 &&
                   offsetof(codeblock_t, ins) < 64 &&
                   offsetof(codeblock_t, TOP) < 64 &&
                   offsetof(codeblock_t, dirty_list_recompile_hits) < 64 &&
                   offsetof(codeblock_t, data) + sizeof(((codeblock_t *) 0)->data) <= 64 &&
                   offsetof(codeblock_t, page_mask) + sizeof(((codeblock_t *) 0)->page_mask) <= 64 &&
                   offsetof(codeblock_t, page_mask2) + sizeof(((codeblock_t *) 0)->page_mask2) <= 64 &&
                   offsetof(codeblock_t, dirty_mask) + sizeof(((codeblock_t *) 0)->dirty_mask) <= 64 &&
                   offsetof(codeblock_t, direct_entry_pos) + sizeof(((codeblock_t *) 0)->direct_entry_pos) <= 64 &&
                   offsetof(codeblock_t, phys_2) + sizeof(((codeblock_t *) 0)->phys_2) <= 64,
                   "hot dispatch fields must fit in codeblock_t cache line 0");
    _Static_assert(offsetof(codeblock_t, dirty_mask2) < 128, "dirty_mask2 expected in disp8 range");
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R10, REG_RBP, cb_disp);
    host_x86_SHL32_IMM(block, REG_ECX, 8);
    host_x86_ADD64_REG_REG(block, REG_R10, REG_RCX);

    /* 8. Validate block tags and invariants */
    host_x86_CMP32_BASE_OFFSET_IMM(block, REG_R10, offsetof(codeblock_t, valid), 0);
    uint32_t *miss_valid = host_x86_JZ_long(block);

    host_x86_CMP32_BASE_OFFSET_REG(block, REG_R10, offsetof(codeblock_t, pc), REG_EDX);
    uint32_t *miss_pc = host_x86_JNZ_long(block);

    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_RBP, cs_base_disp);
    host_x86_CMP32_BASE_OFFSET_REG(block, REG_R10, offsetof(codeblock_t, _cs), REG_R8);
    uint32_t *miss_cs = host_x86_JNZ_long(block);

    host_x86_CMP32_BASE_OFFSET_REG(block, REG_R10, offsetof(codeblock_t, phys), REG_EAX);
    uint32_t *miss_phys = host_x86_JNZ_long(block);

    /* Validate status matching C dispatcher semantics: exact match on CPU_STATUS_FLAGS,
       superset match on monotonic CPU_STATUS_MASK bits ((block & cur) == cur). */
    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_R10, offsetof(codeblock_t, status));
    dispatch_movzx32_16_global(block, REG_R8, &cpu_cur_status);
    host_x86_MOV32_REG_REG(block, REG_R9, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_R8);
    host_x86_TEST32_REG_IMM(block, REG_ECX, CPU_STATUS_FLAGS);
    uint32_t *miss_status = host_x86_JNZ_long(block);
    host_x86_AND32_REG_REG(block, REG_R9, REG_R8);
    host_x86_XOR32_REG_REG(block, REG_R9, REG_R8);
    host_x86_TEST32_REG_IMM(block, REG_R9, CPU_STATUS_MASK);
    uint32_t *miss_status2 = host_x86_JNZ_long(block);

    /* Fast path expects page_mask2 == 0; out-of-line check validates same-page BYTE_MASK blocks. */
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RCX, REG_R10, offsetof(codeblock_t, page_mask2));
    host_x86_TEST64_REG(block, REG_RCX, REG_RCX);
    uint32_t *pm2_slow_check = host_x86_JNZ_long(block);
    uint8_t  *pm2_resume     = &block_write_data[block_pos];

    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RCX, REG_R10, offsetof(codeblock_t, dirty_mask));
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RCX, REG_RCX, 0);
    host_x86_TEST64_BASE_OFFSET_REG(block, REG_R10, offsetof(codeblock_t, page_mask), REG_RCX);
    uint32_t *miss_dirty = host_x86_JNZ_long(block);

    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_R10, offsetof(codeblock_t, flags));
    host_x86_TEST32_REG_IMM(block, REG_ECX, CODEBLOCK_IN_DIRTY_LIST);
    uint32_t *miss_flags1 = host_x86_JNZ_long(block);
    host_x86_TEST32_REG_IMM(block, REG_ECX, CODEBLOCK_STATIC_TOP);
    uint8_t  *skip_static_top = host_x86_JZ_short(block);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EAX, REG_RBP, (int) offsetof(cpu_state_t, TOP) - 128);
    host_x86_AND32_REG_IMM(block, REG_EAX, 7);
    _Static_assert(offsetof(codeblock_t, TOP) == offsetof(codeblock_t, ins) + 1,
                   "TOP byte offset assumption");
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_R10, offsetof(codeblock_t, ins));
    host_x86_SHR32_IMM(block, REG_R8, 8);
    host_x86_AND32_REG_IMM(block, REG_R8, 7);
    host_x86_CMP32_REG_REG(block, REG_EAX, REG_R8);
    uint32_t *miss_static_top = host_x86_JNZ_long(block);
    *skip_static_top = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (skip_static_top + 1));
    host_x86_TEST32_REG_IMM(block, REG_ECX, CODEBLOCK_WAS_RECOMPILED);
    uint32_t *miss_flags2 = host_x86_JZ_long(block);
    host_x86_CMP8_BASE_OFFSET_IMM(block, REG_R10, offsetof(codeblock_t, dirty_list_recompile_hits), 0);
    uint32_t *miss_flags1_bm = host_x86_JNZ_long(block);

    /* Fast-path Hit: populate pending RSB caller if requested, sync oldcpl, jump to block */
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RBP, rsb_pending_caller_disp);
    host_x86_TEST64_REG(block, REG_R9, REG_R9);
    uint32_t *rsb_fill_cold   = host_x86_JNZ_long(block);
    uint8_t  *rsb_fill_resume = &block_write_data[block_pos];

    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_RBP, cs_acc_disp);
    host_x86_SHR32_IMM(block, REG_ECX, 5);
    host_x86_AND32_REG_IMM(block, REG_ECX, 3);
    dispatch_store32_global(block, &oldcpl, REG_ECX, REG_R11);

    host_x86_MOV64_REG_BASE_OFFSET(block, REG_RAX, REG_R10, offsetof(codeblock_t, data));
    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_ECX, REG_R10, offsetof(codeblock_t, direct_entry_pos));
    host_x86_ADD64_REG_REG(block, REG_RAX, REG_RCX);
    host_x86_JMP_REG(block, REG_RAX);

    patch_disp32(rsb_fill_cold, &block_write_data[block_pos]);
    host_x86_PUSH(block, REG_R10);
#ifdef _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    host_x86_MOV64_REG_REG(block, REG_RCX, REG_R10);
    host_x86_CALL(block, (void *) codegen_rsb_complete_pending);
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_MOV64_REG_REG(block, REG_RDI, REG_R10);
    host_x86_CALL(block, (void *) codegen_rsb_complete_pending);
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#endif
    host_x86_POP(block, REG_R10);
    host_x86_JMP(block, rsb_fill_resume);

    /* Out-of-line exit_request classifier (preserves exact STUB_MISS_CWP vs STUB_MISS_EXIT counters) */
    patch_disp32(miss_exit_any, &block_write_data[block_pos]);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EAX, REG_RBP, exit_disp);
    host_x86_TEST32_REG_IMM(block, REG_EAX, ~(uint32_t) EXIT_STATUS_CWP);
    uint32_t *miss_exit = host_x86_JNZ_long(block);
    uint32_t *miss_cwp  = host_x86_JMP_long(block);

    /* Out-of-line validator for page_mask2 != 0: handles both same-page BYTE_MASK blocks
       and cross-4KB-page blocks via readlookup2 / rammask page-2 validation. */
    patch_disp32(pm2_slow_check, &block_write_data[block_pos]);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R8, REG_R10, offsetof(codeblock_t, phys_2));
    host_x86_MOV32_REG_REG(block, REG_R9, REG_R8);
    host_x86_XOR32_REG_REG(block, REG_R9, REG_EAX);
    host_x86_TEST32_REG_IMM(block, REG_R9, 0xfffff000u);
    uint8_t *pm2_same_page = host_x86_JZ_short(block);

    /* Cross-4KB-page: R9 = (uint32_t)(pc + (BYTE_MASK ? 0x40 : 0x400)), matching exec386_dynarec_dyn(). */
    host_x86_MOV32_REG_REG(block, REG_R9, REG_EDX);
    host_x86_MOVZX_REG_BASE_OFFSET_32_16(block, REG_R11, REG_R10, offsetof(codeblock_t, flags));
    host_x86_TEST32_REG_IMM(block, REG_R11, CODEBLOCK_BYTE_MASK);
    uint8_t *pm2_not_bm = host_x86_JZ_short(block);
    host_x86_ADD32_REG_IMM(block, REG_R9, 0x40);
    uint8_t *pm2_addr_done = host_x86_JMP_short(block);
    *pm2_not_bm = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (pm2_not_bm + 1));
    host_x86_ADD32_REG_IMM(block, REG_R9, 0x400);
    *pm2_addr_done = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (pm2_addr_done + 1));

    dispatch_mov32_global(block, REG_R11, &cr0);
    host_x86_TEST32_REG_IMM(block, REG_R11, 0x80000000u);
    uint8_t *pm2_unpaged = host_x86_JZ_short(block);

    host_x86_MOV32_REG_REG(block, REG_R11, REG_R9);
    host_x86_SHR32_IMM(block, REG_R11, 12);
    host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_R11, REG_R12, REG_R11, 3);
    host_x86_CMP64_REG_IMM(block, REG_R11, (uint64_t) -1);
    uint32_t *miss_pm2_tlb = host_x86_JZ_long(block);
    host_x86_ADD64_REG_REG(block, REG_R11, REG_R9);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R9, REG_RBP, ram_disp);
    host_x86_SUB64_REG_REG(block, REG_R11, REG_R9);
    uint8_t *pm2_phys_done = host_x86_JMP_short(block);

    *pm2_unpaged = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (pm2_unpaged + 1));
    host_x86_MOV32_REG_REG(block, REG_R11, REG_R9);
    dispatch_mov32_global(block, REG_R9, &rammask);
    host_x86_AND32_REG_REG(block, REG_R11, REG_R9);

    *pm2_phys_done = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (pm2_phys_done + 1));
    host_x86_XOR32_REG_REG(block, REG_R8, REG_R11);
    host_x86_TEST32_REG_IMM(block, REG_R8, 0xfffff000u);
    uint32_t *miss_pm2_cross = host_x86_JNZ_long(block);

    *pm2_same_page = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (pm2_same_page + 1));
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R8, REG_R10, offsetof(codeblock_t, dirty_mask2));
    host_x86_TEST64_REG(block, REG_R8, REG_R8);
    uint32_t *miss_pm2_null = host_x86_JZ_long(block);
    host_x86_MOV64_REG_BASE_OFFSET(block, REG_R8, REG_R8, 0);
    host_x86_TEST64_REG(block, REG_RCX, REG_R8);
    uint32_t *miss_pm2 = host_x86_JNZ_long(block);
    host_x86_JMP(block, pm2_resume);

    /* Slow-path Miss / Fallback: record cold branch reason before entering C */
    uint32_t *miss_ptrs[STUB_MISS_COUNT] = {
        miss_cycles, miss_exit, miss_last_block, miss_cwp, miss_prof,
        miss_tlb, miss_valid, miss_pc, miss_cs, miss_phys,
        miss_status, miss_pm2, miss_dirty, miss_flags1, miss_flags2
    };
    uint32_t *to_dispatch_slow[STUB_MISS_COUNT];
    for (int i = 0; i < STUB_MISS_COUNT; i++) {
        patch_disp32(miss_ptrs[i], &block_write_data[block_pos]);
        if (i == STUB_MISS_TLB) {
            patch_disp32(miss_pm2_tlb, &block_write_data[block_pos]);
        } else if (i == STUB_MISS_EXIT) {
            patch_disp32(miss_abrt, &block_write_data[block_pos]);
            patch_disp32(miss_tflag, &block_write_data[block_pos]);
            patch_disp32(miss_irq, &block_write_data[block_pos]);
            patch_disp32(miss_mem_exec, &block_write_data[block_pos]);
        } else if (i == STUB_MISS_STATUS)
            patch_disp32(miss_status2, &block_write_data[block_pos]);
        else if (i == STUB_MISS_PM2) {
            patch_disp32(miss_pm2_cross, &block_write_data[block_pos]);
            patch_disp32(miss_pm2_null, &block_write_data[block_pos]);
        } else if (i == STUB_MISS_FLAGS1) {
            patch_disp32(miss_flags1_bm, &block_write_data[block_pos]);
            patch_disp32(miss_static_top, &block_write_data[block_pos]);
        }
        host_x86_MOV32_REG_IMM(block, REG_ECX, (uint32_t) i);
        to_dispatch_slow[i] = host_x86_JMP_long(block);
    }

    uint8_t *dispatch_slow = &block_write_data[block_pos];
    for (int i = 0; i < STUB_MISS_COUNT; i++)
        patch_disp32(to_dispatch_slow[i], dispatch_slow);

    dispatch_store32_global(block, &codegen_stub_miss_reason, REG_ECX, REG_R11);

#ifdef _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x20);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, (void *) codegen_handle_dispatch);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x20);
#else
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, (void *) codegen_handle_dispatch);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
#endif
    host_x86_TEST64_REG(block, REG_RAX, REG_RAX);
    uint8_t *dispatch_miss = host_x86_JZ_short(block);
    host_x86_JMP_REG(block, REG_RAX);

    patch_disp32(rsb_fill_cold, &block_write_data[block_pos]);
    host_x86_PUSH(block, REG_R10);
#ifdef _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x28);
    host_x86_MOV64_REG_REG(block, REG_RCX, REG_R10);
    host_x86_CALL(block, (void *) codegen_rsb_complete_pending);
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x28);
#else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x8);
    host_x86_MOV64_REG_REG(block, REG_RDI, REG_R10);
    host_x86_CALL(block, (void *) codegen_rsb_complete_pending);
    host_x86_ADD64_REG_IMM(block, REG_RSP, 0x8);
#endif
    host_x86_POP(block, REG_R10);
    host_x86_JMP(block, rsb_fill_resume);

    /* Dispatch miss: exit JIT to C dispatcher */
    *dispatch_miss = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (dispatch_miss + 1));
    host_x86_JMP(block, codegen_exit_rout);

    /* Persistent JIT Entry Trampoline:
       Takes target block entry address in first argument (RDI on SysV, RCX on Win64).
       Saves host callee-saved registers, sets up host stack frame, sets RBP to cpu_state+128
       and R12 to readlookup2, then jumps directly to the target block's direct_entry_pos.
       When any block executes codegen_exit_rout, it unwinds this frame and returns to C. */
    codegen_alloc_bytes(block, 256);
    codegen_enter_jit = (void (*)(void *)) &block_write_data[block_pos];
    host_x86_PUSH(block, REG_RBX);
    host_x86_PUSH(block, REG_RBP);
#ifdef _WIN64
    host_x86_PUSH(block, REG_RSI);
    host_x86_PUSH(block, REG_RDI);
#endif
    host_x86_PUSH(block, REG_R12);
    host_x86_PUSH(block, REG_R13);
    host_x86_PUSH(block, REG_R14);
    host_x86_PUSH(block, REG_R15);
#ifdef _WIN64
    host_x86_SUB64_REG_IMM(block, REG_RSP, CODEGEN_WIN64_FRAME);
    for (int i = 0; i < 10; i++)
        host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, CODEGEN_XMM6_SAVE + i * 16, REG_XMM6 + i);
#else
    host_x86_SUB64_REG_IMM(block, REG_RSP, 0x68);
#endif
    host_x86_MOV64_REG_IMM(block, REG_RBP, ((uintptr_t) &cpu_state) + 128);
    host_x86_MOV64_REG_IMM(block, REG_R12, (uint64_t) (uintptr_t) readlookup2);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
#ifdef _WIN64
    host_x86_JMP_REG(block, REG_RCX);
#else
    host_x86_JMP_REG(block, REG_RDI);
#endif

    codegen_alloc_bytes(block, 512);
    codegen_rebuild_c_rout = &block_write_data[block_pos];
    build_rebuild_c_routine(block);

    if (codegen_dump_perf_map_active()) {
        codegen_dump_perf_map_symbol((uintptr_t) codegen_de_rout, (uintptr_t) codegen_gpf_rout - (uintptr_t) codegen_de_rout, "jit_de_rout");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_gpf_rout, (uintptr_t) codegen_exit_rout - (uintptr_t) codegen_gpf_rout, "jit_gpf_rout");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_exit_rout, (uintptr_t) codegen_event_stub - (uintptr_t) codegen_exit_rout, "jit_exit_rout");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_event_stub, (uintptr_t) codegen_ret_rsb_stub - (uintptr_t) codegen_event_stub, "jit_event_stub");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_ret_rsb_stub, (uintptr_t) codegen_dispatch_stub - (uintptr_t) codegen_ret_rsb_stub, "jit_ret_rsb_stub");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_dispatch_stub, (uintptr_t) codegen_enter_jit - (uintptr_t) codegen_dispatch_stub, "jit_dispatch_stub");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_enter_jit, (uintptr_t) codegen_rebuild_c_rout - (uintptr_t) codegen_enter_jit, "jit_enter_trampoline");
        codegen_dump_perf_map_symbol((uintptr_t) codegen_rebuild_c_rout, (uintptr_t) &block_write_data[block_pos] - (uintptr_t) codegen_rebuild_c_rout, "jit_rebuild_c_rout");
    }

    build_loadstore_routines(&codeblock[block_current]);

    if (codegen_dump_perf_map_active()) {
        static const char *const ls_names[12] = {
            "jit_mem_load_byte",  "jit_mem_load_word",  "jit_mem_load_long",
            "jit_mem_load_quad",  "jit_mem_load_single", "jit_mem_load_double",
            "jit_mem_store_byte", "jit_mem_store_word", "jit_mem_store_long",
            "jit_mem_store_quad", "jit_mem_store_single", "jit_mem_store_double"
        };
        void *const ls_addrs[13] = {
            codegen_mem_load_byte,  codegen_mem_load_word,  codegen_mem_load_long,
            codegen_mem_load_quad,  codegen_mem_load_single, codegen_mem_load_double,
            codegen_mem_store_byte, codegen_mem_store_word, codegen_mem_store_long,
            codegen_mem_store_quad, codegen_mem_store_single, codegen_mem_store_double,
            &block_write_data[block_pos]
        };
        for (int i = 0; i < 12; i++)
            codegen_dump_perf_map_symbol((uintptr_t) ls_addrs[i],
                                         (uintptr_t) ls_addrs[i + 1] - (uintptr_t) ls_addrs[i],
                                         ls_names[i]);
    }

    codegen_allocator_commit(codeblock[block_current].head_mem_block, (uint32_t) block_pos);
    block_write_data = NULL;

    asm(
        "stmxcsr %0\n"
        : "=m"(cpu_state.old_fp_control));
    cpu_state.trunc_fp_control = cpu_state.old_fp_control | 0x6000;

#ifdef _MSC_VER
    int info[4];
    __cpuid(info, 1);
    host_has_sse41 = (info[2] & (1 << 19)) != 0;
#else
    uint32_t eax, ebx, ecx, edx;
    __asm__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    host_has_sse41 = (ecx & (1u << 19)) != 0;
#endif
}

void
codegen_set_rounding_mode(int mode)
{
    cpu_state.new_fp_control = (cpu_state.old_fp_control & ~0x6000) | (mode << 13);
}

void
codegen_backend_prologue(codeblock_t *block)
{
    codegen_mem_slowpath_reset();
    block_pos = BLOCK_START; /*Entry code*/
    block->checked_entry_pos = block_pos;
    if ((block->flags & (CODEBLOCK_HAS_FPU | CODEBLOCK_STATIC_TOP)) == (CODEBLOCK_HAS_FPU | CODEBLOCK_STATIC_TOP)) {
        int      top_disp = (int) offsetof(cpu_state_t, TOP) - 128;
        int      pc_disp  = (int) offsetof(cpu_state_t, pc) - 128;
        uint32_t entry_pc = (block->status & CPU_STATUS_USE32) ?
                                (block->pc - block->_cs) :
                                ((block->pc - block->_cs) & 0xffff);
        host_x86_MOV32_REG_BASE_OFFSET(block, REG_EAX, REG_RBP, top_disp);
        host_x86_AND32_REG_IMM(block, REG_EAX, 7);
        host_x86_CMP32_REG_IMM(block, REG_EAX, block->TOP);
        uint8_t *top_ok = host_x86_JZ_short(block);
        host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, pc_disp, entry_pc);
        host_x86_JMP(block, codegen_exit_rout);
        *top_ok = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (top_ok + 1));
    }
    block->direct_entry_pos = block_pos;
    if (codegen_dump_is_active() || codegen_profile_active || codegen_hang_detect_active) {
        int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
        host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
#ifdef _WIN64
        host_x86_MOV64_REG_IMM(block, REG_RCX, (uint64_t) (uintptr_t) block);
#else
        host_x86_MOV64_REG_IMM(block, REG_RDI, (uint64_t) (uintptr_t) block);
#endif
        host_x86_CALL(block, (void *) codegen_dump_enter_block);
    }
    if ((block->flags & (CODEBLOCK_HAS_FPU | CODEBLOCK_STATIC_TOP)) == CODEBLOCK_HAS_FPU) {
        int top_disp = (int) offsetof(cpu_state_t, TOP) - 128;
        host_x86_MOV32_REG_BASE_OFFSET(block, REG_EAX, REG_RBP, top_disp);
        host_x86_SUB32_REG_IMM(block, REG_EAX, block->TOP);
        host_x86_MOV32_BASE_OFFSET_REG(block, REG_RSP, IREG_TOP_diff_stack_offset, REG_EAX);
    }
}

void
codegen_backend_epilogue(codeblock_t *block)
{
    if (codegen_dispatch_stub)
        host_x86_JMP(block, codegen_dispatch_stub);
    else
        host_x86_JMP(block, codegen_exit_rout);

    codegen_mem_emit_slowpaths(block);
}
#endif

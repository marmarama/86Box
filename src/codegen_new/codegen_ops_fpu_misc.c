#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/pic.h>
#include <86box/plat_unused.h>

#include "x86.h"
#include "x86_flags.h"
#include "x86seg_common.h"
#include "x86seg.h"
#include "386_common.h"
#include "x87_sf.h"
#include "x87.h"
#include "codegen.h"
#include "codegen_accumulate.h"
#include "codegen_ir.h"
#include "codegen_ops.h"
#include "codegen_ops_branch.h"
#include "codegen_ops_fpu_arith.h"
#include "codegen_ops_fpu_misc.h"
#include "codegen_ops_helpers.h"
#include "codegen_ops_jit_wrappers.h"
#include "x87_ops_conv.h"

extern double exp_pow_table[0x800];
extern int    is286;
extern int    new_ne;

static inline void
jit_set_cw_and_refresh(uint16_t new_cw)
{
    cpu_state.npxc = new_cw;
    codegen_set_rounding_mode((cpu_state.npxc >> 10) & 3);
    cpu_refresh_fpu_status();
}

static JIT_WRAPPER void
jit_fldcw(uint32_t new_cw)
{
    if (codegen_profile_active) {
        uint64_t t0 = host_rdtsc();
        jit_set_cw_and_refresh((uint16_t) new_cw);
        codegen_profile_record_helper_tsc(host_rdtsc() - t0);
    } else {
        jit_set_cw_and_refresh((uint16_t) new_cw);
    }
}

static inline void
jit_fxam_body(void)
{
    double st0 = cpu_state.ST[cpu_state.TOP & 7];

    cpu_state.npxs &= ~(FPU_SW_C0 | FPU_SW_C1 | FPU_SW_C2 | FPU_SW_C3);
    if (cpu_state.tag[cpu_state.TOP & 7] == TAG_EMPTY)
        cpu_state.npxs |= (FPU_SW_C0 | FPU_SW_C3);
    else {
        switch (fpclassify(st0)) {
            case FP_SUBNORMAL:
                cpu_state.npxs |= FPU_SW_C2 | FPU_SW_C3;
                break;
            case FP_NAN:
                cpu_state.npxs |= FPU_SW_C0;
                break;
            case FP_INFINITE:
                cpu_state.npxs |= FPU_SW_C0 | FPU_SW_C2;
                break;
            case FP_ZERO:
                cpu_state.npxs |= FPU_SW_C3;
                break;
            case FP_NORMAL:
                cpu_state.npxs |= FPU_SW_C2;
                break;
        }
    }
    if (st0 < 0.0)
        cpu_state.npxs |= FPU_SW_C1;
}

static JIT_WRAPPER void
jit_fxam(void)
{
    if (codegen_profile_active) {
        uint64_t t0 = host_rdtsc();
        jit_fxam_body();
        codegen_profile_record_helper_tsc(host_rdtsc() - t0);
    } else {
        jit_fxam_body();
    }
}

uint32_t
ropFFREE(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;

    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_tag(dest_reg), TAG_EMPTY);

    return op_pc;
}

uint32_t
ropFLD(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int src_reg = fetchdat & 7;

    uop_FP_ENTER(ir);
    uop_MOV(ir, IREG_ST(-1), IREG_ST(src_reg));
    if (codegen_fpu_has_uint64)
        uop_MOV(ir, IREG_ST_i64(-1), IREG_ST_i64(src_reg));
    uop_MOV(ir, IREG_tag(-1), IREG_tag(src_reg));
    fpu_PUSH(block, ir);

    return op_pc;
}

uint32_t
ropFST(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;

    uop_FP_ENTER(ir);
    uop_MOV(ir, IREG_ST(dest_reg), IREG_ST(0));
    if (codegen_fpu_has_uint64)
        uop_MOV(ir, IREG_ST_i64(dest_reg), IREG_ST_i64(0));
    uop_MOV(ir, IREG_tag(dest_reg), IREG_tag(0));

    return op_pc;
}
uint32_t
ropFSTP(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;

    uop_FP_ENTER(ir);
    if (dest_reg != 0) {
        uop_MOV(ir, IREG_ST(dest_reg), IREG_ST(0));
        if (codegen_fpu_has_uint64)
            uop_MOV(ir, IREG_ST_i64(dest_reg), IREG_ST_i64(0));
        uop_MOV(ir, IREG_tag(dest_reg), IREG_tag(0));
    }
    uop_MOV_IMM(ir, IREG_tag(0), TAG_EMPTY);
    fpu_POP(block, ir);

    return op_pc;
}

uint32_t
ropFSTCW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    x86seg *target_seg;

    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    codegen_check_seg_write(block, ir, target_seg);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_NPXC);

    return op_pc + 1;
}
/* The status word as FSTSW gives it: TOP (bits 13-11) is the stack's own,
   which npxs does not keep up to date. */
static void
fpu_status_word(ir_data_t *ir, int dest_reg)
{
    uop_AND_IMM(ir, IREG_temp1, IREG_FPU_TOP, 7);
    uop_SHL_IMM(ir, IREG_temp1, IREG_temp1, 11);
    uop_AND_IMM(ir, dest_reg, IREG_NPXS, 0xc7ff);
    uop_OR(ir, dest_reg, dest_reg, IREG_temp1_W);
}

uint32_t
ropFSTSW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    x86seg *target_seg;

    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    codegen_check_seg_write(block, ir, target_seg);
    fpu_status_word(ir, IREG_temp0_W);
    uop_MEM_STORE_REG(ir, ireg_seg_base(target_seg), IREG_eaaddr, IREG_temp0_W);

    return op_pc + 1;
}
uint32_t
ropFSTSW_AX(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);
    fpu_status_word(ir, IREG_AX);

    return op_pc;
}

uint32_t
ropFXCH(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    int dest_reg = fetchdat & 7;

    uop_FP_ENTER(ir);
    uop_MOV(ir, IREG_temp0_D, IREG_ST(0));
    if (codegen_fpu_has_uint64)
        uop_MOV(ir, IREG_temp1_Q, IREG_ST_i64(0));
    uop_MOV(ir, IREG_temp2, IREG_tag(0));
    uop_MOV(ir, IREG_ST(0), IREG_ST(dest_reg));
    if (codegen_fpu_has_uint64)
        uop_MOV(ir, IREG_ST_i64(0), IREG_ST_i64(dest_reg));
    uop_MOV(ir, IREG_tag(0), IREG_tag(dest_reg));
    uop_MOV(ir, IREG_ST(dest_reg), IREG_temp0_D);
    if (codegen_fpu_has_uint64)
        uop_MOV(ir, IREG_ST_i64(dest_reg), IREG_temp1_Q);
    uop_MOV(ir, IREG_tag(dest_reg), IREG_temp2);

    return op_pc;
}

uint32_t
ropFLDCW(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    x86seg *target_seg;

    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    codegen_check_seg_read(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, 1);
    uop_MEM_LOAD_REG(ir, IREG_temp0_W, ireg_seg_base(target_seg), IREG_eaaddr);
    uop_LOAD_FUNC_ARG_REG(ir, 0, IREG_temp0_W);
    uop_CALL_FUNC(ir, jit_fldcw);
    /* End the block so any following FPU ops compile under the updated PC/RC block key. */
    CPU_BLOCK_END();

    return op_pc + 1;
}

uint32_t
ropFRNDINT(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
#if defined(__x86_64__) || defined(_M_X64)
    if (!host_has_sse41)
        return 0;
#endif
    uop_FP_ENTER(ir);
    uop_FRNDINT(ir, IREG_ST(0), IREG_ST(0));
    uop_MOV_IMM(ir, IREG_tag(0), TAG_VALID);

    return op_pc;
}

uint32_t
ropFXAM(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);
    uop_CALL_FUNC(ir, jit_fxam);

    return op_pc;
}

static uint32_t
ropFCMOVcc_common(UNUSED(codeblock_t *block), ir_data_t *ir, uint32_t fetchdat, uint32_t op_pc, int is_db)
{
    static const int fcmov_conds[4] = { COND_B, COND_E, COND_BE, COND_P };
    const OpFn      *op_tbl         = is_db ? x86_dynarec_opcodes_db_a16 : x86_dynarec_opcodes_da_a16;
    if (op_tbl[fetchdat & 0xff] == op_tbl[0xff])
        return 0;

    uop_FP_ENTER(ir);

    int src_reg = fetchdat & 7;
    if (src_reg == 0)
        return op_pc;

    int cond = fcmov_conds[(fetchdat >> 3) & 3] | is_db;
    codegen_eval_cond_to_reg(ir, cond, IREG_temp1);
    uop_CMOV(ir, IREG_ST(0), IREG_ST(0), IREG_ST(src_reg), IREG_temp1);
    uop_CMOV(ir, IREG_tag(0), IREG_tag(0), IREG_tag(src_reg), IREG_temp1);
    if (codegen_fpu_has_uint64)
        uop_CMOV(ir, IREG_ST_i64(0), IREG_ST_i64(0), IREG_ST_i64(src_reg), IREG_temp1);

    return op_pc;
}

uint32_t
ropFCMOVcc_da(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return ropFCMOVcc_common(block, ir, fetchdat, op_pc, 0);
}

uint32_t
ropFCMOVcc_db(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return ropFCMOVcc_common(block, ir, fetchdat, op_pc, 1);
}

uint32_t
ropFNOP(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);

    return op_pc;
}

uint32_t
ropFDECSTP(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);
    fpu_PUSH(block, ir);

    return op_pc;
}

uint32_t
ropFINCSTP(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);
    fpu_POP(block, ir);

    return op_pc;
}

uint32_t
ropWAIT(codeblock_t *block, UNUSED(ir_data_t *ir), UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (fpu_softfloat || (block->status & CPU_STATUS_FPU_DISABLED))
        return 0;

    codegen_fpu_wait_used = 1;
    return op_pc;
}

#define DEFINE_JIT_FPU_VOID_WRAPPER(name) \
    static JIT_WRAPPER void jit_##name(void) \
    { \
        if (codegen_profile_active) { \
            uint64_t t0 = host_rdtsc(); \
            jit_##name##_body(); \
            codegen_profile_record_helper_tsc(host_rdtsc() - t0); \
        } else { \
            jit_##name##_body(); \
        } \
    }

#define DEFINE_JIT_FPU_MEM_WRAPPER(name) \
    static JIT_WRAPPER int jit_##name(uint32_t seg_base, uint32_t eaaddr, uint32_t op_32) \
    { \
        if (codegen_profile_active) { \
            uint64_t t0 = host_rdtsc(); \
            int ret = jit_##name##_body(seg_base, eaaddr, op_32); \
            codegen_profile_record_helper_tsc(host_rdtsc() - t0); \
            return ret; \
        } else { \
            return jit_##name##_body(seg_base, eaaddr, op_32); \
        } \
    }

static inline void
jit_fpu_reset_state(void)
{
    *(uint64_t *) cpu_state.tag = 0;
    cpu_state.npxs              = 0;
    cpu_state.TOP               = 0;
    cpu_state.ismmx             = 0;
    jit_set_cw_and_refresh(0x37f);
}

static inline void
jit_finit_body(void)
{
    jit_fpu_reset_state();
    new_ne = 0;
    if (is286)
        picintc(1 << 13);
    else
        nmi = 0;
}
DEFINE_JIT_FPU_VOID_WRAPPER(finit)

static inline void
jit_f2xm1_body(void)
{
    int top = cpu_state.TOP & 7;
    cpu_state.ST[top] = pow(2.0, cpu_state.ST[top]) - 1.0;
}
DEFINE_JIT_FPU_VOID_WRAPPER(f2xm1)

static inline void
jit_fyl2x_body(void)
{
    int top = cpu_state.TOP & 7;
    int st1 = (top + 1) & 7;
    cpu_state.ST[st1] = cpu_state.ST[st1] * (log(cpu_state.ST[top]) / log(2.0));
}
DEFINE_JIT_FPU_VOID_WRAPPER(fyl2x)

static inline void
jit_fyl2xp1_body(void)
{
    int top = cpu_state.TOP & 7;
    int st1 = (top + 1) & 7;
    cpu_state.ST[st1] = cpu_state.ST[st1] * (log1p(cpu_state.ST[top]) / log(2.0));
}
DEFINE_JIT_FPU_VOID_WRAPPER(fyl2xp1)

static inline void
jit_fptan_body(void)
{
    int top = cpu_state.TOP & 7;
    cpu_state.ST[top]             = tan(cpu_state.ST[top]);
    cpu_state.ST[(top - 1) & 7]   = 1.0;
    cpu_state.npxs               &= ~FPU_SW_C2;
}
DEFINE_JIT_FPU_VOID_WRAPPER(fptan)

static inline void
jit_fpatan_body(void)
{
    int top = cpu_state.TOP & 7;
    int st1 = (top + 1) & 7;
    cpu_state.ST[st1] = atan2(cpu_state.ST[st1], cpu_state.ST[top]);
}
DEFINE_JIT_FPU_VOID_WRAPPER(fpatan)

static inline void
jit_fxtract_body(void)
{
    x87_conv_t test;
    int        top        = cpu_state.TOP & 7;
    test.eind.d           = cpu_state.ST[top];
    int64_t exp80         = test.eind.ll & 0x7ff0000000000000LL;
    int64_t exp80final    = (exp80 >> 52) - BIAS64;
    double  mant          = test.eind.d / exp_pow_table[exp80 >> 52];
    cpu_state.ST[top]           = (double) exp80final;
    cpu_state.ST[(top - 1) & 7] = mant;
}
DEFINE_JIT_FPU_VOID_WRAPPER(fxtract)

static inline void
jit_fprem_body(void)
{
    int     top    = cpu_state.TOP & 7;
    int     st1    = (top + 1) & 7;
    int64_t temp64 = (int64_t) (cpu_state.ST[top] / cpu_state.ST[st1]);
    cpu_state.ST[top] = cpu_state.ST[top] - (cpu_state.ST[st1] * (double) temp64);
    cpu_state.npxs   &= ~(FPU_SW_C0 | FPU_SW_C1 | FPU_SW_C2 | FPU_SW_C3);
    if (temp64 & 4)
        cpu_state.npxs |= FPU_SW_C0;
    if (temp64 & 2)
        cpu_state.npxs |= FPU_SW_C3;
    if (temp64 & 1)
        cpu_state.npxs |= FPU_SW_C1;
}
DEFINE_JIT_FPU_VOID_WRAPPER(fprem)

static inline void
jit_fsincos_body(void)
{
    int    top                  = cpu_state.TOP & 7;
    double td                   = cpu_state.ST[top];
    cpu_state.ST[top]           = sin(td);
    cpu_state.ST[(top - 1) & 7] = cos(td);
    cpu_state.npxs             &= ~FPU_SW_C2;
}
DEFINE_JIT_FPU_VOID_WRAPPER(fsincos)

static inline void
jit_fscale_body(void)
{
    int     top    = cpu_state.TOP & 7;
    int64_t temp64 = (int64_t) cpu_state.ST[(top + 1) & 7];
    if (cpu_state.ST[top] != 0.0)
        cpu_state.ST[top] = cpu_state.ST[top] * pow(2.0, (double) temp64);
}
DEFINE_JIT_FPU_VOID_WRAPPER(fscale)

static inline void
jit_fsin_body(void)
{
    int top = cpu_state.TOP & 7;
    cpu_state.ST[top]  = sin(cpu_state.ST[top]);
    cpu_state.npxs    &= ~FPU_SW_C2;
}
DEFINE_JIT_FPU_VOID_WRAPPER(fsin)

static inline void
jit_fcos_body(void)
{
    int top = cpu_state.TOP & 7;
    cpu_state.ST[top]  = cos(cpu_state.ST[top]);
    cpu_state.npxs    &= ~FPU_SW_C2;
}
DEFINE_JIT_FPU_VOID_WRAPPER(fcos)

static inline void
jit_frint2_body(void)
{
    int    top       = cpu_state.TOP & 7;
    int    prevRound = fegetround();
    double st0       = cpu_state.ST[top];
    double integral;
    double frac;

    fesetround(FE_TONEAREST);
    frac = modf(st0, &integral);
    if (frac == 0.5 || frac == -0.5)
        cpu_state.ST[top] = (st0 < 0) ? floor(st0) : ceil(st0);
    else
        cpu_state.ST[top] = round(st0);
    fesetround(prevRound);
}
DEFINE_JIT_FPU_VOID_WRAPPER(frint2)

static inline void
jit_frinear_body(void)
{
    int     top       = cpu_state.TOP & 7;
    int     prevRound = fegetround();
    double  b         = cpu_state.ST[top];
    double  da;
    double  dc;
    int64_t a;
    int64_t c;

    fesetround(FE_TONEAREST);
    da = floor(b);
    dc = floor(b + 1.0);
    a  = (int64_t) da;
    c  = (int64_t) dc;
    if ((b - a) < (c - b))
        cpu_state.ST[top] = (double) a;
    else if ((b - a) > (c - b))
        cpu_state.ST[top] = (double) c;
    else
        cpu_state.ST[top] = (double) ((a & 1) ? c : a);
    fesetround(prevRound);
}
DEFINE_JIT_FPU_VOID_WRAPPER(frinear)

static inline int
jit_fpu_read_env(uint32_t seg_base, uint32_t *eaaddr, uint32_t op_32)
{
    uint16_t cw, sw, tag;

    if (op_32 & 0x100) {
        cw      = readmemw(seg_base, *eaaddr);
        sw      = readmemw(seg_base, *eaaddr + 4);
        tag     = readmemw(seg_base, *eaaddr + 8);
        *eaaddr += 28;
    } else {
        cw      = readmemw(seg_base, *eaaddr);
        sw      = readmemw(seg_base, *eaaddr + 2);
        tag     = readmemw(seg_base, *eaaddr + 4);
        *eaaddr += 14;
    }
    if (cpu_state.abrt)
        return 1;
    cpu_state.npxs = sw;
    x87_settag(tag);
    cpu_state.TOP = (cpu_state.npxs >> 11) & 7;
    jit_set_cw_and_refresh(cw);
    return 0;
}

static inline int
jit_fpu_write_env(uint32_t seg_base, uint32_t *eaaddr, uint32_t op_32)
{
    cpu_state.npxs = (cpu_state.npxs & ~(7 << 11)) | ((cpu_state.TOP & 7) << 11);

    switch ((((cr0 & 1) && !(cpu_state.eflags & VM_FLAG)) ? 1 : 0) | (op_32 & 0x100)) {
        case 0x000: {
            const uint32_t linear_pc = cpu_state.fpu_cs + cpu_state.fpu_pc;
            const uint32_t linear_ea = cpu_state.fpu_ds + cpu_state.fpu_ea;
            writememw(seg_base, *eaaddr, cpu_state.npxc);
            writememw(seg_base, *eaaddr + 2, cpu_state.npxs);
            writememw(seg_base, *eaaddr + 4, x87_gettag());
            writememw(seg_base, *eaaddr + 6, linear_pc & 0xffff);
            writememw(seg_base, *eaaddr + 8, (((linear_pc >> 16) & 0x0f) << 12) | cpu_state.fpu_op);
            writememw(seg_base, *eaaddr + 10, linear_ea & 0xffff);
            writememw(seg_base, *eaaddr + 12, ((linear_ea >> 16) & 0x0f) << 12);
            *eaaddr += 14;
            break;
        }
        case 0x001:
            writememw(seg_base, *eaaddr, cpu_state.npxc);
            writememw(seg_base, *eaaddr + 2, cpu_state.npxs);
            writememw(seg_base, *eaaddr + 4, x87_gettag());
            writememw(seg_base, *eaaddr + 6, cpu_state.fpu_pc & 0xffff);
            writememw(seg_base, *eaaddr + 8, cpu_state.fpu_CS);
            writememw(seg_base, *eaaddr + 10, cpu_state.fpu_ea & 0xffff);
            writememw(seg_base, *eaaddr + 12, cpu_state.fpu_DS);
            *eaaddr += 14;
            break;
        case 0x100: {
            const uint32_t linear_pc = cpu_state.fpu_cs + cpu_state.fpu_pc;
            const uint32_t linear_ea = cpu_state.fpu_ds + cpu_state.fpu_ea;
            writememw(seg_base, *eaaddr, cpu_state.npxc);
            writememw(seg_base, *eaaddr + 4, cpu_state.npxs);
            writememw(seg_base, *eaaddr + 8, x87_gettag());
            writememw(seg_base, *eaaddr + 12, linear_pc & 0xffff);
            writememl(seg_base, *eaaddr + 16, (((linear_pc >> 16) & 0xffff) << 12) | cpu_state.fpu_op);
            writememw(seg_base, *eaaddr + 20, linear_ea & 0xffff);
            writememl(seg_base, *eaaddr + 24, ((linear_ea >> 16) & 0xffff) << 12);
            *eaaddr += 28;
            break;
        }
        case 0x101:
            writememw(seg_base, *eaaddr, cpu_state.npxc);
            writememw(seg_base, *eaaddr + 4, cpu_state.npxs);
            writememw(seg_base, *eaaddr + 8, x87_gettag());
            writememl(seg_base, *eaaddr + 12, cpu_state.fpu_pc);
            writememl(seg_base, *eaaddr + 16, cpu_state.fpu_CS | (cpu_state.fpu_op << 16));
            writememl(seg_base, *eaaddr + 20, cpu_state.fpu_ea);
            writememl(seg_base, *eaaddr + 24, cpu_state.fpu_DS);
            *eaaddr += 28;
            break;
    }
    return cpu_state.abrt ? 1 : 0;
}

static inline int
jit_fldenv_body(uint32_t seg_base, uint32_t eaaddr, uint32_t op_32)
{
    return jit_fpu_read_env(seg_base, &eaaddr, op_32);
}
DEFINE_JIT_FPU_MEM_WRAPPER(fldenv)

static inline int
jit_fstenv_body(uint32_t seg_base, uint32_t eaaddr, uint32_t op_32)
{
    return jit_fpu_write_env(seg_base, &eaaddr, op_32);
}
DEFINE_JIT_FPU_MEM_WRAPPER(fstenv)

static inline int
jit_frstor_body(uint32_t seg_base, uint32_t eaaddr, uint32_t op_32)
{
    uint16_t cw, sw, tag;
    uint32_t reg_ea = eaaddr;
    uint64_t raw_lo[8];
    uint16_t raw_hi[8];

    if (op_32 & 0x100) {
        cw      = readmemw(seg_base, reg_ea);
        sw      = readmemw(seg_base, reg_ea + 4);
        tag     = readmemw(seg_base, reg_ea + 8);
        reg_ea += 28;
    } else {
        cw      = readmemw(seg_base, reg_ea);
        sw      = readmemw(seg_base, reg_ea + 2);
        tag     = readmemw(seg_base, reg_ea + 4);
        reg_ea += 14;
    }
    if (cpu_state.abrt)
        return 1;

    for (int i = 0; i < 8; i++) {
        raw_lo[i] = readmemq(seg_base, reg_ea);
        if (cpu_state.abrt)
            return 1;
        raw_hi[i] = readmemw(seg_base, reg_ea + 8);
        if (cpu_state.abrt)
            return 1;
        reg_ea += 10;
    }

    /* Commit FPU state only after all reads succeed without #PF/#GP */
    cpu_state.npxs = sw;
    x87_settag(tag);
    cpu_state.TOP = (cpu_state.npxs >> 11) & 7;
    jit_set_cw_and_refresh(cw);

    for (int i = 0; i < 8; i++) {
        int reg = (cpu_state.TOP + i) & 7;
        cpu_state.MM[reg].q  = raw_lo[i];
        cpu_state.MM_w4[reg] = raw_hi[i];
        if (cpu_state.MM_w4[reg] == 0x5555) {
            cpu_state.tag[reg] = TAG_VALID | TAG_UINT64;
            cpu_state.ST[reg]  = (double) cpu_state.MM[reg].q;
        } else {
            x87_conv_t test;
            cpu_state.tag[reg] &= ~TAG_UINT64;
            test.eind.ll        = cpu_state.MM[reg].q;
            test.begin          = cpu_state.MM_w4[reg];
            cpu_state.ST[reg]   = x87_from80(&test);
        }
    }

    cpu_state.ismmx = 0;
    uint64_t *p = (uint64_t *) cpu_state.tag;
    if (cpu_state.MM_w4[0] == 0xffff && cpu_state.MM_w4[1] == 0xffff &&
        cpu_state.MM_w4[2] == 0xffff && cpu_state.MM_w4[3] == 0xffff &&
        cpu_state.MM_w4[4] == 0xffff && cpu_state.MM_w4[5] == 0xffff &&
        cpu_state.MM_w4[6] == 0xffff && cpu_state.MM_w4[7] == 0xffff &&
        !cpu_state.TOP && (*p == 0x0101010101010101ULL))
        cpu_state.ismmx = 1;

    cpu_refresh_fpu_status();
    return 0;
}
DEFINE_JIT_FPU_MEM_WRAPPER(frstor)

static inline int
jit_fsave_body(uint32_t seg_base, uint32_t eaaddr, uint32_t op_32)
{
    if (jit_fpu_write_env(seg_base, &eaaddr, op_32))
        return 1;

    for (int i = 0; i < 8; i++) {
        if (cpu_state.ismmx) {
            writememl(seg_base, eaaddr, cpu_state.MM[i].l[0]);
            writememl(seg_base, eaaddr + 4, cpu_state.MM[i].l[1]);
            writememw(seg_base, eaaddr + 8, 0xffff);
        } else {
            int reg = (cpu_state.TOP + i) & 7;
            if (cpu_state.tag[reg] & TAG_UINT64) {
                writememl(seg_base, eaaddr, cpu_state.MM[reg].q & 0xffffffff);
                writememl(seg_base, eaaddr + 4, cpu_state.MM[reg].q >> 32);
                writememw(seg_base, eaaddr + 8, 0x5555);
            } else {
                x87_conv_t test;
                x87_to80(cpu_state.ST[reg], &test);
                writememl(seg_base, eaaddr, test.eind.ll & 0xffffffff);
                writememl(seg_base, eaaddr + 4, test.eind.ll >> 32);
                writememw(seg_base, eaaddr + 8, test.begin);
            }
        }
        if (cpu_state.abrt)
            return 1;
        eaaddr += 10;
    }

    jit_fpu_reset_state();
    return 0;
}
DEFINE_JIT_FPU_MEM_WRAPPER(fsave)

static inline int
fpu_d9_op_supported(uint32_t fetchdat)
{
    return x86_dynarec_opcodes_d9_a16[fetchdat & 0xff] != x86_dynarec_opcodes_d9_a16[0xe2];
}

static uint32_t
rop_fpu_inplace(ir_data_t *ir, uint32_t op_pc, void (*fn)(void))
{
    uop_FP_ENTER(ir);
    uop_CALL_FUNC(ir, fn);
    uop_MOV_IMM(ir, IREG_tag(0), TAG_VALID);
    return op_pc;
}

static uint32_t
rop_fpu_push(codeblock_t *block, ir_data_t *ir, uint32_t op_pc, void (*fn)(void))
{
    uop_FP_ENTER(ir);
    uop_CALL_FUNC(ir, fn);
    uop_MOV_IMM(ir, IREG_tag(0), TAG_VALID);
    uop_MOV_IMM(ir, IREG_tag(-1), TAG_VALID);
    fpu_PUSH(block, ir);
    return op_pc;
}

static uint32_t
rop_fpu_pop(codeblock_t *block, ir_data_t *ir, uint32_t op_pc, void (*fn)(void))
{
    uop_FP_ENTER(ir);
    uop_CALL_FUNC(ir, fn);
    uop_MOV_IMM(ir, IREG_tag(1), TAG_VALID);
    uop_MOV_IMM(ir, IREG_tag(0), TAG_EMPTY);
    fpu_POP(block, ir);
    return op_pc;
}

static uint32_t
rop_fpu_mem_env_callout(codeblock_t *block, ir_data_t *ir, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc, int is_write, int extra_bytes, void *fn)
{
    x86seg *target_seg;
    int     limit_off = ((op_32 & 0x100) ? 27 : 13) + extra_bytes;

    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_oldpc, cpu_state.oldpc);
    op_pc--;
    target_seg = codegen_generate_ea(ir, op_ea_seg, fetchdat, op_ssegs, &op_pc, op_32, 0);
    if (is_write)
        codegen_check_seg_write(block, ir, target_seg);
    else
        codegen_check_seg_read(block, ir, target_seg);
    CHECK_SEG_LIMITS(block, ir, target_seg, IREG_eaaddr, limit_off);
    uop_LOAD_FUNC_ARG_REG(ir, 0, ireg_seg_base(target_seg));
    uop_LOAD_FUNC_ARG_REG(ir, 1, IREG_eaaddr);
    uop_LOAD_FUNC_ARG_IMM(ir, 2, op_32);
    uop_CALL_FUNC_RESULT(ir, IREG_temp0, fn);
    uop_CMP_IMM_JZ(ir, IREG_temp0, 1, codegen_exit_rout);

    return op_pc + 1;
}

uint32_t
ropFCLEX(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);
    uop_AND_IMM(ir, IREG_NPXS, IREG_NPXS, 0xff00);

    return op_pc;
}

uint32_t
ropFINIT(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    uop_FP_ENTER(ir);
    uop_CALL_FUNC(ir, jit_finit);
    codegen_fpu_top_unpredictable = 1;
    CPU_BLOCK_END();

    return op_pc;
}

uint32_t
ropFNOP_db(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (x86_dynarec_opcodes_db_a16[fetchdat & 0xff] != x86_dynarec_opcodes_d9_a16[0xd0])
        return 0;

    uop_FP_ENTER(ir);

    return op_pc;
}

uint32_t
ropFFREEP(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (x86_dynarec_opcodes_df_a16[fetchdat & 0xff] == x86_dynarec_opcodes_df_a16[0xff])
        return 0;

    uop_FP_ENTER(ir);
    uop_MOV_IMM(ir, IREG_tag(fetchdat & 7), TAG_EMPTY);
    fpu_POP(block, ir);

    return op_pc;
}

uint32_t
ropFXCH_dd(codeblock_t *block, ir_data_t *ir, uint8_t opcode, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    if (x86_dynarec_opcodes_dd_a16[fetchdat & 0xff] == x86_dynarec_opcodes_dd_a16[0xff])
        return 0;

    return ropFXCH(block, ir, opcode, fetchdat, op_32, op_pc);
}

uint32_t
ropFCOMP_de(codeblock_t *block, ir_data_t *ir, uint8_t opcode, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    if (x86_dynarec_opcodes_de_a16[fetchdat & 0xff] == x86_dynarec_opcodes_de_a16[0xd8])
        return 0;

    return ropFCOMP(block, ir, opcode, fetchdat, op_32, op_pc);
}

uint32_t
ropFXCH_df(codeblock_t *block, ir_data_t *ir, uint8_t opcode, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    if (x86_dynarec_opcodes_df_a16[fetchdat & 0xff] == x86_dynarec_opcodes_df_a16[0xff])
        return 0;

    return ropFXCH(block, ir, opcode, fetchdat, op_32, op_pc);
}

uint32_t
ropFSTP_df(codeblock_t *block, ir_data_t *ir, uint8_t opcode, uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    if (x86_dynarec_opcodes_df_a16[fetchdat & 0xff] == x86_dynarec_opcodes_df_a16[0xff])
        return 0;

    return ropFSTP(block, ir, opcode, fetchdat, op_32, op_pc);
}

uint32_t
ropF2XM1(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_inplace(ir, op_pc, jit_f2xm1);
}

uint32_t
ropFYL2X(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_pop(block, ir, op_pc, jit_fyl2x);
}

uint32_t
ropFPTAN(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_push(block, ir, op_pc, jit_fptan);
}

uint32_t
ropFPATAN(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_pop(block, ir, op_pc, jit_fpatan);
}

uint32_t
ropFXTRACT(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_push(block, ir, op_pc, jit_fxtract);
}

uint32_t
ropFPREM1(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!fpu_d9_op_supported(fetchdat))
        return 0;

    return rop_fpu_inplace(ir, op_pc, jit_fprem);
}

uint32_t
ropFPREM(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_inplace(ir, op_pc, jit_fprem);
}

uint32_t
ropFYL2XP1(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_pop(block, ir, op_pc, jit_fyl2xp1);
}

uint32_t
ropFSINCOS(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!fpu_d9_op_supported(fetchdat))
        return 0;

    return rop_fpu_push(block, ir, op_pc, jit_fsincos);
}

uint32_t
ropFSCALE(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), UNUSED(uint32_t fetchdat), UNUSED(uint32_t op_32), uint32_t op_pc)
{
    return rop_fpu_inplace(ir, op_pc, jit_fscale);
}

uint32_t
ropFSIN(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!fpu_d9_op_supported(fetchdat))
        return 0;

    return rop_fpu_inplace(ir, op_pc, jit_fsin);
}

uint32_t
ropFCOS(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (!fpu_d9_op_supported(fetchdat))
        return 0;

    return rop_fpu_inplace(ir, op_pc, jit_fcos);
}

uint32_t
ropFRINT2(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (x86_dynarec_opcodes_db_a16[fetchdat & 0xff] == x86_dynarec_opcodes_db_a16[0xff])
        return 0;

    return rop_fpu_inplace(ir, op_pc, jit_frint2);
}

uint32_t
ropFRINEAR(UNUSED(codeblock_t *block), ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, UNUSED(uint32_t op_32), uint32_t op_pc)
{
    if (x86_dynarec_opcodes_df_a16[fetchdat & 0xff] == x86_dynarec_opcodes_df_a16[0xff])
        return 0;

    return rop_fpu_inplace(ir, op_pc, jit_frinear);
}

uint32_t
ropFLDENV(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    op_pc = rop_fpu_mem_env_callout(block, ir, fetchdat, op_32, op_pc, 0, 0, jit_fldenv);
    codegen_fpu_top_unpredictable = 1;
    CPU_BLOCK_END();
    return op_pc;
}

uint32_t
ropFSTENV(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    return rop_fpu_mem_env_callout(block, ir, fetchdat, op_32, op_pc, 1, 0, jit_fstenv);
}

uint32_t
ropFRSTOR(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    op_pc = rop_fpu_mem_env_callout(block, ir, fetchdat, op_32, op_pc, 0, 80, jit_frstor);
    codegen_fpu_top_unpredictable = 1;
    CPU_BLOCK_END();
    return op_pc;
}

uint32_t
ropFSAVE(codeblock_t *block, ir_data_t *ir, UNUSED(uint8_t opcode), uint32_t fetchdat, uint32_t op_32, uint32_t op_pc)
{
    op_pc = rop_fpu_mem_env_callout(block, ir, fetchdat, op_32, op_pc, 1, 80, jit_fsave);
    codegen_fpu_top_unpredictable = 1;
    CPU_BLOCK_END();
    return op_pc;
}

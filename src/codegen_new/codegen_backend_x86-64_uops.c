#if defined __amd64__ || defined _M_X64

#    include <assert.h>
#    include <stdint.h>
#    include <stdio.h>
#    include <string.h>
#    include <86box/86box.h>
#    include <86box/nmi.h>
#    include <86box/pic.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/plat_unused.h>

#    include "x86.h"
#    include "x86seg_common.h"
#    include "x86seg.h"
#    include "x87_sf.h"
#    include "x87.h"
#    include "386_common.h"
#    include "codegen.h"
#    include "codegen_allocator.h"
#    include "codegen_backend.h"
#    include "codegen_dump.h"
#    include "codegen_backend_x86-64_defs.h"
#    include "codegen_backend_x86-64_ops_helpers.h"
#    include "codegen_backend_x86-64_ops.h"
#    include "codegen_backend_x86-64_ops_sse.h"
#    include "codegen_ir_defs.h"
#    include "codegen_reg.h"

#    define STACK_ARG0        (0)
#    define STACK_ARG1        (4)
#    define STACK_ARG2        (8)
#    define STACK_ARG3        (12)

#    define HOST_REG_GET(reg) (IREG_GET_REG(reg) & 15)

#    define REG_IS_L(size)    (size == IREG_SIZE_L)
#    define REG_IS_W(size)    (size == IREG_SIZE_W)
#    define REG_IS_B(size)    (size == IREG_SIZE_B)
#    define REG_IS_D(size)    (size == IREG_SIZE_D)
#    define REG_IS_Q(size)    (size == IREG_SIZE_Q)

static struct {
    uint8_t  sub_valid;
    uint8_t  sub_has_imm;
    uint8_t  res_valid;
    uint8_t  res_of_zero;
    ir_reg_t sub_lhs;
    ir_reg_t sub_rhs;
    ir_reg_t res_reg;
    uint32_t sub_imm;
    ir_reg_t copy_src[IREG_COUNT];
    uint16_t copy_dst_ver[IREG_COUNT];
    uint32_t imm_val[IREG_COUNT];
    uint16_t imm_ver[IREG_COUNT];
} host_rflags;

static inline int
ir_reg_eq(ir_reg_t a, ir_reg_t b)
{
    return !ir_reg_is_invalid(a) && !ir_reg_is_invalid(b) &&
           IREG_GET_REG(a.reg) == IREG_GET_REG(b.reg) &&
           a.version == b.version;
}

static inline ir_reg_t
rflags_resolve_copy(ir_reg_t r)
{
    if (!ir_reg_is_invalid(r)) {
        int idx = IREG_GET_REG(r.reg);
        if (idx < IREG_COUNT && host_rflags.copy_dst_ver[idx] == r.version)
            return host_rflags.copy_src[idx];
    }
    return r;
}

static inline int
rflags_get_imm(ir_reg_t r, uint32_t *out)
{
    if (!ir_reg_is_invalid(r)) {
        int idx = IREG_GET_REG(r.reg);
        if (idx < IREG_COUNT && host_rflags.imm_ver[idx] == r.version) {
            *out = host_rflags.imm_val[idx];
            return 1;
        }
        ir_reg_t src = rflags_resolve_copy(r);
        int      sidx = IREG_GET_REG(src.reg);
        if (!ir_reg_is_invalid(src) && sidx < IREG_COUNT && host_rflags.imm_ver[sidx] == src.version) {
            *out = host_rflags.imm_val[sidx];
            return 1;
        }
    }
    return 0;
}

void
codegen_rflags_invalidate(void)
{
    host_rflags.sub_valid = 0;
    host_rflags.res_valid = 0;
}

void
codegen_rflags_reset(void)
{
    host_rflags.sub_valid   = 0;
    host_rflags.sub_has_imm = 0;
    host_rflags.res_valid   = 0;
    host_rflags.res_of_zero = 0;
    host_rflags.sub_lhs     = invalid_ir_reg;
    host_rflags.sub_rhs     = invalid_ir_reg;
    host_rflags.res_reg     = invalid_ir_reg;
    host_rflags.sub_imm     = 0;
    memset(host_rflags.copy_dst_ver, 0xff, sizeof(host_rflags.copy_dst_ver));
    memset(host_rflags.imm_ver, 0xff, sizeof(host_rflags.imm_ver));
}

void
codegen_rflags_note_mov(ir_reg_t dst, ir_reg_t src)
{
    if (!ir_reg_is_invalid(dst) && !ir_reg_is_invalid(src)) {
        int didx = IREG_GET_REG(dst.reg);
        if (didx < IREG_COUNT) {
            host_rflags.copy_src[didx]     = rflags_resolve_copy(src);
            host_rflags.copy_dst_ver[didx] = dst.version;
        }
    }
}

void
codegen_rflags_note_mov_imm(ir_reg_t dst, uint32_t imm)
{
    if (!ir_reg_is_invalid(dst)) {
        int didx = IREG_GET_REG(dst.reg);
        if (didx < IREG_COUNT) {
            host_rflags.imm_val[didx] = imm;
            host_rflags.imm_ver[didx] = dst.version;
        }
    }
}

static int
rflags_matches_sub(ir_reg_t lhs, ir_reg_t rhs)
{
    if (!host_rflags.sub_valid)
        return 0;
    ir_reg_t rl = rflags_resolve_copy(lhs);
    if (!ir_reg_eq(rl, host_rflags.sub_lhs))
        return 0;
    if (!host_rflags.sub_has_imm)
        return ir_reg_eq(rflags_resolve_copy(rhs), host_rflags.sub_rhs);
    uint32_t imm = 0;
    return rflags_get_imm(rhs, &imm) && imm == host_rflags.sub_imm;
}

static int
rflags_matches_zero(ir_reg_t reg, int need_of_zero)
{
    if (!host_rflags.res_valid)
        return 0;
    if (need_of_zero && !host_rflags.res_of_zero)
        return 0;
    return ir_reg_eq(rflags_resolve_copy(reg), host_rflags.res_reg);
}

static int
rflags_matches_cond_imm0(ir_reg_t lhs, ir_reg_t rhs, int cond)
{
    uint32_t imm = 0;
    if (!rflags_get_imm(rhs, &imm) || imm != 0)
        return 0;
    int cond_base = cond & 0xf;
    if (cond_base == COND_E || cond_base == COND_NE || cond_base == COND_S || cond_base == COND_NS)
        return rflags_matches_zero(lhs, 0);
    if (cond_base == COND_L || cond_base == COND_NL || cond_base == COND_LE || cond_base == COND_NLE)
        return rflags_matches_zero(lhs, 1);
    return 0;
}

int
codegen_rflags_can_elide_branch(const uop_t *uop)
{
    uint32_t m = uop->type & UOP_MASK;

    if (m == (UOP_CMP_IMM_JZ_DEST & UOP_MASK) || m == (UOP_CMP_IMM_JNZ_DEST & UOP_MASK)) {
        if (uop->imm_data == 0 && rflags_matches_zero(uop->src_reg_a, 0))
            return 1;
        return host_rflags.sub_valid && host_rflags.sub_has_imm &&
               uop->imm_data == host_rflags.sub_imm &&
               ir_reg_eq(rflags_resolve_copy(uop->src_reg_a), host_rflags.sub_lhs);
    }
    if (m == (UOP_CMP_IMM_JLE_DEST & UOP_MASK) || m == (UOP_CMP_IMM_JNLE_DEST & UOP_MASK)) {
        if (uop->imm_data == 0 && rflags_matches_zero(uop->src_reg_a, 1))
            return 1;
        return host_rflags.sub_valid && host_rflags.sub_has_imm &&
               uop->imm_data == host_rflags.sub_imm &&
               ir_reg_eq(rflags_resolve_copy(uop->src_reg_a), host_rflags.sub_lhs);
    }
    if (m == (UOP_TEST_JS_DEST & UOP_MASK) || m == (UOP_TEST_JNS_DEST & UOP_MASK))
        return rflags_matches_zero(uop->src_reg_a, 0);

    switch (m) {
        case UOP_CMP_JZ_DEST & UOP_MASK:
        case UOP_CMP_JNZ_DEST & UOP_MASK:
            return rflags_matches_sub(uop->src_reg_a, uop->src_reg_b) ||
                   rflags_matches_cond_imm0(uop->src_reg_a, uop->src_reg_b, COND_E);
        case UOP_CMP_JL_DEST & UOP_MASK:
        case UOP_CMP_JNL_DEST & UOP_MASK:
        case UOP_CMP_JLE_DEST & UOP_MASK:
        case UOP_CMP_JNLE_DEST & UOP_MASK:
            return rflags_matches_sub(uop->src_reg_a, uop->src_reg_b) ||
                   rflags_matches_cond_imm0(uop->src_reg_a, uop->src_reg_b, COND_L);
        case UOP_CMP_JB_DEST & UOP_MASK:
        case UOP_CMP_JNB_DEST & UOP_MASK:
        case UOP_CMP_JBE_DEST & UOP_MASK:
        case UOP_CMP_JNBE_DEST & UOP_MASK:
        case UOP_CMP_JO_DEST & UOP_MASK:
        case UOP_CMP_JNO_DEST & UOP_MASK:
            return rflags_matches_sub(uop->src_reg_a, uop->src_reg_b);
        default:
            return 0;
    }
}

void
codegen_rflags_emit_elided_branch(codeblock_t *block, uop_t *uop)
{
    switch (uop->type & UOP_MASK) {
        case UOP_CMP_IMM_JNZ_DEST & UOP_MASK:
        case UOP_CMP_JNZ_DEST & UOP_MASK:
            uop->p = host_x86_JNZ_long(block);
            break;
        case UOP_CMP_IMM_JZ_DEST & UOP_MASK:
        case UOP_CMP_JZ_DEST & UOP_MASK:
            uop->p = host_x86_JZ_long(block);
            break;
        case UOP_CMP_IMM_JLE_DEST & UOP_MASK:
        case UOP_CMP_JLE_DEST & UOP_MASK:
            uop->p = host_x86_JLE_long(block);
            break;
        case UOP_CMP_IMM_JNLE_DEST & UOP_MASK:
        case UOP_CMP_JNLE_DEST & UOP_MASK:
            uop->p = host_x86_JNLE_long(block);
            break;
        case UOP_TEST_JNS_DEST & UOP_MASK:
            uop->p = host_x86_JNS_long(block);
            break;
        case UOP_TEST_JS_DEST & UOP_MASK:
            uop->p = host_x86_JS_long(block);
            break;
        case UOP_CMP_JNB_DEST & UOP_MASK:
            uop->p = host_x86_JNB_long(block);
            break;
        case UOP_CMP_JNBE_DEST & UOP_MASK:
            uop->p = host_x86_JNBE_long(block);
            break;
        case UOP_CMP_JNL_DEST & UOP_MASK:
            uop->p = host_x86_JNL_long(block);
            break;
        case UOP_CMP_JNO_DEST & UOP_MASK:
            uop->p = host_x86_JNO_long(block);
            break;
        case UOP_CMP_JB_DEST & UOP_MASK:
            uop->p = host_x86_JB_long(block);
            break;
        case UOP_CMP_JBE_DEST & UOP_MASK:
            uop->p = host_x86_JBE_long(block);
            break;
        case UOP_CMP_JL_DEST & UOP_MASK:
            uop->p = host_x86_JL_long(block);
            break;
        case UOP_CMP_JO_DEST & UOP_MASK:
            uop->p = host_x86_JO_long(block);
            break;
        default:
            fatal("codegen_rflags_emit_elided_branch: unexpected uop %08x\n", uop->type);
    }
}

static int
codegen_ADD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg != src_reg_a) {
            host_x86_LEA_REG_REG(block, dest_reg, src_reg_a, src_reg_b);
        } else {
            host_x86_ADD32_REG_REG(block, dest_reg, src_reg_b);
            host_rflags.sub_valid   = 0;
            host_rflags.res_valid   = 1;
            host_rflags.res_reg     = uop->dest_reg_a;
            host_rflags.res_of_zero = 0;
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ADD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_ADD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg ||
            IREG_GET_REG(uop->dest_reg_a.reg) == IREG_cycles ||
            IREG_GET_REG(uop->dest_reg_a.reg) == IREG_verify_insns) {
            host_x86_LEA_REG_IMM(block, dest_reg, src_reg, uop->imm_data);
        } else {
            host_x86_ADD32_REG_IMM(block, dest_reg, uop->imm_data);
            host_rflags.sub_valid   = 0;
            host_rflags.res_valid   = 1;
            host_rflags.res_reg     = uop->dest_reg_a;
            host_rflags.res_of_zero = 0;
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ADD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_ADD_LSHIFT(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);

    if (!uop->imm_data) {
        if (dest_reg == src_reg_a)
            host_x86_ADD32_REG_REG(block, dest_reg, src_reg_b);
        else
            host_x86_LEA_REG_REG(block, dest_reg, src_reg_a, src_reg_b);
    } else if (uop->imm_data < 4)
        host_x86_LEA_REG_REG_SHIFT(block, dest_reg, src_reg_a, src_reg_b, uop->imm_data);
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_ADD_LSHIFT - shift out of range %i\n", uop->imm_data);
#    endif
    return 0;
}

static int
codegen_LEA_SIB(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int base_reg  = ir_reg_is_invalid(uop->src_reg_a) ? -1 : HOST_REG_GET(uop->src_reg_a_real);
    int index_reg = HOST_REG_GET(uop->src_reg_b_real);
    int scale     = (int) ((uop->type >> UOP_SIB_SCALE_SHIFT) & 3);

    host_x86_LEA_REG_REG_SHIFT_OFFSET(block, dest_reg, base_reg, index_reg, scale, (int32_t) uop->imm_data);
    return 0;
}

static int
codegen_IMUL(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        if (dest_reg == src_reg_a) {
            host_x86_IMUL32_REG_REG(block, dest_reg, src_reg_b);
        } else if (dest_reg == src_reg_b) {
            host_x86_IMUL32_REG_REG(block, dest_reg, src_reg_a);
        } else {
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
            host_x86_IMUL32_REG_REG(block, dest_reg, src_reg_b);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("IMUL %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_IMUL_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_IMUL32_REG_REG_IMM(block, dest_reg, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("IMUL_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_MULUH(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
#    ifdef RECOMPILER_DEBUG
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b))
        fatal("MULUH %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif

    host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_a);
    host_x86_MOV32_REG_REG(block, REG_ESI, src_reg_b);
    host_x86_IMUL64_REG_REG(block, REG_RCX, REG_RSI);
    host_x86_SHR64_IMM(block, REG_RCX, 32);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);
    return 0;
}

static int
codegen_MULSH(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
#    ifdef RECOMPILER_DEBUG
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b))
        fatal("MULSH %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif

    host_x86_MOVSXD_REG64_REG32(block, REG_RCX, src_reg_a);
    host_x86_MOVSXD_REG64_REG32(block, REG_RSI, src_reg_b);
    host_x86_IMUL64_REG_REG(block, REG_RCX, REG_RSI);
    host_x86_SHR64_IMM(block, REG_RCX, 32);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);
    return 0;
}

static int
codegen_IDIV(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b = HOST_REG_GET(uop->src_reg_b_real);
    int src_reg_c = HOST_REG_GET(uop->src_reg_c_real);
    int width     = (int) uop->imm_data;
#    ifdef RECOMPILER_DEBUG
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);
    int src_size_c = IREG_GET_SIZE(uop->src_reg_c_real);

    if (!REG_IS_L(dest_size) || !REG_IS_L(src_size_a) || !REG_IS_L(src_size_b) || !REG_IS_L(src_size_c))
        fatal("IDIV %02x %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real, uop->src_reg_c_real);
#    endif

    if (width == 8) {
        host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_c);
        host_x86_TEST32_REG(block, REG_ECX, REG_ECX);
        host_x86_JZ(block, codegen_de_rout);

        host_x86_MOV32_REG_REG(block, REG_ESI, src_reg_a);
        host_x86_PUSH(block, REG_RAX);
        host_x86_PUSH(block, REG_RDX);
        host_x86_MOV32_REG_REG(block, REG_EAX, REG_ESI);
        host_x86_CDQ(block);
        host_x86_IDIV32_REG(block, REG_ECX);
        host_x86_MOV32_REG_REG(block, REG_ESI, REG_EAX);
        host_x86_MOV32_REG_REG(block, REG_EDI, REG_EDX);
        host_x86_POP(block, REG_RDX);
        host_x86_POP(block, REG_RAX);

        host_x86_MOV32_REG_REG(block, REG_ECX, REG_ESI);
        host_x86_SHL32_IMM(block, REG_ECX, 24);
        host_x86_SAR32_IMM(block, REG_ECX, 24);
        host_x86_CMP32_REG_REG(block, REG_ESI, REG_ECX);
        host_x86_JNZ(block, codegen_de_rout);

        host_x86_AND32_REG_IMM(block, REG_ESI, 0xff);
        host_x86_AND32_REG_IMM(block, REG_EDI, 0xff);
        host_x86_SHL32_IMM(block, REG_EDI, 8);
        host_x86_OR32_REG_REG(block, REG_ESI, REG_EDI);
        host_x86_MOV32_REG_REG(block, dest_reg, REG_ESI);
        return 0;
    }

    if (width == 16) {
        host_x86_MOVSXD_REG64_REG32(block, REG_RCX, src_reg_c);
        host_x86_TEST64_REG(block, REG_RCX, REG_RCX);
        host_x86_JZ(block, codegen_de_rout);

        host_x86_MOV32_REG_REG(block, REG_EDI, src_reg_b);
        host_x86_SHL32_IMM(block, REG_EDI, 16);
        host_x86_MOVZX_REG_32_16(block, REG_ESI, src_reg_a);
        host_x86_OR32_REG_REG(block, REG_EDI, REG_ESI);
        host_x86_MOVSXD_REG64_REG32(block, REG_RDI, REG_EDI);

        host_x86_PUSH(block, REG_RAX);
        host_x86_PUSH(block, REG_RDX);
        host_x86_MOV64_REG_REG(block, REG_RAX, REG_RDI);
        host_x86_CQO(block);
        host_x86_IDIV64_REG(block, REG_RCX);
        host_x86_MOV64_REG_REG(block, REG_RDI, REG_RAX);
        host_x86_POP(block, REG_RDX);
        host_x86_POP(block, REG_RAX);

        host_x86_MOVSX_REG_64_16(block, REG_RCX, REG_RDI);
        host_x86_CMP64_REG_REG(block, REG_RDI, REG_RCX);
        host_x86_JNZ(block, codegen_de_rout);

        host_x86_MOVZX_REG_32_16(block, dest_reg, REG_EDI);
        return 0;
    }

    if (width == 32) {
        host_x86_MOVSXD_REG64_REG32(block, REG_RCX, src_reg_c);
        host_x86_TEST64_REG(block, REG_RCX, REG_RCX);
        host_x86_JZ(block, codegen_de_rout);

        host_x86_MOV32_REG_REG(block, REG_EDI, src_reg_b);
        host_x86_SHL64_IMM(block, REG_RDI, 32);
        host_x86_MOV32_REG_REG(block, REG_ESI, src_reg_a);
        host_x86_OR64_REG_REG(block, REG_RDI, REG_RSI);

        host_x86_MOV64_REG_IMM(block, REG_RSI, 0x8000000000000000ULL);
        host_x86_CMP64_REG_REG(block, REG_RDI, REG_RSI);
        host_x86_JZ(block, codegen_de_rout);

        host_x86_PUSH(block, REG_RAX);
        host_x86_PUSH(block, REG_RDX);
        host_x86_MOV64_REG_REG(block, REG_RAX, REG_RDI);
        host_x86_CQO(block);
        host_x86_IDIV64_REG(block, REG_RCX);
        host_x86_MOV64_REG_REG(block, REG_RDI, REG_RAX);
        host_x86_POP(block, REG_RDX);
        host_x86_POP(block, REG_RAX);

        host_x86_MOVSXD_REG64_REG32(block, REG_RCX, REG_EDI);
        host_x86_CMP64_REG_REG(block, REG_RDI, REG_RCX);
        host_x86_JNZ(block, codegen_de_rout);

        host_x86_MOV32_REG_REG(block, dest_reg, REG_EDI);
        return 0;
    }

#    ifdef RECOMPILER_DEBUG
    fatal("IDIV invalid width %d\n", width);
#    endif
    return 0;
}

static int
codegen_AND(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PAND_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg == src_reg_a) {
            host_x86_AND32_REG_REG(block, dest_reg, src_reg_b);
        } else if (dest_reg == src_reg_b) {
            host_x86_AND32_REG_REG(block, dest_reg, src_reg_a);
        } else {
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
            host_x86_AND32_REG_REG(block, dest_reg, src_reg_b);
        }
        host_rflags.sub_valid   = 0;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 1;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("AND %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_AND_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_AND32_REG_IMM(block, dest_reg, uop->imm_data);
        host_rflags.sub_valid   = 0;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 1;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("AND_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_ANDN(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
#if 0
    int src_reg_a = HOST_REG_GET(uop->src_reg_a_real);
#endif
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PANDN_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ANDN %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_CALL_FUNC(codeblock_t *block, uop_t *uop)
{
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, uop->p);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);

    return 0;
}

static int
codegen_REBUILD_C(codeblock_t *block, UNUSED(uop_t *uop))
{
    host_x86_CALL(block, codegen_rebuild_c_rout);

    return 0;
}

static int
codegen_CALL_FUNC_RESULT(codeblock_t *block, uop_t *uop)
{
    int dest_reg    = HOST_REG_GET(uop->dest_reg_a_real);
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_L(dest_size))
        fatal("CALL_FUNC_RESULT %02x\n", uop->dest_reg_a_real);
#    endif
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, uop->p);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_MOV32_REG_REG(block, dest_reg, REG_EAX);

    return 0;
}

static int
codegen_CALL_INSTRUCTION_FUNC(codeblock_t *block, uop_t *uop)
{
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    if (codegen_profile_active || codegen_stats_active) {
#    if _WIN64
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
        host_x86_MOV64_REG_IMM(block, REG_RDX, (uint64_t) (uintptr_t) uop->p);
#    else
        host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
        host_x86_MOV64_REG_IMM(block, REG_RSI, (uint64_t) (uintptr_t) uop->p);
#    endif
        host_x86_CALL(block, codegen_profile_active ? (void *) codegen_profile_call_instruction_func
                                                    : (void *) codegen_stats_call_instruction_func);
    } else {
#    if _WIN64
        host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    else
        host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
#    endif
        host_x86_CALL(block, uop->p);
    }
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
    host_x86_JNZ(block, codegen_exit_rout);

    return 0;
}

static int
codegen_CMP_IMM_JZ(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JZ %02x\n", uop->src_reg_a_real);
#    endif
    host_x86_JZ(block, uop->p);

    return 0;
}

static int
codegen_CMP_IMM_JNZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        if (uop->imm_data == 0)
            host_x86_TEST32_REG(block, src_reg, src_reg);
        else
            host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JNZ_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNZ_long(block);

    return 0;
}
static int
codegen_CMP_IMM_JZ_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        if (uop->imm_data == 0)
            host_x86_TEST32_REG(block, src_reg, src_reg);
        else
            host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JZ_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JZ_long(block);

    return 0;
}

static int
codegen_CMP_IMM_JLE_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JLE_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JLE_long(block);

    return 0;
}

static int
codegen_CMP_IMM_JNLE_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_CMP32_REG_IMM(block, src_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_IMM_JNLE_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNLE_long(block);

    return 0;
}

static int
codegen_LOOP_LABEL(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
    return 0;
}

static int
codegen_LOOP_JMP(codeblock_t *block, uop_t *uop)
{
    uop_t *loop_label = (uop_t *) uop->p;
    host_x86_JMP(block, loop_label->jump_dest);

    return 0;
}

static int
codegen_CMP_JB(codeblock_t *block, uop_t *uop)
{
    int       src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int       src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int       src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int       src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);
    uint32_t *jump_p;

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JB %02x\n", uop->src_reg_a_real);
#    endif
    jump_p = host_x86_JB_long(block);
    patch_disp32(jump_p, uop->p);

    return 0;
}
static int
codegen_CMP_JNBE(codeblock_t *block, uop_t *uop)
{
    int       src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int       src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int       src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int       src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);
    uint32_t *jump_p;

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("CMP_JNBE %02x\n", uop->src_reg_a_real);
#    endif
    jump_p = host_x86_JNBE_long(block);
    patch_disp32(jump_p, uop->p);

    return 0;
}

static inline void
codegen_cmp_regs(codeblock_t *block, uop_t *uop)
{
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        host_x86_CMP32_REG_REG(block, src_reg_a, src_reg_b);
    }
#ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_cmp_regs %02x %02x\n", uop->src_reg_a_real, uop->src_reg_b_real);
#endif
}

static int
codegen_CMP_JNB_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JNB_long(block);
    return 0;
}
static int
codegen_CMP_JNBE_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JNBE_long(block);
    return 0;
}
static int
codegen_CMP_JNL_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JNL_long(block);
    return 0;
}
static int
codegen_CMP_JNLE_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JNLE_long(block);
    return 0;
}
static int
codegen_CMP_JNO_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JNO_long(block);
    return 0;
}
static int
codegen_CMP_JNZ_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JNZ_long(block);
    return 0;
}
static int
codegen_CMP_JB_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JB_long(block);
    return 0;
}
static int
codegen_CMP_JBE_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JBE_long(block);
    return 0;
}
static int
codegen_CMP_JL_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JL_long(block);
    return 0;
}
static int
codegen_CMP_JLE_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JLE_long(block);
    return 0;
}
static int
codegen_CMP_JO_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JO_long(block);
    return 0;
}
static int
codegen_CMP_JZ_DEST(codeblock_t *block, uop_t *uop)
{
    codegen_cmp_regs(block, uop);
    uop->p = host_x86_JZ_long(block);
    return 0;
}

static int
codegen_JMP_DEST(codeblock_t *block, uop_t *uop)
{
    uop->p = host_x86_JMP_long(block);

    return 0;
}

static int
codegen_FABS(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        if (dest_reg != src_reg_a)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
        /* Build 0x7fffffffffffffff mask entirely in SSE domain to clear sign bit. */
        host_x86_PCMPEQD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        host_x86_PSRLQ_XREG_IMM(block, REG_XMM_TEMP, 1);
        host_x86_PAND_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FABS %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FCHS(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        if (dest_reg != src_reg_a)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg_a);
        /* Build 0x8000000000000000 mask in SSE domain, avoiding GPR->XMM transfer stalls. */
        host_x86_PCMPEQD_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        host_x86_PSLLQ_XREG_IMM(block, REG_XMM_TEMP, 63);
        host_x86_PXOR_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FCHS %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FSQRT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        host_x86_SQRTSD_XREG_XREG(block, dest_reg, src_reg_a);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FSQRT %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FROUND_S(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a)) {
        /* Break false upper-lane dependency on REG_XMM_TEMP before scalar CVTSD2SS. */
        host_x86_PXOR_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        host_x86_CVTSD2SS_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_CVTSS2SD_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FROUND_S %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_FRNDINT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && host_has_sse41) {
        /* Read block->status: a block-ending FLDCW/FLDENV/FRSTOR runs during decode before IR compile. */
        int rc = (block->status & CPU_STATUS_FPU_RC_MASK) >> CPU_STATUS_FPU_RC_SHIFT;
        host_x86_ROUNDSD_XREG_XREG(block, dest_reg, src_reg_a, rc | 0x08);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FRNDINT %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static void
emit_fcom_flags(codeblock_t *block, int dest_reg, int src_reg_a, int src_reg_b)
{
    /* Translate COMISD EFLAGS (ZF=C3@14, PF=C2@10, CF=C0@8) into FPU SW bits
       without LAHF partial-register stalls or EAX save/restore dependencies. */
    host_x86_XOR32_REG_REG(block, dest_reg, dest_reg);
    host_x86_XOR32_REG_REG(block, REG_ECX, REG_ECX);
    host_x86_XOR32_REG_REG(block, REG_ESI, REG_ESI);
    host_x86_COMISD_XREG_XREG(block, src_reg_a, src_reg_b);
    host_x86_SETcc_REG(block, COND_B, dest_reg);
    host_x86_SETcc_REG(block, COND_P, REG_ECX);
    host_x86_SETcc_REG(block, COND_E, REG_ESI);
    host_x86_LEA_REG_REG_SHIFT(block, dest_reg, dest_reg, REG_ECX, 2);
    host_x86_SHL32_IMM(block, REG_ESI, 6);
    host_x86_OR32_REG_REG(block, dest_reg, REG_ESI);
    host_x86_SHL32_IMM(block, dest_reg, 8);
}
static int
codegen_FTST(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_D(src_size_a)) {
        host_x86_PXOR_XREG_XREG(block, REG_XMM_TEMP, REG_XMM_TEMP);
        emit_fcom_flags(block, dest_reg, src_reg_a, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FTST %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_FADD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b) && dest_reg == src_reg_a) {
        if (block->status & CPU_STATUS_FPU_RC_MASK) {
            /* Match interpreter DO_FADD non-nearest RC without touching host MXCSR for RC==0. */
            host_x86_LDMXCSR(block, &cpu_state.new_fp_control);
            host_x86_ADDSD_XREG_XREG(block, dest_reg, src_reg_b);
            host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
        } else {
            host_x86_ADDSD_XREG_XREG(block, dest_reg, src_reg_b);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FADD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FCOM(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        emit_fcom_flags(block, dest_reg, src_reg_a, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FCOM %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FDIV(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b) && dest_reg == src_reg_a) {
        host_x86_DIVSD_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_DIVSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FDIV %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FMUL(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b) && dest_reg == src_reg_a) {
        host_x86_MULSD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FMUL %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_FSUB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b) && dest_reg == src_reg_a) {
        host_x86_SUBSD_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_D(dest_size) && REG_IS_D(src_size_a) && REG_IS_D(src_size_b)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_SUBSD_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("codegen_FSUB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_FP_ENTER(codeblock_t *block, uop_t *uop)
{
    int       cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
    uint32_t *branch_offset;

    host_x86_MOV32_REG_ABS(block, REG_ECX, &cr0);
    host_x86_TEST32_REG_IMM(block, REG_ECX, 0xc);
    branch_offset = host_x86_JZ_long(block);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.oldpc, uop->imm_data);
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_ECX, 7);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDI, 7);
#    endif
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, x86_int);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_JMP(block, codegen_exit_rout);
    patch_disp32(branch_offset, &block_write_data[block_pos]);

    return 0;
}
static int
codegen_MMX_ENTER(codeblock_t *block, uop_t *uop)
{
    int       cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
    uint32_t *branch_offset;

    host_x86_MOV32_REG_ABS(block, REG_ECX, &cr0);
    host_x86_TEST32_REG_IMM(block, REG_ECX, 0xc);
    branch_offset = host_x86_JZ_long(block);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.oldpc, uop->imm_data);
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_ECX, 7);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDI, 7);
#    endif
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, x86_int);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_JMP(block, codegen_exit_rout);
    patch_disp32(branch_offset, &block_write_data[block_pos]);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.tag[0], 0x01010101);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.tag[4], 0x01010101);
    host_x86_MOV32_ABS_IMM(block, &cpu_state.TOP, 0);
    host_x86_MOV8_ABS_IMM(block, &cpu_state.ismmx, 1);

    return 0;
}

static int
codegen_JMP(codeblock_t *block, uop_t *uop)
{
    host_x86_JMP(block, uop->p);

    return 0;
}

static void
emit_exit_event_checks(codeblock_t *block, uint8_t **out_jle, uint8_t **out_jne, uint8_t **out_jnz_irq)
{
    _Static_assert(offsetof(cpu_state_t, exit_request) + 4 <= 256 &&
                   offsetof(cpu_state_t, flags) + 2 <= 256 &&
                   offsetof(cpu_state_t, pic_int_pending) + 1 <= 256 &&
                   offsetof(cpu_state_t, pc) + 4 <= 256 &&
                   offsetof(cpu_state_t, MM[7]) + 8 <= 256,
                   "Hot exit/MM fields must stay within RBP+disp8 window");
    _Static_assert(I_FLAG == 0x200, "emit_exit_event_checks assumes I_FLAG == 0x200");

    /* 1. Cycle check: */
    host_x86_CMP32_REG_IMM(block, REG_R14, 0);
    *out_jle = host_x86_JLE_short(block);

    /* 2. Asynchronous event check (NMI, SMI, trap flag, reset, abrt, halt/flush/cwp, etc.): */
    int exit_disp = (int) offsetof(cpu_state_t, exit_request) - 128;
    host_x86_CMP32_BASE_OFFSET_IMM(block, REG_RBP, exit_disp, 0);
    *out_jne = host_x86_JNZ_short(block);

    /* 3. Branch-compact hardware IRQ check: pic_int_pending is 0 or 1, so (pending << 9)
       matches I_FLAG (0x200) at full 16-bit width against cpu_state.flags (matching its stores). */
    int int_pending_disp = (int) offsetof(cpu_state_t, pic_int_pending) - 128;
    int flags_disp       = (int) offsetof(cpu_state_t, flags) - 128;
    host_x86_MOVZX_REG_BASE_OFFSET_32_8(block, REG_EAX, REG_RBP, int_pending_disp);
    host_x86_SHL32_IMM(block, REG_EAX, 9);
    host_x86_TEST16_BASE_OFFSET_REG(block, REG_RBP, flags_disp, REG_EAX);
    *out_jnz_irq = host_x86_JNZ_short(block);
}

static int
codegen_EXIT_BLOCK(codeblock_t *block, uop_t *uop)
{
    int      exit_idx  = uop->imm_data;
    uint32_t target_pc = uop->pc;
    int      pc_disp   = (int) offsetof(cpu_state_t, pc) - 128;

    block->links[exit_idx].target_pc = target_pc;

    codegen_alloc_bytes(block, 192);

    uint8_t *jle_disp, *jne_disp, *jnz_irq;
    emit_exit_event_checks(block, &jle_disp, &jne_disp, &jnz_irq);

    /* 4. Direct branch instruction (patched to target_block->direct_entry_pos when linked): */
    uint8_t *proceed_link = &block_write_data[block_pos];
    block->links[exit_idx].jmp_disp_ptr = host_x86_JMP_long(block);

    /* 5. Unlinked stub: sink cpu_state.pc store off the direct-linked fast path.
       A patchable rel32 JMP (initially fall-through disp=0) allows codegen_route_exit_to_dispatch
       and codegen_unpatch_all_links to toggle routing to codegen_dispatch_stub cleanly. */
    uint8_t *unlinked_stub = &block_write_data[block_pos];
    block->links[exit_idx].unlinked_target = unlinked_stub;
    patch_disp32(block->links[exit_idx].jmp_disp_ptr, unlinked_stub);

    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, pc_disp, target_pc);
    block->links[exit_idx].dispatch_jmp_disp_ptr = host_x86_JMP_long(block);
    patch_disp32(block->links[exit_idx].dispatch_jmp_disp_ptr, &block_write_data[block_pos]);
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, (int) offsetof(cpu_state_t, last_block_nr) - 128, get_block_nr(block));
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, (int) offsetof(cpu_state_t, last_exit_idx) - 128, exit_idx);
    host_x86_JMP(block, codegen_exit_rout);

    /* 6. Event handling stub: materialize target_pc before codegen_event_stub in case
       it cold-exits to C or replenishes and returns to an unlinked/dispatch exit. */
    uint8_t *event_stub_target = &block_write_data[block_pos];
    *jle_disp = (uint8_t) ((uintptr_t) event_stub_target - (uintptr_t) (jle_disp + 1));
    *jne_disp = (uint8_t) ((uintptr_t) event_stub_target - (uintptr_t) (jne_disp + 1));
    *jnz_irq  = (uint8_t) ((uintptr_t) event_stub_target - (uintptr_t) (jnz_irq + 1));

    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, pc_disp, target_pc);
    host_x86_CALL(block, codegen_event_stub);
    host_x86_JMP(block, proceed_link);

    return 0;
}

static int
codegen_EXIT_BLOCK_RET(codeblock_t *block, UNUSED(uop_t *uop))
{
    block->links[0].target_pc    = BLOCK_PC_INVALID;
    block->links[0].target_block = BLOCK_INVALID;
    block->links[1].target_pc    = BLOCK_PC_INVALID;
    block->links[1].target_block = BLOCK_INVALID;

    codegen_alloc_bytes(block, 224);

    /* 1. Shared cycle / async event / IRQ checks before dual-slot return target matching: */
    uint8_t *jle_disp, *jne_disp, *jnz_irq;
    emit_exit_event_checks(block, &jle_disp, &jne_disp, &jnz_irq);

    /* 2. Dual-slot polymorphic direct RET prediction (links[0] primary, links[1] secondary): */
    uint8_t *ret_dispatch_pc = &block_write_data[block_pos];
    int      pc_disp         = (int) offsetof(cpu_state_t, pc) - 128;
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_EAX, REG_RBP, pc_disp);
    block->links[0].target_pc_imm_ptr = host_x86_CMP32_REG_IMM32(block, REG_EAX, BLOCK_PC_INVALID);
    uint8_t *miss_slot0 = host_x86_JNZ_short(block);
    block->links[0].jmp_disp_ptr = host_x86_JMP_long(block);

    uint8_t *check_slot1 = &block_write_data[block_pos];
    *miss_slot0 = (uint8_t) ((uintptr_t) check_slot1 - (uintptr_t) (miss_slot0 + 1));
    block->links[1].target_pc_imm_ptr = host_x86_CMP32_REG_IMM32(block, REG_EAX, BLOCK_PC_INVALID);
    uint32_t *miss_ret_disp32 = host_x86_JNZ_long(block);
    block->ret_miss_disp_off   = (int32_t) ((uintptr_t) miss_ret_disp32 - (uintptr_t) block->links[1].target_pc_imm_ptr);
    block->links[1].jmp_disp_ptr = host_x86_JMP_long(block);

    /* 3. Event handling stub (placed right after slot 1 so short Jcc checks stay within +-127B): */
    uint8_t *event_stub_target = &block_write_data[block_pos];
    *jle_disp = (uint8_t) ((uintptr_t) event_stub_target - (uintptr_t) (jle_disp + 1));
    *jne_disp = (uint8_t) ((uintptr_t) event_stub_target - (uintptr_t) (jne_disp + 1));
    *jnz_irq  = (uint8_t) ((uintptr_t) event_stub_target - (uintptr_t) (jnz_irq + 1));

    host_x86_CALL(block, codegen_event_stub);
    host_x86_JMP(block, ret_dispatch_pc);

    /* 4. Unlinked / miss stubs for Slot 0 and Slot 1: */
    uint8_t *unlinked_0 = &block_write_data[block_pos];
    block->links[0].unlinked_target = unlinked_0;
    patch_disp32(block->links[0].jmp_disp_ptr, unlinked_0);
    patch_disp32(miss_ret_disp32, unlinked_0);
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, (int) offsetof(cpu_state_t, last_block_nr) - 128, get_block_nr(block));
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, (int) offsetof(cpu_state_t, last_exit_idx) - 128, 0);
    host_x86_JMP(block, codegen_exit_rout);

    uint8_t *unlinked_1 = &block_write_data[block_pos];
    block->links[1].unlinked_target = unlinked_1;
    patch_disp32(block->links[1].jmp_disp_ptr, unlinked_1);
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, (int) offsetof(cpu_state_t, last_block_nr) - 128, get_block_nr(block));
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, (int) offsetof(cpu_state_t, last_exit_idx) - 128, 1);
    host_x86_JMP(block, codegen_exit_rout);

    return 0;
}

static int
codegen_LOAD_FUNC_ARG0(codeblock_t *block, uop_t *uop)
{
    int src_reg = HOST_REG_GET(uop->src_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    if (!REG_IS_L(src_size))
        fatal("LOAD_FUNC_ARG0 %02x\n", uop->src_reg_a_real);
#    endif
#    if _WIN64
    host_x86_MOV32_REG_REG(block, REG_ECX, src_reg);
#    else
    host_x86_MOV32_REG_REG(block, REG_EDI, src_reg);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG1(codeblock_t *block, uop_t *uop)
{
    int src_reg = HOST_REG_GET(uop->src_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    if (!REG_IS_L(src_size))
        fatal("LOAD_FUNC_ARG1 %02x\n", uop->src_reg_a_real);
#    endif
#    if _WIN64
    host_x86_MOV32_REG_REG(block, REG_EDX, src_reg);
#    else
    host_x86_MOV32_REG_REG(block, REG_ESI, src_reg);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG2(codeblock_t *block, uop_t *uop)
{
    int src_reg = HOST_REG_GET(uop->src_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    if (!REG_IS_L(src_size))
        fatal("LOAD_FUNC_ARG2 %02x\n", uop->src_reg_a_real);
#    endif
#    if _WIN64
    host_x86_MOV32_REG_REG(block, REG_R8, src_reg);
#    else
    host_x86_MOV32_REG_REG(block, REG_EDX, src_reg);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG3(codeblock_t *block, uop_t *uop)
{
    int src_reg = HOST_REG_GET(uop->src_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    if (!REG_IS_L(src_size))
        fatal("LOAD_FUNC_ARG3 %02x\n", uop->src_reg_a_real);
#    endif
#    if _WIN64
    host_x86_MOV32_REG_REG(block, REG_R9, src_reg);
#    else
    host_x86_MOV32_REG_REG(block, REG_ECX, src_reg);
#    endif
    return 0;
}

static int
codegen_LOAD_FUNC_ARG0_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDI, uop->imm_data);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG1_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_EDX, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_ESI, uop->imm_data);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG2_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_R8, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_EDX, uop->imm_data);
#    endif
    return 0;
}
static int
codegen_LOAD_FUNC_ARG3_IMM(codeblock_t *block, uop_t *uop)
{
#    if _WIN64
    host_x86_MOV32_REG_IMM(block, REG_R9, uop->imm_data);
#    else
    host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
#    endif
    return 0;
}

static int
codegen_LOAD_SEG(codeblock_t *block, uop_t *uop)
{
    int cycles_disp = (int) offsetof(cpu_state_t, _cycles) - 128;
    int src_reg     = HOST_REG_GET(uop->src_reg_a_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);
    if (!REG_IS_L(src_size))
        fatal("LOAD_SEG %02x %p\n", uop->src_reg_a_real, uop->p);
#    endif
#    if _WIN64
    host_x86_MOVZX_REG_32_16(block, REG_ECX, src_reg);
    host_x86_MOV64_REG_IMM(block, REG_EDX, (uint64_t) uop->p);
#    else
    host_x86_MOVZX_REG_32_16(block, REG_EDI, src_reg);
    host_x86_MOV64_REG_IMM(block, REG_ESI, (uint64_t) uop->p);
#    endif
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, cycles_disp, REG_R14);
    host_x86_CALL(block, (void *) loadseg);
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_R14, REG_RBP, cycles_disp);
    host_x86_TEST32_REG(block, REG_EAX, REG_EAX);
    host_x86_JNZ(block, codegen_exit_rout);

    return 0;
}

#define MAX_MEM_SLOWPATHS    1024
#define MAX_MEM_COLD_FLUSHES (CODEGEN_HOST_REGS + CODEGEN_HOST_FP_REGS)

enum {
    MEM_OP_B = 0,
    MEM_OP_W,
    MEM_OP_L,
    MEM_OP_Q,
    MEM_OP_SINGLE,
    MEM_OP_DOUBLE
};

static inline int
mem_op_kind_from_int_size(int size)
{
    if (REG_IS_B(size))
        return MEM_OP_B;
    if (REG_IS_W(size))
        return MEM_OP_W;
    if (REG_IS_Q(size))
        return MEM_OP_Q;
    return MEM_OP_L;
}

typedef struct mem_cold_flush_t {
    void   *p;
    uint8_t kind;
    uint8_t host_reg;
    uint8_t st_idx;
} mem_cold_flush_t;

typedef struct mem_slowpath_stub_t {
    uint8_t          is_load;       /* 1 for load, 0 for store */
    uint8_t          is_imm;        /* 1 for immediate integer store */
    uint8_t          flush_count;   /* deferred cpu_state flushes for this barrier */
    uint16_t         live_xmm_mask; /* caller-saved XMM1..15 live across the slowpath call */
    uint16_t         live_gpr_mask; /* caller-saved GPRs (RAX,RDX,R8..R11) live across the slowpath call */
    int              mem_kind;      /* MEM_OP_* */
    int              dest_reg;      /* destination host reg (load) or src reg (store) */
    uint32_t         imm_val;       /* immediate value when is_imm != 0 */
    uint32_t         oldpc;         /* guest instruction PC for fault materialization */
    uint32_t        *branch_offset;
    uint8_t         *resume_target;
    mem_cold_flush_t flushes[MAX_MEM_COLD_FLUSHES];
} mem_slowpath_stub_t;

static mem_slowpath_stub_t mem_slowpath_stubs[MAX_MEM_SLOWPATHS];
static int                 mem_slowpath_count = 0;

static mem_cold_flush_t pending_cold_flushes[MAX_MEM_COLD_FLUSHES];
static int              pending_cold_flush_count = 0;

void
codegen_mem_cold_flush_reset(void)
{
    pending_cold_flush_count = 0;
}

void
codegen_mem_cold_flush_add(void *p, int kind, int host_reg, int st_idx)
{
    if (pending_cold_flush_count >= MAX_MEM_COLD_FLUSHES)
        fatal("codegen_mem_cold_flush_add: exceeded MAX_MEM_COLD_FLUSHES (%d)\n", MAX_MEM_COLD_FLUSHES);

    mem_cold_flush_t *f = &pending_cold_flushes[pending_cold_flush_count++];
    f->p        = p;
    f->kind     = (uint8_t) kind;
    f->host_reg = (uint8_t) host_reg;
    f->st_idx   = (uint8_t) st_idx;
}

void
codegen_mem_slowpath_reset(void)
{
    mem_slowpath_count       = 0;
    pending_cold_flush_count = 0;
}

static void
codegen_mem_record_slowpath(uint8_t is_load, int dest_reg, int mem_kind,
                            uint8_t is_imm, uint32_t imm_val,
                            uint32_t oldpc, uint32_t *branch_offset,
                            uint8_t *resume_target)
{
    if (mem_slowpath_count >= MAX_MEM_SLOWPATHS) {
        fatal("codegen_mem_record_slowpath: exceeded MAX_MEM_SLOWPATHS (%d)\n", MAX_MEM_SLOWPATHS);
    }

    mem_slowpath_stub_t *stub = &mem_slowpath_stubs[mem_slowpath_count++];
    uint16_t live_xmm_mask = codegen_reg_get_live_xmm_mask();
    uint16_t live_gpr_mask = codegen_reg_get_live_gpr_mask();
    if (is_load) {
        if (mem_kind >= MEM_OP_Q && dest_reg >= 1 && dest_reg <= 15)
            live_xmm_mask &= (uint16_t) ~(1u << dest_reg);
        else if (mem_kind < MEM_OP_Q && dest_reg >= 0 && dest_reg <= 15)
            live_gpr_mask &= (uint16_t) ~(1u << dest_reg);
    }

    stub->is_load           = is_load;
    stub->is_imm            = is_imm;
    stub->live_xmm_mask     = live_xmm_mask;
    stub->live_gpr_mask     = live_gpr_mask;
    stub->mem_kind          = mem_kind;
    stub->dest_reg          = dest_reg;
    stub->imm_val           = imm_val;
    stub->oldpc             = oldpc;
    stub->branch_offset     = branch_offset;
    stub->resume_target     = resume_target;
    stub->flush_count       = (uint8_t) pending_cold_flush_count;
    for (int i = 0; i < pending_cold_flush_count; i++)
        stub->flushes[i] = pending_cold_flushes[i];
    pending_cold_flush_count = 0;
}

static void codegen_mem_emit_cold_flushes(codeblock_t *block, const mem_slowpath_stub_t *stub);

void
codegen_mem_emit_slowpaths(codeblock_t *block)
{
    static const int volatile_gprs[6] = { REG_RAX, REG_RDX, REG_R8, REG_R9, REG_R10, REG_R11 };

    for (int i = 0; i < mem_slowpath_count; i++) {
        mem_slowpath_stub_t *stub          = &mem_slowpath_stubs[i];
        uint16_t             live_xmm_mask = stub->live_xmm_mask;
        uint16_t             live_gpr_mask = stub->live_gpr_mask;
        int                  gpr_regs[6];
        int                  n_gpr = 0;
        int                  xmm_regs[15];
        int                  n_xmm = 0;

        for (int g = 0; g < 6; g++) {
            int r = volatile_gprs[g];
            if (live_gpr_mask & (1u << r))
                gpr_regs[n_gpr++] = r;
        }
        for (int r = 1; r <= 15; r++) {
            if (live_xmm_mask & (1u << r))
                xmm_regs[n_xmm++] = r;
        }

        int gpr_bytes  = ((n_gpr * 8) + 15) & ~15;
        int save_bytes = gpr_bytes + n_xmm * 16;

        codegen_alloc_bytes(block, 128 + (int) stub->flush_count * 24 +
                            (n_gpr ? (16 + n_gpr * 14) : 0) +
                            (n_xmm ? (16 + n_xmm * 20) : 0));

        uint8_t *stub_target = &block_write_data[block_pos];
        patch_disp32(stub->branch_offset, stub_target);

        codegen_mem_emit_cold_flushes(block, stub);

        int oldpc_disp = (int) offsetof(cpu_state_t, oldpc) - 128;
        host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RBP, oldpc_disp, stub->oldpc);

        if (!stub->is_load) {
            if (stub->mem_kind <= MEM_OP_L) {
                if (stub->is_imm)
                    host_x86_MOV32_REG_IMM(block, REG_ECX, stub->imm_val);
                else
                    host_x86_MOV32_REG_REG(block, REG_ECX, stub->dest_reg);
            } else if (stub->mem_kind == MEM_OP_DOUBLE || stub->mem_kind == MEM_OP_Q) {
                if (stub->dest_reg != REG_XMM_TEMP)
                    host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, stub->dest_reg);
            }
        }

        if (save_bytes > 0) {
            host_x86_SUB64_REG_IMM(block, REG_RSP, save_bytes);
            for (int g = 0; g < n_gpr; g++)
                host_x86_MOV64_BASE_OFFSET_REG(block, REG_RSP, g * 8, gpr_regs[g]);
            for (int x = 0; x < n_xmm; x++)
                host_x86_MOVDQU_BASE_OFFSET_XREG(block, REG_RSP, gpr_bytes + x * 16, xmm_regs[x]);
        }

        if (stub->is_load) {
            switch (stub->mem_kind) {
                case MEM_OP_B:
                    host_x86_CALL(block, codegen_mem_load_byte);
                    break;
                case MEM_OP_W:
                    host_x86_CALL(block, codegen_mem_load_word);
                    break;
                case MEM_OP_L:
                    host_x86_CALL(block, codegen_mem_load_long);
                    break;
                case MEM_OP_Q:
                    host_x86_CALL(block, codegen_mem_load_quad);
                    break;
                case MEM_OP_SINGLE:
                    host_x86_CALL(block, codegen_mem_load_single);
                    break;
                case MEM_OP_DOUBLE:
                    host_x86_CALL(block, codegen_mem_load_double);
                    break;
            }
        } else {
            switch (stub->mem_kind) {
                case MEM_OP_B:
                    host_x86_CALL(block, codegen_mem_store_byte);
                    break;
                case MEM_OP_W:
                    host_x86_CALL(block, codegen_mem_store_word);
                    break;
                case MEM_OP_L:
                    host_x86_CALL(block, codegen_mem_store_long);
                    break;
                case MEM_OP_Q:
                    host_x86_CALL(block, codegen_mem_store_quad);
                    break;
                case MEM_OP_SINGLE:
                    host_x86_CALL(block, codegen_mem_store_single);
                    break;
                case MEM_OP_DOUBLE:
                    host_x86_CALL(block, codegen_mem_store_double);
                    break;
            }
        }

        /* Restore live GPRs/XMMs and RSP before abrt check so codegen_exit_rout
           unwinds the unmodified block stack frame cleanly on faults. */
        if (save_bytes > 0) {
            for (int g = 0; g < n_gpr; g++)
                host_x86_MOV64_REG_BASE_OFFSET(block, gpr_regs[g], REG_RSP, g * 8);
            for (int x = 0; x < n_xmm; x++)
                host_x86_MOVDQU_XREG_BASE_OFFSET(block, xmm_regs[x], REG_RSP, gpr_bytes + x * 16);
            host_x86_ADD64_REG_IMM(block, REG_RSP, save_bytes);
        }

        host_x86_TEST32_REG(block, REG_ESI, REG_ESI);
        host_x86_JNZ(block, codegen_exit_rout);

        if (stub->is_load) {
            if (stub->mem_kind >= MEM_OP_Q) {
                if (stub->dest_reg != REG_XMM_TEMP)
                    host_x86_MOVQ_XREG_XREG(block, stub->dest_reg, REG_XMM_TEMP);
            } else if (stub->dest_reg != REG_ECX) {
                host_x86_MOV32_REG_REG(block, stub->dest_reg, REG_ECX);
            }
        }

        host_x86_JMP(block, stub->resume_target);
    }

    mem_slowpath_count = 0;
}

static int
mem_op_span(int mem_kind)
{
    if (mem_kind == MEM_OP_W)
        return 1;
    if (mem_kind == MEM_OP_L || mem_kind == MEM_OP_SINGLE)
        return 3;
    if (mem_kind == MEM_OP_Q || mem_kind == MEM_OP_DOUBLE)
        return 7;
    return 0;
}

/* Emit inline soft-TLB lookup folded with branchless page-cross detection so
   each fast-path memory access consumes only one JZ_long BTB entry. */
static uint32_t *
codegen_mem_emit_tlb_lookup_and_check(codeblock_t *block, int is_load, int mem_kind, int cross_reg)
{
    int span = mem_op_span(mem_kind);

    host_x86_MOV32_REG_REG(block, REG_EDI, REG_ESI);
    host_x86_SHR32_IMM(block, REG_EDI, 12);
    if (is_load) {
        host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RDI, REG_R12, REG_RDI, 3);
    } else {
        intptr_t write_offset = (intptr_t) writelookup2 - (intptr_t) readlookup2;
        if (write_offset >= INT32_MIN && write_offset <= INT32_MAX) {
            host_x86_MOV64_REG_BASE_INDEX_SHIFT_OFFSET(block, REG_RDI, REG_R12, REG_RDI, 3, (int32_t) write_offset);
        } else {
            host_x86_MOV64_REG_IMM(block, cross_reg, (uint64_t) (uintptr_t) writelookup2);
            host_x86_MOV64_REG_BASE_INDEX_SHIFT(block, REG_RDI, cross_reg, REG_RDI, 3);
        }
    }

    if (span) {
        host_x86_MOV32_REG_REG(block, cross_reg, REG_ESI);
        host_x86_SHL32_IMM(block, cross_reg, 20);
        host_x86_ADD32_REG_IMM(block, cross_reg, (uint32_t) span << 20);
        host_x86_SBB64_REG_REG(block, cross_reg, cross_reg);
        host_x86_OR64_REG_REG(block, REG_RDI, cross_reg);
    }

    host_x86_CMP64_REG_IMM(block, REG_RDI, (uint64_t) -1);
    return host_x86_JZ_long(block);
}

static void
codegen_mem_load_fastpath(codeblock_t *block, uop_t *uop, int dest_reg, int mem_kind)
{
    uint32_t *branch_offset;

    /* Ensure entire inlined load sequence fits contiguously in the current block */
    codegen_alloc_bytes(block, 80);

    branch_offset = codegen_mem_emit_tlb_lookup_and_check(block, 1, mem_kind, REG_ECX);

    switch (mem_kind) {
        case MEM_OP_B:
            host_x86_MOVZX_BASE_INDEX_32_8(block, dest_reg, REG_RDI, REG_RSI);
            break;
        case MEM_OP_W:
            host_x86_MOVZX_BASE_INDEX_32_16(block, dest_reg, REG_RDI, REG_RSI);
            break;
        case MEM_OP_L:
            host_x86_MOV32_REG_BASE_INDEX(block, dest_reg, REG_RDI, REG_RSI);
            break;
        case MEM_OP_SINGLE:
            host_x86_CVTSS2SD_XREG_BASE_INDEX(block, dest_reg, REG_RDI, REG_RSI);
            break;
        case MEM_OP_Q:
        case MEM_OP_DOUBLE:
            host_x86_MOVQ_XREG_BASE_INDEX(block, dest_reg, REG_RDI, REG_RSI);
            break;
    }

    uint8_t *resume_target = &block_write_data[block_pos];
    codegen_mem_record_slowpath(1, dest_reg, mem_kind, 0, 0, uop->pc, branch_offset, resume_target);
}

static inline void
codegen_mem_emit_abs_addr(codeblock_t *block, const uop_t *uop)
{
    if (ir_reg_is_invalid(uop->src_reg_a))
        host_x86_MOV32_REG_IMM(block, REG_ESI, uop->imm_data);
    else
        host_x86_LEA_REG_IMM(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real), uop->imm_data);
}

static inline void
codegen_mem_emit_reg_addr(codeblock_t *block, const uop_t *uop, int addr_reg, uint32_t offset)
{
    if (ir_reg_is_invalid(uop->src_reg_a)) {
        host_x86_LEA_REG_IMM(block, REG_ESI, addr_reg, offset);
        return;
    }
    host_x86_LEA_REG_REG_SHIFT_OFFSET(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real), addr_reg, 0, (int32_t) offset);
}

static int
codegen_MEM_LOAD_ABS(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = uop_mem_size_from_type(uop->type, uop->dest_reg_a_real);

    codegen_mem_emit_abs_addr(block, uop);
    codegen_mem_load_fastpath(block, uop, dest_reg, mem_op_kind_from_int_size(dest_size));

    return 0;
}
static int
codegen_MEM_LOAD_REG(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int addr_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = uop_mem_size_from_type(uop->type, uop->dest_reg_a_real);

    if (uop->imm_data && uop->is_a16) {
        host_x86_LEA_REG_IMM(block, REG_ESI, addr_reg, uop->imm_data);
        host_x86_AND32_REG_IMM(block, REG_ESI, 0x0000ffff);
        if (!ir_reg_is_invalid(uop->src_reg_a))
            host_x86_ADD32_REG_REG(block, REG_ESI, HOST_REG_GET(uop->src_reg_a_real));
    } else {
        codegen_mem_emit_reg_addr(block, uop, addr_reg, uop->imm_data);
    }
    codegen_mem_load_fastpath(block, uop, dest_reg, mem_op_kind_from_int_size(dest_size));

    return 0;
}
static int
codegen_MEM_LOAD_SINGLE(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_D(dest_size))
        fatal("MEM_LOAD_SINGLE - %02x\n", uop->dest_reg_a_real);
#    endif
    codegen_mem_emit_reg_addr(block, uop, addr_reg, uop->imm_data);
    codegen_mem_load_fastpath(block, uop, dest_reg, MEM_OP_SINGLE);

    return 0;
}
static int
codegen_MEM_LOAD_DOUBLE(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_D(dest_size))
        fatal("MEM_LOAD_DOUBLE - %02x\n", uop->dest_reg_a_real);
#    endif
    codegen_mem_emit_reg_addr(block, uop, addr_reg, uop->imm_data);
    codegen_mem_load_fastpath(block, uop, dest_reg, MEM_OP_DOUBLE);

    return 0;
}

static void
codegen_mem_store_fastpath(codeblock_t *block, uop_t *uop, int mem_kind,
                           int src_reg, uint8_t is_imm, uint32_t imm_val)
{
    uint32_t *branch_offset;

    /* Ensure entire inlined store sequence fits contiguously in the current block */
    codegen_alloc_bytes(block, 96);

    branch_offset = codegen_mem_emit_tlb_lookup_and_check(block, 0, mem_kind, REG_ECX);

    if (is_imm) {
        if (mem_kind == MEM_OP_B)
            host_x86_MOV8_REG_IMM(block, REG_ECX, (uint8_t) imm_val);
        else if (mem_kind == MEM_OP_W)
            host_x86_MOV16_REG_IMM(block, REG_ECX, (uint16_t) imm_val);
        else
            host_x86_MOV32_REG_IMM(block, REG_ECX, imm_val);
        src_reg = REG_ECX;
    }

    switch (mem_kind) {
        case MEM_OP_B:
            host_x86_MOV8_BASE_INDEX_REG(block, REG_RDI, REG_RSI, src_reg);
            break;
        case MEM_OP_W:
            host_x86_MOV16_BASE_INDEX_REG(block, REG_RDI, REG_RSI, src_reg);
            break;
        case MEM_OP_L:
            host_x86_MOV32_BASE_INDEX_REG(block, REG_RDI, REG_RSI, src_reg);
            break;
        case MEM_OP_SINGLE:
            host_x86_MOVD_BASE_INDEX_XREG(block, REG_RDI, REG_RSI, REG_XMM_TEMP);
            break;
        case MEM_OP_Q:
        case MEM_OP_DOUBLE:
            host_x86_MOVQ_BASE_INDEX_XREG(block, REG_RDI, REG_RSI, src_reg);
            break;
    }

    uint8_t *resume_target = &block_write_data[block_pos];
    codegen_mem_record_slowpath(0, src_reg, mem_kind, is_imm, imm_val, uop->pc, branch_offset, resume_target);
}

static int
codegen_MEM_STORE_ABS(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int src_size = uop_mem_size_from_type(uop->type, uop->src_reg_b_real);

    codegen_mem_emit_abs_addr(block, uop);
    codegen_mem_store_fastpath(block, uop, mem_op_kind_from_int_size(src_size), src_reg, 0, 0);

    return 0;
}

static int
codegen_MEM_STORE_IMM_8(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

    codegen_mem_emit_reg_addr(block, uop, addr_reg, 0);
    codegen_mem_store_fastpath(block, uop, MEM_OP_B, 0, 1, uop->imm_data);

    return 0;
}
static int
codegen_MEM_STORE_IMM_16(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

    codegen_mem_emit_reg_addr(block, uop, addr_reg, 0);
    codegen_mem_store_fastpath(block, uop, MEM_OP_W, 0, 1, uop->imm_data);

    return 0;
}
static int
codegen_MEM_STORE_IMM_32(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);

    codegen_mem_emit_reg_addr(block, uop, addr_reg, 0);
    codegen_mem_store_fastpath(block, uop, MEM_OP_L, 0, 1, uop->imm_data);

    return 0;
}

static int
codegen_MEM_STORE_REG(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);
    int src_reg  = HOST_REG_GET(uop->src_reg_c_real);
    int src_size = uop_mem_size_from_type(uop->type, uop->src_reg_c_real);

    codegen_mem_emit_reg_addr(block, uop, addr_reg, uop->imm_data);
    if (REG_IS_Q(src_size)) {
        codegen_mem_store_fastpath(block, uop, MEM_OP_Q, src_reg, 0, 0);
    } else {
        codegen_mem_store_fastpath(block, uop, mem_op_kind_from_int_size(src_size), src_reg, 0, 0);
    }

    return 0;
}

static int
codegen_MEM_STORE_SINGLE(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);
    int src_reg  = HOST_REG_GET(uop->src_reg_c_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_c_real);
    if (!REG_IS_D(src_size))
        fatal("MEM_STORE_SINGLE - %02x\n", uop->src_reg_b_real);
#    endif
    codegen_mem_emit_reg_addr(block, uop, addr_reg, uop->imm_data);
    host_x86_CVTSD2SS_XREG_XREG(block, REG_XMM_TEMP, src_reg);
    codegen_mem_store_fastpath(block, uop, MEM_OP_SINGLE, REG_XMM_TEMP, 0, 0);

    return 0;
}
static int
codegen_MEM_STORE_DOUBLE(codeblock_t *block, uop_t *uop)
{
    int addr_reg = HOST_REG_GET(uop->src_reg_b_real);
    int src_reg  = HOST_REG_GET(uop->src_reg_c_real);

#    ifdef RECOMPILER_DEBUG
    int src_size = IREG_GET_SIZE(uop->src_reg_c_real);
    if (!REG_IS_D(src_size))
        fatal("MEM_STORE_DOUBLE - %02x\n", uop->src_reg_b_real);
#    endif
    codegen_mem_emit_reg_addr(block, uop, addr_reg, uop->imm_data);
    codegen_mem_store_fastpath(block, uop, MEM_OP_DOUBLE, src_reg, 0, 0);

    return 0;
}

static int
codegen_MOV(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        codegen_rflags_note_mov(uop->dest_reg_a, uop->src_reg_a);
    } else if (REG_IS_D(dest_size) && REG_IS_D(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg);
    } else if (REG_IS_Q(dest_size) && REG_IS_Q(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOV32_REG_IMM(block, dest_reg, uop->imm_data);
        codegen_rflags_note_mov_imm(uop->dest_reg_a, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_IMM %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_PTR(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);

    host_x86_MOV64_REG_IMM(block, dest_reg, (uint64_t) uop->p);
    return 0;
}
static int
codegen_MOV_REG_PTR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOV32_REG_ABS(block, dest_reg, uop->p);
    } else if (REG_IS_D(dest_size)) {
        host_x86_MOV64_REG_IMM(block, REG_RCX, (uint64_t) (uintptr_t) uop->p);
        host_x86_MOVQ_XREG_BASE_OFFSET(block, dest_reg, REG_RCX, 0);
    } else
        fatal("MOV_REG_PTR %02x\n", uop->dest_reg_a_real);

    return 0;
}
static int
codegen_MOVZX_REG_PTR_8(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOVZX_REG_ABS_32_8(block, dest_reg, uop->p);
    } else
        fatal("MOVZX_REG_PTR_8 %02x\n", uop->dest_reg_a_real);

    return 0;
}
static int
codegen_MOVZX_REG_PTR_16(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_L(dest_size)) {
        host_x86_MOVZX_REG_ABS_32_16(block, dest_reg, uop->p);
    } else
        fatal("MOVZX_REG_PTR_16 %02x\n", uop->dest_reg_a_real);

    return 0;
}
static int
codegen_MOVSX(codeblock_t *block, uop_t *uop)
{
    fatal("MOVSX %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
    return 0;
}
static int
codegen_MOVZX(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_L(src_size)) {
        host_x86_MOVD_XREG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_L(dest_size) && REG_IS_Q(src_size)) {
        host_x86_MOVD_REG_XREG(block, dest_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOVZX %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_BFX(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int lsb       = uop->imm_data & 0xff;
    int width     = (uop->imm_data >> 8) & 0xff;
    int is_signed = (uop->imm_data >> 16) & 1;

    if (lsb == 0 && width == 8) {
        if (!is_signed)
            host_x86_MOVZX_REG_32_8(block, dest_reg, src_reg);
        else
            host_x86_MOVSX_REG_32_8(block, dest_reg, src_reg);
    } else if (lsb == 0 && width == 16) {
        if (!is_signed)
            host_x86_MOVZX_REG_32_16(block, dest_reg, src_reg);
        else
            host_x86_MOVSX_REG_32_16(block, dest_reg, src_reg);
    } else if (lsb == 8 && width == 8) {
        host_x86_MOVZX_REG_32_16(block, dest_reg, src_reg);
        host_x86_SHR32_IMM(block, dest_reg, 8);
        if (is_signed)
            host_x86_MOVSX_REG_32_8(block, dest_reg, dest_reg);
    } else {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        if (lsb > 0)
            host_x86_SHR32_IMM(block, dest_reg, lsb);
        if (is_signed) {
            int shift = 32 - width;
            if (shift > 0) {
                host_x86_SHL32_IMM(block, dest_reg, shift);
                host_x86_SAR32_IMM(block, dest_reg, shift);
            }
        } else {
            uint32_t mask = (width >= 32) ? 0xffffffffu : ((1u << width) - 1);
            host_x86_AND32_REG_IMM(block, dest_reg, mask);
        }
    }
    return 0;
}

static int
codegen_BFI(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
    int prev_reg = HOST_REG_GET(uop->src_reg_a_real);
    int val_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int lsb      = uop->imm_data & 0xff;
    int width    = (uop->imm_data >> 8) & 0xff;
    uint32_t mask = ((width >= 32) ? 0xffffffffu : ((1u << width) - 1u)) << lsb;

    host_x86_MOV32_REG_REG(block, REG_ECX, val_reg);
    if (lsb > 0)
        host_x86_SHL32_IMM(block, REG_ECX, lsb);
    host_x86_AND32_REG_IMM(block, REG_ECX, mask);
    if (dest_reg != prev_reg)
        host_x86_MOV32_REG_REG(block, dest_reg, prev_reg);
    host_x86_AND32_REG_IMM(block, dest_reg, ~mask);
    host_x86_OR32_REG_REG(block, dest_reg, REG_ECX);
    return 0;
}

static int
codegen_MOV_DOUBLE_INT(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_D(dest_size) && REG_IS_L(src_size)) {
        host_x86_CVTSI2SD_XREG_REG(block, dest_reg, src_reg);
    } else if (REG_IS_D(dest_size) && REG_IS_Q(src_size)) {
        host_x86_MOVQ_REG_XREG(block, REG_RCX, src_reg);
        host_x86_CVTSI2SD_XREG_REG64(block, dest_reg, REG_RCX);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_DOUBLE_INT %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_DOUBLE_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_D(dest_size)) {
        if (uop->imm_data == 0) {
            host_x86_PXOR_XREG_XREG(block, dest_reg, dest_reg);
        } else if (uop->imm_data == 1) {
            /* Materialize 1.0 (0x3ff0000000000000) directly in SSE domain without CVTSI2SD. */
            host_x86_PCMPEQD_XREG_XREG(block, dest_reg, dest_reg);
            host_x86_PSLLQ_XREG_IMM(block, dest_reg, 54);
            host_x86_PSRLQ_XREG_IMM(block, dest_reg, 2);
        } else {
            host_x86_MOV32_REG_IMM(block, REG_ECX, uop->imm_data);
            host_x86_CVTSI2SD_XREG_REG(block, dest_reg, REG_ECX);
        }
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_DOUBLE_IMM %02x\n", uop->dest_reg_a_real);
#    endif
    return 0;
}
static void
emit_cvtsd_to_int(codeblock_t *block, int is_64, int dst_gpr, int src_xmm)
{
    /* Read block->status: a block-ending FLDCW/FLDENV/FRSTOR runs during decode before IR compile. */
    int rc = (block->status & CPU_STATUS_FPU_RC_MASK) >> CPU_STATUS_FPU_RC_SHIFT;

    switch (rc) {
        case 0: /* Nearest (host MXCSR default) */
            if (is_64)
                host_x86_CVTSD2SI_REG64_XREG(block, dst_gpr, src_xmm);
            else
                host_x86_CVTSD2SI_REG_XREG(block, dst_gpr, src_xmm);
            break;
        case 3: /* Chop / toward zero */
            if (is_64)
                host_x86_CVTTSD2SI_REG64_XREG(block, dst_gpr, src_xmm);
            else
                host_x86_CVTTSD2SI_REG_XREG(block, dst_gpr, src_xmm);
            break;
        case 1: /* Down (-inf) */
        case 2: /* Up (+inf) */
            if (host_has_sse41) {
                /* Bit 3 suppresses PE so host MXCSR stays completely unmutated. */
                host_x86_ROUNDSD_XREG_XREG(block, REG_XMM_TEMP, src_xmm, rc | 0x08);
                if (is_64)
                    host_x86_CVTTSD2SI_REG64_XREG(block, dst_gpr, REG_XMM_TEMP);
                else
                    host_x86_CVTTSD2SI_REG_XREG(block, dst_gpr, REG_XMM_TEMP);
            } else {
                host_x86_LDMXCSR(block, &cpu_state.new_fp_control);
                if (is_64)
                    host_x86_CVTSD2SI_REG64_XREG(block, dst_gpr, src_xmm);
                else
                    host_x86_CVTSD2SI_REG_XREG(block, dst_gpr, src_xmm);
                host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
            }
            break;
    }
}

static int
codegen_MOV_INT_DOUBLE(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_D(src_size)) {
        emit_cvtsd_to_int(block, 0, dest_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_INT_DOUBLE %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_MOV_INT_DOUBLE_64(codeblock_t *block, uop_t *uop)
{
    int dest_reg    = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg     = HOST_REG_GET(uop->src_reg_a_real);
    int src_64_reg  = HOST_REG_GET(uop->src_reg_b_real);
    int tag_reg     = HOST_REG_GET(uop->src_reg_c_real);
    int dest_size   = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size    = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_64_size = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_D(src_size) && REG_IS_Q(src_64_size)) {
        uint32_t *branch_offset;

        /*If TAG_UINT64 is set then the source is MM[]. Otherwise it is a double in ST()*/
        host_x86_MOVQ_XREG_XREG(block, dest_reg, src_64_reg);
        host_x86_TEST8_REG(block, tag_reg, tag_reg);
        branch_offset = host_x86_JS_long(block);

        emit_cvtsd_to_int(block, 1, REG_RCX, src_reg);
        host_x86_MOVQ_XREG_REG(block, dest_reg, REG_RCX);

        patch_disp32(branch_offset, &block_write_data[block_pos]);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("MOV_INT_DOUBLE_64 %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_NOP(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
    return 0;
}

static int
codegen_OR(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_POR_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg == src_reg_a) {
            host_x86_OR32_REG_REG(block, dest_reg, src_reg_b);
        } else if (dest_reg == src_reg_b) {
            host_x86_OR32_REG_REG(block, dest_reg, src_reg_a);
        } else {
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
            host_x86_OR32_REG_REG(block, dest_reg, src_reg_b);
        }
        host_rflags.sub_valid   = 0;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 1;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("OR %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_OR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_OR32_REG_IMM(block, dest_reg, uop->imm_data);
        host_rflags.sub_valid   = 0;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 1;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("OR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_PACKSSWB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PACKSSWB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PACKSSWB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PACKSSDW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PACKSSDW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PACKSSDW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PACKUSWB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PACKUSWB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PACKUSWB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PADDB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDUSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDUSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDUSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PADDUSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PADDUSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PADDUSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PCMPEQB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPEQB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPEQB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPEQW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPEQW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPEQW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPEQD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPEQD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPEQD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPGTB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPGTB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPGTB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPGTW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPGTW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPGTW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PCMPGTD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PCMPGTD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PCMPGTD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PF2ID(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        host_x86_LDMXCSR(block, &cpu_state.trunc_fp_control);
        host_x86_CVTPS2DQ_XREG_XREG(block, dest_reg, src_reg_a);
        host_x86_LDMXCSR(block, &cpu_state.old_fp_control);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PF2ID %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PFADD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_ADDPS_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFADD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFCMPEQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_CMPPS_XREG_XREG(block, dest_reg, src_reg_b, CMPPS_EQ);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFCMPEQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFCMPGE(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_CMPPS_XREG_XREG(block, dest_reg, src_reg_b, CMPPS_NLT);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFCMPGE %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFCMPGT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_CMPPS_XREG_XREG(block, dest_reg, src_reg_b, CMPPS_NLE);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFCMPGT %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFMAX(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_MAXPS_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFMAX %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFMIN(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_MINPS_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFMIN %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFMUL(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_MULPS_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFMUL %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PFRCP(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        /*TODO: This could be improved (use RCPSS + iteration)*/
        host_x86_MOV32_REG_IMM(block, REG_ECX, 1);
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_CVTSI2SS_XREG_REG(block, dest_reg, REG_ECX);
        host_x86_DIVSS_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        host_x86_UNPCKLPS_XREG_XREG(block, dest_reg, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFRCP %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PFRSQRT(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        /*TODO: This could be improved (use RSQRTSS + iteration)*/
        host_x86_SQRTSS_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_MOV32_REG_IMM(block, REG_ECX, 1);
        host_x86_CVTSI2SS_XREG_REG(block, dest_reg, REG_ECX);
        host_x86_DIVSS_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
        host_x86_UNPCKLPS_XREG_XREG(block, dest_reg, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFRSQRT %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PFSUB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_SUBPS_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b)) {
        host_x86_MOVQ_XREG_XREG(block, REG_XMM_TEMP, src_reg_a);
        host_x86_SUBPS_XREG_XREG(block, REG_XMM_TEMP, src_reg_b);
        host_x86_MOVQ_XREG_XREG(block, dest_reg, REG_XMM_TEMP);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PFSUB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PI2FD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a)) {
        host_x86_CVTDQ2PS_XREG_XREG(block, dest_reg, src_reg_a);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PI2FD %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_PMADDWD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PMADDWD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PMULHW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PMULHW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PMULHW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PMULHW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PMULLW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PMULLW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PMULLW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PSLLW_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLW_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLW_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSLLD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLD_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSLLQ_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLQ_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLQ_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRAW_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRAW_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRAW_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRAD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRAD_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRAD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRAQ_IMM(UNUSED(codeblock_t *block), UNUSED(uop_t *uop))
{
    fatal("codegen_PSRAQ_IMM: PSRAQ does not exist in MMX/SSE2\n");
    return 0;
}
static int
codegen_PSRLW_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLW_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLW_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRLD_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLD_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLD_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_PSRLQ_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);

    if (REG_IS_Q(dest_size) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLQ_XREG_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLQ_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_PSRLW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSRLD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSRLQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRLQ_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRLQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSRAW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRAW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRAW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSRAD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSRAD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSRAD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSLLW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSLLD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSLLQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSLLQ_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSLLQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PSUBB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBUSB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBUSB_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBUSB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PSUBUSW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PSUBUSW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PSUBUSW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_PUNPCKHBW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKHBW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKHBW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKHWD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKHWD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKHWD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKHDQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKHDQ_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKHDQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKLBW(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKLBW_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKLBW %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKLWD(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKLWD_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKLWD %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_PUNPCKLDQ(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PUNPCKLDQ_XREG_XREG(block, dest_reg, src_reg_b);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("PUNPCKLDQ %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}

static int
codegen_ROL(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL32_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROL %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_ROL_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROL32_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROL_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_ROR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR32_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROR %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_ROR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_ROR32_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("ROR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_SAR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR32_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SAR %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SAR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SAR32_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SAR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHL(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL32_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHL %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHL_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHL32_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHL_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHR(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int shift_reg = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    host_x86_MOV32_REG_REG(block, REG_ECX, shift_reg);
    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR32_CL(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHR %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}
static int
codegen_SHR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (uop->dest_reg_a_real != uop->src_reg_a_real)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SHR32_IMM(block, dest_reg, uop->imm_data);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SHR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_STORE_PTR_IMM(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV32_ABS_IMM(block, uop->p, uop->imm_data);
    return 0;
}
static int
codegen_STORE_PTR_IMM_8(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV8_ABS_IMM(block, uop->p, uop->imm_data);
    return 0;
}
static int
codegen_STORE_PTR_IMM_16(codeblock_t *block, uop_t *uop)
{
    host_x86_MOV16_ABS_IMM(block, uop->p, (uint16_t) uop->imm_data);
    return 0;
}

static int
codegen_SUB(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg == src_reg_a) {
            host_x86_SUB32_REG_REG(block, dest_reg, src_reg_b);
        } else if (dest_reg == src_reg_b) {
            host_x86_MOV32_REG_REG(block, REG_ECX, src_reg_a);
            host_x86_SUB32_REG_REG(block, REG_ECX, src_reg_b);
            host_x86_MOV32_REG_REG(block, dest_reg, REG_ECX);
        } else {
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
            host_x86_SUB32_REG_REG(block, dest_reg, src_reg_b);
        }
        host_rflags.sub_valid   = 1;
        host_rflags.sub_has_imm = 0;
        host_rflags.sub_lhs     = rflags_resolve_copy(uop->src_reg_a);
        host_rflags.sub_rhs     = rflags_resolve_copy(uop->src_reg_b);
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 0;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SUB %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_SUB_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_SUB32_REG_IMM(block, dest_reg, uop->imm_data);
        host_rflags.sub_valid   = 1;
        host_rflags.sub_has_imm = 1;
        host_rflags.sub_lhs     = rflags_resolve_copy(uop->src_reg_a);
        host_rflags.sub_imm     = uop->imm_data;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 0;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("SUB_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_TEST_JNS_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_TEST32_REG(block, src_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JNS_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JNS_long(block);

    return 0;
}
static int
codegen_TEST_JS_DEST(codeblock_t *block, uop_t *uop)
{
    int src_reg  = HOST_REG_GET(uop->src_reg_a_real);
    int src_size = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(src_size)) {
        host_x86_TEST32_REG(block, src_reg, src_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("TEST_JS_DEST %02x\n", uop->src_reg_a_real);
#    endif
    uop->p = host_x86_JS_long(block);

    return 0;
}

static int
codegen_XOR(codeblock_t *block, uop_t *uop)
{
    int dest_reg   = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg_a  = HOST_REG_GET(uop->src_reg_a_real);
    int src_reg_b  = HOST_REG_GET(uop->src_reg_b_real);
    int dest_size  = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size_a = IREG_GET_SIZE(uop->src_reg_a_real);
    int src_size_b = IREG_GET_SIZE(uop->src_reg_b_real);

    if (REG_IS_Q(dest_size) && REG_IS_Q(src_size_a) && REG_IS_Q(src_size_b) && uop->dest_reg_a_real == uop->src_reg_a_real) {
        host_x86_PXOR_XREG_XREG(block, dest_reg, src_reg_b);
    } else if (REG_IS_L(dest_size) && REG_IS_L(src_size_a) && REG_IS_L(src_size_b)) {
        if (dest_reg == src_reg_a) {
            host_x86_XOR32_REG_REG(block, dest_reg, src_reg_b);
        } else if (dest_reg == src_reg_b) {
            host_x86_XOR32_REG_REG(block, dest_reg, src_reg_a);
        } else {
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg_a);
            host_x86_XOR32_REG_REG(block, dest_reg, src_reg_b);
        }
        host_rflags.sub_valid   = 0;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 1;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("XOR %02x %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real, uop->src_reg_b_real);
#    endif
    return 0;
}
static int
codegen_XOR_IMM(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_XOR32_REG_IMM(block, dest_reg, uop->imm_data);
        host_rflags.sub_valid   = 0;
        host_rflags.res_valid   = 1;
        host_rflags.res_reg     = uop->dest_reg_a;
        host_rflags.res_of_zero = 1;
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("XOR_IMM %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_BSWAP(codeblock_t *block, uop_t *uop)
{
    int dest_reg  = HOST_REG_GET(uop->dest_reg_a_real);
    int src_reg   = HOST_REG_GET(uop->src_reg_a_real);
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    int src_size  = IREG_GET_SIZE(uop->src_reg_a_real);

    if (REG_IS_L(dest_size) && REG_IS_L(src_size)) {
        if (dest_reg != src_reg)
            host_x86_MOV32_REG_REG(block, dest_reg, src_reg);
        host_x86_BSWAP32_REG(block, dest_reg);
    }
#    ifdef RECOMPILER_DEBUG
    else
        fatal("BSWAP %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_a_real);
#    endif
    return 0;
}

static int
codegen_SETCC(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
    int cond     = (int) uop->imm_data;

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_L(dest_size))
        fatal("SETCC %02x\n", uop->dest_reg_a_real);
#    endif
    if (!rflags_matches_sub(uop->src_reg_a, uop->src_reg_b) &&
        !rflags_matches_cond_imm0(uop->src_reg_a, uop->src_reg_b, cond))
        codegen_cmp_regs(block, uop);
    host_x86_SETcc_REG(block, cond, REG_ECX);
    host_x86_MOVZX_REG_32_8(block, dest_reg, REG_ECX);

    return 0;
}

static int
codegen_CMOV(codeblock_t *block, uop_t *uop)
{
    int dest_reg = HOST_REG_GET(uop->dest_reg_a_real);
    int src_old  = HOST_REG_GET(uop->src_reg_a_real);
    int src_new  = HOST_REG_GET(uop->src_reg_b_real);
    int cond_reg = HOST_REG_GET(uop->src_reg_c_real);

    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
#    ifdef RECOMPILER_DEBUG
    int cond_size = IREG_GET_SIZE(uop->src_reg_c_real);
    if ((!REG_IS_L(dest_size) && !REG_IS_D(dest_size) && !REG_IS_Q(dest_size)) || !REG_IS_L(cond_size))
        fatal("CMOV %02x %02x\n", uop->dest_reg_a_real, uop->src_reg_c_real);
#    endif
    if (REG_IS_L(dest_size)) {
        if (src_old == src_new) {
            if (dest_reg != src_old)
                host_x86_MOV32_REG_REG(block, dest_reg, src_old);
        } else if (dest_reg == src_old) {
            host_x86_TEST32_REG(block, cond_reg, cond_reg);
            host_x86_CMOVcc32_REG_REG(block, COND_NE, dest_reg, src_new);
        } else if (dest_reg == src_new) {
            host_x86_TEST32_REG(block, cond_reg, cond_reg);
            host_x86_CMOVcc32_REG_REG(block, COND_E, dest_reg, src_old);
        } else {
            host_x86_TEST32_REG(block, cond_reg, cond_reg);
            host_x86_MOV32_REG_REG(block, dest_reg, src_old);
            host_x86_CMOVcc32_REG_REG(block, COND_NE, dest_reg, src_new);
        }
    } else if (REG_IS_D(dest_size) || REG_IS_Q(dest_size)) {
        if (src_old == src_new) {
            if (dest_reg != src_old)
                host_x86_MOVQ_XREG_XREG(block, dest_reg, src_old);
        } else if (dest_reg == src_old) {
            codegen_alloc_bytes(block, 16);
            host_x86_TEST32_REG(block, cond_reg, cond_reg);
            uint8_t *skip = host_x86_JZ_short(block);
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_new);
            *skip = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (skip + 1));
        } else if (dest_reg == src_new) {
            codegen_alloc_bytes(block, 16);
            host_x86_TEST32_REG(block, cond_reg, cond_reg);
            uint8_t *skip = host_x86_JNZ_short(block);
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_old);
            *skip = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (skip + 1));
        } else {
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_old);
            codegen_alloc_bytes(block, 16);
            host_x86_TEST32_REG(block, cond_reg, cond_reg);
            uint8_t *skip = host_x86_JZ_short(block);
            host_x86_MOVQ_XREG_XREG(block, dest_reg, src_new);
            *skip = (uint8_t) ((uintptr_t) &block_write_data[block_pos] - (uintptr_t) (skip + 1));
        }
    }

    return 0;
}

static int
codegen_RDTSC(codeblock_t *block, uop_t *uop)
{
    int dest_reg      = HOST_REG_GET(uop->dest_reg_a_real);
    int tsc_base_disp = (int) offsetof(cpu_state_t, tsc_sync_base) - 128;

#    ifdef RECOMPILER_DEBUG
    int dest_size = IREG_GET_SIZE(uop->dest_reg_a_real);
    if (!REG_IS_L(dest_size))
        fatal("RDTSC %02x\n", uop->dest_reg_a_real);
#    endif
    if (uop->imm_data == 0) {
        host_x86_MOV32_REG_BASE_OFFSET(block, dest_reg, REG_RBP, tsc_base_disp);
        host_x86_SUB32_REG_REG(block, dest_reg, REG_R14);
    } else {
        host_x86_MOV64_REG_BASE_OFFSET(block, dest_reg, REG_RBP, tsc_base_disp);
        host_x86_MOVSXD_REG64_REG32(block, REG_RCX, REG_R14);
        host_x86_SUB64_REG_REG(block, dest_reg, REG_RCX);
        host_x86_SHR64_IMM(block, dest_reg, 32);
    }

    return 0;
}

static int
codegen_RSB_PUSH(codeblock_t *block, uop_t *uop)
{
    int      rsb_top_disp = (int) offsetof(cpu_state_t, rsb_top) - 128;
    int      rsb_disp     = (int) offsetof(cpu_state_t, rsb) - 128;
    uint32_t caller_nr    = (uint32_t) get_block_nr(block);
    uint32_t caller_seq   = block->gen_seq;

    codegen_alloc_bytes(block, 64);
    /* Uses only unallocated scratch REG_RCX and REG_RSI so live guest GPRs are untouched. */
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RBP, rsb_top_disp);
    host_x86_ADD32_REG_IMM(block, REG_ECX, 1);
    host_x86_AND32_REG_IMM(block, REG_ECX, CODEGEN_RSB_MASK);
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RBP, rsb_top_disp, REG_ECX);
    host_x86_SHL32_IMM(block, REG_ECX, 4);
    host_x86_MOV64_REG_REG(block, REG_RSI, REG_RBP);
    host_x86_ADD64_REG_REG(block, REG_RSI, REG_RCX);
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RSI, rsb_disp + (int) offsetof(cpu_state_t, rsb[0].ret_pc) - (int) offsetof(cpu_state_t, rsb), uop->imm_data);
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RSI, rsb_disp + (int) offsetof(cpu_state_t, rsb[0].caller_nr) - (int) offsetof(cpu_state_t, rsb), caller_nr);
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_RSI, rsb_disp + (int) offsetof(cpu_state_t, rsb[0].caller_seq) - (int) offsetof(cpu_state_t, rsb), caller_seq);

    return 0;
}

const uOpFn uop_handlers[UOP_MAX] = {
    [UOP_CALL_FUNC & UOP_MASK] = codegen_CALL_FUNC,
    [UOP_REBUILD_C & UOP_MASK] = codegen_REBUILD_C,
    [UOP_CMOV & UOP_MASK]      = codegen_CMOV,
    [UOP_SETCC & UOP_MASK]     = codegen_SETCC,
    [UOP_RDTSC & UOP_MASK]     = codegen_RDTSC,
    [UOP_RSB_PUSH & UOP_MASK]  = codegen_RSB_PUSH,
    [UOP_CALL_FUNC_RESULT &
        UOP_MASK]
    = codegen_CALL_FUNC_RESULT,
    [UOP_CALL_INSTRUCTION_FUNC &
        UOP_MASK]
    = codegen_CALL_INSTRUCTION_FUNC,

    [UOP_JMP &
        UOP_MASK]
    = codegen_JMP,
    [UOP_EXIT_BLOCK &
        UOP_MASK]
    = codegen_EXIT_BLOCK,
    [UOP_EXIT_BLOCK_RET &
        UOP_MASK]
    = codegen_EXIT_BLOCK_RET,

    [UOP_LOAD_SEG &
        UOP_MASK]
    = codegen_LOAD_SEG,

    [UOP_LOAD_FUNC_ARG_0 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG0,
    [UOP_LOAD_FUNC_ARG_1 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG1,
    [UOP_LOAD_FUNC_ARG_2 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG2,
    [UOP_LOAD_FUNC_ARG_3 &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG3,

    [UOP_LOAD_FUNC_ARG_0_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG0_IMM,
    [UOP_LOAD_FUNC_ARG_1_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG1_IMM,
    [UOP_LOAD_FUNC_ARG_2_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG2_IMM,
    [UOP_LOAD_FUNC_ARG_3_IMM &
        UOP_MASK]
    = codegen_LOAD_FUNC_ARG3_IMM,

    [UOP_STORE_P_IMM &
        UOP_MASK]
    = codegen_STORE_PTR_IMM,
    [UOP_STORE_P_IMM_8 &
        UOP_MASK]
    = codegen_STORE_PTR_IMM_8,
    [UOP_STORE_P_IMM_16 &
        UOP_MASK]
    = codegen_STORE_PTR_IMM_16,

    [UOP_MEM_LOAD_ABS &
        UOP_MASK]
    = codegen_MEM_LOAD_ABS,
    [UOP_MEM_LOAD_REG &
        UOP_MASK]
    = codegen_MEM_LOAD_REG,
    [UOP_MEM_LOAD_SINGLE &
        UOP_MASK]
    = codegen_MEM_LOAD_SINGLE,
    [UOP_MEM_LOAD_DOUBLE &
        UOP_MASK]
    = codegen_MEM_LOAD_DOUBLE,

    [UOP_MEM_STORE_ABS &
        UOP_MASK]
    = codegen_MEM_STORE_ABS,
    [UOP_MEM_STORE_REG &
        UOP_MASK]
    = codegen_MEM_STORE_REG,
    [UOP_MEM_STORE_IMM_8 &
        UOP_MASK]
    = codegen_MEM_STORE_IMM_8,
    [UOP_MEM_STORE_IMM_16 &
        UOP_MASK]
    = codegen_MEM_STORE_IMM_16,
    [UOP_MEM_STORE_IMM_32 &
        UOP_MASK]
    = codegen_MEM_STORE_IMM_32,
    [UOP_MEM_STORE_SINGLE &
        UOP_MASK]
    = codegen_MEM_STORE_SINGLE,
    [UOP_MEM_STORE_DOUBLE &
        UOP_MASK]
    = codegen_MEM_STORE_DOUBLE,

    [UOP_MOV &
        UOP_MASK]
    = codegen_MOV,
    [UOP_MOV_PTR &
        UOP_MASK]
    = codegen_MOV_PTR,
    [UOP_MOV_IMM &
        UOP_MASK]
    = codegen_MOV_IMM,
    [UOP_MOVSX &
        UOP_MASK]
    = codegen_MOVSX,
    [UOP_MOVZX &
        UOP_MASK]
    = codegen_MOVZX,
    [UOP_MOV_DOUBLE_INT &
        UOP_MASK]
    = codegen_MOV_DOUBLE_INT,
    [UOP_MOV_DOUBLE_IMM &
        UOP_MASK]
    = codegen_MOV_DOUBLE_IMM,
    [UOP_MOV_INT_DOUBLE &
        UOP_MASK]
    = codegen_MOV_INT_DOUBLE,
    [UOP_MOV_INT_DOUBLE_64 &
        UOP_MASK]
    = codegen_MOV_INT_DOUBLE_64,
    [UOP_MOV_REG_PTR &
        UOP_MASK]
    = codegen_MOV_REG_PTR,
    [UOP_MOVZX_REG_PTR_8 &
        UOP_MASK]
    = codegen_MOVZX_REG_PTR_8,
    [UOP_MOVZX_REG_PTR_16 &
        UOP_MASK]
    = codegen_MOVZX_REG_PTR_16,

    [UOP_ADD &
        UOP_MASK]
    = codegen_ADD,
    [UOP_ADD_IMM &
        UOP_MASK]
    = codegen_ADD_IMM,
    [UOP_ADD_LSHIFT &
        UOP_MASK]
    = codegen_ADD_LSHIFT,
    [UOP_LEA_SIB &
        UOP_MASK]
    = codegen_LEA_SIB,
    [UOP_IMUL &
        UOP_MASK]
    = codegen_IMUL,
    [UOP_IMUL_IMM &
        UOP_MASK]
    = codegen_IMUL_IMM,
    [UOP_MULUH &
        UOP_MASK]
    = codegen_MULUH,
    [UOP_MULSH &
        UOP_MASK]
    = codegen_MULSH,
    [UOP_AND &
        UOP_MASK]
    = codegen_AND,
    [UOP_ANDN &
        UOP_MASK]
    = codegen_ANDN,
    [UOP_AND_IMM &
        UOP_MASK]
    = codegen_AND_IMM,
    [UOP_OR &
        UOP_MASK]
    = codegen_OR,
    [UOP_OR_IMM &
        UOP_MASK]
    = codegen_OR_IMM,
    [UOP_SUB &
        UOP_MASK]
    = codegen_SUB,
    [UOP_SUB_IMM &
        UOP_MASK]
    = codegen_SUB_IMM,
    [UOP_XOR &
        UOP_MASK]
    = codegen_XOR,
    [UOP_XOR_IMM &
        UOP_MASK]
    = codegen_XOR_IMM,

    [UOP_SAR &
        UOP_MASK]
    = codegen_SAR,
    [UOP_SAR_IMM &
        UOP_MASK]
    = codegen_SAR_IMM,
    [UOP_SHL &
        UOP_MASK]
    = codegen_SHL,
    [UOP_SHL_IMM &
        UOP_MASK]
    = codegen_SHL_IMM,
    [UOP_SHR &
        UOP_MASK]
    = codegen_SHR,
    [UOP_SHR_IMM &
        UOP_MASK]
    = codegen_SHR_IMM,
    [UOP_ROL &
        UOP_MASK]
    = codegen_ROL,
    [UOP_ROL_IMM &
        UOP_MASK]
    = codegen_ROL_IMM,
    [UOP_ROR &
        UOP_MASK]
    = codegen_ROR,
    [UOP_ROR_IMM &
        UOP_MASK]
    = codegen_ROR_IMM,

    [UOP_CMP_IMM_JZ &
        UOP_MASK]
    = codegen_CMP_IMM_JZ,

    [UOP_CMP_JB &
        UOP_MASK]
    = codegen_CMP_JB,
    [UOP_CMP_JNBE &
        UOP_MASK]
    = codegen_CMP_JNBE,

    [UOP_CMP_JNB_DEST &
        UOP_MASK]
    = codegen_CMP_JNB_DEST,
    [UOP_CMP_JNBE_DEST &
        UOP_MASK]
    = codegen_CMP_JNBE_DEST,
    [UOP_CMP_JNL_DEST &
        UOP_MASK]
    = codegen_CMP_JNL_DEST,
    [UOP_CMP_JNLE_DEST &
        UOP_MASK]
    = codegen_CMP_JNLE_DEST,
    [UOP_CMP_JNO_DEST &
        UOP_MASK]
    = codegen_CMP_JNO_DEST,
    [UOP_CMP_JNZ_DEST &
        UOP_MASK]
    = codegen_CMP_JNZ_DEST,
    [UOP_CMP_JB_DEST &
        UOP_MASK]
    = codegen_CMP_JB_DEST,
    [UOP_CMP_JBE_DEST &
        UOP_MASK]
    = codegen_CMP_JBE_DEST,
    [UOP_CMP_JL_DEST &
        UOP_MASK]
    = codegen_CMP_JL_DEST,
    [UOP_CMP_JLE_DEST &
        UOP_MASK]
    = codegen_CMP_JLE_DEST,
    [UOP_CMP_JO_DEST &
        UOP_MASK]
    = codegen_CMP_JO_DEST,
    [UOP_CMP_JZ_DEST &
        UOP_MASK]
    = codegen_CMP_JZ_DEST,

    [UOP_CMP_IMM_JNZ_DEST &
        UOP_MASK]
    = codegen_CMP_IMM_JNZ_DEST,
    [UOP_CMP_IMM_JZ_DEST &
        UOP_MASK]
    = codegen_CMP_IMM_JZ_DEST,
    [UOP_CMP_IMM_JLE_DEST &
        UOP_MASK]
    = codegen_CMP_IMM_JLE_DEST,
    [UOP_CMP_IMM_JNLE_DEST &
        UOP_MASK]
    = codegen_CMP_IMM_JNLE_DEST,

    [UOP_LOOP_LABEL &
        UOP_MASK]
    = codegen_LOOP_LABEL,
    [UOP_LOOP_JMP &
        UOP_MASK]
    = codegen_LOOP_JMP,

    [UOP_JMP_DEST &
        UOP_MASK]
    = codegen_JMP_DEST,

    [UOP_TEST_JNS_DEST &
        UOP_MASK]
    = codegen_TEST_JNS_DEST,
    [UOP_TEST_JS_DEST &
        UOP_MASK]
    = codegen_TEST_JS_DEST,

    [UOP_FP_ENTER &
        UOP_MASK]
    = codegen_FP_ENTER,
    [UOP_MMX_ENTER &
        UOP_MASK]
    = codegen_MMX_ENTER,

    [UOP_FADD &
        UOP_MASK]
    = codegen_FADD,
    [UOP_FCOM &
        UOP_MASK]
    = codegen_FCOM,
    [UOP_FDIV &
        UOP_MASK]
    = codegen_FDIV,
    [UOP_FMUL &
        UOP_MASK]
    = codegen_FMUL,
    [UOP_FSUB &
        UOP_MASK]
    = codegen_FSUB,

    [UOP_FABS &
        UOP_MASK]
    = codegen_FABS,
    [UOP_FCHS &
        UOP_MASK]
    = codegen_FCHS,
    [UOP_FSQRT &
        UOP_MASK]
    = codegen_FSQRT,
    [UOP_FROUND_S &
        UOP_MASK]
    = codegen_FROUND_S,
    [UOP_FRNDINT &
        UOP_MASK]
    = codegen_FRNDINT,
    [UOP_FTST &
        UOP_MASK]
    = codegen_FTST,

    [UOP_PACKSSWB &
        UOP_MASK]
    = codegen_PACKSSWB,
    [UOP_PACKSSDW &
        UOP_MASK]
    = codegen_PACKSSDW,
    [UOP_PACKUSWB &
        UOP_MASK]
    = codegen_PACKUSWB,

    [UOP_PADDB &
        UOP_MASK]
    = codegen_PADDB,
    [UOP_PADDW &
        UOP_MASK]
    = codegen_PADDW,
    [UOP_PADDD &
        UOP_MASK]
    = codegen_PADDD,
    [UOP_PADDSB &
        UOP_MASK]
    = codegen_PADDSB,
    [UOP_PADDSW &
        UOP_MASK]
    = codegen_PADDSW,
    [UOP_PADDUSB &
        UOP_MASK]
    = codegen_PADDUSB,
    [UOP_PADDUSW &
        UOP_MASK]
    = codegen_PADDUSW,

    [UOP_PCMPEQB &
        UOP_MASK]
    = codegen_PCMPEQB,
    [UOP_PCMPEQW &
        UOP_MASK]
    = codegen_PCMPEQW,
    [UOP_PCMPEQD &
        UOP_MASK]
    = codegen_PCMPEQD,
    [UOP_PCMPGTB &
        UOP_MASK]
    = codegen_PCMPGTB,
    [UOP_PCMPGTW &
        UOP_MASK]
    = codegen_PCMPGTW,
    [UOP_PCMPGTD &
        UOP_MASK]
    = codegen_PCMPGTD,

    [UOP_PF2ID &
        UOP_MASK]
    = codegen_PF2ID,
    [UOP_PFADD &
        UOP_MASK]
    = codegen_PFADD,
    [UOP_PFCMPEQ &
        UOP_MASK]
    = codegen_PFCMPEQ,
    [UOP_PFCMPGE &
        UOP_MASK]
    = codegen_PFCMPGE,
    [UOP_PFCMPGT &
        UOP_MASK]
    = codegen_PFCMPGT,
    [UOP_PFMAX &
        UOP_MASK]
    = codegen_PFMAX,
    [UOP_PFMIN &
        UOP_MASK]
    = codegen_PFMIN,
    [UOP_PFMUL &
        UOP_MASK]
    = codegen_PFMUL,
    [UOP_PFRCP &
        UOP_MASK]
    = codegen_PFRCP,
    [UOP_PFRSQRT &
        UOP_MASK]
    = codegen_PFRSQRT,
    [UOP_PFSUB &
        UOP_MASK]
    = codegen_PFSUB,
    [UOP_PI2FD &
        UOP_MASK]
    = codegen_PI2FD,

    [UOP_PMADDWD &
        UOP_MASK]
    = codegen_PMADDWD,
    [UOP_PMULHW &
        UOP_MASK]
    = codegen_PMULHW,
    [UOP_PMULLW &
        UOP_MASK]
    = codegen_PMULLW,

    [UOP_PSLLW_IMM &
        UOP_MASK]
    = codegen_PSLLW_IMM,
    [UOP_PSLLD_IMM &
        UOP_MASK]
    = codegen_PSLLD_IMM,
    [UOP_PSLLQ_IMM &
        UOP_MASK]
    = codegen_PSLLQ_IMM,
    [UOP_PSRAW_IMM &
        UOP_MASK]
    = codegen_PSRAW_IMM,
    [UOP_PSRAD_IMM &
        UOP_MASK]
    = codegen_PSRAD_IMM,
    [UOP_PSRAQ_IMM &
        UOP_MASK]
    = codegen_PSRAQ_IMM,
    [UOP_PSRLW_IMM &
        UOP_MASK]
    = codegen_PSRLW_IMM,
    [UOP_PSRLD_IMM &
        UOP_MASK]
    = codegen_PSRLD_IMM,
    [UOP_PSRLQ_IMM &
        UOP_MASK]
    = codegen_PSRLQ_IMM,

    [UOP_PSUBB &
        UOP_MASK]
    = codegen_PSUBB,
    [UOP_PSUBW &
        UOP_MASK]
    = codegen_PSUBW,
    [UOP_PSUBD &
        UOP_MASK]
    = codegen_PSUBD,
    [UOP_PSUBSB &
        UOP_MASK]
    = codegen_PSUBSB,
    [UOP_PSUBSW &
        UOP_MASK]
    = codegen_PSUBSW,
    [UOP_PSUBUSB &
        UOP_MASK]
    = codegen_PSUBUSB,
    [UOP_PSUBUSW &
        UOP_MASK]
    = codegen_PSUBUSW,

    [UOP_PUNPCKHBW &
        UOP_MASK]
    = codegen_PUNPCKHBW,
    [UOP_PUNPCKHWD &
        UOP_MASK]
    = codegen_PUNPCKHWD,
    [UOP_PUNPCKHDQ &
        UOP_MASK]
    = codegen_PUNPCKHDQ,
    [UOP_PUNPCKLBW &
        UOP_MASK]
    = codegen_PUNPCKLBW,
    [UOP_PUNPCKLWD &
        UOP_MASK]
    = codegen_PUNPCKLWD,
    [UOP_PUNPCKLDQ &
        UOP_MASK]
    = codegen_PUNPCKLDQ,

    [UOP_NOP_BARRIER &
        UOP_MASK]
    = codegen_NOP,

    [UOP_BSWAP &
        UOP_MASK]
    = codegen_BSWAP,

    [UOP_PSRLW &
        UOP_MASK]
    = codegen_PSRLW,
    [UOP_PSRLD &
        UOP_MASK]
    = codegen_PSRLD,
    [UOP_PSRLQ &
        UOP_MASK]
    = codegen_PSRLQ,
    [UOP_PSRAW &
        UOP_MASK]
    = codegen_PSRAW,
    [UOP_PSRAD &
        UOP_MASK]
    = codegen_PSRAD,
    [UOP_PSLLW &
        UOP_MASK]
    = codegen_PSLLW,
    [UOP_PSLLD &
        UOP_MASK]
    = codegen_PSLLD,
    [UOP_PSLLQ &
        UOP_MASK]
    = codegen_PSLLQ,
    [UOP_BFX & UOP_MASK]  = codegen_BFX,
    [UOP_BFI & UOP_MASK]  = codegen_BFI,
    [UOP_IDIV & UOP_MASK] = codegen_IDIV
};

void
codegen_direct_read_8(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVZX_REG_ABS_32_8(block, host_reg, p);
}
void
codegen_direct_read_16(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVZX_REG_ABS_32_16(block, host_reg, p);
}
void
codegen_direct_read_32(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOV32_REG_ABS(block, host_reg, p);
}
void
codegen_direct_read_64(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVQ_XREG_ABS(block, host_reg, p);
}
void
codegen_direct_read_pointer(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOV64_REG_ABS(block, host_reg, p);
}
void
codegen_direct_read_double(codeblock_t *block, int host_reg, void *p)
{
    host_x86_MOVQ_XREG_ABS(block, host_reg, p);
}
void
codegen_direct_read_st_8(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    codegen_rflags_invalidate();
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOV8_REG_ABS_REG_REG_SHIFT(block, host_reg, offset, REG_RBP, REG_ECX, 0);
    host_x86_MOVZX_REG_32_8(block, host_reg, host_reg);
}
void
codegen_direct_read_st_64(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    codegen_rflags_invalidate();
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_XREG_ABS_REG_REG_SHIFT(block, host_reg, offset, REG_RBP, REG_ECX, 3);
}
void
codegen_direct_read_st_double(codeblock_t *block, int host_reg, void *base, int reg_idx)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    codegen_rflags_invalidate();
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_XREG_ABS_REG_REG_SHIFT(block, host_reg, offset, REG_RBP, REG_ECX, 3);
}

void
codegen_direct_write_8(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV8_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_16(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV16_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_32(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV32_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_64(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOVQ_ABS_XREG(block, p, host_reg);
}
void
codegen_direct_write_pointer(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV64_ABS_REG(block, p, host_reg);
}
void
codegen_direct_write_double(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOVQ_ABS_XREG(block, p, host_reg);
}
void
codegen_direct_write_st_8(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    codegen_rflags_invalidate();
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOV8_ABS_REG_REG_SHIFT_REG(block, offset, REG_RBP, REG_ECX, 0, host_reg);
}
void
codegen_direct_write_st_64(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    codegen_rflags_invalidate();
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_ABS_REG_REG_SHIFT_XREG(block, offset, REG_RBP, REG_ECX, 3, host_reg);
}
void
codegen_direct_write_st_double(codeblock_t *block, void *base, int reg_idx, int host_reg)
{
    int offset = (uintptr_t) base - (((uintptr_t) &cpu_state) + 128);

    codegen_rflags_invalidate();
    host_x86_MOV32_REG_BASE_OFFSET(block, REG_ECX, REG_RSP, IREG_TOP_diff_stack_offset);
    host_x86_ADD32_REG_IMM(block, REG_ECX, reg_idx);
    host_x86_AND32_REG_IMM(block, REG_ECX, 7);
    host_x86_MOVQ_ABS_REG_REG_SHIFT_XREG(block, offset, REG_RBP, REG_ECX, 3, host_reg);
}

static void
codegen_mem_emit_cold_flushes(codeblock_t *block, const mem_slowpath_stub_t *stub)
{
    for (int f = 0; f < stub->flush_count; f++) {
        const mem_cold_flush_t *cf = &stub->flushes[f];
        switch (cf->kind) {
            case COLD_FLUSH_GPR8:
                host_x86_MOV8_ABS_REG(block, cf->p, cf->host_reg);
                break;
            case COLD_FLUSH_GPR16:
                host_x86_MOV16_ABS_REG(block, cf->p, cf->host_reg);
                break;
            case COLD_FLUSH_GPR32:
                host_x86_MOV32_ABS_REG(block, cf->p, cf->host_reg);
                break;
            case COLD_FLUSH_GPR64:
                host_x86_MOV64_ABS_REG(block, cf->p, cf->host_reg);
                break;
            case COLD_FLUSH_XMM64:
                host_x86_MOVQ_ABS_XREG(block, cf->p, cf->host_reg);
                break;
            case COLD_FLUSH_XMM64_ST:
                codegen_direct_write_st_double(block, cf->p, cf->st_idx, cf->host_reg);
                break;
            default:
                fatal("codegen_mem_emit_cold_flushes: invalid flush kind %d\n", cf->kind);
        }
    }
}

void
codegen_direct_write_ptr(codeblock_t *block, void *p, int host_reg)
{
    host_x86_MOV64_ABS_REG(block, p, host_reg);
}

void
codegen_direct_read_16_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOV16_REG_BASE_OFFSET(block, host_reg, REG_ESP, stack_offset);
    host_x86_MOVZX_REG_32_16(block, host_reg, host_reg);
}
void
codegen_direct_read_32_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOV32_REG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}
void
codegen_direct_read_64_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOVQ_XREG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}
void
codegen_direct_read_pointer_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOV64_REG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}
void
codegen_direct_read_double_stack(codeblock_t *block, int host_reg, int stack_offset)
{
    host_x86_MOVQ_XREG_BASE_OFFSET(block, host_reg, REG_RSP, stack_offset);
}

void
codegen_direct_write_32_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOV32_BASE_OFFSET_REG(block, REG_RSP, stack_offset, host_reg);
}
void
codegen_direct_write_64_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOVQ_BASE_OFFSET_XREG(block, REG_RSP, stack_offset, host_reg);
}
void
codegen_direct_write_pointer_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOV64_BASE_OFFSET_REG(block, REG_RSP, stack_offset, host_reg);
}
void
codegen_direct_write_double_stack(codeblock_t *block, int stack_offset, int host_reg)
{
    host_x86_MOVQ_BASE_OFFSET_XREG(block, REG_RSP, stack_offset, host_reg);
}

void
codegen_set_jump_dest(UNUSED(codeblock_t *block), void *p)
{
    patch_disp32((uint32_t *) p, &block_write_data[block_pos]);
}

void
codegen_direct_write_8_imm(codeblock_t *block, void *p, uint8_t imm_data)
{
    host_x86_MOV8_ABS_IMM(block, p, imm_data);
}
void
codegen_direct_write_16_imm(codeblock_t *block, void *p, uint16_t imm_data)
{
    host_x86_MOV16_ABS_IMM(block, p, imm_data);
}
void
codegen_direct_write_32_imm(codeblock_t *block, void *p, uint32_t imm_data)
{
    host_x86_MOV32_ABS_IMM(block, p, imm_data);
}
void
codegen_direct_write_32_imm_stack(codeblock_t *block, int stack_offset, uint32_t imm_data)
{
    host_x86_MOV32_BASE_OFFSET_IMM(block, REG_ESP, stack_offset, imm_data);
}

#endif

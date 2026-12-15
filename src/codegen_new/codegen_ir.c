#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/plat_unused.h>

#include "codegen.h"
#include "codegen_allocator.h"
#include "codegen_backend.h"
#include "codegen_dump.h"
#include "codegen_ir.h"
#include "codegen_reg.h"
#include "x86_flags.h"

static uint32_t dump_orig_types[UOP_NR_MAX];
static uint32_t dump_orig_imms[UOP_NR_MAX];
static uint16_t dump_host_starts[UOP_NR_MAX];
static uint16_t dump_host_body_starts[UOP_NR_MAX];
static uint16_t dump_host_ends[UOP_NR_MAX];

extern int       has_ea;
static ir_data_t ir_block;

static int codegen_unroll_start;
int        codegen_unroll_count;
int        codegen_verify_active = 0;
static int codegen_unroll_first_instruction;

ir_data_t *
codegen_ir_init(void)
{
    ir_block.wr_pos = 0;

    codegen_unroll_count = 0;

    return &ir_block;
}

void
codegen_ir_set_unroll(int count, int start, int first_instruction)
{
    codegen_unroll_count             = count;
    codegen_unroll_start             = start;
    codegen_unroll_first_instruction = first_instruction;
}

static void
duplicate_uop(ir_data_t *ir, uop_t *uop, int offset)
{
    uop_t *new_uop = uop_alloc_unroll(ir, uop->type);

    if (!ir_reg_is_invalid(uop->src_reg_a))
        new_uop->src_reg_a = codegen_reg_read(uop->src_reg_a.reg);
    if (!ir_reg_is_invalid(uop->src_reg_b))
        new_uop->src_reg_b = codegen_reg_read(uop->src_reg_b.reg);
    if (!ir_reg_is_invalid(uop->src_reg_c))
        new_uop->src_reg_c = codegen_reg_read(uop->src_reg_c.reg);
    if (!ir_reg_is_invalid(uop->dest_reg_a))
        new_uop->dest_reg_a = codegen_reg_write(uop->dest_reg_a.reg, ir->wr_pos - 1);

    new_uop->type           = uop->type;
    new_uop->imm_data       = uop->imm_data;
    new_uop->p              = uop->p;
    new_uop->pc             = uop->pc;
    new_uop->guest_insn_idx = uop->guest_insn_idx;
    new_uop->guest_pc_off   = uop->guest_pc_off;
    new_uop->is_a16   = uop->is_a16;

    if (uop->jump_dest_uop != -1) {
        new_uop->jump_dest_uop = uop->jump_dest_uop + offset;
    }
}

static inline void
peephole_acquire_src_reg(ir_reg_t ir_reg)
{
    if (ir_reg.reg != IREG_INVALID) {
        reg_version_t *src_regv = &reg_version[ir_reg.version][IREG_GET_REG(ir_reg.reg)];
        src_regv->refcount++;
        if (src_regv->refcount > max_version_refcount)
            max_version_refcount = src_regv->refcount;
    }
}

static inline void
peephole_release_src_reg(ir_reg_t ir_reg)
{
    if (ir_reg.reg != IREG_INVALID) {
        reg_version_t *src_regv = &reg_version[ir_reg.version][IREG_GET_REG(ir_reg.reg)];
        src_regv->refcount--;
        if (!src_regv->refcount && ir_reg.version > 0 && !(src_regv->flags & REG_FLAGS_REQUIRED))
            add_to_dead_list(src_regv, IREG_GET_REG(ir_reg.reg), ir_reg.version);
    }
}

static inline int
reg_is_dword_trackable(ir_reg_t r)
{
    if (r.reg == IREG_INVALID || !reg_is_dword(r))
        return 0;
    int idx = IREG_GET_REG(r.reg);
    return idx != IREG_cycles && idx != IREG_exit_request;
}

static inline int
affine_dest_is_disposable(int dreg, uint16_t version)
{
    return ireg_is_volatile(dreg) ||
           (dreg == IREG_eaaddr && !(reg_version[version][dreg].flags & REG_FLAGS_REQUIRED));
}

static inline int
affine_base_live(ir_reg_t b, const uint16_t *cur_version)
{
    if (b.reg == IREG_INVALID)
        return 0;
    int idx = IREG_GET_REG(b.reg);
    return cur_version[idx] == b.version &&
           !(reg_version[b.version][idx].flags & (REG_FLAGS_DEAD | REG_FLAGS_ON_DEAD_LIST)) &&
           reg_version[b.version][idx].refcount < REG_REFCOUNT_MAX;
}

#define FLAG_LIVE_OP   (1 << 0)
#define FLAG_LIVE_RES  (1 << 1)
#define FLAG_LIVE_OP1  (1 << 2)
#define FLAG_LIVE_OP2  (1 << 3)
#define FLAGS_ALL_LIVE (FLAG_LIVE_OP | FLAG_LIVE_RES | FLAG_LIVE_OP1 | FLAG_LIVE_OP2)

static inline void
invalidate_dead_uop(uop_t *uop)
{
    if (uop->dest_reg_a.reg != IREG_INVALID) {
        int dreg = IREG_GET_REG(uop->dest_reg_a.reg);
        reg_version_t *dest_regv = &reg_version[uop->dest_reg_a.version][dreg];
        dest_regv->flags &= ~REG_FLAGS_REQUIRED;
        dest_regv->flags |= REG_FLAGS_DEAD;
    }
    peephole_release_src_reg(uop->src_reg_a);
    peephole_release_src_reg(uop->src_reg_b);
    peephole_release_src_reg(uop->src_reg_c);
    uop->src_reg_a = invalid_ir_reg;
    uop->src_reg_b = invalid_ir_reg;
    uop->src_reg_c = invalid_ir_reg;
    uop->dest_reg_a = invalid_ir_reg;
    uop->type = (uop->type & UOP_TYPE_JUMP_DEST) | UOP_INVALID;
    codegen_stats.uops_dse_killed++;
}

static int
flags_op_live_reads(uint32_t fop)
{
    switch (fop) {
        case FLAGS_UNKNOWN:
            return 0;
        case FLAGS_ZN8:
        case FLAGS_ZN16:
        case FLAGS_ZN32:
        case FLAGS_ROL8:
        case FLAGS_ROL16:
        case FLAGS_ROL32:
        case FLAGS_ROR8:
        case FLAGS_ROR16:
        case FLAGS_ROR32:
            return FLAG_LIVE_RES;
        case FLAGS_IMUL16:
        case FLAGS_IMUL32:
            return FLAG_LIVE_OP1 | FLAG_LIVE_OP2;
        default:
            return FLAG_LIVE_RES | FLAG_LIVE_OP1 | FLAG_LIVE_OP2;
    }
}

static int
cf_preserve_op(uint32_t fop)
{
    return fop == FLAGS_UNKNOWN ||
           (fop >= FLAGS_INC8 && fop <= FLAGS_DEC32);
}

static inline void
liveness_mark_src_reg(ir_reg_t reg, int *flags_ir_live, int *oldpc_live, int *pc_live, int *cf_live)
{
    if (reg.reg == IREG_INVALID)
        return;

    int sreg = IREG_GET_REG(reg.reg);
    if (sreg == IREG_flags_op)
        *flags_ir_live |= FLAG_LIVE_OP;
    else if (sreg == IREG_flags_res)
        *flags_ir_live |= FLAG_LIVE_RES;
    else if (sreg == IREG_flags_op1)
        *flags_ir_live |= FLAG_LIVE_OP1;
    else if (sreg == IREG_flags_op2)
        *flags_ir_live |= FLAG_LIVE_OP2;
    else if (sreg == IREG_flagsx)
        *cf_live = 1;
    else if (sreg == IREG_oldpc)
        *oldpc_live = 1;
    else if (sreg == IREG_pc)
        *pc_live = 1;
}

static int
is_full_flags_kill_op(uint32_t fop)
{
    return fop == FLAGS_ADD8 || fop == FLAGS_ADD16 || fop == FLAGS_ADD32 ||
           fop == FLAGS_SUB8 || fop == FLAGS_SUB16 || fop == FLAGS_SUB32 ||
           fop == FLAGS_ZN8 || fop == FLAGS_ZN16 || fop == FLAGS_ZN32;
}

static int
reg_reads_flags(ir_reg_t r)
{
    if (r.reg == IREG_INVALID)
        return 0;
    int idx = IREG_GET_REG(r.reg);
    return idx == IREG_flags_op || idx == IREG_flags_res ||
           idx == IREG_flags_op1 || idx == IREG_flags_op2 ||
           idx == IREG_flagsx || idx == IREG_flags;
}

static void
codegen_ir_compute_entry_flags_kill(const ir_data_t *ir, codeblock_t *block)
{
    block->entry_flags_kill     = 0;
    block->entry_flags_kill_len = 0;

    if (block->ins == 0)
        return;

    for (int i = 0; i < ir->wr_pos; i++) {
        const uop_t *u = &ir->uops[i];
        uint32_t     m = u->type & UOP_MASK;

        if (m == UOP_INVALID)
            continue;

        if (m == (UOP_LOOP_LABEL & UOP_MASK) || m == (UOP_LOOP_JMP & UOP_MASK) ||
            (u->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP | UOP_TYPE_JUMP_DEST)))
            break;

        if (reg_reads_flags(u->src_reg_a) || reg_reads_flags(u->src_reg_b) || reg_reads_flags(u->src_reg_c))
            break;

        if (u->dest_reg_a.reg != IREG_INVALID && IREG_GET_REG(u->dest_reg_a.reg) == IREG_flags_op) {
            if (m == (UOP_MOV_IMM & UOP_MASK) && is_full_flags_kill_op(u->imm_data) &&
                u->guest_insn_idx < block->ins && codegen_instructions[u->guest_insn_idx].len > 0) {
                uint32_t end_off = (codegen_instructions[u->guest_insn_idx].pc - codegen_instructions[0].pc) +
                                   codegen_instructions[u->guest_insn_idx].len;
                if (end_off > 0 && end_off <= 64) {
                    block->entry_flags_kill     = 1;
                    block->entry_flags_kill_len = (uint8_t) end_off;
                }
            }
            break;
        }
    }
}

static int
codegen_exit_target_kills_flags(codeblock_t *block, uint32_t target_pc, int apply_mark)
{
    if (codegen_verify_active || target_pc == BLOCK_PC_INVALID)
        return 0;

    uint32_t target_lin = block->_cs + target_pc;

    if (target_lin == block->pc)
        return block->entry_flags_kill != 0;

    if ((block->flags & CODEBLOCK_BYTE_MASK) || ((target_lin ^ block->pc) & ~0xfffu) != 0)
        return 0;

    uint32_t     target_phys = (block->phys & ~0xfffu) | (target_lin & 0xfffu);
    codeblock_t *dst         = codeblock_tree_find(target_phys, block->_cs);

    if (!dst || !dst->valid || dst->pc != target_lin ||
        ((dst->status ^ block->status) & CPU_STATUS_FLAGS) ||
        (dst->flags & (CODEBLOCK_IN_DIRTY_LIST | CODEBLOCK_BYTE_MASK)) ||
        !(dst->flags & CODEBLOCK_WAS_RECOMPILED) ||
        !dst->entry_flags_kill || !dst->entry_flags_kill_len ||
        ((target_lin & 0xfffu) + dst->entry_flags_kill_len > 0x1000u) ||
        (pages[block->phys >> 12].dirty_mask & dst->page_mask) != 0)
        return 0;

    if (apply_mark) {
        codegen_mark_code_present(block, target_lin, dst->entry_flags_kill_len);
        pages[block->phys >> 12].code_present_mask |= block->page_mask;
    }

    return 1;
}

void
codegen_ir_optimize_liveness(ir_data_t *ir, int tail_flags_dead)
{
    int flags_barrier_live = tail_flags_dead ? 0 : FLAGS_ALL_LIVE;
    int flags_ir_live      = 0;
    int pc_live            = 1;
    int oldpc_live         = 0;
    int cf_live            = tail_flags_dead ? 0 : 1;

    for (int c = ir->wr_pos - 1; c >= 0; c--) {
        uop_t *uop = &ir->uops[c];

        if ((uop->type & UOP_MASK) == UOP_INVALID)
            continue;

        if ((uop->type & UOP_MASK) == (UOP_REBUILD_C & UOP_MASK)) {
            if (!cf_live) {
                codegen_stats.uops_rebuild_c_elided++;
                invalidate_dead_uop(uop);
                continue;
            }
            flags_barrier_live = FLAGS_ALL_LIVE;
            continue;
        }

        /* Invalidate liveness optimizations across barriers, branches, and loop boundaries.
           At these points, architectural flags and PC states must be live unless the
           barrier is a fast-path memory access whose cold stub materializes oldpc/pc on
           x86-64 (lazy flags and cf_live still stay live across faulting memory
           accesses so exception handlers rebuild accurate EFLAGS), a non-faulting
           control barrier, or a block exit whose successors all overwrite all flags. */
        if (uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP_DEST | UOP_TYPE_JUMP)) {
            uint32_t m                 = uop->type & UOP_MASK;
            int      is_dead_tail_exit = tail_flags_dead &&
                                         (m == (UOP_EXIT_BLOCK & UOP_MASK) ||
                                          ((uop->type & UOP_TYPE_JUMP) &&
                                           uop->jump_dest_uop >= 0 && uop->jump_dest_uop < ir->wr_pos &&
                                           (ir->uops[uop->jump_dest_uop].type & UOP_MASK) == (UOP_EXIT_BLOCK & UOP_MASK)));
            if (!is_dead_tail_exit) {
                flags_barrier_live = FLAGS_ALL_LIVE;
                cf_live            = 1;
            }
#if defined __amd64__ || defined _M_X64
            if (!uop_is_mem_access(uop->type) || (uop->type & UOP_TYPE_JUMP_DEST))
                pc_live = 1;
            if ((uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER)) &&
                !uop_is_mem_access(uop->type) &&
                !uop_is_non_faulting_barrier(uop->type))
                oldpc_live = 1;
#else
            pc_live = 1;
            if ((uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER)) &&
                !uop_is_non_faulting_barrier(uop->type))
                oldpc_live = 1;
#endif
            liveness_mark_src_reg(uop->src_reg_a, &flags_ir_live, &oldpc_live, &pc_live, &cf_live);
            liveness_mark_src_reg(uop->src_reg_b, &flags_ir_live, &oldpc_live, &pc_live, &cf_live);
            liveness_mark_src_reg(uop->src_reg_c, &flags_ir_live, &oldpc_live, &pc_live, &cf_live);
            continue;
        }

        /* Check destination register write for dead store elimination */
        if (uop->dest_reg_a.reg != IREG_INVALID) {
            int dreg       = IREG_GET_REG(uop->dest_reg_a.reg);
            int version    = uop->dest_reg_a.version;
            int refcount   = reg_version[version][dreg].refcount;
            int required   = (reg_version[version][dreg].flags & REG_FLAGS_REQUIRED) != 0;
            int flags_live = flags_barrier_live | flags_ir_live;

            if (dreg == IREG_flags_op) {
                if (!(flags_live & FLAG_LIVE_OP) && refcount == 0) {
                    invalidate_dead_uop(uop);
                    continue;
                }
                if (!(flags_barrier_live & FLAG_LIVE_OP))
                    reg_version[version][dreg].flags &= ~REG_FLAGS_REQUIRED;
                flags_ir_live      &= ~FLAG_LIVE_OP;
                flags_barrier_live &= ~FLAG_LIVE_OP;
                if ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK)) {
                    flags_barrier_live &= flags_op_live_reads(uop->imm_data);
                    if (!cf_preserve_op(uop->imm_data))
                        cf_live = 0;
                }
            } else if (dreg == IREG_flags_res) {
                if (!(flags_live & FLAG_LIVE_RES) && refcount == 0) {
                    invalidate_dead_uop(uop);
                    continue;
                }
                if (!(flags_barrier_live & FLAG_LIVE_RES))
                    reg_version[version][dreg].flags &= ~REG_FLAGS_REQUIRED;
                flags_ir_live      &= ~FLAG_LIVE_RES;
                flags_barrier_live &= ~FLAG_LIVE_RES;
            } else if (dreg == IREG_flags_op1) {
                if (!(flags_live & FLAG_LIVE_OP1) && refcount == 0) {
                    invalidate_dead_uop(uop);
                    continue;
                }
                if (!(flags_barrier_live & FLAG_LIVE_OP1))
                    reg_version[version][dreg].flags &= ~REG_FLAGS_REQUIRED;
                flags_ir_live      &= ~FLAG_LIVE_OP1;
                flags_barrier_live &= ~FLAG_LIVE_OP1;
            } else if (dreg == IREG_flags_op2) {
                if (!(flags_live & FLAG_LIVE_OP2) && refcount == 0) {
                    invalidate_dead_uop(uop);
                    continue;
                }
                if (!(flags_barrier_live & FLAG_LIVE_OP2))
                    reg_version[version][dreg].flags &= ~REG_FLAGS_REQUIRED;
                flags_ir_live      &= ~FLAG_LIVE_OP2;
                flags_barrier_live &= ~FLAG_LIVE_OP2;
            } else if (dreg == IREG_oldpc) {
                if (!oldpc_live && refcount == 0 && !required) {
                    invalidate_dead_uop(uop);
                    continue;
                }
                oldpc_live = 0;
            } else if (dreg == IREG_pc) {
                if (!pc_live && refcount == 0 && !required) {
                    invalidate_dead_uop(uop);
                    continue;
                }
                pc_live = 0;
            }
        }

        /* Check source registers to mark inputs as live */
        liveness_mark_src_reg(uop->src_reg_a, &flags_ir_live, &oldpc_live, &pc_live, &cf_live);
        liveness_mark_src_reg(uop->src_reg_b, &flags_ir_live, &oldpc_live, &pc_live, &cf_live);
        liveness_mark_src_reg(uop->src_reg_c, &flags_ir_live, &oldpc_live, &pc_live, &cf_live);
    }
}


void
codegen_ir_peephole(ir_data_t *ir)
{
    uint32_t const_val[IREG_COUNT];
    uint16_t const_version[IREG_COUNT];
    uint8_t  const_valid[IREG_COUNT];
    uint16_t cur_version[IREG_COUNT];
    ir_reg_t affine_base[IREG_COUNT];
    uint32_t affine_disp[IREG_COUNT];
    uint16_t affine_ver[IREG_COUNT];
    uint8_t  affine_valid[IREG_COUNT];

    memset(const_valid, 0, sizeof(const_valid));
    memset(cur_version, 0, sizeof(cur_version));
    memset(affine_valid, 0, sizeof(affine_valid));

    for (int c = 0; c < ir->wr_pos; c++) {
        uop_t *uop = &ir->uops[c];

        if ((uop->type & UOP_MASK) == UOP_INVALID)
            continue;

        uint32_t uop_masked = uop->type & UOP_MASK;

        if (uop_masked == (UOP_LOOP_LABEL & UOP_MASK) ||
            uop_masked == (UOP_LOOP_JMP & UOP_MASK)) {
            memset(const_valid, 0, sizeof(const_valid));
            memset(affine_valid, 0, sizeof(affine_valid));
            continue;
        }

        /* Fold constant and affine base+disp addresses into memory uOps without
           wiping register tracking across non-faulting memory accesses. */
        if (uop_is_mem_access(uop->type)) {
            if (uop_masked == (UOP_MEM_LOAD_REG & UOP_MASK) ||
                uop_masked == (UOP_MEM_STORE_REG & UOP_MASK) ||
                uop_masked == (UOP_MEM_LOAD_SINGLE & UOP_MASK) ||
                uop_masked == (UOP_MEM_LOAD_DOUBLE & UOP_MASK) ||
                uop_masked == (UOP_MEM_STORE_SINGLE & UOP_MASK) ||
                uop_masked == (UOP_MEM_STORE_DOUBLE & UOP_MASK)) {
                int src_b_is_const = 0;
                uint32_t c_val_b = 0;
                if (uop->src_reg_b.reg != IREG_INVALID && reg_is_integer(uop->src_reg_b)) {
                    int breg = IREG_GET_REG(uop->src_reg_b.reg);
                    if (const_valid[breg] && const_version[breg] == uop->src_reg_b.version) {
                        src_b_is_const = 1;
                        c_val_b        = const_val[breg];
                    }
                }
                if (src_b_is_const) {
                    if (uop_masked == (UOP_MEM_LOAD_REG & UOP_MASK) &&
                        reg_is_integer(uop->dest_reg_a) &&
                        (!uop->is_a16 || uop->imm_data == 0)) {
                        peephole_release_src_reg(uop->src_reg_b);
                        uop->src_reg_b = invalid_ir_reg;
                        uop->imm_data += c_val_b;
                        uop->type = (uop->type & ~UOP_MASK) | (UOP_MEM_LOAD_ABS & UOP_MASK) | UOP_TYPE_PARAMS_IMM;
                        codegen_stats.uops_peephole_folded++;
                    } else if (uop_masked == (UOP_MEM_STORE_REG & UOP_MASK) &&
                               reg_is_integer(uop->src_reg_c) && !uop->is_a16) {
                        peephole_release_src_reg(uop->src_reg_b);
                        uop->src_reg_b = uop->src_reg_c;
                        uop->src_reg_c = invalid_ir_reg;
                        uop->imm_data += c_val_b;
                        uop->type = (uop->type & ~UOP_MASK) | (UOP_MEM_STORE_ABS & UOP_MASK) | UOP_TYPE_PARAMS_IMM;
                        codegen_stats.uops_peephole_folded++;
                    }
                } else if (!uop->is_a16 && uop->src_reg_b.reg != IREG_INVALID) {
                    int breg = IREG_GET_REG(uop->src_reg_b.reg);
                    if (affine_valid[breg] && affine_ver[breg] == uop->src_reg_b.version &&
                        affine_base_live(affine_base[breg], cur_version)) {
                        peephole_acquire_src_reg(affine_base[breg]);
                        peephole_release_src_reg(uop->src_reg_b);
                        uop->src_reg_b = affine_base[breg];
                        uop->imm_data += affine_disp[breg];
                        uop->type |= UOP_TYPE_PARAMS_IMM;
                        codegen_stats.uops_peephole_folded++;
                    }
                }
            } else if ((uop_masked == (UOP_MEM_STORE_IMM_8 & UOP_MASK) ||
                        uop_masked == (UOP_MEM_STORE_IMM_16 & UOP_MASK) ||
                        uop_masked == (UOP_MEM_STORE_IMM_32 & UOP_MASK)) &&
                       !uop->is_a16 && uop->src_reg_b.reg != IREG_INVALID) {
                /* MEM_STORE_IMM_* stores the immediate value (not an offset) in imm_data;
                   only zero-disp copy-prop of src_reg_b is safe here. */
                int breg = IREG_GET_REG(uop->src_reg_b.reg);
                if (affine_valid[breg] && affine_ver[breg] == uop->src_reg_b.version &&
                    affine_disp[breg] == 0 && affine_base_live(affine_base[breg], cur_version)) {
                    peephole_acquire_src_reg(affine_base[breg]);
                    peephole_release_src_reg(uop->src_reg_b);
                    uop->src_reg_b = affine_base[breg];
                    codegen_stats.uops_peephole_folded++;
                }
            }
            if (uop->dest_reg_a.reg != IREG_INVALID) {
                int dreg = IREG_GET_REG(uop->dest_reg_a.reg);
                cur_version[dreg]  = uop->dest_reg_a.version;
                const_valid[dreg]  = 0;
                affine_valid[dreg] = 0;
            }
            continue;
        }

        /* Zero-displacement copy-propagation into comparisons, tests, and SETCC
           before clearing tracking on barriers/branches. */
        if ((uop_masked >= (UOP_CMP_JB_DEST & UOP_MASK) && uop_masked <= (UOP_CMP_IMM_JNLE_DEST & UOP_MASK)) ||
            uop_masked == (UOP_CMP_IMM_JZ & UOP_MASK) ||
            uop_masked == (UOP_CMP_JB & UOP_MASK) ||
            uop_masked == (UOP_CMP_JNBE & UOP_MASK) ||
            uop_masked == (UOP_TEST_JNS_DEST & UOP_MASK) ||
            uop_masked == (UOP_TEST_JS_DEST & UOP_MASK) ||
            uop_masked == (UOP_SETCC & UOP_MASK)) {
            if (uop->src_reg_a.reg != IREG_INVALID) {
                int areg = IREG_GET_REG(uop->src_reg_a.reg);
                if (affine_valid[areg] && affine_ver[areg] == uop->src_reg_a.version &&
                    affine_disp[areg] == 0 && affine_base_live(affine_base[areg], cur_version)) {
                    peephole_acquire_src_reg(affine_base[areg]);
                    peephole_release_src_reg(uop->src_reg_a);
                    uop->src_reg_a = affine_base[areg];
                    codegen_stats.uops_peephole_folded++;
                }
            }
            if (uop->src_reg_b.reg != IREG_INVALID) {
                int breg = IREG_GET_REG(uop->src_reg_b.reg);
                if (affine_valid[breg] && affine_ver[breg] == uop->src_reg_b.version &&
                    affine_disp[breg] == 0 && affine_base_live(affine_base[breg], cur_version)) {
                    peephole_acquire_src_reg(affine_base[breg]);
                    peephole_release_src_reg(uop->src_reg_b);
                    uop->src_reg_b = affine_base[breg];
                    codegen_stats.uops_peephole_folded++;
                }
            }
        }

        /* Invalidate constants and affine bases across barriers, branches, and jump targets */
        if (uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP_DEST | UOP_TYPE_JUMP)) {
            memset(const_valid, 0, sizeof(const_valid));
            memset(affine_valid, 0, sizeof(affine_valid));
            if (uop->dest_reg_a.reg != IREG_INVALID) {
                cur_version[IREG_GET_REG(uop->dest_reg_a.reg)] = uop->dest_reg_a.version;
            }
            continue;
        }

        /* 1. Self-cancelling operations: XOR R, R or SUB R, R -> MOV_IMM 0 (integer) */
        if (uop_masked == (UOP_XOR & UOP_MASK) || uop_masked == (UOP_SUB & UOP_MASK)) {
            if (uop->src_reg_a.reg != IREG_INVALID &&
                reg_is_integer(uop->dest_reg_a) &&
                uop->src_reg_a.reg == uop->src_reg_b.reg &&
                uop->src_reg_a.version == uop->src_reg_b.version) {
                peephole_release_src_reg(uop->src_reg_a);
                peephole_release_src_reg(uop->src_reg_b);
                uop->type = (uop->type & ~UOP_MASK) | (UOP_MOV_IMM & UOP_MASK);
                uop->type |= UOP_TYPE_PARAMS_IMM;
                uop->imm_data  = 0;
                uop->src_reg_a = invalid_ir_reg;
                uop->src_reg_b = invalid_ir_reg;

                codegen_stats.uops_peephole_folded++;
                goto update_dest;
            }
        }

        /* 2. Check if src_reg_a / src_reg_b have known constants (integer) */
        int      src_a_is_const = 0;
        uint32_t c_val_a        = 0;
        if (uop->src_reg_a.reg != IREG_INVALID && reg_is_integer(uop->src_reg_a)) {
            int sreg = IREG_GET_REG(uop->src_reg_a.reg);
            if (const_valid[sreg] && const_version[sreg] == uop->src_reg_a.version) {
                src_a_is_const = 1;
                c_val_a        = const_val[sreg];
            }
        }
        int      src_b_is_const = 0;
        uint32_t c_val_b        = 0;
        if (uop->src_reg_b.reg != IREG_INVALID && reg_is_integer(uop->src_reg_b)) {
            int sreg = IREG_GET_REG(uop->src_reg_b.reg);
            if (const_valid[sreg] && const_version[sreg] == uop->src_reg_b.version) {
                src_b_is_const = 1;
                c_val_b        = const_val[sreg];
            }
        }

        /* 2b. Constant and affine folding for UOP_LEA_SIB */
        if (uop_masked == (UOP_LEA_SIB & UOP_MASK)) {
            if (src_a_is_const) {
                uop->imm_data += c_val_a;
                peephole_release_src_reg(uop->src_reg_a);
                uop->src_reg_a = invalid_ir_reg;
                src_a_is_const = 0;
                codegen_stats.uops_peephole_folded++;
            }
            if (src_b_is_const) {
                int scale = (int) ((uop->type >> UOP_SIB_SCALE_SHIFT) & 3);
                uop->imm_data += (c_val_b << scale);
                peephole_release_src_reg(uop->src_reg_b);
                uop->src_reg_b = invalid_ir_reg;
                uop->type &= ~UOP_SIB_SCALE_MASK;
                src_b_is_const = 0;
                if (ir_reg_is_invalid(uop->src_reg_a)) {
                    uop->type = (uop->type & ~UOP_MASK) | (UOP_MOV_IMM & UOP_MASK) | UOP_TYPE_PARAMS_IMM;
                } else if (uop->imm_data == 0) {
                    uop->type = (uop->type & ~(UOP_MASK | UOP_TYPE_PARAMS_IMM)) | (UOP_MOV & UOP_MASK);
                } else {
                    uop->type = (uop->type & ~UOP_MASK) | (UOP_ADD_IMM & UOP_MASK) | UOP_TYPE_PARAMS_IMM;
                }
                uop_masked = uop->type & UOP_MASK;
                codegen_stats.uops_peephole_folded++;
                if (uop_masked == (UOP_MOV_IMM & UOP_MASK))
                    goto update_dest;
            } else {
                if (uop->src_reg_a.reg != IREG_INVALID) {
                    int areg = IREG_GET_REG(uop->src_reg_a.reg);
                    if (affine_valid[areg] && affine_ver[areg] == uop->src_reg_a.version &&
                        affine_base_live(affine_base[areg], cur_version)) {
                        peephole_acquire_src_reg(affine_base[areg]);
                        peephole_release_src_reg(uop->src_reg_a);
                        uop->src_reg_a = affine_base[areg];
                        uop->imm_data += affine_disp[areg];
                        codegen_stats.uops_peephole_folded++;
                    }
                }
                if (uop->src_reg_b.reg != IREG_INVALID) {
                    int breg = IREG_GET_REG(uop->src_reg_b.reg);
                    if (affine_valid[breg] && affine_ver[breg] == uop->src_reg_b.version &&
                        affine_disp[breg] == 0 && affine_base_live(affine_base[breg], cur_version)) {
                        peephole_acquire_src_reg(affine_base[breg]);
                        peephole_release_src_reg(uop->src_reg_b);
                        uop->src_reg_b = affine_base[breg];
                        codegen_stats.uops_peephole_folded++;
                    }
                }
            }
        }

        /* 3. Constant propagation into ALU, BFX/BFI, and MOV operations (integer) */
        if ((uop->dest_reg_a.reg != IREG_INVALID) && reg_is_integer(uop->dest_reg_a)) {
            int      folded = 0;
            uint32_t res    = 0;

            if (src_a_is_const && src_b_is_const) {
                if (uop_masked == (UOP_ADD & UOP_MASK)) {
                    res    = c_val_a + c_val_b;
                    folded = 1;
                } else if (uop_masked == (UOP_SUB & UOP_MASK)) {
                    res    = c_val_a - c_val_b;
                    folded = 1;
                } else if (uop_masked == (UOP_AND & UOP_MASK)) {
                    res    = c_val_a & c_val_b;
                    folded = 1;
                } else if (uop_masked == (UOP_OR & UOP_MASK)) {
                    res    = c_val_a | c_val_b;
                    folded = 1;
                } else if (uop_masked == (UOP_XOR & UOP_MASK)) {
                    res    = c_val_a ^ c_val_b;
                    folded = 1;
                } else if (uop_masked == (UOP_SHL & UOP_MASK)) {
                    res    = c_val_a << (c_val_b & 31);
                    folded = 1;
                } else if (uop_masked == (UOP_SHR & UOP_MASK)) {
                    res    = c_val_a >> (c_val_b & 31);
                    folded = 1;
                } else if (uop_masked == (UOP_SAR & UOP_MASK)) {
                    res    = (uint32_t) (((int32_t) c_val_a) >> (c_val_b & 31));
                    folded = 1;
                } else if (uop_masked == (UOP_BFI & UOP_MASK)) {
                    int      lsb   = uop->imm_data & 0xff;
                    int      width = (uop->imm_data >> 8) & 0xff;
                    uint32_t mask  = ((width >= 32) ? 0xffffffffu : ((1u << width) - 1u)) << lsb;
                    res            = (c_val_a & ~mask) | ((c_val_b << lsb) & mask);
                    folded         = 1;
                }
            } else if (src_a_is_const) {
                if (uop_masked == (UOP_MOV & UOP_MASK)) {
                    res    = c_val_a;
                    folded = 1;
                } else if (uop_masked == (UOP_BFX & UOP_MASK)) {
                    int      lsb       = uop->imm_data & 0xff;
                    int      width     = (uop->imm_data >> 8) & 0xff;
                    int      is_signed = (uop->imm_data >> 16) & 1;
                    uint32_t mask      = (width >= 32) ? 0xffffffffu : ((1u << width) - 1u);
                    res                = (c_val_a >> lsb) & mask;
                    if (is_signed && width > 0 && width < 32 && (res & (1u << (width - 1))))
                        res |= ~mask;
                    folded = 1;
                } else if (uop_masked == (UOP_ADD_IMM & UOP_MASK)) {
                    res    = c_val_a + uop->imm_data;
                    folded = 1;
                } else if (uop_masked == (UOP_SUB_IMM & UOP_MASK)) {
                    res    = c_val_a - uop->imm_data;
                    folded = 1;
                } else if (uop_masked == (UOP_AND_IMM & UOP_MASK)) {
                    res    = c_val_a & uop->imm_data;
                    folded = 1;
                } else if (uop_masked == (UOP_OR_IMM & UOP_MASK)) {
                    res    = c_val_a | uop->imm_data;
                    folded = 1;
                } else if (uop_masked == (UOP_XOR_IMM & UOP_MASK)) {
                    res    = c_val_a ^ uop->imm_data;
                    folded = 1;
                } else if (uop_masked == (UOP_SHL_IMM & UOP_MASK)) {
                    res    = c_val_a << (uop->imm_data & 31);
                    folded = 1;
                } else if (uop_masked == (UOP_SHR_IMM & UOP_MASK)) {
                    res    = c_val_a >> (uop->imm_data & 31);
                    folded = 1;
                } else if (uop_masked == (UOP_SAR_IMM & UOP_MASK)) {
                    res    = (uint32_t) (((int32_t) c_val_a) >> (uop->imm_data & 31));
                    folded = 1;
                } else if (uop_masked == (UOP_IMUL_IMM & UOP_MASK)) {
                    res    = c_val_a * uop->imm_data;
                    folded = 1;
                }
            }
            if (!folded && (src_a_is_const ^ src_b_is_const) &&
                uop->src_reg_a.reg != IREG_INVALID && uop->src_reg_b.reg != IREG_INVALID &&
                reg_is_integer(uop->src_reg_a) && reg_is_integer(uop->src_reg_b)) {
                int      can_fold_imm = 0;
                uint32_t imm_op       = 0;
                uint32_t k            = src_b_is_const ? c_val_b : c_val_a;
                int      is_comm      = (uop_masked == (UOP_ADD & UOP_MASK) ||
                                         uop_masked == (UOP_AND & UOP_MASK) ||
                                         uop_masked == (UOP_OR & UOP_MASK) ||
                                         uop_masked == (UOP_XOR & UOP_MASK));
                if (src_a_is_const && is_comm) {
                    ir_reg_t tmp   = uop->src_reg_a;
                    uop->src_reg_a = uop->src_reg_b;
                    uop->src_reg_b = tmp;
                    src_a_is_const = 0;
                    src_b_is_const = 1;
                }
                if (src_b_is_const) {
                    if (uop_masked == (UOP_ADD & UOP_MASK)) {
                        imm_op       = UOP_ADD_IMM;
                        can_fold_imm = 1;
                    } else if (uop_masked == (UOP_SUB & UOP_MASK)) {
                        imm_op       = UOP_SUB_IMM;
                        can_fold_imm = 1;
                    } else if (uop_masked == (UOP_AND & UOP_MASK)) {
                        imm_op       = UOP_AND_IMM;
                        can_fold_imm = 1;
                    } else if (uop_masked == (UOP_OR & UOP_MASK)) {
                        imm_op       = UOP_OR_IMM;
                        can_fold_imm = 1;
                    } else if (uop_masked == (UOP_XOR & UOP_MASK)) {
                        imm_op       = UOP_XOR_IMM;
                        can_fold_imm = 1;
                    }
                }
                if (can_fold_imm) {
                    peephole_release_src_reg(uop->src_reg_b);
                    uop->src_reg_b = invalid_ir_reg;
                    uop->type      = (uop->type & ~UOP_MASK) | (imm_op & UOP_MASK) | UOP_TYPE_PARAMS_IMM;
                    uop->imm_data  = k;
                    uop_masked     = uop->type & UOP_MASK;
                    codegen_stats.uops_peephole_folded++;
                }
            }

            if (!folded && uop_masked == (UOP_AND_IMM & UOP_MASK) && uop->imm_data == 0) {
                res    = 0;
                folded = 1;
            } else if (!folded && uop->src_reg_a.reg != IREG_INVALID && reg_is_integer(uop->src_reg_a) &&
                       ((uop->imm_data == 0 &&
                         (uop_masked == (UOP_ADD_IMM & UOP_MASK) || uop_masked == (UOP_SUB_IMM & UOP_MASK) ||
                          uop_masked == (UOP_OR_IMM & UOP_MASK) || uop_masked == (UOP_XOR_IMM & UOP_MASK) ||
                          uop_masked == (UOP_SHL_IMM & UOP_MASK) || uop_masked == (UOP_SHR_IMM & UOP_MASK) ||
                          uop_masked == (UOP_SAR_IMM & UOP_MASK))) ||
                        (uop_masked == (UOP_AND_IMM & UOP_MASK) && uop->imm_data == 0xffffffffu))) {
                /* Identity immediate -> UOP_MOV (eligible for zero-cost register rename) */
                uop->type     = (uop->type & ~(UOP_MASK | UOP_TYPE_PARAMS_IMM)) | (UOP_MOV & UOP_MASK);
                uop->imm_data = 0;
                uop_masked    = uop->type & UOP_MASK;
                codegen_stats.uops_peephole_folded++;
            }

            if (folded) {
                codegen_stats.uops_peephole_folded++;
                peephole_release_src_reg(uop->src_reg_a);
                if (uop->src_reg_b.reg != IREG_INVALID)
                    peephole_release_src_reg(uop->src_reg_b);
                uop->type = (uop->type & ~UOP_MASK) | (UOP_MOV_IMM & UOP_MASK);
                uop->type |= UOP_TYPE_PARAMS_IMM;
                uop->imm_data  = res;
                uop->src_reg_a = invalid_ir_reg;
                uop->src_reg_b = invalid_ir_reg;
                uop_masked     = uop->type & UOP_MASK;
                goto update_dest;
            }

            /* Affine chaining on UOP_ADD_IMM / UOP_SUB_IMM */
            if (!src_a_is_const &&
                (uop_masked == (UOP_ADD_IMM & UOP_MASK) || uop_masked == (UOP_SUB_IMM & UOP_MASK)) &&
                uop->src_reg_a.reg != IREG_INVALID) {
                int areg = IREG_GET_REG(uop->src_reg_a.reg);
                if (affine_valid[areg] && affine_ver[areg] == uop->src_reg_a.version &&
                    affine_base_live(affine_base[areg], cur_version)) {
                    uint32_t delta    = (uop_masked == (UOP_SUB_IMM & UOP_MASK))
                                            ? (uint32_t) (-(int32_t) uop->imm_data)
                                            : (uint32_t) uop->imm_data;
                    uint32_t new_disp = affine_disp[areg] + delta;
                    peephole_acquire_src_reg(affine_base[areg]);
                    peephole_release_src_reg(uop->src_reg_a);
                    uop->src_reg_a = affine_base[areg];
                    if (new_disp == 0) {
                        uop->type     = (uop->type & ~(UOP_MASK | UOP_TYPE_PARAMS_IMM)) | (UOP_MOV & UOP_MASK);
                        uop->imm_data = 0;
                    } else {
                        uop->type     = (uop->type & ~UOP_MASK) | (UOP_ADD_IMM & UOP_MASK) | UOP_TYPE_PARAMS_IMM;
                        uop->imm_data = new_disp;
                    }
                    uop_masked = uop->type & UOP_MASK;
                    codegen_stats.uops_peephole_folded++;
                }
            }
        }

update_dest:
        /* 4. Update or invalidate constant and affine tracking on write */
        if (uop->dest_reg_a.reg != IREG_INVALID) {
            int dreg = IREG_GET_REG(uop->dest_reg_a.reg);
            cur_version[dreg] = uop->dest_reg_a.version;
            if (uop_masked == (UOP_MOV_IMM & UOP_MASK) && reg_is_integer(uop->dest_reg_a)) {
                const_val[dreg]     = uop->imm_data;
                const_version[dreg] = uop->dest_reg_a.version;
                const_valid[dreg]   = 1;
                affine_valid[dreg]  = 0;
            } else {
                const_valid[dreg] = 0;
                if (affine_dest_is_disposable(dreg, uop->dest_reg_a.version) &&
                    reg_is_dword_trackable(uop->dest_reg_a) && reg_is_dword_trackable(uop->src_reg_a)) {
                    int sreg = IREG_GET_REG(uop->src_reg_a.reg);
                    if (uop_masked == (UOP_MOV & UOP_MASK)) {
                        if (affine_valid[sreg] && affine_ver[sreg] == uop->src_reg_a.version &&
                            affine_base_live(affine_base[sreg], cur_version)) {
                            affine_base[dreg] = affine_base[sreg];
                            affine_disp[dreg] = affine_disp[sreg];
                        } else {
                            affine_base[dreg] = uop->src_reg_a;
                            affine_disp[dreg] = 0;
                        }
                        affine_ver[dreg]   = uop->dest_reg_a.version;
                        affine_valid[dreg] = 1;
                    } else if (uop_masked == (UOP_ADD_IMM & UOP_MASK) ||
                               uop_masked == (UOP_SUB_IMM & UOP_MASK)) {
                        affine_base[dreg]  = uop->src_reg_a;
                        affine_disp[dreg]  = (uop_masked == (UOP_SUB_IMM & UOP_MASK))
                                                 ? (uint32_t) (-(int32_t) uop->imm_data)
                                                 : (uint32_t) uop->imm_data;
                        affine_ver[dreg]   = uop->dest_reg_a.version;
                        affine_valid[dreg] = 1;
                    } else {
                        affine_valid[dreg] = 0;
                    }
                } else {
                    affine_valid[dreg] = 0;
                }
            }
        }
    }
}

static inline int
is_subreg_int(ir_reg_t r)
{
    if (ir_reg_is_invalid(r))
        return 0;
    int sz = IREG_GET_SIZE(r.reg);
    return (sz == IREG_SIZE_B || sz == IREG_SIZE_BH || sz == IREG_SIZE_W);
}

static inline int
subreg_lsb(int reg_with_size)
{
    return (IREG_GET_SIZE(reg_with_size) == IREG_SIZE_BH) ? 8 : 0;
}

static inline int
subreg_width(int reg_with_size)
{
    int sz = IREG_GET_SIZE(reg_with_size);
    if (sz == IREG_SIZE_B || sz == IREG_SIZE_BH)
        return 8;
    if (sz == IREG_SIZE_W)
        return 16;
    return 32;
}

static inline int
reg_needs_bfi(int r)
{
    /* Only architectural 32-bit GPRs (EAX..EDI) preserve upper bits across 8/16-bit writes. */
    return (r >= IREG_EAX && r <= IREG_EDI);
}

static uop_t orig_uops_buf[UOP_NR_MAX];
static int   uop_map_buf[UOP_NR_MAX + 1];

static inline uop_t *
lower_copy_uop(ir_data_t *ir, const uop_t *u, uint32_t new_type)
{
    uop_t *new_uop          = uop_alloc_unroll(ir, new_type);
    new_uop->type           = new_type;
    new_uop->imm_data       = u->imm_data;
    new_uop->p              = u->p;
    new_uop->pc             = u->pc;
    new_uop->guest_insn_idx = u->guest_insn_idx;
    new_uop->guest_pc_off   = u->guest_pc_off;
    new_uop->is_a16         = u->is_a16;
    new_uop->jump_dest_uop  = u->jump_dest_uop;
    new_uop->dest_reg_a     = u->dest_reg_a;
    new_uop->src_reg_a      = u->src_reg_a;
    new_uop->src_reg_b      = u->src_reg_b;
    new_uop->src_reg_c      = u->src_reg_c;
    return new_uop;
}

static int
lower_read_subreg(ir_data_t *ir, ir_reg_t src_reg, int is_signed, int temp_reg,
                  uint8_t *zext_width)
{
    int r     = IREG_GET_REG(src_reg.reg);
    int lsb   = subreg_lsb(src_reg.reg);
    int width = subreg_width(src_reg.reg);

    if (!reg_needs_bfi(r) && !is_signed && lsb == 0 && zext_width[r] != 0 && zext_width[r] <= width) {
        return r | IREG_SIZE_L;
    }

    uop_BFX(ir, temp_reg, r | IREG_SIZE_L, lsb, width, is_signed);
    zext_width[IREG_GET_REG(temp_reg)] = is_signed ? 0 : (uint8_t) width;
    return temp_reg;
}

static void
lower_write_subreg_32(ir_data_t *ir, ir_reg_t dest_reg, int val_32, int width,
                      int result_is_zext, uint8_t *zext_width)
{
    int dreg     = IREG_GET_REG(dest_reg.reg);
    int d_is_sub = is_subreg_int(dest_reg);
    int d_lsb    = d_is_sub ? subreg_lsb(dest_reg.reg) : 0;

    if (d_is_sub && reg_needs_bfi(dreg)) {
        uop_BFI(ir, dreg | IREG_SIZE_L, dreg | IREG_SIZE_L, val_32, d_lsb, width);
        zext_width[dreg] = 0;
    } else if (result_is_zext) {
        if (dreg != IREG_GET_REG(val_32))
            uop_MOV(ir, dreg | IREG_SIZE_L, val_32);
        if (reg_is_dword_native(dreg))
            zext_width[dreg] = (uint8_t) width;
        else if (dreg < IREG_COUNT)
            zext_width[dreg] = 0;
    } else {
        uop_BFX(ir, dreg | IREG_SIZE_L, val_32, 0, width, 0);
        if (reg_is_dword_native(dreg))
            zext_width[dreg] = (uint8_t) width;
        else if (dreg < IREG_COUNT)
            zext_width[dreg] = 0;
    }
}

static void
codegen_ir_lower_subregs(ir_data_t *ir)
{
    int      orig_count     = ir->wr_pos;
    uint16_t saved_insn_idx = ir->cur_guest_insn_idx;
    uint16_t saved_pc_off   = ir->cur_guest_pc_off;
    uint8_t  zext_width[IREG_COUNT];
    uint8_t  is_jump_dest[UOP_NR_MAX];

    if (orig_count <= 0)
        return;

    memcpy(orig_uops_buf, ir->uops, orig_count * sizeof(uop_t));
    memset(zext_width, 0, sizeof(zext_width));
    memset(is_jump_dest, 0, orig_count * sizeof(uint8_t));

    for (int i = 0; i < orig_count; i++) {
        if ((orig_uops_buf[i].type & UOP_TYPE_JUMP) &&
            orig_uops_buf[i].jump_dest_uop >= 0 &&
            orig_uops_buf[i].jump_dest_uop < orig_count) {
            is_jump_dest[orig_uops_buf[i].jump_dest_uop] = 1;
        }
        if ((orig_uops_buf[i].type & UOP_MASK) == (UOP_LOOP_JMP & UOP_MASK) && orig_uops_buf[i].p != NULL) {
            uintptr_t p_val     = (uintptr_t) orig_uops_buf[i].p;
            uintptr_t base_ir   = (uintptr_t) ir->uops;
            uintptr_t base_orig = (uintptr_t) orig_uops_buf;
            int       old_idx   = -1;
            if (p_val >= base_ir && p_val < base_ir + orig_count * sizeof(uop_t))
                old_idx = (p_val - base_ir) / sizeof(uop_t);
            else if (p_val >= base_orig && p_val < base_orig + orig_count * sizeof(uop_t))
                old_idx = (p_val - base_orig) / sizeof(uop_t);
            if (old_idx >= 0 && old_idx < orig_count)
                is_jump_dest[old_idx] = 1;
        }
    }

    codegen_reg_reset();
    ir->wr_pos = 0;

    for (int i = 0; i < orig_count; i++) {
        uop_t   *u          = &orig_uops_buf[i];
        uint32_t uop_masked = u->type & UOP_MASK;

        uop_map_buf[i]         = ir->wr_pos;
        ir->cur_guest_insn_idx = u->guest_insn_idx;
        ir->cur_guest_pc_off   = u->guest_pc_off;

        if (is_jump_dest[i] || (u->type & UOP_TYPE_BARRIER)) {
            memset(zext_width, 0, sizeof(zext_width));
            if (is_jump_dest[i])
                uop_mark_barrier_dirty_regs(UOP_TYPE_JUMP_DEST);
        }

        if (uop_masked == UOP_INVALID)
            continue;

        if (uop_masked == (UOP_LOOP_LABEL & UOP_MASK)) {
            memset(zext_width, 0, sizeof(zext_width));
            lower_copy_uop(ir, u, u->type);
            continue;
        }

        /* 1. UOP_MOVZX / UOP_MOVSX from sub-register */
        if ((uop_masked == (UOP_MOVZX & UOP_MASK) || uop_masked == (UOP_MOVSX & UOP_MASK)) &&
            is_subreg_int(u->src_reg_a)) {
            int is_signed = (uop_masked == (UOP_MOVSX & UOP_MASK));
            int sreg      = IREG_GET_REG(u->src_reg_a.reg);
            int s_lsb     = subreg_lsb(u->src_reg_a.reg);
            int s_width   = subreg_width(u->src_reg_a.reg);
            int dreg      = IREG_GET_REG(u->dest_reg_a.reg);
            int d_is_sub  = is_subreg_int(u->dest_reg_a);
            int d_lsb     = d_is_sub ? subreg_lsb(u->dest_reg_a.reg) : 0;
            int d_width   = d_is_sub ? subreg_width(u->dest_reg_a.reg) : 32;

            if (d_is_sub && reg_needs_bfi(dreg)) {
                if (!reg_needs_bfi(sreg) && !is_signed && s_lsb == 0 && zext_width[sreg] != 0 && zext_width[sreg] <= s_width) {
                    uop_MOV(ir, IREG_temp4, sreg | IREG_SIZE_L);
                } else {
                    uop_BFX(ir, IREG_temp4, sreg | IREG_SIZE_L, s_lsb, s_width, is_signed);
                }
                uop_BFI(ir, dreg | IREG_SIZE_L, dreg | IREG_SIZE_L, IREG_temp4, d_lsb, d_width);
                zext_width[dreg]       = 0;
                zext_width[IREG_temp4] = is_signed ? 0 : (uint8_t) s_width;
            } else if (d_is_sub && is_signed && d_width < 32) {
                int target_dreg = dreg | IREG_SIZE_L;
                uop_BFX(ir, IREG_temp4, sreg | IREG_SIZE_L, s_lsb, s_width, 1);
                uop_BFX(ir, target_dreg, IREG_temp4, 0, d_width, 0);
                if (reg_is_dword_native(dreg))
                    zext_width[dreg] = (uint8_t) d_width;
                else if (dreg < IREG_COUNT)
                    zext_width[dreg] = 0;
                zext_width[IREG_temp4] = 0;
            } else {
                int target_dreg = dreg | IREG_SIZE_L;
                int eff_width   = (!is_signed && d_is_sub && d_width < s_width) ? d_width : s_width;
                if (!reg_needs_bfi(sreg) && !is_signed && s_lsb == 0 && zext_width[sreg] != 0 && zext_width[sreg] <= eff_width) {
                    if (dreg != sreg || is_jump_dest[i])
                        uop_MOV(ir, target_dreg, sreg | IREG_SIZE_L);
                } else {
                    uop_BFX(ir, target_dreg, sreg | IREG_SIZE_L, s_lsb, eff_width, is_signed);
                }
                if (reg_is_dword_native(dreg))
                    zext_width[dreg] = is_signed ? 0 : (uint8_t) eff_width;
                else if (dreg < IREG_COUNT)
                    zext_width[dreg] = 0;
            }
            continue;
        }

        /* 2. Memory accesses: encode width in UOP_MEM_SIZE_* so all register operands are 32-bit canonical */
        if (uop_is_mem_access(u->type)) {
            uint32_t new_type     = u->type & ~UOP_MEM_SIZE_MASK;
            int      src_a_reg    = u->src_reg_a.reg;
            int      src_b_reg    = u->src_reg_b.reg;
            int      src_c_reg    = u->src_reg_c.reg;
            int      is_store_abs = (uop_masked == (UOP_MEM_STORE_ABS & UOP_MASK));
            int      is_store_reg = (uop_masked == (UOP_MEM_STORE_REG & UOP_MASK));

            if (is_subreg_int(u->src_reg_a))
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, 0, IREG_temp4, zext_width);
            if (!ir_reg_is_invalid(u->src_reg_b)) {
                if (is_store_abs && is_subreg_int(u->src_reg_b)) {
                    int w = subreg_width(u->src_reg_b.reg);
                    new_type |= uop_mem_width_flag(w);
                    if (IREG_GET_SIZE(u->src_reg_b.reg) == IREG_SIZE_BH)
                        src_b_reg = lower_read_subreg(ir, u->src_reg_b, 0, IREG_temp5, zext_width);
                    else
                        src_b_reg = IREG_GET_REG(u->src_reg_b.reg) | IREG_SIZE_L;
                } else if (is_subreg_int(u->src_reg_b)) {
                    src_b_reg = lower_read_subreg(ir, u->src_reg_b, 0, IREG_temp6, zext_width);
                }
            }
            if (!ir_reg_is_invalid(u->src_reg_c)) {
                if (is_store_reg && is_subreg_int(u->src_reg_c)) {
                    int w = subreg_width(u->src_reg_c.reg);
                    new_type |= uop_mem_width_flag(w);
                    if (IREG_GET_SIZE(u->src_reg_c.reg) == IREG_SIZE_BH)
                        src_c_reg = lower_read_subreg(ir, u->src_reg_c, 0, IREG_temp5, zext_width);
                    else
                        src_c_reg = IREG_GET_REG(u->src_reg_c.reg) | IREG_SIZE_L;
                } else if (is_subreg_int(u->src_reg_c)) {
                    src_c_reg = lower_read_subreg(ir, u->src_reg_c, 0, IREG_temp5, zext_width);
                }
            }
            if (!ir_reg_is_invalid(u->dest_reg_a) && is_subreg_int(u->dest_reg_a)) {
                new_type |= uop_mem_width_flag(subreg_width(u->dest_reg_a.reg));
            }

            uop_t *new_uop = lower_copy_uop(ir, u, new_type);
            if (!ir_reg_is_invalid(u->src_reg_a))
                new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            if (!ir_reg_is_invalid(u->src_reg_b))
                new_uop->src_reg_b = codegen_reg_read(src_b_reg);
            if (!ir_reg_is_invalid(u->src_reg_c))
                new_uop->src_reg_c = codegen_reg_read(src_c_reg);
            if (!ir_reg_is_invalid(u->dest_reg_a)) {
                int dreg = IREG_GET_REG(u->dest_reg_a.reg);
                if (is_subreg_int(u->dest_reg_a) && reg_needs_bfi(dreg)) {
                    int d_lsb           = subreg_lsb(u->dest_reg_a.reg);
                    int d_width         = subreg_width(u->dest_reg_a.reg);
                    new_uop->dest_reg_a = codegen_reg_write(IREG_temp4, ir->wr_pos - 1);
                    uop_BFI(ir, dreg | IREG_SIZE_L, dreg | IREG_SIZE_L, IREG_temp4, d_lsb, d_width);
                    zext_width[dreg]       = 0;
                    zext_width[IREG_temp4] = (uint8_t) d_width;
                } else if (is_subreg_int(u->dest_reg_a)) {
                    int d_width         = subreg_width(u->dest_reg_a.reg);
                    new_uop->dest_reg_a = codegen_reg_write(dreg | IREG_SIZE_L, ir->wr_pos - 1);
                    if (reg_is_dword_native(dreg))
                        zext_width[dreg] = (uint8_t) d_width;
                    else if (dreg < IREG_COUNT)
                        zext_width[dreg] = 0;
                } else {
                    new_uop->dest_reg_a = codegen_reg_write(u->dest_reg_a.reg, ir->wr_pos - 1);
                    if (dreg < IREG_COUNT)
                        zext_width[dreg] = 0;
                }
            }
            continue;
        }

        /* 4. Guest-width rotates lowered to 32-bit sequences (shifts fall through to general lowering) */
        if ((uop_masked == (UOP_ROL & UOP_MASK) || uop_masked == (UOP_ROL_IMM & UOP_MASK) ||
             uop_masked == (UOP_ROR & UOP_MASK) || uop_masked == (UOP_ROR_IMM & UOP_MASK)) &&
            (is_subreg_int(u->src_reg_a) || is_subreg_int(u->dest_reg_a))) {
            int is_imm  = (uop_masked == (UOP_ROL_IMM & UOP_MASK) || uop_masked == (UOP_ROR_IMM & UOP_MASK));
            int is_rol  = (uop_masked == (UOP_ROL & UOP_MASK) || uop_masked == (UOP_ROL_IMM & UOP_MASK));
            int w       = is_subreg_int(u->dest_reg_a) ? subreg_width(u->dest_reg_a.reg) : subreg_width(u->src_reg_a.reg);
            int src_a_z = is_subreg_int(u->src_reg_a)
                              ? lower_read_subreg(ir, u->src_reg_a, 0, IREG_temp5, zext_width)
                              : u->src_reg_a.reg;
            if (!is_subreg_int(u->src_reg_a)) {
                uop_BFX(ir, IREG_temp5, src_a_z | IREG_SIZE_L, 0, w, 0);
                src_a_z = IREG_temp5;
            }

            if (is_imm) {
                uint32_t c = u->imm_data & (uint32_t) (w - 1);
                if (c == 0) {
                    lower_write_subreg_32(ir, u->dest_reg_a, src_a_z, w, 1, zext_width);
                } else {
                    uint32_t s1 = is_rol ? c : ((uint32_t) w - c);
                    uint32_t s2 = (uint32_t) w - s1;
                    uop_SHL_IMM(ir, IREG_temp4, src_a_z, s1);
                    uop_SHR_IMM(ir, IREG_temp6, src_a_z, s2);
                    uop_OR(ir, IREG_temp4, IREG_temp4, IREG_temp6);
                    lower_write_subreg_32(ir, u->dest_reg_a, IREG_temp4, w, 0, zext_width);
                }
            } else {
                int src_b_z = is_subreg_int(u->src_reg_b)
                                  ? lower_read_subreg(ir, u->src_reg_b, 0, IREG_temp6, zext_width)
                                  : u->src_reg_b.reg;
                if (w == 16) {
                    uop_SHL_IMM(ir, IREG_temp4, src_a_z, 16);
                    uop_OR(ir, IREG_temp4, IREG_temp4, src_a_z);
                } else {
                    uop_SHL_IMM(ir, IREG_temp4, src_a_z, 8);
                    uop_OR(ir, IREG_temp4, IREG_temp4, src_a_z);
                    uop_SHL_IMM(ir, IREG_temp5, IREG_temp4, 16);
                    uop_OR(ir, IREG_temp4, IREG_temp4, IREG_temp5);
                }
                if (is_rol)
                    uop_ROL(ir, IREG_temp4, IREG_temp4, src_b_z);
                else
                    uop_ROR(ir, IREG_temp4, IREG_temp4, src_b_z);
                lower_write_subreg_32(ir, u->dest_reg_a, IREG_temp4, w, 0, zext_width);
            }
            zext_width[IREG_temp4] = 0;
            continue;
        }

        /* 5. Read-only subreg consumers (function args, branches, SETCC) */
        if (uop_masked >= (UOP_LOAD_FUNC_ARG_0 & UOP_MASK) && uop_masked <= (UOP_LOAD_FUNC_ARG_3 & UOP_MASK)) {
            int src_a_reg = u->src_reg_a.reg;
            if (is_subreg_int(u->src_reg_a))
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, 0, IREG_temp5, zext_width);
            uop_t *new_uop     = lower_copy_uop(ir, u, u->type);
            new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            memset(zext_width, 0, sizeof(zext_width));
            continue;
        }
        if (uop_masked == (UOP_TEST_JNS_DEST & UOP_MASK) || uop_masked == (UOP_TEST_JS_DEST & UOP_MASK)) {
            int src_a_reg = u->src_reg_a.reg;
            if (is_subreg_int(u->src_reg_a))
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, 1, IREG_temp5, zext_width);
            uop_t *new_uop     = lower_copy_uop(ir, u, u->type);
            new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            memset(zext_width, 0, sizeof(zext_width));
            continue;
        }
        if (uop_masked == (UOP_CMP_IMM_JZ & UOP_MASK) || uop_masked == (UOP_CMP_IMM_JZ_DEST & UOP_MASK) ||
            uop_masked == (UOP_CMP_IMM_JNZ_DEST & UOP_MASK)) {
            int      src_a_reg = u->src_reg_a.reg;
            uint32_t imm       = u->imm_data;
            if (is_subreg_int(u->src_reg_a)) {
                int w = subreg_width(src_a_reg);
                imm &= (w == 8) ? 0xffu : 0xffffu;
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, 0, IREG_temp5, zext_width);
            }
            uop_t *new_uop     = lower_copy_uop(ir, u, u->type);
            new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            new_uop->imm_data  = imm;
            memset(zext_width, 0, sizeof(zext_width));
            continue;
        }
        if (uop_masked == (UOP_CMP_IMM_JLE_DEST & UOP_MASK) || uop_masked == (UOP_CMP_IMM_JNLE_DEST & UOP_MASK)) {
            int      src_a_reg = u->src_reg_a.reg;
            uint32_t imm       = u->imm_data;
            if (is_subreg_int(u->src_reg_a)) {
                int w = subreg_width(src_a_reg);
                imm = (w == 8) ? (uint32_t) (int32_t) (int8_t) imm : (uint32_t) (int32_t) (int16_t) imm;
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, 1, IREG_temp5, zext_width);
            }
            uop_t *new_uop     = lower_copy_uop(ir, u, u->type);
            new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            new_uop->imm_data  = imm;
            memset(zext_width, 0, sizeof(zext_width));
            continue;
        }
        if ((uop_masked >= (UOP_CMP_JB_DEST & UOP_MASK) && uop_masked <= (UOP_CMP_JNLE_DEST & UOP_MASK)) ||
            uop_masked == (UOP_CMP_JB & UOP_MASK) || uop_masked == (UOP_CMP_JNBE & UOP_MASK)) {
            int src_a_reg = u->src_reg_a.reg;
            int src_b_reg = u->src_reg_b.reg;
            int is_signed_cmp = (uop_masked == (UOP_CMP_JL_DEST & UOP_MASK) ||
                                 uop_masked == (UOP_CMP_JNL_DEST & UOP_MASK) ||
                                 uop_masked == (UOP_CMP_JLE_DEST & UOP_MASK) ||
                                 uop_masked == (UOP_CMP_JNLE_DEST & UOP_MASK));
            if (is_subreg_int(u->src_reg_a))
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, is_signed_cmp, IREG_temp5, zext_width);
            if (is_subreg_int(u->src_reg_b))
                src_b_reg = lower_read_subreg(ir, u->src_reg_b, is_signed_cmp, IREG_temp6, zext_width);
            uop_t *new_uop     = lower_copy_uop(ir, u, u->type);
            new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            new_uop->src_reg_b = codegen_reg_read(src_b_reg);
            memset(zext_width, 0, sizeof(zext_width));
            continue;
        }
        if (uop_masked == (UOP_SETCC & UOP_MASK)) {
            int src_a_reg = u->src_reg_a.reg;
            int src_b_reg = u->src_reg_b.reg;
            int cond_base = u->imm_data & 0xf;
            int is_signed_cmp = (cond_base == COND_L || cond_base == COND_NL ||
                                 cond_base == COND_LE || cond_base == COND_NLE ||
                                 cond_base == COND_O || cond_base == COND_NO ||
                                 cond_base == COND_S || cond_base == COND_NS);
            if (is_subreg_int(u->src_reg_a))
                src_a_reg = lower_read_subreg(ir, u->src_reg_a, is_signed_cmp, IREG_temp5, zext_width);
            if (is_subreg_int(u->src_reg_b))
                src_b_reg = lower_read_subreg(ir, u->src_reg_b, is_signed_cmp, IREG_temp6, zext_width);
            int dreg      = IREG_GET_REG(u->dest_reg_a.reg);
            int d_is_sub  = is_subreg_int(u->dest_reg_a);
            int d_lsb     = d_is_sub ? subreg_lsb(u->dest_reg_a.reg) : 0;
            int d_width   = d_is_sub ? subreg_width(u->dest_reg_a.reg) : 32;

            uop_t *new_uop     = lower_copy_uop(ir, u, u->type);
            new_uop->src_reg_a = codegen_reg_read(src_a_reg);
            new_uop->src_reg_b = codegen_reg_read(src_b_reg);
            if (d_is_sub && reg_needs_bfi(dreg)) {
                new_uop->dest_reg_a = codegen_reg_write(IREG_temp4, ir->wr_pos - 1);
                uop_BFI(ir, dreg | IREG_SIZE_L, dreg | IREG_SIZE_L, IREG_temp4, d_lsb, d_width);
                zext_width[dreg]       = 0;
                zext_width[IREG_temp4] = 8;
            } else {
                new_uop->dest_reg_a = codegen_reg_write(dreg | IREG_SIZE_L, ir->wr_pos - 1);
                if (reg_is_dword_native(dreg))
                    zext_width[dreg] = 8;
                else if (dreg < IREG_COUNT)
                    zext_width[dreg] = 0;
            }
            continue;
        }

        /* 6. General uOp lowering */
        int src_a_norm   = u->src_reg_a.reg;
        int src_b_norm   = u->src_reg_b.reg;
        int src_c_norm   = u->src_reg_c.reg;
        int src_a_signed = (uop_masked == (UOP_SAR & UOP_MASK) ||
                            uop_masked == (UOP_SAR_IMM & UOP_MASK) ||
                            uop_masked == (UOP_MOV_DOUBLE_INT & UOP_MASK));

        if (is_subreg_int(u->src_reg_a)) {
            src_a_norm = lower_read_subreg(ir, u->src_reg_a, src_a_signed, IREG_temp5, zext_width);
        }
        if (is_subreg_int(u->src_reg_b)) {
            src_b_norm = lower_read_subreg(ir, u->src_reg_b, 0, IREG_temp6, zext_width);
        }
        if (is_subreg_int(u->src_reg_c)) {
            src_c_norm = lower_read_subreg(ir, u->src_reg_c, 0, IREG_temp4, zext_width);
        }

        int dest_is_sub = is_subreg_int(u->dest_reg_a);
        int dreg        = dest_is_sub ? IREG_GET_REG(u->dest_reg_a.reg) : -1;
        int d_lsb       = dest_is_sub ? subreg_lsb(u->dest_reg_a.reg) : 0;
        int d_width     = dest_is_sub ? subreg_width(u->dest_reg_a.reg) : 32;

        uop_t *new_uop = lower_copy_uop(ir, u, u->type);
        if (!ir_reg_is_invalid(u->src_reg_a))
            new_uop->src_reg_a = codegen_reg_read(src_a_norm);
        if (!ir_reg_is_invalid(u->src_reg_b))
            new_uop->src_reg_b = codegen_reg_read(src_b_norm);
        if (!ir_reg_is_invalid(u->src_reg_c))
            new_uop->src_reg_c = codegen_reg_read(src_c_norm);

        if (dest_is_sub) {
            int a_zext_w = 0;
            if (is_subreg_int(u->src_reg_a)) {
                if (!src_a_signed)
                    a_zext_w = subreg_width(u->src_reg_a.reg);
            } else if (!ir_reg_is_invalid(new_uop->src_reg_a) && reg_is_integer(new_uop->src_reg_a)) {
                a_zext_w = zext_width[IREG_GET_REG(new_uop->src_reg_a.reg)];
            }
            int b_zext_w = 0;
            if (is_subreg_int(u->src_reg_b))
                b_zext_w = subreg_width(u->src_reg_b.reg);
            else if (!ir_reg_is_invalid(new_uop->src_reg_b) && reg_is_integer(new_uop->src_reg_b))
                b_zext_w = zext_width[IREG_GET_REG(new_uop->src_reg_b.reg)];

            int a_fits         = (a_zext_w != 0 && a_zext_w <= d_width);
            int b_fits         = (b_zext_w != 0 && b_zext_w <= d_width);
            int result_is_zext = 0;
            if (uop_masked == (UOP_MOV_IMM & UOP_MASK) ||
                uop_masked == (UOP_AND_IMM & UOP_MASK)) {
                new_uop->imm_data &= (d_width == 8) ? 0xffu : 0xffffu;
                result_is_zext = 1;
            } else if (uop_masked == (UOP_OR_IMM & UOP_MASK) ||
                       uop_masked == (UOP_XOR_IMM & UOP_MASK)) {
                new_uop->imm_data &= (d_width == 8) ? 0xffu : 0xffffu;
                result_is_zext = a_fits;
            } else if (uop_masked == (UOP_MOVZX_REG_PTR_8 & UOP_MASK)) {
                result_is_zext = (d_width >= 8);
            } else if (uop_masked == (UOP_MOVZX_REG_PTR_16 & UOP_MASK) ||
                       uop_masked == (UOP_FCOM & UOP_MASK) ||
                       uop_masked == (UOP_FTST & UOP_MASK)) {
                result_is_zext = (d_width >= 16);
            } else if (uop_masked == (UOP_SHR_IMM & UOP_MASK) ||
                       uop_masked == (UOP_SHR & UOP_MASK) ||
                       uop_masked == (UOP_MOV & UOP_MASK)) {
                result_is_zext = a_fits;
            } else if (uop_masked == (UOP_AND & UOP_MASK)) {
                result_is_zext = (a_fits || b_fits);
            } else if (uop_masked == (UOP_OR & UOP_MASK) ||
                       uop_masked == (UOP_XOR & UOP_MASK) ||
                       uop_masked == (UOP_CMOV & UOP_MASK)) {
                result_is_zext = (a_fits && b_fits);
            }

            if (reg_needs_bfi(dreg)) {
                new_uop->dest_reg_a = codegen_reg_write(IREG_temp4, ir->wr_pos - 1);
                uop_BFI(ir, dreg | IREG_SIZE_L, dreg | IREG_SIZE_L, IREG_temp4, d_lsb, d_width);
                zext_width[dreg]       = 0;
                zext_width[IREG_temp4] = result_is_zext ? (uint8_t) d_width : 0;
            } else if (result_is_zext) {
                new_uop->dest_reg_a = codegen_reg_write(dreg | IREG_SIZE_L, ir->wr_pos - 1);
                if (reg_is_dword_native(dreg))
                    zext_width[dreg] = (uint8_t) d_width;
                else if (dreg < IREG_COUNT)
                    zext_width[dreg] = 0;
            } else {
                /* Non-GPR sub-register dest (flags_res/temps/segs): compute in a
                   32-bit temp, then truncate so upper bits never leak. */
                new_uop->dest_reg_a = codegen_reg_write(IREG_temp4, ir->wr_pos - 1);
                uop_BFX(ir, dreg | IREG_SIZE_L, IREG_temp4, 0, d_width, 0);
                if (reg_is_dword_native(dreg))
                    zext_width[dreg] = (uint8_t) d_width;
                else if (dreg < IREG_COUNT)
                    zext_width[dreg] = 0;
                zext_width[IREG_temp4] = 0;
            }
        } else if (!ir_reg_is_invalid(u->dest_reg_a)) {
            int full_dreg       = IREG_GET_REG(u->dest_reg_a.reg);
            new_uop->dest_reg_a = codegen_reg_write(u->dest_reg_a.reg, ir->wr_pos - 1);
            if (reg_is_dword_native(full_dreg)) {
                if (uop_masked == (UOP_MOV_IMM & UOP_MASK) || uop_masked == (UOP_AND_IMM & UOP_MASK)) {
                    if (u->imm_data <= 0xffu)
                        zext_width[full_dreg] = 8;
                    else if (u->imm_data <= 0xffffu)
                        zext_width[full_dreg] = 16;
                    else
                        zext_width[full_dreg] = 0;
                } else if (uop_masked == (UOP_MOVZX_REG_PTR_8 & UOP_MASK)) {
                    zext_width[full_dreg] = 8;
                } else if (uop_masked == (UOP_MOVZX_REG_PTR_16 & UOP_MASK)) {
                    zext_width[full_dreg] = 16;
                } else if (uop_masked == (UOP_MOV & UOP_MASK) && !ir_reg_is_invalid(new_uop->src_reg_a)) {
                    zext_width[full_dreg] = zext_width[IREG_GET_REG(new_uop->src_reg_a.reg)];
                } else {
                    zext_width[full_dreg] = 0;
                }
            } else if (full_dreg < IREG_COUNT) {
                zext_width[full_dreg] = 0;
            }
        }

        if (u->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER | UOP_TYPE_JUMP)) {
            if (!uop_is_mem_access(u->type))
                memset(zext_width, 0, sizeof(zext_width));
        }
    }

    uop_map_buf[orig_count] = ir->wr_pos;
    if (codegen_unroll_count && codegen_unroll_start >= 0 && codegen_unroll_start <= orig_count) {
        codegen_unroll_start = uop_map_buf[codegen_unroll_start];
    }
    for (int c = 0; c < ir->wr_pos; c++) {
        if (ir->uops[c].jump_dest_uop >= 0 && ir->uops[c].jump_dest_uop <= orig_count) {
            ir->uops[c].jump_dest_uop = uop_map_buf[ir->uops[c].jump_dest_uop];
        }
        if ((ir->uops[c].type & UOP_MASK) == (UOP_LOOP_JMP & UOP_MASK) && ir->uops[c].p != NULL) {
            uintptr_t p_val     = (uintptr_t) ir->uops[c].p;
            uintptr_t base_ir   = (uintptr_t) ir->uops;
            uintptr_t base_orig = (uintptr_t) orig_uops_buf;
            int       old_idx   = -1;
            if (p_val >= base_ir && p_val < base_ir + orig_count * sizeof(uop_t))
                old_idx = (p_val - base_ir) / sizeof(uop_t);
            else if (p_val >= base_orig && p_val < base_orig + orig_count * sizeof(uop_t))
                old_idx = (p_val - base_orig) / sizeof(uop_t);
            if (old_idx >= 0 && old_idx < orig_count) {
                int new_idx = uop_map_buf[old_idx];
                ir->uops[c].p = &ir->uops[new_idx];
            }
        }
    }

    ir->cur_guest_insn_idx = saved_insn_idx;
    ir->cur_guest_pc_off   = saved_pc_off;
}

#ifndef RELEASE_BUILD
static void
codegen_ir_verify_canonical(const ir_data_t *ir)
{
    for (int i = 0; i < ir->wr_pos; i++) {
        const uop_t *u          = &ir->uops[i];
        uint32_t     uop_masked = u->type & UOP_MASK;

        if (uop_masked == UOP_INVALID)
            continue;

        if (is_subreg_int(u->src_reg_a) || is_subreg_int(u->src_reg_b) ||
            is_subreg_int(u->src_reg_c) || is_subreg_int(u->dest_reg_a))
            fatal("codegen_ir_verify_canonical: subreg operand uop=%08x a=%04x b=%04x c=%04x d=%04x\n",
                  u->type, u->src_reg_a.reg, u->src_reg_b.reg, u->src_reg_c.reg, u->dest_reg_a.reg);
    }
}
#endif

void
codegen_ir_compile(ir_data_t *ir, codeblock_t *block)
{
    codegen_stats.uops_initial += (uint64_t) ir->wr_pos;
    codegen_ir_lower_subregs(ir);
    codegen_stats.uops_post_lower += (uint64_t) ir->wr_pos;
#ifndef RELEASE_BUILD
    codegen_ir_verify_canonical(ir);
#endif

    int jump_target_at_end = -1;
    int c;

    if (codegen_unroll_count > 1) {
        int      iter_uops = ir->wr_pos - codegen_unroll_start;
        uint16_t iter_ver[IREG_COUNT];
        uint16_t iter_reads[IREG_COUNT];

        memset(iter_ver, 0, sizeof(iter_ver));
        memset(iter_reads, 0, sizeof(iter_reads));

        if (codegen_unroll_start < 0 || iter_uops <= 0) {
            codegen_unroll_count = 0;
        } else {
            int uop_budget = (UOP_NR_MAX - 16) - (ir->wr_pos + 3);
            if (uop_budget <= 0) {
                codegen_unroll_count = 0;
            } else {
                int extra_iters = uop_budget / (iter_uops + 3);
                if (codegen_unroll_count - 1 > extra_iters)
                    codegen_unroll_count = extra_iters + 1;
            }

            for (c = codegen_unroll_start; c < ir->wr_pos; c++) {
                const uop_t *u = &ir->uops[c];
                if (!ir_reg_is_invalid(u->dest_reg_a))
                    iter_ver[IREG_GET_REG(u->dest_reg_a.reg)]++;
                if (!ir_reg_is_invalid(u->src_reg_a))
                    iter_reads[IREG_GET_REG(u->src_reg_a.reg)]++;
                if (!ir_reg_is_invalid(u->src_reg_b))
                    iter_reads[IREG_GET_REG(u->src_reg_b.reg)]++;
                if (!ir_reg_is_invalid(u->src_reg_c))
                    iter_reads[IREG_GET_REG(u->src_reg_c.reg)]++;
            }

            /* codegen_set_loop_start() also writes 1 version per loop-state reg each iteration. */
            iter_ver[IREG_op32]++;
            iter_ver[IREG_ea_seg]++;
            iter_ver[IREG_ssegsx]++;

            for (int r = 0; r < IREG_COUNT && codegen_unroll_count > 1; r++) {
                if (iter_ver[r] > 0) {
                    int ver_budget = (REG_VERSION_SLOTS - 16) - (int) reg_last_version[r];
                    int max_extra  = (ver_budget > 0) ? (ver_budget / (int) iter_ver[r]) : 0;
                    if (codegen_unroll_count - 1 > max_extra)
                        codegen_unroll_count = max_extra + 1;
                } else if (iter_reads[r] > 0) {
                    int ref_budget = REG_REFCOUNT_MAX - (int) reg_version[reg_last_version[r]][r].refcount;
                    int max_extra  = (ref_budget > 0) ? (ref_budget / (int) iter_reads[r]) : 0;
                    if (codegen_unroll_count - 1 > max_extra)
                        codegen_unroll_count = max_extra + 1;
                }
            }
            if (codegen_unroll_count <= 1)
                codegen_unroll_count = 0;
        }
    }

    block->unroll_count = (uint8_t) codegen_unroll_count;

    if (codegen_unroll_count > 1) {
        int unroll_end;

        codegen_stats.unrolled_blocks++;

        codegen_set_loop_start(ir, codegen_unroll_first_instruction);
        unroll_end = ir->wr_pos;

        for (int unroll_count = 1; unroll_count < codegen_unroll_count; unroll_count++) {
            int offset = ir->wr_pos - codegen_unroll_start;
            //                        pclog("Unroll from %i to %i, offset %i - iteration %i\n", codegen_unroll_start, ir->wr_pos, offset, unroll_count);
            for (c = codegen_unroll_start; c < unroll_end; c++) {
                //                                pclog(" Duplicate uop %i\n", c);
                duplicate_uop(ir, &ir->uops[c], offset);
            }
        }
    }
    codegen_stats.uops_post_unroll += (uint64_t) ir->wr_pos;

    int dump_on = codegen_dump_is_active();
    if (dump_on) {
        for (c = 0; c < ir->wr_pos; c++) {
            dump_orig_types[c]       = ir->uops[c].type;
            dump_orig_imms[c]        = (uint32_t) ir->uops[c].imm_data;
            dump_host_starts[c]      = 0;
            dump_host_body_starts[c] = 0;
            dump_host_ends[c]        = 0;
        }
    }

    for (c = 0; c < ir->wr_pos; c++) {
        if ((ir->uops[c].type & UOP_TYPE_JUMP) && ir->uops[c].jump_dest_uop >= 0 && ir->uops[c].jump_dest_uop < ir->wr_pos) {
            ir->uops[ir->uops[c].jump_dest_uop].type |= UOP_TYPE_JUMP_DEST;
        }
    }

    codegen_reg_mark_as_required();
    codegen_ir_peephole(ir);
#ifndef RELEASE_BUILD
    codegen_ir_verify_canonical(ir);
#endif
    codegen_ir_compute_entry_flags_kill(ir, block);
    int tail_flags_dead = 0;
    if (block->exit_type == BLOCK_EXIT_DIRECT_1) {
        tail_flags_dead = codegen_exit_target_kills_flags(block, block->links[0].target_pc, 1);
    } else if (block->exit_type == BLOCK_EXIT_COND_2) {
        if (codegen_exit_target_kills_flags(block, block->links[0].target_pc, 0) &&
            codegen_exit_target_kills_flags(block, block->links[1].target_pc, 0)) {
            codegen_exit_target_kills_flags(block, block->links[0].target_pc, 1);
            codegen_exit_target_kills_flags(block, block->links[1].target_pc, 1);
            tail_flags_dead = 1;
        }
    }
    codegen_ir_optimize_liveness(ir, tail_flags_dead);
    for (c = 0; c < ir->wr_pos; c++) {
        if ((ir->uops[c].type & UOP_MASK) != UOP_INVALID)
            codegen_stats.uops_post_peephole++;
    }
    codegen_reg_process_dead_list(ir);
    codegen_dump_begin_block();
    block->head_mem_block = codegen_allocator_allocate(NULL, get_block_nr(block));
    block->data           = codeblock_allocator_get_ptr(block->head_mem_block);
    block_write_data      = block->data;
    block_pos             = 0;
    codegen_backend_prologue(block);
#if defined __amd64__ || defined _M_X64
    codegen_rflags_reset();
#endif
    uint16_t prologue_end_off = codegen_dump_get_pos(block_pos);

    for (c = 0; c < ir->wr_pos; c++) {
        uop_t *uop = &ir->uops[c];

        if (dump_on) {
            uint16_t cur_pos         = codegen_dump_get_pos(block_pos);
            dump_host_starts[c]      = cur_pos;
            dump_host_body_starts[c] = cur_pos;
            dump_host_ends[c]        = cur_pos;
        }

        //                pclog("uOP %i : %08x\n", c, uop->type);

        if (uop->type & UOP_TYPE_BARRIER) {
            codegen_reg_flush_invalidate(ir, block);
#if defined __amd64__ || defined _M_X64
            codegen_rflags_reset();
#endif
        }

        if ((uop->type & UOP_MASK) == (UOP_LOOP_LABEL & UOP_MASK))
            uop->jump_dest = &block_write_data[block_pos];

        if (uop->type & UOP_TYPE_JUMP_DEST) {
            codegen_reg_flush_invalidate(ir, block);
#if defined __amd64__ || defined _M_X64
            codegen_rflags_reset();
#endif
            uop_t *uop_dest = uop;

            while (uop_dest->jump_list_next != -1) {
                uop_dest = &ir->uops[uop_dest->jump_list_next];
                codegen_set_jump_dest(block, uop_dest->p);
            }
        }

        if ((uop->type & UOP_MASK) == UOP_INVALID)
            continue;

        codegen_stats.uops_active_final++;
        if ((uop->type & UOP_MASK) == (UOP_CALL_INSTRUCTION_FUNC & UOP_MASK))
            codegen_stats.interp_fallback_compiled++;

#ifdef CODEGEN_BACKEND_HAS_MOV_IMM
        if ((uop->type & UOP_MASK) == (UOP_MOV_IMM & UOP_MASK) && reg_is_integer(uop->dest_reg_a) && !codegen_reg_is_loaded(uop->dest_reg_a) && reg_version[uop->dest_reg_a.version][IREG_GET_REG(uop->dest_reg_a.reg)].refcount <= 0) {
            /*Special case for UOP_MOV_IMM - if destination not already in host register
              and won't be used again then just store directly to memory*/
            if (dump_on)
                dump_host_body_starts[c] = codegen_dump_get_pos(block_pos);
            codegen_reg_write_imm(block, uop->dest_reg_a, uop->imm_data);
#    if defined __amd64__ || defined _M_X64
            codegen_rflags_note_mov_imm(uop->dest_reg_a, uop->imm_data);
#    endif
            codegen_stats.uops_mov_imm_direct++;
            if (dump_on)
                dump_host_ends[c] = codegen_dump_get_pos(block_pos);
        } else
#endif
            if ((uop->type & UOP_MASK) == (UOP_MOV & UOP_MASK) &&
                reg_version[uop->src_reg_a.version][IREG_GET_REG(uop->src_reg_a.reg)].refcount <= 1 &&
                reg_is_integer(uop->src_reg_a) == reg_is_integer(uop->dest_reg_a)
#ifdef CODEGEN_BACKEND_PINS_CYCLES
                && IREG_GET_REG(uop->src_reg_a.reg) != IREG_cycles &&
                IREG_GET_REG(uop->dest_reg_a.reg) != IREG_cycles
#endif
                ) {
            /*Special case for UOP_MOV - if source register won't be used again then
              just rename it to dest register instead of moving*/
            codegen_reg_alloc_register(invalid_ir_reg, uop->src_reg_a, invalid_ir_reg, invalid_ir_reg);
            uop->src_reg_a_real = codegen_reg_alloc_read_reg(block, uop->src_reg_a, NULL);
            codegen_reg_rename(block, uop->src_reg_a, uop->dest_reg_a);
#if defined __amd64__ || defined _M_X64
            if (reg_is_integer(uop->dest_reg_a) && reg_is_integer(uop->src_reg_a))
                codegen_rflags_note_mov(uop->dest_reg_a, uop->src_reg_a);
#endif
            codegen_stats.uops_mov_renamed++;
            if (uop->type & UOP_TYPE_ORDER_BARRIER)
                codegen_reg_flush(ir, block);
            if (dump_on) {
                uint16_t cur_pos         = codegen_dump_get_pos(block_pos);
                dump_host_body_starts[c] = cur_pos;
                dump_host_ends[c]        = cur_pos;
            }
        } else {
#if defined __amd64__ || defined _M_X64
            int rflags_elided = 0;
            if (codegen_rflags_can_elide_branch(uop) &&
                (!(uop->type & UOP_TYPE_ORDER_BARRIER) || !codegen_reg_flush_clobbers_rflags(block))) {
                if (uop->src_reg_a.reg != IREG_INVALID)
                    reg_version[uop->src_reg_a.version][IREG_GET_REG(uop->src_reg_a.reg)].refcount--;
                if (uop->src_reg_b.reg != IREG_INVALID)
                    reg_version[uop->src_reg_b.version][IREG_GET_REG(uop->src_reg_b.reg)].refcount--;
                if (uop->type & UOP_TYPE_ORDER_BARRIER)
                    codegen_reg_flush(ir, block);
#ifndef RELEASE_BUILD
                if (!codegen_rflags_can_elide_branch(uop))
                    fatal("codegen_ir_compile: rflags unexpectedly invalidated during elided branch flush\n");
#endif
                if (dump_on)
                    dump_host_body_starts[c] = codegen_dump_get_pos(block_pos);
                codegen_rflags_emit_elided_branch(block, uop);
                if (dump_on)
                    dump_host_ends[c] = codegen_dump_get_pos(block_pos);
                codegen_rflags_invalidate();
                rflags_elided = 1;
            }
            if (!rflags_elided) {
#endif
            if (uop->type & UOP_TYPE_PARAMS_REGS) {
                codegen_reg_alloc_register(uop->dest_reg_a, uop->src_reg_a, uop->src_reg_b, uop->src_reg_c);
                if (uop->src_reg_a.reg != IREG_INVALID) {
                    uop->src_reg_a_real = codegen_reg_alloc_read_reg(block, uop->src_reg_a, NULL);
                }
                if (uop->src_reg_b.reg != IREG_INVALID) {
                    uop->src_reg_b_real = codegen_reg_alloc_read_reg(block, uop->src_reg_b, NULL);
                }
                if (uop->src_reg_c.reg != IREG_INVALID) {
                    uop->src_reg_c_real = codegen_reg_alloc_read_reg(block, uop->src_reg_c, NULL);
                }
            }

            if ((uop->type & UOP_MASK) == (UOP_REBUILD_C & UOP_MASK)) {
                codegen_stats.uops_rebuild_c_emitted++;
#if defined __amd64__ || defined _M_X64
                codegen_reg_flush_flags(block);
#else
                codegen_reg_flush_invalidate(ir, block);
#endif
            } else
#if defined __amd64__ || defined _M_X64
            if ((uop->type & UOP_TYPE_ORDER_BARRIER) && uop_is_mem_access(uop->type))
                codegen_reg_flush_mem_cold(ir, block, uop->dest_reg_a);
            else
#endif
            if (uop->type & UOP_TYPE_ORDER_BARRIER)
                codegen_reg_flush(ir, block);

            if (uop->type & UOP_TYPE_PARAMS_REGS) {
                if (uop->dest_reg_a.reg != IREG_INVALID) {
                    uop->dest_reg_a_real = codegen_reg_alloc_write_reg(block, uop->dest_reg_a);
                }
            }
#ifndef RELEASE_BUILD
            if (!uop_handlers[uop->type & UOP_MASK])
                fatal("!uop_handlers[uop->type & UOP_MASK] %08x\n", uop->type);
#endif
            if (dump_on)
                dump_host_body_starts[c] = codegen_dump_get_pos(block_pos);
            uop_handlers[uop->type & UOP_MASK](block, uop);
            if (dump_on)
                dump_host_ends[c] = codegen_dump_get_pos(block_pos);
#if defined __amd64__ || defined _M_X64
            uint32_t emitted_m = uop->type & UOP_MASK;
            if (emitted_m != (UOP_SUB & UOP_MASK) && emitted_m != (UOP_SUB_IMM & UOP_MASK) &&
                emitted_m != (UOP_ADD & UOP_MASK) && emitted_m != (UOP_ADD_IMM & UOP_MASK) &&
                emitted_m != (UOP_AND & UOP_MASK) && emitted_m != (UOP_AND_IMM & UOP_MASK) &&
                emitted_m != (UOP_OR & UOP_MASK) && emitted_m != (UOP_OR_IMM & UOP_MASK) &&
                emitted_m != (UOP_XOR & UOP_MASK) && emitted_m != (UOP_XOR_IMM & UOP_MASK) &&
                emitted_m != (UOP_MOV & UOP_MASK) && emitted_m != (UOP_MOV_IMM & UOP_MASK) &&
                emitted_m != (UOP_MOV_PTR & UOP_MASK) && emitted_m != (UOP_MOV_REG_PTR & UOP_MASK) &&
                emitted_m != (UOP_MOVZX_REG_PTR_8 & UOP_MASK) && emitted_m != (UOP_MOVZX_REG_PTR_16 & UOP_MASK) &&
                emitted_m != (UOP_LEA_SIB & UOP_MASK) &&
                emitted_m != (UOP_STORE_P_IMM & UOP_MASK) && emitted_m != (UOP_STORE_P_IMM_8 & UOP_MASK) &&
                emitted_m != (UOP_STORE_P_IMM_16 & UOP_MASK)) {
                codegen_rflags_invalidate();
            }
            }
#endif
        }

        if (uop->type & UOP_TYPE_JUMP) {
            if (uop->jump_dest_uop == ir->wr_pos) {
                if (jump_target_at_end == -1)
                    jump_target_at_end = c;
                else {
                    uop_t *uop_dest = &ir->uops[jump_target_at_end];

                    while (uop_dest->jump_list_next != -1)
                        uop_dest = &ir->uops[uop_dest->jump_list_next];

                    uop_dest->jump_list_next = c;
                }
            } else {
                uop_t *uop_dest = &ir->uops[uop->jump_dest_uop];

                while (uop_dest->jump_list_next != -1)
                    uop_dest = &ir->uops[uop_dest->jump_list_next];

                uop_dest->jump_list_next = c;
                ir->uops[uop->jump_dest_uop].type |= UOP_TYPE_JUMP_DEST;
            }
        }
    }

    codegen_reg_flush_invalidate(ir, block);

    if (jump_target_at_end != -1) {
        uop_t *uop_dest = &ir->uops[jump_target_at_end];

        while (1) {
            codegen_set_jump_dest(block, uop_dest->p);
            if (uop_dest->jump_list_next == -1)
                break;
            uop_dest = &ir->uops[uop_dest->jump_list_next];
        }
    }

    uint16_t epilogue_pos_off = codegen_dump_get_pos(block_pos);
    codegen_backend_epilogue(block);
    codegen_allocator_commit(block->head_mem_block, (uint32_t) block_pos);
    codegen_stats.host_bytes_emitted += (uint64_t) block_pos;
    codegen_dump_record_chunk(block_write_data, (uint32_t) block_pos);

    if (dump_on) {
        codegen_dump_compile_block(block, ir, prologue_end_off, epilogue_pos_off,
                                   dump_orig_types, dump_orig_imms,
                                   dump_host_starts, dump_host_body_starts, dump_host_ends);
    }
    if (codegen_dump_perf_map_active()) {
        codegen_dump_perf_map_block(block);
    }

    block_write_data = NULL;
#if 0
    if (has_ea)
        fatal("IR compilation complete\n");
#endif
}

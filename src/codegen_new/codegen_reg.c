#include <stdint.h>
#include <string.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/plat_unused.h>

#include "codegen.h"
#include "codegen_backend.h"
#include "codegen_dump.h"
#include "codegen_ir_defs.h"
#include "codegen_reg.h"

int      max_version_refcount;
uint32_t reg_dead_list = 0;

uint16_t      reg_last_version[IREG_COUNT];
reg_version_t reg_version[REG_VERSION_SLOTS][REG_VERSION_STRIDE];

ir_reg_t invalid_ir_reg = { IREG_INVALID };

ir_reg_t        _host_regs[CODEGEN_HOST_REGS];
static uint8_t  _host_reg_dirty[CODEGEN_HOST_REGS];
static uint32_t _host_reg_last_used[CODEGEN_HOST_REGS];

ir_reg_t        host_fp_regs[CODEGEN_HOST_FP_REGS];
static uint8_t  host_fp_reg_dirty[CODEGEN_HOST_FP_REGS];
static uint32_t host_fp_reg_last_used[CODEGEN_HOST_FP_REGS];

typedef struct host_reg_set_t {
    ir_reg_t       *regs;
    uint8_t        *dirty;
    uint32_t       *last_used;
    host_reg_def_t *reg_list;
    uint32_t        clock;
    uint32_t        locked;
    int             nr_regs;
} host_reg_set_t;

static host_reg_set_t host_reg_set;
static host_reg_set_t host_fp_reg_set;

uint64_t dirty_ir_regs[2] = { 0, 0 };

enum {
    REG_BYTE,
    REG_WORD,
    REG_DWORD,
    REG_QWORD,
    REG_POINTER,
    REG_DOUBLE,
    REG_FPU_ST_BYTE,
    REG_FPU_ST_DOUBLE,
    REG_FPU_ST_QWORD
};

enum {
    REG_INTEGER,
    REG_FP
};

enum {
    /*Register may be accessed outside of code block, and must be written
      back before any control transfers*/
    REG_PERMANENT = 0,
    /*Register will not be accessed outside of code block, and does not need
      to be written back if there are no readers remaining*/
    REG_VOLATILE = 1
};

struct
{
    int   native_size;
    void *p;
    int   type;
    int   is_volatile;
} ireg_data[IREG_COUNT] = {
    [IREG_EAX] = {REG_DWORD,          &EAX,                               REG_INTEGER, REG_PERMANENT},
    [IREG_ECX] = { REG_DWORD,         &ECX,                               REG_INTEGER, REG_PERMANENT},
    [IREG_EDX] = { REG_DWORD,         &EDX,                               REG_INTEGER, REG_PERMANENT},
    [IREG_EBX] = { REG_DWORD,         &EBX,                               REG_INTEGER, REG_PERMANENT},
    [IREG_ESP] = { REG_DWORD,         &ESP,                               REG_INTEGER, REG_PERMANENT},
    [IREG_EBP] = { REG_DWORD,         &EBP,                               REG_INTEGER, REG_PERMANENT},
    [IREG_ESI] = { REG_DWORD,         &ESI,                               REG_INTEGER, REG_PERMANENT},
    [IREG_EDI] = { REG_DWORD,         &EDI,                               REG_INTEGER, REG_PERMANENT},

    [IREG_flags_op]  = { REG_DWORD,         &cpu_state.flags_op,                REG_INTEGER, REG_PERMANENT},
    [IREG_flags_res] = { REG_DWORD,         &cpu_state.flags_res,               REG_INTEGER, REG_PERMANENT},
    [IREG_flags_op1] = { REG_DWORD,         &cpu_state.flags_op1,               REG_INTEGER, REG_PERMANENT},
    [IREG_flags_op2] = { REG_DWORD,         &cpu_state.flags_op2,               REG_INTEGER, REG_PERMANENT},

    [IREG_pc]    = { REG_DWORD,         &cpu_state.pc,                      REG_INTEGER, REG_PERMANENT},
    [IREG_oldpc] = { REG_DWORD,         &cpu_state.oldpc,                   REG_INTEGER, REG_PERMANENT},

    [IREG_eaaddr] = { REG_DWORD,         &cpu_state.eaaddr,                  REG_INTEGER, REG_PERMANENT},
    [IREG_ea_seg] = { REG_POINTER,       &cpu_state.ea_seg,                  REG_INTEGER, REG_PERMANENT},

    [IREG_op32]   = { REG_DWORD,         &cpu_state.op32,                    REG_INTEGER, REG_PERMANENT},
    [IREG_ssegsx] = { REG_BYTE,          &cpu_state.ssegs,                   REG_INTEGER, REG_PERMANENT},

    [IREG_rm_mod_reg] = { REG_DWORD,         &cpu_state.rm_data.rm_mod_reg_data, REG_INTEGER, REG_PERMANENT},

#ifdef USE_ACYCS
    [IREG_acycs] = { REG_DWORD,         &acycs,                             REG_INTEGER, REG_PERMANENT},
#endif
    [IREG_cycles]       = { REG_DWORD,         &cpu_state._cycles,                 REG_INTEGER, REG_PERMANENT},
    [IREG_exit_request] = { REG_DWORD,         &cpu_state.exit_request,            REG_INTEGER, REG_PERMANENT},

    [IREG_verify_insns] = { REG_DWORD,         &cpu_state.verify_insns,            REG_INTEGER, REG_PERMANENT},

    [IREG_CS_base] = { REG_DWORD,         &cpu_state.seg_cs.base,             REG_INTEGER, REG_PERMANENT},
    [IREG_DS_base] = { REG_DWORD,         &cpu_state.seg_ds.base,             REG_INTEGER, REG_PERMANENT},
    [IREG_ES_base] = { REG_DWORD,         &cpu_state.seg_es.base,             REG_INTEGER, REG_PERMANENT},
    [IREG_FS_base] = { REG_DWORD,         &cpu_state.seg_fs.base,             REG_INTEGER, REG_PERMANENT},
    [IREG_GS_base] = { REG_DWORD,         &cpu_state.seg_gs.base,             REG_INTEGER, REG_PERMANENT},
    [IREG_SS_base] = { REG_DWORD,         &cpu_state.seg_ss.base,             REG_INTEGER, REG_PERMANENT},

    [IREG_CS_seg] = { REG_WORD,          &cpu_state.seg_cs.seg,              REG_INTEGER, REG_PERMANENT},
    [IREG_DS_seg] = { REG_WORD,          &cpu_state.seg_ds.seg,              REG_INTEGER, REG_PERMANENT},
    [IREG_ES_seg] = { REG_WORD,          &cpu_state.seg_es.seg,              REG_INTEGER, REG_PERMANENT},
    [IREG_FS_seg] = { REG_WORD,          &cpu_state.seg_fs.seg,              REG_INTEGER, REG_PERMANENT},
    [IREG_GS_seg] = { REG_WORD,          &cpu_state.seg_gs.seg,              REG_INTEGER, REG_PERMANENT},
    [IREG_SS_seg] = { REG_WORD,          &cpu_state.seg_ss.seg,              REG_INTEGER, REG_PERMANENT},

    [IREG_FPU_TOP] = { REG_DWORD,         &cpu_state.TOP,                     REG_INTEGER, REG_PERMANENT},

    [IREG_ST0] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST1] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST2] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST3] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST4] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST5] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST6] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST7] = { REG_FPU_ST_DOUBLE, &cpu_state.ST[0],                   REG_FP,      REG_PERMANENT},

    [IREG_tag0] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag1] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag2] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag3] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag4] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag5] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag6] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},
    [IREG_tag7] = { REG_FPU_ST_BYTE,   &cpu_state.tag[0],                  REG_INTEGER, REG_PERMANENT},

    [IREG_ST0_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST1_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST2_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST3_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST4_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST5_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST6_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_ST7_i64] = { REG_FPU_ST_QWORD,  &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},

    [IREG_MM0x] = { REG_QWORD,         &cpu_state.MM[0],                   REG_FP,      REG_PERMANENT},
    [IREG_MM1x] = { REG_QWORD,         &cpu_state.MM[1],                   REG_FP,      REG_PERMANENT},
    [IREG_MM2x] = { REG_QWORD,         &cpu_state.MM[2],                   REG_FP,      REG_PERMANENT},
    [IREG_MM3x] = { REG_QWORD,         &cpu_state.MM[3],                   REG_FP,      REG_PERMANENT},
    [IREG_MM4x] = { REG_QWORD,         &cpu_state.MM[4],                   REG_FP,      REG_PERMANENT},
    [IREG_MM5x] = { REG_QWORD,         &cpu_state.MM[5],                   REG_FP,      REG_PERMANENT},
    [IREG_MM6x] = { REG_QWORD,         &cpu_state.MM[6],                   REG_FP,      REG_PERMANENT},
    [IREG_MM7x] = { REG_QWORD,         &cpu_state.MM[7],                   REG_FP,      REG_PERMANENT},

    [IREG_NPXCx] = { REG_WORD,          &cpu_state.npxc,                    REG_INTEGER, REG_PERMANENT},
    [IREG_NPXSx] = { REG_WORD,          &cpu_state.npxs,                    REG_INTEGER, REG_PERMANENT},

    [IREG_flagsx]  = { REG_WORD,          &cpu_state.flags,                   REG_INTEGER, REG_PERMANENT},
    [IREG_eflagsx] = { REG_WORD,          &cpu_state.eflags,                  REG_INTEGER, REG_PERMANENT},

    [IREG_CS_limit_low] = { REG_DWORD,         &cpu_state.seg_cs.limit_low,        REG_INTEGER, REG_PERMANENT},
    [IREG_DS_limit_low] = { REG_DWORD,         &cpu_state.seg_ds.limit_low,        REG_INTEGER, REG_PERMANENT},
    [IREG_ES_limit_low] = { REG_DWORD,         &cpu_state.seg_es.limit_low,        REG_INTEGER, REG_PERMANENT},
    [IREG_FS_limit_low] = { REG_DWORD,         &cpu_state.seg_fs.limit_low,        REG_INTEGER, REG_PERMANENT},
    [IREG_GS_limit_low] = { REG_DWORD,         &cpu_state.seg_gs.limit_low,        REG_INTEGER, REG_PERMANENT},
    [IREG_SS_limit_low] = { REG_DWORD,         &cpu_state.seg_ss.limit_low,        REG_INTEGER, REG_PERMANENT},

    [IREG_CS_limit_high] = { REG_DWORD,         &cpu_state.seg_cs.limit_high,       REG_INTEGER, REG_PERMANENT},
    [IREG_DS_limit_high] = { REG_DWORD,         &cpu_state.seg_ds.limit_high,       REG_INTEGER, REG_PERMANENT},
    [IREG_ES_limit_high] = { REG_DWORD,         &cpu_state.seg_es.limit_high,       REG_INTEGER, REG_PERMANENT},
    [IREG_FS_limit_high] = { REG_DWORD,         &cpu_state.seg_fs.limit_high,       REG_INTEGER, REG_PERMANENT},
    [IREG_GS_limit_high] = { REG_DWORD,         &cpu_state.seg_gs.limit_high,       REG_INTEGER, REG_PERMANENT},
    [IREG_SS_limit_high] = { REG_DWORD,         &cpu_state.seg_ss.limit_high,       REG_INTEGER, REG_PERMANENT},

    [IREG_eaa16] = { REG_WORD,         &cpu_state.eaaddr,                  REG_INTEGER, REG_PERMANENT},
    [IREG_x87_op] = { REG_WORD,         &x87_op,                            REG_INTEGER, REG_PERMANENT},

    [IREG_fpu_op] = { REG_WORD,         &cpu_state.fpu_op,                            REG_INTEGER, REG_PERMANENT},
    [IREG_fpu_CS] = { REG_WORD,         &cpu_state.fpu_CS,                            REG_INTEGER, REG_PERMANENT},
    [IREG_fpu_cs] = { REG_DWORD,        &cpu_state.fpu_cs,                            REG_INTEGER, REG_PERMANENT},
    [IREG_fpu_pc] = { REG_DWORD,        &cpu_state.fpu_pc,                            REG_INTEGER, REG_PERMANENT},
    [IREG_sf_exc] = { REG_DWORD,        &cpu_state.sf_exc,                            REG_INTEGER, REG_PERMANENT},

 /*Temporary registers are stored on the stack, and are not guaranteed to
  be preserved across uOPs. They will not be written back if they will
  not be read again.*/
    [IREG_temp0] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp0_stack_offset,  REG_INTEGER, REG_VOLATILE },
    [IREG_temp1] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp1_stack_offset,  REG_INTEGER, REG_VOLATILE },
    [IREG_temp2] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp2_stack_offset,  REG_INTEGER, REG_VOLATILE },
    [IREG_temp3] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp3_stack_offset,  REG_INTEGER, REG_VOLATILE },
    [IREG_temp4] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp4_stack_offset,  REG_INTEGER, REG_VOLATILE },
    [IREG_temp5] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp5_stack_offset,  REG_INTEGER, REG_VOLATILE },
    [IREG_temp6] = { REG_DWORD,         (void *) (uintptr_t) IREG_temp6_stack_offset,  REG_INTEGER, REG_VOLATILE },

    [IREG_temp0d] = { REG_DOUBLE,        (void *) (uintptr_t) IREG_temp0d_stack_offset, REG_FP,      REG_VOLATILE },
    [IREG_temp1d] = { REG_DOUBLE,        (void *) (uintptr_t) IREG_temp1d_stack_offset, REG_FP,      REG_VOLATILE },
};

void
codegen_reg_mark_as_required(void)
{
    /* Mark the last version of all permanent registers (including EAX..EBX and trailing permanent regs) as required so they are flushed at block exit. */
    for (uint8_t reg = IREG_EAX; reg < IREG_COUNT; reg++) {
        if (ireg_data[reg].is_volatile != REG_PERMANENT)
            continue;

        int last_version = reg_last_version[reg];

        if ((reg == IREG_oldpc || reg == IREG_eaaddr || reg == IREG_eaa16 ||
             reg == IREG_ea_seg || reg == IREG_op32 || reg == IREG_ssegsx ||
             reg == IREG_rm_mod_reg) &&
            !(dirty_ir_regs[reg >> 6] & (1ull << (reg & 63))))
            continue;

        if (last_version > 0)
            reg_version[last_version][reg].flags |= REG_FLAGS_REQUIRED;
    }
    dirty_ir_regs[0] = dirty_ir_regs[1] = 0;
}

int
reg_is_integer(ir_reg_t ir_reg)
{
    int reg = IREG_GET_REG(ir_reg.reg);
    return (ireg_data[reg].type == REG_INTEGER && ireg_data[reg].native_size <= REG_DWORD);
}

int
reg_is_dword(ir_reg_t ir_reg)
{
    int reg = IREG_GET_REG(ir_reg.reg);
    return (ireg_data[reg].type == REG_INTEGER && ireg_data[reg].native_size == REG_DWORD);
}

void
codegen_check_regs(void)
{
    int i = 0;
    for (i = 0; i < IREG_COUNT; i++) {
        if (ireg_is_volatile(i) != (ireg_data[i].is_volatile == REG_VOLATILE))
            fatal("Register %d volatility mismatch between ireg_is_volatile() and ireg_data[]!\n", i);

        if (ireg_data[i].is_volatile == REG_VOLATILE)
            continue;

        if (ireg_data[i].p && ((uintptr_t)ireg_data[i].p - (uintptr_t)&cpu_state) >= sizeof(cpu_state)) {
            fatal("Register number %d outside cpu_state!\n", i);
        }
    }
}

void
codegen_reg_reset(void)
{
    int c;

    host_reg_set.regs        = _host_regs;
    host_reg_set.dirty       = _host_reg_dirty;
    host_reg_set.last_used   = _host_reg_last_used;
    host_reg_set.reg_list    = codegen_host_reg_list;
    host_reg_set.clock       = 0;
    host_reg_set.locked      = 0;
    host_reg_set.nr_regs     = CODEGEN_HOST_REGS;
    host_fp_reg_set.regs     = host_fp_regs;
    host_fp_reg_set.dirty    = host_fp_reg_dirty;
    host_fp_reg_set.last_used = host_fp_reg_last_used;
    host_fp_reg_set.reg_list = codegen_host_fp_reg_list;
    host_fp_reg_set.clock    = 0;
    host_fp_reg_set.locked   = 0;
    host_fp_reg_set.nr_regs  = CODEGEN_HOST_FP_REGS;

    dirty_ir_regs[0] = dirty_ir_regs[1] = 0;

    memset(reg_last_version, 0, sizeof(reg_last_version));
    memset(reg_version[0], 0, IREG_COUNT * sizeof(reg_version[0][0]));
    for (c = 0; c < CODEGEN_HOST_REGS; c++) {
        host_reg_set.regs[c]      = invalid_ir_reg;
        host_reg_set.dirty[c]     = 0;
        host_reg_set.last_used[c] = 0;
    }
    for (c = 0; c < CODEGEN_HOST_FP_REGS; c++) {
        host_fp_reg_set.regs[c]      = invalid_ir_reg;
        host_fp_reg_set.dirty[c]     = 0;
        host_fp_reg_set.last_used[c] = 0;
    }

    reg_dead_list        = 0;
    max_version_refcount = 0;
}

static inline int
ir_get_refcount(ir_reg_t ir_reg)
{
    return reg_version[ir_reg.version][IREG_GET_REG(ir_reg.reg)].refcount;
}

static inline host_reg_set_t *
get_reg_set(ir_reg_t ir_reg)
{
    if (ireg_data[IREG_GET_REG(ir_reg.reg)].type == REG_INTEGER)
        return &host_reg_set;
    else
        return &host_fp_reg_set;
}

static void
codegen_reg_load(host_reg_set_t *reg_set, codeblock_t *block, int c, ir_reg_t ir_reg)
{
    switch (ireg_data[IREG_GET_REG(ir_reg.reg)].native_size) {
        case REG_BYTE:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_INTEGER)
                fatal("codegen_reg_load - REG_BYTE !REG_INTEGER\n");
            if ((uintptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p < 256)
                fatal("codegen_reg_load - REG_BYTE %p\n", ireg_data[IREG_GET_REG(ir_reg.reg)].p);
#endif
            codegen_direct_read_8(block, reg_set->reg_list[c].reg, ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            break;

        case REG_WORD:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_INTEGER)
                fatal("codegen_reg_load - REG_WORD !REG_INTEGER\n");
#endif
            if ((uintptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p < 256)
                codegen_direct_read_16_stack(block, reg_set->reg_list[c].reg, (intptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            else
                codegen_direct_read_16(block, reg_set->reg_list[c].reg, ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            break;

        case REG_DWORD:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_INTEGER)
                fatal("codegen_reg_load - REG_DWORD !REG_INTEGER\n");
#endif
            if ((uintptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p < 256)
                codegen_direct_read_32_stack(block, reg_set->reg_list[c].reg, (intptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            else
                codegen_direct_read_32(block, reg_set->reg_list[c].reg, ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            break;

        case REG_QWORD:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_FP)
                fatal("codegen_reg_load - REG_QWORD !REG_FP\n");
#endif
            if ((uintptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p < 256)
                codegen_direct_read_64_stack(block, reg_set->reg_list[c].reg, (intptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            else
                codegen_direct_read_64(block, reg_set->reg_list[c].reg, ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            break;

        case REG_POINTER:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_INTEGER)
                fatal("codegen_reg_load - REG_POINTER !REG_INTEGER\n");
#endif
            if ((uintptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p < 256)
                codegen_direct_read_pointer_stack(block, reg_set->reg_list[c].reg, (intptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            else
                codegen_direct_read_pointer(block, reg_set->reg_list[c].reg, ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            break;

        case REG_DOUBLE:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_FP)
                fatal("codegen_reg_load - REG_DOUBLE !REG_FP\n");
#endif
            if ((uintptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p < 256)
                codegen_direct_read_double_stack(block, reg_set->reg_list[c].reg, (intptr_t) ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            else
                codegen_direct_read_double(block, reg_set->reg_list[c].reg, ireg_data[IREG_GET_REG(ir_reg.reg)].p);
            break;

        case REG_FPU_ST_BYTE:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_INTEGER)
                fatal("codegen_reg_load - REG_FPU_ST_BYTE !REG_INTEGER\n");
#endif
            if (block->flags & CODEBLOCK_STATIC_TOP)
                codegen_direct_read_8(block, reg_set->reg_list[c].reg, &cpu_state.tag[IREG_GET_REG(ir_reg.reg) - IREG_tag0]);
            else
                codegen_direct_read_st_8(block, reg_set->reg_list[c].reg, &cpu_state.tag[0], IREG_GET_REG(ir_reg.reg) - IREG_tag0);
            break;

        case REG_FPU_ST_QWORD:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_FP)
                fatal("codegen_reg_load - REG_FPU_ST_QWORD !REG_FP\n");
#endif
            if (block->flags & CODEBLOCK_STATIC_TOP)
                codegen_direct_read_64(block, reg_set->reg_list[c].reg, &cpu_state.MM[IREG_GET_REG(ir_reg.reg) - IREG_ST0_i64]);
            else
                codegen_direct_read_st_64(block, reg_set->reg_list[c].reg, &cpu_state.MM[0], IREG_GET_REG(ir_reg.reg) - IREG_ST0_i64);
            break;

        case REG_FPU_ST_DOUBLE:
#ifndef RELEASE_BUILD
            if (ireg_data[IREG_GET_REG(ir_reg.reg)].type != REG_FP)
                fatal("codegen_reg_load - REG_FPU_ST_DOUBLE !REG_FP\n");
#endif
            if (block->flags & CODEBLOCK_STATIC_TOP)
                codegen_direct_read_double(block, reg_set->reg_list[c].reg, &cpu_state.ST[IREG_GET_REG(ir_reg.reg) - IREG_ST0]);
            else
                codegen_direct_read_st_double(block, reg_set->reg_list[c].reg, &cpu_state.ST[0], IREG_GET_REG(ir_reg.reg) - IREG_ST0);
            break;

        default:
            fatal("codegen_reg_load - native_size=%i reg=%i\n", ireg_data[IREG_GET_REG(ir_reg.reg)].native_size, IREG_GET_REG(ir_reg.reg));
    }

    reg_set->regs[c] = ir_reg;
    codegen_stats.reg_reloads++;
}

static void
codegen_reg_writeback(host_reg_set_t *reg_set, codeblock_t *block, int c, int invalidate)
{
    int   ir_reg = IREG_GET_REG(reg_set->regs[c].reg);
    void *p      = ireg_data[ir_reg].p;

    if (!reg_version[reg_set->regs[c].version][ir_reg].refcount &&
        (ireg_data[ir_reg].is_volatile ||
         !(reg_version[reg_set->regs[c].version][ir_reg].flags & REG_FLAGS_REQUIRED))) {
        if (invalidate) {
            reg_set->regs[c]      = invalid_ir_reg;
            reg_set->last_used[c] = 0;
        }
        reg_set->dirty[c] = 0;
        codegen_stats.reg_writebacks_skipped_dead++;
        return;
    }

    switch (ireg_data[ir_reg].native_size) {
        case REG_BYTE:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_INTEGER)
                fatal("codegen_reg_writeback - REG_BYTE !REG_INTEGER\n");
            if ((uintptr_t) p < 256)
                fatal("codegen_reg_writeback - REG_BYTE %p\n", p);
#endif
            codegen_direct_write_8(block, p, reg_set->reg_list[c].reg);
            break;

        case REG_WORD:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_INTEGER)
                fatal("codegen_reg_writeback - REG_WORD !REG_INTEGER\n");
            if ((uintptr_t) p < 256)
                fatal("codegen_reg_writeback - REG_WORD %p\n", p);
#endif
            codegen_direct_write_16(block, p, reg_set->reg_list[c].reg);
            break;

        case REG_DWORD:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_INTEGER)
                fatal("codegen_reg_writeback - REG_DWORD !REG_INTEGER\n");
#endif
            if ((uintptr_t) p < 256)
                codegen_direct_write_32_stack(block, (intptr_t) p, reg_set->reg_list[c].reg);
            else
                codegen_direct_write_32(block, p, reg_set->reg_list[c].reg);
            break;

        case REG_QWORD:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_FP)
                fatal("codegen_reg_writeback - REG_QWORD !REG_FP\n");
#endif
            if ((uintptr_t) p < 256)
                codegen_direct_write_64_stack(block, (intptr_t) p, reg_set->reg_list[c].reg);
            else
                codegen_direct_write_64(block, p, reg_set->reg_list[c].reg);
            break;

        case REG_POINTER:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_INTEGER)
                fatal("codegen_reg_writeback - REG_POINTER !REG_INTEGER\n");
            if ((uintptr_t) p < 256)
                fatal("codegen_reg_writeback - REG_POINTER %p\n", p);
#endif
            codegen_direct_write_ptr(block, p, reg_set->reg_list[c].reg);
            break;

        case REG_DOUBLE:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_FP)
                fatal("codegen_reg_writeback - REG_DOUBLE !REG_FP\n");
#endif
            if ((uintptr_t) p < 256)
                codegen_direct_write_double_stack(block, (intptr_t) p, reg_set->reg_list[c].reg);
            else
                codegen_direct_write_double(block, p, reg_set->reg_list[c].reg);
            break;

        case REG_FPU_ST_BYTE:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_INTEGER)
                fatal("codegen_reg_writeback - REG_FPU_ST_BYTE !REG_INTEGER\n");
#endif
            if (block->flags & CODEBLOCK_STATIC_TOP)
                codegen_direct_write_8(block, &cpu_state.tag[IREG_GET_REG(reg_set->regs[c].reg) - IREG_tag0], reg_set->reg_list[c].reg);
            else
                codegen_direct_write_st_8(block, &cpu_state.tag[0], IREG_GET_REG(reg_set->regs[c].reg) - IREG_tag0, reg_set->reg_list[c].reg);
            break;

        case REG_FPU_ST_QWORD:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_FP)
                fatal("codegen_reg_writeback - REG_FPU_ST_QWORD !REG_FP\n");
#endif
            if (block->flags & CODEBLOCK_STATIC_TOP)
                codegen_direct_write_64(block, &cpu_state.MM[IREG_GET_REG(reg_set->regs[c].reg) - IREG_ST0_i64], reg_set->reg_list[c].reg);
            else
                codegen_direct_write_st_64(block, &cpu_state.MM[0], IREG_GET_REG(reg_set->regs[c].reg) - IREG_ST0_i64, reg_set->reg_list[c].reg);
            break;

        case REG_FPU_ST_DOUBLE:
#ifndef RELEASE_BUILD
            if (ireg_data[ir_reg].type != REG_FP)
                fatal("codegen_reg_writeback - REG_FPU_ST_DOUBLE !REG_FP\n");
#endif
            if (block->flags & CODEBLOCK_STATIC_TOP)
                codegen_direct_write_double(block, &cpu_state.ST[IREG_GET_REG(reg_set->regs[c].reg) - IREG_ST0], reg_set->reg_list[c].reg);
            else
                codegen_direct_write_st_double(block, &cpu_state.ST[0], IREG_GET_REG(reg_set->regs[c].reg) - IREG_ST0, reg_set->reg_list[c].reg);
            break;

        default:
            fatal("codegen_reg_flush - native_size=%i\n", ireg_data[ir_reg].native_size);
    }

    if (invalidate) {
        reg_set->regs[c]      = invalid_ir_reg;
        reg_set->last_used[c] = 0;
    }
    reg_set->dirty[c] = 0;
    codegen_stats.reg_writebacks++;
}

#ifdef CODEGEN_BACKEND_HAS_MOV_IMM
void
codegen_reg_write_imm(codeblock_t *block, ir_reg_t ir_reg, uint32_t imm_data)
{
    int   reg_idx = IREG_GET_REG(ir_reg.reg);
    void *p       = ireg_data[reg_idx].p;

    switch (ireg_data[reg_idx].native_size) {
        case REG_BYTE:
#    ifndef RELEASE_BUILD
            if ((uintptr_t) p < 256)
                fatal("codegen_reg_write_imm - REG_BYTE %p\n", p);
#    endif
            codegen_direct_write_8_imm(block, p, imm_data);
            break;

        case REG_WORD:
#    ifndef RELEASE_BUILD
            if ((uintptr_t) p < 256)
                fatal("codegen_reg_write_imm - REG_WORD %p\n", p);
#    endif
            codegen_direct_write_16_imm(block, p, imm_data);
            break;

        case REG_DWORD:
            if ((uintptr_t) p < 256)
                codegen_direct_write_32_imm_stack(block, (int) ((uintptr_t) p), imm_data);
            else
                codegen_direct_write_32_imm(block, p, imm_data);
            break;

        case REG_POINTER:
        case REG_QWORD:
        case REG_DOUBLE:
        case REG_FPU_ST_BYTE:
        case REG_FPU_ST_QWORD:
        case REG_FPU_ST_DOUBLE:
        default:
            fatal("codegen_reg_write_imm - native_size=%i\n", ireg_data[reg_idx].native_size);
    }
}
#endif

static void
alloc_reg(ir_reg_t ir_reg)
{
#ifdef CODEGEN_BACKEND_PINS_CYCLES
    if (IREG_GET_REG(ir_reg.reg) == IREG_cycles)
        return;
#endif
    host_reg_set_t *reg_set = get_reg_set(ir_reg);
    int             nr_regs = (reg_set == &host_reg_set) ? CODEGEN_HOST_REGS : CODEGEN_HOST_FP_REGS;

    for (int c = 0; c < nr_regs; c++) {
        if (IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg)) {
#ifndef RELEASE_BUILD
            if (reg_set->regs[c].version != ir_reg.version)
                fatal("alloc_reg - host_regs[c].version != ir_reg.version  %i %p %p  %i %i\n", c, reg_set, &host_reg_set, reg_set->regs[c].reg, ir_reg.reg);
#endif
            reg_set->locked |= (1u << c);
            return;
        }
    }
}

static void
alloc_dest_reg(ir_reg_t ir_reg, int dest_reference)
{
#ifdef CODEGEN_BACKEND_PINS_CYCLES
    if (IREG_GET_REG(ir_reg.reg) == IREG_cycles)
        return;
#endif
    host_reg_set_t *reg_set = get_reg_set(ir_reg);
    int             nr_regs = (reg_set == &host_reg_set) ? CODEGEN_HOST_REGS : CODEGEN_HOST_FP_REGS;

    for (int c = 0; c < nr_regs; c++) {
        if (IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg)) {
            if (reg_set->regs[c].version == ir_reg.version) {
                reg_set->locked |= (1u << c);
            } else {
                /*The immediate prior version may have been
                  optimised out, so search backwards to find the
                  last valid version*/
                int prev_version = ir_reg.version - 1;
                while (prev_version >= 0) {
                    const reg_version_t *regv = &reg_version[prev_version][IREG_GET_REG(reg_set->regs[c].reg)];

                    if (!(regv->flags & REG_FLAGS_DEAD)) {
                        if (prev_version == reg_set->regs[c].version && regv->refcount == dest_reference) {
                            reg_set->locked |= (1u << c);
                            return;
                        }
                        break;
                    }
                    prev_version--;
                }
                fatal("codegen_reg_alloc_register - host_regs[c].version != dest_reg_a.version  %i,%i %i\n", reg_set->regs[c].version, ir_reg.version, dest_reference);
            }
            return;
        }
    }
}

void
codegen_reg_alloc_register(ir_reg_t dest_reg_a, ir_reg_t src_reg_a, ir_reg_t src_reg_b, ir_reg_t src_reg_c)
{
    int dest_reference = 0;

    host_reg_set.locked    = 0;
    host_fp_reg_set.locked = 0;

    if (!ir_reg_is_invalid(dest_reg_a)) {
        if (!ir_reg_is_invalid(src_reg_a) && IREG_GET_REG(src_reg_a.reg) == IREG_GET_REG(dest_reg_a.reg) && src_reg_a.version == dest_reg_a.version - 1)
            dest_reference++;
        if (!ir_reg_is_invalid(src_reg_b) && IREG_GET_REG(src_reg_b.reg) == IREG_GET_REG(dest_reg_a.reg) && src_reg_b.version == dest_reg_a.version - 1)
            dest_reference++;
        if (!ir_reg_is_invalid(src_reg_c) && IREG_GET_REG(src_reg_c.reg) == IREG_GET_REG(dest_reg_a.reg) && src_reg_c.version == dest_reg_a.version - 1)
            dest_reference++;
    }
    if (!ir_reg_is_invalid(src_reg_a))
        alloc_reg(src_reg_a);
    if (!ir_reg_is_invalid(src_reg_b))
        alloc_reg(src_reg_b);
    if (!ir_reg_is_invalid(src_reg_c))
        alloc_reg(src_reg_c);
    if (!ir_reg_is_invalid(dest_reg_a))
        alloc_dest_reg(dest_reg_a, dest_reference);
}

/* Pick the lowest-cost unlocked host slot using eviction tier (empty, dead
 * volatile, zero-refcount clean/dirty, then live clean/dirty) with LRU
 * tie-breaking, flush/invalidate any alias of ir_reg, and evict the victim. */
static int
codegen_reg_alloc_victim(host_reg_set_t *reg_set, codeblock_t *block, ir_reg_t ir_reg, const char *caller)
{
    int      best_c    = -1;
    int      best_tier = 99;
    uint32_t best_used = UINT32_MAX;

    for (int i = 0; i < reg_set->nr_regs; i++) {
        int      tier;
        uint32_t used;

        if (reg_set->locked & (1u << i))
            continue;
        if (ir_reg_is_invalid(reg_set->regs[i])) {
            best_c = i;
            break;
        }

        int reg_idx = IREG_GET_REG(reg_set->regs[i].reg);
        int is_vol  = ireg_data[reg_idx].is_volatile;
        int dirty   = reg_set->dirty[i];
        int refcnt  = ir_get_refcount(reg_set->regs[i]);

        if (!refcnt) {
            if (is_vol || !(reg_version[reg_set->regs[i].version][reg_idx].flags & REG_FLAGS_REQUIRED))
                tier = 1;
            else if (!dirty)
                tier = 2;
            else
                tier = 3;
        } else {
            tier = dirty ? 5 : 4;
        }

        used = reg_set->last_used[i];
        if (tier < best_tier || (tier == best_tier && used < best_used)) {
            best_c    = i;
            best_tier = tier;
            best_used = used;
        }
    }

    if (best_c == -1)
        fatal("%s - out of registers\n", caller);

    if (!ir_reg_is_invalid(reg_set->regs[best_c]))
        codegen_stats.reg_victim_evicts++;

    /* Flush and invalidate any other copy of this IR register. */
    for (int i = 0; i < reg_set->nr_regs; i++) {
        if (i != best_c && !ir_reg_is_invalid(reg_set->regs[i]) && IREG_GET_REG(reg_set->regs[i].reg) == IREG_GET_REG(ir_reg.reg)) {
            if (reg_set->dirty[i])
                codegen_reg_writeback(reg_set, block, i, 1);
            else {
                reg_set->regs[i]      = invalid_ir_reg;
                reg_set->dirty[i]     = 0;
                reg_set->last_used[i] = 0;
            }
        }
    }
    if (reg_set->dirty[best_c]) {
        codegen_stats.reg_victim_dirty_spills++;
        codegen_reg_writeback(reg_set, block, best_c, 1);
    }

    return best_c;
}

ir_host_reg_t
codegen_reg_alloc_read_reg(codeblock_t *block, ir_reg_t ir_reg, int *host_reg_idx)
{
#ifdef CODEGEN_BACKEND_PINS_CYCLES
    if (IREG_GET_REG(ir_reg.reg) == IREG_cycles) {
        if (host_reg_idx)
            *host_reg_idx = -1;
        return REG_CYCLES | IREG_GET_SIZE(ir_reg.reg);
    }
#endif
    host_reg_set_t *reg_set = get_reg_set(ir_reg);
    int             c;

    /*Search for required register: prefer an exact version match first*/
    for (c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg) && reg_set->regs[c].version == ir_reg.version) {
            break;
        }
    }
    if (c == reg_set->nr_regs) {
        for (c = 0; c < reg_set->nr_regs; c++) {
            if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg) && reg_set->regs[c].version <= ir_reg.version) {
                reg_version[reg_set->regs[c].version][IREG_GET_REG(reg_set->regs[c].reg)].refcount++;
                break;
            }
#ifndef RELEASE_BUILD
            if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg) && reg_version[reg_set->regs[c].version][IREG_GET_REG(reg_set->regs[c].reg)].refcount)
                fatal("codegen_reg_alloc_read_reg - version mismatch!\n");
#endif
        }
    }

    if (c == reg_set->nr_regs) {
        c = codegen_reg_alloc_victim(reg_set, block, ir_reg, "codegen_reg_alloc_read_reg");
        codegen_reg_load(reg_set, block, c, ir_reg);
        reg_set->locked |= (1u << c);
        reg_set->dirty[c] = 0;
    }

    reg_set->last_used[c] = ++reg_set->clock;
    reg_version[reg_set->regs[c].version][IREG_GET_REG(reg_set->regs[c].reg)].refcount--;
#ifndef RELEASE_BUILD
    if (reg_version[reg_set->regs[c].version][IREG_GET_REG(reg_set->regs[c].reg)].refcount == (uint8_t) -1)
        fatal("codegen_reg_alloc_read_reg - refcount < 0\n");
#endif

    if (host_reg_idx)
        *host_reg_idx = c;
    return reg_set->reg_list[c].reg | IREG_GET_SIZE(ir_reg.reg);
}

ir_host_reg_t
codegen_reg_alloc_write_reg(codeblock_t *block, ir_reg_t ir_reg)
{
#ifdef CODEGEN_BACKEND_PINS_CYCLES
    if (IREG_GET_REG(ir_reg.reg) == IREG_cycles) {
        return REG_CYCLES | IREG_GET_SIZE(ir_reg.reg);
    }
#endif
    host_reg_set_t *reg_set = get_reg_set(ir_reg);
    int             c;

    /*Search for previous version in host register*/
    for (c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg)) {
            if (reg_set->regs[c].version <= ir_reg.version - 1) {
#ifndef RELEASE_BUILD
                if (reg_version[reg_set->regs[c].version][IREG_GET_REG(reg_set->regs[c].reg)].refcount != 0)
                    fatal("codegen_reg_alloc_write_reg - previous version refcount != 0\n");
#endif
                break;
            }
        }
    }

    if (c == reg_set->nr_regs) {
        c = codegen_reg_alloc_victim(reg_set, block, ir_reg, "codegen_reg_alloc_write_reg");
    }

    reg_set->regs[c].reg     = ir_reg.reg;
    reg_set->regs[c].version = ir_reg.version;
    reg_set->dirty[c]        = 1;
    reg_set->last_used[c]    = ++reg_set->clock;
    return reg_set->reg_list[c].reg | IREG_GET_SIZE(ir_reg.reg);
}

#ifdef CODEGEN_BACKEND_HAS_MOV_IMM
int
codegen_reg_is_loaded(ir_reg_t ir_reg)
{
#ifdef CODEGEN_BACKEND_PINS_CYCLES
    if (IREG_GET_REG(ir_reg.reg) == IREG_cycles)
        return 1;
#endif
    const host_reg_set_t *reg_set = get_reg_set(ir_reg);

    /*Search for previous version in host register*/
    for (int c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(ir_reg.reg)) {
            if (reg_set->regs[c].version <= ir_reg.version - 1) {
#    ifndef RELEASE_BUILD
                if (reg_version[reg_set->regs[c].version][IREG_GET_REG(reg_set->regs[c].reg)].refcount != 0)
                    fatal("codegen_reg_alloc_write_reg - previous version refcount != 0\n");
#    endif
                return 1;
            }
        }
    }
    return 0;
}
#endif

void
codegen_reg_rename(codeblock_t *block, ir_reg_t src, ir_reg_t dst)
{
#ifdef CODEGEN_BACKEND_PINS_CYCLES
    if (IREG_GET_REG(src.reg) == IREG_cycles || IREG_GET_REG(dst.reg) == IREG_cycles) {
#    ifndef RELEASE_BUILD
        fatal("codegen_reg_rename: cannot rename pinned IREG_cycles\n");
#    endif
        return;
    }
#endif
    host_reg_set_t *reg_set = get_reg_set(src);
    int             c;
    int             target;

#if 0
    pclog("rename: %i.%i -> %i.%i\n", src.reg,src.version, dst.reg, dst.version);
#endif

    /*Search for required register*/
    for (c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(src.reg) && reg_set->regs[c].version == src.version)
            break;
    }
    if (c == reg_set->nr_regs)
        fatal("codegen_reg_rename: Can't find register to rename\n");
    target = c;
    if (reg_set->dirty[target])
        codegen_reg_writeback(reg_set, block, target, 0);
    reg_set->regs[target]      = dst;
    reg_set->dirty[target]     = 1;
    reg_set->last_used[target] = ++reg_set->clock;
#if 0
    pclog("renamed reg %i dest=%i.%i\n", target, dst.reg, dst.version);
#endif

    /*Invalidate any stale copies of the dest register*/
    for (c = 0; c < reg_set->nr_regs; c++) {
        if (c == target)
            continue;
        if (!ir_reg_is_invalid(reg_set->regs[c]) && IREG_GET_REG(reg_set->regs[c].reg) == IREG_GET_REG(dst.reg)) {
            reg_set->regs[c]      = invalid_ir_reg;
            reg_set->dirty[c]     = 0;
            reg_set->last_used[c] = 0;
        }
    }
}

static void
codegen_reg_flush_set(host_reg_set_t *reg_set, codeblock_t *block)
{
    for (int c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && reg_set->dirty[c]) {
            codegen_reg_writeback(reg_set, block, c, 0);
        }
        if ((reg_set->reg_list[c].flags & HOST_REG_FLAG_VOLATILE) ||
            (!ir_reg_is_invalid(reg_set->regs[c]) &&
             (IREG_GET_REG(reg_set->regs[c].reg) == IREG_cycles ||
              IREG_GET_REG(reg_set->regs[c].reg) == IREG_exit_request))) {
            reg_set->regs[c]      = invalid_ir_reg;
            reg_set->dirty[c]     = 0;
            reg_set->last_used[c] = 0;
        }
    }
}

void
codegen_reg_flush(UNUSED(ir_data_t *ir), codeblock_t *block)
{
    codegen_stats.reg_flushes++;
    codegen_reg_flush_set(&host_reg_set, block);
    codegen_reg_flush_set(&host_fp_reg_set, block);
}

int
codegen_reg_flush_clobbers_rflags(const codeblock_t *block)
{
    if (block->flags & CODEBLOCK_STATIC_TOP)
        return 0;

    for (int c = 0; c < host_reg_set.nr_regs; c++) {
        if (!ir_reg_is_invalid(host_reg_set.regs[c]) && host_reg_set.dirty[c]) {
            int ir_reg = IREG_GET_REG(host_reg_set.regs[c].reg);
            if (ireg_data[ir_reg].native_size == REG_FPU_ST_BYTE)
                return 1;
        }
    }
    for (int c = 0; c < host_fp_reg_set.nr_regs; c++) {
        if (!ir_reg_is_invalid(host_fp_reg_set.regs[c]) && host_fp_reg_set.dirty[c]) {
            int ir_reg = IREG_GET_REG(host_fp_reg_set.regs[c].reg);
            if (ireg_data[ir_reg].native_size == REG_FPU_ST_QWORD ||
                ireg_data[ir_reg].native_size == REG_FPU_ST_DOUBLE)
                return 1;
        }
    }
    return 0;
}

void
codegen_reg_flush_flags(codeblock_t *block)
{
    for (int c = 0; c < host_reg_set.nr_regs; c++) {
        if (ir_reg_is_invalid(host_reg_set.regs[c]))
            continue;
        int ir_reg = IREG_GET_REG(host_reg_set.regs[c].reg);
        if (ir_reg == IREG_flags_op || ir_reg == IREG_flags_res ||
            ir_reg == IREG_flags_op1 || ir_reg == IREG_flags_op2 ||
            ir_reg == IREG_flagsx) {
            if (host_reg_set.dirty[c])
                codegen_reg_writeback(&host_reg_set, block, c, 0);
            if (ir_reg == IREG_flagsx) {
                host_reg_set.regs[c]      = invalid_ir_reg;
                host_reg_set.dirty[c]     = 0;
                host_reg_set.last_used[c] = 0;
            }
        }
    }
}

#if defined __amd64__ || defined _M_X64
static void
codegen_reg_flush_set_mem_cold(host_reg_set_t *reg_set, codeblock_t *block, int dest_ir_reg)
{
    for (int c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && reg_set->dirty[c]) {
            int ir_reg   = IREG_GET_REG(reg_set->regs[c].reg);
            int ver      = reg_set->regs[c].version;
            int required = (reg_version[ver][ir_reg].flags & REG_FLAGS_REQUIRED) != 0;
            int refcnt   = reg_version[ver][ir_reg].refcount;
            int host_reg = reg_set->reg_list[c].reg;

            if (!refcnt && (ireg_data[ir_reg].is_volatile || !required)) {
                reg_set->dirty[c] = 0;
            } else if (ireg_data[ir_reg].is_volatile || (uintptr_t) ireg_data[ir_reg].p < 256) {
                /* Stack temporaries stay live in non-volatile GPR/XMMs across the slowpath. */
                if (reg_set->reg_list[c].flags & HOST_REG_FLAG_VOLATILE) {
                    codegen_stats.mem_cold_eager++;
                    codegen_reg_writeback(reg_set, block, c, 0);
                }
            } else if ((reg_set->reg_list[c].flags & HOST_REG_FLAG_VOLATILE) ||
                       ir_reg == dest_ir_reg ||
                       ir_reg == IREG_exit_request) {
                codegen_stats.mem_cold_eager++;
                codegen_reg_writeback(reg_set, block, c, 0);
            } else {
                codegen_stats.mem_cold_deferred++;
                switch (ireg_data[ir_reg].native_size) {
                    case REG_BYTE:
                        codegen_mem_cold_flush_add(ireg_data[ir_reg].p, COLD_FLUSH_GPR8, host_reg, 0);
                        break;
                    case REG_WORD:
                        codegen_mem_cold_flush_add(ireg_data[ir_reg].p, COLD_FLUSH_GPR16, host_reg, 0);
                        break;
                    case REG_DWORD:
                        codegen_mem_cold_flush_add(ireg_data[ir_reg].p, COLD_FLUSH_GPR32, host_reg, 0);
                        break;
                    case REG_POINTER:
                        codegen_mem_cold_flush_add(ireg_data[ir_reg].p, COLD_FLUSH_GPR64, host_reg, 0);
                        break;
                    case REG_QWORD:
                    case REG_DOUBLE:
                        codegen_mem_cold_flush_add(ireg_data[ir_reg].p, COLD_FLUSH_XMM64, host_reg, 0);
                        break;
                    case REG_FPU_ST_QWORD: {
                        int idx = ir_reg - IREG_ST0_i64;
                        if (block->flags & CODEBLOCK_STATIC_TOP)
                            codegen_mem_cold_flush_add(&cpu_state.MM[idx], COLD_FLUSH_XMM64, host_reg, 0);
                        else
                            codegen_mem_cold_flush_add(&cpu_state.MM[0], COLD_FLUSH_XMM64_ST, host_reg, idx);
                        break;
                    }
                    case REG_FPU_ST_DOUBLE: {
                        int idx = ir_reg - IREG_ST0;
                        if (block->flags & CODEBLOCK_STATIC_TOP)
                            codegen_mem_cold_flush_add(&cpu_state.ST[idx], COLD_FLUSH_XMM64, host_reg, 0);
                        else
                            codegen_mem_cold_flush_add(&cpu_state.ST[0], COLD_FLUSH_XMM64_ST, host_reg, idx);
                        break;
                    }
                    case REG_FPU_ST_BYTE:
                        if (block->flags & CODEBLOCK_STATIC_TOP)
                            codegen_mem_cold_flush_add(&cpu_state.tag[ir_reg - IREG_tag0], COLD_FLUSH_GPR8, host_reg, 0);
                        else
                            codegen_reg_writeback(reg_set, block, c, 0);
                        break;
                    default:
                        codegen_reg_writeback(reg_set, block, c, 0);
                        break;
                }
            }
        }
        if ((reg_set->reg_list[c].flags & HOST_REG_FLAG_VOLATILE) ||
            (!ir_reg_is_invalid(reg_set->regs[c]) &&
             (IREG_GET_REG(reg_set->regs[c].reg) == IREG_cycles ||
              IREG_GET_REG(reg_set->regs[c].reg) == IREG_exit_request))) {
            reg_set->regs[c]      = invalid_ir_reg;
            reg_set->dirty[c]     = 0;
            reg_set->last_used[c] = 0;
        }
    }
}

void
codegen_reg_flush_mem_cold(UNUSED(ir_data_t *ir), codeblock_t *block, ir_reg_t dest_reg_a)
{
    int dest_ir_reg = !ir_reg_is_invalid(dest_reg_a) ? IREG_GET_REG(dest_reg_a.reg) : -1;

    codegen_mem_cold_flush_reset();
    codegen_reg_flush_set_mem_cold(&host_reg_set, block, dest_ir_reg);
    codegen_reg_flush_set_mem_cold(&host_fp_reg_set, block, dest_ir_reg);
}

uint16_t
codegen_reg_get_live_xmm_mask(void)
{
    uint16_t mask = 0;

    for (int c = 0; c < host_fp_reg_set.nr_regs; c++) {
        if (!ir_reg_is_invalid(host_fp_reg_set.regs[c])) {
            int ir_reg = IREG_GET_REG(host_fp_reg_set.regs[c].reg);
            int ver    = host_fp_reg_set.regs[c].version;
            if (reg_version[ver][ir_reg].refcount <= 0 && !host_fp_reg_set.dirty[c])
                continue;
            int host_reg = host_fp_reg_set.reg_list[c].reg;
#ifdef _WIN64
            if (host_reg >= 1 && host_reg <= 5)
#else
            if (host_reg >= 1 && host_reg <= 15)
#endif
                mask |= (uint16_t) (1u << host_reg);
        }
    }
    return mask;
}

uint16_t
codegen_reg_get_live_gpr_mask(void)
{
    uint16_t mask = 0;
    /* Caller-saved allocatable GPRs that C helpers and slowpaths may clobber. */
    const uint16_t volatile_gpr_mask = (1u << 0 /* RAX */) | (1u << 2 /* RDX */) |
                                       (1u << 8 /* R8 */) | (1u << 9 /* R9 */) |
                                       (1u << 10 /* R10 */) | (1u << 11 /* R11 */);

    for (int c = 0; c < host_reg_set.nr_regs; c++) {
        if (!ir_reg_is_invalid(host_reg_set.regs[c])) {
            int ir_reg = IREG_GET_REG(host_reg_set.regs[c].reg);
            int ver    = host_reg_set.regs[c].version;
            if (reg_version[ver][ir_reg].refcount <= 0 && !host_reg_set.dirty[c])
                continue;
            int host_reg = host_reg_set.reg_list[c].reg;
            if (volatile_gpr_mask & (1u << host_reg))
                mask |= (uint16_t) (1u << host_reg);
        }
    }
    return mask;
}
#endif

void
codegen_reg_flush_invalidate(UNUSED(ir_data_t *ir), codeblock_t *block)
{
    host_reg_set_t *reg_set;
    int             c;

    codegen_stats.reg_flush_invalidates++;
    reg_set = &host_reg_set;
    for (c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && reg_set->dirty[c]) {
            codegen_reg_writeback(reg_set, block, c, 1);
        }
        reg_set->regs[c]      = invalid_ir_reg;
        reg_set->dirty[c]     = 0;
        reg_set->last_used[c] = 0;
    }

    reg_set = &host_fp_reg_set;
    for (c = 0; c < reg_set->nr_regs; c++) {
        if (!ir_reg_is_invalid(reg_set->regs[c]) && reg_set->dirty[c]) {
            codegen_reg_writeback(reg_set, block, c, 1);
        }
        reg_set->regs[c]      = invalid_ir_reg;
        reg_set->dirty[c]     = 0;
        reg_set->last_used[c] = 0;
    }
}

/*Process dead register list, and optimise out register versions and uOPs where
  possible*/
void
codegen_reg_process_dead_list(ir_data_t *ir)
{
    while (reg_dead_list) {
        int            version = reg_dead_list & 0xffff;
        int            reg     = reg_dead_list >> 16;
        reg_version_t *regv    = &reg_version[version][reg];
        uop_t         *uop     = &ir->uops[regv->parent_uop];

        reg_dead_list = regv->next;
        regv->next    = 0;
        regv->flags  &= ~REG_FLAGS_ON_DEAD_LIST;

        if ((regv->flags & REG_FLAGS_DEAD) || ((uop->type & UOP_MASK) == UOP_INVALID))
            continue;

        /*Barrier uOPs and required registers should be preserved*/
        if (!(uop->type & (UOP_TYPE_BARRIER | UOP_TYPE_ORDER_BARRIER)) && !(regv->flags & REG_FLAGS_REQUIRED)) {
            uop->type = (uop->type & UOP_TYPE_JUMP_DEST) | UOP_INVALID;
            codegen_stats.uops_reg_dead_killed++;
            /*Adjust refcounts on source registers. If these drop to
              zero then those registers can be considered for removal*/
            if (uop->src_reg_a.reg != IREG_INVALID) {
                reg_version_t *src_regv = &reg_version[uop->src_reg_a.version][IREG_GET_REG(uop->src_reg_a.reg)];
                src_regv->refcount--;
                if (!src_regv->refcount && uop->src_reg_a.version > 0 && !(src_regv->flags & REG_FLAGS_REQUIRED))
                    add_to_dead_list(src_regv, IREG_GET_REG(uop->src_reg_a.reg), uop->src_reg_a.version);
            }
            if (uop->src_reg_b.reg != IREG_INVALID) {
                reg_version_t *src_regv = &reg_version[uop->src_reg_b.version][IREG_GET_REG(uop->src_reg_b.reg)];
                src_regv->refcount--;
                if (!src_regv->refcount && uop->src_reg_b.version > 0 && !(src_regv->flags & REG_FLAGS_REQUIRED))
                    add_to_dead_list(src_regv, IREG_GET_REG(uop->src_reg_b.reg), uop->src_reg_b.version);
            }
            if (uop->src_reg_c.reg != IREG_INVALID) {
                reg_version_t *src_regv = &reg_version[uop->src_reg_c.version][IREG_GET_REG(uop->src_reg_c.reg)];
                src_regv->refcount--;
                if (!src_regv->refcount && uop->src_reg_c.version > 0 && !(src_regv->flags & REG_FLAGS_REQUIRED))
                    add_to_dead_list(src_regv, IREG_GET_REG(uop->src_reg_c.reg), uop->src_reg_c.version);
            }
            regv->flags |= REG_FLAGS_DEAD;
        }
    }
}

#ifndef CODEGEN_BACKEND_X86_64_DEFS_H
#define CODEGEN_BACKEND_X86_64_DEFS_H

#include <assert.h>
#include <string.h>

/*RBP = cpu_state + 128
  R12 = ram + 2147483648 (if block->flags & CODEBLOCK_NO_IMMEDIATES)*/
#define REG_AX               0
#define REG_CX               1
#define REG_DX               2
#define REG_BX               3
#define REG_SP               4
#define REG_BP               5
#define REG_SI               6
#define REG_DI               7

#define REG_EAX              0
#define REG_ECX              1
#define REG_EDX              2
#define REG_EBX              3
#define REG_ESP              4
#define REG_EBP              5
#define REG_ESI              6
#define REG_EDI              7

#define REG_RAX              0
#define REG_RCX              1
#define REG_RDX              2
#define REG_RBX              3
#define REG_RSP              4
#define REG_RBP              5
#define REG_RSI              6
#define REG_RDI              7
#define REG_R8               8
#define REG_R9               9
#define REG_R10              10
#define REG_R11              11
#define REG_R12              12
#define REG_R13              13
#define REG_R14              14
#define REG_R15              15

#define REG_XMM0             0
#define REG_XMM1             1
#define REG_XMM2             2
#define REG_XMM3             3
#define REG_XMM4             4
#define REG_XMM5             5
#define REG_XMM6             6
#define REG_XMM7             7
#define REG_XMM8             8
#define REG_XMM9             9
#define REG_XMM10            10
#define REG_XMM11            11
#define REG_XMM12            12
#define REG_XMM13            13
#define REG_XMM14            14
#define REG_XMM15            15

#define REG_XMM_TEMP         REG_XMM0

#define CODEGEN_HOST_REGS    7
#define CODEGEN_HOST_FP_REGS 15

#define CODEGEN_BACKEND_PINS_CYCLES 1
#define REG_CYCLES                  REG_R14

extern void *codegen_mem_load_byte;
extern void *codegen_mem_load_word;
extern void *codegen_mem_load_long;
extern void *codegen_mem_load_quad;
extern void *codegen_mem_load_single;
extern void *codegen_mem_load_double;

extern void *codegen_mem_store_byte;
extern void *codegen_mem_store_word;
extern void *codegen_mem_store_long;
extern void *codegen_mem_store_quad;
extern void *codegen_mem_store_single;
extern void *codegen_mem_store_double;

extern void *codegen_de_rout;
extern void *codegen_gpf_rout;
extern void *codegen_exit_rout;
extern void *codegen_event_stub;
extern void *codegen_dispatch_stub;
extern int   host_has_sse41;

enum {
    COLD_FLUSH_GPR8 = 0,
    COLD_FLUSH_GPR16,
    COLD_FLUSH_GPR32,
    COLD_FLUSH_GPR64,
    COLD_FLUSH_XMM64,
    COLD_FLUSH_XMM64_ST
};

void codegen_mem_slowpath_reset(void);
void codegen_mem_emit_slowpaths(codeblock_t *block);
void codegen_mem_cold_flush_reset(void);
void codegen_mem_cold_flush_add(void *p, int kind, int host_reg, int st_idx);

static inline void
patch_disp32(uint32_t *disp_ptr, const void *target)
{
    intptr_t delta = (intptr_t) ((const uint8_t *) target - ((const uint8_t *) disp_ptr + 4));
    assert(delta >= INT32_MIN && delta <= INT32_MAX);
    uint32_t disp = (uint32_t) delta;
    memcpy(disp_ptr, &disp, sizeof(disp));
}

#endif /* CODEGEN_BACKEND_X86_64_DEFS_H */

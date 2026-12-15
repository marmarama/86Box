#if defined __amd64__ || defined _M_X64

#    include <stdint.h>
#    include <inttypes.h>
#    include <86box/86box.h>
#    include "cpu.h"
#    include <86box/mem.h>
#    include <86box/plat_unused.h>

#    include "codegen.h"
#    include "codegen_allocator.h"
#    include "codegen_backend.h"
#    include "codegen_backend_x86-64_defs.h"
#    include "codegen_backend_x86-64_ops.h"
#    include "codegen_backend_x86-64_ops_helpers.h"

#    define RM_OP_ADD 0x00
#    define RM_OP_OR  0x08
#    define RM_OP_AND 0x20
#    define RM_OP_SUB 0x28
#    define RM_OP_XOR 0x30
#    define RM_OP_CMP 0x38

#    define RM_OP_ROL 0x00
#    define RM_OP_ROR 0x08
#    define RM_OP_SHL 0x20
#    define RM_OP_SHR 0x28
#    define RM_OP_SAR 0x38

static inline int
need_rex8(int reg)
{
    return reg >= 4;
}

static inline void
check_disp32(intptr_t diff, const char *name)
{
    if (diff < INT32_MIN || diff > INT32_MAX)
        fatal("%s: displacement %" PRIiPTR " out of 32-bit range\n", name, diff);
}


static inline void
call(codeblock_t *block, uintptr_t func)
{
    intptr_t diff;

    codegen_alloc_bytes(block, 5);
    diff = (intptr_t) (func - (uintptr_t) &block_write_data[block_pos + 5]);

    if (diff >= -0x80000000LL && diff < 0x7fffffffLL) {
        codegen_addbyte(block, 0xE8); /*CALL*/
        codegen_addlong(block, (uint32_t) diff);
    } else {
        codegen_alloc_bytes(block, 13);
        codegen_addbyte2(block, 0x49, 0xbb); /*MOV R11, func*/
        codegen_addquad(block, func);
        codegen_addbyte3(block, 0x41, 0xff, 0xd3); /*CALL R11*/
    }
}

static inline void
jmp(codeblock_t *block, uintptr_t func)
{
    intptr_t diff;

    codegen_alloc_bytes(block, 5);
    diff = (intptr_t) (func - (uintptr_t) &block_write_data[block_pos + 5]);

    if (diff >= -0x80000000LL && diff < 0x7fffffffLL) {
        codegen_addbyte(block, 0xe9); /*JMP*/
        codegen_addlong(block, (uint32_t) diff);
    } else {
        codegen_alloc_bytes(block, 13);
        codegen_addbyte2(block, 0x49, 0xbb); /*MOV R11, func*/
        codegen_addquad(block, func);
        codegen_addbyte3(block, 0x41, 0xff, 0xe3); /*JMP R11*/
    }
}

void
host_x86_ADD8_REG_IMM(codeblock_t *block, int dst_reg, uint8_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x04, imm_data); /*ADD EAX, imm_data*/
    } else {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x80, 0xc0 | RM_OP_ADD | (dst_reg & 7), imm_data); /*ADD dst_reg, imm_data*/
    }
}
void
host_x86_ADD16_REG_IMM(codeblock_t *block, int dst_reg, uint16_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_ADD | (dst_reg & 7), imm_data & 0xff); /*ADD dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte2(block, 0x66, 0x05); /*ADD AX, imm_data*/
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_ADD | (dst_reg & 7)); /*ADD dst_reg, imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_ADD32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_ADD | (dst_reg & 7), imm_data & 0xff); /*ADD dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x05); /*ADD EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_ADD | (dst_reg & 7)); /*ADD dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
static inline void
emit_alu64_reg_imm(codeblock_t *block, uint8_t rm_op, int dst_reg, uint64_t imm_data, const char *name)
{
    int64_t signed_imm = (int64_t) imm_data;

    if (signed_imm >= -128 && signed_imm <= 127) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte4(block, rex_byte(1, 0, 0, dst_reg), 0x83, 0xc0 | rm_op | (dst_reg & 7), imm_data & 0xff);
    } else if (signed_imm == (int32_t) imm_data) {
        codegen_alloc_bytes(block, 7);
        codegen_addbyte3(block, rex_byte(1, 0, 0, dst_reg), 0x81, 0xc0 | rm_op | (dst_reg & 7));
        codegen_addlong(block, (uint32_t) imm_data);
    } else {
        fatal("%s !is_imm32 %016" PRIx64 "\n", name, imm_data);
    }
}
void
host_x86_ADD64_REG_IMM(codeblock_t *block, int dst_reg, uint64_t imm_data)
{
    emit_alu64_reg_imm(block, RM_OP_ADD, dst_reg, imm_data, "ADD64_REG_IMM"); /*ADD dst_reg, imm_data*/
}
void
host_x86_ADD8_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x00, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*ADD dst_reg, src_reg*/
}
void
host_x86_ADD16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x01, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*ADD dst_reg, src_reg*/
}
void
host_x86_ADD32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x01, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*ADD dst_reg, src_reg*/
}
void
host_x86_ADD64_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x01, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*ADD dst_reg, src_reg*/
}

void
host_x86_AND8_REG_IMM(codeblock_t *block, int dst_reg, uint8_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x24, imm_data); /*AND EAX, imm_data*/
    } else {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x80, 0xc0 | RM_OP_AND | (dst_reg & 7), imm_data); /*AND dst_reg, imm_data*/
    }
}
void
host_x86_AND16_REG_IMM(codeblock_t *block, int dst_reg, uint16_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_AND | (dst_reg & 7), imm_data & 0xff); /*AND dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte2(block, 0x66, 0x25); /*AND AX, imm_data*/
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_AND | (dst_reg & 7)); /*AND dst_reg, imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_AND32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_AND | (dst_reg & 7), imm_data & 0xff); /*AND dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x25); /*AND EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_AND | (dst_reg & 7)); /*AND dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
void
host_x86_AND8_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x20, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*AND dst_reg, src_reg*/
}
void
host_x86_AND16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x21, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*AND dst_reg, src_reg*/
}
void
host_x86_AND32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x21, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*AND dst_reg, src_reg*/
}

void
host_x86_CALL(codeblock_t *block, void *p)
{
    call(block, (uintptr_t) p);
}

void
host_x86_CMP16_REG_IMM(codeblock_t *block, int dst_reg, uint16_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_CMP | (dst_reg & 7), imm_data & 0xff); /*CMP dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte2(block, 0x66, 0x3d); /*CMP AX, imm_data*/
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_CMP | (dst_reg & 7)); /*CMP dst_reg, imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_CMP32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_CMP | (dst_reg & 7), imm_data & 0xff); /*CMP dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x3d); /*CMP EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_CMP | (dst_reg & 7)); /*CMP dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
uint32_t *
host_x86_CMP32_REG_IMM32(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x3d);
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_CMP | (dst_reg & 7));
        codegen_addlong(block, imm_data);
    }
    return (uint32_t *) &block_write_data[block_pos - 4];
}
void
host_x86_CMP64_REG_IMM(codeblock_t *block, int dst_reg, uint64_t imm_data)
{
    if ((int64_t) imm_data >= -128 && (int64_t) imm_data <= 127) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte4(block, rex_byte(1, 0, 0, dst_reg), 0x83, 0xc0 | RM_OP_CMP | (dst_reg & 7), imm_data & 0xff); /*CMP dst_reg, imm_data*/
    } else
        fatal("CMP64_REG_IMM not 8-bit imm\n");
}

void
host_x86_CMP32_BASE_OFFSET_IMM(codeblock_t *block, int base_reg, int offset, int32_t imm_data)
{
    if (offset >= -128 && offset <= 127) {
        if (imm_data >= -128 && imm_data <= 127) {
            codegen_alloc_bytes(block, 6);
            if (base_reg & 8)
                codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
            if ((base_reg & 7) == 4) {
                codegen_addbyte4(block, 0x83, 0x40 | RM_OP_CMP | (base_reg & 7), 0x24, offset);
                codegen_addbyte(block, imm_data & 0xff);
            } else {
                codegen_addbyte3(block, 0x83, 0x40 | RM_OP_CMP | (base_reg & 7), offset);
                codegen_addbyte(block, imm_data & 0xff);
            }
        } else {
            codegen_alloc_bytes(block, 9);
            if (base_reg & 8)
                codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
            if ((base_reg & 7) == 4) {
                codegen_addbyte4(block, 0x81, 0x40 | RM_OP_CMP | (base_reg & 7), 0x24, offset);
                codegen_addlong(block, imm_data);
            } else {
                codegen_addbyte3(block, 0x81, 0x40 | RM_OP_CMP | (base_reg & 7), offset);
                codegen_addlong(block, imm_data);
            }
        }
    } else {
        if (imm_data >= -128 && imm_data <= 127) {
            codegen_alloc_bytes(block, 9);
            if (base_reg & 8)
                codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
            if ((base_reg & 7) == 4) {
                codegen_addbyte3(block, 0x83, 0x80 | RM_OP_CMP | (base_reg & 7), 0x24);
            } else {
                codegen_addbyte2(block, 0x83, 0x80 | RM_OP_CMP | (base_reg & 7));
            }
            codegen_addlong(block, offset);
            codegen_addbyte(block, imm_data & 0xff);
        } else {
            codegen_alloc_bytes(block, 12);
            if (base_reg & 8)
                codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
            if ((base_reg & 7) == 4) {
                codegen_addbyte3(block, 0x81, 0x80 | RM_OP_CMP | (base_reg & 7), 0x24);
            } else {
                codegen_addbyte2(block, 0x81, 0x80 | RM_OP_CMP | (base_reg & 7));
            }
            codegen_addlong(block, offset);
            codegen_addlong(block, imm_data);
        }
    }
}

void
host_x86_CMP8_BASE_OFFSET_IMM(codeblock_t *block, int base_reg, int offset, uint8_t imm_data)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 6);
        if (base_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, 0x80, 0x40 | RM_OP_CMP | (base_reg & 7), 0x24, offset);
        } else {
            codegen_addbyte3(block, 0x80, 0x40 | RM_OP_CMP | (base_reg & 7), offset);
        }
        codegen_addbyte(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 9);
        if (base_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0x80, 0x80 | RM_OP_CMP | (base_reg & 7), 0x24);
        } else {
            codegen_addbyte2(block, 0x80, 0x80 | RM_OP_CMP | (base_reg & 7));
        }
        codegen_addlong(block, offset);
        codegen_addbyte(block, imm_data);
    }
}

void
host_x86_CMP8_REG_REG(codeblock_t *block, int src_reg_a, int src_reg_b)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(src_reg_a) || need_rex8(src_reg_b))
        codegen_addbyte(block, rex_byte(0, src_reg_b, 0, src_reg_a));
    codegen_addbyte2(block, 0x38, 0xc0 | (src_reg_a & 7) | ((src_reg_b & 7) << 3)); /*CMP src_reg_a, src_reg_b*/
}
void
host_x86_CMP16_REG_REG(codeblock_t *block, int src_reg_a, int src_reg_b)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((src_reg_a & 8) || (src_reg_b & 8))
        codegen_addbyte(block, rex_byte(0, src_reg_b, 0, src_reg_a));
    codegen_addbyte2(block, 0x39, 0xc0 | (src_reg_a & 7) | ((src_reg_b & 7) << 3)); /*CMP src_reg_a, src_reg_b*/
}
void
host_x86_CMP32_REG_REG(codeblock_t *block, int src_reg_a, int src_reg_b)
{
    codegen_alloc_bytes(block, 3);
    if ((src_reg_a & 8) || (src_reg_b & 8))
        codegen_addbyte(block, rex_byte(0, src_reg_b, 0, src_reg_a));
    codegen_addbyte2(block, 0x39, 0xc0 | (src_reg_a & 7) | ((src_reg_b & 7) << 3)); /*CMP src_reg_a, src_reg_b*/
}
void
host_x86_CMP64_REG_REG(codeblock_t *block, int src_reg_a, int src_reg_b)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, src_reg_b, 0, src_reg_a));
    codegen_addbyte2(block, 0x39, 0xc0 | (src_reg_a & 7) | ((src_reg_b & 7) << 3)); /*CMP src_reg_a, src_reg_b*/
}

void
host_x86_JMP(codeblock_t *block, void *p)
{
    jmp(block, (uintptr_t) p);
}

void
host_x86_JMP_REG(codeblock_t *block, int reg)
{
    codegen_alloc_bytes(block, (reg & 8) ? 3 : 2);
    if (reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, reg));
    codegen_addbyte2(block, 0xff, 0xe0 | (reg & 7));
}

void
host_x86_JNZ(codeblock_t *block, void *p)
{
    intptr_t diff;

    codegen_alloc_bytes(block, 6);
    diff = (intptr_t) p - (intptr_t) &block_write_data[block_pos + 6];
    check_disp32(diff, "host_x86_JNZ");
    codegen_addbyte2(block, 0x0f, 0x85); /*JNZ*/
    codegen_addlong(block, (uint32_t) diff);
}
void
host_x86_JZ(codeblock_t *block, void *p)
{
    intptr_t diff;

    codegen_alloc_bytes(block, 6);
    diff = (intptr_t) p - (intptr_t) &block_write_data[block_pos + 6];
    check_disp32(diff, "host_x86_JZ");
    codegen_addbyte2(block, 0x0f, 0x84); /*JZ*/
    codegen_addlong(block, (uint32_t) diff);
}

uint8_t *
host_x86_JLE_short(codeblock_t *block)
{
    codegen_alloc_bytes(block, 2);
    codegen_addbyte2(block, 0x7e, 0); /*JLE*/
    return &block_write_data[block_pos - 1];
}
uint8_t *
host_x86_JNZ_short(codeblock_t *block)
{
    codegen_alloc_bytes(block, 2);
    codegen_addbyte2(block, 0x75, 0); /*JNZ*/
    return &block_write_data[block_pos - 1];
}
uint8_t *
host_x86_JS_short(codeblock_t *block)
{
    codegen_alloc_bytes(block, 2);
    codegen_addbyte2(block, 0x78, 0); /*JS*/
    return &block_write_data[block_pos - 1];
}
uint8_t *
host_x86_JZ_short(codeblock_t *block)
{
    codegen_alloc_bytes(block, 2);
    codegen_addbyte2(block, 0x74, 0); /*JZ*/
    return &block_write_data[block_pos - 1];
}
uint8_t *
host_x86_JMP_short(codeblock_t *block)
{
    codegen_alloc_bytes(block, 2);
    codegen_addbyte2(block, 0xeb, 0); /*JMP short*/
    return &block_write_data[block_pos - 1];
}

uint32_t *
host_x86_JNB_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x83); /*JNB*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JNBE_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x87); /*JNBE*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JNL_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x8d); /*JNL*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JNLE_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x8f); /*JNLE*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JNO_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x81); /*JNO*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JNS_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x89); /*JNS*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JNZ_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x85); /*JNZ*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JB_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x82); /*JB*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JBE_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x86); /*JBE*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JL_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x8c); /*JL*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JLE_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x8e); /*JLE*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JO_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x80); /*JO*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JS_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x88); /*JS*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JZ_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte2(block, 0x0f, 0x84); /*JZ*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}
uint32_t *
host_x86_JMP_long(codeblock_t *block)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0xe9); /*JMP rel32*/
    codegen_addlong(block, 0);
    return (uint32_t *) &block_write_data[block_pos - 4];
}

void
host_x86_LAHF(codeblock_t *block)
{
    codegen_alloc_bytes(block, 1);
    codegen_addbyte(block, 0x9f); /*LAHF*/
}

static inline void
emit_base_offset_op(codeblock_t *block, int rex_w, uint8_t op, int reg, int base_reg, int32_t offset)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        if (rex_w || (reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(rex_w, reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, op, 0x40 | (base_reg & 7) | ((reg & 7) << 3), 0x24, offset);
        } else {
            codegen_addbyte3(block, op, 0x40 | (base_reg & 7) | ((reg & 7) << 3), offset);
        }
    } else {
        codegen_alloc_bytes(block, 9);
        if (rex_w || (reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(rex_w, reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, op, 0x80 | (base_reg & 7) | ((reg & 7) << 3), 0x24);
        } else {
            codegen_addbyte2(block, op, 0x80 | (base_reg & 7) | ((reg & 7) << 3));
        }
        codegen_addlong(block, (uint32_t) offset);
    }
}

void
host_x86_LEA_REG_IMM(codeblock_t *block, int dst_reg, int src_reg, uint32_t offset)
{
    if (offset)
        emit_base_offset_op(block, 0, 0x8d, dst_reg, src_reg, (int32_t) offset);
    else
        host_x86_MOV32_REG_REG(block, dst_reg, src_reg);
}
void
host_x86_LEA64_REG_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int32_t offset)
{
    emit_base_offset_op(block, 1, 0x8d, dst_reg, base_reg, offset);
}
void
host_x86_LEA_REG_REG(codeblock_t *block, int dst_reg, int src_reg_a, int src_reg_b)
{
    codegen_alloc_bytes(block, 5);
    if ((dst_reg & 8) || (src_reg_a & 8) || (src_reg_b & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, src_reg_b, src_reg_a));
    if ((src_reg_a & 7) == 5) {
        codegen_addbyte4(block, 0x8d, 0x44 | ((dst_reg & 7) << 3),
                         ((src_reg_b & 7) << 3) | (src_reg_a & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x8d, 0x04 | ((dst_reg & 7) << 3),
                         ((src_reg_b & 7) << 3) | (src_reg_a & 7));
    }
}
void
host_x86_LEA_REG_REG_SHIFT(codeblock_t *block, int dst_reg, int src_reg_a, int src_reg_b, int shift)
{
    codegen_alloc_bytes(block, 5);
    if ((dst_reg & 8) || (src_reg_a & 8) || (src_reg_b & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, src_reg_b, src_reg_a));
    if ((src_reg_a & 7) == 5) {
        codegen_addbyte4(block, 0x8d, 0x44 | ((dst_reg & 7) << 3),
                         (shift << 6) | ((src_reg_b & 7) << 3) | (src_reg_a & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x8d, 0x04 | ((dst_reg & 7) << 3),
                         (shift << 6) | ((src_reg_b & 7) << 3) | (src_reg_a & 7));
    }
}
void
host_x86_LEA_REG_REG_SHIFT_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int index_reg, int shift, int32_t offset)
{
    uint8_t sib;

#ifndef RELEASE_BUILD
    if ((index_reg & 7) == 4)
        fatal("host_x86_LEA_REG_REG_SHIFT_OFFSET: invalid SIB index %d\n", index_reg);
#endif
    sib = (uint8_t) (((shift & 3) << 6) | ((index_reg & 7) << 3));
    if (base_reg == -1) {
        codegen_alloc_bytes(block, 8);
        if ((dst_reg & 8) || (index_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, 0));
        codegen_addbyte3(block, 0x8d, 0x04 | ((dst_reg & 7) << 3), sib | 5);
        codegen_addlong(block, (uint32_t) offset);
        return;
    }
    sib |= (uint8_t) (base_reg & 7);
    if (offset == 0 && (base_reg & 7) != 5) {
        codegen_alloc_bytes(block, 4);
        if ((dst_reg & 8) || (index_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
        codegen_addbyte3(block, 0x8d, 0x04 | ((dst_reg & 7) << 3), sib);
    } else if (is_imm8(offset)) {
        codegen_alloc_bytes(block, 5);
        if ((dst_reg & 8) || (index_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
        codegen_addbyte4(block, 0x8d, 0x44 | ((dst_reg & 7) << 3), sib, (uint8_t) offset);
    } else {
        codegen_alloc_bytes(block, 8);
        if ((dst_reg & 8) || (index_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
        codegen_addbyte3(block, 0x8d, 0x84 | ((dst_reg & 7) << 3), sib);
        codegen_addlong(block, (uint32_t) offset);
    }
}

void
host_x86_MOV8_ABS_IMM(codeblock_t *block, void *p, uint32_t imm_data)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte3(block, 0xc6, 0x45, (uint8_t) offset); /*MOVB offset[RBP], imm_data*/
        codegen_addbyte(block, imm_data);
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        codegen_addbyte2(block, 0xc6, 0x85); /*MOVB offset[RBP], imm_data*/
        codegen_addlong(block, (uint32_t) offset);
        codegen_addbyte(block, imm_data);
    } else {
        host_x86_MOV64_REG_IMM(block, REG_RSI, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 3);
        codegen_addbyte3(block, 0xc6, 0x06, imm_data); /*MOVB [RSI], imm_data*/
    }
}
void
host_x86_MOV16_ABS_IMM(codeblock_t *block, void *p, uint16_t imm_data)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte4(block, 0x66, 0xc7, 0x45, (uint8_t) offset); /*MOV offset[RBP], imm_data*/
        codegen_addword(block, imm_data);
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 9);
        codegen_addbyte3(block, 0x66, 0xc7, 0x85); /*MOV offset[RBP], imm_data*/
        codegen_addlong(block, (uint32_t) offset);
        codegen_addword(block, imm_data);
    } else {
        host_x86_MOV64_REG_IMM(block, REG_RSI, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 5);
        codegen_addbyte3(block, 0x66, 0xc7, 0x06); /*MOVW [RSI], imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_MOV32_ABS_IMM(codeblock_t *block, void *p, uint32_t imm_data)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 7);
        codegen_addbyte3(block, 0xc7, 0x45, (uint8_t) offset); /*MOV offset[RBP], imm_data*/
        codegen_addlong(block, imm_data);
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 10);
        codegen_addbyte2(block, 0xc7, 0x85); /*MOV offset[RBP], imm_data*/
        codegen_addlong(block, (uint32_t) offset);
        codegen_addlong(block, imm_data);
    } else {
        host_x86_MOV64_REG_IMM(block, REG_RSI, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 6);
        codegen_addbyte2(block, 0xc7, 0x06); /*MOVL [RSI], imm_data*/
        codegen_addlong(block, imm_data);
    }
}

void
host_x86_MOV8_ABS_REG(codeblock_t *block, void *p, int src_reg)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(src_reg))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, 0));
        codegen_addbyte3(block, 0x88, 0x45 | ((src_reg & 7) << 3), (uint8_t) offset); /*MOVB offset[RBP], src_reg*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        if (need_rex8(src_reg))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, 0));
        codegen_addbyte2(block, 0x88, 0x85 | ((src_reg & 7) << 3)); /*MOVB offset[RBP], src_reg*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        int scratch = (src_reg == REG_RSI) ? REG_RDI : REG_RSI;
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 3);
        if (need_rex8(src_reg) || (scratch & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, scratch));
        codegen_addbyte2(block, 0x88, (scratch & 7) | ((src_reg & 7) << 3)); /*MOVB [scratch], src_reg*/
    }
}
void
host_x86_MOV16_ABS_REG(codeblock_t *block, void *p, int src_reg)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (src_reg & 8)
            codegen_addbyte(block, rex_byte(0, src_reg, 0, 0));
        codegen_addbyte3(block, 0x89, 0x45 | ((src_reg & 7) << 3), (uint8_t) offset); /*MOV offset[RBP], src_reg*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 8);
        codegen_addbyte(block, 0x66);
        if (src_reg & 8)
            codegen_addbyte(block, rex_byte(0, src_reg, 0, 0));
        codegen_addbyte2(block, 0x89, 0x85 | ((src_reg & 7) << 3)); /*MOV offset[RBP], src_reg*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        int scratch = (src_reg == REG_RSI) ? REG_RDI : REG_RSI;
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 4);
        codegen_addbyte(block, 0x66);
        if ((src_reg & 8) || (scratch & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, scratch));
        codegen_addbyte2(block, 0x89, (scratch & 7) | ((src_reg & 7) << 3)); /*MOVW [scratch], src_reg*/
    }
}
void
host_x86_MOV32_ABS_REG(codeblock_t *block, void *p, int src_reg)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        if (src_reg & 8)
            codegen_addbyte(block, rex_byte(0, src_reg, 0, 0));
        codegen_addbyte3(block, 0x89, 0x45 | ((src_reg & 7) << 3), (uint8_t) offset); /*MOV offset[RBP], src_reg*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        if (src_reg & 8)
            codegen_addbyte(block, rex_byte(0, src_reg, 0, 0));
        codegen_addbyte2(block, 0x89, 0x85 | ((src_reg & 7) << 3)); /*MOV offset[RBP], src_reg*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        int scratch = (src_reg == REG_RSI) ? REG_RDI : REG_RSI;
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 3);
        if ((src_reg & 8) || (scratch & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, scratch));
        codegen_addbyte2(block, 0x89, (scratch & 7) | ((src_reg & 7) << 3)); /*MOVL [scratch], src_reg*/
    }
}
void
host_x86_MOV64_ABS_REG(codeblock_t *block, void *p, int src_reg)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte4(block, rex_byte(1, src_reg, 0, 0), 0x89, 0x45 | ((src_reg & 7) << 3), (uint8_t) offset); /*MOV offset[RBP], src_reg*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        codegen_addbyte3(block, rex_byte(1, src_reg, 0, 0), 0x89, 0x85 | ((src_reg & 7) << 3)); /*MOV offset[RBP], src_reg*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        int scratch = (src_reg == REG_RSI) ? REG_RDI : REG_RSI;
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 3);
        codegen_addbyte3(block, rex_byte(1, src_reg, 0, scratch), 0x89, (scratch & 7) | ((src_reg & 7) << 3)); /*MOVQ [scratch], src_reg*/
    }
}

void
host_x86_MOV8_ABS_REG_REG_SHIFT_REG(codeblock_t *block, uint32_t addr, int base_reg, int index_reg, int shift, int src_reg)
{
    if (addr < 0x80 || addr >= 0xffffff80) {
        codegen_alloc_bytes(block, 5);
        if (need_rex8(src_reg) || (base_reg & 8) || (index_reg & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, index_reg, base_reg));
        codegen_addbyte4(block, 0x88, 0x44 | ((src_reg & 7) << 3), (base_reg & 7) | ((index_reg & 7) << 3) | (shift << 6), addr & 0xff); /*MOV addr[base_reg + idx_reg << shift], src_reg*/
    } else {
        codegen_alloc_bytes(block, 8);
        if (need_rex8(src_reg) || (base_reg & 8) || (index_reg & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, index_reg, base_reg));
        codegen_addbyte3(block, 0x88, 0x84 | ((src_reg & 7) << 3), (base_reg & 7) | ((index_reg & 7) << 3) | (shift << 6)); /*MOV addr[base_reg + idx_reg << shift], src_reg*/
        codegen_addlong(block, addr);
    }
}

void
host_x86_MOV8_BASE_INDEX_REG(codeblock_t *block, int base_reg, int index_reg, int src_reg)
{
    codegen_alloc_bytes(block, 5);
    if (need_rex8(src_reg) || (base_reg & 8) || (index_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x88, 0x44 | ((src_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x88, 0x04 | ((src_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7));
    }
}
void
host_x86_MOV16_BASE_INDEX_REG(codeblock_t *block, int base_reg, int index_reg, int src_reg)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte(block, 0x66);
    if ((src_reg & 8) || (base_reg & 8) || (index_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x89, 0x44 | ((src_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x89, 0x04 | ((src_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7));
    }
}
void
host_x86_MOV32_BASE_INDEX_REG(codeblock_t *block, int base_reg, int index_reg, int src_reg)
{
    codegen_alloc_bytes(block, 5);
    if ((src_reg & 8) || (base_reg & 8) || (index_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x89, 0x44 | ((src_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x89, 0x04 | ((src_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7));
    }
}

void
host_x86_MOV8_REG_ABS(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte3(block, 0x8a, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOV dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte2(block, 0x8a, 0x85 | ((dst_reg & 7) << 3)); /*MOV dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
#    ifdef _WIN64
        int scratch = (dst_reg == REG_RSI) ? REG_RDI : REG_RSI;
#    else
        int scratch = (dst_reg == REG_RCX) ? REG_RSI : REG_RCX;
#    endif
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 3);
        if (need_rex8(dst_reg) || (scratch & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, scratch));
        codegen_addbyte2(block, 0x8a, (scratch & 7) | ((dst_reg & 7) << 3)); /*MOVB dst_reg, [scratch]*/
    }
}
void
host_x86_MOV16_REG_ABS(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte3(block, 0x8b, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOV dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 8);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte2(block, 0x8b, 0x85 | ((dst_reg & 7) << 3)); /*MOV dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
#    ifdef _WIN64
        int scratch = (dst_reg == REG_RSI) ? REG_RDI : REG_RSI;
#    else
        int scratch = (dst_reg == REG_RCX) ? REG_RSI : REG_RCX;
#    endif
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 4);
        codegen_addbyte(block, 0x66);
        if ((dst_reg & 8) || (scratch & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, scratch));
        codegen_addbyte2(block, 0x8b, (scratch & 7) | ((dst_reg & 7) << 3)); /*MOVW dst_reg, [scratch]*/
    }
}
void
host_x86_MOV32_REG_ABS(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte3(block, 0x8b, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOV dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte2(block, 0x8b, 0x85 | ((dst_reg & 7) << 3)); /*MOV dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
        emit_base_offset_op(block, 0, 0x8b, dst_reg, dst_reg, 0);
    }
}
void
host_x86_MOV64_REG_ABS(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte4(block, rex_byte(1, dst_reg, 0, 0), 0x8b, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOV dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 7);
        codegen_addbyte3(block, rex_byte(1, dst_reg, 0, 0), 0x8b, 0x85 | ((dst_reg & 7) << 3)); /*MOV dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
        emit_base_offset_op(block, 1, 0x8b, dst_reg, dst_reg, 0);
    }
}

void
host_x86_MOV8_REG_ABS_REG_REG_SHIFT(codeblock_t *block, int dst_reg, uint32_t addr, int base_reg, int index_reg, int shift)
{
    if (addr < 0x80 || addr >= 0xffffff80) {
        codegen_alloc_bytes(block, 5);
        if (need_rex8(dst_reg) || (base_reg & 8) || (index_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
        codegen_addbyte4(block, 0x8a, 0x44 | ((dst_reg & 7) << 3), (base_reg & 7) | ((index_reg & 7) << 3) | (shift << 6), addr & 0xff); /*MOV addr[base_reg + idx_reg << shift], dst_reg*/
    } else {
        codegen_alloc_bytes(block, 8);
        if (need_rex8(dst_reg) || (base_reg & 8) || (index_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
        codegen_addbyte3(block, 0x8a, 0x84 | ((dst_reg & 7) << 3), (base_reg & 7) | ((index_reg & 7) << 3) | (shift << 6)); /*MOV addr[base_reg + idx_reg << shift], dst_reg*/
        codegen_addlong(block, addr);
    }
}

void
host_x86_MOV32_REG_BASE_INDEX(codeblock_t *block, int dst_reg, int base_reg, int index_reg)
{
    codegen_alloc_bytes(block, 5);
    if ((dst_reg & 8) || (base_reg & 8) || (index_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x8b, 0x44 | ((dst_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x8b, 0x04 | ((dst_reg & 7) << 3),
                         ((index_reg & 7) << 3) | (base_reg & 7));
    }
}

void
host_x86_MOV64_REG_BASE_INDEX_SHIFT(codeblock_t *block, int dst_reg, int base_reg, int index_reg, int scale)
{
    codegen_alloc_bytes(block, 6);
    codegen_addbyte(block, rex_byte(1, dst_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x8b, 0x44 | ((dst_reg & 7) << 3),
                         (scale << 6) | ((index_reg & 7) << 3) | (base_reg & 7), 0x00);
    } else {
        codegen_addbyte3(block, 0x8b, 0x04 | ((dst_reg & 7) << 3),
                         (scale << 6) | ((index_reg & 7) << 3) | (base_reg & 7));
    }
}

void
host_x86_MOV64_REG_BASE_INDEX_SHIFT_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int index_reg, int scale, int32_t offset)
{
    codegen_alloc_bytes(block, 8);
    codegen_addbyte(block, rex_byte(1, dst_reg, index_reg, base_reg));
    codegen_addbyte3(block, 0x8b, 0x84 | ((dst_reg & 7) << 3),
                     (scale << 6) | ((index_reg & 7) << 3) | (base_reg & 7));
    codegen_addlong(block, offset);
}

void
host_x86_MOV16_REG_BASE_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if ((dst_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, 0x8b, 0x40 | (base_reg & 7) | ((dst_reg & 7) << 3), 0x24, offset);
        } else {
            codegen_addbyte3(block, 0x8b, 0x40 | (base_reg & 7) | ((dst_reg & 7) << 3), offset);
        }
    } else {
        codegen_alloc_bytes(block, 10);
        codegen_addbyte(block, 0x66);
        if ((dst_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0x8b, 0x80 | (base_reg & 7) | ((dst_reg & 7) << 3), 0x24);
        } else {
            codegen_addbyte2(block, 0x8b, 0x80 | (base_reg & 7) | ((dst_reg & 7) << 3));
        }
        codegen_addlong(block, offset);
    }
}
void
host_x86_MOV32_REG_BASE_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    emit_base_offset_op(block, 0, 0x8b, dst_reg, base_reg, offset);
}
void
host_x86_MOV64_REG_BASE_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    emit_base_offset_op(block, 1, 0x8b, dst_reg, base_reg, offset);
}
static inline void
emit_movzx_reg_base_offset(codeblock_t *block, uint8_t op2, int dst_reg, int base_reg, int offset)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 6);
        if ((dst_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, base_reg));
        codegen_addbyte2(block, 0x0f, op2);
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0x40 | (base_reg & 7) | ((dst_reg & 7) << 3), 0x24, offset);
        } else {
            codegen_addbyte2(block, 0x40 | (base_reg & 7) | ((dst_reg & 7) << 3), offset);
        }
    } else {
        codegen_alloc_bytes(block, 10);
        if ((dst_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, base_reg));
        codegen_addbyte2(block, 0x0f, op2);
        if ((base_reg & 7) == 4) {
            codegen_addbyte2(block, 0x80 | (base_reg & 7) | ((dst_reg & 7) << 3), 0x24);
        } else {
            codegen_addbyte(block, 0x80 | (base_reg & 7) | ((dst_reg & 7) << 3));
        }
        codegen_addlong(block, (uint32_t) offset);
    }
}
void
host_x86_MOVZX_REG_BASE_OFFSET_32_8(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    emit_movzx_reg_base_offset(block, 0xb6, dst_reg, base_reg, offset);
}
void
host_x86_MOVZX_REG_BASE_OFFSET_32_16(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    emit_movzx_reg_base_offset(block, 0xb7, dst_reg, base_reg, offset);
}
void
host_x86_OR32_REG_BASE_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    emit_base_offset_op(block, 0, 0x0b, dst_reg, base_reg, offset);
}
void
host_x86_ADD32_REG_BASE_OFFSET(codeblock_t *block, int dst_reg, int base_reg, int offset)
{
    emit_base_offset_op(block, 0, 0x03, dst_reg, base_reg, offset);
}
void
host_x86_CMP32_BASE_OFFSET_REG(codeblock_t *block, int base_reg, int offset, int src_reg)
{
    emit_base_offset_op(block, 0, 0x39, src_reg, base_reg, offset);
}
void
host_x86_TEST16_BASE_OFFSET_REG(codeblock_t *block, int base_reg, int offset, int src_reg)
{
    codegen_alloc_bytes(block, 10);
    codegen_addbyte(block, 0x66);
    emit_base_offset_op(block, 0, 0x85, src_reg, base_reg, offset);
}
void
host_x86_TEST8_BASE_OFFSET_REG(codeblock_t *block, int base_reg, int offset, int src_reg)
{
    if (src_reg >= 4 && !(src_reg & 8) && !(base_reg & 8)) {
        codegen_alloc_bytes(block, 9);
        codegen_addbyte(block, 0x40); /* Force low byte SPL..DIL */
        if (offset >= -128 && offset <= 127) {
            if ((base_reg & 7) == 4)
                codegen_addbyte4(block, 0x84, 0x40 | (base_reg & 7) | ((src_reg & 7) << 3), 0x24, offset);
            else
                codegen_addbyte3(block, 0x84, 0x40 | (base_reg & 7) | ((src_reg & 7) << 3), offset);
        } else {
            if ((base_reg & 7) == 4)
                codegen_addbyte3(block, 0x84, 0x80 | (base_reg & 7) | ((src_reg & 7) << 3), 0x24);
            else
                codegen_addbyte2(block, 0x84, 0x80 | (base_reg & 7) | ((src_reg & 7) << 3));
            codegen_addlong(block, (uint32_t) offset);
        }
        return;
    }
    emit_base_offset_op(block, 0, 0x84, src_reg, base_reg, offset);
}
void
host_x86_TEST64_BASE_OFFSET_REG(codeblock_t *block, int base_reg, int offset, int src_reg)
{
    emit_base_offset_op(block, 1, 0x85, src_reg, base_reg, offset);
}

void
host_x86_MOV32_BASE_OFFSET_REG(codeblock_t *block, int base_reg, int offset, int src_reg)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        if ((src_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, 0x89, 0x40 | (base_reg & 7) | ((src_reg & 7) << 3), 0x24, offset);
        } else {
            codegen_addbyte3(block, 0x89, 0x40 | (base_reg & 7) | ((src_reg & 7) << 3), offset);
        }
    } else {
        codegen_alloc_bytes(block, 9);
        if ((src_reg & 8) || (base_reg & 8))
            codegen_addbyte(block, rex_byte(0, src_reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0x89, 0x80 | (base_reg & 7) | ((src_reg & 7) << 3), 0x24);
        } else {
            codegen_addbyte2(block, 0x89, 0x80 | (base_reg & 7) | ((src_reg & 7) << 3));
        }
        codegen_addlong(block, offset);
    }
}
void
host_x86_MOV64_BASE_OFFSET_REG(codeblock_t *block, int base_reg, int offset, int src_reg)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, rex_byte(1, src_reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, 0x89, 0x40 | (base_reg & 7) | ((src_reg & 7) << 3), 0x24, offset);
        } else {
            codegen_addbyte3(block, 0x89, 0x40 | (base_reg & 7) | ((src_reg & 7) << 3), offset);
        }
    } else {
        codegen_alloc_bytes(block, 9);
        codegen_addbyte(block, rex_byte(1, src_reg, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0x89, 0x80 | (base_reg & 7) | ((src_reg & 7) << 3), 0x24);
        } else {
            codegen_addbyte2(block, 0x89, 0x80 | (base_reg & 7) | ((src_reg & 7) << 3));
        }
        codegen_addlong(block, offset);
    }
}

void
host_x86_MOV32_BASE_OFFSET_IMM(codeblock_t *block, int base_reg, int offset, uint32_t imm_data)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 9);
        if (base_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, 0xc7, 0x40 | (base_reg & 7), 0x24, offset);
            codegen_addlong(block, imm_data);
        } else {
            codegen_addbyte3(block, 0xc7, 0x40 | (base_reg & 7), offset);
            codegen_addlong(block, imm_data);
        }
    } else {
        codegen_alloc_bytes(block, 12);
        if (base_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0xc7, 0x80 | (base_reg & 7), 0x24);
            codegen_addlong(block, offset);
            codegen_addlong(block, imm_data);
        } else {
            codegen_addbyte2(block, 0xc7, 0x80 | (base_reg & 7));
            codegen_addlong(block, offset);
            codegen_addlong(block, imm_data);
        }
    }
}

void
host_x86_MOV8_REG_IMM(codeblock_t *block, int reg, uint16_t imm_data)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, reg));
    codegen_addbyte2(block, 0xb0 | (reg & 7), imm_data); /*MOV reg, imm_data*/
}
void
host_x86_MOV16_REG_IMM(codeblock_t *block, int reg, uint16_t imm_data)
{
    codegen_alloc_bytes(block, 7);
    codegen_addbyte(block, 0x66);
    if (reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, reg));
    codegen_addbyte(block, 0xb8 | (reg & 7)); /*MOV reg, imm_data*/
    codegen_addword(block, imm_data);
}
void
host_x86_MOV32_REG_IMM(codeblock_t *block, int reg, uint32_t imm_data)
{
    codegen_alloc_bytes(block, 6);
    if (reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, reg));
    codegen_addbyte(block, 0xb8 | (reg & 7)); /*MOV reg, imm_data*/
    codegen_addlong(block, imm_data);
}

void
host_x86_MOV64_REG_IMM(codeblock_t *block, int reg, uint64_t imm_data)
{
    if (reg & 8) {
        codegen_alloc_bytes(block, 10);
        codegen_addbyte2(block, 0x49, 0xb8 | (reg & 7)); /*MOVQ reg, imm_data*/
        codegen_addquad(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 10);
        codegen_addbyte2(block, 0x48, 0xb8 | (reg & 7)); /*MOVQ reg, imm_data*/
        codegen_addquad(block, imm_data);
    }
}

void
host_x86_MOV8_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x88, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3));
}
void
host_x86_MOV16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x89, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3));
}
void
host_x86_MOV32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x89, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3));
}
void
host_x86_MOV64_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x89, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3));
}

void
host_x86_MOV32_STACK_IMM(codeblock_t *block, int32_t offset, uint32_t imm_data)
{
    if (!offset) {
        codegen_alloc_bytes(block, 7);
        codegen_addbyte3(block, 0xc7, 0x04, 0x24); /*MOV [ESP], imm_data*/
        codegen_addlong(block, imm_data);
    } else if (offset >= -0x80 && offset < 0x80) {
        codegen_alloc_bytes(block, 8);
        codegen_addbyte4(block, 0xc7, 0x44, 0x24, offset & 0xff); /*MOV offset[ESP], imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 11);
        codegen_addbyte3(block, 0xc7, 0x84, 0x24); /*MOV offset[ESP], imm_data*/
        codegen_addlong(block, offset);
        codegen_addlong(block, imm_data);
    }
}

void
host_x86_MOVSX_REG_16_8(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xbe, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVSX dst_reg, src_reg*/
}
void
host_x86_MOVSX_REG_32_8(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    if ((dst_reg & 8) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xbe, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVSX dst_reg, src_reg*/
}
void
host_x86_MOVSX_REG_32_16(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xbf, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVSX dst_reg, src_reg*/
}
void
host_x86_MOVSX_REG_64_16(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, rex_byte(1, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xbf, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVSX r64, r16*/
}
void
host_x86_MOVSXD_REG64_REG32(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, dst_reg, 0, src_reg));
    codegen_addbyte2(block, 0x63, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVSXD dst_reg, src_reg*/
}

void
host_x86_MOVZX_BASE_INDEX_32_8(codeblock_t *block, int dst_reg, int base_reg, int index_reg)
{
    codegen_alloc_bytes(block, 6);
    if ((dst_reg & 8) || (base_reg & 8) || (index_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x0f, 0xb6, 0x44 | ((dst_reg & 7) << 3), ((index_reg & 7) << 3) | (base_reg & 7));
        codegen_addbyte(block, 0x00);
    } else {
        codegen_addbyte4(block, 0x0f, 0xb6, 0x04 | ((dst_reg & 7) << 3), ((index_reg & 7) << 3) | (base_reg & 7));
    }
}
void
host_x86_MOVZX_BASE_INDEX_32_16(codeblock_t *block, int dst_reg, int base_reg, int index_reg)
{
    codegen_alloc_bytes(block, 6);
    if ((dst_reg & 8) || (base_reg & 8) || (index_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, index_reg, base_reg));
    if ((base_reg & 7) == 5) {
        codegen_addbyte4(block, 0x0f, 0xb7, 0x44 | ((dst_reg & 7) << 3), ((index_reg & 7) << 3) | (base_reg & 7));
        codegen_addbyte(block, 0x00);
    } else {
        codegen_addbyte4(block, 0x0f, 0xb7, 0x04 | ((dst_reg & 7) << 3), ((index_reg & 7) << 3) | (base_reg & 7));
    }
}

void
host_x86_MOVZX_REG_16_8(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xb6, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVZX dst_reg, src_reg*/
}
void
host_x86_MOVZX_REG_32_8(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    if ((dst_reg & 8) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xb6, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVZX dst_reg, src_reg*/
}
void
host_x86_MOVZX_REG_32_16(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xb7, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*MOVZX dst_reg, src_reg*/
}

void
host_x86_MOVZX_REG_ABS_16_8(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte4(block, 0x0f, 0xb6, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOVZX dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 9);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte3(block, 0x0f, 0xb6, 0x85 | ((dst_reg & 7) << 3)); /*MOVZX dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
#    ifdef _WIN64
        int scratch = (dst_reg == REG_RSI) ? REG_RDI : REG_RSI;
#    else
        int scratch = (dst_reg == REG_RCX) ? REG_RSI : REG_RCX;
#    endif
        host_x86_MOV64_REG_IMM(block, scratch, (uint64_t) (uintptr_t) p);
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if ((dst_reg & 8) || (scratch & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, scratch));
        codegen_addbyte3(block, 0x0f, 0xb6, (scratch & 7) | ((dst_reg & 7) << 3)); /*MOVZX dst_reg, [scratch]*/
    }
}
void
host_x86_MOVZX_REG_ABS_32_8(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte4(block, 0x0f, 0xb6, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOVZX dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 8);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte3(block, 0x0f, 0xb6, 0x85 | ((dst_reg & 7) << 3)); /*MOVZX dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
        emit_movzx_reg_base_offset(block, 0xb6, dst_reg, dst_reg, 0);
    }
}
void
host_x86_MOVZX_REG_ABS_32_16(codeblock_t *block, int dst_reg, void *p)
{
    int64_t offset = (int64_t) ((uintptr_t) p - (((uintptr_t) &cpu_state) + 128));

    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 5);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte4(block, 0x0f, 0xb7, 0x45 | ((dst_reg & 7) << 3), (uint8_t) offset); /*MOVZX dst_reg, offset[RBP]*/
    } else if (offset >= INT32_MIN && offset <= INT32_MAX) {
        codegen_alloc_bytes(block, 8);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, 0));
        codegen_addbyte3(block, 0x0f, 0xb7, 0x85 | ((dst_reg & 7) << 3)); /*MOVZX dst_reg, offset[RBP]*/
        codegen_addlong(block, (uint32_t) offset);
    } else {
        host_x86_MOV64_REG_IMM(block, dst_reg, (uint64_t) (uintptr_t) p);
        emit_movzx_reg_base_offset(block, 0xb7, dst_reg, dst_reg, 0);
    }
}

void
host_x86_NOP(codeblock_t *block)
{
    codegen_alloc_bytes(block, 1);
    codegen_addbyte(block, 0x90); /*NOP*/
}

void
host_x86_OR8_REG_IMM(codeblock_t *block, int dst_reg, uint8_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x0c, imm_data); /*OR EAX, imm_data*/
    } else {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x80, 0xc0 | RM_OP_OR | (dst_reg & 7), imm_data); /*OR dst_reg, imm_data*/
    }
}
void
host_x86_OR16_REG_IMM(codeblock_t *block, int dst_reg, uint16_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_OR | (dst_reg & 7), imm_data & 0xff); /*OR dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte2(block, 0x66, 0x0d); /*OR AX, imm_data*/
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_OR | (dst_reg & 7)); /*OR dst_reg, imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_OR32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_OR | (dst_reg & 7), imm_data & 0xff); /*OR dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x0d); /*OR EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_OR | (dst_reg & 7)); /*OR dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
void
host_x86_OR8_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x08, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*OR dst_reg, src_reg*/
}
void
host_x86_OR16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x09, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*OR dst_reg, src_reg*/
}
void
host_x86_OR32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x09, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*OR dst_reg, src_reg*/
}
void
host_x86_OR64_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x09, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*OR dst_reg, src_reg*/
}

void
host_x86_POP(codeblock_t *block, int dst_reg)
{
    if (dst_reg & 8) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x41, 0x58 | (dst_reg & 7)); /*POP reg*/
    } else {
        codegen_alloc_bytes(block, 1);
        codegen_addbyte(block, 0x58 | dst_reg); /*POP reg*/
    }
}

void
host_x86_PUSH(codeblock_t *block, int src_reg)
{
    if (src_reg & 8) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x41, 0x50 | (src_reg & 7)); /*PUSH reg*/
    } else {
        codegen_alloc_bytes(block, 1);
        codegen_addbyte(block, 0x50 | src_reg); /*PUSH reg*/
    }
}

void
host_x86_RET(codeblock_t *block)
{
    codegen_alloc_bytes(block, 1);
    codegen_addbyte(block, 0xc3); /*RET*/
}

void
host_x86_ROL8_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd2, 0xc0 | RM_OP_ROL | (dst_reg & 7)); /*ROL dst_reg, CL*/
}
void
host_x86_ROL16_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_ROL | (dst_reg & 7)); /*ROL dst_reg, CL*/
}
void
host_x86_ROL32_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_ROL | (dst_reg & 7)); /*ROL dst_reg, CL*/
}

void
host_x86_ROL8_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc0, 0xc0 | RM_OP_ROL | (dst_reg & 7), shift); /*ROL dst_reg, shift*/
}
void
host_x86_ROL16_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_ROL | (dst_reg & 7), shift); /*ROL dst_reg, shift*/
}
void
host_x86_ROL32_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_ROL | (dst_reg & 7), shift); /*ROL dst_reg, shift*/
}

void
host_x86_ROR8_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd2, 0xc0 | RM_OP_ROR | (dst_reg & 7)); /*ROR dst_reg, CL*/
}
void
host_x86_ROR16_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_ROR | (dst_reg & 7)); /*ROR dst_reg, CL*/
}
void
host_x86_ROR32_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_ROR | (dst_reg & 7)); /*ROR dst_reg, CL*/
}

void
host_x86_ROR8_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc0, 0xc0 | RM_OP_ROR | (dst_reg & 7), shift); /*ROR dst_reg, shift*/
}
void
host_x86_ROR16_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_ROR | (dst_reg & 7), shift); /*ROR dst_reg, shift*/
}
void
host_x86_ROR32_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_ROR | (dst_reg & 7), shift); /*ROR dst_reg, shift*/
}

void
host_x86_SAR8_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd2, 0xc0 | RM_OP_SAR | (dst_reg & 7)); /*SAR dst_reg, CL*/
}
void
host_x86_SAR16_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_SAR | (dst_reg & 7)); /*SAR dst_reg, CL*/
}
void
host_x86_SAR32_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_SAR | (dst_reg & 7)); /*SAR dst_reg, CL*/
}

void
host_x86_SAR8_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc0, 0xc0 | RM_OP_SAR | (dst_reg & 7), shift); /*SAR dst_reg, shift*/
}
void
host_x86_SAR16_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SAR | (dst_reg & 7), shift); /*SAR dst_reg, shift*/
}
void
host_x86_SAR32_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SAR | (dst_reg & 7), shift); /*SAR dst_reg, shift*/
}

void
host_x86_SHL8_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd2, 0xc0 | RM_OP_SHL | (dst_reg & 7)); /*SHL dst_reg, CL*/
}
void
host_x86_SHL16_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_SHL | (dst_reg & 7)); /*SHL dst_reg, CL*/
}
void
host_x86_SHL32_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_SHL | (dst_reg & 7)); /*SHL dst_reg, CL*/
}

void
host_x86_SHL8_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc0, 0xc0 | RM_OP_SHL | (dst_reg & 7), shift); /*SHL dst_reg, shift*/
}
void
host_x86_SHL16_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SHL | (dst_reg & 7), shift); /*SHL dst_reg, shift*/
}
void
host_x86_SHL32_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SHL | (dst_reg & 7), shift); /*SHL dst_reg, shift*/
}
void
host_x86_SHL64_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, rex_byte(1, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SHL | (dst_reg & 7), shift); /*SHL r64, shift*/
}

void
host_x86_SHR8_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd2, 0xc0 | RM_OP_SHR | (dst_reg & 7)); /*SHR dst_reg, CL*/
}
void
host_x86_SHR16_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_SHR | (dst_reg & 7)); /*SHR dst_reg, CL*/
}
void
host_x86_SHR32_CL(codeblock_t *block, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte2(block, 0xd3, 0xc0 | RM_OP_SHR | (dst_reg & 7)); /*SHR dst_reg, CL*/
}

void
host_x86_SHR8_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (need_rex8(dst_reg))
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc0, 0xc0 | RM_OP_SHR | (dst_reg & 7), shift); /*SHR dst_reg, shift*/
}
void
host_x86_SHR16_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SHR | (dst_reg & 7), shift); /*SHR dst_reg, shift*/
}
void
host_x86_SHR32_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    if (dst_reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SHR | (dst_reg & 7), shift); /*SHR dst_reg, shift*/
}
void
host_x86_SHR64_IMM(codeblock_t *block, int dst_reg, int shift)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, rex_byte(1, 0, 0, dst_reg));
    codegen_addbyte3(block, 0xc1, 0xc0 | RM_OP_SHR | (dst_reg & 7), shift); /*SHR r64, shift*/
}

void
host_x86_SUB8_REG_IMM(codeblock_t *block, int dst_reg, uint8_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x2c, imm_data); /*SUB EAX, imm_data*/
    } else {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x80, 0xc0 | RM_OP_SUB | (dst_reg & 7), imm_data); /*SUB dst_reg, imm_data*/
    }
}
void
host_x86_SUB16_REG_IMM(codeblock_t *block, int dst_reg, uint16_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_SUB | (dst_reg & 7), imm_data & 0xff); /*SUB dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte2(block, 0x66, 0x2d); /*SUB AX, imm_data*/
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_SUB | (dst_reg & 7)); /*SUB dst_reg, imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_SUB32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_SUB | (dst_reg & 7), imm_data & 0xff); /*SUB dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x2d); /*SUB EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_SUB | (dst_reg & 7)); /*SUB dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
void
host_x86_SUB64_REG_IMM(codeblock_t *block, int dst_reg, uint64_t imm_data)
{
    emit_alu64_reg_imm(block, RM_OP_SUB, dst_reg, imm_data, "SUB64_REG_IMM"); /*SUB dst_reg, imm_data*/
}
void
host_x86_SUB8_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x28, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*SUB dst_reg, src_reg*/
}
void
host_x86_SUB16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x29, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*SUB dst_reg, src_reg*/
}
void
host_x86_SUB32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x29, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*SUB dst_reg, src_reg*/
}
void
host_x86_SUB64_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x29, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*SUB dst_reg, src_reg*/
}
void
host_x86_SBB64_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x19, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*SBB dst_reg, src_reg*/
}

void
host_x86_TEST8_REG(codeblock_t *block, int src_host_reg, int dst_host_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_host_reg) || need_rex8(src_host_reg))
        codegen_addbyte(block, rex_byte(0, dst_host_reg, 0, src_host_reg));
    codegen_addbyte2(block, 0x84, 0xc0 | ((dst_host_reg & 7) << 3) | (src_host_reg & 7)); /*TEST dst_host_reg, src_host_reg*/
}
void
host_x86_TEST16_REG(codeblock_t *block, int src_host_reg, int dst_host_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_host_reg & 8) || (src_host_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_host_reg, 0, src_host_reg));
    codegen_addbyte2(block, 0x85, 0xc0 | ((dst_host_reg & 7) << 3) | (src_host_reg & 7)); /*TEST dst_host_reg, src_host_reg*/
}
void
host_x86_TEST32_REG(codeblock_t *block, int src_reg, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte2(block, 0x85, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*TEST dst_host_reg, src_host_reg*/
}
void
host_x86_TEST64_REG(codeblock_t *block, int src_reg, int dst_reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, dst_reg, 0, src_reg));
    codegen_addbyte2(block, 0x85, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7)); /*TEST dst_host_reg, src_host_reg*/
}
void
host_x86_BT64_REG_REG(codeblock_t *block, int base_reg, int bit_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, rex_byte(1, bit_reg, 0, base_reg));
    codegen_addbyte3(block, 0x0f, 0xa3, 0xc0 | ((bit_reg & 7) << 3) | (base_reg & 7)); /*BT base_reg, bit_reg*/
}
void
host_x86_TEST32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0xa9); /*TEST EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0xf7, 0xc0 | (dst_reg & 7)); /*TEST dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
void
host_x86_TEST16_BASE_OFFSET_IMM(codeblock_t *block, int base_reg, int offset, uint16_t imm_data)
{
    if (offset >= -128 && offset <= 127) {
        codegen_alloc_bytes(block, 8);
        codegen_addbyte(block, 0x66);
        if (base_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte4(block, 0xf7, 0x40 | (base_reg & 7), 0x24, offset);
        } else {
            codegen_addbyte3(block, 0xf7, 0x40 | (base_reg & 7), offset);
        }
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 11);
        codegen_addbyte(block, 0x66);
        if (base_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, base_reg));
        if ((base_reg & 7) == 4) {
            codegen_addbyte3(block, 0xf7, 0x80 | (base_reg & 7), 0x24);
        } else {
            codegen_addbyte2(block, 0xf7, 0x80 | (base_reg & 7));
        }
        codegen_addlong(block, offset);
        codegen_addword(block, imm_data);
    }
}

void
host_x86_XOR8_REG_IMM(codeblock_t *block, int dst_reg, uint8_t imm_data)
{
    if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 2);
        codegen_addbyte2(block, 0x34, imm_data); /*XOR EAX, imm_data*/
    } else {
        codegen_alloc_bytes(block, 4);
        if (need_rex8(dst_reg))
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x80, 0xc0 | RM_OP_XOR | (dst_reg & 7), imm_data); /*XOR dst_reg, imm_data*/
    }
}
void
host_x86_XOR16_REG_IMM(codeblock_t *block, int dst_reg, uint16_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_XOR | (dst_reg & 7), imm_data & 0xff); /*XOR dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 4);
        codegen_addbyte2(block, 0x66, 0x35); /*XOR AX, imm_data*/
        codegen_addword(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_XOR | (dst_reg & 7)); /*XOR dst_reg, imm_data*/
        codegen_addword(block, imm_data);
    }
}
void
host_x86_XOR32_REG_IMM(codeblock_t *block, int dst_reg, uint32_t imm_data)
{
    if (is_imm8(imm_data)) {
        codegen_alloc_bytes(block, 4);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte3(block, 0x83, 0xc0 | RM_OP_XOR | (dst_reg & 7), imm_data & 0xff); /*XOR dst_reg, imm_data*/
    } else if (dst_reg == REG_EAX) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x35); /*XOR EAX, imm_data*/
        codegen_addlong(block, imm_data);
    } else {
        codegen_alloc_bytes(block, 7);
        if (dst_reg & 8)
            codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
        codegen_addbyte2(block, 0x81, 0xc0 | RM_OP_XOR | (dst_reg & 7)); /*XOR dst_reg, imm_data*/
        codegen_addlong(block, imm_data);
    }
}
void
host_x86_XOR8_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if (need_rex8(dst_reg) || need_rex8(src_reg))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x30, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*XOR dst_reg, src_reg*/
}
void
host_x86_XOR16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x31, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*XOR dst_reg, src_reg*/
}
void
host_x86_XOR32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 3);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, src_reg, 0, dst_reg));
    codegen_addbyte2(block, 0x31, 0xc0 | (dst_reg & 7) | ((src_reg & 7) << 3)); /*XOR dst_reg, src_reg*/
}

void
host_x86_BSWAP32_REG(codeblock_t *block, int reg)
{
    codegen_alloc_bytes(block, 3);
    if (reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, reg));
    codegen_addbyte2(block, 0x0f, 0xc8 | (reg & 7));
}

void
host_x86_SETcc_REG(codeblock_t *block, int cond, int dst_reg)
{
    codegen_alloc_bytes(block, 4);
    if (dst_reg >= 4)
        codegen_addbyte(block, rex_byte(0, 0, 0, dst_reg));
    codegen_addbyte3(block, 0x0f, 0x90 | (cond & 0xf), 0xc0 | (dst_reg & 7));
}

void
host_x86_CMOVcc16_REG_REG(codeblock_t *block, int cond, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0x40 | (cond & 0xf), 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
}

void
host_x86_CMOVcc32_REG_REG(codeblock_t *block, int cond, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0x40 | (cond & 0xf), 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
}

void
host_x86_IMUL16_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 5);
    codegen_addbyte(block, 0x66);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xaf, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
}

void
host_x86_IMUL32_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    if ((dst_reg & 8) || (src_reg & 8))
        codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xaf, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
}
void
host_x86_IMUL64_REG_REG(codeblock_t *block, int dst_reg, int src_reg)
{
    codegen_alloc_bytes(block, 4);
    codegen_addbyte(block, rex_byte(1, dst_reg, 0, src_reg));
    codegen_addbyte3(block, 0x0f, 0xaf, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
}

void
host_x86_IMUL16_REG_REG_IMM(codeblock_t *block, int dst_reg, int src_reg, int16_t imm)
{
    if (is_imm8(imm)) {
        codegen_alloc_bytes(block, 5);
        codegen_addbyte(block, 0x66);
        if ((dst_reg & 8) || (src_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
        codegen_addbyte3(block, 0x6b, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7), imm & 0xff);
    } else {
        codegen_alloc_bytes(block, 6);
        codegen_addbyte(block, 0x66);
        if ((dst_reg & 8) || (src_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
        codegen_addbyte2(block, 0x69, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
        codegen_addword(block, imm);
    }
}

void
host_x86_IMUL32_REG_REG_IMM(codeblock_t *block, int dst_reg, int src_reg, int32_t imm)
{
    if (is_imm8(imm)) {
        codegen_alloc_bytes(block, 4);
        if ((dst_reg & 8) || (src_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
        codegen_addbyte3(block, 0x6b, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7), imm & 0xff);
    } else {
        codegen_alloc_bytes(block, 7);
        if ((dst_reg & 8) || (src_reg & 8))
            codegen_addbyte(block, rex_byte(0, dst_reg, 0, src_reg));
        codegen_addbyte2(block, 0x69, 0xc0 | ((dst_reg & 7) << 3) | (src_reg & 7));
        codegen_addlong(block, imm);
    }
}

void
host_x86_CDQ(codeblock_t *block)
{
    codegen_alloc_bytes(block, 1);
    codegen_addbyte(block, 0x99);
}

void
host_x86_CQO(codeblock_t *block)
{
    codegen_alloc_bytes(block, 2);
    codegen_addbyte2(block, 0x48, 0x99);
}

void
host_x86_IDIV32_REG(codeblock_t *block, int reg)
{
    codegen_alloc_bytes(block, 3);
    if (reg & 8)
        codegen_addbyte(block, rex_byte(0, 0, 0, reg));
    codegen_addbyte2(block, 0xf7, 0xf8 | (reg & 7));
}

void
host_x86_IDIV64_REG(codeblock_t *block, int reg)
{
    codegen_alloc_bytes(block, 3);
    codegen_addbyte(block, rex_byte(1, 0, 0, reg));
    codegen_addbyte2(block, 0xf7, 0xf8 | (reg & 7));
}

#endif

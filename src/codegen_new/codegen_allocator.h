#ifndef _CODEGEN_ALLOCATOR_H_
#define _CODEGEN_ALLOCATOR_H_

#include <stdbool.h>
#include <stdint.h>

/* The allocator manages executable code memory for the dynamic recompiler.
   Backends reserve a contiguous variable-size window inside a 2 MiB slab
   (matching hugepage boundaries and eliminating 960 B chunk splitting for
   normal blocks), emit host code directly in-place, and commit exact aligned
   byte usage on block completion. Rare giant blocks that hit a slab boundary
   chain to a fresh slab via a direct branch instruction.

   Total virtual arena size remains bounded by each architecture's direct-branch
   displacement range (+/- 128 MiB on ARM64 / LoongArch64, +/- 2 GiB on x86-64). */

#ifndef MEM_BLOCK_NR
#    if defined(__aarch64__) || defined(_M_ARM64) || defined(__loongarch_lp64)
#        define MEM_BLOCK_NR 131072
#    else
#        define MEM_BLOCK_NR 262144
#    endif
#endif

#define MEM_BLOCK_MASK (MEM_BLOCK_NR - 1)
#define MEM_BLOCK_SIZE 0x3c0

#define CODEGEN_SLAB_SIZE   (2u * 1024u * 1024u)
#define CODEGEN_ALLOC_ALIGN 32u
#define CODEGEN_RESERVE_MIN 32768u

void codegen_allocator_init(void);
/* Reserve a contiguous write window (at least CODEGEN_RESERVE_MIN bytes, up to
   the remaining space in the active 2 MiB slab) for code_block. If parent is
   non-NULL, links the new overflow chunk onto parent's list in a new slab. */
struct mem_block_t *codegen_allocator_allocate(struct mem_block_t *parent, int code_block);
/* Commit exact used_bytes for the active tail chunk of head_block, advancing
   the owning slab's bump pointer by ALIGN_UP(used_bytes, CODEGEN_ALLOC_ALIGN). */
void codegen_allocator_commit(struct mem_block_t *head_block, uint32_t used_bytes);
/* Commit exact used_bytes for the chunk immediately preceding the tail of
   head_block after emitting an inter-slab overflow jump into it. */
void codegen_allocator_commit_prev(struct mem_block_t *head_block, uint32_t used_bytes);
/* Free a mem_block_t chain and reclaim empty 2 MiB slabs. */
void codegen_allocator_free(struct mem_block_t *block);
/* Get host pointer to the start of block's executable slice. */
uint8_t *codeblock_allocator_get_ptr(struct mem_block_t *block);
/* Commit any trailing uncommitted chunk (for non-x86 backends) and flush I-cache. */
void codegen_allocator_clean_blocks(struct mem_block_t *block);

/* Branch classification helpers:
   - codegen_allocator_contains_host_ptr(): tells whether a host pointer targets
     the JIT allocator arena (candidate for direct local branch).
   - codegen_allocator_can_branch_imm14(): validates AArch64 TBZ/TBNZ immediate
     branch range/alignment from a source instruction address to target.
   - codegen_allocator_can_branch_imm19(): validates AArch64 CBZ/CBNZ immediate
     branch range/alignment from a source instruction address to target.
   - codegen_allocator_can_branch_imm26(): validates AArch64 B/BL immediate
     branch range/alignment from a source instruction address to target. */
bool codegen_allocator_contains_host_ptr(const void *p);
bool codegen_allocator_can_branch_imm14(const uint8_t *src_insn_addr, const void *dst);
bool codegen_allocator_can_branch_imm19(const uint8_t *src_insn_addr, const void *dst);
bool codegen_allocator_can_branch_imm26(const uint8_t *src_insn_addr, const void *dst);

extern int codegen_allocator_usage;
extern int codegen_block_limit;

#endif

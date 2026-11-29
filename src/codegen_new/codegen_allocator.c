#if defined(__unix__) || defined(__APPLE__) || defined(__HAIKU__)
#    include <sys/mman.h>
#    include <unistd.h>
#    include <stdlib.h>
#endif
#if defined WIN32 || defined _WIN32 || defined _WIN32
#    include <windows.h>
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/plat.h>
#include <86box/plat_unused.h>

#include "codegen.h"
#include "codegen_allocator.h"
#include "codegen_backend.h"
#include "codegen_dump.h"

#define CODEGEN_POOL_SIZE  ((size_t) MEM_BLOCK_NR * (size_t) MEM_BLOCK_SIZE)
#define CODEGEN_SLAB_NR    ((uint32_t) (CODEGEN_POOL_SIZE / CODEGEN_SLAB_SIZE))
#define CODEGEN_MAX_CHUNKS ((uint32_t) (BLOCK_SIZE + 8192u))

/* Matches the per-arch direct-branch ranges documented in codegen_allocator.h
   (128MB on ARMv8 and LoongArch64, 2GB on x86-64). */
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__loongarch_lp64)
#    define CODEGEN_ALLOCATOR_MAX_POOL_BYTES (128ull * 1024 * 1024)
#else
#    define CODEGEN_ALLOCATOR_MAX_POOL_BYTES (2ull * 1024 * 1024 * 1024)
#endif

typedef struct mem_block_t {
    uint32_t offset;     /* Byte offset into mem_block_alloc */
    uint32_t size;       /* Committed aligned bytes (0 while open) */
    uint32_t next;       /* 1-based index of continuation chunk for same block */
    uint32_t tail;       /* On head chunk: 1-based index of tail chunk */
    uint32_t slab_prev;  /* 1-based index of prev live chunk in slab */
    uint32_t slab_next;  /* 1-based index of next live chunk in slab */
    uint32_t code_block; /* Owning codeblock[] index, or BLOCK_INVALID */
    uint16_t slab_idx;   /* Owning mem_slabs[] index */
    uint8_t  committed;  /* Non-zero once size has been committed */
} mem_block_t;

typedef struct mem_slab_t {
    uint32_t bump_pos;    /* Committed byte cursor within this slab */
    uint32_t live_bytes;  /* Sum of committed aligned bytes currently live */
    uint32_t live_blocks; /* Live chunks (committed + uncommitted) in slab */
    uint32_t head_chunk;  /* 1-based mem_blocks[] head */
    uint32_t tail_chunk;  /* 1-based mem_blocks[] tail */
    uint32_t alloc_seq;   /* Sequence counter when opened from free list */
    uint16_t next_free;   /* 1-based free-list next (0 = end) */
    uint8_t  in_free_list;/* Non-zero while sitting on free_slab_head */
    uint8_t  pinned;      /* Non-zero for Slab 0 holding runtime stubs */
    uint8_t  retired;     /* Non-zero once rotated out of active_slab */
} mem_slab_t;

static mem_block_t mem_blocks[CODEGEN_MAX_CHUNKS];
static uint32_t    mem_block_free_list = 0;

static mem_slab_t  mem_slabs[CODEGEN_SLAB_NR];
static uint16_t    free_slab_head      = 0;
static int         active_slab         = -1;
static uint32_t    slab_alloc_seq      = 0;

static uint8_t    *mem_block_alloc     = NULL;

int codegen_allocator_usage = 0;
int codegen_block_limit     = CODEGEN_RESERVE_MIN;

static inline uint32_t
align_alloc_size(uint32_t used_bytes)
{
    return (used_bytes + (CODEGEN_ALLOC_ALIGN - 1u)) & ~(CODEGEN_ALLOC_ALIGN - 1u);
}

static inline uint32_t
chunk_index_of(const mem_block_t *chunk)
{
    return (uint32_t) (chunk - mem_blocks) + 1u;
}

static void
slab_push_free(uint16_t slab_idx)
{
    mem_slab_t *slab = &mem_slabs[slab_idx];

    if (slab->in_free_list || slab->pinned)
        return;

    slab->bump_pos     = 0;
    slab->live_bytes   = 0;
    slab->live_blocks  = 0;
    slab->head_chunk   = 0;
    slab->tail_chunk   = 0;
    slab->retired      = 0;
    slab->next_free    = free_slab_head;
    slab->in_free_list = 1;
    free_slab_head     = slab_idx + 1u;
}

static int
slab_pop_free(void)
{
    if (!free_slab_head)
        return -1;

    uint16_t    slab_idx = free_slab_head - 1u;
    mem_slab_t *slab     = &mem_slabs[slab_idx];

    free_slab_head     = slab->next_free;
    slab->next_free    = 0;
    slab->in_free_list = 0;
    slab->bump_pos     = 0;
    slab->live_bytes   = 0;
    slab->live_blocks  = 0;
    slab->head_chunk   = 0;
    slab->tail_chunk   = 0;
    slab->retired      = 0;
    slab->alloc_seq    = ++slab_alloc_seq;
    return (int) slab_idx;
}

static void
slab_attach_chunk(uint16_t slab_idx, mem_block_t *chunk, uint32_t chunk_nr)
{
    mem_slab_t *slab = &mem_slabs[slab_idx];

    chunk->slab_idx  = slab_idx;
    chunk->slab_prev = slab->tail_chunk;
    chunk->slab_next = 0;
    if (slab->tail_chunk)
        mem_blocks[slab->tail_chunk - 1].slab_next = chunk_nr;
    else
        slab->head_chunk = chunk_nr;
    slab->tail_chunk = chunk_nr;
    slab->live_blocks++;
}

static void
slab_detach_chunk(mem_block_t *chunk, uint32_t chunk_nr)
{
    uint16_t    slab_idx = chunk->slab_idx;
    mem_slab_t *slab     = &mem_slabs[slab_idx];

    if (chunk->slab_prev)
        mem_blocks[chunk->slab_prev - 1].slab_next = chunk->slab_next;
    else
        slab->head_chunk = chunk->slab_next;

    if (chunk->slab_next)
        mem_blocks[chunk->slab_next - 1].slab_prev = chunk->slab_prev;
    else
        slab->tail_chunk = chunk->slab_prev;

    chunk->slab_prev = 0;
    chunk->slab_next = 0;

    if (chunk->committed) {
        slab->live_bytes -= chunk->size;
        chunk->committed  = 0;
    }
    chunk->size = 0;
    slab->live_blocks--;

    if (!slab->pinned && slab->live_blocks == 0) {
        slab->bump_pos   = 0;
        slab->live_bytes = 0;
        slab->retired    = 0;
        if ((int) slab_idx != active_slab)
            slab_push_free(slab_idx);
    } else if (slab->pinned && slab->live_blocks == 1 && slab->head_chunk == 1) {
        /* If runtime stubs are the sole remaining resident in Slab 0 (e.g.
           after codegen_reset()), shrink bump_pos back to just the stubs. */
        mem_block_t *stub_chunk = &mem_blocks[0];
        if (stub_chunk->committed && stub_chunk->code_block == 0) {
            slab->bump_pos   = stub_chunk->size;
            slab->live_bytes = stub_chunk->size;
            slab->retired    = 0;
        }
    }
}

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

static int
reclaim_cold_slab(mem_block_t *protected_parent, int protected_code_block)
{
    int      victim_idx = -1;
    uint64_t best_cost  = UINT64_MAX;

    for (uint32_t i = 0; i < CODEGEN_SLAB_NR; i++) {
        mem_slab_t *slab = &mem_slabs[i];

        if (slab->pinned || slab->in_free_list || (int) i == active_slab || slab->live_blocks == 0)
            continue;
        if (slab_holds_block((uint16_t) i, protected_parent, protected_code_block))
            continue;

        /* Favor zombie slabs with high dead-space (low live_bytes) and older
           alloc_seq so fresh active working sets stay resident. */
        uint32_t age  = slab_alloc_seq - slab->alloc_seq + 1u;
        uint64_t cost = ((uint64_t) slab->live_bytes * 64ull) / (uint64_t) (age + 4u);
        if (cost < best_cost) {
            best_cost  = cost;
            victim_idx = (int) i;
        }
    }

    if (victim_idx < 0)
        return -1;

    mem_slab_t *victim = &mem_slabs[victim_idx];
    uint32_t    guard  = victim->live_blocks + 1u;

    while (victim->head_chunk && guard--) {
        mem_block_t *chunk = &mem_blocks[victim->head_chunk - 1];
        uint32_t     cb    = chunk->code_block;

        codegen_stats.evictions_overflow++;
        if (cb != BLOCK_INVALID && cb != 0 && codeblock[cb].valid)
            codegen_delete_block(&codeblock[cb]);
        else
            codegen_allocator_free(chunk);
    }

    return slab_pop_free();
}

static void
select_active_slab(uint32_t min_bytes, bool force_new, mem_block_t *protected_parent, int protected_code_block)
{
    if (!force_new && active_slab >= 0) {
        mem_slab_t *cur = &mem_slabs[active_slab];
        if (CODEGEN_SLAB_SIZE - cur->bump_pos >= min_bytes)
            return;
        cur->retired = 1;
        active_slab  = -1;
    } else if (force_new && active_slab >= 0) {
        mem_slabs[active_slab].retired = 1;
        active_slab                    = -1;
    }

    int next = slab_pop_free();
    if (next < 0)
        next = reclaim_cold_slab(protected_parent, protected_code_block);
    if (next < 0)
        fatal("Out of executable codegen slabs!\n");

    active_slab = next;
}

static void
commit_single_chunk(mem_block_t *chunk, uint32_t used_bytes)
{
    if (!chunk || chunk->committed)
        return;

    mem_slab_t *slab    = &mem_slabs[chunk->slab_idx];
    uint32_t    aligned = align_alloc_size(used_bytes);

#ifndef RELEASE_BUILD
    if (slab->bump_pos + aligned > CODEGEN_SLAB_SIZE)
        fatal("codegen_allocator_commit overflow: bump=%u aligned=%u\n", slab->bump_pos, aligned);
#endif

    chunk->size      = aligned;
    chunk->committed = 1;
    slab->bump_pos   += aligned;
    slab->live_bytes += aligned;
    if (chunk->code_block == 0)
        slab->pinned = 1;
}

void
codegen_allocator_init(void)
{
    _Static_assert(CODEGEN_POOL_SIZE <= CODEGEN_ALLOCATOR_MAX_POOL_BYTES,
                   "MEM_BLOCK_NR * MEM_BLOCK_SIZE exceeds this architecture's direct-branch range");
    _Static_assert((CODEGEN_POOL_SIZE % CODEGEN_SLAB_SIZE) == 0,
                   "Codegen pool size must be an exact multiple of 2 MiB slabs");

    uint8_t large = 0;
    mem_block_alloc = plat_mmap(CODEGEN_POOL_SIZE, 1, &large);

    if (large)
        pclog("Allocated %zu bytes of large pages of recompiled code memory (%u x 2 MiB slabs)\n",
              CODEGEN_POOL_SIZE, CODEGEN_SLAB_NR);

    for (uint32_t c = 0; c < CODEGEN_MAX_CHUNKS; c++) {
        mem_blocks[c].offset     = 0;
        mem_blocks[c].size       = 0;
        mem_blocks[c].code_block = BLOCK_INVALID;
        mem_blocks[c].tail       = 0;
        mem_blocks[c].slab_prev  = 0;
        mem_blocks[c].slab_next  = 0;
        mem_blocks[c].slab_idx   = 0;
        mem_blocks[c].committed  = 0;
        mem_blocks[c].next       = (c < CODEGEN_MAX_CHUNKS - 1u) ? (c + 2u) : 0u;
    }
    mem_block_free_list = 1;

    free_slab_head = 0;
    slab_alloc_seq = 0;
    for (int i = (int) CODEGEN_SLAB_NR - 1; i >= 1; i--) {
        mem_slabs[i].in_free_list = 0;
        mem_slabs[i].pinned       = 0;
        slab_push_free((uint16_t) i);
    }

    /* Reserve Slab 0 upfront as the initial active slab (runtime stubs + early code). */
    mem_slabs[0] = (mem_slab_t) {
        .alloc_seq = ++slab_alloc_seq
    };
    active_slab             = 0;
    codegen_allocator_usage = 0;
    codegen_block_limit     = (int) CODEGEN_SLAB_SIZE;
}

mem_block_t *
codegen_allocator_allocate(mem_block_t *parent, int code_block)
{
    uint32_t min_bytes = parent ? CODEGEN_SLAB_SIZE : CODEGEN_RESERVE_MIN;

    select_active_slab(min_bytes, parent != NULL, parent, code_block);

    while (!mem_block_free_list)
        codegen_delete_random_block(1);

    uint32_t     block_nr = mem_block_free_list;
    mem_block_t *block    = &mem_blocks[block_nr - 1];
    mem_block_free_list   = block->next;

    mem_slab_t *slab  = &mem_slabs[active_slab];
    block->offset     = ((uint32_t) active_slab * CODEGEN_SLAB_SIZE) + slab->bump_pos;
    block->size       = 0;
    block->committed  = 0;
    block->code_block = (uint32_t) code_block;
    block->next       = 0;
    block->tail       = 0;

    slab_attach_chunk((uint16_t) active_slab, block, block_nr);

    if (parent) {
        codegen_stats.block_chunk_overflows++;
        if (parent->tail) {
            mem_blocks[parent->tail - 1].next = block_nr;
            parent->tail                      = block_nr;
        } else {
            parent->next = parent->tail = block_nr;
        }
    }

    codegen_block_limit = (int) (CODEGEN_SLAB_SIZE - slab->bump_pos);
    codegen_allocator_usage++;
    return block;
}

void
codegen_allocator_commit(mem_block_t *head_block, uint32_t used_bytes)
{
    if (!head_block)
        return;

    mem_block_t *tail = head_block->tail ? &mem_blocks[head_block->tail - 1] : head_block;
    commit_single_chunk(tail, used_bytes);
}

void
codegen_allocator_commit_prev(mem_block_t *head_block, uint32_t used_bytes)
{
    if (!head_block || !head_block->next)
        return;

    uint32_t     tail_nr = head_block->tail;
    mem_block_t *cur     = head_block;
    while (cur->next && cur->next != tail_nr)
        cur = &mem_blocks[cur->next - 1];

    if (cur->next == tail_nr)
        commit_single_chunk(cur, used_bytes);
}

void
codegen_allocator_free(mem_block_t *block)
{
    if (!block)
        return;

    uint32_t block_nr = chunk_index_of(block);
    block->tail       = 0;

    while (block_nr) {
        mem_block_t *cur          = &mem_blocks[block_nr - 1];
        uint32_t     next_block_nr = cur->next;

        slab_detach_chunk(cur, block_nr);

        codegen_allocator_usage--;
        cur->next           = mem_block_free_list;
        cur->code_block     = BLOCK_INVALID;
        mem_block_free_list = block_nr;
        block_nr            = next_block_nr;
    }
}

uint8_t *
codeblock_allocator_get_ptr(mem_block_t *block)
{
    return &mem_block_alloc[block->offset];
}

/* On LoongArch64 glibc does not provide the legacy __clear_cache()
   helper; use GCC's __builtin___clear_cache, which emits `ibar 0`. */
#if defined(__loongarch_lp64)
#    define CODEGEN_HOST_CLEAR_CACHE __builtin___clear_cache
#else
#    define CODEGEN_HOST_CLEAR_CACHE __clear_cache
#endif

void
codegen_allocator_clean_blocks(struct mem_block_t *block)
{
#if defined __ARM_EABI__ || defined __aarch64__ || defined _M_ARM64 || defined(__loongarch_lp64)
    if (!block)
        return;

    /* Ensure the tail chunk is committed when invoked from backend epilogue or init. */
    codegen_allocator_commit(block, (uint32_t) block_pos);

    while (block) {
        uint32_t clean_len = block->size ? block->size : CODEGEN_RESERVE_MIN;
        CODEGEN_HOST_CLEAR_CACHE(&mem_block_alloc[block->offset],
                                 &mem_block_alloc[block->offset + clean_len]);
        block = block->next ? &mem_blocks[block->next - 1] : NULL;
    }
#else
    (void) block;
#endif
}

bool
codegen_allocator_contains_host_ptr(const void *p)
{
    const uint8_t *ptr = (const uint8_t *) p;
    uint8_t       *base;
    size_t         size;

    if (!mem_block_alloc || !ptr)
        return false;

    base = mem_block_alloc;
    size = CODEGEN_POOL_SIZE;
    return (ptr >= base) && (ptr < (base + size));
}

bool
codegen_allocator_can_branch_imm14(const uint8_t *src_insn_addr, const void *dst)
{
    intptr_t offset;

    if (!src_insn_addr || !dst)
        return false;

    /* AArch64 TBZ/TBNZ uses signed imm14 scaled by 4 bytes, so legal offsets
       are [-2^15, 2^15) and must be 4-byte aligned. */
    offset = (intptr_t) ((const uint8_t *) dst - src_insn_addr);
    if (offset & 3)
        return false;
    return (offset >= -(1 << 15)) && (offset < (1 << 15));
}

bool
codegen_allocator_can_branch_imm26(const uint8_t *src_insn_addr, const void *dst)
{
    intptr_t offset;

    if (!src_insn_addr || !dst)
        return false;

    /* AArch64 B/BL uses signed imm26 scaled by 4 bytes, so legal offsets are
       [-2^27, 2^27) and must be 4-byte aligned. */
    offset = (intptr_t) ((const uint8_t *) dst - src_insn_addr);
    if (offset & 3)
        return false;
    return (offset >= -(1 << 27)) && (offset < (1 << 27));
}

bool
codegen_allocator_can_branch_imm19(const uint8_t *src_insn_addr, const void *dst)
{
    intptr_t offset;

    if (!src_insn_addr || !dst)
        return false;

    /* AArch64 CBZ/CBNZ uses signed imm19 scaled by 4 bytes, so legal offsets
       are [-2^20, 2^20) and must be 4-byte aligned. */
    offset = (intptr_t) ((const uint8_t *) dst - src_insn_addr);
    if (offset & 3)
        return false;
    return (offset >= -(1 << 20)) && (offset < (1 << 20));
}

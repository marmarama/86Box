#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/mem.h>
#include <86box/pic.h>
#include <86box/plat_unused.h>

#include "x86.h"
#include "x86_flags.h"
#include "x86_ops.h"
#include "x86seg_common.h"
#include "x86seg.h"
#include "x87_sf.h"
#include "x87.h"

#include "386_common.h"

#if defined(__APPLE__) && defined(__aarch64__)
#    include <pthread.h>
#endif

#include "codegen.h"
#include "codegen_accumulate.h"
#include "codegen_allocator.h"
#include "codegen_backend.h"
#include "codegen_dump.h"
#include "codegen_ir.h"
#include "codegen_reg.h"
#include "codegen_ops_branch.h"
#include "codegen_ops_jit_wrappers.h"

uint8_t *block_write_data = NULL;
void    (*codegen_enter_jit)(void *entry_ptr) = NULL;
void    *codegen_dispatch_stub = NULL;
void    *codegen_ret_rsb_stub = NULL;

int      codegen_flat_ds;
int      codegen_flat_ss;
int      mmx_ebx_ecx_loaded;
int      codegen_flags_changed = 0;
int      codegen_last_flags_op = FLAGS_INVALID;
int      codegen_fpu_entered    = 0;
int      codegen_mmx_entered    = 0;
int      codegen_fpu_has_uint64 = 0;
int      codegen_fpu_top_unpredictable = 0;
int      codegen_fpu_wait_used = 0;
int      codegen_fpu_loaded_iq[8];
x86seg  *op_ea_seg;
int      op_ssegs;
uint32_t op_old_pc;

uint32_t recomp_page = -1;

int        block_current = 0;
static int block_num;
int        block_pos;

uint32_t        codegen_endpc;
uint32_t        codegen_active_links = 0;
static uint32_t codegen_routed_exits = 0;

int        codegen_block_cycles;
static int codegen_block_ins;
static int codegen_block_full_ins;

static uint32_t last_op32;
static x86seg  *last_ea_seg;
static int      last_ssegs;

#ifdef DEBUG_EXTRA
uint32_t instr_counts[256 * 256];
#endif

static uint32_t block_free_list;
static void     delete_block(codeblock_t *block);
static void     delete_dirty_block(codeblock_t *block);

/*Temporary list of code blocks that have recently been evicted. This allows for
  some historical state to be kept when a block is the target of self-modifying
  code.

  The size of this list is limited to DIRTY_LIST_MAX_SIZE blocks. When this is
  exceeded the oldest entry will be moved to the free list.*/
static uint32_t block_dirty_list_head;
static uint32_t block_dirty_list_tail;
static int      dirty_list_size = 0;
#define DIRTY_LIST_MAX_SIZE 64

static void
block_free_list_add(codeblock_t *block)
{
#ifndef RELEASE_BUILD
    if (block->flags & CODEBLOCK_IN_DIRTY_LIST)
        fatal("block_free_list_add: block=%p in dirty list\n", block);
#endif
    if (block_free_list)
        block->next = block_free_list;
    else
        block->next = 0;
    block_free_list = get_block_nr(block);
    block->flags    = CODEBLOCK_IN_FREE_LIST;
}

static void
block_dirty_list_add(codeblock_t *block)
{
#ifndef RELEASE_BUILD
    if (block->flags & CODEBLOCK_IN_DIRTY_LIST)
        fatal("block_dirty_list_add: block=%p already in dirty list\n", block);
#endif
    if (block_dirty_list_head != BLOCK_INVALID) {
        codeblock_t *old_head = &codeblock[block_dirty_list_head];

        block->next           = block_dirty_list_head;
        block->prev           = BLOCK_INVALID;
        block_dirty_list_head = old_head->prev = get_block_nr(block);
    } else {
        /*List empty*/
        block->prev = block->next = BLOCK_INVALID;
        block_dirty_list_head = block_dirty_list_tail = get_block_nr(block);
    }
    block->flags |= CODEBLOCK_IN_DIRTY_LIST;
    dirty_list_size++;
    if (dirty_list_size > DIRTY_LIST_MAX_SIZE) {
        /*Evict oldest block to the free list*/
        codeblock_t *evict_block = &codeblock[block_dirty_list_tail];

#ifndef RELEASE_BUILD
        if (!(evict_block->flags & CODEBLOCK_IN_DIRTY_LIST))
            fatal("block_dirty_list_add: evict_block=%p %x %x not in dirty list\n", evict_block, evict_block->phys, evict_block->flags);
        if (!block_dirty_list_tail)
            fatal("block_dirty_list_add - !block_dirty_list_tail\n");
        if (evict_block->prev == BLOCK_INVALID)
            fatal("block_dirty_list_add - evict_block->prev == BLOCK_INVALID\n");
#endif

        block_dirty_list_tail             = evict_block->prev;
        codeblock[evict_block->prev].next = BLOCK_INVALID;

        dirty_list_size--;
        evict_block->flags &= ~CODEBLOCK_IN_DIRTY_LIST;
        delete_dirty_block(evict_block);
    }
}

static void
block_dirty_list_remove(codeblock_t *block)
{
    codeblock_t *prev_block = &codeblock[block->prev];
    codeblock_t *next_block = &codeblock[block->next];

#ifndef RELEASE_BUILD
    if (!(block->flags & CODEBLOCK_IN_DIRTY_LIST))
        fatal("block_dirty_list_remove: block=%p not in dirty list\n", block);
#endif

    /*Is block head of list*/
    if (block->prev == BLOCK_INVALID)
        block_dirty_list_head = block->next;
    else
        prev_block->next = block->next;

    /*Is block tail of list?*/
    if (block->next == BLOCK_INVALID)
        block_dirty_list_tail = block->prev;
    else
        next_block->prev = block->prev;

    dirty_list_size--;
#ifndef RELEASE_BUILD
    if (dirty_list_size < 0)
        fatal("remove - dirty_list_size < 0!\n");
#endif
    block->flags &= ~CODEBLOCK_IN_DIRTY_LIST;
}

int
codegen_purge_purgable_list(void)
{
    if (purgable_page_list_head) {
        page_t *page = &pages[purgable_page_list_head];

        codegen_check_flush(page, page->dirty_mask, purgable_page_list_head << 12);

        if (block_free_list)
            return 1;
    }
    return 0;
}

static codeblock_t *
block_free_list_get(void)
{
    codeblock_t *block = NULL;

    while (!block_free_list) {
        /*Free list is empty, check the dirty list*/
        if (block_dirty_list_tail) {
#ifndef RELEASE_BUILD
            if (dirty_list_size <= 0)
                fatal("get - dirty_list_size <= 0!\n");
#endif
            /*Reuse oldest block*/
            block = &codeblock[block_dirty_list_tail];

            block_dirty_list_tail = block->prev;
            if (block->prev == BLOCK_INVALID)
                block_dirty_list_head = BLOCK_INVALID;
            else
                codeblock[block->prev].next = BLOCK_INVALID;
            dirty_list_size--;
            block->flags &= ~CODEBLOCK_IN_DIRTY_LIST;
            delete_dirty_block(block);
            block_free_list = get_block_nr(block);
            break;
        }
        /*Free list is empty - free up a block*/
        if (!codegen_purge_purgable_list())
            codegen_delete_random_block(0);
    }

    block           = &codeblock[block_free_list];
    block_free_list = block->next;
    block->flags &= ~CODEBLOCK_IN_FREE_LIST;
    block->next = 0;
    return block;
}

void
codegen_init(void)
{
    codegen_dump_init();
    codegen_check_regs();
    codegen_allocator_init();

    codegen_backend_init();
    block_free_list = 0;
    for (uint32_t c = 1; c < BLOCK_SIZE; c++)
        block_free_list_add(&codeblock[c]);
    block_dirty_list_head = block_dirty_list_tail = 0;
    dirty_list_size                               = 0;
    codegen_routed_exits                          = 0;
#ifdef DEBUG_EXTRA
    memset(instr_counts, 0, sizeof(instr_counts));
#endif
}

/* Pages that received a guest write to code since the last dispatcher entry.

   A write only sets a sticky dirty bit; the blocks it affects are normally
   invalidated lazily, when the dispatcher next looks one up. A directly linked
   jump never goes through the dispatcher, so a block that is dirty but not yet
   invalidated stays reachable via its incoming links, and would execute stale
   code (EXIT_STATUS_BLOCK_END only forces one exit to the dispatcher, which may
   then pick an unrelated clean block). So flush written pages eagerly at the
   next dispatcher entry, which also unlinks every block it invalidates. */
#define CODE_WRITE_PAGE_MAX 8
int                codegen_code_write_pending = 0;
static uint32_t    code_write_pages[CODE_WRITE_PAGE_MAX];
static int         code_write_page_count = 0;
static int         code_write_overflow   = 0;

void
codegen_note_code_write(page_t *page)
{
    uint32_t idx = (uint32_t) (page - pages);

    codegen_code_write_pending = 1;
    cpu_state.exit_request |= EXIT_STATUS_CWP;
    for (int i = 0; i < code_write_page_count; i++) {
        if (code_write_pages[i] == idx)
            return;
    }
    if (code_write_page_count < CODE_WRITE_PAGE_MAX)
        code_write_pages[code_write_page_count++] = idx;
    else
        code_write_overflow = 1;
}

void
codegen_flush_code_writes(void)
{
    int      count    = code_write_page_count;
    int      overflow = code_write_overflow;
    uint32_t list[CODE_WRITE_PAGE_MAX];

    memcpy(list, code_write_pages, sizeof(list));
    codegen_code_write_pending = 0;
    cpu_state.exit_request &= ~EXIT_STATUS_CWP;
    code_write_page_count      = 0;
    code_write_overflow        = 0;

    if (overflow) {
        /* Too many pages to track: cut every link; the dispatcher validates
           each block again and relinks as it goes. */
        codegen_unpatch_all_links();
    }
    for (int i = 0; i < count; i++)
        codegen_check_flush(&pages[list[i]], 0, 0);
}

static inline void
codegen_rsb_bump_epoch(void)
{
    if (++cpu_state.rsb_epoch == 0) {
        cpu_state.rsb_epoch = 1;
        memset(cpu_state.rsb, 0, sizeof(cpu_state.rsb));
    }
}

void
codegen_reset(void)
{
    int c;

    codegen_stats.cache_resets++;
    for (c = 1; c < BLOCK_SIZE; c++) {
        codeblock_t *block = &codeblock[c];

        if (block->valid)
            delete_block(block);
    }

    memset(&codeblock[1], 0, (BLOCK_SIZE - 1) * sizeof(codeblock_t));
    memset(codeblock_hash, 0, HASH_SIZE * sizeof(*codeblock_hash));
    mem_reset_page_blocks();

    block_free_list = 0;
    for (c = 1; c < BLOCK_SIZE; c++) {
        codeblock[c].valid = 0;
        block_free_list_add(&codeblock[c]);
    }
    block_dirty_list_head = block_dirty_list_tail = 0;
    dirty_list_size                               = 0;

    cpu_state.last_block_nr = 0;
    cpu_state.last_exit_idx = 0;
    cpu_state.rsb_top       = 0;
    cpu_state.rsb_epoch     = 1;
    cpu_state.rsb_pending_caller = NULL;
    memset(cpu_state.rsb, 0, sizeof(cpu_state.rsb));
    codegen_active_links    = 0;
    codegen_routed_exits    = 0;
    codegen_code_write_pending = 0;
    cpu_state.exit_request &= ~EXIT_STATUS_CWP;
    code_write_page_count      = 0;
    code_write_overflow        = 0;
}

void
dump_block(void)
{
#if 0
    codeblock_t *block = pages[0x119000 >> 12].block;

    pclog("dump_block:\n");
    while (block) {
        uint32_t start_pc = (block->pc & 0xffc) | (block->phys & ~0xfff);
        uint32_t end_pc = (block->endpc & 0xffc) | (block->phys & ~0xfff);

        pclog(" %p : %08x-%08x  %08x-%08x %p %p\n", (void *)block, start_pc, end_pc,  block->pc, block->endpc, (void *)block->prev, (void *)block->next);

        if (!block->pc)
            fatal("Dead PC=0\n");

        block = block->next;
    }

    pclog("dump_block done\n");*/
#endif
}

static void
add_to_block_list(codeblock_t *block)
{
    uint32_t block_prev_nr = pages[block->phys >> 12].block;
    uint32_t block_nr      = get_block_nr(block);

#ifndef RELEASE_BUILD
    if (!block->page_mask)
        fatal("add_to_block_list - mask = 0 %" PRIx64 " %" PRIx64 "\n", block->page_mask, block->page_mask2);
#endif

    if (block_prev_nr) {
        block->next                    = block_prev_nr;
        codeblock[block_prev_nr].prev  = block_nr;
        pages[block->phys >> 12].block = block_nr;
    } else {
        block->next                    = BLOCK_INVALID;
        pages[block->phys >> 12].block = block_nr;
    }

    if (block->next) {
#ifndef RELEASE_BUILD
        if (!codeblock[block->next].valid)
            fatal("!block->next->valid %p %p %x %x\n", (void *) &codeblock[block->next], (void *) codeblock, block_current, block_pos);
#endif
    }

    if (block->page_mask2) {
        block->flags |= CODEBLOCK_HAS_PAGE2;

        block_prev_nr = pages[block->phys_2 >> 12].block_2;

        if (block_prev_nr) {
            block->next_2                      = block_prev_nr;
            codeblock[block_prev_nr].prev_2    = block_nr;
            pages[block->phys_2 >> 12].block_2 = block_nr;
        } else {
            block->next_2                      = BLOCK_INVALID;
            pages[block->phys_2 >> 12].block_2 = block_nr;
        }
    }
}

static void
remove_from_block_list(codeblock_t *block, UNUSED(uint32_t pc))
{
    if (!block->page_mask)
        return;
#ifndef RELEASE_BUILD
    if (block->flags & CODEBLOCK_IN_DIRTY_LIST)
        fatal("remove_from_block_list: in dirty list\n");
#endif
    if (block->prev) {
        codeblock[block->prev].next = block->next;
        if (block->next)
            codeblock[block->next].prev = block->prev;
    } else {
        pages[block->phys >> 12].block = block->next;
        if (block->next)
            codeblock[block->next].prev = BLOCK_INVALID;
        else
            mem_flush_write_page(block->phys, 0);
    }

    if (!(block->flags & CODEBLOCK_HAS_PAGE2)) {
#ifndef RELEASE_BUILD
        if (block->prev_2 || block->next_2)
            fatal("Invalid block_2 %x %p %08x\n", block->flags, block, block->phys);
#endif
        return;
    }
    block->flags &= ~CODEBLOCK_HAS_PAGE2;

    if (block->prev_2) {
        codeblock[block->prev_2].next_2 = block->next_2;
        if (block->next_2)
            codeblock[block->next_2].prev_2 = block->prev_2;
    } else {
        pages[block->phys_2 >> 12].block_2 = block->next_2;
        if (block->next_2)
            codeblock[block->next_2].prev_2 = BLOCK_INVALID;
        else
            mem_flush_write_page(block->phys_2, 0);
    }
}

static inline codeblock_link_t *
get_link_by_id(uint32_t link_id)
{
    if (link_id == LINK_NONE)
        return NULL;
    uint32_t val = link_id - 1;
    uint32_t block_nr = val >> 1;
    int exit_idx = val & 1;
    return &codeblock[block_nr].links[exit_idx];
}

static inline uint32_t
encode_link_id(uint32_t block_nr, int exit_idx)
{
    return ((block_nr << 1) | (exit_idx & 1)) + 1;
}

static void
codegen_remove_from_incoming_list(codeblock_t *dst_block, uint32_t src_block_nr, int exit_idx)
{
    codeblock_t *src_block = &codeblock[src_block_nr];
    codeblock_link_t *link = &src_block->links[exit_idx];
    uint32_t link_id = encode_link_id(src_block_nr, exit_idx);

    if (link->prev_link != LINK_NONE) {
        codeblock_link_t *prev = get_link_by_id(link->prev_link);
        if (prev)
            prev->next_link = link->next_link;
    } else {
        if (dst_block->first_incoming_link == link_id)
            dst_block->first_incoming_link = link->next_link;
    }

    if (link->next_link != LINK_NONE) {
        codeblock_link_t *next = get_link_by_id(link->next_link);
        if (next)
            next->prev_link = link->prev_link;
    }

    link->prev_link = LINK_NONE;
    link->next_link = LINK_NONE;
}

uint32_t codegen_link_mask  = LINK_DEFAULT;
uint32_t codegen_link_limit = 0;
static uint32_t codegen_link_count   = 0;
static int      codegen_link_env_read = 0;

static void
codegen_link_read_env(void)
{
    const char *s;

    codegen_link_env_read = 1;
    if ((s = getenv("BOX86_LINK_MASK")) != NULL && *s)
        codegen_link_mask = (uint32_t) strtoul(s, NULL, 0);
    if ((s = getenv("BOX86_LINK_LIMIT")) != NULL && *s)
        codegen_link_limit = (uint32_t) strtoul(s, NULL, 0);
    if (codegen_link_mask != LINK_DEFAULT || codegen_link_limit)
        pclog("Block linking policy: mask=0x%x limit=%u\n", codegen_link_mask, codegen_link_limit);
}

void
codegen_rsb_complete_pending(codeblock_t *dst_block)
{
    codeblock_t *caller = (codeblock_t *) cpu_state.rsb_pending_caller;
    uint32_t     seq    = cpu_state.rsb_pending_seq;
    uint32_t     ret_pc = cpu_state.rsb_pending_pc;

    cpu_state.rsb_pending_caller = NULL;
    if (!caller || !dst_block || !caller->valid || caller->gen_seq != seq)
        return;
    if (!(dst_block->flags & CODEBLOCK_WAS_RECOMPILED) || !dst_block->data ||
        (dst_block->flags & CODEBLOCK_IN_DIRTY_LIST))
        return;
    if ((dst_block->pc - dst_block->_cs) != ret_pc)
        return;
    if (!codegen_link_env_read)
        codegen_link_read_env();
    if (!(codegen_link_mask & LINK_RET) || codegen_link_limit)
        return;
    int pmode = (dst_block->status & CPU_STATUS_PMODE) && !(dst_block->status & CPU_STATUS_V86);
    if (!(codegen_link_mask & (pmode ? LINK_PMODE : LINK_REAL)))
        return;
    if ((codegen_link_mask & LINK_NO_FPU) && (dst_block->flags & CODEBLOCK_HAS_FPU))
        return;
    if ((dst_block->page_mask2 != 0) &&
        (!(dst_block->flags & CODEBLOCK_BYTE_MASK) || !dst_block->dirty_mask2 ||
         (dst_block->phys_2 == (uint32_t) -1) ||
         ((dst_block->phys ^ dst_block->phys_2) & ~0xfffu)))
        return;

    caller->call_ret_host   = &dst_block->data[dst_block->checked_entry_pos];
    caller->call_ret_cs     = dst_block->_cs;
    caller->call_ret_status = dst_block->status;
    caller->call_ret_cpl    = (uint8_t) ((cpu_state.seg_cs.access >> 5) & 3);
    caller->call_ret_epoch  = cpu_state.rsb_epoch;
}

_Static_assert(BLOCK_SIZE <= (1u << 30), "link ID encoding requires BLOCK_SIZE <= 2^30");

/* Returns non-zero if the policy permits linking this exit to dst_block. */
static int
codegen_link_allowed(const codeblock_t *src_block, const codeblock_t *dst_block)
{
    uint32_t mask = codegen_link_mask;
    uint32_t kind;
    int      pmode;

    if (src_block->exit_type == BLOCK_EXIT_DIRECT_1 || src_block->exit_type == BLOCK_EXIT_INDIRECT)
        kind = LINK_JMP;
    else if (src_block->exit_type == BLOCK_EXIT_RET)
        kind = LINK_RET;
    else if (src_block->exit_cond < COND_JCXZ_16)
        kind = LINK_JCC;
    else
        kind = LINK_LOOP;
    if (!(mask & kind))
        return 0;

    pmode = (src_block->status & CPU_STATUS_PMODE) && !(src_block->status & CPU_STATUS_V86);
    if (!(mask & (pmode ? LINK_PMODE : LINK_REAL)))
        return 0;

    if ((mask & LINK_SAME_PAGE) &&
        (((src_block->phys >> 12) != (dst_block->phys >> 12)) ||
         ((src_block->pc >> 12) != (dst_block->pc >> 12))))
        return 0;
    if ((mask & LINK_NO_FPU) && ((src_block->flags | dst_block->flags) & CODEBLOCK_HAS_FPU))
        return 0;
    /* A monotonic CPU_STATUS_MASK bit set in src_block permits src_block to run even when that
       condition is active at runtime; linking to a dst_block compiled without it would bypass
       dispatcher revalidation and drop UOP_FP_ENTER or IREG_ST_i64 maintenance. */
    if ((src_block->status & ~dst_block->status) & (CPU_STATUS_FPU_DISABLED | CPU_STATUS_FPU_UINT64))
        return 0;

    if (!codegen_static_top_link_ready(src_block, dst_block))
        return 0;

    /* A block spanning two 4KB pages requires physical address translation and
       dirty checks on its second page in exec386_dynarec_dyn. Allow direct links
       for same-4KB-page CODEBLOCK_BYTE_MASK blocks whose second 64B line shares
       the same physical page and SMC dirty tracking. */
    if ((dst_block->page_mask2 != 0) &&
        (!(dst_block->flags & CODEBLOCK_BYTE_MASK) || !dst_block->dirty_mask2 ||
         (dst_block->phys_2 == (uint32_t) -1) ||
         ((dst_block->phys ^ dst_block->phys_2) & ~0xfffu)))
        return 0;

    return 1;
}

static inline void
patch_u32(uint32_t *ptr, uint32_t val)
{
#if defined(__APPLE__) && defined(__aarch64__)
    if (__builtin_available(macOS 11.0, *))
        pthread_jit_write_protect_np(0);
#endif
    memcpy(ptr, &val, sizeof(val));
#if defined(__loongarch_lp64) || defined(__aarch64__) || defined(_M_ARM64)
    __builtin___clear_cache((char *) ptr, (char *) ptr + sizeof(val));
#endif
#if defined(__APPLE__) && defined(__aarch64__)
    if (__builtin_available(macOS 11.0, *))
        pthread_jit_write_protect_np(1);
#endif
}

static inline void
patch_jmp_disp(uint32_t *jmp_disp_ptr, const void *target)
{
    intptr_t delta = (intptr_t) ((const uint8_t *) target - ((const uint8_t *) jmp_disp_ptr + 4));
    if (delta < INT32_MIN || delta > INT32_MAX)
        fatal("patch_jmp_disp: delta %" PRIiPTR " out of 32-bit range\n", delta);
    patch_u32(jmp_disp_ptr, (uint32_t) delta);
}

static inline void
patch_link_ret_pc(codeblock_link_t *link, uint32_t target_pc)
{
    link->target_pc = target_pc;
    if (link->target_pc_imm_ptr)
        patch_u32(link->target_pc_imm_ptr, target_pc);
}

static inline void
patch_ret_miss_target(codeblock_t *block)
{
    if (!block || !codegen_exit_is_ic2(block->exit_type) || !block->ret_miss_disp_off ||
        !block->links[1].target_pc_imm_ptr)
        return;

    uint32_t *miss_disp = (uint32_t *) ((uint8_t *) block->links[1].target_pc_imm_ptr + block->ret_miss_disp_off);
    const void *target = NULL;
    if (block->links[0].target_block == BLOCK_INVALID && block->links[0].unlinked_target)
        target = block->links[0].unlinked_target;
    else if (block->links[1].target_block == BLOCK_INVALID && block->links[1].unlinked_target)
        target = block->links[1].unlinked_target;
    else if (block->exit_type == BLOCK_EXIT_RET && (codegen_link_mask & LINK_RET) &&
             !codegen_link_limit && codegen_ret_rsb_stub)
        target = codegen_ret_rsb_stub;
    else if (codegen_dispatch_stub)
        target = codegen_dispatch_stub;
    else if (block->links[1].unlinked_target)
        target = block->links[1].unlinked_target;

    if (target) {
        intptr_t delta = (intptr_t) ((const uint8_t *) target - ((const uint8_t *) miss_disp + 4));
        if (delta >= INT32_MIN && delta <= INT32_MAX)
            patch_jmp_disp(miss_disp, target);
    }
}

/* Restore every patched exit to its unlinked stub, keeping the stubs so exits can
   be relinked later (unlike codegen_unlink_block, which is for dead blocks). */
void
codegen_unpatch_all_links(void)
{
#ifndef RELEASE_BUILD
    /* Debug validation: ensure codegen_active_links matches actual active link count */
    uint32_t counted_links = 0;
    for (int c = 0; c < BLOCK_SIZE; c++) {
        if (!codeblock[c].valid)
            continue;
        for (int i = 0; i < CODEBLOCK_MAX_EXITS; i++) {
            if (codeblock[c].links[i].target_block != BLOCK_INVALID)
                counted_links++;
        }
    }
    assert(counted_links == codegen_active_links);
#endif

    codegen_rsb_bump_epoch();

    if (codegen_active_links == 0 && codegen_routed_exits == 0)
        return;

    for (int c = 0; c < BLOCK_SIZE; c++) {
        codeblock_t *block = &codeblock[c];

        if (!block->valid)
            continue;
        for (int i = 0; i < CODEBLOCK_MAX_EXITS; i++) {
            codeblock_link_t *link = &block->links[i];

            if (!codegen_exit_is_ic2(block->exit_type) && link->dispatch_jmp_disp_ptr)
                patch_u32(link->dispatch_jmp_disp_ptr, 0);

            if (link->target_block == BLOCK_INVALID)
                continue;
            if (link->jmp_disp_ptr && link->unlinked_target)
                patch_jmp_disp(link->jmp_disp_ptr, link->unlinked_target);
            link->target_block = BLOCK_INVALID;
            if (codegen_exit_is_ic2(block->exit_type))
                patch_link_ret_pc(link, BLOCK_PC_INVALID);
            link->prev_link    = LINK_NONE;
            link->next_link    = LINK_NONE;
        }
        if (codegen_exit_is_ic2(block->exit_type))
            patch_ret_miss_target(block);
        block->first_incoming_link = LINK_NONE;
    }
    codegen_active_links    = 0;
    codegen_routed_exits    = 0;
    cpu_state.last_block_nr = 0;
}

void
codegen_link_set_policy(uint32_t mask, uint32_t limit)
{
    codegen_link_env_read = 1;
    codegen_link_mask     = mask;
    codegen_link_limit    = limit;
    codegen_link_count    = 0;
    codegen_unpatch_all_links();
}

void
codegen_route_exit_to_dispatch(codeblock_t *src_block, int exit_idx)
{
    if (!codegen_dispatch_stub || !codegen_link_mask || codegen_verify_active ||
        !src_block || !src_block->valid || exit_idx < 0 || exit_idx >= CODEBLOCK_MAX_EXITS ||
        (src_block->flags & CODEBLOCK_IN_DIRTY_LIST))
        return;

    if (!codegen_link_env_read)
        codegen_link_read_env();
    if (!codegen_link_mask)
        return;
    if (codegen_link_limit && codegen_link_count >= codegen_link_limit)
        return;

    if (codegen_exit_is_ic2(src_block->exit_type)) {
        uint32_t kind = (src_block->exit_type == BLOCK_EXIT_RET) ? LINK_RET : LINK_JMP;
        if (!(codegen_link_mask & kind) || !src_block->ret_miss_disp_off ||
            !src_block->links[1].target_pc_imm_ptr)
            return;
        const void *miss_stub = (src_block->exit_type == BLOCK_EXIT_RET &&
                                 !codegen_link_limit && codegen_ret_rsb_stub)
                                    ? codegen_ret_rsb_stub
                                    : codegen_dispatch_stub;
        uint32_t *miss_disp = (uint32_t *) ((uint8_t *) src_block->links[1].target_pc_imm_ptr + src_block->ret_miss_disp_off);
        intptr_t  delta     = (intptr_t) ((const uint8_t *) miss_stub - ((const uint8_t *) miss_disp + 4));
        if (delta >= INT32_MIN && delta <= INT32_MAX) {
            patch_jmp_disp(miss_disp, miss_stub);
            codegen_routed_exits++;
        }
        return;
    }

    codeblock_link_t *link = &src_block->links[exit_idx];
    if (!link->jmp_disp_ptr || !link->unlinked_target || !link->dispatch_jmp_disp_ptr ||
        link->target_block != BLOCK_INVALID)
        return;

    intptr_t delta = (intptr_t) ((const uint8_t *) codegen_dispatch_stub - ((const uint8_t *) link->dispatch_jmp_disp_ptr + 4));
    if (delta < INT32_MIN || delta > INT32_MAX)
        return;

    patch_jmp_disp(link->dispatch_jmp_disp_ptr, codegen_dispatch_stub);
    codegen_routed_exits++;
}

void
codegen_link_exit(codeblock_t *src_block, int exit_idx, codeblock_t *dst_block)
{
    if (!src_block || !dst_block || exit_idx < 0 || exit_idx >= CODEBLOCK_MAX_EXITS)
        return;

    if (!codegen_link_env_read)
        codegen_link_read_env();

    codeblock_link_t *link = &src_block->links[exit_idx];

    /* If the exit was never emitted or does not support patching, do nothing. */
    if (!link->jmp_disp_ptr || !link->unlinked_target)
        return;

    /* If destination is not compiled yet or direct entry point is invalid, do nothing. */
    if (!(dst_block->flags & CODEBLOCK_WAS_RECOMPILED) || !dst_block->data)
        return;

    /* Runtime policy (mask / limit). */
    if (!codegen_link_allowed(src_block, dst_block))
        return;
    if (codegen_link_limit) {
        if (codegen_link_count >= codegen_link_limit)
            return;
        codegen_link_count++;
        if (codegen_link_count == codegen_link_limit) {
            pclog("Block link #%u (last allowed): block %p pc=%08x exit %d -> block %p pc=%08x (cs=%08x status=%04x)\n",
                  codegen_link_count, (void *) src_block, src_block->pc, exit_idx,
                  (void *) dst_block, dst_block->pc, src_block->_cs, (unsigned) src_block->status);
        }
    }

    /* Compute target host code address. */
    uint8_t *target_code = &dst_block->data[codegen_link_entry_pos(src_block, dst_block)];

    /* Refuse link if rel32 displacement exceeds int32_t range. */
    intptr_t delta = (intptr_t) ((const uint8_t *) target_code - ((const uint8_t *) link->jmp_disp_ptr + 4));
    if (delta < INT32_MIN || delta > INT32_MAX)
        return;

    /* If already linked to a block, remove it from old destination's list first. */
    if (link->target_block != BLOCK_INVALID) {
        codeblock_t *old_dst = &codeblock[link->target_block];
        codegen_remove_from_incoming_list(old_dst, get_block_nr(src_block), exit_idx);
        link->target_block = BLOCK_INVALID;
        if (codegen_active_links > 0)
            codegen_active_links--;
        codegen_stats.links_retargeted++;
    } else {
        codegen_stats.links_created++;
    }

    /* Patch displacement: rel32 relative to end of the 5-byte JMP instruction. */
    patch_jmp_disp(link->jmp_disp_ptr, target_code);

    /* Record target block. */
    uint32_t src_block_nr = get_block_nr(src_block);
    link->target_block = get_block_nr(dst_block);
    if (codegen_exit_is_ic2(src_block->exit_type)) {
        uint32_t ret_pc = dst_block->pc - dst_block->_cs;
        patch_link_ret_pc(link, ret_pc);
        patch_ret_miss_target(src_block);
    }
    codegen_active_links++;

    /* Insert link into destination block's incoming link list. */
    uint32_t link_id = encode_link_id(src_block_nr, exit_idx);
    link->prev_link = LINK_NONE;
    link->next_link = dst_block->first_incoming_link;
    if (dst_block->first_incoming_link != LINK_NONE) {
        codeblock_link_t *first = get_link_by_id(dst_block->first_incoming_link);
        if (first)
            first->prev_link = link_id;
    }
    dst_block->first_incoming_link = link_id;
}

void
codegen_unlink_block(codeblock_t *block)
{
    if (!block)
        return;

    if (cpu_state.last_block_nr == get_block_nr(block))
        cpu_state.last_block_nr = 0;

    codegen_rsb_bump_epoch();
    block->call_ret_host  = NULL;
    block->call_ret_epoch = 0;

    /* 1. Unpatch all incoming links pointing to this block back to their unlinked targets. */
    while (block->first_incoming_link != LINK_NONE) {
        uint32_t link_id = block->first_incoming_link;
        uint32_t val = link_id - 1;
        uint32_t pred_block_nr = val >> 1;
        int pred_exit_idx = val & 1;
        codeblock_t *pred_block = &codeblock[pred_block_nr];
        codeblock_link_t *link = &pred_block->links[pred_exit_idx];

        if (link->jmp_disp_ptr && link->unlinked_target) {
            patch_jmp_disp(link->jmp_disp_ptr, link->unlinked_target);
        }
        link->target_block = BLOCK_INVALID;
        if (codegen_exit_is_ic2(pred_block->exit_type)) {
            patch_link_ret_pc(link, BLOCK_PC_INVALID);
            patch_ret_miss_target(pred_block);
        }
        if (codegen_active_links > 0)
            codegen_active_links--;
        codegen_stats.unlinks++;

        block->first_incoming_link = link->next_link;
        link->prev_link = LINK_NONE;
        link->next_link = LINK_NONE;
    }

    /* 2. Remove all outgoing links from their destinations' incoming lists. */
    for (int i = 0; i < CODEBLOCK_MAX_EXITS; i++) {
        if (block->links[i].target_block != BLOCK_INVALID) {
            codeblock_t *dst_block = &codeblock[block->links[i].target_block];
            codegen_remove_from_incoming_list(dst_block, get_block_nr(block), i);
            block->links[i].target_block = BLOCK_INVALID;
            if (codegen_active_links > 0)
                codegen_active_links--;
            codegen_stats.unlinks++;
        }
        if (block->links[i].jmp_disp_ptr && block->links[i].unlinked_target) {
            patch_jmp_disp(block->links[i].jmp_disp_ptr, block->links[i].unlinked_target);
        }
        block->links[i].jmp_disp_ptr      = NULL;
        block->links[i].target_pc_imm_ptr = NULL;
        block->links[i].unlinked_target   = NULL;
        block->links[i].target_pc         = BLOCK_PC_INVALID;
        block->links[i].prev_link         = LINK_NONE;
        block->links[i].next_link         = LINK_NONE;
    }
    block->ret_miss_disp_off = 0;
    block->exit_type         = BLOCK_EXIT_NONE;
    block->exit_cond         = 0;
}

static void
invalidate_block(codeblock_t *block)
{
    uint32_t old_pc = block->pc;

#ifndef RELEASE_BUILD
    if (block->flags & CODEBLOCK_IN_DIRTY_LIST)
        fatal("invalidate_block: already in dirty list\n");
    if (!block->valid)
        fatal("Invalidating deleted block\n");
#endif
    codegen_unlink_block(block);
    remove_from_block_list(block, old_pc);
    block_dirty_list_add(block);
    if (block->head_mem_block)
        codegen_allocator_free(block->head_mem_block);
    block->head_mem_block = NULL;
}

static void
delete_block(codeblock_t *block)
{
    uint32_t old_pc = block->pc;

    codegen_stats.deletes_explicit++;
    if (codegen_dump_is_active() && (block->flags & CODEBLOCK_WAS_RECOMPILED))
        codegen_dump_exec_block(block, 2);

    if (block == &codeblock[codeblock_hash[HASH(block->phys)]])
        codeblock_hash[HASH(block->phys)] = BLOCK_INVALID;

#ifndef RELEASE_BUILD
    if (!block->valid)
        fatal("Deleting deleted block\n");
#endif
    codegen_unlink_block(block);
    block->valid = 0;

    codeblock_tree_delete(block);
    if (block->flags & CODEBLOCK_IN_DIRTY_LIST)
        block_dirty_list_remove(block);
    else
        remove_from_block_list(block, old_pc);
    if (block->head_mem_block)
        codegen_allocator_free(block->head_mem_block);
    block->head_mem_block = NULL;
    block_free_list_add(block);
}

static void
delete_dirty_block(codeblock_t *block)
{
    codegen_stats.deletes_smc++;
    if (codegen_dump_is_active() && (block->flags & CODEBLOCK_WAS_RECOMPILED))
        codegen_dump_exec_block(block, 1);

    if (block == &codeblock[codeblock_hash[HASH(block->phys)]])
        codeblock_hash[HASH(block->phys)] = BLOCK_INVALID;

#ifndef RELEASE_BUILD
    if (!block->valid)
        fatal("Deleting deleted block\n");
#endif
    codegen_unlink_block(block);
    block->valid = 0;

    codeblock_tree_delete(block);
    block_free_list_add(block);
}

void
codegen_delete_block(codeblock_t *block)
{
    if (block->valid)
        delete_block(block);
}

void
codegen_delete_random_block(int required_mem_block)
{
    static uint32_t evict_probe   = 0;
    uint32_t        block_nr      = evict_probe & BLOCK_MASK;
    uint32_t        best_block_nr = 0;
    uint64_t        best_score    = UINT64_MAX;
    int             seen          = 0;

    for (uint32_t step = 0; step < BLOCK_SIZE; step++) {
        if (block_nr && block_nr != (uint32_t) block_current) {
            codeblock_t *block = &codeblock[block_nr];

            if (block->valid && (!required_mem_block || block->head_mem_block)) {
                uint64_t link_weight = ((block->first_incoming_link != LINK_NONE) ? 2ull : 0ull)
                                     + ((block->links[0].target_block != BLOCK_INVALID) ? 1ull : 0ull)
                                     + ((block->links[1].target_block != BLOCK_INVALID) ? 1ull : 0ull);
                uint64_t score = (link_weight << 60) | (block->exec_count & ((1ull << 60) - 1ull));

                if (score == 0) {
                    best_block_nr = block_nr;
                    break;
                }
                if (score < best_score) {
                    best_score    = score;
                    best_block_nr = block_nr;
                }
                if (++seen >= 16)
                    break;
            }
        }
        block_nr = (block_nr + 1) & BLOCK_MASK;
    }

    if (best_block_nr) {
        evict_probe = (best_block_nr + 1) & BLOCK_MASK;
        codegen_stats.evictions_random++;
        delete_block(&codeblock[best_block_nr]);
    }
}

void
codegen_check_flush(page_t *page, UNUSED(uint64_t mask), UNUSED(uint32_t phys_addr))
{
    uint32_t block_nr = page->block;

    while (block_nr) {
        codeblock_t *block      = &codeblock[block_nr];
        uint32_t     next_block = block->next;

        if (*block->dirty_mask & block->page_mask) {
            if (block->flags & CODEBLOCK_BYTE_MASK)
                codegen_stats.invalidates_smc_byte++;
            else
                codegen_stats.invalidates_smc_page++;
            invalidate_block(block);
        }
#ifndef RELEASE_BUILD
        if (block_nr == next_block)
            fatal("Broken 1\n");
#endif
        block_nr = next_block;
    }

    block_nr = page->block_2;

    while (block_nr) {
        codeblock_t *block      = &codeblock[block_nr];
        uint32_t     next_block = block->next_2;

        if (*block->dirty_mask2 & block->page_mask2) {
            if (block->flags & CODEBLOCK_BYTE_MASK)
                codegen_stats.invalidates_smc_byte++;
            else
                codegen_stats.invalidates_smc_page++;
            invalidate_block(block);
        }
#ifndef RELEASE_BUILD
        if (block_nr == next_block)
            fatal("Broken 2\n");
#endif
        block_nr = next_block;
    }

    page->code_present_mask &= ~page->dirty_mask;
    page->dirty_mask = 0;

    for (uint8_t c = 0; c < 64; c++) {
        page->byte_code_present_mask[c] &= ~page->byte_dirty_mask[c];
        page->byte_dirty_mask[c] = 0;
    }
    if (page_in_evict_list(page))
        page_remove_from_evict_list(page);
}

void
codegen_block_init(uint32_t phys_addr)
{
    codeblock_t *block;
    page_t      *page = &pages[phys_addr >> 12];

    codegen_stats.compiles_fresh++;
    if (!page->block)
        mem_flush_write_page(phys_addr, cs + cpu_state.pc);
    block = block_free_list_get();
#ifndef RELEASE_BUILD
    if (!block)
        fatal("codegen_block_init: block_free_list_get() returned NULL\n");
#endif
    block_current = get_block_nr(block);

    block_num                 = HASH(phys_addr);
    codeblock_hash[block_num] = block_current;

    block->valid       = 1;
    block->ins         = 0;
    block->pc          = cs + cpu_state.pc;
    block->_cs         = cs;
    block->phys        = phys_addr;
    /* State initialization for delayed NO_IMMEDIATES policy. */
    block->dirty_list_recompile_hits = 0;
    /* Zero epoch so the first dirty-list hit starts a new burst. */
    block->dirty_list_last_epoch     = 0;
    block->dirty_mask  = &page->dirty_mask;
    block->dirty_mask2 = NULL;
    block->next = block->prev = BLOCK_INVALID;
    block->next_2 = block->prev_2 = BLOCK_INVALID;
    block->page_mask = block->page_mask2 = 0;
    block->flags                         = CODEBLOCK_STATIC_TOP;
    block->status                        = cpu_cur_status;

    recomp_page = block->phys & ~0xfff;
    codeblock_tree_add(block);
}

static ir_data_t *ir_data;

ir_data_t *
codegen_get_ir_data(void)
{
    return ir_data;
}

void
codegen_block_start_recompile(codeblock_t *block)
{
    page_t *page = &pages[block->phys >> 12];

    if (!page->block)
        mem_flush_write_page(block->phys, cs + cpu_state.pc);

    block_num     = HASH(block->phys);
    block_current = get_block_nr(block); // block->pnt;

#ifndef RELEASE_BUILD
    if (block->pc != cs + cpu_state.pc || (block->flags & CODEBLOCK_WAS_RECOMPILED))
        fatal("Recompile to used block!\n");
#endif

    if (codegen_dump_is_active() && (block->flags & CODEBLOCK_WAS_RECOMPILED))
        codegen_dump_exec_block(block, 1);

    codegen_unlink_block(block);
    block->flags &= ~CODEBLOCK_STATIC_EXIT_TOP;
    block->direct_entry_pos  = BLOCK_START;
    block->checked_entry_pos = BLOCK_START;
    block->exit_type         = BLOCK_EXIT_NONE;
    block->exit_cond         = 0;
    block->exit_top          = 0;
    block->exec_count        = 0;
    block->host_tsc_total    = 0;
    block->host_tsc_callouts = 0;
    block->compile_seq       = 0;
    block->call_ret_host     = NULL;
    block->call_ret_epoch    = 0;
    {
        static uint32_t codegen_gen_seq_counter = 0;
        if (++codegen_gen_seq_counter == 0)
            codegen_gen_seq_counter = 1;
        block->gen_seq = codegen_gen_seq_counter;
    }
    codegen_ss_loaded        = 0;

    if (block->head_mem_block) {
        codegen_allocator_free(block->head_mem_block);
        block->head_mem_block = NULL;
    }
    block->data = NULL;

    /* Preserve monotonic CPU_STATUS_MASK superset bits captured at codegen_block_init
       so toggling states (e.g. FPU_UINT64 / FPU_DISABLED) cannot downgrade the block. */
    block->status = cpu_cur_status | (block->status & CPU_STATUS_MASK);

    block->page_mask = block->page_mask2 = 0;
    block->ins                           = 0;

    cpu_block_end = 0;

    last_op32   = -1;
    last_ea_seg = NULL;
    last_ssegs  = -1;

    codegen_block_cycles = 0;
    codegen_timing_block_start();

    codegen_block_ins      = 0;
    codegen_block_full_ins = 0;

    recomp_page = block->phys & ~0xfff;

    codegen_flags_changed  = 0;
    codegen_last_flags_op  = FLAGS_INVALID;
    codegen_fpu_entered    = !(block->status & CPU_STATUS_FPU_DISABLED);
    codegen_mmx_entered    = 0;
    codegen_fpu_has_uint64 = (block->status & CPU_STATUS_FPU_UINT64) != 0;
    codegen_fpu_top_unpredictable = 0;
    codegen_fpu_wait_used = 0;

    codegen_fpu_loaded_iq[0] = codegen_fpu_loaded_iq[1] = codegen_fpu_loaded_iq[2] = codegen_fpu_loaded_iq[3] = codegen_fpu_loaded_iq[4] = codegen_fpu_loaded_iq[5] = codegen_fpu_loaded_iq[6] = codegen_fpu_loaded_iq[7] = 0;

    cpu_state.seg_ds.checked = cpu_state.seg_es.checked = cpu_state.seg_fs.checked = cpu_state.seg_gs.checked = (cr0 & 1) ? 0 : (SEG_CHECKED_READ | SEG_CHECKED_WRITE);

    block->TOP = cpu_state.TOP & 7;
    block->flags |= CODEBLOCK_WAS_RECOMPILED;
    block->entry_flags_kill     = 0;
    block->entry_flags_kill_len = 0;

    codegen_flat_ds = (block->status & CPU_STATUS_PMODE) && !(block->status & (CPU_STATUS_V86 | CPU_STATUS_NOTFLATDS));
    codegen_flat_ss = (block->status & CPU_STATUS_PMODE) && !(block->status & (CPU_STATUS_V86 | CPU_STATUS_NOTFLATSS));

    if (block->flags & CODEBLOCK_BYTE_MASK) {
        block->dirty_mask  = &page->byte_dirty_mask[(block->phys >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK];
        block->dirty_mask2 = NULL;
    }

    ir_data        = codegen_ir_init();
    ir_data->block = block;
    codegen_reg_reset();
    codegen_accumulate_reset();
    codegen_generate_reset();
}

void
codegen_block_remove(void)
{
    codeblock_t *block = &codeblock[block_current];

    codegen_stats.compiles_aborted++;
    delete_block(block);

    recomp_page = -1;
}

void
codegen_block_generate_end_mask_recompile(void)
{
    codeblock_t *block = &codeblock[block_current];
    page_t      *p;

    p = &pages[block->phys >> 12];
    if (block->flags & CODEBLOCK_BYTE_MASK) {
        int offset = (block->phys >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK;

        p->byte_code_present_mask[offset] |= block->page_mask;
    } else
        p->code_present_mask |= block->page_mask;

    if ((*(block->dirty_mask) & block->page_mask) && !page_in_evict_list(p))
        page_add_to_evict_list(p);

    block->phys_2 = -1;
    block->next_2 = block->prev_2 = BLOCK_INVALID;
    if (block->page_mask2) {
        block->phys_2 = get_phys_noabrt(codegen_endpc);
        if (block->phys_2 != -1) {
            page_t *page_2 = &pages[block->phys_2 >> 12];

            if (block->flags & CODEBLOCK_BYTE_MASK) {
                int offset = (block->phys_2 >> PAGE_BYTE_MASK_SHIFT) & PAGE_BYTE_MASK_OFFSET_MASK;

                page_2->byte_code_present_mask[offset] |= block->page_mask2;
                block->dirty_mask2 = &page_2->byte_dirty_mask[offset];
            } else {
                page_2->code_present_mask |= block->page_mask2;
                block->dirty_mask2 = &page_2->dirty_mask;
            }
            if (((*block->dirty_mask2) & block->page_mask2) && !page_in_evict_list(page_2))
                page_add_to_evict_list(page_2);

            if (!pages[block->phys_2 >> 12].block_2)
                mem_flush_write_page(block->phys_2, codegen_endpc);

#ifndef RELEASE_BUILD
            if (!block->page_mask2)
                fatal("!page_mask2\n");
            if (block->next_2) {
                if (!codeblock[block->next_2].valid)
                    fatal("!block->next_2->valid %p\n", (void *) &codeblock[block->next_2]);
            }
#endif
        } else {
            /*Second page not present. page_mask2 is most likely set only because
              the recompiler didn't know how long the last instruction was, so
              clear it*/
            block->page_mask2 = 0;
        }
    }

    recomp_page = -1;
}

void
codegen_block_generate_end_mask_mark(void)
{
    codeblock_t *block = &codeblock[block_current];
    uint32_t     start_pc;
    uint32_t     end_pc;
    page_t      *p;

#ifndef RELEASE_BUILD
    if (block->flags & CODEBLOCK_BYTE_MASK)
        fatal("codegen_block_generate_end_mask2() - BYTE_MASK\n");
#endif

    block->page_mask = 0;
    start_pc         = (block->pc & 0xfff) & ~63;
    if ((block->pc ^ codegen_endpc) & ~0xfff)
        end_pc = 0xfff & ~63;
    else
        end_pc = (codegen_endpc & 0xfff) & ~63;
    if (end_pc < start_pc)
        end_pc = 0xfff;
    start_pc >>= PAGE_MASK_SHIFT;
    end_pc >>= PAGE_MASK_SHIFT;

    for (; start_pc <= end_pc; start_pc++) {
        block->page_mask |= ((uint64_t) 1 << start_pc);
    }

    p = &pages[block->phys >> 12];
    p->code_present_mask |= block->page_mask;
    if ((p->dirty_mask & block->page_mask) && !page_in_evict_list(p))
        page_add_to_evict_list(p);

    block->phys_2     = -1;
    block->page_mask2 = 0;
    block->next_2 = block->prev_2 = BLOCK_INVALID;
    if ((block->pc ^ codegen_endpc) & ~0xfff) {
        block->phys_2 = get_phys_noabrt(codegen_endpc);
        if (block->phys_2 != -1) {
            page_t *page_2 = &pages[block->phys_2 >> 12];

            start_pc = 0;
            end_pc   = (codegen_endpc & 0xfff) >> PAGE_MASK_SHIFT;
            for (; start_pc <= end_pc; start_pc++)
                block->page_mask2 |= ((uint64_t) 1 << start_pc);

            page_2->code_present_mask |= block->page_mask2;
            if ((page_2->dirty_mask & block->page_mask2) && !page_in_evict_list(page_2))
                page_add_to_evict_list(page_2);

            if (!pages[block->phys_2 >> 12].block_2)
                mem_flush_write_page(block->phys_2, codegen_endpc);

#ifndef RELEASE_BUILD
            if (!block->page_mask2)
                fatal("!page_mask2\n");
            if (block->next_2) {
                if (!codeblock[block->next_2].valid)
                    fatal("!block->next_2->valid %p\n", (void *) &codeblock[block->next_2]);
            }
#endif
            block->dirty_mask2 = &page_2->dirty_mask;
        } else {
            /*Second page not present. page_mask2 is most likely set only because
              the recompiler didn't know how long the last instruction was, so
              clear it*/
            block->page_mask2 = 0;
        }
    }

    recomp_page = -1;
}

void
codegen_block_end(void)
{
    codeblock_t *block = &codeblock[block_current];

    codegen_block_generate_end_mask_mark();
    add_to_block_list(block);
    if (codegen_trigger.armed)
        codegen_trigger_check_block(block);
}

void
codegen_block_end_recompile(codeblock_t *block)
{
    codegen_timing_block_end();
    codegen_accumulate(ir_data, ACCREG_cycles, -codegen_block_cycles);

    if (block->flags & CODEBLOCK_IN_DIRTY_LIST)
        block_dirty_list_remove(block);
    else
        remove_from_block_list(block, block->pc);
    block->next = block->prev = BLOCK_INVALID;
    block->next_2 = block->prev_2 = BLOCK_INVALID;
    codegen_block_generate_end_mask_recompile();
    add_to_block_list(block);

    /* Pure integer/system blocks never emit UOP_FP_ENTER or IREG_ST_i64 ops,
       so mark them compatible with any FPU_DISABLED / FPU_UINT64 state. */
    if (!(block->flags & CODEBLOCK_HAS_FPU)) {
        block->flags &= ~(CODEBLOCK_STATIC_TOP | CODEBLOCK_STATIC_EXIT_TOP);
        block->status |= CPU_STATUS_FPU_UINT64;
        if (!codegen_fpu_wait_used)
            block->status |= CPU_STATUS_FPU_DISABLED;
    } else if ((block->flags & CODEBLOCK_STATIC_TOP) && !codegen_fpu_top_unpredictable) {
        block->exit_top = cpu_state.TOP & 7;
        block->flags |= CODEBLOCK_STATIC_EXIT_TOP;
    }

    codegen_accumulate_flush(ir_data);
    if (codegen_ss_loaded) {
        uop_STORE_PTR_IMM(ir_data, &cpu_end_block_after_ins, 2);
        codegen_ss_loaded = 0;
    }
    if (block->exit_type == BLOCK_EXIT_DIRECT_1) {
        uop_EXIT_BLOCK(ir_data, 0, block->links[0].target_pc);
    } else if (block->exit_type == BLOCK_EXIT_RET) {
        uop_EXIT_BLOCK_RET(ir_data, 0);
    } else if (block->exit_type == BLOCK_EXIT_INDIRECT) {
        uop_EXIT_BLOCK_RET(ir_data, 1);
    } else if (block->exit_type == BLOCK_EXIT_COND_2) {
        int jump_false = -1;
        int jump_false_extra = -1;

        if (block->exit_cond == COND_LOOP_16 || block->exit_cond == COND_LOOPE_16 || block->exit_cond == COND_LOOPNE_16) {
            uop_SUB_IMM(ir_data, IREG_CX, IREG_CX, 1);
        } else if (block->exit_cond == COND_LOOP_32 || block->exit_cond == COND_LOOPE_32 || block->exit_cond == COND_LOOPNE_32) {
            uop_SUB_IMM(ir_data, IREG_ECX, IREG_ECX, 1);
        }

        if (block->exit_cond < 16) {
            jump_false = codegen_cond_jump_false(ir_data, block->exit_cond);
        } else if (block->exit_cond == COND_JCXZ_16) {
            jump_false = uop_CMP_IMM_JNZ_DEST(ir_data, IREG_CX, 0);
        } else if (block->exit_cond == COND_JCXZ_32) {
            jump_false = uop_CMP_IMM_JNZ_DEST(ir_data, IREG_ECX, 0);
        } else if (block->exit_cond == COND_LOOP_16) {
            jump_false = uop_CMP_IMM_JZ_DEST(ir_data, IREG_CX, 0);
        } else if (block->exit_cond == COND_LOOP_32) {
            jump_false = uop_CMP_IMM_JZ_DEST(ir_data, IREG_ECX, 0);
        } else if (block->exit_cond == COND_LOOPE_16 || block->exit_cond == COND_LOOPE_32) {
            int is_32  = (block->exit_cond == COND_LOOPE_32);
            int cx_reg = is_32 ? IREG_ECX : IREG_CX;
            /* Evaluate ZF before any conditional jump so CALL_FUNC_RESULT barriers
               or temp register writes never sit inside a conditionally skipped path. */
            if (codegen_flags_changed && is_zf_flags_res_op(codegen_last_flags_op)) {
                jump_false       = uop_CMP_IMM_JZ_DEST(ir_data, cx_reg, 0);
                jump_false_extra = uop_CMP_IMM_JNZ_DEST(ir_data, IREG_flags_res, 0);
            } else if (codegen_flags_changed && codegen_last_flags_op == FLAGS_UNKNOWN) {
                uop_AND_IMM(ir_data, IREG_temp0_W, IREG_flags, Z_FLAG);
                jump_false       = uop_CMP_IMM_JZ_DEST(ir_data, cx_reg, 0);
                jump_false_extra = uop_CMP_IMM_JZ_DEST(ir_data, IREG_temp0_W, 0);
            } else {
                uop_CALL_FUNC_RESULT(ir_data, IREG_temp0, jit_ZF_SET);
                jump_false       = uop_CMP_IMM_JZ_DEST(ir_data, cx_reg, 0);
                jump_false_extra = uop_CMP_IMM_JZ_DEST(ir_data, IREG_temp0, 0);
            }
        } else if (block->exit_cond == COND_LOOPNE_16 || block->exit_cond == COND_LOOPNE_32) {
            int is_32  = (block->exit_cond == COND_LOOPNE_32);
            int cx_reg = is_32 ? IREG_ECX : IREG_CX;
            if (codegen_flags_changed && is_zf_flags_res_op(codegen_last_flags_op)) {
                jump_false       = uop_CMP_IMM_JZ_DEST(ir_data, cx_reg, 0);
                jump_false_extra = uop_CMP_IMM_JZ_DEST(ir_data, IREG_flags_res, 0);
            } else if (codegen_flags_changed && codegen_last_flags_op == FLAGS_UNKNOWN) {
                uop_AND_IMM(ir_data, IREG_temp0_W, IREG_flags, Z_FLAG);
                jump_false       = uop_CMP_IMM_JZ_DEST(ir_data, cx_reg, 0);
                jump_false_extra = uop_CMP_IMM_JNZ_DEST(ir_data, IREG_temp0_W, 0);
            } else {
                uop_CALL_FUNC_RESULT(ir_data, IREG_temp0, jit_ZF_SET);
                jump_false       = uop_CMP_IMM_JZ_DEST(ir_data, cx_reg, 0);
                jump_false_extra = uop_CMP_IMM_JNZ_DEST(ir_data, IREG_temp0, 0);
            }
        }

        if (jump_false == -1) {
            uop_EXIT_BLOCK(ir_data, 0, block->links[0].target_pc);
        } else {
            uop_EXIT_BLOCK(ir_data, 0, block->links[0].target_pc);
            uop_set_jump_dest(ir_data, jump_false);
            if (jump_false_extra != -1)
                uop_set_jump_dest(ir_data, jump_false_extra);
            uop_EXIT_BLOCK(ir_data, 1, block->links[1].target_pc);
        }
    }
    codegen_stats.compiles_total++;
    codegen_stats.guest_insns_compiled += (uint64_t) block->ins;
    if (codegen_endpc > block->pc)
        codegen_stats.guest_bytes_compiled += (uint64_t) (codegen_endpc - block->pc);
    codegen_ir_compile(ir_data, block);
}

void
codegen_flush(void)
{
    codegen_rsb_bump_epoch();
}

void
codegen_mark_code_present_multibyte(codeblock_t *block, uint32_t start_pc, int len)
{
    if (len) {
        uint32_t end_pc = start_pc + (len - 1);

        if (block->flags & CODEBLOCK_BYTE_MASK) {
            uint32_t start_pc_masked = start_pc & PAGE_MASK_MASK;
            uint32_t end_pc_masked   = end_pc & PAGE_MASK_MASK;

            if ((start_pc ^ block->pc) & ~0x3f) /*Starts in second page*/
            {
                for (; start_pc_masked <= end_pc_masked; start_pc_masked++)
                    block->page_mask2 |= ((uint64_t) 1 << start_pc_masked);
            } else if (((start_pc + (len - 1)) ^ block->pc) & ~0x3f) /*Crosses both pages*/
            {
                for (; start_pc_masked <= 63; start_pc_masked++)
                    block->page_mask |= ((uint64_t) 1 << start_pc_masked);
                for (start_pc_masked = 0; start_pc_masked <= end_pc_masked; start_pc_masked++)
                    block->page_mask2 |= ((uint64_t) 1 << start_pc_masked);
            } else /*First page only*/
            {
                for (; start_pc_masked <= end_pc_masked; start_pc_masked++)
                    block->page_mask |= ((uint64_t) 1 << start_pc_masked);
            }
        } else {
            uint32_t start_pc_shifted = start_pc >> PAGE_MASK_SHIFT;
            uint32_t end_pc_shifted   = end_pc >> PAGE_MASK_SHIFT;
            start_pc_shifted &= PAGE_MASK_MASK;
            end_pc_shifted &= PAGE_MASK_MASK;

            if ((start_pc ^ block->pc) & ~0xfff) /*Starts in second page*/
            {
                for (; start_pc_shifted <= end_pc_shifted; start_pc_shifted++)
                    block->page_mask2 |= ((uint64_t) 1 << start_pc_shifted);
            } else if (((start_pc + (len - 1)) ^ block->pc) & ~0xfff) /*Crosses both pages*/
            {
                for (; start_pc_shifted <= 63; start_pc_shifted++)
                    block->page_mask |= ((uint64_t) 1 << start_pc_shifted);
                for (start_pc_shifted = 0; start_pc_shifted <= end_pc_shifted; start_pc_shifted++)
                    block->page_mask2 |= ((uint64_t) 1 << start_pc_shifted);
            } else /*First page only*/
            {
                for (; start_pc_shifted <= end_pc_shifted; start_pc_shifted++)
                    block->page_mask |= ((uint64_t) 1 << start_pc_shifted);
            }
        }
    }
}

/* In-JIT Dispatch Helper (Proposal 2.2):
   Probes the codeblock hash table (and page tree) directly for the target PC.
   If a valid compiled block exists and all invariants match, returns the direct entry pointer.
   If cycles expired, attempts in-JIT replenishment via codegen_handle_jit_event().
   Returns NULL if compilation is required or execution must exit to C dispatcher. */
static inline int
codegen_block_page2_valid(const codeblock_t *block)
{
    if (!block->page_mask2)
        return 1;
    if (!block->dirty_mask2 || (*block->dirty_mask2 & block->page_mask2))
        return 0;
    if (!((block->phys ^ block->phys_2) & ~0xfffU))
        return 1;

    uint32_t addr2 = block->pc + ((block->flags & CODEBLOCK_BYTE_MASK) ? 0x40 : 0x400);
    uint32_t phys2 = get_phys_noabrt(addr2);
    return (phys2 != (uint32_t) -1) && !((block->phys_2 ^ phys2) & ~0xfffU);
}

static inline int
codegen_block_dispatch_valid(const codeblock_t *block, uint32_t pc, uint32_t phys_addr)
{
    return block->valid && (block->flags & CODEBLOCK_WAS_RECOMPILED) &&
           !(block->flags & CODEBLOCK_IN_DIRTY_LIST) &&
           (block->pc == pc) && (block->_cs == cs) && (block->phys == phys_addr) &&
           !((block->status ^ cpu_cur_status) & CPU_STATUS_FLAGS) &&
           ((block->status & cpu_cur_status & CPU_STATUS_MASK) == (cpu_cur_status & CPU_STATUS_MASK)) &&
           !(block->page_mask & *block->dirty_mask) &&
           codegen_block_page2_valid(block) &&
           (!(block->flags & CODEBLOCK_STATIC_TOP) || block->TOP == (cpu_state.TOP & 7));
}

void *
codegen_handle_dispatch(void)
{
    uint32_t miss_reason   = codegen_stub_miss_reason;
    uint32_t prev_block_nr = cpu_state.last_block_nr;
    int      prev_exit_idx = cpu_state.last_exit_idx;
    cpu_state.last_block_nr = 0;

    codegen_stats.c_dispatch_entries++;
    if (miss_reason < STUB_MISS_COUNT)
        codegen_stats.stub_miss_total[miss_reason]++;

    /* 1. Cycle & asynchronous event check: */
    cpu_update_exit_request();
    if (cpu_state._cycles <= 0 || cpu_state.exit_request ||
        ((cpu_state.flags & I_FLAG) && pic.int_pending && !cpu_end_block_after_ins)) {
        if (!codegen_handle_jit_event()) {
            cpu_state.rsb_pending_caller = NULL;
            codegen_stats.c_dispatch_miss_event++;
            codegen_stats.c_dispatch_misses++;
            return NULL; /* Exit JIT to C dispatcher */
        }
    }

    uint64_t t_dispatch_start = codegen_profile_active ? host_rdtsc() : 0;

    if (UNLIKELY(codegen_code_write_pending))
        codegen_flush_code_writes();

    if (UNLIKELY(cpu_state.abrt || cpu_state.exit_request || cpu_is_halted ||
                 cpu_flush_pending || cpu_end_block_after_ins || !is_dynarec_active())) {
        cpu_state.rsb_pending_caller = NULL;
        codegen_stats.c_dispatch_miss_state++;
        codegen_stats.c_dispatch_misses++;
        if (codegen_profile_active) {
            uint64_t elapsed = host_rdtsc() - t_dispatch_start;
            codegen_host_profile.tsc_c_dispatcher += elapsed;
            if (codegen_current_executing_block)
                codegen_current_executing_block->host_tsc_callouts += elapsed;
        }
        return NULL;
    }

    oldcs  = CS;
    oldcpl = CPL;

    /* 2. Fast physical address translation (non-faulting TLB probe) */
    uint32_t pc = cs + cpu_state.pc;
    uint32_t phys_addr;
    if (!(cr0 >> 31)) {
        phys_addr = pc & rammask;
    } else {
        uintptr_t lookup = (uintptr_t) readlookup2[pc >> 12];
        if (lookup == (uintptr_t) -1) {
            uint64_t pa64 = mmutranslate_read_noabrt_accessed(pc);
            if (pa64 > 0xffffffffULL) {
                cpu_state.last_block_nr = prev_block_nr;
                cpu_state.rsb_pending_caller = NULL;
                codegen_stats.c_dispatch_miss_tlb++;
                codegen_stats.c_dispatch_misses++;
                if (codegen_profile_active) {
                    uint64_t elapsed = host_rdtsc() - t_dispatch_start;
                    codegen_host_profile.tsc_c_dispatcher += elapsed;
                    if (codegen_current_executing_block)
                        codegen_current_executing_block->host_tsc_callouts += elapsed;
                }
                return NULL; /* Missing PDE/PTE or fault -> let C handle #PF */
            }
            phys_addr = (uint32_t) pa64 & rammask;
            if (mem_addr_is_ram(phys_addr)) {
                addreadlookup(pc, phys_addr & ~0xfffU);
            } else {
                codegen_stats.c_dispatch_tlb_nonram++;
            }
        } else {
            phys_addr = (uint32_t) (lookup + pc - (uintptr_t) ram);
        }
    }

    /* Check device memory execution fallback */
    if (UNLIKELY(_mem_exec[phys_addr >> MEM_GRANULARITY_BITS] == NULL)) {
        cpu_state.rsb_pending_caller = NULL;
        codegen_stats.c_dispatch_miss_dev_mem++;
        codegen_stats.c_dispatch_misses++;
        if (codegen_profile_active) {
            uint64_t elapsed = host_rdtsc() - t_dispatch_start;
            codegen_host_profile.tsc_c_dispatcher += elapsed;
            if (codegen_current_executing_block)
                codegen_current_executing_block->host_tsc_callouts += elapsed;
        }
        return NULL;
    }

    /* 3. Refresh FPU status bits */
    _Static_assert(TAG_UINT64 == 0x80, "cpu_refresh_fpu_status assumes TAG_UINT64 == 0x80");
    cpu_refresh_fpu_status();

    /* 4. Probe codeblock hash table */
    int hash = HASH(phys_addr);
    codeblock_t *block = &codeblock[codeblock_hash[hash]];

    /* 5. Validate block match */
    int valid = codegen_block_dispatch_valid(block, pc, phys_addr);

    if (!valid) {
        codeblock_t *tree_block = codeblock_tree_find(phys_addr, cs);
        if (tree_block && codegen_block_dispatch_valid(tree_block, pc, phys_addr)) {
            block = tree_block;
            codeblock_hash[hash] = get_block_nr(block);
            valid = 1;
            codegen_stats.c_dispatch_tree_hits++;
        }
    }

    if (valid) {
        codegen_stats.c_dispatch_hits++;
        if (miss_reason < STUB_MISS_COUNT)
            codegen_stats.stub_miss_c_hit[miss_reason]++;
        if ((block->flags & CODEBLOCK_BYTE_MASK) && block->dirty_list_recompile_hits) {
            block->dirty_list_recompile_hits = 0;
            block->dirty_list_last_epoch     = 0;
        }
        if (prev_block_nr) {
            dynarec_link_previous_block(block, prev_block_nr, prev_exit_idx);
        }
        codegen_rsb_complete_pending(block);
        if (!codegen_dump_is_active() && !codegen_profile_active) {
            block->exec_count++;
        } else if (codegen_profile_active) {
            uint64_t elapsed = host_rdtsc() - t_dispatch_start;
            codegen_host_profile.tsc_c_dispatcher += elapsed;
            if (codegen_current_executing_block)
                codegen_current_executing_block->host_tsc_callouts += elapsed;
        }
        return &block->data[block->direct_entry_pos];
    }

    /* Cache miss / compile needed -> preserve prev_block_nr so C dispatcher can link after compiling */
    cpu_state.last_block_nr = prev_block_nr;
    codegen_stats.c_dispatch_misses++;
    if (codegen_profile_active) {
        uint64_t elapsed = host_rdtsc() - t_dispatch_start;
        codegen_host_profile.tsc_c_dispatcher += elapsed;
        if (codegen_current_executing_block)
            codegen_current_executing_block->host_tsc_callouts += elapsed;
    }
    return NULL;
}


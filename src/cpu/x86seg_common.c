/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          x86 CPU segment emulation commmon parts.
 *
 *
 *
 * Authors: Sarah Walker, <https://pcem-emulator.co.uk/>
 *          Miran Grca, <mgrca8@gmail.com>
 *
 *          Copyright 2008-2018 Sarah Walker.
 *          Copyright 2016-2018 Miran Grca.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include "cpu.h"
#include "x86.h"
#include "x86seg_common.h"
#include <86box/device.h>
#include <86box/timer.h>
#include <86box/machine.h>
#include <86box/mem.h>
#include <86box/nvr.h>
#include <86box/plat_fallthrough.h>
#include <86box/plat_unused.h>

uint8_t opcode2;

int cgate16;
int cgate32;
int cgate_task;

int intgatesize;

seg_desc_cache_entry_t seg_desc_cache[SEG_DESC_CACHE_SIZE];
uint32_t               seg_desc_cache_gen        = 1;
int                    seg_desc_setting_accessed = 0;
int                    seg_desc_cache_overflow   = 0;

uint64_t seg_desc_cache_hits         = 0;
uint64_t seg_desc_cache_misses       = 0;
uint64_t seg_desc_cache_flushes      = 0;
uint64_t seg_desc_update_pages_calls = 0;
uint64_t seg_desc_accessed_skips     = 0;
uint64_t seg_desc_non_dt_skips       = 0;
uint64_t seg_desc_selective_invalids = 0;
typedef struct seg_desc_cache_phys_t {
    uint32_t desc_phys0;
    uint32_t desc_phys7;
} seg_desc_cache_phys_t;

static seg_desc_cache_phys_t seg_desc_cache_phys[SEG_DESC_CACHE_SIZE];
static uint64_t              seg_desc_valid_mask[SEG_DESC_CACHE_WORDS];

#define MAX_TRACKED_DESC_PAGES 64

static uint32_t tracked_desc_pages[MAX_TRACKED_DESC_PAGES];
static uint64_t tracked_desc_cached_slots[MAX_TRACKED_DESC_PAGES][8];
static int      num_tracked_desc_pages  = 0;
static uint32_t tracked_gdt_base        = 0;
static uint32_t tracked_gdt_limit       = 0;
static uint32_t tracked_ldt_base        = 0;
static uint32_t tracked_ldt_limit       = 0;
static uint16_t tracked_ldt_seg         = 0;

static void
seg_desc_clear_tracking_bits(void)
{
    uint64_t any_valid = 0;
    for (int k = 0; k < SEG_DESC_CACHE_WORDS; k++) {
        any_valid |= seg_desc_valid_mask[k];
        seg_desc_valid_mask[k] = 0;
    }
    if (any_valid) {
        for (int i = 0; i < num_tracked_desc_pages; i++)
            memset(tracked_desc_cached_slots[i], 0, sizeof(tracked_desc_cached_slots[i]));
    }
}

void
seg_desc_cache_flush(void)
{
    seg_desc_cache_flushes++;
    seg_desc_cache_gen++;
    seg_desc_clear_tracking_bits();
    if (seg_desc_cache_gen == 0) {
        seg_desc_cache_gen = 1;
        memset(seg_desc_cache, 0, sizeof(seg_desc_cache));
    }
}

int
seg_desc_cache_record_entry(uint32_t idx, uint32_t phys0, uint32_t phys7)
{
    uint32_t p0 = phys0 >> 12;
    uint32_t p7 = phys7 >> 12;
    int      t0 = -1;
    int      t7 = -1;

    for (int i = 0; i < num_tracked_desc_pages; i++) {
        if (tracked_desc_pages[i] == p0)
            t0 = i;
        if (tracked_desc_pages[i] == p7)
            t7 = i;
    }
    if (t0 < 0 || t7 < 0)
        return 0;

    uint32_t s0 = (phys0 & 0xfffU) >> 3;
    uint32_t s7 = (phys7 & 0xfffU) >> 3;
    tracked_desc_cached_slots[t0][s0 >> 6] |= 1ULL << (s0 & 63U);
    if (t7 != t0 || s7 != s0)
        tracked_desc_cached_slots[t7][s7 >> 6] |= 1ULL << (s7 & 63U);

    seg_desc_cache_phys[idx].desc_phys0 = phys0;
    seg_desc_cache_phys[idx].desc_phys7 = phys7;
    seg_desc_valid_mask[idx >> 6] |= 1ULL << (idx & 63U);
    return 1;
}

void
seg_desc_cache_notify_write(uint32_t phys_page, uint32_t offset, uint32_t size)
{
    if (seg_desc_cache_overflow)
        return;

    int found = -1;
    for (int i = 0; i < num_tracked_desc_pages; i++) {
        if (tracked_desc_pages[i] == phys_page) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        seg_desc_cache_flush();
        return;
    }

    uint64_t any_valid = 0;
    for (int k = 0; k < SEG_DESC_CACHE_WORDS; k++)
        any_valid |= seg_desc_valid_mask[k];
    if (!any_valid) {
        seg_desc_non_dt_skips++;
        return;
    }

    if (size >= 0x1000U) {
        uint64_t page_cached = 0;
        for (int w = 0; w < 8; w++)
            page_cached |= tracked_desc_cached_slots[found][w];
        if (!page_cached) {
            seg_desc_non_dt_skips++;
            return;
        }

        seg_desc_selective_invalids++;
        for (int k = 0; k < SEG_DESC_CACHE_WORDS; k++) {
            uint64_t m = seg_desc_valid_mask[k];
            while (m) {
                int bit = __builtin_ctzll(m);
                m &= m - 1ULL;
                int idx = (k << 6) + bit;
                if (!seg_desc_cache[idx].valid || seg_desc_cache[idx].generation != seg_desc_cache_gen) {
                    seg_desc_valid_mask[k] &= ~(1ULL << bit);
                    continue;
                }
                uint32_t d0 = seg_desc_cache_phys[idx].desc_phys0;
                uint32_t d7 = seg_desc_cache_phys[idx].desc_phys7;
                if ((d0 >> 12) == phys_page || (d7 >> 12) == phys_page) {
                    seg_desc_cache[idx].valid = 0;
                    seg_desc_valid_mask[k] &= ~(1ULL << bit);
                }
            }
        }
        memset(tracked_desc_cached_slots[found], 0, sizeof(tracked_desc_cached_slots[found]));
        return;
    }

    uint32_t off0 = offset & 0xfffU;
    uint32_t off1 = off0 + size - 1U;
    if (off1 > 0xfffU)
        off1 = 0xfffU;

    uint32_t s0  = off0 >> 3;
    uint32_t s1  = off1 >> 3;
    uint32_t w0  = s0 >> 6;
    uint64_t m0  = 1ULL << (s0 & 63U);
    uint64_t hit = tracked_desc_cached_slots[found][w0] & m0;
    uint32_t w1  = s1 >> 6;
    uint64_t m1  = 1ULL << (s1 & 63U);
    if (s1 != s0)
        hit |= tracked_desc_cached_slots[found][w1] & m1;

    if (!hit) {
        seg_desc_non_dt_skips++;
        return;
    }

    uint32_t w_start = (phys_page << 12) + off0;
    uint32_t w_end   = (phys_page << 12) + off1;

    seg_desc_selective_invalids++;
    int kept0 = 0;
    int kept1 = 0;
    for (int k = 0; k < SEG_DESC_CACHE_WORDS; k++) {
        uint64_t m = seg_desc_valid_mask[k];
        while (m) {
            int bit = __builtin_ctzll(m);
            m &= m - 1ULL;
            int idx = (k << 6) + bit;
            if (!seg_desc_cache[idx].valid || seg_desc_cache[idx].generation != seg_desc_cache_gen) {
                seg_desc_valid_mask[k] &= ~(1ULL << bit);
                continue;
            }

            uint32_t d0      = seg_desc_cache_phys[idx].desc_phys0;
            uint32_t d7      = seg_desc_cache_phys[idx].desc_phys7;
            uint32_t p0      = d0 >> 12;
            uint32_t p7      = d7 >> 12;
            int      overlap = (p0 == p7)
                                   ? (p0 == phys_page && w_end >= d0 && w_start <= d7)
                                   : ((p0 == phys_page && w_end >= d0) || (p7 == phys_page && w_start <= d7));
            if (overlap) {
                seg_desc_cache[idx].valid = 0;
                seg_desc_valid_mask[k] &= ~(1ULL << bit);
            } else {
                if (p0 == phys_page) {
                    uint32_t es0 = (d0 & 0xfffU) >> 3;
                    if (es0 == s0)
                        kept0 = 1;
                    else if (s1 != s0 && es0 == s1)
                        kept1 = 1;
                }
                if (p7 == phys_page) {
                    uint32_t es7 = (d7 & 0xfffU) >> 3;
                    if (es7 == s0)
                        kept0 = 1;
                    else if (s1 != s0 && es7 == s1)
                        kept1 = 1;
                }
            }
        }
    }
    if (!kept0)
        tracked_desc_cached_slots[found][w0] &= ~m0;
    if (s1 != s0 && !kept1)
        tracked_desc_cached_slots[found][w1] &= ~m1;
}

void
seg_desc_cache_log_stats(void)
{
    uint64_t total = seg_desc_cache_hits + seg_desc_cache_misses;
    double hit_pct = total ? ((double) seg_desc_cache_hits * 100.0 / (double) total) : 0.0;
    pclog("SEG_DESC_CACHE: hits=%" PRIu64 ", misses=%" PRIu64 " (%.1f%% hit), flushes=%" PRIu64 ", update_pages=%" PRIu64 ", accessed_skips=%" PRIu64 ", non_dt_skips=%" PRIu64 ", sel_invalids=%" PRIu64 ", overflow=%d\n",
          seg_desc_cache_hits, seg_desc_cache_misses, hit_pct,
          seg_desc_cache_flushes, seg_desc_update_pages_calls,
          seg_desc_accessed_skips, seg_desc_non_dt_skips,
          seg_desc_selective_invalids, seg_desc_cache_overflow);
}

static void
track_dt_range(uint32_t base, uint32_t limit,
               uint32_t *new_pages, int *new_count, int *new_overflow, int saved_abrt)
{
    uint32_t start_lin = base;
    uint32_t end_lin   = base + limit;
    if (end_lin < start_lin)
        end_lin = 0xffffffffU;

    for (uint32_t lin = (start_lin & ~0xfffU); lin <= end_lin; lin += 0x1000U) {
        uint32_t phys = (cr0 & 0x80000000U) ? (uint32_t) mmutranslatereal(lin, 0) : lin;
        if (cpu_state.abrt != saved_abrt) {
            cpu_state.abrt = saved_abrt;
            phys           = 0xffffffffU;
        }
        if (phys != 0xffffffffU) {
            uint32_t p = (phys & rammask) >> 12;
            if (p < pages_sz) {
                int found = 0;
                for (int j = 0; j < *new_count; j++) {
                    if (new_pages[j] == p) {
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    if (*new_count < MAX_TRACKED_DESC_PAGES)
                        new_pages[(*new_count)++] = p;
                    else
                        *new_overflow = 1;
                }
            }
        } else {
            /* DT page failed translation; cannot safely track modifications */
            *new_overflow = 1;
        }
        if (lin >= 0xfffff000U)
            break;
    }
}

void
seg_desc_cache_update_pages(void)
{
    seg_desc_update_pages_calls++;

    if (!pages || !pages_sz)
        return;

    uint32_t new_tracked_pages[MAX_TRACKED_DESC_PAGES];
    int      new_num_tracked_pages = 0;
    int      new_overflow          = 0;

    if ((msw & 1) && !(cpu_state.eflags & VM_FLAG)) {
        int saved_abrt = cpu_state.abrt;

        /* 1. Track GDT pages */
        if (gdt.limit > 0)
            track_dt_range(gdt.base, gdt.limit,
                           new_tracked_pages, &new_num_tracked_pages, &new_overflow, saved_abrt);

        /* 2. Track LDT pages */
        if (ldt.limit > 0 && ldt.seg != 0)
            track_dt_range(ldt.base, ldt.limit,
                           new_tracked_pages, &new_num_tracked_pages, &new_overflow, saved_abrt);
    }

    int changed = (seg_desc_cache_overflow != new_overflow) ||
                  (num_tracked_desc_pages != new_num_tracked_pages) ||
                  (gdt.base != tracked_gdt_base) || (gdt.limit != tracked_gdt_limit) ||
                  (ldt.base != tracked_ldt_base) || (ldt.limit != tracked_ldt_limit) ||
                  (ldt.seg != tracked_ldt_seg);
    if (!changed) {
        for (int i = 0; i < new_num_tracked_pages; i++) {
            if (tracked_desc_pages[i] != new_tracked_pages[i]) {
                changed = 1;
                break;
            }
        }
    }

    if (!changed)
        return;

    /* Clear cached-slot bits BEFORE num_tracked_desc_pages shrinks/changes */
    seg_desc_clear_tracking_bits();

    /* Configuration or physical mapping changed: clear old tracked pages */
    for (int i = 0; i < num_tracked_desc_pages; i++) {
        uint32_t p = tracked_desc_pages[i];
        if (p < pages_sz)
            pages[p].has_desc_table = 0;
    }

    /* Set has_desc_table on new pages */
    for (int i = 0; i < new_num_tracked_pages; i++) {
        uint32_t p = new_tracked_pages[i];
        if (p < pages_sz)
            pages[p].has_desc_table = 1;
        tracked_desc_pages[i] = p;
        memset(tracked_desc_cached_slots[i], 0, sizeof(tracked_desc_cached_slots[i]));
    }
    num_tracked_desc_pages  = new_num_tracked_pages;
    seg_desc_cache_overflow = new_overflow;
    tracked_gdt_base        = gdt.base;
    tracked_gdt_limit       = gdt.limit;
    tracked_ldt_base        = ldt.base;
    tracked_ldt_limit       = ldt.limit;
    tracked_ldt_seg         = ldt.seg;

    seg_desc_cache_flush();

    /* Invalidate writelookup mappings only for tracked descriptor table pages so
       writes to active GDT/LDT pages route via page_lookup without flushing all 256 slots. */
    if (new_overflow) {
        flushmmucache_write();
    } else {
        for (int i = 0; i < num_tracked_desc_pages; i++) {
            uint32_t p = tracked_desc_pages[i];
            if (p < pages_sz)
                mem_flush_write_page(p << 12, 0);
        }
    }
}

static void
seg_reset(x86seg *s)
{
    s->access     = 0x82;
    s->ar_high    = 0x10;
    s->limit      = 0xffff;
    s->limit_low  = 0;
    s->limit_high = 0xffff;
    if (s == &cpu_state.seg_cs) {
        if (!cpu_inited)
            fatal("seg_reset(&cpu_state.seg.cs) without an initialized CPU\n");
        if (is6117)
            s->base = 0x00ff0000;
        else
            s->base = is286 ? (cpu_16bitbus ? 0x00ff0000 : 0xffff0000) : 0x000ffff0;
        s->seg = is286 ? 0xf000 : 0xffff;
    } else {
        s->base = 0;
        s->seg  = 0;
    }
}

void
x86seg_reset(void)
{
    seg_desc_cache_flush();
    tracked_gdt_base        = 0;
    tracked_gdt_limit       = 0;
    tracked_ldt_base        = 0;
    tracked_ldt_limit       = 0;
    tracked_ldt_seg         = 0;
    num_tracked_desc_pages  = 0;
    seg_desc_cache_overflow = 0;
    seg_reset(&cpu_state.seg_cs);
    seg_reset(&cpu_state.seg_ds);
    seg_reset(&cpu_state.seg_es);
    seg_reset(&cpu_state.seg_fs);
    seg_reset(&cpu_state.seg_gs);
    seg_reset(&cpu_state.seg_ss);
}

void
x86de(UNUSED(char *s), UNUSED(uint16_t error))
{
#ifdef BAD_CODE
    cpu_state.abrt = ABRT_DE;
    abrt_error     = error;
#else
    x86_int(0);
#endif
}

void
x86gen(void)
{
    x86_int(1);
}

void
x86gpf(UNUSED(char *s), uint16_t error)
{
    cpu_state.abrt = ABRT_GPF;
    abrt_error     = error;
}

void
x86gpf_expected(UNUSED(char *s), uint16_t error)
{
    cpu_state.abrt = ABRT_GPF | ABRT_EXPECTED;
    abrt_error     = error;
}

void
x86ss(UNUSED(char *s), uint16_t error)
{
    cpu_state.abrt = ABRT_SS;
    abrt_error     = error;
}

void
x86ts(UNUSED(char *s), uint16_t error)
{
    cpu_state.abrt = ABRT_TS;
    abrt_error     = error;
}

void
x86np(UNUSED(char *s), uint16_t error)
{
    cpu_state.abrt = ABRT_NP;
    abrt_error     = error;
}

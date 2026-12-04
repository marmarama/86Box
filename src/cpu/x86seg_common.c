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

#define MAX_TRACKED_DESC_PAGES 64

static uint32_t tracked_desc_pages[MAX_TRACKED_DESC_PAGES];
static uint64_t tracked_desc_page_masks[MAX_TRACKED_DESC_PAGES];
static int      num_tracked_desc_pages  = 0;
static uint32_t tracked_gdt_base        = 0;
static uint32_t tracked_gdt_limit       = 0;
static uint32_t tracked_ldt_base        = 0;
static uint32_t tracked_ldt_limit       = 0;
static uint16_t tracked_ldt_seg         = 0;

void
seg_desc_cache_flush(void)
{
    seg_desc_cache_flushes++;
    seg_desc_cache_gen++;
    if (seg_desc_cache_gen == 0) {
        seg_desc_cache_gen = 1;
        memset(seg_desc_cache, 0, sizeof(seg_desc_cache));
    }
}

void
seg_desc_cache_notify_write(uint32_t phys_page, uint32_t offset, uint32_t size)
{
    if (seg_desc_cache_overflow)
        return;

    uint32_t off0 = offset & 0xfffU;
    uint32_t off1 = (size >= 0x1000U) ? 0xfffU : (off0 + size - 1U);
    if (off1 > 0xfffU)
        off1 = 0xfffU;

    uint32_t c0    = off0 >> 6;
    uint32_t c1    = off1 >> 6;
    uint64_t cmask = (~0ULL >> (63U - (c1 - c0))) << c0;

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

    if (!(tracked_desc_page_masks[found] & cmask)) {
        seg_desc_non_dt_skips++;
        return;
    }

    uint32_t w_start = (phys_page << 12) + off0;
    uint32_t w_end   = (phys_page << 12) + off1;

    seg_desc_selective_invalids++;
    for (int i = 0; i < SEG_DESC_CACHE_SIZE; i++) {
        seg_desc_cache_entry_t *entry = &seg_desc_cache[i];
        if (!entry->valid || entry->generation != seg_desc_cache_gen)
            continue;

        uint32_t d0 = entry->desc_phys0;
        uint32_t d7 = entry->desc_phys7;
        if (d0 == 0xffffffffU || d7 == 0xffffffffU) {
            entry->valid = 0;
            continue;
        }

        uint32_t p0 = d0 >> 12;
        uint32_t p7 = d7 >> 12;
        if (p0 == p7) {
            if (p0 == phys_page && w_end >= d0 && w_start <= d7)
                entry->valid = 0;
        } else {
            if ((p0 == phys_page && w_end >= d0) || (p7 == phys_page && w_start <= d7))
                entry->valid = 0;
        }
    }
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
               uint32_t *new_pages, uint64_t *new_masks,
               int *new_count, int *new_overflow, int saved_abrt)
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
                uint32_t off0  = (lin == (start_lin & ~0xfffU)) ? (start_lin & 0xfffU) : 0U;
                uint32_t off1  = ((lin | 0xfffU) <= end_lin) ? 0xfffU : (end_lin & 0xfffU);
                uint32_t c0    = off0 >> 6;
                uint32_t c1    = off1 >> 6;
                uint64_t cmask = (~0ULL >> (63U - (c1 - c0))) << c0;

                int found = 0;
                for (int j = 0; j < *new_count; j++) {
                    if (new_pages[j] == p) {
                        new_masks[j] |= cmask;
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    if (*new_count < MAX_TRACKED_DESC_PAGES) {
                        new_pages[*new_count] = p;
                        new_masks[*new_count] = cmask;
                        (*new_count)++;
                    } else {
                        *new_overflow = 1;
                    }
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
    uint64_t new_tracked_masks[MAX_TRACKED_DESC_PAGES];
    int      new_num_tracked_pages = 0;
    int      new_overflow          = 0;

    if ((msw & 1) && !(cpu_state.eflags & VM_FLAG)) {
        int saved_abrt = cpu_state.abrt;

        /* 1. Track GDT pages */
        if (gdt.limit > 0)
            track_dt_range(gdt.base, gdt.limit,
                           new_tracked_pages, new_tracked_masks,
                           &new_num_tracked_pages, &new_overflow, saved_abrt);

        /* 2. Track LDT pages */
        if (ldt.limit > 0 && ldt.seg != 0)
            track_dt_range(ldt.base, ldt.limit,
                           new_tracked_pages, new_tracked_masks,
                           &new_num_tracked_pages, &new_overflow, saved_abrt);
    }

    int changed = (seg_desc_cache_overflow != new_overflow) ||
                  (num_tracked_desc_pages != new_num_tracked_pages) ||
                  (gdt.base != tracked_gdt_base) || (gdt.limit != tracked_gdt_limit) ||
                  (ldt.base != tracked_ldt_base) || (ldt.limit != tracked_ldt_limit) ||
                  (ldt.seg != tracked_ldt_seg);
    if (!changed) {
        for (int i = 0; i < new_num_tracked_pages; i++) {
            if (tracked_desc_pages[i] != new_tracked_pages[i] ||
                tracked_desc_page_masks[i] != new_tracked_masks[i]) {
                changed = 1;
                break;
            }
        }
    }

    if (!changed)
        return;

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
        tracked_desc_pages[i]      = p;
        tracked_desc_page_masks[i] = new_tracked_masks[i];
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

/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          x86 CPU segment emulation common parts header.
 *
 *
 *
 * Authors: Miran Grca, <mgrca8@gmail.com>
 *
 *          Copyright 2016-2017 Miran Grca.
 */
#ifndef EMU_X86SEG_COMMON_H
#define EMU_X86SEG_COMMON_H

#define JMP        1
#define CALL       2
#define IRET       3
#define OPTYPE_INT 4

enum {
    ABRT_NONE = 0,
    ABRT_GEN  = 1,
    ABRT_TS   = 0xA,
    ABRT_NP   = 0xB,
    ABRT_SS   = 0xC,
    ABRT_GPF  = 0xD,
    ABRT_PF   = 0xE,
    ABRT_DE   = 0x40 /* INT 0, but we have to distinguish it from ABRT_NONE. */
};

extern uint8_t opcode2;

extern int     cgate16;
extern int     cgate32;
extern int     cgate_task;

extern int     intgatesize;

extern void    x86seg_reset(void);
extern void    x86gen(void);
extern void    x86de(char *s, uint16_t error);
extern void    x86gpf(char *s, uint16_t error);
extern void    x86gpf_expected(char *s, uint16_t error);
extern void    x86np(char *s, uint16_t error);
extern void    x86ss(char *s, uint16_t error);
extern void    x86ts(char *s, uint16_t error);
extern void    do_seg_load(x86seg *s, uint16_t *segdat);

#define SEG_DESC_CACHE_SIZE  128
#define SEG_DESC_CACHE_MASK  (SEG_DESC_CACHE_SIZE - 1)
#define SEG_DESC_CACHE_WORDS (SEG_DESC_CACHE_SIZE >> 6)

typedef struct seg_desc_cache_entry_t {
    uint32_t generation;
    uint16_t selector;
    uint8_t  cpl;
    uint8_t  is_ss;
    uint8_t  stack32;
    uint8_t  valid;
    uint32_t base;
    uint32_t limit;
    uint32_t limit_low;
    uint32_t limit_high;
    uint8_t  access;
    uint8_t  ar_high;
} seg_desc_cache_entry_t;

extern seg_desc_cache_entry_t seg_desc_cache[SEG_DESC_CACHE_SIZE];
extern uint32_t seg_desc_cache_gen;
extern int      seg_desc_setting_accessed;
extern int      seg_desc_cache_overflow;

extern uint64_t seg_desc_cache_hits;
extern uint64_t seg_desc_cache_misses;
extern uint64_t seg_desc_cache_flushes;
extern uint64_t seg_desc_update_pages_calls;
extern uint64_t seg_desc_accessed_skips;
extern uint64_t seg_desc_non_dt_skips;
extern uint64_t seg_desc_selective_invalids;

extern void seg_desc_cache_flush(void);
extern int  seg_desc_cache_record_entry(uint32_t idx, uint32_t phys0, uint32_t phys7);
extern void seg_desc_cache_notify_write(uint32_t phys_page, uint32_t offset, uint32_t size);
extern void seg_desc_cache_update_pages(void);
extern void seg_desc_cache_log_stats(void);

#endif /*EMU_X86SEG_COMMON_H*/

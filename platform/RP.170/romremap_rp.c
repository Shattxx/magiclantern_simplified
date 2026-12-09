/** \file
 * EOS RP 1.7.0: one shared ROM -> RAM remap for ML's runtime ROM data patches.
 *
 * Moved out of reclimit_rp.c (camera-verified in test 3: the 29:59 limit literal 0xE04FC718 read from RAM) and
 * generalised like the EOS R fork's romremap_r.c: Canon's L1 table is copied, the 0xE0 supersection split, and each
 * listed 4 KB ROM page is backed by a RAM copy through a small-page L2 table for its 1 MB section; then TTBR is
 * switched once to the copy. All pages are set up together on first use: a second, independent remap would install
 * its own L1 copy and silently drop the first one's pages. Pages start as exact copies of ROM, so nothing changes
 * until a feature writes to its page.
 *
 * Pages:
 *   0xE04FC000  reclimit_rp.c: MVR time limit literals 0xE04FC718 / 0xE04FC71C       (section 0xE0400000)
 *   0xE0F6C000  silent_rp.c:   burst period table, SEQ 11 (LvSilent) fps1000 0xE0F6C9CC (section 0xE0F00000)
 * Pages are only ever appended, so earlier users keep their RAM slot.
 *
 * Memory: 48 KB from Canon's AllocateMemory pool (fallback: malloc), never freed (the active tables live in it),
 * gone at power off. Nothing is written to flash.
 */

#include "dryos.h"
#include "mem.h"
#include "mmu_utils.h"
#include "romremap_rp.h"

extern void change_mmu_tables(uint8_t *ttbr0, uint8_t *ttbr1, uint32_t cpu_id);
extern void *_AllocateMemory(size_t size);
extern void *_malloc(size_t size);
extern int _request_RPC(void (*f)(void *), void *o);
extern int clear_RPC_request(void);

static const uint32_t rmp_pages[] = { 0xE04FC000, 0xE0F6C000 };
static const uint32_t rmp_sections[] = { 0xE0400000, 0xE0F00000 };
#define RR_NPAGES   ((int)(sizeof(rmp_pages) / sizeof(rmp_pages[0])))
#define RR_NSECT    ((int)(sizeof(rmp_sections) / sizeof(rmp_sections[0])))
#define RR_SUPER    0xE0000000          /* 16 MB supersection holding both sections */

#define RR_L1_SIZE  0x4900              /* Canon L1 (0x4000) + core L2s for 0-1 MB + core L1s */
#define RR_L2_OFF   0x4C00              /* RR_NSECT x 1 KB L2 tables */
#define RR_PAGE_OFF 0x6000              /* RR_NPAGES x 4 KB RAM pages (4 KB aligned: l1 is 16 KB aligned) */
#define RR_SPAN     (RR_PAGE_OFF + RR_NPAGES * 0x1000)
#define RR_ALLOC    (RR_SPAN + 0x4000)  /* slack for the 16 KB L1 alignment */
_Static_assert(RR_L2_OFF + RR_NSECT * 0x400 <= RR_PAGE_OFF, "romremap: L2 tables overlap the RAM pages");

static uint8_t *rmp_buf, *rmp_l1;
static volatile int rmp_on, rmp_on1, rmp_done, rmp_err, rmp_err1;
static char rmp_stage[64];

static void rmp_log(const char *stage, uint32_t a, uint32_t b)
{
    snprintf(rmp_stage, sizeof(rmp_stage), "%s %x %x", stage, (unsigned)a, (unsigned)b);
}

static int rmp_setup(void)
{
    if (get_cpu_id() != 0) return -1;
    if (!rmp_buf)
    {
        uint8_t *p = _AllocateMemory(RR_ALLOC);
        if (p && (uint32_t)p >= 0x40000000) p = 0;      /* must be a plain cacheable RAM address; leaked */
        if (!p) p = _malloc(RR_ALLOC);
        if (!p || (uint32_t)p >= 0x40000000) return -10;
        rmp_buf = p;
    }
    uint32_t l1 = ((uint32_t)rmp_buf + 0x3FFF) & ~0x3FFF;
    if (l1 + RR_SPAN > (uint32_t)rmp_buf + RR_ALLOC) return -9;
    rmp_l1 = (uint8_t *)l1;
    rmp_log("init", l1, l1 + RR_PAGE_OFF);

    /* copy Canon's tables; only the two per-core pointers may differ */
    if (copy_mmu_tables_ex(l1, 0xE0000000, RR_L1_SIZE)) return -2;
    uint32_t *a = (uint32_t *)l1, *b = (uint32_t *)0xE0000000, diff = 0;
    for (int i = 0; i < RR_L1_SIZE / 4; i++)
        if (a[i] != b[i] && i != 0x1200 && i != 0x1220) diff++;
    if (diff) { rmp_log("copy-diff", diff, 0); return -3; }

    /* split the 0xE0 supersection if it is one (bit 18 of a section descriptor) */
    uint32_t d = a[RR_SUPER >> 20];
    if ((d & 3) == 2 && (d & (1 << 18)) && split_l1_supersection(RR_SUPER, l1)) return -4;

    for (int s = 0; s < RR_NSECT; s++)
    {
        uint32_t sect = rmp_sections[s];
        /* 1 MB section -> L2 table of 4 KB small pages, all pointing to ROM except our pages */
        uint32_t lf = get_l2_largepage_flags_from_l1_section(sect, l1);
        if (lf == 0xffffffff) return -5;
        /* large-page flags -> small-page descriptor: B C AP AP2 S nG stay, TEX 14:12 -> 8:6, XN 15 -> 0, type 0b1x */
        uint32_t sp = (lf & 0xE3C) | (((lf >> 12) & 7) << 6) | ((lf >> 15) & 1) | 2;
        uint32_t *l2 = (uint32_t *)(l1 + RR_L2_OFF + s * 0x400);
        for (int i = 0; i < 256; i++) l2[i] = (sect + i * 0x1000) | sp;
        for (int p = 0; p < RR_NPAGES; p++)
        {
            if ((rmp_pages[p] & 0xFFF00000) != sect) continue;
            uint8_t *ram = (uint8_t *)(l1 + RR_PAGE_OFF + p * 0x1000);
            memcpy(ram, (void *)rmp_pages[p], 0x1000);
            l2[(rmp_pages[p] - sect) >> 12] = (uint32_t)ram | sp;
        }
        if (assign_l2_table_to_l1_section(sect, l1, (uint32_t)l2)) return -6;
        rmp_log("tables", sect, sp);
    }

    dcache_clean(l1, RR_SPAN);
    rmp_log("ttbr", 0, 0);
    uint32_t old = cli();
    change_mmu_tables(rmp_l1 + RR_L1_SIZE - 0x100, rmp_l1, 0);   /* TTBR0 = cpu0 part, TTBR1 = L1; also TLBIALL */
    sei(old);
    _sync_caches();
    rmp_on = 1;

    /* the pages are still identical to ROM: write a probe word through RAM, read it back through the ROM address.
     * cpu1 still runs on Canon's tables here (reads ROM), so the probe value is never seen by Canon code there. */
    for (int p = 0; p < RR_NPAGES; p++)
    {
        volatile uint32_t *pr = (volatile uint32_t *)(l1 + RR_PAGE_OFF + p * 0x1000 + 0xFFC);
        volatile uint32_t *pv = (volatile uint32_t *)(rmp_pages[p] + 0xFFC);
        uint32_t keep = *pr, seen;
        uint32_t irq = cli();
        *pr = keep ^ 0x5A5A5A5A;
        seen = *pv;
        *pr = keep;
        sei(irq);
        if (seen != (keep ^ 0x5A5A5A5A)) { rmp_log("probe", rmp_pages[p], seen); return -7; }
    }
    rmp_log("ok", l1, RR_NPAGES);
    return 0;
}

/* one caller at a time (menu tasks and the silent burst boot task may race) */
static volatile int rr_busy;
static void rr_lock(void)
{
    for (;;)
    {
        uint32_t irq = cli();
        if (!rr_busy) { rr_busy = 1; sei(irq); return; }
        sei(irq);
        msleep(20);
    }
}
static void rr_unlock(void) { rr_busy = 0; }

int rr_init(void)
{
    if (rmp_done) return rmp_err;
    rr_lock();
    if (!rmp_done)
    {
        rmp_err = rmp_setup();
        rmp_done = 1;                   /* never retried in the same power-on */
    }
    rr_unlock();
    return rmp_err;
}

int rr_on(void) { return rmp_on && !rmp_err; }
int rr_on1(void) { return rmp_on1; }
const char *rr_stage(void) { return rmp_stage; }

uint8_t *rr_ram(uint32_t rom_addr)
{
    if (!rmp_on || rmp_err) return NULL;
    for (int p = 0; p < RR_NPAGES; p++)
        if ((rom_addr & ~0xFFF) == rmp_pages[p]) return rmp_l1 + RR_PAGE_OFF + p * 0x1000 + (rom_addr & 0xFFF);
    return NULL;
}

void rr_flush(void *ram, size_t n)
{
    uint32_t a = (uint32_t)ram & ~0x1F;
    dcache_clean(a, ((uint32_t)ram + n - a + 0x1F) & ~0x1F);
}

/* cpu1: same tables through Canon's inter-core RPC (the other core calls f(arg) until clear_RPC_request()).
 * Matched by sequence number, as in the R fork: Canon may call f again before the clear lands. */
static volatile int rr1_cpu;
static volatile uint32_t rr1_val, rr1_probe_addr, rr1_seq, rr1_ans;
static void rr1_func(void *unused)
{
    __sync_synchronize();
    uint32_t s = rr1_seq;
    __sync_synchronize();
    if (rr1_ans != s)
    {
        int cpu = get_cpu_id();
        rr1_cpu = cpu;
        if (cpu == 1 && rmp_on && !rmp_on1)
        {
            uint32_t old = cli();
            change_mmu_tables(rmp_l1 + RR_L1_SIZE - 0x100 + 0x80, rmp_l1, 1);
            sei(old);
            rmp_on1 = 1;
        }
        uint32_t a = rr1_probe_addr;
        if (a)
        {
            __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(a & ~0x1Fu) : "memory");   /* DCCIMVAC */
            __asm__ volatile("dsb" ::: "memory");
        }
        rr1_val = a ? *(volatile uint32_t *)a : 0;
        __sync_synchronize();
        rr1_ans = s;
        __sync_synchronize();
    }
    clear_RPC_request();
}

static int rmp_cpu1(uint32_t probe_addr, uint32_t expected_val)
{
    if (!rmp_on) return -1;
    if (get_cpu_id() != 0) return -2;
    rr1_cpu = -1;
    rr1_probe_addr = probe_addr;
    __sync_synchronize();
    uint32_t s = rr1_seq + 1;
    if (s == rr1_ans) s++;
    rr1_seq = s;
    __sync_synchronize();
    _request_RPC(rr1_func, 0);
    for (int i = 0; i < 100 && rr1_ans != s; i++) msleep(10);
    __sync_synchronize();
    if (rr1_ans != s) return -11;               /* cpu1 did not answer within 1 s */
    if (rr1_cpu != 1) return -12;
    if (!rmp_on1) return -13;
    if (probe_addr && rr1_val != expected_val) return -14;
    return 0;
}

int rr_cpu1(uint32_t probe_addr, uint32_t expected)
{
    if (rmp_err1) return rmp_err1;              /* do not retry a failed switch */
    rr_lock();
    int r = rmp_cpu1(probe_addr, expected);
    if (r && !rmp_on1) rmp_err1 = r;
    rr_unlock();
    return r;
}

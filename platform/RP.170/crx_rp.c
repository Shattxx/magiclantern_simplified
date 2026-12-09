/** \file
 * EOS RP 1.7.0: Canon CRX (CR3 lossless) encoder driver for the RAW rec test, stage 2 (personal build, not upstream).
 *
 * Thin layer over Canon's encoder manager (Algs::AlgsMgr.c, running since boot), ported from the EOS R fork's
 * src/crxtest_r.c lossless recorder API (crx_rec_begin / encode / parts / free / copy / end). Addresses: RP 1.7.0,
 * checked by disassembly in rp-port/analyse/raw-port-crx.md ("Stage 2: encoder driver"). Not camera-tested yet.
 *
 * Rules kept from the fork's camera tests (STEP1 steps 2-3b): encode a copy, never the live MEM1; re-init the encoder
 * for the clip's size / depth (id 0 init flag cleared); never start an encode while a free is pending; copy the output
 * out with HPCopy (XDMAC): the CPU never reads the encoder's addresses here; hand the encoder back at the end.
 *
 * Canon RAM written by this file: mgr+0x124 (algsmgr encoder id 0 "initialised" flag) = 0, in crx_rp_begin(),
 * crx_rp_depth() (only when the depth changes) and crx_rp_end(). Canon's own algsmgrChangeMode (0xE024CDE8) clears the
 * same 22 flags when the encode type group changes; algsmgrEncInit (0xE024CFCC) sets it to 1 after configuring.
 */

#include "dryos.h"

/* ---- Canon, RP 1.7.0 (Thumb, +1) ---- */
typedef int (*crx_start_t)(uint32_t *desc, uint32_t n, void (*cb)(void *, uint32_t *), void *ctx);
typedef int (*crx_ring_t)(uint32_t *h, uint32_t *n, uint32_t **addrs, uint32_t **sizes);
typedef int (*crx_hdr_t)(uint32_t *h, uint32_t *addr, uint32_t *size);
typedef int (*crx_free_t)(uint32_t *h, void (*cb)(void *, int, int), void *ctx);
#define CX_START   ((crx_start_t)0xE065275F)    /* ALGSMGR_StartEncode(desc[11 words] x n, n <= 3, cb, ctx); R 0xE066B033 */
#define CX_RING    ((crx_ring_t) 0xE0652BF5)    /* GetRingList(h, &n, &addrs, &sizes): h[0x18/0x1C/0x20]; R 0xE066B49D */
#define CX_HDR     ((crx_hdr_t)  0xE0652C8F)    /* GetMainHeader(h, &addr, &size): h[8]/h[0xC]; R 0xE066B4E5 */
#define CX_FREE    ((crx_free_t) 0xE0652CCB)    /* ALGSMGR_FreeEncBuffer(h, cb, ctx): event 4, cb(ctx, 0, 0); R 0xE066B523 */
#define CX_FREEALL ((int (*)(void))0xE0652D47)  /* ALGSMGR_FreeAllEncBuffer(): event 7; R 0xE066B593 */
#define CX_MGR     0x5A34                       /* algsmgr manager pointer (R 0x5A80) */
#define HPC_POOL   0x4FA8                       /* HPCopy XDMAC channel pool, [0] = count (R 0x4F64) */
static int (*const HPCopy)(void *dst, void *src, uint32_t len) = (void *)0xE03DBF93;   /* R 0xE0328A33; 1 = no channel */
/* HPCopyAsync(dst, src, len, cb, ctx): 0 = started, 1 = no free channel; the completion handler (0xE03DBFE7) releases the
 * channel, then calls cb(ctx). R 0xE0328AB1. */
static int (*const HPCopyAsync)(void *dst, void *src, uint32_t len, void (*cb)(void *), void *ctx) = (void *)0xE03DC011;
#define CRX_HPC_ASYNC 1                 /* 1: HPCopyAsync + 500 ms timeout per copy; 0: Canon's synchronous HPCopy (no
                                         * timeout, the call the fork used on the R camera) */

/* algsmgr manager fields (RP offsets, raw-port-crx.md): +0x2C mode (0x1001 types < 10), +0xC4 flags, +0x108 / +0x10C
 * encoder buffers held (EncBufNum log), +0x124 + 4 * id init flags (22), +0x180 / +0x210 / +0x2A0 / +0x330 resource
 * table lower / upper / size / flags (0x248 bytes copied by _algsmgrAllocateResourceCompleteCBR), +0x3C0 / +0x3C4 its
 * counts (AllocInfo log). The R offsets of the resource table are 8 higher (+0x188 ...). */
#define MGR_MODE   0x2C
#define MGR_FLAGS  0xC4
#define MGR_BUF0   0x108
#define MGR_BUF1   0x10C
#define MGR_INIT0  0x124
#define MGR_LOWER  0x180
#define MGR_UPPER  0x210
#define MGR_SIZE   0x2A0
#define MGR_RFLAGS 0x330
#define MGR_RCOUNT 0x3C0

static struct semaphore *cx_sem, *cx_frsem, *cx_cpsem;
static volatile uint32_t cx_cp_count;
static volatile uint32_t *cx_hq[16];
static volatile uint32_t cx_hq_us[16];
static volatile uint32_t cx_cb_count, cx_fr_count;
static uint32_t cx_c0, cx_t0;
static int cx_cfg_bpp;
volatile uint32_t crx_rp_hpc_retries, crx_rp_hpc_lost;   /* lost: copies without a completion (dst may still be written) */

uint32_t crx_rp_mgr(void) { return MEM(CX_MGR); }
uint32_t crx_rp_mgr_field(uint32_t off) { uint32_t m = MEM(CX_MGR); return m ? MEM(m + off) : 0xFFFFFFFF; }
int crx_rp_hpc_channels(void) { return MEM(HPC_POOL); }

/* called from the algsmgr task when every tile of the encode is done: cb(ctx, &job->handles[0]) (RP 0xE024B24C) */
static void cx_cb(void *ctx, uint32_t *handles)
{
    uint32_t k = cx_cb_count;
    cx_hq[k & 15] = handles ? (uint32_t *)handles[0] : 0;
    cx_hq_us[k & 15] = (uint32_t)get_us_clock();
    cx_cb_count = k + 1;
    give_semaphore(cx_sem);
}

/* called from the algsmgr task once FreeEncBuffer has released the handle (RP 0xE024A4C6: cb(ctx, 0, 0)) */
static void cx_free_cb(void *ctx, int a, int b)
{
    cx_fr_count++;
    give_semaphore(cx_frsem);
}

static void cx_drain(struct semaphore *s)
{
    for (int i = 0; i < 100 && !take_semaphore(s, 1); i++) ;
}

/* 0 = ok; -1 = no manager */
int crx_rp_begin(void)
{
    if (!cx_sem) cx_sem = create_named_semaphore("crx_rp", 0);
    if (!cx_frsem) cx_frsem = create_named_semaphore("crx_rpf", 0);
    if (!cx_cpsem) cx_cpsem = create_named_semaphore("crx_rpc", 0);
    cx_drain(cx_sem);
    cx_drain(cx_frsem);
    cx_drain(cx_cpsem);
    uint32_t m = MEM(CX_MGR);
    if (!m) return -1;
    MEM(m + MGR_INIT0) = 0;               /* next StartEncode re-runs Canon's init with our descriptor */
    cx_cfg_bpp = 0;
    return 0;
}

/* depth for the next encode: re-init the encoder only when it changes (no encode or free may be pending) */
int crx_rp_depth(int bpp)
{
    uint32_t m = MEM(CX_MGR);
    if (!m) return -1;
    int was = MEM(m + MGR_INIT0);
    if (cx_cfg_bpp != bpp) MEM(m + MGR_INIT0) = 0;
    cx_cfg_bpp = bpp;
    return was;
}

/* start one encode of a w x h frame (bpp, line = pixels per source line) at addr; 0 = posted, else Canon's code */
int crx_rp_start(uint32_t w, uint32_t h, uint32_t bpp, uint32_t addr, uint32_t line)
{
    uint32_t desc[11] = { 0, w, h, 0, 0, bpp, addr, line, 0, 0, 0 };   /* type 0 = Canon's lossless CR3 profile */
    cx_c0 = cx_cb_count;
    cx_t0 = (uint32_t)get_us_clock();
    int rc = CX_START(desc, 1, cx_cb, 0);
    return (rc & 1) ? (rc ? rc : -1) : 0;
}

/* wait for the encode started last; handle or 0 after ms (the encode may still come: state unknown, stop) */
uint32_t *crx_rp_wait(int ms, uint32_t *us)
{
    if (take_semaphore(cx_sem, ms)) return 0;
    if (cx_cb_count == cx_c0) return 0;
    if (us) *us = cx_hq_us[cx_c0 & 15] - cx_t0;
    return (uint32_t *)cx_hq[cx_c0 & 15];
}

uint32_t *crx_rp_encode(uint32_t w, uint32_t h, uint32_t bpp, uint32_t addr, uint32_t line, int ms, uint32_t *us, int *rc)
{
    int r = crx_rp_start(w, h, bpp, addr, line);
    if (rc) *rc = r;
    if (r) return 0;
    return crx_rp_wait(ms, us);
}

/* main header and ring list of a result; 0 = ok, -1 header, -2 ring, -3 entry count, -4 header size */
int crx_rp_parts(uint32_t *hd, uint32_t *ha, uint32_t *hs, uint32_t *n, uint32_t **ea, uint32_t **es)
{
    if (CX_HDR(hd, ha, hs)) return -1;
    if (CX_RING(hd, n, ea, es)) return -2;
    if (!*n || *n > 32) return -3;
    if (!*hs || *hs > 1024) return -4;
    return 0;
}

/* free a result and wait until algsmgr has released it (its callback, called at the end of the free handler; a
 * StartEncode posted after it is handled after the whole free event, resource release included). us, >= 500000 = no
 * callback (state unknown: stop using the encoder). crx_rp_free_lag counts frees after which the buffer counts were
 * still above b108 / b10c (their values before the encode): logged, not waited for. The handle must not be used after
 * this call (Canon frees it before the callback). */
volatile uint32_t crx_rp_free_lag;
uint32_t crx_rp_free(uint32_t *hd, uint32_t b108, uint32_t b10c)
{
    uint32_t t = (uint32_t)get_us_clock(), m = MEM(CX_MGR), n0 = cx_fr_count;
    if (CX_FREE(hd, cx_free_cb, 0) & 1) return 500000;
    if (take_semaphore(cx_frsem, 500) || cx_fr_count == n0) return 500000;
    if (m && (MEM(m + MGR_BUF0) > b108 || MEM(m + MGR_BUF1) > b10c)) crx_rp_free_lag++;
    return (uint32_t)get_us_clock() - t;
}

static void cx_cp_cb(void *ctx)
{
    cx_cp_count++;
    give_semaphore(cx_cpsem);
}

/* XDMAC copy (HPCopy); retried while no channel is free. 0 = ok, 1 = no channel for ~100 ms, -2 = no completion in
 * 500 ms (the DMA may still be running: keep dst, stop) */
int crx_rp_copy(uint32_t dst, uint32_t src, uint32_t len)
{
    int r, tries = 0;
#if CRX_HPC_ASYNC
    uint32_t n0 = cx_cp_count;
    while ((r = HPCopyAsync((void *)dst, (void *)src, len, cx_cp_cb, 0)) == 1 && tries++ < 100) { crx_rp_hpc_retries++; msleep(1); }
    if (r) return r;
    if (take_semaphore(cx_cpsem, 500) || cx_cp_count == n0) { crx_rp_hpc_lost++; return -2; }
    (void)HPCopy;
    return 0;
#else
    while ((r = HPCopy((void *)dst, (void *)src, len)) == 1 && tries++ < 100) { crx_rp_hpc_retries++; msleep(1); }
    return r;
#endif
}

/* encoder back to Canon: free everything we may still hold, clear the init flag (Canon's next encode re-inits from
 * its own descriptor). Returns FreeAllEncBuffer's code. */
int crx_rp_end(void)
{
    int r = CX_FREEALL();
    msleep(300);
    uint32_t m = MEM(CX_MGR);
    if (m) MEM(m + MGR_INIT0) = 0;
    cx_cfg_bpp = 0;
    return r;
}

/* manager snapshot for the logs: mode, flags, bufs 0/1, init flags id 0..1, resource count, first two resource
 * entries {lower, upper, size, flags}. out[16] */
void crx_rp_snapshot(uint32_t *o)
{
    uint32_t m = MEM(CX_MGR);
    for (int i = 0; i < 16; i++) o[i] = 0;
    o[0] = m;
    if (!m) return;
    o[1] = MEM(m + MGR_MODE); o[2] = MEM(m + MGR_FLAGS); o[3] = MEM(m + MGR_BUF0); o[4] = MEM(m + MGR_BUF1);
    o[5] = MEM(m + MGR_INIT0); o[6] = MEM(m + MGR_INIT0 + 4); o[7] = MEM(m + MGR_RCOUNT);
    for (int k = 0; k < 2; k++)
    {
        o[8 + 4 * k] = MEM(m + MGR_LOWER + 4 * k); o[9 + 4 * k] = MEM(m + MGR_UPPER + 4 * k);
        o[10 + 4 * k] = MEM(m + MGR_SIZE + 4 * k); o[11 + 4 * k] = MEM(m + MGR_RFLAGS + 4 * k);
    }
}

/** \file
 * EOS RP 1.7.0: lift the 29:59 movie limit through a small ROM -> RAM remap.
 *
 * Canon's get_max_millis_for_mov (0xE04FC320, single caller 0xE0435626) loads the limit from two ROM literals:
 *   0xE04FC718 = 1799000 ms (29:59), 0xE04FC71C = 449000 ms (7:29, chosen by the property read in 0xE0577FB4).
 * The caller compares the elapsed time (ms, steps of 1000) for EQUALITY with that value and sends event 6
 * (stop recording) through 0xE04EF5CA. So the new value must stay a multiple of 1000 ms.
 *
 * Remap: the shared ROM -> RAM remap in romremap_rp.c (port of the EOS R fork's romremap_r.c; this file held it
 * until silent_rp.c needed a second page). The 4 KB page 0xE04FC000 is backed by RAM. Setup runs at runtime, the
 * first time the limit (or the silent burst rate) is changed, never at boot unless Silent burst re-applies its saved
 * rate. Nothing is written to flash. Not saved. v2 (build 50): 4 h applied 5 s after every power-on (rl_boot).
 */

#include "dryos.h"
#include "mem.h"
#include "menu.h"
#include "romremap_rp.h"

#define RL_LIT_NORMAL   0xE04FC718      /* 1799000 ms */
#define RL_LIT_HIGHFPS  0xE04FC71C      /* 449000 ms */
#define RL_ORIG_NORMAL  1799000
#define RL_ORIG_HIGHFPS 449000

/* ---- menu ---- */

static int rl_idx = 7;                          /* not saved; v2: 4 h applied 5 s after every power-on (rl_boot) */
static const int rl_minutes[] = { 0, 1, 45, 60, 90, 120, 180, 240 };
#define RL_N ((int)COUNT(rl_minutes))
static int rl_applied = 0;                      /* minutes currently in the RAM page, 0 = Canon */
static char rl_msg[80];

static void rl_apply(void)
{
    int min = rl_minutes[rl_idx];
    if (!rr_on())
    {
        if (min == 0) return;                   /* nothing to undo */
        int err = rr_init();
        if (err) { snprintf(rl_msg, sizeof(rl_msg), "ROM remap failed (%d): %s", err, rr_stage()); return; }
    }
    uint32_t vn = min ? (uint32_t)min * 60000 - 1000 : RL_ORIG_NORMAL;
    uint32_t vh = min ? (uint32_t)min * 60000 - 1000 : RL_ORIG_HIGHFPS;
    uint32_t *ram = (uint32_t *)rr_ram(RL_LIT_NORMAL);
    if (!ram) { snprintf(rl_msg, sizeof(rl_msg), "page 0xE04FC000 not remapped"); return; }
    uint32_t irq = cli();
    ram[0] = vn;                                /* 0xE04FC718 */
    ram[1] = vh;                                /* 0xE04FC71C */
    sei(irq);
    rr_flush(ram, 8);

    /* cpu0 check through the ROM address */
    if (*(volatile uint32_t *)RL_LIT_NORMAL != vn || *(volatile uint32_t *)RL_LIT_HIGHFPS != vh)
    {
        snprintf(rl_msg, sizeof(rl_msg), "cpu0 does not see the new value");
        return;
    }
    rl_applied = min;

    /* cpu1: switch once (shared with silent_rp.c), then check it sees the value */
    int r = rr_cpu1(RL_LIT_NORMAL, vn);
    if (r && rr_on1()) { snprintf(rl_msg, sizeof(rl_msg), "cpu0 OK, cpu1 error %d", r); return; }
    snprintf(rl_msg, sizeof(rl_msg), r ? "cpu0 OK, cpu1 not switched (%d)" : "cpu0 + cpu1 OK", r);
}

/* applied from its own task: the cpu1 check may wait up to 1 s, the GUI must not */
static volatile int rl_busy = 0;
static void rl_task(void *unused)
{
    int done;
    do {
        done = rl_idx;
        rl_apply();
    } while (done != rl_idx);                   /* the value changed again meanwhile */
    rl_busy = 0;
}

static void rl_select(void *priv, int delta)
{
    menu_numeric_toggle(&rl_idx, delta, 0, RL_N - 1);
    if (rl_busy) return;                        /* the running task picks up the new value */
    rl_busy = 1;
    snprintf(rl_msg, sizeof(rl_msg), "applying...");
    task_create("reclimit", 0x1e, 0x1000, rl_task, 0);
}

static MENU_UPDATE_FUNC(rl_update)
{
    int min = rl_minutes[rl_idx];
    if (min == 0) MENU_SET_VALUE("Canon (29:59)");
    else if (min < 60) MENU_SET_VALUE("%d min", min);
    else if (min % 60) MENU_SET_VALUE("%dh%02d", min / 60, min % 60);
    else MENU_SET_VALUE("%d h", min / 60);
    MENU_SET_ENABLED(min != 0);
    if (rl_busy)
        MENU_SET_WARNING(MENU_WARN_INFO, "applying...");
    else if (rl_msg[0])
        MENU_SET_WARNING(rl_applied == min ? MENU_WARN_INFO : MENU_WARN_NOT_WORKING, rl_msg);
}

static struct menu_entry rl_menu[] =
{
    {
        .name    = "Rec time limit",
        .priv    = &rl_idx,
        .max     = RL_N - 1,
        .select  = rl_select,
        .update  = rl_update,
        .help    = "Max length of one movie clip (Canon: 29:59). 1 min is a quick test.",
        .help2   = "Default 4 h, applied 5 s after power-on. Not saved. RAM only, nothing is flashed.",
    },
};

/* v2: default 4 h at every power-on, from its own task once the firmware (and cpu1) is up */
static void rl_boot(void *unused)
{
    msleep(5000);
    if (rl_busy) return;                        /* the user already changed it */
    rl_busy = 1;
    rl_task(0);
}

static void rl_init(void *unused)
{
    menu_add("Movie", rl_menu, COUNT(rl_menu));
    task_create("reclimit_boot", 0x1e, 0x1000, rl_boot, 0);
}

INIT_FUNC(__FILE__, rl_init);

/** \file
 * EOS RP 1.7.0: silent (electronic shutter) burst, v2. Analysis: analyse/silent-burst-rp.md.
 *
 * v1 (test 12) froze the camera when the mode dial was turned: it registered property handlers (among them
 * PROP_SILENT_SHUTTER and PROP_ELECTRIC_SHUTTER, new on this port), ran a background task all the time and re-applied
 * its rate at every boot, so the ROM remap was always active. Without the module (test 13) the dial never froze.
 * v2 therefore has no property handler, no background task, nothing saved and nothing applied at boot: every change
 * is made from the menu, in RAM only, and is gone at power off.
 *
 * Test 12 also showed that SCN Silent shutter mode only offers single shot (EXIF drive 0): a burst rate there has no
 * effect. v2 adds the way the analysis points to: Canon's own silent shutter property in a creative mode, with
 * Canon's continuous drive. [DS+0xBC] = 1 gives shutter mode 2 (electronic) -> SEQ 11 "LvSilent", and the silent
 * shutter itself does not downgrade a continuous drive (0xE0538810).
 *
 * Shoot > H burst (RP) (was Silent burst (RP); v11: silent entries hidden):
 *   Silent shutter  OFF / ON: writes PROP_SILENT_SHUTTER 0x8004007A (value 0/1, 4 bytes) through Canon's
 *                   _prop_request_change, as Canon's GUI_SetSilentShutter 0xE057A0C8 does. Photo mode only.
 *                   Not saved by ML; OFF writes 0 back. Canon may keep the property itself: set OFF before leaving.
 *   Burst rate      Canon (1.0) / 3.0 / 5.0 / 5.5 / 6.0 / 6.5 / 7.0 fps: SEQ 11 fps1000, word 0xE0F6C9CC, through
 *                   the shared ROM -> RAM remap (romremap_rp.c). Not saved: Canon's 1.0 at every power-on.
 *   Burst log       read-only: 30 s window, polls Canon's data store and the shot counter every 10 ms,
 *                   ML/LOGS/SBnn.TXT.
 */

#include "dryos.h"
#include "menu.h"
#include "property.h"
#include "propvalues.h"
#include "fio-ml.h"
#include "version.h"
#include "mem.h"
#include "romremap_rp.h"

extern void _prop_request_change(unsigned property, const void *addr, size_t len);

/* ---- Canon addresses (RP 1.7.0) ---- */
#define SB_TAB_KEY      0xE0F6C9C8      /* period table entry: key = 11 (SEQ LvSilent) */
#define SB_TAB_FPS      0xE0F6C9CC      /* block A word 0: fps1000 = 1000 */
#define SB_ORIG         1000
#define SB_LIT_TAB      0xE06A5E60      /* literal of 0xE06A5C44: table address 0xE0F6C4DC */
#define SB_LIT_1E9      0xE06A5E8C      /* literal of 0xE06A5CAC: 1000000000 */
#define SB_FPS_OVR      0xB848          /* RAM: debug fps override (fps x 10), read only here */
#define SB_DS_PTR       0xB804          /* RAM: pointer to PhotoOperator's data store */
#define SB_PROP_SILENT  0x8004007A      /* PROP_SILENT_SHUTTER (GUI_SetSilentShutter 0xE057A0C8) */

/* Canon data store words sampled by the log (read only) */
static const uint16_t sb_dsoff[] = { 0x13A0, 0x139C, 0x4D8, 0x00C, 0x010, 0x0BC, 0x004, 0x4DC, 0x064, 0x13AC, 0x1370 };
static const char *sb_dsname[] = { "SEQ (11 = LvSilent)", "REL", "shutter mode (2 = electronic)", "effective drive",
                                   "drive setting", "silent copy", "AE mode (0x36 = SCN silent)", "electric shutter",
                                   "DS+0x64 (2/7/8/9 = drive forced single)",
                                   "DS+0x13AC (1 = shutter from table, silent ignored)", "DS+0x1370 (!= 0: no choice)" };
#define SB_DS_N ((int)(sizeof(sb_dsoff) / sizeof(sb_dsoff[0])))
#define DS_SILENT 5
#define DS_DRIVE  4
#define DS_EFF    3
#define DS_AE     6
#define DS_SHUT   2
#define DS_TYPE   9

static uint32_t sb_ds(void)
{
    uint32_t ds = MEM(SB_DS_PTR);
    return (ds >= 0x1000 && ds < 0x40000000 - 0x2000 && !(ds & 3)) ? ds : 0;
}

/* ---- burst rate (ROM remap) ---- */
static const int sb_fps[] = { 0, 3000, 5000, 5500, 6000, 6500, 7000 };   /* fps1000; 0 = Canon (1000) */
#define SB_N ((int)COUNT(sb_fps))
static int sb_sel;                      /* menu choice, not saved */
static volatile int sb_applied;         /* choice currently in the RAM page */
static int sb_err;
static char sb_msg[80];

static uint32_t sb_val(int sel) { return sel > 0 && sel < SB_N ? (uint32_t)sb_fps[sel] : SB_ORIG; }

static int sb_rom_ok(void)
{
    return MEM(SB_TAB_KEY) == 11 && MEM(SB_LIT_TAB) == 0xE0F6C4DC && MEM(SB_LIT_1E9) == 1000000000;
}

/* 0 or a negative step: -1..-14 remap (romremap_rp.c), -20 ROM mismatch, -21 page missing, -22 read-back,
 * -23 word changed by someone else */
static int sb_apply(int sel)
{
    if (sel < 0 || sel >= SB_N) sel = 0;
    if (sel == sb_applied && (sel == 0 || rr_on())) return 0;
    if (!sb_rom_ok()) return -20;
    if (!rr_on())
    {
        if (sel == 0) { sb_applied = 0; return 0; }    /* nothing to undo: no remap for "Canon" */
        int e = rr_init();
        if (e) return e;
    }
    if (MEM(SB_TAB_FPS) != sb_val(sb_applied) && MEM(SB_TAB_FPS) != SB_ORIG) return -23;
    uint32_t *ram = (uint32_t *)rr_ram(SB_TAB_FPS);
    if (!ram) return -21;
    *ram = sb_val(sel);
    rr_flush(ram, 4);
    if (*(volatile uint32_t *)SB_TAB_FPS != sb_val(sel)) return -22;
    sb_applied = sel;
    int r = rr_cpu1(SB_TAB_FPS, sb_val(sel));
    if (r) snprintf(sb_msg, sizeof(sb_msg), "cpu0 OK, cpu1 %s (%d)", rr_on1() ? "error" : "not switched", r);
    else snprintf(sb_msg, sizeof(sb_msg), "cpu0 + cpu1 OK");
    return 0;
}

static volatile int sb_busy;
static void sb_rate_task(void *unused)
{
    int done;
    do {
        done = sb_sel;
        sb_err = sb_apply(done);
        if (sb_err)
        {
            if (sb_err == -20) snprintf(sb_msg, sizeof(sb_msg), "ROM check failed: not RP 1.7.0 tables, nothing written");
            else if (sb_err == -23) snprintf(sb_msg, sizeof(sb_msg), "table word changed by someone else: %d", (int)MEM(SB_TAB_FPS));
            else snprintf(sb_msg, sizeof(sb_msg), "error %d: %s", sb_err, rr_stage());
            sb_sel = sb_applied;
        }
    } while (done != sb_sel && !sb_err);
    sb_busy = 0;
}

/* ---- v8: H burst rate (shutter modes 1 = EFCS / 2 use block A of the same period table; see silent-burst-rp.md §3).
 * SEQ 2 LvHiContiOneshot fps1000 5000 (word 0xE0F6C56C), SEQ 5 LvHiContiServo 4000 (word 0xE0F6C684). Same RAM page
 * as SEQ 11 (0xE0F6C000). Servo keeps Canon's 1 fps margin for AF. RAM only, not saved: Canon again at power-on.
 * Pure mechanical shutter (mode 0) reads block B (-1): not paced by this table, not changed. ---- */
#define HB_KEY_ONE      0xE0F6C568
#define HB_FPS_ONE      0xE0F6C56C
#define HB_KEY_SRV      0xE0F6C680
#define HB_FPS_SRV      0xE0F6C684
#define HB_ORIG_ONE     5000
#define HB_ORIG_SRV     4000
static const int hb_fps[] = { 0, 5500 };   /* One-Shot fps1000; 0 = Canon. v10: capped, 5.5 fps measured ceiling (tests 21-22) */
#define HB_N ((int)COUNT(hb_fps))
static int hb_sel;
static volatile int hb_applied, hb_busy;
static int hb_err;
static char hb_msg[80];

static uint32_t hb_one(int sel) { return sel > 0 && sel < HB_N ? (uint32_t)hb_fps[sel] : HB_ORIG_ONE; }
static uint32_t hb_srv(int sel) { return sel > 0 && sel < HB_N ? (uint32_t)hb_fps[sel] - 1000 : HB_ORIG_SRV; }

/* 0 or a negative step, as sb_apply (-20 ROM mismatch, -21 page, -22 read-back, -23 changed by someone else) */
static int hb_apply(int sel)
{
    if (sel < 0 || sel >= HB_N) sel = 0;
    if (sel == hb_applied && (sel == 0 || rr_on())) return 0;
    if (MEM(HB_KEY_ONE) != 2 || MEM(HB_KEY_SRV) != 5 || MEM(SB_LIT_TAB) != 0xE0F6C4DC || MEM(SB_LIT_1E9) != 1000000000) return -20;
    if (!rr_on())
    {
        if (sel == 0) { hb_applied = 0; return 0; }
        int e = rr_init();
        if (e) return e;
    }
    if ((MEM(HB_FPS_ONE) != hb_one(hb_applied) && MEM(HB_FPS_ONE) != HB_ORIG_ONE) ||
        (MEM(HB_FPS_SRV) != hb_srv(hb_applied) && MEM(HB_FPS_SRV) != HB_ORIG_SRV)) return -23;
    uint32_t *r1 = (uint32_t *)rr_ram(HB_FPS_ONE), *r2 = (uint32_t *)rr_ram(HB_FPS_SRV);
    if (!r1 || !r2) return -21;
    *r1 = hb_one(sel); *r2 = hb_srv(sel);
    rr_flush(r1, 4); rr_flush(r2, 4);
    if (*(volatile uint32_t *)HB_FPS_ONE != hb_one(sel) || *(volatile uint32_t *)HB_FPS_SRV != hb_srv(sel)) return -22;
    hb_applied = sel;
    int r = rr_cpu1(HB_FPS_ONE, hb_one(sel));
    if (!r) r = rr_cpu1(HB_FPS_SRV, hb_srv(sel));
    if (r) snprintf(hb_msg, sizeof(hb_msg), "cpu0 OK, cpu1 %s (%d)", rr_on1() ? "error" : "not switched", r);
    else snprintf(hb_msg, sizeof(hb_msg), "cpu0 + cpu1 OK: One-Shot %d.%d, Servo %d.%d fps", (int)hb_one(sel) / 1000,
                  (int)(hb_one(sel) / 100) % 10, (int)hb_srv(sel) / 1000, (int)(hb_srv(sel) / 100) % 10);
    return 0;
}

/* ---- v9: H burst StabilizeTime (block A +0xC). PoStillState 0xE062896C: next release = max(previous release + period,
 * event time [MEM(0xB854)+0xA0] + StabilizeTime 0xE06A5D6A). Test 21: the event comes ~123 ms after a release, so
 * One-Shot (59 ms) floors at ~182 ms and Servo (109 ms) at ~232 ms, whatever the period. RAM only, not saved. ---- */
#define HD_STB_ONE      0xE0F6C578      /* SEQ 2 block A +0xC = 59000 */
#define HD_STB_SRV      0xE0F6C690      /* SEQ 5 block A +0xC = 109000 */
#define HD_ORIG_ONE     59000
#define HD_ORIG_SRV     109000
static const int hd_one_us[] = { HD_ORIG_ONE, 40000, 20000, 10000, 0 };
static const int hd_srv_us[] = { HD_ORIG_SRV, 80000, 59000, 40000, 20000 };
#define HD_N ((int)COUNT(hd_one_us))
static int hd_sel;
static volatile int hd_applied, hd_busy;
static int hd_err;
static char hd_msg[80];

static int hd_apply(int sel)
{
    if (sel < 0 || sel >= HD_N) sel = 0;
    if (sel == hd_applied && (sel == 0 || rr_on())) return 0;
    if (MEM(HB_KEY_ONE) != 2 || MEM(HB_KEY_SRV) != 5 || MEM(SB_LIT_TAB) != 0xE0F6C4DC) return -20;
    if (!rr_on())
    {
        if (sel == 0) { hd_applied = 0; return 0; }
        int e = rr_init();
        if (e) return e;
    }
    if ((MEM(HD_STB_ONE) != (uint32_t)hd_one_us[hd_applied] && MEM(HD_STB_ONE) != HD_ORIG_ONE) ||
        (MEM(HD_STB_SRV) != (uint32_t)hd_srv_us[hd_applied] && MEM(HD_STB_SRV) != HD_ORIG_SRV)) return -23;
    uint32_t *r1 = (uint32_t *)rr_ram(HD_STB_ONE), *r2 = (uint32_t *)rr_ram(HD_STB_SRV);
    if (!r1 || !r2) return -21;
    *r1 = hd_one_us[sel]; *r2 = hd_srv_us[sel];
    rr_flush(r1, 4); rr_flush(r2, 4);
    if (*(volatile uint32_t *)HD_STB_ONE != (uint32_t)hd_one_us[sel] || *(volatile uint32_t *)HD_STB_SRV != (uint32_t)hd_srv_us[sel]) return -22;
    hd_applied = sel;
    int r = rr_cpu1(HD_STB_ONE, hd_one_us[sel]);
    if (!r) r = rr_cpu1(HD_STB_SRV, hd_srv_us[sel]);
    if (r) snprintf(hd_msg, sizeof(hd_msg), "cpu0 OK, cpu1 %s (%d)", rr_on1() ? "error" : "not switched", r);
    else snprintf(hd_msg, sizeof(hd_msg), "cpu0 + cpu1 OK: One-Shot %d ms, Servo %d ms", hd_one_us[sel] / 1000, hd_srv_us[sel] / 1000);
    return 0;
}

static void hd_task(void *unused)
{
    int done;
    do {
        done = hd_sel;
        hd_err = hd_apply(done);
        if (hd_err)
        {
            if (hd_err == -20) snprintf(hd_msg, sizeof(hd_msg), "ROM check failed: not RP 1.7.0 tables, nothing written");
            else if (hd_err == -23) snprintf(hd_msg, sizeof(hd_msg), "table words changed by someone else: %d / %d",
                                             (int)MEM(HD_STB_ONE), (int)MEM(HD_STB_SRV));
            else snprintf(hd_msg, sizeof(hd_msg), "error %d: %s", hd_err, rr_stage());
            hd_sel = hd_applied;
        }
    } while (done != hd_sel && !hd_err);
    hd_busy = 0;
}

static void hb_task(void *unused)
{
    int done;
    do {
        done = hb_sel;
        hb_err = hb_apply(done);
        if (hb_err)
        {
            if (hb_err == -20) snprintf(hb_msg, sizeof(hb_msg), "ROM check failed: not RP 1.7.0 tables, nothing written");
            else if (hb_err == -23) snprintf(hb_msg, sizeof(hb_msg), "table words changed by someone else: %d / %d",
                                             (int)MEM(HB_FPS_ONE), (int)MEM(HB_FPS_SRV));
            else snprintf(hb_msg, sizeof(hb_msg), "error %d: %s", hb_err, rr_stage());
            hb_sel = hb_applied;
        }
    } while (done != hb_sel && !hb_err);
    hb_busy = 0;
}

/* ---- silent shutter property ---- */
static int ss_sel;                      /* menu choice, not saved */
static char ss_msg[80];
static volatile int ss_busy;

static int sb_photo_mode(void) { return lv_movie_select != LVMS_ENABLE_MOVIE; }

static void ss_task(void *unused)
{
    int want = ss_sel ? 1 : 0;
    uint32_t ds = sb_ds();
    int before = ds ? (int)MEM(ds + sb_dsoff[DS_SILENT]) : -1;
    static int v;
    v = want;
    _prop_request_change(SB_PROP_SILENT, &v, 4);
    int now = before;
    for (int i = 0; i < 20; i++)        /* PhotoOperator's copy follows the property (handler 0xE0626846) */
    {
        msleep(50);
        ds = sb_ds();
        now = ds ? (int)MEM(ds + sb_dsoff[DS_SILENT]) : -1;
        if (now == want) break;
    }
    int shut = ds ? (int)MEM(ds + 0x4D8) : -1;
    snprintf(ss_msg, sizeof(ss_msg), "wrote %d: Canon copy %d -> %d, shutter mode %d", want, before, now, shut);
    ss_busy = 0;
}

/* ---- drive in SCN Silent shutter mode (v3) ----
 * Test 14: Silent shutter ON never gave a silent picture in M, and SCN Silent shutter mode only offers single shot.
 * Canon's engine allows a continuous drive with the electronic shutter (MaxSet 0xE062809A, no downgrade for the
 * silent shutter in 0xE0538810); only the GUI of AE mode 0x36 offers single shot. This writes PROP_DRIVE 0x80000003
 * (as ML's drive menu does on other models) while the AE mode is 0x36. Canon writes back its own drive when the
 * mode changes; "Canon" writes 0 (single). */
static const int dr_val[] = { 0, 0x04, 0x14 };      /* single, high speed, silent continuous */
#define DR_N ((int)COUNT(dr_val))
static int dr_sel;                      /* menu choice, not saved */
static char dr_msg[80];
static volatile int dr_busy;

static int sb_ds_word(int i) { uint32_t ds = sb_ds(); return ds ? (int)MEM(ds + sb_dsoff[i]) : -1; }

/* v6: test 17 showed Canon puts its own value back at half-press (the silent word went 1 -> 0 -> 1 in SB02), and a
 * one-time write (v3/v4) is lost that way. While a value is selected, a task holds [DS+0x10] (drive setting) every
 * 10 ms in AE mode 0x36; "Canon" or another mode stops it and puts back the value found. No property write. */
static volatile int dr_fix;

static void dr_task(void *unused)
{
    int orig = sb_ds_word(DS_DRIVE);
    dr_fix = 0;
    snprintf(dr_msg, sizeof(dr_msg), "holding: drive 0x%x -> 0x%x", orig, dr_val[dr_sel]);
    while (dr_sel > 0 && dr_sel < DR_N && sb_ds_word(DS_AE) == 0x36 && sb_photo_mode())
    {
        uint32_t ds = sb_ds();
        int v = dr_val[dr_sel];
        if (ds && (int)MEM(ds + sb_dsoff[DS_DRIVE]) != v) { MEM(ds + sb_dsoff[DS_DRIVE]) = v; dr_fix++; }
        msleep(10);
    }
    uint32_t ds = sb_ds();
    int back = ds && sb_ds_word(DS_AE) == 0x36;
    if (back) MEM(ds + sb_dsoff[DS_DRIVE]) = orig;
    snprintf(dr_msg, sizeof(dr_msg), "%s; Canon rewrote the drive %d x", back ? "stopped, drive put back" : "stopped (mode changed)", dr_fix);
    dr_sel = 0;
    dr_busy = 0;
}

static void dr_select(void *priv, int delta)
{
    if (sb_ds_word(DS_AE) != 0x36 && !dr_busy) { snprintf(dr_msg, sizeof(dr_msg), "SCN Silent shutter mode only: nothing written"); return; }
    menu_numeric_toggle(&dr_sel, delta, 0, DR_N - 1);
    if (dr_busy || dr_sel == 0) return;    /* the running task follows dr_sel, and stops at 0 */
    dr_busy = 1;
    task_create("silent_drive", 0x1e, 0x1000, dr_task, 0);
}

static MENU_UPDATE_FUNC(dr_update)
{
    static const char *nm[] = { "Canon (single)", "High speed (0x04)", "Silent cont. (0x14)" };
    MENU_SET_VALUE("%s", nm[dr_sel >= 0 && dr_sel < DR_N ? dr_sel : 0]);
    MENU_SET_RINFO("now 0x%x, eff 0x%x", sb_ds_word(DS_DRIVE), sb_ds_word(DS_EFF));
    MENU_SET_ENABLED(dr_sel != 0);
    if (dr_busy) MENU_SET_WARNING(MENU_WARN_INFO, "%s, rewritten %d x", dr_msg, dr_fix);
    else if (sb_ds_word(DS_AE) != 0x36) MENU_SET_WARNING(MENU_WARN_ADVICE, "Mode dial SCN, scene Silent shutter mode first.");
    else if (dr_msg[0]) MENU_SET_WARNING(MENU_WARN_INFO, dr_msg);
}

/* ---- factory silent switch (v5) ----
 * Test 15: PROP_SILENT_SHUTTER is refused outside SCN Silent shutter mode (Canon copy stays 0 in M). Canon's factory
 * command "po.set sr" (0xE05FDE1A) only stores its argument in [DS+0xBC], the word the shutter mode choice reads.
 * Test 16: that alone stayed mechanical. The choice (0xE0538810, at each release) first tests [DS+0x13AC]: when it is
 * 1, the shutter mode comes straight from the table 0xE0F6DB00 ({1,1,0,..}: 1 = EFCS, the mode 1 seen in M in
 * test 15) and [DS+0xBC] is never read (0xE05388C8). With [DS+0x13AC] != 1 the order is AE 0x36, then [DS+0xBC] == 1
 * -> shutter mode 2. While ON, a task holds [DS+0xBC] = 1 and [DS+0x13AC] = 0 every 10 ms (Canon rewrites them on
 * some events); OFF puts back the values found. P/Tv/Av/M only; it stops by itself in another mode. RAM only. */
static volatile int fs_sel, fs_run;
static char fs_msg[80];
static int fs_old_bc, fs_old_ac;
static volatile int fs_fix_bc, fs_fix_ac;   /* how many times Canon's value had to be put back */

static int fs_mode_ok(void) { int ae = sb_ds_word(DS_AE); return ae >= 0 && ae <= 3 && sb_photo_mode(); }

static void fs_task(void *unused)
{
    fs_fix_bc = fs_fix_ac = 0;
    while (fs_sel && fs_mode_ok())
    {
        uint32_t ds = sb_ds();
        if (ds)
        {
            if (MEM(ds + 0xBC) != 1) { MEM(ds + 0xBC) = 1; fs_fix_bc++; }
            if (MEM(ds + 0x13AC) == 1) { MEM(ds + 0x13AC) = 0; fs_fix_ac++; }
        }
        msleep(10);
    }
    uint32_t ds = sb_ds();
    if (ds && fs_mode_ok()) { MEM(ds + 0xBC) = fs_old_bc; MEM(ds + 0x13AC) = fs_old_ac; }
    snprintf(fs_msg, sizeof(fs_msg), "%s; Canon rewrote silent %d x, type %d x", fs_sel ? "stopped: mode changed" : "OFF, restored",
             fs_fix_bc, fs_fix_ac);
    fs_sel = 0;
    fs_run = 0;
}

static void fs_select(void *priv, int delta)
{
    if (fs_run) { fs_sel = 0; return; }     /* the task restores and stops */
    if (!sb_ds() || !fs_mode_ok()) { snprintf(fs_msg, sizeof(fs_msg), "P/Tv/Av/M photo mode only (AE %x): nothing written", sb_ds_word(DS_AE)); return; }
    fs_old_bc = sb_ds_word(DS_SILENT);
    fs_old_ac = sb_ds_word(DS_TYPE);
    fs_sel = 1;
    fs_run = 1;
    snprintf(fs_msg, sizeof(fs_msg), "ON: silent %d -> 1, DS+0x13AC %d -> %d; hold the shutter, then check the shutter mode",
             fs_old_bc, fs_old_ac, fs_old_ac == 1 ? 0 : fs_old_ac);
    task_create("silent_force", 0x1e, 0x1000, fs_task, 0);
}

static MENU_UPDATE_FUNC(fs_update)
{
    MENU_SET_VALUE(fs_sel ? "ON" : "OFF");
    MENU_SET_RINFO("mode %d", sb_ds_word(DS_SHUT));
    MENU_SET_ENABLED(fs_sel);
    if (fs_msg[0]) MENU_SET_WARNING(MENU_WARN_INFO, fs_msg);
    else MENU_SET_WARNING(MENU_WARN_INFO, "Experimental. Canon's drive H + this = silent burst? Err/freeze: pull the battery.");
}

/* live view of Canon's state, shown on the submenu entries */
static MENU_UPDATE_FUNC(st_update)
{
    MENU_SET_VALUE("AE 0x%x", sb_ds_word(DS_AE));
    MENU_SET_WARNING(MENU_WARN_INFO, "Canon now: shutter mode %d (2 = electronic), silent %d, drive 0x%x, effective 0x%x, "
                     "DS+0x64 %d, DS+0x13AC %d", sb_ds_word(DS_SHUT), sb_ds_word(DS_SILENT), sb_ds_word(DS_DRIVE),
                     sb_ds_word(DS_EFF), sb_ds_word(8), sb_ds_word(DS_TYPE));
}

/* ---- burst log (read only, polling: no property handler) ---- */
#define SB_EV_MAX 800
#define SB_FR_MAX 512
struct sb_event { uint32_t ms; uint16_t idx; uint32_t v; };
static volatile int sb_log_busy, sb_armed;
static char sb_last[64];

static void sb_log_state(FILE *f, const char *when)
{
    uint32_t ds = sb_ds();
    my_fprintf(f, "%s: lv %d, lv_movie_select %d, shooting_mode %d, drive_mode 0x%x, shots %d\n", when, lv ? 1 : 0,
               (int)lv_movie_select, shooting_mode, (unsigned)drive_mode, total_shots_count);
    if (ds)
        for (int i = 0; i < SB_DS_N; i++)
            my_fprintf(f, "   DS+0x%x %s = %d (0x%x)\n", sb_dsoff[i], sb_dsname[i], (int)MEM(ds + sb_dsoff[i]),
                       (unsigned)MEM(ds + sb_dsoff[i]));
    uint32_t v = MEM(SB_TAB_FPS);
    my_fprintf(f, "   SEQ 11 fps1000 (0xE0F6C9CC) %d = planned period %d us; RAM override 0xB848 = %d; rate %s; "
                  "remap cpu0 %d cpu1 %d; silent shutter menu %s (%s); force electronic %s (%s); SCN drive (%s)\n",
               (int)v, v ? (int)(1000000000u / v) : 0, (int)MEM(SB_FPS_OVR), sb_applied ? "patched" : "Canon",
               rr_on(), rr_on1(), ss_sel ? "ON" : "OFF", ss_msg[0] ? ss_msg : "not written", fs_sel ? "ON" : "OFF",
               fs_msg[0] ? fs_msg : "-", dr_msg[0] ? dr_msg : "-");
    my_fprintf(f, "   H burst: SEQ 2 One-Shot fps1000 %d, SEQ 5 Servo fps1000 %d (Canon 5000 / 4000), menu %s (%s)\n",
               (int)MEM(HB_FPS_ONE), (int)MEM(HB_FPS_SRV), hb_applied ? "patched" : "Canon", hb_msg[0] ? hb_msg : "-");
    my_fprintf(f, "   H burst delay (StabilizeTime): SEQ 2 %d us, SEQ 5 %d us (Canon 59000 / 109000), menu %s\n",
               (int)MEM(HD_STB_ONE), (int)MEM(HD_STB_SRV), hd_applied ? "patched" : "Canon");
}

static void sb_log_task(void *unused)
{
    char name[48];
    const char *why = "time limit (30 s)";
    struct sb_event *ev = 0;
    uint32_t *fr = 0;
    int nev = 0, nover = 0, nfr = 0;
    for (int i = 0; i < 600 && gui_menu_shown(); i++) msleep(100);
    if (gui_menu_shown()) { snprintf(sb_last, sizeof(sb_last), "menu still open, not started"); goto done; }
    msleep(300);
    ev = malloc(SB_EV_MAX * sizeof(*ev));
    fr = malloc(SB_FR_MAX * sizeof(*fr));
    if (!ev || !fr) { snprintf(sb_last, sizeof(sb_last), "out of memory"); goto done; }

    uint32_t dsv[SB_DS_N];
    int primed = 0, shots0 = total_shots_count, last_shots = shots0;
    uint32_t t0 = get_ms_clock(), t_last_shot = t0;
    sb_armed = 1;
    NotifyBox(4000, "Burst log: hold the shutter now (30 s, ML menu = stop)");
    while ((int)(get_ms_clock() - t0) < 30000)
    {
        msleep(10);
        uint32_t now = get_ms_clock();
        uint32_t ds = sb_ds();
        if (ds)
        {
            for (int i = 0; i < SB_DS_N; i++)
            {
                uint32_t v = MEM(ds + sb_dsoff[i]);
                if (primed && v == dsv[i]) continue;
                dsv[i] = v;
                if (nev < SB_EV_MAX) { ev[nev].ms = now; ev[nev].idx = i; ev[nev].v = v; nev++; } else nover++;
            }
            primed = 1;
        }
        int s = total_shots_count;
        if (s != last_shots)
        {
            if (nfr < SB_FR_MAX) fr[nfr++] = now;
            last_shots = s;
            t_last_shot = now;
        }
        if (gui_menu_shown()) { why = "stopped (ML menu opened)"; break; }
    }
    sb_armed = 0;
    int win = (int)(get_ms_clock() - t0);
    /* Canon may still be writing the burst: let the counter rest for 3 s (max 30 s) before any card I/O */
    for (int t = 0; t < 30000 && (int)(get_ms_clock() - t_last_shot) < 3000; t += 100) msleep(100);

    FIO_CreateDirectory("ML/LOGS");
    int num = get_numbered_file_name("ML/LOGS/SB%02d.TXT", 99, name, sizeof(name));
    if (num < 0) num = 99;
    FILE *f = FIO_CreateFile(name);
    if (!f) { snprintf(sb_last, sizeof(sb_last), "cannot create %s", name); goto done; }

    my_fprintf(f, "Silent burst (RP 1.7.0) burst log v6 (polling, no property handler), build %s\n", build_version);
    my_fprintf(f, "window %d ms, %s; shots +%d\n", win, why, total_shots_count - shots0);
    sb_log_state(f, "end");

    int imin = 0, imax = 0, isum = 0, nint = 0;
    my_fprintf(f, "\nframes (shot counter changes, 10 ms polling): %d\nframe t_ms interval_ms\n", nfr);
    for (int i = 0; i < nfr; i++)
    {
        int itv = i ? (int)(fr[i] - fr[i - 1]) : 0;
        my_fprintf(f, "%5d %7d %8d\n", i + 1, (int)(fr[i] - t0), itv);
        if (i && itv < 1500)
        {
            if (!nint || itv < imin) imin = itv;
            if (!nint || itv > imax) imax = itv;
            isum += itv;
            nint++;
        }
    }
    if (nint)
    {
        int mean = isum / nint;
        my_fprintf(f, "interval ms (%d, gaps over 1.5 s left out): min %d, mean %d, max %d = %d.%02d fps at the mean\n",
                   nint, imin, mean, imax, 1000 / MAX(1, mean), (100000 / MAX(1, mean)) % 100);
        snprintf(sb_last, sizeof(sb_last), "%d frames, mean %d ms = %d.%02d fps", nfr, mean, 1000 / MAX(1, mean),
                 (100000 / MAX(1, mean)) % 100);
    }
    else
        snprintf(sb_last, sizeof(sb_last), "%d frame(s), no interval", nfr);

    my_fprintf(f, "\nCanon data store changes (%d%s): t_ms name value\n", nev, nover ? ", buffer FULL" : "");
    for (int i = 0; i < nev; i++)
        my_fprintf(f, "%7d %s %d (0x%x)\n", (int)(ev[i].ms - t0), sb_dsname[ev[i].idx], (int)ev[i].v, (unsigned)ev[i].v);
    FIO_CloseFile(f);
    NotifyBox(4000, "Burst log: %s -> %s", sb_last, name + (name[0] == 'M' ? 8 : 0));
done:
    sb_armed = 0;
    if (ev) free(ev);
    if (fr) free(fr);
    sb_log_busy = 0;
}

/* ---- menu ---- */
static void sb_rate_select(void *priv, int delta)
{
    menu_numeric_toggle(&sb_sel, delta, 0, SB_N - 1);
    if (sb_busy) return;                /* the running task picks up the new value */
    sb_busy = 1;
    sb_err = 0;
    snprintf(sb_msg, sizeof(sb_msg), "applying...");
    task_create("silent_rate", 0x1e, 0x1000, sb_rate_task, 0);
}

static MENU_UPDATE_FUNC(sb_rate_update)
{
    int v = sb_val(sb_sel);
    if (sb_sel == 0) MENU_SET_VALUE("Canon (1.0 fps)");
    else MENU_SET_VALUE("%d.%d fps", v / 1000, (v / 100) % 10);
    MENU_SET_ENABLED(sb_sel != 0);
    if (sb_busy) MENU_SET_WARNING(MENU_WARN_INFO, "applying...");
    else if (sb_err) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, sb_msg);
    else if (sb_msg[0] && sb_applied) MENU_SET_WARNING(MENU_WARN_INFO, sb_msg);
}

static void hb_select(void *priv, int delta)
{
    menu_numeric_toggle(&hb_sel, delta, 0, HB_N - 1);
    if (hb_busy) return;
    hb_busy = 1;
    hb_err = 0;
    snprintf(hb_msg, sizeof(hb_msg), "applying...");
    task_create("hburst_rate", 0x1e, 0x1000, hb_task, 0);
}

static MENU_UPDATE_FUNC(hb_update)
{
    if (hb_sel == 0) MENU_SET_VALUE("Canon (5.0 / Servo 4.0)");
    else MENU_SET_VALUE("%d.%d fps (Servo %d.%d)", (int)hb_one(hb_sel) / 1000, (int)(hb_one(hb_sel) / 100) % 10,
                        (int)hb_srv(hb_sel) / 1000, (int)(hb_srv(hb_sel) / 100) % 10);
    MENU_SET_ENABLED(hb_sel != 0);
    if (hb_busy) MENU_SET_WARNING(MENU_WARN_INFO, "applying...");
    else if (hb_err) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, hb_msg);
    else if (hb_msg[0] && hb_applied) MENU_SET_WARNING(MENU_WARN_INFO, hb_msg);
}

static void hd_select(void *priv, int delta)
{
    menu_numeric_toggle(&hd_sel, delta, 0, HD_N - 1);
    if (hd_busy) return;
    hd_busy = 1;
    hd_err = 0;
    snprintf(hd_msg, sizeof(hd_msg), "applying...");
    task_create("hburst_stab", 0x1e, 0x1000, hd_task, 0);
}

static MENU_UPDATE_FUNC(hd_update)
{
    if (hd_sel == 0) MENU_SET_VALUE("Canon (59 / Servo 109 ms)");
    else MENU_SET_VALUE("%d ms (Servo %d)", hd_one_us[hd_sel] / 1000, hd_srv_us[hd_sel] / 1000);
    MENU_SET_ENABLED(hd_sel != 0);
    if (hd_busy) MENU_SET_WARNING(MENU_WARN_INFO, "applying...");
    else if (hd_err) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, hd_msg);
    else if (hd_msg[0] && hd_applied) MENU_SET_WARNING(MENU_WARN_INFO, hd_msg);
}

static void ss_select(void *priv, int delta)
{
    if (ss_busy) return;
    if (!sb_photo_mode()) { snprintf(ss_msg, sizeof(ss_msg), "photo mode only: nothing written"); return; }
    ss_sel = !ss_sel;
    ss_busy = 1;
    snprintf(ss_msg, sizeof(ss_msg), "writing...");
    task_create("silent_prop", 0x1e, 0x1000, ss_task, 0);
}

static MENU_UPDATE_FUNC(ss_update)
{
    uint32_t ds = sb_ds();
    int cur = ds ? (int)MEM(ds + sb_dsoff[DS_SILENT]) : -1;
    MENU_SET_VALUE(ss_sel ? "ON" : "OFF");
    MENU_SET_RINFO("Canon %d", cur);
    MENU_SET_ENABLED(ss_sel);
    if (ss_busy) MENU_SET_WARNING(MENU_WARN_INFO, "writing...");
    else if (!sb_photo_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Photo mode only (P/Tv/Av/M).");
    else if (ss_msg[0]) MENU_SET_WARNING(MENU_WARN_INFO, ss_msg);
}

static void sb_log_select(void *priv, int delta)
{
    if (sb_log_busy) return;
    sb_log_busy = 1;
    gui_stop_menu();
    task_create("silent_log", 0x1e, 0x2000, sb_log_task, 0);
}

static MENU_UPDATE_FUNC(sb_log_update)
{
    if (sb_log_busy) MENU_SET_VALUE("%s", sb_armed ? "recording" : "waiting");
    else if (sb_last[0]) MENU_SET_WARNING(MENU_WARN_INFO, "last: %s", sb_last);
}

static MENU_UPDATE_FUNC(sb_main_update)
{
    if (hb_applied) MENU_SET_VALUE("H %d.%d fps", (int)hb_one(hb_applied) / 1000, (int)(hb_one(hb_applied) / 100) % 10);
    else MENU_SET_VALUE("Canon");
    MENU_SET_ENABLED(sb_applied || ss_sel || hb_applied || hd_applied);
}

static struct menu_entry sb_menu[] =
{
    {
        .name    = "H burst (RP)",
        .select  = menu_open_submenu,
        .update  = sb_main_update,
        .help    = "Canon H drive burst rate (RP). No permanent task, nothing saved, nothing at boot.",
        .help2   = "v11: silent shutter / silent burst rate removed from the menu (no electronic burst on the RP).",
        .children = (struct menu_entry[]) {
            {
                .name    = "Canon state",
                .update  = st_update,
                .icon_type = IT_ALWAYS_ON,
                .help    = "Read-only: Canon's PhotoOperator data store, refreshed while the menu is open.",
                .help2   = "Shutter mode 2 = electronic (silent). Effective drive 0 / 0x13 = single shot.",
            },
#if 0   /* test 15-18: both froze the camera after one frame (no electronic burst on the RP) */
            {
                .name    = "SCN silent drive",
                .select  = dr_select,
                .update  = dr_update,
                .help    = "SCN Silent shutter mode: writes Canon's drive property (the GUI only offers single shot).",
                .help2   = "Try High speed first, then Silent cont. Canon = single. Not saved by ML.",
            },
            {
                .name    = "Force electronic",
                .select  = fs_select,
                .update  = fs_update,
                .help    = "P/Tv/Av/M, factory silent switch held. Test 17: 1 electronic frame, then the camera froze.",
                .help2   = "RAM only, undone by OFF, a mode change or power off. Use with Canon's drive H.",
            },
#endif
#if 0   /* v11: silent part removed from the menu (code kept) */
            {
                .name    = "Silent shutter",
                .select  = ss_select,
                .update  = ss_update,
                .help    = "Canon's silent (electronic) shutter property 0x8004007A, as Canon's own setter writes it.",
                .help2   = "Photo mode only. Not saved by ML: set OFF before leaving or switching off.",
            },
            {
                .name    = "Burst rate",
                .priv    = &sb_sel,
                .max     = SB_N - 1,
                .select  = sb_rate_select,
                .update  = sb_rate_update,
                .help    = "Planned rate of a silent burst (Canon table word 0xE0F6C9CC). Not saved: Canon at power-on.",
                .help2   = "RAM only (ROM page remap), nothing flashed. The sensor/buffer may cap the real rate.",
            },
#endif
            {
                .name    = "H burst rate",
                .priv    = &hb_sel,
                .max     = HB_N - 1,
                .select  = hb_select,
                .update  = hb_update,
                .help    = "Canon's H continuous drive (EFCS, Canon's default shutter): One-Shot 5.0 / Servo 4.0 fps -> 5.5.",
                .help2   = "RAM only, not saved: Canon again at power-on. Shutter = mechanical is not paced by this table.",
            },
#if 0   /* v10: hidden, no measured gain (test 22) */
            {
                .name    = "H burst delay",
                .priv    = &hd_sel,
                .max     = HD_N - 1,
                .select  = hd_select,
                .update  = hd_update,
                .help    = "Canon's wait after each frame's processing (StabilizeTime): the real floor of the H burst.",
                .help2   = "Lower = faster (with H burst rate 8.0). Check exposure / AF of the frames. RAM only, not saved.",
            },
#endif
            {
                .name    = "Burst log",
                .select  = sb_log_select,
                .update  = sb_log_update,
                .icon_type = IT_ACTION,
                .help    = "Read-only: hold the shutter within 30 s; frame times to ML/LOGS/SBnn.TXT.",
                .help2   = "Polls Canon's SEQ / shutter mode / drive / silent copy every 10 ms. No writes.",
            },
            MENU_EOL,
        },
    },
};

static void sb_init(void *unused)
{
    menu_add("Shoot", sb_menu, COUNT(sb_menu));
}

INIT_FUNC(__FILE__, sb_init);

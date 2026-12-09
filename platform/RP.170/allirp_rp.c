/** \file
 * EOS RP 1.7.0: ALL-I Full HD (EOS R feature hidden by the RP's movie-size menu).
 *
 * Validated on 2026-12-08 (test 6, v6): FHD 25p ALL-I 88 Mbit/s, FHD 50p ALL-I 178 Mbit/s, every frame an IDR.
 *
 * Movie > ALL-I (RP): OFF / ON, saved in ML's config.
 * When ON, a background task writes to the movie-size setting 0x80000058 the ALL-I row that Canon's own table (ROM)
 * has for the same size and frame rate (e.g. FHD 25p IPB -> {0, 0, 2500, 1, 0, 1, 1, 0}):
 *  - at start-up, and each time Canon's menus close (0.3 s after), in movie mode, from a FHD IPB / IPB Light setting.
 *    4K and the other modes are left untouched.
 * Canon saves this setting at power-off and its movie-size menu has no ALL-I cell, so the IPB setting is put back:
 *  - when Canon's menu or Q menu has been open 0.5 s (ML's own menu also sets gui_state 1: told apart with
 *    gui_menu_shown());
 *  - at power-off (PROP_SHUTDOWN_REASON / PROP_TERMINATE_SHUT_REQ);
 *  - when the option is turned OFF;
 *  - at the next start-up if the camera stopped with ALL-I set (pulled battery, crash): copy in ML/SETTINGS/ALLIRP.BAK.
 * Then, at menu close, ALL-I is applied again to whatever FHD IPB setting the user picked.
 *
 * Movie > ALL-I (RP) > Log video settings: read-only report in ML/LOGS/ALLInn.TXT (settings, Canon row, H.264 profile
 * table, history of the properties and of the ALL-I events).
 *
 * Writes go through Canon's _prop_request_change for this single property only. CONFIG_PROP_REQUEST_CHANGE stays
 * off for the rest of ML. No ROM patch, no RAM write.
 *
 * History: v1-v5 manual test (detection fixes: lv_movie_select instead of shooting_mode, no lv gate, time-lapse is
 * the first byte only); v6 event journal; v7 automatic option; v8 (with rawrec_rp.c stage 3): no ALL-I apply while
 * Movie > RAW video (RP) is ON or a RAW recording / test runs (a movie-size change restarts LiveView), no restore while
 * a RAW recording runs (deferred until it ends; the power-off restore is unchanged); alli_rp_movie_setting() lets the
 * RAW video menu show Canon's movie size and rate.
 */

#include "dryos.h"
#include "menu.h"
#include "bmp.h"
#include "fio-ml.h"
#include "shoot.h"
#include "propvalues.h"
#include "version.h"
#include "property.h"
#include "config.h"

#define AI_PROP_SIZE   0x80000058       /* movie rec size setting (menu value), 32 B */
#define AI_PROP_VMODE  0x80000039       /* PROP_VIDEO_MODE, active value, 40 B */
#define AI_PROP_TL     0x80040064       /* time-lapse movie settings, 20 B; Canon reads only byte 0 (0xE0722A90) */
#define AI_PROP_HFR    0x8004006B       /* high frame rate on/off */
#define AI_PROP_SHUT   0x8002005B       /* PROP_SHUTDOWN_REASON (D678: != 0 at power-off) */
#define AI_PROP_TERM   0x80010001       /* PROP_TERMINATE_SHUT_REQ (0 = request) */
#define AI_PROP_GUI    0x80020000       /* PROP_GUI_STATE (0 idle, 1 menu / play / ML menu, 9 Q menu) */

#define AI_ROWS_NTSC   0xE0F75B20       /* Canon mode table, 9 words a row: {index, mode, size, rate, gop, 0, St, 1, light} */
#define AI_ROWS_PAL    0xE0F75E5C
#define AI_N_NTSC      23
#define AI_N_PAL       18
#define AI_H264_OBJ    0xE9FC           /* H.264 profile table object: [+4] = 60 entries of 0x14C B, key at +0x60 (0xE06AA074) */

#define AI_BAK         "ML/SETTINGS/ALLIRP.BAK"
#define AI_MAGIC       0x494C4C41       /* "ALLI" */

/* history event codes (instead of a property id) */
#define AI_EV_APPLY    1
#define AI_EV_RESTORE  2
#define AI_EV_CANON    3                /* Canon changed the setting while ALL-I was on */

extern void _prop_request_change(unsigned property, const void *addr, size_t len);
extern int rawrec_rp_busy(void);                /* rawrec_rp.c: a RAW recording / test is running */
extern int rawrec_rp_holds_movie_size(void);    /* rawrec_rp.c: RAW video ON or busy: don't change the movie size */

static CONFIG_INT("alli.auto", ai_auto, 0);

/* last values seen by the property handlers */
static uint32_t ms_cur[8];   static volatile int ms_len = -1;
static uint32_t vm_cur[10];  static volatile int vm_len = -1;
static uint32_t tl_cur[5];   static volatile int tl_len = -1;
static volatile uint32_t hfr_cur = 0xFFFFFFFF;
static volatile int gui_prev = -1;

/* state */
static uint32_t ms_orig[8];             /* Canon's IPB setting, written back at restore */
static uint32_t ms_target[8];           /* the ALL-I row we wrote */
static uint32_t bak_written[8];         /* content of ALLIRP.BAK on the card (avoids rewriting it) */
static int bak_valid = 0;
static volatile int ai_active = 0;      /* 1 while 0x80000058 holds our ALL-I row */
static volatile int ai_shutdown = 0;
static volatile int ai_busy = 0;
static char ai_status[64] = "";
static char ai_restore_why[32] = "";

/* last property changes and events (ring buffer), written to the log */
#define AI_HIST 64
static struct { int t; uint32_t prop; uint32_t w[8]; } ai_hist[AI_HIST];
static volatile int ai_hist_n = 0;      /* total count; entry i is at i % AI_HIST */

static void ai_hist_add(uint32_t prop, const uint32_t *buf, int words)
{
    int i = ai_hist_n % AI_HIST;
    ai_hist[i].t = get_ms_clock();
    ai_hist[i].prop = prop;
    for (int k = 0; k < 8; k++) ai_hist[i].w[k] = buf && k < words ? buf[k] : 0;
    ai_hist_n++;
}

/* ------------------------------------------------------------------ restore (any context) */

static void ai_restore(const char *why)
{
    /* may run in PropMgr (property handler): no file I/O, no waiting */
    if (!ai_active) return;
    snprintf(ai_restore_why, sizeof(ai_restore_why), "%s", why);
    _prop_request_change(AI_PROP_SIZE, ms_orig, 32);
    ai_active = 0;
    ai_hist_add(AI_EV_RESTORE, ms_orig, 8);
}

/* ------------------------------------------------------------------ property handlers */

PROP_HANDLER(AI_PROP_SIZE)
{
    int n = len > sizeof(ms_cur) ? (int)sizeof(ms_cur) : (int)len;
    memcpy(ms_cur, buf, n);
    ms_len = len;
    ai_hist_add(property, buf, n / 4);
}

PROP_HANDLER(AI_PROP_VMODE)
{
    int n = len > sizeof(vm_cur) ? (int)sizeof(vm_cur) : (int)len;
    memcpy(vm_cur, buf, n);
    vm_len = len;
    ai_hist_add(property, buf, n / 4);
}

PROP_HANDLER(AI_PROP_TL)
{
    int n = len > sizeof(tl_cur) ? (int)sizeof(tl_cur) : (int)len;
    memcpy(tl_cur, buf, n);
    tl_len = len;
}

PROP_HANDLER(AI_PROP_HFR)
{
    hfr_cur = buf[0];
}

PROP_HANDLER(AI_PROP_GUI)
{
    int g = buf[0];
    if (g != gui_prev)
    {
        uint32_t w = g;
        ai_hist_add(property, &w, 1);
        gui_prev = g;
    }
}

PROP_HANDLER(AI_PROP_SHUT)
{
    if (buf[0] != 0) { ai_shutdown = 1; ai_restore("power-off"); }
}

PROP_HANDLER(AI_PROP_TERM)
{
    /* only while ALL-I is on: if Canon delivered 0 at registration, this must not stop the option for the session */
    if (buf[0] == 0 && ai_active) { ai_shutdown = 1; ai_restore("power-off request"); }
}

/* ------------------------------------------------------------------ Canon mode table (ROM) */

static const uint32_t *ai_row(int pal, int i)
{
    return (const uint32_t *)((pal ? AI_ROWS_PAL : AI_ROWS_NTSC) + 36 * i);
}

/* firmware check: first rows must be 4K 29.97 ALL-I (NTSC) and 4K 25 ALL-I (PAL) */
static int ai_rom_ok(void)
{
    static const uint32_t n0[9] = { 0, 0, 5, 2997, 1, 0, 1, 1, 0 }, p0[9] = { 0, 0, 5, 2500, 1, 0, 1, 1, 0 };
    return !memcmp(ai_row(0, 0), n0, 36) && !memcmp(ai_row(1, 0), p0, 36);
}

/* find the row equal to an 8-word setting; returns index, *pal set; -1 if none */
static int ai_find(const uint32_t *v, int *pal)
{
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < (p ? AI_N_PAL : AI_N_NTSC); i++)
            if (!memcmp(ai_row(p, i) + 1, v, 32)) { *pal = p; return i; }
    return -1;
}

/* ALL-I row of the same table with the same mode / size / rate */
static int ai_find_alli(int pal, const uint32_t *v)
{
    for (int i = 0; i < (pal ? AI_N_PAL : AI_N_NTSC); i++)
    {
        const uint32_t *r = ai_row(pal, i);
        if (r[1] == v[0] && r[2] == v[1] && r[3] == v[2] && r[4] == 1 && r[6] == 1 && r[8] == 0) return i;
    }
    return -1;
}

static const char *ai_size_name(uint32_t s)
{
    return s == 5 ? "4K" : s == 0 ? "FHD" : s == 1 ? "HD" : s == 2 ? "VGA" : "?";
}

static void ai_describe(const uint32_t *v, char *out, int n)
{
    const char *gop = v[5] == 1 ? "ALL-I" : v[5] == 3 ? (v[7] ? "IPB Light" : "IPB") : "St?";
    snprintf(out, n, "%s%s %d.%02dp %s", v[0] ? "special " : "", ai_size_name(v[1]),
             (int)(v[2] / 100), (int)(v[2] % 100), gop);
}

/* ------------------------------------------------------------------ backup file */

static void ai_bak_write(void)
{
    if (bak_valid && !memcmp(bak_written, ms_orig, 32)) return;     /* already on the card */
    uint32_t b[10] = { AI_MAGIC };
    memcpy(b + 1, ms_orig, 32);
    b[9] = AI_MAGIC;
    FIO_CreateDirectory("ML/SETTINGS");
    FILE *f = FIO_CreateFile(AI_BAK);
    if (f) { FIO_WriteFile(f, b, sizeof(b)); FIO_CloseFile(f); memcpy(bak_written, ms_orig, 32); bak_valid = 1; }
}

static void ai_bak_remove(void)
{
    if (is_file(AI_BAK)) FIO_RemoveFile(AI_BAK);
    bak_valid = 0;
}

static int ai_bak_read(uint32_t *orig)
{
    uint32_t b[10];
    if (read_file(AI_BAK, b, sizeof(b)) != sizeof(b)) return 0;
    if (b[0] != AI_MAGIC || b[9] != AI_MAGIC) return 0;
    memcpy(orig, b + 1, 32);
    return 1;
}

static int ai_wait_size(const uint32_t *want, int ms)
{
    int t0 = get_ms_clock();
    while (get_ms_clock() - t0 < ms)
    {
        if (!memcmp(ms_cur, want, 32)) return 1;
        msleep(50);
    }
    return 0;
}

/* ------------------------------------------------------------------ apply */

/* why ALL-I cannot be applied to the current setting (0 = it can); *pal / *a set when it can */
static const char *ai_why_not(int *pal, int *a)
{
    if (!ai_rom_ok())                           return "ROM table mismatch";
    if (lv_movie_select != LVMS_ENABLE_MOVIE)   return "photo mode";
    if (ms_len != 32)                           return "setting not seen yet";
    if (ai_find(ms_cur, pal) < 0)               return "unknown Canon setting";
    if (ms_cur[0] != 0 || ms_cur[1] != 0)       return "Full HD only";
    if (ms_cur[5] != 3)                         return "not IPB";
    if ((*a = ai_find_alli(*pal, ms_cur)) < 0)  return "no ALL-I for this rate";
    if (tl_len > 0 && (tl_cur[0] & 0xFF))       return "time-lapse on";
    if (hfr_cur != 0 && hfr_cur != 0xFFFFFFFF)  return "HFR on";
    return 0;
}

static int ai_apply(void)
{
    char d[40];
    int pal = 0, a = -1;
    const char *err = ai_why_not(&pal, &a);
    if (err) { snprintf(ai_status, sizeof(ai_status), "waiting (%s)", err); return 0; }

    memcpy(ms_orig, ms_cur, 32);
    memcpy(ms_target, ai_row(pal, a) + 1, 32);
    ai_bak_write();                     /* first, so a crash still restores at the next start-up */
    ai_restore_why[0] = 0;
    ai_active = 1;
    _prop_request_change(AI_PROP_SIZE, ms_target, 32);

    if (!ai_wait_size(ms_target, 2000))
    {
        /* Canon refused or corrected it: put the original back if it is not there */
        int was = ai_active;
        ai_active = 0;
        if (was && memcmp(ms_cur, ms_orig, 32)) { _prop_request_change(AI_PROP_SIZE, ms_orig, 32); ai_wait_size(ms_orig, 2000); }
        snprintf(ai_status, sizeof(ai_status), "Canon did not accept ALL-I");
        return 0;
    }
    ai_hist_add(AI_EV_APPLY, ms_target, 8);
    ai_describe(ms_target, d, sizeof(d));
    snprintf(ai_status, sizeof(ai_status), "%s", d);
    NotifyBox(1500, "%s", d);
    return 1;
}

/* ------------------------------------------------------------------ background task */

static void ai_boot_check(void)
{
    uint32_t orig[8];
    if (!is_file(AI_BAK)) return;
    if (!ai_bak_read(orig)) { ai_bak_remove(); return; }

    int t0 = get_ms_clock();
    while (ms_len != 32 && get_ms_clock() - t0 < 10000) msleep(50);
    if (ms_len != 32) return;           /* keep the file, try again next time */

    /* ALL-I still set (the camera stopped without the power-off restore): put the IPB setting back */
    if (ms_cur[0] == 0 && ms_cur[5] == 1 && memcmp(ms_cur, orig, 32))
    {
        _prop_request_change(AI_PROP_SIZE, orig, 32);
        if (!ai_wait_size(orig, 3000)) return;  /* keep the file */
        ai_hist_add(AI_EV_RESTORE, orig, 8);
        snprintf(ai_restore_why, sizeof(ai_restore_why), "start-up");
    }
    ai_bak_remove();
}

static void ai_task(void *unused)
{
    int idle = 0, menu = 0;
    uint32_t last[8];

    ai_boot_check();
    msleep(2000);                       /* let Canon finish starting LiveView */
    memcpy(last, ms_cur, 32);

    while (1)
    {
        msleep(100);
        if (ai_shutdown) continue;

        int g = gui_state, m = gui_menu_shown();
        int canon_menu = g != 0 && !m;

        if (ai_active)
        {
            idle = 0;
            if (rawrec_rp_busy()) { menu = 0; continue; }  /* v8: restore deferred while ML records RAW */
            menu = canon_menu ? menu + 1 : 0;
            if (menu >= 5)                              ai_restore("Canon menu");
            else if (!ai_auto)                          ai_restore("option OFF");
            else if (ms_len == 32 && memcmp(ms_cur, ms_target, 32))
            {
                /* Canon changed the setting itself: it is not ours any more */
                ai_active = 0;
                ai_hist_add(AI_EV_CANON, ms_cur, 8);
                snprintf(ai_restore_why, sizeof(ai_restore_why), "changed by Canon");
            }
            if (!ai_active) snprintf(ai_status, sizeof(ai_status), "IPB (%s)", ai_restore_why);
            continue;
        }

        menu = 0;
        if (!ai_auto)
        {
            if (bak_valid) ai_bak_remove();
            snprintf(ai_status, sizeof(ai_status), "OFF");
            idle = 0;
            continue;
        }

        /* idle = Canon GUI closed, ML menu closed, movie mode; apply once, 0.3 s into each idle period,
         * or again when the setting changes */
        if (memcmp(last, ms_cur, 32)) { memcpy(last, ms_cur, 32); idle = 0; }
        if (g == 0 && !m && lv_movie_select == LVMS_ENABLE_MOVIE) idle++; else idle = 0;
        if (idle == 3 && rawrec_rp_holds_movie_size())
        {
            snprintf(ai_status, sizeof(ai_status), "waiting (RAW video ON)");   /* v8: no LiveView restart */
            idle = 0;
            continue;
        }
        if (idle == 3) { ai_apply(); memcpy(last, ms_cur, 32); }
    }
}

/* Canon's movie-size setting 0x80000058 as last seen ({size, ?, rate x 100, ...}; size 0 + word 1 0 = FHD).
 * 1 = copied to out[8], 0 = not seen yet. Read-only, for the RAW video menu (rawrec_rp.c). */
int alli_rp_movie_setting(uint32_t *out)
{
    if (ms_len != 32) return 0;
    memcpy(out, ms_cur, 32);
    return 1;
}

/* ------------------------------------------------------------------ log */

static FILE *ai_open_log(char *name, int n)
{
    FIO_CreateDirectory("ML/LOGS");
    int num = get_numbered_file_name("ML/LOGS/ALLI%02d.TXT", 99, name, n);
    if (num < 0) num = 99;
    FILE *f = FIO_CreateFile(name);
    if (!f) { snprintf(name, n, "ALLI%02d.TXT", num); f = FIO_CreateFile(name); }
    return f;
}

static void ai_log_words(FILE *f, const char *what, const uint32_t *w, int len)
{
    my_fprintf(f, "%s (len %d):", what, len);
    for (int i = 0; i < len / 4 && i < 10; i++) my_fprintf(f, " %d", (int)w[i]);
    my_fprintf(f, "\n");
}

static void ai_log_state(FILE *f)
{
    char d[48];
    my_fprintf(f, "t=%d ms, lv %d, lv_movie_select %d, gui_state %d, ML menu %d, ROM table check %s\n",
               get_ms_clock(), lv, lv_movie_select, gui_state, gui_menu_shown(), ai_rom_ok() ? "OK" : "MISMATCH");
    my_fprintf(f, "option %s, ALL-I active %d, status: %s, last restore: %s\n", ai_auto ? "ON" : "OFF", ai_active,
               ai_status, ai_restore_why[0] ? ai_restore_why : "-");
    ai_log_words(f, "0x80000058 movie size setting", ms_cur, ms_len);
    ai_log_words(f, "0x80000039 active video mode  ", vm_cur, vm_len);
    ai_log_words(f, "0x80040064 time-lapse         ", tl_cur, tl_len);
    my_fprintf(f, "0x8004006B HFR: %d\n", (int)hfr_cur);
    if (ms_len == 32)
    {
        int pal = 0, r = ai_find(ms_cur, &pal);
        ai_describe(ms_cur, d, sizeof(d));
        my_fprintf(f, "setting = %s, %s row %d\n", d, r < 0 ? "no" : pal ? "PAL" : "NTSC", r);
        if (r >= 0) my_fprintf(f, "ALL-I row for this size/rate: %d\n", ai_find_alli(pal, ms_cur));
    }
}

static void ai_log_h264(FILE *f)
{
    uint32_t base = MEM(AI_H264_OBJ + 4);
    my_fprintf(f, "\nH.264 profile table: [0x%x+4] = %08x\n", AI_H264_OBJ, (unsigned)base);
    if (base < 0x1000 || base >= 0x40000000 - 60 * 0x14C || (base & 3))
    {
        my_fprintf(f, "  pointer out of range, not read\n");
        return;
    }
    for (int i = 0; i < 60; i++)
    {
        uint32_t e = base + i * 0x14C;
        my_fprintf(f, "  %2d key %08x |", i, (unsigned)MEM(e + 0x60));
        for (int o = 0x50; o < 0x80; o += 4) my_fprintf(f, " %08x", (unsigned)MEM(e + o));
        my_fprintf(f, "\n");
    }
}

static void ai_log_hist(FILE *f)
{
    int n = ai_hist_n, first = n > AI_HIST ? n - AI_HIST : 0;
    my_fprintf(f, "\nhistory (last %d of %d; 1 = ALL-I applied, 2 = IPB restored, 3 = changed by Canon):\n", n - first, n);
    for (int j = first; j < n; j++)
    {
        int i = j % AI_HIST;
        my_fprintf(f, "  t=%6d %08x:", ai_hist[i].t, (unsigned)ai_hist[i].prop);
        int words = ai_hist[i].prop == AI_PROP_GUI ? 1 : 8;
        for (int k = 0; k < words; k++) my_fprintf(f, " %d", (int)ai_hist[i].w[k]);
        my_fprintf(f, "\n");
    }
}

static void ai_log_task(void *unused)
{
    char name[48];
    FILE *f = ai_open_log(name, sizeof(name));
    if (!f) { NotifyBox(3000, "ALL-I: cannot create log"); goto done; }
    my_fprintf(f, "ALL-I (RP 1.7.0) v7, build %s: video settings (read-only)\n", build_version);
    ai_log_state(f);
    ai_log_h264(f);
    ai_log_hist(f);
    FIO_CloseFile(f);
    NotifyBox(3000, "ALL-I: logged to %s", name + (name[0] == 'M' ? 8 : 0));
done:
    ai_busy = 0;
}

/* ------------------------------------------------------------------ menu */

static void ai_log_select(void *priv, int delta)
{
    if (ai_busy) return;
    ai_busy = 1;
    gui_stop_menu();
    task_create("alli_log", 0x1e, 0x2000, ai_log_task, 0);
}

static MENU_UPDATE_FUNC(ai_main_update)
{
    char d[40];
    if (ms_len == 32) { ai_describe(ms_cur, d, sizeof(d)); MENU_SET_RINFO("%s", d); }
    if (ai_auto && !ai_active && ai_status[0])
        MENU_SET_WARNING(MENU_WARN_INFO, "ALL-I applies when menus close. Now: %s.", ai_status);
}

static struct menu_entry ai_menu[] =
{
    {
        .name    = "ALL-I (RP)",
        .priv    = &ai_auto,
        .max     = 1,
        .choices = CHOICES("OFF", "ON"),
        .update  = ai_main_update,
        .help    = "EOS R's ALL-I in Full HD (88 Mbit/s 25p, 178 Mbit/s 50p). Pick FHD IPB in Canon's menu.",
        .help2   = "Canon's menus show IPB; ALL-I is set again when they close. IPB is saved at power-off.",
        .children = (struct menu_entry[]) {
            {
                .name   = "Log video settings",
                .select = ai_log_select,
                .icon_type = IT_ACTION,
                .help   = "Read-only: writes the movie settings and ALL-I events to ML/LOGS/ALLInn.TXT.",
            },
            MENU_EOL,
        },
    },
};

static void ai_init(void *unused)
{
    menu_add("Movie", ai_menu, COUNT(ai_menu));
    task_create("alli", 0x1e, 0x2000, ai_task, 0);
}

INIT_FUNC(__FILE__, ai_init);

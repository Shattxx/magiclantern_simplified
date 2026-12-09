/** \file
 * EOS RP 1.7.0: read-only probe of Canon's LiveView raw tap (step 1 of the raw video port).
 *
 * Debug > RAW probe (RP). In movie-mode LiveView it:
 *  1. logs Canon's Mem1Path struct (RP 0x183BC, R 0x133CC) and the lv_save_raw flags (RP 0x18140, R 0x1311C);
 *  2. switches the raw tap on with Canon's own event procedure call("lv_save_raw", 1) if it is off
 *     (Vram.c lv_save_raw only sets two flags; the fork EOS R does the same);
 *  3. logs the frame format: size +0x10/+0x14, line width +0x18, buffer +0x58, pack config +0x64.. (f2: 2=14-bit,
 *     1=12-bit, 0=10-bit; f3: 1=Canon LSB-first bitstream, 0=ML pixblock order), plus the buffer address over 1 s;
 *  4. writes one raw frame to ML/LOGS/RAWPnn.BIN straight from Canon's buffer (no copy: rows may come from 2-3
 *     consecutive frames, fine on a still scene), and the log to ML/LOGS/RAWPnn.TXT;
 *  5. keeps the tap on for 20 s so Dual Pixel AF can be tried, then switches it off again if the probe turned it on.
 * Writes nothing to Canon's RAM except through call("lv_save_raw"). No ROM patch.
 */

#include "dryos.h"
#include "menu.h"
#include "bmp.h"
#include "fio-ml.h"
#include "shoot.h"
#include "propvalues.h"
#include "version.h"
#include "property.h"
#include "debug.h"

#define RP_PATH     0x183BC             /* Mem1Path (LiveViewDrive::Mem1Path.c) */
#define RP_SAVEFLG  0x18140             /* lv_save_raw writes +4 */
#define RP_UNC      0x40000000
#define RP_MAXSIZE  (32 * 1024 * 1024)  /* sanity limit for the dump */


static volatile int rp_busy = 0;
static char rp_status[96] = "";

static void rp_hexdump(FILE *f, uint32_t base, int len)
{
    for (int o = 0; o < len; o += 16)
    {
        my_fprintf(f, "  +%03x:", o);
        for (int i = 0; i < 16; i += 4) my_fprintf(f, " %08x", (unsigned)MEM(base + o + i));
        my_fprintf(f, "\n");
    }
}

/* centre crop windows of the R fork's 1080p-class sizes, inside the active area (frame minus black borders,
 * which are only estimated here: the PC decoder measures them) */
static void rp_log_crops(FILE *f, uint32_t w, uint32_t h)
{
    static const int cw[] = { 1920, 1920, 1920 }, ch[] = { 1080, 960, 800 };
    /* RP FHD valid area from ROM 0xE1275EC4: x 40, y 29, 2088x1176 (to be confirmed by the PC decoder) */
    uint32_t ax = 0, ay = 0, aw = w, ah = h;
    if (w == 2128 && h == 1208) { ax = 40; ay = 29; aw = 2088; ah = 1176; }
    my_fprintf(f, "active area (estimate): x %d y %d %dx%d\n", (unsigned)ax, (unsigned)ay, (unsigned)aw, (unsigned)ah);
    for (int i = 0; i < 3; i++)
    {
        if ((uint32_t)cw[i] > aw || (uint32_t)ch[i] > ah) { my_fprintf(f, "crop %dx%d: does not fit\n", cw[i], ch[i]); continue; }
        uint32_t x = ax + ((aw - cw[i]) / 2 & ~7u), y = ay + ((ah - ch[i]) / 2 & ~1u);
        my_fprintf(f, "crop %dx%d: x %d y %d\n", cw[i], ch[i], (unsigned)x, (unsigned)y);
    }
}

static void rp_task(void *unused)
{
    char name[64];
    FILE *f = NULL;
    int owned = 0;

    /* v2: test 4 (2026-12-08) left no file at all. The log is now always written first, and the probe no longer
     * refuses to run when ML does not report movie mode / LiveView (on the R lv_save_raw only sets flags). */
    NotifyBox(2000, "RAW probe v2: starting...");
    FIO_CreateDirectory("ML/LOGS");
    int num = get_numbered_file_name("ML/LOGS/RAWP%02d.TXT", 99, name, sizeof(name));
    if (num < 0) num = 99;
    f = FIO_CreateFile(name);
    if (!f)
    {
        snprintf(name, sizeof(name), "RAWP%02d.TXT", num);   /* fallback: card root */
        f = FIO_CreateFile(name);
    }
    if (!f) { snprintf(rp_status, sizeof(rp_status), "cannot create log file"); NotifyBox(5000, "RAW probe: cannot create log file"); goto done; }

    my_fprintf(f, "RAW probe v2 (RP 1.7.0), build %s, log %s\n", build_version, name);
    my_fprintf(f, "t=%d ms, lv %d, lv_paused %d, movie mode %d, shooting_mode %d (movie = %d), lv_movie_select %d\n",
               get_ms_clock(), lv, lv_paused, is_movie_mode(), shooting_mode, SHOOTMODE_MOVIE, lv_movie_select);
    if (!lv || lv_movie_select != LVMS_ENABLE_MOVIE)
        NotifyBox(3000, "RAW probe: ML sees lv %d, movie select %d (trying anyway)", lv, lv_movie_select);
    my_fprintf(f, "\nBEFORE: lv_save_raw flags %08x %08x %08x\n", (unsigned)MEM(RP_SAVEFLG), (unsigned)MEM(RP_SAVEFLG + 4), (unsigned)MEM(RP_SAVEFLG + 8));
    my_fprintf(f, "Mem1Path 0x%x:\n", RP_PATH);
    rp_hexdump(f, RP_PATH, 0x100);

    if (!MEM(RP_PATH + 0x40))
    {
        NotifyBox(2000, "RAW probe: raw tap ON...");
        call("lv_save_raw", 1);
        owned = 1;
    }
    /* wait for the stream: flag, size and buffer */
    int t0 = get_ms_clock();
    while (get_ms_clock() - t0 < 3000 && !(MEM(RP_PATH + 0x40) && MEM(RP_PATH + 0x10) && MEM(RP_PATH + 0x58)))
        msleep(50);
    msleep(500);                        /* let a few frames go through */

    my_fprintf(f, "\nAFTER %d ms (owned %d): lv_save_raw flags %08x %08x %08x\n", get_ms_clock() - t0, owned,
               (unsigned)MEM(RP_SAVEFLG), (unsigned)MEM(RP_SAVEFLG + 4), (unsigned)MEM(RP_SAVEFLG + 8));
    my_fprintf(f, "Mem1Path 0x%x:\n", RP_PATH);
    rp_hexdump(f, RP_PATH, 0x100);
    my_fprintf(f, "pack unit 2 config (0xD0422224): %08x\n", (unsigned)MEM(0xD0422224));

    uint32_t w = MEM(RP_PATH + 0x10), h = MEM(RP_PATH + 0x14), lw = MEM(RP_PATH + 0x18), a = MEM(RP_PATH + 0x58);
    uint32_t f0 = MEM(RP_PATH + 0x64), f1 = MEM(RP_PATH + 0x68), f2 = MEM(RP_PATH + 0x6C), f3 = MEM(RP_PATH + 0x70), f4 = MEM(RP_PATH + 0x74);
    uint32_t bpp = f2 == 2 ? 14 : f2 == 1 ? 12 : f2 == 0 ? 10 : 0;
    uint32_t pitch = bpp ? w * bpp / 8 : 0;
    uint32_t pitch14 = lw * 14 / 8;
    my_fprintf(f, "\nformat: w %d h %d linewidth %d buf %08x pack f0..f4 %x %x %x %x %x -> %d-bit, order %s\n",
               (unsigned)w, (unsigned)h, (unsigned)lw, (unsigned)a, (unsigned)f0, (unsigned)f1, (unsigned)f2, (unsigned)f3, (unsigned)f4,
               (unsigned)bpp, f3 == 1 ? "Canon LSB-first" : f3 == 0 ? "ML pixblock" : "?");
    my_fprintf(f, "pitch from w: %d, from linewidth*14/8: %d\n", (unsigned)pitch, (unsigned)pitch14);
    rp_log_crops(f, w, h);

    /* buffer address over 1 s: single or multiple buffers? */
    my_fprintf(f, "\nbuffer address every 50 ms:");
    for (int i = 0; i < 20; i++) { my_fprintf(f, " %08x", (unsigned)MEM(RP_PATH + 0x58)); msleep(50); }
    my_fprintf(f, "\n");

    /* dump one frame */
    uint32_t size = pitch * h;
    if (!a || !bpp || !w || !h || size > RP_MAXSIZE || (a & ~RP_UNC) < 0x1000)
    {
        my_fprintf(f, "\nno dump: implausible format (size %d)\n", (unsigned)size);
        snprintf(rp_status, sizeof(rp_status), "no raw frame (see RAWP%02d.TXT)", num);
    }
    else
    {
        char bin[64];
        snprintf(bin, sizeof(bin), "ML/LOGS/RAWP%02d.BIN", num);
        FILE *b = FIO_CreateFile(bin);
        int wr = -1, t1 = get_ms_clock();
        if (b)
        {
            wr = FIO_WriteFile(b, (void *)(a | RP_UNC), size);
            FIO_CloseFile(b);
        }
        my_fprintf(f, "\ndump %s: %d bytes from %08x, written %d in %d ms\n", bin, (unsigned)size, (unsigned)(a | RP_UNC), wr, get_ms_clock() - t1);
        snprintf(rp_status, sizeof(rp_status), "%dx%d %d-bit -> RAWP%02d", (unsigned)w, (unsigned)h, (unsigned)bpp, num);
    }
    FIO_CloseFile(f); f = NULL;

    /* 20 s with the tap on: try Dual Pixel AF (half-press / AF-ON) and watch for anything unusual */
    for (int s = 20; s > 0; s--)
    {
        NotifyBox(1100, "RAW probe: raw tap ON, try AF now (%d s)", s);
        msleep(1000);
    }
    if (owned) call("lv_save_raw", 0);  /* v2: not gated on lv, which may not be reliable on the RP */
    NotifyBox(3000, "RAW probe done: %s", rp_status);

done:
    if (f) FIO_CloseFile(f);
    rp_busy = 0;
}

static void rp_select(void *priv, int delta)
{
    if (rp_busy) return;
    rp_busy = 1;
    snprintf(rp_status, sizeof(rp_status), "running...");
    gui_stop_menu();
    task_create("rawprobe", 0x1e, 0x2000, rp_task, 0);
}

static MENU_UPDATE_FUNC(rp_update)
{
    if (rp_status[0]) MENU_SET_VALUE("%s", rp_status);
    if (!lv || lv_movie_select != LVMS_ENABLE_MOVIE) MENU_SET_WARNING(MENU_WARN_ADVICE, "Needs movie mode and LiveView.");
}

/* ---- DAF probe (test 20): which Dual Pixel AF capture mode Canon sets up in each LiveView mode. Read-only.
 * RP 1.7.0 (analyse/daf-4k.md): DAF_SetupCapture 0xE008EA3E maps the LV path mode to a DAF capture mode stored at
 * 0xF150 + 0xC (0..5; 6 = no DAF for LV modes 0xB / 0x10 / 0x13); the DAF controller (MEM(0x59E0 + 0x10)) keeps the
 * running mode at +0x18 (6 = DAF stopped, DAF_End 0xE03806B8). DAF debug word (prop 0x12000004) at 0xB518 + 0x14. */
#define DP_N 26
static volatile int dp_busy;
static void dp_snap(uint32_t *v)
{
    uint32_t c = MEM(0x59E0 + 0x10);
    for (int i = 0; i < 8; i++) v[i] = MEM(0xF150 + 4 * i);
    v[8] = c; v[9] = c ? MEM(c + 0x18) : 0xFFFFFFFF; v[10] = c ? MEM(c + 0x24) : 0; v[11] = c ? MEM(c + 0x28) : 0;
    v[12] = MEM(0xB518 + 0x14); v[13] = MEM(0xB518); v[14] = MEM(0xB518 + 4);
    v[15] = MEM(RP_PATH + 0x10); v[16] = MEM(RP_PATH + 0x14); v[17] = MEM(RP_PATH + 0x40); v[18] = MEM(RP_PATH);
    v[19] = lv; v[20] = lv_movie_select; v[21] = get_halfshutter_pressed(); v[22] = lv_dispsize; v[23] = shooting_mode;
    v[24] = MEM(0x59E0); v[25] = MEM(0x59E0 + 0x20);
}
static void dp_task(void *unused)
{
    char name[64];
    FIO_CreateDirectory("ML/LOGS");
    int num = get_numbered_file_name("ML/LOGS/DAFP%02d.TXT", 99, name, sizeof(name));
    FILE *f = FIO_CreateFile(name);
    if (!f) { NotifyBox(4000, "DAF probe: cannot create log"); dp_busy = 0; return; }
    my_fprintf(f, "DAF probe (RP), build %s, log %d. Columns: t_ms | F150+0..+1C (+C = requested DAF mode) | ctrl ctrl+18(mode, 6=off) "
               "+24 +28 | B518+14 +0 +4 | M1 w h on mode | lv movie half dispsize shootmode | 59E0 59E0+20\n", build_version, num);
    uint32_t prev[DP_N], v[DP_N];
    memset(prev, 0xEE, sizeof(prev));
    uint32_t t0 = get_ms_clock();
    int lines = 0;
    while (get_ms_clock() - t0 < 180000 && lines < 3000)
    {
        dp_snap(v);
        int ch = 0;
        for (int i = 0; i < DP_N; i++) if (v[i] != prev[i] && i != 10 && i != 11) ch = 1;   /* +24/+28: logged, not a trigger */
        if (ch)
        {
            my_fprintf(f, "%6d |", (int)(get_ms_clock() - t0));
            for (int i = 0; i < 8; i++) my_fprintf(f, " %x", (unsigned)v[i]);
            my_fprintf(f, " | %x %d %x %x | %x %x %x | %dx%d %d %d | %d %d %d %d %d | %x %x\n", (unsigned)v[8], (int)v[9],
                       (unsigned)v[10], (unsigned)v[11], (unsigned)v[12], (unsigned)v[13], (unsigned)v[14], (int)v[15], (int)v[16],
                       (int)v[17], (int)v[18], (int)v[19], (int)v[20], (int)v[21], (int)v[22], (int)v[23], (unsigned)v[24], (unsigned)v[25]);
            memcpy(prev, v, sizeof(v));
            lines++;
        }
        bmp_printf(FONT_MED, 10, 60, "DAF probe %3d s  DAF mode %d  ", (int)(180 - (get_ms_clock() - t0) / 1000), (int)v[9]);
        msleep(100);
    }
    my_fprintf(f, "end, %d lines\n", lines);
    FIO_CloseFile(f);
    NotifyBox(4000, "DAF probe done: DAFP%02d.TXT, %d lines", num, lines);
    dp_busy = 0;
}
static void dp_select(void *priv, int delta)
{
    if (dp_busy) return;
    dp_busy = 1;
    gui_stop_menu();
    task_create("dafprobe", 0x1e, 0x2000, dp_task, 0);
}

static struct menu_entry rp_menu[] =
{
    {
        .name   = "RAW probe (RP)",
        .select = rp_select,
        .update = rp_update,
        .icon_type = IT_ACTION,
        .help   = "Logs Canon's raw LiveView stream and saves 1 raw frame to ML/LOGS (RAWPnn).",
        .help2  = "Read-only. Then 20 s with the raw stream on: try Dual Pixel AF.",
    },
    {
        .name   = "DAF probe (RP)",
        .select = dp_select,
        .icon_type = IT_ACTION,
        .help   = "3 min, read-only: logs Canon's Dual Pixel AF mode in each LiveView mode to ML/LOGS/DAFPnn.TXT.",
        .help2  = "Switch photo / FHD / 4K / zoom x5 and half-press AF in each while it runs (PROCEDURE-TEST20).",
    },
};

static void rp_init(void *unused)
{
    menu_add("Debug", rp_menu, COUNT(rp_menu));
}

INIT_FUNC(__FILE__, rp_init);

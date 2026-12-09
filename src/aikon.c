/* AIKON-VXP: chat client for MediaTek MRE feature phones (Nokia 210 TA-1139).
 * Type with the keypad (multi-tap), press OK / left soft key to send.
 * Plain TCP for now: sends  "Q <text>\n"  and shows everything the server
 * sends back until it closes the connection. TLS comes later.
 * Keys: 0-9 type, * = shift case, UP/DOWN scroll, OK = send, left soft = menu,
 *       right soft or CLEAR = delete, # or RIGHT arrow = voice note, BACK = quit. */

#include "vmsys.h"
#include "vmio.h"
#include "vmgraph.h"
#include "vmchset.h"
#include "vmstdlib.h"
#include "vmsock.h"
#include "vmtimer.h"
#include "vmmm.h"
#include "vm4res.h"

#define SERVER_HOST  "example.com"
#define SERVER_PORT  80
#define SERVER_APN   VM_TCP_APN_CMNET

#define HIST_SIZE    4096
#define INPUT_MAX    160
#define COMMIT_MS    900

VMINT layer_hdl[1];

static char   g_hist[HIST_SIZE];     /* whole conversation text */
static VMINT  g_hist_len = 0;
static char   g_in[INPUT_MAX + 1];
static VMINT  g_in_len = 0;
static VMINT  g_tcp = -1;
static VMINT  g_timer = -1;
static VMINT  g_scroll = 0;          /* lines scrolled up from bottom */
static VMINT  g_pending_key = -1;    /* multi-tap state */
static VMINT  g_pending_idx = 0;
static VMINT  g_upper = 0;
static VMINT  g_busy = 0;
static VMINT  g_reply_start = 0;
static char   g_req_buf[INPUT_MAX + 8];
static VMINT  g_req_len = 0;

/* ---- voice note: newest .3gp video on the phone -> server (whisper) -> text ---- */
#define VOICE_MAX_BYTES 1500000   /* the .3gp; only its audio (~1.5 KB/s) is uploaded */
#define AUDIO_MAX_BYTES 150000
static VMINT  g_voice_mode = 0;      /* 1 while a voice upload is in flight */
static VMFILE g_vfile = -1;          /* the clip being streamed */
static char   g_vhdr[24];
static VMINT  g_vhdr_len = 0, g_vhdr_sent = 0;
static VMUINT g_vsize = 0, g_vsent = 0;
static char   g_vchunk[512];
static VMINT  g_vchunk_len = 0, g_vchunk_sent = 0;
static short  g_vname[MAX_APP_NAME_LEN];   /* full path of the newest clip */
static char   g_vtext[INPUT_MAX + 1];
static VMINT  g_vtext_len = 0;

static const char* KEYMAP[10] = {
    " 0", ".,?!'1-@", "abc2", "def3", "ghi4", "jkl5", "mno6", "pqrs7", "tuv8", "wxyz9"
};

void handle_sysevt(VMINT message, VMINT param);
void handle_keyevt(VMINT event, VMINT keycode);
void handle_penevt(VMINT event, VMINT x, VMINT y);
static void draw(void);
static void tcp_cb(VMINT handle, VMINT event);
static void voice_toggle(void);
static void voice_pump(VMINT handle);
static void voice_done(void);
static void cancel_all(const char* why);
static void save_state(void);
static void watchdog_start(void);
static VMINT g_await_video = 0, g_last_prog = 0, g_wd_timer = -1;

static void hist_add(const char* s) {
    while (*s) {
        if (g_hist_len >= HIST_SIZE - 1) {          /* drop oldest half */
            VMINT half = HIST_SIZE >> 1, i;
            for (i = 0; i < g_hist_len - half; i++) g_hist[i] = g_hist[i + half];
            g_hist_len -= half;
            g_reply_start = g_reply_start > half ? g_reply_start - half : 0;
        }
        g_hist[g_hist_len++] = *s++;
    }
    g_hist[g_hist_len] = 0;
}

static void commit_pending(void) {
    if (g_timer != -1) { vm_delete_timer(g_timer); g_timer = -1; }
    g_pending_key = -1;
    g_pending_idx = 0;
}

static void commit_timer(VMINT tid) { commit_pending(); draw(); }

static char shift_case(char c) {
    if (g_upper && c >= 'a' && c <= 'z') return (char)(c - 32);
    return c;
}

static void type_key(VMINT d) {
    const char* set = KEYMAP[d];
    VMINT n = 0;
    while (set[n]) n++;
    if (g_pending_key == d && g_in_len > 0) {
        g_pending_idx++; if (g_pending_idx >= n) g_pending_idx = 0;     /* cycle same key */
        g_in[g_in_len - 1] = shift_case(set[g_pending_idx]);
    } else {
        commit_pending();
        if (g_in_len >= INPUT_MAX) return;
        g_pending_key = d;
        g_pending_idx = 0;
        g_in[g_in_len++] = shift_case(set[0]);
    }
    g_in[g_in_len] = 0;
    if (g_timer != -1) vm_delete_timer(g_timer);
    g_timer = vm_create_timer(COMMIT_MS, commit_timer);
}

static void send_message(void) {
    char req[INPUT_MAX + 8];
    VMINT i = 0, n;
    commit_pending();
    if (g_in_len == 0 || g_busy) return;
    hist_add("\nYou: "); hist_add(g_in); hist_add("\nAI: ");
    g_reply_start = g_hist_len;
    req[0] = 'Q'; req[1] = ' ';
    for (i = 0; i < g_in_len; i++) req[2 + i] = g_in[i];
    req[2 + g_in_len] = '\n';
    n = 3 + g_in_len;
    g_in_len = 0; g_in[0] = 0;
    g_scroll = 0;
    g_busy = 1; g_last_prog = vm_get_tick_count();
    g_tcp = vm_tcp_connect(SERVER_HOST, SERVER_PORT, SERVER_APN, tcp_cb);
    if (g_tcp < 0) {
        hist_add("[cannot connect]"); g_busy = 0;
    } else {
        watchdog_start();
        for (i = 0; i < n; i++) g_req_buf[i] = req[i];
        g_req_len = n;
    }
    draw();
}

static void tcp_cb(VMINT handle, VMINT event) {
    char buf[200];
    VMINT n;
    g_last_prog = vm_get_tick_count();
    switch (event) {
    case VM_TCP_EVT_CONNECTED:
        if (g_voice_mode) voice_pump(handle);
        else vm_tcp_write(handle, g_req_buf, g_req_len);
        break;
    case VM_TCP_EVT_CAN_WRITE:
        if (g_voice_mode) voice_pump(handle);
        break;
    case VM_TCP_EVT_CAN_READ:
        n = vm_tcp_read(handle, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = 0;
            if (g_voice_mode) {
                VMINT k;
                for (k = 0; k < n && g_vtext_len < INPUT_MAX; k++)
                    if (buf[k] >= 32 && buf[k] < 127) g_vtext[g_vtext_len++] = buf[k];
                g_vtext[g_vtext_len] = 0;
            } else hist_add(buf);
        } else if (n == VM_TCP_READ_EOF) {
            vm_tcp_close(handle); g_tcp = -1;
            if (g_voice_mode) voice_done(); else g_busy = 0;
        }
        break;
    case VM_TCP_EVT_PIPE_CLOSED:
        g_tcp = -1;
        if (g_voice_mode) voice_done(); else g_busy = 0;
        break;
    case VM_TCP_EVT_PIPE_BROKEN:
        g_tcp = -1;
        if (g_voice_mode) { g_vtext_len = 0; g_vtext[0] = 0; voice_done(); }
        else { hist_add("[connection broken]"); g_busy = 0; }
        break;
    case VM_TCP_EVT_HOST_NOT_FOUND:
        g_tcp = -1;
        if (g_voice_mode) { g_vtext_len = 0; g_vtext[0] = 0; voice_done(); }
        else { hist_add("[server not found]"); g_busy = 0; }
        break;
    default:
        return;
    }
    if (!g_busy) save_state();
    draw();
}

static void voice_free(void) {
    if (g_vfile >= 0) { vm_file_close(g_vfile); g_vfile = -1; }
}

/* upload finished (or failed): put the text into the input line. The clip is left alone. */
static void voice_done(void) {
    VMINT i;
    g_voice_mode = 0; g_busy = 0;
    voice_free();
    if (g_vtext_len > 0) {
        commit_pending();
        for (i = 0; i < g_vtext_len && g_in_len < INPUT_MAX; i++) g_in[g_in_len++] = g_vtext[i];
        g_in[g_in_len] = 0;
    } else {
        hist_add("\n[voice failed]");
    }
}

/* send the header, then the clip in 512-byte pieces; continues on CAN_WRITE */
static void voice_pump(VMINT handle) {
    for (;;) {
        VMINT w;
        if (g_vhdr_sent < g_vhdr_len) {
            w = vm_tcp_write(handle, g_vhdr + g_vhdr_sent, g_vhdr_len - g_vhdr_sent);
            if (w <= 0) return;
            g_vhdr_sent += w;
            continue;
        }
        if (g_vchunk_sent >= g_vchunk_len) {
            VMUINT nread = 0;
            if (g_vfile < 0 || g_vsent >= g_vsize) return;
            if (vm_file_read(g_vfile, g_vchunk, sizeof(g_vchunk), &nread) < 0 || nread == 0) return;
            g_vchunk_len = (VMINT)nread; g_vchunk_sent = 0;
        }
        w = vm_tcp_write(handle, g_vchunk + g_vchunk_sent, g_vchunk_len - g_vchunk_sent);
        if (w <= 0) return;
        g_vchunk_sent += w; g_vsent += (VMUINT)w;
    }
}

/* ---- find the newest .3gp anywhere on the phone drive (depth <= 3) ---- */
static VMINT wlen(const short* w) { VMINT n = 0; while (w[n]) n++; return n; }

static VMINT is_3gp(const short* n) {
    VMINT l = wlen(n);
    if (l < 5) return 0;
    return n[l-4] == '.' && (n[l-3] | 32) == '3' && (n[l-2] | 32) == 'g' && (n[l-1] | 32) == 'p';
}

static VMINT is_newer(const vm_time_t* a, const vm_time_t* b) {
    if (a->year != b->year) return a->year > b->year;
    if (a->mon != b->mon) return a->mon > b->mon;
    if (a->day != b->day) return a->day > b->day;
    if (a->hour != b->hour) return a->hour > b->hour;
    if (a->min != b->min) return a->min > b->min;
    return a->sec > b->sec;
}

static void scan_dir(const short* dir, VMINT depth, vm_time_t* best, VMINT* found) {
    short pat[MAX_APP_NAME_LEN];
    vm_fileinfo_ext e;
    VMINT h, dl = wlen(dir), i;
    if (dl > 200) return;
    for (i = 0; i < dl; i++) pat[i] = dir[i];
    pat[dl] = '*'; pat[dl + 1] = 0;
    h = vm_find_first_ext(pat, &e);
    if (h < 0) return;
    do {
        if (e.attributes & VM_FS_ATTR_DIR) {
            if (depth < 3 && !(e.filefullname[0] == '.' && (e.filefullname[1] == 0 ||
                (e.filefullname[1] == '.' && e.filefullname[2] == 0)))) {
                short sub[MAX_APP_NAME_LEN];
                VMINT nl = wlen(e.filefullname);
                if (dl + nl + 2 < MAX_APP_NAME_LEN) {
                    for (i = 0; i < dl; i++) sub[i] = dir[i];
                    for (i = 0; i < nl; i++) sub[dl + i] = e.filefullname[i];
                    sub[dl + nl] = '\\'; sub[dl + nl + 1] = 0;
                    scan_dir(sub, depth + 1, best, found);
                }
            }
        } else if (is_3gp(e.filefullname)) {
            VMINT nl = wlen(e.filefullname);
            if (dl + nl + 1 < MAX_APP_NAME_LEN && (!*found || is_newer(&e.modify_datetime, best))) {
                for (i = 0; i < dl; i++) g_vname[i] = dir[i];
                for (i = 0; i < nl; i++) g_vname[dl + i] = e.filefullname[i];
                g_vname[dl + nl] = 0;
                *best = e.modify_datetime;
                *found = 1;
            }
        }
    } while (vm_find_next_ext(h, &e) == 0);
    vm_find_close(h);
}

/* ---- themes + menu ---- */
typedef struct { unsigned short bg, fg, acc; const char* name; } theme_t;
static const theme_t THEMES[4] = {
    {0xFFFF, 0x0000, 0x001F, "Light"},
    {0x0000, 0xFFFF, 0xBDF7, "Dark"},
    {0x0000, 0x07E0, 0xFFE0, "Terminal"},
    {0x0010, 0xFFFF, 0x07FF, "Ocean"}
};
#define MENU_N 8
static VMINT g_theme = 0, g_menu = 0, g_menu_sel = 0;

static void setc(unsigned short c) {
    vm_graphic_color col;
    VMUINT r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    col.vm_color_565 = c;
    col.vm_color_888 = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    vm_graphic_setcolor(&col);
}

/* ---- real microphone attempt, copied from how BitcoinMRE records on a real S30+ phone:
   stop all audio first, app's own drive, folder "\", AMR ---- */
static VMINT  g_rec = 0, g_mic_ret = -99, g_rec_timer = -1;
static short  g_rec_wname[260];
static void rec_cb(VMINT result) { (void)result; }

static VMINT mic_start(void) {
    VMINT drvs[2], di, dd;
    short app[MAX_APP_NAME_LEN];
    static const char* dirs[2] = {"\\", "rec"};
    app[0] = 0;
    drvs[0] = (vm_get_exec_filename(app) == 0 && app[0]) ? (VMINT)app[0] : -1;
    drvs[1] = vm_get_system_driver();
    for (di = 0; di < 2; di++) {
        char dn[2];
        if (drvs[di] < 0) continue;
        dn[0] = (char)drvs[di]; dn[1] = 0;
        for (dd = 0; dd < 2; dd++) {
            vm_audio_stop_all();
            { int k; for (k = 0; k < 260; k++) g_rec_wname[k] = 0; }
            g_mic_ret = vm_record_start((VMSTR)dn, (VMSTR)dirs[dd], (VMSTR)"aikrec",
                                        VM_FORMAT_AMR, g_rec_wname, rec_cb);
            if (g_mic_ret == VM_RECORD_SUCCEED) return 1;
        }
    }
    return 0;
}

/* ---- save / load: theme + chat survive leaving the app ---- */
static VMINT save_path(short* wp) {
    char p[24];
    VMINT d = vm_get_system_driver();
    if (d < 0) return 0;
    p[0] = (char)d; p[1] = ':'; p[2] = '\\'; p[3] = 'a'; p[4] = 'i'; p[5] = 'k'; p[6] = 'o';
    p[7] = 'n'; p[8] = '.'; p[9] = 's'; p[10] = 'a'; p[11] = 'v'; p[12] = 0;
    return vm_ascii_to_ucs2(wp, 48, p) == 0;
}

static void save_state(void) {
    short wp[24];
    VMFILE f;
    VMUINT wr = 0;
    char head[2];
    if (!save_path(wp)) return;
    f = vm_file_open(wp, MODE_CREATE_ALWAYS_WRITE, 1);
    if (f < 0) return;
    head[0] = 'A'; head[1] = (char)('0' + (g_theme & 3));
    vm_file_write(f, head, 2, &wr);
    if (g_hist_len > 0) vm_file_write(f, g_hist, (VMUINT)g_hist_len, &wr);
    vm_file_close(f);
}

static void load_state(void) {
    short wp[24];
    VMFILE f;
    VMUINT n = 0, size = 0;
    static char tmp[HIST_SIZE + 4];
    if (!save_path(wp)) return;
    f = vm_file_open(wp, MODE_READ, 1);
    if (f < 0) return;
    vm_file_getfilesize(f, &size);
    if (size >= 2 && size <= sizeof(tmp) - 1) {
        if (vm_file_read(f, tmp, size, &n) >= 0 && n >= 2 && tmp[0] == 'A') {
            VMUINT i;
            g_theme = (tmp[1] - '0') & 3;
            g_hist_len = 0;
            for (i = 2; i < n && g_hist_len < HIST_SIZE - 1; i++) g_hist[g_hist_len++] = tmp[i];
            g_hist[g_hist_len] = 0;
            g_reply_start = g_hist_len;
        }
    }
    vm_file_close(f);
}

/* stop whatever is running (upload, wait for reply, recording) and free the screen */
static void cancel_all(const char* why) {
    if (g_rec) { vm_record_stop(); g_rec = 0; }
    if (g_rec_timer != -1) { vm_delete_timer(g_rec_timer); g_rec_timer = -1; }
    if (g_tcp != -1) { vm_tcp_close(g_tcp); g_tcp = -1; }
    voice_free();
    g_voice_mode = 0; g_busy = 0; g_await_video = 0;
    g_vtext_len = 0; g_vtext[0] = 0;
    if (why && *why) hist_add(why);
}

/* if nothing arrives for 180 s the job is dropped, so the app can never stay stuck
 * (the self-hosted brain on free CPU hosting can take over a minute to answer) */
static void watchdog_cb(VMINT tid) {
    vm_delete_timer(tid); g_wd_timer = -1;
    if (g_busy) {
        if (vm_get_tick_count() - g_last_prog > 180000) {
            cancel_all("\n[timed out - cancelled]");
            save_state();
        } else watchdog_start();
    }
    draw();
}

static void watchdog_start(void) {
    if (g_wd_timer != -1) vm_delete_timer(g_wd_timer);
    g_wd_timer = vm_create_timer(5000, watchdog_cb);
}

/* shared: open the file named in g_vname and stream it to the server */
/* ---- audio-only extraction: .3gp (video+audio, ~20 KB/s) -> .amr (audio, ~1.5 KB/s) ---- */
static VMFILE g_ax_in = -1, g_ax_out = -1;
static int ax_rd(unsigned off, void* b, unsigned n) {
    VMUINT got = 0;
    if (vm_file_seek(g_ax_in, (VMINT)off, BASE_BEGIN) < 0) return 0;
    if (vm_file_read(g_ax_in, b, n, &got) < 0) return 0;
    return got == n;
}
static void ax_wr(const void* b, unsigned n) { VMUINT w = 0; vm_file_write(g_ax_out, (void*)b, n, &w); }
#define AX_RD(o, b, n) ax_rd(o, b, n)
#define AX_WR(b, n) ax_wr(b, n)
#define AX_ALLOC(n) vm_malloc(n)
#define AX_FREE(p) vm_free(p)
#include "amr_extract.h"

/* returns the temp .amr file handle (opened for reading) and its size, or -1 if extraction failed */
static VMFILE extract_audio(VMFILE src, VMUINT srcsize, VMUINT* outsize) {
    short wp[24]; char p[16]; VMINT d = vm_get_system_driver(), i; int r;
    if (d < 0) return -1;
    p[0] = (char)d; p[1] = ':'; p[2] = '\\'; p[3] = 'a'; p[4] = 'i'; p[5] = 'k'; p[6] = 'v'; p[7] = 'o'; p[8] = '.'; p[9] = 'a'; p[10] = 'm'; p[11] = 'r'; p[12] = 0;
    if (vm_ascii_to_ucs2(wp, (VMINT)sizeof(wp), p) != 0) return -1;
    g_ax_in = src;
    g_ax_out = vm_file_open(wp, MODE_CREATE_ALWAYS_WRITE, 1);
    if (g_ax_out < 0) { g_ax_out = -1; return -1; }
    r = amr_extract(srcsize);
    vm_file_close(g_ax_out); g_ax_out = -1;
    if (r < 100) return -1;
    i = vm_file_open(wp, MODE_READ, 1);
    if (i < 0) return -1;
    *outsize = (VMUINT)r;
    return i;
}

static void voice_send_g_vname(void) {
    VMUINT size = 0;
    VMFILE f;
    char m[48];
    f = vm_file_open(g_vname, MODE_READ, 1);
    if (f < 0) { hist_add("\n[cannot open clip]"); return; }
    vm_file_getfilesize(f, &size);
    if (size == 0 || size > VOICE_MAX_BYTES) {
        vm_file_close(f);
        hist_add(size == 0 ? "\n[clip is empty]" : "\n[clip too big - record 5-10 s]");
        return;
    }
    {
        VMUINT asz = 0;
        VMFILE af = extract_audio(f, size, &asz);
        if (af >= 0) { vm_file_close(f); f = af; size = asz; hist_add("\n[audio extracted]"); }
        else if (size > AUDIO_MAX_BYTES) {
            vm_file_close(f);
            hist_add("\n[cannot read audio, clip too big - record 5-10 s]");
            return;
        }
    }
    g_vfile = f; g_vsize = size; g_vsent = 0;
    g_vhdr_len = sprintf(g_vhdr, "V %d\n", (int)size);
    g_vhdr_sent = 0; g_vchunk_len = g_vchunk_sent = 0;
    g_vtext_len = 0; g_vtext[0] = 0;
    sprintf(m, "\n[sending %d KB, ~%d s]", (int)(size >> 10), (int)((size >> 11) + 3));
    hist_add(m);
    g_voice_mode = 1; g_busy = 1; g_await_video = 0; g_last_prog = vm_get_tick_count();
    g_tcp = vm_tcp_connect(SERVER_HOST, SERVER_PORT, SERVER_APN, tcp_cb);
    if (g_tcp < 0) {
        hist_add("\n[cannot connect]");
        g_voice_mode = 0; g_busy = 0; voice_free();
    } else watchdog_start();
}

/* 1.5 s after the recorder is stopped the file is finished: send it */
static void rec_upload_timer(VMINT tid) {
    int i;
    vm_delete_timer(tid); g_rec_timer = -1;
    for (i = 0; i < MAX_APP_NAME_LEN && g_rec_wname[i]; i++) g_vname[i] = g_rec_wname[i];
    g_vname[i] = 0;
    voice_send_g_vname();
    draw();
}

/* newest .3gp on the phone drive -> server */
static void voice_send_newest(void) {
    short root[4];
    vm_time_t best;
    VMINT found = 0, drv;
    if (g_busy) return;
    drv = vm_get_system_driver();
    if (drv < 0) { hist_add("\n[no phone drive]"); return; }
    root[0] = (short)drv; root[1] = ':'; root[2] = '\\'; root[3] = 0;
    best.year = best.mon = best.day = best.hour = best.min = best.sec = 0;
    g_vname[0] = 0;
    scan_dir(root, 0, &best, &found);
    if (!found) { hist_add("\n[no video found - record one first]"); return; }
    voice_send_g_vname();
}

/* # or menu > Voice note.
   1st press: try the real microphone; if the phone refuses, tell the user to record a video and press *.
   2nd press (while recording): stop and send. */
static void voice_toggle(void) {
    char m[64];
    if (g_busy) return;
    commit_pending();
    if (g_rec) {
        g_rec = 0;
        vm_record_stop();
        hist_add("\n[recording stopped]");
        g_rec_timer = vm_create_timer(1500, rec_upload_timer);
        return;
    }
    if (mic_start()) {
        g_rec = 1;
        hist_add("\n[recording... press # to stop]");
        return;
    }
    sprintf(m, "\n[mic refused (%d). Record a short video with the camera, then press * to send it]", (int)g_mic_ret);
    hist_add(m);
    g_await_video = 1;
}

static void quit_app(void) {
    save_state();
    if (g_tcp != -1) { vm_tcp_close(g_tcp); g_tcp = -1; }
    vm_exit_app();
}

/* ---- install: copy this app under the Weather menu app's package name, in several
   candidate folders at once (we don't know which one the firmware honours) ---- */
#define INST_N 3
#define TARGET_N 5
static const char* TARGET_PKG[TARGET_N]   = {"mre.vxp.gameloft.asphalt6", "mre.vxp.gameloft.diamondtwister2", "mre.vxp.gameloft.store", "mre.vxp.operasoftware.operamini", "mre.vxp.hmd.msnweather"};
static const char* TARGET_SHORT[TARGET_N] = {"Asphalt 6", "Diamond Twist", "Store", "Opera Mini", "Weather"};
static VMINT g_target = 0;
static const char* INST_DIR[INST_N]  = {"\\MRE\\save", "\\MRE\\save", "\\MRE\\save"};
/* kind: 0 = package name, 1 = package name + ".vxp", 2 = AIKON.vxp */
static const char INST_KIND[INST_N]  = {0, 1, 2};

static VMINT inst_path(short* wp, VMINT k, VMINT dirOnly, VMINT tg) {
    char p[96]; VMINT d = vm_get_system_driver(), i = 0, j;
    if (d < 0) return 0;
    p[i++] = (char)d; p[i++] = ':';
    for (j = 0; INST_DIR[k][j]; j++) p[i++] = INST_DIR[k][j];
    if (!dirOnly) {
        if (p[i - 1] != '\\') p[i++] = '\\';
        if (INST_KIND[k] == 2) { const char* a = "AIKON.vxp"; for (j = 0; a[j]; j++) p[i++] = a[j]; }
        else {
            for (j = 0; TARGET_PKG[tg][j]; j++) p[i++] = TARGET_PKG[tg][j];
            if (INST_KIND[k] == 1) { const char* a = ".vxp"; for (j = 0; a[j]; j++) p[i++] = a[j]; }
        }
    }
    p[i] = 0;
    return vm_ascii_to_ucs2(wp, 192, p) == 0;
}

static void u2a(char* dst, int n, const unsigned short* w) {
    int i = 0;
    while (w[i] && i < n - 1) { dst[i] = (char)(w[i] < 128 ? w[i] : '?'); i++; }
    dst[i] = 0;
}

/* show my own path, whether I'm registered, and how the phone registered its other apps */
static void appmgr_status(void) {
    short src[MAX_APP_NAME_LEN]; vm_install_id id; VMUINT num = 0, i; char m[120], t[64]; VMINT r;
    static vm_install_id ids[10];
    static vm_install_info inf;
    g_menu = 0;
    src[0] = 0;
    if (vm_get_exec_filename(src) != 0 || !src[0]) { hist_add("\n[status: cannot find myself]"); return; }
    u2a(t, sizeof(t), (const unsigned short*)src);
    sprintf(m, "\n[me: %s]", t); hist_add(m);
    id[0] = 0;
    r = vm_appmgr_is_installed(src, id);
    vm_appmgr_get_installed_list(VM_APPMGR_MRE_ALL_FLAG, 0, &num);
    sprintf(m, "\n[installed: %s. registered apps: %d]", r ? "YES" : "no", (int)num);
    hist_add(m);
    if (num > 10) num = 10;
    if (num > 0 && vm_appmgr_get_installed_list(VM_APPMGR_MRE_ALL_FLAG, ids, &num) == 0) {
        if (num > 10) num = 10;
        for (i = 0; i < num; i++) {
            if (vm_appmgr_get_install_info(ids[i], &inf) != 0) continue;
            u2a(t, sizeof(t), (const unsigned short*)inf.app_path);
            sprintf(m, "\n#%d type %d pos %d %s", (int)i, (int)inf.install_type, (int)inf.store_pos, t);
            hist_add(m);
        }
    }
}

/* the phone's own app manager: official install, undone by Remove */
static void install_to_menu(void) {
    short src[MAX_APP_NAME_LEN]; vm_install_id id; char m[80]; VMINT r;
    g_menu = 0;
    src[0] = 0;
    if (vm_get_exec_filename(src) != 0 || !src[0]) { hist_add("\n[install: cannot find myself]"); return; }
    id[0] = 0;
    r = vm_appmgr_install(src, 0, id);
    sprintf(m, "\n[install result: %d %s]", (int)r, r == 0 ? "(OK - look in the app list)" : "(failed)");
    hist_add(m);
}

static void remove_from_menu(void) {
    {
        short src[MAX_APP_NAME_LEN]; vm_install_id id;
        src[0] = 0; id[0] = 0;
        if (vm_get_exec_filename(src) == 0 && src[0] && vm_appmgr_is_installed(src, id)) {
            VMINT r = vm_appmgr_uninstall(id);
            hist_add(r == 0 ? "\n[uninstalled]" : "\n[uninstall failed]");
        }
    }
    short dst[96]; char m[48]; VMINT k, t, c = 0;
    g_menu = 0;
    for (t = 0; t < TARGET_N; t++)
        for (k = 0; k < INST_N; k++)
            if (inst_path(dst, k, 0, t) && vm_file_delete(dst) == 0) c++;
    sprintf(m, "\n[removed %d copies]", (int)c); hist_add(m);
}

static void menu_select(void) {
    switch (g_menu_sel) {
    case 0: g_menu = 0; voice_toggle(); break;
    case 1: g_theme = (g_theme + 1) & 3; save_state(); break;
    case 2: cancel_all(0); g_hist_len = 0; g_hist[0] = 0; g_scroll = 0; g_reply_start = 0; hist_add("Chat cleared."); g_menu = 0; save_state(); break;
    case 3: appmgr_status(); break;
    case 4: install_to_menu(); break;
    case 5: remove_from_menu(); break;
    case 6: quit_app(); break;
    default: g_menu = 0; break;
    }
}

/* ---- drawing: wrap history into lines, show the tail + input box ---- */
static void put(VMINT y, const char* s, VMINT len) {
    short wide[96];
    VMINT n;
    char tmp[96];
    VMINT i;
    if (len > 90) len = 90;
    for (i = 0; i < len; i++) tmp[i] = s[i];
    tmp[len] = 0;
    /* vm_ascii_to_ucs2 returns 0 on success (NOT the length); size is in bytes */
    n = vm_ascii_to_ucs2(wide, (VMINT)sizeof(wide), tmp);
    if (n == 0 && len > 0) vm_graphic_textout_to_layer(layer_hdl[0], 2, y, wide, len);
}

static VMINT slen(const char* s) { VMINT n = 0; while (s[n]) n++; return n; }

static void draw_menu(VMINT w, VMINT h, VMINT lh) {
    static const char* labels[MENU_N] = {"Voice note", 0, "Clear chat", "Check install", "Install app", "Uninstall app", "Exit", "Close menu"};
    VMINT i, y = 2 + lh * 2;
    const theme_t* t = &THEMES[g_theme];
    put(2, "AIKON menu", 10);
    for (i = 0; i < MENU_N; i++, y += lh + 4) {
        char line[40];
        if (i == 1) sprintf(line, "Theme: %s", t->name);

        else sprintf(line, "%s", labels[i]);
        if (i == g_menu_sel) {
            setc(t->acc);
            vm_graphic_fill_rect_ex(layer_hdl[0], 0, y - 2, w, lh + 3);
            setc(t->bg);
            put(y, line, slen(line));
            setc(t->fg);
        } else {
            put(y, line, slen(line));
        }
    }
    put(h - lh, "Select          Back", 20);
}

static void draw(void) {
    VMINT w, h, lh, cpl, rows, y, i, total = 0;
    VMINT starts[256], lens[256];
    VMINT pos = 0, ls = 0, col = 0;
    VMINT first, last;
    const theme_t* t = &THEMES[g_theme];
    if (layer_hdl[0] == -1) return;
    w = vm_graphic_get_screen_width();
    h = vm_graphic_get_screen_height();
    lh = vm_graphic_get_character_height() + 1;
    cpl = 0; while ((cpl + 1) * 9 <= w) cpl++; if (cpl < 10) cpl = 10; if (cpl > 80) cpl = 80;
    setc(t->bg);
    vm_graphic_fill_rect_ex(layer_hdl[0], 0, 0, w, h);
    setc(t->fg);

    if (g_menu) {
        draw_menu(w, h, lh);
        vm_graphic_flush_layer(layer_hdl, 1);
        return;
    }

    /* break history into display lines (newline or width) */
    while (pos <= g_hist_len && total < 256) {
        if (pos == g_hist_len || g_hist[pos] == '\n' || col >= cpl) {
            starts[total] = ls; lens[total] = pos - ls; total++;
            if (pos < g_hist_len && g_hist[pos] == '\n') pos++;
            ls = pos; col = 0;
            if (pos >= g_hist_len) break;
        } else { pos++; col++; }
    }
    rows = 0; while ((rows + 1) * lh <= h - lh * 3 - 4) rows++;
    if (g_scroll > total - rows) g_scroll = total - rows;
    if (g_scroll < 0) g_scroll = 0;
    last = total - g_scroll;
    first = last - rows; if (first < 0) first = 0;
    y = 2;
    for (i = first; i < last; i++, y += lh) put(y, g_hist + starts[i], lens[i]);

    /* input box */
    y = h - lh * 3;
    setc(t->acc);
    vm_graphic_fill_rect_ex(layer_hdl[0], 0, y - 2, w, 1);
    setc(t->fg);
    {
        VMINT from = g_in_len > cpl - 2 ? g_in_len - (cpl - 2) : 0;
        char line[96]; VMINT k = 0;
        line[k++] = '>'; line[k++] = ' ';
        for (i = from; i < g_in_len && k < 94; i++) line[k++] = g_in[i];
        line[k++] = '_';
        put(y, line, k);
    }
    {
        char st[40]; VMINT sl = 0;
        if (g_busy) {
            if (g_voice_mode && g_vsent < g_vsize) sprintf(st, "sending %d/%d KB", (int)(g_vsent >> 10), (int)(g_vsize >> 10));
            else if (g_voice_mode) sprintf(st, "transcribing...");
            else sprintf(st, "waiting for reply...");
        } else if (g_await_video) sprintf(st, "* = send video");
        else sprintf(st, g_upper ? "[ABC] #=voice" : "[abc] #=voice");
        while (st[sl]) sl++;
        put(h - lh * 2, st, sl);
    }
    put(h - lh, g_busy ? "Menu          Cancel" : "Menu            Del", 20);
    vm_graphic_flush_layer(layer_hdl, 1);
}

void vm_main(void) {
    layer_hdl[0] = -1;
    vm_reg_sysevt_callback(handle_sysevt);
    vm_reg_keyboard_callback(handle_keyevt);
    vm_reg_pen_callback(handle_penevt);
    vm_res_init();
}

void handle_sysevt(VMINT message, VMINT param) {
    switch (message) {
    case VM_MSG_CREATE:
    case VM_MSG_ACTIVE:
        layer_hdl[0] = vm_graphic_create_layer(0, 0,
            vm_graphic_get_screen_width(), vm_graphic_get_screen_height(), -1);
        vm_graphic_set_clip(0, 0,
            vm_graphic_get_screen_width(), vm_graphic_get_screen_height());
        if (message == VM_MSG_CREATE) load_state();
        if (message == VM_MSG_CREATE && g_hist_len == 0)
            hist_add("AIKON ready. Type and press OK.");
        break;
    case VM_MSG_PAINT:
        draw();
        break;
    case VM_MSG_INACTIVE:
        if (layer_hdl[0] != -1) { vm_graphic_delete_layer(layer_hdl[0]); layer_hdl[0] = -1; }
        break;
    case VM_MSG_QUIT:
        save_state();
        commit_pending();
        voice_free();
        if (g_tcp != -1) { vm_tcp_close(g_tcp); g_tcp = -1; }
        if (layer_hdl[0] != -1) { vm_graphic_delete_layer(layer_hdl[0]); layer_hdl[0] = -1; }
        vm_res_deinit();
        break;
    }
}

void handle_keyevt(VMINT event, VMINT keycode) {
    if (event != VM_KEY_EVENT_DOWN && event != VM_KEY_EVENT_REPEAT) return;
    if (g_menu) {
        if (keycode == VM_KEY_UP) { g_menu_sel = (g_menu_sel + MENU_N - 1) % MENU_N; }
        else if (keycode == VM_KEY_DOWN) { g_menu_sel = (g_menu_sel + 1) % MENU_N; }
        else if (keycode == VM_KEY_LEFT) { if (g_menu_sel == 1) g_theme = (g_theme + 3) & 3; }
        else if (keycode == VM_KEY_RIGHT) { if (g_menu_sel == 1) g_theme = (g_theme + 1) & 3; }
        else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) { menu_select(); }
        else if (keycode == VM_KEY_BACK || keycode == VM_KEY_RIGHT_SOFTKEY || keycode == VM_KEY_CLEAR) { g_menu = 0; }
        if (layer_hdl[0] != -1 || g_menu == 0) draw();
        return;
    }
    if (keycode >= VM_KEY_NUM0 && keycode <= VM_KEY_NUM9) {
        type_key(keycode - VM_KEY_NUM0);
    } else if (keycode == VM_KEY_RIGHT || keycode == VM_KEY_POUND) {
        voice_toggle();
    } else if (keycode == VM_KEY_STAR) {
        if (g_await_video) voice_send_newest();
        else { g_upper = !g_upper; commit_pending(); }
    } else if (keycode == VM_KEY_OK) {
        send_message();
    } else if (keycode == VM_KEY_LEFT_SOFTKEY) {
        commit_pending(); g_menu = 1; g_menu_sel = 0;
    } else if (keycode == VM_KEY_RIGHT_SOFTKEY && g_busy) {
        cancel_all("\n[cancelled]");
        save_state();
    } else if (keycode == VM_KEY_RIGHT_SOFTKEY || keycode == VM_KEY_CLEAR || keycode == VM_KEY_LEFT) {
        commit_pending();
        if (g_in_len > 0) g_in[--g_in_len] = 0;
    } else if (keycode == VM_KEY_UP) {
        g_scroll++;
    } else if (keycode == VM_KEY_DOWN) {
        if (g_scroll > 0) g_scroll--;
    } else if (keycode == VM_KEY_BACK) {
        quit_app();
        return;
    }
    draw();
}

void handle_penevt(VMINT event, VMINT x, VMINT y) {}

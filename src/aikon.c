/* AIKON-VXP: chat client for MediaTek MRE feature phones (Nokia 210 TA-1139).
 * Type with the keypad (multi-tap), press OK / left soft key to send.
 * Plain TCP for now: sends  "Q <text>\n"  and shows everything the server
 * sends back until it closes the connection. TLS comes later.
 * Keys: 0-9 type, * = shift case, UP/DOWN scroll, OK = send, left soft = menu,
 *       right soft or CLEAR = delete, # or RIGHT arrow = mic, BACK = quit. */

#include "vmsys.h"
#include "vmio.h"
#include "vmgraph.h"
#include "vmchset.h"
#include "vmstdlib.h"
#include "vmsock.h"
#include "vmtimer.h"
#include "vmmm.h"
#include "vm4res.h"

#define SERVER_HOST  "example.com"   /* EDIT: your server */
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

/* ---- voice dictation (built-in mic -> server whisper.cpp -> text) ---- */
#define VOICE_MAX_BYTES 60000        /* ~40 s of AMR; longer clips are cut */
static VMINT  g_rec = 0;             /* 1 while recording */
static VMINT  g_voice_mode = 0;      /* 1 while a voice upload is in flight */
static short  g_rec_wname[128];      /* real file name filled by the phone */
static char*  g_vbuf = 0;            /* header + audio bytes to upload */
static VMINT  g_vlen = 0, g_vsent = 0;
static VMINT  g_mic_ret = -99;       /* raw value vm_record_start returned */
static VMINT  g_stop_ret = -99;
static VMINT  g_stop_pending = 0;    /* waiting for the phone to finish writing */
static VMINT  g_upl_timer = -1;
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
    g_busy = 1;
    g_tcp = vm_tcp_connect(SERVER_HOST, SERVER_PORT, SERVER_APN, tcp_cb);
    if (g_tcp < 0) {
        hist_add("[cannot connect]"); g_busy = 0;
    } else {
        for (i = 0; i < n; i++) g_req_buf[i] = req[i];
        g_req_len = n;
    }
    draw();
}

static void tcp_cb(VMINT handle, VMINT event) {
    char buf[200];
    VMINT n;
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
    draw();
}

static void voice_free(void) {
    if (g_vbuf) { vm_free(g_vbuf); g_vbuf = 0; }
    g_vlen = g_vsent = 0;
}

/* voice upload finished (or failed): put the text into the input line */
static void voice_done(void) {
    VMINT i;
    g_voice_mode = 0; g_busy = 0;
    voice_free();
    vm_file_delete(g_rec_wname);
    if (g_vtext_len > 0) {
        commit_pending();
        for (i = 0; i < g_vtext_len && g_in_len < INPUT_MAX; i++) g_in[g_in_len++] = g_vtext[i];
        g_in[g_in_len] = 0;
    } else {
        hist_add("\n[voice failed]");
    }
}

/* write as much of header+audio as the socket accepts; rest on CAN_WRITE */
static void voice_pump(VMINT handle) {
    while (g_vsent < g_vlen) {
        VMINT chunk = g_vlen - g_vsent;
        VMINT w;
        if (chunk > 512) chunk = 512;
        w = vm_tcp_write(handle, g_vbuf + g_vsent, chunk);
        if (w <= 0) break;
        g_vsent += w;
    }
}

static void voice_upload(void) {
    VMFILE f;
    VMUINT size = 0, nread = 0;
    char hdr[24];
    VMINT hl;
    f = vm_file_open(g_rec_wname, MODE_READ, 1);
    if (f < 0) {
        char m[48], nm[64];
        nm[0] = 0;
        vm_ucs2_to_ascii((VMSTR)nm, (VMINT)sizeof(nm), g_rec_wname);
        nm[63] = 0;
        sprintf(m, "\n[no file] s=%d t=%d", (int)g_mic_ret, (int)g_stop_ret);
        hist_add(m);
        hist_add("\nname:");
        hist_add("\n");
        hist_add(nm);
        return;
    }
    vm_file_getfilesize(f, &size);
    if (size == 0 || size > VOICE_MAX_BYTES) {
        vm_file_close(f); vm_file_delete(g_rec_wname);
        hist_add(size == 0 ? "\n[empty recording]" : "\n[recording too long]");
        return;
    }
    hl = sprintf(hdr, "V %d\n", (int)size);
    g_vbuf = (char*)vm_malloc(hl + size);
    if (!g_vbuf) { vm_file_close(f); hist_add("\n[out of memory]"); return; }
    {
        VMINT i;
        for (i = 0; i < hl; i++) g_vbuf[i] = hdr[i];
    }
    vm_file_read(f, g_vbuf + hl, size, &nread);
    vm_file_close(f);
    g_vlen = hl + (VMINT)nread;
    g_vsent = 0;
    g_vtext_len = 0; g_vtext[0] = 0;
    g_voice_mode = 1; g_busy = 1;
    g_tcp = vm_tcp_connect(SERVER_HOST, SERVER_PORT, SERVER_APN, tcp_cb);
    if (g_tcp < 0) { hist_add("\n[cannot connect]"); voice_done(); g_vtext_len = 0; }
}

static void upl_timer(VMINT tid) {
    if (g_upl_timer != -1) { vm_delete_timer(g_upl_timer); g_upl_timer = -1; }
    if (g_stop_pending) { g_stop_pending = 0; voice_upload(); draw(); }
}

static void rec_cb(VMINT result) {
    if (g_stop_pending) {                 /* phone reports the file is finished */
        if (g_upl_timer != -1) { vm_delete_timer(g_upl_timer); g_upl_timer = -1; }
        g_stop_pending = 0;
        voice_upload();
        draw();
        return;
    }
    if (result != VM_RECORD_SUCCEED && g_rec) {
        g_rec = 0;
        hist_add("\n[recording error]");
        draw();
    }
}

/* ---- themes + menu ---- */
typedef struct { unsigned short bg, fg, acc; const char* name; } theme_t;
static const theme_t THEMES[4] = {
    {0xFFFF, 0x0000, 0x001F, "Light"},
    {0x0000, 0xFFFF, 0xBDF7, "Dark"},
    {0x0000, 0x07E0, 0xFFE0, "Terminal"},
    {0x0010, 0xFFFF, 0x07FF, "Ocean"}
};
#define MENU_N 5
static VMINT g_theme = 0, g_menu = 0, g_menu_sel = 0;

static void setc(unsigned short c) {
    vm_graphic_color col;
    VMUINT r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    col.vm_color_565 = c;
    col.vm_color_888 = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    vm_graphic_setcolor(&col);
}

/* Try many drive/folder spellings: the SDK docs do not say which one this phone wants. */
static VMINT mic_start(void) {
    VMINT drvs[2], di, df, dd, ff;
    static const char* dirs[3] = {"rec", "", "aikon"};
    drvs[0] = vm_get_removable_driver();
    drvs[1] = vm_get_system_driver();
    for (di = 0; di < 2; di++) {
        char d1[2], d2[3], d3[4];
        if (drvs[di] < 0) continue;
        d1[0] = (char)drvs[di]; d1[1] = 0;
        d2[0] = d1[0]; d2[1] = ':'; d2[2] = 0;
        d3[0] = d1[0]; d3[1] = ':'; d3[2] = '\\'; d3[3] = 0;
        for (df = 0; df < 3; df++) {
            const char* dn = df == 0 ? d1 : (df == 1 ? d2 : d3);
            for (dd = 0; dd < 3; dd++)
                for (ff = 0; ff < 2; ff++)
                {
                    g_rec_wname[0] = 0;
                    g_mic_ret = vm_record_start((VMSTR)dn, (VMSTR)dirs[dd], (VMSTR)"voice",
                            ff == 0 ? VM_FORMAT_AMR : VM_FORMAT_WAV, g_rec_wname, rec_cb);
                    /* the phone fills in a file name even when it refuses to record,
                       so only the documented success value (1) counts */
                    if (g_mic_ret == VM_RECORD_SUCCEED)
                        return 1;
                }
        }
    }
    return 0;
}

/* Right arrow (or menu > Voice) starts recording; again stops and sends it */
static void voice_toggle(void) {
    if (g_busy) return;
    commit_pending();
    if (!g_rec) {
        if (mic_start()) { g_rec = 1; return; }
        {
            /* diagnostics: can the app create a file on the phone drive at all? */
            char m[96];
            short wp[40];
            VMFILE tf = -99;
            if (vm_ascii_to_ucs2(wp, (VMINT)sizeof(wp), (VMSTR)"C:\\aikon_t.txt") == 0) {
                tf = vm_file_open(wp, MODE_CREATE_ALWAYS_WRITE, 1);
                if (tf >= 0) { vm_file_close(tf); vm_file_delete(wp); }
            }
            sprintf(m, "\n[mic failed ret=%d sys=%d fs=%d]",
                    (int)g_mic_ret, (int)vm_get_system_driver(), (int)tf);
            hist_add(m);
        }
    } else {
        g_rec = 0;
        g_stop_ret = vm_record_stop();
        g_stop_pending = 1;               /* upload when the phone says it is done, or after 2 s */
        if (g_upl_timer != -1) vm_delete_timer(g_upl_timer);
        g_upl_timer = vm_create_timer(2000, upl_timer);
    }
}

static void quit_app(void) {
    if (g_tcp != -1) { vm_tcp_close(g_tcp); g_tcp = -1; }
    vm_exit_app();
}

static void menu_select(void) {
    switch (g_menu_sel) {
    case 0: g_menu = 0; voice_toggle(); break;
    case 1: g_theme = (g_theme + 1) & 3; break;
    case 2: g_hist_len = 0; g_hist[0] = 0; g_scroll = 0; hist_add("Chat cleared."); g_menu = 0; break;
    case 3: quit_app(); break;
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
    static const char* labels[MENU_N] = {"Voice (mic)", 0, "Clear chat", "Exit", "Close menu"};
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
    if (g_rec) put(h - lh * 2, "REC... # = stop", 14);
    else if (g_busy) put(h - lh * 2, g_voice_mode ? "transcribing..." : "waiting for reply...", g_voice_mode ? 15 : 20);
    else put(h - lh * 2, g_upper ? "[ABC]  # = mic" : "[abc]  # = mic", 14);
    put(h - lh, "Menu            Del", 20);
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
        commit_pending();
        if (g_rec) { vm_record_stop(); g_rec = 0; }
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
        g_upper = !g_upper; commit_pending();
    } else if (keycode == VM_KEY_OK) {
        send_message();
    } else if (keycode == VM_KEY_LEFT_SOFTKEY) {
        commit_pending(); g_menu = 1; g_menu_sel = 0;
    } else if (keycode == VM_KEY_RIGHT_SOFTKEY || keycode == VM_KEY_CLEAR) {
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

/* AIKON-VXP: chat client for MediaTek MRE feature phones (Nokia 210 TA-1139).
 * Type with the keypad (multi-tap), press OK / left soft key to send.
 * Plain TCP for now: sends  "Q <text>\n"  and shows everything the server
 * sends back until it closes the connection. TLS comes later.
 * Keys: 0-9 type, * = shift case, # = new line char off, UP/DOWN scroll,
 *       OK or left soft = send, right soft or CLEAR = delete, BACK = quit. */

#include "vmsys.h"
#include "vmio.h"
#include "vmgraph.h"
#include "vmchset.h"
#include "vmstdlib.h"
#include "vmsock.h"
#include "vmtimer.h"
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

static const char* KEYMAP[10] = {
    " 0", ".,?!'1-@", "abc2", "def3", "ghi4", "jkl5", "mno6", "pqrs7", "tuv8", "wxyz9"
};

void handle_sysevt(VMINT message, VMINT param);
void handle_keyevt(VMINT event, VMINT keycode);
void handle_penevt(VMINT event, VMINT x, VMINT y);
static void draw(void);
static void tcp_cb(VMINT handle, VMINT event);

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
        vm_tcp_write(handle, g_req_buf, g_req_len);
        break;
    case VM_TCP_EVT_CAN_READ:
        n = vm_tcp_read(handle, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = 0;
            hist_add(buf);
        } else if (n == VM_TCP_READ_EOF) {
            vm_tcp_close(handle); g_tcp = -1; g_busy = 0;
        }
        break;
    case VM_TCP_EVT_PIPE_CLOSED:
        g_tcp = -1; g_busy = 0;
        break;
    case VM_TCP_EVT_PIPE_BROKEN:
        hist_add("[connection broken]"); g_tcp = -1; g_busy = 0;
        break;
    case VM_TCP_EVT_HOST_NOT_FOUND:
        hist_add("[server not found]"); g_tcp = -1; g_busy = 0;
        break;
    default:
        return;
    }
    draw();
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
    n = vm_ascii_to_ucs2(wide, 96, tmp);
    if (n > 0) vm_graphic_textout_to_layer(layer_hdl[0], 2, y, wide, n);
}

static void draw(void) {
    vm_graphic_color c;
    VMINT w, h, lh, cpl, rows, y, i, total = 0;
    VMINT starts[256], lens[256];
    VMINT pos = 0, ls = 0, col = 0;
    VMINT first, last;
    if (layer_hdl[0] == -1) return;
    w = vm_graphic_get_screen_width();
    h = vm_graphic_get_screen_height();
    lh = vm_graphic_get_character_height() + 1;
    cpl = 0; while ((cpl + 1) * 9 <= w) cpl++; if (cpl < 10) cpl = 10; if (cpl > 80) cpl = 80;
    c.vm_color_565 = VM_COLOR_WHITE; vm_graphic_setcolor(&c);
    vm_graphic_fill_rect_ex(layer_hdl[0], 0, 0, w, h);
    c.vm_color_565 = VM_COLOR_BLACK; vm_graphic_setcolor(&c);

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
    vm_graphic_fill_rect_ex(layer_hdl[0], 0, y - 2, w, 1);
    {
        VMINT from = g_in_len > cpl - 2 ? g_in_len - (cpl - 2) : 0;
        char line[96]; VMINT k = 0;
        line[k++] = '>'; line[k++] = ' ';
        for (i = from; i < g_in_len && k < 94; i++) line[k++] = g_in[i];
        line[k++] = '_';
        put(y, line, k);
    }
    put(h - lh * 2, g_busy ? "waiting for reply..." : (g_upper ? "[ABC]" : "[abc]"), g_busy ? 20 : 5);
    put(h - lh, "Send            Del", 20);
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
        if (g_tcp != -1) { vm_tcp_close(g_tcp); g_tcp = -1; }
        if (layer_hdl[0] != -1) { vm_graphic_delete_layer(layer_hdl[0]); layer_hdl[0] = -1; }
        vm_res_deinit();
        break;
    }
}

void handle_keyevt(VMINT event, VMINT keycode) {
    if (event != VM_KEY_EVENT_DOWN && event != VM_KEY_EVENT_REPEAT) return;
    if (keycode >= VM_KEY_NUM0 && keycode <= VM_KEY_NUM9) {
        type_key(keycode - VM_KEY_NUM0);
    } else if (keycode == VM_KEY_STAR) {
        g_upper = !g_upper; commit_pending();
    } else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
        send_message();
    } else if (keycode == VM_KEY_RIGHT_SOFTKEY || keycode == VM_KEY_CLEAR) {
        commit_pending();
        if (g_in_len > 0) g_in[--g_in_len] = 0;
    } else if (keycode == VM_KEY_UP) {
        g_scroll++;
    } else if (keycode == VM_KEY_DOWN) {
        if (g_scroll > 0) g_scroll--;
    } else if (keycode == VM_KEY_BACK) {
        if (g_tcp != -1) { vm_tcp_close(g_tcp); g_tcp = -1; }
        vm_exit_app();
        return;
    }
    draw();
}

void handle_penevt(VMINT event, VMINT x, VMINT y) {}

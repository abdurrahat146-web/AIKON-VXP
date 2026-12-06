/* ROMLIST: lists the files the phone's firmware keeps in a few places (ROM drive, MRE folders),
 * so we can find the numbered ROM apps behind the home-screen menu entries (Opera, Games...).
 * UP/DOWN = move, OK = launch the highlighted entry (to see which menu app it is), BACK = exit.
 * Built-in menu apps are named like 271543384.rom. A .vxp saved in MRE\ with the same number
 * replaces that menu entry. */

#include "vmsys.h"
#include "vmio.h"
#include "vmgraph.h"
#include "vmchset.h"
#include "vmstdlib.h"
#include "vmtimer.h"
#include "vmpromng.h"
#include "vm4res.h"

#define MAX_E 90

VMINT layer_hdl[1];

typedef struct { short path[48]; char label[30]; } entry_t;
static entry_t g_e[MAX_E];
static VMINT g_n = 0, g_sel = 0, g_top = 0;
static char g_head[48] = "scanning...";
static vm_fileinfo_ext g_fi;

void handle_sysevt(VMINT message, VMINT param);
void handle_keyevt(VMINT event, VMINT keycode);
void handle_penevt(VMINT event, VMINT x, VMINT y);
static void draw(void);

static VMINT wl(const short* w) { VMINT n = 0; while (w[n]) n++; return n; }

static void setc(unsigned short c) {
    vm_graphic_color col;
    VMUINT r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    col.vm_color_565 = c;
    col.vm_color_888 = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    vm_graphic_setcolor(&col);
}

static void put(VMINT y, const char* s) {
    short wide[64];
    char tmp[64];
    VMINT i = 0;
    while (s[i] && i < 40) { tmp[i] = s[i]; i++; }
    tmp[i] = 0;
    if (vm_ascii_to_ucs2(wide, (VMINT)sizeof(wide), tmp) == 0 && i > 0)
        vm_graphic_textout_to_layer(layer_hdl[0], 2, y, wide, i);
}

/* scan one root (ASCII text like "Z:\" or "\MRE\") */
static void scan_root(const char* root) {
    short pat[48];
    short base[48];
    char tmp[48];
    VMINT i, bl, h;
    for (i = 0; root[i] && i < 40; i++) tmp[i] = root[i];
    tmp[i] = 0;
    if (vm_ascii_to_ucs2(base, (VMINT)sizeof(base), tmp) != 0) return;
    bl = wl(base);
    for (i = 0; i < bl; i++) pat[i] = base[i];
    pat[bl] = '*'; pat[bl + 1] = 0;
    h = vm_find_first_ext(pat, &g_fi);
    if (h < 0) return;
    do {
        VMINT nl = wl(g_fi.filefullname), k, isdir = (g_fi.attributes & VM_FS_ATTR_DIR) ? 1 : 0;
        if (g_n >= MAX_E) break;
        if (isdir && g_fi.filefullname[0] == '.') continue;
        if (bl + nl >= 47) continue;
        for (k = 0; k < bl; k++) g_e[g_n].path[k] = base[k];
        for (k = 0; k < nl; k++) g_e[g_n].path[bl + k] = g_fi.filefullname[k];
        g_e[g_n].path[bl + nl] = 0;
        {
            VMINT p = 0;
            for (k = 0; k < bl && p < 28; k++) g_e[g_n].label[p++] = (char)(base[k] < 128 ? base[k] : '?');
            if (isdir && p < 28) g_e[g_n].label[p++] = '[';
            for (k = 0; k < nl && p < 28; k++) g_e[g_n].label[p++] = (char)(g_fi.filefullname[k] < 128 ? g_fi.filefullname[k] : '?');
            if (isdir && p < 28) g_e[g_n].label[p++] = ']';
            g_e[g_n].label[p] = 0;
        }
        g_n++;
    } while (vm_find_next_ext(h, &g_fi) == 0);
    vm_find_close(h);
}

static void scan_all(void) {
    static const char* roots[] = {"Z:\\", "Y:\\", "X:\\", "\\", "C:\\MRE\\", "D:\\MRE\\", "E:\\MRE\\", "C:\\"};
    VMINT i;
    g_n = 0;
    for (i = 0; i < 8; i++) scan_root(roots[i]);
    sprintf(g_head, "ROM/MRE files: %d", (int)g_n);
}

static void launch_cb(VMINT tid) { vm_delete_timer_ex(tid); vm_exit_app(); }

static void launch(void) {
    if (g_n == 0) return;
    vm_pmng_set_bg();
    vm_start_app(g_e[g_sel].path, 0, 0);
    vm_create_timer_ex(10, launch_cb);
}

static void draw(void) {
    VMINT w, h, lh, rows, i, y;
    if (layer_hdl[0] == -1) return;
    w = vm_graphic_get_screen_width();
    h = vm_graphic_get_screen_height();
    lh = vm_graphic_get_character_height() + 2;
    setc(0xFFFF);
    vm_graphic_fill_rect_ex(layer_hdl[0], 0, 0, w, h);
    setc(0x0000);
    put(2, g_head);
    rows = (h - lh * 3) / lh;
    if (g_sel < g_top) g_top = g_sel;
    if (g_sel >= g_top + rows) g_top = g_sel - rows + 1;
    y = 2 + lh;
    for (i = g_top; i < g_n && i < g_top + rows; i++, y += lh) {
        char line[40];
        sprintf(line, "%s%s", i == g_sel ? ">" : " ", g_e[i].label);
        put(y, line);
    }
    put(h - lh, "OK=launch  Back=exit");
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
        if (message == VM_MSG_CREATE) scan_all();
        break;
    case VM_MSG_PAINT:
        draw();
        break;
    case VM_MSG_INACTIVE:
        if (layer_hdl[0] != -1) { vm_graphic_delete_layer(layer_hdl[0]); layer_hdl[0] = -1; }
        break;
    case VM_MSG_QUIT:
        if (layer_hdl[0] != -1) { vm_graphic_delete_layer(layer_hdl[0]); layer_hdl[0] = -1; }
        vm_res_deinit();
        break;
    }
}

void handle_keyevt(VMINT event, VMINT keycode) {
    if (event != VM_KEY_EVENT_DOWN && event != VM_KEY_EVENT_REPEAT) return;
    if (keycode == VM_KEY_UP) { if (g_sel > 0) g_sel--; }
    else if (keycode == VM_KEY_DOWN) { if (g_sel + 1 < g_n) g_sel++; }
    else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) { launch(); return; }
    else if (keycode == VM_KEY_BACK || keycode == VM_KEY_RIGHT_SOFTKEY) { vm_exit_app(); return; }
    draw();
}

void handle_penevt(VMINT event, VMINT x, VMINT y) {}

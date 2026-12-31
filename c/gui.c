#define _POSIX_C_SOURCE 200809L
#include "gui.h"
#include "gui_font.h"
#include "e2ee.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>

/* ---------------------------------------------------------------- colors */

/* Classic mIRC 16-colour palette (text) and Win9x-style chrome. */
static const uint32_t k_pal[16] = {
    0xffffff, 0x000000, 0x00007f, 0x009300, 0xff0000, 0x7f0000, 0x9c009c, 0xfc7f00,
    0xffff00, 0x00fc00, 0x009393, 0x00ffff, 0x0000fc, 0xff00ff, 0x7f7f7f, 0xd2d2d2
};
enum { C_WHITE, C_BLACK, C_NAVY, C_GREEN, C_RED, C_MAROON, C_PURPLE, C_ORANGE,
       C_YELLOW, C_LIME, C_TEAL, C_CYAN, C_BLUE, C_PINK, C_GREY, C_LGREY };
#define RGB_FACE   0xc0c0c0u
#define RGB_SHADOW 0x808080u
#define RGB_DARK   0x404040u
#define RGB_LIGHT  0xffffffu
#define RGB_SELBG  0x000080u

/* ---------------------------------------------------------------- types */

#define LOG_LINES 64u
#define LOG_LEN   256u
#define CHAT_MAXC (TC_MSG_MAX + 64u)
#define PROMPT_MAX 512u

typedef struct { int x, y, w, h; } rect;
typedef struct { uint32_t cp; uint32_t rgb; } gcell;
typedef struct { size_t line, start, end, indent; int gap; } vrow;

enum {
    A_SEP = 0, A_SUBMIT, A_PREFILL, A_PEER, A_PEER_PREFILL, A_COPY_INVITE, A_QUIT,
    A_NEXT_TAB, A_PREV_TAB, A_ZOOM_IN, A_ZOOM_OUT, A_KEYS, A_ABOUT
};

typedef struct { const char *label; const char *key; int action; const char *arg; } menu_item;
typedef struct { const char *title; const menu_item *items; size_t n; } menu_def;

static const menu_item k_file_menu[] = {
    { "Show invite", "", A_SUBMIT, "/invite" },
    { "Copy invite", "", A_COPY_INVITE, NULL },
    { NULL, NULL, A_SEP, NULL },
    { "Quit", "Ctrl+Q", A_QUIT, NULL },
};
static const menu_item k_server_menu[] = {
    { "Join channel...", "", A_PREFILL, "/join #" },
    { "Part channel", "", A_SUBMIT, "/part" },
    { "Close tab", "", A_SUBMIT, "/close" },
    { NULL, NULL, A_SEP, NULL },
    { "List channels", "", A_SUBMIT, "/channels" },
    { "List peers", "", A_SUBMIT, "/users" },
};
static const menu_item k_peer_menu[] = {
    { "Show SAS", "", A_PEER, "/sas" },
    { "Verify SAS...", "", A_PEER_PREFILL, "/verify" },
    { NULL, NULL, A_SEP, NULL },
    { "Direct message", "", A_PEER, "/dm" },
    { "Accept DM", "", A_PEER, "/accept" },
    { "Decline DM", "", A_PEER, "/decline" },
};
static const menu_item k_view_menu[] = {
    { "Next tab", "Tab", A_NEXT_TAB, NULL },
    { "Previous tab", "Shift+Tab", A_PREV_TAB, NULL },
    { NULL, NULL, A_SEP, NULL },
    { "Zoom in", "Ctrl+=", A_ZOOM_IN, NULL },
    { "Zoom out", "Ctrl+-", A_ZOOM_OUT, NULL },
    { NULL, NULL, A_SEP, NULL },
    { "Notify: auto", "", A_SUBMIT, "/notify auto" },
    { "Notify: always", "", A_SUBMIT, "/notify always" },
    { "Notify: off", "", A_SUBMIT, "/notify off" },
};
static const menu_item k_help_menu[] = {
    { "Commands", "", A_SUBMIT, "/help" },
    { "Keys & mouse", "", A_KEYS, NULL },
    { "About", "", A_ABOUT, NULL },
};
#define NITEMS(a) (sizeof(a) / sizeof((a)[0]))
static const menu_def k_menus[] = {
    { "File", k_file_menu, NITEMS(k_file_menu) },
    { "Server", k_server_menu, NITEMS(k_server_menu) },
    { "Peer", k_peer_menu, NITEMS(k_peer_menu) },
    { "View", k_view_menu, NITEMS(k_view_menu) },
    { "Help", k_help_menu, NITEMS(k_help_menu) },
};
#define NMENUS NITEMS(k_menus)
#define MENU_PEER_IDX 2

struct tc_gui {
    xcb_connection_t *c;
    xcb_screen_t *scr;
    xcb_window_t win;
    xcb_gcontext_t gc;
    xcb_atom_t a_protocols, a_delete, a_net_name, a_utf8, a_clipboard, a_targets, a_paste, a_text;
    uint32_t rshift, gshift, bshift;
    int swap_bytes;
    size_t max_req_bytes;

    int w, h, scale;
    uint32_t *fb;
    size_t fb_px;
    int dirty;

    xcb_keycode_t min_kc;
    uint8_t per_kc;
    size_t nsyms;
    xcb_keysym_t *syms;

    /* layout (recomputed on every paint) */
    int cw, ch, lh;
    rect r_menu, r_list, r_head, r_chat, r_nicks, r_edit;
    size_t menu_x[NMENUS + 1];

    int menu_open;      /* -1 = none; NMENUS = peer popup */
    int menu_hover;
    int popup_x, popup_y;

    int peer_order[TC_MAX_PEERS];
    size_t peer_n;
    int has_sel_peer;
    uint8_t sel_peer[TC_PEER_ID_LEN];
    xcb_timestamp_t last_click;
    int last_click_peer;

    size_t scroll;      /* rows scrolled up from the bottom */
    size_t view_tab;
    gcell *cells;       /* [TC_TAB_LINES][CHAT_MAXC] */
    vrow *rows;
    size_t nrows, rows_cap, first_row, vis_rows;
    int selecting, has_sel;
    size_t sel_ar, sel_ac, sel_br, sel_bc;

    char *clip;
    size_t clip_len;
    xcb_timestamp_t last_time;
    int paste_retry;

    int err_rd, err_orig;
    char err_part[LOG_LEN];
    size_t err_part_len;
    char log[LOG_LINES][LOG_LEN];
    time_t log_t[LOG_LINES];
    size_t log_head, log_count;

    int prompting, phidden, pdone;
    char plabel[96];
    char pbuf[PROMPT_MAX];
    size_t plen, pcur;
    size_t edit_view;

    int closed, focused, urgent;
    unsigned int seen_alerts, title_unread;
    tc_client_ui *ui;
    int *stop_out, *eof_out;
};

/* ---------------------------------------------------------------- utf-8 */

static size_t utf8_decode(const char *s, size_t n, size_t i, uint32_t *cp) {
    const uint8_t *u = (const uint8_t *)s;
    uint8_t b = u[i];
    size_t len = 1;
    uint32_t v = b;
    if (b >= 0xc2u && b <= 0xdfu) { len = 2; v = b & 0x1fu; }
    else if (b >= 0xe0u && b <= 0xefu) { len = 3; v = b & 0x0fu; }
    else if (b >= 0xf0u && b <= 0xf4u) { len = 4; v = b & 0x07u; }
    else if (b >= 0x80u) { *cp = 0xfffdu; return 1; }
    if (i + len > n) { *cp = 0xfffdu; return 1; }
    for (size_t k = 1; k < len; k++) {
        if ((u[i + k] & 0xc0u) != 0x80u) { *cp = 0xfffdu; return 1; }
        v = (v << 6) | (u[i + k] & 0x3fu);
    }
    *cp = v;
    return len;
}

static size_t utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80u) { out[0] = (char)cp; return 1; }
    if (cp < 0x800u) {
        out[0] = (char)(0xc0u | (cp >> 6)); out[1] = (char)(0x80u | (cp & 0x3fu)); return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xe0u | (cp >> 12)); out[1] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        out[2] = (char)(0x80u | (cp & 0x3fu)); return 3;
    }
    out[0] = (char)(0xf0u | (cp >> 18)); out[1] = (char)(0x80u | ((cp >> 12) & 0x3fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3fu)); out[3] = (char)(0x80u | (cp & 0x3fu));
    return 4;
}

/* ---------------------------------------------------------------- drawing */

static void fill(tc_gui *g, int x, int y, int w, int h, uint32_t rgb) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g->w) w = g->w - x;
    if (y + h > g->h) h = g->h - y;
    if (w <= 0 || h <= 0) return;
    uint32_t px = (((rgb >> 16) & 0xffu) << g->rshift) | (((rgb >> 8) & 0xffu) << g->gshift) |
                  ((rgb & 0xffu) << g->bshift);
    for (int j = 0; j < h; j++) {
        uint32_t *row = g->fb + (size_t)(y + j) * (size_t)g->w + (size_t)x;
        for (int i = 0; i < w; i++) row[i] = px;
    }
}

static const uint8_t *glyph_rows(uint32_t cp) {
    size_t lo = 0, hi = NITEMS(k_font);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2u;
        if (k_font[mid].cp == cp) return k_font[mid].rows;
        if (k_font[mid].cp < cp) lo = mid + 1u; else hi = mid;
    }
    return NULL;
}

/* Draws one character cell at (x, y) (top-left). Unknown code points become U+FFFD. */
static void draw_glyph(tc_gui *g, int x, int y, uint32_t cp, uint32_t rgb) {
    if (cp == ' ') return;
    const uint8_t *rows = glyph_rows(cp);
    if (!rows) rows = glyph_rows(0xfffdu);
    if (!rows) return;
    int s = g->scale;
    for (int r = 0; r < TC_FONT_H; r++) {
        uint8_t bits = rows[r];
        for (int c = 0; c < TC_FONT_W; c++) {
            if (bits & (0x80u >> c)) fill(g, x + c * s, y + r * s, s, s, rgb);
        }
    }
}

/* Draws UTF-8 text clipped to max_cols cells; returns the number of cells drawn. */
static int draw_text(tc_gui *g, int x, int y, const char *s, uint32_t rgb, int max_cols) {
    size_t n = strlen(s), i = 0;
    int col = 0;
    while (i < n && col < max_cols) {
        uint32_t cp;
        i += utf8_decode(s, n, i, &cp);
        draw_glyph(g, x + col * g->cw, y, cp, rgb);
        col++;
    }
    return col;
}

static int text_cols(const char *s) {
    size_t n = strlen(s), i = 0;
    int cols = 0;
    while (i < n) { uint32_t cp; i += utf8_decode(s, n, i, &cp); cols++; }
    return cols;
}

static void bevel(tc_gui *g, rect r, int sunken) {
    uint32_t tl = sunken ? RGB_SHADOW : RGB_LIGHT, br = sunken ? RGB_LIGHT : RGB_DARK;
    fill(g, r.x, r.y, r.w, 1, tl);
    fill(g, r.x, r.y, 1, r.h, tl);
    fill(g, r.x, r.y + r.h - 1, r.w, 1, br);
    fill(g, r.x + r.w - 1, r.y, 1, r.h, br);
    if (sunken) {
        fill(g, r.x + 1, r.y + 1, r.w - 2, 1, RGB_DARK);
        fill(g, r.x + 1, r.y + 1, 1, r.h - 2, RGB_DARK);
    }
}

static int in_rect(rect r, int x, int y) {
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* ---------------------------------------------------------------- status log */

static void log_add(tc_gui *g, const char *line) {
    char clean[LOG_LEN];
    tc_sanitize_text((const uint8_t *)line, strlen(line), clean, sizeof(clean));
    if (!clean[0]) return;
    OPENSSL_cleanse(g->log[g->log_head], LOG_LEN);
    (void)snprintf(g->log[g->log_head], LOG_LEN, "%s", clean);
    g->log_t[g->log_head] = time(NULL);
    g->log_head = (g->log_head + 1u) % LOG_LINES;
    if (g->log_count < LOG_LINES) g->log_count++;
    g->dirty = 1;
}

static void ui_sys(tc_gui *g, const char *msg) {
    if (g->ui && g->ui->active) tc_ui_print_sys(g->ui, msg);
    else log_add(g, msg);
    g->dirty = 1;
}

/* Copies stderr output into the status pane (and through to the original stderr). */
static void drain_stderr(tc_gui *g) {
    if (g->err_rd < 0) return;
    char buf[1024];
    for (;;) {
        ssize_t r = read(g->err_rd, buf, sizeof(buf));
        if (r <= 0) break;
        if (g->err_orig >= 0) { ssize_t w = write(g->err_orig, buf, (size_t)r); (void)w; }
        for (ssize_t i = 0; i < r; i++) {
            if (buf[i] == '\n' || g->err_part_len + 1u >= sizeof(g->err_part)) {
                g->err_part[g->err_part_len] = '\0';
                if (g->err_part_len > 0) ui_sys(g, g->err_part);
                g->err_part_len = 0;
                if (buf[i] == '\n') continue;
            }
            if (buf[i] != '\r') g->err_part[g->err_part_len++] = buf[i];
        }
    }
    OPENSSL_cleanse(buf, sizeof(buf));
}

/* ---------------------------------------------------------------- X helpers */

static xcb_atom_t intern(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

static void set_title(tc_gui *g, unsigned int unread) {
    char t[64];
    /* Privacy: the title never carries nicks, channel names or plaintext. */
    if (unread) (void)snprintf(t, sizeof(t), "(%u) secure-pq-chat", unread);
    else (void)snprintf(t, sizeof(t), "secure-pq-chat");
    uint32_t n = (uint32_t)strlen(t);
    xcb_change_property(g->c, XCB_PROP_MODE_REPLACE, g->win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, n, t);
    if (g->a_net_name && g->a_utf8)
        xcb_change_property(g->c, XCB_PROP_MODE_REPLACE, g->win, g->a_net_name, g->a_utf8, 8, n, t);
}

static void set_urgent(tc_gui *g, int on) {
    if (g->urgent == on) return;
    g->urgent = on;
    uint32_t hints[9] = { 1u | (on ? 256u : 0u), 1u, 0, 0, 0, 0, 0, 0, 0 }; /* InputHint | UrgencyHint */
    xcb_change_property(g->c, XCB_PROP_MODE_REPLACE, g->win, XCB_ATOM_WM_HINTS, XCB_ATOM_WM_HINTS, 32, 9, hints);
}

static void load_keymap(tc_gui *g) {
    const xcb_setup_t *st = xcb_get_setup(g->c);
    xcb_get_keyboard_mapping_reply_t *r = xcb_get_keyboard_mapping_reply(
        g->c, xcb_get_keyboard_mapping(g->c, st->min_keycode, (uint8_t)(st->max_keycode - st->min_keycode + 1)), NULL);
    if (!r) return;
    int n = xcb_get_keyboard_mapping_keysyms_length(r);
    free(g->syms);
    g->syms = NULL;
    g->nsyms = 0;
    if (n > 0) {
        g->syms = malloc((size_t)n * sizeof(xcb_keysym_t));
        if (g->syms) {
            memcpy(g->syms, xcb_get_keyboard_mapping_keysyms(r), (size_t)n * sizeof(xcb_keysym_t));
            g->nsyms = (size_t)n;
        }
    }
    g->min_kc = st->min_keycode;
    g->per_kc = r->keysyms_per_keycode;
    free(r);
}

static xcb_keysym_t keysym_at(const tc_gui *g, xcb_keycode_t kc, size_t col) {
    if (!g->syms || kc < g->min_kc || col >= g->per_kc) return 0;
    size_t idx = (size_t)(kc - g->min_kc) * g->per_kc + col;
    return idx < g->nsyms ? g->syms[idx] : 0;
}

static int is_keypad(xcb_keysym_t s) { return s >= 0xff80u && s <= 0xffbdu; }

static xcb_keysym_t lookup_keysym(const tc_gui *g, xcb_keycode_t kc, uint16_t state) {
    xcb_keysym_t s0 = keysym_at(g, kc, 0), s1 = keysym_at(g, kc, 1);
    if (s1 == 0) {
        s1 = s0;
        if (s0 >= 'a' && s0 <= 'z') s1 = s0 - 0x20u;
        else if (s0 >= 0xe0u && s0 <= 0xfeu && s0 != 0xf7u) s1 = s0 - 0x20u;
    }
    int shift = (state & XCB_MOD_MASK_SHIFT) != 0, lock = (state & XCB_MOD_MASK_LOCK) != 0;
    if ((state & XCB_MOD_MASK_2) && is_keypad(s1)) return shift ? s0 : s1; /* NumLock */
    if (!shift && !lock) return s0;
    if (!shift && lock) {
        if (s0 >= 'a' && s0 <= 'z') return s0 - 0x20u;
        return s0;
    }
    return s1;
}

/* Latin-1 and Unicode keysyms map directly; everything else is not text. */
static uint32_t keysym_to_ucs(xcb_keysym_t s) {
    if ((s >= 0x20u && s <= 0x7eu) || (s >= 0xa0u && s <= 0xffu)) return s;
    if ((s & 0xff000000u) == 0x01000000u) return s & 0x00ffffffu;
    if (s >= 0xffb0u && s <= 0xffb9u) return '0' + (s - 0xffb0u);
    switch (s) {
    case 0xff80u: return ' ';
    case 0xffaau: return '*';
    case 0xffabu: return '+';
    case 0xffadu: return '-';
    case 0xffaeu: return '.';
    case 0xffafu: return '/';
    default: return 0;
    }
}

/* ---------------------------------------------------------------- framebuffer */

static int ensure_fb(tc_gui *g) {
    size_t px = (size_t)g->w * (size_t)g->h;
    if (px == 0) return -1;
    if (px != g->fb_px) {
        if (g->fb) { OPENSSL_cleanse(g->fb, g->fb_px * 4u); free(g->fb); }
        g->fb = malloc(px * 4u);
        g->fb_px = g->fb ? px : 0;
    }
    return g->fb ? 0 : -1;
}

static void blit(tc_gui *g) {
    size_t stride = (size_t)g->w * 4u;
    if (g->swap_bytes) {
        for (size_t i = 0; i < g->fb_px; i++) {
            uint32_t v = g->fb[i];
            g->fb[i] = (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
        }
    }
    size_t rows_per = (g->max_req_bytes > 64u + stride) ? (g->max_req_bytes - 64u) / stride : 1u;
    for (size_t y = 0; y < (size_t)g->h; y += rows_per) {
        size_t n = (size_t)g->h - y;
        if (n > rows_per) n = rows_per;
        xcb_put_image(g->c, XCB_IMAGE_FORMAT_Z_PIXMAP, g->win, g->gc, (uint16_t)g->w, (uint16_t)n,
                      0, (int16_t)y, 0, g->scr->root_depth, (uint32_t)(n * stride),
                      (const uint8_t *)(g->fb + y * (size_t)g->w));
    }
    xcb_flush(g->c);
}

/* ---------------------------------------------------------------- peers */

static tc_room_peer *peer_by_id(tc_client_ui *ui, const uint8_t id[TC_PEER_ID_LEN]) {
    for (size_t i = 0; i < TC_MAX_PEERS; i++)
        if (ui->peers[i].used && memcmp(ui->peers[i].id, id, TC_PEER_ID_LEN) == 0) return &ui->peers[i];
    return NULL;
}

static int peer_rank(const tc_room_peer *p) {
    if (p->pair.id_verified) return 0;
    if (p->pair.room_verified) return 1;
    if (p->pair.state == TC_PAIR_ST_READY) return 2;
    return 3;
}

static const char *peer_label(const tc_room_peer *p) {
    return p->display_nick[0] ? p->display_nick : p->short_id;
}

static int peer_in_chan(const tc_room_peer *p, const uint8_t cid[TC_CHAN_ID_LEN]) {
    for (size_t i = 0; i < p->chan_count && i < TC_MAX_TABS; i++)
        if (memcmp(p->channels[i], cid, TC_CHAN_ID_LEN) == 0) return 1;
    return 0;
}

static void sort_peers(tc_gui *g, tc_client_ui *ui) {
    g->peer_n = 0;
    for (size_t i = 0; i < TC_MAX_PEERS; i++) if (ui->peers[i].used) g->peer_order[g->peer_n++] = (int)i;
    for (size_t i = 1; i < g->peer_n; i++) {
        int v = g->peer_order[i];
        size_t j = i;
        while (j > 0) {
            const tc_room_peer *a = &ui->peers[g->peer_order[j - 1u]], *b = &ui->peers[v];
            int ra = peer_rank(a), rb = peer_rank(b);
            if (ra < rb || (ra == rb && strcasecmp(peer_label(a), peer_label(b)) <= 0)) break;
            g->peer_order[j] = g->peer_order[j - 1u];
            j--;
        }
        g->peer_order[j] = v;
    }
}

static tc_room_peer *selected_peer(tc_gui *g) {
    if (!g->has_sel_peer || !g->ui || !g->ui->active) return NULL;
    tc_room_peer *p = peer_by_id(g->ui, g->sel_peer);
    if (!p) g->has_sel_peer = 0;
    return p;
}

/* ---------------------------------------------------------------- chat rows */

static uint32_t nick_rgb(const char *nick) {
    static const int pal[9] = { C_NAVY, C_GREEN, C_RED, C_MAROON, C_PURPLE, C_ORANGE, C_TEAL, C_BLUE, C_PINK };
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)nick; *p; p++) {
        unsigned char c = *p;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        h ^= c;
        h *= 16777619u;
    }
    return k_pal[pal[h % 9u]];
}

static size_t put_cells(gcell *out, size_t pos, size_t cap, const char *s, uint32_t rgb) {
    size_t n = strlen(s), i = 0;
    while (i < n && pos < cap) {
        uint32_t cp;
        i += utf8_decode(s, n, i, &cp);
        out[pos].cp = cp; out[pos].rgb = rgb;
        pos++;
    }
    return pos;
}

static int sys_is_alert(const char *t) {
    return strncmp(t, "blocked", 7) == 0 || strstr(t, "FAILED") || strstr(t, "failed") ||
           strstr(t, "disconnected") || strncmp(t, "unknown", 7) == 0 || strncmp(t, "invalid", 7) == 0;
}

/* Formats one logical line as coloured cells; returns cell count, sets the wrap indent. */
static size_t line_cells(const tc_tui_line *ln, gcell *out, size_t *indent, int *nowrap) {
    size_t pos = 0;
    *indent = 0;
    *nowrap = 0;
    if (strcmp(ln->nick, "*!") == 0) {
        *nowrap = 1;
        return put_cells(out, 0, CHAT_MAXC, ln->text, k_pal[ln->stamp == 0 || ln->stamp == 5 ? C_NAVY : C_BLUE]);
    }
    time_t tt = (ln->stamp > 0) ? (time_t)ln->stamp : time(NULL);
    struct tm tmv;
    if (!localtime_r(&tt, &tmv)) memset(&tmv, 0, sizeof(tmv));
    char ts[16];
    (void)snprintf(ts, sizeof(ts), "[%02d:%02d] ", tmv.tm_hour, tmv.tm_min);
    pos = put_cells(out, pos, CHAT_MAXC, ts, k_pal[C_GREY]);
    *indent = pos;
    if (strcmp(ln->nick, "*") == 0) {
        uint32_t c = k_pal[sys_is_alert(ln->text) ? C_RED : C_GREEN];
        pos = put_cells(out, pos, CHAT_MAXC, "* ", c);
        return put_cells(out, pos, CHAT_MAXC, ln->text, c);
    }
    pos = put_cells(out, pos, CHAT_MAXC, "<", k_pal[C_BLACK]);
    pos = put_cells(out, pos, CHAT_MAXC, ln->nick, nick_rgb(ln->nick));
    pos = put_cells(out, pos, CHAT_MAXC, "> ", k_pal[C_BLACK]);
    return put_cells(out, pos, CHAT_MAXC, ln->text, k_pal[C_BLACK]);
}

static void add_row(tc_gui *g, size_t line, size_t start, size_t end, size_t indent, int gap) {
    if (g->nrows == g->rows_cap) {
        size_t nc = g->rows_cap ? g->rows_cap * 2u : 512u;
        vrow *nr = realloc(g->rows, nc * sizeof(*nr));
        if (!nr) return;
        g->rows = nr;
        g->rows_cap = nc;
    }
    vrow *r = &g->rows[g->nrows++];
    r->line = line; r->start = start; r->end = end; r->indent = indent; r->gap = gap;
}

/* Word-wraps one formatted line into visual rows of at most cols cells. */
static void wrap_line(tc_gui *g, size_t li, size_t n, size_t indent, int nowrap, size_t cols) {
    const gcell *cells = g->cells + li * CHAT_MAXC;
    if (indent * 2u >= cols) indent = 0;
    if (nowrap || n <= cols) { add_row(g, li, 0, n < cols ? n : cols, 0, 0); return; }
    size_t pos = 0;
    int firstrow = 1;
    while (pos < n) {
        size_t width = firstrow ? cols : cols - indent;
        size_t ind = firstrow ? 0 : indent;
        if (n - pos <= width) { add_row(g, li, pos, n, ind, 0); break; }
        size_t brk = pos + width;
        if (cells[brk].cp == ' ') { add_row(g, li, pos, brk, ind, 1); pos = brk + 1u; }
        else {
            size_t k = brk - 1u, floor_k = pos + (firstrow ? indent : 0u);
            while (k > floor_k && cells[k].cp != ' ') k--;
            if (k > floor_k) { add_row(g, li, pos, k, ind, 1); pos = k + 1u; }
            else { add_row(g, li, pos, brk, ind, 0); pos = brk; }
        }
        firstrow = 0;
    }
}

/* Lays out the current tab (or, before the room UI exists, the status log). */
static void build_rows(tc_gui *g, const tc_client_ui *ui, size_t cols) {
    g->nrows = 0;
    if (cols < 4u) cols = 4u;
    const tc_tui_tab *tab = ui ? &ui->tabs[ui->cur_tab] : NULL;
    size_t count = tab ? tab->count : g->log_count;
    size_t first = tab ? (tab->head + TC_TAB_LINES - tab->count) % TC_TAB_LINES
                       : (g->log_head + LOG_LINES - g->log_count) % LOG_LINES;
    for (size_t li = 0; li < count && li < TC_TAB_LINES; li++) {
        tc_tui_line tmp;
        const tc_tui_line *ln = &tmp;
        if (tab) {
            ln = &tab->lines[(first + li) % TC_TAB_LINES];
        } else {
            size_t idx = (first + li) % LOG_LINES;
            memset(&tmp, 0, sizeof(tmp));
            tmp.stamp = (int64_t)g->log_t[idx];
            (void)snprintf(tmp.nick, sizeof(tmp.nick), "*");
            (void)snprintf(tmp.text, sizeof(tmp.text), "%s", g->log[idx]);
        }
        size_t indent;
        int nowrap;
        size_t n = line_cells(ln, g->cells + li * CHAT_MAXC, &indent, &nowrap);
        if (!tab) OPENSSL_cleanse(&tmp, sizeof(tmp));
        wrap_line(g, li, n, indent, nowrap, cols);
    }
}

static int sel_cmp(size_t r1, size_t c1, size_t r2, size_t c2) {
    if (r1 != r2) return r1 < r2 ? -1 : 1;
    if (c1 != c2) return c1 < c2 ? -1 : 1;
    return 0;
}

static void sel_bounds(const tc_gui *g, size_t *ar, size_t *ac, size_t *br, size_t *bc) {
    if (sel_cmp(g->sel_ar, g->sel_ac, g->sel_br, g->sel_bc) <= 0) {
        *ar = g->sel_ar; *ac = g->sel_ac; *br = g->sel_br; *bc = g->sel_bc;
    } else {
        *ar = g->sel_br; *ac = g->sel_bc; *br = g->sel_ar; *bc = g->sel_ac;
    }
}

/* ---------------------------------------------------------------- painting */

static void layout(tc_gui *g) {
    int s = g->scale;
    g->cw = TC_FONT_W * s;
    g->ch = TC_FONT_H * s;
    g->lh = g->ch + 2 * s;
    int mh = g->lh + 4 * s, eh = g->lh + 8 * s, hh = g->lh + 4 * s;
    g->r_menu = (rect){ 0, 0, g->w, mh };
    g->r_edit = (rect){ 2 * s, g->h - eh, g->w - 4 * s, eh - 2 * s };
    int top = mh + 2 * s, bottom = g->r_edit.y - 2 * s;
    int lw = 16 * g->cw + 8 * s, nw = 20 * g->cw + 8 * s;
    if (g->w < lw + nw + 30 * g->cw) nw = 0;
    if (g->w < lw + 30 * g->cw) lw = 0;
    g->r_list = (rect){ 2 * s, top, lw ? lw - 2 * s : 0, bottom - top };
    g->r_nicks = (rect){ g->w - nw, top, nw ? nw - 2 * s : 0, bottom - top };
    int cx = lw ? lw + 2 * s : 2 * s;
    int cr = nw ? g->w - nw - 2 * s : g->w - 2 * s;
    g->r_head = (rect){ cx, top, cr - cx, hh };
    g->r_chat = (rect){ cx, top + hh + 2 * s, cr - cx, bottom - top - hh - 2 * s };
}

static void paint_menubar(tc_gui *g, tc_client_ui *ui) {
    int s = g->scale;
    fill(g, 0, 0, g->w, g->r_menu.h, RGB_FACE);
    fill(g, 0, g->r_menu.h - 1, g->w, 1, RGB_SHADOW);
    int x = 4 * s, ty = 2 * s + s;
    for (size_t i = 0; i < NMENUS; i++) {
        int tw = (text_cols(k_menus[i].title) + 2) * g->cw;
        g->menu_x[i] = (size_t)x;
        if (g->menu_open == (int)i) fill(g, x, 2 * s, tw, g->r_menu.h - 4 * s, RGB_SELBG);
        draw_text(g, x + g->cw, ty, k_menus[i].title,
                  g->menu_open == (int)i ? RGB_LIGHT : 0, 32);
        x += tw;
    }
    g->menu_x[NMENUS] = (size_t)x;
    const char *mode;
    uint32_t mc;
    if (!ui || !ui->active) { mode = g->prompting ? "SETUP" : "CONNECTING"; mc = k_pal[C_GREY]; }
    else if (ui->disconnected) { mode = "OFFLINE"; mc = k_pal[C_RED]; }
    else if (ui->is_tcp) { mode = "TCP"; mc = k_pal[C_GREEN]; }
    else if (ui->is_p2p) { mode = "P2P"; mc = k_pal[C_GREEN]; }
    else { mode = "DERP"; mc = k_pal[C_MAROON]; }
    char right[96];
    (void)snprintf(right, sizeof(right), "%s%s", ui && ui->active ? ui->nick : "", ui && ui->active ? "  " : "");
    int rc = text_cols(right) + text_cols(mode) + 10;
    int rx = g->w - rc * g->cw - 4 * s;
    if (rx > x + g->cw) {
        int col = draw_text(g, rx, ty, right, 0, 64);
        col += draw_text(g, rx + col * g->cw, ty, mode, mc, 16);
        draw_text(g, rx + (col + 1) * g->cw, ty, "E2EE-PQ", k_pal[C_NAVY], 16);
    }
}

static void paint_list(tc_gui *g, tc_client_ui *ui) {
    rect r = g->r_list;
    if (r.w <= 0) return;
    int s = g->scale;
    fill(g, r.x, r.y, r.w, r.h, RGB_LIGHT);
    bevel(g, r, 1);
    int x = r.x + 3 * s, y = r.y + 3 * s, cols = (r.w - 6 * s) / g->cw;
    if (!ui || !ui->active) {
        fill(g, r.x + 2 * s, y, r.w - 4 * s, g->lh, RGB_SELBG);
        draw_text(g, x + g->cw, y + s, "Status", RGB_LIGHT, cols - 1);
        return;
    }
    for (size_t i = 0; i < TC_MAX_TABS; i++) {
        const tc_tui_tab *tab = &ui->tabs[i];
        if (!tab->used) continue;
        if (y + g->lh > r.y + r.h - 2 * s) break;
        char label[TC_CHAN_NAME_MAX + 24u];
        const char *tag = "";
        if (tab->is_dm) {
            const tc_room_peer *p = peer_by_id(ui, tab->peer_id);
            if (!p) tag = " (off)";
            else if (p->dm_state == TC_DM_ACTIVE) tag = " [PQ]";
            else if (p->dm_state == TC_DM_INCOMING) tag = " ?";
            else if (p->dm_state == TC_DM_OUTGOING) tag = " ...";
        }
        (void)snprintf(label, sizeof(label), "%s%s%s", tab->is_dm ? "@" : "", tab->name, tag);
        uint32_t fg = tab->unread ? k_pal[C_RED] : (tab->is_dm ? k_pal[C_PURPLE] : 0);
        if (i == ui->cur_tab) {
            fill(g, r.x + 2 * s, y, r.w - 4 * s, g->lh, RGB_SELBG);
            fg = RGB_LIGHT;
        }
        draw_text(g, x + g->cw, y + s, label, fg, cols - 1);
        y += g->lh;
    }
}

static void paint_nicks(tc_gui *g, tc_client_ui *ui) {
    rect r = g->r_nicks;
    g->peer_n = 0;
    if (r.w <= 0) return;
    int s = g->scale;
    fill(g, r.x, r.y, r.w, r.h, RGB_LIGHT);
    bevel(g, r, 1);
    if (!ui || !ui->active) return;
    int x = r.x + 3 * s, y = r.y + 3 * s, cols = (r.w - 6 * s) / g->cw;
    const tc_tui_tab *tab = &ui->tabs[ui->cur_tab];
    sort_peers(g, ui);
    draw_text(g, x + 2 * g->cw, y + s, ui->nick, 0, cols - 2);
    y += g->lh;
    for (size_t k = 0; k < g->peer_n; k++) {
        if (y + g->lh > r.y + r.h - 4 * g->lh) break;
        const tc_room_peer *p = &ui->peers[g->peer_order[k]];
        int rank = peer_rank(p);
        static const char marks[4] = { '+', '%', '?', '.' };
        static const int mcol[4] = { C_GREEN, C_BLUE, C_RED, C_GREY };
        int here = tab->is_dm ? memcmp(tab->peer_id, p->id, TC_PEER_ID_LEN) == 0 : peer_in_chan(p, tab->chan_id);
        if (!tab->is_dm && ui->cur_tab == 0 && rank >= 2) here = 1; /* unverified peers never announce channels */
        int sel = g->has_sel_peer && memcmp(g->sel_peer, p->id, TC_PEER_ID_LEN) == 0;
        if (sel) fill(g, r.x + 2 * s, y, r.w - 4 * s, g->lh, RGB_SELBG);
        char mk[2] = { marks[rank], 0 };
        draw_text(g, x, y + s, mk, sel ? RGB_LIGHT : k_pal[mcol[rank]], 1);
        char label[64];
        const char *dm = "";
        if (p->dm_state == TC_DM_ACTIVE) dm = " [PQ]";
        else if (p->dm_state == TC_DM_INCOMING) dm = " [DM?]";
        else if (p->dm_state == TC_DM_OUTGOING) dm = " [DM..]";
        if (rank >= 2) (void)snprintf(label, sizeof(label), "%s%s", p->short_id, dm);
        else (void)snprintf(label, sizeof(label), "%s%s", peer_label(p), dm);
        uint32_t fg = sel ? RGB_LIGHT : (here ? 0 : k_pal[C_GREY]);
        draw_text(g, x + 2 * g->cw, y + s, label, fg, cols - 2);
        y += g->lh;
    }
    /* Legend for the trust markers. */
    int ly = r.y + r.h - 3 * g->lh - 3 * s;
    if (ly > y) {
        draw_text(g, x, ly + s, "+ verified", k_pal[C_GREEN], cols);
        draw_text(g, x, ly + g->lh + s, "% server member", k_pal[C_BLUE], cols);
        draw_text(g, x, ly + 2 * g->lh + s, "? unverified", k_pal[C_RED], cols);
    }
}

static void paint_header(tc_gui *g, tc_client_ui *ui) {
    rect r = g->r_head;
    int s = g->scale;
    fill(g, r.x, r.y, r.w, r.h, RGB_SELBG);
    char txt[TC_CHAN_NAME_MAX + 128u];
    if (!ui || !ui->active) {
        (void)snprintf(txt, sizeof(txt), "Status");
    } else {
        const tc_tui_tab *tab = &ui->tabs[ui->cur_tab];
        if (tab->is_dm) {
            const tc_room_peer *p = peer_by_id(ui, tab->peer_id);
            char sas[20] = "";
            if (p) tc_format_sas(p->pair.sas, sas);
            if (!p) (void)snprintf(txt, sizeof(txt), "@%s: peer offline (/close)", tab->name);
            else if (p->dm_state == TC_DM_ACTIVE) (void)snprintf(txt, sizeof(txt), "@%s: PQ E2EE DM | SAS %s", tab->name, sas);
            else if (p->dm_state == TC_DM_INCOMING) (void)snprintf(txt, sizeof(txt), "@%s wants to DM: /accept or /decline", tab->name);
            else if (p->dm_state == TC_DM_OUTGOING) (void)snprintf(txt, sizeof(txt), "@%s: waiting for consent...", tab->name);
            else (void)snprintf(txt, sizeof(txt), "@%s: DM closed", tab->name);
        } else {
            size_t n = 1;
            for (size_t i = 0; i < TC_MAX_PEERS; i++)
                if (ui->peers[i].used && peer_in_chan(&ui->peers[i], tab->chan_id)) n++;
            (void)snprintf(txt, sizeof(txt), "%s [%zu here] %s", tab->name, n,
                           ui->has_room_key ? "E2EE sender keys, server-key mode" : "E2EE sender keys, manual /verify mode");
        }
    }
    draw_text(g, r.x + 3 * s, r.y + 3 * s, txt, RGB_LIGHT, (r.w - 6 * s) / g->cw);
}

static void paint_chat(tc_gui *g, tc_client_ui *ui) {
    rect r = g->r_chat;
    int s = g->scale;
    fill(g, r.x, r.y, r.w, r.h, RGB_LIGHT);
    bevel(g, r, 1);
    int ix = r.x + 4 * s, iy = r.y + 3 * s;
    size_t cols = (size_t)((r.w - 8 * s) / g->cw);
    size_t vis = (size_t)((r.h - 6 * s) / g->lh);
    if (ui && g->view_tab != ui->cur_tab) { g->view_tab = ui->cur_tab; g->scroll = 0; g->has_sel = 0; g->selecting = 0; }
    build_rows(g, ui, cols);
    g->vis_rows = vis;
    size_t maxs = g->nrows > vis ? g->nrows - vis : 0;
    if (g->scroll > maxs) g->scroll = maxs;
    g->first_row = g->nrows > vis ? g->nrows - vis - g->scroll : 0;
    size_t ar = 0, ac = 0, br = 0, bc = 0;
    if (g->has_sel) sel_bounds(g, &ar, &ac, &br, &bc);
    for (size_t i = g->first_row; i < g->nrows && i < g->first_row + vis; i++) {
        const vrow *row = &g->rows[i];
        const gcell *cells = g->cells + row->line * CHAT_MAXC;
        int y = iy + (int)(i - g->first_row) * g->lh;
        int x = ix + (int)row->indent * g->cw;
        for (size_t k = row->start; k < row->end; k++, x += g->cw) {
            uint32_t fg = cells[k].rgb;
            if (g->has_sel && sel_cmp(i, k, ar, ac) >= 0 && sel_cmp(i, k, br, bc) < 0) {
                fill(g, x, y, g->cw, g->lh, RGB_SELBG);
                fg = RGB_LIGHT;
            }
            draw_glyph(g, x, y + s, cells[k].cp, fg);
        }
    }
    if (g->scroll > 0) {
        char more[48];
        (void)snprintf(more, sizeof(more), " -- scrolled up %zu (PgDn) -- ", g->scroll);
        int w = text_cols(more) * g->cw;
        int x = r.x + r.w - w - 4 * s, y = r.y + r.h - g->lh - 3 * s;
        fill(g, x, y, w, g->lh, k_pal[C_YELLOW]);
        draw_text(g, x, y + s, more, 0, 48);
    }
}

static void paint_edit(tc_gui *g, tc_client_ui *ui) {
    rect r = g->r_edit;
    int s = g->scale;
    fill(g, 0, r.y - 2 * s, g->w, g->h - r.y + 2 * s, RGB_FACE);
    fill(g, r.x, r.y, r.w, r.h, RGB_LIGHT);
    bevel(g, r, 1);
    int x = r.x + 4 * s, y = r.y + (r.h - g->ch) / 2;
    int cols = (r.w - 8 * s) / g->cw;
    const char *buf = "";
    size_t len = 0, cur = 0;
    int hidden = 0;
    size_t mask_from = (size_t)-1;
    if (g->prompting) {
        int lc = draw_text(g, x, y, g->plabel, k_pal[C_NAVY], cols);
        x += (lc + 1) * g->cw;
        cols -= lc + 1;
        buf = g->pbuf; len = g->plen; cur = g->pcur; hidden = g->phidden;
    } else if (ui && ui->active) {
        buf = ui->input; len = ui->inlen; cur = ui->cursor;
        mask_from = tc_join_password_start(buf, len); /* "/join #chan <password>": mask the password */
    } else {
        draw_text(g, x, y, "connecting...", k_pal[C_GREY], cols);
        return;
    }
    if (cols < 2) return;
    if (cur > len) cur = len;
    /* Cell index of the cursor, then keep it inside the visible window. */
    size_t cur_cell = 0, total = 0;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        if (i == cur) cur_cell = total;
        i += utf8_decode(buf, len, i, &cp);
        total++;
    }
    if (cur >= len) cur_cell = total;
    if (g->edit_view > cur_cell) g->edit_view = cur_cell;
    if (cur_cell >= g->edit_view + (size_t)cols) g->edit_view = cur_cell - (size_t)cols + 1u;
    size_t cell = 0;
    int col = 0;
    for (size_t i = 0; i < len && col < cols;) {
        uint32_t cp;
        int masked = hidden || i >= mask_from;
        i += utf8_decode(buf, len, i, &cp);
        if (cell++ < g->edit_view) continue;
        draw_glyph(g, x + col * g->cw, y, masked ? '*' : cp, 0);
        col++;
    }
    int cx = x + (int)(cur_cell - g->edit_view) * g->cw;
    fill(g, cx, y - s, 2 * s > 1 ? s + 1 : 1, g->ch + 2 * s, 0);
}

static const menu_def *open_menu_def(const tc_gui *g) {
    if (g->menu_open == (int)NMENUS) return &k_menus[MENU_PEER_IDX];
    if (g->menu_open >= 0 && g->menu_open < (int)NMENUS) return &k_menus[g->menu_open];
    return NULL;
}

static int item_enabled(const tc_gui *g, const menu_item *it) {
    int live = g->ui && g->ui->active && !g->prompting;
    switch (it->action) {
    case A_QUIT: case A_ZOOM_IN: case A_ZOOM_OUT: case A_KEYS: case A_ABOUT: return 1;
    case A_COPY_INVITE: return live && (g->ui->share_invite[0] || g->ui->bare_invite[0]);
    default: return live;
    }
}

static rect menu_rect(const tc_gui *g, const menu_def *m) {
    int wcols = 0;
    for (size_t i = 0; i < m->n; i++) {
        if (m->items[i].action == A_SEP) continue;
        int c = text_cols(m->items[i].label) + text_cols(m->items[i].key) + 6;
        if (c > wcols) wcols = c;
    }
    int s = g->scale, h = 4 * s;
    for (size_t i = 0; i < m->n; i++) h += m->items[i].action == A_SEP ? 6 * s : g->lh + 2 * s;
    rect r;
    if (g->menu_open == (int)NMENUS) { r.x = g->popup_x; r.y = g->popup_y; }
    else { r.x = (int)g->menu_x[g->menu_open]; r.y = g->r_menu.h - s; }
    r.w = wcols * g->cw + 4 * s;
    r.h = h;
    if (r.x + r.w > g->w) r.x = g->w - r.w;
    if (r.y + r.h > g->h) r.y = g->h - r.h;
    if (r.x < 0) r.x = 0;
    if (r.y < 0) r.y = 0;
    return r;
}

static int menu_item_at(const tc_gui *g, int x, int y) {
    const menu_def *m = open_menu_def(g);
    if (!m) return -1;
    rect r = menu_rect(g, m);
    if (!in_rect(r, x, y)) return -1;
    int s = g->scale, yy = r.y + 2 * s;
    for (size_t i = 0; i < m->n; i++) {
        int h = m->items[i].action == A_SEP ? 6 * s : g->lh + 2 * s;
        if (y >= yy && y < yy + h) return m->items[i].action == A_SEP ? -1 : (int)i;
        yy += h;
    }
    return -1;
}

static void paint_menu(tc_gui *g) {
    const menu_def *m = open_menu_def(g);
    if (!m) return;
    rect r = menu_rect(g, m);
    int s = g->scale;
    fill(g, r.x, r.y, r.w, r.h, RGB_FACE);
    bevel(g, r, 0);
    int y = r.y + 2 * s;
    int notify = g->ui ? g->ui->notify_mode : -1;
    for (size_t i = 0; i < m->n; i++) {
        const menu_item *it = &m->items[i];
        if (it->action == A_SEP) {
            fill(g, r.x + 3 * s, y + 2 * s, r.w - 6 * s, 1, RGB_SHADOW);
            fill(g, r.x + 3 * s, y + 3 * s, r.w - 6 * s, 1, RGB_LIGHT);
            y += 6 * s;
            continue;
        }
        int en = item_enabled(g, it);
        uint32_t fg = en ? 0 : RGB_SHADOW;
        if ((int)i == g->menu_hover && en) {
            fill(g, r.x + 2 * s, y, r.w - 4 * s, g->lh + 2 * s, RGB_SELBG);
            fg = RGB_LIGHT;
        }
        int checked = it->arg && notify >= 0 &&
                      ((notify == TC_NOTIFY_AUTO && strcmp(it->arg, "/notify auto") == 0) ||
                       (notify == TC_NOTIFY_ALWAYS && strcmp(it->arg, "/notify always") == 0) ||
                       (notify == TC_NOTIFY_OFF && strcmp(it->arg, "/notify off") == 0));
        if (checked) draw_glyph(g, r.x + 2 * s + g->cw / 2, y + 2 * s, 0x25cfu, fg);
        draw_text(g, r.x + 2 * s + 2 * g->cw, y + 2 * s, it->label, fg, 40);
        int kc = text_cols(it->key);
        draw_text(g, r.x + r.w - (kc + 1) * g->cw - 2 * s, y + 2 * s, it->key, fg, 20);
        y += g->lh + 2 * s;
    }
}

static void paint(tc_gui *g) {
    tc_client_ui *ui = (g->ui && g->ui->active) ? g->ui : NULL;
    if (ensure_fb(g) != 0) return;
    layout(g);
    fill(g, 0, 0, g->w, g->h, RGB_FACE);
    paint_menubar(g, ui);
    paint_list(g, ui);
    paint_header(g, ui);
    paint_chat(g, ui);
    paint_nicks(g, ui);
    paint_edit(g, ui);
    paint_menu(g);
    blit(g);
    g->dirty = 0;
    if (ui) ui->gui_dirty = 0;
}

/* ---------------------------------------------------------------- clipboard */

static void own_selection(tc_gui *g, const char *text, size_t len) {
    if (g->clip) { OPENSSL_cleanse(g->clip, g->clip_len); free(g->clip); }
    g->clip = malloc(len + 1u);
    g->clip_len = 0;
    if (!g->clip) return;
    memcpy(g->clip, text, len);
    g->clip[len] = '\0';
    g->clip_len = len;
    xcb_set_selection_owner(g->c, g->win, XCB_ATOM_PRIMARY, g->last_time);
    if (g->a_clipboard) xcb_set_selection_owner(g->c, g->win, g->a_clipboard, g->last_time);
}

static void copy_selection(tc_gui *g) {
    if (!g->has_sel || !g->rows) return;
    size_t ar, ac, br, bc;
    sel_bounds(g, &ar, &ac, &br, &bc);
    size_t cap = 4096u, len = 0;
    char *out = malloc(cap);
    if (!out) return;
    for (size_t i = ar; i <= br && i < g->nrows; i++) {
        const vrow *row = &g->rows[i];
        const gcell *cells = g->cells + row->line * CHAT_MAXC;
        size_t from = (i == ar && ac > row->start) ? ac : row->start;
        size_t to = (i == br && bc < row->end) ? bc : row->end;
        for (size_t k = from; k < to; k++) {
            if (len + 8u >= cap) {
                char *n2 = realloc(out, cap * 2u);
                if (!n2) break;
                out = n2;
                cap *= 2u;
            }
            len += utf8_encode(cells[k].cp, out + len);
        }
        if (i < br && i + 1u < g->nrows && len + 2u < cap) {
            if (g->rows[i + 1u].line != row->line) out[len++] = '\n';
            else if (row->gap) out[len++] = ' ';
        }
    }
    if (len > 0) own_selection(g, out, len);
    OPENSSL_cleanse(out, cap);
    free(out);
}

static void handle_selection_request(tc_gui *g, xcb_selection_request_event_t *e) {
    xcb_selection_notify_event_t n;
    memset(&n, 0, sizeof(n));
    n.response_type = XCB_SELECTION_NOTIFY;
    n.time = e->time;
    n.requestor = e->requestor;
    n.selection = e->selection;
    n.target = e->target;
    n.property = XCB_ATOM_NONE;
    xcb_atom_t prop = e->property ? e->property : e->target;
    if (g->clip && e->target == g->a_targets) {
        xcb_atom_t t[4] = { g->a_targets, g->a_utf8, XCB_ATOM_STRING, g->a_text };
        xcb_change_property(g->c, XCB_PROP_MODE_REPLACE, e->requestor, prop, XCB_ATOM_ATOM, 32, 4, t);
        n.property = prop;
    } else if (g->clip && (e->target == g->a_utf8 || e->target == XCB_ATOM_STRING || e->target == g->a_text)) {
        xcb_change_property(g->c, XCB_PROP_MODE_REPLACE, e->requestor, prop,
                            e->target == XCB_ATOM_STRING ? XCB_ATOM_STRING : g->a_utf8, 8,
                            (uint32_t)g->clip_len, g->clip);
        n.property = prop;
    }
    xcb_send_event(g->c, 0, e->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&n);
    xcb_flush(g->c);
}

static void request_paste(tc_gui *g, xcb_atom_t which) {
    g->paste_retry = 1;
    xcb_convert_selection(g->c, g->win, which, g->a_utf8, g->a_paste, g->last_time);
    xcb_flush(g->c);
}

static void prompt_insert(tc_gui *g, const char *s, size_t n);
static void feed_ui(tc_gui *g, const char *bytes, size_t n);

static void handle_paste(tc_gui *g, xcb_selection_notify_event_t *e) {
    if (e->property == XCB_ATOM_NONE) {
        if (g->paste_retry) {
            g->paste_retry = 0;
            xcb_convert_selection(g->c, g->win, e->selection, XCB_ATOM_STRING, g->a_paste, g->last_time);
            xcb_flush(g->c);
        }
        return;
    }
    xcb_get_property_reply_t *r = xcb_get_property_reply(
        g->c, xcb_get_property(g->c, 1, g->win, e->property, XCB_GET_PROPERTY_TYPE_ANY, 0, 65536u), NULL);
    if (!r) return;
    int len = xcb_get_property_value_length(r);
    const uint8_t *v = xcb_get_property_value(r);
    if (len > 0 && r->format == 8) {
        /* Pasted text becomes one line: controls are dropped, newlines/tabs become spaces. */
        size_t cap = (size_t)len * 2u + 1u, o = 0;
        char *clean = malloc(cap);
        if (clean) {
            int latin1 = (r->type == XCB_ATOM_STRING);
            for (int i = 0; i < len && o + 4u < cap; i++) {
                uint8_t b = v[i];
                if (b == '\n' || b == '\r' || b == '\t') clean[o++] = ' ';
                else if (b < 0x20u || b == 0x7fu) continue;
                else if (latin1 && b >= 0x80u) { if (b >= 0xa0u) o += utf8_encode(b, clean + o); }
                else clean[o++] = (char)b;
            }
            if (g->prompting) prompt_insert(g, clean, o);
            else feed_ui(g, clean, o);
            OPENSSL_cleanse(clean, cap);
            free(clean);
        }
    }
    OPENSSL_cleanse(r, sizeof(*r) + (size_t)(len > 0 ? len : 0));
    free(r);
    g->dirty = 1;
}

/* ---------------------------------------------------------------- input */

static void feed_ui(tc_gui *g, const char *bytes, size_t n) {
    tc_client_ui *ui = g->ui;
    if (!ui || !ui->active || n == 0) return;
    int stop = 0, eof = 0;
    tc_ui_feed_tty(ui, (const uint8_t *)bytes, n, &stop, &eof);
    if (stop && g->stop_out) *g->stop_out = 1;
    if (eof && g->eof_out) *g->eof_out = 1;
    g->scroll = 0;
    g->dirty = 1;
}

static void set_ui_input(tc_gui *g, const char *s) {
    tc_client_ui *ui = g->ui;
    if (!ui || !ui->active) return;
    OPENSSL_cleanse(ui->input, sizeof(ui->input));
    size_t n = strlen(s);
    if (n > TC_MSG_MAX) n = TC_MSG_MAX;
    memcpy(ui->input, s, n);
    ui->input[n] = '\0';
    ui->inlen = n;
    ui->cursor = n;
    ui->hist_pos = -1;
    g->dirty = 1;
}

static void submit(tc_gui *g, const char *line) {
    if (!g->ui || !g->ui->active) return;
    tc_ui_submit_line(g->ui, line, strlen(line));
    g->scroll = 0;
    g->dirty = 1;
}

static void prompt_insert(tc_gui *g, const char *s, size_t n) {
    size_t room = PROMPT_MAX - 1u;
    if (g->plen + n > room) n = room - g->plen;
    if (n == 0) return;
    memmove(g->pbuf + g->pcur + n, g->pbuf + g->pcur, g->plen - g->pcur);
    memcpy(g->pbuf + g->pcur, s, n);
    g->plen += n;
    g->pcur += n;
    g->pbuf[g->plen] = '\0';
    g->dirty = 1;
}

static size_t prev_cp(const char *s, size_t pos) {
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && ((uint8_t)s[pos] & 0xc0u) == 0x80u) pos--;
    return pos;
}

static size_t next_cp(const char *s, size_t len, size_t pos) {
    if (pos >= len) return len;
    pos++;
    while (pos < len && ((uint8_t)s[pos] & 0xc0u) == 0x80u) pos++;
    return pos;
}

static void prompt_key(tc_gui *g, xcb_keysym_t sym, uint32_t ucs, int ctrl) {
    switch (sym) {
    case 0xff0du: case 0xff8du: g->pdone = 1; return;          /* Return */
    case 0xff1bu: g->pdone = -1; return;                       /* Escape */
    case 0xff08u:                                              /* BackSpace */
        if (g->pcur > 0) {
            size_t p = prev_cp(g->pbuf, g->pcur);
            memmove(g->pbuf + p, g->pbuf + g->pcur, g->plen - g->pcur);
            g->plen -= g->pcur - p;
            g->pcur = p;
            OPENSSL_cleanse(g->pbuf + g->plen, PROMPT_MAX - g->plen);
        }
        break;
    case 0xffffu: case 0xff9fu:                                /* Delete */
        if (g->pcur < g->plen) {
            size_t q = next_cp(g->pbuf, g->plen, g->pcur);
            memmove(g->pbuf + g->pcur, g->pbuf + q, g->plen - q);
            g->plen -= q - g->pcur;
            OPENSSL_cleanse(g->pbuf + g->plen, PROMPT_MAX - g->plen);
        }
        break;
    case 0xff51u: case 0xff96u: g->pcur = prev_cp(g->pbuf, g->pcur); break;
    case 0xff53u: case 0xff98u: g->pcur = next_cp(g->pbuf, g->plen, g->pcur); break;
    case 0xff50u: case 0xff95u: g->pcur = 0; break;
    case 0xff57u: case 0xff9cu: g->pcur = g->plen; break;
    default:
        if (ctrl && (ucs == 'u' || ucs == 'U')) {
            OPENSSL_cleanse(g->pbuf, PROMPT_MAX);
            g->plen = g->pcur = 0;
        } else if (ctrl && (ucs == 'v' || ucs == 'V')) {
            request_paste(g, g->a_clipboard ? g->a_clipboard : XCB_ATOM_PRIMARY);
        } else if (!ctrl && ucs >= 0x20u && ucs != 0x7fu) {
            char u[4];
            prompt_insert(g, u, utf8_encode(ucs, u));
        }
        break;
    }
    g->dirty = 1;
}

static void do_zoom(tc_gui *g, int dir) {
    int ns = g->scale + dir;
    if (ns < 1 || ns > 4) return;
    g->scale = ns;
    g->dirty = 1;
}

static void quit(tc_gui *g) {
    g->closed = 1;
    if (g->prompting) g->pdone = -1;
    if (g->stop_out) *g->stop_out = 1;
}

static const char k_keys_help[] =
    "GUI keys: Enter send | Tab / Shift+Tab or Ctrl+N / Ctrl+P switch tabs | PgUp / PgDn or wheel scroll | "
    "Up / Down input history | Ctrl+Left / Right, Home / End, Ctrl+U / K / W editing | Ctrl+V or middle-click paste | "
    "drag in chat to copy (Ctrl+C copies again) | Ctrl+= / Ctrl+- zoom | Ctrl+Q quit. "
    "Mouse: click a tab to switch; click a peer to select it, double-click to DM it (or start /verify), right-click for peer actions.";

static void run_action(tc_gui *g, const menu_item *it) {
    if (!item_enabled(g, it)) return;
    char line[96];
    tc_room_peer *p = selected_peer(g);
    switch (it->action) {
    case A_SUBMIT: submit(g, it->arg); break;
    case A_PREFILL: set_ui_input(g, it->arg); break;
    case A_PEER:
        if (p) { (void)snprintf(line, sizeof(line), "%s %s", it->arg, p->short_id); submit(g, line); }
        else if (strcmp(it->arg, "/accept") == 0 || strcmp(it->arg, "/decline") == 0) submit(g, it->arg);
        else { (void)snprintf(line, sizeof(line), "%s ", it->arg); set_ui_input(g, line); }
        break;
    case A_PEER_PREFILL:
        if (p) (void)snprintf(line, sizeof(line), "%s %s ", it->arg, p->short_id);
        else (void)snprintf(line, sizeof(line), "%s ", it->arg);
        set_ui_input(g, line);
        break;
    case A_COPY_INVITE: {
        const char *inv = g->ui->share_invite[0] ? g->ui->share_invite : g->ui->bare_invite;
        own_selection(g, inv, strlen(inv));
        ui_sys(g, "server invite copied to the clipboard");
        break;
    }
    case A_QUIT: quit(g); break;
    case A_NEXT_TAB: feed_ui(g, "\t", 1); break;
    case A_PREV_TAB: feed_ui(g, "\033[Z", 3); break;
    case A_ZOOM_IN: do_zoom(g, 1); break;
    case A_ZOOM_OUT: do_zoom(g, -1); break;
    case A_KEYS: ui_sys(g, k_keys_help); break;
    case A_ABOUT:
        ui_sys(g, "secure-pq-chat GUI: raw XCB + embedded 8x12 pixel font (misc-fixed fallback beyond ASCII). "
                  "Same E2EE core as the terminal client: X25519+ML-KEM-768, AES-256-GCM sender keys, no disk history.");
        break;
    default: break;
    }
    g->dirty = 1;
}

static void handle_key(tc_gui *g, xcb_key_press_event_t *e) {
    g->last_time = e->time;
    xcb_keysym_t sym = lookup_keysym(g, e->detail, e->state);
    int ctrl = (e->state & XCB_MOD_MASK_CONTROL) != 0;
    int alt = (e->state & XCB_MOD_MASK_1) != 0;
    int shift = (e->state & XCB_MOD_MASK_SHIFT) != 0;
    uint32_t ucs = keysym_to_ucs(sym);
    if (sym >= 0xffe1u && sym <= 0xffeeu) return; /* bare modifier */

    if (g->menu_open >= 0) {
        if (sym == 0xff1bu) { g->menu_open = -1; g->dirty = 1; }
        return;
    }
    if (ctrl && (ucs == 'q' || ucs == 'Q')) { quit(g); return; }
    if (ctrl && (ucs == '=' || ucs == '+')) { do_zoom(g, 1); return; }
    if (ctrl && (ucs == '-' || ucs == '_')) { do_zoom(g, -1); return; }
    if (g->prompting) { prompt_key(g, sym, ucs, ctrl); return; }
    tc_client_ui *ui = g->ui;
    if (!ui || !ui->active) return;

    if (sym == 0xff55u || sym == 0xff9au) { g->scroll += g->vis_rows > 2u ? g->vis_rows - 2u : 1u; g->dirty = 1; return; }
    if (sym == 0xff56u || sym == 0xff9bu) {
        size_t step = g->vis_rows > 2u ? g->vis_rows - 2u : 1u;
        g->scroll = g->scroll > step ? g->scroll - step : 0;
        g->dirty = 1;
        return;
    }
    if (sym == 0xff1bu) { g->has_sel = 0; g->dirty = 1; return; }
    if ((ctrl && (ucs == 'v' || ucs == 'V')) || (shift && sym == 0xff63u)) {
        request_paste(g, g->a_clipboard ? g->a_clipboard : XCB_ATOM_PRIMARY);
        return;
    }
    if (ctrl && (ucs == 'c' || ucs == 'C')) { copy_selection(g); return; } /* never "quit" like a TTY ^C */

    const char *seq = NULL;
    switch (sym) {
    case 0xff08u: seq = (ctrl || alt) ? "\033\177" : "\177"; break;
    case 0xff09u: seq = shift ? "\033[Z" : "\t"; break;
    case 0xfe20u: seq = "\033[Z"; break;
    case 0xff0du: case 0xff8du: seq = "\r"; break;
    case 0xffffu: case 0xff9fu: seq = (ctrl || alt) ? "\033[3;5~" : "\033[3~"; break;
    case 0xff50u: case 0xff95u: seq = "\033[H"; break;
    case 0xff57u: case 0xff9cu: seq = "\033[F"; break;
    case 0xff51u: case 0xff96u: seq = (ctrl || alt) ? "\033[1;5D" : "\033[D"; break;
    case 0xff53u: case 0xff98u: seq = (ctrl || alt) ? "\033[1;5C" : "\033[C"; break;
    case 0xff52u: case 0xff97u: seq = "\033[A"; break;
    case 0xff54u: case 0xff99u: seq = "\033[B"; break;
    default: break;
    }
    if (seq) { feed_ui(g, seq, strlen(seq)); return; }
    if (!ucs) return;
    if (ctrl) {
        if (ucs >= 'A' && ucs <= 'Z') ucs += 0x20u;
        if (ucs < 'a' || ucs > 'z') return;
        if (ucs == 'd' && ui->inlen == 0) return; /* ^D on an empty line would end the session */
        char b = (char)(ucs & 0x1fu);
        feed_ui(g, &b, 1);
        return;
    }
    char u[5];
    size_t n = 0;
    if (alt && ucs < 0x80u) u[n++] = '\033';
    n += utf8_encode(ucs, u + n);
    feed_ui(g, u, n);
}

static int chat_hit(tc_gui *g, int x, int y, size_t *row, size_t *cell) {
    rect r = g->r_chat;
    int s = g->scale;
    if (g->nrows == 0) return 0;
    int ry = (y - (r.y + 3 * s)) / g->lh;
    if (y < r.y + 3 * s) ry = 0;
    size_t ri = g->first_row + (size_t)(ry < 0 ? 0 : ry);
    if (ri >= g->nrows) { ri = g->nrows - 1u; *row = ri; *cell = g->rows[ri].end; return 1; }
    const vrow *v = &g->rows[ri];
    int cx = (x - (r.x + 4 * s)) / g->cw - (int)v->indent;
    if (x < r.x + 4 * s) cx = -1;
    size_t c = cx < 0 ? v->start : v->start + (size_t)cx;
    if (c > v->end) c = v->end;
    *row = ri;
    *cell = c;
    return 1;
}

static int nick_hit(tc_gui *g, int y) {
    tc_client_ui *ui = g->ui;
    if (!ui || !ui->active || g->r_nicks.w <= 0) return -1;
    int s = g->scale;
    int idx = (y - (g->r_nicks.y + 3 * s)) / g->lh - 1;
    if (y < g->r_nicks.y + 3 * s || idx < 0 || (size_t)idx >= g->peer_n) return -1;
    return g->peer_order[idx];
}

static void peer_default_action(tc_gui *g, tc_room_peer *p) {
    char line[96];
    tc_client_ui *ui = g->ui;
    if (tc_pair_can_dm(&p->pair) && p->dm_state == TC_DM_INCOMING) {
        (void)snprintf(line, sizeof(line), "/accept %s", p->short_id);
        submit(g, line);
        return;
    }
    for (size_t i = 1; i < TC_MAX_TABS; i++) {
        if (ui->tabs[i].used && ui->tabs[i].is_dm && memcmp(ui->tabs[i].peer_id, p->id, TC_PEER_ID_LEN) == 0) {
            tc_ui_switch_tab(ui, i);
            g->dirty = 1;
            return;
        }
    }
    if (tc_pair_can_dm(&p->pair)) {
        (void)snprintf(line, sizeof(line), "/dm %s", p->short_id);
        submit(g, line);
    } else if (p->pair.state == TC_PAIR_ST_READY) {
        (void)snprintf(line, sizeof(line), "/verify %s ", p->short_id);
        set_ui_input(g, line);
        (void)snprintf(line, sizeof(line), "/sas %s", p->short_id);
        submit(g, line);
    }
}

static void handle_button(tc_gui *g, xcb_button_press_event_t *e) {
    g->last_time = e->time;
    int x = e->event_x, y = e->event_y;
    tc_client_ui *ui = (g->ui && g->ui->active) ? g->ui : NULL;

    if (g->menu_open >= 0) {
        int it = menu_item_at(g, x, y);
        const menu_def *m = open_menu_def(g);
        if (it >= 0 && m) {
            g->menu_open = -1;
            run_action(g, &m->items[it]);
            g->dirty = 1;
            return;
        }
        rect mr = m ? menu_rect(g, m) : (rect){ 0, 0, 0, 0 };
        if (in_rect(mr, x, y)) return;
        g->menu_open = -1;
        g->dirty = 1;
        if (!in_rect(g->r_menu, x, y)) return;
    }
    if (e->detail == 4 || e->detail == 5) {
        if (e->detail == 4) g->scroll += 3u;
        else g->scroll = g->scroll > 3u ? g->scroll - 3u : 0;
        g->dirty = 1;
        return;
    }
    if (e->detail == 2) { request_paste(g, XCB_ATOM_PRIMARY); return; }
    if (in_rect(g->r_menu, x, y) && e->detail == 1) {
        for (size_t i = 0; i < NMENUS; i++) {
            if (x >= (int)g->menu_x[i] && x < (int)g->menu_x[i + 1u]) {
                g->menu_open = (int)i;
                g->menu_hover = -1;
                g->dirty = 1;
                return;
            }
        }
        return;
    }
    if (!ui) return;
    if (in_rect(g->r_list, x, y) && e->detail == 1) {
        int idx = (y - (g->r_list.y + 3 * g->scale)) / g->lh;
        for (size_t i = 0; i < TC_MAX_TABS && idx >= 0; i++) {
            if (!ui->tabs[i].used) continue;
            if (idx-- == 0) { tc_ui_switch_tab(ui, i); g->dirty = 1; break; }
        }
        return;
    }
    if (in_rect(g->r_nicks, x, y)) {
        int pi = nick_hit(g, y);
        if (pi < 0) { g->has_sel_peer = 0; g->dirty = 1; return; }
        tc_room_peer *p = &ui->peers[pi];
        int dbl = e->detail == 1 && g->has_sel_peer && memcmp(g->sel_peer, p->id, TC_PEER_ID_LEN) == 0 &&
                  g->last_click_peer == pi && (uint32_t)(e->time - g->last_click) < 400u;
        g->has_sel_peer = 1;
        memcpy(g->sel_peer, p->id, TC_PEER_ID_LEN);
        g->last_click = e->time;
        g->last_click_peer = pi;
        if (e->detail == 3) {
            g->menu_open = (int)NMENUS;
            g->menu_hover = -1;
            g->popup_x = x;
            g->popup_y = y;
        } else if (dbl) {
            peer_default_action(g, p);
            g->last_click_peer = -1;
        }
        g->dirty = 1;
        return;
    }
    if (in_rect(g->r_chat, x, y) && e->detail == 1) {
        size_t r, c;
        if (chat_hit(g, x, y, &r, &c)) {
            g->selecting = 1;
            g->has_sel = 1;
            g->sel_ar = g->sel_br = r;
            g->sel_ac = g->sel_bc = c;
            g->dirty = 1;
        }
        return;
    }
    if (in_rect(g->r_edit, x, y) && e->detail == 1 && !g->prompting) {
        int col = (x - (g->r_edit.x + 4 * g->scale) + g->cw / 2) / g->cw;
        size_t target = g->edit_view + (size_t)(col < 0 ? 0 : col), cell = 0, i = 0;
        while (i < ui->inlen && cell < target) { i = next_cp(ui->input, ui->inlen, i); cell++; }
        ui->cursor = i;
        g->dirty = 1;
    }
}

static void handle_motion(tc_gui *g, xcb_motion_notify_event_t *e) {
    if (g->menu_open >= 0) {
        int it = menu_item_at(g, e->event_x, e->event_y);
        if (it != g->menu_hover) { g->menu_hover = it; g->dirty = 1; }
        if (g->menu_open < (int)NMENUS && in_rect(g->r_menu, e->event_x, e->event_y)) {
            for (size_t i = 0; i < NMENUS; i++) {
                if (e->event_x >= (int)g->menu_x[i] && e->event_x < (int)g->menu_x[i + 1u] && g->menu_open != (int)i) {
                    g->menu_open = (int)i;
                    g->dirty = 1;
                }
            }
        }
        return;
    }
    if (g->selecting) {
        size_t r, c;
        if (e->event_y < g->r_chat.y && g->first_row > 0) g->scroll++;
        if (chat_hit(g, e->event_x, e->event_y, &r, &c)) { g->sel_br = r; g->sel_bc = c; g->dirty = 1; }
    }
}

static void handle_release(tc_gui *g, xcb_button_release_event_t *e) {
    g->last_time = e->time;
    if (e->detail != 1 || !g->selecting) return;
    g->selecting = 0;
    if (g->sel_ar == g->sel_br && g->sel_ac == g->sel_bc) { g->has_sel = 0; g->dirty = 1; return; }
    copy_selection(g); /* mIRC style: selecting copies */
}

static void handle_event(tc_gui *g, xcb_generic_event_t *ev) {
    uint8_t type = ev->response_type & 0x7fu;
    switch (type) {
    case XCB_EXPOSE: g->dirty = 1; break;
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)ev;
        if (e->width != g->w || e->height != g->h) { g->w = e->width; g->h = e->height; g->dirty = 1; }
        break;
    }
    case XCB_KEY_PRESS: handle_key(g, (xcb_key_press_event_t *)ev); break;
    case XCB_BUTTON_PRESS: handle_button(g, (xcb_button_press_event_t *)ev); break;
    case XCB_BUTTON_RELEASE: handle_release(g, (xcb_button_release_event_t *)ev); break;
    case XCB_MOTION_NOTIFY: handle_motion(g, (xcb_motion_notify_event_t *)ev); break;
    case XCB_FOCUS_IN: case XCB_FOCUS_OUT: {
        xcb_focus_in_event_t *e = (xcb_focus_in_event_t *)ev;
        if (e->mode == XCB_NOTIFY_MODE_GRAB || e->mode == XCB_NOTIFY_MODE_UNGRAB || e->detail == XCB_NOTIFY_DETAIL_POINTER) break;
        g->focused = (type == XCB_FOCUS_IN);
        if (g->focused) set_urgent(g, 0);
        if (g->ui && g->ui->active) {
            int stop = 0, eof = 0;
            tc_ui_feed_tty(g->ui, (const uint8_t *)(g->focused ? "\033[I" : "\033[O"), 3, &stop, &eof);
        }
        break;
    }
    case XCB_CLIENT_MESSAGE: {
        xcb_client_message_event_t *e = (xcb_client_message_event_t *)ev;
        if (e->type == g->a_protocols && e->data.data32[0] == g->a_delete) quit(g);
        break;
    }
    case XCB_SELECTION_REQUEST: handle_selection_request(g, (xcb_selection_request_event_t *)ev); break;
    case XCB_SELECTION_NOTIFY: handle_paste(g, (xcb_selection_notify_event_t *)ev); break;
    case XCB_SELECTION_CLEAR:
        if (g->clip) { OPENSSL_cleanse(g->clip, g->clip_len); free(g->clip); g->clip = NULL; g->clip_len = 0; }
        break;
    case XCB_MAPPING_NOTIFY: load_keymap(g); break;
    default: break;
    }
}

/* ---------------------------------------------------------------- public API */

tc_gui *tc_gui_open(int scale) {
    int screen_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &screen_num);
    if (!c || xcb_connection_has_error(c)) {
        fprintf(stderr, "gui: cannot open X display (is DISPLAY set?)\n");
        if (c) xcb_disconnect(c);
        return NULL;
    }
    const xcb_setup_t *st = xcb_get_setup(c);
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(st);
    for (int i = 0; i < screen_num && it.rem; i++) xcb_screen_next(&it);
    xcb_screen_t *scr = it.data;
    xcb_visualtype_t *vis = NULL;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(scr); d.rem && !vis; xcb_depth_next(&d)) {
        if (d.data->depth != scr->root_depth) continue;
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v)) {
            if (v.data->visual_id == scr->root_visual) { vis = v.data; break; }
        }
    }
    int bpp = 0;
    for (xcb_format_iterator_t f = xcb_setup_pixmap_formats_iterator(st); f.rem; xcb_format_next(&f))
        if (f.data->depth == scr->root_depth) bpp = f.data->bits_per_pixel;
    if (!vis || vis->_class != XCB_VISUAL_CLASS_TRUE_COLOR || bpp != 32 ||
        (scr->root_depth != 24 && scr->root_depth != 32)) {
        fprintf(stderr, "gui: need a 24/32-bit TrueColor X screen\n");
        xcb_disconnect(c);
        return NULL;
    }
    tc_gui *g = calloc(1, sizeof(*g));
    if (!g) { xcb_disconnect(c); return NULL; }
    g->cells = calloc(TC_TAB_LINES * CHAT_MAXC, sizeof(gcell));
    if (!g->cells) { free(g); xcb_disconnect(c); return NULL; }
    g->c = c;
    g->scr = scr;
    g->scale = scale < 1 ? 1 : (scale > 4 ? 4 : scale);
    g->menu_open = -1;
    g->menu_hover = -1;
    g->last_click_peer = -1;
    g->focused = 1;
    g->err_rd = g->err_orig = -1;
    uint32_t masks[3] = { vis->red_mask, vis->green_mask, vis->blue_mask };
    uint32_t *shifts[3] = { &g->rshift, &g->gshift, &g->bshift };
    for (int k = 0; k < 3; k++) {
        uint32_t m = masks[k], sh = 0;
        while (m && !(m & 1u)) { m >>= 1; sh++; }
        *shifts[k] = sh;
    }
    uint16_t one = 1;
    int host_lsb = *(const uint8_t *)&one == 1;
    g->swap_bytes = (st->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST) != host_lsb;
    g->max_req_bytes = (size_t)xcb_get_maximum_request_length(c) * 4u;
    if (g->max_req_bytes < 16384u) g->max_req_bytes = 16384u;

    g->w = 132 * TC_FONT_W * g->scale;
    g->h = 40 * (TC_FONT_H + 2) * g->scale;
    if (g->w > scr->width_in_pixels) g->w = scr->width_in_pixels;
    if (g->h > scr->height_in_pixels - 40) g->h = scr->height_in_pixels - 40;
    g->win = xcb_generate_id(c);
    uint32_t vals[2] = { RGB_FACE,
                         XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_BUTTON_PRESS |
                         XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
                         XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_FOCUS_CHANGE };
    xcb_create_window(c, XCB_COPY_FROM_PARENT, g->win, scr->root, 0, 0, (uint16_t)g->w, (uint16_t)g->h, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
    g->gc = xcb_generate_id(c);
    uint32_t gcv[1] = { 0 };
    xcb_create_gc(c, g->gc, g->win, XCB_GC_GRAPHICS_EXPOSURES, gcv);

    g->a_protocols = intern(c, "WM_PROTOCOLS");
    g->a_delete = intern(c, "WM_DELETE_WINDOW");
    g->a_net_name = intern(c, "_NET_WM_NAME");
    g->a_utf8 = intern(c, "UTF8_STRING");
    g->a_clipboard = intern(c, "CLIPBOARD");
    g->a_targets = intern(c, "TARGETS");
    g->a_text = intern(c, "TEXT");
    g->a_paste = intern(c, "TC_PASTE");
    if (!g->a_utf8) g->a_utf8 = XCB_ATOM_STRING;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, g->win, g->a_protocols, XCB_ATOM_ATOM, 32, 1, &g->a_delete);
    static const char wm_class[] = "secure-pq-chat\0secure-pq-chat";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, g->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        (uint32_t)sizeof(wm_class), wm_class);
    uint32_t size_hints[18] = { 16u /* PMinSize */, 0, 0, 0, 0,
                                (uint32_t)(40 * TC_FONT_W), (uint32_t)(12 * (TC_FONT_H + 2)) };
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, g->win, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 18, size_hints);
    set_title(g, 0);
    g->urgent = -1;
    set_urgent(g, 0);
    load_keymap(g);
    xcb_map_window(c, g->win);
    xcb_flush(c);

    /* Mirror stderr into the status pane so setup messages are visible without a terminal. */
    int fds[2];
    if (pipe(fds) == 0) {
        g->err_orig = dup(STDERR_FILENO);
        if (g->err_orig >= 0 && dup2(fds[1], STDERR_FILENO) >= 0) {
            g->err_rd = fds[0];
            (void)fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
            (void)fcntl(STDERR_FILENO, F_SETFL, fcntl(STDERR_FILENO, F_GETFL, 0) | O_NONBLOCK);
            (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            setvbuf(stderr, NULL, _IONBF, 0);
        } else {
            close(fds[0]);
            if (g->err_orig >= 0) { close(g->err_orig); g->err_orig = -1; }
        }
        close(fds[1]);
    }
    log_add(g, "secure-pq-chat: post-quantum E2EE chat (Help > Keys & mouse for controls)");
    g->dirty = 1;
    return g;
}

void tc_gui_close(tc_gui *g) {
    if (!g) return;
    drain_stderr(g);
    if (g->err_orig >= 0) {
        (void)dup2(g->err_orig, STDERR_FILENO);
        close(g->err_orig);
    }
    if (g->err_rd >= 0) close(g->err_rd);
    if (g->clip) { OPENSSL_cleanse(g->clip, g->clip_len); free(g->clip); }
    if (g->fb) { OPENSSL_cleanse(g->fb, g->fb_px * 4u); free(g->fb); }
    OPENSSL_cleanse(g->cells, TC_TAB_LINES * CHAT_MAXC * sizeof(gcell));
    free(g->cells);
    free(g->rows);
    free(g->syms);
    xcb_disconnect(g->c);
    OPENSSL_cleanse(g, sizeof(*g));
    free(g);
}

int tc_gui_fd(const tc_gui *g) {
    return g ? xcb_get_file_descriptor(g->c) : -1;
}

static void pump_events(tc_gui *g) {
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(g->c)) != NULL) {
        handle_event(g, ev);
        free(ev);
    }
    if (xcb_connection_has_error(g->c)) quit(g);
}

void tc_gui_attach(tc_gui *g, tc_client_ui *ui) {
    if (!g) return;
    g->ui = ui;
    drain_stderr(g);
    if (ui && ui->active && g->log_count > 0) {
        /* Hand the setup log over to the room's first tab once the UI exists. */
        size_t first = (g->log_head + LOG_LINES - g->log_count) % LOG_LINES;
        for (size_t i = 0; i < g->log_count; i++) tc_ui_print_sys_tab(ui, 0, g->log[(first + i) % LOG_LINES]);
        OPENSSL_cleanse(g->log, sizeof(g->log));
        g->log_count = g->log_head = 0;
    }
}

void tc_gui_pump(tc_gui *g, tc_client_ui *ui, int *stop_out, int *eof_out) {
    if (!g) return;
    tc_gui_attach(g, ui);
    g->stop_out = stop_out;
    g->eof_out = eof_out;
    drain_stderr(g);
    pump_events(g);
    if (g->closed && stop_out) *stop_out = 1;
    if (ui && ui->active) {
        if (ui->gui_alerts != g->seen_alerts) {
            g->seen_alerts = ui->gui_alerts;
            xcb_bell(g->c, 0);
            if (!g->focused) set_urgent(g, 1);
        }
        if (ui->unfocused_unread != g->title_unread) {
            g->title_unread = ui->unfocused_unread;
            set_title(g, g->title_unread);
        }
        if (ui->gui_dirty) g->dirty = 1;
    }
    if (g->dirty) paint(g);
    xcb_flush(g->c);
    g->stop_out = g->eof_out = NULL;
}

int tc_gui_prompt(tc_gui *g, const char *label, int hidden, char *out, size_t cap) {
    if (!g || !out || cap < 2u) return -1;
    if (g->closed) return -1;
    g->ui = NULL; /* no room UI while prompting (it may already be freed) */
    g->prompting = 1;
    g->phidden = hidden;
    g->pdone = 0;
    (void)snprintf(g->plabel, sizeof(g->plabel), "%s", label);
    size_t n = strlen(g->plabel);
    while (n > 0 && (g->plabel[n - 1u] == ' ' || g->plabel[n - 1u] == ':')) g->plabel[--n] = '\0';
    if (n + 1u < sizeof(g->plabel)) { g->plabel[n] = ':'; g->plabel[n + 1u] = '\0'; }
    OPENSSL_cleanse(g->pbuf, sizeof(g->pbuf));
    g->plen = g->pcur = 0;
    g->edit_view = 0;
    g->dirty = 1;
    while (!g->pdone) {
        drain_stderr(g);
        pump_events(g);
        if (g->dirty) paint(g);
        if (g->pdone) break;
        struct pollfd p = { .fd = xcb_get_file_descriptor(g->c), .events = POLLIN, .revents = 0 };
        (void)poll(&p, 1, 100);
    }
    int rc = -1;
    if (g->pdone > 0) {
        size_t len = g->plen < cap - 2u ? g->plen : cap - 2u;
        memcpy(out, g->pbuf, len);
        out[len] = '\0';
        rc = 0;
        /* Echo the answer (masked when hidden) into the status log. */
        char echo[LOG_LEN];
        (void)snprintf(echo, sizeof(echo), "%s %.120s", g->plabel, hidden ? "(hidden)" : g->pbuf);
        log_add(g, echo);
        OPENSSL_cleanse(echo, sizeof(echo));
    }
    OPENSSL_cleanse(g->pbuf, sizeof(g->pbuf));
    g->plen = g->pcur = 0;
    g->prompting = 0;
    g->dirty = 1;
    paint(g);
    return rc;
}

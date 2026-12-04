#include "proto/virtual-keyboard-unstable-v1-client-protocol.h"
#include <linux/input-event-codes.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <ctype.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "keyboard.h"
#include <xkbcommon/xkbcommon.h>
#include <string.h>
#include <linux/input-event-codes.h>

#include "drw.h"
#include "os-compatibility.h"

#define MAX_LAYERS 25

/* lazy die macro */
#define die(...)                                                               \
    fprintf(stderr, __VA_ARGS__);                                              \
    exit(1)

#ifndef KEYMAP
#error "make sure to define KEYMAP"
#endif
#include KEYMAP

/* Every key event the keyboard sends goes through vk_key, which remembers which keys are down.
 * A key left down (its release lost) repeats in the compositor until something presses it again,
 * so kbd_release_stuck() lets go of all of them once no finger is on the screen. */
static inline void
vk_send(struct zwp_virtual_keyboard_v1 *v, uint32_t t, uint32_t code, uint32_t state)
{
    zwp_virtual_keyboard_v1_key(v, t, code, state);
}
static uint8_t vk_down[768 / 8];
static struct zwp_virtual_keyboard_v1 *vk_last;
/* every key press touches $XDG_RUNTIME_DIR/yoga-osk.typed (its mtime is the time of the last one):
 * yoga-osk-lockwatch leaves the keyboard up after an unlock that was typed on it */
static void
vk_stamp(void)
{
    static char path[256];
    static time_t last;
    time_t now = time(NULL);
    if (now == last) return;          /* the mtime has a 1 s resolution for its reader anyway */
    last = now;
    if (!path[0]) {
        const char *dir = getenv("XDG_RUNTIME_DIR");
        snprintf(path, sizeof path, "%s/yoga-osk.typed", dir ? dir : "/tmp");
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) { futimens(fd, NULL); close(fd); }
}
/* $XDG_RUNTIME_DIR/yoga-osk.held exists while a finger holds Shift/Ctrl/Alt (it holds the mask):
 * yoga-touchpad keeps the pad from going dead "while typing" when the key down is a held modifier,
 * so Ctrl + drag works across the keyboard and the pad. Only touched when the mask changes (also
 * from release_latched_mods in a signal handler: then nothing but write/unlink runs). */
void
kbd_publish_held(uint8_t held)
{
    static char path[256];
    static uint8_t published;
    if (held == published) return;
    published = held;
    if (!path[0]) {
        const char *dir = getenv("XDG_RUNTIME_DIR");
        snprintf(path, sizeof path, "%s/yoga-osk.held", dir ? dir : "/tmp");
    }
    if (!held) { unlink(path); return; }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        char b[4] = {'0' + held / 100, '0' + held / 10 % 10, '0' + held % 10, '\n'};
        (void) !write(fd, b, sizeof b);
        close(fd);
    }
}
static void
vk_key(struct zwp_virtual_keyboard_v1 *v, uint32_t t, uint32_t code, uint32_t state)
{
    vk_last = v;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) vk_stamp();
    if (code < 768) {
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED) vk_down[code / 8] |= 1 << (code % 8);
        else vk_down[code / 8] &= ~(1 << (code % 8));
    }
    vk_send(v, t, code, state);
}
#define zwp_virtual_keyboard_v1_key vk_key

void
kbd_release_stuck(uint32_t time)
{
    for (uint32_t c = 1; c < 768; c++) {
        if (!(vk_down[c / 8] & (1 << (c % 8)))) continue;
        /* latched modifiers are down on purpose (until the next key or the Shift key is tapped again) */
        if (c == KEY_LEFTSHIFT || c == KEY_RIGHTSHIFT || c == KEY_LEFTCTRL || c == KEY_RIGHTCTRL ||
            c == KEY_LEFTALT || c == KEY_RIGHTALT || c == KEY_LEFTMETA || c == KEY_RIGHTMETA ||
            c == KEY_CAPSLOCK)
            continue;
        vk_key(vk_last, time, c, WL_KEYBOARD_KEY_STATE_RELEASED);
        const char *dir = getenv("XDG_RUNTIME_DIR");
        char path[256];
        snprintf(path, sizeof path, "%s/yoga-osk-stuck.log", dir ? dir : "/tmp");
        FILE *f = fopen(path, "a");
        if (f) {
            fprintf(f, "%ld released stuck key %u\n", (long)time, c);
            fclose(f);
        }
    }
}

void
kbd_switch_layout(struct kbd *kb, struct layout *l, size_t layer_index)
{
    kb->prevlayout = kb->layout;
    if ((kb->layer_index != kb->last_abc_index) && (kb->layout->abc)) {
        kb->last_abc_layout = kb->layout;
        kb->last_abc_index = kb->layer_index;
    }
    kb->layer_index = layer_index;
    kb->layout = l;
    if (kb->debug)
        fprintf(stderr, "Switching to layout %s, layer_index %ld\n",
                kb->layout->name, layer_index);
    if (!l->keymap_name)
        fprintf(stderr, "Layout has no keymap!"); // sanity check
    if ((!kb->prevlayout) ||
        (strcmp(kb->prevlayout->keymap_name, kb->layout->keymap_name) != 0)) {
        fprintf(stderr, "Switching to keymap %s\n", kb->layout->keymap_name);
        create_and_upload_keymap(kb, kb->layout->keymap_name, 0);
    }
    kbd_draw_layout(kb);
}

void
kbd_next_layer(struct kbd *kb, struct key *k, bool invert)
{
    size_t layer_index = kb->layer_index;
    if ((kb->mods & Ctrl) || (kb->mods & Alt) || (kb->mods & AltGr) ||
        ((bool)kb->compose)) {
        // with modifiers ctrl/alt/altgr: switch to the first layer
        layer_index = 0;
        kb->mods &= kb->held_mods;
    } else if ((kb->mods & Shift) || (kb->mods & CapsLock) || (invert)) {
        // with modifiers shift/capslock or invert set: switch to the previous
        // layout in the layer sequence
        if (layer_index > 0) {
            layer_index--;
        } else {
            size_t layercount = 0;
            for (size_t i = 0; layercount == 0; i++) {
                if (kb->landscape) {
                    if (kb->landscape_layers[i] == NumLayouts)
                        layercount = i;
                } else {
                    if (kb->layers[i] == NumLayouts)
                        layercount = i;
                }
            }
            layer_index = layercount - 1;
        }
        if (!invert && !(kb->held_mods & Shift))
            kb->mods ^= Shift;
    } else {
        // normal behaviour: switch to the next layout in the layer sequence
        layer_index++;
    }
    size_t layercount = 0;
    for (size_t i = 0; layercount == 0; i++) {
        if (kb->landscape) {
            if (kb->landscape_layers[i] == NumLayouts)
                layercount = i;
        } else {
            if (kb->layers[i] == NumLayouts)
                layercount = i;
        }
    }
    if (layer_index >= layercount) {
        if (kb->debug)
            fprintf(stderr, "wrapping layer_index back to start\n");
        layer_index = 0;
    }
    enum layout_id layer;
    if (kb->landscape) {
        layer = kb->landscape_layers[layer_index];
    } else {
        layer = kb->layers[layer_index];
    }
    if (((bool)kb->compose) && (k)) {
        kb->compose = 0;
        kbd_draw_key(kb, k, Unpress);
    }
    kbd_switch_layout(kb, &kb->layouts[layer], layer_index);
}

uint8_t
kbd_get_rows(struct layout *l)
{
    uint8_t rows = 0;
    struct key *k = l->keys;
    while (k->type != Last) {
        if (k->type == EndRow) {
            rows++;
        }
        k++;
    }
    return rows + 1;
}

enum layout_id *
kbd_init_layers(char *layer_names_list)
{
    enum layout_id *layers;
    uint8_t numlayers = 0;
    bool found;
    char *s;
    int i;

    layers = malloc(MAX_LAYERS * sizeof(enum layout_id));
    s = strtok(layer_names_list, ",");
    while (s != NULL) {
        if (numlayers + 1 == MAX_LAYERS) {
            fprintf(stderr, "too many layers specified");
            exit(3);
        }
        found = false;
        for (i = 0; i < NumLayouts - 1; i++) {
            if (layouts[i].name && strcmp(layouts[i].name, s) == 0) {
                fprintf(stderr, "layer #%d = %s\n", numlayers + 1, s);
                layers[numlayers++] = i;
                found = true;
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "No such layer: %s\n", s);
            exit(3);
        }
        s = strtok(NULL, ",");
    }
    layers[numlayers] = NumLayouts; // mark the end of the sequence
    if (numlayers == 0) {
        fprintf(stderr, "No layers defined\n");
        exit(3);
    }

    return layers;
}

void
kbd_init(struct kbd *kb, struct layout *layouts, char *layer_names_list,
         char *landscape_layer_names_list)
{
    int i;

    fprintf(stderr, "Initializing keyboard\n");

    kb->layouts = layouts;

    for (i = 0; i < NumLayouts - 1; i++)
        ;
    fprintf(stderr, "Found %d layouts\n", i);

    kb->layer_index = 0;
    kb->last_abc_index = 0;

    if (layer_names_list)
        kb->layers = kbd_init_layers(layer_names_list);
    if (landscape_layer_names_list)
        kb->landscape_layers = kbd_init_layers(landscape_layer_names_list);

    i = 0;
    enum layout_id lid = kb->layers[0];
    while (lid != NumLayouts) {
        lid = kb->layers[++i];
    }
    fprintf(stderr, "Found %d layers\n", i);

    enum layout_id layer;
    if (kb->landscape) {
        layer = kb->landscape_layers[kb->layer_index];
    } else {
        layer = kb->layers[kb->layer_index];
    }

    kb->layout = &kb->layouts[layer];
    kb->last_abc_layout = &kb->layouts[layer];

    /* upload keymap */
    create_and_upload_keymap(kb, kb->layout->keymap_name, 0);
}

#define SUGGEST_ROW_H 0.6
/* the height of the row starting at k, in key rows */
static double
kbd_row_weight(struct key *k)
{
    for (; k->type != EndRow && k->type != Last; k++)
        if (k->type == Suggest || (k->type == Pad && k->code == 1))
            return SUGGEST_ROW_H;
    return 1.0;
}

void
kbd_init_layout(struct layout *l, uint32_t width, uint32_t height)
{
    uint32_t x = 0, y = 0;
    /* A row holding suggestion slots (or the Pad marker with code 1 that stands in for it on the
     * other layers) is only SUGGEST_ROW_H of a key row high, so the keys stay square: the
     * height is shared out by weight. */
    double weight = 0.0;
    for (struct key *r = l->keys; r->type != Last; ) {
        weight += kbd_row_weight(r);
        while (r->type != EndRow && r->type != Last) r++;
        if (r->type == EndRow) r++;
    }
    l->keyheight = height / weight;

    struct key *k = l->keys;
    double rowlength = kbd_get_row_length(k);
    double rowwidth = 0.0;
    uint32_t rowh = l->keyheight * kbd_row_weight(k);
    while (k->type != Last) {
        if (k->type == EndRow) {
            y += rowh;
            rowh = l->keyheight * kbd_row_weight(k + 1);
            x = 0;
            rowwidth = 0.0;
            rowlength = kbd_get_row_length(k + 1);
        } else if (k->width > 0) {
            k->x = x;
            k->y = y;
            k->w = ((double)width / rowlength) * k->width;
            x += k->w;
            rowwidth += k->width;
            if (x < (rowwidth / rowlength) * (double)width) {
                k->w++;
                x++;
            }
        }
        k->h = rowh;
        k++;
    }
}

double
kbd_get_row_length(struct key *k)
{
    double l = 0.0;
    while ((k->type != Last) && (k->type != EndRow)) {
        l += k->width;
        k++;
    }
    return l;
}

struct key *
kbd_get_key(struct kbd *kb, uint32_t x, uint32_t y)
{
    struct layout *l = kb->layout;
    struct key *k = l->keys;
    if (kb->debug)
        fprintf(stderr, "get key: +%d+%d\n", x, y);
    while (k->type != Last) {
        if ((k->type != EndRow) && (k->type != Pad) && (k->type != Pad) &&
            (x >= k->x) && (y >= k->y) && (x < k->x + k->w) &&
            (y < k->y + k->h)) {
            return k;
        }
        k++;
    }
    return NULL;
}

size_t
kbd_get_layer_index(struct kbd *kb, struct layout *l)
{
    for (size_t i = 0; i < NumLayouts - 1; i++) {
        if (l == &kb->layouts[i]) {
            return i;
        }
    }
    return 0;
}

/* ---- the session's keyboard layout ---------------------------------------------------------
 * The main layers (Full, Landscape) are laid out by physical key: each key's code is the evdev
 * keycode of that position on an ANSI laptop keyboard (KEY_Q is the top-left letter whatever it
 * types). What a key shows and types comes from the session's xkb layout (--xkb-layout /
 * --xkb-variant, else $XKB_DEFAULT_LAYOUT / $XKB_DEFAULT_VARIANT, else us), compiled with
 * libxkbcommon at startup: its levels 1-4 on these 47 keys label the keys and replace those keys
 * in the latin keymap uploaded to the compositor. So the keycodes sent are the physical ones, the
 * compositor (keybindings) and the clients (text) both read them through the same layout, and
 * a QWERTY session gets a QWERTY keyboard, a Dvorak one a Dvorak keyboard. Only layouts with
 * the ANSI shape are meant (no ISO <LSGT> key, no different key count).
 *
 * The other latin layers (special, compose, ...) are written by character, with the keycode
 * QWERTY has that character on: their codes are moved to the key carrying that character in the
 * session layout. */
static const struct {
    uint16_t code;
    const char *name;
} ansi_keys[] = {
    {KEY_GRAVE, "TLDE"}, {KEY_1, "AE01"}, {KEY_2, "AE02"}, {KEY_3, "AE03"}, {KEY_4, "AE04"},
    {KEY_5, "AE05"}, {KEY_6, "AE06"}, {KEY_7, "AE07"}, {KEY_8, "AE08"}, {KEY_9, "AE09"},
    {KEY_0, "AE10"}, {KEY_MINUS, "AE11"}, {KEY_EQUAL, "AE12"},
    {KEY_Q, "AD01"}, {KEY_W, "AD02"}, {KEY_E, "AD03"}, {KEY_R, "AD04"}, {KEY_T, "AD05"},
    {KEY_Y, "AD06"}, {KEY_U, "AD07"}, {KEY_I, "AD08"}, {KEY_O, "AD09"}, {KEY_P, "AD10"},
    {KEY_LEFTBRACE, "AD11"}, {KEY_RIGHTBRACE, "AD12"}, {KEY_BACKSLASH, "BKSL"},
    {KEY_A, "AC01"}, {KEY_S, "AC02"}, {KEY_D, "AC03"}, {KEY_F, "AC04"}, {KEY_G, "AC05"},
    {KEY_H, "AC06"}, {KEY_J, "AC07"}, {KEY_K, "AC08"}, {KEY_L, "AC09"}, {KEY_SEMICOLON, "AC10"},
    {KEY_APOSTROPHE, "AC11"},
    {KEY_Z, "AB01"}, {KEY_X, "AB02"}, {KEY_C, "AB03"}, {KEY_V, "AB04"}, {KEY_B, "AB05"},
    {KEY_N, "AB06"}, {KEY_M, "AB07"}, {KEY_COMMA, "AB08"}, {KEY_DOT, "AB09"}, {KEY_SLASH, "AB10"},
};
#define NANSI (sizeof(ansi_keys) / sizeof(ansi_keys[0]))
/* US QWERTY on those keys, unshifted and shifted (the fallback, and how the by-character layers
 * are written) */
static const char qwerty_lo[] = "`1234567890-=qwertyuiop[]\\asdfghjkl;'zxcvbnm,./";
static const char qwerty_hi[] = "~!@#$%^&*()_+QWERTYUIOP{}|ASDFGHJKL:\"ZXCVBNM<>?";
static xkb_keysym_t session_sym[NANSI][4];   /* the session layout, levels 1-4 (group 1) */

static int
ansi_index(uint32_t code)
{
    for (size_t i = 0; i < NANSI; i++)
        if (ansi_keys[i].code == code)
            return (int)i;
    return -1;
}

/* the keycode whose level 1 (else level 2: *shifted) gives sym in the session layout, or 0 */
uint32_t
kbd_sym_code(xkb_keysym_t sym, bool *shifted)
{
    for (int lvl = 0; lvl < 2; lvl++)
        for (size_t i = 0; i < NANSI; i++)
            if (session_sym[i][lvl] == sym) {
                if (shifted) *shifted = lvl == 1;
                return ansi_keys[i].code;
            }
    return 0;
}

/* the session layout's level-1 character on code, if it is ASCII (else 0) */
char
kbd_code_char(uint32_t code)
{
    int i = ansi_index(code);
    if (i < 0) return 0;
    xkb_keysym_t s = session_sym[i][0];
    uint32_t u = xkb_keysym_to_utf32(s);
    return u > 0 && u < 128 ? (char)u : 0;
}

static const char *
sym_label(xkb_keysym_t s)
{
    static const struct { xkb_keysym_t sym; const char *label; } dead[] = {
        {XKB_KEY_dead_grave, "`"}, {XKB_KEY_dead_acute, "´"}, {XKB_KEY_dead_circumflex, "^"},
        {XKB_KEY_dead_tilde, "~"}, {XKB_KEY_dead_diaeresis, "¨"}, {XKB_KEY_dead_cedilla, "¸"},
        {XKB_KEY_dead_macron, "¯"}, {XKB_KEY_dead_caron, "ˇ"}, {XKB_KEY_dead_ogonek, "˛"},
        {XKB_KEY_dead_abovering, "˚"}, {XKB_KEY_dead_doubleacute, "˝"}, {XKB_KEY_dead_breve, "˘"},
        {XKB_KEY_dead_abovedot, "˙"},
    };
    char buf[16];
    if (s == XKB_KEY_NoSymbol) return "";
    for (size_t i = 0; i < sizeof(dead) / sizeof(dead[0]); i++)
        if (dead[i].sym == s) return dead[i].label;
    if (xkb_keysym_to_utf8(s, buf, sizeof buf) > 1 && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f)
        return strdup(buf);
    if (xkb_keysym_get_name(s, buf, sizeof buf) > 0) return strdup(buf);
    return "";
}

/* the latin keymap with the 47 keys replaced by the session layout's */
static char *
session_latin_keymap(const char *tmpl)
{
    size_t cap = strlen(tmpl) + NANSI * 256, len = 0;
    char *out = malloc(cap);
    const char *p = tmpl;
    while (*p) {
        const char *k = strstr(p, "key <");
        if (!k) break;
        const char *nm = k + 5, *gt = strchr(nm, '>');
        int idx = -1;
        for (size_t i = 0; gt && i < NANSI; i++)
            if ((size_t)(gt - nm) == strlen(ansi_keys[i].name) && !strncmp(nm, ansi_keys[i].name, gt - nm))
                idx = (int)i;
        const char *end = idx >= 0 ? strstr(gt, "};") : NULL;
        if (!end) {                          /* not one of ours: copy through it */
            memcpy(out + len, p, nm - p);
            len += nm - p;
            p = nm;
            continue;
        }
        memcpy(out + len, p, k - p);
        len += k - p;
        int n = 4;
        while (n > 1 && session_sym[idx][n - 1] == XKB_KEY_NoSymbol) n--;
        len += sprintf(out + len, "key <%s> { [ ", ansi_keys[idx].name);
        for (int l = 0; l < n; l++) {
            char name[64];
            if (xkb_keysym_get_name(session_sym[idx][l], name, sizeof name) <= 0) strcpy(name, "NoSymbol");
            len += sprintf(out + len, "%s%s", l ? ", " : "", name);
        }
        len += sprintf(out + len, " ] }");
        p = end + 1;                         /* keeps the ';' */
    }
    strcpy(out + len, p);
    return out;
}

/* Compile the session layout, relabel the physical layers, move the by-character keys of the
 * other latin layers, and put the layout into the latin keymap. Call once, before kbd_init. */
void
kbd_init_session_layout(struct layout *ls, const char *layout, const char *variant)
{
    bool ok = false;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = {.layout = layout, .variant = variant};
    struct xkb_keymap *km = ctx ? xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    memset(session_sym, 0, sizeof session_sym);
    if (km) {
        for (size_t i = 0; i < NANSI; i++)
            for (int l = 0; l < 4; l++) {
                const xkb_keysym_t *syms;
                if (xkb_keymap_key_get_syms_by_level(km, ansi_keys[i].code + 8, 0, l, &syms) == 1)
                    session_sym[i][l] = syms[0];
            }
        /* a layout that leaves the letters empty (or failed oddly) is no use: fall back */
        ok = session_sym[ansi_index(KEY_Q)][0] != XKB_KEY_NoSymbol;
        xkb_keymap_unref(km);
    }
    if (ctx) xkb_context_unref(ctx);
    if (!ok) {
        fprintf(stderr, "could not compile the xkb layout %s(%s); using us\n",
                layout ? layout : "(default)", variant ? variant : "");
        memset(session_sym, 0, sizeof session_sym);
        for (size_t i = 0; i < NANSI; i++) {
            session_sym[i][0] = (unsigned char)qwerty_lo[i];
            session_sym[i][1] = (unsigned char)qwerty_hi[i];
        }
    } else {
        fprintf(stderr, "session layout: %s(%s)\n", layout ? layout : "(default)", variant ? variant : "");
    }

    for (int li = 0; li < NumLayouts - 1; li++) {
        struct layout *l = &ls[li];
        if (!l->keys || !l->keymap_name || strcmp(l->keymap_name, "latin"))
            continue;
        bool seen = false;                   /* (a key array shared by two layouts: once only) */
        for (int lj = 0; lj < li; lj++)
            if (ls[lj].keys == l->keys && ls[lj].keymap_name && !strcmp(ls[lj].keymap_name, "latin"))
                seen = true;
        if (seen) continue;
        bool physical = li == Full || li == Landscape;
        for (struct key *k = l->keys; k->type != Last; k++) {
            int i;
            if (k->type != Code || k->code_mod || (i = ansi_index(k->code)) < 0)
                continue;
            if (physical) {
                k->label = sym_label(session_sym[i][0]);
                k->shift_label = sym_label(session_sym[i][1] ? session_sym[i][1] : session_sym[i][0]);
            } else {
                uint32_t c = kbd_sym_code((unsigned char)qwerty_lo[i], NULL);
                if (c) k->code = c;
            }
        }
    }
    keymaps[0] = session_latin_keymap(keymaps[0]);
}

// The Fn latch, by physical position (like a laptop's Fn, it does not follow the layout): F keys
// on the number row, arrows / paging / home / end where keyd's NAV layer has them (positions
// y u i o / h j k l ; on a QWERTY board), and the keys the old symbols layer had that the main
// layout lacks. `to` is a keycode sent as is (a NULL label: the session layout's label of `to`),
// or, if 0, `uni` / `uni_shift` are typed as Unicode characters (through the COMP key of a
// temporary keymap, like a Copy key).
struct fn_entry {
    uint16_t from, to;
    const char *label, *shift_label;
    uint32_t uni, uni_shift;
};

static const struct fn_entry *
fn_lookup(const struct key *k)
{
    static const struct fn_entry map[] = {
        {KEY_1, KEY_F1, "F1", "F1"}, {KEY_2, KEY_F2, "F2", "F2"}, {KEY_3, KEY_F3, "F3", "F3"},
        {KEY_4, KEY_F4, "F4", "F4"}, {KEY_5, KEY_F5, "F5", "F5"}, {KEY_6, KEY_F6, "F6", "F6"},
        {KEY_7, KEY_F7, "F7", "F7"}, {KEY_8, KEY_F8, "F8", "F8"}, {KEY_9, KEY_F9, "F9", "F9"},
        {KEY_0, KEY_F10, "F10", "F10"}, {KEY_MINUS, KEY_F11, "F11", "F11"},
        {KEY_EQUAL, KEY_F12, "F12", "F12"},
        {KEY_Y, KEY_PAGEUP, "PgUp", "PgUp"}, {KEY_U, KEY_HOME, "Home", "Home"},
        {KEY_I, KEY_UP, "↑", "↑"}, {KEY_O, KEY_END, "End", "End"},
        {KEY_H, KEY_PAGEDOWN, "PgDn", "PgDn"}, {KEY_J, KEY_LEFT, "←", "←"},
        {KEY_K, KEY_DOWN, "↓", "↓"}, {KEY_L, KEY_UP, "↑", "↑"}, {KEY_SEMICOLON, KEY_RIGHT, "→", "→"},
        /* what the old symbols layer had and the main layout does not */
        {KEY_ESC, KEY_GRAVE, NULL, NULL},
        {KEY_BACKSPACE, KEY_DELETE, "Del", "Del"},
        {KEY_TAB, KEY_CAPSLOCK, "Caps", "Caps"},
        {KEY_W, 0, "«", "«", 0xab, 0xab},
        {KEY_E, 0, "»", "»", 0xbb, 0xbb},
        {KEY_LEFTBRACE, 0, "¡", "¿", 0xa1, 0xbf},
    };
    if (k->type != Code || k->code_mod)
        return NULL;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].from == k->code)
            return &map[i];
    return NULL;
}

static const char *
fn_label(const struct fn_entry *fe, bool shift)
{
    if (!fe->label) {
        int i = ansi_index(fe->to);
        return i < 0 ? "" : sym_label(session_sym[i][shift && session_sym[i][1] ? 1 : 0]);
    }
    return shift ? fe->shift_label : fe->label;
}

// Fn changes what the Alt and Super keys do: Alt becomes AltGr (held, like Alt) and Super
// opens the emoji layout. Returns the key to press instead (and unlatches Fn), or k itself.
struct key *
kbd_fn_remap(struct kbd *kb, struct key *k)
{
    static struct key altgr = {"AGr", "AGr", 1.0, Mod, AltGr, .scheme = 1};
    if (!kb->fn || k->type != Mod)
        return k;
    if (k->code == Alt) {
        kb->fn = false;
        kbd_draw_layout(kb);
        return &altgr;
    }
    if (k->code == Super) {
        kb->fn = false;
        kbd_switch_layout(kb, &kb->layouts[Emoji], kbd_get_layer_index(kb, &kb->layouts[Emoji]));
        kb->last_abc_index = 0;
        kb->last_abc_layout = &kb->layouts[kb->landscape ? kb->landscape_layers[0] : kb->layers[0]];
        return NULL;
    }
    return k;
}

#include "autocorrect.h"

void
kbd_autocorrect_init(const char *words, const char *known, const char *state, const char *bigrams)
{
    if (state) ac.state_path = strdup(state);
    if (known) ac.known_path = strdup(known);
    if (words) ac_load(words, false);
    if (known) ac_load(known, true);
    if (bigrams && ac.loaded) ac_load_bigrams(bigrams);
    if (ac.loaded) ac_lex_build();     /* (so the first key typed does not pay for it) */
    ac_read_state();
    ac_suggest_update();
}

void
kbd_autocorrect_reload(void)
{
    ac_read_state();
    ac_suggest_update();
}

bool
kbd_suggest_pending(void)
{
    return ac_sugg_stale;
}

void
kbd_suggest_idle(struct kbd *kb)
{
    if (!ac_sugg_stale) return;
    if (!ac.enabled || !ac.loaded || !kb->surf || !kb->layout) { ac_sugg_stale = false; return; }
    ac_suggest_refresh(kb);
}

void
kbd_autocorrect_reset(void)
{
    ac_reset_word();
    ac.prev[0] = 0;
    ac.undo_ok = false;
    ac_sugg_stale = false;
    ac_suggest_update();
}

void
zwp_virtual_keyboard_v1_key_mods(struct zwp_virtual_keyboard_v1 *vkbd, uint32_t time, uint32_t mods, enum wl_keyboard_key_state state)
{
    if ((mods & Shift) == Shift)
        zwp_virtual_keyboard_v1_key(vkbd, time, KEY_LEFTSHIFT, state);
    if ((mods & CapsLock) == CapsLock)
        zwp_virtual_keyboard_v1_key(vkbd, time, KEY_CAPSLOCK, state);
    if ((mods & Ctrl) == Ctrl)
        zwp_virtual_keyboard_v1_key(vkbd, time, KEY_LEFTCTRL, state);
    if ((mods & Alt) == Alt)
        zwp_virtual_keyboard_v1_key(vkbd, time, KEY_LEFTALT, state);
    if ((mods & Super) == Super)
        zwp_virtual_keyboard_v1_key(vkbd, time, KEY_LEFTMETA, state);
    if ((mods & AltGr) == AltGr)
        zwp_virtual_keyboard_v1_key(vkbd, time, KEY_RIGHTALT, state);
}

void
kbd_hold_mod(struct kbd *kb, struct key *k, uint32_t time)
{
    kb->mods |= k->code;
    kb->held_mods |= k->code;
    kbd_publish_held(kb->held_mods);
    zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, k->code, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
    kbd_draw_layout(kb);
    kbd_draw_key(kb, k, Press);      /* the popup bubble, for as long as the key is held */
}

void
kbd_unhold_mod(struct kbd *kb, struct key *k, uint32_t time)
{
    if (!(kb->held_mods & k->code))
        return;
    kb->mods &= ~k->code;
    kb->held_mods &= ~k->code;
    kbd_publish_held(kb->held_mods);
    zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, k->code, WL_KEYBOARD_KEY_STATE_RELEASED);
    zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
    kbd_clear_last_popup(kb);        /* the bubble goes with the key */
    kbd_draw_layout(kb);
}

void
kbd_unpress_key(struct kbd *kb, uint32_t time)
{
    bool unlatch_shift, unlatch_ctrl, unlatch_alt, unlatch_super, unlatch_altgr, unlatch_tab, unlatch_fn;
    unlatch_shift = unlatch_ctrl = unlatch_alt = unlatch_super = unlatch_altgr = unlatch_tab = unlatch_fn = false;
    if (kb->last_press) {
        // Shift/Ctrl/Alt are held by a finger: they stay until that finger lifts
        uint8_t latched = kb->mods & ~kb->held_mods;
        unlatch_shift = (latched & Shift) == Shift;
        unlatch_ctrl = (latched & Ctrl) == Ctrl;
        unlatch_alt = (latched & Alt) == Alt;
        unlatch_super = (latched & Super) == Super;
        unlatch_altgr = (latched & AltGr) == AltGr;
        unlatch_fn = kb->fn;

        if (kb->last_press->type == Copy) {
            if (kb->debug) fprintf(stderr, "release copy key (unlatch_shift=%d, mods=%d)\n", unlatch_shift, kb->mods);
            zwp_virtual_keyboard_v1_key(kb->vkbd, time, 127, // COMP key
                                        WL_KEYBOARD_KEY_STATE_RELEASED);
        } else {
            if (kb->debug) fprintf(stderr, "release key %d", kb->last_press->code);
            if ((kb->shift_space_is_tab) && (kb->last_press->code == KEY_SPACE) && (unlatch_shift)) {
                // shift + space is tab
                unlatch_shift = false;
                unlatch_tab = true;
                kb->mods ^= Shift;
                zwp_virtual_keyboard_v1_key(kb->vkbd, time, KEY_TAB,
                                            WL_KEYBOARD_KEY_STATE_RELEASED);
            } else {
                zwp_virtual_keyboard_v1_key(kb->vkbd, time, kb->last_sent,
                                            WL_KEYBOARD_KEY_STATE_RELEASED);
            }
        }

        if (unlatch_shift) {
            if (kb->debug) fprintf(stderr, "unlatch shift");
            kb->mods ^= Shift;
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, Shift, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if (unlatch_ctrl) {
            kb->mods ^= Ctrl;
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, Ctrl, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if (unlatch_alt) {
            kb->mods ^= Alt;
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, Alt, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if (unlatch_super) {
            kb->mods ^= Super;
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, Super, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if (unlatch_altgr) {
            kb->mods ^= AltGr;
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, AltGr, WL_KEYBOARD_KEY_STATE_RELEASED);
        }

        if (unlatch_fn) {
            kb->fn = false;
        }

        if (unlatch_shift||unlatch_ctrl||unlatch_alt||unlatch_super||unlatch_altgr||unlatch_tab) {
            zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
        }

        if (kb->compose >= 2) {
            kb->compose = 0;
            kbd_switch_layout(kb, kb->last_abc_layout, kb->last_abc_index);
        } else if (unlatch_shift||unlatch_ctrl||unlatch_alt||unlatch_super||unlatch_altgr||unlatch_tab||unlatch_fn) {
            kbd_draw_layout(kb);
        } else {
            kbd_draw_key(kb, kb->last_press, Unpress);
        }

        kb->last_press = NULL;
    }
}

void
kbd_release_key(struct kbd *kb, uint32_t time)
{
    kbd_unpress_key(kb, time);
    if (kb->print_intersect && kb->last_swipe) {
        printf("\n");
        // Important so autocompleted words get typed in time
        fflush(stdout);
        kbd_draw_layout(kb);
        kb->last_swipe = NULL;
    }

    kbd_clear_last_popup(kb);
}

void
kbd_motion_key(struct kbd *kb, uint32_t time, uint32_t x, uint32_t y)
{
    struct key *intersect_key;
    intersect_key = kbd_get_key(kb, x, y);

    // Ignore keyboard motion until a new key is reached.
    if (kb->last_press == intersect_key) {
        return;
    }

    // Output intersecting keys
    // (for external 'swiping'-based accelerators).
    if (kb->print_intersect) {
        if (kb->last_press) {
            kbd_unpress_key(kb, time);
            // Redraw last press as a swipe.
            kbd_draw_key(kb, kb->last_swipe, Swipe);
        }

        if (intersect_key && (!kb->last_swipe ||
                              intersect_key->label != kb->last_swipe->label)) {
            kbd_print_key_stdout(kb, intersect_key);
            kb->last_swipe = intersect_key;
            kbd_draw_key(kb, kb->last_swipe, Swipe);
        }
    } else {
        kbd_unpress_key(kb, time);
    }

    kbd_clear_last_popup(kb);
}

void
kbd_press_key(struct kbd *kb, struct key *k, uint32_t time)
{
    if ((kb->compose == 1) && (k->type != Compose) && (k->type != Mod)) {
        if ((k->type == NextLayer) || (k->type == BackLayer) ||
            ((k->type == Code) && (k->code == KEY_SPACE))) {
            kb->compose = 0;
            if (kb->debug)
                fprintf(stderr, "showing layout index\n");
            kbd_switch_layout(kb, &kb->layouts[Index], 0);
            return;
        } else if (k->layout) {
            kb->compose++;
            if (kb->debug)
                fprintf(stderr, "showing compose %d\n", kb->compose);
            kbd_switch_layout(kb, k->layout,
                              kbd_get_layer_index(kb, k->layout));
            return;
        } else {
            return;
        }
    }

    if (k->type == Suggest) {
        ac_pick(kb, k->code, time);
        ac_suggest_update();
        ac_row_redraw(kb);
        return;
    }
    if (ac_on_key(kb, k, time))
        return;

    switch (k->type) {
    case Code:
        if (k->code_mod) {
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, k->code_mod, WL_KEYBOARD_KEY_STATE_PRESSED);
            if (k->reset_mod) {
                zwp_virtual_keyboard_v1_modifiers(kb->vkbd, k->code_mod, 0, 0,
                                                  0);
            } else {
                zwp_virtual_keyboard_v1_modifiers(
                    kb->vkbd, kb->mods ^ k->code_mod, 0, 0, 0);
            }
        } else {
            zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
        }
        kb->last_swipe = kb->last_press = k;
        kb->last_press_offset = time - monotime();
        kbd_draw_key(kb, k, Press);
        if ((kb->shift_space_is_tab) && (k->code == KEY_SPACE) && (kb->mods & Shift)) {
            // shift space is tab
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, Shift, WL_KEYBOARD_KEY_STATE_RELEASED);
            zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods ^ Shift, 0, 0, 0);
            kb->last_sent = KEY_TAB;
            zwp_virtual_keyboard_v1_key(kb->vkbd, time, KEY_TAB,
                                        WL_KEYBOARD_KEY_STATE_PRESSED);
        } else {
            const struct fn_entry *fe = kb->fn ? fn_lookup(k) : NULL;
            uint32_t sent = fe ? fe->to
                               : ((kb->mods & Shift) && k->shift_code ? k->shift_code : k->code);
            if (fe && !fe->to) {             /* a character: the COMP key of a temporary keymap */
                create_and_upload_keymap(kb, kb->layout->keymap_name,
                                         (kb->mods & Shift) ? fe->uni_shift : fe->uni);
                zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
                sent = 127;
            }
            kb->last_sent = sent;
            zwp_virtual_keyboard_v1_key(kb->vkbd, time, sent, WL_KEYBOARD_KEY_STATE_PRESSED);
        }
        if (kb->print || kb->print_intersect)
            kbd_print_key_stdout(kb, k);
        if (kb->compose) {
            if (kb->debug)
                fprintf(stderr, "pressing composed key\n");
            kb->compose++;
        }
        break;
    case FnKey:
        kb->fn = !kb->fn;
        kbd_draw_layout(kb);
        break;
    case Mod:
        if (k->code & HELD_MODS) {
            // Shift/Ctrl/Alt are held: the caller (main.c) lets go with kbd_unhold_mod
            kbd_hold_mod(kb, k, time);
            break;
        }
        kb->mods ^= k->code;
        if (kb->mods & k->code) {
            if (kb->debug)
                fprintf(stderr, "mod pressed\n");
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, k->code, WL_KEYBOARD_KEY_STATE_PRESSED);
        } else {
            if (kb->debug)
                fprintf(stderr, "mod released\n");
            zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, k->code, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if ((k->code == Shift) || (k->code == CapsLock)) {
            kbd_draw_layout(kb);
        } else {
            if (kb->mods & k->code) {
                kbd_draw_key(kb, k, Press);
            } else {
                kbd_draw_key(kb, k, Unpress);
            }
        }
        zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
        break;
    case Layout:
        // switch to the layout determined by the key
        kbd_switch_layout(kb, k->layout, kbd_get_layer_index(kb, k->layout));
        // reset previous layout to default/first so we don't get any weird
        // cycles
        kb->last_abc_index = 0;
        if (kb->landscape) {
            kb->last_abc_layout = &kb->layouts[kb->landscape_layers[0]];
        } else {
            kb->last_abc_layout = &kb->layouts[kb->layers[0]];
        }
        break;
    case Move:
        // main.c handles SIGRTMIN+1 as move (blocked and read from a signalfd)
        kill(getpid(), SIGRTMIN + 1);
        break;
    case Auto:
        ac_set_enabled(!ac.enabled);
        ac_suggest_update();
        kbd_draw_layout(kb);
        break;
    case Hide:
        // main.c handles SIGUSR1 as hide (it is blocked and read from a signalfd)
        kill(getpid(), SIGUSR1);
        break;
    case Compose:
        // switch to the associated layout determined by the *next* keypress
        if (kb->compose == 0) {
            kb->compose = 1;
        } else {
            kb->compose = 0;
        }
        if ((bool)kb->compose) {
            kbd_draw_key(kb, k, Press);
        } else {
            kbd_draw_key(kb, k, Unpress);
        }
        break;
    case NextLayer: //(also handles previous layer when shift modifier is on, or
                    //"first layer" with other modifiers)
        kbd_next_layer(kb, k, false);
        break;
    case BackLayer: // triggered when "Abc" keys are pressed
        // switch to the last active alphabetical layout
        if (kb->last_abc_layout) {
            kb->compose = 0;
            kbd_switch_layout(kb, kb->last_abc_layout, kb->last_abc_index);
            // reset previous layout to default/first so we don't get any weird
            // cycles
            kb->last_abc_index = 0;
            if (kb->landscape) {
                kb->last_abc_layout = &kb->layouts[kb->landscape_layers[0]];
            } else {
                kb->last_abc_layout = &kb->layouts[kb->layers[0]];
            }
        }
        break;
    case Copy:
        // copy code as unicode chr by setting a temporary keymap
        kb->last_swipe = kb->last_press = k;
        kb->last_press_offset = time - monotime();
        kbd_draw_key(kb, k, Press);
        if (kb->mods & Shift) {
            if (kb->debug)
                    fprintf(stderr, "Pressing copy key (with shift)\n");
            create_and_upload_keymap(kb, kb->layout->keymap_name, k->code_mod);
        } else {
            if (kb->debug)
                    fprintf(stderr, "Pressing copy key\n");
            create_and_upload_keymap(kb, kb->layout->keymap_name, k->code);
        }
        zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
        zwp_virtual_keyboard_v1_key(kb->vkbd, time, 127, // COMP key
                                    WL_KEYBOARD_KEY_STATE_PRESSED);
        if (kb->print || kb->print_intersect)
            kbd_print_key_stdout(kb, k);
        break;
    default:
        break;
    }
}

void
kbd_print_key_stdout(struct kbd *kb, struct key *k)
{
    /* Printed keys may slightly differ from the actual output
     * we generally print what is on the key LABEL and only support the normal
     * and shift layers. Other modifiers produce no output (Ctrl,Alt).
     * If a label has more than one character,
     * only the first character is printed,
     * because downpipe programs otherwise have no way of differentiating a swipe
     * from a single keypress.
     * */

    bool handled = true;
    if (k->type == Code) {
        switch (k->code) {
        case KEY_SPACE:
            printf(" ");
            break;
        case KEY_ENTER:
            printf("\n");
            break;
        case KEY_BACKSPACE:
            printf("\b");
            break;
        case KEY_TAB:
            printf("\t");
            break;
        default:
            handled = false;
            break;
        }
    } else if (k->type != Copy) {
        return;
    }

    if (!handled) {
        if ((kb->mods & Shift) || 
            ((kb->mods & CapsLock) & (strlen(k->label) == 1 && isalpha(k->label[0]))))
            kbd_print_first_utf8_char_stdout(k->shift_label);
        else if (!(kb->mods & Ctrl) && !(kb->mods & Alt) && !(kb->mods & Super))
            kbd_print_first_utf8_char_stdout(k->label);
    }
    fflush(stdout);
}

void kbd_print_first_utf8_char_stdout(const char *str) {
    unsigned char c = (unsigned char)str[0];
    int len;

    if ((c & 0x80) == 0) {
        len = 1;
    } else if ((c & 0xE0) == 0xC0) {
        len = 2;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4;
    } else {
        len = 1; // Invalid UTF-8
    }

    for (int i = 0; i < len && str[i] != '\0'; i++) {
        putchar(str[i]);
    }
}

void
kbd_clear_last_popup(struct kbd *kb)
{
    if (kb->last_popup_w && kb->last_popup_h) {
        drw_do_clear(kb->popup_surf, kb->last_popup_x, kb->last_popup_y,
                     kb->last_popup_w, kb->last_popup_h);
        kb->last_popup_w = kb->last_popup_h = 0;
    }
}

void
kbd_draw_key(struct kbd *kb, struct key *k, enum key_draw_type type)
{
    const char *label = ((kb->mods & Shift)||((kb->mods & CapsLock) && 
        strlen(k->label) == 1 && isalpha(k->label[0]))) ? k->shift_label : k->label;
    if (k->type == Suggest) label = ac_label(k->code);
    if (kb->fn) {
        const struct fn_entry *fe = fn_lookup(k);
        if (fe)
            label = fn_label(fe, kb->mods & Shift);
        else if (k->type == Mod && k->code == Alt)
            label = "AGr";
        else if (k->type == Mod && k->code == Super)
            label = "🙂";
    }
    if (kb->debug)
        fprintf(stderr, "Draw key +%d+%d %dx%d -> %s\n", k->x, k->y, k->w, k->h,
                label);
    struct clr_scheme *scheme = &kb->schemes[k->scheme];

    switch (type) {
    case None:
    case Unpress:
        draw_inset(kb->surf, k->x, k->y, k->w, k->h, KBD_KEY_BORDER,
                   scheme->fg, scheme->rounding);
        drw_draw_text(kb->surf, scheme->text, k->x, k->y, k->w, k->h,
                  KBD_KEY_BORDER, label, scheme->font_description);
        break;
    case Press:
        draw_inset(kb->surf, k->x, k->y, k->w, k->h, KBD_KEY_BORDER,
                   kb->show_highlight ? scheme->high : scheme->fg,
                   scheme->rounding);
        drw_draw_text(kb->surf,
                  kb->show_highlight ? scheme->text_press : scheme->text,
                  k->x, k->y, k->w, k->h, KBD_KEY_BORDER, label,
                  scheme->font_description);
        break;
    case Swipe:
        draw_over_inset(kb->surf, k->x, k->y, k->w, k->h, KBD_KEY_BORDER,
                        scheme->swipe, scheme->rounding);
        drw_draw_text(kb->surf, scheme->text_swipe, k->x, k->y, k->w, k->h,
                  KBD_KEY_BORDER, label, scheme->font_description);
        break;
    default:
        drw_draw_text(kb->surf, scheme->text, k->x, k->y, k->w, k->h,
                  KBD_KEY_BORDER, label, scheme->font_description);
    }


    if (kb->show_popup && (type == Press || type == Unpress)) {
        kbd_clear_last_popup(kb);

        kb->last_popup_x = k->x;
        kb->last_popup_y = kb->h + k->y - k->h;
        kb->last_popup_w = k->w;
        kb->last_popup_h = k->h;

        drw_fill_rectangle(kb->popup_surf, scheme->bg, k->x,
                           kb->last_popup_y, k->w, k->h, scheme->rounding);
        draw_inset(kb->popup_surf, k->x, kb->last_popup_y, k->w, k->h,
                   KBD_KEY_BORDER,
                   kb->show_highlight ? scheme->high : scheme->fg,
                   scheme->rounding);
        drw_draw_text(kb->popup_surf,
                      kb->show_highlight ? scheme->text_press : scheme->text,
                      k->x, kb->last_popup_y, k->w, k->h, KBD_KEY_BORDER, label,
                      scheme->font_description);
    }
}

/* redraw the suggestion slots of the layer in view (they change with every key) */
static void
ac_row_redraw(struct kbd *kb)
{
    if (!kb->surf || !kb->layout) return;
    for (struct key *k = kb->layout->keys; k->type != Last; k++)
        if (k->type == Suggest && k->w) kbd_draw_key(kb, k, None);
}

void
kbd_draw_layout(struct kbd *kb)
{
    struct drwsurf *d = kb->surf;
    struct key *next_key = kb->layout->keys;
    if (kb->debug)
        fprintf(stderr, "Draw layout\n");

    if (kb->corner_radius > 0) {
        drw_do_clear(d, 0, 0, kb->w, kb->h);
        drw_fill_rectangle(d, kb->schemes[0].bg, 0, 0, kb->w, kb->h, kb->corner_radius);
    } else {
        drw_fill_rectangle(d, kb->schemes[0].bg, 0, 0, kb->w, kb->h, 0);
    }

    while (next_key->type != Last) {
        if ((next_key->type == Pad) || (next_key->type == EndRow) || next_key->width <= 0) {
            next_key++;
            continue;
        }
        if ((next_key->type == Mod && kb->mods & next_key->code) ||
            (next_key->type == FnKey && kb->fn) ||
            (next_key->type == Mod && next_key->code == Alt && (kb->mods & AltGr)) ||
            (next_key->type == Auto && ac.enabled && ac.loaded) ||
            (next_key->type == Compose && kb->compose)) {
            /* (a lit key here shows a state, latched or held: it is not a key press, so no popup
             * bubble above it; one would be left open when the key lets go) */
            bool popup = kb->show_popup;
            kb->show_popup = false;
            kbd_draw_key(kb, next_key, Press);
            kb->show_popup = popup;
        } else {
            kbd_draw_key(kb, next_key, None);
        }
        next_key++;
    }
}

void
kbd_resize(struct kbd *kb, struct layout *layouts, uint8_t layoutcount)
{
    fprintf(stderr, "Resize %dx%d %f, %d layouts\n", kb->w, kb->h, kb->scale,
            layoutcount);

    drwsurf_resize(kb->surf, kb->w, kb->h, kb->scale);
    drwsurf_resize(kb->popup_surf, kb->w, kb->h * 2, kb->scale);
    for (int i = 0; i < layoutcount; i++) {
        if (kb->debug) {
            if (layouts[i].name)
                fprintf(stderr, "Initialising layout %s, keymap %s\n",
                        layouts[i].name, layouts[i].keymap_name);
            else
                fprintf(stderr, "Initialising unnamed layout %d, keymap %s\n",
                        i, layouts[i].keymap_name);
        }
        kbd_init_layout(&layouts[i], kb->w, kb->h);
    }
    kbd_draw_layout(kb);
}

void
draw_inset(struct drwsurf *ds, uint32_t x, uint32_t y, uint32_t width,
           uint32_t height, uint32_t border, Color color, int rounding)
{
    drw_fill_rectangle(ds, color, x + border, y + border, width - (border * 2),
                       height - (border * 2), rounding);
}
void
draw_over_inset(struct drwsurf *ds, uint32_t x, uint32_t y, uint32_t width,
                uint32_t height, uint32_t border, Color color, int rounding)
{
    drw_over_rectangle(ds, color, x + border, y + border, width - (border * 2),
                       height - (border * 2), rounding);
}

void
create_and_upload_keymap(struct kbd *kb, const char *name, uint32_t comp_unichr)
{
    int keymap_index = -1;
    for (int i = 0; i < NUMKEYMAPS; i++) {
        if (!strcmp(keymap_names[i], name)) {
            keymap_index = i;
        }
    }
    if (keymap_index == -1) {
        fprintf(stderr, "No such keymap defined: %s\n", name);
        exit(9);
    }
    const char *keymap_template = keymaps[keymap_index];
    size_t keymap_size = strlen(keymap_template) + 64;
    char *keymap_str = malloc(keymap_size);
    sprintf(keymap_str, keymap_template, comp_unichr, comp_unichr);
    keymap_size = strlen(keymap_str);
    int keymap_fd = os_create_anonymous_file(keymap_size);
    if (keymap_fd < 0) {
        die("could not create keymap fd\n");
    }
    void *ptr = mmap(NULL, keymap_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     keymap_fd, 0);
    if (ptr == (void *)-1) {
        die("could not map keymap data\n");
    }
    if (kb->vkbd == NULL) {
        die("kb.vkbd = NULL\n");
    }
    strcpy(ptr, keymap_str);
    zwp_virtual_keyboard_v1_keymap(kb->vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                   keymap_fd, keymap_size);
    free((void *)keymap_str);
}

// Get a monotonic millisecond timer.
int64_t
monotime()
{
    struct timespec spec;
    clock_gettime(CLOCK_MONOTONIC, &spec);

    return (spec.tv_sec * 1000 + spec.tv_nsec / 1000000);
}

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

/* The system layout is Dvorak, so the compositor (keybindings!) maps a keycode through
 * Dvorak. The layouts here are written with the natural (QWERTY) keycode of each
 * character, so send the keycode of the physical key that carries that character in
 * Dvorak instead. The latin keymap we upload is the matching Dvorak permutation, so
 * clients that use it see the same character. */
static uint32_t
dvorak_pos(uint32_t code)
{
    static const uint16_t map[][2] = { {KEY_MINUS, KEY_APOSTROPHE}, {KEY_EQUAL, KEY_RIGHTBRACE}, {KEY_Q, KEY_X}, {KEY_W, KEY_COMMA}, {KEY_E, KEY_D}, {KEY_R, KEY_O}, {KEY_T, KEY_K}, {KEY_Y, KEY_T}, {KEY_U, KEY_F}, {KEY_I, KEY_G}, {KEY_O, KEY_S}, {KEY_P, KEY_R}, {KEY_LEFTBRACE, KEY_MINUS}, {KEY_RIGHTBRACE, KEY_EQUAL}, {KEY_A, KEY_A}, {KEY_S, KEY_SEMICOLON}, {KEY_D, KEY_H}, {KEY_F, KEY_Y}, {KEY_G, KEY_U}, {KEY_H, KEY_J}, {KEY_J, KEY_C}, {KEY_K, KEY_V}, {KEY_L, KEY_P}, {KEY_SEMICOLON, KEY_Z}, {KEY_APOSTROPHE, KEY_Q}, {KEY_Z, KEY_SLASH}, {KEY_X, KEY_B}, {KEY_C, KEY_I}, {KEY_V, KEY_DOT}, {KEY_B, KEY_N}, {KEY_N, KEY_L}, {KEY_M, KEY_M}, {KEY_COMMA, KEY_W}, {KEY_DOT, KEY_E}, {KEY_SLASH, KEY_LEFTBRACE} };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i][0] == code)
            return map[i][1];
    return code;
}

// The Fn latch: F keys on the number row, arrows / paging / home / end where keyd's NAV layer
// has them (physical qwerty positions y u i o / h j k l ;), and the keys the old symbols layer
// had that the main layout lacks. Keys are named by the Dvorak character they carry (what
// key->code holds); `to` is a physical keycode, sent as is; `mod` is held around it.
struct fn_entry {
    uint16_t from, to;
    const char *label, *shift_label;
    uint8_t mod;
};

static const struct fn_entry *
fn_lookup(const struct key *k)
{
    static const struct fn_entry map[] = {
        {KEY_1, KEY_F1, "F1", "F1"}, {KEY_2, KEY_F2, "F2", "F2"}, {KEY_3, KEY_F3, "F3", "F3"},
        {KEY_4, KEY_F4, "F4", "F4"}, {KEY_5, KEY_F5, "F5", "F5"}, {KEY_6, KEY_F6, "F6", "F6"},
        {KEY_7, KEY_F7, "F7", "F7"}, {KEY_8, KEY_F8, "F8", "F8"}, {KEY_9, KEY_F9, "F9", "F9"},
        {KEY_0, KEY_F10, "F10", "F10"}, {KEY_LEFTBRACE, KEY_F11, "F11", "F11"},
        {KEY_RIGHTBRACE, KEY_F12, "F12", "F12"},
        {KEY_F, KEY_PAGEUP, "PgUp", "PgUp"}, {KEY_G, KEY_HOME, "Home", "Home"},
        {KEY_C, KEY_UP, "↑", "↑"}, {KEY_R, KEY_END, "End", "End"},
        {KEY_D, KEY_PAGEDOWN, "PgDn", "PgDn"}, {KEY_H, KEY_LEFT, "←", "←"},
        {KEY_T, KEY_DOWN, "↓", "↓"}, {KEY_N, KEY_UP, "↑", "↑"}, {KEY_S, KEY_RIGHT, "→", "→"},
        /* what the old symbols layer had and the main layout does not */
        {KEY_ESC, KEY_GRAVE, "`", "~"},
        {KEY_BACKSPACE, KEY_DELETE, "Del", "Del"},
        {KEY_TAB, KEY_CAPSLOCK, "Caps", "Caps"},
        {KEY_COMMA, KEY_W, "«", "«", AltGr | Shift},   /* KEY_W: dvorak_pos(KEY_COMMA) */
        {KEY_DOT, KEY_E, "»", "»", AltGr | Shift},     /* KEY_E: dvorak_pos(KEY_DOT) */
        {KEY_SLASH, KEY_MENU, "¡", "¿"},
    };
    if (k->type != Code || k->code_mod)
        return NULL;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].from == k->code)
            return &map[i];
    return NULL;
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
                if (kb->last_fn_mod) {
                    zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, kb->last_fn_mod, WL_KEYBOARD_KEY_STATE_RELEASED);
                    zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods, 0, 0, 0);
                    kb->last_fn_mod = 0;
                }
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
                               : dvorak_pos((kb->mods & Shift) && k->shift_code ? k->shift_code : k->code);
            kb->last_sent = sent;
            kb->last_fn_mod = fe ? (fe->mod & ~kb->mods) : 0;  // not one already held
            if (kb->last_fn_mod) {
                zwp_virtual_keyboard_v1_key_mods(kb->vkbd, time, kb->last_fn_mod, WL_KEYBOARD_KEY_STATE_PRESSED);
                zwp_virtual_keyboard_v1_modifiers(kb->vkbd, kb->mods | kb->last_fn_mod, 0, 0, 0);
            }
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
            label = (kb->mods & Shift) ? fe->shift_label : fe->label;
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

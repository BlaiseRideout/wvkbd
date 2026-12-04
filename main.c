#include "proto/virtual-keyboard-unstable-v1-client-protocol.h"
#include "proto/wlr-layer-shell-unstable-v1-client-protocol.h"
#include "proto/xdg-shell-client-protocol.h"
#include "proto/fractional-scale-v1-client-protocol.h"
#include "proto/viewporter-client-protocol.h"
#include "proto/input-method-unstable-v2-protocol.h"
#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <poll.h>
#include <unistd.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <wchar.h>

#include "keyboard.h"
#include "config.h"

/* lazy die macro */
#define die(...)                                                               \
    fprintf(stderr, __VA_ARGS__);                                              \
    exit(1)

/* array size */
#define countof(x) (sizeof(x) / sizeof(*x))

/* client state */
static const char *namespace = "wvkbd";
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_touch *touch;
static struct wl_region *empty_region;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct xdg_wm_base *wm_base;
static struct xdg_surface *popup_xdg_surface;
static struct xdg_popup *popup_xdg_popup;
static struct xdg_positioner *popup_xdg_positioner;
static struct zwp_virtual_keyboard_manager_v1 *vkbd_mgr;
static struct wp_fractional_scale_v1 *wfs_draw_surf;
static struct wp_fractional_scale_manager_v1 *wfs_mgr;
static struct wp_viewport *draw_surf_viewport, *popup_draw_surf_viewport;
static struct wp_viewporter *viewporter;
static struct zwp_input_method_manager_v2 *im_mgr;
static bool popup_xdg_surface_configured;
static bool layer_surface_configured;

static uint32_t available_width, available_height = 0;
static void refresh_available_dimension();

/* drawing */
static struct drw draw_ctx;
static struct drwbuf draw_surf_back_buffer, draw_surf_display_buffer, popup_draw_surf_back_buffer, popup_draw_surf_display_buffer;
static struct drwsurf draw_surf, popup_draw_surf;

/* layer surface parameters */
static uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
static uint32_t anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                         ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                         ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;

/* application state */
static bool run_display = true;
static int cur_x = -1, cur_y = -1;
static bool cur_press = false;
static struct kbd keyboard;
static void release_latched_mods(void);
void zwp_virtual_keyboard_v1_key_mods(struct zwp_virtual_keyboard_v1 *vkbd, uint32_t time,
                                      uint32_t mods, enum wl_keyboard_key_state state);
static uint32_t height, normal_height, landscape_height;
static int rounding = DEFAULT_ROUNDING;
static bool hidden = false;
static bool im_auto = false;

/* --output NAME (or $WVKBD_OUTPUT): show on the wl_output with this name
 * (e.g. eDP-2) instead of letting the compositor pick one */
static char *want_output = NULL;
static bool fixed_edge = false;  /* --fixed: the Move key / SIGRTMIN+1 do nothing */
/* --xkb-layout / --xkb-variant: the session's keyboard layout, which the main layers show and
 * type (NULL: $XKB_DEFAULT_LAYOUT / $XKB_DEFAULT_VARIANT, else us) */
static char *xkb_layout = NULL, *xkb_variant = NULL;
static char *ac_words = NULL, *ac_known = NULL, *ac_state = NULL, *ac_bigrams = NULL; /* autocorrect files */
static bool anchor_top = false; /* --top: dock to the top edge instead of the bottom */
static struct wl_output *target_output = NULL;
static uint32_t target_output_global = 0;
struct out_info { struct wl_output *wl; uint32_t global; };
static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp, const char *mk, const char *md, int32_t tr) {}
static void output_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {}
static void output_done(void *d, struct wl_output *o) {}
static void output_scale(void *d, struct wl_output *o, int32_t f) {}
static void output_description(void *d, struct wl_output *o, const char *desc) {}
static void output_name(void *d, struct wl_output *o, const char *name) {
    struct out_info *oi = d;
    if (want_output && !strcmp(name, want_output)) {
        target_output = oi->wl;
        target_output_global = oi->global;
    }
}
static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done,
    .scale = output_scale, .name = output_name, .description = output_description,
};

static uint32_t custom_width = 0;
static double width_ratio = 1.0;
static enum { DOCK_FULL = 0, DOCK_LEFT = 1, DOCK_RIGHT = 2 } dock_mode = DOCK_FULL;
static uint8_t bg_alpha = 0;
static bool bg_alpha_defined = false;
static int corner_radius = -1;



/* event handler prototypes */
static void wl_pointer_enter(void *data, struct wl_pointer *wl_pointer,
                             uint32_t serial, struct wl_surface *surface,
                             wl_fixed_t surface_x, wl_fixed_t surface_y);
static void wl_pointer_leave(void *data, struct wl_pointer *wl_pointer,
                             uint32_t serial, struct wl_surface *surface);
static void wl_pointer_motion(void *data, struct wl_pointer *wl_pointer,
                              uint32_t time, wl_fixed_t surface_x,
                              wl_fixed_t surface_y);
static void wl_pointer_button(void *data, struct wl_pointer *wl_pointer,
                              uint32_t serial, uint32_t time, uint32_t button,
                              uint32_t state);
static void wl_pointer_axis(void *data, struct wl_pointer *wl_pointer,
                            uint32_t time, uint32_t axis, wl_fixed_t value);

static void wl_touch_down(void *data, struct wl_touch *wl_touch,
                          uint32_t serial, uint32_t time,
                          struct wl_surface *surface, int32_t id, wl_fixed_t x,
                          wl_fixed_t y);
static void wl_touch_up(void *data, struct wl_touch *wl_touch, uint32_t serial,
                        uint32_t time, int32_t id);
static void wl_touch_motion(void *data, struct wl_touch *wl_touch,
                            uint32_t time, int32_t id, wl_fixed_t x,
                            wl_fixed_t y);
static void wl_touch_frame(void *data, struct wl_touch *wl_touch);
static void wl_touch_cancel(void *data, struct wl_touch *wl_touch);
static void wl_touch_shape(void *data, struct wl_touch *wl_touch, int32_t id,
                           wl_fixed_t major, wl_fixed_t minor);
static void wl_touch_orientation(void *data, struct wl_touch *wl_touch,
                                 int32_t id, wl_fixed_t orientation);

static void seat_handle_capabilities(void *data, struct wl_seat *wl_seat,
                                     enum wl_seat_capability caps);
static void seat_handle_name(void *data, struct wl_seat *wl_seat,
                             const char *name);

static void handle_global(void *data, struct wl_registry *registry,
                          uint32_t name, const char *interface,
                          uint32_t version);
static void handle_global_remove(void *data, struct wl_registry *registry,
                                 uint32_t name);

static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *surface,
                                    uint32_t serial, uint32_t w, uint32_t h);
static void layer_surface_closed(void *data,
                                 struct zwlr_layer_surface_v1 *surface);
static void im_activate(void *data, struct zwp_input_method_v2 *zwp_input_method_v2);
static void im_deactivate(void *data, struct zwp_input_method_v2 *zwp_input_method_v2);
static void im_surrounding_text(void *data, struct zwp_input_method_v2 *zwp_input_method_v2,
                                const char *text, uint32_t cursor, uint32_t anchor);
static void im_text_change_cause(void *data, struct zwp_input_method_v2 *zwp_input_method_v2,
                                 uint32_t cause);
static void im_content_type(void *data, struct zwp_input_method_v2 *zwp_input_method_v2,
                            uint32_t hint, uint32_t purpose);
static void im_done(void *data, struct zwp_input_method_v2 *zwp_input_method_v2);
static void im_unavailable(void *data, struct zwp_input_method_v2 *zwp_input_method_v2);
static void redimension_keyboard();
static void show();
static void hide();

/* event handlers */
static const struct zwp_input_method_v2_listener input_method_listener = {
    .activate = im_activate,
    .deactivate = im_deactivate,
    .surrounding_text = im_surrounding_text,
    .text_change_cause = im_text_change_cause,
    .content_type = im_content_type,
    .done = im_done,
    .unavailable = im_unavailable,
};

static const struct wl_pointer_listener pointer_listener = {
    .enter = wl_pointer_enter,
    .leave = wl_pointer_leave,
    .motion = wl_pointer_motion,
    .button = wl_pointer_button,
    .axis = wl_pointer_axis,
};

static const struct wl_touch_listener touch_listener = {
    .down = wl_touch_down,
    .up = wl_touch_up,
    .motion = wl_touch_motion,
    .frame = wl_touch_frame,
    .cancel = wl_touch_cancel,
    .shape = wl_touch_shape,
    .orientation = wl_touch_orientation,
};

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_handle_capabilities,
    .name = seat_handle_name,
};

void
wl_surface_enter(void *data, struct wl_surface *wl_surface,
                 struct wl_output *wl_output)
{
}

void
wl_surface_leave(void *data, struct wl_surface *wl_surface,
                 struct wl_output *wl_output) {
}

void
wl_preferred_buffer_scale(void *data, struct wl_surface *wl_surface,
                          int scale) {
    keyboard.preferred_scale = scale;
}

void
wl_preferred_buffer_transform(void *data, struct wl_surface *wl_surface,
                              uint32_t transform) {
}

static const struct wl_surface_listener surface_listener = {
    .enter = wl_surface_enter,
    .leave = wl_surface_leave,
    .preferred_buffer_scale = wl_preferred_buffer_scale,
    .preferred_buffer_transform = wl_preferred_buffer_transform,
};

static const struct wl_registry_listener registry_listener = {
    .global = handle_global,
    .global_remove = handle_global_remove,
};

void
initiate_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                   uint32_t serial, uint32_t w, uint32_t h)
{
    available_width = w;
    available_height = h;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
}

void
initiate_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
}

static const struct zwlr_layer_surface_v1_listener initiate_listener = {
    .configure = initiate_configure,
    .closed = initiate_closed,
};

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

/* configuration, allows nested code to access above variables */

char *
estrdup(const char *s)
{
    char *p;

    if (!(p = strdup(s))) {
        fprintf(stderr, "strdup:");
        exit(6);
    }

    return p;
}

/* Touch bookkeeping. Shift/Ctrl/Alt are held by a finger, so several touches matter: each held
 * modifier remembers the touch (id; -1 is the pointer) that holds it, and the typed key
 * remembers its own, so lifting or moving one finger does not release another's key. */
#define MAX_HELD 4
static struct { int32_t id; struct key *key; } held_touch[MAX_HELD];
static int32_t key_touch = -1000;
/* The fingers on the keyboard, by touch id. A plain counter drifted: an up that never comes (the
 * surface was re-created or hidden under the finger, a down dropped before the surface was
 * configured) left it above zero for good, and then "no finger left: release stuck keys" never ran. */
#define MAX_TOUCH 16
static int32_t touch_ids[MAX_TOUCH];
static int touches_down = 0;   /* how many of touch_ids are in use */

static bool
touch_known(int32_t id)
{
    for (int i = 0; i < touches_down; i++)
        if (touch_ids[i] == id) return true;
    return false;
}

static void
touch_forget(int32_t id)
{
    for (int i = 0; i < touches_down; i++)
        if (touch_ids[i] == id) {
            touch_ids[i] = touch_ids[--touches_down];
            return;
        }
}

/* a line in $XDG_RUNTIME_DIR/yoga-osk-stuck.log: what the touch handling did that it normally does not */
static void
osk_log(const char *what, int n)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[256];
    snprintf(path, sizeof path, "%s/yoga-osk-stuck.log", dir ? dir : "/tmp");
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%ld %s %d\n", (long)time(NULL), what, n);
        fclose(f);
    }
}

static void
touch_press(int32_t id, struct key *k, uint32_t time)
{
    k = kbd_fn_remap(&keyboard, k);
    if (!k) {
        osk_log("touch down ignored: surface not configured", layer_surface_configured * 2 + popup_xdg_surface_configured);
        return;
    }
    if (k->type == Mod && (k->code & HELD_MODS)) {
        for (int i = 0; i < MAX_HELD; i++) {
            if (!held_touch[i].key) {
                held_touch[i].id = id;
                held_touch[i].key = k;
                kbd_press_key(&keyboard, k, time);
                return;
            }
        }
        return;
    }
    key_touch = id;
    kbd_press_key(&keyboard, k, time);
}

static void
touch_release(int32_t id, uint32_t time)
{
    for (int i = 0; i < MAX_HELD; i++) {
        if (held_touch[i].key && held_touch[i].id == id) {
            kbd_unhold_mod(&keyboard, held_touch[i].key, time);
            held_touch[i].key = NULL;
            return;
        }
    }
    if (id == key_touch) {
        key_touch = -1000;
        kbd_release_key(&keyboard, time);
    }
}

void
wl_touch_down(void *data, struct wl_touch *wl_touch, uint32_t serial,
              uint32_t time, struct wl_surface *surface, int32_t id,
              wl_fixed_t x, wl_fixed_t y)
{
    if(!layer_surface_configured || !popup_xdg_surface_configured) {
        return;
    }

    struct key *next_key;
    uint32_t touch_x, touch_y;

    touch_x = wl_fixed_to_int(x);
    touch_y = wl_fixed_to_int(y);

    if (touch_known(id)) {
        /* the compositor reuses a finished touch's id: this one's up was lost. Whatever that
         * finger held (a Shift, Ctrl or Alt) is let go now instead of staying down. */
        osk_log("touch down on an id whose up was lost:", id);
        touch_release(id, time);
        touch_forget(id);
    }
    if (touches_down < MAX_TOUCH) touch_ids[touches_down++] = id;
    kbd_unpress_key(&keyboard, time);

    next_key = kbd_get_key(&keyboard, touch_x, touch_y);
    if (next_key) {
        touch_press(id, next_key, time);
    } else if (keyboard.compose) {
        keyboard.compose = 0;
        kbd_switch_layout(&keyboard, keyboard.prevlayout,
                          keyboard.last_abc_index);
    }
}

void
wl_touch_up(void *data, struct wl_touch *wl_touch, uint32_t serial,
            uint32_t time, int32_t id)
{
    if(!layer_surface_configured || !popup_xdg_surface_configured) {
        return;
    }

    touch_release(id, time);
    touch_forget(id);
    if (touches_down == 0) {
        /* no finger left: no typed key may still be down */
        kbd_release_stuck(time);
    }
}

void
wl_touch_motion(void *data, struct wl_touch *wl_touch, uint32_t time,
                int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    if(!layer_surface_configured || !popup_xdg_surface_configured) {
        return;
    }

    uint32_t touch_x, touch_y;

    touch_x = wl_fixed_to_int(x);
    touch_y = wl_fixed_to_int(y);

    if (id == key_touch) {
        kbd_motion_key(&keyboard, time, touch_x, touch_y);
    }
}

void
wl_touch_frame(void *data, struct wl_touch *wl_touch)
{
}

void
wl_touch_cancel(void *data, struct wl_touch *wl_touch)
{
    // the compositor took the touches (a gesture): nothing may stay held
    uint32_t time = (uint32_t) (monotime() + keyboard.last_press_offset);
    osk_log("touch cancelled by the compositor, fingers down:", touches_down);
    touches_down = 0;
    kbd_unpress_key(&keyboard, time);
    kbd_release_stuck(time);
    release_latched_mods();
    if (layer_surface_configured && popup_xdg_surface_configured) {
        kbd_draw_layout(&keyboard);
    }
}

void
wl_touch_shape(void *data, struct wl_touch *wl_touch, int32_t id,
               wl_fixed_t major, wl_fixed_t minor)
{
}

void
wl_touch_orientation(void *data, struct wl_touch *wl_touch, int32_t id,
                     wl_fixed_t orientation)
{
}

void
wl_pointer_enter(void *data, struct wl_pointer *wl_pointer, uint32_t serial,
                 struct wl_surface *surface, wl_fixed_t surface_x,
                 wl_fixed_t surface_y)
{
}

void
wl_pointer_leave(void *data, struct wl_pointer *wl_pointer, uint32_t serial,
                 struct wl_surface *surface)
{
    cur_x = cur_y = -1;
}

void
wl_pointer_motion(void *data, struct wl_pointer *wl_pointer, uint32_t time,
                  wl_fixed_t surface_x, wl_fixed_t surface_y)
{
    if(!layer_surface_configured || !popup_xdg_surface_configured) {
        return;
    }

    cur_x = wl_fixed_to_int(surface_x);
    cur_y = wl_fixed_to_int(surface_y);

    if (cur_press) {
        kbd_motion_key(&keyboard, time, cur_x, cur_y);
    }
}

void
wl_pointer_button(void *data, struct wl_pointer *wl_pointer, uint32_t serial,
                  uint32_t time, uint32_t button, uint32_t state)
{
    if(!layer_surface_configured || !popup_xdg_surface_configured) {
        return;
    }

    struct key *next_key;
    cur_press = state == WL_POINTER_BUTTON_STATE_PRESSED;

    if (cur_press) {
        kbd_unpress_key(&keyboard, time);
    } else {
        touch_release(-1, time);
    }

    if (cur_press && cur_x >= 0 && cur_y >= 0) {
        next_key = kbd_get_key(&keyboard, cur_x, cur_y);
        if (next_key) {
            touch_press(-1, next_key, time);
        } else if (keyboard.compose) {
            keyboard.compose = 0;
            kbd_switch_layout(&keyboard, keyboard.prevlayout,
                              keyboard.last_abc_index);
        }
    }
}

void
wl_pointer_axis(void *data, struct wl_pointer *wl_pointer, uint32_t time,
                uint32_t axis, wl_fixed_t value)
{
    if(!layer_surface_configured || !popup_xdg_surface_configured) {
        return;
    }

    kbd_next_layer(&keyboard, NULL, (value >= 0));
}

void
seat_handle_capabilities(void *data, struct wl_seat *wl_seat,
                         enum wl_seat_capability caps)
{
    if ((caps & WL_SEAT_CAPABILITY_POINTER)) {
        if (pointer == NULL) {
            pointer = wl_seat_get_pointer(wl_seat);
            wl_pointer_add_listener(pointer, &pointer_listener, NULL);
        }
    } else {
        if (pointer != NULL) {
            wl_pointer_destroy(pointer);
            pointer = NULL;
        }
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH)) {
        if (touch == NULL) {
            touch = wl_seat_get_touch(wl_seat);
            wl_touch_add_listener(touch, &touch_listener, NULL);
        }
    } else {
        if (touch != NULL) {
            wl_touch_destroy(touch);
            touch = NULL;
        }
    }
}

void
seat_handle_name(void *data, struct wl_seat *wl_seat, const char *name)
{
}

static void
xdg_wm_base_ping(void *data, struct xdg_wm_base *xdg_wm_base, uint32_t serial)
{
    xdg_wm_base_pong(xdg_wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
    .ping = xdg_wm_base_ping,
};

void
handle_global(void *data, struct wl_registry *registry, uint32_t name,
              const char *interface, uint32_t version)
{
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        compositor =
            wl_registry_bind(registry, name, &wl_compositor_interface, 6);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        draw_ctx.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        layer_shell =
            wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &xdg_wm_base_listener, NULL);
    } else if (strcmp(interface,
                      wp_fractional_scale_manager_v1_interface.name) == 0) {
        wfs_mgr = wl_registry_bind(
            registry, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        viewporter =
            wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
    } else if (strcmp(interface,
                      zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        vkbd_mgr = wl_registry_bind(
            registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    } else if (im_auto && strcmp(interface, zwp_input_method_manager_v2_interface.name) == 0) {
        im_mgr = wl_registry_bind(registry, name, &zwp_input_method_manager_v2_interface, 1);
    } else if (want_output && !strcmp(interface, wl_output_interface.name) && version >= 4) {
        struct out_info *oi = malloc(sizeof(*oi));
        oi->global = name;
        oi->wl = wl_registry_bind(registry, name, &wl_output_interface, 4);
        wl_output_add_listener(oi->wl, &output_listener, oi);
    }
}

void
handle_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    if (target_output && name == target_output_global)
        target_output = NULL;
}

static void
xdg_popup_surface_configure(void *data, struct xdg_surface *xdg_surface,
                            uint32_t serial)
{
    xdg_surface_ack_configure(xdg_surface, serial);
    popup_xdg_surface_configured = true;
    drwsurf_attach(&popup_draw_surf);
}

static const struct xdg_surface_listener xdg_popup_surface_listener = {
    .configure = xdg_popup_surface_configure,
};

static void
xdg_popup_configure(void *data, struct xdg_popup *xdg_popup, int32_t x,
                    int32_t y, int32_t width, int32_t height)
{
}

static void
xdg_popup_done(void *data, struct xdg_popup *xdg_popup)
{
}

static const struct xdg_popup_listener xdg_popup_listener = {
    .configure = xdg_popup_configure,
    .popup_done = xdg_popup_done,
};

static void
wp_fractional_scale_preferred_scale(
    void *data, struct wp_fractional_scale_v1 *wp_fractional_scale_v1,
    uint32_t scale)
{
    keyboard.preferred_fractional_scale = (double)scale / 120;
}

static const struct wp_fractional_scale_v1_listener
    wp_fractional_scale_listener = {
        .preferred_scale = wp_fractional_scale_preferred_scale,
};

void
im_activate(void *data, struct zwp_input_method_v2 *zwp_input_method_v2)
{
    show();
}

void
im_deactivate(void *data, struct zwp_input_method_v2 *zwp_input_method_v2)
{
    hide();
}

void
im_surrounding_text(void *data, struct zwp_input_method_v2 *zwp_input_method_v2,
                    const char *text, uint32_t cursor, uint32_t anchor)
{
}

void im_text_change_cause(void *data, struct zwp_input_method_v2 *zwp_input_method_v2,
                          uint32_t cause)
{
}

void im_content_type(void *data, struct zwp_input_method_v2 *zwp_input_method_v2,
                     uint32_t hint, uint32_t purpose)
{
}

void
im_done(void *data, struct zwp_input_method_v2 *zwp_input_method_v2)
{
}

void
im_unavailable(void *data, struct zwp_input_method_v2 *zwp_input_method_v2)
{
}

void
redimension_keyboard()
{
    keyboard.landscape = available_width > available_height;

    enum layout_id layer;
    if (keyboard.landscape) {
        layer = keyboard.landscape_layers[0];
        height = landscape_height;
    } else {
        layer = keyboard.layers[0];
        height = normal_height;
    }

    if (custom_width > 0) {
        keyboard.w = custom_width;
    } else if (dock_mode != DOCK_FULL) {
        keyboard.w = (uint32_t)((double)available_width * width_ratio);
    } else {
        keyboard.w = available_width;
    }
    keyboard.h = height;
    keyboard.layout = &keyboard.layouts[layer];
    keyboard.layer_index = 0;
    keyboard.prevlayout = keyboard.layout;
    keyboard.last_abc_layout = keyboard.layout;
    keyboard.last_abc_index = 0;
}

void
layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                        uint32_t serial, uint32_t w, uint32_t h)
{
    // Swallow events for old/destroyed surface
    if (surface != layer_surface) {
        zwlr_layer_surface_v1_ack_configure(surface, serial);
        return;
    };

    // Not what we expected, or redimension, refresh and restart
    if (keyboard.w != w || keyboard.h != h) {
        zwlr_layer_surface_v1_ack_configure(surface, serial);
        hide();
        show();
        return;
    };

    // Swallow useless events
    if (layer_surface_configured) {
        return;
    };
    layer_surface_configured = true;

    double scale = keyboard.preferred_scale;
    if (keyboard.preferred_fractional_scale) {
        scale = keyboard.preferred_fractional_scale;
    }

    keyboard.scale = scale;
    hidden = false;

    if (wfs_mgr && viewporter) {
        wp_viewport_set_destination(draw_surf_viewport, keyboard.w,
                                    keyboard.h);
    } else {
        wl_surface_set_buffer_scale(draw_surf.surf, keyboard.scale);
    }

    popup_draw_surf.surf = wl_compositor_create_surface(compositor);

    xdg_positioner_set_size(popup_xdg_positioner, w, h * 2);
    xdg_positioner_set_anchor_rect(popup_xdg_positioner, 0, -h, w, h * 2);

    wl_surface_set_input_region(popup_draw_surf.surf, empty_region);
    popup_xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, popup_draw_surf.surf);
    popup_xdg_surface_configured = false;
    xdg_surface_add_listener(popup_xdg_surface, &xdg_popup_surface_listener, NULL);
    popup_xdg_popup = xdg_surface_get_popup(popup_xdg_surface, NULL, popup_xdg_positioner);
    xdg_popup_add_listener(popup_xdg_popup, &xdg_popup_listener, NULL);
    zwlr_layer_surface_v1_get_popup(layer_surface, popup_xdg_popup);

    if (wfs_mgr && viewporter) {
        popup_draw_surf_viewport = wp_viewporter_get_viewport(viewporter, popup_draw_surf.surf);
        wp_viewport_set_destination(popup_draw_surf_viewport, keyboard.w, keyboard.h * 2);
    } else {
        wl_surface_set_buffer_scale(popup_draw_surf.surf, keyboard.scale);
    }

    wl_surface_commit(popup_draw_surf.surf);

    zwlr_layer_surface_v1_ack_configure(surface, serial);

    kbd_resize(&keyboard, layouts, NumLayouts);
    drwsurf_attach(&draw_surf);
}

void
layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    release_latched_mods();
    zwlr_layer_surface_v1_destroy(surface);
    wl_surface_destroy(draw_surf.surf);
    run_display = false;
}

void
usage(char *argv0)
{
    fprintf(stderr,
            "usage: %s [-hov] [-H height] [-L landscape height] [-fn font] [-l "
            "layers]\n",
            argv0);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -D          - Enable debug\n");
    fprintf(stderr, "  -o          - Print pressed keys to standard output\n");
    fprintf(stderr,
            "  -O          - Print intersected keys to standard output\n");
    fprintf(stderr, "  -H [int]    - Height in pixels\n");
    fprintf(stderr, "  -L [int]    - Landscape height in pixels\n");
    fprintf(stderr, "  -R [int]    - Rounding radius in pixels\n");
    fprintf(stderr, "  --fn [font] - Set font (e.g: DejaVu Sans 20)\n");
    fprintf(stderr, "  --hidden    - Start hidden (send SIGUSR2 to show)\n");
    fprintf(stderr, "  --fixed     - Keep the edge: ignore the Move key / SIGRTMIN+1\n");
    fprintf(stderr, "  --top       - Dock to the top edge of the output (default: bottom)\n");
    fprintf(stderr, "  --words FILE - Autocorrect dictionary, one word per line, most frequent first\n");
    fprintf(stderr, "  --bigrams FILE - Word pair counts (\"a b n\" lines) that weight corrections by the previous word\n");
    fprintf(stderr, "  --known FILE - Words autocorrect leaves alone (undone corrections are added)\n");
    fprintf(stderr, "  --ac-state FILE - Autocorrect on/off state (SIGRTMIN+2 re-reads it)\n");
    fprintf(stderr, "  --xkb-layout L, --xkb-variant V - The session's xkb layout (e.g. us and dvorak), which\n"
                    "      the main layers show and type; default $XKB_DEFAULT_LAYOUT/VARIANT, else us\n");
    fprintf(stderr, "  --output NAME - Show on this output (e.g. eDP-2); also $WVKBD_OUTPUT\n");
    fprintf(stderr, "  --no-popup             - Disable the key-press popup\n");
    fprintf(stderr, "  --no-highlight         - Don't highlight a key while pressed\n");
    fprintf(stderr, "  --no-feedback          - Disable all key-press feedback "
                    "(--no-popup and --no-highlight)\n");
    fprintf(
        stderr,
        "  --alpha [int]          - Set alpha value for all colors [0-255]\n");
    fprintf(stderr, "  --auto                 - Automatically toggle visibility based on focus\n");
    fprintf(stderr, "  --bg [rrggbb|aa]       - Set color of background\n");
    fprintf(stderr, "  --fg [rrggbb|aa]       - Set color of keys\n");
    fprintf(stderr, "  --fg-sp [rrggbb|aa]    - Set color of special keys\n");
    fprintf(stderr, "  --press [rrggbb|aa]    - Set color of pressed keys\n");
    fprintf(stderr,
            "  --press-sp [rrggbb|aa] - Set color of pressed special keys\n");
    fprintf(stderr, "  --swipe [rrggbb|aa]    - Set color of swiped keys\n");
    fprintf(stderr,
            "  --swipe-sp [rrggbb|aa] - Set color of swiped special keys\n");
    fprintf(stderr, "  --text [rrggbb|aa]     - Set color of text on keys\n");
    fprintf(stderr,
            "  --text-sp [rrggbb|aa]  - Set color of text on special keys\n");
    fprintf(stderr,
            "  --text-press [rrggbb|aa]    - Set color of text on pressed keys\n");
    fprintf(stderr,
            "  --text-press-sp [rrggbb|aa] - Set color of text on pressed special keys\n");
    fprintf(stderr,
            "  --text-swipe [rrggbb|aa]    - Set color of text on swiped keys\n");
    fprintf(stderr,
            "  --text-swipe-sp [rrggbb|aa] - Set color of text on swiped special keys\n");
    fprintf(stderr,
            "  --list-layers      - Print the list of available layers\n");
    fprintf(stderr,
            "  -l                 - Comma separated list of layers\n");
    fprintf(stderr, "  --landscape-layers - Comma separated list of "
                    "landscape layers\n");
    fprintf(stderr, "  --dock [left|right|full] - Dock keyboard to left or right edge\n");
    fprintf(stderr, "  --ratio [0.3-1.0]        - Screen width ratio for docked keyboard\n");
    fprintf(stderr, "  --width [pixels]         - Custom fixed width in pixels\n");
    fprintf(stderr, "  --corner-radius [pixels] - Corner radius of keyboard window\n");
    fprintf(stderr, "  --bg-alpha [0-255]       - Independent opacity for keyboard baseplate\n");
    fprintf(stderr, "  --double-space-period    - Double tap space to insert period and space\n");
    fprintf(stderr, "  --non-exclusive    - Allow the keyboard to overlap "
                    "windows. Do not request an exclusive zone from the "
                    "compositor\n");
    fprintf(stderr, "  --wayland-layer [background|bottom|top|overlay]"
                    " - Wayland layer shell z index\n");
}

void
list_layers()
{
    int i;
    for (i = 0; i < NumLayouts - 1; i++) {
        if (layouts[i].name) {
            puts(layouts[i].name);
        }
    }
}

// Let go of every latched modifier: the key-up for each modifier key that is held down
// (a latched Shift is KEY_LEFTSHIFT pressed and kept pressed), then an empty modifier state.
// Used when the keyboard goes away by any road: hide, the compositor closing our surface,
// SIGTERM/SIGINT/SIGHUP, a normal exit. Without the key-up the compositor can keep the
// modifier down for the whole session, with nothing on screen to show or clear it.
static void
release_latched_mods(void)
{
    keyboard.fn = false;
    keyboard.held_mods = 0;
    kbd_publish_held(0);
    for (int i = 0; i < MAX_HELD; i++) {
        held_touch[i].key = NULL;
    }
    key_touch = -1000;
    if (!keyboard.mods || !keyboard.vkbd) {
        return;
    }
    uint32_t time = (uint32_t) (monotime() + keyboard.last_press_offset);
    zwp_virtual_keyboard_v1_key_mods(keyboard.vkbd, time, keyboard.mods,
                                     WL_KEYBOARD_KEY_STATE_RELEASED);
    keyboard.mods = 0;
    zwp_virtual_keyboard_v1_modifiers(keyboard.vkbd, 0, 0, 0, 0);
    wl_display_flush(display);
}

void
hide()
{
    if (!layer_surface) {
        return;
    }

    // Ensure active keys are released, so they're not repeated infinitely.
    uint32_t time = (uint32_t) (monotime() + keyboard.last_press_offset);
    kbd_unpress_key(&keyboard, time);
    kbd_release_stuck(time);
    touches_down = 0;     // the surface goes: no up will come for a finger still on it
    kbd_autocorrect_reset();

    // A latched modifier (Shift tapped, then the keyboard put away: docking the physical
    // keyboard while this one was up does exactly that) would stay down for the whole
    // session, with nothing on screen to show or clear it, and it silently broke every
    // hyprgrass gesture (they bind with no modifier). Release them when the keyboard goes.
    release_latched_mods();

    if (wfs_draw_surf) {
        wp_fractional_scale_v1_destroy(wfs_draw_surf);
        wfs_draw_surf = NULL;
    }
    if (draw_surf_viewport) {
        wp_viewport_destroy(draw_surf_viewport);
        draw_surf_viewport = NULL;
    }
    if (popup_xdg_popup) {
        xdg_popup_destroy(popup_xdg_popup);
        popup_xdg_popup = NULL;
    }
    if (popup_xdg_surface) {
        xdg_surface_destroy(popup_xdg_surface);
        popup_xdg_surface = NULL;
    }
    if (popup_draw_surf.surf) {
        wl_surface_destroy(popup_draw_surf.surf);
        popup_draw_surf.surf = NULL;
    }

    zwlr_layer_surface_v1_destroy(layer_surface);
    layer_surface = NULL;
    layer_surface_configured = false;

    // Cancel pending frame callback before destroying surface
    if (draw_surf.frame_cb) {
        wl_callback_destroy(draw_surf.frame_cb);
        draw_surf.frame_cb = NULL;
    }
    if (popup_draw_surf.frame_cb) {
        wl_callback_destroy(popup_draw_surf.frame_cb);
        popup_draw_surf.frame_cb = NULL;
    }

    wl_surface_destroy(draw_surf.surf);
    draw_surf.attached = false;

    hidden = true;
}

void
show()
{
    if (layer_surface) {
        return;
    }

    refresh_available_dimension();
    redimension_keyboard();

    draw_surf.surf = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(
        draw_surf.surf, &surface_listener, NULL);
    if (wfs_mgr && viewporter) {
        wfs_draw_surf = wp_fractional_scale_manager_v1_get_fractional_scale(
            wfs_mgr, draw_surf.surf);
        wp_fractional_scale_v1_add_listener(
            wfs_draw_surf, &wp_fractional_scale_listener, NULL);
        draw_surf_viewport =
            wp_viewporter_get_viewport(viewporter, draw_surf.surf);
    }

    struct wl_output *current_output_data = target_output;

    layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell, draw_surf.surf, current_output_data, layer, namespace);

    anchor = anchor_top ? ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
                        : ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    uint32_t req_w = 0;
    if (dock_mode == DOCK_LEFT) {
        anchor |= ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        req_w = keyboard.w;
    } else if (dock_mode == DOCK_RIGHT) {
        anchor |= ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        req_w = keyboard.w;
    } else {
        anchor |= ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        req_w = 0;
    }
    zwlr_layer_surface_v1_set_size(layer_surface, req_w, height);
    zwlr_layer_surface_v1_set_anchor(layer_surface, anchor);
    if (keyboard.exclusive) {
        zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, height);
    }
    zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, false);
    zwlr_layer_surface_v1_add_listener(layer_surface, &layer_surface_listener,
                                       NULL);
    wl_surface_commit(draw_surf.surf);
}

void
toggle_visibility()
{
    if (hidden)
        show();
    else
        hide();
}

void
pipewarn()
{
    fprintf(stderr, "wvkbd: cannot pipe data out.\n");
}

void
set_kbd_colors(uint8_t *bgra, char *hex)
{
    // bg, fg, text, high, swipe
    int length = strlen(hex);
    if (length == 6 || length == 8) {
        char subhex[3] = { 0 };
        memcpy(subhex, hex, 2);
        bgra[2] = (int)strtol(subhex, NULL, 16);
        memcpy(subhex, hex + 2, 2);
        bgra[1] = (int)strtol(subhex, NULL, 16);
        memcpy(subhex, hex + 4, 2);
        bgra[0] = (int)strtol(subhex, NULL, 16);
        if (length == 8) {
            memcpy(subhex, hex + 6, 2);
            bgra[3] = (int)strtol(subhex, NULL, 16);
        }
    }
}

void
refresh_available_dimension()
{
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    struct zwlr_layer_surface_v1 *layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell, surface, target_output, layer, namespace);
    zwlr_layer_surface_v1_set_anchor(layer_surface,
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_add_listener(layer_surface, &initiate_listener, NULL);
    wl_surface_commit(surface);
    wl_display_roundtrip(display);
    zwlr_layer_surface_v1_destroy(layer_surface);
    wl_surface_destroy(surface);
    wl_display_roundtrip(display);
}

int
main(int argc, char **argv)
{
    /* parse command line arguments */
    char *layer_names_list = NULL, *landscape_layer_names_list = NULL;
    char *fc_font_pattern = NULL;
    height = landscape_height = KBD_PIXEL_LANDSCAPE_HEIGHT;
    normal_height = KBD_PIXEL_HEIGHT;

    char *tmp;
    if ((tmp = getenv("WVKBD_LAYERS")))
        layer_names_list = estrdup(tmp);
    if ((tmp = getenv("WVKBD_LANDSCAPE_LAYERS")))
        landscape_layer_names_list = estrdup(tmp);
    if ((tmp = getenv("WVKBD_HEIGHT")))
        normal_height = atoi(tmp);
    if ((tmp = getenv("WVKBD_LANDSCAPE_HEIGHT")))
        landscape_height = atoi(tmp);

    /* keyboard settings */
    keyboard.layers = (enum layout_id *)&layers;
    keyboard.landscape_layers = (enum layout_id *)&landscape_layers;
    keyboard.schemes = schemes;
    keyboard.landscape = true;
    keyboard.layer_index = 0;
    keyboard.preferred_scale = 1;
    keyboard.preferred_fractional_scale = 0;
    keyboard.exclusive = true;
    keyboard.corner_radius = 0;
    keyboard.show_popup = true;
    keyboard.show_highlight = true;

    uint8_t alpha = 0;
    bool alpha_defined = false;

    int i;
    for (i = 1; argv[i]; i++) {
        if ((!strcmp(argv[i], "-v")) || (!strcmp(argv[i], "--version"))) {
            printf("wvkbd-%s\n", VERSION);
            exit(0);
        } else if ((!strcmp(argv[i], "-h")) || (!strcmp(argv[i], "--help"))) {
            usage(argv[0]);
            exit(0);
        } else if (!strcmp(argv[i], "-l")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            if (layer_names_list)
                free(layer_names_list);
            layer_names_list = estrdup(argv[++i]);
        } else if ((!strcmp(argv[i], "-landscape-layers")) ||
                   (!strcmp(argv[i], "--landscape-layers"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            if (landscape_layer_names_list)
                free(landscape_layer_names_list);
            landscape_layer_names_list = estrdup(argv[++i]);
        } else if ((!strcmp(argv[i], "-bg")) || (!strcmp(argv[i], "--bg"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].bg.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-alpha")) ||
                   (!strcmp(argv[i], "--alpha"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            alpha = atoi(argv[++i]);
            alpha_defined = true;
        } else if (!strcmp(argv[i], "--bg-alpha")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            bg_alpha = atoi(argv[++i]);
            bg_alpha_defined = true;
        } else if ((!strcmp(argv[i], "-fg")) || (!strcmp(argv[i], "--fg"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].fg.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-fg-sp")) ||
                   (!strcmp(argv[i], "--fg-sp"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[1].fg.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-press")) ||
                   (!strcmp(argv[i], "--press"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].high.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-press-sp")) ||
                   (!strcmp(argv[i], "--press-sp"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[1].high.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-swipe")) ||
                   (!strcmp(argv[i], "--swipe"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].swipe.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-swipe-sp")) ||
                   (!strcmp(argv[i], "--swipe-sp"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[1].swipe.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-text")) ||
                   (!strcmp(argv[i], "--text"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].text.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-text-sp")) ||
                   (!strcmp(argv[i], "--text-sp"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[1].text.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-text-press")) ||
                   (!strcmp(argv[i], "--text-press"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].text_press.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-text-press-sp")) ||
                   (!strcmp(argv[i], "--text-press-sp"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[1].text_press.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-text-swipe")) ||
                   (!strcmp(argv[i], "--text-swipe"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[0].text_swipe.bgra, argv[++i]);
        } else if ((!strcmp(argv[i], "-text-swipe-sp")) ||
                   (!strcmp(argv[i], "--text-swipe-sp"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            set_kbd_colors(keyboard.schemes[1].text_swipe.bgra, argv[++i]);
        } else if (!strcmp(argv[i], "-H")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            normal_height = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-L")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            height = landscape_height = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-R")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            rounding = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-D")) {
            keyboard.debug = true;
        } else if ((!strcmp(argv[i], "-fn")) || (!strcmp(argv[i], "--fn"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            fc_font_pattern = estrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--fixed")) {
            fixed_edge = true;
        } else if (!strcmp(argv[i], "--top")) {
            anchor_top = true;
        } else if (!strcmp(argv[i], "--words") || !strcmp(argv[i], "--known") ||
                   !strcmp(argv[i], "--ac-state") || !strcmp(argv[i], "--bigrams")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            char **dst = !strcmp(argv[i], "--words") ? &ac_words :
                         !strcmp(argv[i], "--known") ? &ac_known :
                         !strcmp(argv[i], "--bigrams") ? &ac_bigrams : &ac_state;
            *dst = estrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--xkb-layout") || !strcmp(argv[i], "--xkb-variant")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            char **dst = !strcmp(argv[i], "--xkb-layout") ? &xkb_layout : &xkb_variant;
            *dst = estrdup(argv[++i]);
        } else if (!strcmp(argv[i], "--output")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            want_output = estrdup(argv[++i]);
        } else if (!strcmp(argv[i], "-o")) {
            keyboard.print = true;
        } else if (!strcmp(argv[i], "-O")) {
            keyboard.print_intersect = true;
        } else if ((!strcmp(argv[i], "-hidden")) ||
                   (!strcmp(argv[i], "--hidden"))) {
            hidden = true;
        } else if ((!strcmp(argv[i], "-no-popup")) ||
                   (!strcmp(argv[i], "--no-popup"))) {
            keyboard.show_popup = false;
        } else if ((!strcmp(argv[i], "-no-highlight")) ||
                   (!strcmp(argv[i], "--no-highlight"))) {
            keyboard.show_highlight = false;
        } else if ((!strcmp(argv[i], "-no-feedback")) ||
                   (!strcmp(argv[i], "--no-feedback"))) {
            keyboard.show_popup = false;
            keyboard.show_highlight = false;
        } else if ((!strcmp(argv[i], "-list-layers")) ||
                   (!strcmp(argv[i], "--list-layers"))) {
            list_layers();
            exit(0);
        } else if ((!strcmp(argv[i], "-non-exclusive")) || (!strcmp(argv[i], "--non-exclusive"))) {
            keyboard.exclusive = false;
        } else if ((!strcmp(argv[i], "-auto")) ||
                   (!strcmp(argv[i], "--auto"))) {
            im_auto = true;
        } else if ((!strcmp(argv[i], "-wayland-layer")) ||
                   (!strcmp(argv[i], "--wayland-layer"))) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            ++i;

            if (!strcmp(argv[i], "background")) {
                layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
            } else if (!strcmp(argv[i], "bottom")) {
                layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
            } else if (!strcmp(argv[i], "top")) {
                layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
            } else if (!strcmp(argv[i], "overlay")) {
                layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
            } else {
                usage(argv[0]);
                exit(1);
            }
        } else if (!strcmp(argv[i], "--dock")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            i++;
            if (!strcmp(argv[i], "left")) {
                dock_mode = DOCK_LEFT;
                if (width_ratio == 1.0) width_ratio = 0.68;
            } else if (!strcmp(argv[i], "right")) {
                dock_mode = DOCK_RIGHT;
                if (width_ratio == 1.0) width_ratio = 0.68;
            } else {
                dock_mode = DOCK_FULL;
                width_ratio = 1.0;
            }
        } else if (!strcmp(argv[i], "--corner-radius")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            corner_radius = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--width")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            custom_width = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--ratio")) {
            if (i >= argc - 1) {
                usage(argv[0]);
                exit(1);
            }
            width_ratio = atof(argv[++i]);
            if (width_ratio < 0.3) width_ratio = 0.3;
            if (width_ratio > 1.0) width_ratio = 1.0;
        } else {
            fprintf(stderr, "Invalid argument: %s\n", argv[i]);
            usage(argv[0]);
            exit(1);
        }
    }

    if (corner_radius >= 0) {
        keyboard.corner_radius = corner_radius;
    } else if (dock_mode != DOCK_FULL) {
        keyboard.corner_radius = 16;
    } else {
        keyboard.corner_radius = 0;
    }

    if (alpha_defined) {
        keyboard.schemes[0].bg.bgra[3] = bg_alpha_defined ? bg_alpha : alpha;
        keyboard.schemes[0].fg.bgra[3] = alpha;
        keyboard.schemes[0].high.bgra[3] = alpha;
        keyboard.schemes[1].bg.bgra[3] = bg_alpha_defined ? bg_alpha : alpha;
        keyboard.schemes[1].fg.bgra[3] = alpha;
        keyboard.schemes[1].high.bgra[3] = alpha;
    } else if (bg_alpha_defined) {
        keyboard.schemes[0].bg.bgra[3] = bg_alpha;
        keyboard.schemes[1].bg.bgra[3] = bg_alpha;
    }

    if (fc_font_pattern) {
        for (i = 0; i < countof(schemes); i++)
            schemes[i].font = fc_font_pattern;
    }

    if (rounding != DEFAULT_ROUNDING) {
        for (i = 0; i < countof(schemes); i++)
            schemes[i].rounding = rounding;
    }

    display = wl_display_connect(NULL);
    if (display == NULL) {
        die("Failed to create display\n");
    }

    draw_surf.ctx = &draw_ctx;
    draw_surf.back_buffer = &draw_surf_back_buffer;
    draw_surf.display_buffer = &draw_surf_display_buffer;
    popup_draw_surf.ctx = &draw_ctx;
    popup_draw_surf.back_buffer = &popup_draw_surf_back_buffer;
    popup_draw_surf.display_buffer = &popup_draw_surf_display_buffer;
    keyboard.surf = &draw_surf;
    keyboard.popup_surf = &popup_draw_surf;

    if (!want_output && getenv("WVKBD_OUTPUT") && *getenv("WVKBD_OUTPUT"))
        want_output = estrdup(getenv("WVKBD_OUTPUT"));
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);

    if (compositor == NULL) {
        die("wl_compositor not available\n");
    }
    if (draw_ctx.shm == NULL) {
        die("wl_shm not available\n");
    }
    if (layer_shell == NULL) {
        die("layer_shell not available\n");
    }
    if (wm_base == NULL) {
        die("wm_base not available\n");
    }
    if (vkbd_mgr == NULL) {
        die("virtual_keyboard_manager not available\n");
    }

    // A second round-trip to receive wl_outputs events
    wl_display_roundtrip(display);

    empty_region = wl_compositor_create_region(compositor);
    popup_xdg_positioner = xdg_wm_base_create_positioner(wm_base);

    keyboard.vkbd =
        zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbd_mgr, seat);
    if (keyboard.vkbd == NULL) {
        die("failed to init virtual keyboard_manager\n");
    }
    #ifdef SHIFT_SPACE_IS_TAB
    keyboard.shift_space_is_tab = true;
    #else
    keyboard.shift_space_is_tab = false;
    #endif

    if (fixed_edge) {
        /* --fixed: the Move key does nothing, so drop it from every layer and give its width to
         * the widest key of its row (the space bar), keeping the other keys' sizes */
        for (int li = 0; li < NumLayouts - 1; li++) {
            struct key *row = layouts[li].keys, *mv = NULL, *widest = NULL;
            for (struct key *k = layouts[li].keys; ; k++) {
                if (k->type == Move) mv = k;
                else if (k->type != Pad && k->type != EndRow && k->type != Last &&
                         (!widest || k->width > widest->width)) widest = k;
                if (k->type == EndRow || k->type == Last) {
                    if (mv && widest) { widest->width += mv->width; mv->width = 0; }
                    mv = widest = NULL;
                    row = k + 1;
                    if (k->type == Last) break;
                }
            }
            (void) row;
        }
    }
    kbd_init_session_layout((struct layout *)&layouts, xkb_layout, xkb_variant);
    kbd_init(&keyboard, (struct layout *)&layouts, layer_names_list,
             landscape_layer_names_list);
    kbd_autocorrect_init(ac_words, ac_known, ac_state, ac_bigrams);

    if (im_mgr != NULL) {
        struct zwp_input_method_v2 *input_method =
            zwp_input_method_manager_v2_get_input_method(im_mgr, seat);
        zwp_input_method_v2_add_listener(input_method, &input_method_listener, NULL);
    }

    for (i = 0; i < countof(schemes); i++) {
        schemes[i].font_description =
            pango_font_description_from_string(schemes[i].font);
    }

    if (!hidden)
        show();

    struct pollfd fds[2];
    int WAYLAND_FD = 0;
    int SIGNAL_FD = 1;
    fds[WAYLAND_FD].events = POLLIN;
    fds[SIGNAL_FD].events = POLLIN;

    fds[WAYLAND_FD].fd = wl_display_get_fd(display);
    if (fds[WAYLAND_FD].fd == -1) {
        die("Failed to get wayland_fd: %d\n", errno);
    }

    sigset_t signal_mask;
    sigemptyset(&signal_mask);
    sigaddset(&signal_mask, SIGUSR1);
    sigaddset(&signal_mask, SIGUSR2);
    sigaddset(&signal_mask, SIGRTMIN);
    sigaddset(&signal_mask, SIGRTMIN + 1);
    sigaddset(&signal_mask, SIGRTMIN + 2);
    sigaddset(&signal_mask, SIGPIPE);
    // end on these like a normal exit (the default action would die with a modifier held)
    sigaddset(&signal_mask, SIGTERM);
    sigaddset(&signal_mask, SIGINT);
    sigaddset(&signal_mask, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &signal_mask, NULL) == -1) {
        die("Failed to disable handled signals: %d\n", errno);
    }

    fds[SIGNAL_FD].fd = signalfd(-1, &signal_mask, 0);
    if (fds[SIGNAL_FD].fd == -1) {
        die("Failed to get signalfd: %d\n", errno);
    }

    while (run_display) {
        wl_display_flush(display);   // (the keys typed in the last dispatch go out here)
        // a stale suggestion row is worked out only when nothing else is waiting
        if (poll(fds, 2, kbd_suggest_pending() ? 0 : -1) == 0) {
            if (layer_surface && layer_surface_configured && !hidden)
                kbd_suggest_idle(&keyboard);
            else
                kbd_autocorrect_reset();     // nothing on screen to draw it on
            continue;
        }

        if (fds[WAYLAND_FD].revents & POLLIN)
            wl_display_dispatch(display);
        if (fds[WAYLAND_FD].revents & POLLERR) {
            die("Exceptional condition on wayland socket.\n");
        }
        if (fds[WAYLAND_FD].revents & POLLHUP) {
            die("Wayland socket has been disconnected.\n");
        }

        if (fds[SIGNAL_FD].revents & POLLIN) {
            struct signalfd_siginfo si;

            if (read(fds[SIGNAL_FD].fd, &si, sizeof(si)) != sizeof(si))
                fprintf(stderr, "Signal read error: %d", errno);
            else if (si.ssi_signo == SIGUSR1)
                hide();
            else if (si.ssi_signo == SIGUSR2)
                show();
            else if (si.ssi_signo == SIGRTMIN)
                toggle_visibility();
            else if (si.ssi_signo == SIGRTMIN + 1) {
                /* move to the other edge: re-create the surface anchored there */
                if (!fixed_edge) {
                    anchor_top = !anchor_top;
                    if (layer_surface) {
                        hide();
                        show();
                    }
                }
            }
            else if (si.ssi_signo == SIGRTMIN + 2) {
                /* autocorrect state file changed (yoga-osk autocorrect on|off|toggle) */
                kbd_autocorrect_reload();
                if (layer_surface && !hidden)
                    kbd_draw_layout(&keyboard);
            }
            else if (si.ssi_signo == SIGPIPE)
                pipewarn();
            else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT ||
                     si.ssi_signo == SIGHUP)
                run_display = false;
        }
    }

    release_latched_mods();   // SIGTERM, a closed surface, a lost compositor: nothing stays held

    if (fc_font_pattern) {
        free((void *)fc_font_pattern);
        for (i = 0; i < countof(schemes); i++)
            schemes[i].font = NULL;
    }

    return 0;
}

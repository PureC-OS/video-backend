#include "server.h"
#include "purec-shell-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <syslog.h>
#include <unistd.h>
#include "libc/include/purec.h"

#define KEY_ESC 1
#define KEY_BACKSPACE 14
#define KEY_TAB 15
#define KEY_F4 62
#define KEY_UP 103
#define KEY_DOWN 108
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define MOD_SHIFT 0x11u
#define MOD_CTRL 0x22u
#define MOD_ALT 0x44u
#define MOD_GUI 0x88u
#define MIN_WIDTH 120
#define MIN_HEIGHT 40
#define RESIZE_MS 16

static const char keymap[] = {
#embed "keymap.xkb"
    , 0};

static const uint8_t hid_to_evdev[256] = {
    [0x04] = 30,  [0x05] = 48,  [0x06] = 46,  [0x07] = 32,  [0x08] = 18,  [0x09] = 33,  [0x0A] = 34,
    [0x0B] = 35,  [0x0C] = 23,  [0x0D] = 36,  [0x0E] = 37,  [0x0F] = 38,  [0x10] = 50,  [0x11] = 49,
    [0x12] = 24,  [0x13] = 25,  [0x14] = 16,  [0x15] = 19,  [0x16] = 31,  [0x17] = 20,  [0x18] = 22,
    [0x19] = 47,  [0x1A] = 17,  [0x1B] = 45,  [0x1C] = 21,  [0x1D] = 44,  [0x1E] = 2,   [0x1F] = 3,
    [0x20] = 4,   [0x21] = 5,   [0x22] = 6,   [0x23] = 7,   [0x24] = 8,   [0x25] = 9,   [0x26] = 10,
    [0x27] = 11,  [0x28] = 28,  [0x29] = 1,   [0x2A] = 14,  [0x2B] = 15,  [0x2C] = 57,  [0x2D] = 12,
    [0x2E] = 13,  [0x2F] = 26,  [0x30] = 27,  [0x31] = 43,  [0x32] = 43,  [0x33] = 39,  [0x34] = 40,
    [0x35] = 41,  [0x36] = 51,  [0x37] = 52,  [0x38] = 53,  [0x39] = 58,  [0x3A] = 59,  [0x3B] = 60,
    [0x3C] = 61,  [0x3D] = 62,  [0x3E] = 63,  [0x3F] = 64,  [0x40] = 65,  [0x41] = 66,  [0x42] = 67,
    [0x43] = 68,  [0x44] = 87,  [0x45] = 88,  [0x46] = 99,  [0x47] = 70,  [0x48] = 119, [0x49] = 110,
    [0x4A] = 102, [0x4B] = 104, [0x4C] = 111, [0x4D] = 107, [0x4E] = 109, [0x4F] = 106, [0x50] = 105,
    [0x51] = 108, [0x52] = 103, [0x53] = 69,  [0x54] = 98,  [0x55] = 55,  [0x56] = 74,  [0x57] = 78,
    [0x58] = 96,  [0x59] = 79,  [0x5A] = 80,  [0x5B] = 81,  [0x5C] = 75,  [0x5D] = 76,  [0x5E] = 77,
    [0x5F] = 71,  [0x60] = 72,  [0x61] = 73,  [0x62] = 82,  [0x63] = 83,  [0x64] = 86,  [0x65] = 127,
    [0xE0] = 29,  [0xE1] = 42,  [0xE2] = 56,  [0xE3] = 125, [0xE4] = 97,  [0xE5] = 54,  [0xE6] = 100,
    [0xE7] = 126,
};

enum drag_kind {
    DRAG_NONE,
    DRAG_MOVE,
    DRAG_RESIZE
};

static struct wl_list pointers, keyboards;
static struct wl_event_source *input_source, *resize_timer;
static int input_fd = -1;
static struct surface *pointer_focus, *keyboard_focus;
static double focus_x, focus_y;
static uint32_t buttons;
static struct wl_array keys;
static uint32_t depressed, locked;
static enum drag_kind dragging;
static struct toplevel *drag;
static int drag_x, drag_y;
static struct rect drag_rect, drag_target;
static uint32_t drag_edges, drag_sent;
static struct toplevel *pressed_on;
static enum frame_part pressed_part;

bool seat_button_down(void)
{
    return buttons != 0;
}

static bool same_client(struct wl_resource *resource, const struct surface *surface)
{
    return surface && wl_resource_get_client(resource) == wl_resource_get_client(surface->resource);
}

static void pointer_frame(struct wl_resource *resource)
{
    if (wl_resource_get_version(resource) >= WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame(resource);
}

static void cursor_default(int shape)
{
    if (!server.cursor && !server.cursor_hidden && server.cursor_shape == shape)
        return;
    server.cursor = NULL;
    server.cursor_hidden = false;
    server.cursor_shape = shape;
    output_pointer_moved();
}

static void pointer_set_focus(struct surface *surface, double x, double y)
{
    struct wl_resource *resource;
    focus_x = x;
    focus_y = y;
    if (pointer_focus == surface)
        return;
    if (pointer_focus) {
        uint32_t serial = wl_display_next_serial(server.display);
        wl_resource_for_each(resource, &pointers)
            if (same_client(resource, pointer_focus)) {
                wl_pointer_send_leave(resource, serial, pointer_focus->resource);
                pointer_frame(resource);
            }
    }
    pointer_focus = surface;
    cursor_default(surface ? surface->shape : CURSOR_ARROW);
    if (!surface)
        return;
    uint32_t serial = wl_display_next_serial(server.display);
    wl_resource_for_each(resource, &pointers)
        if (same_client(resource, surface)) {
            wl_pointer_send_enter(resource, serial, surface->resource, wl_fixed_from_double(x),
                                  wl_fixed_from_double(y));
            pointer_frame(resource);
        }
}

static int edge_cursor(uint32_t edges)
{
    switch (edges) {
    case XDG_TOPLEVEL_RESIZE_EDGE_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_RIGHT:
        return CURSOR_RESIZE_H;
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM:
        return CURSOR_RESIZE_V;
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT:
        return CURSOR_RESIZE_NWSE;
    default:
        return CURSOR_RESIZE_NESW;
    }
}

static void set_hot(struct toplevel *t, enum frame_part part)
{
    if (server.hot == t && server.hot_part == part)
        return;
    struct toplevel *old = server.hot;
    server.hot = t;
    server.hot_part = part;
    if (old && shell_visible(old))
        shell_damage(old);
    if (t && t != old)
        shell_damage(t);
}

static struct hit pointer_update(void)
{
    struct hit hit = shell_hit(server.pointer_x, server.pointer_y);
    if (buttons && pointer_focus) {
        int x, y;
        if (surface_position(pointer_focus, &x, &y)) {
            focus_x = server.pointer_x - x;
            focus_y = server.pointer_y - y;
        }
        return hit;
    }
    pointer_set_focus(hit.surface, hit.x, hit.y);
    bool button = hit.part == PART_CLOSE || hit.part == PART_MAXIMIZE || hit.part == PART_MINIMIZE;
    set_hot(button ? hit.toplevel : NULL, button ? hit.part : PART_NONE);
    if (hit.surface && !server.cursor && !server.cursor_hidden)
        cursor_default(hit.surface->shape);
    if (!hit.surface)
        cursor_default(hit.part == PART_EDGE ? edge_cursor(hit.edges) : CURSOR_ARROW);
    return hit;
}

void seat_shape(int shape)
{
    cursor_default(shape);
}

void seat_drag_started(void)
{
    pointer_set_focus(NULL, 0, 0);
    cursor_default(CURSOR_DRAG);
}

void seat_drag_ended(void)
{
    cursor_default(CURSOR_ARROW);
    pointer_update();
}

void seat_pointer_refresh(void)
{
    if (dragging == DRAG_NONE && input_fd >= 0 && !data_dragging())
        pointer_update();
}

void seat_begin_move(struct toplevel *t)
{
    if (t->maximized || t->fullscreen)
        return;
    pointer_set_focus(NULL, 0, 0);
    dragging = DRAG_MOVE;
    drag = t;
    drag_x = server.pointer_x - t->x;
    drag_y = server.pointer_y - t->y;
    cursor_default(CURSOR_MOVE);
}

void seat_begin_resize(struct toplevel *t, uint32_t edges)
{
    if (t->maximized || t->fullscreen)
        return;
    pointer_set_focus(NULL, 0, 0);
    dragging = DRAG_RESIZE;
    drag = t;
    drag_edges = edges;
    drag_x = server.pointer_x;
    drag_y = server.pointer_y;
    drag_rect = drag_target = shell_client_rect(t);
    drag_sent = 0;
    cursor_default(edge_cursor(edges));
}

static void resize_step(bool done)
{
    int dx = server.pointer_x - drag_x, dy = server.pointer_y - drag_y;
    int min_w = max_int(drag->min_w, MIN_WIDTH), min_h = max_int(drag->min_h, MIN_HEIGHT);
    int max_w = drag->max_w ? max_int(drag->max_w, min_w) : 16384, max_h = drag->max_h ? max_int(drag->max_h, min_h) : 16384;
    struct rect r = drag_rect;
    if (drag_edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT)
        r.x0 = clamp_int(r.x0 + dx, r.x1 - max_w, r.x1 - min_w);
    if (drag_edges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT)
        r.x1 = clamp_int(r.x1 + dx, r.x0 + min_w, r.x0 + max_w);
    if (drag_edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP)
        r.y0 = clamp_int(r.y0 + dy, r.y1 - max_h, r.y1 - min_h);
    if (drag_edges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM)
        r.y1 = clamp_int(r.y1 + dy, r.y0 + min_h, r.y0 + max_h);
    uint32_t now = now_ms();
    bool changed = memcmp(&r, &drag_target, sizeof(r)) != 0;
    if (!done && !changed)
        return;
    if (!done && now - drag_sent < RESIZE_MS) {
        wl_event_source_timer_update(resize_timer, (int)(RESIZE_MS - (now - drag_sent)));
        return;
    }
    drag_target = r;
    drag_sent = now;
    shell_resize(drag, r, drag_edges, done);
}

static int resize_late(void *data)
{
    (void)data;
    if (dragging == DRAG_RESIZE)
        resize_step(false);
    return 0;
}

static void drag_step(bool done)
{
    if (dragging == DRAG_MOVE) {
        int top = server.workarea.y0 + (drag->server_frame ? TITLE_HEIGHT : 0);
        int x = clamp_int(server.pointer_x - drag_x, 64 - drag->width, server.width - 64);
        int y = clamp_int(server.pointer_y - drag_y, top, server.height - 1);
        if (x != drag->x || y != drag->y)
            shell_move(drag, x, y);
    } else {
        resize_step(done);
    }
    if (done) {
        if (dragging == DRAG_MOVE)
            desktop_placed(drag);
        dragging = DRAG_NONE;
        drag = NULL;
        cursor_default(CURSOR_ARROW);
    }
}

static void send_motion(uint32_t time)
{
    struct wl_resource *resource;
    wl_resource_for_each(resource, &pointers)
        if (same_client(resource, pointer_focus)) {
            wl_pointer_send_motion(resource, time, wl_fixed_from_double(focus_x), wl_fixed_from_double(focus_y));
            pointer_frame(resource);
        }
}

static void send_button(uint32_t time, uint32_t button, bool pressed)
{
    struct wl_resource *resource;
    uint32_t serial = wl_display_next_serial(server.display);
    wl_resource_for_each(resource, &pointers)
        if (same_client(resource, pointer_focus)) {
            wl_pointer_send_button(resource, serial, time, button,
                                   pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
            pointer_frame(resource);
        }
}

static void send_wheel(uint32_t time, int notches)
{
    struct wl_resource *resource;
    wl_resource_for_each(resource, &pointers)
    {
        if (!same_client(resource, pointer_focus))
            continue;
        int version = wl_resource_get_version(resource);
        if (version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
            wl_pointer_send_axis_source(resource, WL_POINTER_AXIS_SOURCE_WHEEL);
        if (version >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
            wl_pointer_send_axis_value120(resource, WL_POINTER_AXIS_VERTICAL_SCROLL, -notches * 120);
        else if (version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
            wl_pointer_send_axis_discrete(resource, WL_POINTER_AXIS_VERTICAL_SCROLL, -notches);
        wl_pointer_send_axis(resource, time, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(-notches * 15));
        pointer_frame(resource);
    }
}

static void frame_press(const struct hit *hit)
{
    pressed_on = hit->toplevel;
    pressed_part = hit->part;
    if (hit->part == PART_EDGE)
        seat_begin_resize(hit->toplevel, hit->edges);
    else if (hit->part == PART_TITLE)
        seat_begin_move(hit->toplevel);
}

static void frame_release(const struct hit *hit)
{
    struct toplevel *t = pressed_on;
    pressed_on = NULL;
    if (!t || hit->toplevel != t || hit->part != pressed_part)
        return;
    if (pressed_part == PART_CLOSE)
        shell_close(t);
    else if (pressed_part == PART_MAXIMIZE)
        shell_toggle_maximized(t);
    else if (pressed_part == PART_MINIMIZE)
        shell_minimize(t);
}

static void handle_buttons(uint32_t now_down, uint32_t time)
{
    static const uint32_t codes[] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
    uint32_t changed = now_down ^ buttons;
    for (int i = 0; i < 3; i++) {
        uint32_t bit = 1u << i;
        if (!(changed & bit))
            continue;
        bool pressed = now_down & bit;
        struct hit hit = pointer_update();
        if (pressed && !buttons) {
            popups_dismiss_outside(hit.surface ? wl_resource_get_client(hit.surface->resource) : NULL);
            desktop_press(hit.layer);
            if (hit.toplevel && server.active != hit.toplevel)
                shell_activate(hit.toplevel);
            else if (hit.layer && hit.layer->role == PUREC_SHELL_V1_ROLE_BACKGROUND && server.active)
                shell_activate(NULL);
        }
        buttons ^= bit;
        if (pressed && hit.surface && hit.toplevel && i == 0 && (depressed & 8)) {
            seat_begin_move(hit.toplevel);
            continue;
        }
        if (pointer_focus)
            send_button(time, codes[i], pressed);
        else if (pressed && i == 0 && hit.toplevel)
            frame_press(&hit);
        else if (!pressed && i == 0)
            frame_release(&hit);
        if (!buttons)
            pointer_update();
    }
}

static void handle_mouse(const struct input_record *r)
{
    int x = clamp_int(r->x, 0, server.width - 1), y = clamp_int(r->y, 0, server.height - 1);
    bool moved = x != server.pointer_x || y != server.pointer_y;
    server.pointer_x = x;
    server.pointer_y = y;
    if (moved)
        output_pointer_moved();
    if (data_dragging()) {
        if (moved)
            data_drag_motion();
        if (!(r->buttons & 7u)) {
            buttons = 0;
            data_drag_end(false);
        }
        return;
    }
    if (dragging != DRAG_NONE) {
        bool done = !(r->buttons & 1u);
        drag_step(done);
        if (done) {
            buttons = r->buttons & 7u;
            pressed_on = NULL;
            pointer_update();
        }
        return;
    }
    if (moved) {
        struct surface *before = pointer_focus;
        pointer_update();
        if (pointer_focus && pointer_focus == before)
            send_motion(r->time_ms);
    }
    handle_buttons(r->buttons & 7u, r->time_ms);
    if (r->wheel && pointer_focus)
        send_wheel(r->time_ms, r->wheel);
}

static void send_modifiers(struct wl_resource *resource)
{
    wl_keyboard_send_modifiers(resource, wl_display_next_serial(server.display), depressed, 0, locked, 0);
}

static void update_modifiers(uint8_t mods, uint32_t code, bool pressed)
{
    uint32_t next = (mods & MOD_SHIFT ? 1u : 0) | (mods & MOD_CTRL ? 4u : 0) | (mods & MOD_ALT ? 8u : 0) |
                    (mods & MOD_GUI ? 64u : 0);
    uint32_t next_locked = locked;
    if (pressed && code == 58)
        next_locked ^= 2u;
    if (pressed && code == 69)
        next_locked ^= 16u;
    if (next == depressed && next_locked == locked)
        return;
    depressed = next;
    locked = next_locked;
    struct wl_resource *resource;
    wl_resource_for_each(resource, &keyboards)
        if (same_client(resource, keyboard_focus))
            send_modifiers(resource);
}

static bool keys_track(uint32_t code, bool pressed)
{
    uint32_t *key;
    size_t count = keys.size / sizeof(*key), i = 0;
    key = keys.data;
    while (i < count && key[i] != code)
        i++;
    if (pressed) {
        if (i < count || !(key = wl_array_add(&keys, sizeof(*key))))
            return false;
        *key = code;
        return true;
    }
    if (i == count)
        return false;
    key[i] = key[count - 1];
    keys.size -= sizeof(*key);
    return true;
}

static void handle_key(const struct input_record *r)
{
    uint32_t code = r->scancode < 256 ? hid_to_evdev[r->scancode] : 0;
    bool ctrl = r->mods & MOD_CTRL, alt = r->mods & MOD_ALT;
    if (r->pressed && ctrl && alt && code == KEY_BACKSPACE) {
        wl_display_terminate(server.display);
        return;
    }
    if (r->pressed && !r->repeat && alt && !ctrl && (code == KEY_F4 || code == KEY_TAB)) {
        update_modifiers(r->mods, code, true);
        if (code == KEY_F4)
            shell_close(server.active);
        else
            shell_cycle();
        return;
    }
    if (data_dragging()) {
        if (r->pressed && code == KEY_ESC)
            data_drag_end(true);
        return;
    }
    if (r->pressed && !r->repeat && (r->mods & MOD_GUI) && server.active && (code == KEY_UP || code == KEY_DOWN)) {
        if (code == KEY_UP ? !server.active->maximized : server.active->maximized)
            shell_toggle_maximized(server.active);
        else if (code == KEY_DOWN)
            shell_minimize(server.active);
        return;
    }
    if (code && r->repeat && r->pressed && keyboard_focus) {
        struct wl_resource *resource;
        uint32_t serial = wl_display_next_serial(server.display);
        wl_resource_for_each(resource, &keyboards)
            if (same_client(resource, keyboard_focus) &&
                wl_resource_get_version(resource) >= WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION)
                wl_keyboard_send_key(resource, serial, r->time_ms, code, WL_KEYBOARD_KEY_STATE_REPEATED);
    }
    if (code && !r->repeat && keys_track(code, r->pressed) && keyboard_focus) {
        struct wl_resource *resource;
        uint32_t serial = wl_display_next_serial(server.display);
        wl_resource_for_each(resource, &keyboards)
            if (same_client(resource, keyboard_focus))
                wl_keyboard_send_key(resource, serial, r->time_ms, code,
                                     r->pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    if (!r->repeat)
        update_modifiers(r->mods, code, r->pressed);
}

static void keyboard_enter(struct wl_resource *resource)
{
    wl_keyboard_send_enter(resource, wl_display_next_serial(server.display), keyboard_focus->resource, &keys);
    send_modifiers(resource);
}

void seat_keyboard_focus(struct surface *surface)
{
    struct wl_resource *resource;
    if (keyboard_focus == surface)
        return;
    if (keyboard_focus) {
        uint32_t serial = wl_display_next_serial(server.display);
        wl_resource_for_each(resource, &keyboards)
            if (same_client(resource, keyboard_focus))
                wl_keyboard_send_leave(resource, serial, keyboard_focus->resource);
    }
    keyboard_focus = surface;
    data_focus(surface ? wl_resource_get_client(surface->resource) : NULL);
    wl_resource_for_each(resource, &keyboards)
        if (same_client(resource, surface))
            keyboard_enter(resource);
}

void seat_surface_gone(struct surface *surface)
{
    if (keyboard_focus == surface)
        seat_keyboard_focus(NULL);
    if (pointer_focus == surface)
        pointer_set_focus(NULL, 0, 0);
}

void seat_toplevel_gone(struct toplevel *t)
{
    if (drag == t) {
        dragging = DRAG_NONE;
        drag = NULL;
        cursor_default(CURSOR_ARROW);
    }
    if (pressed_on == t)
        pressed_on = NULL;
}

static int input_ready(int fd, uint32_t mask, void *data)
{
    (void)data;
    struct input_record records[32];
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        syslog(LOG_ERR, "input stream is gone");
        wl_display_terminate(server.display);
        return 0;
    }
    ssize_t got = read(fd, records, sizeof(records));
    for (ssize_t i = 0; i < got / (ssize_t)sizeof(records[0]); i++) {
        if (records[i].type == INPUT_RECORD_MOUSE)
            handle_mouse(&records[i]);
        else if (records[i].type == INPUT_RECORD_KEY)
            handle_key(&records[i]);
    }
    return 0;
}

static void device_release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void device_destroyed(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                               struct wl_resource *surface_resource, int32_t hot_x, int32_t hot_y)
{
    (void)client;
    (void)serial;
    struct surface *surface = surface_from(surface_resource);
    if (surface && !surface_set_role(surface, ROLE_CURSOR, resource, WL_POINTER_ERROR_ROLE))
        return;
    if (!same_client(resource, pointer_focus))
        return;
    server.cursor = surface;
    server.cursor_hidden = surface == NULL;
    server.cursor_shape = CURSOR_ARROW;
    server.cursor_hot_x = hot_x;
    server.cursor_hot_y = hot_y;
    output_pointer_moved();
}

static const struct wl_pointer_interface pointer_impl = {.set_cursor = pointer_set_cursor, .release = device_release};
static const struct wl_keyboard_interface keyboard_impl = {.release = device_release};

static void get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct wl_resource *created =
        wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(resource), id);
    if (!created) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(created, &pointer_impl, NULL, device_destroyed);
    wl_list_insert(&pointers, wl_resource_get_link(created));
    if (same_client(created, pointer_focus)) {
        wl_pointer_send_enter(created, wl_display_next_serial(server.display), pointer_focus->resource,
                              wl_fixed_from_double(focus_x), wl_fixed_from_double(focus_y));
        pointer_frame(created);
    }
}

static int keymap_open(void)
{
    int fd = memfd_create("keymap", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    void *map = MAP_FAILED;
    if (ftruncate(fd, sizeof(keymap)) == 0)
        map = mmap(NULL, sizeof(keymap), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }
    memcpy(map, keymap, sizeof(keymap));
    munmap(map, sizeof(keymap));
    return fd;
}

static void get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct wl_resource *created =
        wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(resource), id);
    if (!created) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(created, &keyboard_impl, NULL, device_destroyed);
    wl_list_insert(&keyboards, wl_resource_get_link(created));
    int fd = keymap_open();
    if (fd < 0) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_keyboard_send_keymap(created, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, sizeof(keymap));
    close(fd);
    if (wl_resource_get_version(created) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(
            created, wl_resource_get_version(created) >= WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION ? 0 : 30, 400);
    if (same_client(created, keyboard_focus))
        keyboard_enter(created);
}

static void get_touch(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)client;
    (void)id;
    wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "no touch screen");
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = get_pointer, .get_keyboard = get_keyboard, .get_touch = get_touch, .release = device_release};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_seat_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &seat_impl, NULL, NULL);
    if (version >= WL_SEAT_NAME_SINCE_VERSION)
        wl_seat_send_name(resource, "seat0");
    wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
}

bool seat_init(void)
{
    wl_list_init(&pointers);
    wl_list_init(&keyboards);
    wl_array_init(&keys);
    server.pointer_x = server.width / 2;
    server.pointer_y = server.height / 2;
    input_fd = pc_input_open();
    if (input_fd < 0) {
        syslog(LOG_ERR, "cannot open the input stream (%d)", input_fd);
        return false;
    }
    input_source = wl_event_loop_add_fd(server.loop, input_fd, WL_EVENT_READABLE, input_ready, NULL);
    resize_timer = wl_event_loop_add_timer(server.loop, resize_late, NULL);
    wl_global_create(server.display, &wl_seat_interface, 10, NULL, bind_seat);
    return input_source && resize_timer;
}

void seat_finish(void)
{
    if (input_source)
        wl_event_source_remove(input_source);
    if (resize_timer)
        wl_event_source_remove(resize_timer);
    if (input_fd >= 0)
        close(input_fd);
    input_fd = -1;
    wl_array_release(&keys);
}

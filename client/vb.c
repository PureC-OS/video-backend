#include "vb.h"
#include "hid_evdev.h"
#include "purec-shell-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#ifndef VB_WAYLAND_SOCKET
#define VB_WAYLAND_SOCKET "/run/wayland-0"
#endif
#define TRANSFER_MS 5000
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define OWNER_MIME "application/x-purec-owner;pid="

struct vb_window {
    uint32_t id;
    int role;
    int x, y;
    int width, height;
    uint32_t *pixels;
    size_t bytes;
    void *user;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct purec_window_v1 *window;
    struct wl_buffer *buffer;
    bool configured, fresh;
    int next_width, next_height, next_state;
    int told_x, told_y, told_width, told_height, state;
    struct vb_window *next;
};

struct offer {
    struct wl_data_offer *offer;
    char *mime;
    char *text_mime;
    bool own;
    uint32_t actions;
};

struct payload {
    char *mime;
    unsigned char *data;
    size_t size;
    struct wl_data_source *source;
};

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct xdg_wm_base *wm;
static struct purec_shell_v1 *shell;
static struct wl_data_device_manager *data_manager;
static struct wl_data_device *data_device;

static struct vb_window *windows, *pointer_window, *keyboard_window, *drag_window, *drag_source;
static struct vb_event_ex *queue;
static size_t queue_head, queue_count, queue_cap;
static int screen_w, screen_h, screen_scale = 100;
static int work_x, work_y, work_w, work_h;
static bool started, broken;
static int pointer_x, pointer_y, pointer_wheel;
static uint32_t buttons, buttons_changed;
static bool pointer_moved;
static uint32_t press_serial, input_serial, drag_serial;
static uint8_t mods;
static bool caps_lock;
static struct offer incoming, selection, dragged;
static struct payload clip, drag_data;
static int drag_x, drag_y;

static struct vb_event_ex *event_push(int type, struct vb_window *window)
{
    if (queue_count == queue_cap) {
        size_t cap = queue_cap ? queue_cap * 2 : 32;
        struct vb_event_ex *grown = malloc(cap * sizeof(*grown));
        if (!grown)
            return NULL;
        for (size_t i = 0; i < queue_count; i++)
            grown[i] = queue[(queue_head + i) % queue_cap];
        free(queue);
        queue = grown;
        queue_cap = cap;
        queue_head = 0;
    }
    struct vb_event_ex *event = &queue[(queue_head + queue_count++) % queue_cap];
    memset(event, 0, sizeof(*event));
    event->type = type;
    event->window = window;
    return event;
}

static void events_forget(const struct vb_window *window)
{
    size_t kept = 0;
    for (size_t i = 0; i < queue_count; i++) {
        struct vb_event_ex *event = &queue[(queue_head + i) % queue_cap];
        if (event->window == window)
            free(event->data);
        else
            queue[(queue_head + kept++) % queue_cap] = *event;
    }
    queue_count = kept;
}

static struct vb_window *window_of(const struct wl_surface *surface)
{
    for (struct vb_window *w = windows; surface && w; w = w->next)
        if (w->surface == surface)
            return w;
    return NULL;
}

static void flush(void)
{
    while (display && wl_display_flush(display) < 0 && errno == EAGAIN) {
        struct pollfd p = {.fd = wl_display_get_fd(display), .events = POLLOUT};
        if (poll(&p, 1, TRANSFER_MS) <= 0)
            return;
    }
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void copy_text(char *to, size_t size, const char *from)
{
    size_t length = strlen(from);
    if (length >= size) {
        length = size - 1;
        while (length && ((unsigned char)from[length] & 0xC0) == 0x80)
            length--;
    }
    memcpy(to, from, length);
    to[length] = 0;
}

static void pointer_emit(void)
{
    if (!pointer_window || (!pointer_moved && !buttons_changed && !pointer_wheel))
        return;
    struct vb_event_ex *event = event_push(VB_EVENT_POINTER, pointer_window);
    if (event) {
        event->x = pointer_x;
        event->y = pointer_y;
        event->buttons = buttons;
        event->changed = buttons_changed;
        event->wheel = pointer_wheel;
    }
    pointer_moved = false;
    buttons_changed = 0;
    pointer_wheel = 0;
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)p;
    (void)serial;
    pointer_window = window_of(surface);
    pointer_x = wl_fixed_to_int(x);
    pointer_y = wl_fixed_to_int(y);
    pointer_moved = false;
    struct vb_event_ex *event = pointer_window ? event_push(VB_EVENT_ENTER, pointer_window) : NULL;
    if (event) {
        event->x = pointer_x;
        event->y = pointer_y;
    }
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface)
{
    (void)data;
    (void)p;
    (void)serial;
    (void)surface;
    if (buttons) {
        buttons_changed = buttons;
        buttons = 0;
        pointer_emit();
    }
    if (pointer_window)
        event_push(VB_EVENT_LEAVE, pointer_window);
    pointer_window = NULL;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)p;
    (void)time;
    pointer_x = wl_fixed_to_int(x);
    pointer_y = wl_fixed_to_int(y);
    pointer_moved = true;
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)data;
    (void)p;
    (void)time;
    uint32_t bit = button == BTN_LEFT     ? VB_BUTTON_LEFT
                   : button == BTN_RIGHT  ? VB_BUTTON_RIGHT
                   : button == BTN_MIDDLE ? VB_BUTTON_MIDDLE
                                          : 0;
    buttons = state ? buttons | bit : buttons & ~bit;
    buttons_changed |= bit;
    if (state)
        press_serial = input_serial = serial;
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data;
    (void)p;
    (void)time;
    (void)axis;
    (void)value;
}

static void pointer_frame(void *data, struct wl_pointer *p)
{
    (void)data;
    (void)p;
    pointer_emit();
}

static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source)
{
    (void)data;
    (void)p;
    (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
    (void)data;
    (void)p;
    (void)time;
    (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t steps)
{
    (void)data;
    (void)p;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
        pointer_wheel -= steps;
}

static void pointer_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t value)
{
    pointer_axis_discrete(data, p, axis, value / 120);
}

static void pointer_axis_direction(void *data, struct wl_pointer *p, uint32_t axis, uint32_t direction)
{
    (void)data;
    (void)p;
    (void)axis;
    (void)direction;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
    .axis_relative_direction = pointer_axis_direction,
};

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
    (void)data;
    (void)k;
    (void)format;
    (void)size;
    close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *surface,
                           struct wl_array *held)
{
    (void)data;
    (void)k;
    (void)held;
    input_serial = serial;
    keyboard_window = window_of(surface);
    struct vb_event_ex *event = keyboard_window ? event_push(VB_EVENT_FOCUS, keyboard_window) : NULL;
    if (event)
        event->focused = true;
}

static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *surface)
{
    (void)data;
    (void)k;
    (void)serial;
    (void)surface;
    if (keyboard_window)
        event_push(VB_EVENT_FOCUS, keyboard_window);
    keyboard_window = NULL;
}

static uint8_t key_modifier(int hid)
{
    static const uint8_t bits[] = {0x02, 0x01, 0x04, 0x08, 0x20, 0x10, 0x40, 0x80};
    return hid >= 0xE0 && hid <= 0xE7 ? bits[hid - 0xE0] : 0;
}

static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code,
                         uint32_t state)
{
    (void)data;
    (void)k;
    (void)time;
    int hid = 0;
    for (int i = 1; i < 256 && !hid; i++)
        if (hid_to_evdev[i] == code)
            hid = i;
    if (state)
        input_serial = serial;
    if (!hid)
        return;
    if (state)
        mods |= key_modifier(hid);
    else
        mods &= (uint8_t)~key_modifier(hid);
    struct vb_event_ex *event = keyboard_window ? event_push(VB_EVENT_KEY, keyboard_window) : NULL;
    if (event) {
        event->key = hid;
        event->pressed = state != WL_KEYBOARD_KEY_STATE_RELEASED;
        event->repeat = state == WL_KEYBOARD_KEY_STATE_REPEATED;
        event->mods = mods;
    }
}

/* Бит Lock в наборе модификаторов xkb, videod шлёт его в locked. */
#define XKB_LOCK_CAPS 2u

static uint8_t side(uint8_t current, bool held, uint8_t both)
{
    if (!held)
        return 0;
    return current & both ? current & both : both & 0x0F;
}

static void keyboard_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)data;
    (void)k;
    (void)serial;
    (void)latched;
    (void)group;
    caps_lock = locked & XKB_LOCK_CAPS;
    mods = side(mods, depressed & 1, VB_MOD_SHIFT) | side(mods, depressed & 4, VB_MOD_CTRL) | side(mods, depressed & 8, VB_MOD_ALT) |
           side(mods, depressed & 64, VB_MOD_GUI);
}

static void keyboard_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
    (void)data;
    (void)k;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat,
};

static void offer_clear(struct offer *o)
{
    if (o->offer)
        wl_data_offer_destroy(o->offer);
    free(o->mime);
    free(o->text_mime);
    memset(o, 0, sizeof(*o));
}

static void offer_mime(void *data, struct wl_data_offer *offer, const char *mime)
{
    (void)data;
    if (incoming.offer != offer)
        return;
    if (!strncmp(mime, OWNER_MIME, sizeof(OWNER_MIME) - 1)) {
        incoming.own = atoi(mime + sizeof(OWNER_MIME) - 1) == (int)getpid();
        return;
    }
    if (!incoming.mime)
        incoming.mime = strdup(mime);
    if (!incoming.text_mime && (!strcmp(mime, VB_MIME_TEXT) || !strcmp(mime, "text/plain") ||
                                !strcmp(mime, "UTF8_STRING")))
        incoming.text_mime = strdup(mime);
}

static void offer_actions(void *data, struct wl_data_offer *offer, uint32_t actions)
{
    (void)data;
    if (incoming.offer == offer)
        incoming.actions = actions;
}

static void offer_action(void *data, struct wl_data_offer *offer, uint32_t action)
{
    (void)data;
    (void)offer;
    (void)action;
}

static const struct wl_data_offer_listener offer_listener = {
    .offer = offer_mime, .source_actions = offer_actions, .action = offer_action};

static void device_offer(void *data, struct wl_data_device *device, struct wl_data_offer *offer)
{
    (void)data;
    (void)device;
    offer_clear(&incoming);
    incoming.offer = offer;
    wl_data_offer_add_listener(offer, &offer_listener, NULL);
}

static int offer_read(struct offer *o, const char *mime, unsigned char **out, size_t *size)
{
    int fds[2];
    if (!o->offer || !mime || pipe2(fds, O_CLOEXEC) < 0)
        return -1;
    wl_data_offer_receive(o->offer, mime, fds[1]);
    flush();
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    unsigned char *data = NULL;
    size_t length = 0, capacity = 0;
    uint64_t deadline = now_ms() + TRANSFER_MS;
    int result = -1;
    for (;;) {
        if (length + 1 >= capacity) {
            size_t grown_to = capacity ? capacity * 2 : 4096;
            unsigned char *grown = realloc(data, grown_to);
            if (!grown)
                break;
            data = grown;
            capacity = grown_to;
        }
        ssize_t got = read(fds[0], data + length, capacity - length - 1);
        if (got == 0) {
            result = 0;
            break;
        }
        if (got > 0) {
            length += (size_t)got;
            deadline = now_ms() + TRANSFER_MS;
            continue;
        }
        if (errno == EINTR)
            continue;
        uint64_t now = now_ms();
        struct pollfd p = {.fd = fds[0], .events = POLLIN};
        if (errno != EAGAIN || now >= deadline || poll(&p, 1, (int)(deadline - now)) == 0)
            break;
    }
    close(fds[0]);
    if (result < 0) {
        free(data);
        return -1;
    }
    data[length] = 0;
    *out = data;
    *size = length;
    return 0;
}

static void payload_clear(struct payload *p)
{
    if (p->source)
        wl_data_source_destroy(p->source);
    free(p->mime);
    free(p->data);
    memset(p, 0, sizeof(*p));
}

static bool payload_fill(struct payload *p, const char *mime, const void *data, size_t size)
{
    payload_clear(p);
    p->mime = strdup(mime);
    p->data = malloc(size + 1);
    if (!p->mime || !p->data) {
        payload_clear(p);
        return false;
    }
    if (size)
        memcpy(p->data, data, size);
    p->data[size] = 0;
    p->size = size;
    return true;
}

static int payload_copy(const struct payload *p, void **data, size_t *size)
{
    unsigned char *copy = p->data ? malloc(p->size + 1) : NULL;
    if (!copy)
        return -1;
    memcpy(copy, p->data, p->size + 1);
    *data = copy;
    *size = p->size;
    return 0;
}

static void device_enter(void *data, struct wl_data_device *device, uint32_t serial, struct wl_surface *surface,
                         wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *offer)
{
    (void)data;
    (void)device;
    offer_clear(&dragged);
    if (offer && incoming.offer == offer) {
        dragged = incoming;
        memset(&incoming, 0, sizeof(incoming));
    }
    drag_window = window_of(surface);
    drag_serial = serial;
    drag_x = wl_fixed_to_int(x);
    drag_y = wl_fixed_to_int(y);
    struct vb_event_ex *event = drag_window ? event_push(VB_EVENT_DND_ENTER, drag_window) : NULL;
    if (event) {
        event->x = drag_x;
        event->y = drag_y;
        copy_text(event->mime, sizeof(event->mime), dragged.mime ? dragged.mime : "");
    }
}

static void device_leave(void *data, struct wl_data_device *device)
{
    (void)data;
    (void)device;
    if (drag_window)
        event_push(VB_EVENT_DND_LEAVE, drag_window);
    drag_window = NULL;
    offer_clear(&dragged);
}

static void device_motion(void *data, struct wl_data_device *device, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)device;
    (void)time;
    drag_x = wl_fixed_to_int(x);
    drag_y = wl_fixed_to_int(y);
    struct vb_event_ex *event = drag_window ? event_push(VB_EVENT_DND_MOTION, drag_window) : NULL;
    if (event) {
        event->x = drag_x;
        event->y = drag_y;
    }
}

static void device_drop(void *data, struct wl_data_device *device)
{
    (void)data;
    (void)device;
    struct vb_event_ex *event = drag_window ? event_push(VB_EVENT_DND_DROP, drag_window) : NULL;
    if (event) {
        event->x = drag_x;
        event->y = drag_y;
        copy_text(event->mime, sizeof(event->mime), dragged.mime ? dragged.mime : "");
        unsigned char *bytes = NULL;
        if (dragged.own)
            payload_copy(&drag_data, &event->data, &event->size);
        else if (offer_read(&dragged, dragged.mime, &bytes, &event->size) == 0)
            event->data = bytes;
    }
    if (dragged.offer)
        wl_data_offer_finish(dragged.offer);
    drag_window = NULL;
    offer_clear(&dragged);
}

static void device_selection(void *data, struct wl_data_device *device, struct wl_data_offer *offer)
{
    (void)data;
    (void)device;
    offer_clear(&selection);
    if (offer && incoming.offer == offer) {
        selection = incoming;
        memset(&incoming, 0, sizeof(incoming));
    }
    struct vb_event_ex *event = event_push(VB_EVENT_CLIPBOARD_CHANGED, NULL);
    if (event) {
        event->accepted = selection.offer != NULL;
        event->own = selection.own;
        copy_text(event->mime, sizeof(event->mime), selection.mime ? selection.mime : "");
    }
}

static const struct wl_data_device_listener device_listener = {
    .data_offer = device_offer,
    .enter = device_enter,
    .leave = device_leave,
    .motion = device_motion,
    .drop = device_drop,
    .selection = device_selection,
};

static void source_target(void *data, struct wl_data_source *source, const char *mime)
{
    (void)data;
    (void)source;
    (void)mime;
}

static void source_send(void *data, struct wl_data_source *source, const char *mime, int32_t fd)
{
    (void)source;
    (void)mime;
    const struct payload *p = data;
    struct sigaction ignore, old;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ignore, &old);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    size_t done = 0;
    while (done < p->size) {
        ssize_t n = write(fd, p->data + done, p->size - done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        struct pollfd wait = {.fd = fd, .events = POLLOUT};
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0 || errno != EAGAIN || poll(&wait, 1, TRANSFER_MS) <= 0)
            break;
    }
    close(fd);
    sigaction(SIGPIPE, &old, NULL);
}

static void drag_finished(bool accepted, bool cancelled)
{
    struct vb_event_ex *event = drag_source ? event_push(VB_EVENT_DND_FINISHED, drag_source) : NULL;
    if (event) {
        event->accepted = accepted;
        event->cancelled = cancelled;
    }
    drag_source = NULL;
    payload_clear(&drag_data);
}

static void source_cancelled(void *data, struct wl_data_source *source)
{
    struct payload *p = data;
    if (p->source != source)
        return;
    if (p == &drag_data)
        drag_finished(false, true);
    else
        payload_clear(p);
}

static void source_drop_performed(void *data, struct wl_data_source *source)
{
    (void)data;
    (void)source;
}

static void source_dnd_finished(void *data, struct wl_data_source *source)
{
    (void)source;
    if (data == &drag_data)
        drag_finished(true, false);
}

static void source_action(void *data, struct wl_data_source *source, uint32_t action)
{
    (void)data;
    (void)source;
    (void)action;
}

static const struct wl_data_source_listener source_listener = {
    .target = source_target,
    .send = source_send,
    .cancelled = source_cancelled,
    .dnd_drop_performed = source_drop_performed,
    .dnd_finished = source_dnd_finished,
    .action = source_action,
};

static bool payload_publish(struct payload *p)
{
    char owner[sizeof(OWNER_MIME) + 16];
    p->source = wl_data_device_manager_create_data_source(data_manager);
    if (!p->source)
        return false;
    wl_data_source_add_listener(p->source, &source_listener, p);
    snprintf(owner, sizeof(owner), "%s%d", OWNER_MIME, (int)getpid());
    wl_data_source_offer(p->source, owner);
    wl_data_source_offer(p->source, p->mime);
    if (!strcmp(p->mime, VB_MIME_TEXT)) {
        wl_data_source_offer(p->source, "text/plain");
        wl_data_source_offer(p->source, "UTF8_STRING");
    }
    return true;
}

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void shell_screen(void *data, struct purec_shell_v1 *s, int32_t width, int32_t height, int32_t scale)
{
    (void)data;
    (void)s;
    screen_w = width;
    screen_h = height;
    screen_scale = scale > 0 ? scale : 100;
    struct vb_event_ex *event = started ? event_push(VB_EVENT_SCREEN, NULL) : NULL;
    if (event) {
        event->width = width;
        event->height = height;
        event->scale = screen_scale;
    }
}

static void shell_workarea(void *data, struct purec_shell_v1 *s, int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)data;
    (void)s;
    work_x = x;
    work_y = y;
    work_w = width;
    work_h = height;
    struct vb_event_ex *event = event_push(VB_EVENT_WORKAREA, NULL);
    if (event) {
        event->x = x;
        event->y = y;
    }
}

static void shell_task(void *data, struct purec_shell_v1 *s, uint32_t id, uint32_t state, const char *title)
{
    (void)data;
    (void)s;
    struct vb_event_ex *event = event_push(VB_EVENT_TASK, NULL);
    if (event) {
        event->task_id = id;
        event->task_flags = state;
        copy_text(event->title, sizeof(event->title), title);
    }
}

static void shell_task_gone(void *data, struct purec_shell_v1 *s, uint32_t id)
{
    (void)data;
    (void)s;
    struct vb_event_ex *event = event_push(VB_EVENT_TASK_GONE, NULL);
    if (event)
        event->task_id = id;
}

static void shell_mode_failed(void *data, struct purec_shell_v1 *s)
{
    (void)data;
    (void)s;
    struct vb_event_ex *event = event_push(VB_EVENT_MODE_FAILED, NULL);
    if (event) {
        event->width = screen_w;
        event->height = screen_h;
        event->scale = screen_scale;
    }
}

static const struct purec_shell_v1_listener shell_listener = {
    .screen = shell_screen,
    .workarea = shell_workarea,
    .task = shell_task,
    .task_gone = shell_task_gone,
    .mode_failed = shell_mode_failed,
};

static uint32_t least(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static void global_add(void *data, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version)
{
    (void)data;
    if (!strcmp(interface, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, least(version, 4));
    else if (!strcmp(interface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, wl_seat_interface.name))
        seat = wl_registry_bind(r, name, &wl_seat_interface, least(version, 10));
    else if (!strcmp(interface, xdg_wm_base_interface.name))
        wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(interface, purec_shell_v1_interface.name))
        shell = wl_registry_bind(r, name, &purec_shell_v1_interface, 1);
    else if (!strcmp(interface, wl_data_device_manager_interface.name))
        data_manager = wl_registry_bind(r, name, &wl_data_device_manager_interface, least(version, 3));
}

static void global_remove(void *data, struct wl_registry *r, uint32_t name)
{
    (void)data;
    (void)r;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {.global = global_add, .global_remove = global_remove};

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t capabilities)
{
    (void)data;
    (void)s;
    (void)capabilities;
}

static void seat_name(void *data, struct wl_seat *s, const char *name)
{
    (void)data;
    (void)s;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {.capabilities = seat_capabilities, .name = seat_name};

int vb_fd(void)
{
    return display ? wl_display_get_fd(display) : -1;
}

int vb_connect(void)
{
    if (display)
        return 0;
    if (getenv("WAYLAND_DISPLAY"))
        display = wl_display_connect(NULL);
    if (!display)
        display = wl_display_connect(VB_WAYLAND_SOCKET);
    if (!display)
        return -1;
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    if (wl_display_roundtrip(display) < 0 || !compositor || !shm || !seat || !wm || !shell || !data_manager) {
        vb_disconnect();
        return -1;
    }
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    purec_shell_v1_add_listener(shell, &shell_listener, NULL);
    wl_seat_add_listener(seat, &seat_listener, NULL);
    pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
    data_device = wl_data_device_manager_get_data_device(data_manager, seat);
    wl_data_device_add_listener(data_device, &device_listener, NULL);
    if (wl_display_roundtrip(display) < 0) {
        vb_disconnect();
        return -1;
    }
    started = true;
    return 0;
}

static void window_free(struct vb_window *w)
{
    struct vb_window **link = &windows;
    while (*link && *link != w)
        link = &(*link)->next;
    if (*link)
        *link = w->next;
    events_forget(w);
    if (pointer_window == w)
        pointer_window = NULL;
    if (keyboard_window == w)
        keyboard_window = NULL;
    if (drag_window == w)
        drag_window = NULL;
    if (drag_source == w)
        drag_source = NULL;
    if (w->window)
        purec_window_v1_destroy(w->window);
    if (w->toplevel)
        xdg_toplevel_destroy(w->toplevel);
    if (w->xdg)
        xdg_surface_destroy(w->xdg);
    if (w->surface)
        wl_surface_destroy(w->surface);
    if (w->buffer)
        wl_buffer_destroy(w->buffer);
    if (w->pixels)
        munmap(w->pixels, w->bytes);
    free(w);
}

void vb_disconnect(void)
{
    while (windows)
        window_free(windows);
    offer_clear(&incoming);
    offer_clear(&selection);
    offer_clear(&dragged);
    payload_clear(&clip);
    payload_clear(&drag_data);
#define DROP(object, destroy) \
    if (object) \
        destroy(object); \
    object = NULL
    DROP(data_device, wl_data_device_destroy);
    DROP(data_manager, wl_data_device_manager_destroy);
    DROP(pointer, wl_pointer_destroy);
    DROP(keyboard, wl_keyboard_destroy);
    DROP(seat, wl_seat_destroy);
    DROP(shell, purec_shell_v1_destroy);
    DROP(wm, xdg_wm_base_destroy);
    DROP(shm, wl_shm_destroy);
    DROP(compositor, wl_compositor_destroy);
    DROP(registry, wl_registry_destroy);
    DROP(display, wl_display_disconnect);
#undef DROP
    for (size_t i = 0; i < queue_count; i++)
        free(queue[(queue_head + i) % queue_cap].data);
    free(queue);
    queue = NULL;
    queue_head = queue_count = queue_cap = 0;
    started = broken = pointer_moved = false;
    buttons = buttons_changed = 0;
    mods = 0;
}

void vb_screen_size(int *width, int *height)
{
    if (width)
        *width = screen_w;
    if (height)
        *height = screen_h;
}

void vb_work_area(int *x, int *y, int *width, int *height)
{
    if (x)
        *x = work_x;
    if (y)
        *y = work_y;
    if (width)
        *width = work_w;
    if (height)
        *height = work_h;
}

static void window_configure(struct vb_window *w)
{
    int width = w->next_width, height = w->next_height;
    bool resized = width > 0 && height > 0 && (width != w->told_width || height != w->told_height);
    if (!resized && w->next_state == w->state)
        return;
    struct vb_event_ex *event = event_push(VB_EVENT_CONFIGURE, w);
    if (!event)
        return;
    event->x = w->told_x = w->x;
    event->y = w->told_y = w->y;
    event->width = width;
    event->height = height;
    event->state = w->state = w->next_state;
    if (width > 0 && height > 0) {
        w->told_width = width;
        w->told_height = height;
    }
}

static void surface_configure(void *data, struct xdg_surface *xdg, uint32_t serial)
{
    struct vb_window *w = data;
    xdg_surface_ack_configure(xdg, serial);
    if (w->configured)
        window_configure(w);
    w->configured = true;
}

static const struct xdg_surface_listener surface_listener = {.configure = surface_configure};

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t width, int32_t height,
                               struct wl_array *states)
{
    (void)t;
    struct vb_window *w = data;
    w->next_width = width;
    w->next_height = height;
    w->next_state = VB_STATE_NORMAL;
    uint32_t *state;
    wl_array_for_each(state, states)
    {
        if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN)
            w->next_state = VB_STATE_FULLSCREEN;
        else if (*state == XDG_TOPLEVEL_STATE_MAXIMIZED && w->next_state == VB_STATE_NORMAL)
            w->next_state = VB_STATE_MAXIMIZED;
    }
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    event_push(VB_EVENT_CLOSE, data);
}

static const struct xdg_toplevel_listener toplevel_listener = {.configure = toplevel_configure,
                                                               .close = toplevel_close};

static void window_placed(void *data, struct purec_window_v1 *window, uint32_t id, int32_t x, int32_t y)
{
    (void)window;
    struct vb_window *w = data;
    w->id = id;
    w->x = x;
    w->y = y;
    if (!w->configured || (x == w->told_x && y == w->told_y)) {
        w->told_x = x;
        w->told_y = y;
        return;
    }
    struct vb_event_ex *event = event_push(VB_EVENT_CONFIGURE, w);
    if (!event)
        return;
    event->x = w->told_x = x;
    event->y = w->told_y = y;
    event->state = w->state;
}

static void window_dismissed(void *data, struct purec_window_v1 *window)
{
    (void)window;
    event_push(VB_EVENT_POPUP_DONE, data);
}

static const struct purec_window_v1_listener window_listener = {.placed = window_placed,
                                                                .dismissed = window_dismissed};

static bool window_buffer(struct vb_window *w, int width, int height)
{
    size_t bytes = (size_t)width * (size_t)height * 4;
    int fd = memfd_create("vb", MFD_CLOEXEC);
    if (fd < 0)
        return false;
    void *map = MAP_FAILED;
    if (ftruncate(fd, (off_t)bytes) == 0)
        map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED || !map) {
        close(fd);
        return false;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)bytes);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (w->buffer)
        wl_buffer_destroy(w->buffer);
    if (w->pixels)
        munmap(w->pixels, w->bytes);
    w->buffer = buffer;
    w->pixels = map;
    w->bytes = bytes;
    w->width = w->told_width = width;
    w->height = w->told_height = height;
    w->fresh = true;
    return true;
}

struct vb_window *vb_window_create_role(int x, int y, int width, int height, const char *title, int role)
{
    if (vb_connect() < 0 || width <= 0 || height <= 0 || width > VB_MAX_SIZE || height > VB_MAX_SIZE)
        return NULL;
    struct vb_window *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->role = role;
    w->next = windows;
    windows = w;
    if (!window_buffer(w, width, height)) {
        window_free(w);
        return NULL;
    }
    w->surface = wl_compositor_create_surface(compositor);
    if (role == VB_ROLE_NORMAL) {
        w->xdg = xdg_wm_base_get_xdg_surface(wm, w->surface);
        xdg_surface_add_listener(w->xdg, &surface_listener, w);
        w->toplevel = xdg_surface_get_toplevel(w->xdg);
        xdg_toplevel_add_listener(w->toplevel, &toplevel_listener, w);
        if (title)
            xdg_toplevel_set_title(w->toplevel, title);
    }
    w->window = purec_shell_v1_get_window(shell, w->surface, (uint32_t)role, x, y, width, height);
    purec_window_v1_add_listener(w->window, &window_listener, w);
    if (role == VB_ROLE_NORMAL)
        wl_surface_commit(w->surface);
    else
        w->configured = true;
    if (wl_display_roundtrip(display) < 0 || !w->configured) {
        broken = wl_display_get_error(display) != 0;
        window_free(w);
        return NULL;
    }
    return w;
}

struct vb_window *vb_window_create_at(int x, int y, int width, int height, const char *title)
{
    return vb_window_create_role(x, y, width, height, title, VB_ROLE_NORMAL);
}

struct vb_window *vb_window_create(int width, int height, const char *title)
{
    return vb_window_create_at(-1, -1, width, height, title);
}

uint32_t vb_window_id(const struct vb_window *w)
{
    return w ? w->id : 0;
}

void vb_window_position(const struct vb_window *w, int *x, int *y)
{
    if (x)
        *x = w ? w->x : 0;
    if (y)
        *y = w ? w->y : 0;
}

void vb_tasks_subscribe(void)
{
    if (!shell)
        return;
    purec_shell_v1_watch_tasks(shell);
    flush();
}

void vb_task_activate(uint32_t id)
{
    if (!shell)
        return;
    purec_shell_v1_activate_task(shell, id);
    flush();
}

void vb_task_minimize(uint32_t id)
{
    if (!shell)
        return;
    purec_shell_v1_minimize_task(shell, id);
    flush();
}

void vb_window_destroy(struct vb_window *w)
{
    if (!w)
        return;
    window_free(w);
    flush();
}

uint32_t *vb_window_pixels(struct vb_window *w)
{
    return w ? w->pixels : NULL;
}

int vb_window_width(const struct vb_window *w)
{
    return w ? w->width : 0;
}

int vb_window_height(const struct vb_window *w)
{
    return w ? w->height : 0;
}

void vb_window_damage(struct vb_window *w, int x, int y, int width, int height)
{
    if (!w || !display || (!w->fresh && (width <= 0 || height <= 0)))
        return;
    wl_surface_attach(w->surface, w->buffer, 0, 0);
    if (w->fresh)
        wl_surface_damage(w->surface, 0, 0, w->width, w->height);
    else
        wl_surface_damage(w->surface, x, y, width, height);
    w->fresh = false;
    wl_surface_commit(w->surface);
    flush();
}

void vb_window_damage_all(struct vb_window *w)
{
    if (w)
        vb_window_damage(w, 0, 0, w->width, w->height);
}

void vb_window_title(struct vb_window *w, const char *title)
{
    if (!w || !w->toplevel || !title)
        return;
    xdg_toplevel_set_title(w->toplevel, title);
    flush();
}

void vb_window_move(struct vb_window *w)
{
    if (!w || !w->toplevel)
        return;
    xdg_toplevel_move(w->toplevel, seat, press_serial);
    flush();
}

void vb_window_raise(struct vb_window *w)
{
    if (!w)
        return;
    purec_window_v1_raise(w->window);
    flush();
}

int vb_server_version(void)
{
    return VB_PROTO_VERSION;
}

void vb_set_mode(int width, int height)
{
    vb_set_mode_scale(width, height, 0);
}

int vb_set_mode_scale(int width, int height, int scale)
{
    if (!shell)
        return -1;
    purec_shell_v1_set_mode(shell, width, height, scale);
    flush();
    return 0;
}

int vb_screen_scale(void)
{
    return screen_scale;
}

int vb_window_move_to(struct vb_window *w, int x, int y)
{
    if (!w)
        return -1;
    purec_window_v1_move_to(w->window, x, y);
    flush();
    w->x = w->told_x = x;
    w->y = w->told_y = y;
    return 0;
}

int vb_clipboard_set(const char *mime, const void *data, size_t size)
{
    if (!display || (!data && size) || !payload_fill(&clip, mime ? mime : VB_MIME_TEXT, data, size))
        return -1;
    if (!payload_publish(&clip)) {
        payload_clear(&clip);
        return -1;
    }
    wl_data_device_set_selection(data_device, clip.source, input_serial);
    return wl_display_roundtrip(display) < 0 || !clip.source ? -1 : 0;
}

int vb_clipboard_set_text(const char *text)
{
    return vb_clipboard_set(VB_MIME_TEXT, text, text ? strlen(text) : 0);
}

int vb_clipboard_clear(void)
{
    if (!display)
        return -1;
    wl_data_device_set_selection(data_device, NULL, input_serial);
    payload_clear(&clip);
    return wl_display_roundtrip(display) < 0 ? -1 : 0;
}

int vb_clipboard_request(const char *mime, char *mime_out, size_t mime_size, void **data, size_t *size)
{
    if (!display || !data || !size || wl_display_roundtrip(display) < 0)
        return -1;
    const char *have = selection.mime;
    if (!selection.offer || !have)
        return -1;
    bool text = mime && !strcmp(mime, VB_MIME_TEXT);
    if (text && selection.text_mime)
        have = selection.text_mime;
    else if (mime && mime[0] && strcmp(mime, have) != 0)
        return -1;
    if (mime_out && mime_size)
        copy_text(mime_out, mime_size, text ? VB_MIME_TEXT : have);
    if (selection.own)
        return payload_copy(&clip, data, size);
    unsigned char *bytes = NULL;
    if (offer_read(&selection, have, &bytes, size) < 0)
        return -1;
    *data = bytes;
    return 0;
}

char *vb_clipboard_request_text(void)
{
    void *data = NULL;
    size_t size = 0;
    if (vb_clipboard_request(VB_MIME_TEXT, NULL, 0, &data, &size) < 0)
        return NULL;
    return data;
}

int vb_dnd_start(struct vb_window *source, const char *mime, const void *data, size_t size)
{
    if (!source || !display || drag_source || !buttons || (!data && size) ||
        !payload_fill(&drag_data, mime ? mime : VB_MIME_TEXT, data, size))
        return -1;
    if (!payload_publish(&drag_data)) {
        payload_clear(&drag_data);
        return -1;
    }
    drag_source = source;
    wl_data_source_set_actions(drag_data.source, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(data_device, drag_data.source, source->surface, NULL, press_serial);
    flush();
    return 0;
}

void vb_dnd_reply(struct vb_window *target, bool accept)
{
    if (!target || target != drag_window || !dragged.offer)
        return;
    wl_data_offer_accept(dragged.offer, drag_serial, accept ? dragged.mime : NULL);
    if (wl_data_offer_get_version(dragged.offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        uint32_t action = accept ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        wl_data_offer_set_actions(dragged.offer, action, action);
    }
    flush();
}

void vb_event_release(struct vb_event_ex *event)
{
    if (!event)
        return;
    free(event->data);
    event->data = NULL;
    event->size = 0;
}

int vb_window_resize(struct vb_window *w, int width, int height)
{
    if (!w || !display || width <= 0 || height <= 0 || width > VB_MAX_SIZE || height > VB_MAX_SIZE)
        return -1;
    if (width == w->width && height == w->height)
        return 0;
    return window_buffer(w, width, height) ? 0 : -1;
}

void vb_window_set_state(struct vb_window *w, int state)
{
    if (!w || !w->toplevel)
        return;
    if (state == VB_STATE_MINIMIZED)
        xdg_toplevel_set_minimized(w->toplevel);
    else if (state == VB_STATE_FULLSCREEN)
        xdg_toplevel_set_fullscreen(w->toplevel, NULL);
    else if (w->state == VB_STATE_FULLSCREEN)
        xdg_toplevel_unset_fullscreen(w->toplevel);
    if (state == VB_STATE_MAXIMIZED)
        xdg_toplevel_set_maximized(w->toplevel);
    else if (state == VB_STATE_NORMAL)
        xdg_toplevel_unset_maximized(w->toplevel);
    flush();
}

void vb_window_start_resize(struct vb_window *w, uint32_t edges)
{
    bool across = (edges & VB_EDGE_LEFT) && (edges & VB_EDGE_RIGHT);
    bool along = (edges & VB_EDGE_TOP) && (edges & VB_EDGE_BOTTOM);
    if (!w || !w->toplevel || !(edges & 15u) || across || along)
        return;
    uint32_t edge = (edges & VB_EDGE_TOP ? XDG_TOPLEVEL_RESIZE_EDGE_TOP : 0) |
                    (edges & VB_EDGE_BOTTOM ? XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM : 0) |
                    (edges & VB_EDGE_LEFT ? XDG_TOPLEVEL_RESIZE_EDGE_LEFT : 0) |
                    (edges & VB_EDGE_RIGHT ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : 0);
    xdg_toplevel_resize(w->toplevel, seat, press_serial, edge);
    flush();
}

void vb_window_set_cursor(struct vb_window *w, int cursor)
{
    if (!w || cursor < 0 || cursor >= VB_CURSOR_COUNT)
        return;
    purec_window_v1_set_shape(w->window, (uint32_t)cursor);
    flush();
}

void *vb_window_user(struct vb_window *w)
{
    return w ? w->user : NULL;
}

void vb_window_set_user(struct vb_window *w, void *user)
{
    if (w)
        w->user = user;
}

static int pump(int timeout_ms)
{
    while (wl_display_prepare_read(display) != 0)
        if (wl_display_dispatch_pending(display) < 0)
            return -1;
    if (queue_count) {
        wl_display_cancel_read(display);
        return 1;
    }
    flush();
    struct pollfd p = {.fd = wl_display_get_fd(display), .events = POLLIN};
    int ready = poll(&p, 1, timeout_ms);
    if (ready <= 0) {
        int error = errno;
        wl_display_cancel_read(display);
        return ready == 0 || error == EINTR ? 0 : -1;
    }
    if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0)
        return -1;
    return 1;
}

int vb_next_event_ex(struct vb_event_ex *event, int timeout_ms)
{
    memset(event, 0, sizeof(*event));
    for (struct vb_window *w = windows; w; w = w->next)
        if (w->fresh)
            vb_window_damage_all(w);
    uint64_t deadline = timeout_ms > 0 ? now_ms() + (uint64_t)timeout_ms : 0;
    bool polled = false;
    while (display && !broken && !queue_count) {
        int left = timeout_ms;
        if (timeout_ms > 0) {
            uint64_t now = now_ms();
            left = now < deadline ? (int)(deadline - now) : 0;
        }
        if (polled && left == 0)
            return 0;
        polled = true;
        if (pump(left) < 0)
            broken = true;
    }
    if (!queue_count) {
        event->type = VB_EVENT_DISCONNECT;
        return -1;
    }
    *event = queue[queue_head];
    queue_head = (queue_head + 1) % queue_cap;
    queue_count--;
    return 1;
}

int vb_next_event(struct vb_event *event, int timeout_ms)
{
    struct vb_event_ex ex;
    int r = vb_next_event_ex(&ex, timeout_ms);
    vb_event_release(&ex);
    if (r != 0)
        memcpy(event, &ex, sizeof(*event));
    return r;
}

bool vb_caps_lock(void)
{
    return caps_lock;
}

char vb_key_char(const struct vb_event *e)
{
    static const char lower[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
    static const char upper[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";
    if (!e || e->type != VB_EVENT_KEY || !e->pressed)
        return 0;
    int k = e->key;
    if (k < 0x04 || k > 0x38)
        return 0;
    bool shift = e->mods & VB_MOD_SHIFT;
    /* Caps Lock переворачивает Shift, но только у букв. */
    if (caps_lock && k <= 0x1D)
        shift = !shift;
    return (shift ? upper : lower)[k - 0x04];
}

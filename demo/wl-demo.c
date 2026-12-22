#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define KEY_ESC 1
#define KEY_M 50
#define BTN_RIGHT 0x111

struct buffer {
    struct wl_buffer *buffer;
    uint32_t *pixels;
    size_t size;
    int width, height;
    bool busy;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm;
static struct zxdg_decoration_manager_v1 *decorations;
static struct wl_surface *surface;
static struct xdg_surface *xdg_surface;
static struct xdg_toplevel *toplevel;
static struct wl_surface *popup_surface;
static struct xdg_surface *popup_xdg;
static struct xdg_popup *popup;
static struct buffer buffers[2], popup_buffer;
static int width = 480, height = 320, next_width, next_height;
static int mouse_x = -1, mouse_y = -1, clicks, keys, wheel;
static bool running = true, active, maximized, waiting;
static uint32_t started;

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ((struct buffer *)data)->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

static void buffer_free(struct buffer *b)
{
    if (b->buffer)
        wl_buffer_destroy(b->buffer);
    if (b->pixels)
        munmap(b->pixels, b->size);
    memset(b, 0, sizeof(*b));
}

static bool buffer_prepare(struct buffer *b, int w, int h, uint32_t format)
{
    if (b->buffer && b->width == w && b->height == h)
        return true;
    buffer_free(b);
    b->size = (size_t)w * (size_t)h * 4;
    int fd = memfd_create("wl-demo", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)b->size) < 0)
        return false;
    b->pixels = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (b->pixels == MAP_FAILED) {
        b->pixels = NULL;
        close(fd);
        return false;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)b->size);
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    b->width = w;
    b->height = h;
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    return true;
}

static void draw(uint32_t time);

static void frame_done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)data;
    wl_callback_destroy(callback);
    waiting = false;
    draw(time);
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void draw(uint32_t time)
{
    struct buffer *b = !buffers[0].busy ? &buffers[0] : !buffers[1].busy ? &buffers[1] : NULL;
    if (waiting || !b || !buffer_prepare(b, width, height, WL_SHM_FORMAT_XRGB8888))
        return;
    if (!started)
        started = time;
    int shift = (int)((time - started) / 16);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            uint32_t red = (uint32_t)(x * 200 / width) + 30, blue = (uint32_t)(y * 200 / height) + 30;
            uint32_t band = (uint32_t)((x + y + shift) & 63) < 8 ? 40 : 0;
            int dx = x - mouse_x, dy = y - mouse_y;
            bool dot = mouse_x >= 0 && dx * dx + dy * dy < 144;
            b->pixels[(size_t)y * (size_t)width + (size_t)x] =
                dot ? (clicks & 1 ? 0xFFF9E2AFu : 0xFFFFFFFFu) : (red << 16) | ((40 + band) << 8) | blue;
        }
    for (int i = 0; i < clicks + keys && i * 14 + 20 < width; i++)
        for (int y = 10; y < 20; y++)
            for (int x = 0; x < 10; x++)
                b->pixels[(size_t)y * (size_t)width + (size_t)(10 + i * 14 + x)] = i < clicks ? 0xA6E3A1u : 0x89B4FAu;
    wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, NULL);
    waiting = true;
    wl_surface_attach(surface, b->buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    b->busy = true;
}

static void surface_configure(void *data, struct xdg_surface *xdg, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(xdg, serial);
    if (next_width > 0 && next_height > 0) {
        width = next_width;
        height = next_height;
    }
    draw(started);
}

static const struct xdg_surface_listener surface_listener = {.configure = surface_configure};

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
    (void)data;
    (void)t;
    next_width = w;
    next_height = h;
    active = maximized = false;
    uint32_t *state;
    wl_array_for_each(state, states)
    {
        active |= *state == XDG_TOPLEVEL_STATE_ACTIVATED;
        maximized |= *state == XDG_TOPLEVEL_STATE_MAXIMIZED;
    }
    printf("wl-demo: configure %dx%d active=%d maximized=%d\n", (int)w, (int)h, active, maximized);
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)data;
    (void)t;
    printf("wl-demo: close\n");
    running = false;
}

static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h)
{
    (void)data;
    (void)t;
    (void)w;
    (void)h;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close, .configure_bounds = toplevel_bounds};

static void popup_close(void)
{
    if (!popup)
        return;
    xdg_popup_destroy(popup);
    xdg_surface_destroy(popup_xdg);
    wl_surface_destroy(popup_surface);
    buffer_free(&popup_buffer);
    popup = NULL;
}

static void popup_surface_configure(void *data, struct xdg_surface *xdg, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(xdg, serial);
    if (!buffer_prepare(&popup_buffer, 180, 120, WL_SHM_FORMAT_ARGB8888))
        return;
    for (int i = 0; i < 180 * 120; i++)
        popup_buffer.pixels[i] = (i / 180) % 30 < 1 ? 0xE0585B70u : 0xC01A1A28u;
    wl_surface_attach(popup_surface, popup_buffer.buffer, 0, 0);
    wl_surface_damage_buffer(popup_surface, 0, 0, 180, 120);
    wl_surface_commit(popup_surface);
}

static const struct xdg_surface_listener popup_surface_listener = {.configure = popup_surface_configure};

static void popup_configure(void *data, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)data;
    (void)p;
    printf("wl-demo: popup at %d,%d %dx%d\n", (int)x, (int)y, (int)w, (int)h);
}

static void popup_done(void *data, struct xdg_popup *p)
{
    (void)data;
    (void)p;
    printf("wl-demo: popup dismissed\n");
    popup_close();
}

static const struct xdg_popup_listener popup_listener = {.configure = popup_configure, .popup_done = popup_done};

static void popup_open(uint32_t serial)
{
    popup_close();
    struct xdg_positioner *p = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(p, 180, 120);
    xdg_positioner_set_anchor_rect(p, mouse_x, mouse_y, 1, 1);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
    xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(
        p, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);
    popup_surface = wl_compositor_create_surface(compositor);
    popup_xdg = xdg_wm_base_get_xdg_surface(wm, popup_surface);
    xdg_surface_add_listener(popup_xdg, &popup_surface_listener, NULL);
    popup = xdg_surface_get_popup(popup_xdg, xdg_surface, p);
    xdg_popup_add_listener(popup, &popup_listener, NULL);
    xdg_popup_grab(popup, seat, serial);
    xdg_positioner_destroy(p);
    wl_surface_commit(popup_surface);
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x,
                          wl_fixed_t y)
{
    (void)data;
    (void)p;
    (void)serial;
    if (s != surface)
        return;
    mouse_x = wl_fixed_to_int(x);
    mouse_y = wl_fixed_to_int(y);
    printf("wl-demo: enter %d,%d\n", mouse_x, mouse_y);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    (void)data;
    (void)p;
    (void)serial;
    if (s == surface)
        mouse_x = mouse_y = -1;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data;
    (void)p;
    (void)time;
    if (mouse_x >= 0) {
        mouse_x = wl_fixed_to_int(x);
        mouse_y = wl_fixed_to_int(y);
    }
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)data;
    (void)p;
    (void)time;
    printf("wl-demo: button %x %s\n", (unsigned)button, state ? "down" : "up");
    if (!state)
        return;
    if (button == BTN_RIGHT && mouse_x >= 0)
        popup_open(serial);
    else if (popup)
        popup_close();
    else
        clicks++;
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data;
    (void)p;
    (void)time;
    (void)axis;
    wheel += wl_fixed_to_int(value);
    printf("wl-demo: wheel %d\n", wheel);
}

static const struct wl_pointer_listener pointer_listener = {.enter = pointer_enter,
                                                            .leave = pointer_leave,
                                                            .motion = pointer_motion,
                                                            .button = pointer_button,
                                                            .axis = pointer_axis};

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
    (void)data;
    (void)k;
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    printf("wl-demo: keymap format=%u size=%u valid=%d\n", (unsigned)format, (unsigned)size,
           map != MAP_FAILED && !strncmp(map, "xkb_keymap", 10) && !map[size - 1]);
    if (map != MAP_FAILED)
        munmap(map, size);
    close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                           struct wl_array *held)
{
    (void)data;
    (void)k;
    (void)serial;
    (void)held;
    printf("wl-demo: keyboard enter %s\n", s == surface ? "window" : "popup");
}

static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
    (void)data;
    (void)k;
    (void)serial;
    (void)s;
}

static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state)
{
    (void)data;
    (void)k;
    (void)serial;
    (void)time;
    printf("wl-demo: key %u %s\n", (unsigned)key, state ? "down" : "up");
    if (!state)
        return;
    keys++;
    if (key == KEY_ESC)
        running = false;
    if (key == KEY_M && maximized)
        xdg_toplevel_unset_maximized(toplevel);
    else if (key == KEY_M)
        xdg_toplevel_set_maximized(toplevel);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)data;
    (void)k;
    (void)serial;
    (void)latched;
    (void)group;
    printf("wl-demo: modifiers %x locked %x\n", (unsigned)depressed, (unsigned)locked);
}

static const struct wl_keyboard_listener keyboard_listener = {.keymap = keyboard_keymap,
                                                              .enter = keyboard_enter,
                                                              .leave = keyboard_leave,
                                                              .key = keyboard_key,
                                                              .modifiers = keyboard_modifiers};

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void global_add(void *data, struct wl_registry *registry, uint32_t name, const char *interface,
                       uint32_t version)
{
    (void)data;
    printf("wl-demo: global %s v%u\n", interface, (unsigned)version);
    if (!strcmp(interface, wl_compositor_interface.name))
        compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
    else if (!strcmp(interface, wl_shm_interface.name))
        shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, wl_seat_interface.name))
        seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
    else if (!strcmp(interface, xdg_wm_base_interface.name))
        wm = wl_registry_bind(registry, name, &xdg_wm_base_interface, version < 4 ? version : 4);
    else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name))
        decorations = wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {.global = global_add, .global_remove = global_remove};

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, BUFSIZ);
    display = wl_display_connect(getenv("WAYLAND_DISPLAY") ? NULL : "/run/wayland-0");
    if (!display) {
        fprintf(stderr, "wl-demo: no Wayland display\n");
        return 1;
    }
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!compositor || !shm || !seat || !wm) {
        fprintf(stderr, "wl-demo: the compositor lacks a required interface\n");
        return 1;
    }
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    wl_pointer_add_listener(wl_seat_get_pointer(seat), &pointer_listener, NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &keyboard_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    xdg_surface = xdg_wm_base_get_xdg_surface(wm, surface);
    xdg_surface_add_listener(xdg_surface, &surface_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_title(toplevel, argc > 1 ? argv[1] : "Привет, Wayland на PureC OS");
    if (decorations)
        zxdg_decoration_manager_v1_get_toplevel_decoration(decorations, toplevel);
    wl_surface_commit(surface);
    while (running && wl_display_dispatch(display) >= 0)
        ;
    int error = wl_display_get_error(display);
    printf("wl-demo: done error=%d\n", error);
    popup_close();
    buffer_free(&buffers[0]);
    buffer_free(&buffers[1]);
    wl_display_disconnect(display);
    return error ? 1 : 0;
}

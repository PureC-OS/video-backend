#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server.h>

#define TITLE_HEIGHT 30
#define FRAME_BORDER 1
#define RESIZE_MARGIN 6

struct rect {
    int x0, y0, x1, y1;
};

struct region_op {
    struct rect rect;
    bool add;
};

struct region {
    struct region_op *ops;
    size_t count, capacity;
};

struct surface_state {
    bool attached;
    struct wl_resource *buffer;
    struct wl_listener buffer_destroy;
    int dx, dy;
    struct rect damage;
    bool input_set, input_infinite;
    struct region input;
    struct wl_list frames;
    bool geometry_set;
    struct rect geometry;
};

enum surface_role {
    ROLE_NONE,
    ROLE_TOPLEVEL,
    ROLE_POPUP,
    ROLE_SUBSURFACE,
    ROLE_CURSOR,
    ROLE_LAYER
};

struct toplevel;
struct popup;
struct layer;

struct surface {
    struct wl_resource *resource;
    enum surface_role role;
    struct surface_state pending, cached;
    uint32_t *pixels;
    int width, height;
    bool opaque, mapped;
    int offset_x, offset_y;
    bool input_infinite;
    struct region input;
    struct wl_list frames;
    struct rect geometry;
    bool has_geometry;
    struct xdg_surface *xdg;
    struct layer *layer;
    int shape;
    struct surface *parent;
    struct wl_list subs;
    struct wl_list sub_link;
    struct wl_resource *sub_resource;
    bool below, sync;
    int sub_x, sub_y, sub_next_x, sub_next_y;
    bool sub_moved;
    struct wl_list link;
};

struct xdg_surface {
    struct wl_resource *resource;
    struct surface *surface;
    struct toplevel *toplevel;
    struct popup *popup;
    struct wl_list popups;
    struct wl_event_source *idle;
    uint32_t serial;
    bool configured;
};

struct toplevel {
    struct wl_resource *resource;
    struct xdg_surface *xdg;
    struct wl_resource *decoration;
    struct wl_list link;
    char *title;
    uint32_t id;
    struct wl_resource *window;
    int x, y;
    int width, height;
    int min_w, min_h, max_w, max_h;
    bool placed, maximized, fullscreen, minimized, server_frame, resizing;
    struct rect saved, anchor_rect;
    uint32_t anchor;
};

struct popup {
    struct wl_resource *resource;
    struct xdg_surface *xdg;
    struct xdg_surface *parent;
    struct wl_list link;
    int x, y, width, height;
    bool grabbed;
};

struct layer {
    struct wl_resource *resource;
    struct surface *surface;
    uint32_t role, id;
    int x, y;
    struct wl_list link;
};

enum frame_part {
    PART_NONE,
    PART_CLIENT,
    PART_TITLE,
    PART_CLOSE,
    PART_MAXIMIZE,
    PART_MINIMIZE,
    PART_EDGE
};

struct hit {
    struct surface *surface;
    struct toplevel *toplevel;
    struct layer *layer;
    enum frame_part part;
    uint32_t edges;
    double x, y;
};

struct server {
    struct wl_display *display;
    struct wl_event_loop *loop;
    struct wl_list toplevels;
    struct wl_list surfaces;
    struct wl_list layers;
    int width, height, scale;
    struct rect workarea;
    int pointer_x, pointer_y;
    struct surface *cursor;
    int cursor_hot_x, cursor_hot_y;
    bool cursor_hidden;
    int cursor_shape;
    struct toplevel *active;
    struct toplevel *hot;
    enum frame_part hot_part;
};

enum cursor_shape {
    CURSOR_ARROW,
    CURSOR_RESIZE_H,
    CURSOR_RESIZE_V,
    CURSOR_RESIZE_NWSE,
    CURSOR_RESIZE_NESW,
    CURSOR_MOVE,
    CURSOR_DRAG,
    CURSOR_DROP,
    CURSOR_COUNT
};

extern struct server server;

static inline int min_int(int a, int b) { return a < b ? a : b; }
static inline int max_int(int a, int b) { return a > b ? a : b; }
static inline int clamp_int(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline bool rect_empty(const struct rect *r) { return r->x0 >= r->x1 || r->y0 >= r->y1; }

uint32_t now_ms(void);

bool output_init(void);
void output_finish(void);
void output_damage(int x, int y, int width, int height);
void output_damage_all(void);
void output_schedule(void);
void output_pointer_moved(void);
bool output_set_mode(int width, int height, int scale);
void output_fill(struct rect rect, const struct rect *clip, uint32_t color);
void output_text(const char *text, int x, int y, int limit, uint32_t color, const struct rect *clip);
int output_text_width(const char *text);
int output_text_height(void);
void output_pixels(const uint32_t *pixels, int width, int height, struct rect to, const struct rect *clip);
uint32_t *output_snapshot(const struct toplevel *toplevel, struct rect *rect);

void reaper_init(void);
void reaper_finish(void);
void reaper_draw(const struct rect *clip);

void surfaces_init(void);
struct surface *surface_from(struct wl_resource *resource);
bool surface_set_role(struct surface *surface, enum surface_role role, struct wl_resource *error,
                      uint32_t code);
void surface_damage_tree(struct surface *surface, int x, int y);
bool surface_accepts(const struct surface *surface, int x, int y);
struct surface *surface_pick(struct surface *surface, int x, int y, double *sx, double *sy);
bool surface_position(struct surface *surface, int *x, int *y);
void surface_frames_done(struct surface *surface, uint32_t time);
struct rect surface_geometry(const struct surface *surface);

void shell_init(void);
void shell_committed(struct surface *surface);
void shell_unmapped(struct surface *surface);
void shell_surface_gone(struct surface *surface);
void shell_damage(struct toplevel *toplevel);
void shell_activate(struct toplevel *toplevel);
void shell_cycle(void);
void shell_close(struct toplevel *toplevel);
void shell_minimize(struct toplevel *toplevel);
void shell_toggle_maximized(struct toplevel *toplevel);
void shell_resize(struct toplevel *toplevel, struct rect target, uint32_t edges, bool done);
void shell_move(struct toplevel *toplevel, int x, int y);
bool shell_visible(const struct toplevel *toplevel);
struct rect shell_client_rect(const struct toplevel *toplevel);
struct rect shell_frame_rect(const struct toplevel *toplevel);
struct hit shell_hit(int x, int y);
void popup_position(const struct popup *popup, int *x, int *y);
bool popups_dismiss_outside(struct wl_client *client);
struct popup *popup_top_grab(void);
void shell_place(struct toplevel *toplevel, int width, int height);
void shell_screen_changed(void);
void shell_focus_refresh(void);

void desktop_init(void);
void desktop_start(void);
void desktop_committed(struct surface *surface);
void desktop_surface_gone(struct surface *surface);
struct surface *desktop_focus(void);
struct layer *desktop_hit(uint32_t role, int x, int y, struct hit *hit);
void desktop_press(const struct layer *under);
void desktop_task(const struct toplevel *toplevel);
void desktop_task_gone(const struct toplevel *toplevel);
void desktop_placed(const struct toplevel *toplevel);
void desktop_screen(void);

void data_init(void);
void data_focus(struct wl_client *client);
bool data_dragging(void);
void data_drag_motion(void);
void data_drag_end(bool cancel);
void data_surface_gone(struct surface *surface);

bool seat_init(void);
void seat_finish(void);
void seat_surface_gone(struct surface *surface);
void seat_toplevel_gone(struct toplevel *toplevel);
void seat_keyboard_focus(struct surface *surface);
void seat_pointer_refresh(void);
void seat_begin_move(struct toplevel *toplevel);
void seat_begin_resize(struct toplevel *toplevel, uint32_t edges);
bool seat_button_down(void);
void seat_drag_started(void);
void seat_drag_ended(void);
void seat_shape(int shape);

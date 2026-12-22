#include "server.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "purec-shell-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"
#include <stdlib.h>
#include <string.h>

struct positioner {
    int width, height;
    struct rect anchor_rect;
    uint32_t anchor, gravity, adjustment;
    int dx, dy;
};

static struct wl_list grabs;
static int cascade;

static void resource_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static bool toplevel_mapped(const struct toplevel *t)
{
    return t && t->xdg && t->xdg->surface && t->xdg->surface->mapped;
}

bool shell_visible(const struct toplevel *t)
{
    return toplevel_mapped(t) && !t->minimized;
}

struct rect shell_client_rect(const struct toplevel *t)
{
    return (struct rect){t->x, t->y, t->x + t->width, t->y + t->height};
}

struct rect shell_frame_rect(const struct toplevel *t)
{
    struct rect r = shell_client_rect(t);
    if (!t->server_frame || t->fullscreen)
        return r;
    r.y0 -= TITLE_HEIGHT;
    if (!t->maximized) {
        r.x0 -= FRAME_BORDER;
        r.y0 -= FRAME_BORDER;
        r.x1 += FRAME_BORDER;
        r.y1 += FRAME_BORDER;
    }
    return r;
}

void shell_damage(struct toplevel *t)
{
    if (!t || t->minimized || !t->width)
        return;
    struct rect r = shell_frame_rect(t);
    output_damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
    int x, y;
    if (toplevel_mapped(t) && surface_position(t->xdg->surface, &x, &y))
        surface_damage_tree(t->xdg->surface, x, y);
}

static uint32_t *state_add(struct wl_array *states, uint32_t state)
{
    uint32_t *slot = wl_array_add(states, sizeof(*slot));
    if (slot)
        *slot = state;
    return slot;
}

static void toplevel_configure(struct toplevel *t, int width, int height)
{
    desktop_placed(t);
    struct wl_array states;
    wl_array_init(&states);
    if (t->maximized)
        state_add(&states, XDG_TOPLEVEL_STATE_MAXIMIZED);
    if (t->fullscreen)
        state_add(&states, XDG_TOPLEVEL_STATE_FULLSCREEN);
    if (t->resizing)
        state_add(&states, XDG_TOPLEVEL_STATE_RESIZING);
    if (server.active == t)
        state_add(&states, XDG_TOPLEVEL_STATE_ACTIVATED);
    if (t->decoration)
        zxdg_toplevel_decoration_v1_send_configure(t->decoration, t->server_frame
                                                                      ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                                                      : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    xdg_toplevel_send_configure(t->resource, width, height, &states);
    wl_array_release(&states);
    t->xdg->serial = wl_display_next_serial(server.display);
    xdg_surface_send_configure(t->xdg->resource, t->xdg->serial);
}

static void toplevel_target(const struct toplevel *t, int *width, int *height)
{
    if (t->fullscreen) {
        *width = server.width;
        *height = server.height;
    } else if (t->maximized) {
        *width = server.workarea.x1 - server.workarea.x0;
        *height = server.workarea.y1 - server.workarea.y0 - (t->server_frame ? TITLE_HEIGHT : 0);
    } else {
        *width = t->width;
        *height = t->height;
    }
}

static void toplevel_reconfigure(struct toplevel *t)
{
    if (!t->xdg || !t->xdg->serial)
        return;
    int width, height;
    toplevel_target(t, &width, &height);
    toplevel_configure(t, width, height);
}

static void toplevel_settle(struct toplevel *t)
{
    if (t->fullscreen) {
        t->x = t->y = 0;
    } else if (t->maximized) {
        t->x = server.workarea.x0;
        t->y = server.workarea.y0 + (t->server_frame ? TITLE_HEIGHT : 0);
    }
}

static struct surface *root_popup_focus(void)
{
    struct popup *top = popup_top_grab();
    return top && top->xdg && top->xdg->surface && top->xdg->surface->mapped ? top->xdg->surface : NULL;
}

void shell_focus_refresh(void)
{
    struct surface *popup = root_popup_focus();
    seat_keyboard_focus(popup                           ? popup
                        : shell_visible(server.active) ? server.active->xdg->surface
                                                       : desktop_focus());
}

void shell_activate(struct toplevel *t)
{
    struct toplevel *old = server.active;
    if (t) {
        t->minimized = false;
        wl_list_remove(&t->link);
        wl_list_insert(server.toplevels.prev, &t->link);
        shell_damage(t);
    }
    if (old != t) {
        server.active = t;
        if (old) {
            toplevel_reconfigure(old);
            shell_damage(old);
            desktop_task(old);
        }
        if (t)
            toplevel_reconfigure(t);
    }
    if (t)
        desktop_task(t);
    shell_focus_refresh();
    seat_pointer_refresh();
}

static struct toplevel *top_visible(void)
{
    struct toplevel *t;
    wl_list_for_each_reverse(t, &server.toplevels, link)
        if (shell_visible(t))
            return t;
    return NULL;
}

void shell_cycle(void)
{
    struct toplevel *t;
    wl_list_for_each(t, &server.toplevels, link)
        if (toplevel_mapped(t) && t != server.active) {
            shell_activate(t);
            return;
        }
}

void shell_close(struct toplevel *t)
{
    if (t && t->resource)
        xdg_toplevel_send_close(t->resource);
}

void shell_minimize(struct toplevel *t)
{
    if (t->minimized)
        return;
    shell_damage(t);
    t->minimized = true;
    seat_toplevel_gone(t);
    if (server.active == t)
        shell_activate(top_visible());
    else
        seat_pointer_refresh();
    desktop_task(t);
}

static void toplevel_set_mode(struct toplevel *t, bool maximized, bool fullscreen)
{
    if (t->maximized == maximized && t->fullscreen == fullscreen) {
        toplevel_reconfigure(t);
        return;
    }
    bool was_normal = !t->maximized && !t->fullscreen;
    shell_damage(t);
    if (was_normal)
        t->saved = shell_client_rect(t);
    t->maximized = maximized;
    t->fullscreen = fullscreen;
    t->anchor = 0;
    if (maximized || fullscreen) {
        toplevel_settle(t);
        toplevel_reconfigure(t);
    } else {
        t->x = t->saved.x0;
        t->y = t->saved.y0;
        if (t->xdg && t->xdg->serial)
            toplevel_configure(t, t->saved.x1 - t->saved.x0, t->saved.y1 - t->saved.y0);
    }
    shell_damage(t);
}

void shell_toggle_maximized(struct toplevel *t)
{
    toplevel_set_mode(t, !t->maximized, false);
}

void shell_resize(struct toplevel *t, struct rect target, uint32_t edges, bool done)
{
    t->resizing = !done;
    t->anchor = edges;
    t->anchor_rect = target;
    toplevel_configure(t, target.x1 - target.x0, target.y1 - target.y0);
}

void shell_move(struct toplevel *t, int x, int y)
{
    shell_damage(t);
    t->anchor = 0;
    t->x = x;
    t->y = y;
    shell_damage(t);
}

void popup_position(const struct popup *p, int *x, int *y)
{
    int ox = p->x, oy = p->y;
    const struct xdg_surface *up = p->parent;
    while (up && up->popup) {
        ox += up->popup->x;
        oy += up->popup->y;
        up = up->popup->parent;
    }
    if (up && up->toplevel) {
        ox += up->toplevel->x;
        oy += up->toplevel->y;
    }
    *x = ox;
    *y = oy;
}

struct popup *popup_top_grab(void)
{
    struct popup *p;
    return wl_list_empty(&grabs) ? NULL : wl_container_of(grabs.prev, p, link);
}

bool popups_dismiss_outside(struct wl_client *client)
{
    struct popup *top = popup_top_grab();
    if (!top || wl_resource_get_client(top->resource) == client)
        return false;
    struct popup *p, *next;
    wl_list_for_each_reverse_safe(p, next, &grabs, link)
    {
        wl_list_remove(&p->link);
        wl_list_init(&p->link);
        xdg_popup_send_popup_done(p->resource);
    }
    shell_focus_refresh();
    return true;
}

static struct surface *popups_pick(struct xdg_surface *xdg, int x, int y, double *sx, double *sy)
{
    struct wl_resource *resource;
    struct surface *found = NULL;
    wl_resource_for_each(resource, &xdg->popups)
    {
        struct popup *p = wl_resource_get_user_data(resource);
        if (!p->xdg)
            continue;
        struct surface *hit = popups_pick(p->xdg, x, y, sx, sy);
        int px, py;
        if (!hit && p->xdg->surface && surface_position(p->xdg->surface, &px, &py))
            hit = surface_pick(p->xdg->surface, x - px, y - py, sx, sy);
        if (hit)
            found = hit;
    }
    return found;
}

static enum frame_part frame_hit(const struct toplevel *t, int x, int y, uint32_t *edges)
{
    struct rect client = shell_client_rect(t), frame = shell_frame_rect(t);
    if (!t->server_frame || t->fullscreen)
        return PART_NONE;
    if (!t->maximized) {
        struct rect grip = {frame.x0 - RESIZE_MARGIN, frame.y0 - RESIZE_MARGIN, frame.x1 + RESIZE_MARGIN,
                            frame.y1 + RESIZE_MARGIN};
        if (x < grip.x0 || y < grip.y0 || x >= grip.x1 || y >= grip.y1)
            return PART_NONE;
        if (x < client.x0)
            *edges |= XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
        if (x >= client.x1)
            *edges |= XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
        if (y < frame.y0 + 3)
            *edges |= XDG_TOPLEVEL_RESIZE_EDGE_TOP;
        if (y >= client.y1)
            *edges |= XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
        if (*edges)
            return PART_EDGE;
    }
    if (x < client.x0 || x >= client.x1 || y < client.y0 - TITLE_HEIGHT || y >= client.y0)
        return PART_NONE;
    int from_right = client.x1 - x;
    if (from_right <= 40)
        return PART_CLOSE;
    if (from_right <= 80)
        return PART_MAXIMIZE;
    if (from_right <= 120)
        return PART_MINIMIZE;
    return PART_TITLE;
}

static bool on_top(const struct toplevel *t)
{
    return t->fullscreen && server.active == t;
}

static bool toplevels_hit(int x, int y, bool top, struct hit *hit)
{
    struct toplevel *t;
    wl_list_for_each_reverse(t, &server.toplevels, link)
    {
        if (!shell_visible(t) || on_top(t) != top)
            continue;
        struct surface *surface = popups_pick(t->xdg, x, y, &hit->x, &hit->y);
        int sx, sy;
        if (!surface && surface_position(t->xdg->surface, &sx, &sy))
            surface = surface_pick(t->xdg->surface, x - sx, y - sy, &hit->x, &hit->y);
        hit->part = surface ? PART_CLIENT : frame_hit(t, x, y, &hit->edges);
        if (hit->part != PART_NONE) {
            hit->surface = surface;
            hit->toplevel = t;
            return true;
        }
    }
    return false;
}

struct hit shell_hit(int x, int y)
{
    struct hit hit = {0};
    if (desktop_hit(PUREC_SHELL_V1_ROLE_POPUP, x, y, &hit) || toplevels_hit(x, y, true, &hit) ||
        desktop_hit(PUREC_SHELL_V1_ROLE_PANEL, x, y, &hit) || toplevels_hit(x, y, false, &hit))
        return hit;
    desktop_hit(PUREC_SHELL_V1_ROLE_BACKGROUND, x, y, &hit);
    return hit;
}

void shell_place(struct toplevel *t, int width, int height)
{
    const struct rect *area = &server.workarea;
    int top = t->server_frame ? TITLE_HEIGHT : 0;
    int free_x = max_int(area->x1 - area->x0 - width, 0), free_y = max_int(area->y1 - area->y0 - height - top, 0);
    int step = (cascade++ % 8) * 32;
    t->x = area->x0 + min_int(free_x / 3 + step, free_x);
    t->y = area->y0 + top + min_int(free_y / 3 + step, free_y);
    t->placed = true;
}

void shell_screen_changed(void)
{
    struct toplevel *t;
    wl_list_for_each(t, &server.toplevels, link)
    {
        if (t->maximized || t->fullscreen) {
            toplevel_settle(t);
            toplevel_reconfigure(t);
        } else if (t->width) {
            int top = server.workarea.y0 + (t->server_frame ? TITLE_HEIGHT : 0);
            int x = clamp_int(t->x, 0, max_int(server.width - t->width, 0));
            int y = clamp_int(t->y, top, max_int(server.height - t->height, top));
            if (x != t->x || y != t->y) {
                t->x = x;
                t->y = y;
                toplevel_reconfigure(t);
            }
        }
    }
    output_damage_all();
}

static void popup_configure(struct popup *p)
{
    xdg_popup_send_configure(p->resource, p->x, p->y, p->width, p->height);
    p->xdg->serial = wl_display_next_serial(server.display);
    xdg_surface_send_configure(p->xdg->resource, p->xdg->serial);
}

void shell_committed(struct surface *surface)
{
    struct xdg_surface *xdg = surface->xdg;
    if (!surface->mapped) {
        if (xdg->serial)
            return;
        if (xdg->toplevel) {
            if (wl_resource_get_version(xdg->toplevel->resource) >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION)
                xdg_toplevel_send_configure_bounds(xdg->toplevel->resource, server.width,
                                                   server.height - TITLE_HEIGHT);
            int width = 0, height = 0;
            if (xdg->toplevel->maximized || xdg->toplevel->fullscreen)
                toplevel_target(xdg->toplevel, &width, &height);
            toplevel_configure(xdg->toplevel, width, height);
        } else if (xdg->popup) {
            popup_configure(xdg->popup);
        }
        return;
    }
    struct rect g = surface_geometry(surface);
    if (xdg->popup) {
        if (xdg->popup->grabbed)
            shell_focus_refresh();
        return;
    }
    struct toplevel *t = xdg->toplevel;
    if (!t)
        return;
    int width = g.x1 - g.x0, height = g.y1 - g.y0;
    bool fresh = !t->width;
    if (!fresh && width == t->width && height == t->height)
        return;
    shell_damage(t);
    t->width = width;
    t->height = height;
    if (!t->placed) {
        shell_place(t, width, height);
        if (t->maximized || t->fullscreen)
            t->saved = shell_client_rect(t);
    }
    toplevel_settle(t);
    if (t->anchor & XDG_TOPLEVEL_RESIZE_EDGE_LEFT)
        t->x = t->anchor_rect.x1 - width;
    if (t->anchor & XDG_TOPLEVEL_RESIZE_EDGE_TOP)
        t->y = t->anchor_rect.y1 - height;
    if (t->anchor)
        desktop_placed(t);
    shell_damage(t);
    if (fresh) {
        desktop_placed(t);
        desktop_task(t);
        shell_activate(t);
    }
}

void shell_unmapped(struct surface *surface)
{
    struct xdg_surface *xdg = surface->xdg;
    xdg->serial = 0;
    xdg->configured = false;
    struct toplevel *t = xdg->toplevel;
    if (t) {
        shell_damage(t);
        desktop_task_gone(t);
        t->width = t->height = 0;
        seat_toplevel_gone(t);
        if (server.active == t) {
            server.active = NULL;
            shell_activate(top_visible());
        }
    }
    if (xdg->popup && xdg->popup->grabbed) {
        wl_list_remove(&xdg->popup->link);
        wl_list_init(&xdg->popup->link);
        shell_focus_refresh();
    }
}

void shell_surface_gone(struct surface *surface)
{
    surface->xdg->surface = NULL;
    surface->xdg = NULL;
}

static void toplevel_set_parent(struct wl_client *client, struct wl_resource *resource, struct wl_resource *parent)
{
    (void)client;
    (void)resource;
    (void)parent;
}

static void toplevel_set_title(struct wl_client *client, struct wl_resource *resource, const char *title)
{
    struct toplevel *t = wl_resource_get_user_data(resource);
    char *copy = strdup(title);
    if (!copy) {
        wl_client_post_no_memory(client);
        return;
    }
    free(t->title);
    t->title = copy;
    if (t->server_frame)
        shell_damage(t);
    if (toplevel_mapped(t))
        desktop_task(t);
}

static void toplevel_set_app_id(struct wl_client *client, struct wl_resource *resource, const char *app_id)
{
    (void)client;
    (void)resource;
    (void)app_id;
}

static void toplevel_show_menu(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                               uint32_t serial, int32_t x, int32_t y)
{
    (void)client;
    (void)resource;
    (void)seat;
    (void)serial;
    (void)x;
    (void)y;
}

static void toplevel_move(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                          uint32_t serial)
{
    (void)client;
    (void)seat;
    (void)serial;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (shell_visible(t) && server.active == t && seat_button_down())
        seat_begin_move(t);
}

static void toplevel_resize(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                            uint32_t serial, uint32_t edges)
{
    (void)client;
    (void)seat;
    (void)serial;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (!xdg_toplevel_resize_edge_is_valid(edges, wl_resource_get_version(resource))) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE, "bad resize edge");
        return;
    }
    if (edges && shell_visible(t) && server.active == t && seat_button_down())
        seat_begin_resize(t, edges);
}

static void toplevel_set_max(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (width < 0 || height < 0) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "negative size");
        return;
    }
    t->max_w = width;
    t->max_h = height;
}

static void toplevel_set_min(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (width < 0 || height < 0) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "negative size");
        return;
    }
    t->min_w = width;
    t->min_h = height;
}

static void toplevel_set_maximized(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    toplevel_set_mode(t, true, t->fullscreen);
}

static void toplevel_unset_maximized(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    toplevel_set_mode(t, false, t->fullscreen);
}

static void toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *resource,
                                    struct wl_resource *output)
{
    (void)client;
    (void)output;
    struct toplevel *t = wl_resource_get_user_data(resource);
    toplevel_set_mode(t, t->maximized, true);
}

static void toplevel_unset_fullscreen(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    toplevel_set_mode(t, t->maximized, false);
}

static void toplevel_set_minimized(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (toplevel_mapped(t))
        shell_minimize(t);
}

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = resource_destroy,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id,
    .show_window_menu = toplevel_show_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_max,
    .set_min_size = toplevel_set_min,
    .set_maximized = toplevel_set_maximized,
    .unset_maximized = toplevel_unset_maximized,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized = toplevel_set_minimized,
};

static void toplevel_destroyed(struct wl_resource *resource)
{
    struct toplevel *t = wl_resource_get_user_data(resource);
    shell_damage(t);
    if (t->width)
        desktop_task_gone(t);
    if (t->window)
        wl_resource_set_user_data(t->window, NULL);
    seat_toplevel_gone(t);
    if (t->xdg)
        t->xdg->toplevel = NULL;
    if (t->decoration)
        wl_resource_set_user_data(t->decoration, NULL);
    wl_list_remove(&t->link);
    if (server.hot == t)
        server.hot = NULL;
    if (server.active == t) {
        server.active = NULL;
        shell_activate(top_visible());
    }
    free(t->title);
    free(t);
}

static void popup_grab(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                       uint32_t serial)
{
    (void)client;
    (void)seat;
    (void)serial;
    struct popup *p = wl_resource_get_user_data(resource);
    if (p->xdg->surface && p->xdg->surface->mapped) {
        wl_resource_post_error(resource, XDG_POPUP_ERROR_INVALID_GRAB, "popup is already mapped");
        return;
    }
    if (p->grabbed)
        return;
    p->grabbed = true;
    wl_list_insert(grabs.prev, &p->link);
}

static int axis_offset(bool negative, bool positive, int size)
{
    return negative ? 0 : positive ? size : size / 2;
}

static struct rect positioner_place(const struct positioner *p, uint32_t anchor, uint32_t gravity)
{
    bool al = anchor == XDG_POSITIONER_ANCHOR_LEFT || anchor == XDG_POSITIONER_ANCHOR_TOP_LEFT ||
              anchor == XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    bool ar = anchor == XDG_POSITIONER_ANCHOR_RIGHT || anchor == XDG_POSITIONER_ANCHOR_TOP_RIGHT ||
              anchor == XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    bool at = anchor == XDG_POSITIONER_ANCHOR_TOP || anchor == XDG_POSITIONER_ANCHOR_TOP_LEFT ||
              anchor == XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    bool ab = anchor == XDG_POSITIONER_ANCHOR_BOTTOM || anchor == XDG_POSITIONER_ANCHOR_BOTTOM_LEFT ||
              anchor == XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    bool gl = gravity == XDG_POSITIONER_GRAVITY_LEFT || gravity == XDG_POSITIONER_GRAVITY_TOP_LEFT ||
              gravity == XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
    bool gr = gravity == XDG_POSITIONER_GRAVITY_RIGHT || gravity == XDG_POSITIONER_GRAVITY_TOP_RIGHT ||
              gravity == XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    bool gt = gravity == XDG_POSITIONER_GRAVITY_TOP || gravity == XDG_POSITIONER_GRAVITY_TOP_LEFT ||
              gravity == XDG_POSITIONER_GRAVITY_TOP_RIGHT;
    bool gb = gravity == XDG_POSITIONER_GRAVITY_BOTTOM || gravity == XDG_POSITIONER_GRAVITY_BOTTOM_LEFT ||
              gravity == XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT;
    int x = p->anchor_rect.x0 + axis_offset(al, ar, p->anchor_rect.x1 - p->anchor_rect.x0);
    int y = p->anchor_rect.y0 + axis_offset(at, ab, p->anchor_rect.y1 - p->anchor_rect.y0);
    x -= axis_offset(gr, gl, p->width);
    y -= axis_offset(gb, gt, p->height);
    return (struct rect){x, y, x + p->width, y + p->height};
}

static uint32_t flip_x(uint32_t v)
{
    static const uint32_t map[] = {0, 1, 2, 4, 3, 7, 8, 5, 6};
    return v < 9 ? map[v] : v;
}

static uint32_t flip_y(uint32_t v)
{
    static const uint32_t map[] = {0, 2, 1, 3, 4, 6, 5, 8, 7};
    return v < 9 ? map[v] : v;
}

static void popup_place(struct popup *popup, const struct positioner *p)
{
    popup->x = popup->y = 0;
    int ox, oy;
    popup_position(popup, &ox, &oy);
    struct rect r = positioner_place(p, p->anchor, p->gravity);
    r.x0 += ox + p->dx;
    r.x1 += ox + p->dx;
    r.y0 += oy + p->dy;
    r.y1 += oy + p->dy;
    if ((r.x0 < 0 || r.x1 > server.width) && (p->adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X)) {
        struct rect f = positioner_place(p, flip_x(p->anchor), flip_x(p->gravity));
        if (f.x0 + ox - p->dx >= 0 && f.x1 + ox - p->dx <= server.width) {
            r.x0 = f.x0 + ox - p->dx;
            r.x1 = f.x1 + ox - p->dx;
        }
    }
    if ((r.y0 < 0 || r.y1 > server.height) && (p->adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y)) {
        struct rect f = positioner_place(p, flip_y(p->anchor), flip_y(p->gravity));
        if (f.y0 + oy - p->dy >= 0 && f.y1 + oy - p->dy <= server.height) {
            r.y0 = f.y0 + oy - p->dy;
            r.y1 = f.y1 + oy - p->dy;
        }
    }
    if (p->adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X)
        r.x0 = max_int(min_int(r.x0, server.width - p->width), 0);
    if (p->adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y)
        r.y0 = max_int(min_int(r.y0, server.height - p->height), 0);
    popup->x = r.x0 - ox;
    popup->y = r.y0 - oy;
    popup->width = p->width;
    popup->height = p->height;
}

static void popup_reposition(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *positioner, uint32_t token)
{
    (void)client;
    struct popup *p = wl_resource_get_user_data(resource);
    int x, y;
    if (p->xdg->surface && surface_position(p->xdg->surface, &x, &y))
        surface_damage_tree(p->xdg->surface, x, y);
    popup_place(p, wl_resource_get_user_data(positioner));
    if (p->xdg->surface && surface_position(p->xdg->surface, &x, &y))
        surface_damage_tree(p->xdg->surface, x, y);
    xdg_popup_send_repositioned(resource, token);
    popup_configure(p);
}

static const struct xdg_popup_interface popup_impl = {
    .destroy = resource_destroy, .grab = popup_grab, .reposition = popup_reposition};

static void popup_destroyed(struct wl_resource *resource)
{
    struct popup *p = wl_resource_get_user_data(resource);
    int x, y;
    if (p->xdg && p->xdg->surface && surface_position(p->xdg->surface, &x, &y))
        surface_damage_tree(p->xdg->surface, x, y);
    wl_list_remove(&p->link);
    wl_list_remove(wl_resource_get_link(resource));
    if (p->xdg)
        p->xdg->popup = NULL;
    bool grabbed = p->grabbed;
    free(p);
    if (grabbed)
        shell_focus_refresh();
    seat_pointer_refresh();
}

static bool xdg_has_role(struct xdg_surface *xdg, struct wl_resource *resource)
{
    if (!xdg->toplevel && !xdg->popup)
        return false;
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "xdg_surface already has a role object");
    return true;
}

static void get_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct xdg_surface *xdg = wl_resource_get_user_data(resource);
    if (!xdg->surface || xdg_has_role(xdg, resource) ||
        !surface_set_role(xdg->surface, ROLE_TOPLEVEL, resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED))
        return;
    struct toplevel *t = calloc(1, sizeof(*t));
    struct wl_resource *created =
        t ? wl_resource_create(client, &xdg_toplevel_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(t);
        wl_client_post_no_memory(client);
        return;
    }
    static uint32_t last_id;
    t->id = ++last_id;
    t->resource = created;
    t->xdg = xdg;
    xdg->toplevel = t;
    wl_list_insert(server.toplevels.prev, &t->link);
    wl_resource_set_implementation(created, &toplevel_impl, t, toplevel_destroyed);
}

static void get_popup(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                      struct wl_resource *parent, struct wl_resource *positioner)
{
    struct xdg_surface *xdg = wl_resource_get_user_data(resource);
    const struct positioner *place = wl_resource_get_user_data(positioner);
    if (!parent) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "popup needs a parent");
        return;
    }
    if (!place->width || rect_empty(&place->anchor_rect)) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_POSITIONER, "positioner is incomplete");
        return;
    }
    if (!xdg->surface || xdg_has_role(xdg, resource) ||
        !surface_set_role(xdg->surface, ROLE_POPUP, resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED))
        return;
    struct popup *p = calloc(1, sizeof(*p));
    struct wl_resource *created =
        p ? wl_resource_create(client, &xdg_popup_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(p);
        wl_client_post_no_memory(client);
        return;
    }
    p->resource = created;
    p->xdg = xdg;
    p->parent = wl_resource_get_user_data(parent);
    wl_list_init(&p->link);
    xdg->popup = p;
    wl_resource_set_implementation(created, &popup_impl, p, popup_destroyed);
    wl_list_insert(p->parent->popups.prev, wl_resource_get_link(created));
    popup_place(p, place);
}

static void set_geometry(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
                         int32_t width, int32_t height)
{
    (void)client;
    struct xdg_surface *xdg = wl_resource_get_user_data(resource);
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SIZE, "empty window geometry");
        return;
    }
    if (!xdg->surface)
        return;
    int64_t right = (int64_t)x + width, bottom = (int64_t)y + height;
    xdg->surface->pending.geometry = (struct rect){x, y, right > INT32_MAX ? INT32_MAX : (int)right,
                                                   bottom > INT32_MAX ? INT32_MAX : (int)bottom};
    xdg->surface->pending.geometry_set = true;
}

static void ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
    (void)client;
    struct xdg_surface *xdg = wl_resource_get_user_data(resource);
    if (!xdg->serial || (int32_t)(xdg->serial - serial) < 0) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SERIAL, "unknown configure serial");
        return;
    }
    xdg->configured = true;
}

static void xdg_surface_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct xdg_surface *xdg = wl_resource_get_user_data(resource);
    if (xdg->toplevel || xdg->popup) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT, "role object still exists");
        return;
    }
    wl_resource_destroy(resource);
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_destroy_request,
    .get_toplevel = get_toplevel,
    .get_popup = get_popup,
    .set_window_geometry = set_geometry,
    .ack_configure = ack_configure,
};

static void xdg_surface_destroyed(struct wl_resource *resource)
{
    struct xdg_surface *xdg = wl_resource_get_user_data(resource);
    struct wl_resource *popup, *next;
    if (xdg->toplevel) {
        shell_damage(xdg->toplevel);
        seat_toplevel_gone(xdg->toplevel);
        xdg->toplevel->xdg = NULL;
        xdg->toplevel->width = 0;
        if (server.active == xdg->toplevel) {
            server.active = NULL;
            shell_activate(top_visible());
        }
    }
    wl_resource_for_each_safe(popup, next, &xdg->popups)
    {
        struct popup *child = wl_resource_get_user_data(popup);
        child->parent = NULL;
        wl_list_remove(wl_resource_get_link(popup));
        wl_list_init(wl_resource_get_link(popup));
    }
    if (xdg->popup)
        xdg->popup->xdg = NULL;
    if (xdg->surface)
        xdg->surface->xdg = NULL;
    free(xdg);
}

static void positioner_set_size(struct wl_client *client, struct wl_resource *resource, int32_t width,
                                int32_t height)
{
    (void)client;
    struct positioner *p = wl_resource_get_user_data(resource);
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "bad size");
        return;
    }
    p->width = width;
    p->height = height;
}

static void positioner_set_rect(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
                                int32_t width, int32_t height)
{
    (void)client;
    struct positioner *p = wl_resource_get_user_data(resource);
    if (width < 0 || height < 0) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "bad anchor rectangle");
        return;
    }
    p->anchor_rect = (struct rect){x, y, x + max_int(width, 1), y + max_int(height, 1)};
}

static void positioner_set_anchor(struct wl_client *client, struct wl_resource *resource, uint32_t anchor)
{
    (void)client;
    if (anchor > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT)
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "bad anchor");
    else
        ((struct positioner *)wl_resource_get_user_data(resource))->anchor = anchor;
}

static void positioner_set_gravity(struct wl_client *client, struct wl_resource *resource, uint32_t gravity)
{
    (void)client;
    if (gravity > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT)
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "bad gravity");
    else
        ((struct positioner *)wl_resource_get_user_data(resource))->gravity = gravity;
}

static void positioner_set_adjustment(struct wl_client *client, struct wl_resource *resource, uint32_t adjustment)
{
    (void)client;
    ((struct positioner *)wl_resource_get_user_data(resource))->adjustment = adjustment;
}

static void positioner_set_offset(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y)
{
    (void)client;
    struct positioner *p = wl_resource_get_user_data(resource);
    p->dx = x;
    p->dy = y;
}

static void positioner_set_reactive(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    (void)resource;
}

static void positioner_set_parent_size(struct wl_client *client, struct wl_resource *resource, int32_t width,
                                       int32_t height)
{
    (void)client;
    (void)resource;
    (void)width;
    (void)height;
}

static void positioner_set_parent_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
    (void)client;
    (void)resource;
    (void)serial;
}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = resource_destroy,
    .set_size = positioner_set_size,
    .set_anchor_rect = positioner_set_rect,
    .set_anchor = positioner_set_anchor,
    .set_gravity = positioner_set_gravity,
    .set_constraint_adjustment = positioner_set_adjustment,
    .set_offset = positioner_set_offset,
    .set_reactive = positioner_set_reactive,
    .set_parent_size = positioner_set_parent_size,
    .set_parent_configure = positioner_set_parent_configure,
};

static void positioner_destroyed(struct wl_resource *resource)
{
    free(wl_resource_get_user_data(resource));
}

static void create_positioner(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct positioner *p = calloc(1, sizeof(*p));
    struct wl_resource *created =
        p ? wl_resource_create(client, &xdg_positioner_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(p);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(created, &positioner_impl, p, positioner_destroyed);
}

static void get_xdg_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                            struct wl_resource *surface_resource)
{
    struct surface *surface = surface_from(surface_resource);
    if (surface->xdg || (surface->role != ROLE_NONE && surface->role != ROLE_TOPLEVEL && surface->role != ROLE_POPUP)) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
        return;
    }
    if (surface->mapped || surface->pending.buffer) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE, "surface already has a buffer");
        return;
    }
    struct xdg_surface *xdg = calloc(1, sizeof(*xdg));
    struct wl_resource *created =
        xdg ? wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(xdg);
        wl_client_post_no_memory(client);
        return;
    }
    xdg->resource = created;
    xdg->surface = surface;
    wl_list_init(&xdg->popups);
    surface->xdg = xdg;
    surface->has_geometry = false;
    wl_resource_set_implementation(created, &xdg_surface_impl, xdg, xdg_surface_destroyed);
}

static void wm_pong(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
    (void)client;
    (void)resource;
    (void)serial;
}

static const struct xdg_wm_base_interface wm_impl = {
    .destroy = resource_destroy,
    .create_positioner = create_positioner,
    .get_xdg_surface = get_xdg_surface,
    .pong = wm_pong,
};

static void decoration_apply(struct toplevel *t, bool server_frame)
{
    if (t->server_frame != server_frame) {
        shell_damage(t);
        t->server_frame = server_frame;
        toplevel_settle(t);
        shell_damage(t);
    }
    toplevel_reconfigure(t);
}

static void decoration_set_mode(struct wl_client *client, struct wl_resource *resource, uint32_t mode)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (t)
        decoration_apply(t, mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void decoration_unset_mode(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (t)
        decoration_apply(t, true);
}

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    .destroy = resource_destroy, .set_mode = decoration_set_mode, .unset_mode = decoration_unset_mode};

static void decoration_destroyed(struct wl_resource *resource)
{
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (!t)
        return;
    t->decoration = NULL;
    decoration_apply(t, false);
}

static void get_decoration(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                           struct wl_resource *toplevel_resource)
{
    struct toplevel *t = wl_resource_get_user_data(toplevel_resource);
    struct wl_resource *created = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface,
                                                     wl_resource_get_version(resource), id);
    if (!created) {
        wl_client_post_no_memory(client);
        return;
    }
    if (t->decoration) {
        wl_resource_post_error(created, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "toplevel already has a decoration object");
        return;
    }
    t->decoration = created;
    wl_resource_set_implementation(created, &decoration_impl, t, decoration_destroyed);
    decoration_apply(t, true);
}

static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl = {
    .destroy = resource_destroy, .get_toplevel_decoration = get_decoration};

static void bind_wm(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &xdg_wm_base_interface, (int)version, id);
    if (resource)
        wl_resource_set_implementation(resource, &wm_impl, NULL, NULL);
    else
        wl_client_post_no_memory(client);
}

static void bind_decoration(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource =
        wl_resource_create(client, &zxdg_decoration_manager_v1_interface, (int)version, id);
    if (resource)
        wl_resource_set_implementation(resource, &decoration_manager_impl, NULL, NULL);
    else
        wl_client_post_no_memory(client);
}

void shell_init(void)
{
    wl_list_init(&server.toplevels);
    wl_list_init(&grabs);
    wl_global_create(server.display, &xdg_wm_base_interface, 4, NULL, bind_wm);
    wl_global_create(server.display, &zxdg_decoration_manager_v1_interface, 1, NULL, bind_decoration);
}

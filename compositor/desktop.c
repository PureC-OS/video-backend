#include "purec-shell-v1-server-protocol.h"
#include "server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>

#ifndef CONFIG_DIR
#define CONFIG_DIR "/config"
#endif
#define DISPLAY_CONFIG CONFIG_DIR "/display.ini"

static struct wl_list shells;

static void resource_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static struct layer *layer_from(struct wl_resource *resource)
{
    return wl_resource_get_user_data(resource);
}

static bool layer_mapped(const struct layer *layer)
{
    return layer->surface && layer->surface->mapped;
}

static void send_workarea(struct wl_resource *resource)
{
    const struct rect *w = &server.workarea;
    purec_shell_v1_send_workarea(resource, w->x0, w->y0, w->x1 - w->x0, w->y1 - w->y0);
}

static bool workarea_update(void)
{
    struct rect r = {0, 0, server.width, server.height};
    struct layer *layer;
    wl_list_for_each(layer, &server.layers, link)
    {
        if (layer->role != PUREC_SHELL_V1_ROLE_PANEL || !layer_mapped(layer))
            continue;
        int bottom = layer->y + layer->surface->height;
        if (layer->x > 0 || layer->x + layer->surface->width < server.width)
            continue;
        if (layer->y <= 0)
            r.y0 = max_int(r.y0, bottom);
        else if (bottom >= server.height)
            r.y1 = min_int(r.y1, layer->y);
    }
    if (r.y0 >= r.y1)
        r = (struct rect){0, 0, server.width, server.height};
    if (!memcmp(&r, &server.workarea, sizeof(r)))
        return false;
    server.workarea = r;
    struct wl_resource *resource;
    wl_resource_for_each(resource, &shells)
        send_workarea(resource);
    shell_screen_changed();
    return true;
}

void desktop_committed(struct surface *surface)
{
    if (surface->layer->role == PUREC_SHELL_V1_ROLE_PANEL)
        workarea_update();
    if (surface->layer->role == PUREC_SHELL_V1_ROLE_BACKGROUND)
        shell_focus_refresh();
    seat_pointer_refresh();
}

void desktop_surface_gone(struct surface *surface)
{
    surface->layer->surface = NULL;
    surface->layer = NULL;
}

struct surface *desktop_focus(void)
{
    struct layer *layer;
    wl_list_for_each_reverse(layer, &server.layers, link)
        if (layer->role == PUREC_SHELL_V1_ROLE_BACKGROUND && layer_mapped(layer))
            return layer->surface;
    return NULL;
}

struct layer *desktop_hit(uint32_t role, int x, int y, struct hit *hit)
{
    struct layer *layer;
    wl_list_for_each_reverse(layer, &server.layers, link)
    {
        if (layer->role != role || !layer_mapped(layer))
            continue;
        struct surface *found = surface_pick(layer->surface, x - layer->x, y - layer->y, &hit->x, &hit->y);
        if (!found)
            continue;
        hit->surface = found;
        hit->layer = layer;
        hit->part = PART_CLIENT;
        return layer;
    }
    return NULL;
}

void desktop_press(const struct layer *under)
{
    struct layer *layer;
    wl_list_for_each(layer, &server.layers, link)
        if (layer->role == PUREC_SHELL_V1_ROLE_POPUP && layer != under && layer_mapped(layer))
            purec_window_v1_send_dismissed(layer->resource);
}

static void send_task(struct wl_resource *resource, const struct toplevel *t)
{
    purec_shell_v1_send_task(resource, t->id,
                             (server.active == t ? PUREC_SHELL_V1_TASK_STATE_FOCUSED : 0) |
                                 (t->minimized ? PUREC_SHELL_V1_TASK_STATE_MINIMIZED : 0),
                             t->title ? t->title : "");
}

void desktop_task(const struct toplevel *t)
{
    struct wl_resource *resource;
    if (!t->width)
        return;
    wl_resource_for_each(resource, &shells)
        if (wl_resource_get_user_data(resource))
            send_task(resource, t);
}

void desktop_task_gone(const struct toplevel *t)
{
    struct wl_resource *resource;
    wl_resource_for_each(resource, &shells)
        if (wl_resource_get_user_data(resource))
            purec_shell_v1_send_task_gone(resource, t->id);
}

void desktop_placed(const struct toplevel *t)
{
    if (t->window && t->placed)
        purec_window_v1_send_placed(t->window, t->id, t->x, t->y);
}

void desktop_screen(void)
{
    struct wl_resource *resource;
    wl_resource_for_each(resource, &shells)
        purec_shell_v1_send_screen(resource, server.width, server.height, server.scale);
    if (!workarea_update()) {
        wl_resource_for_each(resource, &shells)
            send_workarea(resource);
        shell_screen_changed();
    }
}

static struct toplevel *task_find(uint32_t id)
{
    struct toplevel *t;
    wl_list_for_each(t, &server.toplevels, link)
        if (t->id == id && t->width)
            return t;
    return NULL;
}

static void layer_damage(const struct layer *layer)
{
    if (layer_mapped(layer))
        surface_damage_tree(layer->surface, layer->x, layer->y);
}

static void layer_move_to(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y)
{
    (void)client;
    struct layer *layer = layer_from(resource);
    layer_damage(layer);
    layer->x = x;
    layer->y = y;
    layer_damage(layer);
    if (layer->role == PUREC_SHELL_V1_ROLE_PANEL)
        workarea_update();
    seat_pointer_refresh();
}

static void layer_raise(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct layer *layer = layer_from(resource);
    wl_list_remove(&layer->link);
    wl_list_insert(server.layers.prev, &layer->link);
    layer_damage(layer);
}

static void surface_shape(struct surface *surface, uint32_t shape)
{
    if (!surface)
        return;
    surface->shape = shape < CURSOR_COUNT ? (int)shape : CURSOR_ARROW;
    seat_pointer_refresh();
}

static void layer_set_shape(struct wl_client *client, struct wl_resource *resource, uint32_t shape)
{
    (void)client;
    surface_shape(layer_from(resource)->surface, shape);
}

static const struct purec_window_v1_interface layer_impl = {
    .destroy = resource_destroy, .move_to = layer_move_to, .raise = layer_raise, .set_shape = layer_set_shape};

static void layer_destroyed(struct wl_resource *resource)
{
    struct layer *layer = layer_from(resource);
    struct surface *surface = layer->surface;
    layer_damage(layer);
    wl_list_remove(&layer->link);
    if (surface) {
        seat_surface_gone(surface);
        surface->layer = NULL;
    }
    uint32_t role = layer->role;
    free(layer);
    if (role == PUREC_SHELL_V1_ROLE_PANEL)
        workarea_update();
    if (role == PUREC_SHELL_V1_ROLE_BACKGROUND)
        shell_focus_refresh();
    seat_pointer_refresh();
}

static void window_move_to(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (!t || t->maximized || t->fullscreen)
        return;
    t->placed = true;
    shell_move(t, x, y);
}

static void window_raise(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (t && t->width)
        shell_activate(t);
}

static void window_set_shape(struct wl_client *client, struct wl_resource *resource, uint32_t shape)
{
    (void)client;
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (t && t->xdg)
        surface_shape(t->xdg->surface, shape);
}

static const struct purec_window_v1_interface window_impl = {
    .destroy = resource_destroy, .move_to = window_move_to, .raise = window_raise, .set_shape = window_set_shape};

static void window_destroyed(struct wl_resource *resource)
{
    struct toplevel *t = wl_resource_get_user_data(resource);
    if (t)
        t->window = NULL;
}

static void get_normal(struct wl_resource *shell, struct wl_resource *created, struct surface *surface, int x, int y,
                       int width, int height)
{
    struct toplevel *t = surface->xdg ? surface->xdg->toplevel : NULL;
    if (!t || t->window) {
        wl_resource_post_error(shell, PUREC_SHELL_V1_ERROR_ROLE, "the surface is not a free xdg_toplevel");
        return;
    }
    t->window = created;
    wl_resource_set_implementation(created, &window_impl, t, window_destroyed);
    if (x >= 0 && y >= 0) {
        t->x = x;
        t->y = max_int(y, server.workarea.y0);
        t->placed = true;
    } else if (!t->placed) {
        shell_place(t, width, height);
    }
    desktop_placed(t);
}

static void get_window(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                       struct wl_resource *surface_resource, uint32_t role, int32_t x, int32_t y, int32_t width,
                       int32_t height)
{
    struct surface *surface = surface_from(surface_resource);
    struct wl_resource *created =
        wl_resource_create(client, &purec_window_v1_interface, wl_resource_get_version(resource), id);
    if (!created) {
        wl_client_post_no_memory(client);
        return;
    }
    if (role == PUREC_SHELL_V1_ROLE_NORMAL) {
        get_normal(resource, created, surface, x, y, width, height);
        return;
    }
    if (role > PUREC_SHELL_V1_ROLE_POPUP || surface->layer || surface->mapped ||
        !surface_set_role(surface, ROLE_LAYER, resource, PUREC_SHELL_V1_ERROR_ROLE)) {
        wl_resource_post_error(resource, PUREC_SHELL_V1_ERROR_ROLE, "the surface cannot take this role");
        return;
    }
    struct layer *layer = calloc(1, sizeof(*layer));
    if (!layer) {
        wl_client_post_no_memory(client);
        return;
    }
    layer->resource = created;
    layer->surface = surface;
    layer->role = role;
    layer->x = x >= 0 ? x : max_int((server.width - width) / 2, 0);
    layer->y = y >= 0 ? y : max_int((server.height - height) / 2, 0);
    surface->layer = layer;
    wl_list_insert(server.layers.prev, &layer->link);
    wl_resource_set_implementation(created, &layer_impl, layer, layer_destroyed);
    purec_window_v1_send_placed(created, 0, layer->x, layer->y);
}

static void watch_tasks(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    if (wl_resource_get_user_data(resource))
        return;
    wl_resource_set_user_data(resource, resource);
    struct toplevel *t;
    wl_list_for_each(t, &server.toplevels, link)
        if (t->width)
            send_task(resource, t);
}

static void activate_task(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)client;
    (void)resource;
    struct toplevel *t = task_find(id);
    if (t)
        shell_activate(t);
}

static void minimize_task(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)client;
    (void)resource;
    struct toplevel *t = task_find(id);
    if (t)
        shell_minimize(t);
}

static void mode_save(void)
{
    mkdir(CONFIG_DIR, 0755);
    FILE *f = fopen(DISPLAY_CONFIG, "w");
    if (!f)
        return;
    fprintf(f, "width=%d\nheight=%d\nbpp=32\nscale=%d\n", server.width, server.height, server.scale);
    fclose(f);
}

static void mode_load(void)
{
    FILE *f = fopen(DISPLAY_CONFIG, "r");
    if (!f)
        return;
    char *line = NULL;
    size_t capacity = 0;
    int width = 0, height = 0, scale = 0;
    while (getline(&line, &capacity, f) > 0) {
        sscanf(line, "width=%d", &width);
        sscanf(line, "height=%d", &height);
        sscanf(line, "scale=%d", &scale);
    }
    free(line);
    fclose(f);
    if (width >= 640 && height >= 400 && !output_set_mode(width, height, scale))
        syslog(LOG_WARNING, "cannot restore the display mode %dx%d", width, height);
}

static void set_mode(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height,
                     int32_t scale)
{
    (void)client;
    if (!output_set_mode(width, height, scale)) {
        purec_shell_v1_send_mode_failed(resource);
        return;
    }
    mode_save();
    desktop_screen();
}

static const struct purec_shell_v1_interface shell_impl = {
    .destroy = resource_destroy,
    .get_window = get_window,
    .watch_tasks = watch_tasks,
    .activate_task = activate_task,
    .minimize_task = minimize_task,
    .set_mode = set_mode,
};

static void shell_destroyed(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void bind_shell(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &purec_shell_v1_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &shell_impl, NULL, shell_destroyed);
    wl_list_insert(&shells, wl_resource_get_link(resource));
    purec_shell_v1_send_screen(resource, server.width, server.height, server.scale);
    send_workarea(resource);
}

void desktop_init(void)
{
    wl_list_init(&shells);
    wl_list_init(&server.layers);
    wl_global_create(server.display, &purec_shell_v1_interface, 1, NULL, bind_shell);
}

void desktop_start(void)
{
    mode_load();
}

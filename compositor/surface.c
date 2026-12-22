#include "server.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct surface *surface_from(struct wl_resource *resource)
{
    return resource ? wl_resource_get_user_data(resource) : NULL;
}

static bool region_push(struct region *region, struct rect rect, bool add)
{
    if (region->count == region->capacity) {
        size_t capacity = region->capacity ? region->capacity * 2 : 4;
        struct region_op *grown = realloc(region->ops, capacity * sizeof(*grown));
        if (!grown)
            return false;
        region->ops = grown;
        region->capacity = capacity;
    }
    region->ops[region->count++] = (struct region_op){rect, add};
    return true;
}

static void region_clear(struct region *region)
{
    free(region->ops);
    memset(region, 0, sizeof(*region));
}

static bool region_copy(struct region *to, const struct region *from)
{
    region_clear(to);
    if (!from->count)
        return true;
    to->ops = malloc(from->count * sizeof(*to->ops));
    if (!to->ops)
        return false;
    memcpy(to->ops, from->ops, from->count * sizeof(*to->ops));
    to->count = to->capacity = from->count;
    return true;
}

static bool region_contains(const struct region *region, int x, int y)
{
    for (size_t i = region->count; i-- > 0;) {
        const struct rect *r = &region->ops[i].rect;
        if (x >= r->x0 && x < r->x1 && y >= r->y0 && y < r->y1)
            return region->ops[i].add;
    }
    return false;
}

static int add_clamped(int a, int b)
{
    int64_t sum = (int64_t)a + b;
    return sum > INT_MAX ? INT_MAX : sum < INT_MIN ? INT_MIN : (int)sum;
}

static struct rect rect_make(int x, int y, int width, int height)
{
    return (struct rect){x, y, add_clamped(x, width), add_clamped(y, height)};
}

static void region_change(struct wl_client *client, struct wl_resource *resource, int x, int y,
                          int width, int height, bool add)
{
    if (width <= 0 || height <= 0)
        return;
    if (!region_push(wl_resource_get_user_data(resource), rect_make(x, y, width, height), add))
        wl_client_post_no_memory(client);
}

static void region_add(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
                       int32_t width, int32_t height)
{
    region_change(client, resource, x, y, width, height, true);
}

static void region_subtract(struct wl_client *client, struct wl_resource *resource, int32_t x,
                            int32_t y, int32_t width, int32_t height)
{
    region_change(client, resource, x, y, width, height, false);
}

static void resource_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_region_interface region_impl = {
    .destroy = resource_destroy, .add = region_add, .subtract = region_subtract};

static void region_destroyed(struct wl_resource *resource)
{
    struct region *region = wl_resource_get_user_data(resource);
    region_clear(region);
    free(region);
}

static void state_buffer_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct surface_state *state = wl_container_of(listener, state, buffer_destroy);
    state->buffer = NULL;
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
}

static void state_set_buffer(struct surface_state *state, struct wl_resource *buffer)
{
    wl_list_remove(&state->buffer_destroy.link);
    wl_list_init(&state->buffer_destroy.link);
    state->buffer = buffer;
    if (buffer)
        wl_resource_add_destroy_listener(buffer, &state->buffer_destroy);
}

static void state_init(struct surface_state *state)
{
    memset(state, 0, sizeof(*state));
    wl_list_init(&state->frames);
    state->buffer_destroy.notify = state_buffer_destroyed;
    wl_list_init(&state->buffer_destroy.link);
}

static void frames_drop(struct wl_list *frames)
{
    struct wl_resource *frame, *next;
    wl_resource_for_each_safe(frame, next, frames)
        wl_resource_destroy(frame);
}

static void state_finish(struct surface_state *state)
{
    state_set_buffer(state, NULL);
    region_clear(&state->input);
    frames_drop(&state->frames);
}

static void rect_join(struct rect *to, struct rect add)
{
    if (rect_empty(&add))
        return;
    if (rect_empty(to)) {
        *to = add;
        return;
    }
    to->x0 = min_int(to->x0, add.x0);
    to->y0 = min_int(to->y0, add.y0);
    to->x1 = max_int(to->x1, add.x1);
    to->y1 = max_int(to->y1, add.y1);
}

static void state_merge(struct surface_state *to, struct surface_state *from)
{
    if (from->attached) {
        if (to->buffer && to->buffer != from->buffer)
            wl_buffer_send_release(to->buffer);
        to->attached = true;
        state_set_buffer(to, from->buffer);
        state_set_buffer(from, NULL);
        from->attached = false;
    }
    to->dx += from->dx;
    to->dy += from->dy;
    from->dx = from->dy = 0;
    rect_join(&to->damage, from->damage);
    memset(&from->damage, 0, sizeof(from->damage));
    if (from->input_set) {
        region_clear(&to->input);
        to->input = from->input;
        memset(&from->input, 0, sizeof(from->input));
        to->input_infinite = from->input_infinite;
        to->input_set = true;
        from->input_set = false;
    }
    if (from->geometry_set) {
        to->geometry = from->geometry;
        to->geometry_set = true;
        from->geometry_set = false;
    }
    wl_list_insert_list(to->frames.prev, &from->frames);
    wl_list_init(&from->frames);
}

struct rect surface_geometry(const struct surface *surface)
{
    struct rect all = {0, 0, surface->width, surface->height};
    if (!surface->has_geometry)
        return all;
    struct rect r = surface->geometry;
    r.x0 = max_int(r.x0, 0);
    r.y0 = max_int(r.y0, 0);
    r.x1 = min_int(r.x1, surface->width);
    r.y1 = min_int(r.y1, surface->height);
    return rect_empty(&r) ? all : r;
}

bool surface_position(struct surface *surface, int *x, int *y)
{
    int ox = 0, oy = 0;
    while (surface && surface->role == ROLE_SUBSURFACE) {
        ox += surface->sub_x;
        oy += surface->sub_y;
        surface = surface->parent;
    }
    if (surface && surface->layer) {
        *x = ox + surface->layer->x;
        *y = oy + surface->layer->y;
        return true;
    }
    if (!surface || !surface->xdg)
        return false;
    struct rect g = surface_geometry(surface);
    if (surface->xdg->toplevel) {
        ox += surface->xdg->toplevel->x;
        oy += surface->xdg->toplevel->y;
    } else if (surface->xdg->popup) {
        int px, py;
        popup_position(surface->xdg->popup, &px, &py);
        ox += px;
        oy += py;
    } else {
        return false;
    }
    *x = ox - g.x0;
    *y = oy - g.y0;
    return true;
}

void surface_damage_tree(struct surface *surface, int x, int y)
{
    if (!surface->mapped)
        return;
    output_damage(x, y, surface->width, surface->height);
    struct surface *sub;
    wl_list_for_each(sub, &surface->subs, sub_link)
        surface_damage_tree(sub, x + sub->sub_x, y + sub->sub_y);
}

static void surface_damage_now(struct surface *surface)
{
    int x, y;
    if (surface->role == ROLE_CURSOR)
        output_pointer_moved();
    else if (surface_position(surface, &x, &y))
        surface_damage_tree(surface, x, y);
}

bool surface_accepts(const struct surface *surface, int x, int y)
{
    if (!surface->mapped || x < 0 || y < 0 || x >= surface->width || y >= surface->height)
        return false;
    return surface->input_infinite || region_contains(&surface->input, x, y);
}

struct surface *surface_pick(struct surface *surface, int x, int y, double *sx, double *sy)
{
    if (!surface->mapped)
        return NULL;
    struct surface *sub, *found;
    wl_list_for_each_reverse(sub, &surface->subs, sub_link)
        if (!sub->below && (found = surface_pick(sub, x - sub->sub_x, y - sub->sub_y, sx, sy)))
            return found;
    if (surface_accepts(surface, x, y)) {
        *sx = x;
        *sy = y;
        return surface;
    }
    wl_list_for_each_reverse(sub, &surface->subs, sub_link)
        if (sub->below && (found = surface_pick(sub, x - sub->sub_x, y - sub->sub_y, sx, sy)))
            return found;
    return NULL;
}

void surface_frames_done(struct surface *surface, uint32_t time)
{
    struct wl_resource *frame, *next;
    wl_resource_for_each_safe(frame, next, &surface->frames)
    {
        wl_callback_send_done(frame, time);
        wl_resource_destroy(frame);
    }
}

static void surface_unmap(struct surface *surface)
{
    if (!surface->mapped)
        return;
    surface_damage_now(surface);
    surface->mapped = false;
    free(surface->pixels);
    surface->pixels = NULL;
    surface->width = surface->height = 0;
    seat_surface_gone(surface);
    if (surface->xdg)
        shell_unmapped(surface);
    if (surface->layer)
        desktop_committed(surface);
}

static bool surface_upload(struct surface *surface, struct surface_state *state)
{
    struct wl_shm_buffer *shm = wl_shm_buffer_get(state->buffer);
    if (!shm) {
        wl_resource_post_error(surface->resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                               "only wl_shm buffers are supported");
        return false;
    }
    int width = wl_shm_buffer_get_width(shm), height = wl_shm_buffer_get_height(shm);
    int stride = wl_shm_buffer_get_stride(shm);
    struct rect copy = {0, 0, width, height};
    if (width != surface->width || height != surface->height || !surface->pixels) {
        uint32_t *pixels = malloc((size_t)width * (size_t)height * 4);
        if (!pixels) {
            wl_resource_post_no_memory(surface->resource);
            return false;
        }
        free(surface->pixels);
        surface->pixels = pixels;
        surface->width = width;
        surface->height = height;
    } else {
        copy.x0 = clamp_int(state->damage.x0, 0, width);
        copy.y0 = clamp_int(state->damage.y0, 0, height);
        copy.x1 = clamp_int(state->damage.x1, 0, width);
        copy.y1 = clamp_int(state->damage.y1, 0, height);
    }
    surface->opaque = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_XRGB8888;
    if (!rect_empty(&copy)) {
        wl_shm_buffer_begin_access(shm);
        const uint8_t *data = wl_shm_buffer_get_data(shm);
        for (int y = copy.y0; y < copy.y1; y++)
            memcpy(surface->pixels + (size_t)y * (size_t)width + copy.x0,
                   data + (size_t)y * (size_t)stride + (size_t)copy.x0 * 4,
                   (size_t)(copy.x1 - copy.x0) * 4);
        wl_shm_buffer_end_access(shm);
    }
    state->damage = copy;
    return true;
}

static bool effective_sync(const struct surface *surface)
{
    for (; surface && surface->role == ROLE_SUBSURFACE; surface = surface->parent)
        if (surface->sync)
            return true;
    return false;
}

static void surface_apply(struct surface *surface, struct surface_state *state)
{
    int old_w = surface->width, old_h = surface->height;
    bool was_mapped = surface->mapped, resized = false, had_damage;
    if (state->geometry_set) {
        surface->geometry = state->geometry;
        surface->has_geometry = true;
        state->geometry_set = false;
    }
    if (state->input_set) {
        region_clear(&surface->input);
        surface->input = state->input;
        memset(&state->input, 0, sizeof(state->input));
        surface->input_infinite = state->input_infinite;
        state->input_set = false;
    }
    wl_list_insert_list(surface->frames.prev, &state->frames);
    wl_list_init(&state->frames);
    if (state->attached && !state->buffer) {
        surface_unmap(surface);
    } else if (state->attached) {
        if (was_mapped) {
            struct wl_shm_buffer *shm = wl_shm_buffer_get(state->buffer);
            resized = shm && (wl_shm_buffer_get_width(shm) != old_w || wl_shm_buffer_get_height(shm) != old_h);
            if (resized)
                surface_damage_now(surface);
        }
        if (!surface_upload(surface, state))
            return;
        wl_buffer_send_release(state->buffer);
        surface->mapped = true;
        surface->offset_x = state->dx;
        surface->offset_y = state->dy;
    }
    had_damage = state->attached && !rect_empty(&state->damage);
    struct rect damage = state->damage;
    state->attached = false;
    state_set_buffer(state, NULL);
    state->dx = state->dy = 0;
    memset(&state->damage, 0, sizeof(state->damage));
    if (surface->xdg)
        shell_committed(surface);
    struct surface *sub;
    wl_list_for_each(sub, &surface->subs, sub_link)
    {
        if (sub->sub_moved) {
            surface_damage_now(sub);
            sub->sub_x = sub->sub_next_x;
            sub->sub_y = sub->sub_next_y;
            sub->sub_moved = false;
            surface_damage_now(sub);
        }
        if (effective_sync(sub))
            surface_apply(sub, &sub->cached);
    }
    if (surface->mapped && surface->role == ROLE_CURSOR) {
        if (server.cursor == surface) {
            server.cursor_hot_x -= surface->offset_x;
            server.cursor_hot_y -= surface->offset_y;
        }
        surface->offset_x = surface->offset_y = 0;
        output_pointer_moved();
    } else if (surface->mapped && (!was_mapped || resized)) {
        surface_damage_now(surface);
    } else if (surface->mapped && had_damage) {
        int x, y;
        if (surface_position(surface, &x, &y))
            output_damage(x + damage.x0, y + damage.y0, damage.x1 - damage.x0, damage.y1 - damage.y0);
    }
    if (surface->layer && surface->mapped && (!was_mapped || resized))
        desktop_committed(surface);
    if (!wl_list_empty(&surface->frames))
        output_schedule();
}

static void surface_attach(struct wl_client *client, struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client;
    struct surface *surface = surface_from(resource);
    if (wl_resource_get_version(resource) >= WL_SURFACE_OFFSET_SINCE_VERSION) {
        if (x || y) {
            wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_OFFSET, "attach offset is not zero");
            return;
        }
    } else {
        surface->pending.dx = x;
        surface->pending.dy = y;
    }
    surface->pending.attached = true;
    state_set_buffer(&surface->pending, buffer);
}

static void surface_damage(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
                           int32_t width, int32_t height)
{
    (void)client;
    if (width > 0 && height > 0)
        rect_join(&surface_from(resource)->pending.damage, rect_make(x, y, width, height));
}

static void surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id);

static void callback_destroyed(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct surface *surface = surface_from(resource);
    struct wl_resource *callback = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (!callback) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(callback, NULL, NULL, callback_destroyed);
    wl_list_insert(surface->pending.frames.prev, wl_resource_get_link(callback));
}

static void surface_opaque(struct wl_client *client, struct wl_resource *resource, struct wl_resource *region)
{
    (void)client;
    (void)resource;
    (void)region;
}

static void surface_input(struct wl_client *client, struct wl_resource *resource, struct wl_resource *region)
{
    struct surface_state *state = &surface_from(resource)->pending;
    state->input_set = true;
    state->input_infinite = region == NULL;
    if (!region)
        region_clear(&state->input);
    else if (!region_copy(&state->input, wl_resource_get_user_data(region)))
        wl_client_post_no_memory(client);
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct surface *surface = surface_from(resource);
    if (surface->xdg && surface->pending.attached && surface->pending.buffer && !surface->xdg->configured) {
        wl_resource_post_error(surface->xdg->resource, 3, "buffer committed before the first configure");
        return;
    }
    if (effective_sync(surface)) {
        state_merge(&surface->cached, &surface->pending);
        return;
    }
    if (surface->role == ROLE_SUBSURFACE && (surface->cached.attached || surface->cached.input_set ||
                                             !wl_list_empty(&surface->cached.frames))) {
        state_merge(&surface->cached, &surface->pending);
        surface_apply(surface, &surface->cached);
        return;
    }
    surface_apply(surface, &surface->pending);
}

static void surface_transform(struct wl_client *client, struct wl_resource *resource, int32_t transform)
{
    (void)client;
    if (transform < 0 || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270)
        wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_TRANSFORM, "bad transform %d", transform);
}

static void surface_scale(struct wl_client *client, struct wl_resource *resource, int32_t scale)
{
    (void)client;
    if (scale < 1)
        wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE, "bad scale %d", scale);
}

static void surface_offset(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y)
{
    (void)client;
    surface_from(resource)->pending.dx = x;
    surface_from(resource)->pending.dy = y;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = resource_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_opaque,
    .set_input_region = surface_input,
    .commit = surface_commit,
    .set_buffer_transform = surface_transform,
    .set_buffer_scale = surface_scale,
    .damage_buffer = surface_damage,
    .offset = surface_offset,
};

static void sub_detach(struct surface *surface)
{
    if (!surface->parent)
        return;
    surface_damage_now(surface);
    wl_list_remove(&surface->sub_link);
    wl_list_init(&surface->sub_link);
    surface->parent = NULL;
}

static void surface_destroyed(struct wl_resource *resource)
{
    struct surface *surface = surface_from(resource);
    struct surface *sub, *next;
    if (server.cursor == surface) {
        server.cursor = NULL;
        output_pointer_moved();
    }
    surface_unmap(surface);
    seat_surface_gone(surface);
    if (surface->xdg)
        shell_surface_gone(surface);
    if (surface->layer)
        desktop_surface_gone(surface);
    data_surface_gone(surface);
    wl_list_for_each_safe(sub, next, &surface->subs, sub_link)
        sub_detach(sub);
    sub_detach(surface);
    if (surface->sub_resource)
        wl_resource_set_user_data(surface->sub_resource, NULL);
    state_finish(&surface->pending);
    state_finish(&surface->cached);
    frames_drop(&surface->frames);
    region_clear(&surface->input);
    free(surface->pixels);
    wl_list_remove(&surface->link);
    free(surface);
}

bool surface_set_role(struct surface *surface, enum surface_role role, struct wl_resource *error, uint32_t code)
{
    if (surface->role != ROLE_NONE && surface->role != role) {
        wl_resource_post_error(error, code, "surface already has another role");
        return false;
    }
    surface->role = role;
    return true;
}

static void create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct surface *surface = calloc(1, sizeof(*surface));
    struct wl_resource *created =
        surface ? wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(surface);
        wl_client_post_no_memory(client);
        return;
    }
    surface->resource = created;
    state_init(&surface->pending);
    state_init(&surface->cached);
    wl_list_init(&surface->frames);
    wl_list_init(&surface->subs);
    wl_list_init(&surface->sub_link);
    surface->input_infinite = true;
    wl_list_insert(&server.surfaces, &surface->link);
    wl_resource_set_implementation(created, &surface_impl, surface, surface_destroyed);
}

static void create_region(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct region *region = calloc(1, sizeof(*region));
    struct wl_resource *created =
        region ? wl_resource_create(client, &wl_region_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(region);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(created, &region_impl, region, region_destroyed);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = create_surface, .create_region = create_region};

static void sub_set_position(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y)
{
    (void)client;
    struct surface *surface = surface_from(resource);
    if (!surface)
        return;
    surface->sub_next_x = x;
    surface->sub_next_y = y;
    surface->sub_moved = true;
}

static void sub_place(struct wl_resource *resource, struct wl_resource *sibling_resource, bool above)
{
    struct surface *surface = surface_from(resource), *sibling = surface_from(sibling_resource);
    if (!surface || !surface->parent)
        return;
    if (sibling == surface || (sibling != surface->parent && sibling->parent != surface->parent)) {
        wl_resource_post_error(resource, WL_SUBSURFACE_ERROR_BAD_SURFACE, "not a sibling or the parent");
        return;
    }
    wl_list_remove(&surface->sub_link);
    if (sibling == surface->parent) {
        surface->below = !above;
        wl_list_insert(above ? &surface->parent->subs : surface->parent->subs.prev, &surface->sub_link);
    } else {
        surface->below = sibling->below;
        wl_list_insert(above ? &sibling->sub_link : sibling->sub_link.prev, &surface->sub_link);
    }
    surface_damage_now(surface);
}

static void sub_place_above(struct wl_client *client, struct wl_resource *resource, struct wl_resource *sibling)
{
    (void)client;
    sub_place(resource, sibling, true);
}

static void sub_place_below(struct wl_client *client, struct wl_resource *resource, struct wl_resource *sibling)
{
    (void)client;
    sub_place(resource, sibling, false);
}

static void sub_set_sync(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    if (surface_from(resource))
        surface_from(resource)->sync = true;
}

static void sub_set_desync(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct surface *surface = surface_from(resource);
    if (!surface)
        return;
    surface->sync = false;
    if (!effective_sync(surface))
        surface_apply(surface, &surface->cached);
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = resource_destroy,
    .set_position = sub_set_position,
    .place_above = sub_place_above,
    .place_below = sub_place_below,
    .set_sync = sub_set_sync,
    .set_desync = sub_set_desync,
};

static void subsurface_destroyed(struct wl_resource *resource)
{
    struct surface *surface = surface_from(resource);
    if (!surface)
        return;
    surface->sub_resource = NULL;
    surface_unmap(surface);
    sub_detach(surface);
}

static void get_subsurface(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                           struct wl_resource *surface_resource, struct wl_resource *parent_resource)
{
    struct surface *surface = surface_from(surface_resource), *parent = surface_from(parent_resource);
    for (struct surface *up = parent; up; up = up->parent)
        if (up == surface) {
            wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT, "surface is its own ancestor");
            return;
        }
    if (surface->sub_resource) {
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "already a subsurface");
        return;
    }
    if (!surface_set_role(surface, ROLE_SUBSURFACE, resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE))
        return;
    struct wl_resource *created =
        wl_resource_create(client, &wl_subsurface_interface, wl_resource_get_version(resource), id);
    if (!created) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(created, &subsurface_impl, surface, subsurface_destroyed);
    surface->sub_resource = created;
    surface->parent = parent;
    surface->sync = true;
    surface->below = false;
    surface->sub_x = surface->sub_y = 0;
    surface->sub_moved = false;
    wl_list_insert(parent->subs.prev, &surface->sub_link);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = resource_destroy, .get_subsurface = get_subsurface};

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    if (resource)
        wl_resource_set_implementation(resource, &compositor_impl, NULL, NULL);
    else
        wl_client_post_no_memory(client);
}

static void bind_subcompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_subcompositor_interface, (int)version, id);
    if (resource)
        wl_resource_set_implementation(resource, &subcompositor_impl, NULL, NULL);
    else
        wl_client_post_no_memory(client);
}

void surfaces_init(void)
{
    wl_list_init(&server.surfaces);
    wl_global_create(server.display, &wl_compositor_interface, 5, NULL, bind_compositor);
    wl_global_create(server.display, &wl_subcompositor_interface, 1, NULL, bind_subcompositor);
    wl_display_init_shm(server.display);
}

#include "server.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct source {
    struct wl_resource *resource;
    struct wl_array mimes;
    struct wl_list offers;
    uint32_t actions, action;
    bool accepted, dropped;
};

struct offer {
    struct wl_resource *resource;
    struct source *source;
    struct wl_list link;
    bool drag, finished;
};

static struct wl_list devices;
static struct source *selection;
static struct wl_client *focus_client;
static struct {
    bool active;
    struct wl_client *client;
    struct source *source;
    struct surface *focus;
} drag;

static void resource_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static uint32_t pick_action(uint32_t offered, uint32_t wanted, uint32_t preferred)
{
    uint32_t both = offered & wanted;
    if (both & preferred)
        return preferred;
    if (both & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY)
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    return both & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
}

static void drag_shape(void)
{
    seat_shape(drag.source && drag.focus && drag.source->accepted ? CURSOR_DROP : CURSOR_DRAG);
}

static void offer_accept(struct wl_client *client, struct wl_resource *resource, uint32_t serial, const char *mime)
{
    (void)client;
    (void)serial;
    struct offer *offer = wl_resource_get_user_data(resource);
    if (!offer->source || !offer->drag)
        return;
    offer->source->accepted = mime != NULL;
    wl_data_source_send_target(offer->source->resource, mime);
    if (drag.active)
        drag_shape();
}

static void offer_receive(struct wl_client *client, struct wl_resource *resource, const char *mime, int32_t fd)
{
    (void)client;
    struct offer *offer = wl_resource_get_user_data(resource);
    if (offer->source)
        wl_data_source_send_send(offer->source->resource, mime, fd);
    close(fd);
}

static void offer_finish(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct offer *offer = wl_resource_get_user_data(resource);
    if (!offer->drag || !offer->source || !offer->source->dropped) {
        if (offer->source)
            wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_FINISH, "nothing was dropped");
        return;
    }
    offer->finished = true;
    if (wl_resource_get_version(offer->source->resource) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION)
        wl_data_source_send_dnd_finished(offer->source->resource);
}

static void offer_set_actions(struct wl_client *client, struct wl_resource *resource, uint32_t actions,
                              uint32_t preferred)
{
    (void)client;
    struct offer *offer = wl_resource_get_user_data(resource);
    if (!offer->drag || !offer->source)
        return;
    uint32_t action = pick_action(offer->source->actions, actions, preferred);
    if (action == offer->source->action)
        return;
    offer->source->action = action;
    wl_data_offer_send_action(resource, action);
    if (wl_resource_get_version(offer->source->resource) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION)
        wl_data_source_send_action(offer->source->resource, action);
}

static const struct wl_data_offer_interface offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = resource_destroy,
    .finish = offer_finish,
    .set_actions = offer_set_actions,
};

static void offer_destroyed(struct wl_resource *resource)
{
    struct offer *offer = wl_resource_get_user_data(resource);
    if (offer->source && offer->drag && offer->source->dropped && !offer->finished &&
        wl_resource_get_version(resource) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
        wl_data_source_send_cancelled(offer->source->resource);
    wl_list_remove(&offer->link);
    free(offer);
}

static struct wl_resource *offer_send(struct wl_resource *device, struct source *source, bool dragging)
{
    struct offer *offer = calloc(1, sizeof(*offer));
    struct wl_resource *created =
        offer ? wl_resource_create(wl_resource_get_client(device), &wl_data_offer_interface,
                                   wl_resource_get_version(device), 0)
              : NULL;
    if (!created) {
        free(offer);
        wl_resource_post_no_memory(device);
        return NULL;
    }
    offer->resource = created;
    offer->source = source;
    offer->drag = dragging;
    wl_list_insert(&source->offers, &offer->link);
    wl_resource_set_implementation(created, &offer_impl, offer, offer_destroyed);
    wl_data_device_send_data_offer(device, created);
    char **mime;
    wl_array_for_each(mime, &source->mimes)
        wl_data_offer_send_offer(created, *mime);
    if (dragging && wl_resource_get_version(created) >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION)
        wl_data_offer_send_source_actions(created, source->actions);
    return created;
}

static void selection_send(struct wl_resource *device)
{
    wl_data_device_send_selection(device, selection ? offer_send(device, selection, false) : NULL);
}

void data_focus(struct wl_client *client)
{
    if (client == focus_client)
        return;
    focus_client = client;
    struct wl_resource *device;
    wl_resource_for_each(device, &devices)
        if (client && wl_resource_get_client(device) == client)
            selection_send(device);
}

static void selection_set(struct source *source)
{
    struct source *old = selection;
    if (old == source)
        return;
    selection = source;
    if (old)
        wl_data_source_send_cancelled(old->resource);
    struct wl_resource *device;
    wl_resource_for_each(device, &devices)
        if (focus_client && wl_resource_get_client(device) == focus_client)
            selection_send(device);
}

bool data_dragging(void)
{
    return drag.active;
}

static void drag_leave(void)
{
    struct wl_resource *device;
    if (!drag.focus)
        return;
    wl_resource_for_each(device, &devices)
        if (wl_resource_get_client(device) == wl_resource_get_client(drag.focus->resource))
            wl_data_device_send_leave(device);
    drag.focus = NULL;
    if (drag.source) {
        drag.source->accepted = false;
        drag.source->action = 0;
    }
}

void data_drag_motion(void)
{
    struct hit hit = shell_hit(server.pointer_x, server.pointer_y);
    struct wl_resource *device;
    struct wl_client *client = hit.surface ? wl_resource_get_client(hit.surface->resource) : NULL;
    if (hit.surface && !drag.source && client != drag.client)
        hit.surface = NULL;
    if (hit.surface != drag.focus) {
        drag_leave();
        drag.focus = hit.surface;
        uint32_t serial = wl_display_next_serial(server.display);
        wl_resource_for_each(device, &devices)
            if (hit.surface && wl_resource_get_client(device) == client)
                wl_data_device_send_enter(device, serial, hit.surface->resource, wl_fixed_from_double(hit.x),
                                          wl_fixed_from_double(hit.y),
                                          drag.source ? offer_send(device, drag.source, true) : NULL);
    } else if (hit.surface) {
        wl_resource_for_each(device, &devices)
            if (wl_resource_get_client(device) == client)
                wl_data_device_send_motion(device, now_ms(), wl_fixed_from_double(hit.x),
                                           wl_fixed_from_double(hit.y));
    }
    drag_shape();
}

void data_drag_end(bool cancel)
{
    struct source *source = drag.source;
    struct wl_resource *device;
    bool modern = source && wl_resource_get_version(source->resource) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION;
    bool drop = !cancel && drag.focus && (!source || (source->accepted && (!modern || source->action)));
    if (drop) {
        if (source)
            source->dropped = true;
        wl_resource_for_each(device, &devices)
            if (wl_resource_get_client(device) == wl_resource_get_client(drag.focus->resource))
                wl_data_device_send_drop(device);
        if (modern)
            wl_data_source_send_dnd_drop_performed(source->resource);
        drag.focus = NULL;
    } else {
        drag_leave();
        if (source)
            wl_data_source_send_cancelled(source->resource);
    }
    memset(&drag, 0, sizeof(drag));
    seat_drag_ended();
}

void data_surface_gone(struct surface *surface)
{
    if (drag.focus == surface)
        drag.focus = NULL;
}

static void source_offer(struct wl_client *client, struct wl_resource *resource, const char *mime)
{
    struct source *source = wl_resource_get_user_data(resource);
    char *copy = strdup(mime);
    char **slot = copy ? wl_array_add(&source->mimes, sizeof(*slot)) : NULL;
    if (!slot) {
        free(copy);
        wl_client_post_no_memory(client);
        return;
    }
    *slot = copy;
}

static void source_set_actions(struct wl_client *client, struct wl_resource *resource, uint32_t actions)
{
    (void)client;
    ((struct source *)wl_resource_get_user_data(resource))->actions = actions;
}

static const struct wl_data_source_interface source_impl = {
    .offer = source_offer, .destroy = resource_destroy, .set_actions = source_set_actions};

static void source_destroyed(struct wl_resource *resource)
{
    struct source *source = wl_resource_get_user_data(resource);
    struct offer *offer, *next;
    if (drag.active && drag.source == source) {
        drag_leave();
        memset(&drag, 0, sizeof(drag));
        seat_drag_ended();
    }
    wl_list_for_each_safe(offer, next, &source->offers, link)
    {
        offer->source = NULL;
        wl_list_remove(&offer->link);
        wl_list_init(&offer->link);
    }
    if (selection == source) {
        selection = NULL;
        struct wl_resource *device;
        wl_resource_for_each(device, &devices)
            if (focus_client && wl_resource_get_client(device) == focus_client)
                selection_send(device);
    }
    char **mime;
    wl_array_for_each(mime, &source->mimes)
        free(*mime);
    wl_array_release(&source->mimes);
    free(source);
}

static void device_start_drag(struct wl_client *client, struct wl_resource *resource, struct wl_resource *source,
                              struct wl_resource *origin, struct wl_resource *icon, uint32_t serial)
{
    (void)resource;
    (void)origin;
    (void)icon;
    (void)serial;
    if (drag.active || !seat_button_down()) {
        if (source)
            wl_data_source_send_cancelled(source);
        return;
    }
    drag.active = true;
    drag.client = client;
    drag.source = source ? wl_resource_get_user_data(source) : NULL;
    drag.focus = NULL;
    seat_drag_started();
    data_drag_motion();
}

static void device_set_selection(struct wl_client *client, struct wl_resource *resource, struct wl_resource *source,
                                 uint32_t serial)
{
    (void)resource;
    (void)serial;
    if (focus_client && client != focus_client) {
        if (source)
            wl_data_source_send_cancelled(source);
        return;
    }
    selection_set(source ? wl_resource_get_user_data(source) : NULL);
}

static const struct wl_data_device_interface device_impl = {
    .start_drag = device_start_drag, .set_selection = device_set_selection, .release = resource_destroy};

static void device_destroyed(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void create_source(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct source *source = calloc(1, sizeof(*source));
    struct wl_resource *created =
        source ? wl_resource_create(client, &wl_data_source_interface, wl_resource_get_version(resource), id) : NULL;
    if (!created) {
        free(source);
        wl_client_post_no_memory(client);
        return;
    }
    source->resource = created;
    wl_array_init(&source->mimes);
    wl_list_init(&source->offers);
    wl_resource_set_implementation(created, &source_impl, source, source_destroyed);
}

static void get_device(struct wl_client *client, struct wl_resource *resource, uint32_t id, struct wl_resource *seat)
{
    (void)seat;
    struct wl_resource *created =
        wl_resource_create(client, &wl_data_device_interface, wl_resource_get_version(resource), id);
    if (!created) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(created, &device_impl, NULL, device_destroyed);
    wl_list_insert(&devices, wl_resource_get_link(created));
    if (client == focus_client)
        selection_send(created);
}

static const struct wl_data_device_manager_interface manager_impl = {.create_data_source = create_source,
                                                                     .get_data_device = get_device};

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_data_device_manager_interface, (int)version, id);
    if (resource)
        wl_resource_set_implementation(resource, &manager_impl, NULL, NULL);
    else
        wl_client_post_no_memory(client);
}

void data_init(void)
{
    wl_list_init(&devices);
    wl_global_create(server.display, &wl_data_device_manager_interface, 3, NULL, bind_manager);
}

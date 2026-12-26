#include "cursors.h"
#include "font.h"
#include "server.h"
#include "purec-shell-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include "libc/include/purec.h"

#ifdef VIDEOD_STATS
#include <time.h>
static uint64_t stat_us[4], stat_max[4], stat_n[4];
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static uint64_t stat_add(int i, uint64_t since)
{
    uint64_t now = now_us(), took = now - since;
    stat_us[i] += took;
    stat_n[i]++;
    if (took > stat_max[i])
        stat_max[i] = took;
    return now;
}
#define STAT_BEGIN uint64_t stat_t = now_us()
#define STAT(i) stat_t = stat_add(i, stat_t)
#else
#define STAT_BEGIN
#define STAT(i)
#endif

#define DAMAGE_RECTS 24
#define FRAME_MS 16
#define CURSOR_JOIN 64
#define CURSOR_MS 8
#define COLOR_BACKGROUND 0x11111Bu
#define COLOR_TITLE 0x181825u
#define COLOR_TITLE_ACTIVE 0x1E1E2Eu
#define COLOR_BORDER 0x313244u
#define COLOR_BORDER_ACTIVE 0x5B8DEFu
#define COLOR_TEXT 0xCDD6F4u
#define COLOR_TEXT_DIM 0x7F849Cu
#define COLOR_HOVER 0x313244u
#define COLOR_CLOSE 0xD9455Fu

struct cursor_art {
    int width, height, hot_x, hot_y;
    const char *const *rows;
};

static const struct cursor_art arts[] = {
    [CURSOR_ARROW] = {12, 19, 0, 0, art_arrow},       [CURSOR_RESIZE_H] = {21, 11, 10, 5, art_h},
    [CURSOR_RESIZE_V] = {11, 21, 5, 10, art_v},       [CURSOR_RESIZE_NWSE] = {17, 17, 8, 8, art_nwse},
    [CURSOR_RESIZE_NESW] = {17, 17, 8, 8, art_nesw},  [CURSOR_MOVE] = {21, 21, 10, 10, art_move},
    [CURSOR_DRAG] = {18, 19, 0, 0, art_drag},         [CURSOR_DROP] = {18, 19, 0, 0, art_drop},
};

static struct fb_map_info fb;
static uint32_t *back, *line;
static struct rect damage[DAMAGE_RECTS];
static int damage_count;
static struct rect cursor_box;
static bool cursor_moved = true;
static struct wl_event_source *timer, *cursor_idle;
static bool scheduled;
static uint32_t last_frame, last_cursor, timer_due;

static struct rect clip_rect(struct rect r, const struct rect *to)
{
    r.x0 = max_int(r.x0, to->x0);
    r.y0 = max_int(r.y0, to->y0);
    r.x1 = min_int(r.x1, to->x1);
    r.y1 = min_int(r.y1, to->y1);
    return r;
}

static struct rect join_rect(const struct rect *a, const struct rect *b)
{
    return (struct rect){min_int(a->x0, b->x0), min_int(a->y0, b->y0), max_int(a->x1, b->x1),
                         max_int(a->y1, b->y1)};
}

static int64_t area(const struct rect *r)
{
    return (int64_t)(r->x1 - r->x0) * (r->y1 - r->y0);
}

static void damage_add(struct rect r)
{
    struct rect screen = {0, 0, server.width, server.height};
    r = clip_rect(r, &screen);
    if (rect_empty(&r))
        return;
    for (int i = 0; i < damage_count;) {
        struct rect both = join_rect(&damage[i], &r);
        if (area(&both) <= area(&damage[i]) + area(&r)) {
            r = both;
            damage[i] = damage[--damage_count];
            i = 0;
        } else {
            i++;
        }
    }
    if (damage_count == DAMAGE_RECTS) {
        for (int i = 0; i < damage_count; i++)
            r = join_rect(&damage[i], &r);
        damage_count = 0;
    }
    damage[damage_count++] = r;
}

void output_damage(int x, int y, int width, int height)
{
    damage_add((struct rect){x, y, x + width, y + height});
    output_schedule();
}

void output_damage_all(void)
{
    output_damage(0, 0, server.width, server.height);
}

static void output_schedule_in(int delay)
{
    if (!timer)
        return;
    uint32_t due = now_ms() + (uint32_t)delay;
    if (scheduled && (int32_t)(timer_due - due) <= 0)
        return;
    scheduled = true;
    timer_due = due;
    wl_event_source_timer_update(timer, delay);
}

void output_schedule(void)
{
    uint32_t since = now_ms() - last_frame;
    output_schedule_in(since >= FRAME_MS ? 1 : (int)(FRAME_MS - since));
}

static uint32_t *back_row(int y)
{
    return back + (size_t)y * (size_t)server.width;
}

static void fill(struct rect r, const struct rect *clip, uint32_t color)
{
    r = clip_rect(r, clip);
    for (int y = r.y0; y < r.y1; y++) {
        uint32_t *row = back_row(y);
        for (int x = r.x0; x < r.x1; x++)
            row[x] = color;
    }
}

static uint32_t blend_premultiplied(uint32_t src, uint32_t dst)
{
    uint32_t alpha = src >> 24;
    if (alpha == 255)
        return src & 0xFFFFFFu;
    uint32_t keep = 255 - alpha;
    uint32_t rb = (dst & 0xFF00FFu) * keep + 0x800080u;
    uint32_t g = (dst & 0x00FF00u) * keep + 0x008000u;
    rb = ((rb + ((rb >> 8) & 0xFF00FFu)) >> 8) & 0xFF00FFu;
    g = ((g + ((g >> 8) & 0x00FF00u)) >> 8) & 0x00FF00u;
    return (src & 0xFFFFFFu) + rb + g;
}

static uint32_t mix(uint32_t from, uint32_t to, uint32_t alpha)
{
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        uint32_t a = (from >> shift) & 255, b = (to >> shift) & 255;
        out |= ((a * (255 - alpha) + b * alpha + 127) / 255) << shift;
    }
    return out;
}

static void draw_surface(const struct surface *surface, int x, int y, const struct rect *clip)
{
    if (!surface->mapped)
        return;
    const struct surface *sub;
    wl_list_for_each(sub, &surface->subs, sub_link)
        if (sub->below)
            draw_surface(sub, x + sub->sub_x, y + sub->sub_y, clip);
    struct rect r = clip_rect((struct rect){x, y, x + surface->width, y + surface->height}, clip);
    for (int row = r.y0; row < r.y1 && r.x0 < r.x1; row++) {
        const uint32_t *src = surface->pixels + (size_t)(row - y) * (size_t)surface->width - x;
        uint32_t *dst = back_row(row);
        if (surface->opaque) {
            memcpy(dst + r.x0, src + r.x0, (size_t)(r.x1 - r.x0) * 4);
            continue;
        }
        for (int col = r.x0; col < r.x1; col++)
            if (src[col] >> 24)
                dst[col] = blend_premultiplied(src[col], dst[col]);
    }
    wl_list_for_each(sub, &surface->subs, sub_link)
        if (!sub->below)
            draw_surface(sub, x + sub->sub_x, y + sub->sub_y, clip);
}

static uint32_t next_code(const char **text)
{
    const unsigned char *s = (const unsigned char *)*text;
    uint32_t code = *s++;
    int more = code >= 0xF0 ? 3 : code >= 0xE0 ? 2 : code >= 0xC0 ? 1 : 0;
    if (more)
        code &= 0x3Fu >> more;
    while (more-- && (*s & 0xC0) == 0x80)
        code = code << 6 | (*s++ & 0x3Fu);
    *text = (const char *)s;
    return code;
}

static const struct glyph *find_glyph(uint32_t code)
{
    size_t low = 0, high = sizeof(font_glyphs) / sizeof(font_glyphs[0]);
    while (low < high) {
        size_t middle = (low + high) / 2;
        if (font_glyphs[middle].code == code)
            return &font_glyphs[middle];
        if (font_glyphs[middle].code < code)
            low = middle + 1;
        else
            high = middle;
    }
    return code == '?' ? NULL : find_glyph('?');
}

static void draw_text(const char *text, int x, int y, int limit, uint32_t color, const struct rect *clip)
{
    while (*text) {
        const struct glyph *g = find_glyph(next_code(&text));
        if (!g || x + (int)g->width > limit)
            return;
        struct rect r = clip_rect((struct rect){x, y, x + (int)g->width, y + FONT_HEIGHT}, clip);
        for (int row = r.y0; row < r.y1; row++) {
            const uint8_t *src = font_pixels + g->offset + (size_t)(row - y) * g->width;
            uint32_t *dst = back_row(row);
            for (int col = r.x0; col < r.x1; col++)
                if (src[col - x])
                    dst[col] = mix(dst[col], color, src[col - x]);
        }
        x += (int)g->width;
    }
}

static void draw_button(const struct toplevel *t, int left, int top, enum frame_part part, const struct rect *clip)
{
    bool hot = server.hot == t && server.hot_part == part;
    uint32_t color = server.active == t || hot ? COLOR_TEXT : COLOR_TEXT_DIM;
    if (hot)
        fill((struct rect){left, top, left + 40, top + TITLE_HEIGHT}, clip,
             part == PART_CLOSE ? COLOR_CLOSE : COLOR_HOVER);
    int x = left + 15, y = top + 10;
    if (part == PART_CLOSE) {
        for (int i = 0; i < 10; i++) {
            fill((struct rect){x + i, y + i, x + i + 2, y + i + 1}, clip, color);
            fill((struct rect){x + 9 - i, y + i, x + 11 - i, y + i + 1}, clip, color);
        }
    } else if (part == PART_MAXIMIZE) {
        fill((struct rect){x, y, x + 10, y + 1}, clip, color);
        fill((struct rect){x, y + 9, x + 10, y + 10}, clip, color);
        fill((struct rect){x, y, x + 1, y + 10}, clip, color);
        fill((struct rect){x + 9, y, x + 10, y + 10}, clip, color);
    } else {
        fill((struct rect){x, y + 5, x + 10, y + 6}, clip, color);
    }
}

static void draw_frame(const struct toplevel *t, const struct rect *clip)
{
    if (!t->server_frame || t->fullscreen)
        return;
    bool active = server.active == t;
    struct rect frame = shell_frame_rect(t), client = shell_client_rect(t);
    if (!t->maximized)
        fill(frame, clip, active ? COLOR_BORDER_ACTIVE : COLOR_BORDER);
    struct rect title = {client.x0, client.y0 - TITLE_HEIGHT, client.x1, client.y0};
    fill(title, clip, active ? COLOR_TITLE_ACTIVE : COLOR_TITLE);
    struct rect inner = clip_rect(title, clip);
    if (rect_empty(&inner))
        return;
    draw_text(t->title ? t->title : "", title.x0 + 12, title.y0 + (TITLE_HEIGHT - FONT_HEIGHT) / 2, title.x1 - 128,
              active ? COLOR_TEXT : COLOR_TEXT_DIM, &inner);
    draw_button(t, title.x1 - 40, title.y0, PART_CLOSE, &inner);
    draw_button(t, title.x1 - 80, title.y0, PART_MAXIMIZE, &inner);
    draw_button(t, title.x1 - 120, title.y0, PART_MINIMIZE, &inner);
}

static void draw_popups(struct xdg_surface *xdg, const struct rect *clip)
{
    struct wl_resource *resource;
    wl_resource_for_each(resource, &xdg->popups)
    {
        struct popup *p = wl_resource_get_user_data(resource);
        int x, y;
        if (!p->xdg)
            continue;
        if (p->xdg->surface && surface_position(p->xdg->surface, &x, &y))
            draw_surface(p->xdg->surface, x, y, clip);
        draw_popups(p->xdg, clip);
    }
}

static void draw_layers(uint32_t role, const struct rect *clip)
{
    struct layer *layer;
    wl_list_for_each(layer, &server.layers, link)
        if (layer->role == role && layer->surface)
            draw_surface(layer->surface, layer->x, layer->y, clip);
}

static bool surface_covers(const struct surface *surface, int x, int y, const struct rect *clip)
{
    return surface->mapped && surface->opaque && x <= clip->x0 && y <= clip->y0 && x + surface->width >= clip->x1 &&
           y + surface->height >= clip->y1;
}

/* Верхнее окно слоя, которое закрывает clip целиком: всё под ним рисовать незачем. */
static struct toplevel *covering_toplevel(bool top, const struct rect *clip)
{
    struct toplevel *t;
    wl_list_for_each_reverse(t, &server.toplevels, link)
    {
        int x, y;
        if (shell_visible(t) && (t->fullscreen && server.active == t) == top &&
            surface_position(t->xdg->surface, &x, &y) && surface_covers(t->xdg->surface, x, y, clip))
            return t;
    }
    return NULL;
}

static bool background_covers(const struct rect *clip)
{
    struct layer *layer;
    wl_list_for_each(layer, &server.layers, link)
        if (layer->role == PUREC_SHELL_V1_ROLE_BACKGROUND && layer->surface &&
            surface_covers(layer->surface, layer->x, layer->y, clip))
            return true;
    return false;
}

static void draw_toplevels(bool top, const struct toplevel *from, const struct rect *clip)
{
    struct toplevel *t;
    wl_list_for_each(t, &server.toplevels, link)
    {
        int x, y;
        if (from && t != from)
            continue;
        from = NULL;
        if (!shell_visible(t) || (t->fullscreen && server.active == t) != top)
            continue;
        draw_frame(t, clip);
        if (surface_position(t->xdg->surface, &x, &y))
            draw_surface(t->xdg->surface, x, y, clip);
        draw_popups(t->xdg, clip);
    }
}

void output_fill(struct rect rect, const struct rect *clip, uint32_t color)
{
    fill(rect, clip, color);
}

void output_text(const char *text, int x, int y, int limit, uint32_t color, const struct rect *clip)
{
    draw_text(text, x, y, limit, color, clip);
}

int output_text_width(const char *text)
{
    int width = 0;
    while (*text) {
        const struct glyph *g = find_glyph(next_code(&text));
        width += g ? (int)g->width : 0;
    }
    return width;
}

int output_text_height(void)
{
    return FONT_HEIGHT;
}

void output_pixels(const uint32_t *pixels, int width, int height, struct rect to, const struct rect *clip)
{
    struct rect r = clip_rect(to, clip);
    if (rect_empty(&r))
        return;
    int to_w = to.x1 - to.x0, to_h = to.y1 - to.y0;
    for (int y = r.y0; y < r.y1; y++) {
        const uint32_t *src = pixels + (size_t)((int64_t)(y - to.y0) * height / to_h) * (size_t)width;
        uint32_t *dst = back_row(y);
        if (to_w == width) {
            memcpy(dst + r.x0, src + (r.x0 - to.x0), (size_t)(r.x1 - r.x0) * 4);
            continue;
        }
        for (int x = r.x0; x < r.x1; x++)
            dst[x] = src[(int64_t)(x - to.x0) * width / to_w];
    }
}

/* Последний кадр окна вместе с рамкой. Рисуем прямо в back, отдельный экран
 * тут жирно: память только что кончилась. Потом это место перерисуется.
 */
uint32_t *output_snapshot(const struct toplevel *t, struct rect *rect)
{
    struct rect screen = {0, 0, server.width, server.height};
    struct rect r = clip_rect(shell_frame_rect(t), &screen);
    int x, y;
    if (rect_empty(&r) || !shell_visible(t) || !surface_position(t->xdg->surface, &x, &y))
        return NULL;
    size_t width = (size_t)(r.x1 - r.x0);
    uint32_t *pixels = malloc(width * (size_t)(r.y1 - r.y0) * 4);
    if (!pixels)
        return NULL;
    fill(r, &r, COLOR_BACKGROUND);
    draw_frame(t, &r);
    draw_surface(t->xdg->surface, x, y, &r);
    for (int row = r.y0; row < r.y1; row++)
        memcpy(pixels + (size_t)(row - r.y0) * width, back_row(row) + r.x0, width * 4);
    output_damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
    *rect = r;
    return pixels;
}

static void compose(const struct rect *clip)
{
    const struct toplevel *full = covering_toplevel(true, clip);
    if (!full) {
        const struct toplevel *window = covering_toplevel(false, clip);
        if (!window) {
            if (!background_covers(clip))
                fill(*clip, clip, COLOR_BACKGROUND);
            draw_layers(PUREC_SHELL_V1_ROLE_BACKGROUND, clip);
        }
        draw_toplevels(false, window, clip);
        draw_layers(PUREC_SHELL_V1_ROLE_PANEL, clip);
    }
    draw_toplevels(true, full, clip);
    draw_layers(PUREC_SHELL_V1_ROLE_POPUP, clip);
    reaper_draw(clip);
}

static bool cursor_custom(void)
{
    return server.cursor && server.cursor->mapped;
}

static struct rect cursor_rect(void)
{
    int x = server.pointer_x, y = server.pointer_y;
    if (server.cursor_hidden)
        return (struct rect){0, 0, 0, 0};
    if (cursor_custom()) {
        x -= server.cursor_hot_x;
        y -= server.cursor_hot_y;
        return (struct rect){x, y, x + server.cursor->width, y + server.cursor->height};
    }
    const struct cursor_art *art = &arts[server.cursor_shape];
    x -= art->hot_x;
    y -= art->hot_y;
    return (struct rect){x, y, x + art->width, y + art->height};
}

static void cursor_overlay(int y, const struct rect *r)
{
    struct rect box = clip_rect(cursor_box, r);
    for (int x = box.x0; x < box.x1; x++) {
        int cx = x - cursor_box.x0, cy = y - cursor_box.y0;
        uint32_t *pixel = &line[x - r->x0];
        if (cursor_custom()) {
            uint32_t src = server.cursor->pixels[(size_t)cy * (size_t)server.cursor->width + (size_t)cx];
            *pixel = blend_premultiplied(server.cursor->opaque ? src | 0xFF000000u : src, *pixel);
            continue;
        }
        char c = arts[server.cursor_shape].rows[cy][cx];
        if (c != ' ')
            *pixel = c == 'X' ? 0x000000u : 0xFFFFFFu;
    }
}

static bool touches_cursor(const struct rect *r)
{
    struct rect shared = clip_rect(cursor_box, r);
    return !rect_empty(&shared);
}

static void copy_out(const struct rect *r)
{
    for (int y = r->y0; y < r->y1; y++) {
        uint32_t *dst = (uint32_t *)(uintptr_t)(fb.address + (uint64_t)y * fb.pitch_bytes) + r->x0;
        const uint32_t *src = back_row(y) + r->x0;
        size_t bytes = (size_t)(r->x1 - r->x0) * 4;
        if (y >= cursor_box.y0 && y < cursor_box.y1 && cursor_box.x0 < r->x1 && cursor_box.x1 > r->x0) {
            memcpy(line, src, bytes);
            cursor_overlay(y, r);
            src = line;
        }
        memcpy(dst, src, bytes);
    }
}

static void push(const struct rect *r)
{
    pc_fb_damage((uint32_t)r->x0, (uint32_t)r->y0, (uint32_t)(r->x1 - r->x0), (uint32_t)(r->y1 - r->y0));
}

static void present(const struct rect *rects, int count)
{
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < count; i++)
            if (touches_cursor(&rects[i]) == (pass == 0))
                copy_out(&rects[i]);
}

static void push_all(const struct rect *rects, int count, const struct rect *moved, int moved_count)
{
    struct rect cursor = {0, 0, 0, 0};
    if (moved_count) {
        cursor = moved_count == 2 ? join_rect(&moved[0], &moved[1]) : moved[0];
        push(&cursor);
    }
    for (int i = 0; i < count; i++) {
        struct rect inside = clip_rect(rects[i], &cursor);
        if (memcmp(&inside, &rects[i], sizeof(inside)) != 0)
            push(&rects[i]);
    }
}

static int cursor_update(struct rect out[2])
{
    if (!cursor_moved)
        return 0;
    struct rect screen = {0, 0, server.width, server.height};
    struct rect old = clip_rect(cursor_box, &screen);
    cursor_box = cursor_rect();
    cursor_moved = false;
    struct rect now = clip_rect(cursor_box, &screen);
    int count = 0;
    if (!rect_empty(&now))
        out[count++] = now;
    if (rect_empty(&old))
        return count;
    if (count && old.x0 < now.x1 + CURSOR_JOIN && now.x0 < old.x1 + CURSOR_JOIN && old.y0 < now.y1 + CURSOR_JOIN &&
        now.y0 < old.y1 + CURSOR_JOIN)
        out[0] = join_rect(&old, &now);
    else
        out[count++] = old;
    return count;
}

static void cursor_present(void *data)
{
    (void)data;
    cursor_idle = NULL;
    if (now_ms() - last_cursor < CURSOR_MS) {
        output_schedule_in(CURSOR_MS);
        return;
    }
    struct rect rects[2];
    int count = cursor_update(rects);
    last_cursor = now_ms();
    present(rects, count);
    push_all(rects, 0, rects, count);
}

void output_pointer_moved(void)
{
    cursor_moved = true;
    if (!cursor_idle && back)
        cursor_idle = wl_event_loop_add_idle(server.loop, cursor_present, NULL);
}

static bool surface_shown(struct surface *surface)
{
    if (!surface->mapped)
        return false;
    if (surface->role == ROLE_CURSOR)
        return server.cursor == surface;
    while (surface->role == ROLE_SUBSURFACE && surface->parent)
        surface = surface->parent;
    if (surface->layer)
        return true;
    if (!surface->xdg)
        return false;
    struct xdg_surface *xdg = surface->xdg;
    while (xdg && xdg->popup)
        xdg = xdg->popup->parent;
    return xdg && xdg->toplevel && shell_visible(xdg->toplevel);
}

static int render(void *data)
{
    (void)data;
    scheduled = false;
    last_frame = now_ms();
    STAT_BEGIN;
    int composed = damage_count;
    for (int i = 0; i < composed; i++)
        compose(&damage[i]);
    STAT(0);
    struct rect moved[2];
    int count = cursor_update(moved);
    for (int i = 0; i < count; i++)
        damage_add(moved[i]);
    if (count)
        last_cursor = last_frame;
    present(damage, damage_count);
    STAT(1);
    push_all(damage, damage_count, moved, count);
    STAT(2);
    damage_count = 0;
    struct surface *surface;
    wl_list_for_each(surface, &server.surfaces, link)
        if (!wl_list_empty(&surface->frames) && surface_shown(surface))
            surface_frames_done(surface, last_frame);
    return 0;
}

static void output_release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_output_interface output_impl = {.release = output_release};
static struct wl_list outputs;

static void output_destroyed(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void send_mode(struct wl_resource *resource)
{
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, server.width, server.height,
                        60000);
}

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_output_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &output_impl, NULL, output_destroyed);
    wl_list_insert(&outputs, wl_resource_get_link(resource));
    wl_output_send_geometry(resource, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "PureC", "Framebuffer",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    send_mode(resource);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION)
        wl_output_send_scale(resource, 1);
    if (version >= WL_OUTPUT_NAME_SINCE_VERSION)
        wl_output_send_name(resource, "FB-1");
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION)
        wl_output_send_done(resource);
}

static bool buffers_make(const struct fb_map_info *info)
{
    uint32_t *next_back = malloc((size_t)info->width * info->height * 4);
    uint32_t *next_line = malloc((size_t)info->width * 4);
    if (!next_back || !next_line) {
        free(next_back);
        free(next_line);
        return false;
    }
    free(back);
    free(line);
    back = next_back;
    line = next_line;
    fb = *info;
    server.width = (int)fb.width;
    server.height = (int)fb.height;
    server.workarea = (struct rect){0, 0, server.width, server.height};
    return true;
}

static bool map_screen(void)
{
    struct fb_map_info info;
    int32_t rc = pc_fb_map(&info);
    if (rc < 0 || info.bpp != 32 || !info.width || !info.height) {
        syslog(LOG_ERR, "cannot map the framebuffer (%d)", (int)rc);
        return false;
    }
    return buffers_make(&info);
}

bool output_set_mode(int width, int height, int scale)
{
    if (scale <= 0)
        scale = server.scale;
    bool same = width == server.width && height == server.height;
    if (same && scale == server.scale)
        return true;
    int old_w = server.width, old_h = server.height;
    if (!same && (width <= 0 || height <= 0 || pc_display_set_mode((uint32_t)width, (uint32_t)height, 32) < 0))
        return false;
    if (!same && !map_screen()) {
        if (pc_display_set_mode((uint32_t)old_w, (uint32_t)old_h, 32) >= 0)
            pc_fb_map(&fb);
        return false;
    }
    server.scale = scale;
    server.pointer_x = clamp_int(server.pointer_x, 0, server.width - 1);
    server.pointer_y = clamp_int(server.pointer_y, 0, server.height - 1);
    damage_count = 0;
    cursor_box = (struct rect){0, 0, 0, 0};
    output_damage_all();
    output_pointer_moved();
    struct wl_resource *resource;
    wl_resource_for_each(resource, &outputs)
    {
        send_mode(resource);
        if (wl_resource_get_version(resource) >= WL_OUTPUT_DONE_SINCE_VERSION)
            wl_output_send_done(resource);
    }
    return true;
}

bool output_init(void)
{
    int32_t rc = pc_display_claim();
    wl_list_init(&outputs);
    server.scale = 100;
    if (rc < 0) {
        syslog(LOG_ERR, "cannot claim the display (%d)", (int)rc);
        return false;
    }
    timer = wl_event_loop_add_timer(server.loop, render, NULL);
    if (!timer || !map_screen())
        return false;
    wl_global_create(server.display, &wl_output_interface, 4, NULL, bind_output);
    output_damage_all();
    return true;
}

void output_finish(void)
{
    if (timer)
        wl_event_source_remove(timer);
    timer = NULL;
    if (cursor_idle)
        wl_event_source_remove(cursor_idle);
    cursor_idle = NULL;
    free(back);
    back = NULL;
    free(line);
    pc_display_release();
#ifdef VIDEOD_STATS
    static const char *const names[] = {"compose", "copy", "push", "-"};
    for (int i = 0; i < 3; i++)
        printf("stat %s n=%llu avg=%lluus max=%lluus\n", names[i], (unsigned long long)stat_n[i],
               (unsigned long long)(stat_n[i] ? stat_us[i] / stat_n[i] : 0), (unsigned long long)stat_max[i]);
    fflush(stdout);
#endif
}

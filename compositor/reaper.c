#include "server.h"
#include "zaebysh_art.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Заёбыш приходит за теми, кого ядро убило за память.
 *
 * Убивает ядро, сразу и само: пока памяти нет, ждать красоты некогда. Сюда
 * приезжает только запись из /proc/oom_kills. Если у покойника было окно,
 * держим его последний кадр на экране, пока Заёбыш не дойдёт.
 */
#ifndef OOM_KILLS_PATH
#define OOM_KILLS_PATH "/proc/oom_kills"
#endif
#define POLL_MS 300
#define TICK_MS 16
#define SCREEN_MS 4500 /* столько идёт путь длиной в высоту экрана */
#define STEP_MS 190
#define LAG_MS 50
#define SIP_MS 1300
#define ORDER_MS 2200
#define SHOT_MS 1200
#define CRUSH_MS 260
#define JOBS_MAX 4
#define PARENTS_MAX 8
#define COLOR_BUBBLE 0xF5F3FFu
#define COLOR_INK 0x1B1630u

enum phase { PHASE_COME, PHASE_SIP, PHASE_ORDER, PHASE_LEAVE };

struct job {
    struct wl_list link;
    uint32_t pid;
    char name[32];
    struct rect target;
    uint32_t *ghost;
    struct rect ghost_rect;
};

struct client_watch {
    struct wl_listener destroy;
};

static struct wl_list jobs;
static struct wl_event_source *timer;
static struct wl_listener client_created;
static uint32_t last_seq;
static bool primed;

static struct job *job;
static enum phase phase;
/* Свои часы: если система встала колом, он тоже стоит, а не прыгает вперёд */
static uint32_t clock_ms, clock_seen;
static uint32_t phase_start, walk_ms;
static int from_x, from_y, stand_x, stand_y, at_x, at_y, pixel;
static struct rect shown;

static int sprite_size(void)
{
    return ZAEBYSH_SIZE * pixel;
}

static void job_free(struct job *j)
{
    free(j->ghost);
    free(j);
}

static struct toplevel *window_of(uint32_t pid)
{
    struct toplevel *t, *found = NULL;
    wl_list_for_each(t, &server.toplevels, link)
    {
        pid_t owner = 0;
        wl_client_get_credentials(wl_resource_get_client(t->resource), &owner, NULL, NULL);
        if ((uint32_t)owner == pid && shell_visible(t))
            found = t;
    }
    return found;
}

static void job_add(uint32_t pid, const char *name, struct toplevel *t)
{
    struct job *j = wl_list_length(&jobs) < JOBS_MAX ? calloc(1, sizeof(*j)) : NULL;
    if (!j)
        return;
    j->pid = pid;
    snprintf(j->name, sizeof(j->name), "%s", name);
    j->target = shell_frame_rect(t);
    wl_list_insert(jobs.prev, &j->link);
}

static void event_line(char *text)
{
    char *end;
    uint32_t seq = (uint32_t)strtoul(text, &end, 10);
    if (end == text || (int32_t)(seq - last_seq) <= 0)
        return;
    last_seq = seq;
    if (!primed)
        return;
    uint32_t pid = (uint32_t)strtoul(end, &end, 10);
    struct toplevel *t = window_of(pid);
    for (int i = 0; i < PARENTS_MAX; i++) {
        uint32_t parent = (uint32_t)strtoul(end, &end, 10);
        if (!t && parent)
            t = window_of(parent);
        if (*end != ',')
            break;
        end++;
    }
    if (*end == ' ')
        end++;
    if (t)
        job_add(pid, end, t);
}

static bool events_read(void)
{
    char text[2048];
    int fd = open(OOM_KILLS_PATH, O_RDONLY);
    if (fd < 0)
        return false;
    size_t length = 0;
    ssize_t got;
    while (length < sizeof(text) - 1 && (got = read(fd, text + length, sizeof(text) - 1 - length)) > 0)
        length += (size_t)got;
    close(fd);
    text[length] = '\0';
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        event_line(line);
    }
    primed = true;
    return true;
}

/* Клиент отвалился, но окна его ещё целы: последний шанс снять кадр */
static void client_gone(struct wl_listener *listener, void *data)
{
    struct client_watch *watch = wl_container_of(listener, watch, destroy);
    struct wl_client *client = data;
    pid_t pid = 0;
    wl_client_get_credentials(client, &pid, NULL, NULL);
    struct toplevel *t = timer ? window_of((uint32_t)pid) : NULL;
    if (t) {
        events_read();
        struct job *j;
        wl_list_for_each(j, &jobs, link)
            if (j->pid == (uint32_t)pid && !j->ghost)
                j->ghost = output_snapshot(t, &j->ghost_rect);
        if (job && job->pid == (uint32_t)pid && !job->ghost && phase < PHASE_ORDER)
            job->ghost = output_snapshot(t, &job->ghost_rect);
        if (!wl_list_empty(&jobs))
            wl_event_source_timer_update(timer, 1);
    }
    free(watch);
}

static void client_new(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct client_watch *watch = calloc(1, sizeof(*watch));
    if (!watch)
        return;
    watch->destroy.notify = client_gone;
    wl_client_add_destroy_listener(data, &watch->destroy);
}

static void bubble_text(char *text, size_t size)
{
    snprintf(text, size, "kill -9 %s", job->name);
}

static struct rect bubble_rect(void)
{
    char text[48];
    bubble_text(text, sizeof(text));
    int width = output_text_width(text) + 24, height = output_text_height() + 14;
    int x = clamp_int(at_x + (sprite_size() - width) / 2, 0, max_int(0, server.width - width));
    int y = max_int(0, at_y - height - 2 * pixel);
    return (struct rect){x, y, x + width, y + height};
}

static struct rect scene_rect(void)
{
    struct rect r = {at_x, at_y, at_x + sprite_size(), at_y + sprite_size()};
    if (phase == PHASE_ORDER) {
        struct rect b = bubble_rect();
        r.x0 = min_int(r.x0, b.x0);
        r.y0 = min_int(r.y0, b.y0);
        r.x1 = max_int(r.x1, b.x1);
        r.y1 = max_int(r.y1, b.y1 + 2 * pixel);
    }
    return r;
}

static void damage_rect(struct rect r)
{
    if (!rect_empty(&r))
        output_damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
}

static void phase_set(enum phase next)
{
    phase = next;
    phase_start = clock_ms;
}

static void job_begin(void)
{
    job = wl_container_of(jobs.next, job, link);
    wl_list_remove(&job->link);
    pixel = clamp_int(server.height / 200, 2, 10);
    int size = sprite_size();
    uint32_t corner = now_ms() / 7 + job->pid;
    bool right = corner & 1, bottom = corner & 2;
    from_x = right ? server.width : -size;
    from_y = bottom ? server.height - size : 0;
    /* Встаём сбоку, откуда пришли, и чуть заходим на окно */
    stand_x = right ? job->target.x1 - size / 4 : job->target.x0 - size * 3 / 4;
    stand_x = clamp_int(stand_x, 0, max_int(0, server.width - size));
    stand_y = clamp_int(job->target.y1 - size, 0, max_int(0, server.height - size));
    int dx = stand_x - from_x, dy = stand_y - from_y;
    int far = max_int(abs(dx), abs(dy));
    walk_ms = (uint32_t)clamp_int(far * SCREEN_MS / max_int(1, server.height), 2200, 7500);
    at_x = from_x;
    at_y = from_y;
    shown = (struct rect){0, 0, 0, 0};
    phase_set(PHASE_COME);
}

static void job_end(void)
{
    damage_rect(shown);
    if (job->ghost)
        damage_rect(job->ghost_rect);
    job_free(job);
    job = NULL;
}

/* Трогается и тормозит мягко, посередине идёт почти ровно. Всё в 1/1024 */
static int walked(uint32_t passed)
{
    int64_t t = passed < walk_ms ? (int64_t)passed * 1024 / walk_ms : 1024;
    int64_t smooth = t * t * (3 * 1024 - 2 * t) / (1024 * 1024);
    return (int)((t + smooth) / 2);
}

static void job_step(void)
{
    uint32_t passed = clock_ms - phase_start;
    if (phase == PHASE_COME || phase == PHASE_LEAVE) {
        int part = walked(passed);
        if (phase == PHASE_LEAVE)
            part = 1024 - part;
        at_x = from_x + (stand_x - from_x) * part / 1024;
        at_y = from_y + (stand_y - from_y) * part / 1024;
        if (passed >= walk_ms) {
            if (phase == PHASE_LEAVE) {
                job_end();
                return;
            }
            phase_set(PHASE_SIP);
        }
    } else if (phase == PHASE_SIP && passed >= SIP_MS) {
        phase_set(PHASE_ORDER);
    } else if (phase == PHASE_ORDER) {
        if (job->ghost && passed >= SHOT_MS)
            damage_rect(job->ghost_rect);
        if (job->ghost && passed >= SHOT_MS + CRUSH_MS) {
            free(job->ghost);
            job->ghost = NULL;
        }
        if (passed >= ORDER_MS)
            phase_set(PHASE_LEAVE);
    }
    damage_rect(shown);
    shown = scene_rect();
    damage_rect(shown);
}

static int tick(void *data)
{
    (void)data;
    static uint32_t last_poll;
    if (!primed || now_ms() - last_poll >= POLL_MS) {
        last_poll = now_ms();
        if (!events_read())
            return 0; /* ядро старое, приходить не за кем */
    }
    uint32_t now = now_ms();
    clock_ms += (uint32_t)min_int((int)(now - clock_seen), LAG_MS);
    clock_seen = now;
    if (!job && !wl_list_empty(&jobs))
        job_begin();
    if (job)
        job_step();
    wl_event_source_timer_update(timer, job ? TICK_MS : POLL_MS);
    return 0;
}

static int current_frame(void)
{
    uint32_t passed = clock_ms - phase_start;
    if (phase == PHASE_SIP)
        return ZAEBYSH_SIP + (int)(passed / 300 % 2);
    if (phase == PHASE_ORDER)
        return ZAEBYSH_ORDER + (int)(passed / 140 % 2);
    bool right = (stand_x > from_x) == (phase == PHASE_COME);
    return (right ? ZAEBYSH_RIGHT : ZAEBYSH_LEFT) + (int)(passed / STEP_MS % 4);
}

static void draw_sprite(const struct rect *clip)
{
    const char *const *rows = zaebysh_art[current_frame()];
    for (int y = 0; y < ZAEBYSH_SIZE; y++)
        for (int x = 0, run; x < ZAEBYSH_SIZE; x += run) {
            char c = rows[y][x];
            for (run = 1; x + run < ZAEBYSH_SIZE && rows[y][x + run] == c;)
                run++;
            if (c != '.')
                output_fill((struct rect){at_x + x * pixel, at_y + y * pixel, at_x + (x + run) * pixel,
                                          at_y + (y + 1) * pixel},
                            clip, zaebysh_color(c));
        }
}

static void draw_bubble(const struct rect *clip)
{
    char text[48];
    bubble_text(text, sizeof(text));
    struct rect b = bubble_rect();
    output_fill((struct rect){b.x0 + 2, b.y0, b.x1 - 2, b.y1}, clip, COLOR_INK);
    output_fill((struct rect){b.x0, b.y0 + 2, b.x1, b.y1 - 2}, clip, COLOR_INK);
    output_fill((struct rect){b.x0 + 2, b.y0 + 2, b.x1 - 2, b.y1 - 2}, clip, COLOR_BUBBLE);
    int tail = clamp_int(at_x + sprite_size() / 2, b.x0 + 8, b.x1 - 8);
    output_fill((struct rect){tail - pixel, b.y1 - 2, tail + pixel, b.y1 + pixel}, clip, COLOR_BUBBLE);
    struct rect inner = {max_int(b.x0, clip->x0), max_int(b.y0, clip->y0), min_int(b.x1, clip->x1),
                         min_int(b.y1, clip->y1)};
    if (!rect_empty(&inner))
        output_text(text, b.x0 + 12, b.y0 + 7, b.x1, COLOR_INK, &inner);
}

static void draw_ghost(const struct job *j, const struct rect *clip)
{
    struct rect r = j->ghost_rect;
    int width = r.x1 - r.x0, height = r.y1 - r.y0;
    uint32_t passed = clock_ms - phase_start;
    if (j == job && phase == PHASE_ORDER && passed > SHOT_MS) {
        /* Схлопывается в полоску, как старый телевизор */
        int left = CRUSH_MS - (int)(passed - SHOT_MS);
        if (left <= 0)
            return;
        int cut = (height - max_int(2, height * left / CRUSH_MS)) / 2;
        r.y0 += cut;
        r.y1 -= cut;
    }
    output_pixels(j->ghost, width, height, r, clip);
}

void reaper_draw(const struct rect *clip)
{
    struct job *j;
    wl_list_for_each_reverse(j, &jobs, link)
        if (j->ghost)
            draw_ghost(j, clip);
    if (!job)
        return;
    if (job->ghost)
        draw_ghost(job, clip);
    draw_sprite(clip);
    if (phase == PHASE_ORDER)
        draw_bubble(clip);
}

void reaper_init(void)
{
    wl_list_init(&jobs);
    client_created.notify = client_new;
    wl_display_add_client_created_listener(server.display, &client_created);
    timer = wl_event_loop_add_timer(server.loop, tick, NULL);
    if (timer)
        wl_event_source_timer_update(timer, POLL_MS);
}

void reaper_finish(void)
{
    if (timer)
        wl_event_source_remove(timer);
    timer = NULL;
    struct job *j, *next;
    wl_list_for_each_safe(j, next, &jobs, link)
        job_free(j);
    wl_list_init(&jobs);
    if (job)
        job_free(job);
    job = NULL;
}

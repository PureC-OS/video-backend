#include "vb.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

struct vb_window {
    uint32_t id;
    int x, y;
    int width, height;
    uint32_t *pixels;
    size_t bytes;
    char shm[VB_TEXT_MAX];
    void *user;
    struct vb_window *next;
};

static int sock = -1;
static int screen_w, screen_h;
static int server_version;
static int work_x, work_y, work_w, work_h;
static struct vb_window *windows;
static struct vb_msg *queue;
static size_t queue_head, queue_count, queue_cap;
static int screen_scale = 100;
static char inbuf[sizeof(struct vb_msg)];
static size_t inhave;
static unsigned shm_counter;

int vb_fd(void)
{
    return sock;
}

void vb_screen_size(int *width, int *height)
{
    if (width)
        *width = screen_w;
    if (height)
        *height = screen_h;
}

static int send_msg(const struct vb_msg *m)
{
    const char *p = (const char *)m;
    size_t left = sizeof(*m);
    while (left) {
        ssize_t n = send(sock, p, left, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

static int read_msg(struct vb_msg *out, int timeout_ms)
{
    for (;;) {
        if (inhave == sizeof(struct vb_msg)) {
            memcpy(out, inbuf, sizeof(*out));
            inhave = 0;
            return 1;
        }
        struct pollfd p = {.fd = sock, .events = POLLIN};
        int r = poll(&p, 1, timeout_ms);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -1;
        if (r == 0)
            return 0;
        ssize_t n = recv(sock, inbuf + inhave, sizeof(inbuf) - inhave, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        inhave += (size_t)n;
    }
}

static void enqueue(const struct vb_msg *m)
{
    if (queue_count == queue_cap) {
        size_t cap = queue_cap ? queue_cap * 2 : 64;
        struct vb_msg *grown = malloc(cap * sizeof(*grown));
        if (!grown)
            return;
        for (size_t i = 0; i < queue_count; i++)
            grown[i] = queue[(queue_head + i) % queue_cap];
        free(queue);
        queue = grown;
        queue_cap = cap;
        queue_head = 0;
    }
    queue[(queue_head + queue_count) % queue_cap] = *m;
    queue_count++;
}

static int wait_token(uint32_t type, int token, struct vb_msg *out)
{
    for (;;) {
        struct vb_msg m;
        int r = read_msg(&m, 5000);
        if (r <= 0)
            return -1;
        if (m.type == type && m.b == token) {
            *out = m;
            return 0;
        }
        enqueue(&m);
    }
}

static int wait_for(uint32_t type, const char *text, struct vb_msg *out)
{
    for (;;) {
        struct vb_msg m;
        int r = read_msg(&m, 5000);
        if (r <= 0)
            return -1;
        if (m.type == type && (!text || !strncmp(m.text, text, sizeof(m.text)))) {
            *out = m;
            return 0;
        }
        if (m.type == VB_ERROR && (!text || !strncmp(m.text, text, sizeof(m.text)))) {
            *out = m;
            return -1;
        }
        enqueue(&m);
    }
}

int vb_connect(void)
{
    if (sock >= 0)
        return 0;
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", VB_SOCKET_PATH);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        sock = -1;
        return -1;
    }
    struct vb_msg r;
    memset(&r, 0, sizeof(r));
    int version = VB_PROTO_VERSION;
    for (;;) {
        struct vb_msg m;
        memset(&m, 0, sizeof(m));
        m.type = VB_HELLO;
        m.a = version;
        if (send_msg(&m) == 0 && wait_for(VB_WELCOME, NULL, &r) == 0)
            break;
        if (sock >= 0 && r.type == VB_ERROR && r.a == VB_ERR_VERSION && version > VB_PROTO_MIN_VERSION) {
            version--;
            continue;
        }
        close(sock);
        sock = -1;
        return -1;
    }
    server_version = version;
    screen_w = r.a;
    screen_h = r.b;
    screen_scale = r.d > 0 ? r.d : 100;
    work_x = 0;
    work_y = 0;
    work_w = r.a;
    work_h = r.b;
    return 0;
}

static void free_window(struct vb_window *w)
{
    struct vb_window **p = &windows;
    while (*p && *p != w)
        p = &(*p)->next;
    if (*p)
        *p = w->next;
    if (w->pixels)
        munmap(w->pixels, w->bytes);
    free(w);
}

void vb_disconnect(void)
{
    while (windows)
        free_window(windows);
    if (sock >= 0)
        close(sock);
    sock = -1;
    free(queue);
    queue = NULL;
    queue_head = queue_count = queue_cap = 0;
    inhave = 0;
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

static struct vb_window *create(int x, int y, int width, int height, const char *title, int role);

struct vb_window *vb_window_create_at(int x, int y, int width, int height, const char *title)
{
    return create(x, y, width, height, title, VB_ROLE_NORMAL);
}

struct vb_window *vb_window_create_role(int x, int y, int width, int height, const char *title, int role)
{
    return create(x, y, width, height, title, role);
}

static struct vb_window *create(int x, int y, int width, int height, const char *title, int role)
{
    if (sock < 0 && vb_connect() < 0)
        return NULL;
    if (width <= 0 || height <= 0 || width > VB_MAX_SIZE || height > VB_MAX_SIZE)
        return NULL;
    struct vb_window *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->width = width;
    w->height = height;
    w->bytes = (size_t)width * (size_t)height * 4;
    snprintf(w->shm, sizeof(w->shm), "/vb-%d-%u", (int)getpid(), shm_counter++);
    int fd = shm_open(w->shm, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        free(w);
        return NULL;
    }
    if (ftruncate(fd, (off_t)w->bytes) < 0) {
        close(fd);
        shm_unlink(w->shm);
        free(w);
        return NULL;
    }
    void *map = mmap(NULL, w->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED || !map) {
        shm_unlink(w->shm);
        free(w);
        return NULL;
    }
    w->pixels = map;
    memset(w->pixels, 0, w->bytes);
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_CREATE;
    m.a = width;
    m.b = height;
    m.c = x;
    m.d = y;
    m.e = (uint32_t)role;
    memcpy(m.text, w->shm, sizeof(m.text));
    struct vb_msg r;
    int ok = send_msg(&m) == 0 && wait_for(VB_CREATED, w->shm, &r) == 0;
    shm_unlink(w->shm);
    if (!ok) {
        munmap(w->pixels, w->bytes);
        free(w);
        return NULL;
    }
    w->id = r.window;
    w->x = r.a;
    w->y = r.b;
    w->next = windows;
    windows = w;
    if (title)
        vb_window_title(w, title);
    return w;
}

struct vb_window *vb_window_create(int width, int height, const char *title)
{
    return vb_window_create_at(-1, -1, width, height, title);
}

static void simple(uint32_t type, const struct vb_window *w, int a, int b, int c, int d, const char *text)
{
    if (sock < 0 || !w)
        return;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.window = w->id;
    m.a = a;
    m.b = b;
    m.c = c;
    m.d = d;
    if (text)
        snprintf(m.text, sizeof(m.text), "%s", text);
    send_msg(&m);
}

static void global(uint32_t type, uint32_t id)
{
    if (sock < 0)
        return;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.window = id;
    send_msg(&m);
}

void vb_tasks_subscribe(void)
{
    global(VB_TASKS_SUBSCRIBE, 0);
}

void vb_task_activate(uint32_t id)
{
    global(VB_ACTIVATE, id);
}

void vb_task_minimize(uint32_t id)
{
    global(VB_MINIMIZE, id);
}

void vb_window_destroy(struct vb_window *w)
{
    if (!w)
        return;
    simple(VB_DESTROY, w, 0, 0, 0, 0, NULL);
    free_window(w);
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
    simple(VB_DAMAGE, w, x, y, width, height, NULL);
}

void vb_window_damage_all(struct vb_window *w)
{
    if (w)
        simple(VB_DAMAGE, w, 0, 0, w->width, w->height, NULL);
}

void vb_window_title(struct vb_window *w, const char *title)
{
    simple(VB_TITLE, w, 0, 0, 0, 0, title);
}

void vb_window_move(struct vb_window *w)
{
    simple(VB_MOVE, w, 0, 0, 0, 0, NULL);
}

void vb_window_raise(struct vb_window *w)
{
    simple(VB_RAISE, w, 0, 0, 0, 0, NULL);
}

int vb_server_version(void)
{
    return server_version;
}

void vb_set_mode(int width, int height)
{
    vb_set_mode_scale(width, height, 0);
}

int vb_set_mode_scale(int width, int height, int scale)
{
    if (sock < 0 || server_version < 3 || (scale != 0 && server_version < 4))
        return -1;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_SET_MODE;
    m.a = width;
    m.b = height;
    m.c = scale;
    return send_msg(&m);
}

int vb_screen_scale(void)
{
    return screen_scale;
}

int vb_window_move_to(struct vb_window *w, int x, int y)
{
    if (!w || sock < 0 || server_version < 4)
        return -1;
    simple(VB_MOVE_TO, w, x, y, 0, 0, NULL);
    w->x = x;
    w->y = y;
    return 0;
}

static int blob_send(const char *mime, const void *data, size_t size, char *name, size_t name_size)
{
    size_t mime_len = mime ? strlen(mime) : 0, total = mime_len + size;
    if (!total)
        return -1;
    snprintf(name, name_size, "/vbc-%d-%u", (int)getpid(), shm_counter++);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)total) < 0) {
        close(fd);
        shm_unlink(name);
        return -1;
    }
    void *map = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED || !map) {
        shm_unlink(name);
        return -1;
    }
    if (mime_len)
        memcpy(map, mime, mime_len);
    if (size)
        memcpy((unsigned char *)map + mime_len, data, size);
    munmap(map, total);
    return 0;
}

static int blob_receive(const char *name, size_t mime_len, char *mime_out, size_t mime_size, void **data,
                        size_t *size)
{
    int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0 || mime_len > (size_t)st.st_size) {
        close(fd);
        shm_unlink(name);
        return -1;
    }
    size_t total = (size_t)st.st_size;
    const unsigned char *map = NULL;
    if (total) {
        void *m = mmap(NULL, total, PROT_READ, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED || !m) {
            close(fd);
            shm_unlink(name);
            return -1;
        }
        map = m;
    }
    close(fd);
    size_t len = total - mime_len;
    unsigned char *copy = data ? malloc(len + 1) : NULL;
    if (data && !copy) {
        if (map)
            munmap((void *)map, total);
        shm_unlink(name);
        return -1;
    }
    if (mime_out && mime_size) {
        size_t n = mime_len < mime_size - 1 ? mime_len : mime_size - 1;
        if (n)
            memcpy(mime_out, map, n);
        mime_out[n] = 0;
    }
    if (copy) {
        if (len)
            memcpy(copy, map + mime_len, len);
        copy[len] = 0;
        *data = copy;
        *size = len;
    }
    if (map)
        munmap((void *)map, total);
    shm_unlink(name);
    return 0;
}

int vb_clipboard_set(const char *mime, const void *data, size_t size)
{
    if (sock < 0 || server_version < 4 || (!data && size))
        return -1;
    if (!mime)
        mime = VB_MIME_TEXT;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_CLIPBOARD_SET;
    m.a = (int)strlen(mime);
    if (blob_send(mime, data, size, m.text, sizeof(m.text)) < 0)
        return -1;
    char name[VB_TEXT_MAX];
    memcpy(name, m.text, sizeof(name));
    struct vb_msg r;
    int ok = send_msg(&m) == 0 && wait_for(VB_BLOB_ACK, name, &r) == 0 && r.a == 0;
    shm_unlink(name);
    return ok ? 0 : -1;
}

int vb_clipboard_set_text(const char *text)
{
    return vb_clipboard_set(VB_MIME_TEXT, text, text ? strlen(text) : 0);
}

int vb_clipboard_clear(void)
{
    if (sock < 0 || server_version < 4)
        return -1;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_CLIPBOARD_SET;
    struct vb_msg r;
    return send_msg(&m) == 0 && wait_for(VB_BLOB_ACK, "", &r) == 0 && r.a == 0 ? 0 : -1;
}

int vb_clipboard_request(const char *mime, char *mime_out, size_t mime_size, void **data, size_t *size)
{
    if (sock < 0 || server_version < 4 || !data || !size)
        return -1;
    static int token;
    int my = ++token;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_CLIPBOARD_REQUEST;
    m.a = my;
    if (mime)
        snprintf(m.text, sizeof(m.text), "%s", mime);
    struct vb_msg r;
    if (send_msg(&m) < 0 || wait_token(VB_CLIPBOARD_DATA, my, &r) < 0 || !r.c || !r.text[0])
        return -1;
    r.text[VB_TEXT_MAX - 1] = 0;
    return blob_receive(r.text, (size_t)r.a, mime_out, mime_size, data, size);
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
    if (!source || sock < 0 || server_version < 4 || (!data && size))
        return -1;
    if (!mime)
        mime = VB_MIME_TEXT;
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_DND_START;
    m.window = source->id;
    m.a = (int)strlen(mime);
    if (blob_send(mime, data, size, m.text, sizeof(m.text)) < 0)
        return -1;
    char name[VB_TEXT_MAX];
    memcpy(name, m.text, sizeof(name));
    struct vb_msg r;
    int ok = send_msg(&m) == 0 && wait_for(VB_BLOB_ACK, name, &r) == 0 && r.a == 0;
    shm_unlink(name);
    return ok ? 0 : -1;
}

void vb_dnd_reply(struct vb_window *target, bool accept)
{
    if (server_version >= 4)
        simple(VB_DND_REPLY, target, accept ? 1 : 0, 0, 0, 0, NULL);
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
    if (!w || sock < 0 || server_version < 3 || width <= 0 || height <= 0 || width > VB_MAX_SIZE ||
        height > VB_MAX_SIZE)
        return -1;
    if (width == w->width && height == w->height)
        return 0;
    size_t bytes = (size_t)width * (size_t)height * 4;
    char name[VB_TEXT_MAX];
    snprintf(name, sizeof(name), "/vb-%d-%u", (int)getpid(), shm_counter++);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)bytes) < 0) {
        close(fd);
        shm_unlink(name);
        return -1;
    }
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED || !map) {
        shm_unlink(name);
        return -1;
    }
    memset(map, 0, bytes);
    struct vb_msg m;
    memset(&m, 0, sizeof(m));
    m.type = VB_RESIZE;
    m.window = w->id;
    m.a = width;
    m.b = height;
    memcpy(m.text, name, sizeof(m.text));
    struct vb_msg r;
    int ok = send_msg(&m) == 0 && wait_for(VB_RESIZED, name, &r) == 0;
    shm_unlink(name);
    if (!ok) {
        munmap(map, bytes);
        return -1;
    }
    munmap(w->pixels, w->bytes);
    w->pixels = map;
    w->bytes = bytes;
    w->width = width;
    w->height = height;
    snprintf(w->shm, sizeof(w->shm), "%s", name);
    return 0;
}

void vb_window_set_state(struct vb_window *w, int state)
{
    if (server_version >= 3)
        simple(VB_SET_STATE, w, state, 0, 0, 0, NULL);
    else if (state == VB_STATE_MINIMIZED && w)
        vb_task_minimize(w->id);
}

void vb_window_start_resize(struct vb_window *w, uint32_t edges)
{
    if (server_version >= 3)
        simple(VB_RESIZE_START, w, (int)edges, 0, 0, 0, NULL);
}

void vb_window_set_cursor(struct vb_window *w, int cursor)
{
    if (server_version >= 3)
        simple(VB_CURSOR, w, cursor, 0, 0, 0, NULL);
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

static struct vb_window *by_id(uint32_t id)
{
    for (struct vb_window *w = windows; w; w = w->next)
        if (w->id == id)
            return w;
    return NULL;
}

static bool convert(const struct vb_msg *m, struct vb_event_ex *e)
{
    memset(e, 0, sizeof(*e));
    e->window = by_id(m->window);
    switch (m->type) {
    case VB_KEY:
        e->type = VB_EVENT_KEY;
        e->key = m->a;
        e->pressed = m->b != 0;
        e->repeat = m->c != 0;
        e->mods = (uint8_t)m->d;
        break;
    case VB_POINTER:
        e->type = VB_EVENT_POINTER;
        e->x = m->a;
        e->y = m->b;
        e->buttons = (uint32_t)m->c;
        e->wheel = m->d;
        e->changed = m->e;
        break;
    case VB_ENTER:
        e->type = VB_EVENT_ENTER;
        e->x = m->a;
        e->y = m->b;
        break;
    case VB_LEAVE:
        e->type = VB_EVENT_LEAVE;
        break;
    case VB_FOCUS:
        e->type = VB_EVENT_FOCUS;
        e->focused = m->a != 0;
        break;
    case VB_CLOSE:
        e->type = VB_EVENT_CLOSE;
        break;
    case VB_POPUP_DONE:
        e->type = VB_EVENT_POPUP_DONE;
        break;
    case VB_CONFIGURE:
        e->type = VB_EVENT_CONFIGURE;
        e->x = m->a;
        e->y = m->b;
        e->width = m->c;
        e->height = m->d;
        e->state = (int)m->e;
        if (e->window) {
            e->window->x = m->a;
            e->window->y = m->b;
        }
        break;
    case VB_SCREEN:
        screen_w = m->a;
        screen_h = m->b;
        if (m->c > 0)
            screen_scale = m->c;
        e->type = VB_EVENT_SCREEN;
        e->width = m->a;
        e->height = m->b;
        e->scale = screen_scale;
        e->window = NULL;
        return true;
    case VB_ERROR:
        if (strncmp(m->text, "mode", sizeof(m->text)) != 0)
            return false;
        e->type = VB_EVENT_MODE_FAILED;
        e->width = screen_w;
        e->height = screen_h;
        e->scale = screen_scale;
        e->window = NULL;
        return true;
    case VB_CLIPBOARD_CHANGED:
        e->type = VB_EVENT_CLIPBOARD_CHANGED;
        e->accepted = m->a != 0;
        e->own = m->b != 0;
        memcpy(e->mime, m->text, sizeof(e->mime));
        e->mime[sizeof(e->mime) - 1] = 0;
        e->window = NULL;
        return true;
    case VB_DND_ENTER:
        e->type = VB_EVENT_DND_ENTER;
        e->x = m->a;
        e->y = m->b;
        memcpy(e->mime, m->text, sizeof(e->mime));
        e->mime[sizeof(e->mime) - 1] = 0;
        break;
    case VB_DND_MOTION:
        e->type = VB_EVENT_DND_MOTION;
        e->x = m->a;
        e->y = m->b;
        break;
    case VB_DND_LEAVE:
        e->type = VB_EVENT_DND_LEAVE;
        break;
    case VB_DND_DROP: {
        char name[VB_TEXT_MAX];
        memcpy(name, m->text, sizeof(name));
        name[sizeof(name) - 1] = 0;
        e->type = VB_EVENT_DND_DROP;
        e->x = m->a;
        e->y = m->b;
        if (blob_receive(name, (size_t)m->c, e->mime, sizeof(e->mime), &e->data, &e->size) < 0) {
            e->data = NULL;
            e->size = 0;
        }
        break;
    }
    case VB_DND_FINISHED:
        e->type = VB_EVENT_DND_FINISHED;
        e->accepted = m->a != 0;
        e->cancelled = m->b != 0;
        break;
    case VB_WORKAREA:
        work_x = m->a;
        work_y = m->b;
        work_w = m->c;
        work_h = m->d;
        e->type = VB_EVENT_WORKAREA;
        e->x = m->a;
        e->y = m->b;
        return true;
    case VB_TASK:
        e->type = VB_EVENT_TASK;
        e->task_id = m->window;
        e->task_flags = (uint32_t)m->a;
        memcpy(e->title, m->text, sizeof(e->title));
        e->title[sizeof(e->title) - 1] = 0;
        e->window = NULL;
        return true;
    case VB_TASK_GONE:
        e->type = VB_EVENT_TASK_GONE;
        e->task_id = m->window;
        e->window = NULL;
        return true;
    default:
        return false;
    }
    return e->window != NULL;
}

int vb_next_event_ex(struct vb_event_ex *event, int timeout_ms)
{
    if (sock < 0) {
        memset(event, 0, sizeof(*event));
        event->type = VB_EVENT_DISCONNECT;
        return -1;
    }
    while (queue_count) {
        struct vb_msg m = queue[queue_head];
        queue_head = (queue_head + 1) % queue_cap;
        queue_count--;
        if (convert(&m, event))
            return 1;
    }
    for (;;) {
        struct vb_msg m;
        int r = read_msg(&m, timeout_ms);
        if (r < 0) {
            memset(event, 0, sizeof(*event));
            event->type = VB_EVENT_DISCONNECT;
            return -1;
        }
        if (r == 0)
            return 0;
        if (convert(&m, event))
            return 1;
        timeout_ms = 0;
    }
}

int vb_next_event(struct vb_event *event, int timeout_ms)
{
    struct vb_event_ex ex;
    memset(&ex, 0, sizeof(ex));
    int r = vb_next_event_ex(&ex, timeout_ms);
    vb_event_release(&ex);
    if (r != 0)
        memcpy(event, &ex, sizeof(*event));
    return r;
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
    return (shift ? upper : lower)[k - 0x04];
}

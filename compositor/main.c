#include "server.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>

#ifndef RUNTIME_DIR
#define RUNTIME_DIR "/run"
#endif

struct server server;
static struct wl_event_source *signals[2];

uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void log_wayland(const char *format, va_list args)
{
    char *text = NULL;
    if (vasprintf(&text, format, args) >= 0)
        syslog(LOG_WARNING, "%s", text);
    free(text);
}

static int on_signal(int sig, void *data)
{
    (void)sig;
    (void)data;
    wl_display_terminate(server.display);
    return 0;
}

static int start(void)
{
    signals[0] = wl_event_loop_add_signal(server.loop, SIGTERM, on_signal, NULL);
    signals[1] = wl_event_loop_add_signal(server.loop, SIGINT, on_signal, NULL);
    surfaces_init();
    shell_init();
    desktop_init();
    data_init();
    reaper_init();
    if (!output_init() || !seat_init())
        return 1;
    desktop_start();
    mkdir(RUNTIME_DIR, 0755);
    setenv("XDG_RUNTIME_DIR", RUNTIME_DIR, 1);
    const char *socket = wl_display_add_socket_auto(server.display);
    if (!socket) {
        syslog(LOG_ERR, "cannot create a socket in %s", RUNTIME_DIR);
        return 1;
    }
    char path[sizeof(RUNTIME_DIR) + 32];
    snprintf(path, sizeof(path), "%s/%s", RUNTIME_DIR, socket);
    chmod(path, 0666);
    syslog(LOG_INFO, "display %dx%d, listening on %s", server.width, server.height, path);
    wl_display_run(server.display);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--version")) {
        printf("videod %s \"Пиздобол\"\nWayland compositor for PureC OS\n", VIDEOD_VERSION);
        return 0;
    }
    openlog("videod", 0, LOG_DAEMON);
    signal(SIGPIPE, SIG_IGN);
    wl_log_set_handler_server(log_wayland);
    server.display = wl_display_create();
    if (!server.display) {
        fprintf(stderr, "videod: cannot create the Wayland display\n");
        return 1;
    }
    server.loop = wl_display_get_event_loop(server.display);
    int result = start();
    if (result)
        fprintf(stderr, "videod: cannot start, see the system log\n");
    wl_display_destroy_clients(server.display);
    reaper_finish();
    seat_finish();
    output_finish();
    for (int i = 0; i < 2; i++)
        if (signals[i])
            wl_event_source_remove(signals[i]);
    wl_display_destroy(server.display);
    return result;
}

#include "app.h"
#include <X11/Xatom.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t stop;

static void on_signal(int signal_number) { (void)signal_number; stop = 1; }

static void help(FILE *out) {
    fputs("View " VIEW_VERSION "\n"
          "Usage: view [--] [FILE|DIRECTORY]\n"
          "       view open [--reuse] FILE|DIRECTORY\n"
          "       view status | raise | quit | reload\n"
          "       view prev | next | first | last | goto NUMBER\n"
          "       view zoom PERCENT | zoom-in | zoom-out | fit | width | actual\n"
          "       view fullscreen|gallery|sidebar|info|present [on|off|toggle]\n"
          "       view print\n"
          "       view find TEXT | find-next | find-prev | clear-search | copy\n"
          "       view up | down | page-up | page-down | scroll PIXELS\n"
          "       view --socket | --version | --help\n", out);
}

static bool parse_number(const char *s, double *out) {
    char *end;
    errno = 0;
    double value = strtod(s, &end);
    if (end == s || *end || errno || !isfinite(value)) return false;
    *out = value;
    return true;
}

static bool parse_toggle(const char *s, bool before, bool *out) {
    if (!strcmp(s, "toggle")) *out = !before;
    else if (!strcmp(s, "on")) *out = true;
    else if (!strcmp(s, "off")) *out = false;
    else return false;
    return true;
}

static void json_string(const char *s, char *out, size_t capacity) {
    if (!s) { snprintf(out, capacity, "null"); return; }
    size_t pos = 0;
    out[pos++] = '"';
    for (const char *end = s + strlen(s); s < end && pos + 8 < capacity; ) {
        uint32_t cp = utf8_next(&s, end);
        if (cp < 32) pos += snprintf(out + pos, capacity - pos, "\\u%04x", cp);
        else if (cp == '"' || cp == '\\') { out[pos++] = '\\'; out[pos++] = cp; }
        else pos += utf8_encode(out + pos, cp);
    }
    out[pos++] = '"';
    out[pos] = 0;
}

static void status(App *a, char reply[IPC_MAX]) {
    Document *d = &a->doc;
    char path[IPC_MAX - 600], query[3072];
    json_string(d->path, path, sizeof path);
    json_string(d->query, query, sizeof query);
    int n = snprintf(reply, IPC_MAX,
        "{\"version\":\"%s\",\"path\":%s,\"kind\":\"%s\",\"index\":%d,\"count\":%d,"
        "\"zoom\":%.2f,\"fullscreen\":%s,\"gallery\":%s,\"sidebar\":%s,"
        "\"info\":%s,\"presenting\":%s,\"thumbnail_height\":%.0f,\"sidebar_width\":%.0f,"
        "\"metadata_fields\":%d,\"metadata_loading\":%s,\"loading\":%s,"
        "\"query\":", VIEW_VERSION, path, d->pdf ? "pdf" : d->picture.pixels ? "image" : "empty",
        d->count ? d->current + 1 : 0, d->count, a->layout.scale * a->ui_scale * 100,
        a->fullscreen ? "true" : "false", a->gallery ? "true" : "false", a->sidebar ? "true" : "false",
        a->info ? "true" : "false", a->presenting ? "true" : "false",
        a->layout.strip.h ? a->layout.strip.h - 42 : 0, a->layout.sidebar.w,
        a->metadata.count, a->metadata.extra.fd >= 0 ? "true" : "false", a->load ? "true" : "false");
    size_t remaining = IPC_MAX - n;
    size_t len = strlen(query);
    if (len + 140 >= remaining) strcpy(query, "\"\"");
    snprintf(reply + n, remaining,
        "%s,\"matches\":%zu,\"active_match\":%d,\"searching\":%s,\"update\":\"%s\"}",
        query, d->num_matches, d->active_match + 1, d->searching ? "true" : "false", a->update);
}

static Action action_for(const char *cmd) {
    for (int i = 0; i < ACTIONS; ++i)
        if (!strcmp(action_names[i], cmd)) return i;
    return ACTIONS;
}

static bool command(App *a, int argc, const char *const *argv, char reply[IPC_MAX]) {
    Document *d = &a->doc;
    if (!argc) { strcpy(reply, "Missing command"); return false; }
    const char *cmd = argv[0], *arg = argc > 1 ? argv[1] : "";
    Action action = action_for(cmd);
    double value;
    if (!strcmp(cmd, "status") && argc == 1) {
        app_layout(a);
        status(a, reply);
    } else if (!strcmp(cmd, "raise") && argc == 1) {
        x11_raise(a);
    } else if (a->load && (action != QUIT || argc != 1)) {
        strcpy(reply, "A file is already loading");
        return false;
    } else if (action == FIND && argc == 2) {
        if (!d->pdf) { strcpy(reply, "Open a PDF before searching"); return false; }
        if (strlen(arg) >= sizeof d->query) { strcpy(reply, "Search exceeds 511 bytes"); return false; }
        document_search(d, arg);
        if (a->prompt == PROMPT_FIND) app_prompt(a, PROMPT_NONE);
    } else if (!strcmp(cmd, "goto") && argc == 2 && parse_number(arg, &value) &&
               value >= 1 && value <= d->count && value == floor(value)) {
        int i = (int)value - 1;
        if (d->pdf) app_jump(a, i);
        else if (i != d->current) {
            app_item(a, i);
            if (d->current != i) { snprintf(reply, IPC_MAX, "%s", a->toast); return false; }
        }
    } else if (!strcmp(cmd, "zoom") && argc == 2 && parse_number(arg, &value) &&
               d->path && value >= 1 && value <= 3200) {
        app_zoom(a, SCALE_MANUAL, value / (100 * a->ui_scale));
    } else if (!strcmp(cmd, "scroll") && argc == 2 && parse_number(arg, &value) &&
               fabs(value) <= 1000000000) {
        app_scroll(a, value / a->ui_scale);
    } else if (!strcmp(cmd, "width") && argc == 1) {
        app_zoom(a, SCALE_WIDTH, 1);
    } else if (!strcmp(cmd, "clear-search") && argc == 1) {
        if (d->pdf) document_search(d, "");
    } else if ((action == PRESENT || action == PRINT) && !d->path) {
        strcpy(reply, "Open a file first");
        return false;
    } else if ((action == FULLSCREEN || action == GALLERY || action == SIDEBAR ||
                action == INFO || action == PRESENT) && argc <= 2) {
        bool before = action == FULLSCREEN ? a->fullscreen_requested :
                      action == GALLERY ? a->gallery : action == SIDEBAR ? a->sidebar :
                      action == INFO ? a->info : a->presenting;
        bool after;
        if (!parse_toggle(argc == 2 ? arg : "toggle", before, &after)) {
            strcpy(reply, "Expected on, off, or toggle");
            return false;
        }
        if (before != after) {
            if (action == FULLSCREEN) app_set_fullscreen(a, after);
            else if (action == SIDEBAR && !d->pdf) a->sidebar = after;
            else app_action(a, action);
        }
    } else if (action != ACTIONS && argc == 1) {
        const char *before = d->path;
        int index = d->current;
        double time = a->toast_until;
        app_action(a, action);
        if ((action == NEXT || action == PREV || action == FIRST || action == LAST) &&
            before && !d->pdf && d->current == index && a->toast_until > time) {
            snprintf(reply, IPC_MAX, "%s", a->toast);
            return false;
        }
    } else {
        snprintf(reply, IPC_MAX, "Invalid command or argument: %.180s", cmd);
        return false;
    }
    if (strcmp(cmd, "status")) a->dirty = true;
    return true;
}

static void receive(App *a) {
    char request[IPC_MAX], response[IPC_MAX] = "";
    size_t length;
    int fd = ipc_accept(&a->ipc, request, &length);
    if (fd < 0) return;
    const char *args[8];
    int n = 0;
    for (size_t i = 0; i < length; ) {
        if (n == (int)(sizeof args / sizeof *args)) {
            ipc_reply(fd, false, "Too many arguments");
            return;
        }
        args[n++] = request + i;
        i += strlen(request + i) + 1;
    }
    if (n == 2 && !strcmp(args[0], "open")) {
        x11_raise(a);
        app_open(a, args[1], NULL, false, fd);
        return;
    }
    bool ok = command(a, n, args, response);
    ipc_reply(fd, ok, response);
}

static void interval(int *ms, double deadline, double time) {
    int wait = (int)fmin(2147000000, fmax(0, ceil((deadline - time) * 1000)));
    if (*ms < 0 || wait < *ms) *ms = wait;
}

static int run(Ipc ipc, const char *initial, int reply) {
    App a = {.ipc = ipc, .running = true, .update_fd = -1, .drag_page_index = -1,
        .metadata.extra.fd = -1, .print.printers.fd = -1, .print.job.fd = -1,
        .doc = {.anchor.page = -1, .end.page = -1, .active_match = -1},
        .zoom = 1, .scale_mode = SCALE_FIT};
    struct sigaction handler = {.sa_handler = on_signal};
    sigemptyset(&handler.sa_mask);
    sigaction(SIGINT, &handler, NULL);
    sigaction(SIGTERM, &handler, NULL);
    a.load_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    const char *error = a.load_fd < 0 ? "Could not initialize the file loader" :
                        !ipc_listen(&a.ipc) ? "Could not start the local socket" :
                        !x11_init(&a) ? "Could not initialize the X11 window" : NULL;
    if (error) {
        if (reply >= 0) ipc_reply(reply, false, error);
        else fprintf(stderr, "view: %s\n", error);
        x11_close(&a);
        ipc_close(&a.ipc);
        if (a.load_fd >= 0) close(a.load_fd);
        return 1;
    }
    if (initial) app_open(&a, initial, NULL, false, reply);
    a.update_at = now() + .8;
    while (a.running && !stop) {
        for (int i = 0; i < 192 && a.running && XPending(a.display); ++i) {
            XEvent event;
            XNextEvent(a.display, &event);
            x11_event(&a, &event);
        }
        if (!a.running || stop) break;
        double time = now();
        if (a.toast_until && a.toast_until <= time) { a.toast_until = 0; a.dirty = true; }
        if (a.fullscreen && a.show_cursor && a.prompt == PROMPT_NONE && a.pointer != POINTER_ZOOM &&
            a.drag == DRAG_NONE && a.cursor_deadline <= time) x11_show_cursor(&a, false);
        if (!a.fullscreen || a.prompt != PROMPT_NONE) x11_show_cursor(&a, true);
        if (a.thumb_pending && a.next_thumbnail <= time) a.dirty = true;
        if (*a.hover_label && a.hover_since > 0 && time >= a.hover_since + .55 &&
            a.hover_since + .55 >= time - .15) a.dirty = true;
        if (a.load && a.next_loading_frame <= time) a.dirty = true;
        if (!a.load && a.config.check_updates && a.update_at <= time) update_begin(&a);
        if (!a.load && a.doc.searching) {
            document_search_step(&a.doc);
            if (a.doc.active_match < 0 && a.doc.num_matches) app_find_match(&a, 1);
            a.dirty = true;
        }
        if (a.dirty) {
            app_draw(&a);
            x11_cursor(&a);
        }
        if (!a.running || stop) break;
        int timeout = a.dirty || (!a.load && a.doc.searching) || XPending(a.display) ? 0 : -1;
        time = now();
        if (a.toast_until) interval(&timeout, a.toast_until, time);
        if (a.fullscreen && a.show_cursor && a.drag == DRAG_NONE && a.prompt == PROMPT_NONE &&
            a.pointer != POINTER_ZOOM)
            interval(&timeout, a.cursor_deadline, time);
        if (a.thumb_pending) interval(&timeout, a.next_thumbnail, time);
        if (*a.hover_label && a.hover_since + .55 > time)
            interval(&timeout, a.hover_since + .55, time);
        if (a.load) interval(&timeout, a.next_loading_frame, time);
        else if (a.config.check_updates) interval(&timeout, a.update_at, time);
        struct pollfd descriptors[] = {
            {ConnectionNumber(a.display), POLLIN, 0}, {a.ipc.server, POLLIN, 0},
            {a.update_fd, POLLIN, 0}, {a.metadata.extra.fd, POLLIN, 0},
            {a.print.printers.fd, POLLIN, 0}, {a.print.job.fd, POLLIN, 0}, {a.load_fd, POLLIN, 0}
        };
        int ready = poll(descriptors, sizeof descriptors / sizeof *descriptors, timeout);
        if (ready > 0) {
            if (descriptors[0].revents & (POLLERR | POLLHUP)) break;
            if (descriptors[1].revents & POLLIN) receive(&a);
            if (descriptors[2].revents & (POLLIN | POLLERR | POLLHUP)) update_read(&a);
            if (descriptors[3].fd >= 0 && a.metadata.extra.fd == descriptors[3].fd &&
                descriptors[3].revents && job_read(&a.metadata.extra)) {
                metadata_extra(&a.metadata);
                a.dirty = true;
            }
            if (descriptors[4].fd >= 0 && a.print.printers.fd == descriptors[4].fd &&
                descriptors[4].revents && job_read(&a.print.printers)) print_discover(&a);
            if (descriptors[5].fd >= 0 && descriptors[5].revents && job_read(&a.print.job)) print_done(&a);
            if (a.running && a.load && (descriptors[6].revents & POLLIN)) app_finish_open(&a);
        } else if (ready < 0 && errno != EINTR) break;
        if (!a.update_pid && !a.metadata.extra.pid && !a.print.printers.pid && !a.print.job.pid)
            while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
    update_close(&a);
    metadata_close(&a.metadata);
    print_close(&a);
    app_close_drag(&a);
    x11_close(&a);
    ipc_close(&a.ipc);
    if (a.load) {
        app_cancel_open(&a);
        _exit(0);
    }
    close(a.load_fd);
    document_close(&a.doc);
    free(a.clipboard);
    return 0;
}

extern const char view_icon[];

static int desktop_entry(const char *binary) {
    if (*binary != '/' || strchr(binary, '\n') || strchr(binary, '\r')) return 2;
    fputs("[Desktop Entry]\nType=Application\nName=View\nComment=View images and PDFs\nExec=", stdout);
    /* Keep ordinary paths usable by launchers that split Exec on spaces. */
    bool quote = strpbrk(binary, " \t\"'\\><~|&;$*`?#()") != NULL;
    if (quote) putchar('"');
    for (const char *s = binary; *s; ++s) {
        if (strchr("\\`$\"", *s)) fputs("\\\\", stdout);
        if (*s == '%') putchar('%');
        putchar(*s);
    }
    if (quote) putchar('"');
    fputs(" open %f\nIcon=view\nTerminal=false\nCategories=Graphics;Viewer;\nStartupWMClass=View\nMimeType=", stdout);
    for (int i = 0; mime_types[i]; ++i) printf("%s;", mime_types[i]);
    putchar('\n');
    return 0;
}

int main(int argc, char **argv) {
    const char *first = argc > 1 ? argv[1] : "";
    if (argc == 2 && (!strcmp(first, "--help") || !strcmp(first, "-h"))) { help(stdout); return 0; }
    if (argc == 2 && (!strcmp(first, "--version") || !strcmp(first, "-v"))) { puts(VIEW_VERSION); return 0; }
    if (argc == 2 && !strcmp(first, "--mime-types")) {
        for (int i = 0; mime_types[i]; ++i) puts(mime_types[i]);
        return 0;
    }
    if (argc == 2 && !strcmp(first, "--icon")) { fputs(view_icon, stdout); return 0; }
    if (argc == 3 && !strcmp(first, "--desktop-entry")) return desktop_entry(argv[2]);

    bool reuse = argc == 4 && !strcmp(first, "open") && !strcmp(argv[2], "--reuse");
    bool explicit_open = !strcmp(first, "open") && (argc == 3 || reuse);
    bool inferred = argc == 2 && *first != '-' && action_for(first) == ACTIONS &&
        strcmp(first, "status") && strcmp(first, "raise") && strcmp(first, "width") &&
        strcmp(first, "clear-search");
    bool path_arg = inferred || (argc == 3 && !strcmp(first, "--")) || explicit_open;
    bool graphical = argc == 1 || (path_arg && !explicit_open);
    if (!path_arg && !graphical && !strcmp(first, "--")) { help(stderr); return 2; }
    if (*first == '-' && strcmp(first, "--") && strcmp(first, "--socket")) { help(stderr); return 2; }

    Ipc ipc;
    if (!ipc_init(&ipc)) {
        fprintf(stderr, "view: DISPLAY and a private runtime directory are required\n");
        return 1;
    }
    if (argc == 2 && !strcmp(first, "--socket")) { ipc_target(&ipc); puts(ipc.path); return 0; }

    char *path = path_arg ? absolute_path(argv[argc - 1]) : NULL;
    if (path_arg && !path) { fprintf(stderr, "view: invalid path\n"); return 2; }
    int result;
    if (reuse || !path) {
        const char *internal[] = {path ? "open" : "raise", path};
        const char *const *args = reuse || graphical ? internal : (const char *const *)(argv + 1);
        int count = reuse ? 2 : graphical ? 1 : argc - 1;
        result = ipc_send(&ipc, count, args);
        if (result >= 0) { free(path); return result; }
        if (argc == 2 && !strcmp(first, "open")) return run(ipc, NULL, -1);
        if (!graphical && !path) {
            fprintf(stderr, "view: no running viewer on %s\n", getenv("DISPLAY"));
            return 1;
        }
    }
    if (graphical) {
        result = run(ipc, path, -1);
        free(path);
        return result;
    }

    int handshake[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handshake)) {
        perror("view: could not start the viewer");
        free(path);
        return 1;
    }
    pid_t pid = fork();
    if (!pid) {
        close(handshake[0]);
        setsid();
        int null = open("/dev/null", O_RDWR);
        if (null >= 0) {
            dup2(null, STDIN_FILENO);
            dup2(null, STDOUT_FILENO);
            dup2(null, STDERR_FILENO);
            if (null > STDERR_FILENO) close(null);
        }
        _exit(run(ipc, path, handshake[1]));
    }
    close(handshake[1]);
    free(path);
    if (pid < 0) {
        close(handshake[0]);
        perror("view: could not start the viewer");
        return 1;
    }
    return ipc_result(handshake[0]);
}

#include "ipc.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static bool secure_dir(const char *path) {
    struct stat st;
    return !lstat(path, &st) && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
           !(st.st_mode & 0077);
}

bool ipc_init(Ipc *ipc) {
    *ipc = (Ipc){.server = -1};
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char fallback[64];
    if (!dir || *dir != '/' || !secure_dir(dir) || strlen(dir) > 70) {
        snprintf(fallback, sizeof fallback, "/tmp/view-%lu", (unsigned long)getuid());
        if (mkdir(fallback, 0700) && errno != EEXIST) return false;
        if (!secure_dir(fallback)) return false;
        dir = fallback;
    }
    const char *display = getenv("DISPLAY");
    if (!display || !*display) return false;
    uint64_t hash = 14695981039346656037ull;
    for (const unsigned char *s = (const unsigned char *)display; *s; ++s)
        hash = (hash ^ *s) * 1099511628211ull;
    int n = snprintf(ipc->path, sizeof ipc->path, "%s/view-%016llx.sock", dir,
                     (unsigned long long)hash);
    return n > 0 && (size_t)n < sizeof ipc->path;
}

static int ipc_socket(void) {
    return socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
}

static int connect_path(const char *path) {
    int fd = ipc_socket();
    if (fd < 0) return -1;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, path);
    if (fcntl(fd, F_SETFL, O_NONBLOCK) || connect(fd, (struct sockaddr *)&addr, sizeof addr) ||
        fcntl(fd, F_SETFL, 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int find_target(const Ipc *ipc, char target[sizeof ipc->path]) {
    char dir[sizeof ipc->path];
    strcpy(dir, ipc->path);
    char *slash = strrchr(dir, '/');
    *slash = 0;
    const char *name = slash + 1;
    size_t prefix = strlen(name) - strlen(".sock"), dir_length = strlen(dir);
    DIR *stream = opendir(dir);
    if (!stream) return -1;
    int connected = -1;
    struct timespec latest = {0};
    /* Each window updates its socket timestamp when it receives focus. */
    for (struct dirent *entry; (entry = readdir(stream)); ) {
        const char *file = entry->d_name;
        size_t length = strlen(file);
        if (strncmp(file, name, prefix) ||
            (strcmp(file, name) && (length != prefix + 14 || file[prefix] != '-' ||
                                    strcmp(file + prefix + 9, ".sock")))) continue;
        struct stat st;
        if (fstatat(dirfd(stream), file, &st, AT_SYMLINK_NOFOLLOW) || !S_ISSOCK(st.st_mode) ||
            st.st_uid != getuid()) continue;
        if (connected >= 0 && (st.st_mtim.tv_sec < latest.tv_sec ||
            (st.st_mtim.tv_sec == latest.tv_sec && st.st_mtim.tv_nsec <= latest.tv_nsec))) continue;
        char path[sizeof ipc->path];
        if (dir_length + length + 2 > sizeof path) continue;
        memcpy(path, dir, dir_length);
        path[dir_length] = '/';
        memcpy(path + dir_length + 1, file, length + 1);
        int fd = connect_path(path);
        if (fd < 0) continue;
        if (connected >= 0) close(connected);
        connected = fd;
        strcpy(target, path);
        latest = st.st_mtim;
    }
    closedir(stream);
    return connected;
}

void ipc_target(Ipc *ipc) {
    char path[sizeof ipc->path];
    int fd = find_target(ipc, path);
    if (fd >= 0) {
        close(fd);
        strcpy(ipc->path, path);
    }
}

int ipc_send(Ipc *ipc, int argc, const char *const *argv) {
    char path[sizeof ipc->path];
    int fd = find_target(ipc, path);
    if (fd < 0) return -1;
    char request[IPC_MAX];
    size_t n = 0;
    for (int i = 0; i < argc; ++i) {
        size_t length = strlen(argv[i]) + 1;
        if (length > sizeof request - n) {
            fprintf(stderr, "view: command exceeds %d bytes\n", IPC_MAX);
            close(fd);
            return 1;
        }
        memcpy(request + n, argv[i], length);
        n += length;
    }
    struct timeval timeout = {60, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    if (send(fd, request, n, MSG_NOSIGNAL) == (ssize_t)n) return ipc_result(fd);
    close(fd);
    fprintf(stderr, "view: could not send the command\n");
    return 1;
}

int ipc_result(int fd) {
    char response[IPC_MAX + 1];
    ssize_t received;
    do { received = recv(fd, response, IPC_MAX, 0); } while (received < 0 && errno == EINTR);
    close(fd);
    if (received < 1 || (response[0] != '0' && response[0] != '1')) {
        fprintf(stderr, "view: the viewer did not return a reply\n");
        return 1;
    }
    response[received] = 0;
    bool ok = response[0] == '0';
    if (received > 1) fprintf(ok ? stdout : stderr, "%s%s\n", ok ? "" : "view: ", response + 1);
    return ok ? 0 : 1;
}

bool ipc_listen(Ipc *ipc) {
    size_t base = strlen(ipc->path) - strlen(".sock");
    int n = snprintf(ipc->path + base, sizeof ipc->path - base, "-%08x.sock", (unsigned)getpid());
    if (n < 0 || (size_t)n >= sizeof ipc->path - base) return false;
    int fd = ipc_socket();
    if (fd < 0) return false;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, ipc->path);
    mode_t mask = umask(0077);
    bool ok = !bind(fd, (struct sockaddr *)&addr, sizeof addr);
    if (!ok && errno == EADDRINUSE) {
        struct stat st;
        int existing = connect_path(ipc->path);
        if (existing >= 0) close(existing);
        else if (!lstat(ipc->path, &st) && S_ISSOCK(st.st_mode) && st.st_uid == getuid() &&
                 !unlink(ipc->path))
            ok = !bind(fd, (struct sockaddr *)&addr, sizeof addr);
    }
    umask(mask);
    if (!ok || listen(fd, 16)) {
        if (ok) unlink(ipc->path);
        close(fd);
        return false;
    }
    ipc->server = fd;
    return true;
}

void ipc_activate(const Ipc *ipc) {
    if (ipc->server >= 0) utimensat(AT_FDCWD, ipc->path, NULL, AT_SYMLINK_NOFOLLOW);
}

int ipc_accept(Ipc *ipc, char buffer[IPC_MAX], size_t *length) {
    int fd = accept4(ipc->server, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return -1;
    struct ucred creds;
    socklen_t size = sizeof creds;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &creds, &size) || creds.uid != getuid()) {
        close(fd);
        return -1;
    }
    struct pollfd input = {fd, POLLIN, 0};
    if (poll(&input, 1, 50) != 1 || !(input.revents & POLLIN)) {
        close(fd);
        return -1;
    }
    ssize_t n = recv(fd, buffer, IPC_MAX, MSG_TRUNC);
    if (!n) { close(fd); return -1; }
    if (n < 0 || n > IPC_MAX || buffer[n - 1] != 0) {
        ipc_reply(fd, false, "invalid request");
        return -1;
    }
    *length = n;
    return fd;
}

void ipc_reply(int fd, bool ok, const char *message) {
    char packet[IPC_MAX];
    int length = snprintf(packet, sizeof packet, "%c%s", ok ? '0' : '1', message ? message : "");
    if (length > 0)
        (void)send(fd, packet, length < (int)sizeof packet ? length : (int)sizeof packet - 1, MSG_NOSIGNAL);
    close(fd);
}

void ipc_close(Ipc *ipc) {
    if (ipc->server >= 0) {
        close(ipc->server);
        unlink(ipc->path);
    }
}

char *absolute_path(const char *path) {
    if (!path || !*path) return NULL;
    if (*path == '/') return strdup(path);
    if (*path == '~' && path[1] == '/') {
        const char *home = getenv("HOME");
        if (home && *home) {
            char *out;
            return asprintf(&out, "%s%s", home, path + 1) >= 0 ? out : NULL;
        }
    }
    char *dir = getcwd(NULL, 0);
    if (!dir) return NULL;
    char *out;
    int length = asprintf(&out, "%s/%s", dir, path);
    free(dir);
    return length >= 0 ? out : NULL;
}

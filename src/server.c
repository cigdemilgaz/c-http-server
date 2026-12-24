#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 8080
#define REQ_MAX 8192
#define DOC_ROOT "www"
#define LOG_FILE "access.log"
#define MAX_CLIENTS 64

static FILE *log_file;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static sem_t free_slots; /* at most MAX_CLIENTS concurrent threads */

struct client {
    int fd;
    char ip[INET_ADDRSTRLEN];
};

/* send() may not transmit all bytes in a single call */
static int send_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = send(fd, buf, len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_header(int fd, const char *status, const char *type, long long len)
{
    char h[512];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\n"
                     "Content-Length: %lld\r\nConnection: close\r\n\r\n",
                     status, type, len);
    return send_all(fd, h, (size_t)n);
}

static int send_error(int fd, const char *status)
{
    size_t len = strlen(status);
    if (strncmp(status, "405 ", 4) == 0) {
        char h[512];
        int n = snprintf(h, sizeof h,
                         "HTTP/1.1 %s\r\nAllow: GET\r\n"
                         "Content-Type: text/plain; charset=utf-8\r\n"
                         "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                         status, len);
        if (send_all(fd, h, (size_t)n) == 0)
            send_all(fd, status, len);
        return atoi(status);
    }
    if (send_header(fd, status, "text/plain; charset=utf-8", (long long)len) == 0)
        send_all(fd, status, len);
    return atoi(status);
}

static const char *mime_type(const char *path)
{
    const char *ext = strrchr(path, '.');
    if (!ext)
        return "application/octet-stream";
    if (!strcmp(ext, ".html"))
        return "text/html; charset=utf-8";
    if (!strcmp(ext, ".css"))
        return "text/css; charset=utf-8";
    if (!strcmp(ext, ".js"))
        return "text/javascript; charset=utf-8";
    if (!strcmp(ext, ".png"))
        return "image/png";
    if (!strcmp(ext, ".jpg"))
        return "image/jpeg";
    return "application/octet-stream";
}

/* Read until end of headers (empty line) within a total 5s deadline (Slowloris protection) */
static int read_request(int fd, char *buf, size_t cap)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);

    size_t used = 0;
    while (used < cap - 1) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (double)(now.tv_sec - start.tv_sec) +
                         (double)(now.tv_nsec - start.tv_nsec) / 1e9;
        double remaining = 5.0 - elapsed;
        if (remaining <= 0.0)
            return -1;

        struct timeval tv;
        tv.tv_sec = (time_t)remaining;
        tv.tv_usec = (suseconds_t)((remaining - (double)tv.tv_sec) * 1e6);
        if (tv.tv_sec == 0 && tv.tv_usec == 0)
            tv.tv_usec = 1;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

        ssize_t n = recv(fd, buf + used, cap - 1 - used, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        used += (size_t)n;
        buf[used] = '\0';
        if (strstr(buf, "\r\n\r\n"))
            return 0;
    }
    return -1;
}

/* Validate HTTP/1.0 or HTTP/1.1 request headers; require a single Host for HTTP/1.1 */
static int validate_headers(const char *req, int is_http11)
{
    const char *line = strstr(req, "\r\n");
    if (!line)
        return -1;
    line += 2; /* skip request line */

    int has_host = 0;
    while (*line != '\0') {
        if (line[0] == '\r' && line[1] == '\n')
            return (!is_http11 || has_host) ? 0 : -1;

        const char *eol = strstr(line, "\r\n");
        if (!eol)
            return -1;

        const char *colon = memchr(line, ':', (size_t)(eol - line));
        if (!colon || colon == line)
            return -1;

        for (const char *p = line; p < colon; p++) {
            unsigned char ch = (unsigned char)*p;
            if (ch <= 0x20 || ch >= 0x7f)
                return -1;
        }
        if ((size_t)(colon - line) == 4 &&
            strncasecmp(line, "Host", 4) == 0) {
            if (has_host)
                return -1; /* duplicate Host header */
            const char *val = colon + 1;
            while (val < eol && (*val == ' ' || *val == '\t'))
                val++;
            if (val < eol)
                has_host = 1;
        }
        line = eol + 2;
    }
    return -1;
}

/* Sanitize client-provided text so control characters cannot corrupt the log */
static void sanitize(char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || (unsigned char)*s >= 0x7f)
            *s = '?';
}

static void log_request(const char *ip, const char *method,
                        const char *target, int status)
{
    char when[32];
    pthread_mutex_lock(&log_lock); /* keep log lines ordered by timestamp */
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(log_file, "%s %s \"%s %s\" %d\n", when, ip, method, target, status);
    fflush(log_file);
    pthread_mutex_unlock(&log_lock);
}

/* Open a relative path under DOC_ROOT component-by-component without following symlinks */
static int open_safe(const char *rel, int *err_status)
{
    int dir_fd = open(DOC_ROOT, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) {
        *err_status = 500;
        return -1;
    }

    char copy[1100];
    snprintf(copy, sizeof copy, "%s", rel);

    char *p = copy;
    while (*p == '/')
        p++;

    while (*p != '\0') {
        char *slash = strchr(p, '/');
        if (slash) {
            *slash = '\0';
            if (strcmp(p, ".") == 0 || strcmp(p, "..") == 0 || *p == '\0') {
                close(dir_fd);
                *err_status = 403;
                return -1;
            }
            int next = openat(dir_fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
            if (next < 0) {
                if (errno == ELOOP || errno == EACCES) {
                    *err_status = 403;
                } else if (errno == ENOTDIR) {
                    struct stat lst;
                    if (fstatat(dir_fd, p, &lst, AT_SYMLINK_NOFOLLOW) == 0 &&
                        S_ISLNK(lst.st_mode))
                        *err_status = 403;
                    else
                        *err_status = 404;
                } else {
                    *err_status = 404;
                }
                close(dir_fd);
                return -1;
            }
            close(dir_fd);
            dir_fd = next;
            p = slash + 1;
            while (*p == '/')
                p++;
        } else {
            if (strcmp(p, ".") == 0 || strcmp(p, "..") == 0) {
                close(dir_fd);
                *err_status = 403;
                return -1;
            }
            int file = openat(dir_fd, p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            close(dir_fd);
            if (file < 0) {
                *err_status = (errno == ELOOP || errno == EACCES) ? 403 : 404;
                return -1;
            }
            return file;
        }
    }

    close(dir_fd);
    *err_status = 404;
    return -1;
}

/* Returns the HTTP status code sent; populates method and target for logging */
static int handle_client(int fd, char method[16], char target[1024])
{
    char req[REQ_MAX], version[16], extra[4], rel[1100];

    if (read_request(fd, req, sizeof req) < 0) {
        strcpy(method, "-");
        strcpy(target, "-");
        return send_error(fd, "400 Bad Request");
    }

    const char *req_end = strstr(req, "\r\n");
    if (!req_end) {
        strcpy(method, "-");
        strcpy(target, "-");
        return send_error(fd, "400 Bad Request");
    }

    size_t rline_len = (size_t)(req_end - req);
    char rline[1100];
    if (rline_len >= sizeof rline) {
        strcpy(method, "-");
        strcpy(target, "-");
        return send_error(fd, "400 Bad Request");
    }
    memcpy(rline, req, rline_len);
    rline[rline_len] = '\0';

    if (sscanf(rline, "%15s %1023s %15s %3s", method, target, version, extra) != 3 ||
        target[0] != '/' ||
        (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0) ||
        validate_headers(req, strcmp(version, "HTTP/1.1") == 0) < 0) {
        strcpy(method, "-");
        strcpy(target, "-");
        return send_error(fd, "400 Bad Request");
    }
    target[strcspn(target, "?")] = '\0';      /* strip query string */
    if (strcmp(method, "GET") != 0) {
        return send_error(fd, "405 Method Not Allowed");
    }

    if (strstr(target, "..")) {               /* path traversal */
        return send_error(fd, "403 Forbidden");
    }

    snprintf(rel, sizeof rel, "%s%s", target + 1,
             target[strlen(target) - 1] == '/' ? "index.html" : "");

    int err_status = 404;
    int file = open_safe(rel, &err_status);
    if (file < 0) {
        if (err_status == 500)
            return send_error(fd, "500 Internal Server Error");
        if (err_status == 403)
            return send_error(fd, "403 Forbidden");
        return send_error(fd, "404 Not Found");
    }

    struct stat st;
    if (fstat(file, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(file);
        return send_error(fd, "404 Not Found");
    }

    /* Buffer small files before sending 200 OK so read errors return 500 cleanly */
    if (st.st_size <= 262144) {
        size_t size = (size_t)st.st_size;
        char *buf = size > 0 ? malloc(size) : NULL;
        if (size > 0 && !buf) {
            close(file);
            return send_error(fd, "500 Internal Server Error");
        }
        size_t total = 0;
        while (total < size) {
            ssize_t n = read(file, buf + total, size - total);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                free(buf);
                close(file);
                return send_error(fd, "500 Internal Server Error");
            }
            total += (size_t)n;
        }
        close(file);
        if (send_header(fd, "200 OK", mime_type(rel), (long long)size) == 0 && size > 0)
            send_all(fd, buf, size);
        free(buf);
        return 200;
    }

    if (send_header(fd, "200 OK", mime_type(rel), (long long)st.st_size) == 0) {
        char chunk[4096];
        ssize_t n;
        while ((n = read(file, chunk, sizeof chunk)) != 0) {
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (send_all(fd, chunk, (size_t)n) < 0)
                break;
        }
    }
    close(file);
    return 200;
}

static void *client_thread(void *arg)
{
    struct client *c = arg;
    char method[16], target[1024];

    int status = handle_client(c->fd, method, target);
    sanitize(method);
    sanitize(target);
    log_request(c->ip, method, target, status);

    close(c->fd);
    free(c);
    sem_post(&free_slots);
    return NULL;
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;
    if (argc > 1) {
        char *end;
        long p = strtol(argv[1], &end, 10);
        if (*end != '\0' || p < 1 || p > 65535) {
            fprintf(stderr, "Usage: %s [port]\n", argv[0]);
            return 1;
        }
        port = (int)p;
    }

    signal(SIGPIPE, SIG_IGN); /* prevent process termination if client disconnects early */

    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        perror("socket");
        return 1;
    }
    int yes = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* localhost only */

    if (bind(server, (struct sockaddr *)&addr, sizeof addr) < 0 ||
        listen(server, 16) < 0) {
        perror("bind/listen");
        close(server);
        return 1;
    }
    log_file = fopen(LOG_FILE, "a");
    if (!log_file) {
        perror(LOG_FILE);
        close(server);
        return 1;
    }
    sem_init(&free_slots, 0, MAX_CLIENTS);
    printf("Listening on http://127.0.0.1:%d (press Ctrl+C to stop)\n", port);
    fflush(stdout);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof peer;
        int client = accept(server, (struct sockaddr *)&peer, &peer_len);
        if (client < 0) {
            if (errno != EINTR)
                perror("accept");
            continue;
        }
        /* Prevent silent clients from blocking the server indefinitely */
        struct timeval tv = {5, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        struct client *c = malloc(sizeof *c);
        if (!c) {
            close(client);
            continue;
        }
        c->fd = client;
        inet_ntop(AF_INET, &peer.sin_addr, c->ip, sizeof c->ip);

        while (sem_wait(&free_slots) < 0 && errno == EINTR)
            ;
        pthread_t tid;
        int err = pthread_create(&tid, NULL, client_thread, c);
        if (err != 0) {
            fprintf(stderr, "pthread_create: %s\n", strerror(err));
            close(client);
            free(c);
            sem_post(&free_slots);
            continue;
        }
        pthread_detach(tid); /* no join: resources are freed when the thread exits */
    }
}

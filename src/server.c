#define _POSIX_C_SOURCE 200809L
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
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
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

/* Read until end of headers (empty line): TCP may deliver data in chunks */
static int read_request(int fd, char *buf, size_t cap)
{
    size_t used = 0;
    while (used < cap - 1) {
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

/* Returns the HTTP status code sent; populates method and target for logging */
static int handle_client(int fd, char method[16], char target[1024])
{
    char req[REQ_MAX], version[16], path[1100];

    if (read_request(fd, req, sizeof req) < 0 ||
        sscanf(req, "%15s %1023s %15s", method, target, version) != 3 ||
        target[0] != '/' || strncmp(version, "HTTP/1.", 7) != 0) {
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

    snprintf(path, sizeof path, "%s%s%s", DOC_ROOT, target,
             target[strlen(target) - 1] == '/' ? "index.html" : "");

    int file = open(path, O_RDONLY | O_NONBLOCK);
    struct stat st;
    if (file < 0 || fstat(file, &st) < 0 || !S_ISREG(st.st_mode)) {
        if (file >= 0)
            close(file);
        return send_error(fd, "404 Not Found");
    }

    if (send_header(fd, "200 OK", mime_type(path), (long long)st.st_size) == 0) {
        char chunk[4096];
        ssize_t n;
        while ((n = read(file, chunk, sizeof chunk)) != 0) {
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 || send_all(fd, chunk, (size_t)n) < 0)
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

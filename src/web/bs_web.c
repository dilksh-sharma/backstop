/*
 * bs_web - dashboard server for Backstop.
 *
 *   bs_web [-p port] [-w www_dir] [-M models_dir] [-b bind_addr]
 *          [--sim [initial_model]]
 *
 * Default source is the live guard: it reads /dev/backstop/{stats,events}
 * and writes /dev/backstop/ctl exactly like any other client (so on QNX it
 * needs no special access to backstopd). With --sim it runs the Backstop
 * loop in-process in real time instead, for development without a target.
 *
 * HTTP API
 *   GET  /api/stats     text, see include/backstop/report.h
 *   GET  /api/events    text, one event per line
 *   GET  /api/models    JSON array of model paths found in models_dir
 *   POST /api/ctl       body: one ctl command; 200 "ok" or 400 + reason
 *   GET  /<file>        static files from www_dir
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "backstop/proto.h"
#include "backstop/report.h"
#include "backstop/sim.h"
#include "backstop/signing.h"

#define BUF_CAP (64 * 1024)

static struct {
    int         port;
    const char *www;
    const char *models;
    const char *bind;
    int         sim;
    const char *sim_model;
} opt = { 8080, "www", "models", "0.0.0.0", 0, NULL };

/* ------------------------------------------------------------------ */
/* source: live sim                                                    */

static pthread_mutex_t sim_mtx = PTHREAD_MUTEX_INITIALIZER;
static bs_sim_t sim;
static bs_snapshot_t sim_view;

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Runs the loop at wall-clock pace: wakes every 2 ms and catches up. */
static void *sim_thread(void *arg)
{
    uint64_t t0 = mono_ns();
    for (;;) {
        struct timespec ts = { 0, 2000000 };
        nanosleep(&ts, NULL);
        uint64_t due = (mono_ns() - t0) / 1000000ull;
        pthread_mutex_lock(&sim_mtx);
        int n = 0;
        while (sim.k < due && n++ < 200) bs_sim_tick(&sim);
        if (sim.k < due) t0 += (due - sim.k) * 1000000ull;  /* fell behind: slip */
        pthread_mutex_unlock(&sim_mtx);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* source abstraction                                                  */

static size_t read_dev(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) return (size_t)snprintf(buf, cap, "error %s: %s\n", path, strerror(errno));
    size_t w = 0;
    ssize_t n;
    while (w < cap - 1 && (n = read(fd, buf + w, cap - 1 - w)) > 0) w += (size_t)n;
    close(fd);
    buf[w] = '\0';
    return w;
}

static size_t src_stats(char *buf, size_t cap)
{
    if (!opt.sim) return read_dev(BS_PATH_STATS, buf, cap);
    pthread_mutex_lock(&sim_mtx);
    bs_sim_snapshot(&sim, &sim_view);
    pthread_mutex_unlock(&sim_mtx);
    return bs_report_stats(&sim_view, buf, (int)cap);
}

static size_t src_events(char *buf, size_t cap)
{
    if (!opt.sim) return read_dev(BS_PATH_EVENTS, buf, cap);
    pthread_mutex_lock(&sim_mtx);
    bs_sim_snapshot(&sim, &sim_view);
    pthread_mutex_unlock(&sim_mtx);
    return bs_report_events(&sim_view, buf, (int)cap);
}

/* Returns 0 or -1 with a reason. Commands are validated here with the same
 * parser backstopd uses, so the dashboard can show why one was refused. */
static int src_ctl(const char *line, char *why, size_t whylen)
{
    bs_ctl_t c;
    int rc = bs_ctl_parse(line, &c, why, whylen);
    if (rc == 1) { snprintf(why, whylen, "empty command"); return -1; }
    if (rc != 0) {
        if (opt.sim) {                  /* log refusals like the guard does */
            pthread_mutex_lock(&sim_mtx);
            char note[48];
            snprintf(note, sizeof note, "ctl refused: %.34s", why);
            bs_guard_note(&sim.guard, sim.k, note);
            pthread_mutex_unlock(&sim_mtx);
        }
        return -1;
    }
    if (opt.sim) {
        pthread_mutex_lock(&sim_mtx);
        bs_sim_ctl(&sim, &c);
        pthread_mutex_unlock(&sim_mtx);
        return 0;
    }
    int fd = open(BS_PATH_CTL, O_WRONLY);
    if (fd == -1) { snprintf(why, whylen, "open ctl: %s", strerror(errno)); return -1; }
    char l[300];
    int n = snprintf(l, sizeof l, "%s\n", line);
    ssize_t wr = write(fd, l, (size_t)n);
    int e = errno;
    close(fd);
    if (wr != n) { snprintf(why, whylen, "guard refused: %s", strerror(e)); return -1; }
    return 0;
}

/* ------------------------------------------------------------------ */
/* HTTP                                                                */

static void send_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return; }
        c += w;
        n -= (size_t)w;
    }
}

static void respond(int fd, int code, const char *type, const void *body, size_t len)
{
    const char *msg = code == 200 ? "OK" : code == 400 ? "Bad Request"
                    : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed"
                    : "Error";
    char hdr[256];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, msg, type, len);
    send_all(fd, hdr, (size_t)n);
    send_all(fd, body, len);
}

static const char *mime(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcmp(dot, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(dot, ".js"))   return "text/javascript; charset=utf-8";
    if (!strcmp(dot, ".css"))  return "text/css; charset=utf-8";
    if (!strcmp(dot, ".svg"))  return "image/svg+xml";
    if (!strcmp(dot, ".png"))  return "image/png";
    if (!strcmp(dot, ".json")) return "application/json";
    return "application/octet-stream";
}

static void serve_static(int fd, const char *url, char *buf)
{
    char path[512];
    if (!strcmp(url, "/")) url = "/index.html";
    if (strstr(url, "..") || strchr(url, '\\')) { respond(fd, 404, "text/plain", "no", 2); return; }
    snprintf(path, sizeof path, "%s%s", opt.www, url);
    int f = open(path, O_RDONLY);
    struct stat st;
    if (f == -1 || fstat(f, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > BUF_CAP) {
        if (f != -1) close(f);
        respond(fd, 404, "text/plain", "not found", 9);
        return;
    }
    ssize_t n = read(f, buf, (size_t)st.st_size);
    close(f);
    respond(fd, 200, mime(path), buf, n > 0 ? (size_t)n : 0);
}

static size_t list_models(char *buf, size_t cap)
{
    size_t w = 0;
    w += (size_t)snprintf(buf + w, cap - w, "[");
    DIR *d = opendir(opt.models);
    if (d) {
        struct dirent *e;
        int first = 1;
        while ((e = readdir(d)) && w < cap - 200) {
            size_t L = strlen(e->d_name);
            if (L < 6 || strcmp(e->d_name + L - 5, ".bsnn")) continue;
            if (strpbrk(e->d_name, "\"\\")) continue;
            w += (size_t)snprintf(buf + w, cap - w, "%s\"%s/%s\"", first ? "" : ",",
                                  opt.models, e->d_name);
            first = 0;
        }
        closedir(d);
    }
    w += (size_t)snprintf(buf + w, cap - w, "]");
    return w;
}

/* case-insensitive strstr; needle must be lower case */
static char *find_ci(char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0) return hay;
    return NULL;
}

static void handle(int fd)
{
    static char req[8192], buf[BUF_CAP];
    size_t got = 0;
    char *body = NULL;
    size_t clen = 0;

    for (;;) {
        ssize_t n = recv(fd, req + got, sizeof req - 1 - got, 0);
        if (n <= 0) return;
        got += (size_t)n;
        req[got] = '\0';
        char *end = strstr(req, "\r\n\r\n");
        if (end) {
            body = end + 4;
            char *cl = find_ci(req, "\r\ncontent-length:");
            if (cl && cl < end) clen = strtoul(cl + 17, NULL, 10);
            if (clen > 1024) { respond(fd, 400, "text/plain", "too big", 7); return; }
            while ((size_t)(req + got - body) < clen && got < sizeof req - 1) {
                n = recv(fd, req + got, sizeof req - 1 - got, 0);
                if (n <= 0) return;
                got += (size_t)n;
            }
            req[got] = '\0';
            break;
        }
        if (got >= sizeof req - 1) { respond(fd, 400, "text/plain", "too big", 7); return; }
    }

    char method[8] = "", url[256] = "";
    if (sscanf(req, "%7s %255s", method, url) != 2) { respond(fd, 400, "text/plain", "bad", 3); return; }
    char *q = strchr(url, '?');
    if (q) *q = '\0';

    if (!strcmp(url, "/api/stats")) {
        size_t n = src_stats(buf, sizeof buf);
        respond(fd, 200, "text/plain; charset=utf-8", buf, n);
    } else if (!strcmp(url, "/api/events")) {
        size_t n = src_events(buf, sizeof buf);
        respond(fd, 200, "text/plain; charset=utf-8", buf, n);
    } else if (!strcmp(url, "/api/models")) {
        size_t n = list_models(buf, sizeof buf);
        respond(fd, 200, "application/json", buf, n);
    } else if (!strcmp(url, "/api/ctl")) {
        if (strcmp(method, "POST")) { respond(fd, 405, "text/plain", "POST", 4); return; }
        char line[256], why[96];
        size_t L = clen < sizeof line - 1 ? clen : sizeof line - 1;
        memcpy(line, body, L);
        line[L] = '\0';
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (src_ctl(line, why, sizeof why) == 0) respond(fd, 200, "text/plain", "ok", 2);
        else respond(fd, 400, "text/plain", why, strlen(why));
    } else if (!strcmp(method, "GET")) {
        serve_static(fd, url, buf);
    } else {
        respond(fd, 405, "text/plain", "no", 2);
    }
}

static void usage(void)
{
    fprintf(stderr, "usage: bs_web [-p port] [-w www] [-M models] [-b addr] [-K release.pub] [--sim [model]]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) opt.port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) opt.www = argv[++i];
        else if (!strcmp(argv[i], "-M") && i + 1 < argc) opt.models = argv[++i];
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) opt.bind = argv[++i];
        else if (!strcmp(argv[i], "-K") && i + 1 < argc) {
            static uint8_t pk[32];
            if (bs_load_public_key(argv[++i], pk) != 0) {
                fprintf(stderr, "bs_web: %s: not a 32-byte Ed25519 public key\n", argv[i]);
                return 1;
            }
            bs_set_trusted_key(pk);
        }
        else if (!strcmp(argv[i], "--sim")) {
            opt.sim = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') opt.sim_model = argv[++i];
        } else usage();
    }
    signal(SIGPIPE, SIG_IGN);

    if (opt.sim) {
        static char model[512];
        if (!opt.sim_model) {
            snprintf(model, sizeof model, "%s/v1.bsnn", opt.models);
            opt.sim_model = model;
        }
        bs_sim_cfg_t cfg;
        bs_sim_default_cfg(&cfg);
        cfg.initial_model = opt.sim_model;
        if (bs_sim_init(&sim, &cfg) != 0) {
            fprintf(stderr, "bs_web: cannot start simulation with %s\n", opt.sim_model);
            return 1;
        }
        pthread_t th;
        pthread_create(&th, NULL, sim_thread, NULL);
    }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)opt.port);
    if (inet_pton(AF_INET, opt.bind, &a.sin_addr) != 1) usage();
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 16) != 0) {
        perror("bs_web: bind/listen");
        return 1;
    }
    printf("bs_web: http://%s:%d/  source=%s\n", opt.bind, opt.port,
           opt.sim ? "host simulation" : "/dev/backstop");
    fflush(stdout);

    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c == -1) { if (errno != EINTR) perror("accept"); continue; }
        struct timeval tv = { 2, 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        handle(c);
        close(c);
    }
}

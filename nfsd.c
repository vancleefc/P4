#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <dirent.h>
#include <pthread.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include "filetable.h"
 
#define NAME_LEN    255         /* max file name length                  */
#define NUM_LEN     32          /* max chars in a numeric field          */
#define MAX_IO      (16 << 20)  /* cap on RE / WR sizes (16 MiB)         */
#define READ_CHUNK  4096        /* bytes per read() from the socket      */
#define BACKLOG     16
 
/* error codes (section 3.1) */
#define E_UNKNOWN      "00"
#define E_MALFORMED    "01"
#define E_FILE         "10"
#define E_NOTFOUND     "11"
#define E_NOTOPEN      "12"
#define E_OPEN_READ    "13"
#define E_OPEN_WRITE   "14"
 
static int dir_fd;              /* the served directory, for openat()    */
static const char *dir_path;
 
 
typedef struct open_file {
    long cfd;                   /* descriptor number chosen by client    */
    char mode;                  /* 'R' or 'W'                            */
    int  fd;                    /* real OS file descriptor               */
    char name[NAME_LEN + 1];
    struct open_file *next;
} open_file;
 
typedef struct {
    int sock;
    char  *buf;                 /* bytes received but not yet consumed   */
    size_t len, cap;
    open_file *files;           /* this client's open files              */
} client;
 
typedef struct {
    char type[3];               /* "LI", "OP", "CL", "RE", "WR"          */
    char mode;                  /* OP: 'R' or 'W'                        */
    long fd;                    /* OP, CL, RE, WR                        */
    long count;                 /* RE: bytes wanted; WR: data length     */
    char name[NAME_LEN + 1];    /* OP                                    */
    const char *data;           /* WR: points into client->buf           */
} message;
 
static int send_all(int sock, const void *data, size_t len)
{
    const char *p = data;
    while (len > 0) {
        ssize_t n = send(sock, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}
 
static void send_ok(client *c)
{
    send_all(c->sock, "OK|", 3);
}
 
static void send_err(client *c, const char *code)
{
    char msg[8];
    int n = snprintf(msg, sizeof msg, "ER|%s|", code);
    send_all(c->sock, msg, n);
}
 
static void send_tx(client *c, const char *body, size_t len)
{
    char hdr[32];
    int n = snprintf(hdr, sizeof hdr, "TX|%zu|", len);
    send_all(c->sock, hdr, n);
    if (len) send_all(c->sock, body, len);
    send_all(c->sock, "|", 1);
}
 
/*
 * Find the next '|'-terminated field starting at *pos.
 * Returns 1 if found (sets *start, *flen, advances *pos past the '|'),
 *         0 if more bytes are needed,
 *        -1 if the field is longer than maxlen (malformed).
 */
static int next_field(const char *buf, size_t len, size_t *pos, size_t maxlen,
                      const char **start, size_t *flen)
{
    size_t i = *pos;
    while (i < len && buf[i] != '|') {
        if (i - *pos >= maxlen) return -1;
        i++;
    }
    if (i >= len) return (i - *pos > maxlen) ? -1 : 0;
    *start = buf + *pos;
    *flen = i - *pos;
    *pos = i + 1;
    return 1;
}
 
/* Parse a non-empty decimal field (leading zeros allowed). -1 on error. */
static long parse_num(const char *s, size_t n)
{
    if (n == 0) return -1;
    long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        if (v > 100000000000L) return -1;     /* absurdly large */
        v = v * 10 + (s[i] - '0');
    }
    return v;
}
 
/* helper macro: fetch one field or return 0/-1 from parse_message */
#define FIELD(maxlen)                                                     \
    do {                                                                  \
        int r_ = next_field(c->buf, c->len, &pos, (maxlen), &f, &flen);   \
        if (r_ <= 0) return r_;                                           \
    } while (0)
 
/*
 * Try to parse one complete message from the front of c->buf.
 * Returns 1 and sets *used to the message length if complete,
 *         0 if more bytes are needed,
 *        -1 if the bytes received cannot be a valid message.
 */
static int parse_message(client *c, message *m, size_t *used)
{
    size_t pos = 0, flen;
    const char *f;
 
    memset(m, 0, sizeof *m);
 
    FIELD(2);
    if (flen != 2) return -1;
    memcpy(m->type, f, 2);
 
    if (strcmp(m->type, "LI") == 0) {
        /* no fields */
    } else if (strcmp(m->type, "OP") == 0) {
        FIELD(1);
        if (flen != 1 || (f[0] != 'R' && f[0] != 'W')) return -1;
        m->mode = f[0];
 
        FIELD(NUM_LEN);
        if ((m->fd = parse_num(f, flen)) < 0) return -1;
 
        FIELD(NAME_LEN);
        if (flen == 0 || memchr(f, '/', flen)) return -1;
        memcpy(m->name, f, flen);
        m->name[flen] = '\0';
        if (!strcmp(m->name, ".") || !strcmp(m->name, "..")) return -1;
    } else if (strcmp(m->type, "CL") == 0) {
        FIELD(NUM_LEN);
        if ((m->fd = parse_num(f, flen)) < 0) return -1;
    } else if (strcmp(m->type, "RE") == 0) {
        FIELD(NUM_LEN);
        if ((m->fd = parse_num(f, flen)) < 0) return -1;
        FIELD(NUM_LEN);
        if ((m->count = parse_num(f, flen)) < 0) return -1;
    } else if (strcmp(m->type, "WR") == 0) {
        FIELD(NUM_LEN);
        if ((m->fd = parse_num(f, flen)) < 0) return -1;
        FIELD(NUM_LEN);
        if ((m->count = parse_num(f, flen)) < 0 || m->count > MAX_IO)
            return -1;
        /* data is exactly `count` bytes (may contain '|'), then a '|' */
        if (c->len < pos + (size_t)m->count + 1) return 0;
        if (c->buf[pos + m->count] != '|') return -1;
        m->data = c->buf + pos;
        pos += m->count + 1;
    } else {
        return -1;   /* unknown type, or a server-only type like OK/TX/ER */
    }
 
    *used = pos;
    return 1;
}
 
static open_file *find_open(client *c, long cfd)
{
    for (open_file *o = c->files; o; o = o->next)
        if (o->cfd == cfd) return o;
    return NULL;
}
 
static void add_open(client *c, long cfd, char mode, int fd, const char *name)
{
    open_file *o = malloc(sizeof *o);
    o->cfd = cfd;
    o->mode = mode;
    o->fd = fd;
    strcpy(o->name, name);
    o->next = c->files;
    c->files = o;
}
 
/* Unlink the entry for `cfd` from c->files and free it.
 * Does NOT close o->fd or call ft_release; the caller does that. */
static void remove_open(client *c, long cfd)
{
    for (open_file **pp = &c->files; *pp; pp = &(*pp)->next) {
        if ((*pp)->cfd == cfd) {
            open_file *o = *pp;
            *pp = o->next;
            free(o);
            return;
        }
    }
}
 
/* LI: list every regular file in the directory with its status. */
static void handle_list(client *c)
{
    DIR *d = opendir(dir_path);
    if (!d) { send_err(c, E_FILE); return; }
 
    size_t len = 0, cap = 256;
    char *out = malloc(cap);
    struct dirent *de;
 
    while ((de = readdir(d)) != NULL) {
        struct stat st;
        if (fstatat(dir_fd, de->d_name, &st, 0) < 0 || !S_ISREG(st.st_mode))
            continue;
        size_t need = strlen(de->d_name) + 3;     /* "s " + name + "\n" */
        while (len + need > cap) out = realloc(out, cap *= 2);
        len += sprintf(out + len, "%c %s\n", ft_status(de->d_name), de->d_name);
    }
    closedir(d);
 
    send_tx(c, out, len);
    free(out);
}
 
/* OP: open a file for reading or writing. */
static void handle_open(client *c, message *m)
{
    if (find_open(c, m->fd)) {           /* descriptor already in use */
        send_err(c, E_MALFORMED);
        return;
    }
 
    int rc = ft_acquire(m->name, m->mode);
    if (rc == 13) { send_err(c, E_OPEN_READ);  return; }
    if (rc == 14) { send_err(c, E_OPEN_WRITE); return; }
 
    int fd;
    if (m->mode == 'R')
        fd = openat(dir_fd, m->name, O_RDONLY);
    else
        fd = openat(dir_fd, m->name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
 
    if (fd >= 0) {                        /* refuse directories etc. */
        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            fd = -1;
            errno = EISDIR;
        }
    }
 
    if (fd < 0) {
        int err = errno;
        ft_release(m->name, m->mode);
        send_err(c, err == ENOENT ? E_NOTFOUND : E_FILE);
        return;
    }
 
    add_open(c, m->fd, m->mode, fd, m->name);
    send_ok(c);
}
 
/* CL: close a file this client has open. */
static void handle_close(client *c, message *m)
{
    open_file *o = find_open(c, m->fd);
    if (!o) { send_err(c, E_NOTOPEN); return; }
 
    close(o->fd);
    ft_release(o->name, o->mode);
    remove_open(c, m->fd);
    send_ok(c);
}
 
/* RE: read up to `count` bytes from the current file position. */
static void handle_read(client *c, message *m)
{
    open_file *o = find_open(c, m->fd);
    if (!o || o->mode != 'R') { send_err(c, E_NOTOPEN); return; }
 
    size_t n = m->count < MAX_IO ? (size_t)m->count : MAX_IO;
    char *buf = malloc(n ? n : 1);
    if (!buf) { send_err(c, E_UNKNOWN); return; }
 
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(o->fd, buf + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            send_err(c, E_FILE);
            return;
        }
        if (r == 0) break;                /* end of file */
        got += r;
    }
 
    send_tx(c, buf, got);                 /* at EOF: "TX|0||" */
    free(buf);
}
 
/* WR: write the message data at the current file position. */
static void handle_write(client *c, message *m)
{
    open_file *o = find_open(c, m->fd);
    if (!o || o->mode != 'W') { send_err(c, E_NOTOPEN); return; }
 
    const char *p = m->data;
    size_t left = m->count;
    while (left > 0) {
        ssize_t w = write(o->fd, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            send_err(c, E_FILE);
            return;
        }
        p += w;
        left -= w;
    }
    send_ok(c);
}
 
/* Called when the client disconnects: close and release every file it
 * still has open, so an abandoned file is not locked forever. */
static void client_cleanup(client *c)
{
    open_file *o = c->files;
    while (o) {
        open_file *next = o->next;
        close(o->fd);
        ft_release(o->name, o->mode);
        free(o);
        o = next;
    }
    c->files = NULL;
}
 
static void dispatch(client *c, message *m)
{
    switch (m->type[0]) {
    case 'L': handle_list(c);     break;
    case 'O': handle_open(c, m);  break;
    case 'C': handle_close(c, m); break;
    case 'R': handle_read(c, m);  break;
    case 'W': handle_write(c, m); break;
    }
}
 
static void *client_thread(void *arg)
{
    client *c = arg;
    c->cap = READ_CHUNK * 2;
    c->buf = malloc(c->cap);
    c->len = 0;
    c->files = NULL;
 
    for (;;) {
        /* handle every complete message already buffered before read()ing
         * again, so pipelined messages never wait on the socket */
        message m;
        size_t used;
        int r;
        while ((r = parse_message(c, &m, &used)) == 1) {
            dispatch(c, &m);
            memmove(c->buf, c->buf + used, c->len - used);
            c->len -= used;
        }
        if (r < 0) {
            /* framing is lost; we cannot find the next message boundary */
            send_err(c, E_MALFORMED);
            break;
        }
 
        if (c->cap - c->len < READ_CHUNK)
            c->buf = realloc(c->buf, c->cap *= 2);
 
        ssize_t n = read(c->sock, c->buf + c->len, c->cap - c->len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;                 /* EOF or error: client gone */
        c->len += n;
    }
 
    client_cleanup(c);
    close(c->sock);
    free(c->buf);
    free(c);
    return NULL;
}
 
static int open_listener(const char *port)
{
    struct addrinfo hints = {0}, *res, *ai;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
 
    int err = getaddrinfo(NULL, port, &hints, &res);
    if (err) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(err));
        return -1;
    }
 
    int sock = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) continue;
        int yes = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        if (bind(sock, ai->ai_addr, ai->ai_addrlen) == 0 &&
            listen(sock, BACKLOG) == 0)
            break;
        close(sock);
        sock = -1;
    }
    freeaddrinfo(res);
    return sock;
}
 
int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <port> <directory>\n", argv[0]);
        return EXIT_FAILURE;
    }
 
    dir_path = argv[2];
    dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) {
        perror(dir_path);
        return EXIT_FAILURE;
    }
 
    signal(SIGPIPE, SIG_IGN);    /* a vanished client must not kill us */
 
    int lsock = open_listener(argv[1]);
    if (lsock < 0) {
        fprintf(stderr, "could not listen on port %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    printf("nfsd: serving %s on port %s\n", dir_path, argv[1]);
 
    for (;;) {
        int s = accept(lsock, NULL, NULL);
        if (s < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }
 
        client *c = malloc(sizeof *c);
        c->sock = s;
 
        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, c) != 0) {
            perror("pthread_create");
            close(s);
            free(c);
            continue;
        }
        pthread_detach(tid);
    }
}
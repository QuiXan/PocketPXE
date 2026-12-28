/*
 * minihttpd - tiny static-file HTTP/1.1 server for iPXE.
 *
 * Features (and nothing more):
 *   - GET and HEAD
 *   - HTTP/1.1 keep-alive, HTTP/1.0 compatible
 *   - single byte-range requests -> 206 Partial Content / 416
 *   - sendfile() zero-copy streaming for large ISO/images
 *   - fork-per-connection, no threads, no dynamic memory
 *   - no TLS, CGI, auth, directory listing, config files
 *
 * The top-level scripts/build.sh compiles this file together with the
 * launcher and dnsmasq.  A standalone static musl build looks like:
 *   musl-gcc -static -Os -s -ffunction-sections -fdata-sections \
 *     -Wl,--gc-sections -Wl,-z,max-page-size=4096 \
 *     -Wl,-z,common-page-size=4096 -o minihttpd minihttpd.c
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <string.h>
#include <strings.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#define REQ_BUF 8192
#define PATH_BUF 4096
#define IO_TIMEOUT 60

static int root_fd = -1;
static int quiet = 0;

struct conn {
    int fd;
    char peer[INET_ADDRSTRLEN + 8];
};

/* ---------- tiny output helpers (no stdio) ---------- */

static void wstr(const char *s)
{
    size_t n = strlen(s);
    while (n > 0) {
        ssize_t r = write(2, s, n);
        if (r <= 0)
            break;
        s += (size_t)r;
        n -= (size_t)r;
    }
}

static int log_is_tty(void)
{
    static int tty = -1;

    if (tty < 0)
        tty = isatty(2) ? 1 : 0;
    return tty;
}

static void log_tag(void)
{
    if (log_is_tty())
        wstr("\033[1;35m[http]\033[0m ");
    else
        wstr("[http] ");
}

static void wnum(unsigned long long v)
{
    char t[24];
    int i = 0;

    if (v == 0)
        t[i++] = '0';
    while (v > 0) {
        t[i++] = (char)('0' + v % 10);
        v /= 10;
    }
    {
        char o[24];
        int j = 0;
        while (i > 0)
            o[j++] = t[--i];
        while (j > 0) {
            ssize_t r = write(2, o, (size_t)j);
            if (r <= 0)
                break;
            memmove(o, o + r, (size_t)(j - r));
            j -= (int)r;
        }
    }
}

struct out {
    char *buf;
    size_t len;
    size_t cap;
};

static void out_s(struct out *o, const char *s)
{
    size_t n = strlen(s);
    if (o->cap - o->len <= n)
        return;
    memcpy(o->buf + o->len, s, n);
    o->len += n;
    o->buf[o->len] = '\0';
}

static void out_u(struct out *o, unsigned long long v)
{
    char t[24];
    int i = 0;

    if (v == 0)
        t[i++] = '0';
    while (v > 0) {
        t[i++] = (char)('0' + v % 10);
        v /= 10;
    }
    if (o->cap - o->len <= (size_t)i)
        return;
    while (i > 0)
        o->buf[o->len++] = t[--i];
    o->buf[o->len] = '\0';
}

static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 414: return "URI Too Long";
    case 416: return "Range Not Satisfiable";
    case 431: return "Request Header Fields Too Large";
    default:  return "Error";
    }
}

static void log_line(const struct conn *c, const char *method,
                     const char *path, int code)
{
    if (quiet)
        return;
    log_tag();
    wstr(c->peer);
    wstr(" ");
    wstr(method);
    wstr(" ");
    wstr(path);
    wstr(" -> ");
    wnum((unsigned long long)code);
    wstr("\n");
}

/*
 * extra is a list of complete "Name: value\r\n" lines (may be NULL).
 */
static int send_headers(struct conn *c, int code, unsigned long long length,
                        const char *extra, int keepalive)
{
    char hdr[768];
    struct out o;

    o.buf = hdr;
    o.len = 0;
    o.cap = sizeof(hdr);
    out_s(&o, "HTTP/1.1 ");
    out_u(&o, (unsigned long long)code);
    out_s(&o, " ");
    out_s(&o, status_text(code));
    out_s(&o, "\r\nContent-Type: application/octet-stream\r\n"
              "Content-Length: ");
    out_u(&o, length);
    out_s(&o, "\r\nAccept-Ranges: bytes\r\n");
    if (extra)
        out_s(&o, extra);
    out_s(&o, keepalive ? "Connection: keep-alive\r\n\r\n"
                        : "Connection: close\r\n\r\n");
    return write_all(c->fd, hdr, o.len);
}

static int send_file_range(int cfd, int fd, off_t off, unsigned long long len)
{
    while (len > 0) {
        size_t chunk = len > (1ULL << 30) ? (size_t)(1ULL << 30)
                                          : (size_t)len;
        ssize_t n = sendfile(cfd, fd, &off, chunk);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        len -= (unsigned long long)n;
    }
    return 0;
}

static int parse_ull(const char *s, unsigned long long *out)
{
    unsigned long long v = 0;
    const char *p = s;

    if (*p == '\0')
        return -1;
    for (; *p; p++) {
        unsigned d;
        if (*p < '0' || *p > '9')
            return -1;
        d = (unsigned)(*p - '0');
        if (v > (~0ULL - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    *out = v;
    return 0;
}

/*
 * Parse a Range header value. Returns:
 *   0  ignored (malformed or multi-range; serve whole file)
 *   1  valid satisfiable range in *start..*end (inclusive)
 *  -1  unsatisfiable (416)
 */
static int parse_range(const char *v, unsigned long long total,
                       unsigned long long *start, unsigned long long *end)
{
    const char *dash;
    char left[32], right[32];
    size_t llen, rlen;
    unsigned long long a, b;

    while (*v == ' ' || *v == '\t')
        v++;
    if (strncasecmp(v, "bytes=", 6) != 0)
        return 0;
    v += 6;
    if (strchr(v, ','))
        return 0;
    dash = strchr(v, '-');
    if (!dash)
        return 0;

    llen = (size_t)(dash - v);
    rlen = strlen(dash + 1);
    while (llen > 0 && (v[llen - 1] == ' ' || v[llen - 1] == '\t'))
        llen--;
    while (rlen > 0 && (dash[1 + rlen - 1] == ' ' ||
                        dash[1 + rlen - 1] == '\t'))
        rlen--;
    if (llen >= sizeof(left) || rlen >= sizeof(right))
        return 0;
    memcpy(left, v, llen);
    left[llen] = '\0';
    memcpy(right, dash + 1, rlen);
    right[rlen] = '\0';

    if (llen == 0) {
        /* Suffix range: last N bytes. */
        if (rlen == 0 || parse_ull(right, &b) < 0)
            return 0;
        if (b == 0 || total == 0)
            return -1;
        if (b > total)
            b = total;
        *start = total - b;
        *end = total - 1;
        return 1;
    }

    if (parse_ull(left, &a) < 0)
        return 0;
    if (rlen == 0) {
        if (total == 0 || a >= total)
            return -1;
        *start = a;
        *end = total - 1;
        return 1;
    }

    if (parse_ull(right, &b) < 0)
        return 0;
    if (a > b)
        return -1;
    if (total == 0 || a >= total)
        return -1;
    if (b >= total)
        b = total - 1;
    *start = a;
    *end = b;
    return 1;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

/*
 * Decode an origin-form request target into a normalized relative path.
 * Returns 1 on success, 0 on bad request, -1 if path too long.
 */
static int decode_path(const char *target, char *out, size_t outsz)
{
    char tmp[PATH_BUF];
    size_t ti = 0;
    const char *p;
    char *seg, *slash;
    size_t oi = 0;

    if (target[0] != '/')
        return 0;

    for (p = target; *p && *p != '?' && *p != '#'; p++) {
        unsigned char ch;
        if (*p == '%') {
            int h1 = hexval((unsigned char)p[1]);
            int h2 = (h1 >= 0) ? hexval((unsigned char)p[2]) : -1;
            if (h1 < 0 || h2 < 0)
                return 0;
            ch = (unsigned char)((h1 << 4) | h2);
            p += 2;
        } else {
            ch = (unsigned char)*p;
        }
        if (ch == 0 || ch == '\\')
            return 0;
        if (ti + 1 >= sizeof(tmp))
            return -1;
        tmp[ti++] = (char)ch;
    }
    tmp[ti] = '\0';

    seg = tmp;
    while (*seg) {
        while (*seg == '/')
            seg++;
        if (!*seg)
            break;
        slash = strchr(seg, '/');
        if (slash)
            *slash = '\0';
        if (strcmp(seg, ".") == 0 || strcmp(seg, "..") == 0)
            return 0;
        {
            size_t sl = strlen(seg);
            if (oi + sl + 2 >= outsz)
                return -1;
            if (oi > 0)
                out[oi++] = '/';
            memcpy(out + oi, seg, sl);
            oi += sl;
        }
        if (!slash)
            break;
        seg = slash + 1;
    }
    out[oi] = '\0';
    return 1;
}

static int header_has_token(const char *value, const char *token)
{
    size_t tl = strlen(token);
    const char *p = value;

    while (*p) {
        const char *end;
        size_t len;
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        end = p;
        while (*end && *end != ',')
            end++;
        len = (size_t)(end - p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t'))
            len--;
        if (len == tl && strncasecmp(p, token, tl) == 0)
            return 1;
        p = end;
    }
    return 0;
}

/*
 * Handle one request whose header block is buf[0..hdr_len) including the
 * terminating blank line. Returns 0 to keep the connection, -1 to close.
 */
static int handle_request(struct conn *c, char *buf, size_t hdr_len)
{
    char *line_end, *method, *target, *version, *p;
    const char *range_val = NULL;
    char decoded[PATH_BUF];
    char extra[160];
    int is_head = 0, dec, fd = -1, code = 200, rng = 0, ka = 1;
    unsigned long long total = 0, start = 0, end = 0;
    struct stat st;

    line_end = memchr(buf, '\r', hdr_len);
    if (!line_end || line_end + 1 >= buf + hdr_len || line_end[1] != '\n')
        return -1;
    *line_end = '\0';
    method = buf;
    target = strchr(method, ' ');
    if (!target)
        return -1;
    *target++ = '\0';
    version = strchr(target, ' ');
    if (!version)
        return -1;
    *version++ = '\0';
    if (target[0] == '\0' || strncmp(version, "HTTP/", 5) != 0)
        return -1;
    if (strcmp(version, "HTTP/1.1") == 0)
        ka = 1;
    else if (strcmp(version, "HTTP/1.0") == 0)
        ka = 0;
    else
        return -1;

    p = line_end + 2;
    while (p < buf + hdr_len) {
        char *e = memchr(p, '\r', (size_t)(buf + hdr_len - p));
        if (!e || e + 1 >= buf + hdr_len || e[1] != '\n')
            return -1;
        *e = '\0';
        if (p == e)
            break;
        if (strncasecmp(p, "Range:", 6) == 0) {
            range_val = p + 6;
            while (*range_val == ' ' || *range_val == '\t')
                range_val++;
        } else if (strncasecmp(p, "Connection:", 11) == 0) {
            const char *v = p + 11;
            if (header_has_token(v, "close"))
                ka = 0;
            else if (header_has_token(v, "keep-alive"))
                ka = 1;
        }
        p = e + 2;
    }

    if (strcmp(method, "GET") == 0) {
        is_head = 0;
    } else if (strcmp(method, "HEAD") == 0) {
        is_head = 1;
    } else {
        log_line(c, method, target, 405);
        send_headers(c, 405, 0, "Allow: GET, HEAD\r\n", 0);
        return -1;
    }

    dec = decode_path(target, decoded, sizeof(decoded));
    if (dec <= 0) {
        int err = (dec < 0) ? 414 : 400;
        log_line(c, method, target, err);
        send_headers(c, err, 0, NULL, 0);
        return -1;
    }
    if (decoded[0] == '\0') {
        log_line(c, method, target, 404);
        if (send_headers(c, 404, 0, NULL, ka) < 0)
            return -1;
        return ka ? 0 : -1;
    }

    fd = openat(root_fd, decoded, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        log_line(c, method, target, 404);
        if (send_headers(c, 404, 0, NULL, ka) < 0)
            return -1;
        return ka ? 0 : -1;
    }
    total = (unsigned long long)st.st_size;

    if (range_val)
        rng = parse_range(range_val, total, &start, &end);

    if (rng < 0) {
        struct out e;
        e.buf = extra;
        e.len = 0;
        e.cap = sizeof(extra);
        out_s(&e, "Content-Range: bytes */");
        out_u(&e, total);
        out_s(&e, "\r\n");
        log_line(c, method, target, 416);
        if (send_headers(c, 416, 0, extra, ka) < 0) {
            close(fd);
            return -1;
        }
        close(fd);
        return ka ? 0 : -1;
    }

    if (rng > 0) {
        struct out e;
        code = 206;
        e.buf = extra;
        e.len = 0;
        e.cap = sizeof(extra);
        out_s(&e, "Content-Range: bytes ");
        out_u(&e, start);
        out_s(&e, "-");
        out_u(&e, end);
        out_s(&e, "/");
        out_u(&e, total);
        out_s(&e, "\r\n");
        extra[e.len] = '\0';
    } else {
        start = 0;
        end = total ? total - 1 : 0;
        extra[0] = '\0';
    }

    log_line(c, method, target, code);
    {
        unsigned long long length = total ? end - start + 1 : 0;
        if (send_headers(c, code, length,
                         extra[0] ? extra : NULL, ka) < 0) {
            close(fd);
            return -1;
        }
    }
    if (!is_head && total > 0) {
        if (send_file_range(c->fd, fd, (off_t)start, end - start + 1) < 0) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return ka ? 0 : -1;
}

static void serve(struct conn *c)
{
    char buf[REQ_BUF];
    size_t len = 0;

    for (;;) {
        char *end;
        size_t hdr_len;

        while (!(end = memmem(buf, len, "\r\n\r\n", 4))) {
            ssize_t n;
            if (len == sizeof(buf)) {
                send_headers(c, 431, 0, NULL, 0);
                return;
            }
            n = recv(c->fd, buf + len, sizeof(buf) - len, 0);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return;
            }
            if (n == 0)
                return;
            len += (size_t)n;
        }

        hdr_len = (size_t)(end - buf) + 4;
        if (handle_request(c, buf, hdr_len) < 0)
            return;
        {
            size_t left = len - hdr_len;
            if (left > 0)
                memmove(buf, buf + hdr_len, left);
            len = left;
        }
    }
}

static void usage(const char *prog)
{
    wstr("usage: ");
    wstr(prog);
    wstr(" [-p port] [-r rootdir] [-b bindaddr] [-q]\n"
         "  -p port      listen port (default 80)\n"
         "  -r rootdir   directory to serve (default .)\n"
         "  -b bindaddr  IPv4 address to bind (default 0.0.0.0)\n"
         "  -q           quiet (no per-request log)\n");
}

int main(int argc, char **argv)
{
    int port = 80;
    const char *root = ".";
    const char *bindaddr = "0.0.0.0";
    struct sockaddr_in sa;
    int lfd, i;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-p") == 0 && i + 1 < argc) {
            unsigned long long p;
            if (parse_ull(argv[++i], &p) < 0 || p < 1 || p > 65535) {
                log_tag();
                wstr("invalid port\n");
                return 1;
            }
            port = (int)p;
        } else if (strcmp(a, "-r") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(a, "-b") == 0 && i + 1 < argc) {
            bindaddr = argv[++i];
        } else if (strcmp(a, "-q") == 0) {
            quiet = 1;
        } else if (strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    root_fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) {
        log_tag();
        wstr("cannot open root directory\n");
        return 1;
    }

    lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        log_tag();
        wstr("socket failed\n");
        return 1;
    }
    {
        int one = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, bindaddr, &sa.sin_addr) != 1) {
        log_tag();
        wstr("bad bind address\n");
        return 1;
    }
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        log_tag();
        wstr("bind failed (port in use or no permission)\n");
        return 1;
    }
    if (listen(lfd, 128) < 0) {
        log_tag();
        wstr("listen failed\n");
        return 1;
    }
    if (!quiet) {
        log_tag();
        wstr("serving ");
        wstr(root);
        wstr(" on http://");
        wstr(bindaddr);
        wstr(":");
        wnum((unsigned long long)port);
        wstr("/\n");
    }

    for (;;) {
        struct sockaddr_in ca;
        socklen_t calen = sizeof(ca);
        int cfd = accept(lfd, (struct sockaddr *)&ca, &calen);
        struct timeval tv;
        pid_t pid;

        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            continue;
        }
        tv.tv_sec = IO_TIMEOUT;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        pid = fork();
        if (pid == 0) {
            struct conn c;
            close(lfd);
            c.fd = cfd;
            inet_ntop(AF_INET, &ca.sin_addr, c.peer, sizeof(c.peer));
            {
                size_t l = strlen(c.peer);
                char portbuf[8];
                unsigned short pn = ntohs(ca.sin_port);
                int k = 0, j;
                if (pn == 0)
                    portbuf[k++] = '0';
                while (pn > 0) {
                    portbuf[k++] = (char)('0' + pn % 10);
                    pn /= 10;
                }
                if (l + 1 + (size_t)k + 1 <= sizeof(c.peer)) {
                    c.peer[l++] = ':';
                    for (j = k - 1; j >= 0; j--)
                        c.peer[l++] = portbuf[j];
                    c.peer[l] = '\0';
                }
            }
            serve(&c);
            _exit(0);
        }
        /* Parent (and fork failure): drop the client socket. */
        close(cfd);
        (void)pid;
    }
}

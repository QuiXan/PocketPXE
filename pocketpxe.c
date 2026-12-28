/*
 * PocketPXE - one static binary for a PXE/iPXE boot server.
 *
 * It embeds the unmodified dnsmasq DHCP/TFTP/PXE engine and the minihttpd
 * HTTP server, then adds a small launcher which:
 *   - reads pocketpxe.conf and command-line options,
 *   - selects a network interface, IPv4 address, netmask and gateway,
 *   - creates boot-file/ and boot-file/os/,
 *   - downloads the standard iPXE boot files when they are missing,
 *   - writes the built-in autoexec.ipxe when it is missing,
 *   - runs the HTTP server in a child process and dnsmasq in this process.
 *
 * Boot file naming:
 *   ipxe-i386-pcbios.kpxe - legacy BIOS x86/i386 (i386-pcbios)
 *   ipxe-i386.efi         - 32-bit x86 UEFI (i386-efi)
 *   ipxe-x86_64.efi       - x86-64 UEFI (x86_64-efi)
 *
 * dnsmasq is linked into this binary as dnsmasq_main(); minihttpd's main()
 * is compiled as minihttpd_main().  The two upstream projects keep their
 * own licenses (dnsmasq is GPLv2/GPLv3).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#  include <sys/system_properties.h>
#endif

#include "default_autoexec.h"

#ifndef PATH_MAX
#  define PATH_MAX 4096
#endif
#ifndef IFNAMSIZ
#  define IFNAMSIZ 16
#endif
#ifndef IPXE_DNSMASQ_VERSION
#  define IPXE_DNSMASQ_VERSION "2.93"
#endif

#define POCKETPXE_VERSION "3.0.0"
#ifdef POCKETPXE_MUSL
#  define POCKETPXE_LIBC "musl"
#else
#  define POCKETPXE_LIBC "unknown"
#endif
#define MAX_DNSMASQ_ARGS 128
#define MAX_CLI_OPTS 64
#define MAX_IFACES 64
#define DOWNLOAD_MAX_SIZE (64ULL * 1024ULL * 1024ULL)
#define HTTP_HEADER_MAX 32768

extern int dnsmasq_main(int argc, char **argv);
extern int minihttpd_main(int argc, char **argv);

struct config {
    char interface[IFNAMSIZ];      /* empty: auto */
    char server_ip[INET_ADDRSTRLEN]; /* empty: auto */
    char gateway[INET_ADDRSTRLEN];   /* empty: auto */
    char dns[INET_ADDRSTRLEN];       /* empty: auto */
    char http_bind[INET_ADDRSTRLEN]; /* empty: server IP */
    char boot_dir[PATH_MAX];
    char tftp_root[PATH_MAX];        /* empty: boot-dir */
    char http_root[PATH_MAX];        /* empty: boot-dir */
    char lease_file[PATH_MAX];
    char pid_file[PATH_MAX];
    char log_file[PATH_MAX];
    char dhcp_mode[16];
    char dhcp_range[128];
    char lease_time[32];
    char base_url[256];
    char ipxe_boot_url[512];
    char dns_service[8];             /* auto/yes/no */
    char dns_upstream[256];          /* auto or comma-separated IPv4 */
    char nat_interface[IFNAMSIZ];    /* empty: system egress */
    int http_port;
    int dhcp;
    int tftp;
    int http;
    int download;
    int quiet;
    int daemon;
    int ip_forward;
    int nat;
};

struct iface_info {
    char name[IFNAMSIZ];
    uint32_t addr;   /* host byte order */
    uint32_t mask;   /* host byte order */
    uint32_t bcast;  /* host byte order */
    int flags;
};

struct route_info {
    int found;
    char iface[IFNAMSIZ];
    uint32_t gw;     /* network byte order, as stored by the kernel */
    unsigned long metric;
};

struct resolved {
    struct iface_info ifc;
    uint32_t server_ip;
    uint32_t netmask;
    uint32_t network;
    uint32_t broadcast;
    uint32_t gateway;
    uint32_t upstream_gateway;
    uint32_t system_gateway;
    uint32_t dns;
    uint32_t http_bind;
    char iface_name[IFNAMSIZ];
    char server_str[INET_ADDRSTRLEN];
    char mask_str[INET_ADDRSTRLEN];
    char network_str[INET_ADDRSTRLEN];
    char broadcast_str[INET_ADDRSTRLEN];
    char gateway_str[INET_ADDRSTRLEN];
    char upstream_gateway_str[INET_ADDRSTRLEN];
    char system_gateway_str[INET_ADDRSTRLEN];
    char dns_str[INET_ADDRSTRLEN];
    char http_bind_str[INET_ADDRSTRLEN];
    char boot_dir[PATH_MAX];
    char tftp_root[PATH_MAX];
    char http_root[PATH_MAX];
    char os_dir[PATH_MAX];
    char autoexec_path[PATH_MAX];
    char lease_file[PATH_MAX];
    char pid_file[PATH_MAX];
    char log_file[PATH_MAX];
    char start_str[INET_ADDRSTRLEN];
    char end_str[INET_ADDRSTRLEN];
    char range_arg[256];
    char http_url[300];
    char system_egress[IFNAMSIZ];
    char nat_egress[IFNAMSIZ];
    int dns_service_active;
    int dns_service_warn;
    char dns_service_detail[256];
    uint32_t dns_upstream[8];
    int dns_upstream_count;
    char dns_upstream_str[256];
};

struct cli_opt {
    const char *key;
    const char *val;
};

struct dnsmasq_args {
    char *v[MAX_DNSMASQ_ARGS];
    int n;
};

static struct config cfg;
static struct resolved res;
static struct cli_opt cli_opts[MAX_CLI_OPTS];
static int n_cli_opts;
static int quiet_mode;
static int mode_prepare;
static int mode_check;
static int gen_config_mode;
static const char *gen_config_path;
static pid_t http_child_pid = -1;
static char route_note[256];
static char gateway_note[256];
static volatile sig_atomic_t sigint_helper_flag;

static void format_ipv4(uint32_t hostorder, char *buf, size_t cap);
static int parse_ipv4_host(const char *s, uint32_t *out);
static int connect_timeout(int fd, const struct sockaddr *sa, socklen_t salen,
                           int timeout_ms);
static void set_socket_timeouts(int fd);
static void stop_http_child(void);
static const char *yes_no(int value);

/* ------------------------------------------------------------------ */
/* logging                                                             */
/* ------------------------------------------------------------------ */

enum log_module {
    LOG_CORE = 0,
    LOG_BOOT,
    LOG_DHCP,
    LOG_TFTP,
    LOG_HTTP,
    LOG_DNS,
    LOG_NAT
};

static const char *const log_module_names[] = {
    "core", "boot", "dhcp", "tftp", "http", "dns", "nat"
};

static const char *const log_module_colors[] = {
    "\033[1;36m",   /* core: cyan */
    "\033[1;34m",   /* boot: blue */
    "\033[1;32m",   /* dhcp: green */
    "\033[1;33m",   /* tftp: yellow */
    "\033[1;35m",   /* http: magenta */
    "\033[1;96m",   /* dns: bright cyan */
    "\033[1;94m"    /* nat: bright blue */
};

static int log_color_mode = -1;

static int log_colors_enabled(void)
{
    if (log_color_mode < 0)
        log_color_mode = isatty(STDERR_FILENO) ? 1 : 0;
    return log_color_mode;
}

static void log_disable_colors(void)
{
    log_color_mode = 0;
}

static void vmessage_module(int module, int level, const char *fmt, va_list ap)
{
    char buf[1024];
    int color;

    if (module < LOG_CORE || module > LOG_NAT)
        module = LOG_CORE;
    color = log_colors_enabled();
    vsnprintf(buf, sizeof(buf), fmt, ap);

    if (color)
        fprintf(stderr, "%s[%s]\033[0m ",
                log_module_colors[module], log_module_names[module]);
    else
        fprintf(stderr, "[%s] ", log_module_names[module]);

    if (level == 1) {
        if (color)
            fprintf(stderr, "\033[1;33mwarning:\033[0m ");
        else
            fprintf(stderr, "warning: ");
    } else if (level == 2) {
        if (color)
            fprintf(stderr, "\033[1;31merror:\033[0m ");
        else
            fprintf(stderr, "error: ");
    }
    fprintf(stderr, "%s\n", buf);
}

static void mnotice(int module, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vmessage_module(module, 0, fmt, ap);
    va_end(ap);
}

static void mwarn(int module, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vmessage_module(module, 1, fmt, ap);
    va_end(ap);
}

static void merror(int module, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vmessage_module(module, 2, fmt, ap);
    va_end(ap);
}

static void notice(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vmessage_module(LOG_CORE, 0, fmt, ap);
    va_end(ap);
}

static void minfo(int module, const char *fmt, ...)
{
    va_list ap;

    if (quiet_mode)
        return;
    va_start(ap, fmt);
    vmessage_module(module, 0, fmt, ap);
    va_end(ap);
}

static void info(const char *fmt, ...)
{
    va_list ap;

    if (quiet_mode)
        return;
    va_start(ap, fmt);
    vmessage_module(LOG_CORE, 0, fmt, ap);
    va_end(ap);
}

static void warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vmessage_module(LOG_CORE, 1, fmt, ap);
    va_end(ap);
}

static void error_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vmessage_module(LOG_CORE, 2, fmt, ap);
    va_end(ap);
}

static void kv_error(const char *where, int line, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (line > 0)
        error_msg("%s:%d: %s", where, line, buf);
    else
        error_msg("%s: %s", where, buf);
}

/*
 * dnsmasq writes its own prefixes ("dnsmasq-dhcp[pid]:", "dnsmasq-tftp[pid]:")
 * to stderr.  A tiny relay process rewrites those lines into the same
 * [dhcp]/[tftp]/[core] tags used by the launcher, with ANSI colors when
 * stderr is a terminal.
 */
static int dnsmasq_log_module(const char *line, const char **message)
{
    const char *p;
    int module;

    if (strncmp(line, "dnsmasq-dhcp[", 13) == 0)
        module = LOG_DHCP;
    else if (strncmp(line, "dnsmasq-tftp[", 13) == 0)
        module = LOG_TFTP;
    else if (strncmp(line, "dnsmasq", 7) == 0)
        module = LOG_CORE;
    else
        return -1;

    p = strstr(line, "]: ");
    if (p)
        *message = p + 3;
    else if ((p = strstr(line, ": ")) != NULL)
        *message = p + 2;
    else
        return -1;
    return module;
}

static void dnsmasq_log_filter_loop(int fd)
{
    FILE *in;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    int color = isatty(STDERR_FILENO);

    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    in = fdopen(fd, "r");
    if (!in)
        return;
    while ((n = getline(&line, &cap, in)) >= 0) {
        const char *message = NULL;
        int module;

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        module = dnsmasq_log_module(line, &message);
        if (module == LOG_CORE && message &&
            (strncmp(message, "using nameserver", 16) == 0 ||
             strncmp(message, "using only locally-known", 24) == 0))
            module = LOG_DNS;
        if (module >= 0 && message) {
            if (color)
                fprintf(stderr, "%s[%s]\033[0m %s\n",
                        log_module_colors[module],
                        log_module_names[module], message);
            else
                fprintf(stderr, "[%s] %s\n",
                        log_module_names[module], message);
        } else {
            fputs(line, stderr);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    free(line);
    fclose(in);
}

static int start_dnsmasq_log_filter(void)
{
    int p[2];
    pid_t pid;

    if (pipe(p) < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        close(p[1]);
        dnsmasq_log_filter_loop(p[0]);
        _exit(0);
    }
    close(p[0]);
    if (dup2(p[1], STDERR_FILENO) < 0) {
        if (p[1] != STDERR_FILENO)
            close(p[1]);
        return -1;
    }
    if (p[1] != STDERR_FILENO)
        close(p[1]);
    return 0;
}

static void reset_signal_state(void)
{
    struct sigaction sa;
    sigset_t empty;
    int sig;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    for (sig = 1; sig < NSIG; sig++) {
        if (sig == SIGKILL || sig == SIGSTOP)
            continue;
        sigaction(sig, &sa, NULL);
    }
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                     e[-1] == '\r' || e[-1] == '\n'))
        e--;
    *e = '\0';
    return s;
}

static int copy_string(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);

    if (n >= cap)
        return -1;
    memcpy(dst, src, n + 1);
    return 0;
}

/* ------------------------------------------------------------------ */
/* configuration                                                       */
/* ------------------------------------------------------------------ */

static void config_defaults(void)
{
    memset(&cfg, 0, sizeof(cfg));
    cfg.http_port = 80;
    cfg.dhcp = 1;
    cfg.tftp = 1;
    cfg.http = 1;
    cfg.download = 1;
    cfg.ip_forward = 1;
    cfg.nat = 1;
    copy_string(cfg.boot_dir, sizeof(cfg.boot_dir), "boot-file");
    copy_string(cfg.dhcp_mode, sizeof(cfg.dhcp_mode), "proxy");
    copy_string(cfg.dhcp_range, sizeof(cfg.dhcp_range), "auto");
    copy_string(cfg.lease_time, sizeof(cfg.lease_time), "12h");
    copy_string(cfg.base_url, sizeof(cfg.base_url), "http://boot.ipxe.org");
    copy_string(cfg.lease_file, sizeof(cfg.lease_file), "pocketpxe.leases");
    copy_string(cfg.pid_file, sizeof(cfg.pid_file), "pocketpxe.pid");
    copy_string(cfg.log_file, sizeof(cfg.log_file), "pocketpxe.log");
    copy_string(cfg.dns_service, sizeof(cfg.dns_service), "auto");
    copy_string(cfg.dns_upstream, sizeof(cfg.dns_upstream), "auto");
}

static int parse_ulong_value(const char *s, unsigned long lo,
                             unsigned long hi, unsigned long *out)
{
    char *end;
    unsigned long v;

    if (!s || !*s)
        return -1;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno != 0 || end == s)
        return -1;
    while (*end == ' ' || *end == '\t')
        end++;
    if (*end != '\0' || v < lo || v > hi)
        return -1;
    *out = v;
    return 0;
}

static int parse_bool_value(const char *s, int *out)
{
    if (strcasecmp(s, "1") == 0 || strcasecmp(s, "yes") == 0 ||
        strcasecmp(s, "true") == 0 || strcasecmp(s, "on") == 0) {
        *out = 1;
        return 0;
    }
    if (strcasecmp(s, "0") == 0 || strcasecmp(s, "no") == 0 ||
        strcasecmp(s, "false") == 0 || strcasecmp(s, "off") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int valid_ipv4(const char *s)
{
    struct in_addr a;

    return inet_pton(AF_INET, s, &a) == 1;
}

static int apply_kv(const char *where, int line, const char *key_ref,
                    const char *val_ref)
{
    const char *key = key_ref;
    const char *val = val_ref;
    unsigned long n;
    int b;
    char buf[PATH_MAX];

    /* Strip matching quotes from values in the config file. */
    if (line > 0) {
        size_t vl = strlen(val);
        if (vl >= 2 && ((val[0] == '"' && val[vl - 1] == '"') ||
                        (val[0] == '\'' && val[vl - 1] == '\''))) {
            if (copy_string(buf, sizeof(buf), val + 1) < 0) {
                kv_error(where, line, "value for %s is too long", key);
                return -1;
            }
            buf[vl - 2] = '\0';
            val = buf;
        }
    }

    if (strcasecmp(key, "interface") == 0) {
        if (*val == '\0' || strcasecmp(val, "auto") == 0) {
            cfg.interface[0] = '\0';
        } else if (copy_string(cfg.interface, sizeof(cfg.interface), val) < 0) {
            kv_error(where, line, "interface name is too long");
            return -1;
        }
    } else if (strcasecmp(key, "server-ip") == 0 ||
               strcasecmp(key, "gateway") == 0 ||
               strcasecmp(key, "dns") == 0 ||
               strcasecmp(key, "http-bind") == 0) {
        char *dst;
        size_t cap;

        if (strcasecmp(key, "server-ip") == 0) {
            dst = cfg.server_ip;
            cap = sizeof(cfg.server_ip);
        } else if (strcasecmp(key, "gateway") == 0) {
            dst = cfg.gateway;
            cap = sizeof(cfg.gateway);
        } else if (strcasecmp(key, "dns") == 0) {
            dst = cfg.dns;
            cap = sizeof(cfg.dns);
        } else {
            dst = cfg.http_bind;
            cap = sizeof(cfg.http_bind);
        }
        if (*val == '\0' || strcasecmp(val, "auto") == 0) {
            dst[0] = '\0';
        } else if (!valid_ipv4(val) ||
                   copy_string(dst, cap, val) < 0) {
            kv_error(where, line, "%s must be an IPv4 address or auto", key);
            return -1;
        }
    } else if (strcasecmp(key, "http-port") == 0) {
        if (parse_ulong_value(val, 1, 65535, &n) < 0) {
            kv_error(where, line, "http-port must be 1..65535");
            return -1;
        }
        cfg.http_port = (int)n;
    } else if (strcasecmp(key, "boot-dir") == 0) {
        if (*val == '\0')
            copy_string(cfg.boot_dir, sizeof(cfg.boot_dir), "boot-file");
        else if (copy_string(cfg.boot_dir, sizeof(cfg.boot_dir), val) < 0) {
            kv_error(where, line, "invalid boot-dir");
            return -1;
        }
    } else if (strcasecmp(key, "tftp-root") == 0 ||
               strcasecmp(key, "http-root") == 0) {
        char *dst = (strcasecmp(key, "tftp-root") == 0)
                        ? cfg.tftp_root : cfg.http_root;
        size_t cap = (strcasecmp(key, "tftp-root") == 0)
                         ? sizeof(cfg.tftp_root) : sizeof(cfg.http_root);

        if (*val == '\0') {
            dst[0] = '\0';
        } else if (copy_string(dst, cap, val) < 0) {
            kv_error(where, line, "invalid %s", key);
            return -1;
        }
    } else if (strcasecmp(key, "lease-file") == 0) {
        if (*val == '\0' ||
            copy_string(cfg.lease_file, sizeof(cfg.lease_file), val) < 0) {
            kv_error(where, line, "invalid lease-file");
            return -1;
        }
    } else if (strcasecmp(key, "pid-file") == 0) {
        if (*val == '\0' ||
            copy_string(cfg.pid_file, sizeof(cfg.pid_file), val) < 0) {
            kv_error(where, line, "invalid pid-file");
            return -1;
        }
    } else if (strcasecmp(key, "log-file") == 0) {
        if (*val == '\0' ||
            copy_string(cfg.log_file, sizeof(cfg.log_file), val) < 0) {
            kv_error(where, line, "invalid log-file");
            return -1;
        }
    } else if (strcasecmp(key, "dhcp-mode") == 0) {
        if (strcasecmp(val, "proxy") != 0 &&
            strcasecmp(val, "server") != 0) {
            kv_error(where, line, "dhcp-mode must be proxy or server");
            return -1;
        }
        copy_string(cfg.dhcp_mode, sizeof(cfg.dhcp_mode), val);
        {
            size_t i;
            for (i = 0; cfg.dhcp_mode[i]; i++)
                cfg.dhcp_mode[i] = (char)tolower((unsigned char)cfg.dhcp_mode[i]);
        }
    } else if (strcasecmp(key, "dhcp-range") == 0) {
        if (*val == '\0' ||
            copy_string(cfg.dhcp_range, sizeof(cfg.dhcp_range), val) < 0) {
            kv_error(where, line, "invalid dhcp-range");
            return -1;
        }
    } else if (strcasecmp(key, "lease-time") == 0) {
        if (*val == '\0' ||
            copy_string(cfg.lease_time, sizeof(cfg.lease_time), val) < 0) {
            kv_error(where, line, "invalid lease-time");
            return -1;
        }
    } else if (strcasecmp(key, "dhcp") == 0 ||
               strcasecmp(key, "tftp") == 0 ||
               strcasecmp(key, "http") == 0) {
        int *dst = (strcasecmp(key, "dhcp") == 0) ? &cfg.dhcp :
                   (strcasecmp(key, "tftp") == 0) ? &cfg.tftp : &cfg.http;

        if (parse_bool_value(val, &b) < 0) {
            kv_error(where, line, "%s must be yes or no", key);
            return -1;
        }
        *dst = b;
    } else if (strcasecmp(key, "download") == 0) {
        if (parse_bool_value(val, &b) < 0) {
            kv_error(where, line, "download must be yes or no");
            return -1;
        }
        cfg.download = b;
    } else if (strcasecmp(key, "daemon") == 0) {
        if (parse_bool_value(val, &b) < 0) {
            kv_error(where, line, "daemon must be yes or no");
            return -1;
        }
        cfg.daemon = b;
    } else if (strcasecmp(key, "quiet") == 0) {
        if (parse_bool_value(val, &b) < 0) {
            kv_error(where, line, "quiet must be yes or no");
            return -1;
        }
        cfg.quiet = b;
    } else if (strcasecmp(key, "ip-forward") == 0 ||
               strcasecmp(key, "nat") == 0) {
        int *dst = (strcasecmp(key, "ip-forward") == 0)
                       ? &cfg.ip_forward : &cfg.nat;

        if (parse_bool_value(val, &b) < 0) {
            kv_error(where, line, "%s must be yes or no", key);
            return -1;
        }
        *dst = b;
    } else if (strcasecmp(key, "dns-service") == 0) {
        if (strcasecmp(val, "auto") != 0 &&
            strcasecmp(val, "yes") != 0 &&
            strcasecmp(val, "no") != 0) {
            kv_error(where, line, "dns-service must be auto, yes or no");
            return -1;
        }
        copy_string(cfg.dns_service, sizeof(cfg.dns_service), val);
        {
            size_t i;
            for (i = 0; cfg.dns_service[i]; i++)
                cfg.dns_service[i] =
                    (char)tolower((unsigned char)cfg.dns_service[i]);
        }
    } else if (strcasecmp(key, "dns-upstream") == 0) {
        if (*val == '\0' || strcasecmp(val, "auto") == 0)
            copy_string(cfg.dns_upstream, sizeof(cfg.dns_upstream), "auto");
        else if (copy_string(cfg.dns_upstream, sizeof(cfg.dns_upstream),
                             val) < 0) {
            kv_error(where, line, "dns-upstream is too long");
            return -1;
        }
    } else if (strcasecmp(key, "nat-interface") == 0) {
        if (*val == '\0' || strcasecmp(val, "auto") == 0)
            cfg.nat_interface[0] = '\0';
        else if (copy_string(cfg.nat_interface, sizeof(cfg.nat_interface),
                             val) < 0) {
            kv_error(where, line, "nat-interface name is too long");
            return -1;
        }
    } else if (strcasecmp(key, "ipxe-base-url") == 0) {
        if (*val == '\0' ||
            copy_string(cfg.base_url, sizeof(cfg.base_url), val) < 0) {
            kv_error(where, line, "invalid ipxe-base-url");
            return -1;
        }
    } else if (strcasecmp(key, "ipxe-boot-url") == 0) {
        if (*val == '\0') {
            cfg.ipxe_boot_url[0] = '\0';
        } else if (copy_string(cfg.ipxe_boot_url,
                               sizeof(cfg.ipxe_boot_url), val) < 0) {
            kv_error(where, line, "invalid ipxe-boot-url");
            return -1;
        }
    } else {
        kv_error(where, line, "unknown configuration key '%s'", key);
        return -1;
    }
    return 0;
}

static int add_cli_opt(const char *key, const char *val)
{
    if (n_cli_opts >= MAX_CLI_OPTS) {
        error_msg("too many command-line options");
        return -1;
    }
    cli_opts[n_cli_opts].key = key;
    cli_opts[n_cli_opts].val = val;
    n_cli_opts++;
    return 0;
}

static int load_config_file(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[2048];
    int lineno = 0;

    if (!f) {
        error_msg("cannot open config file %s: %s", path, strerror(errno));
        return -1;
    }

    while (fgets(line, sizeof(line), f)) {
        char *s, *eq, *key, *val, *hash;

        lineno++;
        hash = strchr(line, '#');
        if (hash)
            *hash = '\0';
        s = trim(line);
        if (*s == '\0')
            continue;
        eq = strchr(s, '=');
        if (!eq) {
            kv_error(path, lineno, "expected key=value");
            fclose(f);
            return -1;
        }
        *eq = '\0';
        key = trim(s);
        val = trim(eq + 1);
        if (*key == '\0') {
            kv_error(path, lineno, "empty key");
            fclose(f);
            return -1;
        }
        if (apply_kv(path, lineno, key, val) < 0) {
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    return 0;
}

static void print_version(void)
{
    printf("PocketPXE %s (dnsmasq %s + minihttpd, libc %s)\n",
           POCKETPXE_VERSION, IPXE_DNSMASQ_VERSION, POCKETPXE_LIBC);
}

static void print_usage(FILE *out, const char *prog)
{
    fprintf(out,
        "Usage: %s [options]\n"
        "  -i, --interface IFACE    network interface (default: auto)\n"
        "  -s, --server-ip IP       server IPv4 address (default: auto)\n"
        "  -m, --dhcp-mode MODE     proxy (default) or server\n"
        "  -r, --dhcp-range RANGE   auto or START,END (server mode)\n"
        "  -l, --lease-time TIME    DHCP lease time (default: 12h)\n"
        "  -g, --gateway IP         DHCP gateway (default: auto)\n"
        "  -n, --dns IP             DHCP DNS server (default: auto)\n"
        "  -b, --boot-dir DIR       boot directory (default: boot-file)\n"
        "      --tftp-root DIR      TFTP root (empty: boot-dir)\n"
        "      --http-root DIR      HTTP root (empty: boot-dir)\n"
        "  -p, --http-port PORT     HTTP port (default: 80)\n"
        "  -B, --http-bind ADDR     HTTP bind address (default: server IP)\n"
        "  -c, --config FILE        config file (default: ./pocketpxe.conf)\n"
        "      --dhcp / --no-dhcp   enable / disable DHCP (default: enabled)\n"
        "      --tftp / --no-tftp   enable / disable TFTP (default: enabled)\n"
        "      --http / --no-http   enable / disable HTTP (default: enabled)\n"
        "      --no-download        do not fetch missing iPXE boot files\n"
        "      --ipxe-base-url URL  iPXE download base\n"
        "                           (default: http://boot.ipxe.org)\n"
        "      --ipxe-boot-url URL  URL for the iPXE-stage script\n"
        "                           (default: TFTP autoexec.ipxe; e.g.\n"
        "                            http://<server>:<port>/autoexec.ipxe)\n"
        "      --dns-service MODE   auto (default), yes or no\n"
        "      --no-dns-service     disable the built-in DNS service\n"
        "      --dns-upstream LIST  upstream DNS, auto or IP[,IP...]\n"
        "      --ip-forward / --no-ip-forward\n"
        "                           enable IPv4 forwarding if needed (default: on)\n"
        "      --nat / --no-nat     configure/restore NAT forwarding (default: on)\n"
        "      --nat-interface IFACE\n"
        "                           NAT egress interface (default: system egress)\n"
        "      --lease-file FILE    DHCP lease file\n"
        "      --pid-file FILE      dnsmasq PID file\n"
        "      --log-file FILE      log file used with --daemon\n"
        "  -D, --daemon             run in background\n"
        "  -q, --quiet              suppress HTTP request logs\n"
        "      --prepare            prepare files, print config, exit\n"
        "      --check              prepare files and validate dnsmasq config\n"
        "      --gen-config [FILE]  detect NIC/IP and write config\n"
        "                           (default: pocketpxe.conf, '-' = stdout)\n"
        "  -h, --help               show this help\n"
        "  -v, --version            show version\n",
        prog);
}

/*
 * Parse all command-line arguments into a list of key/value overrides,
 * remembering --config separately.  Help and version are handled here,
 * before any config file is read.
 */
static int parse_cli(int argc, char **argv, const char **config_path)
{
    int i;

    *config_path = NULL;

    for (i = 1; i < argc; i++) {
        char *arg = argv[i];
        const char *key = NULL;
        const char *val = NULL;
        char namebuf[64];

        if (arg[0] != '-' || arg[1] == '\0') {
            error_msg("unexpected argument: %s", arg);
            return -1;
        }

        if (arg[1] == '-') {
            char *name = arg + 2;
            char *eq = strchr(name, '=');
            size_t len = eq ? (size_t)(eq - name) : strlen(name);

            if (len >= sizeof(namebuf)) {
                error_msg("unknown option: %s", arg);
                return -1;
            }
            memcpy(namebuf, name, len);
            namebuf[len] = '\0';
            if (eq)
                val = eq + 1;

#define LONG_TAKES_VALUE() \
            do { \
                if (!val) { \
                    if (i + 1 >= argc) { \
                        error_msg("option --%s needs a value", namebuf); \
                        return -1; \
                    } \
                    val = argv[++i]; \
                } \
            } while (0)

            if (strcmp(namebuf, "help") == 0) {
                print_usage(stdout, argv[0]);
                exit(0);
            } else if (strcmp(namebuf, "version") == 0) {
                print_version();
                exit(0);
            } else if (strcmp(namebuf, "config") == 0) {
                LONG_TAKES_VALUE();
                *config_path = val;
            } else if (strcmp(namebuf, "interface") == 0) {
                LONG_TAKES_VALUE();
                key = "interface";
            } else if (strcmp(namebuf, "server-ip") == 0) {
                LONG_TAKES_VALUE();
                key = "server-ip";
            } else if (strcmp(namebuf, "boot-dir") == 0) {
                LONG_TAKES_VALUE();
                key = "boot-dir";
            } else if (strcmp(namebuf, "tftp-root") == 0) {
                LONG_TAKES_VALUE();
                key = "tftp-root";
            } else if (strcmp(namebuf, "http-root") == 0) {
                LONG_TAKES_VALUE();
                key = "http-root";
            } else if (strcmp(namebuf, "http-port") == 0) {
                LONG_TAKES_VALUE();
                key = "http-port";
            } else if (strcmp(namebuf, "http-bind") == 0) {
                LONG_TAKES_VALUE();
                key = "http-bind";
            } else if (strcmp(namebuf, "dhcp-mode") == 0) {
                LONG_TAKES_VALUE();
                key = "dhcp-mode";
            } else if (strcmp(namebuf, "dhcp-range") == 0) {
                LONG_TAKES_VALUE();
                key = "dhcp-range";
            } else if (strcmp(namebuf, "lease-time") == 0) {
                LONG_TAKES_VALUE();
                key = "lease-time";
            } else if (strcmp(namebuf, "gateway") == 0) {
                LONG_TAKES_VALUE();
                key = "gateway";
            } else if (strcmp(namebuf, "dns") == 0) {
                LONG_TAKES_VALUE();
                key = "dns";
            } else if (strcmp(namebuf, "dns-service") == 0) {
                LONG_TAKES_VALUE();
                key = "dns-service";
            } else if (strcmp(namebuf, "no-dns-service") == 0) {
                if (val) {
                    error_msg("--%s takes no value", namebuf);
                    return -1;
                }
                key = "dns-service";
                val = "no";
            } else if (strcmp(namebuf, "dns-upstream") == 0) {
                LONG_TAKES_VALUE();
                key = "dns-upstream";
            } else if (strcmp(namebuf, "ip-forward") == 0 ||
                       strcmp(namebuf, "no-ip-forward") == 0 ||
                       strcmp(namebuf, "nat") == 0 ||
                       strcmp(namebuf, "no-nat") == 0) {
                int is_nat = (strcmp(namebuf, "nat") == 0 ||
                              strcmp(namebuf, "no-nat") == 0);

                if (val) {
                    error_msg("--%s takes no value", namebuf);
                    return -1;
                }
                key = is_nat ? "nat" : "ip-forward";
                val = (strncmp(namebuf, "no-", 3) == 0) ? "0" : "1";
            } else if (strcmp(namebuf, "nat-interface") == 0) {
                LONG_TAKES_VALUE();
                key = "nat-interface";
            } else if (strcmp(namebuf, "ipxe-base-url") == 0) {
                LONG_TAKES_VALUE();
                key = "ipxe-base-url";
            } else if (strcmp(namebuf, "ipxe-boot-url") == 0) {
                LONG_TAKES_VALUE();
                key = "ipxe-boot-url";
            } else if (strcmp(namebuf, "lease-file") == 0) {
                LONG_TAKES_VALUE();
                key = "lease-file";
            } else if (strcmp(namebuf, "pid-file") == 0) {
                LONG_TAKES_VALUE();
                key = "pid-file";
            } else if (strcmp(namebuf, "log-file") == 0) {
                LONG_TAKES_VALUE();
                key = "log-file";
            } else if (strcmp(namebuf, "gen-config") == 0) {
                if (!val && i + 1 < argc &&
                    (argv[i + 1][0] != '-' ||
                     strcmp(argv[i + 1], "-") == 0))
                    val = argv[++i];
                gen_config_mode = 1;
                gen_config_path = (val && *val) ? val : "pocketpxe.conf";
            } else if (strcmp(namebuf, "dhcp") == 0 ||
                       strcmp(namebuf, "no-dhcp") == 0 ||
                       strcmp(namebuf, "tftp") == 0 ||
                       strcmp(namebuf, "no-tftp") == 0 ||
                       strcmp(namebuf, "http") == 0 ||
                       strcmp(namebuf, "no-http") == 0) {
                if (val) {
                    error_msg("--%s takes no value", namebuf);
                    return -1;
                }
                if (strncmp(namebuf, "no-", 3) == 0) {
                    if (strcmp(namebuf, "no-dhcp") == 0)
                        key = "dhcp";
                    else if (strcmp(namebuf, "no-tftp") == 0)
                        key = "tftp";
                    else
                        key = "http";
                    val = "0";
                } else {
                    if (strcmp(namebuf, "dhcp") == 0)
                        key = "dhcp";
                    else if (strcmp(namebuf, "tftp") == 0)
                        key = "tftp";
                    else
                        key = "http";
                    val = "1";
                }
            } else if (strcmp(namebuf, "no-download") == 0) {
                if (val) {
                    error_msg("--no-download takes no value");
                    return -1;
                }
                if (add_cli_opt("download", "0") < 0)
                    return -1;
            } else if (strcmp(namebuf, "daemon") == 0 ||
                       strcmp(namebuf, "quiet") == 0 ||
                       strcmp(namebuf, "prepare") == 0 ||
                       strcmp(namebuf, "check") == 0) {
                int is_prepare = strcmp(namebuf, "prepare") == 0;
                int is_check = strcmp(namebuf, "check") == 0;

                if (val) {
                    error_msg("--%s takes no value", namebuf);
                    return -1;
                }
                if (is_prepare)
                    mode_prepare = 1;
                else if (is_check)
                    mode_check = 1;
                else {
                    key = (strcmp(namebuf, "daemon") == 0) ? "daemon" : "quiet";
                    val = "1";
                }
            } else {
                error_msg("unknown option: --%s", namebuf);
                return -1;
            }
            if (key && add_cli_opt(key, val) < 0)
                return -1;
#undef LONG_TAKES_VALUE
        } else {
            char c = arg[1];
            char *attached = arg[2] ? arg + 2 : NULL;

            if (c == 'h' || c == 'v' || c == 'D' || c == 'q') {
                if (attached) {
                    error_msg("option -%c takes no value", c);
                    return -1;
                }
                if (c == 'h') {
                    print_usage(stdout, argv[0]);
                    exit(0);
                } else if (c == 'v') {
                    print_version();
                    exit(0);
                }
                if (add_cli_opt(c == 'D' ? "daemon" : "quiet", "1") < 0)
                    return -1;
                continue;
            }

            switch (c) {
            case 'c': key = NULL; break;
            case 'i': key = "interface"; break;
            case 's': key = "server-ip"; break;
            case 'b': key = "boot-dir"; break;
            case 'p': key = "http-port"; break;
            case 'B': key = "http-bind"; break;
            case 'm': key = "dhcp-mode"; break;
            case 'r': key = "dhcp-range"; break;
            case 'l': key = "lease-time"; break;
            case 'g': key = "gateway"; break;
            case 'n': key = "dns"; break;
            default:
                error_msg("unknown option: -%c", c);
                return -1;
            }

            if (attached)
                val = attached;
            else {
                if (i + 1 >= argc) {
                    error_msg("option -%c needs a value", c);
                    return -1;
                }
                val = argv[++i];
            }

            if (c == 'c')
                *config_path = val;
            else if (add_cli_opt(key, val) < 0)
                return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* network interface and IPv4 resolution                               */
/* ------------------------------------------------------------------ */

static void find_default_route(struct route_info *r)
{
    FILE *f;
    char line[512];

    memset(r, 0, sizeof(*r));
    r->metric = ~0UL;

    f = fopen("/proc/net/route", "r");
    if (!f)
        return;
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char name[IFNAMSIZ];
        unsigned long dest, gw, flags, refcnt, use, metric, mask;
        int n;

        n = sscanf(line, "%15s %lx %lx %lx %lu %lu %lu %lx",
                   name, &dest, &gw, &flags, &refcnt, &use, &metric, &mask);
        if (n != 8)
            continue;
        if (dest == 0 && mask == 0 && (flags & 1UL) && metric < r->metric) {
            r->found = 1;
            copy_string(r->iface, sizeof(r->iface), name);
            r->gw = (uint32_t)gw;
            r->metric = metric;
        }
    }
    fclose(f);
}

/*
 * Find the interface the system would use for internet traffic.  Android
 * keeps per-network routing tables outside /proc/net/route, so fall back to
 * "ip route get" when the main table has no default route.
 */
static int parse_route_get_line(const char *line, struct route_info *r)
{
    const char *dev = strstr(line, " dev ");
    const char *via = strstr(line, " via ");

    if (!dev)
        return -1;
    dev += 5;
    {
        size_t n = strcspn(dev, " \t\r\n");

        if (n == 0 || n >= sizeof(r->iface))
            return -1;
        memcpy(r->iface, dev, n);
        r->iface[n] = '\0';
    }
    if (via) {
        char ipbuf[INET_ADDRSTRLEN];
        size_t n;
        uint32_t host;

        via += 5;
        n = strcspn(via, " \t\r\n");
        if (n == 0 || n >= sizeof(ipbuf))
            return -1;
        memcpy(ipbuf, via, n);
        ipbuf[n] = '\0';
        if (parse_ipv4_host(ipbuf, &host) < 0)
            return -1;
        r->gw = htonl(host);
    }
    r->found = 1;
    r->metric = 0;
    return 0;
}

static int find_system_route(struct route_info *r)
{
    FILE *fp;
    char line[512];
    const char *ipcmd;
    char cmd[128];

    memset(r, 0, sizeof(*r));
    r->metric = ~0UL;
    find_default_route(r);
    if (r->found)
        return 0;

    ipcmd = access("/system/bin/ip", X_OK) == 0 ? "/system/bin/ip" : "ip";
    snprintf(cmd, sizeof(cmd), "%s -4 route get 8.8.8.8 2>/dev/null", ipcmd);
    fp = popen(cmd, "r");
    if (!fp)
        return -1;
    if (fgets(line, sizeof(line), fp) &&
        parse_route_get_line(line, r) == 0) {
        pclose(fp);
        return 0;
    }
    pclose(fp);
    memset(r, 0, sizeof(*r));
    return -1;
}

static int enumerate_ifaces(struct iface_info *out, int max)
{
    int fd, count = 0, i;
    char buf[8192];
    struct ifconf ifc;
    struct ifreq *ifr;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        error_msg("socket(AF_INET) failed: %s", strerror(errno));
        return -1;
    }
    memset(&ifc, 0, sizeof(ifc));
    ifc.ifc_len = (int)sizeof(buf);
    ifc.ifc_buf = buf;
    if (ioctl(fd, SIOCGIFCONF, &ifc) < 0) {
        error_msg("SIOCGIFCONF failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    ifr = (struct ifreq *)buf;
    for (i = 0; i < (int)(ifc.ifc_len / sizeof(struct ifreq)); i++) {
        struct ifreq req;
        struct iface_info info;
        int j;

        if (ifr[i].ifr_addr.sa_family != AF_INET)
            continue;

        memset(&info, 0, sizeof(info));
        if (copy_string(info.name, sizeof(info.name), ifr[i].ifr_name) < 0)
            continue;
        info.addr = ntohl(((struct sockaddr_in *)&ifr[i].ifr_addr)->sin_addr.s_addr);
        if (info.addr == 0)
            continue;

        memset(&req, 0, sizeof(req));
        copy_string(req.ifr_name, sizeof(req.ifr_name), info.name);
        if (ioctl(fd, SIOCGIFFLAGS, &req) == 0)
            info.flags = req.ifr_flags;

        memset(&req, 0, sizeof(req));
        copy_string(req.ifr_name, sizeof(req.ifr_name), info.name);
        if (ioctl(fd, SIOCGIFNETMASK, &req) == 0)
            info.mask = ntohl(((struct sockaddr_in *)&req.ifr_addr)->sin_addr.s_addr);
        else
            info.mask = 0xffffffffU;

        memset(&req, 0, sizeof(req));
        copy_string(req.ifr_name, sizeof(req.ifr_name), info.name);
        if (ioctl(fd, SIOCGIFBRDADDR, &req) == 0)
            info.bcast = ntohl(((struct sockaddr_in *)&req.ifr_addr)->sin_addr.s_addr);
        else
            info.bcast = info.addr | ~info.mask;

        /* SIOCGIFCONF can list an interface more than once; keep the first. */
        for (j = 0; j < count; j++)
            if (strcmp(out[j].name, info.name) == 0)
                break;
        if (j != count)
            continue;

        if (count < max)
            out[count++] = info;
    }
    close(fd);
    return count;
}

static int iface_usable(const struct iface_info *i)
{
    uint32_t hostmask = ~i->mask;
    return hostmask >= 3; /* at least /30, not a point-to-point /32 */
}

static int select_interface(struct iface_info *list, int n,
                            const struct route_info *ri,
                            struct iface_info *out, int *used_default_route)
{
    int i, chosen = -1;

    *used_default_route = 0;

    if (cfg.interface[0]) {
        for (i = 0; i < n; i++)
            if (strcmp(list[i].name, cfg.interface) == 0) {
                chosen = i;
                break;
            }
        if (chosen < 0) {
            error_msg("interface %s not found (or has no IPv4 address)",
                      cfg.interface);
            if (n > 0) {
                error_msg("interfaces with IPv4 addresses:");
                for (i = 0; i < n; i++)
                    error_msg("  %s", list[i].name);
            }
            return -1;
        }
    } else {
        if (ri->found) {
            for (i = 0; i < n; i++)
                if (strcmp(list[i].name, ri->iface) == 0) {
                    if (iface_usable(&list[i])) {
                        chosen = i;
                        *used_default_route = 1;
                    }
                    break;
                }
        }
        if (chosen < 0) {
            for (i = 0; i < n; i++) {
                if (strcmp(list[i].name, "lo") == 0)
                    continue;
                if (!(list[i].flags & IFF_UP))
                    continue;
                if (!iface_usable(&list[i]))
                    continue;
                chosen = i;
                break;
            }
        }
        if (chosen < 0) {
            error_msg("no usable IPv4 interface found");
            if (ri->found)
                error_msg("default-route interface %s has no usable IPv4 subnet",
                          ri->iface);
            error_msg("specify one with -i IFACE");
            return -1;
        }
        if (!*used_default_route) {
            if (ri->found)
                snprintf(route_note, sizeof(route_note),
                         "default-route interface %s has no usable IPv4 "
                         "subnet; using %s", ri->iface, list[chosen].name);
            else
                snprintf(route_note, sizeof(route_note),
                         "no default route found; using %s",
                         list[chosen].name);
        }
    }

    *out = list[chosen];
    if (!(out->flags & IFF_UP))
        warn("interface %s is not flagged UP", out->name);
    if (!iface_usable(out)) {
        char mask[INET_ADDRSTRLEN];
        format_ipv4(out->mask, mask, sizeof(mask));
        error_msg("interface %s has subnet mask %s; a usable DHCP subnet "
                  "needs at least a /30", out->name, mask);
        return -1;
    }
    return 0;
}

static int parse_ipv4_host(const char *s, uint32_t *out)
{
    struct in_addr a;

    if (inet_pton(AF_INET, s, &a) != 1)
        return -1;
    *out = ntohl(a.s_addr);
    return 0;
}

static void format_ipv4(uint32_t hostorder, char *buf, size_t cap)
{
    struct in_addr a;

    a.s_addr = htonl(hostorder);
    if (!inet_ntop(AF_INET, &a, buf, (socklen_t)cap))
        snprintf(buf, cap, "0.0.0.0");
}

static int make_absolute(const char *in, char *out, size_t cap)
{
    char cwd[PATH_MAX];
    int n;

    if (!in || !*in)
        return -1;
    if (in[0] == '/')
        return copy_string(out, cap, in);
    if (!getcwd(cwd, sizeof(cwd)))
        return -1;
    n = snprintf(out, cap, "%s/%s", cwd, in);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static int resolve_configuration(void)
{
    struct iface_info list[MAX_IFACES];
    struct iface_info chosen;
    struct route_info ri;
    int n, used_route = 0;
    uint32_t ip, mask, network, bcast, gw, dns, bind, upstream_gw;
    uint32_t hostmask;

    find_default_route(&ri);
    n = enumerate_ifaces(list, MAX_IFACES);
    if (n < 0)
        return -1;
    if (n == 0) {
        error_msg("no IPv4 interfaces found");
        return -1;
    }
    if (select_interface(list, n, &ri, &chosen, &used_route) < 0)
        return -1;

    ip = chosen.addr;
    mask = chosen.mask;
    hostmask = ~mask;
    if (hostmask < 3) {
        error_msg("interface %s subnet mask leaves no usable hosts", chosen.name);
        return -1;
    }

    if (cfg.server_ip[0]) {
        if (parse_ipv4_host(cfg.server_ip, &ip) < 0) {
            error_msg("invalid server-ip %s", cfg.server_ip);
            return -1;
        }
        if ((ip & mask) != (chosen.addr & mask)) {
            char caddr[INET_ADDRSTRLEN], cmask[INET_ADDRSTRLEN];
            format_ipv4(chosen.addr, caddr, sizeof(caddr));
            format_ipv4(mask, cmask, sizeof(cmask));
            error_msg("server-ip %s is not in the subnet of %s (%s/%s)",
                      cfg.server_ip, chosen.name, caddr, cmask);
            return -1;
        }
    }
    if (ip == 0) {
        error_msg("could not determine server IPv4 address");
        return -1;
    }
    network = ip & mask;
    bcast = network | hostmask;
    if (bcast == ip) {
        error_msg("server-ip %s is the broadcast address of %s",
                  inet_ntoa((struct in_addr){htonl(ip)}), chosen.name);
        return -1;
    }

    gw = 0;
    if (cfg.gateway[0]) {
        if (parse_ipv4_host(cfg.gateway, &gw) < 0) {
            error_msg("invalid gateway %s", cfg.gateway);
            return -1;
        }
    } else if (ri.found && ri.gw != 0) {
        uint32_t hgw = ntohl(ri.gw);
        if (strcmp(ri.iface, chosen.name) == 0 ||
            (hgw & mask) == network) {
            gw = hgw;
        }
    }
    upstream_gw = gw;
    if (strcasecmp(cfg.dhcp_mode, "server") == 0 && gw == 0) {
        gw = ip;
        snprintf(gateway_note, sizeof(gateway_note),
                 "no upstream gateway on %s; advertising server IP as gateway",
                 chosen.name);
    }

    dns = 0;
    if (cfg.dns[0]) {
        if (parse_ipv4_host(cfg.dns, &dns) < 0) {
            error_msg("invalid dns %s", cfg.dns);
            return -1;
        }
    } else {
        dns = gw ? gw : ip;
    }

    bind = ip;
    if (cfg.http_bind[0]) {
        if (parse_ipv4_host(cfg.http_bind, &bind) < 0) {
            error_msg("invalid http-bind %s", cfg.http_bind);
            return -1;
        }
    }

    memset(&res, 0, sizeof(res));
    res.ifc = chosen;
    copy_string(res.iface_name, sizeof(res.iface_name), chosen.name);
    res.server_ip = ip;
    res.netmask = mask;
    res.network = network;
    res.broadcast = bcast;
    res.gateway = gw;
    res.upstream_gateway = upstream_gw;
    res.dns = dns;
    res.http_bind = bind;
    format_ipv4(ip, res.server_str, sizeof(res.server_str));
    format_ipv4(mask, res.mask_str, sizeof(res.mask_str));
    format_ipv4(network, res.network_str, sizeof(res.network_str));
    format_ipv4(bcast, res.broadcast_str, sizeof(res.broadcast_str));
    format_ipv4(gw, res.gateway_str, sizeof(res.gateway_str));
    format_ipv4(upstream_gw, res.upstream_gateway_str,
                sizeof(res.upstream_gateway_str));
    format_ipv4(dns, res.dns_str, sizeof(res.dns_str));
    format_ipv4(bind, res.http_bind_str, sizeof(res.http_bind_str));

    if (make_absolute(cfg.lease_file, res.lease_file,
                      sizeof(res.lease_file)) < 0) {
        error_msg("invalid lease-file path");
        return -1;
    }
    if (make_absolute(cfg.pid_file, res.pid_file, sizeof(res.pid_file)) < 0) {
        error_msg("invalid pid-file path");
        return -1;
    }
    if (make_absolute(cfg.log_file, res.log_file, sizeof(res.log_file)) < 0) {
        error_msg("invalid log-file path");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* DHCP range                                                          */
/* ------------------------------------------------------------------ */

static int auto_server_range(uint32_t network, uint32_t mask,
                             uint32_t server, uint32_t gw,
                             uint32_t *out_start, uint32_t *out_end)
{
    uint32_t hostmask = ~mask;
    uint32_t bcast = network | hostmask;
    uint64_t usable, third;
    uint32_t start, end;
    uint32_t forbid[2];
    int nforbid, i;

    if (hostmask < 3)
        return -1;
    usable = (uint64_t)hostmask - 1;

    if (hostmask >= 255) {
        uint32_t block = network;

        /*
         * On a subnet larger than /24 (for example a /16 bridge with the
         * host at 172.28.0.1), the host's own /24 is often used for
         * infrastructure.  Put the automatic pool in the next /24 when it
         * fits inside the subnet.  This gives e.g. 172.28.1.100-200 on
         * 172.28.0.1/16 instead of 172.28.0.100-200.
         */
        if (hostmask > 255) {
            uint32_t server_block = server & 0xffffff00U;
            uint32_t next_block = server_block + 0x100U;

            if (next_block > network &&
                next_block > server_block &&
                (uint64_t)next_block + 200ULL < (uint64_t)bcast)
                block = next_block;
        }
        start = block + 100;
        end = block + 200;
        if (end >= bcast)
            end = bcast - 1;
    } else {
        third = usable / 3;
        if (third == 0)
            third = 1;
        start = network + (uint32_t)third;
        end = network + (uint32_t)(usable - third);
    }
    if (start <= network)
        start = network + 1;
    if (end >= bcast)
        end = bcast - 1;

    forbid[0] = server;
    nforbid = 1;
    if (gw != 0 && gw != server) {
        forbid[1] = gw;
        nforbid = 2;
    }

    for (i = 0; i < nforbid; i++) {
        uint32_t f = forbid[i];
        if (f < start || f > end)
            continue;
        if (f == start) {
            start++;
        } else if (f == end) {
            end--;
        } else {
            uint32_t below = f - start;
            uint32_t above = end - f;
            if (above >= below)
                start = f + 1;
            else
                end = f - 1;
        }
        if (start > end)
            return -1;
    }
    if (start > end)
        return -1;
    *out_start = start;
    *out_end = end;
    return 0;
}

static int resolve_dhcp_range(void)
{
    if (strcasecmp(cfg.dhcp_mode, "proxy") == 0) {
        if (strcasecmp(cfg.dhcp_range, "auto") != 0)
            warn("dhcp-range is ignored in proxy mode; using subnet %s",
                 res.network_str);
        snprintf(res.range_arg, sizeof(res.range_arg), "%s,proxy",
                 res.network_str);
        return 0;
    } else {
        char tmp[128];
        char *comma, *endp;
        uint32_t start, end;

        if (strcasecmp(cfg.dhcp_range, "auto") == 0) {
            if (auto_server_range(res.network, res.netmask, res.server_ip,
                                  res.gateway, &start, &end) < 0) {
                error_msg("could not derive a DHCP range on %s/%s; "
                          "set dhcp-range=START,END",
                          res.network_str, res.mask_str);
                return -1;
            }
        } else {
            if (copy_string(tmp, sizeof(tmp), cfg.dhcp_range) < 0) {
                error_msg("dhcp-range is too long");
                return -1;
            }
            comma = strchr(tmp, ',');
            if (!comma) {
                error_msg("dhcp-range must be auto or START,END");
                return -1;
            }
            *comma = '\0';
            endp = comma + 1;
            if (strchr(endp, ',')) {
                error_msg("dhcp-range must be auto or START,END");
                return -1;
            }
            if (parse_ipv4_host(trim(tmp), &start) < 0 ||
                parse_ipv4_host(trim(endp), &end) < 0) {
                error_msg("invalid address in dhcp-range '%s'", cfg.dhcp_range);
                return -1;
            }
            if (start > end) {
                error_msg("dhcp-range start is after end");
                return -1;
            }
            if ((start & res.netmask) != res.network ||
                (end & res.netmask) != res.network) {
                error_msg("dhcp-range must be inside %s/%s",
                          res.network_str, res.mask_str);
                return -1;
            }
            if (start == res.network || start == res.broadcast ||
                end == res.network || end == res.broadcast) {
                error_msg("dhcp-range must not include network or broadcast");
                return -1;
            }
            if (res.server_ip >= start && res.server_ip <= end) {
                error_msg("dhcp-range includes the server IP %s",
                          res.server_str);
                return -1;
            }
            if (res.gateway >= start && res.gateway <= end &&
                res.gateway != res.server_ip)
                warn("dhcp-range includes the gateway %s", res.gateway_str);
        }
        format_ipv4(start, res.start_str, sizeof(res.start_str));
        format_ipv4(end, res.end_str, sizeof(res.end_str));
        snprintf(res.range_arg, sizeof(res.range_arg), "%s,%s,%s,%s",
                 res.start_str, res.end_str, res.mask_str, cfg.lease_time);
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* boot directory and downloads                                        */
/* ------------------------------------------------------------------ */

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    char *p;
    struct stat st;

    if (copy_string(tmp, sizeof(tmp), path) < 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    p = tmp;
    if (*p == '/')
        p++;
    for (; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) < 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST)
        return -1;
    if (stat(tmp, &st) < 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

static int write_all_fd(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

/*
 * The static bionic getaddrinfo() on Android normally uses netd, but it can
 * fail in restricted root environments (and in proot-like containers where
 * /dev/socket/dnsproxyd is unavailable).  Keep a small direct-DNS fallback
 * so that downloading iPXE boot files works there as well.
 */

static int add_dns_server(uint32_t *servers, int count, int max,
                          const char *text)
{
    char ipbuf[64];
    size_t len = strcspn(text, " \t\r\n,;");
    struct in_addr a;
    uint32_t ip;
    int i;

    if (len == 0 || len >= sizeof(ipbuf))
        return count;
    memcpy(ipbuf, text, len);
    ipbuf[len] = '\0';
    if (inet_pton(AF_INET, ipbuf, &a) != 1)
        return count;
    ip = ntohl(a.s_addr);
    if (ip == 0)
        return count;
    for (i = 0; i < count; i++)
        if (servers[i] == ip)
            return count;
    if (count < max)
        servers[count++] = ip;
    return count;
}

static int read_dns_servers(uint32_t *servers, int max, int with_fallbacks)
{
    static const char *paths[] = {
        "/etc/resolv.conf",
        "/system/etc/resolv.conf",
        "/proc/net/pnp",
    };
    int count = 0;
    size_t i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]) && count < max; i++) {
        FILE *f = fopen(paths[i], "r");
        char line[256];

        if (!f)
            continue;
        while (fgets(line, sizeof(line), f) && count < max) {
            char *s = line;
            size_t n = strlen("nameserver");

            while (*s == ' ' || *s == '\t')
                s++;
            if (strncmp(s, "nameserver", n) != 0 ||
                (s[n] != ' ' && s[n] != '\t'))
                continue;
            s += n;
            while (*s == ' ' || *s == '\t')
                s++;
            count = add_dns_server(servers, count, max, s);
        }
        fclose(f);
    }

#ifdef __ANDROID__
    {
        static const char *props[] = {
            "net.dns1", "net.dns2", "net.dns3", "net.dns4"
        };
        char value[PROP_VALUE_MAX];

        for (i = 0; i < sizeof(props) / sizeof(props[0]) && count < max; i++) {
            value[0] = '\0';
            if (__system_property_get(props[i], value) > 0)
                count = add_dns_server(servers, count, max, value);
        }

        {
            const char *ifaces[2];
            int k;

            ifaces[0] = res.iface_name;
            ifaces[1] = res.system_egress;
            for (k = 0; k < 2; k++) {
                if (!ifaces[k][0] ||
                    (k == 1 && strcmp(ifaces[0], ifaces[1]) == 0))
                    continue;
                for (i = 1; i <= 4 && count < max; i++) {
                    char prop[96];

                    snprintf(prop, sizeof(prop), "net.%s.dns%u",
                             ifaces[k], (unsigned)i);
                    value[0] = '\0';
                    if (__system_property_get(prop, value) > 0)
                        count = add_dns_server(servers, count, max, value);
                }
            }
        }
    }
#endif

    if (with_fallbacks) {
        /*
         * Android often exposes neither /etc/resolv.conf nor net.dns* to a
         * standalone binary.  Try the detected upstream gateway and the usual
         * router addresses in the selected subnet before public resolvers.
         */
        if (res.upstream_gateway != 0)
            count = add_dns_server(servers, count, max,
                                   res.upstream_gateway_str);
        if (res.network != 0 && res.netmask != 0) {
            uint32_t candidates[3];
            char ip[INET_ADDRSTRLEN];
            int ci, nc = 0;

            candidates[nc++] = res.network + 1;
            candidates[nc++] = res.network + 254;
            if (res.broadcast > 1)
                candidates[nc++] = res.broadcast - 1;
            for (ci = 0; ci < nc && count < max; ci++) {
                if (candidates[ci] <= res.network ||
                    candidates[ci] >= res.broadcast)
                    continue;
                format_ipv4(candidates[ci], ip, sizeof(ip));
                count = add_dns_server(servers, count, max, ip);
            }
        }
        /* Public resolvers as a final DNS fallback (China and global). */
        count = add_dns_server(servers, count, max, "223.5.5.5");
        count = add_dns_server(servers, count, max, "119.29.29.29");
        count = add_dns_server(servers, count, max, "8.8.8.8");
        count = add_dns_server(servers, count, max, "1.1.1.1");
    }
    return count;
}

static int parse_dns_list(const char *text, uint32_t *out, int max, int *count)
{
    const char *p = text;

    *count = 0;
    while (*p) {
        const char *q;
        char ipbuf[INET_ADDRSTRLEN];
        size_t n;
        uint32_t ip;
        int i, duplicate = 0;

        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (!*p)
            break;
        q = p;
        while (*q && *q != ' ' && *q != '\t' && *q != ',')
            q++;
        n = (size_t)(q - p);
        if (n == 0 || n >= sizeof(ipbuf))
            return -1;
        memcpy(ipbuf, p, n);
        ipbuf[n] = '\0';
        if (parse_ipv4_host(ipbuf, &ip) < 0 || ip == 0)
            return -1;
        for (i = 0; i < *count; i++) {
            if (out[i] == ip) {
                duplicate = 1;
                break;
            }
        }
        if (!duplicate) {
            if (*count >= max)
                return -1;
            out[(*count)++] = ip;
        }
        p = q;
    }
    return *count > 0 ? 0 : -1;
}

static int dns_port_53_in_use(void)
{
    static const char *paths[] = {
        "/proc/net/udp", "/proc/net/udp6",
        "/proc/net/tcp", "/proc/net/tcp6",
    };
    size_t i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *f = fopen(paths[i], "r");
        char line[512];

        if (!f)
            continue;
        if (!fgets(line, sizeof(line), f)) {
            fclose(f);
            continue;
        }
        while (fgets(line, sizeof(line), f)) {
            unsigned int sl, lport, rport, state;
            char laddr[64], raddr[64];

            if (sscanf(line,
                       "%u: %63[0-9A-Fa-f]:%X %63[0-9A-Fa-f]:%X %X",
                       &sl, laddr, &lport, raddr, &rport, &state) != 6)
                continue;
            if (lport == 53 && (state == 7 || state == 0x0A)) {
                fclose(f);
                return 1;
            }
        }
        fclose(f);
    }
    return 0;
}

static void format_dns_upstreams(char *out, size_t cap)
{
    size_t used = 0;
    int i;

    if (!out || cap == 0)
        return;
    out[0] = '\0';
    for (i = 0; i < res.dns_upstream_count; i++) {
        char ip[INET_ADDRSTRLEN];
        int n;

        format_ipv4(res.dns_upstream[i], ip, sizeof(ip));
        n = snprintf(out + used, cap - used, "%s%s",
                     used ? ", " : "", ip);
        if (n < 0 || (size_t)n >= cap - used)
            break;
        used += (size_t)n;
    }
}

static int resolve_network_services(void)
{
    struct route_info sr;
    int server_mode = cfg.dhcp &&
                      strcasecmp(cfg.dhcp_mode, "server") == 0;
    int i;

    res.system_gateway = 0;
    res.system_gateway_str[0] = '\0';
    res.system_egress[0] = '\0';
    res.nat_egress[0] = '\0';
    if (find_system_route(&sr) == 0) {
        if (sr.gw != 0) {
            res.system_gateway = ntohl(sr.gw);
            format_ipv4(res.system_gateway, res.system_gateway_str,
                        sizeof(res.system_gateway_str));
        }
        if (sr.iface[0])
            copy_string(res.system_egress, sizeof(res.system_egress),
                        sr.iface);
    }

    if (server_mode && cfg.nat) {
        if (cfg.nat_interface[0]) {
            if (if_nametoindex(cfg.nat_interface) == 0) {
                merror(LOG_NAT, "nat-interface %s not found",
                       cfg.nat_interface);
                return -1;
            }
            copy_string(res.nat_egress, sizeof(res.nat_egress),
                        cfg.nat_interface);
        } else if (res.system_egress[0]) {
            copy_string(res.nat_egress, sizeof(res.nat_egress),
                        res.system_egress);
        }
    }

    res.dns_service_active = 0;
    res.dns_service_warn = 0;
    res.dns_service_detail[0] = '\0';
    res.dns_upstream_count = 0;
    res.dns_upstream_str[0] = '\0';

    if (!server_mode) {
        copy_string(res.dns_service_detail,
                    sizeof(res.dns_service_detail),
                    "disabled (not DHCP server mode)");
        if (strcasecmp(cfg.dns_service, "yes") == 0)
            res.dns_service_warn = 1;
        return 0;
    }
    if (strcasecmp(cfg.dns_service, "no") == 0) {
        copy_string(res.dns_service_detail,
                    sizeof(res.dns_service_detail), "disabled by config");
        return 0;
    }

    if (strcasecmp(cfg.dns_service, "auto") == 0 &&
        res.dns != res.server_ip) {
        snprintf(res.dns_service_detail, sizeof(res.dns_service_detail),
                 "not needed (DHCP advertises %s)", res.dns_str);
        return 0;
    }
    if (dns_port_53_in_use()) {
        copy_string(res.dns_service_detail,
                    sizeof(res.dns_service_detail),
                    "disabled: port 53 is already in use");
        res.dns_service_warn = 1;
        return 0;
    }

    if (strcasecmp(cfg.dns_upstream, "auto") != 0) {
        if (parse_dns_list(cfg.dns_upstream, res.dns_upstream,
                           (int)(sizeof(res.dns_upstream) /
                                 sizeof(res.dns_upstream[0])),
                           &res.dns_upstream_count) < 0) {
            merror(LOG_DNS, "invalid dns-upstream '%s'", cfg.dns_upstream);
            return -1;
        }
    } else {
        uint32_t tmp[16];
        int n = read_dns_servers(tmp, (int)(sizeof(tmp) / sizeof(tmp[0])), 0);

        for (i = 0; i < n; i++) {
            int j, duplicate = 0;

            if ((tmp[i] >> 24) == 127 || tmp[i] == res.server_ip)
                continue;
            for (j = 0; j < res.dns_upstream_count; j++) {
                if (res.dns_upstream[j] == tmp[i]) {
                    duplicate = 1;
                    break;
                }
            }
            if (!duplicate &&
                res.dns_upstream_count <
                    (int)(sizeof(res.dns_upstream) /
                          sizeof(res.dns_upstream[0])))
                res.dns_upstream[res.dns_upstream_count++] = tmp[i];
        }
        if (res.dns_upstream_count == 0 && res.system_gateway != 0 &&
            (res.system_gateway >> 24) != 127 &&
            res.system_gateway != res.server_ip)
            res.dns_upstream[res.dns_upstream_count++] =
                res.system_gateway;
        if (res.dns_upstream_count == 0)
            res.dns_upstream[res.dns_upstream_count++] = 0x08080808U;
    }

    if (res.dns_upstream_count == 0) {
        merror(LOG_DNS, "no usable DNS upstream");
        return -1;
    }
    res.dns_service_active = 1;
    format_dns_upstreams(res.dns_upstream_str,
                         sizeof(res.dns_upstream_str));
    snprintf(res.dns_service_detail, sizeof(res.dns_service_detail),
             "enabled (upstream %s)", res.dns_upstream_str);
    return 0;
}

static int encode_dns_name(const char *host, unsigned char *out, size_t cap)
{
    const char *p = host;
    size_t o = 0;

    if (!host || !*host)
        return -1;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);

        if (len == 0 || len > 63 || o + 1 + len + 1 > cap)
            return -1;
        out[o++] = (unsigned char)len;
        memcpy(out + o, p, len);
        o += len;
        if (!dot)
            break;
        p = dot + 1;
    }
    if (o + 1 > cap)
        return -1;
    out[o++] = 0;
    return (int)o;
}

static int skip_dns_name(const unsigned char *msg, size_t len, size_t *off)
{
    size_t o = *off;
    int guard = 0;

    while (o < len) {
        unsigned char c = msg[o];

        if (c == 0) {
            *off = o + 1;
            return 0;
        }
        if ((c & 0xc0) == 0xc0) {
            if (o + 1 >= len)
                return -1;
            *off = o + 2;
            return 0;
        }
        if (c & 0xc0)
            return -1;
        if (o + 1 + c > len)
            return -1;
        o += 1 + c;
        if (++guard > 128)
            return -1;
    }
    return -1;
}

static int dns_query_a(uint32_t server, const char *host,
                       uint32_t *out, int max)
{
    int fd;
    struct sockaddr_in sa;
    unsigned char q[512], resp[2048];
    size_t qlen, off;
    uint16_t id;
    int attempt, count = 0;
    int namelen;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    sa.sin_addr.s_addr = htonl(server);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }

    id = (uint16_t)(getpid() ^ (unsigned)time(NULL));
    memset(q, 0, 12);
    q[0] = (unsigned char)(id >> 8);
    q[1] = (unsigned char)id;
    q[2] = 0x01; /* recursion desired */
    q[4] = 0x01; /* one question */
    qlen = 12;
    namelen = encode_dns_name(host, q + qlen, sizeof(q) - qlen);
    if (namelen < 0) {
        close(fd);
        return -1;
    }
    qlen += (size_t)namelen;
    if (qlen + 4 > sizeof(q)) {
        close(fd);
        return -1;
    }
    q[qlen++] = 0x00;
    q[qlen++] = 0x01; /* A */
    q[qlen++] = 0x00;
    q[qlen++] = 0x01; /* IN */
    set_socket_timeouts(fd);

    for (attempt = 0; attempt < 2; attempt++) {
        struct pollfd pfd;
        ssize_t n;
        int r;

        if (send(fd, q, qlen, 0) != (ssize_t)qlen)
            continue;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        r = poll(&pfd, 1, 1000);
        if (r <= 0)
            continue;
        n = recv(fd, resp, sizeof(resp), 0);
        if (n < 12)
            continue;
        if ((uint16_t)((resp[0] << 8) | resp[1]) != id)
            continue;
        if (!(resp[2] & 0x80) || (resp[3] & 0x0f) != 0)
            continue;
        if (resp[2] & 0x02) /* truncated: not expected for these small names */
            continue;

        {
            int qd = (resp[4] << 8) | resp[5];
            int an = (resp[6] << 8) | resp[7];
            int i;

            off = 12;
            for (i = 0; i < qd; i++) {
                if (skip_dns_name(resp, (size_t)n, &off) < 0 ||
                    off + 4 > (size_t)n)
                    break;
                off += 4;
            }
            if (i != qd)
                continue;

            for (i = 0; i < an && off < (size_t)n; i++) {
                uint16_t type, cls, rdlen;
                uint32_t addr;
                int j;

                if (skip_dns_name(resp, (size_t)n, &off) < 0 ||
                    off + 10 > (size_t)n)
                    break;
                type = (uint16_t)((resp[off] << 8) | resp[off + 1]);
                cls = (uint16_t)((resp[off + 2] << 8) | resp[off + 3]);
                rdlen = (uint16_t)((resp[off + 8] << 8) | resp[off + 9]);
                off += 10;
                if (off + rdlen > (size_t)n)
                    break;
                if (type == 1 && cls == 1 && rdlen == 4) {
                    addr = ((uint32_t)resp[off] << 24) |
                           ((uint32_t)resp[off + 1] << 16) |
                           ((uint32_t)resp[off + 2] << 8) |
                           (uint32_t)resp[off + 3];
                    for (j = 0; j < count; j++)
                        if (out[j] == addr)
                            break;
                    if (j == count && count < max)
                        out[count++] = addr;
                }
                off += rdlen;
            }
        }
        if (count > 0)
            break;
    }
    close(fd);
    return count > 0 ? count : -1;
}

static int resolve_host_fallback(const char *host, uint32_t *out, int max)
{
    uint32_t servers[16];
    int count = read_dns_servers(servers, 16, 1);
    int i;

    for (i = 0; i < count; i++) {
        int n = dns_query_a(servers[i], host, out, max);
        if (n > 0)
            return n;
    }
    return -1;
}

/*
 * Resolve and connect, first through the platform resolver, then through the
 * direct DNS fallback.  Returns a connected socket on success.
 */
static int connect_host(const char *host, const char *port,
                        char *errbuf, size_t errcap)
{
    struct addrinfo hints, *ai = NULL, *rp;
    char first_err[300] = "";
    int fd = -1, rc;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    rc = getaddrinfo(host, port, &hints, &ai);
    if (rc == 0) {
        for (rp = ai; rp; rp = rp->ai_next) {
            fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (fd < 0)
                continue;
            set_socket_timeouts(fd);
            if (connect_timeout(fd, rp->ai_addr, rp->ai_addrlen, 15000) == 0)
                break;
            close(fd);
            fd = -1;
        }
        if (fd < 0)
            snprintf(first_err, sizeof(first_err), "connect failed: %s",
                     strerror(errno));
        freeaddrinfo(ai);
    } else {
        snprintf(first_err, sizeof(first_err), "%s", gai_strerror(rc));
    }
    if (fd >= 0)
        return fd;

    /*
     * Bootstrap for the default iPXE download host.  The files are served
     * by GitHub Pages; if Android has no working DNS at all, connecting to
     * the published IPv4 addresses with the original Host header still
     * works.  This is tried before slow DNS fallback attempts.
     */
    if (strcasecmp(host, "boot.ipxe.org") == 0) {
        static const char *known[] = {
            "185.199.108.153",
            "185.199.109.153",
            "185.199.110.153",
            "185.199.111.153",
        };
        int kp = atoi(port);
        int ki;

        if (kp <= 0 || kp > 65535)
            kp = 80;
        for (ki = 0; ki < (int)(sizeof(known) / sizeof(known[0])); ki++) {
            struct sockaddr_in sa;

            fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0)
                continue;
            set_socket_timeouts(fd);
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = htons((uint16_t)kp);
            if (inet_pton(AF_INET, known[ki], &sa.sin_addr) != 1) {
                close(fd);
                fd = -1;
                continue;
            }
            if (connect_timeout(fd, (struct sockaddr *)&sa,
                                sizeof(sa), 15000) == 0) {
                info("connected to %s via built-in IP fallback", host);
                return fd;
            }
            close(fd);
            fd = -1;
        }
    }

    {
        uint32_t addrs[8];
        int n = resolve_host_fallback(host, addrs, 8);
        int i, p = atoi(port);

        if (p <= 0 || p > 65535)
            p = 80;
        if (n > 0) {
            for (i = 0; i < n; i++) {
                struct sockaddr_in sa;

                fd = socket(AF_INET, SOCK_STREAM, 0);
                if (fd < 0)
                    continue;
                set_socket_timeouts(fd);
                memset(&sa, 0, sizeof(sa));
                sa.sin_family = AF_INET;
                sa.sin_port = htons((uint16_t)p);
                sa.sin_addr.s_addr = htonl(addrs[i]);
                if (connect_timeout(fd, (struct sockaddr *)&sa,
                                    sizeof(sa), 15000) == 0) {
                    info("resolved %s via direct DNS", host);
                    return fd;
                }
                close(fd);
                fd = -1;
            }
            snprintf(errbuf, errcap, "%s; direct DNS connect failed: %s",
                     first_err, strerror(errno));
        } else {
            snprintf(errbuf, errcap, "%s; direct DNS lookup failed", first_err);
        }

    }
    return -1;
}

struct url_parts {
    char host[256];
    char port[16];
    char path[1024];
};

static int parse_http_url(const char *url, struct url_parts *u)
{
    const char *p, *host_end, *colon, *slash, *port_end;
    size_t host_len, port_len;

    memset(u, 0, sizeof(*u));
    if (strncasecmp(url, "https://", 8) == 0) {
        error_msg("HTTPS is not supported for iPXE downloads; use an "
                  "http:// mirror (default: http://boot.ipxe.org)");
        return -1;
    }
    if (strncasecmp(url, "http://", 7) != 0) {
        error_msg("unsupported download URL (only http://): %s", url);
        return -1;
    }
    p = url + 7;
    host_end = p + strcspn(p, ":/");
    host_len = (size_t)(host_end - p);
    if (host_len == 0 || host_len >= sizeof(u->host)) {
        error_msg("invalid host in URL: %s", url);
        return -1;
    }
    memcpy(u->host, p, host_len);
    u->host[host_len] = '\0';

    copy_string(u->port, sizeof(u->port), "80");
    slash = host_end;
    if (*host_end == ':') {
        colon = host_end + 1;
        port_end = colon + strcspn(colon, "/");
        port_len = (size_t)(port_end - colon);
        if (port_len == 0 || port_len >= sizeof(u->port)) {
            error_msg("invalid port in URL: %s", url);
            return -1;
        }
        memcpy(u->port, colon, port_len);
        u->port[port_len] = '\0';
        slash = port_end;
    }
    if (*slash == '\0') {
        copy_string(u->path, sizeof(u->path), "/");
    } else if (*slash == '/') {
        if (copy_string(u->path, sizeof(u->path), slash) < 0) {
            error_msg("URL path is too long: %s", url);
            return -1;
        }
    } else {
        if (snprintf(u->path, sizeof(u->path), "/%s", slash) >=
            (int)sizeof(u->path)) {
            error_msg("URL path is too long: %s", url);
            return -1;
        }
    }
    return 0;
}

static int connect_timeout(int fd, const struct sockaddr *sa, socklen_t salen,
                           int timeout_ms)
{
    int flags, r;
    struct pollfd pfd;
    int err;
    socklen_t errlen = sizeof(err);

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;

    r = connect(fd, sa, salen);
    if (r < 0 && errno != EINPROGRESS)
        return -1;
    if (r < 0) {
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        do {
            r = poll(&pfd, 1, timeout_ms);
        } while (r < 0 && errno == EINTR);
        if (r <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen) < 0)
            return -1;
        if (err != 0) {
            errno = err;
            return -1;
        }
    }
    if (fcntl(fd, F_SETFL, flags) < 0)
        return -1;
    return 0;
}

static void set_socket_timeouts(int fd)
{
    struct timeval tv;

    tv.tv_sec = 20;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int parse_http_response_header(const char *header, long *status,
                                      unsigned long long *content_length,
                                      int *chunked)
{
    char *copy, *line, *save;
    int first = 1;

    *status = 0;
    *content_length = 0;
    *chunked = 0;

    copy = strdup(header);
    if (!copy)
        return -1;
    for (line = strtok_r(copy, "\r\n", &save); line;
         line = strtok_r(NULL, "\r\n", &save)) {
        if (first) {
            char *sp = strchr(line, ' ');
            if (!sp || strncmp(line, "HTTP/", 5) != 0) {
                free(copy);
                return -1;
            }
            *status = strtol(sp + 1, NULL, 10);
            first = 0;
            continue;
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            char *v = line + 15;
            while (*v == ' ' || *v == '\t')
                v++;
            *content_length = strtoull(v, NULL, 10);
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            char *v = line + 18;
            if (strcasestr(v, "chunked"))
                *chunked = 1;
        }
    }
    free(copy);
    return 0;
}

struct chunk_reader {
    int fd;
    unsigned char buf[8192];
    size_t pos;
    size_t len;
};

static int chunk_fill(struct chunk_reader *r)
{
    ssize_t n;

    do {
        n = recv(r->fd, r->buf, sizeof(r->buf), 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0)
        return -1;
    r->pos = 0;
    r->len = (size_t)n;
    return 0;
}

static int chunk_getc(struct chunk_reader *r, unsigned char *out)
{
    if (r->pos >= r->len) {
        if (chunk_fill(r) < 0)
            return -1;
    }
    *out = r->buf[r->pos++];
    return 0;
}

static int chunk_readline(struct chunk_reader *r, char *line, size_t cap)
{
    size_t n = 0;
    unsigned char c;

    for (;;) {
        if (chunk_getc(r, &c) < 0)
            return -1;
        if (c == '\n')
            break;
        if (c != '\r') {
            if (n + 1 >= cap)
                return -1;
            line[n++] = (char)c;
        }
    }
    line[n] = '\0';
    return 0;
}

static int chunk_read_exact(struct chunk_reader *r, unsigned char *out,
                            size_t len)
{
    while (len > 0) {
        size_t avail;

        if (r->pos >= r->len) {
            if (chunk_fill(r) < 0)
                return -1;
        }
        avail = r->len - r->pos;
        if (avail > len)
            avail = len;
        memcpy(out, r->buf + r->pos, avail);
        r->pos += avail;
        out += avail;
        len -= avail;
    }
    return 0;
}

static int download_http_get_builtin(const char *url, const char *dest)
{
    struct url_parts u;
    int fd = -1, out = -1, ok = 0;
    char errbuf[600];
    char req[2048];
    char *hdr = NULL;
    size_t hdr_len = 0, hdr_cap = HTTP_HEADER_MAX;
    char *hdr_end;
    char *header = NULL;
    size_t header_len;
    char *leftover = NULL;
    size_t leftover_len = 0;
    long status = 0;
    unsigned long long content_length = 0, total = 0;
    int chunked = 0;
    char tmp[PATH_MAX];
    char hostport[300];

    if (parse_http_url(url, &u) < 0)
        return -1;
    if (snprintf(tmp, sizeof(tmp), "%s.part", dest) >= (int)sizeof(tmp)) {
        error_msg("download destination path is too long: %s", dest);
        return -1;
    }

    fd = connect_host(u.host, u.port, errbuf, sizeof(errbuf));
    if (fd < 0) {
        error_msg("cannot connect to %s:%s: %s", u.host, u.port, errbuf);
        return -1;
    }

    if (strcmp(u.port, "80") == 0)
        snprintf(hostport, sizeof(hostport), "%s", u.host);
    else
        snprintf(hostport, sizeof(hostport), "%s:%s", u.host, u.port);
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "User-Agent: PocketPXE/" POCKETPXE_VERSION "\r\n"
             "Accept: */*\r\n"
             "Connection: close\r\n\r\n",
             u.path, hostport);
    if (write_all_fd(fd, req, strlen(req)) < 0) {
        error_msg("cannot send request to %s: %s", u.host, strerror(errno));
        goto out;
    }

    hdr = malloc(hdr_cap + 1);
    if (!hdr)
        goto out;
    for (;;) {
        ssize_t n;

        if (hdr_len == hdr_cap) {
            error_msg("HTTP response headers too large from %s", u.host);
            goto out;
        }
        n = recv(fd, hdr + hdr_len, hdr_cap - hdr_len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            error_msg("download read failed from %s: %s", u.host,
                      strerror(errno));
            goto out;
        }
        if (n == 0)
            break;
        hdr_len += (size_t)n;
        hdr[hdr_len] = '\0';
        hdr_end = memmem(hdr, hdr_len, "\r\n\r\n", 4);
        if (hdr_end)
            break;
    }
    hdr_end = memmem(hdr, hdr_len, "\r\n\r\n", 4);
    if (!hdr_end) {
        error_msg("invalid HTTP response from %s", u.host);
        goto out;
    }
    header_len = (size_t)(hdr_end - hdr) + 4;
    header = malloc(header_len + 1);
    if (!header)
        goto out;
    memcpy(header, hdr, header_len);
    header[header_len] = '\0';
    leftover_len = hdr_len - header_len;
    if (leftover_len > 0) {
        leftover = malloc(leftover_len);
        if (!leftover)
            goto out;
        memcpy(leftover, hdr + header_len, leftover_len);
    }

    if (parse_http_response_header(header, &status, &content_length,
                                   &chunked) < 0) {
        error_msg("invalid HTTP response from %s", u.host);
        goto out;
    }
    if (status != 200) {
        error_msg("download failed: %s returned HTTP %ld", url, status);
        goto out;
    }
    if (content_length > DOWNLOAD_MAX_SIZE) {
        error_msg("download too large: %s", url);
        goto out;
    }

    out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        error_msg("cannot create %s: %s", tmp, strerror(errno));
        goto out;
    }
    (void)fchmod(out, 0644);

    if (chunked) {
        struct chunk_reader cr;
        char line[256];
        unsigned char crlf[2];

        memset(&cr, 0, sizeof(cr));
        cr.fd = fd;
        if (leftover_len > 0) {
            if (leftover_len > sizeof(cr.buf)) {
                error_msg("invalid HTTP response from %s", u.host);
                goto out;
            }
            memcpy(cr.buf, leftover, leftover_len);
            cr.len = leftover_len;
            cr.pos = 0;
        }
        for (;;) {
            char *semi, *endp;
            unsigned long size;

            if (chunk_readline(&cr, line, sizeof(line)) < 0) {
                error_msg("broken chunked response from %s", u.host);
                goto out;
            }
            semi = strchr(line, ';');
            if (semi)
                *semi = '\0';
            semi = trim(line);
            if (*semi == '\0') {
                error_msg("broken chunked response from %s", u.host);
                goto out;
            }
            errno = 0;
            size = strtoul(semi, &endp, 16);
            if (errno != 0 || endp == semi) {
                error_msg("broken chunked response from %s", u.host);
                goto out;
            }
            if (size == 0) {
                /* Consume optional trailers up to the empty line. */
                while (chunk_readline(&cr, line, sizeof(line)) == 0 &&
                       line[0] != '\0')
                    ;
                break;
            }
            if (total + size > DOWNLOAD_MAX_SIZE) {
                error_msg("download too large: %s", url);
                goto out;
            }
            while (size > 0) {
                unsigned char buf[8192];
                size_t n = size > sizeof(buf) ? sizeof(buf) : size;
                if (chunk_read_exact(&cr, buf, n) < 0 ||
                    write_all_fd(out, buf, n) < 0) {
                    error_msg("download write failed: %s", strerror(errno));
                    goto out;
                }
                total += n;
                size -= (unsigned long)n;
            }
            if (chunk_read_exact(&cr, crlf, 2) < 0 ||
                crlf[0] != '\r' || crlf[1] != '\n') {
                error_msg("broken chunked response from %s", u.host);
                goto out;
            }
        }
    } else if (content_length > 0) {
        size_t first;

        first = leftover_len > content_length ? (size_t)content_length
                                              : leftover_len;
        if (first > 0 && write_all_fd(out, leftover, first) < 0) {
            error_msg("download write failed: %s", strerror(errno));
            goto out;
        }
        total = first;
        while (total < content_length) {
            unsigned char buf[16384];
            size_t want = sizeof(buf);
            ssize_t n;

            if (content_length - total < want)
                want = (size_t)(content_length - total);
            do {
                n = recv(fd, buf, want, 0);
            } while (n < 0 && errno == EINTR);
            if (n < 0) {
                error_msg("download read failed from %s: %s", u.host,
                          strerror(errno));
                goto out;
            }
            if (n == 0) {
                error_msg("download truncated from %s", u.host);
                goto out;
            }
            if (write_all_fd(out, buf, (size_t)n) < 0) {
                error_msg("download write failed: %s", strerror(errno));
                goto out;
            }
            total += (unsigned long long)n;
        }
    } else {
        if (leftover_len > 0) {
            if (write_all_fd(out, leftover, leftover_len) < 0) {
                error_msg("download write failed: %s", strerror(errno));
                goto out;
            }
            total = leftover_len;
        }
        for (;;) {
            unsigned char buf[16384];
            ssize_t n;

            do {
                n = recv(fd, buf, sizeof(buf), 0);
            } while (n < 0 && errno == EINTR);
            if (n < 0) {
                error_msg("download read failed from %s: %s", u.host,
                          strerror(errno));
                goto out;
            }
            if (n == 0)
                break;
            if (total + (unsigned long long)n > DOWNLOAD_MAX_SIZE) {
                error_msg("download too large: %s", url);
                goto out;
            }
            if (write_all_fd(out, buf, (size_t)n) < 0) {
                error_msg("download write failed: %s", strerror(errno));
                goto out;
            }
            total += (unsigned long long)n;
        }
    }

    if (total == 0) {
        error_msg("download returned an empty file: %s", url);
        goto out;
    }
    {
        unsigned char first[1];
        ssize_t n;

        if (lseek(out, 0, SEEK_SET) < 0)
            n = -1;
        else
            n = read(out, first, 1);
        if (n == 1 && first[0] == '<') {
            error_msg("download returned text/HTML instead of a boot file: %s",
                      url);
            goto out;
        }
    }
    if (fsync(out) < 0 && errno != EINVAL) {
        /* Not fatal; some filesystems do not support fsync on this fd. */
    }
    if (close(out) < 0) {
        out = -1;
        error_msg("cannot close %s: %s", tmp, strerror(errno));
        goto out;
    }
    out = -1;
    if (rename(tmp, dest) < 0) {
        error_msg("cannot rename %s to %s: %s", tmp, dest, strerror(errno));
        goto out;
    }
    ok = 1;

out:
    if (out >= 0)
        close(out);
    if (!ok)
        unlink(tmp);
    if (fd >= 0)
        close(fd);
    free(hdr);
    free(header);
    free(leftover);
    return ok ? 0 : -1;
}

static void exec_external_command(char *const argv[])
{
    static const char *dirs[] = {
        "/data/data/com.termux/files/usr/bin",
        "/data/data/com.termux/files/usr/local/bin",
        "/system/bin",
        "/system/xbin",
        "/usr/bin",
        "/usr/local/bin",
        "/bin",
    };
    char path[PATH_MAX];
    size_t i;

    execvp(argv[0], argv);
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (snprintf(path, sizeof(path), "%s/%s", dirs[i], argv[0]) >=
            (int)sizeof(path))
            continue;
        execv(path, argv);
    }
    _exit(127);
}

static int run_external_command(char *const argv[])
{
    pid_t pid;
    int status;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int nullfd = open("/dev/null", O_RDWR);

        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
            if (nullfd > 2)
                close(nullfd);
        }
        alarm(180);
        exec_external_command(argv);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR)
            continue;
        return -1;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int mask_prefix_len(uint32_t mask)
{
    int prefix = 0;

    while (mask & 0x80000000U) {
        prefix++;
        mask <<= 1;
    }
    return mask == 0 ? prefix : -1;
}

static int build_lan_cidr(char *buf, size_t cap)
{
    int prefix = mask_prefix_len(res.netmask);

    if (prefix < 0)
        return -1;
    return snprintf(buf, cap, "%s/%d", res.network_str, prefix) < (int)cap
               ? 0 : -1;
}

static int cleanup_registered;
static int ip_forward_changed;
static int ip_forward_original;
static int nat_rule_added;
static int forward_out_rule_added;
static int forward_in_rule_added;

static int read_ip_forward(int *value)
{
    FILE *f = fopen("/proc/sys/net/ipv4/ip_forward", "r");
    int v;

    if (!f)
        return -1;
    if (fscanf(f, "%d", &v) != 1) {
        fclose(f);
        return -1;
    }
    fclose(f);
    *value = v;
    return 0;
}

static int write_ip_forward(int value)
{
    char buf[8];
    int fd, n;

    n = snprintf(buf, sizeof(buf), "%d\n", value);
    fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY);
    if (fd < 0)
        return -1;
    if (write_all_fd(fd, buf, (size_t)n) < 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static void cleanup_network(void)
{
    char cidr[64];

    if (nat_rule_added && build_lan_cidr(cidr, sizeof(cidr)) == 0) {
        char *argv[] = {
            "iptables", "-w", "10", "-t", "nat", "-D", "POSTROUTING",
            "-s", cidr, "-o", res.nat_egress, "-j", "MASQUERADE", NULL
        };

        if (run_external_command(argv) == 0)
            mnotice(LOG_NAT, "restored: removed NAT MASQUERADE rule");
        else
            mwarn(LOG_NAT, "failed to remove NAT MASQUERADE rule");
        nat_rule_added = 0;
    }
    if (forward_out_rule_added) {
        char *argv[] = {
            "iptables", "-w", "10", "-D", "FORWARD",
            "-i", res.iface_name, "-o", res.nat_egress,
            "-j", "ACCEPT", NULL
        };

        if (run_external_command(argv) == 0)
            mnotice(LOG_NAT, "restored: removed outbound FORWARD rule");
        else
            mwarn(LOG_NAT, "failed to remove outbound FORWARD rule");
        forward_out_rule_added = 0;
    }
    if (forward_in_rule_added) {
        char *argv[] = {
            "iptables", "-w", "10", "-D", "FORWARD",
            "-i", res.nat_egress, "-o", res.iface_name,
            "-m", "conntrack", "--ctstate", "RELATED,ESTABLISHED",
            "-j", "ACCEPT", NULL
        };

        if (run_external_command(argv) == 0)
            mnotice(LOG_NAT, "restored: removed inbound FORWARD rule");
        else
            mwarn(LOG_NAT, "failed to remove inbound FORWARD rule");
        forward_in_rule_added = 0;
    }
    if (ip_forward_changed) {
        if (write_ip_forward(ip_forward_original) == 0)
            mnotice(LOG_NAT, "restored: IPv4 forwarding = %d",
                    ip_forward_original);
        else
            mwarn(LOG_NAT, "failed to restore IPv4 forwarding");
        ip_forward_changed = 0;
    }
}

static int ensure_network_cleanup(void)
{
    if (!cleanup_registered) {
        if (atexit(cleanup_network) != 0) {
            mwarn(LOG_NAT, "cannot register network cleanup");
            return -1;
        }
        cleanup_registered = 1;
    }
    return 0;
}

static int setup_forwarding_and_nat(void)
{
    int value;
    char cidr[64];

    if (!cfg.dhcp || strcasecmp(cfg.dhcp_mode, "server") != 0)
        return 0;

    if (!cfg.ip_forward) {
        minfo(LOG_NAT, "IPv4 forwarding left unchanged (disabled by config)");
    } else if (read_ip_forward(&value) < 0) {
        mwarn(LOG_NAT, "cannot read IPv4 forwarding setting");
    } else if (value != 0) {
        minfo(LOG_NAT, "IPv4 forwarding already enabled");
    } else {
        if (ensure_network_cleanup() < 0)
            return -1;
        if (write_ip_forward(1) == 0) {
            ip_forward_changed = 1;
            ip_forward_original = 0;
            mnotice(LOG_NAT, "IPv4 forwarding enabled (restored on exit)");
        } else {
            mwarn(LOG_NAT, "cannot enable IPv4 forwarding");
        }
    }

    if (!cfg.nat)
        return 0;
    if (!res.nat_egress[0]) {
        mwarn(LOG_NAT, "NAT egress not found; skipping NAT rules");
        return 0;
    }
    if (build_lan_cidr(cidr, sizeof(cidr)) < 0) {
        mwarn(LOG_NAT, "cannot build LAN CIDR for NAT");
        return 0;
    }
    if (ensure_network_cleanup() < 0)
        return -1;

    {
        char *check[] = {
            "iptables", "-w", "10", "-t", "nat", "-C", "POSTROUTING",
            "-s", cidr, "-o", res.nat_egress, "-j", "MASQUERADE", NULL
        };
        char *add[] = {
            "iptables", "-w", "10", "-t", "nat", "-A", "POSTROUTING",
            "-s", cidr, "-o", res.nat_egress, "-j", "MASQUERADE", NULL
        };

        if (run_external_command(check) != 0) {
            if (run_external_command(add) == 0) {
                nat_rule_added = 1;
                mnotice(LOG_NAT, "NAT egress: %s  MASQUERADE %s",
                        res.nat_egress, cidr);
            } else {
                mwarn(LOG_NAT, "failed to add NAT MASQUERADE rule");
            }
        } else {
            minfo(LOG_NAT, "NAT MASQUERADE rule already exists");
        }
    }

    {
        char *check[] = {
            "iptables", "-w", "10", "-C", "FORWARD",
            "-i", res.iface_name, "-o", res.nat_egress,
            "-j", "ACCEPT", NULL
        };
        char *add[] = {
            "iptables", "-w", "10", "-I", "FORWARD", "1",
            "-i", res.iface_name, "-o", res.nat_egress,
            "-j", "ACCEPT", NULL
        };

        if (run_external_command(check) != 0) {
            if (run_external_command(add) == 0) {
                forward_out_rule_added = 1;
                mnotice(LOG_NAT, "FORWARD accept: %s -> %s",
                        res.iface_name, res.nat_egress);
            } else {
                mwarn(LOG_NAT, "failed to add outbound FORWARD rule");
            }
        } else {
            minfo(LOG_NAT, "outbound FORWARD rule already exists");
        }
    }

    {
        char *check[] = {
            "iptables", "-w", "10", "-C", "FORWARD",
            "-i", res.nat_egress, "-o", res.iface_name,
            "-m", "conntrack", "--ctstate", "RELATED,ESTABLISHED",
            "-j", "ACCEPT", NULL
        };
        char *add[] = {
            "iptables", "-w", "10", "-I", "FORWARD", "1",
            "-i", res.nat_egress, "-o", res.iface_name,
            "-m", "conntrack", "--ctstate", "RELATED,ESTABLISHED",
            "-j", "ACCEPT", NULL
        };

        if (run_external_command(check) != 0) {
            if (run_external_command(add) == 0) {
                forward_in_rule_added = 1;
                mnotice(LOG_NAT, "FORWARD accept: %s -> %s (related)",
                        res.nat_egress, res.iface_name);
            } else {
                mwarn(LOG_NAT, "failed to add inbound FORWARD rule");
            }
        } else {
            minfo(LOG_NAT, "inbound FORWARD rule already exists");
        }
    }
    return 0;
}

static int downloaded_file_ok(const char *path)
{
    struct stat st;
    unsigned char c;
    ssize_t n;
    int fd;

    if (stat(path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size == 0)
        return 0;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    n = read(fd, &c, 1);
    close(fd);
    return (n == 1 && c != '<') ? 1 : 0;
}

static int try_external_download(const char *label, char *const argv[],
                                 const char *dest, const char *part)
{
    unlink(part);
    if (run_external_command(argv) < 0) {
        unlink(part);
        return -1;
    }
    if (!downloaded_file_ok(part)) {
        unlink(part);
        return -1;
    }
    if (rename(part, dest) < 0) {
        unlink(part);
        return -1;
    }
    (void)chmod(dest, 0644);
    info("downloaded via %s", label);
    return 0;
}

static int download_external(const char *url, const char *dest)
{
    char part[PATH_MAX];
    static const char py_script[] =
        "import sys,urllib.request\n"
        "u,o=sys.argv[1],sys.argv[2]\n"
        "req=urllib.request.Request(u,headers={'User-Agent':'PocketPXE'})\n"
        "with urllib.request.urlopen(req,timeout=30) as r, open(o,'wb') as f:\n"
        "    while True:\n"
        "        b=r.read(65536)\n"
        "        if not b: break\n"
        "        f.write(b)\n";

    if (snprintf(part, sizeof(part), "%s.part", dest) >= (int)sizeof(part))
        return -1;

    {
        char *argv[] = {
            (char *)"curl", (char *)"-fsSL",
            (char *)"--connect-timeout", (char *)"15",
            (char *)"--max-time", (char *)"240",
            (char *)"--retry", (char *)"1",
            (char *)"--retry-delay", (char *)"1",
            (char *)"-o", part, (char *)url, NULL
        };
        if (try_external_download("curl", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"wget", (char *)"-q", (char *)"-O", part,
            (char *)url, NULL
        };
        if (try_external_download("wget", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"busybox", (char *)"wget", (char *)"-q",
            (char *)"-O", part, (char *)url, NULL
        };
        if (try_external_download("busybox wget", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"toybox", (char *)"wget", (char *)"-q",
            (char *)"-O", part, (char *)url, NULL
        };
        if (try_external_download("toybox wget", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"toybox", (char *)"wget", (char *)"-O", part,
            (char *)url, NULL
        };
        if (try_external_download("toybox wget", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"fetch", (char *)"-q", (char *)"-o", part,
            (char *)url, NULL
        };
        if (try_external_download("fetch", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"python3", (char *)"-c", (char *)py_script,
            (char *)url, part, NULL
        };
        if (try_external_download("python3", argv, dest, part) == 0)
            return 0;
    }
    {
        char *argv[] = {
            (char *)"python", (char *)"-c", (char *)py_script,
            (char *)url, part, NULL
        };
        if (try_external_download("python", argv, dest, part) == 0)
            return 0;
    }
    return -1;
}

static int download_http_get(const char *url, const char *dest)
{
    if (download_external(url, dest) == 0)
        return 0;
    info("external download commands failed or unavailable; "
         "trying built-in HTTP downloader");
    return download_http_get_builtin(url, dest);
}

static int download_boot_files(const char *boot_dir)
{
    static const struct {
        const char *name;
        const char *remote;
    } files[] = {
        /* pcbios: x86 only. There is no x86-64 pcbios build to download. */
        { "ipxe-i386-pcbios.kpxe", "/i386-pcbios/undionly.kpxe" },
        { "ipxe-x86_64.efi",       "/x86_64-efi/ipxe.efi" },
        { "ipxe-i386.efi",         "/i386-efi/ipxe.efi" },
    };
    size_t i;
    int failed = 0;
    size_t blen = strlen(cfg.base_url);

    while (blen > 7 && cfg.base_url[blen - 1] == '/')
        cfg.base_url[--blen] = '\0';

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char dest[PATH_MAX], url[1024];
        struct stat st;

        if (snprintf(dest, sizeof(dest), "%s/%s", boot_dir,
                     files[i].name) >= (int)sizeof(dest)) {
            mwarn(LOG_BOOT, "boot file path too long: %s", files[i].name);
            failed++;
            continue;
        }
        if (stat(dest, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            minfo(LOG_BOOT, "%s exists, not downloading", files[i].name);
            continue;
        }
        snprintf(url, sizeof(url), "%s%s", cfg.base_url, files[i].remote);
        mnotice(LOG_BOOT, "downloading %s", url);
        if (download_http_get(url, dest) < 0) {
            mwarn(LOG_BOOT,
                  "failed to download %s (place the file manually in %s)",
                  files[i].name, boot_dir);
            failed++;
        } else {
            mnotice(LOG_BOOT, "saved %s", files[i].name);
        }
    }
    if (failed)
        mwarn(LOG_BOOT,
              "%d iPXE boot file(s) missing or failed to download", failed);
    return 0;
}

static int prepare_root_path(const char *configured, const char *fallback,
                             char *out, const char *label)
{
    char path[PATH_MAX], real[PATH_MAX];
    const char *src = (configured && *configured) ? configured : fallback;

    if (make_absolute(src, path, sizeof(path)) < 0) {
        error_msg("invalid %s path '%s'", label, src);
        return -1;
    }
    if (mkdir_p(path, 0755) < 0) {
        error_msg("cannot create %s %s: %s", label, path, strerror(errno));
        return -1;
    }
    if (!realpath(path, real)) {
        error_msg("cannot resolve %s %s: %s", label, path, strerror(errno));
        return -1;
    }
    if (copy_string(out, PATH_MAX, real) < 0) {
        error_msg("%s path is too long", label);
        return -1;
    }
    return 0;
}

static int ensure_os_dir(const char *root)
{
    char os[PATH_MAX];

    if (snprintf(os, sizeof(os), "%s/os", root) >= (int)sizeof(os)) {
        error_msg("boot directory path is too long");
        return -1;
    }
    if (mkdir(os, 0755) < 0 && errno != EEXIST) {
        error_msg("cannot create %s: %s", os, strerror(errno));
        return -1;
    }
    return 0;
}

/*
 * Resolve and create the roots.  tftp-root/http-root default to boot-dir
 * when empty.  Relative paths are resolved against the current directory;
 * absolute paths are used unchanged.  Auto-generated files (iPXE binaries
 * and autoexec.ipxe) live in the TFTP root when TFTP is enabled, otherwise
 * in the HTTP root, otherwise in boot-dir (DHCP-only operation).
 */
static int prepare_boot_directories(void)
{
    char boot_abs[PATH_MAX];

    if (make_absolute(cfg.boot_dir, boot_abs, sizeof(boot_abs)) < 0) {
        error_msg("invalid boot-dir path '%s'", cfg.boot_dir);
        return -1;
    }

    if (cfg.tftp) {
        if (prepare_root_path(cfg.tftp_root, boot_abs, res.tftp_root,
                              "tftp-root") < 0)
            return -1;
    } else {
        res.tftp_root[0] = '\0';
    }

    if (cfg.http) {
        if (prepare_root_path(cfg.http_root, boot_abs, res.http_root,
                              "http-root") < 0)
            return -1;
    } else {
        res.http_root[0] = '\0';
    }

    if (cfg.tftp) {
        copy_string(res.boot_dir, sizeof(res.boot_dir), res.tftp_root);
    } else if (cfg.http) {
        copy_string(res.boot_dir, sizeof(res.boot_dir), res.http_root);
    } else if (prepare_root_path(cfg.boot_dir, boot_abs, res.boot_dir,
                                 "boot-dir") < 0) {
        return -1;
    }

    if (ensure_os_dir(res.boot_dir) < 0)
        return -1;
    if (cfg.tftp && strcmp(res.tftp_root, res.boot_dir) != 0 &&
        ensure_os_dir(res.tftp_root) < 0)
        return -1;
    if (cfg.http && strcmp(res.http_root, res.boot_dir) != 0 &&
        ensure_os_dir(res.http_root) < 0)
        return -1;

    if (snprintf(res.os_dir, sizeof(res.os_dir), "%s/os", res.boot_dir) >=
            (int)sizeof(res.os_dir) ||
        snprintf(res.autoexec_path, sizeof(res.autoexec_path),
                 "%s/autoexec.ipxe", res.boot_dir) >=
            (int)sizeof(res.autoexec_path)) {
        error_msg("boot directory path is too long");
        return -1;
    }
    return 0;
}

static int prepare_boot_files(void)
{
    char autoexec[PATH_MAX];
    int fd;

    mnotice(LOG_BOOT, "----- boot files -----");
    copy_string(autoexec, sizeof(autoexec), res.autoexec_path);
    fd = open(autoexec, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd >= 0) {
        (void)fchmod(fd, 0644);
        if (write_all_fd(fd, default_autoexec, strlen(default_autoexec)) < 0) {
            error_msg("cannot write %s: %s", autoexec, strerror(errno));
            close(fd);
            unlink(autoexec);
            return -1;
        }
        close(fd);
        mnotice(LOG_BOOT, "created default autoexec.ipxe");
    } else if (errno == EEXIST) {
        minfo(LOG_BOOT, "autoexec.ipxe exists, not overwriting");
    } else {
        error_msg("cannot create %s: %s", autoexec, strerror(errno));
        return -1;
    }

    if (cfg.download)
        download_boot_files(res.boot_dir);
    else
        minfo(LOG_BOOT, "automatic iPXE download is disabled");
    return 0;
}

/* ------------------------------------------------------------------ */
/* dnsmasq argument construction                                       */
/* ------------------------------------------------------------------ */

static void argf(struct dnsmasq_args *a, const char *fmt, ...)
{
    va_list ap, ap2;
    int n;
    char *s;

    if (a->n >= MAX_DNSMASQ_ARGS - 1) {
        error_msg("too many dnsmasq arguments");
        exit(2);
    }
    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        error_msg("cannot format dnsmasq argument");
        exit(2);
    }
    s = malloc((size_t)n + 1);
    if (!s) {
        va_end(ap2);
        error_msg("out of memory");
        exit(2);
    }
    vsnprintf(s, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    a->v[a->n++] = s;
}

static void build_dnsmasq_args(struct dnsmasq_args *a)
{
    memset(a, 0, sizeof(*a));
    argf(a, "pocketpxe");
    argf(a, "-k"); /* stay in the foreground; this launcher supervises both */
    argf(a, "--conf-file=/dev/null");
    if (res.dns_service_active) {
        int i;

        argf(a, "--port=53");
        argf(a, "--no-resolv");
        for (i = 0; i < res.dns_upstream_count; i++) {
            char ip[INET_ADDRSTRLEN];

            format_ipv4(res.dns_upstream[i], ip, sizeof(ip));
            argf(a, "--server=%s", ip);
        }
    } else {
        argf(a, "--port=0");
    }
    argf(a, "--log-facility=-");
    argf(a, "--pid-file=%s", res.pid_file);
    if (cfg.dhcp) {
        argf(a, "--interface=%s", res.iface_name);
        argf(a, "--bind-interfaces");
        argf(a, "--log-dhcp");
        /* Virtual bridges and transparent proxies can make every address
           appear occupied to dnsmasq's ICMP pre-check.  PXE pools are
           normally controlled, so disable the check by default. */
        argf(a, "--no-ping");
        argf(a, "--dhcp-leasefile=%s", res.lease_file);
        argf(a, "--dhcp-range=%s", res.range_arg);
        if (strcasecmp(cfg.dhcp_mode, "server") == 0) {
            argf(a, "--dhcp-authoritative");
            argf(a, "--dhcp-option=3,%s", res.gateway_str);
            argf(a, "--dhcp-option=6,%s", res.dns_str);
        }
        /* Explicit TFTP server name; some PXE clients prefer it over siaddr. */
        argf(a, "--dhcp-option=66,%s", res.server_str);
        argf(a, "--dhcp-match=set:bios,option:client-arch,0");
        argf(a, "--dhcp-match=set:efi32,option:client-arch,6");
        argf(a, "--dhcp-match=set:efi64,option:client-arch,7");
        argf(a, "--dhcp-match=set:efi64,option:client-arch,9");
        argf(a, "--dhcp-match=set:ipxe,175");
        argf(a, "--dhcp-userclass=set:ipxe,iPXE");
        argf(a, "--dhcp-boot=tag:bios,tag:!ipxe,ipxe-i386-pcbios.kpxe,,%s",
             res.server_str);
        argf(a, "--dhcp-boot=tag:efi64,tag:!ipxe,ipxe-x86_64.efi,,%s",
             res.server_str);
        argf(a, "--dhcp-boot=tag:efi32,tag:!ipxe,ipxe-i386.efi,,%s",
             res.server_str);
        argf(a, "--dhcp-boot=tag:!ipxe,tag:!efi64,tag:!efi32,"
                "ipxe-i386-pcbios.kpxe,,%s", res.server_str);
        argf(a, "--dhcp-boot=tag:ipxe,%s,,%s",
             cfg.ipxe_boot_url[0] ? cfg.ipxe_boot_url : "autoexec.ipxe",
             res.server_str);
        argf(a, "--pxe-service=tag:!ipxe,x86PC,\"iPXE network boot\","
                "ipxe-i386-pcbios.kpxe,%s", res.server_str);
        argf(a, "--pxe-service=tag:!ipxe,BC_EFI,\"iPXE network boot\","
                "ipxe-x86_64.efi,%s", res.server_str);
        argf(a, "--pxe-service=tag:!ipxe,x86-64_EFI,\"iPXE network boot\","
                "ipxe-x86_64.efi,%s", res.server_str);
        argf(a, "--pxe-service=tag:!ipxe,IA32_EFI,\"iPXE network boot\","
                "ipxe-i386.efi,%s", res.server_str);
    }
    if (cfg.tftp) {
        argf(a, "--enable-tftp");
        argf(a, "--tftp-root=%s", res.tftp_root);
    }
    if (geteuid() == 0)
        argf(a, "--user=root");
    a->v[a->n] = NULL;
}

static void print_summary(const struct dnsmasq_args *a)
{
    mnotice(LOG_CORE,
            "================ PocketPXE %s ================",
            POCKETPXE_VERSION);
    mnotice(LOG_CORE, "interface: %s  server: %s/%s  network: %s",
            res.iface_name, res.server_str, res.mask_str, res.network_str);
    if (cfg.dhcp) {
        mnotice(LOG_DHCP, "%s (%s)", cfg.dhcp_mode, res.range_arg);
        if (strcasecmp(cfg.dhcp_mode, "server") == 0)
            mnotice(LOG_DHCP, "gateway: %s  dns: %s",
                    res.gateway_str, res.dns_str);
        if (strcasecmp(cfg.dhcp_mode, "server") == 0) {
            if (res.dns_service_warn)
                mwarn(LOG_DNS, "%s", res.dns_service_detail);
            else
                mnotice(LOG_DNS, "%s", res.dns_service_detail);
            if (cfg.nat) {
                if (res.nat_egress[0])
                    mnotice(LOG_NAT,
                            "egress: %s (%s)  ip-forward: %s",
                            res.nat_egress,
                            cfg.nat_interface[0] ? "configured" : "system",
                            yes_no(cfg.ip_forward));
                else
                    mwarn(LOG_NAT,
                          "egress not found; NAT rules will be skipped "
                          "(use --nat-interface)");
            } else {
                mnotice(LOG_NAT, "disabled by config  ip-forward: %s",
                        yes_no(cfg.ip_forward));
            }
        }
    } else {
        mnotice(LOG_DHCP, "disabled");
    }
    if (cfg.tftp)
        mnotice(LOG_TFTP, "%s", res.tftp_root);
    else
        mnotice(LOG_TFTP, "disabled");
    if (cfg.http)
        mnotice(LOG_HTTP, "http://%s:%d/ (root %s, bind %s)",
                res.server_str, cfg.http_port, res.http_root,
                res.http_bind_str);
    else
        mnotice(LOG_HTTP, "disabled");
    mnotice(LOG_CORE, "boot assets: %s", res.boot_dir);
    if (route_note[0])
        mwarn(LOG_CORE, "%s", route_note);
    if (gateway_note[0])
        mnotice(LOG_DHCP, "note: %s", gateway_note);
    if (cfg.dhcp && !cfg.tftp)
        mwarn(LOG_TFTP, "TFTP is disabled; PXE/iPXE clients will not be "
              "able to download boot files");
    if (mode_prepare || mode_check) {
        if (cfg.dhcp || cfg.tftp) {
            int i;
            mnotice(LOG_CORE, "----- dnsmasq options -----");
            for (i = 1; i < a->n; i++) {
                int module = LOG_CORE;
                if (strstr(a->v[i], "--dhcp") ||
                    strstr(a->v[i], "--pxe-service"))
                    module = LOG_DHCP;
                else if (strstr(a->v[i], "tftp"))
                    module = LOG_TFTP;
                else if (strstr(a->v[i], "--port=53") ||
                         strstr(a->v[i], "--server=") ||
                         strstr(a->v[i], "--no-resolv"))
                    module = LOG_DNS;
                mnotice(module, "  %s", a->v[i]);
            }
        } else {
            mnotice(LOG_CORE, "dnsmasq not needed (DHCP and TFTP disabled)");
        }
    }
}

/* ------------------------------------------------------------------ */
/* HTTP + dnsmasq startup                                              */
/* ------------------------------------------------------------------ */

static int start_http_server(void)
{
    pid_t pid;
    int status;

    pid = fork();
    if (pid < 0) {
        merror(LOG_HTTP, "fork for HTTP server failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        char *argv[12];
        int argc = 0;
        char portstr[16];
        pid_t parent = getppid();

        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(0);

        snprintf(portstr, sizeof(portstr), "%d", cfg.http_port);
        argv[argc++] = (char *)"minihttpd";
        argv[argc++] = (char *)"-p";
        argv[argc++] = portstr;
        argv[argc++] = (char *)"-r";
        argv[argc++] = res.http_root;
        argv[argc++] = (char *)"-b";
        argv[argc++] = res.http_bind_str;
        if (quiet_mode)
            argv[argc++] = (char *)"-q";
        argv[argc] = NULL;
        _exit(minihttpd_main(argc, argv));
    }

    /* Give the child a moment to bind the socket; report obvious failures. */
    usleep(200000);
    if (waitpid(pid, &status, WNOHANG) == pid) {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            merror(LOG_HTTP, "HTTP server exited immediately");
        else
            merror(LOG_HTTP,
                   "HTTP server failed to start (port %d in use or "
                   "bind address %s unavailable?)",
                   cfg.http_port, res.http_bind_str);
        return -1;
    }
    http_child_pid = pid;
    atexit(stop_http_child);
    return 0;
}

static void stop_http_child(void)
{
    int status;
    pid_t r;

    if (http_child_pid <= 0)
        return;
    r = waitpid(http_child_pid, &status, WNOHANG);
    if (r == 0) {
        kill(http_child_pid, SIGKILL);
        while (waitpid(http_child_pid, &status, 0) < 0 && errno == EINTR)
            ;
    }
    http_child_pid = -1;
}

static int daemonize_self(const char *log_path)
{
    int logfd, nullfd;
    pid_t pid;

    logfd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (logfd < 0) {
        error_msg("cannot open log file %s: %s", log_path, strerror(errno));
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        error_msg("fork failed: %s", strerror(errno));
        close(logfd);
        return -1;
    }
    if (pid > 0) {
        close(logfd);
        printf("[core] daemon started (pid %ld), log: %s\n",
               (long)pid, log_path);
        fflush(stdout);
        return 1;
    }

    if (setsid() < 0) {
        error_msg("setsid failed: %s", strerror(errno));
        close(logfd);
        return -1;
    }
    nullfd = open("/dev/null", O_RDONLY);
    if (nullfd >= 0) {
        dup2(nullfd, STDIN_FILENO);
        if (nullfd > STDERR_FILENO)
            close(nullfd);
    }
    if (dup2(logfd, STDOUT_FILENO) < 0 ||
        dup2(logfd, STDERR_FILENO) < 0) {
        error_msg("cannot redirect stdio to log: %s", strerror(errno));
        close(logfd);
        return -1;
    }
    if (logfd > STDERR_FILENO)
        close(logfd);
    /* The log file should not contain ANSI escapes. */
    log_disable_colors();
    if (chdir("/") < 0) {
        /* Not fatal. */
    }
    return 0;
}

static void sigint_helper_handler(int sig)
{
    (void)sig;
    sigint_helper_flag = 1;
}

static int run_server(struct dnsmasq_args *args)
{
    int dnsmasq_on = cfg.dhcp || cfg.tftp;
    int http_ok = 0;

    mnotice(LOG_CORE, "----- starting services -----");

    /*
     * dnsmasq only treats SIGINT as a shutdown request in debug mode; in
     * normal foreground mode it turns SIGINT into an internal event, so
     * Ctrl-C would otherwise appear to do nothing.  Keep a tiny helper in
     * the same process group which translates SIGINT into SIGTERM.
     */
    if (dnsmasq_on) {
        pid_t helper = fork();

        if (helper < 0) {
            error_msg("cannot start SIGINT helper: %s", strerror(errno));
            return 1;
        }
        if (helper == 0) {
            struct sigaction sa;
            pid_t parent = getppid();

            prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (getppid() != parent)
                _exit(0);
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = sigint_helper_handler;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGINT, &sa, NULL);
            signal(SIGTERM, SIG_IGN);
            signal(SIGHUP, SIG_IGN);
            while (!sigint_helper_flag)
                pause();
            kill(parent, SIGTERM);
            _exit(0);
        }
    }

    if (cfg.http) {
        if (start_http_server() == 0)
            http_ok = 1;
        else if (!dnsmasq_on)
            return 1;
        else
            mwarn(LOG_HTTP,
                  "HTTP server failed to start; continuing with DHCP/TFTP");
    }

    if (dnsmasq_on) {
        int rc;

        if (setup_forwarding_and_nat() < 0)
            mwarn(LOG_NAT, "network forwarding/NAT setup failed");

        /*
         * Rewrite dnsmasq's stderr log prefixes so DHCP/TFTP lines match
         * the launcher's [dhcp]/[tftp] style.  The relay child exits when
         * this process closes the pipe.
         */
        if (start_dnsmasq_log_filter() < 0)
            warn("cannot start dnsmasq log filter; keeping raw log prefixes");
        rc = dnsmasq_main(args->n, args->v);
        notice("dnsmasq services (dhcp=%s tftp=%s) exited with status %d",
               cfg.dhcp ? "on" : "off", cfg.tftp ? "on" : "off", rc);
        stop_http_child();
        return rc;
    }

    if (cfg.http && http_ok) {
        int status;

        mnotice(LOG_HTTP, "HTTP-only mode (DHCP and TFTP disabled)");
        while (waitpid(http_child_pid, &status, 0) < 0 && errno == EINTR)
            ;
        http_child_pid = -1;
        if (WIFEXITED(status))
            return WEXITSTATUS(status);
        return 1;
    }

    return 1;
}

static const char *yes_no(int value)
{
    return value ? "yes" : "no";
}

static int write_generated_config(const char *path)
{
    int to_stdout = (strcmp(path, "-") == 0);
    int fd = -1;
    FILE *out = stdout;
    char gw[INET_ADDRSTRLEN], dns[INET_ADDRSTRLEN];
    int rc = 0;

    if (cfg.gateway[0])
        copy_string(gw, sizeof(gw), cfg.gateway);
    else if (res.upstream_gateway != 0)
        copy_string(gw, sizeof(gw), res.upstream_gateway_str);
    else
        copy_string(gw, sizeof(gw), "auto");

    if (cfg.dns[0])
        copy_string(dns, sizeof(dns), cfg.dns);
    else if (res.upstream_gateway != 0)
        copy_string(dns, sizeof(dns), res.upstream_gateway_str);
    else
        copy_string(dns, sizeof(dns), "auto");

    if (!to_stdout) {
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            error_msg("cannot create config %s: %s", path, strerror(errno));
            return -1;
        }
        (void)fchmod(fd, 0644);
        out = fdopen(fd, "w");
        if (!out) {
            error_msg("cannot open config stream %s: %s", path, strerror(errno));
            close(fd);
            unlink(path);
            return -1;
        }
    }

    fprintf(out, "# Generated by PocketPXE %s --gen-config\n",
            POCKETPXE_VERSION);
    fprintf(out, "# detected: interface=%s server=%s/%s network=%s\n",
            res.iface_name, res.server_str, res.mask_str, res.network_str);
    fprintf(out, "# Relative paths are resolved against the current directory;\n");
    fprintf(out, "# absolute paths are used as-is.\n");
    fprintf(out, "interface=%s\n", res.iface_name);
    fprintf(out, "server-ip=%s\n", res.server_str);
    fprintf(out, "gateway=%s\n", gw);
    fprintf(out, "dns=%s\n", dns);
    fprintf(out, "dns-service=%s\n", cfg.dns_service);
    fprintf(out, "dns-upstream=%s\n", cfg.dns_upstream);
    fprintf(out, "dhcp=%s\n", yes_no(cfg.dhcp));
    fprintf(out, "tftp=%s\n", yes_no(cfg.tftp));
    fprintf(out, "http=%s\n", yes_no(cfg.http));
    fprintf(out, "dhcp-mode=%s\n", cfg.dhcp_mode);
    fprintf(out, "dhcp-range=%s\n", cfg.dhcp_range);
    fprintf(out, "lease-time=%s\n", cfg.lease_time);
    fprintf(out, "http-port=%d\n", cfg.http_port);
    fprintf(out, "http-bind=%s",
            cfg.http_bind[0] ? cfg.http_bind : "auto");
    fprintf(out, "\n");
    fprintf(out, "# tftp-root/http-root: empty means boot-dir\n");
    fprintf(out, "boot-dir=%s\n", cfg.boot_dir);
    fprintf(out, "tftp-root=%s\n", cfg.tftp_root);
    fprintf(out, "http-root=%s\n", cfg.http_root);
    fprintf(out, "download=%s\n", yes_no(cfg.download));
    fprintf(out, "ipxe-base-url=%s\n", cfg.base_url);
    fprintf(out, "ipxe-boot-url=%s\n", cfg.ipxe_boot_url);
    fprintf(out, "lease-file=%s\n", cfg.lease_file);
    fprintf(out, "pid-file=%s\n", cfg.pid_file);
    fprintf(out, "log-file=%s\n", cfg.log_file);
    fprintf(out, "ip-forward=%s\n", yes_no(cfg.ip_forward));
    fprintf(out, "nat=%s\n", yes_no(cfg.nat));
    fprintf(out, "nat-interface=%s",
            cfg.nat_interface[0] ? cfg.nat_interface : "auto");
    fprintf(out, "\n");
    fprintf(out, "daemon=%s\n", yes_no(cfg.daemon));
    fprintf(out, "quiet=%s\n", yes_no(cfg.quiet));

    if (fflush(out) != 0 || ferror(out))
        rc = -1;
    if (!to_stdout) {
        if (fclose(out) != 0)
            rc = -1;
        out = NULL;
        if (rc < 0)
            unlink(path);
    }
    if (rc < 0) {
        error_msg("failed to write config %s", path);
        return -1;
    }
    if (!to_stdout)
        notice("generated config: %s (interface %s, server %s)",
               path, res.iface_name, res.server_str);
    return 0;
}

int main(int argc, char **argv)
{
    const char *config_path = NULL;
    struct dnsmasq_args args;
    int i, rc;

    reset_signal_state();

    config_defaults();
    if (parse_cli(argc, argv, &config_path) < 0)
        return 1;

    if (config_path) {
        if (load_config_file(config_path) < 0)
            return 1;
    } else if (!gen_config_mode &&
               access("pocketpxe.conf", F_OK) == 0) {
        if (load_config_file("pocketpxe.conf") < 0)
            return 1;
    }

    for (i = 0; i < n_cli_opts; i++) {
        if (apply_kv("command line", 0, cli_opts[i].key,
                     cli_opts[i].val) < 0)
            return 1;
    }
    quiet_mode = cfg.quiet;

    if (!gen_config_mode && !cfg.dhcp && !cfg.tftp && !cfg.http) {
        error_msg("no services enabled (dhcp, tftp and http are all disabled)");
        return 1;
    }
    if (resolve_configuration() < 0)
        return 1;
    if (cfg.dhcp && resolve_dhcp_range() < 0)
        return 1;
    if (resolve_network_services() < 0)
        return 1;

    if (gen_config_mode)
        return write_generated_config(gen_config_path) < 0 ? 1 : 0;

    if (prepare_boot_directories() < 0)
        return 1;

    build_dnsmasq_args(&args);
    print_summary(&args);
    if (prepare_boot_files() < 0)
        return 1;

    if (mode_prepare)
        return 0;

    if (mode_check) {
        if (!cfg.dhcp && !cfg.tftp) {
            notice("DHCP and TFTP are disabled; nothing for dnsmasq to validate");
            return 0;
        }
        argf(&args, "--test");
        rc = dnsmasq_main(args.n, args.v);
        return rc;
    }

    if (cfg.daemon) {
        rc = daemonize_self(res.log_file);
        if (rc < 0)
            return 1;
        if (rc > 0)
            return 0;
        notice("running in background, log file %s", res.log_file);
    }

    return run_server(&args);
}

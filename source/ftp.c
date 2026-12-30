/*
 * GodModeWii FTP server.
 *
 * Inspired by ftpii (Joseph Jordan and contributors), rewritten around a
 * single-threaded, non-blocking state machine with a lot of guard rails:
 *
 *  - no user name or password: any USER / PASS is accepted (clients still send
 *    them), the LAN-only check below is the gate
 *  - only private-network / link-local peers are accepted
 *  - PORT / PASV data connections must come from / go to the control peer
 *    (no FTP bounce, no data-connection hijacking)
 *  - every path is canonicalised inside a virtual root ("/sd", "/usb1",
 *    "/nand", ...) so nothing can escape or reach an unmounted device
 *  - read-only by default; SEEPROM and Disc are always read-only
 *  - NAND writes need the Konami code, typed on the console itself
 *  - uploads go to a temporary file and replace the target only when they
 *    finished, so a dropped connection never leaves a half-written file
 *  - bounded command lines, session count, buffers and timeouts
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include <stdarg.h>
#include <malloc.h>
#include <errno.h>
#include <fcntl.h>
#include <network.h>
#include <poll.h>
#include <unistd.h>
#include <ogc/lwp_watchdog.h>

#include "ftp.h"
#include "setting.h"
#include "app.h"
#include "ui.h"
#include "sfx.h"
#include "input.h"
#include "vfs.h"
#include "arcfs.h"
#include "risk.h"
#include "install.h"

#define FTP_PORT       21
#define FTP_PORT_ALT   2121
#define MAX_SESS       4
#define CMD_MAX        512
#define OUT_MAX        4096
#define IO_CHUNK       (128 * 1024) /* file I/O batch: fewer, bigger storage reads/writes */
#define LIST_CHUNK     (32 * 1024)
#define SEND_BURST     4           /* sends per pump while the socket stays writable */
#define RECV_FLUSH_MIN (32 * 1024) /* write to storage once this much has arrived */
#define CTL_IDLE_MS    (5 * 60 * 1000)
#define DATA_IDLE_MS   (30 * 1000)
#define DATA_WAIT_MS   (20 * 1000)
#define IOS_NONBLOCK   0x04

enum { T_NONE, T_ACCEPT, T_CONNECT, T_SEND_FILE, T_RECV_FILE, T_SEND_LIST, T_LINGER };
enum { OP_RETR, OP_STOR, OP_LIST, OP_NLST, OP_MLSD };

typedef struct {
    bool used, dead, quit;
    s32 ctl;
    u32 peer_ip; /* network order */
    char cmd[CMD_MAX];
    int clen;
    bool overflow;
    char out[OUT_MAX];
    int outlen;
    u64 last;
    char cwd[VFS_PATH_MAX]; /* virtual, canonical */

    s32 pasv; /* passive listener */
    bool port_set;
    struct sockaddr_in port_addr;
    u64 rest;
    bool have_rnfr;
    char rnfr[VFS_PATH_MAX]; /* real path */

    /* transfer */
    int ts, op;
    s32 ds;
    u64 t_start, t_last, t_bytes, t_total;
    char t_name[48];
    char t_real[VFS_PATH_MAX], t_tmp[VFS_PATH_MAX];
    vfs_file f;
    bool f_open;
    u8 *buf;
    u32 blen, bpos;
    bool eof;
    vfs_entry *ents;
    int nent, eidx;
    bool ro_list;
} sess_t;

static sess_t S[MAX_SESS];
static s32 listener = -1;
static int g_port;
static bool g_rw;
static int g_install;             /* FTP_INSTALL_*: unpack uploaded archives */
static char g_pend[VFS_PATH_MAX]; /* archive waiting to be installed */
static bool net_ready;
static unsigned pasv_next; /* passive ports in sequence, as ftpii does */


/* ---------------------------------------------------------------- log */

#define LOG_LINES 7
static char logbuf[LOG_LINES][72];
static int log_n;
static bool log_dirty;

static void ftp_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ftp_log(const char *fmt, ...)
{
    char *dst = logbuf[log_n % LOG_LINES];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dst, 72, fmt, ap);
    va_end(ap);
    log_n++;
    log_dirty = true;
}

static u64 now_ms(void)
{
    return ticks_to_millisecs(gettime());
}

/* ---------------------------------------------------------------- sockets */

static void set_nonblock(s32 s)
{
    net_fcntl(s, F_SETFL, IOS_NONBLOCK);
}

static bool would_block(s32 r)
{
    return r == -EAGAIN || r == -EINPROGRESS || r == -EALREADY;
}

/* IOS may refuse to close a non-blocking socket (-EAGAIN) and then keeps it allocated, so thousands of
 * PASV listeners and data connections in one client run use up the sockets. Close in blocking mode, as
 * ftpii / WiiXplorer do, and retry; a close that still fails is logged. */
static void close_blocking(s32 s)
{
    if (s < 0) return;
    net_fcntl(s, F_SETFL, 0);
    s32 r = net_close(s);
    for (int i = 0; i < 20 && r == -EAGAIN; i++) {
        usleep(2000);
        r = net_close(s);
    }
    if (r < 0) ftp_log("Socket close failed: %d", (int)r);
}

static s32 make_listener(int port)
{
    s32 s = net_socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one = 1;
    net_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_len = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = INADDR_ANY;
    if (net_bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || net_listen(s, 4) < 0) {
        close_blocking(s);
        return -1;
    }
    set_nonblock(s);
    return s;
}

/* Only RFC1918 / link-local peers may talk to the server. */
static bool lan_peer(u32 ip_net)
{
    u32 ip = ntohl(ip_net);
    u32 a = ip >> 24, b = (ip >> 16) & 0xFF;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 169 && b == 254) || a == 127;
}

/* ---------------------------------------------------------------- replies */

static void reply(sess_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void reply(sess_t *s, const char *fmt, ...)
{
    char line[VFS_PATH_MAX * 2 + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 3) n = sizeof(line) - 3;
    line[n++] = '\r';
    line[n++] = '\n';
    if (s->outlen + n > OUT_MAX) { /* client isn't reading: drop it */
        s->dead = true;
        return;
    }
    memcpy(s->out + s->outlen, line, n);
    s->outlen += n;
}

static void flush_out(sess_t *s)
{
    if (!s->outlen || s->ctl < 0) return;
    s32 n = net_send(s->ctl, s->out, s->outlen, 0);
    if (n > 0) {
        memmove(s->out, s->out + n, s->outlen - n);
        s->outlen -= n;
    } else if (n < 0 && !would_block(n)) {
        s->dead = true;
    }
}

/* ---------------------------------------------------------------- paths */

static bool bad_char(unsigned char c)
{
    return c < 0x20 || c == 0x7F || strchr("\\:*?\"<>|", c) != NULL;
}

/* Resolves `arg` against `cwd` into a canonical virtual path ("/sd/a/b"). */
static bool canon(const char *cwd, const char *arg, char *out, size_t outsz)
{
    char tmp[VFS_PATH_MAX * 2];
    if (arg[0] == '/')
        snprintf(tmp, sizeof(tmp), "%s", arg);
    else
        snprintf(tmp, sizeof(tmp), "%s/%s", cwd, arg);
    if (strlen(tmp) >= sizeof(tmp) - 1) return false;

    out[0] = '\0';
    size_t len = 0;
    const char *p = tmp;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p) break;
        size_t l = strcspn(p, "/");
        if (l == 1 && p[0] == '.') {
        } else if (l == 2 && p[0] == '.' && p[1] == '.') {
            char *slash = strrchr(out, '/');
            if (slash) {
                *slash = '\0';
                len = slash - out;
            }
        } else {
            if (l > 255 || len + l + 2 > outsz) return false;
            for (size_t i = 0; i < l; i++)
                if (bad_char((unsigned char)p[i])) return false;
            out[len++] = '/';
            memcpy(out + len, p, l);
            len += l;
            out[len] = '\0';
        }
        p += l;
    }
    if (!len) {
        out[0] = '/';
        out[1] = '\0';
    }
    return true;
}

/* Virtual -> real path. *dev = -1 for the virtual root. */
static bool to_real(const char *v, char *real, size_t sz, int *dev)
{
    if (!strcmp(v, "/")) {
        *dev = -1;
        real[0] = '\0';
        return true;
    }
    const char *name = v + 1;
    size_t nl = strcspn(name, "/");
    for (int i = 0; i < DEV_COUNT; i++) {
        size_t pl = strlen(g_devs[i].prefix) - 1; /* without ':' */
        if (nl == pl && !strncasecmp(name, g_devs[i].prefix, pl)) {
            if (!g_devs[i].mounted || arcfs_dev_pinned(i)) return false;
            *dev = i;
            const char *rest = name + nl;
            if (*rest == '/') rest++;
            int n = snprintf(real, sz, "%s/%s", g_devs[i].prefix, rest);
            return n > 0 && (size_t)n < sz;
        }
    }
    return false;
}

/* Write permission with the same rules as the file browser. */
static bool can_write(const char *real, int dev, const char **why)
{
    if (dev < 0 || vfs_is_virtual(dev) || g_devs[dev].ext) {
        *why = "Read-only location";
        return false;
    }
    if (!g_rw) {
        *why = "Server is read-only";
        return false;
    }
    if (dev == DEV_NAND) {
        /* The code is typed on the console itself; the FTP command waits. */
        ftp_log("NAND change asked: Konami code on the Wii");
        if (!risk_authorize(real, "let an FTP client modify")) {
            *why = "Not confirmed on the console";
            return false;
        }
    }
    return true;
}

static bool name_ok(int dev, const char *real)
{
    return dev != DEV_NAND || strlen(vfs_basename(real)) <= NAND_NAME_MAX;
}

/* ---------------------------------------------------------------- transfers */

static void data_close(sess_t *s)
{
    if (s->ds >= 0) {
        close_blocking(s->ds);
        s->ds = -1;
    }
}

static void pasv_close(sess_t *s)
{
    if (s->pasv >= 0) {
        close_blocking(s->pasv);
        s->pasv = -1;
    }
    s->port_set = false;
}

static void transfer_cleanup(sess_t *s, bool remove_tmp)
{
    data_close(s);
    pasv_close(s);
    if (s->f_open) {
        vfs_close(&s->f);
        s->f_open = false;
    }
    if (remove_tmp && s->op == OP_STOR && s->t_tmp[0]) vfs_remove(s->t_tmp, false);
    s->t_tmp[0] = '\0';
    free(s->buf);
    s->buf = NULL;
    free(s->ents);
    s->ents = NULL;
    s->ts = T_NONE;
}

/* Finishes the transfer and sends the final reply. */
static void transfer_end(sess_t *s, bool ok, const char *err)
{
    bool stor = s->op == OP_STOR;
    char real[VFS_PATH_MAX];
    snprintf(real, sizeof(real), "%s", s->t_real);

    if (s->f_open) {
        /* an upload isn't on the drive until the close went through */
        if (!vfs_close_checked(&s->f) && ok && stor) {
            ok = false;
            err = "452 Could not finish writing the file (drive full?)";
        }
        s->f_open = false;
    }
    data_close(s);

    if (ok && stor) {
        /* Replace the target only now that the whole upload is on disk. */
        char bak[VFS_PATH_MAX] = "";
        bool had_old = vfs_exists(real);
        bool good = true;
        if (had_old) {
            char dir[VFS_PATH_MAX];
            char name[16];
            bool free_bak = false;
            if (vfs_parent(real, dir, sizeof(dir))) {
                for (int i = 0; i < 20; i++) {
                    snprintf(name, sizeof(name), ".gmw%04x.bak", (unsigned)(rand() & 0xFFFF));
                    if (!vfs_join(bak, sizeof(bak), dir, name)) break;
                    if (!vfs_exists(bak)) {
                        free_bak = true;
                        break;
                    }
                }
            }
            good = free_bak && vfs_rename(real, bak);
        }
        if (good) {
            good = vfs_rename(s->t_tmp, real);
            if (!good && had_old)
                vfs_rename(bak, real); /* put the old file back */
            else if (good && had_old)
                vfs_remove(bak, false);
        }
        if (!good) {
            ok = false;
            err = "451 Could not finalise the upload";
        } else {
            s->t_tmp[0] = '\0';
        }
    }

    if (ok) {
        bool queue = stor && g_install && !g_pend[0] && install_is_archive_name(real);
        reply(s, queue ? "226 Transfer complete, installing..." : "226 Transfer complete");
        ftp_log("%s: done %s", stor ? "STOR" : "RETR", s->t_name);
        if (queue) snprintf(g_pend, sizeof(g_pend), "%s", real);
    } else {
        reply(s, "%s", err ? err : "426 Transfer aborted");
        ftp_log("Aborted %s: %s", s->t_name, err ? err + 4 : "aborted");
    }
    if (stor)
        for (int i = 0; i < DEV_COUNT; i++)
            vfs_update_space(i);
    transfer_cleanup(s, !ok);
}

static void begin_data(sess_t *s, int op, const char *real)
{
    s->op = op;
    s->t_start = s->t_last = now_ms();
    s->t_bytes = 0;
    s->blen = s->bpos = 0;
    s->eof = false;
    snprintf(s->t_real, sizeof(s->t_real), "%s", real);

    if (s->pasv >= 0) {
        s->ts = T_ACCEPT;
    } else if (s->port_set) {
        s->ds = net_socket(AF_INET, SOCK_STREAM, 0);
        if (s->ds < 0) {
            reply(s, "425 Can't open data connection");
            transfer_cleanup(s, true);
            return;
        }
        set_nonblock(s->ds);
        s32 r = net_connect(s->ds, (struct sockaddr *)&s->port_addr, sizeof(s->port_addr));
        if (r < 0 && !would_block(r) && r != -EISCONN) {
            reply(s, "425 Can't open data connection");
            transfer_cleanup(s, true);
            return;
        }
        s->ts = T_CONNECT;
        s->port_set = false;
    }
    reply(s, "150 Opening data connection");
}

static void start_stream(sess_t *s)
{
    s->t_last = now_ms();
    if (s->op == OP_STOR) {
        s->ts = T_RECV_FILE;
        return;
    }
    /* libogc's net_send drops the count of a partly sent slice when IOS then says EAGAIN,
     * so we'd resend those bytes; blocking sends, only once poll says writable, avoid it. */
    net_fcntl(s->ds, F_SETFL, 0);
    s->ts = s->op == OP_RETR ? T_SEND_FILE : T_SEND_LIST;
}

/* A file's date the way ls writes it: "Mar 05 14:02" within the last six months, "Mar 05  2019" before that. Files
 * that carry no date keep the old fixed one. Times are as the drive stores them (the Wii has no time zone). */
static void ls_date(time_t t, char *out, size_t n)
{
    static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    struct tm tm;
    time_t now = time(NULL);
    if (t <= 0 || !gmtime_r(&t, &tm)) {
        snprintf(out, n, "Jan 01  2000");
        return;
    }
    if (now >= 1000000000 && t <= now + 3600 && now - t < 182 * 24 * 3600)
        snprintf(out, n, "%s %02d %02d:%02d", mon[tm.tm_mon], tm.tm_mday, tm.tm_hour, tm.tm_min);
    else
        snprintf(out, n, "%s %02d  %04d", mon[tm.tm_mon], tm.tm_mday, tm.tm_year + 1900);
}

/* the YYYYMMDDHHMMSS of MLSD's modify fact and MDTM */
static void mlsx_time(time_t t, char *out, size_t n)
{
    struct tm tm;
    if (t <= 0 || !gmtime_r(&t, &tm)) {
        snprintf(out, n, "20000101000000");
        return;
    }
    snprintf(out, n, "%04d%02d%02d%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
             tm.tm_sec);
}

static int fill_list(sess_t *s)
{
    s->blen = s->bpos = 0;
    while (s->eidx < s->nent && s->blen + 400 < LIST_CHUNK) {
        vfs_entry *e = &s->ents[s->eidx++];
        char *dst = (char *)s->buf + s->blen;
        int n;
        if (s->op == OP_NLST)
            n = snprintf(dst, 400, "%s\r\n", e->name);
        else if (s->op == OP_MLSD) {
            char ts[16];
            mlsx_time(e->mtime, ts, sizeof(ts));
            n = snprintf(dst, 400, "type=%s;size=%llu;modify=%s;perm=%s; %s\r\n", e->is_dir ? "dir" : "file",
                         (unsigned long long)e->size, ts,
                         e->is_dir ? (s->ro_list ? "el" : "cdeflmp") : (s->ro_list ? "r" : "radfw"), e->name);
        } else {
            char ds[16];
            ls_date(e->mtime, ds, sizeof(ds));
            n = snprintf(dst, 400, "%s 1 wii wii %llu %s %s\r\n",
                         e->is_dir ? (s->ro_list ? "dr-xr-xr-x" : "drwxr-xr-x")
                                   : (s->ro_list ? "-r--r--r--" : "-rw-r--r--"),
                         (unsigned long long)e->size, ds, e->name);
        }
        if (n > 0) s->blen += n > 399 ? 399 : n;
    }
    return s->blen;
}

#define LINGER_MS 3000

static void start_linger(sess_t *s, u64 t)
{
    set_nonblock(s->ds);
    net_shutdown(s->ds, 1); /* send FIN after the data, keep reading */
    s->t_last = t;
    s->ts = T_LINGER;
}

/* Returns true if it made progress. */
static bool pump_transfer(sess_t *s)
{
    u64 t = now_ms();
    switch (s->ts) {
    case T_ACCEPT: {
        struct sockaddr_in a;
        socklen_t al = sizeof(a);
        memset(&a, 0, sizeof(a));
        s32 c = net_accept(s->pasv, (struct sockaddr *)&a, &al);
        if (c >= 0) {
            if (a.sin_addr.s_addr != s->peer_ip) { /* not our client */
                close_blocking(c);
                ftp_log("Rejected foreign data connection");
                return true;
            }
            set_nonblock(c);
            s->ds = c;
            close_blocking(s->pasv);
            s->pasv = -1;
            start_stream(s);
            return true;
        }
        if (!would_block(c) || t - s->t_start > DATA_WAIT_MS) transfer_end(s, false, "425 Can't open data connection");
        return false;
    }
    case T_CONNECT: {
        struct pollsd sd = {s->ds, POLLOUT, 0};
        s32 r = net_poll(&sd, 1, 0);
        if (r > 0 && (sd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            transfer_end(s, false, "425 Can't open data connection");
            return true;
        }
        if (r > 0 && (sd.revents & POLLOUT)) {
            start_stream(s);
            return true;
        }
        if (t - s->t_start > DATA_WAIT_MS) transfer_end(s, false, "425 Can't open data connection");
        return false;
    }
    case T_SEND_FILE:
    case T_SEND_LIST: {
        if (s->bpos == s->blen) {
            if (s->ts == T_SEND_FILE) {
                s32 n = vfs_read(&s->f, s->buf, IO_CHUNK);
                if (n < 0) {
                    transfer_end(s, false, "451 Read error");
                    return true;
                }
                if (n == 0) {
                    start_linger(s, t);
                    return true;
                }
                s->blen = n;
                s->bpos = 0;
            } else if (fill_list(s) == 0) {
                start_linger(s, t);
                return true;
            }
        }
        /* Several sends per pump while poll keeps saying writable: one pass of the
         * main loop per 8 KiB slice was the cap on throughput. */
        for (int k = 0; k < SEND_BURST && s->bpos < s->blen; k++) {
            struct pollsd sd = {s->ds, POLLOUT, 0};
            if (net_poll(&sd, 1, 0) <= 0 || !(sd.revents & (POLLOUT | POLLERR | POLLHUP))) {
                if (k == 0) {
                    if (t - s->t_last > DATA_IDLE_MS) transfer_end(s, false, "426 Data connection timed out");
                    return false;
                }
                return true;
            }
            u32 want = s->blen - s->bpos;
            if (want > 8192) want = 8192;
            s32 n = net_send(s->ds, s->buf + s->bpos, want, 0);
            if (n <= 0) {
                transfer_end(s, false, "426 Connection closed");
                return true;
            }
            s->bpos += n;
            s->t_bytes += n;
            s->t_last = t;
        }
        return true;
    }
    case T_LINGER: {
        /* Everything is sent and our side is shut down: wait for the client to
         * read it and close, so the data is never cut off by an early close. */
        u8 tmp[64];
        s32 n = net_recv(s->ds, tmp, sizeof(tmp), 0);
        if (n > 0) return true;
        if (n == 0 || !would_block(n) || t - s->t_last > LINGER_MS) {
            transfer_end(s, true, NULL);
            return true;
        }
        return false;
    }
    case T_RECV_FILE: {
        /* Drain the socket into the big buffer first and write to storage in large
         * batches, so the (slow) storage calls are few and the socket buffer is
         * emptied between them. */
        bool got = false, eof = false;
        while (s->blen < IO_CHUNK) {
            s32 n = net_recv(s->ds, s->buf + s->blen, IO_CHUNK - s->blen, 0);
            if (n > 0) {
                s->blen += n;
                got = true;
                continue;
            }
            if (n == 0) {
                eof = true;
                break;
            }
            if (!would_block(n)) {
                transfer_end(s, false, "426 Connection error");
                return true;
            }
            break;
        }
        if (s->blen && (s->blen >= RECV_FLUSH_MIN || eof || !got)) {
            if (vfs_write(&s->f, s->buf, s->blen) != (s32)s->blen) {
                transfer_end(s, false, "552 Write failed (disk full?)");
                return true;
            }
            s->t_bytes += s->blen;
            s->blen = 0;
            s->t_last = t;
            got = true;
        }
        if (eof) {
            transfer_end(s, true, NULL);
            return true;
        }
        if (got) return true;
        if (t - s->t_last > DATA_IDLE_MS) transfer_end(s, false, "426 Data connection timed out");
        return false;
    }
    }
    return false;
}

/* ---------------------------------------------------------------- commands */

static void do_list(sess_t *s, int op, const char *arg)
{
    while (*arg == '-') { /* ignore ls style flags */
        while (*arg && *arg != ' ')
            arg++;
        while (*arg == ' ')
            arg++;
    }
    char v[VFS_PATH_MAX], real[VFS_PATH_MAX];
    int dev;
    if (!canon(s->cwd, *arg ? arg : ".", v, sizeof(v)) || !to_real(v, real, sizeof(real), &dev)) {
        reply(s, "550 No such directory");
        return;
    }
    if (s->ts != T_NONE) {
        reply(s, "425 A transfer is already running");
        return;
    }
    if (s->pasv < 0 && !s->port_set) {
        reply(s, "425 Use PASV or PORT first");
        return;
    }

    vfs_entry *ents = NULL;
    int n = 0;
    if (dev < 0) {
        ents = calloc(DEV_COUNT, sizeof(vfs_entry));
        if (!ents) {
            reply(s, "451 Out of memory");
            return;
        }
        for (int i = 0; i < DEV_COUNT; i++)
            if (g_devs[i].mounted && !arcfs_dev_pinned(i)) {
                snprintf(ents[n].name, sizeof(ents[n].name), "%s", g_devs[i].prefix);
                ents[n].name[strlen(ents[n].name) - 1] = '\0'; /* "sd:" -> "sd" */
                ents[n].is_dir = true;
                n++;
            }
        s->ro_list = false;
    } else {
        bool is_dir;
        u64 size;
        if (!vfs_stat(real, &is_dir, &size)) {
            reply(s, "550 No such file or directory");
            return;
        }
        if (is_dir) {
            if (!vfs_list_visible(real, &ents, &n)) {
                reply(s, "550 Can't read directory");
                return;
            }
        } else {
            ents = calloc(1, sizeof(vfs_entry));
            if (!ents) {
                reply(s, "451 Out of memory");
                return;
            }
            snprintf(ents[0].name, sizeof(ents[0].name), "%s", vfs_basename(real));
            ents[0].size = size;
            n = 1;
        }
        s->ro_list = vfs_is_virtual(dev) || g_devs[dev].ext || !g_rw || (dev == DEV_NAND && !risk_unlocked());
    }

    s->buf = malloc(LIST_CHUNK);
    if (!s->buf) {
        free(ents);
        reply(s, "451 Out of memory");
        return;
    }

    s->ents = ents;
    s->nent = n;
    s->eidx = 0;
    snprintf(s->t_name, sizeof(s->t_name), "%.*s", (int)sizeof(s->t_name) - 1, v);
    ftp_log("listing %s: %d entries", v, n);
    begin_data(s, op, real);
}

static void do_retr(sess_t *s, const char *arg)
{
    char v[VFS_PATH_MAX], real[VFS_PATH_MAX];
    int dev;
    u64 rest = s->rest; /* REST only ever applies to this one RETR, even if it fails */
    s->rest = 0;
    if (!*arg || !canon(s->cwd, arg, v, sizeof(v)) || !to_real(v, real, sizeof(real), &dev) || dev < 0) {
        reply(s, "550 No such file");
        return;
    }

    bool is_dir;
    u64 size;
    if (!vfs_stat(real, &is_dir, &size) || is_dir) {
        reply(s, "550 Not a file");
        return;
    }
    if (s->ts != T_NONE) {
        reply(s, "425 A transfer is already running");
        return;
    }
    if (s->pasv < 0 && !s->port_set) {
        reply(s, "425 Use PASV or PORT first");
        return;
    }

    s->buf = memalign(32, IO_CHUNK);
    if (!s->buf) {
        reply(s, "451 Out of memory");
        return;
    }
    if (!vfs_open_read(&s->f, real)) {
        free(s->buf);
        s->buf = NULL;
        reply(s, "550 Can't open file");
        return;
    }

    s->f_open = true;
    if (rest && !vfs_seek(&s->f, rest)) {
        transfer_cleanup(s, false);
        reply(s, "554 Can't seek");
        return;
    }

    s->t_total = size;
    snprintf(s->t_name, sizeof(s->t_name), "%s", vfs_basename(real));
    begin_data(s, OP_RETR, real);
}

static void do_stor(sess_t *s, const char *arg)
{
    char v[VFS_PATH_MAX], real[VFS_PATH_MAX];
    int dev;
    if (!*arg || !canon(s->cwd, arg, v, sizeof(v)) || !to_real(v, real, sizeof(real), &dev) || dev < 0) {
        reply(s, "553 Bad file name");
        return;
    }

    const char *why;
    if (s->rest) {
        reply(s, "501 Resuming uploads is not supported");
        s->rest = 0;
        return;
    }
    if (!can_write(real, dev, &why)) {
        reply(s, "550 %s", why);
        return;
    }
    if (!name_ok(dev, real)) {
        reply(s, "553 NAND file names are limited to 12 characters");
        return;
    }

    bool is_dir;
    if (vfs_stat(real, &is_dir, NULL) && is_dir) {
        reply(s, "553 A folder with that name exists");
        return;
    }

    char dir[VFS_PATH_MAX];
    if (!vfs_parent(real, dir, sizeof(dir)) || !vfs_stat(dir, &is_dir, NULL) || !is_dir) {
        reply(s, "550 Target folder doesn't exist");
        return;
    }

    if (s->ts != T_NONE) {
        reply(s, "425 A transfer is already running");
        return;
    }
    if (s->pasv < 0 && !s->port_set) {
        reply(s, "425 Use PASV or PORT first");
        return;
    }

    char name[16], tmp[VFS_PATH_MAX];
    bool free_name = false;
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof(name), ".gmw%04x.tmp", (unsigned)(rand() & 0xFFFF));
        if (!vfs_join(tmp, sizeof(tmp), dir, name)) {
            reply(s, "550 Path too long");
            return;
        }
        if (!vfs_exists(tmp)) {
            free_name = true;
            break;
        }
    }
    if (!free_name) {
        reply(s, "451 Could not pick a temporary file name");
        return;
    }
    s->buf = memalign(32, IO_CHUNK);
    if (!s->buf) {
        reply(s, "451 Out of memory");
        return;
    }
    s->op = OP_STOR;
    if (!vfs_open_write(&s->f, tmp)) {
        free(s->buf);
        s->buf = NULL;
        reply(s, "550 Can't create file");
        return;
    }
    s->f_open = true;
    snprintf(s->t_tmp, sizeof(s->t_tmp), "%s", tmp);
    snprintf(s->t_name, sizeof(s->t_name), "%s", vfs_basename(real));
    begin_data(s, OP_STOR, real);
}

static void do_pasv(sess_t *s, bool ext)
{
    if (s->ts != T_NONE) {
        reply(s, "425 A transfer is already running");
        return;
    }
    pasv_close(s);
    for (int i = 0; i < 12; i++) {
        int port = 49152 + (pasv_next++ % 16000);
        s32 l = make_listener(port);
        if (l < 0) continue;
        s->pasv = l;
        u32 ip = net_gethostip();
        if (ext)
            reply(s, "229 Entering Extended Passive Mode (|||%d|)", port);
        else
            reply(s, "227 Entering Passive Mode (%u,%u,%u,%u,%d,%d)", (ip >> 24) & 255, (ip >> 16) & 255,
                  (ip >> 8) & 255, ip & 255, port >> 8, port & 255);
        return;
    }
    reply(s, "425 Can't open passive port");
}

static void do_port(sess_t *s, const char *arg)
{
    if (s->ts != T_NONE) {
        reply(s, "425 A transfer is already running");
        return;
    }
    unsigned a[6];
    if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) != 6) {
        reply(s, "501 Bad PORT arguments");
        return;
    }
    for (int i = 0; i < 6; i++)
        if (a[i] > 255) {
            reply(s, "501 Bad PORT arguments");
            return;
        }
    u32 ip = htonl((a[0] << 24) | (a[1] << 16) | (a[2] << 8) | a[3]);
    int port = (a[4] << 8) | a[5];
    if (ip != s->peer_ip || port < 1024) { /* no FTP bounce */
        reply(s, "504 PORT must point back at you (port >= 1024)");
        return;
    }
    pasv_close(s);
    memset(&s->port_addr, 0, sizeof(s->port_addr));
    s->port_addr.sin_len = sizeof(s->port_addr);
    s->port_addr.sin_family = AF_INET;
    s->port_addr.sin_port = htons(port);
    s->port_addr.sin_addr.s_addr = ip;
    s->port_set = true;
    reply(s, "200 PORT command successful");
}

static void run_command(sess_t *s, char *line)
{
    /* clients send ABOR after Telnet "interrupt" bytes (IAC IP IAC DM) */
    while ((unsigned char)*line >= 0xF0)
        line++;
    char *arg = line;
    while (*arg && *arg != ' ') {
        *arg = toupper((unsigned char)*arg);
        arg++;
    }
    if (*arg) *arg++ = '\0';
    while (*arg == ' ')
        arg++;
    const char *cmd = line;
    s->last = now_ms();
    if (strcmp(cmd, "PASS") && strcmp(cmd, "NOOP")) ftp_log("> %s %.40s", cmd, strcmp(cmd, "USER") ? arg : "");

    if (!strcmp(cmd, "QUIT")) {
        reply(s, "221 Goodbye");
        s->quit = true;
        return;
    }

    if (!strcmp(cmd, "NOOP")) {
        reply(s, "200 OK");
        return;
    }

    if (!strcmp(cmd, "FEAT")) {
        reply(s, "211-Features:");
        reply(s, " SIZE");
        reply(s, " MDTM");
        reply(s, " REST STREAM");
        reply(s, " MLST type*;size*;modify*;perm*;");
        reply(s, " UTF8");
        reply(s, "211 End");
        return;
    }

    if (!strcmp(cmd, "AUTH") || !strcmp(cmd, "PBSZ") || !strcmp(cmd, "PROT")) {
        reply(s, "502 TLS isn't supported (plain FTP on a trusted network only)");
        return;
    }

    if (!strcmp(cmd, "SYST")) {
        reply(s, "215 UNIX Type: L8");
        return;
    }

    if (!strcmp(cmd, "OPTS")) {
        if (!strncasecmp(arg, "MLST", 4))
            reply(s, "200 MLST OPTS type;size;modify;perm;");
        else
            reply(s, "200 OK");
        return;
    }

    if (!strcmp(cmd, "USER") || !strcmp(cmd, "PASS")) {
        reply(s, "230 Logged in, no login needed. %s", g_rw ? "Read/write." : "Read-only.");
        return;
    }

    char v[VFS_PATH_MAX], real[VFS_PATH_MAX];
    int dev;
    const char *why;

    if (!strcmp(cmd, "PWD") || !strcmp(cmd, "XPWD")) {
        char q[VFS_PATH_MAX * 2];
        int k = 0;
        for (const char *c = s->cwd; *c && k < (int)sizeof(q) - 2; c++) {
            if (*c == '"') q[k++] = '"';
            q[k++] = *c;
        }
        q[k] = '\0';
        reply(s, "257 \"%s\" is the current directory", q);
        return;
    }

    if (!strcmp(cmd, "CWD") || !strcmp(cmd, "XCWD") || !strcmp(cmd, "CDUP") || !strcmp(cmd, "XCUP")) {
        bool up = !strcmp(cmd, "CDUP") || !strcmp(cmd, "XCUP");
        const char *target = up ? ".." : arg;
        if (!canon(s->cwd, target, v, sizeof(v)) || !to_real(v, real, sizeof(real), &dev)) {
            reply(s, "550 No such directory");
            return;
        }
        bool is_dir = true;
        if (dev >= 0 && !vfs_stat(real, &is_dir, NULL)) is_dir = false;
        if (!is_dir) {
            reply(s, "550 Not a directory");
            return;
        }
        snprintf(s->cwd, sizeof(s->cwd), "%s", v);
        reply(s, "250 Directory changed");
        return;
    }

    if (!strcmp(cmd, "TYPE")) {
        reply(s, "200 Type set (files are always binary)");
        return;
    }

    if (!strcmp(cmd, "MODE")) {
        reply(s, !strcasecmp(arg, "S") ? "200 Stream mode" : "504 Only stream mode");
        return;
    }

    if (!strcmp(cmd, "STRU")) {
        reply(s, !strcasecmp(arg, "F") ? "200 File structure" : "504 Only file structure");
        return;
    }

    if (!strcmp(cmd, "ALLO")) {
        reply(s, "202 Not needed");
        return;
    }

    if (!strcmp(cmd, "PASV")) {
        do_pasv(s, false);
        return;
    }

    if (!strcmp(cmd, "EPSV")) {
        do_pasv(s, true);
        return;
    }

    if (!strcmp(cmd, "PORT")) {
        do_port(s, arg);
        return;
    }

    if (!strcmp(cmd, "EPRT")) {
        reply(s, "502 Use PASV / EPSV");
        return;
    }

    if (!strcmp(cmd, "LIST")) {
        do_list(s, OP_LIST, arg);
        return;
    }

    if (!strcmp(cmd, "NLST")) {
        do_list(s, OP_NLST, arg);
        return;
    }

    if (!strcmp(cmd, "MLSD")) {
        do_list(s, OP_MLSD, arg);
        return;
    }

    if (!strcmp(cmd, "RETR")) {
        do_retr(s, arg);
        return;
    }

    if (!strcmp(cmd, "STOR")) {
        do_stor(s, arg);
        return;
    }

    if (!strcmp(cmd, "APPE")) {
        reply(s, "502 APPE isn't supported");
        return;
    }

    if (!strcmp(cmd, "REST")) {
        char *end;
        unsigned long long r = strtoull(arg, &end, 10);
        if (end == arg || *end) {
            reply(s, "501 Bad offset");
            return;
        }
        s->rest = r;
        reply(s, "350 Restarting at %llu", r);
        return;
    }

    if (!strcmp(cmd, "ABOR")) {
        if (s->ts != T_NONE) {
            transfer_end(s, false, "426 Transfer aborted");
            reply(s, "226 ABOR done");
        } else {
            reply(s, "226 Nothing to abort");
        }
        return;
    }

    if (!strcmp(cmd, "STAT")) {
        reply(s, "211 GodModeWii FTP, %s", g_rw ? "read/write" : "read-only");
        return;
    }

    if (!strcmp(cmd, "MDTM")) {
        time_t mt;
        if (*arg && canon(s->cwd, arg, v, sizeof(v)) && to_real(v, real, sizeof(real), &dev) && dev >= 0 &&
            vfs_mtime(real, &mt)) {
            char ts[16];
            mlsx_time(mt, ts, sizeof(ts));
            reply(s, "213 %s", ts);
        } else {
            reply(s, "550 Not available");
        }
        return;
    }

    /* everything below takes a path */
    if (!strcmp(cmd, "SIZE") || !strcmp(cmd, "DELE") || !strcmp(cmd, "MKD") || !strcmp(cmd, "XMKD") ||
        !strcmp(cmd, "RMD") || !strcmp(cmd, "XRMD") || !strcmp(cmd, "RNFR") || !strcmp(cmd, "RNTO")) {
        if (!*arg || !canon(s->cwd, arg, v, sizeof(v)) || !to_real(v, real, sizeof(real), &dev)) {
            reply(s, "550 Bad or unavailable path");
            return;
        }
        bool is_dir = false;
        u64 size = 0;
        bool exists = dev >= 0 && vfs_stat(real, &is_dir, &size);

        if (!strcmp(cmd, "SIZE")) {
            if (!exists || is_dir)
                reply(s, "550 Not a file");
            else
                reply(s, "213 %llu", (unsigned long long)size);
            return;
        }

        if (dev < 0 || vfs_is_root(real)) {
            reply(s, "550 Not allowed here");
            return;
        }

        if (!strcmp(cmd, "RNTO")) {
            if (!s->have_rnfr) {
                reply(s, "503 Send RNFR first");
                return;
            }
            s->have_rnfr = false;
            if (vfs_dev_of(s->rnfr) != dev) {
                reply(s, "553 Can't move between drives");
                return;
            }
            if (!can_write(s->rnfr, dev, &why) || !can_write(real, dev, &why)) {
                reply(s, "550 %s", why);
                return;
            }
            if (!name_ok(dev, real)) {
                reply(s, "553 NAND file names are limited to 12 characters");
                return;
            }
            if (exists) {
                reply(s, "553 Target already exists");
                return;
            }
            if (vfs_is_within(real, s->rnfr)) {
                reply(s, "553 Can't move a folder into itself");
                return;
            }

            reply(s, vfs_rename(s->rnfr, real) ? "250 Renamed" : "550 Rename failed");
            return;
        }

        if (!strcmp(cmd, "RNFR")) {
            if (!exists) {
                reply(s, "550 No such file");
                return;
            }
            snprintf(s->rnfr, sizeof(s->rnfr), "%s", real);
            s->have_rnfr = true;
            reply(s, "350 Ready for RNTO");
            return;
        }

        s->have_rnfr = false;
        if (!strcmp(cmd, "MKD") || !strcmp(cmd, "XMKD")) {
            if (!can_write(real, dev, &why)) {
                reply(s, "550 %s", why);
                return;
            }
            if (!name_ok(dev, real)) {
                reply(s, "553 NAND names are limited to 12 characters");
                return;
            }
            if (exists) {
                reply(s, "550 Already exists");
                return;
            }
            reply(s, vfs_mkdir(real) ? "257 Folder created" : "550 Can't create folder");
            return;
        }

        if (!exists) {
            reply(s, "550 No such file or directory");
            return;
        }

        if (!strcmp(cmd, "DELE")) {
            if (is_dir) {
                reply(s, "550 That's a folder (use RMD)");
                return;
            }
            if (!can_write(real, dev, &why)) {
                reply(s, "550 %s", why);
                return;
            }
            reply(s, vfs_remove(real, false) ? "250 Deleted" : "550 Can't delete");
            for (int i = 0; i < DEV_COUNT; i++)
                vfs_update_space(i);
            return;
        }

        /* RMD: empty folders only; never recursive over the network */
        if (!is_dir) {
            reply(s, "550 Not a folder");
            return;
        }
        if (!can_write(real, dev, &why)) {
            reply(s, "550 %s", why);
            return;
        }

        vfs_entry *l;
        int n;
        if (!vfs_list(real, &l, &n)) {
            reply(s, "550 Can't read folder");
            return;
        }
        /* LIST hides .DS_Store, ._* and Thumbs.db, so the client sees an empty folder: those files go too.
         * Hidden folders stay, as they may hold real data. */
        int left = 0;
        for (int i = 0; i < n; i++) {
            char p[VFS_PATH_MAX];
            if (!l[i].is_dir && vfs_is_hidden_name(l[i].name) && vfs_join(p, sizeof(p), real, l[i].name) &&
                vfs_remove(p, false))
                continue;
            left++;
        }
        free(l);
        if (left > 0) {
            reply(s, "550 Folder isn't empty");
            return;
        }

        reply(s, vfs_remove(real, true) ? "250 Removed" : "550 Can't remove folder");
        return;
    }

    if (!strcmp(cmd, "SITE") || !strcmp(cmd, "CHMOD")) {
        reply(s, "502 Not supported");
        return;
    }
    reply(s, "500 Unknown command");
}

/* ---------------------------------------------------------------- sessions */

static void sess_close(sess_t *s)
{
    if (s->ts != T_NONE || s->f_open) transfer_cleanup(s, true);
    pasv_close(s);
    data_close(s);
    if (s->ctl >= 0) close_blocking(s->ctl);
    memset(s, 0, sizeof(*s));
    s->ctl = s->pasv = s->ds = -1;
}

static void sess_open(sess_t *s, s32 c, u32 ip)
{
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->ctl = c;
    s->pasv = s->ds = -1;
    s->peer_ip = ip;
    s->last = now_ms();
    snprintf(s->cwd, sizeof(s->cwd), "/");
    reply(s, "220 GodModeWii FTP ready. No user name or password needed.");
}

static void accept_new(void)
{
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof(a);
        memset(&a, 0, sizeof(a));
        s32 c = net_accept(listener, (struct sockaddr *)&a, &al);
        if (c < 0) return;
        set_nonblock(c);

        const char *deny = NULL;
        if (!lan_peer(a.sin_addr.s_addr)) deny = "421 Local network clients only\r\n";
        sess_t *slot = NULL;
        for (int i = 0; i < MAX_SESS && !deny; i++)
            if (!S[i].used) {
                slot = &S[i];
                break;
            }
        if (!deny && !slot) deny = "421 Too many connections\r\n";

        if (deny) {
            net_send(c, deny, strlen(deny), 0);
            close_blocking(c);
            continue;
        }
        sess_open(slot, c, a.sin_addr.s_addr);
        ftp_log("Client connected: %u.%u.%u.%u", a.sin_addr.s_addr >> 24, (a.sin_addr.s_addr >> 16) & 255,
                (a.sin_addr.s_addr >> 8) & 255, a.sin_addr.s_addr & 255);
    }
}

static bool pump_session(sess_t *s)
{
    bool progress = false;

    /* control input */
    if (!s->dead) {
        char in[256];
        s32 n = net_recv(s->ctl, in, sizeof(in), 0);
        if (n == 0)
            s->dead = true;
        else if (n < 0 && !would_block(n))
            s->dead = true;
        for (s32 i = 0; i < n && !s->dead; i++) {
            char c = in[i];
            if (c == '\n') {
                if (s->overflow)
                    reply(s, "500 Line too long");
                else {
                    s->cmd[s->clen] = '\0';
                    run_command(s, s->cmd);
                }
                s->clen = 0;
                s->overflow = false;
                progress = true;
            } else if (c != '\r' && c != '\0') {
                if (s->clen < CMD_MAX - 1)
                    s->cmd[s->clen++] = c;
                else
                    s->overflow = true;
            }
        }
    }
    if (s->ts != T_NONE && !s->dead) progress |= pump_transfer(s);

    flush_out(s);
    if (s->quit && !s->outlen) s->dead = true;
    u64 t = now_ms(); /* taken after the commands: s->last may have moved */
    if (!s->dead && s->ts == T_NONE && t > s->last && t - s->last > CTL_IDLE_MS) {
        reply(s, "421 Idle timeout");
        s->quit = true;
    }
    if (s->dead) {
        flush_out(s);
        ftp_log("Client disconnected");
        sess_close(s);
        progress = true;
    }
    return progress;
}

/* ---------------------------------------------------------------- install */

static u64 inst_last_draw;

static bool install_progress(const char *file, u64 done, u64 total)
{
    u64 t = now_ms();
    if (input_cancel_held()) return false;
    if (ui_saver_active() || (t - inst_last_draw < 250 && done != total)) return true;
    inst_last_draw = t;
    int cols = ui_cols();
    char a[24], b[24];
    ui_fmt_size(a, sizeof(a), done);
    ui_fmt_size(b, sizeof(b), total);
    ui_clear();
    ui_bg(C_BLUE);
    ui_color(C_WHITE, true);
    ui_field(0, 0, cols - 1, " GodModeWii v%s  -  INSTALLING ARCHIVE", GMW_VERSION);
    ui_reset();
    ui_color(C_WHITE, true);
    ui_field(3, 2, cols - 4, "%s", vfs_basename(g_pend));
    ui_color(C_WHITE, false);
    ui_field(5, 2, cols - 4, "%s", file);
    ui_bar(7, 2, cols - 4, total ? (int)(done * 100 / total) : 0, C_GREEN);
    ui_field(8, 2, cols - 4, "%s / %s", a, b);
    ui_color(C_CYAN, true);
    ui_field(ui_rows() - 2, 1, cols - 2, "Hold B: cancel");
    ui_reset();
#ifdef __WIIU__
    ui_present();
#endif
    return true;
}

/* Unpacks the archive that was just uploaded (see g_pend). */
static void run_install(void)
{
    char path[VFS_PATH_MAX];
    snprintf(path, sizeof(path), "%s", g_pend);
    for (int i = 0; i < MAX_SESS; i++)
        if (S[i].used) flush_out(&S[i]);

    int dev = install_pick_device(g_install == FTP_INSTALL_USB);
    char err[96] = "";
    ftp_log("Installing %s", vfs_basename(path));
    inst_last_draw = 0;
    int n = dev < 0 ? -1 : install_archive(path, dev, install_progress, err, sizeof(err));
    if (dev < 0)
        snprintf(err, sizeof(err), "No %s to install onto", g_install == FTP_INSTALL_USB ? "USB drive" : "SD card");
    if (n >= 0) {
        vfs_remove(path, false);
        ftp_log("Installed %d file%s to %s", n, n == 1 ? "" : "s", g_devs[dev].tag);
        bool soft;
        const char *why = vfs_hbc_problem(dev, &soft);
        if (why) ftp_log("%s: %s", soft ? "Only HBC Reborn lists apps there" : "HBC won't list apps there", why);
    } else {
        ftp_log("Install failed: %s", err);
        ftp_log("The archive was kept: %s", vfs_basename(path));
    }
    for (int i = 0; i < DEV_COUNT; i++)
        vfs_update_space(i);
    for (int i = 0; i < MAX_SESS; i++)
        if (S[i].used) S[i].last = now_ms();
    g_pend[0] = '\0';
}

/* ---------------------------------------------------------------- screen */

/* The Wii draws straight to the visible framebuffer, so clearing on every
 * refresh flickers; `full` is only needed after another screen covered this one. */
static void draw(u32 ip, bool full)
{
    int cols = ui_cols(), rows = ui_rows();
    if (full) ui_clear();
    ui_bg(C_GREEN);
    ui_color(C_BLACK, false); /* as on the green dialog title bars */
    ui_field(0, 0, cols - 1, " GodModeWii v%s  -  FTP SERVER", GMW_VERSION);
    ui_reset();

    ui_color(C_GREEN, true);
    ui_field(2, 1, cols - 2, "Server running");
    ui_color(C_WHITE, true);
    ui_field(4, 1, cols - 2, "Address :  ftp://%u.%u.%u.%u:%d", (ip >> 24) & 255, (ip >> 16) & 255, (ip >> 8) & 255,
             ip & 255, g_port);
    ui_field(5, 1, cols - 2, "Login   :  none - any user name and password");
    ui_color(g_rw ? C_YELLOW : C_CYAN, true);
    ui_field(7, 1, cols - 2, "Mode    :  %s", g_rw ? "READ / WRITE (NAND still needs the Konami unlock)" : "READ-ONLY");
    ui_color(C_WHITE, false);
    if (g_install)
        ui_field(8, 1, cols - 2, "Archives (.zip .7z .rar) you upload are unpacked onto the %s",
                 g_install == FTP_INSTALL_USB ? "USB drive" : "SD card");
    else
        ui_field(8, 1, cols - 2, "Plain FTP: use it on a trusted network only.");

    ui_color(C_CYAN, true);
    ui_field(10, 1, cols - 2, "Sessions");
    ui_reset();
    int row = 11;
    u64 t = now_ms();
    for (int i = 0; i < MAX_SESS; i++) {
        sess_t *s = &S[i];
        if (!s->used) {
            ui_field(row++, 2, cols - 3, "");
            continue;
        }
        char ip_s[24];
        snprintf(ip_s, sizeof(ip_s), "%u.%u.%u.%u", s->peer_ip >> 24, (s->peer_ip >> 16) & 255, (s->peer_ip >> 8) & 255,
                 s->peer_ip & 255);
        char tr[48] = "";
        if (s->ts >= T_SEND_FILE) {
            char sz[24];
            u64 el = t - s->t_start + 1;
            ui_fmt_size(sz, sizeof(sz), s->t_bytes * 1000 / el);
            snprintf(tr, sizeof(tr), "%s %s/s", s->op == OP_STOR ? "up" : "down", sz);
        }
        ui_color(C_WHITE, true);
        ui_field(row++, 2, cols - 3, "%-15s %-9s %-14s %s", ip_s, "open", tr, s->ts >= T_SEND_FILE ? s->t_name : "");
        ui_reset();
    }
    int logrow = rows - 3 - LOG_LINES;
    ui_color(C_CYAN, true);
    ui_field(logrow - 1, 1, cols - 2, "Log");
    ui_color(C_WHITE, false);
    for (int i = 0; i < LOG_LINES; i++) {
        int idx = log_n - LOG_LINES + i;
        if (idx >= 0) ui_field(logrow + i, 2, cols - 3, "%s", logbuf[idx % LOG_LINES]);
    }
    ui_color(C_CYAN, true);
    ui_field(rows - 2, 1, cols - 2, "B / HOME: stop the server");
    ui_reset();
}

/* ---------------------------------------------------------------- entry */

/* libogc's net_init() sleeps forever if a start-up is already running (the update check's),
 * so start it asynchronously and let B leave; the start-up carries on in the background. */
static bool net_bring_up(void)
{
    if (net_gethostip()) {
        sfx_play(SFX_CLICK);
        return true;
    }
    ui_splash("Connecting to the network...   B  Cancel");
    bool started = false;
    u64 quiet_since = now_ms(), began = quiet_since;
    for (;;) {
        if (DetectInput(IN_DOWN) & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) return false;
        if (now_ms() - began > 45000) { /* a connection that never settles (weak Wi-Fi) must not hang the screen */
            app_redraw();               /* the box sits over the drive list, not the connecting splash */
            ui_message("NETWORK", C_RED,
                       "Still no connection after 45 seconds.\n\nCheck the Wi-Fi signal and the connection "
                       "in Wii Settings > Internet, then try again.");
            return false;
        }
        s32 st = net_get_status();
        if (st == -EBUSY) {
            quiet_since = now_ms();
        } else if (st == 0 && net_gethostip()) {
            sfx_play(SFX_CLICK); /* the click, now that the network is up */
            return true;
        } else if (started) {
            app_redraw();
            ui_message(
                "NETWORK", C_RED,
                setting_is_mini()
                    ? "Couldn't connect to the network: the Wii mini has no Wi-Fi. A USB LAN adapter may work."
                    : "Couldn't connect to the network.\n\nCheck the connection in Wii Settings > Internet and try again.");
            return false;
        } else if (now_ms() - quiet_since >= 500) {
            /* the update check retries with 50 ms gaps */
            net_init_async(NULL, NULL);
            started = true;
        }
    }
}

bool ftp_net_start(void)
{
    if (!net_bring_up()) return false;
    net_ready = true;
    return true;
}

bool ftp_run(bool read_write, int install_mode)
{
    if (!net_bring_up()) return false;
    net_ready = true;
    u32 ip = net_gethostip();
    if (!ip) {
        app_redraw();
        ui_message("NETWORK", C_RED, "The console has no IP address.");
        return false;
    }

    g_port = FTP_PORT;
    listener = make_listener(g_port);
    if (listener < 0) {
        g_port = FTP_PORT_ALT;
        listener = make_listener(g_port);
    }
    if (listener < 0) {
        app_redraw();
        ui_message("FTP", C_RED, "Couldn't open the FTP port.");
        return false;
    }

    g_rw = read_write || install_mode;
    g_install = install_mode;
    g_pend[0] = '\0';
    pasv_next = (unsigned)rand(); /* a restarted server doesn't reuse the last run's ports */
    log_n = 0;
    for (int i = 0; i < MAX_SESS; i++) {
        memset(&S[i], 0, sizeof(S[i]));
        S[i].ctl = S[i].pasv = S[i].ds = -1;
    }
    ftp_log("Listening on port %d", g_port);

    /* Transfers run for minutes with no button pressed, and each saver frame costs the loop time its sockets need. */
    ui_saver_inhibit(true);
    bool stop = false;
    draw(ip, true);
    u64 last_draw = now_ms();

    while (!stop && !g_quit_request) {
        accept_new();
        bool progress = false;
        for (int round = 0; round < 6; round++) {
            bool p = false;
            for (int i = 0; i < MAX_SESS; i++)
                if (S[i].used) p |= pump_session(&S[i]);
            progress |= p;
            if (!p) break;
        }

        if (g_pend[0]) {
            run_install();
            last_draw = 0;
            continue;
        }

        u32 btn = progress ? input_poll_nowait() : DetectInput(IN_DOWN);
        if (btn & (WPAD_BUTTON_B | WPAD_BUTTON_HOME)) {
            bool busy = false;
            for (int i = 0; i < MAX_SESS; i++)
                if (S[i].used && S[i].ts != T_NONE) busy = true;
            if (!busy || ui_confirm("STOP SERVER", C_YELLOW, "A transfer is running. Stop the server anyway?"))
                stop = true;
            else
                last_draw = 0;
        }
        u64 t = now_ms();
        if (!ui_saver_active() && (log_dirty || t - last_draw > 400)) {
            draw(ip, last_draw == 0);
            last_draw = t;
            log_dirty = false;
        }
    }

    ui_saver_inhibit(false);
    for (int i = 0; i < MAX_SESS; i++)
        if (S[i].used) sess_close(&S[i]);
    close_blocking(listener);
    listener = -1;
    return true;
}

void ftp_net_shutdown(void)
{
    if (net_ready) {
        net_deinit();
        net_ready = false;
    }
}

/* ftp — a small FTP server inside Hozon. See ftp.h. */
#include "ftp.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FTP_ROOT "sdmc:"
#define BUF 32768

static int s_listen = -1;
static volatile int s_run;
static pthread_t s_thread;
static uint16_t s_port;
static char s_pass[128];
static char s_status[160] = "off";
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&s_lock);
    vsnprintf(s_status, sizeof s_status, fmt, ap);
    pthread_mutex_unlock(&s_lock);
    va_end(ap);
}

// ------------------------------------------------------------------ helpers

/* sdmc:/a/b + ../c  ->  /a/c (always relative to the card root). */
static void join_path(char *out, size_t n, const char *cwd, const char *arg)
{
    char tmp[512];
    if (arg[0] == '/') {
        snprintf(tmp, sizeof tmp, "%s", arg);
    } else {
        size_t cl = strlen(cwd);
        /* a relative argument needs the separator that CWD/CDUP and LIST rely on */
        if (cl && cwd[cl - 1] == '/')
            snprintf(tmp, sizeof tmp, "%s%s", cwd, arg);
        else
            snprintf(tmp, sizeof tmp, "%s/%s", cwd, arg);
    }
    /* normalise */
    char *parts[64];
    int np = 0;
    char work[512];
    snprintf(work, sizeof work, "%s", tmp);
    for (char *p = strtok(work, "/"); p && np < 64; p = strtok(NULL, "/")) {
        if (!strcmp(p, ".")) continue;
        if (!strcmp(p, "..")) {
            if (np) np--;
            continue;
        }
        parts[np++] = p;
    }
    char res[512] = "";
    for (int i = 0; i < np; i++) {
        strncat(res, "/", sizeof res - strlen(res) - 1);
        strncat(res, parts[i], sizeof res - strlen(res) - 1);
    }
    if (!res[0]) snprintf(res, sizeof res, "/");
    snprintf(out, n, "%s", res);
}

/* LIST/NLST may carry ls-style options before the path: GNOME Files (gvfs) sends
 * "LIST -a", Dolphin "LIST -la". They are not part of the path, so skip every leading
 * word that starts with '-' (as vsftpd does). What is left is the path, or "." if
 * nothing is. A directory whose name starts with '-' must be listed by an absolute path. */
static const char *list_target(const char *arg)
{
    const char *p = arg;
    for (;;) {
        while (*p == ' ') p++;
        if (*p != '-') break;
        while (*p && *p != ' ') p++;
    }
    return *p ? p : ".";
}

static void real_path(char *out, size_t n, const char *cwd, const char *arg)
{
    char rel[512];
    join_path(rel, sizeof rel, cwd, arg);
    snprintf(out, n, "%s%s", FTP_ROOT, rel);
}

static int send_all(int fd, const char *buf, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, buf, n);
        if (w <= 0) return -1;
        buf += w;
        n -= (size_t)w;
    }
    return 0;
}

static void reply(int fd, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    size_t l = strlen(line);
    send_all(fd, line, l);
    send_all(fd, "\r\n", 2);
}

static int open_data(int listen_fd)
{
    struct sockaddr_in c;
    socklen_t cl = sizeof c;
    int fd = accept(listen_fd, (struct sockaddr *)&c, &cl);
    return fd;
}

static void month_str(time_t t, char *out, size_t n)
{
    static const char *m[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    struct tm tmv;
    localtime_r(&t, &tmv);
    snprintf(out, n, "%s %2d %02d:%02d", m[tmv.tm_mon], tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
}

// ------------------------------------------------------------------ commands

static void do_list(int ctrl, int data, const char *real, int names_only)
{
    DIR *d = opendir(real);
    if (!d) {
        reply(ctrl, "550 Cannot open %s", real);
        return;
    }
    reply(ctrl, "150 Here comes the directory listing");
    struct dirent *de;
    char line[512];
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char path[576];
        snprintf(path, sizeof path, "%s/%s", real, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (names_only) {
            snprintf(line, sizeof line, "%s\r\n", de->d_name);
        } else if (S_ISDIR(st.st_mode)) {
            char when[32];
            month_str(st.st_mtime, when, sizeof when);
            snprintf(line, sizeof line, "drwxrwxrwx 1 3DS 3DS %12llu %s %s\r\n",
                     (unsigned long long)st.st_size, when, de->d_name);
        } else {
            char when[32];
            month_str(st.st_mtime, when, sizeof when);
            snprintf(line, sizeof line, "-rw-rw-rw- 1 3DS 3DS %12llu %s %s\r\n",
                     (unsigned long long)st.st_size, when, de->d_name);
        }
        send_all(data, line, strlen(line));
    }
    closedir(d);
    close(data);
    reply(ctrl, "226 Done");
}

static void do_retr(int ctrl, int data, const char *real)
{
    FILE *f = fopen(real, "rb");
    if (!f) {
        reply(ctrl, "550 Cannot open %s", real);
        close(data);
        return;
    }
    reply(ctrl, "150 Sending %s", real);
    char *buf = malloc(BUF);
    size_t n;
    long total = 0;
    while (buf && (n = fread(buf, 1, BUF, f)) > 0) {
        if (send_all(data, buf, n) != 0) break;
        total += (long)n;
        set_status("sending %ld KB", total / 1024);
    }
    free(buf);
    fclose(f);
    close(data);
    reply(ctrl, "226 Transfer complete");
}

static void do_stor(int ctrl, int data, const char *real)
{
    FILE *f = fopen(real, "wb");
    if (!f) {
        reply(ctrl, "550 Cannot create %s", real);
        close(data);
        return;
    }
    reply(ctrl, "150 Receiving %s", real);
    char *buf = malloc(BUF);
    long total = 0;
    ssize_t n;
    while (buf && (n = read(data, buf, BUF)) > 0) {
        fwrite(buf, 1, (size_t)n, f);
        total += (long)n;
        set_status("receiving %ld KB", total / 1024);
    }
    free(buf);
    fclose(f);
    close(data);
    reply(ctrl, "226 Transfer complete");
}

static void handle_client(int ctrl)
{
    char line[512];
    size_t used = 0;
    char cwd[256] = "/";
    char rename_from[512] = "";
    int authed = s_pass[0] == 0;
    int data_listen = -1;
    char user[64] = "";

    set_status("client connected");
    reply(ctrl, "220 Hozon FTP ready");

    for (;;) {
        ssize_t r = read(ctrl, line + used, sizeof line - used - 1);
        if (r <= 0) break;
        used += (size_t)r;
        line[used] = 0;
        char *nl;
        while ((nl = strchr(line, '\n'))) {
            *nl = 0;
            if (nl > line && nl[-1] == '\r') nl[-1] = 0;
            char cmd[16] = "", arg[480] = "";
            sscanf(line, "%15s %479[^\n]", cmd, arg);
            for (char *p = cmd; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;

            char real[576];
            if (!strcmp(cmd, "USER")) {
                snprintf(user, sizeof user, "%s", arg);
                authed = s_pass[0] == 0;
                reply(ctrl, authed ? "230 Logged in" : "331 Password required");
            } else if (!strcmp(cmd, "PASS")) {
                authed = (s_pass[0] == 0) || !strcmp(arg, s_pass);
                reply(ctrl, authed ? "230 Logged in" : "530 Wrong password");
            } else if (!authed) {
                reply(ctrl, "530 Log in first");
            } else if (!strcmp(cmd, "SYST")) {
                reply(ctrl, "215 UNIX Type: L8");
            } else if (!strcmp(cmd, "FEAT")) {
                reply(ctrl, "211-Features:");
                reply(ctrl, " UTF8");
                reply(ctrl, " SIZE");
                reply(ctrl, "211 End");
            } else if (!strcmp(cmd, "PWD")) {
                reply(ctrl, "257 \"%s\"", cwd);
            } else if (!strcmp(cmd, "CWD") || !strcmp(cmd, "CDUP")) {
                real_path(real, sizeof real, cwd, !strcmp(cmd, "CDUP") ? ".." : arg);
                DIR *d = opendir(real);
                if (d) {
                    closedir(d);
                    char rel[512];
                    join_path(rel, sizeof rel, cwd, !strcmp(cmd, "CDUP") ? ".." : arg);
                    snprintf(cwd, sizeof cwd, "%s", rel);
                    reply(ctrl, "250 Ok");
                } else {
                    reply(ctrl, "550 No such directory");
                }
            } else if (!strcmp(cmd, "TYPE")) {
                reply(ctrl, "200 Type set");
            } else if (!strcmp(cmd, "PASV")) {
                if (data_listen >= 0) close(data_listen);
                data_listen = socket(AF_INET, SOCK_STREAM, 0);
                struct sockaddr_in a;
                memset(&a, 0, sizeof a);
                a.sin_family = AF_INET;
                a.sin_addr.s_addr = htonl(INADDR_ANY);
                a.sin_port = 0;
                if (data_listen < 0 || bind(data_listen, (struct sockaddr *)&a, sizeof a) != 0 ||
                    listen(data_listen, 1) != 0) {
                    reply(ctrl, "425 Cannot open data socket");
                    continue;
                }
                socklen_t al = sizeof a;
                getsockname(data_listen, (struct sockaddr *)&a, &al);
                unsigned p = ntohs(a.sin_port);
                /* the address the client reached us on */
                struct sockaddr_in peer;
                socklen_t pl = sizeof peer;
                getpeername(ctrl, (struct sockaddr *)&peer, &pl);
                struct sockaddr_in self;
                socklen_t sl = sizeof self;
                getsockname(ctrl, (struct sockaddr *)&self, &sl);
                unsigned char *ip = (unsigned char *)&self.sin_addr.s_addr;
                reply(ctrl, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)", ip[0], ip[1], ip[2],
                      ip[3], p >> 8, p & 0xff);
            } else if (!strcmp(cmd, "LIST") || !strcmp(cmd, "NLST")) {
                if (data_listen < 0) {
                    reply(ctrl, "425 Use PASV first");
                } else {
                    real_path(real, sizeof real, cwd, list_target(arg));
                    int d = open_data(data_listen);
                    close(data_listen);
                    data_listen = -1;
                    if (d >= 0) do_list(ctrl, d, real, !strcmp(cmd, "NLST"));
                }
            } else if (!strcmp(cmd, "RETR") || !strcmp(cmd, "STOR")) {
                if (data_listen < 0) {
                    reply(ctrl, "425 Use PASV first");
                } else {
                    real_path(real, sizeof real, cwd, arg);
                    int d = open_data(data_listen);
                    close(data_listen);
                    data_listen = -1;
                    if (d >= 0) {
                        if (!strcmp(cmd, "RETR"))
                            do_retr(ctrl, d, real);
                        else
                            do_stor(ctrl, d, real);
                    }
                }
            } else if (!strcmp(cmd, "SIZE")) {
                real_path(real, sizeof real, cwd, arg);
                struct stat st;
                if (stat(real, &st) == 0 && S_ISREG(st.st_mode))
                    reply(ctrl, "213 %llu", (unsigned long long)st.st_size);
                else
                    reply(ctrl, "550 No such file");
            } else if (!strcmp(cmd, "MDTM")) {
                real_path(real, sizeof real, cwd, arg);
                struct stat st;
                if (stat(real, &st) == 0) {
                    struct tm tmv;
                    gmtime_r(&st.st_mtime, &tmv);
                    reply(ctrl, "213 %04d%02d%02d%02d%02d%02d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                          tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
                } else {
                    reply(ctrl, "550 No such file");
                }
            } else if (!strcmp(cmd, "DELE")) {
                real_path(real, sizeof real, cwd, arg);
                reply(ctrl, unlink(real) == 0 ? "250 Deleted" : "550 Cannot delete");
            } else if (!strcmp(cmd, "MKD")) {
                real_path(real, sizeof real, cwd, arg);
                reply(ctrl, mkdir(real, 0777) == 0 ? "257 Created" : "550 Cannot create");
            } else if (!strcmp(cmd, "RMD")) {
                real_path(real, sizeof real, cwd, arg);
                reply(ctrl, rmdir(real) == 0 ? "250 Removed" : "550 Cannot remove");
            } else if (!strcmp(cmd, "RNFR")) {
                real_path(real, sizeof real, cwd, arg);
                snprintf(rename_from, sizeof rename_from, "%s", real);
                reply(ctrl, "350 Ready for RNTO");
            } else if (!strcmp(cmd, "RNTO")) {
                real_path(real, sizeof real, cwd, arg);
                reply(ctrl, rename(rename_from, real) == 0 ? "250 Renamed" : "550 Cannot rename");
            } else if (!strcmp(cmd, "NOOP")) {
                reply(ctrl, "200 Ok");
            } else if (!strcmp(cmd, "QUIT")) {
                reply(ctrl, "221 Bye");
                break;
            } else {
                reply(ctrl, "502 Not implemented");
            }

            memmove(line, nl + 1, strlen(nl + 1) + 1);
            used = strlen(line);
            nl = NULL;
        }
    }
    if (data_listen >= 0) close(data_listen);
    set_status("idle");
    close(ctrl);
}

static void *server_thread(void *arg)
{
    (void)arg;
    while (s_run) {
        struct sockaddr_in c;
        socklen_t cl = sizeof c;
        int fd = accept(s_listen, (struct sockaddr *)&c, &cl);
        if (fd < 0) {
            if (!s_run) break;
            continue;
        }
        handle_client(fd);
    }
    return NULL;
}

int ftp_start(uint16_t port, const char *password)
{
    if (s_run) return 0;
    snprintf(s_pass, sizeof s_pass, "%s", password ? password : "");
    s_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listen < 0) return -1;
    int one = 1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(s_listen, (struct sockaddr *)&a, sizeof a) != 0 || listen(s_listen, 2) != 0) {
        close(s_listen);
        s_listen = -1;
        return -1;
    }
    s_port = port;
    s_run = 1;
    set_status("listening");
    if (pthread_create(&s_thread, NULL, server_thread, NULL) != 0) {
        s_run = 0;
        close(s_listen);
        s_listen = -1;
        return -1;
    }
    return 0;
}

void ftp_stop(void)
{
    if (!s_run) return;
    s_run = 0;
    if (s_listen >= 0) {
        shutdown(s_listen, SHUT_RDWR);
        close(s_listen);
        s_listen = -1;
    }
    set_status("off");
}

int ftp_running(void) { return s_run; }

void ftp_status(char *buf, size_t n)
{
    if (!s_run) {
        snprintf(buf, n, "off");
        return;
    }
    pthread_mutex_lock(&s_lock);
    snprintf(buf, n, "%s", s_status);
    pthread_mutex_unlock(&s_lock);
}

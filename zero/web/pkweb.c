/*
 * pkweb - pi-keyboard web interface backend (C port of pkweb.py)
 *
 * Lightweight thread-per-connection HTTP server. Serves the static UI
 * and a JSON API backed by pkdaemon's unix control socket. Firmware
 * updates run through the native pkflash binary as a detached child
 * process whose output file is polled for progress.
 *
 * Security model: LAN-only HTTP, bearer password auth on every /api
 * route except /api/login. Password stored as sha256 hex in
 * /etc/pi-keyboard/web-password ("changeme" when absent).
 *
 * Privacy: this service never sees key contents, only daemon counters.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sha256.h"

#define DEFAULT_PORT 8080
#define MAX_HEADER 16384
#define MAX_BODY (2 * 1024 * 1024)
#define PASSWORD_FILE "/etc/pi-keyboard/web-password"
#define DEFAULT_PASSWORD "changeme"
#define UPDATE_IMAGE "/tmp/pk_firmware_upload.bin"
#define UPDATE_LOG "/tmp/pkflash-output.txt"

static const char *static_dir = "/usr/local/share/pi-keyboard/web";
static const char *pkflash_bin = "/usr/local/bin/pkweb-firmware-update";
static const char *daemon_socks[] = {
    "/run/pi-keyboard/control.sock",
    "/tmp/pi-keyboard-control.sock",
    NULL
};

/* ------------------------------------------------------------------ */
/* small utilities                                                    */
/* ------------------------------------------------------------------ */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sha256_hex_str(const char *input, char out[65]) {
    pk_sha256_hex((const uint8_t *)input, strlen(input), out);
}

static void stored_hash(char out[65]) {
    FILE *f = fopen(PASSWORD_FILE, "r");
    if (f) {
        if (fscanf(f, "%64s", out) == 1 && strlen(out) == 64) {
            fclose(f);
            return;
        }
        fclose(f);
    }
    sha256_hex_str(DEFAULT_PASSWORD, out);
}

static bool check_password(const char *pw) {
    char given[65], expect[65];
    sha256_hex_str(pw, given);
    stored_hash(expect);
    /* constant-time compare */
    volatile int diff = 0;
    for (int i = 0; i < 64; i++) diff |= given[i] ^ expect[i];
    return diff == 0;
}

static bool is_default_password(void) {
    char expect[65], def[65];
    stored_hash(expect);
    sha256_hex_str(DEFAULT_PASSWORD, def);
    return memcmp(expect, def, 64) == 0;
}

/* ------------------------------------------------------------------ */
/* daemon control socket client                                       */
/* ------------------------------------------------------------------ */

static int daemon_cmd(const char *cmd, char *out, size_t out_cap) {
    out[0] = 0;
    for (int i = 0; daemon_socks[i]; i++) {
        if (access(daemon_socks[i], F_OK) != 0) continue;
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_un addr = {0};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", daemon_socks[i]);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            close(fd);
            return -1;
        }
        size_t cl = strlen(cmd);
        char buf[256];
        if (cl + 2 > sizeof(buf)) { close(fd); return -1; }
        snprintf(buf, sizeof(buf), "%s\n", cmd);
        if (write(fd, buf, strlen(buf)) < 0) { close(fd); return -1; }
        size_t total = 0;
        while (total < out_cap - 1) {
            ssize_t r = read(fd, out + total, out_cap - 1 - total);
            if (r <= 0) break;
            total += (size_t)r;
            if (total >= 2 && out[total - 2] == '.' && out[total - 1] == '\n') break;
            if (total > 0 && out[total - 1] == '\n' && total < out_cap - 2) {
                /* peek if more data is immediately available */
                struct timeval zero = {0, 0};
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fd, &rfds);
                if (select(fd + 1, &rfds, NULL, NULL, &zero) <= 0) break;
            }
        }
        out[total] = 0;
        close(fd);
        return (int)total;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* JSON helpers                                                       */
/* ------------------------------------------------------------------ */

/* append json-escaped string content (without quotes) */
static size_t json_escape(char *out, size_t cap, const char *s, size_t slen) {
    size_t n = 0;
    for (size_t i = 0; i < slen && n + 8 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == '\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else if (c == '\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c >= 32 && c < 127) out[n++] = (char)c;
        else { n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c); }
    }
    out[n] = 0;
    return n;
}

/* convert daemon key=value lines into a JSON object.
   duplicate keys collapse to the last value, mirroring the python version */
static void kv_to_json(const char *kv, char *out, size_t cap) {
    /* fixed table of keys, last occurrence wins */
    char keys[64][64];
    char vals[64][256];
    int count = 0;
    const char *p = kv;
    while (*p && count < 64) {
        const char *nl = strchr(p, '\n');
        size_t linelen = nl ? (size_t)(nl - p) : strlen(p);
        if (linelen > 1) {
            const char *eq = memchr(p, '=', linelen);
            if (eq && eq - p < 63) {
                size_t klen = (size_t)(eq - p);
                size_t vlen = linelen - klen - 1;
                if (vlen > 255) vlen = 255;
                /* trim whitespace */
                while (klen && (p[klen - 1] == ' ' || p[klen - 1] == '\r')) klen--;
                while (vlen && (eq[1 + vlen - 1] == ' ' || eq[1 + vlen - 1] == '\r')) vlen--;
                int slot = -1;
                for (int i = 0; i < count; i++)
                    if (strlen(keys[i]) == klen && !memcmp(keys[i], p, klen)) slot = i;
                if (slot < 0) {
                    slot = count++;
                    memcpy(keys[slot], p, klen);
                    keys[slot][klen] = 0;
                }
                memcpy(vals[slot], eq + 1, vlen);
                vals[slot][vlen] = 0;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    size_t n = 0;
    out[n++] = '{';
    for (int i = 0; i < count && n + 400 < cap; i++) {
        if (i) out[n++] = ',';
        out[n++] = '"';
        n += json_escape(out + n, cap - n, keys[i], strlen(keys[i]));
        n += (size_t)snprintf(out + n, cap - n, "\":\"");
        n += json_escape(out + n, cap - n, vals[i], strlen(vals[i]));
        out[n++] = '"';
    }
    if (n + 2 < cap) { out[n++] = '}'; out[n] = 0; }
}

/* minimal flat-object json string extractor: {"key":"value",...}
   writes NUL-terminated value; returns true when found */
static bool json_get_string(const char *body, const char *key, char *out, size_t cap) {
    char needle[80];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(body, needle);
    if (!p) return false;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return false;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            char c = *p;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            out[n++] = c;
            p++;
        } else {
            out[n++] = *p++;
        }
    }
    out[n] = 0;
    return true;
}

/* ------------------------------------------------------------------ */
/* firmware update process tracking                                   */
/* ------------------------------------------------------------------ */

static pthread_mutex_t upd_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    pid_t pid;
    bool running;
    int progress;
    char result[64];
    time_t started;
} upd = { .pid = -1 };

static void update_launch(void) {
    pthread_mutex_lock(&upd_lock);
    upd.pid = -1;
    upd.running = true;
    upd.progress = 0;
    upd.result[0] = 0;
    upd.started = time(NULL);
    pthread_mutex_unlock(&upd_lock);

    unlink(UPDATE_LOG);
    pid_t pid = fork();
    if (pid == 0) {
        int out = open(UPDATE_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out >= 0) {
            dup2(out, STDOUT_FILENO);
            dup2(out, STDERR_FILENO);
            close(out);
        }
        /* detach from the web server lifetime but keep reaping possible */
        execl(pkflash_bin, "pkweb-firmware-update", UPDATE_IMAGE, (char *)NULL);
        _exit(127);
    }
    pthread_mutex_lock(&upd_lock);
    upd.pid = pid;
    pthread_mutex_unlock(&upd_lock);
}

/* read progress/result; reaps the child when finished */
static void update_poll(int *running, int *progress, char *result, size_t rcap) {
    pthread_mutex_lock(&upd_lock);
    *running = upd.running ? 1 : 0;
    *progress = upd.progress;
    result[0] = 0;
    if (upd.pid > 0) {
        int status;
        pid_t r = waitpid(upd.pid, &status, WNOHANG);
        if (r == upd.pid) {
            upd.running = false;
            upd.pid = -1;
            *running = 0;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                snprintf(upd.result, sizeof(upd.result), "ok");
            else if (WIFEXITED(status))
                snprintf(upd.result, sizeof(upd.result), "error rc=%d", WEXITSTATUS(status));
            else
                snprintf(upd.result, sizeof(upd.result), "error signaled");
        }
    }
    pthread_mutex_unlock(&upd_lock);

    /* parse the output file for the latest "progress NN%" line */
    FILE *f = fopen(UPDATE_LOG, "r");
    if (f) {
        char line[256];
        int last = -1;
        while (fgets(line, sizeof(line), f)) {
            const char *p = strstr(line, "progress");
            if (p) {
                int pc = -1;
                if (sscanf(p, "progress %d%%", &pc) == 1) last = pc;
            }
        }
        fclose(f);
        if (last >= 0) {
            pthread_mutex_lock(&upd_lock);
            upd.progress = last;
            pthread_mutex_unlock(&upd_lock);
            *progress = last;
        }
    }
    pthread_mutex_lock(&upd_lock);
    if (upd.result[0]) snprintf(result, rcap, "%s", upd.result);
    pthread_mutex_unlock(&upd_lock);
}

/* ------------------------------------------------------------------ */
/* spawn a fixed command and capture its stdout (logs, restart)       */
/* ------------------------------------------------------------------ */

static size_t run_capture(char *const argv[], char *out, size_t cap, double timeout_s) {
    out[0] = 0;
    int pipefd[2];
    if (pipe(pipefd) < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        close(pipefd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t total = 0;
    double end = now_s() + timeout_s;
    while (total < cap - 1 && now_s() < end) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(pipefd[0], &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        if (select(pipefd[0] + 1, &rfds, NULL, NULL, &tv) <= 0) {
            int st;
            if (waitpid(pid, &st, WNOHANG) == pid) break;
            continue;
        }
        ssize_t r = read(pipefd[0], out + total, cap - 1 - total);
        if (r <= 0) break;
        total += (size_t)r;
    }
    out[total] = 0;
    close(pipefd[0]);
    int st;
    waitpid(pid, &st, 0);
    return total;
}

/* same, plus SSHPASS exported in the child only (password auth through
 * sshpass -e — the password never reaches argv or the command line) */
static size_t run_capture_pw(char *const argv[], const char *sshpass,
                             char *out, size_t cap, double timeout_s) {
    out[0] = 0;
    int pipefd[2];
    if (pipe(pipefd) < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        close(pipefd[1]);
        if (sshpass && *sshpass) setenv("SSHPASS", sshpass, 1);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t total = 0;
    double end = now_s() + timeout_s;
    while (total < cap - 1 && now_s() < end) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(pipefd[0], &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        if (select(pipefd[0] + 1, &rfds, NULL, NULL, &tv) <= 0) {
            int st;
            if (waitpid(pid, &st, WNOHANG) == pid) break;
            continue;
        }
        ssize_t r = read(pipefd[0], out + total, cap - 1 - total);
        if (r <= 0) break;
        total += (size_t)r;
    }
    out[total] = 0;
    close(pipefd[0]);
    int st;
    waitpid(pid, &st, 0);
    return total;
}

/* args destined for ssh/user@host must be boring printable strings —
 * remote commands are fixed in pk-remote but a hostile value could
 * still inject ssh options (-oProxyCommand=...) */
static bool safe_remote_arg(const char *s) {
    if (!s || !*s || strlen(s) > 128) return false;
    for (const char *c = s; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') ||
              *c == '.' || *c == '_' || *c == '-' || *c == '@' || *c == ':'))
            return false;
    return s[0] != '-';
}

/* feeds a probe output back into the daemon's capability model — same
 * parser as PKCAP1 companion reports. also publishes os/ssh facts. */
static void absorb_probe(const char *pcid, const char *host,
                         const char *user, const char *port,
                         const char *out) {
    if (!pcid[0] || !strstr(out, "os_id=")) return;
    char oscopy[96] = {0}, *o = strstr(out, "os_id=");
    sscanf(o + 6, "%95[^\n]", oscopy);
    char cmd[1200], rep[512];
    snprintf(cmd, sizeof(cmd), "PCMETA %s|%s|%s|%s|%s", pcid, host, oscopy, user, port);
    daemon_cmd(cmd, rep, sizeof(rep));
    snprintf(cmd, sizeof(cmd), "PCSSHOK %s 1", pcid);
    daemon_cmd(cmd, rep, sizeof(rep));
    char fields[900] = {0}, *fp = fields, tmp[96];
    const char *k;
    if ((k = strstr(out, "arch=")) && sscanf(k + 5, "%95[^\n]", tmp) == 1)
        fp += sprintf(fp, "arch=%.15s;", tmp);
    if ((k = strstr(out, "machine_id=")) && sscanf(k + 11, "%95[^\n]", tmp) == 1)
        fp += sprintf(fp, "mid=%.39s;", tmp);
    if ((k = strstr(out, "pico=")))
        fp += sprintf(fp, "pico=%c;", k[5] == 'y' ? '1' : '0');
    int u_i = strstr(out, "pkrecv_bin=/") != NULL;
    int u_c = strstr(out, "pkrecv_unit=enabled") != NULL ||
              strstr(out, "pkrecv_unit=disabled") != NULL;
    int u_a = strstr(out, "pkrecv_active=active") != NULL;
    fp += sprintf(fp, "udp=%d,%d,%d;", u_i, u_c, u_a);
    int v_i = strstr(out, "usbip_bin=/") != NULL;
    int v_c = strstr(out, "vhci_hcd=yes") != NULL;
    fp += sprintf(fp, "usbipv=%d,%d,0;usbipr=%d,0,0;", v_i, v_c, v_i);
    int b_i = strstr(out, "bt_adapter=hci") != NULL;
    int b_c = strstr(out, "bt_powered=yes") != NULL;
    fp += sprintf(fp, "bt=%d,%d,0;", b_i, b_c);
    int a_i = strstr(out, "agent_bin=/") != NULL ||
              strstr(out, "wg_conf=yes") != NULL;
    int a_c = strstr(out, "wg_conf=yes") != NULL;
    int a_a = strstr(out, "agent_active=active") != NULL &&
              strstr(out, "wg_up=yes") != NULL;
    fp += sprintf(fp, "wg=%d,%d,%d;", a_i, a_c, a_a);
    fp += sprintf(fp, "comp=%s;", strstr(out, "companion=/") ? "installed" : "");
    snprintf(cmd, sizeof(cmd), "PCCAP %s|%s", pcid, fields);
    daemon_cmd(cmd, rep, sizeof(rep));
}

typedef struct {
    int fd;
    char method[8];
    char path[512];
    char auth[128];
    char *body;
    size_t body_len;
} request_t;

static void send_response(int fd, int code, const char *ctype, const char *body, size_t blen) {
    const char *reason =
        code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" :
        code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" :
        "Internal Server Error";
    char head[512];
    int hn = snprintf(head, sizeof(head),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, reason, ctype, blen);
    write(fd, head, (size_t)hn);
    if (blen) write(fd, body, blen);
}

static void send_json(int fd, int code, const char *json) {
    send_response(fd, code, "application/json", json, strlen(json));
}

static const char *mime_for(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcmp(dot, ".html")) return "text/html";
    if (!strcmp(dot, ".css")) return "text/css";
    if (!strcmp(dot, ".js")) return "application/javascript";
    if (!strcmp(dot, ".svg")) return "image/svg+xml";
    if (!strcmp(dot, ".png")) return "image/png";
    if (!strcmp(dot, ".ico")) return "image/x-icon";
    return "application/octet-stream";
}

static void serve_static(int fd, const char *path) {
    if (!strcmp(path, "/")) path = "/index.html";
    /* sanitize: no dotdot, no leading slash escape */
    if (strstr(path, "..")) { send_response(fd, 403, "text/plain", "forbidden", 9); return; }
    char full[1024];
    snprintf(full, sizeof(full), "%s%s", static_dir, path);
    int f = open(full, O_RDONLY);
    if (f < 0) { send_response(fd, 404, "text/plain", "not found", 9); return; }
    struct stat st;
    fstat(f, &st);
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz ? sz : 1);
    if (!buf) { close(f); send_response(fd, 500, "text/plain", "oom", 3); return; }
    size_t off = 0;
    while (off < sz) {
        ssize_t r = read(f, buf + off, sz - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(f);
    send_response(fd, 200, mime_for(path), buf, off);
    free(buf);
}

static bool authorized(request_t *r) {
    if (!r->auth[0]) return false;
    if (check_password(r->auth)) return true;
    /* also accept a pc pairing secret — lets remote pk-agent read the
     * graph without holding the web password */
    char out[32], cmd[160];
    snprintf(cmd, sizeof(cmd), "PCAUTH %s", r->auth);
    return daemon_cmd(cmd, out, sizeof(out)) > 0 && !strncmp(out, "OK", 2);
}

static void route_api(request_t *r) {
    const char *path = r->path;
    bool is_post = !strcmp(r->method, "POST");

    /* the only route open without authentication */
    if (is_post && !strcmp(path, "/api/login")) {
        char pw[128] = {0};
        json_get_string(r->body, "password", pw, sizeof(pw));
        if (check_password(pw)) {
            char resp[96];
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"default\":%s}",
                     is_default_password() ? "true" : "false");
            send_json(r->fd, 200, resp);
        } else {
            send_json(r->fd, 401, "{\"error\":\"wrong password\"}");
        }
        return;
    }

    if (!authorized(r)) {
        send_json(r->fd, 401, "{\"error\":\"unauthorized\"}");
        return;
    }

    if (!strcmp(path, "/api/auth-check")) {
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"default\":%s}",
                 is_default_password() ? "true" : "false");
        send_json(r->fd, 200, resp);
        return;
    }
    if (!strcmp(path, "/api/auth-needed")) {
        send_json(r->fd, 200, is_default_password()
                  ? "{\"default_password\":true}" : "{\"default_password\":false}");
        return;
    }

    if (!strcmp(path, "/api/status")) {
        char kv[8192], json[16384];
        if (daemon_cmd("STATUS", kv, sizeof(kv)) < 0) {
            send_json(r->fd, 200, "{\"_daemon\":\"offline\"}");
            return;
        }
        kv_to_json(kv, json, sizeof(json) - 64);
        /* inject daemon-ok marker: rebuild with _daemon first */
        char final[16640];
        if (json[0] == '{' && json[1] == '}')
            snprintf(final, sizeof(final), "{\"_daemon\":\"ok\"}");
        else
            snprintf(final, sizeof(final), "{\"_daemon\":\"ok\",%s", json + 1);
        send_json(r->fd, 200, final);
        return;
    }

    if (!strcmp(path, "/api/config") && !is_post) {
        char kv[8192], json[16384];
        if (daemon_cmd("GETCONF", kv, sizeof(kv)) < 0) {
            send_json(r->fd, 200, "{}");
            return;
        }
        kv_to_json(kv, json, sizeof(json));
        send_json(r->fd, 200, json);
        return;
    }

    if (is_post && !strcmp(path, "/api/mode")) {
        /* the wired/wireless/both modes are removed — routing
         * is driven by patchbay links */
        send_json(r->fd, 410, "{\"error\":\"modes removed — use the patchbay\"}");
        return;
    }

    if (is_post && !strcmp(path, "/api/config")) {
        /* iterate flat object keys we accept */
        static const char *allowed[] = {
            "udp_enabled", "udp_target", "match", "baud",
            "shortcut_wired", "shortcut_wireless", "shortcut_both",
            "shortcut_pc1", "shortcut_pc2", "shortcut_pc3", "shortcut_pc4",
            "shortcut_pc5", "shortcut_pc6", "shortcut_pc7", "shortcut_pc8",
            "shortcut_pc9",
            "shortcut_tr1", "shortcut_tr2", "shortcut_tr3", "shortcut_tr4",
            "shortcut_tr5", "shortcut_tr6", "shortcut_tr7", "shortcut_tr8",
            "shortcut_tr9", "shortcut_trauto",
            "shortcut_cycle", "shortcut_btpair", "shortcuts_enabled", NULL
        };
        char out[4096];
        size_t n = 0;
        out[n++] = '{';
        bool first = true;
        for (int i = 0; allowed[i]; i++) {
            char val[256];
            if (!json_get_string(r->body, allowed[i], val, sizeof(val))) continue;
            /* validate: no control chars or quotes */
            bool clean = true;
            for (const char *c = val; *c; c++)
                if ((unsigned char)*c < 32) clean = false;
            char cmd[400], reply[512];
            if (clean) {
                snprintf(cmd, sizeof(cmd), "SET %s=%s", allowed[i], val);
                daemon_cmd(cmd, reply, sizeof(reply));
            } else {
                snprintf(reply, sizeof(reply), "rejected");
            }
            /* trim reply to first line */
            char *nl = strchr(reply, '\n');
            if (nl) *nl = 0;
            char esc[600];
            json_escape(esc, sizeof(esc), reply, strlen(reply));
            if (!first) out[n++] = ',';
            first = false;
            n += (size_t)snprintf(out + n, sizeof(out) - n, "\"%s\":\"%s\"", allowed[i], esc);
            if (n + 256 >= sizeof(out)) break;
        }
        out[n++] = '}';
        out[n] = 0;
        send_json(r->fd, 200, out);
        return;
    }


    if (!strcmp(path, "/api/graph")) {
        /* patchbay graph: the daemon emits json directly */
        char kv[25600];
        if (daemon_cmd("GRAPH", kv, sizeof(kv)) < 0) {
            send_json(r->fd, 200, "{\"_daemon\":\"offline\"}");
            return;
        }
        if (kv[0] == '{') send_json(r->fd, 200, kv);
        else {
            char esc[512];
            json_escape(esc, sizeof(esc), kv, strlen(kv));
            char resp[600];
            snprintf(resp, sizeof(resp), "{\"error\":\"%s\"}", esc);
            send_json(r->fd, 200, resp);
        }
        return;
    }

    if (is_post && !strcmp(path, "/api/aggregator")) {
        char op[16] = {0}, id[64] = {0}, name[96] = {0}, profile[32] = {0};
        json_get_string(r->body, "op", op, sizeof(op));
        json_get_string(r->body, "id", id, sizeof(id));
        json_get_string(r->body, "name", name, sizeof(name));
        json_get_string(r->body, "profile", profile, sizeof(profile));
        bool clean = (!strcmp(op, "add") || !strcmp(op, "del") ||
                      !strcmp(op, "rename")) && id[0];
        const char *fields[] = { id, name, profile };
        for (int i = 0; i < 3 && clean; i++) for (const char *c = fields[i]; *c; c++)
            if ((unsigned char)*c < 32 || *c == '|' || *c == '"') clean = false;
        if (!clean || (!strcmp(op, "add") && (!name[0] || !profile[0])) ||
            (!strcmp(op, "rename") && !name[0])) {
            send_json(r->fd, 400, "{\"error\":\"rejected\"}"); return;
        }
        char cmd[280], reply[512];
        if (!strcmp(op, "add")) snprintf(cmd, sizeof(cmd), "AGGADD %s|%s|%s", id, name, profile);
        else if (!strcmp(op, "rename")) snprintf(cmd, sizeof(cmd), "AGGRENAME %s|%s", id, name);
        else snprintf(cmd, sizeof(cmd), "AGGDEL %s", id);
        if (daemon_cmd(cmd, reply, sizeof(reply)) < 0) snprintf(reply, sizeof(reply), "daemon offline");
        char esc[1100], resp[1200]; json_escape(esc, sizeof(esc), reply, strlen(reply));
        snprintf(resp, sizeof(resp), "{\"reply\":\"%s\"}", esc); send_json(r->fd, 200, resp);
        return;
    }

    if (is_post && !strcmp(path, "/api/aggregation-link")) {
        char op[16] = {0}, agg[64] = {0}, fn[64] = {0}, tr[24] = {0}, pc[64] = {0}, target[128] = {0};
        char backup[8] = {0};
        json_get_string(r->body, "op", op, sizeof(op)); json_get_string(r->body, "agg", agg, sizeof(agg));
        json_get_string(r->body, "fn", fn, sizeof(fn)); json_get_string(r->body, "transport", tr, sizeof(tr));
        json_get_string(r->body, "pc", pc, sizeof(pc)); json_get_string(r->body, "target", target, sizeof(target));
        json_get_string(r->body, "backup", backup, sizeof(backup));
        bool input = !strcmp(op, "input-add"), indel = !strcmp(op, "input-del"),
             output = !strcmp(op, "output-add"), del = !strcmp(op, "output-del");
        bool clean = (input || indel || output || del) && agg[0];
        const char *fields[] = { agg, fn, tr, pc, target };
        for (int i = 0; i < 5 && clean; i++) for (const char *c = fields[i]; *c; c++)
            if ((unsigned char)*c < 32 || *c == '|' || *c == '"') clean = false;
        if (!clean || ((input || indel) && !fn[0]) || ((output || del) && (!tr[0] || !pc[0]))) {
            send_json(r->fd, 400, "{\"error\":\"rejected\"}"); return;
        }
        char cmd[420], reply[512];
        if (input) snprintf(cmd, sizeof(cmd), "AGGINPUTADD %s|%s", agg, fn);
        else if (indel) snprintf(cmd, sizeof(cmd), "AGGINPUTDEL %s|%s", agg, fn);
        else if (output) snprintf(cmd, sizeof(cmd), "AGGOUTADD %s|%s|%s|%s|%d", agg, tr, pc, target, atoi(backup));
        else snprintf(cmd, sizeof(cmd), "AGGOUTDEL %s|%s|%s|%s", agg, tr, pc, target);
        if (daemon_cmd(cmd, reply, sizeof(reply)) < 0) snprintf(reply, sizeof(reply), "daemon offline");
        char esc[1100], resp[1200]; json_escape(esc, sizeof(esc), reply, strlen(reply));
        snprintf(resp, sizeof(resp), "{\"reply\":\"%s\"}", esc); send_json(r->fd, 200, resp);
        return;
    }

    if (is_post && !strcmp(path, "/api/pc")) {
        char name[96] = {0}, addr[128] = {0}, os[32] = {0};
        json_get_string(r->body, "name", name, sizeof(name)); json_get_string(r->body, "addr", addr, sizeof(addr));
        json_get_string(r->body, "os", os, sizeof(os));
        bool clean = name[0]; const char *fields[] = { name, addr, os };
        for (int i = 0; i < 3 && clean; i++) for (const char *c = fields[i]; *c; c++)
            if ((unsigned char)*c < 32 || *c == '|' || *c == '"') clean = false;
        if (!clean) { send_json(r->fd, 400, "{\"error\":\"rejected\"}"); return; }
        char cmd[300], reply[512]; snprintf(cmd, sizeof(cmd), "PCNEW %s|%s|%s", name, addr, os);
        if (daemon_cmd(cmd, reply, sizeof(reply)) < 0) snprintf(reply, sizeof(reply), "daemon offline");
        char esc[1100], resp[1200]; json_escape(esc, sizeof(esc), reply, strlen(reply));
        snprintf(resp, sizeof(resp), "{\"reply\":\"%s\"}", esc); send_json(r->fd, 200, resp);
        return;
    }

    if (is_post && !strcmp(path, "/api/link")) {
        /* patchbay link validation/creation — dedicated commands */
        char op[16] = {0}, src[96] = {0}, tr[24] = {0}, pc[48] = {0};
        char target[128] = {0};
        json_get_string(r->body, "op", op, sizeof(op));
        json_get_string(r->body, "src", src, sizeof(src));
        json_get_string(r->body, "transport", tr, sizeof(tr));
        json_get_string(r->body, "pc", pc, sizeof(pc));
        json_get_string(r->body, "target", target, sizeof(target));
        int backup = 0; { char b[8] = {0};
            if (json_get_string(r->body, "backup", b, sizeof(b))) backup = atoi(b); }
        /* strict whitelist + clean characters (the socket is line-based) */
        bool ok = !strcmp(op, "validate") || !strcmp(op, "add") || !strcmp(op, "del");
        const char *fields[] = { src, tr, pc, target };
        for (int i = 0; i < 4 && ok; i++)
            for (const char *c = fields[i]; *c; c++)
                if ((unsigned char)*c < 32 || *c == '|' || *c == '"') ok = false;
        if (!ok || !src[0] || !tr[0] || !pc[0]) {
            send_json(r->fd, 400, "{\"error\":\"rejected\"}");
            return;
        }
        char cmd[400], reply[1024];
        if (!strcmp(op, "validate"))
            snprintf(cmd, sizeof(cmd), "LINKVAL %s|%s|%s|%d", src, tr, pc, backup);
        else if (!strcmp(op, "add"))
            snprintf(cmd, sizeof(cmd), "LINKADD %s|%s|%s|%s|%d", src, tr, pc, target, backup);
        else
            snprintf(cmd, sizeof(cmd), "LINKDEL %s|%s|%s", src, tr, pc);
        if (daemon_cmd(cmd, reply, sizeof(reply)) < 0) {
            send_json(r->fd, 200, "{\"reply\":\"daemon offline\"}");
            return;
        }
        char esc[2200];
        json_escape(esc, sizeof(esc), reply, strlen(reply));
        char resp[2400];
        snprintf(resp, sizeof(resp), "{\"reply\":\"%s\"}", esc);
        send_json(r->fd, 200, resp);
        return;
    }

    if (!strcmp(path, "/api/pcs")) {
        /* raw list from the routing engine, passed to the frontend which
         * knows how to parse it (daemon key=value line format) */
        char kv[8192];
        if (daemon_cmd("PCLIST", kv, sizeof(kv)) < 0) {
            send_json(r->fd, 200, "{\"_daemon\":\"offline\"}");
            return;
        }
        char esc[16400];
        json_escape(esc, sizeof(esc), kv, strlen(kv));
        char *resp = malloc(strlen(esc) + 64);
        snprintf(resp, strlen(esc) + 64, "{\"_daemon\":\"ok\",\"raw\":\"%s\"}", esc);
        send_json(r->fd, 200, resp);
        free(resp);
        return;
    }

    if (is_post && !strcmp(path, "/api/pc-cmd")) {
        /* controlled passthrough of multi-PC engine commands —
         * explicit whitelist, nothing else goes through */
        static const char *const allowed[] = {
            "PCADD ", "PCDEL ", "PCRENAME ", "PCUSB ", "BTPAIR",
            "RELEASEALL", "RESYNC", "PCMETA ", "PCWG ", "PCSSHOK ",
            "PCSELECT ", "PCTR ", "PCEPADD ", "PCEPDEL ",
            "PCCAP ", "PCSTATE", "DEVRESET ",
            NULL
        };
        char cmd[200] = {0};
        json_get_string(r->body, "cmd", cmd, sizeof(cmd));
        bool ok = false;
        for (int i = 0; allowed[i]; i++)
            if (!strncmp(cmd, allowed[i], strlen(allowed[i]))) ok = true;
        for (const char *c = cmd; *c; c++)
            if ((unsigned char)*c < 32) ok = false;
        if (!ok) {
            send_json(r->fd, 400, "{\"error\":\"rejected\"}");
            return;
        }
        char reply[2048];
        if (daemon_cmd(cmd, reply, sizeof(reply)) < 0) {
            send_json(r->fd, 200, "{\"reply\":\"daemon offline\"}");
            return;
        }
        char esc[4200];
        json_escape(esc, sizeof(esc), reply, strlen(reply));
        char resp[4400];
        snprintf(resp, sizeof(resp), "{\"reply\":\"%s\"}", esc);
        send_json(r->fd, 200, resp);
        return;
    }

    if (is_post && !strcmp(path, "/api/pc-remote")) {
        /* remote provisioning over ssh — every op runs pk-remote with a
         * fixed argv; no shell, no arbitrary remote commands */
        static const char *PKREMOTE = "/usr/local/lib/pi-keyboard/pk-remote";
        char op[24] = {0}, pcid[64] = {0}, host[128] = {0}, user[64] = {0};
        char port[8] = "22", pw[128] = {0}, comp[32] = {0}, unit[48] = {0}, wg_ip[32] = {0};
        char act[16] = {0}, target[160] = {0};
        json_get_string(r->body, "op", op, sizeof(op));
        json_get_string(r->body, "pc", pcid, sizeof(pcid));
        json_get_string(r->body, "host", host, sizeof(host));
        json_get_string(r->body, "user", user, sizeof(user));
        json_get_string(r->body, "port", port, sizeof(port));
        json_get_string(r->body, "password", pw, sizeof(pw));
        json_get_string(r->body, "comp", comp, sizeof(comp));
        json_get_string(r->body, "unit", unit, sizeof(unit));
        json_get_string(r->body, "act", act, sizeof(act));
        json_get_string(r->body, "wg_ip", wg_ip, sizeof(wg_ip));
        if (user[0] && host[0]) snprintf(target, sizeof(target), "%s@%s", user, host);

        char *argv[8];
        argv[0] = (char *)PKREMOTE;
        int n = 1;
        bool usepw = false;
        double tmo = 20;

        if (!strcmp(op, "pubkey")) {
            argv[n++] = "pubkey";
        } else if (!strcmp(op, "fingerprint") || !strcmp(op, "trust")) {
            if (!safe_remote_arg(host)) { send_json(r->fd, 400, "{\"error\":\"bad-host\"}"); return; }
            argv[n++] = (char *)op;
            argv[n++] = host;
            argv[n++] = port;
        } else if (!strcmp(op, "key-install")) {
            if (!safe_remote_arg(target) || !pw[0]) { send_json(r->fd, 400, "{\"error\":\"bad-args\"}"); return; }
            argv[n++] = "key-install";
            argv[n++] = target;
            argv[n++] = port;
            usepw = true;
        } else if (!strcmp(op, "probe")) {
            if (!safe_remote_arg(target)) { send_json(r->fd, 400, "{\"error\":\"bad-args\"}"); return; }
            argv[n++] = "probe";
            argv[n++] = target;
            argv[n++] = port;
            usepw = pw[0] != 0;
        } else if (!strcmp(op, "install") || !strcmp(op, "uninstall")) {
            if (!safe_remote_arg(target) || !safe_remote_arg(comp)) { send_json(r->fd, 400, "{\"error\":\"bad-args\"}"); return; }
            argv[n++] = (char *)op;
            argv[n++] = target;
            argv[n++] = comp;
            argv[n++] = port;
            tmo = 120;
        } else if (!strcmp(op, "svc")) {
            if (!safe_remote_arg(target) || !safe_remote_arg(unit) || !safe_remote_arg(act)) {
                send_json(r->fd, 400, "{\"error\":\"bad-args\"}"); return;
            }
            argv[n++] = "svc";
            argv[n++] = target;
            argv[n++] = unit;
            argv[n++] = act;
            argv[n++] = port;
        } else if (!strcmp(op, "secure")) {
            if (!safe_remote_arg(target) || !safe_remote_arg(pcid) || !safe_remote_arg(wg_ip)) {
                send_json(r->fd, 400, "{\"error\":\"bad-args\"}"); return;
            }
            argv[n++] = "secure";
            argv[n++] = target;
            argv[n++] = pcid;
            argv[n++] = wg_ip;
            argv[n++] = port;
            tmo = 180;
        } else {
            send_json(r->fd, 400, "{\"error\":\"bad-op\"}");
            return;
        }
        argv[n] = NULL;

        char out[12288];
        run_capture_pw(argv, usepw ? pw : NULL, out, sizeof(out), tmo);
        memset(pw, 0, sizeof(pw));

        /* post-op bookkeeping toward the daemon */
        if (!strcmp(op, "probe"))
            absorb_probe(pcid, host, user, port, out);
        if (!strcmp(op, "secure") && pcid[0] && wg_ip[0] &&
            strstr(out, "secure=ok")) {
            char cmd[128], rep[512];
            snprintf(cmd, sizeof(cmd), "PCWG %s|%s", pcid, wg_ip);
            daemon_cmd(cmd, rep, sizeof(rep));
        }
        if (pcid[0] && (!strcmp(op, "install") || !strcmp(op, "svc") ||
                        !strcmp(op, "uninstall") || !strcmp(op, "secure"))) {
            /* a managed component changed — re-probe immediately so the
             * install-state tracking reflects the new reality */
            char pargv[6][160];
            char *pav[8];
            snprintf(pargv[0], 160, "%s", PKREMOTE);
            snprintf(pargv[1], 160, "probe");
            snprintf(pargv[2], 160, "%s", target);
            snprintf(pargv[3], 160, "%s", port);
            pav[0] = pargv[0]; pav[1] = pargv[1]; pav[2] = pargv[2];
            pav[3] = pargv[3]; pav[4] = NULL;
            char pout[12288];
            if (target[0] &&
                run_capture(pav, pout, sizeof(pout), 15) > 0)
                absorb_probe(pcid, host, user, port, pout);
            else {
                char cmd[96], rep[256];
                snprintf(cmd, sizeof(cmd), "PCSSHOK %s 1", pcid);
                daemon_cmd(cmd, rep, sizeof(rep));
            }
        }

        char esc[24700];
        json_escape(esc, sizeof(esc), out, strlen(out));
        char *resp = malloc(strlen(esc) + 64);
        snprintf(resp, strlen(esc) + 64, "{\"out\":\"%s\"}", esc);
        send_json(r->fd, 200, resp);
        free(resp);
        return;
    }

    if (!strcmp(path, "/api/logs")) {
        static char logbuf[32768];
        char *argv[] = { "journalctl", "-u", "pkdaemon", "-n", "80", "--no-pager", "-o", "short", NULL };
        size_t len = run_capture(argv, logbuf, sizeof(logbuf), 4.0);
        static char json[40000];
        char *esc = malloc(len * 2 + 16);
        if (!esc) { send_json(r->fd, 500, "{\"error\":\"oom\"}"); return; }
        json_escape(esc, len * 2 + 16, logbuf, len);
        snprintf(json, sizeof(json), "{\"log\":\"%s\"}", esc);
        free(esc);
        send_json(r->fd, 200, json);
        return;
    }

    if (is_post && !strcmp(path, "/api/daemon/restart")) {
        pid_t pid = fork();
        if (pid == 0) {
            execlp("systemctl", "systemctl", "restart", "pkdaemon", (char *)NULL);
            _exit(127);
        }
        send_json(r->fd, 200, "{\"result\":\"restarting\"}");
        return;
    }

    if (!strcmp(path, "/api/update-status")) {
        int running = 0, progress = 0;
        char result[64];
        update_poll(&running, &progress, result, sizeof(result));
        /* include trailing log output */
        char logtail[4096] = {0};
        FILE *f = fopen(UPDATE_LOG, "r");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            long start = sz > 3500 ? sz - 3500 : 0;
            fseek(f, start, SEEK_SET);
            size_t rd = fread(logtail, 1, sizeof(logtail) - 1, f);
            logtail[rd] = 0;
            fclose(f);
        }
        char esc[8192];
        json_escape(esc, sizeof(esc), logtail, strlen(logtail));
        char *resp = malloc(strlen(esc) + 256);
        snprintf(resp, strlen(esc) + 256,
                 "{\"running\":%s,\"progress\":%d,\"result\":\"%s\",\"log\":\"%s\"}",
                 running ? "true" : "false", progress, result, esc);
        send_json(r->fd, 200, resp);
        free(resp);
        return;
    }

    if (is_post && !strcmp(path, "/api/pico/update")) {
        pthread_mutex_lock(&upd_lock);
        bool busy = upd.running;
        pthread_mutex_unlock(&upd_lock);
        if (busy) {
            send_json(r->fd, 409, "{\"error\":\"update already running\"}");
            return;
        }
        if (r->body_len < 1000 || r->body_len > MAX_BODY) {
            send_json(r->fd, 400, "{\"error\":\"bad firmware size\"}");
            return;
        }
        FILE *f = fopen(UPDATE_IMAGE, "wb");
        if (!f) {
            send_json(r->fd, 500, "{\"error\":\"cannot write firmware\"}");
            return;
        }
        fwrite(r->body, 1, r->body_len, f);
        fclose(f);
        update_launch();
        send_json(r->fd, 200, "{\"result\":\"started\"}");
        return;
    }

    if (is_post && !strcmp(path, "/api/password")) {
        char cur[128] = {0}, nw[128] = {0};
        json_get_string(r->body, "current", cur, sizeof(cur));
        json_get_string(r->body, "new", nw, sizeof(nw));
        if (!check_password(cur)) {
            send_json(r->fd, 403, "{\"error\":\"incorrect current password\"}");
            return;
        }
        if (strlen(nw) < 4) {
            send_json(r->fd, 400, "{\"error\":\"password too short (min 4)\"}");
            return;
        }
        if (!strcmp(nw, cur)) {
            send_json(r->fd, 400, "{\"error\":\"the new password must differ\"}");
            return;
        }
        mkdir("/etc/pi-keyboard", 0755);
        char tmp[300];
        snprintf(tmp, sizeof(tmp), "%s.tmp", PASSWORD_FILE);
        char hex[65];
        sha256_hex_str(nw, hex);
        FILE *f = fopen(tmp, "w");
        if (!f) { send_json(r->fd, 500, "{\"error\":\"cannot write\"}"); return; }
        fprintf(f, "%s", hex);
        fclose(f);
        chmod(tmp, 0600);
        rename(tmp, PASSWORD_FILE);
        send_json(r->fd, 200, "{\"result\":\"OK\"}");
        return;
    }

    send_json(r->fd, 404, "{\"error\":\"not found\"}");
}

/* ------------------------------------------------------------------ */
/* connection handling                                                */
/* ------------------------------------------------------------------ */

static void *handle_conn(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    request_t req = { .fd = fd, .body = NULL };
    char *buf = malloc(MAX_HEADER + 1);
    if (!buf) { close(fd); return NULL; }
    size_t total = 0;
    ssize_t r;
    /* read until end of headers */
    while (total < MAX_HEADER) {
        r = read(fd, buf + total, MAX_HEADER - total);
        if (r <= 0) goto done;
        total += (size_t)r;
        buf[total] = 0;
        if (strstr(buf, "\r\n\r\n")) break;
    }
    char *header_end = strstr(buf, "\r\n\r\n");
    if (!header_end) goto done;
    size_t header_len = (size_t)(header_end - buf) + 4;

    /* terminate the header region so strtok_r never touches body bytes
       (binary firmware uploads can contain \r\n sequences) */
    *header_end = 0;

    /* parse request line */
    if (sscanf(buf, "%7s %511s", req.method, req.path) != 2) goto done;
    /* strip query string */
    char *q = strchr(req.path, '?');
    if (q) *q = 0;

    /* headers: authorization + content-length */
    size_t content_length = 0;
    char *saveptr;
    char *line = strtok_r(buf, "\r\n", &saveptr);
    bool first = true;
    while (line) {
        if (!first) {
            if (!strncasecmp(line, "authorization: bearer ", 22)) {
                snprintf(req.auth, sizeof(req.auth), "%s", line + 22);
            } else if (!strncasecmp(line, "content-length:", 15)) {
                content_length = (size_t)atol(line + 15);
                if (content_length > MAX_BODY) content_length = MAX_BODY;
            }
        }
        first = false;
        line = strtok_r(NULL, "\r\n", &saveptr);
    }

    /* body: whatever is already in buf after the headers, then read the rest */
    req.body = malloc(content_length + 1);
    if (!req.body) goto done;
    size_t have = total - header_len;
    if (have > content_length) have = content_length;
    memcpy(req.body, buf + header_len, have);
    size_t blen = have;
    while (blen < content_length) {
        r = read(fd, req.body + blen, content_length - blen);
        if (r <= 0) break;
        blen += (size_t)r;
    }
    req.body[blen] = 0;
    req.body_len = blen;

    if (!strncmp(req.path, "/api/", 5)) {
        route_api(&req);
    } else if (!strcmp(req.method, "GET")) {
        serve_static(fd, req.path);
    } else {
        send_response(fd, 404, "text/plain", "not found", 9);
    }

    free(req.body);
done:
    free(buf);
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    int port = DEFAULT_PORT;
    const char *bind_addr = "127.0.0.1";
    const char *env_port = getenv("PKWEB_PORT");
    if (env_port) port = atoi(env_port);
    const char *env_bind = getenv("PKWEB_BIND");
    if (env_bind) bind_addr = env_bind;
    const char *env_static = getenv("PKWEB_STATIC");
    if (env_static) static_dir = env_static;
    const char *env_flash = getenv("PKWEB_PKFLASH");
    if (env_flash) pkflash_bin = env_flash;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bind") && i + 1 < argc) bind_addr = argv[++i];
        else if (!strcmp(argv[i], "--static") && i + 1 < argc) static_dir = argv[++i];
        else if (!strcmp(argv[i], "--pkflash") && i + 1 < argc) pkflash_bin = argv[++i];
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* children we do not explicitly reap */

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    if (inet_pton(AF_INET, bind_addr, &addr.sin_addr) != 1) {
        fprintf(stderr, "invalid bind address: %s\n", bind_addr);
        return 2;
    }
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(srv, 16) < 0) { perror("listen"); return 1; }
    printf("pkweb listening on %s:%d (static=%s)\n", bind_addr, port, static_dir);

    for (;;) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, handle_conn, (void *)(intptr_t)fd) == 0) {
            pthread_detach(th);
        } else {
            close(fd);
        }
    }
    close(srv);
    return 0;
}

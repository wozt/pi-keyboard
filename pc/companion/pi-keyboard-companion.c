/* pi-keyboard-companion — application compagnon GTK3 pour PC destinataire.
 *
 * - lecture du statut du récepteur pkrecv (/run/pi-keyboard-recv/status)
 * - contrôle du service systemd local
 * - découverte des Zero du lan (broadcast udp/7213)
 * - contrôle du routage multi-PC via l'api http du Zero (même api que le
 *   site web — un seul chemin de contrôle, pas de protocole parallèle)
 * - identifiant persistant de ce pc (machine-id), proposé comme id de pc
 *
 * l'application tourne sans privilège; les actions systemctl dépendent des
 * permissions de l'utilisateur et affichent l'erreur réelle sinon — jamais
 * de faux succès. la fermeture de la fenêtre n'arrête pas la réception:
 * pkrecv est un service systemd indépendant.
 *
 * confidentialité: aucune frappe n'est ni visible ni journalisée ici —
 * le fichier de statut ne contient que des compteurs.
 */
#include <gtk/gtk.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <unistd.h>

static gboolean autostart_enabled(void);
static void on_autostart_toggled(GtkToggleButton *tb, gpointer ud);
static void tray_setup(GtkWidget *win);
#ifdef HAVE_APPINDICATOR
#include <libayatana-appindicator/app-indicator.h>
#endif
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define STATUS_PATH "/run/pi-keyboard-recv/status"
#define CONF_PATH ".config/pi-keyboard-companion.conf"

typedef struct {
    GtkWidget *lb_state, *lb_packets, *lb_quality, *lb_emitter, *lb_age, *lb_dup;
    GtkWidget *bt_start, *bt_stop, *bt_restart;
    GtkWidget *entry_host, *entry_pass;
    GtkWidget *lb_disc;
    GtkWidget *pcs_box;
    GtkWidget *lb_route;
    GtkWidget *bt_single, *bt_broadcast;
    GtkWidget *lb_identity;
    GtkWidget *statusbar;
} ui_t;

static char *read_key(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[256];
    size_t klen = strlen(key);
    out[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, key, klen) && line[klen] == '=') {
            snprintf(out, cap, "%s", line + klen + 1);
            out[strcspn(out, "\n")] = 0;
            break;
        }
    }
    fclose(f);
    return out;
}

/* ---------- configuration persistante simple ---------- */

static void conf_path(char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", getenv("HOME") ? getenv("HOME") : "/tmp", CONF_PATH);
}

static void conf_save(ui_t *ui) {
    char path[512];
    conf_path(path, sizeof(path));
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/.config", getenv("HOME") ? getenv("HOME") : "/tmp");
    mkdir(dir, 0755);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "host=%s\n", gtk_entry_get_text(GTK_ENTRY(ui->entry_host)));
    fclose(f);
}

static void conf_load(ui_t *ui) {
    char path[512], val[128];
    conf_path(path, sizeof(path));
    if (read_key(path, "host", val, sizeof(val)) && val[0])
        gtk_entry_set_text(GTK_ENTRY(ui->entry_host), val);
}

/* ---------- client http minimal vers l'api du zero ----------
 * http/1.0, connexion courte, json simple. suffisant pour l'api locale —
 * pas de tls sur le lan, conforme à la spec. */
static int http_req(const char *host, const char *method, const char *path,
                    const char *token, const char *body, char *out, size_t cap) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, "8080", &hints, &res) != 0 || !res) return -1;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    struct timeval tv = { .tv_sec = 3 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        close(fd); freeaddrinfo(res); return -1;
    }
    freeaddrinfo(res);
    char req[2048];
    int blen = body ? (int)strlen(body) : 0;
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.0\r\nHost: %s\r\n%s%s%s%sContent-Length: %d\r\n\r\n%s",
                     method, path, host,
                     token && token[0] ? "Authorization: Bearer " : "",
                     token && token[0] ? token : "",
                     token && token[0] ? "\r\n" : "",
                     blen ? "Content-Type: application/json\r\n" : "",
                     blen, body ? body : "");
    if (write(fd, req, (size_t)n) < 0) { close(fd); return -1; }
    /* réponse: sauter les en-têtes, garder le corps */
    size_t total = 0;
    static char buf[32768];
    for (;;) {
        ssize_t r = read(fd, buf + total, sizeof(buf) - 1 - total);
        if (r <= 0) break;
        total += (size_t)r;
        if (total >= sizeof(buf) - 1) break;
    }
    close(fd);
    buf[total] = 0;
    char *sep = strstr(buf, "\r\n\r\n");
    if (!sep) return -1;
    snprintf(out, cap, "%s", sep + 4);
    return 0;
}

/* extraction naive d'un champ json string — suffisant pour l'api pkweb */
static int json_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') { out[n++] = '\n'; p++; continue; }
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return 1;
}

static void set_state_markup(GtkWidget *w, gboolean ok, const char *text);

/* ---------- service pkrecv local ---------- */

static void service_state(char *out, size_t cap) {
    FILE *p = popen("systemctl is-active pkrecv 2>/dev/null", "r");
    if (!p) { snprintf(out, cap, "inconnu"); return; }
    if (!fgets(out, (int)cap, p)) snprintf(out, cap, "inconnu");
    out[strcspn(out, "\n")] = 0;
    pclose(p);
}

static gboolean refresh(gpointer data) {
    ui_t *ui = data;
    char val[128], state[64], buf[512];
    service_state(state, sizeof(state));
    snprintf(buf, sizeof(buf), "%s", state);
    set_state_markup(ui->lb_state, !strcmp(state, "active"), buf);

    if (!read_key(STATUS_PATH, "packets", val, sizeof(val))) {
        set_state_markup(ui->lb_packets, FALSE, "pas de statut — récepteur arrêté");
        gtk_label_set_text(GTK_LABEL(ui->lb_quality), "—");
        gtk_label_set_text(GTK_LABEL(ui->lb_emitter), "—");
        gtk_label_set_text(GTK_LABEL(ui->lb_age), "—");
        return G_SOURCE_CONTINUE;
    }
    char gaps[64], reordered[64], stale[64], dup[64], sessions[64], emitters[64];
    read_key(STATUS_PATH, "gaps", gaps, sizeof(gaps));
    read_key(STATUS_PATH, "reordered", reordered, sizeof(reordered));
    read_key(STATUS_PATH, "stale", stale, sizeof(stale));
    read_key(STATUS_PATH, "duplicates", dup, sizeof(dup));
    read_key(STATUS_PATH, "sessions", sessions, sizeof(sessions));
    read_key(STATUS_PATH, "emitters", emitters, sizeof(emitters));
    snprintf(buf, sizeof(buf), "<b>%s</b> paquets · %s sessions · %s émetteurs", val, sessions, emitters);
    gtk_label_set_markup(GTK_LABEL(ui->lb_packets), buf);
    {
        long g = atol(gaps);
        const char *col = g == 0 ? "#4ecb8d" : "#e0a64e";
        snprintf(buf, sizeof(buf),
                 "<span foreground='%s'>%s trous</span> · %s réordonnés · %s duplicatas ignorés · %s obsolètes",
                 col, gaps, reordered, dup, stale);
        gtk_label_set_markup(GTK_LABEL(ui->lb_quality), buf);
    }
    char em[64], gen[64];
    read_key(STATUS_PATH, "emitter", em, sizeof(em));
    read_key(STATUS_PATH, "generation", gen, sizeof(gen));
    snprintf(buf, sizeof(buf), "%s · génération %s", em, gen);
    gtk_label_set_text(GTK_LABEL(ui->lb_emitter), buf);
    char age[64];
    read_key(STATUS_PATH, "last_packet_age_ms", age, sizeof(age));
    {
        long ms = atol(age);
        if (ms > 60000)
            snprintf(buf, sizeof(buf), "il y a %ld min — normal si vous êtes en filaire", ms / 60000);
        else if (ms > 1000)
            snprintf(buf, sizeof(buf), "il y a %ld s", ms / 1000);
        else
            snprintf(buf, sizeof(buf), "<span foreground='#4ecb8d'>en direct</span> (%s ms)", age);
        gtk_label_set_markup(GTK_LABEL(ui->lb_age), buf);
    }
    return G_SOURCE_CONTINUE;
}

static void run_ctl(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    const char *action = w == ui->bt_start ? "start" : w == ui->bt_stop ? "stop" : "restart";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "systemctl %s pkrecv 2>&1", action);
    FILE *p = popen(cmd, "r");
    char err[256] = "";
    if (p) {
        if (!fgets(err, sizeof(err), p)) err[0] = 0;
        pclose(p);
    }
    if (err[0]) {
        GtkWidget *d = gtk_message_dialog_new(NULL, 0, GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                                              "systemctl: %s", err);
        gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
    }
    refresh(ui);
}

/* ---------- découverte des zero sur le lan ---------- */

/* version simple et sûre: découverte synchrone rapide dans le handler —
 * le broadcast udp local répond en quelques ms, timeout 300ms */
static void do_discover(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(7213);
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(fd, "PKDISCOVER", 10, 0, (struct sockaddr *)&dst, sizeof(dst));
    char found[1024] = "";
    int cnt = 0;
    for (;;) {
        char buf[256];
        struct sockaddr_in src = {0};
        socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &sl);
        if (n <= 0) break;
        buf[n] = 0;
        if (strncmp(buf, "PKZERO|", 7)) continue;
        char ip[64];
        snprintf(ip, sizeof(ip), "%s", inet_ntoa(src.sin_addr));
        char line[256];
        snprintf(line, sizeof(line), "%s (%s)  ", buf + 7, ip);
        if (!strstr(found, ip)) {
            strncat(found, line, sizeof(found) - strlen(found) - 1);
            cnt++;
        }
    }
    close(fd);
    gtk_label_set_text(GTK_LABEL(ui->lb_disc), cnt ? found : "aucun zero trouvé");
}

/* ---------- contrôle du routage via l'api http ---------- */

static char g_token[128];

static int zero_post(ui_t *ui, const char *path, const char *body, char *out, size_t cap) {
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_host));
    return http_req(host, "POST", path, g_token, body, out, cap);
}

static void set_status(ui_t *ui, const char *msg) {
    gtk_label_set_text(GTK_LABEL(ui->statusbar), msg);
}

/* parse le format lignes du daemon (dans le champ "raw" de /api/pcs) et
 * reconstruit la liste des pc dans l'ui */
static void refresh_pcs(ui_t *ui) {
    /* vider la liste */
    GList *children = gtk_container_get_children(GTK_CONTAINER(ui->pcs_box));
    for (GList *c = children; c; c = c->next) gtk_widget_destroy(GTK_WIDGET(c->data));
    g_list_free(children);

    char out[32768], raw[16384];
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_host));
    if (http_req(host, "GET", "/api/pcs", g_token, NULL, out, sizeof(out)) < 0) {
        set_status(ui, "zero injoignable");
        return;
    }
    if (!json_str(out, "raw", raw, sizeof(raw))) {
        set_status(ui, "daemon hors ligne ou non authentifié");
        return;
    }
    /* lignes: routemode=, activepc=, pc=..., ep… */
    char *save = NULL;
    char rm[64] = "?", ap[64] = "?";
    char *lines[64];
    int nl = 0;
    for (char *ln = strtok_r(raw, "\n", &save); ln && nl < 64; ln = strtok_r(NULL, "\n", &save))
        lines[nl++] = ln;
    for (int i = 0; i < nl; i++) {
        if (!strncmp(lines[i], "routemode=", 10)) snprintf(rm, sizeof(rm), "%s", lines[i] + 10);
        if (!strncmp(lines[i], "activepc=", 9)) snprintf(ap, sizeof(ap), "%s", lines[i] + 9);
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "mode : %s — pc actif : %s",
             !strcmp(rm, "broadcast") ? "diffusion multi-pc" : "pc unique", ap);
    gtk_label_set_text(GTK_LABEL(ui->lb_route), buf);

    char curid[64] = "";
    for (int i = 0; i < nl; i++) {
        if (!strncmp(lines[i], "pc=", 3)) {
            /* pc=<id>|name=<n>|usb=<u>|broadcast=<b>|cur=<c> */
            char id[64] = "", name[96] = "";
            int cur = -1, bcast = 0, usb = 0;
            char *toksave = NULL;
            char *tmp = strdup(lines[i] + 3);
            for (char *t = strtok_r(tmp, "|", &toksave); t; t = strtok_r(NULL, "|", &toksave)) {
                if (!strncmp(t, "pc=", 3)) {}
                else if (!strncmp(t, "name=", 5)) snprintf(name, sizeof(name), "%s", t + 5);
                else if (!strncmp(t, "usb=", 4)) usb = t[4] == '1';
                else if (!strncmp(t, "broadcast=", 10)) bcast = t[10] == '1';
                else if (!strncmp(t, "cur=", 4)) cur = atoi(t + 4);
            }
            /* premier token = id lui-même (pc=xxx|...) */
            snprintf(id, sizeof(id), "%s", lines[i] + 3);
            char *pipe = strchr(id, '|');
            if (pipe) *pipe = 0;
            free(tmp);
            snprintf(curid, sizeof(curid), "%s", id);

            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            char label[512];
            snprintf(label, sizeof(label), "%s%s%s%s",
                     name[0] ? name : id,
                     cur != -1 ? "  ●" : "",
                     usb ? "  [usb]" : "",
                     bcast ? "  [diffusion]" : "");
            GtkWidget *lb = gtk_label_new(label);
            gtk_label_set_xalign(GTK_LABEL(lb), 0);
            gtk_box_pack_start(GTK_BOX(row), lb, TRUE, TRUE, 0);
            gtk_container_add(GTK_CONTAINER(ui->pcs_box), row);
        } else if (!strncmp(lines[i], "  ep", 4) && curid[0]) {
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            char label[512];
            snprintf(label, sizeof(label), "    %s", lines[i] + 2);
            GtkWidget *lb = gtk_label_new(label);
            gtk_label_set_xalign(GTK_LABEL(lb), 0);
            gtk_box_pack_start(GTK_BOX(row), lb, TRUE, TRUE, 0);
            gtk_container_add(GTK_CONTAINER(ui->pcs_box), row);
        }
    }
    gtk_widget_show_all(ui->pcs_box);
    set_status(ui, "ok");
}

static void on_connect(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    const char *pass = gtk_entry_get_text(GTK_ENTRY(ui->entry_pass));
    if (!pass[0])
        set_status(ui, "entrez le mot de passe web du zero (défaut : changeme)");
    snprintf(g_token, sizeof(g_token), "%s", pass);
    conf_save(ui);
    refresh_pcs(ui);
}

static void on_routemode(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    const char *m = w == ui->bt_broadcast ? "broadcast" : "single";
    char body[128], out[4096];
    snprintf(body, sizeof(body), "{\"cmd\":\"ROUTEMODE %s\"}", m);
    if (zero_post(ui, "/api/pc-cmd", body, out, sizeof(out)) == 0)
        refresh_pcs(ui);
    else set_status(ui, "zero injoignable");
}

static void on_activate_pc(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    const char *id = g_object_get_data(G_OBJECT(w), "pcid");
    char body[256], out[4096];
    snprintf(body, sizeof(body), "{\"cmd\":\"PCACTIVE %s\"}", id);
    if (zero_post(ui, "/api/pc-cmd", body, out, sizeof(out)) == 0)
        refresh_pcs(ui);
}

static void open_web(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_host));
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "xdg-open 'http://%s:8080' >/dev/null 2>&1 &", host);
    if (system(cmd)) { /* best effort */ }
}

/* ---------- interface ---------- */

/* ligne étiquette + valeur : l'étiquette explique, la valeur est colorée
 * selon l'état — présentation homogène dans toute l'application */
static GtkWidget *row_pair(GtkWidget *grid, int row, const char *label,
                           GtkWidget **store, const char *tooltip) {
    GtkWidget *l = gtk_label_new(NULL);
    char m[256];
    snprintf(m, sizeof(m), "<span foreground='#7d8aa0'>%s</span>", label);
    gtk_label_set_markup(GTK_LABEL(l), m);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    *store = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(*store), 0);
    gtk_label_set_selectable(GTK_LABEL(*store), TRUE);
    if (tooltip) gtk_widget_set_tooltip_text(GTK_WIDGET(*store), tooltip);
    gtk_grid_attach(GTK_GRID(grid), *store, 1, row, 2, 1);
    return *store;
}

/* point d'état coloré + texte en markup pango */
static void set_state_markup(GtkWidget *w, gboolean ok, const char *text) {
    char m[512];
    snprintf(m, sizeof(m), "<span foreground='%s'>●</span> %s",
             ok ? "#4ecb8d" : "#e06c6c", text);
    gtk_label_set_markup(GTK_LABEL(w), m);
}

static void activate(GtkApplication *app, gpointer data) {
    (void)data;
    ui_t *ui = g_new0(ui_t, 1);

    GtkWidget *win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win), "pi-keyboard — compagnon");
    gtk_window_set_icon_name(GTK_WINDOW(win), "pi-keyboard");
    gtk_window_set_default_size(GTK_WINDOW(win), 400, -1);
    gtk_container_set_border_width(GTK_CONTAINER(win), 8);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_add(GTK_CONTAINER(win), vbox);

    /* --- récepteur local --- */
    GtkWidget *fr_rx = gtk_frame_new("Réception sans fil sur ce PC");
    gtk_box_pack_start(GTK_BOX(vbox), fr_rx, FALSE, FALSE, 0);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 3);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 6);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 6);
    gtk_container_add(GTK_CONTAINER(fr_rx), grid);

    int row = 0;
    row_pair(grid, row++, "Service pkrecv", &ui->lb_state,
             "état du service de réception des événements sans fil sur ce pc");
    row_pair(grid, row++, "Réception", &ui->lb_packets,
             "paquets hid reçus, sessions udp v2 suivies, émetteurs connus");
    row_pair(grid, row++, "Qualité de transmission", &ui->lb_quality,
             "trous = paquets perdus · réordonnés = arrivés dans le désordre ·\n"
             "duplicatas ignorés = protection souris/clavier · obsolètes = trop vieux");
    row_pair(grid, row++, "Session courante", &ui->lb_emitter,
             "identifiant de l'émetteur et génération de session —\n"
             "la génération change à chaque redémarrage du zero");
    row_pair(grid, row++, "Dernière activité", &ui->lb_age,
             "l'usb filaire étant prioritaire, le sans fil peut rester\n"
             "silencieux longtemps en fonctionnement normal");

    ui->bt_start = gtk_button_new_with_label("Démarrer");
    ui->bt_stop = gtk_button_new_with_label("Arrêter");
    ui->bt_restart = gtk_button_new_with_label("Redémarrer");
    g_signal_connect(ui->bt_start, "clicked", G_CALLBACK(run_ctl), ui);
    g_signal_connect(ui->bt_stop, "clicked", G_CALLBACK(run_ctl), ui);
    g_signal_connect(ui->bt_restart, "clicked", G_CALLBACK(run_ctl), ui);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_start, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_stop, 1, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_restart, 2, row++, 1, 1);

    /* --- zero / routage --- */
    GtkWidget *fr_zero = gtk_frame_new("Contrôle du Zero — routage multi-PC");
    gtk_box_pack_start(GTK_BOX(vbox), fr_zero, FALSE, FALSE, 0);
    GtkWidget *zgrid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(zgrid), 3);
    gtk_grid_set_column_spacing(GTK_GRID(zgrid), 6);
    gtk_container_set_border_width(GTK_CONTAINER(zgrid), 6);
    gtk_container_add(GTK_CONTAINER(fr_zero), zgrid);

    int zr = 0;
    gtk_grid_attach(GTK_GRID(zgrid), gtk_label_new("hôte :"), 0, zr, 1, 1);
    ui->entry_host = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(ui->entry_host), "192.168.2.62");
    gtk_grid_attach(GTK_GRID(zgrid), ui->entry_host, 1, zr, 2, 1);
    zr++;
    GtkWidget *lpass = gtk_label_new("mot de passe web :");
    gtk_grid_attach(GTK_GRID(zgrid), lpass, 0, zr, 1, 1);
    ui->entry_pass = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(ui->entry_pass), FALSE);
    gtk_widget_set_tooltip_text(ui->entry_pass,
        "mot de passe de l'interface web du zero — PAS votre mot de passe linux.\n"
        "à la première installation c'est « changeme » ; l'interface web exige\n"
        "de le changer à la première connexion.");
    gtk_grid_attach(GTK_GRID(zgrid), ui->entry_pass, 1, zr, 1, 1);
    GtkWidget *btconn = gtk_button_new_with_label("Connexion");
    g_signal_connect(btconn, "clicked", G_CALLBACK(on_connect), ui);
    gtk_grid_attach(GTK_GRID(zgrid), btconn, 2, zr++, 1, 1);

    GtkWidget *hint = gtk_label_new("");
    gtk_label_set_markup(GTK_LABEL(hint),
        "<span foreground='#7d8aa0' size='small'>ce mot de passe est celui de l'interface web du zero "
        "(défaut usine : changeme) —\npas votre mot de passe de session linux</span>");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_grid_attach(GTK_GRID(zgrid), hint, 0, zr++, 3, 1);

    GtkWidget *cbauto = gtk_check_button_new_with_label("lancer le compagnon automatiquement à la connexion");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cbauto), autostart_enabled());
    g_signal_connect(cbauto, "toggled", G_CALLBACK(on_autostart_toggled), NULL);
    gtk_grid_attach(GTK_GRID(zgrid), cbauto, 0, zr++, 3, 1);

    GtkWidget *btdisc = gtk_button_new_with_label("Découvrir les zero");
    g_signal_connect(btdisc, "clicked", G_CALLBACK(do_discover), ui);
    gtk_grid_attach(GTK_GRID(zgrid), btdisc, 0, zr, 1, 1);
    ui->lb_disc = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_disc), 0);
    gtk_grid_attach(GTK_GRID(zgrid), ui->lb_disc, 1, zr++, 2, 1);

    ui->lb_route = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_route), 0);
    gtk_grid_attach(GTK_GRID(zgrid), ui->lb_route, 0, zr++, 3, 1);

    ui->bt_single = gtk_button_new_with_label("PC unique");
    ui->bt_broadcast = gtk_button_new_with_label("Diffusion");
    g_signal_connect(ui->bt_single, "clicked", G_CALLBACK(on_routemode), ui);
    g_signal_connect(ui->bt_broadcast, "clicked", G_CALLBACK(on_routemode), ui);
    gtk_grid_attach(GTK_GRID(zgrid), ui->bt_single, 0, zr, 1, 1);
    gtk_grid_attach(GTK_GRID(zgrid), ui->bt_broadcast, 1, zr++, 1, 1);

    ui->pcs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_grid_attach(GTK_GRID(zgrid), ui->pcs_box, 0, zr++, 3, 1);

    GtkWidget *btweb = gtk_button_new_with_label("Interface web complète");
    g_signal_connect(btweb, "clicked", G_CALLBACK(open_web), ui);
    gtk_grid_attach(GTK_GRID(zgrid), btweb, 0, zr++, 3, 1);

    /* --- identité de ce pc --- */
    GtkWidget *fr_id = gtk_frame_new("Identité de ce PC");
    gtk_box_pack_start(GTK_BOX(vbox), fr_id, FALSE, FALSE, 0);
    ui->lb_identity = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_identity), 0);
    gtk_widget_set_margin_start(ui->lb_identity, 6); gtk_widget_set_margin_end(ui->lb_identity, 6);
    gtk_container_add(GTK_CONTAINER(fr_id), ui->lb_identity);
    {
        char mid[128] = "inconnu";
        FILE *f = fopen("/etc/machine-id", "r");
        if (f) {
            if (!fgets(mid, sizeof(mid), f)) strcpy(mid, "inconnu");
            fclose(f);
        }
        mid[strcspn(mid, "\n")] = 0;
        char hostn[128] = "pc";
        gethostname(hostn, sizeof(hostn) - 1);
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "nom proposé : %s\nmachine-id : %.12s…\n"
                 "associez ce pc dans l'onglet « PC & Routage » de l'interface web",
                 hostn, mid);
        gtk_label_set_text(GTK_LABEL(ui->lb_identity), buf);
    }

    ui->statusbar = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->statusbar), 0);
    gtk_box_pack_start(GTK_BOX(vbox), ui->statusbar, FALSE, FALSE, 0);

    conf_load(ui);
    g_timeout_add(1000, refresh, ui);
    refresh(ui);
#ifdef HAVE_APPINDICATOR
    tray_setup(win);
#endif
    gtk_widget_show_all(win);
    (void)on_activate_pc;
}


/* ---------- démarrage automatique ---------- */
#define AUTOSTART_NAME "pi-keyboard-companion.desktop"
static char *autostart_path(void) {
    return g_build_filename(g_get_user_config_dir(), "autostart", AUTOSTART_NAME, NULL);
}
static gboolean autostart_enabled(void) {
    char *p = autostart_path();
    gboolean r = g_file_test(p, G_FILE_TEST_EXISTS);
    g_free(p);
    return r;
}
static void autostart_set(gboolean on) {
    char *p = autostart_path();
    if (on) {
        g_mkdir_with_parents(g_path_get_dirname(p), 0755);
        char exe[1024] = {0};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        const char *cmd = n > 0 ? exe : "pi-keyboard-companion";
        char *content = g_strdup_printf(
            "[Desktop Entry]\nType=Application\nName=pi-keyboard companion\n"
            "Exec=%s\nX-GNOME-Autostart-enabled=true\n", cmd);
        g_file_set_contents(p, content, -1, NULL);
        g_free(content);
    } else {
        g_remove(p);
    }
    g_free(p);
}
static void on_autostart_toggled(GtkToggleButton *tb, gpointer ud) {
    (void)ud;
    autostart_set(gtk_toggle_button_get_active(tb));
}

/* ---------- zone de notification ---------- */
#ifdef HAVE_APPINDICATOR
static AppIndicator *g_indicator = NULL;
static GtkWidget *g_mainwin = NULL;
static void tray_show(GtkMenuItem *it, gpointer ud) {
    (void)it; (void)ud;
    gtk_window_present(GTK_WINDOW(g_mainwin));
}
static void tray_quit(GtkMenuItem *it, gpointer ud) {
    (void)it; (void)ud;
    gtk_main_quit();
}
static void tray_setup(GtkWidget *win) {
    g_mainwin = win;
    g_indicator = app_indicator_new("pi-keyboard-companion", "pi-keyboard",
                                    APP_INDICATOR_CATEGORY_HARDWARE);
    const char *home = g_get_home_dir();
    if (home) {
        char *ip = g_build_filename(home, ".local", "share", "icons", NULL);
        app_indicator_set_icon_theme_path(g_indicator, ip);
        g_free(ip);
    }
    app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(g_indicator, "pi-keyboard");
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *mshow = gtk_menu_item_new_with_label("Afficher le compagnon");
    g_signal_connect(mshow, "activate", G_CALLBACK(tray_show), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mshow);
    GtkWidget *mquit = gtk_menu_item_new_with_label("Quitter");
    g_signal_connect(mquit, "activate", G_CALLBACK(tray_quit), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mquit);
    gtk_widget_show_all(menu);
    app_indicator_set_menu(g_indicator, GTK_MENU(menu));
}
#endif

int main(int argc, char **argv) {
    gtk_window_set_default_icon_name("pi-keyboard");
    GtkApplication *app = gtk_application_new("dev.wozt.pi-keyboard-companion", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return rc;
}

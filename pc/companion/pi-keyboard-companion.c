/* pi-keyboard-companion — application compagnon GTK3 pour PC destinataire.
 *
 * squelette 0004-B: lecture du statut du récepteur pkrecv (fichier
 * /run/pi-keyboard-recv/status, compteurs uniquement), contrôle du
 * service systemd, accès à l'interface web du Zero.
 *
 * l'application tourne sans privilège; les actions systemctl dépendent
 * des permissions de l'utilisateur (polkit) et affichent l'erreur
 * réelle sinon — jamais de faux succès. */
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define STATUS_PATH "/run/pi-keyboard-recv/status"

typedef struct {
    GtkWidget *lb_state;
    GtkWidget *lb_packets;
    GtkWidget *lb_quality;
    GtkWidget *lb_emitter;
    GtkWidget *lb_age;
    GtkWidget *entry_zero;
    GtkWidget *bt_start;
    GtkWidget *bt_stop;
    GtkWidget *bt_restart;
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

static void service_state(char *out, size_t cap) {
    FILE *p = popen("systemctl is-active pkrecv 2>/dev/null", "r");
    if (!p) { snprintf(out, cap, "inconnu"); return; }
    if (!fgets(out, (int)cap, p)) snprintf(out, cap, "inconnu");
    out[strcspn(out, "\n")] = 0;
    pclose(p);
}

static gboolean refresh(gpointer data) {
    ui_t *ui = data;
    char val[128], state[64];
    service_state(state, sizeof(state));
    char buf[256];
    snprintf(buf, sizeof(buf), "service pkrecv : %s", state);
    gtk_label_set_text(GTK_LABEL(ui->lb_state), buf);

    if (!read_key(STATUS_PATH, "packets", val, sizeof(val))) {
        gtk_label_set_text(GTK_LABEL(ui->lb_packets), "pas de statut — récepteur arrêté");
        gtk_label_set_text(GTK_LABEL(ui->lb_quality), "");
        gtk_label_set_text(GTK_LABEL(ui->lb_emitter), "");
        gtk_label_set_text(GTK_LABEL(ui->lb_age), "");
        return G_SOURCE_CONTINUE;
    }
    char gaps[64], reordered[64], stale[64];
    read_key(STATUS_PATH, "gaps", gaps, sizeof(gaps));
    read_key(STATUS_PATH, "reordered", reordered, sizeof(reordered));
    read_key(STATUS_PATH, "stale", stale, sizeof(stale));
    snprintf(buf, sizeof(buf), "paquets reçus : %s", val);
    gtk_label_set_text(GTK_LABEL(ui->lb_packets), buf);
    snprintf(buf, sizeof(buf), "trous : %s   réordonnés : %s   obsolètes : %s", gaps, reordered, stale);
    gtk_label_set_text(GTK_LABEL(ui->lb_quality), buf);
    char em[64], gen[64];
    read_key(STATUS_PATH, "emitter", em, sizeof(em));
    read_key(STATUS_PATH, "generation", gen, sizeof(gen));
    snprintf(buf, sizeof(buf), "émetteur : %s   génération : %s", em, gen);
    gtk_label_set_text(GTK_LABEL(ui->lb_emitter), buf);
    char age[64];
    read_key(STATUS_PATH, "last_packet_age_ms", age, sizeof(age));
    snprintf(buf, sizeof(buf), "dernier paquet il y a : %s ms", age);
    gtk_label_set_text(GTK_LABEL(ui->lb_age), buf);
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

static void open_web(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_zero));
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "xdg-open 'http://%s:8080' >/dev/null 2>&1 &", host);
    if (system(cmd)) { /* best effort */ }
}

static void activate(GtkApplication *app, gpointer data) {
    (void)data;
    ui_t *ui = g_new0(ui_t, 1);

    GtkWidget *win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win), "pi-keyboard — compagnon");
    gtk_window_set_default_size(GTK_WINDOW(win), 340, -1);
    gtk_container_set_border_width(GTK_CONTAINER(win), 8);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 6);
    gtk_container_add(GTK_CONTAINER(win), grid);

    int row = 0;
    ui->lb_state = gtk_label_new("…");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_state), 0);
    gtk_grid_attach(GTK_GRID(grid), ui->lb_state, 0, row++, 3, 1);

    ui->lb_packets = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_packets), 0);
    gtk_grid_attach(GTK_GRID(grid), ui->lb_packets, 0, row++, 3, 1);

    ui->lb_quality = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_quality), 0);
    gtk_grid_attach(GTK_GRID(grid), ui->lb_quality, 0, row++, 3, 1);

    ui->lb_emitter = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_emitter), 0);
    gtk_grid_attach(GTK_GRID(grid), ui->lb_emitter, 0, row++, 3, 1);

    ui->lb_age = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_age), 0);
    gtk_grid_attach(GTK_GRID(grid), ui->lb_age, 0, row++, 3, 1);

    gtk_grid_attach(GTK_GRID(grid), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), 0, row++, 3, 1);

    ui->bt_start = gtk_button_new_with_label("Démarrer");
    ui->bt_stop = gtk_button_new_with_label("Arrêter");
    ui->bt_restart = gtk_button_new_with_label("Redémarrer");
    g_signal_connect(ui->bt_start, "clicked", G_CALLBACK(run_ctl), ui);
    g_signal_connect(ui->bt_stop, "clicked", G_CALLBACK(run_ctl), ui);
    g_signal_connect(ui->bt_restart, "clicked", G_CALLBACK(run_ctl), ui);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_start, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_stop, 1, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_restart, 2, row++, 1, 1);

    gtk_grid_attach(GTK_GRID(grid), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), 0, row++, 3, 1);

    GtkWidget *lbzero = gtk_label_new("Zero :");
    gtk_grid_attach(GTK_GRID(grid), lbzero, 0, row, 1, 1);
    ui->entry_zero = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(ui->entry_zero), "192.168.2.62");
    gtk_grid_attach(GTK_GRID(grid), ui->entry_zero, 1, row, 1, 1);
    GtkWidget *btweb = gtk_button_new_with_label("Interface web");
    g_signal_connect(btweb, "clicked", G_CALLBACK(open_web), ui);
    gtk_grid_attach(GTK_GRID(grid), btweb, 2, row++, 1, 1);

    g_timeout_add(1000, refresh, ui);
    refresh(ui);
    gtk_widget_show_all(win);
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("dev.wozt.pi-keyboard-companion", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return rc;
}

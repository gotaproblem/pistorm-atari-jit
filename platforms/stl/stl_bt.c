/*
 * stl_bt.c - see stl_bt.h.
 */
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "stl.h"
#include "stl_bt.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

/* the window: the Pi status window's frame */
#define WX 4
#define WY 1
#define WW 632
#define WH 186
#define RH 10
#define BTN_W 112
#define FOOT_Y (WY + WH - 18)
#define LIST_Y (WY + 28)
#define NV 11                          /* device rows on screen          */
#define MSG_Y (LIST_Y + NV * RH + 4)   /* two lines of progress          */

#define MAX_DEV 48
#define SCAN_S 12
#define LIST_EVERY_S 5

enum { K_PAD = 0, K_KBD, K_MOUSE, K_UNK, K_HIDE };
static const char *const kind_name[] = { "controller", "keyboard", "mouse", "device" };

struct dev {
    char mac[18], name[40];
    int  paired, connected, kind;
};

enum { J_NONE = 0, J_LIST, J_SCAN, J_PAIR, J_CONNECT, J_DISCONNECT, J_REMOVE };
static const char *const job_name[] = {
    "", "Reading the list", "Scanning", "Pairing", "Connecting", "Disconnecting", "Forgetting"
};

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
/* shared with the job thread (under mu) */
static struct dev devs[MAX_DEV];
static int ndev, changed, job;
static char job_mac[18];
static char msg[2][96];                 /* the latest two lines of progress */
static double job_t0, last_list;
/* the screen's own */
static int open_, sel, top, forget_armed;
static struct dev vis[MAX_DEV];         /* what is listed, in list order   */
static int nvis;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* the scripts: STL_BT_TOOLS, else tools/ beside the stl binary */
static const char *tools(void)
{
    static char dir[512];
    const char *d = getenv("STL_BT_TOOLS");
    if (d && *d)
        return d;
    if (!dir[0]) {
        char exe[480];
        ssize_t l = readlink("/proc/self/exe", exe, sizeof exe - 1);
        char *sl = l > 0 ? (exe[l] = '\0', strrchr(exe, '/')) : NULL;
        if (sl) { *sl = '\0'; snprintf(dir, sizeof dir, "%s/tools", exe); }
        else snprintf(dir, sizeof dir, "tools");
    }
    return dir;
}

static void say(const char *s)          /* call with mu held */
{
    snprintf(msg[0], sizeof msg[0], "%s", msg[1]);
    snprintf(msg[1], sizeof msg[1], "%s", s);
    changed = 1;
}

/* what kind of thing it is: BlueZ's Icon, else its name */
static int kind_of(const char *icon, const char *name, int paired)
{
    if (!strcmp(icon, "input-gaming")) return K_PAD;
    if (!strcmp(icon, "input-keyboard")) return K_KBD;
    if (!strcmp(icon, "input-mouse") || !strcmp(icon, "input-tablet")) return K_MOUSE;
    static const char *const padword[] = {
        "controller", "gamepad", "joy", "pad", "xbox", "8bitdo", "dualshock",
        "dualsense", "pro controller", "stadia", "nimbus", "ipega", "gamesir", NULL
    };
    for (int i = 0; padword[i]; i++)
        if (strcasestr(name, padword[i]))
            return K_PAD;
    if (!strncmp(icon, "input-", 6)) return K_UNK;
    /* nothing said what it is: show it only if it is paired already */
    return !strcmp(icon, "-") && paired ? K_UNK : K_HIDE;
}

/* one "D mac paired connected icon name" line */
static int parse_dev(char *l, struct dev *d)
{
    char *f[6];
    int n = 0;
    for (char *p = l; n < 6; ) {
        f[n++] = p;
        char *t = strchr(p, '\t');
        if (!t) break;
        *t = '\0';
        p = t + 1;
    }
    if (n < 6 || strcmp(f[0], "D"))
        return 0;
    char *e = f[5] + strlen(f[5]);
    while (e > f[5] && (e[-1] == '\n' || e[-1] == '\r')) *--e = '\0';
    snprintf(d->mac, sizeof d->mac, "%s", f[1]);
    snprintf(d->name, sizeof d->name, "%s", f[5]);
    d->paired = !strcmp(f[2], "yes");
    d->connected = !strcmp(f[3], "yes");
    d->kind = kind_of(f[4], f[5], d->paired);
    /* BlueZ names a device it has no name for by its address, dashed */
    if (strlen(d->name) == 17 && d->name[2] == '-' && d->kind == K_HIDE)
        return 0;
    return d->kind != K_HIDE;
}

static void *job_main(void *arg)
{
    (void)arg;
    char cmd[256];
    pthread_mutex_lock(&mu);
    const int j = job;
    char mac[18];
    snprintf(mac, sizeof mac, "%s", job_mac);
    pthread_mutex_unlock(&mu);

    switch (j) {
    case J_LIST:  snprintf(cmd, sizeof cmd, "bash %s/stl-bt.sh list 2>&1", tools()); break;
    case J_SCAN:  snprintf(cmd, sizeof cmd, "bash %s/stl-bt.sh scan %d 2>&1", tools(), SCAN_S); break;
    case J_PAIR:  snprintf(cmd, sizeof cmd, "bash %s/pair-gamepad.sh %s 2>&1", tools(), mac); break;
    case J_CONNECT:    snprintf(cmd, sizeof cmd, "bash %s/stl-bt.sh connect %s 2>&1", tools(), mac); break;
    case J_DISCONNECT: snprintf(cmd, sizeof cmd, "bash %s/stl-bt.sh disconnect %s 2>&1", tools(), mac); break;
    default:           snprintf(cmd, sizeof cmd, "bash %s/stl-bt.sh remove %s 2>&1", tools(), mac); break;
    }
    printf("[STL] bluetooth: %s\n", cmd);
    struct dev got[MAX_DEV];
    int ngot = 0, err = 0;
    FILE *p = popen(cmd, "r");
    if (!p) {
        pthread_mutex_lock(&mu);
        say("could not start the Bluetooth helper");
        job = J_NONE;
        pthread_mutex_unlock(&mu);
        return NULL;
    }
    char l[256];
    while (fgets(l, sizeof l, p)) {
        if (l[0] == 'D' && l[1] == '\t') {
            if (ngot < MAX_DEV && parse_dev(l, &got[ngot]))
                ngot++;
            continue;
        }
        char *s = l;
        size_t n = strlen(s);
        while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
        if (!n)
            continue;
        if (!strncmp(s, "E\t", 2)) { s += 2; err = 1; }
        else if (!strncmp(s, "[pair] ", 7)) s += 7;
        else if (j != J_PAIR) continue;        /* only the pairing talks  */
        printf("[STL] bluetooth: %s\n", s);
        pthread_mutex_lock(&mu);
        say(s);
        pthread_mutex_unlock(&mu);
    }
    int st = pclose(p);
    int rc = st >= 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 127;

    pthread_mutex_lock(&mu);
    if (j == J_LIST || j == J_SCAN)
        last_list = now_s();             /* a failing list waits its turn too */
    if ((j == J_LIST || j == J_SCAN) && !err) {
        memcpy(devs, got, sizeof got[0] * ngot);
        ndev = ngot;
        if (j == J_SCAN) {
            int fresh = 0;
            for (int i = 0; i < ngot; i++) fresh += !got[i].paired;
            char b[96];
            snprintf(b, sizeof b, fresh ? "Scan done: %d new - pick one, Enter pairs it"
                                        : "Scan done: nothing new. Is it in pairing mode?", fresh);
            say(b);
        }
    } else if (j == J_PAIR) {
        say(rc == 0 ? "Paired and connected - it reconnects by itself from now on"
            : rc == 2 ? "Paired, but no input device yet - switch it off and on"
            : "Pairing failed - see the line above");
    } else if (j == J_CONNECT || j == J_DISCONNECT || j == J_REMOVE) {
        if (rc == 0)
            say(j == J_CONNECT ? "Connected" : j == J_DISCONNECT ? "Disconnected" : "Forgotten");
    }
    if (rc == 127 && !err)
        say("the Bluetooth helper did not run (tools/stl-bt.sh)");
    job = J_NONE;
    changed = 1;
    /* after anything that changes a device, read the list again */
    if (j != J_LIST && j != J_SCAN)
        last_list = 0;
    pthread_mutex_unlock(&mu);
    return NULL;
}

static void start(int j, const char *mac)      /* mu NOT held */
{
    pthread_mutex_lock(&mu);
    if (job) { pthread_mutex_unlock(&mu); return; }
    job = j;
    snprintf(job_mac, sizeof job_mac, "%s", mac ? mac : "");
    job_t0 = now_s();
    if (j == J_SCAN)
        say("Scanning - put the controller in pairing mode now");
    else if (j == J_PAIR)
        say("Pairing - keep the controller in pairing mode (fast flash)");
    changed = 1;
    pthread_mutex_unlock(&mu);
    pthread_t t;
    if (pthread_create(&t, NULL, job_main, NULL) == 0)
        pthread_detach(t);
    else {
        pthread_mutex_lock(&mu);
        job = J_NONE;
        say("could not start a thread");
        pthread_mutex_unlock(&mu);
    }
}

/* the list as shown: connected, then paired, then found; controllers first */
static int rank(const struct dev *d)
{
    return (d->connected ? 0 : d->paired ? 10 : 20) + (d->kind == K_PAD ? 0 : 1);
}

static void rebuild(void)                     /* mu held */
{
    char keep[18];
    snprintf(keep, sizeof keep, "%s", sel < nvis ? vis[sel].mac : "");
    nvis = 0;
    for (int i = 0; i < ndev; i++)
        vis[nvis++] = devs[i];
    for (int i = 1; i < nvis; i++)              /* insertion sort, stable */
        for (int k = i; k > 0 && rank(&vis[k]) < rank(&vis[k - 1]); k--) {
            struct dev t = vis[k]; vis[k] = vis[k - 1]; vis[k - 1] = t;
        }
    sel = 0;
    for (int i = 0; i < nvis; i++)
        if (!strcmp(vis[i].mac, keep)) sel = i;
    if (sel >= nvis) sel = nvis ? nvis - 1 : 0;
    if (sel < top) top = sel;
    if (sel >= top + NV) top = sel - NV + 1;
}

void bt_open(void)
{
    open_ = 1;
    sel = top = forget_armed = 0;
    pthread_mutex_lock(&mu);
    msg[0][0] = msg[1][0] = '\0';
    last_list = 0;
    pthread_mutex_unlock(&mu);
    start(J_LIST, NULL);
}

int bt_is_open(void) { return open_; }

int bt_tick(void)
{
    if (!open_)
        return 0;
    int start_list = 0, r = 0;
    pthread_mutex_lock(&mu);
    if (changed) { changed = 0; rebuild(); r = 1; }
    if (job) r = 1;                             /* the seconds count */
    else if (now_s() - last_list >= LIST_EVERY_S) start_list = 1;
    pthread_mutex_unlock(&mu);
    if (start_list)
        start(J_LIST, NULL);
    return r;
}

void bt_wait(void)
{
    for (int i = 0; i < 6000; i++) {
        pthread_mutex_lock(&mu);
        int j = job;
        pthread_mutex_unlock(&mu);
        if (!j) break;
        usleep(10000);
    }
    bt_tick();
}

/* ---- pad mode --------------------------------------------------------- */

static int (*pm_get)(void);
static void (*pm_set)(int);

void bt_pad_mode_hooks(int (*get)(void), void (*set)(int jaguar))
{
    pm_get = get;
    pm_set = set;
}

static void toggle_pad_mode(void)
{
    if (!pm_get || !pm_set)
        return;
    const int jag = !pm_get();
    pm_set(jag);
    pthread_mutex_lock(&mu);
    snprintf(msg[0], sizeof msg[0], "%s", "Pad mode for the next launch:");
    snprintf(msg[1], sizeof msg[1], "%s", jag
             ? "Jaguar - X/A/B = C/B/A, View Option, Menu Pause, LB * RB #, LT 1 RT 2 Y 3 L3 4 R3 5"
             : "Joystick - fire, STE pad buttons, and the build's pad_key lines");
    pthread_mutex_unlock(&mu);
}

/* ---- drawing -------------------------------------------------------- */

static void frame(const char *title)
{
    g_fill(WX + 2, WY + 1, WW, WH, C_TEXT);
    g_fill(WX, WY, WW, WH, C_WHITE);
    g_fill(WX, WY, WW, 11, C_ACCENT);
    g_frame(WX, WY, WW, WH, C_TEXT);
    g_text(WX + 6, WY + 2, title, C_WHITE);
}

static void button(int i, const char *label, int live)
{
    int x = 16 + i * (BTN_W + 8);
    g_fill(x, FOOT_Y, BTN_W, 12, C_FACE);
    g_frame(x, FOOT_Y, BTN_W, 12, C_TEXT);
    g_text(x + (BTN_W - g_text_w(label)) / 2, FOOT_Y + 2, label, live ? C_TEXT : C_DIM);
}

/* what Enter does to the selected device */
static const char *enter_label(void)
{
    if (sel >= nvis) return "(Ret)Pair";
    const struct dev *d = &vis[sel];
    return d->connected ? "(Ret)Disconnect" : d->paired ? "(Ret)Connect" : "(Ret)Pair";
}

void bt_draw(void)
{
    pthread_mutex_lock(&mu);
    rebuild();
    const int j = job;
    const double t = j ? now_s() - job_t0 : 0;
    char m0[96], m1[96];
    snprintf(m0, sizeof m0, "%s", msg[0]);
    snprintf(m1, sizeof m1, "%s", msg[1]);
    pthread_mutex_unlock(&mu);

    frame("Bluetooth controllers");
    if (j && j != J_LIST) {
        char b[48];
        if (j == J_SCAN)
            snprintf(b, sizeof b, "%s... %d s", job_name[j], SCAN_S - (int)t > 0 ? SCAN_S - (int)t : 0);
        else
            snprintf(b, sizeof b, "%s... %d s", job_name[j], (int)t);
        g_text(WX + WW - 8 - g_text_w(b), WY + 2, b, C_WHITE);
    }
    g_text(16, WY + 15, "Controller               State       Kind        Address", C_ACCENT);
    if (!nvis)
        g_text(16, LIST_Y, j ? "Looking..." :
               "None yet. Put a controller in pairing mode and press S to scan.", C_DIM);
    for (int r = 0; r < NV && top + r < nvis; r++) {
        const struct dev *d = &vis[top + r];
        const int y = LIST_Y + r * RH, on = top + r == sel;
        if (on)
            g_fill(12, y - 1, WW - 20, RH, C_ACCENT);
        const int c = on ? C_WHITE : C_TEXT;
        g_textn(16, y, d->name, 24, c);
        g_text(16 + 25 * 8, y, d->connected ? "connected" : d->paired ? "paired" : "new",
               on ? C_WHITE : d->connected ? C_TEXT : C_DIM);
        g_text(16 + 37 * 8, y, kind_name[d->kind < K_HIDE ? d->kind : K_UNK], c);
        g_text(16 + 49 * 8, y, d->mac, on ? C_WHITE : C_DIM);
    }
    if (top > 0)
        g_text(WX + WW - 20, LIST_Y, "^", C_ACCENT);
    if (top + NV < nvis)
        g_text(WX + WW - 20, LIST_Y + (NV - 1) * RH, "v", C_ACCENT);
    g_hline(12, MSG_Y - 3, WW - 20, C_DIM);
    if (forget_armed && sel < nvis) {
        char b[96];
        snprintf(b, sizeof b, "Forget %s? Press Delete again to forget it.", vis[sel].name);
        g_textn(16, MSG_Y, b, 76, C_TEXT);
    } else {
        g_textn(16, MSG_Y, m0, 76, C_DIM);
        g_textn(16, MSG_Y + RH, m1, 76, C_TEXT);
    }
    const int idle = !j, any = sel < nvis;
    button(0, "(S)can", idle);
    button(1, enter_label(), idle && any);
    button(2, "(Del)Forget", idle && any && vis[sel].paired);
    button(3, pm_get && pm_get() ? "(P)ad: Jaguar" : "(P)ad: Joystick", pm_get != NULL);
    button(4, "(Esc)Close", 1);
}

/* ---- keys and the mouse --------------------------------------------- */

static void do_enter(void)
{
    if (sel >= nvis) return;
    const struct dev *d = &vis[sel];
    start(d->connected ? J_DISCONNECT : d->paired ? J_CONNECT : J_PAIR, d->mac);
}

static void do_forget(void)
{
    if (sel >= nvis || !vis[sel].paired) return;
    if (!forget_armed) { forget_armed = 1; return; }
    forget_armed = 0;
    start(J_REMOVE, vis[sel].mac);
}

int bt_key(struct si_event k)
{
    const int was_armed = forget_armed;
    forget_armed = 0;
    pthread_mutex_lock(&mu);
    const int busy = job != J_NONE && job != J_LIST;
    pthread_mutex_unlock(&mu);
    switch (k.key) {
    case SI_ESC: case SI_F9:
        open_ = 0;
        return 1;
    case SI_UP:
        if (sel > 0) sel--;
        if (sel < top) top = sel;
        break;
    case SI_DOWN:
        if (sel + 1 < nvis) sel++;
        if (sel >= top + NV) top = sel - NV + 1;
        break;
    case SI_HOME:
        sel = top = 0;
        break;
    case SI_ENTER: case SI_SPACE:
        if (!busy) do_enter();
        break;
    case SI_DELETE: case SI_BACKSPACE:
        if (!busy) { forget_armed = was_armed; do_forget(); }
        break;
    case SI_CHAR:
        if ((k.ch | 0x20) == 's' && !busy) start(J_SCAN, NULL);
        else if ((k.ch | 0x20) == 'p') toggle_pad_mode();
        break;
    default:
        break;
    }
    return 0;
}

int bt_click(int x, int y)
{
    const int was_armed = forget_armed;
    forget_armed = 0;
    pthread_mutex_lock(&mu);
    const int busy = job != J_NONE && job != J_LIST;
    pthread_mutex_unlock(&mu);
    if (y >= FOOT_Y && y < FOOT_Y + 12) {
        int b = (x - 16) / (BTN_W + 8);
        if (x < 16 || (x - 16) % (BTN_W + 8) >= BTN_W) return 0;
        if (b == 4) { open_ = 0; return 1; }
        if (b == 3) { toggle_pad_mode(); return 0; }
        if (busy) return 0;
        if (b == 0) start(J_SCAN, NULL);
        else if (b == 1) do_enter();
        else if (b == 2) { forget_armed = was_armed; do_forget(); }
        return 0;
    }
    if (y >= LIST_Y - 1 && y < LIST_Y - 1 + NV * RH) {
        int r = top + (y - LIST_Y + 1) / RH;
        if (r < nvis) sel = r;
    }
    return 0;
}

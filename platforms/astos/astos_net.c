/*
 * astos_net.c - see astos_net.h.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "astos_net.h"
#include "setup_cfg.h"

#pragma GCC diagnostic ignored "-Wformat-truncation"

#define MAX_NET   16
#define MNT_BASE  "/mnt/astos"
#define CRED_DIR  "/etc/astos"
#define MOUNT_TIMEOUT_S 15

static struct net_share share[MAX_NET];
static int nshare;
static uid_t own_uid;
static gid_t own_gid;

/* per share, shared with its mount thread */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int busy[MAX_NET], failed[MAX_NET], changed;
static char err[MAX_NET][96];

int net_count(void) { return nshare; }
const struct net_share *net_get(int i) { return i >= 0 && i < nshare ? &share[i] : NULL; }

static int name_ok(const char *s)
{
    if (!*s || strlen(s) >= sizeof share[0].name)
        return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_')
            return 0;
    return 1;
}

/* "server/share", "\\server\share" or "//server/share" -> "//server/share" */
static int norm_unc(const char *in, char *out, size_t n)
{
    while (*in == '/' || *in == '\\')
        in++;
    char b[160];
    snprintf(b, sizeof b, "%s", in);
    for (char *p = b; *p; p++)
        if (*p == '\\') *p = '/';
    char *sl = strchr(b, '/');
    if (!sl || sl == b || !sl[1] || strchr(b, ' ') || strchr(b, ','))
        return -1;
    size_t l = strlen(b);
    while (l && b[l - 1] == '/') b[--l] = '\0';
    snprintf(out, n, "//%s", b);
    return 0;
}

int net_load(const char *cfg_path)
{
    static struct sc_cfg c;
    struct stat st;
    if (stat(cfg_path, &st) == 0) {
        own_uid = st.st_uid;
        own_gid = st.st_gid;
    }
    pthread_mutex_lock(&mu);
    int any_busy = 0;
    for (int i = 0; i < MAX_NET; i++) any_busy |= busy[i];
    pthread_mutex_unlock(&mu);
    if (any_busy)                       /* keep the list while a mount runs */
        return nshare;
    nshare = 0;
    if (sc_load(&c, cfg_path) != 0)
        return 0;
    int n = sc_count(&c, "psctrl", "smb");
    for (int i = 0; i < n && nshare < MAX_NET; i++) {
        const char *v = sc_get_n(&c, "psctrl", "smb", i);
        char name[64] = "", unc[200] = "", rest[300] = "";
        if (!v || sscanf(v, "%63s %199s %299[^\n]", name, unc, rest) < 2 || !name_ok(name))
            continue;
        struct net_share *s = &share[nshare];
        memset(s, 0, sizeof *s);
        snprintf(s->name, sizeof s->name, "%s", name);
        if (norm_unc(unc, s->unc, sizeof s->unc) != 0)
            continue;
        for (char *t = strtok(rest, " "); t; t = strtok(NULL, " ")) {
            if (!strncmp(t, "user=", 5)) snprintf(s->user, sizeof s->user, "%s", t + 5);
            else if (!strncmp(t, "opts=", 5)) snprintf(s->opts, sizeof s->opts, "%s", t + 5);
        }
        snprintf(s->mnt, sizeof s->mnt, MNT_BASE "/%s", name);
        failed[nshare] = 0;
        err[nshare][0] = '\0';
        nshare++;
    }
    return nshare;
}

static int mounted(const char *mnt)
{
    FILE *f = fopen("/proc/mounts", "r");
    if (!f)
        return 0;
    char dev[256], m[PATH_MAX], fs[64];
    int up = 0;
    while (!up && fscanf(f, "%255s %4095s %63s %*[^\n]", dev, m, fs) == 3)
        up = !strcmp(m, mnt) && !strncmp(fs, "cifs", 4);
    fclose(f);
    return up;
}

int net_state(int i)
{
    if (i < 0 || i >= nshare)
        return NET_OFF;
    pthread_mutex_lock(&mu);
    int b = busy[i], f = failed[i];
    pthread_mutex_unlock(&mu);
    if (b) return NET_CONNECTING;
    if (mounted(share[i].mnt)) return NET_UP;
    return f ? NET_FAILED : NET_OFF;
}

const char *net_error(int i) { return i >= 0 && i < nshare ? err[i] : ""; }

int net_changed(void)
{
    pthread_mutex_lock(&mu);
    int c = changed;
    changed = 0;
    pthread_mutex_unlock(&mu);
    return c;
}

/* ---- mounting, in a thread -------------------------------------------- */

struct job { int i; struct net_share s; uid_t uid; gid_t gid; };

static void *mount_thread(void *arg)
{
    struct job *j = arg;
    char why[96] = "";
    int ok = 0;

    if (access("/sbin/mount.cifs", X_OK) != 0 && access("/usr/sbin/mount.cifs", X_OK) != 0) {
        snprintf(why, sizeof why, "mount.cifs missing: sudo apt install cifs-utils");
        goto done;
    }
    mkdir(MNT_BASE, 0755);
    mkdir(j->s.mnt, 0755);
    char o[512], cred[PATH_MAX];
    snprintf(cred, sizeof cred, CRED_DIR "/smb-%s.cred", j->s.name);
    if (j->s.user[0])
        snprintf(o, sizeof o, "credentials=%s", cred);
    else
        snprintf(o, sizeof o, "guest");
    size_t l = strlen(o);
    snprintf(o + l, sizeof o - l,
             ",uid=%u,gid=%u,file_mode=0664,dir_mode=0775,iocharset=utf8,soft,echo_interval=4%s%s",
             (unsigned)j->uid, (unsigned)j->gid, j->s.opts[0] ? "," : "", j->s.opts);

    int pfd[2];
    if (pipe(pfd) != 0) { snprintf(why, sizeof why, "pipe: %s", strerror(errno)); goto done; }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[1], 2);
        dup2(pfd[1], 1);
        close(pfd[0]);
        execlp("mount", "mount", "-t", "cifs", j->s.unc, j->s.mnt, "-o", o, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        snprintf(why, sizeof why, "fork: %s", strerror(errno));
        goto done;
    }
    int status = 0, waited = 0;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (waited >= MOUNT_TIMEOUT_S * 10) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            snprintf(why, sizeof why, "no answer from the server in %d s", MOUNT_TIMEOUT_S);
            break;
        }
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        nanosleep(&ts, NULL);
        waited++;
    }
    char out[512] = "";
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    ssize_t n = read(pfd[0], out, sizeof out - 1);
    close(pfd[0]);
    if (n > 0) out[n] = '\0';
    if (!why[0]) {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && mounted(j->s.mnt))
            ok = 1;
        else {
            /* mount's own first line: "mount error(13): Permission denied" */
            char *nl = strchr(out, '\n');
            if (nl) *nl = '\0';
            snprintf(why, sizeof why, "%s", out[0] ? out : "mount failed");
        }
    }
done:
    printf("[ASTOS] smb %s %s -> %s: %s\n", j->s.name, j->s.unc, j->s.mnt, ok ? "mounted" : why);
    pthread_mutex_lock(&mu);
    busy[j->i] = 0;
    failed[j->i] = !ok;
    snprintf(err[j->i], sizeof err[0], "%s", ok ? "" : why);
    changed = 1;
    pthread_mutex_unlock(&mu);
    free(j);
    return NULL;
}

void net_mount(int i)
{
    if (i < 0 || i >= nshare || mounted(share[i].mnt))
        return;
    pthread_mutex_lock(&mu);
    if (busy[i]) { pthread_mutex_unlock(&mu); return; }
    busy[i] = 1;
    pthread_mutex_unlock(&mu);
    struct job *j = malloc(sizeof *j);
    pthread_t t;
    if (!j) { busy[i] = 0; return; }
    j->i = i;
    j->s = share[i];
    j->uid = own_uid;
    j->gid = own_gid;
    if (pthread_create(&t, NULL, mount_thread, j) != 0) {
        free(j);
        pthread_mutex_lock(&mu);
        busy[i] = 0;
        pthread_mutex_unlock(&mu);
        return;
    }
    pthread_detach(t);
}

void net_mount_all(void)
{
    for (int i = 0; i < nshare; i++)
        net_mount(i);
}

/* ---- adding and removing ----------------------------------------------- */

static int write_cred(const char *name, const char *user, const char *pass, char *why, int wl)
{
    char path[PATH_MAX];
    mkdir(CRED_DIR, 0700);
    snprintf(path, sizeof path, CRED_DIR "/smb-%s.cred", name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        snprintf(why, (size_t)wl, "cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    fchmod(fd, 0600);
    /* user may be DOMAIN\user or user@domain; mount.cifs takes both */
    char b[512];
    int n = snprintf(b, sizeof b, "username=%s\npassword=%s\n", user, pass ? pass : "");
    int bad = write(fd, b, (size_t)n) != n;
    if (close(fd) != 0) bad = 1;
    memset(b, 0, sizeof b);
    if (bad) {
        snprintf(why, (size_t)wl, "cannot write %s", path);
        unlink(path);
        return -1;
    }
    return 0;
}

int net_add(const char *cfg_path, const char *name, const char *unc_in, const char *user,
            const char *pass, char *why, int why_len)
{
    char unc[160];
    if (!name_ok(name)) {
        snprintf(why, (size_t)why_len, "name: letters, digits, - and _ only");
        return -1;
    }
    if (norm_unc(unc_in, unc, sizeof unc) != 0) {
        snprintf(why, (size_t)why_len, "give it as server/share");
        return -1;
    }
    if (strchr(user, ' ')) {
        snprintf(why, (size_t)why_len, "no spaces in the user name");
        return -1;
    }
    static struct sc_cfg c;
    if (sc_load(&c, cfg_path) != 0) {
        snprintf(why, (size_t)why_len, "cannot read %s", cfg_path);
        return -1;
    }
    int n = sc_count(&c, "psctrl", "smb");
    for (int i = 0; i < n; i++) {
        const char *v = sc_get_n(&c, "psctrl", "smb", i);
        char nm[64] = "";
        if (v && sscanf(v, "%63s", nm) == 1 && !strcasecmp(nm, name)) {
            snprintf(why, (size_t)why_len, "there is a share called %s already", name);
            return -1;
        }
    }
    if (user[0] && write_cred(name, user, pass, why, why_len) != 0)
        return -1;
    char line[300];
    snprintf(line, sizeof line, "%s %s%s%s", name, unc, user[0] ? " user=" : "", user);
    if (sc_set_n(&c, "psctrl", "smb", n, line) != 0 || sc_save(&c, cfg_path) != 0) {
        snprintf(why, (size_t)why_len, "cannot save %s", cfg_path);
        return -1;
    }
    net_load(cfg_path);
    for (int i = 0; i < nshare; i++)
        if (!strcmp(share[i].name, name))
            net_mount(i);
    return 0;
}

int net_remove(const char *cfg_path, int i, char *why, int why_len)
{
    if (i < 0 || i >= nshare)
        return -1;
    struct net_share s = share[i];
    if (mounted(s.mnt) && umount2(s.mnt, 0) != 0 && umount2(s.mnt, MNT_DETACH) != 0) {
        snprintf(why, (size_t)why_len, "cannot unmount: %s", strerror(errno));
        return -1;
    }
    rmdir(s.mnt);
    static struct sc_cfg c;
    if (sc_load(&c, cfg_path) != 0) {
        snprintf(why, (size_t)why_len, "cannot read %s", cfg_path);
        return -1;
    }
    int n = sc_count(&c, "psctrl", "smb");
    for (int k = 0; k < n; k++) {
        const char *v = sc_get_n(&c, "psctrl", "smb", k);
        char nm[64] = "";
        if (v && sscanf(v, "%63s", nm) == 1 && !strcmp(nm, s.name)) {
            sc_set_n(&c, "psctrl", "smb", k, NULL);
            break;
        }
    }
    if (sc_save(&c, cfg_path) != 0) {
        snprintf(why, (size_t)why_len, "cannot save %s", cfg_path);
        return -1;
    }
    char cred[PATH_MAX];
    snprintf(cred, sizeof cred, CRED_DIR "/smb-%s.cred", s.name);
    unlink(cred);
    printf("[ASTOS] smb %s removed\n", s.name);
    net_load(cfg_path);
    return 0;
}

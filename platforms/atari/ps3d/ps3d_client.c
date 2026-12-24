// SPDX-License-Identifier: MIT
//
// ps3d_client.c - starts the ps3d renderer and passes it frames
// (ps3d_client.h, ps3d/ps3d_proto.h).
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>

#include "ps3d_client.h"
#include "../../../ps3d/ps3d_proto.h"

extern char **environ;

static struct ps3d_shm *shm;
static char shm_name[64];
static int kick_fd = -1;
static pid_t child;
static uint32_t taken;
/* the pack the running renderer loaded: a renderer still running from an
 * earlier game has that pack's pictures, so a new or rebuilt pack (or
 * another path) starts it afresh */
static char pak_path[512];
static struct stat pak_st;

/* where the renderer is: PS3D_BIN, or ps3d/ps3d beside the emulator */
static void bin_path(char *out, size_t len)
{
  const char *e = getenv("PS3D_BIN");
  char self[512];
  ssize_t n;

  if (e && *e) {
    snprintf(out, len, "%s", e);
    return;
  }
  n = readlink("/proc/self/exe", self, sizeof self - 1);
  if (n <= 0) {
    snprintf(out, len, "ps3d");
    return;
  }
  self[n] = 0;
  snprintf(out, len, "%s/ps3d/ps3d", dirname(self));
}

static void stop(void)
{
  if (kick_fd >= 0)
    close(kick_fd);            /* ps3d reads the end of the pipe and exits */
  kick_fd = -1;
  if (child > 0) {
    for (int i = 0; i < 100; i++) {
      if (waitpid(child, NULL, WNOHANG) == child)
        break;
      usleep(10000);
    }
    child = 0;
  }
  if (shm) {
    munmap(shm, PS3D_SHM_BYTES);
    shm = NULL;
  }
  if (shm_name[0]) {
    shm_unlink(shm_name);
    shm_name[0] = 0;
  }
}

/* shared memory left by earlier emulators that did not close the renderer
 * (stopped with Ctrl-C, or killed): 8.4 MB of RAM each in /dev/shm until a
 * reboot. Any /dev/shm/ps3d-<pid> whose emulator is gone is removed */
static void sweep_stale(void)
{
  DIR *d = opendir("/dev/shm");
  struct dirent *e;
  int n = 0;

  if (!d)
    return;
  while ((e = readdir(d)) != NULL) {
    char *end;
    long pid;
    if (strncmp(e->d_name, "ps3d-", 5))
      continue;
    pid = strtol(e->d_name + 5, &end, 10);
    if (*end || pid <= 0 || pid == (long) getpid())
      continue;
    if (kill((pid_t) pid, 0) == 0 || errno != ESRCH)
      continue;                /* its emulator is still running */
    char nm[80];
    snprintf(nm, sizeof nm, "/%s", e->d_name);
    if (shm_unlink(nm) == 0)
      n++;
  }
  closedir(d);
  if (n)
    fprintf(stderr, "[PS3D] removed %d stale shared-memory block(s) from /dev/shm\n", n);
}

int ps3d_open(const char *pak)
{
  int p[2], fd;
  char bin[600];
  posix_spawn_file_actions_t fa;

  struct stat st;
  int same = stat(pak, &st) == 0 && !strcmp(pak, pak_path) && st.st_size == pak_st.st_size &&
             st.st_mtime == pak_st.st_mtime && st.st_ino == pak_st.st_ino;
  if (same && shm && child > 0 && waitpid(child, NULL, WNOHANG) == 0 && shm->state != PS3D_ST_FAILED)
    return 1;                  /* running, with this pack */
  if (shm && child > 0)
    fprintf(stderr, "[PS3D] %s is new or changed: restarting the renderer\n", pak);
  stop();
  {
    static int swept;
    if (!swept) {
      swept = 1;
      sweep_stale();
    }
  }
  snprintf(pak_path, sizeof pak_path, "%s", pak);
  if (stat(pak, &pak_st) != 0)
    memset(&pak_st, 0, sizeof pak_st);
  snprintf(shm_name, sizeof shm_name, "/ps3d-%d", (int) getpid());
  shm_unlink(shm_name);
  fd = shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
  if (fd < 0)
    return 0;
  if (ftruncate(fd, PS3D_SHM_BYTES) != 0) {
    close(fd);
    stop();
    return 0;
  }
  shm = mmap(NULL, PS3D_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (shm == MAP_FAILED) {
    shm = NULL;
    stop();
    return 0;
  }
  memset(shm, 0, 4096);
  shm->magic = PS3D_SHM_MAGIC;
  shm->version = PS3D_PROTO_VER;
  shm->list_off = 4096;
  shm->frame_off = 4096 + PS3D_LIST_BYTES;
  shm->state = PS3D_ST_STARTING;
  taken = 0;

  if (pipe2(p, O_CLOEXEC) != 0) {
    stop();
    return 0;
  }
  bin_path(bin, sizeof bin);
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, p[0], 3);   /* dup2 clears CLOEXEC */
  char *argv[] = { bin, (char *) "--shm", shm_name, (char *) "--fd", (char *) "3",
                   (char *) "--pak", (char *) pak, NULL };
  int r = posix_spawn(&child, bin, &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(p[0]);
  kick_fd = p[1];
  if (r != 0) {
    fprintf(stderr, "[PS3D] cannot start %s: %s\n", bin, strerror(r));
    child = 0;
    stop();
    return 0;
  }
  fprintf(stderr, "[PS3D] started %s (pid %d) with %s\n", bin, (int) child, pak);
  return 1;
}

int ps3d_state(void)
{
  if (!shm)
    return 3;
  if (child > 0 && waitpid(child, NULL, WNOHANG) == child) {
    child = 0;
    if (shm->state != PS3D_ST_FAILED) {
      snprintf(shm->error, sizeof shm->error, "ps3d ended");
      shm->state = PS3D_ST_FAILED;
    }
  }
  if (shm->state == PS3D_ST_FAILED) {
    static char said;
    if (!said)
      fprintf(stderr, "[PS3D] failed: %s\n", shm->error);
    said = 1;
  }
  return (int) shm->state;
}

int ps3d_submit(const void *list, uint32_t bytes)
{
  if (!shm || shm->state != PS3D_ST_READY || kick_fd < 0)
    return -1;
  if (bytes > PS3D_LIST_BYTES)
    return -1;
  if (shm->done_serial != shm->list_serial)
    return 0;                  /* still drawing the last one */
  memcpy((uint8_t *) shm + shm->list_off, list, bytes);
  shm->list_bytes = bytes;
  __sync_synchronize();
  shm->list_serial++;
  char c = 1;
  if (write(kick_fd, &c, 1) != 1)
    return -1;
  return 1;
}

const uint8_t *ps3d_take(int *w, int *h)
{
  if (!shm || shm->state != PS3D_ST_READY)
    return NULL;
  uint32_t done = shm->done_serial;
  __sync_synchronize();
  if (done != shm->list_serial || done == taken || !shm->frame_w || !shm->frame_h)
    return NULL;
  taken = done;
  *w = (int) shm->frame_w;
  *h = (int) shm->frame_h;
  return (const uint8_t *) shm + shm->frame_off;
}

const uint8_t *ps3d_last(int *w, int *h)
{
  /* the picture taken last, while ps3d is not drawing over it */
  if (!shm || shm->state != PS3D_ST_READY || !taken)
    return NULL;
  if (shm->done_serial != shm->list_serial || shm->done_serial != taken ||
      !shm->frame_w || !shm->frame_h)
    return NULL;
  *w = (int) shm->frame_w;
  *h = (int) shm->frame_h;
  return (const uint8_t *) shm + shm->frame_off;
}

void ps3d_close(void)
{
  stop();
}

void ps3d_stats(uint32_t *draw_us, uint32_t *read_us, uint32_t *frames)
{
  *draw_us = shm ? shm->draw_us : 0;
  *read_us = shm ? shm->read_us : 0;
  *frames = shm ? shm->frames : 0;
}

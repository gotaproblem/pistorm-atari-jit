// SPDX-License-Identifier: MIT
//
// Host test for the HOSTFS path-node table (atari_natfeat.cpp).
//
// The table used to be a fixed array of 8192: listing games-share (9511
// entries) filled it, and from then on every new path on any hostfs drive
// failed with EINVFN (TOS ERROR #32) until a restart. This drives the node
// functions directly - the whole of atari_natfeat.cpp is included so the
// static ones are reachable - well past the old limit, and checks that
// every node is found again by cookie and by path, that a path asked for
// twice is one node, that node pointers survive the table growing, and
// that a lookup does not cost a walk of the table.
//
//   sh platforms/atari/network/run-hostfs-test.sh
#include "atari_natfeat.cpp"

#include <chrono>

static int fails = 0;
#define FAIL(...) do { fprintf(stderr, "FAIL " __VA_ARGS__); fputc('\n', stderr); fails++; } while (0)

int main(void)
{
  const unsigned N = 40000;          /* > 4x the old table */
  std::vector<hostfs_node_t *> got(N);
  std::vector<uint32_t> cookie(N);
  char path[300];

  hostfs_nodes_reset();
  for (unsigned i = 0; i < N; i++) {
    snprintf(path, sizeof path,
             "/home/pistorm/games-share/Extra/Games/Some Game %u (1991)(Publisher)[cr Somebody][t +2].st", i);
    got[i] = hostfs_alloc_path_node(i % 3, (uint16_t)(50 + i % 3), path);
    if (!got[i]) {
      FAIL("node %u refused (the old table stopped at 8192)", i);
      break;
    }
    cookie[i] = got[i]->cookie;
  }
  if (g_hostfs_nodes_used != N)
    FAIL("%u nodes in use, want %u", g_hostfs_nodes_used, N);

  for (unsigned i = 0; i < N && got[i]; i++) {
    snprintf(path, sizeof path,
             "/home/pistorm/games-share/Extra/Games/Some Game %u (1991)(Publisher)[cr Somebody][t +2].st", i);
    if (hostfs_node_from_cookie_index(cookie[i]) != got[i]) {
      FAIL("cookie %u does not find node %u", cookie[i], i);
      break;
    }
    if (strcmp(got[i]->path, path)) {           /* pointer still valid */
      FAIL("node %u path changed to '%s'", i, got[i]->path);
      break;
    }
    if (hostfs_alloc_path_node(i % 3, (uint16_t)(50 + i % 3), path) != got[i]) {
      FAIL("path %u asked for again gave a new node (dedup)", i);
      break;
    }
  }
  if (g_hostfs_nodes_used != N)
    FAIL("dedup grew the table to %u", g_hostfs_nodes_used);

  /* same path, other mount or dev: a different node */
  {
    hostfs_node_t *a = hostfs_alloc_path_node(0, 50, "/x/same");
    hostfs_node_t *b = hostfs_alloc_path_node(1, 50, "/x/same");
    hostfs_node_t *c = hostfs_alloc_path_node(0, 51, "/x/same");
    if (!a || !b || !c || a == b || a == c || b == c)
      FAIL("one path on two mounts/devs shared a node");
  }
  /* a long path (the old field cut at 511) is kept whole */
  {
    std::string lp = "/home/pistorm/games-share";
    while (lp.size() < 900)
      lp += "/a folder with a long name";
    hostfs_node_t *n = hostfs_alloc_path_node(0, 50, lp.c_str());
    if (!n || lp != n->path)
      FAIL("a %zu-byte path was not kept whole", lp.size());
  }
  if (hostfs_node_from_cookie_index(0xFFFFFFF0u) != NULL)
    FAIL("an unknown cookie found a node");

  /* lookups stay cheap at this size: 1M of each kind well under a second */
  {
    auto t0 = std::chrono::steady_clock::now();
    volatile uintptr_t sink = 0;
    for (unsigned k = 0; k < 1000000; k++)
      sink += (uintptr_t)hostfs_node_from_cookie_index(cookie[k % N]);
    snprintf(path, sizeof path,
             "/home/pistorm/games-share/Extra/Games/Some Game %u (1991)(Publisher)[cr Somebody][t +2].st", N / 2);
    for (unsigned k = 0; k < 1000000; k++)
      sink += (uintptr_t)hostfs_find_path_node((N / 2) % 3, (uint16_t)(50 + (N / 2) % 3), path);
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("2M lookups over %u nodes: %.3f s\n", g_hostfs_nodes_used, s);
    if (s > 2.0)
      FAIL("lookups are walking the table (%.2f s)", s);
  }

  hostfs_nodes_reset();
  if (g_hostfs_nodes_used || !g_hostfs_node_by_cookie.empty() || !g_hostfs_node_by_path.empty())
    FAIL("reset left nodes behind");
  if (hostfs_node_from_cookie_index(cookie[0]) != NULL)
    FAIL("a cookie from before the reset still finds a node");

  printf(fails ? "%d CHECK(S) FAILED\n" : "all checks passed\n", fails);
  return fails ? 1 : 0;
}

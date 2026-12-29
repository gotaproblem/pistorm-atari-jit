// SPDX-License-Identifier: MIT
//
// Host test for HOSTFS writes under MiNT (atari_natfeat.cpp, hostfs.xfs
// protocol). Builds a fake guest memory (TT-RAM at $01000000 in a host
// buffer), mounts a temporary directory as drive 0 and drives the NatFeat
// calls the way FreeMiNT's hostfs.xfs does: create + open + write + seek +
// read back + truncate, datime set, chattr, mkdir, rename (also a case
// change), remove, rmdir - and checks a `ro` drive refuses every write.
//
//   sh platforms/atari/network/run-hostfs-test.sh
#include "atari_natfeat.cpp"

#include <sys/mman.h>
#include <string>

uae_u8 *natmem_offset;
bool tt_ram_available;
uint32_t tt_ram_size;
extern "C" uint32_t pistorm_stram_top(void) { return NF_ST_RAM_SIZE; }
extern "C" void hostdos_note_mint(void) {}
extern "C" { volatile int pst_dbg_hostfs = -1; }

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
  fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fails++; } } while (0)

/* guest memory map (all TT-RAM) */
static const uaecptr P = 0x01000000;      /* parameter block */
static const uaecptr ROOT = 0x01000100;   /* root cookie */
static const uaecptr C1 = 0x01000120;     /* scratch cookies */
static const uaecptr C2 = 0x01000140;
static const uaecptr FILEP = 0x01000200;  /* struct file */
static const uaecptr NAME = 0x01000300;
static const uaecptr NAME2 = 0x01000400;
static const uaecptr BUF = 0x01010000;

static uae_u32 call(uae_u32 sub, std::initializer_list<uae_u32> args)
{
  unsigned i = 0;
  for (uae_u32 a : args)
    nf_write_long(P + 4 * i++, a);
  return nf_call_hostfs(sub, P);
}

static void str(uaecptr a, const char *s) { nf_write_string(a, 256, s); }

static int32_t sres(uae_u32 v) { return (int32_t)v; }

static void open_file(uaecptr cookie, uae_u16 flags)
{
  for (unsigned i = 0; i < 32; i++)
    nf_write_byte(FILEP + i, 0);
  nf_write_word(FILEP + 0, 1);          /* links */
  nf_write_word(FILEP + 2, flags);
  hostfs_copy_cookie(FILEP + 12, cookie);
}

static std::string slurp(const std::string &p)
{
  FILE *f = fopen(p.c_str(), "rb");
  if (!f) return "<missing>";
  std::string s; int c;
  while ((c = fgetc(f)) != EOF) s += (char)c;
  fclose(f);
  return s;
}

static void mount(const char *dir, bool ro)
{
  memset(&g_nf_config, 0, sizeof g_nf_config);
  memset(g_hostfs_mounts, 0, sizeof g_hostfs_mounts);
  g_nf_config.hostfs[0].enabled = true;
  g_nf_config.hostfs[0].readonly = ro;
  snprintf(g_nf_config.hostfs[0].path, sizeof g_nf_config.hostfs[0].path, "%s", dir);
  str(NAME, "u:\\s");
  CHECK(call(HOSTFS_XFS_INIT, {HOSTFS_MINT_DEV_BASE, NAME, 0, 0, 0x1234, 0x5678}) == 0, "init");
  CHECK(call(HOSTFS_XFS_ROOT, {HOSTFS_MINT_DEV_BASE, ROOT}) == 0, "root");
}

int main(void)
{
  natmem_offset = (uae_u8 *)mmap(NULL, 0x01100000, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  tt_ram_available = true;
  tt_ram_size = 0x00100000;

  char tmpl[] = "/tmp/hostfs-rw-XXXXXX";
  const char *dir = mkdtemp(tmpl);
  std::string d = dir;
  mount(dir, false);

  /* create + open for writing + write */
  str(NAME, "Hello.txt");
  CHECK(call(HOSTFS_XFS_CREATE, {ROOT, NAME, 0644, 0, C1}) == 0, "create");
  CHECK(access((d + "/Hello.txt").c_str(), F_OK) == 0, "created on the host");
  open_file(C1, MINT_O_RDWR | MINT_O_CREAT | MINT_O_TRUNC);
  CHECK(call(HOSTFS_DEV_OPEN, {FILEP}) == 0, "open rw");
  const char *text = "Basilisk was here";
  nf_write_buffer(BUF, (const uae_u8 *)text, (uae_u32)strlen(text));
  CHECK(call(HOSTFS_DEV_WRITE, {FILEP, BUF, (uae_u32)strlen(text)}) == strlen(text), "write");
  CHECK(slurp(d + "/Hello.txt") == text, "content '%s'", slurp(d + "/Hello.txt").c_str());

  /* seek + overwrite in the middle (a disk image is written in place) */
  CHECK(call(HOSTFS_DEV_LSEEK, {FILEP, 0, 0}) == 0, "seek");
  nf_write_buffer(BUF, (const uae_u8 *)"b", 1);
  CHECK(call(HOSTFS_DEV_WRITE, {FILEP, BUF, 1}) == 1, "write 1");
  CHECK(slurp(d + "/Hello.txt") == "basilisk was here", "overwrite '%s'",
        slurp(d + "/Hello.txt").c_str());

  /* read back through the same handle */
  CHECK(call(HOSTFS_DEV_LSEEK, {FILEP, 9, 0}) == 9, "seek 9");
  CHECK(call(HOSTFS_DEV_READ, {FILEP, BUF, 3}) == 3, "read");
  CHECK(nf_read_byte(BUF) == 'w' && nf_read_byte(BUF + 2) == 's', "read back");

  /* truncate */
  nf_write_long(BUF, 8);
  CHECK(call(HOSTFS_DEV_IOCTL, {FILEP, MINT_FTRUNCATE, BUF}) == 0, "ftruncate");
  CHECK(slurp(d + "/Hello.txt") == "basilisk", "truncated '%s'", slurp(d + "/Hello.txt").c_str());

  /* set the date: 1 Jan 1999 12:34:56 */
  uae_u32 dt = ((uae_u32)((12 << 11) | (34 << 5) | (56 / 2)) << 16) |
               (uae_u32)(((1999 - 1980) << 9) | (1 << 5) | 1);
  nf_write_long(BUF, dt);
  CHECK(call(HOSTFS_DEV_DATIME, {FILEP, BUF, 1}) == 0, "datime set");
  nf_write_long(BUF, 0);
  CHECK(call(HOSTFS_DEV_DATIME, {FILEP, BUF, 0}) == 0, "datime get");
  CHECK(nf_read_long(BUF) == dt, "datime %08X want %08X", nf_read_long(BUF), dt);
  CHECK(call(HOSTFS_DEV_CLOSE, {FILEP}) == 0, "close");

  /* an existing file opened for writing with O_TRUNC */
  str(NAME, "HELLO.TXT");                       /* other case: same file */
  CHECK(call(HOSTFS_XFS_LOOKUP, {ROOT, NAME, C1}) == 0, "lookup other case");
  open_file(C1, MINT_O_WRONLY | MINT_O_TRUNC);
  CHECK(call(HOSTFS_DEV_OPEN, {FILEP}) == 0, "open trunc");
  CHECK(slurp(d + "/Hello.txt").empty(), "O_TRUNC emptied it");
  CHECK(call(HOSTFS_DEV_CLOSE, {FILEP}) == 0, "close 2");

  /* read-only attribute */
  CHECK(call(HOSTFS_XFS_CHATTR, {C1, 0x01}) == 0, "chattr ro");
  struct stat st;
  stat((d + "/Hello.txt").c_str(), &st);
  CHECK(!(st.st_mode & 0222), "write bits cleared (%o)", st.st_mode & 0777);
  CHECK(call(HOSTFS_XFS_CHATTR, {C1, 0x00}) == 0, "chattr rw");
  stat((d + "/Hello.txt").c_str(), &st);
  CHECK(st.st_mode & 0200, "owner write back (%o)", st.st_mode & 0777);

  /* mkdir, rename into it, case-only rename, remove, rmdir */
  str(NAME, "Folder");
  CHECK(call(HOSTFS_XFS_MKDIR, {ROOT, NAME, 0755}) == 0, "mkdir");
  CHECK(call(HOSTFS_XFS_LOOKUP, {ROOT, NAME, C2}) == 0, "lookup dir");
  str(NAME, "hello.txt");
  str(NAME2, "Moved.TXT");
  CHECK(call(HOSTFS_XFS_RENAME, {ROOT, NAME, C2, NAME2}) == 0, "rename into dir");
  CHECK(access((d + "/Folder/Moved.TXT").c_str(), F_OK) == 0, "moved");
  CHECK(access((d + "/Hello.txt").c_str(), F_OK) != 0, "old name gone");
  str(NAME, "moved.txt");
  str(NAME2, "moved.txt");
  CHECK(call(HOSTFS_XFS_RENAME, {C2, NAME, C2, NAME2}) == 0, "case rename");
  CHECK(access((d + "/Folder/moved.txt").c_str(), F_OK) == 0, "case changed");
  str(NAME, "MOVED.TXT");
  CHECK(call(HOSTFS_XFS_REMOVE, {C2, NAME}) == 0, "remove");
  CHECK(access((d + "/Folder/moved.txt").c_str(), F_OK) != 0, "removed");
  CHECK(sres(call(HOSTFS_XFS_REMOVE, {C2, NAME})) == (int32_t)TOS_EFILNF, "remove missing");
  str(NAME, "folder");
  CHECK(call(HOSTFS_XFS_RMDIR, {ROOT, NAME}) == 0, "rmdir");
  CHECK(access((d + "/Folder").c_str(), F_OK) != 0, "dir removed");

  /* unsafe names are refused */
  str(NAME, "../escape");
  CHECK(call(HOSTFS_XFS_CREATE, {ROOT, NAME, 0644, 0, C1}) != 0, "create ../ refused");
  CHECK(access((d + "/../escape").c_str(), F_OK) != 0, "nothing outside the root");

  /* a `ro` drive */
  FILE *f = fopen((d + "/keep.txt").c_str(), "w"); fputs("keep", f); fclose(f);
  mount(dir, true);
  str(NAME, "new.txt");
  CHECK(sres(call(HOSTFS_XFS_CREATE, {ROOT, NAME, 0644, 0, C1})) == (int32_t)TOS_EROFS, "ro create");
  str(NAME, "keep.txt");
  CHECK(call(HOSTFS_XFS_LOOKUP, {ROOT, NAME, C1}) == 0, "ro lookup");
  open_file(C1, MINT_O_RDWR);
  CHECK(sres(call(HOSTFS_DEV_OPEN, {FILEP})) == (int32_t)TOS_EROFS, "ro open rw");
  open_file(C1, 0);
  CHECK(call(HOSTFS_DEV_OPEN, {FILEP}) == 0, "ro open read");
  CHECK(call(HOSTFS_DEV_CLOSE, {FILEP}) == 0, "ro close");
  CHECK(sres(call(HOSTFS_XFS_REMOVE, {ROOT, NAME})) == (int32_t)TOS_EROFS, "ro remove");
  CHECK(slurp(d + "/keep.txt") == "keep", "ro drive untouched");

  std::string rm = "rm -rf '" + d + "'";
  if (system(rm.c_str())) {}
  if (fails) {
    fprintf(stderr, "hostfs-rw: %d FAILED\n", fails);
    return 1;
  }
  printf("hostfs-rw: all writes OK (create/open/write/seek/read/truncate/datime/"
         "chattr/mkdir/rename/remove/rmdir, ro drive refused)\n");
  return 0;
}

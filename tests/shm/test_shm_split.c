#define _GNU_SOURCE 
#include "kvspace_test_hooks.h"
#include "test_wire.h"
#include "test_util.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "test_public_io.h"
#define VALUE_REGION_SIZE (8UL * 64 * 64 * 64 * 64)
#define INITIAL_KEY_BYTES (64UL * 1024 * 1024)
#define GROW_KEYS 16000
#define GROW_KEY_LEN 4200
static void key_of(char *buf, size_t n, int i) {
  unsigned x = (unsigned)i * 2654435761u + 12345u;
  int p = snprintf(buf, n, "/L%07d-", i);
  while (p < GROW_KEY_LEN && p < (int)n - 1) {
    x = x * 1103515245u + 12345u;
    buf[p++] = (char)('a' + ((x >> 16) % 26));
  }
  buf[p] = 0;
}
static int set_int32(kvspace_t *kv, const char *key, int32_t v) {
  uint8_t raw[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                    (uint8_t)(v >> 24)};
  uint8_t *xv;
  uint64_t n = 0;
  if (kvspace_test_wire_scalar(raw, 4, "", &xv, &n) != 0)
    return -1;
  int rc = t_set_wire(kv, key, xv, (int32_t)n);
  free(xv);
  return rc;
}
static int32_t get_int32(kvspace_t *kv, const char *key) {
  int32_t len = 0;
  uint8_t *d = t_get_wire(kv, key, 1, &len);
  if (!d || len <= 0)
    return -1;
  kvspaceXvalueHead h;
  memcpy(&h, d, sizeof h);
  if (kvspaceXvalueHeadLen(&h) != 4)
    return -1;
  const uint8_t *b = d + KVSPACE_XVALUE_HEAD_LEN;
  return (int32_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                   ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24));
}
static int fill_keys(kvspace_t *kv) {
  char key[GROW_KEY_LEN + 8];
  int fail = 0;
  for (int i = 0; i < GROW_KEYS; i++) {
    key_of(key, sizeof key, i);
    fail += set_int32(kv, key, i) != 0;
  }
  return fail;
}
static int check_keys(kvspace_t *kv, int step) {
  char key[GROW_KEY_LEN + 8];
  int bad = 0;
  for (int i = 0; i < GROW_KEYS; i += step) {
    key_of(key, sizeof key, i);
    bad += get_int32(kv, key) != i;
  }
  return bad;
}
static void t_layout(const char *db, const char *head, const char *data) {
  printf("[layout] three files created, sizes, basic set/get\n");
  kvspace_t *kv = t_open(db, VALUE_REGION_SIZE);
  REQUIRE(kv != NULL, "open failed");
  CHECK(fsize(head) > 0, "head file missing");
  CHECK(fsize(data) == (off_t)VALUE_REGION_SIZE, "data file size %ld",
        (long)fsize(data));
  off_t main_sz = fsize(db);
  CHECK(main_sz > (off_t)INITIAL_KEY_BYTES && main_sz < (off_t)INITIAL_KEY_BYTES + 4096,
        "main file size %ld", (long)main_sz);
  CHECK(set_int32(kv, "/a", 42) == 0, "set /a");
  CHECK(get_int32(kv, "/a") == 42, "get /a");
  t_close(kv);
}
static void t_bad_size(const char *dir) {
  printf("[bad-size] data_size not 8*64^k is rejected before any file is "
         "created\n");
  char p[512], head[600], data[600];
  snprintf(p, sizeof p, "%s/bad", dir);
  snprintf(head, sizeof head, "%s.values.head", p);
  snprintf(data, sizeof data, "%s.values.body", p);
  CHECK(t_open(p, 16) == NULL,
        "16 accepted");
  CHECK(t_open(p, 8 * 64 * 3) == NULL, "8*64*3 accepted");
  CHECK(fsize(p) < 0 && fsize(head) < 0 && fsize(data) < 0,
        "files left behind");
}
static void t_bad_magic(const char *dir) {
  printf("[magic] a file that is not a store is rejected\n");
  char p[512];
  snprintf(p, sizeof p, "%s/bad-magic", dir);
  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
  REQUIRE(fd >= 0, "create stub");
  static const char junk[4096] = "not-a-store";
  CHECK(write(fd, junk, sizeof junk) == (ssize_t)sizeof junk, "write stub");
  close(fd);
  CHECK(t_open(p, VALUE_REGION_SIZE) == NULL, "junk file accepted");
  unlink(p);
}
static void t_grow_and_reopen(const char *db) {
  printf("[grow] %d keys force key region growth, then verify across reopen\n",
         GROW_KEYS);
  kvspace_t *kv = t_open(db, VALUE_REGION_SIZE);
  REQUIRE(kv != NULL, "open failed");
  off_t before = fsize(db);
  int set_fail = fill_keys(kv);
  CHECK(set_fail == 0, "%d sets failed", set_fail);
  off_t after = fsize(db);
  CHECK(after >= (off_t)(2 * INITIAL_KEY_BYTES),
        "main file did not grow: %ld -> %ld", (long)before, (long)after);
  printf("  main file %ld -> %ld bytes\n", (long)before, (long)after);
  int bad = check_keys(kv, 7);
  CHECK(bad == 0, "%d keys unreadable after grow", bad);
  CHECK(get_int32(kv, "/a") == 42, "pre-existing /a lost");
  t_close(kv);
  kv = t_open(db, 8);
  REQUIRE(kv != NULL, "reopen failed");
  CHECK(fsize(db) == after, "reopen changed main file size");
  bad = check_keys(kv, 13);
  CHECK(bad == 0, "%d keys unreadable after reopen", bad);
  CHECK(set_int32(kv, "/after-reopen", 7) == 0, "set after reopen");
  CHECK(get_int32(kv, "/after-reopen") == 7, "get after reopen");
  t_close(kv);
}
static void t_cross_process(const char *dir) {
  printf("[xproc] one process grows, another syncs and reads the grown area\n");
  char db[512];
  snprintf(db, sizeof db, "%s/xp", dir);
  kvspace_t *kv = t_open(db, VALUE_REGION_SIZE);
  REQUIRE(kv != NULL, "open failed");
  CHECK(set_int32(kv, "/seed", 1) == 0, "seed");
  kvspace_anchor_t anchor;
  CHECK(kvspaceMakeIndex(kv, "/old/", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "create before growth");
  CHECK(kvspaceAnchorOf(kv, "/old/", 5, NULL, KVSPACE_TEXT_LITERAL, &anchor) == KVSPACE_OK, "anchor before growth");
  int to_child[2], to_parent[2];
  REQUIRE(pipe(to_child) == 0 && pipe(to_parent) == 0, "pipe");
  pid_t pid = fork();
  REQUIRE(pid >= 0, "fork");
  if (pid == 0) {
    close(to_child[1]);
    close(to_parent[0]);
    kvspace_t *ckv = t_open(db, VALUE_REGION_SIZE);
    if (!ckv)
      _exit(10);
    if (get_int32(ckv, "/seed") != 1)
      _exit(11);
    char c = 'r';
    if (write(to_parent[1], &c, 1) != 1)
      _exit(12);
    if (read(to_child[0], &c, 1) != 1)
      _exit(13);
    uint64_t offset;
    if (kvspaceRealloc(ckv, "resumed", 7, &anchor, KVSPACE_TEXT_LITERAL, 16, 0, &offset) ||
        kvspaceFree(ckv, "resumed", 7, &anchor, KVSPACE_TEXT_LITERAL) ||
        kvspaceRealloc(ckv, "resumed", 7, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset))
      _exit(17);
    char key[GROW_KEY_LEN + 8];
    key_of(key, sizeof key, GROW_KEYS - 1);
    if (get_int32(ckv, key) != GROW_KEYS - 1)
      _exit(14);
    key_of(key, sizeof key, 0);
    if (get_int32(ckv, key) != 0)
      _exit(15);
    if (set_int32(ckv, "/from-child", 99) != 0)
      _exit(16);
    t_close(ckv);
    _exit(0);
  }
  close(to_child[0]);
  close(to_parent[1]);
  char c;
  CHECK(read(to_parent[0], &c, 1) == 1 && c == 'r', "child ready");
  int set_fail = fill_keys(kv);
  CHECK(set_fail == 0, "%d sets failed", set_fail);
  CHECK(fsize(db) >= (off_t)(2 * INITIAL_KEY_BYTES), "parent did not grow");
  c = 'g';
  CHECK(write(to_child[1], &c, 1) == 1, "signal child");
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "child exit status %d (signal %d)",
        WIFEXITED(status) ? WEXITSTATUS(status) : -1,
        WIFSIGNALED(status) ? WTERMSIG(status) : 0);
  CHECK(kvspaceFree(kv, "/old/resumed", 12, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "anchored write after growth");
  CHECK(get_int32(kv, "/from-child") == 99, "parent sees child's write");
  t_close(kv);
}
static void test_immediate_reuse(const char *directory) {
  char path[512];
  snprintf(path, sizeof path, "%s/reuse", directory);
  const uint64_t capacity = 512;
  const uint64_t member_body = capacity - 3 * KVSPACE_XVALUE_HEAD_LEN;
  void *writer = t_open(path, capacity);
  void *reader = t_open(path, capacity);
  REQUIRE(writer && reader, "open reuse handles");
  uint64_t original, offset;
  kvspace_anchor_t root, anchor;
  REQUIRE(kvspaceAnchorOf(reader, "/", 1, NULL, KVSPACE_TEXT_LITERAL, &root) == KVSPACE_OK, "default root anchor");
  CHECK(kvspaceMakeIndex(writer, "/frame/", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "create frame");
  CHECK(kvspaceResolveOffset(reader, "/frame/", 7, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_OK, "directory has a value");
  CHECK(kvspaceAnchorOf(reader, "/frame/", 7, NULL, KVSPACE_TEXT_LITERAL, &anchor) == KVSPACE_OK, "frame anchor");
  CHECK(kvspaceRealloc(writer, "x", 1, &anchor, KVSPACE_TEXT_LITERAL, member_body, 0, &original) == KVSPACE_OK && original == 0,
        "fill remaining space at offset zero");
  CHECK(kvspaceResolveOffset(reader, "x", 1, &anchor, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_OK && offset == original,
        "resolve frame member");
  CHECK(kvspaceDeleteTree(writer, "/frame/", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "remove frame and its member");
  CHECK(kvspaceRealloc(writer, "/marker", 7, NULL, KVSPACE_TEXT_LITERAL, 0, 0, &offset) == KVSPACE_OK, "reuse directory space");
  CHECK(kvspaceRealloc(writer, "new", 3, &root, KVSPACE_TEXT_LITERAL, member_body, 0, &offset) == KVSPACE_OK && offset == original,
        "reuse member before next reader call");
  CHECK(kvspaceResolveOffset(reader, "x", 1, &anchor, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_ANCHOR_INVALID, "directory anchor expired");
  CHECK(kvspaceResolveOffset(reader, "/frame/", 7, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_MISSING, "directory removed");
  CHECK(kvspaceRealloc(writer, "/failed", 7, NULL, KVSPACE_TEXT_LITERAL, 0, 0, &offset) == KVSPACE_BACKEND, "full store");
  CHECK(kvspaceResolveOffset(reader, "/failed", 7, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_MISSING, "no key without value");
  CHECK(kvspaceFree(reader, "/new", 4, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "delete from another connection");
  CHECK(kvspaceRealloc(reader, "/next", 5, NULL, KVSPACE_TEXT_LITERAL, member_body, 0, &offset) == KVSPACE_OK && offset == original, "single reuse");
  CHECK(kvspaceDeleteTree(writer, "/", 1, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "empty store");
  CHECK(kvspaceResolveOffset(reader, NULL, 0, &root, KVSPACE_KEY_BINARY, &offset) == KVSPACE_OK, "root anchor survives clearing");
  CHECK(kvspaceRealloc(writer, "grow", 4, &root, KVSPACE_TEXT_LITERAL, 8, 0, &original) == KVSPACE_OK, "create through original root anchor");
  CHECK(kvspaceResolveOffset(reader, "/grow", 5, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_OK && offset == original, "resolve small value");
  const uint64_t replacement_body = member_body - 8;
  CHECK(kvspaceRealloc(writer, "/grow", 5, NULL, KVSPACE_TEXT_LITERAL, replacement_body + 1, 0, &offset) == KVSPACE_BACKEND, "replacement cannot fit");
  CHECK(kvspaceResolveOffset(reader, "/grow", 5, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_OK && offset == original, "retain original pair");
  CHECK(kvspaceRealloc(writer, "/grow", 5, NULL, KVSPACE_TEXT_LITERAL, replacement_body, 0, &offset) == KVSPACE_OK && offset != original, "replace value");
  CHECK(kvspaceRealloc(writer, "/other", 6, NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset) == KVSPACE_OK && offset == original, "reuse replaced space");
  t_close(reader);
  t_close(writer);
}
int main(int argc, char **argv) {
  char tmpl[] = "/tmp/kvspace-split-XXXXXX";
  const char *dir = argc > 1 ? argv[1] : mkdtemp(tmpl);
  if (!dir) {
    perror("mkdtemp");
    return 2;
  }
  char db[512], head[600], data[600];
  snprintf(db, sizeof db, "%s/db", dir);
  snprintf(head, sizeof head, "%s.values.head", db);
  snprintf(data, sizeof data, "%s.values.body", db);
  t_layout(db, head, data);
  t_bad_size(dir);
  t_bad_magic(dir);
  t_grow_and_reopen(db);
  t_cross_process(dir);
  test_immediate_reuse(dir);
  if (argc <= 1) {
    char cmd[700];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0)
      fprintf(stderr, "cleanup failed: %s\n", dir);
  }
  printf(failures ? "FAILED (%d)\n" : "OK\n", failures);
  return failures ? 1 : 0;
}

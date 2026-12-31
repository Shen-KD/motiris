/* Malformed-argument, bounds and atomic-failure tests for filetools.c. */
#include "motiris.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail_open_once;
static int fail_mkstemp_once;
static int fail_write_once;
static int zero_write_once;
static int short_write_once;
static int fail_sync_once;
static int fail_close_once;
static int fail_rename_once;
static int short_read_state;
static int fail_malloc_after = -1;
static int guard_enabled = 1;
static int race_kind;
static char race_target[PATH_MAX];
static char race_backup[PATH_MAX + 64];
static char race_outside[PATH_MAX + 64];
static char race_open[PATH_MAX + 64];
static char skill_file[PATH_MAX];

static int filetools_test_open(const char *path, int flags, ...);
static int filetools_test_openat(int dirfd, const char *path, int flags, ...);
static int filetools_test_mkstemp(char *path);
static ssize_t filetools_test_read(int fd, void *buffer, size_t count);
static ssize_t filetools_test_write(int fd, const void *buffer, size_t count);
static int filetools_test_fsync(int fd);
static int filetools_test_close(int fd);
static int filetools_test_rename(const char *oldpath, const char *newpath);
static void *filetools_test_malloc(size_t size);

#define open filetools_test_open
#define openat filetools_test_openat
#define mkstemp filetools_test_mkstemp
#define read filetools_test_read
#define write filetools_test_write
#define fsync filetools_test_fsync
#define close filetools_test_close
#define rename filetools_test_rename
#define malloc filetools_test_malloc
#include "../src/tools/filetools.c"
#undef open
#undef openat
#undef mkstemp
#undef read
#undef write
#undef fsync
#undef close
#undef rename
#undef malloc

static void race_replace(const char *path) {
  if (!race_kind) return;
  if (race_kind == 5) {
    if (strcmp(path, "..")) return;
    race_kind = 0;
    if (rename(race_target, race_backup)) {
      perror("root pivot rename hook");
      exit(1);
    }
    return;
  }
  const char *leaf = strrchr(path, '/');
  leaf = leaf ? leaf + 1 : path;
  if ((race_kind == 1 && strcmp(leaf, "victim.txt")) ||
      (race_kind == 2 && strcmp(leaf, "dir")) ||
      (race_kind == 3 && strcmp(path, race_open) && strcmp(leaf, "parent")) ||
      (race_kind == 4 && strcmp(leaf, "SKILL.md")))
    return;
  race_kind = 0;
  if (rename(race_target, race_backup) ||
      symlink(race_outside, race_target)) {
    perror("race replacement hook");
    exit(1);
  }
}

static int filetools_test_open(const char *path, int flags, ...) {
  race_replace(path);
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  if (fail_open_once) {
    fail_open_once = 0;
    errno = EIO;
    return -1;
  }
  return (flags & O_CREAT) ? open(path, flags, mode) : open(path, flags);
}

static int filetools_test_openat(int dirfd, const char *path, int flags, ...) {
  race_replace(path);
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  return (flags & O_CREAT) ? openat(dirfd, path, flags, mode)
                           : openat(dirfd, path, flags);
}

static int filetools_test_mkstemp(char *path) {
  if (fail_mkstemp_once) {
    fail_mkstemp_once = 0;
    errno = EIO;
    return -1;
  }
  return mkstemp(path);
}

static ssize_t filetools_test_read(int fd, void *buffer, size_t count) {
  if (short_read_state == 1) {
    short_read_state = 2;
    return read(fd, buffer, count > 2 ? count - 2 : 0);
  }
  if (short_read_state == 2) {
    short_read_state = 0;
    return 0;
  }
  return read(fd, buffer, count);
}

static ssize_t filetools_test_write(int fd, const void *buffer, size_t count) {
  if (fail_write_once) {
    fail_write_once = 0;
    errno = EIO;
    return -1;
  }
  if (zero_write_once) {
    zero_write_once = 0;
    return 0;
  }
  if (short_write_once && count > 1) {
    short_write_once = 0;
    return write(fd, buffer, count / 2);
  }
  return write(fd, buffer, count);
}

static int filetools_test_fsync(int fd) {
  if (fail_sync_once) {
    fail_sync_once = 0;
    errno = EIO;
    return -1;
  }
  return fsync(fd);
}

static int filetools_test_close(int fd) {
  int flags = fcntl(fd, F_GETFL);
  int inject = fail_close_once && flags >= 0 &&
               (flags & O_ACCMODE) != O_RDONLY;
  int rc = close(fd);
  if (inject) {
    fail_close_once = 0;
    errno = EIO;
    return -1;
  }
  return rc;
}

static int filetools_test_rename(const char *oldpath, const char *newpath) {
  if (fail_rename_once) {
    fail_rename_once = 0;
    errno = EIO;
    return -1;
  }
  return rename(oldpath, newpath);
}

static void *filetools_test_malloc(size_t size) {
  if (fail_malloc_after >= 0) {
    if (!fail_malloc_after) {
      fail_malloc_after = -1;
      errno = ENOMEM;
      return NULL;
    }
    fail_malloc_after--;
  }
  return malloc(size);
}

void motiris_register_tool(MotirisAgent *a, const MotirisTool *t) {
  (void)a;
  (void)t;
}

int motiris_workspace_guard_enabled(const MotirisAgent *a) {
  (void)a;
  return guard_enabled;
}

int motiris_skill_file_readable(const char *canonical_path) {
  return skill_file[0] && !strcmp(canonical_path, skill_file);
}

static void die(const char *message) {
  fprintf(stderr, "filetools-unit: FAIL: %s\n", message);
  exit(1);
}

static void reset_faults(void) {
  fail_open_once = 0;
  fail_mkstemp_once = 0;
  fail_write_once = 0;
  zero_write_once = 0;
  short_write_once = 0;
  fail_sync_once = 0;
  fail_close_once = 0;
  fail_rename_once = 0;
  short_read_state = 0;
  fail_malloc_after = -1;
}

static char *call_read(const char *path) {
  cJSON *args = cJSON_CreateObject();
  if (!args || !cJSON_AddStringToObject(args, "path", path))
    die("allocate read arguments");
  char *json = cJSON_PrintUnformatted(args);
  cJSON_Delete(args);
  if (!json) die("print read arguments");
  char *result = read_file_call(json, NULL);
  free(json);
  if (!result) die("read_file returned NULL");
  return result;
}

static char *call_write(const char *path, const char *content) {
  cJSON *args = cJSON_CreateObject();
  if (!args || !cJSON_AddStringToObject(args, "path", path) ||
      !cJSON_AddStringToObject(args, "content", content))
    die("allocate write arguments");
  char *json = cJSON_PrintUnformatted(args);
  cJSON_Delete(args);
  if (!json) die("print write arguments");
  char *result = write_call(json, NULL);
  free(json);
  if (!result) die("write_file returned NULL");
  return result;
}

static char *call_patch(const char *path, const char *old_text,
                        const char *new_text) {
  cJSON *args = cJSON_CreateObject();
  if (!args || !cJSON_AddStringToObject(args, "path", path) ||
      !cJSON_AddStringToObject(args, "old", old_text) ||
      !cJSON_AddStringToObject(args, "new", new_text))
    die("allocate patch arguments");
  char *json = cJSON_PrintUnformatted(args);
  cJSON_Delete(args);
  if (!json) die("print patch arguments");
  char *result = patch_call(json, NULL);
  free(json);
  if (!result) die("patch returned NULL");
  return result;
}

static void expect_error(const char *result) {
  cJSON *json = cJSON_Parse(result);
  cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "error");
  if (!cJSON_IsObject(json) || !cJSON_IsString(error) || !error->valuestring[0] ||
      cJSON_GetObjectItemCaseSensitive(json, "ok") ||
      cJSON_GetObjectItemCaseSensitive(json, "replaced"))
    die(result);
  cJSON_Delete(json);
}

static void expect_error_message(const char *result, const char *expected) {
  cJSON *json = cJSON_Parse(result);
  cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "error");
  if (!cJSON_IsObject(json) || !cJSON_IsString(error) ||
      strcmp(error->valuestring, expected) || strlen(result) > 160)
    die(result);
  cJSON_Delete(json);
}

static void expect_written(const char *result) {
  cJSON *json = cJSON_Parse(result);
  cJSON *ok = cJSON_GetObjectItemCaseSensitive(json, "ok");
  if (!cJSON_IsString(ok) || strcmp(ok->valuestring, "written")) die(result);
  cJSON_Delete(json);
}

static void expect_replaced(const char *result, int expected) {
  cJSON *json = cJSON_Parse(result);
  cJSON *replaced = cJSON_GetObjectItemCaseSensitive(json, "replaced");
  if (!cJSON_IsBool(replaced) || cJSON_IsTrue(replaced) != expected) die(result);
  cJSON_Delete(json);
}

static void expect_read_content(const char *result, const char *expected) {
  cJSON *json = cJSON_Parse(result);
  cJSON *content = cJSON_GetObjectItemCaseSensitive(json, "content");
  if (!cJSON_IsString(content) || strcmp(content->valuestring, expected))
    die(result);
  cJSON_Delete(json);
}

static void write_raw(const char *path, const void *data, size_t length) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0640);
  if (fd < 0) die("open raw file");
  const char *p = data;
  size_t done = 0;
  while (done < length) {
    ssize_t n = write(fd, p + done, length - done);
    if (n <= 0) die("write raw file");
    done += (size_t)n;
  }
  if (close(fd)) die("close raw file");
}

static void expect_bytes(const char *path, const void *data, size_t length) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) die("open preserved file");
  char *buffer = malloc(length ? length : 1);
  if (!buffer) die("allocate preserved buffer");
  size_t done = 0;
  while (done < length) {
    ssize_t n = read(fd, buffer + done, length - done);
    if (n <= 0) die("read preserved file");
    done += (size_t)n;
  }
  char extra;
  if (read(fd, &extra, 1) != 0 || memcmp(buffer, data, length))
    die("file was not preserved byte-for-byte");
  free(buffer);
  close(fd);
}

static void expect_no_temps(const char *workspace) {
  size_t size = strlen(workspace) + sizeof("/.motiris-tmp-*");
  char *pattern = malloc(size);
  if (!pattern) die("allocate temporary glob");
  snprintf(pattern, size, "%s/.motiris-tmp-*", workspace);
  glob_t matches;
  int rc = glob(pattern, 0, NULL, &matches);
  free(pattern);
  if (rc == 0) {
    globfree(&matches);
    die("temporary file left behind");
  }
  if (rc != GLOB_NOMATCH) die("temporary glob failed");
}

static void check_malformed(const char *victim, const char *original) {
  static const char *bad_read[] = {
    "{}", "{\"path\":null}", "{\"path\":7}", "{\"path\":[]}"
  };
  static const char *bad_write_path[] = {
    "{\"content\":\"x\"}",
    "{\"path\":null,\"content\":\"x\"}",
    "{\"path\":7,\"content\":\"x\"}",
    "{\"path\":[],\"content\":\"x\"}"
  };
  static const char *bad_content[] = {
    "{\"path\":\"victim.txt\"}",
    "{\"path\":\"victim.txt\",\"content\":null}",
    "{\"path\":\"victim.txt\",\"content\":7}",
    "{\"path\":\"victim.txt\",\"content\":[]}"
  };
  static const char *bad_patch_path[] = {
    "{\"old\":\"OLD\",\"new\":\"x\"}",
    "{\"path\":null,\"old\":\"OLD\",\"new\":\"x\"}",
    "{\"path\":7,\"old\":\"OLD\",\"new\":\"x\"}",
    "{\"path\":[],\"old\":\"OLD\",\"new\":\"x\"}"
  };
  static const char *bad_old[] = {
    "{\"path\":\"victim.txt\",\"new\":\"x\"}",
    "{\"path\":\"victim.txt\",\"old\":null,\"new\":\"x\"}",
    "{\"path\":\"victim.txt\",\"old\":7,\"new\":\"x\"}",
    "{\"path\":\"victim.txt\",\"old\":[],\"new\":\"x\"}",
    "{\"path\":\"victim.txt\",\"old\":\"\",\"new\":\"x\"}"
  };
  static const char *bad_new[] = {
    "{\"path\":\"victim.txt\",\"old\":\"OLD\"}",
    "{\"path\":\"victim.txt\",\"old\":\"OLD\",\"new\":null}",
    "{\"path\":\"victim.txt\",\"old\":\"OLD\",\"new\":7}",
    "{\"path\":\"victim.txt\",\"old\":\"OLD\",\"new\":[]}"
  };
#define CHECK_BAD(calls, call, preserve, message) do { \
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls)[0]; i++) { \
      char *result = (call); \
      expect_error_message(result, message); \
      free(result); \
      if (preserve) expect_bytes(victim, original, strlen(original)); \
    } \
    reset_faults(); \
  } while (0)
  CHECK_BAD(bad_read, read_file_call(bad_read[i], NULL), 0,
            "path required (string)");
  CHECK_BAD(bad_write_path, write_call(bad_write_path[i], NULL), 1,
            "path required (string)");
  CHECK_BAD(bad_content, write_call(bad_content[i], NULL), 1,
            "content required (string)");
  CHECK_BAD(bad_patch_path, patch_call(bad_patch_path[i], NULL), 1,
            "path required (string)");
  CHECK_BAD(bad_old, patch_call(bad_old[i], NULL), 1,
            "old text required (non-empty string)");
  CHECK_BAD(bad_new, patch_call(bad_new[i], NULL), 1,
            "new required (string)");
#undef CHECK_BAD
}

static void check_atomic_fault(const char *victim, const char *original,
                               int patch, int fault) {
  write_raw(victim, original, strlen(original));
  reset_faults();
  if (fault == 1) fail_mkstemp_once = 1;
  if (fault == 2) fail_write_once = 1;
  if (fault == 3) zero_write_once = 1;
  if (fault == 4) fail_sync_once = 1;
  if (fault == 5) fail_close_once = 1;
  if (fault == 6) fail_rename_once = 1;
  if (fault == 7) fail_malloc_after = 0;
  if (fault == 8) fail_malloc_after = 1;
  if (fault == 9) fail_malloc_after = 2;
  char *result = patch ? call_patch("victim.txt", "OLD", "replacement")
                       : call_write("victim.txt", "replacement");
  expect_error(result);
  free(result);
  expect_bytes(victim, original, strlen(original));
  expect_no_temps(workspace());
  reset_faults();
}

static void check_read_race(const char *ws, int kind) {
  char outside[] = "/tmp/motiris-filetools-outside-XXXXXX";
  if (!mkdtemp(outside)) die("mkdtemp outside");
  char path[PATH_MAX + 16], olddir[PATH_MAX];
  snprintf(race_outside, sizeof race_outside, "%s/victim.txt", outside);
  write_raw(race_outside, "OUTSIDE-SECRET", 14);
  if (kind == 1) {
    snprintf(race_target, sizeof race_target, "%s/victim.txt", ws);
    snprintf(race_backup, sizeof race_backup, "%s/victim.old", ws);
    write_raw(race_target, "INSIDE", 6);
  } else {
    snprintf(race_target, sizeof race_target, "%s/dir", ws);
    snprintf(race_backup, sizeof race_backup, "%s/dir.old", ws);
    snprintf(path, sizeof path, "%s/victim.txt", race_target);
    if (mkdir(race_target, 0700)) die("mkdir race directory");
    write_raw(path, "INSIDE", 6);
    snprintf(olddir, sizeof olddir, "%s", outside);
    snprintf(race_outside, sizeof race_outside, "%s", outside);
  }

  race_kind = kind;
  char *result = read_file_call(kind == 1
      ? "{\"path\":\"victim.txt\"}" : "{\"path\":\"dir/victim.txt\"}", NULL);
  if (race_kind) die("race replacement hook was not reached");
  struct stat st;
  if (lstat(race_target, &st) || !S_ISLNK(st.st_mode) ||
      unlink(race_target) || rename(race_backup, race_target))
    die("restore race replacement");
  if (kind == 1)
    expect_bytes(race_outside, "OUTSIDE-SECRET", 14);
  else {
    snprintf(path, sizeof path, "%s/victim.txt", olddir);
    expect_bytes(path, "OUTSIDE-SECRET", 14);
  }
  expect_error(result);
  if (strstr(result, "OUTSIDE-SECRET")) die("outside sentinel leaked");
  free(result);

  if (kind == 1) {
    if (unlink(race_target) || unlink(race_outside)) die("clean final race");
  } else {
    snprintf(path, sizeof path, "%s/victim.txt", race_target);
    if (unlink(path) || rmdir(race_target)) die("clean ancestor race");
    snprintf(path, sizeof path, "%s/victim.txt", olddir);
    if (unlink(path)) die("clean outside sentinel");
  }
  if (rmdir(outside)) die("rmdir outside");
}

static void check_root_ancestor_race(const char *ws) {
  static const char sentinel[] = "OUTSIDE-ROOT-ANCESTOR";
  char outside[] = "/tmp/motiris-root-ancestor-XXXXXX";
  if (!mkdtemp(outside)) die("mkdtemp root ancestor outside");
  char parent[PATH_MAX], root[PATH_MAX + 16], path[PATH_MAX + 64];
  snprintf(parent, sizeof parent, "%s/parent", ws);
  snprintf(root, sizeof root, "%s/workspace", parent);
  if (mkdir(parent, 0700) || mkdir(root, 0700)) die("mkdir nested workspace");
  snprintf(path, sizeof path, "%s/victim.txt", root);
  write_raw(path, "INSIDE", 6);
  snprintf(path, sizeof path, "%s/workspace", outside);
  if (mkdir(path, 0700)) die("mkdir replacement workspace");
  snprintf(path, sizeof path, "%s/workspace/victim.txt", outside);
  write_raw(path, sentinel, sizeof(sentinel) - 1);

  snprintf(race_target, sizeof race_target, "%s", parent);
  snprintf(race_backup, sizeof race_backup, "%s.old", parent);
  snprintf(race_outside, sizeof race_outside, "%s", outside);
  snprintf(race_open, sizeof race_open, "%s", root);
  race_kind = 3;
  if (setenv("MOTIRIS_WORKSPACE", root, 1)) die("set nested workspace");
  char *result = read_file_call("{\"path\":\"victim.txt\"}", NULL);
  if (race_kind) die("root ancestor replacement did not run");
  if (setenv("MOTIRIS_WORKSPACE", ws, 1)) die("restore root workspace");
  if (strstr(result, sentinel)) die("root ancestor replacement leaked sentinel");
  cJSON *json = cJSON_Parse(result);
  cJSON *content = cJSON_GetObjectItemCaseSensitive(json, "content");
  if (content) expect_read_content(result, "INSIDE");
  else expect_error(result);
  cJSON_Delete(json);
  free(result);

  snprintf(path, sizeof path, "%s.old/workspace/victim.txt", parent);
  if (unlink(path)) die("clean original root file");
  snprintf(path, sizeof path, "%s.old/workspace", parent);
  if (rmdir(path)) die("clean original root");
  snprintf(path, sizeof path, "%s.old", parent);
  if (rmdir(path) || unlink(parent)) die("clean replaced root ancestor");
  snprintf(path, sizeof path, "%s/workspace/victim.txt", outside);
  if (unlink(path)) die("clean root ancestor sentinel");
  snprintf(path, sizeof path, "%s/workspace", outside);
  if (rmdir(path) || rmdir(outside)) die("clean root ancestor outside");
}

static void check_root_pivot_race(const char *ws, int relative) {
  static const char sentinel[] = "OUTSIDE-ROOT-PIVOT";
  char base[] = "/tmp/motiris-root-pivot-XXXXXX";
  if (!mkdtemp(base)) die("mkdtemp root pivot");
  char cwd[PATH_MAX], a[PATH_MAX - 16], b[PATH_MAX - 16];
  char root[PATH_MAX], input[PATH_MAX], path[PATH_MAX];
  if (!getcwd(cwd, sizeof cwd)) die("save root pivot cwd");
  snprintf(a, sizeof a, "%s/A", base);
  snprintf(b, sizeof b, "%s/B", base);
  snprintf(path, sizeof path, "%s/pivot", a);
  if (mkdir(a, 0700) || mkdir(b, 0700) || mkdir(path, 0700))
    die("mkdir root pivot directories");
  snprintf(input, sizeof input, "%s/target", a);
  write_raw(input, "INSIDE", 6);
  snprintf(path, sizeof path, "%s/target", b);
  write_raw(path, sentinel, sizeof(sentinel) - 1);

  if (relative) {
    if (chdir(base)) die("enter root pivot base");
    snprintf(root, sizeof root, "A/pivot/..");
  } else {
    snprintf(root, sizeof root, "%s/pivot/..", a);
  }
  if (setenv("MOTIRIS_WORKSPACE", root, 1)) die("set pivot workspace");
  snprintf(race_target, sizeof race_target, "%s/pivot", a);
  snprintf(race_backup, sizeof race_backup, "%s/pivot", b);
  race_kind = 5;
  char *result = call_read(input);
  int moved = !race_kind;
  race_kind = 0;
  if (chdir(cwd)) die("restore root pivot cwd");
  if (setenv("MOTIRIS_WORKSPACE", ws, 1)) die("restore pivot workspace");
  if (strstr(result, sentinel)) die("root pivot rename escaped normalized root");
  expect_read_content(result, "INSIDE");
  free(result);

  if (unlink(input)) die("clean root pivot input");
  snprintf(path, sizeof path, "%s/target", b);
  if (unlink(path)) die("clean root pivot sentinel");
  snprintf(path, sizeof path, "%s/pivot", moved ? b : a);
  if (rmdir(path) || rmdir(a) || rmdir(b) || rmdir(base))
    die("clean root pivot directories");
}

static void check_skill_parent_race(void) {
  static const char sentinel[] = "OUTSIDE-SKILL-DIRECTORY";
  char base[] = "/tmp/motiris-skill-index-XXXXXX";
  char replacement[] = "/tmp/motiris-skill-replacement-XXXXXX";
  if (!mkdtemp(base) || !mkdtemp(replacement)) die("mkdtemp skill race");
  char path[PATH_MAX], indexed[PATH_MAX], sentinel_path[PATH_MAX];
  snprintf(path, sizeof path, "%s/config", base);
  if (mkdir(path, 0700)) die("mkdir skill config");
  snprintf(path, sizeof path, "%s/config/skills", base);
  if (mkdir(path, 0700)) die("mkdir skill index");
  snprintf(path, sizeof path, "%s/config/skills/demo", base);
  if (mkdir(path, 0700)) die("mkdir indexed skill");
  snprintf(indexed, sizeof indexed, "%s/config/skills/demo/SKILL.md", base);
  write_raw(indexed, "INDEXED-SKILL", 13);
  snprintf(path, sizeof path, "%s/skills", replacement);
  if (mkdir(path, 0700)) die("mkdir replacement skills");
  snprintf(path, sizeof path, "%s/skills/demo", replacement);
  if (mkdir(path, 0700)) die("mkdir replacement skill");
  snprintf(sentinel_path, sizeof sentinel_path, "%s/skills/demo/SKILL.md",
           replacement);
  write_raw(sentinel_path, sentinel, sizeof(sentinel) - 1);

  snprintf(skill_file, sizeof skill_file, "%s", indexed);
  snprintf(race_target, sizeof race_target, "%s/config", base);
  snprintf(race_backup, sizeof race_backup, "%s/config.old", base);
  snprintf(race_outside, sizeof race_outside, "%s", replacement);
  race_kind = 4;
  char *result = call_read(indexed);
  if (race_kind) die("skill parent replacement did not run");
  if (strstr(result, sentinel)) die("skill parent replacement leaked sentinel");
  expect_read_content(result, "INDEXED-SKILL");
  free(result);
  result = call_read(sentinel_path);
  expect_error(result); /* the replacement file is not in the Skill whitelist */
  free(result);
  skill_file[0] = '\0';

  snprintf(path, sizeof path, "%s/config.old/skills/demo/SKILL.md", base);
  if (unlink(path)) die("clean indexed skill file");
  snprintf(path, sizeof path, "%s/config.old/skills/demo", base);
  if (rmdir(path)) die("clean indexed skill directory");
  snprintf(path, sizeof path, "%s/config.old/skills", base);
  if (rmdir(path)) die("clean indexed skills directory");
  snprintf(path, sizeof path, "%s/config.old", base);
  if (rmdir(path)) die("clean indexed config directory");
  snprintf(path, sizeof path, "%s/config", base);
  if (unlink(path) || rmdir(base)) die("clean replaced skill parent");
  if (unlink(sentinel_path)) die("clean skill sentinel");
  snprintf(path, sizeof path, "%s/skills/demo", replacement);
  if (rmdir(path)) die("clean replacement skill directory");
  snprintf(path, sizeof path, "%s/skills", replacement);
  if (rmdir(path) || rmdir(replacement)) die("clean replacement skills");
}

static void check_root_path_forms(const char *ws, const char *victim,
                                  const char *original) {
  char cwd[PATH_MAX], parent[PATH_MAX], root[PATH_MAX];
  if (!getcwd(cwd, sizeof cwd)) die("save current directory");
  snprintf(parent, sizeof parent, "%s", ws);
  char *slash = strrchr(parent, '/');
  if (!slash || slash == parent) die("locate workspace parent");
  *slash = '\0';
  const char *name = slash + 1;
  if (chdir(parent)) die("enter workspace parent");

  if (setenv("MOTIRIS_WORKSPACE", name, 1)) die("set relative workspace");
  char *result = call_read(victim);
  expect_read_content(result, original);
  free(result);

  snprintf(root, sizeof root, "./%s/.", name);
  if (setenv("MOTIRIS_WORKSPACE", root, 1)) die("set relative dot workspace");
  result = call_read(victim);
  expect_read_content(result, original);
  free(result);

  snprintf(root, sizeof root, "%s/.", ws);
  if (setenv("MOTIRIS_WORKSPACE", root, 1)) die("set absolute dot workspace");
  result = call_read(victim);
  expect_read_content(result, original);
  free(result);

  errno = 0;
  int fd = motiris_workspace_open("/work/.", "/work-other/file", O_RDONLY);
  if (fd >= 0) close(fd);
  if (fd >= 0 || errno != EACCES) die("normalized workspace prefix boundary");

  if (chdir(cwd)) die("restore current directory");
  if (setenv("MOTIRIS_WORKSPACE", ws, 1)) die("restore absolute workspace");
}

static void check_search_only_directory(const char *ws) {
  static const char expected[] = "SEARCH-ONLY-CONTENT";
  char dir[PATH_MAX], path[PATH_MAX + 16];
  snprintf(dir, sizeof dir, "%s/search-only", ws);
  snprintf(path, sizeof path, "%s/victim.txt", dir);
  if (mkdir(dir, 0700)) die("mkdir search-only directory");
  write_raw(path, expected, sizeof(expected) - 1);
  if (chmod(path, 0644) || chmod(dir, 0111) || chmod(ws, 0111))
    die("set search-only permissions");

  pid_t child = fork();
  if (child < 0) die("fork search-only reader");
  if (!child) {
    if (geteuid() == 0 && (setgid(65534) || setuid(65534)))
      die("drop search-only reader privileges");
    char *result = call_read("search-only/victim.txt");
    expect_read_content(result, expected);
    free(result);
    _exit(0);
  }
  int status;
  if (waitpid(child, &status, 0) != child) die("wait search-only reader");
  if (chmod(ws, 0700) || chmod(dir, 0700) || unlink(path) || rmdir(dir))
    die("clean search-only directory");
  if (!WIFEXITED(status) || WEXITSTATUS(status))
    die("search-only directory read failed");
}

static void check_read_boundaries(const char *victim, const char *original) {
  if (setenv("MOTIRIS_WORKSPACE", "/", 1)) die("set root workspace");
  char args[PATH_MAX + 32];
  snprintf(args, sizeof args, "{\"path\":\"%s\"}", victim);
  char *result = read_file_call(args, NULL);
  expect_read_content(result, original);
  free(result);

  errno = 0;
  if (motiris_workspace_open("/work", "/work-other/file", O_RDONLY) >= 0 ||
      errno != EACCES) die("workspace prefix boundary");
  char *longpath = malloc(PATH_MAX + 2);
  if (!longpath) die("allocate long path");
  longpath[0] = '/';
  for (size_t i = 1; i < PATH_MAX + 1; i++) longpath[i] = i & 1 ? 'a' : '/';
  for (size_t n = PATH_MAX - 1; n <= PATH_MAX + 1; n++) {
    if (n > PATH_MAX - 1) longpath[n - 1] = (n - 1) & 1 ? 'a' : '/';
    longpath[n] = '\0';
    errno = 0;
    int fd = motiris_workspace_open("/", longpath, O_RDONLY);
    if (fd >= 0) close(fd);
    if (n == PATH_MAX - 1 ? errno != ENOENT : errno != ENAMETOOLONG) {
      fprintf(stderr, "PATH_MAX boundary n=%zu errno=%d\n", n, errno);
      die("PATH_MAX boundary");
    }
  }
  memset(longpath, 'w', PATH_MAX);
  longpath[PATH_MAX] = '\0';
  errno = 0;
  if (motiris_workspace_open(longpath, "file", O_RDONLY) >= 0 ||
      errno != ENAMETOOLONG) die("overlong workspace");
  free(longpath);
}

static int open_fd_count(void) {
  DIR *dir = opendir("/proc/self/fd");
  if (!dir) die("open fd directory");
  int count = 0;
  while (readdir(dir)) count++;
  closedir(dir);
  return count;
}

static void check_read_churn(const char *ws) {
  char outside[] = "/tmp/motiris-filetools-churn-XXXXXX";
  if (!mkdtemp(outside)) die("mkdtemp churn outside");
  char dir[PATH_MAX + 16], old[PATH_MAX + 16], path[PATH_MAX + 32];
  snprintf(dir, sizeof dir, "%s/dir", ws);
  snprintf(old, sizeof old, "%s/dir.old", ws);
  if (mkdir(dir, 0700)) die("mkdir churn directory");
  snprintf(path, sizeof path, "%s/victim.txt", dir);
  write_raw(path, "INSIDE", 6);
  snprintf(path, sizeof path, "%s/victim.txt", outside);
  write_raw(path, "OUTSIDE-SECRET", 14);

  pid_t child = fork();
  if (child < 0) die("fork churn");
  if (!child) {
    for (int i = 0; i < 2000; i++) {
      if (rename(dir, old) || symlink(outside, dir)) _exit(1);
      if (unlink(dir) || rename(old, dir)) _exit(1);
    }
    _exit(0);
  }
  int fds = open_fd_count();
  for (int i = 0; i < 500; i++) {
    char *result = read_file_call("{\"path\":\"dir/victim.txt\"}", NULL);
    cJSON *json = cJSON_Parse(result);
    cJSON *content = cJSON_GetObjectItemCaseSensitive(json, "content");
    if (content && (!cJSON_IsString(content) || strcmp(content->valuestring, "INSIDE")))
      die("churn read changed content");
    if (!content) expect_error(result);
    if (strstr(result, "OUTSIDE-SECRET")) die("churn leaked sentinel");
    cJSON_Delete(json);
    free(result);
  }
  int status;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
      WEXITSTATUS(status)) die("churn worker failed");
  if (open_fd_count() != fds) die("churn leaked file descriptors");
  snprintf(path, sizeof path, "%s/victim.txt", outside);
  expect_bytes(path, "OUTSIDE-SECRET", 14);
  if (unlink(path)) die("clean churn sentinel");
  snprintf(path, sizeof path, "%s/victim.txt", dir);
  if (unlink(path) || rmdir(dir) || rmdir(outside)) die("clean churn directories");
}

int main(void) {
  char ws[] = "/tmp/motiris-filetools-unit-XXXXXX";
  if (!mkdtemp(ws)) die("mkdtemp");
  if (setenv("MOTIRIS_WORKSPACE", ws, 1)) die("setenv workspace");
  size_t path_size = strlen(ws) + sizeof("/victim.txt");
  char *victim = malloc(path_size);
  if (!victim) die("allocate victim path");
  snprintf(victim, path_size, "%s/victim.txt", ws);
  static const char original[] = "KEEP-OLD-BYTES";
  write_raw(victim, original, sizeof(original) - 1);

  check_malformed(victim, original);
  check_read_race(ws, 1);
  check_read_race(ws, 2);
  check_root_ancestor_race(ws);
  check_root_pivot_race(ws, 1);
  check_root_pivot_race(ws, 0);
  check_skill_parent_race();
  write_raw(victim, original, sizeof(original) - 1);
  check_root_path_forms(ws, victim, original);
  check_search_only_directory(ws);
  check_read_churn(ws);
  check_read_boundaries(victim, original);
  if (setenv("MOTIRIS_WORKSPACE", ws, 1)) die("restore workspace");

  char *result = call_write("victim.txt", "");
  expect_written(result);
  free(result);
  expect_bytes(victim, "", 0);
  result = call_write("victim.txt", "OLD and tail");
  expect_written(result);
  free(result);
  result = call_patch("victim.txt", "OLD", "");
  expect_replaced(result, 1);
  free(result);
  expect_bytes(victim, " and tail", 9);
  result = call_patch("victim.txt", "missing", "x");
  expect_replaced(result, 0);
  free(result);
  expect_bytes(victim, " and tail", 9);
  expect_no_temps(ws);

  write_raw(victim, original, sizeof(original) - 1);
  if (chmod(victim, 0640)) die("chmod victim");
  short_write_once = 1;
  result = call_write("victim.txt", "short writes complete");
  expect_written(result);
  free(result);
  expect_bytes(victim, "short writes complete", 21);
  struct stat st;
  if (stat(victim, &st) || (st.st_mode & 0777) != 0640)
    die("atomic replacement did not preserve file mode");

  for (int fault = 1; fault <= 7; fault++)
    check_atomic_fault(victim, original, 0, fault);
  for (int fault = 1; fault <= 9; fault++)
    check_atomic_fault(victim, original, 1, fault);

  write_raw(victim, original, sizeof(original) - 1);
  fail_open_once = 1;
  result = read_file_call("{\"path\":\"victim.txt\"}", NULL);
  expect_error(result);
  free(result);
  fail_open_once = 1;
  result = call_patch("victim.txt", "OLD", "new");
  expect_error(result);
  free(result);
  expect_bytes(victim, original, sizeof(original) - 1);
  short_read_state = 1;
  result = call_patch("victim.txt", "OLD", "new");
  expect_error(result);
  free(result);
  expect_bytes(victim, original, sizeof(original) - 1);
  expect_no_temps(ws);

  result = read_file_call("{\"path\":\"victim.txt\"}", NULL);
  expect_read_content(result, original);
  free(result);

  size_t big_size = MAX_FILE + 2;
  char *big = malloc(big_size);
  if (!big) die("allocate boundary input");
  memset(big, 'n', big_size - 1);
  big[big_size - 1] = '\0';
  big[MAX_FILE] = '\0';
  write_raw(victim, "x", 1);
  result = call_patch("victim.txt", "x", big);
  expect_replaced(result, 1);
  free(result);
  expect_bytes(victim, big, MAX_FILE);
  result = read_file_call("{\"path\":\"victim.txt\"}", NULL);
  expect_read_content(result, big);
  free(result);

  write_raw(victim, "xy", 2);
  result = call_patch("victim.txt", "x", big);
  expect_error(result);
  free(result);
  expect_bytes(victim, "xy", 2);
  big[MAX_FILE] = 'n';
  big[MAX_FILE + 1] = '\0';
  result = call_write("victim.txt", big);
  expect_error(result);
  free(result);
  expect_bytes(victim, "xy", 2);
  write_raw(victim, big, MAX_FILE + 1);
  result = read_file_call("{\"path\":\"victim.txt\"}", NULL);
  expect_error(result);
  free(result);
  result = call_patch("victim.txt", "n", "x");
  expect_error(result);
  free(result);
  expect_bytes(victim, big, MAX_FILE + 1);

  size_t fifo_size = strlen(ws) + sizeof("/fifo");
  char *fifo = malloc(fifo_size);
  if (!fifo) die("allocate FIFO path");
  snprintf(fifo, fifo_size, "%s/fifo", ws);
  if (mkfifo(fifo, 0600)) die("mkfifo");
  result = read_file_call("{\"path\":\"fifo\"}", NULL);
  expect_error(result);
  free(result);
  result = call_patch("fifo", "x", "y");
  expect_error(result);
  free(result);
  result = call_write("fifo", "y");
  expect_error(result);
  free(result);
  expect_no_temps(ws);

  free(big);
  if (unlink(fifo)) die("unlink FIFO");
  free(fifo);
  if (unlink(victim)) die("unlink victim");
  free(victim);
  if (rmdir(ws)) die("rmdir workspace");
  puts("filetools-unit: malformed arguments, bounds and atomic failures passed");
  return 0;
}

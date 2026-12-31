/* Same-process env ownership and precedence regressions (#74). */
#include "motiris.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Deterministic observer for the unset/set window in env-file reloads. */
static pthread_mutex_t observer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t observer_cond = PTHREAD_COND_INITIALIZER;
static int observer_armed, observer_ready, observer_done, observer_missing;
static char observer_value[64];

static void observer_publish(void) {
  pthread_mutex_lock(&observer_lock);
  if (observer_armed && !observer_ready) {
    const char *value = getenv("MOTIRIS_API_KEY");
    observer_missing = !value;
    snprintf(observer_value, sizeof observer_value, "%s", value ? value : "");
    observer_ready = 1;
    pthread_cond_broadcast(&observer_cond);
    while (!observer_done) pthread_cond_wait(&observer_cond, &observer_lock);
  }
  pthread_mutex_unlock(&observer_lock);
}

static const char *fail_unsetenv_key;
static int unsetenv_failure_count;

int __real_unsetenv(const char *key);
int __wrap_unsetenv(const char *key) {
  if (fail_unsetenv_key && !strcmp(key, fail_unsetenv_key)) {
    unsetenv_failure_count++;
    errno = ENOMEM;
    return -1;
  }
  int rc = __real_unsetenv(key);
  if (observer_armed && !strcmp(key, "MOTIRIS_API_KEY")) observer_publish();
  return rc;
}

static const char *fail_strdup_value;
static const char *fail_setenv_key;
static int fail_setenv_after;
static int fail_config_dir_strdup;
static int strdup_failure_count, config_dir_strdup_failure_count;
static int setenv_failure_count;

char *__real_strdup(const char *value);
char *__wrap_strdup(const char *value) {
  const char *home = getenv("MOTIRIS_HOME");
  if (fail_config_dir_strdup && home && !strcmp(value, home)) {
    config_dir_strdup_failure_count++;
    errno = ENOMEM;
    return NULL;
  }
  if (fail_strdup_value && !strcmp(value, fail_strdup_value)) {
    strdup_failure_count++;
    errno = ENOMEM;
    return NULL;
  }
  return __real_strdup(value);
}

int __real_setenv(const char *key, const char *value, int overwrite);
int __wrap_setenv(const char *key, const char *value, int overwrite) {
  if (fail_setenv_key && !strcmp(key, fail_setenv_key)) {
    if (fail_setenv_after > 0) {
      fail_setenv_after--;
      return __real_setenv(key, value, overwrite);
    }
    setenv_failure_count++;
    errno = ENOMEM;
    return -1;
  }
  return __real_setenv(key, value, overwrite);
}

static size_t fail_malloc_size;
static int fail_env_open, fail_fgets_after = -1;
static int malloc_failure_count, open_failure_count, read_failure_count;
static FILE *failed_fgets_stream;

static int is_env_file_path(const char *path) {
  const char *home = getenv("MOTIRIS_HOME");
  if (!home) return 0;
  size_t n = strlen(home);
  return !strncmp(path, home, n) && !strcmp(path + n, "/env");
}

void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
  if (fail_malloc_size && size == fail_malloc_size) {
    malloc_failure_count++;
    errno = ENOMEM;
    return NULL;
  }
  return __real_malloc(size);
}

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
  if (fail_env_open && is_env_file_path(path)) {
    open_failure_count++;
    errno = EACCES;
    return NULL;
  }
  return __real_fopen(path, mode);
}

static int inject_fgets_failure(FILE *stream) {
  if (fail_fgets_after < 0) return 0;
  if (!fail_fgets_after) {
    fail_fgets_after = -1;
    failed_fgets_stream = stream;
    read_failure_count++;
    errno = EIO;
    return 1;
  }
  fail_fgets_after--;
  return 0;
}

char *__real_fgets(char *line, int size, FILE *stream);
char *__wrap_fgets(char *line, int size, FILE *stream) {
  if (inject_fgets_failure(stream)) return NULL;
  return __real_fgets(line, size, stream);
}

char *__real___fgets_chk(char *line, size_t cap, int size, FILE *stream);
char *__wrap___fgets_chk(char *line, size_t cap, int size, FILE *stream) {
  if (inject_fgets_failure(stream)) return NULL;
  return __real___fgets_chk(line, cap, size, stream);
}

int __real_ferror(FILE *stream);
int __wrap_ferror(FILE *stream) {
  if (stream == failed_fgets_stream) return 1;
  return __real_ferror(stream);
}

static void *observe_key(void *unused) {
  (void)unused;
  pthread_mutex_lock(&observer_lock);
  while (!observer_ready) pthread_cond_wait(&observer_cond, &observer_lock);
  observer_done = 1;
  pthread_cond_broadcast(&observer_cond);
  pthread_mutex_unlock(&observer_lock);
  return NULL;
}

/* Minimal adapters for production core objects; tools/MCP are out of scope. */
int motiris_register_core_tools_count(void) { return 0; }
const MotirisTool *motiris_core_tools(void) { return NULL; }
const char *motiris_tool_schema(const char *name) {
  (void)name;
  return NULL;
}
int motiris_register_mcp_server(MotirisAgent *a, const char *name,
                                const char *cmd, const char *const *args) {
  (void)a; (void)name; (void)cmd; (void)args;
  return 0;
}

#define CHECK(cond, msg) do { \
  if (!(cond)) { \
    fprintf(stderr, "config-env-reload: %s\n", (msg)); \
    return 1; \
  } \
} while (0)

static int write_text(const char *dir, const char *name, const char *text) {
  char path[1024];
  int n = snprintf(path, sizeof path, "%s/%s", dir, name);
  if (n < 0 || (size_t)n >= sizeof path) return -1;
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  size_t len = strlen(text);
  int ok = fwrite(text, 1, len, f) == len && fclose(f) == 0;
  return ok ? 0 : -1;
}

static int make_case(char *dst, size_t cap, const char *root,
                     const char *name, const char *env, const char *config) {
  int n = snprintf(dst, cap, "%s/%s", root, name);
  if (n < 0 || (size_t)n >= cap || mkdir(dst, 0700)) return -1;
  if (write_text(dst, "env", env) || write_text(dst, "config.json", config))
    return -1;
  return 0;
}

static int check_config(const char *home, const char *model,
                        const char *base_url) {
  (void)home;
  MotirisAgent *a = motiris_new();
  if (!a) return -1;
  motiris_apply_config(a);
  int ok = !strcmp(motiris_model(a), model) &&
           !strcmp(motiris_base_url(a), base_url);
  motiris_free(a);
  return ok ? 0 : -1;
}

static int load_from(const char *home) {
  return setenv("MOTIRIS_HOME", home, 1) || (motiris_load_env(), 0);
}

static int rotation_case(const char *root) {
  char empty_home[1024], old_home[1024], new_home[1024];
  char old_env[8192] = "", new_env[8192] = "";
  for (int i = 0; i < 64; i++) {
    char line[128];
    int n = snprintf(line, sizeof line,
                     "MOTIRIS_ROTATE_OLD_%02d=old-value-%02d\n", i, i);
    CHECK(n > 0 && (size_t)n < sizeof line &&
          strlen(old_env) + (size_t)n < sizeof old_env,
          "format old rotation env");
    strcat(old_env, line);
    n = snprintf(line, sizeof line,
                 "MOTIRIS_ROTATE_NEW_%02d=new-value-%02d\n", i, i);
    CHECK(n > 0 && (size_t)n < sizeof line &&
          strlen(new_env) + (size_t)n < sizeof new_env,
          "format new rotation env");
    strcat(new_env, line);
  }
  CHECK(!make_case(empty_home, sizeof empty_home, root, "rotation-empty", "",
                   "{}"), "create empty rotation case");
  CHECK(!load_from(empty_home), "clear provenance before rotation");
  CHECK(!make_case(old_home, sizeof old_home, root, "rotation-old", old_env,
                   "{}"), "create old rotation case");
  CHECK(!make_case(new_home, sizeof new_home, root, "rotation-new", new_env,
                   "{}"), "create new rotation case");
  CHECK(!load_from(old_home), "load 64 old rotation keys");
  CHECK(!load_from(new_home), "rotate to 64 different keys");
  for (int i = 0; i < 64; i++) {
    char key[64], expected[64];
    snprintf(key, sizeof key, "MOTIRIS_ROTATE_NEW_%02d", i);
    snprintf(expected, sizeof expected, "new-value-%02d", i);
    const char *value = getenv(key);
    CHECK(value && !strcmp(value, expected),
          "new key lost during full-table rotation");
    snprintf(key, sizeof key, "MOTIRIS_ROTATE_OLD_%02d", i);
    CHECK(!getenv(key), "old key survived full-table rotation");
  }
  return 0;
}

static int failed_replacement_case(const char *root, int fail_strdup) {
  const char *kind = fail_strdup ? "strdup" : "setenv";
  char empty_home[1024], old_home[1024], new_home[1024];
  char empty_name[64], old_name[64], new_name[64];
  char key[64], old_value[64], new_value[64];
  char old_env[160], new_env[160];
  snprintf(key, sizeof key, "MOTIRIS_FAIL_%s", fail_strdup ? "STRDUP" : "SETENV");
  snprintf(old_value, sizeof old_value, "old-%s-value", kind);
  snprintf(new_value, sizeof new_value, "new-%s-value", kind);
  snprintf(old_env, sizeof old_env, "%s=%s\n", key, old_value);
  snprintf(new_env, sizeof new_env, "%s=%s\n", key, new_value);
  snprintf(empty_name, sizeof empty_name, "failure-%s-empty", kind);
  snprintf(old_name, sizeof old_name, "failure-%s-old", kind);
  snprintf(new_name, sizeof new_name, "failure-%s-new", kind);
  CHECK(!make_case(empty_home, sizeof empty_home, root, empty_name, "", "{}") &&
        !make_case(old_home, sizeof old_home, root, old_name, old_env, "{}") &&
        !make_case(new_home, sizeof new_home, root, new_name, new_env, "{}"),
        "create failure injection cases");
  CHECK(!load_from(empty_home), "clear provenance before failure injection");
  CHECK(!load_from(old_home), "load old value before failure injection");
  const char *value = getenv(key);
  CHECK(value && !strcmp(value, old_value), "old value not loaded");

  if (fail_strdup) {
    fail_strdup_value = new_value;
    strdup_failure_count = 0;
  } else {
    fail_setenv_key = key;
    setenv_failure_count = 0;
  }
  CHECK(!load_from(new_home), "reload with injected replacement failure");
  fail_strdup_value = NULL;
  fail_setenv_key = NULL;
  CHECK(fail_strdup ? strdup_failure_count == 1 : setenv_failure_count == 1,
        "replacement failure was not injected exactly once");
  value = getenv(key);
  CHECK(value && !strcmp(value, old_value),
        "failed replacement removed or changed the old environment value");
  CHECK(!load_from(new_home), "retry replacement after injected failure");
  value = getenv(key);
  CHECK(value && !strcmp(value, new_value),
        "failed replacement lost old file provenance");
  CHECK(!load_from(empty_home), "remove key after successful retry");
  CHECK(!getenv(key), "successful retry left stale provenance");
  return 0;
}

static int aborted_reload_case(const char *root, int kind) {
  const char *kind_name = kind == 0 ? "expand-malloc" : kind == 1 ? "open" : "read";
  const char *source = "expanded-value";
  char empty_home[1024], old_home[1024], new_home[1024];
  char empty_name[64], old_name[64], new_name[64];
  const char *old_env =
      "MOTIRIS_ABORT_FIRST=old-first\n"
      "MOTIRIS_ABORT_KEEP=old-keep\n"
      "MOTIRIS_ABORT_LAST=old-last\n";
  const char *new_env =
      "MOTIRIS_ABORT_FIRST=new-first\n"
      "MOTIRIS_ABORT_KEEP=${MOTIRIS_EXPANSION_SOURCE}\n"
      "MOTIRIS_ABORT_LAST=new-last\n";
  snprintf(empty_name, sizeof empty_name, "abort-%s-empty", kind_name);
  snprintf(old_name, sizeof old_name, "abort-%s-old", kind_name);
  snprintf(new_name, sizeof new_name, "abort-%s-new", kind_name);
  CHECK(!make_case(empty_home, sizeof empty_home, root, empty_name, "", "{}") &&
        !make_case(old_home, sizeof old_home, root, old_name, old_env, "{}") &&
        !make_case(new_home, sizeof new_home, root, new_name, new_env, "{}"),
        "create aborted reload cases");
  CHECK(!load_from(empty_home), "clear provenance before aborted reload");
  CHECK(!load_from(old_home), "load old values before aborted reload");
  CHECK(!setenv("MOTIRIS_EXPANSION_SOURCE", source, 1), "set expansion source");

  if (kind == 0) {
    fail_malloc_size = strlen(source) + 1;
    malloc_failure_count = 0;
  } else if (kind == 1) {
    fail_env_open = 1;
    open_failure_count = 0;
  } else {
    fail_fgets_after = 1; /* Apply the first line, then fail the second read. */
    read_failure_count = 0;
  }
  CHECK(!load_from(new_home), "reload with injected expansion or I/O failure");
  fail_malloc_size = 0;
  fail_env_open = 0;
  fail_fgets_after = -1;
  failed_fgets_stream = NULL;
  int failure_count = kind == 0 ? malloc_failure_count :
                      kind == 1 ? open_failure_count : read_failure_count;
  CHECK(failure_count == 1, "expansion or I/O failure not injected exactly once");
  const char *first = getenv("MOTIRIS_ABORT_FIRST");
  const char *keep = getenv("MOTIRIS_ABORT_KEEP");
  const char *last = getenv("MOTIRIS_ABORT_LAST");
  CHECK(first && !strcmp(first, "old-first"),
        "aborted reload committed a partial first-key update");
  CHECK(keep && !strcmp(keep, "old-keep"),
        "aborted reload removed the key whose expansion or read failed");
  CHECK(last && !strcmp(last, "old-last"),
        "aborted reload removed an unread old key");

  CHECK(!load_from(new_home), "retry after aborted reload");
  first = getenv("MOTIRIS_ABORT_FIRST");
  keep = getenv("MOTIRIS_ABORT_KEEP");
  last = getenv("MOTIRIS_ABORT_LAST");
  CHECK(first && !strcmp(first, "new-first") && keep && !strcmp(keep, source) &&
        last && !strcmp(last, "new-last"),
        "aborted reload corrupted old file provenance");
  CHECK(!load_from(empty_home), "clear keys after successful retry");
  CHECK(!getenv("MOTIRIS_ABORT_FIRST") && !getenv("MOTIRIS_ABORT_KEEP") &&
        !getenv("MOTIRIS_ABORT_LAST"), "successful retry left stale provenance");
  CHECK(!unsetenv("MOTIRIS_EXPANSION_SOURCE"), "clear expansion source");
  return 0;
}

static int commit_unsetenv_failure_case(const char *root) {
  const char *key = "MOTIRIS_COMMIT_UNSET";
  char empty_home[1024], old_home[1024], new_home[1024];
  CHECK(!make_case(empty_home, sizeof empty_home, root, "commit-unset-empty", "",
                   "{}") &&
        !make_case(old_home, sizeof old_home, root, "commit-unset-old",
                   "MOTIRIS_COMMIT_UNSET=old-commit\n", "{}") &&
        !make_case(new_home, sizeof new_home, root, "commit-unset-new",
                   "MOTIRIS_COMMIT_UNSET=new-commit\n", "{}"),
        "create commit unsetenv failure cases");
  CHECK(!load_from(empty_home), "clear provenance before commit failure");
  CHECK(!load_from(old_home), "load old value before commit failure");

  fail_unsetenv_key = key;
  unsetenv_failure_count = 0;
  CHECK(!load_from(empty_home), "commit deletion with injected unsetenv failure");
  fail_unsetenv_key = NULL;
  CHECK(unsetenv_failure_count == 1,
        "commit unsetenv failure was not injected exactly once");
  const char *value = getenv(key);
  CHECK(value && !strcmp(value, "old-commit"),
        "failed commit deletion removed the old environment value");

  CHECK(!load_from(new_home), "replace value after failed commit deletion");
  value = getenv(key);
  CHECK(value && !strcmp(value, "new-commit"),
        "failed commit deletion lost file provenance or created shell ownership");
  CHECK(!load_from(empty_home), "retry deletion after failed commit deletion");
  CHECK(!getenv(key), "successful commit retry left stale provenance");
  return 0;
}

static int early_allocation_failure_case(const char *root, int kind) {
  const char *kind_name = kind == 0 ? "config-dir-strdup" :
                          kind == 1 ? "config-dir-malloc" : "env-path-malloc";
  const char *key = "MOTIRIS_EARLY_ALLOC";
  char empty_home[1024], old_home[1024], new_home[1024];
  char empty_name[64], old_name[64], new_name[64];
  snprintf(empty_name, sizeof empty_name, "early-%s-empty", kind_name);
  snprintf(old_name, sizeof old_name, "early-%s-old", kind_name);
  snprintf(new_name, sizeof new_name, "early-%s-new", kind_name);
  CHECK(!make_case(empty_home, sizeof empty_home, root, empty_name, "", "{}") &&
        !make_case(old_home, sizeof old_home, root, old_name,
                   "MOTIRIS_EARLY_ALLOC=old-early\n", "{}") &&
        !make_case(new_home, sizeof new_home, root, new_name,
                   "MOTIRIS_EARLY_ALLOC=new-early\n", "{}"),
        "create early allocation failure cases");
  CHECK(!load_from(empty_home), "clear provenance before early allocation failure");
  CHECK(!load_from(old_home), "load old value before early allocation failure");

  malloc_failure_count = 0;
  config_dir_strdup_failure_count = 0;
  if (kind == 0) {
    fail_config_dir_strdup = 1;
    CHECK(!load_from(new_home), "reload with config_dir strdup failure");
  } else if (kind == 1) {
    CHECK(!setenv("HOME", root, 1) && !unsetenv("MOTIRIS_HOME"),
          "select HOME fallback for config_dir malloc failure");
    fail_malloc_size = strlen(root) + sizeof("/.motiris");
    motiris_load_env();
  } else {
    fail_malloc_size = strlen(new_home) + sizeof("/env");
    CHECK(!load_from(new_home), "reload with env path malloc failure");
  }
  fail_config_dir_strdup = 0;
  fail_malloc_size = 0;
  int failure_count = kind == 0 ? config_dir_strdup_failure_count :
                      malloc_failure_count;
  CHECK(failure_count == 1, "early allocation failure not injected exactly once");
  const char *value = getenv(key);
  CHECK(value && !strcmp(value, "old-early"),
        "early allocation failure changed the old environment value");

  CHECK(!load_from(new_home), "retry after early allocation failure");
  value = getenv(key);
  CHECK(value && !strcmp(value, "new-early"),
        "early allocation failure lost old file provenance");
  CHECK(!load_from(empty_home), "clear key after early allocation retry");
  CHECK(!getenv(key), "early allocation retry left stale provenance");
  return 0;
}

static int rollback_failure_case(const char *root, int existing_key) {
  const char *kind = existing_key ? "setenv" : "unsetenv";
  const char *source = "expanded-value";
  const char *old_env = existing_key ? "MOTIRIS_MODEL=old-model\n" :
                                       "MOTIRIS_ROLLBACK_OLD=old-value\n";
  const char *new_env =
      "MOTIRIS_MODEL=new-model\n"
      "MOTIRIS_ABORT_EXPANSION=${MOTIRIS_EXPANSION_SOURCE}\n";
  const char *config =
      "{\"model\":\"config-model\","
      "\"base_url\":\"https://config.invalid\"}";
  char empty_home[1024], old_home[1024], new_home[1024];
  char empty_name[64], old_name[64], new_name[64];
  snprintf(empty_name, sizeof empty_name, "rollback-%s-empty", kind);
  snprintf(old_name, sizeof old_name, "rollback-%s-old", kind);
  snprintf(new_name, sizeof new_name, "rollback-%s-new", kind);
  CHECK(!make_case(empty_home, sizeof empty_home, root, empty_name, "", "{}") &&
        !make_case(old_home, sizeof old_home, root, old_name, old_env, config) &&
        !make_case(new_home, sizeof new_home, root, new_name, new_env, config),
        "create rollback failure cases");
  CHECK(!unsetenv("MOTIRIS_MODEL") && !unsetenv("MOTIRIS_BASE_URL"),
        "clear earlier explicit shell config");
  CHECK(!load_from(empty_home), "clear provenance before rollback failure");
  CHECK(!load_from(old_home), "load state before rollback failure");
  const char *model = getenv("MOTIRIS_MODEL");
  CHECK(existing_key ? model && !strcmp(model, "old-model") : !model,
        "unexpected model before rollback failure");
  CHECK(!setenv("MOTIRIS_EXPANSION_SOURCE", source, 1),
        "set rollback expansion source");

  fail_malloc_size = strlen(source) + 1;
  malloc_failure_count = 0;
  if (existing_key) {
    fail_setenv_key = "MOTIRIS_MODEL";
    fail_setenv_after = 1; /* Initial update succeeds; restoration fails. */
    setenv_failure_count = 0;
  } else {
    fail_unsetenv_key = "MOTIRIS_MODEL";
    unsetenv_failure_count = 0;
  }
  CHECK(!load_from(new_home), "abort reload after initial model update");
  fail_malloc_size = 0;
  fail_setenv_key = NULL;
  fail_setenv_after = 0;
  fail_unsetenv_key = NULL;
  CHECK(malloc_failure_count == 1, "rollback expansion failure not injected once");
  CHECK(existing_key ? setenv_failure_count == 1 : unsetenv_failure_count == 1,
        "rollback restoration failure not injected exactly once");
  model = getenv("MOTIRIS_MODEL");
  CHECK(model && !strcmp(model, "new-model"),
        "failed restoration did not leave the staged actual value");
  CHECK(!check_config(new_home, "config-model", "https://config.invalid"),
        "unrolled-back value has false shell provenance");

  CHECK(!load_from(new_home), "successful reload after rollback failure");
  CHECK(!check_config(new_home, "config-model", "https://config.invalid"),
        "reconciled provenance changed after successful reload");
  CHECK(!load_from(empty_home), "clear key after reconciled rollback failure");
  CHECK(!getenv("MOTIRIS_MODEL"), "reconciled rollback left stale provenance");
  CHECK(!unsetenv("MOTIRIS_EXPANSION_SOURCE"), "clear rollback expansion source");
  return 0;
}

int main(int argc, char **argv) {
  char root[] = "/tmp/motiris-env-reload-XXXXXX";
  char a[1024], b[1024], c[1024];
  CHECK(mkdtemp(root), "mkdtemp failed");
  if (argc == 2 && !strcmp(argv[1], "strdup-failure"))
    return failed_replacement_case(root, 1);
  if (argc == 2 && !strcmp(argv[1], "setenv-failure"))
    return failed_replacement_case(root, 0);
  if (argc == 2 && !strcmp(argv[1], "expand-malloc-failure"))
    return aborted_reload_case(root, 0);
  if (argc == 2 && !strcmp(argv[1], "open-failure"))
    return aborted_reload_case(root, 1);
  if (argc == 2 && !strcmp(argv[1], "read-failure"))
    return aborted_reload_case(root, 2);
  if (argc == 2 && !strcmp(argv[1], "rollback-setenv-failure"))
    return rollback_failure_case(root, 1);
  if (argc == 2 && !strcmp(argv[1], "rollback-unsetenv-failure"))
    return rollback_failure_case(root, 0);
  if (argc == 2 && !strcmp(argv[1], "commit-unsetenv-failure"))
    return commit_unsetenv_failure_case(root);
  if (argc == 2 && !strcmp(argv[1], "path-strdup-failure"))
    return early_allocation_failure_case(root, 0);
  if (argc == 2 && !strcmp(argv[1], "path-env-malloc-failure"))
    return early_allocation_failure_case(root, 1);
  if (argc == 2 && !strcmp(argv[1], "path-home-malloc-failure"))
    return early_allocation_failure_case(root, 2);
  CHECK(argc == 1, "unknown test selector");
  CHECK(!make_case(a, sizeof a, root, "a",
                   "MOTIRIS_API_KEY=key-A\n"
                   "MOTIRIS_MODEL=file-A\n"
                   "MOTIRIS_BASE_URL=https://file-A.invalid\n",
                   "{\"model\":\"config-A\","
                   "\"base_url\":\"https://config-A.invalid\","
                   "\"api_key_env\":\"MOTIRIS_API_KEY\"}"),
        "create case A");
  CHECK(!make_case(b, sizeof b, root, "b",
                   "MOTIRIS_API_KEY=key-B\n"
                   "MOTIRIS_MODEL=file-B\n"
                   "MOTIRIS_BASE_URL=https://file-B.invalid\n",
                   "{\"model\":\"config-B\","
                   "\"base_url\":\"https://config-B.invalid\","
                   "\"api_key_env\":\"MOTIRIS_API_KEY\"}"),
        "create case B");
  CHECK(!make_case(c, sizeof c, root, "c", "MOTIRIS_DUMMY=value\n",
                   "{\"model\":\"config-C\","
                   "\"base_url\":\"https://config-C.invalid\","
                   "\"api_key_env\":\"MOTIRIS_API_KEY\"}"),
        "create case C");

  unsetenv("MOTIRIS_API_KEY");
  unsetenv("MOTIRIS_MODEL");
  unsetenv("MOTIRIS_BASE_URL");
  CHECK(!load_from(a), "load A");
  CHECK(getenv("MOTIRIS_API_KEY") &&
        !strcmp(getenv("MOTIRIS_API_KEY"), "key-A"), "A key not loaded");
  pthread_t observer;
  observer_armed = 1;
  CHECK(!pthread_create(&observer, NULL, observe_key, NULL),
        "create env observer");
  CHECK(!load_from(b), "load B after A");
  observer_publish();
  observer_armed = 0;
  CHECK(!pthread_join(observer, NULL), "join env observer");
  CHECK(!observer_missing, "reload exposed a transient missing API key");
  CHECK(!strcmp(observer_value, "key-A") || !strcmp(observer_value, "key-B"),
        "observer saw a value outside the old/new env files");
  CHECK(getenv("MOTIRIS_API_KEY") &&
        !strcmp(getenv("MOTIRIS_API_KEY"), "key-B"),
        "A key survived switch to B");
  CHECK(getenv("MOTIRIS_MODEL") &&
        !strcmp(getenv("MOTIRIS_MODEL"), "file-B"),
        "A model survived switch to B");
  CHECK(!check_config(b, "config-B", "https://config-B.invalid"),
        "B config precedence");

  CHECK(!load_from(c), "load keyless C after B");
  CHECK(!getenv("MOTIRIS_API_KEY"), "B key survived keyless C");
  CHECK(!getenv("MOTIRIS_MODEL"), "B model survived keyless C");
  CHECK(!getenv("MOTIRIS_BASE_URL"), "B base URL survived keyless C");
  CHECK(!check_config(c, "config-C", "https://config-C.invalid"),
        "C config precedence");

  CHECK(!load_from(b), "reload B");
  CHECK(!setenv("MOTIRIS_MODEL", "shell-model", 1) &&
        !setenv("MOTIRIS_BASE_URL", "https://shell.invalid", 1) &&
        !setenv("MOTIRIS_API_KEY", "shell-key", 1), "set explicit shell values");
  CHECK(!load_from(b), "file to shell reload");
  CHECK(!strcmp(getenv("MOTIRIS_MODEL"), "shell-model") &&
        !strcmp(getenv("MOTIRIS_BASE_URL"), "https://shell.invalid") &&
        !strcmp(getenv("MOTIRIS_API_KEY"), "shell-key"),
        "reload replaced explicit shell values");
  CHECK(!check_config(b, "shell-model", "https://shell.invalid"),
        "stale file provenance overrode explicit shell values");

  CHECK(!setenv("MOTIRIS_MODEL", "newer-shell-model", 1),
        "change shell model without reload");
  CHECK(!check_config(b, "newer-shell-model", "https://shell.invalid"),
        "shell change without reload did not take precedence");

  CHECK(!rotation_case(root), "64-to-64 distinct-key rotation");
  CHECK(!failed_replacement_case(root, 1), "strdup failure preserves old entry");
  CHECK(!failed_replacement_case(root, 0), "setenv failure preserves old entry");
  CHECK(!aborted_reload_case(root, 0), "expansion malloc failure aborts reload");
  CHECK(!aborted_reload_case(root, 1), "non-ENOENT open failure aborts reload");
  CHECK(!aborted_reload_case(root, 2), "read failure aborts reload");
  CHECK(!rollback_failure_case(root, 1), "setenv rollback failure reconciliation");
  CHECK(!rollback_failure_case(root, 0), "unsetenv rollback failure reconciliation");
  CHECK(!commit_unsetenv_failure_case(root),
        "commit unsetenv failure retains file provenance");
  CHECK(!early_allocation_failure_case(root, 0), "config_dir strdup failure");
  CHECK(!early_allocation_failure_case(root, 1), "env path malloc failure");
  CHECK(!early_allocation_failure_case(root, 2), "config_dir HOME malloc failure");

  puts("config-env-reload: rotation, failure retention and abort rollback passed");
  return 0;
}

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

int __real_unsetenv(const char *key);
int __wrap_unsetenv(const char *key) {
  int rc = __real_unsetenv(key);
  if (observer_armed && !strcmp(key, "MOTIRIS_API_KEY")) observer_publish();
  return rc;
}

static const char *fail_strdup_value;
static const char *fail_setenv_key;
static int strdup_failure_count;
static int setenv_failure_count;

char *__real_strdup(const char *value);
char *__wrap_strdup(const char *value) {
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
    setenv_failure_count++;
    errno = ENOMEM;
    return -1;
  }
  return __real_setenv(key, value, overwrite);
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

int main(int argc, char **argv) {
  char root[] = "/tmp/motiris-env-reload-XXXXXX";
  char a[1024], b[1024], c[1024];
  CHECK(mkdtemp(root), "mkdtemp failed");
  if (argc == 2 && !strcmp(argv[1], "strdup-failure"))
    return failed_replacement_case(root, 1);
  if (argc == 2 && !strcmp(argv[1], "setenv-failure"))
    return failed_replacement_case(root, 0);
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

  puts("config-env-reload: rotation and replacement-failure ownership passed");
  return 0;
}

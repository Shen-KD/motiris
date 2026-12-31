/* Same-process env ownership and precedence regressions (#74). */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

int main(void) {
  char root[] = "/tmp/motiris-env-reload-XXXXXX";
  char a[1024], b[1024], c[1024];
  CHECK(mkdtemp(root), "mkdtemp failed");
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
  CHECK(!load_from(b), "load B after A");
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

  puts("config-env-reload: A->B, keyless home and explicit shell ownership passed");
  return 0;
}

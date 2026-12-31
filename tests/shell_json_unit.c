/* Shell tool JSON ownership and temporary-tree leak regression (#164). */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char hook_magic[8] = "SHELLJS";
typedef struct {
  char magic[8];
} HookHeader;

static size_t hook_live;

static void *hook_malloc(size_t size) {
  HookHeader *header = malloc(sizeof *header + size);
  if (!header) return NULL;
  memcpy(header->magic, hook_magic, sizeof header->magic);
  hook_live++;
  return header + 1;
}

static void hook_free(void *ptr) {
  if (!ptr) return;
  HookHeader *header = (HookHeader *)ptr - 1;
  if (!hook_live || memcmp(header->magic, hook_magic, sizeof header->magic)) {
    fputs("shell-json-unit: invalid cJSON hook free\n", stderr);
    abort();
  }
  memset(header->magic, 0, sizeof header->magic);
  hook_live--;
  free(header);
}

char *motiris_shell_policy_check(const char *command) {
  (void)command;
  return NULL;
}

#include "../src/tools/tools.c"

static int check_error_call(const char *args) {
  char *result = shell_call(args, NULL);
  if (!result) {
    fputs("shell-json-unit: error result was NULL\n", stderr);
    return 1;
  }
  free(result); /* MotirisTool.call results remain libc-owned. */
  return 0;
}

int main(void) {
  cJSON_Hooks hooks = { hook_malloc, hook_free };
  cJSON_InitHooks(&hooks);
  int failed = check_error_call("{") || check_error_call("{}");
  cJSON_InitHooks(NULL);
  if (hook_live) {
    fprintf(stderr, "shell-json-unit: %zu temporary cJSON allocations leaked\n",
            hook_live);
    failed = 1;
  }
  if (!failed) puts("shell-json-unit: error results and temporary trees passed");
  return failed;
}

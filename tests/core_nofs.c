/* Portable core-loop probe: strict C11, no filesystem/POSIX/libcurl.
 * These three small platform adapters replace host tool/schema registries;
 * the production core objects under test are not special test versions. */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *motiris_transport_send(const char *backend, const char *url,
                             const char *auth, const char *body,
                             MotirisCancelCallback *cancel_cb, void *cancel_ud,
                             char **err, char **error_body);

int motiris_register_core_tools_count(void) { return 0; }
const MotirisTool *motiris_core_tools(void) { return NULL; }
const char *motiris_tool_schema(const char *name) {
  (void)name;
  return NULL;
}

static int cancel_flag;
static int tool_calls;
static int cancel_requested(void *ud) {
  (void)ud;
  return cancel_flag;
}
static char *shell_result(const char *args, void *ud) {
  (void)args; (void)ud;
  tool_calls++;
  const char result[] = "{\"ok\":true}";
  char *copy = malloc(sizeof result);
  if (copy) memcpy(copy, result, sizeof result);
  return copy;
}
static void cancel_after_tool(const char *name, const char *args,
                              const char *result, void *ud) {
  (void)name; (void)args; (void)result; (void)ud;
  cancel_flag = 1;
}

typedef struct {
  int calls;
  MotirisApprovalDecision decision;
} ApprovalProbe;

static MotirisApprovalDecision approval_decision(const char *name,
                                                  const char *args, void *ud) {
  ApprovalProbe *probe = ud;
  (void)name; (void)args;
  probe->calls++;
  return probe->decision;
}

static void clear_messages_keep_approval(MotirisAgent *a) {
  cJSON *messages = motiris_messages(a);
  cJSON_Delete(messages->child);
  messages->child = messages->prev = messages->next = NULL;
}

static int tool_message_contains(MotirisAgent *a, const char *needle) {
  for (cJSON *m = motiris_messages(a)->child; m; m = m->next) {
    const char *role = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(m, "role"));
    const char *content = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(m, "content"));
    if (role && content && !strcmp(role, "tool") && strstr(content, needle) &&
        strlen(content) < 160)
      return 1;
  }
  return 0;
}

#define APPROVAL_CHECK(condition, message) do { \
  if (!(condition)) { \
    fprintf(stderr, "core-nofs approval: %s\n", message); \
    motiris_free(a); motiris_free(b); motiris_free(c); motiris_free(d); \
    return 1; \
  } \
} while (0)

/* Reduce a completed echo turn [user, assistant(tool_calls), tool,
 * assistant(final)] to the call-free complete turn [user, assistant(final)],
 * so the echo transport keeps issuing tool rounds for later turns.  Only
 * the public live-history getter is touched, like
 * clear_messages_keep_approval. */
static int trim_tool_pair(MotirisAgent *a) {
  cJSON *arr = motiris_messages(a);
  cJSON *first = arr ? arr->child : NULL;
  if (!first) return -1;
  cJSON *last = first->prev;             /* vendored cJSON tail shortcut */
  cJSON *tool = last ? last->prev : NULL;
  cJSON *calls = tool ? tool->prev : NULL;
  if (!last || !tool || !calls || calls == first || last == calls) return -1;
  const char *lr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(last, "role"));
  const char *tr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(tool, "role"));
  const char *cr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(calls, "role"));
  if (!lr || strcmp(lr, "assistant") || !tr || strcmp(tr, "tool") ||
      !cr || strcmp(cr, "assistant"))
    return -1;   /* unexpected tail shape: refuse to guess */
  cJSON_Delete(cJSON_DetachItemViaPointer(arr, tool));
  cJSON_Delete(cJSON_DetachItemViaPointer(arr, calls));
  return 0;
}

static int runtime_control_tests(void) {
  MotirisAgent *a = motiris_new();
  if (!a) return 1;
  MotirisTool shell = { .name = "shell", .call = shell_result };
  motiris_set_transport(a, "echo");
  motiris_register_tool(a, &shell);
  motiris_set_stream(a, 1);
  motiris_set_max_steps(a, 0);
  motiris_add_user(a, "unlimited explicit choice");
  MotirisAgent *guarded = motiris_new();
  motiris_set_workspace_guard(guarded, 1);
  int ok = motiris_stream_enabled(a) && motiris_max_steps(a) == 0 &&
           !motiris_workspace_guard_enabled(a) &&
           motiris_workspace_guard_enabled(guarded) &&
           motiris_run(a) == MOTIRIS_RUN_OK;
  motiris_free(guarded);
  if (!ok)
    fprintf(stderr, "core-nofs: runtime getters or unlimited max_steps failed\n");
  motiris_free(a);
  return ok ? 0 : 1;
}

static int approval_core_tests(void) {
  MotirisAgent *a = NULL, *b = NULL, *c = NULL, *d = NULL;
  ApprovalProbe pa = {0, MOTIRIS_APPROVAL_ALLOW_ONCE};
  ApprovalProbe pb = {0, MOTIRIS_APPROVAL_ALLOW_ONCE};
  ApprovalProbe denied = {0, MOTIRIS_APPROVAL_DENY};
  MotirisTool before = { .name = "before", .call = shell_result };
  MotirisTool shell = { .name = "shell", .call = shell_result };
  MotirisTool after = { .name = "after", .call = shell_result };
  int initial_calls;

  a = motiris_new();
  APPROVAL_CHECK(a != NULL, "allocation failed");
  motiris_set_transport(a, "echo");
  motiris_register_tool(a, &before);
  motiris_register_tool(a, &shell);
  motiris_register_tool(a, &after);
  APPROVAL_CHECK(!motiris_approval_required(a), "approval must default off");
  initial_calls = tool_calls;
  motiris_add_user(a, "default unrestricted");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_OK &&
                 tool_calls == initial_calls + 1 && pa.calls == 0,
                 "default-off tool did not execute without a callback");
  clear_messages_keep_approval(a);

  motiris_set_approval_required(a, 1);
  APPROVAL_CHECK(motiris_approval_required(a), "approval mode did not change");
  motiris_set_approval_callback(a, approval_decision, &pa);
  motiris_add_user(a, "allow once first");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_OK && pa.calls == 1 &&
                 tool_calls == initial_calls + 2,
                 "allow-once did not execute exactly once");
  clear_messages_keep_approval(a);
  motiris_add_user(a, "allow once second");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_OK && pa.calls == 2 &&
                 tool_calls == initial_calls + 3,
                 "allow-once incorrectly survived the call");
  clear_messages_keep_approval(a);

  pa.decision = MOTIRIS_APPROVAL_ALLOW_SESSION;
  motiris_add_user(a, "session grant");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_OK && pa.calls == 3 &&
                 tool_calls == initial_calls + 4,
                 "session decision did not execute");
  clear_messages_keep_approval(a);
  motiris_add_user(a, "session reuse");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_OK && pa.calls == 3 &&
                 tool_calls == initial_calls + 5,
                 "session grant prompted again");
  clear_messages_keep_approval(a);

  /* shell moves from slot 1 to slot 0; its grant must move with it. */
  motiris_unregister_tool(a, "before");
  motiris_set_approval_callback(a, NULL, NULL);
  motiris_add_user(a, "shifted session grant");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_OK &&
                 tool_calls == initial_calls + 6,
                 "unregister corrupted the shifted session grant");
  clear_messages_keep_approval(a);

  b = motiris_new();
  APPROVAL_CHECK(b != NULL, "second Agent allocation failed");
  motiris_set_transport(b, "echo");
  motiris_register_tool(b, &shell);
  motiris_set_approval_required(b, 1);
  motiris_set_approval_callback(b, approval_decision, &pb);
  motiris_add_user(b, "independent approval");
  APPROVAL_CHECK(motiris_run(b) == MOTIRIS_RUN_OK && pb.calls == 1 &&
                 tool_calls == initial_calls + 7,
                 "one Agent inherited another Agent's session grant");

  c = motiris_new();
  APPROVAL_CHECK(c != NULL, "callback-less Agent allocation failed");
  motiris_set_transport(c, "echo");
  motiris_register_tool(c, &shell);
  motiris_set_approval_required(c, 1);
  motiris_add_user(c, "no approval channel");
  APPROVAL_CHECK(motiris_run(c) == MOTIRIS_RUN_ERROR &&
                 tool_calls == initial_calls + 7 &&
                 strstr(motiris_last_error(c), "approval") &&
                 strlen(motiris_last_error(c)) < 160 &&
                 tool_message_contains(c, "approval"),
                 "missing callback did not fail closed with a bounded error");

  d = motiris_new();
  APPROVAL_CHECK(d != NULL, "denial Agent allocation failed");
  motiris_set_transport(d, "echo");
  motiris_register_tool(d, &shell);
  motiris_set_approval_required(d, 1);
  motiris_set_approval_callback(d, approval_decision, &denied);
  motiris_add_user(d, "deny this call");
  APPROVAL_CHECK(motiris_run(d) == MOTIRIS_RUN_OK && denied.calls == 1 &&
                 tool_calls == initial_calls + 7 &&
                 tool_message_contains(d, "denied"),
                 "denial executed the tool or hid the result from the model");

  motiris_clear_approval_grants(a);
  motiris_add_user(a, "cleared session grant");
  APPROVAL_CHECK(motiris_run(a) == MOTIRIS_RUN_ERROR &&
                 tool_calls == initial_calls + 7,
                 "clearing grants did not restore fail-closed behavior");

  motiris_free(a);
  motiris_free(b);
  motiris_free(c);
  motiris_free(d);
  return 0;
}
#undef APPROVAL_CHECK

/* Getter->setter self-assignment and interior aliasing (#81): every copy
 * must be staged before the old value is released, so passing a getter's
 * own result - or a pointer into it - back to its setter must stay safe
 * and leave the exact expected value behind. Strict C11, no POSIX. */
static int setter_alias_tests(void) {
  MotirisAgent *a = motiris_new();
  if (!a) return 1;
  int bad = 0;

  motiris_set_model(a, "alias-model-02");
  motiris_set_model(a, motiris_model(a));
  if (strcmp(motiris_model(a), "alias-model-02")) bad = 1;
  motiris_set_model(a, motiris_model(a) + 6); /* interior alias "model-02" */
  if (strcmp(motiris_model(a), "model-02")) bad = 1;
  motiris_set_model(a, NULL);
  if (motiris_model(a) != NULL) bad = 1;
  motiris_set_model(a, "");
  if (strcmp(motiris_model(a), "")) bad = 1;

  motiris_set_base_url(a, "http://alias.test/v1");
  motiris_set_base_url(a, motiris_base_url(a));
  if (strcmp(motiris_base_url(a), "http://alias.test/v1")) bad = 1;
  motiris_set_base_url(a, motiris_base_url(a) + 7); /* "alias.test/v1" */
  if (strcmp(motiris_base_url(a), "alias.test/v1")) bad = 1;

  motiris_set_plugin_dir(a, "pdir/alias");
  motiris_set_plugin_dir(a, motiris_plugin_dir(a));
  if (strcmp(motiris_plugin_dir(a), "pdir/alias")) bad = 1;
  motiris_set_plugin_dir(a, motiris_plugin_dir(a) + 5); /* "alias" */
  if (strcmp(motiris_plugin_dir(a), "alias")) bad = 1;
  motiris_set_plugin_dir(a, NULL);
  if (motiris_plugin_dir(a) != NULL) bad = 1;

  /* no public getter in non-vision builds: exercise replace/clear anyway */
  motiris_set_api_key(a, "alias-key");
  motiris_set_api_key(a, "alias-key");
  motiris_set_api_key(a, NULL);
  motiris_set_system(a, "alias system");
  motiris_set_system(a, NULL);
  motiris_append_system(a, "appended guidance");

  motiris_set_transport(a, "echo");
  motiris_set_transport(a, motiris_transport_name(a));
  if (strcmp(motiris_transport_name(a), "echo")) bad = 1;
  motiris_set_transport(a, motiris_transport_name(a) + 1); /* "cho" */
  if (strcmp(motiris_transport_name(a), "cho")) bad = 1;

  if (motiris_set_think_mode(a, motiris_think_mode(a)) != 0 ||
      strcmp(motiris_think_mode(a), "provider")) bad = 1;
  if (motiris_set_think_mode(a, motiris_think_mode(a) + 1) != -1 ||
      strcmp(motiris_think_mode(a), "provider")) bad = 1;

  if (motiris_set_reasoning_effort(a, "medium") != 0) bad = 1;
  if (motiris_set_reasoning_effort(a, motiris_reasoning_effort(a)) != 0 ||
      strcmp(motiris_reasoning_effort(a), "medium")) bad = 1;
  if (motiris_set_reasoning_effort(a, motiris_reasoning_effort(a) + 2) != -1 ||
      strcmp(motiris_reasoning_effort(a), "medium")) bad = 1;

  /* diagnostics replace exactly and survive repeated triggers */
  if (motiris_set_max_tokens(a, -1) != -1 ||
      strcmp(motiris_last_error(a), "max tokens must be nonnegative")) bad = 1;

  MotirisProvider p = {.name = "np", .model = "nm",
                       .base_url = "http://n.test"};
  motiris_add_provider(a, &p);
  motiris_add_provider(a, &p);
  if (motiris_provider_count(a) != 2) bad = 1;

  motiris_free(a);
  if (bad)
    fprintf(stderr, "core-nofs: setter self-assignment/alias contract broken\n");
  return bad;
}

#define JSON_HOOK_MAGIC ((size_t)0x4d4f54494a534f4e)

typedef struct {
  size_t magic;
  size_t size;
} JsonHookHeader;

static size_t json_hook_live;
static int json_hook_oom;
static size_t json_hook_oom_size;
static void *json_hook_last_allocation;
static size_t json_hook_last_allocation_frees;

#ifdef MOTIRIS_TEST_MALLOC_WRAP
void *__real_malloc(size_t size);
static int json_libc_oom;
void *__wrap_malloc(size_t size) {
  if (json_libc_oom) return NULL;
  return __real_malloc(size);
}
#define json_hook_libc_malloc __real_malloc
#else
#define json_hook_libc_malloc malloc
#endif

static void *json_hook_malloc(size_t size) {
  if (json_hook_oom || size == json_hook_oom_size ||
      size > (size_t)-1 - sizeof(JsonHookHeader)) return NULL;
  JsonHookHeader *header = json_hook_libc_malloc(sizeof *header + size);
  if (!header) return NULL;
  header->magic = JSON_HOOK_MAGIC;
  header->size = size;
  json_hook_live++;
  json_hook_last_allocation = header + 1;
  return header + 1;
}

static void json_hook_free(void *ptr) {
  if (!ptr) return;
  JsonHookHeader *header = (JsonHookHeader *)ptr - 1;
  if (!json_hook_live || header->magic != JSON_HOOK_MAGIC) {
    fputs("core-nofs: invalid cJSON hook free\n", stderr);
    abort();
  }
  header->magic = 0;
  json_hook_live--;
  if (ptr == json_hook_last_allocation) json_hook_last_allocation_frees++;
  free(header);
}

static int json_print_malloc_test(void) {
  cJSON *item = NULL;
  char *printed = NULL;
  size_t live_before;
  int ok = 0;

  if (motiris_json_print_malloc(NULL)) {
    fputs("core-nofs hooks: NULL JSON input did not return NULL\n", stderr);
    return 1;
  }
  item = cJSON_CreateString("allocator");
  if (!item) goto out;
  printed = motiris_json_print_malloc(item);
  if (!printed || strcmp(printed, "\"allocator\"")) {
    fputs("core-nofs hooks: helper success/copy failed\n", stderr);
    goto out;
  }
  free(printed);
  printed = NULL;

  live_before = json_hook_live;
  json_hook_oom = 1;
  printed = motiris_json_print_malloc(item);
  json_hook_oom = 0;
  if (printed || json_hook_live != live_before) {
    fputs("core-nofs hooks: print OOM returned memory or leaked\n", stderr);
    goto out;
  }

#ifdef MOTIRIS_TEST_MALLOC_WRAP
  live_before = json_hook_live;
  json_hook_last_allocation = NULL;
  json_hook_last_allocation_frees = 0;
  json_libc_oom = 1;
  printed = motiris_json_print_malloc(item);
  json_libc_oom = 0;
  if (printed || json_hook_live != live_before ||
      !json_hook_last_allocation || json_hook_last_allocation_frees != 1) {
    fputs("core-nofs hooks: copy OOM did not free raw exactly once\n", stderr);
    goto out;
  }
#endif
  ok = 1;

out:
  json_hook_oom = 0;
#ifdef MOTIRIS_TEST_MALLOC_WRAP
  json_libc_oom = 0;
#endif
  free(printed);
  cJSON_Delete(item);
  return ok ? 0 : 1;
}

static int json_echo_print_oom_test(void) {
  char *response = NULL;
  char *error = NULL;
  /* cJSON's unformatted print buffer starts at 256 bytes; request nodes and
   * strings use different sizes, so this fails serialization after parsing. */
  json_hook_oom_size = 256;
  response = motiris_transport_send("echo", NULL, NULL,
                                    "{\"messages\":[]}", NULL, NULL,
                                    &error, NULL);
  json_hook_oom_size = 0;
  if (response || !error ||
      strcmp(error, "echo response serialization failed")) {
    fprintf(stderr, "core-nofs hooks: echo print OOM was not handled: %s\n",
            error ? error : "missing error");
    free(response);
    free(error);
    return 1;
  }
  free(error);
  return 0;
}

/* cJSON print buffers belong to its process-global hooks, while public core
 * results remain libc malloc buffers. No registered shell intentionally sends
 * the echo tool call through string_result as an unknown-tool error. */
static int json_nonlibc_hooks_test(void) {
  cJSON_Hooks hooks = { json_hook_malloc, json_hook_free };
  MotirisAgent *a = NULL, *b = NULL;
  char *snapshot = NULL, *raw = NULL;
  size_t snapshot_len = 0, loaded = 0;
  const char *error = NULL;
  int ok = 0;

  json_hook_live = 0;
  cJSON_InitHooks(&hooks);
  if (json_print_malloc_test() || json_echo_print_oom_test()) goto out;
  a = motiris_new();
  b = motiris_new();
  if (!a || !b) goto out;
  motiris_set_transport(a, "echo");
  motiris_add_user(a, "non-libc cJSON hooks");
  if (motiris_run(a) != MOTIRIS_RUN_OK ||
      !tool_message_contains(a, "unknown tool")) {
    fprintf(stderr, "core-nofs hooks: echo/string_result failed: %s\n",
            motiris_last_error(a));
    goto out;
  }
  raw = cJSON_PrintUnformatted(motiris_messages(a));
  if (!raw) goto out;
  cJSON_free(raw);
  raw = NULL;
  if (motiris_session_export(a, "hooked-session", &snapshot, &snapshot_len,
                             &error) ||
      !snapshot || snapshot_len == 0 ||
      motiris_session_import(b, snapshot, snapshot_len, "hooked-session",
                             &loaded, &error) || loaded != 4) {
    fprintf(stderr, "core-nofs hooks: snapshot round trip failed: %s\n",
            error ? error : "invalid result");
    goto out;
  }
  ok = 1;

out:
  free(snapshot);       /* public session export remains libc-owned */
  cJSON_free(raw);      /* local cJSON print remains hook-owned */
  motiris_free(b);
  motiris_free(a);
  if (json_hook_live) {
    fprintf(stderr, "core-nofs hooks: %zu cJSON allocations leaked\n",
            json_hook_live);
    ok = 0;
  }
  cJSON_InitHooks(NULL);
  return ok ? 0 : 1;
}

int main(void) {
  MotirisAgent *a = motiris_new();
  if (!a) return 1;
  motiris_set_transport(a, "echo");
  /* Keep a pre-registered tool to prove disabled execution is fail-closed;
   * registration after disabling must also be rejected per Agent. */
  MotirisTool existing = { .name = "shell", .call = shell_result };
  motiris_register_tool(a, &existing);
  if (motiris_tool_count(a) != 1) return 1;
  motiris_set_tools_enabled(a, 0);
  MotirisTool rejected = { .name = "rejected", .call = shell_result };
  motiris_register_tool(a, &rejected);
  if (motiris_tool_count(a) != 1) return 1;
  motiris_add_user(a, "offline nofs probe");
  if (motiris_run(a)) {
    fprintf(stderr, "core-nofs: %s\n", motiris_last_error(a));
    motiris_free(a);
    return 1;
  }

  int found_bounded_error = 0;
  cJSON *msgs = motiris_messages(a);
  for (cJSON *m = msgs ? msgs->child : NULL; m; m = m->next) {
    const char *role = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(m, "role"));
    const char *content = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(m, "content"));
    if (role && content && !strcmp(role, "tool") &&
        strstr(content, "unknown tool") && strlen(content) < 128)
      found_bounded_error = 1;
  }
  if (!found_bounded_error || tool_calls != 0) {
    fprintf(stderr, "core-nofs: disabled tool execution was not fail-closed\n");
    motiris_free(a);
    return 1;
  }
  if (motiris_set_history_limits(a, 4, 1024 * 1024) ||
      motiris_set_replay_limits(a, 4, 1024 * 1024)) {
    fprintf(stderr, "core-nofs: cannot set bounded history/replay\n");
    motiris_free(a);
    return 1;
  }
  motiris_add_user(a, "second retained turn");
  if (motiris_run(a)) {
    fprintf(stderr, "core-nofs retention: %s\n", motiris_last_error(a));
    motiris_free(a);
    return 1;
  }
  msgs = motiris_messages(a);
  cJSON *first = msgs ? msgs->child : NULL;
  const char *role = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(first, "role"));
  const char *content = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(first, "content"));
  if (cJSON_GetArraySize(msgs) != 4 || !role || strcmp(role, "user") ||
      !content || strcmp(content, "second retained turn")) {
    fprintf(stderr, "core-nofs: complete-turn retention failed\n");
    motiris_free(a);
    return 1;
  }

  /* Caller-owned memory is a complete optional backend: no host file symbols
   * or process-global snapshot store are needed by the portable core. */
  const char *error = NULL;
  char *snapshot = NULL, *roundtrip = NULL, *tampered = NULL;
  size_t snapshot_len = 0, roundtrip_len = 0, loaded = 0;
  if (motiris_session_export(a, "nofs-memory", &snapshot, &snapshot_len,
                             &error) ||
      !snapshot || snapshot_len == 0 || snapshot_len > 1024 * 1024 ||
      snapshot[snapshot_len] != '\0') {
    fprintf(stderr, "core-nofs: memory export failed: %s\n",
            error ? error : "invalid buffer");
    goto fail;
  }

  MotirisAgent *b = motiris_new();
  MotirisAgent *c = motiris_new();
  if (!b || !c) goto fail;
  if (motiris_session_import(b, snapshot, snapshot_len, "nofs-memory",
                             &loaded, &error) ||
      loaded != 4 || cJSON_GetArraySize(motiris_messages(b)) != 4) {
    fprintf(stderr, "core-nofs: memory import failed: %s\n",
            error ? error : "message count mismatch");
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }
  if (motiris_session_export(b, "nofs-memory", &roundtrip, &roundtrip_len,
                             &error) ||
      roundtrip_len != snapshot_len ||
      memcmp(roundtrip, snapshot, snapshot_len + 1)) {
    fprintf(stderr, "core-nofs: memory round-trip changed the snapshot\n");
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }

  if (!motiris_session_import(c, snapshot, snapshot_len, "another-session",
                              &loaded, &error) ||
      !error || !strstr(error, "ownership") || motiris_messages(c)->child) {
    fprintf(stderr, "core-nofs: snapshot ownership was not fail-closed\n");
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }
  tampered = malloc(snapshot_len + 1);
  if (!tampered) {
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }
  memcpy(tampered, snapshot, snapshot_len + 1);
  char *digest = strstr(tampered, "\"digest\":\"");
  if (!digest) {
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }
  digest += strlen("\"digest\":\"");
  digest[0] = digest[0] == '0' ? '1' : '0';
  if (!motiris_session_import(c, tampered, snapshot_len, "nofs-memory",
                              &loaded, &error) ||
      !error || !strstr(error, "integrity") || motiris_messages(c)->child) {
    fprintf(stderr, "core-nofs: snapshot integrity was not fail-closed\n");
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }
  memcpy(tampered, snapshot, snapshot_len + 1);
  tampered[1] = '\0';
  if (!motiris_session_import(c, tampered, snapshot_len, "nofs-memory",
                              &loaded, &error) ||
      !error || !strstr(error, "embedded NUL") || motiris_messages(c)->child) {
    fprintf(stderr, "core-nofs: embedded NUL was not fail-closed\n");
    motiris_free(b);
    motiris_free(c);
    goto fail;
  }
  motiris_free(b);
  motiris_free(c);
  free(tampered);
  free(roundtrip);
  free(snapshot);

  /* Transactional snapshot import: retention that cannot keep the newest
   * complete turn must reject the whole restore, and every failure must
   * leave the verified-empty target context untouched instead of dropping
   * or half-loading it.  Item and byte caps are both covered; the block owns
   * every agent and buffer it creates and leaves the mainline `a` intact. */
  {
    MotirisAgent *tight = NULL, *two = NULL, *partial = NULL, *bytes_fit = NULL,
                 *bytes_tight = NULL, *degenerate = NULL, *degen_tight = NULL;
    char *only = NULL, *both = NULL, *degen = NULL;
    size_t only_len = 0, both_len = 0, degen_len = 0, loaded = 0, newest_bytes = 0;
    const char *err = NULL;

    if (motiris_session_export(a, "only-turn", &only, &only_len, &err) || !only) {
      fprintf(stderr, "core-nofs: re-export failed: %s\n", err ? err : "?");
      goto import_fail;
    }
    tight = motiris_new();
    if (!tight) goto import_fail;
    if (motiris_set_history_limits(tight, 3, 1024 * 1024) ||
        motiris_session_import(tight, only, only_len, "only-turn",
                               &loaded, &err) == 0 ||
        !err || !strstr(err, "budget exceeded") ||
        cJSON_GetArraySize(motiris_messages(tight)) != 0) {
      fprintf(stderr, "core-nofs: over-cap newest turn was not fail-closed: %s\n",
              err ? err : "no diagnostic");
      goto import_fail;
    }
    if (motiris_set_history_limits(tight, 4, 1024 * 1024) ||
        motiris_session_import(tight, only, only_len, "only-turn",
                               &loaded, &err) ||
        loaded != 4 || cJSON_GetArraySize(motiris_messages(tight)) != 4) {
      fprintf(stderr, "core-nofs: fitting snapshot rejected after fail-closed: %s\n",
              err ? err : "?");
      goto import_fail;
    }
    motiris_free(tight);
    tight = NULL;

    two = motiris_new();
    if (!two) goto import_fail;
    motiris_set_transport(two, "echo");
    motiris_add_user(two, "older turn");
    if (motiris_run(two)) {
      fprintf(stderr, "core-nofs: two-turn run: %s\n", motiris_last_error(two));
      goto import_fail;
    }
    motiris_add_user(two, "newest turn");
    if (motiris_run(two) ||
        motiris_session_export(two, "two-turns", &both, &both_len, &err) || !both) {
      fprintf(stderr, "core-nofs: two-turn export failed: %s\n",
              err ? err : "run/export failed");
      goto import_fail;
    }

    /* Newest-turn bytes use the same compact accounting as live retention:
     * every message from the last user role to the end of the history. */
    cJSON *ms = motiris_messages(two);
    cJSON *turn_start = NULL;
    for (cJSON *m = ms ? ms->child : NULL; m; m = m->next) {
      const char *role = cJSON_GetStringValue(
          cJSON_GetObjectItemCaseSensitive(m, "role"));
      if (role && !strcmp(role, "user")) turn_start = m;
    }
    if (!turn_start) {
      fprintf(stderr, "core-nofs: cannot locate the newest turn\n");
      goto import_fail;
    }
    for (cJSON *m = turn_start; m; m = m->next) {
      char *printed = cJSON_PrintUnformatted(m);
      if (!printed) goto import_fail;
      newest_bytes += strlen(printed);
      cJSON_free(printed);
    }

    partial = motiris_new();
    bytes_fit = motiris_new();
    bytes_tight = motiris_new();
    if (!partial || !bytes_fit || !bytes_tight) goto import_fail;
    if (motiris_set_history_limits(partial, 3, 1024 * 1024) ||
        motiris_session_import(partial, both, both_len, "two-turns",
                               &loaded, &err) ||
        loaded != 2 || cJSON_GetArraySize(motiris_messages(partial)) != 2) {
      fprintf(stderr, "core-nofs: older-turn eviction failed: %s\n",
              err ? err : "?");
      goto import_fail;
    }
    cJSON *kept = motiris_messages(partial)->child;
    const char *kept_content = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(kept, "content"));
    if (!kept_content || strcmp(kept_content, "newest turn")) {
      fprintf(stderr, "core-nofs: eviction kept the wrong turn\n");
      goto import_fail;
    }
    if (motiris_set_history_limits(bytes_fit, 256, newest_bytes) ||
        motiris_session_import(bytes_fit, both, both_len, "two-turns",
                               &loaded, &err) || loaded != 2) {
      fprintf(stderr, "core-nofs: byte-cap eviction failed: %s\n",
              err ? err : "?");
      goto import_fail;
    }
    if (motiris_set_history_limits(bytes_tight, 256, newest_bytes ? newest_bytes - 1 : 0) ||
        motiris_session_import(bytes_tight, both, both_len, "two-turns",
                               &loaded, &err) == 0 ||
        !err || !strstr(err, "budget exceeded") ||
        cJSON_GetArraySize(motiris_messages(bytes_tight)) != 0) {
      fprintf(stderr, "core-nofs: byte-cap newest turn not fail-closed: %s\n",
              err ? err : "no diagnostic");
      goto import_fail;
    }

    /* Degenerate consecutive-user exports import while they fit, but the
     * unanswerable extra-user prefix is never evicted to make them fit. */
    degenerate = motiris_new();
    degen_tight = motiris_new();
    if (!degenerate || !degen_tight) goto import_fail;
    motiris_set_transport(degenerate, "echo");
    motiris_add_user(degenerate, "first");
    motiris_add_user(degenerate, "second");
    if (motiris_run(degenerate) ||
        motiris_session_export(degenerate, "degenerate", &degen, &degen_len,
                               &err) || !degen) {
      fprintf(stderr, "core-nofs: consecutive-user export failed\n");
      goto import_fail;
    }
    if (motiris_set_history_limits(degen_tight, 2, 1024 * 1024) ||
        motiris_session_import(degen_tight, degen, degen_len, "degenerate",
                               &loaded, &err) == 0 ||
        !err || !strstr(err, "budget exceeded") ||
        cJSON_GetArraySize(motiris_messages(degen_tight)) != 0) {
      fprintf(stderr, "core-nofs: degenerate prefix evicted an active turn: %s\n",
              err ? err : "no diagnostic");
      goto import_fail;
    }
    if (motiris_set_history_limits(degen_tight, 16, 1024 * 1024) ||
        motiris_session_import(degen_tight, degen, degen_len, "degenerate",
                               &loaded, &err) || loaded != 5) {
      fprintf(stderr, "core-nofs: fitting degenerate snapshot rejected: %s\n",
              err ? err : "?");
      goto import_fail;
    }

    free(degen);
    free(both);
    free(only);
    motiris_free(degenerate);
    motiris_free(degen_tight);
    motiris_free(bytes_tight);
    motiris_free(bytes_fit);
    motiris_free(partial);
    motiris_free(two);
    tight = NULL;
    goto import_done;

  import_fail:
    free(degen);
    free(both);
    free(only);
    motiris_free(degenerate);
    motiris_free(degen_tight);
    motiris_free(bytes_tight);
    motiris_free(bytes_fit);
    motiris_free(partial);
    motiris_free(two);
    motiris_free(tight);
    motiris_free(a);
    return 1;

  import_done:;
  }

  /* Cancellation after a completed tool call rolls back that call and its
   * assistant message, but retains the active user instruction for a retry. */
  MotirisAgent *d = motiris_new();
  if (!d) { motiris_free(a); return 1; }
  MotirisTool shell = { .name = "shell", .call = shell_result };
  motiris_register_tool(d, &shell);
  motiris_set_transport(d, "echo");
  motiris_add_tool_hook(d, cancel_after_tool, NULL);
  motiris_set_cancel_cb(d, cancel_requested, NULL);
  cancel_flag = 0;
  motiris_add_user(d, "retained interrupted instruction");
  if (motiris_run(d) != MOTIRIS_RUN_CANCELLED ||
      cJSON_GetArraySize(motiris_messages(d)) != 1 ||
      strcmp(motiris_last_error(d), "cancelled")) {
    fprintf(stderr, "core-nofs: interrupted run was not rolled back\n");
    motiris_free(d);
    motiris_free(a);
    return 1;
  }
  motiris_set_cancel_cb(d, NULL, NULL);
  int retry_rc = motiris_run(d);
  int retry_messages = cJSON_GetArraySize(motiris_messages(d));
  if (retry_rc != MOTIRIS_RUN_OK || retry_messages != 4 ||
      tool_calls != 2 || motiris_tools_enabled(a)) {
    fprintf(stderr, "core-nofs: per-Agent policy/retry isolation failed\n");
    motiris_free(d);
    motiris_free(a);
    return 1;
  }
  motiris_free(d);

  /* Cancel safety of run-time retention (issue #43): complete turns evicted
   * to make room for the active run are journaled, so cancellation restores
   * the byte-exact entry history, while completed/failed runs commit.  Probe
   * turns use the call-free [user, assistant(final)] shape so echo keeps
   * issuing tool rounds. */
  {
    /* Item-cap probe: entry [u_old, a_old, u_now] == cap 3; the tool round
     * appends evict u_old's turn, cancellation must splice it back, and the
     * too-small post-cancel retry must fail closed with the eviction
     * committed (the active turn needs four slots). */
    MotirisAgent *e = motiris_new();
    if (!e) { motiris_free(a); return 1; }
    MotirisTool probe = { .name = "shell", .call = shell_result };
    motiris_register_tool(e, &probe);
    motiris_set_transport(e, "echo");
    motiris_add_user(e, "older turn");
    if (motiris_run(e) || trim_tool_pair(e) ||
        cJSON_GetArraySize(motiris_messages(e)) != 2) {
      fprintf(stderr, "core-nofs: journal item-cap setup failed: %s\n",
              motiris_last_error(e));
      motiris_free(e); motiris_free(a); return 1;
    }
    if (motiris_set_history_limits(e, 3, 1024 * 1024)) {
      fprintf(stderr, "core-nofs: journal item-cap bounds failed\n");
      motiris_free(e); motiris_free(a); return 1;
    }
    motiris_add_user(e, "interrupted turn");
    char *entry_json = cJSON_PrintUnformatted(motiris_messages(e));
    if (!entry_json) {
      fprintf(stderr, "core-nofs: journal item-cap snapshot failed\n");
      motiris_free(e); motiris_free(a); return 1;
    }
    int calls_before = tool_calls;
    cancel_flag = 0;
    motiris_add_tool_hook(e, cancel_after_tool, NULL);
    motiris_set_cancel_cb(e, cancel_requested, NULL);
    if (motiris_run(e) != MOTIRIS_RUN_CANCELLED) {
      fprintf(stderr, "core-nofs: journal item-cap run was not cancelled: %s\n",
              motiris_last_error(e));
      cJSON_free(entry_json);
      motiris_free(e); motiris_free(a); return 1;
    }
    char *after_json = cJSON_PrintUnformatted(motiris_messages(e));
    int restored = after_json && !strcmp(after_json, entry_json);
    cJSON_free(after_json);
    cJSON_free(entry_json);
    if (!restored) {
      fprintf(stderr, "core-nofs: cancelled run lost evicted entry turns\n");
      motiris_free(e); motiris_free(a); return 1;
    }
    if (tool_calls != calls_before + 1) {
      fprintf(stderr, "core-nofs: journal item-cap probe skipped its tool\n");
      motiris_free(e); motiris_free(a); return 1;
    }
    /* Retry of the too-small turn fails closed; the eviction stays
     * committed and the live context keeps the partial run prefix. */
    cancel_flag = 0;
    motiris_set_cancel_cb(e, NULL, NULL);
    if (motiris_run(e) != MOTIRIS_RUN_ERROR ||
        cJSON_GetArraySize(motiris_messages(e)) != 3) {
      fprintf(stderr, "core-nofs: post-cancel retry did not fail closed: %s\n",
              motiris_last_error(e));
      motiris_free(e); motiris_free(a); return 1;
    }
    cJSON *retry_first = motiris_messages(e)->child;
    const char *retry_content = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(retry_first, "content"));
    if (!retry_content || strcmp(retry_content, "interrupted turn")) {
      fprintf(stderr, "core-nofs: failed retry committed the wrong turn\n");
      motiris_free(e); motiris_free(a); return 1;
    }
    motiris_free(e);

    /* Byte-cap probe: retention evicts on the byte budget during the tool
     * round; cancellation restores byte-exact, and a successful retry
     * commits so the checkpoint export/replay path works afterwards. */
    MotirisAgent *f = motiris_new();
    if (!f) { motiris_free(a); return 1; }
    MotirisTool probe2 = { .name = "shell", .call = shell_result };
    motiris_register_tool(f, &probe2);
    motiris_set_transport(f, "echo");
    motiris_add_user(f,
                     "older byte turn with tail padding to dominate all "
                     "per-message budgets of the interrupted turn that "
                     "follows: padding padding padding padding padding "
                     "padding padding padding padding padding padding "
                     "padding padding padding padding padding padding "
                     "padding padding padding padding padding padding "
                     "padding padding padding padding padding padding "
                     "padding padding padding; the eviction journal must "
                     "restore this whole turn");
    if (motiris_run(f) || trim_tool_pair(f) ||
        cJSON_GetArraySize(motiris_messages(f)) != 2) {
      fprintf(stderr, "core-nofs: journal byte-cap setup failed: %s\n",
              motiris_last_error(f));
      motiris_free(f); motiris_free(a); return 1;
    }
    size_t old_bytes = 0;
    for (cJSON *m = motiris_messages(f)->child; m; m = m->next) {
      char *record = cJSON_PrintUnformatted(m);
      if (!record) {
        fprintf(stderr, "core-nofs: journal byte-cap measure failed\n");
        motiris_free(f); motiris_free(a); return 1;
      }
      old_bytes += strlen(record);
      cJSON_free(record);
    }
    motiris_add_user(f, "byte interrupted turn");
    cJSON *f_last = motiris_messages(f)->child->prev;
    char *user_record = cJSON_PrintUnformatted(f_last);
    if (!user_record) {
      fprintf(stderr, "core-nofs: journal byte-cap user measure failed\n");
      motiris_free(f); motiris_free(a); return 1;
    }
    size_t user_bytes = strlen(user_record);
    cJSON_free(user_record);
    if (motiris_set_history_limits(f, 256, old_bytes + user_bytes)) {
      fprintf(stderr, "core-nofs: journal byte-cap bounds failed\n");
      motiris_free(f); motiris_free(a); return 1;
    }
    char *byte_entry = cJSON_PrintUnformatted(motiris_messages(f));
    if (!byte_entry) {
      fprintf(stderr, "core-nofs: journal byte-cap snapshot failed\n");
      motiris_free(f); motiris_free(a); return 1;
    }
    cancel_flag = 0;
    motiris_add_tool_hook(f, cancel_after_tool, NULL);
    motiris_set_cancel_cb(f, cancel_requested, NULL);
    if (motiris_run(f) != MOTIRIS_RUN_CANCELLED) {
      fprintf(stderr, "core-nofs: journal byte-cap run was not cancelled: %s\n",
              motiris_last_error(f));
      cJSON_free(byte_entry);
      motiris_free(f); motiris_free(a); return 1;
    }
    char *byte_after = cJSON_PrintUnformatted(motiris_messages(f));
    restored = byte_after && !strcmp(byte_after, byte_entry);
    cJSON_free(byte_after);
    cJSON_free(byte_entry);
    if (!restored) {
      fprintf(stderr, "core-nofs: byte-cap cancel lost evicted entry turns\n");
      motiris_free(f); motiris_free(a); return 1;
    }
    cancel_flag = 0;
    motiris_set_cancel_cb(f, NULL, NULL);
    if (motiris_run(f) || cJSON_GetArraySize(motiris_messages(f)) != 4) {
      fprintf(stderr, "core-nofs: byte-cap retry/commit failed: %s\n",
              motiris_last_error(f));
      motiris_free(f); motiris_free(a); return 1;
    }
    const char *committed_first = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(motiris_messages(f)->child, "content"));
    int committed = committed_first &&
                    !strcmp(committed_first, "byte interrupted turn");
    if (!committed) {
      fprintf(stderr, "core-nofs: byte-cap retry kept the wrong turn\n");
      motiris_free(f); motiris_free(a); return 1;
    }
    char *retry_snap = NULL;
    size_t retry_len = 0;
    const char *retry_err = NULL;
    if (motiris_session_export(f, "journal-retry", &retry_snap, &retry_len,
                               &retry_err) || !retry_snap || retry_len == 0) {
      fprintf(stderr, "core-nofs: post-cancel export failed: %s\n",
              retry_err ? retry_err : "?");
      free(retry_snap);
      motiris_free(f); motiris_free(a); return 1;
    }
    MotirisAgent *f2 = motiris_new();
    if (!f2) {
      free(retry_snap);
      motiris_free(f); motiris_free(a); return 1;
    }
    size_t reloaded = 0;
    if (motiris_session_import(f2, retry_snap, retry_len, "journal-retry",
                               &reloaded, &retry_err) || reloaded != 4) {
      fprintf(stderr, "core-nofs: post-cancel replay import failed: %s\n",
              retry_err ? retry_err : "?");
      free(retry_snap);
      motiris_free(f2);
      motiris_free(f); motiris_free(a); return 1;
    }
    free(retry_snap);
    motiris_free(f2);
    motiris_free(f);

    /* Multi-older-turns probe: T1+T2+u_now fits the item cap, the tool round
     * evicts only T1, cancellation restores both turns, and the successful
     * retry commits T1 while T2 survives until the final answer needs room. */
    MotirisAgent *g = motiris_new();
    if (!g) { motiris_free(a); return 1; }
    MotirisTool probe3 = { .name = "shell", .call = shell_result };
    motiris_register_tool(g, &probe3);
    motiris_set_transport(g, "echo");
    motiris_add_user(g, "first older turn");
    if (motiris_run(g) || trim_tool_pair(g)) {
      fprintf(stderr, "core-nofs: journal multi setup one failed: %s\n",
              motiris_last_error(g));
      motiris_free(g); motiris_free(a); return 1;
    }
    motiris_add_user(g, "second older turn");
    if (motiris_run(g) || trim_tool_pair(g) ||
        cJSON_GetArraySize(motiris_messages(g)) != 4) {
      fprintf(stderr, "core-nofs: journal multi setup two failed: %s\n",
              motiris_last_error(g));
      motiris_free(g); motiris_free(a); return 1;
    }
    if (motiris_set_history_limits(g, 5, 1024 * 1024)) {
      fprintf(stderr, "core-nofs: journal multi bounds failed\n");
      motiris_free(g); motiris_free(a); return 1;
    }
    motiris_add_user(g, "multi interrupted turn");
    char *multi_entry = cJSON_PrintUnformatted(motiris_messages(g));
    if (!multi_entry) {
      fprintf(stderr, "core-nofs: journal multi snapshot failed\n");
      motiris_free(g); motiris_free(a); return 1;
    }
    cancel_flag = 0;
    motiris_add_tool_hook(g, cancel_after_tool, NULL);
    motiris_set_cancel_cb(g, cancel_requested, NULL);
    if (motiris_run(g) != MOTIRIS_RUN_CANCELLED) {
      fprintf(stderr, "core-nofs: journal multi run was not cancelled: %s\n",
              motiris_last_error(g));
      cJSON_free(multi_entry);
      motiris_free(g); motiris_free(a); return 1;
    }
    char *multi_after = cJSON_PrintUnformatted(motiris_messages(g));
    restored = multi_after && !strcmp(multi_after, multi_entry);
    cJSON_free(multi_after);
    cJSON_free(multi_entry);
    if (!restored) {
      fprintf(stderr, "core-nofs: multi cancel lost evicted entry turns\n");
      motiris_free(g); motiris_free(a); return 1;
    }
    cancel_flag = 0;
    motiris_set_cancel_cb(g, NULL, NULL);
    if (motiris_run(g) || cJSON_GetArraySize(motiris_messages(g)) != 4) {
      fprintf(stderr, "core-nofs: journal multi retry failed: %s\n",
              motiris_last_error(g));
      motiris_free(g); motiris_free(a); return 1;
    }
    const char *multi_first = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(motiris_messages(g)->child, "content"));
    if (!multi_first || strcmp(multi_first, "multi interrupted turn")) {
      fprintf(stderr, "core-nofs: journal multi retry kept the wrong turn\n");
      motiris_free(g); motiris_free(a); return 1;
    }
    MotirisAgent *g2 = motiris_new();
    if (!g2) { motiris_free(g); motiris_free(a); return 1; }
    char *multi_snap = NULL;
    size_t multi_len = 0;
    const char *multi_err = NULL;
    if (motiris_session_export(g, "journal-multi", &multi_snap, &multi_len,
                               &multi_err) || !multi_snap) {
      fprintf(stderr, "core-nofs: journal multi export failed: %s\n",
              multi_err ? multi_err : "?");
      free(multi_snap);
      motiris_free(g2);
      motiris_free(g); motiris_free(a); return 1;
    }
    size_t multi_loaded = 0;
    if (motiris_session_import(g2, multi_snap, multi_len, "journal-multi",
                               &multi_loaded, &multi_err) || multi_loaded != 4) {
      fprintf(stderr, "core-nofs: journal multi import failed: %s\n",
              multi_err ? multi_err : "?");
      free(multi_snap);
      motiris_free(g2);
      motiris_free(g); motiris_free(a); return 1;
    }
    free(multi_snap);
    motiris_free(g2);
    motiris_free(g);
  }

  motiris_free(a);
  if (runtime_control_tests() || approval_core_tests() ||
      setter_alias_tests() || json_nonlibc_hooks_test())
    return 1;
  puts("core-nofs: strict C11 echo, approval, cancellation, retention, "
       "snapshots, setter aliasing and JSON allocators passed");
  return 0;

fail:
  free(tampered);
  free(roundtrip);
  free(snapshot);
  motiris_free(a);
  return 1;
}

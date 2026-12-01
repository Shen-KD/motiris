/* Portable core-loop probe: strict C11, no filesystem/POSIX/libcurl.
 * These three small platform adapters replace host tool/schema registries;
 * the production core objects under test are not special test versions. */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
      free(printed);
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
  motiris_free(a);
  if (runtime_control_tests() || approval_core_tests() ||
      setter_alias_tests())
    return 1;
  puts("core-nofs: strict C11 echo, approval, cancellation, retention, "
       "snapshots and setter aliasing passed");
  return 0;

fail:
  free(tampered);
  free(roundtrip);
  free(snapshot);
  motiris_free(a);
  return 1;
}

/* motiris.h - public API of motiris, the messenger-goddess agent.
 * Iris (goddess of the rainbow, messenger of the gods) as a mote:
 * a featherweight C11 agent framework. MIT License (c) 2026 Shen-KD.
 */
#ifndef MOTIRIS_H
#define MOTIRIS_H

#include <stddef.h>

/* JSON: vendored cJSON (MIT, DaveGamble/cJSON) - single-file, tiny. */
#include <cJSON.h>

/* Serialize with cJSON, then copy into a libc malloc buffer owned by the
 * caller (free with free), independently of the active cJSON hooks. */
char *motiris_json_print_malloc(const cJSON *item);

/* ---- Agent ---- */
typedef struct MotirisAgent MotirisAgent;

typedef struct MotirisTool {
  const char *name;          /* tool id sent to model */
  const char *description;   /* shown to model */
  const char *parameters;    /* JSON-schema-ish string, or NULL */
  char *(*call)(const char *args_json, void *ud);  /* returns malloc'd JSON */
  void *ud;
} MotirisTool;

MotirisAgent *motiris_new(void);
void motiris_free(MotirisAgent *a);
/* String option contract: setters copy their input and are safe to call
 * with the matching getter's return value (self-assignment) or any
 * pointer into it. Getter strings are Agent-owned and stay valid only
 * until the next matching setter call or motiris_free(). If a copy cannot
 * be allocated the previous value is kept and motiris_last_error()
 * reports the failure. NULL clears model/base_url/api_key/plugin_dir and
 * system; fixed-capacity options (transport, think mode, reasoning
 * effort) truncate longer input instead of growing. */
void motiris_set_model(MotirisAgent *a, const char *m);
const char *motiris_model(MotirisAgent *a);         /* current model id */
int  motiris_tool_count(MotirisAgent *a);           /* registered tools */
const char *motiris_tool_name(MotirisAgent *a, int i); /* or NULL */
void motiris_set_base_url(MotirisAgent *a, const char *u);
const char *motiris_base_url(MotirisAgent *a);
const char *motiris_transport_name(MotirisAgent *a);
void motiris_set_api_key(MotirisAgent *a, const char *k);
/* Boolean only: whether the default provider has an effective credential. */
int  motiris_api_key_configured(const MotirisAgent *a);
void motiris_set_system(MotirisAgent *a, const char *sys);
void motiris_add_user(MotirisAgent *a, const char *msg);
/* Per-agent bounded live history and independent provider replay selection.
 * Limits accept 1..256 messages and 1..16 MiB; retention evicts only complete
 * oldest user turns. These APIs return 0, or -1 with motiris_last_error(). */
int  motiris_set_history_limits(MotirisAgent *a, size_t max_messages,
                                size_t max_bytes);
int  motiris_set_replay_limits(MotirisAgent *a, size_t max_messages,
                               size_t max_bytes);
/* Reapply live limits after a backend imports directly into motiris_messages. */
int  motiris_history_retain(MotirisAgent *a);

/* ---- multi-provider fallback ---- */
typedef struct MotirisProvider {
  const char *name;
  const char *model;
  const char *base_url;
  const char *api_key;   /* NULL is keyless; never inherits the Agent key */
} MotirisProvider;
void motiris_add_provider(MotirisAgent *a, const MotirisProvider *p); /* deep-copied */
int  motiris_provider_count(MotirisAgent *a);
/* The MotirisTool struct is shallow-copied into a bounded per-Agent
 * registry; name/description/parameters are borrowed pointers that must
 * stay alive and unaltered until motiris_unregister_tool() or the Agent
 * is freed - freeing caller-owned strings early is undefined behavior. */
void motiris_register_tool(MotirisAgent *a, const MotirisTool *t);
void motiris_unregister_tool(MotirisAgent *a, const char *name); /* runtime unplug */

/* Optional synchronous approval for every registered tool on this Agent.
 * Approval defaults off. Session grants are bounded by the tool registry and
 * belong only to this Agent; no callback means a required call fails closed. */
typedef enum MotirisApprovalDecision {
  MOTIRIS_APPROVAL_DENY = 0,
  MOTIRIS_APPROVAL_ALLOW_ONCE = 1,
  MOTIRIS_APPROVAL_ALLOW_SESSION = 2,
} MotirisApprovalDecision;
typedef MotirisApprovalDecision (MotirisApprovalCallback)(
    const char *tool_name, const char *args_json, void *ud);
/* Optional filesystem directory boundary; off = OS-permission unrestricted. */
void motiris_set_workspace_guard(MotirisAgent *a, int on);
int  motiris_workspace_guard_enabled(const MotirisAgent *a);
void motiris_set_approval_required(MotirisAgent *a, int on);
int  motiris_approval_required(MotirisAgent *a);
void motiris_set_approval_callback(MotirisAgent *a,
                                   MotirisApprovalCallback *cb, void *ud);
void motiris_clear_approval_grants(MotirisAgent *a);

cJSON *motiris_messages(MotirisAgent *a);                        /* session log */
/* Agent-owned first message of the latest run's external user turn, or NULL.
 * Synthetic goal-check messages do not move this boundary. The read-only
 * pointer is invalidated by message mutation/import or agent destruction. */
const cJSON *motiris_turn_start(MotirisAgent *a);

/* ---- plugins: runtime-loadable shared objects ---- */
/* tool-invocation observer: called after each tool executes */
typedef void (MotirisToolHook)(const char *name, const char *args,
                               const char *result, void *ud);

typedef int (MotirisCompactionCallback)(MotirisAgent *a, size_t keep,
                                        size_t max_chars, void *ud);

void motiris_set_compactor(MotirisAgent *a, MotirisCompactionCallback *cb,
                           void *ud);
int  motiris_set_compaction(MotirisAgent *a, int enabled, size_t threshold,
                            size_t keep, size_t max_chars);

typedef struct MotirisPluginApi {
  int version;                                   /* MOTIRIS_PLUGIN_API_VERSION */
  void (*register_tool)(MotirisAgent *a, const MotirisTool *t);
  void (*unregister_tool)(MotirisAgent *a, const char *name);
  /* observe tool invocations (appends; coexists with repl/other hooks) */
  void (*add_tool_hook)(MotirisAgent *a, MotirisToolHook cb, void *ud);
  /* v2 additive hook: deterministic, synchronous old-context compaction. */
  void (*set_compactor)(MotirisAgent *a, MotirisCompactionCallback *cb, void *ud);
} MotirisPluginApi;

#define MOTIRIS_PLUGIN_API_VERSION 2

/* A plugin shared object exports:
 *   int motiris_plugin_init(MotirisAgent *a, const MotirisPluginApi *api);
 * Returns 0 on success. Called at load time. */
typedef int (*motiris_plugin_init_fn)(MotirisAgent *a, const MotirisPluginApi *api);

int motiris_load_plugins(MotirisAgent *a, const char *dir);  /* 0 on success */
void motiris_set_transport(MotirisAgent *a, const char *name);  /* "curl"|"echo" */
void motiris_set_max_steps(MotirisAgent *a, int n);   /* 0 = unlimited */
int  motiris_max_steps(MotirisAgent *a);
/* Provider attempts are initial + max_retries, independently per provider.
 * Retry N waits retry_base_seconds << (N-1). Invalid values return -1 and
 * leave the previous setting unchanged. */
int  motiris_set_max_retries(MotirisAgent *a, int retries);
int  motiris_max_retries(MotirisAgent *a);
int  motiris_set_retry_base_seconds(MotirisAgent *a, int seconds);
int  motiris_retry_base_seconds(MotirisAgent *a);
void motiris_set_goal_check(MotirisAgent *a, int on);   /* confirm goal met */
void motiris_set_plugins_enabled(MotirisAgent *a, int on);
void motiris_set_tools_enabled(MotirisAgent *a, int on);
void motiris_set_plugin_dir(MotirisAgent *a, const char *dir);
int  motiris_plugins_enabled(MotirisAgent *a);
const char *motiris_plugin_dir(MotirisAgent *a);
void motiris_set_verbose(MotirisAgent *a, int on);
/* Hosts with their own response writer can suppress core stdout replies. */
void motiris_set_print_answer(MotirisAgent *a, int on);
void motiris_set_stream(MotirisAgent *a, int on);      /* SSE streaming */
int  motiris_stream_enabled(MotirisAgent *a);
void motiris_set_stream_cb(MotirisAgent *a, void (*cb)(const char *, void *),
                           void *ud);   /* answer-delta sink */
/* Receive an aggregated answer only when the transport delivered no deltas.
 * Setting this callback replaces the core's buffered stdout print for that
 * answer, allowing terminal/UI hosts to serialize output with their prompts. */
void motiris_set_final_cb(MotirisAgent *a, void (*cb)(const char *, void *),
                          void *ud);
/* Diagnostic sink for verbose/warning lines. Without a callback they retain
 * their stderr behavior; terminal workers can serialize them with UI output. */
void motiris_set_diagnostic_cb(MotirisAgent *a, void (*cb)(const char *, void *),
                               void *ud);
/* Provider-supplied reasoning is a side channel: it is never appended to
 * canonical assistant content, history or checkpoints. */
void motiris_set_reasoning_cb(MotirisAgent *a,
                              void (*cb)(const char *, void *), void *ud);
/* reasoning_effort: NULL/""/"off" omits the provider request field;
 * low/medium/high are accepted. Returns -1 without changing invalid input. */
int  motiris_set_reasoning_effort(MotirisAgent *a, const char *effort);
const char *motiris_reasoning_effort(MotirisAgent *a);
/* think_mode NULL/""/"provider" uses the provider default and omits the
 * request field; on/off emit a JSON boolean. Invalid input returns -1. */
int  motiris_set_think_mode(MotirisAgent *a, const char *mode);
const char *motiris_think_mode(MotirisAgent *a);
/* Zero omits max_tokens; positive values through INT_MAX are sent as numbers. */
int  motiris_set_max_tokens(MotirisAgent *a, int tokens);
int  motiris_max_tokens(MotirisAgent *a);
/* Set true whenever reasoning callback output is visible to the user/client.
 * Visible reasoning suppresses retry/fallback after a partial stream; hidden
 * reasoning does not. CLI display filtering and this visibility flag are separate. */
void motiris_set_thinking_visible(MotirisAgent *a, int on);
int  motiris_thinking_visible(MotirisAgent *a);
/* Append host-loaded instruction/persona text to the system prompt. */
void motiris_append_system(MotirisAgent *a, const char *text);
/* Optional cooperative cancellation for provider requests and agent steps.
 * The callback runs in the calling thread and must be async-signal-safe when
 * it reads a flag set by a host signal handler. */
typedef int (MotirisCancelCallback)(void *ud);
void motiris_set_cancel_cb(MotirisAgent *a, MotirisCancelCallback *cb, void *ud);
/* Optional host backoff for platforms without a core clock/sleep facility.
 * Return 0 after waiting, 1 for cancellation, or a negative value on failure.
 * POSIX hosts default to monotonic sleep; no-filesystem hosts need this callback
 * for positive retry delays. Zero-delay retries never invoke it. */
typedef int (MotirisRetryWaitCallback)(unsigned int seconds, void *ud);
void motiris_set_retry_wait_cb(MotirisAgent *a, MotirisRetryWaitCallback *cb,
                               void *ud);
enum MotirisRunResult {
  MOTIRIS_RUN_OK = 0,
  MOTIRIS_RUN_ERROR = 1,
  MOTIRIS_RUN_CANCELLED = 2,
};
int  motiris_run(MotirisAgent *a);   /* MotirisRunResult */
const char *motiris_last_error(MotirisAgent *a);
/* Explicit synchronous OpenAI-compatible discovery. Returns a new caller-owned
 * array of exact model ID strings, or NULL with motiris_last_error() set. */
cJSON *motiris_fetch_models(MotirisAgent *a);

void motiris_set_tool_hook(MotirisAgent *a, MotirisToolHook cb, void *ud);
/* append another observer without replacing existing ones */
void motiris_add_tool_hook(MotirisAgent *a, MotirisToolHook cb, void *ud);

/* cumulative token counters across all turns of this agent */
long motiris_tokens_in(MotirisAgent *a);
long motiris_tokens_out(MotirisAgent *a);

/* built-in tools */
void motiris_register_core_tools(MotirisAgent *a);
void motiris_register_file_tools(MotirisAgent *a);  /* read/write/patch/search */
void motiris_register_web_tools(MotirisAgent *a);   /* web_fetch/search */
void motiris_register_memory_tools(MotirisAgent *a); /* memory get/set/list */
void motiris_register_skill_tools(MotirisAgent *a, const char *dir);
/* Merge user skills, workspace .motiris/skills, then an optional explicit
 * directory. Later same-name skills take precedence. */
void motiris_register_default_skill_tools(MotirisAgent *a,
                                          const char *explicit_dir);
int  motiris_skill_count(void);                      /* indexed skills */
const char *motiris_skill_name(int i);               /* or NULL */
const char *motiris_skill_desc(int i);               /* or NULL */
/* Append only title/description/path metadata to system context. The model
 * loads relevant bodies on demand through read_file. */
void motiris_append_skill_context(MotirisAgent *a);
int  motiris_skill_file_readable(const char *absolute_path);
void motiris_register_subagent_tools(MotirisAgent *a);  /* subagent */
void motiris_register_browser_tools(MotirisAgent *a);  /* browser_fetch */
int  motiris_tools_enabled(MotirisAgent *a);

/* Optional host-backed vision tool (Makefile VISION_TOOLS=1). */
#ifdef MOTIRIS_VISION_TOOLS
void motiris_register_vision_tools(MotirisAgent *a);
const char *motiris_api_key(MotirisAgent *a);
#endif

/* ---- centralized config: $HOME/.motiris/{env,config.json,AGENTS.md,SOUL.md}
 * and skills/<name>/SKILL.md ---- */
void motiris_load_env(void);                  /* call before new() */
void motiris_apply_config(MotirisAgent *a);   /* preserves pre-disabled tools */
int  motiris_init_config(void);               /* write templates */
/* Atomically update one whitelisted scalar config.json key. Prints only the
 * key/path on success, never the value. Returns 0 on success, nonzero on error. */
int  motiris_set_config(const char *key, const char *value);
/* Atomically upsert one safe MOTIRIS_* entry in the mode-0600 env file.
 * Unrelated lines are preserved and values are never printed. */
int  motiris_set_env(const char *key, const char *value);

/* ---- shell safety policy (issue #10) ---- */
void motiris_set_shell_policy(const char *allow_csv, const char *deny_csv);
/* returns NULL if allowed, else malloc'd refusal reason */
char *motiris_shell_policy_check(const char *command);

/* ---- gateway: embedded HTTP service, session-per-chat_id ---- */
int motiris_gateway_run(const char *listen_addr, const char *token,
                        int tools_on, int verbose);  /* blocks; 0 on clean exit */

/* ---- plugin tools: per-tool directory layout (schema files) ---- */
char *motiris_plugin_dir_default(void);  /* strdup'd; env > ~/.motiris/plugins > ./plugins */
char *motiris_tools_dir_default(void);   /* strdup'd; env > ~/.motiris/tools */
void  motiris_tool_scan(const char *plugin_dir);    /* index <dir>/<name>/<name>.json schemas */
const char *motiris_tool_schema(const char *name);  /* external schema or NULL */

/* ---- sessions: host trace listing + bounded full-turn checkpoints ---- */
char *motiris_state_dir(const char *sub);  /* mkdir -p, strdup'd; NULL no HOME */
int  motiris_session_list(const char *sub, const char *term);   /* prints */
/* Portable memory-only snapshots: export returns a malloc'd, NUL-terminated
 * buffer owned by the caller; length excludes the NUL. Import requires that
 * snapshot[length] is readable and NUL, and applies the same 1 MiB / 256
 * message / 256 KiB record limits and full-turn validation as file restore.
 * Import retention is transactional: it evicts only turns strictly older
 * than the newest complete turn, fails when that newest turn itself exceeds
 * the live caps, and on any failure leaves the previously empty context
 * untouched. No storage is retained by the core; the caller supplies any
 * persistence. */
int  motiris_session_export(MotirisAgent *agent, const char *session_id,
                            char **snapshot, size_t *length,
                            const char **error);
int  motiris_session_import(MotirisAgent *agent, const char *snapshot,
                            size_t length, const char *expected_session_id,
                            size_t *loaded_messages, const char **error);
/* Legacy human-trace append only; never accepted as checkpoint restore input. */
int  motiris_session_append(const char *sub, const char *id, char tag,
                            const char *line);  /* 0 on success */
/* Versioned JSON snapshots: 1 MiB / 256 messages / 256 KiB per record.
 * Save atomically replaces path; load requires an empty agent context and
 * validates roles, tool pairing, ownership and integrity before restoring.
 * Save uses a per-call mkstemp temporary in the target directory (unique
 * and created by this call, so failure cleanup can never delete a foreign
 * file); loads open with O_NONBLOCK and accept bounded regular files only,
 * so a FIFO can never block a restore. session_id may be NULL/empty for
 * standalone CLI files. PERSISTENCE=0 replaces these host-file entry points
 * with fixed-error, no-I/O stubs; the portable memory export/import API
 * above remains in the core library. */
int  motiris_session_save(const char *path, MotirisAgent *agent,
                          const char *session_id, const char **error);
int  motiris_session_checkpoint(const char *sub, const char *id,
                                MotirisAgent *agent, const char *session_id,
                                const char **error);
int  motiris_session_load(MotirisAgent *agent, const char *path,
                          const char *expected_session_id,
                          size_t *loaded_messages, const char **error);

/* Automatic UUID session store under $HOME/.motiris/session/ (MOTIRIS_HOME
 * overrides that root). session.json is the index; each complete trace lives
 * in session-<uuid>.json. kind is "repl" or "gateway"; chat_id is optional. */
char *motiris_session_auto_id(void);  /* malloc'd 36-byte UUID, not a secret */
int  motiris_session_auto_save(MotirisAgent *agent, const char *uuid,
                               const char *kind, const char *chat_id,
                               const char **error);
/* selector NULL chooses the newest matching index entry. Returns 0 restored,
 * 1 not found, -1 invalid/failed. On restore, *uuid is malloc-owned. */
int  motiris_session_auto_restore(MotirisAgent *agent, const char *kind,
                                  const char *chat_id, const char *selector,
                                  char **uuid, size_t *loaded_messages,
                                  const char **error);
int  motiris_session_auto_delete(const char *kind, const char *chat_id,
                                 const char **error);
int  motiris_session_auto_list(const char *kind, const char *term);

/* ---- cron: scheduled agent runs ---- */
int motiris_cron_run(const char *jobs_file, int once, int verbose);
/* CLI policy variant; the original API above keeps tools config-driven. */
int motiris_cron_run_with_tools(const char *jobs_file, int once, int verbose,
                                int tools_on);

/* ---- MCP: register remote tools from an external stdio server ---- */
int motiris_register_mcp_server(MotirisAgent *a, const char *name,
                                const char *cmd, const char *const *args);

#endif /* MOTIRIS_H */

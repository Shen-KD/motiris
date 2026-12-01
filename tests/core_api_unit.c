/* Direct public-API regression for the core string getters/setters (#81):
 * self-assignment through a getter, interior aliasing, NULL/empty values,
 * fixed-capacity truncation and the transactional OOM contract (previous
 * value kept, bounded diagnostic). Two modes selected by environment:
 *  - default: exact assertions, including interior-alias writes; run
 *    under ASAN/UBSAN/LSan in CI where the detectors do the heavy lifting.
 *  - MOTIRIS_OOM_SWEEP set: membership-only assertions. The sweep driver
 *    (tests/setters_oom.sh + tests/alloc_fail.c) fails exactly one
 *    allocation per process; any crash, abort, double free or lost old
 *    value turns into a non-zero exit and fails the sweep.
 * Linked against the production core archive; no test-only core code. */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Same-byte-layout fixtures so membership checks stay exact. */
#define MODEL_OLD "seed-model-OLD"
#define MODEL_NEW "next-model-NEW"
#define MODEL_ALIASED "model-NEW"      /* MODEL_NEW + strlen("next-") */
#define BASE_OLD "seed-url-OLD"
#define BASE_NEW "next-url-NEW"
#define BASE_ALIASED "url-NEW"        /* BASE_NEW + strlen("next-") */
#define PDIR_OLD "seed-pdir-OLD"
#define PDIR_NEW "next-pdir-NEW"
#define PDIR_ALIASED "pdir-NEW"       /* PDIR_NEW + strlen("next-") */
#define KEY_OLD "seed-key-OLD"
#define KEY_NEW "next-key-NEW"
#define TR_OLD "seed-tr-OLD"
#define TR_ALIASED "ed-tr-OLD"        /* TR_OLD + 2 */
#define TR_LONG "transport0123456789"
#define TR_LONG_CUT "transport012345" /* fixed 16-byte buffer incl. NUL */
#define TR_LONG_ALIASED "ansport012345" /* TR_LONG_CUT + 2 */
#define DEF_MODEL "gpt-4o-mini"
#define DEF_BASE "https://api.openai.com/v1/chat/completions"
#define OOM_MSG "out of memory while updating an agent option"
#define OOM_SYS "out of memory while loading system context"
#define ERR_COMPACTION "invalid context compaction limits"
#define ERR_TOKENS "max tokens must be nonnegative"
#define ERR_EFFORT "reasoning effort must be off, low, medium or high"

static void isolate_env(void) {
  /* Unit-binary defaults must not depend on the caller's environment. */
  unsetenv("MOTIRIS_MODEL");
  unsetenv("MOTIRIS_BASE_URL");
  unsetenv("MOTIRIS_API_KEY");
}

/* Minimal registry adapters (same trio as tests/core_nofs.c): built-in
 * tools are out of scope here; the production core objects under test
 * are unmodified. */
int motiris_register_core_tools_count(void) { return 0; }
const MotirisTool *motiris_core_tools(void) { return NULL; }
const char *motiris_tool_schema(const char *name) {
  (void)name;
  return NULL;
}

static int eq(const char *got, const char *want) {
  return got && strcmp(got, want) == 0;
}

static int is_one_of(const char *got, const char *const *cands, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (got && cands[i] && strcmp(got, cands[i]) == 0) return 1;
  return 0;
}

/* OOM sweep scenario. With at most one failed allocation per process every
 * reachable state is one of the seeded/default constants: a failed copy
 * keeps the previous string, a failed diagnostic keeps the previous error
 * and a failed constructor returns NULL. The final state is checked, then
 * the Agent is freed so heap corruption aborts inside glibc as well. */
static int sweep_scenario(void) {
  MotirisAgent *a = motiris_new();
  if (!a) return 0; /* constructor OOM contracted to return NULL */

  const char *ok_model[] = {DEF_MODEL, MODEL_OLD, MODEL_NEW};
  const char *ok_base[] = {DEF_BASE, BASE_OLD, BASE_NEW};
  const char *ok_tr[] = {"auto", TR_OLD, TR_LONG_CUT};
  const char *ok_think[] = {"provider", "on"};
  const char *ok_effort[] = {"", "medium", "high"};
  const char *ok_error[] = {"",   ERR_COMPACTION, ERR_TOKENS,
                             ERR_EFFORT, OOM_MSG,      OOM_SYS};

  motiris_set_model(a, MODEL_OLD);
  motiris_set_base_url(a, BASE_OLD);
  motiris_set_plugin_dir(a, PDIR_OLD);
  motiris_set_system(a, "seed-sys-OLD");
  motiris_set_system(a, "next-sys-NEW");
  motiris_set_system(a, NULL);
  motiris_append_system(a, "appended guidance text");
  motiris_append_system(a, "more appended text");
  (void)motiris_set_compaction(a, 1, 2, 2, 128); /* invalid: seeds error */

  /* getter self-assignment: a failed copy keeps the previous value */
  motiris_set_model(a, motiris_model(a));
  motiris_set_model(a, MODEL_NEW);
  motiris_set_model(a, motiris_model(a));
  motiris_set_base_url(a, motiris_base_url(a));
  motiris_set_base_url(a, BASE_NEW);
  motiris_set_base_url(a, motiris_base_url(a));
  motiris_set_plugin_dir(a, motiris_plugin_dir(a));
  motiris_set_plugin_dir(a, PDIR_NEW);
  motiris_set_plugin_dir(a, motiris_plugin_dir(a));
  motiris_set_plugin_dir(a, NULL);
  motiris_set_plugin_dir(a, motiris_plugin_dir(a));
  motiris_set_api_key(a, KEY_NEW);
  motiris_set_api_key(a, KEY_NEW);
  motiris_set_transport(a, TR_OLD);
  motiris_set_transport(a, motiris_transport_name(a));
  motiris_set_transport(a, TR_LONG);
  motiris_set_transport(a, motiris_transport_name(a));
  (void)motiris_set_think_mode(a, motiris_think_mode(a));
  (void)motiris_set_think_mode(a, "on");
  (void)motiris_set_reasoning_effort(a, motiris_reasoning_effort(a));
  (void)motiris_set_reasoning_effort(a, "medium");
  (void)motiris_set_reasoning_effort(a, "off");
  (void)motiris_set_reasoning_effort(a, "high");
  (void)motiris_set_max_tokens(a, -1);

  MotirisProvider p = {.name = "p1", .model = "m1", .base_url = "u1"};
  motiris_add_provider(a, &p);
  motiris_add_provider(a, &p);

  /* api_key/system content is unobservable in non-vision builds; they share
   * the set_str path proven here for model/base_url. The trailing NULL clear
   * of plugin_dir needs no allocation, so the final state is exact. */
  if (!is_one_of(motiris_model(a), ok_model, 3) ||
      !is_one_of(motiris_base_url(a), ok_base, 3) ||
      motiris_plugin_dir(a) != NULL ||
      !is_one_of(motiris_transport_name(a), ok_tr, 3) ||
      !is_one_of(motiris_think_mode(a), ok_think, 2) ||
      !is_one_of(motiris_reasoning_effort(a), ok_effort, 3) ||
      motiris_provider_count(a) > 2 ||
      !is_one_of(motiris_last_error(a), ok_error, 6)) {
    fprintf(stderr,
            "core-api sweep: contract broken: model=%s base=%s pdir=%s "
            "tr=%s think=%s effort=%s providers=%d error=%s\n",
            motiris_model(a), motiris_base_url(a), motiris_plugin_dir(a),
            motiris_transport_name(a), motiris_think_mode(a),
            motiris_reasoning_effort(a), motiris_provider_count(a),
            motiris_last_error(a));
    motiris_free(a);
    return 1;
  }
  motiris_free(a);
  return 0;
}

int main(void) {
  const char *sweep = getenv("MOTIRIS_OOM_SWEEP");
  isolate_env();
  if (sweep && *sweep) return sweep_scenario();

  int failures = 0;
#define REQ(cond) do { \
    if (!(cond)) { \
      fprintf(stderr, "core-api: line %d: %s\n", __LINE__, #cond); \
      failures++; \
    } \
  } while (0)

  MotirisAgent *a = motiris_new();
  REQ(a != NULL);
  if (!a) return 1;
  REQ(eq(motiris_transport_name(a), "auto"));
  REQ(eq(motiris_think_mode(a), "provider"));
  REQ(eq(motiris_model(a), DEF_MODEL));
  REQ(eq(motiris_base_url(a), DEF_BASE));
  REQ(motiris_plugin_dir(a) == NULL);

  /* heap setters: getter self-assignment, interior aliasing, NULL clear,
   * empty string, repeated writes and fresh-value writes */
  motiris_set_model(a, MODEL_OLD);
  REQ(eq(motiris_model(a), MODEL_OLD));
  motiris_set_model(a, motiris_model(a));
  REQ(eq(motiris_model(a), MODEL_OLD));
  motiris_set_model(a, motiris_model(a) + 5);
  REQ(eq(motiris_model(a), "model-OLD"));
  motiris_set_model(a, MODEL_NEW);
  motiris_set_model(a, motiris_model(a));
  REQ(eq(motiris_model(a), MODEL_NEW));
  motiris_set_model(a, motiris_model(a) + 5);
  REQ(eq(motiris_model(a), MODEL_ALIASED));
  motiris_set_model(a, MODEL_OLD);
  motiris_set_model(a, NULL);
  REQ(motiris_model(a) == NULL);
  motiris_set_model(a, "");
  REQ(eq(motiris_model(a), ""));
  motiris_set_model(a, MODEL_OLD);
  motiris_set_model(a, MODEL_OLD);

  motiris_set_base_url(a, BASE_OLD);
  motiris_set_base_url(a, motiris_base_url(a));
  REQ(eq(motiris_base_url(a), BASE_OLD));
  motiris_set_base_url(a, motiris_base_url(a) + 5);
  REQ(eq(motiris_base_url(a), "url-OLD"));
  motiris_set_base_url(a, BASE_NEW);
  motiris_set_base_url(a, motiris_base_url(a));
  REQ(eq(motiris_base_url(a), BASE_NEW));
  motiris_set_base_url(a, motiris_base_url(a) + 5);
  REQ(eq(motiris_base_url(a), BASE_ALIASED));
  motiris_set_base_url(a, NULL);
  REQ(motiris_base_url(a) == NULL);
  motiris_set_base_url(a, BASE_OLD);

  motiris_set_plugin_dir(a, PDIR_OLD);
  motiris_set_plugin_dir(a, motiris_plugin_dir(a));
  REQ(eq(motiris_plugin_dir(a), PDIR_OLD));
  motiris_set_plugin_dir(a, motiris_plugin_dir(a) + 5);
  REQ(eq(motiris_plugin_dir(a), "pdir-OLD"));
  motiris_set_plugin_dir(a, PDIR_NEW);
  motiris_set_plugin_dir(a, motiris_plugin_dir(a));
  REQ(eq(motiris_plugin_dir(a), PDIR_NEW));
  motiris_set_plugin_dir(a, motiris_plugin_dir(a) + 5);
  REQ(eq(motiris_plugin_dir(a), PDIR_ALIASED));
  motiris_set_plugin_dir(a, NULL);
  REQ(motiris_plugin_dir(a) == NULL);
  motiris_set_plugin_dir(a, PDIR_OLD);

  motiris_set_api_key(a, KEY_OLD);
  REQ(motiris_api_key_configured(a));
  motiris_set_api_key(a, KEY_NEW);
  motiris_set_api_key(a, KEY_NEW);
  REQ(motiris_api_key_configured(a));
  motiris_set_api_key(a, "");
  REQ(!motiris_api_key_configured(a));
  motiris_set_api_key(a, NULL);
  REQ(!motiris_api_key_configured(a));
  motiris_set_api_key(a, KEY_OLD);

  motiris_set_system(a, "full system prompt");
  motiris_set_system(a, "full system prompt"); /* idempotent replace */
  motiris_set_system(a, NULL);
  motiris_set_system(a, "short prompt");
  motiris_append_system(a, "extra guidance");

  /* fixed-capacity options: self-alias safety and documented truncation */
  motiris_set_transport(a, TR_OLD);
  motiris_set_transport(a, motiris_transport_name(a));
  REQ(eq(motiris_transport_name(a), TR_OLD));
  motiris_set_transport(a, motiris_transport_name(a) + 2);
  REQ(eq(motiris_transport_name(a), TR_ALIASED));
  motiris_set_transport(a, TR_LONG);
  REQ(eq(motiris_transport_name(a), TR_LONG_CUT));
  motiris_set_transport(a, motiris_transport_name(a) + 2);
  REQ(eq(motiris_transport_name(a), TR_LONG_ALIASED));
  motiris_set_transport(a, NULL);
  REQ(eq(motiris_transport_name(a), "auto"));
  motiris_set_transport(a, "echo");
  REQ(eq(motiris_transport_name(a), "echo"));

  REQ(motiris_set_think_mode(a, motiris_think_mode(a)) == 0);
  REQ(eq(motiris_think_mode(a), "provider"));
  REQ(motiris_set_think_mode(a, motiris_think_mode(a) + 1) == -1);
  REQ(eq(motiris_think_mode(a), "provider"));
  REQ(motiris_set_think_mode(a, "on") == 0);
  REQ(eq(motiris_think_mode(a), "on"));
  REQ(motiris_set_think_mode(a, motiris_think_mode(a)) == 0);
  REQ(eq(motiris_think_mode(a), "on"));
  REQ(motiris_set_think_mode(a, "") == 0);
  REQ(eq(motiris_think_mode(a), "provider"));

  REQ(motiris_set_reasoning_effort(a, "medium") == 0);
  REQ(eq(motiris_reasoning_effort(a), "medium"));
  REQ(motiris_set_reasoning_effort(a, motiris_reasoning_effort(a)) == 0);
  REQ(eq(motiris_reasoning_effort(a), "medium"));
  REQ(motiris_set_reasoning_effort(a, motiris_reasoning_effort(a) + 2) == -1);
  REQ(eq(motiris_reasoning_effort(a), "medium"));
  REQ(motiris_set_reasoning_effort(a, "off") == 0);
  REQ(eq(motiris_reasoning_effort(a), ""));
  REQ(motiris_set_reasoning_effort(a, "high") == 0);
  REQ(eq(motiris_reasoning_effort(a), "high"));
  REQ(motiris_set_reasoning_effort(a, NULL) == 0);
  REQ(eq(motiris_reasoning_effort(a), ""));

  /* error reporting replaces the previous diagnostic exactly */
  REQ(motiris_set_compaction(a, 1, 2, 2, 128) == -1);
  REQ(eq(motiris_last_error(a), ERR_COMPACTION));
  REQ(motiris_set_max_tokens(a, -1) == -1);
  REQ(eq(motiris_last_error(a), ERR_TOKENS));
  REQ(motiris_set_reasoning_effort(a, "turbo") == -1);
  REQ(eq(motiris_last_error(a), ERR_EFFORT));

  /* providers deep-copied into a bounded chain; duplicate registration */
  MotirisProvider p = {.name = "p1", .model = "m1", .base_url = "u1"};
  motiris_add_provider(a, &p);
  motiris_add_provider(a, &p);
  REQ(motiris_provider_count(a) == 2);

  /* a second Agent's defaults stay isolated from the mutated Agent */
  MotirisAgent *b = motiris_new();
  REQ(b != NULL);
  if (b) {
    REQ(eq(motiris_model(b), DEF_MODEL));
    REQ(eq(motiris_transport_name(b), "auto"));
    REQ(eq(motiris_think_mode(b), "provider"));
    REQ(motiris_provider_count(b) == 0);
    motiris_free(b);
  }
  motiris_free(a);
  if (failures) {
    fprintf(stderr, "core-api: %d assertion(s) failed\n", failures);
    return 1;
  }
  puts("core-api: string setter self-assignment/alias/OOM contracts passed");
  return 0;
}

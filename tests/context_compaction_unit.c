/* Deterministic transaction/OOM tests for the production compaction plugin. */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct MotirisAgent {
  cJSON *messages;
};

static size_t allocation_calls;
static size_t live_allocations;
static size_t fail_allocation;
static int insertion_calls;
static int fail_insertion;

static void *test_malloc(size_t size) {
  allocation_calls++;
  if (fail_allocation && allocation_calls == fail_allocation) return NULL;
  void *allocation = malloc(size);
  if (allocation) live_allocations++;
  return allocation;
}

static void test_free(void *allocation) {
  if (allocation) {
    if (!live_allocations) {
      fprintf(stderr, "context-compaction-unit: allocation balance underflow\n");
      abort();
    }
    live_allocations--;
  }
  free(allocation);
}

cJSON *motiris_messages(MotirisAgent *agent) {
  return agent->messages;
}

static cJSON_bool test_insert(cJSON *array, int which, cJSON *newitem) {
  insertion_calls++;
  if (fail_insertion && insertion_calls == fail_insertion) return 0;
  return cJSON_InsertItemInArray(array, which, newitem);
}

#define malloc test_malloc
#define free test_free
#define cJSON_InsertItemInArray test_insert
#include "../plugins/context_compaction/context_compaction.c"
#undef cJSON_InsertItemInArray
#undef free
#undef malloc

static const char *const original_json =
    "["
    "{\"role\":\"user\",\"content\":\"first\",\"id\":\"u1\"},"
    "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":[{"
      "\"id\":\"call-1\",\"type\":\"function\",\"function\":{"
      "\"name\":\"lookup\",\"arguments\":\"{\\\"key\\\":\\\"value\\\"}\"}}]},"
    "{\"role\":\"tool\",\"tool_call_id\":\"call-1\","
      "\"content\":\"tool result\"},"
    "{\"role\":\"assistant\",\"content\":\"after tool\"},"
    "{\"role\":\"user\",\"content\":\"keep question\"},"
    "{\"role\":\"assistant\",\"content\":\"keep answer\"}"
    "]";

static cJSON *fixture(void) {
  cJSON *messages = cJSON_Parse(original_json);
  if (!messages) {
    fprintf(stderr, "context-compaction-unit: could not construct fixture\n");
    exit(2);
  }
  return messages;
}

static void remember_original(cJSON *messages, cJSON **original, size_t count) {
  cJSON *message = messages->child;
  for (size_t i = 0; i < count; i++, message = message->next) {
    if (!message) {
      fprintf(stderr, "context-compaction-unit: truncated fixture\n");
      exit(2);
    }
    original[i] = message;
  }
  if (message) {
    fprintf(stderr, "context-compaction-unit: oversized fixture\n");
    exit(2);
  }
}

static int original_pointers_intact(cJSON *messages, cJSON **original,
                                    size_t count) {
  cJSON *message = messages->child;
  for (size_t i = 0; i < count; i++, message = message->next)
    if (message != original[i]) return 0;
  return message == NULL;
}

static const char *allocation_stage(size_t allocation) {
  switch (allocation) {
    case 1: return "summary buffer";
    case 2: return "summary object";
    case 3: return "ack object";
    case 4: case 5: case 6: return "summary role string";
    case 7: case 8: case 9: return "summary content string";
    case 10: case 11: case 12: return "ack role string";
    case 13: case 14: case 15: return "ack content string";
    default: return "unknown";
  }
}

static int expect_rollback(cJSON *messages, cJSON **original,
                           const char *before, int result,
                           size_t live_before, const char *stage) {
  int failed = 0;
  char *after = cJSON_PrintUnformatted(messages);
  if (result != -1) {
    fprintf(stderr, "OOM/insertion %s: result %d, expected -1\n", stage, result);
    failed = 1;
  }
  if (!after || strcmp(before, after)) {
    fprintf(stderr, "OOM/insertion %s: original JSON changed\n", stage);
    failed = 1;
  }
  if (!original_pointers_intact(messages, original, 6)) {
    fprintf(stderr, "OOM/insertion %s: original message links changed\n", stage);
    failed = 1;
  }
  test_free(after);
  if (live_allocations != live_before) {
    fprintf(stderr, "OOM/insertion %s: allocation balance %zu -> %zu\n",
            stage, live_before, live_allocations);
    failed = 1;
  }
  return failed;
}

static int allocation_rollback_tests(void) {
  int failures = 0;
  for (size_t allocation = 1; allocation <= 15; allocation++) {
    cJSON *messages = fixture();
    cJSON *original[6];
    remember_original(messages, original, 6);
    char *before = cJSON_PrintUnformatted(messages);
    MotirisAgent agent = { .messages = messages };
    size_t live_before = live_allocations;
    allocation_calls = 0;
    fail_allocation = allocation;
    fail_insertion = 0;
    int result = compact_context(&agent, 2, 512, NULL);
    fail_allocation = 0;
    failures += expect_rollback(messages, original, before, result, live_before,
                                allocation_stage(allocation));
    test_free(before);
    cJSON_Delete(messages);
    if (live_allocations) {
      fprintf(stderr, "OOM %s: fixture cleanup leaked %zu allocations\n",
              allocation_stage(allocation), live_allocations);
      failures++;
      live_allocations = 0;
    }
  }
  return failures;
}

static int insertion_rollback_tests(void) {
  int failures = 0;
  for (int insertion = 1; insertion <= 2; insertion++) {
    cJSON *messages = fixture();
    cJSON *original[6];
    remember_original(messages, original, 6);
    char *before = cJSON_PrintUnformatted(messages);
    MotirisAgent agent = { .messages = messages };
    size_t live_before = live_allocations;
    allocation_calls = 0;
    fail_allocation = 0;
    insertion_calls = 0;
    fail_insertion = insertion;
    int result = compact_context(&agent, 2, 512, NULL);
    fail_insertion = 0;
    char stage[32];
    snprintf(stage, sizeof stage, "final insertion %d", insertion);
    failures += expect_rollback(messages, original, before, result, live_before,
                                stage);
    test_free(before);
    cJSON_Delete(messages);
    if (live_allocations) {
      fprintf(stderr, "%s: fixture cleanup leaked %zu allocations\n",
              stage, live_allocations);
      failures++;
      live_allocations = 0;
    }
  }
  return failures;
}

static int success_test(void) {
  cJSON *messages = fixture();
  cJSON *original[6];
  remember_original(messages, original, 6);
  MotirisAgent agent = { .messages = messages };
  allocation_calls = 0;
  fail_allocation = 0;
  insertion_calls = 0;
  fail_insertion = 0;
  int result = compact_context(&agent, 2, 512, NULL);
  int failed = 0;
  if (result != 1 || cJSON_GetArraySize(messages) != 4) {
    fprintf(stderr, "success: result/count mismatch: %d/%d\n", result,
            cJSON_GetArraySize(messages));
    failed = 1;
  }
  cJSON *summary = cJSON_GetArrayItem(messages, 0);
  cJSON *ack = cJSON_GetArrayItem(messages, 1);
  const char *summary_role = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(summary, "role"));
  const char *summary_text = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(summary, "content"));
  const char *ack_role = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(ack, "role"));
  const char *ack_text = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(ack, "content"));
  if (!summary_role || strcmp(summary_role, "user") || !summary_text ||
      strlen(summary_text) >= 512 ||
      !strstr(summary_text, "Context compaction: 4 older messages") ||
      !strstr(summary_text, "[assistant tool call]") ||
      cJSON_GetArraySize(summary) != 2) {
    fprintf(stderr, "success: invalid summary exchange\n");
    failed = 1;
  }
  if (!ack_role || strcmp(ack_role, "assistant") || !ack_text ||
      strcmp(ack_text, "[compact summary accepted]") ||
      cJSON_GetArraySize(ack) != 2) {
    fprintf(stderr, "success: invalid acknowledgement\n");
    failed = 1;
  }
  if (cJSON_GetArrayItem(messages, 2) != original[4] ||
      cJSON_GetArrayItem(messages, 3) != original[5]) {
    fprintf(stderr, "success: retained message identity/order changed\n");
    failed = 1;
  }
  if (allocation_calls != 15 || insertion_calls != 2) {
    fprintf(stderr, "success: fault sweep coverage changed (%zu allocations, "
                    "%d insertions)\n", allocation_calls, insertion_calls);
    failed = 1;
  }
  cJSON_Delete(messages);
  if (live_allocations) {
    fprintf(stderr, "success: leaked %zu allocations\n", live_allocations);
    failed = 1;
    live_allocations = 0;
  }
  return failed;
}

static int no_op_test(void) {
  cJSON *messages = cJSON_Parse("[{\"role\":\"user\",\"content\":\"only\"}]");
  cJSON *original = messages->child;
  MotirisAgent agent = { .messages = messages };
  allocation_calls = 0;
  fail_allocation = 0;
  int result = compact_context(&agent, 2, 512, NULL);
  int failed = result != 0 || messages->child != original ||
               messages->child->next != NULL || allocation_calls != 0;
  if (failed) fprintf(stderr, "no-op: messages changed or allocations occurred\n");
  cJSON_Delete(messages);
  if (live_allocations) {
    fprintf(stderr, "no-op: leaked %zu allocations\n", live_allocations);
    failed = 1;
    live_allocations = 0;
  }
  return failed;
}

int main(void) {
  cJSON_Hooks hooks = { .malloc_fn = test_malloc, .free_fn = test_free };
  cJSON_InitHooks(&hooks);
  int failures = allocation_rollback_tests();
  failures += insertion_rollback_tests();
  failures += success_test();
  failures += no_op_test();
  if (failures) {
    fprintf(stderr, "context-compaction-unit: %d transaction checks failed\n",
            failures);
    return 1;
  }
  puts("context-compaction-unit: 15 allocation failures, 2 insertion failures, "
       "success and no-op passed");
  return 0;
}

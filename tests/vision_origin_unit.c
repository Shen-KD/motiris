/* Unit coverage for the exact origin parser used by the optional vision tool. */
#include "../src/tools/visiontools.c"

static int failures;

static void expect_origin(const char *name, const char *provider,
                          const char *vision, int valid, int same) {
  int actual_same = -1;
  int actual_valid = !vision_same_origin(provider, vision, &actual_same);
  if (actual_valid != valid || (valid && actual_same != same)) {
    fprintf(stderr, "vision origin case failed: %s\n", name);
    failures++;
  }
}

/* Link the real Agent API without pulling unrelated built-in tools into this
 * focused unit/integration binary. */
int motiris_register_core_tools_count(void) { return 0; }
const MotirisTool *motiris_core_tools(void) { return NULL; }
const char *motiris_tool_schema(const char *name) {
  (void)name;
  return NULL;
}

static int null_base_integration(const char *url) {
  MotirisAgent *agent = motiris_new();
  if (!agent) {
    fprintf(stderr, "null-base integration: agent allocation failed\n");
    return 1;
  }
  motiris_set_base_url(agent, NULL);
  motiris_set_api_key(agent, "agent-canary");
  setenv("MOTIRIS_VISION_BASE_URL", url, 1);
  unsetenv("MOTIRIS_VISION_API_KEY");

  char *result = vision_call("{\"path\":\"small.bin\",\"mime\":\"image/png\"}",
                             agent);
  if (!result || !strstr(result, "different origin")) {
    fprintf(stderr, "null-base inherited key was not rejected: %s\n",
            result ? result : "NULL");
    failures++;
  }
  free(result);

  setenv("MOTIRIS_VISION_API_KEY", "offline-test-key", 1);
  result = vision_call("{\"path\":\"small.bin\",\"mime\":\"image/png\"}",
                       agent);
  if (!result || !strstr(result, "small image description")) {
    fprintf(stderr, "null-base dedicated key did not work: %s\n",
            result ? result : "NULL");
    failures++;
  }
  free(result);

  /* An unrelated malformed default provider must not block an independently
   * configured vision endpoint, with either a dedicated key or no key. */
  motiris_set_base_url(agent, "http://user:pass@example.test/v1");
  setenv("MOTIRIS_VISION_API_KEY", "offline-test-key", 1);
  result = vision_call("{\"path\":\"small.bin\",\"mime\":\"image/png\"}",
                       agent);
  if (!result || !strstr(result, "small image description")) {
    fprintf(stderr, "malformed provider blocked dedicated vision key: %s\n",
            result ? result : "NULL");
    failures++;
  }
  free(result);

  motiris_set_api_key(agent, NULL);
  unsetenv("MOTIRIS_API_KEY");
  unsetenv("MOTIRIS_VISION_API_KEY");
  result = vision_call("{\"path\":\"small.bin\",\"mime\":\"image/png\"}",
                       agent);
  if (!result || !strstr(result, "small image description")) {
    fprintf(stderr, "malformed provider blocked keyless vision: %s\n",
            result ? result : "NULL");
    failures++;
  }
  free(result);
  motiris_free(agent);
  return failures != 0;
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--null-base"))
    return null_base_integration(argv[2]);
  if (argc != 1) {
    fprintf(stderr, "usage: %s [--null-base URL]\n", argv[0]);
    return 2;
  }
  expect_origin("http default port", "http://example.test/v1",
                "http://example.test:80/other", 1, 1);
  expect_origin("https default port", "https://example.test/v1",
                "https://example.test:443/other", 1, 1);
  expect_origin("case-insensitive scheme and host", "HTTP://EXAMPLE.TEST/v1",
                "http://example.test/v1", 1, 1);
  expect_origin("explicit equal port", "http://example.test:8080/v1",
                "http://example.test:8080/other", 1, 1);
  expect_origin("different scheme", "http://example.test/v1",
                "https://example.test/v1", 1, 0);
  expect_origin("different hostname", "http://example.test/v1",
                "http://other.test/v1", 1, 0);
  expect_origin("different effective port", "http://example.test:80/v1",
                "http://example.test:8080/v1", 1, 0);
  expect_origin("scheme default ports differ", "http://example.test/v1",
                "https://example.test:80/v1", 1, 0);
  expect_origin("userinfo rejected", "http://example.test/v1",
                "http://user@example.test/v1", 0, 0);
  expect_origin("provider userinfo rejected", "http://user@example.test/v1",
                "http://example.test/v1", 0, 0);
  expect_origin("missing hostname rejected", "http://example.test/v1",
                "http:///v1", 0, 0);
  expect_origin("non-numeric port rejected", "http://example.test/v1",
                "http://example.test:bad/v1", 0, 0);
  expect_origin("out-of-range port rejected", "http://example.test/v1",
                "http://example.test:65536/v1", 0, 0);
  expect_origin("non-http scheme rejected", "http://example.test/v1",
                "file://example.test/v1", 0, 0);
  expect_origin("equal IPv6 zone ID", "http://[fe80::1%25eth0]/v1",
                "http://[fe80::1%25eth0]:80/other", 1, 1);
  expect_origin("different IPv6 zone ID", "http://[fe80::1%25eth0]/v1",
                "http://[fe80::1%25eth1]/other", 1, 0);
  expect_origin("provider missing IPv6 zone ID", "http://[fe80::1]/v1",
                "http://[fe80::1%25eth0]/other", 1, 0);
  expect_origin("vision missing IPv6 zone ID", "http://[fe80::1%25eth0]/v1",
                "http://[fe80::1]/other", 1, 0);
  if (failures) return 1;
  puts("vision origin: 18 parser cases passed");
  return 0;
}

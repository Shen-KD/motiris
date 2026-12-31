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

int main(void) {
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
  if (failures) return 1;
  puts("vision origin: 14 parser cases passed");
  return 0;
}

/* Direct regressions for web_search parsing and web_fetch's URL boundary. */
#include <curl/curl.h>
#include <stdarg.h>
#undef curl_easy_setopt
#undef curl_easy_getinfo
/* Legacy option coverage intentionally uses the pre-7.85 enum values. */
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

static CURL *fake_curl_easy_init(void);
static CURLcode fake_curl_easy_setopt(CURL *c, CURLoption option, ...);
static CURLcode fake_curl_easy_perform(CURL *c);
static CURLcode fake_curl_easy_getinfo(CURL *c, CURLINFO info, ...);
static void fake_curl_easy_cleanup(CURL *c);
static const char *fake_curl_easy_strerror(CURLcode rc);

#define curl_easy_init fake_curl_easy_init
#define curl_easy_setopt fake_curl_easy_setopt
#define curl_easy_perform fake_curl_easy_perform
#define curl_easy_getinfo fake_curl_easy_getinfo
#define curl_easy_cleanup fake_curl_easy_cleanup
#define curl_easy_strerror fake_curl_easy_strerror
#include "../src/tools/webtools.c"
#undef curl_easy_init
#undef curl_easy_setopt
#undef curl_easy_perform
#undef curl_easy_getinfo
#undef curl_easy_cleanup
#undef curl_easy_strerror

#include <arpa/inet.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

/* Only parser tests are linked; registration itself is not under test. */
void motiris_register_tool(MotirisAgent *a, const MotirisTool *t) {
  (void)a;
  (void)t;
}

static void fail(const char *what, const char *input) {
  fprintf(stderr, "webtools parser: %s\ninput: %.160s\n", what, input);
  exit(1);
}

typedef struct {
  const char *url;
  const char *proxy;
  const char *protocols, *redir_protocols;
  long protocols_mask, redir_protocols_mask;
  curl_opensocket_callback open_socket;
  void *open_data;
  curl_write_callback write;
  void *write_data;
} FakeCurl;

static struct {
  FakeCurl handle;
  const char *ip, *redirect_url, *redirect_ip;
  const char *body;
  size_t body_len, chunk, offered;
  long http;
  CURLcode result;
  CURLoption legacy_fail_option;
  int legacy_options, performs, attempts, connected;
} fake;

static void fake_reset(void) {
  memset(&fake, 0, sizeof fake);
  fake.http = 200;
}

static CURL *fake_curl_easy_init(void) {
  return (CURL *)&fake.handle;
}

static CURLcode fake_curl_easy_setopt(CURL *c, CURLoption option, ...) {
  FakeCurl *f = (FakeCurl *)c;
  va_list ap;
  va_start(ap, option);
  switch (option) {
  case CURLOPT_URL: f->url = va_arg(ap, const char *); break;
  case CURLOPT_PROXY: f->proxy = va_arg(ap, const char *); break;
  case CURLOPT_PROTOCOLS_STR:
    if (fake.legacy_options) {
      (void)va_arg(ap, const char *);
      va_end(ap);
      return CURLE_UNKNOWN_OPTION;
    }
    f->protocols = va_arg(ap, const char *); break;
  case CURLOPT_REDIR_PROTOCOLS_STR:
    if (fake.legacy_options) {
      (void)va_arg(ap, const char *);
      va_end(ap);
      return CURLE_UNKNOWN_OPTION;
    }
    f->redir_protocols = va_arg(ap, const char *); break;
  case CURLOPT_PROTOCOLS:
    f->protocols_mask = va_arg(ap, long);
    if (option == fake.legacy_fail_option) {
      va_end(ap);
      return CURLE_UNKNOWN_OPTION;
    }
    break;
  case CURLOPT_REDIR_PROTOCOLS:
    f->redir_protocols_mask = va_arg(ap, long);
    if (option == fake.legacy_fail_option) {
      va_end(ap);
      return CURLE_UNKNOWN_OPTION;
    }
    break;
  case CURLOPT_OPENSOCKETFUNCTION:
    f->open_socket = va_arg(ap, curl_opensocket_callback); break;
  case CURLOPT_OPENSOCKETDATA: f->open_data = va_arg(ap, void *); break;
  case CURLOPT_WRITEFUNCTION: f->write = va_arg(ap, curl_write_callback); break;
  case CURLOPT_WRITEDATA: f->write_data = va_arg(ap, void *); break;
  case CURLOPT_FOLLOWLOCATION:
  case CURLOPT_TIMEOUT:
  case CURLOPT_MAXREDIRS: (void)va_arg(ap, long); break;
  default: (void)va_arg(ap, void *); break;
  }
  va_end(ap);
  return CURLE_OK;
}

static int fake_scheme_allowed(const char *url, const char *protocols,
                               long protocols_mask) {
  int http = !strncasecmp(url, "http://", 7);
  int https = !strncasecmp(url, "https://", 8);
  if (protocols)
    return !strcmp(protocols, "http,https") && (http || https);
  if (protocols_mask)
    return protocols_mask == (CURLPROTO_HTTP | CURLPROTO_HTTPS) &&
           (http || https);
  return 1;
}

static CURLcode fake_connect(const char *ip) {
  fake.attempts++;
  if (!fake.handle.open_socket) {
    fake.connected++;
    return CURLE_OK;
  }

  union {
    struct curl_sockaddr base;
    struct {
      int family, socktype, protocol;
      unsigned int addrlen;
      struct sockaddr_storage addr;
    } full;
  } address;
  memset(&address, 0, sizeof address);
  address.full.socktype = SOCK_STREAM;
  if (strchr(ip, ':')) {
    struct sockaddr_in6 *sin = (struct sockaddr_in6 *)&address.full.addr;
    address.full.family = AF_INET6;
    address.full.addrlen = sizeof *sin;
    sin->sin6_family = AF_INET6;
    if (inet_pton(AF_INET6, ip, &sin->sin6_addr) != 1)
      return CURLE_COULDNT_CONNECT;
  } else {
    struct sockaddr_in *sin = (struct sockaddr_in *)&address.full.addr;
    address.full.family = AF_INET;
    address.full.addrlen = sizeof *sin;
    sin->sin_family = AF_INET;
    if (inet_pton(AF_INET, ip, &sin->sin_addr) != 1)
      return CURLE_COULDNT_CONNECT;
  }
  curl_socket_t fd = fake.handle.open_socket(
      fake.handle.open_data, CURLSOCKTYPE_IPCXN, &address.base);
  if (fd == CURL_SOCKET_BAD) return CURLE_COULDNT_CONNECT;
  fake.connected++;
  close(fd);
  return CURLE_OK;
}

static CURLcode fake_write_body(FakeCurl *f) {
  char generated[16384];
  memset(generated, 'A', sizeof generated);
  size_t chunk = fake.chunk ? fake.chunk : 16384;
  while (fake.offered < fake.body_len) {
    size_t left = fake.body_len - fake.offered;
    size_t n = left < chunk ? left : chunk;
    const char *p = fake.body ? fake.body + fake.offered : generated;
    if (!fake.body && n > sizeof generated) n = sizeof generated;
    fake.offered += n;
    if (f->write((char *)p, 1, n, f->write_data) != n)
      return CURLE_WRITE_ERROR;
  }
  return fake.result;
}

static CURLcode fake_curl_easy_perform(CURL *c) {
  FakeCurl *f = (FakeCurl *)c;
  fake.performs++;
  if (!f->proxy || *f->proxy) return CURLE_COULDNT_CONNECT;
  if (!fake_scheme_allowed(f->url, f->protocols, f->protocols_mask))
    return CURLE_UNSUPPORTED_PROTOCOL;
  CURLcode rc = fake_connect(fake.ip);
  if (rc != CURLE_OK) return rc;
  if (fake.redirect_url) {
    if (!fake_scheme_allowed(fake.redirect_url, f->redir_protocols,
                             f->redir_protocols_mask))
      return CURLE_UNSUPPORTED_PROTOCOL;
    rc = fake_connect(fake.redirect_ip);
    if (rc != CURLE_OK) return rc;
  }
  return fake_write_body(f);
}

static CURLcode fake_curl_easy_getinfo(CURL *c, CURLINFO info, ...) {
  (void)c;
  va_list ap;
  va_start(ap, info);
  if (info == CURLINFO_RESPONSE_CODE) *va_arg(ap, long *) = fake.http;
  va_end(ap);
  return CURLE_OK;
}

static void fake_curl_easy_cleanup(CURL *c) { (void)c; }
static const char *fake_curl_easy_strerror(CURLcode rc) {
  (void)rc;
  return "fake curl error";
}

static void expect_url_rejected(const char *url, const char *ip,
                                int expect_perform) {
  fake_reset();
  fake.ip = ip;
  char err[256];
  int truncated;
  char *out = get_url(url, err, sizeof err, &truncated);
  if (out) fail("forbidden URL returned content", ip);
  if (fake.performs != expect_perform) fail("unexpected URL request count", ip);
  if (fake.connected) fail("forbidden address obtained a socket", ip);
}

static void expect_public_url(const char *url, const char *ip) {
  fake_reset();
  fake.ip = ip;
  char err[256];
  int truncated;
  char *out = get_url(url, err, sizeof err, &truncated);
  if (!out) fail(err, url);
  if (fake.connected != 1 || truncated || *out)
    fail("public test substitute did not return an empty success", url);
  free(out);
}

static void test_legacy_protocol_options(void) {
  static const CURLoption failures[] = {
    CURLOPT_PROTOCOLS, CURLOPT_REDIR_PROTOCOLS
  };
  char err[256];
  int truncated;
  char *out;

  for (size_t i = 0; i < sizeof failures / sizeof failures[0]; i++) {
    fake_reset();
    fake.legacy_options = 1;
    fake.legacy_fail_option = failures[i];
    fake.ip = "93.184.216.34";
    out = get_url("http://public.test/", err, sizeof err, &truncated);
    if (out || fake.performs || strcmp(err, "URL security policy unavailable"))
      fail("legacy protocol option failure did not close the request", err);
  }
  puts("webtools URL policy: legacy option failures fail closed");

  fake_reset();
  fake.legacy_options = 1;
  fake.ip = "93.184.216.34";
  out = get_url("http://public.test/", err, sizeof err, &truncated);
  if (!out) fail(err, "legacy protocol fallback");
  if (fake.handle.protocols || fake.handle.redir_protocols ||
      fake.handle.protocols_mask != (CURLPROTO_HTTP | CURLPROTO_HTTPS) ||
      fake.handle.redir_protocols_mask != (CURLPROTO_HTTP | CURLPROTO_HTTPS))
    fail("legacy protocol masks are not HTTP/HTTPS only", err);
  free(out);

  fake_reset();
  fake.legacy_options = 1;
  fake.ip = "93.184.216.34";
  fake.redirect_url = "file:///tmp/motiris-canary";
  fake.redirect_ip = "93.184.216.34";
  out = get_url("http://public.test/redirect", err, sizeof err, &truncated);
  if (out || fake.connected != 1 || fake.attempts != 1)
    fail("legacy redirect protocol mask allowed a local scheme", err);
  free(out);
  puts("webtools URL policy: legacy protocol fallback and redirect ok");
}

static void test_url_policy(void) {
  static const char *const schemes[] = {
    "file:///tmp/motiris-canary", "ftp://example.test/canary",
    "gopher://example.test/canary"
  };
  for (size_t i = 0; i < sizeof schemes / sizeof schemes[0]; i++)
    expect_url_rejected(schemes[i], "93.184.216.34", 0);

  static const char *const denied[] = {
    "0.0.0.0", "10.0.0.1", "100.64.0.1", "127.0.0.1",
    "169.254.169.254", "172.16.0.1", "192.0.0.1", "192.0.2.1",
    "192.168.1.1", "198.18.0.1", "198.51.100.1", "203.0.113.1",
    "224.0.0.1", "255.255.255.255", "::", "::1", "::ffff:127.0.0.1",
    "fc00::1", "fd00:ec2::254", "fe80::1", "ff02::1",
    "2001:4::1", "2001:db8::1", "2002:7f00:1::1", "3fff::1"
  };
  for (size_t i = 0; i < sizeof denied / sizeof denied[0]; i++)
    expect_url_rejected("http://target.test/", denied[i], 1);

  expect_public_url("http://public.test/", "93.184.216.34");
  expect_public_url("https://public.test/", "2606:4700:4700::1111");

  fake_reset();
  fake.ip = "93.184.216.34";
  fake.redirect_url = "http://metadata.test/";
  fake.redirect_ip = "169.254.169.254";
  char err[256];
  int truncated;
  char *out = get_url("http://public.test/redirect", err, sizeof err, &truncated);
  if (out || fake.connected != 1 || fake.attempts != 2)
    fail("redirect to a private address was not rejected", err);
  free(out);

  fake_reset();
  fake.ip = "93.184.216.34";
  fake.redirect_url = "file:///tmp/motiris-canary";
  fake.redirect_ip = "93.184.216.34";
  out = get_url("http://public.test/redirect", err, sizeof err, &truncated);
  if (out || fake.connected != 1 || fake.attempts != 1)
    fail("redirect to a local scheme was not rejected", err);
  free(out);
  puts("webtools URL policy: schemes, DNS addresses and redirects ok");
}

static void expect_body_case(size_t len, size_t chunk, int redirect) {
  fake_reset();
  fake.ip = "93.184.216.34";
  fake.body_len = len;
  fake.chunk = chunk;
  if (redirect) {
    fake.redirect_url = "https://download.test/large";
    fake.redirect_ip = "2606:4700:4700::1111";
  }
  char err[256];
  int truncated;
  char *out = get_url("http://public.test/bytes", err, sizeof err, &truncated);
  if (!out) fail(err, "bounded response");
  size_t expected = len < FETCH_CAP ? len : FETCH_CAP;
  if (strlen(out) != expected || truncated != (len > FETCH_CAP))
    fail("response text/truncated boundary mismatch", "bounded response");
  if (len <= FETCH_CAP && fake.offered != len)
    fail("small response was not consumed exactly", "bounded response");
  if (len > FETCH_CAP && fake.offered > FETCH_CAP + chunk)
    fail("response continued past the bounded callback abort", "4 MiB stream");
  free(out);
}

static void expect_fetch_error(size_t len, long http, CURLcode result) {
  fake_reset();
  fake.ip = "93.184.216.34";
  fake.body_len = len;
  fake.chunk = 8192;
  fake.http = http;
  fake.result = result;
  char err[256];
  int truncated;
  char *out = get_url("http://public.test/error", err, sizeof err, &truncated);
  if (out) fail("network/HTTP error was reported as success", err);
}

static void test_download_cap(void) {
  static const size_t cases[][2] = {
    {FETCH_CAP - 1, 4096}, {FETCH_CAP, 16384}, {FETCH_CAP + 1, 8192},
    {FETCH_CAP + 1, FETCH_CAP + 1}, {131072, 32768},
    {4 * 1024 * 1024, 65536}, {4 * 1024 * 1024, 16384}
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    expect_body_case(cases[i][0], cases[i][1], 0);
  expect_body_case(FETCH_CAP + 32768, 8192, 1);

  static const char html[] = "<html><body><h1>Hi there</h1>"
                             " web ok</body></html>";
  fake_reset();
  fake.ip = "93.184.216.34";
  fake.body = html;
  fake.body_len = sizeof html - 1;
  fake.chunk = 5;
  char err[256];
  int truncated;
  char *out = get_url("http://public.test/html", err, sizeof err, &truncated);
  if (!out) fail(err, html);
  strip_html(out);
  if (strcmp(out, "Hi there web ok") || truncated)
    fail("HTML stripping regressed", out);
  free(out);
  puts("webtools download cap: cap-1/cap/cap+1, chunks, 4 MiB and redirect ok");
}

static void test_curl_error_precedence(void) {
  fake_reset();
  fake.ip = "not-an-ip";
  fake.http = 0;
  char err[256];
  int truncated;
  char *out = get_url("http://public.test/unreachable", err, sizeof err,
                      &truncated);
  if (out || strncmp(err, "curl:", 5) || strstr(err, "http status 0"))
    fail("connection failure was reported as HTTP status 0", err);
  puts("webtools download cap: connection failure precedes HTTP status");
}

static void test_fetch_errors(void) {
  test_curl_error_precedence();
  expect_fetch_error(100, 200, CURLE_RECV_ERROR);
  expect_fetch_error(0, 200, CURLE_WRITE_ERROR);
  expect_fetch_error(FETCH_CAP, 200, CURLE_WRITE_ERROR);
  expect_fetch_error(FETCH_CAP + 1, 503, CURLE_OK);
  puts("webtools download cap: non-callback errors remain failures");
}

/* Use an exact heap allocation so ASAN can detect reads beyond the response. */
static cJSON *parse_n(const char *html, size_t len, int *count) {
  char *owned = malloc(len + 1);
  if (!owned) exit(2);
  memcpy(owned, html, len);
  owned[len] = '\0';

  cJSON *out = cJSON_CreateArray();
  if (!out) exit(2);
  *count = 0;
  parse_ddg(owned, out, count);
  free(owned);
  if (*count != cJSON_GetArraySize(out))
    fail("count does not match result array", html);
  return out;
}

static void expect_invalid(const char *html) {
  int count;
  cJSON *out = parse_n(html, strlen(html), &count);
  if (count != 0) fail("malformed candidate was not skipped", html);
  cJSON_Delete(out);
}

static void expect_one(const char *html, const char *url, const char *title) {
  int count;
  cJSON *out = parse_n(html, strlen(html), &count);
  if (count != 1) fail("expected exactly one valid result", html);
  cJSON *item = cJSON_GetArrayItem(out, 0);
  const char *actual_url = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(item, "url"));
  const char *actual_title = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(item, "title"));
  if (!actual_url || strcmp(actual_url, url) != 0)
    fail("URL mismatch", html);
  if (!actual_title || strcmp(actual_title, title) != 0)
    fail("title mismatch", html);
  cJSON_Delete(out);
}

static void test_malformed(void) {
  static const char *const bad[] = {
    "rel=\"nofollow\"",
    "<a rel=\"nofollow\" href=",
    "<a rel=\"nofollow\" href=\"unterminated",
    "<a rel=\"nofollow\" href=\"https://example.test\"",
    "<a rel=\"nofollow\" href=\"https://example.test\">title",
    "<a rel=\"nofollow\" href=\"https://example.test\">title</a",
    "<a rel=\"nofollow\" other=\"unterminated",
  };
  static const char valid[] =
      "<a rel=\"nofollow\" href=\"https://example.test/recovered\">"
      "Recovered result</a>";
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    expect_invalid(bad[i]);
    char combined[512];
    int n = snprintf(combined, sizeof combined, "%s%s", bad[i], valid);
    if (n < 0 || (size_t)n >= sizeof combined) exit(2);
    expect_one(combined, "https://example.test/recovered", "Recovered result");
  }
}

static void test_every_truncation(void) {
  static const char valid[] =
      "<a rel=\"nofollow\" href=\"https://example.test/result\">"
      "Complete title</a>";
  static const char recovered[] =
      "<a rel=\"nofollow\" href=\"https://example.test/recovered\">"
      "Recovered result</a>";
  const size_t len = strlen(valid);
  for (size_t n = 0; n <= len; n++) {
    int count;
    cJSON *out = parse_n(valid, n, &count);
    int expected = n == len ? 1 : 0;
    if (count != expected) fail("unexpected result for truncated prefix", valid);
    cJSON_Delete(out);

    if (n < len) {
      char combined[512];
      int written = snprintf(combined, sizeof combined, "%.*s%s",
                             (int)n, valid, recovered);
      if (written < 0 || (size_t)written >= sizeof combined) exit(2);
      expect_one(combined, "https://example.test/recovered",
                 "Recovered result");
    }
  }
}

static void test_many_malformed(void) {
  char html[65536];
  size_t used = 0;
  for (int i = 0; i < 1000; i++) {
    int n = snprintf(html + used, sizeof html - used,
                     "<a rel=\"nofollow\">");
    if (n < 0 || (size_t)n >= sizeof html - used) exit(2);
    used += (size_t)n;
  }
  int n = snprintf(html + used, sizeof html - used,
      "<a rel=\"nofollow\" href=\"https://example.test/last\">Last</a>");
  if (n < 0 || (size_t)n >= sizeof html - used) exit(2);
  expect_one(html, "https://example.test/last", "Last");
}

static void test_long_fields(void) {
  static const size_t lengths[] = {511, 512, 513, 4096};
  char title[241];
  memset(title, 'T', 240);
  title[240] = '\0';

  for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
    size_t n = lengths[i];
    size_t html_len = n + sizeof title + 128;
    char *html = malloc(html_len);
    char *url = malloc(n + 1);
    if (!html || !url) exit(2);
    memset(url, 'u', n);
    url[n] = '\0';
    int written = snprintf(html, html_len,
        "<a rel=\"nofollow\" href=\"%s\">%s</a>", url, title);
    if (written < 0 || (size_t)written >= html_len) exit(2);

    size_t kept_url = n < 511 ? n : 511;
    url[kept_url] = '\0';
    title[200] = '\0';
    expect_one(html, url, title);
    title[200] = 'T';
    free(url);
    free(html);
  }
}

static void test_result_cap(void) {
  char html[4096];
  size_t used = 0;
  for (int i = 0; i < 12; i++) {
    int n = snprintf(html + used, sizeof html - used,
        "<a rel=\"nofollow\" href=\"https://example.test/%d\">r%d</a>", i, i);
    if (n < 0 || (size_t)n >= sizeof html - used) exit(2);
    used += (size_t)n;
  }
  int count;
  cJSON *out = parse_n(html, used, &count);
  if (count != 10) fail("ten-result cap changed", html);
  cJSON_Delete(out);
}

static unsigned fuzz_state = 0x50da7a11u;

static unsigned fuzz_next(void) {
  unsigned x = fuzz_state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  fuzz_state = x;
  return x;
}

static void test_random_malformed(void) {
  static const char alphabet[] =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
      " <>/=\".-_:\t\n";
  char input[257];
  for (int i = 0; i < 1000; i++) {
    size_t len = fuzz_next() % sizeof input;
    for (size_t j = 0; j < len; j++)
      input[j] = alphabet[fuzz_next() % (sizeof alphabet - 1)];
    input[len] = '\0';
    int count;
    cJSON *out = parse_n(input, len, &count);
    if (count < 0 || count > 10) fail("random result count escaped cap", input);
    cJSON_Delete(out);
  }
}

int main(void) {
  test_legacy_protocol_options();
  test_url_policy();
  test_download_cap();
  test_fetch_errors();
  test_malformed();
  test_every_truncation();
  expect_one("<a rel=\"nofollow\" href=\"https://example.test/ok\">"
             "Normal result</a>", "https://example.test/ok", "Normal result");
  expect_one("<a rel=\"nofollow\" href=\"https://example.test/marker\">"
             "Literal rel=\"nofollow\" text</a>",
             "https://example.test/marker", "Literal rel=\"nofollow\" text");
  test_many_malformed();
  test_long_fields();
  test_result_cap();
  test_random_malformed();
  puts("webtools parser: malformed, truncation, fuzz, boundary and normal rows ok");
  return 0;
}

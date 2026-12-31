/* webtools.c - web_fetch / web_search tools (issue #5).
 *
 * web_fetch: GET a URL via libcurl, strip HTML tags/scripts, return
 * plain text (capped). web_search: query DuckDuckGo lite (no API key)
 * and return result titles/links/text snippets. Both stay JSON-shaped
 * for the model and are offline-testable against the mock server.
 */
#include "motiris.h"

#include <curl/curl.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

#define FETCH_CAP (64 * 1024)

static char *err_json(const char *msg) {
  cJSON *e = cJSON_CreateObject();
  cJSON_AddStringToObject(e, "error", msg);
  char *s = cJSON_PrintUnformatted(e);
  cJSON_Delete(e);
  return s;
}

static int http_url(const char *url) {
  const char *host;
  if (!strncasecmp(url, "http://", 7)) host = url + 7;
  else if (!strncasecmp(url, "https://", 8)) host = url + 8;
  else return 0;
  return *host != '\0';
}

static int forbidden_v4(uint32_t v) {
  unsigned a = v >> 24, b = (v >> 16) & 255, c = (v >> 8) & 255;
  return a == 0 || a == 10 || a == 127 || a >= 224 ||
         (a == 100 && b >= 64 && b <= 127) ||
         (a == 169 && b == 254) ||
         (a == 172 && b >= 16 && b <= 31) ||
         (a == 192 && b == 0 && (c == 0 || c == 2)) ||
         (a == 192 && b == 88 && c == 99) || (a == 192 && b == 168) ||
         (a == 198 && (b == 18 || b == 19)) ||
         (a == 198 && b == 51 && c == 100) ||
         (a == 203 && b == 0 && c == 113);
}

static int forbidden_v6(const struct in6_addr *addr) {
  const unsigned char *s = addr->s6_addr;
  if (IN6_IS_ADDR_V4MAPPED(addr)) {
    uint32_t v = ((uint32_t)s[12] << 24) | ((uint32_t)s[13] << 16) |
                 ((uint32_t)s[14] << 8) | s[15];
    return forbidden_v4(v);
  }
  /* Fail closed outside global unicast, including local, mapped-compatible,
   * NAT64, multicast, unspecified and reserved destinations. */
  if ((s[0] & 0xe0) != 0x20) return 1;
  if (s[0] == 0x20 && s[1] == 0x02) return 1; /* 6to4 embeds IPv4. */
  if (s[0] == 0x3f && s[1] == 0xfe) return 1;  /* deprecated 6bone. */
  if (s[0] == 0x3f && s[1] == 0xff && (s[2] & 0xf0) == 0)
    return 1;                                    /* 3fff::/20 documentation. */
  /* 2001::/23 is not globally reachable by default (IETF special-use
   * assignments, including Teredo, ORCHID and benchmarking). */
  if (s[0] == 0x20 && s[1] == 0x01 && (s[2] & 0xfe) == 0) return 1;
  if (s[0] == 0x20 && s[1] == 0x01 && s[2] == 0x0d && s[3] == 0xb8)
    return 1; /* 2001:db8::/32 documentation. */
  return 0;
}

static curl_socket_t open_web_socket(void *ud, curlsocktype purpose,
                                     struct curl_sockaddr *address) {
  int *denied = ud;
  int forbidden = 1;
  if (purpose == CURLSOCKTYPE_IPCXN && address) {
    if (address->family == AF_INET && address->addrlen >= sizeof(struct sockaddr_in)) {
      const struct sockaddr_in *sin = (const struct sockaddr_in *)&address->addr;
      forbidden = forbidden_v4(ntohl(sin->sin_addr.s_addr));
    } else if (address->family == AF_INET6 &&
               address->addrlen >= sizeof(struct sockaddr_in6)) {
      const struct sockaddr_in6 *sin = (const struct sockaddr_in6 *)&address->addr;
      forbidden = forbidden_v6(&sin->sin6_addr);
    }
  }
  if (forbidden) {
    *denied = 1;
    return CURL_SOCKET_BAD;
  }
  return socket(address->family, address->socktype, address->protocol);
}

/* strip <script>..</script>, <style>..</style> and remaining tags */
static void strip_html(char *s) {
  char *src = s, *dst = s;
  int skip_deep = 0;
  while (*src) {
    if (!skip_deep && !strncmp(src, "<script", 7)) { skip_deep = 4; }
    if (!skip_deep && !strncmp(src, "<style", 6)) skip_deep = 4;
    if (*src == '<') {
      char *gt = strchr(src, '>');
      const char *low = src + 1;
      if (skip_deep) {
        if (!strncmp(src + 1, "/script", 7) || !strncmp(src + 1, "/style", 6))
          skip_deep = 0;
        if (gt) src = gt + 1;
        else break;
        continue;
      }
      if (gt && (*low == '/' || *low == '!' ||
                 (*low >= 'a' && *low <= 'z') ||
                 (*low >= 'A' && *low <= 'Z'))) {
        src = gt + 1;
        continue;
      }
    }
    *dst++ = *src++;
  }
  *dst = '\0';
  /* collapse whitespace runs */
  char *w = s, *r = s;
  int prev_space = 0;
  while (*r) {
    if (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r') {
      if (!prev_space) *w++ = ' ';
      prev_space = 1;
    } else {
      *w++ = *r;
      prev_space = 0;
    }
    r++;
  }
  *w = '\0';
  /* trim leading space */
  char *t = s;
  while (*t == ' ') t++;
  if (t != s) memmove(s, t, strlen(t) + 1);
}

typedef struct {
  char *data;
  size_t len, cap;
  int truncated, overflow, oom;
} WBuf;

static size_t wbuf_cb(char *p, size_t sz, size_t nm, void *ud) {
  WBuf *b = ud;
  if (sz && nm > SIZE_MAX / sz) { b->overflow = 1; return 0; }
  size_t n = sz * nm;
  size_t available = FETCH_CAP - b->len;
  size_t keep = n < available ? n : available;
  if (n > available) b->truncated = 1;

  if (keep) {
    /* keep <= FETCH_CAP - len, so need <= FETCH_CAP + 1 cannot overflow. */
    size_t need = b->len + keep + 1;
    if (need > b->cap) {
      size_t cap = b->cap ? b->cap : 16384;
      while (cap < need)
        cap = cap > FETCH_CAP / 2 ? FETCH_CAP + 1 : cap * 2;
      char *tmp = realloc(b->data, cap);
      if (!tmp) { b->oom = 1; return 0; }
      b->data = tmp;
      b->cap = cap;
    }
    memcpy(b->data + b->len, p, keep);
    b->len += keep;
    b->data[b->len] = '\0';
  }

  /* A short write aborts the transfer instead of draining discarded bytes. */
  return b->truncated ? keep : n;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
static CURLcode set_protocol_policy(CURL *c, CURLoption option,
                                    CURLoption legacy_option) {
  CURLcode rc = curl_easy_setopt(c, option, "http,https");
  if (rc == CURLE_UNKNOWN_OPTION)
    rc = curl_easy_setopt(c, legacy_option, CURLPROTO_HTTP | CURLPROTO_HTTPS);
  return rc;
}

static int set_protocol_policies(CURL *c) {
  return (set_protocol_policy(c, CURLOPT_PROTOCOLS_STR,
                              CURLOPT_PROTOCOLS) == CURLE_OK) &&
         (set_protocol_policy(c, CURLOPT_REDIR_PROTOCOLS_STR,
                              CURLOPT_REDIR_PROTOCOLS) == CURLE_OK);
}
#pragma GCC diagnostic pop

static char *get_url(const char *url, char *errb, size_t errn,
                     int *truncated) {
  *truncated = 0;
  if (!http_url(url)) {
    snprintf(errb, errn, "only non-empty http/https URLs are allowed");
    return NULL;
  }
  CURL *c = curl_easy_init();
  if (!c) { snprintf(errb, errn, "curl init failed"); return NULL; }

  WBuf b = {0};
  int denied = 0;
  int policy_ok = curl_easy_setopt(c, CURLOPT_PROXY, "") == CURLE_OK;
  policy_ok &= set_protocol_policies(c);
  policy_ok &= curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, open_web_socket) == CURLE_OK;
  policy_ok &= curl_easy_setopt(c, CURLOPT_OPENSOCKETDATA, &denied) == CURLE_OK;
  if (!policy_ok) {
    snprintf(errb, errn, "URL security policy unavailable");
    curl_easy_cleanup(c);
    return NULL;
  }
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "motiris/0.1");
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wbuf_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);

  CURLcode rc = curl_easy_perform(c);
  long http = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
  curl_easy_cleanup(c);

  if (b.overflow) {
    snprintf(errb, errn, "response size overflow");
    free(b.data);
    return NULL;
  }
  if (b.oom) {
    snprintf(errb, errn, "response buffer allocation failed");
    free(b.data);
    return NULL;
  }
  if (denied) {
    snprintf(errb, errn, "URL target address is not publicly routable");
    free(b.data);
    return NULL;
  }
  if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && b.truncated)) {
    snprintf(errb, errn, "curl: %s", curl_easy_strerror(rc));
    free(b.data);
    return NULL;
  }
  if (http != 200) {
    snprintf(errb, errn, "http status %ld", http);
    free(b.data);
    return NULL;
  }
  if (!b.data) {
    b.data = malloc(1);
    if (!b.data) {
      snprintf(errb, errn, "response buffer allocation failed");
      return NULL;
    }
    b.data[0] = '\0';
  }
  *truncated = b.truncated;
  return b.data;
}

/* ---------------- web_fetch ---------------- */
static char *web_fetch_call(const char *args_json, void *ud) {
  (void)ud;
  cJSON *args = cJSON_Parse(args_json);
  if (!args) return err_json("cannot parse arguments");
  const char *url = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(args, "url"));
  if (!url || !*url) { cJSON_Delete(args); return err_json("url required"); }

  char errb[256];
  int truncated;
  char *raw = get_url(url, errb, sizeof errb, &truncated);
  if (!raw) { cJSON_Delete(args); return err_json(errb); }

  strip_html(raw);
  cJSON *r = cJSON_CreateObject();
  cJSON_AddStringToObject(r, "url", url);
  cJSON_AddStringToObject(r, "text", raw);
  cJSON_AddBoolToObject(r, "truncated", truncated);
  free(raw);
  cJSON_Delete(args);
  char *s = cJSON_PrintUnformatted(r);
  cJSON_Delete(r);
  return s;
}

/* ---------------- web_search (DuckDuckGo lite, keyless) ---------------- */
static const char *DDG = "https://lite.duckduckgo.com/lite/?q=";

static void urlencode(char *out, size_t outn, const char *in) {
  static const char hex[] = "0123456789ABCDEF";
  size_t j = 0;
  for (const unsigned char *c = (const unsigned char *)in;
       *c && j + 4 < outn; c++) {
    if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
        (*c >= '0' && *c <= '9') || *c == '-' || *c == '_' || *c == '.') {
      out[j++] = (char)*c;
    } else {
      out[j++] = '%';
      out[j++] = hex[*c >> 4];
      out[j++] = hex[*c & 15];
    }
  }
  out[j] = '\0';
}

/* crude but effective: grab <a rel="nofollow" href="...">title</a> rows */
static const char ddg_rel[] = "rel=\"nofollow\"";

static const char *find_ddg_candidate(const char *p) {
  const char *anchor = NULL;
  for (; *p; p++) {
    if (*p == '>') {
      anchor = NULL;
      continue;
    }
    if (*p == '<') {
      anchor = NULL;
      if (p[1] == 'a') {
        unsigned char after = (unsigned char)p[2];
        if (after == ' ' || after == '\t' || after == '\r' ||
            after == '\n' || after == '>')
          anchor = p;
      }
    }
    if (anchor && !strncmp(p, ddg_rel, sizeof ddg_rel - 1)) return anchor;
  }
  return NULL;
}

static const char *find_ddg_bytes(const char *p, const char *end,
                                  const char *needle, size_t n) {
  while (p < end && (size_t)(end - p) >= n) {
    if (*p == *needle && !memcmp(p, needle, n)) return p;
    p++;
  }
  return NULL;
}

static void parse_ddg(const char *html, cJSON *out, int *count) {
  const char *end = html + strlen(html);
  const char *p = html;
  while (*p && *count < 10) {
    const char *candidate = find_ddg_candidate(p);
    if (!candidate) break;

    /* Only a real row start bounds a bad row, not marker-like title text. */
    const char *next = find_ddg_candidate(candidate + 2);
    const char *limit = next ? next : end;
    p = candidate + 2;
    const char *rel = find_ddg_bytes(candidate + 2, limit,
                                     ddg_rel, sizeof ddg_rel - 1);
    if (!rel) continue;
    const char *href = find_ddg_bytes(rel + sizeof ddg_rel - 1, limit,
                                      "href=\"", sizeof "href=\"" - 1);
    if (!href) continue;
    href += 5; /* opening quote */
    const char *href_end = memchr(href + 1, '"', (size_t)(limit - href - 1));
    if (!href_end) continue;
    const char *tag_end = memchr(href_end + 1, '>',
                                 (size_t)(limit - href_end - 1));
    if (!tag_end) continue;
    const char *title = tag_end + 1;
    const char *title_end = find_ddg_bytes(title, limit, "</a>", 4);
    if (!title_end) continue;

    char link[512];
    size_t n = (size_t)(href_end - href - 1);
    if (n >= sizeof link) n = sizeof link - 1;
    memcpy(link, href + 1, n);
    link[n] = '\0';

    size_t tl = (size_t)(title_end - title);
    if (tl > 200) tl = 200;
    char title_text[256];
    memcpy(title_text, title, tl);
    title_text[tl] = '\0';
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "title", title_text);
    cJSON_AddStringToObject(m, "url", link);
    cJSON_AddItemToArray(out, m);
    (*count)++;
    p = title_end + 4;
  }
}

static char *web_search_call(const char *args_json, void *ud) {
  (void)ud;
  cJSON *args = cJSON_Parse(args_json);
  if (!args) return err_json("cannot parse arguments");
  const char *q = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(args, "query"));
  if (!q || !*q) { cJSON_Delete(args); return err_json("query required"); }

  char enc[512];
  urlencode(enc, sizeof enc, q);
  char url[1024];
  snprintf(url, sizeof url, "%s%s", DDG, enc);

  char errb[256];
  int truncated;
  char *html = get_url(url, errb, sizeof errb, &truncated);
  cJSON_Delete(args);
  if (!html) return err_json(errb);

  cJSON *results = cJSON_CreateArray();
  int count = 0;
  parse_ddg(html, results, &count);
  free(html);

  cJSON *r = cJSON_CreateObject();
  cJSON_AddItemToObject(r, "results", results);
  cJSON_AddNumberToObject(r, "count", (double)count);
  cJSON_AddBoolToObject(r, "truncated", truncated);
  char *s = cJSON_PrintUnformatted(r);
  cJSON_Delete(r);
  return s;
}

/* ---------------- registration ---------------- */
static const MotirisTool web_tools[] = {
  { "web_fetch",
    "Fetch a URL and return its text content (HTML stripped).",
    "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},"
    "\"required\":[\"url\"]}",
    web_fetch_call, NULL },
  { "web_search",
    "Search the web (DuckDuckGo, no key) and return result titles+links.",
    "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},"
    "\"required\":[\"query\"]}",
    web_search_call, NULL },
};

void motiris_register_web_tools(MotirisAgent *a) {
  for (size_t i = 0; i < sizeof web_tools / sizeof web_tools[0]; i++)
    motiris_register_tool(a, &web_tools[i]);
}

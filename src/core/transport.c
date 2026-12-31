/* transport.c - send a chat request, get the raw response body.
 *
 * Backends:
 *   libcurl - built-in C library backend (default). No child process:
 *             curl handles HTTPS/TLS inside the agent, tied to the
 *             libcurl shared library at runtime.
 *   curl    - fallback: spawn the system `curl` binary (for hosts
 *             without the libcurl dev headers at build time).
 *   echo    - no network. Returns a canned OpenAI-style response that
 *             exercises the tool-calling loop (smoke tests, dry runs).
 *
 * Default backend is "auto": use libcurl when available, else spawn.
 */
#include "motiris.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef MOTIRIS_NO_FILESYSTEM
#include <curl/curl.h>
#include <unistd.h>
#include <sys/wait.h>
#include <poll.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#endif

typedef struct {
  MotirisCancelCallback *cb;
  void *ud;
} CancelCtx;

typedef struct {
  char *data;
  size_t len, cap, limit;
  CancelCtx *cancel;
  int failed;                 /* 1 = configured limit, 2 = allocation */
} Buf;

static int cancel_requested(const CancelCtx *cancel) {
  return cancel && cancel->cb && cancel->cb(cancel->ud);
}

#ifndef MOTIRIS_NO_FILESYSTEM

#define RESPONSE_MAX_BYTES (16u * 1024u * 1024u)
#define MODELS_RESPONSE_MAX_BYTES (1024u * 1024u)
#define STREAM_MAX_TOOL_CALLS 256
#define STREAM_WIRE_OVERHEAD 4u

/* One configurable ceiling applies independently to each receive/aggregate
 * buffer. It is an allocation ceiling, never a preallocation. */
static size_t response_limit(void) {
  const char *s = getenv("MOTIRIS_RESPONSE_MAX_BYTES");
  if (!s || !*s) return RESPONSE_MAX_BYTES;
  char *end = NULL;
  unsigned long value = strtoul(s, &end, 10);
  if (!end || *end || end == s || !value || value > RESPONSE_MAX_BYTES)
    return RESPONSE_MAX_BYTES; /* validated and reported by motiris_new */
  return (size_t)value;
}

static const char *buffer_error(int failed) {
  if (failed == 1) return "response limit exceeded";
  if (failed == 2) return "response allocation failed";
  return "invalid stream response";
}

static int buf_append(Buf *b, const char *p, size_t n) {
  if (b->failed) return -1;
  if (b->len > b->limit || n > b->limit - b->len) {
    b->failed = 1;
    return -1;
  }
  size_t need = b->len + n + 1;
  if (need > b->cap) {
    size_t maximum = b->limit + 1;
    size_t cap = b->cap ? b->cap : 1024;
    if (cap > maximum) cap = maximum;
    while (cap < need) {
      if (cap > maximum / 2) { cap = maximum; break; }
      cap *= 2;
    }
    if (cap < need) cap = need;
    char *grown = realloc(b->data, cap);
    if (!grown) {
      b->failed = 2;
      return -1;
    }
    b->data = grown;
    b->cap = cap;
  }
  if (n) memcpy(b->data + b->len, p, n);
  b->len += n;
  b->data[b->len] = '\0';
  return 0;
}

/* libcurl invokes this even while a response is stalled. Returning nonzero
 * aborts the transfer; stream_write_cb also checks on every incoming chunk. */
static int curl_progress_cb(void *ud, curl_off_t dltotal, curl_off_t dlnow,
                            curl_off_t ultotal, curl_off_t ulnow) {
  (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
  return cancel_requested(ud) ? 1 : 0;
}
/* incremental stream sink: called with each SSE chunk while streaming */
typedef struct {
  void (*on_delta)(const char *text, void *ud);
  void *ud;
  void (*on_reasoning)(const char *text, void *ud);
  void *reasoning_ud;
  CancelCtx *cancel;
  Buf line;                       /* one SSE line, including bounded NUL */
  Buf content;                    /* concatenated delta.content */
  Buf raw;                        /* original 200 body / buffered JSON fallback */
  Buf error;                      /* original non-200 response bytes */
  CURL *curl;
  int saw_sse, saw_choice, saw_complete;
  size_t received, wire_limit;    /* bounded JSON/SSE framing as well */
  int failed;
  cJSON *tool_calls;              /* array of {id,type,function} */
  cJSON *usage;                   /* last-chunk usage, if provided */
} StreamCtx;

/* parse one "data: {json}" payload: extract delta and aggregate */
static int stream_handle_data(StreamCtx *s, const char *payload) {
  cJSON *j = cJSON_ParseWithOpts(payload, NULL, 1);
  if (!j || !cJSON_IsObject(j) ||
      cJSON_GetObjectItemCaseSensitive(j, "error")) {
    s->failed = 4;
    cJSON_Delete(j);
    return -1;
  }
  cJSON *use = cJSON_GetObjectItemCaseSensitive(j, "usage");
  if (cJSON_IsObject(use)) {
    cJSON_Delete(s->usage);
    s->usage = cJSON_Duplicate(use, 1);
  }
  cJSON *choice = cJSON_GetArrayItem(
      cJSON_GetObjectItemCaseSensitive(j, "choices"), 0);
  if (cJSON_IsObject(choice)) {
    s->saw_choice = 1;
    if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(choice,
                                                       "finish_reason")))
      s->saw_complete = 1;
  }
  cJSON *delta = choice ? cJSON_GetObjectItemCaseSensitive(choice, "delta") : NULL;
  if (!cJSON_IsObject(delta)) { cJSON_Delete(j); return 0; }

  const char *reasoning = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(delta, "reasoning_content"));
  if (!reasoning)
    reasoning = cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(delta, "reasoning"));
  if (reasoning && *reasoning && s->on_reasoning)
    s->on_reasoning(reasoning, s->reasoning_ud);

  const char *dc = cJSON_GetStringValue(
      cJSON_GetObjectItemCaseSensitive(delta, "content"));
  if (dc && *dc) {
    if (buf_append(&s->content, dc, strlen(dc))) {
      s->failed = s->content.failed;
      cJSON_Delete(j);
      return -1;
    }
    if (s->on_delta) s->on_delta(dc, s->ud);
  }

  cJSON *tcs = cJSON_GetObjectItemCaseSensitive(delta, "tool_calls");
  if (cJSON_IsArray(tcs)) {
    if (!s->tool_calls) s->tool_calls = cJSON_CreateArray();
    for (cJSON *tc = tcs->child; tc; tc = tc->next) {
      cJSON *index = cJSON_GetObjectItemCaseSensitive(tc, "index");
      double number = cJSON_GetNumberValue(index);
      if (!cJSON_IsNumber(index) || number != number ||
          number < 0 || number >= STREAM_MAX_TOOL_CALLS) {
        s->failed = 3;
        cJSON_Delete(j);
        return -1;
      }
      int idx = (int)number;
      if ((double)idx != number) {
        s->failed = 3;
        cJSON_Delete(j);
        return -1;
      }
      cJSON *slot = cJSON_GetArrayItem(s->tool_calls, idx);
      if (!slot) {
        if (cJSON_GetArraySize(s->tool_calls) >= STREAM_MAX_TOOL_CALLS) {
          s->failed = 1;
          cJSON_Delete(j);
          return -1;
        }
        slot = cJSON_CreateObject();
        cJSON *fn = cJSON_CreateObject();
        cJSON_AddItemToObject(fn, "name", cJSON_CreateString(""));
        cJSON_AddItemToObject(fn, "arguments", cJSON_CreateString(""));
        cJSON_AddItemToObject(slot, "function", fn);
        cJSON_AddItemToObject(slot, "type", cJSON_CreateString("function"));
        cJSON_AddItemToArray(s->tool_calls, slot);
      }
      cJSON *d_fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
      cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
      cJSON *slot_fn = cJSON_GetObjectItemCaseSensitive(slot, "function");
      if (cJSON_IsString(id) && id->valuestring) {
        cJSON *current_id = cJSON_GetObjectItemCaseSensitive(slot, "id");
        if (!current_id) current_id = cJSON_AddStringToObject(slot, "id", "");
        if (!current_id || !cJSON_SetValuestring(current_id, id->valuestring)) {
          s->failed = 2;
          cJSON_Delete(j);
          return -1;
        }
      }
      if (d_fn) {
        cJSON *dn = cJSON_GetObjectItemCaseSensitive(d_fn, "name");
        if (cJSON_IsString(dn) && dn->valuestring && *dn->valuestring &&
            !cJSON_SetValuestring(
                cJSON_GetObjectItemCaseSensitive(slot_fn, "name"),
                dn->valuestring)) {
          s->failed = 2;
          cJSON_Delete(j);
          return -1;
        }
        cJSON *da = cJSON_GetObjectItemCaseSensitive(d_fn, "arguments");
        if (cJSON_IsString(da) && da->valuestring) {
          cJSON *cur = cJSON_GetObjectItemCaseSensitive(slot_fn, "arguments");
          size_t cc = strlen(cur->valuestring), nn = strlen(da->valuestring);
          if (cc > s->content.limit || nn > s->content.limit - cc) {
            s->failed = 1;
            cJSON_Delete(j);
            return -1;
          }
          char *merged = malloc(cc + nn + 1);
          if (!merged) {
            s->failed = 2;
            cJSON_Delete(j);
            return -1;
          }
          memcpy(merged, cur->valuestring, cc);
          memcpy(merged + cc, da->valuestring, nn + 1);
          if (!cJSON_SetValuestring(cur, merged)) {
            free(merged);
            s->failed = 2;
            cJSON_Delete(j);
            return -1;
          }
          free(merged);
        }
      }
    }
  }
  cJSON_Delete(j);
  return 0;
}

static int stream_feed(StreamCtx *s, const char *p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char c = p[i];
    if (c == '\n') {
      if (s->line.len && s->line.data[s->line.len - 1] == '\r') {
        s->line.data[--s->line.len] = '\0';
      }
      const char *line = s->line.data ? s->line.data : "";
      if (!strncmp(line, "data:", 5)) {
        s->saw_sse = 1;
        const char *payload = line + 5;
        while (*payload == ' ') payload++;
        if (!strcmp(payload, "[DONE]")) s->saw_complete = 1;
        else if (*payload && stream_handle_data(s, payload)) return -1;
      }
      s->line.len = 0;
      if (s->line.data) s->line.data[0] = '\0';
    } else if (buf_append(&s->line, &c, 1)) {
      s->failed = s->line.failed;
      return -1;
    }
  }
  return 0;
}

static size_t curl_write_cb(char *ptr, size_t sz, size_t nm, void *ud) {
  Buf *b = ud;
  if ((sz && nm > SIZE_MAX / sz) || cancel_requested(b->cancel)) return 0;
  size_t n = sz * nm;
  if (buf_append(b, ptr, n)) return 0;
  return n;
}

static char *libcurl_send(const char *url, const char *auth,
                          const char *body, MotirisCancelCallback *cancel_cb,
                          void *cancel_ud, char **err, char **error_body) {
  if (error_body) *error_body = NULL;
  CURL *c = curl_easy_init();
  if (!c) { if (err) *err = strdup("libcurl init failed"); return NULL; }

  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: application/json");
  if (auth) hdrs = curl_slist_append(hdrs, auth);

  CancelCtx cancel = { cancel_cb, cancel_ud };
  Buf out = { .cancel = &cancel, .limit = response_limit() };
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_POST, 1L);
  curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
  curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_progress_cb);
  curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cancel);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "motiris/0.1");

  CURLcode rc = curl_easy_perform(c);
  long http = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(c);

  if (rc != CURLE_OK) {
    if (err) {
      if (cancel_requested(&cancel)) {
        *err = strdup("cancelled");
      } else if (out.failed) {
        *err = strdup(buffer_error(out.failed));
      } else {
        size_t n = strlen(curl_easy_strerror(rc)) + 32;
        char *m = malloc(n);
        if (m) snprintf(m, n, "curl: %s", curl_easy_strerror(rc));
        *err = m;
      }
    }
    free(out.data);
    return NULL;
  }
  if (http != 200) {
    if (err) {
      char *m = malloc(64);
      if (m) snprintf(m, 64, "http status %ld", http);
      *err = m;
    }
    if (error_body) {
      *error_body = out.data;
      out.data = NULL;
    }
    free(out.data);
    return NULL;
  }
  if (!out.data) out.data = strdup("");
  return out.data;
}

static char *libcurl_get(const char *url, const char *auth,
                         MotirisCancelCallback *cancel_cb, void *cancel_ud,
                         char **err) {
  CancelCtx cancel = { cancel_cb, cancel_ud };
  if (cancel_requested(&cancel)) {
    if (err) *err = strdup("cancelled");
    return NULL;
  }
  CURL *c = curl_easy_init();
  if (!c) { if (err) *err = strdup("libcurl init failed"); return NULL; }
  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Accept: application/json");
  if (auth) hdrs = curl_slist_append(hdrs, auth);
  Buf out = { .cancel = &cancel, .limit = MODELS_RESPONSE_MAX_BYTES };
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
  curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_progress_cb);
  curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cancel);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "motiris/0.1");
  CURLcode rc = curl_easy_perform(c);
  long http = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(c);
  if (rc != CURLE_OK || out.failed) {
    if (err) {
      if (cancel_requested(&cancel)) *err = strdup("cancelled");
      else if (out.failed) *err = strdup(buffer_error(out.failed));
      else {
        size_t n = strlen(curl_easy_strerror(rc)) + 32;
        char *message = malloc(n);
        if (message) snprintf(message, n, "curl: %s", curl_easy_strerror(rc));
        *err = message;
      }
    }
    free(out.data);
    return NULL;
  }
  if (http != 200) {
    if (err) {
      char *message = malloc(64);
      if (message) snprintf(message, 64, "http status %ld", http);
      *err = message;
    }
    free(out.data);
    return NULL;
  }
  if (!out.data) out.data = strdup("");
  return out.data;
}

/* curl write-callback adapter: feed raw bytes into the SSE line buffer */
static size_t stream_write_cb(char *ptr, size_t sz, size_t nm, void *ud) {
  StreamCtx *s = ud;
  if ((sz && nm > SIZE_MAX / sz) || cancel_requested(s->cancel)) return 0;
  size_t n = sz * nm;
  if (s->received > s->wire_limit || n > s->wire_limit - s->received) {
    s->failed = 1;
    return 0;
  }
  s->received += n;
  long http = 0;
  if (s->curl) curl_easy_getinfo(s->curl, CURLINFO_RESPONSE_CODE, &http);
  if (http && http != 200) {
    if (buf_append(&s->error, ptr, n)) {
      s->failed = s->error.failed;
      return 0;
    }
    return n;
  }
  /* Some endpoints ignore stream:true and return JSON. Retain the bounded 200
   * body after SSE framing too, so protocol failures can report original bytes. */
  if (!s->raw.failed) (void)buf_append(&s->raw, ptr, n);
  if (stream_feed(s, ptr, n)) return 0;
  return n;
}

/* streamed variant: SSE chunks -> aggregated message via StreamCtx */
static char *libcurl_send_stream(const char *url, const char *auth,
                                 const char *body,
                                 void (*on_delta)(const char *, void *),
                                 void *ud,
                                 void (*on_reasoning)(const char *, void *),
                                 void *reasoning_ud,
                                 MotirisCancelCallback *cancel_cb,
                                 void *cancel_ud, char **err,
                                 char **error_body) {
  if (error_body) *error_body = NULL;
  CURL *c = curl_easy_init();
  if (!c) { if (err) *err = strdup("libcurl init failed"); return NULL; }

  struct curl_slist *hdrs = NULL;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");
  if (auth) hdrs = curl_slist_append(hdrs, auth);

  CancelCtx cancel = { cancel_cb, cancel_ud };
  size_t limit = response_limit();
  StreamCtx s = {
    .on_delta = on_delta, .ud = ud,
    .on_reasoning = on_reasoning, .reasoning_ud = reasoning_ud,
    .cancel = &cancel,
    .line = { .limit = limit }, .content = { .limit = limit },
    .raw = { .limit = limit }, .error = { .limit = limit }, .curl = c,
    .wire_limit = limit * STREAM_WIRE_OVERHEAD,
  };
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_POST, 1L);
  curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, stream_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
  curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_progress_cb);
  curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cancel);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 180L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "motiris/0.1");

  CURLcode rc = curl_easy_perform(c);
  long http = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(c);

  if (rc != CURLE_OK) {
    if (err) {
      if (cancel_requested(&cancel)) {
        *err = strdup("cancelled");
      } else if (s.failed) {
        *err = strdup(buffer_error(s.failed));
      } else {
        size_t n = strlen(curl_easy_strerror(rc)) + 32;
        char *m = malloc(n);
        if (m) snprintf(m, n, "curl: %s", curl_easy_strerror(rc));
        *err = m;
      }
    }
    Buf *original = http != 200 ? &s.error : &s.raw;
    if (error_body && !original->failed && original->data) {
      *error_body = original->data;
      original->data = NULL;
    }
    free(s.content.data); cJSON_Delete(s.tool_calls); cJSON_Delete(s.usage);
    free(s.line.data); free(s.raw.data); free(s.error.data);
    return NULL;
  }
  if (http != 200) {
    if (err) {
      char *m = malloc(96);
      if (m) snprintf(m, 96, "http status %ld (stream)", http);
      *err = m;
    }
    if (error_body) {
      *error_body = s.error.data;
      s.error.data = NULL;
    }
    free(s.content.data); cJSON_Delete(s.tool_calls); cJSON_Delete(s.usage);
    free(s.line.data); free(s.raw.data); free(s.error.data);
    return NULL;
  }

  if (!s.saw_sse) {
    free(s.content.data); free(s.line.data); free(s.error.data);
    cJSON_Delete(s.tool_calls); cJSON_Delete(s.usage);
    if (s.raw.failed) {
      free(s.raw.data);
      if (err) *err = strdup(buffer_error(s.raw.failed));
      return NULL;
    }
    if (!s.raw.data) s.raw.data = strdup("");
    return s.raw.data;
  }

  if (!s.saw_choice || !s.saw_complete) {
    if (err) *err = strdup("invalid stream response");
    if (error_body && !s.raw.failed && s.raw.data) {
      *error_body = s.raw.data;
      s.raw.data = NULL;
    }
    free(s.content.data); free(s.line.data); free(s.raw.data); free(s.error.data);
    cJSON_Delete(s.tool_calls); cJSON_Delete(s.usage);
    return NULL;
  }

  /* rebuild one complete chat message from the delta aggregates */
  cJSON *resp = cJSON_CreateObject();
  cJSON *choices = cJSON_CreateArray();
  cJSON *choice = cJSON_CreateObject();
  cJSON *msg = cJSON_CreateObject();
  cJSON_AddStringToObject(msg, "role", "assistant");
  cJSON_AddStringToObject(msg, "content",
                          s.content.data ? s.content.data : "");
  int has_tool_calls = s.tool_calls && cJSON_GetArraySize(s.tool_calls) > 0;
  if (has_tool_calls)
    cJSON_AddItemToObject(msg, "tool_calls", s.tool_calls);
  else cJSON_Delete(s.tool_calls);
  cJSON_AddItemToObject(choice, "message", msg);
  cJSON_AddItemToObject(choice, "finish_reason",
      cJSON_CreateString(has_tool_calls ? "tool_calls" : "stop"));
  cJSON_AddItemToArray(choices, choice);
  cJSON_AddItemToObject(resp, "choices", choices);
  if (s.usage) cJSON_AddItemToObject(resp, "usage", s.usage);
  free(s.content.data);
  free(s.line.data);
  free(s.raw.data);
  free(s.error.data);
  char *printed = cJSON_PrintUnformatted(resp);
  cJSON_Delete(resp);
  return printed;
}

/* ---------------- curl child backend ---------------- */
/* Resolve PATH before fork so the child can use plain execve. */
static char *find_curl(void) {
  const char *c = getenv("MOTIRIS_CURL");
  const char *curl = (c && *c) ? c : "curl";
  if (strchr(curl, '/')) return strdup(curl);
  const char *path = getenv("PATH");
  if (!path) path = "/usr/local/bin:/usr/bin:/bin";
  size_t curl_len = strlen(curl);
  const char *dir = path;
  for (;;) {
    const char *colon = strchr(dir, ':');
    size_t dir_len = colon ? (size_t)(colon - dir) : strlen(dir);
    size_t length = (dir_len ? dir_len : 1) + curl_len + 2;
    char *candidate = malloc(length);
    if (!candidate) return NULL;
    char *p = candidate;
    if (dir_len) {
      memcpy(p, dir, dir_len);
      p += dir_len;
    } else {
      *p++ = '.';
    }
    *p++ = '/';
    memcpy(p, curl, curl_len + 1);
    if (!access(candidate, X_OK)) return candidate;
    free(candidate);
    if (!colon) break;
    dir = colon + 1;
  }
  return NULL;
}

static int bytes_contain(const char *text, size_t length,
                         const char *needle, size_t needle_length) {
  if (needle_length > length) return 0;
  for (size_t i = 0; i <= length - needle_length; i++) {
    if (!memcmp(text + i, needle, needle_length)) return 1;
  }
  return 0;
}

/* Inspect only the bounded prefix which Linux can use for a script interpreter.
 * Native binaries need no further parsing; every inspection error fails closed. */
static int curl_shebang_exposes_secret_at(const char *path, const char *secret,
                                          int allow_env_wrapper) {
  char line[256];
  size_t length = 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return -1;
  while (length < sizeof line) {
    ssize_t n = read(fd, line + length, sizeof line - length);
    if (n > 0) {
      size_t offset = length;
      length += (size_t)n;
      if (memchr(line + offset, '\n', (size_t)n)) break;
    } else if (!n) {
      break;
    } else if (errno != EINTR) {
      close(fd);
      return -1;
    }
  }
  close(fd);
  if (length < 2 || line[0] != '#' || line[1] != '!') return 0;

  size_t end = length;
  for (size_t i = 2; i < length; i++) {
    if (line[i] == '\n') { end = i; break; }
  }
  size_t pos = 2;
  while (pos < end && (line[pos] == ' ' || line[pos] == '\t')) pos++;
  size_t interpreter = pos;
  while (pos < end && line[pos] != ' ' && line[pos] != '\t') pos++;
  if (pos == interpreter) return -1;
  size_t interpreter_length = pos - interpreter;
  if (memchr(line + interpreter, '\0', interpreter_length)) return -1;
  char interpreter_path[sizeof line];
  memcpy(interpreter_path, line + interpreter, interpreter_length);
  interpreter_path[interpreter_length] = '\0';
  size_t secret_length = strlen(secret);
  if (bytes_contain(line + interpreter, interpreter_length,
                    secret, secret_length)) return 1;
  while (pos < end && (line[pos] == ' ' || line[pos] == '\t')) pos++;
  if (bytes_contain(line + pos, end - pos, secret, secret_length)) return 1;

  /* Linux recursively expands script interpreters. Reject that ambiguous chain
   * rather than allowing a deeper shebang to inject the credential into argv.
   * CentOS implements /usr/bin/env as a coreutils shebang wrapper: inspect only
   * that standard wrapper instead of mistaking env itself for a nested helper. */
  int interpreter_fd = open(interpreter_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (interpreter_fd < 0) return -1;
  char magic[2];
  size_t magic_length = 0;
  while (magic_length < sizeof magic) {
    ssize_t n = read(interpreter_fd, magic + magic_length,
                     sizeof magic - magic_length);
    if (n > 0) magic_length += (size_t)n;
    else if (!n) break;
    else if (errno != EINTR) {
      close(interpreter_fd);
      return -1;
    }
  }
  close(interpreter_fd);
  if (magic_length < sizeof magic) return -1;
  if (magic[0] != '#' || magic[1] != '!') return 0;
  if (!allow_env_wrapper || strcmp(interpreter_path, "/usr/bin/env")) return 1;
  return curl_shebang_exposes_secret_at(interpreter_path, secret, 0);
}

static int curl_shebang_exposes_secret(const char *path, const char *secret) {
  return curl_shebang_exposes_secret_at(path, secret, 1);
}

extern char **environ;

/* Build before fork: no allocation or environment mutation in the child.
 * Provider API-key variables are excluded by name for every request, including
 * keyless requests and CLI overrides. Every non-empty selected secret is also
 * scrubbed wherever embedded, even when this removes functional variables. */
static char **curl_child_env(const char *auth) {
  static const char prefix[] = "Authorization: Bearer ";
  const char *secret = auth && !strncmp(auth, prefix, sizeof prefix - 1)
      ? auth + sizeof prefix - 1 : NULL;
  size_t secret_len = secret ? strlen(secret) : 0;
  size_t count = 0;
  while (environ[count]) count++;
  char **child = malloc((count + 1) * sizeof *child);
  if (!child) return NULL;
  size_t kept = 0;
  for (size_t i = 0; i < count; i++) {
    const char *equals = strchr(environ[i], '=');
    size_t name_len = equals ? (size_t)(equals - environ[i]) : 0;
    int api_key_name = (name_len == 3 && !memcmp(environ[i], "KEY", 3)) ||
        (name_len >= 4 && !memcmp(equals - 4, "_KEY", 4));
    if (api_key_name || (secret_len && equals &&
        strstr(equals + 1, secret) != NULL))
      continue;
    child[kept++] = environ[i];
  }
  child[kept] = NULL;
  return child;
}

static int64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts)) return -1;
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ? -1 : 0;
}

/* Drive both request directions together. failed: 1/2 are Buf failures,
 * 3 is local I/O/setup failure and 4 is the total spawn deadline. */
static char *spawn_io(pid_t pid, int infd, int cfgfd, int outfd,
                      const char *body, const char *config, CancelCtx *cancel,
                      size_t limit, int *cancelled, int *failed,
                      int *write_failed, int *wait_status) {
  Buf out = { .limit = limit };
  size_t in_off = 0, cfg_off = 0;
  size_t in_len = strlen(body), cfg_len = config ? strlen(config) : 0;
  int st = 0, waited = 0, io_failed = 0;
  int64_t deadline = monotonic_ms();
  if (deadline < 0) io_failed = 3;
  else deadline += 120000;

  /* Block SIGPIPE only on this thread. Consume a signal newly generated by our
   * writes before restoring the caller's mask; never change process handlers. */
  sigset_t sigpipe, oldmask, pending;
  sigemptyset(&sigpipe);
  sigaddset(&sigpipe, SIGPIPE);
  int mask_active = pthread_sigmask(SIG_BLOCK, &sigpipe, &oldmask) == 0;
  int was_pending = 0;
  if (!mask_active) io_failed = 3;
  else if (!sigpending(&pending)) was_pending = sigismember(&pending, SIGPIPE);

  if (!io_failed && (set_nonblocking(infd) || set_nonblocking(outfd) ||
                     (cfgfd >= 0 && set_nonblocking(cfgfd))))
    io_failed = 3;
  if (!in_len) { close(infd); infd = -1; }
  if (cfgfd >= 0 && !cfg_len) { close(cfgfd); cfgfd = -1; }

  while (!io_failed) {
    if (cancel_requested(cancel)) { *cancelled = 1; break; }
    int64_t now = monotonic_ms();
    if (now < 0) { io_failed = 3; break; }
    if (now >= deadline) { io_failed = 4; break; }
    if (out.failed) { io_failed = out.failed; break; }

    if (!waited) {
      pid_t wp = waitpid(pid, &st, WNOHANG);
      if (wp == pid) waited = 1;
      else if (wp < 0 && errno != EINTR) { io_failed = 3; break; }
    }
    if (infd < 0 && cfgfd < 0 && outfd < 0 && waited) break;

    struct pollfd pfd[3] = {
      { .fd = outfd, .events = POLLIN },
      { .fd = infd, .events = POLLOUT },
      { .fd = cfgfd, .events = POLLOUT },
    };
    int64_t remaining = deadline - now;
    int timeout = remaining < 100 ? (int)remaining : 100;
    int ready = poll(pfd, 3, timeout);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) { io_failed = 3; break; }
    if (!ready) continue;

    if (outfd >= 0 && pfd[0].revents) {
      char chunk[4096];
      ssize_t n = read(outfd, chunk, sizeof chunk);
      if (n > 0) (void)buf_append(&out, chunk, (size_t)n);
      else if (!n) { close(outfd); outfd = -1; }
      else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
        io_failed = 3;
    }
    if (infd >= 0 && pfd[1].revents) {
      ssize_t n = write(infd, body + in_off, in_len - in_off);
      if (n > 0) {
        in_off += (size_t)n;
        if (in_off == in_len) { close(infd); infd = -1; }
      } else if (n < 0 && errno != EINTR && errno != EAGAIN &&
                 errno != EWOULDBLOCK) {
        *write_failed = 1;
        break;
      } else if (!n) {
        *write_failed = 1;
        break;
      }
    }
    if (cfgfd >= 0 && pfd[2].revents) {
      ssize_t n = write(cfgfd, config + cfg_off, cfg_len - cfg_off);
      if (n > 0) {
        cfg_off += (size_t)n;
        if (cfg_off == cfg_len) { close(cfgfd); cfgfd = -1; }
      } else if (n < 0 && errno != EINTR && errno != EAGAIN &&
                 errno != EWOULDBLOCK) {
        *write_failed = 1;
        break;
      } else if (!n) {
        *write_failed = 1;
        break;
      }
    }
  }

  if (infd >= 0) close(infd);
  if (cfgfd >= 0) close(cfgfd);
  if (outfd >= 0) close(outfd);
  if (!waited && (io_failed || *cancelled || *write_failed)) kill(pid, SIGKILL);
  while (!waited) {
    if (waitpid(pid, &st, 0) == pid) waited = 1;
    else if (errno != EINTR) { io_failed = 3; break; }
  }
  if (!out.failed && buf_append(&out, "", 0)) io_failed = out.failed;
  *failed = io_failed;
  *wait_status = st;

  if (mask_active) {
    if (!was_pending && !sigpending(&pending) && sigismember(&pending, SIGPIPE)) {
      struct timespec zero = { 0, 0 };
      while (sigtimedwait(&sigpipe, NULL, &zero) < 0 && errno == EINTR) {}
    }
    (void)pthread_sigmask(SIG_SETMASK, &oldmask, NULL);
  }
  return out.data;
}

static char *last_substring(char *text, const char *needle) {
  char *found = NULL;
  size_t length = strlen(needle);
  for (char *p = text; (p = strstr(p, needle)) != NULL; p += length)
    found = p;
  return found;
}

static int strip_spawn_status(char *out, long *http) {
  static const char marker[] = "\n__MOTIRIS_HTTP_STATUS__:";
  char *suffix = last_substring(out, marker);
  if (!suffix) return -1;
  const char *number = suffix + sizeof marker - 1;
  char *end = NULL;
  errno = 0;
  long status = strtol(number, &end, 10);
  if (errno || !end || *end || end == number) return -1;
  *suffix = '\0';
  *http = status;
  return 0;
}

static char *spawn_curl(const char *url, const char *auth,
                        const char *body, MotirisCancelCallback *cancel_cb,
                        void *cancel_ud, char **err, char **error_body) {
  if (error_body) *error_body = NULL;
  CancelCtx cancel = { cancel_cb, cancel_ud };
  if (cancel_requested(&cancel)) {
    if (err) *err = strdup("cancelled");
    return NULL;
  }
  int inpipe[2], outpipe[2], cfgpipe[2] = { -1, -1 };
  char *config = NULL;
  int no_config_fd = access("/dev/fd", F_OK);
  /* curl's config language is line oriented: reject injection rather than
   * attempting to quote untrusted line breaks. */
  if (auth && (strchr(auth, '\n') || strchr(auth, '\r') || no_config_fd)) {
    if (err) *err = strdup("authenticated spawn-curl is unsupported");
    return NULL;
  }
  if (strchr(url, '\n') || strchr(url, '\r') || no_config_fd) {
    if (err) *err = strdup("spawn-curl URL is unsupported");
    return NULL;
  }
  static const char before_url[] =
      "silent\n"
      "show-error\n"
      "location\n"
      "max-time = \"120\"\n"
      "request = \"POST\"\n";
  static const char before_auth[] =
      "header = \"Content-Type: application/json\"\n"
      "header = \"Accept: application/json\"\n";
  static const char after_auth[] =
      "data-binary = \"@-\"\n"
      "write-out = \"\\n__MOTIRIS_HTTP_STATUS__:%{http_code}\"\n";
  size_t length = sizeof before_url + strlen(url) * 2 + sizeof "url = \"\"\n" +
      sizeof before_auth + sizeof after_auth;
  if (auth) length += strlen(auth) * 2 + sizeof "header = \"\"\n";
  config = malloc(length);
  if (!config || pipe2(cfgpipe, O_CLOEXEC)) {
    free(config);
    if (err) *err = strdup("curl config pipe setup failed");
    return NULL;
  }
  int cfg_read = fcntl(cfgpipe[0], F_DUPFD_CLOEXEC, 3);
  if (cfg_read < 0) {
    close(cfgpipe[0]); close(cfgpipe[1]);
    free(config);
    if (err) *err = strdup("curl config pipe setup failed");
    return NULL;
  }
  close(cfgpipe[0]);
  cfgpipe[0] = cfg_read;
  char *p = config;
  memcpy(p, before_url, sizeof before_url - 1);
  p += sizeof before_url - 1;
  p += sprintf(p, "url = \"");
  for (const char *s = url; *s; s++) {
    if (*s == '\\' || *s == '"') *p++ = '\\';
    *p++ = *s;
  }
  p += sprintf(p, "\"\n");
  memcpy(p, before_auth, sizeof before_auth - 1);
  p += sizeof before_auth - 1;
  if (auth) {
    p += sprintf(p, "header = \"");
    for (const char *s = auth; *s; s++) {
      if (*s == '\\' || *s == '"') *p++ = '\\';
      *p++ = *s;
    }
    p += sprintf(p, "\"\n");
  }
  memcpy(p, after_auth, sizeof after_auth);
  if (pipe2(inpipe, O_CLOEXEC)) {
    if (cfgpipe[0] >= 0) { close(cfgpipe[0]); close(cfgpipe[1]); }
    free(config);
    if (err) *err = strdup("curl pipe setup failed");
    return NULL;
  }
  if (pipe2(outpipe, O_CLOEXEC)) {
    close(inpipe[0]); close(inpipe[1]);
    if (cfgpipe[0] >= 0) { close(cfgpipe[0]); close(cfgpipe[1]); }
    free(config);
    if (err) *err = strdup("curl pipe setup failed");
    return NULL;
  }

  char **child_env = curl_child_env(auth);
  if (!child_env) {
    close(inpipe[0]); close(inpipe[1]);
    close(outpipe[0]); close(outpipe[1]);
    if (cfgpipe[0] >= 0) { close(cfgpipe[0]); close(cfgpipe[1]); }
    free(config);
    if (err) *err = strdup("curl environment setup failed");
    return NULL;
  }

  char *curl = find_curl();
  if (!curl) {
    close(inpipe[0]); close(inpipe[1]);
    close(outpipe[0]); close(outpipe[1]);
    if (cfgpipe[0] >= 0) { close(cfgpipe[0]); close(cfgpipe[1]); }
    free(child_env);
    free(config);
    if (err) *err = strdup("curl executable setup failed");
    return NULL;
  }

  /* Everything except descriptor setup and execve is prepared before fork.
   * Only fixed, non-credential arguments remain visible in the child's argv. */
  char config_path[64];
  snprintf(config_path, sizeof config_path, "/dev/fd/%d", cfgpipe[0]);
  char *argv[4];
  int ai = 0;
  argv[ai++] = "curl";
  argv[ai++] = "--config"; argv[ai++] = config_path;
  argv[ai] = NULL;

  static const char auth_prefix[] = "Authorization: Bearer ";
  const char *secret = auth && !strncmp(auth, auth_prefix, sizeof auth_prefix - 1)
      ? auth + sizeof auth_prefix - 1 : NULL;
  if (secret && *secret) {
    /* Kernel shebang expansion inserts the interpreter and optional argument. */
    int exposed = strstr(curl, secret) != NULL;
    for (int i = 0; argv[i] && !exposed; i++) {
      if (strstr(argv[i], secret)) exposed = 1;
    }
    if (!exposed && curl_shebang_exposes_secret(curl, secret)) exposed = 1;
    if (exposed) {
      close(inpipe[0]); close(inpipe[1]);
      close(outpipe[0]); close(outpipe[1]);
      close(cfgpipe[0]); close(cfgpipe[1]);
      free(curl);
      free(child_env);
      free(config);
      if (err) *err = strdup("curl arguments would expose the selected credential");
      return NULL;
    }
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(inpipe[0]); close(inpipe[1]);
    close(outpipe[0]); close(outpipe[1]);
    if (cfgpipe[0] >= 0) { close(cfgpipe[0]); close(cfgpipe[1]); }
    free(curl);
    free(child_env);
    free(config);
    if (err) *err = strdup("curl fork failed");
    return NULL;
  }

  if (pid == 0) { /* child: async-signal-safe operations only */
    if (dup2(inpipe[0], 0) < 0 || dup2(outpipe[1], 1) < 0) _exit(127);
    /* A low pipe fd may now be the redirected stdin or stdout. */
    if (inpipe[0] > 1) close(inpipe[0]);
    if (inpipe[1] > 1) close(inpipe[1]);
    if (outpipe[0] > 1) close(outpipe[0]);
    if (outpipe[1] > 1) close(outpipe[1]);
    if (cfgpipe[1] > 1) close(cfgpipe[1]);
    /* dup2 clears CLOEXEC unless source and destination are already equal. */
    for (int fd = 0; fd <= 1; fd++) {
      int flags = fcntl(fd, F_GETFD, 0);
      if (flags < 0 || fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) < 0) _exit(127);
    }
    if (cfgpipe[0] >= 0) {
      int flags = fcntl(cfgpipe[0], F_GETFD, 0);
      if (flags < 0 || fcntl(cfgpipe[0], F_SETFD, flags & ~FD_CLOEXEC) < 0)
        _exit(127);
    }
    /* The authenticated header is read from a dedicated inherited fd. */
    execve(curl, argv, child_env);
    _exit(127);
  }

  free(curl);
  free(child_env);
  close(inpipe[0]);
  close(outpipe[1]);
  int cfg_write = -1;
  if (cfgpipe[0] >= 0) {
    close(cfgpipe[0]);
    cfg_write = cfgpipe[1];
  }
  int cancelled = 0, read_failed = 0, wr = 0, st = 0;
  size_t body_limit = response_limit();
  /* The write-out trailer is transport metadata, not provider body bytes. */
  char *out = spawn_io(pid, inpipe[1], cfg_write, outpipe[0], body, config,
                       &cancel, body_limit + 64, &cancelled, &read_failed,
                       &wr, &st);
  free(config);
  if (cancelled || cancel_requested(&cancel)) {
    if (err) *err = strdup("cancelled");
    free(out);
    return NULL;
  }
  if (read_failed) {
    if (err) {
      if (read_failed == 4) *err = strdup("curl timed out");
      else if (read_failed == 3) *err = strdup("curl I/O failed");
      else *err = strdup(buffer_error(read_failed));
    }
    free(out);
    return NULL;
  }
  if (wr) {
    if (err) *err = strdup("curl request write failed");
    free(out);
    return NULL;
  }
  long http = 0;
  int have_status = out && strip_spawn_status(out, &http) == 0;
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    if (err) {
      char *m = malloc(64);
      if (m && WIFSIGNALED(st))
        snprintf(m, 64, "curl terminated by signal %d", WTERMSIG(st));
      else if (m)
        snprintf(m, 64, "curl exited %d",
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1);
      *err = m;
    }
    if (error_body && out && *out) {
      *error_body = out;
      out = NULL;
    }
    free(out);
    return NULL;
  }
  if (!have_status) {
    if (err) *err = strdup("curl response missing HTTP status");
    free(out);
    return NULL;
  }
  if (strlen(out) > body_limit) {
    if (err) *err = strdup("response limit exceeded");
    free(out);
    return NULL;
  }
  if (http != 200) {
    if (err) {
      char *m = malloc(64);
      if (m) snprintf(m, 64, "http status %ld", http);
      *err = m;
    }
    if (error_body) {
      *error_body = out;
      out = NULL;
    }
    free(out);
    return NULL;
  }
  return out;
}

#endif  /* MOTIRIS_NO_FILESYSTEM */

/* ---------------- echo backend ---------------- */
static char *echo_response(const char *body) {
  /* Round 1 (no tool result yet): ask for a shell tool call so the whole
   * loop is exercised. Round 2 (tool result present): final answer. */
  int tool_round = strstr(body, "\"role\":\"tool\"") != NULL;

  cJSON *resp = cJSON_CreateObject();
  cJSON *choices = cJSON_CreateArray();
  cJSON *choice = cJSON_CreateObject();
  cJSON *msg = cJSON_CreateObject();

  cJSON_AddStringToObject(msg, "role", "assistant");
  if (!tool_round) {
    cJSON *calls = cJSON_CreateArray();
    cJSON *tc = cJSON_CreateObject();
    cJSON *fn = cJSON_CreateObject();
    cJSON_AddStringToObject(fn, "name", "shell");
    cJSON_AddStringToObject(fn, "arguments",
                            "{\"command\":\"echo 'motiris works'\"}");
    cJSON_AddItemToObject(tc, "function", fn);
    cJSON_AddItemToObject(tc, "id", cJSON_CreateString("call_echo_1"));
    cJSON_AddItemToObject(tc, "type", cJSON_CreateString("function"));
    cJSON_AddItemToArray(calls, tc);
    cJSON_AddItemToObject(msg, "tool_calls", calls);
    cJSON_AddItemToObject(choice, "finish_reason",
                          cJSON_CreateString("tool_calls"));
  } else {
    cJSON_AddStringToObject(msg, "content", "echo round complete: [ok]");
    cJSON_AddItemToObject(choice, "finish_reason",
                          cJSON_CreateString("stop"));
  }
  cJSON_AddItemToObject(choice, "message", msg);
  cJSON_AddItemToArray(choices, choice);
  cJSON_AddItemToObject(resp, "choices", choices);
  cJSON_AddStringToObject(resp, "id", "chatcmpl-echo");
  cJSON_AddStringToObject(resp, "object", "chat.completion");

  char *s = cJSON_PrintUnformatted(resp);
  cJSON_Delete(resp);
  return s;
}

/* ---------------- dispatch ---------------- */
char *motiris_transport_send(const char *backend, const char *url,
                             const char *auth, const char *body,
                             MotirisCancelCallback *cancel, void *cancel_ud,
                             char **err, char **error_body);
char *motiris_transport_send_stream(const char *backend, const char *url,
                                    const char *auth, const char *body,
                                    void (*on_delta)(const char *, void *),
                                    void *ud,
                                    void (*on_reasoning)(const char *, void *),
                                    void *reasoning_ud,
                                    MotirisCancelCallback *cancel,
                                    void *cancel_ud, char **err,
                                    char **error_body) {
  if (err) *err = NULL;
  if (error_body) *error_body = NULL;
#ifndef MOTIRIS_NO_FILESYSTEM
  if (!backend || !strcmp(backend, "auto") || !strcmp(backend, "libcurl"))
    return libcurl_send_stream(url, auth, body, on_delta, ud,
                               on_reasoning, reasoning_ud,
                               cancel, cancel_ud, err, error_body);
#else
  (void)on_delta;
  (void)ud;
  (void)on_reasoning;
  (void)reasoning_ud;
#endif
  /* Other backends are buffered-only. Do not ask the provider for SSE and
   * then try to parse it as one JSON response: negotiate stream off instead. */
  cJSON *request = cJSON_Parse(body);
  char *buffered = NULL;
  if (request) {
    cJSON_DeleteItemFromObjectCaseSensitive(request, "stream");
    buffered = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
  }
  if (!buffered) {
    if (err) {
      static const char message[] = "buffered transport request allocation failed";
      *err = malloc(sizeof message);
      if (*err) memcpy(*err, message, sizeof message);
    }
    return NULL;
  }
  char *response = motiris_transport_send(backend, url, auth, buffered,
                                          cancel, cancel_ud, err, error_body);
  free(buffered);
  return response;
}

static char *transport_error(const char *msg) {
  size_t n = strlen(msg) + 1;
  char *copy = malloc(n);
  if (copy) memcpy(copy, msg, n);
  return copy;
}

char *motiris_transport_get(const char *backend, const char *url,
                            const char *auth,
                            MotirisCancelCallback *cancel_cb, void *cancel_ud,
                            char **err) {
  if (err) *err = NULL;
#ifndef MOTIRIS_NO_FILESYSTEM
  if (!backend || !strcmp(backend, "auto") || !strcmp(backend, "libcurl"))
    return libcurl_get(url, auth, cancel_cb, cancel_ud, err);
  if (err) *err = transport_error("model discovery requires auto/libcurl transport");
#else
  (void)backend; (void)url; (void)auth; (void)cancel_cb; (void)cancel_ud;
  if (err) *err = transport_error("model discovery unavailable without host I/O");
#endif
  return NULL;
}

char *motiris_transport_send(const char *backend, const char *url,
                             const char *auth, const char *body,
                             MotirisCancelCallback *cancel_cb, void *cancel_ud,
                             char **err, char **error_body) {
  if (err) *err = NULL;
  if (error_body) *error_body = NULL;
  CancelCtx initial_cancel = { cancel_cb, cancel_ud };
  if (cancel_requested(&initial_cancel)) {
    if (err) *err = transport_error("cancelled");
    return NULL;
  }
#ifndef MOTIRIS_NO_FILESYSTEM
  if (!backend || !strcmp(backend, "auto") || !strcmp(backend, "libcurl"))
    return libcurl_send(url, auth, body, cancel_cb, cancel_ud, err,
                        error_body);
  if (!strcmp(backend, "curl"))
    return spawn_curl(url, auth, body, cancel_cb, cancel_ud, err, error_body);
#else
  (void)url;
  (void)auth;
  (void)cancel_cb;
  (void)cancel_ud;
#endif
  if (backend && !strcmp(backend, "echo")) {
    cJSON *j = cJSON_Parse(body);
    if (!j) { if (err) *err = transport_error("bad request json"); return NULL; }
    char *pretty = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    char *r = echo_response(pretty);
    free(pretty);
    return r;
  }
#ifdef MOTIRIS_NO_FILESYSTEM
  if (err) *err = transport_error("transport unavailable without host I/O");
#else
  if (err) *err = transport_error("unknown transport backend");
#endif
  return NULL;
}

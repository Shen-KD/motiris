/* Direct allocator-ownership probes for harness JSON printing (#164).
 *
 * Build one mode at a time so each production source file can be included
 * without exposing its private functions. Link with --wrap=free: a libc free
 * of a live hook allocation is safely intercepted, recorded, and released by
 * the hook allocator instead of crashing before the assertion can report it.
 */
#include "motiris.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct JsonHookHeader {
  struct JsonHookHeader *next;
  size_t size;
} JsonHookHeader;

static JsonHookHeader *hook_allocations;
static size_t hook_live;
static size_t hook_owned_libc_frees;
static int hook_oom;
static int failures;

void *__real_free(void *ptr);

static int hook_release(void *ptr, int libc_free) {
  JsonHookHeader **link = &hook_allocations;
  while (*link) {
    JsonHookHeader *header = *link;
    if (header + 1 == ptr) {
      *link = header->next;
      hook_live--;
      if (libc_free) hook_owned_libc_frees++;
      __real_free(header);
      return 1;
    }
    link = &header->next;
  }
  return 0;
}

void __wrap_free(void *ptr) {
  if (!ptr || hook_release(ptr, 1)) return;
  __real_free(ptr);
}

static void *hook_malloc(size_t size) {
  if (hook_oom || size > (size_t)-1 - sizeof(JsonHookHeader)) return NULL;
  JsonHookHeader *header = malloc(sizeof *header + size);
  if (!header) return NULL;
  header->size = size;
  header->next = hook_allocations;
  hook_allocations = header;
  hook_live++;
  return header + 1;
}

static void hook_free(void *ptr) {
  if (!ptr) return;
  if (!hook_release(ptr, 0)) {
    fputs("json-harness-hooks: invalid cJSON hook free\n", stderr);
    abort();
  }
}

static void check(int condition, const char *fmt, ...) {
  if (condition) return;
  failures++;
  fputs("json-harness-hooks: ", stderr);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

#if defined(HARNESS_HOOKS_MCP)
static int hook_owned(const void *ptr) {
  for (JsonHookHeader *h = hook_allocations; h; h = h->next)
    if (h + 1 == ptr) return 1;
  return 0;
}

static void check_public_string(char *actual, const char *expected,
                                const char *label) {
  check(actual != NULL, "%s returned NULL", label);
  if (!actual) return;
  check(!strcmp(actual, expected), "%s changed JSON: %s", label, actual);
  check(!hook_owned(actual), "%s returned a hook-owned allocation", label);
  free(actual);
}
#endif

#if defined(HARNESS_HOOKS_GATEWAY)
#include "../src/harness/gateway.c"

static size_t read_to_eof(int fd, char *buf, size_t cap) {
  size_t used = 0;
  for (;;) {
    if (used + 1 >= cap) break;
    ssize_t n = read(fd, buf + used, cap - used - 1);
    if (n > 0) { used += (size_t)n; continue; }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  buf[used] = '\0';
  return used;
}

static void gateway_tests(void) {
  int sv[2];
  char received[4096];
  check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0,
        "gateway socketpair failed");
  cJSON *body = cJSON_CreateObject();
  cJSON_AddStringToObject(body, "status", "ok");
  send_json(sv[0], 200, body);
  shutdown(sv[0], SHUT_WR);
  read_to_eof(sv[1], received, sizeof received);
  close(sv[0]);
  close(sv[1]);
  check(strstr(received, "HTTP/1.1 200 OK\r\n") == received,
        "send_json changed the HTTP status");
  check(strstr(received, "{\"status\":\"ok\"}") != NULL,
        "send_json changed the JSON body: %s", received);

  check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0,
        "OOM socketpair failed");
  body = cJSON_CreateObject();
  cJSON_AddStringToObject(body, "status", "oom");
  hook_oom = 1;
  send_json(sv[0], 500, body);
  hook_oom = 0;
  shutdown(sv[0], SHUT_WR);
  size_t received_len = read_to_eof(sv[1], received, sizeof received);
  close(sv[0]);
  close(sv[1]);
  check(received_len == 0, "print OOM wrote a partial response: %s", received);
  check(hook_live == 0, "print OOM leaked %zu hook allocations", hook_live);

  check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0,
        "SSE socketpair failed");
  SseWriter writer = { .fd = sv[0], .failed = 0 };
  body = cJSON_CreateObject();
  cJSON_AddStringToObject(body, "delta", "hello");
  send_sse_event(&writer, "content", body);
  shutdown(sv[0], SHUT_WR);
  read_to_eof(sv[1], received, sizeof received);
  close(sv[0]);
  close(sv[1]);
  check(!writer.failed, "send_sse_event unexpectedly failed");
  check(!strcmp(received, "event: content\ndata: {\"delta\":\"hello\"}\n\n"),
        "send_sse_event changed its payload: %s", received);
}

#elif defined(HARNESS_HOOKS_SESSION)
#include "../src/harness/session_store.c"

static void session_tests(void) {
  char root[] = "/tmp/motiris-json-hooks-XXXXXX";
  check(mkdtemp(root) != NULL, "mkdtemp failed");
  cJSON *index = empty_index();
  check(index != NULL, "empty_index failed");
  if (index) {
    check(write_index(root, index) == 0, "write_index failed");
    cJSON_Delete(index);
  }
  char path[SESSION_PATH_MAX];
  snprintf(path, sizeof path, "%s/session.json", root);
  FILE *file = fopen(path, "r");
  check(file != NULL, "session index was not written");
  char text[256];
  size_t size = file ? fread(text, 1, sizeof text - 1, file) : 0;
  if (file) fclose(file);
  text[size] = '\0';
  check(!strcmp(text, "{\"version\":1,\"active_session\":\"\",\"sessions\":[]}"),
        "write_index changed JSON: %s", text);
  unlink(path);
  rmdir(root);
}

#elif defined(HARNESS_HOOKS_MCP)
#include "../src/harness/mcp.c"

static MotirisTool *registered_tool;

int motiris_tools_enabled(MotirisAgent *a) {
  (void)a;
  return 1;
}

void motiris_register_tool(MotirisAgent *a, const MotirisTool *tool) {
  (void)a;
  registered_tool = (MotirisTool *)tool;
}

static void raw_write_all(int fd, const char *text) {
  size_t left = strlen(text);
  while (left) {
    ssize_t n = write(fd, text, left);
    if (n > 0) { text += n; left -= (size_t)n; continue; }
    if (n < 0 && errno == EINTR) continue;
    _exit(90);
  }
}

static void raw_read_line(int fd, char *buf, size_t cap) {
  size_t used = 0;
  while (used + 1 < cap) {
    char ch;
    ssize_t n = read(fd, &ch, 1);
    if (n == 1) {
      buf[used++] = ch;
      if (ch == '\n') break;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    _exit(91);
  }
  buf[used] = '\0';
}

static int fake_registered_server(void) {
  char line[4096];
  raw_read_line(STDIN_FILENO, line, sizeof line);
  check(strstr(line, "\"method\":\"initialize\"") != NULL,
        "initialize request changed");
  raw_write_all(STDOUT_FILENO,
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"serverInfo\":{}}}\n");
  raw_read_line(STDIN_FILENO, line, sizeof line);
  check(strstr(line, "\"method\":\"notifications/initialized\"") != NULL,
        "initialized notification changed");
  raw_read_line(STDIN_FILENO, line, sizeof line);
  check(strstr(line, "\"method\":\"tools/list\"") != NULL,
        "tools/list request changed");
  raw_write_all(STDOUT_FILENO,
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":[{"
      "\"name\":\"greet\",\"description\":\"hi\",\"inputSchema\":{"
      "\"type\":\"object\",\"properties\":{\"who\":{\"type\":\"string\"}}"
      "}}]}}\n");
  return failures ? 1 : 0;
}

static pid_t response_server(int fd[2], const char *response) {
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0) return -1;
  pid_t pid = fork();
  if (pid != 0) {
    close(fd[1]);
    return pid;
  }
  close(fd[0]);
  char line[4096];
  raw_read_line(fd[1], line, sizeof line);
  raw_write_all(fd[1], response);
  raw_write_all(fd[1], "\n");
  close(fd[1]);
  _exit(0);
}

static void finish_response_server(McpConn *conn, int fd, pid_t pid) {
  if (conn->wr >= 0) close(conn->wr);
  else if (conn->rd >= 0) close(conn->rd);
  conn->wr = conn->rd = -1;
  (void)fd;
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "MCP response server failed");
}

static void request_test(void) {
  int fd[2];
  pid_t pid = response_server(fd,
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"ok\":true}}");
  check(pid > 0, "could not start request response server");
  if (pid <= 0) return;
  McpConn conn = { .pid = -1, .wr = fd[0], .rd = fd[0], .timeout_s = 2 };
  cJSON *params = cJSON_CreateObject();
  cJSON_AddStringToObject(params, "x", "y");
  char *out = mcp_request(&conn, "initialize", params);
  check_public_string(out, "{\"ok\":true}", "mcp_request result");
  finish_response_server(&conn, fd[0], pid);
}

static void tool_call_test(void) {
  int fd[2];
  pid_t pid = response_server(fd,
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{"
      "\"content\":{\"text\":\"nested\"},\"extra\":1}}");
  check(pid > 0, "could not start tool response server");
  if (pid <= 0) return;
  McpConn conn = { .pid = -1, .wr = fd[0], .rd = fd[0], .timeout_s = 2 };
  McpToolUdata udata = { .conn = &conn };
  snprintf(udata.tname, sizeof udata.tname, "greet");
  char *out = mcp_tool_call("{\"who\":\"world\"}", &udata);
  check_public_string(out,
      "{\"content\":\"{\\\"content\\\":{\\\"text\\\":\\\"nested\\\"},"
      "\\\"extra\\\":1}\"}", "mcp_tool_call result");
  finish_response_server(&conn, fd[0], pid);
}

static void registration_test(void) {
  const char *args[] = { "--harness-mcp-server", NULL };
  int rc = motiris_register_mcp_server((MotirisAgent *)1, "fake",
                                       "/proc/self/exe", args);
  check(rc == 0, "MCP registration failed");
  check(registered_tool != NULL, "MCP tool was not registered");
  if (!registered_tool) return;
  check(!strcmp(registered_tool->parameters,
      "{\"type\":\"object\",\"properties\":{\"who\":{\"type\":\"string\"}}}"),
      "tool parameters changed: %s", registered_tool->parameters);
  check(!hook_owned(registered_tool->parameters),
        "tool parameters retained a hook-owned allocation");
  McpToolUdata *udata = registered_tool->ud;
  mcp_close(udata->conn);
  free(udata);
  free((char *)registered_tool->name);
  free((char *)registered_tool->description);
  free((char *)registered_tool->parameters);
  free(registered_tool);
  registered_tool = NULL;
}

static void mcp_tests(void) {
  request_test();
  check_public_string(mcp_json_error("boom"), "{\"error\":\"boom\"}",
                      "mcp_json_error result");
  tool_call_test();
  registration_test();
}
#else
#error "Select HARNESS_HOOKS_GATEWAY, HARNESS_HOOKS_SESSION, or HARNESS_HOOKS_MCP"
#endif

int main(int argc, char **argv) {
#if defined(HARNESS_HOOKS_MCP)
  if (argc == 2 && !strcmp(argv[1], "--harness-mcp-server"))
    return fake_registered_server();
#else
  (void)argc;
  (void)argv;
#endif
  cJSON_Hooks hooks = { hook_malloc, hook_free };
  cJSON_InitHooks(&hooks);
#if defined(HARNESS_HOOKS_GATEWAY)
  gateway_tests();
#elif defined(HARNESS_HOOKS_SESSION)
  session_tests();
#else
  mcp_tests();
#endif
  /* Every cJSON object and hook allocation must be gone before resetting the
   * process-global hooks. */
  check(hook_live == 0 && hook_allocations == NULL,
        "%zu cJSON hook allocations remain", hook_live);
  if (hook_live || hook_allocations) return 2;
  cJSON_InitHooks(NULL);
  check(hook_owned_libc_frees == 0,
        "%zu hook-owned buffers entered libc free", hook_owned_libc_frees);
  if (!failures) puts("json-harness-hooks: allocator ownership and JSON content passed");
  return failures ? 1 : 0;
}

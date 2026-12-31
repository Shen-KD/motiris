#!/usr/bin/env python3
"""Focused host spawned-curl credential-boundary regression tests."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "motiris"
CANARY = "issue-86-test-canary"


def compact(value):
    return json.dumps(value, separators=(",", ":")).encode("utf-8")


def chat_response(text):
    return compact({"choices": [{"finish_reason": "stop", "message": {
        "role": "assistant", "content": text}}]})


class Provider(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.authorization = []
        self.responses = {}
        self.hits = {}

    def add(self, path, status, body):
        self.responses[path] = (status, body)


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", "0")))
        self.server.authorization.append(self.headers.get("Authorization"))
        self.server.hits[self.path] = self.server.hits.get(self.path, 0) + 1
        status, body = self.server.responses.get(
            self.path, (200, chat_response("spawn auth ok")))
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass


def close_stdin_stdout():
    os.close(0)
    os.close(1)


def execute(command, env, input_text=None, preexec_fn=None):
    proc = subprocess.Popen(
        command, cwd=str(ROOT), env=env,
        stdin=subprocess.PIPE if input_text is not None else subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        encoding="utf-8", errors="replace", start_new_session=True,
        preexec_fn=preexec_fn)
    try:
        stdout, stderr = proc.communicate(input=input_text, timeout=8)
    except subprocess.TimeoutExpired as exc:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        stdout, stderr = proc.communicate()
        raise AssertionError("spawned-curl command timed out\nstdout=%s\nstderr=%s" %
                             (stdout, stderr)) from exc
    return subprocess.CompletedProcess(command, proc.returncode, stdout, stderr)


def invoke(provider, env, key=CANARY, close_stdio=False, url_suffix=""):
    url = ("http://127.0.0.1:%d/v1/chat/completions" % provider.server_port +
           url_suffix)
    command = [str(BINARY), "-p", "spawn security", "-b", url]
    if key is not None:
        command += ["-k", key]
    command += [
        "--transport", "curl", "--no-tools", "--no-plugin", "--max-steps", "1",
    ]
    return execute(command, env,
                   preexec_fn=close_stdin_stdout if close_stdio else None)


def expect_ok(proc):
    if proc.returncode != 0 or proc.stdout != "spawn auth ok\n":
        raise AssertionError("spawned-curl request failed: rc=%d\nstdout=%s\nstderr=%s" %
                             (proc.returncode, proc.stdout, proc.stderr))


def write_executable(path, text):
    path.write_text(text)
    path.chmod(0o700)


def check_unrelated_exec_fds(provider, env, root):
    """Interpose an unrelated fork/exec in the pipe-to-target-exec window."""
    source = root / "exec_probe.c"
    library = root / "exec_probe.so"
    inspector = root / "fd_inspector.py"
    helper = root / "probe-curl"
    source.write_text(r'''#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int cfg_read = -1, cfg_write = -1;
static int in_read = -1, in_write = -1, out_read = -1, out_write = -1;
static int pipe_count;

static void record_pipe(int fds[2]) {
  if (!getenv("SPAWN_FD_MODE")) return;
  if (pipe_count == 0) {
    cfg_read = fds[0];
    cfg_write = fds[1];
  } else if (pipe_count == 1) {
    in_read = fds[0];
    in_write = fds[1];
  } else if (pipe_count == 2) {
    out_read = fds[0];
    out_write = fds[1];
  }
  pipe_count++;
}

int pipe(int fds[2]) {
  static int (*real_pipe)(int[2]);
  if (!real_pipe) real_pipe = dlsym(RTLD_NEXT, "pipe");
  int result = real_pipe(fds);
  if (!result) record_pipe(fds);
  return result;
}

int pipe2(int fds[2], int flags) {
  static int (*real_pipe2)(int[2], int);
  if (!real_pipe2) real_pipe2 = dlsym(RTLD_NEXT, "pipe2");
  int result = real_pipe2(fds, flags);
  if (!result) record_pipe(fds);
  return result;
}

int fcntl(int fd, int cmd, ...) {
  static int (*real_fcntl)(int, int, ...);
  if (!real_fcntl) real_fcntl = dlsym(RTLD_NEXT, "fcntl");
  va_list args;
  va_start(args, cmd);
  int result;
  if (cmd == F_GETFD || cmd == F_GETFL) {
    result = real_fcntl(fd, cmd);
  } else {
    int argument = va_arg(args, int);
    result = real_fcntl(fd, cmd, argument);
  }
  va_end(args);
  if (cmd == F_DUPFD_CLOEXEC && fd == cfg_read && result >= 0)
    cfg_read = result;
  return result;
}

pid_t fork(void) {
  static pid_t (*real_fork)(void);
  if (!real_fork) real_fork = dlsym(RTLD_NEXT, "fork");
  if (out_write >= 0 && getenv("SPAWN_FD_MODE")) {
    char cfg_text[32], in_read_text[32], in_write_text[32];
    char out_read_text[32], out_write_text[32];
    snprintf(cfg_text, sizeof cfg_text, "%d", cfg_read);
    snprintf(in_read_text, sizeof in_read_text, "%d", in_read);
    snprintf(in_write_text, sizeof in_write_text, "%d", in_write);
    snprintf(out_read_text, sizeof out_read_text, "%d", out_read);
    snprintf(out_write_text, sizeof out_write_text, "%d", out_write);
    pid_t pid = real_fork();
    if (pid == 0) {
      char *child_argv[] = {
        "python3", getenv("SPAWN_FD_INSPECTOR"), getenv("SPAWN_FD_MODE"),
        getenv("SPAWN_FD_REPORT"), getenv("SPAWN_FD_DONE"), cfg_text,
        in_read_text, in_write_text, out_read_text, out_write_text, NULL
      };
      execvp("python3", child_argv);
      _exit(125);
    }
    out_write = -1;
  }
  return real_fork();
}
''')
    build = subprocess.run([
        "cc", "-shared", "-fPIC", "-O2", "-Wall", "-Wextra", "-Werror",
        "-o", str(library), str(source), "-ldl",
    ], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if build.returncode:
        raise AssertionError("could not build fd probe:\n" + build.stderr)
    # ASan must precede an interposer when the executable is sanitizer-linked.
    # Keep the normal build's preload unchanged and do not invoke recursive make.
    preloads = []
    linked = subprocess.run(["ldd", str(BINARY)], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    for line in linked.stdout.splitlines():
        if "libasan.so" in line and "=>" in line:
            preloads.append(line.split("=>", 1)[1].strip().split(" ", 1)[0])
    preloads.append(str(library))
    write_executable(inspector, '''#!/usr/bin/env python3
import json, os, select, sys, time
(mode, report, done, cfg_text, in_read_text, in_write_text,
 out_read_text, out_write_text) = sys.argv[1:]
descriptors = {
    "config-read": int(cfg_text),
    "input-read": int(in_read_text),
    "input-write": int(in_write_text),
    "output-read": int(out_read_text),
    "output-write": int(out_write_text),
}
result = {"mode": mode, "inherited": []}
for name, fd in descriptors.items():
    try:
        os.set_blocking(fd, False)
        result["inherited"].append(name)
    except OSError:
        pass
if mode == "read":
    for label, name in (("config_bytes", "config-read"),
                        ("request_bytes", "input-read")):
        result[label] = 0
        fd = descriptors[name]
        if name in result["inherited"] and select.select([fd], [], [], 2.0)[0]:
            try:
                result[label] = len(os.read(fd, 4096))
            except BlockingIOError:
                pass
else:
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline and not os.path.exists(done):
        time.sleep(0.01)
    result["clean_eof"] = os.path.exists(done)
with open(report, "w") as stream:
    json.dump(result, stream)
''')
    write_executable(helper, '''#!/usr/bin/env python3
import os, sys, time
args = sys.argv[1:]
mode = os.environ["SPAWN_FD_MODE"]
if mode == "hold":
    path = args[args.index("--config") + 1]
    with open(path, "rb") as stream:
        while stream.read(4096):
            pass
    sys.stdin.buffer.read()
    with open(os.environ["SPAWN_FD_DONE"], "w") as done:
        done.write("done")
else:
    deadline = time.monotonic() + 3.0
    while time.monotonic() < deadline and not os.path.exists(os.environ["SPAWN_FD_REPORT"]):
        time.sleep(0.01)
sys.stdin.buffer.read()
body = b'{"choices":[{"finish_reason":"stop","message":{"role":"assistant","content":"spawn auth ok"}}]}'
sys.stdout.buffer.write(body + b"\\n__MOTIRIS_HTTP_STATUS__:200")
''')
    failures = []
    for mode in ("read", "hold"):
        report = root / ("fd-" + mode + ".json")
        done = root / ("fd-" + mode + ".done")
        probe_env = env.copy()
        probe_env.update({
            "MOTIRIS_API_KEY": CANARY,
            "MOTIRIS_CURL": str(helper),
            "LD_PRELOAD": ":".join(preloads),
            "SPAWN_FD_TARGET": str(helper),
            "SPAWN_FD_INSPECTOR": str(inspector),
            "SPAWN_FD_MODE": mode,
            "SPAWN_FD_REPORT": str(report),
            "SPAWN_FD_DONE": str(done),
        })
        expect_ok(invoke(provider, probe_env))
        observed = json.loads(report.read_text())
        if observed["inherited"]:
            failures.append(mode + " unrelated exec inherited pipe fds: " +
                            ",".join(observed["inherited"]))
        if mode == "read" and (observed["config_bytes"] or
                               observed["request_bytes"]):
            failures.append("unrelated exec read config or request bytes")
        if mode == "hold" and not observed["clean_eof"]:
            failures.append("unrelated exec held a pipe writer open and delayed EOF")
    if failures:
        raise AssertionError("; ".join(failures))


def check_async_safe_child(provider, env, root):
    """Reject non-async-signal-safe curl setup calls after fork."""
    source = root / "async_probe.c"
    library = root / "async_probe.so"
    report = root / "async-probe.txt"
    source.write_text(r'''#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int after_fork, report_fd = -1;
static int (*real_execvpe)(const char *, char *const [], char *const []);
static pid_t (*real_fork)(void);

static void mark(const char *text, size_t length) {
  if (after_fork && report_fd >= 0) {
    ssize_t written = write(report_fd, text, length);
    (void)written;
  }
}

__attribute__((constructor)) static void init(void) {
  real_execvpe = dlsym(RTLD_NEXT, "execvpe");
  real_fork = dlsym(RTLD_NEXT, "fork");
  const char *path = getenv("SPAWN_UNSAFE_REPORT");
  if (path) report_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
}

int execvpe(const char *file, char *const argv[], char *const envp[]) {
  mark("execvpe\n", 8);
  return real_execvpe(file, argv, envp);
}

pid_t fork(void) {
  pid_t result = real_fork();
  if (!result) after_fork = 1;
  return result;
}
''')
    build = subprocess.run([
        "cc", "-shared", "-fPIC", "-O2", "-Wall", "-Wextra", "-Werror",
        "-o", str(library), str(source), "-ldl",
    ], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if build.returncode:
        raise AssertionError("could not build async-safety probe:\n" + build.stderr)
    preloads = []
    linked = subprocess.run(["ldd", str(BINARY)], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    for line in linked.stdout.splitlines():
        if "libasan.so" in line and "=>" in line:
            preloads.append(line.split("=>", 1)[1].strip().split(" ", 1)[0])
    preloads.append(str(library))
    probe_env = env.copy()
    probe_env.update({
        "MOTIRIS_CURL": "curl",
        "LD_PRELOAD": ":".join(preloads),
        "SPAWN_UNSAFE_REPORT": str(report),
    })
    expect_ok(invoke(provider, probe_env))
    unsafe = report.read_text() if report.exists() else ""
    if unsafe:
        raise AssertionError("unsafe calls after fork: " + repr(unsafe))


def check_secret_argv(provider, env, root):
    """Keep selected credentials out of every raw spawned-curl argv entry."""
    source = root / "argv_recorder.c"
    recorder = root / "argv-recorder"
    source.write_text(r'''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
  const char *path = getenv("SPAWN_ARGV_TRACE");
  if (!path) return 100;
  FILE *stream = fopen(path, "wb");
  if (!stream) return 101;
  for (int i = 0; i < argc; i++) {
    if (fwrite(argv[i], strlen(argv[i]) + 1, 1, stream) != 1) return 102;
  }
  if (fclose(stream)) return 103;
  char input[4096];
  while (read(STDIN_FILENO, input, sizeof input) > 0) {}
  static const char response[] =
      "{\"choices\":[{\"finish_reason\":\"stop\",\"message\":{\"role\":\"assistant\",\"content\":\"spawn auth ok\"}}]}\n"
      "__MOTIRIS_HTTP_STATUS__:200";
  return fputs(response, stdout) == EOF;
}
''')
    build = subprocess.run([
        "cc", "-O2", "-Wall", "-Wextra", "-Werror",
        "-o", str(recorder), str(source),
    ], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if build.returncode:
        raise AssertionError("could not build argv recorder:\n" + build.stderr)

    failures = []

    # Linux ends a shebang at LF, not CR. A CR-prefixed optional argument must
    # therefore be scanned all the way to LF before the native recorder can run.
    cr_helper = root / "shebang-cr"
    write_executable(cr_helper, "#!" + str(recorder) + " \r" + CANARY + "\n")
    trace = root / "shebang-cr-argv.bin"
    probe_env = env.copy()
    probe_env.update({
        "PATH": "/usr/bin:/bin",
        "MOTIRIS_API_KEY": CANARY,
        "MOTIRIS_CURL": str(cr_helper),
        "SPAWN_ARGV_TRACE": str(trace),
    })
    proc = invoke(provider, probe_env, key=None)
    observed = trace.read_bytes() if trace.exists() else b""
    if CANARY.encode() in observed:
        failures.append("shebang-cr-argv")
    elif (proc.returncode <= 0 or trace.exists() or
          "curl arguments would expose the selected credential" not in proc.stderr):
        failures.append("shebang-cr-argv-not-fail-closed")

    for length in range(1, 8):
        secret = "ABCDEFG"[:length]
        for kind in ("url", "executable"):
            label = "%s-short-%d" % (kind, length)
            trace = root / (label + ".bin")
            probe_env = env.copy()
            probe_env.update({
                "PATH": "/usr/bin:/bin",
                "MOTIRIS_API_KEY": secret,
                "SPAWN_ARGV_TRACE": str(trace),
            })
            url_suffix = ""
            if kind == "url":
                probe_env["MOTIRIS_CURL"] = str(recorder)
                url_suffix = "?api_key=" + secret
            else:
                directory = root / ("executable-" + secret)
                directory.mkdir()
                executable = directory / "curl"
                executable.symlink_to(recorder)
                probe_env["MOTIRIS_CURL"] = str(executable)
            proc = invoke(provider, probe_env, key=None,
                          url_suffix=url_suffix)
            if kind == "url":
                expect_ok(proc)
                if secret.encode() in trace.read_bytes():
                    failures.append(label)
            elif (proc.returncode <= 0 or trace.exists() or
                  "curl arguments would expose the selected credential"
                  not in proc.stderr):
                failures.append(label + "-not-fail-closed")
    # A native interpreter observes the script path which the kernel inserts
    # between its own argv[0] and curl's explicit --config arguments.
    shebang_directory = root / ("shebang-" + CANARY)
    shebang_directory.mkdir()
    shebang_helper = shebang_directory / "curl"
    write_executable(shebang_helper, "#!" + str(recorder) + "\n")
    trace = root / "shebang-final-script-argv.bin"
    probe_env = env.copy()
    probe_env.update({
        "PATH": "/usr/bin:/bin",
        "MOTIRIS_API_KEY": CANARY,
        "MOTIRIS_CURL": str(shebang_helper),
        "SPAWN_ARGV_TRACE": str(trace),
    })
    proc = invoke(provider, probe_env, key=None)
    observed = trace.read_bytes().split(b"\0") if trace.exists() else []
    if str(shebang_helper).encode() in observed:
        failures.append("shebang-final-script-argv")
    elif (proc.returncode <= 0 or trace.exists() or
          "curl arguments would expose the selected credential" not in proc.stderr):
        failures.append("shebang-final-script-argv-not-fail-closed")

    # The kernel also inserts the interpreter path and its one optional argument
    # into the final argv. Record that native argv rather than inferring it.
    for kind in ("interpreter", "argument"):
        directory = root / ("shebang-" + kind)
        directory.mkdir()
        helper = directory / "curl"
        if kind == "interpreter":
            interpreter_directory = directory / CANARY
            interpreter_directory.mkdir()
            interpreter = interpreter_directory / "recorder"
            interpreter.symlink_to(recorder)
            shebang = str(interpreter)
        else:
            shebang = str(recorder) + " " + CANARY
        write_executable(helper, "#!" + shebang + "\n")
        trace = root / ("shebang-final-" + kind + "-argv.bin")
        probe_env = env.copy()
        probe_env.update({
            "PATH": "/usr/bin:/bin",
            "MOTIRIS_API_KEY": CANARY,
            "MOTIRIS_CURL": str(helper),
            "SPAWN_ARGV_TRACE": str(trace),
        })
        proc = invoke(provider, probe_env, key=None)
        observed = trace.read_bytes() if trace.exists() else b""
        if CANARY.encode() in observed:
            failures.append("shebang-final-" + kind + "-argv")
        elif (proc.returncode <= 0 or trace.exists() or
              "curl arguments would expose the selected credential" not in proc.stderr):
            failures.append("shebang-final-" + kind + "-argv-not-fail-closed")

    # Linux recursively expands a script interpreter. A native recorder at the
    # end of that chain observes the secret optional argument from the inner
    # script even though the outer script's own shebang contains no credential.
    nested_directory = root / "shebang-nested-script"
    nested_directory.mkdir()
    inner = nested_directory / "inner"
    outer = nested_directory / "outer"
    write_executable(inner, "#!" + str(recorder) + " " + CANARY + "\n")
    write_executable(outer, "#!" + str(inner) + "\n")
    trace = root / "shebang-nested-script-argv.bin"
    probe_env = env.copy()
    probe_env.update({
        "PATH": "/usr/bin:/bin",
        "MOTIRIS_API_KEY": CANARY,
        "MOTIRIS_CURL": str(outer),
        "SPAWN_ARGV_TRACE": str(trace),
    })
    proc = invoke(provider, probe_env, key=None)
    observed = trace.read_bytes() if trace.exists() else b""
    if CANARY.encode() in observed:
        failures.append("shebang-nested-script-argv")
    elif (proc.returncode <= 0 or trace.exists() or
          "curl arguments would expose the selected credential" not in proc.stderr):
        failures.append("shebang-nested-script-argv-not-fail-closed")

    if failures:
        raise AssertionError(
            "spawned-curl argv/executable credential checks failed: " +
            ", ".join(failures))


def main():
    if not BINARY.is_file():
        raise AssertionError("build motiris before running spawned-curl tests")

    provider = Provider()
    thread = threading.Thread(target=provider.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix="motiris-spawn-security-") as tmp:
            root = Path(tmp)
            env = {key: value for key, value in os.environ.items()
                   if not key.startswith("MOTIRIS_")}
            env.update({
                "HOME": str(root), "MOTIRIS_HOME": str(root),
                "NO_PROXY": "127.0.0.1,localhost",
                "no_proxy": "127.0.0.1,localhost",
            })

            # The secure channel must preserve real curl's authenticated request.
            expect_ok(invoke(provider, env))
            if provider.authorization != ["Bearer " + CANARY]:
                raise AssertionError("real curl did not receive exactly one test credential")

            # Closed standard descriptors must not alias the protected config fd.
            closed = invoke(provider, env, close_stdio=True)
            if (closed.returncode or
                    provider.authorization != ["Bearer " + CANARY] * 2):
                raise AssertionError(
                    "authenticated spawned-curl failed with stdin/stdout closed: "
                    "rc=%d\nstderr=%s\nrequests=%d" %
                    (closed.returncode, closed.stderr, len(provider.authorization)))

            checks = {
                "fds": check_unrelated_exec_fds,
                "async": check_async_safe_child,
                "argv": check_secret_argv,
            }
            selected = sys.argv[1:] or list(checks)
            unknown = [name for name in selected if name not in checks]
            if unknown:
                raise AssertionError("unknown focused checks: " + ",".join(unknown))
            for name in selected:
                checks[name](provider, env, root)

            # Observe exactly what the spawned process can see without printing the
            # recorded payload on failure. Only a synthetic canary is used.
            trace = root / "trace.json"
            helper = root / "recording-curl"
            write_executable(helper, """#!/usr/bin/env python3
import json, os, sys
with open(os.environ["SPAWN_TRACE"], "w") as stream:
    json.dump({"argv": sys.argv[1:], "env": dict(os.environ)}, stream)
sys.stdin.buffer.read()
body = b'{"choices":[{"finish_reason":"stop","message":{"role":"assistant","content":"spawn auth ok"}}]}'
sys.stdout.buffer.write(body + b"\\n__MOTIRIS_HTTP_STATUS__:200")
""")
            observed_env = env.copy()
            observed_env.update({
                "MOTIRIS_CURL": str(helper), "SPAWN_TRACE": str(trace),
            })
            expect_ok(invoke(provider, observed_env))
            observed = json.dumps(json.loads(trace.read_text()))
            if CANARY in observed:
                raise AssertionError(
                    "spawned curl exposed the test canary in argv or environment")

            # Every provider credential is excluded by name, independently of
            # which credential (if any) supplies the Authorization header. The
            # selected value is also scrubbed from arbitrary copied variables.
            env_failures = []
            provider_secrets = {
                "MOTIRIS_API_KEY": "issue-86-default-provider-secret",
                "ISSUE_86_PROVIDER_KEY": "issue-86-custom-provider-secret",
            }
            cli_secret = "issue-86-distinct-cli-secret"

            def check_secret_env(label, secret_env, selected=None):
                expect_ok(invoke(provider, secret_env,
                                 key=selected if label == "cli-override" else None))
                record = json.loads(trace.read_text())
                secrets = list(provider_secrets.values())
                if selected is not None:
                    secrets.append(selected)
                leaked = [name for name, value in record["env"].items()
                          if any(secret in value for secret in secrets)]
                argv = json.dumps(record["argv"])
                if leaked or any(secret in argv for secret in secrets):
                    env_failures.append(
                        "%s leaked provider credentials through: %r" %
                        (label, leaked))
                for name in ("PATH", "HOME", "MOTIRIS_CURL", "SPAWN_TRACE",
                             "NO_PROXY", "no_proxy", "CURL_CA_BUNDLE",
                             "ISSUE_86_KEEP"):
                    if record["env"].get(name) != secret_env[name]:
                        env_failures.append(
                            "%s lost functional environment %s" % (label, name))

            # A CLI-selected key must not leave either old provider key behind.
            (root / "config.json").write_text(
                json.dumps({"api_key_env": "ISSUE_86_PROVIDER_KEY"}))
            cli_env = observed_env.copy()
            cli_env.update(provider_secrets)
            cli_env.update({
                "CURL_CA_BUNDLE": str(root / "cli-ca-bundle"),
                "ISSUE_86_KEEP": "retain-me",
            })
            check_secret_env("cli-override", cli_env, selected=cli_secret)

            # Use distinct default and custom api_key_env values so a passing
            # check cannot depend on the selected secret matching both variables.
            for label, key_env in (("default", None),
                                   ("custom", "ISSUE_86_PROVIDER_KEY")):
                if key_env:
                    (root / "config.json").write_text(
                        json.dumps({"api_key_env": key_env}))
                elif (root / "config.json").exists():
                    (root / "config.json").unlink()
                secret_env = observed_env.copy()
                secret_env.update(provider_secrets)
                selected = provider_secrets[key_env or "MOTIRIS_API_KEY"]
                secret_env.update({
                    "ISSUE_86_SECRET_COPY": "prefix-" + selected + "-suffix",
                    "CURL_CA_BUNDLE": str(root / (label + "-ca-bundle")),
                    "ISSUE_86_KEEP": "retain-me",
                })
                check_secret_env(label, secret_env)

            # A provider with no api_key_env is explicitly keyless even when
            # credentials are present in the parent environment.
            (root / "config.json").write_text(json.dumps({
                "providers": [{
                    "name": "keyless", "model": "keyless-model",
                    "base_url": "http://127.0.0.1:%d/v1/chat/completions" %
                                provider.server_port,
                }],
            }))
            keyless_env = observed_env.copy()
            keyless_env.update(provider_secrets)
            keyless_env.update({
                "CURL_CA_BUNDLE": str(root / "keyless-ca-bundle"),
                "ISSUE_86_KEEP": "retain-me",
            })
            check_secret_env("keyless", keyless_env)
            if env_failures:
                raise AssertionError("; ".join(env_failures))

            # Every non-empty selected secret must be scrubbed wherever embedded,
            # including all short lengths. Empty secrets disable value filtering.
            for label, secret in (
                    *[("short-%d" % length, "ABCDEFG"[:length])
                      for length in range(1, 8)],
                    ("empty", ""), ("long", CANARY)):
                if (root / "config.json").exists():
                    (root / "config.json").unlink()
                boundary_env = observed_env.copy()
                boundary_env.update({
                    "PATH": "/usr/bin:/bin",
                    "MOTIRIS_API_KEY": secret,
                    "ISSUE_86_EXACT_SECRET": secret,
                    "ISSUE_86_SECRET_COPY": "prefix-" + secret + "-suffix",
                    "ISSUE_86_KEEP": "retain-me",
                    "CURL_CA_BUNDLE": str(root / "ca-bundle-with-a"),
                })
                expect_ok(invoke(provider, boundary_env, key=None))
                record = json.loads(trace.read_text())
                values = record["env"].values()
                if secret and any(secret in value for value in values):
                    raise AssertionError(label + " secret copy reached child env")
                expected_copy = "prefix-" + secret + "-suffix"
                if not secret and record["env"].get("ISSUE_86_SECRET_COPY") != expected_copy:
                    raise AssertionError(label + " secret over-scrubbed an embedded copy")
                for name in ("PATH", "HOME", "MOTIRIS_CURL", "SPAWN_TRACE",
                             "CURL_CA_BUNDLE", "ISSUE_86_KEEP"):
                    if record["env"].get(name) != boundary_env[name]:
                        raise AssertionError(
                            "%s secret removed functional environment %s" % (label, name))

            # Dedicated CR/LF rejection: the custom key is selected even though
            # MOTIRIS_API_KEY contains a valid canary, and no request may escape.
            (root / "config.json").write_text(
                json.dumps({"api_key_env": "ISSUE_86_PROVIDER_KEY"}))
            for line_break in ("\r", "\n"):
                injected_env = observed_env.copy()
                injected_env.update({
                    "MOTIRIS_API_KEY": CANARY,
                    "ISSUE_86_PROVIDER_KEY": "safe-prefix" + line_break + "injected",
                })
                before = provider.hits.get("/v1/chat/completions", 0)
                rejected = invoke(provider, injected_env, key=None)
                after = provider.hits.get("/v1/chat/completions", 0)
                if (rejected.returncode <= 0 or
                        "authenticated spawn-curl is unsupported" not in rejected.stderr or
                        before != after):
                    raise AssertionError(
                        "CR/LF credential was not rejected before spawning curl")

            # A child which closes stdin before a large request must not kill the
            # parent with SIGPIPE or leave it stuck in a blocking pipe write.
            early_env = env.copy()
            early_env["MOTIRIS_CURL"] = "/bin/false"
            url = "http://127.0.0.1:%d/v1/chat/completions" % provider.server_port
            early = execute([
                str(BINARY), "-b", url, "-k", CANARY, "--transport", "curl",
                "--no-tools", "--no-plugin", "--max-steps", "1",
            ], early_env, input_text="x" * (1024 * 1024))
            if early.returncode <= 0 or "curl" not in early.stderr:
                raise AssertionError(
                    "early curl exit was not a clean transport error: rc=%d\nstderr=%s" %
                    (early.returncode, early.stderr))
            # Match libcurl's status boundary for success-looking error bodies,
            # rate limits, empty responses and malformed error JSON.
            for label, status, payload in (
                    ("choices-500", 500, chat_response("HTTP_500_ACCEPTED")),
                    ("empty-429", 429, b""),
                    ("malformed-500", 500, b"not-json")):
                path = "/" + label
                provider.add(path, status, payload)
                url = "http://127.0.0.1:%d%s" % (provider.server_port, path)
                for backend in ("curl", "libcurl"):
                    proc = execute([
                        str(BINARY), "-p", "status", "-b", url, "-k", CANARY,
                        "--transport", backend, "--no-tools", "--no-plugin",
                        "--max-steps", "1",
                    ], env)
                    expected = "http status %d" % status
                    if (proc.returncode <= 0 or expected not in proc.stderr or
                            proc.stdout):
                        raise AssertionError(
                            "%s did not reject HTTP %d: rc=%d\nstdout=%s\nstderr=%s" %
                            (backend, status, proc.returncode, proc.stdout, proc.stderr))

            # An HTTP failure before any delta must attempt the healthy secondary.
            provider.add("/primary-500", 500, chat_response("must not escape"))
            provider.add("/secondary-200", 200, chat_response("fallback ok"))
            primary = "http://127.0.0.1:%d/primary-500" % provider.server_port
            secondary = "http://127.0.0.1:%d/secondary-200" % provider.server_port
            (root / "config.json").write_text(json.dumps({
                "providers": [
                    {"name": "primary", "model": "bad", "base_url": primary},
                    {"name": "secondary", "model": "good", "base_url": secondary},
                ],
            }))
            fallback = execute([
                str(BINARY), "-p", "fallback", "--transport", "curl",
                "--no-tools", "--no-plugin", "--max-steps", "1",
            ], env)
            if (fallback.returncode or fallback.stdout != "fallback ok\n" or
                    provider.hits.get("/primary-500") != 1 or
                    provider.hits.get("/secondary-200") != 1):
                raise AssertionError(
                    "spawned-curl fallback failed: rc=%d\nstdout=%s\nstderr=%s\nhits=%r" %
                    (fallback.returncode, fallback.stdout, fallback.stderr,
                     provider.hits))

            # Reaping the child must not turn remaining buffered stdout into
            # ECHILD while the parent drains a larger response.
            large_helper = root / "large-curl"
            write_executable(large_helper, """#!/usr/bin/env python3
import json, sys
sys.stdin.buffer.read()
text = "L" * 131072
body = json.dumps({"choices": [{"finish_reason": "stop", "message": {
    "role": "assistant", "content": text}}]}, separators=(",", ":")).encode()
sys.stdout.buffer.write(body + b"\\n__MOTIRIS_HTTP_STATUS__:200")
""")
            large_env = env.copy()
            large_env["MOTIRIS_CURL"] = str(large_helper)
            large = invoke(provider, large_env)
            if large.returncode or large.stdout != "L" * 131072 + "\n":
                raise AssertionError(
                    "large response drain failed: rc=%d, stdout=%d bytes\nstderr=%s" %
                    (large.returncode, len(large.stdout), large.stderr))

            # Preserve a machine-diagnosable child signal rather than collapsing
            # it into an opaque exit code or killing the parent.
            signal_helper = root / "signal-curl"
            write_executable(signal_helper, """#!/usr/bin/env python3
import os, signal, time
time.sleep(0.1)
os.kill(os.getpid(), signal.SIGTERM)
""")
            signal_env = env.copy()
            signal_env["MOTIRIS_CURL"] = str(signal_helper)
            terminated = invoke(provider, signal_env)
            if terminated.returncode <= 0 or "signal 15" not in terminated.stderr:
                raise AssertionError(
                    "child signal was not diagnosed: rc=%d\nstderr=%s" %
                    (terminated.returncode, terminated.stderr))

    finally:
        provider.shutdown()
        provider.server_close()
        thread.join(timeout=5)

    print("spawn-curl security: argv/env, status, fallback, SIGPIPE and signal checks passed")


if __name__ == "__main__":
    main()

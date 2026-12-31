#!/usr/bin/env python3
"""Focused host spawned-curl credential-boundary regression tests."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import signal
import subprocess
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


def execute(command, env, input_text=None):
    proc = subprocess.Popen(
        command, cwd=str(ROOT), env=env,
        stdin=subprocess.PIPE if input_text is not None else subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        encoding="utf-8", errors="replace", start_new_session=True)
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


def invoke(provider, env, key=CANARY):
    url = "http://127.0.0.1:%d/v1/chat/completions" % provider.server_port
    return execute([
        str(BINARY), "-p", "spawn security", "-b", url, "-k", key,
        "--transport", "curl", "--no-tools", "--no-plugin", "--max-steps", "1",
    ], env)


def expect_ok(proc):
    if proc.returncode != 0 or proc.stdout != "spawn auth ok\n":
        raise AssertionError("spawned-curl request failed: rc=%d\nstdout=%s\nstderr=%s" %
                             (proc.returncode, proc.stdout, proc.stderr))


def write_executable(path, text):
    path.write_text(text)
    path.chmod(0o700)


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

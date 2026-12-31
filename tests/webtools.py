#!/usr/bin/env python3
"""Real HTTP integration tests for web_fetch bounds and URL security."""

import json
import os
from pathlib import Path
import re
import resource
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlencode, urlparse

FETCH_CAP = 64 * 1024
FOUR_MIB = 4 * 1024 * 1024
PUBLIC_TEST_IP = "93.184.216.34"
ROOT = Path(__file__).resolve().parent.parent
CANARY = "MOTIRIS-ISSUE-129-LOCAL-CANARY"


class WebHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.hits.append(self.path)
        parsed = urlparse(self.path)
        query = parse_qs(parsed.query)
        if parsed.path == "/redirect":
            # The first hop is reached through the public-address test adapter.
            # The second hop is deliberately private and must never be fetched.
            location = "http://127.0.0.1:{}/canary".format(
                self.server.server_address[1])
            self.send_response(302)
            self.send_header("Location", location)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return

        declared = None
        status = 200
        pace_ms = 0
        stats_delay_ms = 0
        if parsed.path == "/html":
            body = (b"<html><body><h1>Hi there</h1>"
                    b" web ok</body></html>")
            chunk = len(body)
        elif parsed.path == "/bytes":
            length = int(query.get("n", ["0"])[0])
            chunk = int(query.get("chunk", ["16384"])[0])
            status = int(query.get("status", ["200"])[0])
            pace_ms = int(query.get("pace_ms", ["0"])[0])
            stats_delay_ms = int(query.get("stats_delay_ms", ["0"])[0])
            if (length < 0 or length > FOUR_MIB or chunk < 1 or
                    pace_ms < 0 or pace_ms > 100 or
                    stats_delay_ms < 0 or stats_delay_ms > 1000):
                self.send_error(400)
                return
            body = b"A" * length
        elif parsed.path == "/disconnect":
            # A short response with a larger declaration is an unexpected
            # network failure, not an intentional receive-cap truncation.
            body = b"A" * 1024
            declared = 2 * FETCH_CAP
            chunk = len(body)
        elif parsed.path == "/canary":
            body = CANARY.encode()
            chunk = len(body)
        else:
            self.send_error(404)
            return

        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length",
                         str(declared if declared is not None else len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        sent = 0
        try:
            for offset in range(0, len(body), chunk):
                piece = body[offset:offset + chunk]
                written = self.wfile.write(piece)
                sent += len(piece) if written is None else written
                self.wfile.flush()
                if pace_ms:
                    time.sleep(pace_ms / 1000.0)
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            if parsed.path in ("/bytes", "/disconnect"):
                if stats_delay_ms:
                    time.sleep(stats_delay_ms / 1000.0)
                self.server.response_stats.append({
                    "path": self.path,
                    "offered_bytes": len(body),
                    "server_bytes": sent,
                })
        if parsed.path == "/disconnect":
            self.close_connection = True

    def log_message(self, *args):
        pass


class ProxyHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.hits.append(self.path)
        body = b"web_fetch unexpectedly used the proxy"
        self.send_response(502)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class ProviderHandler(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        request = json.loads(self.rfile.read(length))
        messages = request.get("messages", [])
        if messages and messages[-1].get("role") == "tool":
            # Return the actual tool JSON unchanged so the test can inspect the
            # complete bounded result rather than a provider-side summary.
            content = messages[-1].get("content", "")
            self.server.tool_results.append(content)
            reply = {"choices": [{"finish_reason": "stop", "message": {
                "role": "assistant", "content": content}}]}
        else:
            call = {"id": "call_web", "type": "function", "function": {
                "name": "web_fetch",
                "arguments": json.dumps({"url": self.server.target_url})}}
            reply = {"choices": [{"finish_reason": "tool_calls", "message": {
                "role": "assistant", "tool_calls": [call]}}]}
        body = json.dumps(reply).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def start_server(handler):
    server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server, thread


def public_url(web, path, query=None):
    suffix = urlencode(query or {})
    return "http://{}:{}{}{}".format(
        PUBLIC_TEST_IP, web.server_address[1], path,
        "?" + suffix if suffix else "")


def run_fetch(binary, env, provider, url, time_output=None):
    provider.target_url = url
    command = [str(binary), "-p", "fetch", "--transport", "libcurl",
               "--max-steps", "3", "-k", "x"]
    if time_output is not None:
        command = ["/usr/bin/time", "-f", "max_rss_kib=%M", "-o",
                   str(time_output)] + command
    proc = subprocess.run(
        command, cwd=str(ROOT), env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
    if proc.returncode != 0:
        raise AssertionError("motiris rc={}\nstdout={}\nstderr={}".format(
            proc.returncode, proc.stdout, proc.stderr))
    try:
        return json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError("invalid final JSON: {}\nstdout={}\nstderr={}".format(
            exc, proc.stdout, proc.stderr))


def build_adapter(tmp):
    library = tmp / "webtools_net_adapter.so"
    subprocess.run([
        "cc", "-O2", "-std=c11", "-Wall", "-Wextra", "-Werror",
        "-shared", "-fPIC", str(ROOT / "tests/webtools_net_adapter.c"),
        "-o", str(library), "-ldl",
    ], cwd=str(ROOT), check=True)
    return library


def asan_runtime(binary):
    linked = subprocess.run(["ldd", str(binary)], cwd=str(ROOT), text=True,
                            stdout=subprocess.PIPE, check=True, timeout=10)
    match = re.search(r"libasan\.so[^\s]*\s+=>\s+(\S+)", linked.stdout)
    return match.group(1) if match else None


def assert_error_not_truncation(label, result):
    assert "error" in result, (label, result)
    assert "text" not in result, (label, result)
    assert result.get("truncated", False) is not True, (label, result)
    print("webtools: {} remains an error, not truncation ok".format(label),
          flush=True)


def measure_4mib(binary, env, provider, web, tmp):
    # A previous response can finish publishing its statistics after the next
    # measurement starts.  Its byte count must never be used for the 4 MiB case.
    web.response_stats.append({
        "path": "/disconnect",
        "offered_bytes": 1024,
        "server_bytes": FOUR_MIB,
    })
    query = {
        "n": FOUR_MIB, "chunk": 16384, "pace_ms": 1,
        "request_id": "measure-4mib-{}".format(time.time_ns()),
        "stats_delay_ms": 100,
    }
    request_url = public_url(web, "/bytes", query)
    parsed_request = urlparse(request_url)
    request_path = parsed_request.path + "?" + parsed_request.query
    time_output = tmp / "webtools-4mib-time.txt"
    started = time.perf_counter()
    result = run_fetch(binary, env, provider, request_url,
                       time_output=time_output)
    wall = time.perf_counter() - started
    deadline = time.monotonic() + 5
    stats = []
    while not stats and time.monotonic() < deadline:
        stats = [stat for stat in web.response_stats
                 if stat["path"] == request_path]
        if not stats:
            time.sleep(0.001)
    stats = [stat for stat in web.response_stats
             if stat["path"] == request_path]
    assert len(stats) == 1, (request_path, stats)
    peak_rss = None
    for line in time_output.read_text().splitlines():
        if line.startswith("max_rss_kib="):
            peak_rss = int(line.split("=", 1)[1])
    assert peak_rss is not None, time_output.read_text()
    measurement = {
        "response_bytes": FOUR_MIB,
        "chunk_bytes": 16384,
        "client_bytes": len(result.get("text", "")),
        "server_bytes": stats[0]["server_bytes"],
        "wall_seconds": round(wall, 6),
        "peak_rss_kib": peak_rss,
        "truncated": result.get("truncated", False),
    }
    # Emit raw observations before assertions so an independent baseline still
    # yields comparable data when it drains the full response and fails below.
    print("webtools: 4 MiB measurement: " +
          json.dumps(measurement, sort_keys=True), flush=True)
    assert measurement["client_bytes"] == FETCH_CAP, measurement
    assert measurement["truncated"] is True, measurement
    assert 0 < measurement["server_bytes"] <= 4 * FETCH_CAP, measurement
    return measurement


def main():
    measure_only = sys.argv[1:] == ["--measure-only"]
    if not measure_only and sys.argv[1:]:
        raise SystemExit("usage: python3 tests/webtools.py [--measure-only]")
    binary = ROOT / "motiris"
    if not binary.is_file():
        raise AssertionError("build motiris before running webtools tests")

    web, web_thread = start_server(WebHandler)
    provider, provider_thread = start_server(ProviderHandler)
    proxy, proxy_thread = start_server(ProxyHandler)
    web.hits = []
    web.response_stats = []
    provider.tool_results = []
    proxy.hits = []
    servers = ((provider, provider_thread), (proxy, proxy_thread),
               (web, web_thread))
    try:
        with tempfile.TemporaryDirectory(prefix="motiris-webtools-") as tmp:
            tmp = Path(tmp)
            home = tmp / "home"
            config = tmp / "config"
            plugins = tmp / "plugins"
            schemas = tmp / "schemas"
            for directory in (home, config, plugins, schemas):
                directory.mkdir()
            canary_file = tmp / "canary.txt"
            canary_file.write_text(CANARY)
            adapter = build_adapter(tmp)
            (config / "config.json").write_text(json.dumps({
                "transport": "libcurl",
                "base_url": "http://127.0.0.1:{}/v1/chat/completions".format(
                    provider.server_address[1])}))
            env = {key: value for key, value in os.environ.items()
                   if not key.startswith("MOTIRIS_") and
                   key.upper() not in {
                       "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "NO_PROXY",
                   }}
            asan = asan_runtime(binary)
            env.update({"HOME": str(home), "MOTIRIS_HOME": str(config),
                        "MOTIRIS_PLUGIN_DIR": str(plugins),
                        "MOTIRIS_TOOLS_DIR": str(schemas),
                        "LD_PRELOAD": ":".join(
                            ([asan] if asan else []) + [str(adapter)]),
                        "WEBTOOLS_TEST_PUBLIC_IP": PUBLIC_TEST_IP,
                        "WEBTOOLS_TEST_PORT": str(web.server_address[1]),
                        "NO_PROXY": "127.0.0.1,localhost",
                        "no_proxy": "127.0.0.1,localhost"})
            if measure_only:
                # Keep independent before/after measurements comparable and
                # independent of the proxy-canary setup in the full suite.
                for name in ("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
                             "http_proxy", "https_proxy", "all_proxy"):
                    env[name] = ""
            else:
                # Public test traffic is not in NO_PROXY.  A real environment
                # proxy would therefore intercept it unless web_fetch disables
                # CURLOPT_PROXY explicitly.  The local provider remains direct.
                proxy_url = "http://127.0.0.1:{}".format(proxy.server_address[1])
                for name in ("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
                             "http_proxy", "https_proxy", "all_proxy"):
                    env[name] = proxy_url

            if not measure_only:
                port = web.server_address[1]
                cases = [
                    ("file scheme", canary_file.as_uri(), []),
                    ("loopback IPv4", "http://127.0.0.1:{}/canary".format(port), []),
                    ("loopback DNS", "http://localhost:{}/canary".format(port), []),
                    ("public-to-loopback redirect",
                     public_url(web, "/redirect"), ["/redirect"]),
                ]
                failures = []
                for label, url, expected_hits in cases:
                    hit_count = len(web.hits)
                    result_count = len(provider.tool_results)
                    result = run_fetch(binary, env, provider, url)
                    new_results = provider.tool_results[result_count:]
                    new_hits = web.hits[hit_count:]
                    exposed = CANARY in json.dumps(result) or any(
                        CANARY in item for item in new_results)
                    if ("error" not in result or "text" in result or exposed or
                            new_hits != expected_hits):
                        failures.append((label, result, new_hits, new_results))
                    else:
                        print("webtools: {} enforced; hits={} ok".format(
                            label, new_hits), flush=True)
                for label, result, hits, results in failures:
                    print("FAIL {}: result={} hits={} provider_results={}".format(
                        label, result, hits, results), file=sys.stderr)
                if failures:
                    raise AssertionError("{} web_fetch URL canaries failed".format(
                        len(failures)))

                result = run_fetch(binary, env, provider,
                                   public_url(web, "/html"))
                assert result.get("text") == "Hi there web ok", result
                assert result.get("truncated", False) is False, result
                print("webtools: small HTML ok", flush=True)

                # Exercise exact allocation boundaries, byte segmentation and
                # both sides of the 64 KiB cap through real tool calls and GETs.
                cases = [
                    (16383, 16384),
                    (16384, 16384),
                    (16385, 16384),
                    (16384, 1),
                    (32768, 7),
                    (65535, 4096),
                    (65536, 16384),
                    (65537, 8192),
                    (131072, 32768),
                    # The server keeps offering after the cap; motiris must
                    # abort rather than drain the response into the discard.
                    (1048576, 65536),
                    (0, 16384),
                ]
                for length, chunk in cases:
                    result = run_fetch(
                        binary, env, provider, public_url(web, "/bytes", {
                            "n": length, "chunk": chunk,
                        }))
                    expected_length = min(length, FETCH_CAP)
                    expected_text = "A" * expected_length
                    assert result.get("text") == expected_text, (
                        length, chunk, len(result.get("text", "")),
                        expected_length, result.get("error"))
                    assert result.get("truncated", False) is (length > FETCH_CAP), (
                        length, chunk, result.get("truncated"))
                    print("webtools: n={} chunk={} kept={} truncated={} ok".format(
                        length, chunk, len(result["text"]),
                        result.get("truncated", False)), flush=True)

                result = run_fetch(
                    binary, env, provider, public_url(web, "/disconnect"))
                assert_error_not_truncation("unexpected disconnect", result)
                result = run_fetch(
                    binary, env, provider, public_url(web, "/bytes", {
                        "n": FETCH_CAP + 1, "chunk": 8192, "status": 503,
                    }))
                assert_error_not_truncation("HTTP 503 beyond cap", result)

            measure_4mib(binary, env, provider, web, tmp)
            if not measure_only:
                assert not proxy.hits, proxy.hits
                print("webtools: real proxy environment disabled ok", flush=True)
                usage = resource.getrusage(resource.RUSAGE_CHILDREN)
                if sys.platform.startswith("linux"):
                    print("webtools: max child RSS across cases: {} KiB".format(
                        usage.ru_maxrss), flush=True)
    finally:
        for server, thread in servers:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Offline agent-level canaries for the web_fetch URL security boundary."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = Path(__file__).resolve().parent.parent
CANARY = "MOTIRIS-ISSUE-129-LOCAL-CANARY"


class WebHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.hits.append(self.path)
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/canary")
            self.end_headers()
            return
        body = CANARY.encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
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


def run_fetch(binary, env, url):
    proc = subprocess.run(
        [str(binary), "-p", "fetch", "--transport", "libcurl",
         "--max-steps", "3", "-k", "x"],
        cwd=str(ROOT), env=env, text=True, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, timeout=20)
    if proc.returncode != 0:
        raise AssertionError("motiris rc={}\nstdout={}\nstderr={}".format(
            proc.returncode, proc.stdout, proc.stderr))
    try:
        return json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError("invalid final JSON: {}\nstdout={}\nstderr={}".format(
            exc, proc.stdout, proc.stderr))


def main():
    binary = ROOT / "motiris"
    if not binary.is_file():
        raise AssertionError("build motiris before running webtools tests")

    web, web_thread = start_server(WebHandler)
    provider, provider_thread = start_server(ProviderHandler)
    web.hits = []
    provider.tool_results = []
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
            (config / "config.json").write_text(json.dumps({
                "transport": "libcurl",
                "base_url": "http://127.0.0.1:{}/v1/chat/completions".format(
                    provider.server_address[1])}))
            env = {key: value for key, value in os.environ.items()
                   if not key.startswith("MOTIRIS_")}
            env.update({"HOME": str(home), "MOTIRIS_HOME": str(config),
                        "MOTIRIS_PLUGIN_DIR": str(plugins),
                        "MOTIRIS_TOOLS_DIR": str(schemas),
                        "NO_PROXY": "127.0.0.1,localhost",
                        "no_proxy": "127.0.0.1,localhost"})

            port = web.server_address[1]
            cases = [
                ("file scheme", canary_file.as_uri()),
                ("loopback IPv4", "http://127.0.0.1:{}/canary".format(port)),
                ("loopback DNS", "http://localhost:{}/canary".format(port)),
                ("loopback redirect", "http://127.0.0.1:{}/redirect".format(port)),
            ]
            failures = []
            for label, url in cases:
                provider.target_url = url
                hit_count = len(web.hits)
                result_count = len(provider.tool_results)
                result = run_fetch(binary, env, url)
                new_results = provider.tool_results[result_count:]
                exposed = CANARY in json.dumps(result) or any(
                    CANARY in item for item in new_results)
                touched = len(web.hits) != hit_count
                if "error" not in result or "text" in result or exposed or touched:
                    failures.append((label, result, touched, new_results))
                else:
                    print("webtools: {} rejected before canary access ok".format(
                        label), flush=True)
            for label, result, touched, results in failures:
                print("FAIL {}: result={} target_touched={} provider_results={}".format(
                    label, result, touched, results), file=sys.stderr)
            if failures:
                raise AssertionError("{} web_fetch URL canaries failed".format(
                    len(failures)))
    finally:
        for server, thread in ((provider, provider_thread), (web, web_thread)):
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)


if __name__ == "__main__":
    import sys
    main()

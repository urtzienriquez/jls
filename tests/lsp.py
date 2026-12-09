"""A small LSP client, to drive jls in tests."""

import json
import os
import queue
import subprocess
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RLS = os.environ.get("JLS", os.path.join(ROOT, "build", "jls"))


class LspError(Exception):
    pass


def uri(path):
    return "file://" + os.path.abspath(path)


class Client:
    def __init__(self, root=None, options=None, env=None, log=None, utf8=True, caps=None):
        self._diags = {}
        e = dict(os.environ)
        e.update(env or {})
        args = [RLS] + (["--log", log] if log else [])
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=e)
        self.next_id = 1
        self.msgs = queue.Queue()
        self.responses = {}
        self.notifications = []
        threading.Thread(target=self._read, daemon=True).start()
        extra = caps or {}
        caps = {"general": {"positionEncodings": ["utf-8", "utf-16"]}} if utf8 else {}
        caps.update(extra)
        self.init = self.request("initialize", {
            "processId": os.getpid(),
            "rootUri": uri(root) if root else None,
            "capabilities": caps,
            "initializationOptions": options or {},
        })
        self.notify("initialized", {})
        self.versions = {}

    def _read(self):
        f = self.proc.stdout
        while True:
            header = b""
            while not header.endswith(b"\r\n\r\n"):
                c = f.read(1)
                if not c:
                    self.msgs.put(None)
                    return
                header += c
            n = int(header.split(b"Content-Length:")[1].split(b"\r\n")[0])
            self.msgs.put(json.loads(f.read(n)))

    def _send(self, msg):
        msg["jsonrpc"] = "2.0"
        data = json.dumps(msg).encode()
        self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(data) + data)
        self.proc.stdin.flush()

    def _pump(self, timeout):
        m = self.msgs.get(timeout=timeout)
        if m is None:
            raise LspError("rls exited")
        if "id" in m and "method" not in m:
            self.responses[m["id"]] = m
        elif "method" in m:
            self.notifications.append(m)

    def send_request(self, method, params):
        i = self.next_id
        self.next_id += 1
        self._send({"id": i, "method": method, "params": params})
        return i

    def response(self, i, timeout=10):
        end = time.time() + timeout
        while i not in self.responses:
            left = end - time.time()
            if left <= 0:
                raise LspError(f"no response to request {i}")
            try:
                self._pump(left)
            except queue.Empty:
                raise LspError(f"no response to request {i}")
        m = self.responses.pop(i)
        if "error" in m:
            raise LspError(m["error"]["message"])
        return m.get("result")

    def request(self, method, params, timeout=10):
        return self.response(self.send_request(method, params), timeout)

    def respond(self, i, result):
        """answer a request from the server"""
        self._send({"id": i, "result": result})

    def notify(self, method, params):
        self._send({"method": method, "params": params})

    def open(self, path, text=None, language=None):
        if text is None:
            with open(path) as f:
                text = f.read()
        ext = os.path.splitext(path)[1].lower()
        language = language or {".jl": "julia", ".jmd": "juliamarkdown", ".qmd": "quarto", ".jnw": "jnoweb"}.get(ext, "julia")
        self.versions[uri(path)] = 1
        self.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri(path), "languageId": language, "version": 1, "text": text}})
        return uri(path)

    def change(self, path, text, rng=None):
        u = uri(path)
        self.versions[u] = self.versions.get(u, 1) + 1
        ch = {"text": text}
        if rng:
            ch["range"] = rng
        self.notify("textDocument/didChange", {"textDocument": {"uri": u, "version": self.versions[u]},
                                               "contentChanges": [ch]})

    def at(self, path, line, character, **extra):
        p = {"textDocument": {"uri": uri(path)}, "position": {"line": line, "character": character}}
        p.update(extra)
        return p

    def wait_notification(self, method, pred=lambda m: True, timeout=10):
        end = time.time() + timeout
        while True:
            for m in self.notifications:
                if m["method"] == method and pred(m):
                    self.notifications.remove(m)
                    return m
            left = end - time.time()
            if left <= 0:
                raise LspError(f"no {method}")
            try:
                self._pump(left)
            except queue.Empty:
                pass

    def diagnostics(self, path, wait=0.2):
        """the latest diagnostics published for path (None if none yet)"""
        self.drain(wait)
        u = "file://" + os.path.abspath(path)
        latest = None
        for m in list(self.notifications):
            if m["method"] == "textDocument/publishDiagnostics" and m["params"]["uri"] == u:
                latest = m["params"]["diagnostics"]
                self.notifications.remove(m)
        if latest is not None:
            self._diags[u] = latest
        return self._diags.get(u, [])

    def drain(self, seconds=0.2):
        end = time.time() + seconds
        while time.time() < end:
            try:
                self._pump(max(0.01, end - time.time()))
            except queue.Empty:
                pass

    def close(self):
        if self.proc.poll() is not None:
            return
        try:
            self.request("shutdown", None, timeout=3)
            self.notify("exit", None)
            self.proc.wait(timeout=3)
        except Exception:
            self.proc.kill()

"""MCP over HTTP(S), for a server that clients reach over the network: one
console, a session for each client, and files both ways. See README.md."""

import base64
import hashlib
import hmac
import json
import os
import queue
import re
import secrets
import select
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

SESSION_KEPT_S = 24 * 3600
MESSAGE_MAX = 4 << 20
FILE_MAX = 512 << 20
KEEPALIVE_S = 15
FILE_NAME = re.compile(r"[A-Za-z0-9_+-][A-Za-z0-9._+-]{0,99}")


class Session:
    def __init__(self, client, folder):
        self.id = secrets.token_urlsafe(24)
        self.client = client
        self.folder = folder
        self.used = time.monotonic()
        self.busy = 0  # requests under way


class Web:
    """Requests are taken in by threads of their own, but the console belongs
    to the main one: `run` does their work there, one after another"""

    def __init__(self, console, call, claims, address, token, files, cert=None, key=None):
        self.console, self.call, self.claims, self.token = console, call, claims, token
        self.files = Path(files).resolve()
        self.lock = threading.Lock()
        self.sessions = {}
        self.owner = None
        self.jobs = queue.SimpleQueue()
        self.waker, self.woken = socket.socketpair()
        self.woken.setblocking(False)
        self.scheme, self.pin = "http", None
        # Of sessions before a restart, which nobody can get at now
        self.files.mkdir(mode=0o700, parents=True, exist_ok=True)
        for old in self.files.glob("session-*"):
            shutil.rmtree(old, ignore_errors=True)

        host, port = address.rsplit(":", 1)
        handler = type("BoundHandler", (Handler,), {"web": self})
        self.server = Server((host.strip("[]"), int(port)), handler)
        if cert:
            tls = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH)
            tls.load_cert_chain(cert, key)
            # Shaken hands by the thread of the connection, not while accepting
            self.server.socket = tls.wrap_socket(
                self.server.socket, server_side=True, do_handshake_on_connect=False)
            self.scheme, self.pin = "https", pin(cert)

    # Sessions

    def open(self, client):
        s = Session(client, self.files / f"session-{secrets.token_urlsafe(24)}")
        s.folder.mkdir(mode=0o700)
        with self.lock:
            self.sessions[s.id] = s
        return s

    def session(self, id):
        with self.lock:
            if s := self.sessions.get(id):
                s.used = time.monotonic()
            return s

    def close(self, session):
        with self.lock:
            self.sessions.pop(session.id, None)
        self.on_console(lambda: self.end(session))

    def end(self, session):
        if self.owner is session:
            self.console.release()
            self.owner = None
        shutil.rmtree(session.folder, ignore_errors=True)

    def forget_old(self):
        now = time.monotonic()
        with self.lock:
            old = [s for s in self.sessions.values()
                   if not s.busy and now - s.used > SESSION_KEPT_S]
            for s in old:
                del self.sessions[s.id]
        for s in old:
            self.end(s)

    # The console's thread

    def on_console(self, work):
        """Has it done there. The answer: an event, and what holds the result"""
        done, result = threading.Event(), []
        self.jobs.put((work, done, result))
        self.waker.send(b"x")
        return done, result

    def refusal(self, session, name, claims):
        """Why this session can't have that now. Asked before its turn too, so
        that nobody waits for a console that isn't theirs"""
        owner = self.owner
        if owner is None or owner is session or not (claims or name == "release"):
            return None
        return f"the console is in use by {owner.client}, another session"

    def do(self, session, name, claims, message):
        if why := self.refusal(session, name, claims):
            return refused(message, why)
        c = self.console
        if claims:
            self.owner = session  # from now on, for who asks meanwhile
            c.user = session.client
        c.others = self.owner.client if self.owner not in (None, session) else None
        os.chdir(session.folder)  # what relative paths are from
        try:
            return self.call(c, message)
        finally:
            os.chdir(self.files)
            if not c.lock:
                self.owner = None

    def run(self):
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        print(f"MCP on {self.scheme}://{self.server.server_address[0]}:"
              f"{self.server.server_address[1]}/mcp", file=sys.stderr, flush=True)
        c = self.console
        while True:
            left = c.idle_left()
            select.select([self.woken, *c.sources()], [], [],
                          600 if left is None else min(left, 600))
            if c.idle_left() == 0:
                c.release()
                self.owner = None
            try:
                c.pump()
            except Exception as e:  # the next call finds gdb gone
                print(f"{type(e).__name__}: {e}", file=sys.stderr, flush=True)
            self.forget_old()
            try:
                self.woken.recv(4096)
            except BlockingIOError:
                pass
            while not self.jobs.empty():
                work, done, result = self.jobs.get()
                try:
                    result.append(work())
                except Exception as e:
                    print(f"{type(e).__name__}: {e}", file=sys.stderr, flush=True)
                done.set()


def refused(message, why):
    return {"jsonrpc": "2.0", "id": message["id"],
            "result": {"content": [{"type": "text", "text": why}], "isError": True}}


def pin(cert):
    """Of the certificate's key, as curl takes it"""
    pem = subprocess.run(["openssl", "x509", "-in", cert, "-noout", "-pubkey"],
                         check=True, capture_output=True, text=True).stdout
    der = base64.b64decode("".join(pem.strip().split("\n")[1:-1]))
    return "sha256//" + base64.b64encode(hashlib.sha256(der).digest()).decode()


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        e = sys.exc_info()[1]
        if not isinstance(e, OSError):  # gone, or no TLS
            print(f"{client_address[0]}: {type(e).__name__}: {e}", file=sys.stderr, flush=True)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 60  # for a client to say something
    web = None

    def log_message(self, *_):
        pass  # the addresses of files are secret

    def reply(self, code, body=b"", type="text/plain; charset=utf-8", **headers):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self.send_header("Content-Length", str(len(body)))
        if body:
            self.send_header("Content-Type", type)
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        if code >= 400:  # what it still sends isn't read
            self.send_header("Connection", "close")
            self.close_connection = True
        self.end_headers()
        self.wfile.write(body)

    def length(self, most):
        """Of what is sent, or None once refused"""
        try:
            n = int(self.headers["Content-Length"])
        except (TypeError, ValueError):
            self.reply(411, "Content-Length is needed\n")
            return None
        if not 0 <= n <= most:
            self.reply(413, f"at most {most} bytes\n")
            return None
        return n

    def allowed(self):
        given = self.headers.get("Authorization", "")
        if hmac.compare_digest(given.encode(), b"Bearer " + self.web.token.encode()):
            return True
        self.reply(401, "a bearer token is needed\n", WWW_Authenticate="Bearer")
        return False

    # MCP

    def do_POST(self):
        if self.path != "/mcp":
            return self.reply(404, "no such address\n")
        if not self.allowed() or (n := self.length(MESSAGE_MAX)) is None:
            return
        try:
            message = json.loads(self.rfile.read(n))
        except ValueError:
            message = None
        if not isinstance(message, dict):
            return self.reply(400, "one JSON-RPC message is needed\n")
        method = message.get("method")
        if method == "initialize":
            info = (message.get("params") or {}).get("clientInfo") or {}
            client = f"{str(info.get('name', 'a client'))[:40]} at {self.client_address[0]}"
            s = self.web.open(client)
            return self.json(self.web.call(None, message), Mcp_Session_Id=s.id)
        s = self.web.session(self.headers.get("Mcp-Session-Id", ""))
        if not s:
            return self.reply(404, "no such session: initialize\n")
        if "id" not in message:
            return self.reply(202)
        if method != "tools/call":
            return self.json(self.web.call(None, message))
        self.tool(s, message)

    def json(self, message, **headers):
        self.reply(200, json.dumps(message), "application/json", **headers)

    def tool(self, s, message):
        params = message.get("params") or {}
        name = params.get("name")
        if name == "files":
            return self.json({"jsonrpc": "2.0", "id": message["id"], "result": {
                "content": [{"type": "text", "text": self.files_text(s)}]}})
        claims = self.web.claims(name)
        if why := self.web.refusal(s, name, claims):
            return self.json(refused(message, why))
        # An event stream, as it may take minutes: comments keep it open
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.close_connection = True
        self.end_headers()
        with self.web.lock:
            s.busy += 1
        try:
            done, result = self.web.on_console(
                lambda: self.web.do(s, name, claims, message))
            while not done.wait(KEEPALIVE_S):
                self.wfile.write(b": working\n\n")
            reply = result[0] if result else {
                "jsonrpc": "2.0", "id": message["id"],
                "error": {"code": -32603, "message": "it failed, see the server's log"}}
            self.wfile.write(b"event: message\ndata: " + json.dumps(reply).encode() + b"\n\n")
        finally:
            with self.web.lock:
                s.busy -= 1
                s.used = time.monotonic()

    def do_DELETE(self):
        if self.path != "/mcp":
            return self.reply(404, "no such address\n")
        if not self.allowed():
            return
        if s := self.web.session(self.headers.get("Mcp-Session-Id", "")):
            self.web.close(s)
        self.reply(200 if s else 404)

    # Files. The address is what lets one in: whoever runs curl for an agent
    # has no token

    def files_text(self, s):
        host = self.headers.get("Host", "HOST")
        url = f"{self.web.scheme}://{host}/files/{s.folder.name}/"
        # The key is checked, though the certificate has nobody to vouch for it
        curl = "curl -f" + (f" -k --pinnedpubkey '{self.web.pin}'" if self.web.pin else "")
        kept = "\n".join(f"  {p.name} ({p.stat().st_size} bytes)"
                         for p in sorted(s.folder.iterdir()) if p.is_file())
        return (f"Send: {curl} -T build.dol {url}\n"
                f"Fetch: {curl} -O {url}blam.core\n"
                "Then give tools the bare name. The address is for this session only,"
                " and the files go when it ends.\n\n"
                + ("Here now:\n" + kept if kept else "No files yet."))

    def file(self):
        """The session's file this is about, or None once refused"""
        parts = self.path.split("/")
        with self.web.lock:
            folders = {s.folder.name: s for s in self.web.sessions.values()}
        if len(parts) == 4 and parts[1] == "files" and parts[2] in folders \
                and FILE_NAME.fullmatch(parts[3]):
            s = folders[parts[2]]
            s.used = time.monotonic()
            return s.folder / parts[3]
        self.reply(404, "no such address, or not a plain file name\n")
        return None

    def do_PUT(self):
        if not (path := self.file()) or (n := self.length(FILE_MAX)) is None:
            return
        part = path.with_name(f".{secrets.token_hex(8)}.part")
        try:
            with open(part, "wb") as f:
                left = n
                while left and (data := self.rfile.read(min(left, 1 << 20))):
                    f.write(data)
                    left -= len(data)
            if left:
                raise ConnectionError("cut off")
            part.replace(path)
        finally:
            part.unlink(missing_ok=True)
        self.reply(201, f"{path.name}: {n} bytes\n")

    def do_GET(self):
        if self.path == "/mcp":
            return self.reply(405, "nothing is sent unasked\n", Allow="POST, DELETE")
        if self.path == "/healthz":
            return self.reply(200, "ok\n")
        if not (path := self.file()):
            return
        try:
            f = open(path, "rb")
        except OSError:
            return self.reply(404, "no such file\n")
        with f:
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(os.fstat(f.fileno()).st_size))
            self.end_headers()
            shutil.copyfileobj(f, self.wfile)

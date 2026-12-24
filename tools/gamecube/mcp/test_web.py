#!/usr/bin/env python3
"""MCP over HTTPS, with a console that isn't there."""

import contextlib
import http.client
import json
import re
import ssl
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

import server
from web import Web

TOKEN = "a-token-for-the-test"


class FakeConsole:
    """Takes the lock as the real one does"""
    power_name = "none"

    def __init__(self):
        self.lock = self.gdb = self.program = self.user = self.others = None
        self.idle, self.released, self.held = None, 0, threading.Event()

    def claim(self):
        self.lock = self.lock or object()

    def release(self):
        self.lock, self.idle = None, None
        self.released += 1
        return "released"

    def idle_left(self):
        return self.idle

    def sources(self):
        return []

    def pump(self, seconds=0.0):
        pass

    def status(self):
        return {"on": True}

    def log_end(self):
        return 0

    def press(self, names, ms, gap_ms):
        if names == ["WAIT"]:
            self.held.wait(10)

    def core_dump(self, path):
        Path(path).write_bytes(b"core")
        self.program = path
        return "dumped"


class WebTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        cert, key = f"{cls.dir.name}/c.pem", f"{cls.dir.name}/k.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                        "ec_paramgen_curve:prime256v1", "-nodes", "-subj", "/CN=test",
                        "-addext", "subjectAltName=IP:127.0.0.1", "-days", "2",
                        "-out", cert, "-keyout", key], check=True, capture_output=True)
        cls.tls = ssl.create_default_context(cafile=cert)
        cls.console = FakeConsole()
        server.add_files_tool()
        stale = Path(cls.dir.name, "files", "session-old")
        stale.mkdir(parents=True)
        cls.web = Web(cls.console, lambda c, m: server.handle(c, json.dumps(m)),
                      lambda name: name in server.TOOLS and server.TOOLS[name][1],
                      "127.0.0.1:0", TOKEN, f"{cls.dir.name}/files", cert, key)
        assert not stale.exists()
        cls.port = cls.web.server.server_address[1]
        threading.Thread(target=cls.web.run, daemon=True).start()

    def ask(self, verb, path, body=None, **headers):
        c = http.client.HTTPSConnection("127.0.0.1", self.port, context=self.tls, timeout=15)
        with contextlib.closing(c):
            c.request(verb, path, body, {k.replace("_", "-"): v for k, v in headers.items()})
            r = c.getresponse()
            return r, r.read()

    def send(self, session, message, token=TOKEN):
        headers = {"Authorization": f"Bearer {token}"}
        if session:
            headers["Mcp_Session_Id"] = session
        return self.ask("POST", "/mcp", json.dumps({"jsonrpc": "2.0"} | message), **headers)

    def start(self, name):
        r, body = self.send(None, {"id": 1, "method": "initialize",
                                   "params": {"clientInfo": {"name": name}}})
        self.assertEqual(r.status, 200)
        self.assertIn("`files` first", json.loads(body)["result"]["instructions"])
        return r.headers["Mcp-Session-Id"]

    def tool(self, session, name, **arguments):
        r, body = self.send(session, {"id": 2, "method": "tools/call",
                                      "params": {"name": name, "arguments": arguments}})
        self.assertEqual(r.status, 200)
        if r.headers["Content-Type"] == "text/event-stream":
            body = re.search(rb"^data: (.*)$", body, re.M)[1]
        result = json.loads(body)["result"]
        return result["content"][0]["text"], result.get("isError", False)

    def test_login(self):
        for token in ("", "wrong", TOKEN + "x"):
            self.assertEqual(self.send(None, {"id": 1, "method": "initialize"}, token)[0].status, 401)
        self.assertEqual(self.send("nobody", {"id": 1, "method": "ping"})[0].status, 404)
        self.assertEqual(self.ask("GET", "/mcp")[0].status, 405)
        s = self.start("a")
        self.assertEqual(self.send(s, {"method": "notifications/initialized"})[0].status, 202)
        tools = json.loads(self.send(s, {"id": 3, "method": "tools/list"})[1])["result"]["tools"]
        self.assertIn("files", [t["name"] for t in tools])
        self.assertTrue(all(len(t["description"]) for t in tools))

    def test_one_at_a_time(self):
        a, b = self.start("first"), self.start("second")
        self.console.held.clear()
        waiting = threading.Thread(target=self.tool, args=(a, "press"), kwargs={"buttons": ["WAIT"]})
        waiting.start()
        while not self.web.owner:
            time.sleep(0.01)
        # Told at once, not once the first is through
        said, error = self.tool(b, "press", buttons=["A"])
        self.assertTrue(error)
        self.assertIn("in use by first at 127.0.0.1", said)
        self.assertTrue(self.tool(b, "release")[1])
        self.console.held.set()
        waiting.join()

        # Others may look, which doesn't make it theirs, nor show the address
        self.tool(a, "core_dump", path="x.core")
        state = json.loads(self.tool(b, "status")[0])
        self.assertEqual((state["ours"], state["in_use_by"], state["program"]),
                         (False, "first at 127.0.0.1", "x.core"))
        self.assertTrue(json.loads(self.tool(a, "status")[0])["ours"])
        self.assertTrue(self.tool(b, "press", buttons=["A"])[1])

        # Free with the end of the session
        before = self.console.released
        self.assertEqual(self.ask("DELETE", "/mcp", Authorization=f"Bearer {TOKEN}",
                                  Mcp_Session_Id=a)[0].status, 200)
        self.assertFalse(self.tool(b, "press", buttons=["A"])[1])
        self.assertEqual(self.console.released, before + 1)
        # And when idle
        self.console.idle = 0
        self.web.on_console(lambda: None)[0].wait(5)
        self.assertFalse(self.tool(a := self.start("third"), "press", buttons=["A"])[1])
        self.assertFalse(self.tool(a, "release")[1])
        self.assertIsNone(self.web.owner)

    def test_files(self):
        a, b = self.start("a"), self.start("b")
        said, _ = self.tool(a, "files")
        folder = Path(self.dir.name, "game.dol")
        folder.write_bytes(b"\0" * 3_000_000)
        # As told, by curl: its pin has to match
        send = re.search(r"Send: (.*)", said)[1].replace("build.dol", str(folder))
        subprocess.run(send, shell=True, check=True, capture_output=True)
        wrong = re.sub("sha256//.", "sha256//!", send)
        self.assertNotEqual(subprocess.run(wrong, shell=True, capture_output=True).returncode, 0)
        self.assertIn("game.dol (3000000 bytes)", self.tool(a, "files")[0])
        self.assertIn("No files yet", self.tool(b, "files")[0])

        self.assertFalse(self.tool(a, "core_dump", path="blam.core")[1])
        at = re.search(r"https://[^/]*(/files/\S+/)", said)[1]
        r, body = self.ask("GET", at + "blam.core")
        self.assertEqual((r.status, body), (200, b"core"))
        for path in (at + "..", at + "a/b", at + ".x", at + "%2e%2e", "/files/session-x/blam.core",
                     at + "none"):
            self.assertEqual(self.ask("GET", path)[0].status, 404, path)
        self.assertEqual(self.ask("PUT", at + "../x", b"x")[0].status, 404)

        self.tool(a, "release")
        self.ask("DELETE", "/mcp", Authorization=f"Bearer {TOKEN}", Mcp_Session_Id=a)
        self.web.on_console(lambda: None)[0].wait(5)
        self.assertEqual(self.ask("GET", at + "blam.core")[0].status, 404)
        self.assertEqual(len(list(self.web.files.glob(at.split("/")[2]))), 0)


if __name__ == "__main__":
    unittest.main()

"""Switch through a live agent tree without interrupting sibling work."""
from pathlib import Path
import http.server
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import threading

from loopback import LoopbackServer
from test_tui_approval import call, terminal
from test_tui_graphics import receive


START = "Start reviewer and watcher"


def message(text):
    return {"type": "message", "role": "assistant",
            "content": [{"type": "output_text", "text": text}]}


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def event(self, value):
        self.wfile.write(("data: " + json.dumps(value) + "\n\n").encode())
        self.wfile.flush()

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        item = request["input"][-1]
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if item.get("content") == START:
            output = [call("spawn", name, {"name": name, "message": task}) for name, task in
                      (("reviewer", "Review the note"), ("watcher", "Watch for the release"))]
        elif item.get("content") == "Continue on main":
            assert any(entry.get("content") == START for entry in request["input"])
            output = [message("Main follow-up recorded.")]
        elif any(entry.get("content") == START for entry in request["input"]):
            output = [message("Main transcript is ready.")]
        elif item.get("type") == "function_call_output":
            output = self.after_tool(item)
        elif "Review the note" in item["content"]:
            output = [message("Checking the note."),
                      call("ask", "review-question",
                           {"question": "Which label should I use?", "options": ["Blue", "Green"]})]
        elif "Watch for the release" in item["content"]:
            text = "Watcher is still working.\n\n"
            self.event({"type": "response.output_text.delta", "delta": text})
            self.server.watcher_started.set()
            if not self.server.release.wait(20):
                return
            output = [message(text + "Watcher finished.")]
        else:
            raise AssertionError(item)
        self.event({"type": "response.completed", "response": {"status": "completed", "output": output}})

    def after_tool(self, item):
        name = item["call_id"]
        if name == "review-question":
            assert json.loads(item["output"])["result"] == "Green"
            return [call("write_file", "review-write",
                         {"path": ".env", "content": "LABEL=Green", "expect_absent": True})]
        if name == "review-write":
            return [call("write_file", "review-deny",
                         {"path": "denied.txt", "content": "skip", "expect_absent": True})]
        assert name == "review-deny" and "approval denied" in item["output"]
        return [message("Reviewer finished after both decisions.")]


def send(master, text):
    os.write(master, text.encode() + b"\r")


def main():
    binary = Path(sys.argv[1]).resolve()
    with LoopbackServer(("127.0.0.1", 0), Provider) as server, \
         tempfile.TemporaryDirectory(prefix="ah-tui-agents-") as directory:
        root = Path(directory)
        server.watcher_started, server.release = threading.Event(), threading.Event()
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            with terminal(binary, root, server, "--model", "fixture") as master:
                send(master, START)
                receive(master, b"Main transcript is ready.")
                assert server.watcher_started.wait(5)
                send(master, "/agents")
                listing = receive(master, b"Choose an agent to view its conversation")
                if b"watcher" not in listing:
                    listing += receive(master, b"watcher")
                assert b"Main session" in listing and b"reviewer" in listing, listing
                os.write(master, b"\x1b[A\r")  # Main -> watcher (wrap).
                receive(master, b"Watcher is still working.")
                send(master, "/agents")
                receive(master, b"Choose an agent to view its conversation")
                os.write(master, b"\x1b[A\r")  # Watcher -> reviewer.
                transcript = receive(master, b"Type a reply")
                assert b"Checking the note." in transcript, transcript
                assert b"Which label should I use?" in transcript, transcript
                os.write(master, b"\x1b[B\r")
                receive(master, b"waiting_approval")
                send(master, "/pending")
                receive(master, b"approve once")
                os.write(master, b"a")
                receive(master, b"denied.txt")
                os.write(master, b"n")
                receive(master, b"Reviewer finished after both decisions.")
                assert (root / ".env").read_text() == "LABEL=Green"
                assert not (root / "denied.txt").exists()
                send(master, "/main")
                receive(master, b"Main transcript is ready.")
                server.release.set()
                receive(master, b"Ask ah anything")
                send(master, "/agents")
                receive(master, b"Choose an agent to view its conversation")
                os.write(master, b"\x1b[A\r")
                receive(master, b"Watcher finished.")
                send(master, "/sessions")
                listing = receive(master, b"Choose a conversation")
                if b"All 1" not in listing:
                    listing += receive(master, b"All 1")
                if b"current" not in listing:
                    listing += receive(master, b"current")
                assert START.encode() in listing
                os.write(master, b"\r")
                receive(master, b"Ask ah anything")
                send(master, "Continue on main")
                receive(master, b"Main follow-up recorded.")
            database = root / "test.db"
            with sqlite3.connect(database.as_uri() + "?mode=ro", uri=True) as db:
                decisions = db.execute(
                    "SELECT a.name,o.call_id,o.decision FROM operations o JOIN agent_nodes a "
                    "ON a.session_id=o.session_id WHERE o.decision>=0 ORDER BY o.seq").fetchall()
                assert decisions == [("reviewer", "review-write", 1), ("reviewer", "review-deny", 0)]
                (main_session,) = db.execute("SELECT session_id FROM agent_nodes WHERE depth=0").fetchone()
                assert db.execute("SELECT COUNT(*) FROM agent_nodes WHERE depth>0").fetchone() == (2,)
            sessions = json.loads(subprocess.check_output([binary, "list", "--db", database]))
            assert [item["id"] for item in sessions] == [main_session]
        finally:
            server.release.set()
            server.shutdown()
            worker.join()


if __name__ == "__main__":
    main()

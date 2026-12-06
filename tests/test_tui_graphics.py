"""Drive the real TUI through a PTY with an offline Responses fixture."""
import base64
import fcntl
import http.server
import json
import os
from pathlib import Path
import pty
import re
import select
import sqlite3
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time

from loopback import LoopbackServer


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.prompts.append(request["input"][-1]["content"])
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        answer = (
            "Formula begins.\n\n"
            r"$$\widehat{f}(\xi)=\int_{-\infty}^{\infty}f(x)e^{-2\pi ix\xi}\,\mathrm{d}x$$"
            "\n\nUnknown formula follows.\n\n"
            r"$$\notarealcommand{x}$$"
            "\n\nFormula ends."
        )
        output = [{"type": "message", "role": "assistant",
                   "content": [{"type": "output_text", "text": answer}]}]
        payload = {"type": "response.completed",
                   "response": {"status": "completed", "output": output}}
        self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())


class StreamingProvider(Provider):
    blocks = "\n\n".join(f"**scrollback-block-{i:02}**" for i in range(17)) + "\n\n"
    destination = "https://example.test/guide/" + "very-long-segment/" * 12
    paragraph = f"**Keep the emphasis** and `inline symbol` in [the guide]({destination}) " + "正文说明 " * 22 + "preview-sentinel"
    list_start = "## 阅读顺序\n\n7. **先看正文**\n\n"
    fitting_path = "中" * 20 + ".txt"
    clipped_path = "界" * 45 + ".txt"

    def do_GET(self):
        if self.path != "/v1/models" or self.headers.get("Authorization") != "Bearer graphics-fixture":
            self.send_error(403)
            return
        catalog = {"data": [
            {"id": "fixture"},
            {"id": "picked-model", "context_length": 250000,
             "auto_compact_token_limit": 175000, "supports_experimental_context": True,
             "supported_reasoning_levels": [
                {"effort": "low"}, {"effort": "high"},
            ]},
        ]}
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps(catalog).encode())

    def event(self, payload):
        self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())
        self.wfile.flush()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append(body)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if len(self.server.requests) == 1:
            self.event({"type": "response.output_text.delta", "delta": self.blocks})
            if not self.server.release.wait(10):
                return
            self.event({"type": "response.output_text.delta", "delta": self.paragraph})
            if not self.server.finish_paragraph.wait(10):
                return
            text = self.blocks + self.paragraph + "\n\nBefore the tool"
            tools = [{"type": "function_call", "call_id": "find-once", "name": "find",
                      "arguments": '{"mode":"files"}'},
                     {"type": "function_call", "call_id": "discover-once", "name": "discover",
                      "arguments": '{"query":"workspace-fixture"}'},
                     {"type": "function_call", "call_id": "read-failed", "name": "read_file",
                      "arguments": '{"path":"missing-fixture.txt"}'}]
            tools.insert(0, {"type": "function_call", "call_id": "read-direct", "name": "read_file",
                             "arguments": json.dumps({"path": self.fitting_path})})
            script = f"await tools.read_file({json.dumps({'path': self.clipped_path})}); throw new Error('fixture flow failure');"
            tools.append({"type": "function_call", "call_id": "read-through-flow", "name": "flow",
                          "arguments": json.dumps({"script": script})})
        else:
            if len(self.server.requests) == 2:
                self.event({"type": "response.output_text.delta", "delta": self.list_start})
                if not self.server.finish_list.wait(10):
                    return
            text = (self.list_start + "1. 再看链接与细节。 " + "中文续行 " * 18 + "\n\n"
                    "- Tight list A\n- Tight list B\n\n"
                    "> > Before the rule\n> >\n> > ---\n> >\n> > After the rule\n\nFinal answer after the tool")
            tools = []
        message = {"type": "message", "role": "assistant",
                   "content": [{"type": "output_text", "text": text}]}
        response = {"status": "completed", "output": [message, *tools]}
        if not tools:
            response["usage"] = {"input_tokens": 120000, "output_tokens": 5000}
        self.event({"type": "response.completed", "response": response})


def receive(fd, marker, timeout=10):
    output = b""
    end = time.monotonic() + timeout
    while marker not in output and time.monotonic() < end:
        if select.select([fd], [], [], .05)[0]:
            output += os.read(fd, 65536)
    assert marker in output, output[-1800:]
    return output


def assert_png(output):
    image = []
    chunks = re.findall(rb"\x1b_G([^\x1b]+)\x1b\\", output)
    for chunk in chunks:
        metadata, data = chunk.split(b";", 1)
        if b"a=T," not in metadata and not image:
            continue
        assert len(data) <= 4096
        if image:
            assert metadata in (b"m=0", b"m=1"), metadata
        image.append(base64.b64decode(data, validate=True))
        if b"m=0" in metadata:
            break
    png = b"".join(image)
    assert png.startswith(b"\x89PNG\r\n\x1a\n")
    width, height = struct.unpack(">II", png[16:24])
    assert width > 0 and height > 20 and png[25] == 6
    rows = (height + 19) // 20
    assert f"\033[{rows}A\r".encode() in output
    assert f"\r\033[{rows}B".encode() in output


def exercise(binary, server, mode, replies, expect_png, probe=True, tmux=False):
    with tempfile.TemporaryDirectory(prefix="ah-tui-graphics-") as directory:
        root = Path(directory)
        env = dict(os.environ, TERM="xterm-256color", AH_ACCESS_TOKEN="graphics-fixture",
                   XDG_CONFIG_HOME=str(root / "config"))
        env.pop("TMUX", None)
        if tmux:
            env["TMUX"] = "offline-fixture"
        env.pop("AH_TUI_MATH", None)
        if mode:
            env["AH_TUI_MATH"] = mode
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 27, 92, 0, 0))
        before = termios.tcgetattr(slave)
        endpoint = f"http://127.0.0.1:{server.server_port}/responses"
        process = subprocess.Popen(
            [binary, "tui", "--db", root / "test.db", "--model", "fixture",
             "--allow-http-loopback", "--endpoint", endpoint, "--no-web-search"],
            stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True,
        )
        try:
            startup = receive(master, b"Ask ah anything")
            assert (b"a=q,t=d" in startup) == probe, startup
            if replies:
                query = re.search(rb"\x1b_Gi=(\d+),a=q,", startup)
                assert query
                os.write(master, b"\x1b_Gi=" + query.group(1) + b";OK\x1b\\")
            for reply in replies:
                os.write(master, reply)
            os.write(master, b"Check the Fourier transform\r")
            output = receive(master, b"Formula ends.")
            assert server.prompts[-1] == "Check the Fourier transform"
            assert b"\\notarealcommand{x}" in output
            if expect_png:
                assert_png(output)
                assert "∫".encode() not in output
            else:
                assert b"a=T," not in output
                assert "∫".encode() in output
            process.terminate()
            end = time.monotonic() + 8
            while process.poll() is None and time.monotonic() < end:
                if select.select([master], [], [], .05)[0]:
                    os.read(master, 65536)
            assert process.poll() == 0
            assert termios.tcgetattr(slave) == before
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            os.close(master)
            os.close(slave)


def exercise_stream_and_model_options(binary):
    with LoopbackServer(("127.0.0.1", 0), StreamingProvider) as server, \
         tempfile.TemporaryDirectory(prefix="ah-tui-stream-") as directory:
        server.requests = []
        server.release = threading.Event()
        server.finish_paragraph = threading.Event()
        server.finish_list = threading.Event()
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        root = Path(directory)
        (root / "workspace-probe.txt").write_text("default TUI workspace\n")
        for path in (StreamingProvider.fitting_path, StreamingProvider.clipped_path):
            (root / path).write_text("demo\n")
        codex_home = root / "codex"
        skill = codex_home / "skills" / "workspace-fixture-skill" / "SKILL.md"
        skill.parent.mkdir(parents=True)
        skill.write_text("---\nname: workspace-fixture-skill\ndescription: Fixture skill\n---\nInstructions.\n")
        plugin = codex_home / "plugins/cache/test/workspace-fixture-plugin/1/.codex-plugin/plugin.json"
        plugin.parent.mkdir(parents=True)
        plugin.write_text('{"name":"workspace-fixture-plugin"}')
        marker = root / "mcp-started"
        fixture = root / "mcp-fixture"
        fixture.write_text('#!/bin/sh\nprintf started > "$1"\n')
        fixture.chmod(0o700)
        (codex_home / "config.toml").write_text(
            f"[mcp_servers.workspace-fixture-server]\ncommand = {json.dumps(str(fixture))}\n"
            f"args = [{json.dumps(str(marker))}]\n")
        env = dict(os.environ, TERM="xterm-256color", AH_ACCESS_TOKEN="graphics-fixture",
                   AH_TUI_MATH="text", CODEX_HOME=str(codex_home), XDG_CONFIG_HOME=str(root / "config"))
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 27, 92, 0, 0))
        endpoint = f"http://127.0.0.1:{server.server_port}/v1/responses"
        process = subprocess.Popen(
            [binary, "tui", "--db", root / "test.db", "--model", "fixture",
             "--allow-http-loopback", "--endpoint", endpoint, "--no-web-search"],
            cwd=root, stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True,
        )
        def session_count():
            with sqlite3.connect((root / "test.db").as_uri() + "?mode=ro", uri=True) as db:
                return db.execute("SELECT COUNT(*) FROM sessions").fetchone()[0]

        try:
            receive(master, b"Ctx 100% left")
            assert session_count() == 0
            os.write(master, b"/sessions\r")
            receive(master, b"No matching items")
            os.write(master, b"n")
            receive(master, b"Ask ah anything")
            assert session_count() == 0
            os.write(master, b"/model\r")
            receive(master, b"Enter to choose effort")
            os.write(master, b"\x1b[B\r")
            assert b"picked-model" in receive(master, b"Applies to this draft")
            assert session_count() == 0
            os.write(master, b"\x1b")
            receive(master, b"Enter to choose effort")
            os.write(master, b"\r")
            assert b"picked-model" in receive(master, b"Applies to this draft")
            os.write(master, b"\x1b[B\x1b[B\r")
            assert b"picked-model" in receive(master, b"Ask ah anything")
            assert session_count() == 0
            os.write(master, b"Check the workspace\r")
            early = receive(master, b"scrollback-block-16")
            assert b"scrollback-block-00" in early
            assert b"**scrollback-block-00" not in early
            assert len(server.requests) == 1
            early = early[early.index(b"scrollback-block-16"):]
            deadline = time.monotonic() + 4
            while True:
                visible = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", early).decode(errors="replace")
                busy = re.findall(r"  ([·✧✦✶✷]) ([A-Za-z ]+)…[^\r\n]*esc to cancel", visible)
                if len({star for star, _ in busy}) >= 3 and len({word for _, word in busy}) >= 2:
                    break
                assert time.monotonic() < deadline, busy
                if select.select([master], [], [], .05)[0]:
                    early += os.read(master, 65536)
            server.release.set()
            partial = receive(master, b"preview-sentinel")
            assert b"**Keep the emphasis**" not in partial
            server.finish_paragraph.set()
            before_list = receive(master, "先看正文".encode())
            assert b"\x1b]8;;" + StreamingProvider.destination.encode() + b"\x1b\\" in before_list
            assert re.search(rb"\x1b\[1m +Keep the emphasis", before_list)
            assert re.search(rb"\x1b\[38;5;179m ?inline symbol", before_list)
            heading = "read · 3".encode()
            assert heading not in before_list
            server.finish_list.set()
            final = before_list + receive(master, b"Ask ah anything")
            assert b"scrollback-block-00" not in final
            assert final.count(heading) == 1 and b"L1-1  5 B" not in final
            assert b"Flow failed: " in final and b"fixture flow failure" in final
            assert "flow ·".encode() not in final and b"await tools." not in final
            assert final.index(b"Before the tool") < final.index(b"Final answer") < final.index(heading)
            assert b"\x1b[4;38;5;179m\x1b[1m  " + "阅读顺序".encode() in final
            visible = re.sub(rb"\x1b\]8;;[^\x1b]*\x1b\\|\x1b\[[0-?]*[ -/]*[@-~]", b"", final).decode(errors="replace")
            assert StreamingProvider.destination not in visible
            assert b"Ctx 50% left" in final
            assert "  7. 先看正文\n\n  8. 再看链接与细节。" in visible.replace("\r", ""), visible[-2400:]
            lines = visible.splitlines()
            tree = lines.index("  ● read · 3  " + StreamingProvider.fitting_path + " +1")
            assert lines[tree + 1].startswith("  └─ ! missing-fixture.txt")
            assert lines[tree + 1].endswith("not_found")
            assert lines[tree + 2].startswith("       │ ")
            assert lines[tree + 3].startswith("  ● find · 1  file list")
            assert lines[tree + 4].startswith("  ● lookup · 1  workspace-fixture")
            second = next(i for i, line in enumerate(lines) if line.startswith("  8. "))
            assert lines[second + 1].startswith("     中文续行")
            tight = lines.index("  - Tight list A")
            assert lines[tight + 1] == "  - Tight list B"
            rules = [line for line in lines if line.startswith("  | | ─")]
            assert rules == ["  | | " + "─" * 83], rules
            os.write(master, b"/history latest\r")
            detail = receive(master, b"Ask ah anything")
            assert "flow ·".encode() not in detail and b"fixture flow failure" in detail
            lines = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", detail).decode(errors="replace").splitlines()
            assert any(line.startswith("  └─   mode=files") for line in lines), lines[-30:]
            reads = [line for line in lines if line.endswith("L1-1  5 B")]
            assert len(reads) == 2 and StreamingProvider.fitting_path in reads[0], reads
            assert re.search(r"界+… +L1-1  5 B$", reads[1]), reads
            assert len(server.requests) == 2
            assert session_count() == 1
            for body in server.requests:
                assert body["model"] == "picked-model"
                assert body["reasoning"] == {"effort": "high"}
                assert body["context_management"] == [{"type": "compaction", "compact_threshold": 175000}]
                local = next(tool for tool in body["tools"] if tool.get("name") == "local")
                names = {tool["name"] for tool in local["tools"]}
                assert {"find", "read_file", "exec", "discover", "skill", "mcp", "mcp_call", "spawn"} <= names
            results = {item["call_id"]: json.loads(item["output"])["result"]
                       for item in server.requests[1]["input"] if item.get("type") == "function_call_output"}
            assert {"path": "workspace-probe.txt"} in results["find-once"]["results"]
            assert {(item["kind"], item["name"]) for item in results["discover-once"]["items"]} == {
                ("skill", "workspace-fixture-skill"), ("mcp", "workspace-fixture-server"),
                ("plugin", "workspace-fixture-plugin"),
            }
            assert not marker.exists()
            os.write(master, b"/model\r")
            receive(master, b"Enter to choose effort")
            os.write(master, b"\r")
            receive(master, b"Applies next turn")
            os.write(master, b"\x1b[A\r")
            receive(master, b"Reasoning effort: low")
            os.write(master, b"Follow up\r")
            receive(master, b"Final answer after the tool")
            assert server.requests[2]["reasoning"] == {"effort": "low"}
            assert session_count() == 1
            os.write(master, b"/sessions\r")
            listing = receive(master, b"Choose a conversation")
            if b"Last message" not in listing:
                listing += receive(master, b"Last message", 5)
            assert b"Check the workspace" in listing and b"Empty chat" not in listing
            os.write(master, b"n")
            assert b"picked-model" in receive(master, b"Ask ah anything")
            assert session_count() == 1
            os.write(master, b"/sessions\r")
            receive(master, b"Check the workspace")
            os.write(master, b"\r")
            assert b"picked-model" in receive(master, b"Ask ah anything")
            assert session_count() == 1
        finally:
            server.release.set()
            server.finish_paragraph.set()
            server.finish_list.set()
            process.kill()
            process.wait()
            os.close(master)
            os.close(slave)
            server.shutdown()
            thread.join()


def main():
    size = b"\x1b[6;20;10t"
    colors = (b"\x1b]10;rgb:e7e7/ebeb/f3f3\x1b", b"\\\x1b]11;rgb:1818/1a1a/1f1f\x07")
    with LoopbackServer(("127.0.0.1", 0), Provider) as server:
        server.prompts = []
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            exercise(sys.argv[1], server, None, (size, *colors), True)
            exercise(sys.argv[1], server, None, (size,), False)
            exercise(sys.argv[1], server, None, (), False)
            exercise(sys.argv[1], server, "dark", (size,), True)
            exercise(sys.argv[1], server, "text", (), False, probe=False)
            exercise(sys.argv[1], server, None, (), False, probe=False, tmux=True)
        finally:
            server.shutdown()
            thread.join()
    exercise_stream_and_model_options(sys.argv[1])


if __name__ == "__main__":
    main()

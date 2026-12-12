#!/usr/bin/env python3
"""askd —— ask-gateway 的常驻宿主（骨架版）。

职责很窄：
  1. 持有 /run/user/<uid>/askd.sock（文件即单实例锁）
  2. 收到 ask 请求 → 拉起一次 askwin（C++ Qt WebEngine 窗口）→ 等答案 → 回给客户端
  3. 提供 health / autostart 之外的运行时信息

协议：一条连接、一行请求 JSON、一行应答 JSON。
  → {"op":"ask","request":{...},"timeout_s":90}
  ← {"status":"ok|timeout|error","answer":{...},"rc":0}

正式版这个进程会换成 C++（原因：避免 Python 依赖，且能复用 QLocalServer）。
骨架版先用 Python 是为了今天就能跑通 daemon + 自启 + MCP 三条链路。
"""
import argparse
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

SOCK_DEFAULT = f"/run/user/{os.getuid()}/askd.sock"
ASKWIN = os.path.join(os.path.dirname(os.path.abspath(__file__)), "askwin")


def log(*a):
    print("[askd]", *a, file=sys.stderr, flush=True)


def do_ask(req: dict) -> dict:
    ask = req.get("request") or {}
    timeout = int(req.get("timeout_s") or ask.get("timeout_s") or 90)
    tmp = tempfile.mkdtemp(prefix="askd_")
    ask_path = os.path.join(tmp, "ask.json")
    ans_path = os.path.join(tmp, "answer.json")
    with open(ask_path, "w", encoding="utf-8") as f:
        json.dump(ask, f, ensure_ascii=False)

    cmd = [ASKWIN, ask_path, ans_path, "--timeout", str(max(1, timeout - 2))]
    if os.environ.get("ASK_SELFTEST") == "1":
        cmd.append("--selftest")
    env = dict(os.environ)
    env.setdefault("DISPLAY", ":0")
    env.setdefault("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    env.setdefault("QTWEBENGINE_CHROMIUM_FLAGS", "--no-sandbox --disable-gpu")

    t0 = time.time()
    try:
        p = subprocess.run(cmd, env=env, timeout=timeout + 5,
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        rc = p.returncode
    except subprocess.TimeoutExpired:
        return {"status": "timeout", "rc": -1, "elapsed_ms": int((time.time() - t0) * 1000)}

    if os.path.exists(ans_path):
        with open(ans_path, encoding="utf-8") as f:
            ans = json.load(f)
        return {"status": "ok", "answer": ans, "rc": rc, "elapsed_ms": int((time.time() - t0) * 1000)}
    return {"status": "timeout", "rc": rc, "elapsed_ms": int((time.time() - t0) * 1000)}


class Server:
    def __init__(self, sock_path: str, idle_exit_s: int):
        self.sock_path = sock_path
        self.idle_exit_s = idle_exit_s
        self.last_active = time.time()
        self.lock = threading.Lock()
        self.pending = 0

    def health(self):
        return {"pid": os.getpid(), "uptime_s": int(time.time() - START),
                "pending": self.pending, "socket": self.sock_path,
                "askwin": ASKWIN, "askwin_exists": os.path.exists(ASKWIN)}

    def serve(self):
        if os.path.exists(self.sock_path):
            # 已有实例在跑，就不抢锁
            try:
                c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                c.connect(self.sock_path)
                c.sendall(json.dumps({"op": "health"}).encode() + b"\n")
                log("已有实例在运行，退出")
                sys.exit(0)
            except Exception:
                os.unlink(self.sock_path)

        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(self.sock_path)
        os.chmod(self.sock_path, 0o600)
        srv.listen(8)
        log("listening", self.sock_path)

        if self.idle_exit_s > 0:
            threading.Thread(target=self._idle_watch, daemon=True).start()

        while True:
            conn, _ = srv.accept()
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _idle_watch(self):
        while True:
            time.sleep(5)
            if self.pending == 0 and (time.time() - self.last_active) > self.idle_exit_s:
                log("空闲超时，退出")
                try:
                    os.unlink(self.sock_path)
                except Exception:
                    pass
                os._exit(0)

    def _handle(self, conn: socket.socket):
        try:
            line = conn.recv(65536).decode("utf-8", "ignore").strip()
            if not line:
                return
            req = json.loads(line.splitlines()[0])
            op = req.get("op", "ask")
            self.last_active = time.time()

            if op == "health":
                resp = {"status": "ok", "health": self.health()}
            elif op == "ask":
                with self.lock:
                    self.pending += 1
                try:
                    resp = do_ask(req)
                finally:
                    with self.lock:
                        self.pending -= 1
                    self.last_active = time.time()
            elif op == "pending":
                resp = {"status": "ok", "pending": []}
            else:
                resp = {"status": "error", "error": f"unknown op {op}"}

            conn.sendall(json.dumps(resp, ensure_ascii=False).encode() + b"\n")
        except Exception as e:  # 不因单个连接崩掉整个守护进程
            log("conn error:", e)
            try:
                conn.sendall(json.dumps({"status": "error", "error": str(e)}).encode() + b"\n")
            except Exception:
                pass
        finally:
            try:
                conn.close()
            except Exception:
                pass


START = time.time()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--daemon", action="store_true")
    ap.add_argument("--socket", default=os.environ.get("ASKD_SOCK", SOCK_DEFAULT))
    ap.add_argument("--idle-exit", type=int, default=int(os.environ.get("ASKD_IDLE_EXIT", "0")),
                    help="空闲多少秒退出，0=不退出")
    a = ap.parse_args()
    Server(a.socket, a.idle_exit).serve()


if __name__ == "__main__":
    main()

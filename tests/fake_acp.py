#!/usr/bin/env python3
# 假 ACP agent：专门用来把 ChatWin 的崩溃/取消路径造出来。
# 模式由 FAKE_MODE 控制：
#   crash —— 第一轮运行到一半直接 os._exit(9)（只崩一次，接回后正常收尾）
#   perm  —— 发一个 L3 级权限请求，然后不理 cancel，用来验看门狗
import json, os, sys, time, threading

MODE = os.environ.get("FAKE_MODE", "crash")
FLAG = os.environ.get("FAKE_FLAG", "/tmp/fake_acp_crashed")
SID = "fake-sid-0001"

out_lock = threading.Lock()


def send(obj):
    with out_lock:
        sys.stdout.write(json.dumps(obj) + "\n")
        sys.stdout.flush()


def notify(method, params):
    send({"jsonrpc": "2.0", "method": method, "params": params})


def chunk(text):
    notify("session/update", {"sessionId": SID, "update": {
        "sessionUpdate": "agent_message_chunk",
        "content": {"type": "text", "text": text}}})


def first_prompt():
    return not os.path.exists(FLAG)


def crash_after(sec):
    def run():
        time.sleep(sec)
        open(FLAG, "w").write("1")
        sys.stderr.write("[fake] crashing now\n")
        sys.stderr.flush()
        os._exit(9)
    threading.Thread(target=run, daemon=True).start()


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            m = json.loads(line)
        except Exception:
            continue
        mid = m.get("id")
        method = m.get("method")
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": mid, "result": {
                "protocolVersion": 1, "agentCapabilities": {}}})
        elif method in ("session/new", "session/load"):
            send({"jsonrpc": "2.0", "id": mid, "result": {
                "sessionId": SID,
                "modes": {"currentModeId": "default", "availableModes": []},
                "configOptions": []}})
        elif method == "session/prompt":
            text = ""
            for b in m.get("params", {}).get("prompt", []):
                if b.get("type") == "text":
                    text += b.get("text", "")
            if MODE == "crash" and first_prompt():
                chunk("正在跑：%s\n" % text)
                chunk("两步之后我会被 kill -9。\n")
                crash_after(2.2)
                continue  # 故意不回 result，模拟卡在半路
            if MODE == "slow":
                # 专门验证“切会话会不会把正在跑的任务打断”：一轮跑 ~9 秒，
                # 期间外部去点别的会话，任务必须继续跑完。
                open(FLAG, "w").write("1")
                chunk("长任务开始：%s\n" % text)
                for i in range(3):
                    time.sleep(3)
                    chunk("进度 %d/3\n" % (i + 1))
                send({"jsonrpc": "2.0", "id": mid,
                      "result": {"stopReason": "end_turn"}})
                continue
            if MODE in ("perm", "perm_done") and first_prompt():
                open(FLAG, "w").write("1")
                chunk("先要个权限：\n")
                send({"jsonrpc": "2.0", "id": 9001, "method": "session/request_permission",
                      "params": {
                          "sessionId": SID,
                          "toolCall": {"toolCallId": "call-1", "title": "执行命令",
                                       "kind": "execute",
                                       "rawInput": {"command": "rm -rf /tmp/fake-l3-target"}},
                          "options": [
                              {"optionId": "allow_once", "kind": "allow_once", "name": "允许一次"},
                              {"optionId": "allow_always", "kind": "allow_always", "name": "以后都允许"},
                              {"optionId": "reject_once", "kind": "reject_once", "name": "拒绝"}]}})
                if MODE == "perm_done":
                    # 卡片还挂着就把这一轮结束掉：页面必须把废卡禁掉
                    time.sleep(1.5)
                    send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
                continue  # 不答也不理 cancel，等看门狗
            chunk("接回来了，继续跑：%s\n" % text)
            send({"jsonrpc": "2.0", "id": mid,
                  "result": {"stopReason": "end_turn"}})
        elif method == "session/cancel":
            sys.stderr.write("[fake] cancel ignored\n")
            sys.stderr.flush()
        elif mid is not None:
            send({"jsonrpc": "2.0", "id": mid, "result": {}})


if __name__ == "__main__":
    # chatwin 会先用同一个路径跑 --version / --list / rename / delete 做探活。
    # 这些不是 ACP，必须立刻按 CLI 行为回话并退出；否则主线程会卡在
    # waitForFinished 上，窗口连第一帧都画不出来（实测就是一整片白）。
    argv = sys.argv[1:]
    if "--version" in argv:
        print("doubao 2.40.2 (fake)")
        sys.exit(0)
    if "--list" in argv:
        print("999999  fake sid")
        sys.exit(0)
    if argv and argv[0] in ("rename", "delete"):
        sys.exit(0)
    main()
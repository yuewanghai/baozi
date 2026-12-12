#!/usr/bin/env python3
# demo_agent.py —— Baozi 的演示 agent（真 ACP 协议，假模型）
#
# 用途：让没有 doubao 账号的人（比如商店审核员）也能看到完整链路：
# 流式正文、思考块、工具调用时间线、权限卡、以及权限回来后的收尾。
#
#   DEMO_MODE=timeline   第一轮不弹权限，把时间线走满（默认）
#   DEMO_MODE=permission 第一轮停在权限卡上，等客户端作答
#
# 它不是 mock 截图：客户端拿到的是标准 JSON-RPC，渲染路径与真实 agent 完全一致。
import json
import os
import sys
import threading
import time

MODE = os.environ.get("DEMO_MODE", "timeline")
SID = "demo-session-0001"

out_lock = threading.Lock()
answered = {}
answered_evt = threading.Event()


def send(obj):
    with out_lock:
        sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
        sys.stdout.flush()


def notify(method, params):
    send({"jsonrpc": "2.0", "method": method, "params": params})


def update(u):
    notify("session/update", {"sessionId": SID, "update": u})


def chunk(text):
    update({"sessionUpdate": "agent_message_chunk",
            "content": {"type": "text", "text": text}})


def thought(text):
    update({"sessionUpdate": "agent_thought_chunk",
            "content": {"type": "text", "text": text}})


def tool_call(tid, title, kind, raw, status="pending"):
    update({"sessionUpdate": "tool_call", "toolCallId": tid, "title": title,
            "kind": kind, "status": status, "rawInput": raw})


def tool_done(tid, text, status="completed"):
    update({"sessionUpdate": "tool_call_update", "toolCallId": tid,
            "status": status,
            "content": [{"type": "content", "content": {"type": "text", "text": text}}]})


def config_options():
    return [
        {"id": "model", "name": "模型", "type": "select", "currentValue": "doubao-pro",
         "options": [{"value": "doubao-pro", "name": "Doubao Pro"},
                     {"value": "doubao-lite", "name": "Doubao Lite"}]},
        {"id": "effort", "name": "思考强度", "type": "select", "currentValue": "medium",
         "options": [{"value": "low", "name": "低"},
                     {"value": "medium", "name": "中"},
                     {"value": "high", "name": "高"}]},
    ]


def ask_permission(tid, title, command):
    """发一张权限卡，阻塞到客户端作答（或 30 秒放弃）。"""
    notified = threading.Event()
    send({"jsonrpc": "2.0", "id": 9001, "method": "session/request_permission",
          "params": {
              "sessionId": SID,
              "toolCall": {"toolCallId": tid, "title": title, "kind": "execute",
                           "status": "pending", "rawInput": {"command": command}},
              "options": [
                  {"optionId": "allow_once", "kind": "allow_once", "name": "允许一次"},
                  {"optionId": "allow_always", "kind": "allow_always", "name": "以后都允许"},
                  {"optionId": "reject_once", "kind": "reject_once", "name": "拒绝"}]}})
    answered_evt.wait(30)
    answered_evt.clear()
    return answered.get("optionId", "")


def turn_first(mid, text):
    time.sleep(0.4)
    thought("先确认 build 目录里到底有什么、占多大，再决定是删还是挪走。"
            "直接 rm 会把增量缓存一起带走，下次全量构建要多花四分钟。")
    time.sleep(0.5)

    tool_call("call-1", "读取目录", "read", {"path": "build/"})
    time.sleep(0.6)
    tool_done("call-1", "build/\n  app/        812M\n  cache/      341M\n"
                        "  outputs/     58M\n  合计        1.2G")

    tool_call("call-2", "执行命令", "execute", {"command": "du -sh build"})
    time.sleep(0.6)
    tool_done("call-2", "1.2G\tbuild")

    if MODE == "permission":
        time.sleep(0.4)
        opt = ask_permission("call-3", "删除构建目录", "rm -rf build")
        if opt == "reject_once" or not opt:
            tool_done("call-3", "已取消，目录没有改动", "failed")
            chunk("好，没动它。要清的话我更建议 `rm -rf build/cache`，"
                  "只丢缓存，增量产物还在。")
            send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
            return
        tool_done("call-3", "已删除 build（1.2G）")
    else:
        tool_call("call-3", "删除构建目录", "execute", {"command": "rm -rf build"})
        time.sleep(0.5)
        tool_done("call-3", "已删除 build（1.2G）")

    for s in ["清理完了，释放 1.2G。\n\n",
              "接着开始构建：`./gradlew assembleRelease`。\n",
              "这一轮大约 4 分钟；期间输入框照常可用，你说的话会排在当前轮之后发出。"]:
        chunk(s)
        time.sleep(0.45)
    send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})


def turn_next(mid, text):
    time.sleep(0.3)
    thought("用户提到构建日志里的警告，先把 warn 行捞出来看是哪一类。")
    tool_call("call-9", "读取文件", "read", {"path": "build/logs/warn.txt"})
    time.sleep(0.5)
    tool_done("call-9", "w: 依赖 io.ktor:ktor-client-core 有两个版本（2.3.7 / 3.0.1），"
                        "运行期以 3.0.1 为准")
    for s in ["是依赖版本冲突：ktor 的 2.3.7 和 3.0.1 同时被引入，"
              "Gradle 按最高版本收敛到 3.0.1。\n\n",
              "如果 2.3.7 是被 transitive 拉进来的，加一条 "
              "`implementation(platform(\"io.ktor:ktor-bom:3.0.1\"))` 就能消掉这条警告。"]:
        chunk(s)
        time.sleep(0.4)
    send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})


def main():
    first = True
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

        # 客户端对我们发出的 permission 请求的回应
        if method is None and mid == 9001:
            ans = m.get("result", {}).get("outcome", {})
            answered["optionId"] = ans.get("optionId", "")
            answered_evt.set()
            continue

        if method == "initialize":
            send({"jsonrpc": "2.0", "id": mid, "result": {
                "protocolVersion": 1,
                "agentCapabilities": {"promptCapabilities": {"image": False}}}})
        elif method in ("session/new", "session/load"):
            # 真实 agent 建会话要几百毫秒；这里也拖一下，否则 configOptions
            # 会在前端脚本挂好之前就推过去，模型/强度芯片不显示。
            time.sleep(0.6)
            send({"jsonrpc": "2.0", "id": mid, "result": {
                "sessionId": SID,
                "modes": {"currentModeId": "default",
                          "availableModes": [{"id": "default", "name": "普通"},
                                             {"id": "auto", "name": "全自动"}]},
                "configOptions": config_options()}})
        elif method == "session/set_config_option":
            opts = config_options()
            want = m.get("params", {}).get("configId", "")
            val = m.get("params", {}).get("value", "")
            for o in opts:
                if o["id"] == want:
                    o["currentValue"] = val
            send({"jsonrpc": "2.0", "id": mid, "result": {"configOptions": opts}})
        elif method == "session/set_mode":
            send({"jsonrpc": "2.0", "id": mid, "result": {}})
        elif method == "session/prompt":
            text = ""
            for b in m.get("params", {}).get("prompt", []):
                if b.get("type") == "text":
                    text += b.get("text", "")
            if first:
                first = False
                turn_first(mid, text)
            else:
                turn_next(mid, text)
        elif method == "session/cancel":
            # 演示 agent 只有短回合，收到取消就直接收尾
            chunk("\n（演示：已中断）")
        elif mid is not None:
            send({"jsonrpc": "2.0", "id": mid, "result": {}})


if __name__ == "__main__":
    # 客户端启动时会先用同一路径跑 --version / --list / rename / delete 做探活，
    # 这些不是 ACP，必须立刻按 CLI 行为回话并退出。
    argv = sys.argv[1:]
    if "--version" in argv:
        print("baozi demo 1.0")
        sys.exit(0)
    if "--list" in argv:
        print("1000001  demo sid")
        sys.exit(0)
    if argv and argv[0] in ("rename", "delete"):
        sys.exit(0)
    if "acp" not in argv and "serve" not in argv:
        # 被当成普通 CLI 调起来时不至于挂住
        print("baozi demo agent：仅用于 Baozi --demo 模式")
        sys.exit(0)
    main()
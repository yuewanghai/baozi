#!/usr/bin/env bash
# install.sh —— ask-gateway 的安装/自启/客户端注册（纯 C++，无 Python 依赖）
#
#   tools/askd/install.sh enable       # 守护开机自启（systemd --user，图形会话内）
#   tools/askd/install.sh disable      # 停用自启并删除单元
#   tools/askd/install.sh status       # systemd 状态 + 宿主 health
#   tools/askd/install.sh register     # 注册到可用客户端（Skill / MCP 配置）
#   tools/askd/install.sh unregister   # 撤销注册
#
# 设计要点：
#   * After/PartOf=graphical-session.target —— 没有图形会话不启动，否则 WebEngine 必白屏。
#   * 单元与 MCP 配置都指向同一个二进制 tools/askd/askd，不再有 Python。
set -u
CMD="${1:-status}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="$ROOT/tools/askd/askd"
UNIT_DIR="$HOME/.config/systemd/user"
UNIT="$UNIT_DIR/askd.service"
TRAY_BIN="$ROOT/tools/asktray/asktray"
TRAY_UNIT="$UNIT_DIR/asktray.service"
SKILL_DIR="$HOME/Doubao/skills/ask-gateway"
MCP_CFG="$HOME/.config/ask-gateway/mcp.json"

write_unit() {
  mkdir -p "$UNIT_DIR"
  cat > "$UNIT" <<EOF
[Unit]
Description=ask-gateway daemon (askd, C++)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
ExecStart="$BIN" --daemon
Restart=on-failure
RestartSec=2
StartLimitBurst=5
Environment=DISPLAY=:0

[Install]
WantedBy=graphical-session.target
EOF

  cat > "$TRAY_UNIT" <<EOF
[Unit]
Description=ask-gateway tray (asktray, C++)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
ExecStart="$TRAY_BIN"
Restart=on-failure
RestartSec=2
Environment=DISPLAY=:0

[Install]
WantedBy=graphical-session.target
EOF
}

case "$CMD" in
  enable)
    [ -x "$BIN" ] || { echo "先编译：bash tools/askd/build.sh" >&2; exit 2; }
    write_unit
    systemctl --user daemon-reload
    systemctl --user enable --now askd.service
    [ -x "$TRAY_BIN" ] && systemctl --user enable --now asktray.service
    sleep 1
    systemctl --user --no-pager status askd.service | head -4
    systemctl --user --no-pager status asktray.service | head -4
    ;;
  disable)
    systemctl --user stop asktray.service 2>/dev/null
    systemctl --user disable asktray.service 2>/dev/null
    systemctl --user stop askd.service 2>/dev/null
    systemctl --user disable askd.service 2>/dev/null
    rm -f "$UNIT" "$TRAY_UNIT"
    systemctl --user daemon-reload
    echo "已关闭自启并删除单元（二进制未删）"
    ;;
  status)
    systemctl --user --no-pager status askd.service 2>/dev/null | head -6
    systemctl --user --no-pager status asktray.service 2>/dev/null | head -4
    echo "---"
    "$BIN" --health || echo "宿主未运行"
    ;;
  register)
    [ -x "$BIN" ] || { echo "先编译：bash tools/askd/build.sh" >&2; exit 2; }

    # 1) Skill：豆包 CLI 每次会话自动注入 skills 目录，模型无需被提示就知道该用弹窗
    mkdir -p "$SKILL_DIR"
    cat > "$SKILL_DIR/SKILL.md" <<EOF
---
name: ask-gateway
description: 需要用户拍板、在多个方案里选一个、确认高风险操作、补充偏好或验收标准时，用本地弹窗向用户提问并取回结构化答案；用户不在电脑前可先 notify 喊人。凡是"要不要/选哪个/确认一下/你偏好哪种"的场景都优先用它，而不是把问题埋在正文里等回复。
---

# ask-gateway

本地常驻宿主 \`askd\` 负责弹窗，答案以 JSON 返回。三种调用方式，任选其一：

1. MCP 工具（若客户端已注册 \`ask-gateway\`）：直接调用 \`ask\` / \`notify\` / \`pending\` / \`health\`。
2. CLI（任何能执行 shell 的客户端）：
   \`\`\`bash
   echo '{"headline":"...","mode":"choice","blocks":[{"type":"choice_cards","items":[{"id":"A","label":"...","consequence":"..."}]}]}' | "$BIN" --ask -
   \`\`\`
   标准输出即答案 JSON：\`{"status":"ok","choice":"A",...}\`；超时为 \`{"status":"timeout"}\`，退出码 3。
3. 只喊人不提问：\`"$ROOT/tools/notify/notify.sh" need_you\`。

## 调用注意（踩过的坑）
- 用 \`--ask <文件>\` 或 \`--send <文件>\`；请求也可以直接是裸对象（\`{"headline":...}\`），宿主自动补封装。
- 不要自己 \`socat\` 拼 socket，也不要在管道里挂 \`sleep\` 保持连接——写端不关会拖住整条链路。
- 从 stdin 喂请求时，读到第一个完整 JSON 就发送，3 秒没有新行就收手，不等 EOF。
- 可选 \`theme\`: \`graphite\` / \`aurora\` / \`cyber\` / \`paper\`；不写则用托盘里设的主题。

## 请求字段（最小可用）
- \`headline\` 必填，一句话说清要定什么。
- \`detail\` 一两句背景与代价。
- \`mode\`: \`choice\` | \`confirm\` | \`multi\` | \`text\` | \`mixed\`。
- \`blocks[]\`: \`choice_cards\`（\`items[{id,label,consequence,recommended}]\`）、\`table\`、\`diff\`、\`ack_items\`。
- \`default\` 超时兜底；\`timeout_s\` 默认 90。
- \`level\`: L1 普通、L2 带声音、L3 强制（需按住确认）。

## 使用规则
- 只有"答案会改变我下一步做什么"时才问；能查、能算、能跑实验的先自己解决。
- 每个选项必须带 \`consequence\`（选了会怎样），别让用户盲选。
- 同类问题问过三次以上，按上次答案自动决定并在正文里说明，不再弹窗。
- 用户答完后，把 \`choice\` / \`custom\` 直接作为结论执行，不要重复确认。
EOF
    echo "skill 写入 $SKILL_DIR/SKILL.md"

    # 2) MCP：写成通用 fragment；检测到 Claude Code 就直接注册到 user scope
    mkdir -p "$(dirname "$MCP_CFG")"
    cat > "$MCP_CFG" <<EOF
{
  "mcpServers": {
    "ask-gateway": {
      "type": "stdio",
      "command": "$BIN",
      "args": ["--mcp"]
    }
  }
}
EOF
    echo "MCP fragment 写入 $MCP_CFG"
    if command -v claude >/dev/null 2>&1; then
      claude mcp remove ask-gateway -s user >/dev/null 2>&1 || true
      claude mcp add ask-gateway -s user -- "$BIN" --mcp >/dev/null 2>&1 \
        && echo "已注册到 Claude Code (user scope)" \
        || echo "Claude Code 注册失败，可手动执行：claude mcp add ask-gateway -s user -- \"$BIN\" --mcp"
    else
      echo "未发现 claude CLI；把 $MCP_CFG 里的 mcpServers 合并进你所用的客户端配置即可。"
    fi
    ;;
  unregister)
    rm -rf "$SKILL_DIR"
    rm -f "$MCP_CFG"
    command -v claude >/dev/null 2>&1 && claude mcp remove ask-gateway -s user >/dev/null 2>&1 || true
    echo "已撤销 skill 与 MCP 注册"
    ;;
  *) echo "用法: install.sh enable|disable|status|register|unregister" >&2; exit 2;;
esac

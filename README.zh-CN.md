# Baozi

**给豆包 CLI 用的一个桌面窗口：一个窗口一个会话，Agent 干活的时候输入框从不锁死。**

[English](README.md) | [简体中文](README.zh-CN.md)

Baozi 是一个 Qt6 / QWebEngine 客户端，通过 stdio 说 ACP（Agent Client Protocol）。做它的原因是：用终端跟 Agent 待一小时是件难受的事——看不到 diff，看不清哪个工具在跑，权限提示只是滚过去的一个 `y/N`。

它自己不含模型，也不含 agent。子进程固定按 `doubao acp serve -C <工作空间>` 启动，所以你驱动的是豆包 CLI，而不是任意一个 ACP 实现。没装 CLI 时首屏是一张带安装命令和自检的引导卡，不是空白窗口。

```
Baozi（C++/Qt6）──stdio ACP──▶ agent（doubao acp serve）
      │
      ├─▶ acp-ask-proxy（Rust）──▶ ask-gateway ──▶ 桌面弹窗
      └─▶ WebEngine UI（res/ 下的 HTML/CSS/JS）
```

![Baozi：一个窗口一个会话，工具调用是带状态的步骤](docs/screenshots/02-timeline.png)

## 它做什么

- **一个窗口 = 一个 ACP 会话。** 会话状态、转录、模型和思考强度都挂在这个窗口上。换工作空间等于杀掉会话重开——因为在 ACP 里工作空间就是会话。
- **执行期间输入框可用。** Enter 把消息排进队列，本轮 `end_turn` 后自动发出；`Ctrl+Enter` 先取消当前轮再发。队列是真的队列，不是把输入框禁用掉。
- **工具调用时间线。** 每次调用是一个步骤，有状态、耗时、可折叠的输出。超过一屏的思考块折成一行，点开铺满。
- **权限卡四档，其中一档是按住。** `允许一次 / 本任务内允许 / 拒绝 / 按住确认`——最后一项用于 L3（高危）操作，旁边是最近放行的 L3 台账，只读。
- **Ask 走出进程。** 当 Agent 需要的是一个“决定”而不是“权限”，Baozi 通过 `acp-ask-proxy` 把它交给 `ask-gateway`，由后者管自己的窗口、自己的时间条、自己的作用域。
- **提权由宿主执行，不由 Agent 执行。** 见下一节。

## 提权边界

Agent 子进程提不了权，这不是要绕开的 bug，而是设计本身。实际情况是：ACP 子进程跑在 `NoNewPrivs=1` 下，`sudo` / `pkexec` 的 setuid 位**会被内核直接忽略**——弹窗能出来，命令照样 EPERM。

所以 Baozi 把这件事拆成两半：

1. Bridge 检测工具调用里的 `sudo / su / doas / pkexec`，并且去读**Agent 子进程**的 `/proc/<pid>/status` 里的 `NoNewPrivs`，确认它真的提不了权。
2. 命令交给宿主，由宿主自己跑 `pkexec`（经 `systemd-run --user` 起一个单元，让 polkit 弹窗挂在活着的单元上，而不是挂在可能正在关闭的窗口上）。
3. 看门狗在 180 秒后收掉没被授权的尝试。
4. 结果给用户、进转录——**不**当作 Agent 自己跑过的结果回灌进它的上下文。

两个直接后果，值得直说：权限卡里的“允许”永远换不来 root；需要 root 的命令也没法靠“批准”变成能跑。它要么走宿主这条路，要么就不发生。

## 依赖

- Linux + X11（在 Deepin 23 / Debian 13 上开发）。
- Qt 6 运行时：Core、Gui、Widgets、Network、WebEngineWidgets、WebEngineCore、WebChannel；外加 `libx11-6`、`libxss1`。
- 编译：C++17 编译器 + Qt 的 `moc`。WebEngine 头文件已随仓库放在 `.qt-headers/`，不需要 `-dev` 包。
- `PATH` 上有豆包 CLI，以 `doubao acp serve -C <cwd>` 启动（安装：`npm i -g '@bytedance/doubao-cli'`），真实使用还需登录豆包账号。
- `BAOZI_DOUBAO=/path/to/binary` 可以换掉子进程，但那个可执行文件必须接受同样的 `acp serve -C` 命令行。

## 构建与运行

```bash
./baozi_build.sh                     # → ./baozi
cd proxy-rs && cargo build --release   # → target/release/acp-ask-proxy

./package_deb.sh                       # → baozi_0.9.17_amd64.deb
sudo dpkg -i baozi_0.9.17_amd64.deb
```

直接在源码树里跑：

```bash
./baozi --cwd "$HOME/project" --title "重构"
```

可选参数：`--shot out.png --shot-delay 1200` 渲染一张截图然后退出，用于视觉回归。

如果 `PATH` 上没有 `acp-ask-proxy`，Baozi 会去 `~/.local/bin` 找。找不到时窗口照常可用，只是权限决策走窗口内的卡片，不再交给桌面弹窗。

## 仓库结构

| 路径 | 内容 |
|---|---|
| `baozi.cpp` | 窗口、HTML/CSS/JS UI、流式渲染、队列、时间线 |
| `baozi_acp.cpp/h` | stdio 上的 ACP 传输：拉起进程、JSON-RPC、会话生命周期、重连 |
| `baozi_bridge.cpp/h` | 工具调用拦截、策略、提权识别与移交 |
| `baozi_preview.cpp/h` | 预览窗：md / html / 图片 / 文本 / PDF（pdf.js）/ docx / xlsx |
| `baozi_registry.cpp/h` | 会话登记薄与转录绑定，`~/.local/share/baozi/registry.json` |
| `proxy-rs/` | `acp-ask-proxy`——把权限请求转成桌面弹窗的 ACP 中间人 |
| `res/` | Web UI，以及随仓库的 pdf.js、xlsx.js、mammoth.js |
| `assets/` | 图标 |
| `tests/` | 回归脚本 |

状态放在 `~/.config/baozi/`（配置）与 `~/.local/share/baozi/`（登记薄、转录、`qwebchannel.js`）。

## 已知限制

- 只支持 Linux/X11，暂时没有 Wayland 原生路径。
- 一个会话一个窗口，没有多窗口平铺——是有意推迟，不是漏掉。
- 附件按文件路径塞进 prompt 文本；ACP 这边目前没有 `image` 内容块，Baozi 不假装有。
- 除 Agent 自身的约束外，工具执行没有额外沙箱。

## 不登录也能看

```bash
baozi --demo
```

`--demo` 把 agent 换成随包的演示体（`tests/demo_agent.py`，安装到
`/usr/lib/baozi/demo_agent.py`）。它说的是真的 ACP，走同一条 stdio 传输、同一套界面，
只是模型是写死的：时间线、权限卡、L3 按住确认都能看到，不消耗账号，也不需要登录。
`DEMO_MODE=permission` 让它停在权限卡上，默认跑完一整轮。

## 姊妹项目

- **[ask-gateway](https://github.com/yuewanghai/ask-gateway)** —— 决策网关。
  Agent 需要的是“选哪个”而不是“能不能”时，Baozi 把问题交给 Ask，由它管自己的窗口、
  时间条和作用域。两个项目都是 MIT。

## 链接

- 仓库：https://github.com/yuewanghai/baozi
- 问题反馈：https://github.com/yuewanghai/baozi/issues
- 截图：`docs/screenshots/`

## 许可

MIT，见 [LICENSE](LICENSE)。Copyright (c) 2026 yuewanghai。

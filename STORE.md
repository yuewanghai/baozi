# 商店投递材料 · Baozi

deepin 社区投递系统（appdelivery.deepin.org.cn）需要的字段都在这里，复制即可。

## 基本信息

| 字段 | 内容 |
|---|---|
| 应用名称 | Baozi |
| 包名 | baozi |
| 版本 | 0.9.17 |
| 适配系统 | deepin 23 / x86_64 |
| 分类 | 开发工具 → 开发辅助（次选：实用工具） |
| 官网 / 源码 | https://github.com/yuewanghai/baozi |
| 维护者 | yuewanghai |
| 联系邮箱 | yuewanghai@users.noreply.github.com |

## 一句话介绍（≤100 字）

豆包 CLI 的桌面会话窗：一个窗口一个会话，工具调用有状态和耗时，权限四档、高危按住确认，提权交给宿主。

## 应用详情（≤1000 字）

Baozi 是豆包 CLI 的桌面会话窗，把原本只在终端里进行的 Agent 会话搬到一个独立窗口里。它自己不含模型，也不含 agent：子进程固定按 `doubao acp serve -C <工作空间>` 启动，所以它不是通用 ACP 客户端，驱动的是豆包 CLI。

因此有两个前提：本机要有 `doubao`（`npm i -g '@bytedance/doubao-cli'`），真实使用还要登录豆包账号。没装 CLI 时首屏不会空白，而是一张带安装命令和自检结果的引导卡。只想看界面的话，`baozi --demo` 会拉起一个随包的脚本化 agent，走同一套 ACP 协议，不需要 CLI、不需要账号、不联网。

一个窗口就是一个会话。会话状态、模型和思考强度都挂在这个窗口上；换工作空间等于重开会话，因为 ACP 里工作空间本身就是会话的一部分。

Agent 干活的时候输入框不会锁死。Enter 把消息排进队列，本轮结束后自动发出；需要插队时先取消当前轮再发。队列是真的队列，不是把输入框变灰。

每次工具调用都是一个步骤：有名称、有状态（等待／进行中／完成／失败）、有耗时、输出可折叠。超过一屏的思考块折成一行，点开才铺满。

权限请求以卡片出现，四档作答：允许一次、本任务内允许、拒绝、按住确认。高危（L3）操作只能走按住 1.2 秒这一条路，避免一次误点就把目录删掉。窗口里只记本任务的规则，重启即清，随时可撤。

提权不由 Agent 完成。Agent 子进程跑在 NoNewPrivs 下，sudo 和 pkexec 的 setuid 位会被内核忽略，所以需要 root 的命令交给宿主执行：由 Baozi 起一个 systemd 用户单元跑 pkexec，polkit 弹窗挂在活着的单元上，180 秒没人授权就收掉。结果给你，不回灌给 Agent。

预览窗支持 Markdown、HTML、图片、纯文本、PDF（pdf.js 渲染）、docx 与 xlsx，看文件不用切换应用。

演示模式（`--demo`）看到的是完整链路：时间线、工具步骤、权限卡、按住确认、中断，全部来自真实 ACP 流，只是模型是脚本化的，不消耗账号额度。

## 英文简介

Baozi is a Qt 6 desktop front end for the Doubao CLI. It ships no model and no
agent: the child is launched as `doubao acp serve`, so the CLI and a logged-in
account are the two preconditions, and `--demo` runs a bundled scripted agent for
evaluation. One window is one session; the input box stays usable during a turn; every tool call is a step with
state and duration; permission requests come as four-way cards and L3 operations
need a press-and-hold. Privilege escalation is performed by the host, never by the
agent, which runs with NoNewPrivs. Run `baozi --demo` to try it without an account.

## 截图（3 张，1050×700，均取自真实运行）

1. `docs/screenshots/01-empty.png` — 新建会话：工作空间、模型与思考强度
2. `docs/screenshots/02-timeline.png` — 一轮结束后的时间线与工具步骤
3. `docs/screenshots/03-permission.png` — 高危操作的权限卡（按住确认）

## 隐私说明

- 会话内容由你本机的 doubao CLI 发往其服务端，Baozi 自己不向任何第三方上报数据，也不含统计或崩溃上报 SDK。
- 本地留存：会话转录与登记薄在 `~/.local/share/baozi/`，窗口位置与偏好在 `~/.config/baozi/`。删除这两个目录即清空。
- 权限卡与提权记录留在本机，不上传。审计用的问答记录只在 Ask（姊妹项目）里出现，且同样只在本机。
- 演示模式（`--demo`）不联网、不读账号，全部内容由本地演示 agent 生成。

## 审核提示（给审核同学）

1. 这是豆包 CLI 的界面，不含模型、不含 agent：连真实服务需要 `npm i -g '@bytedance/doubao-cli'` 并登录豆包账号。没有 CLI 时首屏是带安装命令的引导卡（预期行为，不是崩溃）。审核期间请直接用 `baozi --demo`：完整时间线、权限卡、中断都能看到，无需 CLI、无需登录、不联网。
2. 包内只有 `baozi`、`acp-ask-proxy`、`qwebchannel.js`、桌面项、图标与 `demo_agent.py`；`postinst` 只刷新图标缓存，不写 systemd 单元、不改系统配置。
3. 应用会调用 `pkexec` 执行用户批准的提权命令，这是设计的一部分：Agent 侧被内核禁止提权，只能由宿主代为执行，且每次都需用户点击并在 polkit 对话框授权。
4. `--autoallow` 是给自动化测试用的开关，默认关闭，不带该参数时所有权限请求都会弹卡。

## 姊妹项目

- Ask（决策网关）：https://github.com/yuewanghai/ask-gateway —— 当 Agent 需要的是“选哪个”而不是“能不能”，问题会交给它弹窗。
# JTcli

> 原生 C++20 SSH / SFTP 桌面客户端 — 基于自研 jtUI 框架构建

[![license: MIT](https://img.shields.io/badge/license-MIT-green.svg)](./LICENSE)
[![release](https://img.shields.io/badge/release-v1.0.0-22C55E.svg)](#)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://en.cppreference.com/w/cpp/20)
[![CMake](https://img.shields.io/badge/CMake-3.25%2B-orange.svg)](https://cmake.org)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11-lightgrey.svg)](#)

> English version: [README.md](./README.md)  
> 官网: [https://jtai.cc](https://jtai.cc)

`JTcli` 是一款面向 Windows 桌面的轻量级 SSH / SFTP 工作站。它使用原生 C++20 编写, 不依赖浏览器运行时或托管 UI 层, 启动快、内存占用极低; 即使同时打开多个窗口、多个 SSH tab、文件传输 worker 和远程监控线程, 也能保持非常轻的资源占用。连接管理 / 终端 / 文件浏览 / 远程监控 / 一键部署在同一个窗口里完整呈现, 全栈基于自研 [jtUI](https://github.com/jwhna1/jtUI) 框架(随仓库内嵌于 `jtUI-v1.0-rc/` 目录): 现代简约风格, 深 / 浅色主题切换, 中 / 英双语, 单 exe 便携部署。

---

## 主要特性

### 终端
- 完整 VT/ANSI 终端 — 8 色 / 256 色 / truecolor / 兼容 vim / htop / tmux / claude / npm 等 TUI
- Block-element / dingbat 字符像素级渲染, 无 1px 缝隙
- Reflow + 横向滚动 + 历史搜索 (Ctrl+Shift+F) + scrollback 5000 行
- 鼠标选区 + Ctrl+Shift+C / V 复制粘贴 + OSC 52 剪贴板透传
- Ctrl++ / Ctrl+- / Ctrl+0 字体缩放, PTY resize 自动同步远端 cols × rows

### 连接管理 + 多 tab
- N 个远程主机**真·并发**连接 — 每个 tab 独立 session, 切换 tab 不重连
- 浏览器风格 tab — 顶部 accent 高亮条标识当前 tab, 「+」追加 / × 关闭
- 连接条目持久化 (`<exe>/config/connections.json`), hover 编辑, 双击启动
- 认证方式: 密码 + 公钥 (含「浏览…」文件选择器)

### SFTP 文件浏览
- 双栏 tree + list 布局, 可拖拽分割条调整宽度
- 列头点击切换排序 (名称 / 大小 / 时间), 路径栏可编辑回车跳转
- 异步加载 — sftp_list 走 worker 线程, UI 不阻塞
- 完整右键菜单 — 刷新 / 打开 / 打开方式 (二级菜单切换 系统默认 vs jtcli 编辑器) / 复制路径 / 下载 / 上传 / 打包传输 / 新建文件夹 / 重命名 / 删除 / 快速删除 / 文件权限
- 副 SSH 通道传输 — 上传 / 下载不阻塞主连接的终端 / 监控 / 文件浏览

### 远程主机监控
- Sidebar 实时显示远端 CPU / 内存 / 网速 / 进程列表 / 磁盘
- Sparkline 图表 — CPU / 内存 / 网速三条折线, 最近 60 帧
- 即时 CPU — 走 `/proc/<pid>/stat` 差分算瞬时值, 跟整机口径一致

### 一键部署
- 内置 7 个项目 recipe — SQLite / Node.js 24 LTS / Python 3.11 / MySQL 8 / PostgreSQL 17 / openclaw / hermes-agent
- 5 步向导 — 系统准备 → 配置参数 → 确认命令 → 执行 → 完成
- 自动探测目标已装 / 未装状态, 支持卸载

### 工程化
- 原生 C++20 桌面技术栈 — 不内嵌浏览器运行时, 非 Electron, 无托管 UI VM。
- 极低内存占用 — 面向多 SSH tab、多传输线程、多监控线程场景设计, 长时间运行依旧轻量。
- 单 exe 便携 — 配置 / 日志 / 崩溃 dump 全部落在 exe 同级 `config/` 目录, U 盘可随身
- 崩溃捕获 — SEH / abort / terminate / CRT 非法参数, 触发时落 .dmp + 符号化栈到 `config/logs/`
- 深 / 浅色主题 + 中 / 英文 一键切换, 配置持久化

---

## 截图

<p align="center">
  <img alt="JTcli — 深色主题" src="docs/screenshot-dark.png" width="900">
  <br><sub>深色主题</sub>
</p>

<p align="center">
  <img alt="JTcli — 浅色主题" src="docs/screenshot-light.png" width="900">
  <br><sub>浅色主题</sub>
</p>

---

## 技术栈

| 层 | 技术 |
|---|---|
| 语言 | C++20 |
| 构建 | CMake ≥ 3.25 + Visual Studio 2022 (MSVC v143) |
| 包管理 | vcpkg (manifest 模式) |
| SSH | libssh2 (vcpkg 拉取) |
| 渲染 | Direct2D + DirectWrite |
| 平台 | Windows 10 / 11 (x64) |
| UI 框架 | 自研 [jtUI](https://github.com/jwhna1/jtUI) (内嵌于 `jtUI-v1.0-rc/`) |

---

## 编译

### 主线: Windows MSVC + vcpkg

**依赖**:

| 工具 | 版本 |
|---|---|
| Visual Studio 2022 | 17.x, 含 MSVC v143 + Windows SDK |
| CMake | ≥ 3.25 |
| vcpkg | 默认装在 `C:\vcpkg` (在别处见下文) |

**步骤**:

```powershell
git clone <repo-url> jtcli
cd jtcli

# Debug 构建
cmake --preset windows-msvc-debug
cmake --build --preset build-msvc-debug

# Release 构建
cmake --preset windows-msvc-release
cmake --build --preset build-msvc-release
```

**首次 configure** vcpkg 会按 `vcpkg.json` 自动拉取并编译 libssh2, 耗时几分钟。完成后 build 目录:

```
build/windows-msvc-debug/Debug/jtcli.exe
build/windows-msvc-release/Release/jtcli.exe
```

**vcpkg 装在别处** — `CMakePresets.json` 默认 `CMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake`。如果你的 vcpkg 不在 `C:\vcpkg`, 在项目根新建 `CMakeUserPresets.json` 覆写:

```json
{
  "version": 3,
  "configurePresets": [
    {
      "name": "windows-msvc-debug",
      "inherits": "windows-msvc-debug",
      "cacheVariables": {
        "CMAKE_TOOLCHAIN_FILE": "D:/your-path/vcpkg/scripts/buildsystems/vcpkg.cmake"
      }
    }
  ]
}
```

**stub 模式** — 如果 configure 日志看到 `jtcli: libssh2 NOT found — SshSession will use stub`, 说明 vcpkg 没拉到 libssh2, SSH 进 stub 模式 (UI 可走, 不能真连远端)。

### 副线: Linux mingw 交叉编译 (仅 UI 验证, 无 libssh2)

只为跨平台编译 sanity check, 编出来是 stub 版本, **不能连真实服务器**。

**依赖** (Ubuntu/Debian):

```bash
sudo apt install g++-mingw-w64-x86-64 ninja-build cmake
```

**步骤**:

```bash
cmake --preset mingw-cross
cmake --build --preset build-mingw-cross
```

---

## 使用

**首次启动**:

1. 主窗口左侧 sidebar 显示空连接列表 + 「+ 新建连接」按钮
2. 点击「+ 新建连接」, 填名称 / 主机 / 端口 / 用户名 / 认证方式 / 密码 (或私钥)
3. 双击连接条目登录 → 进入终端
4. 顶部 tab 栏可追加 (「+」) / 切换 / 关闭多个会话, **互不重连**

**常用快捷键**:

| 快捷键 | 功能 |
|---|---|
| `Ctrl+Shift+C` / `Ctrl+Shift+V` | 复制 / 粘贴 (终端选区 / 焦点输入框) |
| `Ctrl+Shift+F` | 终端历史搜索 (FindBar) |
| `Ctrl++` / `Ctrl+-` / `Ctrl+0` | 终端字体放大 / 缩小 / 重置 |
| `PgUp` / `PgDn` | scrollback 翻页 |
| `Home` / `End` (滚动浏览中) | 跳最旧 / 跳最新 (live) |
| `Esc` | 关闭浮层 (FindBar / 右键菜单 / 模态对话框) |

**配置文件位置**:

```
jtcli.exe
config/
├─ settings.json       # 主题 + 语言 + 默认双击打开方式
├─ connections.json    # 连接列表 (ndjson, 每行一条)
└─ logs/               # 程序日志 + 崩溃 dump
```

整个文件夹拷到 U 盘 / 别处, 状态完整跟着走。

---

## 项目结构

```
jtcli/
├── CMakeLists.txt           # 顶层构建脚本
├── CMakePresets.json        # 构建预设
├── vcpkg.json               # 依赖清单 (libssh2)
├── LICENSE                  # MIT + 第三方归属
├── README.md                # English
├── README.zh-CN.md          # 中文
├── SECURITY.md              # 安全策略
├── CODE_OF_CONDUCT.md       # 行为准则
├── CONTRIBUTING.md          # 贡献指南
├── src/
│   ├── main.cpp             # 入口, 信号订阅链, 全局快捷键
│   └── app/
│       ├── main_window.cpp  # 主窗口布局 (标题栏 / sidebar / workspace)
│       ├── ssh/             # libssh2 接入, 真终端 channel, SFTP 包装
│       ├── terminal/        # cell-grid + VT/ANSI 解析 + reflow
│       ├── widgets/         # 自管 widget (TerminalView / FileBrowser / ContextMenu …)
│       ├── deploy/          # 一键部署 — recipe 引擎 + orchestrator
│       ├── dialogs/         # 新建连接 / 各种 modal
│       └── native/          # Win32 平台胶水 (剪贴板 / 文件选择器 / 鼠标光标)
├── docs/                    # 截图
└── jtUI-v1.0-rc/            # 自研 UI 框架, 跨 widget Layout + Direct2D 渲染后端
```

---

## 治理文档

- [LICENSE](./LICENSE) — MIT 许可证 + 第三方组件归属
- [SECURITY.md](./SECURITY.md) — 安全漏洞披露流程
- [CODE_OF_CONDUCT.md](./CODE_OF_CONDUCT.md) — 行为准则
- [CONTRIBUTING.md](./CONTRIBUTING.md) — 贡献指南

---

## 协议

[MIT License](./LICENSE) — © 2026 曾能混 \<jwhna1@gmail.com\>

---

## 致谢

- [jtUI](https://github.com/jwhna1/jtUI) — 自研 UI 框架, MIT
- [libssh2](https://www.libssh2.org/) — BSD-3-Clause
- [vcpkg](https://github.com/microsoft/vcpkg) — MIT
- Microsoft DirectX (Direct2D / DirectWrite)
- Cascadia Mono 等终端字体

---

## 作者

| 角色 | 名 | 联系 |
|---|---|---|
| 主创 / 维护 | 曾能混 | \<jwhna1@gmail.com\> |

官网: [https://jtai.cc](https://jtai.cc)

欢迎 issue / PR / 邮件反馈使用问题。

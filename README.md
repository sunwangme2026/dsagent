# dsagent

一个带 gpui 界面的 DeepSeek 编码 agent：读代码、改文件、跑命令，全在一个窗口里。

独立项目——不依赖任何其他仓库。

[![build](https://github.com/sunwangme2026/dsagent/actions/workflows/build.yml/badge.svg)](https://github.com/sunwangme2026/dsagent/actions/workflows/build.yml)

## 特点

- **单 exe，无运行时依赖**：gpui 以官方合并版（amalgam）内置，JSON 是 header-only，
  HTTPS 走 WinHTTP（系统证书库）——**不需要 OpenSSL，也不用带 DLL**
- **流式输出**：SSE 逐块解析，边生成边显示；可随时取消
- **思考链**：`Thinking = 1` 时单独显示 reasoning 内容
- **工具调用**：read / write / edit / bash / grep / find / ls
- **会话持久化**：存在磁盘上，重启后继续
- **内置人格**：系统提示词有代码内默认值，`dsagent.ini` 可覆盖

## 构建

前置：Visual Studio 2022（MSVC v143）、CMake 3.20+。

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

或者用 Ninja（更快）：

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

产物：`dist\dsagent.exe`（约 6 MB）。

> 编译时间几乎全在 `third_party/gpui/gpui.cpp` 上：30 万行的合并单文件，第一次约 2–3 分钟；
> 之后改 `src/` 只重编那几个小文件，几秒钟。

## 测试

```bat
ctest --test-dir build -C Release --output-on-failure
```

62 个用例，覆盖配置解析、会话存储、工具实现；全部离线，不访问网络。

## 配置

把 `dist\dsagent.ini.example` 复制成 `dist\dsagent.ini`：

```ini
[Api]
BaseUrl        = https://api.deepseek.com
Model          = deepseek-flash
ApiKeyEnv      = DEEPSEEK_API_KEY
TimeoutSeconds = 120

[Agent]
MaxSteps = 8
SystemPrompt = 可选，覆盖内置人格

[Tools]
WorkspaceRoot = D:\your\repo
AllowWrite = 1
AllowExec  = 1
```

**没有 ini 也能跑**：全部用代码内默认值（`deepseek-flash`、120 秒、8 步、
工作区=exe 目录、内置系统提示词）。API key 优先从环境变量取，其次才读 ini 里的 `ApiKey`。

> 不要把真实 key 提交进仓库——`.gitignore` 已经排除 `*.ini` 和 `dist/`。

## 目录

```
src/
  agent/            agent 层（不含 UI）
    config.*        读 ini + 环境变量，带默认值
    llm_client.*    DeepSeek 流式客户端（WinHTTP，SSE，可取消）
    session_store.* 会话持久化（jsonl）
    tools.*         read/write/edit/bash/grep/find/ls
  main.cpp          gpui 界面
tests/              agent 层单测（doctest）
third_party/
  gpui/             gpui 合并版 + quickjs（来源见 third_party/gpui/SYNC.md）
  nlohmann/         json.hpp
  doctest/          单测框架
```

## 更新 gpui

```bash
git clone https://github.com/kjk/gpui-kit-cpp-dist
cp gpui-kit-cpp-dist/gpui.h gpui-kit-cpp-dist/gpui.cpp third_party/gpui/
cp gpui-kit-cpp-dist/quickjs/* third_party/gpui/quickjs/
```

把来源提交记到 `third_party/gpui/SYNC.md`。

## 许可

MIT，见 [LICENSE](LICENSE)。内置的第三方库保留各自许可。

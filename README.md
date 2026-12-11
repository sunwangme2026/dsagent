# dsagent

一个带 gpui 界面的 DeepSeek 编码 agent：读代码、改文件、跑命令，全在一个窗口里。

从 `hft_framework` 里拆出来的独立项目——不再依赖那个仓库的任何东西。

## 特点

- **单 exe，无运行时依赖**：gpui 以官方合并版（amalgam）内置，JSON 是 header-only，
  HTTPS 走 WinHTTP（系统证书库），**不需要 OpenSSL，也不用带 DLL**
- **流式输出**：SSE 逐块解析，边生成边显示；支持取消
- **思考链**：`Thinking = 1` 时单独显示 reasoning 内容
- **工具调用**：read / write / edit / bash / grep / find / ls
- **会话持久化**：会话存在磁盘上，重启后可继续

## 构建

前置：Visual Studio 2022（MSVC v143）、CMake 3.20+、Ninja（可选）。

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

产物：`dist\dsagent.exe`（约 6 MB）。

> 编译时间几乎全在 `third_party/gpui/gpui.cpp` 上：它是 30 万行的合并单文件，
> 第一次编译约 2–3 分钟；之后改 `src/` 下的代码只重编那几个小文件，几秒钟。

## 配置

把 `dist\dsagent.ini.example` 复制成 `dist\dsagent.ini`：

```ini
[Api]
BaseUrl      = https://api.deepseek.com
Model        = deepseek-flash
ApiKeyEnv    = DEEPSEEK_API_KEY
TimeoutSeconds = 120

[Agent]
MaxSteps = 8
WorkspaceRoot = D:\your\repo
AllowWrite = 1
AllowExec  = 1
```

API key 优先从环境变量取（`ApiKeyEnv` 指定的名字）；没有才读 ini 里的 `ApiKey`。
**不要把真实 key 提交进仓库。**

## 目录

```
src/
  agent/            agent 层（不含 UI）
    config.*        读 ini + 环境变量
    llm_client.*    DeepSeek 流式客户端（WinHTTP，SSE）
    session_store.* 会话持久化
    tools.*         read/write/edit/bash/grep/find/ls
  main.cpp          gpui 界面
tests/              agent 层单测（doctest）
third_party/
  gpui/             gpui 合并版 + quickjs（见 third_party/gpui/SYNC.md）
  nlohmann/         json.hpp
```

## 更新 gpui

```bash
git clone https://github.com/kjk/gpui-kit-cpp-dist
cp gpui-kit-cpp-dist/gpui.h gpui-kit-cpp-dist/gpui.cpp third_party/gpui/
cp gpui-kit-cpp-dist/quickjs/* third_party/gpui/quickjs/
```

记录来源提交到 `third_party/gpui/SYNC.md`。

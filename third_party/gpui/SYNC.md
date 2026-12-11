# gpui 快照（third_party/gpui）

这里的 `gpui.h` / `gpui.cpp` 是上游 [kjk/gpui-kit-cpp](https://github.com/kjk/gpui-kit-cpp)
用它的合并（amalgam）工具生成的两个文件，不要在本地改；要改请改上游再重新同步。

## 当前版本

| 项 | 值 |
|---|---|
| 来源仓库 | `https://github.com/kjk/gpui-kit-cpp-dist`（上游官方发布的合并版） |
| dist 提交 | `42d653e`（"updating to … 7e879c66"，对应上游 `kjk/gpui-kit-cpp` 的 `7e879c66`） |
| 本地分支 | 无——不需要本地补丁，两个修复都已进上游 |
| 同步日期 | 2026-12-11 |
| gpui.h | 1,662,482 字节 / 52,813 行 |
| gpui.cpp | 10,649,466 字节 / 307,842 行 |
| quickjs | 随 `gpui-kit-cpp-dist/quickjs/` 一起复制 |

## 两个本地修复的去向（已退役）

之前维护的两个本地修复都已随 PR #18 合并进上游，同步到 `7e879c66` 之后
**不再需要任何本地补丁**：

1. **滚动偏移在布局时被 clamp**（issue 17）— 上游已含 `LayoutMarkOwnScrollExtent`
   与 `tests/ScrollbarTests.cpp` 的 `AnOffsetTheBoxGrewPastIsDropped`。
2. **虚拟列表 spacer 不参与收缩** — 上游已含 `examples/story/scrollbar.cpp` 的
   `Shrink0()` 和 `examples/scroll_virtual.cpp`。

原来的补丁记录（`patches/gpui-local-patches.md`）已删除；需要考古时见 `git log`
里 `780259e` 与 `ec004a1` 两个提交。

## 关于 dist 仓库

`gpui-kit-cpp-dist` 是上游用 `cmd/update-dist.ts` 生成并发布的产物，**不需要装 bun**：

- `gpui.h` / `gpui.cpp` —— 我们要的两个文件（C++20 合并版）
- `quickjs/` —— JS 引擎，shell 用
- `extras/`、`examples/`、`web/`、`gpui_shell/` —— 其他合并库和示例，本项目用不到

## 怎么同步

```bash
# 1) 更新上游（需要 bun：https://bun.sh，用于跑它的 TS 工具）
cd <gpui-kit-cpp>
git fetch origin && git checkout issue-17-shots
git rebase origin/main          # 冲突点通常：cmd/build.ts（新增示例）、src/gpui/gpui.h、port-status.md

# 2) 生成合并版（-work 只生成到 .work/，不发布、不提交）
bun cmd/update-dist.ts -work

# 3) 复制到本仓库
cp .work/gpui.h      <repo>/third_party/gpui/gpui.h
cp .work/gpui.cpp    <repo>/third_party/gpui/gpui.cpp
cp .work/quickjs/quickjs.c .work/quickjs/quickjs.h <repo>/third_party/gpui/quickjs/

# 4) 重新构建并跑测试
cmake --build build --config Release
dist\hft_tests.exe && dist\hft_agent_tests.exe && dist\hft_gui_tests.exe
```

## 同步记录

- **2026-12-09**：从 `6bbb0dfd`(trial-merge) 同步到上游 main `d1bcac68`（+251 commits）。
  - 全量重建零编译错误；`hft_tests` 578、`hft_agent_tests` 59、`hft_gui_tests` 25 全过；
    `dsagent` / `kline_service_gpui` / `mini_trader_gpui` / `data_explorer_gpui` / `backtest_gpui` 五个工具都能起。
  - 两个本地修复已 rebase 到 `d1bcac68`，检查过**上游没有修**：
    把 `AnOffsetTheBoxGrewPastIsDropped` 插进上游 main 的测试里跑，`1 of 596004 checks` 失败
    （`scrollY` 仍是 300，应为 0）；rebase 后同一套测试 `596004 checks` 全过。
    上游 main 的 `examples/story/scrollbar.cpp` 两个 spacer 仍没有 `Shrink0()`。
  - 本快照就是用 rebase 后的 `issue-17-shots` 生成的，因此包含上面两个修复。

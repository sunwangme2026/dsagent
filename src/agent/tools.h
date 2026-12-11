#pragma once

/* Pi 的七个工具：read / write / edit / bash / grep / find / ls。
 *
 * 全部限制在 config.workspaceRoot 里；写文件和执行命令由 AllowWrite / AllowExec 控制
 * （默认开放，不弹确认）。 */

#include <string>
#include <vector>

#include "agent/config.h"
#include "agent/llm_client.h"
#include "nlohmann/json.hpp"

namespace dsagent {

struct ToolResult {
    bool ok = false;
    std::string content;  // 回给模型的文本（JSON 或纯文本）
};

// OpenAI function-calling 格式的工具定义（7 个）
nlohmann::json ToolDefinitionsJson();

// 兼容旧调用点：Pi 的语义下所有工具都直接执行，不需要确认
bool ToolNeedsConfirm(const std::string& name);

// 当前会用哪个 shell："bash" 或 "cmd"；path 是 bash.exe 的绝对路径（cmd 时为空）
struct ShellInfo {
    std::string kind;
    std::string path;
};
ShellInfo DetectedShell(const AgentConfig& cfg);

// 执行一次工具调用；args 是 JSON 文本
// cancel 非空时，长工具（bash / grep / find）会定期检查它并提前结束
ToolResult ExecuteTool(const AgentConfig& cfg, const std::string& name,
                       const std::string& argsJson, std::atomic<bool>* cancel = nullptr);

}  // namespace dsagent

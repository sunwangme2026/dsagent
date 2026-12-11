#pragma once

/* DeepSeek（OpenAI 兼容）流式客户端。
 *
 * 阻塞式：调用方在自己的线程里跑（UI 用 std::thread / ExecSpawn），
 * 通过回调把增量文本交出去。取消用 std::atomic<bool>。 */

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace dsagent {

struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments;  // JSON 文本
};

struct ChatMessage {
    std::string role;  // "system" / "user" / "assistant" / "tool"
    std::string content;
    // 思维链：不带 tools 的请求可以不回传；带 tools 时必须回传（官方文档要求）
    std::string reasoning;
    std::vector<ToolCall> toolCalls;  // assistant 请求的工具调用
    std::string toolCallId;           // role == "tool" 时对应哪一次调用
};

struct StreamResult {
    bool ok = false;
    std::string title;  // 会话标题（title.enabled 时返回）
    bool cancelled = false;
    std::string error;
    int promptTokens = 0;
    int completionTokens = 0;
    std::string finishReason;
    std::vector<ToolCall> toolCalls;  // finish_reason == "tool_calls" 时非空
};

// 请求体 JSON（toolsJson 为空表示不带工具）；单测直接比对结构
std::string BuildRequestJson(const std::string& model, const std::vector<ChatMessage>& messages,
                             bool thinking, const std::string& reasoningEffort,
                             const std::string& toolsJson);

// 逐条喂 SSE data（不含 "data: " 前缀），累积成一次完整响应。
// 空 payload 返回 true；[DONE] 返回 false。
struct SseAccumulator {
    std::string content;
    std::string thought;
    std::string title;
    std::string finishReason;
    std::string error;  // 服务端 error.message
    std::vector<ToolCall> toolCalls;
    int promptTokens = 0;
    int completionTokens = 0;
    bool hasUsage = false;

    bool Feed(const std::string& payload);
};

class LlmClient {
public:
    LlmClient(std::string baseUrl, std::string apiKey, std::string model, int timeoutSeconds,
              bool thinking = true, std::string reasoningEffort = "high");

    // onDelta：正文增量；onThinking：思维链增量（思考模式）。都可以为空。
    // toolsJson 为空表示不启用工具；非空时会把思维链回传（工具轮次要求）
    StreamResult StreamChat(const std::vector<ChatMessage>& messages,
                            const std::function<void(const std::string&)>& onDelta,
                            std::atomic<bool>* cancel,
                            const std::function<void(const std::string&)>& onThinking = {},
                            const std::string& toolsJson = {}) const;

    const std::string& model() const { return model_; }

private:
    std::string baseUrl_;
    std::string apiKey_;
    std::string model_;
    int timeoutSeconds_ = 120;
    bool thinking_ = true;
    std::string reasoningEffort_ = "high";
};

}  // namespace dsagent

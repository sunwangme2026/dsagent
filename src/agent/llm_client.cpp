#include "agent/llm_client.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <string>

#include <functional>
#include <windows.h>
#include <winhttp.h>

namespace dsagent {
namespace {

struct Endpoint {
    std::string schemeHostPort;
    std::string pathPrefix;  // 可能为空，也可能是 "/v1"
};

// 把 "https://api.deepseek.com/v1" 拆成 (https://api.deepseek.com, /v1)
Endpoint ParseEndpoint(const std::string& baseUrl) {
    Endpoint out;
    std::string url = baseUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();

    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        out.schemeHostPort = "https://" + url;
        return out;
    }
    const size_t hostStart = schemeEnd + 3;
    const size_t slash = url.find('/', hostStart);
    if (slash == std::string::npos) {
        out.schemeHostPort = url;
        return out;
    }
    out.schemeHostPort = url.substr(0, slash);
    out.pathPrefix = url.substr(slash);
    return out;
}

std::string BuildPayload(const std::string& model, const std::vector<ChatMessage>& messages,
                         bool thinking, const std::string& reasoningEffort,
                         const std::string& toolsJson) {
    nlohmann::json body;
    body["model"] = model;
    body["stream"] = true;
    // 官方文档：thinking 打开时用 reasoning_effort 调强度；关闭则传 disabled。
    body["thinking"] = {{"type", thinking ? "enabled" : "disabled"}};
    if (thinking) body["reasoning_effort"] = reasoningEffort;
    body["title"] = {{"enabled", true}};  // 让服务端顺带给会话标题
    const bool withTools = !toolsJson.empty();
    if (withTools) {
        const auto parsedTools = nlohmann::json::parse(toolsJson, nullptr, false);
        if (!parsedTools.is_discarded()) body["tools"] = parsedTools;
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : messages) {
        if (m.role.empty()) continue;
        nlohmann::json item{{"role", m.role}};
        if (m.role == "tool") {
            item["tool_call_id"] = m.toolCallId;
            item["content"] = m.content;
            arr.push_back(std::move(item));
            continue;
        }
        // 官方文档：带 tools 的请求必须回传 reasoning_content
        if (withTools && !m.reasoning.empty()) item["reasoning_content"] = m.reasoning;
        item["content"] = m.content;
        if (!m.toolCalls.empty()) {
            nlohmann::json calls = nlohmann::json::array();
            for (const auto& call : m.toolCalls) {
                calls.push_back({{"id", call.id},
                                 {"type", "function"},
                                 {"function", {{"name", call.name}, {"arguments", call.arguments}}}});
            }
            item["tool_calls"] = std::move(calls);
        }
        arr.push_back(std::move(item));
    }
    body["messages"] = std::move(arr);
    return body.dump();
}

}  // namespace

// A streamed POST: the answer is SSE and arrives while it is produced. WinHTTP is
// the platform's client, so TLS comes from the system certificate store and no
// OpenSSL has to be shipped.
struct WinHttpSession {
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;

    ~WinHttpSession() {
        if (request) WinHttpCloseHandle(request);
        if (connect) WinHttpCloseHandle(connect);
        if (session) WinHttpCloseHandle(session);
    }
};

std::wstring Widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n);
    return out;
}

std::string WinHttpErrorText(DWORD code) {
    wchar_t* buf = nullptr;
    const DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, (LPWSTR)&buf, 0, nullptr);
    std::string out;
    if (n && buf) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, buf, (int)n, nullptr, 0, nullptr, nullptr);
        out.resize((size_t)len);
        WideCharToMultiByte(CP_UTF8, 0, buf, (int)n, out.data(), len, nullptr, nullptr);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    }
    if (buf) LocalFree(buf);
    if (out.empty()) out = "WinHTTP error " + std::to_string(code);
    return out;
}

struct ParsedUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool https = true;
};

bool ParseUrl(const std::string& url, ParsedUrl* out) {
    std::wstring w = Widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(w.c_str(), (DWORD)w.size(), 0, &uc)) return false;
    out->https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    out->host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out->port = uc.nPort;
    out->path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) out->path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (out->path.empty()) out->path = L"/";
    return true;
}

// Feed the body as it arrives; false stops the transfer.
bool WinHttpStreamBody(HINTERNET request, const std::function<bool(const char*, size_t)>& onChunk) {
    char buf[8192];
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request, &avail)) return false;
        if (avail == 0) return true;
        const DWORD want = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
        DWORD read = 0;
        if (!WinHttpReadData(request, buf, want, &read)) return false;
        if (read == 0) return true;
        if (!onChunk(buf, (size_t)read)) return false;
    }
}

std::string BuildRequestJson(const std::string& model, const std::vector<ChatMessage>& messages,
                             bool thinking, const std::string& reasoningEffort,
                             const std::string& toolsJson) {
    return BuildPayload(model, messages, thinking, reasoningEffort, toolsJson);
}

bool SseAccumulator::Feed(const std::string& payload) {
    if (payload == "[DONE]") return false;
    if (payload.empty()) return true;
    nlohmann::json chunk = nlohmann::json::parse(payload, nullptr, false);
    if (chunk.is_discarded()) return true;
    if (chunk.contains("error") && !chunk["error"].is_null()) {
        const auto& err = chunk["error"];
        if (err.is_object()) error = err.value("message", "接口返回错误");
        else if (err.is_string()) error = err.get<std::string>();
        else error = "接口返回错误";
        return true;
    }
    if (chunk.contains("title") && chunk["title"].is_string() && title.empty()) {
        title = chunk["title"].get<std::string>();
    }
    if (chunk.contains("usage") && chunk["usage"].is_object()) {
        const auto& usage = chunk["usage"];
        promptTokens = usage.value("prompt_tokens", promptTokens);
        completionTokens = usage.value("completion_tokens", completionTokens);
        hasUsage = true;
    }
    if (!chunk.contains("choices") || !chunk["choices"].is_array()) return true;
    for (const auto& choice : chunk["choices"]) {
        if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
            const std::string reason = choice["finish_reason"].get<std::string>();
            if (!reason.empty()) finishReason = reason;
        }
        if (!choice.contains("delta")) continue;
        const auto& delta = choice["delta"];
        if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
            thought += delta["reasoning_content"].get<std::string>();
        }
        if (delta.contains("content") && delta["content"].is_string()) {
            content += delta["content"].get<std::string>();
        }
        if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
            for (const auto& call : delta["tool_calls"]) {
                const int index = call.value("index", 0);
                if (index < 0 || index > 32) continue;
                if ((int)toolCalls.size() <= index) toolCalls.resize((size_t)index + 1);
                ToolCall& slot = toolCalls[(size_t)index];
                if (call.contains("id") && call["id"].is_string()) slot.id = call["id"].get<std::string>();
                if (call.contains("function") && call["function"].is_object()) {
                    const auto& fn = call["function"];
                    if (fn.contains("name") && fn["name"].is_string()) {
                        slot.name = fn["name"].get<std::string>();
                    }
                    if (fn.contains("arguments") && fn["arguments"].is_string()) {
                        slot.arguments += fn["arguments"].get<std::string>();
                    }
                }
            }
        }
    }
    return true;
}

LlmClient::LlmClient(std::string baseUrl, std::string apiKey, std::string model,
                     int timeoutSeconds, bool thinking, std::string reasoningEffort)
    : baseUrl_(std::move(baseUrl)),
      apiKey_(std::move(apiKey)),
      model_(std::move(model)),
      timeoutSeconds_(timeoutSeconds > 0 ? timeoutSeconds : 120),
      thinking_(thinking),
      reasoningEffort_(std::move(reasoningEffort)) {}

StreamResult LlmClient::StreamChat(const std::vector<ChatMessage>& messages,
                                   const std::function<void(const std::string&)>& onDelta,
                                   std::atomic<bool>* cancel,
                                   const std::function<void(const std::string&)>& onThinking,
                                   const std::string& toolsJson) const {
    StreamResult result;
    if (apiKey_.empty()) {
        result.error = "没有 API key";
        return result;
    }

    const Endpoint endpoint = ParseEndpoint(baseUrl_);
    const std::string url = endpoint.schemeHostPort + endpoint.pathPrefix + "/chat/completions";

    int status = 0;
    std::string raw;
    std::string buffer;   // SSE 分片缓冲
    bool streamError = false;
    std::string streamErrorText;

    auto handleEvent = [&](const std::string& payload) {
        if (payload == "[DONE]") return;
        nlohmann::json chunk = nlohmann::json::parse(payload, nullptr, false);
        if (chunk.is_discarded()) return;
        if (chunk.contains("error") && !chunk["error"].is_null()) {
            const auto& err = chunk["error"];
            streamError = true;
            streamErrorText = err.value("message", "接口返回错误");
            return;
        }
        if (!chunk.contains("choices") || !chunk["choices"].is_array()) return;
        for (const auto& choice : chunk["choices"]) {
            if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
                const std::string reason = choice["finish_reason"].get<std::string>();
                if (!reason.empty()) result.finishReason = reason;
            }
            if (!choice.contains("delta")) continue;
            const auto& delta = choice["delta"];
            if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
                const std::string piece = delta["reasoning_content"].get<std::string>();
                if (!piece.empty() && onThinking) onThinking(piece);
            }
            if (delta.contains("content") && delta["content"].is_string()) {
                const std::string piece = delta["content"].get<std::string>();
                if (!piece.empty() && onDelta) onDelta(piece);
            }
            if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                for (const auto& call : delta["tool_calls"]) {
                    const int index = call.value("index", 0);
                    if (index < 0 || index > 32) continue;
                    if ((int)result.toolCalls.size() <= index) result.toolCalls.resize((size_t)index + 1);
                    ToolCall& slot = result.toolCalls[(size_t)index];
                    if (call.contains("id") && call["id"].is_string()) {
                        slot.id = call["id"].get<std::string>();
                    }
                    if (call.contains("function") && call["function"].is_object()) {
                        const auto& fn = call["function"];
                        if (fn.contains("name") && fn["name"].is_string()) {
                            slot.name = fn["name"].get<std::string>();
                        }
                        if (fn.contains("arguments") && fn["arguments"].is_string()) {
                            slot.arguments += fn["arguments"].get<std::string>();
                        }
                    }
                }
            }
        }
        if (chunk.contains("title") && chunk["title"].is_string() && result.title.empty()) {
            result.title = chunk["title"].get<std::string>();
        }
        if (chunk.contains("usage") && chunk["usage"].is_object()) {
            const auto& usage = chunk["usage"];
            result.promptTokens = usage.value("prompt_tokens", result.promptTokens);
            result.completionTokens = usage.value("completion_tokens", result.completionTokens);
        }
    };

    auto consume = [&](const char* data, size_t length) {
        raw.append(data, length);
        buffer.append(data, length);
        size_t pos = 0;
        while (true) {
            const size_t lineEnd = buffer.find('\n', pos);
            if (lineEnd == std::string::npos) break;
            std::string line = buffer.substr(pos, lineEnd - pos);
            pos = lineEnd + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("data:", 0) != 0) continue;
            std::string payload = line.substr(5);
            while (!payload.empty() && payload.front() == ' ') payload.erase(payload.begin());
            handleEvent(payload);
        }
        buffer.erase(0, pos);
        return cancel == nullptr || !cancel->load(std::memory_order_relaxed);
    };

    ParsedUrl parsed;
    if (!ParseUrl(url, &parsed)) {
        result.error = "接口地址无法解析: " + url;
        return result;
    }

    const std::string body = BuildRequestJson(model_, messages, thinking_, reasoningEffort_, toolsJson);
    const std::wstring wHost = parsed.host;
    const std::wstring wPath = parsed.path;
    const std::wstring wHeaders = L"Authorization: Bearer " + Widen(apiKey_) +
                                  L"\r\nContent-Type: application/json\r\n"
                                  L"Accept: text/event-stream\r\n";

    WinHttpSession http;
    http.session = WinHttpOpen(L"dsagent/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!http.session) {
        result.error = "WinHTTP 初始化失败: " + WinHttpErrorText(GetLastError());
        return result;
    }
    const int waitMs = timeoutSeconds_ > 0 ? timeoutSeconds_ * 1000 : 600000;
    WinHttpSetTimeouts(http.session, 15000, 15000, waitMs, waitMs);

    http.connect = WinHttpConnect(http.session, wHost.c_str(), parsed.port, 0);
    if (!http.connect) {
        result.error = "连接失败: " + WinHttpErrorText(GetLastError());
        return result;
    }
    http.request = WinHttpOpenRequest(http.connect, L"POST", wPath.c_str(), nullptr,
                                      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                      parsed.https ? WINHTTP_FLAG_SECURE : 0);
    if (!http.request) {
        result.error = "创建请求失败: " + WinHttpErrorText(GetLastError());
        return result;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(http.request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    if (!WinHttpSendRequest(http.request, wHeaders.c_str(), (DWORD)-1L, (LPVOID)body.data(),
                            (DWORD)body.size(), (DWORD)body.size(), 0)) {
        result.error = "发送失败: " + WinHttpErrorText(GetLastError());
        return result;
    }
    if (!WinHttpReceiveResponse(http.request, nullptr)) {
        result.error = "接收失败: " + WinHttpErrorText(GetLastError());
        return result;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(http.request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
    status = (int)statusCode;

    if (!WinHttpStreamBody(http.request, consume)) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            return result;
        }
        result.error = "读取响应失败: " + WinHttpErrorText(GetLastError());
        return result;
    }

    if (status != 200) {
        std::string detail = raw;
        if (detail.size() > 400) detail = detail.substr(0, 400) + "...";
        result.error = "HTTP " + std::to_string(status) + "\n" + detail;
        return result;
    }
    if (streamError) {
        result.error = streamErrorText;
        return result;
    }
    result.ok = true;
    return result;
}

}  // namespace dsagent

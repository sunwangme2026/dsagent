#include "doctest.h"

#include "agent/llm_client.h"
#include "agent/session_store.h"

#include "nlohmann/json.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

namespace fs = std::filesystem;

class TempDir {
public:
    TempDir() {
        static int counter = 0;
        root_ = fs::temp_directory_path() / ("dsagent_store_" + std::to_string(++counter));
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    const fs::path& root() const { return root_; }

private:
    fs::path root_;
};

}  // namespace

// ---------------------------------------------------------------- 会话存储
TEST_CASE("session: 新建会话产生文件，空会话标题为占位") {
    TempDir dir;
    dsagent::SessionStore store(dir.root());
    const std::string id = store.Create();
    CHECK(!id.empty());
    CHECK(fs::exists(dir.root() / (id + ".jsonl")));
    CHECK(store.TitleOf(id) == "(空会话)");
}

TEST_CASE("session: Append/Load 往返，reasoning 也存") {
    TempDir dir;
    dsagent::SessionStore store(dir.root());
    const std::string id = store.Create();

    dsagent::ChatMessage user;
    user.role = "user";
    user.content = "你好";
    REQUIRE(store.Append(id, user));

    dsagent::ChatMessage assistant;
    assistant.role = "assistant";
    assistant.content = "回答";
    assistant.reasoning = "先想一想";
    REQUIRE(store.Append(id, assistant));

    const auto loaded = store.Load(id);
    REQUIRE(loaded.size() == 2);
    CHECK(loaded[0].role == "user");
    CHECK(loaded[0].content == "你好");
    CHECK(loaded[0].reasoning.empty());
    CHECK(loaded[1].role == "assistant");
    CHECK(loaded[1].content == "回答");
    CHECK(loaded[1].reasoning == "先想一想");
}

TEST_CASE("session: 标题取首条用户消息并截断") {
    TempDir dir;
    dsagent::SessionStore store(dir.root());
    const std::string id = store.Create();

    dsagent::ChatMessage assistant;
    assistant.role = "assistant";
    assistant.content = "先说的不是我";
    store.Append(id, assistant);

    dsagent::ChatMessage user;
    user.role = "user";
    user.content = "这是一条很长的用户消息用来检查标题截断行为是否正确不应该无限长下去吧";
    store.Append(id, user);

    const std::string title = store.TitleOf(id);
    CHECK(!title.empty());
    CHECK(title != "(空会话)");
    CHECK(title != "先说的不是我");
    CHECK(title.size() <= 44 * 2);  // 40 字符 + "…" 的宽松上界
}

TEST_CASE("session: List 按更新时间倒序") {
    TempDir dir;
    dsagent::SessionStore store(dir.root());
    const std::string first = store.Create();
    dsagent::ChatMessage m;
    m.role = "user";
    m.content = "旧";
    store.Append(first, m);

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const std::string second = store.Create();
    m.content = "新";
    store.Append(second, m);

    const auto list = store.List();
    REQUIRE(list.size() == 2);
    CHECK(list[0].id == second);
    CHECK(list[1].id == first);
    CHECK(list[0].messageCount == 1);
}

TEST_CASE("session: Remove 之后不再出现在列表里") {
    TempDir dir;
    dsagent::SessionStore store(dir.root());
    const std::string id = store.Create();
    REQUIRE(store.Remove(id));
    CHECK(!fs::exists(dir.root() / (id + ".jsonl")));
    CHECK(store.List().empty());
}

TEST_CASE("session: 坏行被跳过，不影响其它消息") {
    TempDir dir;
    dsagent::SessionStore store(dir.root());
    const std::string id = store.Create();

    {
        std::ofstream out(dir.root() / (id + ".jsonl"), std::ios::app);
        out << "not json at all\n";
        out << R"({"role":"user","content":"正常"})" << "\n";
        out << R"({"nonsense":true})" << "\n";
    }
    const auto loaded = store.Load(id);
    REQUIRE(loaded.size() == 1);
    CHECK(loaded[0].content == "正常");
}

// ---------------------------------------------------------------- 请求体
TEST_CASE("llm: 请求体包含模型/流式/thinking/标题") {
    const auto json = nlohmann::json::parse(dsagent::BuildRequestJson(
        "deepseek-flash", {{"user", "hi"}}, true, "high", ""));
    CHECK(json["model"] == "deepseek-flash");
    CHECK(json["stream"] == true);
    CHECK(json["thinking"]["type"] == "enabled");
    CHECK(json["reasoning_effort"] == "high");
    CHECK(json["title"]["enabled"] == true);
    REQUIRE(json["messages"].size() == 1);
    CHECK(json["messages"][0]["role"] == "user");
    CHECK(json["messages"][0]["content"] == "hi");
    CHECK(json.contains("tools") == false);
}

TEST_CASE("llm: thinking 关闭时不带 reasoning_effort") {
    const auto json = nlohmann::json::parse(
        dsagent::BuildRequestJson("m", {{"user", "hi"}}, false, "high", ""));
    CHECK(json["thinking"]["type"] == "disabled");
    CHECK(json.contains("reasoning_effort") == false);
}

TEST_CASE("llm: 带 tools 时回传 reasoning_content 和 tool_calls") {
    dsagent::ChatMessage assistant;
    assistant.role = "assistant";
    assistant.content = "";
    assistant.reasoning = "思考";
    assistant.toolCalls.push_back({"call_1", "read", R"({"path":"a.txt"})"});

    dsagent::ChatMessage tool;
    tool.role = "tool";
    tool.toolCallId = "call_1";
    tool.content = "文件内容";

    const std::string toolsJson = R"([{"type":"function","function":{"name":"read"}}])";
    const auto json = nlohmann::json::parse(
        dsagent::BuildRequestJson("m", {assistant, tool}, true, "high", toolsJson));

    REQUIRE(json["messages"].size() == 2);
    CHECK(json["messages"][0]["reasoning_content"] == "思考");
    REQUIRE(json["messages"][0]["tool_calls"].size() == 1);
    CHECK(json["messages"][0]["tool_calls"][0]["id"] == "call_1");
    CHECK(json["messages"][0]["tool_calls"][0]["function"]["name"] == "read");
    CHECK(json["messages"][1]["role"] == "tool");
    CHECK(json["messages"][1]["tool_call_id"] == "call_1");
    REQUIRE(json["tools"].size() == 1);
}

TEST_CASE("llm: 不带 tools 时不回传 reasoning_content（省 token）") {
    dsagent::ChatMessage assistant;
    assistant.role = "assistant";
    assistant.content = "答";
    assistant.reasoning = "思考";
    const auto json =
        nlohmann::json::parse(dsagent::BuildRequestJson("m", {assistant}, true, "high", ""));
    CHECK(json["messages"][0].contains("reasoning_content") == false);
}

TEST_CASE("llm: 空 role 的消息被丢掉") {
    dsagent::ChatMessage empty;
    empty.content = "x";
    const auto json =
        nlohmann::json::parse(dsagent::BuildRequestJson("m", {empty, {"user", "ok"}}, true, "high", ""));
    REQUIRE(json["messages"].size() == 1);
    CHECK(json["messages"][0]["role"] == "user");
}

// ---------------------------------------------------------------- 流式累积
TEST_CASE("sse: 正文与思维链分别累积") {
    dsagent::SseAccumulator acc;
    acc.Feed(R"({"choices":[{"delta":{"reasoning_content":"想"}}]})");
    acc.Feed(R"({"choices":[{"delta":{"reasoning_content":"一想"}}]})");
    acc.Feed(R"({"choices":[{"delta":{"content":"你"}}]})");
    acc.Feed(R"({"choices":[{"delta":{"content":"好"}}]})");
    CHECK(acc.thought == "想一想");
    CHECK(acc.content == "你好");
}

TEST_CASE("sse: [DONE] 返回 false，坏 JSON 被忽略") {
    dsagent::SseAccumulator acc;
    CHECK(acc.Feed("") == true);
    CHECK(acc.Feed("not json") == true);
    CHECK(acc.Feed("[DONE]") == false);
    CHECK(acc.content.empty());
}

TEST_CASE("sse: tool_calls 按 index 拼装参数") {
    dsagent::SseAccumulator acc;
    acc.Feed(
        R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_a","function":{"name":"read","arguments":"{\"pa"}}]}}]})");
    acc.Feed(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"th\":\"a.txt\"}"}}]}}]})");
    REQUIRE(acc.toolCalls.size() == 1);
    CHECK(acc.toolCalls[0].id == "call_a");
    CHECK(acc.toolCalls[0].name == "read");
    CHECK(acc.toolCalls[0].arguments == R"({"path":"a.txt"})");
}

TEST_CASE("sse: 多个 tool_calls 各自独立") {
    dsagent::SseAccumulator acc;
    acc.Feed(
        R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c0","function":{"name":"read","arguments":"{}"}},{"index":1,"id":"c1","function":{"name":"ls","arguments":"{}"}}]}}]})");
    REQUIRE(acc.toolCalls.size() == 2);
    CHECK(acc.toolCalls[0].name == "read");
    CHECK(acc.toolCalls[1].name == "ls");
}

TEST_CASE("sse: finish_reason / usage / title / error") {
    dsagent::SseAccumulator acc;
    acc.Feed(R"({"choices":[{"delta":{},"finish_reason":"tool_calls"}]})");
    acc.Feed(R"({"choices":[],"usage":{"prompt_tokens":12,"completion_tokens":34}})");
    acc.Feed(R"({"title":"会话标题"})");
    CHECK(acc.finishReason == "tool_calls");
    CHECK(acc.hasUsage == true);
    CHECK(acc.promptTokens == 12);
    CHECK(acc.completionTokens == 34);
    CHECK(acc.title == "会话标题");

    dsagent::SseAccumulator bad;
    bad.Feed(R"({"error":{"message":"余额不足"}})");
    CHECK(bad.error == "余额不足");
}

TEST_CASE("sse: 空 content 分片不影响累积") {
    dsagent::SseAccumulator acc;
    acc.Feed(R"({"choices":[{"delta":{"content":""}}]})");
    acc.Feed(R"({"choices":[{"delta":{}}]})");
    CHECK(acc.content.empty());
}

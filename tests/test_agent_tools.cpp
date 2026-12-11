#include "doctest.h"

#include "agent/tools.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;

// 每个用例一个独立沙箱目录，WorkspaceRoot 指过去
class Sandbox {
public:
    Sandbox() {
        static int counter = 0;
        root_ = fs::temp_directory_path() / ("dsagent_tools_" + std::to_string(++counter));
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_, ec);
        cfg_.workspaceRoot = root_.string();
        cfg_.allowWrite = true;
        cfg_.allowExec = true;
        cfg_.maxReadLines = 400;
        cfg_.maxOutputBytes = 65536;
        cfg_.shellTimeoutMs = 20000;
    }
    ~Sandbox() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    const dsagent::AgentConfig& cfg() const { return cfg_; }
    std::string path(const std::string& rel) const { return (root_ / rel).string(); }

    void writeFile(const std::string& rel, const std::string& content) const {
        std::ofstream out(root_ / rel, std::ios::binary | std::ios::trunc);
        out << content;
    }

    std::string readFile(const std::string& rel) const {
        std::ifstream in(root_ / rel, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

private:
    fs::path root_;
    dsagent::AgentConfig cfg_;
};

std::string Json(const std::string& raw) { return raw; }

}  // namespace

// ---------------------------------------------------------------- 定义
TEST_CASE("tools: 恰好是 Pi 的七个工具") {
    const auto defs = dsagent::ToolDefinitionsJson();
    REQUIRE(defs.is_array());
    CHECK(defs.size() == 7);

    std::vector<std::string> names;
    for (const auto& item : defs) {
        REQUIRE(item.contains("function"));
        names.push_back(item["function"]["name"].get<std::string>());
        CHECK(item["function"].contains("parameters"));
    }
    for (const char* expected : {"read", "write", "edit", "bash", "grep", "find", "ls"}) {
        CHECK(std::find(names.begin(), names.end(), expected) != names.end());
    }
}

TEST_CASE("tools: 没有工具需要确认（Pi 语义）") {
    for (const char* name : {"read", "write", "edit", "bash", "grep", "find", "ls"}) {
        CHECK(dsagent::ToolNeedsConfirm(name) == false);
    }
}

TEST_CASE("tools: 未知工具名报错") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(box.cfg(), "nosuch", "{}");
    CHECK(r.ok == false);
    CHECK(r.content.find("未知工具") != std::string::npos);
}

TEST_CASE("tools: 参数不是 JSON 对象时报错") {
    Sandbox box;
    CHECK(dsagent::ExecuteTool(box.cfg(), "ls", "[1,2]").ok == false);
    CHECK(dsagent::ExecuteTool(box.cfg(), "ls", "not json").ok == false);
}

// ---------------------------------------------------------------- 沙箱
TEST_CASE("tools: 路径逃逸被拒绝") {
    Sandbox box;
    CHECK(dsagent::ExecuteTool(box.cfg(), "read", R"({"path":"../../windows/win.ini"})").ok == false);
    CHECK(dsagent::ExecuteTool(box.cfg(), "ls", R"({"path":".."})").ok == false);
    CHECK(dsagent::ExecuteTool(box.cfg(), "write", R"({"path":"../escape.txt","content":"x"})").ok == false);
    CHECK(dsagent::ExecuteTool(box.cfg(), "find", R"({"pattern":"*","path":"/etc"})").ok == false);
}

// ---------------------------------------------------------------- ls
TEST_CASE("tools/ls: 目录在前，文件在后，带大小") {
    Sandbox box;
    fs::create_directories(box.path("sub"));
    box.writeFile("a.txt", "hello");
    box.writeFile("b.txt", "hi");

    const auto r = dsagent::ExecuteTool(box.cfg(), "ls", R"({"path":"."})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["total"].get<int>() == 3);
    REQUIRE(j["items"].size() == 3);
    CHECK(j["items"][0]["type"].get<std::string>() == "dir");
    CHECK(j["items"][0]["name"].get<std::string>() == "sub");
    CHECK(j["items"][1]["type"].get<std::string>() == "file");
    CHECK(j["items"][1]["size"].get<int>() == 5);
}

TEST_CASE("tools/ls: 不是目录时报错") {
    Sandbox box;
    box.writeFile("f.txt", "x");
    const auto r = dsagent::ExecuteTool(box.cfg(), "ls", R"({"path":"f.txt"})");
    CHECK(r.ok == false);
    CHECK(r.content.find("不是目录") != std::string::npos);
}

// ---------------------------------------------------------------- read
TEST_CASE("tools/read: offset/limit 与行号") {
    Sandbox box;
    box.writeFile("n.txt", "l1\nl2\nl3\nl4\nl5\n");

    const auto r = dsagent::ExecuteTool(box.cfg(), "read", R"({"path":"n.txt","offset":2,"limit":2})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["total_lines"].get<int>() == 5);
    CHECK(j["lines_returned"].get<int>() == 2);
    CHECK(j["text"].get<std::string>().find("    2  l2") != std::string::npos);
    CHECK(j["text"].get<std::string>().find("    3  l3") != std::string::npos);
    CHECK(j["text"].get<std::string>().find("l4") == std::string::npos);
}

TEST_CASE("tools/read: 超出末尾返回 0 行而不报错") {
    Sandbox box;
    box.writeFile("n.txt", "a\nb\n");
    const auto r = dsagent::ExecuteTool(box.cfg(), "read", R"({"path":"n.txt","offset":1000})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["lines_returned"].get<int>() == 0);
    CHECK(j["total_lines"].get<int>() == 2);
}

TEST_CASE("tools/read: 截断时给出 next_offset 和提示") {
    Sandbox box;
    std::string big;
    for (int i = 0; i < 50; ++i) big += "line" + std::to_string(i) + "\n";
    box.writeFile("big.txt", big);

    const auto r = dsagent::ExecuteTool(box.cfg(), "read", R"({"path":"big.txt","limit":5})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["truncated"].get<bool>() == true);
    CHECK(j["next_offset"].get<int>() == 6);
    CHECK(j.contains("hint"));
}

TEST_CASE("tools/read: 读不存在的文件报错") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(box.cfg(), "read", R"({"path":"nope.txt"})");
    CHECK(r.ok == false);
}

// ---------------------------------------------------------------- write
TEST_CASE("tools/write: 覆盖写并自动建父目录") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "write", R"({"path":"a/b/c.txt","content":"hello\n"})");
    REQUIRE(r.ok);
    CHECK(box.readFile("a/b/c.txt") == "hello\n");

    const auto again =
        dsagent::ExecuteTool(box.cfg(), "write", R"({"path":"a/b/c.txt","content":"x"})");
    REQUIRE(again.ok);
    CHECK(box.readFile("a/b/c.txt") == "x");
}

TEST_CASE("tools/write: allowWrite=false 时拒绝") {
    Sandbox box;
    auto cfg = box.cfg();
    cfg.allowWrite = false;
    const auto r = dsagent::ExecuteTool(cfg, "write", R"({"path":"x.txt","content":"x"})");
    CHECK(r.ok == false);
    CHECK(r.content.find("AllowWrite") != std::string::npos);
}

// ---------------------------------------------------------------- edit
TEST_CASE("tools/edit: 唯一匹配替换成功") {
    Sandbox box;
    box.writeFile("e.txt", "alpha\nbeta\ngamma\n");
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "edit", R"({"path":"e.txt","old_string":"beta","new_string":"BETA"})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["replaced"].get<int>() == 1);
    CHECK(box.readFile("e.txt") == "alpha\nBETA\ngamma\n");
}

TEST_CASE("tools/edit: 找不到原文时报错且不改文件") {
    Sandbox box;
    box.writeFile("e.txt", "abc\n");
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "edit", R"({"path":"e.txt","old_string":"zzz","new_string":"y"})");
    CHECK(r.ok == false);
    CHECK(r.content.find("没有找到") != std::string::npos);
    CHECK(box.readFile("e.txt") == "abc\n");
}

TEST_CASE("tools/edit: 多处匹配默认拒绝并给上下文") {
    Sandbox box;
    box.writeFile("e.txt", "dup\nx\ndup\n");
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "edit", R"({"path":"e.txt","old_string":"dup","new_string":"one"})");
    CHECK(r.ok == false);
    CHECK(r.content.find("不唯一") != std::string::npos);
    CHECK(r.content.find("contexts") != std::string::npos);
    CHECK(box.readFile("e.txt") == "dup\nx\ndup\n");
}

TEST_CASE("tools/edit: replace_all 全部替换") {
    Sandbox box;
    box.writeFile("e.txt", "dup\nx\ndup\n");
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "edit",
        R"({"path":"e.txt","old_string":"dup","new_string":"one","replace_all":true})");
    REQUIRE(r.ok);
    CHECK(nlohmann::json::parse(r.content)["replaced"].get<int>() == 2);
    CHECK(box.readFile("e.txt") == "one\nx\none\n");
}

TEST_CASE("tools/edit: 空 old_string 被拒绝") {
    Sandbox box;
    box.writeFile("e.txt", "abc");
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "edit", R"({"path":"e.txt","old_string":"","new_string":"x"})");
    CHECK(r.ok == false);
}

TEST_CASE("tools/edit: 保留 CRLF 与缩进") {
    Sandbox box;
    box.writeFile("e.txt", "int main() {\r\n    return 0;\r\n}\r\n");
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "edit",
        R"({"path":"e.txt","old_string":"    return 0;","new_string":"    return 42;"})");
    REQUIRE(r.ok);
    CHECK(box.readFile("e.txt") == "int main() {\r\n    return 42;\r\n}\r\n");
}

// ---------------------------------------------------------------- grep
TEST_CASE("tools/grep: 命中并带行号，include 生效") {
    Sandbox box;
    fs::create_directories(box.path("src"));
    box.writeFile("src/a.cpp", "int foo;\nTextarea t;\n");
    box.writeFile("src/b.h", "Textarea u;\n");
    box.writeFile("src/c.txt", "Textarea v;\n");

    const auto r = dsagent::ExecuteTool(
        box.cfg(), "grep", R"({"pattern":"Textarea","include":"*.cpp"})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    REQUIRE(j["hits"].size() == 1);
    CHECK(j["hits"][0]["path"].get<std::string>().find("a.cpp") != std::string::npos);
    CHECK(j["hits"][0]["line"].get<int>() == 2);
}

TEST_CASE("tools/grep: 没有命中返回空数组") {
    Sandbox box;
    box.writeFile("a.txt", "nothing here\n");
    const auto r = dsagent::ExecuteTool(box.cfg(), "grep", R"({"pattern":"zzz"})");
    REQUIRE(r.ok);
    CHECK(nlohmann::json::parse(r.content)["hits"].size() == 0);
}

TEST_CASE("tools/grep: 非法正则报错而不是崩溃") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(box.cfg(), "grep", R"({"pattern":"[unclosed"})");
    CHECK(r.ok == false);
    CHECK(r.content.find("正则不合法") != std::string::npos);
}

TEST_CASE("tools/grep: max_results 截断") {
    Sandbox box;
    std::string many;
    for (int i = 0; i < 20; ++i) many += "hit\n";
    box.writeFile("m.txt", many);
    const auto r = dsagent::ExecuteTool(box.cfg(), "grep", R"({"pattern":"hit","max_results":5})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["hits"].size() == 5);
    CHECK(j["truncated"].get<bool>() == true);
}

TEST_CASE("tools/grep: 跳过 .git 与 build 目录") {
    Sandbox box;
    fs::create_directories(box.path(".git"));
    fs::create_directories(box.path("build"));
    box.writeFile(".git/x.txt", "needle\n");
    box.writeFile("build/y.txt", "needle\n");
    box.writeFile("z.txt", "needle\n");
    const auto r = dsagent::ExecuteTool(box.cfg(), "grep", R"({"pattern":"needle"})");
    REQUIRE(r.ok);
    CHECK(nlohmann::json::parse(r.content)["hits"].size() == 1);
}

// ---------------------------------------------------------------- find
TEST_CASE("tools/find: 通配符与 **") {
    Sandbox box;
    fs::create_directories(box.path("src/agent"));
    fs::create_directories(box.path("src/gui"));
    box.writeFile("src/agent/a.cpp", "x");
    box.writeFile("src/gui/b.cpp", "x");
    box.writeFile("src/gui/c.h", "x");

    const auto nested = dsagent::ExecuteTool(box.cfg(), "find", R"({"pattern":"src/**/*.cpp"})");
    REQUIRE(nested.ok);
    CHECK(nlohmann::json::parse(nested.content)["paths"].size() == 2);

    const auto flat = dsagent::ExecuteTool(box.cfg(), "find", R"({"pattern":"src/*/*.h"})");
    REQUIRE(flat.ok);
    CHECK(nlohmann::json::parse(flat.content)["paths"].size() == 1);

    const auto none = dsagent::ExecuteTool(box.cfg(), "find", R"({"pattern":"*.rs"})");
    REQUIRE(none.ok);
    CHECK(nlohmann::json::parse(none.content)["paths"].size() == 0);
}

// ---------------------------------------------------------------- bash
TEST_CASE("tools/bash: 多命令输出都保留") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(box.cfg(), "bash", R"({"command":"echo a && echo b"})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["exit_code"].get<int>() == 0);
    const std::string out = j["output"].get<std::string>();
    CHECK(out.find('a') != std::string::npos);
    CHECK(out.find('b') != std::string::npos);
}

TEST_CASE("tools/bash: 失败命令的非零退出码被传回") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "bash", R"({"command":"dir z:\\definitely_not_here_12345"})");
    REQUIRE(r.ok);
    CHECK(nlohmann::json::parse(r.content)["exit_code"].get<int>() != 0);
}

TEST_CASE("tools/bash: cwd 生效") {
    Sandbox box;
    fs::create_directories(box.path("sub"));
    box.writeFile("sub/marker.txt", "x");
    const auto r = dsagent::ExecuteTool(box.cfg(), "bash",
                                        R"({"command":"ls","cwd":"sub"})");
    REQUIRE(r.ok);
    CHECK(nlohmann::json::parse(r.content)["output"].get<std::string>().find("marker.txt") !=
          std::string::npos);
}

TEST_CASE("tools/bash: cwd 逃逸被拒绝") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(box.cfg(), "bash",
                                        R"({"command":"ls","cwd":"../.."})");
    CHECK(r.ok == false);
}

TEST_CASE("tools/bash: allowExec=false 时拒绝") {
    Sandbox box;
    auto cfg = box.cfg();
    cfg.allowExec = false;
    const auto r = dsagent::ExecuteTool(cfg, "bash", R"({"command":"echo hi"})");
    CHECK(r.ok == false);
    CHECK(r.content.find("AllowExec") != std::string::npos);
}

TEST_CASE("tools/bash: 超时被杀掉并标记 timed_out") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "bash", R"({"command":"sleep 5","timeout":1})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["timed_out"].get<bool>() == true);
}

TEST_CASE("tools/bash: 中文输出不乱码（能找到中文错误串）") {
    Sandbox box;
    const auto r = dsagent::ExecuteTool(
        box.cfg(), "bash", R"({"command":"dir z:\\definitely_not_here_12345"})");
    REQUIRE(r.ok);
    const std::string out = nlohmann::json::parse(r.content)["output"].get<std::string>();
    // cmd 下是 "系统找不到指定的路径。"，bash 下是英文；两者都不允许出现替换字符
    CHECK(out.find("\xEF\xBF\xBD") == std::string::npos);
    CHECK(!out.empty());
}

// ---------------------------------------------------------------- shell 探测
TEST_CASE("tools/shell: Shell=cmd 时强制用 cmd，且 bash 工具带提示") {
    Sandbox box;
    auto cfg = box.cfg();
    cfg.shell = "cmd";
    const auto info = dsagent::DetectedShell(cfg);
    CHECK(info.kind == "cmd");
    CHECK(info.path.empty());

    const auto r = dsagent::ExecuteTool(cfg, "bash", R"({"command":"echo hi"})");
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["shell"].get<std::string>() == "cmd");
    CHECK(j.contains("shell_hint"));
}

TEST_CASE("tools/shell: Shell=bash 但找不到 bash.exe 时明确报错") {
    Sandbox box;
    auto cfg = box.cfg();
    cfg.shell = "bash";
    cfg.shellPath = "C:\\definitely\\no\\such\\bash.exe";
    // 环境里可能真的装了 bash，只有探测不到时才应报错
    const auto info = dsagent::DetectedShell(cfg);
    const auto r = dsagent::ExecuteTool(cfg, "bash", R"({"command":"echo hi"})");
    if (info.kind == "bash") {
        CHECK(r.ok);  // 机器上有 bash：允许成功
    } else {
        CHECK(r.ok == false);
        CHECK(r.content.find("Shell = bash") != std::string::npos);
    }
}

TEST_CASE("tools/shell: 探测结果非空且 kind 只有 bash/cmd") {
    Sandbox box;
    const auto info = dsagent::DetectedShell(box.cfg());
    CHECK(!info.kind.empty());
    CHECK((info.kind == "bash" || info.kind == "cmd"));
    if (info.kind == "bash") CHECK(!info.path.empty());
}

// ---------------------------------------------------------------- 取消
TEST_CASE("tools/cancel: bash 会因为 cancel 立刻结束") {
    Sandbox box;
    std::atomic<bool> cancel{true};  // 一开始就要求取消
    const auto begin = std::chrono::steady_clock::now();
    const auto r = dsagent::ExecuteTool(box.cfg(), "bash", R"({"command":"sleep 30"})", &cancel);
    const auto ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - begin)
                        .count();
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["cancelled"].get<bool>() == true);
    CHECK(ms < 5000);  // 不能真的等 30 秒
}

TEST_CASE("tools/cancel: grep 会因为 cancel 提前退出并标记 cancelled") {
    Sandbox box;
    std::string many;
    for (int i = 0; i < 500; ++i) many += "line with needle\n";
    for (int i = 0; i < 20; ++i) {
        box.writeFile("f" + std::to_string(i) + ".txt", many);
    }
    std::atomic<bool> cancel{true};
    const auto begin = std::chrono::steady_clock::now();
    const auto r = dsagent::ExecuteTool(box.cfg(), "grep", R"({"pattern":"needle"})", &cancel);
    const auto ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - begin)
                        .count();
    REQUIRE(r.ok);
    const auto j = nlohmann::json::parse(r.content);
    CHECK(j["cancelled"].get<bool>() == true);
    CHECK(ms < 3000);
}

TEST_CASE("tools/cancel: find 会因为 cancel 提前退出") {
    Sandbox box;
    for (int i = 0; i < 50; ++i) box.writeFile("x" + std::to_string(i) + ".txt", "x");
    std::atomic<bool> cancel{true};
    const auto r = dsagent::ExecuteTool(box.cfg(), "find", R"({"pattern":"*.txt"})", &cancel);
    REQUIRE(r.ok);
    CHECK(nlohmann::json::parse(r.content)["cancelled"].get<bool>() == true);
}

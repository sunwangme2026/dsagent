#include "doctest.h"

#include "agent/config.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;

// 在临时目录里造一个 dsagent.ini，测完删掉
class TempIni {
public:
    TempIni(const std::string& content) {
        static int counter = 0;
        dir_ = fs::temp_directory_path() / ("dsagent_cfg_" + std::to_string(++counter));
        std::error_code ec;
        fs::create_directories(dir_, ec);
        path_ = dir_ / "dsagent.ini";
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out << content;
    }
    ~TempIni() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    std::string dir() const { return dir_.string(); }
    std::string path() const { return path_.string(); }

private:
    fs::path dir_;
    fs::path path_;
};

}  // namespace

TEST_CASE("agent config: 缺省值") {
    TempIni ini("");
    const dsagent::AgentConfig cfg = dsagent::LoadConfig(ini.dir());
    CHECK(cfg.baseUrl == "https://api.deepseek.com");
    CHECK(cfg.model == "deepseek-flash");
    CHECK(cfg.timeoutSeconds == 120);
    CHECK(cfg.thinking == true);
    CHECK(cfg.reasoningEffort == "high");
    CHECK(cfg.maxSteps == 8);
    CHECK(cfg.maxReadLines > 0);
    CHECK(cfg.maxOutputBytes > 0);
    CHECK(cfg.shellTimeoutMs > 0);
    // 写文件和执行命令默认开放（Pi 的语义：不弹确认）
    CHECK(cfg.allowWrite == true);
    CHECK(cfg.allowExec == true);
}

TEST_CASE("agent config: 正常值被读入") {
    TempIni ini(
        "[Api]\n"
        "BaseUrl = https://example.com/v1\n"
        "Model = some-model\n"
        "TimeoutSeconds = 7\n"
        "Thinking = 0\n"
        "ReasoningEffort = low\n"
        "[Agent]\n"
        "MaxSteps = 3\n"
        "MaxContextChars = 1000\n"
        "SystemPrompt = 你是助手\n"
        "[Tools]\n"
        "WorkspaceRoot = D:/work\n"
        "AllowWrite = 0\n"
        "AllowExec = 0\n"
        "MaxReadLines = 11\n"
        "MaxOutputBytes = 2222\n"
        "ShellTimeoutMs = 3333\n");

    const dsagent::AgentConfig cfg = dsagent::LoadConfig(ini.dir());
    CHECK(cfg.baseUrl == "https://example.com/v1");
    CHECK(cfg.model == "some-model");
    CHECK(cfg.timeoutSeconds == 7);
    CHECK(cfg.thinking == false);
    CHECK(cfg.reasoningEffort == "low");
    CHECK(cfg.maxSteps == 3);
    CHECK(cfg.maxContextChars == 1000);
    CHECK(cfg.systemPrompt == "你是助手");
    CHECK(cfg.workspaceRoot == "D:/work");
    CHECK(cfg.allowWrite == false);
    CHECK(cfg.allowExec == false);
    CHECK(cfg.maxReadLines == 11);
    CHECK(cfg.maxOutputBytes == 2222);
    CHECK(cfg.shellTimeoutMs == 3333);
}

TEST_CASE("agent config: 行尾注释不会混进值里") {
    TempIni ini(
        "[Api]\n"
        "ReasoningEffort = high    ; low / high / max\n"
        "Model = deepseek-flash ; 默认模型\n"
        "[Tools]\n"
        "MaxReadLines = 20  # 行数\n");

    const dsagent::AgentConfig cfg = dsagent::LoadConfig(ini.dir());
    CHECK(cfg.reasoningEffort == "high");
    CHECK(cfg.model == "deepseek-flash");
    CHECK(cfg.maxReadLines == 20);
}

TEST_CASE("agent config: 未知段/未知键被忽略，注释和空行也跳过") {
    TempIni ini(
        "; 顶部注释\n"
        "\n"
        "[Nope]\n"
        "Whatever = 1\n"
        "[Api]\n"
        "NoSuchKey = x\n"
        "Model = m2\n");

    const dsagent::AgentConfig cfg = dsagent::LoadConfig(ini.dir());
    CHECK(cfg.model == "m2");
    CHECK(cfg.baseUrl == "https://api.deepseek.com");  // 未被覆盖
}

TEST_CASE("agent config: 非法数字不崩溃，保留默认值") {
    TempIni ini(
        "[Api]\n"
        "TimeoutSeconds = not-a-number\n"
        "[Tools]\n"
        "MaxReadLines = 12abc\n");

    const dsagent::AgentConfig cfg = dsagent::LoadConfig(ini.dir());
    CHECK(cfg.timeoutSeconds >= 1);
    CHECK(cfg.maxReadLines >= 1);
}

TEST_CASE("agent config: ini 不存在时全部走默认") {
    const std::string missing = (fs::temp_directory_path() / "dsagent_no_such_dir").string();
    const dsagent::AgentConfig cfg = dsagent::LoadConfig(missing);
    CHECK(cfg.model == "deepseek-flash");
    CHECK(cfg.iniPath.find("dsagent.ini") != std::string::npos);
}

TEST_CASE("agent config: apiKeySource 有说明来源") {
    TempIni ini("[Api]\nBaseUrl = https://api.deepseek.com\n");
    const dsagent::AgentConfig cfg = dsagent::LoadConfig(ini.dir());
    // 本机大概率有 DEEPSEEK_API_KEY；没有也要说明是"未配置"而不是空字符串
    CHECK(!cfg.apiKeySource.empty());
}

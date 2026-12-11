#include "agent/config.h"

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

namespace dsagent {
namespace {

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t')) ++start;
    return s.substr(start);
}

// 极简 ini：只认 [section] 和 key = value，够用就好。
std::map<std::string, std::map<std::string, std::string>> ParseIni(const std::string& path) {
    std::map<std::string, std::map<std::string, std::string>> out;
    std::ifstream file(path);
    if (!file) return out;
    std::string section;
    std::string line;
    while (std::getline(file, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string value = Trim(line.substr(eq + 1));
        // 行尾注释：`; 说明` / `# 说明`，前面必须有空白，避免误伤值里的分号
        const size_t comment = value.find_first_of(";#");
        if (comment != std::string::npos &&
            (comment == 0 || value[comment - 1] == ' ' || value[comment - 1] == '\t')) {
            value = Trim(value.substr(0, comment));
        }
        out[section][Trim(line.substr(0, eq))] = value;
    }
    return out;
}

std::string Get(const std::map<std::string, std::map<std::string, std::string>>& ini,
                const std::string& section, const std::string& key, const std::string& fallback) {
    const auto s = ini.find(section);
    if (s == ini.end()) return fallback;
    const auto k = s->second.find(key);
    if (k == s->second.end() || k->second.empty()) return fallback;
    return k->second;
}

int GetInt(const std::map<std::string, std::map<std::string, std::string>>& ini,
           const std::string& section, const std::string& key, int fallback) {
    const std::string text = Get(ini, section, key, std::string());
    if (text.empty()) return fallback;
    try {
        return std::stoi(text);
    } catch (...) {
        return fallback;
    }
}

bool GetBool(const std::map<std::string, std::map<std::string, std::string>>& ini,
             const std::string& section, const std::string& key, bool fallback) {
    const std::string text = Get(ini, section, key, std::string());
    if (text.empty()) return fallback;
    return text == "1" || text == "true" || text == "yes" || text == "on";
}

// 进程环境变量没有时，再去用户级环境变量找一次（双击启动的进程可能没继承到）。
std::string ReadUserEnv(const char* name) {
    HKEY key = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Environment", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return {};
    }
    char buffer[1024] = {};
    DWORD size = sizeof(buffer) - 1;
    DWORD type = 0;
    std::string value;
    if (RegQueryValueExA(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(buffer), &size) ==
            ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        value.assign(buffer, size);
        while (!value.empty() && (value.back() == '\0' || value.back() == '\r' || value.back() == '\n')) {
            value.pop_back();
        }
    }
    RegCloseKey(key);
    return value;
}

}  // namespace

std::string ExecutableDir() {
    char path[MAX_PATH * 4] = {};
    const DWORD len = GetModuleFileNameA(nullptr, path, sizeof(path));
    if (len == 0) return ".";
    std::filesystem::path exe(path);
    return exe.parent_path().string();
}

AgentConfig LoadConfig(const std::string& exeDir) {
    AgentConfig cfg;
    cfg.iniPath = (std::filesystem::path(exeDir) / "dsagent.ini").string();
    const auto ini = ParseIni(cfg.iniPath);

    cfg.baseUrl = Get(ini, "Api", "BaseUrl", cfg.baseUrl);
    cfg.model = Get(ini, "Api", "Model", cfg.model);
    cfg.timeoutSeconds = GetInt(ini, "Api", "TimeoutSeconds", cfg.timeoutSeconds);
    cfg.thinking = GetBool(ini, "Api", "Thinking", cfg.thinking);
    cfg.reasoningEffort = Get(ini, "Api", "ReasoningEffort", cfg.reasoningEffort);

    cfg.maxSteps = GetInt(ini, "Agent", "MaxSteps", cfg.maxSteps);
    cfg.maxContextChars = GetInt(ini, "Agent", "MaxContextChars", cfg.maxContextChars);
    // 没有 ini、或 ini 里没写 SystemPrompt 时用这个默认人格，保证行为一致。
    cfg.systemPrompt = Get(
        ini, "Agent", "SystemPrompt",
        std::string("你是一个基于 DeepSeek 的智能助手，也是这个仓库里的编码助手（coding agent）。"
                    "回答用中文。工作方式：先用 ls/find/grep/read 读代码，再改；"
                    "改动优先用 edit 做精确替换，避免整文件覆盖；"
                    "需要跑构建或测试就用 bash 工具。改完说明改了哪个文件、为什么。"));

    cfg.workspaceRoot = Get(ini, "Tools", "WorkspaceRoot", exeDir);
    cfg.allowWrite = GetBool(ini, "Tools", "AllowWrite", cfg.allowWrite);
    cfg.allowExec = GetBool(ini, "Tools", "AllowExec", cfg.allowExec);
    cfg.maxReadLines = GetInt(ini, "Tools", "MaxReadLines", cfg.maxReadLines);
    cfg.maxOutputBytes = GetInt(ini, "Tools", "MaxOutputBytes", cfg.maxOutputBytes);
    cfg.shellTimeoutMs = GetInt(ini, "Tools", "ShellTimeoutMs", cfg.shellTimeoutMs);
    cfg.shell = Get(ini, "Tools", "Shell", cfg.shell);
    cfg.shellPath = Get(ini, "Tools", "ShellPath", cfg.shellPath);

    // API key：环境变量（名可配） > 用户级环境变量 > ini 明文
    const std::string envName = Get(ini, "Api", "ApiKeyEnv", "DEEPSEEK_API_KEY");
    if (const char* env = std::getenv(envName.c_str()); env && env[0]) {
        cfg.apiKey = env;
        cfg.apiKeySource = "env:" + envName;
    } else if (std::string user = ReadUserEnv(envName.c_str()); !user.empty()) {
        cfg.apiKey = user;
        cfg.apiKeySource = "用户环境变量 " + envName;
    } else if (std::string iniKey = Get(ini, "Api", "ApiKey", std::string()); !iniKey.empty()) {
        cfg.apiKey = iniKey;
        cfg.apiKeySource = "dsagent.ini";
    } else {
        cfg.apiKeySource = "缺失（设置 " + envName + " 或 dsagent.ini [Api] ApiKey）";
    }
    return cfg;
}

}  // namespace dsagent

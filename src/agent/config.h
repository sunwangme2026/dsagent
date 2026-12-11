#pragma once

/* dsagent 的运行时配置：从 <exe 目录>/dsagent.ini 读，API key 优先取环境变量。
 *
 * 刻意不依赖 hft_core：dsagent 是个独立小应用，只有可选的 hft 工具挂钩才需要业务层。 */

#include <string>

namespace dsagent {

struct AgentConfig {
    // [Api]
    std::string baseUrl = "https://api.deepseek.com";
    std::string model = "deepseek-flash";
    std::string apiKey;
    int timeoutSeconds = 120;
    // 思考模式（官方默认开启，effort 默认 high）
    bool thinking = true;
    std::string reasoningEffort = "high";  // low / high / max

    // [Agent]
    int maxSteps = 8;
    int maxContextChars = 60000;
    std::string systemPrompt;

    // [Tools]
    std::string workspaceRoot = ".";
    bool allowWrite = true;
    bool allowExec = true;
    int maxReadLines = 400;
    int maxOutputBytes = 65536;
    int shellTimeoutMs = 30000;
    // 用哪个 shell：auto（默认，自动找 bash，找不到用 cmd）/ bash / cmd
    std::string shell = "auto";
    // 显式指定 bash.exe 路径（优先于自动探测）
    std::string shellPath;

    // 记录配置来源，界面上显示用
    std::string iniPath;
    std::string apiKeySource;  // "env:DEEPSEEK_API_KEY" / "ini" / "用户环境变量" / "缺失"
};

// 读 ini + 环境变量。找不到 ini 时用默认值，不报错。
AgentConfig LoadConfig(const std::string& exeDir);

// exe 所在目录（不依赖 UTF-8 编码的 argv[0]）
std::string ExecutableDir();

}  // namespace dsagent

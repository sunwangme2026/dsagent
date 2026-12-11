#include "agent/tools.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#include <windows.h>
#endif

namespace dsagent {
namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- 基础工具函数
std::string TrimText(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

bool IsValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        size_t extra = 0;
        if (c < 0x80) {
            ++i;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
        } else {
            return false;
        }
        if (i + extra > s.size() - 1) return false;
        for (size_t k = 1; k <= extra; ++k) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        }
        i += extra + 1;
    }
    return true;
}

// 输出统一转 UTF-8：本来就是 UTF-8 就原样返回，否则按系统 ANSI（简体中文是 GBK）转
std::string ToUtf8(const std::string& in) {
#ifdef _WIN32
    if (in.empty() || IsValidUtf8(in)) return in;
    const int wideLen = MultiByteToWideChar(CP_ACP, 0, in.data(), (int)in.size(), nullptr, 0);
    if (wideLen <= 0) return in;
    std::wstring wide((size_t)wideLen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, in.data(), (int)in.size(), wide.data(), wideLen);
    const int utf8Len =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideLen, nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return in;
    std::string out((size_t)utf8Len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideLen, out.data(), utf8Len, nullptr, nullptr);
    return out;
#else
    return in;
#endif
}

// 把模型给的路径解析成绝对路径，并确认它落在 workspace 里
bool ResolveInside(const AgentConfig& cfg, const std::string& raw, fs::path* out) {
    if (out == nullptr) return false;
    std::error_code ec;
    fs::path root = fs::path(cfg.workspaceRoot);
    if (!root.empty()) root = fs::weakly_canonical(root, ec);
    if (ec || root.empty()) root = fs::path(cfg.workspaceRoot);

    fs::path candidate = fs::path(raw);
    if (candidate.is_relative()) candidate = root / candidate;
    candidate = candidate.lexically_normal();

    auto within = [&](const fs::path& p) {
        std::string a = p.generic_string();
        std::string b = root.generic_string();
        if (b.empty()) return true;
        std::transform(a.begin(), a.end(), a.begin(), ::tolower);
        std::transform(b.begin(), b.end(), b.begin(), ::tolower);
        return a.compare(0, b.size(), b) == 0;
    };
    if (!within(candidate)) return false;
    std::error_code ec2;
    const fs::path canon = fs::weakly_canonical(candidate, ec2);
    if (!ec2 && !within(canon)) return false;
    *out = candidate;
    return true;
}

std::string RelativeTo(const AgentConfig& cfg, const fs::path& p) {
    std::error_code ec;
    const fs::path rel = fs::relative(p, fs::path(cfg.workspaceRoot), ec);
    if (ec || rel.empty()) return p.generic_string();
    return rel.generic_string();
}

ToolResult Err(const std::string& message) {
    ToolResult r;
    r.ok = false;
    r.content = message;
    return r;
}

ToolResult Ok(const std::string& message) {
    ToolResult r;
    r.ok = true;
    r.content = message;
    return r;
}

// 工具的墙钟预算：超时就停，保证一定会返回（界面才不会卡在"生成中"）
struct ToolBudget {
    std::chrono::steady_clock::time_point deadline;
    std::atomic<bool>* cancel = nullptr;
    ToolBudget(int seconds, std::atomic<bool>* cancelFlag) : cancel(cancelFlag) {
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    }
    bool cancelled() const {
        return cancel != nullptr && cancel->load(std::memory_order_relaxed);
    }
    bool expired() const {
        return cancelled() || std::chrono::steady_clock::now() >= deadline;
    }
};

int BudgetSeconds(const nlohmann::json& args, int fallback = 10) {
    if (args.contains("max_seconds") && args["max_seconds"].is_number()) {
        return std::max(1, args["max_seconds"].get<int>());
    }
    return fallback;
}

bool ShouldSkipDir(const fs::path& p) {
    const std::string name = p.filename().string();
    return name == ".git" || name == "build" || name == ".vs" || name == "node_modules" ||
           name == ".cache";
}

// 极简 glob → 正则：** 任意层级，* 一段内任意，? 一个字符
std::regex GlobToRegex(const std::string& pattern) {
    std::string re;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '*') {
            if (i + 1 < pattern.size() && pattern[i + 1] == '*') {
                re += ".*";
                ++i;
                if (i + 1 < pattern.size() && (pattern[i + 1] == '/' || pattern[i + 1] == '\\')) ++i;
            } else {
                re += "[^/\\\\]*";
            }
        } else if (c == '?') {
            re += ".";
        } else if (c == '/' || c == '\\') {
            re += "[/\\\\]";
        } else if (std::strchr(".^$+()[]{}|", c) != nullptr) {
            re += '\\';
            re += c;
        } else {
            re += c;
        }
    }
    return std::regex(re, std::regex::ECMAScript | std::regex::icase);
}

std::vector<fs::path> CollectFiles(const fs::path& root, int limit) {
    std::vector<fs::path> files;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end && (int)files.size() < limit) {
        const auto& entry = *it;
        std::error_code ec2;
        if (entry.is_directory(ec2)) {
            if (ShouldSkipDir(entry.path())) it.disable_recursion_pending();
            it.increment(ec);
            continue;
        }
        if (entry.is_regular_file(ec2)) files.push_back(entry.path());
        it.increment(ec);
    }
    return files;
}

// ---------------------------------------------------------------- read
ToolResult ToolRead(const AgentConfig& cfg, const nlohmann::json& args) {
    const std::string raw = args.value("path", "");
    if (raw.empty()) return Err("缺少 path 参数");
    fs::path file;
    if (!ResolveInside(cfg, raw, &file)) return Err("路径不在允许的工作目录内：" + raw);
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return Err("不是普通文件：" + raw);

    std::ifstream in(file, std::ios::binary);
    if (!in) return Err("打不开文件：" + raw);

    const int start = std::max(1, args.value("offset", 1));
    const int limit =
        args.contains("limit") ? std::max(1, args.value("limit", 0))
                               : (cfg.maxReadLines > 0 ? cfg.maxReadLines : 400);
    const size_t maxBytes = cfg.maxOutputBytes > 0 ? (size_t)cfg.maxOutputBytes : 120000;

    std::string line;
    int lineNo = 0;
    int emitted = 0;
    int totalLines = 0;
    std::ostringstream text;
    size_t written = 0;
    bool truncated = false;
    while (std::getline(in, line)) {
        ++lineNo;
        totalLines = lineNo;
        if (lineNo < start) continue;
        if (emitted >= limit) {
            truncated = true;
            continue;
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        char prefix[24];
        std::snprintf(prefix, sizeof prefix, "%5d  ", lineNo);
        const std::string row = std::string(prefix) + line + "\n";
        if (written + row.size() > maxBytes) {
            truncated = true;
            continue;
        }
        text << row;
        written += row.size();
        ++emitted;
    }
    nlohmann::json out;
    out["path"] = RelativeTo(cfg, file);
    out["offset"] = start;
    out["limit"] = limit;
    out["lines_returned"] = emitted;
    out["total_lines"] = totalLines;
    if (truncated) {
        out["truncated"] = true;
        out["next_offset"] = start + emitted;
        out["hint"] = "还有内容没返回，用 offset 继续读；整文件覆盖写回会丢掉未读部分";
    }
    out["text"] = ToUtf8(text.str());
    return Ok(out.dump(2));
}

// ---------------------------------------------------------------- write
ToolResult ToolWrite(const AgentConfig& cfg, const nlohmann::json& args) {
    if (!cfg.allowWrite) return Err("配置里没有允许写文件（Tools/AllowWrite = 0）");
    const std::string raw = args.value("path", "");
    if (raw.empty()) return Err("缺少 path 参数");
    if (!args.contains("content") || !args["content"].is_string()) return Err("缺少 content 参数");
    fs::path file;
    if (!ResolveInside(cfg, raw, &file)) return Err("路径不在允许的工作目录内：" + raw);

    std::error_code ec;
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out) return Err("写不了文件：" + raw);
    const std::string content = args["content"].get<std::string>();
    out.write(content.data(), (std::streamsize)content.size());
    out.close();
    nlohmann::json ok{{"path", RelativeTo(cfg, file)}, {"bytes", (int)content.size()}};
    return Ok(ok.dump(2));
}

// ---------------------------------------------------------------- edit
ToolResult ToolEdit(const AgentConfig& cfg, const nlohmann::json& args) {
    if (!cfg.allowWrite) return Err("配置里没有允许写文件（Tools/AllowWrite = 0）");
    const std::string raw = args.value("path", "");
    if (raw.empty()) return Err("缺少 path 参数");
    if (!args.contains("old_string") || !args["old_string"].is_string()) {
        return Err("缺少 old_string 参数");
    }
    if (!args.contains("new_string") || !args["new_string"].is_string()) {
        return Err("缺少 new_string 参数");
    }
    fs::path file;
    if (!ResolveInside(cfg, raw, &file)) return Err("路径不在允许的工作目录内：" + raw);

    std::ifstream in(file, std::ios::binary);
    if (!in) return Err("打不开文件：" + raw);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();

    const std::string oldString = args["old_string"].get<std::string>();
    const std::string newString = args["new_string"].get<std::string>();
    if (oldString.empty()) return Err("old_string 不能为空");

    const bool replaceAll = args.value("replace_all", false);
    std::vector<size_t> hits;
    for (size_t pos = text.find(oldString); pos != std::string::npos;
         pos = text.find(oldString, pos + oldString.size())) {
        hits.push_back(pos);
        if (hits.size() > 64) break;
    }
    if (hits.empty()) {
        return Err("没有找到 old_string，文件: " + RelativeTo(cfg, file) +
                   "（检查缩进/换行/是否已改过）");
    }
    if (!replaceAll && hits.size() > 1) {
        nlohmann::json out{{"error", "old_string 不唯一，匹配到 " + std::to_string(hits.size()) +
                                         " 处；补充上下文或传 replace_all=true"},
                           {"count", (int)hits.size()}};
        nlohmann::json contexts = nlohmann::json::array();
        for (size_t i = 0; i < hits.size() && i < 5; ++i) {
            const size_t lineStart = text.rfind('\n', hits[i]);
            const size_t from = lineStart == std::string::npos ? 0 : lineStart + 1;
            const size_t lineEnd = text.find('\n', hits[i]);
            contexts.push_back(text.substr(from, (lineEnd == std::string::npos ? text.size() : lineEnd) - from));
        }
        out["contexts"] = std::move(contexts);
        return Err(out.dump(2));
    }

    size_t replaced = 0;
    if (replaceAll) {
        for (size_t pos = text.find(oldString); pos != std::string::npos;
             pos = text.find(oldString, pos + newString.size())) {
            text.replace(pos, oldString.size(), newString);
            ++replaced;
        }
    } else {
        text.replace(hits[0], oldString.size(), newString);
        replaced = 1;
    }

    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out) return Err("写不了文件：" + raw);
    out.write(text.data(), (std::streamsize)text.size());
    out.close();

    nlohmann::json ok{{"path", RelativeTo(cfg, file)},
                      {"replaced", (int)replaced},
                      {"bytes", (int)text.size()}};
    return Ok(ok.dump(2));
}

// ---------------------------------------------------------------- ls
ToolResult ToolLs(const AgentConfig& cfg, const nlohmann::json& args) {
    const std::string raw = args.value("path", ".");
    fs::path dir;
    if (!ResolveInside(cfg, raw, &dir)) return Err("路径不在允许的工作目录内：" + raw);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return Err("不是目录：" + raw);

    struct Row {
        std::string name;
        bool isDir = false;
        uintmax_t size = 0;
    };
    std::vector<Row> rows;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        Row row;
        row.name = entry.path().filename().string();
        std::error_code ec2;
        row.isDir = entry.is_directory(ec2);
        if (!row.isDir) row.size = entry.file_size(ec2);
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.isDir != b.isDir) return a.isDir;
        return a.name < b.name;
    });

    const int limit = cfg.maxReadLines > 0 ? cfg.maxReadLines : 200;
    nlohmann::json out;
    out["path"] = RelativeTo(cfg, dir);
    nlohmann::json items = nlohmann::json::array();
    for (int i = 0; i < (int)rows.size() && i < limit; ++i) {
        nlohmann::json item{{"name", rows[i].name}, {"type", rows[i].isDir ? "dir" : "file"}};
        if (!rows[i].isDir) item["size"] = rows[i].size;
        items.push_back(std::move(item));
    }
    out["items"] = std::move(items);
    out["total"] = (int)rows.size();
    if ((int)rows.size() > limit) out["truncated"] = true;
    return Ok(out.dump(2));
}

// ---------------------------------------------------------------- grep
ToolResult ToolGrep(const AgentConfig& cfg, const nlohmann::json& args,
                    std::atomic<bool>* cancel) {
    const std::string pattern = args.value("pattern", "");
    if (pattern.empty()) return Err("缺少 pattern 参数");
    fs::path root;
    if (!ResolveInside(cfg, args.value("path", "."), &root)) return Err("path 不在工作目录内");

    std::regex re;
    try {
        re = std::regex(pattern, std::regex::ECMAScript);
    } catch (const std::exception& e) {
        return Err(std::string("正则不合法：") + e.what());
    }
    std::regex includeRe;
    std::string includePattern;
    const bool hasInclude = args.contains("include") && args["include"].is_string();
    if (hasInclude) {
        includePattern = args["include"].get<std::string>();
        includeRe = GlobToRegex(includePattern);
    }
    // 没有 '/' 的 include（如 *.cpp）只匹配文件名，有 '/' 的匹配相对路径
    const bool matchFullPath = includePattern.find('/') != std::string::npos ||
                               includePattern.find('\\') != std::string::npos;

    const int maxResults =
        args.contains("max_results") ? std::max(1, args.value("max_results", 0)) : 80;
    const size_t maxBytes = cfg.maxOutputBytes > 0 ? (size_t)cfg.maxOutputBytes : 20000;
    constexpr uintmax_t kMaxFileBytes = 4u * 1024u * 1024u;  // 跳过 4MB 以上的文件
    ToolBudget budget(BudgetSeconds(args), cancel);

    nlohmann::json hits = nlohmann::json::array();
    size_t bytes = 0;
    int scanned = 0;
    int skippedLarge = 0;
    bool truncated = false;
    bool outOfTime = false;
    for (const auto& file : CollectFiles(root, 4000)) {
        if (budget.expired()) {
            outOfTime = true;
            break;
        }
        {
            std::error_code sizeEc;
            const uintmax_t size = fs::file_size(file, sizeEc);
            if (!sizeEc && size > kMaxFileBytes) {
                ++skippedLarge;
                continue;
            }
        }
        if (hasInclude) {
            const std::string subject = matchFullPath ? RelativeTo(cfg, file) : file.filename().string();
            if (!std::regex_match(subject, includeRe)) continue;
        }
        std::ifstream in(file, std::ios::binary);
        if (!in) continue;
        ++scanned;
        std::string line;
        int lineNo = 0;
        while (std::getline(in, line)) {
            ++lineNo;
            if ((lineNo & 0x3FF) == 0 && budget.expired()) {
                outOfTime = true;
                break;
            }
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() > 4000) continue;
            if (!std::regex_search(line, re)) continue;
            nlohmann::json hit{{"path", RelativeTo(cfg, file)},
                               {"line", lineNo},
                               {"text", ToUtf8(line.substr(0, 300))}};
            const size_t cost = hit.dump().size();
            if ((int)hits.size() >= maxResults || bytes + cost > maxBytes) {
                truncated = true;
                break;
            }
            hits.push_back(std::move(hit));
            bytes += cost;
        }
        if (truncated || outOfTime) break;
    }
    nlohmann::json out{{"pattern", pattern},
                       {"files_scanned", scanned},
                       {"files_skipped_large", skippedLarge},
                       {"hits", std::move(hits)}};
    if (truncated) out["truncated"] = true;
    if (outOfTime) {
        out["truncated"] = true;
        if (budget.cancelled()) {
            out["cancelled"] = true;
        } else {
            out["timeout"] = true;
            out["hint"] = "达到时间上限，结果不完整；缩小 path 或用 include 让搜索更快";
        }
    }
    return Ok(out.dump(2));
}

// ---------------------------------------------------------------- find
ToolResult ToolFind(const AgentConfig& cfg, const nlohmann::json& args,
                    std::atomic<bool>* cancel) {
    const std::string pattern = args.value("pattern", "");
    if (pattern.empty()) return Err("缺少 pattern 参数");
    fs::path root;
    if (!ResolveInside(cfg, args.value("path", "."), &root)) return Err("path 不在工作目录内");
    const std::regex re = GlobToRegex(pattern);
    const int maxResults =
        args.contains("max_results") ? std::max(1, args.value("max_results", 0)) : 200;

    ToolBudget budget(BudgetSeconds(args), cancel);
    nlohmann::json paths = nlohmann::json::array();
    bool truncated = false;
    bool outOfTime = false;
    for (const auto& file : CollectFiles(root, 5000)) {
        if (budget.expired()) {
            outOfTime = true;
            break;
        }
        const std::string rel = RelativeTo(cfg, file);
        if (!std::regex_match(rel, re)) continue;
        if ((int)paths.size() >= maxResults) {
            truncated = true;
            break;
        }
        paths.push_back(rel);
    }
    nlohmann::json out{{"pattern", pattern}, {"paths", std::move(paths)}};
    if (truncated) out["truncated"] = true;
    if (outOfTime) {
        out["truncated"] = true;
        if (budget.cancelled()) out["cancelled"] = true;
        else out["timeout"] = true;
    }
    return Ok(out.dump(2));
}

// ---------------------------------------------------------------- bash
#ifdef _WIN32
// 依次尝试：配置里的 ShellPath → 环境变量 DSAGENT_SHELL → PATH 里的 bash →
// 常见安装位置（Git / MSYS2 / Cygwin / scoop / WSL）
static std::string LookupOnPath(const char* exeName) {
    char found[MAX_PATH * 2] = {};
    const DWORD n = SearchPathA(nullptr, exeName, ".exe", (DWORD)sizeof found, found, nullptr);
    if (n > 0 && n < sizeof found) {
        std::error_code ec;
        if (fs::exists(fs::path(found), ec)) return found;
    }
    return {};
}

ShellInfo FindBashInternal(const AgentConfig& cfg) {
    // 显式配置 "cmd" 就不找了
    if (cfg.shell == "cmd") return {"cmd", {}};

    auto accept = [](const std::string& p) -> bool {
        if (p.empty()) return false;
        std::error_code ec;
        return fs::exists(fs::path(p), ec);
    };

    if (accept(cfg.shellPath)) return {"bash", cfg.shellPath};
    if (const char* env = std::getenv("DSAGENT_SHELL")) {
        if (accept(env)) return {"bash", env};
    }

    if (const std::string onPath = LookupOnPath("bash"); !onPath.empty()) return {"bash", onPath};
    if (const std::string onPath = LookupOnPath("git"); !onPath.empty()) {
        // Git for Windows：git.exe 在 <root>\cmd\git.exe 或 <root>\bin\git.exe
        std::error_code ec;
        const fs::path gitRoot = fs::path(onPath).parent_path().parent_path();
        for (const char* rel : {"bin\\bash.exe", "usr\\bin\\bash.exe"}) {
            const fs::path candidate = gitRoot / rel;
            if (fs::exists(candidate, ec)) return {"bash", candidate.string()};
        }
    }

    const char* candidates[] = {
        "C:\\Program Files\\Git\\bin\\bash.exe",
        "C:\\Program Files\\Git\\usr\\bin\\bash.exe",
        "C:\\Program Files (x86)\\Git\\bin\\bash.exe",
        "C:\\msys64\\usr\\bin\\bash.exe",
        "C:\\cygwin64\\bin\\bash.exe",
        "C:\\Windows\\System32\\bash.exe",  // WSL
    };
    for (const char* candidate : candidates) {
        if (accept(candidate)) return {"bash", candidate};
    }
    // scoop / 用户目录安装
    if (const char* localAppData = std::getenv("LOCALAPPDATA")) {
        const fs::path scoop = fs::path(localAppData) / "Programs" / "Git" / "bin" / "bash.exe";
        if (accept(scoop.string())) return {"bash", scoop.string()};
    }
    return {"cmd", {}};
}
#endif

bool RunCaptured(const std::string& cmdlineIn, const std::string& cwd, int timeoutMs,
                 std::string* out, DWORD* exitCode, bool* timedOut, std::atomic<bool>* cancel,
                 bool* cancelled);

ToolResult ToolBash(const AgentConfig& cfg, const nlohmann::json& args,
                    std::atomic<bool>* cancel) {
    if (!cfg.allowExec) return Err("配置里没有允许执行命令（Tools/AllowExec = 0）");
    const std::string command = args.value("command", "");
    if (command.empty()) return Err("缺少 command 参数");

#ifdef _WIN32
    const int timeoutMs = args.contains("timeout")
                              ? std::max(1000, (int)(args.value("timeout", 0) * 1000))
                              : (cfg.shellTimeoutMs > 0 ? cfg.shellTimeoutMs : 30000);

    fs::path cwd = fs::path(cfg.workspaceRoot);
    if (args.contains("cwd") && args["cwd"].is_string()) {
        fs::path asked;
        if (!ResolveInside(cfg, args["cwd"].get<std::string>(), &asked)) {
            return Err("cwd 不在允许的工作目录内");
        }
        cwd = asked;
    }

    const ShellInfo shell = DetectedShell(cfg);
    const std::string& bashExe = shell.path;
    if (cfg.shell == "bash" && (shell.kind != "bash" || bashExe.empty())) {
        return Err("dsagent.ini 要求 Shell = bash，但没找到 bash.exe；装 Git for Windows 或用 "
                   "ShellPath 指定路径，或把 Shell 改成 auto/cmd");
    }
    std::string cmdline;
    if (shell.kind == "bash" && !bashExe.empty()) {
        // bash -c "command"（内层引号转义）
        std::string escaped;
        escaped.reserve(command.size());
        for (char c : command) {
            if (c == '"') escaped += "\\\"";
            else escaped += c;
        }
        cmdline = "\"" + bashExe + "\" -c \"" + escaped + "\"";
    } else {
        cmdline = "cmd.exe /S /C \"" + command + "\"";
    }

    std::string raw;
    DWORD exitCode = 1;
    bool timedOut = false;
    bool cancelled = false;
    if (!RunCaptured(cmdline, cwd.string(), timeoutMs, &raw, &exitCode, &timedOut, cancel,
                     &cancelled)) {
        return Err("启动命令失败");
    }

    std::string outText = ToUtf8(raw);
    const size_t maxBytes = cfg.maxOutputBytes > 0 ? (size_t)cfg.maxOutputBytes : 20000;
    bool truncated = false;
    if (outText.size() > maxBytes) {
        outText = outText.substr(outText.size() - maxBytes);
        truncated = true;
    }
    nlohmann::json out;
    out["command"] = command;
    out["cwd"] = cwd.generic_string();
    out["shell"] = shell.kind;
    if (shell.kind != "bash") {
        out["shell_hint"] =
            "没有找到 bash，这条命令是在 cmd.exe 里跑的：请用 cmd 语法（dir/copy/type 等），"
            "不要用 ls/cat/rm/POSIX 管道假设；需要 bash 可安装 Git for Windows 并在 "
            "dsagent.ini 的 [Tools] ShellPath 指定 bash.exe";
    }
    out["exit_code"] = (int)exitCode;
    if (timedOut) out["timed_out"] = true;
    if (cancelled) out["cancelled"] = true;
    if (truncated) out["truncated"] = true;
    out["output"] = TrimText(outText);
    return Ok(out.dump(2));
#else
    (void)cfg;
    return Err("当前平台不支持 bash");
#endif
}

// 跑一个进程并把 stdout+stderr 一起收进 out（不依赖 shell 重定向）；
// 读线程负责把管道读空，主线程按 timeout 等进程，超时就 TerminateProcess。
bool RunCaptured(const std::string& cmdlineIn, const std::string& cwd, int timeoutMs,
                 std::string* out, DWORD* exitCode, bool* timedOut, std::atomic<bool>* cancel,
                 bool* cancelled) {
    *timedOut = false;
    *cancelled = false;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) return false;
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;

    PROCESS_INFORMATION pi{};
    std::vector<char> cmdline(cmdlineIn.begin(), cmdlineIn.end());
    cmdline.push_back('\0');
    const BOOL started = CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi);
    CloseHandle(writeEnd);
    if (!started) {
        CloseHandle(readEnd);
        return false;
    }

    // Job Object：取消或超时时 TerminateJobObject 能连子进程一起杀掉
    HANDLE job = CreateJobObjectA(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info);
        AssignProcessToJobObject(job, pi.hProcess);
    }

    std::mutex mu;
    std::string collected;
    std::thread reader([&]() {
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(readEnd, buf, sizeof buf, &got, nullptr) && got > 0) {
            std::lock_guard<std::mutex> lock(mu);
            if (collected.size() < 4u * 1024u * 1024u) collected.append(buf, got);
        }
    });

    const auto startedAt = std::chrono::steady_clock::now();
    for (;;) {
        bool stop = false;
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            *cancelled = true;
            stop = true;
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - startedAt)
                       .count() >= timeoutMs) {
            *timedOut = true;
            stop = true;
        }
        if (stop) {
            if (job != nullptr) TerminateJobObject(job, 1);
            else TerminateProcess(pi.hProcess, 1);
            break;
        }
        if (WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0) break;
    }

    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job != nullptr) CloseHandle(job);
    reader.join();
    CloseHandle(readEnd);
    {
        std::lock_guard<std::mutex> lock(mu);
        *out = collected;
        *exitCode = code;
    }
    return true;
}

}  // namespace

ShellInfo DetectedShell(const AgentConfig& cfg) {
#ifdef _WIN32
    return FindBashInternal(cfg);
#else
    (void)cfg;
    return {"/bin/sh", {}};
#endif
}

nlohmann::json ToolDefinitionsJson() {
    using nlohmann::json;
    json tools = json::array();

    auto fn = [](const char* name, const char* desc, json params) {
        return json{{"type", "function"},
                    {"function",
                     {{"name", name}, {"description", desc}, {"parameters", std::move(params)}}}};
    };

    tools.push_back(fn("read", "读取文本文件，返回带行号的内容；长文件用 offset/limit 分段读",
                       json{{"type", "object"},
                            {"properties",
                             {{"path", {{"type", "string"}, {"description", "文件路径"}}},
                              {"offset", {{"type", "integer"}, {"description", "起始行号，默认 1"}}},
                              {"limit", {{"type", "integer"}, {"description", "最多读多少行"}}}}},
                            {"required", json::array({"path"})}}));
    tools.push_back(fn("write", "写入文件（覆盖），自动创建父目录",
                       json{{"type", "object"},
                            {"properties",
                             {{"path", {{"type", "string"}, {"description", "文件路径"}}},
                              {"content", {{"type", "string"}, {"description", "完整文件内容"}}}}},
                            {"required", json::array({"path", "content"})}}));
    tools.push_back(fn("edit",
                       "精确文本替换：把文件里的 old_string 换成 new_string。"
                       "old_string 必须唯一（否则报错并给出现位置），需要替换多处时传 replace_all",
                       json{{"type", "object"},
                            {"properties",
                             {{"path", {{"type", "string"}, {"description", "文件路径"}}},
                              {"old_string", {{"type", "string"}, {"description", "要替换的原文（含缩进）"}}},
                              {"new_string", {{"type", "string"}, {"description", "替换后的文本"}}},
                              {"replace_all", {{"type", "boolean"},
                                               {"description", "true 表示替换所有匹配"}}}}},
                            {"required", json::array({"path", "old_string", "new_string"})}}));
    tools.push_back(fn("bash", "执行 shell 命令，返回退出码和完整输出（Windows 有 Git Bash 时用 bash -c）",
                       json{{"type", "object"},
                            {"properties",
                             {{"command", {{"type", "string"}, {"description", "要执行的命令"}}},
                              {"cwd", {{"type", "string"},
                                       {"description", "工作目录（相对仓库根，默认仓库根）"}}},
                              {"timeout", {{"type", "number"}, {"description", "超时秒数"}}}}},
                            {"required", json::array({"command"})}}));
    tools.push_back(fn("grep", "按正则搜索文本，返回 文件:行号: 内容",
                       json{{"type", "object"},
                            {"properties",
                             {{"pattern", {{"type", "string"}, {"description", "正则表达式"}}},
                              {"path", {{"type", "string"}, {"description", "起始目录，默认 ."}}},
                              {"include", {{"type", "string"},
                                           {"description", "只搜匹配的文件名，如 *.cpp 或 src/**"}}},
                              {"max_results", {{"type", "integer"}, {"description", "最多返回条数"}}}}},
                            {"required", json::array({"pattern"})}}));
    tools.push_back(fn("find", "按通配符查找文件路径（支持 ** / * / ?）",
                       json{{"type", "object"},
                            {"properties",
                             {{"pattern", {{"type", "string"}, {"description", "如 src/**/*.cpp"}}},
                              {"path", {{"type", "string"}, {"description", "起始目录，默认 ."}}},
                              {"max_results", {{"type", "integer"}, {"description", "最多返回条数"}}}}},
                            {"required", json::array({"pattern"})}}));
    tools.push_back(fn("ls", "列出目录内容",
                       json{{"type", "object"},
                            {"properties",
                             {{"path", {{"type", "string"}, {"description", "目录路径，默认 ."}}}}}}));
    return tools;
}

bool ToolNeedsConfirm(const std::string& name) {
    (void)name;
    return false;  // Pi 的语义：工具直接执行，不弹确认
}

ToolResult ExecuteTool(const AgentConfig& cfg, const std::string& name,
                       const std::string& argsJson, std::atomic<bool>* cancel) {
    nlohmann::json args = nlohmann::json::object();
    if (!argsJson.empty()) {
        args = nlohmann::json::parse(argsJson, nullptr, false);
        if (args.is_discarded() || !args.is_object()) {
            return Err("参数不是合法 JSON 对象");
        }
    }
    if (name == "read") return ToolRead(cfg, args);
    if (name == "write") return ToolWrite(cfg, args);
    if (name == "edit") return ToolEdit(cfg, args);
    if (name == "bash") return ToolBash(cfg, args, cancel);
    if (name == "grep") return ToolGrep(cfg, args, cancel);
    if (name == "find") return ToolFind(cfg, args, cancel);
    if (name == "ls") return ToolLs(cfg, args);
    return Err("未知工具：" + name);
}

}  // namespace dsagent

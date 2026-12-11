#include "agent/session_store.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace dsagent {
namespace {

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string FormatStamp(int64_t ms) {
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm tm{};
    localtime_s(&tm, &seconds);
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y%m%d-%H%M%S", &tm);
    return buffer;
}

std::string ShortTitle(const std::string& text) {
    std::string line = text;
    for (char& ch : line) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    }
    // UTF-8：最多 40 个字符（按字节截断时避免切断多字节）
    const size_t limit = 40;
    if (line.size() > limit) {
        size_t cut = limit;
        while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;
        line = line.substr(0, cut) + "…";
    }
    return line;
}

}  // namespace

SessionStore::SessionStore(std::filesystem::path root) : root_(std::move(root)) {
    std::error_code ec;
    std::filesystem::create_directories(root_, ec);
}

std::filesystem::path SessionStore::PathOf(const std::string& id) const {
    return root_ / (id + ".jsonl");
}

std::string SessionStore::Create() {
    const int64_t now = NowMs();
    std::string id = FormatStamp(now);
    int suffix = 1;
    while (std::filesystem::exists(PathOf(id))) {
        id = FormatStamp(now) + "-" + std::to_string(suffix++);
    }
    std::ofstream file(PathOf(id), std::ios::app);
    return id;
}

std::vector<ChatMessage> SessionStore::Load(const std::string& id) const {
    std::vector<ChatMessage> out;
    std::ifstream file(PathOf(id));
    if (!file) return out;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty()) continue;
        nlohmann::json record = nlohmann::json::parse(line, nullptr, false);
        if (record.is_discarded() || !record.is_object()) continue;
        ChatMessage message;
        message.role = record.value("role", "");
        message.content = record.value("content", "");
        message.reasoning = record.value("reasoning", "");
        if (!message.role.empty()) out.push_back(std::move(message));
    }
    return out;
}

bool SessionStore::Append(const std::string& id, const ChatMessage& message) const {
    nlohmann::json record;
    record["role"] = message.role;
    record["content"] = message.content;
    if (!message.reasoning.empty()) record["reasoning"] = message.reasoning;
    record["ts"] = NowMs();
    std::ofstream file(PathOf(id), std::ios::app);
    if (!file) return false;
    file << record.dump() << "\n";
    return file.good();
}

bool SessionStore::Remove(const std::string& id) const {
    std::error_code ec;
    return std::filesystem::remove(PathOf(id), ec);
}

std::string SessionStore::TitleOf(const std::string& id) const {
    for (const auto& message : Load(id)) {
        if (message.role == "user" && !message.content.empty()) {
            return ShortTitle(message.content);
        }
    }
    return "(空会话)";
}

std::vector<SessionMeta> SessionStore::List() const {
    std::vector<SessionMeta> out;
    std::error_code ec;
    if (!std::filesystem::exists(root_, ec)) return out;
    for (const auto& entry : std::filesystem::directory_iterator(root_, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".jsonl") continue;
        SessionMeta meta;
        meta.id = entry.path().stem().string();
        meta.title = TitleOf(meta.id);
        auto time = std::filesystem::last_write_time(entry.path(), ec);
        meta.updatedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             time.time_since_epoch())
                             .count();
        // 消息数：只数行数，内容顺手读一遍（文件很小）
        const auto messages = Load(meta.id);
        meta.messageCount = static_cast<int>(messages.size());
        for (const auto& message : messages) {
            if (message.role == "user" && !message.content.empty()) {
                meta.title = ShortTitle(message.content);
                break;
            }
        }
        out.push_back(std::move(meta));
    }
    std::sort(out.begin(), out.end(), [](const SessionMeta& a, const SessionMeta& b) {
        return a.updatedMs > b.updatedMs;
    });
    return out;
}

}  // namespace dsagent

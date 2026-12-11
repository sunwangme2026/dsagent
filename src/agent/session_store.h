#pragma once

/* 会话存储：<root>/<id>.jsonl，一行一条消息；会话列表就是扫目录。
 *
 * 标题取首条用户消息的前 40 个字符，不需要额外的索引文件。 */

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "agent/llm_client.h"

namespace dsagent {

struct SessionMeta {
    std::string id;
    std::string title;
    int64_t updatedMs = 0;
    int messageCount = 0;
};

class SessionStore {
public:
    explicit SessionStore(std::filesystem::path root);

    const std::filesystem::path& root() const { return root_; }

    // 按最近更新倒序
    std::vector<SessionMeta> List() const;

    // 新建一个空会话，返回 id
    std::string Create();

    std::vector<ChatMessage> Load(const std::string& id) const;

    // 追加一条消息（立刻落盘）
    bool Append(const std::string& id, const ChatMessage& message) const;

    bool Remove(const std::string& id) const;

    // 首条用户消息 → 标题
    std::string TitleOf(const std::string& id) const;

private:
    std::filesystem::path PathOf(const std::string& id) const;

    std::filesystem::path root_;
};

}  // namespace dsagent

// dsagent —— DeepSeek agent 的图形界面（gpui）
//
// 左边 Sidebar 管会话，右边聊天区（MarkdownView 渲染回答，用户消息右对齐在气泡里），
// 底部多行输入。Enter 发送 / Shift+Enter 换行。
//
// 只依赖 gpui + src/agent（HTTP 与存储），不依赖 hft 的 libgui。

#include "gpui.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent/config.h"
#include "agent/llm_client.h"
#include "agent/session_store.h"
#include "agent/tools.h"

using namespace gpui;

namespace {

// 简易日志：<exe目录>/dsagent.log，用来排查"发了没回"
void LogLine(const char* fmt, ...) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lock(mu);
    const std::string path = dsagent::ExecutableDir() + "\\dsagent.log";
    FILE* f = std::fopen(path.c_str(), "a");
    if (f == nullptr) return;
    std::fprintf(f, "---- ");
    va_list args;
    va_start(args, fmt);
    std::vfprintf(f, fmt, args);
    va_end(args);
    std::fputc('\n', f);
    std::fclose(f);
}

constexpr int kPollMs = 50;

struct Entry {
    std::string role;    // "user" / "assistant" / "system"
    std::string text;
    std::string thought; // 思考模式的思维链（空表示没有）
    bool thoughtOpen = false;
    // role == "tool" 时用：工具卡片
    bool streamingThought = false;  // 这条是"正在思考"的临时消息
    std::string toolName;
    std::string toolArgs;
    std::string toolResult;
    int toolState = 0;   // 0 运行中 / 1 成功 / 2 失败
    bool toolOpen = false;
    bool tex = false;    // true：按 LaTeX 公式排版，false：markdown
};

// 工作线程与 UI 之间唯一的共享状态（锁保护）
// 工作线程 → UI 线程的一条信号（增量到了 / 结束了）
struct WorkerSignal {
    int kind = 0;  // 0 增量 / 1 助手一轮完成 / 2 工具结果 / 3 请求确认 / 4 结束
    bool ok = false;
    std::string a;  // 增量文本 / 正文 / 工具名
    std::string b;  // 思维链 / 参数
    std::string c;  // 工具结果 / 错误
};

struct WorkerState {
    std::mutex mu;
    std::string pending;         // 还没被 UI 取走的正文增量
    std::string pendingThought;  // 还没被 UI 取走的思维链增量
    std::string full;            // 本轮完整回答
    std::string fullThought;     // 本轮完整思维链
    bool done = false;
    bool ok = false;
    std::string error;
    int promptTokens = 0;
    int completionTokens = 0;
    std::atomic<bool> cancel{false};

    // 工具确认：worker 挂起等 UI 决定
    std::mutex confirmMu;
    std::condition_variable confirmCv;
    int confirmDecision = 0;  // 0 等待 / 1 允许 / -1 拒绝
    std::string confirmName;
    std::string confirmArgs;
};

struct AgentApp {
    dsagent::AgentConfig cfg;
    std::unique_ptr<dsagent::LlmClient> client;
    std::unique_ptr<dsagent::SessionStore> store;

    std::vector<dsagent::SessionMeta> sessions;
    std::string currentId;
    std::vector<Entry> messages;
    std::string streamingText;
    std::string streamingThought;
    bool thoughtOpen = false;
    std::string lastError;
    std::string status;
    int lastPromptTokens = 0;
    int lastCompletionTokens = 0;

    InputState input;
    std::shared_ptr<WorkerState> worker;
    std::thread workerThread;
    bool streaming = false;

    int sidebarSelected = -1;
    float chatScroll = 0.f;
    bool followTail = true;
    bool autoSendPending = false;
    Entity<AgentApp> me = {};   // 给工作线程做 ListenTo
    Window* winForPost = nullptr;
    Bounds contentBox = {};   // 内容总高，用来贴底
    Bounds viewBox = {};      // 视口高度
    Bounds topBox = {};       // 顶栏实测高度（换行会变高）
    Bounds composerBox = {};  // 输入区实测高度
    Bounds bodyBox = {};      // 内容区实测高度
    int messageWindow = 12;      // 用户点「载入更早」时增加
    int autoFitWindow = 12;      // 反馈调节后真正渲染的条数（保证内容不高于视口）
    bool ready = false;
    bool dark = true;
    bool waitingConfirm = false;      // 有工具在等确认
    std::string confirmName;
    std::string confirmArgs;

    static El* Render(AgentApp* self, Ctx* cx);
    static void OnTick(AgentApp* self, Ctx* cx, const TickEvent*);
    static void OnLoadEarlier(AgentApp* self, Ctx* cx, const ClickEvent*);
    static void OnToggleThought(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t);
    static void OnToggleTool(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t);
    static void OnCopyMessage(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t);
    static void OnCopyCode(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t);
    static void OnWorkerSignal(AgentApp* self, Ctx* cx, const WorkerSignal* sig);
    static void OnChatScroll(AgentApp* self, Ctx* cx, const ScrollEvent*);
    static void OnInputEvent(AgentApp* self, Ctx* cx, const InputEvent* ev);
    static void OnSend(AgentApp* self, Ctx* cx, const ClickEvent*);
    static void OnStop(AgentApp* self, Ctx* cx, const ClickEvent*);
    static void OnNewSession(AgentApp* self, Ctx* cx, const ClickEvent*);
    static void OnSelectSession(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index);
    static void OnDeleteSession(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index);
    static void OnTheme(AgentApp* self, Ctx* cx, const ClickEvent*);

    static void RefreshSessions(AgentApp* self);
    static void OpenSession(AgentApp* self, int index);
    static void StartTurn(AgentApp* self, const std::string& userText);
    static bool DrainWorker(AgentApp* self, Ctx* cx);
};

El* MakeLabel(Ctx* cx, Str text, float size, Rgba color, bool bold = false, bool mono = false) {
    Str copy = ArenaStrGet(cx->a, ArenaStrDup(cx->a, text));
    El* label = component::Label::New(cx, copy)->Font(size)->IntoEl()->Fg(color);
    if (bold) label->Semibold();
    if (mono) label->Mono();
    return label;
}

El* SmallButton(Ctx* cx, const char* clickId, Str label, bool primary, float w, float h,
                Listener on, bool disabled = false) {
    component::Button* button = component::Button::New(cx, Str(clickId))
                                    ->Label(label)
                                    ->Disabled(disabled)
                                    ->OnClick(on);
    if (primary) {
        button->Primary();
    } else {
        button->Secondary();
    }
    return button->IntoEl()->Click(HashClickId(Str(clickId)))->W(w)->H(h)->Font(12);
}

// ---------------------------------------------------------------- 消息行

// 轻量 LaTeX：够看常见的公式（希腊字母、分式、上下标、运算符、根号）。
// 按 UTF-8 码点截断，避免把汉字切一半
std::string TruncateUtf8(const std::string& s, size_t maxChars) {
    size_t i = 0;
    size_t chars = 0;
    while (i < s.size() && chars < maxChars) {
        const unsigned char c = (unsigned char)s[i];
        size_t step = 1;
        if ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        if (i + step > s.size()) break;
        i += step;
        ++chars;
    }
    if (i >= s.size()) return s;
    return s.substr(0, i) + "…";
}

// 相对时间：刚刚 / x 分钟前 / x 小时前 / MM-DD
std::string RelativeTime(int64_t updatedMs) {
    if (updatedMs <= 0) return {};
    int64_t now = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    int64_t delta = now - updatedMs;
    if (delta < 60 * 1000) return "刚刚";
    if (delta < 3600 * 1000) return std::to_string(delta / 60000) + " 分钟前";
    if (delta < 24 * 3600 * 1000LL) return std::to_string(delta / 3600000) + " 小时前";
    std::time_t when = (std::time_t)(updatedMs / 1000);
    std::tm tm{};
    localtime_s(&tm, &when);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02d-%02d", tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

std::string PrettifyTex(const std::string& src) {
    static const std::pair<char, const char*> kSup[] = {
        {'0', "⁰"}, {'1', "¹"}, {'2', "²"}, {'3', "³"}, {'4', "⁴"}, {'5', "⁵"},
        {'6', "⁶"}, {'7', "⁷"}, {'8', "⁸"}, {'9', "⁹"}, {'n', "ⁿ"}, {'i', "ⁱ"},
    };
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size();) {
        if (src[i] == '^' && i + 1 < src.size()) {
            const char next = src[i + 1];
            bool done = false;
            for (const auto& kv : kSup) {
                if (kv.first == next) {
                    out += kv.second;
                    done = true;
                    break;
                }
            }
            if (done) {
                i += 2;
                continue;
            }
        }
        if (src[i] != '\\') {
            out += src[i++];
            continue;
        }
        size_t j = i + 1;
        std::string cmd;
        while (j < src.size() && std::isalpha((unsigned char)src[j])) cmd += src[j++];
        if (cmd.empty()) {  // 转义符号
            if (j < src.size()) out += src[j++];
            i = j;
            continue;
        }
        static const std::pair<const char*, const char*> kSym[] = {
            {"alpha", "α"}, {"beta", "β"}, {"gamma", "γ"}, {"delta", "δ"},
            {"epsilon", "ε"}, {"theta", "θ"}, {"lambda", "λ"}, {"mu", "μ"},
            {"pi", "π"}, {"rho", "ρ"}, {"sigma", "σ"}, {"tau", "τ"},
            {"phi", "φ"}, {"omega", "ω"}, {"Delta", "Δ"}, {"Sigma", "Σ"},
            {"Omega", "Ω"}, {"times", "×"}, {"cdot", "·"}, {"div", "÷"},
            {"pm", "±"}, {"le", "≤"}, {"leq", "≤"}, {"ge", "≥"}, {"geq", "≥"},
            {"ne", "≠"}, {"neq", "≠"}, {"approx", "≈"}, {"infty", "∞"},
            {"sum", "∑"}, {"prod", "∏"}, {"int", "∫"}, {"partial", "∂"},
            {"to", "→"}, {"rightarrow", "→"}, {"leftarrow", "←"},
            {"in", "∈"}, {"forall", "∀"}, {"exists", "∃"}, {"nabla", "∇"},
            {"sqrt", "√"}, {"quad", "  "}, {"qquad", "    "},
            {"left", ""}, {"right", ""}, {"text", ""}, {"mathrm", ""},
        };
        bool matched = false;
        for (const auto& kv : kSym) {
            if (cmd == kv.first) {
                out += kv.second;
                matched = true;
                break;
            }
        }
        if (!matched) {
            if (cmd == "frac") {
                // rac{a}{b} → (a)/(b)
                auto readGroup = [&](size_t& pos) -> std::string {
                    while (pos < src.size() && src[pos] == ' ') ++pos;
                    if (pos >= src.size() || src[pos] != '{') return {};
                    int depth = 0;
                    std::string body;
                    while (pos < src.size()) {
                        const char ch = src[pos++];
                        if (ch == '{') { if (depth++ > 0) body += ch; }
                        else if (ch == '}') { if (--depth == 0) break; body += ch; }
                        else body += ch;
                    }
                    return body;
                };
                std::string a = readGroup(j);
                std::string b = readGroup(j);
                out += "(" + a + ") / (" + b + ")";
                i = j;
                continue;
            }
            out += cmd;  // 不认识的命令原样保留
        }
        i = j;
    }
    return out;
}

El* TexBlock(Ctx* cx, const std::string& tex, const Theme& th) {
    const std::string pretty = PrettifyTex(tex);
    ArenaStr prettyArena = ArenaStrDup(cx->a, Str(pretty.c_str()));
    return Div(cx->a)
        ->W(kFill)
        ->Pad(10)
        ->Radius(8)
        ->Bg(th.tokens.muted)
        ->Child(component::Label::New(cx, ArenaStrGet(cx->a, prettyArena))
                    ->Font(14)
                    ->IntoEl()
                    ->Mono()
                    ->Fg(th.foreground));
}

// 把 markdown 按 $$...$$ / $...$ 切段：公式交给 TexBlock，其余交给 MarkdownView。
El* BlockBody(Ctx* cx, const Entry& entry, const Theme& th) {
    if (entry.tex) return TexBlock(cx, entry.text, th);

    const std::string& src = entry.text;
    std::vector<std::pair<std::string, bool>> segs;  // (text, isMath)
    size_t pos = 0;
    while (pos < src.size()) {
        size_t at = src.find('$', pos);
        if (at == std::string::npos) break;
        const size_t marker = (at + 1 < src.size() && src[at + 1] == '$') ? 2 : 1;
        const size_t close = src.find(marker == 2 ? "$$" : "$", at + marker);
        if (close == std::string::npos) break;
        if (at > pos) segs.emplace_back(src.substr(pos, at - pos), false);
        segs.emplace_back(src.substr(at + marker, close - at - marker), true);
        pos = close + marker;
    }
    if (segs.empty()) {
        return component::TextView::New(cx, Str(src.c_str()))->Selectable()->IntoEl();
    }
    if (pos < src.size()) segs.emplace_back(src.substr(pos), false);

    El* col = Div(cx->a)->FlexCol()->W(kFill)->Gap(6);
    for (const auto& seg : segs) {
        if (seg.first.empty()) continue;
        if (seg.second) {
            col->Child(TexBlock(cx, seg.first, th));
        } else {
            col->Child(
                component::TextView::New(cx, Str(seg.first.c_str()))->Selectable()->IntoEl());
        }
    }
    return col;
}

El* ToolCard(Ctx* cx, const Entry& entry, const Theme& th, int index) {
    const char* state = entry.toolState == 1 ? "成功" : (entry.toolState == 2 ? "失败" : "运行中");
    const Rgba tone = entry.toolState == 1 ? th.green : (entry.toolState == 2 ? th.red : th.yellow);

    auto arena = [cx](const std::string& s) {
        return Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(s.c_str()))));
    };

    std::string args = entry.toolArgs;
    if (args.size() > 120) args = args.substr(0, 120) + "…";

    // 结果：收起时只看前三行
    std::string result = entry.toolResult;
    size_t newlines = 0;
    size_t cut = std::string::npos;
    for (size_t i = 0; i < result.size(); ++i) {
        if (result[i] == '\n' && ++newlines == 3) {
            cut = i;
            break;
        }
    }
    const bool truncated = !entry.toolOpen && cut != std::string::npos;
    const size_t hiddenLines = truncated ? (size_t)std::count(result.begin(), result.end(), '\n') - 2 : 0;
    if (truncated) result = result.substr(0, cut);
    if (entry.toolOpen && result.size() > 4000) result = result.substr(0, 4000) + "\n…（已截断）";

    El* card = Div(cx->a)
                   ->W(kFill)
                   ->PadX(12)
                   ->PadY(8)
                   ->Radius(8)
                   ->Border(1, th.border)
                   ->Bg(th.tokens.muted)
                   ->FlexCol()
                   ->Gap(4);

    El* head = Div(cx->a)->FlexRow()->ItemsCenter()->Gap(8)->W(kFill);
    head->Child(MakeLabel(cx, StrL("工具"), 10, th.mutedFg));
    head->Child(MakeLabel(cx, arena(entry.toolName), 11, th.foreground, true, true));
    head->Child(MakeLabel(cx, Str(state), 10, tone));
    head->Child(Div(cx->a)->Flex1());
    head->Child(MakeLabel(cx, Str(entry.toolOpen ? "收起" : "展开"), 10, th.mutedFg));
    if (index >= 0) {
        char idbuf[32];
        snprintf(idbuf, sizeof idbuf, "tool-%d", index);
        Str clickId = ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(idbuf)));
        head->Click(HashClickId(clickId));
        head->OnClick(Listen(cx, &AgentApp::OnToggleTool, (int64_t)index));
    }
    card->Child(head);

    if (!args.empty()) {
        El* argsLabel = MakeLabel(cx, arena("参数 " + args), 10, th.mutedFg, false, true);
        argsLabel->Wrap();
        card->Child(argsLabel);
    }
    if (!result.empty()) {
        El* body = Div(cx->a)->W(kFill)->FlexCol()->Gap(2);
        std::string line;
        for (size_t i = 0; i <= result.size(); ++i) {
            if (i == result.size() || result[i] == '\n') {
                if (!line.empty()) {
                    El* row = MakeLabel(cx, arena(line), 10, th.mutedFg, false, true);
                    row->Wrap();
                    body->Child(row);
                }
                line.clear();
            } else {
                line += result[i];
            }
        }
        card->Child(body);
        if (truncated) {
            card->Child(MakeLabel(cx, arena("… 还有 " + std::to_string(hiddenLines) + " 行，点击展开"),
                                  10, th.mutedFg));
        }
    }
    return Div(cx->a)->W(kFill)->PadX(24)->PadY(4)->Child(card)->ClipX();
}


El* MessageRow(Ctx* cx, AgentApp* self, const Entry& entry, int index) {
    const Theme& th = ThemeNow(cx->app);
    const bool user = entry.role == "user";

    if (entry.role == "tool") return ToolCard(cx, entry, th, index);

    // markdown 走 MarkdownView；tex 走 TexBlock（公式排版）
    El* body = BlockBody(cx, entry, th);

    if (user) {
        // 用户消息按纯文本显示（不解析 markdown）：宽度按内容、最多 560
        El* label = component::Label::New(cx, Str(entry.text.c_str()))
                        ->Font(13)
                        ->IntoEl()
                        ->Wrap()
                        ->Fg(th.foreground);
        if (index >= 0) {
            char idbuf[32];
            snprintf(idbuf, sizeof idbuf, "copy-%d", index);
            Str clickId = ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(idbuf)));
            El* copyBtn = Div(cx->a)
                              ->FlexRow()
                              ->ItemsCenter()
                              ->PadX(6)
                              ->Radius(6)
                              ->Child(MakeLabel(cx, StrL("复制"), 10, th.mutedFg));
            copyBtn->Click(HashClickId(clickId));
            copyBtn->OnClick(Listen(cx, &AgentApp::OnCopyMessage, (int64_t)index));
            return Div(cx->a)
                ->FlexRow()
                ->W(kFill)
                ->PadX(24)
                ->PadY(6)
                ->Gap(8)
                ->JustifyEnd()
                ->Child(copyBtn)
                ->Child(Div(cx->a)
                            ->MaxW(560)
                            ->PadX(14)
                            ->PadY(10)
                            ->Radius(12)
                            // 用户气泡用 selection 色（浅色下是淡蓝），比 muted 灰更醒目
                            ->Bg(th.tokens.selection)
                            ->Child(label));
        }
        return Div(cx->a)
            ->FlexRow()
            ->W(kFill)
            ->PadX(24)
            ->PadY(6)
            ->JustifyEnd()
            ->Child(Div(cx->a)
                        ->MaxW(560)
                        ->PadX(14)
                        ->PadY(10)
                        ->Radius(12)
                        ->Bg(th.tokens.selection)
                        ->Child(label));
    }

    // 思考过程（思考模式才有）：标题一行，点一下展开/收起
    El* thought = nullptr;
    if (!user && !entry.thought.empty()) {
        const bool open = entry.thoughtOpen || entry.streamingThought;
        char head[64];
        if (entry.streamingThought) {
            snprintf(head, sizeof head, "▾ 思考中… · %d 字", (int)entry.thought.size());
        } else {
            snprintf(head, sizeof head, "%s 思考过程 · %d 字", open ? "▾" : "▸",
                     (int)entry.thought.size());
        }
        El* headRow = Div(cx->a)->FlexRow()->ItemsCenter()->W(kFill)->PadX(10)->PadY(6);
        const std::string headText = head;
        headRow->Child(MakeLabel(
            cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(headText.c_str())))), 10,
            th.foreground));

        thought = Div(cx->a)->W(kFill)->Radius(8)->Bg(th.tokens.muted);
        if (index >= 0) {
            char idbuf[32];
            snprintf(idbuf, sizeof idbuf, "thought-%d", index);
            Str clickId = ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(idbuf)));
            headRow->Click(HashClickId(clickId));
            headRow->OnClick(Listen(cx, &AgentApp::OnToggleThought, (int64_t)index));
        }
        thought->Child(headRow);
        if (open) {
            std::string shown = entry.thought;
            if (shown.size() > 6000) {
                shown = shown.substr(0, 6000) + "…（已截断）";
            }
            thought->Child(
                Div(cx->a)
                    ->W(kFill)
                    ->PadX(12)
                    ->PadB(10)
                    ->Child(MakeLabel(
                        cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(shown.c_str())))),
                        11, th.mutedFg)));
        }
    }

    // 助手消息不再带头像：正文、思考块统一从 PadX(24) 起，和工具卡片同一条左基线
    El* column = Div(cx->a)->W(kFill)->FlexCol()->Gap(8);
    if (thought != nullptr) column->Child(thought);
    column->Child(body);
    if (index >= 0) {
        El* actions = Div(cx->a)->FlexRow()->ItemsCenter()->Gap(10);

        char idbuf[32];
        snprintf(idbuf, sizeof idbuf, "copy-%d", index);
        Str copyId = ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(idbuf)));
        El* copyBtn = Div(cx->a)
                          ->FlexRow()
                          ->ItemsCenter()
                          ->PadX(6)
                          ->Radius(6)
                          ->Child(MakeLabel(cx, StrL("复制"), 10, th.mutedFg));
        copyBtn->Click(HashClickId(copyId));
        copyBtn->OnClick(Listen(cx, &AgentApp::OnCopyMessage, (int64_t)index));
        actions->Child(copyBtn);

        if (entry.text.find("```") != std::string::npos) {
            char codeBuf[40];
            snprintf(codeBuf, sizeof codeBuf, "copy-code-%d", index);
            Str codeId = ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(codeBuf)));
            El* codeBtn = Div(cx->a)
                              ->FlexRow()
                              ->ItemsCenter()
                              ->PadX(6)
                              ->Radius(6)
                              ->Child(MakeLabel(cx, StrL("复制代码"), 10, th.mutedFg));
            codeBtn->Click(HashClickId(codeId));
            codeBtn->OnClick(Listen(cx, &AgentApp::OnCopyCode, (int64_t)index));
            actions->Child(codeBtn);
        }
        column->Child(actions);
    }
    return Div(cx->a)->W(kFill)->PadX(24)->PadY(6)->Child(column);
}

// ---------------------------------------------------------------- 侧边栏

El* Sidebar(AgentApp* self, Ctx* cx) {
    const Theme& th = ThemeNow(cx->app);
    El* header = Div(cx->a)
                     ->FlexRow()
                     ->ItemsCenter()
                     ->Gap(8)
                     ->W(kFill)
                     ->Child(MakeLabel(cx, StrL("dsagent"), 14, th.foreground, true))
                     ->Child(Div(cx->a)->Flex1())
                     ->Child(SmallButton(cx, "new-session", StrL("新建"), false, 52, 24,
                                         Listen(cx, &AgentApp::OnNewSession)));


    component::Sidebar* bar = component::Sidebar::New(cx, StrL("dsagent-sidebar"));
    bar->W(248);
    bar->Collapsible(component::SidebarCollapsible::Icon);
    bar->Header(header);


    for (int i = 0; i < (int)self->sessions.size(); ++i) {
        const dsagent::SessionMeta& meta = self->sessions[(size_t)i];
        const std::string shortTitle = TruncateUtf8(meta.title, 11);
        component::SidebarMenuItem* item = component::SidebarMenuItem::New(
            cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(shortTitle.c_str())))));
        item->Active(meta.id == self->currentId);
        item->OnClick(Listen(cx, &AgentApp::OnSelectSession, (int64_t)i));
        char sub[32];
        snprintf(sub, sizeof sub, "%d", meta.messageCount);
        El* suffix = Div(cx->a)->FlexRow()->ItemsCenter()->Gap(6);
        suffix->Child(MakeLabel(cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(sub)))), 10,
                                 th.mutedFg));
        {
            char delId[32];
            snprintf(delId, sizeof delId, "del-session-%d", i);
            suffix->Child(SmallButton(cx, delId, StrL("×"), false, 20, 20,
                                      Listen(cx, &AgentApp::OnDeleteSession, (int64_t)i)));
        }
        item->Suffix(suffix);
        bar->Child(item);
    }
    if (self->sessions.empty()) {
        bar->Child(component::SidebarMenuItem::New(cx, StrL("还没有会话")));
    }
    return bar->IntoEl();
}

// ---------------------------------------------------------------- 顶栏 / 输入区

El* TopBar(AgentApp* self, Ctx* cx) {
    const Theme& th = ThemeNow(cx->app);
    const dsagent::SessionMeta* current = nullptr;
    for (const auto& meta : self->sessions) {
        if (meta.id == self->currentId) {
            current = &meta;
            break;
        }
    }
    std::string title = current != nullptr ? current->title : "(新会话)";
    El* bar = Div(cx->a)
                  ->FlexRow()
                  ->ItemsCenter()
                  ->Gap(10)
                  ->W(kFill)
                  ->H(46)
                  ->PadX(18)
                  ->BorderB(1, th.border)
                  ->Bg(th.tokens.background)
                  ->Child(MakeLabel(cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(title.c_str())))),
                                    13, th.foreground, true));
    if (current != nullptr) {
        const std::string when = RelativeTime(current->updatedMs);
        if (!when.empty()) {
            bar->Child(MakeLabel(cx,
                                 Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(when.c_str())))),
                                 10, th.mutedFg));
        }
    }
    if (self->streaming) {
        bar->Child(Div(cx->a)
                       ->FlexRow()
                       ->ItemsCenter()
                       ->PadX(8)
                       ->PadY(2)
                       ->Radius(9)
                       ->Bg(th.tokens.muted)
                       ->Child(MakeLabel(cx, StrL("生成中"), 10, th.yellow)));
    } else if (!self->status.empty()) {
        bar->Child(Div(cx->a)
                       ->FlexRow()
                       ->ItemsCenter()
                       ->PadX(8)
                       ->PadY(2)
                       ->Radius(9)
                       ->Bg(th.tokens.muted)
                       ->Child(MakeLabel(cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(self->status.c_str())))),
                                         10, th.mutedFg)));
    }
    bar->Child(Div(cx->a)->Flex1());

    char meta[320];
    snprintf(meta, sizeof meta, "%s · %s", self->cfg.model.c_str(), self->cfg.apiKeySource.c_str());
    bar->Child(MakeLabel(cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(meta)))), 10,
                         self->cfg.apiKey.empty() ? th.red : th.mutedFg));
    if (self->lastCompletionTokens > 0) {
        char usage[64];
        snprintf(usage, sizeof usage, "%d + %d tok", self->lastPromptTokens,
                 self->lastCompletionTokens);
        bar->Child(MakeLabel(cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(usage)))), 10,
                             th.mutedFg));
    }
    bar->Child(SmallButton(cx, "theme", Str(self->dark ? "暗" : "明"), false, 44, 26,
                           Listen(cx, &AgentApp::OnTheme)));
    return bar;
}

El* Composer(AgentApp* self, Ctx* cx) {
    const Theme& th = ThemeNow(cx->app);
    El* box = Div(cx->a)
                  ->W(kFill)
                  ->FlexCol()
                  ->Gap(8)
                  ->PadX(16)
                  ->PadT(10)
                  ->PadB(12)
                  ->BorderT(1, th.border)
                  ->Bg(th.tokens.background)
                  ->BoundsOut(&self->composerBox);

    // 圆角输入框：Textarea 自己不带边框，外面套一层给背景
    El* field = Div(cx->a)
                    ->W(kFill)
                    ->Radius(10)
                    ->Bg(th.tokens.muted)
                    ->PadX(10)
                    ->PadY(6);
    // Rows(3)：按 3 行定高，Shift+Enter 换行后能看见第 2、3 行
    field->Child(component::Textarea::New(cx, StrL("dsagent-composer"), &self->input)
                     ->Rows(3)
                     ->SoftWrap(true)
                     ->IntoEl());
    box->Child(field);

    El* row = Div(cx->a)->FlexRow()->ItemsCenter()->Gap(10)->W(kFill);
    row->Child(MakeLabel(cx, StrL("Enter 发送 · Shift+Enter 换行"), 10, th.mutedFg));
    row->Child(Div(cx->a)->Flex1());
    if (self->streaming) {
        row->Child(SmallButton(cx, "stop", StrL("停止"), false, 68, 28,
                               Listen(cx, &AgentApp::OnStop)));
    }
    // 亮色主题下 Primary 是深底深字，改用次级样式保证可读
    row->Child(SmallButton(cx, "send", StrL("发送"), self->dark, 76, 30,
                           Listen(cx, &AgentApp::OnSend), self->streaming));
    box->Child(row);
    return box;
}

// ---------------------------------------------------------------- 视图

El* AgentApp::Render(AgentApp* self, Ctx* cx) {
    const Theme& th = ThemeNow(cx->app);

    if (!self->ready) {
        self->ready = true;
        // 默认浅色；DSAGENT_THEME=dark 时才用暗色
        if (const char* theme = std::getenv("DSAGENT_THEME")) {
            self->dark = std::string(theme) == "dark";
        } else {
            self->dark = false;
        }
        ThemeSet(cx->app, ThemeMode::Dark);
        self->input.onChange = Listen(cx, &AgentApp::OnInputEvent);
        // 多行输入框必须打开这个，Enter 才会发 PressEnter（否则只换行）
        self->input.submitOnEnter = true;
        // 关键：component::Textarea::New 不设置 kind，默认是 Input（单行），
        // 单行时 Shift+Enter 不会插入换行。这里显式设成 Textarea。
        self->input.kind = InputKind::Textarea;
        AgentApp::RefreshSessions(self);
        if (self->sessions.empty()) {
            self->currentId = self->store->Create();
            AgentApp::RefreshSessions(self);
        }
        self->sidebarSelected = self->sessions.empty() ? -1 : 0;
        if (self->sidebarSelected >= 0) AgentApp::OpenSession(self, self->sidebarSelected);
        WindowSetInterval(cx->win, kPollMs, Listen(cx, &AgentApp::OnTick));
        if (std::getenv("DSAGENT_AUTOSEND") != nullptr) {
            self->autoSendPending = true;
            LogLine("autosend queued (waiting for first tick)");
        }
    }
    ThemeSet(cx->app, self->dark ? ThemeMode::Dark : ThemeMode::Light);
    self->winForPost = cx->win;

    // 上下两段：上面（侧栏 + 主列），下面（输入区，只在右列）。
    // 输入区和滚动区不在同一个父节点里，ScrollY 就盖不到它，滚动条也只属于消息列表。
    const WinSize win = WindowSize(cx->win);
    constexpr float kSidebarW = 248.f;
    constexpr float kComposerH = 168.f;
    const float winW = win.dipW > 320.f ? win.dipW : 1200.f;
    const float winH = win.dipH > 260.f ? win.dipH : 720.f;
    const float topH = winH - kComposerH > 200.f ? winH - kComposerH : 200.f;
    const float barH = self->topBox.h > 1.f ? self->topBox.h : 46.f;
    const float chatH = topH - barH > 120.f ? topH - barH : 120.f;

    // 左列是侧栏（占满整窗高度），右列再分「顶栏 + 列表」和「输入区」
    El* root = Div(cx->a)->FlexRow()->W(winW)->H(winH)->Bg(th.tokens.background);
    root->Child(Div(cx->a)->W(kSidebarW)->H(winH)->Child(Sidebar(self, cx))->ClipX());

    El* right = Div(cx->a)->Flex1()->MinW(0)->H(winH)->FlexCol();
    El* row = Div(cx->a)->FlexRow()->W(kFill)->H(topH);
    right->Child(row);

    El* main = Div(cx->a)->Flex1()->MinW(0)->H(topH)->FlexCol()->Bg(th.tokens.background);
    El* bar = TopBar(self, cx);
    bar->BoundsOut(&self->topBox);
    main->Child(bar);

    // 消息列表：滚动只覆盖这一块
    El* content = Div(cx->a)->FlexCol()->W(kFill)->PadB(14)->BoundsOut(&self->contentBox);
    if ((int)self->messages.size() > self->messageWindow) {
        content->Child(Div(cx->a)
                           ->W(kFill)
                           ->PadX(24)
                           ->PadY(2)
                           ->Child(SmallButton(cx, "load-earlier", StrL("载入更早的消息"), false,
                                               132, 24, Listen(cx, &AgentApp::OnLoadEarlier))));
    }
    if (self->messages.empty() && self->streamingText.empty()) {
        content->Child(Div(cx->a)
                           ->W(kFill)
                           ->Pad(28)
                           ->FlexCol()
                           ->Gap(6)
                           ->Child(MakeLabel(cx, StrL("dsagent"), 20, th.foreground, true))
                           ->Child(MakeLabel(cx, Str(self->cfg.model.c_str()), 12, th.mutedFg))
                           ->Child(MakeLabel(
                               cx, StrL("问点什么吧：Enter 发送，Shift + Enter 换行。"), 12,
                               th.mutedFg)));
    }
    {
        const int total = (int)self->messages.size();
        const int window = self->messageWindow;
        const int start = total > window ? total - window : 0;
        for (int i = start; i < total; ++i) {
            content->Child(MessageRow(cx, self, self->messages[(size_t)i], i));
        }
    }
    if (self->streaming) {
        Entry live;
        live.role = "assistant";
        live.text = self->streamingText.empty() ? "…" : self->streamingText;
        // 思维链跟着同一条消息走（在 DS 头像后面），只显示尾部，避免越堆越高
        if (!self->streamingThought.empty()) {
            live.streamingThought = true;
            live.thought = self->streamingThought.size() > 1200
                               ? self->streamingThought.substr(self->streamingThought.size() - 1200)
                               : self->streamingThought;
        }
        content->Child(MessageRow(cx, self, live, -1));
    }
    if (!self->lastError.empty()) {
        content->Child(Div(cx->a)
                           ->W(kFill)
                           ->PadX(24)
                           ->PadY(6)
                           ->Child(Div(cx->a)
                                       ->W(kFill)
                                       ->Pad(10)
                                       ->Radius(8)
                                       ->Border(1, th.red)
                                       ->Child(MakeLabel(cx, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(self->lastError.c_str())))),
                                                         12, th.red))));
    }

    El* body = Div(cx->a)
                   ->FlexCol()
                   ->W(kFill)
                   ->H(chatH)
                   ->ClipY()
                   ->BoundsOut(&self->viewBox)
                   ->ScrollY(self->chatScroll)
                   ->ScrollId(HashClickId(StrL("dsagent-chat")))
                   ->OnScroll(Listen(cx, &AgentApp::OnChatScroll))
                   ->Child(content);
    main->Child(body);
    row->Child(main);

    // 输入区：和上面那一行是兄弟，滚动区盖不到它
    El* bottom = Div(cx->a)->FlexRow()->W(kFill)->H(kComposerH)->Bg(th.tokens.background);
    bottom->Child(Div(cx->a)->Flex1()->MinW(0)->H(kComposerH)->Child(Composer(self, cx)));
    right->Child(bottom);
    root->Child(right);
    root->ClipX();

    // 贴底：内容变长时跟随最新
    if (self->followTail) {
        const float maxY = self->contentBox.h - self->viewBox.h;
        self->chatScroll = maxY > 0.f ? maxY : 0.f;
    }

    return root;
}

// ---------------------------------------------------------------- 事件

void AgentApp::OnToggleThought(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index) {
    if (index < 0 || index >= (int64_t)self->messages.size()) return;
    Entry& entry = self->messages[(size_t)index];
    entry.thoughtOpen = !entry.thoughtOpen;
    Notify(cx);
}

void AgentApp::OnToggleTool(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index) {
    if (index < 0 || index >= (int64_t)self->messages.size()) return;
    Entry& entry = self->messages[(size_t)index];
    if (entry.role != "tool") return;
    entry.toolOpen = !entry.toolOpen;
    Notify(cx);
}

void AgentApp::OnCopyMessage(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index) {
    if (index < 0 || index >= (int64_t)self->messages.size()) return;
    const Entry& entry = self->messages[(size_t)index];
    std::string payload = entry.text;
    if (entry.role == "tool") {
        payload = entry.toolName + " " + entry.toolArgs + "\n" + entry.toolResult;
    } else if (!entry.thought.empty()) {
        payload = "> 思考过程\n" + entry.thought + "\n\n" + entry.text;
    }
    PlatClipboardSetText(cx->win, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(payload.c_str())))));
    self->status = "已复制";
    Notify(cx);
}

// 取出消息里所有 ``` 围栏内的代码，拼成一段
std::string ExtractCodeBlocks(const std::string& md) {
    std::string out;
    size_t pos = 0;
    while (pos < md.size()) {
        const size_t fence = md.find("```", pos);
        if (fence == std::string::npos) break;
        size_t lineEnd = md.find('\n', fence);
        if (lineEnd == std::string::npos) break;
        const size_t close = md.find("```", lineEnd + 1);
        if (close == std::string::npos) break;
        std::string body = md.substr(lineEnd + 1, close - lineEnd - 1);
        while (!body.empty() && body.back() == '\n') body.pop_back();
        if (!out.empty()) out += "\n\n";
        out += body;
        pos = close + 3;
    }
    return out;
}

void AgentApp::OnCopyCode(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index) {
    if (index < 0 || index >= (int64_t)self->messages.size()) return;
    const std::string code = ExtractCodeBlocks(self->messages[(size_t)index].text);
    if (code.empty()) return;
    PlatClipboardSetText(cx->win, Str(ArenaStrGet(cx->a, ArenaStrDup(cx->a, Str(code.c_str())))));
    self->status = "已复制代码";
    Notify(cx);
}

void AgentApp::OnLoadEarlier(AgentApp* self, Ctx* cx, const ClickEvent*) {
    self->messageWindow += 12;
    Notify(cx);
}

void AgentApp::OnChatScroll(AgentApp* self, Ctx* cx, const ScrollEvent* ev) {
    if (ev == nullptr) return;
    self->chatScroll = ev->offsetY;
    const float maxY = self->contentBox.h - self->viewBox.h;
    self->followTail = self->chatScroll >= maxY - 4.f;
}

void AgentApp::OnWorkerSignal(AgentApp* self, Ctx* cx, const WorkerSignal* sig) {
    if (sig == nullptr) return;
    const int kind = sig->kind;
    const bool ok = sig->ok;
    std::string a = sig->a;
    std::string b = sig->b;
    std::string c = sig->c;
    delete sig;

    switch (kind) {
        case 0:  // 增量：正文或思维链（UI 侧用 pending 汇总）
            if (self->worker) {
                std::lock_guard<std::mutex> lock(self->worker->mu);
                // 增量已经直接带内容了，这里只做累积
                (void)lock;
            }
            self->streamingText += a;
            if (self->streaming) self->followTail = true;
            break;
        case 5:  // 思维链增量
            self->streamingThought += a;
            self->followTail = true;
            break;
        case 1: {  // 一轮助手消息完成
            if (a.empty()) {  // 这一轮只是发起工具调用，没有正文
                self->streamingText.clear();
                self->streamingThought.clear();
                break;
            }
            Entry entry;
            entry.role = "assistant";
            entry.text = a;
            entry.thought = b;
            self->messages.push_back(entry);
            self->store->Append(self->currentId, {"assistant", a, b});
            AgentApp::RefreshSessions(self);
            self->streamingText.clear();
            self->streamingThought.clear();
            break;
        }
        case 2: {  // 工具卡片：先"运行中"，结束后就地更新
            const bool isStart = c.empty();
            if (isStart) {
                Entry entry;
                entry.role = "tool";
                entry.toolName = a;
                entry.toolArgs = b;
                entry.toolResult.clear();
                entry.toolState = 0;  // 运行中
                self->messages.push_back(entry);
                break;
            }
            // 从后往前找最近一张同名、还在"运行中"的卡片
            bool updated = false;
            for (size_t i = self->messages.size(); i-- > 0;) {
                Entry& last = self->messages[i];
                if (last.role != "tool" || last.toolState != 0) {
                    if (last.role == "assistant") break;  // 已经越过这一轮
                    continue;
                }
                last.toolResult = c;
                last.toolState = ok ? 1 : 2;
                updated = true;
                break;
            }
            if (!updated) {
                Entry entry;
                entry.role = "tool";
                entry.toolName = a;
                entry.toolArgs = b;
                entry.toolResult = c;
                entry.toolState = ok ? 1 : 2;
                self->messages.push_back(entry);
            }
            break;
        }
        case 3:  // 需要确认
            self->waitingConfirm = true;
            self->confirmName = a;
            self->confirmArgs = b;
            break;
        default:  // 4：结束
            self->streaming = false;
            self->waitingConfirm = false;
            if (!ok) {
                self->lastError = a.empty() ? "请求失败" : a;
                self->status = "失败";
            } else {
                self->status = "完成";
            }
            if (self->worker) {
                self->worker->done = true;
                self->worker->ok = ok;
            }
            if (self->workerThread.joinable()) self->workerThread.join();
            if (self->worker) {
                self->lastPromptTokens = self->worker->promptTokens;
                self->lastCompletionTokens = self->worker->completionTokens;
            }
            self->worker.reset();
            self->streamingText.clear();
            self->streamingThought.clear();
            break;
    }
    Notify(cx);
}

void AgentApp::OnTick(AgentApp* self, Ctx* cx, const TickEvent*) {
    {
        static int beats = 0;
        if (++beats % 40 == 1) LogLine("tick #%d streaming=%d", beats, self->streaming ? 1 : 0);
    }
    if (self->autoSendPending && self->ready) {
        self->autoSendPending = false;
        const char* text = std::getenv("DSAGENT_AUTOSEND");
        AgentApp::StartTurn(self, text != nullptr ? text : "1+1 等于几？");
    }
    AgentApp::DrainWorker(self, cx);
    Notify(cx);
}

void AgentApp::OnInputEvent(AgentApp* self, Ctx* cx, const InputEvent* ev) {
    if (ev == nullptr) return;
    LogLine("input kind=%d shift=%d", (int)ev->kind, ev->shift ? 1 : 0);
    if (ev->kind != InputEventKind::PressEnter) return;
    if (ev->shift) return;  // Shift+Enter 交给 Textarea 换行
    AgentApp::OnSend(self, cx, nullptr);
}

void AgentApp::OnSend(AgentApp* self, Ctx* cx, const ClickEvent*) {
    LogLine("OnSend streaming=%d store=%d client=%d", self->streaming ? 1 : 0,
            self->store != nullptr ? 1 : 0, self->client != nullptr ? 1 : 0);
    if (self->streaming || self->store == nullptr) return;
    const char* text = InputCStr(&self->input);
    LogLine("OnSend text=%s", text != nullptr ? text : "(null)");
    if (text == nullptr) return;
    std::string content = text;
    // 去掉尾部空白；空输入不发
    while (!content.empty() && (content.back() == '\n' || content.back() == ' ')) content.pop_back();
    if (content.empty()) return;

    InputSetValue(&self->input, StrL(""));
    AgentApp::StartTurn(self, content);
    Notify(cx);
}

void AgentApp::OnStop(AgentApp* self, Ctx* cx, const ClickEvent*) {
    if (self->worker) self->worker->cancel.store(true, std::memory_order_relaxed);
    self->status = "已请求停止";
    Notify(cx);
}

void AgentApp::OnNewSession(AgentApp* self, Ctx* cx, const ClickEvent*) {
    self->currentId = self->store->Create();
    AgentApp::RefreshSessions(self);
    self->sidebarSelected = self->sessions.empty() ? -1 : 0;
    if (self->sidebarSelected >= 0) AgentApp::OpenSession(self, self->sidebarSelected);
    Notify(cx);
}

void AgentApp::OnSelectSession(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index) {
    if (index < 0 || index >= (int64_t)self->sessions.size()) return;
    if (self->streaming) return;  // 生成中不切会话
    self->sidebarSelected = (int)index;
    AgentApp::OpenSession(self, self->sidebarSelected);
    Notify(cx);
}

void AgentApp::OnDeleteSession(AgentApp* self, Ctx* cx, const ClickEvent*, int64_t index) {
    if (index < 0 || index >= (int64_t)self->sessions.size()) return;
    if (self->streaming) return;
    const std::string id = self->sessions[(size_t)index].id;
    self->store->Remove(id);
    if (id == self->currentId) self->messages.clear();
    AgentApp::RefreshSessions(self);
    self->sidebarSelected = self->sessions.empty() ? -1 : 0;
    if (self->sidebarSelected >= 0) AgentApp::OpenSession(self, self->sidebarSelected);
    Notify(cx);
}

void AgentApp::OnTheme(AgentApp* self, Ctx* cx, const ClickEvent*) {
    self->dark = !self->dark;
    Notify(cx);
}

// ---------------------------------------------------------------- 逻辑

void AgentApp::RefreshSessions(AgentApp* self) {
    if (!self->store) return;
    self->sessions = self->store->List();
    // 列表按更新时间重排，索引会失效；用 id 重新定位选中项
    self->sidebarSelected = -1;
    for (int i = 0; i < (int)self->sessions.size(); ++i) {
        if (self->sessions[(size_t)i].id == self->currentId) {
            self->sidebarSelected = i;
            break;
        }
    }
}

void AgentApp::OpenSession(AgentApp* self, int index) {
    if (index < 0 || index >= (int)self->sessions.size()) return;
    self->currentId = self->sessions[(size_t)index].id;
    self->messages.clear();
    for (const auto& message : self->store->Load(self->currentId)) {
        Entry entry;
        entry.role = message.role == "assistant" ? "assistant" : "user";
        entry.text = message.content;
        entry.thought = message.reasoning;
        self->messages.push_back(std::move(entry));
    }
    self->chatScroll = 0.0f;
}

void AgentApp::StartTurn(AgentApp* self, const std::string& userText) {
    LogLine("StartTurn text=%s", userText.c_str());
    self->lastError.clear();
    Entry user;
    user.role = "user";
    user.text = userText;
    self->messages.push_back(user);
    self->store->Append(self->currentId, {"user", userText});
    AgentApp::RefreshSessions(self);

    // 组装请求：system + 历史（工具轮次要把 reasoning 一起回传）
    std::vector<dsagent::ChatMessage> request;
    if (!self->cfg.systemPrompt.empty()) {
        std::string systemPrompt = self->cfg.systemPrompt;
        const dsagent::ShellInfo shell = dsagent::DetectedShell(self->cfg);
        if (shell.kind != "bash") {
            systemPrompt +=
                "\n本机没有 bash，bash 工具实际执行在 cmd.exe 里：用 cmd 语法（dir/type/copy），"
                "不要用 ls/cat/grep 这类 POSIX 命令。";
        }
        request.push_back({"system", systemPrompt});
    }
    for (const auto& entry : self->messages) {
        if (entry.role != "user" && entry.role != "assistant") continue;
        dsagent::ChatMessage m;
        m.role = entry.role;
        m.content = entry.text;
        m.reasoning = entry.thought;
        request.push_back(std::move(m));
    }

    auto worker = std::make_shared<WorkerState>();
    self->worker = worker;
    self->streamingText.clear();
    self->streamingThought.clear();
    self->streaming = true;
    self->status = "请求中…";
    self->chatScroll = 0.0f;
    self->waitingConfirm = false;

    if (self->workerThread.joinable()) self->workerThread.join();
    dsagent::LlmClient client = *self->client;
    dsagent::AgentConfig cfg = self->cfg;
    Window* win = self->winForPost;
    Listener onSignal = ListenTo(self->me, &AgentApp::OnWorkerSignal);
    const std::string toolsJson = dsagent::ToolDefinitionsJson().dump();
    const int maxSteps = cfg.maxSteps > 0 ? cfg.maxSteps : 8;

    auto post = [win, onSignal](int kind, bool ok, std::string a, std::string b = {},
                                std::string c = {}) {
        auto* sig = new WorkerSignal();
        sig->kind = kind;
        sig->ok = ok;
        sig->a = std::move(a);
        sig->b = std::move(b);
        sig->c = std::move(c);
        WindowPost(win, onSignal, sig);
    };

    self->workerThread = std::thread([worker, client, request, cfg, toolsJson, maxSteps, post]() {
        auto messages = request;
        for (int step = 0; step < maxSteps; ++step) {
            if (worker->cancel.load(std::memory_order_relaxed)) break;
            std::string content;
            std::string thought;
            {
                std::lock_guard<std::mutex> lock(worker->mu);
                worker->full.clear();
                worker->fullThought.clear();
            }
            const auto result = client.StreamChat(
                messages,
                [&content, post](const std::string& piece) {
                    content += piece;
                    post(0, true, piece);
                },
                &worker->cancel,
                [&thought, post](const std::string& piece) {
                    thought += piece;
                    post(5, true, piece);
                },
                toolsJson);
            if (!result.ok) {
                {
                    std::lock_guard<std::mutex> lock(worker->mu);
                    worker->ok = false;
                    worker->error = result.error;
                }
                post(4, false, result.error);
                return;
            }
            if (step == 0) {
                std::lock_guard<std::mutex> lock(worker->mu);
                worker->promptTokens = result.promptTokens;
                worker->completionTokens = result.completionTokens;
            }
            // 本轮的助手消息（带工具调用）
            dsagent::ChatMessage assistant;
            assistant.role = "assistant";
            assistant.content = content;
            assistant.reasoning = thought;
            assistant.toolCalls = result.toolCalls;
            messages.push_back(assistant);
            post(1, true, content, thought);

            if (result.toolCalls.empty()) {
                post(4, true, {});
                return;
            }

            for (const auto& call : result.toolCalls) {
                if (worker->cancel.load(std::memory_order_relaxed)) break;
                LogLine("tool call %s %s", call.name.c_str(), call.arguments.c_str());
                post(2, false, call.name, call.arguments, {});  // 运行中占位
                const auto toolStarted = std::chrono::steady_clock::now();
                dsagent::ToolResult toolResult;
                try {
                    toolResult = dsagent::ExecuteTool(cfg, call.name, call.arguments,
                                                      &worker->cancel);
                } catch (const std::exception& e) {
                    toolResult.ok = false;
                    toolResult.content = std::string("工具执行异常：") + e.what();
                }
                const auto toolMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - toolStarted)
                                         .count();
                const bool toolCancelled =
                    toolResult.content.find("\"cancelled\": true") != std::string::npos;
                LogLine("tool %s ok=%d len=%d %dms", call.name.c_str(), toolResult.ok ? 1 : 0,
                        (int)toolResult.content.size(), toolMs);
                post(2, toolResult.ok, call.name, call.arguments, toolResult.content);
                dsagent::ChatMessage tool;
                tool.role = "tool";
                tool.toolCallId = call.id;
                tool.content = toolResult.content;
                messages.push_back(std::move(tool));
                if (toolCancelled) {
                    LogLine("tool cancelled -> 结束本轮");
                    post(4, false, "已停止");
                    return;
                }
            }
            if (worker->cancel.load(std::memory_order_relaxed)) {
                post(4, false, "已停止");
                return;
            }
        }
        post(4, true, {});
    });
}

bool AgentApp::DrainWorker(AgentApp* self, Ctx* cx) {
    (void)self;
    (void)cx;
    return false;
}


}  // namespace

// --agent "任务"：无界面跑完整工具循环，验证 模型→工具→模型 这条链路
static int RunAgentHeadless(const std::string& prompt) {
    const std::string exeDir = dsagent::ExecutableDir();
    dsagent::AgentConfig cfg = dsagent::LoadConfig(exeDir);
    if (cfg.apiKey.empty()) {
        std::printf("没有 API key\n");
        return 2;
    }
    dsagent::LlmClient client(cfg.baseUrl, cfg.apiKey, cfg.model, cfg.timeoutSeconds, cfg.thinking,
                              cfg.reasoningEffort);
    const std::string toolsJson = dsagent::ToolDefinitionsJson().dump();

    std::vector<dsagent::ChatMessage> messages;
    if (!cfg.systemPrompt.empty()) messages.push_back({"system", cfg.systemPrompt});
    messages.push_back({"user", prompt});

    const int maxSteps = cfg.maxSteps > 0 ? cfg.maxSteps : 8;
    for (int step = 0; step < maxSteps; ++step) {
        std::string content;
        std::string thought;
        std::atomic<bool> cancel{false};
        // DSAGENT_CANCEL_MS：跑这么久后自动取消（验证"停止"链路用）
        std::thread canceller;
        if (const char* cancelMs = std::getenv("DSAGENT_CANCEL_MS")) {
            const int ms = std::atoi(cancelMs);
            if (ms > 0) {
                canceller = std::thread([&cancel, ms]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                    cancel.store(true, std::memory_order_relaxed);
                    std::printf("\n[cancel] 触发取消（%d ms）\n", ms);
                });
            }
        }
        const auto result = client.StreamChat(
            messages,
            [&content](const std::string& piece) {
                content += piece;
                std::fwrite(piece.data(), 1, piece.size(), stdout);
                std::fflush(stdout);
            },
            &cancel,
            [&thought](const std::string& piece) {
                thought += piece;
                std::fwrite("[think] ", 1, 8, stdout);
                std::fwrite(piece.data(), 1, piece.size(), stdout);
                std::fflush(stdout);
            },
            toolsJson);

        if (canceller.joinable()) canceller.join();
        if (!result.ok) {
            std::printf("\n[error] %s\n", result.error.c_str());
            if (cancel.load()) return 0;  // 主动取消不算失败
            return 2;
        }

        dsagent::ChatMessage assistant;
        assistant.role = "assistant";
        assistant.content = content;
        assistant.reasoning = thought;
        assistant.toolCalls = result.toolCalls;
        messages.push_back(assistant);

        if (result.toolCalls.empty()) {
            std::printf("\n[finish] %s tokens=%d/%d\n", result.finishReason.c_str(),
                        result.promptTokens, result.completionTokens);
            return 0;
        }

        for (const auto& call : result.toolCalls) {
            std::printf("\n[tool] %s %s\n", call.name.c_str(), call.arguments.c_str());
            dsagent::ToolResult toolResult;
            try {
                toolResult = dsagent::ExecuteTool(cfg, call.name, call.arguments, &cancel);
            } catch (const std::exception& e) {
                toolResult.ok = false;
                toolResult.content = std::string("工具执行异常：") + e.what();
            }
            std::printf("[tool %s] ok=%d\n%s\n", call.name.c_str(), toolResult.ok ? 1 : 0,
                        toolResult.content.c_str());
            dsagent::ChatMessage tool;
            tool.role = "tool";
            tool.toolCallId = call.id;
            tool.content = toolResult.content;
            messages.push_back(std::move(tool));
            if (cancel.load(std::memory_order_relaxed)) {
                std::printf("\n[停止] 工具被取消，结束本轮\n");
                return 0;
            }
        }
    }
    std::printf("\n[停止] 达到 maxSteps\n");
    return 0;
}

// --tooltest：七个工具逐个断言（读/写/改/执行/搜索/列目录都覆盖，含负例）
static int RunToolTests() {
    const std::string exeDir = dsagent::ExecutableDir();
    dsagent::AgentConfig cfg = dsagent::LoadConfig(exeDir);
    int passed = 0;
    int failed = 0;

    auto check = [&](const char* name, bool ok, const std::string& detail) {
        std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", name, detail.empty() ? "" : "  — ",
                    detail.c_str());
        if (ok) ++passed;
        else ++failed;
    };

    // 1. ls
    {
        auto r = dsagent::ExecuteTool(cfg, "ls", R"({"path":"src/agent"})");
        check("ls src/agent", r.ok && r.content.find("tools.cpp") != std::string::npos,
              r.ok ? "含 tools.cpp" : r.content);
    }
    // 2. read
    {
        auto r = dsagent::ExecuteTool(cfg, "read", R"({"path":"src/agent/tools.h","limit":5})");
        check("read tools.h limit=5",
              r.ok && r.content.find("pragma once") != std::string::npos &&
                  r.content.find("\"lines_returned\": 5") != std::string::npos,
              r.ok ? "前 5 行" : r.content);
    }
    // 3. find
    {
        auto r = dsagent::ExecuteTool(cfg, "find", R"({"pattern":"src/agent/*.cpp"})");
        check("find src/agent/*.cpp",
              r.ok && r.content.find("src/agent/tools.cpp") != std::string::npos,
              r.ok ? "命中 tools.cpp" : r.content);
    }
    // 4. grep
    {
        auto r = dsagent::ExecuteTool(
            cfg, "grep", R"({"pattern":"ToolDefinitionsJson","path":"src/agent"})");
        check("grep ToolDefinitionsJson",
              r.ok && r.content.find("\"hits\": [") != std::string::npos &&
                  r.content.find("tools.cpp") != std::string::npos,
              r.ok ? "命中 tools.cpp" : r.content);
    }
    // 5. write
    const std::string testFile = "dsagent_tooltest.txt";
    {
        auto r = dsagent::ExecuteTool(
            cfg, "write", R"({"path":"dsagent_tooltest.txt","content":"alpha\nbeta\ngamma\n"})");
        check("write dsagent_tooltest.txt", r.ok && r.content.find("\"bytes\": 17") != std::string::npos,
              r.ok ? "17 字节" : r.content);
    }
    // 6. edit（正例）
    {
        auto r = dsagent::ExecuteTool(
            cfg, "edit",
            R"({"path":"dsagent_tooltest.txt","old_string":"beta","new_string":"BETA"})");
        check("edit beta -> BETA",
              r.ok && r.content.find("\"replaced\": 1") != std::string::npos,
              r.ok ? "replaced=1" : r.content);
    }
    // 7. edit（负例：找不到 old_string 必须失败）
    {
        auto r = dsagent::ExecuteTool(
            cfg, "edit",
            R"({"path":"dsagent_tooltest.txt","old_string":"nosuchtext","new_string":"x"})");
        check("edit 不存在的 old_string 应失败", !r.ok && r.content.find("没有找到") != std::string::npos,
              r.ok ? "竟然成功了" : "按预期报错");
    }
    // 8. edit（负例：不唯一必须失败）
    {
        dsagent::ExecuteTool(cfg, "write",
                             R"({"path":"dsagent_tooltest2.txt","content":"dup\ndup\n"})");
        auto r = dsagent::ExecuteTool(
            cfg, "edit",
            R"({"path":"dsagent_tooltest2.txt","old_string":"dup","new_string":"x"})");
        check("edit 多处匹配应失败", !r.ok && r.content.find("不唯一") != std::string::npos,
              r.ok ? "竟然成功了" : "按预期报错");
        std::remove((dsagent::ExecutableDir() + "\\..\\dsagent_tooltest2.txt").c_str());
    }
    // 9. read 回读改后的文件
    {
        auto r = dsagent::ExecuteTool(cfg, "read", R"({"path":"dsagent_tooltest.txt"})");
        check("read 回读含 BETA", r.ok && r.content.find("BETA") != std::string::npos,
              r.ok ? "内容正确" : r.content);
    }
    // 10. bash 正例（多条命令输出都要在）
    {
        auto r = dsagent::ExecuteTool(cfg, "bash", R"({"command":"echo a && echo b"})");
        {
        const bool ok = r.ok && r.content.find("\"exit_code\": 0") != std::string::npos &&
                        r.content.find("a") != std::string::npos &&
                        r.content.find("b") != std::string::npos;
        std::string detail = r.content;
        for (char& c : detail) {
            if (c == '\n') c = ' ';
        }
        check("bash echo a && echo b", ok, detail.substr(0, 300));
    }
    }
    // 11. bash 负例（中文错误信息要能读，退出码非 0）
    {
        auto r = dsagent::ExecuteTool(cfg, "bash", R"({"command":"dir z:\\definitely_not_here"})");
        {
        std::string detail = r.content;
        for (char& c : detail) {
            if (c == '\n') c = ' ';
        }
        check("bash 失败命令退出码非 0", r.ok && r.content.find("\"exit_code\": 0") == std::string::npos,
              detail.substr(0, 300));
    }
    }
    // 12. bash cwd
    {
        auto r = dsagent::ExecuteTool(cfg, "bash",
                                      R"({"command":"pwd 2>/dev/null || cd","cwd":"src/agent"})");
        check("bash cwd=src/agent", r.ok && r.content.find("agent") != std::string::npos,
              r.ok ? "cwd 生效" : r.content);
    }

    std::remove((exeDir + "\\..\\" + testFile).c_str());
    std::printf("\n== %d passed, %d failed ==\n", passed, failed);
    return failed == 0 ? 0 : 1;
}

int GpuiMain(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--tooltest") return RunToolTests();
        if (std::string(argv[i]) == "--agent") {
            return RunAgentHeadless((i + 1 < argc) ? argv[i + 1] : "列出当前目录");
        }
    }

    // --smoke "问题"：不建窗口，直接跑一轮流式请求，把增量打到 stdout。
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) != "--smoke") continue;
        const std::string prompt = (i + 1 < argc) ? argv[i + 1] : "你好";
        const std::string exeDir = dsagent::ExecutableDir();
        const dsagent::AgentConfig cfg = dsagent::LoadConfig(exeDir);
        std::printf("model=%s base=%s key=%s\n", cfg.model.c_str(), cfg.baseUrl.c_str(),
                    cfg.apiKeySource.c_str());
        dsagent::LlmClient client(cfg.baseUrl, cfg.apiKey, cfg.model, cfg.timeoutSeconds,
                                  cfg.thinking, cfg.reasoningEffort);
        std::vector<dsagent::ChatMessage> messages;
        if (!cfg.systemPrompt.empty()) messages.push_back({"system", cfg.systemPrompt});
        messages.push_back({"user", prompt});
        std::atomic<bool> cancel{false};
        const auto result = client.StreamChat(
            messages,
            [](const std::string& piece) {
                std::fwrite(piece.data(), 1, piece.size(), stdout);
                std::fflush(stdout);
            },
            &cancel,
            [](const std::string& piece) {
                std::fwrite("[think] ", 1, 8, stdout);
                std::fwrite(piece.data(), 1, piece.size(), stdout);
                std::fflush(stdout);
            });
        std::printf("\n--- ok=%d error=%s finish=%s tokens=%d/%d\n", result.ok ? 1 : 0,
                    result.error.c_str(), result.finishReason.c_str(), result.promptTokens,
                    result.completionTokens);
        return result.ok ? 0 : 2;
    }

    App* app = AppNew();
    if (app == nullptr) return 1;
    component::Init(app);
    ThemeSet(app, ThemeMode::Dark);

    Entity<AgentApp> view = EntityNew<AgentApp>(app);
    if (AgentApp* self = view.Get(app)) {
        self->me = view;  // 工作线程回投信号要用
    }
    AgentApp* self = view.Get(app);
    if (self == nullptr) {
        AppFree(app);
        return 1;
    }

    const std::string exeDir = dsagent::ExecutableDir();
    self->cfg = dsagent::LoadConfig(exeDir);
    self->client = std::make_unique<dsagent::LlmClient>(
        self->cfg.baseUrl, self->cfg.apiKey, self->cfg.model, self->cfg.timeoutSeconds,
        self->cfg.thinking, self->cfg.reasoningEffort);
    self->store = std::make_unique<dsagent::SessionStore>(
        std::filesystem::path(exeDir) / "dsagent" / "sessions");

    Window* win = WindowOpenView(app, StrL("dsagent"), 1200, 720, view.id, WinOpts{});
    (void)win;
    AppRun(app);
    AppFree(app);
    return 0;
}

// gpui 合并版的入口桩
void base::log(base::Str s) {
    if (!s.s || len(s) <= 0) {
        OutputDebugStringA("\n");
        return;
    }
    OutputDebugStringA(s.s);
    if (s.s[len(s) - 1] != '\n') OutputDebugStringA("\n");
}

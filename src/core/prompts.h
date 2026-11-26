#pragma once
// 内置提示词的唯一来源：摘要、临时问答、MCP 使用说明与 Copilot 指令块。
// 这里只放纯文本拼装，不依赖 Qt、SQLite 或网络；文案变更必须有金样守护。
#include <cstddef>
#include <string>

namespace ah::prompts {

struct PromptPair {
    std::string system;
    std::string user;
};

struct DigestPromptInput {
    std::string windowStart;   // UTC ISO-8601
    std::string windowEnd;     // UTC ISO-8601
    std::string auditLines;    // 已在调用侧按旧→新渲染并安全截断
    std::string messageLines;
    std::string errorLines;
    std::string agentLines;
    std::string languageId;    // auto 或界面语言 ID；未知值按 auto 处理
    bool truncated = false;
};

PromptPair digestPrompt(const DigestPromptInput& input);
std::string digestTitle(const std::string& languageId);
std::string askSystem();
std::string mcpInstructions();
std::string copilotInstructions(int port);
bool isSupportedDigestLanguage(const std::string& languageId);

}  // namespace ah::prompts

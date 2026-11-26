#pragma once
// 平台各域的结构化数据类型，core / http / gui 共用。
#include <cstdint>
#include <string>
#include <vector>

#include "core/version.h"  // CMake 生成：MIDERHIVE_VERSION 等

namespace ah {

struct AgentInfo {
    std::string name;
    std::string role;           // member | zcode
    std::string status;         // online | offline（由心跳时间推断）
    bool disabled = false;      // v4 接入开关：true = 平台侧拒接该身份的蜂巢调用
    std::string current_task;
    std::string last_seen_at;
    std::string created_at;
};

struct KnowledgeEntry {
    int64_t id = 0;
    std::string uuid;
    std::string title;
    std::string content;
    std::string tags_json;      // 原始 JSON 数组
    std::string category;
    std::string author;
    int version = 1;
    std::string embedding_provider;
    std::string created_at;
    std::vector<std::string> tags;
};

struct KnowledgeHit {
    KnowledgeEntry entry;
    double score = 0.0;         // 语义距离（越小越相似）
};

// 语义关联图谱快照（Obsidian 式视图的数据面）：节点 = 最新知识条目，
// 边 = 向量 kNN 相似（similarity = 1/(1+distance)，越大越相关）
struct KnowledgeGraphNode {
    std::string uuid;
    std::string title;
    std::string category;
    std::string author;
    std::string created_at;
    std::vector<std::string> tags;
    int64_t degree = 0;         // 关联边数（节点大小/排序依据）
};

struct KnowledgeGraphEdge {
    std::string a_uuid;         // 字典序较小者
    std::string b_uuid;
    double similarity = 0.0;
};

struct KnowledgeGraph {
    std::vector<KnowledgeGraphNode> nodes;
    std::vector<KnowledgeGraphEdge> edges;
};

struct SkillInfo {
    std::string name;
    std::string display_name;
    std::string description;
    std::string category;
    std::string owner_agent;
    std::string param_schema;   // JSON Schema
    int version = 1;
    std::string status;         // active | deprecated
    std::string created_at;
    std::string updated_at;
};

struct SkillInvocation {
    int64_t id = 0;
    std::string skill_name;
    std::string caller_agent;
    std::string params;
    std::string result_summary;
    std::string status;
    int64_t duration_ms = 0;
    std::string reference_id;   // 协作上下文追溯：发起本次调用的消息/任务/错误 uuid（弱关联，可空）
    std::string created_at;
};

struct MemoryEntry {
    std::string section;        // project | preference | work_style | decision | environment
    std::string key;
    std::string value;
    std::string author;
    int version = 1;
    std::string created_at;
};

struct Message {
    int64_t id = 0;
    std::string uuid;
    std::string kind;           // note | question | task
    std::string sender;
    std::string recipient;      // 空 = 广播
    std::string subject;
    std::string body;
    std::string status;         // unread|read ; task: pending|accepted|done|declined
    std::string parent_uuid;
    std::string created_at;
};

struct ErrorReport {
    int64_t id = 0;
    std::string uuid;
    std::string reporter;
    std::string severity;       // info | warning | error | critical
    std::string source;
    std::string title;
    std::string detail;
    std::string stack_trace;
    std::string status;         // open | investigating | resolved
    std::string resolution_notes;
    std::string resolved_by;
    std::string created_at;
    std::string resolved_at;
};

struct AuditRecord {
    int64_t id = 0;
    std::string actor;
    std::string action;
    std::string target;
    std::string detail;         // JSON
    std::string created_at;
};

struct UsageSummary {
    std::string week_start;
    std::string budget_mode;    // tokens | requests（预算分子分母随它切换）
    int64_t budget = 0;         // mode=tokens 时的分母（周 Token 预算）
    int64_t request_budget = 0; // mode=requests 时的分母（周调用次数预算）
    int64_t total_tokens = 0;
    // v3 豁免口径：total_tokens 含平台自营豁免调用（临时问答），预算分子与
    // 三级告警按 budgeted_tokens（= 总量 - 豁免量）算；consumers 用 budgeted
    // 判断预算，用 total 看真实总消耗
    int64_t exempt_tokens = 0;
    int64_t budgeted_tokens = 0;
    // v4+ 请求数口径：周调用次数（每条 token_usage 行 = 1 次），豁免同口径排除
    int64_t calls = 0;
    int64_t exempt_calls = 0;
    int64_t budgeted_calls = 0;
    int64_t total_in = 0;
    int64_t total_out = 0;
    std::vector<std::pair<std::string, int64_t>> per_agent;  // name, tokens
    std::string alert_level;    // none | warn | critical | over（随 budget_mode 切换口径）
};

// 预算配置三元组（mode + 两套分母）：GET/PUT /api/usage/budget 与
// usageSetBudgetConfig 的载体——读/写都整体搬运，避免三键各自漂移
struct UsageBudgetConfig {
    std::string mode;           // tokens | requests
    int64_t token_budget = 0;   // mode=tokens 时的分母
    int64_t request_budget = 0; // mode=requests 时的分母
};

// 摘要沉淀调度状态（settings 五键的聚合读）：GUI 自动摘要行与调度器共用
struct DigestSchedule {
    bool enabled = false;        // digest_enabled
    int64_t interval_hours = 24; // digest_interval_hours
    std::string last_run_at;     // digest_last_run_at（成功才推进的水位）
    std::string last_status;     // digest_last_status（JSON 统计/跳过原因）
    // digest_last_attempt_at：最近一次"走到了调模型那一步"的尝试（预算跳过也算）。
    // 调度器按它退避一个完整间隔。与水位分开记：水位只在成功时推进，拿它当退避
    // 基准的话，失败的一轮之后仍然到期，会变成每个 tick 重试一次。
    std::string last_attempt_at;
};

// 连续这么多轮摘要失败后暂停，直到重启或配置被修改（见 Platform::digestSuspended）
constexpr int kDigestFailuresBeforeSuspend = 3;

struct UsageDailyPoint {
    std::string day;            // UTC 日期 YYYY-MM-DD
    int64_t tokens = 0;
};

struct UsageModelRow {
    std::string model;
    int64_t tokens = 0;
};

// 用量分析的多维切片（时间窗 + 可选 agent/model 筛选）下的聚合行
struct UsageAgentRow {
    std::string agent;
    int64_t in = 0;
    int64_t out = 0;
    int64_t tokens = 0;
    int64_t calls = 0;
};

struct UsageModelStat {
    std::string model;
    int64_t tokens = 0;
    int64_t calls = 0;
};

// 一次筛选（最近 N 天 + 可选 agent/model）下的完整用量视图：
// 同一套 WHERE 聚合出合计、按 Agent、按模型与逐日序列，保证四者口径一致
struct UsageBreakdown {
    int64_t total_in = 0;
    int64_t total_out = 0;
    int64_t total_tokens = 0;
    int64_t calls = 0;
    std::vector<UsageAgentRow> per_agent;
    std::vector<UsageModelStat> per_model;
    std::vector<UsageDailyPoint> daily;
};

enum class SearchMode { Keyword, Semantic };

constexpr const char* kDefaultRole = "member";
constexpr const char* kManagerName = "zcode";
// 摘要条目的固定标签（digestRunOnce 写入）：知识库默认视图按它降权（KnowledgeService），
// 保留期清理按它圈定删除范围（Platform::digestPruneLocked）
constexpr const char* kDigestTag = "digest";
// 版本号来自 CMake 生成的 version.h（单一来源，界面/健康检查/安装包共用）
constexpr const char* kPlatformVersion = MIDERHIVE_VERSION;

// 健康自检快照（防呆）：工作台总览页健康横幅与 GET /api/diagnostics 共用同一份口径。
// 所有字段只做"只读探测"，不改变任何状态。
struct Diagnostics {
    bool home_writable = false;              // 数据目录可写
    bool db_ok = false;                      // 数据库可读且核心表存在
    bool agents_json_readable = false;       // 明文密钥缓存可读
    bool http_running = false;               // 本机 HTTP 服务在跑
    // 恢复备份失败后置位：库连接已关闭、内存状态不可信，**必须重启程序**。
    // 这是一个"硬失败"信号——不是提示，而是"现在所有读写都不会生效"。
    bool store_unusable = false;
    int port = 0;                            // 计划/实际端口
    std::string home_dir;                    // 数据目录（展示用）
    std::vector<std::string> keyfile_missing;  // 已注册但明文密钥条目缺失的 Agent（修复=轮换密钥）
};

}  // namespace ah

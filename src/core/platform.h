#pragma once
// Platform：平台门面。Qt 工作台（进程内直调）与 HTTP API 层共用同一实例，
// 内部以互斥锁串行化，保证 SQLite 与各服务线程安全。
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/db/database.h"
#include "core/embed/embedder.h"
#include "core/llm/llm_client.h"
#include "core/services/agent_service.h"
#include "core/services/audit_service.h"
#include "core/services/error_service.h"
#include "core/services/knowledge_service.h"
#include "core/services/memory_service.h"
#include "core/services/message_service.h"
#include "core/services/skill_service.h"
#include "core/services/usage_service.h"
#include "core/types.h"

namespace ah {

class HttpServer;

// 数据目录：环境变量 MIDERHIVE_HOME 优先（兼容 AGENTHIVE_HOME / ZCODE_PLATFORM_HOME），
// 否则 %USERPROFILE%\.miderhive
std::string defaultHomeDir();

class Platform {
public:
    explicit Platform(std::string homeDir);
    ~Platform();
    Platform(const Platform&) = delete;
    Platform& operator=(const Platform&) = delete;

    const std::string& homeDir() const { return home_dir_; }
    bool bootstrap(std::string& err);
    void shutdown();

    // ---- 认证（仅比对哈希，密钥明文只存于运行期生成的配置文件）----
    bool authenticate(const std::string& agent, const std::string& apiKey) const;
    bool authenticateMaster(const std::string& masterKey) const;
    bool registerAgent(const std::string& masterKey, const std::string& name, const std::string& role,
                       std::string& outApiKey, std::string& err);
    bool isManager(const std::string& name) const;
    // 接入开关（v4）：非空 = 该身份的蜂巢调用应被拒（人话原因，随 403 下发）。
    // 豁免：管理者 zcode 与 ZCode 工具默认身份 zcode-agent（自定义名的 ZCode
    // 工具请用逐 Agent 开关豁免）。
    std::string agentAccessDenied(const std::string& name) const;
    // 禁用/启用单个身份（可逆开关：密钥与工具配置原样不动，重新启用即恢复）。
    // 管理者不可被禁用。照 agentRemove 的管理者校验 + 同事务审计纪律。
    bool agentSetDisabled(const std::string& actor, const std::string& name, bool disabled,
                          std::string& err);
    // 全局接入总闸：关闭后除豁免名单外的所有身份立即拒接。actor 允许 user 或
    // 管理者（budget.set 先例）。
    bool setAgentsGateClosed(const std::string& actor, bool closed, std::string& err);
    bool agentsGateClosed() const;
    // 保留身份（user/zcode/system/master）：在鉴权里是特权主体，禁止注册占用
    static bool isReservedName(const std::string& name);

    // ---- Agent ----
    void heartbeat(const std::string& name, const std::string& currentTask);
    bool listAgents(std::vector<AgentInfo>& out, std::string& err);
    // 管理性移除（仅管理者；管理者自身不可删）；密钥随之失效，记入审计
    bool agentRemove(const std::string& actor, const std::string& name, std::string& err);
    // 重新生成某 Agent 的 API Key（管理者权限）。数据库只存加盐哈希，明文不可恢复，
    // 因此密钥丢失/泄露时这是唯一恢复与轮换途径；新明文同时写入 config/agents.json 并返回一次。
    bool agentRotateKey(const std::string& actor, const std::string& name, std::string& outApiKey,
                        std::string& err);
    // 一键接入：为给定名称签发可用凭据并返回明文密钥（幂等）。
    // 不存在则注册（member 角色），已存在则轮换（库里只有哈希，明文不可恢复）；
    // 保留名照常拒绝。供 GUI 接入向导在进程内以管理者身份调用。
    bool agentProvision(const std::string& actor, const std::string& name, std::string& outApiKey,
                        std::string& err);

    // ---- 知识库 ----
    bool knowledgeCreate(const std::string& author, const std::string& title,
                         const std::string& content, const std::vector<std::string>& tags,
                         const std::string& category, const std::vector<float>& embedding,
                         const std::string& embeddingProvider, KnowledgeEntry& out, std::string& err);
    bool knowledgeList(int limit, const std::string& tagFilter, std::vector<KnowledgeEntry>& out,
                       std::string& err);
    bool knowledgeLatest(const std::string& uuid, KnowledgeEntry& out, std::string& err);
    bool knowledgeVersions(const std::string& uuid, std::vector<KnowledgeEntry>& out, std::string& err);
    bool knowledgeAddVersion(const std::string& author, const std::string& uuid,
                             const std::string& newTitle, const std::string& newContent,
                             const std::vector<float>& embedding, const std::string& embeddingProvider,
                             KnowledgeEntry& out, std::string& err);
    bool knowledgeSearch(const std::string& query, SearchMode mode, int limit,
                         const std::string& tagFilter, std::vector<KnowledgeHit>& out,
                         std::string& err);
    // 语义关联图谱快照（Obsidian 式视图数据面）：最新 maxNodes 条为节点，
    // 每条 kNN top-(k+1) 相似边（similarity = 1/(1+distance)）。空库返回空图。
    bool knowledgeGraphSnapshot(size_t maxNodes, int kPerNode, KnowledgeGraph& out,
                                std::string& err);
    // 语义检索（Agent 自带模型向量）：queryVec 的维度决定在哪个分表里检索，
    // 需与写入该条目时的维度一致。不走内置嵌入器。
    bool knowledgeSearchSemantic(const std::vector<float>& queryVec, int limit,
                                 const std::string& tagFilter, std::vector<KnowledgeHit>& out,
                                 std::string& err);
    // 管理性硬删除（仅管理者/主密钥），连同全部版本与向量；记入审计
    bool knowledgeRemove(const std::string& actor, const std::string& uuid, std::string& err);

    // ---- 技能库 ----
    bool skillRegister(const std::string& author, const std::string& name,
                       const std::string& displayName, const std::string& description,
                       const std::string& category, const std::string& paramSchema, SkillInfo& out,
                       std::string& err);
    bool skillList(const std::string& categoryFilter, const std::string& ownerFilter,
                   std::vector<SkillInfo>& out, std::string& err);
    bool skillGet(const std::string& name, SkillInfo& out, std::string& err);
    // 先注册后调用；记录调用 + Token + 审计（同一事务）。referenceId 为可选的
    // 协作上下文追溯（发起调用的消息/任务/错误 uuid），随调用记录一并落库。
    bool skillInvoke(const std::string& caller, const std::string& skillName,
                     const std::string& paramsJson, const std::string& resultSummary,
                     const std::string& status, int64_t durationMs, int64_t tokensIn,
                     int64_t tokensOut, const std::string& referenceId, std::string& err);
    bool skillInvocations(const std::string& skillName, int limit,
                          std::vector<SkillInvocation>& out, std::string& err);

    // ---- 用户记忆 ----
    bool memoryList(const std::string& section, std::vector<MemoryEntry>& out, std::string& err);
    bool memorySet(const std::string& author, const std::string& section, const std::string& key,
                   const std::string& value, int baseVersion, MemoryEntry& out, std::string& err);
    bool memoryHistory(const std::string& section, const std::string& key,
                       std::vector<MemoryEntry>& out, std::string& err);
    // 管理性删除某条记忆的全部版本；记入审计
    bool memoryRemove(const std::string& actor, const std::string& section,
                      const std::string& key, std::string& err);

    // ---- 消息 ----
    bool messageSend(const std::string& kind, const std::string& sender,
                     const std::string& recipient, const std::string& subject,
                     const std::string& body, Message& out, std::string& err);
    // viewer 非空时按可见性收敛：只返回广播 + 发给 viewer + viewer 自己发出的消息
    // （viewer 为空 = 进程内 GUI/管理视角，可见全部）。此前 HTTP 层不传任何约束，
    // 任意 Agent 都能读到别人的点对点消息。
    bool messageList(const std::string& recipientFilter, const std::string& kindFilter,
                     const std::string& statusFilter, const std::string& sinceIso, int limit,
                     std::vector<Message>& out, std::string& err, const std::string& viewer = {});
    bool messageGet(const std::string& uuid, Message& out, std::string& err);
    bool messageReply(const std::string& sender, const std::string& parentUuid,
                      const std::string& body, Message& out, std::string& err);
    bool messageSetStatus(const std::string& actor, const std::string& uuid,
                          const std::string& newStatus, Message& out, std::string& err);

    // ---- 错误日志 ----
    bool errorReport(const std::string& reporter, const std::string& severity,
                     const std::string& source, const std::string& title, const std::string& detail,
                     const std::string& stackTrace, ErrorReport& out, std::string& err);
    bool errorList(const std::string& statusFilter, const std::string& severityFilter, int limit,
                   std::vector<ErrorReport>& out, std::string& err);
    bool errorResolve(const std::string& actor, const std::string& uuid, const std::string& notes,
                      ErrorReport& out, std::string& err);

    // ---- Token 用量 ----
    // 纯观测：对 Agent 上报只统计与分级告警，不因超预算拒绝调用（口径随
    // budget_mode 切换；平台自营摘要沉淀是唯一受预算闸门约束的调用方）
    bool usageReport(const std::string& agent, int64_t tokensIn, int64_t tokensOut,
                     const std::string& callType, const std::string& model,
                     const std::string& referenceId, const std::string& idempotencyKey,
                     bool& duplicate, std::string& err);
    bool usageSummary(UsageSummary& out, std::string& err);
    bool usageDaily(int days, std::vector<UsageDailyPoint>& out, std::string& err);
    bool usageByModel(std::vector<UsageModelRow>& out, std::string& err);
    bool usageBreakdown(int days, const std::string& agent, const std::string& model,
                        UsageBreakdown& out, std::string& err);
    int64_t usageBudget(std::string& err);
    bool usageSetBudget(const std::string& actor, int64_t budget, std::string& err);
    // 预算配置三键整体读写（mode + token 预算 + 请求数预算）：避免三键各自
    // 漂移；写侧权限与审计照 usageSetBudget（detail 记三字段）
    bool usageBudgetConfig(UsageBudgetConfig& out, std::string& err);
    bool usageSetBudgetConfig(const std::string& actor, const std::string& mode,
                              int64_t tokenBudget, int64_t requestBudget, std::string& err);

    // ---- LLM 接入（平台自营调用；P1：临时问答，预算豁免通道）----
    // 配置存 <home>/config/llm.json（密钥明文仅存本机，同 agents.json 纪律）；
    // MIDERHIVE_LLM_KEY 环境变量在 ask 时覆盖密钥（CI/无头场景可不落盘）。
    // configured=false 表示尚未配置（不是错误）；文件损坏/不可读返回 false
    // 且 out 保持调用方原值不动（失败不清调用方的配置副本）。
    bool llmConfigGet(ah::llm::LlmConfig& out, bool& configured, std::string& err);
    // 保存配置并审计 llm.config_set（detail 绝不含密钥）；损坏的旧文件拒写不覆盖
    bool llmConfigSet(const std::string& actor, const ah::llm::LlmConfig& cfg, std::string& err);
    // 临时问答两段式（替代原 llmAsk 一把梭——客户端所有权交给调用方后，
    // GUI 才能跨线程安全地 cancel，不存在"回调指向已析构客户端"的竞态）：
    //   1) llmAskOpen：读配置（env 覆盖密钥）→ 构造客户端。不发起网络请求；
    //      maxTokensOverride > 0 时覆盖配置的 maxTokens（必须在构造**前**生效——
    //      客户端构造时按值拷贝 cfg，事后改局部副本是死代码）。返回 nullptr 时
    //      err 说明原因（未配置/store 不可用）。调用方持有客户端（建议
    //      shared_ptr），可随时 cancel() 硬中止阻塞读。
    //   2) complete 由调用方驱动（流式 onDelta 自定）；err 先自行清空
    //      （stale-err 纪律）。
    //   3) llmAskRecord：收尾豁免记账（source=llm-ask，agent="user"）+ 审计
    //      llm.ask（最后一条 user 消息截断入 detail，绝无密钥）。返回 false =
    //      记账失败（err 带原因；调用方已有回复时把 err 当警告展示即可）。
    std::unique_ptr<ah::llm::LlmClient> llmAskOpen(ah::llm::LlmConfig& outCfg, std::string& err,
                                                   int maxTokensOverride = 0);
    bool llmAskRecord(const std::vector<ah::llm::LlmMessage>& history,
                      const ah::llm::LlmConfig& cfg, const ah::llm::LlmReply& reply,
                      std::string& err);
    // 测试注入口：替换客户端构造（默认 makeClient + WinHTTP 传输）
    void setLlmClientFactory(
        std::function<std::unique_ptr<ah::llm::LlmClient>(const ah::llm::LlmConfig&)> f);

    // ---- 操作日志 ----
    // viewer 非空 = HTTP 侧普通 Agent：只能看到自己作为主体的行（可见性收敛）；
    // viewer 为空 = 进程内 GUI/管理视角，看全量
    bool auditList(const std::string& actorFilter, const std::string& actionFilter,
                   const std::string& sinceIso, int limit, std::vector<AuditRecord>& out,
                   std::string& err, const std::string& viewer = {});

    // ---- 摘要沉淀（P2：平台自营 LLM 调用，受预算闸门约束）----
    // 调度状态读/写：enabled + interval 供 GUI 自动摘要行与调度判断；
    // last_run_at 是"摘要成功落库才推进"的水位（同时是取料 since），last_status
    // 供展示，last_attempt_at 是调度器的退避基准（见 DigestSchedule）。读失败返回
    // false（不按默认值兜底：默认值里的"从未运行"会让调度器提前判定到期），
    // out 被清空、调用方保留上一次的界面状态。
    bool digestSchedule(DigestSchedule& out, std::string& err) const;
    bool digestSetSchedule(const std::string& actor, bool enabled, int64_t intervalHours,
                           std::string& err);
    // 暂停态：连续 kDigestFailuresBeforeSuspend 轮失败，或某一轮摘要已保存但水位
    // 写不进去。继续跑只会把同一批活动反复摘要、反复花钱——失败的那次调用在
    // 服务商那边照样计费，本地却拿不到 usage 无从记账，预算闸门对它是盲的。
    // 暂停后调度器不再触发，手动触发得到明确报错。解除：进程重启，或任何一次
    // 成功的 digestSetSchedule / llmConfigSet（配置变了，重新给一轮尝试机会）。
    bool setDigestLanguage(const std::string& languageId, std::string& err);
    bool digestSuspended() const;
    std::string digestSuspendReason() const;  // 未暂停时为空
    // 跑一轮摘要沉淀：预算闸门（mode 口径超预算 → skip 不调 LLM）→ 取料
    // （audit/messages 自水位起，errors 客户端过滤）→ 预算余量闸 → 落尝试戳
    // → LLM 摘要（不持锁）→ 记账 source=llm-digest（计入预算）→ 写知识条目
    // （tag=digest）→ 推进水位。
    // 手动触发不受 digest_enabled 与间隔限制（调度器自行判断），但同样受暂停态
    // 约束。cancelOut 可空；非空时被赋一个只在本调用返回前有效的取消句柄——
    // 调用方只能在调用进行中（另一线程）使用它，不得在调用返回后保存或调用。
    // 返回与 statsJson：
    //   true  + {"skipped_reason": "budget exhausted" | "budget headroom" |
    //                                     "no activity"}              未调用模型
    //   true  + {"generated": true, ...}   摘要已保存、水位已推进
    //         （err 此时可能带警告：记账或状态写入失败——结果有效但必须让调用方看见）
    //   false + {"generated": false, "error": ...}   生成了但没能保存，水位未推进
    //   false + {"generated": true, "watermark_advanced": false}  已保存但水位写失败
    //   false + {"error": ...}            未生成（模型调用失败），水位未推进
    //   false + 无 stats                   预算读失败/取料失败/已暂停，水位未推进
    // statsJson 里的 activity_truncated=true 表示有较早的活动超出了单轮上限、未纳入本轮。
// 摘要写库成功后顺带按保留期清理过时效的旧摘要（digestPruneLocked；清理失败
//     只在本调用 err 里追加警告，不改变"摘要已保存"的结果）。
    bool digestRunOnce(const std::string& actor, std::string& statsJson, std::string& err,
                       std::function<void()>* cancelOut = nullptr);

    // ---- 运维：维护 / 备份恢复 ----
    // 审计轮转（30 天或 10 万条）+ 已解决错误归档清理；有删除时 VACUUM。
    // 返回统计 JSON（deleted_audit/deleted_errors/vacuumed）。
    bool maintenanceRun(const std::string& actor, std::string& statsJson, std::string& err);
    // 备份：VACUUM INTO 到 home/backup/platform-<时间戳>.db（WAL 一致性快照）
    bool backupCreate(std::string& outPath, std::string& err);
    bool backupList(std::vector<std::string>& out, std::string& err);
    // 恢复：name 为 backupList 中的文件名（拒绝路径分隔符）；恢复后重开数据库
    bool backupRestore(const std::string& name, std::string& err);

    // ---- HTTP 服务（仅绑定 127.0.0.1）----
    bool startHttpServer(int port, std::string& err);
    void stopHttpServer();
    int httpPort() const;
    bool httpRunning() const;

    // ---- 测试故障注入（harness/测试独享；正式代码零影响）----
    // 注入后对应服务的读操作返回失败，用于 UI harness 的"读失败态"场景。
    // 默认关闭；setFaultInjector 清空即解除。线程安全（原子读，设置侧持锁）。
    enum class Fault : int { None = 0, UsageSummary, UsageBreakdown, AuditList, MessageList,
                             ErrorList, KnowledgeList, AgentList, SkillList };
    void setFaultInjector(Fault f);  // f == None 解除
    bool faultActive(Fault f) const;

    // ---- 健康自检（防呆）：总览页健康横幅与 GET /api/diagnostics 共用 ----
    // 只读探测：数据目录可写、数据库可读且核心表存在、agents.json 可读、
    // HTTP 服务状态、已注册但明文密钥缺失的 Agent 清单。不改变任何状态。
    Diagnostics diagnostics();

    // ---- 可用性（恢复失败后的硬失败状态）----
    // 恢复备份时若"库已关、重开失败"（磁盘满/权限/文件被占），继续跑下去只会让
    // 每一个操作都静默失败。此时把平台标记为不可用：HTTP 侧统一 503，界面显示
    // "必须重启"，而不是让用户对着一堆空面板猜原因。
    bool isUsable() const;

    // ---- 向量工具 ----
    std::vector<float> embedText(const std::string& text);
    int embeddingDim() const;

private:
    // 库初始化（bootstrap 与 backupRestore 共用同一套）：版本门 → schema → 迁移 →
    // vec/FTS 初始化 → 默认设置。**恢复路径必须复用**，否则恢复出来的库不会重新
    // 打上 user_version，那道"拒绝更新版本库"的门在恢复路径上就是空的。
    // 调用方须持有 mutex_ 且 db_ 已 open。
    bool initStoreLocked(std::string& err);
    // 不可用状态下的统一拒绝；可用时返回 false（表示"没被拦住"）
    bool refuseIfUnusable(std::string& err) const;
    bool persistAgentKey(const std::string& name, const std::string& apiKey, std::string& err);
    // 提交前执行的审计步骤：服务层的 InTxStep 会把它传进事务里，使
    // "业务写入 + 审计留痕"成为同一个原子动作（SQLite 无嵌套事务，见 platform.cpp）
    bool auditStep(const std::string& actor, const std::string& action, const std::string& target,
                   const std::string& detailJson, std::string& err);
    std::vector<float> resolveEmbedding(const std::string& content,
                                        const std::vector<float>* provided, bool& isProvided);
    // 维度↔provider 绑定校验（同维度共用 vec 表，不同模型会互相污染）；
    // 调用方须持有 mutex_
    // created 出参：本次是否新登记了维度绑定（调用方写入失败时据此清孤儿占位）
    bool bindEmbeddingProvider(size_t dim, const std::string& provider, std::string& err,
                               bool* created = nullptr);
    // llmConfigGet 的持锁变体（llmAsk 在已持锁路径上复用）
    bool llmConfigGetLocked(ah::llm::LlmConfig& out, bool& configured, std::string& err);
    // 摘要执行体：digestRunOnce 公开入口统一兜住意外异常（须持无锁调用）
    bool digestRunOnceImpl(const std::string& actor, std::string& statsJson, std::string& err,
                           std::function<void()>* cancelOut);
    // settings 表单键 upsert（须持 mutex_）
    bool setSettingLocked(const std::string& key, const std::string& value, std::string& err);
    // 接入拒接原因（须持锁）：空 = 放行；否则为随 403 下发的人话
    std::string accessDeniedReasonLocked(const std::string& name) const;
    // 总闸读（须持锁）：settings key agents_gate_closed == '1' 视为关闭
    bool gateClosedLocked() const;

    std::string home_dir_;
    Database db_;
    std::unique_ptr<Embedder> embedder_;
    AgentService agents_;
    KnowledgeService knowledge_;
    SkillService skills_;
    MemoryService memory_;
    MessageService messages_;
    ErrorService errors_;
    UsageService usage_;
    AuditService audit_;
    std::unique_ptr<HttpServer> http_;
    std::string master_key_hash_;
    bool bootstrapped_ = false;
    bool usable_ = true;  // 恢复备份失败后置 false：必须重启（见 isUsable）
    std::atomic<int> faultMask_{0};  // 故障注入位掩码（harness/测试独享；见 setFaultInjector）
    // LLM 客户端工厂（测试注入 Fake；空 = 默认 makeClient）
    std::function<std::unique_ptr<ah::llm::LlmClient>(const ah::llm::LlmConfig&)>
        llmClientFactory_;
    // digest 重入闸：GUI 调度器/手动按钮/HTTP 端点三路并发统一闸
    std::atomic<bool> digestInFlight_{false};
    // 摘要暂停态、原因与连续失败计数（均由 mutex_ 保护；见 digestSuspended）
    bool digestSuspended_ = false;
    std::string digestSuspendReason_;
    int digestFailures_ = 0;
    void clearDigestSuspensionLocked();
    // 摘要保留期清理（须持 mutex_）：删除超出保留窗口（天数 + 条数双闸）的
    // digest 条目——向量与正文同事务删除，审计 digest.prune 与删除同生共死
    // （knowledge.remove 纪律）。digestRunOnce 写库成功后与 maintenanceRun 各
    // 触发一次；deleted 回填实际删除的条目数。
    bool digestPruneLocked(const std::string& actor, int64_t& deleted, std::string& err);
    mutable std::recursive_mutex mutex_;
};

// 自动摘要是否到期（调度器每 15 分钟问一次）：基准取"最近一次尝试"与"水位"里
// 较晚的一个（1.6.0 及更早的库只有水位），now ≥ 基准 + interval = 到期；两者
// 都没有或都解析不了 = 从未跑过 = 到期。
// 不能只看水位：水位只在成功时推进，失败的一轮之后仍然到期，会变成每个 tick
// 重试一次（见 DigestSchedule::last_attempt_at）。
bool digestDue(const DigestSchedule& s, std::time_t now);

}  // namespace ah

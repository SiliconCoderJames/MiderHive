#include "core/platform.h"

#include "core/prompts.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>
#include <sqlite-vec.h>

#include "core/http/server.h"
#include "core/util.h"
#include "schema_sql.h"

namespace ah {

namespace fs = std::filesystem;

// 库结构版本：必须与 schema.sql 末尾的 `PRAGMA user_version` 保持一致。
// 改 schema 时两处一起递增，并在 bootstrap 的迁移链里补上对应步骤。
constexpr int64_t kSchemaVersion = 4;

// ---- 审计留痕是硬契约：审计写不进去，这次写操作就算失败 ----
// 理由：schema/README 承诺"所有写操作在 audit_log 留痕"。若让业务数据落库而审计行写不进去，
// 产出的是一条**无法追溯**的记录——比直接拒绝这次写更糟。
//
// 关键约束（实测踩过两次，两次都是"失败被静默吞掉"本身）：
//   1) SQLite **没有真正的嵌套事务**，内层 COMMIT 会提交最外层。所以
//      "调用方在外层 BEGIN、服务内部自己 COMMIT"是错的——外层事务会永远挂着，
//      紧接着的下一条 BEGIN 直接报 "cannot start a transaction within a transaction"。
//      需要留痕的业务必须让审计成为**服务自身事务里的一步**（见 InTxStep / auditStep）。
//   2) 调用方必须把**自己的 err 传进来**。曾写成"写进局部 auditErr"，
//      结果返回 false 而 err 为空——调用方拿到一个没有理由的失败，正是本规则要消灭的问题。
#define AUDIT_OR_FAIL(call, sink)                                  \
    do {                                                           \
        if (!(call)) {                                             \
            db_.rollback();                                        \
            if ((sink).empty()) (sink) = "audit log write failed";  \
            return false;                                          \
        }                                                          \
    } while (0)

// 提交前执行的审计步骤：专供服务层 InTxStep 使用（事务由服务拥有，审计在其内部执行）。
// 审计失败时把原因写进 err，由调用方并入自己的 err 上报。
bool Platform::auditStep(const std::string& actor, const std::string& action,
                         const std::string& target, const std::string& detailJson,
                         std::string& err) {
    return audit_.log(actor, action, target, detailJson, err);
}

std::string defaultHomeDir() {
    if (auto env = envOr({"MIDERHIVE_HOME", "AGENTHIVE_HOME", "ZCODE_PLATFORM_HOME"}); !env.empty())
        return env;
#ifdef _WIN32
    // 用户主目录必须走 envOr（宽字符读环境块转 UTF-8）：std::getenv 返回 ANSI
    // 代码页字节（中文系统是 GBK），而 sqlite3_open 按 UTF-8 契约解释路径——
    // GBK 字节会被解成不存在的乱码路径，中文用户名下 GUI/platformd 启动即失败
    //（审计 core-platform-2；fs 侧消费见下方 fsPath）。
    const std::string userProfile = envOr({"USERPROFILE"});
    if (!userProfile.empty()) {
        std::string home = userProfile + "\\.miderhive";
        std::error_code ec;
        if (!fs::exists(fsPath(home))) {
            // 旧品牌数据目录平滑迁移：一次性改名，保留全部数据
            // （.agenthive 为上一代品牌，.zcode-platform 为更早的内部代号）
            for (const char* legacyName : {".agenthive", ".zcode-platform"}) {
                std::string legacy = userProfile + "\\" + legacyName;
                if (!fs::exists(fsPath(legacy))) continue;
                // rename 失败（目录被杀软/同步盘占用、权限异常）绝不能静默返回
                // home——那会新建空目录照常运行，用户视角是"全部数据凭空消失"
                // （审计 core-platform-3）。退回 legacy 目录：数据原样可用，
                // 下次启动再试改名。
                fs::rename(fsPath(legacy), fsPath(home), ec);
                return ec ? legacy : home;
            }
        }
        return home;
    }
#endif
    const std::string homeEnv = envOr({"HOME"});
    if (!homeEnv.empty()) {
        std::string homeDir = homeEnv + "/.miderhive";
        std::error_code ec;
        if (!fs::exists(fsPath(homeDir))) {
            for (const char* legacyName : {".agenthive", ".zcode-platform"}) {
                std::string legacy = homeEnv + "/" + legacyName;
                if (!fs::exists(fsPath(legacy))) continue;
                fs::rename(fsPath(legacy), fsPath(homeDir), ec);
                return ec ? legacy : homeDir;  // 同上：rename 失败退回有数据的 legacy
            }
        }
        return homeDir;
    }
    return ".miderhive";
}

Platform::Platform(std::string homeDir)
    : home_dir_(std::move(homeDir)),
      embedder_(std::make_unique<NgramHashEmbedder>()),
      agents_(db_),
      knowledge_(db_, *embedder_),
      skills_(db_),
      memory_(db_),
      messages_(db_),
      errors_(db_),
      usage_(db_),
      audit_(db_) {}

Platform::~Platform() { shutdown(); }

bool Platform::initStoreLocked(std::string& err) {
    // ---- 库结构版本门（schema.sql 末尾 PRAGMA user_version 写入）----
    // 必须在执行 schema **之前**比对：更高版本的库不能被本程序按旧 schema 解读。
    int64_t dbVersion = 0;
    if (!db_.query("PRAGMA user_version", nullptr,
                   [&](Stmt& st) { dbVersion = st.i64(0); }, err))
        return false;
    if (dbVersion > kSchemaVersion) {
        err = "database schema version " + std::to_string(dbVersion) +
              " is newer than this build supports (max " + std::to_string(kSchemaVersion) +
              "); upgrade MiderHive or restore an older backup";
        return false;
    }
    if (!db_.execScript(kSchemaSql, err)) return false;
    // 存量库迁移：新增列（已存在则静默跳过）。**返回值必须接住**——execScript
    // 已把 user_version 盖成当前版本，ALTER 若因非重复列原因失败（BUSY/只读卷/
    // IO 错）而静默通过，库会被打上新版本戳却缺列，之后远处才爆 no such column
    // 且版本门形同虚设（审计 m3 的教训）
    if (!db_.tryExec("ALTER TABLE agents ADD COLUMN salt TEXT NOT NULL DEFAULT '';"))
        { err = "schema migration failed: ALTER agents ADD salt"; return false; }
    if (!db_.tryExec("ALTER TABLE token_usage ADD COLUMN idempotency_key TEXT;"))
        { err = "schema migration failed: ALTER token_usage ADD idempotency_key"; return false; }
    if (!db_.tryExec("ALTER TABLE token_usage ADD COLUMN model TEXT NOT NULL DEFAULT '';"))
        { err = "schema migration failed: ALTER token_usage ADD model"; return false; }
    if (!db_.tryExec("ALTER TABLE skill_invocations ADD COLUMN reference_id TEXT;"))
        { err = "schema migration failed: ALTER skill_invocations ADD reference_id"; return false; }
    // v3：token_usage.source——记账来源（'' = Agent 自报；'llm-ask' = 平台自营
    // 临时问答，预算豁免通道）。外部 HTTP 上报不解析该字段，豁免行只能由平台自造。
    if (!db_.tryExec("ALTER TABLE token_usage ADD COLUMN source TEXT NOT NULL DEFAULT '';"))
        { err = "schema migration failed: ALTER token_usage ADD source"; return false; }
    // v4：agents.disabled——接入开关（平台侧拒接语义：1 = 该身份的每次蜂巢调用
    // 403；工具配置与密钥原样不动，重新启用毫秒级恢复）。status 列不能复用——
    // 它被 heartbeat 无条件写 online、被 listAgents 心跳窗口推断覆写
    if (!db_.tryExec("ALTER TABLE agents ADD COLUMN disabled INTEGER NOT NULL DEFAULT 0;"))
        { err = "schema migration failed: ALTER agents ADD disabled"; return false; }
    // v2：记录每个版本向量所在的维度（精确清理向量行 + 诊断信息）
    db_.tryExec("ALTER TABLE knowledge_entries ADD COLUMN embedding_dim INTEGER;");
    db_.tryExec("CREATE UNIQUE INDEX IF NOT EXISTS idx_usage_idem "
                "ON token_usage(idempotency_key) "
                "WHERE idempotency_key IS NOT NULL AND idempotency_key != '';");
    // 启用 sqlite-vec（静态链接进本进程）：旧库的单张向量表迁移到按维度分表
    if (sqlite3_vec_init(db_.handle(), nullptr, nullptr) != SQLITE_OK) {
        err = sqlite3_errmsg(db_.handle());
        return false;
    }
    if (!knowledge_.initVectorStore(err)) return false;
    // v2 迁移：给没有维度记录的旧行按"向量实际所在的表"回填 embedding_dim
    if (!knowledge_.backfillEmbeddingDim(err)) return false;
    // 关键词检索的 FTS 索引：存量库在这里一次性 rebuild
    if (!knowledge_.initSearchIndex(err)) return false;

    // 预算默认值（可被 settings 覆盖）：token 口径 + 请求数口径的模式键一并播种
    if (!db_.query("INSERT OR IGNORE INTO settings(key, value) VALUES('weekly_token_budget', ?)",
                   [](Stmt& st) { st.bind(1, kDefaultWeeklyBudget); }, nullptr, err))
        return false;
    if (!db_.query("INSERT OR IGNORE INTO settings(key, value) VALUES('budget_mode', ?)",
                   [](Stmt& st) { st.bind(1, kBudgetModeTokens); }, nullptr, err))
        return false;
    if (!db_.query("INSERT OR IGNORE INTO settings(key, value) VALUES('weekly_request_budget', ?)",
                   [](Stmt& st) { st.bind(1, kDefaultWeeklyRequestBudget); }, nullptr, err))
        return false;

    // 内置嵌入器的维度预先登记为它的 provider：384 维不准其它模型的向量混入
    // （同一维度共用一张 vec 表，混入会污染 kNN 结果，见 bindEmbeddingProvider）
    if (!db_.query("INSERT OR IGNORE INTO settings(key, value) VALUES(?,?)",
                   [&](Stmt& st) {
                       st.bind(1, std::string("embed_provider_") +
                                      std::to_string(embedder_->dim()));
                       st.bind(2, embedder_->name());
                   },
                   nullptr, err))
        return false;
    return true;
}

bool Platform::refuseIfUnusable(std::string& err) const {
    if (usable_) return false;
    err = "the data store is unusable after a failed backup restore; restart MiderHive";
    return true;
}

bool Platform::isUsable() const {
    std::lock_guard lock(mutex_);
    return usable_;
}

bool Platform::bootstrap(std::string& err) {
    std::lock_guard lock(mutex_);
    if (bootstrapped_) return true;

    std::error_code ec;
    fs::create_directories(fsPath(home_dir_ + "/config"), ec);
    if (ec) { err = "cannot create home dir: " + ec.message(); return false; }
    ec.clear();
    fs::create_directories(fsPath(home_dir_ + "/backup"), ec);
    if (ec) { err = "cannot create home dir: " + ec.message(); return false; }
    // Linux 默认 umask 022 会把目录建成 0755；数据目录里有明文 API Key 与
    // 完整协作库，必须收紧到 0700。Windows 的 ACL 继承模型不同，调用是 no-op。
    if (!setPrivateDirPermissions(home_dir_) ||
        !setPrivateDirPermissions(home_dir_ + "/config") ||
        !setPrivateDirPermissions(home_dir_ + "/backup")) {
        err = "cannot restrict data directory permissions: " + home_dir_;
        return false;
    }

    // 路径全程保持 UTF-8 字符串拼接，绝不经 fs::path::string() 往返——那会按
    // ANSI 代码页转宽→窄，中文目录名错位（fs 侧消费用 fsPath，sqlite 侧直接
    // 收 UTF-8 字节，两个世界才不会分叉）。
    std::string dbPath = home_dir_ + "/platform.db";
    // 上次"恢复备份"中途被打断的自愈：恢复流程会先把当前库改名留底
    // （platform.db.before-restore）再拷入备份，进程若在这两步之间被杀，
    // 磁盘上就没有 platform.db 了——SQLite 默认带 CREATE 标志，不处理就会
    // 静默新建空库照常运行，用户数据看似"全没了"（留底其实完好地躺在旁边）。
    // 开库前把留底改回原名：一次原子 rename，回到恢复开始前的状态。
    bool recoveredRestore = false;
    {
        const std::string livePath = dbPath;
        const std::string prePath = dbPath + ".before-restore";
        if (!fs::exists(fsPath(livePath)) && fs::exists(fsPath(prePath))) {
            // 同名的陈旧 -wal/-shm 属于被打断前的旧库，与改回来的库不匹配
            // （SQLite 对不匹配的 WAL 会拒绝打开），先一并清掉
            std::error_code recEc;
            fs::remove(fsPath(dbPath + "-wal"), recEc);
            fs::remove(fsPath(dbPath + "-shm"), recEc);
            recEc.clear();
            fs::rename(fsPath(prePath), fsPath(livePath), recEc);
            if (recEc) {
                err = "interrupted restore leftover found (" + prePath +
                      ") but renaming it back failed: " + recEc.message();
                return false;
            }
            recoveredRestore = true;
        }
    }
    if (!db_.open(dbPath, err)) return false;
    // 库初始化（版本门/schema/迁移/vec/FTS/默认设置）——与恢复备份路径共用同一套
    if (!initStoreLocked(err)) return false;
    if (recoveredRestore) {
        // IGNORE: 自愈留痕尽力而为——留痕写不进去时启动照常，库已回到恢复前状态。
        std::string recAuditErr;
        audit_.log("system", "system.restore_recovered", "platform.db",
                   nlohmann::json{{"hint", "an interrupted restore was rolled back on startup"}}
                       .dump(),
                   recAuditErr);
    }

    // 主密钥：环境变量优先，其次运行期生成的文件；绝不写入源码
    std::string masterKey;
    if (auto env = envOr({"MIDERHIVE_MASTER_KEY", "AGENTHIVE_MASTER_KEY",
                          "ZCODE_PLATFORM_MASTER_KEY"}); !env.empty()) {
        masterKey = env;
    } else {
        std::string keyPath = home_dir_ + "/config/master.key";
        std::ifstream in(fsPath(keyPath));
        if (in) { std::getline(in, masterKey); in.close(); }
        if (masterKey.empty()) {
            masterKey = randomHex(32);
            std::ofstream out(fsPath(keyPath), std::ios::trunc);
            out << masterKey << "\n";
            out.close();
            // 落盘必须成功：这份明钥只在内存里活这一次，写失败则重启后无人能取到
            // （注册 Agent、管理端点全都要读这个文件），且每次重启都会静默换钥。
            // 与 persistAgentKey 同一契约：如实失败，绝不静默。
            if (!out) {
                err = "cannot write master key file: " + keyPath +
                      " (disk full, permissions, or antivirus lock?)";
                return false;
            }
            // 主密钥文件必须 0600：Linux 默认 0644 等于同机任何用户都能注册管理者。
            if (!setPrivateFilePermissions(keyPath)) {
                err = "cannot restrict master key permissions: " + keyPath;
                return false;
            }
        }
    }
    master_key_hash_ = sha256Hex(masterKey);

    // 管理者账号由主密钥引导注册（幂等）
    if (!agents_.nameExists(kManagerName)) {
        std::string zcodeKey = randomHex(32);
        std::string zcodeSalt = randomHex(16);
        if (!agents_.registerAgent(kManagerName, kManagerName, zcodeSalt,
                                   sha256Hex(zcodeSalt + zcodeKey), err))
            return false;
        if (!persistAgentKey(kManagerName, zcodeKey, err)) return false;
        // IGNORE: 引导期一次性留痕。此处 schema 刚建好、数据目录刚通过自检，
        // 审计写失败意味着"整套初始化已经不可信"（由后续 diagnostics 暴露），
        // 不值得在这里让首次启动直接失败（用户将完全无法进入程序）。
        std::string bootAuditErr;
        audit_.log("system", "agent.register", kManagerName,
                   nlohmann::json{{"role", "zcode"}}.dump(), bootAuditErr);
    }

    // 明文密钥缓存文件的可观测性：库中已有管理者行，但文件缺失/不含该条目，说明明文已
    // 不可恢复（库中只有加盐哈希）。必须显式记入审计——否则用户只看到"Agent 一直离线"
    // 却没有任何线索。恢复途径：重新生成密钥（/api/agents/rotate 或界面上的"重新生成密钥"）。
    {
        std::string keyPath = home_dir_ + "/config/agents.json";
        bool managerKeyCached = false;
        {
            std::ifstream in(fsPath(keyPath));
            if (in) {
                // 非抛出解析：文件损坏（半截/空/垃圾）时 operator>> 抛 parse_error
                // 会穿透无 try/catch 的 main 直接 std::terminate——启动即崩且零诊断
                // （审计 core-platform-1；修复模式同 persistAgentKey）。损坏按
                // "密钥缓存不可读"处理，落入下方的 keyfile_missing 留痕分支。
                nlohmann::json j = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
                if (j.is_object() && j.contains(kManagerName) && j[kManagerName].is_string() &&
                    !j[kManagerName].get<std::string>().empty())
                    managerKeyCached = true;
            }
        }
        if (!managerKeyCached) {
            std::string auditErr;
            // IGNORE: 启动期诊断留痕（"明文密钥文件缺失"这条线索本身），不是用户发起的
            // 写操作；它写不进去时启动不该失败——那会让"密钥文件丢了"升级成"打不开程序"。
            audit_.log("system", "system.keyfile_missing", kManagerName,
                       nlohmann::json{{"path", keyPath},
                                      {"recover", "POST /api/agents/rotate"},
                                      {"hint", "plaintext keys are not recoverable from the database"}}
                           .dump(),
                       auditErr);
        }
    }

    // 数据增长维护：审计轮转 + 已解决错误清理（每次启动执行）。
    // 定位是"尽力而为的家务"：库被占用/磁盘暂时写不进去时，不该让整个工作台启动失败
    // （下次启动会再来一次）。但**不能静默**：失败原文写进启动日志，且不能污染 err。
    std::string stats;
    std::string maintErr;
    // IGNORE: 有意不改启动判定——见上；失败原因已在下面显式输出。
    if (!maintenanceRun("system", stats, maintErr))
        std::fprintf(stderr, "[miderhive] startup maintenance skipped: %s\n", maintErr.c_str());

    bootstrapped_ = true;
    return true;
}

void Platform::shutdown() {
    // 顺序很关键：先取出并锁外停止 HTTP（join 在途请求，handler 需要拿
    // mutex_ 与可用的 db_）→ 再关闭数据库。持锁 join 会互相等待死锁。
    std::unique_ptr<HttpServer> http;
    {
        std::lock_guard lock(mutex_);
        http = std::move(http_);
    }
    if (http) http->stop();
    std::lock_guard lock(mutex_);
    db_.close();
    bootstrapped_ = false;
}

bool Platform::persistAgentKey(const std::string& name, const std::string& apiKey,
                               std::string& err) {
    // 密钥明文只存于此文件（数据库仅有加盐哈希，明文不可恢复），供 Agent 侧命令行取用。
    // 因此这里必须如实返回失败：此前结尾是 `return out.good() || true`——恒为 true，
    // 目录缺失/磁盘错误被静默吞掉，现场表现就是"注册过却永远离线"且毫无线索。
    std::string path = home_dir_ + "/config/agents.json";
    std::error_code ec;
    fs::create_directories(fsPath(home_dir_ + "/config"), ec);
    nlohmann::json j;
    {
        std::ifstream in(fsPath(path));
        if (in) {
            // 非抛出解析：文件损坏（半截/空/垃圾）时 operator>> 会抛异常，
            // 下面那道 fail 检查根本轮不到执行。这里转成如实的失败返回，
            // 绝不能当空对象继续走——否则合并写入会清掉其他 agent 的明文密钥。
            j = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
            if (j.is_discarded()) { err = "agents.json is not valid JSON: " + path; return false; }
            in.close();
        }
    }
    if (!j.is_object()) j = nlohmann::json::object();
    if (apiKey.empty())
        j.erase(name);  // 空密钥 = 移除该条目（agentRemove 用）
    else
        j[name] = apiKey;
    // 先写临时文件再原子替换：中途失败不会留下半截文件（那等于再次丢失明文）
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(fsPath(tmp), std::ios::trunc);
        if (!out) { err = "cannot write " + tmp; return false; }
        out << j.dump(2) << "\n";
        out.flush();
        if (!out.good()) { err = "write failed: " + tmp; out.close(); return false; }
        out.close();
    }
    fs::rename(fsPath(tmp), fsPath(path), ec);
    if (ec) {
        // Windows 的 rename 不覆盖既有文件：退化为先删再改名
        std::error_code ec2;
        fs::remove(fsPath(path), ec2);
        fs::rename(tmp, path, ec);
        if (ec) { err = "cannot replace " + path + ": " + ec.message(); return false; }
    }
    // agents.json 里是所有 Agent 的明文密钥，POSIX 下必须 0600。
    if (!setPrivateFilePermissions(path)) {
        err = "cannot restrict agent key file permissions: " + path;
        return false;
    }
    return true;
}

bool Platform::authenticate(const std::string& agent, const std::string& apiKey) const {
    std::lock_guard lock(mutex_);
    std::string err;
    std::string salt, stored;
    if (!agents_.credentialOf(agent, salt, stored, err)) return false;
    if (stored.empty()) return false;
    // 盐为空 = 旧格式哈希；非空 = sha256(salt + 明钥)。常量时间比较，避免计时侧信道
    const bool credentialOk =
        constantTimeEquals(stored, sha256Hex(salt.empty() ? apiKey : salt + apiKey));
    if (!credentialOk) return false;
    // 凭据正确仍可能被接入开关拒掉（disabled/总闸）——任何走 authenticate 的
    // 路径都无法绕过；HTTP 层用 agentAccessDenied 把原因翻译成 403（而非让
    // 用户误以为密钥错了）
    return accessDeniedReasonLocked(agent).empty();
}

std::string Platform::agentAccessDenied(const std::string& name) const {
    std::lock_guard lock(mutex_);
    return accessDeniedReasonLocked(name);
}

std::string Platform::accessDeniedReasonLocked(const std::string& name) const {
    // 优先级（审计 M1）：管理者恒放行 > 明确禁用（压过一切豁免——禁用
    // zcode-agent 不能是 no-op）> zcode-agent 的总闸豁免 > 总闸。
    // zcode-agent 的豁免只针对总闸：逐 Agent 禁用仍能管住它
    if (isManager(name)) return "";
    if (agents_.isDisabled(name)) return "this agent is disabled by the administrator";
    if (name == "zcode-agent") return "";
    if (gateClosedLocked()) return "the agent gate is closed";
    return "";
}

bool Platform::gateClosedLocked() const {
    // IGNORE: settings 读失败按"总闸开放"处理——能走到鉴权说明库可用
    // （refuseIfUnusable 已在 HTTP 入口拦截），这里的失败只剩理论路径；
    // 总闸是可用性开关，故障时宁可放行也不把用户锁在门外
    std::string err;
    std::string value;
    bool found = false;
    db_.query("SELECT value FROM settings WHERE key='agents_gate_closed'", nullptr,
              [&](Stmt& st) { value = st.text(0); found = true; }, err);
    return found && value == "1";
}

bool Platform::agentsGateClosed() const {
    std::lock_guard lock(mutex_);
    return gateClosedLocked();
}

bool Platform::agentSetDisabled(const std::string& actor, const std::string& name, bool disabled,
                                std::string& err) {
    std::lock_guard lock(mutex_);
    if (!isManager(actor)) { err = "only zcode can disable agents"; return false; }
    if (name == kManagerName) { err = "cannot disable the manager agent"; return false; }
    if (!agents_.nameExists(name)) { err = "agent not found: " + name; return false; }
    // 开关与留痕同事务（agentRemove 纪律）
    if (!db_.beginImmediate(err)) return false;
    if (!agents_.setDisabled(name, disabled, err)) { db_.rollback(); return false; }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, disabled ? "agent.disable" : "agent.enable", name,
                             nlohmann::json{{"agent", name},
                                            {"disabled", disabled}}.dump(),
                             auditErr),
                  auditErr);
    if (!db_.commit(err)) { db_.rollback(); return false; }
    return true;
}

bool Platform::setAgentsGateClosed(const std::string& actor, bool closed, std::string& err) {
    std::lock_guard lock(mutex_);
    // 总闸是管理操作，但允许从工作台（user 语义）触发——与 budget.set 同先例
    if (actor != "user" && !isManager(actor)) {
        err = "only the user or zcode can change the agent gate";
        return false;
    }
    if (!db_.beginImmediate(err)) return false;
    if (!db_.query(
            "INSERT INTO settings(key, value) VALUES('agents_gate_closed', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            [&](Stmt& st) { st.bind(1, closed ? "1" : "0"); }, nullptr, err)) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, closed ? "gate.close" : "gate.open", std::string(),
                             nlohmann::json{{"closed", closed}}.dump(), auditErr),
                  auditErr);
    if (!db_.commit(err)) { db_.rollback(); return false; }
    return true;
}

bool Platform::authenticateMaster(const std::string& masterKey) const {
    std::lock_guard lock(mutex_);
    return !master_key_hash_.empty() && constantTimeEquals(master_key_hash_, sha256Hex(masterKey));
}

bool Platform::isManager(const std::string& name) const { return name == kManagerName; }

// 保留身份：这些名字在鉴权里被当作特权主体（"user" = 人类用户，"zcode" = 管理者，
// "system" = 平台自身），必须禁止注册占用。否则任何持有主密钥的 Agent 只要注册一个
// 叫 "user" 的账号，就能以"用户"身份解决他人错误、流转他人任务状态，而且审计日志会
// 把操作记成人类用户做的——恰好打穿"全程可追溯"这条核心承诺。
bool Platform::isReservedName(const std::string& name) {
    const std::string n = toLower(name);
    // zcode-agent 不能进这份名单：它是接入向导给 ZCode 工具预填的默认身份
    // （toolRegistry / ui::integrations::tools），设为保留名等于让 ZCode 工具
    // 无法一键接入——v1.6.0 的回归，1.6.1 撤回。它对总闸的豁免在
    // accessDeniedReasonLocked 里按名判断，且"被明确禁用"优先于豁免。
    // tests/test_main.cpp 的 test_wizard_default_identities 守着这条不变量。
    return n == kManagerName || n == "user" || n == "system" || n == "master";
}

bool Platform::registerAgent(const std::string& masterKey, const std::string& name,
                             const std::string& role, std::string& outApiKey, std::string& err) {
    std::lock_guard lock(mutex_);
    if (!authenticateMaster(masterKey)) { err = "invalid master key"; return false; }
    if (name.empty() || name.size() > 64 || name.find_first_of(" \t\r\n") != std::string::npos) {
        err = "invalid agent name (1..64 chars, no whitespace)";
        return false;
    }
    // 保留名不可注册（否则可冒充人类用户/管理者，且审计会记错主体）
    if (isReservedName(name)) {
        err = "reserved agent name: " + name;
        return false;
    }
    // 角色白名单：此前 role 原样入库、且从不参与鉴权，等于可以自封任意角色。
    // 管理者的 zcode 角色只由 bootstrap 内部写入，不通过注册接口下发。
    std::string actualRole = role.empty() ? std::string(kDefaultRole) : role;
    if (actualRole != kDefaultRole) {
        err = "invalid role (only '" + std::string(kDefaultRole) + "' may be registered)";
        return false;
    }
    if (agents_.nameExists(name)) { err = "agent already registered: " + name; return false; }
    outApiKey = randomHex(32);
    std::string salt = randomHex(16);
    // 注册与留痕同事务
    if (!db_.beginImmediate(err)) return false;
    if (!agents_.registerAgent(name, actualRole, salt, sha256Hex(salt + outApiKey), err)) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log("master", "agent.register", name,
                             nlohmann::json{{"role", actualRole}}.dump(), auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    std::string persistErr;
    if (!persistAgentKey(name, outApiKey, persistErr)) {
        std::string keyfileAuditErr;
        // IGNORE: 元审计（"审计写失败"本身的留痕），写不进去时无处可报，不影响注册结果
        audit_.log("system", "system.keyfile_write_failed", name,
                   nlohmann::json{{"error", persistErr}}.dump(), keyfileAuditErr);
    }
    return true;
}

bool Platform::agentRemove(const std::string& actor, const std::string& name, std::string& err) {
    std::lock_guard lock(mutex_);
    if (!isManager(actor)) { err = "only zcode can remove agents"; return false; }
    if (name == kManagerName) { err = "cannot remove the manager agent"; return false; }
    if (!agents_.nameExists(name)) { err = "agent not found: " + name; return false; }
    // 删除与留痕同事务：不能出现"Agent 没了、审计里查不到谁删的"
    if (!db_.beginImmediate(err)) return false;
    if (!agents_.removeAgent(name, err)) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "agent.remove", name,
                             nlohmann::json{{"removed", name}}.dump(), auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    // 密钥缓存文件同步移除该条目（文件操作不进数据库事务：失败不回滚删除）。
    // 失败必须留痕：静默吞掉的话，已删除 Agent 的明文 API key 永久残留在
    // agents.json 里且运维零感知（audit core-platform-4；三个兄弟调用点失败
    // 都记 system.keyfile_write_failed，此处是唯一漏网）。凭据在库中已死，
    // 残留属清理缺口而非活凭据。
    std::string persistErr;
    if (!persistAgentKey(name, "", persistErr)) {
        // IGNORE: 删除本身已提交、审计已留痕——此处失败只降级"明文清理"，
        // 再让整个 agentRemove 失败反而无从重试；如实留痕即可。
        std::string auditErr;
        audit_.log("system", "system.keyfile_write_failed", name,
                   nlohmann::json{{"op", "remove"},
                                  {"error", persistErr}}
                       .dump(),
                   auditErr);
    }
    return true;
}

bool Platform::agentRotateKey(const std::string& actor, const std::string& name,
                              std::string& outApiKey, std::string& err) {
    std::lock_guard lock(mutex_);
    if (!isManager(actor)) { err = "only zcode can rotate agent keys"; return false; }
    if (!agents_.nameExists(name)) { err = "agent not found: " + name; return false; }
    outApiKey = randomHex(32);
    std::string salt = randomHex(16);
    // 轮换与留痕同事务：失败时旧密钥继续有效，不会出现"换了但查不到谁换的"
    if (!db_.beginImmediate(err)) return false;
    if (!agents_.rotateKey(name, salt, sha256Hex(salt + outApiKey), err)) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "agent.rotate_key", name,
                             nlohmann::json{{"rotated", name}}.dump(), auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    // 明文落盘供 Agent 侧取用。写失败不回滚轮换：新密钥已经生效并返回给调用方，
    // 回滚反而会让新旧密钥同时失效。失败记入审计，便于排查"密钥文件写不进去"。
    std::string persistErr;
    if (!persistAgentKey(name, outApiKey, persistErr)) {
        std::string keyfileAuditErr;
        // IGNORE: 这是"审计写失败"本身的审计（元审计），它自己写不进去时无处可报；
        // 不让它影响轮换结果。
        audit_.log("system", "system.keyfile_write_failed", name,
                   nlohmann::json{{"error", persistErr}}.dump(), keyfileAuditErr);
    }
    return true;
}

bool Platform::agentProvision(const std::string& actor, const std::string& name,
                              std::string& outApiKey, std::string& err) {
    // 单一锁域内完成判断+写入：mutex_ 不可重入，不能转调持锁的公开方法
    std::lock_guard lock(mutex_);
    if (!isManager(actor)) { err = "only zcode can provision agents"; return false; }
    if (name.empty() || name.size() > 64 || name.find_first_of(" \t\r\n") != std::string::npos) {
        err = "invalid agent name (1..64 chars, no whitespace)";
        return false;
    }
    if (isReservedName(name)) { err = "reserved agent name: " + name; return false; }
    const bool existed = agents_.nameExists(name);
    outApiKey = randomHex(32);
    std::string salt = randomHex(16);
    // 签发/轮换与留痕同事务（理由同 agentRotateKey）
    if (!db_.beginImmediate(err)) return false;
    if (existed) {
        if (!agents_.rotateKey(name, salt, sha256Hex(salt + outApiKey), err)) {
            db_.rollback();
            return false;
        }
    } else {
        if (!agents_.registerAgent(name, kDefaultRole, salt, sha256Hex(salt + outApiKey), err)) {
            db_.rollback();
            return false;
        }
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "agent.provision", name,
                             nlohmann::json{{"mode", existed ? "rotate" : "register"}}.dump(),
                             auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    std::string persistErr;
    if (!persistAgentKey(name, outApiKey, persistErr)) {
        std::string keyfileAuditErr;
        // IGNORE: 元审计（"审计写失败"本身的留痕），写不进去时无处可报，不影响签发结果
        audit_.log("system", "system.keyfile_write_failed", name,
                   nlohmann::json{{"error", persistErr}}.dump(), keyfileAuditErr);
    }
    return true;
}

void Platform::heartbeat(const std::string& name, const std::string& currentTask) {
    std::lock_guard lock(mutex_);
    // 长度闸（audit collab-4）：current_task 整段进库与审计，状态行不是正文——
    // 截断到 500 字符（参数名保持 currentTask，函数体内全部用它）
    const std::string task = currentTask.size() > 500 ? currentTask.substr(0, 500) : currentTask;
    std::string prevTask, prevSeen;
    bool found = false;
    std::string err;
    // IGNORE: 只读探测——用于判断"是否首次上线/任务是否变化"以决定要不要留痕；
    // 查不到就按 found=false 继续（心跳本身由 AgentService::heartbeat 负责）。
    db_.query("SELECT current_task, last_seen_at FROM agents WHERE name=?",
              [&](Stmt& st) { st.bind(1, name); },
              [&](Stmt& st) {
                  prevTask = st.isNull(0) ? std::string() : st.text(0);
                  prevSeen = st.isNull(1) ? std::string() : st.text(1);
                  found = true;
              },
              err);
    if (!found) return;
    agents_.heartbeat(name, task);
    // 状态/任务变化才留痕，避免高频心跳淹没审计表
    bool wasOffline = prevSeen.empty();
    std::time_t t = 0;
    if (!prevSeen.empty() && parseIso(prevSeen, t) && (std::time(nullptr) - t) > 120) wasOffline = true;
    if (wasOffline || prevTask != task) {
        // IGNORE: 心跳是 30-60s 一次的高频上报，审计失败不该让心跳失败
        // （那会把"暂时写不进审计表"放大成"Agent 集体离线"）；心跳本身仍由审计覆盖，
        // 只是允许这条留痕尽力而为。
        std::string heartbeatAuditErr;
        audit_.log(name, "agent.heartbeat", name,
                   nlohmann::json{{"task", task}}.dump(), heartbeatAuditErr);
    }
}

bool Platform::listAgents(std::vector<AgentInfo>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::AgentList)) { err = "injected fault: agent list unavailable"; return false; }
    return agents_.listAgents(out, err);
}

std::vector<float> Platform::resolveEmbedding(const std::string& content,
                                              const std::vector<float>* provided,
                                              bool& isProvided) {
    // Agent 自带向量：维度落在合法范围内就原样采用（按维度分表，互不干扰）。
    // 不再要求等于内置 384——那是"语义检索其实接不了真模型"的根源。
    if (provided && !provided->empty() &&
        isValidEmbeddingDim(static_cast<int>(provided->size()))) {
        isProvided = true;
        return *provided;
    }
    isProvided = false;
    return embedder_->embed(content);
}

std::vector<float> Platform::embedText(const std::string& text) {
    std::lock_guard lock(mutex_);
    return embedder_->embed(text);
}

int Platform::embeddingDim() const { return embedder_->dim(); }  // 内置嵌入器的维度（384）

// ---------------- 知识库 ----------------

// 维度↔provider 绑定：同一维度的向量在 vec0 里**共用一张表**，不同模型的向量因此会
// 互相污染 kNN 结果（查询时无法区分来源维度相同但语义空间不同的向量）。
// 首次写入某维度时登记其 provider；之后同维度不同模型的写入明确拒绝——把"检索结果
// 莫名其妙"变成"一眼可读的用法错误"。调用方须持有 mutex_。
bool Platform::bindEmbeddingProvider(size_t dim, const std::string& provider, std::string& err,
                                     bool* created) {
    const std::string key = "embed_provider_" + std::to_string(dim);
    if (created) *created = false;
    std::string bound;
    bool found = false;
    if (!db_.query("SELECT value FROM settings WHERE key=?",
                   [&](Stmt& st) { st.bind(1, key); },
                   [&](Stmt& st) {
                       bound = st.text(0);
                       found = true;
                   },
                   err))
        return false;
    if (!found) {
        // created 出参：调用方的写入随后失败时，需要清掉这条空占位登记——
        // 否则该维度被永久锁死，其他模型的合法写入被残留拒绝（audit storage-4）。
        if (created) *created = true;
        return db_.query("INSERT OR IGNORE INTO settings(key, value) VALUES(?,?)",
                         [&](Stmt& st) {
                             st.bind(1, key);
                             st.bind(2, provider);
                         },
                         nullptr, err);
    }
    if (bound != provider) {
        err = "dimension " + std::to_string(dim) + " is bound to embedding provider '" + bound +
              "' (got '" + provider +
              "'); vectors from different models share one table and would pollute each other — "
              "use the same model for this dimension, or pick another dimension";
        return false;
    }
    return true;
}

bool Platform::knowledgeCreate(const std::string& author, const std::string& title,
                               const std::string& content, const std::vector<std::string>& tags,
                               const std::string& category, const std::vector<float>& embedding,
                               const std::string& embeddingProvider, KnowledgeEntry& out,
                               std::string& err) {
    std::lock_guard lock(mutex_);
    if (title.empty() || content.empty()) { err = "title and content are required"; return false; }
    if (title.size() > 200 || content.size() > 100000 || category.size() > 64 || tags.size() > 20) {
        err = "field too long (title<=200, content<=100000, category<=64, tags<=20)";
        return false;
    }
    for (const auto& t : tags)
        if (t.size() > 64) { err = "tag too long (<=64)"; return false; }
    bool provided = false;
    std::vector<float> vec = resolveEmbedding(content, &embedding, provided);
    // 自带向量必须声明来源模型：空串一旦回落成内置标签，任何模型的向量都能顶着同一个
    // 假登记混进对应维度表——"维度↔provider 绑定"防线被整体架空，之后如实声明的
    // 合法写入反而被这条假登记拒绝。MCP 侧同规则：给了 embedding 就必须说清是谁算的。
    if (provided && embeddingProvider.empty()) {
        err = "embedder is required when embedding is provided";
        return false;
    }
    std::string provider = provided ? embeddingProvider : embedder_->name();
    bool bindingCreated = false;
    if (!bindEmbeddingProvider(vec.size(), provider, err, &bindingCreated)) return false;
    std::string tagsJson = nlohmann::json(tags).dump();
    // 审计作为服务事务内的一步：知识条目与它的留痕要么都在、要么都不在。
    // 审计用独立的 err——审计失败时本函数即将返回 false，绝不能把审计的错误文本
    // 写进调用方的 err 之后又返回 true（那会让"成功"带着一条错误信息出去）。
    std::string auditErr;
    const std::string createDetail =
        nlohmann::json{{"title", title}, {"tags", tags}, {"category", category}}.dump();
    const bool ok = knowledge_.create(
        author, title, content, tagsJson, category, vec, provider, out, err, [&]() {
            return auditStep(author, "knowledge.create", out.uuid, createDetail, auditErr);
        });
    if (!ok && err.empty()) err = auditErr;  // 失败原因来自审计时要如实上报
    // 本次首次登记的维度绑定：写入失败（回滚）时清掉孤儿占位，否则该维度对
    // 其他模型永久锁死（audit storage-4）。按 key+value 精确删：并发下已被
    // 其他写入者覆盖的不动。DELETE 在 autocommit 下执行（服务事务已结束）。
    if (!ok && bindingCreated) {
        std::string derr;
        if (!db_.query("DELETE FROM settings WHERE key=? AND value=?",
                       [&](Stmt& st) {
                           st.bind(1, "embed_provider_" + std::to_string(vec.size()));
                           st.bind(2, provider);
                       },
                       nullptr, derr)) {
            err += " (note: the orphan dimension-binding row could not be cleaned up)";
        }
    }
    return ok;
}

bool Platform::knowledgeList(int limit, const std::string& tagFilter,
                             std::vector<KnowledgeEntry>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::KnowledgeList)) { err = "injected fault: knowledge unavailable"; return false; }
    return knowledge_.list(limit, tagFilter, out, err);
}

bool Platform::knowledgeLatest(const std::string& uuid, KnowledgeEntry& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return knowledge_.latest(uuid, out, err);
}

bool Platform::knowledgeVersions(const std::string& uuid, std::vector<KnowledgeEntry>& out,
                                 std::string& err) {
    std::lock_guard lock(mutex_);
    return knowledge_.versions(uuid, out, err);
}

bool Platform::knowledgeAddVersion(const std::string& author, const std::string& uuid,
                                   const std::string& newTitle, const std::string& newContent,
                                   const std::vector<float>& embedding,
                                   const std::string& embeddingProvider, KnowledgeEntry& out,
                                   std::string& err) {
    std::lock_guard lock(mutex_);
    if (newContent.empty()) { err = "new content is required"; return false; }
    bool provided = false;
    std::vector<float> vec = resolveEmbedding(newContent, &embedding, provided);
    // 自带向量必须声明来源模型（理由同 knowledgeCreate：空串兜底会架空维度绑定）
    if (provided && embeddingProvider.empty()) {
        err = "embedder is required when embedding is provided";
        return false;
    }
    std::string provider = provided ? embeddingProvider : embedder_->name();
    bool bindingCreated = false;
    if (!bindEmbeddingProvider(vec.size(), provider, err, &bindingCreated)) return false;
    // 审计作为服务事务内的一步（InTxStep）：SQLite 无嵌套事务，不能在服务外面再包 BEGIN
    // detail 必须在 lambda 内构造：审计执行时服务才刚把新版本号填进 out（在调用前拼串
    // 拿到的是调用方传入的旧对象，version 恒为默认值——审计留痕就此失真）
    std::string auditErr;
    const bool ok = knowledge_.addVersion(
        author, uuid, newTitle, newContent, vec, provider, out, err, [&]() {
            return auditStep(author, "knowledge.version.add", uuid,
                             nlohmann::json{{"version", out.version}}.dump(), auditErr);
        });
    if (!ok && err.empty()) err = auditErr;
    // 同 knowledgeCreate：首次登记的维度绑定在写入失败（回滚）时清孤儿占位，
    // 否则该维度对其他模型永久锁死（audit storage-4）
    if (!ok && bindingCreated) {
        std::string derr;
        if (!db_.query("DELETE FROM settings WHERE key=? AND value=?",
                       [&](Stmt& st) {
                           st.bind(1, "embed_provider_" + std::to_string(vec.size()));
                           st.bind(2, provider);
                       },
                       nullptr, derr)) {
            err += " (note: the orphan dimension-binding row could not be cleaned up)";
        }
    }
    return ok;
}

bool Platform::knowledgeGraphSnapshot(size_t maxNodes, int kPerNode, KnowledgeGraph& out,
                                      std::string& err) {
    std::lock_guard lock(mutex_);
    return knowledge_.graphSnapshot(maxNodes, kPerNode, out, err);
}

// ---- 测试故障注入（harness/测试独享）----
// faultActive 用 static_cast<int>(f) 的位掩码检查：f == None 永远返回 false。
// 各读路径在自己入口的第一行查询，命中即以人话 err 返回 false——UI harness
// 的"读失败态"场景靠它构造（环境破坏式注入全局不可控，弃用）。
void Platform::setFaultInjector(Fault f) {
    const int bit = 1 << static_cast<int>(f);
    const int mask = f == Fault::None ? 0 : faultMask_.load() | bit;
    faultMask_ = f == Fault::None ? 0 : mask;
}

bool Platform::faultActive(Fault f) const {
    return (faultMask_.load() & (1 << static_cast<int>(f))) != 0;
}

bool Platform::knowledgeSearchSemantic(const std::vector<float>& queryVec, int limit,
                                       const std::string& tagFilter,
                                       std::vector<KnowledgeHit>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (queryVec.empty()) { err = "embedding is required for semantic search"; return false; }
    if (!isValidEmbeddingDim(static_cast<int>(queryVec.size()))) {
        err = "embedding dimension " + std::to_string(queryVec.size()) +
              " not supported (expected 64..4096)";
        return false;
    }
    return knowledge_.searchSemantic(queryVec, limit, tagFilter, out, err);
}

bool Platform::knowledgeRemove(const std::string& actor, const std::string& uuid,
                               std::string& err) {
    std::lock_guard lock(mutex_);
    if (!isManager(actor)) { err = "only zcode can remove knowledge entries"; return false; }
    KnowledgeEntry cur;
    if (!knowledge_.latest(uuid, cur, err)) return false;
    // 事务包裹删向量与删正文两步：后半步失败先回滚再返回失败，
    // 避免留下无向量的正文（列表仍可见、语义检索失效的静默残留）
    if (!db_.beginImmediate(err)) return false;
    // 删除全部版本与向量行（向量在按维度分表里，由 KnowledgeService 统一清理）
    if (!knowledge_.deleteVecsForUuid(uuid, err)) {
        db_.rollback();
        return false;
    }
    if (!db_.query("DELETE FROM knowledge_entries WHERE uuid=?",
                   [&](Stmt& st) { st.bind(1, uuid); }, nullptr, err)) {
        db_.rollback();
        return false;
    }
    // 审计放在提交之前：留痕是硬契约，写不进去就整体回滚——不能出现
    // "条目已删除、审计里查不到谁删的"（数据与留痕必须同生同灭）。
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "knowledge.remove", uuid,
                             nlohmann::json{{"title", cur.title}}.dump(), auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    return true;
}

bool Platform::knowledgeSearch(const std::string& query, SearchMode mode, int limit,
                               const std::string& tagFilter, std::vector<KnowledgeHit>& out,
                               std::string& err) {
    std::lock_guard lock(mutex_);
    if (query.empty()) { err = "query is required"; return false; }
    if (mode == SearchMode::Semantic) {
        std::vector<float> qv = embedder_->embed(query);
        return knowledge_.searchSemantic(qv, limit, tagFilter, out, err);
    }
    std::vector<KnowledgeEntry> entries;
    if (!knowledge_.searchKeyword(query, limit, tagFilter, entries, err)) return false;
    out.clear();
    for (auto& e : entries) out.push_back({std::move(e), 0.0});
    return true;
}

// ---------------- 技能库 ----------------

bool Platform::skillRegister(const std::string& author, const std::string& name,
                             const std::string& displayName, const std::string& description,
                             const std::string& category, const std::string& paramSchema,
                             SkillInfo& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (name.empty() || description.empty()) { err = "name and description are required"; return false; }
    if (name.size() > 64 || description.size() > 2000 || category.size() > 64 ||
        paramSchema.size() > 10000) {
        err = "field too long (name<=64, description<=2000, category<=64, schema<=10000)";
        return false;
    }
    // 名字含 "/" 的技能注册成功后 GET/invoke/invocations 三条路由（[^/]+）
    // 永远匹配不到——仅 list 可见的静默失效（audit storage-5）。入口即拒。
    if (name.find('/') != std::string::npos) {
        err = "skill name must not contain '/'";
        return false;
    }
    // 审计作为服务事务内的一步：技能注册与留痕同生同灭
    std::string auditErr;
    const std::string skillDetail =
        nlohmann::json{{"description", description}, {"category", category}}.dump();
    const bool ok = skills_.registerSkill(name, displayName, description, category, author,
                                          paramSchema, out, err, [&]() {
                                              return auditStep(author, "skill.register", name,
                                                               skillDetail, auditErr);
                                          });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

bool Platform::skillList(const std::string& categoryFilter, const std::string& ownerFilter,
                         std::vector<SkillInfo>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::SkillList)) { err = "injected fault: skills unavailable"; return false; }
    return skills_.list(categoryFilter, ownerFilter, out, err);
}

bool Platform::skillGet(const std::string& name, SkillInfo& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return skills_.get(name, out, err);
}

namespace {
// param_schema 的最小校验：只看顶层 required 与 properties 的 type。
// 设计取舍：param_schema 是给调用方看的"约定"，平台此前完全不校验（错误参数静默入库）；
// 这里拦明显违规（缺必填键 / 顶层类型错），不做嵌套递归与 format 校验，避免误伤合法调用。
// schema 为空、缺失或本身损坏时一律放行——宁放行勿误杀（注册方写了坏 schema 不该堵死调用方）。
bool jsonTypeMatches(const nlohmann::json& v, const std::string& t) {
    if (t == "string") return v.is_string();
    if (t == "number") return v.is_number();
    if (t == "integer") return v.is_number_integer();
    if (t == "boolean") return v.is_boolean();
    if (t == "array") return v.is_array();
    if (t == "object") return v.is_object();
    if (t == "null") return v.is_null();
    return true;  // 未知类型标注放行
}
bool validateParamsAgainstSchema(const std::string& paramsJson, const std::string& schemaJson,
                                 std::string& err) {
    nlohmann::json params = nlohmann::json::parse(paramsJson, nullptr, false);
    if (params.is_discarded() || !params.is_object()) {
        err = "params must be a JSON object";
        return false;
    }
    nlohmann::json schema = nlohmann::json::parse(schemaJson, nullptr, false);
    if (schema.is_discarded() || !schema.is_object()) return true;
    if (schema.contains("required") && schema["required"].is_array()) {
        for (const auto& r : schema["required"]) {
            if (!r.is_string()) continue;
            if (!params.contains(r.get<std::string>())) {
                err = "missing required param: " + r.get<std::string>();
                return false;
            }
        }
    }
    if (schema.contains("properties") && schema["properties"].is_object()) {
        for (auto it = schema["properties"].begin(); it != schema["properties"].end(); ++it) {
            if (!params.contains(it.key())) continue;
            const nlohmann::json& spec = it.value();
            if (!spec.is_object() || !spec.contains("type") || !spec["type"].is_string()) continue;
            if (!jsonTypeMatches(params[it.key()], spec["type"].get<std::string>())) {
                err = "param '" + it.key() + "' must be " + spec["type"].get<std::string>();
                return false;
            }
        }
    }
    return true;
}
}  // namespace

bool Platform::skillInvoke(const std::string& caller, const std::string& skillName,
                           const std::string& paramsJson, const std::string& resultSummary,
                           const std::string& status, int64_t durationMs, int64_t tokensIn,
                           int64_t tokensOut, const std::string& referenceId, std::string& err) {
    std::lock_guard lock(mutex_);
    // 协作规则：新技能必须先注册再调用
    SkillInfo info;
    if (!skills_.get(skillName, info, err)) {
        err = "skill not registered: " + skillName;
        return false;
    }
    // 参数须符合注册时声明的 param_schema（最小校验：必填键 + 顶层类型）
    std::string schemaErr;
    if (!validateParamsAgainstSchema(paramsJson, info.param_schema, schemaErr)) {
        err = "params do not match param_schema of '" + skillName + "': " + schemaErr;
        return false;
    }
    if (status != "success" && status != "failed") { err = "status must be success|failed"; return false; }
    if (referenceId.size() > 128) { err = "reference_id too long (<=128)"; return false; }
    // 记录调用、记账、审计是同一逻辑事件的三次写入：绑进一个事务，任一失败全部回滚。
    // 此前三次写入各自独立——记账失败会留下"有调用记录、无 token 账目"的半截状态，
    // 且审计写失败被静默忽略（违背 schema 的留痕承诺）。
    if (!db_.beginImmediate(err)) return false;
    if (!skills_.recordInvocation(skillName, caller, paramsJson, resultSummary, status, durationMs,
                                  referenceId, err)) {
        db_.rollback();
        return false;
    }
    if (tokensIn > 0 || tokensOut > 0) {
        // 用量仅做统计与告警（80%/95%/超额三级，口径随 budget_mode 切换），对
        // Agent 上报不做硬性拦截——唯一的例外是平台自营摘要沉淀（digestRunOnce
        // 先查预算再调 LLM，超预算自动跳过）；Agent 的消耗策略由调用方自行决定
        // 平台定位是协作与观测，Agent 的消耗策略由调用方自行决定
        bool invDup = false;
        if (!usage_.reportInTx(caller, tokensIn, tokensOut, "skill", "", skillName, "", invDup,
                               err)) {
            db_.rollback();
            return false;
        }
    }
    if (!audit_.log(caller, "skill.invoke", skillName,
                    nlohmann::json{{"status", status}, {"duration_ms", durationMs}}.dump(), err)) {
        db_.rollback();
        return false;
    }
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    return true;
}

bool Platform::skillInvocations(const std::string& skillName, int limit,
                                std::vector<SkillInvocation>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return skills_.listInvocations(skillName, limit, out, err);
}

// ---------------- 用户记忆 ----------------

bool Platform::memoryList(const std::string& section, std::vector<MemoryEntry>& out,
                          std::string& err) {
    std::lock_guard lock(mutex_);
    return memory_.list(section, out, err);
}

bool Platform::memorySet(const std::string& author, const std::string& section,
                         const std::string& key, const std::string& value, int baseVersion,
                         MemoryEntry& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (section.empty() || key.empty()) { err = "section and key are required"; return false; }
    if (section.size() > 32 || key.size() > 128 || value.size() > 20000) {
        err = "field too long (section<=32, key<=128, value<=20000)";
        return false;
    }
    // 审计作为服务事务内的一步：记忆写入与留痕同生同灭（SQLite 无嵌套事务）
    // detail 必须在 lambda 内构造：服务在事务内最后一步之前才把 out.version 填好，
    // 在调用前拼串拿到的是默认值 1（memory.remove 的 versions_removed 同理已如此）
    std::string auditErr;
    const bool ok = memory_.set(author, section, key, value, baseVersion, out, err, [&]() {
        return auditStep(author, "memory.set", section + "/" + key,
                         nlohmann::json{{"version", out.version}, {"value", value}}.dump(),
                         auditErr);
    });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

bool Platform::memoryRemove(const std::string& actor, const std::string& section,
                            const std::string& key, std::string& err) {
    std::lock_guard lock(mutex_);
    if (!isManager(actor)) { err = "only zcode can remove memory entries"; return false; }
    int64_t removed = 0;
    // 审计作为服务事务内的一步（需要 versions_removed 计数）
    std::string auditErr;
    const bool ok = memory_.remove(section, key, removed, err, [&]() {
        return auditStep(actor, "memory.remove", section + "/" + key,
                         nlohmann::json{{"versions_removed", removed}}.dump(), auditErr);
    });
    if (!ok) {
        if (err.empty()) err = auditErr;
        return false;
    }
    if (removed == 0) { err = "memory entry not found: " + section + "/" + key; return false; }
    return true;
}

bool Platform::memoryHistory(const std::string& section, const std::string& key,
                             std::vector<MemoryEntry>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return memory_.history(section, key, out, err);
}

// ---------------- 消息 ----------------

bool Platform::messageSend(const std::string& kind, const std::string& sender,
                           const std::string& recipient, const std::string& subject,
                           const std::string& body, Message& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (body.empty()) { err = "body is required"; return false; }
    if (body.size() > 50000 || subject.size() > 200) {
        err = "field too long (subject<=200, body<=50000)";
        return false;
    }
    // 审计作为服务事务内的一步：消息与它的留痕同生同灭
    // （不要在服务外面再包一层 BEGIN：SQLite 的 COMMIT 会提交最外层事务）
    std::string auditErr;
    const std::string sendDetail =
        nlohmann::json{{"kind", kind}, {"recipient", recipient}, {"subject", subject}}.dump();
    const bool ok = messages_.send(kind, sender, recipient, subject, body, std::string(), out, err,
                                   [&]() {
                                       return auditStep(sender, "message.send", out.uuid, sendDetail,
                                                        auditErr);
                                   });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

bool Platform::messageList(const std::string& recipientFilter, const std::string& kindFilter,
                           const std::string& statusFilter, const std::string& sinceIso, int limit,
                           std::vector<Message>& out, std::string& err, const std::string& viewer) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::MessageList)) { err = "injected fault: messages unavailable"; return false; }
    return messages_.list(recipientFilter, kindFilter, statusFilter, sinceIso, limit, out, err,
                          viewer);
}

bool Platform::messageGet(const std::string& uuid, Message& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return messages_.get(uuid, out, err);
}

bool Platform::messageReply(const std::string& sender, const std::string& parentUuid,
                            const std::string& body, Message& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (body.empty()) { err = "body is required"; return false; }
    if (body.size() > 50000) { err = "field too long (body<=50000)"; return false; }
    // 可见性/权限校验（此前整条链路都没有，任意 Agent 可回复任意 uuid，还会把
    // 别人之间点对点消息翻成已读）：与 messageSetStatus 同一白名单——user、
    // 管理者、父消息的发件人或收件人；广播（无收件人）人人可回。
    Message parent;
    if (!messages_.get(parentUuid, parent, err)) return false;
    if (sender != "user" && !isManager(sender) && !parent.recipient.empty() &&
        sender != parent.recipient && sender != parent.sender) {
        err = "not allowed to reply to this message";
        return false;
    }
    // 审计作为服务事务内的一步（reply 自身把"写回复 + 标已读"绑在一个事务里）
    std::string auditErr;
    const std::string replyDetail = nlohmann::json{{"parent", parentUuid}}.dump();
    const bool ok = messages_.reply(parentUuid, sender, body, out, err, [&]() {
        return auditStep(sender, "message.reply", out.uuid, replyDetail, auditErr);
    });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

bool Platform::messageSetStatus(const std::string& actor, const std::string& uuid,
                                const std::string& newStatus, Message& out, std::string& err) {
    std::lock_guard lock(mutex_);
    Message cur;
    if (!messages_.get(uuid, cur, err)) return false;
    // 广播消息（无收件人）人人可流转：广播 task 的接单与广播 note 的已读
    // 回执是其主流程，此前对所有普通 Agent 一律 400——广播任务死锁在
    // pending、已读回执不可用（audit collab-3；与 messageReply 的广播豁免
    // 同步，1.2.2 只给 reply 加了豁免）
    const bool broadcast = cur.recipient.empty();
    // 任务类消息只有收件人（执行者）、用户或管理者可流转，发件人不能代为接单
    if (!broadcast && cur.kind == "task" && actor != cur.recipient && actor != "user" &&
        !isManager(actor)) {
        err = "only the task recipient can change task status";
        return false;
    }
    // 其余消息仅收件人、发件人、用户或管理者可流转
    if (!broadcast && actor != "user" && actor != cur.recipient && actor != cur.sender &&
        !isManager(actor)) {
        err = "not allowed to change this message's status";
        return false;
    }
    // 与审计同事务（messages_.setStatus 是单条 UPDATE，自动提交下落库后回滚无效）
    std::string auditErr;
    const std::string statusDetail = nlohmann::json{{"status", newStatus}}.dump();
    const bool ok = messages_.setStatus(uuid, newStatus, out, err, [&]() {
        return auditStep(actor, "message.status", uuid, statusDetail, auditErr);
    });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

// ---------------- 错误日志 ----------------

bool Platform::errorReport(const std::string& reporter, const std::string& severity,
                           const std::string& source, const std::string& title,
                           const std::string& detail, const std::string& stackTrace,
                           ErrorReport& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (title.empty() || detail.empty()) { err = "title and detail are required"; return false; }
    if (title.size() > 200 || detail.size() > 50000 || stackTrace.size() > 20000 ||
        source.size() > 128) {
        err = "field too long (title<=200, detail<=50000, stack<=20000, source<=128)";
        return false;
    }
    std::string sev = severity;
    if (sev != "info" && sev != "warning" && sev != "error" && sev != "critical") sev = "error";
    // 与审计同事务：协作规则是"错误必须记录"，留痕失败就不该留下这条记录。
    // errors_.report 自带事务，审计用 InTxStep 注入（在外面再包 BEGIN 是错的：
    // SQLite 的 COMMIT 会提交最外层，外层 BEGIN 会永远挂着）。
    std::string auditErr;
    const std::string errDetail = nlohmann::json{{"severity", sev}, {"title", title}}.dump();
    const bool ok = errors_.report(reporter, sev, source, title, detail, stackTrace, out, err,
                                   [&]() {
                                       return auditStep(reporter, "error.report", out.uuid, errDetail,
                                                        auditErr);
                                   });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

bool Platform::errorList(const std::string& statusFilter, const std::string& severityFilter,
                         int limit, std::vector<ErrorReport>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::ErrorList)) { err = "injected fault: errors unavailable"; return false; }
    return errors_.list(statusFilter, severityFilter, limit, out, err);
}

bool Platform::errorResolve(const std::string& actor, const std::string& uuid,
                            const std::string& notes, ErrorReport& out, std::string& err) {
    std::lock_guard lock(mutex_);
    // 长度闸（audit collab-4）：notes 整段进审计 detail 与 resolution_notes，
    // 是写路径里唯一无长度限制的可控字符串，重复 resolve 会滚雪球
    if (notes.size() > 20000) { err = "notes too long (max 20000)"; return false; }
    ErrorReport cur;
    if (!errors_.get(uuid, cur, err)) return false;
    if (actor != "user" && actor != cur.reporter && !isManager(actor)) {
        err = "only the reporter or zcode can resolve this error";
        return false;
    }
    // 审计作为服务事务内的一步：解决记录与留痕同生同灭（此前是 A 批策略唯一
    // 标注 IGNORE 的写路径边界，现与其它服务一致）
    std::string auditErr;
    const std::string notesJson = nlohmann::json{{"notes", notes}}.dump();
    const bool ok = errors_.resolve(uuid, actor, notes, out, err, [&]() {
        return auditStep(actor, "error.resolve", uuid, notesJson, auditErr);
    });
    if (!ok && err.empty()) err = auditErr;
    return ok;
}

// ---------------- Token 用量 ----------------

bool Platform::usageReport(const std::string& agent, int64_t tokensIn, int64_t tokensOut,
                           const std::string& callType, const std::string& model,
                           const std::string& referenceId, const std::string& idempotencyKey,
                           bool& duplicate, std::string& err) {
    std::lock_guard lock(mutex_);
    if (!usage_.report(agent, tokensIn, tokensOut, callType, model, referenceId, idempotencyKey,
                       duplicate, err))
        return false;
    if (!duplicate) {
        // IGNORE: token 上报是高频遥测，账目本身（token_usage 行）已是权威来源；
        // 审计失败不该让一次合法的用量上报失败（那会让客户端重试并放大流量）。
        // 用量明细仍逐条落库，这里只是放弃"再记一条审计"。
        std::string usageAuditErr;
        audit_.log(agent, "usage.report", referenceId,
                   nlohmann::json{{"tokens_in", tokensIn}, {"tokens_out", tokensOut},
                                  {"call_type", callType}, {"model", model}}.dump(),
                   usageAuditErr);
    }
    return true;
}

bool Platform::usageDaily(int days, std::vector<UsageDailyPoint>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return usage_.daily(days, out, err);
}

bool Platform::usageByModel(std::vector<UsageModelRow>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    return usage_.byModel(out, err);
}

bool Platform::usageBreakdown(int days, const std::string& agent, const std::string& model,
                              UsageBreakdown& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::UsageBreakdown)) { err = "injected fault: usage breakdown unavailable"; return false; }
    return usage_.breakdown(days, agent, model, out, err);
}

bool Platform::usageSummary(UsageSummary& out, std::string& err) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::UsageSummary)) { err = "injected fault: usage summary unavailable"; return false; }
    return usage_.summary(out, err);
}

int64_t Platform::usageBudget(std::string& err) {
    std::lock_guard lock(mutex_);
    return usage_.budget(err);
}

bool Platform::usageSetBudget(const std::string& actor, int64_t budget, std::string& err) {
    std::lock_guard lock(mutex_);
    if (actor != "user" && !isManager(actor)) { err = "only the user or zcode can change the budget"; return false; }
    // 与审计同事务：预算变更属于管理操作，必须留下是谁改的
    if (!db_.beginImmediate(err)) return false;
    if (!usage_.setBudget(budget, err)) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "budget.set", std::string(),
                             nlohmann::json{{"budget", budget}}.dump(), auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    return true;
}

bool Platform::usageBudgetConfig(UsageBudgetConfig& out, std::string& err) {
    std::lock_guard lock(mutex_);
    out.mode = usage_.budgetMode(err);
    if (out.mode.empty()) return false;
    out.token_budget = usage_.budget(err);
    if (out.token_budget < 0) return false;
    out.request_budget = usage_.requestBudget(err);
    if (out.request_budget < 0) return false;
    return true;
}

bool Platform::usageSetBudgetConfig(const std::string& actor, const std::string& mode,
                                    int64_t tokenBudget, int64_t requestBudget,
                                    std::string& err) {
    std::lock_guard lock(mutex_);
    if (actor != "user" && !isManager(actor)) {
        err = "only the user or zcode can change the budget";
        return false;
    }
    if (mode != kBudgetModeTokens && mode != kBudgetModeRequests) {
        err = "budget mode must be 'tokens' or 'requests'";
        return false;
    }
    if (tokenBudget <= 0 || requestBudget <= 0) {
        err = "budgets must be positive";
        return false;
    }
    // 三键 + 审计同一事务：口径切换是管理操作，必须留下是谁改的
    if (!db_.beginImmediate(err)) return false;
    if (!usage_.setBudget(tokenBudget, err) || !usage_.setBudgetMode(mode, err) ||
        !usage_.setRequestBudget(requestBudget, err)) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "budget.set", std::string(),
                             nlohmann::json{{"mode", mode},
                                            {"token_budget", tokenBudget},
                                            {"request_budget", requestBudget}}.dump(),
                             auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    return true;
}

// ---------------- LLM 接入（P1：临时问答，预算豁免通道）----------------

namespace {
// 审计 detail 里的用户输入截断（≤200 字节）。必须保证输出是**合法 UTF-8**：
// 此前只弹续字节，会留下"声明的序列长度超过剩余字节"的孤立首字节——非法
// UTF-8 经 nlohmann::dump(strict) 抛 type_error.316，异常穿透 worker 线程
// 直接 std::terminate 整进程（中文提问 ≥68 字即可触发）。
std::string truncateForAudit(const std::string& s) {
    if (s.size() <= 200) return s;
    std::string out = s.substr(0, 200);
    while (!out.empty()) {
        const unsigned char c = static_cast<unsigned char>(out.back());
        if ((c & 0xC0) == 0x80) { out.pop_back(); continue; }  // 续字节
        size_t need = 1;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (need > out.size()) out.pop_back();  // 序列被切断，弹掉孤立首字节
        break;
    }
    return out + "...";
}

// base_url 进审计前的脱敏：剥 userinfo（user:pass@）与 query 段（部分网关把
// 密钥放 URL 里）+ 限长，防审计日志变成凭据藏身处
std::string sanitizeUrlForAudit(const std::string& url) {
    std::string out = url;
    const size_t scheme = out.find("://");
    if (scheme != std::string::npos) {
        const size_t authorityStart = scheme + 3;
        const size_t slash = out.find('/', authorityStart);
        const size_t at = out.find('@', authorityStart);
        if (at != std::string::npos && (slash == std::string::npos || at < slash)) {
            out.erase(authorityStart, at - authorityStart + 1);
            out.insert(authorityStart, "***@");
        }
    }
    const size_t q = out.find('?');
    if (q != std::string::npos) out = out.substr(0, q) + "?…";
    return out;
}
}  // namespace

// <home>/config/llm.json 读取（持锁调用）。文件不存在 = 未配置（返回 true，
// out 清空）；解析失败返回 false 且 **out 保持调用方原值不动**（调用方可能
// 还要拿这份配置走修复路径，失败不能顺手把它抹了）。
bool Platform::llmConfigGetLocked(ah::llm::LlmConfig& out, bool& configured, std::string& err) {
    configured = false;
    const std::string path = home_dir_ + "/config/llm.json";
    std::ifstream in(fsPath(path));
    if (!in) {
        out = ah::llm::LlmConfig{};
        return true;
    }
    nlohmann::json j = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) { err = "llm.json is not valid JSON: " + path; return false; }
    if (!j.is_object()) { err = "llm.json must be a JSON object: " + path; return false; }
    out = ah::llm::LlmConfig{};
    out.providerId = j.value("provider", std::string{});
    const std::string proto = j.value("protocol", std::string{"openai"});
    out.protocol =
        proto == "anthropic" ? ah::llm::Protocol::Anthropic : ah::llm::Protocol::OpenAiCompat;
    out.baseUrl = j.value("base_url", std::string{});
    out.model = j.value("model", std::string{});
    out.apiKey = j.value("api_key", std::string{});
    configured = !out.baseUrl.empty() && !out.model.empty() && !out.apiKey.empty();
    return true;
}

bool Platform::llmConfigGet(ah::llm::LlmConfig& out, bool& configured, std::string& err) {
    std::lock_guard lock(mutex_);
    return llmConfigGetLocked(out, configured, err);
}

bool Platform::llmConfigSet(const std::string& actor, const ah::llm::LlmConfig& cfg,
                            std::string& err) {
    std::lock_guard lock(mutex_);
    if (refuseIfUnusable(err)) return false;
    if (cfg.baseUrl.empty() || cfg.model.empty() || cfg.apiKey.empty()) {
        err = "base URL, model and API key are all required";
        return false;
    }
    const std::string path = home_dir_ + "/config/llm.json";
    std::error_code ec;
    fs::create_directories(fsPath(home_dir_ + "/config"), ec);
    // 损坏文件拒写（同 agents.json：绝不静默清掉既有内容再重写）
    {
        std::ifstream in(fsPath(path));
        if (in) {
            nlohmann::json old = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
            if (old.is_discarded()) { err = "llm.json is not valid JSON: " + path; return false; }
        }
    }
    const char* proto = cfg.protocol == ah::llm::Protocol::Anthropic ? "anthropic" : "openai";
    nlohmann::json j{{"provider", cfg.providerId},
                     {"protocol", proto},
                     {"base_url", cfg.baseUrl},
                     {"model", cfg.model},
                     {"api_key", cfg.apiKey},
                     {"updated_at", nowIso()}};
    // 先写临时文件再原子替换（同 persistAgentKey 纪律）
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(fsPath(tmp), std::ios::trunc);
        if (!out) { err = "cannot write " + tmp; return false; }
        out << j.dump(2) << "\n";
        out.flush();
        if (!out.good()) { err = "write failed: " + tmp; return false; }
    }
    fs::rename(fsPath(tmp), fsPath(path), ec);
    if (ec) {
        // Windows 的 rename 不覆盖既有文件：退化为先删再改名
        std::error_code ec2;
        fs::remove(fsPath(path), ec2);
        fs::rename(fsPath(tmp), fsPath(path), ec);
        if (ec) { err = "cannot replace " + path + ": " + ec.message(); return false; }
    }
    // llm.json 里是 LLM API Key 明文，POSIX 下必须 0600。
    if (!setPrivateFilePermissions(path)) {
        err = "cannot restrict LLM key file permissions: " + path;
        return false;
    }
    // 审计留痕，detail 绝不含密钥（base_url 过脱敏：剥 userinfo/query + 限长）
    std::string aerr;
    auditStep(actor, "llm.config_set", cfg.providerId,
              nlohmann::json{{"provider", cfg.providerId},
                             {"protocol", proto},
                             {"base_url", sanitizeUrlForAudit(cfg.baseUrl)},
                             {"model", cfg.model}}.dump(),
              aerr);
    // 换了模型/端点/密钥 = 明确要求再试：解除摘要暂停（见 clearDigestSuspensionLocked）
    clearDigestSuspensionLocked();
    return true;
}

std::unique_ptr<ah::llm::LlmClient> Platform::llmAskOpen(ah::llm::LlmConfig& outCfg,
                                                         std::string& err,
                                                         int maxTokensOverride) {
    ah::llm::LlmConfig cfg;
    std::function<std::unique_ptr<ah::llm::LlmClient>(const ah::llm::LlmConfig&)> factory;
    {
        std::lock_guard lock(mutex_);
        bool configured = false;
        if (!llmConfigGetLocked(cfg, configured, err)) return nullptr;
        if (!configured) {
            err = "LLM provider is not configured yet (Settings > LLM)";
            return nullptr;
        }
        if (refuseIfUnusable(err)) return nullptr;
        // env 覆盖密钥：CI/无头场景可不落盘注入
        const std::string envKey = envOr({"MIDERHIVE_LLM_KEY"});
        if (!envKey.empty()) cfg.apiKey = envKey;
        // maxTokens 覆盖必须在构造**前**生效（客户端按值拷贝 cfg，事后改局部
        // 副本是死代码——审计 H2）
        if (maxTokensOverride > 0) cfg.maxTokens = maxTokensOverride;
        // 工厂在锁内拷贝到局部：锁外调用不构成与 setLlmClientFactory 的竞态
        factory = llmClientFactory_;
    }
    auto client = factory ? factory(cfg) : ah::llm::makeClient(cfg);
    outCfg = cfg;
    return client;
}

bool Platform::llmAskRecord(const std::vector<ah::llm::LlmMessage>& history,
                            const ah::llm::LlmConfig& cfg, const ah::llm::LlmReply& reply,
                            std::string& err) {
    std::lock_guard lock(mutex_);
    if (refuseIfUnusable(err)) return false;
    // 记账（豁免通道 source=llm-ask：预算口径排除此行）+ 审计。记账失败如实
    // 返回 false（调用方已有回复，把 err 当警告展示即可）。
    // 身份用保留名 "user"（人的控制台）——不占 agents 表，也不与 zcode 管理者
    // 身份的用量混账；审计/用量里普通 Agent 看不到这些行。
    bool dup = false;
    if (!usage_.report("user", reply.tokensIn, reply.tokensOut, "llm", cfg.model, "", "", dup,
                       err, kUsageSourceLlmAsk))
        return false;
    // 问题取**最后一条** user 消息：多轮会话传的是累计 history，
    // 首条会让每次审计都记同一句（失真）
    std::string question;
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        if (it->role == "user") { question = it->content; break; }
    }
    std::string aerr;
    // dump 用 replace 错误处理器：question 若混入非法 UTF-8（截断残留/畸形输入），
    // strict 默认会抛 type_error 穿透 worker 线程 std::terminate——replace 把
    // 坏字节换成 U+FFFD，审计永远可写
    auditStep("user", "llm.ask", cfg.model,
              nlohmann::json{{"model", cfg.model},
                             {"tokens_in", reply.tokensIn},
                             {"tokens_out", reply.tokensOut},
                             {"exempt", true},
                             {"truncated", reply.truncated},
                             {"question", truncateForAudit(question)}}.dump(
                  2, ' ', false, nlohmann::detail::error_handler_t::replace),
              aerr);
    return true;
}

void Platform::setLlmClientFactory(
    std::function<std::unique_ptr<ah::llm::LlmClient>(const ah::llm::LlmConfig&)> f) {
    llmClientFactory_ = std::move(f);
}

// ---------------- 摘要沉淀（digest）：受预算闸门约束的自营调用 ----------------

bool Platform::digestSchedule(DigestSchedule& out, std::string& err) const {
    std::lock_guard lock(mutex_);
    out = DigestSchedule{};
    // 读失败如实上报，不按默认值兜底：默认值里的"从未运行"会让调度器提前判定
    // 到期，"未启用"则会让界面显示一个与事实相反的开关。调用方据此跳过本轮
    // 或保留上一次的界面状态。
    if (!db_.query("SELECT value FROM settings WHERE key='digest_enabled'", nullptr,
                   [&](Stmt& st) { out.enabled = st.text(0) == "1"; }, err))
        return false;
    if (!db_.query("SELECT value FROM settings WHERE key='digest_interval_hours'", nullptr,
                   [&](Stmt& st) { out.interval_hours = st.i64(0); }, err))
        return false;
    if (!db_.query("SELECT value FROM settings WHERE key='digest_last_run_at'", nullptr,
                   [&](Stmt& st) { out.last_run_at = st.text(0); }, err))
        return false;
    if (!db_.query("SELECT value FROM settings WHERE key='digest_last_status'", nullptr,
                   [&](Stmt& st) { out.last_status = st.text(0); }, err))
        return false;
    if (!db_.query("SELECT value FROM settings WHERE key='digest_last_attempt_at'", nullptr,
                   [&](Stmt& st) { out.last_attempt_at = st.text(0); }, err))
        return false;
    // 从未设置过 = 默认间隔（行不存在时回调不触发，值仍为 0）
    if (out.interval_hours <= 0) out.interval_hours = 24;
    return true;
}

bool Platform::setDigestLanguage(const std::string& languageId, std::string& err) {
    err.clear();
    if (!prompts::isSupportedDigestLanguage(languageId)) {
        err = "unsupported digest language: " + languageId;
        return false;
    }
    std::lock_guard lock(mutex_);
    return setSettingLocked("digest_language", languageId, err);
}

bool Platform::digestSuspended() const {
    std::lock_guard lock(mutex_);
    return digestSuspended_;
}

bool digestDue(const DigestSchedule& s, std::time_t now) {
    std::time_t latest = 0;
    bool haveBase = false;
    for (const std::string* stamp : {&s.last_attempt_at, &s.last_run_at}) {
        std::time_t t = 0;
        if (stamp->empty() || !parseIso(*stamp, t)) continue;
        haveBase = true;
        if (t > latest) latest = t;
    }
    // 没有可用基准（从未跑过，或两个戳都坏了）= 到期：宁可多试一次（有退避戳
    // 与暂停态兜着），也不能因为一个坏戳永远不再跑
    if (!haveBase) return true;
    return now >= latest + s.interval_hours * 3600;
}

std::string Platform::digestSuspendReason() const {
    std::lock_guard lock(mutex_);
    return digestSuspendReason_;
}

// 解除暂停并清零连续失败计数（须持 mutex_）。只在"配置被修改"或进程重启时发生：
// 运行类调用（手动触发、HTTP 端点）一律不能自己解除——否则一个循环重试的脚本
// 就能把暂停态架空。
void Platform::clearDigestSuspensionLocked() {
    digestSuspended_ = false;
    digestSuspendReason_.clear();
    digestFailures_ = 0;
}

// settings 表单键 upsert（须持 mutex_）。摘要的四个状态键都走它：这些键决定
// "哪些活动已经摘要过"，写不进去必须让调用方看见。
bool Platform::setSettingLocked(const std::string& key, const std::string& value,
                                std::string& err) {
    return db_.query(
        "INSERT INTO settings(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
        [&](Stmt& st) {
            st.bind(1, key);
            st.bind(2, value);
        },
        nullptr, err);
}

bool Platform::digestSetSchedule(const std::string& actor, bool enabled, int64_t intervalHours,
                                 std::string& err) {
    std::lock_guard lock(mutex_);
    if (actor != "user" && !isManager(actor)) {
        err = "only the user or zcode can change digest settings";
        return false;
    }
    if (intervalHours < 1 || intervalHours > 168) {
        err = "digest interval must be 1..168 hours";
        return false;
    }
    if (!db_.beginImmediate(err)) return false;
    bool ok = db_.query(
        "INSERT INTO settings(key, value) VALUES('digest_enabled', ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
        [&](Stmt& st) { st.bind(1, enabled ? "1" : "0"); }, nullptr, err);
    if (ok)
        ok = db_.query(
            "INSERT INTO settings(key, value) VALUES('digest_interval_hours', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            [&](Stmt& st) { st.bind(1, intervalHours); }, nullptr, err);
    if (!ok) {
        db_.rollback();
        return false;
    }
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "digest.config", std::string(),
                             nlohmann::json{{"enabled", enabled},
                                            {"interval_hours", intervalHours}}.dump(),
                             auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    // 用户改了摘要设置 = 明确要求再试：解除暂停（见 clearDigestSuspensionLocked）
    clearDigestSuspensionLocked();
    return true;
}

namespace {
// 单轮摘要的输出上限：既限单次成本，也是预算余量闸里"本轮最坏开销"的输出部分
constexpr int kDigestMaxTokens = 1024;

// 摘要保留期双闸：超过 30 天，或全部摘要超出最新 200 条时，最旧的先走。
// 摘要的价值随时效快速衰减；天数清理低频使用者的存量，条数兜底高频场景。
// 触发点：每轮摘要写库后（digestRunOnce）与维护任务（maintenanceRun）。
constexpr int kDigestKeepDays = 30;
constexpr int64_t kDigestKeepMax = 200;

// 暂停态的统一说明：拒绝运行时原样返回；刚跨过失败阈值时接在失败原因后面。
std::string digestSuspendedNote() {
    return "Digest runs are suspended until MiderHive restarts or the digest/LLM settings are "
           "saved again, so no further model calls are made for the same activity.";
}

// 水位推进需要"最大已消费行 +1 秒"：parseIso 解析后加一秒再格式化回平台 ISO。
// 解析失败原样返回（调用方用 max(now, 该值) 兜底）。
std::string isoAdvanceOneSec(const std::string& iso) {
    std::time_t t = 0;
    if (!parseIso(iso, t)) return iso;
    t += 1;
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32] = "";
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}
}  // namespace

// 摘要保留期清理（须持 mutex_）。先按"过时效 OR 挤出条数上限"圈定要删的 uuid，
// 再在一个事务里逐条删向量与正文，审计与删除同事务——删了却查不到谁删的等于
// 静默失败（knowledge.remove 同纪律）。
bool Platform::digestPruneLocked(const std::string& actor, int64_t& deleted, std::string& err) {
    deleted = 0;
    const std::string like = "%\"" + std::string(kDigestTag) + "\"%";
    std::vector<std::string> uuids;
    if (!db_.query(
            "SELECT DISTINCT uuid FROM knowledge_entries WHERE is_latest=1 "
            "AND tags_json LIKE ? ESCAPE '\\' "
            "AND (created_at < ? OR id <= (SELECT COALESCE(MAX(id),0) FROM knowledge_entries "
            "WHERE is_latest=1 AND tags_json LIKE ? ESCAPE '\\') - ?)",
            [&](Stmt& st) {
                st.bind(1, like);
                st.bind(2, isoDaysAgo(kDigestKeepDays));
                st.bind(3, like);
                st.bind(4, kDigestKeepMax);
            },
            [&](Stmt& st) { uuids.push_back(st.text(0)); }, err))
        return false;
    if (uuids.empty()) return true;
    if (!db_.beginImmediate(err)) return false;
    for (const auto& uuid : uuids) {
        // 向量与正文两步各自接住返回值：任一步失败即整体回滚（不留孤儿向量，
        // 也不留"删一半"的半清理状态；audit storage-4 的教训）
        if (!knowledge_.deleteVecsForUuid(uuid, err)) {
            db_.rollback();
            return false;
        }
        if (!db_.query("DELETE FROM knowledge_entries WHERE uuid=?",
                       [&](Stmt& st) { st.bind(1, uuid); }, nullptr, err)) {
            db_.rollback();
            return false;
        }
    }
    deleted = static_cast<int64_t>(uuids.size());
    std::string auditErr;
    AUDIT_OR_FAIL(audit_.log(actor, "digest.prune", std::string(),
                             nlohmann::json{{"deleted", deleted},
                                            {"keep_days", kDigestKeepDays},
                                            {"keep_max", kDigestKeepMax}}
                                 .dump(),
                             auditErr),
                  auditErr);
    if (!db_.commit(err)) {
        db_.rollback();
        return false;
    }
    return true;
}

bool Platform::digestRunOnce(const std::string& actor, std::string& statsJson, std::string& err,
                             std::function<void()>* cancelOut) {
    // 这是三路调用（GUI 手动/调度、HTTP）的共同边界。意外异常转成普通失败，
    // 避免裸线程调用方把进程带走；已知失败路径仍走 impl 的常规状态处理。
    try {
        return digestRunOnceImpl(actor, statsJson, err, cancelOut);
    } catch (const std::exception& e) {
        statsJson.clear();
        err = std::string("unexpected digest failure: ") + e.what();
        return false;
    } catch (...) {
        statsJson.clear();
        err = "unexpected digest failure: unknown exception";
        return false;
    }
}

bool Platform::digestRunOnceImpl(const std::string& actor, std::string& statsJson,
                                 std::string& err, std::function<void()>* cancelOut) {
    // 重入闸（审计 M3）：GUI 调度器/手动按钮/HTTP 端点三路并发各自以为是唯一
    // 调用方——双跑会双倍花费 + 同批料生成两条摘要。Platform 内统一闸。
    if (digestInFlight_.exchange(true)) {
        err = "a digest run is already in progress";
        return false;
    }
    struct BusyGuard {
        std::atomic<bool>& f;
        ~BusyGuard() { f = false; }
    } busyGuard{digestInFlight_};

    ah::llm::LlmConfig cfg;
    std::string watermark;
    std::string language = "auto";
    // 本轮开始的时刻，在取料查询之前取：查询之后才产生的活动 created_at 都不早于
    // 它，留作水位下限，下一轮一定还看得到
    const std::string runStartedAt = nowIso();
    // 预算类跳过同样落一次尝试戳：调度器按尝试戳退避一个完整间隔。不记的话它每
    // 15 分钟回来查一次，超预算的一周会写进近千条 digest.skip 审计
    auto skipForBudget = [&](nlohmann::json stats) {
        std::lock_guard lock(mutex_);
        if (!setSettingLocked("digest_last_attempt_at", runStartedAt, err)) {
            err = "a digest run was skipped for budget reasons, but the run state could not be "
                  "recorded: " +
                  err;
            return false;
        }
        statsJson = stats.dump();
        std::string aerr;
        auditStep(actor, "digest.skip", std::string(), statsJson, aerr);
        return true;
    };
    // ---- 预算闸门（先查后调）：mode 口径超预算 → 跳过，不调 LLM 不花钱 ----
    {
        std::lock_guard lock(mutex_);
        if (refuseIfUnusable(err)) return false;
        if (digestSuspended_) {
            err = "digest runs are suspended: " + digestSuspendReason_ + ". " +
                  digestSuspendedNote();
            return false;
        }
    }
    UsageSummary sum;
    if (!usageSummary(sum, err)) return false;
    const double ratio = sum.budget_mode == kBudgetModeRequests
                             ? (sum.request_budget > 0
                                    ? static_cast<double>(sum.budgeted_calls) / sum.request_budget
                                    : 0.0)
                             : (sum.budget > 0 ? static_cast<double>(sum.budgeted_tokens)
                                                     / sum.budget
                                               : 0.0);
    if (ratio >= 1.0) {
        return skipForBudget({{"skipped_reason", "budget exhausted"},
                              {"budget_mode", sum.budget_mode}});
    }

    // ---- 取料（锁内逐个查）：audit/messages 自水位起，errors 客户端过滤 ----
    // 三条流都是"水位以来最新的 N 条"。N 是单轮摘要的上限，不是分页游标：积压
    // 超过 N 时更早的活动本轮拿不到，stats 里以 activity_truncated 如实标出。
    // （曾把水位只推到"最老的一条已消费行"想留给下一轮——但下一轮取的仍是
    //   "最新 N 条"，于是几乎同一批活动被反复摘要、反复花钱，而更早的那批照样
    //   拿不到。水位必须照常推到最新。）
    constexpr size_t kAuditCap = 200, kMessageCap = 100, kErrorCap = 50;
    std::string lastRunAt;
    std::vector<AuditRecord> audits;
    std::vector<Message> msgs;
    std::vector<ErrorReport> errs;
    std::vector<AgentInfo> agents;
    std::string maxCreated;  // 本轮已消费行的最大 created_at（水位推进用）
    bool truncated = false;  // 至少一条流取到了上限：更早的活动未纳入本轮
    {
        std::lock_guard lock(mutex_);
        std::string qerr;
        // 水位读失败必须中止：读不到时退回"30 天前"，一轮摘要会吞掉 30 天的活动
        // 并且照常花钱
        if (!db_.query("SELECT value FROM settings WHERE key='digest_last_run_at'", nullptr,
                       [&](Stmt& st) { lastRunAt = st.text(0); }, qerr)) {
            err = "cannot read the digest watermark: " + qerr;
            return false;
        }
        watermark = lastRunAt.empty() ? isoDaysAgo(30) : lastRunAt;  // 审计轮转上限 30 天
        // 语言只是呈现偏好，读不到时按 auto，不像水位那样阻塞本轮
        std::string langErr;
        db_.query("SELECT value FROM settings WHERE key='digest_language'", nullptr, // IGNORE: 读失败按 auto 兜底
                  [&](Stmt& st) { language = st.text(0); }, langErr);
        if (language.empty()) language = "auto";
        // 任一路读失败即中止且不动水位：把读失败当成"没有这类活动"的话，水位
        // 照推，那批活动就永久不会再被摘要
        if (!auditList("", "", watermark, static_cast<int>(kAuditCap), audits, qerr,
                       std::string()) ||
            !messageList("", "", "", watermark, static_cast<int>(kMessageCap), msgs, qerr,
                         std::string()) ||
            !errorList("", "", static_cast<int>(kErrorCap), errs, qerr) ||
            !listAgents(agents, qerr)) {
            err = "cannot collect activity for the digest: " + qerr;
            return false;
        }
        // 上限判断必须在过滤之前：被过滤掉的行同样占用了名额
        truncated = audits.size() >= kAuditCap || msgs.size() >= kMessageCap ||
                    errs.size() >= kErrorCap;
        // 自排除：digest 写审计用 actor="user"，且上一轮的水位推进行 created_at
        // 恰等于新水位（>= 会命中）——不排掉的话每轮都把自己的痕迹当新活动，
        // 自激永不停。actor=user 的行全部视为平台自营（摘要只关心 Agent 侧活动）
        for (auto it = audits.begin(); it != audits.end();)
            if (it->actor == "user" || it->action.rfind("digest.", 0) == 0)
                it = audits.erase(it);
            else
                ++it;
        // errorList 没有 since 参数：拉最近 50 条后按 created_at 客户端过滤
        for (auto it = errs.begin(); it != errs.end();)
            if (it->created_at <= watermark)
                it = errs.erase(it);
            else
                ++it;
        for (const auto& r : audits)
            if (r.created_at > maxCreated) maxCreated = r.created_at;
        for (const auto& m : msgs)
            if (m.created_at > maxCreated) maxCreated = m.created_at;
        for (const auto& e : errs)
            if (e.created_at > maxCreated) maxCreated = e.created_at;
    }
    // 活动判断只看三类流（audit/messages/errors）；Agent 状态快照是 prompt
    // 的上下文，不是活动——注册过的 Agent 恒非空，算进去会让"无活动"永假
    const bool hasActivity = !audits.empty() || !msgs.empty() || !errs.empty();
    if (!hasActivity) {
        // 空跑也推进水位：防止水位永不动导致取料越积越多。**保持单调**——取
        // max(旧水位, 本轮开始时刻)：同秒连跑时开始时刻可能小于旧水位（上一轮
        // 已推进到 maxCreated+1s），直接写它会水位倒退、旧料被重吃
        statsJson = nlohmann::json{{"skipped_reason", "no activity"}}.dump();
        std::lock_guard lock(mutex_);
        std::string werr;
        std::string newWatermark = runStartedAt;
        if (newWatermark < watermark) newWatermark = watermark;
        if (!setSettingLocked("digest_last_run_at", newWatermark, werr) ||
            !setSettingLocked("digest_last_status", statsJson, werr)) {
            err = "there was nothing new to summarize, but the run state could not be recorded: " +
                  werr;
            return false;
        }
        // 空跑是一次干净的求值：连续失败计数从这里重新开始（暂停态走不到这一步）
        digestFailures_ = 0;
        return true;
    }

    // ---- 拼 prompt（中文，分节；各字段截断防单条失控）----
    auto cut = [](const std::string& s, size_t n) { return utf8Truncate(s, n); };
    auto minute = [](const std::string& utcIso) {
        return utcIso.size() >= 16 ? utcIso.substr(0, 16) + "Z" : utcIso;
    };
    std::string auditLines, msgLines, errLines, agentLines;
    // 取料是最新在前；prompt 统一反转成旧→新，让模型按时间叙述，而水位逻辑不变。
    for (auto it = audits.rbegin(); it != audits.rend(); ++it)
        auditLines += minute(it->created_at) + " " + cut(it->actor, 40) + " " +
                      cut(it->action, 40) +
                      (it->target.empty() ? "" : " → " + cut(it->target, 60)) + "\n";
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it)
        msgLines += cut(it->sender, 40) + " → " +
                    (it->recipient.empty() ? "(broadcast)" : cut(it->recipient, 40)) + ": " +
                    cut(it->subject, 80) + "\n";
    for (auto it = errs.rbegin(); it != errs.rend(); ++it)
        errLines += minute(it->created_at) + " [" + it->severity + "] " +
                    cut(it->title, 100) + " (" + it->status + ")\n";
    for (const auto& a : agents)
        agentLines += cut(a.name, 40) + " (" + a.status +
                      (a.disabled ? ", disabled" : "") + "): " + cut(a.current_task, 80) + "\n";
    prompts::DigestPromptInput promptInput;
    promptInput.windowStart = watermark;
    promptInput.windowEnd = runStartedAt;
    promptInput.auditLines = auditLines;
    promptInput.messageLines = msgLines;
    promptInput.errorLines = errLines;
    promptInput.agentLines = agentLines;
    promptInput.languageId = prompts::isSupportedDigestLanguage(language) ? language : "auto";
    promptInput.truncated = truncated;
    const prompts::PromptPair prompt = prompts::digestPrompt(promptInput);


    // ---- 预算余量闸（Token 口径）：跑完也不能越线 ----
    // 上面那道闸只看"当前是否已超"，本轮自己就能把用量推过线。请求数口径不需要
    // 这一道：调用数是整数，未超线时本轮恰好 +1，至多贴线。Token 只能估——输入按
    // UTF-8 字节数的一半计（对中文和标点密集的审计行都是高估），输出按上限计。
    // 估高的代价是这一轮不跑，估低的代价是越过用户划的线。
    if (sum.budget_mode != kBudgetModeRequests && sum.budget > 0) {
        const double worstCase = static_cast<double>(prompt.system.size() + prompt.user.size()) / 2.0 +
                             kDigestMaxTokens;
        if (static_cast<double>(sum.budgeted_tokens) + worstCase >
            static_cast<double>(sum.budget)) {
            return skipForBudget({{"skipped_reason", "budget headroom"},
                                  {"budget_mode", sum.budget_mode},
                                  {"worst_case_tokens", static_cast<int64_t>(worstCase)}});
        }
    }

    // ---- 尝试戳：调模型之前先落盘 ----
    // 调度器按它退避一个完整间隔。此前到期判断只看水位，而水位只在成功时推进：
    // 一轮失败之后仍然"到期"，调度器每个 tick（15 分钟）重试一次，与用户设的间隔
    // 无关。失败的调用在服务商那边照样计费，本地却拿不到 usage 无从记账，预算闸门
    // 对这笔开销是盲的。写不进去就不调模型：没有退避保障的那一次调用会被无限重复。
    {
        std::lock_guard lock(mutex_);
        if (!setSettingLocked("digest_last_attempt_at", runStartedAt, err)) {
            err = "cannot record the digest attempt, so the model was not called: " + err;
            return false;
        }
    }

    // ---- 调 LLM（不持锁；maxTokens 限成本——必须经 llmAskOpen 参数在构造前
    // 生效，事后改局部副本是死代码，审计 H2）----
    // 失败收尾：水位不动（这批活动留给下一次尝试），原因写进 digest_last_status 供
    // 界面展示，连续失败计数 +1，达到阈值即暂停。连状态都写不进去时并进 err，
    // 不留"失败了但界面毫无痕迹"的情况。
    auto failRun = [&](const char* what, std::string reason) {
        reason = truncateForAudit(reason);
        bool justSuspended = false;
        {
            std::lock_guard lock(mutex_);
            std::string werr;
            const std::string status =
                nlohmann::json{{"error", reason},
                               {"consecutive_failures", digestFailures_ + 1}}.dump(
                    2, ' ', false, nlohmann::detail::error_handler_t::replace);
            if (!setSettingLocked("digest_last_status", status, werr))
                reason +=
                    " (also: could not record this failure in the digest status: " + werr + ")";
            justSuspended = ++digestFailures_ >= kDigestFailuresBeforeSuspend;
            if (justSuspended) {
                digestSuspended_ = true;
                digestSuspendReason_ = std::string(what) + ": " + reason;
            }
        }
        if (justSuspended) reason += " " + digestSuspendedNote();
        err = reason;
        return false;
    };
    auto client = llmAskOpen(cfg, err, kDigestMaxTokens);
    if (!client) return failRun("the model could not be called", err);
    if (cancelOut) *cancelOut = [c = client.get()] { c->cancel(); };
    err.clear();  // stale-err 纪律
    ah::llm::LlmReply reply = client->complete(
        {ah::llm::LlmMessage{"system", prompt.system}, ah::llm::LlmMessage{"user", prompt.user}}, nullptr,
                                               err);
    if (!err.empty()) return failRun("the model call failed", err);
    if (reply.text.empty())
        return failRun("the model call failed", "the model returned an empty summary");
    // ---- 收尾（持锁）：记账 + 写知识 + 水位/状态 + 审计 + 失败计数 ----
    std::lock_guard lock(mutex_);
    bool dup = false;
    std::string recErr;
    const bool accounted = usage_.report("user", reply.tokensIn, reply.tokensOut, "llm", cfg.model,
                                         "", "", dup, recErr, kUsageSourceLlmDigest);
    KnowledgeEntry entry;
    std::string kerr;
    // 摘要以固定 tag 归档：「查看 digest」的深链靠它过滤；默认视图按它降权
    // （KnowledgeService），保留期清理按它圈定范围（digestPruneLocked）
    const bool written =
        knowledgeCreate("user",
                        prompts::digestTitle(language) + " " + nowIso().substr(0, 16) + "Z",
                        reply.text, {kDigestTag}, prompts::digestTitle(language), {}, "",
                        entry, kerr);
    // 水位只在摘要真正落库后推进：写不进去还推进，这批活动就永远没有摘要
    bool watermarkAdvanced = false;
    std::string werr;
    if (written) {
        // max(本轮开始时刻, 最大已消费行 +1s)。+1s 是因为取料用 >=：水位停在
        // 最大已消费行本身，会把那一秒的行原样再取一遍。代价是一个亚秒级窗口：
        // 与取料查询落在同一秒、且晚于查询产生的行，下一轮看不到（时间戳是秒级，
        // 分不出先后）。要彻底消除需要改成按行 id 的游标。
        std::string newWatermark = runStartedAt;
        if (!maxCreated.empty()) {
            const std::string past = isoAdvanceOneSec(maxCreated);
            if (past > newWatermark) newWatermark = past;
        }
        watermarkAdvanced = setSettingLocked("digest_last_run_at", newWatermark, werr);
    }
    // 连续失败计数：保存失败累加（阈值 kDigestFailuresBeforeSuspend）；水位写失败
    // 直接暂停——摘要存下了却记不住"摘要到哪了"，下一轮必然把这批再摘要、再付一次
    bool justSuspended = false;
    if (written && watermarkAdvanced) {
        digestFailures_ = 0;
    } else {
        ++digestFailures_;
        const bool watermarkLost = written && !watermarkAdvanced;
        if (watermarkLost || digestFailures_ >= kDigestFailuresBeforeSuspend) {
            justSuspended = digestSuspended_ = true;
            digestSuspendReason_ =
                watermarkLost
                    ? "the summary was saved but its watermark could not be advanced: " + werr
                    : "the summary could not be saved to the knowledge base: " +
                          truncateForAudit(kerr);
        }
    }
    // 保留期清理：新摘要落库即顺带清走过时效的旧摘要。失败不改变"摘要已生成
    // 并保存"的结果（与记账/状态写入同一警告纪律），但要让人看见。
    int64_t digestPruned = 0;
    bool pruneOk = true;
    std::string pruneErr;
    if (written && watermarkAdvanced) pruneOk = digestPruneLocked(actor, digestPruned, pruneErr);
    statsJson =
        nlohmann::json{{"generated", written},
                       {"tokens_in", reply.tokensIn},
                       {"tokens_out", reply.tokensOut},
                       {"truncated", reply.truncated},
                       {"activity_truncated", truncated},
                       {"accounted", accounted},
                       {"watermark_advanced", watermarkAdvanced},
                       {"digest_pruned", digestPruned},
                       {"consecutive_failures", digestFailures_},
                       {"suspended", digestSuspended_},
                       {"knowledge_uuid", written ? entry.uuid : std::string()},
                       {"error", written ? std::string() : truncateForAudit(kerr)}}
            .dump(2, ' ', false, nlohmann::detail::error_handler_t::replace);
    std::string serr;
    const bool statusRecorded = setSettingLocked("digest_last_status", statsJson, serr);
    std::string aerr;
    auditStep(actor, "digest.run", written ? entry.uuid : std::string(), statsJson, aerr);

    if (!written) {
        err = "the summary was generated but could not be saved to the knowledge base: " + kerr +
              " (the watermark was not advanced, so this activity is summarized again next time)";
        if (justSuspended) err += " " + digestSuspendedNote();
        return false;
    }
    if (!watermarkAdvanced) {
        err = "the summary was generated and saved, but its watermark could not be advanced: " +
              werr + " " + digestSuspendedNote();
        return false;
    }
    // 以下两项不改变"摘要已生成并保存"这个结果，但必须让调用方看见
    if (!accounted)
        err = "the summary was generated, but its token usage was not recorded: " + recErr;
    if (!statusRecorded)
        err += (err.empty() ? std::string() : "; ") +
               "the run status could not be recorded: " + serr;
    if (!pruneOk)
        err += (err.empty() ? std::string() : "; ") +
               "old digest entries could not be pruned: " + pruneErr;
    return true;
}

// ---------------- 操作日志 ----------------

bool Platform::auditList(const std::string& actorFilter, const std::string& actionFilter,
                         const std::string& sinceIso, int limit, std::vector<AuditRecord>& out,
                         std::string& err, const std::string& viewer) {
    std::lock_guard lock(mutex_);
    if (faultActive(Fault::AuditList)) { err = "injected fault: audit unavailable"; return false; }
    return audit_.list(actorFilter, actionFilter, sinceIso, limit, out, err, viewer);
}

// ---------------- 运维：维护 / 备份恢复 ----------------

bool Platform::maintenanceRun(const std::string& actor, std::string& statsJson, std::string& err) {
    std::lock_guard lock(mutex_);
    int64_t deletedAudit = 0, deletedErrors = 0;
    // 每条清理都必须接住返回值，并在**该语句成功之后立刻**取变更数：
    // sqlite3_changes64() 反映的是"最近一条语句"，此前三条 DELETE 的返回值全被丢弃，
    // 于是"删了 0 条"和"删除失败"给出完全相同的统计（0）且照样返回 true。
    auto cleanup = [&](const std::string& sql, const std::function<void(Stmt&)>& bind,
                       int64_t& counter) -> bool {
        if (!db_.query(sql, bind, nullptr, err)) return false;
        counter += sqlite3_changes64(db_.handle());
        return true;
    };
    // 审计轮转：保留 30 天且最多 10 万条（created_at 与 nowIso 同格式，直接字符串比较）
    if (!cleanup("DELETE FROM audit_log WHERE created_at < ?",
                 [&](Stmt& st) { st.bind(1, isoDaysAgo(30)); }, deletedAudit))
        return false;
    if (!cleanup("DELETE FROM audit_log WHERE id <= (SELECT COALESCE(MAX(id),0) FROM audit_log) - ?",
                 [](Stmt& st) { st.bind(1, static_cast<int64_t>(100000)); }, deletedAudit))
        return false;
    // 已解决错误归档清理：解决超过 30 天的移出主表
    if (!cleanup(
            "DELETE FROM errors WHERE status='resolved' AND resolved_at IS NOT NULL AND resolved_at < ?",
            [&](Stmt& st) { st.bind(1, isoDaysAgo(30)); }, deletedErrors))
        return false;

    // 摘要保留期兜底：即使自动摘要已停用，历史存量也能在下次维护时走完清理。
    // 删除与审计同事务（digestPruneLocked），失败即整体失败——与上方两条清理
    // 同一纪律：不能"清了一半"还不让调用方知道。
    int64_t deletedDigests = 0;
    if (!digestPruneLocked(actor, deletedDigests, err)) return false;

    bool vacuumed = false;
    if (deletedAudit > 0 || deletedErrors > 0 || deletedDigests > 0) {
        vacuumed = db_.execScript("VACUUM;", err);
    }
    statsJson = nlohmann::json{{"deleted_audit", deletedAudit},
                               {"deleted_errors", deletedErrors},
                               {"deleted_digests", deletedDigests},
                               {"vacuumed", vacuumed}}.dump();
    if (deletedAudit > 0 || deletedErrors > 0 || deletedDigests > 0) {
        // IGNORE: 维护自身的留痕失败不改判定——清理已经完成且统计已如实返回；
        // 这里返回 false 会让调用方以为"没清掉"，而事实上已经清掉了。
        std::string maintAuditErr;
        audit_.log(actor, "system.maintenance", std::string(), statsJson, maintAuditErr);
    }
    return true;
}

bool Platform::backupCreate(std::string& outPath, std::string& err) {
    std::lock_guard lock(mutex_);
    // VACUUM INTO 生成一致性好、含 WAL 已提交数据的独立快照文件。
    // 名字粒度是**秒**，而 VACUUM INTO 遇到已存在的输出文件会直接失败
    // （"output file already exists"）——同一秒内连点两次"立即备份"就会撞名。
    // 撞名时补一个短后缀保证唯一（用户视角是"第二次备份也能成功"，而不是一句
    // 语焉不详的 SQLite 报错）。
    std::string name = "platform-" + nowIso() + ".db";
    for (auto& ch : name)
        if (ch == ':') ch = '-';
    auto pathFor = [&](const std::string& n) {
        return home_dir_ + "/backup/" + n;
    };
    std::error_code ec;
    for (int attempt = 0; attempt < 10; ++attempt) {
        const std::string candidate =
            attempt == 0 ? name
                         : name.substr(0, name.size() - 3) + "-" + randomHex(3) + ".db";
        const std::string candidatePath = pathFor(candidate);
        if (fs::exists(fsPath(candidatePath), ec)) continue;
        outPath = candidatePath;
        name = candidate;
        break;
    }
    if (outPath.empty()) {
        err = "cannot allocate a unique backup file name";
        return false;
    }
    std::string escaped;
    for (char ch : outPath) {
        escaped += ch;
        if (ch == '\'') escaped += '\'';
    }
    if (!db_.execScript("VACUUM INTO '" + escaped + "';", err)) return false;
    // 备份含完整协作数据，POSIX 下必须 0600；chmod 失败时如实返回失败，
    // 不能让用户以为备份是私密的（文件已经落盘，可自行检查）。
    if (!setPrivateFilePermissions(outPath)) {
        err = "cannot restrict backup file permissions: " + outPath;
        return false;
    }
    // IGNORE: 元操作留痕——备份**文件已经落盘**，此时审计失败再返回 false 会让调用方
    // 以为"没备份成功"（实际有），反而诱导重复备份；失败原因保留在局部变量里。
    // 备份文件本身在 backup/ 目录可自证，不依赖审计行。
    std::string backupAuditErr;
    audit_.log("zcode", "system.backup", name, nlohmann::json{{"file", name}}.dump(),
               backupAuditErr);
    return true;
}

bool Platform::backupList(std::vector<std::string>& out, std::string& err) {
    std::lock_guard lock(mutex_);
    out.clear();
    std::error_code ec;
    const fs::path dir = fsPath(home_dir_ + "/backup");
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".db")
            out.push_back(pathToUtf8(entry.path().filename()));
    }
    if (ec) { err = "cannot list backup dir: " + ec.message(); return false; }
    std::sort(out.rbegin(), out.rend());  // 新的在前
    return true;
}

bool Platform::backupRestore(const std::string& name, std::string& err) {
    std::lock_guard lock(mutex_);
    if (name.empty() || name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos || name.find("..") != std::string::npos) {
        err = "invalid backup name";
        return false;
    }
    const std::string src = home_dir_ + "/backup/" + name;
    if (!fs::exists(fsPath(src))) { err = "backup not found: " + name; return false; }
    {
        std::ifstream in(fsPath(src), std::ios::binary);
        char header[16] = {0};
        in.read(header, 15);
        if (std::string(header) != "SQLite format 3") {
            err = "not a valid sqlite backup file";
            return false;
        }
    }
    // 恢复前先看备份文件的库结构版本：与 bootstrap 同一道门——来自更新版本的备份
    // 拒绝恢复（覆盖当前库之后本程序无法正确解读它，等于把好库换成读不了的库）。
    {
        sqlite3* probe = nullptr;
        if (sqlite3_open_v2(src.c_str(), &probe, SQLITE_OPEN_READONLY, nullptr) !=
            SQLITE_OK) {
            err = "cannot open backup file: " + name;
            if (probe) sqlite3_close(probe);
            return false;
        }
        int64_t backupVersion = 0;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(probe, "PRAGMA user_version", -1, &st, nullptr) == SQLITE_OK &&
            st != nullptr && sqlite3_step(st) == SQLITE_ROW)
            backupVersion = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        sqlite3_close(probe);
        if (backupVersion > kSchemaVersion) {
            err = "backup was created by a newer MiderHive (schema version " +
                  std::to_string(backupVersion) + " > " + std::to_string(kSchemaVersion) +
                  "); refusing to restore";
            return false;
        }
    }
    // 关闭连接（自动 checkpoint WAL）→ 覆盖 → 重开
    //
    // 这一段是"库已关、必须重开"的危险窗口：任何一步失败，如果就这么返回，调用方
    // 会继续拿着一个 db_ 已关闭的 Platform 跑——面板刷新、心跳、HTTP 全部静默失效，
    // 而界面上只有一个"恢复失败"的提示。因此在窗口内失败时按优先级做两件事：
    //   1) 尝试把旧的库文件放回去并重开（补偿），失败也无妨，只要重新 open 成功；
    //   2) 都失败就把平台标记为不可用（usable_ = false），HTTP 统一 503、界面强制提示重启。
    // 路径保持 UTF-8 字符串；fs 调用一律经 fsPath（同 bootstrap 的说明）
    const std::string livePath = home_dir_ + "/platform.db";
    const std::string prePath = home_dir_ + "/platform.db.before-restore";
    const std::string prevPath = home_dir_ + "/platform.db.before-restore.previous";
    std::error_code ec;
    // 顺序是硬约束：**必须先关连接**。Windows 上 SQLite 还持有 platform.db 句柄时
    // fs::rename 会直接失败（实测："The process cannot access the file because it is
    // being used by another process"），而关连接同时会把 WAL checkpoint 回主库。
    db_.close();
    // 旧库改名留底：copy_file(overwrite) 中途失败会留下半截文件，那时旧库还在
    // .before-restore 里，能原样放回去。
    //
    // 留底轮转（而不是删除）：prePath 若已存在，说明上一次恢复失败且补偿也没成功
    // （usable_=false 那条路径会**故意**留下它）——那是用户原始数据的最后一份救援副本。
    // 用户重启后重试恢复是最常见的动作，无条件 fs::remove(prePath) 会把这份副本静默
    // 删掉。因此先把旧留底转存为 .previous（保持至多两代：本次 + 上次），再留新的底。
    fs::remove(fsPath(prevPath), ec);   // 丢弃更老的一代（保底两代，不无限增长）
    ec.clear();
    fs::rename(fsPath(prePath), fsPath(prevPath), ec);  // prePath 不存在属正常（上次恢复成功已清理）
    ec.clear();
    fs::rename(fsPath(livePath), fsPath(prePath), ec);
    if (ec) {
        // 连留底都做不到：没动过任何文件，直接把连接开回去即可（平台仍可用）。
        // 注意必须重新注册 vec0——sqlite3_vec_init 是按**连接**生效的，新连接上
        // 不认识 vec0，随后任何语义检索/向量写入都会报 "no such module: vec0"。
        std::string reopenErr;
        if (db_.open(livePath, reopenErr)) {
            sqlite3_vec_init(db_.handle(), nullptr, nullptr);
        } else {
            usable_ = false;
        }
        err = "cannot stash current database: " + ec.message();
        return false;
    }

    auto bail = [&](const std::string& why) -> bool {
        // 关键：先关掉"可能已经打开但不可信"的连接。失败点可能是 open 之后
        // （initStoreLocked 失败），此时句柄还开着——不关就 rename 不动（Windows 占用）
        // 且随后的 open 也会失败，补偿等于白做（实测：平台被误判为不可用）。
        db_.close();
        // 补偿：把旧库放回原位并重开；成功则平台仍可用（数据回到恢复前的样子）。
        // 同时清掉同名的 -wal/-shm：库文件是被整体换掉的，旧 WAL 的头部序列号与新主库
        // 对不上，留着只会让 SQLite 走一次不确定的 WAL 恢复。
        std::error_code rec;
        fs::remove(fsPath(livePath), rec);
        rec.clear();
        fs::remove(fsPath(livePath + "-wal"), rec);
        fs::remove(fsPath(livePath + "-shm"), rec);
        rec.clear();
        fs::rename(fsPath(prePath), fsPath(livePath), rec);
        std::string reopenErr;
        if (!rec && db_.open(livePath, reopenErr)) {
            // sqlite3_vec_init 是按连接生效的：补偿用的新连接必须重新注册 vec0，
            // 否则平台"看起来可用"，而向量写入与语义检索全都报 no such module: vec0。
            sqlite3_vec_init(db_.handle(), nullptr, nullptr);
            err = why + " (your previous database was left untouched)";
            return false;
        }
        usable_ = false;
        // 指明留底位置：这是用户原始数据的手工救援路径，不能让人猜文件在哪
        err = why + "; the data store is now unusable - restart MiderHive "
              "(your previous database was kept as " + prePath + ")";
        return false;
    };

    ec.clear();
    fs::copy_file(fsPath(src), fsPath(livePath), fs::copy_options::overwrite_existing, ec);
    if (ec) return bail("copy failed: " + ec.message());
    if (!db_.open(livePath, err)) return bail("cannot reopen database: " + err);
    // 与启动完全同一套初始化：版本门、schema、迁移、vec/FTS。
    // 少了这一步，恢复出来的旧库不会重新打上 user_version——"拒绝更新版本库"那道门
    // 在恢复路径上就是空的（此前只跑了 initVectorStore/initSearchIndex）。
    if (!initStoreLocked(err)) return bail("initializing the restored database failed: " + err);
    // 成功：丢弃**本次**留底。不动 .previous——那可能是更早一次失败留下的救援副本，
    // 用户此刻刚恢复成功，删掉它没有任何收益，轮转逻辑会在下次恢复时自然处理。
    fs::remove(fsPath(prePath), ec);
    // IGNORE: 元操作留痕——库已被替换并重开，此时审计失败不能再"撤销恢复"
    // （把旧库换回去是更危险的操作）；失败原因留在局部变量里。
    std::string restoreAuditErr;
    audit_.log("zcode", "system.restore", name, nlohmann::json{{"file", name}}.dump(),
               restoreAuditErr);
    return true;
}

// ---------------- HTTP ----------------

bool Platform::startHttpServer(int port, std::string& err) {
    std::lock_guard lock(mutex_);
    if (http_ && http_->running()) return true;
    http_ = std::make_unique<HttpServer>(*this);
    return http_->start(port, err);
}

void Platform::stopHttpServer() {
    // 同 shutdown：取出后锁外停止，避免与在途请求互相等待
    std::unique_ptr<HttpServer> http;
    {
        std::lock_guard lock(mutex_);
        http = std::move(http_);
    }
    if (http) http->stop();
}

int Platform::httpPort() const {
    std::lock_guard lock(mutex_);
    return http_ ? http_->port() : 0;
}

bool Platform::httpRunning() const {
    std::lock_guard lock(mutex_);
    return http_ && http_->running();
}

Diagnostics Platform::diagnostics() {
    // 全程持锁：探测只读（临时探针文件写完即删），避免并发下互相踩踏
    std::lock_guard lock(mutex_);
    Diagnostics d;
    d.home_dir = home_dir_;
    d.store_unusable = !usable_;
    d.port = http_ ? http_->port() : 0;
    d.http_running = http_ && http_->running();

    // 数据目录可写：写探针文件再删（目录不存在则先补建——bootstrap 本应建好）
    {
        std::error_code ec;
        fs::create_directories(fsPath(home_dir_), ec);
        const std::string probe = home_dir_ + "/.diag-probe";
        bool ok = false;
        {
            std::ofstream out(fsPath(probe), std::ios::trunc);
            ok = static_cast<bool>(out);
        }
        if (ok) fs::remove(fsPath(probe), ec);
        d.home_writable = ok;
    }

    // 数据库可读且核心表存在（bootstrapped_ 之外再做一次实际查询，防"假在跑"）
    {
        std::string qerr;
        int64_t n = -1;
        const bool ok = db_.query("SELECT COUNT(*) FROM settings", nullptr,
                                  [&](Stmt& st) { n = st.i64(0); }, qerr);
        d.db_ok = bootstrapped_ && ok && n >= 0;
    }

    // 明文密钥缓存：可读性 + 已注册 Agent 的条目覆盖（缺失=密钥不可恢复，修复=轮换）
    {
        std::vector<AgentInfo> agents;
        std::string aerr;
        if (!agents_.listAgents(agents, aerr)) agents.clear();
        const std::string keyPath = home_dir_ + "/config/agents.json";
        nlohmann::json j;
        bool readable = false;
        {
            std::ifstream in(fsPath(keyPath));
            if (in) {
                j = nlohmann::json::parse(in, nullptr, false);
                readable = !j.is_discarded() && j.is_object();
            }
        }
        d.agents_json_readable = readable;
        for (const auto& a : agents) {
            const bool hasKey = readable && j.contains(a.name) && j[a.name].is_string() &&
                                !j[a.name].get<std::string>().empty();
            if (!hasKey) d.keyfile_missing.push_back(a.name);
        }
    }
    return d;
}

}  // namespace ah

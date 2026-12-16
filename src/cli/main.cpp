// agent-cli：Agent 侧命令行客户端，演示/调试 HTTP API 的全部能力。
// 用法见 README.md 与 docs/api.md。
#include <httplib.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#endif
#include <cctype>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "core/integrations.hpp"  // 接入配置的生成/写入（与 GUI 共用同一实现）
#include "core/platform.h"        // defaultHomeDir
#include "core/services/knowledge_service.h"  // isValidEmbeddingDim
#include "core/util.h"            // envOr

using nlohmann::json;

namespace {

// 查询参数百分号编码：中文/空格/& 等字符安全进入 URL
std::string urlEncode(const std::string& v) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : v) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

// 数字选项容错解析：非法输入回落默认值，不崩进程
long long toInt(const std::string& s, long long def) {
    try {
        size_t pos = 0;
        long long v = std::stoll(s, &pos);
        if (pos != s.size()) return def;
        return v;
    } catch (...) {
        return def;
    }
}

// 宽松 JSON 解析：失败返回 discarded，由调用方给出友好错误
json parseJsonLenient(const std::string& s) {
    return json::parse(s, nullptr, false);
}

// 调 OpenAI 兼容的嵌入端点取向量（--embed-url / knowledge add --embed-url）。
//
// 边界说明：端点由**用户显式给出**（本机 Ollama / LM Studio 等 http 服务是主流用法），
// 因此这里不做 SSRF 白名单——那是"平台本体不被诱导出站"的防护（core/http/url_guard.h），
// 与用户显式配置自己的嵌入服务是两件事。平台本体依然零出站。
// 仅支持 http://：本构建的 cpp-httplib 未启用 TLS，https 会明确报错而不是静默失败。
bool fetchEmbedding(const std::string& url, const std::string& model, const std::string& text,
                    std::string& outJson, std::string& err) {
    if (url.rfind("https://", 0) == 0) {
        err = "https is not supported by this build (cpp-httplib is compiled without TLS); "
              "use an http endpoint such as http://127.0.0.1:11434/v1/embeddings";
        return false;
    }
    if (url.rfind("http://", 0) != 0) {
        err = "url must start with http://";
        return false;
    }
    std::string rest = url.substr(7);
    const size_t slash = rest.find('/');
    const std::string authority = rest.substr(0, slash);
    const std::string path = slash == std::string::npos ? "/v1/embeddings" : rest.substr(slash);
    std::string host = authority;
    int port = 80;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        host = authority.substr(0, colon);
        const std::string portStr = authority.substr(colon + 1);
        try {
            size_t pos = 0;
            port = std::stoi(portStr, &pos);
            if (pos != portStr.size() || port <= 0 || port > 65535)
                throw std::invalid_argument("port");
        } catch (...) {
            err = "invalid port in url";
            return false;
        }
    }
    if (host.empty()) { err = "missing host in url"; return false; }

    httplib::Client cli("http://" + host + ":" + std::to_string(port));
    cli.set_connection_timeout(5, 0);
    // 本机模型首次加载可能几秒到几十秒，读取超时给足
    cli.set_read_timeout(120, 0);
    httplib::Headers headers;
    if (const char* k = std::getenv("MIDERHIVE_EMBED_KEY"); k && *k)
        headers.emplace("Authorization", std::string("Bearer ") + k);
    json body = {{"input", text}};
    if (!model.empty()) body["model"] = model;
    auto res = cli.Post(path, headers, body.dump(), "application/json");
    if (!res) {
        err = "cannot reach embedding endpoint (" + host + ":" + std::to_string(port) +
              "): " + httplib::to_string(res.error());
        return false;
    }
    if (res->status < 200 || res->status >= 300) {
        err = "embedding endpoint returned HTTP " + std::to_string(res->status) + ": " +
              res->body.substr(0, 200);
        return false;
    }
    json r = json::parse(res->body, nullptr, false);
    if (r.is_discarded()) { err = "embedding endpoint returned non-JSON body"; return false; }
    json vec;
    if (r.is_object() && r.contains("data") && r["data"].is_array() && !r["data"].empty() &&
        r["data"][0].is_object() && r["data"][0].contains("embedding"))
        vec = r["data"][0]["embedding"];                       // OpenAI 兼容形状
    else if (r.is_object() && r.contains("embedding"))
        vec = r["embedding"];                                   // 简化形状
    if (!vec.is_array() || vec.empty()) {
        err = "no embedding array in response (expected OpenAI /v1/embeddings shape)";
        return false;
    }
    const int dim = static_cast<int>(vec.size());
    if (!ah::isValidEmbeddingDim(dim)) {
        err = "embedding dimension " + std::to_string(dim) + " not supported (64..4096)";
        return false;
    }
    for (const auto& v : vec)
        if (!v.is_number()) { err = "embedding array must contain numbers only"; return false; }
    outJson = vec.dump();
    return true;
}

struct Args {
    std::vector<std::string> pos;
    std::map<std::string, std::string> opts;   // 子命令选项（第一个位置参数之后）
    std::map<std::string, std::string> gopts;  // 全局选项（命令之前），如 --name/--key
};

Args parseArgs(int argc, char** argv) {
    Args a;
    bool afterCmd = false;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if (s.rfind("--", 0) == 0) {
            std::string key = s.substr(2);
            auto& target = afterCmd ? a.opts : a.gopts;
            if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
                target[key] = argv[++i];
            } else {
                target[key] = "true";
            }
        } else {
            a.pos.push_back(s);
            afterCmd = true;
        }
    }
    return a;
}


// miderhive-mcp 缺省命令：与 agent-cli 同目录。argv0/selfDir 是 UTF-8 字节，
// 必须经 fsPath 宽转换再取父目录——窄构造按 ANSI 代码页解释，中文目录名会被
// GBK 两两配对吞掉分隔符（静默指错）甚至直接崩溃（审计 mcp-cli-2）。
std::string defaultMcpCommand(const std::string& argv0,
                              const std::string& selfDirFallback) {
    namespace fs = std::filesystem;
#ifdef _WIN32
    const char* mcpName = "miderhive-mcp.exe";
#else
    const char* mcpName = "miderhive-mcp";
#endif
    fs::path base = ah::fsPath(argv0).parent_path();
    if (base.empty()) base = ah::fsPath(selfDirFallback);
    if (base.empty()) return {};
    return ah::pathToUtf8(base / mcpName);
}

std::string readMasterKeyFromDisk() {
    std::ifstream in(ah::fsPath(ah::defaultHomeDir() + "/config/master.key"));
    std::string k;
    if (in) std::getline(in, k);
    return k;
}

// 连接端口：命令行 --port N 优先，其次环境变量链，最后 8787。
// 此前帮助文本一直宣告 --port，代码却从未读取——多实例场景（第二实例必须换端口）
// 下按帮助传参会被静默忽略、连到错误实例。端口非法立即退出 2，绝不静默忽略。
std::string resolvePort(const Args& a) {
    // --port 写在命令后（register --name X --port 9000 这类自然写法）会被
    // parseArgs 归入子命令选项而此前只读 gopts——静默忽略并连到默认实例
    // （audit mcp-cli-4，多实例场景有真实副作用）。两处都查，前置优先。
    const std::string portArg =
        a.gopts.count("port") ? a.gopts.at("port")
                              : (a.opts.count("port") ? a.opts.at("port") : "");
    std::string port = !portArg.empty()
                           ? portArg
                           : ah::envOr({"MIDERHIVE_PORT", "AGENTHIVE_PORT", "ZCODE_PLATFORM_PORT"},
                                       "8787");
    bool ok = !port.empty();
    for (char c : port)
        if (c < '0' || c > '9') ok = false;
    if (ok) {
        const long v = std::strtol(port.c_str(), nullptr, 10);
        if (v < 1 || v > 65535) ok = false;
    }
    if (!ok) {
        std::cerr << "invalid port: " << port << " (expected 1..65535, from --port or MIDERHIVE_PORT)\n";
        std::exit(2);
    }
    return port;
}

// 连接端口（与 Client 同一解析链）；写入接入片段时带上，miderhive-mcp 只从
// 环境变量读端口——平台跑在自定义端口时片段必须显式携带（audit integrations-4）
static int resolvedPort(const Args& a) {
    const std::string p = resolvePort(a);
    return static_cast<int>(std::strtol(p.c_str(), nullptr, 10));
}

struct Client {
    httplib::Client http;
    std::string name;
    std::string key;
    std::string masterKey;

    explicit Client(const Args& a)
        : http("http://127.0.0.1:" + resolvePort(a)),
          name(a.gopts.count("name")
                   ? a.gopts.at("name")
                   : ah::envOr({"MIDERHIVE_AGENT_NAME", "AGENTHIVE_AGENT_NAME",
                                "ZCODE_AGENT_NAME"})),
          key(a.gopts.count("key")
                  ? a.gopts.at("key")
                  : ah::envOr({"MIDERHIVE_AGENT_KEY", "AGENTHIVE_AGENT_KEY", "ZCODE_AGENT_KEY"})),
          masterKey(a.gopts.count("master-key")
                        ? a.gopts.at("master-key")
                        : ah::envOr({"MIDERHIVE_MASTER_KEY", "AGENTHIVE_MASTER_KEY",
                                     "ZCODE_PLATFORM_MASTER_KEY"},
                                    readMasterKeyFromDisk())) {}

    json call(const std::string& method, const std::string& path, const json* body,
              bool needsAgent) {
        httplib::Headers headers;
        if (needsAgent) {
            if (name.empty() || key.empty()) {
                json err{{"code", -1},
                         {"message",
                          "missing --name/--key (or MIDERHIVE_AGENT_NAME/MIDERHIVE_AGENT_KEY)"},
                         {"data", nullptr}};
                return err;
            }
            headers.emplace("X-Agent-Name", name);
            headers.emplace("X-Api-Key", key);
        }
        if (!masterKey.empty()) headers.emplace("X-Master-Key", masterKey);

        std::string payload = body ? body->dump() : "";
        httplib::Result res;
        if (method == "GET") res = http.Get(path, headers);
        else if (method == "POST") res = http.Post(path, headers, payload, "application/json");
        else if (method == "PUT") res = http.Put(path, headers, payload, "application/json");
        else { return json{{"code", -1}, {"message", "bad method"}, {"data", nullptr}}; }

        if (!res) {
            return json{{"code", -1},
                        {"message", "cannot reach platform: " +
                                        httplib::to_string(res.error())},
                        {"data", nullptr}};
        }
        auto parsed = json::parse(res->body, nullptr, false);
        if (parsed.is_discarded())
            return json{{"code", res->status}, {"message", res->body}, {"data", nullptr}};
        return parsed;
    }
};

int usage() {
    std::cout <<
        "agent-cli: MiderHive 多 Agent 协作平台命令行客户端（适用于任意 AI Agent）\n"
        "全局选项需放在命令之前: agent-cli --name X --key K [--master-key M] [--port N] <命令> ...\n"
        "环境: MIDERHIVE_AGENT_NAME MIDERHIVE_AGENT_KEY MIDERHIVE_MASTER_KEY MIDERHIVE_PORT\n"
        "      （旧 AGENTHIVE_* / ZCODE_* 环境变量名仍兼容识别）\n"
        "\n"
        "命令:\n"
        "  connect-snippet --tool T [--command C] [--name N] [--key K]\n"
        "                                 生成该工具的接入配置片段（stdout；不连平台）\n"
        "  apply-config  --tool T (--path P | --dir D) [--command C] [--name N] [--key K]\n"
        "  auto-connect  [--master-key M] [--dir D] [--dry-run]        批量接入所有已安装未接入的工具\n"
        "                                 把配置写进指定文件 / 指定根目录下的约定位置\n"
        "                                 （--dir 时 claude-code 写 <dir>/.mcp.json；不连平台）\n"
        "  embed         --url U --text T [--model M]\n"
        "                                 调 OpenAI 兼容嵌入端点，输出向量 JSON（不连平台；\n"
        "                                 密钥走环境变量 MIDERHIVE_EMBED_KEY；仅支持 http://）\n"
        "  register --name X [--role member]              注册新 Agent（需 --master-key 或环境变量）\n"
        "  heartbeat                    [--task \"...\"]                 心跳 + 当前任务\n"
        "  agents [remove --name N] [disable --name N] [enable --name N]\n"
        "                                 协作者列表 / 移除 / 禁用启用接入（管理操作需主密钥）\n"
        "  gate close|open                全局接入总闸：一键断开/恢复所有普通 Agent\n"
        "                                 （主密钥；管理者与 zcode-agent 豁免）\n"
        "  digest run                     手动跑一轮摘要沉淀：LLM 整理近期活动写入知识库\n"
        "                                 （主密钥；受预算闸门约束，超预算自动跳过）\n"
        "  memory get                   [--section S]                 读取用户记忆（启动时必查）\n"
        "  memory set    --section S --key K --value V               写入用户记忆（生成新版本）\n"
        "  memory history --section S --key K                        查看某条记忆的历史版本\n"
        "  knowledge add   --title T --content C [--tag A]... [--category C] [--embedding-file J]\n"
        "                  [--embed-url U [--embed-model M]] [--embedder NAME]\n"
        "                  （提供 embedding 时必须以 --embedder 或 --embed-model 声明来源模型）\n"
        "  knowledge search --q Q [--mode keyword|semantic] [--tag A]\n"
        "                  [--embed-url U [--embed-model M]]   语义检索用同一模型算查询向量\n"
        "  knowledge get   --uuid U                    knowledge versions --uuid U\n"
        "  knowledge version --uuid U --content C [--title T]\n"
        "  skills register --name N --description D [--category C] [--schema-file F]\n"
        "  skills list     [--category C] [--owner O]    skills get --name N\n"
        "  skills invoke   --name N [--params-json J] [--status success|failed]\n"
        "                  [--result R] [--duration-ms M] [--tokens-in I] [--tokens-out O]\n"
        "  message send   --kind note|question|task [--to X] [--subject S] --body B\n"
        "  message inbox  [--kind K] [--status S]     message reply --uuid U --body B\n"
        "  message status --uuid U --status read|accepted|done|declined\n"
        "  error report   --title T --detail D [--severity S] [--source S] [--stack S]\n"
        "  usage report   --tokens-in I --tokens-out O [--type T] [--model M] [--ref R]\n"
        "  usage daily    [--days N]                usage models（按模型累计）\n"
        "  usage summary                budget get / budget set --value N(主密钥)\n"
        "  audit          [--actor A] [--action A] [--limit N]\n";
    // 帮助文本经由"未知命令 / 未知子命令 / 缺必选参数"路径返回时，退出码必须是
    // 非零（2，与 connect-snippet 的参数错误一致）——否则自动化脚本按 $?==0 把
    // 打错的命令当成执行成功。无参数显式要帮助的路径单独 return 0。
    return 2;
}

}  // namespace

#ifdef _WIN32
// argv 的正确形态是 UTF-16（wmain）；转成 UTF-8 供 JSON 使用，任何字符都不丢。
// （若用 ANSI 版 main，CRT 会先把参数转成本机代码页，GBK 外字符在入口即丢失）
static std::string utf16ToUtf8(const wchar_t* w, int wlen) {
    if (wlen <= 0) return {};
    int ulen = WideCharToMultiByte(CP_UTF8, 0, w, wlen, nullptr, 0, nullptr, nullptr);
    std::string u(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, wlen, u.data(), ulen, nullptr, nullptr);
    while (!u.empty() && u.back() == '\0') u.pop_back();
    return u;
}

// 自己（agent-cli）的真实所在目录：从 PATH 启动时 argv[0] 只是裸文件名不带目录，
// 直接拼出来的 command 是相对路径，写进配置后客户端会找不到。必须取模块真实路径。
static std::string selfDir() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    namespace fs = std::filesystem;
    return ah::pathToUtf8(std::filesystem::path(buf).parent_path());
}

int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> argStore;
    std::vector<const char*> argPtrs;
    argStore.reserve(static_cast<size_t>(argc));
    argPtrs.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        argStore.push_back(utf16ToUtf8(argv[i], static_cast<int>(wcslen(argv[i]))));
        argPtrs.push_back(argStore.back().c_str());
    }
    char** utf8Argv = const_cast<char**>(argPtrs.data());
    const std::string argv0 = argc > 0 ? (utf8Argv[0] ? utf8Argv[0] : "") : "";
    Args a = parseArgs(argc, utf8Argv);
#else
static std::string selfDir() { return {}; }  // POSIX：argv0 通常自带路径，无需额外兜底
int main(int argc, char** argv) {
    const std::string argv0 = argc > 0 ? (argv[0] ? argv[0] : "") : "";
    Args a = parseArgs(argc, argv);
#endif
    if (a.pos.empty()) {
        usage();
        return 0;  // 无参数 = 显式要帮助，不算错误
    }

    const std::string cmd = a.pos[0];

    // ---- 离线命令：接入配置的生成与写入（不连平台）----
    // 与 GUI 共用 core/integrations.hpp 的同一份实现：向导生成什么，命令行就给什么，
    // 脚本（scripts/verify_clients.py）断言的也是它。
    if (cmd == "connect-snippet" || cmd == "apply-config") {
        std::string tool =
            a.opts.count("tool") ? a.opts.at("tool") : (a.pos.size() > 1 ? a.pos[1] : "");
        // 自定义兜底：不进注册表的工具，用户给出配置文件路径，按标准 mcpServers
        // 形状合并写入（与 GUI 的"自定义 MCP 客户端"同一实现）
        if (tool == "custom") {
            std::string command = a.opts.count("command") ? a.opts.at("command") : "";
            if (command.empty()) {
                command = defaultMcpCommand(argv0, selfDir());
                if (command.empty()) {
                    std::cerr << "无法定位 miderhive-mcp，请用 --command 显式指定完整路径\n";
                    return 2;
                }
            }
            if (cmd == "connect-snippet") {
                std::cout << ah::integrations::generateConfig("custom", command,
                                                              a.opts.count("name")
                                                                  ? a.opts.at("name")
                                                                  : "custom",
                                                              a.opts.count("key") ? a.opts.at("key")
                                                                                  : "");
                return 0;
            }
            if (!a.opts.count("path")) {
                std::cerr << "tool=custom 需要 --path 指定配置文件路径\n";
                return 2;
            }
            const ah::integrations::WriteResult r = ah::integrations::writeCustomMcpConfig(
                a.opts.at("path"), command,
                a.opts.count("name") ? a.opts.at("name") : "custom",
                a.opts.count("key") ? a.opts.at("key") : "", resolvedPort(a));
            std::cout << (r.ok ? "OK: " : "FAIL: ") << r.detailZh << "\n";
            return r.ok ? 0 : 1;
        }
        if (!ah::integrations::toolById(tool)) {
            std::cerr << "unknown tool: " << tool << "\navailable:";
            for (const auto& t : ah::integrations::toolRegistry()) std::cerr << " " << t.id;
            std::cerr << " custom\n";
            return 2;
        }
        std::string command = a.opts.count("command") ? a.opts.at("command") : "";
        if (command.empty()) {
            // 默认指向与 agent-cli 同目录的 miderhive-mcp（安装后四个可执行文件总在同一目录）。
            // 优先取模块真实路径；从 PATH 启动时 argv[0] 无目录，必须兜底。
            command = defaultMcpCommand(argv0, selfDir());
            if (command.empty()) {
                std::cerr << "无法定位 miderhive-mcp，请用 --command 显式指定完整路径\n";
                return 2;
            }
        }
        const std::string name = a.opts.count("name") ? a.opts.at("name") : tool;
        const std::string key = a.opts.count("key") ? a.opts.at("key") : "";

        if (cmd == "connect-snippet") {
            std::cout << ah::integrations::generateConfig(tool, command, name, key,
                                                          resolvedPort(a));
            return 0;
        }

        const bool hasPath = a.opts.count("path") != 0;
        const bool hasDir = a.opts.count("dir") != 0;
        if (hasPath == hasDir) {
            std::cerr << "apply-config 需要 --path <文件> 或 --dir <根目录> 二选一\n";
            return 2;
        }
        // --dir 的语义按工具分两种：claude-code 的落点是**项目根**的 .mcp.json
        // （Claude Code 的项目作用域约定）；其余工具是配置根下的约定相对路径。
        const int port = resolvedPort(a);
        ah::integrations::WriteResult r =
            hasPath ? ah::integrations::writeConfigFile(tool, a.opts.at("path"), command, name, key,
                                                        port)
                    : (tool == "claude-code"
                           ? ah::integrations::writeProjectConfig(a.opts.at("dir"), command, name,
                                                                  key, port)
                           : ah::integrations::writeConfigUnderRoot(a.opts.at("dir"), tool, command,
                                                                    name, key, port));
        std::cout << (r.ok ? "OK: " : "FAIL: ") << r.detailZh << "\n";
        return r.ok ? 0 : 1;
    }

    // 批量自动接入（无头）：对所有"已安装、有可写配置、还没接入"的注册表工具
    // 一次完成 检测 → 注册签发（幂等的 HTTP register，重复注册会被服务端拒绝）
    // → 写入配置。保守规则与 GUI 批量一致：已在线/已接入的跳过，防止作废在用密钥。
    if (cmd == "auto-connect") {
        const bool dryRun = a.opts.count("dry-run") != 0;
        const std::string rootOverride = a.opts.count("dir") ? a.opts.at("dir") : "";
        // 每工具的配置根：core 的 configRootKind 是 GUI/检测/CLI 的同源映射。
        // --dir 重定向（测试/便携）仍优先于一切。
        auto rootFor = [&](const std::string& id) {
            if (!rootOverride.empty()) return rootOverride;
            const std::string kind = ah::integrations::configRootKind(id);
            // 与 GUI 的 QStandardPaths 同源：Linux 上 LOCALAPPDATA/APPDATA/USERPROFILE
            // 都不存在，直接读会拼出永远不存在的路径。core 的 root helper 负责
            // XDG 回退（~/.config、~/.local/share、$HOME）。
            if (kind == "local") return ah::integrations::dataRootDir();
            if (kind == "appdata") return ah::integrations::configRootDir();
            return ah::integrations::homeRootDir();
        };
        // 命令解析与 connect-snippet 同款：默认指向同目录的 miderhive-mcp
        std::string command = a.opts.count("command") ? a.opts.at("command") : "";
        if (command.empty()) {
            command = defaultMcpCommand(argv0, selfDir());
            if (command.empty()) {
                std::cerr << "无法定位 miderhive-mcp，请用 --command 显式指定完整路径\n";
                return 2;
            }
        }

        Client c(a);
        // --master-key 也允许写在命令后
        if (a.opts.count("master-key")) c.masterKey = a.opts.at("master-key");
        int ok = 0, failed = 0;
        if (!dryRun && c.masterKey.empty()) {
            std::cerr << "需要主密钥：--master-key 或环境变量 MIDERHIVE_MASTER_KEY"
                         "（注册需要管理者权限）\n";
            return 2;
        }

        for (const auto& t : ah::integrations::toolRegistry()) {
            if (!ah::integrations::hasWritableConfig(t.id)) continue;  // zcode/copilot 走手工
            const std::string rel = ah::integrations::relativeConfigPath(t.id);
            const std::string cfgPath = rootFor(t.id) + "/" + rel;
            const std::string agentName = t.defaultAgentName;
            auto skip = [&](const std::string& why) {
                std::cout << "SKIP: " << t.id << " — " << why << "\n";
            };
#ifndef _WIN32
            // Linux 没有 Claude Desktop；claude-code 的落点是项目根 .mcp.json，
            // 由 GUI 向导让用户挑目录。auto-connect 无头模式不猜项目路径。
            if (t.id == "claude-code" && rootOverride.empty()) {
                skip("Claude Desktop 不支持 Linux；请用项目根 .mcp.json 或接入向导");
                continue;
            }
#endif
            // 已接入：配置里有 miderhive 条目（文本近似判定）→ 不动它
            {
                std::string existing;
                std::error_code ec;
                if (std::filesystem::exists(ah::fsPath(cfgPath), ec) &&
                    ah::integrations::readFileUtf8(cfgPath, existing) &&
                    existing.find("miderhive") != std::string::npos) {
                    skip("配置里已有 miderhive 条目，不动它");
                    continue;
                }
            }
            // 未安装（--dir 重定向的测试/便携场景视为全装）
            if (rootOverride.empty() && !ah::integrations::installedById(t.id)) {
                skip("未检测到本机安装");
                continue;
            }
            if (dryRun) {
                std::cout << "DRY: " << t.id << " → " << cfgPath << "\n";
                continue;
            }
            // 注册签发（密钥明文只在响应里出现一次，紧接着写进配置）
            const json regBody = {{"name", agentName}, {"role", "member"}};
            const json reg = c.call("POST", "/api/agents/register", &regBody, false);
            if (reg.value("code", -1) != 0) {
                ++failed;
                std::cout << "FAIL: " << t.id << " — 注册失败: "
                          << reg.value("message", "") << "\n";
                continue;
            }
            const std::string key = reg["data"].value("api_key", "");
            const ah::integrations::WriteResult r = ah::integrations::writeConfigUnderRoot(
                rootFor(t.id), t.id, command, agentName, key, resolvedPort(a));
            if (r.ok) {
                ++ok;
                std::cout << "OK: " << t.id << " → " << cfgPath << "\n";
            } else {
                ++failed;
                // 注册成功但写入失败：密钥已签发，如实告知重试方式
                std::cout << "FAIL: " << t.id << " — " << r.detailZh
                          << "（身份已签发；重试会因重复注册被拒，请改用 rotate 或向导）\n";
            }
        }
        std::cout << "auto-connect: " << ok << " 接入，" << failed << " 失败\n";
        return failed == 0 ? 0 : 1;
    }

    if (cmd == "embed") {
        const std::string url = a.opts.count("url") ? a.opts.at("url") : "";
        const std::string model = a.opts.count("model") ? a.opts.at("model") : "";
        const std::string text = a.opts.count("text") ? a.opts.at("text") : "";
        if (url.empty() || text.empty()) {
            std::cerr << "embed 需要 --url <http://host:port[/v1/embeddings]> --text <文本> "
                         "[--model M]；密钥走环境变量 MIDERHIVE_EMBED_KEY\n";
            return 2;
        }
        std::string vecJson, eerr;
        if (!fetchEmbedding(url, model, text, vecJson, eerr)) {
            std::cerr << "embed 失败: " << eerr << "\n";
            return 1;
        }
        std::cout << vecJson << "\n";
        return 0;
    }

    Client c(a);
    const std::string& sub = a.pos.size() > 1 ? a.pos[1] : "";
    // --master-key 也允许写在命令后（register / budget set 场景）
    if (a.opts.count("master-key")) c.masterKey = a.opts.at("master-key");
    json body;
    std::string path;
    std::string method = "GET";
    bool needsAgent = true;

    if (cmd == "register") {
        method = "POST"; path = "/api/agents/register"; needsAgent = false;
        body = {{"name", a.opts.count("name") ? a.opts["name"] : ""},
                {"role", a.opts.count("role") ? a.opts["role"] : "member"}};
    } else if (cmd == "heartbeat") {
        method = "POST"; path = "/api/agents/heartbeat";
        body = {{"current_task", a.opts.count("task") ? a.opts["task"] : ""}};
    } else if (cmd == "agents") {
        if (sub == "remove") {
            method = "POST"; path = "/api/agents/remove"; needsAgent = false;
            body = {{"name", a.opts.count("name") ? a.opts["name"] : ""}};
        } else if (sub == "disable" || sub == "enable") {
            // 接入开关（v4）：平台侧拒接语义，工具配置与密钥不动
            method = "POST"; needsAgent = false;
            path = std::string("/api/agents/") + sub;
            body = {{"name", a.opts.count("name") ? a.opts["name"] : ""}};
        } else {
            path = "/api/agents";
        }
    } else if (cmd == "gate") {
        // 全局接入总闸（主密钥）：关闭后除豁免名单（zcode / zcode-agent）外全部拒接
        if (sub == "close" || sub == "open") {
            method = "PUT"; path = "/api/agents-gate"; needsAgent = false;
            body = {{"closed", sub == "close"}};
        } else {
            return usage();
        }
    } else if (cmd == "digest") {
        // 摘要沉淀（主密钥）：手动跑一轮（预算闸门在 Platform 内，超预算自动跳过）
        if (sub == "run") {
            method = "POST"; path = "/api/digest/run"; needsAgent = false;
            body = json::object();
        } else {
            return usage();
        }
    } else if (cmd == "memory") {
        if (sub == "get") {
            path = "/api/memory";
            if (a.opts.count("section")) path += "?section=" + urlEncode(a.opts["section"]);
        } else if (sub == "set") {
            method = "POST"; path = "/api/memory";
            body = {{"section", a.opts["section"]}, {"key", a.opts["key"]}, {"value", a.opts["value"]}};
        } else if (sub == "history") {
            if (!a.opts.count("section") || !a.opts.count("key")) return usage();
            path = "/api/memory/history?section=" + urlEncode(a.opts["section"]) +
                   "&key=" + urlEncode(a.opts["key"]);
        } else return usage();
    } else if (cmd == "knowledge") {
        if (sub == "add") {
            method = "POST"; path = "/api/knowledge";
            json tags = json::array();
            auto range = a.opts.equal_range("tag");
            for (auto it = range.first; it != range.second; ++it) tags.push_back(it->second);
            body = {{"title", a.opts["title"]}, {"content", a.opts["content"]}, {"tags", tags},
                    {"category", a.opts.count("category") ? a.opts["category"] : ""}};
            if (a.opts.count("embed-url")) {
                // 外接嵌入端点：用户已有嵌入服务（本机 Ollama / LM Studio / 自建）时，
                // 用它算真语义向量——平台本体保持零出站，出站只发生在用户显式调用的 CLI 侧。
                const std::string emodel =
                    a.opts.count("embed-model") ? a.opts["embed-model"] : "";
                std::string vecJson, eerr;
                if (!fetchEmbedding(a.opts["embed-url"], emodel, a.opts["content"], vecJson,
                                    eerr)) {
                    std::cerr << "取嵌入向量失败: " << eerr << "\n";
                    return 2;
                }
                body["embedding"] = json::parse(vecJson);
                // provider 标签决定"维度↔provider"绑定的身份：优先显式 --embedder，
                // 否则用模型名；两者都没有就报错——平台侧已拒绝无身份的向量，
                // 与其落到一个泛化假标签上混表，不如在入口就要求说清
                if (a.opts.count("embedder"))
                    body["embedder"] = a.opts["embedder"];
                else if (!emodel.empty())
                    body["embedder"] = emodel;
                else {
                    std::cerr << "提供 embedding 时必须声明来源模型：--embedder NAME（或 --embed-model）\n";
                    return 2;
                }
            } else if (a.opts.count("embedding-file")) {
                std::ifstream in(a.opts["embedding-file"]);
                json emb;
                if (in) {
                    std::istreambuf_iterator<char> it(in), end;
                    emb = parseJsonLenient(std::string(it, end));
                }
                if (emb.is_discarded() || !emb.is_array()) {
                    std::cerr << "embedding-file 必须是 JSON 数组\n";
                    return 2;
                }
                body["embedding"] = emb;
                // 用 --embedder 给向量命名模型：同维度不同模型会被平台拒绝（防止混写污染）；
                // 无身份的向量平台侧已直接拒绝，这里提前报错给出可执行的下一步
                if (a.opts.count("embedder")) {
                    body["embedder"] = a.opts["embedder"];
                } else {
                    std::cerr << "提供 embedding 时必须用 --embedder NAME 声明来源模型\n";
                    return 2;
                }
            }
        } else if (sub == "search") {
            method = "POST"; path = "/api/knowledge/search";
            body = {{"query", a.opts["q"]},
                    {"mode", a.opts.count("mode") ? a.opts["mode"] : "keyword"},
                    {"tag", a.opts.count("tag") ? a.opts["tag"] : ""},
                    {"limit", 20}};
            if (a.opts.count("embed-url")) {
                // 用与写入时同一模型算查询向量——真语义检索的闭环
                const std::string emodel =
                    a.opts.count("embed-model") ? a.opts["embed-model"] : "";
                std::string vecJson, eerr;
                if (!fetchEmbedding(a.opts["embed-url"], emodel, a.opts["q"], vecJson, eerr)) {
                    std::cerr << "取查询向量失败: " << eerr << "\n";
                    return 2;
                }
                body["embedding"] = json::parse(vecJson);
            }
        } else if (sub == "get") {
            path = "/api/knowledge/" + a.opts["uuid"];
        } else if (sub == "versions") {
            path = "/api/knowledge/" + a.opts["uuid"] + "/versions";
        } else if (sub == "version") {
            method = "POST"; path = "/api/knowledge/" + a.opts["uuid"] + "/versions";
            body = {{"content", a.opts["content"]},
                    {"title", a.opts.count("title") ? a.opts["title"] : ""}};
        } else return usage();
    } else if (cmd == "skills") {
        if (sub == "register") {
            method = "POST"; path = "/api/skills";
            json schema = json::object();
            if (a.opts.count("schema-file")) {
                std::ifstream in(a.opts["schema-file"]);
                if (in) {
                    std::istreambuf_iterator<char> it(in), end;
                    schema = parseJsonLenient(std::string(it, end));
                }
                if (schema.is_discarded() || !schema.is_object()) {
                    std::cerr << "schema-file 必须是 JSON 对象\n";
                    return 2;
                }
            }
            body = {{"name", a.opts["name"]},
                    {"display_name", a.opts.count("display-name") ? a.opts["display-name"] : ""},
                    {"description", a.opts["description"]},
                    {"category", a.opts.count("category") ? a.opts["category"] : ""},
                    {"param_schema", schema}};
        } else if (sub == "list") {
            path = "/api/skills";
            std::string q;
            if (a.opts.count("category")) q += "?category=" + urlEncode(a.opts["category"]);
            if (a.opts.count("owner"))
                q += (q.empty() ? "?" : "&") + std::string("owner=") + urlEncode(a.opts["owner"]);
            path += q;
        } else if (sub == "get") {
            path = "/api/skills/" + urlEncode(a.opts["name"]);
        } else if (sub == "invoke") {
            method = "POST"; path = "/api/skills/" + urlEncode(a.opts["name"]) + "/invoke";
            json params = json::object();
            if (a.opts.count("params-json")) {
                params = parseJsonLenient(a.opts["params-json"]);
                if (params.is_discarded() || !params.is_object()) {
                    std::cerr << "--params-json 必须是 JSON 对象\n";
                    return 2;
                }
            }
            body = {{"params", params},
                    {"status", a.opts.count("status") ? a.opts["status"] : "success"},
                    {"result_summary", a.opts.count("result") ? a.opts["result"] : ""},
                    {"duration_ms", a.opts.count("duration-ms") ? toInt(a.opts["duration-ms"], 0) : 0},
                    {"tokens_in", a.opts.count("tokens-in") ? toInt(a.opts["tokens-in"], 0) : 0},
                    {"tokens_out", a.opts.count("tokens-out") ? toInt(a.opts["tokens-out"], 0) : 0}};
        } else return usage();
    } else if (cmd == "message") {
        if (sub == "send") {
            method = "POST"; path = "/api/messages";
            body = {{"kind", a.opts["kind"]},
                    {"recipient", a.opts.count("to") ? a.opts["to"] : ""},
                    {"subject", a.opts.count("subject") ? a.opts["subject"] : ""},
                    {"body", a.opts["body"]}};
        } else if (sub == "inbox") {
            path = "/api/messages";
            std::string q;
            if (a.opts.count("kind")) q += "?kind=" + urlEncode(a.opts["kind"]);
            if (a.opts.count("status"))
                q += (q.empty() ? "?" : "&") + std::string("status=") + urlEncode(a.opts["status"]);
            path += q;
        } else if (sub == "reply") {
            method = "POST"; path = "/api/messages/" + a.opts["uuid"] + "/reply";
            body = {{"body", a.opts["body"]}};
        } else if (sub == "status") {
            method = "POST"; path = "/api/messages/" + a.opts["uuid"] + "/status";
            body = {{"status", a.opts["status"]}};
        } else return usage();
    } else if (cmd == "error") {
        if (sub != "report") return usage();
        method = "POST"; path = "/api/errors";
        body = {{"severity", a.opts.count("severity") ? a.opts["severity"] : "error"},
                {"source", a.opts.count("source") ? a.opts["source"] : ""},
                {"title", a.opts["title"]},
                {"detail", a.opts["detail"]},
                {"stack_trace", a.opts.count("stack") ? a.opts["stack"] : ""}};
    } else if (cmd == "usage") {
        if (sub == "report") {
            method = "POST"; path = "/api/usage/report";
            body = {{"tokens_in", toInt(a.opts["tokens-in"], 0)},
                    {"tokens_out", toInt(a.opts["tokens-out"], 0)},
                    {"call_type", a.opts.count("type") ? a.opts["type"] : ""},
                    {"model", a.opts.count("model") ? a.opts["model"] : ""},
                    {"reference_id", a.opts.count("ref") ? a.opts["ref"] : ""},
                    {"idempotency_key", a.opts.count("idem") ? a.opts["idem"] : ""}};
        } else if (sub == "summary") {
            path = "/api/usage/summary";
        } else if (sub == "daily") {
            path = "/api/usage/daily";
            if (a.opts.count("days")) path += "?days=" + a.opts["days"];
        } else if (sub == "models") {
            path = "/api/usage/models";
        } else return usage();
    } else if (cmd == "budget") {
        if (sub == "get") {
            path = "/api/usage/budget";
        } else if (sub == "set") {
            method = "PUT"; path = "/api/usage/budget"; needsAgent = false;
            body = {{"budget", toInt(a.opts["value"], 0)}};
        } else return usage();
    } else if (cmd == "audit") {
        path = "/api/audit";
        std::string q;
        if (a.opts.count("actor")) q += "?actor=" + urlEncode(a.opts["actor"]);
        if (a.opts.count("action"))
            q += (q.empty() ? "?" : "&") + std::string("action=") + urlEncode(a.opts["action"]);
        if (a.opts.count("limit"))
            q += (q.empty() ? "?" : "&") + std::string("limit=") + urlEncode(a.opts["limit"]);
        path += q;
    } else {
        return usage();
    }

    json result = c.call(method, path, &body, needsAgent);
    std::cout << result.dump(2) << "\n";
    return result.value("code", -1) == 0 ? 0 : 1;
}

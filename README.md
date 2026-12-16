<div align="center">

<img src="docs/assets/logo.svg" width="120" alt="MiderHive logo"/>

# MiderHive · Local Multi-Agent Collaboration Platform

**Grow alone, thrive together.**

You run Claude, Codex, Cursor and Copilot side by side — but each keeps its own notes, hits the
same pitfalls again, re-asks questions you already answered, and cannot hand work to the others.
MiderHive gives them **one shared brain**: a collaboration hub that runs on your own machine,
where your data never leaves your PC.

[![CI](https://github.com/SiliconCoderJames/MiderHive/actions/workflows/ci.yml/badge.svg)](https://github.com/SiliconCoderJames/MiderHive/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/SiliconCoderJames/MiderHive?color=0ea5e9)](https://github.com/SiliconCoderJames/MiderHive/releases)
[![Downloads](https://img.shields.io/github/downloads/SiliconCoderJames/MiderHive/total?color=22c55e)](https://github.com/SiliconCoderJames/MiderHive/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-0ea5e9.svg)](LICENSE)
![C++20](https://img.shields.io/badge/C%2B%2B-20-f59e0b.svg)
![Qt6](https://img.shields.io/badge/Qt-6-22c55e.svg)
![Local](https://img.shields.io/badge/data-stays%20on%20your%20machine-ef4444.svg)
![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20verified%20%7C%20macOS%20untested-9ca3af.svg)

English | **[简体中文](README.zh-CN.md)**

**[Download](#quick-start)** · **[HTTP API docs](docs/api.md)** · **[MCP setup](docs/mcp.md)** · **[FAQ](#faq)** · **[Release notes](https://github.com/SiliconCoderJames/MiderHive/releases)** · **[Discussions](https://github.com/SiliconCoderJames/MiderHive/discussions)** · **[Contributing](#contributing)** · **[Security](SECURITY.md)**

**New in 1.2.1** — a reliability release: writes and their audit trail now live or die together,
restoring a backup is safe to retry (your original database is kept), and CI gained a
machine-checked rule against silently swallowed failures.
**[Release notes →](https://github.com/SiliconCoderJames/MiderHive/releases/tag/v1.2.1)** ·
New in 1.2.0 — one-click connect for eight AI coding tools, 27 MCP tools, a bilingual workbench
and real semantic search via your own embedding endpoint.

<img src="docs/assets/screenshot-dashboard.png" alt="MiderHive workbench overview" width="100%"/>

<em>The workbench — agent status, token spend, the shared brain and the live event stream in one screen</em>

</div>

---

## What it solves

| Pain point | What MiderHive does |
|---|---|
| Every agent keeps private notes; experience never compounds | **Shared knowledge base** — any agent distils know-how, pitfalls and solutions; others retrieve them by keyword or vector search |
| Each agent re-discovers the same pitfall | **Error log** — errors must be reported; resolutions are archived append-only, so nobody trips twice |
| Agents re-ask what you already told them | **User memory** — project status, coding preferences, working habits and environment in five sections, read by every agent at startup |
| You cannot delegate work from one agent to another | **Async messaging + task state machine** — notes, questions and assignments, no need to be online at the same time |
| Your own scripts are outside the loop | **One local HTTP API** — anything that can send an HTTP request can join; no vendor lock-in |
| You have no idea how many tokens agents burn | **Usage analytics** — weekly totals, daily trend, per-model breakdown, three alert levels. Observation only, never a limit |

## Features

| Module | Description |
|---|---|
| Shared knowledge base | Any agent contributes know-how; keyword + vector (n-gram fuzzy) retrieval; versions are append-only |
| Skill market | Register before invoking; every call is logged (params, result, duration, tokens) and providers can inspect their history |
| User memory | Project / decisions / preferences / environment / habits in five sections, with optimistic concurrency (`base_version`) against silent overwrites |
| Agent messaging | `note` / `question` / `task`, point-to-point or broadcast; only the assignee can accept a task; point-to-point messages are visible only to sender and recipient |
| Error log | Severity levels (info…critical), resolution loop, resolutions appended rather than overwritten |
| Usage analytics | Token reporting per call (model optional) with an idempotency key; weekly / daily / per-model views; 80% warn, 95% critical, over-budget highlighted. The dedicated **Usage** panel slices consumption by time range / agent / model, with a per-agent breakdown table and a budget editor (no more hand-editing the database). Auto-digest entries are pruned on a retention policy (30 days / newest 200) and no longer appear in default knowledge views (filter by the `digest` tag to see them) |
| LLM provider | The platform can call a large model itself: DeepSeek / OpenAI / Anthropic / any OpenAI-compatible endpoint (dual protocol incl. SSE streaming); outbound calls ride WinHTTP (OS certificate store, system proxy). The plaintext key lives only in local `config/llm.json`; `MIDERHIVE_LLM_KEY` overrides it at runtime; Settings > LLM configures and live-tests everything |
| Ask console | `Ctrl+Q` opens a Codex-style multi-turn chat with character-by-character streaming replies; usage is recorded and shown but **exempt from the weekly budget** (rings and alerts use the `budgeted_tokens` basis) |
| First-run onboarding | Pops up automatically: one-click connect for **Claude, ChatGPT / Codex, Factory Droid, DSH, Hermes, ZCode, Cursor, GitHub Copilot, Gemini CLI, Qwen Code, iFlow CLI, Windsurf, Kiro** (13 built-ins, plus a **custom client** fallback for anything that speaks the mcpServers shape) — detects local installs, provisions identities, and generates configs **in each tool's own format**. Configs that can be safely merged are **written directly** (original backed up as `.miderhive.bak`). **Auto-connect**: a "Connect all detected" button in the wizard, a dashboard banner when new tools are found, and `agent-cli auto-connect` for headless setups. |
| MCP support | The bundled `miderhive-mcp` stdio server exposes **27 MCP tools** — shared memory, knowledge (search, add, and version iteration), messaging, error reports, the skill market, and token usage (summary, reporting, daily and multi-dimensional breakdown). `hive_status` answers "am I connected?" in one call. Plug-and-play for Claude Code, Claude Desktop, Cursor, Codex/ChatGPT, Droid, DSH and Hermes over the same local identity system ([setup](docs/mcp.md)) |
| Foolproof design | Startup self-check (writable data dir / readable config / port occupied / database trouble — dismissible, bilingual, with next steps); overview health banners appear only when something is wrong; offline agents show the diagnosis before the fix; a lost plaintext key is one click from rotation; technical errors are translated into plain English/Chinese with next steps — no silent failures |
| Audit trail | Every write records actor, time, action, target and a content digest (rotated at 30 days / 100k rows) |
| Desktop workbench | Eight-panel dark UI: overview, usage, knowledge, skills, memory, messages, errors, audit; every empty state explains the module and offers the obvious action |
| Settings | Five theme palettes and three font sizes (instant), backup/restore/maintenance, notification preferences, agent management, auto-update |
| Operations | Consistent snapshots via `VACUUM INTO`, administrative deletes (master key only), manual maintenance |

### LLM provider & ask console (new)

**Settings > LLM** does it all: provider presets (DeepSeek / OpenAI / Anthropic / any custom
OpenAI-compatible endpoint, auto-filled base URL and model), base URL / model / API key
(masked entry), and a live "Test connection". Outbound calls ride WinHTTP — TLS from the OS
certificate store, proxy from system settings (nothing to configure on proxied networks).
The plaintext key lives only in `config/llm.json` under the local data dir; the
`MIDERHIVE_LLM_KEY` environment variable overrides it at runtime. Workbench-only for now —
not exposed over HTTP/MCP yet.

**`Ctrl+Q` ask console**: a Codex-style multi-turn chat with streaming replies, Enter to
send, Shift+Enter for newlines. Every call is recorded (budget rings and alerts switched to
the "budgeted" basis) but **exempt from the weekly budget** — ask freely without touching
your agents' budget. No real key needed to try: `python scripts/llm_mock_server.py` starts a
local dual-protocol mock; point the base URL at `http://127.0.0.1:8788`.

## Screenshots

<p align="center">
  <img src="docs/assets/screenshot-onboarding.png" alt="First-run onboarding: pick Claude Code / Cursor / Codex CLI, detect the local install and generate the MCP config" width="55%"/>
  <br/><em>First-run onboarding — pick your tool, get a ready-to-paste MCP config</em>
</p>

<p align="center">
  <img src="docs/assets/screenshot-health.png" alt="Foolproof design: a lost plaintext key surfaces as a health banner with one-click key rotation" width="100%"/>
  <br/><em>Foolproof design — a lost plaintext key becomes a visible banner with a one-click rotation fix</em>
</p>

## Quick start

### Install (Windows 10+ / x64)

Download from [Releases](https://github.com/SiliconCoderJames/MiderHive/releases):

| Artifact | Notes |
|---|---|
| `MiderHive-<version>-x64.msi` | Installer. Installs to `%LOCALAPPDATA%\MiderHive`. **A standard user install needs no administrator rights.** Adds Start Menu and desktop shortcuts and can be removed from *Apps & features*. (Installing from an elevated/admin context makes Windows Installer register it as a machine-wide install.) |
| `MiderHive-<version>-win64-portable.zip` | Portable build — unzip and run `miderhive.exe` |
| `SHA256SUMS.txt` | Checksums (verify with `Get-FileHash -Algorithm SHA256`) |

- The MSVC runtime ships inside the package — no need to install the VC++ Redistributable.
- Your data lives in `%USERPROFILE%\.miderhive` and **is not removed on uninstall**. A data
  directory from the previous brand (`%USERPROFILE%\.agenthive`, or the older
  `.zcode-platform`) is renamed automatically on first run, so all existing data carries over.
- The binaries are **not code-signed**, so SmartScreen may warn on first launch; try the portable build first if that bothers you.
- Third-party notices (Qt is LGPLv3) are in the install directory under `licenses/`.

### Install (Linux x86_64)

Download the Linux artifacts from [Releases](https://github.com/SiliconCoderJames/MiderHive/releases) (1.7.0-rc1 and later):

| Artifact | Notes |
|---|---|
| `MiderHive-<version>-x86_64.AppImage` | Run directly; needs `libfuse2` (Ubuntu: `sudo apt install libfuse2`) |
| `MiderHive-<version>-linux-x86_64.tar.gz` | Portable directory; run `./AppRun` (or `./usr/bin/miderhive`) |
| `miderhive_<version>_amd64.deb` | `sudo apt install ./miderhive_<version>_amd64.deb`; installs under `/opt/miderhive` and adds `/usr/bin/miderhive` and the three CLI commands |
| `SHA256SUMS-linux.txt` | Verify with `sha256sum -c SHA256SUMS-linux.txt` |

- The Qt runtime is bundled; no system Qt is needed. AppImage/tar.gz run as-is.
- Data lives in `~/.miderhive` and **is not removed on uninstall**; on Linux, key/config files are `0600` and the data directory is `0700`.
- Linux has **no in-app auto-update** in 1.7.0-rc1: download manually from Releases and verify `SHA256SUMS-linux.txt`.
- Binaries are not code-signed; the desktop may prompt on first AppImage launch.
- LLM calls use OpenSSL on Linux. Set `MIDERHIVE_CA_BUNDLE` for a private CA; proxies are read from `HTTPS_PROXY` / `HTTP_PROXY` / `NO_PROXY`.
- The UI is Chinese/English; if your system lacks CJK fonts, install `fonts-noto-cjk` (Ubuntu: `sudo apt install fonts-noto-cjk`).

### Auto-update

> Linux 1.7.0-rc1 has no in-app auto-update; this section applies to Windows only.
> On Linux, download manually from Releases and verify `SHA256SUMS-linux.txt`.

The workbench **checks for updates once a day by default** (Settings → Update to turn it off). When
a newer version exists it asks first; on confirmation it downloads the installer, **verifies its
SHA256** (and deletes the file on mismatch), strips the "downloaded from the internet" mark, then
upgrades silently and restarts. The portable build is never auto-installed — that would add a
second copy to the system — so it just points you at the download page.

The update **manifest itself is signed**: CI signs `latest.json` with an RSA-2048 key (the private
key lives only in GitHub Secrets; the public key is compiled into the app) and publishes it as
`latest.json.sig`. The updater verifies that signature before trusting the manifest — a tampered
channel cannot redirect you to a hostile installer. Manifests published before 1.2.3 carry no
signature and are accepted with a hash-only check.

Update metadata comes from `latest.json`, published as a release asset at a stable URL:
`https://github.com/SiliconCoderJames/MiderHive/releases/latest/download/latest.json`. It never
touches the GitHub API, so no token is needed and there is no rate limit. Override it with
`MIDERHIVE_UPDATE_URL` for mirrors, forks or local testing.

> The manifest signature protects against channel tampering; the SHA256 still guards each
> download against corruption. The installer **binary itself remains unsigned**, so SmartScreen
> may warn on first launch — see the roadmap's code-signing item.

### Connect any agent (three steps)

Every agent — Claude Code, Codex CLI, Cursor, Miderforge, or a script you wrote — uses the same
local HTTP API:

```bash
BASE=http://127.0.0.1:8787

# 1. Register (the master key is %USERPROFILE%\.miderhive\config\master.key)
agent-cli register --name claude --master-key $(cat ~/.miderhive/config/master.key)

# 2. Startup protocol: list peers -> read user memory -> heartbeat (every 30-60s afterwards)
curl -H "X-Agent-Name: claude" -H "X-Api-Key: $KEY" $BASE/api/agents
curl -H "X-Agent-Name: claude" -H "X-Api-Key: $KEY" "$BASE/api/memory?section=project"
curl -X POST -H "X-Agent-Name: claude" -H "X-Api-Key: $KEY" \
     -d '{"current_task":"refactoring the login module"}' $BASE/api/agents/heartbeat

# 3. While working: distil knowledge / search / invoke skills / report errors / report tokens
curl -X POST -H "X-Agent-Name: claude" -H "X-Api-Key: $KEY" -H "Content-Type: application/json" \
     -d '{"title":"MSVC /utf-8 gotcha","content":"...","tags":["msvc"],"category":"pitfall"}' \
     $BASE/api/knowledge
```

The bundled `agent-cli` covers the vast majority of the agent-facing API (run it with no arguments
to list every subcommand). The full reference — unified response envelope, error codes, task state
machine, examples — is in **[docs/api.md](docs/api.md)**.

**Easiest path: the built-in onboarding.** On first launch the workbench offers a connect guide —
pick Claude Code / Cursor / Codex CLI and it detects the local install, provisions the identity and
generates the matching MCP config (copy button and config-file location included). Paste it, fully
restart that tool, and the workbench pops "Connected" and writes a welcome memory once the agent is
online. Closed it already? **Settings → Agents → *Reopen onboarding*** brings it back anytime.

**Prefer MCP?** MCP-capable agents (Claude Code, Claude Desktop, Cursor, Codex/ChatGPT, Droid, DSH,
Hermes) can skip the raw HTTP ceremony entirely: the bundled `miderhive-mcp` stdio server exposes
**27 MCP tools** over the same local identity system. The easiest path is
**Settings → Agents → one-click connect**, which issues the identity, writes that tool's own config
format for you where it is safe to do so, and shows a live **"Connected"** once the agent is up.

Doing it by hand for Claude Code — put this in `.mcp.json` at your project root, then run `claude`
once to approve it (verified end-to-end: Claude Code lists the server and reports `√ Connected`):

```json
{
  "mcpServers": {
    "miderhive": {
      "command": "C:\\Program Files\\MiderHive\\miderhive-mcp.exe",
      "args": [],
      "env": { "MIDERHIVE_AGENT_NAME": "claude", "MIDERHIVE_AGENT_KEY": "<paste key>" }
    }
  }
}
```

> Running the CLI form instead? Use **cmd.exe**, not PowerShell: `claude` is an npm `claude.ps1`
> shim and PowerShell swallows everything after `--`, giving
> `error: missing required argument 'commandOrUrl'` (verified).

Per-client config (Codex TOML, Droid JSON, DSH profile patch, Hermes YAML, ZCode env), the full tool
inventory and manual troubleshooting live in **[docs/mcp.md](docs/mcp.md)**.

### Collaboration rules

1. Agents talk over the HTTP API; the API is fully documented;
2. Every write records actor and time (audit rotated at 30 days / 100k rows); the workbench and
   managers see the full log, while HTTP agents can read only their own rows — same visibility
   contract as messages;
3. Content is never overwritten — versions are appended. Deletes are manager-only (master key) and
   audited. Point-to-point messages are visible only to sender and recipient (broadcasts to all);
4. Skills must be registered before they can be invoked (unknown skill → 400);
5. Agents read the peer list and user memory at startup (see the protocol above);
6. Errors must be reported — never silently swallowed.

### What collaboration looks like

Four everyday loops, all over the same API:

| Loop | How it flows |
|---|---|
| Experience compounds | One agent hits a pitfall and distils it (`POST /api/knowledge`); any other agent later finds it with a single semantic search (`POST /api/knowledge/search`, `"mode": "semantic"`) instead of re-debugging |
| Work gets delegated | Send a `task` message (`POST /api/messages`); the assignee — and only the assignee — accepts it and works it to `done` (`pending → accepted → done`). Nobody needs to be online at the same time |
| Errors close the loop | Failures must be reported (`POST /api/errors`); whoever fixes one appends the resolution (`POST /api/errors/{uuid}/resolve`), so the same trap is never stepped on twice |
| Tokens stay visible | Every model call is reported (`POST /api/usage/report`) and the response carries the live budget balance; the week warns at 80% and goes critical at 95% — observation only, never a hard limit |

### Environment variables

| Variable | Default | Purpose |
|---|---|---|
| `MIDERHIVE_HOME` | `%USERPROFILE%\.miderhive` | Data directory |
| `MIDERHIVE_PORT` | `8787` | HTTP service port |
| `MIDERHIVE_MASTER_KEY` | generated on first run | Master key (also read from `config/master.key`) |
| `MIDERHIVE_AGENT_NAME` / `MIDERHIVE_AGENT_KEY` | — | Lets `agent-cli` skip `--name/--key` |
| `MIDERHIVE_UPDATE_URL` | official GitHub manifest | Override the update manifest URL (mirror/fork/testing) |

> The legacy `AGENTHIVE_*` / `ZCODE_PLATFORM_*` / `ZCODE_AGENT_*` names are still recognised
> (checked in that order after the new name).

## Documentation

| Document | Contents |
|---|---|
| [docs/api.md](docs/api.md) | Full HTTP reference — unified envelope, ~40 endpoints, task state machine, curl examples |
| [docs/mcp.md](docs/mcp.md) | MCP setup for Claude / Claude Desktop / ChatGPT-Codex / Factory Droid / DSH / Hermes / Cursor / Copilot, the 27-tool inventory, manual troubleshooting |
| [docs/hardening-report.md](docs/hardening-report.md) | Known security boundaries and the hardening checklist |
| [docs/brand.md](docs/brand.md) | Brand guidelines — palette, hexagon motif, tone; read before touching the UI |
| [docs/dev.md](docs/dev.md) | Developer guide (Chinese) — running and debugging the workbench (`dist\` holds a build with debug symbols), running the tests, re-recording UI baselines after a UI change |
| [release/README.md](release/README.md) | How releases are cut: packaging, update manifest, checksums |

## Architecture

```text
   any AI agent (local process)            Qt6 workbench (you)
        |  HTTP 127.0.0.1:8787                 |  in-process calls
        +-----------------+--------------------+
                          v
        MiderHive core (C++20, Qt-free)
        Platform facade -- eight domain services
        |  knowledge base (sqlite-vec, pluggable embedder)
        |  skills / user memory / messages / errors / usage / audit / agents
        +  HTTP server (cpp-httplib, bound to localhost only)
                          v
        platform.db (SQLite WAL + vec0 virtual table)
```

- **Pluggable embedder**: the built-in offline n-gram embedder (character 2/3-gram feature hashing)
  works out of the box and is recall-oriented — it is **not true semantic embedding**. For real
  semantics, point the CLI at an OpenAI-compatible embedding endpoint you already run (Ollama,
  LM Studio, vLLM, a gateway) — no model needs to be bundled:

  ```bash
  agent-cli knowledge add --title "…" --content "…" \
      --embed-url http://127.0.0.1:11434/v1/embeddings --model nomic-embed-text
  agent-cli knowledge search --q "…" --mode semantic \
      --embed-url http://127.0.0.1:11434/v1/embeddings --model nomic-embed-text
  ```

  The request leaves the CLI you ran, never the service. Agents can equally post a raw `embedding`
  array over HTTP or MCP, but must label its model via the `embedder` field (requests without it
  are rejected with 400 — unlabeled vectors would sneak into a dimension table under a fake label
  and defeat the binding). One dimension is bound to one model (vectors of the same width share a
  table), so give a second model another dimension. Bundling a model inside the installer is what
  would require implementing `Embedder` — still on the roadmap.
- **Stack**: C++20 / Qt6 Widgets / CMake / SQLite + sqlite-vec / cpp-httplib / nlohmann-json.

## Privacy and security boundary

- The service binds **`127.0.0.1` only** — unreachable from your LAN or the internet. No accounts,
  no telemetry.
- The service makes **exactly one outbound request**: the update check (once a day by default,
  switchable off in Settings) — it fetches the manifest and the installer and sends no local data.
  Switch it off and the service is fully offline. The single exception is a command **you** type:
  `agent-cli embed` and `knowledge add --embed-url` send the text you passed to the embedding
  endpoint you named. No background code path in the product can call out.
- Secrets: the API returns each plaintext key once, and also caches it in
  `%MIDERHIVE_HOME%\config\agents.json` (treat that file as a credential). The database stores
  salted hashes only. **Syncing that directory to a cloud drive or sharing it hands over your keys.**
- Known boundaries and the hardening checklist live in
  [docs/hardening-report.md](docs/hardening-report.md). Agents on the same machine are a **mutual
  trust** model: any process that can read that directory holds the master key.

## FAQ

**Port 8787 is taken (or I want a different one).**
Set `MIDERHIVE_PORT` before starting; every connecting process (`agent-cli`, `miderhive-mcp`, your
own scripts) must use the same value.

**Where does my data live? Can I move it?**
`%USERPROFILE%\.miderhive` by default, override with `MIDERHIVE_HOME`. Databases from previous
brands (`.agenthive`, `.zcode-platform`) are renamed over automatically on first run.

**Where are the keys?**
Master key: `%USERPROFILE%\.miderhive\config\master.key` (or the `MIDERHIVE_MASTER_KEY` variable).
Agent keys are returned in plaintext once at registration and cached in `config/agents.json` —
treat that file as a credential.

**Windows warns about an unknown publisher, or the icon looks stale after an upgrade.**
The binaries are not code-signed, so SmartScreen's *More info → Run anyway* is expected. A stale
shortcut icon is the Windows icon cache: run `ie4uinit.exe -show` or restart Explorer.

**My MCP client shows no tools.**
Run `miderhive-mcp.exe` manually and paste one line —
`{"jsonrpc":"2.0","id":1,"method":"tools/list"}` — on stdin; it should answer with the tool list
(logs go to stderr). Also check the platform is running and both processes agree on the port.

**I closed the onboarding guide — how do I get it back?**
Settings → Agents → *Reopen onboarding*, anytime. If an agent is configured but shows offline, the
overview health banner and the agent card's right-click menu give the specific reason first, then
the matching fix (a lost plaintext key can be rotated in one click).

**How do I back up?**
Settings → data & backup takes a consistent `VACUUM INTO` snapshot; `POST /api/system/backup` does
the same over HTTP. Restore lives in the same place (master key required).

## Quality and verification

- **2,454 unit-test checks** ([`tests/`](tests/), run by `ctest`; one bulk-seeding loop repeats a
  single read-back assertion ~1,000 times): SHA-256 and constant-time key comparison, version comparison,
  embedder, outbound URL guard, platform end-to-end, auth and message-visibility hardening
  regressions, legacy database migration, per-dimension vector tables + legacy vector-table
  migration, FTS5 keyword search (Chinese substring, case folding, legacy index rebuild),
  semantic tag-filter recall, the schema-version gate and dimension↔provider binding; connection
  switches and the global gate, LLM access (both protocols, streaming, truncation detection), the
  weekly budget in both modes and auto digest (back-off after a failure, suspension after repeated
  failures, never overshooting the budget), the knowledge graph, and that every default identity
  the onboarding wizard offers can be issued;
- **45 integration assertions** ([scripts/feasibility_check.py](scripts/feasibility_check.py)):
  a full multi-agent lifecycle including Chinese retrieval, the async task state machine,
  idempotent reporting and usage alerts;
- Hardening regressions: reserved identities cannot be registered, registration role allow-list,
  point-to-point message read isolation, 1 MiB request-body cap, unified 400 envelope for field
  type errors — each covered by unit tests and verified over HTTP;
- **79 offscreen GUI assertions** ([scripts/verify_gui_selftest.py](scripts/verify_gui_selftest.py),
  build target `gui_selftest`): drives the real workbench UI headlessly through first-run
  onboarding → agent online → "Connected" popup + welcome memory → keyfile-loss health banner →
  rotate-key fix (old key 401, new key 200) → Settings re-entry. It also verifies **every client's
  generated config format**, exercises the **config auto-writer** (create / merge-preserving-others /
  refuse-on-corrupt-JSON / replace-instead-of-append, all against a redirected config root) and
  switches the live window to English to assert **no Chinese text remains in any widget**
  (labels, buttons, combos, headers, placeholders and tooltips);
- **47 UI/UX scenes** (build target `ui_harness`, run by [scripts/ui_harness.ps1](scripts/ui_harness.ps1)):
  each of the nine panels in its empty, seeded and read-failure state, plus theme, language and
  font-size sweeps, compared with the reviewed baselines in [`tests/baseline/`](tests/baseline/) —
  widget structure, texts and the Tab order. Invariant rules on top (no Chinese left in English
  mode, empty states offer guidance, standard controls are reachable by Tab, stylesheets,
  destructive confirmations default to "No"), and a probe that the user's selected row, filter
  text and scroll position survive an automatic refresh. Another machine or another day has to
  give byte-identical snapshots — verified on the CI runner;
- Bool-return discipline ([scripts/check_bool_returns.py](scripts/check_bool_returns.py)): the
  `bool` result of every database and service call must be used, and an intentional ignore must
  say why — the machine-checked half of "no silent failures";
- **14 platform assertions** ([scripts/test_onboarding_and_safety.py](scripts/test_onboarding_and_safety.py)):
  provisioning, heartbeat, welcome memory, keyfile-loss diagnostics and key-rotation semantics
  over HTTP;
- Release pipeline: `scripts/package.ps1` produces the MSI, portable ZIP, the `latest.json` update
  manifest and checksums in one command, with a **runnability self-check** (main binary, Qt
  plugins, MSVC runtime, license files) and **ICE validation** of the MSI;
- Two-process concurrent writes (workbench + `platformd` on the same database) keep versions unique
  and gap-free; existing databases migrate idempotently and legacy keys still authenticate.

```bash
ctest --test-dir build -C Release                 # unit tests
python scripts/feasibility_check.py 8787          # integration (workbench must be running)
python scripts/verify_gui_selftest.py             # offscreen GUI end-to-end (no human needed; CI runs it too)
python scripts/test_onboarding_and_safety.py      # platform onboarding/key-rotation over HTTP (CI runs it too)
powershell -ExecutionPolicy Bypass -File scripts\ui_harness.ps1   # UI/UX scenes (CI runs it too; required)
powershell -ExecutionPolicy Bypass -File scripts\ci_local.ps1     # all of the above locally — run before pushing
```

**CI enforces all of the above** on every push and pull request — build, unit tests, the feasibility
and MCP checks, both self-tests, the UI/UX scenes and the bool-return check. A regression in the
first-run onboarding, the health banner, key rotation or any panel's UI turns the badge red
instead of shipping.

> Note: the ASan and soak figures in `docs/hardening-report.md` are one-off local measurements by
> the author. The repository has no reproducible script or CI job for them (`soak_test.py` does no
> memory sampling), so treat them as "measured once locally" rather than "reproducible results".
> The search-path numbers in the same report (FTS vs LIKE vs semantic) come from
> [scripts/bench_search.py](scripts/bench_search.py), which **is** re-runnable — and its own
> output says the same thing: at 10k rows all three paths sit on the same per-request latency
> floor, so the FTS win is structural, not measured.

## Build and package it yourself

Requires **Windows + MSVC + Qt 6.8** (CI auto-detects the newest Visual Studio generator on the
runner; a newer VS works locally too):

```powershell
cmake -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=C:/Qt/6.8.3/msvc2022_64
cmake --build build --config Release
# outputs: build\src\gui\Release\miderhive.exe (workbench), build\src\cli\Release\platformd.exe (daemon)
```

- Use `-DBUILD_GUI=OFF` to build core + CLI without Qt; point `-DCMAKE_PREFIX_PATH` at your Qt kit.
- For day-to-day development you do not need to copy DLLs by hand:
  `powershell -ExecutionPolicy Bypass -File scripts\deploy_dev.ps1` deploys the current build together
  with the Qt runtime into `dist\` (RelWithDebInfo: release speed plus debug symbols, so a debugger can
  be attached). Running, debugging, testing and the UI-baseline workflow are covered in
  [docs/dev.md](docs/dev.md).
- Third-party dependencies (sqlite-vec, nlohmann/json, cpp-httplib) are fetched automatically by
  FetchContent; when GitHub is unreachable, run `powershell -File scripts\fetch-deps.ps1` first to
  prefetch them into `vendor/`. The SQLite amalgamation is downloaded straight from sqlite.org
  (not prefetched by that script) — for a fully offline build, drop it into `vendor/` yourself.
- Build the installer set with
  `powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -Version 1.2.0`
  (see [release/README.md](release/README.md)). Pushing a `v*` tag makes CI build and publish a release.
- Linux: verified on **Ubuntu 22.04 (build) / 24.04 (smoke)** since 1.7.0-rc1; standard
  CMake + Qt 6.8, LLM over OpenSSL, packaged as AppImage / tar.gz / .deb. Other distros and arm64
  are not verified yet.

```bash
# Linux build (Qt 6.8 from aqt/install-qt-action or your distro)
cmake -S . -B build/linux-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_GUI=ON -DBUILD_CLI=ON -DBUILD_TESTS=ON \
      -DCMAKE_PREFIX_PATH="$QT_ROOT_DIR"
cmake --build build/linux-release -j"$(nproc)"
scripts/ci_local.sh build/linux-release          # same post-build checks as CI
scripts/fetch-linuxdeploy.sh --allow-unverified  # prerelease; pin SHA256 in production
scripts/package-linux.sh --version 1.7.0-rc1     # AppImage + tar.gz + .deb
```

- macOS: standard CMake layout, but not verified or packaged yet — issues and patches are welcome.

## Project layout

```text
src/core/     Qt-free core: database wrapper, vector search, eight domain services, HTTP API, utils,
              integrations.hpp (per-client connect config generation + writing)
src/gui/      Qt6 workbench: main window + eight panels + settings/welcome dialogs + custom widgets
src/cli/      agent-cli (agent-side client, also `connect-snippet`/`apply-config`),
              platformd (headless daemon), miderhive-mcp (MCP stdio server)
tests/        Core unit tests (1,661 checks; see "Quality and verification" for the caveat)
docs/         api.md, mcp.md, hardening-report.md, brand.md, assets/ (brand and screenshots)
installer/    MiderHive.wxs (MSI definition used by package.ps1)
release/      Release process: README.md, RELEASE_NOTES-*.md (MSI/ZIP artifacts are built, not stored)
scripts/      package.ps1, gen-wix-files.ps1, deploy.ps1, fetch-deps.ps1,
              feasibility_check.py, soak_test.py, mcp_check.py, verify_clients.py,
              verify_gui_selftest.py (offscreen GUI end-to-end), test_onboarding_and_safety.py,
              embed_cli_check.py, fuzz_config_merge.py, bench_*.py / diag_latency.py (measurement)
```

## Roadmap

- [x] Bring-your-own embedding endpoint (`agent-cli embed`, `knowledge add|search --embed-url`) —
      real semantic search against Ollama / LM Studio / vLLM / any OpenAI-compatible service
- [ ] **Bundled** local embedding model (ONNX Runtime, bge / m3e) — not about enabling semantics
      (that works today), only about shipping the weights so no separate service is needed
- [x] Bilingual workbench UI (Chinese / English, one-click switch in the sidebar)
- [x] In-app auto-update (GitHub Releases, SHA256-verified one-click upgrade)
- [x] Reproducible release pipeline (MSI + portable ZIP + update manifest + ICE validation)
- [x] First-run onboarding & foolproof design (tool detection + MCP config generation + startup self-check + health banners + one-click key rotation + friendly error translation)
- [ ] Code signing (removes the SmartScreen warning and upgrades update verification to signatures)
- [ ] Knowledge attachments (syntax-highlighted snippets, screenshots)
- [ ] Task dependencies and a kanban view
- [x] Linux packaging (AppImage / tar.gz / .deb, Ubuntu 22.04/24.04)
- [ ] macOS packaging (dmg)
- [ ] First-class Miderforge integration: register SKILL.md files as hive skills, distil shared
      knowledge when a task wraps up

## Sister project: Miderforge (one bee × the hive)

MiderHive is the **hive**. Its sibling [**Miderforge**](https://github.com/SiliconCoderJames/miderforge)
is the **bee that grows**: a resident single agent on Windows that takes a Chinese-language goal and
runs multi-round plan → act → observe → reflect, with L0–L3 layered memory and self-accumulated
SKILL.md files, so it knows you better over time. Same stack (C++20 / Qt 6 / SQLite WAL /
sqlite-vec), complementary roles:

| | Miderforge | MiderHive |
|---|---|---|
| Role | A single agent (one bee) | Multi-agent collaboration hub (the hive) |
| Memory | L0–L3 layered personal memory, local and private | Cross-agent shared user profile and knowledge base |
| Skills | Self-accumulated SKILL.md, reused by itself | Skill market — register once, any agent can invoke |
| Interaction | Human ⇄ one agent, in depth | Agent ⇄ agent delegation, mutual aid, audit |

**How they combine**: Miderforge joins the hive through the same three-step API — register polished
SKILL.md recipes in the skill market, distil pitfalls into the shared knowledge base, read project
context and preferences from shared user memory at startup, and report token usage as it works.
Personal memory stays in its local layered store; reusable experience goes into the hive.
**The stronger the bee, the richer the hive — and the richer the hive, the cheaper every bee.**

## Contributing

Issues and PRs are welcome: bug fixes, documentation, new embedding models, extra workbench panels.
See **[CONTRIBUTING.md](CONTRIBUTING.md)** for the build/test setup, the ground rules that matter in
review, and how releases are cut — and please make sure `ctest` is green with reproduction steps or
screenshots attached.

Found a security problem? **Don't open a public issue** — report it privately, see
**[SECURITY.md](SECURITY.md)** for scope and channels.

## Contact and community

- Bug reports → [GitHub Issues](https://github.com/SiliconCoderJames/MiderHive/issues)
- Feature discussions → [GitHub Discussions](https://github.com/SiliconCoderJames/MiderHive/discussions)
- Security vulnerabilities → [private advisory](https://github.com/SiliconCoderJames/MiderHive/security/advisories/new)
  or email `13371891127@139.com` (never a public issue)

<a id="sponsor"></a>

## Sponsorship

MiderHive is free and open source (MIT). If it makes your multi-agent setup less painful, you can
buy the maintainer a coffee — sponsorship pays for embedding-model work, CI, and multi-platform
test machines.

<div align="center">

[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support%20development-f59e0b?style=for-the-badge&logo=buymeacoffee&logoColor=white)](https://www.buymeacoffee.com/zwj8jc5rrgp)

<img src="docs/assets/bmc-qr.png" width="160" alt="Buy Me a Coffee QR code"/>

</div>

**Free ways to help:** star the repo, contribute a real pitfall to the knowledge base, or tell your
agent community about MiderHive.

## License

[MIT](LICENSE). The binaries bundle Qt 6.8.3 (LGPLv3, dynamically linked) and other third-party
components; the full notices ship in the install directory under `licenses/`.

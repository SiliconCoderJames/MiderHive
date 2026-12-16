## MiderHive 1.7.0-rc1

Local-first collaboration hub for AI agents. This is the first prerelease with an official
**Linux x86_64** build; Windows remains the fully supported platform.

### Windows x64

* `MiderHive-1.7.0-rc1-x64.msi` — per-user install (no administrator rights)
* `MiderHive-1.7.0-rc1-win64-portable.zip` — unzip and run `miderhive.exe`
* `SHA256SUMS.txt` — checksums

The Windows binaries are **not code-signed**, so SmartScreen may warn on first launch.
Your data lives in `%USERPROFILE%\.miderhive` and is **not** removed on uninstall.
Upgrading from 1.6.2 keeps all data; there is no database migration in this release.

### Linux x86_64 (new)

* `MiderHive-1.7.0-rc1-x86_64.AppImage` — run directly; needs `libfuse2`
  (`sudo apt install libfuse2` on Ubuntu)
* `MiderHive-1.7.0-rc1-linux-x86_64.tar.gz` — portable directory; run `./AppRun` or
  `./usr/bin/miderhive`
* `miderhive_1.7.0~rc1-1_amd64.deb` — `sudo apt install ./miderhive_1.7.0~rc1-1_amd64.deb`
  (installs under `/opt/miderhive`, adds `/usr/bin/miderhive`, `agent-cli`, `platformd`,
  `miderhive-mcp`)
* `SHA256SUMS-linux.txt` — checksums; verify with `sha256sum -c SHA256SUMS-linux.txt`

Linux notes:

- The Qt runtime is bundled; no system Qt is required.
- Data lives in `~/.miderhive` and is not removed on uninstall. On Linux the data directory is
  `0700` and key/config files are `0600`.
- **No in-app auto-update on Linux** in this prerelease. Download manually from Releases and
  verify `SHA256SUMS-linux.txt`.
- Binaries are not code-signed; the desktop may prompt on first AppImage launch.
- LLM calls use OpenSSL. Set `MIDERHIVE_CA_BUNDLE` for a private CA; proxies are read from
  `HTTPS_PROXY` / `HTTP_PROXY` / `NO_PROXY`.
- Verified on Ubuntu 22.04 (build) and Ubuntu 24.04 (AppImage smoke test). Other distributions
  and arm64 are not tested.

### What changed

- This prerelease also includes centralized prompt governance, safer Copilot setup output,
  UTF-8-safe digest runs, and the latest Windows UI/dialog fixes from master.
- Full Linux port: CMake platform guards, OpenSSL-backed LLM transport, XDG config paths for
  the agent connect wizard, Linux font fallbacks, tray-less desktop handling, and `0600`
  permissions for key/config files.
- Linux packaging: AppImage, portable tar.gz and `.deb`, produced by the release workflow on
  Ubuntu 22.04.
- Linux CI: build, unit tests, integration checks, MCP check, GUI self-test, UI harness,
  platformd smoke test, AppImage packaging and a 24.04 AppImage smoke test.
- Windows build and release pipeline are unchanged.

### Known issues

- No code signing on either platform; Linux has no in-app auto-update.
- The UI harness reuses the Windows structure baselines on Linux; font-metric differences may
  require a Linux-specific baseline set in a follow-up.
- macOS remains unverified.

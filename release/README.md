# Release process

MiderHive ships from GitHub Releases. A `v*` tag (or a manual `workflow_dispatch` run with a
version) triggers `.github/workflows/release.yml`, which runs two jobs:

1. **Windows** (`windows-release`): builds with MSVC + Qt 6.8.3, packages the MSI and portable
   ZIP, signs `latest.json` with the RSA-2048 update key (`latest.json.sig`), runs unit tests,
   creates the GitHub Release and uploads the Windows assets.
2. **Linux** (`linux-release`, `needs: windows-release`): builds with Ninja + Qt 6.8.3 on
   Ubuntu 22.04, runs `ctest` and the `platformd` smoke test, packages
   `MiderHive-<version>-x86_64.AppImage`, `MiderHive-<version>-linux-x86_64.tar.gz` and
   `miderhive_<version>_amd64.deb`, then uploads them to the same Release.

## Version and tag

- Set `project(MiderHive VERSION x.y.z)` in `CMakeLists.txt`.
- Tag `vx.y.z` (or `vx.y.z-rc1` for a prerelease). The workflow resolves the version from the
  tag; `workflow_dispatch` takes an explicit version input.
- `latest.json` is Windows-only (the in-app updater fetches it). Linux has no auto-update in
  1.7.0-rc1; Linux users verify `SHA256SUMS-linux.txt` and install manually.

## Local packaging

Windows:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -Version 1.7.0-rc1 `
  -QtPrefix C:/Qt/6.8.3/msvc2022_64 -Generator "Visual Studio 17 2022"
```

Linux (Ubuntu 22.04+):

```bash
cmake -S . -B build/linux-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_GUI=ON -DBUILD_CLI=ON -DBUILD_TESTS=ON \
      -DCMAKE_PREFIX_PATH="$QT_ROOT_DIR"
cmake --build build/linux-release -j"$(nproc)"
scripts/fetch-linuxdeploy.sh --allow-unverified   # pin SHA256 for production
scripts/package-linux.sh --version 1.7.0-rc1
```

Artifacts land in `release/` (gitignored). The Linux package bundles the Qt runtime; the `.deb`
installs to `/opt/miderhive` and adds `/usr/bin` wrappers.

## Release notes

`release/RELEASE_NOTES-<numeric-version>.md` is used as the GitHub Release body. The workflow
uses the numeric version (`1.7.0`), so a `1.7.0-rc1` tag must still have
`RELEASE_NOTES-1.7.0.md`. Write both the Windows and Linux notes in that file.

## Known limitations (1.7.0-rc1)

- No code signing on either platform; Linux artifacts are verified with `SHA256SUMS-linux.txt`.
- No in-app auto-update on Linux.
- Linux is verified on Ubuntu 22.04 (build) and 24.04 (AppImage smoke); other distributions and
  arm64 are not tested.
- The Linux AppImage needs `libfuse2`; use the tar.gz if FUSE is unavailable.

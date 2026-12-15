# Linux packaging

This directory holds the Linux desktop integration files used by
`scripts/package-linux.sh`:

- `miderhive.desktop` — application menu entry (`Exec=miderhive`).
- `miderhive.png` — 256×256 icon (from `docs/assets/logo.png`).
- `miderhive.service` — example systemd **user** unit for `platformd`
  (documentation only; the `.deb` does not install or enable it).

The AppImage and tar.gz bundle the Qt runtime; the `.deb` installs the
same tree under `/opt/miderhive` and creates `/usr/bin` wrappers for
`miderhive`, `agent-cli`, `platformd`, and `miderhive-mcp`.

Build/package:

```sh
cmake -S . -B build/linux-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_GUI=ON -DBUILD_CLI=ON -DBUILD_TESTS=ON \
      -DCMAKE_PREFIX_PATH="$QT_ROOT_DIR"
cmake --build build/linux-release -j"$(nproc)"
scripts/fetch-linuxdeploy.sh --allow-unverified   # CI should pin SHA256
scripts/package-linux.sh --version 1.7.0-rc1
```

Artifacts land in `release/`:

- `MiderHive-<version>-x86_64.AppImage`
- `MiderHive-<version>-linux-x86_64.tar.gz`
- `miderhive_<version>_amd64.deb`
- `SHA256SUMS-linux.txt`

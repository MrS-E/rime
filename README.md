# rime

`rime` is a native C11 package manager for macOS (`arm64`) that combines Nix-style immutable, input-hashed dependency isolation with hand-writable `.toml` recipes and scoped macOS `.app`/`.pkg` management. The CLI entrypoint in `main.c` dispatches into subsystems under `src/` (`core/`, `db/`, `recipe/`, `fetch/`, `build/`, `macho/`, `store/`, `cask/`, and `import/`).

Traditional macOS package managers either mutate shared `/opt/homebrew/lib` trees or require learning the Nix language and runtime. `rime` keeps CLI tools isolated in content-addressed store directories with exact Mach-O library paths, while keeping GUI apps safe from `/Applications` vs. `~/Applications` collisions and Sparkle auto-update downgrades.

## How it works

`rime` separates user scope (`~/.local/rime` and `~/Applications`, rootless) from global scope (`--scope=global`, `/opt/rime` and `/Applications`). Each scope has its own `rime.sqlite` database as the sole source of truth for installed packages, dependency edges (`dynamic`, `static`, `build`), and casks.

```text
  .toml recipe (hand-written or imported)
       │
       ├──► CLI: scrubbed build ─► native Mach-O rewrite + codesign ─► immutable store + bin/
       │
       └──► Cask: .dmg/.zip/.pkg ─► CoreFoundation Info.plist check ─► Applications + sqlite
```

CLI packages build in a scrubbed environment (`SDKROOT` pinned via `xcrun`, host `DYLD_*` and `PKG_CONFIG_PATH` cleared, `-Wl,-headerpad_max_install_names` enabled). Post-build, `rime` parses every Mach-O slice natively via `<mach-o/loader.h>`, rewrites cross-package links to exact absolute store paths and intra-package links to `@loader_path`, ad-hoc signs with `codesign`, and fails the build if anything links outside Apple's system whitelist or `rime`'s active store. `rime gc` sweeps store entries that are not `installed_on_request` and have no remaining `dynamic` runtime dependents.

Cask installs extract `.dmg`/`.zip`/`.tar.*` archives, read `CFBundleIdentifier` and versions directly via `CoreFoundation`, and block installation if the same Bundle ID is already installed in the opposite scope (unless `--force` is passed). `.app` bundles are copied with `ditto` and checked against live on-disk `Info.plist` versions during `outdated` so Sparkle self-updates are not accidentally downgraded.

## Ecosystem importers

`rime import brew-cask`, `rime import brew-formula` (source-only, ignoring bottles), and `rime import nix` (`tree-sitter-nix` AST extraction) emit canonical `.toml` recipes without any runtime dependency on Ruby, Python, or Nix.

## Building and testing locally

Configure, build, and run the full CTest suite (requires CMake 4.4+ and Apple Command Line Tools):

```bash
cmake -S . -B cmake-build-debug
cmake --build cmake-build-debug -j8
ctest --test-dir cmake-build-debug -j8 --timeout 60 --output-on-failure
```

To test `rime` at your desk without touching `/opt/rime`, `~/.local/rime`, or `/Applications`, redirect both scope roots:

```bash
RIME_USER_ROOT=/tmp/rime-user RIME_GLOBAL_ROOT=/tmp/rime-global ./cmake-build-debug/rime list
```

## Optional modes and current limitations

- Use `--scope=global` for `/opt/rime` and `/Applications` (required for `.pkg` installers), `--force` to override cross-scope Bundle ID blocks or downgrades, `--zap` with `remove` to delete declared app data, `--no-quarantine` to skip `com.apple.quarantine`, and `--json` on `info`.
- Binary-only casks without an `.app` or `.pkg` artifact are rejected.
- `rime import nix` is best-effort AST extraction: dynamic Nix expressions, `patches`, `cargoHash`/`vendorHash`, and custom hooks emit `# TODO(rime-import): ...` comments for manual review rather than evaluating Nix.
- `zap` and `delete` uninstall paths are restricted to ASCII-only paths to guard against APFS Unicode normalization edge cases.
- Milestone 1 has no Homebrew bottle pouring, no `sandbox-exec` build sandboxing, no root daemon, and targets macOS `arm64` only.

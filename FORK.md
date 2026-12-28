# This fork (aka-netzero/d2r-pcvr)

A working copy of [bearstonem/d2r-pcvr](https://github.com/bearstonem/d2r-pcvr) (D2R VR) that we
play from and fix together. The rest of this repository is upstream's. Their
[INSTALL-WINDOWS.md](INSTALL-WINDOWS.md), [CONTRIBUTING.md](CONTRIBUTING.md) and
[SETTINGS.md](SETTINGS.md) still apply. This file covers what's different here.

## Branches and releases

| What | Where |
|---|---|
| Upstream releases, unchanged | `main` (follows bearstonem's `main`) |
| Our fixes on top of the current upstream release | `local-fixes` |
| Builds to play | [Releases](https://github.com/aka-netzero/d2r-pcvr/releases), tagged `v<upstream version>-local.<n>`, e.g. `v0.4.2-local.1` |

Our releases contain only `d2rl-pcvr.dll`, the mod's main plugin. Everything else comes from the
official installer of the same upstream version.

## Installing a release (players)

1. Install the **official** D2R VR of the version the release names, e.g. `D2R-PCVR-Setup-0.4.2.exe`
   from [bearstonem's releases](https://github.com/bearstonem/d2r-pcvr/releases). Check that it runs.
   The full first-time setup (Steam, SteamVR, the headset) is in [INSTALL-WINDOWS.md](INSTALL-WINDOWS.md).
2. Close the game and D2RLoader.
3. Download the release zip and open `<D2R folder>\mods\D2R-PCVR\d2rloader\plugins\`.
   With Steam that's usually
   `C:\Program Files (x86)\Steam\steamapps\common\Diablo II Resurrected\mods\D2R-PCVR\d2rloader\plugins\`.
4. Rename the existing `d2rl-pcvr.dll` to `d2rl-pcvr.dll.bak` (to go back later) and copy the
   release's `d2rl-pcvr.dll` in its place. The zip's `.sha256` file has its checksum.
5. Launch. D2RLoader asks once, **on the PC monitor**, to allow the changed plugin. Click **Allow**.
   It asks again after every DLL change. If the game seems to hang on start, take the headset off
   and look for this prompt.

Your settings stay in `d2r_pcvr.ini`, next to the DLL. Neither the DLL swap nor the official
installer has reset it so far, but back it up before installing anyway.

To go back: close the game, delete `d2rl-pcvr.dll` and rename `d2rl-pcvr.dll.bak` back.

## Playing together (TCP/IP)

D2RLoader refuses a join when host and client don't run the same gameplay setup. The game shows
"environment mismatch", and the log line is `D2RLoaderEnvironmentMismatch`.

- **Upstream's DLL is compared byte for byte.** Any rebuild, even one log line different, can't
  play with the official DLL, and two official versions can't play together either.
- **Our builds embed `[d2rl] match`** ([vr/pcvr_netmatch.toml](vr/pcvr_netmatch.toml)), but under
  D2RLoader 1.4.1 that only adds `netcompat` to the comparison; the DLL's binary identity is still
  compared too. Measured 2026-12-28: two builds of the same commit, one per machine, were refused
  ("shared plugin changed"), and a rebuild changed the `shared-plugin` fingerprint row.
  **Host and client must run the same DLL file.** Publish the host's DLL as a release asset and have
  every player install it (see release v0.4.3-local.2).
- **Before joining**, both players compare the `Setup checksum` line (a short code such as `SQAY`)
  in `<D2R folder>\d2rloader\logs\d2rloader.log`. Same code: the join works. Different: compare the
  `[FINGERPRINT]` table above it to see which group differs.

**Raise `netcompat`** in `vr/pcvr_netmatch.toml` in any change that alters gameplay host and
client must agree on, such as combat, damage, items, monsters, skills, saves or anything the
server computes. Builds with different numbers then refuse each other, instead of desyncing in the
middle of a game. UI, rendering, input, VR comfort and debug tools don't need a new number. When
unsure, raise it and say so in the release notes.

The check is a safety net, not a guarantee: it only knows what `netcompat` tells it.

## Building

### Requirements

- Windows 10 or 11, 64-bit.
- [Git for Windows](https://git-scm.com/download/win).
- Windows PowerShell 5.1, which comes with Windows.
- Internet for the first setup, and about 2 GB of disk: 1.2 GB for the toolchain in `deps/`, 300 MB for the build in
  `build-frame/`.
- To test in game: D2R (Steam or Battle.net) with the official D2R VR installed, and a PC VR
  headset with SteamVR or another OpenXR runtime.

You don't need Visual Studio, a system-wide CMake, Python or a compiler. The setup script
downloads pinned, checksum-verified copies into `deps/`, which git ignores:

| Tool | Version |
|---|---|
| LLVM-MinGW (clang) | 20260616 UCRT x86_64 |
| CMake | 4.4.4 |
| Ninja | 1.13.2 |
| Python (embedded, for build helpers and tests) | 3.12.10 |
| D2RLoader PluginSDK, OpenXR SDK, Box3D | pinned commits, see `steamvr/setup_windows_tools.ps1` |

### First time

```powershell
git clone https://github.com/aka-netzero/d2r-pcvr.git
cd d2r-pcvr
git switch local-fixes
git remote add upstream https://github.com/bearstonem/d2r-pcvr.git
powershell -NoProfile -ExecutionPolicy Bypass -File steamvr/setup_windows_tools.ps1
```

### Build and test

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File steamvr/build_windows.ps1 -Test
```

The output is `build-frame\windows-native\d2rl-pcvr.dll`. A full build takes several minutes; after
a change it takes a few. `-Test` runs the unit tests (325 at v0.4.2) and the script fails if any
fail. Don't push a branch that fails them.

### Trying a build in the game

1. Close the game and D2RLoader. The DLL is locked while they run.
2. Copy `build-frame\windows-native\d2rl-pcvr.dll` over the one in the game's `plugins` folder.
   Keep the official one as a `.bak` the first time.
3. Launch and click **Allow** on the PC monitor.

Logs, for when something goes wrong:

| Log | What's in it |
|---|---|
| `<D2R folder>\d2rloader\logs\d2rloader.log` | Loader: plugin load errors, the multiplayer fingerprint, join results |
| `<D2R folder>\mods\D2R-PCVR\d2rloader\logs\d2r-vr-frame.log` | The mod: rendering, VR, UI (`.previous.log` is the last session) |
| `<D2R folder>\mods\D2R-PCVR\d2rloader\logs\d2r-pcvr-vrcam.log` | The mod's camera and patches |

Many `[ERROR] ... could not install a Native Hook ... game bytes did not match` lines at startup
are expected. The mod probes for several game builds and uses whichever matches.

`d2r_pcvr.ini` is re-read while the game runs, so most setting changes need no restart.
Debug captures that write to the logs, each started by setting a new non-zero number:

| Key | Captures |
|---|---|
| `[debug] profile_capture` | per-frame CPU/GPU timings, 360 frame pairs |
| `[debug] draw_sampler` | where the draw thread's time goes, 30 s |
| `[debug] task_gpu` | GPU time per render task (work in progress: reads zero so far) |

Set them back to `0` for normal play. They cost a little frame rate.

## Working on it together

- Branch from `local-fixes` for each change (`git switch -c fix/what-it-fixes local-fixes`) and
  open a pull request into `local-fixes`. Keep `main` matching upstream.
- One change per PR, with what you tested in game (and on which headset). Note it in the PR if it
  changes `netcompat`.
- Keep your own `d2r_pcvr.ini` edits, logs and DLLs out of commits.

### Taking a new upstream release

```powershell
git fetch upstream
git switch main
git merge --ff-only upstream/main
git push origin main
git switch local-fixes
git merge main            # resolve conflicts, then build with -Test
git push origin local-fixes
```

A new upstream version changes the plugin version, so everyone installs the new official version
and a new release of ours together.

### Making a release

1. On an up-to-date `local-fixes` with no uncommitted changes, build with `-Test`.
2. Tag the commit: `git tag -a v0.4.2-local.2 -m "..."` and `git push origin v0.4.2-local.2`.
   Count up the last number; start again at `.1` for a new upstream version.
3. Zip `d2rl-pcvr.dll`, its checksum (`Get-FileHash d2rl-pcvr.dll`) and a short readme. The readme
   says which official version to install first and what changed.
4. On GitHub, under **Releases**, choose **Draft a new release**, pick the tag, attach the zip and
   mark it **pre-release**. List the changes, and say whether `netcompat` changed, because players
   on different numbers can't play together.

## License

MPL 2.0, like upstream (see [LICENSE](LICENSE)). Anyone who gets one of our DLLs must be able to
get its source. Building releases from pushed tags in this public repository covers that.

# tox2-launcher

Builds the game from a player's decrypted disc folder and firmware update file in one run.

## What it does

`tox2-launcher.exe` builds *Tales of Xillia 2* (BLJS10188) from your own copy of the game and puts the
result in your game folder. In one run it:

1. Asks for the decrypted disc folder (the folder that contains `PS3_GAME`) and for `PS3UPDAT.PUP`, and
   checks both before it downloads anything: the title ID in `PS3_GAME/PARAM.SFO`, and the size and
   SHA-256 of `PS3_GAME/USRDIR/EBOOT.BIN` and of the PUP. Only the Japanese release and PS3 system
   software 4.93 are accepted. Your files are opened read-only.
2. Shows what it will download and asks once for the licences it needs (see
   [Licences](#licences)).
3. Downloads the build tools into a work directory, fetches the game's source code, and builds the game
   there. Outside that directory it installs only the GameInput runtime, after an administrator
   prompt (see [Administrator prompt](#administrator-prompt)).
4. Places the game in `<game-dir>/tox2/` and deletes the work directory.

The game is then `<game-dir>/tox2/bin/tox2_game.exe`. Start it by double-click or from a shortcut; it
needs no arguments.

The launcher builds the source commit it was released from, so each launcher release gives one fixed
version of the game. It never uploads anything. The build tools and the output are not redistributed:
the output contains files decrypted from your copy of the game and must not be shared.

## Requirements

- Windows 10 or 11, 64-bit. The launcher does not run on other systems yet.
- A GPU and driver with Vulkan 1.3 to run the game.
- A network connection for the downloads.
- The disc folder (decrypted, with `PS3_GAME` inside) and `PS3UPDAT.PUP` of PS3 system software 4.93
  (206197916 bytes). Sony publishes only the latest firmware, so the file has to come from an earlier
  download. The launcher refuses any other version.
- Disk space, download size, memory and CPU time as in the table below.
- Visual Studio is not required. If Visual Studio 2026 (version 18) with the C++ tools and a complete
  Windows SDK is installed, the launcher uses it. Otherwise it downloads the Microsoft C++ runtime
  headers and Windows SDK itself.

| Resource | Approximate figure |
| --- | --- |
| Download | about 1.1 GB when the Microsoft toolchain is downloaded; less when Visual Studio is used |
| Disk, work directory, at its largest | about 8 GB, 7.8 GiB (the launcher requires about 9.2 GB, 8.6 GiB, free, which includes a 10 % margin) |
| Disk, game folder | about 0.2 GB (the launcher requires about 0.2 GB free) |
| RAM | at least about 2 GB (unpacking LLVM alone uses about 1.3 GB), plus about 0.45 GB for each parallel compile job |
| CPU time | about 950 CPU-seconds for the build; about 1,000 for the whole run with Visual Studio, about 1,250 when the Microsoft toolchain is downloaded |

The figures are approximate. They come from one clean run on a development machine and are rounded.
The launcher checks free disk space on the work directory's drive and on the game folder's drive
before it downloads anything. It picks the number of compile jobs from the CPU count and the installed
memory (`--jobs` overrides it). Wall time depends on the number of CPU cores and on the connection.

## Running it

Double-click `tox2-launcher.exe`. It opens a folder dialog for the disc folder, then a file dialog for
`PS3UPDAT.PUP`. Selecting the `PS3_GAME` folder itself also works.

The PvP launcher first asks whether your game is a disc folder or an `.iso` file. A **decrypted** disc
image (`.iso`) is read in place: the launcher checks it and takes `EBOOT.BIN` out of it, the game is
placed in a `tox2-pvp` folder next to the image, and the game reads its disc files straight from the
image every time it starts. Nothing is unpacked, so no extra disk space is needed for the disc, but the
`.iso` has to stay where it is (move it, and the game folder with it, together). An encrypted image (a
1:1 disc dump) is refused: only its folder list is readable without the disc key. Only the Japanese disc
(BLJS10188) is supported; another region's disc or image is refused right away. `--game-dir` also
accepts the path of an `.iso`. After the checks it prints the download plan and asks for the licences
with `y`. The build then runs without further questions, so you can leave the computer after the first
minutes.

### English text

The Japanese disc has Japanese text only. The PvP launcher can build English text (Japanese voices stay)
from your own **North American** copy (BLUS31397), as a decrypted disc folder or `.iso`. After the
Japanese disc it asks for it; type `s` to skip and keep the Japanese text, or pass `--usa-dir`. It
checks both discs' text archives (`FILEHEADER.TOFHDB` by SHA-256, `TLFILE.TLDAT` by size), then takes
the English string of every text key from the North American archive and rebuilds the Japanese text
tables with it; about 84 % of the text becomes English, the rest has no English counterpart and stays
Japanese. After the build it writes the game's install data (`dev_hdd0/game/BLJS10188_INSTALL`, about
2.8 GiB, what the game otherwise copies from the disc on its first start) with the English text into
the save location; an install that is already English is left alone. The result is checked against
the SHA-256 of the English patch it reproduces, so every player gets the same files.

The launcher contains no text of the game: the English text is built from your two discs on your
computer, and it must not be shared. The method is the English text patch by RaeveinFG and Raven;
the archive format follows [TLTool](https://github.com/DaZombieKiller/TalesOfTools) (MIT).

### English DLC

The downloadable content (costumes and items) has text that neither disc has in English. **DLC English
translation by Raven**: her translation of its 76 text lines is part of the launcher, with her
permission. After the North American copy the PvP launcher asks for your own DLC; type `s` to skip,
or pass `--dlc-dir`. Give it one of these:

- **Your DLC, already decrypted**: the `BLJS10188` folder with `PARAM.SFO` and `USRDIR/<number>/`
  holding `FILEHEADER.EDAT` and `TLFILE.EDAT` as plain archives. The launcher does not decrypt
  anything and holds no key: an encrypted file is refused, so decrypt your DLC first with a tool of
  your choice. Any subset of the 14 packs works.
- **The DLC English patch's zip**, if you already have it. The launcher does not download it and
  does not say where to get it.

Each pair is checked by SHA-256 against the original and against the English build, so only the
known release of the DLC is accepted. The Japanese text tables of each pair are rebuilt with the
English lines and appended in the same way as for the disc, and the result is checked against the
English build. The DLC is written to `dev_hdd0/game/BLJS10188` in the save location; other files
there are kept. The English DLC needs the English text: without a North American copy it is skipped.
The decrypted DLC files and the English result are game data and must not be shared.

At the end the PvP launcher puts a **Tales of Xillia 2 PvP** shortcut on your desktop (replaced on every
run) and asks whether to start the game now. The window stays open until you press Enter.

The PvP launcher remembers the disc folder, the PUP, the North American copy and the DLC of the last run in
`%LOCALAPPDATA%\tox2-pvp\launcher-inputs.json`. A later release shows them and asks
`Use the same files again?`; answer `n` to pick others. `--game-dir` and `--pup` always win over them.

From a terminal, pass the paths and skip the dialogs:

```
tox2-launcher.exe --game-dir "<game-dir>" --pup "<path>\PS3UPDAT.PUP"
```

| Option | Meaning |
| --- | --- |
| `--game-dir DIR` | The decrypted disc folder, or a decrypted `.iso`. A folder dialog opens if it is omitted. |
| `--pup FILE` | `PS3UPDAT.PUP`. A file dialog opens if it is omitted. |
| `--usa-dir DIR` | The North American disc (BLUS31397), folder or `.iso`, for the [English text](#english-text). Without it, and with `--no-dialogs`, the text stays Japanese. |
| `--dlc-dir DIR` | Your decrypted DLC (the `BLJS10188` folder) or the DLC English patch's zip, for the [English DLC](#english-dlc). It needs `--usa-dir`. |
| `--no-dialogs` | Never open a dialog. A missing `--game-dir` or `--pup` is then a usage error. |
| `--work-dir DIR` | The work directory. It must follow [the path rule](#the-work-directory). |
| `--jobs N` | The number of parallel compile jobs. The default depends on the CPU count and the memory. |
| `--force-xwin` | Download the Microsoft C++ runtime and Windows SDK even if Visual Studio is installed. |
| `--keep-work-dir` | Keep the work directory after a successful run. |
| `--accept-licenses` | Accept the licences without the question (see [Licences](#licences)). |
| `--skip-gameinput` | Do not check for or install the GameInput runtime. The game starts without gamepad support. |
| `--source-repo URL\|PATH`, `--source-ref COMMIT` | Build another source than the one the launcher was released from. Used by developers; a released launcher needs neither. |
| `--version` | Print the launcher version, the source commit and the repository. |
| `--licenses` | Print the licence notices of the software inside the launcher. |
| `--help` | Print the usage text. |

Exit codes: 0 success, 1 failure, 2 usage error, 3 an input was refused by the checks, 130 interrupted
(Ctrl+C or closing the window; no build process is left running).

## What it downloads

Every file the launcher downloads itself is checked against a fixed SHA-256 (and size) built into the
launcher. HTTPS is used throughout.

| Item | From |
| --- | --- |
| LLVM (compiler and linker, 276 MB), CMake, Ninja, MinGit | GitHub releases of the projects |
| Python (embeddable package) | python.org |
| Vulkan SDK files (the shader compiler library and headers, taken from LunarG's installer) | sdk.lunarg.com |
| Source code of the game, with its submodules | the repository the launcher was released from, at one fixed commit |
| FFmpeg libraries | GitHub release named in the source's `cmake/ffmpeg.cmake` |
| GameInput package | nuget.org, named in the source's `cmake/gameinput.cmake` |
| xwin and Microsoft C++ runtime and Windows SDK packages (only without Visual Studio) | GitHub releases of xwin, and Microsoft download servers |
| Decryption keys and the UI fallback font | fetched by the build from GitHub, each pinned by CMake |

## Licences

The launcher asks once, before any download, whether you accept the licences of what it uses:

- the Microsoft C++ runtime and Windows SDK terms (https://go.microsoft.com/fwlink/?LinkId=2086102),
  only when it downloads that toolchain;
- the LunarG Vulkan SDK terms.

A "no" ends the run before anything is downloaded. `--accept-licenses` answers "yes" in advance, for
unattended runs; use it only if you have read the terms. The licence notices of the launcher itself
(the Go libraries inside the executable) are printed by `tox2-launcher.exe --licenses`. The notices of
the game's own third-party components are placed in `<game-dir>/tox2/bin/licenses/`.

## Administrator prompt

The launcher runs without administrator rights, and warns if it was started with them. One step can
ask for them: the game reads gamepads through the Microsoft GameInput runtime. If the runtime is not
installed, the launcher prints "Administrator rights are needed to install the GameInput runtime. A UAC
prompt follows." and starts the installer, which shows the Windows UAC prompt. If you decline, the build
continues and the game starts without gamepad support; run the launcher again to retry, or pass
`--skip-gameinput` to skip the check. Windows may ask for a restart afterwards; the launcher says so at
the end. This is the only system-wide change.

## Where things go

- The game: `<game-dir>/tox2/bin/tox2_game.exe`, with its libraries, the decrypted program files, the
  licence texts and `config.json`. `<game-dir>/tox2/shader_cache/` is created by the game on its first
  start.
- Save data: `%LOCALAPPDATA%\tox2\hdd`, created by the game on its first start. The launcher writes
  this absolute path into `config.json`. The disc folder must not contain it, so a game folder that
  includes `%LOCALAPPDATA%\tox2\hdd` is refused.
- `config.json` is never overwritten. The launcher creates it only if it does not exist. If an existing
  one lacks a setting that the placed layout needs, or holds a different value, the launcher prints one
  line naming the settings and leaves the file as it is. The game rewrites it when you change settings
  in its debug overlay.
- Updating: run a newer launcher release with the same inputs. It replaces the files it placed (it
  records them in `tox2/bin/.launcher-files`), and leaves your `config.json`, your save data and the
  shader cache alone.

## The work directory

The launcher builds in `%LOCALAPPDATA%\tox2-launcher\w`. If that path is not usable (see the rule below),
it uses `<system drive>\tox2-launcher\w`. `--work-dir DIR` chooses another one. The directory is deleted
after a successful run unless `--keep-work-dir` is given, and kept after a failure.

The work directory path must be ASCII only, contain no spaces, and be at most 90 characters long. The
launcher refuses a `--work-dir` that breaks the rule and names the reason. The limit exists because the
build creates paths of up to about 146 characters below the work directory, and Windows tools without
long-path support stop working near 260 characters in total. With a path that is too long (observed
with a work directory of about 200 characters), git cannot check out the source and the decryption tool
cannot read its key file (`cannot read ...\key_vault.h`). The ASCII-only and no-space parts are
precautions: spaces and Japanese characters passed the test on one machine, but the final link of the
game was not tested with them, and a system with a non-UTF-8 code page was not tested at all.

Paths you give for the disc folder and the PUP have no such rule. The launcher copies `EBOOT.BIN` and
the PUP into the work directory, so the build tools never see your paths.

## If it stops

The launcher records finished steps in the work directory and keeps the downloads. Run it again with
the same inputs, and it continues, skipping what is done and re-using the downloaded files whose
checksums still match. The same happens after Ctrl+C. A different launcher release or a different
`EBOOT.BIN` starts the build again but keeps matching downloads.

The full output of every step is in `logs/launcher.log` inside the work directory, which is
`%LOCALAPPDATA%\tox2-launcher\w\logs\launcher.log` by default. After a failure the launcher prints the
work directory and the log path, and the last lines of the failed build step. A kept work directory uses
the disk space of the table above until you delete it.

## Troubleshooting

- **"The inputs cannot be used" (exit code 3).** The message names each problem: another title ID, an
  `EBOOT.BIN` or PUP that differs from the supported one (for example an encrypted dump, or another
  firmware version), a game folder that is not writable, or a `tox2_game.exe` that is still running.
  Fix the problem and run again; nothing was downloaded.
- **Not enough free disk space.** Free space on the drive named in the message, or choose another
  `--work-dir` on a larger drive. The game folder needs space too (about 0.2 GB).
- **"the work directory is in use by another launcher run".** Another launcher process holds the
  directory. Wait for it, or end it, and run again.
- **A path was refused.** `--work-dir` must follow the rule above.
- **The build fails.** Read the last lines the launcher prints, and `logs/launcher.log` for the whole
  output. Running again continues from the failed step.
- **The game does not start, or has no gamepad.** Check that the GPU driver supports Vulkan 1.3. Without
  the GameInput runtime, gamepads are disabled; see [Administrator prompt](#administrator-prompt).
- **"This launcher release is out of date".** A file that the launcher downloads is gone from its
  publisher's server or has changed, so the pinned checksum no longer matches. Get the newest launcher
  release from the releases page of the repository named by `tox2-launcher.exe --version`. Nothing can
  be done with the old release.

## Known limitation

If the game folder, or `%LOCALAPPDATA%` (which holds the save data), contains characters that the
system's ANSI code page cannot represent, for example Japanese folder names on a Windows with a Western
system locale, the game can fail at start-up. The launcher handles such paths when it reads your files
and places the game. The problem is in the game's runtime, not in the launcher. Placing the disc folder
at a path of plain ASCII characters avoids it for the game folder.

## SmartScreen

The launcher is not code-signed, so Windows SmartScreen can show "Windows protected your PC" on the
first start. Choose "More info", then "Run anyway". The SHA-256 sum of each release file is published
next to it on the release page; compare it with the file you downloaded before you run it.

## Removing

Delete `<game-dir>/tox2/` for the game (for the PvP build: `<game-dir>/tox2-pvp/`, the desktop shortcut
and `%LOCALAPPDATA%\tox2-pvp\launcher-inputs.json`), `%LOCALAPPDATA%\tox2-launcher\` for a kept work directory, and
`%LOCALAPPDATA%\tox2\` for the save data (this deletes your saves). The GameInput runtime is a Windows
component and stays installed; remove it in the Windows settings if you do not want it.

## Building the launcher

This section is for contributors. Building needs the Go version named in `go.mod`; players use the
released binary and need no Go.

Run these commands in `tools/launcher/`. A local build has no source commit or repository injected,
so pass `--source-repo` and `--source-ref` when running it (see `--help`).

```
CGO_ENABLED=0 GOOS=windows GOARCH=amd64 go build -trimpath -o tox2-launcher.exe .
CGO_ENABLED=0 GOOS=darwin GOARCH=arm64 go build -trimpath -o tox2-launcher-darwin-arm64 .
```

A release build also sets the version and the source it builds (the release workflow does this
from its own context, so no repository URL is committed):

```
-ldflags "-X main.version=<semver> -X main.sourceCommit=<full commit hash> -X main.sourceRepo=<repository URL>"
```

`tox2-launcher --version` prints these values, and `go version -m tox2-launcher.exe` shows the
`-trimpath` and `CGO_ENABLED=0` build settings.

`package.ps1` (PowerShell 7) builds the Windows launcher from the current commit with these values
filled in and writes `build/launcher/tox2recomp-launcher-<hash>.zip`. The archive holds the launcher,
its notices, this README, and the repository's `README.md`, `LICENSE`, `THIRD_PARTY_NOTICES.md` and
`docs/` at their usual paths. The commit must already be pushed, because the launcher clones it, and
the packaged files must have no uncommitted changes. `-SourceRepo` overrides the URL of the remote
`origin`, and `-AllowUnpushed` skips the push check for a local test.

```
pwsh -NoProfile -File tools/launcher/package.ps1
```

### Third-party notices

`THIRD_PARTY_NOTICES.txt` holds the licence texts of the Go standard library and of every module
linked into the Windows and macOS binaries. It is embedded in the binary and printed by
`tox2-launcher --licenses`. Regenerate it after changing `go.mod` or the imports:

```
go run ./gen/notices
```

The generator reads the module cache (it downloads a missing module) and fails if a linked module has
no licence file. The release workflow regenerates the file and fails if it differs from the committed
one.

### Releases

Pushing a tag `launcher-v<semver>` builds both binaries from the tagged commit and attaches them,
their SHA-256 sums and `THIRD_PARTY_NOTICES.txt` to a GitHub Release. Pull requests that touch
`tools/launcher/` or `config/target.json` run the same checks without publishing.

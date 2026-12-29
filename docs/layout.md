# Repository layout

## Layout

| Path | Contents |
| --- | --- |
| `CMakeLists.txt`, `CMakePresets.json`, `cmake/` | Build configuration (clang, Ninja; the `debug` and `release` presets for Windows, `macos-debug` and `macos-release` for macOS) |
| `cmake/toolchains/macos-homebrew-llvm.cmake` | Toolchain file of the macOS presets: Homebrew's clang, `llvm-ar`, and Homebrew's libc++ link flags; see [Building on macOS](building.md#building-on-macos) |
| `runtime/` | Runtime executable stub (`tox2_runtime`), stub runtimes for generated code (`tox2_ppu_stub`, `tox2_spu_stub`), the runtime core and `tox2_game` (`runtime/src/core`, `crypto`, `lv2`, `hle`, `input`, `rsx`, `media`, `audio`, `spu`, `game_main.cpp`; see [Runtime internals](runtime.md) and [`tox2_game` options](runtime-options.md)) and runtime-side tests |
| `runtime/src/core/host_memory.h`, `host_file.h`, `timer_resolution*.cpp`, `host_priority.*` | The seams to the operating system. Each header has no OS types and one implementation per system: `host_memory_win32.cpp` and `host_memory_posix.cpp` (reserving and committing the guest address space and the fault handler; the POSIX one is for macOS), `host_file_win32.cpp` and `host_file_posix.cpp` (the files behind `cellFs`), `timer_resolution.cpp` (Windows) against `timer_resolution_posix.cpp`, and `host_priority.cpp` (thread priorities on Windows, QoS classes on macOS). Threads, the clock and `fatal.cpp` use in-place `#if` blocks |
| `runtime/src/crypto/` | `tox2_crypto`: AES, AES-CMAC, HMAC-SHA1 and SHA-256 behind `host_crypto.h`, over CNG (`host_crypto_bcrypt.cpp`, Windows) or CommonCrypto (`host_crypto_commoncrypto.cpp`, macOS); used by the runtime core, `tox2_decrypt`, `tox2_audiotool` and the benchmark and LZMA test programs; test `crypto_core` |
| `externals/spdlog` | spdlog submodule used by the runtime logger |
| `externals/libpng`, `externals/zlib` | libpng (v1.6.59) and zlib (v1.3.2) submodules, the PNG codec behind `cellPngDec` |
| `externals/xxHash` | xxHash submodule (v0.8.4, header-only), the XXH3 hash behind the RSX texture validation |
| `externals/yyjson` | yyjson submodule (0.13.0, built as a static library), used only to parse the VFS configuration |
| `externals/Vulkan-Headers`, `externals/volk`, `externals/VulkanMemoryAllocator` | Vulkan headers, the run-time loader and the memory allocator of the renderer |
| `externals/imgui` | Dear ImGui submodule (v1.91.9b, built as a static library from the core files and the Vulkan backend plus, on Windows, the Win32 backend or, on macOS, the Cocoa backend through `runtime/src/overlay/imgui_osx_bridge.mm`; no demo window), used only by the debug overlay |
| `runtime/src/render/` | The renderer (`tox2_render`): Vulkan context, render targets, textures, pipelines, window and swapchain, the hook that lets the overlay draw into the swapchain image, vertex program and fragment program translators, shader compiler and cache, PNG output; see [Rendering](rendering.md#rendering). The window is `vk_window_win32.cpp` (Win32, on its own thread) or `vk_window_macos.mm` (Cocoa with a `CAMetalLayer`, served by the main thread; see [Vulkan on macOS](rendering.md#vulkan-on-macos)); `vk_window.cpp` holds the swapchain code that both share |
| `runtime/src/overlay/`, `cmake/Overlay.cmake` | The debug overlay and the save data dialog overlay (`tox2_overlay`): the numbers the debug overlay shows (no ImGui), the panels, the connections to the runtime and the ImGui backends that draw them over the presented image (the window-system calls sit behind `overlay_platform.h`, with `overlay_platform_win32.cpp` and `overlay_platform_macos.mm`), the overlay stack, the shared ImGui lock and the dialog's font search, plus the `imgui` and `tox2_overlay_tests` targets; see [Debug overlay](runtime.md#debug-overlay) and [Overlays](rendering.md#overlays) |
| `runtime/src/media/` | ATRAC3plus support and the inherited movie code: the AT3 file parser and the ATRAC frame-decoder interface, the PAMF header parser and MPEG-PS demuxer and the host movie player (all in the runtime core), and the FFmpeg loader with the ATRAC3plus and movie decoders (`tox2_media`). The PAMF and movie code is built but unused by this game; see [Movies](movies.md) and [Audio](audio.md#cellatrac) |
| `tools/fetch-ffmpeg.ps1`, `tools/fetch-ffmpeg.sh`, `cmake/ffmpeg.cmake`, `cmake/Media.cmake` | FFmpeg fetch scripts (PowerShell, and POSIX `sh` for fetching the same pinned Windows build from another host) and pin, and the media targets (on macOS they use Homebrew's FFmpeg instead of the pin; see [Movies](movies.md#ffmpeg-on-macos)) |
| `tools/tox2_rsxreplay/` | `tox2_rsxreplay`, which replays an RSX capture without the game; see [Capture and replay](rendering.md#capture-and-replay) |
| `cmake/Render.cmake`, `cmake/rsx_replay.cmake` | Renderer targets and tests, and the pin file of the `rsx_replay` test |
| `cmake/game_boot.cmake` | Pin file of the `game_boot` test: arguments and milestones |
| `cmake/SpuCodegen.cmake` | The contract-header check, the generated SPU tree with its link test, the SPU semantics harness, the whole-program SPU tests and the recompiled LZMA inflate test |
| `runtime/src/input/` | Pad buttons, the host pad state and provider, the pad script player (no pad scripts are shipped), the macOS key code table (`mac_key_codes.*`), and the gamepad code (backend interface, GameInput backend `tox2_input_gameinput` on Windows, GameController backend `tox2_input_gamecontroller` in `gamecontroller_backend.mm` on macOS, mapping, selection, hub, probe); see [Input](runtime.md#input) and [Gamepads](input.md) |
| `tools/tox2_padtool/` | `tox2_padtool` (Windows only): GameInput devices, live readings and rumble; see [`tox2_padtool`](input.md#tox2_padtool) |
| `tools/fetch-gameinput.ps1`, `cmake/gameinput.cmake`, `cmake/Input.cmake` | GameInput package fetch script and pin (Windows only), and the input targets and tests (`input_core`, and `input_gameinput` on Windows or `input_gamecontroller` on macOS) |
| `runtime/src/audio/` | Audio: the output interface, the null output, the audio engine with its block clock, WAV files (in the runtime core), the device-thread code that the device outputs share (`stream_output.*`, `tox2_audio_stream`), and the device outputs: WASAPI (`tox2_audio_wasapi`, Windows) and CoreAudio (`coreaudio_output.*`, `tox2_audio_coreaudio`, macOS); see [Audio](audio.md) |
| `tools/tox2_audiotool/` | `tox2_audiotool`: WAV statistics, device list, tone and WAV playback, ATRAC3plus archive scan and decode; see [`tox2_audiotool`](audio.md#tox2_audiotool) |
| `cmake/Audio.cmake` | Audio targets and tests (`audio_core`, and `audio_wasapi` on Windows or `audio_coreaudio` on macOS) |
| `tools/build.ps1`, `tools/build.sh` | Build wrappers: PowerShell for Windows, POSIX `sh` for macOS; see [Building](building.md) |
| `tools/tox2_decrypt/` | `tox2_decrypt`: decrypts `EBOOT.BIN`, extracts `libsre.prx` from a firmware `PS3UPDAT.PUP` and relocates it to `libsre.reloc.elf` (`prx_reloc.*`), with its synthetic unit tests; see [Decrypting the inputs](building.md#decrypting-the-inputs) |
| `cmake/Decrypt.cmake`, `cmake/rpcs3_keys.cmake` | The `tox2_decrypt` targets, the `tox2_inputs` target that writes `generated/inputs` and the tests `decrypt_core`, `decrypt_eboot`, `decrypt_libsre`, `decrypt_libsre_reloc`, `decrypt_font`; and the pin of the two RPCS3 key files and their download |
| `tools/ps3tool.py` | Command-line entry point for the analysis tools |
| `tools/ps3recomp/` | ELF/PRX parsing (module info of a relocated PRX), PPU decoder and formatter, probe, Ghidra export, diff and summary, function recovery (seeds, partition, jump tables, coverage, syscall resolution), name table generator |
| `tools/tox2_savetool.py` | Command-line entry point for the save data tool; see [Save data tool](savedata-tool.md) |
| `tools/tox2_save/` | The save data tool: AES-128 (`aes.py`), `PARAM.PFD` parsing and decryption with the key loader (`pfd.py`), the `SAVE` layout (`save.py`), Game Genie and savepatch parsing (`codes.py`), `PARAM.SFO` reading and writing (`sfo.py`) and the commands (`cli.py`) |
| `tools/ghidra/` | Java `GhidraScript`s run by `ghidra-export` |
| `tools/ps3recomp/emit*.py` | The `emit` command: function DB loader and census, per-instruction handlers by group, output writer and report |
| `tools/ps3recomp/spu*.py` | The SPU commands: the image registry loader and extraction (`spu_images.py`), the decoder and formatter (`spu.py`, `spu_format.py`) and `spu-disasm` (`spu_disasm.py`), the objdump cross-check (`spu_objdump.py`, `spu_objdump_diff.py`), flow, jump tables and recovery (`spu_flow.py`, `spu_jumptab.py`, `spu_recover.py`), and the emitter with its lowering and one op-group module per group (`spu_emit*.py`, `spu_lower_stackfree.py`) |
| `tools/build-spu-objdump.sh` | Builds the SPU-capable `objdump` under WSL for `spu-objdump-diff`; see [SPU decoder cross-check with objdump](analysis-tools.md#spu-decoder-cross-check-with-objdump) |
| `tools/tests/` | Unit tests, including those of the POSIX `sh` script `tools/fetch-ffmpeg.sh` (`test_fetch_ffmpeg_sh.py`) |
| `tools/tests/ppu_semantics/` | Semantics harness cases and the C generator; see [Semantics harness](emitter.md#semantics-harness) |
| `tools/tests/spu_semantics/`, `tools/tests/spu_programs/`, `tools/tests/spu_asm.py` | The SPU semantics cases and their C generator, the whole-program SPU tests, and the test assembler for SPU words; see [Semantics harness](emitter.md#semantics-harness) |
| `runtime/include/tox2/` | Contract headers and inline helpers for generated PPU code (`ppu*.h`) and SPU code (`spu_context.h`, `spu_ops.h`, `spu_fp.h`, `spu_lower_stackfree.h`, `spu_stub.h`) |
| `config/target.json` | The supported releases (title ID, and size and hashes of `EBOOT.BIN` and `EBOOT.elf`), and the pinned size and hashes of the firmware `libsre.prx` with its firmware version, and of `libsre.reloc.elf` with its base address |
| `config/vfs.example.json` | Example VFS configuration for `tox2_game --vfs-config`, placeholder paths only; see [VFS configuration file](virtual-file-system.md#vfs-configuration-file) |
| `config/nids.json`, `config/lv2_syscalls.json` | FNID and lv2 syscall name tables generated from RPCS3 sources |
| `config/<title ID>/` | The files that belong to the executable of one release (`BLJS10188`, `BLUS31397`). Every tool finds the directory from the hash of the executable |
| `config/<title ID>/ghidra_summary.json`, `extra_seeds.json`, `functions.json` | Ghidra summary (BLJS10188 only), extra function starts and the recovered function database. See [Function recovery](function-recovery.md#function-recovery) |
| `config/spu_images.json`, `config/spu/`, and the same names in `config/<title ID>/` | The registry of the 16 SPU images and the recovered function databases, one file per image: the eight images of libsre, and the eight of the executable in `config/<title ID>/`; see [SPU images](analysis-tools.md#spu-images) and [Function recovery](function-recovery.md#on-the-spu-images) |
| `config/libsre_functions.json` | The recovered function database of libsre, committed like `config/<title ID>/functions.json`; see [Function recovery](function-recovery.md#on-libsre) |
| `runtime/src/hle/libsre.*` | The libsre layout header (the guest addresses of the relocated image, `kBase` and the others) and the check of a loaded image against it; see [libsre](runtime.md#libsre) |
| `runtime/src/core/elf_loader.*`, `dispatch.*` | The executable and PRX loaders, and the dispatch tables with one span per loaded image |
| `runtime/src/spu/` | The SPU runtime in the runtime core: SPU threads and the dispatcher, the MFC, channels and mailboxes, and the SPU census; see [SPU usage](spu.md) |
| `config/<title ID>/ppu_overrides.json` | The guest functions that hand-written C replaces, each with the SHA-256 of the generated code it was derived from; see [Overrides](emitter.md#overrides) |
| `config/ppu_notify_stores.json` | The guest stores that `emit` routes through the reservation table (`tox2NotifyWriteN`), keyed by image and function, each with a reason; see [Notifying stores](emitter.md#notifying-stores) |
| `runtime/src/ppu_overrides/` | The C sources of those replacements (`tox2_ppu_overrides_<title ID>`, one object library per release; the one of the generated code is linked into `tox2_game` and the `ppu_link` test), tested by `ppu_overrides_<title ID>`. `guest_symbols.h` maps the guest addresses of one release to another; see [Overrides in use](emitter.md#overrides-in-use) |
| `docs/` | Development documentation |
| `LICENSE`, `THIRD_PARTY_NOTICES.md` | Licence of this project (0BSD) and notices of third-party components (FFmpeg, GameInput, the RPCS3 key files, Dear ImGui) |
| `generated/` | Tool output, including `generated/ppu` from `emit` (git-ignored) |
| `generated/ppu/libsre/` | The C code of libsre from `emit --symbol-prefix libsre`, with every file and symbol prefixed `libsre` (git-ignored); see [A PRX module](emitter.md#a-prx-module-libsre) |
| `generated/ppu/spu/` | The C code of the SPU images from `spu-emit`, with the dispatch tables (git-ignored); see [SPU images](emitter.md#spu-images) |
| `generated/spu/images/` | The SPU images as standalone files with a manifest, from `spu-extract` (git-ignored) |
| `generated/analysis/spu_objdump/` | The `objdump` listings that `spu-objdump-diff` reads again with `--listing-dir` (git-ignored) |
| `generated/inputs/` | The decrypted `EBOOT.elf`, `libsre.prx` and `libsre.reloc.elf` (`libsre.prx` relocated to `0x011f0000`) written by the build with `-EbootBin` and `-Pup` (git-ignored) |
| `generated/deps/rpcs3/` | The downloaded RPCS3 key files `key_vault.h` and `key_vault.cpp`, one directory per commit (git-ignored) |
| `build/` | Build output (git-ignored) |
| `game/` | Suggested place for your own `EBOOT.elf` (git-ignored) |

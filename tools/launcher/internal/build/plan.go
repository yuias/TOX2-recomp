package build

import (
	"path/filepath"
	"runtime"
	"strconv"

	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// Config holds what the build commands are made of.
type Config struct {
	Work      workdir.Dir
	Src       string // the checkout, <work>/src; every command runs there
	Tools     toolchain.Tools
	MSVC      *toolchain.MSVC // nil when the toolchain needs no extra settings
	VulkanSDK string          // VULKAN_SDK of the child processes
	Jobs      int             // parallel build jobs; below 1 counts as 1
	// Env is the environment Run is given. Environment builds it from the other fields.
	Env []string
}

// Command is one step of the build. Args[0] is the absolute path of the tool.
type Command struct {
	ID   string
	Dir  string
	Args []string
}

// Step IDs. They name the steps in state.json, so they must stay stable.
const (
	stepConfigure          = "configure"
	stepDecrypt            = "inputs"
	stepEmitEboot          = "emit-eboot"
	stepEmitLibsre         = "emit-libsre"
	stepEmitSPU            = "emit-spu"
	stepPvp                = "pvp-instrument"
	stepConfigureGenerated = "configure-generated"
	stepGame               = "game"
)

// stepInfo is what Run shows for a step and checks before it skips a step that
// state.json lists as done: the heading, and files (relative to the command's
// directory) that must still exist.
type stepInfo struct {
	title   string
	outputs []string
}

var steps = map[string]stepInfo{
	stepConfigure:  {"Configuring the build", []string{"build/release/build.ninja"}},
	stepDecrypt:    {"Decrypting EBOOT.BIN and the firmware", []string{"generated/inputs/EBOOT.elf", "generated/inputs/libsre.reloc.elf"}},
	stepEmitEboot:  {"Translating the game's PPU code", []string{"generated/ppu/ppu_chunk_000.c"}},
	stepEmitLibsre: {"Translating the PPU code of libsre", []string{"generated/ppu/libsre/libsre_ppu_funcs.h"}},
	stepEmitSPU:    {"Translating the SPU code", []string{"generated/ppu/spu/spu_sources.cmake"}},
	stepPvp:        {"Preparing the translated code for PvP", []string{"pvp-sites.tsv"}},
	// The first configure step already created build.ninja; the marker alone
	// says whether this one ran.
	stepConfigureGenerated: {"Configuring the build with the translated code", nil},
	stepGame:               {"Building tox2_game", []string{"build/release/bin/tox2_game" + exeSuffix()}},
}

func exeSuffix() string {
	if runtime.GOOS == "windows" {
		return ".exe"
	}
	return ""
}

// Plan returns the commands that turn the checkout into tox2_game, in the order
// they must run. TOX2_GAME_DIR is never passed: without it the configure step
// writes no config.json that points into the work directory.
func Plan(c Config) []Command {
	// CMake and Python accept forward slashes on Windows, and a path in a -D value
	// then needs no quoting.
	slash := filepath.ToSlash
	jobs := max(c.Jobs, 1)

	// --fresh: this step runs only when it is not recorded as done, for example
	// after the toolchain changed, and CMake keeps the old compiler and
	// toolchain file in an existing cache.
	configure := []string{
		c.Tools.CMake, "--preset", "release", "--fresh",
		"-DTOX2_EBOOT_BIN=" + slash(filepath.Join(c.Work.Inputs(), "EBOOT.BIN")),
		"-DTOX2_PUP=" + slash(filepath.Join(c.Work.Inputs(), "PS3UPDAT.PUP")),
		"-DTOX2_ENABLE_DLSS=OFF",
		"-DPython3_EXECUTABLE=" + slash(c.Tools.Python),
	}
	if c.MSVC != nil {
		configure = append(configure, c.MSVC.CMakeArgs...)
	}
	configure = append(configure, "-DCMAKE_MAKE_PROGRAM="+slash(c.Tools.Ninja))

	py := func(args ...string) []string {
		return append([]string{c.Tools.Python, "-B", "tools/ps3tool.py"}, args...)
	}
	cmds := []struct {
		id   string
		args []string
	}{
		{stepConfigure, configure},
		{stepDecrypt, []string{c.Tools.CMake, "--build", "--preset", "release", "--target", "tox2_inputs"}},
		{stepEmitEboot, py("emit", "generated/inputs/EBOOT.elf", "--chunks", "256", "--out", "generated/ppu")},
		{stepEmitLibsre, py("emit", "generated/inputs/libsre.reloc.elf", "--db", "config/libsre_functions.json",
			"--symbol-prefix", "libsre", "--chunks", "4", "--out", "generated/ppu/libsre", "--max-unhandled", "0")},
		{stepEmitSPU, py("spu-emit", "--eboot", "generated/inputs/EBOOT.elf", "--libsre", "generated/inputs/libsre.reloc.elf",
			"--out", "generated/ppu/spu", "--max-unhandled", "0")},
		// PvP: routes the game's reads of an actor's side through the runtime (tools/pvp/pvp_instrument.py).
		{stepPvp, []string{c.Tools.Python, "-B", "tools/pvp/pvp_instrument.py", "--if-needed"}},
		{stepConfigureGenerated, []string{c.Tools.CMake, "--preset", "release",
			"-DTOX2_PPU_GENERATED_DIR=" + slash(filepath.Join(c.Src, "generated", "ppu"))}},
		{stepGame, []string{c.Tools.CMake, "--build", "--preset", "release", "--target", "tox2_game", "--", "-j", strconv.Itoa(jobs)}},
	}
	plan := make([]Command, len(cmds))
	for i, cmd := range cmds {
		plan[i] = Command{ID: cmd.id, Dir: c.Src, Args: cmd.args}
	}
	return plan
}

// Environment returns the child environment of the build: the common one of
// toolchain.ChildEnv plus VULKAN_SDK and the settings of the Visual Studio path.
// Run adds NINJA_STATUS itself, because it parses what that prints.
func Environment(c Config) []string {
	extra := map[string]string{}
	if c.VulkanSDK != "" {
		extra["VULKAN_SDK"] = c.VulkanSDK
	}
	if c.MSVC != nil {
		for k, v := range c.MSVC.Env {
			extra[k] = v
		}
	}
	return toolchain.ChildEnv(c.Work, c.Tools, extra)
}

// reservedMemory is left to the system and the other programs of the player when
// the number of parallel jobs is chosen.
const reservedMemory = 2 << 30

// DefaultJobs returns the number of parallel build jobs: one per logical CPU,
// as far as the memory allows, because the largest compile job needs
// workdir.PerJobPeak. The result is at least 1.
func DefaultJobs(cpus int, ramBytes uint64) int {
	if ramBytes <= reservedMemory {
		return 1
	}
	jobs := cpus
	if byMemory := (ramBytes - reservedMemory) / workdir.PerJobPeak; byMemory < uint64(max(jobs, 0)) {
		jobs = int(byMemory)
	}
	return max(jobs, 1)
}

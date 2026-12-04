package workdir

// Constants measured on a clean run, in bytes unless stated otherwise. Sizes
// are allocated sizes (cluster-rounded), because that is what a disk-space
// check has to compare against.
const (
	// WorkPeak is the largest size of the work directory over a run. It occurs
	// at the end of the xwin splat, while the xwin cache (unpacked packages) and
	// the splat both exist: a walk of the whole tree at that point.
	WorkPeak int64 = 8354471936

	// OutputSize is the size of the finished <game-dir>/tox2 folder: a walk of
	// the assembled folder, re-measured after FFmpeg moved to the gyan.dev
	// build. It excludes shader_cache and the save data, which the game
	// creates later.
	OutputSize int64 = 193847296

	// PerJobPeak is the memory one parallel build job needs: the largest peak
	// working set of any process in the build, clang++ compiling
	// runtime/src/game_main.cpp. Sampled every 100 ms from a handle to each
	// process, so it is the process's own final peak. Generated chunks peak at
	// about 220 MB.
	PerJobPeak uint64 = 443215872

	// LongestRelPath is the length in characters, without a leading separator,
	// of the longest path below the work directory. It is the transient xwin
	// cache file xwin-cache\unpack\Win11SDK_10.0.28000_store_headers.msi\include\cppwinrt\
	// winrt\impl\windows.applicationmodel.appointments.appointmentsprovider.2.h.
	// The longest path that persists is 126 characters.
	LongestRelPath = 146
)

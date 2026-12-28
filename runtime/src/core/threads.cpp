// Guest threads (one host thread each), the guest lock, PPU slots, blocking waits and the supervisor.

#include "core/versus_title.h"
#include "core/threads.h"

#include "core/game_mode.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/boot.h"
#include "core/census.h"
#include "core/combo_scaling.h"
#include "core/fatal.h"
#include "core/guest_dump.h"
#include "core/guest_memory.h"
#include "core/log.h"
#include "core/reservation.h"
#include "core/sleeper.h"
#include "core/thread_cpu.h"
#include "input/pad_buttons.h"
#include "tox2/ppu_context.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
// After windows.h, which it needs.
#include <tlhelp32.h>

#include <process.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#endif

namespace tox2 {
namespace {

// Guest call depth maps to host frames, so guest threads need far more than the default stack.
// Only reserved: pages are committed as they are touched.
constexpr unsigned kHostStackBytes = 16u << 20;

#if !defined(_WIN32)
// Unlike Windows, POSIX has no reserve flag and the default guard is one page, so overflowing the
// stack of a deep guest call chain would have little to stop it before it hit a neighbour.
constexpr std::size_t kHostGuardBytes = 64u << 10;

// Starts a detached pthread with the given stack size; false when the system refuses.
bool startPthread(void* (*entry)(void*), void* arg, std::size_t stack_bytes) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, stack_bytes);
    pthread_attr_setguardsize(&attr, kHostGuardBytes);
    pthread_t thread;
    const bool started = pthread_create(&thread, &attr, entry, arg) == 0;
    pthread_attr_destroy(&attr);
    return started;
}
#endif

// Initial r1 offset below the stack top (RPCS3 `ppu_stack_start_offset`).
constexpr std::uint32_t kStackStartOffset = 0x70;

constexpr std::int64_t kStallMs = 2000;
constexpr std::chrono::milliseconds kSupervisorPeriod{100};

thread_local GuestThread* t_current = nullptr;
constexpr std::uint8_t kNoExplicitClass = 0xFF;
thread_local std::uint8_t t_lock_class = kNoExplicitClass;
thread_local std::optional<std::int32_t> t_test_ppu_priority;
// Numbers the host threads that queue for the guest lock or a PPU slot; 0 means "none yet".
thread_local std::uint64_t t_identity = 0;
std::atomic<std::uint64_t> g_next_identity{1};
// Set by GuestWaitLock::unlock() when it gave up the caller's slot, so the matching lock() takes one back.
thread_local bool t_wait_released_slot = false;

// Priority of a PPU-class waiter whose thread has none (an explicit Ppu class without a guest thread): the lowest.
constexpr std::int32_t kLowestPpuPriority = 3071;
// Yield priority of a caller without one (a host thread in tests): below every lv2 priority, so every PPU waiter is
// eligible. Not INT32_MAX, which is GuestLock's "no PPU waiter".
constexpr std::int32_t kHostYieldPriority = 3072;

// Nanoseconds from `from` to `to`; 0 if the clock reads went backwards.
std::uint64_t elapsedNs(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
    return ns > 0 ? static_cast<std::uint64_t>(ns) : 0;
}

bool isPpuClass(GuestLockClass cls) { return cls == GuestLockClass::Ppu || cls == GuestLockClass::PpuHigh; }

KernelWaitBucket kernelWaitBucket(const char* label) {
    if (label == nullptr) return KernelWaitBucket::None;
    const std::string_view name(label);
    if (name.starts_with("sys_lwmutex_")) return KernelWaitBucket::Lwmutex;
    if (name == "sys_timer_usleep" || name == "sys_timer_sleep") return KernelWaitBucket::TimerSleep;
    if (name.starts_with("cellGcm") || name.starts_with("_cellGcm")) return KernelWaitBucket::Gcm;
    return KernelWaitBucket::Other;
}

std::atomic<SpuHealthFn> g_spu_health{nullptr};

// CPU cycles the calling thread has run. About 250 ns per call, which is a noticeable share of the many short holds of
// the RSX thread (40k+ acquisitions/s, rsx lock ms/flip +0.3), so only PPU-class holders read it, once per hold plus
// once more when the hold turns out to be long.
std::uint64_t threadCycles() { return currentThreadCycles(); }

// Calibrated during static initialisation (the calibration itself is shared, see hostCyclesPerMs) because a lazy
// calibration would run inside a hold.
const double g_cycles_per_ms = hostCyclesPerMs();

std::atomic<GuestLockLongHoldObserver> g_long_hold_observer{nullptr};

// Long-hold log lines are limited per wall-clock second, over all locks; holds beyond the limit are still counted.
constexpr int kMaxLongHoldLogsPerSecond = 20;
std::atomic<std::int64_t> g_long_hold_window{-1};
std::atomic<int> g_long_hold_logged{0};

bool allowLongHoldLog(std::chrono::steady_clock::time_point now) {
    const std::int64_t second = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    std::int64_t window = g_long_hold_window.load(std::memory_order_relaxed);
    if (window != second && g_long_hold_window.compare_exchange_strong(window, second, std::memory_order_relaxed)) {
        g_long_hold_logged.store(0, std::memory_order_relaxed);
    }
    return g_long_hold_logged.fetch_add(1, std::memory_order_relaxed) < kMaxLongHoldLogsPerSecond;
}

// State of the yield backoff: `run` counts consecutive yields that arrived within kYieldSpinGap of the previous one's
// return.
struct YieldSpin {
    unsigned run = 0;
    std::chrono::steady_clock::time_point last_return{};
};
thread_local YieldSpin t_yield_spin;
std::atomic<bool> g_yield_backoff{true};
std::atomic<std::uint64_t> g_yield_calls{0};
std::atomic<std::uint64_t> g_yield_switched{0};
std::atomic<std::uint64_t> g_yield_to_host{0};
std::atomic<std::uint64_t> g_yield_kept{0};
std::atomic<std::uint64_t> g_yield_backoffs{0};

// Counts one yield in the spin run and tells whether it is the one that sleeps (the count restarts after it, so a sleep
// happens once per kYieldSpinThreshold yields and the yields between them still hand over at full speed).
bool yieldSpinSleepDue() {
    YieldSpin& spin = t_yield_spin;
    const auto arrival = std::chrono::steady_clock::now();
    spin.run = arrival - spin.last_return <= kYieldSpinGap ? spin.run + 1 : 1;
    if (spin.run < kYieldSpinThreshold) return false;
    spin.run = 0;
    return true;
}

void sleepYieldBackoff() {
    g_yield_backoffs.fetch_add(1, std::memory_order_relaxed);
    thread_local Sleeper sleeper;
    sleeper.sleep(kYieldBackoffSleep);
}

// Lock order: guest lock, then registry mutex. The census printer runs inside fatal(), possibly
// with the guest lock held, so everything it reads here is behind this mutex or atomic.
std::mutex g_registry_mutex;
std::vector<std::unique_ptr<GuestThread>> g_threads;  // creation order, never freed
constexpr std::uint32_t kFirstThreadId = 0x01000000;

std::int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

std::vector<GuestThread*> snapshotThreads() {
    std::lock_guard lock(g_registry_mutex);
    std::vector<GuestThread*> out;
    out.reserve(g_threads.size());
    for (const auto& t : g_threads) out.push_back(t.get());
    return out;
}

std::optional<std::uint32_t> currentThreadId() {
    if (t_current == nullptr) return std::nullopt;
    return t_current->id();
}

std::vector<ThreadCensusEntry> threadCensus() {
    std::vector<ThreadCensusEntry> out;
    for (GuestThread* t : snapshotThreads()) {
        ThreadCensusEntry entry;
        entry.id = t->id();
        entry.name = t->name();
        switch (t->state()) {
            case ThreadState::Created:
            case ThreadState::Running: entry.state = ThreadCensusEntry::State::Running; break;
            case ThreadState::Blocked: {
                entry.state = ThreadCensusEntry::State::Blocked;
                const char* what = t->blockedIn();
                entry.blocked_in = what != nullptr ? what : "?";
                if (t->service()) entry.blocked_in += " [service]";
                break;
            }
            case ThreadState::Exited: entry.state = ThreadCensusEntry::State::Exited; break;
        }
        out.push_back(std::move(entry));
    }
    return out;
}

// One header line and one line per class that took the lock; empty until the lock was used.
std::vector<std::string> guestLockCensus() {
    const GuestLockStats s = guestLock().stats();
    std::uint64_t total = 0;
    for (const GuestLockClassStats& c : s.classes) total += c.wait.count;
    if (total == 0) return {};

    const double seconds = std::max(static_cast<double>(systemTimeUs()) / 1e6, 1e-3);
    const PpuYieldStats yields = ppuYieldStats();
    std::vector<std::string> lines;
    std::string header = std::format(
            "census: guest lock {} acquisitions in {:.1f} s, hand-off {}, wakeups {} ({} spurious), "
            "yield calls {} ok {} host {} kept {} backoff {}",
            total, seconds, formatLatency(s.handoff, kGuestLockHandoffOverUs), s.wakeups, s.spurious_wakeups,
            yields.calls, yields.switched, yields.to_host, yields.kept, yields.backoffs);
    // In the split modes the hold time is kernel sections, not the right to run, so the overlap would be misleading.
    if (!splitPpuMode()) {
        header += std::format(", ppu overlap {:.1f} of {:.1f} s", static_cast<double>(s.ppu_hold_overlap_us) / 1e6,
                              static_cast<double>(s.ppu_hold_us) / 1e6);
    }
    lines.push_back(std::move(header));
    for (std::size_t i = 0; i < kGuestLockClassCount; i++) {
        const GuestLockClassStats& c = s.classes[i];
        if (c.wait.count == 0) continue;
        const double ahead_avg =
                c.contended != 0 ? static_cast<double>(c.ahead_sum) / static_cast<double>(c.contended) : 0.0;
        std::string line =
                std::format("  {}: {:.1f}/s, wait {}, ahead avg {:.1f} max {}, hold {}",
                            guestLockClassName(static_cast<GuestLockClass>(i)),
                            static_cast<double>(c.wait.count) / seconds, formatLatency(c.wait, kGuestLockWaitOverUs),
                            ahead_avg, c.ahead_max, formatLatency(c.hold, kGuestLockHoldOverUs));
        bool first = true;
        for (std::size_t holder = 0; holder < kGuestLockClassCount; holder++) {
            if (c.waited_behind_us[holder] == 0) continue;
            line += std::format("{} {} {:.1f} ms", first ? ", waited behind" : "",
                                guestLockClassName(static_cast<GuestLockClass>(holder)),
                                static_cast<double>(c.waited_behind_us[holder]) / 1000.0);
            first = false;
        }
        lines.push_back(std::move(line));
    }
    if (splitPpuMode()) {
        const PpuSlotStats slots = ppuSlots().stats();
        lines.push_back(std::format(
                "census: ppu slots {}: held {:.1f} s, parallel {:.1f} s, full with waiters {:.1f} s, "
                "wait {} high {}",
                ppuSlots().capacity(), static_cast<double>(slots.held_us) / 1e6,
                static_cast<double>(slots.parallel_us) / 1e6, static_cast<double>(slots.full_waiting_us) / 1e6,
                formatLatency(slots.wait[0], kGuestLockWaitOverUs),
                formatLatency(slots.wait[1], kGuestLockWaitOverUs)));
        const auto bucket_text = [&](KernelWaitBucket bucket) {
            const auto i = static_cast<std::size_t>(bucket);
            return std::format("{:.1f} ms {}", static_cast<double>(s.ppu_wait_by_call.wait_us[i]) / 1000.0,
                               s.ppu_wait_by_call.count[i]);
        };
        lines.push_back(std::format("census: ppu kernel wait by call: lwmutex {}, timer {}, gcm {}, other {}, none {}",
                                    bucket_text(KernelWaitBucket::Lwmutex), bucket_text(KernelWaitBucket::TimerSleep),
                                    bucket_text(KernelWaitBucket::Gcm), bucket_text(KernelWaitBucket::Other),
                                    bucket_text(KernelWaitBucket::None)));
    }
    const PpuReservationStats reservation = ppuReservationStats();
    lines.push_back(std::format("census: ppu reservations lwarx {} stwcx {} failed {}", reservation.lwarx,
                                reservation.stwcx, reservation.stwcx_failed));
    if (lwmutexWatchEnabled()) {
        const LwmutexWatchStats watch = lwmutexWatchStats();
        const auto hit = [&](LwmutexWatchKind kind) { return watch.hits[static_cast<std::size_t>(kind)]; };
        lines.push_back(std::format(
                "census: lwmutex watch live {} max {}, hits lwarx {} stwcx {} dcbz {} getllar {} putllc {} putlluc {} "
                "put {} hle-copy {} owner {} waiter {}",
                watch.live, watch.max_live, hit(LwmutexWatchKind::Lwarx), hit(LwmutexWatchKind::Stwcx),
                hit(LwmutexWatchKind::Dcbz), hit(LwmutexWatchKind::SpuGetllar), hit(LwmutexWatchKind::SpuPutllc),
                hit(LwmutexWatchKind::SpuPutlluc), hit(LwmutexWatchKind::SpuPut), hit(LwmutexWatchKind::HleCopy),
                hit(LwmutexWatchKind::OwnerValue), hit(LwmutexWatchKind::WaiterValue)));
    }
#if defined(_WIN32)
    FILETIME created, exited, kernel, user;
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        // FILETIME counts 100 ns units.
        const auto seconds_of = [](const FILETIME& t) {
            return static_cast<double>((static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 1e7;
        };
        lines.push_back(
                std::format("census: process cpu user {:.1f} s kernel {:.1f} s", seconds_of(user), seconds_of(kernel)));
    }
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        const auto seconds_of = [](const timeval& t) {
            return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6;
        };
        lines.push_back(std::format("census: process cpu user {:.1f} s kernel {:.1f} s", seconds_of(usage.ru_utime),
                                    seconds_of(usage.ru_stime)));
    }
#endif
    return lines;
}

// Cheap and idempotent: repeating it re-registers the census provider after a resetCensus.
void installThreadHooks() {
    setGuestThreadIdProvider(&currentThreadId);
    setThreadCensusProvider(&threadCensus);
    setGuestLockCensusProvider(&guestLockCensus);
}

#if defined(_WIN32)
unsigned __stdcall guestThreadMain(void* arg) {
#else
void* guestThreadMain(void* arg) {
#endif
    auto* thread = static_cast<GuestThread*>(arg);
    registerHostThreadCpu(std::format("ppu.{:08x}", thread->id()));
    reserveFaultStack();
    Tox2PpuContext& ctx = thread->context();
    setFatalContext(&ctx);
    t_current = thread;

    // Split modes: the right to run is a slot; the kernel lock is taken only where a handler needs it.
    if (splitPpuMode()) {
        ppuSlots().acquire();
    } else {
        guestLock().lock();
    }
    thread->setState(ThreadState::Running);

    std::uint8_t* base = process().memory.base();
    const std::uint32_t entry = tox2Read32(base, thread->entryOpd());
    Tox2PpuFunc* function = tox2Lookup(entry);
    if (function == nullptr) {
        fatal(FatalKind::UnknownTarget,
              std::format("thread {:#010x} entry {:#010x} (opd {:#010x}) has no generated function", thread->id(),
                          entry, thread->entryOpd()));
    }
    function(&ctx, base);

    // lr is 0 at entry, so a C return from the entry function ends the thread, like a call to
    // sys_ppu_thread_exit (which also gives the TLS block back).
    logInfo("tox2: thread {:#010x} {} returned from its entry function with {:#x}", thread->id(), thread->name(),
            ctx.gpr[3]);
    // The TLS block allocator is lv2 state: open the kernel section before the free. exitCurrentThread releases it.
    if (splitPpuMode() && !guestLock().heldByCurrentThread()) guestLock().lock();
    freeTls(static_cast<std::uint32_t>(ctx.gpr[13]));
    exitCurrentThread(ctx.gpr[3]);
}

// Byte of a pad stick axis for a component in [-1, 1]: 0x00 is left/up, 0x80 centre, 0xff right/down.
std::uint8_t stickByte(float v) {
    return static_cast<std::uint8_t>(std::clamp(std::lround(127.5f + 127.5f * v), 0l, 255l));
}

float wrapAngle(float a) {
    constexpr float kPi = 3.14159265f;
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

// Steers the PvP back-off: the round's winner free-runs away from the loser. The stick is read relative to the
// camera, whose angle the mod does not know, so the steering learns it from the winner's own movement: the battle
// actor keeps its floor position at +0xe8 (x) and +0xf0 (z). The world direction of a run is the stick angle times
// a handedness sign plus the camera angle. The sign is the same for every camera; it is measured once, by running
// with the stick down and then right and comparing the two directions. The camera angle is re-estimated from every
// sample, so the run turns until it points away from the loser.
class BackOffSteer {
public:
    void begin(const std::uint8_t* base, std::uint32_t runner) {
        stick_ = kDown;
        phase_ = sign_ == 0 ? Phase::ProbeDown : Phase::Steer;
        mark(base, runner, 0);
        down_dir_.reset();
        camera_.reset();
    }

    // The stick angle to hold now (radians; 0 is right, pi/2 down), or nothing when the run is over.
    std::optional<float> update(const std::uint8_t* base, std::uint32_t runner, std::uint32_t from, long long ms) {
        const auto [x, z] = position(base, runner);
        const auto [fx, fz] = position(base, from);
        const float away = std::atan2(z - fz, x - fx);
        const float distance = std::hypot(x - fx, z - fz);
        if (ms >= kRunMs || (phase_ == Phase::Steer && distance >= kFarEnough)) {
            logInfo("PVP: back-off done after {} ms, distance {:.0f}, sign {}", ms, distance, sign_);
            return std::nullopt;
        }
        if (ms - mark_ms_ < kSampleMs) return stick_;
        const float dx = x - mark_x_;
        const float dz = z - mark_z_;
        const bool moved = std::hypot(dx, dz) >= kMinMove;
        const float went = std::atan2(dz, dx);
        switch (phase_) {
            case Phase::ProbeDown:
                if (moved) {
                    down_dir_ = went;
                    phase_ = Phase::ProbeRight;
                    stick_ = kRight;
                }
                break;
            case Phase::ProbeRight:
                if (moved && down_dir_) {
                    // Stick right is a quarter turn before stick down: the world direction turned the same way
                    // (sign 1) or the other way (sign -1).
                    sign_ = wrapAngle(went - *down_dir_) < 0.0f ? 1 : -1;
                    camera_ = wrapAngle(went - static_cast<float>(sign_) * kRight);
                    phase_ = Phase::Steer;
                    logInfo("PVP: back-off stick sign {}", sign_);
                }
                break;
            case Phase::Steer:
                if (moved) camera_ = wrapAngle(went - static_cast<float>(sign_) * stick_);
                break;
        }
        if (phase_ == Phase::Steer && camera_) {
            stick_ = wrapAngle(static_cast<float>(sign_) * (away - *camera_));
        }
        logInfo("PVP: back-off {} ms distance {:.0f} moved {:.1f} stick {:.0f} deg", ms, distance, std::hypot(dx, dz),
                stick_ * 57.2958f);
        mark(base, runner, ms);
        return stick_;
    }

private:
    enum class Phase : std::uint8_t { ProbeDown, ProbeRight, Steer };
    static constexpr float kDown = 1.5707963f;
    static constexpr float kRight = 0.0f;
    static constexpr long long kRunMs = 1500;    // the Life Bottle follows 3 s after the KO
    static constexpr long long kSampleMs = 150;  // movement measured over this long
    static constexpr float kMinMove = 3.0f;      // less than this is standing, not running
    static constexpr float kFarEnough = 450.0f;  // about four times the usual fighting distance

    static float readFloat(const std::uint8_t* base, std::uint32_t addr) {
        return std::bit_cast<float>(tox2Read32(base, addr));
    }
    static std::pair<float, float> position(const std::uint8_t* base, std::uint32_t actor) {
        return {readFloat(base, actor + 0xe8u), readFloat(base, actor + 0xf0u)};
    }
    void mark(const std::uint8_t* base, std::uint32_t runner, long long ms) {
        std::tie(mark_x_, mark_z_) = position(base, runner);
        mark_ms_ = ms;
    }

    int sign_ = 0;  // kept across rounds and battles: it does not depend on the camera
    Phase phase_ = Phase::Steer;
    float stick_ = kDown;
    std::optional<float> down_dir_;
    std::optional<float> camera_;
    float mark_x_ = 0.0f;
    float mark_z_ = 0.0f;
    long long mark_ms_ = 0;
};

}  // namespace

void setGuestLockClass(GuestLockClass cls) { t_lock_class = static_cast<std::uint8_t>(cls); }

std::uint64_t currentThreadIdentity() {
    if (t_identity == 0) t_identity = g_next_identity.fetch_add(1, std::memory_order_relaxed);
    return t_identity;
}

void setPpuThreadsMode(PpuThreadsMode mode) {
    ppuSlots().setCapacity(mode == PpuThreadsMode::Split2 ? 2 : 1);
    // Alternation emulated the second hardware thread on one lock; with real slots it would only reorder the kernel
    // lock.
    guestLock().setAlternation(mode == PpuThreadsMode::Legacy);
    detail::g_ppu_threads_mode.store(mode, std::memory_order_relaxed);
}

void setGuestLockPpuPriorityForTesting(std::optional<std::int32_t> priority) { t_test_ppu_priority = priority; }

void setGuestLockLongHoldObserverForTesting(GuestLockLongHoldObserver observer) {
    g_long_hold_observer.store(observer, std::memory_order_relaxed);
}

std::optional<std::int32_t> currentPpuPriority() {
    if (t_test_ppu_priority.has_value()) return t_test_ppu_priority;
    if (t_lock_class != kNoExplicitClass || t_current == nullptr) return std::nullopt;
    return t_current->priority();
}

GuestLockClass currentGuestLockClass() {
    if (t_test_ppu_priority.has_value()) {
        return *t_test_ppu_priority < kPpuHighPriorityBelow ? GuestLockClass::PpuHigh : GuestLockClass::Ppu;
    }
    if (t_lock_class != kNoExplicitClass) return static_cast<GuestLockClass>(t_lock_class);
    if (t_current == nullptr) return GuestLockClass::Other;
    return t_current->priority() < kPpuHighPriorityBelow ? GuestLockClass::PpuHigh : GuestLockClass::Ppu;
}

std::string_view guestLockClassName(GuestLockClass cls) {
    switch (cls) {
        case GuestLockClass::Ppu: return "ppu";
        case GuestLockClass::PpuHigh: return "ppu-high";
        case GuestLockClass::Spu: return "spu";
        case GuestLockClass::Audio: return "audio";
        case GuestLockClass::Rsx: return "rsx";
        case GuestLockClass::Other: break;
    }
    return "other";
}

struct GuestLock::Waiter {
    Waiter* next = nullptr;      // list in arrival order
    std::uint64_t seq = 0;       // arrival order across all classes; for PPU waiters a "slot"
    std::uint64_t ppu_tag = 0;   // PPU: lv2 order tag, the tie-break within a priority
    std::uint64_t identity = 0;  // host thread identity
    std::chrono::steady_clock::time_point arrival;
    std::int32_t priority = 0;  // PPU: lv2 priority captured at queue time
    GuestLockClass cls = GuestLockClass::Other;
    bool ppu = false;
    bool resume = false;   // queued by yieldToHostWaiters: its thread held the lock a moment ago and gets it back
    bool granted = false;  // guarded by mutex_
    // Only this waiter waits on it. unlock() notifies it under mutex_: the node is on the waiter's stack, so a waiter
    // that wakes spuriously and sees `granted` must not return, and destroy the node, before the notify.
    std::condition_variable cv;
};

void GuestLock::lock() {
    const GuestLockClass cls = currentGuestLockClass();
    ClassCounters& counters = classes_[static_cast<std::size_t>(cls)];
    // The one clock read of an uncontended acquisition: it is both the entry time and the start of the hold.
    const auto arrival = std::chrono::steady_clock::now();
    const bool ppu = isPpuClass(cls);
    std::unique_lock lock(mutex_);
    if (!held_) {
        held_ = true;
        // Written only under mutex_, so a plain load + store replaces the locked read-modify-write.
        outstanding_.store(outstanding_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        hold_start_ = arrival;
        holder_class_ = cls;
        t_activity.hold_last = nullptr;
        t_activity.hold_prev = nullptr;
        holder_identity_.store(currentThreadIdentity(), std::memory_order_relaxed);
        if (ppu) {
            holder_ppu_tag_ = next_ppu_tag_++;
            last_ppu_identity_ = currentThreadIdentity();
        }
        lock.unlock();
        // After mutex_ is released to keep its critical section short; only the holder reads it.
        if (ppu) hold_start_cycles_ = threadCycles();
        counters.wait.record(0);
        return;
    }

    Waiter node;
    node.identity = currentThreadIdentity();
    node.arrival = arrival;
    node.cls = cls;
    node.ppu = ppu;
    if (ppu) {
        node.priority = currentPpuPriority().value_or(kLowestPpuPriority);
        node.ppu_tag = next_ppu_tag_++;
    }
    enqueueAndWait(lock, node);
}

void GuestLock::enqueueAndWait(std::unique_lock<std::mutex>& lock, Waiter& node) {
    ClassCounters& counters = classes_[static_cast<std::size_t>(node.cls)];
    const std::uint64_t outstanding = outstanding_.load(std::memory_order_relaxed);
    node.seq = next_seq_++;
    if (tail_ != nullptr) {
        tail_->next = &node;
    } else {
        head_ = &node;
    }
    tail_ = &node;
    if (node.ppu) {
        if (node.priority < best_ppu_priority_.load(std::memory_order_relaxed)) {
            best_ppu_priority_.store(node.priority, std::memory_order_relaxed);
        }
    } else {
        host_waiters_.store(host_waiters_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    // Counted only once the node is linked, so hasWaiters() implies a place in the queue.
    outstanding_.store(outstanding + 1, std::memory_order_relaxed);

    const std::uint64_t ahead = outstanding;
    const std::array<std::uint64_t, kGuestLockClassCount> hold_sum_at_queue = hold_sum_us_;
    // Only the chosen waiter is woken, so a wake-up that finds the grant missing is a wasted one.
    std::uint64_t wakeups = 0;
    do {
        node.cv.wait(lock);
        wakeups++;
    } while (!node.granted);
    const auto released_at = released_at_;
    const std::array<std::uint64_t, kGuestLockClassCount> hold_sum_at_turn = hold_sum_us_;
    // The clock is read after the mutex is released. The holder fields need no mutex, since only this thread reads
    // them until its unlock() passes the lock on.
    lock.unlock();
    const auto turn = std::chrono::steady_clock::now();
    hold_start_ = turn;
    holder_identity_.store(node.identity, std::memory_order_relaxed);
    holder_class_ = node.cls;
    holder_ppu_tag_ = node.ppu_tag;
    if (node.ppu) hold_start_cycles_ = threadCycles();
    t_activity.hold_last = nullptr;
    t_activity.hold_prev = nullptr;
    const std::uint64_t handoff_us = elapsedUs(released_at, turn);

    const std::uint64_t wait_us = elapsedUs(node.arrival, turn);
    counters.wait.record(wait_us);
    // The waiter's thread-local label still names the call that queued it, also after a blockingWait re-acquisition.
    if (node.ppu && splitPpuMode()) {
        const auto bucket = static_cast<std::size_t>(kernelWaitBucket(t_activity.current));
        ppu_wait_by_call_us_[bucket].fetch_add(wait_us, std::memory_order_relaxed);
        ppu_wait_by_call_count_[bucket].fetch_add(1, std::memory_order_relaxed);
    }
    counters.contended.fetch_add(1, std::memory_order_relaxed);
    counters.ahead_sum.fetch_add(ahead, std::memory_order_relaxed);
    std::uint64_t seen = counters.ahead_max.load(std::memory_order_relaxed);
    while (ahead > seen && !counters.ahead_max.compare_exchange_weak(seen, ahead, std::memory_order_relaxed)) {
    }
    for (std::size_t i = 0; i < kGuestLockClassCount; i++) {
        const std::uint64_t behind = hold_sum_at_turn[i] - hold_sum_at_queue[i];
        if (behind != 0) counters.waited_behind_us[i].fetch_add(behind, std::memory_order_relaxed);
    }
    handoff_.record(handoff_us);
    wakeups_.fetch_add(wakeups, std::memory_order_relaxed);
    if (wakeups > 1) spurious_wakeups_.fetch_add(wakeups - 1, std::memory_order_relaxed);
}

GuestLock::Waiter* GuestLock::chooseNext() {
    // Best is the PPU waiter with the lowest priority number, then the lowest tag; `second` is the next one.
    const auto ranks_before = [](const Waiter* a, const Waiter* b) {
        return a->priority != b->priority ? a->priority < b->priority : a->ppu_tag < b->ppu_tag;
    };
    Waiter *oldest_host = nullptr, *oldest_ppu = nullptr, *best = nullptr, *second = nullptr;
    for (Waiter* w = head_; w != nullptr; w = w->next) {
        if (!w->ppu) {
            if (oldest_host == nullptr) oldest_host = w;  // host entries are in seq order in the list
            continue;
        }
        if (oldest_ppu == nullptr || w->seq < oldest_ppu->seq) oldest_ppu = w;
        if (best == nullptr || ranks_before(w, best)) {
            second = best;
            best = w;
        } else if (second == nullptr || ranks_before(w, second)) {
            second = w;
        }
    }
    // Host classes keep their arrival position against the PPU slots.
    if (oldest_host != nullptr && (oldest_ppu == nullptr || oldest_host->seq < oldest_ppu->seq)) return oldest_host;
    if (best == nullptr) return nullptr;
    // lv2's two hardware threads are time-multiplexed on the one lock: the PPU thread that ran last lets the second
    // best go first, so the top two ready threads alternate and a third-ranked one waits. A resume node belongs to a
    // cancelled yield and gets its turn back.
    Waiter* pick = best;
    if (alternation_.load(std::memory_order_relaxed) && best->identity == last_ppu_identity_ && !best->resume &&
        second != nullptr) {
        pick = second;
    }
    // The pick consumes the oldest PPU slot; the waiter it overtook takes over the pick's place in arrival order, so
    // host waiters keep their position.
    if (pick != oldest_ppu) oldest_ppu->seq = pick->seq;
    last_ppu_identity_ = pick->identity;
    return pick;
}

void GuestLock::unlink(Waiter* waiter) {
    Waiter* prev = nullptr;
    for (Waiter* w = head_; w != waiter; w = w->next) prev = w;
    (prev != nullptr ? prev->next : head_) = waiter->next;
    if (tail_ == waiter) tail_ = prev;
    waiter->next = nullptr;
}

void GuestLock::refreshMirrors() {
    std::int32_t best = std::numeric_limits<std::int32_t>::max();
    std::uint32_t hosts = 0;
    for (const Waiter* w = head_; w != nullptr; w = w->next) {
        if (w->ppu) {
            best = std::min(best, w->priority);
        } else {
            hosts++;
        }
    }
    best_ppu_priority_.store(best, std::memory_order_relaxed);
    host_waiters_.store(hosts, std::memory_order_relaxed);
}

void GuestLock::noteRelease(std::chrono::steady_clock::time_point now, GuestLockClass holder, std::uint64_t hold_us) {
    hold_sum_us_[static_cast<std::size_t>(holder)] += hold_us;
    released_at_ = now;
    if (isPpuClass(holder)) {
        ppu_hold_us_.store(ppu_hold_us_.load(std::memory_order_relaxed) + hold_us, std::memory_order_relaxed);
        const Waiter* earliest = nullptr;
        for (const Waiter* w = head_; w != nullptr; w = w->next) {
            if (w->ppu && (earliest == nullptr || w->arrival < earliest->arrival)) earliest = w;
        }
        if (earliest != nullptr) {
            const std::uint64_t overlap = elapsedUs(std::max(hold_start_, earliest->arrival), now);
            ppu_hold_overlap_us_.store(ppu_hold_overlap_us_.load(std::memory_order_relaxed) + overlap,
                                       std::memory_order_relaxed);
        }
    }
    if (hold_us >= kGuestLockLongHoldUs) {
        long_holds_.store(long_holds_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    releases_.store(releases_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    outstanding_.store(outstanding_.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

double GuestLock::cyclesToMs(std::uint64_t cycles) { return static_cast<double>(cycles) / g_cycles_per_ms; }

GuestLock::LongHoldReport GuestLock::captureLongHold(std::uint64_t hold_us, GuestLockClass holder,
                                                     std::uint64_t start_cycles) {
    LongHoldReport report;
    if (hold_us < kGuestLockLongHoldUs) return report;
    report.hold_us = hold_us;
    report.holder = holder;
    report.thread = t_current;
    report.at_release = t_activity.current;
    report.last_in_hold = t_activity.hold_last;
    report.previous_in_hold = t_activity.hold_prev;
    report.has_cpu = isPpuClass(holder);
    if (report.has_cpu) report.cpu_cycles = threadCycles() - start_cycles;
    return report;
}

void GuestLock::emitLongHold(const LongHoldReport& report, std::chrono::steady_clock::time_point now) {
    if (report.hold_us == 0) return;
    if (const GuestLockLongHoldObserver observer = g_long_hold_observer.load(std::memory_order_relaxed)) {
        observer(report);
        return;
    }
    if (!allowLongHoldLog(now)) return;
    const char* at_release = report.at_release != nullptr ? report.at_release : "none";
    const char* last_in_hold = report.last_in_hold != nullptr ? report.last_in_hold : "none";
    const char* previous_in_hold = report.previous_in_hold != nullptr ? report.previous_in_hold : "none";
    const double ms = static_cast<double>(report.hold_us) / 1000.0;
    std::string cpu = "n/a";
    if (report.has_cpu) {
        cpu = std::format("{:.2f} ms ({:.1f} Mcycles)", cyclesToMs(report.cpu_cycles),
                          static_cast<double>(report.cpu_cycles) / 1e6);
    }
    if (report.thread != nullptr) {
        logWarn("tox2: guest lock long hold: {:.2f} ms holder {} thread {:#010x} prio {} ({}) at release: {} last in "
                "hold: {} previous in hold: {} cpu {}",
                ms, guestLockClassName(report.holder), report.thread->id(), report.thread->priority(),
                report.thread->name(), at_release, last_in_hold, previous_in_hold, cpu);
    } else {
        logWarn("tox2: guest lock long hold: {:.2f} ms holder {} at release: {} last in hold: {} previous in hold: {} "
                "cpu {}",
                ms, guestLockClassName(report.holder), at_release, last_in_hold, previous_in_hold, cpu);
    }
}

void GuestLock::grant(Waiter* next) {
    unlink(next);
    next->granted = true;
    refreshMirrors();
    next->cv.notify_one();
}

void GuestLock::unlock() {
    const auto now = std::chrono::steady_clock::now();
    // Only the holder reads these, and the next holder writes them after this call passes the lock on.
    const GuestLockClass holder = holder_class_;
    const std::uint64_t hold_us = elapsedUs(hold_start_, now);
    // Recorded before the release: a lock that lives on a test's stack must not be touched after a waiter
    // may have taken it and let the owner destroy it.
    classes_[static_cast<std::size_t>(holder)].hold.record(hold_us);
    const LongHoldReport report = captureLongHold(hold_us, holder, hold_start_cycles_);
    holder_identity_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        noteRelease(now, holder, hold_us);
        Waiter* next = chooseNext();
        if (next == nullptr) {
            held_ = false;
        } else {
            grant(next);
        }
    }
    // After the release: formatting and writing the line must not extend the hold of the next thread. Uses no member,
    // because a lock on a test's stack may be gone by now.
    emitLongHold(report, now);
}

bool GuestLock::yieldToHostWaiters() {
    const GuestLockClass cls = currentGuestLockClass();
    const auto now = std::chrono::steady_clock::now();
    std::unique_lock lock(mutex_);
    if (host_waiters_.load(std::memory_order_relaxed) == 0) return false;
    const GuestLockClass holder = holder_class_;
    const std::uint64_t hold_us = elapsedUs(hold_start_, now);
    classes_[static_cast<std::size_t>(holder)].hold.record(hold_us);
    const LongHoldReport report = captureLongHold(hold_us, holder, hold_start_cycles_);
    noteRelease(now, holder, hold_us);
    holder_identity_.store(0, std::memory_order_relaxed);
    Waiter* oldest_host = head_;
    while (oldest_host->ppu) oldest_host = oldest_host->next;
    grant(oldest_host);

    Waiter node;
    node.identity = currentThreadIdentity();
    node.arrival = now;
    node.cls = cls;
    node.ppu = isPpuClass(cls);
    node.resume = true;
    if (node.ppu) {
        node.priority = currentPpuPriority().value_or(kLowestPpuPriority);
        node.ppu_tag = holder_ppu_tag_;  // a yield without a switch does not rotate within the priority
    }
    enqueueAndWait(lock, node);
    // The report is written only now: the wait above is where mutex_ is released, and the caller holds the lock again.
    emitLongHold(report, now);
    return true;
}

bool GuestLock::heldByCurrentThread() const {
    return holder_identity_.load(std::memory_order_relaxed) == currentThreadIdentity();
}

GuestLockStats GuestLock::stats() const {
    GuestLockStats out;
    for (std::size_t i = 0; i < kGuestLockClassCount; i++) {
        const ClassCounters& in = classes_[i];
        GuestLockClassStats& c = out.classes[i];
        c.wait = in.wait.snapshot();
        c.hold = in.hold.snapshot();
        c.contended = in.contended.load(std::memory_order_relaxed);
        c.ahead_sum = in.ahead_sum.load(std::memory_order_relaxed);
        c.ahead_max = in.ahead_max.load(std::memory_order_relaxed);
        for (std::size_t h = 0; h < kGuestLockClassCount; h++) {
            c.waited_behind_us[h] = in.waited_behind_us[h].load(std::memory_order_relaxed);
        }
    }
    out.handoff = handoff_.snapshot();
    out.wakeups = wakeups_.load(std::memory_order_relaxed);
    out.spurious_wakeups = spurious_wakeups_.load(std::memory_order_relaxed);
    out.ppu_hold_us = ppu_hold_us_.load(std::memory_order_relaxed);
    out.ppu_hold_overlap_us = ppu_hold_overlap_us_.load(std::memory_order_relaxed);
    out.long_holds = long_holds_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kKernelWaitBucketCount; i++) {
        out.ppu_wait_by_call.wait_us[i] = ppu_wait_by_call_us_[i].load(std::memory_order_relaxed);
        out.ppu_wait_by_call.count[i] = ppu_wait_by_call_count_[i].load(std::memory_order_relaxed);
    }
    return out;
}

GuestLock& guestLock() {
    // Leaked: host threads may still be queued on it while the process exits.
    static GuestLock* lock = new GuestLock;
    return *lock;
}

struct PpuSlots::Waiter {
    Waiter* next = nullptr;     // list in arrival order
    std::int32_t priority = 0;  // lv2 priority captured at queue time
    std::uint64_t tag = 0;      // lv2 order within a priority
    std::uint64_t identity = 0;
    std::size_t wait_class = 0;  // index into wait_
    std::chrono::steady_clock::time_point arrival;
    std::chrono::steady_clock::time_point granted_at;  // written by the releaser
    bool granted = false;                              // guarded by mutex_
    // Only this waiter waits on it. releaseLocked() notifies it under mutex_: the node is on the waiter's stack, so a
    // waiter that wakes spuriously and sees `granted` must not return, and destroy the node, before the notify.
    std::condition_variable cv;
};

PpuSlots::PpuSlots(unsigned capacity) : capacity_(capacity) {
    if (capacity < 1 || capacity > kMaxPpuSlots) fatal(FatalKind::Internal, "PpuSlots: capacity out of range");
}

void PpuSlots::setCapacity(unsigned capacity) {
    if (capacity < 1 || capacity > kMaxPpuSlots) fatal(FatalKind::Internal, "PpuSlots: capacity out of range");
    std::lock_guard lock(mutex_);
    if (busy_ != 0 || head_ != nullptr) fatal(FatalKind::Internal, "PpuSlots::setCapacity: not idle");
    capacity_.store(capacity, std::memory_order_relaxed);
}

void PpuSlots::acquire() {
    std::unique_lock lock(mutex_);
    takeOrWait(lock, std::chrono::steady_clock::now());
}

void PpuSlots::release() {
    std::lock_guard lock(mutex_);
    releaseLocked(std::chrono::steady_clock::now());
}

bool PpuSlots::yield() {
    // The common case, one atomic load. Entries leave the queue only when a holder releases, so the caller cannot lose
    // a waiter it has seen here to anyone but another holder, which the check below under the mutex covers.
    if (waiters_.load(std::memory_order_relaxed) == 0) return false;
    std::unique_lock lock(mutex_);
    if (head_ == nullptr) return false;
    const auto now = std::chrono::steady_clock::now();
    releaseLocked(now);
    // The slot went to the chosen waiter, so every slot is held again and the caller queues behind it.
    takeOrWait(lock, now);
    return true;
}

bool PpuSlots::heldByCurrentThread() const {
    const std::uint64_t identity = currentThreadIdentity();
    for (const Holder& holder : holders_) {
        if (holder.identity.load(std::memory_order_relaxed) == identity) return true;
    }
    return false;
}

void PpuSlots::takeOrWait(std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point now) {
    const std::size_t wait_class = currentGuestLockClass() == GuestLockClass::PpuHigh ? 1 : 0;
    const std::uint64_t identity = currentThreadIdentity();
    advanceTime(now);
    if (busy_ < capacity_.load(std::memory_order_relaxed)) {
        for (Holder& holder : holders_) {
            if (holder.identity.load(std::memory_order_relaxed) != 0) continue;
            holder.identity.store(identity, std::memory_order_relaxed);
            holder.start = now;
            break;
        }
        busy_++;
        acquisitions_.store(acquisitions_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        arrivals_.store(arrivals_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        lock.unlock();
        wait_[wait_class].record(0);
        return;
    }

    Waiter node;
    node.priority = currentPpuPriority().value_or(kLowestPpuPriority);
    node.tag = next_tag_++;
    node.identity = identity;
    node.wait_class = wait_class;
    node.arrival = now;
    if (tail_ != nullptr) {
        tail_->next = &node;
    } else {
        head_ = &node;
    }
    tail_ = &node;
    refreshMirrors();
    // Counted only once the node is linked, so a caller that sees the arrival can rely on the queue entry.
    arrivals_.store(arrivals_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    do {
        node.cv.wait(lock);
    } while (!node.granted);
    lock.unlock();
    wait_[wait_class].record(elapsedUs(node.arrival, node.granted_at));
    contended_.fetch_add(1, std::memory_order_relaxed);
}

void PpuSlots::releaseLocked(std::chrono::steady_clock::time_point now) {
    const std::uint64_t identity = currentThreadIdentity();
    Holder* mine = nullptr;
    for (Holder& holder : holders_) {
        if (holder.identity.load(std::memory_order_relaxed) == identity) mine = &holder;
    }
    if (mine == nullptr) fatal(FatalKind::Internal, "PpuSlots::release: the calling thread holds no slot");
    advanceTime(now);
    held_ns_.store(held_ns_.load(std::memory_order_relaxed) + elapsedNs(mine->start, now), std::memory_order_relaxed);
    releases_.store(releases_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);

    // The lowest priority number, then the earliest tag.
    Waiter *best = nullptr, *best_prev = nullptr, *prev = nullptr;
    for (Waiter* w = head_; w != nullptr; prev = w, w = w->next) {
        if (best == nullptr || w->priority < best->priority || (w->priority == best->priority && w->tag < best->tag)) {
            best = w;
            best_prev = prev;
        }
    }
    if (best == nullptr) {
        mine->identity.store(0, std::memory_order_relaxed);
        busy_--;
        return;
    }
    (best_prev != nullptr ? best_prev->next : head_) = best->next;
    if (tail_ == best) tail_ = best_prev;
    best->next = nullptr;
    // The slot changes hands without being free in between, so busy_ stays and no one can barge.
    mine->identity.store(best->identity, std::memory_order_relaxed);
    mine->start = now;
    acquisitions_.store(acquisitions_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    best->granted = true;
    best->granted_at = now;
    refreshMirrors();
    best->cv.notify_one();
}

void PpuSlots::advanceTime(std::chrono::steady_clock::time_point now) {
    const std::uint64_t dt = elapsedNs(last_change_, now);
    if (busy_ >= 2) parallel_ns_.store(parallel_ns_.load(std::memory_order_relaxed) + dt, std::memory_order_relaxed);
    if (busy_ == capacity_.load(std::memory_order_relaxed) && head_ != nullptr) {
        full_waiting_ns_.store(full_waiting_ns_.load(std::memory_order_relaxed) + dt, std::memory_order_relaxed);
    }
    last_change_ = now;
}

void PpuSlots::refreshMirrors() {
    std::int32_t best = std::numeric_limits<std::int32_t>::max();
    std::size_t count = 0;
    for (const Waiter* w = head_; w != nullptr; w = w->next) {
        best = std::min(best, w->priority);
        count++;
    }
    best_priority_.store(best, std::memory_order_relaxed);
    waiters_.store(count, std::memory_order_relaxed);
}

PpuSlotStats PpuSlots::stats() const {
    PpuSlotStats out;
    for (std::size_t i = 0; i < wait_.size(); i++) out.wait[i] = wait_[i].snapshot();
    out.acquisitions = acquisitions_.load(std::memory_order_relaxed);
    out.contended = contended_.load(std::memory_order_relaxed);
    // Includes the interval since the last change, so a reader sees the state it is in now.
    std::lock_guard lock(mutex_);
    const std::uint64_t pending = elapsedNs(last_change_, std::chrono::steady_clock::now());
    std::uint64_t parallel_ns = parallel_ns_.load(std::memory_order_relaxed);
    std::uint64_t full_waiting_ns = full_waiting_ns_.load(std::memory_order_relaxed);
    if (busy_ >= 2) parallel_ns += pending;
    if (busy_ == capacity_.load(std::memory_order_relaxed) && head_ != nullptr) full_waiting_ns += pending;
    out.held_us = held_ns_.load(std::memory_order_relaxed) / 1000;
    out.parallel_us = parallel_ns / 1000;
    out.full_waiting_us = full_waiting_ns / 1000;
    return out;
}

PpuSlots& ppuSlots() {
    // Leaked: guest threads may still be queued on it while the process exits.
    static PpuSlots* slots = new PpuSlots(1);
    return *slots;
}

bool KernelSection::takeKernelLock() {
    GuestLock& kernel = guestLock();
    if (kernel.heldByCurrentThread()) return false;
    kernel.lock();
    return true;
}

bool KernelExit::releaseKernelLock() {
    GuestLock& kernel = guestLock();
    if (!kernel.heldByCurrentThread()) return false;
    kernel.unlock();
    return true;
}

HostCallRegion::HostCallRegion() : holds_slot_(splitPpuMode() && ppuSlots().heldByCurrentThread()) {
    if (!holds_slot_) return;
    // A release point like a yield: a creator waiting in startGuestThreadFirst may go on.
    if (GuestThread* thread = currentThread()) thread->markFirstRelease();
    ppuSlots().release();
}

HostCallRegion::~HostCallRegion() {
    if (holds_slot_) ppuSlots().acquire();
}

void GuestWaitLock::lock() {
    if (!splitPpuMode()) {
        guestLock().lock();
        return;
    }
    // Slot first, then the kernel lock: the lock order, and a woken thread queues for the slot by its priority.
    if (t_wait_released_slot) {
        t_wait_released_slot = false;
        ppuSlots().acquire();
    }
    guestLock().lock();
}

void GuestWaitLock::unlock() {
    if (!splitPpuMode()) {
        guestLock().unlock();
        return;
    }
    // A blocking wait is a place where legacy would let a queued thread in.
    if (t_current != nullptr) t_current->markFirstRelease();
    guestLock().unlock();
    PpuSlots& slots = ppuSlots();
    t_wait_released_slot = slots.heldByCurrentThread();
    if (t_wait_released_slot) slots.release();
}

GuestWaitLock& guestWaitLock() {
    static GuestWaitLock lock;
    return lock;
}

void failBlockingWait(const char* what) {
    fatal(FatalKind::Internal, std::format("{}: blocking wait without the kernel lock", what));
}

GuestThread::GuestThread(std::uint32_t id, const GuestThreadParams& params, std::uint32_t stack_addr,
                         std::uint32_t stack_size)
    : id_(id),
      name_(params.name),
      priority_(params.priority),
      stack_addr_(stack_addr),
      stack_size_(stack_size),
      tls_r13_(params.tls_r13),
      entry_opd_(params.entry_opd),
      joinable_(params.joinable),
      service_(params.service) {
    context_.vscr_nj = 1;
    context_.preempt_budget = kTox2PreemptBudget;
    context_.runtime = this;
}

GuestThread* currentThread() { return t_current; }

GuestThread* findThread(std::uint32_t id) {
    std::lock_guard lock(g_registry_mutex);
    if (id < kFirstThreadId || id - kFirstThreadId >= g_threads.size()) return nullptr;
    return g_threads[id - kFirstThreadId].get();
}

GuestThread* prepareGuestThread(const GuestThreadParams& params) {
    installThreadHooks();
    Process& p = process();
    std::uint8_t* base = p.memory.base();

    // RPCS3 `sys_ppu_thread_create`: a zero size becomes one page.
    constexpr std::uint32_t kPage = 0x1000;
    const std::uint64_t wanted = params.stack_size == 0 ? kPage : params.stack_size;
    const std::uint64_t size64 = (wanted + kPage - 1) & ~std::uint64_t{kPage - 1};
    const std::uint32_t addr = size64 > 0xFFFFFFFFull ? 0 : p.stack.allocate(static_cast<std::uint32_t>(size64), kPage);
    if (addr == 0) {
        logError("no guest stack of {:#x} bytes for thread {}", params.stack_size, params.name);
        return nullptr;
    }
    const auto size = static_cast<std::uint32_t>(size64);
    // The stack is zero, as freshly committed pages are. RPCS3 (`vm.cpp` `block_t::try_alloc`) writes its
    // "STACKGRD"/"UNDERFLO" patterns into the guard pages outside the allocation, which the guest cannot read;
    // writing them inside would hand the initial frames' uninitialised locals non-zero values (a game's
    // CellSaveDataSetList with an unset reserved word then fails the parameter check).

    // Read before taking the registry mutex: a bad descriptor faults, and the fatal path's census
    // needs that mutex.
    const std::uint32_t toc = tox2Read32(base, params.entry_opd + 4);

    std::lock_guard lock(g_registry_mutex);
    const auto id = static_cast<std::uint32_t>(kFirstThreadId + g_threads.size());
    auto thread = std::make_unique<GuestThread>(id, params, addr, size);
    Tox2PpuContext& ctx = thread->context();
    ctx.gpr[1] = std::uint64_t{addr} + size - kStackStartOffset;
    ctx.gpr[2] = toc;
    ctx.gpr[3] = params.arg0;
    ctx.gpr[4] = params.arg1;
    ctx.gpr[13] = params.tls_r13;
    g_threads.push_back(std::move(thread));
    return g_threads.back().get();
}

void startGuestThread(GuestThread* thread) {
#if defined(_WIN32)
    const std::uintptr_t handle = _beginthreadex(nullptr, kHostStackBytes, &guestThreadMain, thread,
                                                 STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (handle == 0) {
        fatal(FatalKind::Internal, std::format("cannot start the host thread of guest thread {:#010x}", thread->id()));
    }
    CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
    if (!startPthread(&guestThreadMain, thread, kHostStackBytes)) {
        fatal(FatalKind::Internal, std::format("cannot start the host thread of guest thread {:#010x}", thread->id()));
    }
#endif
}

void startHostThread(std::function<void()> body, std::size_t stack_bytes) {
#if defined(_WIN32)
    (void)stack_bytes;
    std::thread(std::move(body)).detach();
#else
    // The thread owns the callable from here on and frees it when the body returns.
    auto* owned = new std::function<void()>(std::move(body));
    const bool started = startPthread(
            [](void* arg) -> void* {
                const std::unique_ptr<std::function<void()>> body(static_cast<std::function<void()>*>(arg));
                (*body)();
                return nullptr;
            },
            owned, stack_bytes);
    if (!started) {
        delete owned;
        fatal(FatalKind::Internal, std::format("cannot start a host thread with a {} KiB stack", stack_bytes >> 10));
    }
#endif
}

namespace {

bool startGuestThreadFirstSplit(GuestThread* thread, std::chrono::microseconds bound) {
    PpuSlots& slots = ppuSlots();
    const std::uint64_t arrivals_before = slots.arrivals();
    startGuestThread(thread);

    // The count grows when a thread links its slot node. It can also grow because the other slot holder yielded, so it
    // only shows that something arrived; the first-release wait below is what orders the new thread first.
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (slots.arrivals() <= arrivals_before) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    if (t_current != nullptr) t_current->markFirstRelease();
    {
        // Destroyed last: the kernel lock comes back after the slot.
        KernelExit leave_kernel;
        const bool holds_slot = slots.heldByCurrentThread();
        if (holds_slot) slots.release();
        // Not bounded by the poll: with a free second slot the new thread may run without anyone queued, and only its
        // own first release point (at most one budget away) ends the wait.
        thread->waitFirstRelease();
        if (holds_slot) slots.acquire();
    }
    return true;
}

}  // namespace

bool startGuestThreadFirst(GuestThread* thread, std::chrono::microseconds bound) {
    if (splitPpuMode()) return startGuestThreadFirstSplit(thread, bound);
    GuestLock& lock = guestLock();
    const std::size_t waiting_before = lock.waiterCount();
    startGuestThread(thread);

    // The counter grows when the new thread links its node, which needs only the lock's internal
    // mutex, so polling while holding the guest lock cannot deadlock.
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (lock.waiterCount() <= waiting_before) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    yieldGuestLock();
    return true;
}

std::uint32_t createGuestThread(const GuestThreadParams& params) {
    GuestThread* thread = prepareGuestThread(params);
    if (thread == nullptr) return 0;
    startGuestThread(thread);
    return thread->id();
}

namespace {

[[noreturn]] void exitCurrentThreadSplit(GuestThread* thread, std::uint64_t value) {
    GuestLock& kernel = guestLock();
    // The stack free, the state change and the joiner wake-up are lv2 state.
    if (!kernel.heldByCurrentThread()) kernel.lock();
    thread->setExitValue(value);
    process().stack.free(thread->stackAddr());
    thread->setState(ThreadState::Exited);
    thread->joiners().notify_all();
    setFatalContext(nullptr);
    t_current = nullptr;
    // Whoever took the kernel lock: a handler that called sys_ppu_thread_exit holds it through a KernelSection whose
    // destructor never runs, because neither _endthreadex nor pthread_exit (on macOS) unwinds.
    if (kernel.heldByCurrentThread()) kernel.unlock();
    if (ppuSlots().heldByCurrentThread()) ppuSlots().release();
    thread->markFirstRelease();
#if defined(_WIN32)
    _endthreadex(0);
#else
    pthread_exit(nullptr);
#endif
    std::_Exit(static_cast<int>(ExitCode::Fatal));
}

}  // namespace

void exitCurrentThread(std::uint64_t value) {
    GuestThread* thread = t_current;
    if (thread == nullptr) {
        fatal(FatalKind::Internal, "exitCurrentThread called from a host thread");
    }
    if (splitPpuMode()) exitCurrentThreadSplit(thread, value);
    thread->setExitValue(value);
    // The host thread no longer uses the guest stack.
    process().stack.free(thread->stackAddr());
    thread->setState(ThreadState::Exited);
    thread->joiners().notify_all();
    setFatalContext(nullptr);
    t_current = nullptr;
    guestLock().unlock();
#if defined(_WIN32)
    _endthreadex(0);
#else
    pthread_exit(nullptr);
#endif
    // Neither call returns; this keeps the [[noreturn]] contract visible to the compiler.
    std::_Exit(static_cast<int>(ExitCode::Fatal));
}

namespace {

bool yieldSlot() {
    if (t_current != nullptr) t_current->markFirstRelease();
    PpuSlots& slots = ppuSlots();
    if (slots.waiterCount() == 0 || !slots.heldByCurrentThread()) return false;
    // Budget expiry can happen inside a handler's kernel section (the GCM interrupt and sail service bodies): the lock
    // goes first and comes back last, so no thread waits for a slot with the kernel lock.
    KernelExit leave_kernel;
    return slots.yield();
}

}  // namespace

bool yieldGuestLock() {
    if (splitPpuMode()) return yieldSlot();
    GuestLock& lock = guestLock();
    if (!lock.hasWaiters()) return false;
    // unlock() passes the lock to a waiter and this thread queues behind the ones still waiting.
    lock.unlock();
    lock.lock();
    return true;
}

void setYieldBackoffEnabled(bool enabled) { g_yield_backoff.store(enabled, std::memory_order_relaxed); }

PpuYieldStats ppuYieldStats() {
    PpuYieldStats s;
    s.calls = g_yield_calls.load(std::memory_order_relaxed);
    s.switched = g_yield_switched.load(std::memory_order_relaxed);
    s.to_host = g_yield_to_host.load(std::memory_order_relaxed);
    s.kept = g_yield_kept.load(std::memory_order_relaxed);
    s.backoffs = g_yield_backoffs.load(std::memory_order_relaxed);
    return s;
}

std::uint64_t yieldBackoffCount() { return ppuYieldStats().backoffs; }

namespace {

bool yieldPpuThreadSplit() {
    PpuSlots& slots = ppuSlots();
    // Decided at entry, like the legacy rule. At capacity 2 it is a hint: the other holder's release can take the
    // entry.
    const bool eligible = slots.hasWaiterAtOrAbove(currentPpuPriority().value_or(kHostYieldPriority));
    if (t_current != nullptr) t_current->markFirstRelease();
    if (!slots.heldByCurrentThread()) {
        // A guest thread here would be running guest code without a slot; hiding it would also inflate `kept`.
        if (t_current != nullptr) fatal(FatalKind::Internal, "sys_ppu_thread_yield without a PPU slot");
        g_yield_kept.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Normally called without the kernel lock (sys_ppu_thread_yield is kernel-free); a caller inside a section must not
    // wait for a slot with it.
    KernelExit leave_kernel;
    bool slept = false;
    if (g_yield_backoff.load(std::memory_order_relaxed) && yieldSpinSleepDue()) {
        slots.release();
        sleepYieldBackoff();
        slots.acquire();
        slept = true;
    }
    if (!slept) {
        if (eligible) {
            // The eligible waiter is chosen at this release: it outranks or equals the caller, which is not queued yet.
            slots.release();
            slots.acquire();
        } else {
            g_yield_kept.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (eligible) g_yield_switched.fetch_add(1, std::memory_order_relaxed);
    if (g_yield_backoff.load(std::memory_order_relaxed)) t_yield_spin.last_return = std::chrono::steady_clock::now();
    return eligible;
}

}  // namespace

bool yieldPpuThread() {
    g_yield_calls.fetch_add(1, std::memory_order_relaxed);
    if (splitPpuMode()) return yieldPpuThreadSplit();
    GuestLock& lock = guestLock();
    // Decided at entry: a PPU thread that queues during the yield does not change the result.
    const bool eligible = lock.hasPpuWaiterAtOrAbove(currentPpuPriority().value_or(kHostYieldPriority));
    bool slept = false;
    if (g_yield_backoff.load(std::memory_order_relaxed) && yieldSpinSleepDue()) {
        lock.unlock();
        sleepYieldBackoff();
        lock.lock();
        slept = true;
    }
    if (!slept) {
        if (eligible) {
            // The eligible waiter is chosen at this release: it outranks or equals the caller, which is not queued yet.
            lock.unlock();
            lock.lock();
        } else if (lock.yieldToHostWaiters()) {
            g_yield_to_host.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_yield_kept.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (eligible) g_yield_switched.fetch_add(1, std::memory_order_relaxed);
    if (g_yield_backoff.load(std::memory_order_relaxed)) t_yield_spin.last_return = std::chrono::steady_clock::now();
    return eligible;
}

void blockEnter(GuestThread* thread, const char* what, bool indefinite) {
    if (thread != nullptr) thread->setBlocked(what, indefinite, steadyMs());
}

void blockLeave(GuestThread* thread) {
    if (thread != nullptr) thread->setState(ThreadState::Running);
}

void sleepGuestThread(std::chrono::microseconds duration, const char* what) {
    if (!splitPpuMode()) {
        static std::condition_variable_any never_signalled;
        blockingWait(never_signalled, [] { return false; }, what, duration);
        return;
    }
    // The sleep itself needs no lock, and holding the kernel lock for it would stall every other kernel section.
    if (guestLock().heldByCurrentThread()) {
        fatal(FatalKind::Internal, std::format("{}: sleep with the kernel lock held", what));
    }
    GuestThread* thread = t_current;
    blockEnter(thread, what, false);
    if (thread != nullptr) thread->markFirstRelease();
    // Keyed on the slot, not on the guest thread: a caller without a GuestThread can hold a slot too.
    PpuSlots& slots = ppuSlots();
    const bool held = slots.heldByCurrentThread();
    if (held) slots.release();
    std::this_thread::sleep_for(duration);
    if (held) slots.acquire();
    blockLeave(thread);
}

void runSupervisor(std::uint32_t seconds) {
    installThreadHooks();
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        std::this_thread::sleep_for(kSupervisorPeriod);

        if (seconds != 0 && std::chrono::steady_clock::now() - start >= std::chrono::seconds(seconds)) {
            stopProcess(ExitCode::Watchdog, std::format("tox2: stop: watchdog {} s", seconds));
        }

        std::vector<ThreadHealth> health;
        for (GuestThread* t : snapshotThreads()) {
            health.push_back({t->state(), t->indefiniteWait(), t->blockedSinceMs(), t->service()});
        }
        appendSpuHealth(health);
        std::size_t stalled = 0;
        switch (judgeThreads(health, steadyMs(), &stalled)) {
            case ThreadVerdict::NoThreads: stopProcess(ExitCode::NoThreads, "tox2: stop: no guest threads left"); break;
            case ThreadVerdict::Stall:
                stopProcess(ExitCode::Stall, std::format("tox2: stop: stall ({} threads blocked)", stalled));
                break;
            case ThreadVerdict::Ok: break;
        }
    }
}

void setSpuHealthProvider(SpuHealthFn fn) { g_spu_health.store(fn); }

void setHostileJudeEnabled(bool enabled) { detail::g_hostile_jude.store(enabled, std::memory_order_relaxed); }

void appendSpuHealth(std::vector<ThreadHealth>& out) {
    if (SpuHealthFn fn = g_spu_health.load()) fn(out);
}

ThreadVerdict judgeThreads(const std::vector<ThreadHealth>& threads, std::int64_t now_ms, std::size_t* stalled_out) {
    std::size_t live = 0, stalled = 0;
    for (const ThreadHealth& t : threads) {
        if (t.state == ThreadState::Exited || t.service) continue;
        live++;
        if (t.state == ThreadState::Blocked && t.indefinite_wait && now_ms - t.blocked_since_ms >= kStallMs) {
            stalled++;
        }
    }
    if (stalled_out != nullptr) *stalled_out = stalled;
    if (live == 0) return ThreadVerdict::NoThreads;
    return stalled == live ? ThreadVerdict::Stall : ThreadVerdict::Ok;
}

}  // namespace tox2

extern "C" {

void tox2Yield(Tox2PpuContext* ctx, uint8_t* base) {
    (void)base;
    ctx->preempt_budget = kTox2PreemptBudget;
    tox2::yieldGuestLock();
}

// Pad probe: logs each new (calling function, pad entry index, caller chain) line that reaches
// the pad module's entry accessor (fn_007b4e28), one of its entry field accessors
// (fn_007b1f68-1fa0: the mode setter and the mode, connected, held, pressed, released, repeat
// and indexed-value getters) or the float indexed-value getter (fn_007b2388). TOX2_CALL writes
// the return address to lr before the call and TOX2_TAIL leaves lr alone, so lr names the
// original call site even when the call crossed TOC groups through a thunk. For the accessor
// the index is the argument itself; for a field accessor the argument is an entry pointer, so
// the index is recovered from the entry array base the pad module keeps in its ccf8 global, a
// 32-bit guest pointer at r2 - 0x3308 (read through the caller's TOC, which a thunk has
// already switched to the pad module's). The chain walks the stack back chain so the log also
// names the immediate caller's caller: chain[0] is the return address in the immediate caller,
// chain[1] and chain[2] the return addresses one and two frames above it. A frame whose back
// chain fails the sanity checks ends the walk instead of reading unrelated memory. One 2P
// battle with the second character on Manual then lists every reader of the port 1 entry, and
// the code that asked it.
void tox2PadReadHook(Tox2PpuContext* ctx, uint8_t* base, uint32_t addr) {
    std::uint32_t index = 0;
    if (addr == 0x007b4e28u) {
        index = (std::uint32_t)ctx->gpr[3];
    } else if ((addr >= 0x007b1f68u && addr <= 0x007b1fa0u) || addr == 0x007b2388u) {
        const std::uint32_t entries = tox2Read32(base, (std::uint32_t)(ctx->gpr[2] - 0x3308u));
        const std::uint32_t pointer = (std::uint32_t)ctx->gpr[3];
        if (entries == 0 || pointer < entries || pointer - entries >= 0x9d8u || (pointer - entries) % 0x168u != 0) {
            return;
        }
        index = (pointer - entries) / 0x168u;
    } else {
        return;
    }
    std::uint32_t chain[3] = {(std::uint32_t)ctx->lr, 0, 0};
    std::uint64_t sp = ctx->gpr[1];
    for (int depth = 1; depth < 3; depth++) {
        const std::uint64_t prev = tox2Read64(base, (std::uint32_t)sp);
        if (prev <= sp || prev - sp > 0x100000u || (prev & 0xfu) != 0) break;
        chain[depth] = (std::uint32_t)tox2Read64(base, (std::uint32_t)(prev + 16u));
        sp = prev;
    }
    // Dedupe and count on an integer hash of the line's fields: these accessors run many times
    // per frame, so the string is formatted only when a line is actually logged (the first
    // sighting, then the 100th, 1000th and 10000th hit, which separate per-frame readers from
    // one-off configuration calls). A hash collision costs at most one shared counter and line
    // identity. Every ten seconds the hook also logs one rate line per key that moved, with
    // the hits since the last rate line: a mid-battle change (a control-mode flip, a battle
    // starting or ending) then shows as a step in the rates at a known time, which threshold
    // crossings alone cannot give.
    std::uint64_t hash = 1469598103934665603ull;
    for (const std::uint32_t value : {addr, index, chain[0], chain[1], chain[2]}) {
        hash ^= value;
        hash *= 1099511628211ull;
    }
    struct PadHookKey {
        std::uint32_t addr = 0, index = 0, chain0 = 0, chain1 = 0, chain2 = 0;
        std::uint32_t count = 0, reported = 0;
    };
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, PadHookKey> hits;
    static std::chrono::steady_clock::time_point lastRate = std::chrono::steady_clock::now();
    std::uint32_t count = 0;
    std::vector<PadHookKey> rateLines;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        PadHookKey& key = hits[hash];
        if (key.count == 0) key = {addr, index, chain[0], chain[1], chain[2], 0, 0};
        count = ++key.count;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastRate >= std::chrono::seconds(10)) {
            lastRate = now;
            for (auto& entry : hits) {
                PadHookKey& moved = entry.second;
                if (moved.count == moved.reported) continue;
                rateLines.push_back(moved);
                moved.reported = moved.count;
            }
        }
    }
    for (const PadHookKey& line : rateLines) {
        tox2::logInfo("PAD RATE: fn 0x{:x} index {} chain 0x{:x} 0x{:x} 0x{:x} delta {}", line.addr, line.index,
                      line.chain0, line.chain1, line.chain2, line.count - line.reported);
    }
    if (count != 1 && count != 100 && count != 1000 && count != 10000) return;
    tox2::logInfo("PAD HOOK: fn 0x{:x} index {} chain 0x{:x} 0x{:x} 0x{:x} hits {}", addr, index, chain[0], chain[1],
                  chain[2], count);
}

// Actor watch: finds the battle control-mode field without guessing where it sits. At the
// entry of the per-actor tick (fn_000aeb3c, r3 = the actor) it diffs the whole actor struct
// word by word against the previous tick and logs a word's change only for its first eight
// changes: positions, timers and the character state churn through their eight lines in the
// first second of a battle and go quiet, while a field flipped by hand from the menu — the
// Manual / Semi-Auto / Auto mode, if it lives on the actor — changes a handful of times and
// is logged every time. The object at +0x74 (the AI-flavoured scanner's controller
// candidate) gets the same diff over its first 0x100 bytes in case the mode lives there.
// A first-sighting line per actor carries the identity fields (the controller index at
// +0x30, the id candidates at +0x60 and +0x68, the sub-object pointers at +0x50, +0x74 and
// +0x540), and the frame update (fn_00092280) logs one line the first time an actor reaches
// it, naming the actors whose tick byte (+0x29) let them through.
// PvP: the side-marker read sites (tox2PvpSide in generated/ppu/ppu_funcs.h). tox2_pvp_pad_actors
// lists the party members PvP put on the enemy side (0 = unused); the sites reading their marker are
// logged once each, and the sites listed in pvp-pad-sites.txt (working directory, one site number per
// line, reloaded whenever PvP starts or the menu asks) read 0 for them. Defined selectany here and in ppu_funcs.h, so
// the tests (runtime only) and the link test (generated only) link.
#define TOX2_PVP_SITES 4096u
extern "C" {
__declspec(selectany) volatile uint32_t tox2_pvp_pad_actors[4] = {0};
__declspec(selectany) volatile uint8_t tox2_pvp_site_override[TOX2_PVP_SITES] = {0};
__declspec(selectany) volatile uint8_t tox2_pvp_site_seen[TOX2_PVP_SITES] = {0};
__declspec(selectany) void (*volatile tox2_pvp_site_cb)(uint32_t site, uint32_t fn) = nullptr;
// Nonzero: the guard routine (fn_0005d2dc) gives no AC bonus; set while the AC limit runs a 1v1.
__declspec(selectany) volatile uint32_t tox2_pvp_guard_ac_off = 0;
// Nonzero: critical-hit AC bonuses are not held to 3 (fn_00249bb8); set together with the guard flag.
__declspec(selectany) volatile uint32_t tox2_pvp_crit_ac_uncapped = 0;
// Per-caller overrides for the same-team test in fn_00065ffc (ppu_chunk_007.c).
__declspec(selectany) volatile uint32_t tox2_pvp_pair_site[64] = {0};
__declspec(selectany) volatile uint32_t tox2_pvp_pair_caller[64] = {0};
__declspec(selectany) volatile uint32_t tox2_pvp_pair_count = 0;
__declspec(selectany) void (*volatile tox2_pvp_pair_cb)(uint32_t site, uint32_t caller) = nullptr;
}

namespace {
void pvpSiteSeen(uint32_t site, uint32_t fn) {
    tox2::logInfo("PVP SITE: {} fn 0x{:08x} read Jude's side marker{}", site, fn,
                  tox2_pvp_site_override[site] ? " (override 0)" : "");
}

// Set by "keepbit" in pvp-pad-sites.txt.
bool g_pvp_keep_bit = false;

// What the PvP section of the overlay shows: the last load of pvp-pad-sites.txt and the last
// battle frame's actors.
std::mutex g_pvp_status_mutex;
std::string g_pvp_site_status = "not loaded";
std::vector<tox2::PvpActorInfo> g_pvp_snapshot;
std::chrono::steady_clock::time_point g_pvp_snapshot_at{};  // when the battle actors last updated it

// The control mode of controller `pad` (0-3). The word at 0x010daea0 points at an array of four record pointers, one
// per controller, with the count (4) in the word before it; each record holds the mode at +0x08 (0 Auto, 1 Semi-Auto,
// 2 Manual; a Select double tap adds 1 and wraps). Found 2026-12-18 by snapshots around Select double taps, checked
// against the game's own label; the heap addresses move between runs, the global does not. -1 when the path does not
// check out.
std::uint32_t controlModeRecord(std::uint8_t* base, std::uint32_t pad) {
    constexpr std::uint32_t kControlRecords = 0x010daea0u;
    if (pad > 3u) return 0u;
    const tox2::GuestMemory& memory = tox2::process().memory;
    const std::uint32_t array = tox2Read32(base, kControlRecords);
    if (array < 4u || !memory.isCommitted(array - 4u, 0x14u) || tox2Read32(base, array - 4u) != 4u) return 0u;
    const std::uint32_t record = tox2Read32(base, array + pad * 4u);
    if (record == 0u || !memory.isCommitted(record, 0x0cu)) return 0u;
    return record;
}

int controlModeOf(std::uint8_t* base, std::uint32_t pad) {
    const std::uint32_t record = controlModeRecord(base, pad);
    if (record == 0u) return -1;
    const std::uint32_t mode = tox2Read32(base, record + 0x08u);
    return mode <= 2u ? static_cast<int>(mode) : -1;
}

void pvpPairSeen(uint32_t site, uint32_t caller) {
    bool listed = false;
    for (std::uint32_t i = 0; i < tox2_pvp_pair_count; i++) {
        listed = listed || (tox2_pvp_pair_site[i] == site && tox2_pvp_pair_caller[i] == caller);
    }
    tox2::logInfo("PVP PAIR: {}@0x{:08x} read Jude's side marker{}", site, caller, listed ? " (override 0)" : "");
}

void loadPvpSiteOverrides() {
    std::uint32_t pairs = 0;
    bool keep_bit = false;
    for (std::uint32_t i = 0; i < TOX2_PVP_SITES; i++) tox2_pvp_site_override[i] = 0;
    std::FILE* file = std::fopen("pvp-pad-sites.txt", "r");
    std::uint32_t count = 0;
    if (file != nullptr) {
        char line[64];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            // "all": every site reads 0 for Jude. "keepbit": F3 leaves his party bit 0x2 set.
            if (std::strncmp(line, "all", 3) == 0) {
                for (std::uint32_t i = 0; i < TOX2_PVP_SITES; i++) tox2_pvp_site_override[i] = 1;
                count = TOX2_PVP_SITES;
                continue;
            }
            if (std::strncmp(line, "keepbit", 7) == 0) {
                keep_bit = true;
                continue;
            }
            // "site@caller": override that site only when its function was called from caller.
            if (const char* at = std::strchr(line, '@'); at != nullptr) {
                const unsigned long site = std::strtoul(line, nullptr, 10);
                const unsigned long caller = std::strtoul(at + 1, nullptr, 16);
                if (pairs < 64u) {
                    tox2_pvp_pair_site[pairs] = static_cast<std::uint32_t>(site);
                    tox2_pvp_pair_caller[pairs] = static_cast<std::uint32_t>(caller);
                    pairs++;
                }
                continue;
            }
            char* end = nullptr;
            const unsigned long site = std::strtoul(line, &end, 10);
            if (end != line && site < TOX2_PVP_SITES) {
                tox2_pvp_site_override[site] = 1;
                count++;
            }
        }
        std::fclose(file);
    }
    tox2_pvp_pair_count = pairs;
    tox2_pvp_pair_cb = pvpPairSeen;
    g_pvp_keep_bit = keep_bit;
    tox2_pvp_site_cb = pvpSiteSeen;
    const std::string status = file != nullptr ? std::format("{} sites, {} site@caller pairs", count, pairs)
                                               : std::string("pvp-pad-sites.txt missing");
    {
        const std::lock_guard<std::mutex> lock(g_pvp_status_mutex);
        g_pvp_site_status = status;
    }
    tox2::logInfo("PVP: side-marker overrides loaded: {}, party bit {}", status, keep_bit ? "kept" : "cleared");
}
}  // namespace

// Back hits (Versus rule, both versions): the game adds about 20% damage to a hit from behind, and the hit's byte
// +0x61 is 1 for one (0 from the front). fn_87d04 runs for each hit with r3 the actor hit and r4 the hit; the actor
// is kept here and the duel's HP watch takes 5% off that actor's next HP drop.
namespace {
std::atomic<std::uint32_t> g_back_hit_actor{0};
// The actor of the hit fn_87d04 is applying on this thread, for tox2HitRollHook (same call, later).
thread_local std::uint32_t t_hit_actor = 0;
// Per duel slot: the slot's actor while Balanced bars a new Stun on it (stunned now, or less than 6 s since its Stun
// ended), else 0. Set by the duel's ailment watch, read by tox2HitRollHook.
std::array<std::atomic<std::uint32_t>, tox2::kPvpPartySlots> g_stun_barred_actor{};

bool stunBarred(std::uint32_t actor) {
    if (actor == 0u) return false;
    for (const auto& barred : g_stun_barred_actor) {
        if (barred.load(std::memory_order_relaxed) == actor) return true;
    }
    return false;
}
}  // namespace

void tox2HitEffectsHook(Tox2PpuContext* ctx, uint8_t* base) {
    if (!tox2::pvpLocalVsDuel()) return;
    t_hit_actor = static_cast<std::uint32_t>(ctx->gpr[3]);
    const auto hit = static_cast<std::uint32_t>(ctx->gpr[4]);
    // Research (2026-12-20): every hit's attack number, to name the strong-attack directions and to see which hits
    // pick a downed fighter up.
    tox2::logInfo("PVP: hit, attack {:#x} on actor {:#x}{}", tox2Read32(base, hit + 0x2cu), t_hit_actor,
                  tox2Read8(base, hit + 0x61u) != 0u ? " (from behind)" : "");
    if (tox2Read8(base, hit + 0x61u) != 0u) g_back_hit_actor.store(static_cast<std::uint32_t>(ctx->gpr[3]));
}

// Stun on hits (Versus rule, both versions): fn_87d04 builds the hit's effect list (12-byte entries: type, chance in
// percent, length) and applies an effect when fn_9b47d8(0, 99) returns less than the chance. Type 11 is Stun. Its
// chance comes from the attacker's skills (skill 0x70 when the hit's byte +0x60 is set, else 0x99, plus type 0x28
// skills) and the attack's mastery bonus, not from the attack data. Goal in a Local VS or Training duel: an arte hit
// with a Stun chance always stuns (the random range becomes 0..0), a normal attack never does. At the call r30 holds
// the entry, r31 the chance and r23 the hit.
void tox2HitRollHook(Tox2PpuContext* ctx, uint8_t* base) {
    constexpr std::uint32_t kStunEffect = 11u;
    const auto entry = static_cast<std::uint32_t>(ctx->gpr[30]);
    if (!tox2::pvpLocalVsDuel() || tox2Read32(base, entry) != kStunEffect) return;
    const auto chance = static_cast<std::int32_t>(ctx->gpr[31]);
    const auto hit = static_cast<std::uint32_t>(ctx->gpr[23]);
    // The attack's kind from the game's arte table (the one fn_363d0 reads): entry pointer per attack number at
    // *(*(0x10aeb54) + 8) + 4 * number, kind at entry +0x08. Kinds by name group, the same for all nine characters:
    // 0 N (normal attacks), 1 S (strong attacks, neutral/up/side/down), 2 A, 3 and 7 B, 4..6 M, 11 and 12 X.
    // Normal and strong attacks never stun; artes always do. Strong attacks are decided per character and weapon:
    // Ludger's hammer ones (RUT_B_S_00..03) keep the game's roll until tested.
    constexpr std::uint32_t kNormalAttack = 0u;
    constexpr std::uint32_t kStrongAttack = 1u;
    constexpr std::uint32_t kLudgerHammerStrongFirst = 0x587u;
    constexpr std::uint32_t kLudgerHammerStrongLast = 0x58au;
    const std::uint32_t attack = tox2Read32(base, hit + 0x2cu);
    const std::uint32_t table = tox2Read32(base, tox2Read32(base, 0x010aeb54u) + 8u);
    const std::uint32_t entry_at = attack < 0x1000u ? tox2Read32(base, table + attack * 4u) : 0u;
    if (entry_at < 0x30000000u || entry_at >= 0x3ff00000u) return;
    const std::uint32_t kind = tox2Read32(base, entry_at + 8u);
    enum class StunRule : std::uint8_t { Never, GameRoll, Always };
    StunRule rule = StunRule::Always;
    // Balanced: no Stun on a fighter already stunned or within 6 s of its last Stun. Decided here, so the hit keeps its
    // normal flinch; removing the Stun after the game applied it left the hit with no hitstun at all (2026-12-20,
    // Crushing Blow after a Stun).
    const bool barred = stunBarred(t_hit_actor);
    // Artes that already knock the opponent back get no Stun on top (RaeveinFG, 2026-12-20).
    constexpr std::array<std::uint32_t, 1> kNoStunArtes = {
            0x4d1u,  // Ludger (dual swords): Time Disintegration
    };
    const bool no_stun_arte = std::find(kNoStunArtes.begin(), kNoStunArtes.end(), attack) != kNoStunArtes.end();
    if (barred || no_stun_arte) {
        rule = StunRule::Never;
    } else if (kind == kNormalAttack) {
        rule = StunRule::Never;
    } else if (kind == kStrongAttack) {
        const bool hammer = attack >= kLudgerHammerStrongFirst && attack <= kLudgerHammerStrongLast;
        rule = hammer ? StunRule::GameRoll : StunRule::Never;
    }
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 60) {
        tox2::logInfo("PVP: Stun roll, chance {}, attack {:#x} kind {}: {}", chance, attack, kind,
                      barred                       ? "never (Stun barred on this fighter)"
                      : no_stun_arte               ? "never (arte knocks back)"
                      : rule == StunRule::Never    ? "never"
                      : rule == StunRule::GameRoll ? "game's roll"
                                                   : "always");
    }
    if (rule == StunRule::Never) {
        ctx->gpr[3] = 99u;
    } else if (rule == StunRule::Always && chance > 0) {
        ctx->gpr[4] = 0u;
    }
}

// Research for the stage loader. The game's snprintf stub (r3 buffer, r4 size, r5 format, r6.. arguments) builds
// the battle arena name from "BTL_%03d" (format strings at 0xf26fc8 and 0xf2fc48) and map names from
// "%s_%s_%03d" (0xf50d08, e.g. DUN_KNN_001). Each distinct call is logged once with its caller, and the arena
// numbers turned out to be battle resource files loaded all through a fight, not the battlefield; the map names
// are the lead for warping.
void tox2StageNameHook(Tox2PpuContext* ctx, uint8_t* base, uint32_t addr) {
    (void)addr;
    const auto format = static_cast<std::uint32_t>(ctx->gpr[5]);
    const bool arena = format == 0x00f26fc8u || format == 0x00f2fc48u;
    const bool map = format == 0x00f50d08u;
    if (!arena && !map) return;
    static std::mutex mutex;
    static std::set<std::string> seen;
    auto guestString = [&](std::uint64_t p) {
        std::string text;
        for (std::uint32_t i = 0; i < 16; i++) {
            const auto c = static_cast<char>(base[static_cast<std::uint32_t>(p) + i]);
            if (c == 0) break;
            text += c;
        }
        return text;
    };
    std::string line;
    if (arena) {
        const auto number = static_cast<std::int32_t>(ctx->gpr[6]);
        line = std::format("STAGE: BTL_{:03} from 0x{:x}", number, static_cast<std::uint32_t>(ctx->lr));
    } else {
        line = std::format("STAGE: map {}_{}_{:03} from 0x{:x}", guestString(ctx->gpr[6]), guestString(ctx->gpr[7]),
                           static_cast<std::int32_t>(ctx->gpr[8]), static_cast<std::uint32_t>(ctx->lr));
    }
    const std::lock_guard<std::mutex> lock(mutex);
    if (seen.size() < 400 && seen.insert(line).second) tox2::logInfo("{}", line);
}

// AC probe (research, TOX2_PVP_ACPROBE=1): hardware write breakpoints (debug registers 0 and 1) on both players'
// current AC word during 1v1. Each rise by exactly 1 records the writing guest thread's recent function entries, to
// tell the game's bonus sources (guard, critical hit, perfect dodge) apart. The exception handler only copies into a
// ring; the actor hook logs it.
namespace {

struct AcRise {
    std::atomic<std::uint32_t> seq{0};  // index + 1 once the entry is filled
    std::uint32_t player = 0;
    bool ceiling = false;  // the AC ceiling changed, not the AC
    std::uint32_t before = 0;
    std::uint32_t after = 0;
    std::uint32_t lr = 0;
    std::array<std::uint32_t, 16> trace{};
    std::array<std::uint32_t, 6> callers{};  // saved LRs up the guest stack: which code asked for the AC
};

constexpr std::uint32_t kAcRises = 64;
std::array<AcRise, kAcRises> g_ac_rises;
std::atomic<std::uint32_t> g_ac_rise_next{0};
std::array<std::atomic<std::uintptr_t>, 4> g_ac_watch{};  // host addresses: AC of each player, then their ceilings
std::array<std::atomic<std::uint32_t>, 4> g_ac_last{};
std::atomic<const std::uint8_t*> g_ac_base{nullptr};

#if defined(_WIN32)
LONG CALLBACK acWatchHandler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD64 hits = info->ContextRecord->Dr6 & 0xfu;
    if (hits == 0u) return EXCEPTION_CONTINUE_SEARCH;
    // Slots 0 and 1: AC, rises by 1 recorded. Slots 2 and 3: the AC ceiling (+0x6efc), every change recorded.
    for (std::uint32_t j = 0; j < 4u; j++) {
        const std::uintptr_t at = g_ac_watch[j].load();
        if ((hits & (1u << j)) == 0u || at == 0u) continue;
        std::uint32_t raw = 0;
        std::memcpy(&raw, reinterpret_cast<const void*>(at), sizeof raw);
        const std::uint32_t value = std::byteswap(raw);
        const std::uint32_t before = g_ac_last[j].exchange(value);
        if (j < 2u ? value != before + 1u : value == before) continue;
        const std::uint32_t index = g_ac_rise_next.fetch_add(1u);
        AcRise& rise = g_ac_rises[index % kAcRises];
        rise.player = j % 2u + 1u;
        rise.ceiling = j >= 2u;
        rise.before = before;
        rise.after = value;
        rise.trace = {};
        rise.callers = {};
        rise.lr = 0u;
        if (const Tox2PpuContext* ctx = tox2::fatalContext()) {
            rise.lr = static_cast<std::uint32_t>(ctx->lr);
            for (std::uint32_t i = 0; i < rise.trace.size(); i++) {
                rise.trace[i] = ctx->trace[(ctx->trace_pos - rise.trace.size() + i) & (kTox2TraceSize - 1)];
            }
            std::array<tox2::GuestFrame, 6> frames{};
            const std::size_t count = tox2::walkGuestStack(*ctx, g_ac_base.load(), frames.data(), frames.size());
            for (std::size_t i = 0; i < count; i++) rise.callers[i] = frames[i].lr;
        }
        rise.seq.store(index + 1u);
    }
    info->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Sets debug registers 0 and 1 on every thread of the process from a helper thread (a thread cannot change its own
// debug registers while it runs). The helper takes no locks and allocates nothing while threads are suspended.
void armAcWatch(const std::array<std::uintptr_t, 4>& at) {
    static std::once_flag handler;
    std::call_once(handler, [] { AddVectoredExceptionHandler(1, &acWatchHandler); });
    std::thread([at] {
        const DWORD self = GetCurrentThreadId();
        const DWORD pid = GetCurrentProcessId();
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof entry;
        for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) continue;
            const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE,
                                             entry.th32ThreadID);
            if (thread == nullptr) continue;
            if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                CONTEXT context{};
                context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (GetThreadContext(thread, &context)) {
                    // Slot n: local enable bit 2n, write-only (01) and 4 bytes (11) in bits 16+4n.
                    context.Dr7 &= ~DWORD64{0xffff00ffu};
                    context.Dr0 = at[0];
                    context.Dr1 = at[1];
                    context.Dr2 = at[2];
                    context.Dr3 = at[3];
                    for (std::uint32_t n = 0; n < 4u; n++) {
                        if (at[n] != 0u) context.Dr7 |= (DWORD64{1} << (2u * n)) | (DWORD64{0xd} << (16u + 4u * n));
                    }
                    SetThreadContext(thread, &context);
                }
                ResumeThread(thread);
            }
            CloseHandle(thread);
        }
        CloseHandle(snapshot);
    }).join();
}
#else
void armAcWatch(const std::array<std::uintptr_t, 4>&) {}
#endif

bool acProbeWanted() {
    static const bool wanted = [] {
        const char* value = std::getenv("TOX2_PVP_ACPROBE");
        return value != nullptr && value[0] == '1';
    }();
    return wanted;
}

// Attacks each player has made: one each time their AC goes down (every attack and arte spends AC). Combo scaling
// counts attacks with it, so all hits of one multi-hit arte are scaled alike.
std::array<std::uint32_t, 2> g_attacks{};

// Versus combo damage scaling (core/combo_scaling.h): a design draft under test, so only with TOX2_COMBO_SCALING=1.
bool comboScalingWanted() {
    static const bool wanted = [] {
        const char* value = std::getenv("TOX2_COMBO_SCALING");
        return value != nullptr && value[0] == '1';
    }();
    return wanted;
}

// Hits of the combo on screen (the game's combo counter, +0x140), read each Local VS frame by the HUD code; 0 when the
// counter is not found.
std::uint32_t g_combo_hits = 0u;

}  // namespace

void tox2ActorWatchHook(Tox2PpuContext* ctx, uint8_t* base, uint32_t addr) {
    constexpr std::uint32_t kActorBytes = 0x548;
    constexpr std::uint32_t kActorWords = kActorBytes / 4;
    constexpr std::uint32_t kSubBytes = 0x100;
    constexpr std::uint32_t kSubWords = kSubBytes / 4;
    constexpr std::uint32_t kLogBudget = 8;
    struct DiffWatch {
        std::array<std::uint32_t, kActorWords> prev{};
        std::array<std::uint32_t, kActorWords> changes{};
        bool seen = false;
    };
    struct DiffLine {
        std::uint32_t object, offset, before, after, n;
        bool sub;
    };
    const std::uint32_t actor = (std::uint32_t)ctx->gpr[3];
    // The actor can sit in any of the guest's RAM regions (the battle heap is not in main
    // memory), so the range check accepts all three; the first raw sightings are logged
    // before the check so a wrong guess shows the real addresses instead of silence.
    auto rangeOk = [](std::uint32_t p, std::uint32_t bytes) {
        if ((p & 3u) != 0) return false;
        const tox2::GuestRegion regions[3] = {tox2::kMainRegion, tox2::kUser1mRegion, tox2::kUser64kRegion};
        for (const tox2::GuestRegion& region : regions) {
            if (p >= region.begin && p <= region.end - bytes) return true;
        }
        return false;
    };
    {
        static std::mutex rawMutex;
        static std::uint32_t rawSeen[2] = {};
        const std::lock_guard<std::mutex> lock(rawMutex);
        std::uint32_t& seen = rawSeen[addr == 0x00092280u ? 0 : 1];
        if (seen < 4) {
            seen++;
            tox2::logInfo("ACTOR RAW: fn 0x{:x} r3 0x{:x}", addr, actor);
        }
    }
    if (!rangeOk(actor, 4)) return;
    static std::mutex mutex;
    static std::unordered_map<std::uint32_t, DiffWatch> actorWatch;
    static std::unordered_map<std::uint32_t, DiffWatch> subWatch;
    // The watch runs at the per-actor frame update: the tick above it never reaches this
    // hook (its generated body carries no entry macro), while the update entry is proven
    // live and receives the same actor pointer.
    if (addr != 0x00092280u || !rangeOk(actor, kActorBytes)) return;
    // Vanilla (the story game) skips everything below: the PvP rules and the research watches. The side-marker
    // overrides and the AC flags stay at their zero defaults, so the generated hooks behave as the original game.
    if (!tox2::versusMode()) return;
    // PvP mode. Every battle actor reaches this update and sits in one table at 0x800 strides from
    // player 1's actor (slot 0, controller index 0 at +0x30): the other party members, then the
    // spawned enemies. Design from hostile-jude-v3 (recon steps 44-46):
    //   Hostile (F3 for slot 1, or the overlay for slots 1-3): the party member gets the side marker
    //       +0x34 = 1 (0 on party, 1 on enemies) and loses the party bit 0x2 of +0x278, every frame.
    //       Side-marker reads listed in pvp-pad-sites.txt report 0 for him (see tox2PvpSide), so a
    //       human on his controller keeps control and artes while targeting and hit checks see an
    //       enemy. Off writes +0x34 = 0 and sets the bit back once.
    //   Freeze (F4 or the overlay): spawned enemies are frozen by clearing the tick byte +0x29: the
    //       per-actor tick runs the full update only while it is nonzero. They are not killed,
    //       because the battle ends the moment the spawned enemies die. Actors are classified when
    //       first seen with a faction word, before PvP can make a party member look like an enemy;
    //       off restores each saved byte.
    {
        constexpr std::uint32_t kSlotStride = 0x800u;
        constexpr std::uint32_t kSlots = 16u;
        constexpr std::uint32_t kSideBit = 0x2u;
        static std::mutex pvpMutex;
        static std::uint32_t slotBase = 0;
        static std::array<std::uint32_t, kSlots> lastFaction{};
        static std::array<std::uint8_t, kSlots> role{};  // 0 unknown, 1 party, 2 enemy
        // Local VS: a fighter that belongs to another party slot (Elize's Teepo, actor+0x540 = the owner's actor) gets
        // the owner's slot here, kNoOwner otherwise. It takes a party slot of its own right after its owner, so player
        // 2 moves one slot on when player 1 brings one, and it joins its owner's side instead of being shrunk away.
        static constexpr std::uint32_t kNoOwner = 0xffu;
        static std::array<std::uint32_t, tox2::kPvpPartySlots> ownerSlot = [] {
            std::array<std::uint32_t, tox2::kPvpPartySlots> none{};
            none.fill(kNoOwner);
            return none;
        }();
        static std::array<std::uint8_t, kSlots> savedTick{};
        static std::array<bool, kSlots> frozen{};
        // Hide: logic position and model-node height before the move.
        static std::array<std::array<std::uint32_t, 3>, kSlots> hiddenFrom{};
        static std::array<std::uint32_t, kSlots> hideFrames{};  // nonzero while hidden
        // Each enemy's position when it was classified, before it moved: Local VS puts player 2 there.
        static std::array<std::array<std::uint32_t, 3>, kSlots> spawnAt{};
        static std::array<std::uint32_t, kSlots> hiddenNode{};
        static std::array<std::uint32_t, kSlots> hiddenNodeY{};
        static std::array<bool, tox2::kPvpPartySlots> applied{};
        static std::array<bool, tox2::kPvpPartySlots> sidelined{};
        static std::array<std::uint8_t, tox2::kPvpPartySlots> sidelineTick{};
        // Controller index (+0x30) each party slot had when classified; 0xff until then.
        static std::array<std::uint32_t, tox2::kPvpPartySlots> originalPad{};
        // Balance: HP and the highest TP of each party slot on the last frame, and which status objects were logged.
        static std::array<std::uint32_t, tox2::kPvpPartySlots> lastHp{};
        static std::array<std::uint32_t, tox2::kPvpPartySlots> topTp{};
        static std::array<bool, tox2::kPvpPartySlots> statusLogged{};
        // Even stats: the status object whose stats were replaced, and its own values to put back.
        static constexpr std::array<std::uint32_t, 12> kStatOffsets = {0x34u, 0x38u, 0x3cu, 0x40u, 0x44u, 0x48u,
                                                                       0xacu, 0xb0u, 0xb4u, 0xb8u, 0xbcu, 0xc0u};
        // Rounds: each player's highest HP this battle (the refill without a limit), when a knocked-out player is
        // revived, and whether a refill frame has run.
        static std::array<std::uint32_t, tox2::kPvpPartySlots> topHp{};
        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> reviveAt{};
        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> reviveCheck{};
        static std::array<std::uint32_t, tox2::kPvpPartySlots> reviveTries{};  // Life Bottles resent after a failure
        static std::array<bool, tox2::kPvpPartySlots> wasDown{};
        static std::array<bool, tox2::kPvpPartySlots> koLatch{};  // a player knocked out and not yet standing
        static std::uint32_t fleeObject = 0;      // Local VS: the battle's flee object, see the flee below
        static std::uint32_t hudHiddenCount = 0;  // Local VS: game HUD objects made transparent last frame
        static std::uint32_t recallChanceAt = 0;  // Local VS: Recall's chance in the skill table, see below
        static std::uint32_t recallChanceSaved = 0;
        static std::array<bool, tox2::kPvpPartySlots> reviveRequested{};  // Local VS: stand-up asked, not seen yet
        static std::array<bool, tox2::kPvpPartySlots> loserFrozen{};      // Local VS: K.O.'d loser held still
        static std::array<std::uint8_t, tox2::kPvpPartySlots> loserTick{};
        static std::array<bool, tox2::kPvpPartySlots> tpHeld{};  // Local VS: TP kept during the round intro
        static std::array<std::uint32_t, tox2::kPvpPartySlots> tpHeldAt{};
        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> fallbackAt{};
        static std::array<bool, tox2::kPvpPartySlots> stoodUpRefilled{};
        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots>
                koSince{};                     // when KO'd  // Local VS: full HP given after this revive
        static std::int32_t backOffPort = -1;  // pad of the winner while the back-off runs
        static std::chrono::steady_clock::time_point backOffStart{};
        static std::uint32_t backOffRunner = 0;  // winner's actor while the back-off runs
        static std::uint32_t backOffFrom = 0;    // loser's actor, the point the winner runs away from
        static tox2::BackOffSteer backOffSteer;
        static bool roundResetSeen = false;
        static bool roundTpDue = false;  // a round ended: both players get kRoundTp
        constexpr std::uint32_t kRoundTp = 30;
        static std::uint32_t evenStatsOwner = 0;
        static std::array<std::uint32_t, 12> savedStats{};
        const std::lock_guard<std::mutex> lock(pvpMutex);
        // A new battle: an actor with controller index 0 outside the current table. Inside it, index 0
        // may sit on any party slot, because controller 1 can be moved to another member.
        const bool inTable = slotBase != 0u && actor >= slotBase && actor < slotBase + kSlots * kSlotStride;
        if (tox2Read32(base, actor + 0x30u) == 0u && (tox2::takePvpNewBattle() || !inTable)) {
            slotBase = actor;
            lastFaction = {};
            role = {};
            ownerSlot.fill(kNoOwner);
            frozen = {};
            hideFrames = {};
            applied = {};
            sidelined = {};
            originalPad.fill(0xffu);
            lastHp = {};
            topTp = {};
            statusLogged = {};
            evenStatsOwner = 0;
            topHp = {};
            reviveAt = {};
            reviveCheck = {};
            reviveTries = {};
            wasDown = {};
            koLatch = {};
            reviveRequested = {};
            loserFrozen = {};
            fallbackAt = {};
            backOffPort = -1;
            tox2::detail::g_pvp_forced_port.store(-1);
            for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) tox2_pvp_pad_actors[k] = 0u;
            tox2::logInfo("PVP: slot base 0x{:x} (player 1)", slotBase);
        }
        // Local VS: the skill Recall (id 0x90) stands a knocked-out fighter up when fn_59c00 rolls 0..99 under the
        // skill table's chance (40) at the knock-out hit, once per battle: the roll needs actor+0x1a0 bit 0x40000
        // clear, and a success sets it (flag 0x92). The duel sets the chance to 100 and clears the flag on standing
        // fighters, so it works every round; the loser is frozen from the K.O. until both are back at their starts, so
        // they stand up there. The first battle frame outside Local VS puts the chance back. The table is found from
        // 0x10bcb20: header = *(*(0x10bcb20) + 0x4c), entries at header + *header, *(header + 4) of them, 0x9c bytes
        // each, id first, chance at +0x14 (fn_54ca04).
        if (actor == slotBase) {
            constexpr std::uint32_t kRecall = 0x90u;
            constexpr std::uint32_t kSkillTableRoot = 0x010bcb20u;
            constexpr std::uint32_t kEntryBytes = 0x9cu;
            const bool duel = tox2::pvpLocalVsDuel();
            if (recallChanceAt == 0u && duel) {
                const std::uint32_t root = tox2Read32(base, kSkillTableRoot);
                const std::uint32_t header = root != 0u && tox2::process().memory.isCommitted(root + 0x4cu, 4u)
                                                     ? tox2Read32(base, root + 0x4cu)
                                                     : 0u;
                if (header != 0u && tox2::process().memory.isCommitted(header, 8u)) {
                    const std::uint32_t first = header + tox2Read32(base, header);
                    const std::uint32_t count = tox2Read32(base, header + 4u);
                    if (count < 4096u && tox2::process().memory.isCommitted(first, count * kEntryBytes)) {
                        for (std::uint32_t i = 0; i < count; ++i) {
                            const std::uint32_t entry = first + i * kEntryBytes;
                            if (tox2Read32(base, entry) == kRecall) {
                                recallChanceAt = entry + 0x14u;
                                recallChanceSaved = tox2Read32(base, recallChanceAt);
                                tox2Write32(base, recallChanceAt, 100u);
                                tox2::logInfo("PVP: Local VS, Recall chance {} -> 100", recallChanceSaved);
                                break;
                            }
                        }
                    }
                }
            } else if (recallChanceAt != 0u && !duel) {
                tox2Write32(base, recallChanceAt, recallChanceSaved);
                tox2::logInfo("PVP: Recall chance back to {}", recallChanceSaved);
                recallChanceAt = 0u;
            }
            for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; ++k) {
                const std::uint32_t fighter = slotBase + k * kSlotStride;
                if (!rangeOk(fighter, kActorBytes)) continue;
                const std::uint32_t word = tox2Read32(base, fighter + 0x28u);
                // The K.O.'d loser: no tick (+0x29) until the round flow lets them stand up, or the duel ends.
                if (loserFrozen[k] && !duel) {
                    tox2Write32(base, fighter + 0x28u, (word & 0xff00ffffu) | (std::uint32_t{loserTick[k]} << 16));
                    loserFrozen[k] = false;
                } else if (loserFrozen[k] && (word & 0x00ff0000u) != 0u) {
                    tox2Write32(base, fighter + 0x28u, word & 0xff00ffffu);
                }
                if (!duel || loserFrozen[k]) continue;
                const std::uint32_t status = tox2Read32(base, fighter + 0x4cu);
                const bool player = k == tox2::pvpPlayer1Slot() || k == tox2::pvpPlayer2Slot();
                const bool standing = player && status != 0u && rangeOk(status, 0x20u) &&
                                      tox2Read32(base, status + 0x10u) != 0u &&
                                      (tox2Read32(base, fighter + 0x198u) & 0x2000000u) == 0u;
                const std::uint32_t flags = tox2Read32(base, fighter + 0x1a0u);
                if (standing && (flags & 0x40000u) != 0u) tox2Write32(base, fighter + 0x1a0u, flags & ~0x40000u);
            }
        }
        if (actor == slotBase) {
            // Local VS: the game's own battle HUD parts that the Versus HUD replaces or that do not apply are made
            // transparent. 0x10d3df8 holds the battle scene (BTL::CScene); scene+0x74 is the interface manager
            // (BTL::CInterface, vtable 0x10555c0), which holds each part: +0x98 party plates (CInterfacePartyStatus),
            // +0xa4 arte names (CInterfaceMagicArtsInfo), +0xb0 link gauge (CInterfaceCSGauge), +0xcc transformation
            // gauge (CInterfaceTransGauge). Each interface object's tree node is at +4 (payload at node+0, first
            // child at node+0x24, next sibling at node+0x28); a BTL::CTask payload (vtable 0x1054348) leads on to
            // its own node at +4. Interface objects (vtables 0x1055600..0x1056a00) keep a colour at +0x3c..+0x48 and
            // an animated one at +0x54..+0x60 (fn_19ab1c fades +0x60); both alphas are written 0 every frame, so
            // the parts keep updating but are not seen. Leaving the duel writes 1 back.
            constexpr std::uint32_t kSceneRef = 0x010d3df8u;
            constexpr std::uint32_t kInterfaceVtable = 0x010555c0u;
            constexpr std::uint32_t kTaskVtable = 0x01054348u;
            constexpr std::array<std::uint32_t, 4> kHiddenParts{0x98u, 0xa4u, 0xb0u, 0xccu};
            const bool hide = tox2::pvpLocalVsDuel();
            if (hide || hudHiddenCount != 0u) {
                const std::uint32_t scene = tox2Read32(base, kSceneRef);
                std::uint32_t manager = 0u;
                if (scene != 0u && tox2::process().memory.isCommitted(scene, 0x80u)) {
                    const std::uint32_t m = tox2Read32(base, scene + 0x74u);
                    if (m != 0u && tox2::process().memory.isCommitted(m, 0xd0u) &&
                        tox2Read32(base, m) == kInterfaceVtable)
                        manager = m;
                }
                const std::uint32_t alpha = hide ? 0u : 0x3f800000u;
                std::uint32_t touched = 0u;
                std::array<std::uint32_t, 64> stack{};
                std::size_t depth = 0;
                for (std::size_t i = 0; manager != 0u && i < kHiddenParts.size(); ++i) {
                    const std::uint32_t part = tox2Read32(base, manager + kHiddenParts[i]);
                    if (part == 0u || !tox2::process().memory.isCommitted(part, 8u)) continue;
                    stack[depth++] = tox2Read32(base, part + 4u);
                    std::uint32_t visited = 0u;
                    while (depth != 0u && visited < 600u) {
                        const std::uint32_t node = stack[--depth];
                        if (node == 0u || !tox2::process().memory.isCommitted(node, 0x30u)) continue;
                        ++visited;
                        const std::uint32_t payload = tox2Read32(base, node);
                        if (payload != 0u && tox2::process().memory.isCommitted(payload, 0x64u)) {
                            const std::uint32_t vtable = tox2Read32(base, payload);
                            if (vtable >= 0x01055600u && vtable < 0x01056a00u) {
                                tox2Write32(base, payload + 0x48u, alpha);
                                tox2Write32(base, payload + 0x60u, alpha);
                                ++touched;
                            } else if (vtable == kTaskVtable && depth < stack.size()) {
                                stack[depth++] = tox2Read32(base, payload + 4u);
                            }
                        }
                        const std::uint32_t sibling = tox2Read32(base, node + 0x28u);
                        const std::uint32_t child = tox2Read32(base, node + 0x24u);
                        if (sibling != 0u && depth < stack.size() && node != tox2Read32(base, part + 4u))
                            stack[depth++] = sibling;
                        if (child != 0u && depth < stack.size()) stack[depth++] = child;
                    }
                    depth = 0;
                }
                // The combo counter (BTL::CInterfaceHitCounter, manager +0xb4, vtable 0x1056258) shows the party's
                // combo (yellow) and the enemy's (purple) in one place at the right; +0x148 is 1 while it counts the
                // enemy's. Its draw code (fn_153328) places the text from a layout table that only the counter's
                // own functions use: the pointer at 0x10b10e0, base position (640, 360) at +4/+8 and each line's
                // offset after it, read every frame. That places the hit count; the damage line's right edge is a
                // shared constant 544.0 (0xe5c9b4) reached through the counter's own reference at 0x10b116c. In a
                // duel, for the party's count, the base moves 904 to the left and the reference points at the
                // constant -360.0 (0xe5c97c, 544 - 904) instead, so both lines show on the attacker's side; leaving
                // the duel puts both back.
                constexpr std::uint32_t kHitCounterVtable = 0x01056258u;
                constexpr std::uint32_t kComboLayoutRef = 0x010b10e0u;
                constexpr std::uint32_t kComboBaseX = 0x44200000u;  // 640.0f, the game's own
                constexpr std::uint32_t kComboLeftX = 0xc3840000u;  // -264.0f: 904 to the left
                constexpr std::uint32_t kComboDamageRef = 0x010b116cu;
                constexpr std::uint32_t kComboDamageRight = 0x00e5c9b4u;  // 544.0f
                constexpr std::uint32_t kComboDamageLeft = 0x00e5c97cu;   // -360.0f
                constexpr std::uint32_t kMinus360 = 0xc3b40000u;
                static int comboSide = -1;
                const std::uint32_t counter = manager != 0u ? tox2Read32(base, manager + 0xb4u) : 0u;
                const std::uint32_t layout = tox2Read32(base, kComboLayoutRef);
                g_combo_hits = 0u;
                if (counter != 0u && tox2::process().memory.isCommitted(counter, 0x150u) &&
                    tox2Read32(base, counter) == kHitCounterVtable && layout != 0u &&
                    tox2::process().memory.isCommitted(layout, 0x30u)) {
                    // fn_153328 prints +0x140 as the hit count ("1 Hit" when it is 1) and +0x13c as the damage.
                    g_combo_hits = tox2Read32(base, counter + 0x140u);
                    const bool enemy = tox2Read32(base, counter + 0x148u) != 0u;
                    const bool left = hide && !enemy;
                    const std::uint32_t x = tox2Read32(base, layout + 4u);
                    // Only the two known values are replaced, in case the table is ever something else.
                    const std::uint32_t damage = tox2Read32(base, kComboDamageRef);
                    if ((x == kComboBaseX || x == kComboLeftX) &&
                        (damage == kComboDamageRight || damage == kComboDamageLeft) &&
                        tox2Read32(base, kComboDamageLeft) == kMinus360) {
                        tox2Write32(base, layout + 4u, left ? kComboLeftX : kComboBaseX);
                        tox2Write32(base, kComboDamageRef, left ? kComboDamageLeft : kComboDamageRight);
                    }
                    if (static_cast<int>(left) != comboSide) {
                        tox2::logInfo("PVP: combo counter on the {} (enemy count {}, base x {:#x})",
                                      left ? "left" : "right", enemy, x);
                        comboSide = static_cast<int>(left);
                    }
                }
                // The battle menu names the arena's hidden enemy (Alest Chirpee, the desert encounter's monster) in
                // its target plate. Its name is one entry of the loaded unit name table, key and value side by side;
                // in a duel the value's first byte is set to 0 (an empty name) and put back after. The table is found
                // once per duel by a scan of 0x32000000..0x34000000, where the game loads its text tables.
                {
                    static std::uint32_t hiddenName = 0u;  // address of the name while blanked
                    static std::uint8_t hiddenFirst = 0u;
                    static bool searched = false;
                    constexpr std::string_view kNeedle{"MON_CHN_006_NAME\0Alest Chirpee", 30};
                    constexpr std::uint32_t kNameOffset = 17u;  // past "MON_CHN_006_NAME" and its 0
                    if (hide && hiddenName == 0u && !searched) {
                        searched = true;
                        const tox2::GuestMemory& memory = tox2::process().memory;
                        for (std::uint32_t page = 0x32000000u; page < 0x34000000u && hiddenName == 0u;
                             page += 0x10000u) {
                            if (!memory.isCommitted(page, 0x10000u + 64u)) continue;
                            const std::string_view data(reinterpret_cast<const char*>(base + page), 0x10000u + 48u);
                            const std::size_t at = data.find(kNeedle);
                            if (at != std::string_view::npos && at < 0x10000u) {
                                hiddenName = page + static_cast<std::uint32_t>(at) + kNameOffset;
                                hiddenFirst = tox2Read8(base, hiddenName);
                                tox2Write8(base, hiddenName, 0u);
                                tox2::logInfo("PVP: Local VS, arena enemy name hidden at 0x{:x}", hiddenName);
                            }
                        }
                        if (hiddenName == 0u) tox2::logInfo("PVP: Local VS, arena enemy name not found");
                    }
                    if (!hide) {
                        if (hiddenName != 0u && tox2Read8(base, hiddenName) == 0u) {
                            tox2Write8(base, hiddenName, hiddenFirst);
                            tox2::logInfo("PVP: arena enemy name shown again");
                        }
                        hiddenName = 0u;
                        searched = false;
                    }
                }
                if (hide && touched != hudHiddenCount)
                    tox2::logInfo("PVP: Local VS, {} game HUD objects made transparent", touched);
                if (!hide && hudHiddenCount != 0u) tox2::logInfo("PVP: game HUD shown again");
                hudHiddenCount = hide ? touched : 0u;
            }
        }
        if (actor == slotBase && tox2::pvpLocalVsDuel()) {
            // Select double tap (seen by the pad code): the mode moves one step, Semi-Auto -> Manual -> Auto, as the
            // game does with its party plates shown. Two frames are given for the game's own change; when the mode
            // moved in that time nothing is written, so a tap is never counted twice.
            static std::array<int, 4> previous{-1, -1, -1, -1};
            static std::array<int, 4> pending{};
            static std::array<int, 4> before{-1, -1, -1, -1};
            // Local VS: the modes picked on the select screen hold for the whole match (part of its agreed start for
            // online play); whatever changes one is undone. Training leaves them free.
            static std::array<int, 2> locked{-1, -1};
            if (tox2::pvpTraining()) locked = {-1, -1};
            for (std::uint32_t port = 0; port < 2u; ++port) {
                const int held = controlModeOf(base, port);
                if (locked[port] >= 0 && held >= 0 && held != locked[port]) {
                    tox2Write32(base, controlModeRecord(base, port) + 0x08u, static_cast<std::uint32_t>(locked[port]));
                    previous[port] = locked[port];
                    tox2::logInfo("VERSUS: controller {} control mode {} put back to {} (locked for the match)",
                                  port + 1, held, locked[port]);
                }
            }
            for (std::uint32_t port = 0; port < 2u; ++port) {
                // The mode picked on the select screen, written once at the start of the duel.
                const int wanted = tox2::takeStartControlMode(port);
                if (wanted < 0) continue;
                const int now = controlModeOf(base, port);
                if (now < 0) {
                    tox2::keepStartControlMode(port, wanted);
                    continue;
                }
                if (now != wanted)
                    tox2Write32(base, controlModeRecord(base, port) + 0x08u, static_cast<std::uint32_t>(wanted));
                previous[port] = wanted;
                if (!tox2::pvpTraining()) locked[port] = wanted;
                tox2::logInfo("VERSUS: controller {} starts in control mode {} (was {})", port + 1, wanted, now);
            }
            for (std::uint32_t port = 0; port < 4u; ++port) {
                const int mode = controlModeOf(base, port);
                if (tox2::takeControlModeAdvance(port)) {
                    pending[port] = 2;
                    before[port] = previous[port] >= 0 ? previous[port] : mode;
                }
                if (pending[port] > 0 && --pending[port] == 0 && mode >= 0 && mode == before[port]) {
                    const int next = (mode + 1) % 3;
                    tox2Write32(base, controlModeRecord(base, port) + 0x08u, static_cast<std::uint32_t>(next));
                    tox2::logInfo("VERSUS: controller {} control mode {} -> {}", port + 1, mode, next);
                }
                previous[port] = mode;
            }
        }
        if (actor == slotBase && tox2::pvpLocalVsDuel()) {
            // Local VS: fleeing fills its bar three times as fast. The game keeps the flee object's +0x20 at
            // 0x10d3e0c, and +0x20 itself holds 0x01054fd0; +0x40 counts frames and +0x44 seconds since the flee
            // started, and the bar at +0xa0 is the seconds times 0.207, full at 1.0 (about 4.8 s). Each frame adds
            // two more frames.
            constexpr std::uint32_t kFleeObjectRef = 0x010d3e0cu;
            constexpr std::uint32_t kFleeType = 0x01054fd0u;
            constexpr std::uint32_t kExtraFrames = 2;
            fleeObject = 0u;
            const std::uint32_t ref = tox2Read32(base, kFleeObjectRef);
            if (ref >= 0x20u && tox2::process().memory.isCommitted(ref - 0x20u, 0x100u) &&
                tox2Read32(base, ref) == kFleeType) {
                fleeObject = ref - 0x20u;
            }
            // The flee ends the battle: player 1 goes back to their own start (see duelStart) so the field puts the
            // party leader where they were before the battle. Kept there on every frame of the flee: moved once at its
            // start, the flee's run carried the leader off, and the field put them next to enemies, which started a
            // new battle (2026-12-20).
            // The flee object is there from the battle's start; its bar (+0xa0) only fills while the flee runs.
            // The hold stops just before the bar is full, so no move is still queued when the battle ends.
            static bool returned = false;
            const float flee_bar = fleeObject != 0u ? std::bit_cast<float>(tox2Read32(base, fleeObject + 0xa0u)) : 0.0f;
            const bool fleeing = flee_bar > 0.0f && flee_bar < 0.9f;
            if (flee_bar >= 0.99f) tox2::setPvpFleeFinished();
            if (!fleeing) {
                returned = false;
            } else {
                const std::uint32_t p1 = tox2::pvpPlayer1Slot();
                tox2::requestActorMove(slotBase + p1 * kSlotStride, spawnAt[p1]);
                if (!returned) tox2::logInfo("PVP: Local VS, flee: player 1 held at their own start");
                returned = true;
            }
            if (fleeObject != 0u) {
                const float bar = std::bit_cast<float>(tox2Read32(base, fleeObject + 0xa0u));
                const float seconds = std::bit_cast<float>(tox2Read32(base, fleeObject + 0x44u));
                if (bar > 0.0f && bar < 1.0f && seconds > 0.05f) {
                    const float rate = bar / seconds;
                    const float later = seconds + static_cast<float>(kExtraFrames) / 60.0f;
                    tox2Write32(base, fleeObject + 0x40u, tox2Read32(base, fleeObject + 0x40u) + kExtraFrames);
                    tox2Write32(base, fleeObject + 0x44u, std::bit_cast<std::uint32_t>(later));
                    tox2Write32(base, fleeObject + 0xa0u, std::bit_cast<std::uint32_t>(std::min(1.0f, rate * later)));
                }
            }
        }
        // Local VS: player 1's start, on the line from the enemy's start (player 2's) to player 1's own start, at
        // most kStartDistance from player 2. The game's own starts put casters (Elize, Rowen) further back, in a corner
        // of the arena, so without this the distance depends on the character. Positions are floats at
        // +0xe8/+0xec/+0xf0 (x/y/z); y is kept, the distance is measured on x and z. The field puts the party leader
        // back where they stood in battle, so the flee moves player 1 back to their own start.
        constexpr float kStartDistance = 500.0f;  // the melee start (Ludger, Jude); Elize starts at 1128
        auto duelStart = [&](std::uint32_t p1, std::uint32_t enemyK) {
            std::array<std::uint32_t, 3> at = spawnAt[p1];
            const float ex = std::bit_cast<float>(spawnAt[enemyK][0]);
            const float ez = std::bit_cast<float>(spawnAt[enemyK][2]);
            const float dx = std::bit_cast<float>(at[0]) - ex;
            const float dz = std::bit_cast<float>(at[2]) - ez;
            const float distance = std::sqrt(dx * dx + dz * dz);
            if (distance > kStartDistance) {
                const float scale = kStartDistance / distance;
                at[0] = std::bit_cast<std::uint32_t>(ex + dx * scale);
                at[2] = std::bit_cast<std::uint32_t>(ez + dz * scale);
            }
            tox2::logInfo("PVP: Local VS, start distance {:.2f} -> {:.2f}", distance,
                          std::min(distance, kStartDistance));
            return at;
        };
        if (actor == slotBase) {
            const std::uint32_t vtable = tox2Read32(base, slotBase);
            for (std::uint32_t k = 0; k < kSlots; k++) {
                const std::uint32_t slot = slotBase + k * kSlotStride;
                if (!rangeOk(slot, kActorBytes)) break;
                const std::uint32_t faction = tox2Read32(base, slot + 0x278u);
                if ((faction & ~1u) != (lastFaction[k] & ~1u)) {
                    tox2::logInfo("PVP SLOT: {} 0x{:x} faction 0x{:x} -> 0x{:x} side {}", k, slot, lastFaction[k],
                                  faction, tox2Read32(base, slot + 0x34u));
                }
                lastFaction[k] = faction;
                if (role[k] == 0u && faction != 0u && tox2Read32(base, slot) == vtable) {
                    // A companion in the battle changes the low faction bits (the enemy is 0x10000002 with Teepo,
                    // 0x10000001 without), so Local VS goes by the side word alone.
                    const bool enemySide = tox2Read32(base, slot + 0x34u) == 1u &&
                                           ((faction & kSideBit) == 0u || tox2::pvpLocalVsBattle());
                    role[k] = (k >= 2u && enemySide) ? 2u : 1u;
                    tox2::logInfo("PVP: slot {} 0x{:x} classified {}", k, slot, role[k] == 2u ? "enemy" : "party");
                    for (std::uint32_t a = 0; a < 3; a++) spawnAt[k][a] = tox2Read32(base, slot + 0xe8u + a * 4u);
                    // Slot 0 is classified first. A companion has faction 0 and is never classified itself, so the
                    // owners are read for every party slot here, before player 2 is placed or made hostile. A battle
                    // without a companion puts player 2 back on slot 1.
                    if (tox2::pvpLocalVsBattle() && k == 0u) {
                        for (std::uint32_t c = 1; c < tox2::kPvpPartySlots; c++) {
                            const std::uint32_t owner = tox2Read32(base, slotBase + c * kSlotStride + 0x540u);
                            for (std::uint32_t o = 0; o < tox2::kPvpPartySlots; o++) {
                                if (o != c && owner == slotBase + o * kSlotStride) ownerSlot[c] = o;
                            }
                            if (ownerSlot[c] != kNoOwner) {
                                tox2::logInfo("PVP: Local VS, slot {} belongs to slot {}", c, ownerSlot[c]);
                            }
                        }
                        tox2::setPvpPlayer2Slot(ownerSlot[1] == tox2::pvpPlayer1Slot() ? 2u : 1u);
                        tox2::logInfo("PVP: Local VS, player 2 on slot {}", tox2::pvpPlayer2Slot());
                    }
                    const bool companion = k < tox2::kPvpPartySlots && ownerSlot[k] != kNoOwner;
                    const bool player = k == tox2::pvpPlayer1Slot() || k == tox2::pvpPlayer2Slot();
                    if (tox2::pvpLocalVsBattle() && !player && !companion) {
                        // Moving it below the arena does not hold (the ground step puts it back), so it is shrunk out
                        // of sight; it stays in the battle, which would end at once without an enemy.
                        tox2::requestActorShrink(slot);
                        tox2::logInfo("PVP: Local VS, slot {} shrunk out of sight", k);
                    }
                    // The first enemy's start is player 2's, from the first frame, across from player 1.
                    // Each battle classifies slot 0 first: a new battle places player 2 again.
                    static bool p2_started = false;
                    if (k == 0u || !tox2::pvpLocalVsBattle()) p2_started = false;
                    if (tox2::pvpLocalVsBattle() && role[k] == 2u && !p2_started) {
                        tox2::requestActorMove(slotBase + tox2::pvpPlayer2Slot() * kSlotStride, spawnAt[k], slot);
                        const std::uint32_t p1 = tox2::pvpPlayer1Slot();
                        tox2::requestActorMove(slotBase + p1 * kSlotStride, duelStart(p1, k), slot, true);
                        tox2::logInfo("PVP: Local VS, player 2 starts at enemy {}'s start, facing its way", k);
                        p2_started = true;
                    }
                    if (role[k] == 1u && k < tox2::kPvpPartySlots) originalPad[k] = tox2Read32(base, slot + 0x30u);
                }
            }
            // Controllers: start from the indices the game gave each party slot (0-3 by slot), then
            // swap so the slot chosen for controller 1 holds index 0 and the one for controller 2
            // holds index 1. The game routes each port to the actor holding its index.
            {
                bool known = true;
                for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                    if (role[k] == 1u && originalPad[k] == 0xffu) known = false;
                }
                if (known && role[0] == 1u) {
                    std::array<std::uint32_t, tox2::kPvpPartySlots> want = originalPad;
                    auto give = [&](std::uint32_t slotIndex, std::uint32_t index) {
                        if (role[slotIndex] != 1u) return;
                        bool held = false;
                        for (std::uint32_t j = 0; j < tox2::kPvpPartySlots; j++) {
                            if (want[j] == index && role[j] == 1u) {
                                std::swap(want[j], want[slotIndex]);
                                held = true;
                            }
                        }
                        // An index no member holds (a party of two has no 3) is taken directly.
                        if (!held) want[slotIndex] = index;
                    };
                    give(tox2::pvpPlayer1Slot(), 0u);
                    give(tox2::pvpPlayer2Slot(), tox2::pvpTrainingCpu() ? 3u : 1u);
                    // A companion follows its owner's controller index.
                    for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                        if (ownerSlot[k] != kNoOwner && role[k] == 1u) want[k] = want[ownerSlot[k]];
                    }
                    for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                        if (role[k] != 1u) continue;
                        const std::uint32_t slot = slotBase + k * kSlotStride;
                        if (tox2Read32(base, slot + 0x30u) != want[k]) {
                            tox2Write32(base, slot + 0x30u, want[k]);
                            tox2::logInfo("PVP: slot {} controller index -> {}", k, want[k]);
                        }
                    }
                }
            }
            // Hostile party members (any party slot but the one controller 1 plays).
            const bool anyApplied = applied[0] || applied[1] || applied[2] || applied[3];
            bool reload = tox2::detail::g_pvp_reload_sites.exchange(false);
            for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                if (tox2::pvpHostile(k) && k != tox2::pvpPlayer1Slot() && role[k] == 1u && !anyApplied) reload = true;
            }
            if (reload) loadPvpSiteOverrides();
            // A companion is hostile while its owner is.
            auto hostile = [&](std::uint32_t k) {
                return tox2::pvpHostile(k) || (ownerSlot[k] != kNoOwner && tox2::pvpHostile(ownerSlot[k]));
            };
            for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                const std::uint32_t slot = slotBase + k * kSlotStride;
                if (hostile(k) && k != tox2::pvpPlayer1Slot() && role[k] == 1u) {
                    const std::uint32_t faction = tox2Read32(base, slot + 0x278u);
                    if (faction != 0u && !g_pvp_keep_bit && (faction & kSideBit) != 0u) {
                        tox2Write32(base, slot + 0x278u, faction & ~kSideBit);
                    }
                    if (faction != 0u && g_pvp_keep_bit && (faction & kSideBit) == 0u) {
                        tox2Write32(base, slot + 0x278u, faction | kSideBit);
                    }
                    if (tox2Read32(base, slot + 0x34u) != 1u) tox2Write32(base, slot + 0x34u, 1u);
                    tox2_pvp_pad_actors[k] = slot;
                    if (!applied[k]) {
                        applied[k] = true;
                        tox2::logInfo("PVP: slot {} 0x{:x} hostile on, side +0x34 -> 1, faction 0x{:x}", k, slot,
                                      faction);
                    }
                } else if (applied[k]) {
                    tox2_pvp_pad_actors[k] = 0u;
                    tox2Write32(base, slot + 0x34u, 0u);
                    const std::uint32_t faction = tox2Read32(base, slot + 0x278u);
                    if (faction != 0u) tox2Write32(base, slot + 0x278u, faction | kSideBit);
                    applied[k] = false;
                    tox2::logInfo("PVP: slot {} hostile off, side +0x34 -> 0, party bit set", k);
                }
            }
            // Sideline (1v1): while some member is hostile, every other party member except the one
            // controller 1 plays joins the enemy side, so the hostile member cannot pick him as a target, and is frozen
            // the same way as the enemies. He is not added to tox2_pvp_pad_actors: no human drives him.
            const bool anyHostile = applied[0] || applied[1] || applied[2] || applied[3];
            for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                const std::uint32_t slot = slotBase + k * kSlotStride;
                const bool want = tox2::pvpSideline() && anyHostile && !applied[k] && role[k] == 1u &&
                                  k != tox2::pvpPlayer1Slot() && ownerSlot[k] == kNoOwner;
                const std::uint32_t word = tox2Read32(base, slot + 0x28u);
                if (want) {
                    const std::uint32_t faction = tox2Read32(base, slot + 0x278u);
                    if (faction != 0u && (faction & kSideBit) != 0u)
                        tox2Write32(base, slot + 0x278u, faction & ~kSideBit);
                    if (tox2Read32(base, slot + 0x34u) != 1u) tox2Write32(base, slot + 0x34u, 1u);
                    if (!sidelined[k]) {
                        sidelineTick[k] = static_cast<std::uint8_t>(word >> 16);
                        sidelined[k] = true;
                        tox2::logInfo("PVP: slot {} 0x{:x} sidelined (enemy side, frozen)", k, slot);
                    }
                    if ((word & 0x00ff0000u) != 0u) tox2Write32(base, slot + 0x28u, word & 0xff00ffffu);
                } else if (sidelined[k]) {
                    if (!applied[k]) {
                        tox2Write32(base, slot + 0x34u, 0u);
                        const std::uint32_t faction = tox2Read32(base, slot + 0x278u);
                        if (faction != 0u) tox2Write32(base, slot + 0x278u, faction | kSideBit);
                    }
                    const std::uint8_t tick = sidelineTick[k] != 0u ? sidelineTick[k] : 1u;
                    tox2Write32(base, slot + 0x28u, (word & 0xff00ffffu) | (std::uint32_t{tick} << 16));
                    sidelined[k] = false;
                    tox2::logInfo("PVP: slot {} back in the party", k);
                }
            }
            // Enemy freeze, and hide. Hide freezes the enemy and moves it far below the arena, in two
            // places: the logic position (+0xe8/+0xec/+0xf0, x/y/z), which lock-on and AI read, and the
            // model's world matrix, which the renderer draws from: *(*(actor+0x50)+0x34) is the model
            // node, a 4x4 matrix at +0x260 with the translation at +0x290 and w (1.0) at +0x29c. Both are
            // written every frame, since a frozen enemy is not updated; turning hide off puts both back.
            constexpr float kHideDepth = 20000.0f;
            const bool hide = tox2::pvpHideEnemies();
            auto modelNode = [&](std::uint32_t slot) -> std::uint32_t {
                const std::uint32_t model = tox2Read32(base, slot + 0x50u);
                if (!rangeOk(model, 0x40u)) return 0u;
                const std::uint32_t node = tox2Read32(base, model + 0x34u);
                if (!rangeOk(node, 0x2a0u) || tox2Read32(base, node + 0x29cu) != 0x3f800000u) return 0u;
                return node;
            };
            auto lowered = [](std::uint32_t y_bits) {
                float y = 0.0f;
                std::memcpy(&y, &y_bits, sizeof y);
                y -= kHideDepth;
                std::uint32_t out = 0;
                std::memcpy(&out, &y, sizeof out);
                return out;
            };
            // Local VS: Player 2 takes the first enemy's start position (its hide position when hidden), so the
            // two players start on opposite sides of the arena.
            // Local VS: the taunt at the start of a round gives TP back; the round keeps the TP it started with.
            if (tox2::detail::g_pvp_tp_hold.load()) {
                for (const std::uint32_t k : {tox2::pvpPlayer1Slot(), tox2::pvpPlayer2Slot()}) {
                    const std::uint32_t status = tox2Read32(base, slotBase + k * kSlotStride + 0x4cu);
                    if (!rangeOk(status, 0x18u)) continue;
                    const std::uint32_t tp = tox2Read32(base, status + 0x14u);
                    if (!tpHeld[k]) {
                        tpHeld[k] = true;
                        tpHeldAt[k] = tp;
                    } else if (tp > tpHeldAt[k]) {
                        tox2Write32(base, status + 0x14u, tpHeldAt[k]);
                    }
                }
            } else {
                tpHeld = {};
            }
            if (tox2::takePvpReviveDowned()) {
                for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; ++k) {
                    if (!loserFrozen[k]) continue;
                    const std::uint32_t fighter = slotBase + k * kSlotStride;
                    const std::uint32_t word = tox2Read32(base, fighter + 0x28u);
                    tox2Write32(base, fighter + 0x28u, (word & 0xff00ffffu) | (std::uint32_t{loserTick[k]} << 16));
                    loserFrozen[k] = false;
                    reviveRequested[k] = true;
                    tox2::logInfo("PVP: Local VS, slot {} unfrozen to stand up for the next round", k);
                }
                // The loser of the set's last round is not held down (the rematch prompt comes first), so the loop
                // above misses them: a player still down, or stood up by Recall with the KO marker left set, is
                // given full HP and the marker cleared like any round's loser.
                for (const std::uint32_t k : {tox2::pvpPlayer1Slot(), tox2::pvpPlayer2Slot()}) {
                    if (koLatch[k] && !reviveRequested[k]) {
                        reviveRequested[k] = true;
                        tox2::logInfo("PVP: Local VS, slot {} still down after the set, stands up for the rematch", k);
                    }
                }
            }
            if (tox2::takePvpPlaceBoth()) {
                // Player 2 at the first enemy's start facing its way (toward player 1), player 1 at their own start
                // facing the other way: the two face each other as at the battle's start.
                for (std::uint32_t k = 2; k < kSlots; k++) {
                    if (role[k] != 2u) continue;
                    const std::uint32_t enemy = slotBase + k * kSlotStride;
                    const std::uint32_t p1 = tox2::pvpPlayer1Slot();
                    tox2::requestActorMove(slotBase + tox2::pvpPlayer2Slot() * kSlotStride, spawnAt[k], enemy);
                    const std::array<std::uint32_t, 3> p1At = tox2::pvpLocalVsBattle() ? duelStart(p1, k) : spawnAt[p1];
                    tox2::requestActorMove(slotBase + p1 * kSlotStride, p1At, enemy, true);
                    tox2::logInfo("PVP: Local VS rematch, players back at their starts");
                    break;
                }
            }
            if (tox2::takePvpPlaceP2()) {
                // Both players start the match at full HP: the battle's opening can cost HP before any actor is
                // seen. Full HP is the character record's +0x6ef4 (the game recomputes it each frame, gear included).
                for (const std::uint32_t k : {tox2::pvpPlayer1Slot(), tox2::pvpPlayer2Slot()}) {
                    const std::uint32_t status = tox2Read32(base, slotBase + k * kSlotStride + 0x4cu);
                    if (!rangeOk(status, 0x18u)) continue;
                    const std::uint32_t character = tox2Read32(base, status + 0x08u);
                    if (character < 1u || character > 9u) continue;
                    const std::uint32_t record =
                            tox2::kCharacterRecordFirst + (character - 1u) * tox2::kCharacterRecordStride;
                    const std::uint32_t full = tox2Read32(base, record + 0x6ef4u);
                    if (full == 0u || full > 99999u) continue;
                    if (tox2Read32(base, status + 0x10u) < full) {
                        tox2Write32(base, status + 0x10u, full);
                        tox2::logInfo("PVP: Local VS, slot {} HP back to full ({}) for the start", k, full);
                    }
                }
                // Local VS: player 2 goes to the first enemy's start, through the game's own position setter (a
                // plain write is put back on the next frame). The enemies went below the arena when they appeared.
                bool placed = false;
                for (std::uint32_t k = 2; k < kSlots; k++) {
                    if (role[k] != 2u) continue;
                    if (!placed) {
                        tox2::requestActorMove(slotBase + tox2::pvpPlayer2Slot() * kSlotStride, spawnAt[k]);
                        const std::uint32_t p1 = tox2::pvpPlayer1Slot();
                        tox2::requestActorMove(slotBase + p1 * kSlotStride, duelStart(p1, k),
                                               slotBase + k * kSlotStride, true);
                        tox2::logInfo("PVP: Local VS, player 2 placed at enemy {}'s start", k);
                        placed = true;
                    }
                }
                if (!placed) tox2::logInfo("PVP: Local VS, no enemy start to place player 2 at");
            }
            for (std::uint32_t k = 2; k < kSlots; k++) {
                if (role[k] != 2u) continue;
                const std::uint32_t slot = slotBase + k * kSlotStride;
                const std::uint32_t node = modelNode(slot);
                if (hide) {
                    if (hideFrames[k] == 0u) {
                        for (std::uint32_t a = 0; a < 3; a++)
                            hiddenFrom[k][a] = tox2Read32(base, slot + 0xe8u + a * 4u);
                        hiddenNode[k] = node;
                        if (node != 0u) hiddenNodeY[k] = tox2Read32(base, node + 0x294u);
                        hideFrames[k] = 1u;
                        tox2::logInfo("PVP: hide enemy {} 0x{:x} model node 0x{:x}", k, slot, node);
                    }
                    tox2Write32(base, slot + 0xe8u, hiddenFrom[k][0]);
                    tox2Write32(base, slot + 0xecu, lowered(hiddenFrom[k][1]));
                    tox2Write32(base, slot + 0xf0u, hiddenFrom[k][2]);
                    if (hiddenNode[k] != 0u && hiddenNode[k] == node) {
                        tox2Write32(base, node + 0x294u, lowered(hiddenNodeY[k]));
                    }
                } else if (hideFrames[k] != 0u) {
                    for (std::uint32_t a = 0; a < 3; a++) tox2Write32(base, slot + 0xe8u + a * 4u, hiddenFrom[k][a]);
                    if (hiddenNode[k] != 0u && hiddenNode[k] == node) tox2Write32(base, node + 0x294u, hiddenNodeY[k]);
                    hideFrames[k] = 0u;
                    tox2::logInfo("PVP: show enemy {} 0x{:x}", k, slot);
                }
            }
            const bool freezeAll = tox2::pvpFreeze();
            for (std::uint32_t k = 2; k < kSlots; k++) {
                if (role[k] != 2u) continue;
                const std::uint32_t slot = slotBase + k * kSlotStride;
                const std::uint32_t word = tox2Read32(base, slot + 0x28u);
                const bool freeze = freezeAll || hideFrames[k] != 0u;
                if (freeze) {
                    if (!frozen[k]) {
                        savedTick[k] = static_cast<std::uint8_t>(word >> 16);
                        frozen[k] = true;
                        tox2::logInfo("PVP: freeze enemy {} 0x{:x} (tick byte 0x{:x})", k, slot, savedTick[k]);
                    }
                    if ((word & 0x00ff0000u) != 0u) tox2Write32(base, slot + 0x28u, word & 0xff00ffffu);
                } else if (frozen[k]) {
                    const std::uint8_t tick = savedTick[k] != 0u ? savedTick[k] : 1u;
                    tox2Write32(base, slot + 0x28u, (word & 0xff00ffffu) | (std::uint32_t{tick} << 16));
                    frozen[k] = false;
                    tox2::logInfo("PVP: unfreeze enemy {} 0x{:x}", k, slot);
                }
            }
            // Party HP. Each battle actor points (+0x4c) at its status object: character id at +0x08,
            // level at +0x0c, HP at +0x10, TP at +0x14 (found by comparing snapshots with the HUD).
            // Values above 99999 mean the pointer is not a status object.
            std::array<std::uint32_t, tox2::kPvpPartySlots> partyHp{};
            std::array<std::uint32_t, tox2::kPvpPartySlots> partyCharacter{};
            std::array<std::uint32_t, tox2::kPvpPartySlots> partyTp{};
            std::array<std::uint32_t, tox2::kPvpPartySlots> partyTpFull{};
            std::array<std::uint32_t, tox2::kPvpPartySlots> partyAc{};
            std::array<std::uint32_t, tox2::kPvpPartySlots> statusOf{};  // status object of each party slot, 0 unknown
            {
                const std::uint32_t shared_limit = tox2::pvpHpLimit();
                // A refill sets HP to the limit; knocked-out members (HP 0) are left alone, since HP alone
                // may not lift the KO state.
                const bool refill = tox2::detail::g_pvp_hp_refill.exchange(false);
                for (std::uint32_t k = 0; k < tox2::kPvpPartySlots; k++) {
                    if (role[k] != 1u) continue;
                    // Training sets each player's HP cap on its own (RaeveinFG, 2026-12-20).
                    const std::uint32_t limit = !tox2::pvpTraining()          ? shared_limit
                                                : k == tox2::pvpPlayer1Slot() ? tox2::trainingHpLimit(0)
                                                : k == tox2::pvpPlayer2Slot() ? tox2::trainingHpLimit(1)
                                                                              : shared_limit;
                    const std::uint32_t status = tox2Read32(base, slotBase + k * kSlotStride + 0x4cu);
                    if (!rangeOk(status, 0x18u)) continue;
                    const std::uint32_t hp_addr = status + 0x10u;
                    std::uint32_t hp = tox2Read32(base, hp_addr);
                    if (hp > 99999u) continue;
                    const std::uint32_t character = tox2Read32(base, status + 0x08u);
                    if (character >= 1u && character <= 9u) partyCharacter[k] = character;
                    // Research for even stats: the status object's first words, once per character and battle.
                    if (!statusLogged[k]) {
                        statusLogged[k] = true;
                        std::string words;
                        for (std::uint32_t o = 0; o < 0x800u; o += 4u)
                            words += std::format(" {:x}", tox2Read32(base, status + o));
                        tox2::logInfo("PVP STATUS: slot {} character {} at 0x{:x}:{}", k, character, status, words);
                    }
                    // Research (Elize healing while hit, RaeveinFG 2026-12-20): every HP rise of a party member in a
                    // Local VS duel, before this loop's own writes, with the TP and AC at that moment. A rise right
                    // after a refill or a Training recover is ours, not the game's.
                    // When each fighter's status object was first seen (a new battle), for the heal rule's grace.
                    static std::array<std::uint32_t, tox2::kPvpPartySlots> healStatus{};
                    static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> healSince{};
                    static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> healAllowed{};
                    if (healStatus[k] != status) {
                        healStatus[k] = status;
                        healSince[k] = std::chrono::steady_clock::now();
                        healAllowed[k] = {};
                    }
                    if (tox2::pvpLocalVsDuel() && lastHp[k] != 0u && hp > lastHp[k] && !refill) {
                        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> lastHeal{};
                        // Local VS balance (RaeveinFG, 2026-12-20): no passive healing (gains under 5 % of the max
                        // HP, such as Ludger's ticks), and a heal (Elize's) at most once per 15 s per fighter, 200 HP
                        // at most. Not in the first 3 s of a battle or during a round reset, where the mod fills HP
                        // itself.
                        constexpr auto kHealCooldown = std::chrono::seconds(15);
                        constexpr auto kHealGrace = std::chrono::seconds(3);
                        const auto now = std::chrono::steady_clock::now();
                        const std::uint32_t full =
                                limit != 0u ? limit
                                : character >= 1u && character <= 9u
                                        ? tox2Read32(base, tox2::kCharacterRecordFirst +
                                                                   (character - 1u) * tox2::kCharacterRecordStride +
                                                                   0x6ef4u)
                                        : 0u;
                        const std::uint32_t gain = hp - lastHp[k];
                        const bool settling = now - healSince[k] < kHealGrace || tox2::detail::g_pvp_round_reset.load();
                        if (!settling && full != 0u && full <= 99999u) {
                            const bool passive = std::uint64_t{gain} * 20u < full;
                            const bool cooling = healAllowed[k] != std::chrono::steady_clock::time_point{} &&
                                                 now - healAllowed[k] < kHealCooldown;
                            if (passive || cooling) {
                                tox2::logInfo("HEAL: slot {} +{} HP taken back ({})", k, gain,
                                              passive ? "passive" : "cooldown");
                                tox2Write32(base, hp_addr, lastHp[k]);
                                hp = lastHp[k];
                            } else {
                                healAllowed[k] = now;
                                // A kept heal gives at most 200 HP (Elize's was 333 to 421).
                                constexpr std::uint32_t kHealMax = 200u;
                                if (gain > kHealMax) {
                                    tox2::logInfo("HEAL: slot {} +{} HP cut to +{}", k, gain, kHealMax);
                                    hp = lastHp[k] + kHealMax;
                                    tox2Write32(base, hp_addr, hp);
                                }
                            }
                        }
                        const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastHeal[k]);
                        lastHeal[k] = now;
                        if (hp > lastHp[k])
                            tox2::logInfo(
                                    "HEAL: slot {} character {} +{} HP ({} -> {}), TP {}, AC {}, {} ms since its "
                                    "last heal{}",
                                    k, character, hp - lastHp[k], lastHp[k], hp, tox2Read32(base, status + 0x14u),
                                    tox2Read32(base, status + 0x18u), since.count(),
                                    k == tox2::pvpPlayer1Slot()   ? " (P1)"
                                    : k == tox2::pvpPlayer2Slot() ? " (P2)"
                                                                  : " (companion)");
                    }
                    // Training dummy (player 2): when it last lost HP, and whether it is off the ground, for Guard
                    // after hit and Air Tech. Height grows upwards (a jump logs +50). The ground is the lowest height
                    // the dummy has held still at for 0.3 s this battle: re-measuring it a fixed time after a hit
                    // took the air as the ground when a launch kept it up longer (Time Disintegration, 2026-12-20).
                    if (tox2::pvpTraining() && k == tox2::pvpPlayer2Slot()) {
                        static std::uint32_t groundStatus = 0;
                        static std::optional<float> ground;
                        static float stillY = 0.0f;
                        static std::int64_t stillSince = 0;
                        const float y = std::bit_cast<float>(tox2Read32(base, slotBase + k * kSlotStride + 0xecu));
                        const std::int64_t now_ms = tox2::trainingClockMs();
                        if (lastHp[k] != 0u && hp < lastHp[k]) tox2::detail::g_training_dummy_hit_ms.store(now_ms);
                        if (groundStatus != status) {
                            groundStatus = status;
                            ground.reset();
                        }
                        if (std::abs(y - stillY) > 0.5f) {
                            stillY = y;
                            stillSince = now_ms;
                        } else if (now_ms - stillSince >= 300 && (!ground || y < *ground)) {
                            ground = y;
                        }
                        if (!ground) ground = y;
                        const float height = y - *ground;
                        // Dodge: which world direction is away from player 1. Logged when it flips, with the state
                        // words the dummy's actor changes as it guards, blocks and is hit (+0x14, +0x18, +0x25c),
                        // to find the block state.
                        {
                            const std::uint32_t me = slotBase + k * kSlotStride;
                            const std::uint32_t them = slotBase + tox2::pvpPlayer1Slot() * kSlotStride;
                            const float dx = std::bit_cast<float>(tox2Read32(base, me + 0xe8u)) -
                                             std::bit_cast<float>(tox2Read32(base, them + 0xe8u));
                            const float dz = std::bit_cast<float>(tox2Read32(base, me + 0xf0u)) -
                                             std::bit_cast<float>(tox2Read32(base, them + 0xf0u));
                            // Along world x only: the duel starts the fighters facing each other along x
                            // (rotation +-1.571). Picking z when they stood diagonally flipped the dodge
                            // (2026-12-20).
                            const int away = dx >= 0.0f ? 1 : -1;
                            if (away != tox2::detail::g_training_dummy_away.exchange(away)) {
                                tox2::logInfo("TRAINING: dummy away direction {} (dx {:.0f} dz {:.0f})", away, dx, dz);
                            }
                            static std::array<std::uint32_t, 3> lastState{};
                            const std::array<std::uint32_t, 3> state{tox2Read32(base, me + 0x14u),
                                                                     tox2Read32(base, me + 0x18u),
                                                                     tox2Read32(base, me + 0x25cu)};
                            // Actor +0x14 is the dummy's action: 3 standing, 0xa holding guard, 0xb blocking a hit
                            // (about 0.4 s), 0x17 hit stun (about 0.45 s a hit); from this log, 2026-12-20.
                            constexpr std::uint32_t kActionBlocking = 0xb;
                            if (state[0] == kActionBlocking) tox2::detail::g_training_dummy_block_ms.store(now_ms);
                            tox2::detail::g_training_dummy_action.store(state[0]);
                            if (state != lastState) {
                                lastState = state;
                                tox2::logInfo("TRAINING: dummy state {:x} {:x} {:x} hp {}", state[0], state[1],
                                              state[2], hp);
                            }
                        }
                        constexpr float kAirborne = 20.0f;
                        const bool airborne = height > kAirborne;
                        if (airborne != tox2::trainingDummyAirborne()) {
                            tox2::logInfo("TRAINING: dummy {} (height {:.1f} from the ground)",
                                          airborne ? "in the air" : "on the ground", height);
                        }
                        tox2::detail::g_training_dummy_airborne.store(airborne);
                    }
                    // Damage %: a drop since the last frame is rescaled. A fighter the game has knocked out (HP 0)
                    // is left alone, since HP alone may not lift the KO state; otherwise HP stays at least 1.
                    const std::uint32_t percent = tox2::pvpDamagePercent();
                    if (percent != 100u && lastHp[k] != 0u && hp != 0u && hp < lastHp[k]) {
                        const std::uint64_t scaled = std::uint64_t{lastHp[k] - hp} * percent / 100u;
                        const std::uint32_t want =
                                scaled >= lastHp[k] ? 1u : lastHp[k] - static_cast<std::uint32_t>(scaled);
                        tox2Write32(base, hp_addr, want);
                        hp = want;
                    }
                    // Versus combo scaling: a later hit of a combo costs less (the game's own hit count decides
                    // which hit this is). Local VS and Training only; the trainer's F3 duel is left as it is.
                    // A hit more than 3 s after the last one starts a new combo, whatever the counter still shows
                    // (after a rematch it keeps the last round's count until the next hit).
                    static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> lastHitAt{};
                    const bool hit = tox2::pvpLocalVsDuel() && lastHp[k] != 0u && hp != 0u && hp < lastHp[k];
                    std::uint32_t combo_hit = 0u;     // which hit of the combo this is, 1 for a new combo
                    std::uint32_t combo_attack = 0u;  // which attack of the combo landed it, 1 for the first
                    static std::array<std::uint32_t, tox2::kPvpPartySlots> comboFirstAttack{};
                    if (hit) {
                        const auto hit_at = std::chrono::steady_clock::now();
                        const bool fresh = hit_at - lastHitAt[k] > std::chrono::seconds(3);
                        lastHitAt[k] = hit_at;
                        combo_hit = fresh ? 1u : std::max(g_combo_hits, 1u);
                        // The attacker is the other player of the 1v1.
                        const std::uint32_t attacker = k == tox2::pvpPlayer1Slot() ? 1u : 0u;
                        if (fresh) comboFirstAttack[k] = g_attacks[attacker];
                        combo_attack = g_attacks[attacker] - comboFirstAttack[k] + 1u;
                        // TP back for the fighter being comboed, less with each hit; up to their max TP (+0x28).
                        const std::uint32_t tp_now = tox2Read32(base, status + 0x14u);
                        const std::uint32_t tp_max = tox2Read32(base, status + 0x28u);
                        if (tp_now <= 9999u && tp_max <= 9999u && tp_now < tp_max) {
                            const std::uint32_t gain = std::max(1u, tp_max * tox2::comboTpPermille(combo_hit) / 1000u);
                            tox2Write32(base, status + 0x14u, std::min(tp_now + gain, tp_max));
                        }
                    }
                    if (hit) {
                        std::uint32_t back_actor = slotBase + k * kSlotStride;
                        if (g_back_hit_actor.compare_exchange_strong(back_actor, 0u)) {
                            constexpr std::uint32_t kBackHitPercent = 95u;
                            const std::uint32_t want = tox2::scaledHpAfterHit(lastHp[k], hp, kBackHitPercent);
                            tox2::logInfo("PVP: back hit on slot {}: damage {} -> {}", k, lastHp[k] - hp,
                                          lastHp[k] - want);
                            tox2Write32(base, hp_addr, want);
                            hp = want;
                        }
                    }
                    if (hit && comboScalingWanted()) {
                        // Scaled by attack, not by hit (RaeveinFG, 2026-12-20): a 6-hit arte is one step.
                        const std::uint32_t combo_percent = tox2::comboDamagePercent(combo_attack);
                        const std::uint32_t want = tox2::scaledHpAfterHit(lastHp[k], hp, combo_percent);
                        tox2::logInfo("PVP: combo hit {} (attack {}) on slot {}: damage {} -> {} ({}%)", combo_hit,
                                      combo_attack, k, lastHp[k] - hp, lastHp[k] - want, combo_percent);
                        // Research (resistances): the nine 100.0 floats at +0xd0 and the words after them, per hit.
                        std::string words;
                        for (std::uint32_t o = 0xd0u; o < 0x140u; o += 4u)
                            words += std::format(" {:x}", tox2Read32(base, status + o));
                        tox2::logInfo("PVP RESIST: slot {} hit, status +0xd0:{}", k, words);
                        if (want != hp) {
                            tox2Write32(base, hp_addr, want);
                            hp = want;
                        }
                    }
                    // Training: who Recover HP names is filled up once the combo on them is over (RaeveinFG,
                    // 2026-12-20: a refill in the middle of a combo hid its damage): 2 s after their last HP loss,
                    // and for the dummy only once it is standing or guarding again (actor +0x14). Below a tenth of
                    // the max it is filled at once, so a long combo cannot knock it out. The max is the HP limit, or
                    // +0x6ef4 in the record; a write at HP 0 would come after the game's own knockout.
                    static std::array<std::uint32_t, tox2::kPvpPartySlots> recoverLastHp{};
                    static std::array<std::int64_t, tox2::kPvpPartySlots> recoverLossMs{};
                    const std::uint32_t recover = tox2::pvpTrainingRecover();
                    const bool recovers = (k == tox2::pvpPlayer2Slot() && recover != tox2::kRecoverOff) ||
                                          (k == tox2::pvpPlayer1Slot() && recover == tox2::kRecoverBoth);
                    const std::int64_t recover_now = tox2::trainingClockMs();
                    if (hp < recoverLastHp[k]) recoverLossMs[k] = recover_now;
                    recoverLastHp[k] = hp;
                    if (tox2::pvpTraining() && recovers && hp != 0u && character >= 1u && character <= 9u) {
                        const std::uint32_t full =
                                limit != 0u ? limit
                                            : tox2Read32(base, tox2::kCharacterRecordFirst +
                                                                       (character - 1u) * tox2::kCharacterRecordStride +
                                                                       0x6ef4u);
                        const std::uint32_t action = tox2::trainingDummyAction();
                        const bool neutral = k != tox2::pvpPlayer2Slot() || action == tox2::kDummyStanding ||
                                             action == tox2::kDummyGuarding;
                        const bool combo_over = recover_now - recoverLossMs[k] >= 2000 && neutral;
                        if (full != 0u && full <= 99999u && hp < full && (combo_over || hp < full / 10u)) {
                            tox2Write32(base, hp_addr, full);
                            hp = full;
                            recoverLastHp[k] = hp;
                        }
                    }
                    // Max TP by level tier (RaeveinFG's balance spec, 2026-12-20): Lv30 150, Lv50 250, Lv100 400;
                    // the casters (Elize, Rowen, Muzet) 20 % more: 180 / 300 / 480. Balanced duels only (a Chaos pick
                    // keeps the save's TP); Training's Max TP row can pick a value instead. The max (status +0x28)
                    // is held there, and TP is filled to it when it changes.
                    if (tox2::pvpLocalVsDuel() && character >= 1u && character <= 9u &&
                        (k == tox2::pvpPlayer1Slot() || k == tox2::pvpPlayer2Slot())) {
                        std::uint32_t want_tp = 0u;
                        const bool caster = character == 4u || character == 6u || character == 8u;
                        if (tox2::pvpTraining()) {
                            want_tp = caster ? tox2::trainingMaxTp() * 6u / 5u : tox2::trainingMaxTp();
                        } else if (tox2::pvpBalancedRules()) {
                            const std::uint32_t level =
                                    tox2Read32(base, tox2::kCharacterRecordFirst +
                                                             (character - 1u) * tox2::kCharacterRecordStride + 0x0cu);
                            const std::uint32_t tier = level >= 100u ? 400u : level >= 50u ? 250u : 150u;
                            want_tp = caster ? tier * 6u / 5u : tier;
                        }
                        if (want_tp != 0u && tox2Read32(base, status + 0x28u) != want_tp) {
                            tox2Write32(base, status + 0x28u, want_tp);
                            tox2Write32(base, status + 0x14u, want_tp);
                            topTp[k] = want_tp;
                            tox2::logInfo("PVP: slot {} character {} max TP {}", k, character, want_tp);
                        }
                    }
                    // Infinite TP: TP is held at the most it has been this battle.
                    const std::uint32_t tp = tox2Read32(base, status + 0x14u);
                    if (tp <= 9999u) {
                        topTp[k] = std::max(topTp[k], tp);
                        if (tox2::pvpInfiniteTp() && tp < topTp[k]) tox2Write32(base, status + 0x14u, topTp[k]);
                    }
                    // Local VS balance (RaeveinFG, 2026-12-20): TP comes back on its own, 2 % of the max each second
                    // (casters 3 %), starting 1 s after TP was last spent. The two fighters only.
                    if (tox2::pvpLocalVsDuel() && tp <= 9999u &&
                        (k == tox2::pvpPlayer1Slot() || k == tox2::pvpPlayer2Slot())) {
                        // The casters (Elize, Rowen, Muzet) get theirs back faster: 3 % a second (RaeveinFG).
                        const std::uint32_t character_now = tox2Read32(base, status + 0x08u);
                        const bool caster_regen = character_now == 4u || character_now == 6u || character_now == 8u;
                        const std::uint32_t kTpRegenPermillePerSecond = caster_regen ? 30u : 20u;
                        constexpr auto kTpRegenDelay = std::chrono::seconds(1);
                        static std::array<std::uint32_t, tox2::kPvpPartySlots> regenStatus{};
                        static std::array<std::uint32_t, tox2::kPvpPartySlots> regenLastTp{};
                        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> regenSpent{};
                        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> regenTick{};
                        static std::array<std::uint32_t, tox2::kPvpPartySlots> regenCarry{};  // thousandths of a TP
                        const auto now = std::chrono::steady_clock::now();
                        if (regenStatus[k] != status) {
                            regenStatus[k] = status;
                            regenLastTp[k] = tp;
                            regenSpent[k] = regenTick[k] = now;
                            regenCarry[k] = 0u;
                        }
                        if (tp < regenLastTp[k]) regenSpent[k] = now;  // an arte: the regen waits
                        std::uint32_t after = tp;
                        const std::uint32_t tp_max = tox2Read32(base, status + 0x28u);
                        if (now - regenSpent[k] >= kTpRegenDelay && tp_max <= 9999u && tp < tp_max) {
                            const auto ms = static_cast<std::uint64_t>(
                                    std::chrono::duration_cast<std::chrono::milliseconds>(now - regenTick[k]).count());
                            // TP in thousandths: max * permille/1000 per second, ms/1000 of a second.
                            regenCarry[k] += static_cast<std::uint32_t>(std::min<std::uint64_t>(
                                    std::uint64_t{tp_max} * kTpRegenPermillePerSecond * ms / 1000u, 1000000u));
                            const std::uint32_t whole = regenCarry[k] / 1000u;
                            regenCarry[k] %= 1000u;
                            if (whole > 0u) {
                                after = std::min(tp + whole, tp_max);
                                tox2Write32(base, status + 0x14u, after);
                            }
                        } else {
                            regenCarry[k] = 0u;
                        }
                        regenTick[k] = now;
                        regenLastTp[k] = after;
                    }
                    if (refill && limit != 0u && hp != 0u && hp != limit) {
                        tox2Write32(base, hp_addr, limit);
                        hp = limit;
                    }
                    if (limit != 0u && hp > limit) {
                        tox2Write32(base, hp_addr, limit);
                        hp = limit;
                    }
                    statusOf[k] = status;
                    partyHp[k] = hp;
                    partyTp[k] = tp <= 9999u ? tp : 0u;
                    partyAc[k] = tox2Read32(base, status + 0x18u);
                    if (k == tox2::pvpPlayer1Slot()) tox2::setOutOfAc(0, partyAc[k] == 0u);
                    if (k == tox2::pvpPlayer2Slot()) tox2::setOutOfAc(1, partyAc[k] == 0u);
                    if (const std::uint32_t character = tox2Read32(base, status + 0x08u);
                        character >= 1u && character <= 9u) {
                        partyTpFull[k] =
                                tox2Read32(base, tox2::kCharacterRecordFirst +
                                                         (character - 1u) * tox2::kCharacterRecordStride + 0x6ef8u);
                    }
                    // Rounds: a player knocked out by the other gives the other a point. Below the points that win the
                    // set the loser is revived after 3 s and both are refilled; after that the set is over until Reset.
                    const bool player = k == tox2::pvpPlayer1Slot() || k == tox2::pvpPlayer2Slot();
                    const bool rounds = tox2::pvpRounds() && player && tox2::pvpHostile(tox2::pvpPlayer2Slot());
                    const auto now = std::chrono::steady_clock::now();
                    const bool set_over =
                            tox2::pvpScore(0) >= tox2::pvpRoundsToWin() || tox2::pvpScore(1) >= tox2::pvpRoundsToWin();
                    // Down: the actor's KO marker (+0x198 bit 0x2000000), or for a player HP 0. The game sets the
                    // marker only on fighters it runs as allies; player 1's own fighter reaches HP 0 and lies down
                    // without it. A knocked-out player counts as down until HP is back with no marker: only the
                    // revive gives HP back to a fighter at 0 (the refill skips HP 0).
                    const std::uint32_t actor_slot = slotBase + k * kSlotStride;
                    const bool marked = (tox2Read32(base, actor_slot + 0x198u) & 0x2000000u) != 0u;
                    if (player && (marked || hp == 0u)) {
                        if (!koLatch[k]) koSince[k] = now;
                        koLatch[k] = true;
                    } else if (koLatch[k] && hp != 0u && !marked) {
                        koLatch[k] = false;
                    }
                    bool down = marked || (player && koLatch[k]);
                    // Local VS has no Confusion (2026-12-19): a confused fighter is run by the game's AI, which
                    // attacks on its own with the fighter's strongest artes. The game keeps one bit per ailment in
                    // the character record at +0x4698 (fn_23ad10 tests bit N for ailment N); Confusion is bit 14 (set
                    // in both snapshots of a confused Jude, clear in the others). Actor +0x194 bit 0x8000000 is only
                    // its marker. Both are cleared as soon as they appear. Every change of the ailment word is logged,
                    // to name the other bits.
                    constexpr std::uint32_t kAilmentWord = 0x4698u;
                    constexpr std::uint32_t kConfusionAilment = 1u << 14;
                    constexpr std::uint32_t kConfusedMarker = 0x08000000u;
                    if (player && tox2::pvpLocalVsDuel()) {
                        static std::array<std::uint32_t, tox2::kPvpPartySlots> lastAilments{};
                        std::uint32_t ailments = tox2Read32(base, status + kAilmentWord);
                        // Training: a reset clears every ailment (bits 14 and up, as below; buffs stay) with its timer.
                        if (tox2::pvpTraining() && tox2::detail::g_pvp_round_reset.load() && (ailments >> 14) != 0u) {
                            for (std::uint32_t n = 14u; n < 32u; n++) {
                                if ((ailments & (1u << n)) != 0u) tox2Write32(base, status + 0x469cu + n * 4u, 0u);
                            }
                            ailments &= (1u << 14) - 1u;
                            tox2Write32(base, status + kAilmentWord, ailments);
                            tox2Write32(base, status + 0x6e88u, tox2Read32(base, status + 0x6e88u) | 1u);
                            tox2::logInfo("TRAINING: reset cleared slot {} ailments", k);
                        }
                        if (ailments != lastAilments[k]) {
                            tox2::logInfo("PVP: Local VS, slot {} ailments {:#x} -> {:#x}", k, lastAilments[k],
                                          ailments);
                        }
                        const bool balanced = tox2::pvpBalancedRules();
                        if (balanced && (ailments & kConfusionAilment) != 0u) {
                            ailments &= ~kConfusionAilment;
                            tox2Write32(base, status + kAilmentWord, ailments);
                            tox2::logInfo("PVP: Local VS, Confusion removed from slot {}", k);
                        }
                        lastAilments[k] = ailments;
                        // Ailments last half as long in Local VS (2026-12-19). Ailment N's remaining time is the
                        // float at record +0x469c + 4 * N: fn_23b004 sets it, fn_240118 counts it down each frame and
                        // clears bit N at 0. A timer higher than last frame's was just set or refreshed, so it is
                        // halved once. Buffs share the word (Leia's Barrier set bits 1 and 3) and keep their full
                        // time; every ailment seen so far is bit 14 or higher (Confusion 14, debuffs 16/17, Stun 19,
                        // 20/21), so only those are halved.
                        // Stun (ailment 19, Falling Snow's) has two more rules: a stunned fighter's Stun is not
                        // restarted by another hit, and for 6 s after a Stun ends no new one lands. Mashing Falling
                        // Snow otherwise kept a fighter stunned for 4.4 s in one test.
                        constexpr std::uint32_t kAilmentTimers = 0x469cu;
                        constexpr std::uint32_t kStunAilment = 19u;
                        constexpr std::uint32_t kFirstHalvedBit = 14u;
                        constexpr std::uint32_t kAilmentChanged = 0x6e88u;  // fn_23b004 sets bit 0 after a change
                        constexpr auto kStunImmunity = std::chrono::seconds(6);
                        static std::array<std::array<float, 32>, tox2::kPvpPartySlots> lastTimers{};
                        static std::array<std::chrono::steady_clock::time_point, tox2::kPvpPartySlots> stunEndedAt{};
                        // Chaos (either player picked it): the game's own ailment times, no Stun limits.
                        for (std::uint32_t n = 0; balanced && n < 32u; n++) {
                            float& last = lastTimers[k][n];
                            if ((ailments & (1u << n)) == 0u) {
                                if (n == kStunAilment && last > 0.0f) stunEndedAt[k] = now;
                                last = 0.0f;
                                continue;
                            }
                            const std::uint32_t timer_addr = status + kAilmentTimers + n * 4u;
                            float timer = std::bit_cast<float>(tox2Read32(base, timer_addr));
                            if (n == kStunAilment && last == 0.0f &&
                                stunEndedAt[k] != std::chrono::steady_clock::time_point{} &&
                                now - stunEndedAt[k] < kStunImmunity) {
                                ailments &= ~(1u << n);
                                tox2Write32(base, status + kAilmentWord, ailments);
                                tox2Write32(base, timer_addr, 0u);
                                tox2Write32(base, status + kAilmentChanged,
                                            tox2Read32(base, status + kAilmentChanged) | 1u);
                                lastAilments[k] = ailments;
                                tox2::logInfo("PVP: Local VS, slot {} Stun blocked (immune after the last one)", k);
                                continue;
                            }
                            if (n == kStunAilment && last > 0.0f && timer > last) {
                                tox2Write32(base, timer_addr, std::bit_cast<std::uint32_t>(last));
                                tox2::logInfo("PVP: Local VS, slot {} Stun not restarted ({:.2f} left)", k, last);
                                continue;
                            }
                            if (n >= kFirstHalvedBit && timer > last && timer > 0.0f && timer < 1000.0f) {
                                const float halved = timer / 2.0f;
                                tox2Write32(base, timer_addr, std::bit_cast<std::uint32_t>(halved));
                                tox2::logInfo("PVP: Local VS, slot {} ailment {} lasts {:.2f} -> {:.2f}", k, n, timer,
                                              halved);
                                timer = halved;
                            }
                            last = timer;
                        }
                        // A Training reset also ends the Stun immunity (clearing the Stun above would start it).
                        if (tox2::pvpTraining() && tox2::detail::g_pvp_round_reset.load()) stunEndedAt[k] = {};
                        const bool stun_barred =
                                balanced && ((ailments & (1u << kStunAilment)) != 0u ||
                                             (stunEndedAt[k] != std::chrono::steady_clock::time_point{} &&
                                              now - stunEndedAt[k] < kStunImmunity));
                        g_stun_barred_actor[k].store(stun_barred ? actor_slot : 0u, std::memory_order_relaxed);
                        const std::uint32_t state = tox2Read32(base, actor_slot + 0x194u);
                        if ((state & kConfusedMarker) != 0u)
                            tox2Write32(base, actor_slot + 0x194u, state & ~kConfusedMarker);
                    }
                    // Research (ailments, to remove Confusion): log each change in the actor's flag words
                    // (+0x180..+0x1c0, where the KO marker is) and the status object's +0x100..+0x200 for both players.
                    if (player && tox2::pvpLocalVsDuel() && k < 8u) {
                        static std::array<std::array<std::uint32_t, 16>, 8> lastFlags{};
                        static std::array<std::array<std::uint32_t, 64>, 8> lastStatus{};
                        for (std::uint32_t i = 0; i < 16u; i++) {
                            const std::uint32_t v = tox2Read32(base, actor_slot + 0x180u + i * 4u);
                            if (v != lastFlags[k][i]) {
                                tox2::logInfo("PVP AIL: slot {} actor +0x{:x} {:x} -> {:x}", k, 0x180u + i * 4u,
                                              lastFlags[k][i], v);
                                lastFlags[k][i] = v;
                            }
                        }
                        for (std::uint32_t i = 0; i < 64u; i++) {
                            const std::uint32_t v = tox2Read32(base, status + 0x100u + i * 4u);
                            if (v != lastStatus[k][i]) {
                                tox2::logInfo("PVP AIL: slot {} status +0x{:x} {:x} -> {:x}", k, 0x100u + i * 4u,
                                              lastStatus[k][i], v);
                                lastStatus[k][i] = v;
                            }
                        }
                    }
                    // Research probe (TOX2_PVP_POSPROBE=file): every 250 ms, writes both players' actors and the
                    // first 0x1000 bytes of each object an actor word points to, to find where positions are kept.
                    // Records: u32 0x50524f42, u32 ms, u32 slot, u32 addr, u32 words, then the words.
                    if (player) {
                        static std::FILE* probe = [] {
                            const char* path = std::getenv("TOX2_PVP_POSPROBE");
                            return path != nullptr ? std::fopen(path, "wb") : nullptr;
                        }();
                        static std::array<std::chrono::steady_clock::time_point, 8> probeAt{};
                        static const auto probeStart = now;
                        if (probe != nullptr && k < probeAt.size() && now >= probeAt[k]) {
                            probeAt[k] = now + std::chrono::milliseconds(250);
                            const tox2::GuestMemory& memory = tox2::process().memory;
                            const auto ms = static_cast<std::uint32_t>(
                                    std::chrono::duration_cast<std::chrono::milliseconds>(now - probeStart).count());
                            const auto record = [&](std::uint32_t addr, std::uint32_t bytes) {
                                if (!memory.isCommitted(addr, bytes)) return;
                                const std::uint32_t head[5] = {0x50524f42u, ms, k, addr, bytes / 4u};
                                std::fwrite(head, sizeof(head), 1, probe);
                                for (std::uint32_t off = 0; off < bytes; off += 4) {
                                    const std::uint32_t word = tox2Read32(base, addr + off);
                                    std::fwrite(&word, 4, 1, probe);
                                }
                            };
                            record(actor_slot, kSlotStride);
                            std::set<std::uint32_t> seen;
                            for (std::uint32_t off = 0; off < kSlotStride && seen.size() < 32; off += 4) {
                                const std::uint32_t ptr = tox2Read32(base, actor_slot + off);
                                if (ptr >= 0x30000000u && ptr < 0x40000000u && (ptr & 3u) == 0u &&
                                    (ptr < actor_slot || ptr >= actor_slot + kSlotStride) && seen.insert(ptr).second) {
                                    record(ptr, 0x1000u);
                                }
                            }
                            std::fflush(probe);
                        }
                    }
                    // Back off: the winner (the player who is not k) free-runs away from k before the revive.
                    const auto startBackOff = [&] {
                        const std::uint32_t winner_slot =
                                k == tox2::pvpPlayer1Slot() ? tox2::pvpPlayer2Slot() : tox2::pvpPlayer1Slot();
                        backOffRunner = slotBase + winner_slot * kSlotStride;
                        backOffFrom = actor_slot;
                        backOffPort = static_cast<std::int32_t>(tox2Read32(base, backOffRunner + 0x30u));
                        backOffStart = now;
                        backOffSteer.begin(base, backOffRunner);
                        tox2::logInfo("PVP: player on pad {} backs off", backOffPort);
                    };
                    if (rounds && !set_over && down && !wasDown[k]) {
                        const int winner = k == tox2::pvpPlayer1Slot() ? 1 : 0;
                        const std::uint32_t points = tox2::detail::g_pvp_score[winner].fetch_add(1) + 1u;
                        tox2::logInfo("PVP: round to player {} ({} points)", winner + 1, points);
                        if (tox2::pvpLocalVsDuel() && points < tox2::pvpRoundsToWin() && !loserFrozen[k]) {
                            const std::uint32_t word = tox2Read32(base, actor_slot + 0x28u);
                            loserTick[k] = static_cast<std::uint8_t>(word >> 16) != 0u
                                                   ? static_cast<std::uint8_t>(word >> 16)
                                                   : std::uint8_t{1};
                            loserFrozen[k] = true;
                            tox2Write32(base, actor_slot + 0x28u, word & 0xff00ffffu);
                            tox2::logInfo("PVP: Local VS, slot {} held down until the move back", k);
                        }
                        roundTpDue = true;
                        if (points < tox2::pvpRoundsToWin()) {
                            reviveAt[k] = now + std::chrono::seconds(3);
                            if (tox2::pvpBackOff()) startBackOff();
                        }
                    }
                    if (backOffPort >= 0 && k == tox2::pvpPlayer1Slot()) {
                        const auto ms =
                                std::chrono::duration_cast<std::chrono::milliseconds>(now - backOffStart).count();
                        const std::optional<float> stick = backOffSteer.update(base, backOffRunner, backOffFrom, ms);
                        if (!stick) {
                            backOffPort = -1;
                            tox2::detail::g_pvp_forced_port.store(-1);
                            // The revive follows the back-off at once instead of waiting out the round's 3 s.
                            for (auto& at : reviveAt) {
                                const auto soon = now + std::chrono::milliseconds(300);
                                if (at != std::chrono::steady_clock::time_point{} && at > soon) at = soon;
                            }
                        } else {
                            tox2::detail::g_pvp_forced_buttons.store(tox2::padButtonBit(tox2::PadButton::L2));
                            tox2::detail::g_pvp_forced_left_x.store(tox2::stickByte(std::cos(*stick)));
                            tox2::detail::g_pvp_forced_left_y.store(tox2::stickByte(std::sin(*stick)));
                            tox2::detail::g_pvp_forced_port.store(backOffPort);
                        }
                    }
                    const bool reset = tox2::detail::g_pvp_round_reset.load();
                    const bool revive_waiting_before = reviveAt[k] != std::chrono::steady_clock::time_point{};
                    bool due = revive_waiting_before && now >= reviveAt[k];
                    // Local VS: the skill Recall may stand the loser up by itself a few seconds after the KO; the
                    // Life Bottle waits 4 s for it, and is not sent when Recall did it.
                    constexpr auto kRecallWait = std::chrono::seconds(4);
                    // HP back means Recall stood them up; on the enemy side the game leaves the KO marker set after a
                    // revive, so it is cleared here as after a Life Bottle.
                    if (down && hp != 0u && tox2::pvpLocalVsDuel() && (revive_waiting_before || reviveRequested[k])) {
                        tox2Write32(base, actor_slot + 0x198u, tox2Read32(base, actor_slot + 0x198u) & ~0x2000000u);
                        koLatch[k] = false;
                        down = false;
                        reviveRequested[k] = false;
                        const std::uint32_t full_hp = limit != 0u ? limit : (topHp[k] != 0u ? topHp[k] : hp);
                        tox2Write32(base, hp_addr, full_hp);
                        hp = full_hp;
                        tox2::logInfo("PVP: Local VS, slot {} stood up at full HP, no Life Bottle", k);
                    }
                    if (due && down && tox2::pvpLocalVsDuel() && now - koSince[k] < kRecallWait) {
                        reviveAt[k] = koSince[k] + kRecallWait;
                        due = false;
                    }
                    // Reset revives every knocked-out party member, since P2 may have moved to another fighter.
                    wasDown[k] = down;
                    const std::uint32_t full = limit != 0u ? limit : (topHp[k] != 0u ? topHp[k] : 9999u);
                    // A Life Bottle already on its way is not sent twice (the round's own refill sets the reset flag
                    // while the fighter is still down).
                    const bool bottle_pending = fallbackAt[k] != std::chrono::steady_clock::time_point{};
                    const bool revive_waiting = reviveAt[k] != std::chrono::steady_clock::time_point{};
                    // Reset with a player down and back off on: the winner backs off first and the revive follows
                    // 3 s later, as after a round, so the loser does not stand up next to the winner.
                    // The game's own revive: a standing player is given the item command a Life Bottle use leaves
                    // on the user's actor (+0x474 item 0xd, +0x478 target, start flag 0x4000000 in +0x19c), aimed
                    // at the downed fighter, so the game plays the revive and the stand-up.
                    auto useLifeBottle = [&] {
                        const std::uint32_t other =
                                k == tox2::pvpPlayer1Slot() ? tox2::pvpPlayer2Slot() : tox2::pvpPlayer1Slot();
                        const std::uint32_t user = slotBase + other * kSlotStride;
                        tox2::lendLifeBottle();
                        tox2Write32(base, user + 0x474u, 0xdu);
                        tox2Write32(base, user + 0x478u, actor_slot);
                        tox2Write32(base, user + 0x19cu, tox2Read32(base, user + 0x19cu) | 0x4000000u);
                        tox2::logInfo("PVP: slot {} uses a Life Bottle on slot {}", other, k);
                        // The revive animation keeps the KO marker set for about 2 s, so the check waits longer.
                        fallbackAt[k] = now + std::chrono::seconds(5);
                        stoodUpRefilled[k] = false;
                    };
                    if (reset && !due && player && down && !bottle_pending && tox2::pvpBackOff()) {
                        if (!revive_waiting) {
                            reviveAt[k] = now + std::chrono::seconds(3);
                            if (backOffPort < 0) startBackOff();
                        }
                    } else if ((player && due) || (reset && !bottle_pending && (player || down))) {
                        reviveAt[k] = {};
                        if (down && tox2::pvpLocalVsDuel()) {
                            // Local VS: no Life Bottle; the round flow stands the fighter up (takePvpReviveDowned).
                        } else if (down) {
                            reviveTries[k] = 0u;
                            useLifeBottle();
                        } else {
                            tox2Write32(base, hp_addr, full);
                            hp = full;
                        }
                        // The other player is refilled for the new round as well.
                        if (due) tox2::detail::g_pvp_round_reset.store(true);
                    }
                    // Local VS: the Life Bottle stands the fighter up with part of their HP while the check below waits
                    // 5 s; the round starts at full HP, so they get it at once.
                    if (tox2::pvpLocalVsDuel() && fallbackAt[k] != std::chrono::steady_clock::time_point{} &&
                        hp != 0u && hp < full && !stoodUpRefilled[k]) {
                        stoodUpRefilled[k] = true;  // once per revive: later hits in the same 5 s count
                        tox2Write32(base, hp_addr, full);
                        hp = full;
                        tox2::logInfo("PVP: Local VS, slot {} stood up, HP to full at once", k);
                    }
                    if (fallbackAt[k] != std::chrono::steady_clock::time_point{} && now >= fallbackAt[k]) {
                        fallbackAt[k] = {};
                        tox2::returnLifeBottle();
                        // With HP still 0 the item did not take, and it is sent again (writing the KO state directly
                        // left the fighter lying); Reset retries after the last attempt.
                        // A Life Bottle gives HP back, so HP above 0 means the fighter stood up: on a fighter on the
                        // enemy side the game can leave the KO marker set after the revive, and it is cleared here.
                        constexpr std::uint32_t kRetries = 3;
                        if (down && hp != 0u) {
                            tox2Write32(base, actor_slot + 0x198u, tox2Read32(base, actor_slot + 0x198u) & ~0x2000000u);
                            koLatch[k] = false;
                            down = false;
                        }
                        if (down && reviveTries[k] < kRetries) {
                            reviveTries[k]++;
                            tox2::logInfo("PVP: Life Bottle did not take on slot {}, try {} of {}", k, reviveTries[k],
                                          kRetries);
                            useLifeBottle();
                        } else if (down) {
                            tox2::logInfo("PVP: Life Bottle did not take on slot {}, press Reset to try again", k);
                        } else {
                            tox2::logInfo("PVP: Life Bottle revived slot {}", k);
                            tox2Write32(base, hp_addr, full);
                            hp = full;
                            reviveCheck[k] = now + std::chrono::seconds(1);
                        }
                    }
                    topHp[k] = std::max(topHp[k], hp);
                    // Research: what the revive left a second later.
                    if (reviveCheck[k] != std::chrono::steady_clock::time_point{} && now >= reviveCheck[k]) {
                        reviveCheck[k] = {};
                        tox2::logInfo("PVP: after revive slot {} AC {} marker 0x{:x} hp {}", k,
                                      tox2Read32(base, status + 0x18u),
                                      tox2Read32(base, slotBase + k * kSlotStride + 0x198u), hp);
                    }
                    lastHp[k] = hp;
                }
            }
            // Each finished round gives both players TP, winner and loser alike, up to their max TP (+0x28).
            // Local VS gives none (2026-12-19): TP comes back while being comboed instead.
            if (roundTpDue && tox2::pvpLocalVsDuel()) roundTpDue = false;
            if (roundTpDue) {
                roundTpDue = false;
                for (const std::uint32_t slot : {tox2::pvpPlayer1Slot(), tox2::pvpPlayer2Slot()}) {
                    if (slot >= tox2::kPvpPartySlots || statusOf[slot] == 0u) continue;
                    const std::uint32_t status = statusOf[slot];
                    const std::uint32_t tp = tox2Read32(base, status + 0x14u);
                    const std::uint32_t max_tp = tox2Read32(base, status + 0x28u);
                    tox2Write32(base, status + 0x14u, std::min(tp + kRoundTp, std::max(max_tp, tp)));
                }
                tox2::logInfo("PVP: round gives both players {} TP", kRoundTp);
            }
            // Training: a reset (F7, touchpad, the page) also fills both players' TP and AC at once (RaeveinFG,
            // 2026-12-20); the AC part is done where AC is limited, below.
            static bool trainingFillAc = false;
            if (tox2::detail::g_pvp_round_reset.load() && !roundResetSeen && tox2::pvpTraining()) {
                trainingFillAc = true;
                for (const std::uint32_t slot : {tox2::pvpPlayer1Slot(), tox2::pvpPlayer2Slot()}) {
                    if (slot >= tox2::kPvpPartySlots || statusOf[slot] == 0u) continue;
                    const std::uint32_t max_tp = tox2Read32(base, statusOf[slot] + 0x28u);
                    if (max_tp != 0u && max_tp <= 9999u) tox2Write32(base, statusOf[slot] + 0x14u, max_tp);
                }
                tox2::logInfo("TRAINING: reset fills TP and AC");
            }
            if (tox2::detail::g_pvp_round_reset.load() && !roundResetSeen) {
                roundResetSeen = true;  // this frame refilled both players
            } else if (roundResetSeen) {
                roundResetSeen = false;
                tox2::detail::g_pvp_round_reset.store(false);
            }
            // Even stats: player 2's six stats (two copies in the status object, +0x34 and +0xac, six words each;
            // which one battle uses is not known yet) are set to player 1's, and put back when switched off.
            {
                const std::uint32_t p1 = tox2::pvpPlayer1Slot();
                const std::uint32_t p2 = tox2::pvpPlayer2Slot();
                const bool want = tox2::pvpEvenStats() && p1 < tox2::kPvpPartySlots && p2 < tox2::kPvpPartySlots &&
                                  statusOf[p1] != 0u && statusOf[p2] != 0u;
                if (want && evenStatsOwner != statusOf[p2]) {
                    if (evenStatsOwner != 0u) {
                        for (std::uint32_t i = 0; i < 12u; i++)
                            tox2Write32(base, evenStatsOwner + kStatOffsets[i], savedStats[i]);
                    }
                    evenStatsOwner = statusOf[p2];
                    for (std::uint32_t i = 0; i < 12u; i++)
                        savedStats[i] = tox2Read32(base, evenStatsOwner + kStatOffsets[i]);
                    tox2::logInfo("PVP: even stats on for slot {}", p2);
                }
                if (want) {
                    for (std::uint32_t i = 0; i < 12u; i++) {
                        tox2Write32(base, statusOf[p2] + kStatOffsets[i],
                                    tox2Read32(base, statusOf[p1] + kStatOffsets[i]));
                    }
                } else if (evenStatsOwner != 0u) {
                    for (std::uint32_t i = 0; i < 12u; i++)
                        tox2Write32(base, evenStatsOwner + kStatOffsets[i], savedStats[i]);
                    evenStatsOwner = 0u;
                    tox2::logInfo("PVP: even stats off");
                }
            }
            // AC limit: in 1v1 both players' max AC (record +0x30) is set to the limit and put back when 1v1 or the
            // switch ends; the current AC (+0x18) can rise above it through bonuses. The record is the one the save
            // holds, so saving stays blocked while a max is changed.
            {
                static std::uint32_t acOwner[2] = {};
                static std::array<std::uint32_t, 2> dodgeAc{};    // AC the last held dodge bonus raised to
                static std::array<std::uint32_t, 2> dodgeHeld{};  // dodge bonuses held above the ceiling, at most 2
                static std::uint32_t savedMaxAc[2] = {};
                const std::uint32_t players[2] = {tox2::pvpPlayer1Slot(), tox2::pvpPlayer2Slot()};
                // Each player's max AC: the F3 match's limit, or in Local VS 6 plus 2 for each round lost (the
                // other player's points).
                std::uint32_t maxAc[2] = {tox2::kPvpMaxAc, tox2::kPvpMaxAc};
                const bool infinite_ac = tox2::pvpLocalVsDuel() && tox2::pvpTraining() && tox2::trainingMaxAc() == 0u;
                if (tox2::pvpLocalVsDuel() && tox2::pvpTraining()) {
                    // Training: the F2 window's Max AC for both, no rounds.
                    const std::uint32_t ac = infinite_ac ? tox2::kTrainingInfiniteAc : tox2::trainingMaxAc();
                    maxAc[0] = maxAc[1] = ac;
                } else if (tox2::pvpLocalVsDuel()) {
                    for (std::uint32_t j = 0; j < 2u; j++) {
                        const std::uint32_t lost = std::min(tox2::pvpScore(static_cast<int>(1u - j)), 8u);
                        maxAc[j] = tox2::kLocalVsStartAc + tox2::kLocalVsAcPerLostRound * lost;
                        static std::uint32_t loggedAc[2] = {};
                        if (loggedAc[j] != maxAc[j]) {
                            loggedAc[j] = maxAc[j];
                            tox2::logInfo("PVP: Local VS, player {} max AC {} ({} rounds lost)", j + 1, maxAc[j], lost);
                        }
                    }
                }
                // A save loaded since then brought its own records: nothing to put back.
                if (tox2::takeMaxAcForgotten()) acOwner[0] = acOwner[1] = 0u;
                const bool want = tox2::pvpAcLimit() && players[0] < tox2::kPvpPartySlots &&
                                  players[1] < tox2::kPvpPartySlots && tox2::pvpHostile(players[1]) &&
                                  statusOf[players[0]] != 0u && statusOf[players[1]] != 0u;
                for (std::uint32_t j = 0; j < 2u; j++) {
                    const std::uint32_t status = want ? statusOf[players[j]] : 0u;
                    if (acOwner[j] != status) {
                        if (acOwner[j] != 0u) tox2Write32(base, acOwner[j] + 0x30u, savedMaxAc[j]);
                        acOwner[j] = status;
                        if (status != 0u) savedMaxAc[j] = tox2Read32(base, status + 0x30u);
                        tox2::logInfo("PVP: AC limit {} for player {} (max AC was {})", status != 0u ? "on" : "off",
                                      j + 1, savedMaxAc[j]);
                    }
                    if (acOwner[j] == 0u) continue;
                    tox2Write32(base, acOwner[j] + 0x30u, maxAc[j]);
                }
                // The weapon's AC does not go through +0x30: it lands in the ceiling (+0x6efc), which is the base AC
                // plus one per held bonus (their count at +0x6f68). The base part is held to the limit, so an 8-AC
                // weapon fights with 5 like any other; a held perfect-dodge bonus adds its 1.
                // Local VS balance (RaeveinFG, 2026-12-20): AC refills 1 at a time. The game refills AC to the
                // ceiling at once when a fighter stops attacking, so the ceiling is held `refillShort` below the
                // allowed AC: it drops to the AC left whenever AC is spent, and rises by 1 every kAcRefillStep once
                // the AC has caught up with it. Bonuses still add at once (they raise `allowed`).
                // Refill speed (RaeveinFG): standing still 1 AC per 0.4 s, moving 1 per 3.6 s. Checked every
                // kAcRefillStep; a point needs kAcPointCredit, each check earns the standing or moving credit.
                constexpr auto kAcRefillStep = std::chrono::milliseconds(200);
                constexpr std::uint32_t kAcPointCredit = 180u;
                constexpr std::uint32_t kAcStandingCredit = 90u;  // 2 checks: 0.4 s
                constexpr std::uint32_t kAcMovingCredit = 10u;    // 18 checks: 3.6 s
                // Emptying the gear costs extra (RaeveinFG, 2026-12-20): the refill starts twice as late.
                // First check 0.6 s after emptying: standing, the first point comes at 0.8 s, twice the 0.4 s.
                constexpr auto kAcEmptyDelay = std::chrono::milliseconds(600);
                static std::array<std::uint32_t, 2> refillShort{};
                static std::array<std::uint32_t, 2> refillCredit{};
                static std::array<std::array<float, 2>, 2> refillAt{};  // position at the last refill step
                constexpr float kAcStillDistance = 8.0f;  // moved less than this in a check: standing still
                // How far player `j` moved since the last call for them, which also records where they are now.
                const auto movedSince = [&](std::uint32_t j) {
                    const std::uint32_t self = slotBase + players[j] * kSlotStride;
                    const float x = std::bit_cast<float>(tox2Read32(base, self + 0xe8u));
                    const float z = std::bit_cast<float>(tox2Read32(base, self + 0xf0u));
                    const float dx = x - refillAt[j][0];
                    const float dz = z - refillAt[j][1];
                    refillAt[j] = {x, z};
                    return std::sqrt(dx * dx + dz * dz);
                };
                static std::array<std::uint32_t, 2> refillOwner{};
                static std::array<std::chrono::steady_clock::time_point, 2> refillNext{};
                const auto refillNow = std::chrono::steady_clock::now();
                static std::array<std::uint32_t, 2> acSeen{};
                for (std::uint32_t j = 0; j < 2u; j++) {
                    if (acOwner[j] == 0u) continue;
                    // An attack: AC went down since the last frame (Infinite AC puts it back below, after this).
                    if (const std::uint32_t now_ac = tox2Read32(base, acOwner[j] + 0x18u); now_ac < acSeen[j]) {
                        ++g_attacks[j];
                    }
                    const std::uint32_t bonuses = tox2Read32(base, acOwner[j] + 0x6f68u);
                    const std::uint32_t allowed = maxAc[j] + std::min(bonuses, 16u) + dodgeHeld[j];
                    std::uint32_t target = allowed;
                    const bool instant_ac = tox2::pvpTraining() && tox2::trainingInstantAc();
                    if (tox2::pvpLocalVsDuel() && !infinite_ac && !instant_ac) {
                        if (refillOwner[j] != acOwner[j]) {
                            refillOwner[j] = acOwner[j];
                            refillShort[j] = 0u;
                        }
                        const std::uint32_t ac = tox2Read32(base, acOwner[j] + 0x18u);
                        const std::uint32_t held = allowed - std::min(refillShort[j], allowed);
                        if (ac < held) {
                            refillShort[j] = allowed - ac;  // spent: the refill starts from what is left
                            refillCredit[j] = 0u;
                            movedSince(j);
                            refillNext[j] = refillNow + (ac == 0u ? kAcEmptyDelay : kAcRefillStep);
                        } else if (refillShort[j] > 0u && refillNow >= refillNext[j]) {
                            // The distance moved since the last check decides standing or moving.
                            refillNext[j] = refillNow + kAcRefillStep;
                            refillCredit[j] += movedSince(j) > kAcStillDistance ? kAcMovingCredit : kAcStandingCredit;
                        }
                        if (refillCredit[j] >= kAcPointCredit && refillShort[j] > 0u) {
                            // The game refills only while the fighter stands still, so the point is given here.
                            refillCredit[j] = 0u;
                            --refillShort[j];
                            const std::uint32_t raised = allowed - std::min(refillShort[j], allowed);
                            tox2Write32(base, acOwner[j] + 0x6efcu, raised);
                            if (ac < raised) tox2Write32(base, acOwner[j] + 0x18u, std::min(ac + 1u, raised));
                        }
                        target = allowed - std::min(refillShort[j], allowed);
                    }
                    if (trainingFillAc) {
                        refillShort[j] = 0u;
                        refillCredit[j] = 0u;
                        target = allowed;
                        tox2Write32(base, acOwner[j] + 0x6efcu, allowed);
                        tox2Write32(base, acOwner[j] + 0x18u, allowed);
                    }
                    // Local VS also raises it: a weapon with less AC than the rule (Jude's first gauntlets give 5)
                    // still fights with the rule's max.
                    const std::uint32_t ceiling = tox2Read32(base, acOwner[j] + 0x6efcu);
                    if (ceiling > target || (tox2::pvpLocalVsDuel() && ceiling < target))
                        tox2Write32(base, acOwner[j] + 0x6efcu, target);
                    if (tox2Read32(base, acOwner[j] + 0x18u) > target) tox2Write32(base, acOwner[j] + 0x18u, target);
                    // Infinite AC (Training): AC is kept at the most it can be.
                    if (infinite_ac && tox2Read32(base, acOwner[j] + 0x18u) < allowed)
                        tox2Write32(base, acOwner[j] + 0x18u, allowed);
                    acSeen[j] = tox2Read32(base, acOwner[j] + 0x18u);
                }
                trainingFillAc = false;
                const bool limited = acOwner[0] != 0u || acOwner[1] != 0u;
                tox2::setMaxAcChanged(limited);
                // PvP rules: guarding earns no AC (the game gives a random +1 for it), and critical hits keep adding
                // bonus AC past the game's 3. The game still allows fewer bonuses than the max AC, so AC tops out at
                // twice the max.
                tox2_pvp_guard_ac_off = limited ? 1u : 0u;
                // Local VS keeps the game's cap of 3 (RaeveinFG, 2026-12-20: frequent crits made combos endless).
                tox2_pvp_crit_ac_uncapped = limited && !tox2::pvpLocalVsDuel() ? 1u : 0u;
                // Perfect dodge (Jude's Snap Pivot) earns +1 AC, which the game does not give. The game has no flag
                // the mod knows for it, so it is seen from positions: the dodge puts the fighter behind the
                // opponent, turning its angle around the opponent by more than 135 degrees within 0.3 s at fighting
                // distance, which a normal step does not. The AC stays within the game's ceiling (+0x6efc), since
                // the game clamps every AC change to it.
                {
                    struct Sample {
                        long long ms = 0;
                        float angle = 0.0f;
                        float distance = 0.0f;
                        float x = 0.0f;  // the fighter's own position, to tell who moved
                        float z = 0.0f;
                    };
                    constexpr std::size_t kSamples = 16;
                    constexpr long long kWindowMs = 300;
                    constexpr float kFlip = 2.356f;  // 135 degrees
                    constexpr float kNear = 250.0f;  // a little over twice the usual fighting distance
                    static std::array<std::array<Sample, kSamples>, 2> samples{};
                    static std::array<std::size_t, 2> next{};
                    static std::array<long long, 2> lastDodge{};
                    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count();
                    for (std::uint32_t j = 0; j < 2u; j++) {
                        if (acOwner[j] == 0u) {
                            dodgeAc[j] = dodgeHeld[j] = 0u;
                            continue;
                        }
                        const std::uint32_t self = slotBase + players[j] * kSlotStride;
                        const std::uint32_t other = slotBase + players[1u - j] * kSlotStride;
                        const auto read = [&](std::uint32_t addr) {
                            return std::bit_cast<float>(tox2Read32(base, addr));
                        };
                        const float sx = read(self + 0xe8u);
                        const float sz = read(self + 0xf0u);
                        const float dx = sx - read(other + 0xe8u);
                        const float dz = sz - read(other + 0xf0u);
                        const Sample now_sample{ms, std::atan2(dz, dx), std::hypot(dx, dz), sx, sz};
                        // A held bonus ends once the AC drops below what it raised: the ceiling goes back down, one
                        // step per bonus spent.
                        while (dodgeHeld[j] != 0u && tox2Read32(base, acOwner[j] + 0x18u) < dodgeAc[j]) {
                            const std::uint32_t ceiling = tox2Read32(base, acOwner[j] + 0x6efcu);
                            if (ceiling >= dodgeAc[j]) tox2Write32(base, acOwner[j] + 0x6efcu, ceiling - 1u);
                            dodgeHeld[j]--;
                            dodgeAc[j]--;
                        }
                        auto& ring = samples[j];
                        const Sample& last = ring[(next[j] + kSamples - 1u) % kSamples];
                        if (ms - last.ms < 15) continue;
                        bool flipped = false;
                        for (const Sample& old : ring) {
                            if (old.ms == 0 || ms - old.ms > kWindowMs) continue;
                            if (old.distance > kNear || now_sample.distance > kNear) continue;
                            // The angle flips for both fighters; only the one that moved this far dodged.
                            const float moved = std::hypot(sx - old.x, sz - old.z);
                            if (std::fabs(tox2::wrapAngle(now_sample.angle - old.angle)) > kFlip &&
                                moved > old.distance) {
                                flipped = true;
                            }
                        }
                        ring[next[j]] = now_sample;
                        next[j] = (next[j] + 1u) % kSamples;
                        if (!flipped || ms - lastDodge[j] < 1000) continue;
                        lastDodge[j] = ms;
                        ring = {};
                        // +1 AC, only while below 7 and at most +2 from dodges at a time. At the ceiling the ceiling
                        // is raised by 1 as a game bonus would, and lowered again when the AC is spent below it.
                        constexpr std::uint32_t kDodgeLimit = 7;
                        constexpr std::uint32_t kDodgeBonuses = 2;
                        const std::uint32_t ac = tox2Read32(base, acOwner[j] + 0x18u);
                        const std::uint32_t ceiling = tox2Read32(base, acOwner[j] + 0x6efcu);
                        std::uint32_t raised = ac;
                        if (ac < kDodgeLimit && dodgeHeld[j] < kDodgeBonuses) {
                            raised = ac + 1u;
                            if (raised > ceiling) {
                                tox2Write32(base, acOwner[j] + 0x6efcu, raised);
                                dodgeAc[j] = raised;
                                dodgeHeld[j]++;
                            }
                            tox2Write32(base, acOwner[j] + 0x18u, raised);
                        }
                        tox2::logInfo("PVP: perfect dodge by player {}, AC {} -> {} (distance {:.0f})", j + 1, ac,
                                      raised, now_sample.distance);
                    }
                }
                // AC probe: watched while player 2 is hostile, with or without the AC limit.
                if (acProbeWanted()) {
                    static std::uint32_t watched[2] = {};
                    const bool duel = players[0] < tox2::kPvpPartySlots && players[1] < tox2::kPvpPartySlots &&
                                      tox2::pvpHostile(players[1]);
                    const std::uint32_t target[2] = {duel ? statusOf[players[0]] : 0u,
                                                     duel ? statusOf[players[1]] : 0u};
                    if (target[0] != watched[0] || target[1] != watched[1]) {
                        std::array<std::uintptr_t, 4> host{};
                        for (std::uint32_t j = 0; j < 4u; j++) {
                            const std::uint32_t status = target[j % 2u];
                            const std::uint32_t offset = j < 2u ? 0x18u : 0x6efcu;
                            watched[j % 2u] = status;
                            if (status != 0u) {
                                host[j] = reinterpret_cast<std::uintptr_t>(base) + status + offset;
                                g_ac_last[j].store(tox2Read32(base, status + offset));
                            }
                            g_ac_watch[j].store(host[j]);
                        }
                        g_ac_base.store(base);
                        armAcWatch(host);
                        tox2::logInfo("AC PROBE: watching player 1 0x{:08x}, player 2 0x{:08x}", target[0] + 0x18u,
                                      target[1] + 0x18u);
                    }
                    static std::uint32_t logged = 0;
                    const std::uint32_t next = g_ac_rise_next.load();
                    if (next - logged > kAcRises) logged = next - kAcRises;
                    for (; logged != next; logged++) {
                        const AcRise& rise = g_ac_rises[logged % kAcRises];
                        if (rise.seq.load() != logged + 1u) break;
                        std::string trace;
                        for (const std::uint32_t entry : rise.trace) trace += std::format(" {:08x}", entry);
                        std::string callers;
                        for (const std::uint32_t entry : rise.callers) callers += std::format(" {:08x}", entry);
                        tox2::logInfo("AC PROBE: player {} {} {} -> {} cap {} lr {:08x} callers{} trace{}", rise.player,
                                      rise.ceiling ? "CEILING" : "AC", rise.before, rise.after,
                                      tox2Read32(base, watched[rise.player - 1u] + 0x6efcu), rise.lr, callers, trace);
                    }
                }
            }
            // Snapshot for the overlay.
            std::vector<tox2::PvpActorInfo> snapshot;
            for (std::uint32_t k = 0; k < kSlots; k++) {
                if (role[k] == 0u) continue;
                const std::uint32_t slot = slotBase + k * kSlotStride;
                snapshot.push_back(
                        tox2::PvpActorInfo{.slot = k,
                                           .actor = slot,
                                           .pad = tox2Read32(base, slot + 0x30u),
                                           .side = tox2Read32(base, slot + 0x34u),
                                           .faction = tox2Read32(base, slot + 0x278u),
                                           .target = tox2Read32(base, slot + 0x260u),
                                           .enemy = role[k] == 2u,
                                           .frozen = frozen[k],
                                           .sidelined = k < tox2::kPvpPartySlots && sidelined[k],
                                           .hp = k < tox2::kPvpPartySlots ? partyHp[k] : 0u,
                                           .character = k < tox2::kPvpPartySlots ? partyCharacter[k] : 0u,
                                           .tp = k < tox2::kPvpPartySlots ? partyTp[k] : 0u,
                                           .tp_full = k < tox2::kPvpPartySlots ? partyTpFull[k] : 0u,
                                           .ac = k < tox2::kPvpPartySlots ? partyAc[k] : 0u,
                                           .control_mode = controlModeOf(base, tox2Read32(base, slot + 0x30u))});
            }
            const std::lock_guard<std::mutex> status_lock(g_pvp_status_mutex);
            g_pvp_snapshot = std::move(snapshot);
            g_pvp_snapshot_at = std::chrono::steady_clock::now();
        }
    }
    // --hostile-jude: turn the second player's character against the party. The faction
    // word at +0x278 carries the party bit (0x2) on party actors and not on enemies, so
    // clearing it on the pad-1 actor — and only there — re-sides him without touching
    // Ludger (pad 0) or the enemies (bit already clear, so they never reach the write).
    // The clear is repeated every frame because the game rewrites the word as its
    // engagement bit (0x1) toggles; the write preserves every other bit, and only the
    // first flip per actor is logged, so the session log proves the flip fired.
    if (tox2::hostileJudeEnabled() && tox2Read32(base, actor + 0x30u) == 1u) {
        const std::uint32_t faction = tox2Read32(base, actor + 0x278u);
        if ((faction & 0x2u) != 0u) {
            const std::uint32_t flipped = faction & ~0x2u;
            tox2Write32(base, actor + 0x278u, flipped);
            static std::mutex hostileMutex;
            static std::unordered_set<std::uint32_t> hostileFlipped;
            bool firstFlip = false;
            {
                const std::lock_guard<std::mutex> lock(hostileMutex);
                firstFlip = hostileFlipped.insert(actor).second;
            }
            if (firstFlip) {
                tox2::logInfo("HOSTILE: actor 0x{:x} faction 0x{:x} -> 0x{:x}", actor, faction, flipped);
            }
        }
    }
    std::vector<DiffLine> lines;
    std::uint32_t identity[6] = {};
    bool newActor = false;
    std::uint32_t subObject = 0;
    bool newSub = false;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        // `probe` logs every change between small values (0-12) without the budget: research for an AC limit,
        // whose counter changes with each attack.
        auto runDiff = [&](DiffWatch& watch, std::uint32_t object, std::uint32_t words, bool sub, bool probe = false) {
            for (std::uint32_t i = 0; i < words; i++) {
                const std::uint32_t value = tox2Read32(base, object + i * 4u);
                if (!watch.seen) {
                    watch.prev[i] = value;
                    continue;
                }
                if (watch.prev[i] == value) continue;
                const std::uint32_t before = watch.prev[i];
                watch.prev[i] = value;
                const std::uint32_t n = ++watch.changes[i];
                // The gate's flag words churn with battle state and can burn the budget
                // before a flip happens, so they always log.
                const bool flagWord =
                        !sub && (i * 4u == 0x194u || i * 4u == 0x198u || i * 4u == 0x19cu || i * 4u == 0x1a0u);
                const bool small = probe && before <= 12u && value <= 12u;
                if (flagWord || small || n <= kLogBudget) {
                    lines.push_back({object, i * 4u, before, value, n, sub});
                }
            }
            watch.seen = true;
        };
        DiffWatch& watch = actorWatch[actor];
        newActor = !watch.seen;
        if (newActor) {
            identity[0] = tox2Read32(base, actor + 0x30u);
            identity[1] = tox2Read32(base, actor + 0x60u);
            identity[2] = tox2Read32(base, actor + 0x68u);
            identity[3] = tox2Read32(base, actor + 0x50u);
            identity[4] = tox2Read32(base, actor + 0x74u);
            identity[5] = tox2Read32(base, actor + 0x540u);
        }
        const bool player1 = tox2Read32(base, actor + 0x30u) == 0u;
        runDiff(watch, actor, kActorWords, false, player1);
        subObject = tox2Read32(base, actor + 0x74u);
        if (rangeOk(subObject, kSubBytes)) {
            DiffWatch& sub = subWatch[subObject];
            newSub = !sub.seen;
            runDiff(sub, subObject, kSubWords, true);
        }
        // The control mode may live in the persistent per-character records the identity
        // fields point at (+0x60/+0x68, 0x80 bytes each by their allocation spacing), not
        // in the battle actor itself; diff them on the same terms.
        const std::uint32_t recordFields[2] = {0x60u, 0x68u};
        for (const std::uint32_t field : recordFields) {
            const std::uint32_t record = tox2Read32(base, actor + field);
            if (rangeOk(record, 0x80u)) {
                runDiff(subWatch[record], record, 0x80u / 4u, true);
            }
        }
        const std::uint32_t status = tox2Read32(base, actor + 0x4cu);
        if (player1 && rangeOk(status, kActorBytes)) runDiff(subWatch[status], status, kActorWords, true, true);
    }
    if (newActor) {
        tox2::logInfo(
                "ACTOR NEW: actor 0x{:x} pad {} id60 0x{:x} id68 0x{:x} p50 0x{:x} p74 "
                "0x{:x} p540 0x{:x}",
                actor, identity[0], identity[1], identity[2], identity[3], identity[4], identity[5]);
    }
    if (newSub) tox2::logInfo("ACTOR SUB: actor 0x{:x} obj 0x{:x}", actor, subObject);
    for (const DiffLine& line : lines) {
        tox2::logInfo("ACTOR DIFF: {} 0x{:x} off 0x{:x} 0x{:x} -> 0x{:x} n {}", line.sub ? "sub" : "actor", line.object,
                      line.offset, line.before, line.after, line.n);
    }
}

}  // extern "C"

// The PvP section of the overlay reads these (outside the extern "C" block above).
namespace tox2 {
std::vector<PvpActorInfo> pvpSnapshot() {
    const std::lock_guard<std::mutex> lock(g_pvp_status_mutex);
    // Battle actors refresh it every frame; outside battles nothing does, so an old one means the battle is over.
    if (std::chrono::steady_clock::now() - g_pvp_snapshot_at > std::chrono::seconds(1)) return {};
    return g_pvp_snapshot;
}

std::string pvpSiteStatus() {
    const std::lock_guard<std::mutex> lock(g_pvp_status_mutex);
    return g_pvp_site_status;
}
}  // namespace tox2

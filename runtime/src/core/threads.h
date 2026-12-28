#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/latency_stats.h"
#include "tox2/ppu_context.h"

namespace tox2 {

class GuestThread;

// Who is waiting for or holding the guest lock. Guest threads are Ppu or PpuHigh by their lv2 priority at the time
// of the call; host threads name themselves once with setGuestLockClass (default Other).
enum class GuestLockClass : std::uint8_t { Ppu, PpuHigh, Spu, Audio, Rsx, Other };
inline constexpr std::size_t kGuestLockClassCount = 6;
inline constexpr std::int32_t kPpuHighPriorityBelow = 100;  // lv2 priority; the game's sound threads use 0

void setGuestLockClass(GuestLockClass cls);  // thread-local; for host threads
// The test override's class if set, else the explicit class if set, else Ppu/PpuHigh for a guest thread, else Other.
GuestLockClass currentGuestLockClass();
// The lv2 priority the calling thread queues with for the guest lock: the test override if set, else the guest
// thread's priority unless the thread named an explicit host class, else nullopt (a host-class thread).
std::optional<std::int32_t> currentPpuPriority();
// For tests: the calling host thread queues as a PPU thread of this lv2 priority (class Ppu, or PpuHigh below
// kPpuHighPriorityBelow); nullopt restores its own identity. Thread-local.
void setGuestLockPpuPriorityForTesting(std::optional<std::int32_t> priority);
std::string_view guestLockClassName(GuestLockClass cls);  // "ppu", "ppu-high", "spu", "audio", "rsx", "other"
// A nonzero number that names the calling host thread, assigned on first use. GuestLock and PpuSlots record it to tell
// which thread holds them.
std::uint64_t currentThreadIdentity();

// Thresholds of the `over` counts in GuestLockStats.
inline constexpr std::uint64_t kGuestLockWaitOverUs = 1000;
inline constexpr std::uint64_t kGuestLockHoldOverUs = 1000;
inline constexpr std::uint64_t kGuestLockHandoffOverUs = 100;
// A hold at least this long is counted in GuestLockStats::long_holds and logged (rate-limited).
inline constexpr std::uint64_t kGuestLockLongHoldUs = 5000;

// What the calling thread is executing on the host side, for naming the code behind a long guest lock hold. Labels
// are static strings: setting one is a pointer compare and up to three thread-local stores. `hold_last` is the last
// label set since the thread's current hold of the guest lock began, and `hold_prev` the one it replaced (both reset by
// GuestLock when a hold starts): a release inside a labelled call has hold_last == current, so hold_prev is the only
// trace of what ran before it.
struct ActivityLabels {
    const char* current = nullptr;
    const char* hold_last = nullptr;
    const char* hold_prev = nullptr;
};
inline thread_local ActivityLabels t_activity;

// Names the code the thread runs from construction to destruction, restoring the enclosing label afterwards.
class ActivityScope {
public:
    explicit ActivityScope(const char* what) : previous_(t_activity.current) {
        t_activity.current = what;
        const char* last = t_activity.hold_last;
        if (last != what) {
            t_activity.hold_prev = last;
            t_activity.hold_last = what;
        }
    }
    ~ActivityScope() { t_activity.current = previous_; }
    ActivityScope(const ActivityScope&) = delete;
    ActivityScope& operator=(const ActivityScope&) = delete;

private:
    const char* previous_;
};

struct GuestLockClassStats {
    LatencySnapshot wait;                        // entry -> turn; 0 when uncontended
    LatencySnapshot hold;                        // turn -> unlock()
    std::uint64_t contended = 0;                 // acquisitions that had to queue
    std::uint64_t ahead_sum = 0, ahead_max = 0;  // waiters queued ahead when it queued (contended acquisitions only)
    // Approximate attribution: per holder class, the hold time that ended while this class waited (from the holder
    // classes' cumulative hold sums when it queued and at turn). Only contended acquisitions add to it.
    std::array<std::uint64_t, kGuestLockClassCount> waited_behind_us{};
};

// The call a PPU-class thread was in when it waited for the kernel lock, from its ActivityScope label:
//   Lwmutex: starts with "sys_lwmutex_"; TimerSleep: "sys_timer_usleep" or "sys_timer_sleep"; Gcm: starts with
//   "cellGcm" or "_cellGcm"; Other: any other label; None: no label.
enum class KernelWaitBucket : std::uint8_t { Lwmutex, TimerSleep, Gcm, Other, None };
inline constexpr std::size_t kKernelWaitBucketCount = 5;

struct KernelWaitByCall {
    std::array<std::uint64_t, kKernelWaitBucketCount> wait_us{}, count{};
};

struct GuestLockStats {
    std::array<GuestLockClassStats, kGuestLockClassCount> classes;
    // Split modes only: contended acquisitions of PPU-class threads (Ppu, PpuHigh), by the call that waited.
    KernelWaitByCall ppu_wait_by_call;
    LatencySnapshot handoff;                          // unlock() of the previous holder -> turn of a waiting acquirer
    std::uint64_t wakeups = 0, spurious_wakeups = 0;  // waiter wake-ups, and those that found it was not their turn
    // Hold time of PPU-class holders, and the part of it during which another PPU-class thread was queued (from the
    // later of the hold start and that waiter's arrival): what a second PPU hardware thread could have run.
    std::uint64_t ppu_hold_us = 0, ppu_hold_overlap_us = 0;
    std::uint64_t long_holds = 0;  // holds of at least kGuestLockLongHoldUs, logged or not
};

// The lock for lv2/HLE state, and in legacy mode also the right to run guest code. A legacy guest thread takes it when
// it starts and gives it up only inside tox2Yield, blockingWait and exitCurrentThread, so guest threads never run in
// parallel. In the split modes (--ppu-threads 1|2) it is the kernel lock: guest threads hold it only inside kernel
// sections (KernelSection) and host threads keep taking it as before, while the right to run guest code is a PpuSlots
// slot. Its class and queueing rules are the same in both modes except for the alternation rule below.
// Waiters queue in a list of nodes on their own stacks and unlock() hands the lock directly to one of them, waking
// only that thread. Host-class waiters (spu, audio, rsx, other) keep their arrival order. PPU waiters fill the "PPU
// slots" of that order: when the oldest queued entry is a PPU one, the slot goes to the PPU waiter with the lowest
// lv2 priority number (then the earliest queue order), except that, with alternation on (legacy), the thread which held
// the lock last yields the slot to the second best, so the top two ready PPU threads alternate like lv2's two hardware
// threads (a thread that only let host waiters in, through yieldToHostWaiters, keeps its turn). There is no
// displacement of the holder and set/get_priority only store and return the value; a waiter uses the priority it had
// when it queued. In legacy mode the creation rule of sys_ppu_thread_create (startGuestThreadFirst) follows from this:
// a new thread with a numerically lower priority than its creator takes the lock before the creator continues.
//
// Waits and holds are timed per GuestLockClass; recording takes no lock beyond the one the operation already needs.
class GuestLock {
public:
    void lock();
    void unlock();
    // sys_ppu_thread_yield without a switch: when host-class threads wait, hands the lock to the oldest of them and
    // queues the caller (fresh arrival order, but its own PPU tag and the resume flag), so that it gets the lock back
    // after the host waiters queued before it and before any PPU waiter it outranks. Returns false and keeps the lock
    // when no host-class thread waits. Holder only.
    bool yieldToHostWaiters();

    // Number of threads queued behind the holder. Meant to be asked by the holder; a thread counts
    // once its place in the queue is fixed.
    std::size_t waiterCount() const {
        const std::uint64_t n = outstanding_.load(std::memory_order_relaxed);
        return n > 0 ? static_cast<std::size_t>(n - 1) : 0;
    }
    bool hasWaiters() const { return waiterCount() > 0; }
    // Holder only. Exact for the holder: entries leave the queue only when the holder releases, and a waiter that
    // arrives concurrently is equivalent to one that arrived just after the call.
    bool hasPpuWaiterAtOrAbove(std::int32_t priority) const {  // priority numerically <=
        return best_ppu_priority_.load(std::memory_order_relaxed) <= priority;
    }
    bool hasHostWaiters() const { return host_waiters_.load(std::memory_order_relaxed) != 0; }
    // Releases so far; a holder that gave the lock up and got it back compares it to see whether anyone ran meanwhile.
    std::uint64_t releaseCount() const { return releases_.load(std::memory_order_relaxed); }

    // True when the calling thread took the lock and has not released it. Any thread.
    bool heldByCurrentThread() const;
    // Turns the alternation rule of the PPU choice on (the default) or off. Only while nobody holds or waits.
    void setAlternation(bool on) { alternation_.store(on, std::memory_order_relaxed); }

    GuestLockStats stats() const;  // any thread

    // Describes a long hold for the log line. Captured by the holder before it releases (it reads the holder's
    // thread-local state), formatted and emitted only after mutex_ is released.
    struct LongHoldReport {
        std::uint64_t hold_us = 0;  // 0: not a long hold
        GuestLockClass holder = GuestLockClass::Other;
        const GuestThread* thread = nullptr;
        const char* at_release = nullptr;
        const char* last_in_hold = nullptr;
        const char* previous_in_hold = nullptr;
        // CPU cycles the holder's thread ran during the hold (QueryThreadCycleTime): a wall time far above the CPU
        // time means the host descheduled it. Measured for PPU-class holders only; the call is too costly for the
        // many short holds of the host classes.
        bool has_cpu = false;
        std::uint64_t cpu_cycles = 0;
    };
    // Converts thread cycles to milliseconds, with the ratio measured at startup.
    static double cyclesToMs(std::uint64_t cycles);

private:
    struct Waiter;  // lives on the waiting thread's stack

    struct ClassCounters {
        LatencyStats wait{kGuestLockWaitOverUs};
        LatencyStats hold{kGuestLockHoldOverUs};
        std::atomic<std::uint64_t> contended{0}, ahead_sum{0}, ahead_max{0};
        std::array<std::atomic<std::uint64_t>, kGuestLockClassCount> waited_behind_us{};
    };

    // Under mutex_. The waiter to serve next, nullptr when nobody waits.
    Waiter* chooseNext();
    // Under mutex_.
    void unlink(Waiter* waiter);
    static LongHoldReport captureLongHold(std::uint64_t hold_us, GuestLockClass holder, std::uint64_t start_cycles);
    // Touches no member, so it may run after the lock was passed on.
    static void emitLongHold(const LongHoldReport& report, std::chrono::steady_clock::time_point now);

    // Under mutex_. Takes the release into the statistics.
    void noteRelease(std::chrono::steady_clock::time_point now, GuestLockClass holder, std::uint64_t hold_us);
    // Under mutex_. Unlinks `next`, marks it granted and wakes it; the woken thread sets the holder fields.
    void grant(Waiter* next);
    void refreshMirrors();  // under mutex_; recomputes best_ppu_priority_ and host_waiters_ from the list
    // Under `lock` (a lock on mutex_): links `node`, waits for its grant, releases `lock` and records the wait.
    void enqueueAndWait(std::unique_lock<std::mutex>& lock, Waiter& node);

    std::mutex mutex_;
    Waiter* head_ = nullptr;               // guarded by mutex_; arrival order
    Waiter* tail_ = nullptr;               // guarded by mutex_
    bool held_ = false;                    // guarded by mutex_; false implies an empty list
    std::uint64_t next_seq_ = 0;           // guarded by mutex_
    std::uint64_t next_ppu_tag_ = 0;       // guarded by mutex_; lv2 order within a priority
    std::uint64_t last_ppu_identity_ = 0;  // guarded by mutex_; the PPU thread granted the lock last
    // Mirrors of the list for the holder, written under mutex_ with a plain load + store.
    std::atomic<std::int32_t> best_ppu_priority_{std::numeric_limits<std::int32_t>::max()};  // min over queued PPU
    std::atomic<std::uint32_t> host_waiters_{0};
    std::atomic<std::uint64_t> outstanding_{0};  // holder plus waiters; written under mutex_
    std::atomic<std::uint64_t> releases_{0};
    std::atomic<bool> alternation_{true};
    // currentThreadIdentity() of the holder, 0 when free. Written by the thread that takes the lock (before it returns)
    // and by the releasing holder, so a thread reads its own identity or a stale one of another thread, never a false
    // match.
    std::atomic<std::uint64_t> holder_identity_{0};

    // The holder's own state: written by a thread when it gets its turn and read only by that thread in
    // unlock(), before the lock is passed on.
    std::chrono::steady_clock::time_point hold_start_{};
    std::uint64_t hold_start_cycles_ = 0;  // the PPU-class holder thread's cycle count at hold_start_
    GuestLockClass holder_class_ = GuestLockClass::Other;
    std::uint64_t holder_ppu_tag_ = 0;  // PPU holder: the tag it was granted or drew; reused by yieldToHostWaiters
    // Written in unlock() under mutex_; waiters diff it between queueing and their turn.
    std::chrono::steady_clock::time_point released_at_{};            // guarded by mutex_
    std::array<std::uint64_t, kGuestLockClassCount> hold_sum_us_{};  // guarded by mutex_

    std::array<ClassCounters, kGuestLockClassCount> classes_;
    LatencyStats handoff_{kGuestLockHandoffOverUs};
    std::atomic<std::uint64_t> wakeups_{0}, spurious_wakeups_{0};
    // Written under mutex_ in unlock(), so a plain load + store is enough; atomic for stats().
    std::atomic<std::uint64_t> ppu_hold_us_{0}, ppu_hold_overlap_us_{0};
    std::atomic<std::uint64_t> long_holds_{0};  // written under mutex_ in noteRelease
    // Written by the waiter after its turn, outside mutex_, so these are read-modify-write adds.
    std::array<std::atomic<std::uint64_t>, kKernelWaitBucketCount> ppu_wait_by_call_us_{}, ppu_wait_by_call_count_{};
};

GuestLock& guestLock();

// The most PPU slots a PpuSlots can have (the PS3 has two PPU hardware threads).
inline constexpr unsigned kMaxPpuSlots = 2;

struct PpuSlotStats {
    std::array<LatencySnapshot, 2> wait;  // [0] ppu, [1] ppu-high: queue -> grant; 0 when a slot was free
    std::uint64_t acquisitions = 0, contended = 0;
    std::uint64_t held_us = 0;          // sum of completed holds (slot-microseconds); open holds are not included
    std::uint64_t parallel_us = 0;      // wall time with two slots held
    std::uint64_t full_waiting_us = 0;  // wall time with every slot held and at least one waiter queued
};

// The right to execute guest code: up to `capacity` threads hold a slot at once, the rest queue. Selection follows the
// GuestLock rule for PPU waiters, strictly: the lowest lv2 priority number, then the earliest queue order, with the
// priority captured when the thread queued. release() hands its slot straight to the chosen waiter. There is no
// displacement of a holder, and no alternation rule: the hardware threads are real here, so the top `capacity` ready
// threads hold the slots and a lower-ranked one waits. Waiters are nodes on their own stacks, each with its own
// condition variable, so the acquire and release paths allocate nothing.
class PpuSlots {
public:
    explicit PpuSlots(unsigned capacity);  // 1..kMaxPpuSlots
    PpuSlots(const PpuSlots&) = delete;
    PpuSlots& operator=(const PpuSlots&) = delete;

    void setCapacity(unsigned capacity);  // only while idle (no holder, no waiter)
    unsigned capacity() const { return capacity_.load(std::memory_order_relaxed); }
    // Queues with currentPpuPriority().value_or(lowest) and a fresh order tag when every slot is held.
    void acquire();
    void release();  // holder only
    // Holder only. When a waiter is queued: gives the slot up (the next holder is chosen while the caller is not
    // queued) and queues again with a fresh tag, atomically, so the caller is already queued when the waiter it served
    // finishes; returns true. Returns false and keeps the slot when nobody waits.
    bool yield();
    // Priority numerically <=. Exact for the sole holder at capacity 1: entries leave the queue only when a holder
    // releases, and a waiter that arrives concurrently is equivalent to one that arrived just after the call. At
    // capacity 2 the other holder's release can dequeue the entry concurrently, so the answer is a hint.
    bool hasWaiterAtOrAbove(std::int32_t priority) const {
        return best_priority_.load(std::memory_order_relaxed) <= priority;
    }
    // Threads queued; a thread counts once its place in the queue is fixed.
    std::size_t waiterCount() const { return waiters_.load(std::memory_order_relaxed); }
    // acquire() calls so far, contended or not. Counted once the caller's place is fixed (queued or holding), so a
    // caller polling for a new thread's arrival never sees it before the thread is in the queue.
    std::uint64_t arrivals() const { return arrivals_.load(std::memory_order_acquire); }
    std::uint64_t releaseCount() const { return releases_.load(std::memory_order_relaxed); }
    bool heldByCurrentThread() const;
    PpuSlotStats stats() const;  // any thread

private:
    struct Waiter;  // lives on the waiting thread's stack

    struct Holder {
        std::atomic<std::uint64_t> identity{0};         // 0: free; atomic so heldByCurrentThread() needs no mutex
        std::chrono::steady_clock::time_point start{};  // guarded by mutex_
    };

    // Under `lock` (a lock on mutex_): takes a free slot or queues, waits for the grant and records the wait.
    void takeOrWait(std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point now);
    // Under mutex_. Ends the calling thread's hold and grants its slot to the best waiter, if any.
    void releaseLocked(std::chrono::steady_clock::time_point now);
    // Under mutex_. Adds the time since the last change of busy_ or of the queue to the integrals.
    void advanceTime(std::chrono::steady_clock::time_point now);
    void refreshMirrors();  // under mutex_; recomputes best_priority_ and waiters_ from the list

    mutable std::mutex mutex_;
    Waiter* head_ = nullptr;      // guarded by mutex_; arrival order
    Waiter* tail_ = nullptr;      // guarded by mutex_
    unsigned busy_ = 0;           // guarded by mutex_; slots held, 0..capacity_. busy_ < capacity_ implies no waiter
    std::uint64_t next_tag_ = 0;  // guarded by mutex_; lv2 order within a priority
    std::array<Holder, kMaxPpuSlots> holders_;
    std::atomic<unsigned> capacity_;
    // Mirrors of the list, written under mutex_ with a plain load + store.
    std::atomic<std::int32_t> best_priority_{std::numeric_limits<std::int32_t>::max()};
    std::atomic<std::size_t> waiters_{0};
    std::atomic<std::uint64_t> arrivals_{0}, releases_{0};

    std::array<LatencyStats, 2> wait_{LatencyStats{kGuestLockWaitOverUs}, LatencyStats{kGuestLockWaitOverUs}};
    // Written under mutex_ with a plain load + store; atomic for stats(). Times are kept in nanoseconds so that many
    // short intervals do not lose their sub-microsecond parts.
    std::atomic<std::uint64_t> acquisitions_{0}, contended_{0};
    std::atomic<std::uint64_t> held_ns_{0}, parallel_ns_{0}, full_waiting_ns_{0};
    std::chrono::steady_clock::time_point last_change_{};  // guarded by mutex_
};

// Leaked, like guestLock(). Capacity 1 until setCapacity changes it.
PpuSlots& ppuSlots();

// --ppu-threads: how guest code is serialised.
//   Legacy: guestLock() is both the right to run guest code and the lock for lv2/HLE state, as it always was.
//   Split1/Split2: a guest thread holds a PpuSlots slot (capacity 1 or 2) whenever it runs guest code or a handler, and
//   guestLock() only inside kernel sections. Lock order: slot, then kernel lock, then everything else; a thread never
//   waits for a slot while it holds the kernel lock.
enum class PpuThreadsMode : std::uint8_t { Legacy, Split1, Split2 };

namespace detail {
inline std::atomic<PpuThreadsMode> g_ppu_threads_mode{PpuThreadsMode::Legacy};
}  // namespace detail

// Set before any guest thread starts; tests switch only while no guest-like thread holds or waits for a slot or the
// guest lock. Also sets the capacity of ppuSlots() and the alternation rule of guestLock().
void setPpuThreadsMode(PpuThreadsMode mode);
inline PpuThreadsMode ppuThreadsMode() { return detail::g_ppu_threads_mode.load(std::memory_order_relaxed); }
inline bool splitPpuMode() { return ppuThreadsMode() != PpuThreadsMode::Legacy; }

// Split modes: holds guestLock() for its scope unless the calling thread already holds it, so sections nest for free.
// Legacy: does nothing (the caller already holds the one lock). A section that is left through exitCurrentThread never
// runs its destructor; exitCurrentThread releases the lock itself.
class KernelSection {
public:
    KernelSection() : taken_(splitPpuMode() && takeKernelLock()) {}
    ~KernelSection() {
        if (taken_) guestLock().unlock();
    }
    KernelSection(const KernelSection&) = delete;
    KernelSection& operator=(const KernelSection&) = delete;

private:
    static bool takeKernelLock();  // false when the calling thread already holds it
    bool taken_;
};

// Split modes: when the calling thread holds guestLock(), releases it for the scope and takes it again at the end,
// after any slot operation inside the scope, which keeps the lock order. Legacy: does nothing.
class KernelExit {
public:
    KernelExit() : released_(splitPpuMode() && releaseKernelLock()) {}
    ~KernelExit() {
        if (released_) guestLock().lock();
    }
    KernelExit(const KernelExit&) = delete;
    KernelExit& operator=(const KernelExit&) = delete;

private:
    static bool releaseKernelLock();  // false when the calling thread does not hold it
    bool released_;
};

// Split modes: gives up the kernel lock and, when the calling thread holds one, its PPU slot for the scope, so a slow
// host call (file I/O) blocks neither other kernel sections nor a slot. At the end the slot comes back first and the
// kernel lock last, the lock order. The scope must not touch state the kernel lock guards. Legacy: does nothing.
class HostCallRegion {
public:
    HostCallRegion();
    ~HostCallRegion();
    HostCallRegion(const HostCallRegion&) = delete;
    HostCallRegion& operator=(const HostCallRegion&) = delete;

private:
    KernelExit leave_kernel_;  // destroyed after the destructor's body, so the kernel lock is taken last
    bool holds_slot_;
};

// The lockable blockingWait waits with. Legacy: forwards to guestLock(). Split modes: unlock() releases guestLock(),
// then the caller's slot if it holds one (remembered in a thread-local flag until the matching lock()); lock() takes
// that slot first, then guestLock(). So a woken thread gets a slot by the priority rules before it competes for the
// kernel lock, and a host thread (no slot) only takes the kernel lock again.
class GuestWaitLock {
public:
    void lock();
    void unlock();
};
GuestWaitLock& guestWaitLock();

// Whether the calling thread may block in blockingWait: always in legacy mode, in split modes only with the kernel
// lock held (the wait releases it; a path that waits without it would race lv2 state). blockingWait stops with a fatal
// internal error when this is false.
inline bool blockingWaitAllowed() { return !splitPpuMode() || guestLock().heldByCurrentThread(); }
[[noreturn]] void failBlockingWait(const char* what);

// For tests: while set, a long hold is passed to the observer instead of being logged. Called by the releasing thread,
// after the lock was passed on; a null observer restores logging.
using GuestLockLongHoldObserver = void (*)(const GuestLock::LongHoldReport&);
void setGuestLockLongHoldObserverForTesting(GuestLockLongHoldObserver observer);

enum class ThreadState { Created, Running, Blocked, Exited };

struct GuestThreadParams {
    std::uint32_t entry_opd = 0;
    std::uint64_t arg0 = 0, arg1 = 0;
    std::int32_t priority = 1001;
    std::uint32_t stack_size = 0;
    std::uint32_t tls_r13 = 0;
    bool joinable = false;
    // A runtime-internal thread (for example the GCM interrupt thread): it does not count toward
    // stall detection or toward "guest threads left".
    bool service = false;
    std::string name;
};

class GuestThread {
public:
    GuestThread(std::uint32_t id, const GuestThreadParams& params, std::uint32_t stack_addr, std::uint32_t stack_size);
    GuestThread(const GuestThread&) = delete;
    GuestThread& operator=(const GuestThread&) = delete;

    std::uint32_t id() const { return id_; }
    const std::string& name() const { return name_; }
    // Fully set up by prepareGuestThread; the host thread runs it as it is.
    Tox2PpuContext& context() { return context_; }
    // Atomic because GuestLock::lock() classifies the caller by it before the caller holds the guest lock.
    std::int32_t priority() const { return priority_.load(std::memory_order_relaxed); }
    void setPriority(std::int32_t priority) { priority_.store(priority, std::memory_order_relaxed); }

    std::uint32_t stackAddr() const { return stack_addr_; }
    std::uint32_t stackSize() const { return stack_size_; }
    std::uint32_t tlsR13() const { return tls_r13_; }
    std::uint32_t entryOpd() const { return entry_opd_; }
    bool joinable() const { return joinable_; }
    void detach() { joinable_ = false; }  // under the kernel lock
    bool service() const { return service_; }
    std::uint64_t exitValue() const { return exit_value_; }
    void setExitValue(std::uint64_t value) { exit_value_ = value; }

    ThreadState state() const { return state_.load(); }
    void setState(ThreadState state) { state_.store(state); }
    const char* blockedIn() const { return blocked_in_.load(); }
    bool indefiniteWait() const { return indefinite_wait_.load(); }
    // Milliseconds on a steady clock at which the current wait began.
    std::int64_t blockedSinceMs() const { return blocked_since_ms_.load(); }
    void setBlocked(const char* what, bool indefinite, std::int64_t since_ms) {
        blocked_in_.store(what);
        indefinite_wait_.store(indefinite);
        blocked_since_ms_.store(since_ms);
        state_.store(ThreadState::Blocked);
    }
    std::condition_variable_any& joiners() { return joiners_; }

    // Set (and waiters woken) the first time the thread reaches a place where legacy mode would let a queued thread
    // in: a yield, a blocking wait, or exit. startGuestThreadFirst waits for it in the split modes, where a thread that
    // keeps its slot hands nothing over.
    void markFirstRelease() {
        if (first_release_.load(std::memory_order_relaxed)) return;
        first_release_.store(true, std::memory_order_release);
        first_release_.notify_all();
    }
    void waitFirstRelease() {
        while (!first_release_.load(std::memory_order_acquire)) first_release_.wait(false, std::memory_order_acquire);
    }

private:
    std::uint32_t id_;
    std::string name_;
    std::atomic<std::int32_t> priority_;
    std::uint32_t stack_addr_, stack_size_, tls_r13_, entry_opd_;
    bool joinable_;
    bool service_;
    std::uint64_t exit_value_ = 0;
    std::atomic<ThreadState> state_{ThreadState::Created};
    std::atomic<const char*> blocked_in_{nullptr};
    std::atomic<bool> indefinite_wait_{false};
    std::atomic<std::int64_t> blocked_since_ms_{0};
    std::atomic<bool> first_release_{false};
    std::condition_variable_any joiners_;
    Tox2PpuContext context_{};
};

// The guest thread running on the calling host thread; nullptr on host threads.
GuestThread* currentThread();
GuestThread* findThread(std::uint32_t id);

// Allocates the stack, sets the initial registers and registers the thread in state Created.
// The caller may adjust the context and then calls startGuestThread. Returns nullptr when no
// stack is available.
GuestThread* prepareGuestThread(const GuestThreadParams& params);

// Starts the host thread of a prepared guest thread.
void startGuestThread(GuestThread* thread);

// Longest wait of startGuestThreadFirst for the new host thread to queue for the guest lock or a PPU slot.
inline constexpr std::chrono::microseconds kStartFirstBound{5000};

// Starts `thread` and lets it run before the caller continues. Legacy: snapshots guestLock().waiterCount(), starts the
// host thread, waits (polling, at most `bound`) until the waiter count has grown, then yieldGuestLock(). The new host
// thread queues asynchronously and yieldGuestLock() does nothing while nobody waits, so a bare yield would be a timing
// bet. Split modes: the same poll on ppuSlots().arrivals(), then the caller gives up the kernel lock and its slot and
// waits until the new thread reached its first release point (GuestThread::markFirstRelease); the poll only shows
// that the thread started, since arrivals() also grows when a slot holder yields. Returns false when the poll timed
// out; the thread is started anyway and the caller keeps its lock and slot. Called by a guest thread holding the guest
// lock (legacy) or a slot (split modes).
bool startGuestThreadFirst(GuestThread* thread, std::chrono::microseconds bound = kStartFirstBound);

// Runs `body` on a new detached host thread with a stack of `stack_bytes`. It is not a guest thread
// (no guest lock, no census entry); it is for host work that needs more than the default stack,
// such as the RSX consumer compiling shaders. The size is ignored on Windows, where the thread
// keeps the default stack.
void startHostThread(std::function<void()> body, std::size_t stack_bytes);

// prepareGuestThread + startGuestThread. Returns the new thread id, 0 on failure.
std::uint32_t createGuestThread(const GuestThreadParams& params);

// Marks the calling thread Exited, wakes its joiners, releases the guest lock (legacy) or the kernel lock and the PPU
// slot (split modes) and ends the host thread. Legacy: must be called with the guest lock held. Split modes: takes the
// kernel lock if the caller does not hold it and releases it whenever the caller holds it at the end, whoever took it:
// the call can come from inside a handler's KernelSection, whose destructor never runs across the thread's end.
[[noreturn]] void exitCurrentThread(std::uint64_t value);

// Legacy: releases the guest lock and takes it again, so the next waiter by the GuestLock rules runs first. The caller
// is not queued when that waiter is chosen and queues with a fresh tag afterwards: it cannot win the slot it just gave
// up, and it goes behind equal-priority waiters. Used for budget expiry and thread creation; a lower-priority PPU
// waiter can run here when no better one is queued. Returns false, doing nothing, when nobody waits. Must be called
// with the guest lock held. Split modes: the same through PpuSlots::yield(), after releasing the kernel lock if the
// caller holds it (budget expiry can happen inside a handler's section) and taking it again afterwards. Host-class
// waiters do not need a slot, so nothing is passed to them. Must be called by a slot holder.
bool yieldGuestLock();

// The game hands frames between its main and render threads by spinning on sys_ppu_thread_yield (and ignores the
// result). On the console the two threads run on separate hardware threads, so the spin costs nothing; here every
// yield that hands the lock over taxes the RSX thread, and the spinning thread burns a core. A thread whose yields
// follow each other within kYieldSpinGap is treated as spinning: every kYieldSpinThreshold-th such yield also sleeps
// for kYieldBackoffSleep without the lock, which lets any waiter run, including a lower-priority PPU thread.
inline constexpr unsigned kYieldSpinThreshold = 64;
inline constexpr std::chrono::microseconds kYieldSpinGap{50};
inline constexpr std::chrono::microseconds kYieldBackoffSleep{100};

// --yield-backoff on|off; on by default.
void setYieldBackoffEnabled(bool enabled);
// Outcomes of sys_ppu_thread_yield since start, any thread. Every call counts in `calls`. Exactly one of the other
// outcome fields counts a call that did not sleep: `switched` (returned true: a PPU thread of equal or higher priority
// was queued and ran), `to_host` (returned false after passing the lock to queued host-class waiters and back), `kept`
// (returned false, nobody eligible). A call that slept counts in `backoffs` and, if it returned true, in `switched`.
struct PpuYieldStats {
    std::uint64_t calls = 0;
    std::uint64_t switched = 0;
    std::uint64_t to_host = 0;
    std::uint64_t kept = 0;
    std::uint64_t backoffs = 0;
};
PpuYieldStats ppuYieldStats();
// Number of backoff sleeps so far, any thread.
std::uint64_t yieldBackoffCount();
// sys_ppu_thread_yield with lv2's result rule: true only when a PPU thread of the same or a higher priority was queued,
// and then it has run before this returns. Legacy: a false return still lets queued host-class waiters (RSX, audio,
// SPU callbacks) take the lock: on the console they run in parallel, so serving them is not a guest switch. A caller
// that is not a PPU thread counts every PPU waiter as eligible. Includes the backoff above, which is checked first.
// Must be called with the guest lock held. Split modes: touches only the slots (the kernel lock is released first if
// held), the result is decided by ppuSlots().hasWaiterAtOrAbove(), and an equal-priority thread that holds the other
// slot gives false, as on lv2 where both are running; to_host stays 0. Must be called by a slot holder.
bool yieldPpuThread();

// Bookkeeping around a blocking wait, used by blockingWait. A null thread (host thread) is ignored.
void blockEnter(GuestThread* thread, const char* what, bool indefinite);
void blockLeave(GuestThread* thread);

// Waits on `cv` with the guest lock (which the wait releases; in the split modes the kernel lock, and then the caller's
// slot as well) until `done()` holds. `what` names the wait in the census. Returns false on timeout. Every blocking
// syscall and HLE function uses it. A wait without a timeout counts toward stall detection.
template <class Pred>
bool blockingWait(std::condition_variable_any& cv, Pred done, const char* what,
                  std::optional<std::chrono::microseconds> timeout) {
    if (!blockingWaitAllowed()) failBlockingWait(what);
    GuestThread* thread = currentThread();
    blockEnter(thread, what, !timeout.has_value());
    bool satisfied = true;
    if (timeout.has_value()) {
        satisfied = cv.wait_for(guestWaitLock(), *timeout, done);
    } else {
        cv.wait(guestWaitLock(), done);
    }
    blockLeave(thread);
    return satisfied;
}

// Sleeps the calling guest thread for `duration`; nothing wakes it earlier. `what` names the wait for the census and
// the supervisor. Legacy: blockingWait on a never-signalled condition variable, so the caller needs the guest lock.
// Split modes: the sleep touches no shared state, so the caller must not hold the kernel lock (fatal internal error
// otherwise); it releases the caller's slot for the sleep and takes one again afterwards by the usual priority rules.
// Marks the thread's first release point, because a sleep is where legacy would let a queued thread in (see
// startGuestThreadFirst). A host thread, which has no slot, only sleeps.
void sleepGuestThread(std::chrono::microseconds duration, const char* what);

// What the supervisor needs to know about one thread.
struct ThreadHealth {
    ThreadState state = ThreadState::Running;
    bool indefinite_wait = false;
    std::int64_t blocked_since_ms = 0;
    bool service = false;
};

// Registered by the SPU layer, so core does not depend on it: appends one ThreadHealth per live SPU thread
// (running, or blocked in a channel wait with the indefinite flag of that wait). SPU threads run outside the
// guest lock, so a run in which every PPU thread waits for SPU work is not a stall while an SPU thread runs.
using SpuHealthFn = void (*)(std::vector<ThreadHealth>& out);
void setSpuHealthProvider(SpuHealthFn fn);
// Appends the SPU provider's entries to `out`; does nothing without a provider. The supervisor's input is
// the PPU threads plus this.
void appendSpuHealth(std::vector<ThreadHealth>& out);

enum class ThreadVerdict { Ok, NoThreads, Stall };

// The supervisor's decision: no live non-service thread, or every live non-service thread in an
// indefinite wait for at least two seconds at `now_ms`. `stalled`, when given, receives the count of
// stalled threads.
ThreadVerdict judgeThreads(const std::vector<ThreadHealth>& threads, std::int64_t now_ms,
                           std::size_t* stalled = nullptr);

// Runs on the host main thread after boot and never returns: every 100 ms it checks the watchdog
// (`seconds`, 0 = off), a stall (every live thread in an indefinite wait for 2 s) and the absence
// of live threads, and ends the process through stopProcess.
[[noreturn]] void runSupervisor(std::uint32_t seconds);

// --hostile-jude: read by the actor watch on the frame update's entry (threads.cpp), so it is a
// plain atomic set once before boot, like the lwmutex watch flag in reservation.h.
namespace detail {
inline std::atomic<bool> g_hostile_jude{false};
}  // namespace detail

void setHostileJudeEnabled(bool enabled);  // before boot
inline bool hostileJudeEnabled() { return detail::g_hostile_jude.load(std::memory_order_relaxed); }

// PvP mode, driven by F3/F4 and the overlay's PvP section; the actor watch applies it each frame.
// Battle actors sit in one table: slot 0 is player 1's character (controller index 0), slots 1-3
// the other party members, then the spawned enemies.
inline constexpr std::uint32_t kPvpPartySlots = 4;
namespace detail {
inline std::atomic<std::uint32_t> g_pvp_hostile_mask{0};  // bit k: party slot k fights on the enemy side
inline std::atomic<bool> g_pvp_freeze{false};
inline std::atomic<bool> g_pvp_reload_sites{false};
inline std::atomic<bool> g_pvp_sideline{false};
inline std::atomic<bool> g_pvp_hide_enemies{false};
inline std::atomic<bool> g_pvp_place_p2{false};
inline std::atomic<bool> g_pvp_place_both{false};
inline std::atomic<bool> g_pvp_revive_downed{false};
inline std::atomic<bool> g_pvp_tp_hold{false};
inline std::atomic<bool> g_pvp_local_vs_duel{false};
inline std::atomic<bool> g_pvp_flee_finished{false};
inline std::atomic<bool> g_pvp_forfeit{false};
inline std::atomic<bool> g_versus_menu_request{false};
inline std::atomic<bool> g_training_menu_request{false};
inline std::array<std::atomic<std::uint32_t>, 2> g_forfeit_hold{};
inline std::array<std::atomic<bool>, 2>
        g_out_of_ac{};  // per port: that player's fighter has 0 AC  // per mille of the 2 s hold
inline std::atomic<bool> g_pvp_training_artes_request{false};
inline std::atomic<bool> g_pvp_training_reset_request{false};
inline std::array<std::atomic<bool>, 4> g_control_mode_advance{};
inline std::array<std::atomic<int>, 2> g_start_control_mode{-1, -1};
inline std::atomic<bool> g_pvp_local_vs_battle{false};
inline std::atomic<bool> g_pvp_training{false};
inline std::atomic<bool> g_pvp_training_cpu{false};
inline std::atomic<bool> g_training_air_tech{false};
inline std::atomic<std::uint32_t> g_training_stance{0};
inline std::atomic<std::uint32_t> g_training_guard{0};
inline std::atomic<std::int64_t> g_training_dummy_hit_ms{0};  // steady clock ms of the opponent's last HP loss
inline std::atomic<bool> g_training_dummy_airborne{false};
// Away from player 1 for the dummy: +1 / -1 along world x.
inline std::atomic<int> g_training_dummy_away{1};
inline std::atomic<std::uint32_t> g_training_dodge{0};
// When the dummy last showed the block state (steady clock ms, 0 never).
inline std::atomic<std::int64_t> g_training_dummy_block_ms{0};
// The dummy's action word (actor +0x14) and the dodge count row (1 to 3 backsteps per trigger).
inline std::atomic<std::uint32_t> g_training_dummy_action{0};
inline std::atomic<std::uint32_t> g_training_dodge_count{1};
inline std::atomic<std::uint32_t> g_pvp_training_behaviour{0};
inline std::atomic<std::uint32_t> g_pvp_training_recover{0};
inline std::atomic<std::uint32_t> g_pvp_hp_limit{0};
inline std::array<std::atomic<std::uint32_t>, 2> g_training_hp_limit{};  // Training: per player, 0 is full
inline std::atomic<bool> g_pvp_hp_refill{false};
inline std::atomic<std::uint32_t> g_pvp_damage_percent{100};
inline std::atomic<bool> g_pvp_infinite_tp{false};
inline std::atomic<std::uint32_t> g_training_max_ac{6};    // Training's max AC; 0 is Infinite
inline std::atomic<bool> g_training_instant_ac{false};     // Training: the game's own AC refill
inline std::atomic<std::uint32_t> g_training_max_tp{150};  // Training's max TP tier (casters get 20 % more)
inline std::atomic<bool> g_pvp_even_stats{false};
inline std::atomic<bool> g_pvp_ac_limit{true};  // on by default; it only acts during 1v1
inline std::atomic<bool> g_pvp_rounds{false};
inline std::atomic<bool> g_pvp_round_reset{false};
inline std::atomic<std::uint32_t> g_pvp_rounds_to_win{2};
inline std::atomic<bool> g_pvp_back_off{false};
inline std::atomic<std::int32_t> g_pvp_forced_port{-1};  // pad port the mod presses for, -1 none
inline std::atomic<std::uint16_t> g_pvp_forced_buttons{0};
inline std::atomic<std::uint8_t> g_pvp_forced_left_x{0x80};
inline std::atomic<std::uint8_t> g_pvp_forced_left_y{0x80};
inline std::atomic<std::uint32_t> g_pvp_score[2] = {0, 0};
inline std::atomic<std::uint32_t> g_pvp_player1_slot{0};
inline std::atomic<std::uint32_t> g_pvp_player2_slot{1};
inline std::atomic<bool> g_pvp_new_battle{false};
inline std::atomic<bool> g_pvp_balanced_rules{true};
}  // namespace detail
// Local VS: the Versus ailment rules (halved ailments, the Stun limits, no Confusion) are on while both players picked
// Balanced; a Chaos pick on either side turns them off for the duel.
inline bool pvpBalancedRules() { return detail::g_pvp_balanced_rules.load(); }
inline void setPvpBalancedRules(bool balanced) { detail::g_pvp_balanced_rules.store(balanced); }
// Versus starts a battle: the PvP state starts over at the next battle actor even when the new battle's actors sit at
// the previous battle's addresses (seen after a flee: the stale state froze the battle's opening).
inline void requestPvpNewBattle() { detail::g_pvp_new_battle.store(true); }
inline bool takePvpNewBattle() { return detail::g_pvp_new_battle.exchange(false); }
inline bool pvpHostile(std::uint32_t slot) { return (detail::g_pvp_hostile_mask.load() >> slot) & 1u; }
inline void setPvpHostile(std::uint32_t slot, bool hostile) {
    if (hostile) {
        detail::g_pvp_hostile_mask.fetch_or(1u << slot);
    } else {
        detail::g_pvp_hostile_mask.fetch_and(~(1u << slot));
    }
}
inline bool pvpFreeze() { return detail::g_pvp_freeze.load(); }
// Unfreezing lets the battle end, and the game crashes at the results while a party member is on the enemy side
// (pvp80, pvp81), so unfreezing also puts every member back on the party side.
inline void setPvpFreeze(bool freeze) {
    if (!freeze) {
        detail::g_pvp_hostile_mask.store(0);
        detail::g_pvp_sideline.store(false);
    }
    detail::g_pvp_freeze.store(freeze);
}
// F3: slot 1 (the second party member). F4: enemy freeze. Each returns the new state.
// F3: toggles the member controller 2 plays (party member 2 unless the menu picked another).
inline bool togglePvpJude() {
    const std::uint32_t slot = detail::g_pvp_player2_slot.load();
    setPvpHostile(slot, !pvpHostile(slot));
    return pvpHostile(slot);
}
inline bool togglePvpFreeze() {
    setPvpFreeze(!pvpFreeze());
    return pvpFreeze();
}
// 1v1 with a bigger party: party members that are neither player 1 nor hostile move to the enemy
// side and freeze, so the hostile member's only opponent is player 1.
inline bool pvpSideline() { return detail::g_pvp_sideline.load(); }
inline void setPvpSideline(bool sideline) { detail::g_pvp_sideline.store(sideline); }
// Party slot (0-3) that controller 2 drives. Changing it moves the hostility along, so player 2 can
// take over another member, for example after his first one is knocked out.
inline std::uint32_t pvpPlayer2Slot() { return detail::g_pvp_player2_slot.load(); }
inline std::uint32_t pvpPlayer1Slot() { return detail::g_pvp_player1_slot.load(); }
inline void setPvpPlayer2Slot(std::uint32_t slot) {
    if (slot >= kPvpPartySlots || slot == pvpPlayer1Slot()) return;
    const std::uint32_t old = pvpPlayer2Slot();
    if (old == slot) return;
    if (pvpHostile(old)) {
        setPvpHostile(old, false);
        setPvpHostile(slot, true);
    }
    detail::g_pvp_player2_slot.store(slot);
}
// Party slot (0-3) that controller 1 drives; never the slot controller 2 plays, and never hostile.
inline void setPvpPlayer1Slot(std::uint32_t slot) {
    if (slot >= kPvpPartySlots || slot == pvpPlayer2Slot()) return;
    if (pvpHostile(slot)) setPvpHostile(slot, false);
    detail::g_pvp_player1_slot.store(slot);
}
// HP cap for the party members in battle, 0 for none: any HP above it is set back to it.
inline std::uint32_t pvpHpLimit() { return detail::g_pvp_hp_limit.load(); }
// Setting a limit also refills: on the next battle frame every fighter still standing gets HP = limit.
inline void setPvpHpLimit(std::uint32_t limit) {
    detail::g_pvp_hp_limit.store(limit);
    if (limit != 0) detail::g_pvp_hp_refill.store(true);
}
inline void requestPvpHpRefill() { detail::g_pvp_hp_refill.store(true); }
// Training: each player's own HP cap (0: full HP), in place of the shared one; setting it refills that player too.
inline std::uint32_t trainingHpLimit(int player) { return detail::g_training_hp_limit[player & 1].load(); }
inline void setTrainingHpLimit(int player, std::uint32_t limit) {
    detail::g_training_hp_limit[player & 1].store(limit);
    if (limit != 0) detail::g_pvp_hp_refill.store(true);
}
// Moves the enemies under the arena and freezes them there, out of sight.
inline bool pvpHideEnemies() { return detail::g_pvp_hide_enemies.load(); }
inline void setPvpHideEnemies(bool hide) { detail::g_pvp_hide_enemies.store(hide); }
// Local VS only: on the next battle frame, Player 2 is put where the first enemy started, across from the party.
// F3's match does not ask for this.
inline void requestPvpPlaceP2() { detail::g_pvp_place_p2.store(true); }
inline bool takePvpPlaceP2() { return detail::g_pvp_place_p2.exchange(false); }
// Local VS rematch: both players go back to where they started the battle, facing each other.
// A Local VS duel is on (its battle, until it ends). Local VS-only rules check this; F3's match does not set it.
inline void setPvpLocalVsDuel(bool on) { detail::g_pvp_local_vs_duel.store(on); }
inline bool pvpLocalVsDuel() { return detail::g_pvp_local_vs_duel.load(); }
// Local VS: the battle's flee filled its bar, so the Versus battle is over (set by the duel loop, taken by the
// overlay).
inline void setPvpFleeFinished() { detail::g_pvp_flee_finished.store(true); }
inline bool takePvpFleeFinished() { return detail::g_pvp_flee_finished.exchange(false); }
inline void requestPvpPlaceBoth() { detail::g_pvp_place_both.store(true); }
inline bool takePvpPlaceBoth() { return detail::g_pvp_place_both.exchange(false); }
// Local VS: let the knocked-out fighter stand up (Recall, held since the K.O.) after the move back to the starts.
inline void requestPvpReviveDowned() { detail::g_pvp_revive_downed.store(true); }
inline bool takePvpReviveDowned() { return detail::g_pvp_revive_downed.exchange(false); }
// Local VS: while on, the fighters' TP does not rise above what it was when it went on (the round start's taunt
// restores TP).
inline void setPvpTpHold(bool on) { detail::g_pvp_tp_hold.store(on); }
// Local VS asked for the coming battle: as each fighter other than the two players appears, it is moved far below
// the arena, before the match freezes it (a frozen actor no longer shows a move).
inline void setPvpLocalVsBattle(bool on) { detail::g_pvp_local_vs_battle.store(on); }
// Training (Versus menu): a Local VS duel against an opponent player 1 picked, with endless rounds and no score.
// Who controls the opponent: kTrainingStand (a dummy: its stance, guard and air tech are the training page's rows),
// kTrainingCpu, kTrainingRunAway (CPU with the Strategy "Be Careful") or kTrainingHuman (controller 2 plays it, as in
// Local VS), the overlay's TrainingBehaviour order. It can change during the duel (the training page, the F2
// window). With CPU and Run away the opponent's party slot gets controller index 3, a port with no pad, so the game's
// own battle AI plays it instead of controller 2.
inline constexpr std::uint32_t kTrainingStand = 0, kTrainingCpu = 1, kTrainingRunAway = 2, kTrainingHuman = 3;
// The dummy's rows: stance (stands, or jumps every 1.5 s) and guard (never, always, or after a hit until the hits
// stop).
inline constexpr std::uint32_t kTrainingStanceStand = 0, kTrainingStanceJump = 1;
inline constexpr std::uint32_t kTrainingGuardOff = 0, kTrainingGuardAlways = 1, kTrainingGuardAfterHit = 2;
inline void setPvpTrainingBehaviour(std::uint32_t behaviour) {
    detail::g_pvp_training_behaviour.store(behaviour);
    detail::g_pvp_training_cpu.store(detail::g_pvp_training.load() &&
                                     (behaviour == kTrainingCpu || behaviour == kTrainingRunAway));
}
inline void setPvpTraining(bool on, std::uint32_t behaviour) {
    detail::g_pvp_training.store(on);
    setPvpTrainingBehaviour(behaviour);
}
inline bool pvpTraining() { return detail::g_pvp_training.load(); }
// Training: open the battle menu's artes page (F8 or the F2 window); the overlay presses the buttons for player 1.
inline void requestPvpTrainingArtesMenu() { detail::g_pvp_training_artes_request.store(true); }
inline bool takePvpTrainingArtesMenu() { return detail::g_pvp_training_artes_request.exchange(false); }
// Training: both fighters back at their starts (the pad's touchpad click; F7 goes through the overlay).
inline void requestPvpTrainingReset() { detail::g_pvp_training_reset_request.store(true); }
inline bool takePvpTrainingReset() { return detail::g_pvp_training_reset_request.exchange(false); }
// Training: a Select double tap on controller `port` (the pad code sees the presses; the battle frame moves the
// mode, since the game ignores the second press while its party plates are hidden). Local VS locks the modes.
inline void requestControlModeAdvance(std::uint32_t port) {
    if (port < detail::g_control_mode_advance.size()) detail::g_control_mode_advance[port].store(true);
}
inline bool takeControlModeAdvance(std::uint32_t port) {
    return port < detail::g_control_mode_advance.size() && detail::g_control_mode_advance[port].exchange(false);
}
// Local VS: the control mode player `port` (0 or 1, which is also their controller) picked on the select screen
// (kControlAuto, kControlSemiAuto or kControlManual). The duel writes it once its battle is up, so the game's battle
// setup cannot put the saved mode back over it.
inline void requestStartControlMode(std::uint32_t port, int mode) {
    if (port < detail::g_start_control_mode.size()) detail::g_start_control_mode[port].store(mode);
}
inline int takeStartControlMode(std::uint32_t port) {
    return port < detail::g_start_control_mode.size() ? detail::g_start_control_mode[port].exchange(-1) : -1;
}
// Puts a taken mode back when the duel could not write it yet (the controller records not there).
inline void keepStartControlMode(std::uint32_t port, int mode) {
    if (port < detail::g_start_control_mode.size()) {
        int none = -1;
        detail::g_start_control_mode[port].compare_exchange_strong(none, mode);
    }
}
inline std::uint32_t pvpTrainingBehaviour() { return detail::g_pvp_training_behaviour.load(); }
inline bool pvpTrainingCpu() { return detail::g_pvp_training_cpu.load(); }
// Training: the opponent tries to tech in the air (taps guard while airborne after a hit); the game decides whether
// the launch can be teched.
inline bool trainingAirTech() { return detail::g_training_air_tech.load(); }
inline std::uint32_t trainingStance() { return detail::g_training_stance.load(); }
inline void setTrainingStance(std::uint32_t stance) { detail::g_training_stance.store(stance); }
inline std::uint32_t trainingGuard() { return detail::g_training_guard.load(); }
inline void setTrainingGuard(std::uint32_t guard) { detail::g_training_guard.store(guard); }
inline void setTrainingAirTech(bool on) { detail::g_training_air_tech.store(on); }
// Training: when the opponent last lost HP (steady clock milliseconds, 0 never) and whether it is off the ground.
inline std::int64_t trainingDummyHitMs() { return detail::g_training_dummy_hit_ms.load(); }
inline bool trainingDummyAirborne() { return detail::g_training_dummy_airborne.load(); }
inline int trainingDummyAway() { return detail::g_training_dummy_away.load(); }
inline std::int64_t trainingDummyBlockMs() { return detail::g_training_dummy_block_ms.load(); }
// The dummy's action (actor +0x14): 3 standing, 9 after a backstep, 0xa holding guard, 0xb blocking, 0x10
// backstep, 0x17 hit stun, 0x1f air tech (logs, 2026-12-20).
inline constexpr std::uint32_t kDummyStanding = 3, kDummyAfterStep = 9, kDummyGuarding = 0xa, kDummyBlocking = 0xb,
                               kDummyBackstep = 0x10, kDummyHitStun = 0x17;
inline std::uint32_t trainingDummyAction() { return detail::g_training_dummy_action.load(); }
inline std::uint32_t trainingDodgeCount() { return detail::g_training_dodge_count.load(); }
inline void setTrainingDodgeCount(std::uint32_t count) { detail::g_training_dodge_count.store(count); }
// The dummy's dodge: kTrainingDodgeOff, kTrainingDodgeAfterHit (as soon as it can after a hit) or
// kTrainingDodgeAfterGuard (as soon as a block ends).
inline constexpr std::uint32_t kTrainingDodgeOff = 0, kTrainingDodgeAfterHit = 1, kTrainingDodgeAfterGuard = 2;
inline std::uint32_t trainingDodge() { return detail::g_training_dodge.load(); }
inline void setTrainingDodge(std::uint32_t dodge) { detail::g_training_dodge.store(dodge); }
inline std::int64_t trainingClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
}
// Who gets HP back below half during training: kRecoverOpponent, kRecoverBoth or kRecoverOff (the overlay's
// TrainingRecover order).
inline constexpr std::uint32_t kRecoverOpponent = 0, kRecoverBoth = 1, kRecoverOff = 2;
inline void setPvpTrainingRecover(std::uint32_t recover) { detail::g_pvp_training_recover.store(recover); }
inline std::uint32_t pvpTrainingRecover() { return detail::g_pvp_training_recover.load(); }
inline bool pvpLocalVsBattle() { return detail::g_pvp_local_vs_battle.load(); }
inline bool togglePvpHideEnemies() {
    setPvpHideEnemies(!pvpHideEnemies());
    return pvpHideEnemies();
}
// Balance. Damage %: every HP drop of a party member is scaled by it (100 = the game's damage).
inline std::uint32_t pvpDamagePercent() { return detail::g_pvp_damage_percent.load(); }
inline void setPvpDamagePercent(std::uint32_t percent) { detail::g_pvp_damage_percent.store(percent); }
// Infinite TP: party members' TP never drops below the most it has been this battle.
inline bool pvpInfiniteTp() { return detail::g_pvp_infinite_tp.load(); }
inline void setPvpInfiniteTp(bool on) { detail::g_pvp_infinite_tp.store(on); }
// Training's max AC (F2 window): 6, 8 or 10, or Infinite (0), where AC is refilled to the most it can be each frame.
inline constexpr std::array<std::uint32_t, 4> kTrainingMaxAcChoices = {6, 8, 10, 0};
inline constexpr std::uint32_t kTrainingInfiniteAc = 10;  // the max shown while AC is Infinite
inline std::uint32_t trainingMaxAc() { return detail::g_training_max_ac.load(); }
inline void setTrainingMaxAc(std::uint32_t ac) { detail::g_training_max_ac.store(ac); }
// Training: AC comes back all at once when the fighter stops attacking (the game's own refill) instead of the Versus
// refill of 1 at a time.
inline bool trainingInstantAc() { return detail::g_training_instant_ac.load(); }
inline void setTrainingInstantAc(bool on) { detail::g_training_instant_ac.store(on); }
// Training: the max TP tier to practise with; the casters (Elize, Rowen, Muzet) get 20 % more, as in Local VS.
inline constexpr std::array<std::uint32_t, 3> kTrainingMaxTpChoices = {150, 250, 400};
inline std::uint32_t trainingMaxTp() { return detail::g_training_max_tp.load(); }
inline void setTrainingMaxTp(std::uint32_t tp) { detail::g_training_max_tp.store(tp); }
// Rounds won by each player in the running match: a point each time the other player is knocked out.
inline std::uint32_t pvpScore(int player) { return detail::g_pvp_score[player].load(); }
inline void resetPvpScore() {
    detail::g_pvp_score[0].store(0);
    detail::g_pvp_score[1].store(0);
}
// A forfeit: `winner` (0 or 1) gets the points that win the set, so the result shows as after a last round.
inline void awardPvpSet(int winner) {
    detail::g_pvp_forfeit.store(true);
    detail::g_pvp_score[winner].store(detail::g_pvp_rounds_to_win.load());
}
// True once after a forfeit: the overlay skips the rematch prompt and goes back to the fighter select.
inline bool takePvpForfeit() { return detail::g_pvp_forfeit.exchange(false); }
// Select held in the field (seen by cellPadGetData, which runs every frame): the overlay opens the Versus menu.
inline void requestVersusMenu() { detail::g_versus_menu_request.store(true); }
inline bool versusMenuRequested() { return detail::g_versus_menu_request.load(); }
inline bool takeVersusMenuRequest() { return detail::g_versus_menu_request.exchange(false); }
// Select held during a Training duel: the controller Training settings page.
inline void requestTrainingMenu() { detail::g_training_menu_request.store(true); }
inline bool trainingMenuRequested() { return detail::g_training_menu_request.load(); }
inline bool takeTrainingMenuRequest() { return detail::g_training_menu_request.exchange(false); }
// Whether player `player` (0 P1, 1 P2) has 0 AC, updated each battle frame. A Local VS duel then blocks their free run.
inline void setOutOfAc(std::uint32_t player, bool out) {
    if (player < 2) detail::g_out_of_ac[player].store(out);
}
inline bool outOfAc(std::uint32_t player) { return player < 2 && detail::g_out_of_ac[player].load(); }
// How far player `player` (0, 1) has held L3 + R3 toward a forfeit, 0..1 (0 when not holding).
inline void setForfeitHold(std::uint32_t player, float fraction) {
    if (player < 2) detail::g_forfeit_hold[player].store(static_cast<std::uint32_t>(fraction * 1000.0f));
}
inline float forfeitHold(std::uint32_t player) {
    return player < 2 ? static_cast<float>(detail::g_forfeit_hold[player].load()) / 1000.0f : 0.0f;
}
// Rounds (best of 3 or 5): while a match runs, knocking the other player out wins a round. Below the winning points the
// loser is revived after 3 s the way a Life Bottle does it, and both players get full HP (the HP limit, if set).
inline bool pvpRounds() { return detail::g_pvp_rounds.load(); }
inline void setPvpRounds(bool on) { detail::g_pvp_rounds.store(on); }
// Points that win the set: 2 for best of 3, 3 for best of 5.
inline std::uint32_t pvpRoundsToWin() { return detail::g_pvp_rounds_to_win.load(); }
inline void setPvpRoundsToWin(std::uint32_t points) { detail::g_pvp_rounds_to_win.store(points); }
// Starts the next set: on the next battle frame every knocked-out party member is revived and both players
// refilled.
inline void requestPvpRoundReset() { detail::g_pvp_round_reset.store(true); }
// Back off: after a round's KO the winner free-runs (L2 + left stick) away from the loser before the Life Bottle.
inline bool pvpBackOff() { return detail::g_pvp_back_off.load(); }
inline void setPvpBackOff(bool on) { detail::g_pvp_back_off.store(on); }
// Even stats: player 2's stats are set to player 1's while on.
inline bool pvpEvenStats() { return detail::g_pvp_even_stats.load(); }
inline void setPvpEvenStats(bool on) { detail::g_pvp_even_stats.store(on); }
// AC limit: in 1v1 both players' max AC is kPvpMaxAc, guarding earns no AC and critical hits stack past the game's 3.
inline constexpr std::uint32_t kPvpMaxAc = 5;
// Local VS: max AC starts at 6 and each round a player has lost adds 2 (AC is the comeback mechanic, 2026-12-19).
inline constexpr std::uint32_t kLocalVsStartAc = 6;
inline constexpr std::uint32_t kLocalVsAcPerLostRound = 2;
inline bool pvpAcLimit() { return detail::g_pvp_ac_limit.load(); }
inline void setPvpAcLimit(bool on) { detail::g_pvp_ac_limit.store(on); }
// Rereads pvp-pad-sites.txt on the next battle frame.
inline void requestPvpSiteReload() { detail::g_pvp_reload_sites.store(true); }

// One battle actor as the PvP section shows it, copied from the last battle frame.
struct PvpActorInfo {
    std::uint32_t slot = 0;
    std::uint32_t actor = 0;
    std::uint32_t pad = 0;      // controller index (+0x30)
    std::uint32_t side = 0;     // side marker (+0x34): 0 party, 1 enemy
    std::uint32_t faction = 0;  // faction word (+0x278)
    std::uint32_t target = 0;   // current opponent (+0x260)
    bool enemy = false;         // spawned enemy (classified when first seen)
    bool frozen = false;
    bool sidelined = false;       // party member moved aside for a 1v1
    std::uint32_t hp = 0;         // party members only; 0 when unknown
    std::uint32_t character = 0;  // party members only: 1 Jude, 2 Milla, 3 Alvin, 4 Elize, 5 Rowen,
                                  // 6 Leia, 7 Gaius, 8 Muzet, 9 Ludger; 0 when unknown
    std::uint32_t tp = 0;         // party members only: current TP, full TP (character record) and AC
    std::uint32_t tp_full = 0;
    std::uint32_t ac = 0;
    // The control mode of the actor's controller (Select double tap): kControlAuto, kControlSemiAuto or
    // kControlManual; -1 when it cannot be read.
    int control_mode = -1;
};
inline constexpr int kControlAuto = 0;
inline constexpr int kControlSemiAuto = 1;
inline constexpr int kControlManual = 2;
std::vector<PvpActorInfo> pvpSnapshot();
std::string pvpSiteStatus();

}  // namespace tox2

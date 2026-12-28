// HLE handlers of the cellNetCtl imports the game calls on the way to the PlayStation Store: Init, Term and the
// network start dialog. There is no network service behind them.
//
// The title menu's Download Shop entry asks "Quit game and connect to PlayStation Store?" and, on Yes, opens the
// network start dialog and waits for the system to report it finished. In Versus the dialog is the Versus menu
// the overlay draws (versusEntryRequested / answerVersusEntry); in Vanilla it finishes at once. Either way the
// result is a connection failure, so the game drops its store path and returns to the title.

#include <atomic>
#include <cstdint>

#include "core/game_mode.h"
#include "core/log.h"
#include "hle/hle.h"
#include "lv2/cell_error.h"
#include "tox2/ppu_context.h"

namespace tox2 {
namespace {

constexpr char kModule[] = "cellNetCtl";

constexpr std::uint64_t kNetStartLoaded = 0x0801;    // CELL_SYSUTIL_NET_CTL_NETSTART_LOADED
constexpr std::uint64_t kNetStartFinished = 0x0802;  // CELL_SYSUTIL_NET_CTL_NETSTART_FINISHED
constexpr std::uint64_t kNetStartUnloaded = 0x0803;  // CELL_SYSUTIL_NET_CTL_NETSTART_UNLOADED
// The dialog's result: a cellNetCtl error, as when no connection could be made. The game only needs it non-zero.
constexpr std::uint32_t kResultNotConnected = 0x80130106;
constexpr std::uint32_t kErrorInvalidAddr = 0x80130105;  // CELL_NET_CTL_ERROR_INVALID_ADDR

enum : int { kIdle = 0, kWaiting = 1, kAnswered = 2 };

// Set by the guest thread (request) and the renderer thread (answer).
std::atomic<int> g_entry{kIdle};

// Re-queues itself until the overlay answers, so each cellSysutilCheckCallback looks once.
void pollAnswer() {
    queueSysutilCall([](Tox2PpuContext*, std::uint8_t*) {
        if (g_entry.load() != kAnswered) {
            pollAnswer();
            return;
        }
        g_entry.store(kIdle);
        queueSysutilEvent(kNetStartFinished, 0);
    });
}

// cellNetCtlInit()
void netCtlInit(Tox2PpuContext* ctx, std::uint8_t*) { ctx->gpr[3] = kCellOk; }

// cellNetCtlTerm()
void netCtlTerm(Tox2PpuContext* ctx, std::uint8_t*) { ctx->gpr[3] = kCellOk; }

// cellNetCtlNetStartDialogLoadAsync(const CellNetCtlNetStartDialogParam* param)
void netStartDialogLoad(Tox2PpuContext* ctx, std::uint8_t*) {
    if (argU32(ctx, 0) == 0) {
        ctx->gpr[3] = kErrorInvalidAddr;
        return;
    }
    queueSysutilEvent(kNetStartLoaded, 0);
    if (versusMode()) {
        logInfo("tox2: netctl: network start dialog -> Versus menu");
        g_entry.store(kWaiting);
        pollAnswer();
    } else {
        logInfo("tox2: netctl: network start dialog -> not connected");
        queueSysutilEvent(kNetStartFinished, 0);
    }
    ctx->gpr[3] = kCellOk;
}

// cellNetCtlNetStartDialogUnloadAsync(CellNetCtlNetStartDialogResult* result): {u32 size; s32 result}
void netStartDialogUnload(Tox2PpuContext* ctx, std::uint8_t* base) {
    const std::uint32_t result_addr = argU32(ctx, 0);
    if (result_addr == 0) {
        ctx->gpr[3] = kErrorInvalidAddr;
        return;
    }
    tox2Write32(base, result_addr + 4, kResultNotConnected);
    queueSysutilEvent(kNetStartUnloaded, 0);
    ctx->gpr[3] = kCellOk;
}

constexpr HleEntry kHandlers[] = {
        {kModule, 0x04459230, "cellNetCtlNetStartDialogLoadAsync", netStartDialogLoad},
        {kModule, 0x0f1f13d3, "cellNetCtlNetStartDialogUnloadAsync", netStartDialogUnload},
        {kModule, 0x105ee2cb, "cellNetCtlTerm", netCtlTerm},
        {kModule, 0xbd5a59fc, "cellNetCtlInit", netCtlInit},
};

}  // namespace

std::span<const HleEntry> cellNetCtlHandlers() { return kHandlers; }

bool versusEntryRequested() { return g_entry.load() == kWaiting; }

void answerVersusEntry() {
    int expected = kWaiting;
    g_entry.compare_exchange_strong(expected, kAnswered);
}

void resetCellNetCtl() { g_entry.store(kIdle); }

}  // namespace tox2

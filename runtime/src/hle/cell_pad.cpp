// HLE handlers of the cellPad imports (sys_io module): Init, End, SetPortSetting, GetData, GetInfo2
// and SetActDirect. Behaviour follows RPCS3 `Emu/Cell/Modules/cellPad.cpp` (function of the same
// name): error order, the CellPadInfo2 and CellPadData layouts, and a GetData that reports len 0
// while the input has not changed. Handlers run under the kernel lock, so the state needs no mutex.
//
// Input comes from a PadProvider (hle.h). The built-in providers are "none" (nothing connected) and
// "neutral" (port 0 holds a standard pad that never changes); a host backend (keyboard, XInput)
// plugs in through setPadProvider without touching this file.
//
// A system dialog (the save data list) can intercept the pad: GetData then reports no change and
// GetInfo2 sets CELL_PAD_INFO_INTERCEPTED, as the firmware does while a system dialog has the pad.
// After the dialog the game sees a neutral pad until the buttons that operated the dialog are released.
//
// Deviations from RPCS3: a pad that is connected when cellPadInit runs is reported at once, where
// RPCS3 learns of it through a sys_config event on another thread; the SDK-version check that
// guards the reserved bytes of cellPadSetActDirect always applies (a title with a missing or old
// SDK version would skip it); cellPadSetActDirect treats the motor values as raw bytes.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <utility>
#include <string_view>
#include <utility>

#include "core/game_mode.h"
#include "core/log.h"
#include "core/threads.h"
#include "tox2/ppu_context.h"
#include "hle/hle.h"
#include "input/pad_buttons.h"
#include "lv2/cell_error.h"

namespace tox2 {
namespace {

constexpr char kModule[] = "sys_io";

constexpr std::uint32_t kErrorInvalidParameter = 0x80121102;
constexpr std::uint32_t kErrorAlreadyInitialized = 0x80121103;
constexpr std::uint32_t kErrorUninitialized = 0x80121104;
constexpr std::uint32_t kErrorNoDevice = 0x80121107;
constexpr std::uint32_t kErrorUnsupportedGamepad = 0x80121108;

constexpr std::uint32_t kMaxPads = 127;  // CELL_MAX_PADS: range of the port argument
constexpr std::uint32_t kMaxPorts = 7;   // CELL_PAD_MAX_PORT_NUM: ports with state

constexpr std::uint32_t kStatusConnected = 1u << 0;
constexpr std::uint32_t kStatusAssignChanges = 1u << 1;
constexpr std::uint32_t kSettingPressOn = 1u << 1;
constexpr std::uint32_t kSettingSensorOn = 1u << 2;
constexpr std::uint32_t kCapabilityActuator = 1u << 4;

constexpr std::uint32_t kLenNoChange = 0;
constexpr std::uint32_t kLenChangeDefault = 8;
constexpr std::uint32_t kLenChangePressOn = 20;
constexpr std::uint32_t kLenChangeSensorOn = 24;

// With sensors on, a pad reports even unchanged data this often (a DualShock 3 does).
constexpr std::chrono::milliseconds kSensorInterval{10};

// CellPadInfo2: max_connect, now_connect, system_info, then four u32[7] arrays.
constexpr std::uint32_t kInfo2NowConnect = 4;
constexpr std::uint32_t kInfo2SystemInfo = 8;
constexpr std::uint32_t kSystemInfoIntercepted = 1u << 0;  // CELL_PAD_INFO_INTERCEPTED
constexpr std::uint32_t kInfo2PortStatus = 12;
constexpr std::uint32_t kInfo2PortSetting = kInfo2PortStatus + 4 * kMaxPorts;
constexpr std::uint32_t kInfo2DeviceCapability = kInfo2PortSetting + 4 * kMaxPorts;
constexpr std::uint32_t kInfo2DeviceType = kInfo2DeviceCapability + 4 * kMaxPorts;
constexpr std::uint32_t kInfo2Size = kInfo2DeviceType + 4 * kMaxPorts;

// CellPadData: s32 len, then u16 button[].
constexpr std::uint32_t kDataButtons = 4;

// CellPadActParam: u8 motor[2], u8 reserved[6].
constexpr std::uint32_t kActReserved = 2;
constexpr std::uint32_t kActReservedCount = 6;

class NonePadProvider final : public PadProvider {
public:
    PadPortState poll(std::uint32_t) override { return {}; }
};

class NeutralPadProvider final : public PadProvider {
public:
    PadPortState poll(std::uint32_t port) override { return port == 0 ? neutralPadState() : PadPortState{}; }
};

std::unique_ptr<PadProvider> makeProvider(std::string_view name) {
    if (name == "none") return std::make_unique<NonePadProvider>();
    if (name == "neutral") return std::make_unique<NeutralPadProvider>();
    return nullptr;
}

// Used until --pad or setPadProvider says otherwise.
constexpr std::string_view kDefaultBackend = "neutral";

struct Port {
    std::uint32_t port_status = 0;  // what the game was told: kStatusConnected | kStatusAssignChanges
    std::uint32_t setting = 0;      // kSettingPressOn | kSettingSensorOn
    bool buffer_cleared = true;     // the next GetData reports everything again
    bool held_released = false;     // while the overlay holds the pads: the game has been shown all released
    std::array<std::uint16_t, kPadButtonCount> output{};  // button words the game has seen
    std::chrono::steady_clock::time_point last_sensor_update{};
};

// Buttons that closed a dialog or are likely to be held when it closes; the game must not see them as a
// fresh press.
constexpr PadButtons kReleaseWatched = padButtonBit(PadButton::Start) | padButtonBit(PadButton::Select) |
                                       padButtonBit(PadButton::Cross) | padButtonBit(PadButton::Circle) |
                                       padButtonBit(PadButton::Triangle) | padButtonBit(PadButton::Square);

struct PadModule {
    std::uint32_t max_connect = 0;  // 0: not initialised
    std::array<Port, kMaxPorts> ports;
    std::unique_ptr<PadProvider> provider;
    bool intercepted = false;   // a system dialog has the pad
    bool releasing = false;     // interception ended, a watched button may still be held
    bool overlay_held = false;  // the last value of g_overlay_holds_pad this file acted on
};

PadModule g_pad;

PadProvider& provider() {
    if (!g_pad.provider) g_pad.provider = makeProvider(kDefaultBackend);
    return *g_pad.provider;
}

std::uint32_t portCount() { return std::min(g_pad.max_connect, kMaxPorts); }

// Ports 0 and 1's scripted buttons: bit 31 set while a script runs, digital1 in bits 0-15, digital2 in bits 16-30.
std::array<std::atomic<std::uint32_t>, 2> g_pad_script{};
// The left stick while a script runs: 0x80000000 | x << 8 | y, 0 for centred.
std::array<std::atomic<std::uint32_t>, 2> g_pad_script_stick{};

// Polls the provider and brings the status the game sees in line with it (a plug or unplug sets
// the assign-changed flag, which cellPadGetInfo2 reports once).
PadPortState pollPort(std::uint32_t port) {
    PadPortState state = provider().poll(port);
    // A scripted port is a pad as far as the game can tell, plugged in or not (see setPadScriptHeld).
    if (port < g_pad_script.size() && (g_pad_script[port].load() & 0x80000000u) != 0u && !state.connected) {
        state = neutralPadState();
        state.connected = true;
    }
    // The PvP back-off presses buttons for the round's winner; the player's own input on that port is
    // replaced while it runs.
    if (state.connected && static_cast<std::int32_t>(port) == detail::g_pvp_forced_port.load()) {
        const PadButtons forced = detail::g_pvp_forced_buttons.load();
        const PadPortState pressed = padStateFromButtons(forced);
        for (std::size_t i = kPadButtonDigital1; i < kPadButtonCount; i++) state.button[i] = pressed.button[i];
        state.button[kPadButtonAnalogLeftX] = detail::g_pvp_forced_left_x.load();
        state.button[kPadButtonAnalogLeftY] = detail::g_pvp_forced_left_y.load();
    }
    Port& entry = g_pad.ports[port];
    const bool reported = (entry.port_status & kStatusConnected) != 0;
    if (state.connected != reported) {
        entry.port_status = state.connected ? (kStatusConnected | kStatusAssignChanges) : kStatusAssignChanges;
        entry.buffer_cleared = true;
        logOnce(std::format("pad-port-{}-{}", port, state.connected), "tox2: pad: port {} {}", port,
                state.connected ? "connected" : "disconnected");
    }
    return state;
}

// True while a watched button is held on any connected port the game can poll.
bool watchedButtonHeld() {
    for (std::uint32_t port = 0; port < portCount(); port++) {
        const PadPortState state = provider().poll(port);
        if (!state.connected) continue;
        const PadButtons held =
                static_cast<PadButtons>(state.button[kPadButtonDigital1] | (state.button[kPadButtonDigital2] << 8));
        if ((held & kReleaseWatched) != 0) return true;
    }
    return false;
}

// cellPadInit(u32 max_connect)
void padInit(Tox2PpuContext* ctx, std::uint8_t*) {
    const std::uint32_t max_connect = argU32(ctx, 0);
    if (g_pad.max_connect != 0) {
        ctx->gpr[3] = kErrorAlreadyInitialized;
        return;
    }
    if (max_connect == 0 || max_connect > kMaxPads) {
        ctx->gpr[3] = kErrorInvalidParameter;
        return;
    }
    g_pad.max_connect = max_connect;
    g_pad.ports = {};
    for (std::uint32_t port = 0; port < portCount(); port++) {
        pollPort(port);
    }
    logInfo("tox2: pad: init max_connect {}", max_connect);
    ctx->gpr[3] = kCellOk;
}

// cellPadEnd()
void padEnd(Tox2PpuContext* ctx, std::uint8_t*) {
    if (g_pad.max_connect == 0) {
        ctx->gpr[3] = kErrorUninitialized;
        return;
    }
    g_pad.max_connect = 0;
    ctx->gpr[3] = kCellOk;
}

// cellPadSetPortSetting(u32 port_no, u32 port_setting)
void padSetPortSetting(Tox2PpuContext* ctx, std::uint8_t*) {
    const std::uint32_t port = argU32(ctx, 0);
    const std::uint32_t setting = argU32(ctx, 1);
    if (g_pad.max_connect == 0) {
        ctx->gpr[3] = kErrorUninitialized;
        return;
    }
    if (port >= kMaxPads) {
        ctx->gpr[3] = kErrorInvalidParameter;
        return;
    }
    // Not NO_DEVICE for ports without state.
    if (port < kMaxPorts) {
        const std::uint32_t masked = setting & (kSettingPressOn | kSettingSensorOn);
        g_pad.ports[port].setting = masked;
        // Press mode decides whether pressure words reach the game, which matters to input providers.
        logOnce(std::format("pad-setting-{}-{:#x}", port, masked),
                "tox2: pad: port {} setting {:#x} (press {}, sensor {})", port, masked,
                (masked & kSettingPressOn) != 0 ? "on" : "off", (masked & kSettingSensorOn) != 0 ? "on" : "off");
    }
    ctx->gpr[3] = kCellOk;
}

// Boot gate, see openPadBootGate(). The first-poll time is only touched by cellPadGetData's thread.
std::atomic<bool> g_boot_gate_open{false};
// Set from the overlay's thread; the guest thread folds it into g_pad in padGetData.
std::atomic<bool> g_overlay_holds_pad{false};
// See setPadTransformBlock.
std::atomic<std::uint32_t> g_pad_transform_block{0};
std::chrono::steady_clock::time_point g_boot_gate_first_poll{};
constexpr std::chrono::seconds kBootGateTimeout{30};

// cellPadGetData(u32 port_no, CellPadData* data)
void padGetData(Tox2PpuContext* ctx, std::uint8_t* base) {
    const std::uint32_t port = argU32(ctx, 0);
    const std::uint32_t data = argU32(ctx, 1);
    if (g_pad.max_connect == 0) {
        ctx->gpr[3] = kErrorUninitialized;
        return;
    }
    if (port >= kMaxPads || data == 0) {
        ctx->gpr[3] = kErrorInvalidParameter;
        return;
    }
    if (port >= portCount()) {
        ctx->gpr[3] = kErrorNoDevice;
        return;
    }
    PadPortState state = pollPort(port);
    Port& entry = g_pad.ports[port];
    if (!state.connected) {
        ctx->gpr[3] = kErrorNoDevice;  // data stays untouched
        return;
    }
    if (!g_boot_gate_open.load()) {
        const auto now = std::chrono::steady_clock::now();
        if (g_boot_gate_first_poll == std::chrono::steady_clock::time_point{}) g_boot_gate_first_poll = now;
        if (now - g_boot_gate_first_poll >= kBootGateTimeout) {
            openPadBootGate();
        } else {
            state = neutralPadState();
        }
    }
    const std::uint32_t script = port < g_pad_script.size() ? g_pad_script[port].load() : 0u;
    // A script runs even while the overlay holds the pads (the round start's taunt).
    const bool scripted = (script & 0x80000000u) != 0u;
    if (scripted) {
        const auto digital1 = static_cast<std::uint16_t>(script & 0xffffu);
        const auto digital2 = static_cast<std::uint16_t>((script >> 16) & 0x7fffu);
        state = neutralPadState();
        state.button[kPadButtonDigital1] = digital1;
        state.button[kPadButtonDigital2] = digital2;
        if (const std::uint32_t stick = g_pad_script_stick[port].load(); (stick & 0x80000000u) != 0u) {
            state.button[kPadButtonAnalogLeftX] = static_cast<std::uint16_t>((stick >> 8) & 0xffu);
            state.button[kPadButtonAnalogLeftY] = static_cast<std::uint16_t>(stick & 0xffu);
        }
        // Pressure words, CellPad order from word 8: right, left, up, down, triangle, circle, cross, square, L1,
        // R1, L2, R2. The d-pad bits are 0x20 right, 0x80 left, 0x10 up, 0x40 down in digital1.
        constexpr std::array<std::pair<std::uint16_t, std::size_t>, 4> kDpad{
                {{0x20, 0}, {0x80, 1}, {0x10, 2}, {0x40, 3}}};
        for (const auto& [bit, index] : kDpad) {
            if ((digital1 & bit) != 0u) state.button[kPadButtonPressureFirst + index] = 0xff;
        }
        constexpr std::array<std::pair<std::uint16_t, std::size_t>, 8> kFace{
                {{0x10, 4}, {0x20, 5}, {0x40, 6}, {0x80, 7}, {0x04, 8}, {0x08, 9}, {0x01, 10}, {0x02, 11}}};
        for (const auto& [bit, index] : kFace) {
            if ((digital2 & bit) != 0u) state.button[kPadButtonPressureFirst + index] = 0xff;
        }
    }
    // Before the transform block below removes L3 + R3: the Local VS forfeit reads them.
    const std::uint16_t raw_digital1 = state.button[kPadButtonDigital1];
    // Versus mode in the field: Select (Back on most pads) held for half a second asks for the Versus menu, as F6
    // does (RaeveinFG, 2026-12-20). Checked here because the overlay runs only while it draws something. A short
    // tap stays the game's.
    // In a Training duel the same hold opens the Training settings page (RaeveinFG, 2026-12-20).
    const bool training_duel = tox2::pvpLocalVsDuel() && tox2::pvpTraining();
    if (tox2::versusMode() && (!tox2::pvpLocalVsDuel() || training_duel) && port < 2) {
        static std::array<std::chrono::steady_clock::time_point, 2> select_since{};
        static std::array<bool, 2> select_sent{};
        const auto now = std::chrono::steady_clock::now();
        if ((raw_digital1 & 0x01u) == 0u) {
            select_since[port] = {};
            select_sent[port] = false;
        } else if (select_since[port] == std::chrono::steady_clock::time_point{}) {
            select_since[port] = now;
        } else if (!select_sent[port] && now - select_since[port] >= std::chrono::milliseconds(500)) {
            select_sent[port] = true;
            if (training_duel) {
                tox2::requestTrainingMenu();
            } else {
                tox2::requestVersusMenu();
            }
        }
    }
    // Local VS balance (RaeveinFG, 2026-12-20): a fighter with 0 AC cannot free-run away (L2 held); steps stay.
    // The PvP back-off presses L2 for the round's winner on its own port and is left alone.
    if (port < 2 && tox2::pvpLocalVsDuel() && tox2::outOfAc(port) &&
        static_cast<std::int32_t>(port) != tox2::detail::g_pvp_forced_port.load()) {
        state.button[kPadButtonDigital2] &= ~0x01u;      // L2
        state.button[kPadButtonPressureFirst + 10] = 0;  // L2 pressure
    }
    if ((g_pad_transform_block.load() & (1u << port)) != 0u) {
        // L3 and R3 in digital1: 0x02 and 0x04.
        constexpr std::uint16_t kSticks = 0x02u | 0x04u;
        if ((state.button[kPadButtonDigital1] & kSticks) == kSticks) state.button[kPadButtonDigital1] &= ~kSticks;
    }
    if (const bool held = g_overlay_holds_pad.load(); held != g_pad.overlay_held) {
        g_pad.overlay_held = held;
        if (!held) g_pad.releasing = true;
    }
    if (scripted) {
        entry.held_released = false;  // when the script ends under a hold, the game is shown all released once
    } else if (g_pad.overlay_held && !entry.held_released) {
        // "No change" alone would leave the game on the last input it saw (a stick held keeps the fighter
        // walking), so a held pad first reports everything released, once.
        entry.held_released = true;
        state = neutralPadState();
    } else if (g_pad.intercepted || g_pad.overlay_held) {
        tox2Write32(base, data, kLenNoChange);
        ctx->gpr[3] = kCellOk;
        return;
    }
    if (!g_pad.overlay_held) entry.held_released = false;
    if (g_pad.releasing) {
        if (watchedButtonHeld()) {
            // One change to "everything released" is reported, then len 0 until the buttons are up. A scripted
            // port keeps its script: it holds no host buttons, and the flee after the rematch prompt starts while
            // the button that closed the prompt is still down.
            if (!scripted) state = neutralPadState();
        } else {
            g_pad.releasing = false;
            for (Port& each : g_pad.ports) each.buffer_cleared = true;
        }
    }

    // Training: a second Select press within 1.5 s of the last one is the game's double tap for the control mode
    // (Select is digital1 0x01). Each press restarts the window, as the game's label stays open while it is pressed.
    // A Local VS match keeps the modes picked on the select screen, so there the tap does nothing.
    if (tox2::pvpLocalVsDuel() && tox2::pvpTraining()) {
        static std::array<bool, kMaxPads> select_down{};
        static std::array<std::chrono::steady_clock::time_point, kMaxPads> last_select{};
        const bool down = (state.button[kPadButtonDigital1] & 0x01u) != 0u;
        if (down && !select_down[port]) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_select[port] < std::chrono::milliseconds(1500)) tox2::requestControlModeAdvance(port);
            last_select[port] = now;
        }
        select_down[port] = down;
    }
    // Local VS (not Training): R1 opens the target panel (the opponent's HP and weak/strong points), which stops the
    // battle; opened and closed again quickly, it still breaks up the other player's combo. So R1 does nothing in a
    // duel, unless L1 is held (L1 + R1 is Ludger's weapon swap).
    if (tox2::pvpLocalVsDuel() && !tox2::pvpTraining() && !scripted) {
        constexpr std::uint16_t kL1 = 0x04u;  // digital2
        constexpr std::uint16_t kR1 = 0x08u;
        constexpr std::size_t kR1Pressure = 9;  // pressure order: right, left, up, down, triangle, circle, cross,
                                                // square, L1, R1, L2, R2
        if ((state.button[kPadButtonDigital2] & kL1) == 0u) {
            state.button[kPadButtonDigital2] &= ~kR1;
            state.button[kPadButtonPressureFirst + kR1Pressure] = 0;
        }
        // No menus once a match runs (RaeveinFG, 2026-12-20): Triangle (the battle menu, digital2 0x10), Start and
        // Select (digital1 0x08 and 0x01) never reach the game. Artes are picked before the match.
        constexpr std::uint16_t kTriangle = 0x10u;
        constexpr std::size_t kTrianglePressure = 4;
        constexpr std::uint16_t kStart = 0x08u;
        constexpr std::uint16_t kSelect = 0x01u;
        state.button[kPadButtonDigital2] &= ~kTriangle;
        state.button[kPadButtonPressureFirst + kTrianglePressure] = 0;
        state.button[kPadButtonDigital1] &= ~(kStart | kSelect);
        // No d-pad either (RaeveinFG, 2026-12-20): its directions link to a party member, and in a duel that is the
        // opponent (a linked fighter is run by the partner AI). Movement is on the left stick. The leave-the-battle
        // presses after a declined rematch are scripted and not filtered here.
        constexpr std::uint16_t kDpad = 0x10u | 0x20u | 0x40u | 0x80u;  // digital1: up, right, down, left
        state.button[kPadButtonDigital1] &= ~kDpad;
        for (std::size_t i = 0; i < 4; ++i) state.button[kPadButtonPressureFirst + i] = 0;
        // Forfeit: L3 + R3 (digital1 0x02 and 0x04) held for 2 s loses the set; the other player wins it at once.
        // Start pauses the game, so it cannot be part of it. L3 + R3 is Ludger's transformation, which a Local VS
        // duel blocks anyway (setPadTransformBlock); for everyone the pair never reaches the game together. Port 0
        // is P1, port 1 P2, as on the rematch prompt.
        constexpr std::uint16_t kSticks = 0x02u | 0x04u;
        if ((state.button[kPadButtonDigital1] & kSticks) == kSticks) state.button[kPadButtonDigital1] &= ~kSticks;
        constexpr auto kForfeitHold = std::chrono::seconds(2);
        static std::array<std::chrono::steady_clock::time_point, kMaxPads> forfeit_since{};
        static std::array<bool, kMaxPads> forfeit_done{};
        const bool both = (raw_digital1 & kSticks) == kSticks;
        if (!both) {
            forfeit_since[port] = {};
            forfeit_done[port] = false;
            tox2::setForfeitHold(port, 0.0f);
        } else if (port < 2 && !forfeit_done[port]) {
            const auto now = std::chrono::steady_clock::now();
            if (forfeit_since[port] == std::chrono::steady_clock::time_point{}) forfeit_since[port] = now;
            tox2::setForfeitHold(port, std::min(1.0f, std::chrono::duration<float>(now - forfeit_since[port]) /
                                                              std::chrono::duration<float>(kForfeitHold)));
            const std::uint32_t to_win = tox2::pvpRoundsToWin();
            const bool decided = tox2::pvpScore(0) >= to_win || tox2::pvpScore(1) >= to_win;
            if (now - forfeit_since[port] >= kForfeitHold && !decided) {
                forfeit_done[port] = true;
                tox2::setForfeitHold(port, 0.0f);
                const int winner = port == 0 ? 1 : 0;
                tox2::awardPvpSet(winner);
                logInfo("PVP: P{} forfeits (L3 + R3 held 2 s); the set goes to P{}", port + 1, winner + 1);
            }
        }
    }
    const bool press_on = (entry.setting & kSettingPressOn) != 0;
    const bool sensor_on = (entry.setting & kSettingSensorOn) != 0;

    // Sensor words only count as input while sensors are on; they are copied below either way.
    const std::size_t compared_end = sensor_on ? kPadButtonCount : kPadButtonSensorFirst;
    bool changed = false;
    for (std::size_t i = kPadButtonDigital1; i < compared_end; i++) {
        if (entry.output[i] != state.button[i]) {
            entry.output[i] = state.button[i];
            changed = true;
        }
    }

    std::uint32_t len = kLenNoChange;
    if (sensor_on) {
        const auto now = std::chrono::steady_clock::now();
        if (changed || entry.buffer_cleared || now - entry.last_sensor_update >= kSensorInterval) {
            len = kLenChangeSensorOn;
            entry.last_sensor_update = now;
        }
    } else if (changed || entry.buffer_cleared) {
        len = press_on ? kLenChangePressOn : kLenChangeDefault;
    }
    entry.buffer_cleared = false;

    tox2Write32(base, data, len);
    if (len == kLenNoChange) {
        ctx->gpr[3] = kCellOk;
        return;
    }

    const auto put = [&](std::size_t index, std::uint16_t value) {
        tox2Write16(base, data + kDataButtons + static_cast<std::uint32_t>(index) * 2, value);
    };
    put(0, 0);
    put(1, static_cast<std::uint16_t>((0x7 << 4) | std::min<std::uint32_t>(len / 2, 15)));
    for (std::size_t i = kPadButtonDigital1; i < kPadButtonPressureFirst; i++) put(i, state.button[i]);
    // The pressure area is cleared when the game did not ask for pressure data.
    for (std::size_t i = kPadButtonPressureFirst; i < kPadButtonSensorFirst; i++) {
        put(i, press_on ? state.button[i] : 0);
    }
    if (len == kLenChangeSensorOn) {
        for (std::size_t i = kPadButtonSensorFirst; i < kPadButtonCount; i++) put(i, state.button[i]);
    }
    ctx->gpr[3] = kCellOk;
}

// cellPadGetInfo2(CellPadInfo2* info)
void padGetInfo2(Tox2PpuContext* ctx, std::uint8_t* base) {
    const std::uint32_t info = argU32(ctx, 0);
    if (g_pad.max_connect == 0) {
        ctx->gpr[3] = kErrorUninitialized;
        return;
    }
    if (info == 0) {
        ctx->gpr[3] = kErrorInvalidParameter;
        return;
    }
    std::fill_n(base + info, kInfo2Size, std::uint8_t{0});
    tox2Write32(base, info, portCount());  // clamped, unlike the value passed to cellPadInit
    tox2Write32(base, info + kInfo2SystemInfo, g_pad.intercepted ? kSystemInfoIntercepted : 0);

    std::uint32_t now_connect = 0;
    for (std::uint32_t port = 0; port < portCount(); port++) {
        const PadPortState state = pollPort(port);
        Port& entry = g_pad.ports[port];
        tox2Write32(base, info + kInfo2PortStatus + 4 * port, entry.port_status);
        tox2Write32(base, info + kInfo2PortSetting + 4 * port, entry.setting);
        entry.port_status &= ~kStatusAssignChanges;
        if (!state.connected) continue;
        tox2Write32(base, info + kInfo2DeviceCapability + 4 * port, state.device_capability);
        tox2Write32(base, info + kInfo2DeviceType + 4 * port, state.device_type);
        now_connect++;
    }
    tox2Write32(base, info + kInfo2NowConnect, now_connect);
    ctx->gpr[3] = kCellOk;
}

// cellPadSetActDirect(u32 port_no, CellPadActParam* param)
void padSetActDirect(Tox2PpuContext* ctx, std::uint8_t* base) {
    const std::uint32_t port = argU32(ctx, 0);
    const std::uint32_t param = argU32(ctx, 1);
    if (g_pad.max_connect == 0) {
        ctx->gpr[3] = kErrorUninitialized;
        return;
    }
    if (port >= kMaxPads || param == 0) {
        ctx->gpr[3] = kErrorInvalidParameter;
        return;
    }
    for (std::uint32_t i = 0; i < kActReservedCount; i++) {
        if (base[param + kActReserved + i] != 0) {
            ctx->gpr[3] = kErrorInvalidParameter;
            return;
        }
    }
    if (port >= portCount()) {
        ctx->gpr[3] = kErrorNoDevice;
        return;
    }
    const PadPortState state = pollPort(port);
    if (!state.connected) {
        ctx->gpr[3] = kErrorNoDevice;
        return;
    }
    if ((state.device_capability & kCapabilityActuator) == 0) {
        ctx->gpr[3] = kErrorUnsupportedGamepad;
        return;
    }
    // motor[0] is the small motor, motor[1] the large one.
    provider().setVibration(port, base[param], base[param + 1]);
    ctx->gpr[3] = kCellOk;
}

constexpr HleEntry kHandlers[] = {
        {kModule, 0x1cf98800, "cellPadInit", padInit},
        {kModule, 0x4d9b75d5, "cellPadEnd", padEnd},
        {kModule, 0x578e3c98, "cellPadSetPortSetting", padSetPortSetting},
        {kModule, 0x8b72cda1, "cellPadGetData", padGetData},
        {kModule, 0xa703a51d, "cellPadGetInfo2", padGetInfo2},
        {kModule, 0xf65544ee, "cellPadSetActDirect", padSetActDirect},
};

}  // namespace

std::span<const HleEntry> cellPadHandlers() { return kHandlers; }

void openPadBootGate() {
    if (!g_boot_gate_open.exchange(true)) logInfo("tox2: pad: boot gate open, input reaches the game");
}

PadPortState neutralPadState() {
    PadPortState state;
    state.connected = true;
    state.device_capability = kPadCapabilityStandard;
    state.device_type = 0;  // CELL_PAD_DEV_TYPE_STANDARD
    for (std::size_t i = kPadButtonAnalogRightX; i <= kPadButtonAnalogLeftY; i++) state.button[i] = 0x80;
    // Sensor values of a DualShock 3 lying flat.
    state.button[kPadButtonSensorFirst + 0] = 512;
    state.button[kPadButtonSensorFirst + 1] = 399;
    state.button[kPadButtonSensorFirst + 2] = 512;
    state.button[kPadButtonSensorFirst + 3] = 512;
    return state;
}

void setPadProvider(std::unique_ptr<PadProvider> provider) {
    g_pad.provider = provider ? std::move(provider) : makeProvider("none");
    g_pad.ports = {};
}

bool setPadBackend(std::string_view name) {
    std::unique_ptr<PadProvider> made = makeProvider(name);
    if (!made) return false;
    setPadProvider(std::move(made));
    return true;
}

void setPadIntercepted(bool intercepted) {
    if (intercepted == g_pad.intercepted) return;
    g_pad.intercepted = intercepted;
    if (!intercepted) g_pad.releasing = true;
}

bool padIntercepted() { return g_pad.intercepted; }

void setPadHeldByOverlay(bool held) { g_overlay_holds_pad.store(held); }

void setPadTransformBlock(std::uint32_t ports) { g_pad_transform_block.store(ports); }

void setPadScript(std::uint16_t digital1, std::uint16_t digital2) { setPadScriptOn(0, digital1, digital2); }

void setPadScriptHeld(std::uint32_t port, std::uint16_t digital1, std::uint16_t digital2) {
    if (port >= g_pad_script.size()) return;
    g_pad_script[port].store(0x80000000u | digital1 | (static_cast<std::uint32_t>(digital2 & 0x7fffu) << 16));
}

void setPadScriptStick(std::uint32_t port, std::optional<std::pair<std::uint8_t, std::uint8_t>> stick) {
    if (port >= g_pad_script_stick.size()) return;
    g_pad_script_stick[port].store(stick ? 0x80000000u | (std::uint32_t{stick->first} << 8) | stick->second : 0u);
}

void setPadScriptOn(std::uint32_t port, std::uint16_t digital1, std::uint16_t digital2) {
    if (port >= g_pad_script.size()) return;
    g_pad_script[port].store(digital1 == 0u && digital2 == 0u
                                     ? 0u
                                     : 0x80000000u | digital1 | (static_cast<std::uint32_t>(digital2 & 0x7fffu) << 16));
}

PadPortState pollHostPad(std::uint32_t port) { return provider().poll(port); }

void resetCellPad() {
    g_pad = {};
    g_overlay_holds_pad.store(false);
}

}  // namespace tox2

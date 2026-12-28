#include "input/gamepad_hub.h"

#include <algorithm>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "core/log.h"
#include "input/gamepad_map.h"

namespace tox2 {

GamepadHub::GamepadHub(std::shared_ptr<GamepadBackend> backend, std::shared_ptr<KeyboardPadState> state,
                       GamepadHubOptions options, std::shared_ptr<KeyboardPadState> second_state)
    : backend_(std::move(backend)),
      state_(std::move(state)),
      second_state_(std::move(second_state)),
      options_(std::move(options)) {}

void GamepadHub::step(KeyboardPadState::Clock::time_point now) {
    const std::uint64_t generation = backend_->deviceGeneration();
    if (generation_ != generation) {
        // Recorded before devices(): an arrival in between only costs one more refresh.
        generation_ = generation;
        refreshDevices();
    }

    const bool foreground = !options_.is_foreground || options_.is_foreground();
    updateFocus(foreground);
    if (!foreground) return;

    publishReadings(now);
    forwardRumble(false);
}

void GamepadHub::refreshDevices() {
    const std::vector<GamepadDeviceInfo> devices = backend_->devices();
    const std::vector<GamepadSelection> selection = selectGamepads(devices, options_.steam);

    std::vector<Used> used;
    std::map<std::uint64_t, GamepadUse> uses;
    for (std::size_t i = 0; i < devices.size() && i < selection.size(); ++i) {
        const GamepadDeviceInfo& info = devices[i];
        const GamepadSelection& chosen = selection[i];
        uses[info.id] = chosen.use;

        const auto before = uses_.find(info.id);
        if (before == uses_.end() || before->second != chosen.use) {
            if (chosen.steam) {
                logInfo("tox2: pad: gamepad {} {} (steam slot {})", formatGamepadVidPid(info),
                        gamepadUseName(chosen.use), chosen.steam->slot);
            } else {
                logInfo("tox2: pad: gamepad {} {}", formatGamepadVidPid(info), gamepadUseName(chosen.use));
            }
        }
        if (chosen.use != GamepadUse::Used) continue;

        Used device{.id = info.id, .rumble = info.rumble};
        const auto existing = std::ranges::find(used_, info.id, &Used::id);
        if (existing != used_.end()) device.sent = existing->sent;
        used.push_back(device);
    }
    // A device that is still connected but no longer used (Steam's virtual pad took over) must not keep
    // vibrating. A device that disappeared needs nothing; its record goes with it.
    for (const Used& old : used_) {
        const bool still_used = std::ranges::any_of(used, [&](const Used& u) { return u.id == old.id; });
        const bool still_connected =
                std::ranges::any_of(devices, [&](const GamepadDeviceInfo& d) { return d.id == old.id; });
        if (still_used || !still_connected) continue;
        if (old.rumble && old.sent.value_or(GamepadRumble{}) != GamepadRumble{}) {
            backend_->setRumble(old.id, GamepadRumble{});
        }
    }
    used_ = std::move(used);
    uses_ = std::move(uses);
    state_->setGamepadConnected(!used_.empty());
    if (multiPad()) updateSlots();
}

void GamepadHub::updateSlots() {
    const auto is_used = [&](std::uint64_t id) {
        return std::ranges::any_of(used_, [&](const Used& device) { return device.id == id; });
    };
    // A slot whose device is gone is released before the slot can be reused, so a button held at
    // unplug does not carry into the next device on that port.
    for (std::size_t slot = 0; slot < slots_.size(); ++slot) {
        if (!slots_[slot] || is_used(*slots_[slot])) continue;
        KeyboardPadState& state = slot == 0 ? *state_ : *second_state_;
        state.releaseAll(InputSource::Gamepad);
        state.setAnalog(PadAnalog{});
        published_buttons_[slot] = 0;
        published_analog_[slot] = PadAnalog{};
        slots_[slot].reset();
    }
    // Unassigned devices fill empty slots in enumeration order. A device already in a slot is
    // skipped, so a device is never moved between ports while it stays connected.
    for (const Used& device : used_) {
        const bool slotted = std::ranges::any_of(
                slots_, [&](const std::optional<std::uint64_t>& slot) { return slot && *slot == device.id; });
        if (slotted) continue;
        for (std::size_t slot = 0; slot < slots_.size(); ++slot) {
            if (!slots_[slot]) {
                slots_[slot] = device.id;
                break;
            }
        }
    }
    // Connected follows the slots, not the used list: a port whose slot is empty is disconnected
    // even while another port's device is still present.
    state_->setGamepadConnected(slots_[0].has_value());
    second_state_->setGamepadConnected(slots_[1].has_value());
}

void GamepadHub::updateFocus(bool foreground) {
    // The window is created later on the RSX thread, so the process usually starts in the background:
    // the first step only records the state, and no pause or resume line belongs to it.
    const bool changed = foreground_.has_value() && *foreground_ != foreground;
    foreground_ = foreground;
    if (!changed) return;

    if (foreground) {
        logDebug("tox2: pad: gamepad input resumed");
        return;
    }
    // Released at once, without the minimum visible time: the game must not see a button that the
    // player can no longer let go of.
    state_->releaseAll(InputSource::Gamepad);
    state_->setAnalog(PadAnalog{});
    if (second_state_) {
        second_state_->releaseAll(InputSource::Gamepad);
        second_state_->setAnalog(PadAnalog{});
    }
    published_buttons_.fill(0);
    published_analog_.fill(PadAnalog{});
    forwardRumble(true);
    logDebug("tox2: pad: gamepad input paused (background)");
}

void GamepadHub::publishReadings(KeyboardPadState::Clock::time_point now) {
    bool touchpad = false;
    if (!multiPad()) {
        mapped_.clear();  // a member, so the 4 ms loop does not allocate
        for (const Used& device : used_) {
            // A device without a reading contributes nothing.
            if (const std::optional<GamepadReading> reading = backend_->read(device.id)) {
                mapped_.push_back(mapGamepadReading(*reading));
                touchpad = touchpad || reading->touchpad;
            }
        }
        // With no pad this is MappedPad{}: buttons are released with the normal minimum visible time.
        publishTo(0, mergeMappedPads(mapped_), now);
    } else {
        for (std::size_t slot = 0; slot < slots_.size(); ++slot) {
            if (!slots_[slot]) continue;
            // A device without a reading publishes the neutral pad, with the same release behaviour as
            // the merged path.
            MappedPad mapped;
            if (const std::optional<GamepadReading> reading = backend_->read(*slots_[slot])) {
                mapped = mapGamepadReading(*reading);
                touchpad = touchpad || reading->touchpad;
            }
            publishTo(slot, mapped, now);
        }
    }
    // The touchpad is not a PS3 button, so it never reaches the pad; only its press is reported.
    if (touchpad && !touchpad_down_ && options_.on_touchpad) {
        logInfo("tox2: pad: touchpad click");
        options_.on_touchpad();
    }
    touchpad_down_ = touchpad;
}

void GamepadHub::publishTo(std::size_t slot, const MappedPad& mapped, KeyboardPadState::Clock::time_point now) {
    KeyboardPadState& state = slot == 0 ? *state_ : *second_state_;
    if (mapped.buttons != published_buttons_[slot]) {
        state.setHeld(InputSource::Gamepad, mapped.buttons, now);
        published_buttons_[slot] = mapped.buttons;
    }
    if (mapped.analog != published_analog_[slot]) {
        state.setAnalog(mapped.analog);
        published_analog_[slot] = mapped.analog;
    }
}

void GamepadHub::forwardRumble(bool stop) {
    if (!multiPad()) {
        GamepadRumble wanted;
        if (!stop) {
            const auto [small_motor, large_motor] = state_->vibration();
            wanted = rumbleFromCellPad(small_motor, large_motor);
        }
        for (Used& device : used_) {
            if (device.rumble) sendRumble(device, wanted);
        }
        return;
    }
    std::array<GamepadRumble, 2> wanted{};
    if (!stop) {
        const auto [small0, large0] = state_->vibration();
        wanted[0] = rumbleFromCellPad(small0, large0);
        const auto [small1, large1] = second_state_->vibration();
        wanted[1] = rumbleFromCellPad(small1, large1);
    }
    for (Used& device : used_) {
        // A used device in no slot gets zero: it must not receive another port's rumble.
        GamepadRumble rumble;
        for (std::size_t slot = 0; slot < slots_.size(); ++slot) {
            if (slots_[slot] && *slots_[slot] == device.id) rumble = wanted[slot];
        }
        if (device.rumble) sendRumble(device, rumble);
    }
}

void GamepadHub::sendRumble(Used& device, const GamepadRumble& rumble) {
    // A device that was never told anything is at rest, so a first zero needs no call.
    if (device.sent.value_or(GamepadRumble{}) == rumble) return;
    backend_->setRumble(device.id, rumble);
    device.sent = rumble;
}

void startGamepadHub(GamepadBackendFactory make_backend, std::shared_ptr<KeyboardPadState> state,
                     GamepadThreadOptions options) {
    if (!state && !options.probe) return;
    std::thread([make_backend = std::move(make_backend), state = std::move(state), options = std::move(options)] {
        auto backend = make_backend();
        if (!backend || !*backend) {
            logWarn("tox2: pad: gameinput unavailable: {}; gamepads disabled",
                    backend ? std::string("no backend") : backend.error());
            return;
        }
        SteamContext steam;
        if (options.detect_steam) steam = options.detect_steam();
        logInfo("tox2: pad: gameinput {}", (*backend)->description());
        logInfo("tox2: pad: steam {}", formatSteamContext(steam));
        if (options.probe) logSteamVirtualGamepadInfo(steam);

        std::optional<GamepadHub> hub;
        if (state)
            hub.emplace(*backend, state,
                        GamepadHubOptions{.is_foreground = options.is_foreground,
                                          .steam = steam,
                                          .multi_pad = options.multi_pad,
                                          .on_touchpad = options.on_touchpad},
                        options.second_state);
        std::optional<GamepadProbe> probe;
        if (options.probe) probe.emplace(*backend);

        auto next_probe = KeyboardPadState::Clock::now();
        for (;;) {
            const auto now = KeyboardPadState::Clock::now();
            if (hub) hub->step(now);
            // The probe is slower than the hub: reading every device at 4 ms would only add backend calls.
            if (probe && now >= next_probe) {
                probe->step();
                next_probe = now + kGamepadProbeInterval;
            }
            std::this_thread::sleep_for(kGamepadPollInterval);
        }
    }).detach();
}

}  // namespace tox2

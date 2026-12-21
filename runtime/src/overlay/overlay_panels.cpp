#include "overlay/overlay_panels.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cfloat>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "audio/audio_engine.h"
#include "audio/audio_output.h"
#include "core/guest_dump.h"
#include "core/log.h"
#include "core/png_image.h"
#include "core/threads.h"
#include "imgui.h"
#include "pvp_menu/pvp_menu.h"
#include "render/render_scale.h"

namespace tox2 {

namespace {

#include "overlay/arte_numbers.inc"

constexpr float kBaseFontSize = 13.0f;  // the default font size before DPI scaling
constexpr float kWindowOffset = 10.0f;
constexpr float kMinWindowWidth = 440.0f;  // the window grows with its content; this keeps its width steady
constexpr float kMaxWindowWidth = 720.0f;  // a long path or kind name wraps or clips instead of stretching it
constexpr float kFrameGraphHeight = 60.0f;
constexpr float kMinGraphMaxMs = 33.4f;  // keeps a steady 60 Hz line in the lower half of the graph
constexpr double kUsPerMs = 1000.0;

constexpr std::array<const char*, 5> kLogLevelNames = {"trace", "debug", "info", "warn", "error"};

unsigned long long asUll(std::uint64_t value) { return static_cast<unsigned long long>(value); }

double toMs(std::chrono::nanoseconds duration) { return std::chrono::duration<double, std::milli>(duration).count(); }

// Lifetime wait figures per caller class; the rates come from the last two audio refreshes.
void drawGuestLockTable(const OverlayState& state) {
    const OverlayAudioStats& audio = state.audio;
    if (audio.locks.empty()) return;
    ImGui::TextUnformatted("guest lock");
    if (!ImGui::BeginTable("##guest_lock", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) return;
    char over_label[24];
    std::snprintf(over_label, sizeof(over_label), ">%.0f ms /s", static_cast<double>(kGuestLockWaitOverUs) / kUsPerMs);
    ImGui::TableSetupColumn("class");
    ImGui::TableSetupColumn("/s");
    ImGui::TableSetupColumn("wait p99 ms");
    ImGui::TableSetupColumn("wait max ms");
    ImGui::TableSetupColumn(over_label);
    ImGui::TableHeadersRow();
    for (std::size_t i = 0; i < audio.locks.size(); ++i) {
        const OverlayLockRow& row = audio.locks[i];
        const OverlayLockRate rate = i < state.lock_rates.size() ? state.lock_rates[i] : OverlayLockRate{};
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(row.name.c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%.0f", rate.acquisitions_per_s);
        ImGui::TableSetColumnIndex(2);
        ImGui::Text("%.2f", row.wait_p99_ms);
        ImGui::TableSetColumnIndex(3);
        ImGui::Text("%.2f", row.wait_max_ms);
        ImGui::TableSetColumnIndex(4);
        ImGui::Text("%.2f", rate.wait_over_per_s);
    }
    ImGui::EndTable();
}

void drawStats(const OverlayState& state) {
    const FrameStatsHistory& frames = state.frames;
    const double fps = frames.flipsPerSecond(FrameStatsHistory::Clock::now());

    ImGui::Text("flip %llu    %.1f flips/s", asUll(frames.flip()), fps);
    ImGui::Text("draws %llu    skipped %llu (total %llu)", asUll(frames.drawsLastFlip()),
                asUll(frames.skippedLastFlip()), asUll(frames.skippedTotal()));

    const float graph_max = std::max(frames.maxFrameTimeMs() * 1.1f, kMinGraphMaxMs);
    char overlay_text[32];
    std::snprintf(overlay_text, sizeof(overlay_text), "max %.1f ms", static_cast<double>(frames.maxFrameTimeMs()));
    const float scale = ImGui::GetFontSize() / kBaseFontSize;
    ImGui::PlotLines("##frame_time", frames.frameTimesMs().data(), static_cast<int>(frames.frameTimeCount()),
                     static_cast<int>(frames.frameTimeOffset()), overlay_text, 0.0f, graph_max,
                     ImVec2(0.0f, kFrameGraphHeight * scale));

    ImGui::SeparatorText("audio");
    const OverlayAudioStats& audio = state.audio;
    if (audio.output.empty()) {
        ImGui::TextUnformatted("n/a (audio not started)");
        return;
    }
    const double period_ms = toMs(kAudioBlockPeriod);
    ImGui::Text("output %s", audio.output.c_str());
    ImGui::Text("producer max %.3f ms of %.3f ms (margin %.3f ms)", audio.max_producer_ms, period_ms,
                period_ms - audio.max_producer_ms);
    ImGui::Text("blocks %llu    periods %llu    notifies failed %llu", asUll(audio.blocks), asUll(audio.periods),
                asUll(audio.notifies_failed));
    ImGui::Text("skipped periods %llu (%.2f/s)", asUll(audio.skipped_blocks), state.skipped_per_s);
    ImGui::Text("underrun frames %llu (%.0f/s)", asUll(audio.underrun_frames), state.underrun_frames_per_s);
    ImGui::Text("dropped blocks %llu", asUll(audio.blocks_dropped));
    ImGui::Text("clock correction %+.1f ppm", audio.clock_ppm);
    ImGui::Text("output fill %.0f frames (target %llu)", audio.mean_fill_frames, asUll(kFillTargetFrames));
    ImGui::Text("unwritten blocks %llu (%.2f/s, runs %llu)", asUll(audio.unwritten_blocks), state.unwritten_per_s,
                asUll(audio.unwritten_runs));
    for (const OverlaySpuRow& spu : audio.spu) {
        ImGui::Text("spu %s busy %.2f/%.2f/%.2f ms, >%.2f ms %llu", spu.name.c_str(), spu.busy_mean_ms, spu.busy_p99_ms,
                    spu.busy_max_ms, period_ms, asUll(spu.busy_over));
    }
    drawGuestLockTable(state);
}

// The renderer applies the choice after the flip that reports it, so the combo shows the pending request until
// the next flip reports the new scale back.
void drawResolutionScale(OverlayState& state, const OverlaySources& sources) {
    // 0 means the renderer has not reported a scale (no renderer behind the overlay).
    ImGui::BeginDisabled(state.resolution_scale == 0);
    const std::uint32_t shown =
            state.resolution_scale_request != 0 ? state.resolution_scale_request : state.resolution_scale;
    char preview[16] = "n/a";
    if (shown != 0) std::snprintf(preview, sizeof(preview), "%ux", shown);
    if (ImGui::BeginCombo("Internal resolution scale", preview)) {
        for (std::uint32_t scale = 1; scale <= kMaxResolutionScale; ++scale) {
            char label[16];
            std::snprintf(label, sizeof(label), "%ux", scale);
            if (ImGui::Selectable(label, scale == shown) && scale != shown) {
                state.resolution_scale_request = scale;
                if (sources.setting_changed)
                    sources.setting_changed(OverlaySetting::ResolutionScale, std::to_string(scale));
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

const char* aaModeLabel(AaMode mode) {
    switch (mode) {
        case AaMode::Supersample: return "Supersample";
        case AaMode::Msaa: return "MSAA 2x";
        case AaMode::Dlaa: return "DLAA";
    }
    return "?";
}

// Same pending-request display as the scale combo. The mode is unset when no renderer reports it.
void drawAntiAliasing(OverlayState& state, const OverlaySources& sources) {
    ImGui::BeginDisabled(!state.aa_mode.has_value());
    const std::optional<AaMode> shown = state.aa_mode_request ? state.aa_mode_request : state.aa_mode;
    if (ImGui::BeginCombo("Anti-aliasing", shown ? aaModeLabel(*shown) : "unknown")) {
        for (const AaMode mode : aaModeChoices(state)) {
            const bool selectable = mode != AaMode::Msaa || state.msaa_available;
            ImGui::BeginDisabled(!selectable);
            if (ImGui::Selectable(aaModeLabel(mode), shown == mode) && shown != mode) {
                state.aa_mode_request = mode;
                if (sources.setting_changed) sources.setting_changed(OverlaySetting::AaMode, aaModeName(mode));
            }
            ImGui::EndDisabled();
        }
        if (!state.msaa_available) ImGui::TextDisabled("MSAA is unavailable on this device");
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

// Listed only where the device and the presenter can run frame generation. Same pending-request display as the scale
// combo. Without DLAA it is drawn disabled and the saved target stays as it is, so it applies again when DLAA returns.
void drawFrameGen(OverlayState& state, const OverlaySources& sources) {
    if (!state.frame_gen_supported) return;
    const bool selectable = frameGenSelectable(state);
    const FrameGenTarget shown = state.frame_gen_request ? *state.frame_gen_request : state.frame_gen_target;
    ImGui::BeginDisabled(!selectable);
    if (ImGui::BeginCombo("Frame generation", frameGenItemLabel(shown).c_str())) {
        for (const FrameGenTarget target : frameGenChoices(state)) {
            if (ImGui::Selectable(frameGenItemLabel(target).c_str(), target == shown) && target != shown) {
                state.frame_gen_request = target;
                if (sources.setting_changed) {
                    sources.setting_changed(OverlaySetting::FrameGen, frameGenTargetName(target));
                }
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (!selectable) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", std::string(frameGenDisabledNote(state)).c_str());
    }
    const std::string status = frameGenStatusLine(state);
    if (!status.empty()) ImGui::TextWrapped("%s", status.c_str());
}

// Listed only where the device can write object motion. Disabled without DLAA, keeping its value.
void drawObjectMotion(OverlayState& state, const OverlaySources& sources) {
    if (!state.object_motion_supported) return;
    const bool selectable = objectMotionSelectable(state);
    bool shown = state.object_motion_request ? *state.object_motion_request : state.object_motion;
    ImGui::BeginDisabled(!selectable);
    if (ImGui::Checkbox("Object motion vectors", &shown)) {
        state.object_motion_request = shown;
        if (sources.setting_changed) sources.setting_changed(OverlaySetting::ObjectMotion, shown ? "on" : "off");
    }
    ImGui::EndDisabled();
    if (!selectable) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", std::string(frameGenDisabledNote(state)).c_str());
    }
}

const char* anisotropyLabel(std::uint32_t level) {
    switch (level) {
        case 1: return "Off";
        case 2: return "2x";
        case 4: return "4x";
        case 8: return "8x";
        case 16: return "16x";
        default: return "?";
    }
}

// Same pending-request display as the scale combo. A level of 0 means no renderer reports one; a device maximum
// below 2 means the samplerAnisotropy feature is missing.
void drawAnisotropy(OverlayState& state, const OverlaySources& sources) {
    const bool unsupported = state.anisotropy != 0 && state.max_anisotropy < 2.0f;
    ImGui::BeginDisabled(state.anisotropy == 0 || unsupported);
    const std::uint32_t shown = state.anisotropy_request != 0 ? state.anisotropy_request : state.anisotropy;
    const char* preview = unsupported ? "unavailable on this device" : shown != 0 ? anisotropyLabel(shown) : "n/a";
    if (ImGui::BeginCombo("Anisotropic filtering", preview)) {
        for (const std::uint32_t level : kAnisotropyLevels) {
            const bool selectable = level == 1 || static_cast<float>(level) <= state.max_anisotropy;
            ImGui::BeginDisabled(!selectable);
            if (ImGui::Selectable(anisotropyLabel(level), level == shown) && level != shown) {
                state.anisotropy_request = level;
                if (sources.setting_changed) sources.setting_changed(OverlaySetting::Anisotropy, anisotropyName(level));
            }
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

// Same pending-request display as the scale combo. Disabled without a window (nothing reports a status). The
// request is set for every pick, so choosing the current preset snaps a dragged window back; it is only reported
// for saving when it differs from the preset the combo shows.
void drawWindowSize(OverlayState& state, const OverlaySources& sources) {
    ImGui::BeginDisabled(!state.window.has_value());
    WindowStatus shown = state.window.value_or(WindowStatus{});
    if (state.window_size_request) shown.preset = *state.window_size_request;
    const std::string preview = state.window ? windowSizePreviewLabel(shown) : "n/a";
    if (ImGui::BeginCombo("Window size", preview.c_str())) {
        for (const WindowSizePreset preset : kWindowSizePresets) {
            const std::string label = windowSizeItemLabel(preset, shown.available);
            if (ImGui::Selectable(label.c_str(), preset == shown.preset)) {
                state.window_size_request = preset;
                if (preset != shown.preset && sources.setting_changed) {
                    sources.setting_changed(OverlaySetting::WindowSize, windowSizeName(preset));
                }
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

const char* flipLimitLabel(RsxFlipLimit limit) {
    switch (limit) {
        case RsxFlipLimit::Vsync: return "VSync (game flip mode)";
        case RsxFlipLimit::Hz60: return "60 Hz";
        case RsxFlipLimit::Off: return "Off";
    }
    return "?";
}

void drawSettings(OverlayState& state, const OverlaySources& sources) {
    ImGui::BeginDisabled(!sources.set_flip_limit);
    if (ImGui::BeginCombo("Flip limiter", flipLimitLabel(state.flip_limit))) {
        for (const RsxFlipLimit limit : {RsxFlipLimit::Vsync, RsxFlipLimit::Hz60, RsxFlipLimit::Off}) {
            if (ImGui::Selectable(flipLimitLabel(limit), limit == state.flip_limit) && limit != state.flip_limit) {
                state.flip_limit = limit;
                sources.set_flip_limit(limit);
                if (sources.setting_changed)
                    sources.setting_changed(OverlaySetting::FrameLimit, rsxFlipLimitName(limit));
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!sources.set_log_level);
    int level = static_cast<int>(state.log_level);
    if (level >= 0 && level < static_cast<int>(kLogLevelNames.size()) &&
        ImGui::BeginCombo("Log level", kLogLevelNames[static_cast<std::size_t>(level)])) {
        for (int i = 0; i < static_cast<int>(kLogLevelNames.size()); ++i) {
            if (ImGui::Selectable(kLogLevelNames[static_cast<std::size_t>(i)], i == level)) {
                state.log_level = static_cast<LogLevel>(i);
                sources.set_log_level(state.log_level);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    drawResolutionScale(state, sources);
    drawAntiAliasing(state, sources);
    drawFrameGen(state, sources);
    drawObjectMotion(state, sources);
    drawAnisotropy(state, sources);
    drawWindowSize(state, sources);

    if (sources.field_hud_hidden && sources.set_field_hud_hidden) {
        bool hidden = sources.field_hud_hidden();
        if (ImGui::Checkbox("Hide field HUD", &hidden)) sources.set_field_hud_hidden(hidden);
    }

    // Not wired to anything yet; shown so the layout of the finished panel is visible.
    ImGui::SeparatorText("(not implemented)");
    ImGui::BeginDisabled();
    float volume = 1.0f;
    ImGui::SliderFloat("Volume", &volume, 0.0f, 1.0f, "%.2f");
    ImGui::EndDisabled();
}

void drawCapture(OverlayState& state, const OverlaySources& sources) {
    const RsxCaptureStatus& capture = state.capture;

    ImGui::BeginDisabled(!sources.request_capture || !capture.available || capture.pending || capture.recording != 0);
    if (ImGui::Button("Capture next flip")) sources.request_capture();
    ImGui::EndDisabled();
    ImGui::SameLine();

    if (!capture.available) {
        ImGui::TextUnformatted("n/a (no frame builder)");
    } else if (capture.pending) {
        ImGui::TextUnformatted("pending");
    } else if (capture.recording != 0) {
        ImGui::Text("recording frame %u", capture.recording);
    } else if (capture.last_frame == 0) {
        ImGui::TextUnformatted("no capture yet");
    } else if (!capture.last_error.empty()) {
        ImGui::TextWrapped("frame %u failed: %s", capture.last_frame, capture.last_error.c_str());
    } else {
        ImGui::TextWrapped("frame %u -> %s", capture.last_frame, capture.last_path.c_str());
    }

    if (ImGui::Button("Dump next flip as PNG")) state.dump_requested = true;
    ImGui::SameLine();
    if (state.dump_requested) {
        ImGui::TextUnformatted("requested");
    } else if (state.last_dump.empty()) {
        ImGui::TextUnformatted("no dump yet");
    } else {
        ImGui::TextWrapped("%s", state.last_dump.generic_string().c_str());
    }
    ImGui::Text("dumps written %llu    failed %llu    skipped %llu", asUll(state.dumps.written),
                asUll(state.dumps.failed), asUll(state.dumps.skipped));
}

void drawUnimplemented(const OverlayState& state, const OverlaySources& sources) {
    // The filter text must outlive a frame and the model stays free of ImGui types, so it lives here.
    // The overlay is single-instance and drawn from one thread.
    static ImGuiTextFilter filter;
    filter.Draw("Filter", ImGui::GetFontSize() * 14.0f);

    if (!sources.unimplemented) {
        ImGui::TextUnformatted("n/a");
        return;
    }
    const float scale = ImGui::GetFontSize() / kBaseFontSize;
    if (ImGui::BeginTable("##unimplemented", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0.0f, 200.0f * scale))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("count", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 6.0f);
        ImGui::TableSetupColumn("kind", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (const auto& [kind, count] : state.unimplemented) {
            if (!filter.PassFilter(kind.c_str())) continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%llu", asUll(count));
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(kind.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::Text("dropped (table full) %llu", asUll(state.unimplemented_dropped));
}

// Names by the game's character id (status object +0x08), the US spellings.
const char* pvpCharacterName(std::uint32_t character) {
    static constexpr std::array<const char*, 10> kNames = {"?",     "Jude", "Milla", "Alvin", "Elize",
                                                           "Rowen", "Leia", "Gaius", "Muzet", "Ludger"};
    return character < kNames.size() ? kNames[character] : "?";
}

void drawPvpActorTable(const std::vector<PvpActorInfo>& actors) {
    if (!ImGui::BeginTable("##pvp_actors", 7, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) return;
    ImGui::TableSetupColumn("Slot");
    ImGui::TableSetupColumn("Role");
    ImGui::TableSetupColumn("HP");
    ImGui::TableSetupColumn("Pad");
    ImGui::TableSetupColumn("Side");
    ImGui::TableSetupColumn("Faction");
    ImGui::TableSetupColumn("Target");
    ImGui::TableHeadersRow();
    for (const PvpActorInfo& info : actors) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text("%u", info.slot);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(info.enemy       ? (info.frozen ? "enemy (frozen)" : "enemy")
                               : info.sidelined ? "party (sidelined)"
                               : info.pad == 0  ? "player 1"
                               : info.pad == 1  ? "player 2"
                                                : "party");
        ImGui::TableNextColumn();
        if (info.hp != 0) {
            ImGui::Text("%u", info.hp);
        } else {
            ImGui::TextUnformatted("-");
        }
        ImGui::TableNextColumn();
        ImGui::Text("%u", info.pad);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(info.side == 0 ? "party" : "enemy");
        ImGui::TableNextColumn();
        ImGui::Text("%08x", info.faction);
        ImGui::TableNextColumn();
        const auto target = std::find_if(actors.begin(), actors.end(),
                                         [&](const PvpActorInfo& other) { return other.actor == info.target; });
        if (target != actors.end()) {
            ImGui::Text("slot %u", target->slot);
        } else {
            ImGui::TextUnformatted(info.target == 0 ? "-" : "?");
        }
    }
    ImGui::EndTable();
}

// One picker per battle position, written straight into the game's party list. Picking someone already in the
// party trades the two positions, so nobody is listed twice unless `allow_twice`. False when the list is not there.
bool drawPartyPickers(bool allow_twice) {
    const std::optional<std::vector<std::uint32_t>> list = readPartyList();
    if (!list) {
        ImGui::TextUnformatted("Party: list not found (load a save first)");
        return false;
    }
    ImGui::TextUnformatted("Party (opening the menu with Triangle applies it):");
    for (std::uint32_t position = 0; position < 4; position++) {
        const std::uint32_t current = (*list)[position];
        const std::string label = std::format("Position {}##party{}", position + 1, position);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
        if (!ImGui::BeginCombo(label.c_str(), current != 0 ? pvpCharacterName(current) : "(empty)")) continue;
        for (std::uint32_t character = 1; character <= 9; character++) {
            if (!ImGui::Selectable(pvpCharacterName(character), character == current) || character == current) {
                continue;
            }
            const auto other = std::find(list->begin(), list->end(), character);
            if (other != list->end() && !allow_twice) {
                writePartyMember(static_cast<std::uint32_t>(other - list->begin()), current);
            }
            writePartyMember(position, character);
        }
        ImGui::EndCombo();
    }
    return true;
}

}  // namespace

namespace {

// Read on each confirm, so a file edited while the game runs is used at the next pick.
LevelTable loadLocalVsLevels() {
    std::FILE* file = std::fopen(kLocalVsLevelsFile, "rb");
    if (file == nullptr) {
        logInfo("LOCALVS: {} not found, levels fall back to EXP", kLocalVsLevelsFile);
        return {};
    }
    std::string text;
    char buffer[4096];
    for (std::size_t got = 0; (got = std::fread(buffer, 1, sizeof buffer, file)) > 0;) text.append(buffer, got);
    std::fclose(file);
    LevelTable table = LevelTable::parse(text);
    logInfo("LOCALVS: {} entries in {}, {} lines skipped", table.size(), kLocalVsLevelsFile, table.skipped());
    return table;
}

}  // namespace

WeaponCatalog loadLocalVsWeapons() {
    std::FILE* file = std::fopen(kLocalVsWeaponsFile, "rb");
    if (file == nullptr) {
        logInfo("LOCALVS: {} not found, no weapon row", kLocalVsWeaponsFile);
        return {};
    }
    std::string text;
    char buffer[4096];
    for (std::size_t got = 0; (got = std::fread(buffer, 1, sizeof buffer, file)) > 0;) text.append(buffer, got);
    std::fclose(file);
    int skipped = 0;
    WeaponCatalog catalog = parseWeaponTable(text, &skipped);
    // A table made before Ludger's swords were listed: he still gets his starting swords, not the save's.
    if (catalog[kLudger].options.empty()) catalog[kLudger].options = {{kLudgerStartSwords, "Starting swords", 0, 0}};
    std::size_t total = 0;
    for (const WeaponChoices& choices : catalog) total += choices.options.size();
    logInfo("LOCALVS: {} weapons in {}, {} lines skipped", total, kLocalVsWeaponsFile, skipped);
    return catalog;
}

void enforceLocalVsLocks() {
    if (!ludgerL1Lock()) return;
    // Any L1 word that is not 0 is an arte a player assigned after the pick: empty them all again.
    for (const auto& [offset, value] : ludgerL1ClearFields()) {
        const auto word = readCharacterWords(kLudger, offset, 1);
        if (word && (*word)[0] != value) {
            if (writeCharacterFields(kLudger, ludgerL1ClearFields())) {
                logInfo("LOCALVS: Balanced Ludger: L1 artes removed again");
            }
            return;
        }
    }
}

// Versus plays every character with the same skill rules (RaeveinFG's balance list, 2026-12-18). Set skills are one bit
// per skill id in the character record from +0x4590, the same ids for every character (found by switching each
// skill in the menu between two snapshots). Step Guard is on for everyone (2026-12-19); its guard point is meant for
// Gaius and Alvin only, which is not built yet.
namespace {

struct SkillBit {
    std::uint32_t offset;
    std::uint32_t mask;
    bool on;
};
constexpr std::array<SkillBit, 9> kVersusSkills{{
        {0x4598u, 0x00020000u, true},   // Combo Siphon: TP back from long combos
        {0x45b4u, 0x04000000u, false},  // Damage Control off: its 30% knockback immunity makes combos random
        {0x459cu, 0x00000200u, true},   // Step Guard
        {0x459cu, 0x00000800u, true},   // Long Step
        {0x459cu, 0x00000100u, true},   // Cross Counter
        {0x45acu, 0x01000000u, true},   // Guard Plus
        {0x459cu, 0x00100000u, true},   // Quick Recover
        {0x45acu, 0x00040000u, true},   // Sprinter
        {0x45a4u, 0x00010000u, true},   // Recall: the rounds' revive
}};
constexpr std::uint32_t kSkillBitsFirst = 0x4590u;
constexpr std::uint32_t kSkillBitsWords = 12u;

bool applyVersusSkills(std::uint32_t character) {
    const std::optional<std::vector<std::uint32_t>> words =
            readCharacterWords(character, kSkillBitsFirst, kSkillBitsWords);
    if (!words || words->size() != kSkillBitsWords) return false;
    std::vector<std::uint32_t> changed = *words;
    for (const SkillBit& bit : kVersusSkills) {
        std::uint32_t& word = changed[(bit.offset - kSkillBitsFirst) / 4u];
        word = bit.on ? (word | bit.mask) : (word & ~bit.mask);
    }
    LevelFields fields;
    for (std::uint32_t i = 0; i < kSkillBitsWords; ++i) {
        if (changed[i] != (*words)[i]) fields.emplace_back(kSkillBitsFirst + i * 4u, changed[i]);
    }
    return fields.empty() || writeCharacterFields(character, fields);
}

// Every arte of all nine characters to `uses` (use count slot: record +0x514 + 4 * the arte's attack number, checked
// against snapshots of all nine). Returns how many characters were written. The counts alone never block saving
// (RaeveinFG, 2026-12-20: Vanilla players may keep them); a Versus copy of the characters still does.
int setAllArteUses(std::uint32_t uses) {
    constexpr std::uint32_t kArteUsesBase = 0x514u;
    int written = 0;
    std::size_t artes = 0;
    for (const ArteNumbers& character : kArteNumbers) {
        LevelFields fields;
        for (const std::uint16_t attack : character.attacks) fields.emplace_back(kArteUsesBase + 4u * attack, uses);
        if (writeCharacterFields(character.character, fields, false)) {
            ++written;
            artes += fields.size();
        }
    }
    logInfo("VERSUS: arte uses set to {}: {} of {} characters, {} artes", uses, written, kArteNumbers.size(), artes);
    return written;
}

}  // namespace

std::optional<std::string> applyLocalVsPicks(const LocalVsModel& model) {
    const std::optional<std::vector<std::uint32_t>> found = readPartyList();
    if (!found) return "Load a save first: the party list is not there yet.";
    // Both players start from the same characters and bag: the Versus build, made from the first save Local VS loads.
    // The picks below (level, weapon, skills) then go on top of it.
    if (!std::filesystem::exists(kVersusBuildFile) && !saveVersusBuild(kVersusBuildFile)) {
        return "The Versus build could not be made from this save.";
    }
    if (!applyVersusBuild(kVersusBuildFile, nullptr)) return "The Versus build could not be applied (see the log).";
    // Versus default (RaeveinFG, 2026-12-20): every arte fully used, so all mastery bonuses are on for everyone. The
    // build above is in memory only and blocks saving, so the save's own counts are untouched.
    if (setAllArteUses(9999u) != static_cast<int>(kArteNumbers.size())) return "The arte uses could not be set.";
    std::vector<std::uint32_t> list = *found;
    for (std::uint32_t position = 0; position < 2; ++position) {
        const std::uint32_t character = model.pick(static_cast<int>(position)).character;
        const auto other = std::find(list.begin(), list.end(), character);
        if (other != list.end()) *other = list[position];
        list[position] = character;
    }
    for (std::uint32_t position = 0; position < list.size(); ++position) {
        if (list[position] != (*found)[position] && !writePartyMember(position, list[position])) {
            return "The party list could not be written.";
        }
    }
    const LevelTable levels = loadLocalVsLevels();
    for (int player = 0; player < 2; ++player) {
        const PlayerPick& pick = model.pick(player);
        if (const std::optional<LevelFields> fields = levels.find(pick.character, pick.level())) {
            // Level, HP/TP, EXP and stats as the game set them at that level: right at once, and also lower than
            // the save's own level.
            if (!writeCharacterFields(pick.character, *fields)) return "The character record could not be written.";
            continue;
        }
        // No captured values: only raise EXP; the game's own level-up sets the stats after the next battle.
        if (const std::optional<std::uint32_t> exp = pvpLevelExp(pick.character, pick.level())) {
            setCharacterExp(pick.character, *exp);
        }
    }
    for (int player = 0; player < 2; ++player) {
        const PlayerPick& pick = model.pick(player);
        // Balanced Ludger keeps his three weapons, the arte button and the right stick, but nothing with L1 held.
        if (pick.character != kLudger || pick.version != CharacterVersion::Balanced) continue;
        if (!writeCharacterFields(kLudger, ludgerL1ClearFields())) return "Ludger's artes could not be written.";
    }
    const auto balanced = [&](int player) {
        return model.pick(player).character == kLudger && model.pick(player).version == CharacterVersion::Balanced;
    };
    setLudgerL1Lock(balanced(0) || balanced(1));
    // The ailment rules follow the versions: Balanced only while both picked it; either player's Chaos wins.
    setPvpBalancedRules(model.pick(0).version == CharacterVersion::Balanced &&
                        model.pick(1).version == CharacterVersion::Balanced);
    if (!allGearGiven()) giveAllGear();
    for (int player = 0; player < 2; ++player) {
        // The game works the weapon's values out from the slot every frame; All Gear keeps the bag stocked.
        const WeaponOption* weapon = model.weapon(player);
        if (weapon == nullptr) continue;
        const std::uint32_t item = kWeaponItemBase | weapon->number;
        LevelFields slot = {{kWeaponSlotOffset, item}};
        if (model.pick(player).character == kLudger) {
            slot.push_back({kLudgerSwordsCopy, item});
            slot.push_back({ludgerArteSet(LudgerWeapon::DualSwords), item});
            const WeaponOption* hammer = model.ludgerHammer(player);
            const WeaponOption* guns = model.ludgerGuns(player);
            slot.push_back({ludgerArteSet(LudgerWeapon::Hammer),
                            kWeaponItemBase | (hammer ? hammer->number : kLudgerStartHammer)});
            slot.push_back(
                    {ludgerArteSet(LudgerWeapon::Guns), kWeaponItemBase | (guns ? guns->number : kLudgerStartGuns)});
        }
        if (!writeCharacterFields(model.pick(player).character, slot)) return "The weapon could not be equipped.";
    }
    for (int player = 0; player < 2; ++player) {
        if (!applyVersusSkills(model.pick(player).character)) return "The Versus skills could not be set.";
    }
    for (int player = 0; player < 2; ++player) {
        // ControlMode holds the game's own values; the duel writes them once its battle is up.
        requestStartControlMode(static_cast<std::uint32_t>(player), static_cast<int>(model.pick(player).control));
    }
    for (int player = 0; player < 2; ++player) {
        const PlayerPick& pick = model.pick(player);
        std::string extra = std::format(", {}", characterVersionName(pick.character, pick.version));
        const auto describe = [](const char* what, const WeaponOption* weapon) {
            if (weapon == nullptr) return std::string();
            return std::format(", {} {:#x} {} ({}/{})", what, weapon->number, weapon->name, weapon->p_atk,
                               weapon->a_atk);
        };
        extra += describe("weapon", model.weapon(player));
        extra += describe("hammer", model.ludgerHammer(player));
        extra += describe("guns", model.ludgerGuns(player));
        if (pick.weapon_matched) extra += " (matched)";
        extra += std::format(", control {}", controlModeName(pick.control));
        logInfo("LOCALVS: P{} {} level {}{}", player + 1, characterName(pick.character), pick.level(), extra);
    }
    return std::nullopt;
}

namespace {

// The party pickers as rows of the themed menus: "Position N" and a picker per battle position.
void drawPartyRows() {
    const std::optional<std::vector<std::uint32_t>> list = readPartyList();
    if (!list) {
        ImGui::TextDisabled("load a save first");
        return;
    }
    for (std::uint32_t position = 0; position < 4; position++) {
        const std::uint32_t current = (*list)[position];
        pvp::rowLabel(std::format("Position {}", position + 1).c_str());
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
        const std::string id = std::format("##trainerparty{}", position);
        if (!ImGui::BeginCombo(id.c_str(), current != 0 ? pvpCharacterName(current) : "(empty)")) continue;
        for (std::uint32_t character = 1; character <= 9; character++) {
            if (!ImGui::Selectable(pvpCharacterName(character), character == current) || character == current) {
                continue;
            }
            const auto other = std::find(list->begin(), list->end(), character);
            if (other != list->end()) writePartyMember(static_cast<std::uint32_t>(other - list->begin()), current);
            writePartyMember(position, character);
        }
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("press Triangle to open the menu and apply it");
}

void drawPartyList() {
    // Experimental mirror matches: the same character in two positions, which the game's own menu never allows.
    static bool allow_twice = false;
    if (!drawPartyPickers(allow_twice)) return;
    ImGui::Checkbox("Allow the same character twice (experimental mirror match)", &allow_twice);
    // Writes all nine characters (level, stats, equipment) of the loaded save to the file PvP Characters loads.
    static std::string records_status;
    if (ImGui::Button("Save characters for PvP")) {
        records_status =
                saveCharacterRecords("pvp-characters.bin") ? "saved to pvp-characters.bin" : "not saved, see log";
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(records_status.c_str());
    // Brings every party member to the same PvP level through the game's own level-up, so the stats are the real ones.
    static int levelled_to = 0;
    static int levelled_count = 0;
    ImGui::TextUnformatted("Level party to");
    for (const int level : {30, 50, 100}) {
        ImGui::SameLine();
        if (ImGui::Button(std::format("{}##pvplevel", level).c_str())) {
            levelled_to = level;
            levelled_count = levelCharactersTo(static_cast<std::uint32_t>(level));
        }
    }
    if (levelled_to != 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("%d raised to %d: win one battle", levelled_count, levelled_to);
    }
    if (savingBlocked()) {
        ImGui::SameLine();
        ImGui::TextDisabled("saving blocked until you load a save");
    }
}

// Set when a 1v1 starts, so the overlay opens the HUD with it.
std::atomic<bool> g_hud_wanted{false};

// The shared PvP menu's view of this game: the actor watch's snapshot and the PvP switches in core/threads.h.
class Tox2PvpBackend final : public pvp::Backend {
public:
    const char* windowTitle() const override { return "Tales of Xillia 2 PvP"; }
    const char* banner() const override { return "XILLIA 2"; }
    bool inBattle() const override { return !pvpSnapshot().empty(); }
    std::vector<pvp::Fighter> fighters() const override {
        std::vector<pvp::Fighter> out;
        for (const PvpActorInfo& info : pvpSnapshot()) {
            if (info.enemy || info.slot >= kPvpPartySlots) continue;
            out.push_back(pvp::Fighter{.slot = info.slot,
                                       .name = info.character != 0 ? pvpCharacterName(info.character)
                                                                   : std::format("Member {}", info.slot + 1),
                                       .hp = info.hp,
                                       .hp_known = info.character != 0});
        }
        return out;
    }
    std::uint32_t playerSlot(int player) const override { return player == 0 ? pvpPlayer1Slot() : pvpPlayer2Slot(); }
    void setPlayerSlot(int player, std::uint32_t slot) override {
        if (player == 0) {
            setPvpPlayer1Slot(slot);
        } else {
            setPvpPlayer2Slot(slot);
        }
    }
    bool matchRunning() const override { return pvpHostile(pvpPlayer2Slot()); }
    void startMatch() override {
        setPvpFreeze(true);
        setPvpSideline(true);
        for (std::uint32_t slot = 0; slot < kPvpPartySlots; slot++) setPvpHostile(slot, slot == pvpPlayer2Slot());
        requestPvpHpRefill();
        resetPvpScore();
        setPvpRounds(true);
        setPvpRoundsToWin(2);  // every match starts as best of 3; Bo5 is picked in the HUD after
        requestPvpRoundReset();
        // Both players fight with the characters from pvp-characters.bin. They stay on after the match: switching them
        // off during a battle broke the fighter's sounds and crashed the game when the battle ended.
        if (!pvpCharactersOn()) setPvpCharacters(true, "pvp-characters.bin");
        // Versus default: every arte at 9,999 uses. Only on the PvP characters, so the loaded save's own records are
        // never changed (they come back when the PvP characters are switched off).
        if (pvpCharactersOn()) setAllArteUses(9999u);
        g_hud_wanted.store(true);
    }
    void endMatch() override {
        for (std::uint32_t slot = 0; slot < kPvpPartySlots; slot++) setPvpHostile(slot, false);
        setPvpSideline(false);
        setPvpFreeze(false);
        setPvpRounds(false);
        setPvpHideEnemies(false);
    }
    bool anythingActive() const override {
        bool hostile = false;
        for (std::uint32_t slot = 0; slot < kPvpPartySlots; slot++) hostile = hostile || pvpHostile(slot);
        return hostile || pvpSideline() || pvpFreeze() || pvpHideEnemies();
    }
    std::uint32_t hpLimit() const override { return pvpHpLimit(); }
    void setHpLimit(std::uint32_t limit) override { setPvpHpLimit(limit); }
    void refillHp() override { requestPvpHpRefill(); }
    bool hpLimitInMenu() const override { return false; }  // set in the PvP HUD (F3/F5)
    bool matchInMenu() const override { return false; }    // started with F3 or from the PvP HUD
    bool freezeEnemies() const override { return pvpFreeze(); }
    void setFreezeEnemies(bool freeze) override { setPvpFreeze(freeze); }
    bool sideline() const override { return pvpSideline(); }
    void setSideline(bool sideline) override { setPvpSideline(sideline); }
    // Local VS and Training set both themselves and have only the two fighters in the party.
    bool showDuelSwitches() const override { return !pvpLocalVsDuel(); }
    void drawRules(const pvp::Theme& theme) override {
        // Training: the opponent's behaviour and the position reset (also on F7).
        if (pvpTraining()) {
            ImGui::SeparatorText("Training Settings");
            pvp::rowLabel("Opponent");
            constexpr std::array<std::pair<std::uint32_t, const char*>, 4> kBehaviours{
                    {{kTrainingStand, "Dummy##training"},
                     {kTrainingCpu, "CPU##training"},
                     {kTrainingRunAway, "Run away (WIP)##training"},
                     {kTrainingHuman, "Player 2##training"}}};
            for (std::size_t i = 0; i < kBehaviours.size(); ++i) {
                if (i != 0) ImGui::SameLine();
                const auto& [behaviour, label] = kBehaviours[i];
                if (pvp::choice(theme, label, pvpTrainingBehaviour() == behaviour)) setPvpTrainingBehaviour(behaviour);
            }
            pvp::rowLabel("Recover HP");
            constexpr std::array<std::pair<std::uint32_t, const char*>, 3> kRecover{
                    {{kRecoverOpponent, "Opponent##recover"},
                     {kRecoverBoth, "Both##recover"},
                     {kRecoverOff, "Off##recover"}}};
            for (std::size_t i = 0; i < kRecover.size(); ++i) {
                if (i != 0) ImGui::SameLine();
                const auto& [recover, label] = kRecover[i];
                if (pvp::choice(theme, label, pvpTrainingRecover() == recover)) setPvpTrainingRecover(recover);
            }
            // The Versus rules, which the training setup page leaves to this window.
            pvp::rowLabel("Even Stats");
            if (pvp::toggle(theme, "trainingstats", pvpEvenStats())) setPvpEvenStats(!pvpEvenStats());
            pvp::rowLabel("HP");
            for (std::size_t i = 0; i < kLocalVsHpLimits.size(); ++i) {
                if (i != 0) ImGui::SameLine();
                const std::uint32_t limit = kLocalVsHpLimits[i];
                const std::string label =
                        limit == 0 ? std::string("Full##traininghp") : std::format("{}##traininghp", limit);
                if (pvp::choice(theme, label.c_str(), pvpHpLimit() == limit)) setPvpHpLimit(limit);
            }
            pvp::rowLabel("Damage");
            for (std::size_t i = 0; i < kLocalVsDamagePercents.size(); ++i) {
                if (i != 0) ImGui::SameLine();
                const std::uint32_t percent = kLocalVsDamagePercents[i];
                const std::string label = std::format("{}%##trainingdamage", percent);
                if (pvp::choice(theme, label.c_str(), pvpDamagePercent() == percent)) setPvpDamagePercent(percent);
            }
            pvp::rowLabel("Infinite TP");
            if (pvp::toggle(theme, "trainingtp", pvpInfiniteTp())) setPvpInfiniteTp(!pvpInfiniteTp());
            pvp::rowLabel("AC Limit");
            if (pvp::toggle(theme, "trainingac", pvpAcLimit())) setPvpAcLimit(!pvpAcLimit());
            // Training only: the max AC to practise with (Local VS uses 6 plus 2 per round lost).
            pvp::rowLabel("Max AC");
            for (std::size_t i = 0; i < kTrainingMaxAcChoices.size(); ++i) {
                if (i != 0) ImGui::SameLine();
                const std::uint32_t ac = kTrainingMaxAcChoices[i];
                const std::string label =
                        ac == 0 ? std::string("Infinite##trainingmaxac") : std::format("{}##trainingmaxac", ac);
                if (pvp::choice(theme, label.c_str(), trainingMaxAc() == ac)) {
                    setTrainingMaxAc(ac);
                    logInfo("TRAINING: max AC {}", ac == 0 ? std::string("Infinite") : std::to_string(ac));
                }
            }
            // The same as F7: both back at their starts, revived and refilled.
            pvp::rowLabel("Positions");
            if (pvp::choice(theme, "Reset (F7)##training", false)) {
                requestPvpPlaceBoth();
                requestPvpRoundReset();
                logInfo("TRAINING: F2 window -> both back at their starts");
            }
            // The same as F8: the battle menu's artes page for player 1.
            pvp::rowLabel("Artes");
            if (pvp::choice(theme, "Open menu (F8)##training", false)) requestPvpTrainingArtesMenu();
        }
        // Local VS, Training and F3 matches set every arte to 9,999 uses on their own (setAllArteUses); this row does
        // it by hand, also in Vanilla, where the save may keep the counts.
        pvp::rowLabel("Arte Uses");
        if (pvp::choice(theme, "All artes 9999##arteuses", false)) setAllArteUses(9999u);
        // Everyone fights with the characters from pvp-characters.bin; the save's own come back when switched off.
        static bool characters_failed = false;
        pvp::rowLabel("PvP Characters");
        // Off is refused during a battle (see startMatch).
        const bool off_refused = pvpCharactersOn() && inBattle();
        ImGui::BeginDisabled(off_refused);
        const bool clicked = pvp::toggle(theme, "characters", pvpCharactersOn());
        ImGui::EndDisabled();
        if (clicked && !off_refused) {
            characters_failed = !setPvpCharacters(!pvpCharactersOn(), "pvp-characters.bin");
        }
        ImGui::SameLine();
        // No build ships with the mod: the file exists only once a player saves their own characters.
        std::error_code exists_error;
        const bool has_build = std::filesystem::exists("pvp-characters.bin", exists_error);
        if (!has_build && !pvpCharactersOn()) {
            characters_failed = false;
            ImGui::TextDisabled("no build yet: Save characters for PvP first");
        } else if (characters_failed) {
            ImGui::TextDisabled("not loaded, see log");
        } else if (pvpCharactersOn()) {
            ImGui::TextDisabled(off_refused ? "saving blocked, off after the battle"
                                            : "saving blocked, off before quitting");
        } else if (savingBlocked()) {
            ImGui::TextDisabled("saving blocked until you load a save");
        } else {
            ImGui::TextDisabled("load on the field, before a battle");
        }
        // Every weapon, headgear, armor and accessory (item ids 0x100-0x3ff), so players can make their own builds.
        // Saving stays allowed. On a save that already holds the gear the switch shows off: switching it on and off
        // again removes the gear.
        pvp::rowLabel("All Gear");
        if (pvp::toggle(theme, "allgear", allGearGiven())) {
            if (allGearGiven()) {
                removeAllGear();
            } else {
                giveAllGear();
            }
        }
        ImGui::SameLine();
        ImGui::TextDisabled(allGearGiven() ? "off removes it, also from a save" : "for custom builds");
    }
    void drawAdvanced() override {
        const std::vector<PvpActorInfo> actors = pvpSnapshot();
        for (std::uint32_t slot = 0; slot < kPvpPartySlots; slot++) {
            std::string name = std::format("Member {}", slot + 1);
            for (const PvpActorInfo& info : actors) {
                if (!info.enemy && info.slot == slot && info.character != 0) name = pvpCharacterName(info.character);
            }
            const std::string label = std::format("{} hostile##h{}", name, slot);
            bool hostile = pvpHostile(slot);
            if (ImGui::Checkbox(label.c_str(), &hostile)) setPvpHostile(slot, hostile);
        }
        if (ImGui::Button("Reload pvp-pad-sites.txt")) requestPvpSiteReload();
        ImGui::SameLine();
        ImGui::TextUnformatted(pvpSiteStatus().c_str());
        drawPartyList();
        if (!actors.empty()) drawPvpActorTable(actors);
    }
};

Tox2PvpBackend& pvpBackend() {
    static Tox2PvpBackend backend;
    return backend;
}

}  // namespace

void togglePvpMatch() {
    Tox2PvpBackend& backend = pvpBackend();
    if (backend.matchRunning()) {
        backend.endMatch();
        logInfo("PVP: F3, 1v1 match off");
    } else if (backend.inBattle()) {
        backend.startMatch();
        logInfo("PVP: F3, 1v1 match on");
    }
}

bool pvpInBattle() { return pvpBackend().inBattle(); }

namespace {
std::optional<std::vector<std::uint32_t>> g_party_before_trim;  // renderer's thread
}  // namespace

bool trimLocalVsParty() {
    const std::optional<std::vector<std::uint32_t>> list = readPartyList();
    if (!list || list->size() < 4) return false;
    g_party_before_trim = list;
    for (std::uint32_t position = 2; position < 4; ++position) {
        if (!writePartyMember(position, 0)) return false;
    }
    logInfo("LOCALVS: party positions 3 and 4 emptied for the battle");
    return true;
}

void restoreLocalVsParty() {
    if (!g_party_before_trim) return;
    const std::vector<std::uint32_t> list = *g_party_before_trim;
    g_party_before_trim.reset();
    for (std::uint32_t position = 2; position < 4 && position < list.size(); ++position) {
        writePartyMember(position, list[position]);
    }
    logInfo("LOCALVS: party positions 3 and 4 restored");
}

void startPvpMatch() {
    Tox2PvpBackend& backend = pvpBackend();
    if (backend.matchRunning() || !backend.inBattle()) return;
    backend.startMatch();
    // The arena's one enemy only holds the battle open: out of sight, and its start is player 2's.
    setPvpHideEnemies(true);
    requestPvpPlaceP2();
    logInfo("PVP: Local VS, 1v1 match on");
}

void endPvpMatch() {
    Tox2PvpBackend& backend = pvpBackend();
    if (!backend.matchRunning()) return;
    backend.endMatch();
    logInfo("PVP: Local VS, 1v1 match off");
}

bool takePvpHudWanted() { return g_hud_wanted.exchange(false); }

void drawOverlayWindow(OverlayState& state, const OverlaySources& sources) {
    // The font is sized for the monitor DPI when the overlay starts, so its size doubles as the scale.
    const float scale = ImGui::GetFontSize() / kBaseFontSize;
    ImGui::SetNextWindowPos(ImVec2(kWindowOffset * scale, kWindowOffset * scale), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(kMinWindowWidth * scale, 0.0f),
                                        ImVec2(kMaxWindowWidth * scale, FLT_MAX));

    // The sections open and close, so the size follows the content on every frame instead of only on the first;
    // otherwise a section opened later is clipped and wide labels are cut off.
    if (ImGui::Begin("tox2", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::SetNextItemOpen(true, ImGuiCond_FirstUseEver);
        if (ImGui::CollapsingHeader("Stats")) drawStats(state);
        if (ImGui::CollapsingHeader("Settings")) drawSettings(state, sources);
        if (ImGui::CollapsingHeader("Capture")) drawCapture(state, sources);
        if (ImGui::CollapsingHeader("RSX unimplemented")) drawUnimplemented(state, sources);
    }
    ImGui::End();
}

// Vanilla's F2 window: items and the party, nothing of the PvP mod, in the Versus menu's look.
void drawTrainerWindow() {
    const float scale = ImGui::GetFontSize() / kBaseFontSize;
    const float x = (kWindowOffset + kMaxWindowWidth + kWindowOffset) * scale;
    pvp::drawThemedWindow("Tales of Xillia 2 Vanilla", "XILLIA 2", "-  VANILLA  -", pvp::Theme{}, scale, x,
                          kWindowOffset * scale, [](const pvp::Theme& theme) {
                              ImGui::SeparatorText("Items");
                              static int items_given = -1;
                              pvp::rowLabel("All Items");
                              if (pvp::choice(theme, "GIVE##allitems", items_given >= 0)) {
                                  items_given = giveAllItems();
                              }
                              if (items_given >= 0) {
                                  ImGui::SameLine();
                                  ImGui::TextDisabled("given; save in the game to keep them");
                              }
                              pvp::rowLabel("All Gear");
                              if (pvp::toggle(theme, "allgear", allGearGiven())) {
                                  if (allGearGiven()) {
                                      removeAllGear();
                                  } else {
                                      giveAllGear();
                                  }
                              }
                              ImGui::SameLine();
                              ImGui::TextDisabled("every weapon, armor and accessory");
                              ImGui::SeparatorText("Party");
                              drawPartyRows();
                          });
}

void drawPvpWindow() {
    Tox2PvpBackend& backend = pvpBackend();
    const float scale = ImGui::GetFontSize() / kBaseFontSize;
    // Opens to the right of where the F1 window opens, so both can be up at once.
    pvp::drawWindow(backend, scale, (kWindowOffset + kMaxWindowWidth + kWindowOffset) * scale, kWindowOffset * scale);
}

namespace {

ImVec4 rgb(int hex, float alpha = 1.0f) {
    return ImVec4(static_cast<float>((hex >> 16) & 0xff) / 255.0f, static_cast<float>((hex >> 8) & 0xff) / 255.0f,
                  static_cast<float>(hex & 0xff) / 255.0f, alpha);
}

// Raven's status panel mockup (tox2-versus-hud-mockup.html): violet gradient, gold frame, gold labels.
// The HUD's text size against the overlay font: it is read from across the room during a fight.
constexpr float kHudScale = 1.5f;
constexpr int kHudTop = 0x251244;
constexpr int kHudBottom = 0x130826;
constexpr int kHudBorder = 0xf0b429;
constexpr int kHudGold = 0xffd94d;
constexpr int kHudPink = 0xe75480;
constexpr int kHudMuted = 0xd4c8ee;  // lighter than the mockup's, for game backgrounds
constexpr int kHudParty = 0x7fb2ff;
constexpr int kHudHostile = 0xff7fa5;
constexpr int kHudKo = 0xff5d5d;
constexpr int kHudPipOff = 0x5a4a85;

// Moves the next item so it ends at the right edge of the window's content.
void alignRight(float width) { ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - width); }

// A thin gold line across the window, as the mockup's section borders.
void hudRule() {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    ImGui::GetWindowDrawList()->AddLine(at, ImVec2(right, at.y), ImGui::GetColorU32(rgb(kHudBorder, 0.45f)));
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetStyle().ItemSpacing.y));
}

// Small outlined tag ("PARTY", "HOSTILE").
void hudBadge(const char* text, const ImVec4& color) {
    ImGui::SetWindowFontScale(0.75f * kHudScale);
    const ImVec2 size = ImGui::CalcTextSize(text);
    const ImVec2 pad(ImGui::GetFontSize() * 0.35f, 0.0f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float lift = (ImGui::GetTextLineHeight() / 0.75f - size.y) * 0.5f;  // centred on the full-size line
    const ImVec2 from(at.x, at.y + lift);
    const ImVec2 to(at.x + size.x + pad.x * 2.0f, at.y + lift + size.y);
    ImGui::GetWindowDrawList()->AddRect(from, to, ImGui::GetColorU32(color), 3.0f);
    ImGui::GetWindowDrawList()->AddText(ImVec2(from.x + pad.x, from.y), ImGui::GetColorU32(color), text);
    ImGui::SetWindowFontScale(1.0f * kHudScale);
    ImGui::Dummy(ImVec2(to.x - from.x, ImGui::GetTextLineHeight()));
}

// Round pips, `won` of `count` filled.
void hudPips(std::uint32_t won, std::uint32_t count, const ImVec4& on) {
    const float r = ImGui::GetFontSize() * 0.22f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float y = at.y + ImGui::GetTextLineHeight() * 0.5f;
    for (std::uint32_t i = 0; i < count; i++) {
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + r + static_cast<float>(i) * r * 2.6f, y), r,
                                                    ImGui::GetColorU32(i < won ? on : rgb(kHudPipOff)));
    }
    ImGui::Dummy(ImVec2(r * 2.6f * static_cast<float>(count), ImGui::GetTextLineHeight()));
}

}  // namespace

void drawPvpHud(const OverlayState& state) {
    const float scale = ImGui::GetFontSize() / kBaseFontSize;
    const float width = ImGui::GetFontSize() * kHudScale * 24.0f;
    ImGui::SetNextWindowPos(ImVec2(kWindowOffset * scale, kWindowOffset * scale), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.0f);  // the gradient below is the background
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 12.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 6.0f * scale));
    ImGui::PushStyleColor(ImGuiCol_Border, rgb(kHudBorder));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("PvP HUD", nullptr, kFlags)) {
        // Vertical gradient with rounded ends: solid rounded caps, the gradient between them.
        {
            ImDrawList* draw = ImGui::GetWindowDrawList();
            const ImVec2 from = ImGui::GetWindowPos();
            const ImVec2 to(from.x + ImGui::GetWindowSize().x, from.y + ImGui::GetWindowSize().y);
            const float r = 10.0f * scale;
            const ImU32 top = ImGui::GetColorU32(rgb(kHudTop, 0.92f));
            const ImU32 bottom = ImGui::GetColorU32(rgb(kHudBottom, 0.92f));
            draw->AddRectFilled(from, ImVec2(to.x, from.y + r), top, r, ImDrawFlags_RoundCornersTop);
            draw->AddRectFilledMultiColor(ImVec2(from.x, from.y + r), ImVec2(to.x, to.y - r), top, top, bottom, bottom);
            draw->AddRectFilled(ImVec2(from.x, to.y - r), to, bottom, r, ImDrawFlags_RoundCornersBottom);
        }
        ImGui::SetWindowFontScale(kHudScale);
        Tox2PvpBackend& backend = pvpBackend();
        const bool in_battle = backend.inBattle();
        const bool running = backend.matchRunning();

        // Title line: XILLIA 2 - VERSUS - on the left, match state and FPS on the right.
        ImGui::TextColored(rgb(kHudGold), "XILLIA 2");
        ImGui::SameLine();
        ImGui::SetWindowFontScale(0.8f * kHudScale);
        ImGui::TextColored(rgb(kHudPink), "- VERSUS -");
        const std::string status = std::format("{}  |  FPS {:.1f}",
                                               running     ? "1v1 - FIGHTING"
                                               : in_battle ? "1v1 - READY (F3)"
                                                           : "NO BATTLE",
                                               state.frames.flipsPerSecond(FrameStatsHistory::Clock::now()));
        alignRight(ImGui::CalcTextSize(status.c_str()).x);
        ImGui::TextColored(rgb(kHudMuted), "%s", status.c_str());
        ImGui::SetWindowFontScale(1.0f * kHudScale);
        hudRule();

        // The two players: name, side, and HP or KO on the right.
        const std::vector<PvpActorInfo> actors = pvpSnapshot();
        for (int player = 0; player < 2 && in_battle; player++) {
            const std::uint32_t slot = backend.playerSlot(player);
            const auto found = std::find_if(actors.begin(), actors.end(), [slot](const PvpActorInfo& info) {
                return !info.enemy && info.slot == slot;
            });
            if (found == actors.end()) continue;
            std::string name =
                    found->character != 0 ? pvpCharacterName(found->character) : std::format("Member {}", slot + 1);
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
            const bool hostile = pvpHostile(slot);
            ImGui::TextColored(rgb(kHudGold), "P%d", player + 1);
            ImGui::SameLine();
            ImGui::TextUnformatted(name.c_str());
            ImGui::SameLine();
            hudBadge(hostile ? "HOSTILE" : "PARTY", rgb(hostile ? kHudHostile : kHudParty));
            const std::string hp = found->hp == 0 ? std::string("KO") : std::format("{} HP", found->hp);
            alignRight(ImGui::CalcTextSize(hp.c_str()).x);
            ImGui::TextColored(found->hp == 0 ? rgb(kHudKo) : rgb(hostile ? kHudHostile : kHudParty), "%s", hp.c_str());
        }

        // Rounds: best of N on the left, pips and score on the right.
        if (pvpRounds()) {
            hudRule();
            const std::uint32_t to_win = pvpRoundsToWin();
            ImGui::SetWindowFontScale(0.85f * kHudScale);
            ImGui::TextColored(rgb(kHudMuted), "ROUNDS");
            const pvp::Theme round_theme = backend.theme();
            for (const std::uint32_t best : {3u, 5u}) {
                ImGui::SameLine();
                const std::string label = std::format("Bo{}##hudbest", best);
                if (pvp::choice(round_theme, label.c_str(), to_win == best / 2u + 1u))
                    setPvpRoundsToWin(best / 2u + 1u);
            }
            // Reset starts the next set: the score goes to 0, knocked-out members are revived and both refilled.
            ImGui::SameLine();
            if (ImGui::SmallButton("Reset##hudscore")) {
                resetPvpScore();
                requestPvpRoundReset();
            }
            const std::string score = pvpScore(0) >= to_win   ? std::string("P1 WINS")
                                      : pvpScore(1) >= to_win ? std::string("P2 WINS")
                                                              : std::format("{} - {}", pvpScore(0), pvpScore(1));
            const float pips = ImGui::GetFontSize() * 0.22f * 2.6f * static_cast<float>(to_win);
            const ImGuiStyle& style = ImGui::GetStyle();
            const float right = ImGui::CalcTextSize("P1").x + pips + ImGui::CalcTextSize(score.c_str()).x + pips +
                                ImGui::CalcTextSize("P2").x + style.ItemSpacing.x * 4.0f;
            alignRight(right);
            ImGui::TextUnformatted("P1");
            ImGui::SameLine();
            hudPips(pvpScore(0), to_win, rgb(kHudGold));
            ImGui::SameLine();
            ImGui::TextColored(rgb(kHudGold), "%s", score.c_str());
            ImGui::SameLine();
            hudPips(pvpScore(1), to_win, rgb(kHudGold));
            ImGui::SameLine();
            ImGui::TextUnformatted("P2");
            ImGui::SetWindowFontScale(1.0f * kHudScale);
        }

        // The match settings live here and not in the F2 window; small buttons, so the panel stays a HUD.
        hudRule();
        const pvp::Theme theme = backend.theme();
        ImGui::SetWindowFontScale(0.85f * kHudScale);
        ImGui::TextColored(rgb(kHudMuted), "EVEN STATS");
        ImGui::SameLine();
        if (pvp::choice(theme, pvpEvenStats() ? "On##hudstats" : "Off##hudstats", pvpEvenStats())) {
            setPvpEvenStats(!pvpEvenStats());
        }
        ImGui::TextColored(rgb(kHudMuted), "HP");
        for (const std::uint32_t preset : {0u, 1000u, 3000u, 5000u}) {
            char label[16];
            std::snprintf(label, sizeof(label), preset == 0 ? "Off##hudhp" : "%u##hudhp",
                          static_cast<unsigned>(preset));
            ImGui::SameLine();
            if (pvp::choice(theme, label, pvpHpLimit() == preset)) backend.setHpLimit(preset);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(pvpHpLimit() == 0);
        if (ImGui::SmallButton("Refill##hud")) backend.refillHp();
        ImGui::EndDisabled();
        ImGui::TextColored(rgb(kHudMuted), "DAMAGE");
        for (const std::uint32_t percent : {50u, 100u, 150u, 200u}) {
            ImGui::SameLine();
            const std::string label = std::format("{}%##huddamage", percent);
            if (pvp::choice(theme, label.c_str(), pvpDamagePercent() == percent)) setPvpDamagePercent(percent);
        }
        ImGui::TextColored(rgb(kHudMuted), "TP");
        ImGui::SameLine();
        if (pvp::choice(theme, pvpInfiniteTp() ? "Infinite##hudtp" : "Normal##hudtp", pvpInfiniteTp())) {
            setPvpInfiniteTp(!pvpInfiniteTp());
        }
        ImGui::SameLine();
        ImGui::TextColored(rgb(kHudMuted), "  BACK OFF");
        ImGui::SameLine();
        if (pvp::choice(theme, pvpBackOff() ? "On##hudbackoff" : "Off##hudbackoff", pvpBackOff())) {
            setPvpBackOff(!pvpBackOff());
        }
        ImGui::TextColored(rgb(kHudMuted), "AC");
        ImGui::SameLine();
        if (pvp::choice(theme, "Balance##hudac", pvpAcLimit())) setPvpAcLimit(true);
        ImGui::SameLine();
        if (pvp::choice(theme, "Chaos##hudac", !pvpAcLimit())) setPvpAcLimit(false);
        ImGui::SameLine();
        if (pvpAcLimit()) {
            ImGui::TextColored(rgb(kHudMuted), "max %u (Local VS %u, +%u per round lost), crits and dodges add",
                               static_cast<unsigned>(kPvpMaxAc), static_cast<unsigned>(kLocalVsStartAc),
                               static_cast<unsigned>(kLocalVsAcPerLostRound));
        } else {
            ImGui::TextColored(rgb(kHudMuted), "weapon AC, guard AC");
        }
        ImGui::SetWindowFontScale(1.0f * kHudScale);
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
}

namespace {

// The full HP each player's bar is drawn against: the highest HP seen this battle, since the match starts both
// players at full HP. The trail is the part of the bar lost a moment ago, shrinking after the hit (renderer's thread).
std::array<std::uint32_t, 2> g_bar_full{};
std::array<float, 2> g_bar_trail{};

}  // namespace

void resetVersusTopBar() {
    g_bar_full = {};
    g_bar_trail = {};
}

namespace {
std::uint64_t g_faces_texture = 0;
std::uint32_t g_faces_present = 0;
float g_atlas_height = static_cast<float>(kFaceHeight);
float g_atlas_width = static_cast<float>(kFaceAtlasWidth);  // widened when the HUD art is added
// The menu and ribbon text font (Cinzel), set once the overlay has its fonts; null: the overlay's own font.
ImFont* g_title_font = nullptr;

#include "overlay/versus_hud_art.inc"

// The match HUD pieces, in kHudPngs order (tools/hud/embed_hud_art.py). Sizes, 9-slice margins and fill directions
// are in assets/versus-hud/README.md.
enum class HudPiece : std::uint8_t {
    HpFrame,
    HpFill,
    HpFillLow,
    HpTrail,
    TpFrame,
    TpFill,
    AcGear,
    AcGearEmpty,
    PortraitFrame,
    DotWon,
    DotOpen,
    RoundDial,
    ControlChip,
    BannerRound1,  // .. BannerRound5
    BannerRound2,
    BannerRound3,
    BannerRound4,
    BannerRound5,
    BannerFinalRound,
    BannerFight,
    BannerKo,
    BannerP1Wins,
    BannerP2Wins,
    BannerLeaving,
    ForfeitBg,
    ForfeitFill,
    ForfeitFull,
    MenuFirst,  // MenuPiece order from here (overlay_panels.h)
    RoundRibbon = MenuFirst + 16,
    TrainingWindow,
    Count
};
struct HudRect {
    float x = 0, y = 0, w = 0, h = 0;  // pixels in the atlas
};
std::array<HudRect, static_cast<std::size_t>(HudPiece::Count)> g_hud_rects{};
bool g_hud_parsed = false;  // set by appendVersusHudArt, read once the texture is handed over
bool g_hud_art = false;     // the texture holds the pieces
}  // namespace

void setVersusFaces(std::uint64_t texture, std::uint32_t present, std::uint32_t height) {
    g_faces_texture = texture;
    g_faces_present = present;
    g_atlas_height = static_cast<float>(std::max(height, kFaceHeight));
    g_hud_art = texture != 0 && g_hud_parsed;
}

bool appendVersusHudArt(FaceAtlas& atlas) {
    static_assert(kHudPngs.size() == static_cast<std::size_t>(HudPiece::Count));
    std::vector<RgbaImage> images;
    for (std::size_t i = 0; i < kHudPngs.size(); ++i) {
        std::optional<RgbaImage> image = decodePngRgba8(kHudPngs[i], 2048);
        if (!image || image->width > atlas.width) {
            logWarn("tox2: versus HUD: piece {} could not be decoded, the HUD is drawn without the art", i);
            return false;
        }
        images.push_back(std::move(*image));
    }
    // The atlas is widened to two banners side by side (it stays below 4096 rows that way); the portraits keep
    // their place at its top left.
    constexpr std::uint32_t kArtAtlasWidth = 2440;
    if (atlas.width < kArtAtlasWidth) {
        std::vector<std::uint8_t> wide(std::size_t{kArtAtlasWidth} * atlas.height * 4, 0);
        for (std::uint32_t row = 0; row < atlas.height; ++row) {
            std::memcpy(wide.data() + std::size_t{row} * kArtAtlasWidth * 4,
                        atlas.rgba.data() + std::size_t{row} * atlas.width * 4, std::size_t{atlas.width} * 4);
        }
        atlas.rgba = std::move(wide);
        atlas.width = kArtAtlasWidth;
    }
    // Shelves under the portraits, 2 pixels apart so linear filtering does not bleed between pieces.
    constexpr std::uint32_t kPad = 2;
    std::uint32_t x = 0;
    std::uint32_t y = atlas.height + kPad;
    std::uint32_t shelf = 0;
    std::array<std::array<std::uint32_t, 2>, kHudPngs.size()> at{};
    for (std::size_t i = 0; i < images.size(); ++i) {
        if (x + images[i].width > atlas.width) {
            x = 0;
            y += shelf + kPad;
            shelf = 0;
        }
        at[i] = {x, y};
        x += images[i].width + kPad;
        shelf = std::max(shelf, images[i].height);
    }
    atlas.height = y + shelf;
    atlas.rgba.resize(std::size_t{atlas.width} * atlas.height * 4, 0);
    for (std::size_t i = 0; i < images.size(); ++i) {
        const RgbaImage& image = images[i];
        for (std::uint32_t row = 0; row < image.height; ++row) {
            std::memcpy(atlas.rgba.data() + ((std::size_t{at[i][1]} + row) * atlas.width + at[i][0]) * 4,
                        image.pixels.data() + std::size_t{row} * image.width * 4, std::size_t{image.width} * 4);
        }
        g_hud_rects[i] = HudRect{.x = static_cast<float>(at[i][0]),
                                 .y = static_cast<float>(at[i][1]),
                                 .w = static_cast<float>(image.width),
                                 .h = static_cast<float>(image.height)};
    }
    g_atlas_width = static_cast<float>(atlas.width);
    g_hud_parsed = true;
    return true;
}

bool menuArtLoaded() { return g_hud_art; }

void setVersusTitleFont(ImFont* font) { g_title_font = font; }

bool drawDuelWindowFrame(ImDrawList* draw, ImVec2 min, ImVec2 max) {
    if (!pvpLocalVsDuel()) return false;  // the F3 trainer's window keeps its gradient
    // A dark fill first: the frame's middle is see-through in places.
    draw->AddRectFilled(min, max, IM_COL32(0x16, 0x0b, 0x2a, 0xf0), 6.0f);
    return drawMenuPiece(draw, MenuPiece::TrainingWindow, min, max, 1.0f);
}

bool drawMenuPiece(ImDrawList* draw, MenuPiece piece, ImVec2 min, ImVec2 max, float scale) {
    if (!g_hud_art) return false;
    // Per piece: the glow margin around the visible panel and the 9-slice edge (0: drawn whole), in texture pixels.
    struct Slice {
        float glow;
        float edge;
        float top = 0;  // a taller top edge (a header band); 0: the same as `edge`
    };
    constexpr std::array<Slice, 18> kSlices = {{
            {0, 28},      // CardNormal
            {22, 50},     // CardSelected
            {0, 28},      // CardReady
            {0, 20},      // RowNormal
            {16, 36},     // RowHighlight
            {16, 0},      // BadgeReady
            {0, 18},      // ArteRowNormal
            {16, 34},     // ArteRowHighlight
            {0, 16},      // TabNormal
            {0, 16},      // TabActive
            {0, 0},       // DirNeutral
            {0, 0},       // DirUp
            {0, 0},       // DirSide
            {0, 0},       // DirDown
            {0, 40},      // MenuPanel
            {14, 0},      // MenuTitle
            {0, 0},       // RoundRibbonSlot
            {6, 28, 64},  // TrainingWindow
    }};
    const auto index = static_cast<std::size_t>(piece);
    const Slice slice = kSlices[index];
    const HudRect& r = g_hud_rects[static_cast<std::size_t>(HudPiece::MenuFirst) + index];
    const float glow = slice.glow * scale;
    const ImVec2 a(min.x - glow, min.y - glow);
    const ImVec2 b(max.x + glow, max.y + glow);
    const auto texture = static_cast<ImTextureID>(g_faces_texture);
    const auto uv = [&](float x, float y) { return ImVec2((r.x + x) / g_atlas_width, (r.y + y) / g_atlas_height); };
    if (slice.edge <= 0.0f) {
        draw->AddImage(texture, a, b, uv(0, 0), uv(r.w, r.h));
        return true;
    }
    // Nine parts: corners at their size, edges and middle stretched.
    const float top_edge = slice.top > 0.0f ? slice.top : slice.edge;
    const float e = std::min({slice.edge * scale, (b.x - a.x) * 0.5f, (b.y - a.y) * 0.5f});
    const float et = std::min(top_edge * scale, (b.y - a.y) - e);
    const std::array<float, 4> xs = {a.x, a.x + e, b.x - e, b.x};
    const std::array<float, 4> ys = {a.y, a.y + et, b.y - e, b.y};
    const std::array<float, 4> us = {0.0f, slice.edge, r.w - slice.edge, r.w};
    const std::array<float, 4> vs = {0.0f, top_edge, r.h - slice.edge, r.h};
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t col = 0; col < 3; ++col) {
            draw->AddImage(texture, ImVec2(xs[col], ys[row]), ImVec2(xs[col + 1], ys[row + 1]), uv(us[col], vs[row]),
                           uv(us[col + 1], vs[row + 1]));
        }
    }
    return true;
}

bool versusFaceLoaded(std::uint32_t character) {
    return g_faces_texture != 0 && character >= 1 && character <= 10 &&
           (g_faces_present & (1u << (character - 1))) != 0;
}

bool drawFaceDisc(ImDrawList* draw, ImVec2 centre, float radius, std::uint32_t character, bool mirrored) {
    if (!versusFaceLoaded(character)) return false;
    // The atlas holds portraits 00..09 side by side (portrait = character - 1), each 152x104. The circle shows a
    // 100x100 square around the face; the face's horizontal centre in each picture, measured from the art.
    constexpr std::array<float, 10> kFaceCentreX = {88, 70, 78, 72, 74, 64, 82, 70, 70, 78};
    constexpr float kWidth = 152.0f;
    constexpr float kSide = 100.0f;
    const std::uint32_t face = character - 1;
    const float left = std::clamp(kFaceCentreX[face] - kSide * 0.5f, 0.0f, kWidth - kSide);
    const float u0 = (static_cast<float>(face) * kWidth + left) / g_atlas_width;
    const float u1 = (static_cast<float>(face) * kWidth + left + kSide) / g_atlas_width;
    const float v1 = kSide / g_atlas_height;
    const ImVec2 uv0(mirrored ? u1 : u0, 0.0f);
    const ImVec2 uv1(mirrored ? u0 : u1, v1);
    draw->AddImageRounded(static_cast<ImTextureID>(g_faces_texture), ImVec2(centre.x - radius, centre.y - radius),
                          ImVec2(centre.x + radius, centre.y + radius), uv0, uv1, IM_COL32_WHITE, radius);
    return true;
}

namespace {

// A cogwheel: `teeth` square teeth `depth` deep on a disc of radius `r`, as the clockwork HUD concept draws them.
void drawGear(ImDrawList* draw, ImVec2 centre, float r, int teeth, float depth, ImU32 fill, ImU32 edge, float turn) {
    const int points = teeth * 4;
    std::vector<ImVec2> outline;
    outline.reserve(static_cast<std::size_t>(points));
    for (int i = 0; i < points; ++i) {
        const float a = turn + 6.2831853f * static_cast<float>(i) / static_cast<float>(points);
        const float rr = (i % 4) < 2 ? r : r - depth;
        outline.emplace_back(centre.x + rr * std::cos(a), centre.y + rr * std::sin(a));
    }
    draw->AddConcavePolyFilled(outline.data(), points, fill);
    draw->AddPolyline(outline.data(), points, edge, ImDrawFlags_Closed, 1.5f);
}

}  // namespace

namespace {

// A HUD piece with its top-left at design point (x, y) of a 1920x1080 screen, x measured from the player's own side
// (`left`: P1); P2's pieces are mirrored. Only the part from the piece's left edge to `frac` of its width is drawn,
// which is how the fills show HP and TP (their full end is the left edge, README).
void hudPiece(ImDrawList* draw, HudPiece piece, float x, float y, float frac, bool left, float u, float width,
              ImU32 tint = IM_COL32_WHITE) {
    const HudRect& r = g_hud_rects[static_cast<std::size_t>(piece)];
    const float shown = r.w * std::clamp(frac, 0.0f, 1.0f);
    if (shown <= 0.0f) return;
    const float atlas_w = g_atlas_width;
    const float ua = r.x / atlas_w;
    const float ub = (r.x + shown) / atlas_w;
    const float v0 = r.y / g_atlas_height;
    const float v1 = (r.y + r.h) / g_atlas_height;
    const float x0 = left ? x * u : width - (x + shown) * u;
    const ImVec2 p0(x0, y * u);
    const ImVec2 p1(x0 + shown * u, (y + r.h) * u);
    const auto texture = static_cast<ImTextureID>(g_faces_texture);
    if (left) {
        draw->AddImage(texture, p0, p1, ImVec2(ua, v0), ImVec2(ub, v1), tint);
    } else {
        draw->AddImage(texture, p0, p1, ImVec2(ub, v0), ImVec2(ua, v1), tint);
    }
}

// The round ribbon at 70 % of its size, centred under the round dial, with `text` on it (pink for FIGHT! and K.O.,
// gold otherwise).
void drawRoundRibbon(ImDrawList* draw, const char* text, bool pink, ImVec2 display) {
    constexpr float kScale = 0.7f;
    constexpr float kTop = 240.0f;  // design units, under the win markers
    const float u = display.y / 1080.0f;
    const HudRect& r = g_hud_rects[static_cast<std::size_t>(HudPiece::RoundRibbon)];
    const float w = r.w * kScale * u;
    const float h = r.h * kScale * u;
    const ImVec2 p0((display.x - w) * 0.5f, kTop * u);
    const ImVec2 p1(p0.x + w, p0.y + h);
    draw->AddImage(static_cast<ImTextureID>(g_faces_texture), p0, p1, ImVec2(r.x / g_atlas_width, r.y / g_atlas_height),
                   ImVec2((r.x + r.w) / g_atlas_width, (r.y + r.h) / g_atlas_height));
    ImFont* face = g_title_font != nullptr ? g_title_font : ImGui::GetFont();
    const float size = 52.0f * u;
    const ImVec2 extent = face->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    const ImVec2 at((display.x - extent.x) * 0.5f, p0.y + (h - extent.y) * 0.5f);
    const float outline = 2.0f * u;
    const ImU32 dark = IM_COL32(0, 0, 0, 220);
    for (const ImVec2 offset :
         {ImVec2(-outline, 0.0f), ImVec2(outline, 0.0f), ImVec2(0.0f, -outline), ImVec2(0.0f, outline)}) {
        draw->AddText(face, size, ImVec2(at.x + offset.x, at.y + offset.y), dark, text);
    }
    draw->AddText(face, size, at, pink ? IM_COL32(0xff, 0x4f, 0x9a, 0xff) : IM_COL32(0xf6, 0xd6, 0x82, 0xff), text);
}

// A banner piece centred across the screen, its top at design y `top`, at `scale` of its size.
void hudBanner(ImDrawList* draw, HudPiece piece, float top, float scale, float u, float width) {
    const HudRect& r = g_hud_rects[static_cast<std::size_t>(piece)];
    const float atlas_w = g_atlas_width;
    const float w = r.w * scale * u;
    const ImVec2 p0((width - w) * 0.5f, top * u);
    const ImVec2 p1(p0.x + w, p0.y + r.h * scale * u);
    draw->AddImage(static_cast<ImTextureID>(g_faces_texture), p0, p1, ImVec2(r.x / atlas_w, r.y / g_atlas_height),
                   ImVec2((r.x + r.w) / atlas_w, (r.y + r.h) / g_atlas_height));
}

// That portrait as a square from `min` to `max`, mirrored when asked. False when it is not loaded.
bool drawFaceSquare(ImDrawList* draw, ImVec2 min, ImVec2 max, std::uint32_t character, bool mirrored) {
    if (!versusFaceLoaded(character)) return false;
    constexpr std::array<float, 10> kFaceCentreX = {88, 70, 78, 72, 74, 64, 82, 70, 70, 78};
    constexpr float kWidth = 152.0f;
    constexpr float kSide = 100.0f;
    const std::uint32_t face = character - 1;
    const float left = std::clamp(kFaceCentreX[face] - kSide * 0.5f, 0.0f, kWidth - kSide);
    const float u0 = (static_cast<float>(face) * kWidth + left) / g_atlas_width;
    const float u1 = (static_cast<float>(face) * kWidth + left + kSide) / g_atlas_width;
    const float v1 = kSide / g_atlas_height;
    draw->AddImage(static_cast<ImTextureID>(g_faces_texture), min, max, ImVec2(mirrored ? u1 : u0, 0.0f),
                   ImVec2(mirrored ? u0 : u1, v1));
    return true;
}

// The match HUD drawn from the art pieces (assets/versus-hud): portrait frame, HP bar with its damage trail, TP bar,
// AC gear, round dots and dial, control mode chip. Layout from the pack's 1920x1080 preview.
void drawVersusTopBarArt(bool declined) {
    constexpr int kGold = 0xd8b254;
    constexpr int kGoldBright = 0xf6d682;
    constexpr int kWhite = 0xf2f2f6;
    constexpr int kPink = 0xff0c69;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(display);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("Versus top bar", nullptr, kFlags)) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        ImFont* font = ImGui::GetFont();
        Tox2PvpBackend& backend = pvpBackend();
        const std::vector<PvpActorInfo> actors = pvpSnapshot();
        const float u = display.y / 1080.0f;
        const float delta = ImGui::GetIO().DeltaTime;
        const ImU32 shadow = ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.85f));
        // align: 0 starts the text at `at`, 0.5 centres it, 1 ends it there; `at.y` is the text's middle.
        auto text = [&](float size, ImVec2 at, ImU32 color, const std::string& s, float align) {
            const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str());
            const ImVec2 pos(at.x - extent.x * align, at.y - extent.y * 0.5f);
            draw->AddText(font, size, ImVec2(pos.x + 2.0f * u, pos.y + 2.0f * u), shadow, s.c_str());
            draw->AddText(font, size, pos, color, s.c_str());
        };
        for (int player = 0; player < 2; player++) {
            const std::uint32_t slot = backend.playerSlot(player);
            const auto found = std::find_if(actors.begin(), actors.end(), [slot](const PvpActorInfo& info) {
                return !info.enemy && info.slot == slot;
            });
            const bool known = found != actors.end();
            const std::uint32_t hp = known ? found->hp : 0u;
            std::string name = known && found->character != 0 ? pvpCharacterName(found->character)
                                                              : std::format("P{}", player + 1);
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
            g_bar_full[player] = std::max(g_bar_full[player], hp);
            const float frac = std::clamp(static_cast<float>(hp) / static_cast<float>(std::max(g_bar_full[player], 1u)),
                                          0.0f, 1.0f);
            // The trail catches up with the bar half a bar per second after a hit; a refill takes it along at once.
            float& trail = g_bar_trail[player];
            trail = trail < frac ? frac : std::max(frac, trail - delta * 0.5f);
            const bool left = player == 0;
            auto sx = [&](float x) { return left ? x * u : display.x - x * u; };
            const float align_out = left ? 0.0f : 1.0f;  // text that starts at the player's own side
            const float align_in = left ? 1.0f : 0.0f;   // text that ends toward the middle

            // Portrait in its frame (interior 11..139 of the 150 canvas).
            hudPiece(draw, HudPiece::PortraitFrame, 36.0f, 36.0f, 1.0f, left, u, display.x);
            {
                const std::uint32_t character = known ? found->character : 0u;
                const ImVec2 a(sx(left ? 47.0f : 175.0f), 47.0f * u);
                const ImVec2 b(a.x + 128.0f * u, 175.0f * u);
                if (!drawFaceSquare(draw, a, b, character, !left)) {
                    text(34.0f * u, ImVec2((a.x + b.x) * 0.5f, 111.0f * u), ImGui::GetColorU32(rgb(kGold)),
                         std::format("P{}", player + 1), 0.5f);
                }
            }
            // HP: frame, then the damage trail, then the fill (pink when low).
            hudPiece(draw, HudPiece::HpFrame, 196.0f, 42.0f, 1.0f, left, u, display.x);
            hudPiece(draw, HudPiece::HpTrail, 196.0f, 42.0f, trail, left, u, display.x);
            hudPiece(draw, frac <= 0.25f ? HudPiece::HpFillLow : HudPiece::HpFill, 196.0f, 42.0f, frac, left, u,
                     display.x);
            // TP: frame and fill, the value at its outer end.
            const std::uint32_t tp = known ? found->tp : 0u;
            const std::uint32_t tp_full = known ? found->tp_full : 0u;
            const float tp_frac =
                    tp_full != 0u ? std::clamp(static_cast<float>(tp) / static_cast<float>(tp_full), 0.0f, 1.0f) : 0.0f;
            hudPiece(draw, HudPiece::TpFrame, 196.0f, 94.0f, 1.0f, left, u, display.x);
            hudPiece(draw, HudPiece::TpFill, 196.0f, 94.0f, tp_frac, left, u, display.x);
            text(16.0f * u, ImVec2(sx(212.0f), 109.0f * u), ImGui::GetColorU32(rgb(kWhite)), std::format("TP {}", tp),
                 align_out);
            // Name under the bars, HP at the bar's inner end.
            text(26.0f * u, ImVec2(sx(360.0f), 146.0f * u), ImGui::GetColorU32(rgb(kWhite)), name, align_out);
            const bool knocked_out = hp == 0 && known;
            text(20.0f * u, ImVec2(sx(800.0f), 146.0f * u),
                 ImGui::GetColorU32(knocked_out ? rgb(kPink) : rgb(kGoldBright)),
                 knocked_out ? std::string("KO") : std::format("{} HP", hp), align_in);
            // AC in the gear, centred at (110, 110) of the 220 canvas; the dim gear when it is spent.
            if (known) {
                hudPiece(draw, found->ac == 0 ? HudPiece::AcGearEmpty : HudPiece::AcGear, 124.0f, 116.0f, 1.0f, left, u,
                         display.x);
                const ImVec2 centre(sx(234.0f), 226.0f * u);
                text(15.0f * u, ImVec2(centre.x, centre.y - 26.0f * u), ImGui::GetColorU32(rgb(kGold)), "AC", 0.5f);
                text(44.0f * u, ImVec2(centre.x, centre.y + 8.0f * u),
                     ImGui::GetColorU32(found->ac == 0 ? rgb(0x8a8494) : rgb(kGoldBright)),
                     std::format("{}", found->ac), 0.5f);
            }
            // Control mode chip at the bottom corner: gold for 1.5 s after it changes. Only human players have one:
            // the CPU opponent's controller index is 3.
            if (known && found->pad <= 1u && found->control_mode >= 0) {
                static std::array<int, 2> shown_mode{-1, -1};
                static std::array<std::chrono::steady_clock::time_point, 2> changed_at{};
                const auto now = std::chrono::steady_clock::now();
                if (shown_mode[player] != found->control_mode) {
                    if (shown_mode[player] >= 0) changed_at[player] = now;  // the first value seen is not a change
                    shown_mode[player] = found->control_mode;
                }
                const char* label = found->control_mode == kControlAuto       ? "AUTO"
                                    : found->control_mode == kControlSemiAuto ? "SEMI-AUTO"
                                                                              : "MANUAL";
                const bool lit = now - changed_at[player] < std::chrono::milliseconds(1500);
                hudPiece(draw, HudPiece::ControlChip, 36.0f, 996.0f, 1.0f, left, u, display.x);
                text(20.0f * u, ImVec2(sx(186.0f), 1022.0f * u),
                     ImGui::GetColorU32(lit ? rgb(kGoldBright) : rgb(kWhite)), label, 0.5f);
            }
        }

        // The round dial between the bars, each player's round dots by their bar's inner end, the result under it.
        const float mid = display.x * 0.5f;
        hudPiece(draw, HudPiece::RoundDial, mid / u - 180.0f, 30.0f, 1.0f, true, u, display.x);
        constexpr std::array<const char*, 10> kRoman{"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X"};
        const std::uint32_t round = std::min<std::uint32_t>(pvpScore(0) + pvpScore(1), 9u);
        if (pvpTraining()) {  // no rounds in training: the dial names the mode
            text(24.0f * u, ImVec2(mid, 88.0f * u), ImGui::GetColorU32(rgb(kGold)), "TRAINING", 0.5f);
        } else {
            text(15.0f * u, ImVec2(mid, 70.0f * u), ImGui::GetColorU32(rgb(kGold)), "ROUND", 0.5f);
            text(34.0f * u, ImVec2(mid, 100.0f * u), ImGui::GetColorU32(rgb(kWhite)), kRoman[round], 0.5f);
        }
        if (pvpRounds() && !pvpTraining()) {  // training keeps no score
            const std::uint32_t to_win = pvpRoundsToWin();
            for (int player = 0; player < 2; player++) {
                for (std::uint32_t i = 0; i < to_win; i++) {
                    const float x = 744.0f - 58.0f * static_cast<float>(i);  // left edge of the 56 canvas
                    hudPiece(draw, i < pvpScore(player) ? HudPiece::DotWon : HudPiece::DotOpen, x, 166.0f, 1.0f,
                             player == 0, u, display.x);
                }
            }
            // The result on the round ribbon under the dial, LEAVING THE BATTLE under it.
            const bool p1 = pvpScore(0) >= to_win;
            if (p1 || pvpScore(1) >= to_win) {
                drawRoundRibbon(draw, p1 ? "P1 WINS" : "P2 WINS", false, display);
                if (declined) {
                    text(20.0f * u, ImVec2(mid, 380.0f * u), ImGui::GetColorU32(rgb(kWhite)), "LEAVING THE BATTLE",
                         0.5f);
                }
            }
        }
        // The forfeit hold (L3 + R3, 2 s) on the holder's side, above the control chip.
        for (std::uint32_t player = 0; player < 2; ++player) {
            const float hold = forfeitHold(player);
            if (hold <= 0.0f) continue;
            const bool left = player == 0;
            constexpr float kBarY = 900.0f;
            hudPiece(draw, HudPiece::ForfeitBg, 36.0f, kBarY, 1.0f, left, u, display.x);
            if (hold >= 1.0f) {
                hudPiece(draw, HudPiece::ForfeitFull, 22.0f, kBarY - 14.0f, 1.0f, left, u, display.x);
            } else {
                hudPiece(draw, HudPiece::ForfeitFill, 36.0f, kBarY, hold, left, u, display.x);
            }
            text(18.0f * u, ImVec2(left ? 46.0f * u : display.x - 46.0f * u, (kBarY - 18.0f) * u),
                 ImGui::GetColorU32(rgb(kWhite)), "HOLD L3 + R3 TO FORFEIT", left ? 0.0f : 1.0f);
        }
    }
    ImGui::End();
}

}  // namespace

void drawVersusTopBar(bool declined) {
    if (g_hud_art) {
        drawVersusTopBarArt(declined);
        return;
    }
    // Clockwork style (versus-hud-concept-clockwork): gear-framed medallions in the top corners, segmented silver
    // bars angled toward a round emblem in the middle, TP gauges at the bottom corners. Sizes are in the concept's
    // units, a 1600x900 screen; x is measured from the player's own side.
    constexpr int kGold = 0xd4af37;
    constexpr int kBronze = 0x3b2a1a;
    constexpr int kBronzeEdge = 0xb08d57;
    constexpr int kGunmetal = 0x2a2d33;
    constexpr int kGunmetalEdge = 0x6b7280;
    constexpr int kCyan = 0x22d3ee;
    constexpr int kCyanText = 0x67e8f9;
    constexpr int kSilverTop = 0xe5e7eb;
    constexpr int kSilverBottom = 0x6b7280;
    constexpr int kEmpty = 0x1a1a1f;
    constexpr int kViolet = 0xa855f7;
    constexpr int kBlue = 0x38bdf8;
    constexpr int kText = 0xe5e7eb;
    constexpr int kDisc = 0x0b0b10;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(display);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("Versus top bar", nullptr, kFlags)) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        ImFont* face = ImGui::GetFont();
        Tox2PvpBackend& backend = pvpBackend();
        const std::vector<PvpActorInfo> actors = pvpSnapshot();
        const float u = display.y / 900.0f;
        const float delta = ImGui::GetIO().DeltaTime;
        const ImU32 shadow = ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.85f));
        // align: 0 starts the text at `at`, 0.5 centres it, 1 ends it there; `at.y` is the text's middle.
        auto text = [&](float size, ImVec2 at, ImU32 color, const std::string& s, float align) {
            const ImVec2 extent = face->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str());
            const ImVec2 pos(at.x - extent.x * align, at.y - extent.y * 0.5f);
            draw->AddText(face, size, ImVec2(pos.x + 2.0f * u, pos.y + 2.0f * u), shadow, s.c_str());
            draw->AddText(face, size, pos, color, s.c_str());
        };
        // Rift cracks: short zig-zag lines from fixed seeds, so they stay the same every frame.
        auto crack = [&](ImVec2 at, std::uint32_t seed, float scale) {
            for (std::uint32_t branch = 0; branch < 3; ++branch) {
                std::uint32_t state = seed * 2654435761u + branch * 40503u;
                auto next = [&state]() {
                    state = state * 1664525u + 1013904223u;
                    return static_cast<float>(state >> 8) / 16777216.0f;
                };
                ImVec2 p = at;
                float angle = next() * 6.2831853f;
                std::array<ImVec2, 6> line{};
                line[0] = p;
                for (std::size_t k = 1; k < line.size(); ++k) {
                    angle += (next() - 0.5f) * 1.2f;
                    const float step = (10.0f + next() * 16.0f) * scale * u;
                    p = ImVec2(p.x + step * std::cos(angle), p.y + step * std::sin(angle));
                    line[k] = p;
                }
                draw->AddPolyline(line.data(), static_cast<int>(line.size()),
                                  ImGui::GetColorU32(rgb(branch % 2 == 0 ? kViolet : kBlue, 0.85f)), 0, 2.0f * u);
            }
        };

        for (int player = 0; player < 2; player++) {
            const std::uint32_t slot = backend.playerSlot(player);
            const auto found = std::find_if(actors.begin(), actors.end(), [slot](const PvpActorInfo& info) {
                return !info.enemy && info.slot == slot;
            });
            std::uint32_t hp = 0;
            std::string name = std::format("P{}", player + 1);
            if (found != actors.end()) {
                hp = found->hp;
                if (found->character != 0) name = pvpCharacterName(found->character);
            }
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
            g_bar_full[player] = std::max(g_bar_full[player], hp);
            const float full = static_cast<float>(std::max(g_bar_full[player], 1u));
            const float frac = std::clamp(static_cast<float>(hp) / full, 0.0f, 1.0f);
            // The trail catches up with the bar half a bar per second after a hit; a refill takes it along at once.
            float& trail = g_bar_trail[player];
            trail = trail < frac ? frac : std::max(frac, trail - delta * 0.5f);

            const bool left = player == 0;
            const float dir = left ? 1.0f : -1.0f;  // from the outer edge toward the middle
            auto sx = [&](float x) { return left ? x * u : display.x - x * u; };

            // Segmented life bar: 12 segments rising a little toward the middle, full from the outer end, so it
            // drains toward the middle.
            constexpr int kSegments = 12;
            const float bar_top = 58.0f * u;
            const float bar_h = 34.0f * u;
            const float slant = 18.0f * u;
            constexpr float kOuter = 230.0f;
            constexpr float kInner = 700.0f;
            // The bar between t_from and t_to (0 the outer end, 1 the inner end), in two halves: the silver's light
            // top and dark bottom.
            auto bar_part = [&](float t_from, float t_to, ImU32 top_color, ImU32 bottom_color) {
                const float ax = sx(kOuter + (kInner - kOuter) * t_from);
                const float bx = sx(kOuter + (kInner - kOuter) * t_to);
                const float ay = bar_top - 8.0f * u * t_from;
                const float by = bar_top - 8.0f * u * t_to;
                const float lean = -dir * slant;  // the bottom edge leans outward
                const ImVec2 a0(ax, ay);
                const ImVec2 b0(bx, by);
                const ImVec2 a1(ax + lean * 0.5f, ay + bar_h * 0.5f);
                const ImVec2 b1(bx + lean * 0.5f, by + bar_h * 0.5f);
                const ImVec2 a2(ax + lean, ay + bar_h);
                const ImVec2 b2(bx + lean, by + bar_h);
                draw->AddQuadFilled(a0, b0, b1, a1, top_color);
                draw->AddQuadFilled(a1, b1, b2, a2, bottom_color);
            };
            const bool low = frac <= 0.25f;
            const ImU32 fill_top = ImGui::GetColorU32(low ? rgb(0xf9a8d4) : rgb(kSilverTop));
            const ImU32 fill_bottom = ImGui::GetColorU32(low ? rgb(0xbe185d) : rgb(kSilverBottom));
            const ImU32 trail_color = ImGui::GetColorU32(rgb(0xff5d5d, 0.9f));
            const ImU32 empty = ImGui::GetColorU32(rgb(kEmpty, 0.92f));
            constexpr float kGap = 0.006f;  // between segments, in bar lengths
            for (int i = 0; i < kSegments; ++i) {
                const float t0 = static_cast<float>(i) / kSegments;
                const float t1 = static_cast<float>(i + 1) / kSegments - kGap;
                bar_part(t0, t1, empty, empty);
                const float fill_to = std::clamp(frac, t0, t1);
                if (fill_to > t0) bar_part(t0, fill_to, fill_top, fill_bottom);
                const float trail_to = std::clamp(trail, t0, t1);
                if (trail_to > fill_to) bar_part(fill_to, trail_to, trail_color, trail_color);
            }
            {
                const float lean = -dir * slant;
                draw->AddQuad(ImVec2(sx(kOuter - 4.0f), bar_top - 5.0f * u),
                              ImVec2(sx(kInner + 4.0f), bar_top - 13.0f * u),
                              ImVec2(sx(kInner + 4.0f) + lean, bar_top + bar_h - 3.0f * u),
                              ImVec2(sx(kOuter - 4.0f) + lean, bar_top + bar_h + 5.0f * u),
                              ImGui::GetColorU32(rgb(0x9ca3af, 0.6f)), 2.0f * u);
            }

            // Medallion in the corner: a bronze gear, a gunmetal gear below it, an obsidian disc with a gold rim.
            const ImVec2 medal(sx(120.0f), 100.0f * u);
            const ImVec2 small_gear(sx(190.0f), 178.0f * u);
            crack(ImVec2(sx(150.0f), 190.0f * u), static_cast<std::uint32_t>(player) + 1u, 1.0f);
            drawGear(draw, small_gear, 38.0f * u, 12, 7.0f * u, ImGui::GetColorU32(rgb(kGunmetal)),
                     ImGui::GetColorU32(rgb(kGunmetalEdge)), 0.3f);
            draw->AddCircleFilled(small_gear, 15.0f * u, ImGui::GetColorU32(rgb(0x050505)));
            drawGear(draw, medal, 92.0f * u, 18, 10.0f * u, ImGui::GetColorU32(rgb(kBronze)),
                     ImGui::GetColorU32(rgb(kBronzeEdge)), 0.1f);
            draw->AddCircleFilled(medal, 70.0f * u, ImGui::GetColorU32(rgb(kDisc)));
            draw->AddCircle(medal, 70.0f * u, ImGui::GetColorU32(rgb(kGold)), 0, 4.0f * u);
            // The character's portrait from the player's own game files; the player tag when it is missing. P2's
            // portrait is mirrored so the two look at each other.
            {
                const std::uint32_t character = found != actors.end() ? found->character : 0u;
                if (!drawFaceDisc(draw, medal, 60.0f * u, character, !left)) {
                    text(34.0f * u, medal, ImGui::GetColorU32(rgb(0x9ca3af)), std::format("P{}", player + 1), 0.5f);
                }
                draw->AddCircle(medal, 62.0f * u, ImGui::GetColorU32(rgb(kCyan, 0.6f)), 0, 1.5f * u);
            }

            // Name, and HP at the bar's inner end, under the bar.
            const float line_y = 120.0f * u;
            text(26.0f * u, ImVec2(sx(225.0f), line_y), ImGui::GetColorU32(rgb(kText)), name, left ? 0.0f : 1.0f);
            const bool knocked_out = hp == 0 && found != actors.end();
            text(20.0f * u, ImVec2(sx(kInner) - dir * 24.0f * u, line_y),
                 ImGui::GetColorU32(knocked_out ? rgb(0xff5d5d) : rgb(0xd1d5db)),
                 knocked_out ? std::string("KO") : std::format("{} HP", hp), left ? 1.0f : 0.0f);

            // TP gauge at the bottom corner: five iron segments lit cyan from the outer end.
            {
                const std::uint32_t tp = found != actors.end() ? found->tp : 0u;
                const std::uint32_t tp_full = found != actors.end() ? found->tp_full : 0u;
                const float tp_frac =
                        tp_full != 0u ? std::clamp(static_cast<float>(tp) / static_cast<float>(tp_full), 0.0f, 1.0f)
                                      : 0.0f;
                constexpr int kTpSegments = 5;
                constexpr float kSegmentLength = 560.0f / kTpSegments;
                const float y = 830.0f * u;
                const float lean = -dir * 12.0f * u;
                auto gauge_part = [&](float a, float b, ImU32 color) {
                    draw->AddQuadFilled(ImVec2(sx(a), y), ImVec2(sx(b), y), ImVec2(sx(b) + lean, y + 26.0f * u),
                                        ImVec2(sx(a) + lean, y + 26.0f * u), color);
                };
                for (int i = 0; i < kTpSegments; ++i) {
                    const float from = 60.0f + kSegmentLength * static_cast<float>(i);
                    const float to = from + kSegmentLength - 8.0f;
                    const float lit = std::clamp(tp_frac * kTpSegments - static_cast<float>(i), 0.0f, 1.0f);
                    gauge_part(from, to, ImGui::GetColorU32(rgb(0x141820, 0.92f)));
                    if (lit > 0.0f) gauge_part(from, from + (to - from) * lit, ImGui::GetColorU32(rgb(kCyan)));
                }
                text(18.0f * u, ImVec2(sx(60.0f), y - 18.0f * u), ImGui::GetColorU32(rgb(kCyanText)),
                     std::format("TP {}", tp), left ? 0.0f : 1.0f);
                // The control mode (Select double tap), above the gauge's middle: lit gold on a dark plate for 1.5 s
                // after it changes, dim cyan otherwise. Only human players have one: the CPU opponent's controller
                // index is 3.
                if (found != actors.end() && found->pad <= 1u && found->control_mode >= 0) {
                    static std::array<int, 2> shown_mode{-1, -1};
                    static std::array<std::chrono::steady_clock::time_point, 2> changed_at{};
                    const auto now = std::chrono::steady_clock::now();
                    if (shown_mode[player] != found->control_mode) {
                        // The first value seen in a battle is not a change.
                        if (shown_mode[player] >= 0) changed_at[player] = now;
                        shown_mode[player] = found->control_mode;
                    }
                    const char* label = found->control_mode == kControlAuto       ? "AUTO"
                                        : found->control_mode == kControlSemiAuto ? "SEMI-AUTO"
                                                                                  : "MANUAL";
                    const bool lit = now - changed_at[player] < std::chrono::milliseconds(1500);
                    const ImVec2 at(sx(340.0f), y - 18.0f * u);
                    if (lit) {
                        const float size = 22.0f * u;
                        const ImVec2 extent = face->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
                        draw->AddRectFilled(
                                ImVec2(at.x - extent.x * 0.5f - 10.0f * u, at.y - extent.y * 0.5f - 3.0f * u),
                                ImVec2(at.x + extent.x * 0.5f + 10.0f * u, at.y + extent.y * 0.5f + 3.0f * u),
                                ImGui::GetColorU32(rgb(kDisc, 0.85f)), 6.0f * u);
                        text(size, at, ImGui::GetColorU32(rgb(kGold)), label, 0.5f);
                    } else {
                        text(16.0f * u, at, ImGui::GetColorU32(rgb(kCyanText, 0.75f)), label, 0.5f);
                    }
                }
                // AC in a medallion at the gauge's inner end; its gear teeth overlap the end of the last segment.
                if (found != actors.end()) {
                    const ImVec2 ac_medal(sx(652.0f), y + 13.0f * u);
                    drawGear(draw, ac_medal, 52.0f * u, 16, 8.0f * u, ImGui::GetColorU32(rgb(kBronze)),
                             ImGui::GetColorU32(rgb(kBronzeEdge)), 0.1f);
                    draw->AddCircleFilled(ac_medal, 38.0f * u, ImGui::GetColorU32(rgb(kDisc)));
                    draw->AddCircle(ac_medal, 38.0f * u, ImGui::GetColorU32(rgb(kGold)), 0, 3.5f * u);
                    draw->AddCircle(ac_medal, 32.0f * u, ImGui::GetColorU32(rgb(kCyan, 0.6f)), 0, 1.4f * u);
                    text(14.0f * u, ImVec2(ac_medal.x, ac_medal.y - 15.0f * u), ImGui::GetColorU32(rgb(kCyanText)),
                         "AC", 0.5f);
                    text(32.0f * u, ImVec2(ac_medal.x, ac_medal.y + 6.0f * u), ImGui::GetColorU32(rgb(kGold)),
                         std::format("{}", found->ac), 0.5f);
                }
            }
        }

        // The round emblem between the bars, each player's round pips beside it, the result under it.
        const float mid = display.x * 0.5f;
        const ImVec2 emblem(mid, 92.0f * u);
        crack(ImVec2(mid - 140.0f * u, 40.0f * u), 3u, 0.8f);
        crack(ImVec2(mid + 140.0f * u, 40.0f * u), 4u, 0.8f);
        draw->AddCircleFilled(emblem, 58.0f * u, ImGui::GetColorU32(rgb(kDisc)));
        draw->AddCircle(emblem, 58.0f * u, ImGui::GetColorU32(rgb(kGold)), 0, 4.0f * u);
        draw->AddCircle(emblem, 50.0f * u, ImGui::GetColorU32(rgb(kCyan, 0.6f)), 0, 1.5f * u);
        constexpr std::array<const char*, 10> kRoman{"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X"};
        const std::uint32_t round = std::min<std::uint32_t>(pvpScore(0) + pvpScore(1), 9u);
        if (pvpTraining()) {
            text(20.0f * u, ImVec2(mid, emblem.y), ImGui::GetColorU32(rgb(kCyanText)), "TRAINING", 0.5f);
        } else {
            text(14.0f * u, ImVec2(mid, emblem.y - 16.0f * u), ImGui::GetColorU32(rgb(kCyanText)), "ROUND", 0.5f);
            text(34.0f * u, ImVec2(mid, emblem.y + 14.0f * u), ImGui::GetColorU32(rgb(0xe0f2fe)), kRoman[round], 0.5f);
        }
        if (pvpRounds() && !pvpTraining()) {  // training keeps no score
            const std::uint32_t to_win = pvpRoundsToWin();
            for (int player = 0; player < 2; player++) {
                for (std::uint32_t i = 0; i < to_win; i++) {
                    const float off = (74.0f + static_cast<float>(i) * 22.0f) * u;
                    const ImVec2 at(player == 0 ? mid - off : mid + off, 150.0f * u);
                    const bool won = i < pvpScore(player);
                    draw->AddCircleFilled(at, 7.0f * u, ImGui::GetColorU32(won ? rgb(kGold) : rgb(kEmpty)));
                    draw->AddCircle(at, 7.0f * u, ImGui::GetColorU32(rgb(kBronzeEdge)), 0, 1.5f * u);
                }
            }
            const char* result = pvpScore(0) >= to_win ? "P1 WINS" : pvpScore(1) >= to_win ? "P2 WINS" : nullptr;
            if (result != nullptr) {
                text(64.0f * u, ImVec2(mid, 205.0f * u), ImGui::GetColorU32(rgb(0xfde68a)), result, 0.5f);
                if (declined) {
                    text(20.0f * u, ImVec2(mid, 250.0f * u), ImGui::GetColorU32(rgb(0xd1d5db)), "LEAVING THE BATTLE",
                         0.5f);
                }
            }
        }
    }
    ImGui::End();
}

void drawRematchPrompt(const std::array<int, 2>& choice, const std::array<bool, 2>& locked) {
    // Clockwork style (versus-hud-concept-clockwork): one YES and one NO; each player's medallion hovers over the
    // option they point at, gold ring and READY once confirmed, cyan ring while choosing.
    constexpr int kGold = 0xd4af37;
    constexpr int kBronze = 0x3b2a1a;
    constexpr int kBronzeEdge = 0xb08d57;
    constexpr int kCyan = 0x22d3ee;
    constexpr int kPanel = 0x0b0716;
    constexpr int kOption = 0x1a1426;
    constexpr int kTitle = 0xfde68a;
    constexpr int kHint = 0x6b7280;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float u = display.y / 900.0f;  // the concept's units: a 1600x900 screen
    const ImVec2 size(660.0f * u, 370.0f * u);
    const ImVec2 from((display.x - size.x) * 0.5f, 230.0f * u);
    const ImVec2 to(from.x + size.x, from.y + size.y);
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(display);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("Rematch prompt", nullptr, kFlags)) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        ImFont* face = ImGui::GetFont();
        auto centred = [&](float font, float x, float y, ImU32 color, const char* text) {
            const ImVec2 extent = face->CalcTextSizeA(font, FLT_MAX, 0.0f, text);
            draw->AddText(face, font, ImVec2(x - extent.x * 0.5f, y - extent.y * 0.5f), color, text);
        };
        draw->AddRectFilled(from, to, ImGui::GetColorU32(rgb(kPanel, 0.95f)), 18.0f * u);
        draw->AddRect(from, to, ImGui::GetColorU32(rgb(kGold)), 18.0f * u, 0, 4.0f * u);
        draw->AddRect(ImVec2(from.x + 10.0f * u, from.y + 10.0f * u), ImVec2(to.x - 10.0f * u, to.y - 10.0f * u),
                      ImGui::GetColorU32(rgb(kCyan, 0.5f)), 12.0f * u, 0, 1.2f * u);
        for (const ImVec2 corner : {from, ImVec2(to.x, from.y), ImVec2(from.x, to.y), to}) {
            drawGear(draw, corner, 34.0f * u, 12, 6.0f * u, ImGui::GetColorU32(rgb(kBronze)),
                     ImGui::GetColorU32(rgb(kBronzeEdge)), 0.3f);
            draw->AddCircleFilled(corner, 15.0f * u, ImGui::GetColorU32(rgb(0x050505)));
        }
        const float mid = (from.x + to.x) * 0.5f;
        centred(40.0f * u, mid, from.y + 55.0f * u, ImGui::GetColorU32(rgb(kTitle)), "REMATCH / RESET");
        const std::array<float, 2> option_x{mid - 140.0f * u, mid + 140.0f * u};
        const float option_y = from.y + 270.0f * u;
        for (int option = 0; option < 2; ++option) {
            const ImVec2 box_from(option_x[option] - 95.0f * u, option_y - 33.0f * u);
            const ImVec2 box_to(option_x[option] + 95.0f * u, option_y + 33.0f * u);
            draw->AddRectFilled(box_from, box_to, ImGui::GetColorU32(rgb(kOption)), 10.0f * u);
            draw->AddRect(box_from, box_to, ImGui::GetColorU32(rgb(kGold)), 10.0f * u, 0, 2.0f * u);
            centred(36.0f * u, option_x[option], option_y, ImGui::GetColorU32(rgb(kTitle)), option == 0 ? "YES" : "NO");
        }
        // The medallions: side by side when both point at the same option.
        for (int player = 0; player < 2; ++player) {
            const bool same = choice[0] == choice[1];
            const float x = option_x[choice[player]] + (same ? (player == 0 ? -48.0f : 48.0f) * u : 0.0f);
            const float y = option_y - 118.0f * u;
            const ImU32 ring = ImGui::GetColorU32(locked[player] ? rgb(kGold) : rgb(kCyan));
            drawGear(draw, ImVec2(x, y), 40.0f * u, 14, 6.0f * u, ImGui::GetColorU32(rgb(kBronze)),
                     ImGui::GetColorU32(rgb(kBronzeEdge)), 0.2f);
            draw->AddCircleFilled(ImVec2(x, y), 31.0f * u, ImGui::GetColorU32(rgb(0x101018)));
            draw->AddCircle(ImVec2(x, y), 31.0f * u, ring, 0, 4.0f * u);
            const std::string label = std::format("P{}", player + 1);
            centred(22.0f * u, x, y, ImGui::GetColorU32(rgb(0xd1d5db)), label.c_str());
            draw->AddTriangleFilled(ImVec2(x - 10.0f * u, y + 44.0f * u), ImVec2(x + 10.0f * u, y + 44.0f * u),
                                    ImVec2(x, y + 58.0f * u), ring);
            if (locked[player]) centred(16.0f * u, x, y - 54.0f * u, ImGui::GetColorU32(rgb(0x67e8f9)), "READY");
        }
        centred(15.0f * u, mid, to.y - 26.0f * u, ImGui::GetColorU32(rgb(kHint)),
                "each player moves their own icon - confirm locks it - back to change");
    }
    ImGui::End();
}

void drawRoundBanner(const char* text) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    // The round ribbon when the art is loaded: a thin strip under the round dial with the text on it (ROUND II,
    // FINAL ROUND, FIGHT!, K.O.). The full-screen banners covered too much (RaeveinFG, 2026-12-20).
    if (g_hud_art) {
        std::string shown(text);
        if (shown.starts_with("ROUND ")) {
            const std::uint32_t to_win = pvpRoundsToWin();
            const int round = std::atoi(text + 6);
            constexpr std::array<const char*, 10> kRoman = {"", "I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX"};
            if (to_win > 1 && pvpScore(0) == to_win - 1 && pvpScore(1) == to_win - 1) {
                shown = "FINAL ROUND";
            } else if (round >= 1 && round <= 9) {
                shown = std::string("ROUND ") + kRoman[static_cast<std::size_t>(round)];
            }
        }
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(display);
        constexpr ImGuiWindowFlags kArtFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                               ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
        if (ImGui::Begin("Round banner", nullptr, kArtFlags)) {
            const bool pink = shown == "FIGHT!" || shown == "K.O.";
            drawRoundRibbon(ImGui::GetWindowDrawList(), shown.c_str(), pink, display);
        }
        ImGui::End();
        return;
    }
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(display);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("Round banner", nullptr, kFlags)) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        ImFont* face = ImGui::GetFont();
        const float size = display.y * 0.12f;
        const ImVec2 extent = face->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const ImVec2 at((display.x - extent.x) * 0.5f, display.y * 0.36f);
        // A dark band behind the text, across the screen.
        draw->AddRectFilled(ImVec2(0.0f, at.y - size * 0.15f), ImVec2(display.x, at.y + extent.y + size * 0.15f),
                            ImGui::GetColorU32(rgb(kHudBottom, 0.6f)));
        const float outline = size * 0.04f;
        const ImU32 dark = ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.9f));
        for (const ImVec2 offset :
             {ImVec2(-outline, 0.0f), ImVec2(outline, 0.0f), ImVec2(0.0f, -outline), ImVec2(0.0f, outline)}) {
            draw->AddText(face, size, ImVec2(at.x + offset.x, at.y + offset.y), dark, text);
        }
        const bool ko = text[0] == 'K';
        draw->AddText(face, size, at, ImGui::GetColorU32(ko ? rgb(kHudKo) : rgb(kHudGold)), text);
    }
    ImGui::End();
}

}  // namespace tox2

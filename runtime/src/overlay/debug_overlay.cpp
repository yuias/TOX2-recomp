#include "overlay/debug_overlay.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <system_error>
#include <optional>

#include "core/game_faces.h"
#include "core/game_mode.h"
#include "core/guest_dump.h"
#include "core/threads.h"
#include "core/versus_title.h"
#include "core/log.h"
#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "overlay/imgui_context.h"
#include "overlay/overlay_panels.h"
#include "pvp_menu/pvp_menu.h"
#include "overlay/local_vs_screen.h"
#include "overlay/start_screen.h"
#include "hle/hle.h"
#include "hle/save_dialog_model.h"
#include "overlay/overlay_platform.h"
#include "render/vk_renderer.h"

namespace tox2 {

namespace {

constexpr float kBaseFontSize = 13.0f;
// The Local VS screen draws text from 23 to 58 px at 1080p; one large raster keeps it sharp when scaled down.
constexpr float kLocalVsFontPixels = 64.0f;

#include "overlay/versus_fonts.inc"

// One of the embedded menu fonts (Raven's pick, SIL Open Font License), at `pixels`. The atlas does not own the bytes.
ImFont* addEmbeddedFont(std::span<const unsigned char> bytes, float pixels) {
    ImFontConfig config;
    config.OversampleH = 1;
    config.OversampleV = 1;
    config.FontDataOwnedByAtlas = false;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): ImGui takes a mutable pointer and does not write it
    void* data = const_cast<unsigned char*>(bytes.data());
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(data, static_cast<int>(bytes.size()), pixels, &config);
}

constexpr float kMinDeltaTime = 1e-4f;
constexpr float kMaxDeltaTime = 0.1f;
constexpr float kFirstDeltaTime = 1.0f / 60.0f;
// The font atlas and the portraits need a descriptor each; the rest is room for later textures.
constexpr std::uint32_t kDescriptorCount = 8;

// The backend reports failures through a plain function pointer without user data. One overlay exists
// at a time, so a global is enough.
std::atomic<VkResult> g_first_vk_error{VK_SUCCESS};

void recordVkResult(VkResult result) {
    if (result >= VK_SUCCESS) return;
    VkResult expected = VK_SUCCESS;
    g_first_vk_error.compare_exchange_strong(expected, result);
}

// The training duel's line under the top bar's round emblem, where the score pips are in Local VS (training has
// none): the opponent's behaviour and the keys, gold for a moment after a change.
void drawTrainingLine(std::string_view behaviour, bool lit) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float u = viewport->Size.y / 900.0f;  // the top bar's unit
    const std::string text = std::format(
            "Opponent: {}   \xc2\xb7   Hold Select or F2: training settings   \xc2\xb7   F7 or touchpad: reset   \xc2\xb7   F8: artes",
            behaviour);
    ImFont* font = ImGui::GetFont();
    const float size = 19.0f * u;
    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
    const ImVec2 at(viewport->Pos.x + (viewport->Size.x - extent.x) * 0.5f,
                    viewport->Pos.y + 150.0f * u - extent.y * 0.5f);
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const float pad = 10.0f * u;
    draw->AddRectFilled(ImVec2(at.x - pad, at.y - pad * 0.5f),
                        ImVec2(at.x + extent.x + pad, at.y + extent.y + pad * 0.5f), IM_COL32(11, 5, 29, 190),
                        8.0f * u);
    draw->AddText(font, size, at, lit ? IM_COL32(0xfd, 0xe6, 0x8a, 0xff) : IM_COL32(0xe0, 0xf2, 0xfe, 0xff),
                  text.c_str());
}

// The training line's opponent: who controls it, and for the dummy its stance, guard and air tech when not the
// defaults.
std::string trainingOpponentText(TrainingBehaviour behaviour) {
    std::string text(trainingBehaviourName(behaviour));
    if (behaviour != TrainingBehaviour::Stand) return text;
    if (trainingStance() == kTrainingStanceJump) text += " \xc2\xb7 Jump";
    if (trainingGuard() == kTrainingGuardAlways) text += " \xc2\xb7 Guard";
    if (trainingGuard() == kTrainingGuardAfterHit) text += " \xc2\xb7 Guard after hit";
    if (trainingDodge() == kTrainingDodgeAfterHit) text += " \xc2\xb7 Dodge after hit";
    if (trainingDodge() == kTrainingDodgeAfterGuard) text += " \xc2\xb7 Dodge after guard";
    if (trainingAirTech()) text += " \xc2\xb7 Air Tech";
    return text;
}

// A warning in orange, centred at height y on the 900-unit layout.
void drawTrainingWarning(std::string_view text, float y) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float u = viewport->Size.y / 900.0f;
    ImFont* font = ImGui::GetFont();
    const float size = 19.0f * u;
    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data(), text.data() + text.size());
    const ImVec2 at(viewport->Pos.x + (viewport->Size.x - extent.x) * 0.5f, viewport->Pos.y + y * u - extent.y * 0.5f);
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const float pad = 10.0f * u;
    draw->AddRectFilled(ImVec2(at.x - pad, at.y - pad * 0.5f),
                        ImVec2(at.x + extent.x + pad, at.y + extent.y + pad * 0.5f), IM_COL32(40, 8, 8, 210), 8.0f * u);
    draw->AddText(font, size, at, IM_COL32(0xfb, 0x92, 0x3c, 0xff), text.data(), text.data() + text.size());
}

// Training sets never end: nobody reaches this many round wins.
constexpr std::uint32_t kTrainingRoundsToWin = 99;
// Guard in Xillia 2's default controls: Square (digital2 0x80). Not checked in game yet.
constexpr std::uint16_t kTrainingGuardButton = 0x80;

// The save Local VS loads by itself (its directory name, "BLJS10188_SAVE1_003"), kept next to the executable.
constexpr const char* kLocalVsSaveFile = "localvs-save.txt";

std::string readLocalVsSave() {
    std::ifstream file(kLocalVsSaveFile);
    std::string name;
    std::getline(file, name);
    while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
    return name;
}

void writeLocalVsSave(const std::string& name) {
    if (name.empty() || name == readLocalVsSave()) return;
    std::ofstream file(kLocalVsSaveFile, std::ios::trunc);
    file << name << '\n';
    logInfo("VERSUS: Local VS will load '{}' from now on ({})", name, kLocalVsSaveFile);
}

}  // namespace

DebugOverlay::DebugOverlay(VkContext& context, OverlaySources sources)
    : context_(context), sources_(std::move(sources)) {}

DebugOverlay::~DebugOverlay() {
    if (imgui_ != nullptr || descriptor_pool_ != VK_NULL_HANDLE) vkDeviceWaitIdle(context_.device());
    shutdown();
}

void DebugOverlay::attachWindow(void* native_window) { native_window_.store(native_window, std::memory_order_release); }

void DebugOverlay::setVisible(bool visible) {
    const bool before = anyVisible();
    if (visible_.exchange(visible) == visible) return;
    if (anyVisible() != before) focusChanged(anyVisible());
}

void DebugOverlay::setPvpVisible(bool visible) {
    const bool before = anyVisible();
    if (pvp_visible_.exchange(visible) == visible) return;
    if (anyVisible() != before) focusChanged(anyVisible());
}

void DebugOverlay::focusChanged(bool any_visible) {
    if (!initialized_.load(std::memory_order_acquire)) return;
    // ImGui keeps the focus state of the last focus event. Hiding drops held keys and mouse buttons;
    // showing has to restore the focus, or ImGui would clear its input every frame.
    // initialized_ is re-checked under the lock: shutdown() may have destroyed the context since the test above.
    std::lock_guard lock(imguiMutex());
    if (!initialized_.load(std::memory_order_relaxed)) return;
    ImGuiContextScope scope(imgui_);
    ImGui::GetIO().AddFocusEvent(any_visible);
}

MessageRoute DebugOverlay::onWindowMessage(const WindowMessage& message) {
    MessageRoute route;
    const std::optional<KeyMessage> key = overlay_platform::keyOf(message);
    if (key && key->scan_code == kOverlayToggleScanCode) {
        if (key->down && !key->repeat) setVisible(!visible());
        route.withhold_key = true;
        return route;
    }
    if (key && key->scan_code == kPvpWindowToggleScanCode) {
        if (key->down && !key->repeat) {
            // In a Training duel F2 opens the Training page, as holding Select does (RaeveinFG, 2026-12-20).
            if (versusMode() && pvpLocalVsDuel() && pvpTraining()) {
                requestTrainingMenu();
            } else {
                setPvpVisible(!pvpVisible());
            }
        }
        route.withhold_key = true;
        return route;
    }
    // While the start screen is up, the arrow keys and W/S move between its cards and Enter or Space picks one;
    // none of them reach the game then.
    if (key && gameModeOpen()) {
        constexpr std::uint32_t kUp = 0xE048, kDown = 0xE050, kW = 0x11, kS = 0x1F;
        constexpr std::uint32_t kEnter = 0x1C, kPadEnter = 0xE01C, kSpace = 0x39;
        const std::uint32_t code = key->scan_code;
        const bool move = code == kUp || code == kDown || code == kW || code == kS;
        const bool pick = code == kEnter || code == kPadEnter || code == kSpace;
        if (move || pick) {
            if (key->down && move) start_move_.store(code == kUp || code == kW ? -1 : 1, std::memory_order_relaxed);
            if (key->down && !key->repeat && pick) start_confirm_.store(true, std::memory_order_relaxed);
            route.withhold_key = true;
            return route;
        }
    }
    // F3 and F5 belong to the PvP mod; in Vanilla they reach the game like any other key.
    if (key && key->scan_code == kPvpMatchToggleScanCode && versusMode()) {
        if (key->down && !key->repeat) {
            match_toggle_.store(true, std::memory_order_relaxed);
            hud_visible_.store(true, std::memory_order_relaxed);
        }
        route.withhold_key = true;
        return route;
    }
    if (key && key->scan_code == kTrainingCycleScanCode && versusMode()) {
        if (key->down && !key->repeat) training_reset_.store(true, std::memory_order_relaxed);
        route.withhold_key = true;
        return route;
    }
    if (key && key->scan_code == kTrainingArtesScanCode && versusMode()) {
        if (key->down && !key->repeat) requestPvpTrainingArtesMenu();
        route.withhold_key = true;
        return route;
    }
    if (key && key->scan_code == kLocalVsToggleScanCode && versusMode()) {
        // Opening has to mark the screen open here: the renderer draws (and so reads the toggle) only while
        // something is visible.
        if (key->down && !key->repeat) {
            local_vs_open_.store(true, std::memory_order_relaxed);
            local_vs_toggle_.store(true, std::memory_order_relaxed);
        }
        route.withhold_key = true;
        return route;
    }
    if (key && key->scan_code == kPvpHudToggleScanCode && versusMode()) {
        if (key->down && !key->repeat) hud_visible_.store(!hudVisible(), std::memory_order_relaxed);
        route.withhold_key = true;
        return route;
    }

    if (!(anyVisible() || hudVisible()) || !initialized_.load(std::memory_order_acquire) ||
        native_window_.load(std::memory_order_acquire) == nullptr) {
        return route;
    }

    // The platform backend may need the thread that owns the window (the Win32 one calls SetCapture,
    // TrackMouseEvent and GetKeyState), so the input is fed from here and not queued to the renderer's thread.
    std::lock_guard lock(imguiMutex());
    if (!initialized_.load(std::memory_order_relaxed)) return route;
    ImGuiContextScope scope(imgui_);
    overlay_platform::forwardMessage(message, route);
    // Key-ups always reach the pad, so a key that went down before the overlay took the focus is released.
    // With only the HUD up the keyboard stays with the game: the HUD has buttons, no text fields.
    if (overlay_platform::isKeyDown(message)) route.withhold_key = anyVisible() && ImGui::GetIO().WantCaptureKeyboard;
    return route;
}

PresentOverlayRequests DebugOverlay::onFlip(const PresentFrameInfo& info) {
    // About four times a second at 60 fps: a shortcut assigned in the menu is gone before a battle can use it.
    if (++lock_check_counter_ % 15u == 0u) enforceLocalVsLocks();
    // Here and not in record(): the overlay draws nothing at the title, so record() does not run there.
    updateTitleLoad();
    // Local VS picked in the Versus menu: open the screen once a save has loaded.
    if (local_vs_after_load_ && saveLoadCount() != *local_vs_after_load_) {
        local_vs_after_load_.reset();
        writeLocalVsSave(lastListLoadPick());
        if (!localVsOpen() && versusMode()) {
            field_entry_picked_ = true;  // picked in the title's Versus menu: no field menu
            local_vs_open_.store(true, std::memory_order_relaxed);
            local_vs_toggle_.store(true, std::memory_order_relaxed);
        }
    }
    if (info.stats != nullptr) state_.frames.onFlip(*info.stats, FrameStatsHistory::Clock::now());
    state_.dumps = info.dumps;
    state_.last_dump = info.last_requested_dump;
    state_.resolution_scale = info.resolution_scale;
    state_.aa_mode = info.aa_mode;
    state_.msaa_available = info.msaa_available;
    state_.dlaa_available = info.dlaa_available;
    state_.anisotropy = info.anisotropy;
    state_.max_anisotropy = info.max_anisotropy;
    state_.window = info.window;
    state_.setFrameGen(info.frame_gen_supported, info.frame_gen_target, info.frame_gen);
    state_.object_motion_supported = info.object_motion_supported;
    state_.object_motion = info.object_motion;
    return takePresentRequests(state_);
}

void DebugOverlay::fail(const char* what) {
    failed_.store(true, std::memory_order_relaxed);
    logWarn("tox2: overlay: {} failed, overlay disabled", what);
    // Without the overlay there is no start screen to ask on; the game runs as Versus, as it did before the choice.
    if (gameModeOpen()) {
        setGameMode(GameMode::Versus);
        logInfo("tox2: game mode: Versus (no start screen)");
    }
    shutdown();
}

void DebugOverlay::shutdown() {
    bool platform_backend = false;
    {
        std::lock_guard lock(imguiMutex());
        initialized_.store(false, std::memory_order_release);
        platform_backend = platform_backend_;
        platform_backend_ = false;
    }
    // Not under imguiMutex(): the macOS backend stops on the main thread, which may be inside onWindowMessage
    // waiting for the lock. It cannot touch the context from there any more, as initialized_ is clear.
    if (platform_backend) overlay_platform::shutdownBackend(imgui_);

    std::lock_guard lock(imguiMutex());
    if (imgui_ != nullptr) {
        {
            // The backends' shutdown acts on the current context.
            ImGuiContextScope scope(imgui_);
            if (vulkan_backend_) {
                destroyFaces();
                ImGui_ImplVulkan_Shutdown();
            }
        }
        vulkan_backend_ = false;
        // Outside the scope: DestroyContext clears the current context itself when it is the destroyed one, and
        // a scope would restore that freed pointer afterwards.
        ImGui::DestroyContext(imgui_);
        imgui_ = nullptr;
    }
    if (descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(context_.device(), descriptor_pool_, nullptr);
        descriptor_pool_ = VK_NULL_HANDLE;
    }
}

bool DebugOverlay::initialize(const Presenter::Target& target) {
    color_format_ = target.format;
    g_first_vk_error.store(VK_SUCCESS);
    if (const char* failed_step = setUpContext()) {
        // Outside the scope of setUpContext, so shutdown() does not restore a context it has just destroyed.
        fail(failed_step);
        return false;
    }
    return true;
}

const char* DebugOverlay::setUpContext() {
    void* native_window = native_window_.load(std::memory_order_acquire);
    // Before the lock: on macOS this waits for the main thread, which may be about to take the lock itself.
    const float scale = overlay_platform::windowScale(native_window);

    // Nothing here is shared with the window thread yet: it forwards messages only once initialized_ is set.
    // CreateContext makes the new context current, which would switch another overlay's context under it, so
    // the previous one is put back before the scope takes over.
    std::lock_guard lock(imguiMutex());
    IMGUI_CHECKVERSION();
    ImGuiContext* previous = ImGui::GetCurrentContext();
    imgui_ = ImGui::CreateContext();
    ImGui::SetCurrentContext(previous);
    ImGuiContextScope scope(imgui_);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    // The window class keeps the arrow cursor; the backend must not change it.
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ImGui::StyleColorsDark();

    scale_ = scale;
    ImFontConfig font_config;
    font_config.SizePixels = std::round(kBaseFontSize * scale);
    io.Fonts->AddFontDefault(&font_config);
    // The default font stays the overlay's own (added first); the Local VS screen draws with these large ones.
    // Raven's menu fonts: Inter for text, Cinzel Bold for page titles.
    local_vs_fonts_.regular = addEmbeddedFont(kFontInterRegular, std::round(kLocalVsFontPixels * scale));
    local_vs_fonts_.bold = addEmbeddedFont(kFontInterSemiBold, std::round(kLocalVsFontPixels * scale));
    local_vs_fonts_.title = addEmbeddedFont(kFontCinzelBold, std::round(kLocalVsFontPixels * scale));
    setVersusTitleFont(local_vs_fonts_.title);
    pvp::g_background_hook = &drawDuelWindowFrame;
    if (overlay_platform::usesPointCoordinates()) {
        // Layout stays in points; the atlas is rasterised at the framebuffer's pixel density.
        io.FontGlobalScale = 1.0f / scale;
    } else {
        ImGui::GetStyle().ScaleAllSizes(scale);
    }

    if (native_window != nullptr) {
        if (!overlay_platform::initBackend(native_window)) return "window backend";
        platform_backend_ = true;
    }

    VkDescriptorPoolSize pool_size{};
    pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_size.descriptorCount = kDescriptorCount;
    VkDescriptorPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool_info.maxSets = kDescriptorCount;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &pool_size;
    if (vkCreateDescriptorPool(context_.device(), &pool_info, nullptr, &descriptor_pool_) != VK_SUCCESS) {
        descriptor_pool_ = VK_NULL_HANDLE;
        return "descriptor pool";
    }

    ImGui_ImplVulkan_InitInfo init{};
    init.ApiVersion = VK_API_VERSION_1_3;
    init.Instance = context_.instance();
    init.PhysicalDevice = context_.physicalDevice();
    init.Device = context_.device();
    init.QueueFamily = context_.graphicsQueueFamily();
    init.Queue = context_.graphicsQueue();
    init.DescriptorPool = descriptor_pool_;
    init.MinImageCount = 2;
    // The backend reuses a vertex buffer every ImageCount draws. The renderer has waited a slot's fence
    // after kFramesInFlight frames, so one more is margin.
    init.ImageCount = static_cast<std::uint32_t>(RsxRenderer::kFramesInFlight + 1);
    init.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    init.UseDynamicRendering = true;
    init.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    init.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    init.PipelineRenderingCreateInfo.pColorAttachmentFormats = &color_format_;
    init.CheckVkResultFn = &recordVkResult;
    if (!ImGui_ImplVulkan_Init(&init)) return "Vulkan backend";
    vulkan_backend_ = true;

    // One queue submit and a wait: the one-time hitch when the overlay first shows.
    if (!ImGui_ImplVulkan_CreateFontsTexture() || g_first_vk_error.load() != VK_SUCCESS) return "font upload";

    initialized_.store(true, std::memory_order_release);
    logInfo("tox2: overlay: ready (imgui {}, scale {})", IMGUI_VERSION, scale);
    return nullptr;
}

void DebugOverlay::updateRematch() {
    const auto now = std::chrono::steady_clock::now();
    const std::uint32_t to_win = pvpRoundsToWin();
    const bool decided =
            versus_duel_ && versus_duel_seen_ && pvpRounds() && (pvpScore(0) >= to_win || pvpScore(1) >= to_win);
    if (!decided) {
        set_decided_since_.reset();
        rematch_declined_ = false;
        if (rematch_open_) {
            rematch_open_ = false;
            setPadHeldByOverlay(false);
        }
        return;
    }
    if (!rematch_open_ && !rematch_declined_) {
        // "P1 WINS" stays up alone for a moment before the prompt.
        constexpr auto kResultShown = std::chrono::seconds(2);
        if (!set_decided_since_) set_decided_since_ = now;
        if (now - *set_decided_since_ < kResultShown) return;
        if (takePvpForfeit()) {
            // A forfeit has no rematch: the battle is left at once, and the fighter select opens after it.
            rematch_declined_ = true;
            forfeit_return_ = true;
            flee_started_ = now;
            flee_tries_ = 1;
            flee_snaps_ = 0;
            logInfo("LOCALVS: forfeit, leaving the battle for the fighter select");
            return;
        }
        rematch_open_ = true;
        rematch_choice_ = {};
        rematch_locked_ = {};
        rematch_inputs_ = {};  // buttons still down from the fight act only after a new press
        setPadHeldByOverlay(true);
        logInfo("LOCALVS: rematch prompt open");
    }
    if (!rematch_open_) return;
    // Port 0 answers for P1, port 1 for P2; the game sees neither pad while the prompt is up.
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    for (std::uint32_t port = 0; port < 2; ++port) {
        for (const SelectAction action : rematch_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            if (action == SelectAction::Accept) {
                rematch_locked_[port] = true;
            } else if (action == SelectAction::Back) {
                rematch_locked_[port] = false;
            } else if (!rematch_locked_[port]) {
                rematch_choice_[port] ^= 1;
            }
        }
    }
    if (!rematch_locked_[0] || !rematch_locked_[1]) return;
    if (rematch_choice_[0] == 0 && rematch_choice_[1] == 0) {
        resetPvpScore();
        requestPvpRoundReset();
        requestPvpPlaceBoth();
        requestPvpReviveDowned();  // the last round's loser is still down: no Life Bottle in Local VS
        logInfo("LOCALVS: rematch, both players said yes");
    } else {
        rematch_declined_ = true;
        flee_started_ = std::chrono::steady_clock::now();
        flee_tries_ = 1;
        flee_snaps_ = 0;
        logInfo("LOCALVS: no rematch, leaving the battle");
    }
    rematch_open_ = false;
    setPadHeldByOverlay(false);
}

void DebugOverlay::startRoundIntro() {
    round_phase_ = RoundPhase::Round;
    round_phase_since_ = std::chrono::steady_clock::now();
    if (!round_holds_pad_) {
        round_holds_pad_ = true;
        setPadHeldByOverlay(true);
    }
}

void DebugOverlay::endRoundFlow() {
    round_phase_ = RoundPhase::None;
    setPvpTpHold(false);
    setPadScriptOn(0, 0, 0);
    setPadScriptOn(1, 0, 0);
    if (round_holds_pad_) {
        round_holds_pad_ = false;
        // The rematch prompt holds the pads itself while it is open.
        if (!rematch_open_) setPadHeldByOverlay(false);
    }
}

bool DebugOverlay::playersStanding() const {
    const std::vector<PvpActorInfo> actors = pvpSnapshot();
    for (const std::uint32_t slot : {pvpPlayer1Slot(), pvpPlayer2Slot()}) {
        const auto found = std::find_if(actors.begin(), actors.end(),
                                        [slot](const PvpActorInfo& info) { return !info.enemy && info.slot == slot; });
        if (found == actors.end() || found->hp == 0) return false;
    }
    return true;
}

void DebugOverlay::updateTransformBlock() {
    // Ludger's transformation (L3 + R3) takes the other party members out of the fight, the opponent included, so a
    // Local VS duel blocks it on the pad of whoever plays Ludger. Port n is player n + 1.
    constexpr std::uint32_t kLudger = 9;
    std::uint32_t ports = 0;
    if (versus_duel_ && pvpInBattle()) {
        const std::vector<PvpActorInfo> actors = pvpSnapshot();
        for (std::uint32_t player = 0; player < 2; ++player) {
            const std::uint32_t slot = player == 0 ? pvpPlayer1Slot() : pvpPlayer2Slot();
            const auto found = std::find_if(actors.begin(), actors.end(), [slot](const PvpActorInfo& info) {
                return !info.enemy && info.slot == slot;
            });
            if (found != actors.end() && found->character == kLudger) ports |= 1u << player;
        }
    }
    setPadTransformBlock(ports);
}

void DebugOverlay::updateRoundFlow() {
    if (!versus_duel_ || !versus_duel_seen_) {
        if (round_phase_ != RoundPhase::None) endRoundFlow();
        round_score_seen_ = -1;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const std::uint32_t to_win = pvpRoundsToWin();
    const int score = static_cast<int>(pvpScore(0) + pvpScore(1));
    const bool decided = pvpScore(0) >= to_win || pvpScore(1) >= to_win;
    if (round_score_seen_ < 0) round_score_seen_ = score;
    if (score > round_score_seen_) {
        // A round went to someone: K.O., and nobody moves until the next round starts. A decided set shows K.O.
        // and then the result and the rematch prompt.
        round_score_seen_ = score;
        round_phase_ = RoundPhase::Ko;
        round_phase_since_ = now;
        if (!decided && !round_holds_pad_) {
            round_holds_pad_ = true;
            setPadHeldByOverlay(true);
        }
    } else if (score < round_score_seen_) {
        // The score went back (rematch): the new set starts with its round 1.
        round_score_seen_ = score;
        startRoundIntro();
    }
    using std::chrono::milliseconds;
    const auto in_phase = now - round_phase_since_;
    // The taunt at "ROUND n" gives TP back: TP stays as it was until the pads are released.
    setPvpTpHold(round_phase_ == RoundPhase::Round || round_phase_ == RoundPhase::Fight);
    switch (round_phase_) {
        case RoundPhase::None: break;
        case RoundPhase::Ko:
            if (decided) {
                if (in_phase >= milliseconds(2000)) endRoundFlow();
            } else if (in_phase >= milliseconds(2000)) {
                // The loser lies until both are back at their starts, then stands up at full HP (as by Recall).
                requestPvpPlaceBoth();
                requestPvpReviveDowned();
                round_phase_ = RoundPhase::StandUp;
                round_phase_since_ = now;
            }
            break;
        case RoundPhase::StandUp:
            if ((in_phase >= milliseconds(1200) && playersStanding()) || in_phase >= milliseconds(6000)) {
                round_phase_ = RoundPhase::Round;
                round_phase_since_ = now;
            }
            break;
        case RoundPhase::Round: {
            // Both fighters taunt (L3, digital1 0x02) at the start of "ROUND n", as a fighting game's intro.
            constexpr std::uint16_t kTaunt = 0x02;
            // It starts a little into the banner, when the stand-up and the move back are done, and is held long enough
            // for the game to read it as a press.
            const bool taunting = in_phase >= milliseconds(400) && in_phase < milliseconds(700);
            if (taunting && !round_taunt_logged_) {
                round_taunt_logged_ = true;
                tox2::logInfo("VERSUS: round intro taunt (L3 on both pads)");
            } else if (!taunting) {
                round_taunt_logged_ = false;
            }
            setPadScriptOn(0, taunting ? kTaunt : 0, 0);
            setPadScriptOn(1, taunting ? kTaunt : 0, 0);
            if (in_phase >= milliseconds(1500)) {
                round_phase_ = RoundPhase::Fight;
                round_phase_since_ = now;
            }
            break;
        }
        case RoundPhase::Fight:
            if (in_phase >= milliseconds(800)) endRoundFlow();
            break;
    }
}

const char* DebugOverlay::roundBanner() {
    switch (round_phase_) {
        case RoundPhase::Ko:
        case RoundPhase::StandUp: return "K.O.";
        case RoundPhase::Round:
            round_banner_ = std::format("ROUND {}", round_score_seen_ + 1);
            return round_banner_.c_str();
        case RoundPhase::Fight: return "FIGHT!";
        case RoundPhase::None: break;
    }
    return nullptr;
}

void DebugOverlay::updateTitleLoad() {
    if (!title_load_started_) return;
    using std::chrono::milliseconds;
    const auto at = std::chrono::steady_clock::now() - *title_load_started_;
    // Back from the Versus menu the title's cursor is on Continue again (seen 2026-12-18), so only the confirm button
    // is pressed, held 150 ms, once the title takes input again. Player 1's pad is ignored until then: a press of
    // their own during the wait moved the cursor to New Game.
    const std::uint16_t confirm = dialogButtons().enter == PadButton::Circle ? 0x20 : 0x40;  // digital2
    if (at >= milliseconds(2500) && at < milliseconds(2650)) {
        setPadScriptHeld(0, 0, confirm);
    } else {
        setPadScriptHeld(0, 0, 0);
    }
    if (at >= milliseconds(2800)) {
        setPadScriptOn(0, 0, 0);
        title_load_started_.reset();
        logInfo("VERSUS: title Continue pressed for Local VS");
    }
}

void DebugOverlay::updateFlee() {
    if (!flee_started_) return;
    if (!versus_duel_) {
        setPadScript(0, 0);
        flee_started_.reset();
        return;
    }
    using std::chrono::milliseconds;
    const auto at = std::chrono::steady_clock::now() - *flee_started_;
    // Each press is held for 150 ms, with time for the menu to open and move between them.
    constexpr std::uint16_t kLeft = 0x80;      // digital1
    constexpr std::uint16_t kTriangle = 0x10;  // digital2
    constexpr std::uint16_t kCircle = 0x20;    // digital2
    if (at < milliseconds(150)) {
        setPadScript(0, kTriangle);
    } else if (at >= milliseconds(600) && at < milliseconds(750)) {
        setPadScript(kLeft, 0);
    } else if (at >= milliseconds(1100) && at < milliseconds(1250)) {
        setPadScript(0, kCircle);
    } else {
        setPadScript(0, 0);
    }
    // Research (TOX2_FLEE_SNAPS=1): three snapshots while the escape bar fills, to find its counter.
    if (std::getenv("TOX2_FLEE_SNAPS") != nullptr) {  // NOLINT(concurrency-mt-unsafe): only read, never set
        for (int i = 0; i < 3; ++i) {
            const auto when = milliseconds(2000 + 700 * i);
            if (flee_snaps_ == i && at >= when) {
                requestGuestSnapshot();
                flee_snaps_++;
                logInfo("LOCALVS: flee snapshot {}", i + 1);
            }
        }
    }
    // The flee bar fills by itself; still in battle after 12 s, the menu is tried once more. After the last try
    // the 10 s check above decides when the battle is over.
    constexpr auto kRetry = std::chrono::seconds(12);
    if (at >= kRetry) {
        // Fighters still there: the battle goes on, so the menu is tried again. Gone: the flee worked (or a menu
        // is open), and no more buttons are pressed, which in the field would work the field menu.
        if (flee_tries_ < 2 && pvpInBattle()) {
            flee_tries_++;
            flee_started_ = std::chrono::steady_clock::now();
            logInfo("LOCALVS: still in the battle, fleeing again");
        } else {
            flee_started_.reset();
            setPadScript(0, 0);
            logInfo("LOCALVS: flee done ({} tries)", flee_tries_);
        }
    }
}

void DebugOverlay::closeLocalVs() {
    local_vs_.reset();
    local_vs_rules_.reset();
    rounds_prompt_.reset();
    arte_select_.reset();
    artes_chosen_.reset();
    training_setup_.reset();
    local_vs_open_.store(false, std::memory_order_relaxed);
    setPadHeldByOverlay(false);
}

bool DebugOverlay::versusEntryOpen() { return versusEntryRequested(); }

std::array<SelectSample, 2> DebugOverlay::sampleSelectPads() const {
    const DialogButtons buttons = dialogButtons();
    const auto bit = [](PadButton button) { return static_cast<PadButtons>(1u << static_cast<unsigned>(button)); };
    std::array<SelectSample, 2> samples{};
    for (std::uint32_t port = 0; port < 2; ++port) {
        const PadPortState pad = pollHostPad(port);
        if (!pad.connected) continue;
        SelectSample& sample = samples[port];
        const PadSample state = padSampleFromState(pad);
        const auto held = [&](PadButton button) { return (state.buttons & bit(button)) != 0; };
        const auto stick_x = static_cast<std::uint8_t>(pad.button[kPadButtonAnalogLeftX]);
        sample.up = held(PadButton::Up) || state.left_y < DialogInput::kStickLow;
        sample.down = held(PadButton::Down) || state.left_y > DialogInput::kStickHigh;
        sample.left = held(PadButton::Left) || stick_x < DialogInput::kStickLow;
        sample.right = held(PadButton::Right) || stick_x > DialogInput::kStickHigh;
        sample.accept = held(buttons.enter);
        sample.back = held(buttons.back);
    }
    return samples;
}

void DebugOverlay::updateVersusEntry() {
    const bool field = field_entry_ && !versusEntryRequested();
    if (!versusEntryRequested() && !field) {
        if (versus_entry_) {
            versus_entry_.reset();
            setPadHeldByOverlay(false);
        }
        return;
    }
    if (!versus_entry_) {
        versus_entry_.emplace();
        versus_entry_inputs_ = {};  // the button that picked Download Shop acts only after a new press
        setPadHeldByOverlay(true);
    }
    // Either pad drives the menu.
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    std::optional<VersusEntryChoice> choice;
    for (std::uint32_t port = 0; port < 2 && !choice; ++port) {
        for (const SelectAction action : versus_entry_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            choice = versus_entry_->apply(action);
            if (choice) break;
        }
    }
    if (choice && field) {
        // From the field: open the picked screen now (the save is loaded), or close on Back.
        field_entry_ = false;
        versus_entry_.reset();
        setPadHeldByOverlay(false);
        if (*choice == VersusEntryChoice::Back) {
            local_vs_open_.store(false, std::memory_order_relaxed);
            logInfo("VERSUS: field menu -> back");
            return;
        }
        training_ = *choice == VersusEntryChoice::Training;
        field_entry_picked_ = true;
        local_vs_toggle_.store(true, std::memory_order_relaxed);
        logInfo("VERSUS: field menu -> {}", training_ ? "Training" : "Local VS");
        return;
    }
    if (choice) {
        const bool local_vs = *choice != VersusEntryChoice::Back;
        training_ = *choice == VersusEntryChoice::Training;
        if (local_vs) {
            local_vs_after_load_ = saveLoadCount();
            // The save Local VS last loaded loads again without the list; the first time the list shows as usual.
            const std::string remembered = readLocalVsSave();
            setNextLoadPick(remembered);
            title_load_started_ = std::chrono::steady_clock::now();
            logInfo("VERSUS: loading {} for Local VS",
                    remembered.empty() ? std::string("a save picked in the list") : std::format("'{}'", remembered));
        }
        logInfo("VERSUS: menu -> {}", !local_vs   ? "back"
                                      : training_ ? "Training (opens after the next save load)"
                                                  : "Local VS (opens after the next save load)");
        answerVersusEntry();
        versus_entry_.reset();
        setPadHeldByOverlay(false);
        return;
    }
    const DialogButtons buttons = dialogButtons();
    drawVersusEntryMenu(*versus_entry_, padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_,
                        field);
}

namespace {

// The artes `character` can put on the arte button; Ludger's for weapon tab `tab` (0 dual swords, 1 hammer, 2 guns).
std::vector<const ArteInfo*> artesFor(const ArteCatalog& catalog, std::uint32_t character, int tab) {
    std::vector<const ArteInfo*> out;
    if (character == 0 || character >= catalog.artes.size()) return out;
    for (const ArteInfo& arte : catalog.artes[character]) {
        if (character != kLudger || arte.weapon == tab + 1) out.push_back(&arte);
    }
    return out;
}

const ArteInfo* findArte(const ArteCatalog& catalog, std::uint32_t character, std::uint32_t attack) {
    if (attack == 0 || character == 0 || character >= catalog.artes.size()) return nullptr;
    for (const ArteInfo& arte : catalog.artes[character]) {
        if (arte.attack == attack) return &arte;
    }
    return nullptr;
}

}  // namespace

void DebugOverlay::pollArteCatalog() {
    if (!arte_started_) {
        arte_started_ = true;
        if (const auto usrdir = gameUsrdir()) {
            arte_loading_ = std::async(std::launch::async, [dir = *usrdir] { return loadArteCatalog(dir); });
        } else {
            logInfo("LOCALVS: no game install found, no arte select");
        }
    }
    if (!arte_catalog_ && arte_loading_.valid() &&
        arte_loading_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        arte_catalog_ = arte_loading_.get();
        if (arte_catalog_) {
            std::size_t total = 0;
            for (const auto& list : arte_catalog_->artes) total += list.size();
            logInfo("LOCALVS: {} artes read for the arte select", total);
        } else {
            logInfo("LOCALVS: the arte database could not be read, no arte select");
        }
    }
}

namespace {
constexpr const char* kArteLoadoutFile = "localvs-artes.txt";
}  // namespace

void DebugOverlay::readArteLoadouts() {
    if (arte_loadouts_read_) return;
    arte_loadouts_read_ = true;
    // Lines: "loadout8 <player> <character> <loadout> <24 hex attack numbers: 3 sets of 8, the arte button then the
    // right stick>", the older "loadout ..." with 3 sets of 4 (arte button only), and
    // "last <player> <character> <loadout>".
    std::ifstream file(kArteLoadoutFile);
    std::string line_text;
    while (std::getline(file, line_text)) {
        // One entry per line; a bad line (or the "#" comment at the top) is skipped, not the rest of the file.
        std::istringstream line(line_text);
        std::string kind;
        int player = 0;
        std::uint32_t character = 0;
        int loadout = 0;
        if (!(line >> kind >> player >> character >> loadout) || player < 0 || player > 1) continue;
        if (kind == "last") {
            arte_last_loadout_[{player, character}] = std::clamp(loadout, 0, 2);
            continue;
        }
        if (kind != "loadout" && kind != "loadout8") continue;
        const std::size_t per_set = kind == "loadout8" ? kArteSlots : 4u;
        ArteSets sets{};
        for (auto& set : sets) {
            for (std::size_t i = 0; i < per_set; ++i) {
                unsigned value = 0;
                line >> std::hex >> value;
                set[i] = static_cast<std::uint16_t>(value);
            }
        }
        if (!line) continue;
        arte_loadouts_[{player, character, std::clamp(loadout, 0, 2)}] = sets;
    }
}

void DebugOverlay::saveArteLoadouts() const {
    std::ofstream file(kArteLoadoutFile, std::ios::trunc);
    file << "# Local VS arte loadouts, written by the game.\n";
    for (const auto& [key, sets] : arte_loadouts_) {
        file << std::format("loadout8 {} {} {}", std::get<0>(key), std::get<1>(key), std::get<2>(key));
        for (const auto& set : sets) {
            for (const std::uint16_t slot : set) file << std::format(" {:x}", slot);
        }
        file << '\n';
    }
    for (const auto& [key, loadout] : arte_last_loadout_) {
        file << std::format("last {} {} {}\n", key.first, key.second, loadout);
    }
}

// A set's right stick shortcuts, relative to its neutral slot: the type words, then the arte ids (Up first).
constexpr std::uint32_t kStickTypes = 0x20;
constexpr std::uint32_t kStickIds = 0x40;
constexpr std::uint32_t kStickArte = 9;
// The L1 artes (L1 + arte button, L1 + right stick) follow each group of four: the same layout 0x10 further on.
// L1 + arte button confirmed in game (RaeveinFG, 2026-12-20); L1 + right stick not checked yet.
constexpr std::uint32_t kL1Offset = 0x10;

bool DebugOverlay::openArteSelect(const LocalVsModel& model) {
    pollArteCatalog();
    if (!arte_catalog_) return false;
    std::array<ArtePick, 2> picks{};
    for (int player = 0; player < 2; ++player) {
        ArtePick& pick = picks[static_cast<std::size_t>(player)];
        pick.character = model.pick(player).character;
        // Each set starts from what the record holds now: Ludger's set for each weapon, or for everyone else the
        // active set and its L1 half (kL1Offset on).
        for (std::size_t set = 0; set < (pick.character == kLudger ? kLudgerWeaponCount : 2u); ++set) {
            const std::uint32_t offset = pick.character == kLudger
                                                 ? ludgerArteSet(static_cast<LudgerWeapon>(set)) + 4
                                                 : kActiveArteSet + 4 + static_cast<std::uint32_t>(set) * kL1Offset;
            if (const auto words = readCharacterWords(pick.character, offset, 4)) {
                for (std::size_t i = 0; i < 4 && i < words->size(); ++i) {
                    pick.slots[set][i] = static_cast<std::uint16_t>((*words)[i]);
                }
            }
            // The right stick shortcuts: a type word each (9 = arte) at +0x20, the id at +0x40; other types
            // (items) show as empty.
            const auto types = readCharacterWords(pick.character, offset + kStickTypes, 4);
            const auto ids = readCharacterWords(pick.character, offset + kStickIds, 4);
            if (types && ids) {
                for (std::size_t i = 0; i < 4 && i < types->size() && i < ids->size(); ++i) {
                    pick.slots[set][4 + i] = (*types)[i] == kStickArte ? static_cast<std::uint16_t>((*ids)[i]) : 0;
                }
            }
        }
    }
    // Each player starts on their last loadout for the character, when one was saved.
    readArteLoadouts();
    for (int player = 0; player < 2; ++player) {
        ArtePick& pick = picks[static_cast<std::size_t>(player)];
        if (const auto last = arte_last_loadout_.find({player, pick.character}); last != arte_last_loadout_.end()) {
            pick.loadout = last->second;
        }
        if (const auto saved = arte_loadouts_.find({player, pick.character, pick.loadout});
            saved != arte_loadouts_.end()) {
            pick.slots = saved->second;
        }
        pick.shoulders = 0xffff;  // shoulder buttons already held act only after a new press
    }
    // Training: one player picks both fighters, so only P1 sets artes; the opponent keeps theirs.
    if (training_) picks[1].ready = true;
    arte_select_ = picks;
    local_vs_inputs_ = {};  // the button that readied the fighters acts here only after a new press
    logInfo("LOCALVS: arte select open");
    return true;
}

bool DebugOverlay::updateArteSelect() {
    if (!arte_select_ || !arte_catalog_) return false;
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    for (std::uint32_t port = 0; port < 2; ++port) {
        if (training_ && port == 1) continue;  // the Training opponent's half is not picked
        ArtePick& pick = (*arte_select_)[port];
        const bool ludger = pick.character == kLudger;
        // Tabs: Ludger's three weapons; everyone else the plain artes and the L1 artes (16 in all).
        const int tabs = ludger ? 3 : 2;
        const int first_slot = 1;
        // L1/R1: Ludger's weapon tab. L2/R2: the loadout (the open one is kept, the next one opens as saved).
        {
            const PadPortState pad = pollHostPad(port);
            const PadButtons buttons = pad.connected ? padSampleFromState(pad).buttons : 0;
            const auto held = static_cast<std::uint16_t>(((buttons & padButtonBit(PadButton::L1)) != 0 ? 1 : 0) |
                                                         ((buttons & padButtonBit(PadButton::R1)) != 0 ? 2 : 0) |
                                                         ((buttons & padButtonBit(PadButton::L2)) != 0 ? 4 : 0) |
                                                         ((buttons & padButtonBit(PadButton::R2)) != 0 ? 8 : 0));
            const std::uint16_t pressed = pick.shoulders == 0xffff ? 0 : held & ~pick.shoulders;
            pick.shoulders = held;
            if (!pick.ready && (pressed & 3) != 0) {
                pick.tab = (pick.tab + ((pressed & 2) != 0 ? 1 : tabs - 1)) % tabs;
            }
            if (!pick.ready && (pressed & 12) != 0) {
                arte_loadouts_[{static_cast<int>(port), pick.character, pick.loadout}] = pick.slots;
                pick.loadout = (pick.loadout + ((pressed & 8) != 0 ? 1 : 2)) % 3;
                if (const auto saved = arte_loadouts_.find({static_cast<int>(port), pick.character, pick.loadout});
                    saved != arte_loadouts_.end()) {
                    pick.slots = saved->second;
                }
            }
        }
        for (const SelectAction action : local_vs_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            if (pick.ready) {
                if (action == SelectAction::Back) pick.ready = false;
                continue;
            }
            if (action == SelectAction::Up) {
                pick.row = std::max(0, pick.row - 1);
            } else if (action == SelectAction::Down) {
                pick.row = std::min(first_slot + static_cast<int>(kArteSlots) - 1, pick.row + 1);
            } else if (action == SelectAction::Left || action == SelectAction::Right) {
                const int step = action == SelectAction::Right ? 1 : -1;
                if (pick.row == 0) {
                    pick.tab = (pick.tab + step + tabs) % tabs;
                    continue;
                }
                // The choices: none, then the character's artes (Ludger: the open tab's weapon).
                const std::vector<const ArteInfo*> list = artesFor(*arte_catalog_, pick.character, pick.tab);
                std::uint16_t& slot = pick.slots[static_cast<std::size_t>(pick.tab)][pick.row - first_slot];
                const auto at = std::find_if(list.begin(), list.end(),
                                             [&](const ArteInfo* arte) { return arte->attack == slot; });
                const int count = static_cast<int>(list.size()) + 1;
                const int index = at == list.end() ? 0 : static_cast<int>(at - list.begin()) + 1;
                const int next = (index + step + count) % count;
                slot = next == 0 ? 0 : list[static_cast<std::size_t>(next - 1)]->attack;
            } else if (action == SelectAction::Accept) {
                pick.ready = true;
            } else if (action == SelectAction::Back) {
                // Back to the fighters for both players; their picks stay.
                arte_select_.reset();
                if (local_vs_) local_vs_->unready();
                local_vs_inputs_ = {};
                logInfo("LOCALVS: back from the arte select to the fighters");
                return true;
            }
        }
    }
    if ((*arte_select_)[0].ready && (*arte_select_)[1].ready) {
        for (int player = 0; player < 2; ++player) {
            const ArtePick& pick = (*arte_select_)[static_cast<std::size_t>(player)];
            arte_loadouts_[{player, pick.character, pick.loadout}] = pick.slots;
            arte_last_loadout_[{player, pick.character}] = pick.loadout;
        }
        saveArteLoadouts();
        artes_chosen_ = *arte_select_;
        arte_select_.reset();
        local_vs_inputs_ = {};
        logInfo("LOCALVS: artes picked");
        return false;
    }
    std::array<ArteSelectHalf, 2> halves;
    for (std::size_t player = 0; player < 2; ++player) {
        const ArtePick& pick = (*arte_select_)[player];
        ArteSelectHalf& half = halves[player];
        half.fighter = std::format("{}  \xc2\xb7  Loadout {}", characterName(pick.character), pick.loadout + 1);
        half.tabs = pick.character == kLudger ? std::vector<std::string>{"Dual Swords", "Hammer", "Guns"}
                                              : std::vector<std::string>{"Artes", "L1 Artes"};
        half.tab = pick.tab;
        half.row = pick.row;
        half.ready = pick.ready;
        const auto& set = pick.slots[static_cast<std::size_t>(pick.tab)];
        for (std::size_t i = 0; i < kArteSlots; ++i) {
            if (const ArteInfo* arte = findArte(*arte_catalog_, pick.character, set[i])) {
                half.slots[i] = arte->name;
                half.tp[i] = arte->tp;
            } else if (set[i] != 0) {
                half.slots[i] = std::format("Arte {:#x}", set[i]);
            }
        }
    }
    const DialogButtons buttons = dialogButtons();
    drawArteSelect(halves, padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_);
    return true;
}

void DebugOverlay::writeChosenArtes() {
    if (!artes_chosen_) return;
    for (std::size_t player = 0; player < 2; ++player) {
        const ArtePick& pick = (*artes_chosen_)[player];
        std::vector<std::pair<std::uint32_t, std::uint32_t>> fields;
        const auto addSet = [&](std::uint32_t base, const std::array<std::uint16_t, kArteSlots>& slots) {
            for (std::uint32_t i = 0; i < 4; ++i) fields.emplace_back(base + 4 * i, slots[i]);
            // A shortcut with an arte gets type 9; an emptied one that held an arte is cleared, and one that holds
            // something else (an item) is left as it is.
            const auto types = readCharacterWords(pick.character, base + kStickTypes, 4);
            for (std::uint32_t i = 0; i < 4; ++i) {
                const std::uint16_t arte = slots[4 + i];
                const bool held_arte = types && i < types->size() && (*types)[i] == kStickArte;
                if (arte != 0) {
                    fields.emplace_back(base + kStickTypes + 4 * i, kStickArte);
                    fields.emplace_back(base + kStickIds + 4 * i, arte);
                } else if (held_arte) {
                    fields.emplace_back(base + kStickTypes + 4 * i, 0u);
                    fields.emplace_back(base + kStickIds + 4 * i, 0u);
                }
            }
        };
        if (pick.character == kLudger) {
            for (std::size_t set = 0; set < kLudgerWeaponCount; ++set) {
                addSet(ludgerArteSet(static_cast<LudgerWeapon>(set)) + 4, pick.slots[set]);
            }
        }
        // The active set: what the weapon in hand uses (Ludger starts with his dual swords). Everyone else also has
        // the L1 set (Balanced Ludger fights without L1 artes).
        addSet(kActiveArteSet + 4, pick.slots[0]);
        if (pick.character != kLudger) addSet(kActiveArteSet + 4 + kL1Offset, pick.slots[1]);
        const bool ok = writeCharacterFields(pick.character, fields, false);
        logInfo("LOCALVS: P{} artes {}: {:#x} {:#x} {:#x} {:#x}", player + 1, ok ? "set" : "NOT set", pick.slots[0][0],
                pick.slots[0][1], pick.slots[0][2], pick.slots[0][3]);
    }
    artes_chosen_.reset();
}

void DebugOverlay::updateTrainingMenu() {
    // Whichever way the page closes this call, the opponent picked on it takes over then.
    struct ApplyOnClose {
        DebugOverlay& self;
        bool was_open;
        ~ApplyOnClose() {
            if (was_open && !self.training_menu_ && pvpTrainingBehaviour() != self.training_menu_behaviour_) {
                setPvpTrainingBehaviour(self.training_menu_behaviour_);
            }
        }
    } apply_on_close{*this, training_menu_.has_value()};
    const bool asked = takeTrainingMenuRequest();
    const bool can_open = training_duel_ && versus_duel_ && pvpInBattle() && rematch_open_ == false;
    if (training_menu_ && (!can_open || asked)) {
        // Closed by a second hold, or the duel ended under it.
        training_menu_.reset();
        if (!round_holds_pad_) setPadHeldByOverlay(false);
        logInfo("TRAINING: settings page closed");
        return;
    }
    if (!training_menu_) {
        if (!asked || !can_open) return;
        training_menu_ = 0;
        training_menu_behaviour_ = pvpTrainingBehaviour();
        local_vs_inputs_ = {};
        setPadHeldByOverlay(true);  // the fighters stand still while the page is up
        logInfo("TRAINING: settings page open (Select held)");
    }
    constexpr std::array<const char*, 4> kControlNames = {"Dummy", "CPU", "Run away (WIP)", "Player 2"};
    constexpr std::array<const char*, 2> kStanceNames = {"Stand", "Jump"};
    constexpr std::array<const char*, 3> kGuardNames = {"Off", "Always", "After first hit"};
    constexpr std::array<const char*, 3> kDodgeNames = {"Off", "After first hit", "After guard"};
    constexpr std::array<std::uint32_t, 3> kDodgeCounts = {1, 2, 3};
    constexpr std::array<const char*, 3> kRecoverNames = {"Opponent", "Both", "Off"};
    const auto onOff = [](bool on) { return std::string(on ? "On" : "Off"); };
    const auto indexOf = [](const auto& list, std::uint32_t value) {
        const auto at = std::find(list.begin(), list.end(), value);
        return at == list.end() ? 0 : static_cast<int>(at - list.begin());
    };
    enum Row {
        Control,
        Stance,
        Guard,
        Dodge,
        DodgeCount,
        AirTech,
        Recover,
        EvenStats,
        P1Hp,
        P2Hp,
        Damage,
        MaxTp,
        InfiniteTp,
        AcRefill,
        MaxAc,
        Reset,
        Artes,
        Close,
        RowCount
    };
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    for (std::uint32_t port = 0; port < 2 && training_menu_; ++port) {
        for (const SelectAction action : local_vs_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            int& row = *training_menu_;
            if (action == SelectAction::Up) {
                row = (row + RowCount - 1) % RowCount;
            } else if (action == SelectAction::Down) {
                row = (row + 1) % RowCount;
            } else if (action == SelectAction::Left || action == SelectAction::Right) {
                const int step = action == SelectAction::Right ? 1 : -1;
                const auto cycle = [step](int index, std::size_t count) {
                    return static_cast<std::size_t>((index + step + static_cast<int>(count)) % static_cast<int>(count));
                };
                switch (row) {
                    case Control:
                        training_menu_behaviour_ = static_cast<std::uint32_t>(
                                cycle(static_cast<int>(std::min<std::uint32_t>(training_menu_behaviour_, 3)), 4));
                        break;
                    case Stance:
                        setTrainingStance(static_cast<std::uint32_t>(
                                cycle(static_cast<int>(std::min<std::uint32_t>(trainingStance(), 1)), 2)));
                        break;
                    case Dodge:
                        setTrainingDodge(static_cast<std::uint32_t>(
                                cycle(static_cast<int>(std::min<std::uint32_t>(trainingDodge(), 2)), 3)));
                        break;
                    case DodgeCount:
                        setTrainingDodgeCount(
                                kDodgeCounts[cycle(indexOf(kDodgeCounts, trainingDodgeCount()), kDodgeCounts.size())]);
                        break;
                    case Guard:
                        setTrainingGuard(static_cast<std::uint32_t>(
                                cycle(static_cast<int>(std::min<std::uint32_t>(trainingGuard(), 2)), 3)));
                        break;
                    case AirTech: setTrainingAirTech(!trainingAirTech()); break;
                    case Recover:
                        setPvpTrainingRecover(static_cast<std::uint32_t>(
                                cycle(static_cast<int>(std::min<std::uint32_t>(pvpTrainingRecover(), 2)), 3)));
                        break;
                    case EvenStats: setPvpEvenStats(!pvpEvenStats()); break;
                    case P1Hp:
                    case P2Hp: {
                        const int player = row == P1Hp ? 0 : 1;
                        setTrainingHpLimit(player,
                                           kLocalVsHpLimits[cycle(indexOf(kLocalVsHpLimits, trainingHpLimit(player)),
                                                                  kLocalVsHpLimits.size())]);
                        break;
                    }
                    case Damage:
                        setPvpDamagePercent(kLocalVsDamagePercents[cycle(
                                indexOf(kLocalVsDamagePercents, pvpDamagePercent()), kLocalVsDamagePercents.size())]);
                        break;
                    case InfiniteTp: setPvpInfiniteTp(!pvpInfiniteTp()); break;
                    case MaxAc: {
                        // The AC choices, then "Save": no AC rule, the fighters' own AC (the AC Limit switch off).
                        const int count = static_cast<int>(kTrainingMaxAcChoices.size()) + 1;
                        const int at = pvpAcLimit() ? indexOf(kTrainingMaxAcChoices, trainingMaxAc()) : count - 1;
                        const auto next = static_cast<std::size_t>((at + step + count) % count);
                        setPvpAcLimit(next < kTrainingMaxAcChoices.size());
                        if (next < kTrainingMaxAcChoices.size()) setTrainingMaxAc(kTrainingMaxAcChoices[next]);
                        break;
                    }
                    case AcRefill: setTrainingInstantAc(!trainingInstantAc()); break;
                    case MaxTp:
                        setTrainingMaxTp(kTrainingMaxTpChoices[cycle(indexOf(kTrainingMaxTpChoices, trainingMaxTp()),
                                                                     kTrainingMaxTpChoices.size())]);
                        break;
                    default: break;
                }
            } else if (action == SelectAction::Accept && row == Reset) {
                requestPvpPlaceBoth();
                requestPvpRoundReset();
                logInfo("TRAINING: settings page -> both back at their starts");
            } else if (action == SelectAction::Accept && row == Artes) {
                // The battle menu's artes page for player 1, as F8; this page closes for it.
                training_menu_.reset();
                if (!round_holds_pad_) setPadHeldByOverlay(false);
                requestPvpTrainingArtesMenu();
                logInfo("TRAINING: settings page -> artes menu");
                return;
            } else if (action == SelectAction::Back || (action == SelectAction::Accept && row == Close)) {
                training_menu_.reset();
                if (!round_holds_pad_) setPadHeldByOverlay(false);
                logInfo("TRAINING: settings page closed");
                return;
            }
        }
    }
    if (!training_menu_) return;
    const std::uint32_t max_ac = trainingMaxAc();
    // The dummy's rows do nothing while the CPU or player 2 controls the opponent.
    const bool dummy = training_menu_behaviour_ == kTrainingStand;
    const auto dummyOnly = [dummy](std::string value) { return dummy ? value : value + " (Dummy only)"; };
    const auto hpText = [](std::uint32_t limit) { return limit == 0 ? std::string("Full") : std::to_string(limit); };
    const std::vector<std::pair<std::string, std::string>> rows = {
            {"Control", kControlNames[std::min<std::uint32_t>(training_menu_behaviour_, 3)]},
            {"Stance", dummyOnly(kStanceNames[std::min<std::uint32_t>(trainingStance(), 1)])},
            {"Guard", dummyOnly(kGuardNames[std::min<std::uint32_t>(trainingGuard(), 2)])},
            {"Dodge", dummyOnly(kDodgeNames[std::min<std::uint32_t>(trainingDodge(), 2)])},
            {"Dodge Count", dummyOnly(std::to_string(trainingDodgeCount()))},
            {"Air Tech", dummyOnly(onOff(trainingAirTech()))},
            {"Recover HP", kRecoverNames[std::min<std::uint32_t>(pvpTrainingRecover(), 2)]},
            {"Even Stats", onOff(pvpEvenStats())},
            {"P1 HP", hpText(trainingHpLimit(0))},
            {"P2 HP", hpText(trainingHpLimit(1))},
            {"Damage", std::format("{}%", pvpDamagePercent())},
            {"Max TP", std::to_string(trainingMaxTp())},
            {"Infinite TP", onOff(pvpInfiniteTp())},
            {"AC Refill", trainingInstantAc() ? std::string("Instant") : std::string("Standard")},
            {"Max AC", !pvpAcLimit() ? std::string("Save's own")
                       : max_ac == 0 ? std::string("Infinite")
                                     : std::to_string(max_ac)},
            {"Reset positions", ""},
            {"Artes", ""},
            {"Close", ""},
    };
    const DialogButtons buttons = dialogButtons();
    drawTrainingMenu(rows, *training_menu_, padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_);
}

bool DebugOverlay::updateRoundsPrompt() {
    if (!rounds_prompt_) return false;
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    for (std::uint32_t port = 0; port < 2; ++port) {
        for (const SelectAction action : local_vs_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            if (action == SelectAction::Up || action == SelectAction::Down) {
                *rounds_prompt_ ^= 1;
            } else if (action == SelectAction::Back) {
                logInfo("LOCALVS: left from the rounds prompt");
                rounds_prompt_.reset();
                closeLocalVs();
                return true;
            } else if (action == SelectAction::Accept) {
                local_vs_rounds_to_win_ = *rounds_prompt_ == 1 ? 2u : 3u;
                logInfo("LOCALVS: best of {}", local_vs_rounds_to_win_ * 2 - 1);
                rounds_prompt_.reset();
                local_vs_inputs_ = {};  // the button that answered acts on the fighters only after a new press
                return false;
            }
        }
    }
    const DialogButtons buttons = dialogButtons();
    drawRoundsPrompt(*rounds_prompt_, padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_);
    return true;
}

bool DebugOverlay::updateLocalVsRules() {
    if (!local_vs_rules_) return false;
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    std::optional<RulesChoice> choice;
    for (std::uint32_t port = 0; port < 2 && !choice; ++port) {
        for (const SelectAction action : local_vs_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            choice = local_vs_rules_->apply(action);
            if (choice) break;
        }
    }
    if (choice == RulesChoice::Back) {
        logInfo("LOCALVS: left from the rules");
        closeLocalVs();
        return true;
    }
    if (choice == RulesChoice::Continue) {
        const LocalVsRuleValues& rules = local_vs_rules_->values();
        local_vs_rounds_to_win_ = rules.rounds_to_win;
        setPvpEvenStats(rules.even_stats);
        setPvpHpLimit(rules.hp_limit);
        setPvpDamagePercent(rules.damage_percent);
        setPvpInfiniteTp(rules.infinite_tp);
        setPvpAcLimit(rules.ac_limit);
        logInfo("LOCALVS: rules: best of {}, even stats {}, HP {}, damage {}%, TP {}, AC {}",
                rules.rounds_to_win * 2 - 1, rules.even_stats ? "on" : "off", rules.hp_limit, rules.damage_percent,
                rules.infinite_tp ? "infinite" : "normal", rules.ac_limit ? "balance" : "chaos");
        local_vs_rules_.reset();
        local_vs_inputs_ = {};  // the button that pressed Continue acts on the character select only after a new press
        return false;
    }
    const DialogButtons buttons = dialogButtons();
    drawLocalVsRules(*local_vs_rules_, padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_);
    return true;
}

void DebugOverlay::applyLocalVsDefaults() {
    // Full HP, 100% damage, normal TP, the AC limit on, no even stats (RaeveinFG, 2026-12-20). The rounds are asked
    // first: Best of 5 is the default (online is always Best of 5), Best of 3 the short match. The prompt starts on
    // the last answer.
    rounds_prompt_ = local_vs_rounds_to_win_ == 2 ? 1 : 0;
    setPvpEvenStats(false);
    setPvpHpLimit(0);
    setPvpDamagePercent(100);
    setPvpInfiniteTp(false);
    setPvpAcLimit(true);
    logInfo("LOCALVS: rules: even stats off, full HP, damage 100%, TP normal, AC balance");
}

void DebugOverlay::applyTrainingDefaults() {
    // The opponent and HP recovery stay as the F2 window last left them.
    training_values_.behaviour = static_cast<TrainingBehaviour>(pvpTrainingBehaviour());
    training_values_.recover = static_cast<TrainingRecover>(pvpTrainingRecover());
    training_behaviour_ = training_values_.behaviour;
    // Plain rules to start from: full HP, normal damage and TP, the AC limit on. The F2 window changes them in the
    // duel.
    setPvpEvenStats(false);
    setPvpHpLimit(0);
    setPvpDamagePercent(100);
    setPvpInfiniteTp(false);
    setPvpAcLimit(true);
    setPvpTrainingRecover(static_cast<std::uint32_t>(training_values_.recover));
    logInfo("TRAINING: opponent {}, recover HP {}", trainingBehaviourName(training_behaviour_),
            trainingRecoverName(training_values_.recover));
}

bool DebugOverlay::updateTrainingSetup() {
    if (!training_setup_) return false;
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    std::optional<RulesChoice> choice;
    for (std::uint32_t port = 0; port < 2 && !choice; ++port) {
        for (const SelectAction action : local_vs_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            choice = training_setup_->apply(action);
            if (choice) break;
        }
    }
    if (choice == RulesChoice::Back) {
        logInfo("TRAINING: left from the setup");
        training_ = false;
        closeLocalVs();
        return true;
    }
    if (choice == RulesChoice::Continue) {
        training_values_ = training_setup_->values();
        applyTrainingDefaults();
        training_setup_.reset();
        local_vs_inputs_ = {};  // the button that pressed Continue acts on the character select only after a new press
        return false;
    }
    const DialogButtons buttons = dialogButtons();
    drawTrainingSetup(*training_setup_, padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_);
    return true;
}

void DebugOverlay::checkTrainingShortcuts() {
    // The game's battle menu lets a shortcut make an ally use their arte (RaeveinFG, 2026-12-20). A duel has no
    // ally, so such a slot does nothing; tell the player. Ludger's sets are per weapon and written only by the arte
    // page, so only the active set is read. Type words other than 0 and 9 (an arte of one's own) count as foreign;
    // every change is logged with its words so the ally encoding can be confirmed.
    const auto now = std::chrono::steady_clock::now();
    if (now - training_shortcut_checked_ < std::chrono::milliseconds(500)) return;
    training_shortcut_checked_ = now;
    constexpr std::array<const char*, 4> kStick = {"Up", "Left", "Right", "Down"};
    std::array<std::uint32_t, 16> words{};
    std::optional<std::string> warning;
    for (std::uint32_t half = 0; half < 2; ++half) {
        const std::uint32_t base = kActiveArteSet + 4 + half * kL1Offset;
        const auto types = readCharacterWords(training_p1_character_, base + kStickTypes, 4);
        const auto ids = readCharacterWords(training_p1_character_, base + kStickIds, 4);
        if (!types || !ids) return;
        for (std::size_t i = 0; i < 4 && i < types->size() && i < ids->size(); ++i) {
            words[half * 8 + i] = (*types)[i];
            words[half * 8 + 4 + i] = (*ids)[i];
            if (!warning && (*types)[i] != 0u && (*types)[i] != kStickArte) {
                warning = std::format("{}Right stick {} is set to an ally's arte: it does nothing in a duel",
                                      half == 1 ? "L1 + " : "", kStick[i]);
            }
        }
    }
    if (words != training_shortcut_words_) {
        training_shortcut_words_ = words;
        logInfo("TRAINING: shortcuts types {:x} {:x} {:x} {:x} ids {:x} {:x} {:x} {:x} / L1 types {:x} {:x} {:x} {:x} "
                "ids {:x} {:x} {:x} {:x}",
                words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7], words[8], words[9],
                words[10], words[11], words[12], words[13], words[14], words[15]);
    }
    training_shortcut_warning_ = std::move(warning);
}

void DebugOverlay::applyTrainingStrategy(bool run_away) {
    // Run away: the opponent's third Strategy category (record +0x4680; +0x4678 holds eight, one per category) set
    // to "Be Careful" (18: keep your distance below 75% HP; snapshot diff, RaeveinFG, 2026-12-20). The player's own
    // choice is put back when the option changes or the duel ends, so the save keeps it.
    constexpr std::uint32_t kStrategyDistance = 0x4680;
    constexpr std::uint32_t kBeCareful = 18;
    if (run_away && !training_strategy_saved_) {
        const auto words = readCharacterWords(training_p2_character_, kStrategyDistance, 1);
        if (!words || words->empty()) return;
        training_strategy_saved_ = (*words)[0];
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 1> fields{{{kStrategyDistance, kBeCareful}}};
        writeCharacterFields(training_p2_character_, fields, false);
        logInfo("TRAINING: run away, Strategy {} -> {}", *training_strategy_saved_, kBeCareful);
    } else if (!run_away && training_strategy_saved_) {
        const std::array<std::pair<std::uint32_t, std::uint32_t>, 1> fields{
                {{kStrategyDistance, *training_strategy_saved_}}};
        writeCharacterFields(training_p2_character_, fields, false);
        logInfo("TRAINING: Strategy back to {}", *training_strategy_saved_);
        training_strategy_saved_.reset();
    }
}

void DebugOverlay::updateTrainingInput() {
    // F7 or the pad's touchpad click.
    const bool reset = training_reset_.exchange(false, std::memory_order_relaxed) | takePvpTrainingReset();
    const bool artes = takePvpTrainingArtesMenu();
    if (!training_duel_) return;
    if (artes && !training_artes_started_) {
        training_artes_started_ = std::chrono::steady_clock::now();
        logInfo("TRAINING: artes menu requested");
    }
    if (training_artes_started_) {
        // Triangle opens the battle menu. Its cursor stays where it was last (Items, say), so Up moves it to Artes
        // at the top, the confirm button opens that page and a second confirm opens its arte list. The menu takes input
        // only after its opening animation, so each step waits; each press is held 150 ms. Player 1's pad is ignored
        // meanwhile.
        using std::chrono::milliseconds;
        const auto at = std::chrono::steady_clock::now() - *training_artes_started_;
        const std::uint16_t confirm = dialogButtons().enter == PadButton::Circle ? 0x20 : 0x40;  // digital2
        constexpr std::uint16_t kTriangle = 0x10;                                                // digital2
        constexpr std::uint16_t kUp = 0x10;                                                      // digital1
        if (at < milliseconds(150)) {
            setPadScriptHeld(0, 0, kTriangle);
        } else if (at < milliseconds(1000)) {
            setPadScriptHeld(0, 0, 0);
        } else if (at < milliseconds(1150)) {
            setPadScriptHeld(0, kUp, 0);
        } else if (at < milliseconds(1450)) {
            setPadScriptHeld(0, 0, 0);
        } else if (at < milliseconds(1600)) {
            setPadScriptHeld(0, 0, confirm);
        } else if (at < milliseconds(2000)) {
            setPadScriptHeld(0, 0, 0);
        } else if (at < milliseconds(2150)) {
            setPadScriptHeld(0, 0, confirm);
        } else {
            setPadScriptOn(0, 0, 0);
            training_artes_started_.reset();
        }
    }
    checkTrainingShortcuts();
    if (reset) {
        // The rematch's move: player 2 at the arena enemy's start, player 1 at their own, facing each other; the
        // round reset revives and refills both.
        requestPvpPlaceBoth();
        requestPvpRoundReset();
        logInfo("TRAINING: F7 -> both back at their starts");
    }
    // The F2 window's Opponent row changed it (CPU moves the opponent to controller index 3 from the next actor
    // update on).
    if (const auto wanted = static_cast<TrainingBehaviour>(pvpTrainingBehaviour()); wanted != training_behaviour_) {
        training_behaviour_ = wanted;
        setPadScriptOn(1, 0, 0);
        setPadScriptStick(1, std::nullopt);
        training_switched_at_ = std::chrono::steady_clock::now();
        logInfo("TRAINING: opponent -> {}", trainingBehaviourName(training_behaviour_));
    }
    applyTrainingStrategy(versus_duel_ && training_behaviour_ == TrainingBehaviour::RunAway);
    if (!versus_duel_) {
        training_duel_ = false;
        training_ = false;
        if (training_artes_started_) {
            setPadScriptOn(0, 0, 0);
            training_artes_started_.reset();
        }  // the Local VS key opens Local VS again, not training
        setPvpTraining(false, kTrainingStand);
        setPadScriptOn(1, 0, 0);
        setPadScriptStick(1, std::nullopt);
        logInfo("TRAINING: duel over, player 2's port given back");
        return;
    }
    // After a hit: Guard after hit holds guard for kGuardHold after the last hit that cost HP. Blocked hits cost
    // none, so they do not extend it; 1 s dropped guard in a blocked string, 2.5 s was too long (RaeveinFG,
    // 2026-12-20). Air Tech taps guard while the opponent is off the ground (guard in the air is the game's air
    // recovery; the game decides whether the launch can be teched), so a combo that leaves a window shows as a tech.
    constexpr std::int64_t kGuardHold = 1500;
    constexpr std::int64_t kTechWindow = 6000;  // a long launch can keep the dummy up for seconds
    const std::int64_t now_ms = trainingClockMs();
    const std::int64_t since_hit = trainingDummyHitMs() == 0 ? kTechWindow : now_ms - trainingDummyHitMs();
    const bool teching = trainingAirTech() && trainingDummyAirborne() && since_hit < kTechWindow;
    if (training_behaviour_ == TrainingBehaviour::Stand) {
        const std::uint32_t guard_mode = trainingGuard();
        bool guard =
                guard_mode == kTrainingGuardAlways || (guard_mode == kTrainingGuardAfterHit && since_hit < kGuardHold);
        // Jump: guard + left stick up (the game's jump) for 200 ms every 1.5 s, not while being hit. Not the d-pad:
        // d-pad Up is the link button, and it linked the dummy to player 1 under the partner AI (2026-12-20).
        const bool jump = trainingStance() == kTrainingStanceJump && since_hit >= kGuardHold && now_ms % 1500 < 200;
        if (jump) guard = true;
        if (teching) guard = (now_ms / 34) % 2 == 0;  // pressed 34 ms, released 34 ms (about two frames each)
        std::optional<std::pair<std::uint8_t, std::uint8_t>> stick;
        if (jump && !teching) stick = std::pair<std::uint8_t, std::uint8_t>{0x80, 0x00};
        // Dodge: guard + a flick away from player 1 is the game's backstep. Away is told from world x, the line the
        // duel starts the fighters on.
        constexpr bool kAwayRight = false;  // world +x away = stick left (checked in game, 2026-12-20)
        // Dodge: hit stun (After first hit) or a block (After guard) arms it for the Dodge Count backsteps. A flick is
        // sent while armed and the dummy can act (standing, guarding, or just out of a backstep); it counts once the
        // backstep state shows, and the next waits for that backstep to end. 0.8 s without one gives up.
        const std::uint32_t action = trainingDummyAction();
        const bool trigger = (trainingDodge() == kTrainingDodgeAfterHit && action == kDummyHitStun) ||
                             (trainingDodge() == kTrainingDodgeAfterGuard && action == kDummyBlocking);
        if (trigger) {
            dodges_left_ = static_cast<int>(trainingDodgeCount());
            dodge_armed_at_ = now_ms;
            dodge_stepping_ = false;
        } else if (dodges_left_ > 0) {
            if (action == kDummyBackstep) {
                if (!dodge_stepping_) --dodges_left_;
                dodge_stepping_ = true;
                dodge_armed_at_ = now_ms;
            } else {
                dodge_stepping_ = false;
                const bool can_act = action == kDummyStanding || action == kDummyGuarding || action == kDummyAfterStep;
                if (now_ms - dodge_armed_at_ > 800) {
                    dodges_left_ = 0;
                } else if (can_act && !trainingDummyAirborne() && !teching) {
                    // A flick: the game backsteps on the stick going from centre to away with guard held, not on
                    // a held direction, so 50 ms away and 50 ms centred until the backstep shows.
                    guard = true;
                    if ((now_ms / 50) % 2 == 0) {
                        const bool right = (trainingDummyAway() > 0) == kAwayRight;
                        stick = std::pair<std::uint8_t, std::uint8_t>{right ? 0xff : 0x00, 0x80};
                    }
                }
            }
        }
        setPadScriptStick(1, stick);
        setPadScriptHeld(1, 0, guard ? kTrainingGuardButton : 0);
    }
    // CPU and Run away: controller index 3, the game's AI plays the opponent. Player 2: no script, controller 2.
}

void DebugOverlay::openLocalVsSelect() {
    // Not during a battle: Ready would queue a second battle on top of the running one, and the game
    // freezes in the battle transition.
    local_vs_.emplace();
    local_vs_->setWeapons(loadLocalVsWeapons());
    local_vs_inputs_ = {};  // buttons still down from the game act only after a new press
    local_vs_status_.clear();
    if (training_) {
        // Training goes straight to the fighters (RaeveinFG, 2026-12-20): the opponent and HP recovery are
        // set in the duel's F2 window, starting from the last values used.
        applyTrainingDefaults();
    } else {
        // Local VS goes straight to the fighters too: the character versions decide stats, TP and AC now.
        applyLocalVsDefaults();
    }
    local_vs_open_.store(true, std::memory_order_relaxed);
    setPadHeldByOverlay(true);
}

void DebugOverlay::updateFieldSelect() {
    // Select held in the field (cellPadGetData asks): the Versus menu opens as with F6. Ignored in a battle or while a
    // Versus screen is already up.
    if (!takeVersusMenuRequest()) return;
    if (!versusMode() || pvpInBattle() || local_vs_ || field_entry_ || versus_duel_) return;
    local_vs_toggle_.store(true, std::memory_order_relaxed);
    logInfo("VERSUS: Select held in the field, Versus menu");
}

void DebugOverlay::updateLocalVs() {
    // After a forfeit the players go back to the fighter select once the field is back (2026-12-20).
    if (forfeit_return_ && !local_vs_ && !versus_duel_ && versusMode() && !pvpInBattle()) {
        forfeit_return_ = false;
        logInfo("LOCALVS: back to the fighter select after the forfeit");
        openLocalVsSelect();
    }
    if (local_vs_toggle_.exchange(false, std::memory_order_relaxed)) {
        if (local_vs_) {
            closeLocalVs();
        } else if (field_entry_) {
            // F6 again while the field menu is up closes it.
            field_entry_ = false;
            local_vs_open_.store(false, std::memory_order_relaxed);
        } else if (versusMode() && !pvpInBattle() && !field_entry_picked_) {
            // F6 in the field: the Versus menu first (Local VS or Training), drawn by updateVersusEntry.
            field_entry_ = true;
            local_vs_open_.store(true, std::memory_order_relaxed);
        } else if (versusMode() && !pvpInBattle()) {
            field_entry_picked_ = false;
            openLocalVsSelect();
        } else {
            local_vs_open_.store(false, std::memory_order_relaxed);
        }
    }
    if (!local_vs_) return;
    if (updateTrainingSetup()) return;
    pollArteCatalog();
    if (updateRoundsPrompt()) return;
    if (updateLocalVsRules()) return;
    if (updateArteSelect()) return;

    // Each pad drives its own half: port 0 is P1, port 1 is P2 (--multi-pad order). The game sees neither while
    // the screen is up.
    const std::array<SelectSample, 2> samples = sampleSelectPads();
    for (std::uint32_t port = 0; port < 2; ++port) {
        for (const SelectAction action : local_vs_inputs_[port].update(samples[port], SelectInput::Clock::now())) {
            if (!training_) {
                local_vs_->apply(static_cast<int>(port), action);
                continue;
            }
            // Training: either pad picks player 1's fighter, then the opponent. Back on the opponent's top row
            // takes player 1 out of ready instead of leaving the screen.
            const PlayerPick& opponent = local_vs_->pick(1);
            if (!local_vs_->pick(0).ready) {
                local_vs_->apply(0, action);
            } else if (action == SelectAction::Back && !opponent.ready && opponent.row == SelectRow::Character) {
                local_vs_->apply(0, action);
            } else {
                local_vs_->apply(1, action);
            }
        }
    }

    if (local_vs_->cancelled()) {
        // Back from the top row returns to the rules; the picks are kept for when the players come back.
        local_vs_->resume();
        if (training_) {
            // No setup screen before the fighters: Back from the top row leaves Training.
            logInfo("TRAINING: left from the fighter select");
            training_ = false;
            closeLocalVs();
        } else {
            // Back from the top row returns to the rounds prompt; Back there leaves Local VS.
            logInfo("LOCALVS: back to the rounds prompt");
            rounds_prompt_ = local_vs_rounds_to_win_ == 2 ? 1 : 0;
        }
        local_vs_inputs_ = {};
        return;
    }
    local_vs_->tick(LocalVsModel::Clock::now());
    if (local_vs_->started()) {
        // The artes are set between the fighters and the match (Training too: P1 sets theirs, RaeveinFG).
        if (!artes_chosen_ && openArteSelect(*local_vs_)) return;
        if (const std::optional<std::string> error = applyLocalVsPicks(*local_vs_)) {
            // Keep the picks; both players stay on the screen, no longer ready, and can try again.
            local_vs_status_ = *error;
            local_vs_->unready();
            artes_chosen_.reset();
        } else {
            writeChosenArtes();
            // Straight into the duel: the game's own start-battle command takes the fighters to the arena, and
            // the match starts there by itself. The HUD keeps the renderer drawing through the load.
            if (versusMode()) {
                // A new duel starts from nothing: no match or score left from the last one.
                endPvpMatch();
                resetPvpScore();
                rematch_declined_ = false;
                flee_finished_seen_ = false;
                party_restore_pending_ = trimLocalVsParty();
                party_battle_seen_ = false;
                requestBattle(kLocalVsBattle);
                setPvpLocalVsBattle(true);
                // The arena's enemy is frozen and its logic position (hits, lock-on) kept below the arena from its
                // first frame; the match would do both only a second later.
                setPvpFreeze(true);
                setPvpHideEnemies(true);
                // Local VS rounds restart from the start positions, so the winner does not need to back off; the
                // trainer keeps its own setting.
                setPvpBackOff(false);
                auto_match_pending_ = true;
                versus_duel_ = true;
                setPvpLocalVsDuel(true);
                setPvpTraining(training_, static_cast<std::uint32_t>(training_behaviour_));
                training_duel_ = training_;
                training_p1_character_ = local_vs_->pick(0).character;
                training_p2_character_ = local_vs_->pick(1).character;
                training_shortcut_warning_.reset();
                versus_duel_seen_ = false;
                resetVersusTopBar();
                auto_match_battle_since_.reset();
                hud_visible_.store(true, std::memory_order_relaxed);
            }
            closeLocalVs();
            return;
        }
    }
    const DialogButtons buttons = dialogButtons();
    drawLocalVsScreen(*local_vs_, training_ ? 0u : local_vs_rounds_to_win_, local_vs_status_,
                      padButtonName(buttons.enter), padButtonName(buttons.back), local_vs_fonts_);
}

void DebugOverlay::record(VkCommandBuffer cmd, const Presenter::Target& target) {
    if (failed()) return;
    if (!initialized_.load(std::memory_order_acquire)) {
        if (target.view == VK_NULL_HANDLE || !initialize(target)) return;
    } else if (target.format != color_format_) {
        logOnce("overlay-format", "tox2: overlay: surface format changed, overlay skipped for that image");
        return;
    }

    const auto now = FrameStatsHistory::Clock::now();
    state_.refresh(sources_, now);

    ImGuiContextScope scope(imgui_);
    updateFaces(cmd);
    ImGuiIO& io = ImGui::GetIO();
    if (overlay_platform::usesPointCoordinates()) {
        io.DisplaySize = ImVec2(static_cast<float>(target.width) / scale_, static_cast<float>(target.height) / scale_);
        io.DisplayFramebufferScale = ImVec2(scale_, scale_);
    } else {
        io.DisplaySize = ImVec2(static_cast<float>(target.width), static_cast<float>(target.height));
    }
    // The platform backend's NewFrame is not used: the Win32 one's key workaround calls GetKeyState on the
    // calling thread, which would report every key up here and release Shift and Ctrl each frame.
    io.DeltaTime = last_frame_time_.time_since_epoch().count() == 0
                           ? kFirstDeltaTime
                           : std::clamp(std::chrono::duration<float>(now - last_frame_time_).count(), kMinDeltaTime,
                                        kMaxDeltaTime);
    last_frame_time_ = now;

    // The match state is changed here, on the renderer's thread, where the PvP window changes it too.
    if (match_toggle_.exchange(false, std::memory_order_relaxed)) togglePvpMatch();
    if (party_restore_pending_) {
        if (pvpInBattle()) {
            party_battle_seen_ = true;
        } else if (party_battle_seen_ && !versus_duel_) {  // after the duel's own 2 s check
            restoreLocalVsParty();
            party_restore_pending_ = false;
        }
    }
    if (versus_duel_) {
        // The battle counts as over once the fighters are gone for a while. The battle menu also hides them (the
        // actors stop while it is open), and setting up artes there can take minutes, so without a declined
        // rematch (whose flee is the only way a Versus battle ends) the wait is long. While the flee runs it is
        // never over by this check. The match settings stay out of the field afterwards: they belong before the
        // battle.
        const auto kOver = rematch_declined_ ? std::chrono::seconds(10) : std::chrono::seconds(900);
        const auto clock_now = std::chrono::steady_clock::now();
        // A finished flee ends the Versus battle as soon as the battle is gone, without the 10 s wait: a field battle
        // that starts right after (the leader landed near enemies) is then a normal one, with its menu, not the duel.
        // Ending it while the battle still ran (at the full flee bar) made player 2 an ally and woke the arena's
        // enemy (2026-12-20).
        // Training keeps the battle menu, so its flee is the player's own; it ends the duel the same way (2026-12-20:
        // without this the duel stayed on for 15 minutes and Select in the field did nothing).
        if (takePvpFleeFinished() && (rematch_declined_ || training_)) flee_finished_seen_ = true;
        if (flee_finished_seen_ && !pvpInBattle()) {
            logInfo("LOCALVS: the flee finished and the battle is gone, the Versus battle is over");
            flee_finished_seen_ = false;
            flee_started_.reset();
            setPadScript(0, 0);
            versus_duel_ = false;
            setPvpLocalVsDuel(false);
            versus_duel_gone_since_.reset();
            endPvpMatch();
            resetPvpScore();
            hud_visible_.store(false, std::memory_order_relaxed);
        } else if (pvpInBattle() || flee_started_) {
            if (pvpInBattle()) versus_duel_seen_ = true;
            versus_duel_gone_since_.reset();
        } else if (versus_duel_seen_) {
            if (!versus_duel_gone_since_) versus_duel_gone_since_ = clock_now;
            if (clock_now - *versus_duel_gone_since_ >= kOver) {
                versus_duel_ = false;
                setPvpLocalVsDuel(false);
                versus_duel_gone_since_.reset();
                endPvpMatch();
                resetPvpScore();
                hud_visible_.store(false, std::memory_order_relaxed);
            }
        }
    }
    if (auto_match_pending_) {
        // The actors appear when the battle loads; F3's start needs them in place, so wait a little longer.
        constexpr auto kSettle = std::chrono::seconds(1);
        if (!pvpInBattle()) {
            auto_match_battle_since_.reset();
        } else if (!auto_match_battle_since_) {
            auto_match_battle_since_ = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - *auto_match_battle_since_ >= kSettle) {
            startPvpMatch();
            // The match starts as best of 3 (the trainer's default); Local VS plays what its rules page set and
            // training never ends a set.
            setPvpRoundsToWin(training_duel_ ? kTrainingRoundsToWin : local_vs_rounds_to_win_);
            startRoundIntro();
            auto_match_pending_ = false;
            setPvpLocalVsBattle(false);
        }
    }
    updateRematch();
    updateTrainingInput();
    updateFlee();
    updateRoundFlow();
    updateTransformBlock();
    if (takePvpHudWanted()) hud_visible_.store(true, std::memory_order_relaxed);

    // The HUD takes mouse input too, so ImGui has to count as focused while only the HUD is up.
    const bool focused = anyVisible() || hudVisible();
    if (focused != hud_focus_) {
        hud_focus_ = focused;
        io.AddFocusEvent(focused);
    }

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (gameModeOpen()) {
        if (const int move = start_move_.exchange(0, std::memory_order_relaxed); move != 0) {
            start_highlight_ = std::clamp(start_highlight_ + move, 0, 1);
        }
        bool confirm = start_confirm_.exchange(false, std::memory_order_relaxed);
        // Both controllers can choose: up and down on the d-pad or a stick move, Cross or Circle picks. The pad
        // provider is set before the guest runs and the start screen draws only once the game flips, so the provider
        // is not replaced under this poll; its poll reads a snapshot and does not block.
        static DialogInput pad_inputs[2] = {DialogInput({PadButton::Cross, PadButton::Circle}),
                                            DialogInput({PadButton::Cross, PadButton::Circle})};
        for (std::uint32_t port = 0; port < 2; ++port) {
            const PadPortState pad = pollHostPad(port);
            const auto actions = pad_inputs[port].update(pad.connected ? padSampleFromState(pad) : PadSample{},
                                                         DialogInput::Clock::now());
            for (const DialogAction action : actions) {
                if (action == DialogAction::Up) start_highlight_ = 0;
                if (action == DialogAction::Down) start_highlight_ = 1;
                if (action == DialogAction::Accept || action == DialogAction::Back) confirm = true;
            }
        }
        if (const std::optional<GameMode> picked = drawStartScreen(start_highlight_, confirm)) {
            setGameMode(*picked);
            logInfo("tox2: game mode: {} (start screen)", *picked == GameMode::Versus ? "Versus" : "Vanilla");
        }
    }
    updateVersusEntry();
    updateFieldSelect();
    updateLocalVs();
    updateTrainingMenu();
    if (visible()) drawOverlayWindow(state_, sources_);
    if (pvpVisible()) {
        if (versusMode()) {
            drawPvpWindow();
        } else {
            drawTrainerWindow();
        }
    }
    if (versus_duel_) {
        // During the duel only its own bar, and not while the battle menu hides the fighters.
        // Training's battle menu (it hides the fighters, so pvpInBattle() is false): its arte page's L1 / R1 pages
        // list the allies' artes, and a shortcut set from them does nothing in a duel, which has no ally
        // (RaeveinFG, 2026-12-20). The note shows only on an ally's list, just
        // above the arte page's description box.
        if (training_duel_ && versus_duel_seen_ && !pvpInBattle()) {
            // The arte page's character: 0 player 1's own list, 1 and on an ally's (snapshot diff, 2026-12-20:
            // 0 on Jude's list, 1 on Ludger's, twice each). Not confirmed outside that one session, so each change
            // is logged.
            constexpr std::uint32_t kArtePageMember = 0x011ae08c;
            const std::optional<std::uint32_t> member = readGuestWord(kArtePageMember);
            static std::optional<std::uint32_t> logged_member;
            if (member != logged_member) {
                logged_member = member;
                logInfo("TRAINING: arte page member word {}", member ? std::to_string(*member) : "unreadable");
            }
            if (member.value_or(0) != 0u) {
                drawTrainingWarning("Pay attention to who is selected for your Artes tab", 612.0f);
            }
        }
        if (versus_duel_seen_ && pvpInBattle()) {
            drawVersusTopBar(rematch_declined_);
            if (const char* banner = roundBanner()) drawRoundBanner(banner);
            if (rematch_open_) drawRematchPrompt(rematch_choice_, rematch_locked_);
            if (training_duel_ && !pvpVisible() && !training_menu_) {  // the F2 window and the page show the same
                const bool lit = training_switched_at_ &&
                                 std::chrono::steady_clock::now() - *training_switched_at_ < std::chrono::seconds(2);
                drawTrainingLine(trainingOpponentText(training_behaviour_), lit);
            }
        }
    } else if (hudVisible()) {
        drawPvpHud(state_);
    }
    ImGui::Render();

    VkRenderingAttachmentInfo color{};
    color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color.imageView = target.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea = {{0, 0}, {target.width, target.height}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    vkCmdBeginRendering(cmd, &rendering);
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
    vkCmdEndRendering(cmd);
}

void DebugOverlay::destroyFaces() {
    setVersusFaces(0, 0, 0);
    if (faces_descriptor_ != VK_NULL_HANDLE) ImGui_ImplVulkan_RemoveTexture(faces_descriptor_);
    faces_descriptor_ = VK_NULL_HANDLE;
    if (faces_view_ != VK_NULL_HANDLE) vkDestroyImageView(context_.device(), faces_view_, nullptr);
    faces_view_ = VK_NULL_HANDLE;
    if (faces_sampler_ != VK_NULL_HANDLE) vkDestroySampler(context_.device(), faces_sampler_, nullptr);
    faces_sampler_ = VK_NULL_HANDLE;
    if (faces_image_ != VK_NULL_HANDLE) vmaDestroyImage(context_.allocator(), faces_image_, faces_allocation_);
    faces_image_ = VK_NULL_HANDLE;
    faces_allocation_ = nullptr;
    if (faces_staging_ != VK_NULL_HANDLE)
        vmaDestroyBuffer(context_.allocator(), faces_staging_, faces_staging_allocation_);
    faces_staging_ = VK_NULL_HANDLE;
    faces_staging_allocation_ = nullptr;
}

void DebugOverlay::updateFaces(VkCommandBuffer cmd) {
    if (faces_staging_ != VK_NULL_HANDLE && ++faces_staging_records_ > RsxRenderer::kFramesInFlight + 1) {
        vmaDestroyBuffer(context_.allocator(), faces_staging_, faces_staging_allocation_);
        faces_staging_ = VK_NULL_HANDLE;
        faces_staging_allocation_ = nullptr;
    }
    if (!faces_started_) {
        // The VFS is set up before the guest runs, so the install can be found by the time the overlay draws.
        const auto usrdir = gameUsrdir();
        faces_started_ = true;
        if (!usrdir) {
            logInfo("tox2: faces: no game install found, the HUD shows player tags");
            return;
        }
        faces_loading_ = std::async(std::launch::async, [dir = *usrdir] {
            std::optional<FaceAtlas> atlas = loadFaceAtlas(dir);
            if (!atlas) atlas = FaceAtlas{.width = kFaceAtlasWidth, .height = 0, .rgba = {}, .present = 0};
            const bool art = appendVersusHudArt(*atlas);
            if (atlas->present == 0 && !art) atlas.reset();
            return atlas;
        });
        return;
    }
    if (!faces_loading_.valid() || faces_loading_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return;
    }
    const std::optional<FaceAtlas> atlas = faces_loading_.get();
    if (!atlas) {
        logInfo("tox2: faces: the portraits could not be read, the HUD shows player tags");
        return;
    }

    VkImageCreateInfo image_info{};
    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent = {atlas->width, atlas->height, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo image_alloc{};
    image_alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkBufferCreateInfo buffer_info{};
    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.size = atlas->rgba.size();
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo buffer_alloc{};
    buffer_alloc.usage = VMA_MEMORY_USAGE_AUTO;
    buffer_alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo mapped{};
    VkSamplerCreateInfo sampler_info{};
    sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    bool ok = vmaCreateImage(context_.allocator(), &image_info, &image_alloc, &faces_image_, &faces_allocation_,
                             nullptr) == VK_SUCCESS;
    if (!ok) faces_image_ = VK_NULL_HANDLE;
    if (ok) {
        VkImageViewCreateInfo view_info{};
        view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view_info.image = faces_image_;
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
        view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ok = vkCreateImageView(context_.device(), &view_info, nullptr, &faces_view_) == VK_SUCCESS;
        if (!ok) faces_view_ = VK_NULL_HANDLE;  // not guaranteed to be reset on failure
    }
    if (ok) {
        ok = vkCreateSampler(context_.device(), &sampler_info, nullptr, &faces_sampler_) == VK_SUCCESS;
        if (!ok) faces_sampler_ = VK_NULL_HANDLE;
    }
    if (ok) {
        ok = vmaCreateBuffer(context_.allocator(), &buffer_info, &buffer_alloc, &faces_staging_,
                             &faces_staging_allocation_, &mapped) == VK_SUCCESS &&
             mapped.pMappedData != nullptr;
    }
    if (ok) {
        std::memcpy(mapped.pMappedData, atlas->rgba.data(), atlas->rgba.size());
        vmaFlushAllocation(context_.allocator(), faces_staging_allocation_, 0, VK_WHOLE_SIZE);
        g_first_vk_error.store(VK_SUCCESS);
        faces_descriptor_ =
                ImGui_ImplVulkan_AddTexture(faces_sampler_, faces_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        ok = g_first_vk_error.load() == VK_SUCCESS;
        if (!ok) faces_descriptor_ = VK_NULL_HANDLE;  // the allocation failed, so there is no set to free
    }
    if (!ok) {
        logWarn("tox2: faces: the face texture could not be created, the HUD shows player tags");
        destroyFaces();
        return;
    }

    auto barrier = [&](VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                       VkAccessFlags2 dst_access, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier2 info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        info.srcStageMask = src_stage;
        info.srcAccessMask = src_access;
        info.dstStageMask = dst_stage;
        info.dstAccessMask = dst_access;
        info.oldLayout = from;
        info.newLayout = to;
        info.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        info.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        info.image = faces_image_;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &info;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };
    barrier(VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {atlas->width, atlas->height, 1};
    vkCmdCopyBufferToImage(cmd, faces_staging_, faces_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    faces_staging_records_ = 0;
    setVersusFaces(reinterpret_cast<std::uint64_t>(faces_descriptor_), atlas->present, atlas->height);
    logInfo("tox2: faces: {} portraits loaded from the game install", std::popcount(atlas->present));
}

}  // namespace tox2

// Hidden development switch `--ui-state <tokens>`: opens a given screen for screenshots and
// manual checks without any mouse or keyboard input. Only honoured together with `--data-dir`,
// so it can never touch the normal profiles. It never starts a flow.
//
// Tokens (comma separated): demo, empty, node, link, settings[:tab], paper, compact,
// size:WxH (logical), dpi:N (render scale), motion:off, menu, file, status, shortcuts, quickadd,
// tip:X;Y (hover position), scroll:N (settings), look:running|paused|lost|admin (appearance only).

#include "app/app.hpp"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

namespace mask::app {

namespace {

[[nodiscard]] mask::graph::GraphData MakeDemoGraph() {
    using namespace mask::graph;
    GraphDocument d;
    const NodeId color = d.AddNode(NodeKind::ColorMatch, 0.0f, 0.0f);
    const NodeId hold = d.AddNode(NodeKind::WhileHeld, 320.0f, 0.0f);
    const NodeId click = d.AddNode(NodeKind::MouseClick, 640.0f, 0.0f);
    const NodeId key = d.AddNode(NodeKind::KeyTrigger, 0.0f, 240.0f);
    const NodeId tap = d.AddNode(NodeKind::Keystroke, 320.0f, 240.0f);
    const NodeId wait = d.AddNode(NodeKind::Delay, 640.0f, 240.0f);
    (void)d.Connect(color, 0, hold, 0);
    (void)d.Connect(hold, 0, click, 0);
    (void)d.Connect(key, 0, tap, 0);
    (void)d.Connect(tap, 0, wait, 0);
    d.AutoLayout();
    GraphData data = d.Data();
    data.bank.name = "Profile 1";
    return data;
}

} // namespace

void App::ApplyDevUiState(HWND hwnd, const std::wstring& tokens) noexcept {
    size_t pos = 0U;
    while (pos <= tokens.size()) {
        const size_t comma = std::min(tokens.find(L',', pos), tokens.size());
        const std::wstring token = tokens.substr(pos, comma - pos);
        pos = comma + 1U;
        const size_t colon = token.find(L':');
        const std::wstring name = token.substr(0, colon);
        const std::wstring arg = (colon == std::wstring::npos) ? std::wstring() : token.substr(colon + 1U);

        if (name == L"demo") {
            banks_[static_cast<size_t>(bankIndex_)].Reset(MakeDemoGraph());
            CompileAndPublishActiveGraph();
            fitPending_ = true;
        } else if (name == L"empty") {
            mask::graph::GraphData blank = mask::graph::MakeStarterGraph(1);
            blank.bank.name = "Profile 1";
            banks_[static_cast<size_t>(bankIndex_)].Reset(std::move(blank));
            CompileAndPublishActiveGraph();
        } else if (name == L"node" && !ActiveDoc().Data().nodes.empty()) {
            const auto& nodes = ActiveDoc().Data().nodes;
            const size_t idx = arg.empty() ? 0U : static_cast<size_t>(std::wcstoul(arg.c_str(), nullptr, 10));
            selectedNodes_ = {nodes[std::min(idx, nodes.size() - 1U)].id};
        } else if (name == L"link" && !ActiveDoc().Data().links.empty()) {
            selectedNodes_.clear();
            selectedLink_ = ActiveDoc().Data().links.front().id;
        } else if (name == L"settings") {
            OpenSettings(hwnd, arg.empty() ? 0 : static_cast<int>(std::wcstol(arg.c_str(), nullptr, 10)));
        } else if (name == L"paper") {
            model_.settings.accentPreset = 1U;
            ApplyWin11Chrome(hwnd);
        } else if (name == L"compact") {
            shellState_.leftCollapsed = true;
            shellState_.rightCollapsed = true;
        } else if (name == L"menu") {
            shellState_.popover = mask::ui::Popover::NodeMenu;
            shellState_.menuX = 520.0f;
            shellState_.menuY = 320.0f;
        } else if (name == L"file") {
            shellState_.popover = mask::ui::Popover::FileMenu;
        } else if (name == L"status") {
            shellState_.popover = mask::ui::Popover::Status;
        } else if (name == L"shortcuts") {
            shellState_.popover = mask::ui::Popover::Shortcuts;
        } else if (name == L"quickadd") {
            mask::ui::OpenQuickAdd(canvasState_, 420.0f, 160.0f, 0.0f, 0.0f);
        } else if (name == L"tip") {
            wchar_t* end = nullptr;
            cursorDipX_ = std::wcstof(arg.c_str(), &end);
            cursorDipY_ = (end != nullptr && *end == L';') ? std::wcstof(end + 1, nullptr) : 0.0f;
            cursorInside_ = true;
            shellState_.tipSince = -10.0f;
        } else if (name == L"scroll") {
            settingsScroll_ = std::wcstof(arg.c_str(), nullptr);
        } else if (name == L"look") {
            devLook_ = arg == L"running" ? 1U : (arg == L"paused" ? 2U : (arg == L"lost" ? 3U : 4U));
        } else if (name == L"motion") {
            model_.settings.animationQuality = static_cast<uint8_t>(mask::settings::AnimationQuality::Off);
        } else if (name == L"dpi") {
            devDpi_ = static_cast<float>(std::clamp(std::wcstol(arg.c_str(), nullptr, 10), 72L, 288L));
            canvas_.SetDpi(devDpi_);
        } else if (name == L"size") {
            wchar_t* end = nullptr;
            const long w = std::wcstol(arg.c_str(), &end, 10);
            const long h = (end != nullptr && *end == L'x') ? std::wcstol(end + 1, nullptr, 10) : 0L;
            if (w > 200L && h > 200L) {
                const float s = canvas_.EffectiveScale();
                SetWindowPos(hwnd, nullptr, 0, 0, static_cast<int>(std::lround(static_cast<float>(w) * s)),
                             static_cast<int>(std::lround(static_cast<float>(h) * s)),
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }
}

/// Changes only what is drawn; the engine state is untouched.
void App::ApplyDevLook(mask::ui::UiFrame& f) const noexcept {
    if (devLook_ == 0U) {
        return;
    }
    f.hardware = mask::ui::HardwareState::Connected;
    f.clicks = {24180U, 24180U, 24180U, 0U, 0U, true};
    f.keys = {1360U, 1360U, 1360U, 0U, 0U, true};
    f.runState = mask::ui::RunState::Running;
    if (devLook_ == 2U) {
        f.runState = mask::ui::RunState::Paused;
    } else if (devLook_ == 3U) {
        f.clicks.confirmed -= 12U;
        f.clicks.lost = 12U;
    } else if (devLook_ == 4U) {
        f.runState = mask::ui::RunState::Ready;
        f.hardware = mask::ui::HardwareState::AdminRequired;
        f.clicks = {};
        f.keys = {};
    }
}

} // namespace mask::app

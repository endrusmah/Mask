// Graph bank persistence, legacy migration, compilation/publishing, clipboard ops,
// JSON import/export with trust gate, loupe sampling, and CanvasAction handling.

#include "app/app.hpp"

#include <commdlg.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace mask::app {

namespace {

[[nodiscard]] bool OpenFileDialog(HWND hwnd, const wchar_t* filter, const wchar_t* title,
                                  wchar_t* outPath, DWORD outCap) noexcept {
    if (outPath == nullptr || outCap == 0U) {
        return false;
    }
    outPath[0] = L'\0';
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile   = outPath;
    ofn.nMaxFile    = outCap;
    ofn.lpstrTitle  = title;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) != FALSE;
}

[[nodiscard]] bool SaveFileDialog(HWND hwnd, const wchar_t* filter, const wchar_t* defExt,
                                  const wchar_t* defaultName, wchar_t* outPath, DWORD outCap) noexcept {
    if (outPath == nullptr || outCap == 0U) {
        return false;
    }
    if (defaultName != nullptr) {
        wcsncpy_s(outPath, outCap, defaultName, _TRUNCATE);
    } else {
        outPath[0] = L'\0';
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrDefExt = defExt;
    ofn.lpstrFile   = outPath;
    ofn.nMaxFile    = outCap;
    ofn.Flags       = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetSaveFileNameW(&ofn) != FALSE;
}

[[nodiscard]] std::string DefaultBankName(size_t idx) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "Profile %zu", idx + 1U);
    return std::string(buf);
}

[[nodiscard]] int MonitorIndexForPoint(int32_t px, int32_t py) noexcept {
    std::array<mask::triggers::MonitorInfoEntry, 8> mons{};
    const int monCount = mask::triggers::PixelTriggerEngine::EnumerateMonitors(mons);
    if (monCount <= 0) {
        return 0;
    }
    int bestIdx = 0;
    int64_t bestDistSq = (std::numeric_limits<int64_t>::max)();
    for (int i = 0; i < monCount; ++i) {
        const auto& m = mons[static_cast<size_t>(i)];
        const int32_t right  = m.left + m.width;
        const int32_t bottom = m.top + m.height;
        if (px >= m.left && px < right && py >= m.top && py < bottom) {
            return i;
        }
        const int32_t cx = std::clamp(px, m.left, (std::max)(m.left, right - 1));
        const int32_t cy = std::clamp(py, m.top, (std::max)(m.top, bottom - 1));
        const int64_t dx = static_cast<int64_t>(px) - cx;
        const int64_t dy = static_cast<int64_t>(py) - cy;
        const int64_t d2 = dx * dx + dy * dy;
        if (d2 < bestDistSq) {
            bestDistSq = d2;
            bestIdx = i;
        }
    }
    return std::clamp(bestIdx, 0, 7);
}

[[nodiscard]] bool ColorNodeParams(mask::graph::NodeKind kind,
                                   uint16_t& outMonitor, uint16_t& outAnchor,
                                   uint16_t& outX, uint16_t& outY,
                                   uint16_t& outColor, uint16_t& outTolerance,
                                   uint16_t& outRadius) noexcept {
    using namespace mask::graph;
    switch (kind) {
        case NodeKind::ColorMatch:
            outMonitor   = p::ColorMatch::Monitor;
            outAnchor    = p::ColorMatch::Anchor;
            outX         = p::ColorMatch::X;
            outY         = p::ColorMatch::Y;
            outColor     = p::ColorMatch::TargetColor;
            outTolerance = p::ColorMatch::Tolerance;
            outRadius    = p::ColorMatch::Radius;
            return true;
        case NodeKind::WaitForColor:
            outMonitor   = p::WaitForColor::Monitor;
            outAnchor    = p::WaitForColor::Anchor;
            outX         = p::WaitForColor::X;
            outY         = p::WaitForColor::Y;
            outColor     = p::WaitForColor::TargetColor;
            outTolerance = p::WaitForColor::Tolerance;
            outRadius    = p::WaitForColor::Radius;
            return true;
        case NodeKind::IfElse:
            outMonitor   = p::IfElse::Monitor;
            outAnchor    = p::IfElse::Anchor;
            outX         = p::IfElse::X;
            outY         = p::IfElse::Y;
            outColor     = p::IfElse::TargetColor;
            outTolerance = p::IfElse::Tolerance;
            outRadius    = p::IfElse::Radius;
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool NodeIsColorLoupeTarget(const mask::graph::GraphNode& node) noexcept {
    if (node.kind == mask::graph::NodeKind::ColorMatch ||
        node.kind == mask::graph::NodeKind::WaitForColor) {
        return true;
    }
    if (node.kind == mask::graph::NodeKind::IfElse) {
        return static_cast<int32_t>(std::lround(mask::graph::ParamNum(node, mask::graph::p::IfElse::Check))) ==
               static_cast<int32_t>(mask::graph::IfCheckOpt::ColorMatches);
    }
    return false;
}

[[nodiscard]] int ColorDistanceSq(uint32_t a, uint32_t b) noexcept {
    const int dr = static_cast<int>((a >> 16U) & 0xFFU) - static_cast<int>((b >> 16U) & 0xFFU);
    const int dg = static_cast<int>((a >> 8U) & 0xFFU) - static_cast<int>((b >> 8U) & 0xFFU);
    const int db = static_cast<int>(a & 0xFFU) - static_cast<int>(b & 0xFFU);
    return dr * dr + dg * dg + db * db;
}

} // namespace

mask::graph::GraphDocument& App::ActiveDoc() noexcept {
    const size_t idx = static_cast<size_t>(std::clamp(bankIndex_, 0, static_cast<int>(mask::graph::kBankCount) - 1));
    return banks_[idx];
}

const mask::graph::GraphDocument& App::ActiveDoc() const noexcept {
    const size_t idx = static_cast<size_t>(std::clamp(bankIndex_, 0, static_cast<int>(mask::graph::kBankCount) - 1));
    return banks_[idx];
}

void App::ResolveBankPaths() noexcept {
    model_.ResolveProfilePaths();
    const wchar_t* dir = (model_.dataDir[0] != L'\0') ? model_.dataDir : model_.fallbackDir;
    if (dir[0] != L'\0') {
        (void)CreateDirectoryW(dir, nullptr);
    }
    for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
        wchar_t path[MAX_PATH]{};
        swprintf_s(path, L"%ls\\bank_%02zu.bin", dir, i + 1U);
        bankPaths_[i] = path;
    }
}

int App::LoadGraphBanksFromDisk() noexcept {
    ResolveBankPaths();

    bool anyLoaded = false;
    for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
        mask::graph::GraphData loaded{};
        if (mask::graph::LoadBankBinary(bankPaths_[i].c_str(), loaded)) {
            banks_[i].Reset(std::move(loaded));
            anyLoaded = true;
        }
    }

    int status = anyLoaded ? 1 : 0;
    if (!anyLoaded) {
        // One-way migration from legacy workspace.v3.json / v1/v2 .bin banks if present.
        const int legacyStatus = model_.LoadFromDisk();
        if (legacyStatus > 0 && !model_.workspace.profiles.empty()) {
            size_t migrated = 0U;
            for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
                if (i < model_.workspace.profiles.size()) {
                    mask::graph::GraphData g = mask::graph::ImportLegacyProfile(model_.workspace.profiles[i]);
                    if (g.bank.name.empty()) {
                        g.bank.name = DefaultBankName(i);
                    }
                    banks_[i].Reset(std::move(g));
                    ++migrated;
                } else {
                    banks_[i].Reset(mask::graph::MakeStarterGraph(i));
                }
            }
            if (migrated > 0U) {
                status = 3;
                for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
                    (void)SaveBankToDisk(static_cast<int>(i));
                }
            }
        }
        if (status == 0) {
            fitPending_ = true; // First run: show the example flow centered
            for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
                banks_[i].Reset(mask::graph::MakeStarterGraph(i));
            }
        }
    }

    bankIndex_ = std::clamp(static_cast<int>(model_.settings.activeProfileBank), 0,
                            static_cast<int>(mask::graph::kBankCount) - 1);
    for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
        savedBankRev_[i]     = banks_[i].Revision();
        savedBankViewRev_[i] = banks_[i].ViewRevision();
    }

    SyncCanvasFromViewState(canvasState_, ActiveDoc().Data().view);
    shellState_.SyncFromViewState(ActiveDoc().Data().view);
    SyncShellUndoFlags();
    return status;
}

bool App::SaveBankToDisk(int idx) noexcept {
    if (idx < 0 || idx >= static_cast<int>(mask::graph::kBankCount)) {
        return false;
    }
    const size_t i = static_cast<size_t>(idx);
    if (idx == bankIndex_) {
        auto& view = banks_[i].MutableView();
        SyncViewStateFromCanvas(canvasState_, view);
        shellState_.SyncToViewState(view);
    }
    if (bankPaths_[i].empty()) {
        ResolveBankPaths();
    }
    const bool ok = mask::graph::SaveBankBinary(bankPaths_[i].c_str(), banks_[i].Data());
    if (ok) {
        savedBankRev_[i]     = banks_[i].Revision();
        savedBankViewRev_[i] = banks_[i].ViewRevision();
    }
    return ok;
}

bool App::SaveAllBanksAndSettings() noexcept {
    model_.settings.activeProfileBank = static_cast<uint8_t>(std::clamp(bankIndex_, 0, 2));
    bool ok = model_.SaveSettingsOnly();
    for (size_t i = 0U; i < mask::graph::kBankCount; ++i) {
        ok = SaveBankToDisk(static_cast<int>(i)) && ok;
    }
    if (ok) {
        graphSavePending_ = false;
    }
    return ok;
}

void App::MarkGraphDirty() noexcept {
    graphSavePending_    = true;
    graphLastChangeTick_ = GetTickCount64();
    SyncShellUndoFlags();
    CompileAndPublishActiveGraph();
}

void App::SwitchToBank(HWND hwnd, int idx) noexcept {
    const int clamped = std::clamp(idx, 0, static_cast<int>(mask::graph::kBankCount) - 1);
    if (clamped == bankIndex_) {
        return;
    }

    // Persist outgoing bank's view state.
    {
        auto& view = ActiveDoc().MutableView();
        SyncViewStateFromCanvas(canvasState_, view);
        shellState_.SyncToViewState(view);
    }
    CancelTextEdit(hwnd);
    CancelKeyCapture(hwnd);
    dropdown_.open = false;
    CloseQuickAdd(canvasState_);
    selectedNodes_.clear();
    selectedLink_ = mask::graph::kInvalidLink;
    inspectorScroll_ = 0.0f;

    bankIndex_ = clamped;
    model_.settings.activeProfileBank = static_cast<uint8_t>(clamped);
    (void)model_.SaveSettingsOnly();

    SyncCanvasFromViewState(canvasState_, ActiveDoc().Data().view);
    shellState_.SyncFromViewState(ActiveDoc().Data().view);
    SyncShellUndoFlags();
    CompileAndPublishActiveGraph();
    UpdateTrayTooltip(hwnd);
    motion_.RequestFrames(0.25f);
    EnsureAnimTimer(hwnd);
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::CompileAndPublishActiveGraph() noexcept {
    const auto& doc = ActiveDoc();
    char profId[32]{};
    std::snprintf(profId, sizeof(profId), "bank_%02d", bankIndex_ + 1);
    compileResult_ = mask::graph::CompileGraph(doc.Data(), profId);
    compiledBank_  = bankIndex_;
    compiledRev_   = doc.Revision();

    // Mirror compiled profile into AppModel so existing sensors/remapper/gamepad stay in sync.
    model_.effectiveProfile = compileResult_.profile;
    model_.PublishWatchedKeys();

    // Publish either the live compiled snapshot (when RUN is on) or an empty profile (when READY).
    const uint64_t gen = model_.nextSnapshotGen++;
    if (runActive_) {
        auto snap = mask::runtime::RuleCompiler::Compile(compileResult_.profile, gen);
        snapshotHolder_.PublishSnapshot(std::move(snap), &sharedState_);
        sharedState_.SetLayerActive(doc.Data().bank.startLayer, true);
    } else {
        mask::rules::RuleProfile empty{};
        empty.profileId = profId;
        auto snap = mask::runtime::RuleCompiler::Compile(empty, gen);
        snapshotHolder_.PublishSnapshot(std::move(snap), &sharedState_);
    }

    pixelEngine_.NotifySnapshotUpdated();
    audioEngine_.NotifySnapshotUpdated();
    SyncMonitorBoundsToEngine();
}

void App::SyncShellUndoFlags() noexcept {
    const auto& doc = ActiveDoc();
    shellState_.canUndo = doc.CanUndo();
    shellState_.canRedo = doc.CanRedo();
}

void App::PruneSelectionToDoc() noexcept {
    const auto& doc = ActiveDoc();
    for (auto it = selectedNodes_.begin(); it != selectedNodes_.end();) {
        if (doc.FindNode(*it) == nullptr) {
            it = selectedNodes_.erase(it);
        } else {
            ++it;
        }
    }
    if (selectedLink_ != mask::graph::kInvalidLink && doc.FindLink(selectedLink_) == nullptr) {
        selectedLink_ = mask::graph::kInvalidLink;
    }
}

void App::HandleCanvasAction(HWND hwnd, const mask::ui::CanvasAction& act) noexcept {
    using mask::ui::CanvasActionKind;
    switch (act.kind) {
        case CanvasActionKind::None:
            break;
        case CanvasActionKind::SelectionChanged:
            PruneSelectionToDoc();
            inspectorScroll_ = 0.0f;
            break;
        case CanvasActionKind::DocumentChanged:
            PruneSelectionToDoc();
            MarkGraphDirty();
            break;
        case CanvasActionKind::OpenInspector:
            if (shellState_.rightRail) {
                shellState_.ToggleRight();
                motion_.RequestFrames(0.30f);
                EnsureAnimTimer(hwnd);
            }
            break;
        case CanvasActionKind::Undo:
            if (ActiveDoc().Undo()) {
                PruneSelectionToDoc();
                MarkGraphDirty();
            }
            break;
        case CanvasActionKind::Redo:
            if (ActiveDoc().Redo()) {
                PruneSelectionToDoc();
                MarkGraphDirty();
            }
            break;
        case CanvasActionKind::Copy:
            CopySelectedNodes(hwnd);
            break;
        case CanvasActionKind::Paste:
            PasteNodesFromClipboard(hwnd);
            break;
        case CanvasActionKind::Duplicate:
            DuplicateSelectedNodes(hwnd);
            break;
        case CanvasActionKind::Delete:
            DeleteSelection(hwnd);
            break;
        case CanvasActionKind::FitView:
            FitCanvasToView(canvasState_, ActiveDoc(), lastLayout_.canvasBody,
                            !selectedNodes_.empty(), selectedNodes_);
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        case CanvasActionKind::AutoLayout:
            ActiveDoc().AutoLayout();
            MarkGraphDirty();
            FitCanvasToView(canvasState_, ActiveDoc(), lastLayout_.canvasBody, false, selectedNodes_);
            motion_.RequestFrames(0.35f);
            EnsureAnimTimer(hwnd);
            break;
        case CanvasActionKind::ToggleGridSnap:
            canvasState_.gridSnap = !canvasState_.gridSnap;
            shellState_.gridSnap  = canvasState_.gridSnap;
            ActiveDoc().MutableView().gridSnap = canvasState_.gridSnap;
            break;
        case CanvasActionKind::RequestQuickAddTextEdit:
            BeginTextEdit(hwnd, mask::ui::Cmd{mask::ui::CmdKind::QuickAddFilterEdit, 0, -1, 0.0},
                          canvasState_.quickAdd.filter, false);
            break;
        case CanvasActionKind::SpawnNodeFromPalette:
            break;
        case CanvasActionKind::OpenContextMenu:
            PruneSelectionToDoc();
            inspectorScroll_ = 0.0f;
            shellState_.popover = act.nodeId != mask::graph::kInvalidNode ? mask::ui::Popover::NodeMenu
                                                                         : mask::ui::Popover::LinkMenu;
            shellState_.menuX = cursorDipX_;
            shellState_.menuY = cursorDipY_;
            break;
    }

    if (act.needsRedraw && hwnd != nullptr && IsWindow(hwnd)) {
        motion_.RequestFrames(0.10f);
        EnsureAnimTimer(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::ImportGraphFromDialog(HWND hwnd) noexcept {
    wchar_t path[MAX_PATH]{};
    if (!OpenFileDialog(hwnd, L"Mask Flow JSON (*.json)\0*.json\0All Files (*.*)\0*.*\0",
                        L"Import Flow JSON", path, static_cast<DWORD>(std::size(path)))) {
        return;
    }
    mask::graph::GraphData imported{};
    bool hasCommands = false;
    if (!mask::graph::ImportGraphJsonFile(path, imported, hasCommands)) {
        ShowToast(hwnd, L"Could not import that file");
        return;
    }
    ActiveDoc().Reset(std::move(imported));
    selectedNodes_.clear();
    selectedLink_ = mask::graph::kInvalidLink;
    inspectorScroll_ = 0.0f;
    SyncCanvasFromViewState(canvasState_, ActiveDoc().Data().view);
    shellState_.SyncFromViewState(ActiveDoc().Data().view);
    MarkGraphDirty();
    FitCanvasToView(canvasState_, ActiveDoc(), lastLayout_.canvasBody, false, selectedNodes_);
    motion_.RequestFrames(0.35f);
    EnsureAnimTimer(hwnd);
    ShowToast(hwnd, hasCommands
        ? L"Imported flow — review flagged command nodes before running"
        : L"Flow imported");
}

void App::ExportGraphFromDialog(HWND hwnd) noexcept {
    wchar_t defaultName[64]{};
    swprintf_s(defaultName, L"mask_bank_%02d.json", bankIndex_ + 1);
    wchar_t path[MAX_PATH]{};
    if (!SaveFileDialog(hwnd, L"Mask Flow JSON (*.json)\0*.json\0All Files (*.*)\0*.*\0",
                        L"json", defaultName, path, static_cast<DWORD>(std::size(path)))) {
        return;
    }
    if (mask::graph::ExportGraphJsonFile(path, ActiveDoc().Data())) {
        ShowToast(hwnd, L"Flow exported");
    } else {
        ShowToast(hwnd, L"Could not export that file");
    }
}

void App::CopySelectedNodes(HWND hwnd) noexcept {
    if (selectedNodes_.empty()) {
        return;
    }
    const std::string json = ActiveDoc().CopyToClipboardText(selectedNodes_);
    if (!json.empty()) {
        CopyTextToClipboard(hwnd, mask::rules::Utf8ToWide(json));
        ShowToast(hwnd, L"Copied to clipboard");
    }
}

void App::PasteNodesFromClipboard(HWND hwnd) noexcept {
    const std::wstring clipW = ReadTextFromClipboard();
    if (clipW.empty()) {
        return;
    }
    const std::string clip = mask::rules::WideToUtf8(clipW);
    const float vw = (std::max)(1.0f, lastLayout_.canvasBody.right - lastLayout_.canvasBody.left);
    const float vh = (std::max)(1.0f, lastLayout_.canvasBody.bottom - lastLayout_.canvasBody.top);
    const float wx = canvasState_.camX + (vw * 0.5f) / (std::max)(canvasState_.zoom, 0.25f) - 100.0f;
    const float wy = canvasState_.camY + (vh * 0.5f) / (std::max)(canvasState_.zoom, 0.25f) - 40.0f;

    const auto created = ActiveDoc().PasteFromClipboardText(clip, wx, wy);
    if (!created.empty()) {
        selectedNodes_ = created;
        selectedLink_ = mask::graph::kInvalidLink;
        MarkGraphDirty();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::DuplicateSelectedNodes(HWND hwnd) noexcept {
    if (selectedNodes_.empty()) {
        return;
    }
    const auto created = ActiveDoc().Duplicate(selectedNodes_, 40.0f, 40.0f);
    if (!created.empty()) {
        selectedNodes_ = created;
        selectedLink_ = mask::graph::kInvalidLink;
        MarkGraphDirty();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::DeleteSelection(HWND hwnd) noexcept {
    if (!selectedNodes_.empty()) {
        if (model_.settings.confirmDelete) {
            wchar_t msg[96]{};
            swprintf_s(msg, L"Delete %zu selected node%ls?",
                       selectedNodes_.size(), selectedNodes_.size() == 1U ? L"" : L"s");
            if (MessageBoxW(hwnd, msg, L"Mask", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
                return;
            }
        }
        ActiveDoc().DeleteNodes(selectedNodes_);
        selectedNodes_.clear();
        MarkGraphDirty();
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (selectedLink_ != mask::graph::kInvalidLink) {
        const mask::graph::LinkId id = selectedLink_;
        ActiveDoc().DeleteLinks(std::span<const mask::graph::LinkId>(&id, 1U));
        selectedLink_ = mask::graph::kInvalidLink;
        MarkGraphDirty();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

bool App::IsLoupeActive() const noexcept {
    if (eyedropperActive_) {
        return true;
    }
    if (shellState_.rightCollapsed || selectedNodes_.size() != 1U) {
        return false;
    }
    const auto* node = ActiveDoc().FindNode(selectedNodes_.front());
    return node != nullptr && NodeIsColorLoupeTarget(*node);
}

void App::UpdateLoupeSample() noexcept {
    loupeSample_.valid = false;
    if (!IsLoupeActive()) {
        return;
    }

    int32_t sx = 0;
    int32_t sy = 0;
    uint32_t targetRgb = 0U;
    int32_t tolerance = 24;

    if (eyedropperActive_) {
        POINT pt{};
        GetCursorPos(&pt);
        sx = pt.x;
        sy = pt.y;
    } else {
        const auto* node = ActiveDoc().FindNode(selectedNodes_.front());
        if (node == nullptr) {
            return;
        }
        uint16_t pMon = 0, pAnc = 0, pX = 0, pY = 0, pCol = 0, pTol = 0, pRad = 0;
        if (!ColorNodeParams(node->kind, pMon, pAnc, pX, pY, pCol, pTol, pRad)) {
            return;
        }
        const int anchor = static_cast<int>(std::lround(mask::graph::ParamNum(*node, pAnc)));
        const int monIdx = std::clamp(static_cast<int>(std::lround(mask::graph::ParamNum(*node, pMon))), 0, 7);
        targetRgb = static_cast<uint32_t>(std::lround(mask::graph::ParamNum(*node, pCol))) & 0x00FFFFFFU;
        tolerance = std::clamp(static_cast<int>(std::lround(mask::graph::ParamNum(*node, pTol))), 0, 255);

        if (anchor == static_cast<int>(mask::graph::AnchorOpt::NearCursor)) {
            POINT pt{};
            GetCursorPos(&pt);
            sx = pt.x + static_cast<int32_t>(std::lround(mask::graph::ParamNum(*node, pX)));
            sy = pt.y + static_cast<int32_t>(std::lround(mask::graph::ParamNum(*node, pY)));
        } else if (anchor == static_cast<int>(mask::graph::AnchorOpt::FixedSpot)) {
            sx = static_cast<int32_t>(std::lround(mask::graph::ParamNum(*node, pX)));
            sy = static_cast<int32_t>(std::lround(mask::graph::ParamNum(*node, pY)));
        } else {
            if (monIdx < model_.monitorCount) {
                const auto& m = model_.monitors[static_cast<size_t>(monIdx)];
                sx = (m.left + m.right) / 2;
                sy = (m.top + m.bottom) / 2;
            } else {
                sx = GetSystemMetrics(SM_CXSCREEN) / 2;
                sy = GetSystemMetrics(SM_CYSCREEN) / 2;
            }
        }
    }

    HDC hdc = GetDC(nullptr);
    if (hdc == nullptr) {
        return;
    }
    HDC memDc = CreateCompatibleDC(hdc);
    if (memDc != nullptr) {
        constexpr int kSize = 15;
        constexpr int kHalf = kSize / 2;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = kSize;
        bmi.bmiHeader.biHeight      = -kSize;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        uint32_t* pixels = nullptr;
        HBITMAP bmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS,
                                       reinterpret_cast<void**>(&pixels), nullptr, 0U);
        if (bmp != nullptr && pixels != nullptr) {
            HGDIOBJ oldBmp = SelectObject(memDc, bmp);
            if (BitBlt(memDc, 0, 0, kSize, kSize, hdc, sx - kHalf, sy - kHalf, SRCCOPY)) {
                for (size_t i = 0U; i < loupeSample_.pixels.size(); ++i) {
                    loupeSample_.pixels[i] = pixels[i] & 0x00FFFFFFU;
                }
                loupeSample_.centerRgb = loupeSample_.pixels[static_cast<size_t>(kHalf * kSize + kHalf)];
                loupeSample_.matched   = !eyedropperActive_ &&
                    (ColorDistanceSq(loupeSample_.centerRgb, targetRgb) <= tolerance * tolerance * 3);
                loupeSample_.valid     = true;
            }
            SelectObject(memDc, oldBmp);
            DeleteObject(bmp);
        }
        DeleteDC(memDc);
    }
    ReleaseDC(nullptr, hdc);
}

bool App::ConfirmTrustCommandNode(HWND hwnd, mask::graph::NodeId id) noexcept {
    const auto* node = ActiveDoc().FindNode(id);
    if (node == nullptr) {
        return false;
    }
    const bool isShell = (node->kind == mask::graph::NodeKind::RunCommand);
    const std::string& raw = isShell
        ? mask::graph::ParamText(*node, mask::graph::p::RunCommand::Command)
        : mask::graph::ParamText(*node, mask::graph::p::LaunchApp::Path);
    const std::wstring wraw = mask::rules::Utf8ToWide(raw);

    wchar_t body[768]{};
    swprintf_s(
        body,
        L"This imported node wants to run an unverified %ls:\n\n%ls\n\nAllow and mark trusted?",
        isShell ? L"command" : L"application",
        wraw.empty() ? L"(empty)" : wraw.c_str()
    );
    const int res = MessageBoxW(
        hwnd,
        body,
        L"Mask Security Check",
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST
    );
    return res == IDYES;
}

void App::BrowsePathForNode(HWND hwnd, mask::graph::NodeId id, uint16_t paramIdx) noexcept {
    const auto* node = ActiveDoc().FindNode(id);
    if (node == nullptr) {
        return;
    }
    wchar_t path[MAX_PATH]{};
    if (!OpenFileDialog(hwnd, L"Programs (*.exe;*.bat;*.cmd)\0*.exe;*.bat;*.cmd\0All Files (*.*)\0*.*\0",
                        L"Choose Application", path, static_cast<DWORD>(std::size(path)))) {
        return;
    }
    mask::graph::ParamValue v{};
    v.text = mask::rules::WideToUtf8(path);
    ActiveDoc().SetParam(id, paramIdx, v, false);
    MarkGraphDirty();
    InvalidateRect(hwnd, nullptr, FALSE);
}

void App::FinishTriggerEyedropperPick(HWND hwnd) noexcept {
    int32_t px = 0;
    int32_t py = 0;
    uint8_t r = 0U, g = 0U, b = 0U;
    if (!eyedropperOverlay_.GetLastPickResult(px, py, r, g, b)) {
        POINT pt{};
        GetCursorPos(&pt);
        px = pt.x;
        py = pt.y;
        UpdateLoupeSample();
        const uint32_t c = loupeSample_.centerRgb;
        r = static_cast<uint8_t>((c >> 16U) & 0xFFU);
        g = static_cast<uint8_t>((c >> 8U) & 0xFFU);
        b = static_cast<uint8_t>(c & 0xFFU);
    }
    eyedropperOverlay_.Stop();

    const mask::graph::NodeId target = eyedropperNodeId_;
    eyedropperActive_ = false;
    eyedropperNodeId_ = mask::graph::kInvalidNode;
    UpdateTriggerSuppression();

    if (const auto* node = ActiveDoc().FindNode(target)) {
        uint16_t pMon = 0, pAnc = 0, pX = 0, pY = 0, pCol = 0, pTol = 0, pRad = 0;
        if (ColorNodeParams(node->kind, pMon, pAnc, pX, pY, pCol, pTol, pRad)) {
            const uint32_t rgb = (static_cast<uint32_t>(r) << 16U) |
                                 (static_cast<uint32_t>(g) << 8U) |
                                 static_cast<uint32_t>(b);
            const int monIdx = MonitorIndexForPoint(px, py);

            ActiveDoc().BeginGroup();
            ActiveDoc().SetParam(target, pCol, mask::graph::ParamValue{static_cast<double>(rgb), {}}, false);
            ActiveDoc().SetParam(target, pMon, mask::graph::ParamValue{static_cast<double>(monIdx), {}}, false);
            ActiveDoc().SetParam(target, pAnc, mask::graph::ParamValue{static_cast<double>(mask::graph::AnchorOpt::FixedSpot), {}}, false);
            ActiveDoc().SetParam(target, pX, mask::graph::ParamValue{static_cast<double>(px), {}}, false);
            ActiveDoc().SetParam(target, pY, mask::graph::ParamValue{static_cast<double>(py), {}}, false);
            ActiveDoc().EndGroup();
            MarkGraphDirty();

            wchar_t msg[128]{};
            swprintf_s(msg, L"Picked #%02X%02X%02X at (%ld, %ld)", r, g, b,
                       static_cast<long>(px), static_cast<long>(py));
            ShowToast(hwnd, msg);
        }
    }
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void App::StartEyedropper(HWND hwnd, mask::graph::NodeId nodeId) noexcept {
    if (ActiveDoc().FindNode(nodeId) == nullptr) {
        return;
    }
    CancelTextEdit(hwnd);
    CancelKeyCapture(hwnd);
    dropdown_.open    = false;
    eyedropperActive_ = true;
    eyedropperNodeId_ = nodeId;
    UpdateTriggerSuppression();
    (void)eyedropperOverlay_.Start(hwnd);
    ShowToast(hwnd, L"Click any screen pixel to capture (Esc cancels)");
    EnsureAnimTimer(hwnd);
}

void App::CancelTriggerEyedropper(HWND hwnd) noexcept {
    eyedropperOverlay_.Stop();
    eyedropperActive_ = false;
    eyedropperNodeId_ = mask::graph::kInvalidNode;
    UpdateTriggerSuppression();
    if (hwnd != nullptr && IsWindow(hwnd)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

} // namespace mask::app

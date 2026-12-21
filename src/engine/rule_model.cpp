#include "engine/rule_model.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <unordered_map>

namespace mask::rules {

namespace {

inline constexpr uint32_t kLegacyProfilesMagic   = 0x4D41534BU; // 'MASK'
inline constexpr uint32_t kLegacySequencesMagic  = 0x4D534551U; // 'MSEQ'
inline constexpr uint32_t kLegacyTriggersMagic   = 0x4D545247U; // 'MTRG'
inline constexpr uint32_t kLegacyRemapsMagic     = 0x4D524D50U; // 'MRMP'
inline constexpr uint8_t  kLegacyBankCount       = 3U;

[[nodiscard]] bool SanitizeRawBool(const bool& value) noexcept {
    uint8_t raw = 0U;
    std::memcpy(&raw, &value, 1U);
    return raw != 0U;
}

[[nodiscard]] constexpr bool IsMouseVk(uint16_t vk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    return b == VK_LBUTTON || b == VK_RBUTTON || b == VK_MBUTTON ||
           b == VK_XBUTTON1 || b == VK_XBUTTON2 ||
           b == mask::core::kVkWheelUp || b == mask::core::kVkWheelDown;
}

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0U; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::toupper(ca) != std::toupper(cb)) return false;
    }
    return true;
}

[[nodiscard]] std::string HexEncodeBytes32(const uint8_t bytes[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64U);
    for (size_t i = 0U; i < 32U; ++i) {
        const uint8_t b = bytes[i];
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

[[nodiscard]] std::string TrimWideToUtf8(const wchar_t* ws, size_t maxChars) {
    if (ws == nullptr) return {};
    size_t len = 0U;
    while (len < maxChars && ws[len] != L'\0') {
        ++len;
    }
    return WideToUtf8(std::wstring_view(ws, len));
}

struct LegacySequencesPayload {
    uint32_t magic{0};
    uint32_t version{0};
    uint32_t count{0};
    uint32_t reserved{0};
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences> sequences{};
};

struct LegacyTriggersPayload {
    uint32_t magic{0};
    uint32_t version{0};
    uint32_t count{0};
    uint32_t reserved{0};
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> triggers{};
};

struct LegacyRemapsPayload {
    uint32_t magic{0};
    uint32_t version{0};
    uint32_t count{0};
    uint32_t reserved{0};
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> remaps{};
};

static_assert(std::is_trivially_copyable_v<LegacySequencesPayload>);
static_assert(std::is_trivially_copyable_v<LegacyTriggersPayload>);
static_assert(std::is_trivially_copyable_v<LegacyRemapsPayload>);

[[nodiscard]] bool FileExistsW(const std::wstring& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U;
}

[[nodiscard]] bool ReadExactFile(const std::wstring& path, void* dst, size_t expectedBytes) noexcept {
    const HANDLE h = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER sz{};
    bool ok = (GetFileSizeEx(h, &sz) != FALSE) && (sz.QuadPart == static_cast<LONGLONG>(expectedBytes));
    if (ok) {
        size_t total = 0U;
        auto* ptr = static_cast<uint8_t*>(dst);
        while (total < expectedBytes) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(expectedBytes - total, 1U << 20U));
            DWORD got = 0U;
            if (ReadFile(h, ptr + total, chunk, &got, nullptr) == FALSE || got == 0U) {
                ok = false;
                break;
            }
            total += got;
        }
    }
    CloseHandle(h);
    return ok;
}

[[nodiscard]] bool ReadProfilesBin(
    const std::wstring& path,
    std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& outMacros,
    uint32_t& outVersion
) {
    constexpr size_t kHeaderBytes = 8U;
    constexpr size_t kPayloadBytes = sizeof(mask::core::MacroConfig) * mask::core::kMaxMacroSlots;
    auto buf = std::make_unique<uint8_t[]>(kHeaderBytes + kPayloadBytes);
    if (!ReadExactFile(path, buf.get(), kHeaderBytes + kPayloadBytes)) {
        return false;
    }
    uint32_t header[2]{};
    std::memcpy(header, buf.get(), kHeaderBytes);
    if (header[0] != kLegacyProfilesMagic || header[1] < 1U || header[1] > 3U) {
        return false;
    }
    std::memcpy(outMacros.data(), buf.get() + kHeaderBytes, kPayloadBytes);
    outVersion = header[1];
    return true;
}

[[nodiscard]] bool ReadSequencesBin(
    const std::wstring& path,
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& outSeqs
) {
    auto payload = std::make_unique<LegacySequencesPayload>();
    if (!ReadExactFile(path, payload.get(), sizeof(LegacySequencesPayload))) {
        return false;
    }
    if (payload->magic != kLegacySequencesMagic ||
        (payload->version != 1U && payload->version != 2U) ||
        payload->count != static_cast<uint32_t>(mask::core::kMaxComplexSequences)) {
        return false;
    }
    outSeqs = payload->sequences;
    return true;
}

[[nodiscard]] bool ReadTriggersBin(
    const std::wstring& path,
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& outTriggers
) {
    auto payload = std::make_unique<LegacyTriggersPayload>();
    if (!ReadExactFile(path, payload.get(), sizeof(LegacyTriggersPayload))) {
        return false;
    }
    if (payload->magic != kLegacyTriggersMagic ||
        (payload->version != 1U && payload->version != 2U) ||
        payload->count != static_cast<uint32_t>(mask::core::kMaxColorTriggers)) {
        return false;
    }
    for (size_t i = 0U; i < mask::core::kMaxColorTriggers; ++i) {
        auto t = payload->triggers[i];
        if (payload->version == 1U) {
            if (t.mode > static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged)) {
                t.mode = static_cast<uint8_t>(mask::core::ColorTriggerMode::MatchColor);
            }
            if (t.actionKind > static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq)) {
                t.actionKind = static_cast<uint8_t>(mask::core::ColorTriggerActionKind::ClickKey);
            }
            mask::core::SetTriggerMatchRule(t, mask::core::GetTriggerMatchRule(t));
        }
        outTriggers[i] = t;
    }
    return true;
}

[[nodiscard]] bool ReadRemapsBin(
    const std::wstring& path,
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& outRemaps
) {
    auto payload = std::make_unique<LegacyRemapsPayload>();
    if (!ReadExactFile(path, payload.get(), sizeof(LegacyRemapsPayload))) {
        return false;
    }
    if (payload->magic != kLegacyRemapsMagic ||
        (payload->version != 1U && payload->version != 2U) ||
        payload->count != static_cast<uint32_t>(mask::core::kMaxRemapRules)) {
        return false;
    }
    outRemaps = payload->remaps;
    return true;
}

[[nodiscard]] std::wstring BuildLegacyPath(std::wstring_view dir, const wchar_t* stem, uint8_t bank) {
    std::wstring p(dir);
    if (!p.empty() && p.back() != L'\\' && p.back() != L'/') {
        p.push_back(L'\\');
    }
    p.append(stem);
    if (bank > 0U) {
        wchar_t suffix[16]{};
        std::swprintf(suffix, std::size(suffix), L"_%u", static_cast<unsigned>(bank + 1U));
        p.append(suffix);
    }
    p.append(L".bin");
    return p;
}

void PreserveLegacyBackup(const std::wstring& primaryPath) noexcept {
    if (!FileExistsW(primaryPath)) {
        return;
    }
    const std::wstring bakPath = primaryPath + L".bak";
    (void)MoveFileExW(primaryPath.c_str(), bakPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

[[nodiscard]] ConditionNode ConvertLegacyStepCondition(const mask::core::ComplexStep& st) {
    ConditionNode node{};
    node.invert = mask::core::IsStepConditionNegated(st);
    node.onFail = ConditionFailPolicy::BlockChain;

    switch (mask::core::GetStepConditionKind(st)) {
        case mask::core::ComplexConditionKind::KeyHeld:
            node.kind = ConditionKind::StateCheck;
            node.stateCheck.kind = StateCheckKind::KeyHeld;
            node.stateCheck.vkCode = static_cast<uint16_t>(st.vk & 0xFFU);
            node.stateCheck.codeStr = VkToCodeString(node.stateCheck.vkCode);
            break;
        case mask::core::ComplexConditionKind::ColorMatches:
            node.kind = ConditionKind::ScreenRoi;
            node.screenRoi.colorSpace = ColorSpaceMode::Rgb;
            node.screenRoi.matchMode  = RoiMatchMode::ColorMatch;
            node.screenRoi.matchRule  = mask::core::ColorTriggerMatchRule::AnyPixel;
            node.screenRoi.anchor     = (st.x < 0 || st.y < 0) ? RoiAnchor::ScreenCenter : RoiAnchor::Fixed;
            node.screenRoi.offsetX    = (st.x < 0) ? 0 : st.x;
            node.screenRoi.offsetY    = (st.y < 0) ? 0 : st.y;
            node.screenRoi.monitorIndex = static_cast<uint8_t>(std::min<uint32_t>(st.param, 7U));
            node.screenRoi.targetColor[0] = static_cast<float>(st.r);
            node.screenRoi.targetColor[1] = static_cast<float>(st.g);
            node.screenRoi.targetColor[2] = static_cast<float>(st.b);
            node.screenRoi.tolerance[0]   = static_cast<float>(st.tolerance);
            node.screenRoi.tolerance[1]   = static_cast<float>(st.tolerance);
            node.screenRoi.tolerance[2]   = static_cast<float>(st.tolerance);
            break;
        case mask::core::ComplexConditionKind::LayerIs:
            node.kind = ConditionKind::StateCheck;
            node.stateCheck.kind = StateCheckKind::LayerIs;
            node.stateCheck.layerId = static_cast<uint8_t>(st.param & kMaxLayerId);
            break;
        case mask::core::ComplexConditionKind::UnlockStateIs:
            node.kind = ConditionKind::StateCheck;
            node.stateCheck.kind = StateCheckKind::VarCompare;
            node.stateCheck.varName = "__unlocked";
            node.stateCheck.compareOp = CompareOp::Eq;
            node.stateCheck.compareVal = (st.param != 0U) ? 1.0 : 0.0;
            break;
        case mask::core::ComplexConditionKind::MacroActive:
            node.kind = ConditionKind::StateCheck;
            node.stateCheck.kind = StateCheckKind::VarCompare;
            node.stateCheck.varName = "__rule_active_" + std::to_string(st.param % mask::core::kMaxMacroSlots);
            node.stateCheck.compareOp = CompareOp::Eq;
            node.stateCheck.compareVal = 1.0;
            break;
        case mask::core::ComplexConditionKind::RandomChance:
            node.kind = ConditionKind::StateCheck;
            node.stateCheck.kind = StateCheckKind::RandomChance;
            node.stateCheck.compareVal = static_cast<double>(std::min<uint32_t>(st.param, 100U));
            break;
    }
    return node;
}

[[nodiscard]] std::vector<ActionNode> ConvertLegacySequenceSteps(const mask::core::ComplexSequenceConfig& q) {
    std::vector<ActionNode> actions;
    const size_t stepCnt = std::min<size_t>(q.stepCount, mask::core::kMaxComplexSteps);
    actions.reserve(stepCnt);
    const bool seqUntrusted = mask::core::IsSequenceUntrustedImport(q);

    for (size_t i = 0U; i < stepCnt; ++i) {
        const auto& st = q.steps[i];
        ActionNode a{};
        const auto kind = static_cast<mask::core::ComplexStepKind>(st.kind);
        switch (kind) {
            case mask::core::ComplexStepKind::KeyClick:
                a.kind = ActionNodeKind::KeyAction;
                a.keyAction.mode = KeyActionMode::Tap;
                a.keyAction.vkCode = static_cast<uint16_t>(st.vk & 0xFFU);
                a.keyAction.codeStr = VkToCodeString(a.keyAction.vkCode);
                a.keyAction.downMs = static_cast<double>(st.durationMs);
                a.keyAction.upMs = 0.0;
                break;
            case mask::core::ComplexStepKind::KeyDown:
                a.kind = ActionNodeKind::KeyAction;
                a.keyAction.mode = KeyActionMode::DownOnly;
                a.keyAction.vkCode = static_cast<uint16_t>(st.vk & 0xFFU);
                a.keyAction.codeStr = VkToCodeString(a.keyAction.vkCode);
                a.keyAction.downMs = 0.0;
                a.keyAction.upMs = 0.0;
                break;
            case mask::core::ComplexStepKind::KeyUp:
                a.kind = ActionNodeKind::KeyAction;
                a.keyAction.mode = KeyActionMode::UpOnly;
                a.keyAction.vkCode = static_cast<uint16_t>(st.vk & 0xFFU);
                a.keyAction.codeStr = VkToCodeString(a.keyAction.vkCode);
                a.keyAction.downMs = 0.0;
                a.keyAction.upMs = 0.0;
                break;
            case mask::core::ComplexStepKind::MouseMoveRel:
                a.kind = ActionNodeKind::PointerDelta;
                a.pointerDelta.mode = PointerDeltaMode::RelativeBezier;
                a.pointerDelta.curve = {
                    {0.0f, 0.0f},
                    {static_cast<float>(st.x) * 0.5f, static_cast<float>(st.y) * 0.5f},
                    {static_cast<float>(st.x), static_cast<float>(st.y)}
                };
                a.pointerDelta.durationMs = static_cast<double>(st.durationMs);
                a.pointerDelta.smoothing = 0.0f;
                break;
            case mask::core::ComplexStepKind::MouseMoveAbs:
                a.kind = ActionNodeKind::PointerDelta;
                a.pointerDelta.mode = PointerDeltaMode::AbsoluteMove;
                a.pointerDelta.absX = st.x;
                a.pointerDelta.absY = st.y;
                a.pointerDelta.durationMs = static_cast<double>(st.durationMs);
                break;
            case mask::core::ComplexStepKind::MouseScroll: {
                a.kind = ActionNodeKind::PointerDelta;
                a.pointerDelta.mode = PointerDeltaMode::Scroll;
                const int32_t delta = (st.param != 0U) ? static_cast<int32_t>(st.param) : st.y;
                a.pointerDelta.scrollWheel = delta;
                a.pointerDelta.scrollPan = st.x;
                a.pointerDelta.durationMs = static_cast<double>(st.durationMs);
                break;
            }
            case mask::core::ComplexStepKind::WaitMs:
                a.kind = ActionNodeKind::Wait;
                a.wait.waitMs = static_cast<double>(st.durationMs);
                a.wait.waitUntilCondition = false;
                break;
            case mask::core::ComplexStepKind::WaitForColor:
                a.kind = ActionNodeKind::Wait;
                a.wait.waitMs = 0.0;
                a.wait.waitUntilCondition = true;
                a.wait.timeoutMs = st.param;
                a.wait.condition.kind = ConditionKind::ScreenRoi;
                a.wait.condition.screenRoi.colorSpace = ColorSpaceMode::Rgb;
                a.wait.condition.screenRoi.matchMode = RoiMatchMode::ColorMatch;
                a.wait.condition.screenRoi.anchor = (st.x < 0 || st.y < 0) ? RoiAnchor::ScreenCenter : RoiAnchor::Fixed;
                a.wait.condition.screenRoi.offsetX = (st.x < 0) ? 0 : st.x;
                a.wait.condition.screenRoi.offsetY = (st.y < 0) ? 0 : st.y;
                a.wait.condition.screenRoi.targetColor[0] = static_cast<float>(st.r);
                a.wait.condition.screenRoi.targetColor[1] = static_cast<float>(st.g);
                a.wait.condition.screenRoi.targetColor[2] = static_cast<float>(st.b);
                a.wait.condition.screenRoi.tolerance[0] = static_cast<float>(st.tolerance);
                a.wait.condition.screenRoi.tolerance[1] = static_cast<float>(st.tolerance);
                a.wait.condition.screenRoi.tolerance[2] = static_cast<float>(st.tolerance);
                break;
            case mask::core::ComplexStepKind::LoopStart:
                a.kind = ActionNodeKind::LoopStart;
                a.loopStart.count = st.param;
                a.loopStart.whileHeld = false;
                break;
            case mask::core::ComplexStepKind::LoopEnd:
                a.kind = ActionNodeKind::LoopEnd;
                break;
            case mask::core::ComplexStepKind::LaunchProgram:
                a.kind = ActionNodeKind::LaunchProgram;
                a.command.commandText = TrimWideToUtf8(st.text, std::size(st.text));
                a.command.untrustedImport = seqUntrusted;
                break;
            case mask::core::ComplexStepKind::RunCommand:
                a.kind = ActionNodeKind::RunCommand;
                a.command.commandText = TrimWideToUtf8(st.text, std::size(st.text));
                a.command.untrustedImport = seqUntrusted;
                break;
            case mask::core::ComplexStepKind::SetLayer:
                a.kind = ActionNodeKind::LayerAction;
                a.layerAction.mode = LayerActionMode::Set;
                a.layerAction.targetLayer = static_cast<uint8_t>(st.param & kMaxLayerId);
                break;
            case mask::core::ComplexStepKind::ToggleMacro:
                a.kind = ActionNodeKind::SetVar;
                a.setVar.name = "__toggle_slot_" + std::to_string(st.param % mask::core::kMaxMacroSlots);
                a.setVar.op = SetVarOp::Toggle;
                a.setVar.value = 1.0;
                break;
            case mask::core::ComplexStepKind::IfCheck:
                a.kind = ActionNodeKind::IfCheck;
                a.ifCheck.condition = ConvertLegacyStepCondition(st);
                break;
            case mask::core::ComplexStepKind::ElseBranch:
                a.kind = ActionNodeKind::ElseBranch;
                break;
            case mask::core::ComplexStepKind::EndIf:
                a.kind = ActionNodeKind::EndIf;
                break;
            default:
                a.kind = ActionNodeKind::Wait;
                a.wait.waitMs = static_cast<double>(st.durationMs);
                break;
        }
        actions.push_back(std::move(a));
    }
    return actions;
}

[[nodiscard]] RuleChain ConvertLegacyMacroToRule(const mask::core::MacroConfig& m, size_t slotIdx) {
    RuleChain r{};
    r.id = GenerateUniqueId("macro");
    r.name = TrimWideToUtf8(m.name, std::size(m.name));
    if (r.name.empty()) {
        r.name = "Autoclicker " + std::to_string(slotIdx + 1U);
    }
    r.enabled = SanitizeRawBool(m.enabled) && (m.triggerVk != 0U);
    r.category = CategoryHint::Macro;

    const uint8_t hum = std::min<uint8_t>(mask::core::HumanizePercent(m), 50U);
    r.settings.jitter = JitterConfig{JitterMode::Exact, 0U};

    const uint16_t trigVk = static_cast<uint16_t>(m.triggerVk & 0xFFU);
    const uint16_t outVk  = static_cast<uint16_t>(m.outputVk & 0xFFU);

    r.trigger.vkCode = trigVk;
    r.trigger.codeStr = VkToCodeString(trigVk);
    if (trigVk == mask::core::kVkWheelUp || trigVk == mask::core::kVkWheelDown) {
        r.trigger.type = TriggerType::MouseWheel;
    } else if (IsMouseVk(trigVk)) {
        r.trigger.type = TriggerType::MouseButton;
    } else {
        r.trigger.type = TriggerType::Key;
    }

    const auto legacyMode = static_cast<mask::core::MacroMode>(m.mode);
    if (legacyMode == mask::core::MacroMode::SocdPair) {
        r.category = CategoryHint::Remap;
        r.trigger.mode = TriggerMode::Socd;
        r.trigger.socdMode = SocdMode::LastInput;
        r.trigger.AddSecondaryCode(outVk, VkToCodeString(outVk));
        r.settings.suppressTrigger = true;
        return r;
    }

    if (legacyMode == mask::core::MacroMode::Sequence) {
        r.category = CategoryHint::Sequence;
        r.trigger.mode = TriggerMode::Tap;
        const size_t sc = std::clamp<size_t>(m.stepCount, 1U, mask::core::kMaxSequenceSteps);
        for (size_t s = 0U; s < sc; ++s) {
            const auto& st = m.steps[s];
            if (!SanitizeRawBool(st.enabled)) continue;
            ActionNode a{};
            a.kind = ActionNodeKind::KeyAction;
            a.keyAction.mode = KeyActionMode::Tap;
            a.keyAction.vkCode = static_cast<uint16_t>(st.outputVk & 0xFFU);
            a.keyAction.codeStr = VkToCodeString(a.keyAction.vkCode);
            a.keyAction.downMs = static_cast<double>(st.dwellDurationNs) / 1e6;
            a.keyAction.upMs   = static_cast<double>(st.recoveryDurationNs) / 1e6;
            if (hum > 0U) {
                a.keyAction.jitterOverride = JitterConfig{JitterMode::Uniform, hum};
            }
            r.actions.push_back(std::move(a));
        }
        return r;
    }

    if (legacyMode == mask::core::MacroMode::InfiniteToggleLoop) {
        r.trigger.mode = TriggerMode::Toggle;
    } else if (legacyMode == mask::core::MacroMode::RepeatNTimes) {
        r.trigger.mode = TriggerMode::Tap;
    } else {
        r.trigger.mode = TriggerMode::Hold;
    }

    ActionNode rep{};
    rep.kind = ActionNodeKind::RepeatOutput;
    rep.repeatOutput.vkCode = outVk;
    rep.repeatOutput.codeStr = VkToCodeString(outVk);
    rep.repeatOutput.timingMode = RepeatTimingMode::DownUpMs;
    rep.repeatOutput.downMs = static_cast<double>(m.dwellDurationNs) / 1e6;
    rep.repeatOutput.upMs   = static_cast<double>(m.recoveryDurationNs) / 1e6;
    rep.repeatOutput.SyncCpsDutyFromDownUp();
    rep.repeatOutput.repeats = (legacyMode == mask::core::MacroMode::RepeatNTimes)
        ? std::max<uint32_t>(1U, m.repeatCount)
        : 0U;
    rep.repeatOutput.mouseDeltaX = m.mouseDeltaX;
    rep.repeatOutput.mouseDeltaY = m.mouseDeltaY;
    if (hum > 0U) {
        rep.repeatOutput.jitterOverride = JitterConfig{JitterMode::Uniform, hum};
    }
    r.actions.push_back(std::move(rep));
    return r;
}

[[nodiscard]] RuleChain ConvertLegacySequenceToRule(const mask::core::ComplexSequenceConfig& q, size_t slotIdx) {
    RuleChain r{};
    r.id = GenerateUniqueId("seq");
    r.name = TrimWideToUtf8(q.name, std::size(q.name));
    if (r.name.empty()) {
        r.name = "Sequence " + std::to_string(slotIdx + 1U);
    }
    r.enabled = SanitizeRawBool(q.enabled);
    r.category = CategoryHint::Sequence;

    const uint8_t hum = std::min<uint8_t>(q.humanizePct, 50U);
    r.settings.jitter = JitterConfig{JitterMode::Exact, 0U};

    const uint16_t trigVk = static_cast<uint16_t>(q.triggerVk & 0xFFU);
    r.trigger.vkCode = trigVk;
    r.trigger.codeStr = VkToCodeString(trigVk);
    r.trigger.type = IsMouseVk(trigVk) ? TriggerType::MouseButton : TriggerType::Key;
    if (q.triggerMode == 1U) {
        r.trigger.mode = TriggerMode::Toggle;
    } else if (q.triggerMode == 2U) {
        r.trigger.mode = TriggerMode::Hold;
        r.settings.releaseToAbort = true;
    } else {
        r.trigger.mode = TriggerMode::Tap;
    }

    r.actions = ConvertLegacySequenceSteps(q);
    if (hum > 0U) {
        const JitterConfig jc{JitterMode::Uniform, hum};
        for (auto& a : r.actions) {
            if (a.kind == ActionNodeKind::KeyAction) {
                a.keyAction.jitterOverride = jc;
            } else if (a.kind == ActionNodeKind::RepeatOutput) {
                a.repeatOutput.jitterOverride = jc;
            } else if (a.kind == ActionNodeKind::Wait) {
                a.wait.jitterOverride = jc;
            }
        }
    }
    return r;
}

[[nodiscard]] RuleChain ConvertLegacyTriggerToRule(
    const mask::core::ColorTriggerConfig& t,
    size_t slotIdx,
    const std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& macros,
    const std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& seqs
) {
    RuleChain r{};
    r.id = GenerateUniqueId("trig");
    r.name = TrimWideToUtf8(t.name, std::size(t.name));
    if (r.name.empty()) {
        r.name = "Color Trigger " + std::to_string(slotIdx + 1U);
    }
    r.enabled = SanitizeRawBool(t.enabled);
    r.category = CategoryHint::Trigger;
    r.settings.cooldownMs = t.cooldownMs;

    const uint16_t armVk = static_cast<uint16_t>(t.armVk & 0xFFU);
    if (t.armMode == 1U && armVk != 0U) {
        r.trigger.type = IsMouseVk(armVk) ? TriggerType::MouseButton : TriggerType::Key;
        r.trigger.vkCode = armVk;
        r.trigger.codeStr = VkToCodeString(armVk);
        r.trigger.mode = TriggerMode::Hold;
    } else if (t.armMode == 2U && armVk != 0U) {
        r.trigger.type = IsMouseVk(armVk) ? TriggerType::MouseButton : TriggerType::Key;
        r.trigger.vkCode = armVk;
        r.trigger.codeStr = VkToCodeString(armVk);
        r.trigger.mode = TriggerMode::Toggle;
    } else {
        r.trigger.type = TriggerType::AlwaysActive;
        r.trigger.mode = TriggerMode::AlwaysActive;
    }

    ConditionNode cond{};
    cond.kind = ConditionKind::ScreenRoi;
    cond.screenRoi.colorSpace = ColorSpaceMode::Rgb;
    cond.screenRoi.matchMode = (t.mode == static_cast<uint8_t>(mask::core::ColorTriggerMode::ColorChanged))
        ? RoiMatchMode::ColorChange
        : RoiMatchMode::ColorMatch;
    cond.screenRoi.matchRule = mask::core::GetTriggerMatchRule(t);
    cond.screenRoi.anchor = (t.sampleX == -1 && t.sampleY == -1) ? RoiAnchor::ScreenCenter : RoiAnchor::Fixed;
    cond.screenRoi.offsetX = (t.sampleX == -1) ? 0 : t.sampleX;
    cond.screenRoi.offsetY = (t.sampleY == -1) ? 0 : t.sampleY;
    cond.screenRoi.radiusPx = std::min<uint8_t>(t.sampleRadius, 7U);
    cond.screenRoi.monitorIndex = std::min<uint8_t>(t.monitorIndex, 7U);
    cond.screenRoi.targetColor[0] = static_cast<float>(t.r);
    cond.screenRoi.targetColor[1] = static_cast<float>(t.g);
    cond.screenRoi.targetColor[2] = static_cast<float>(t.b);
    cond.screenRoi.tolerance[0] = static_cast<float>(t.tolerance);
    cond.screenRoi.tolerance[1] = static_cast<float>(t.tolerance);
    cond.screenRoi.tolerance[2] = static_cast<float>(t.tolerance);
    r.conditions.op = ConditionGroupOp::And;
    r.conditions.nodes.push_back(std::move(cond));

    if (t.delayMs > 0U) {
        ActionNode w{};
        w.kind = ActionNodeKind::Wait;
        w.wait.waitMs = static_cast<double>(t.delayMs);
        r.actions.push_back(std::move(w));
    }

    const auto actKind = static_cast<mask::core::ColorTriggerActionKind>(t.actionKind);
    if (actKind == mask::core::ColorTriggerActionKind::ClickKey ||
        actKind == mask::core::ColorTriggerActionKind::HoldKey) {
        ActionNode a{};
        a.kind = ActionNodeKind::KeyAction;
        a.keyAction.mode = (actKind == mask::core::ColorTriggerActionKind::HoldKey)
            ? KeyActionMode::HoldWhileHeld
            : KeyActionMode::Tap;
        a.keyAction.vkCode = static_cast<uint16_t>(t.actionVk & 0xFFU);
        a.keyAction.codeStr = VkToCodeString(a.keyAction.vkCode);
        a.keyAction.downMs = static_cast<double>(t.holdMs);
        a.keyAction.upMs = 0.0;
        r.actions.push_back(std::move(a));
    } else if (actKind == mask::core::ColorTriggerActionKind::RunMacroSlot) {
        const size_t idx = std::min<size_t>(t.linkedIndex, mask::core::kMaxMacroSlots - 1U);
        const RuleChain linked = ConvertLegacyMacroToRule(macros[idx], idx);
        for (const auto& act : linked.actions) {
            r.actions.push_back(act);
        }
    } else if (actKind == mask::core::ColorTriggerActionKind::RunComplexSeq) {
        const size_t idx = std::min<size_t>(t.linkedIndex, mask::core::kMaxComplexSequences - 1U);
        auto steps = ConvertLegacySequenceSteps(seqs[idx]);
        for (auto& act : steps) {
            r.actions.push_back(std::move(act));
        }
    }
    return r;
}

[[nodiscard]] RuleChain ConvertLegacyRemapToRule(
    const mask::core::RemapRuleConfig& rm,
    size_t slotIdx,
    RuleWorkspace& workspace
) {
    RuleChain r{};
    r.id = GenerateUniqueId("remap");
    r.name = TrimWideToUtf8(rm.name, std::size(rm.name));
    if (r.name.empty()) {
        r.name = "Remap " + std::to_string(slotIdx + 1U);
    }
    r.enabled = SanitizeRawBool(rm.enabled);
    r.category = CategoryHint::Remap;

    const auto act = static_cast<mask::core::RemapLayerAction>(rm.actionKind);
    r.settings.suppressTrigger = SanitizeRawBool(rm.suppressOriginal) ||
                                 (act == mask::core::RemapLayerAction::BlockKey);
    r.settings.layerGateMask = (rm.layerIndex == 0U)
        ? 0xFFFFFFFFU
        : (1U << (rm.layerIndex & kMaxLayerId));

    if (!SanitizeRawBool(rm.anyDevice)) {
        const std::string hexId = HexEncodeBytes32(rm.deviceIdBytes);
        r.settings.deviceId = hexId;
        const std::string label = TrimWideToUtf8(rm.deviceLabel, std::size(rm.deviceLabel));
        if (!label.empty() && label != "Any device") {
            const uint16_t vid = static_cast<uint16_t>(rm.deviceIdBytes[16]) |
                                 (static_cast<uint16_t>(rm.deviceIdBytes[17]) << 8U);
            const uint16_t pid = static_cast<uint16_t>(rm.deviceIdBytes[18]) |
                                 (static_cast<uint16_t>(rm.deviceIdBytes[19]) << 8U);
            workspace.SetDeviceNickname(DeviceNickname{hexId, vid, pid, label});
        }
    } else {
        r.settings.deviceId = "any";
    }

    if (rm.unlockPolicy != static_cast<uint8_t>(mask::core::RemapUnlockPolicy::Always)) {
        ConditionNode c{};
        c.kind = ConditionKind::StateCheck;
        c.stateCheck.kind = StateCheckKind::VarCompare;
        c.stateCheck.varName = "__unlocked";
        c.stateCheck.compareOp = CompareOp::Eq;
        c.stateCheck.compareVal = (rm.unlockPolicy == static_cast<uint8_t>(mask::core::RemapUnlockPolicy::WhenUnlocked))
            ? 1.0 : 0.0;
        r.conditions.op = ConditionGroupOp::And;
        r.conditions.nodes.push_back(std::move(c));
    }

    const uint16_t srcVk = static_cast<uint16_t>(rm.sourceVk & 0xFFU);
    const uint16_t dstVk = static_cast<uint16_t>(rm.targetVk & 0xFFU);
    r.trigger.vkCode = srcVk;
    r.trigger.codeStr = VkToCodeString(srcVk);
    r.trigger.type = IsMouseVk(srcVk) ? TriggerType::MouseButton : TriggerType::Key;
    r.trigger.mode = (act == mask::core::RemapLayerAction::ToggleLayer ||
                      act == mask::core::RemapLayerAction::ToggleUnlockState ||
                      act == mask::core::RemapLayerAction::WarpToMonitor)
        ? TriggerMode::Tap
        : TriggerMode::Hold;

    ActionNode a{};
    switch (act) {
        case mask::core::RemapLayerAction::RemapKey:
            a.kind = ActionNodeKind::KeyAction;
            a.keyAction.mode = KeyActionMode::HoldWhileHeld;
            a.keyAction.vkCode = dstVk;
            a.keyAction.codeStr = VkToCodeString(dstVk);
            a.keyAction.downMs = 0.0;
            a.keyAction.upMs = 0.0;
            r.actions.push_back(std::move(a));
            break;
        case mask::core::RemapLayerAction::BlockKey:
            break; // suppressTrigger=true with 0 actions cleanly suppresses input
        case mask::core::RemapLayerAction::ShiftLayerHold:
            a.kind = ActionNodeKind::LayerAction;
            a.layerAction.mode = LayerActionMode::Momentary;
            a.layerAction.targetLayer = static_cast<uint8_t>(rm.targetLayer & kMaxLayerId);
            r.actions.push_back(std::move(a));
            break;
        case mask::core::RemapLayerAction::ToggleLayer:
            a.kind = ActionNodeKind::LayerAction;
            a.layerAction.mode = LayerActionMode::Toggle;
            a.layerAction.targetLayer = static_cast<uint8_t>(rm.targetLayer & kMaxLayerId);
            r.actions.push_back(std::move(a));
            break;
        case mask::core::RemapLayerAction::ToggleUnlockState:
            a.kind = ActionNodeKind::SetVar;
            a.setVar.name = "__unlocked";
            a.setVar.op = SetVarOp::Toggle;
            a.setVar.value = 1.0;
            r.actions.push_back(std::move(a));
            break;
        case mask::core::RemapLayerAction::WarpToMonitor:
            a.kind = ActionNodeKind::WarpToMonitor;
            a.warpToMonitor.monitorIdx = rm.monitorIndex;
            r.actions.push_back(std::move(a));
            break;
        default:
            break;
    }
    return r;
}

} // namespace

// =====================================================================================
//  TriggerNode & RepeatOutputData Helpers
// =====================================================================================

void TriggerNode::AddSecondaryCode(uint16_t vk, std::string_view code) {
    SecondaryCode sc{};
    sc.vkCode = vk;
    sc.codeStr = code.empty() ? VkToCodeString(vk) : std::string(code);
    secondaryCodes.push_back(std::move(sc));
}

double RepeatOutputData::EffectiveDownMs() const noexcept {
    if (timingMode == RepeatTimingMode::DownUpMs) {
        return (std::isfinite(downMs) && downMs >= 0.0) ? downMs : 0.0;
    }
    if (!std::isfinite(cps) || !(cps > 0.0)) {
        return 0.0;
    }
    const double periodMs = 1000.0 / cps;
    const double frac = std::isfinite(dutyPct) ? std::clamp(dutyPct, 0.0, 100.0) / 100.0 : 0.5;
    return periodMs * frac;
}

double RepeatOutputData::EffectiveUpMs() const noexcept {
    if (timingMode == RepeatTimingMode::DownUpMs) {
        return (std::isfinite(upMs) && upMs >= 0.0) ? upMs : 0.0;
    }
    if (!std::isfinite(cps) || !(cps > 0.0)) {
        return 0.0;
    }
    const double periodMs = 1000.0 / cps;
    return std::max(0.0, periodMs - EffectiveDownMs());
}

double RepeatOutputData::EffectiveCps() const noexcept {
    if (timingMode == RepeatTimingMode::CpsDuty) {
        return (std::isfinite(cps) && cps > 0.0) ? cps : 0.0;
    }
    const double period = EffectiveDownMs() + EffectiveUpMs();
    if (!std::isfinite(period) || !(period > 0.0)) {
        return 0.0;
    }
    return 1000.0 / period;
}

bool RepeatOutputData::IsUnstableTiming() const noexcept {
    const double d = EffectiveDownMs();
    const double u = EffectiveUpMs();
    const double rate = EffectiveCps();
    return (d < 0.05) || (u < 0.05) || (rate > 1000.0) || ((d + u) <= 0.0);
}

void RepeatOutputData::SyncDownUpFromCpsDuty() noexcept {
    downMs = EffectiveDownMs();
    upMs   = EffectiveUpMs();
}

void RepeatOutputData::SyncCpsDutyFromDownUp() noexcept {
    const double d = (std::isfinite(downMs) && downMs >= 0.0) ? downMs : 0.0;
    const double u = (std::isfinite(upMs) && upMs >= 0.0) ? upMs : 0.0;
    const double period = d + u;
    if (period > 0.0 && std::isfinite(period)) {
        cps = 1000.0 / period;
        dutyPct = std::clamp(100.0 * d / period, 0.0, 100.0);
    } else {
        cps = 0.0;
        dutyPct = 50.0;
    }
}

// =====================================================================================
//  RuleChain, RuleProfile, RuleWorkspace Methods
// =====================================================================================

CategoryHint RuleChain::EffectiveCategory() const noexcept {
    if (category != CategoryHint::Auto) {
        return category;
    }
    for (const auto& c : conditions.nodes) {
        if (c.kind == ConditionKind::ScreenRoi || c.kind == ConditionKind::AudioPeak) {
            return CategoryHint::Trigger;
        }
    }
    if (trigger.mode == TriggerMode::Socd) {
        return CategoryHint::Remap;
    }
    bool hasRepeat = false;
    bool hasFlowOrMulti = actions.size() > 1U;
    for (const auto& a : actions) {
        if (a.kind == ActionNodeKind::RepeatOutput) {
            hasRepeat = true;
        } else if (a.kind == ActionNodeKind::LoopStart || a.kind == ActionNodeKind::IfCheck ||
                   a.kind == ActionNodeKind::Wait || a.kind == ActionNodeKind::PointerDelta ||
                   a.kind == ActionNodeKind::LaunchProgram || a.kind == ActionNodeKind::RunCommand) {
            hasFlowOrMulti = true;
        }
    }
    if (hasRepeat && !hasFlowOrMulti) {
        return CategoryHint::Macro;
    }
    if (hasFlowOrMulti) {
        return CategoryHint::Sequence;
    }
    if (actions.size() <= 1U) {
        return CategoryHint::Remap;
    }
    return CategoryHint::Sequence;
}

bool RuleChain::HasUntrustedCommands() const noexcept {
    for (const auto& a : actions) {
        if ((a.kind == ActionNodeKind::LaunchProgram || a.kind == ActionNodeKind::RunCommand) &&
            a.command.untrustedImport) {
            return true;
        }
    }
    return false;
}

void RuleChain::MarkAllCommandsUntrusted(bool untrusted) noexcept {
    for (auto& a : actions) {
        if (a.kind == ActionNodeKind::LaunchProgram || a.kind == ActionNodeKind::RunCommand) {
            a.command.untrustedImport = untrusted;
        }
    }
}

void RuleProfile::EnsureBaseLayer() {
    for (const auto& l : layers) {
        if (l.id == 0U) {
            return;
        }
    }
    LayerDef base{};
    base.id = 0U;
    base.name = "Base";
    base.colorRgb = 0x38BDF8U;
    layers.insert(layers.begin(), std::move(base));
}

const LayerDef* RuleProfile::FindLayer(uint8_t layerId) const noexcept {
    for (const auto& l : layers) {
        if (l.id == layerId) return &l;
    }
    return nullptr;
}

LayerDef* RuleProfile::FindLayer(uint8_t layerId) noexcept {
    for (auto& l : layers) {
        if (l.id == layerId) return &l;
    }
    return nullptr;
}

RuleWorkspace::RuleWorkspace() {
    EnsureValidDefaults();
}

void RuleWorkspace::EnsureValidDefaults() {
    globalBase.schemaVersion = kRuleSchemaVersion;
    globalBase.profileId = "global-base";
    if (globalBase.name.empty()) {
        globalBase.name = "Global Base";
    }
    globalBase.inheritsGlobal = false;
    globalBase.EnsureBaseLayer();

    if (profiles.empty()) {
        RuleProfile def{};
        def.schemaVersion = kRuleSchemaVersion;
        def.profileId = "default";
        def.name = "Default";
        def.inheritsGlobal = true;
        def.EnsureBaseLayer();
        profiles.push_back(std::move(def));
    } else {
        for (auto& p : profiles) {
            p.schemaVersion = kRuleSchemaVersion;
            if (p.profileId.empty()) {
                p.profileId = GenerateUniqueId("prof");
            }
            if (p.name.empty()) {
                p.name = "Profile";
            }
            p.EnsureBaseLayer();
        }
    }
    if (activeProfileIdx >= profiles.size()) {
        activeProfileIdx = 0U;
    }
}

RuleProfile RuleWorkspace::ResolveEffectiveProfile(size_t profIdx) const {
    if (profIdx >= profiles.size()) {
        return globalBase;
    }
    const RuleProfile& prof = profiles[profIdx];
    RuleProfile effective = prof;
    effective.schemaVersion = kRuleSchemaVersion;
    effective.EnsureBaseLayer();

    if (!prof.inheritsGlobal) {
        return effective;
    }

    // Merge Global Base layers (profile layer definitions override by id)
    for (const auto& gl : globalBase.layers) {
        if (effective.FindLayer(gl.id) == nullptr) {
            effective.layers.push_back(gl);
        }
    }
    std::sort(effective.layers.begin(), effective.layers.end(),
              [](const LayerDef& a, const LayerDef& b) noexcept { return a.id < b.id; });

    // Merge rules: Global Base rules in order, overridden by matching profile rule id,
    // then remaining profile rules appended in order.
    std::unordered_map<std::string_view, const RuleChain*> overrides;
    overrides.reserve(prof.rules.size());
    for (const auto& pr : prof.rules) {
        if (!pr.id.empty()) {
            overrides[pr.id] = &pr;
        }
    }

    std::vector<RuleChain> merged;
    merged.reserve(globalBase.rules.size() + prof.rules.size());
    std::unordered_map<std::string_view, bool> consumedOverrides;
    consumedOverrides.reserve(prof.rules.size());

    for (const auto& gr : globalBase.rules) {
        if (!gr.id.empty()) {
            const auto it = overrides.find(gr.id);
            if (it != overrides.end()) {
                merged.push_back(*it->second);
                consumedOverrides[gr.id] = true;
                continue;
            }
        }
        merged.push_back(gr);
    }

    for (const auto& pr : prof.rules) {
        if (!pr.id.empty() && consumedOverrides.find(pr.id) != consumedOverrides.end()) {
            continue;
        }
        merged.push_back(pr);
    }

    effective.rules = std::move(merged);
    return effective;
}

bool RuleWorkspace::DeleteProfile(size_t profIdx) noexcept {
    if (profiles.size() <= 1U || profIdx >= profiles.size()) {
        return false;
    }
    profiles.erase(profiles.begin() + static_cast<ptrdiff_t>(profIdx));
    if (activeProfileIdx >= profiles.size()) {
        activeProfileIdx = profiles.size() - 1U;
    }
    return true;
}

std::string RuleWorkspace::ResolveDeviceDisplayName(
    std::string_view deviceId,
    uint16_t vid,
    uint16_t pid
) const {
    if (deviceId.empty() || deviceId == "any") {
        return "Any device";
    }
    for (const auto& n : deviceNicknames) {
        if (!n.deviceId.empty() && n.deviceId == deviceId && !n.nickname.empty()) {
            return n.nickname;
        }
    }
    if (vid != 0U || pid != 0U) {
        for (const auto& n : deviceNicknames) {
            if (n.vid == vid && n.pid == pid && !n.nickname.empty()) {
                return n.nickname;
            }
        }
    }
    return std::string(deviceId);
}

void RuleWorkspace::SetDeviceNickname(const DeviceNickname& nick) {
    if (nick.deviceId.empty()) return;
    for (auto& existing : deviceNicknames) {
        if (existing.deviceId == nick.deviceId) {
            existing = nick;
            return;
        }
    }
    deviceNicknames.push_back(nick);
}

// =====================================================================================
//  Templates
// =====================================================================================

RuleChain CreateRuleFromTemplate(TemplateKind kind) {
    RuleChain r{};
    r.id = GenerateUniqueId("rule");
    r.settings.concurrency = ConcurrencyPolicy::Restart;
    r.settings.maxParallelInstances = 4U;
    r.settings.exclusiveMouseLock = false;
    r.settings.jitter = JitterConfig{JitterMode::Exact, 0U};

    switch (kind) {
        case TemplateKind::BlankChain:
            r.name = "Blank Rule";
            r.category = CategoryHint::Auto;
            r.enabled = false;
            r.expanded = true;
            r.trigger.type = TriggerType::Key;
            r.trigger.mode = TriggerMode::Hold;
            break;

        case TemplateKind::SimpleRemap: {
            r.name = "Simple Remap";
            r.category = CategoryHint::Remap;
            r.enabled = false;
            r.expanded = true;
            r.settings.suppressTrigger = true;
            r.trigger.type = TriggerType::Key;
            r.trigger.mode = TriggerMode::Hold;
            ActionNode a{};
            a.kind = ActionNodeKind::KeyAction;
            a.keyAction.mode = KeyActionMode::HoldWhileHeld;
            a.keyAction.downMs = 0.0;
            a.keyAction.upMs = 0.0;
            r.actions.push_back(std::move(a));
            break;
        }

        case TemplateKind::RapidFireRepeat: {
            r.name = "Rapid Fire";
            r.category = CategoryHint::Macro;
            r.enabled = false;
            r.expanded = true;
            r.trigger.type = TriggerType::MouseButton;
            r.trigger.vkCode = VK_XBUTTON1;
            r.trigger.codeStr = VkToCodeString(VK_XBUTTON1);
            r.trigger.mode = TriggerMode::Hold;
            ActionNode a{};
            a.kind = ActionNodeKind::RepeatOutput;
            a.repeatOutput.vkCode = VK_LBUTTON;
            a.repeatOutput.codeStr = VkToCodeString(VK_LBUTTON);
            a.repeatOutput.timingMode = RepeatTimingMode::CpsDuty;
            a.repeatOutput.cps = 20.0;
            a.repeatOutput.dutyPct = 50.0;
            a.repeatOutput.SyncDownUpFromCpsDuty();
            a.repeatOutput.repeats = 0U;
            r.actions.push_back(std::move(a));
            break;
        }

        case TemplateKind::ScreenTriggerBot: {
            r.name = "Screen Trigger";
            r.category = CategoryHint::Trigger;
            r.enabled = false;
            r.expanded = true;
            r.settings.cooldownMs = 20U;
            r.trigger.type = TriggerType::AlwaysActive;
            r.trigger.mode = TriggerMode::AlwaysActive;

            ConditionNode cond{};
            cond.kind = ConditionKind::ScreenRoi;
            cond.screenRoi.colorSpace = ColorSpaceMode::Rgb;
            cond.screenRoi.matchMode = RoiMatchMode::ColorMatch;
            cond.screenRoi.matchRule = mask::core::ColorTriggerMatchRule::AnyPixel;
            cond.screenRoi.anchor = RoiAnchor::ScreenCenter;
            cond.screenRoi.radiusPx = 0U;
            cond.screenRoi.reactionDelayMs = 0.0;
            cond.screenRoi.reactionJitterMs = 0.0;
            r.conditions.op = ConditionGroupOp::And;
            r.conditions.nodes.push_back(std::move(cond));

            ActionNode a{};
            a.kind = ActionNodeKind::KeyAction;
            a.keyAction.mode = KeyActionMode::Tap;
            a.keyAction.vkCode = VK_LBUTTON;
            a.keyAction.codeStr = VkToCodeString(VK_LBUTTON);
            a.keyAction.downMs = 15.0;
            a.keyAction.upMs = 0.0;
            r.actions.push_back(std::move(a));
            break;
        }

        case TemplateKind::MultiStepSequence: {
            r.name = "Multi-Step Sequence";
            r.category = CategoryHint::Sequence;
            r.enabled = false;
            r.expanded = true;
            r.trigger.type = TriggerType::Key;
            r.trigger.mode = TriggerMode::Tap;

            ActionNode s1{};
            s1.kind = ActionNodeKind::KeyAction;
            s1.keyAction.mode = KeyActionMode::Tap;
            s1.keyAction.vkCode = '1';
            s1.keyAction.codeStr = "1";
            s1.keyAction.downMs = 25.0;
            s1.keyAction.upMs = 0.0;

            ActionNode w{};
            w.kind = ActionNodeKind::Wait;
            w.wait.waitMs = 100.0;

            ActionNode s2{};
            s2.kind = ActionNodeKind::KeyAction;
            s2.keyAction.mode = KeyActionMode::Tap;
            s2.keyAction.vkCode = '2';
            s2.keyAction.codeStr = "2";
            s2.keyAction.downMs = 25.0;
            s2.keyAction.upMs = 0.0;

            r.actions.push_back(std::move(s1));
            r.actions.push_back(std::move(w));
            r.actions.push_back(std::move(s2));
            break;
        }
    }

    return r;
}

// =====================================================================================
//  Sanitization
// =====================================================================================

void SanitizeConditionNode(ConditionNode& node) {
    if (static_cast<uint8_t>(node.kind) > static_cast<uint8_t>(ConditionKind::StateCheck)) {
        node.kind = ConditionKind::ScreenRoi;
    }
    if (static_cast<uint8_t>(node.onFail) > static_cast<uint8_t>(ConditionFailPolicy::SkipNextNode)) {
        node.onFail = ConditionFailPolicy::BlockChain;
    }

    auto& roi = node.screenRoi;
    if (static_cast<uint8_t>(roi.colorSpace) > static_cast<uint8_t>(ColorSpaceMode::Rgb)) {
        roi.colorSpace = ColorSpaceMode::Rgb;
    }
    if (static_cast<uint8_t>(roi.matchMode) > static_cast<uint8_t>(RoiMatchMode::TemplateSad)) {
        roi.matchMode = RoiMatchMode::ColorMatch;
    }
    if (static_cast<uint8_t>(roi.matchRule) > static_cast<uint8_t>(mask::core::ColorTriggerMatchRule::ZoneAverage)) {
        roi.matchRule = mask::core::ColorTriggerMatchRule::AnyPixel;
    }
    if (static_cast<uint8_t>(roi.anchor) > static_cast<uint8_t>(RoiAnchor::CursorRelative)) {
        roi.anchor = RoiAnchor::ScreenCenter;
    }
    roi.radiusPx = std::min<uint8_t>(roi.radiusPx, 16U);
    roi.monitorIndex = std::min<uint8_t>(roi.monitorIndex, 7U);
    roi.persistenceFrames = std::max<uint32_t>(roi.persistenceFrames, 1U);
    if (!std::isfinite(roi.reactionDelayMs) || roi.reactionDelayMs < 0.0) {
        roi.reactionDelayMs = 0.0;
    }
    if (!std::isfinite(roi.reactionJitterMs) || roi.reactionJitterMs < 0.0) {
        roi.reactionJitterMs = 0.0;
    }
    if (roi.templateSize != 16U && roi.templateSize != 32U) {
        roi.templateSize = 16U;
    }
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(roi.targetColor[i])) roi.targetColor[i] = 0.0f;
        if (!std::isfinite(roi.tolerance[i]) || roi.tolerance[i] < 0.0f) roi.tolerance[i] = 0.0f;
    }

    auto& ap = node.audioPeak;
    if (static_cast<uint8_t>(ap.band) > static_cast<uint8_t>(AudioBand::High)) {
        ap.band = AudioBand::Full;
    }
    if (!std::isfinite(ap.thresholdDb)) ap.thresholdDb = -20.0f;
    ap.thresholdDb = std::clamp(ap.thresholdDb, -120.0f, 6.0f);

    auto& sc = node.stateCheck;
    if (static_cast<uint8_t>(sc.kind) > static_cast<uint8_t>(StateCheckKind::RandomChance)) {
        sc.kind = StateCheckKind::KeyHeld;
    }
    if (static_cast<uint8_t>(sc.compareOp) > static_cast<uint8_t>(CompareOp::Le)) {
        sc.compareOp = CompareOp::Eq;
    }
    sc.layerId = std::min<uint8_t>(sc.layerId, kMaxLayerId);
    if (sc.vkCode != 0U && sc.codeStr.empty()) {
        sc.codeStr = VkToCodeString(sc.vkCode);
    } else if (sc.vkCode == 0U && !sc.codeStr.empty()) {
        sc.vkCode = CodeStringToVk(sc.codeStr);
    }
    if (!std::isfinite(sc.compareVal)) {
        sc.compareVal = 0.0;
    }
}

void SanitizeActionNode(ActionNode& node) {
    if (static_cast<uint8_t>(node.kind) > static_cast<uint8_t>(ActionNodeKind::StopFlow)) {
        node.kind = ActionNodeKind::Wait;
    }

    auto sanitizeOptJitter = [](std::optional<JitterConfig>& j) noexcept {
        if (!j.has_value()) return;
        if (static_cast<uint8_t>(j->mode) > static_cast<uint8_t>(JitterMode::Gaussian)) {
            j->mode = JitterMode::Exact;
        }
        j->percent = std::min<uint8_t>(j->percent, 50U);
    };

    switch (node.kind) {
        case ActionNodeKind::KeyAction: {
            auto& ka = node.keyAction;
            if (static_cast<uint8_t>(ka.mode) > static_cast<uint8_t>(KeyActionMode::UpOnly)) {
                ka.mode = KeyActionMode::Tap;
            }
            if (ka.vkCode != 0U && ka.codeStr.empty()) ka.codeStr = VkToCodeString(ka.vkCode);
            else if (ka.vkCode == 0U && !ka.codeStr.empty()) ka.vkCode = CodeStringToVk(ka.codeStr);
            if (!std::isfinite(ka.downMs) || ka.downMs < 0.0) ka.downMs = 0.0;
            if (!std::isfinite(ka.upMs) || ka.upMs < 0.0) ka.upMs = 0.0;
            sanitizeOptJitter(ka.jitterOverride);
            break;
        }
        case ActionNodeKind::RepeatOutput: {
            auto& ro = node.repeatOutput;
            if (static_cast<uint8_t>(ro.timingMode) > static_cast<uint8_t>(RepeatTimingMode::DownUpMs)) {
                ro.timingMode = RepeatTimingMode::CpsDuty;
            }
            if (ro.vkCode != 0U && ro.codeStr.empty()) ro.codeStr = VkToCodeString(ro.vkCode);
            else if (ro.vkCode == 0U && !ro.codeStr.empty()) ro.vkCode = CodeStringToVk(ro.codeStr);
            if (!std::isfinite(ro.cps) || ro.cps < 0.0) ro.cps = 0.0;
            if (!std::isfinite(ro.dutyPct)) ro.dutyPct = 50.0;
            ro.dutyPct = std::clamp(ro.dutyPct, 0.0, 100.0);
            if (!std::isfinite(ro.downMs) || ro.downMs < 0.0) ro.downMs = 0.0;
            if (!std::isfinite(ro.upMs) || ro.upMs < 0.0) ro.upMs = 0.0;
            ro.mouseDeltaX = std::clamp<int32_t>(ro.mouseDeltaX, -5000, 5000);
            ro.mouseDeltaY = std::clamp<int32_t>(ro.mouseDeltaY, -5000, 5000);
            sanitizeOptJitter(ro.jitterOverride);
            break;
        }
        case ActionNodeKind::PointerDelta: {
            auto& pd = node.pointerDelta;
            if (static_cast<uint8_t>(pd.mode) > static_cast<uint8_t>(PointerDeltaMode::Scroll)) {
                pd.mode = PointerDeltaMode::RelativeBezier;
            }
            if (pd.curve.size() < 3U && pd.mode == PointerDeltaMode::RelativeBezier) {
                pd.curve = {{0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}};
            }
            if (!std::isfinite(pd.durationMs) || pd.durationMs < 0.0) pd.durationMs = 0.0;
            if (!std::isfinite(pd.smoothing)) pd.smoothing = 0.5f;
            pd.smoothing = std::clamp(pd.smoothing, 0.0f, 1.0f);
            if (!std::isfinite(pd.variancePx[0]) || pd.variancePx[0] < 0.0f) pd.variancePx[0] = 0.0f;
            if (!std::isfinite(pd.variancePx[1]) || pd.variancePx[1] < 0.0f) pd.variancePx[1] = 0.0f;
            break;
        }
        case ActionNodeKind::Wait:
            if (!std::isfinite(node.wait.waitMs) || node.wait.waitMs < 0.0) node.wait.waitMs = 0.0;
            SanitizeConditionNode(node.wait.condition);
            sanitizeOptJitter(node.wait.jitterOverride);
            break;
        case ActionNodeKind::LoopStart:
            SanitizeConditionNode(node.loopStart.whileCondition);
            break;
        case ActionNodeKind::IfCheck:
            SanitizeConditionNode(node.ifCheck.condition);
            break;
        case ActionNodeKind::LayerAction:
            if (static_cast<uint8_t>(node.layerAction.mode) > static_cast<uint8_t>(LayerActionMode::Set)) {
                node.layerAction.mode = LayerActionMode::Momentary;
            }
            node.layerAction.targetLayer = std::min<uint8_t>(node.layerAction.targetLayer, kMaxLayerId);
            break;
        case ActionNodeKind::SetVar:
            if (static_cast<uint8_t>(node.setVar.op) > static_cast<uint8_t>(SetVarOp::Toggle)) {
                node.setVar.op = SetVarOp::Set;
            }
            if (!std::isfinite(node.setVar.value)) node.setVar.value = 0.0;
            break;
        case ActionNodeKind::GamepadOutput:
            if (static_cast<uint8_t>(node.gamepadOutput.target) > static_cast<uint8_t>(GamepadOutputTarget::RightTrigger)) {
                node.gamepadOutput.target = GamepadOutputTarget::Button;
            }
            if (!std::isfinite(node.gamepadOutput.value)) node.gamepadOutput.value = 0.0f;
            if (!std::isfinite(node.gamepadOutput.durationMs) || node.gamepadOutput.durationMs < 0.0) {
                node.gamepadOutput.durationMs = 0.0;
            }
            break;
        case ActionNodeKind::WarpToMonitor:
            node.warpToMonitor.monitorIdx = std::clamp<int32_t>(node.warpToMonitor.monitorIdx, 0, 7);
            break;
        case ActionNodeKind::StopFlow:
            if (static_cast<uint8_t>(node.stopFlow.scope) > static_cast<uint8_t>(StopScope::AllFlows)) {
                node.stopFlow.scope = StopScope::ThisRun;
            }
            break;
        default:
            break;
    }
}

void SanitizeRuleChain(RuleChain& rule) {
    if (rule.id.empty()) {
        rule.id = GenerateUniqueId("rule");
    }
    if (rule.name.empty()) {
        rule.name = "Rule";
    }
    if (static_cast<uint8_t>(rule.category) > static_cast<uint8_t>(CategoryHint::Sequence)) {
        rule.category = CategoryHint::Auto;
    }

    auto& s = rule.settings;
    if (static_cast<uint8_t>(s.priority) > static_cast<uint8_t>(ChainPriority::Realtime)) {
        s.priority = ChainPriority::Normal;
    }
    if (static_cast<uint8_t>(s.concurrency) > static_cast<uint8_t>(ConcurrencyPolicy::Parallel)) {
        s.concurrency = ConcurrencyPolicy::Restart;
    }
    s.maxParallelInstances = std::clamp<uint8_t>(s.maxParallelInstances, 1U, 8U);
    if (s.deviceId.empty()) {
        s.deviceId = "any";
    }
    if (!std::isfinite(s.speedScale)) s.speedScale = 1.0f;
    s.speedScale = std::clamp(s.speedScale, 0.25f, 4.0f);
    s.jitter = JitterConfig{JitterMode::Exact, 0U};
    if (static_cast<uint8_t>(s.feedback) > static_cast<uint8_t>(FeedbackMode::Toast)) {
        s.feedback = FeedbackMode::None;
    }

    auto& tr = rule.trigger;
    if (static_cast<uint8_t>(tr.type) > static_cast<uint8_t>(TriggerType::AlwaysActive)) {
        tr.type = TriggerType::Key;
    }
    if (static_cast<uint8_t>(tr.mode) > static_cast<uint8_t>(TriggerMode::Release)) {
        tr.mode = TriggerMode::Hold;
    }
    if (static_cast<uint8_t>(tr.socdMode) > static_cast<uint8_t>(SocdMode::AbsolutePrimary)) {
        tr.socdMode = SocdMode::LastInput;
    }
    if (tr.vkCode != 0U && tr.codeStr.empty()) tr.codeStr = VkToCodeString(tr.vkCode);
    else if (tr.vkCode == 0U && !tr.codeStr.empty()) tr.vkCode = CodeStringToVk(tr.codeStr);
    for (auto& sc : tr.secondaryCodes) {
        if (sc.vkCode != 0U && sc.codeStr.empty()) sc.codeStr = VkToCodeString(sc.vkCode);
        else if (sc.vkCode == 0U && !sc.codeStr.empty()) sc.vkCode = CodeStringToVk(sc.codeStr);
    }

    if (static_cast<uint8_t>(rule.conditions.op) > static_cast<uint8_t>(ConditionGroupOp::Or)) {
        rule.conditions.op = ConditionGroupOp::And;
    }
    if (rule.conditions.nodes.size() > kMaxConditionNodesPerGroup) {
        rule.conditions.nodes.resize(kMaxConditionNodesPerGroup);
    }
    for (auto& c : rule.conditions.nodes) {
        SanitizeConditionNode(c);
    }
    for (auto& a : rule.actions) {
        SanitizeActionNode(a);
    }
}

void SanitizeRuleProfile(RuleProfile& profile) {
    profile.schemaVersion = kRuleSchemaVersion;
    if (profile.profileId.empty()) {
        profile.profileId = GenerateUniqueId("prof");
    }
    if (profile.name.empty()) {
        profile.name = "Profile";
    }
    for (auto& l : profile.layers) {
        l.id = std::min<uint8_t>(l.id, kMaxLayerId);
        if (l.name.empty()) {
            l.name = (l.id == 0U) ? "Base" : ("Layer " + std::to_string(l.id));
        }
        if (!std::isfinite(l.mouseCurve.sensMultiplier)) l.mouseCurve.sensMultiplier = 1.0f;
        l.mouseCurve.sensMultiplier = std::clamp(l.mouseCurve.sensMultiplier, 0.05f, 20.0f);
        if (!std::isfinite(l.mouseCurve.accelStrength)) l.mouseCurve.accelStrength = 0.0f;
        l.mouseCurve.accelStrength = std::clamp(l.mouseCurve.accelStrength, 0.0f, 10.0f);
        if (!std::isfinite(l.mouseCurve.xScale)) l.mouseCurve.xScale = 1.0f;
        if (!std::isfinite(l.mouseCurve.yScale)) l.mouseCurve.yScale = 1.0f;

        auto& gp = l.gamepadProfile;
        if (!std::isfinite(gp.innerDeadzone)) gp.innerDeadzone = 0.08f;
        if (!std::isfinite(gp.outerDeadzone)) gp.outerDeadzone = 0.95f;
        gp.innerDeadzone = std::clamp(gp.innerDeadzone, 0.0f, 0.5f);
        gp.outerDeadzone = std::clamp(gp.outerDeadzone, gp.innerDeadzone + 0.05f, 1.0f);
        if (!std::isfinite(gp.outerSprintThreshold)) gp.outerSprintThreshold = 0.85f;
        gp.outerSprintThreshold = std::clamp(gp.outerSprintThreshold, 0.1f, 1.0f);
        if (!std::isfinite(gp.responseGamma)) gp.responseGamma = 1.0f;
        gp.responseGamma = std::clamp(gp.responseGamma, 0.25f, 4.0f);
    }
    profile.EnsureBaseLayer();
    for (auto& r : profile.rules) {
        SanitizeRuleChain(r);
    }
}

void SanitizeRuleWorkspace(RuleWorkspace& workspace) {
    SanitizeRuleProfile(workspace.globalBase);
    workspace.globalBase.profileId = "global-base";
    if (workspace.globalBase.name.empty()) {
        workspace.globalBase.name = "Global Base";
    }
    workspace.globalBase.inheritsGlobal = false;

    for (auto& p : workspace.profiles) {
        SanitizeRuleProfile(p);
    }
    workspace.EnsureValidDefaults();
}

// =====================================================================================
//  String, Unique ID, and VK <-> CodeString Helpers
// =====================================================================================

std::string GenerateUniqueId(std::string_view prefix) {
    static std::atomic<uint64_t> s_counter{1ULL};
    const uint64_t seq = s_counter.fetch_add(1ULL, std::memory_order_relaxed);
    const uint64_t tick = static_cast<uint64_t>(GetTickCount64());
    char buf[64]{};
    const std::string_view pfx = prefix.empty() ? std::string_view("id") : prefix;
    std::snprintf(buf, sizeof(buf), "%.*s_%llx_%llu",
                  static_cast<int>(std::min<size_t>(pfx.size(), 16U)), pfx.data(),
                  static_cast<unsigned long long>(tick & 0xFFFFFFFFULL),
                  static_cast<unsigned long long>(seq));
    return std::string(buf);
}

std::string WideToUtf8(std::wstring_view ws) {
    if (ws.empty()) {
        return {};
    }
    if (ws.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    int needed = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    DWORD flags = WC_ERR_INVALID_CHARS;
    if (needed <= 0) {
        flags = 0U;
        needed = WideCharToMultiByte(
            CP_UTF8, 0U, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            return {};
        }
    }
    std::string out(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, flags, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr) != needed) {
        return {};
    }
    return out;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed) != needed) {
        return {};
    }
    return out;
}

std::string VkToCodeString(uint16_t vk) {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U) return {};
    switch (b) {
        case VK_LBUTTON:             return "VK_LBUTTON";
        case VK_RBUTTON:             return "VK_RBUTTON";
        case VK_MBUTTON:             return "VK_MBUTTON";
        case VK_XBUTTON1:            return "VK_XBUTTON1";
        case VK_XBUTTON2:            return "VK_XBUTTON2";
        case mask::core::kVkWheelUp: return "VK_WHEEL_UP";
        case mask::core::kVkWheelDown: return "VK_WHEEL_DOWN";
        case VK_BACK:                return "VK_BACK";
        case VK_TAB:                 return "VK_TAB";
        case VK_RETURN:              return "VK_RETURN";
        case VK_SHIFT:               return "VK_SHIFT";
        case VK_CONTROL:             return "VK_CONTROL";
        case VK_MENU:                return "VK_MENU";
        case VK_PAUSE:               return "VK_PAUSE";
        case VK_CAPITAL:             return "VK_CAPITAL";
        case VK_ESCAPE:              return "VK_ESCAPE";
        case VK_SPACE:               return "VK_SPACE";
        case VK_PRIOR:               return "VK_PRIOR";
        case VK_NEXT:                return "VK_NEXT";
        case VK_END:                 return "VK_END";
        case VK_HOME:                return "VK_HOME";
        case VK_LEFT:                return "VK_LEFT";
        case VK_UP:                  return "VK_UP";
        case VK_RIGHT:               return "VK_RIGHT";
        case VK_DOWN:                return "VK_DOWN";
        case VK_SNAPSHOT:            return "VK_SNAPSHOT";
        case VK_INSERT:              return "VK_INSERT";
        case VK_DELETE:              return "VK_DELETE";
        case VK_LWIN:                return "VK_LWIN";
        case VK_RWIN:                return "VK_RWIN";
        case VK_APPS:                return "VK_APPS";
        case VK_LSHIFT:              return "VK_LSHIFT";
        case VK_RSHIFT:              return "VK_RSHIFT";
        case VK_LCONTROL:            return "VK_LCONTROL";
        case VK_RCONTROL:            return "VK_RCONTROL";
        case VK_LMENU:               return "VK_LMENU";
        case VK_RMENU:               return "VK_RMENU";
        case VK_NUMLOCK:             return "VK_NUMLOCK";
        case VK_SCROLL:              return "VK_SCROLL";
        default: break;
    }
    if ((b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z')) {
        return std::string(1U, static_cast<char>(b));
    }
    if (b >= VK_F1 && b <= VK_F24) {
        return "VK_F" + std::to_string(b - VK_F1 + 1U);
    }
    if (b >= VK_NUMPAD0 && b <= VK_NUMPAD9) {
        return "VK_NUMPAD" + std::to_string(b - VK_NUMPAD0);
    }
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "VK_0x%02X", static_cast<unsigned>(b));
    return std::string(buf);
}

uint16_t CodeStringToVk(std::string_view codeStr) noexcept {
    if (codeStr.empty()) return 0U;
    if (codeStr.size() == 1U) {
        const auto c = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(codeStr[0])));
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
            return static_cast<uint16_t>(c);
        }
    }
    struct NamedVk { const char* name; uint16_t vk; };
    static constexpr NamedVk kTable[] = {
        {"VK_LBUTTON", VK_LBUTTON}, {"VK_RBUTTON", VK_RBUTTON}, {"VK_MBUTTON", VK_MBUTTON},
        {"VK_XBUTTON1", VK_XBUTTON1}, {"VK_XBUTTON2", VK_XBUTTON2},
        {"VK_WHEEL_UP", mask::core::kVkWheelUp}, {"VK_WHEEL_DOWN", mask::core::kVkWheelDown},
        {"VK_BACK", VK_BACK}, {"VK_TAB", VK_TAB}, {"VK_RETURN", VK_RETURN},
        {"VK_SHIFT", VK_SHIFT}, {"VK_CONTROL", VK_CONTROL}, {"VK_MENU", VK_MENU},
        {"VK_PAUSE", VK_PAUSE}, {"VK_CAPITAL", VK_CAPITAL}, {"VK_ESCAPE", VK_ESCAPE},
        {"VK_SPACE", VK_SPACE}, {"VK_PRIOR", VK_PRIOR}, {"VK_NEXT", VK_NEXT},
        {"VK_END", VK_END}, {"VK_HOME", VK_HOME},
        {"VK_LEFT", VK_LEFT}, {"VK_UP", VK_UP}, {"VK_RIGHT", VK_RIGHT}, {"VK_DOWN", VK_DOWN},
        {"VK_SNAPSHOT", VK_SNAPSHOT}, {"VK_INSERT", VK_INSERT}, {"VK_DELETE", VK_DELETE},
        {"VK_LWIN", VK_LWIN}, {"VK_RWIN", VK_RWIN}, {"VK_APPS", VK_APPS},
        {"VK_LSHIFT", VK_LSHIFT}, {"VK_RSHIFT", VK_RSHIFT},
        {"VK_LCONTROL", VK_LCONTROL}, {"VK_RCONTROL", VK_RCONTROL},
        {"VK_LMENU", VK_LMENU}, {"VK_RMENU", VK_RMENU},
        {"VK_NUMLOCK", VK_NUMLOCK}, {"VK_SCROLL", VK_SCROLL},
    };
    for (const auto& e : kTable) {
        if (EqualsIgnoreCaseAscii(codeStr, e.name)) {
            return e.vk;
        }
    }
    if (codeStr.size() >= 4U && EqualsIgnoreCaseAscii(codeStr.substr(0U, 4U), "VK_F")) {
        int fn = 0;
        for (size_t i = 4U; i < codeStr.size(); ++i) {
            if (codeStr[i] < '0' || codeStr[i] > '9') { fn = 0; break; }
            fn = fn * 10 + (codeStr[i] - '0');
        }
        if (fn >= 1 && fn <= 24) {
            return static_cast<uint16_t>(VK_F1 + (fn - 1));
        }
    }
    if (codeStr.size() == 10U && EqualsIgnoreCaseAscii(codeStr.substr(0U, 9U), "VK_NUMPAD")) {
        if (codeStr[9] >= '0' && codeStr[9] <= '9') {
            return static_cast<uint16_t>(VK_NUMPAD0 + (codeStr[9] - '0'));
        }
    }
    if (codeStr.size() > 5U && EqualsIgnoreCaseAscii(codeStr.substr(0U, 5U), "VK_0x")) {
        const std::string_view hex = codeStr.substr(5U);
        unsigned val = 0U;
        const auto res = std::from_chars(hex.data(), hex.data() + hex.size(), val, 16);
        if (res.ec == std::errc{} && res.ptr == hex.data() + hex.size() && val <= 255U) {
            return static_cast<uint16_t>(val);
        }
    }
    return 0U;
}

// =====================================================================================
//  One-Way Legacy Binary Migration (.bin + .bak preservation) -> RuleWorkspace v3
// =====================================================================================

bool MigrateLegacyBinsToWorkspace(const wchar_t* dirPath, RuleWorkspace& outWorkspace) {
    if (dirPath == nullptr || dirPath[0] == L'\0') {
        return false;
    }

    const std::wstring dir(dirPath);
    RuleWorkspace migrated{};
    migrated.profiles.clear();

    bool migratedAnyFile = false;
    std::vector<std::wstring> filesToBackup;

    for (uint8_t bank = 0U; bank < kLegacyBankCount; ++bank) {
        const std::wstring profFile  = BuildLegacyPath(dir, L"profiles", bank);
        const std::wstring seqFile   = BuildLegacyPath(dir, L"sequences", bank);
        const std::wstring trigFile  = BuildLegacyPath(dir, L"triggers", bank);
        const std::wstring remapFile = BuildLegacyPath(dir, L"remaps", bank);

        auto macros   = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
        auto seqs     = std::make_unique<std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>>();
        auto triggers = std::make_unique<std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>>();
        auto remaps   = std::make_unique<std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>>();

        uint32_t profVer = 0U;
        bool hasProf = ReadProfilesBin(profFile, *macros, profVer);
        if (!hasProf) {
            hasProf = ReadProfilesBin(profFile + L".bak", *macros, profVer);
        } else {
            filesToBackup.push_back(profFile);
        }

        bool hasSeq = ReadSequencesBin(seqFile, *seqs);
        if (!hasSeq) {
            hasSeq = ReadSequencesBin(seqFile + L".bak", *seqs);
        } else {
            filesToBackup.push_back(seqFile);
        }

        bool hasTrig = ReadTriggersBin(trigFile, *triggers);
        if (!hasTrig) {
            hasTrig = ReadTriggersBin(trigFile + L".bak", *triggers);
        } else {
            filesToBackup.push_back(trigFile);
        }

        bool hasRemap = ReadRemapsBin(remapFile, *remaps);
        if (!hasRemap) {
            hasRemap = ReadRemapsBin(remapFile + L".bak", *remaps);
        } else {
            filesToBackup.push_back(remapFile);
        }

        if (!hasProf && !hasSeq && !hasTrig && !hasRemap) {
            continue;
        }
        migratedAnyFile = true;

        RuleProfile prof{};
        prof.schemaVersion = kRuleSchemaVersion;
        prof.profileId = "legacy-bank-" + std::to_string(static_cast<unsigned>(bank + 1U));
        prof.name = "Profile " + std::to_string(static_cast<unsigned>(bank + 1U));
        prof.inheritsGlobal = true;
        for (uint8_t lid = 0U; lid < static_cast<uint8_t>(mask::core::kMaxRemapLayers); ++lid) {
            LayerDef ld{};
            ld.id = lid;
            ld.name = (lid == 0U) ? "Base" : ("Layer " + std::to_string(lid));
            static constexpr uint32_t kLayerColors[4] = {0x38BDF8U, 0xA855F7U, 0x34D399U, 0xF59E0BU};
            ld.colorRgb = kLayerColors[lid];
            prof.layers.push_back(std::move(ld));
        }

        if (hasProf) {
            for (size_t i = 0U; i < mask::core::kMaxMacroSlots; ++i) {
                const auto& m = (*macros)[i];
                const bool inUse = (m.reserved[0] != 0U) || (m.triggerVk != 0U) || SanitizeRawBool(m.enabled);
                if (!inUse) continue;
                prof.rules.push_back(ConvertLegacyMacroToRule(m, i));
            }
        }
        if (hasSeq) {
            for (size_t i = 0U; i < mask::core::kMaxComplexSequences; ++i) {
                const auto& q = (*seqs)[i];
                if (!SanitizeRawBool(q.inUse)) continue;
                prof.rules.push_back(ConvertLegacySequenceToRule(q, i));
            }
        }
        if (hasTrig) {
            for (size_t i = 0U; i < mask::core::kMaxColorTriggers; ++i) {
                const auto& t = (*triggers)[i];
                if (!SanitizeRawBool(t.inUse)) continue;
                prof.rules.push_back(ConvertLegacyTriggerToRule(t, i, *macros, *seqs));
            }
        }
        if (hasRemap) {
            for (size_t i = 0U; i < mask::core::kMaxRemapRules; ++i) {
                const auto& rm = (*remaps)[i];
                if (!SanitizeRawBool(rm.inUse)) continue;
                prof.rules.push_back(ConvertLegacyRemapToRule(rm, i, migrated));
            }
        }

        if (bank == 0U || !prof.rules.empty()) {
            migrated.profiles.push_back(std::move(prof));
        }
    }

    if (!migratedAnyFile) {
        return false;
    }

    for (const auto& f : filesToBackup) {
        PreserveLegacyBackup(f);
    }

    SanitizeRuleWorkspace(migrated);
    outWorkspace = std::move(migrated);
    return true;
}

} // namespace mask::rules

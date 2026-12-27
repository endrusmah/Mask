// One-way legacy binary (.bin/.bak) migration into RuleWorkspace v3.

#include "rule_model_internal.hpp"

namespace mask::rules {

using detail::IsMouseVk;
using detail::SanitizeRawBool;

namespace {

inline constexpr uint32_t kLegacyProfilesMagic   = 0x4D41534BU; // 'MASK'
inline constexpr uint32_t kLegacySequencesMagic  = 0x4D534551U; // 'MSEQ'
inline constexpr uint32_t kLegacyTriggersMagic   = 0x4D545247U; // 'MTRG'
inline constexpr uint32_t kLegacyRemapsMagic     = 0x4D524D50U; // 'MRMP'
inline constexpr uint8_t  kLegacyBankCount       = 3U;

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

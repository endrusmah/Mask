// Schema v3 JSON public API: workspace / single-profile / single-rule (de)serialization,
// atomic UTF-8 file I/O and the legacy v1/v2 -> v3 profile upgrade.
// Writer, reader and self-tests live in the sibling profile_json_v3_*.cpp parts.

#include "profile_json_v3_internal.hpp"

namespace mask::profile_json_v3 {

using namespace json_internal;

namespace {

inline constexpr uint64_t kMaxJsonFileBytes    = 32ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool ReadFileUtf8(const wchar_t* path, std::string& outBytes) noexcept {
    if (path == nullptr || path[0] == L'\0') return false;
    try {
        outBytes.clear();
        const HANDLE h = CreateFileW(
            path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER sizeLi{};
        if (GetFileSizeEx(h, &sizeLi) == FALSE ||
            sizeLi.QuadPart <= 0 ||
            static_cast<uint64_t>(sizeLi.QuadPart) > kMaxJsonFileBytes) {
            CloseHandle(h);
            return false;
        }

        const size_t totalSize = static_cast<size_t>(sizeLi.QuadPart);
        outBytes.resize(totalSize);
        size_t totalRead = 0U;
        bool ok = true;
        while (totalRead < totalSize) {
            const DWORD want = static_cast<DWORD>(std::min<size_t>(totalSize - totalRead, 1U << 20U));
            DWORD got = 0U;
            if (ReadFile(h, outBytes.data() + totalRead, want, &got, nullptr) == FALSE || got == 0U) {
                ok = false;
                break;
            }
            totalRead += got;
        }
        CloseHandle(h);
        if (!ok) {
            outBytes.clear();
            return false;
        }
        return true;
    } catch (...) {
        outBytes.clear();
        return false;
    }
}


// =====================================================================================
//  Upgrade helper for imported legacy v1/v2 JSON profiles -> RuleProfile v3
// =====================================================================================

[[nodiscard]] bool UpgradeLegacyJsonProfileToV3(
    const std::string& utf8Json,
    RuleProfile& outProfile,
    bool& outHasImportedCommands
) {
    auto macros  = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
    auto seqs    = std::make_unique<std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>>();
    auto trigs   = std::make_unique<std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>>();
    auto remaps  = std::make_unique<std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>>();
    if (!macros || !seqs || !trigs || !remaps) return false;

    bool hasCmd = false;
    if (!mask::profile_json::DeserializeProfileBankFromJson(
            utf8Json, *macros, *seqs, *trigs, *remaps, hasCmd)) {
        return false;
    }

    // Write legacy arrays to a temporary directory via binary migration or convert directly
    // Converting via temp dir? No — zero disk I/O needed if we write a clean local folder? Wait:
    // Actually we can convert via a tiny in-memory helper or temp dir, OR write the 4 structs?
    // Even simpler: reuse MigrateLegacyBinsToWorkspace on a temp dir only? No, diskless is faster!
    // Wait: let's convert the 4 legacy arrays cleanly right here without touching disk!
    RuleProfile p{};
    p.schemaVersion = kRuleSchemaVersion;
    p.profileId = GenerateUniqueId("prof_v2");
    p.name = "Imported Legacy Profile";
    p.inheritsGlobal = true;
    p.EnsureBaseLayer();

    for (size_t i = 0U; i < macros->size(); ++i) {
        const auto& m = (*macros)[i];
        if (m.reserved[0] == 0U && m.triggerVk == 0U && !m.enabled) continue;
        RuleChain r{};
        r.id = GenerateUniqueId("macro");
        r.name = WideToUtf8(m.name);
        r.enabled = m.enabled && (m.triggerVk != 0U);
        r.category = CategoryHint::Macro;
        r.trigger.vkCode = m.triggerVk;
        r.trigger.codeStr = VkToCodeString(m.triggerVk);
        r.trigger.type = (m.triggerVk <= 0x06U) ? TriggerType::MouseButton : TriggerType::Key;
        r.trigger.mode = (m.mode == static_cast<uint8_t>(mask::core::MacroMode::InfiniteToggleLoop))
            ? TriggerMode::Toggle
            : ((m.mode == static_cast<uint8_t>(mask::core::MacroMode::RepeatNTimes))
                ? TriggerMode::Tap : TriggerMode::Hold);
        ActionNode rep{};
        rep.kind = ActionNodeKind::RepeatOutput;
        rep.repeatOutput.vkCode = m.outputVk;
        rep.repeatOutput.codeStr = VkToCodeString(m.outputVk);
        rep.repeatOutput.timingMode = RepeatTimingMode::DownUpMs;
        rep.repeatOutput.downMs = static_cast<double>(m.dwellDurationNs) / 1e6;
        rep.repeatOutput.upMs   = static_cast<double>(m.recoveryDurationNs) / 1e6;
        rep.repeatOutput.SyncCpsDutyFromDownUp();
        rep.repeatOutput.repeats = (m.mode == static_cast<uint8_t>(mask::core::MacroMode::RepeatNTimes))
            ? std::max<uint32_t>(1U, m.repeatCount) : 0U;
        r.actions.push_back(std::move(rep));
        p.rules.push_back(std::move(r));
    }

    for (size_t i = 0U; i < seqs->size(); ++i) {
        const auto& q = (*seqs)[i];
        if (!q.inUse) continue;
        RuleChain r{};
        r.id = GenerateUniqueId("seq");
        r.name = WideToUtf8(q.name);
        r.enabled = q.enabled;
        r.category = CategoryHint::Sequence;
        r.trigger.vkCode = q.triggerVk;
        r.trigger.codeStr = VkToCodeString(q.triggerVk);
        r.trigger.mode = (q.triggerMode == 1U) ? TriggerMode::Toggle :
                         ((q.triggerMode == 2U) ? TriggerMode::Hold : TriggerMode::Tap);
        const size_t sc = std::min<size_t>(q.stepCount, mask::core::kMaxComplexSteps);
        for (size_t si = 0U; si < sc; ++si) {
            const auto& st = q.steps[si];
            ActionNode a{};
            if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::LaunchProgram)) {
                a.kind = ActionNodeKind::LaunchProgram;
                a.command.commandText = WideToUtf8(st.text);
                a.command.untrustedImport = true;
                hasCmd = true;
            } else if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand)) {
                a.kind = ActionNodeKind::RunCommand;
                a.command.commandText = WideToUtf8(st.text);
                a.command.untrustedImport = true;
                hasCmd = true;
            } else if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs)) {
                a.kind = ActionNodeKind::Wait;
                a.wait.waitMs = static_cast<double>(st.durationMs);
            } else {
                a.kind = ActionNodeKind::KeyAction;
                a.keyAction.mode = KeyActionMode::Tap;
                a.keyAction.vkCode = st.vk;
                a.keyAction.codeStr = VkToCodeString(st.vk);
                a.keyAction.downMs = static_cast<double>(st.durationMs);
                a.keyAction.upMs = 0.0;
            }
            r.actions.push_back(std::move(a));
        }
        p.rules.push_back(std::move(r));
    }

    for (size_t i = 0U; i < trigs->size(); ++i) {
        const auto& t = (*trigs)[i];
        if (!t.inUse) continue;
        RuleChain r = CreateRuleFromTemplate(TemplateKind::ScreenTriggerBot);
        r.name = WideToUtf8(t.name);
        r.enabled = t.enabled;
        r.settings.cooldownMs = t.cooldownMs;
        if (!r.conditions.nodes.empty()) {
            auto& roi = r.conditions.nodes[0].screenRoi;
            roi.targetColor[0] = static_cast<float>(t.r);
            roi.targetColor[1] = static_cast<float>(t.g);
            roi.targetColor[2] = static_cast<float>(t.b);
            roi.tolerance[0] = roi.tolerance[1] = roi.tolerance[2] = static_cast<float>(t.tolerance);
            roi.monitorIndex = t.monitorIndex;
            roi.radiusPx = t.sampleRadius;
        }
        p.rules.push_back(std::move(r));
    }

    for (size_t i = 0U; i < remaps->size(); ++i) {
        const auto& rm = (*remaps)[i];
        if (!rm.inUse) continue;
        RuleChain r = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        r.name = WideToUtf8(rm.name);
        r.enabled = rm.enabled;
        r.settings.suppressTrigger = rm.suppressOriginal || (rm.actionKind == static_cast<uint8_t>(mask::core::RemapLayerAction::BlockKey));
        r.trigger.vkCode = rm.sourceVk;
        r.trigger.codeStr = VkToCodeString(rm.sourceVk);
        if (!r.actions.empty()) {
            r.actions[0].keyAction.vkCode = rm.targetVk;
            r.actions[0].keyAction.codeStr = VkToCodeString(rm.targetVk);
        }
        p.rules.push_back(std::move(r));
    }

    SanitizeRuleProfile(p);
    outProfile = std::move(p);
    outHasImportedCommands = hasCmd;
    return true;
}

} // namespace

namespace json_internal {

// =====================================================================================
//  Atomic File I/O (.tmp -> ReplaceFileW -> .bak preserved!)
// =====================================================================================

[[nodiscard]] bool WriteFileAtomicUtf8(const wchar_t* path, const std::string& bytes) noexcept {
    if (path == nullptr || path[0] == L'\0') return false;
    try {
        const std::wstring targetPath(path);
        const std::wstring tmpPath = targetPath + L".tmp";
        const std::wstring bakPath = targetPath + L".bak";

        const size_t slashPos = targetPath.find_last_of(L"\\/");
        if (slashPos != std::wstring::npos && slashPos > 0U) {
            CreateDirectoryW(targetPath.substr(0U, slashPos).c_str(), nullptr);
        }

        const HANDLE h = CreateFileW(
            tmpPath.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        size_t totalWritten = 0U;
        bool writeOk = true;
        while (totalWritten < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - totalWritten, 1U << 20U));
            DWORD written = 0U;
            if (WriteFile(h, bytes.data() + totalWritten, chunk, &written, nullptr) == FALSE || written == 0U) {
                writeOk = false;
                break;
            }
            totalWritten += written;
        }
        if (writeOk) {
            writeOk = (FlushFileBuffers(h) != FALSE);
        }
        CloseHandle(h);
        if (!writeOk) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }

        if (GetFileAttributesW(targetPath.c_str()) != INVALID_FILE_ATTRIBUTES &&
            ReplaceFileW(targetPath.c_str(), tmpPath.c_str(), bakPath.c_str(),
                         REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE) {
            return true; // Preserves .bak intentionally!
        }
        if (MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }

        DeleteFileW(tmpPath.c_str());
        return false;
    } catch (...) {
        return false;
    }
}

} // namespace json_internal

// =====================================================================================
//  Workspace JSON
// =====================================================================================

bool SerializeWorkspaceToJson(
    const mask::rules::RuleWorkspace& workspace,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(8192U);

        out.append("{\n");
        out.append("  \"schemaVersion\": "); AppendUint(out, kRuleSchemaVersion); out.append(",\n");
        out.append("  \"app\": \"Mask\",\n");
        out.append("  \"kind\": \"workspace\",\n");
        out.append("  \"activeProfileIdx\": "); AppendUint(out, workspace.activeProfileIdx); out.append(",\n");

        out.append("  \"deviceNicknames\": [");
        for (size_t i = 0U; i < workspace.deviceNicknames.size(); ++i) {
            const auto& dn = workspace.deviceNicknames[i];
            out.append(i == 0U ? "\n" : ",\n");
            AppendIndent(out, 2);
            out.append("{ \"deviceId\": "); AppendJsonString(out, dn.deviceId);
            out.append(", \"vid\": ");      AppendUint(out, dn.vid);
            out.append(", \"pid\": ");      AppendUint(out, dn.pid);
            out.append(", \"nickname\": "); AppendJsonString(out, dn.nickname);
            out.append(" }");
        }
        if (!workspace.deviceNicknames.empty()) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("],\n");

        out.append("  \"globalBase\": {\n");
        SerializeProfileBody(out, workspace.globalBase, 2);
        out.append("  },\n");

        out.append("  \"profiles\": [");
        for (size_t i = 0U; i < workspace.profiles.size(); ++i) {
            out.append(i == 0U ? "\n" : ",\n");
            AppendIndent(out, 2);
            out.append("{\n");
            SerializeProfileBody(out, workspace.profiles[i], 3);
            AppendIndent(out, 2);
            out.push_back('}');
        }
        if (!workspace.profiles.empty()) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("]\n");
        out.append("}\n");

        outUtf8Json = std::move(out);
        return true;
    } catch (...) {
        return false;
    }
}

bool DeserializeWorkspaceFromJson(
    const std::string& utf8Json,
    mask::rules::RuleWorkspace& outWorkspace
) noexcept {
    try {
        if (utf8Json.empty()) return false;

        RuleWorkspace staging{};
        staging.profiles.clear();
        staging.deviceNicknames.clear();

        JsonReader reader(utf8Json);
        bool sawKnownRoot = false;
        bool hasGlobalBase = false;
        std::string strBuf;

        const bool parsedRoot = reader.ParseObject([&](std::string_view key) -> bool {
            if (key == "schemaVersion") {
                sawKnownRoot = true;
                uint64_t v = 0ULL;
                if (!reader.ParseUint64(v)) return false;
                return v == kRuleSchemaVersion;
            }
            if (key == "app") {
                sawKnownRoot = true;
                if (!reader.ParseString(strBuf)) return false;
                return strBuf == "Mask";
            }
            if (key == "kind") {
                if (!reader.ParseString(strBuf)) return false;
                return strBuf == "workspace";
            }
            if (key == "activeProfileIdx") {
                sawKnownRoot = true;
                uint64_t idx = 0ULL;
                if (!reader.ParseUint64(idx)) return false;
                staging.activeProfileIdx = static_cast<size_t>(idx);
                return true;
            }
            if (key == "deviceNicknames") {
                sawKnownRoot = true;
                return reader.ParseArray([&](size_t) -> bool {
                    DeviceNickname dn{};
                    const bool dnOk = reader.ParseObject([&](std::string_view dk) -> bool {
                        if (dk == "deviceId") return reader.ParseString(dn.deviceId);
                        if (dk == "vid") {
                            uint64_t v = 0ULL;
                            if (!reader.ParseUint64(v)) return false;
                            dn.vid = static_cast<uint16_t>(v & 0xFFFFULL);
                            return true;
                        }
                        if (dk == "pid") {
                            uint64_t v = 0ULL;
                            if (!reader.ParseUint64(v)) return false;
                            dn.pid = static_cast<uint16_t>(v & 0xFFFFULL);
                            return true;
                        }
                        if (dk == "nickname") return reader.ParseString(dn.nickname);
                        return reader.SkipValue(3U);
                    });
                    if (!dnOk) return false;
                    staging.SetDeviceNickname(dn);
                    return true;
                });
            }
            if (key == "globalBase") {
                sawKnownRoot = true;
                hasGlobalBase = true;
                bool dummyCmd = false;
                return ParseProfileObject(reader, staging.globalBase, false, false, dummyCmd);
            }
            if (key == "profiles") {
                sawKnownRoot = true;
                return reader.ParseArray([&](size_t) -> bool {
                    RuleProfile prof{};
                    bool dummyCmd = false;
                    if (!ParseProfileObject(reader, prof, false, false, dummyCmd)) return false;
                    staging.profiles.push_back(std::move(prof));
                    return true;
                });
            }
            return reader.SkipValue(1U);
        });

        reader.SkipWs();
        if (!parsedRoot || !reader.AtEnd() || !sawKnownRoot || (!hasGlobalBase && staging.profiles.empty())) {
            return false;
        }

        SanitizeRuleWorkspace(staging);
        outWorkspace = std::move(staging);
        return true;
    } catch (...) {
        return false;
    }
}

bool SaveWorkspaceToJsonFile(
    const wchar_t* path,
    const mask::rules::RuleWorkspace& workspace
) noexcept {
    try {
        std::string utf8;
        if (!SerializeWorkspaceToJson(workspace, utf8)) return false;
        return WriteFileAtomicUtf8(path, utf8);
    } catch (...) {
        return false;
    }
}

bool LoadWorkspaceFromJsonFile(
    const wchar_t* path,
    mask::rules::RuleWorkspace& outWorkspace
) noexcept {
    if (path == nullptr || path[0] == L'\0') return false;
    try {
        std::string utf8;
        if (ReadFileUtf8(path, utf8) && DeserializeWorkspaceFromJson(utf8, outWorkspace)) {
            return true;
        }
        const std::wstring bakPath = std::wstring(path) + L".bak";
        if (ReadFileUtf8(bakPath.c_str(), utf8) && DeserializeWorkspaceFromJson(utf8, outWorkspace)) {
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

// =====================================================================================
//  Single-Profile Export / Import
// =====================================================================================

bool SerializeProfileToJson(
    const mask::rules::RuleProfile& profile,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(4096U);
        out.append("{\n");
        out.append("  \"app\": \"Mask\",\n");
        out.append("  \"kind\": \"profile\",\n");
        SerializeProfileBody(out, profile, 1);
        out.append("}\n");
        outUtf8Json = std::move(out);
        return true;
    } catch (...) {
        return false;
    }
}

bool DeserializeProfileFromJson(
    const std::string& utf8Json,
    mask::rules::RuleProfile& outProfile,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        if (utf8Json.empty()) return false;

        JsonReader reader(utf8Json);
        RuleProfile parsed{};
        bool hasCmd = false;
        if (ParseProfileObject(reader, parsed, true, true, hasCmd)) {
            reader.SkipWs();
            if (reader.AtEnd()) {
                outProfile = std::move(parsed);
                outHasImportedCommands = hasCmd;
                return true;
            }
        }

        // Seamless upgrade fallback for legacy Mask v1/v2 JSON exports
        RuleProfile upgraded{};
        bool upgCmd = false;
        if (UpgradeLegacyJsonProfileToV3(utf8Json, upgraded, upgCmd)) {
            outProfile = std::move(upgraded);
            outHasImportedCommands = upgCmd;
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

bool ExportProfileToJsonFile(
    const wchar_t* path,
    const mask::rules::RuleProfile& profile
) noexcept {
    try {
        std::string utf8;
        if (!SerializeProfileToJson(profile, utf8)) return false;
        return WriteFileAtomicUtf8(path, utf8);
    } catch (...) {
        return false;
    }
}

bool ImportProfileFromJsonFile(
    const wchar_t* path,
    mask::rules::RuleProfile& outProfile,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        std::string utf8;
        if (!ReadFileUtf8(path, utf8)) return false;
        return DeserializeProfileFromJson(utf8, outProfile, outHasImportedCommands);
    } catch (...) {
        return false;
    }
}

// =====================================================================================
//  Single-Rule Copy / Paste as JSON
// =====================================================================================

bool SerializeRuleToJson(
    const mask::rules::RuleChain& rule,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(1024U);
        out.append("{\n");
        out.append("  \"schemaVersion\": "); AppendUint(out, kRuleSchemaVersion); out.append(",\n");
        out.append("  \"app\": \"Mask\",\n");
        out.append("  \"kind\": \"rule\",\n");
        out.append("  \"rule\":\n");
        SerializeRuleChain(out, rule, 1);
        out.push_back('\n');
        out.append("}\n");
        outUtf8Json = std::move(out);
        return true;
    } catch (...) {
        return false;
    }
}

bool DeserializeRuleFromJson(
    const std::string& utf8Json,
    mask::rules::RuleChain& outRule,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        if (utf8Json.empty()) return false;

        // Try wrapped {"schemaVersion": 3, "app": "Mask", "kind": "rule", "rule": {...}}
        {
            JsonReader reader(utf8Json);
            RuleChain wrappedRule{};
            bool hasRuleObj = false;
            bool hasCmd = false;
            bool appOk = true;
            bool verOk = true;
            std::string strBuf;

            const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
                if (key == "schemaVersion") {
                    uint64_t v = 0ULL;
                    if (!reader.ParseUint64(v)) return false;
                    verOk = (v == kRuleSchemaVersion);
                    return verOk;
                }
                if (key == "app") {
                    if (!reader.ParseString(strBuf)) return false;
                    appOk = (strBuf == "Mask");
                    return appOk;
                }
                if (key == "kind") {
                    if (!reader.ParseString(strBuf)) return false;
                    return (strBuf == "rule");
                }
                if (key == "rule") {
                    hasRuleObj = true;
                    return ParseRuleChainObject(reader, wrappedRule, true, hasCmd);
                }
                return reader.SkipValue(1U);
            });
            reader.SkipWs();
            if (ok && reader.AtEnd() && hasRuleObj && appOk && verOk) {
                outRule = std::move(wrappedRule);
                outHasImportedCommands = hasCmd;
                return true;
            }
        }

        // Fallback: bare RuleChain object
        {
            JsonReader reader(utf8Json);
            RuleChain bareRule{};
            bool hasCmd = false;
            if (ParseRuleChainObject(reader, bareRule, true, hasCmd)) {
                reader.SkipWs();
                if (reader.AtEnd()) {
                    outRule = std::move(bareRule);
                    outHasImportedCommands = hasCmd;
                    return true;
                }
            }
        }

        return false;
    } catch (...) {
        return false;
    }
}

} // namespace mask::profile_json_v3

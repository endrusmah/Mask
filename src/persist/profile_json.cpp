// Legacy profile bank JSON serialization, atomic file export, and round-trip self-test.

#include "profile_json_internal.hpp"

namespace mask::profile_json {

namespace detail {

[[nodiscard]] bool WideToUtf8(const wchar_t* src, std::string& out) {
    out.clear();
    if (src == nullptr || src[0] == L'\0') {
        return true;
    }
    const size_t wlen = std::wcslen(src);
    if (wlen > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, src, static_cast<int>(wlen), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        // Retry without strict invalid-char flag in case memory held a legacy character
        const int fallback = WideCharToMultiByte(
            CP_UTF8, 0U, src, static_cast<int>(wlen), nullptr, 0, nullptr, nullptr);
        if (fallback <= 0) {
            return false;
        }
        out.resize(static_cast<size_t>(fallback));
        return WideCharToMultiByte(
            CP_UTF8, 0U, src, static_cast<int>(wlen), out.data(), fallback, nullptr, nullptr) == fallback;
    }
    out.resize(static_cast<size_t>(needed));
    return WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, src, static_cast<int>(wlen), out.data(), needed, nullptr, nullptr) == needed;
}

[[nodiscard]] bool WriteFileAtomicUtf8(const wchar_t* path, const std::string& bytes) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    try {
        const std::wstring targetPath(path);
        const std::wstring tmpPath = targetPath + L".tmp";
        const std::wstring bakPath = targetPath + L".bak";

        const size_t slashPos = targetPath.find_last_of(L"\\/");
        if (slashPos != std::wstring::npos && slashPos > 0U) {
            const std::wstring dir = targetPath.substr(0U, slashPos);
            CreateDirectoryW(dir.c_str(), nullptr);
        }

        const HANDLE h = CreateFileW(
            tmpPath.c_str(),
            GENERIC_WRITE,
            0U,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }

        size_t totalWritten = 0U;
        bool writeOk = true;
        while (totalWritten < bytes.size()) {
            const size_t rem = bytes.size() - totalWritten;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 1U << 20U));
            DWORD written = 0U;
            if (WriteFile(h, bytes.data() + totalWritten, chunk, &written, nullptr) == FALSE ||
                written == 0U) {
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
            DeleteFileW(bakPath.c_str());
            return true;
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

} // namespace detail

using detail::WideToUtf8;
using detail::WriteFileAtomicUtf8;

namespace {

void AppendJsonStringUtf8(std::string& out, std::string_view utf8) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const unsigned char ch : utf8) {
        switch (ch) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b");  break;
            case '\f': out.append("\\f");  break;
            case '\n': out.append("\\n");  break;
            case '\r': out.append("\\r");  break;
            case '\t': out.append("\\t");  break;
            default:
                if (ch < 0x20U) {
                    out.append("\\u00");
                    out.push_back(kHex[(ch >> 4U) & 0x0FU]);
                    out.push_back(kHex[ch & 0x0FU]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
}

[[nodiscard]] bool AppendJsonWideString(std::string& out, const wchar_t* ws) {
    std::string utf8;
    if (!WideToUtf8(ws, utf8)) {
        return false;
    }
    AppendJsonStringUtf8(out, utf8);
    return true;
}

void AppendIndent(std::string& out, int depth) {
    out.append(static_cast<size_t>(depth * 2), ' ');
}

void AppendUint(std::string& out, uint64_t v) {
    char buf[32]{};
    const int n = std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    if (n > 0) {
        out.append(buf, static_cast<size_t>(n));
    } else {
        out.push_back('0');
    }
}

void AppendInt(std::string& out, int64_t v) {
    char buf[32]{};
    const int n = std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
    if (n > 0) {
        out.append(buf, static_cast<size_t>(n));
    } else {
        out.push_back('0');
    }
}

void AppendBool(std::string& out, bool v) {
    out.append(v ? "true" : "false");
}

void AppendHexBytes32(std::string& out, const uint8_t bytes[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (size_t i = 0; i < 32U; ++i) {
        const uint8_t b = bytes[i];
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    out.push_back('"');
}

} // namespace

bool SerializeProfileBankToJson(
    const std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& macros,
    const std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& sequences,
    const std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& triggers,
    const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& remaps,
    std::string& outUtf8Json
) noexcept {
    try {
        std::string out;
        out.reserve(4096U);

        out.append("{\n");
        out.append("  \"schemaVersion\": ");
        AppendUint(out, kProfileJsonSchemaVersion);
        out.append(",\n");
        out.append("  \"app\": \"Mask\",\n");

        // 1. Autoclickers / Macros
        out.append("  \"autoclickers\": [");
        bool firstMacro = true;
        for (size_t i = 0U; i < macros.size(); ++i) {
            const auto& m = macros[i];
            const bool inUse = (m.reserved[0] != 0U) || (m.triggerVk != 0U) || m.enabled;
            if (!inUse) {
                continue;
            }
            out.append(firstMacro ? "\n" : ",\n");
            firstMacro = false;

            AppendIndent(out, 2);
            out.append("{\n");

            AppendIndent(out, 3); out.append("\"slotIndex\": ");          AppendUint(out, i); out.append(",\n");
            AppendIndent(out, 3); out.append("\"name\": ");               if (!AppendJsonWideString(out, m.name)) return false; out.append(",\n");
            AppendIndent(out, 3); out.append("\"enabled\": ");            AppendBool(out, m.enabled); out.append(",\n");
            AppendIndent(out, 3); out.append("\"mode\": ");               AppendUint(out, m.mode); out.append(",\n");
            AppendIndent(out, 3); out.append("\"triggerVk\": ");          AppendUint(out, m.triggerVk); out.append(",\n");
            AppendIndent(out, 3); out.append("\"outputVk\": ");           AppendUint(out, m.outputVk); out.append(",\n");
            AppendIndent(out, 3); out.append("\"dwellDurationNs\": ");    AppendUint(out, m.dwellDurationNs); out.append(",\n");
            AppendIndent(out, 3); out.append("\"recoveryDurationNs\": "); AppendUint(out, m.recoveryDurationNs); out.append(",\n");
            AppendIndent(out, 3); out.append("\"repeatCount\": ");        AppendUint(out, m.repeatCount); out.append(",\n");
            AppendIndent(out, 3); out.append("\"mouseDeltaX\": ");        AppendInt(out, m.mouseDeltaX); out.append(",\n");
            AppendIndent(out, 3); out.append("\"mouseDeltaY\": ");        AppendInt(out, m.mouseDeltaY); out.append(",\n");
            AppendIndent(out, 3); out.append("\"humanizePct\": ");        AppendUint(out, mask::core::HumanizePercent(m));

            if (m.mode == static_cast<uint8_t>(mask::core::MacroMode::Sequence)) {
                const size_t sc = static_cast<size_t>(std::clamp<int>(
                    m.stepCount, 1, static_cast<int>(mask::core::kMaxSequenceSteps)));
                out.append(",\n");
                AppendIndent(out, 3); out.append("\"stepCount\": "); AppendUint(out, sc); out.append(",\n");
                AppendIndent(out, 3); out.append("\"steps\": [\n");
                for (size_t s = 0U; s < sc; ++s) {
                    const auto& st = m.steps[s];
                    AppendIndent(out, 4);
                    out.append("{ \"outputVk\": ");           AppendUint(out, st.outputVk);
                    out.append(", \"dwellDurationNs\": ");    AppendUint(out, st.dwellDurationNs);
                    out.append(", \"recoveryDurationNs\": "); AppendUint(out, st.recoveryDurationNs);
                    out.append(", \"enabled\": ");            AppendBool(out, st.enabled);
                    out.append(" }");
                    out.append((s + 1U < sc) ? ",\n" : "\n");
                }
                AppendIndent(out, 3); out.append("]\n");
            } else {
                out.push_back('\n');
            }

            AppendIndent(out, 2);
            out.push_back('}');
        }
        if (!firstMacro) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("],\n");

        // 2. Complex Sequences
        out.append("  \"sequences\": [");
        bool firstSeq = true;
        for (size_t i = 0U; i < sequences.size(); ++i) {
            const auto& q = sequences[i];
            if (!q.inUse) {
                continue;
            }
            out.append(firstSeq ? "\n" : ",\n");
            firstSeq = false;

            AppendIndent(out, 2);
            out.append("{\n");
            AppendIndent(out, 3); out.append("\"slotIndex\": ");   AppendUint(out, i); out.append(",\n");
            AppendIndent(out, 3); out.append("\"name\": ");        if (!AppendJsonWideString(out, q.name)) return false; out.append(",\n");
            AppendIndent(out, 3); out.append("\"enabled\": ");     AppendBool(out, q.enabled); out.append(",\n");
            AppendIndent(out, 3); out.append("\"triggerMode\": "); AppendUint(out, q.triggerMode); out.append(",\n");
            AppendIndent(out, 3); out.append("\"triggerVk\": ");   AppendUint(out, q.triggerVk); out.append(",\n");
            AppendIndent(out, 3); out.append("\"humanizePct\": "); AppendUint(out, q.humanizePct); out.append(",\n");
            AppendIndent(out, 3); out.append("\"steps\": [");

            const size_t sc = std::min<size_t>(q.stepCount, mask::core::kMaxComplexSteps);
            for (size_t s = 0U; s < sc; ++s) {
                const auto& st = q.steps[s];
                out.append(s == 0U ? "\n" : ",\n");
                AppendIndent(out, 4);
                out.append("{ \"kind\": ");       AppendUint(out, st.kind);
                out.append(", \"flags\": ");      AppendUint(out, st.flags);
                out.append(", \"vk\": ");         AppendUint(out, st.vk);
                out.append(", \"x\": ");          AppendInt(out, st.x);
                out.append(", \"y\": ");          AppendInt(out, st.y);
                out.append(", \"durationMs\": "); AppendUint(out, st.durationMs);
                out.append(", \"param\": ");
                if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::MouseScroll)) {
                    AppendInt(out, static_cast<int32_t>(st.param));
                } else {
                    AppendUint(out, st.param);
                }
                out.append(", \"r\": ");          AppendUint(out, st.r);
                out.append(", \"g\": ");          AppendUint(out, st.g);
                out.append(", \"b\": ");          AppendUint(out, st.b);
                out.append(", \"tolerance\": ");  AppendUint(out, st.tolerance);
                out.append(", \"text\": ");       if (!AppendJsonWideString(out, st.text)) return false;
                out.append(" }");
            }
            if (sc > 0U) {
                out.push_back('\n');
                AppendIndent(out, 3);
            }
            out.append("]\n");
            AppendIndent(out, 2);
            out.push_back('}');
        }
        if (!firstSeq) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("],\n");

        // 3. Color Triggers
        out.append("  \"triggers\": [");
        bool firstTrig = true;
        for (size_t i = 0U; i < triggers.size(); ++i) {
            const auto& t = triggers[i];
            if (!t.inUse) {
                continue;
            }
            out.append(firstTrig ? "\n" : ",\n");
            firstTrig = false;

            AppendIndent(out, 2);
            out.append("{\n");
            AppendIndent(out, 3); out.append("\"slotIndex\": ");    AppendUint(out, i); out.append(",\n");
            AppendIndent(out, 3); out.append("\"name\": ");         if (!AppendJsonWideString(out, t.name)) return false; out.append(",\n");
            AppendIndent(out, 3); out.append("\"enabled\": ");      AppendBool(out, t.enabled); out.append(",\n");
            AppendIndent(out, 3); out.append("\"mode\": ");         AppendUint(out, t.mode); out.append(",\n");
            AppendIndent(out, 3); out.append("\"matchRule\": ");    AppendUint(out, static_cast<uint8_t>(mask::core::GetTriggerMatchRule(t))); out.append(",\n");
            AppendIndent(out, 3); out.append("\"r\": ");            AppendUint(out, t.r); out.append(",\n");
            AppendIndent(out, 3); out.append("\"g\": ");            AppendUint(out, t.g); out.append(",\n");
            AppendIndent(out, 3); out.append("\"b\": ");            AppendUint(out, t.b); out.append(",\n");
            AppendIndent(out, 3); out.append("\"tolerance\": ");    AppendUint(out, t.tolerance); out.append(",\n");
            AppendIndent(out, 3); out.append("\"monitorIndex\": "); AppendUint(out, t.monitorIndex); out.append(",\n");
            AppendIndent(out, 3); out.append("\"sampleRadius\": "); AppendUint(out, t.sampleRadius); out.append(",\n");
            AppendIndent(out, 3); out.append("\"sampleX\": ");      AppendInt(out, t.sampleX); out.append(",\n");
            AppendIndent(out, 3); out.append("\"sampleY\": ");      AppendInt(out, t.sampleY); out.append(",\n");
            AppendIndent(out, 3); out.append("\"armMode\": ");      AppendUint(out, t.armMode); out.append(",\n");
            AppendIndent(out, 3); out.append("\"armVk\": ");        AppendUint(out, t.armVk); out.append(",\n");
            AppendIndent(out, 3); out.append("\"actionKind\": ");   AppendUint(out, t.actionKind); out.append(",\n");
            AppendIndent(out, 3); out.append("\"actionVk\": ");     AppendUint(out, t.actionVk); out.append(",\n");
            AppendIndent(out, 3); out.append("\"linkedIndex\": ");  AppendUint(out, t.linkedIndex); out.append(",\n");
            AppendIndent(out, 3); out.append("\"delayMs\": ");      AppendUint(out, t.delayMs); out.append(",\n");
            AppendIndent(out, 3); out.append("\"holdMs\": ");       AppendUint(out, t.holdMs); out.append(",\n");
            AppendIndent(out, 3); out.append("\"cooldownMs\": ");   AppendUint(out, t.cooldownMs); out.push_back('\n');
            AppendIndent(out, 2);
            out.push_back('}');
        }
        if (!firstTrig) {
            out.push_back('\n');
            AppendIndent(out, 1);
        }
        out.append("],\n");

        // 4. Remap Rules
        out.append("  \"remaps\": [");
        bool firstRemap = true;
        for (size_t i = 0U; i < remaps.size(); ++i) {
            const auto& r = remaps[i];
            if (!r.inUse) {
                continue;
            }
            out.append(firstRemap ? "\n" : ",\n");
            firstRemap = false;

            AppendIndent(out, 2);
            out.append("{\n");
            AppendIndent(out, 3); out.append("\"slotIndex\": ");        AppendUint(out, i); out.append(",\n");
            AppendIndent(out, 3); out.append("\"name\": ");             if (!AppendJsonWideString(out, r.name)) return false; out.append(",\n");
            AppendIndent(out, 3); out.append("\"enabled\": ");          AppendBool(out, r.enabled); out.append(",\n");
            AppendIndent(out, 3); out.append("\"suppressOriginal\": "); AppendBool(out, r.suppressOriginal); out.append(",\n");
            AppendIndent(out, 3); out.append("\"anyDevice\": ");        AppendBool(out, r.anyDevice); out.append(",\n");
            AppendIndent(out, 3); out.append("\"deviceKind\": ");       AppendUint(out, r.deviceKind); out.append(",\n");
            AppendIndent(out, 3); out.append("\"deviceLabel\": ");      if (!AppendJsonWideString(out, r.deviceLabel)) return false; out.append(",\n");
            AppendIndent(out, 3); out.append("\"deviceIdHex\": ");      AppendHexBytes32(out, r.deviceIdBytes); out.append(",\n");
            AppendIndent(out, 3); out.append("\"layerIndex\": ");       AppendUint(out, r.layerIndex); out.append(",\n");
            AppendIndent(out, 3); out.append("\"unlockPolicy\": ");     AppendUint(out, r.unlockPolicy); out.append(",\n");
            AppendIndent(out, 3); out.append("\"actionKind\": ");       AppendUint(out, r.actionKind); out.append(",\n");
            AppendIndent(out, 3); out.append("\"targetLayer\": ");      AppendUint(out, r.targetLayer); out.append(",\n");
            AppendIndent(out, 3); out.append("\"monitorIndex\": ");     AppendInt(out, r.monitorIndex); out.append(",\n");
            AppendIndent(out, 3); out.append("\"sourceVk\": ");         AppendUint(out, r.sourceVk); out.append(",\n");
            AppendIndent(out, 3); out.append("\"targetVk\": ");         AppendUint(out, r.targetVk); out.push_back('\n');
            AppendIndent(out, 2);
            out.push_back('}');
        }
        if (!firstRemap) {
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

bool ExportProfileBankToJsonFile(
    const wchar_t* path,
    const std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& macros,
    const std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& sequences,
    const std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& triggers,
    const std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& remaps
) noexcept {
    try {
        std::string utf8;
        if (!SerializeProfileBankToJson(macros, sequences, triggers, remaps, utf8)) {
            return false;
        }
        return WriteFileAtomicUtf8(path, utf8);
    } catch (...) {
        return false;
    }
}

bool RunProfileJsonSelfTest() noexcept {
    try {
        using namespace mask::core;

        auto srcMacros    = std::make_unique<std::array<MacroConfig, kMaxMacroSlots>>();
        auto srcSeqs      = std::make_unique<std::array<ComplexSequenceConfig, kMaxComplexSequences>>();
        auto srcTrigs     = std::make_unique<std::array<ColorTriggerConfig, kMaxColorTriggers>>();
        auto srcRemaps    = std::make_unique<std::array<RemapRuleConfig, kMaxRemapRules>>();

        // 1. Autoclicker with unrestricted 0 ns / sub-us timings + negative mouse deltas
        {
            auto& m = (*srcMacros)[2];
            m.slotIndex = 2U;
            m.enabled = true;
            m.mode = static_cast<uint8_t>(MacroMode::RepeatNTimes);
            m.triggerVk = VK_XBUTTON1;
            m.outputVk = VK_LBUTTON;
            m.isMouse = true;
            m.dwellDurationNs = 0ULL;
            m.recoveryDurationNs = 250ULL;
            m.repeatCount = 25000U;
            m.mouseDeltaX = -12;
            m.mouseDeltaY = 48;
            m.reserved[0] = 1U;
            SetHumanizePercent(m, 15U);
            wcscpy_s(m.name, L"Zero-ms \u6771\u4EAC");
        }

        // 2. Complex sequences: one safe, one with escaped Unicode RunCommand + LaunchProgram
        {
            auto& sSafe = (*srcSeqs)[0];
            sSafe.inUse = true;
            sSafe.enabled = true;
            sSafe.triggerMode = 1U;
            sSafe.triggerVk = VK_F7;
            sSafe.humanizePct = 5U;
            wcscpy_s(sSafe.name, L"Safe Flow");
            sSafe.stepCount = 2U;
            sSafe.steps[0].kind = static_cast<uint8_t>(ComplexStepKind::MouseScroll);
            sSafe.steps[0].param = static_cast<uint32_t>(-3);
            sSafe.steps[1].kind = static_cast<uint8_t>(ComplexStepKind::WaitMs);
            sSafe.steps[1].durationMs = 0U;
            SetSequenceUntrustedImport(sSafe, false);

            auto& sCmd = (*srcSeqs)[1];
            sCmd.inUse = true;
            sCmd.enabled = false;
            sCmd.triggerMode = 2U;
            sCmd.triggerVk = VK_F9;
            wcscpy_s(sCmd.name, L"Cmd \"Quoted\" \\ Test");
            sCmd.stepCount = 3U;
            sCmd.steps[0].kind = static_cast<uint8_t>(ComplexStepKind::LaunchProgram);
            wcscpy_s(sCmd.steps[0].text, L"C:\\Tools\\App \"v1\"\\\u00E9.exe");
            sCmd.steps[1].kind = static_cast<uint8_t>(ComplexStepKind::RunCommand);
            wcscpy_s(sCmd.steps[1].text, L"echo \"hi\\there\"\tline2\n\u65E5\u672C\u8A9E");
            sCmd.steps[2].kind = static_cast<uint8_t>(ComplexStepKind::IfCheck);
            SetStepConditionKind(sCmd.steps[2], ComplexConditionKind::ColorMatches);
            SetStepConditionNegated(sCmd.steps[2], true);
            // Explicitly clear flag on source to prove Deserialize sets it on import!
            SetSequenceUntrustedImport(sCmd, false);
        }

        // 3. Color trigger with ZoneAverage and unrestricted timing
        {
            auto& t = (*srcTrigs)[1];
            t.inUse = true;
            t.enabled = true;
            t.mode = static_cast<uint8_t>(ColorTriggerMode::ColorChanged);
            SetTriggerMatchRule(t, ColorTriggerMatchRule::ZoneAverage);
            t.r = 12U;
            t.g = 210U;
            t.b = 245U;
            t.tolerance = 32U;
            t.monitorIndex = 1U;
            t.sampleRadius = 5U;
            t.sampleX = 640;
            t.sampleY = 360;
            t.armMode = 1U;
            t.armVk = VK_RBUTTON;
            t.actionKind = static_cast<uint8_t>(ColorTriggerActionKind::RunMacroSlot);
            t.actionVk = VK_LBUTTON;
            t.linkedIndex = 2U;
            t.delayMs = 0U;
            t.holdMs = 125000U;
            t.cooldownMs = 0U;
            wcscpy_s(t.name, L"Zone Trigger \u2605");
        }

        // 4. Remap rule with full 32-byte device ID and Unicode label
        {
            auto& r = (*srcRemaps)[3];
            r.inUse = true;
            r.enabled = true;
            r.suppressOriginal = true;
            r.anyDevice = false;
            r.deviceKind = 1U;
            r.layerIndex = 2U;
            r.unlockPolicy = static_cast<uint8_t>(RemapUnlockPolicy::WhenUnlocked);
            r.actionKind = static_cast<uint8_t>(RemapLayerAction::WarpToMonitor);
            r.targetLayer = 3U;
            r.monitorIndex = -1;
            r.sourceVk = 'Q';
            r.targetVk = 'E';
            for (size_t b = 0U; b < 32U; ++b) {
                r.deviceIdBytes[b] = static_cast<uint8_t>(0xA0U + b);
            }
            wcscpy_s(r.deviceLabel, L"Keychron \u00DCber Q6");
            wcscpy_s(r.name, L"Layer Warp");
        }

        std::string json;
        if (!SerializeProfileBankToJson(*srcMacros, *srcSeqs, *srcTrigs, *srcRemaps, json)) {
            return false;
        }

        auto dstMacros = std::make_unique<std::array<MacroConfig, kMaxMacroSlots>>();
        auto dstSeqs   = std::make_unique<std::array<ComplexSequenceConfig, kMaxComplexSequences>>();
        auto dstTrigs  = std::make_unique<std::array<ColorTriggerConfig, kMaxColorTriggers>>();
        auto dstRemaps = std::make_unique<std::array<RemapRuleConfig, kMaxRemapRules>>();
        bool hasImportedCommands = false;

        if (!DeserializeProfileBankFromJson(
                json, *dstMacros, *dstSeqs, *dstTrigs, *dstRemaps, hasImportedCommands)) {
            return false;
        }
        if (!hasImportedCommands) {
            return false;
        }

        // Verify Autoclicker roundtrip
        const auto& dm = (*dstMacros)[2];
        if (!dm.enabled || dm.mode != static_cast<uint8_t>(MacroMode::RepeatNTimes) ||
            dm.triggerVk != VK_XBUTTON1 || dm.outputVk != VK_LBUTTON || !dm.isMouse ||
            dm.dwellDurationNs != 0ULL || dm.recoveryDurationNs != 250ULL ||
            dm.repeatCount != 25000U || dm.mouseDeltaX != -12 || dm.mouseDeltaY != 48 ||
            HumanizePercent(dm) != 15U ||
            std::wcscmp(dm.name, L"Zero-ms \u6771\u4EAC") != 0) {
            return false;
        }

        // Verify Complex Sequence roundtrip & untrusted import tagging
        const auto& dsSafe = (*dstSeqs)[0];
        const auto& dsCmd  = (*dstSeqs)[1];
        if (!dsSafe.inUse || !dsSafe.enabled || IsSequenceUntrustedImport(dsSafe) ||
            static_cast<int32_t>(dsSafe.steps[0].param) != -3 || dsSafe.steps[1].durationMs != 0U) {
            return false;
        }
        if (!dsCmd.inUse || !IsSequenceUntrustedImport(dsCmd) || dsCmd.stepCount != 3U ||
            std::wcscmp(dsCmd.name, L"Cmd \"Quoted\" \\ Test") != 0 ||
            std::wcscmp(dsCmd.steps[0].text, L"C:\\Tools\\App \"v1\"\\\u00E9.exe") != 0 ||
            std::wcscmp(dsCmd.steps[1].text, L"echo \"hi\\there\"\tline2\n\u65E5\u672C\u8A9E") != 0 ||
            GetStepConditionKind(dsCmd.steps[2]) != ComplexConditionKind::ColorMatches ||
            !IsStepConditionNegated(dsCmd.steps[2])) {
            return false;
        }

        // Verify Color Trigger roundtrip
        const auto& dt = (*dstTrigs)[1];
        if (!dt.inUse || !dt.enabled || dt.mode != static_cast<uint8_t>(ColorTriggerMode::ColorChanged) ||
            GetTriggerMatchRule(dt) != ColorTriggerMatchRule::ZoneAverage ||
            dt.r != 12U || dt.g != 210U || dt.b != 245U || dt.tolerance != 32U ||
            dt.monitorIndex != 1U || dt.sampleRadius != 5U || dt.sampleX != 640 || dt.sampleY != 360 ||
            dt.armMode != 1U || dt.armVk != VK_RBUTTON ||
            dt.actionKind != static_cast<uint8_t>(ColorTriggerActionKind::RunMacroSlot) ||
            dt.linkedIndex != 2U || dt.delayMs != 0U || dt.holdMs != 125000U || dt.cooldownMs != 0U ||
            std::wcscmp(dt.name, L"Zone Trigger \u2605") != 0) {
            return false;
        }

        // Verify Remap roundtrip
        const auto& dr = (*dstRemaps)[3];
        if (!dr.inUse || !dr.enabled || !dr.suppressOriginal || dr.anyDevice || dr.deviceKind != 1U ||
            dr.layerIndex != 2U || dr.targetLayer != 3U || dr.monitorIndex != -1 ||
            dr.sourceVk != 'Q' || dr.targetVk != 'E' ||
            std::wcscmp(dr.deviceLabel, L"Keychron \u00DCber Q6") != 0 ||
            std::memcmp(dr.deviceIdBytes, (*srcRemaps)[3].deviceIdBytes, 32U) != 0) {
            return false;
        }

        // 5. Missing optional fields, \uXXXX + surrogate pair decode, and out-of-range index clamping
        const std::string edgeJson = R"json({
          "schemaVersion": 2,
          "app": "Mask",
          "autoclickers": [
            { "name": "\u0041\u00E9\u6771\uD83D\uDE80", "slotIndex": 999, "dwellDurationNs": 0, "recoveryDurationNs": 0 }
          ],
          "sequences": [
            { "name": "SafeOnly", "steps": [ { "kind": 6, "durationMs": 0 } ] }
          ],
          "triggers": [
            { "monitorIndex": 99, "sampleRadius": 42, "actionKind": 2, "linkedIndex": 500 }
          ],
          "remaps": [
            { "layerIndex": 99, "targetLayer": 77, "monitorIndex": 99 }
          ]
        })json";

        bool edgeHasCmd = true;
        if (!DeserializeProfileBankFromJson(
                edgeJson, *dstMacros, *dstSeqs, *dstTrigs, *dstRemaps, edgeHasCmd)) {
            return false;
        }
        if (edgeHasCmd) {
            return false;
        }
        if (std::wcscmp((*dstMacros)[kMaxMacroSlots - 1U].name, L"A\u00E9\u6771\U0001F680") != 0 ||
            (*dstMacros)[kMaxMacroSlots - 1U].dwellDurationNs != 0ULL ||
            (*dstMacros)[kMaxMacroSlots - 1U].recoveryDurationNs != 0ULL ||
            IsSequenceUntrustedImport((*dstSeqs)[0]) ||
            (*dstTrigs)[0].monitorIndex != 7U || (*dstTrigs)[0].sampleRadius != 7U ||
            (*dstTrigs)[0].linkedIndex != static_cast<uint8_t>(kMaxMacroSlots - 1U) ||
            (*dstRemaps)[0].layerIndex != static_cast<uint8_t>(kMaxRemapLayers - 1U) ||
            (*dstRemaps)[0].targetLayer != static_cast<uint8_t>(kMaxRemapLayers - 1U) ||
            (*dstRemaps)[0].monitorIndex != 7) {
            return false;
        }

        // 6. Invalid JSON rejection must fail and leave existing outputs untouched
        const std::string invalidCases[] = {
            "",
            "{bad",
            "[]",
            "{\"schemaVersion\": 99, \"app\": \"Mask\"}",
            "{\"schemaVersion\": 2, \"app\": \"Other\"}",
            "{\"schemaVersion\": 2, \"app\": \"Mask\", \"autoclickers\": 123}",
            "{\"schemaVersion\": 2, \"app\": \"Mask\", \"sequences\": [{\"steps\":[{\"text\":\"\\q\"}]}]}",
            "{\"schemaVersion\": 2, \"app\": \"Mask\", \"sequences\": [{\"steps\":[{\"text\":\"\\uD800\"}]}]}",
            "{\"schemaVersion\": 2, \"app\": \"Mask\"} trailing"
        };
        for (const auto& bad : invalidCases) {
            bool dummyCmd = true;
            if (DeserializeProfileBankFromJson(
                    bad, *dstMacros, *dstSeqs, *dstTrigs, *dstRemaps, dummyCmd)) {
                return false;
            }
            if ((*dstMacros)[kMaxMacroSlots - 1U].slotIndex != static_cast<uint8_t>(kMaxMacroSlots - 1U) ||
                !(*dstTrigs)[0].inUse) {
                return false;
            }
        }

        // 7. File export/import roundtrip in %TEMP%
        wchar_t tempDir[MAX_PATH]{};
        const DWORD tdLen = GetTempPathW(MAX_PATH, tempDir);
        if (tdLen > 0U && tdLen < MAX_PATH - 40U) {
            wchar_t tempFile[MAX_PATH]{};
            std::swprintf(tempFile, std::size(tempFile), L"%lsmask_profile_json_selftest_%lu.json",
                          tempDir, static_cast<unsigned long>(GetCurrentProcessId()));
            const bool expOk = ExportProfileBankToJsonFile(
                tempFile, *srcMacros, *srcSeqs, *srcTrigs, *srcRemaps);
            bool fileHasCmd = false;
            const bool impOk = expOk && ImportProfileBankFromJsonFile(
                tempFile, *dstMacros, *dstSeqs, *dstTrigs, *dstRemaps, fileHasCmd);
            DeleteFileW(tempFile);
            if (!expOk || !impOk || !fileHasCmd || !IsSequenceUntrustedImport((*dstSeqs)[1])) {
                return false;
            }
        }

        return true;
    } catch (...) {
        return false;
    }
}

} // namespace mask::profile_json

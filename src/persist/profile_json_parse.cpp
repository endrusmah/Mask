// Legacy profile bank JSON reader, object parsers, deserialization, and file import.

#include "profile_json_internal.hpp"

namespace mask::profile_json {

namespace detail {

[[nodiscard]] bool Utf8ToWideFixed(std::string_view utf8, wchar_t* dst, size_t cap) {
    if (dst == nullptr || cap == 0U) {
        return false;
    }
    std::memset(dst, 0, cap * sizeof(wchar_t));
    if (utf8.empty()) {
        return true;
    }
    // Truncate cleanly before Win32 call only on very long strings if needed, keeping UTF-8 boundary intact.
    if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
            wide.data(), needed) != needed) {
        return false;
    }
    const size_t maxCopy = cap - 1U;
    size_t copyLen = std::min(maxCopy, wide.size());
    // Do not split a UTF-16 surrogate pair across buffer truncation boundary.
    if (copyLen > 0U && copyLen < wide.size()) {
        const wchar_t last = wide[copyLen - 1U];
        if (last >= 0xD800 && last <= 0xDBFF) {
            --copyLen;
        }
    }
    if (copyLen > 0U) {
        std::memcpy(dst, wide.data(), copyLen * sizeof(wchar_t));
    }
    dst[copyLen] = L'\0';
    return true;
}

[[nodiscard]] bool ReadFileUtf8(const wchar_t* path, std::string& outBytes) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    try {
        outBytes.clear();
        const HANDLE h = CreateFileW(
            path,
            GENERIC_READ,
            FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }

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

} // namespace detail

using detail::IsMouseVk;
using detail::kMaxJsonNestingDepth;
using detail::ReadFileUtf8;
using detail::Utf8ToWideFixed;

namespace {

[[nodiscard]] int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

[[nodiscard]] bool DecodeDeviceIdHex(std::string_view hexStr, uint8_t outBytes[32]) noexcept {
    std::memset(outBytes, 0, 32U);
    if (hexStr.empty()) {
        return true;
    }
    size_t byteIdx = 0U;
    int highNibble = -1;
    for (const char ch : hexStr) {
        if (ch == ' ' || ch == '-' || ch == ':') {
            continue;
        }
        const int v = HexVal(ch);
        if (v < 0) {
            return false;
        }
        if (highNibble < 0) {
            highNibble = v;
        } else {
            if (byteIdx < 32U) {
                outBytes[byteIdx++] = static_cast<uint8_t>((highNibble << 4) | v);
            }
            highNibble = -1;
        }
    }
    return highNibble < 0;
}

void AppendCodePointUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

class JsonReader {
public:
    explicit JsonReader(std::string_view src) noexcept : src_(src) {
        if (src_.size() >= 3U &&
            static_cast<unsigned char>(src_[0]) == 0xEFU &&
            static_cast<unsigned char>(src_[1]) == 0xBBU &&
            static_cast<unsigned char>(src_[2]) == 0xBFU) {
            pos_ = 3U;
        }
    }

    void SkipWs() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    [[nodiscard]] bool AtEnd() const noexcept {
        return pos_ >= src_.size();
    }

    [[nodiscard]] char Peek() noexcept {
        SkipWs();
        return (pos_ < src_.size()) ? src_[pos_] : '\0';
    }

    [[nodiscard]] bool Consume(char expected) noexcept {
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseBool(bool& out) noexcept {
        SkipWs();
        if (src_.substr(pos_, 4U) == "true") {
            pos_ += 4U;
            out = true;
            return true;
        }
        if (src_.substr(pos_, 5U) == "false") {
            pos_ += 5U;
            out = false;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseString(std::string& out) {
        out.clear();
        SkipWs();
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return false;
        }
        ++pos_;

        while (pos_ < src_.size()) {
            const unsigned char c = static_cast<unsigned char>(src_[pos_++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20U) {
                return false; // Unescaped control characters are invalid in JSON strings
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= src_.size()) {
                return false;
            }
            const char esc = src_[pos_++];
            switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t u1 = 0U;
                    if (!ParseHex4(u1)) {
                        return false;
                    }
                    if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
                        if (pos_ + 6U > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1U] != 'u') {
                            return false;
                        }
                        pos_ += 2U;
                        uint32_t u2 = 0U;
                        if (!ParseHex4(u2) || u2 < 0xDC00U || u2 > 0xDFFFU) {
                            return false;
                        }
                        const uint32_t cp = 0x10000U + (((u1 - 0xD800U) << 10U) | (u2 - 0xDC00U));
                        AppendCodePointUtf8(out, cp);
                    } else if (u1 >= 0xDC00U && u1 <= 0xDFFFU) {
                        return false; // Unpaired low surrogate
                    } else {
                        AppendCodePointUtf8(out, u1);
                    }
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    [[nodiscard]] bool ParseUint64(uint64_t& out) noexcept {
        SkipWs();
        if (pos_ >= src_.size()) {
            return false;
        }
        if (src_[pos_] == '-') {
            // Validate number syntax, reject negative for pure unsigned or let caller handle signed
            return false;
        }
        const size_t start = pos_;
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                return false; // Leading zeroes invalid per RFC 8259
            }
            if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
                return false;
            }
            out = 0ULL;
            return true;
        }
        if (src_[pos_] < '1' || src_[pos_] > '9') {
            return false;
        }
        uint64_t acc = 0ULL;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
            const uint64_t d = static_cast<uint64_t>(src_[pos_] - '0');
            if (acc > ((std::numeric_limits<uint64_t>::max)() - d) / 10ULL) {
                acc = (std::numeric_limits<uint64_t>::max)();
            } else {
                acc = acc * 10ULL + d;
            }
            ++pos_;
        }
        if (pos_ == start) {
            return false;
        }
        if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
            return false;
        }
        out = acc;
        return true;
    }

    [[nodiscard]] bool ParseInt64(int64_t& out) noexcept {
        SkipWs();
        if (pos_ >= src_.size()) {
            return false;
        }
        bool neg = false;
        if (src_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        uint64_t mag = 0ULL;
        if (!ParseDigitsExact(mag)) {
            return false;
        }
        if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
            return false;
        }
        if (neg) {
            constexpr uint64_t kMaxAbsMin = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) + 1ULL;
            if (mag >= kMaxAbsMin) {
                out = (std::numeric_limits<int64_t>::min)();
            } else {
                out = -static_cast<int64_t>(mag);
            }
        } else {
            constexpr uint64_t kMaxPos = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
            out = (mag >= kMaxPos) ? (std::numeric_limits<int64_t>::max)() : static_cast<int64_t>(mag);
        }
        return true;
    }

    [[nodiscard]] bool ParseFlexibleUint32(uint32_t& out) noexcept {
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == '-') {
            int64_t sv = 0;
            if (!ParseInt64(sv)) {
                return false;
            }
            const int64_t clamped = std::clamp<int64_t>(
                sv,
                (std::numeric_limits<int32_t>::min)(),
                (std::numeric_limits<int32_t>::max)());
            out = static_cast<uint32_t>(static_cast<int32_t>(clamped));
            return true;
        }
        uint64_t uv = 0ULL;
        if (!ParseUint64(uv)) {
            return false;
        }
        out = static_cast<uint32_t>(std::min<uint64_t>(uv, (std::numeric_limits<uint32_t>::max)()));
        return true;
    }

    [[nodiscard]] bool SkipValue(size_t depth = 0U) {
        if (depth >= kMaxJsonNestingDepth) {
            return false;
        }
        const char ch = Peek();
        if (ch == '\0') {
            return false;
        }
        if (ch == '"') {
            std::string scratch;
            return ParseString(scratch);
        }
        if (ch == 't') {
            bool b = false;
            return ParseBool(b) && b;
        }
        if (ch == 'f') {
            bool b = true;
            return ParseBool(b) && !b;
        }
        if (ch == 'n') {
            if (src_.substr(pos_, 4U) == "null") {
                pos_ += 4U;
                return true;
            }
            return false;
        }
        if (ch == '{') {
            ++pos_;
            if (Consume('}')) {
                return true;
            }
            std::string key;
            for (;;) {
                if (!ParseString(key) || !Consume(':') || !SkipValue(depth + 1U)) {
                    return false;
                }
                if (Consume('}')) {
                    return true;
                }
                if (!Consume(',')) {
                    return false;
                }
            }
        }
        if (ch == '[') {
            ++pos_;
            if (Consume(']')) {
                return true;
            }
            for (;;) {
                if (!SkipValue(depth + 1U)) {
                    return false;
                }
                if (Consume(']')) {
                    return true;
                }
                if (!Consume(',')) {
                    return false;
                }
            }
        }
        return SkipNumber();
    }

    template <typename Fn>
    [[nodiscard]] bool ParseObject(Fn&& onField) {
        if (!Consume('{')) {
            return false;
        }
        if (Consume('}')) {
            return true;
        }
        std::string key;
        for (;;) {
            if (!ParseString(key) || !Consume(':')) {
                return false;
            }
            if (!onField(std::string_view(key))) {
                return false;
            }
            if (Consume('}')) {
                return true;
            }
            if (!Consume(',')) {
                return false;
            }
        }
    }

    template <typename Fn>
    [[nodiscard]] bool ParseArray(Fn&& onElement) {
        if (!Consume('[')) {
            return false;
        }
        if (Consume(']')) {
            return true;
        }
        size_t index = 0U;
        for (;;) {
            if (!onElement(index++)) {
                return false;
            }
            if (Consume(']')) {
                return true;
            }
            if (!Consume(',')) {
                return false;
            }
        }
    }

private:
    [[nodiscard]] bool ParseHex4(uint32_t& out) noexcept {
        if (pos_ + 4U > src_.size()) {
            return false;
        }
        uint32_t val = 0U;
        for (size_t i = 0U; i < 4U; ++i) {
            const int d = HexVal(src_[pos_++]);
            if (d < 0) {
                return false;
            }
            val = (val << 4U) | static_cast<uint32_t>(d);
        }
        out = val;
        return true;
    }

    [[nodiscard]] bool ParseDigitsExact(uint64_t& out) noexcept {
        if (pos_ >= src_.size()) {
            return false;
        }
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                return false;
            }
            out = 0ULL;
            return true;
        }
        if (src_[pos_] < '1' || src_[pos_] > '9') {
            return false;
        }
        uint64_t acc = 0ULL;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
            const uint64_t d = static_cast<uint64_t>(src_[pos_] - '0');
            if (acc > ((std::numeric_limits<uint64_t>::max)() - d) / 10ULL) {
                acc = (std::numeric_limits<uint64_t>::max)();
            } else {
                acc = acc * 10ULL + d;
            }
            ++pos_;
        }
        out = acc;
        return true;
    }

    [[nodiscard]] bool SkipNumber() noexcept {
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= src_.size()) {
            return false;
        }
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                return false;
            }
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return false;
        }
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        return true;
    }

    std::string_view src_;
    size_t           pos_{0U};
};

struct StagingBank {
    std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>                 macros{};
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences> sequences{};
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>       triggers{};
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>             remaps{};
    std::array<bool, mask::core::kMaxMacroSlots>                                    macroUsed{};
    std::array<bool, mask::core::kMaxComplexSequences>                              seqUsed{};
    std::array<bool, mask::core::kMaxColorTriggers>                                 trigUsed{};
    std::array<bool, mask::core::kMaxRemapRules>                                    remapUsed{};
};

template <size_t N>
[[nodiscard]] size_t AllocateSlot(std::array<bool, N>& used, int64_t requestedSlot) noexcept {
    if (requestedSlot >= 0) {
        const size_t clamped = static_cast<size_t>(std::clamp<int64_t>(requestedSlot, 0, static_cast<int64_t>(N - 1U)));
        if (!used[clamped]) {
            used[clamped] = true;
            return clamped;
        }
    }
    for (size_t i = 0U; i < N; ++i) {
        if (!used[i]) {
            used[i] = true;
            return i;
        }
    }
    return N;
}

[[nodiscard]] bool ParseAutoclickerObject(
    JsonReader& reader,
    mask::core::MacroConfig& out,
    int64_t& outRequestedSlot
) {
    out = mask::core::MacroConfig{};
    outRequestedSlot = -1;
    std::string strBuf;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "slotIndex") {
            return reader.ParseInt64(outRequestedSlot);
        }
        if (key == "name") {
            return reader.ParseString(strBuf) && Utf8ToWideFixed(strBuf, out.name, std::size(out.name));
        }
        if (key == "enabled") {
            return reader.ParseBool(out.enabled);
        }
        if (key == "mode") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.mode = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::MacroMode::SocdPair)));
            return true;
        }
        if (key == "triggerVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.triggerVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "outputVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.outputVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "dwellDurationNs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.dwellDurationNs = v; // Unrestricted
            return true;
        }
        if (key == "recoveryDurationNs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.recoveryDurationNs = v; // Unrestricted
            return true;
        }
        if (key == "repeatCount") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.repeatCount = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)()));
            return true;
        }
        if (key == "mouseDeltaX") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.mouseDeltaX = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "mouseDeltaY") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.mouseDeltaY = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "humanizePct") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            mask::core::SetHumanizePercent(out, static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 50)));
            return true;
        }
        if (key == "stepCount") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.stepCount = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 1, static_cast<int64_t>(mask::core::kMaxSequenceSteps)));
            return true;
        }
        if (key == "steps") {
            uint8_t count = 0U;
            const bool arrOk = reader.ParseArray([&](size_t idx) -> bool {
                if (idx >= mask::core::kMaxSequenceSteps) {
                    return reader.SkipValue(2U);
                }
                mask::core::SequenceStepConfig st{};
                const bool stOk = reader.ParseObject([&](std::string_view sk) -> bool {
                    if (sk == "outputVk") {
                        int64_t v = 0;
                        if (!reader.ParseInt64(v)) return false;
                        st.outputVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
                        return true;
                    }
                    if (sk == "dwellDurationNs") {
                        uint64_t v = 0ULL;
                        if (!reader.ParseUint64(v)) return false;
                        st.dwellDurationNs = v;
                        return true;
                    }
                    if (sk == "recoveryDurationNs") {
                        uint64_t v = 0ULL;
                        if (!reader.ParseUint64(v)) return false;
                        st.recoveryDurationNs = v;
                        return true;
                    }
                    if (sk == "enabled") {
                        return reader.ParseBool(st.enabled);
                    }
                    return reader.SkipValue(3U);
                });
                if (!stOk) return false;
                st.isMouse = IsMouseVk(st.outputVk);
                out.steps[idx] = st;
                count = static_cast<uint8_t>(idx + 1U);
                return true;
            });
            if (arrOk && count > 0U && out.stepCount == 0U) {
                out.stepCount = count;
            }
            return arrOk;
        }
        return reader.SkipValue(2U);
    });
    if (!ok) {
        return false;
    }

    out.isMouse = IsMouseVk(out.outputVk);
    for (auto& st : out.steps) {
        st.isMouse = IsMouseVk(st.outputVk);
    }
    out.stepCount = static_cast<uint8_t>(std::clamp<int>(
        out.stepCount, 1, static_cast<int>(mask::core::kMaxSequenceSteps)));
    out.reserved[0] = 1U;
    out.reserved[2] = 0U;
    out.name[std::size(out.name) - 1U] = L'\0';
    return true;
}

[[nodiscard]] bool ParseSequenceStepObject(JsonReader& reader, mask::core::ComplexStep& st) {
    st = mask::core::ComplexStep{};
    std::string strBuf;
    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "kind") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            if (v < 0 || v > static_cast<int64_t>(mask::core::ComplexStepKind::EndIf)) {
                st.kind = static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs);
            } else {
                st.kind = static_cast<uint8_t>(v);
            }
            return true;
        }
        if (key == "flags") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.flags = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "vk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.vk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "x") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.x = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "y") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.y = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "durationMs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            st.durationMs = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)())); // Unrestricted
            return true;
        }
        if (key == "param") {
            return reader.ParseFlexibleUint32(st.param);
        }
        if (key == "r") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.r = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "g") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.g = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "b") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.b = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "tolerance") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            st.tolerance = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "text") {
            return reader.ParseString(strBuf) && Utf8ToWideFixed(strBuf, st.text, std::size(st.text));
        }
        return reader.SkipValue(3U);
    });
    if (!ok) {
        return false;
    }
    if (st.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::IfCheck)) {
        st.flags = static_cast<uint8_t>(
            st.flags & (mask::core::kComplexCondMask | mask::core::kComplexFlagNegate));
        if ((st.flags & mask::core::kComplexCondMask) >
            static_cast<uint8_t>(mask::core::ComplexConditionKind::RandomChance)) {
            st.flags = static_cast<uint8_t>(st.flags & ~mask::core::kComplexCondMask);
        }
    }
    st.text[std::size(st.text) - 1U] = L'\0';
    return true;
}

[[nodiscard]] bool ParseSequenceObject(
    JsonReader& reader,
    mask::core::ComplexSequenceConfig& out,
    int64_t& outRequestedSlot,
    bool& outHasCommands
) {
    out = mask::core::ComplexSequenceConfig{};
    outRequestedSlot = -1;
    outHasCommands = false;
    std::string strBuf;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "slotIndex") {
            return reader.ParseInt64(outRequestedSlot);
        }
        if (key == "name") {
            return reader.ParseString(strBuf) && Utf8ToWideFixed(strBuf, out.name, std::size(out.name));
        }
        if (key == "enabled") {
            return reader.ParseBool(out.enabled);
        }
        if (key == "triggerMode") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.triggerMode = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 2));
            return true;
        }
        if (key == "triggerVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.triggerVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "humanizePct") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.humanizePct = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 50));
            return true;
        }
        if (key == "steps") {
            uint16_t count = 0U;
            const bool arrOk = reader.ParseArray([&](size_t idx) -> bool {
                if (idx >= mask::core::kMaxComplexSteps) {
                    return reader.SkipValue(2U);
                }
                mask::core::ComplexStep st{};
                if (!ParseSequenceStepObject(reader, st)) {
                    return false;
                }
                out.steps[idx] = st;
                count = static_cast<uint16_t>(idx + 1U);
                return true;
            });
            if (!arrOk) {
                return false;
            }
            out.stepCount = count;
            return true;
        }
        return reader.SkipValue(2U);
    });
    if (!ok) {
        return false;
    }

    out.inUse = true;
    out.stepCount = std::min<uint16_t>(out.stepCount, static_cast<uint16_t>(mask::core::kMaxComplexSteps));
    out.name[std::size(out.name) - 1U] = L'\0';
    out.reserved[0] = 0U;
    out.reserved[1] = 0U;
    out.reserved[2] = 0U;

    for (uint16_t i = 0U; i < out.stepCount; ++i) {
        const uint8_t k = out.steps[i].kind;
        if (k == static_cast<uint8_t>(mask::core::ComplexStepKind::LaunchProgram) ||
            k == static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand)) {
            outHasCommands = true;
            break;
        }
    }
    mask::core::SetSequenceUntrustedImport(out, outHasCommands);
    return true;
}

[[nodiscard]] bool ParseTriggerObject(
    JsonReader& reader,
    mask::core::ColorTriggerConfig& out,
    int64_t& outRequestedSlot
) {
    out = mask::core::ColorTriggerConfig{};
    outRequestedSlot = -1;
    std::string strBuf;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "slotIndex") {
            return reader.ParseInt64(outRequestedSlot);
        }
        if (key == "name") {
            return reader.ParseString(strBuf) && Utf8ToWideFixed(strBuf, out.name, std::size(out.name));
        }
        if (key == "enabled") {
            return reader.ParseBool(out.enabled);
        }
        if (key == "mode") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.mode = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::ColorTriggerMode::ColorChanged)));
            return true;
        }
        if (key == "matchRule") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            const auto rule = (v == static_cast<int64_t>(mask::core::ColorTriggerMatchRule::ZoneAverage))
                ? mask::core::ColorTriggerMatchRule::ZoneAverage
                : mask::core::ColorTriggerMatchRule::AnyPixel;
            mask::core::SetTriggerMatchRule(out, rule);
            return true;
        }
        if (key == "r") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.r = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "g") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.g = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "b") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.b = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "tolerance") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.tolerance = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "monitorIndex") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.monitorIndex = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 7));
            return true;
        }
        if (key == "sampleRadius") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.sampleRadius = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 7));
            return true;
        }
        if (key == "sampleX") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.sampleX = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "sampleY") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.sampleY = static_cast<int32_t>(std::clamp<int64_t>(
                v, (std::numeric_limits<int32_t>::min)(), (std::numeric_limits<int32_t>::max)()));
            return true;
        }
        if (key == "armMode") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.armMode = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 2));
            return true;
        }
        if (key == "armVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.armVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "actionKind") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.actionKind = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::ColorTriggerActionKind::RunComplexSeq)));
            return true;
        }
        if (key == "actionVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.actionVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "linkedIndex") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.linkedIndex = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "delayMs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.delayMs = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)())); // Unrestricted
            return true;
        }
        if (key == "holdMs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.holdMs = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)())); // Unrestricted
            return true;
        }
        if (key == "cooldownMs") {
            uint64_t v = 0ULL;
            if (!reader.ParseUint64(v)) return false;
            out.cooldownMs = static_cast<uint32_t>(std::min<uint64_t>(
                v, (std::numeric_limits<uint32_t>::max)())); // Unrestricted
            return true;
        }
        return reader.SkipValue(2U);
    });
    if (!ok) {
        return false;
    }

    out.inUse = true;
    if (out.actionKind == static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunMacroSlot)) {
        out.linkedIndex = static_cast<uint8_t>(std::min<size_t>(out.linkedIndex, mask::core::kMaxMacroSlots - 1U));
    } else if (out.actionKind == static_cast<uint8_t>(mask::core::ColorTriggerActionKind::RunComplexSeq)) {
        out.linkedIndex = static_cast<uint8_t>(std::min<size_t>(out.linkedIndex, mask::core::kMaxComplexSequences - 1U));
    } else {
        out.linkedIndex = static_cast<uint8_t>(std::min<size_t>(out.linkedIndex, mask::core::kMaxMacroSlots - 1U));
    }
    out.reserved[1] = 0U;
    out.reserved[2] = 0U;
    out.name[std::size(out.name) - 1U] = L'\0';
    return true;
}

[[nodiscard]] bool ParseRemapObject(
    JsonReader& reader,
    mask::core::RemapRuleConfig& out,
    int64_t& outRequestedSlot
) {
    out = mask::core::RemapRuleConfig{};
    outRequestedSlot = -1;
    std::string strBuf;

    const bool ok = reader.ParseObject([&](std::string_view key) -> bool {
        if (key == "slotIndex") {
            return reader.ParseInt64(outRequestedSlot);
        }
        if (key == "name") {
            return reader.ParseString(strBuf) && Utf8ToWideFixed(strBuf, out.name, std::size(out.name));
        }
        if (key == "enabled") {
            return reader.ParseBool(out.enabled);
        }
        if (key == "suppressOriginal") {
            return reader.ParseBool(out.suppressOriginal);
        }
        if (key == "anyDevice") {
            return reader.ParseBool(out.anyDevice);
        }
        if (key == "deviceKind") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.deviceKind = static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 2));
            return true;
        }
        if (key == "deviceLabel") {
            return reader.ParseString(strBuf) && Utf8ToWideFixed(strBuf, out.deviceLabel, std::size(out.deviceLabel));
        }
        if (key == "deviceIdHex") {
            return reader.ParseString(strBuf) && DecodeDeviceIdHex(strBuf, out.deviceIdBytes);
        }
        if (key == "layerIndex") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.layerIndex = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::kMaxRemapLayers - 1U)));
            return true;
        }
        if (key == "unlockPolicy") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.unlockPolicy = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::RemapUnlockPolicy::WhenLocked)));
            return true;
        }
        if (key == "actionKind") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.actionKind = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::RemapLayerAction::WarpToMonitor)));
            return true;
        }
        if (key == "targetLayer") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.targetLayer = static_cast<uint8_t>(std::clamp<int64_t>(
                v, 0, static_cast<int64_t>(mask::core::kMaxRemapLayers - 1U)));
            return true;
        }
        if (key == "monitorIndex") {
            int64_t v = -1;
            if (!reader.ParseInt64(v)) return false;
            out.monitorIndex = static_cast<int8_t>(std::clamp<int64_t>(v, -1, 7));
            return true;
        }
        if (key == "sourceVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.sourceVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        if (key == "targetVk") {
            int64_t v = 0;
            if (!reader.ParseInt64(v)) return false;
            out.targetVk = static_cast<uint16_t>(std::clamp<int64_t>(v, 0, 255));
            return true;
        }
        return reader.SkipValue(2U);
    });
    if (!ok) {
        return false;
    }

    out.inUse = true;
    out.reserved = 0U;
    out.deviceLabel[std::size(out.deviceLabel) - 1U] = L'\0';
    out.name[std::size(out.name) - 1U] = L'\0';
    return true;
}

} // namespace

bool DeserializeProfileBankFromJson(
    const std::string& utf8Json,
    std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& outMacros,
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& outSequences,
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& outTriggers,
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& outRemaps,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        if (utf8Json.empty()) {
            return false;
        }

        auto staging = std::make_unique<StagingBank>();
        for (size_t i = 0U; i < staging->macros.size(); ++i) {
            staging->macros[i].slotIndex = static_cast<uint8_t>(i);
        }
        for (size_t i = 0U; i < staging->sequences.size(); ++i) {
            staging->sequences[i].slotIndex = static_cast<uint8_t>(i);
        }
        for (size_t i = 0U; i < staging->triggers.size(); ++i) {
            staging->triggers[i].slotIndex = static_cast<uint8_t>(i);
        }
        for (size_t i = 0U; i < staging->remaps.size(); ++i) {
            staging->remaps[i].slotIndex = static_cast<uint8_t>(i);
        }

        JsonReader reader(utf8Json);
        bool sawKnownRootKey = false;
        bool hasImportedCommands = false;
        std::string strBuf;

        const bool parsedRoot = reader.ParseObject([&](std::string_view key) -> bool {
            if (key == "schemaVersion") {
                sawKnownRootKey = true;
                int64_t ver = 0;
                if (!reader.ParseInt64(ver)) {
                    return false;
                }
                return ver >= 1 && ver <= static_cast<int64_t>(kProfileJsonSchemaVersion);
            }
            if (key == "app") {
                sawKnownRootKey = true;
                if (!reader.ParseString(strBuf)) {
                    return false;
                }
                return strBuf == "Mask";
            }
            if (key == "autoclickers") {
                sawKnownRootKey = true;
                return reader.ParseArray([&](size_t) -> bool {
                    mask::core::MacroConfig item{};
                    int64_t reqSlot = -1;
                    if (!ParseAutoclickerObject(reader, item, reqSlot)) {
                        return false;
                    }
                    const size_t dst = AllocateSlot(staging->macroUsed, reqSlot);
                    if (dst < staging->macros.size()) {
                        item.slotIndex = static_cast<uint8_t>(dst);
                        staging->macros[dst] = item;
                    }
                    return true;
                });
            }
            if (key == "sequences") {
                sawKnownRootKey = true;
                return reader.ParseArray([&](size_t) -> bool {
                    mask::core::ComplexSequenceConfig item{};
                    int64_t reqSlot = -1;
                    bool seqHasCmd = false;
                    if (!ParseSequenceObject(reader, item, reqSlot, seqHasCmd)) {
                        return false;
                    }
                    if (seqHasCmd) {
                        hasImportedCommands = true;
                    }
                    const size_t dst = AllocateSlot(staging->seqUsed, reqSlot);
                    if (dst < staging->sequences.size()) {
                        item.slotIndex = static_cast<uint8_t>(dst);
                        staging->sequences[dst] = item;
                    }
                    return true;
                });
            }
            if (key == "triggers") {
                sawKnownRootKey = true;
                return reader.ParseArray([&](size_t) -> bool {
                    mask::core::ColorTriggerConfig item{};
                    int64_t reqSlot = -1;
                    if (!ParseTriggerObject(reader, item, reqSlot)) {
                        return false;
                    }
                    const size_t dst = AllocateSlot(staging->trigUsed, reqSlot);
                    if (dst < staging->triggers.size()) {
                        item.slotIndex = static_cast<uint8_t>(dst);
                        staging->triggers[dst] = item;
                    }
                    return true;
                });
            }
            if (key == "remaps") {
                sawKnownRootKey = true;
                return reader.ParseArray([&](size_t) -> bool {
                    mask::core::RemapRuleConfig item{};
                    int64_t reqSlot = -1;
                    if (!ParseRemapObject(reader, item, reqSlot)) {
                        return false;
                    }
                    const size_t dst = AllocateSlot(staging->remapUsed, reqSlot);
                    if (dst < staging->remaps.size()) {
                        item.slotIndex = static_cast<uint8_t>(dst);
                        staging->remaps[dst] = item;
                    }
                    return true;
                });
            }
            return reader.SkipValue(1U);
        });

        reader.SkipWs();
        if (!parsedRoot || !reader.AtEnd() || !sawKnownRootKey) {
            return false;
        }

        outMacros    = staging->macros;
        outSequences = staging->sequences;
        outTriggers  = staging->triggers;
        outRemaps    = staging->remaps;
        outHasImportedCommands = hasImportedCommands;
        return true;
    } catch (...) {
        return false;
    }
}

bool ImportProfileBankFromJsonFile(
    const wchar_t* path,
    std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>& outMacros,
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& outSequences,
    std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers>& outTriggers,
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules>& outRemaps,
    bool& outHasImportedCommands
) noexcept {
    outHasImportedCommands = false;
    try {
        std::string utf8;
        if (!ReadFileUtf8(path, utf8)) {
            return false;
        }
        return DeserializeProfileBankFromJson(
            utf8, outMacros, outSequences, outTriggers, outRemaps, outHasImportedCommands);
    } catch (...) {
        return false;
    }
}

} // namespace mask::profile_json

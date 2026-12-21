#pragma once

// Private to src/input/remap_*.cpp (not part of the public include/ API).
// Helpers and the legacy remaps.bin payload shared by the RemapEngine parts.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "input/remap_engine.hpp"
#include "hid/hidmaestro_bridge.hpp"

#include <windows.h>
#include <intrin.h>

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>

namespace mask::remap::remap_internal {

[[nodiscard]] constexpr bool IsMouseButtonVk(uint16_t vk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    return b == VK_LBUTTON || b == VK_RBUTTON || b == VK_MBUTTON ||
           b == VK_XBUTTON1 || b == VK_XBUTTON2;
}

[[nodiscard]] constexpr bool IsProtectedSafetyVk(uint16_t vk, uint16_t pauseVk, uint16_t stopAllVk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U || b == VK_ESCAPE || b == VK_LCONTROL || b == VK_RCONTROL || b == VK_CONTROL) {
        return true;
    }
    if (pauseVk != 0U && b == (pauseVk & 0xFFU)) {
        return true;
    }
    if (stopAllVk != 0U && b == (stopAllVk & 0xFFU)) {
        return true;
    }
    return false;
}

[[nodiscard]] inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0U; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca - 'A' + 'a') : ca;
        const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb - 'A' + 'a') : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

void SanitizeRemapRule(mask::core::RemapRuleConfig& r, size_t slotIdx) noexcept;

struct RemapsFilePayloadV1 {
    uint32_t magic{kRemapRulesMagic};
    uint32_t version{kRemapRulesVersionV1};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxRemapRules)};
    uint32_t reserved{0};
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
};

struct RemapsFilePayload {
    uint32_t magic{kRemapRulesMagic};
    uint32_t version{kRemapRulesVersion};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxRemapRules)};
    uint32_t reserved{0};
    std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> rules{};
};

static_assert(std::is_trivially_copyable_v<RemapsFilePayloadV1>,
              "RemapsFilePayloadV1 must be trivially copyable.");
static_assert(std::is_trivially_copyable_v<RemapsFilePayload>,
              "RemapsFilePayload must be trivially copyable.");
static_assert(sizeof(RemapsFilePayloadV1) == sizeof(RemapsFilePayload),
              "RemapsFilePayloadV1 layout must match RemapsFilePayload.");

[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept;

} // namespace mask::remap::remap_internal

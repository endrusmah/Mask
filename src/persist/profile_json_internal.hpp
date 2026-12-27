#pragma once
// Private to src/persist/profile_json*.cpp (not part of the public include/ API).
// Shared JSON limits, VK helper, UTF-8/UTF-16 conversion, and file I/O helpers.
#include "persist/profile_json.hpp"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
namespace mask::profile_json::detail {
inline constexpr size_t kMaxJsonNestingDepth = 32U;
inline constexpr uint64_t kMaxJsonFileBytes  = 16ULL * 1024ULL * 1024ULL;
[[nodiscard]] constexpr bool IsMouseVk(uint16_t vk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    return b == VK_LBUTTON || b == VK_RBUTTON || b == VK_MBUTTON ||
           b == VK_XBUTTON1 || b == VK_XBUTTON2 ||
           b == mask::core::kVkWheelUp || b == mask::core::kVkWheelDown;
}
[[nodiscard]] bool WideToUtf8(const wchar_t* src, std::string& out);
[[nodiscard]] bool Utf8ToWideFixed(std::string_view utf8, wchar_t* dst, size_t cap);
[[nodiscard]] bool WriteFileAtomicUtf8(const wchar_t* path, const std::string& bytes) noexcept;
[[nodiscard]] bool ReadFileUtf8(const wchar_t* path, std::string& outBytes) noexcept;
} // namespace mask::profile_json::detail

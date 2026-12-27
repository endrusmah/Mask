#pragma once
// Private to src/engine/rule_model*.cpp (not part of the public include/ API).
// Shared includes and low-level helpers for the Rule v3 model and legacy migration.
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
namespace mask::rules::detail {
[[nodiscard]] inline bool SanitizeRawBool(const bool& value) noexcept {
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
} // namespace mask::rules::detail

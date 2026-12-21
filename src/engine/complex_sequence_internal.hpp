#pragma once

// Private to src/engine/complex_sequence_*.cpp (not part of the public include/ API).
// Approval-decision codes, config sanitizing and the legacy sequences.bin payload shared
// by the ComplexSequenceEngine parts.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "engine/complex_sequence_engine.hpp"
#include "input/input_pipeline.hpp"
#include "core/timing_engine.hpp"

#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <intrin.h>

#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <string_view>
#include <type_traits>

namespace mask::workflows::sequence_internal {

inline constexpr uint8_t kApprovalDecisionNone  = 0U;
inline constexpr uint8_t kApprovalDecisionDeny  = 1U;
inline constexpr uint8_t kApprovalDecisionAllow = 2U;

void SanitizeComplexSequenceConfig(mask::core::ComplexSequenceConfig& c, size_t slotIdx) noexcept;

struct SequencesFilePayloadV1 {
    uint32_t magic{kComplexSequencesMagic};
    uint32_t version{kComplexSequencesVersionV1};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxComplexSequences)};
    uint32_t reserved{0};
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences> sequences{};
};

struct SequencesFilePayload {
    uint32_t magic{kComplexSequencesMagic};
    uint32_t version{kComplexSequencesVersion};
    uint32_t count{static_cast<uint32_t>(mask::core::kMaxComplexSequences)};
    uint32_t reserved{0};
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences> sequences{};
};

static_assert(std::is_trivially_copyable_v<SequencesFilePayloadV1>,
              "SequencesFilePayloadV1 must be trivially copyable.");
static_assert(std::is_trivially_copyable_v<SequencesFilePayload>,
              "SequencesFilePayload must be trivially copyable.");
static_assert(sizeof(SequencesFilePayloadV1) == sizeof(SequencesFilePayload),
              "SequencesFilePayloadV1 layout must match SequencesFilePayload.");

[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept;

} // namespace mask::workflows::sequence_internal

// ComplexSequenceEngine control surface: lifecycle, callbacks, compiled snapshot and bridge
// command intake, command approval, config updates, status queries and sequences.bin I/O.
// The worker thread and self-tests live in complex_sequence_worker.cpp / _selftest.cpp.

#include "complex_sequence_internal.hpp"

namespace mask::workflows {

using namespace sequence_internal;

namespace {

[[nodiscard]] bool SanitizeBool(const bool& value) noexcept {
    uint8_t raw = 0;
    std::memcpy(&raw, &value, 1);
    return raw != 0U;
}

void SanitizeComplexStep(mask::core::ComplexStep& s) noexcept {
    if (s.kind > static_cast<uint8_t>(mask::core::ComplexStepKind::EndIf)) {
        s.kind = static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs);
    }
    if (s.kind == static_cast<uint8_t>(mask::core::ComplexStepKind::IfCheck)) {
        s.flags = static_cast<uint8_t>(
            s.flags & (mask::core::kComplexCondMask | mask::core::kComplexFlagNegate));
        if ((s.flags & mask::core::kComplexCondMask) >
            static_cast<uint8_t>(mask::core::ComplexConditionKind::RandomChance)) {
            s.flags = static_cast<uint8_t>(s.flags & ~mask::core::kComplexCondMask);
        }
    }
    s.vk = static_cast<uint16_t>(s.vk & 0xFFU);
    s.text[std::size(s.text) - 1] = L'\0';
}

[[nodiscard]] bool ReadSequencesFileRaw(const wchar_t* path, SequencesFilePayload& out) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    const HANDLE h = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    const bool sizeOk = GetFileSizeEx(h, &fileSize) != FALSE &&
                        fileSize.QuadPart == static_cast<LONGLONG>(sizeof(SequencesFilePayload));

    bool ok = false;
    if (sizeOk) {
        DWORD bytesRead = 0;
        if (ReadFile(h, &out, static_cast<DWORD>(sizeof(SequencesFilePayload)), &bytesRead, nullptr) != FALSE &&
            bytesRead == static_cast<DWORD>(sizeof(SequencesFilePayload)) &&
            out.magic == kComplexSequencesMagic &&
            out.count == static_cast<uint32_t>(mask::core::kMaxComplexSequences)) {
            if (out.version == kComplexSequencesVersion) {
                ok = true;
            } else if (out.version == kComplexSequencesVersionV1) {
                out.version  = kComplexSequencesVersion;
                out.reserved = 0U;
                ok           = true;
            }
        }
    }

    CloseHandle(h);
    return ok;
}

} // namespace

namespace sequence_internal {

void SanitizeComplexSequenceConfig(mask::core::ComplexSequenceConfig& c, size_t slotIdx) noexcept {
    c.slotIndex = static_cast<uint8_t>(slotIdx);
    c.enabled   = SanitizeBool(c.enabled);
    c.inUse     = SanitizeBool(c.inUse);
    if (c.triggerMode > 2U) {
        c.triggerMode = 0U;
    }
    c.triggerVk = static_cast<uint16_t>(c.triggerVk & 0xFFU);
    if (c.stepCount > static_cast<uint16_t>(mask::core::kMaxComplexSteps)) {
        c.stepCount = static_cast<uint16_t>(mask::core::kMaxComplexSteps);
    }
    if (c.humanizePct > 50U) {
        c.humanizePct = 50U;
    }
    c.reserved[0] = static_cast<uint8_t>(c.reserved[0] & mask::core::kSeqFlagUntrustedImport);
    c.reserved[1] = 0U;
    c.reserved[2] = 0U;
    c.name[std::size(c.name) - 1] = L'\0';
    if (c.name[0] == L'\0') {
        std::swprintf(c.name, std::size(c.name), L"Sequence %zu", slotIdx + 1U);
    }
    for (auto& step : c.steps) {
        SanitizeComplexStep(step);
    }
}

[[nodiscard]] bool WriteFileAtomic(const wchar_t* path, const void* data, size_t size) noexcept {
    if (path == nullptr || path[0] == L'\0' || data == nullptr || size == 0U) {
        return false;
    }

    wchar_t tmp[1040]{};
    wchar_t bak[1040]{};
    if (std::swprintf(tmp, std::size(tmp), L"%ls.tmp", path) < 0 ||
        std::swprintf(bak, std::size(bak), L"%ls.bak", path) < 0) {
        return false;
    }

    wchar_t dir[1040]{};
    if (wcscpy_s(dir, path) == 0) {
        if (wchar_t* slash = std::wcsrchr(dir, L'\\')) {
            *slash = L'\0';
            if (dir[0] != L'\0') {
                CreateDirectoryW(dir, nullptr);
            }
        }
    }

    const HANDLE h = CreateFileW(
        tmp,
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    const bool ok = WriteFile(h, data, static_cast<DWORD>(size), &written, nullptr) != FALSE &&
                    written == static_cast<DWORD>(size) &&
                    FlushFileBuffers(h) != FALSE;
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmp);
        return false;
    }

    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES &&
        ReplaceFileW(path, tmp, bak, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE) {
        return true;
    }
    if (MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
        return true;
    }

    DeleteFileW(tmp);
    return false;
}

} // namespace sequence_internal

ComplexSequenceEngine::ComplexSequenceEngine(
    mask::core::EngineSharedState& sharedState,
    PixelSampleFn pixelSampler
) noexcept
    : sharedState_(sharedState)
    , pixelSampler_(pixelSampler)
    , configs_(new (std::nothrow) ConfigArray{})
    , workerConfigs_(new (std::nothrow) ConfigArray{}) {
    InitializeSRWLock(&configLock_);
    InitializeSRWLock(&snapLock_);
    InitializeSRWLock(&bridgeTrustLock_);

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreqHz_ = (freq.QuadPart > 0) ? static_cast<uint64_t>(freq.QuadPart) : 10'000'000ULL;

    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        if (configs_) {
            (*configs_)[i].slotIndex = static_cast<uint8_t>(i);
        }
        if (workerConfigs_) {
            (*workerConfigs_)[i].slotIndex = static_cast<uint8_t>(i);
        }
        runtime_[i].rngState = 0xD1B54A32D192ED03ULL ^ (static_cast<uint64_t>(i + 1U) * 0x9E3779B97F4A7C15ULL);
        cachedTriggerVk_[i].store(0U, std::memory_order_relaxed);
        cachedTriggerMeta_[i].store(0U, std::memory_order_relaxed);
        heldTriggerState_[i].store(0U, std::memory_order_relaxed);
        toggleEdgeCounts_[i].store(0U, std::memory_order_relaxed);
        currentStepIndices_[i].store(0U, std::memory_order_relaxed);
        pendingApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_relaxed);
        waitingApprovalTelemetry_[i].store(false, std::memory_order_relaxed);
    }
    for (size_t i = 0; i < kMaxBridgeApprovals; ++i) {
        bridgeApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_relaxed);
        bridgeWaitingTelemetry_[i].store(false, std::memory_order_relaxed);
    }

    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

ComplexSequenceEngine::~ComplexSequenceEngine() noexcept {
    Stop();
    if (wakeEvent_ != nullptr) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void ComplexSequenceEngine::Start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    stopRequested_.store(false, std::memory_order_release);
    if (wakeEvent_ == nullptr) {
        wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    workerThread_ = CreateThread(nullptr, 0, &ComplexSequenceEngine::ThreadEntry, this, 0, nullptr);
    if (workerThread_ == nullptr) {
        running_.store(false, std::memory_order_release);
    }
}

void ComplexSequenceEngine::Stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    abortRequested_.store(true, std::memory_order_release);
    SignalWake();

    if (workerThread_ != nullptr) {
        WaitForSingleObject(workerThread_, 3000U);
        CloseHandle(workerThread_);
        workerThread_ = nullptr;
    }
    running_.store(false, std::memory_order_release);
    activeSequenceBitmask_.store(0U, std::memory_order_release);
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        currentStepIndices_[i].store(0U, std::memory_order_release);
        waitingApprovalTelemetry_[i].store(false, std::memory_order_release);
        pendingApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_release);
    }
    AcquireSRWLockExclusive(&bridgeTrustLock_);
    for (size_t i = 0; i < kMaxBridgeApprovals; ++i) {
        bridgeApprovals_[i] = BridgeApprovalSlot{};
        bridgeApprovalDecision_[i].store(kApprovalDecisionNone, std::memory_order_release);
        bridgeWaitingTelemetry_[i].store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&bridgeTrustLock_);
}

void ComplexSequenceEngine::SetPixelSampler(PixelSampleFn pixelSampler) noexcept {
    pixelSampler_.store(pixelSampler, std::memory_order_release);
}

void ComplexSequenceEngine::SetToggleMacroCallback(ToggleMacroFn toggleMacro) noexcept {
    toggleMacroFn_.store(toggleMacro, std::memory_order_release);
}

void ComplexSequenceEngine::SetCommandApprovalCallback(CommandApprovalFn cb) noexcept {
    commandApprovalCb_.store(cb, std::memory_order_release);
}

void ComplexSequenceEngine::SetSnapshotHolder(mask::runtime::CompiledSnapshotHolder* holder) noexcept {
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> acquired;
    uint64_t newGen = 0ULL;
    if (holder != nullptr) {
        newGen   = holder->PublishedGeneration();
        acquired = holder->AcquireSnapshot();
    }
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = holder;
    activeSnapshot_ = std::move(acquired);
    ReleaseSRWLockExclusive(&snapLock_);
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
}

void ComplexSequenceEngine::SetCompiledSnapshot(
    std::shared_ptr<const mask::runtime::CompiledRuleSnapshot> snapshot
) noexcept {
    const uint64_t newGen = snapshot ? snapshot->generation : 0ULL;
    AcquireSRWLockExclusive(&snapLock_);
    snapshotHolder_ = nullptr;
    activeSnapshot_ = std::move(snapshot);
    ReleaseSRWLockExclusive(&snapLock_);
    cachedSnapshotGen_.store(newGen, std::memory_order_release);
}

void ComplexSequenceEngine::SetBridgeNotifyCallback(BridgeNotifyFn cb) noexcept {
    bridgeNotifyCb_.store(cb, std::memory_order_release);
}

bool ComplexSequenceEngine::EnqueueCompiledBridgeCommand(
    const mask::runtime::RuntimeBridgeCommand& cmd
) noexcept {
    if (!bridgeCommandQueue_.try_push(cmd)) {
        return false;
    }
    SignalWake();
    return true;
}

void ComplexSequenceEngine::ResolveCommandApproval(uint8_t sequenceIndex, bool allowAndTrust) noexcept {
    if (sequenceIndex >= kBridgeApprovalSlotBase) {
        const size_t slotIdx = static_cast<size_t>(sequenceIndex - kBridgeApprovalSlotBase);
        if (slotIdx >= kMaxBridgeApprovals) {
            return;
        }
        if (allowAndTrust) {
            AcquireSRWLockExclusive(&bridgeTrustLock_);
            const uint64_t cmdHash = bridgeApprovals_[slotIdx].commandHash;
            ReleaseSRWLockExclusive(&bridgeTrustLock_);
            if (cmdHash != 0ULL) {
                MarkBridgeCommandTrusted(cmdHash);
            }
        }
        bridgeApprovalDecision_[slotIdx].store(
            allowAndTrust ? kApprovalDecisionAllow : kApprovalDecisionDeny,
            std::memory_order_release);
        SignalWake();
        return;
    }

    if (sequenceIndex >= mask::core::kMaxComplexSequences) {
        return;
    }
    if (allowAndTrust && configs_) {
        AcquireSRWLockExclusive(&configLock_);
        mask::core::SetSequenceUntrustedImport((*configs_)[sequenceIndex], false);
        ReleaseSRWLockExclusive(&configLock_);
    }
    pendingApprovalDecision_[sequenceIndex].store(
        allowAndTrust ? kApprovalDecisionAllow : kApprovalDecisionDeny,
        std::memory_order_release);
    SignalWake();
}

void ComplexSequenceEngine::UpdateConfig(size_t index, const mask::core::ComplexSequenceConfig& cfg) noexcept {
    if (index >= mask::core::kMaxComplexSequences || !configs_) {
        return;
    }
    AcquireSRWLockExclusive(&configLock_);
    (*configs_)[index] = cfg;
    SanitizeComplexSequenceConfig((*configs_)[index], index);
    PublishTriggerCache(index, (*configs_)[index]);
    ReleaseSRWLockExclusive(&configLock_);

    configDirtyMask_.fetch_or(static_cast<uint16_t>(1U << index), std::memory_order_release);
    SignalWake();
}

void ComplexSequenceEngine::UpdateAllConfigs(
    const std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& cfgs
) noexcept {
    if (!configs_) {
        return;
    }
    AcquireSRWLockExclusive(&configLock_);
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        (*configs_)[i] = cfgs[i];
        SanitizeComplexSequenceConfig((*configs_)[i], i);
        PublishTriggerCache(i, (*configs_)[i]);
    }
    ReleaseSRWLockExclusive(&configLock_);

    configDirtyMask_.store(0xFFFFU, std::memory_order_release);
    SignalWake();
}

void ComplexSequenceEngine::NotifyPhysicalKeyTransition(uint16_t vk, bool isDown) noexcept {
    const uint16_t boundedVk = static_cast<uint16_t>(vk & 0xFFU);
    if (boundedVk == 0U) {
        return;
    }

    const bool suppressNewStarts =
        sharedState_.automationPaused.load(std::memory_order_acquire) ||
        sharedState_.suppressTriggers.load(std::memory_order_relaxed) ||
        sharedState_.captureBindTarget.load(std::memory_order_relaxed) != 0U;

    bool matched = false;
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        const uint8_t meta = cachedTriggerMeta_[i].load(std::memory_order_acquire);
        if ((meta & 1U) == 0U) {
            continue;
        }
        if (cachedTriggerVk_[i].load(std::memory_order_relaxed) != boundedVk) {
            continue;
        }

        const uint8_t mode = static_cast<uint8_t>((meta >> 1) & 0x03U);
        if (mode == 2U) {
            if (!isDown) {
                if (heldTriggerState_[i].exchange(0U, std::memory_order_acq_rel) != 0U) {
                    matched = true;
                }
            } else if (!suppressNewStarts) {
                if (heldTriggerState_[i].exchange(1U, std::memory_order_acq_rel) == 0U) {
                    matched = true;
                }
            }
        } else if (isDown && !suppressNewStarts) {
            if (mode == 0U) {
                pendingStartMask_.fetch_or(static_cast<uint16_t>(1U << i), std::memory_order_release);
                matched = true;
            } else if (mode == 1U) {
                toggleEdgeCounts_[i].fetch_add(1U, std::memory_order_release);
                matched = true;
            }
        }
    }

    if (matched) {
        SignalWake();
    }
}

void ComplexSequenceEngine::TriggerSequence(size_t index) noexcept {
    if (index >= mask::core::kMaxComplexSequences) {
        return;
    }
    if (sharedState_.automationPaused.load(std::memory_order_acquire)) {
        return;
    }
    pendingManualTriggerMask_.fetch_or(static_cast<uint16_t>(1U << index), std::memory_order_release);
    SignalWake();
}

void ComplexSequenceEngine::AbortAll() noexcept {
    pendingStartMask_.store(0U, std::memory_order_release);
    pendingManualTriggerMask_.store(0U, std::memory_order_release);
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        heldTriggerState_[i].store(0U, std::memory_order_release);
    }
    abortRequested_.store(true, std::memory_order_release);
    SignalWake();
}

uint16_t ComplexSequenceEngine::GetActiveSequenceBitmask() const noexcept {
    return activeSequenceBitmask_.load(std::memory_order_acquire);
}

uint16_t ComplexSequenceEngine::GetCurrentStepIndex(size_t index) const noexcept {
    if (index >= mask::core::kMaxComplexSequences) {
        return 0U;
    }
    return currentStepIndices_[index].load(std::memory_order_acquire);
}

bool ComplexSequenceEngine::IsSequenceWaitingForApproval(size_t index) const noexcept {
    if (index < mask::core::kMaxComplexSequences) {
        return waitingApprovalTelemetry_[index].load(std::memory_order_acquire);
    }
    if (index >= kBridgeApprovalSlotBase) {
        const size_t bIdx = index - kBridgeApprovalSlotBase;
        if (bIdx < kMaxBridgeApprovals) {
            return bridgeWaitingTelemetry_[bIdx].load(std::memory_order_acquire);
        }
    }
    return false;
}

bool ComplexSequenceEngine::SaveSequences(
    const wchar_t* path,
    const std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& cfgs
) noexcept {
    std::unique_ptr<SequencesFilePayload> payload(new (std::nothrow) SequencesFilePayload{});
    if (!payload) {
        return false;
    }
    payload->magic    = kComplexSequencesMagic;
    payload->version  = kComplexSequencesVersion;
    payload->count    = static_cast<uint32_t>(mask::core::kMaxComplexSequences);
    payload->reserved = 0U;
    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        payload->sequences[i] = cfgs[i];
        SanitizeComplexSequenceConfig(payload->sequences[i], i);
    }
    return WriteFileAtomic(path, payload.get(), sizeof(SequencesFilePayload));
}

bool ComplexSequenceEngine::LoadSequences(
    const wchar_t* path,
    std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences>& outCfgs
) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    std::unique_ptr<SequencesFilePayload> payload(new (std::nothrow) SequencesFilePayload{});
    if (!payload) {
        return false;
    }

    bool ok = ReadSequencesFileRaw(path, *payload);
    if (!ok) {
        wchar_t bak[1040]{};
        if (std::swprintf(bak, std::size(bak), L"%ls.bak", path) >= 0) {
            ok = ReadSequencesFileRaw(bak, *payload);
        }
    }
    if (!ok) {
        return false;
    }

    for (size_t i = 0; i < mask::core::kMaxComplexSequences; ++i) {
        SanitizeComplexSequenceConfig(payload->sequences[i], i);
        outCfgs[i] = payload->sequences[i];
    }
    return true;
}

} // namespace mask::workflows

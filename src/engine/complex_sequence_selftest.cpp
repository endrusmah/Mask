// ComplexSequenceEngine offline self-tests (control flow, command approval, sequences.bin
// migration). Split from complex_sequence_engine.cpp: test-only code.

#include "complex_sequence_internal.hpp"

namespace mask::workflows {

using namespace sequence_internal;

namespace {

void CleanupTempFileTriplet(const wchar_t* path) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return;
    }
    DeleteFileW(path);
    wchar_t aux[1040]{};
    if (std::swprintf(aux, std::size(aux), L"%ls.bak", path) >= 0) {
        DeleteFileW(aux);
    }
    if (std::swprintf(aux, std::size(aux), L"%ls.tmp", path) >= 0) {
        DeleteFileW(aux);
    }
}

[[nodiscard]] bool BuildUniqueTempFilePath(const wchar_t* tag, wchar_t* outPath, size_t outCap) noexcept {
    static std::atomic<uint32_t> s_seq{0};
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir);
    if (len == 0U || len >= static_cast<DWORD>(std::size(tempDir))) {
        return false;
    }
    const uint32_t seq = s_seq.fetch_add(1U, std::memory_order_relaxed);
    return std::swprintf(
        outPath,
        outCap,
        L"%ls%ls_%lu_%u.bin",
        tempDir,
        tag,
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned>(seq)) > 0;
}

} // namespace

bool ComplexSequenceEngine::RunControlFlowSelfTest() noexcept {
    std::unique_ptr<mask::core::EngineSharedState> state(new (std::nothrow) mask::core::EngineSharedState{});
    if (!state) {
        return false;
    }

    static int s_mockColorCalls = 0;
    const PixelSampleFn mockSampler = [](int32_t, int32_t, uint8_t& r, uint8_t& g, uint8_t& b) noexcept -> bool {
        ++s_mockColorCalls;
        if (s_mockColorCalls == 1 || s_mockColorCalls == 3) {
            r = 10U; g = 200U; b = 30U;
        } else {
            r = 240U; g = 15U; b = 15U;
        }
        return true;
    };

    ComplexSequenceEngine engine(*state, mockSampler);
    if (!engine.workerConfigs_ || !engine.configs_) {
        return false;
    }
    engine.dryRunLaunchesForTest_ = true;

    auto drainKeyClicks = [&](uint16_t* outVks, size_t maxOut, size_t& outCount) noexcept -> bool {
        outCount = 0U;
        mask::core::AuxOutputCommand cmd{};
        while (state->auxOutputQueue.try_pop(cmd)) {
            if (cmd.kind == static_cast<uint8_t>(mask::core::AuxActionKind::KeyClick)) {
                if (outCount >= maxOut) {
                    return false;
                }
                outVks[outCount++] = cmd.vk;
            }
        }
        return true;
    };

    auto runCase = [&](const mask::core::ComplexSequenceConfig& cfg,
                       const uint16_t* expectedVks,
                       size_t expectedCount) noexcept -> bool {
        mask::core::AuxOutputCommand trash{};
        while (state->auxOutputQueue.try_pop(trash)) {}

        (*engine.configs_)[0] = cfg;
        SanitizeComplexSequenceConfig((*engine.configs_)[0], 0);
        (*engine.workerConfigs_)[0] = (*engine.configs_)[0];
        engine.StartSequenceSlot(0, false);

        for (int guard = 0; guard < 16 && engine.runtime_[0].active; ++guard) {
            (void)engine.AdvanceSequence(0, NowQpc());
        }
        if (engine.runtime_[0].active) {
            return false;
        }

        std::array<uint16_t, 32> actual{};
        size_t actualCount = 0U;
        if (!drainKeyClicks(actual.data(), actual.size(), actualCount)) {
            return false;
        }
        if (actualCount != expectedCount) {
            return false;
        }
        for (size_t i = 0; i < expectedCount; ++i) {
            if (actual[i] != expectedVks[i]) {
                return false;
            }
        }
        return true;
    };

    auto makeKeyClick = [](uint16_t vk) noexcept {
        mask::core::ComplexStep st{};
        st.kind       = static_cast<uint8_t>(mask::core::ComplexStepKind::KeyClick);
        st.vk         = vk;
        st.durationMs = 0U;
        return st;
    };
    auto makeCond = [](mask::core::ComplexConditionKind cond, bool neg) noexcept {
        mask::core::ComplexStep st{};
        st.kind = static_cast<uint8_t>(mask::core::ComplexStepKind::IfCheck);
        mask::core::SetStepConditionKind(st, cond);
        mask::core::SetStepConditionNegated(st, neg);
        return st;
    };

    // Case 1: If (LayerIs 1) -> Click 'A' -> Else -> Click 'B' -> EndIf
    {
        mask::core::ComplexSequenceConfig cfg{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 5;
        cfg.steps[0]  = makeCond(mask::core::ComplexConditionKind::LayerIs, false);
        cfg.steps[0].param = 1U;
        cfg.steps[1]  = makeKeyClick('A');
        cfg.steps[2].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::ElseBranch);
        cfg.steps[3]  = makeKeyClick('B');
        cfg.steps[4].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::EndIf);

        state->activeRemapLayer.store(1U, std::memory_order_release);
        const uint16_t exp1[1] = { 'A' };
        if (!runCase(cfg, exp1, 1U)) return false;

        state->activeRemapLayer.store(0U, std::memory_order_release);
        const uint16_t exp0[1] = { 'B' };
        if (!runCase(cfg, exp0, 1U)) return false;
    }

    // Case 2: Negated If (NOT KeyHeld 'K') -> Click 'C' -> EndIf
    {
        mask::core::ComplexSequenceConfig cfg{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 3;
        cfg.steps[0]  = makeCond(mask::core::ComplexConditionKind::KeyHeld, true);
        cfg.steps[0].vk = 'K';
        cfg.steps[1]  = makeKeyClick('C');
        cfg.steps[2].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::EndIf);

        state->physicalKeyState['K'].store(0U, std::memory_order_release);
        state->syntheticHeldState['K'].store(0U, std::memory_order_release);
        const uint16_t expOpen[1] = { 'C' };
        if (!runCase(cfg, expOpen, 1U)) return false;

        state->physicalKeyState['K'].store(1U, std::memory_order_release);
        const bool okHeld = runCase(cfg, nullptr, 0U);
        state->physicalKeyState['K'].store(0U, std::memory_order_release);
        if (!okHeld) return false;
    }

    // Case 3: LoopStart(3) -> If (ColorMatches) -> Click 'D' -> Else -> Click 'E' -> EndIf -> LoopEnd
    {
        s_mockColorCalls = 0;
        mask::core::ComplexSequenceConfig cfg{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 7;
        cfg.steps[0].kind  = static_cast<uint8_t>(mask::core::ComplexStepKind::LoopStart);
        cfg.steps[0].param = 3U;
        cfg.steps[1]       = makeCond(mask::core::ComplexConditionKind::ColorMatches, false);
        cfg.steps[1].r     = 10U;
        cfg.steps[1].g     = 200U;
        cfg.steps[1].b     = 30U;
        cfg.steps[1].tolerance = 10U;
        cfg.steps[2]       = makeKeyClick('D');
        cfg.steps[3].kind  = static_cast<uint8_t>(mask::core::ComplexStepKind::ElseBranch);
        cfg.steps[4]       = makeKeyClick('E');
        cfg.steps[5].kind  = static_cast<uint8_t>(mask::core::ComplexStepKind::EndIf);
        cfg.steps[6].kind  = static_cast<uint8_t>(mask::core::ComplexStepKind::LoopEnd);

        const uint16_t expLoop[3] = { 'D', 'E', 'D' };
        if (!runCase(cfg, expLoop, 3U)) return false;
    }

    // Case 4: Nested If (UnlockStateIs Locked -> false) -> If (LayerIs 0 -> true) -> Click 'X' -> Else -> Click 'Y' -> EndIf -> Else -> Click 'Z' -> EndIf
    {
        state->remapUnlocked.store(true, std::memory_order_release);
        state->activeRemapLayer.store(0U, std::memory_order_release);
        mask::core::ComplexSequenceConfig cfg{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 9;
        cfg.steps[0]  = makeCond(mask::core::ComplexConditionKind::UnlockStateIs, false);
        cfg.steps[0].param = 1U;
        cfg.steps[1]  = makeCond(mask::core::ComplexConditionKind::LayerIs, false);
        cfg.steps[1].param = 0U;
        cfg.steps[2]  = makeKeyClick('X');
        cfg.steps[3].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::ElseBranch);
        cfg.steps[4]  = makeKeyClick('Y');
        cfg.steps[5].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::EndIf);
        cfg.steps[6].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::ElseBranch);
        cfg.steps[7]  = makeKeyClick('Z');
        cfg.steps[8].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::EndIf);

        const uint16_t expNested[1] = { 'Z' };
        if (!runCase(cfg, expNested, 1U)) return false;
    }

    // Case 5: Unmatched If (LayerIs 2 -> false) -> Click 'X' (missing EndIf)
    {
        state->activeRemapLayer.store(0U, std::memory_order_release);
        mask::core::ComplexSequenceConfig cfg{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 2;
        cfg.steps[0]  = makeCond(mask::core::ComplexConditionKind::LayerIs, false);
        cfg.steps[0].param = 2U;
        cfg.steps[1]  = makeKeyClick('X');

        if (!runCase(cfg, nullptr, 0U)) return false;
    }

    // Case 6: Untrusted imported sequence approval gate (block, deny, allow & trust, trusted pass-through)
    {
        static uint32_t s_promptCount = 0U;
        static uint8_t  s_lastSeqIdx  = 0xFFU;
        static uint16_t s_lastStepIdx = 0xFFFFU;
        static bool     s_lastIsCmd   = false;
        static wchar_t  s_lastCmdText[128]{};

        s_promptCount = 0U;
        s_lastSeqIdx  = 0xFFU;
        s_lastStepIdx = 0xFFFFU;
        s_lastIsCmd   = false;
        s_lastCmdText[0] = L'\0';

        const CommandApprovalFn testCb = [](
            uint8_t sequenceIndex,
            uint16_t stepIndex,
            bool isShellCommand,
            const wchar_t* commandText
        ) noexcept {
            ++s_promptCount;
            s_lastSeqIdx  = sequenceIndex;
            s_lastStepIdx = stepIndex;
            s_lastIsCmd   = isShellCommand;
            if (commandText != nullptr) {
                wcsncpy_s(s_lastCmdText, commandText, _TRUNCATE);
            } else {
                s_lastCmdText[0] = L'\0';
            }
        };
        engine.SetCommandApprovalCallback(testCb);

        // 6a. Imported RunCommand: blocks cleanly, denies cleanly (does not execute, finishes cleanly)
        mask::core::ComplexSequenceConfig cfg{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 2U;
        cfg.steps[0].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand);
        wcscpy_s(cfg.steps[0].text, L"echo mask_blocked");
        cfg.steps[1] = makeKeyClick('T');
        mask::core::SetSequenceUntrustedImport(cfg, true);

        mask::core::AuxOutputCommand trash{};
        while (state->auxOutputQueue.try_pop(trash)) {}

        (*engine.configs_)[0] = cfg;
        SanitizeComplexSequenceConfig((*engine.configs_)[0], 0U);
        (*engine.workerConfigs_)[0] = (*engine.configs_)[0];
        if (!mask::core::IsSequenceUntrustedImport((*engine.workerConfigs_)[0])) {
            return false;
        }

        engine.StartSequenceSlot(0, false);
        const uint64_t wait1 = engine.AdvanceSequence(0, NowQpc());
        if (wait1 != 0ULL ||
            !engine.runtime_[0].active ||
            !engine.runtime_[0].waitingForCommandApproval ||
            !engine.runtime_[0].approvalPromptSent ||
            engine.runtime_[0].approvalPendingStep != 0U ||
            !engine.IsSequenceWaitingForApproval(0) ||
            s_promptCount != 1U ||
            s_lastSeqIdx != 0U ||
            s_lastStepIdx != 0U ||
            !s_lastIsCmd ||
            std::wcscmp(s_lastCmdText, L"echo mask_blocked") != 0 ||
            engine.testLaunchCount_ != 0U) {
            return false;
        }

        // Calling AdvanceSequence while waiting must not duplicate callback or run command
        if (engine.AdvanceSequence(0, NowQpc()) != 0ULL ||
            s_promptCount != 1U ||
            engine.testLaunchCount_ != 0U) {
            return false;
        }

        // Deny: clears wait, skips RunCommand without executing, executes trailing step, finishes
        engine.ResolveCommandApproval(0, false);
        for (int guard = 0; guard < 8 && engine.runtime_[0].active; ++guard) {
            (void)engine.AdvanceSequence(0, NowQpc());
        }
        if (engine.runtime_[0].active ||
            engine.runtime_[0].waitingForCommandApproval ||
            engine.IsSequenceWaitingForApproval(0) ||
            engine.testLaunchCount_ != 0U ||
            !mask::core::IsSequenceUntrustedImport((*engine.configs_)[0])) {
            return false;
        }

        std::array<uint16_t, 8> actual{};
        size_t actualCount = 0U;
        if (!drainKeyClicks(actual.data(), actual.size(), actualCount) ||
            actualCount != 1U || actual[0] != 'T') {
            return false;
        }

        // 6b. Imported LaunchProgram: blocks, Allow & Trust clears flag in configs_ & workerConfigs_ & executes
        cfg = mask::core::ComplexSequenceConfig{};
        cfg.enabled   = true;
        cfg.inUse     = true;
        cfg.stepCount = 2U;
        cfg.steps[0].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::LaunchProgram);
        wcscpy_s(cfg.steps[0].text, L"notepad.exe");
        cfg.steps[1] = makeKeyClick('U');
        mask::core::SetSequenceUntrustedImport(cfg, true);

        (*engine.configs_)[0] = cfg;
        SanitizeComplexSequenceConfig((*engine.configs_)[0], 0U);
        (*engine.workerConfigs_)[0] = (*engine.configs_)[0];

        engine.StartSequenceSlot(0, false);
        const uint64_t wait2 = engine.AdvanceSequence(0, NowQpc());
        if (wait2 != 0ULL ||
            !engine.runtime_[0].waitingForCommandApproval ||
            s_promptCount != 2U ||
            s_lastIsCmd ||
            std::wcscmp(s_lastCmdText, L"notepad.exe") != 0 ||
            engine.testLaunchCount_ != 0U) {
            return false;
        }

        engine.ResolveCommandApproval(0, true);
        if (mask::core::IsSequenceUntrustedImport((*engine.configs_)[0])) {
            return false;
        }
        for (int guard = 0; guard < 8 && engine.runtime_[0].active; ++guard) {
            (void)engine.AdvanceSequence(0, NowQpc());
        }
        if (engine.runtime_[0].active ||
            engine.runtime_[0].waitingForCommandApproval ||
            mask::core::IsSequenceUntrustedImport((*engine.workerConfigs_)[0]) ||
            engine.testLaunchCount_ != 1U ||
            engine.testLastLaunchWasCmd_ ||
            std::wcscmp(engine.testLastLaunchText_, L"notepad.exe") != 0) {
            return false;
        }
        if (!drainKeyClicks(actual.data(), actual.size(), actualCount) ||
            actualCount != 1U || actual[0] != 'U') {
            return false;
        }

        // 6c. Already-trusted sequence runs immediately with zero approval prompt
        engine.StartSequenceSlot(0, false);
        for (int guard = 0; guard < 8 && engine.runtime_[0].active; ++guard) {
            (void)engine.AdvanceSequence(0, NowQpc());
        }
        if (engine.runtime_[0].active ||
            s_promptCount != 2U ||
            engine.testLaunchCount_ != 2U) {
            return false;
        }
        if (!drainKeyClicks(actual.data(), actual.size(), actualCount) ||
            actualCount != 1U || actual[0] != 'U') {
            return false;
        }
    }

    // 7. Schema v3 CompiledBridgeCommand off-hot-path execution + untrusted-import CommandApprovalFn gate
    {
        static uint32_t s_bridgePrompts = 0U;
        static uint8_t  s_bridgeSeqIdx  = 0U;
        static uint16_t s_bridgeStepIdx = 0U;
        static bool     s_bridgeIsCmd   = false;
        static wchar_t  s_bridgeText[512]{};

        s_bridgePrompts = 0U;
        s_bridgeSeqIdx  = 0U;
        s_bridgeStepIdx = 0U;
        s_bridgeIsCmd   = false;
        s_bridgeText[0] = L'\0';

        CommandApprovalFn bridgeCb = [](
            uint8_t sequenceIndex,
            uint16_t stepIndex,
            bool isShellCommand,
            const wchar_t* commandText
        ) noexcept {
            ++s_bridgePrompts;
            s_bridgeSeqIdx  = sequenceIndex;
            s_bridgeStepIdx = stepIndex;
            s_bridgeIsCmd   = isShellCommand;
            if (commandText != nullptr) {
                wcsncpy_s(s_bridgeText, commandText, _TRUNCATE);
            } else {
                s_bridgeText[0] = L'\0';
            }
        };

        engine.SetCommandApprovalCallback(bridgeCb);
        engine.testLaunchCount_      = 0U;
        engine.testLastLaunchWasCmd_ = false;
        engine.testLastLaunchText_[0] = L'\0';

        mask::rules::RuleProfile prof{};
        prof.profileId = "bridge_selftest";
        prof.name      = "Bridge SelfTest";

        auto addBridgeRule = [&](mask::rules::ActionNodeKind kind, const char* text, bool untrusted) {
            mask::rules::RuleChain rc{};
            rc.enabled        = true;
            rc.category       = mask::rules::CategoryHint::Sequence;
            rc.trigger.vkCode = 'B';
            mask::rules::ActionNode an{};
            an.kind                     = kind;
            an.command.commandText      = text;
            an.command.untrustedImport  = untrusted;
            rc.actions.push_back(std::move(an));
            prof.rules.push_back(std::move(rc));
        };

        addBridgeRule(mask::rules::ActionNodeKind::RunCommand, "echo bridge_v3_blocked", true);
        addBridgeRule(mask::rules::ActionNodeKind::LaunchProgram, "calc.exe", true);
        addBridgeRule(mask::rules::ActionNodeKind::LaunchProgram, "trusted_app.exe", false);

        auto snap = mask::runtime::RuleCompiler::Compile(prof, 9ULL);
        if (!snap || snap->commands.size() != 3U) {
            return false;
        }
        mask::runtime::CompiledSnapshotHolder holder;
        holder.PublishSnapshot(snap, state.get());
        engine.SetSnapshotHolder(&holder);

        auto makeBridgeCmd = [&](uint32_t idx) noexcept -> mask::runtime::RuntimeBridgeCommand {
            const auto& cc = snap->commands[idx];
            mask::runtime::RuntimeBridgeCommand cmd{};
            cmd.kind            = cc.isShellCommand
                                    ? mask::runtime::RuntimeBridgeKind::RunCommand
                                    : mask::runtime::RuntimeBridgeKind::LaunchProgram;
            cmd.untrustedImport = cc.untrustedImport;
            cmd.ruleIndex       = cc.ruleIndex;
            cmd.actionIndex     = cc.actionIndex;
            cmd.resourceIndex   = idx;
            cmd.snapshotGen     = snap->generation;
            return cmd;
        };

        // 7a. Untrusted RunCommand prompts, stays blocked while pending, and denies cleanly
        if (!engine.EnqueueCompiledBridgeCommand(makeBridgeCmd(0U))) return false;
        engine.ProcessBridgeCommands();
        if (s_bridgePrompts != 1U ||
            s_bridgeSeqIdx < kBridgeApprovalSlotBase ||
            !s_bridgeIsCmd ||
            std::wcscmp(s_bridgeText, L"echo bridge_v3_blocked") != 0 ||
            !engine.IsSequenceWaitingForApproval(s_bridgeSeqIdx) ||
            engine.testLaunchCount_ != 0U) {
            return false;
        }
        engine.ProcessBridgeCommands();
        if (s_bridgePrompts != 1U || engine.testLaunchCount_ != 0U) {
            return false;
        }
        engine.ResolveCommandApproval(s_bridgeSeqIdx, false);
        engine.ProcessBridgeCommands();
        if (engine.IsSequenceWaitingForApproval(s_bridgeSeqIdx) || engine.testLaunchCount_ != 0U) {
            return false;
        }

        // 7b. Untrusted LaunchProgram prompts -> Allow & Trust -> runs + caches trust for subsequent calls
        if (!engine.EnqueueCompiledBridgeCommand(makeBridgeCmd(1U))) return false;
        engine.ProcessBridgeCommands();
        if (s_bridgePrompts != 2U ||
            s_bridgeIsCmd ||
            std::wcscmp(s_bridgeText, L"calc.exe") != 0 ||
            !engine.IsSequenceWaitingForApproval(s_bridgeSeqIdx) ||
            engine.testLaunchCount_ != 0U) {
            return false;
        }
        engine.ResolveCommandApproval(s_bridgeSeqIdx, true);
        engine.ProcessBridgeCommands();
        if (engine.IsSequenceWaitingForApproval(s_bridgeSeqIdx) ||
            engine.testLaunchCount_ != 1U ||
            engine.testLastLaunchWasCmd_ ||
            std::wcscmp(engine.testLastLaunchText_, L"calc.exe") != 0) {
            return false;
        }

        // 7c. Re-running the Allow & Trusted command skips prompt and executes immediately
        if (!engine.EnqueueCompiledBridgeCommand(makeBridgeCmd(1U))) return false;
        engine.ProcessBridgeCommands();
        if (s_bridgePrompts != 2U || engine.testLaunchCount_ != 2U) {
            return false;
        }

        // 7d. Already-trusted compiled command runs immediately with zero prompt
        if (!engine.EnqueueCompiledBridgeCommand(makeBridgeCmd(2U))) return false;
        engine.ProcessBridgeCommands();
        if (s_bridgePrompts != 2U ||
            engine.testLaunchCount_ != 3U ||
            std::wcscmp(engine.testLastLaunchText_, L"trusted_app.exe") != 0) {
            return false;
        }

        // 7e. Fail-closed when CommandApprovalFn is nullptr on untrusted import
        engine.SetCommandApprovalCallback(nullptr);
        if (!engine.EnqueueCompiledBridgeCommand(makeBridgeCmd(0U))) return false;
        engine.ProcessBridgeCommands();
        if (engine.testLaunchCount_ != 3U) {
            return false;
        }

        engine.SetSnapshotHolder(nullptr);
    }

    return true;
}

bool ComplexSequenceEngine::RunSaveMigrationSelfTest() noexcept {
    wchar_t path[1040]{};
    if (!BuildUniqueTempFilePath(L"mask_seq_v1", path, std::size(path))) {
        return false;
    }

    struct CleanupGuard {
        const wchar_t* p;
        ~CleanupGuard() noexcept { CleanupTempFileTriplet(p); }
    } cleanup{path};

    std::unique_ptr<SequencesFilePayloadV1> v1(new (std::nothrow) SequencesFilePayloadV1{});
    if (!v1) {
        return false;
    }
    v1->magic    = kComplexSequencesMagic;
    v1->version  = kComplexSequencesVersionV1;
    v1->count    = static_cast<uint32_t>(mask::core::kMaxComplexSequences);
    v1->reserved = 0U;

    {
        auto& s       = v1->sequences[0];
        s.slotIndex   = 0U;
        s.enabled     = true;
        s.inUse       = true;
        s.triggerMode = 1U;
        s.triggerVk   = VK_F5;
        s.stepCount   = 3U;
        s.humanizePct = 10U;
        wcscpy_s(s.name, L"Legacy V1 Workflow");
        mask::core::SetSequenceUntrustedImport(s, true);
        s.reserved[1] = 0x55U; // obsolete byte cleared on sanitize

        s.steps[0].kind       = static_cast<uint8_t>(mask::core::ComplexStepKind::KeyClick);
        s.steps[0].vk         = 'E';
        s.steps[0].durationMs = 0U;

        s.steps[1].kind       = static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs);
        s.steps[1].durationMs = 4'500'000U; // > 600'000 / 3'600'000 -> uncapped

        s.steps[2].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand);
        wcscpy_s(s.steps[2].text, L"echo v1_migrated");
    }

    {
        auto& s       = v1->sequences[1];
        s.slotIndex   = 1U;
        s.enabled     = true;
        s.inUse       = true;
        s.triggerMode = 0U;
        s.stepCount   = 1U;
        wcscpy_s(s.name, L"User Local Launch");
        s.steps[0].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::LaunchProgram);
        wcscpy_s(s.steps[0].text, L"C:\\Windows\\notepad.exe");
    }

    if (!WriteFileAtomic(path, v1.get(), sizeof(SequencesFilePayloadV1))) {
        return false;
    }

    std::unique_ptr<ConfigArray> loaded(new (std::nothrow) ConfigArray{});
    if (!loaded || !LoadSequences(path, *loaded)) {
        return false;
    }

    const auto& s0 = (*loaded)[0];
    if (!s0.enabled || !s0.inUse ||
        s0.triggerMode != 1U || s0.triggerVk != VK_F5 || s0.stepCount != 3U || s0.humanizePct != 10U ||
        !mask::core::IsSequenceUntrustedImport(s0) ||
        s0.reserved[1] != 0U ||
        s0.steps[0].durationMs != 0U ||
        s0.steps[1].durationMs != 4'500'000U ||
        std::wcscmp(s0.steps[2].text, L"echo v1_migrated") != 0 ||
        std::wcscmp(s0.name, L"Legacy V1 Workflow") != 0) {
        return false;
    }

    const auto& s1 = (*loaded)[1];
    if (mask::core::IsSequenceUntrustedImport(s1) ||
        std::wcscmp(s1.steps[0].text, L"C:\\Windows\\notepad.exe") != 0) {
        return false;
    }

    if (!SaveSequences(path, *loaded)) {
        return false;
    }
    std::unique_ptr<ConfigArray> v2Reloaded(new (std::nothrow) ConfigArray{});
    if (!v2Reloaded || !LoadSequences(path, *v2Reloaded)) {
        return false;
    }
    if ((*v2Reloaded)[0].steps[1].durationMs != 4'500'000U ||
        !mask::core::IsSequenceUntrustedImport((*v2Reloaded)[0]) ||
        mask::core::IsSequenceUntrustedImport((*v2Reloaded)[1])) {
        return false;
    }

    return true;
}

} // namespace mask::workflows

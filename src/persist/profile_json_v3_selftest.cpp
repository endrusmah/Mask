// Schema v3 JSON self-tests (roundtrip, workspace override, .bak fallback, legacy migration).
// Split from profile_json_v3.cpp: test-only code, kept out of the runtime parts.

#include "profile_json_v3_internal.hpp"

namespace mask::profile_json_v3 {

using namespace json_internal;

// =====================================================================================
//  Self-Tests
// =====================================================================================

bool RunProfileJsonV3SelfTest() noexcept {
    try {
        RuleWorkspace ws{};
        ws.globalBase.name = "Global Base";
        LayerDef gLayer1{};
        gLayer1.id = 1U;
        gLayer1.name = "Global Nav";
        gLayer1.colorRgb = 0xA855F7U;
        gLayer1.mouseCurve.enabled = true;
        gLayer1.mouseCurve.sensMultiplier = 1.4f;
        gLayer1.gamepadProfile.enabled = true;
        gLayer1.gamepadProfile.stickToWasd = true;
        gLayer1.gamepadProfile.dualStageTrigger = true;
        ws.globalBase.layers.push_back(std::move(gLayer1));

        RuleChain gRule1 = CreateRuleFromTemplate(TemplateKind::SimpleRemap);
        gRule1.id = "global-capslock-nav";
        gRule1.name = "Global Caps -> Layer 1";
        gRule1.enabled = true;
        gRule1.pinned = true;
        gRule1.trigger.vkCode = VK_CAPITAL;
        gRule1.trigger.codeStr = "VK_CAPITAL";
        gRule1.actions[0].kind = ActionNodeKind::LayerAction;
        gRule1.actions[0].layerAction.mode = LayerActionMode::Momentary;
        gRule1.actions[0].layerAction.targetLayer = 1U;

        RuleChain gRule2 = CreateRuleFromTemplate(TemplateKind::BlankChain);
        gRule2.id = "global-shared-panic";
        gRule2.name = "Shared Base Rule";
        gRule2.enabled = true;
        ws.globalBase.rules.push_back(gRule1);
        ws.globalBase.rules.push_back(gRule2);

        ws.deviceNicknames.push_back(DeviceNickname{"dev-mouse-01", 0x046DU, 0xC08BU, "G502 Hero \u2605"});

        // Profile 0: inheritsGlobal = true, overrides global-shared-panic, tests all nodes
        RuleProfile p0{};
        p0.profileId = "prof-gaming";
        p0.name = "FPS \u6771\u4EAC";
        p0.inheritsGlobal = true;
        p0.autoSwitch = AutoSwitchConfig{true, "valorant.exe", "VALORANT"};
        LayerDef l15{};
        l15.id = 15U;
        l15.name = "Sniper Layer 15";
        l15.colorRgb = 0x38BDF8U;
        p0.layers.push_back(l15);

        RuleChain overrideRule = CreateRuleFromTemplate(TemplateKind::RapidFireRepeat);
        overrideRule.id = "global-shared-panic"; // Overrides globalBase rule by id!
        overrideRule.name = "Overridden Rapid 50k CPS";
        overrideRule.enabled = true;
        overrideRule.settings.priority = ChainPriority::Realtime;
        overrideRule.settings.concurrency = ConcurrencyPolicy::Parallel;
        overrideRule.settings.maxParallelInstances = 6U;
        overrideRule.settings.exclusiveMouseLock = true;
        overrideRule.settings.cooldownMs = 10U;
        overrideRule.settings.layerGateMask = (1U << 15U) | 1U;
        overrideRule.settings.deviceId = "dev-mouse-01";
        overrideRule.settings.speedScale = 1.5f;
        overrideRule.settings.jitter = JitterConfig{JitterMode::Gaussian, 12U}; // Must NOT serialize; ignored/Exact
        overrideRule.settings.feedback = FeedbackMode::AudioTick;
        overrideRule.trigger.mode = TriggerMode::Chord;
        overrideRule.trigger.AddSecondaryCode(VK_LSHIFT, "VK_LSHIFT");
        overrideRule.trigger.permissiveHold = true;
        overrideRule.actions[0].repeatOutput.timingMode = RepeatTimingMode::CpsDuty;
        overrideRule.actions[0].repeatOutput.cps = 50000.0;
        overrideRule.actions[0].repeatOutput.dutyPct = 100.0;
        overrideRule.actions[0].repeatOutput.jitterOverride = JitterConfig{JitterMode::Gaussian, 15U};
        overrideRule.actions[0].repeatOutput.SyncDownUpFromCpsDuty();
        if (!overrideRule.actions[0].repeatOutput.IsUnstableTiming()) {
            return false;
        }

        // Rich multi-condition & multi-action rule covering every ConditionKind & ActionNodeKind
        RuleChain rich{};
        rich.id = "rich-chain-all";
        rich.name = "Rich \"Quoted\" \\ Chain";
        rich.enabled = true;
        rich.category = CategoryHint::Sequence;
        rich.trigger.type = TriggerType::Key;
        rich.trigger.vkCode = 'A';
        rich.trigger.codeStr = "A";
        rich.trigger.mode = TriggerMode::Socd;
        rich.trigger.socdMode = SocdMode::AbsolutePrimary;
        rich.trigger.AddSecondaryCode('D', "D");

        rich.conditions.op = ConditionGroupOp::Or;
        ConditionNode cRoi{};
        cRoi.kind = ConditionKind::ScreenRoi;
        cRoi.onFail = ConditionFailPolicy::SkipNextNode;
        cRoi.screenRoi.colorSpace = ColorSpaceMode::CieLab;
        cRoi.screenRoi.matchMode = RoiMatchMode::TemplateSad;
        cRoi.screenRoi.matchRule = mask::core::ColorTriggerMatchRule::ZoneAverage;
        cRoi.screenRoi.anchor = RoiAnchor::CursorRelative;
        cRoi.screenRoi.offsetX = -12;
        cRoi.screenRoi.offsetY = 8;
        cRoi.screenRoi.templateSize = 32U;
        cRoi.screenRoi.templatePixels = {0xAAU, 0xBBU, 0xCCU, 0xDDU};
        cRoi.screenRoi.targetColor[0] = 55.5f;
        cRoi.screenRoi.tolerance[0] = 4.25f;
        cRoi.screenRoi.reactionDelayMs = 0.5;
        cRoi.screenRoi.reactionJitterMs = 1.25;

        ConditionNode cAudio{};
        cAudio.kind = ConditionKind::AudioPeak;
        cAudio.invert = true;
        cAudio.audioPeak.band = AudioBand::Low;
        cAudio.audioPeak.thresholdDb = -18.5f;
        cAudio.audioPeak.persistenceMs = 35U;

        ConditionNode cState{};
        cState.kind = ConditionKind::StateCheck;
        cState.stateCheck.kind = StateCheckKind::VarCompare;
        cState.stateCheck.varName = "ammo";
        cState.stateCheck.compareOp = CompareOp::Gt;
        cState.stateCheck.compareVal = 3.5;

        rich.conditions.nodes = {cRoi, cAudio, cState};

        ActionNode aKey{};
        aKey.kind = ActionNodeKind::KeyAction;
        aKey.keyAction.mode = KeyActionMode::Tap;
        aKey.keyAction.vkCode = 'E';
        aKey.keyAction.downMs = 0.0; // Zero ms preserved!
        aKey.keyAction.upMs = 0.0;
        aKey.keyAction.jitterOverride = JitterConfig{JitterMode::Uniform, 8U};

        ActionNode aPtr{};
        aPtr.kind = ActionNodeKind::PointerDelta;
        aPtr.pointerDelta.mode = PointerDeltaMode::RelativeBezier;
        aPtr.pointerDelta.curve = {{0.0f, 0.0f}, {5.5f, -3.25f}, {12.0f, -6.0f}, {20.0f, 0.0f}};
        aPtr.pointerDelta.durationMs = 14.5;
        aPtr.pointerDelta.smoothing = 0.75f;
        aPtr.pointerDelta.variancePx[0] = 1.5f;
        aPtr.pointerDelta.variancePx[1] = 2.0f;

        ActionNode aWait{};
        aWait.kind = ActionNodeKind::Wait;
        aWait.wait.waitMs = 0.0;
        aWait.wait.waitUntilCondition = true;
        aWait.wait.timeoutMs = 500U;
        aWait.wait.condition = cAudio;
        aWait.wait.jitterOverride = JitterConfig{JitterMode::Uniform, 5U};

        ActionNode aLoopS{};
        aLoopS.kind = ActionNodeKind::LoopStart;
        aLoopS.loopStart.count = 3U;
        aLoopS.loopStart.whileHeld = true;

        ActionNode aIf{};
        aIf.kind = ActionNodeKind::IfCheck;
        aIf.ifCheck.condition = cState;

        ActionNode aElse{}; aElse.kind = ActionNodeKind::ElseBranch;
        ActionNode aEndIf{}; aEndIf.kind = ActionNodeKind::EndIf;
        ActionNode aLoopE{}; aLoopE.kind = ActionNodeKind::LoopEnd;

        ActionNode aLayer{};
        aLayer.kind = ActionNodeKind::LayerAction;
        aLayer.layerAction.mode = LayerActionMode::OneShot;
        aLayer.layerAction.targetLayer = 15U;

        ActionNode aVar{};
        aVar.kind = ActionNodeKind::SetVar;
        aVar.setVar.name = "shots";
        aVar.setVar.op = SetVarOp::Inc;
        aVar.setVar.value = 1.0;

        ActionNode aCd{};
        aCd.kind = ActionNodeKind::StartCooldown;
        aCd.startCooldown.name = "burst";
        aCd.startCooldown.durationMs = 250U;

        ActionNode aGp{};
        aGp.kind = ActionNodeKind::GamepadOutput;
        aGp.gamepadOutput.target = GamepadOutputTarget::RightTrigger;
        aGp.gamepadOutput.value = 0.85f;
        aGp.gamepadOutput.isHold = true;

        ActionNode aRad{};
        aRad.kind = ActionNodeKind::RadialMenu;
        aRad.radialMenu.slices.push_back(RadialSlice{"Reload", "refresh", 0x38BDF8U, "Rule", "r1"});
        aRad.radialMenu.slices.push_back(RadialSlice{"Ping", "pin", 0xA855F7U, "Layer", "1"});

        ActionNode aWarp{};
        aWarp.kind = ActionNodeKind::WarpToMonitor;
        aWarp.warpToMonitor.monitorIdx = 1;

        ActionNode aSw{};
        aSw.kind = ActionNodeKind::SwitchProfile;
        aSw.switchProfile.profileId = "prof-work";

        ActionNode aLaunch{};
        aLaunch.kind = ActionNodeKind::LaunchProgram;
        aLaunch.command.commandText = "C:\\Tools\\App.exe --flag";
        aLaunch.command.untrustedImport = false; // Saved trusted in workspace, forced true on single-profile/rule import!

        ActionNode aCmd{};
        aCmd.kind = ActionNodeKind::RunCommand;
        aCmd.command.commandText = "echo \"hello\"\nline2";
        aCmd.command.untrustedImport = false;

        rich.actions = {aKey, aPtr, aWait, aLoopS, aIf, aElse, aEndIf, aLoopE,
                        aLayer, aVar, aCd, aGp, aRad, aWarp, aSw, aLaunch, aCmd};

        p0.rules.push_back(overrideRule);
        p0.rules.push_back(rich);

        RuleProfile p1{};
        p1.profileId = "prof-work";
        p1.name = "Work";
        p1.inheritsGlobal = false;

        ws.profiles = {p0, p1};
        ws.activeProfileIdx = 1U;

        // 1. Check ResolveEffectiveProfile inheritance + id override
        const RuleProfile eff0 = ws.ResolveEffectiveProfile(0U);
        const RuleProfile eff1 = ws.ResolveEffectiveProfile(1U);
        if (eff0.rules.size() != 3U ||
            eff0.rules[0].id != "global-capslock-nav" ||
            eff0.rules[1].id != "global-shared-panic" ||
            eff0.rules[1].name != "Overridden Rapid 50k CPS" ||
            eff0.rules[2].id != "rich-chain-all" ||
            eff0.FindLayer(1U) == nullptr ||
            eff0.FindLayer(15U) == nullptr ||
            !eff1.rules.empty()) {
            return false;
        }

        // 2. Workspace JSON roundtrip + atomic save & .bak recovery
        std::string wsJson;
        if (!SerializeWorkspaceToJson(ws, wsJson)) return false;
        if (wsJson.find("\"jitter\":") != std::string::npos) return false;
        RuleWorkspace wsLoaded{};
        if (!DeserializeWorkspaceFromJson(wsJson, wsLoaded)) return false;
        if (wsLoaded.activeProfileIdx != 1U ||
            wsLoaded.profiles.size() != 2U ||
            wsLoaded.globalBase.rules.size() != 2U ||
            wsLoaded.ResolveDeviceDisplayName("dev-mouse-01") != "G502 Hero \u2605" ||
            wsLoaded.profiles[0].rules[1].HasUntrustedCommands()) { // Trusted in workspace!
            return false;
        }

        const auto& lo = wsLoaded.profiles[0].rules[0];
        if (lo.settings.concurrency != ConcurrencyPolicy::Parallel ||
            lo.settings.maxParallelInstances != 6U ||
            !lo.settings.exclusiveMouseLock ||
            lo.settings.jitter.mode != JitterMode::Exact ||
            lo.settings.jitter.percent != 0U ||
            lo.actions.empty() ||
            !lo.actions[0].repeatOutput.jitterOverride.has_value() ||
            lo.actions[0].repeatOutput.jitterOverride->mode != JitterMode::Gaussian ||
            lo.actions[0].repeatOutput.jitterOverride->percent != 15U) {
            return false;
        }

        const auto& lr = wsLoaded.profiles[0].rules[1];
        if (lr.conditions.nodes.size() != 3U ||
            lr.conditions.nodes[0].screenRoi.colorSpace != ColorSpaceMode::CieLab ||
            lr.conditions.nodes[0].screenRoi.templatePixels.size() != 4U ||
            lr.conditions.nodes[0].screenRoi.reactionDelayMs != 0.5 ||
            lr.conditions.nodes[0].screenRoi.reactionJitterMs != 1.25 ||
            lr.conditions.nodes[1].audioPeak.thresholdDb != -18.5f ||
            lr.conditions.nodes[2].stateCheck.compareVal != 3.5 ||
            lr.actions.size() != 17U ||
            lr.actions[0].keyAction.downMs != 0.0 ||
            !lr.actions[0].keyAction.jitterOverride.has_value() ||
            lr.actions[0].keyAction.jitterOverride->mode != JitterMode::Uniform ||
            lr.actions[0].keyAction.jitterOverride->percent != 8U ||
            lr.actions[1].pointerDelta.curve.size() != 4U ||
            !lr.actions[2].wait.jitterOverride.has_value() ||
            lr.actions[2].wait.jitterOverride->mode != JitterMode::Uniform ||
            lr.actions[2].wait.jitterOverride->percent != 5U ||
            lr.actions[12].radialMenu.slices.size() != 2U ||
            lr.actions[16].command.commandText != "echo \"hello\"\nline2") {
            return false;
        }

        // Verify tolerant parsing of legacy JSON with settings.jitter & missing maxParallelInstances/exclusiveMouseLock
        {
            const std::string legacySettingsRuleJson = R"({
                "id": "legacy-settings-rule",
                "name": "Legacy Settings",
                "enabled": true,
                "settings": {
                    "priority": "Normal",
                    "concurrency": "Restart",
                    "jitter": { "mode": "Gaussian", "percent": 20 }
                },
                "trigger": { "type": "Key", "vkCode": 65, "mode": "Hold" },
                "actions": [
                    { "kind": "KeyAction", "mode": "Tap", "vkCode": 66, "downMs": 10, "upMs": 0, "jitterOverride": { "mode": "Uniform", "percent": 9 } }
                ]
            })";
            RuleChain legacyParsed{};
            bool legacyCmd = false;
            if (!DeserializeRuleFromJson(legacySettingsRuleJson, legacyParsed, legacyCmd) ||
                legacyParsed.settings.maxParallelInstances != 4U ||
                legacyParsed.settings.exclusiveMouseLock ||
                legacyParsed.settings.jitter.mode != JitterMode::Exact ||
                legacyParsed.settings.jitter.percent != 0U ||
                legacyParsed.actions.empty() ||
                !legacyParsed.actions[0].keyAction.jitterOverride.has_value() ||
                legacyParsed.actions[0].keyAction.jitterOverride->mode != JitterMode::Uniform ||
                legacyParsed.actions[0].keyAction.jitterOverride->percent != 9U) {
                return false;
            }
        }

        // Atomic save + .bak fallback test
        wchar_t tempDir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tempDir) > 0U) {
            wchar_t wsPath[MAX_PATH + 64]{};
            std::swprintf(wsPath, std::size(wsPath), L"%lsmask_ws_v3_test_%lu.json",
                          tempDir, static_cast<unsigned long>(GetCurrentProcessId()));
            const std::wstring bakPath = std::wstring(wsPath) + L".bak";
            const std::wstring tmpPath = std::wstring(wsPath) + L".tmp";
            DeleteFileW(wsPath);
            DeleteFileW(bakPath.c_str());
            DeleteFileW(tmpPath.c_str());

            if (!SaveWorkspaceToJsonFile(wsPath, ws)) return false;
            RuleWorkspace wsUpdated = ws;
            wsUpdated.activeProfileIdx = 0U;
            if (!SaveWorkspaceToJsonFile(wsPath, wsUpdated)) {
                DeleteFileW(wsPath); DeleteFileW(bakPath.c_str());
                return false;
            }
            // Verify .bak exists and corrupt primary falls back cleanly to .bak
            if (GetFileAttributesW(bakPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(wsPath); DeleteFileW(bakPath.c_str());
                return false;
            }
            (void)WriteFileAtomicUtf8(wsPath, "{corrupt json");
            RuleWorkspace recovered{};
            const bool recOk = LoadWorkspaceFromJsonFile(wsPath, recovered);
            DeleteFileW(wsPath);
            DeleteFileW(bakPath.c_str());
            DeleteFileW(tmpPath.c_str());
            if (!recOk || recovered.profiles.size() != 2U) return false;
        }

        // 3. Single-profile export/import MUST force untrustedImport = true
        std::string profJson;
        if (!SerializeProfileToJson(p0, profJson)) return false;
        RuleProfile impProf{};
        bool profHasCmd = false;
        if (!DeserializeProfileFromJson(profJson, impProf, profHasCmd) ||
            !profHasCmd ||
            !impProf.rules[1].HasUntrustedCommands()) {
            return false;
        }

        // 4. Single-rule Copy as JSON MUST force untrustedImport = true
        std::string ruleJson;
        if (!SerializeRuleToJson(rich, ruleJson)) return false;
        RuleChain impRule{};
        bool ruleHasCmd = false;
        if (!DeserializeRuleFromJson(ruleJson, impRule, ruleHasCmd) ||
            !ruleHasCmd ||
            !impRule.HasUntrustedCommands()) {
            return false;
        }

        // 5. Invalid JSON must be rejected cleanly
        RuleWorkspace untouched = wsLoaded;
        const std::string badJsons[] = {
            "", "{bad", "[]",
            "{\"schemaVersion\": 99, \"app\": \"Mask\", \"profiles\": []}",
            "{\"schemaVersion\": 3, \"app\": \"Other\", \"profiles\": []}",
            "{\"schemaVersion\": 3, \"app\": \"Mask\", \"profiles\": []} trailing"
        };
        for (const auto& bj : badJsons) {
            if (DeserializeWorkspaceFromJson(bj, untouched)) return false;
        }
        if (untouched.activeProfileIdx != 1U) return false;

        return true;
    } catch (...) {
        return false;
    }
}

bool RunLegacyMigrationSelfTest() noexcept {
    try {
        wchar_t tempBase[MAX_PATH]{};
        const DWORD len = GetTempPathW(MAX_PATH, tempBase);
        if (len == 0U || len >= MAX_PATH - 64U) return false;

        const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t dir1[MAX_PATH + 64]{};
        wchar_t dir2[MAX_PATH + 64]{};
        std::swprintf(dir1, std::size(dir1), L"%lsmask_mig_v3_test1_%lu", tempBase, pid);
        std::swprintf(dir2, std::size(dir2), L"%lsmask_mig_v3_test2_%lu", tempBase, pid);
        CreateDirectoryW(dir1, nullptr);
        CreateDirectoryW(dir2, nullptr);

        auto writeBin = [](const std::wstring& path, const void* data, size_t sz) noexcept -> bool {
            const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            DWORD w = 0U;
            const bool ok = WriteFile(h, data, static_cast<DWORD>(sz), &w, nullptr) != FALSE && w == sz;
            CloseHandle(h);
            return ok;
        };

        auto cleanDir = [](const wchar_t* d) {
            const std::wstring pattern = std::wstring(d) + L"\\*";
            WIN32_FIND_DATAW fd{};
            const HANDLE hf = FindFirstFileW(pattern.c_str(), &fd);
            if (hf != INVALID_HANDLE_VALUE) {
                do {
                    if (std::wcscmp(fd.cFileName, L".") != 0 && std::wcscmp(fd.cFileName, L"..") != 0) {
                        DeleteFileW((std::wstring(d) + L"\\" + fd.cFileName).c_str());
                    }
                } while (FindNextFileW(hf, &fd) != FALSE);
                FindClose(hf);
            }
            RemoveDirectoryW(d);
        };

        struct Cleanup {
            const wchar_t* d1;
            const wchar_t* d2;
            void (*fn)(const wchar_t*);
            ~Cleanup() { fn(d1); fn(d2); }
        } guard{dir1, dir2, cleanDir};

        const std::wstring sDir1(dir1);
        const std::wstring sDir2(dir2);

        // Bank 0: profiles.bin (v1), sequences.bin (v2), triggers.bin (v1), remaps.bin (v2)
        {
            auto macros = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
            (*macros)[0].slotIndex = 0U;
            (*macros)[0].enabled = true;
            (*macros)[0].triggerVk = VK_XBUTTON1;
            (*macros)[0].outputVk = VK_LBUTTON;
            (*macros)[0].mode = static_cast<uint8_t>(mask::core::MacroMode::HoldToLoop);
            (*macros)[0].dwellDurationNs = 0ULL;
            (*macros)[0].recoveryDurationNs = 10'000ULL; // 0.01 ms
            (*macros)[0].reserved[0] = 1U;
            mask::core::SetHumanizePercent((*macros)[0], 12U);
            wcscpy_s((*macros)[0].name, L"Zero Dwell");

            (*macros)[1].slotIndex = 1U;
            (*macros)[1].enabled = true;
            (*macros)[1].triggerVk = 'A';
            (*macros)[1].outputVk = 'D';
            (*macros)[1].mode = static_cast<uint8_t>(mask::core::MacroMode::SocdPair);
            (*macros)[1].reserved[0] = 1U;
            wcscpy_s((*macros)[1].name, L"Legacy SOCD");

            const size_t profBytes = 8U + sizeof(*macros);
            auto buf = std::make_unique<uint8_t[]>(profBytes);
            const uint32_t hdr[2]{0x4D41534BU, 1U}; // 'MASK' v1
            std::memcpy(buf.get(), hdr, 8U);
            std::memcpy(buf.get() + 8U, macros->data(), sizeof(*macros));
            if (!writeBin(sDir1 + L"\\profiles.bin", buf.get(), profBytes)) return false;
        }

        {
            struct SeqImg {
                uint32_t magic{0x4D534551U};
                uint32_t version{2U};
                uint32_t count{static_cast<uint32_t>(mask::core::kMaxComplexSequences)};
                uint32_t reserved{0U};
                std::array<mask::core::ComplexSequenceConfig, mask::core::kMaxComplexSequences> seqs{};
            };
            auto img = std::make_unique<SeqImg>();
            auto& q = img->seqs[0];
            q.inUse = true;
            q.enabled = true;
            q.triggerVk = VK_F7;
            q.stepCount = 2U;
            q.steps[0].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::WaitMs);
            q.steps[0].durationMs = 0U;
            q.steps[1].kind = static_cast<uint8_t>(mask::core::ComplexStepKind::RunCommand);
            wcscpy_s(q.steps[1].text, L"whoami");
            mask::core::SetSequenceUntrustedImport(q, true);
            wcscpy_s(q.name, L"Legacy Seq");
            if (!writeBin(sDir1 + L"\\sequences.bin", img.get(), sizeof(SeqImg))) return false;
        }

        {
            struct TrigImg {
                uint32_t magic{0x4D545247U};
                uint32_t version{1U};
                uint32_t count{static_cast<uint32_t>(mask::core::kMaxColorTriggers)};
                uint32_t reserved{0U};
                std::array<mask::core::ColorTriggerConfig, mask::core::kMaxColorTriggers> trigs{};
            };
            auto img = std::make_unique<TrigImg>();
            auto& t = img->trigs[0];
            t.inUse = true;
            t.enabled = true;
            t.mode = 4U; // legacy out-of-range v1 -> migrates to MatchColor
            mask::core::SetTriggerMatchRule(t, mask::core::ColorTriggerMatchRule::ZoneAverage);
            t.r = 10U; t.g = 220U; t.b = 90U; t.tolerance = 30U;
            wcscpy_s(t.name, L"Legacy Trig");
            if (!writeBin(sDir1 + L"\\triggers.bin", img.get(), sizeof(TrigImg))) return false;
        }

        {
            struct RemapImg {
                uint32_t magic{0x4D524D50U};
                uint32_t version{2U};
                uint32_t count{static_cast<uint32_t>(mask::core::kMaxRemapRules)};
                uint32_t reserved{0U};
                std::array<mask::core::RemapRuleConfig, mask::core::kMaxRemapRules> maps{};
            };
            auto img = std::make_unique<RemapImg>();
            auto& rm = img->maps[0];
            rm.inUse = true;
            rm.enabled = true;
            rm.suppressOriginal = true;
            rm.anyDevice = false;
            rm.deviceIdBytes[0] = 0xABU;
            wcscpy_s(rm.deviceLabel, L"Wooting 60HE");
            rm.layerIndex = 2U;
            rm.actionKind = static_cast<uint8_t>(mask::core::RemapLayerAction::RemapKey);
            rm.sourceVk = 'Q';
            rm.targetVk = 'E';
            wcscpy_s(rm.name, L"Legacy Remap");
            if (!writeBin(sDir1 + L"\\remaps.bin", img.get(), sizeof(RemapImg))) return false;
        }

        // Bank 1 (profiles_2.bin v3)
        {
            auto macros = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
            (*macros)[0].slotIndex = 0U;
            (*macros)[0].enabled = true;
            (*macros)[0].triggerVk = VK_F6;
            (*macros)[0].outputVk = VK_LBUTTON;
            (*macros)[0].mode = static_cast<uint8_t>(mask::core::MacroMode::RepeatNTimes);
            (*macros)[0].repeatCount = 25000U;
            (*macros)[0].reserved[0] = 1U;
            wcscpy_s((*macros)[0].name, L"Bank 2 Burst");

            const size_t profBytes = 8U + sizeof(*macros);
            auto buf = std::make_unique<uint8_t[]>(profBytes);
            const uint32_t hdr[2]{0x4D41534BU, 3U};
            std::memcpy(buf.get(), hdr, 8U);
            std::memcpy(buf.get() + 8U, macros->data(), sizeof(*macros));
            if (!writeBin(sDir1 + L"\\profiles_2.bin", buf.get(), profBytes)) return false;
        }

        RuleWorkspace ws{};
        if (!MigrateLegacyBinsToWorkspace(dir1, ws)) return false;

        // Verify .bin -> .bin.bak backup preservation
        if (GetFileAttributesW((sDir1 + L"\\profiles.bin").c_str()) != INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\profiles.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\sequences.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\triggers.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\remaps.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesW((sDir1 + L"\\profiles_2.bin.bak").c_str()) == INVALID_FILE_ATTRIBUTES) {
            return false;
        }

        if (ws.profiles.size() != 2U ||
            ws.profiles[0].rules.size() != 5U ||
            ws.profiles[1].rules.size() != 1U) {
            return false;
        }

        const auto& r0 = ws.profiles[0].rules[0];
        const auto& r1 = ws.profiles[0].rules[1];
        const auto& r2 = ws.profiles[0].rules[2];
        const auto& r3 = ws.profiles[0].rules[3];
        const auto& r4 = ws.profiles[0].rules[4];
        const auto& rBank2 = ws.profiles[1].rules[0];

        if (r0.actions.empty() || r0.actions[0].repeatOutput.downMs != 0.0 ||
            std::abs(r0.actions[0].repeatOutput.upMs - 0.01) > 1e-6 ||
            r0.settings.jitter.mode != JitterMode::Exact ||
            r0.settings.jitter.percent != 0U ||
            !r0.actions[0].repeatOutput.jitterOverride.has_value() ||
            r0.actions[0].repeatOutput.jitterOverride->percent != 12U ||
            r1.trigger.mode != TriggerMode::Socd || r1.trigger.secondaryCodes.size() != 1U ||
            !r2.HasUntrustedCommands() ||
            r3.conditions.nodes.empty() ||
            r3.conditions.nodes[0].screenRoi.matchMode != RoiMatchMode::ColorMatch ||
            r3.conditions.nodes[0].screenRoi.matchRule != mask::core::ColorTriggerMatchRule::ZoneAverage ||
            r4.settings.layerGateMask != (1U << 2U) ||
            ws.ResolveDeviceDisplayName(r4.settings.deviceId) != "Wooting 60HE" ||
            rBank2.actions.empty() || rBank2.actions[0].repeatOutput.repeats != 25000U) {
            return false;
        }

        // Case 2: .bak fallback recovery when primary profiles.bin is corrupt
        {
            auto macros = std::make_unique<std::array<mask::core::MacroConfig, mask::core::kMaxMacroSlots>>();
            (*macros)[0].triggerVk = VK_F8;
            (*macros)[0].outputVk = 'K';
            (*macros)[0].enabled = true;
            (*macros)[0].reserved[0] = 1U;
            wcscpy_s((*macros)[0].name, L"Recovered Bak");
            const size_t profBytes = 8U + sizeof(*macros);
            auto buf = std::make_unique<uint8_t[]>(profBytes);
            const uint32_t hdr[2]{0x4D41534BU, 2U};
            std::memcpy(buf.get(), hdr, 8U);
            std::memcpy(buf.get() + 8U, macros->data(), sizeof(*macros));
            if (!writeBin(sDir2 + L"\\profiles.bin.bak", buf.get(), profBytes)) return false;
            if (!writeBin(sDir2 + L"\\profiles.bin", "bad", 3U)) return false;

            RuleWorkspace recWs{};
            if (!MigrateLegacyBinsToWorkspace(dir2, recWs) ||
                recWs.profiles.empty() ||
                recWs.profiles[0].rules.empty() ||
                recWs.profiles[0].rules[0].name != "Recovered Bak") {
                return false;
            }
        }

        return true;
    } catch (...) {
        return false;
    }
}

} // namespace mask::profile_json_v3

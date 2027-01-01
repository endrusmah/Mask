#include "engine/rule_compiler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace mask::runtime {

namespace {

inline constexpr uint8_t kMaxLocalStack = 64U;

void SetVkBit256(std::array<uint64_t, 4>& mask, uint16_t vk) noexcept {
    const uint16_t b = static_cast<uint16_t>(vk & 0xFFU);
    if (b == 0U) {
        return;
    }
    mask[b >> 6U] |= (1ULL << (b & 63U));
}

void CopyAsciiCapped(char* dst, size_t dstCap, std::string_view src) noexcept {
    if (dst == nullptr || dstCap == 0U) {
        return;
    }
    const size_t n = (std::min)(dstCap - 1U, src.size());
    if (n > 0U) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

StringRef AppendStringToPool(std::vector<char>& pool, std::string_view text) {
    if (text.empty()) {
        return StringRef{0U, 0U};
    }
    const uint32_t offset = static_cast<uint32_t>(pool.size());
    const uint32_t len    = static_cast<uint32_t>(text.size());
    pool.insert(pool.end(), text.begin(), text.end());
    pool.push_back('\0');
    return StringRef{offset, len};
}

[[nodiscard]] std::string NormalizeTrimLowerAscii(std::string_view text) {
    size_t begin = 0U;
    size_t end   = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                           text[begin] == '\r' || text[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (text[end - 1U] == ' ' || text[end - 1U] == '\t' ||
                           text[end - 1U] == '\r' || text[end - 1U] == '\n')) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
        out.push_back(c);
    }
    return out;
}

[[nodiscard]] uint64_t MsToNsClamped(double ms) noexcept {
    if (!std::isfinite(ms) || ms <= 0.0) {
        return 0ULL;
    }
    const double ns = ms * 1'000'000.0;
    if (ns >= static_cast<double>((std::numeric_limits<uint64_t>::max)() / 2ULL)) {
        return (std::numeric_limits<uint64_t>::max)() / 2ULL;
    }
    return static_cast<uint64_t>(std::llround(ns));
}

[[nodiscard]] uint16_t AssignVarSlot(CompiledRuleSnapshot& snap, const std::string& name) {
    if (name.empty()) {
        return kInvalidSlot;
    }
    if (const auto it = snap.varNameToSlot.find(name); it != snap.varNameToSlot.end()) {
        return it->second;
    }
    if (snap.varNameToSlot.size() >= kMaxVarSlots) {
        return kInvalidSlot;
    }
    const uint16_t slot = static_cast<uint16_t>(snap.varNameToSlot.size());
    snap.varNameToSlot.emplace(name, slot);
    return slot;
}

[[nodiscard]] uint16_t AssignCooldownSlot(CompiledRuleSnapshot& snap, const std::string& name) {
    if (name.empty()) {
        return kInvalidSlot;
    }
    if (const auto it = snap.cooldownNameToSlot.find(name); it != snap.cooldownNameToSlot.end()) {
        return it->second;
    }
    if (snap.cooldownNameToSlot.size() >= kMaxCooldownSlots) {
        return kInvalidSlot;
    }
    const uint16_t slot = static_cast<uint16_t>(snap.cooldownNameToSlot.size());
    snap.cooldownNameToSlot.emplace(name, slot);
    return slot;
}

[[nodiscard]] uint32_t CompileSingleCondition(
    CompiledRuleSnapshot& snap,
    const mask::rules::ConditionNode& node,
    uint32_t ownerRuleIdx,
    uint16_t& nextAudioSensorSlot
) {
    CompiledCondition cc{};
    cc.kind   = node.kind;
    cc.invert = node.invert;
    cc.onFail = node.onFail;

    switch (node.kind) {
        case mask::rules::ConditionKind::ScreenRoi: {
            const auto& src = node.screenRoi;
            CompiledScreenRoi roi{};
            roi.roiIndex          = static_cast<uint32_t>(snap.screenRois.size());
            roi.ruleIndex         = ownerRuleIdx;
            roi.colorSpace        = src.colorSpace;
            roi.matchMode         = src.matchMode;
            roi.matchRule         = src.matchRule;
            roi.anchor            = src.anchor;
            roi.offsetX           = src.offsetX;
            roi.offsetY           = src.offsetY;
            roi.radiusPx          = (std::min<uint8_t>)(src.radiusPx, 16U);
            roi.monitorIndex      = (std::min<uint8_t>)(src.monitorIndex, 7U);
            roi.templateSize      = (src.templateSize == 32U) ? 32U : 16U;
            roi.persistenceFrames = (std::max<uint32_t>)(src.persistenceFrames, 1U);
            roi.reactionDelayUs   = MsToNsClamped(src.reactionDelayMs) / 1000ULL;
            roi.reactionJitterUs  = MsToNsClamped(src.reactionJitterMs) / 1000ULL;
            for (int c = 0; c < 3; ++c) {
                roi.targetColor[c] = std::isfinite(src.targetColor[c]) ? src.targetColor[c] : 0.0f;
                roi.tolerance[c]   = (std::isfinite(src.tolerance[c]) && src.tolerance[c] >= 0.0f)
                    ? src.tolerance[c] : 0.0f;
            }
            if (src.matchMode == mask::rules::RoiMatchMode::TemplateSad || !src.templatePixels.empty()) {
                if (roi.templateSize == 32U) {
                    Template32x32 t{};
                    const size_t n = (std::min)(src.templatePixels.size(), t.pixels.size());
                    if (n > 0U) {
                        std::memcpy(t.pixels.data(), src.templatePixels.data(), n);
                    }
                    roi.template32Index   = static_cast<uint32_t>(snap.templates32x32.size());
                    roi.templateByteCount = static_cast<uint32_t>(n);
                    snap.templates32x32.push_back(t);
                } else {
                    Template16x16 t{};
                    const size_t n = (std::min)(src.templatePixels.size(), t.pixels.size());
                    if (n > 0U) {
                        std::memcpy(t.pixels.data(), src.templatePixels.data(), n);
                    }
                    roi.template16Index   = static_cast<uint32_t>(snap.templates16x16.size());
                    roi.templateByteCount = static_cast<uint32_t>(n);
                    snap.templates16x16.push_back(t);
                }
            }
            cc.screenRoiIndex = roi.roiIndex;
            snap.screenRois.push_back(roi);
            break;
        }

        case mask::rules::ConditionKind::AudioPeak: {
            cc.audioBand          = node.audioPeak.band;
            cc.audioThresholdDb   = std::isfinite(node.audioPeak.thresholdDb)
                ? std::clamp(node.audioPeak.thresholdDb, -120.0f, 6.0f)
                : -20.0f;
            cc.audioPersistenceMs = node.audioPeak.persistenceMs;
            cc.audioSensorSlot    = nextAudioSensorSlot++;
            break;
        }

        case mask::rules::ConditionKind::StateCheck: {
            const auto& sc = node.stateCheck;
            cc.stateKind = sc.kind;
            cc.layerId   = (std::min<uint8_t>)(sc.layerId, mask::rules::kMaxLayerId);
            cc.vkCode    = (sc.vkCode != 0U) ? sc.vkCode : mask::rules::CodeStringToVk(sc.codeStr);
            cc.compareOp = sc.compareOp;
            cc.compareVal = std::isfinite(sc.compareVal) ? sc.compareVal : 0.0;
            cc.compareValIsExactInt = (cc.compareVal == std::trunc(cc.compareVal)) &&
                                      (cc.compareVal >= -9007199254740992.0) &&
                                      (cc.compareVal <= 9007199254740992.0);
            cc.compareValInt = static_cast<int64_t>(std::llround(cc.compareVal));
            if (sc.kind == mask::rules::StateCheckKind::KeyHeld && cc.vkCode != 0U) {
                SetVkBit256(snap.watchedVkMask, cc.vkCode);
            } else if (sc.kind == mask::rules::StateCheckKind::VarCompare) {
                cc.isBuiltinUnlocked = (sc.varName == "__unlocked");
                cc.varSlot           = AssignVarSlot(snap, sc.varName);
            } else if (sc.kind == mask::rules::StateCheckKind::CooldownReady) {
                cc.cooldownSlot = AssignCooldownSlot(snap, sc.varName);
            }
            break;
        }
    }

    const uint32_t condIdx = static_cast<uint32_t>(snap.conditions.size());
    snap.conditions.push_back(cc);
    return condIdx;
}

} // namespace

// =====================================================================================
//  CompiledRuleSnapshot Query Helpers
// =====================================================================================

std::string_view CompiledRuleSnapshot::GetString(StringRef ref) const noexcept {
    if (ref.length == 0U || ref.offset >= stringPool.size()) {
        return {};
    }
    const size_t avail = stringPool.size() - static_cast<size_t>(ref.offset);
    const size_t len   = (std::min<size_t>)(avail, static_cast<size_t>(ref.length));
    return std::string_view(stringPool.data() + ref.offset, len);
}

const CompiledRule* CompiledRuleSnapshot::GetRule(uint32_t ruleIdx) const noexcept {
    if (ruleIdx >= rules.size()) {
        return nullptr;
    }
    return &rules[ruleIdx];
}

const CompiledScreenRoi* CompiledRuleSnapshot::GetScreenRoi(size_t idx) const noexcept {
    if (idx >= screenRois.size()) {
        return nullptr;
    }
    return &screenRois[idx];
}

const uint8_t* CompiledRuleSnapshot::GetTemplate16x16Data(uint32_t templateIdx) const noexcept {
    if (templateIdx >= templates16x16.size()) {
        return nullptr;
    }
    return templates16x16[templateIdx].pixels.data();
}

const uint8_t* CompiledRuleSnapshot::GetTemplate32x32Data(uint32_t templateIdx) const noexcept {
    if (templateIdx >= templates32x32.size()) {
        return nullptr;
    }
    return templates32x32[templateIdx].pixels.data();
}

const CompiledRule* CompiledRuleSnapshot::FindBestRemapRule(
    uint16_t vk,
    uint32_t activeLayerMask,
    std::string_view deviceId,
    bool* outHasDeviceSpecific
) const noexcept {
    if (outHasDeviceSpecific != nullptr) {
        *outHasDeviceSpecific = false;
    }
    const uint16_t boundedVk = static_cast<uint16_t>(vk & 0xFFU);
    if (boundedVk == 0U || !IsVkRemapWatched(boundedVk)) {
        return nullptr;
    }

    const CompiledRule* best = nullptr;
    uint8_t bestLayerRank    = 0U;
    uint8_t bestPriority     = 0U;
    bool bestIsDevSpecific   = false;

    for (const uint32_t ruleIdx : RulesForKey(boundedVk)) {
        const auto& rule = rules[ruleIdx];
        if (!rule.enabled || rule.triggerVk != boundedVk) {
            continue;
        }
        if ((rule.layerGateMask & activeLayerMask) == 0U) {
            continue;
        }
        if (!rule.isPureKeyRemap && !rule.isPureBlockKey && !rule.suppressTrigger) {
            continue;
        }

        const bool devSpecific = !rule.anyDevice;
        if (devSpecific) {
            if (deviceId.empty() || GetString(rule.deviceIdRef) != deviceId) {
                continue;
            }
            if (outHasDeviceSpecific != nullptr) {
                *outHasDeviceSpecific = true;
            }
        }

        const uint8_t rank = rule.EffectiveLayerRank(activeLayerMask);
        const uint8_t prio = static_cast<uint8_t>(rule.priority);
        if (best == nullptr ||
            rank > bestLayerRank ||
            (rank == bestLayerRank && (devSpecific && !bestIsDevSpecific)) ||
            (rank == bestLayerRank && devSpecific == bestIsDevSpecific && prio > bestPriority)) {
            best              = &rule;
            bestLayerRank     = rank;
            bestPriority      = prio;
            bestIsDevSpecific = devSpecific;
        }
    }
    return best;
}

size_t CompiledRuleSnapshot::CollectRemapRulesForVk(
    uint16_t vk,
    uint32_t activeLayerMask,
    const CompiledRule** outRules,
    size_t maxOut
) const noexcept {
    if (outRules == nullptr || maxOut == 0U) {
        return 0U;
    }
    const uint16_t boundedVk = static_cast<uint16_t>(vk & 0xFFU);
    if (boundedVk == 0U) {
        return 0U;
    }
    size_t count = 0U;
    for (const uint32_t ruleIdx : RulesForKey(boundedVk)) {
        const auto& rule = rules[ruleIdx];
        if (!rule.enabled || rule.triggerVk != boundedVk) {
            continue;
        }
        if ((rule.layerGateMask & activeLayerMask) == 0U) {
            continue;
        }
        if (!rule.isPureKeyRemap && !rule.isPureBlockKey && !rule.suppressTrigger) {
            continue;
        }
        if (count < maxOut) {
            outRules[count++] = &rule;
        }
    }
    return count;
}

void CompiledRuleSnapshot::BuildLookup() {
    const auto bucketOf = [](uint16_t vk) noexcept { return (std::min<size_t>)(vk, kKeyBuckets - 1U); };

    keyRuleStart.fill(0U);
    keyRules.clear();
    polledRules.clear();
    tapDanceVkMask.fill(0ULL);
    hasTapDance        = false;
    readsForegroundApp = false;
    namesDevices       = false;

    for (auto& r : rules) {
        r.hasLiveCondition = false;
        for (uint32_t i = 0U; i < r.conditionCount && r.firstConditionIdx + i < conditions.size(); ++i) {
            const auto kind = conditions[r.firstConditionIdx + i].kind;
            r.hasLiveCondition |= kind == mask::rules::ConditionKind::ScreenRoi ||
                                  kind == mask::rules::ConditionKind::AudioPeak ||
                                  kind == mask::rules::ConditionKind::StateCheck;
        }
        readsForegroundApp |= !r.appOverrideExeRef.Empty();
        namesDevices       |= !r.anyDevice;

        const bool polled = r.triggerMode == mask::rules::TriggerMode::AlwaysActive ||
                            (r.hasLiveCondition && (r.triggerMode == mask::rules::TriggerMode::Hold ||
                                                    r.triggerMode == mask::rules::TriggerMode::Toggle));
        if (r.enabled && polled) polledRules.push_back(r.ruleIndex);
        if (r.enabled && r.triggerVk != 0U) ++keyRuleStart[bucketOf(r.triggerVk) + 1U];
    }
    for (size_t b = 0U; b < kKeyBuckets; ++b) {
        keyRuleStart[b + 1U] += keyRuleStart[b];
    }

    // Going through the rules in order keeps each key's rules in order too.
    keyRules.resize(keyRuleStart[kKeyBuckets]);
    auto next = keyRuleStart;
    for (const auto& r : rules) {
        if (r.enabled && r.triggerVk != 0U) keyRules[next[bucketOf(r.triggerVk)]++] = r.ruleIndex;
    }

    const auto markTapDance = [this](uint16_t vk) noexcept {
        tapDanceVkMask[(vk & 0xFFU) >> 6U] |= 1ULL << (vk & 63U);
        hasTapDance = true;
    };
    for (const auto& th : tapHolds) {
        markTapDance(th.vkCode);
    }
    for (const auto& mt : multiTaps) {
        if (mt.mode != mask::rules::TriggerMode::Tap) markTapDance(mt.vkCode);
    }
}

const LayerMouseCurve& CompiledRuleSnapshot::GetLayerMouseCurve(uint8_t layer) const noexcept {
    const uint8_t idx = (layer < kMaxSnapshotLayers) ? layer : uint8_t{0};
    return layerMouseCurves[idx];
}

const CompiledLayerGamepad& CompiledRuleSnapshot::GetLayerGamepadProfile(uint8_t layer) const noexcept {
    const uint8_t idx = (layer < kMaxSnapshotLayers) ? layer : uint8_t{0};
    return layerGamepadProfiles[idx];
}

uint16_t CompiledRuleSnapshot::FindVarSlot(std::string_view name) const noexcept {
    if (name.empty()) {
        return kInvalidSlot;
    }
    const auto it = varNameToSlot.find(std::string(name));
    return (it != varNameToSlot.end()) ? it->second : kInvalidSlot;
}

uint16_t CompiledRuleSnapshot::FindCooldownSlot(std::string_view name) const noexcept {
    if (name.empty()) {
        return kInvalidSlot;
    }
    const auto it = cooldownNameToSlot.find(std::string(name));
    return (it != cooldownNameToSlot.end()) ? it->second : kInvalidSlot;
}

void CompiledRuleSnapshot::ApplyMasksToSharedState(mask::core::EngineSharedState& state) const noexcept {
    for (size_t w = 0; w < 4U; ++w) {
        state.watchedVkBits[w].store(watchedVkMask[w], std::memory_order_release);
        state.suppressedVkBits[w].store(suppressedVkMask[w], std::memory_order_release);
    }
    const bool anyWatched = (watchedVkMask[0] | watchedVkMask[1] |
                             watchedVkMask[2] | watchedVkMask[3]) != 0ULL || !rules.empty();
    const bool anySupp    = (suppressedVkMask[0] | suppressedVkMask[1] |
                             suppressedVkMask[2] | suppressedVkMask[3]) != 0ULL;
    state.anyMacroEnabled.store(anyWatched, std::memory_order_release);
    state.anySuppressionActive.store(anySupp, std::memory_order_release);
    state.compiledSnapshotGen.store(generation, std::memory_order_release);
}

// =====================================================================================
//  CompiledSnapshotHolder
// =====================================================================================

void CompiledSnapshotHolder::PublishSnapshot(
    std::shared_ptr<const CompiledRuleSnapshot> snapshot,
    mask::core::EngineSharedState* sharedState
) noexcept {
    const uint64_t newGen = (snapshot != nullptr) ? snapshot->generation : 0ULL;
    std::vector<std::shared_ptr<const CompiledRuleSnapshot>> unused; // freed on return, outside the lock
    AcquireSRWLockExclusive(&lock_);
    if (currentSnapshot_ != nullptr && currentSnapshot_ != snapshot) {
        retired_.push_back(std::move(currentSnapshot_));
    }
    currentSnapshot_ = snapshot;
    for (size_t i = 0; i < retired_.size();) {
        // Nobody can take a new reference to a retired snapshot, so a count of one stays one.
        if (retired_[i].use_count() == 1) {
            unused.push_back(std::move(retired_[i]));
            retired_[i] = std::move(retired_.back());
            retired_.pop_back();
        } else {
            ++i;
        }
    }
    ReleaseSRWLockExclusive(&lock_);

    for (auto& w : roiMatchedBits_) {
        w.store(0ULL, std::memory_order_relaxed);
    }
    roiGen_.store(newGen, std::memory_order_release);
    publishedGen_.store(newGen, std::memory_order_release);

    if (sharedState != nullptr) {
        if (snapshot != nullptr) {
            snapshot->ApplyMasksToSharedState(*sharedState);
        } else {
            for (size_t w = 0; w < 4U; ++w) {
                sharedState->watchedVkBits[w].store(0ULL, std::memory_order_release);
                sharedState->suppressedVkBits[w].store(0ULL, std::memory_order_release);
            }
            sharedState->anyMacroEnabled.store(false, std::memory_order_release);
            sharedState->anySuppressionActive.store(false, std::memory_order_release);
            sharedState->compiledSnapshotGen.store(0ULL, std::memory_order_release);
        }
    }
}

std::shared_ptr<const CompiledRuleSnapshot> CompiledSnapshotHolder::AcquireSnapshot() const noexcept {
    AcquireSRWLockShared(&lock_);
    std::shared_ptr<const CompiledRuleSnapshot> copy = currentSnapshot_;
    ReleaseSRWLockShared(&lock_);
    return copy;
}

void CompiledSnapshotHolder::PublishScreenRoiStates(
    uint64_t snapshotGen,
    const uint64_t* matchedBits,
    size_t wordCount
) noexcept {
    if (snapshotGen == 0ULL || snapshotGen != publishedGen_.load(std::memory_order_acquire)) {
        return;
    }
    const size_t n = (std::min<size_t>)(wordCount, roiMatchedBits_.size());
    for (size_t w = 0U; w < n; ++w) {
        roiMatchedBits_[w].store(matchedBits ? matchedBits[w] : 0ULL, std::memory_order_release);
    }
    for (size_t w = n; w < roiMatchedBits_.size(); ++w) {
        roiMatchedBits_[w].store(0ULL, std::memory_order_release);
    }
    roiGen_.store(snapshotGen, std::memory_order_release);
}

void CompiledSnapshotHolder::SetScreenRoiMatched(
    uint64_t snapshotGen,
    uint32_t roiIndex,
    bool matched
) noexcept {
    if (snapshotGen == 0ULL ||
        snapshotGen != publishedGen_.load(std::memory_order_acquire) ||
        roiIndex >= kMaxScreenRoiSensors) {
        return;
    }
    if (roiGen_.load(std::memory_order_acquire) != snapshotGen) {
        for (auto& w : roiMatchedBits_) {
            w.store(0ULL, std::memory_order_relaxed);
        }
        roiGen_.store(snapshotGen, std::memory_order_release);
    }
    const size_t wordIdx = roiIndex >> 6U;
    const uint64_t bit   = 1ULL << (roiIndex & 63U);
    if (matched) {
        roiMatchedBits_[wordIdx].fetch_or(bit, std::memory_order_acq_rel);
    } else {
        roiMatchedBits_[wordIdx].fetch_and(~bit, std::memory_order_acq_rel);
    }
}

bool CompiledSnapshotHolder::IsScreenRoiMatched(uint64_t snapshotGen, uint32_t roiIndex) const noexcept {
    if (snapshotGen == 0ULL ||
        roiIndex >= kMaxScreenRoiSensors ||
        roiGen_.load(std::memory_order_acquire) != snapshotGen) {
        return false;
    }
    const size_t wordIdx = roiIndex >> 6U;
    const uint64_t bits  = roiMatchedBits_[wordIdx].load(std::memory_order_acquire);
    return ((bits >> (roiIndex & 63U)) & 1ULL) != 0ULL;
}

void CompiledSnapshotHolder::ClearScreenRoiStates() noexcept {
    for (auto& w : roiMatchedBits_) {
        w.store(0ULL, std::memory_order_release);
    }
}

// =====================================================================================
//  RuleCompiler
// =====================================================================================

std::shared_ptr<const CompiledRuleSnapshot> RuleCompiler::Compile(
    const mask::rules::RuleProfile& effectiveProfile,
    uint64_t generation
) {
    static std::atomic<uint64_t> s_autoGen{1ULL};
    auto snap = std::make_shared<CompiledRuleSnapshot>();
    snap->generation = (generation != 0ULL)
        ? generation
        : s_autoGen.fetch_add(1ULL, std::memory_order_relaxed);

    CopyAsciiCapped(snap->profileId, sizeof(snap->profileId), effectiveProfile.profileId);
    CopyAsciiCapped(snap->profileName, sizeof(snap->profileName), effectiveProfile.name);

    snap->layerColorsRgb.fill(0x38BDF8U);
    snap->definedLayerMask = 1U;
    for (const auto& layer : effectiveProfile.layers) {
        if (layer.id >= kMaxSnapshotLayers) {
            continue;
        }
        snap->definedLayerMask |= (1U << layer.id);
        snap->layerColorsRgb[layer.id] = layer.colorRgb;

        auto& mc = snap->layerMouseCurves[layer.id];
        mc.enabled        = layer.mouseCurve.enabled;
        mc.sensMultiplier = std::isfinite(layer.mouseCurve.sensMultiplier)
            ? std::clamp(layer.mouseCurve.sensMultiplier, 0.05f, 20.0f) : 1.0f;
        mc.accelStrength  = std::isfinite(layer.mouseCurve.accelStrength)
            ? std::clamp(layer.mouseCurve.accelStrength, 0.0f, 10.0f) : 0.0f;
        mc.xScale = std::isfinite(layer.mouseCurve.xScale) ? layer.mouseCurve.xScale : 1.0f;
        mc.yScale = std::isfinite(layer.mouseCurve.yScale) ? layer.mouseCurve.yScale : 1.0f;

        auto& gp = snap->layerGamepadProfiles[layer.id];
        gp.enabled              = layer.gamepadProfile.enabled;
        gp.stickToWasd          = layer.gamepadProfile.stickToWasd;
        gp.outerSprintThreshold = layer.gamepadProfile.outerSprintThreshold;
        gp.stickToMouse         = layer.gamepadProfile.stickToMouse;
        gp.gyroToMouse          = layer.gamepadProfile.gyroToMouse;
        gp.innerDeadzone        = layer.gamepadProfile.innerDeadzone;
        gp.outerDeadzone        = layer.gamepadProfile.outerDeadzone;
        gp.responseGamma        = layer.gamepadProfile.responseGamma;
        gp.dualStageTrigger     = layer.gamepadProfile.dualStageTrigger;
        gp.kbmToGamepad         = layer.gamepadProfile.kbmToGamepad;
    }

    uint16_t nextAudioSensorSlot = 0U;
    snap->rules.reserve(effectiveProfile.rules.size());

    for (size_t srcIdx = 0U; srcIdx < effectiveProfile.rules.size(); ++srcIdx) {
        const auto& src = effectiveProfile.rules[srcIdx];
        if (!src.enabled) {
            continue;
        }

        const uint32_t compiledIdx = static_cast<uint32_t>(snap->rules.size());
        CompiledRule cr{};
        cr.ruleIndex        = compiledIdx;
        cr.sourceRuleIndex  = static_cast<uint32_t>(srcIdx);
        cr.idRef            = AppendStringToPool(snap->stringPool, src.id);
        cr.nameRef          = AppendStringToPool(snap->stringPool, src.name);
        cr.deviceIdRef      = AppendStringToPool(snap->stringPool, src.settings.deviceId);
        cr.appOverrideExeRef = AppendStringToPool(snap->stringPool, NormalizeTrimLowerAscii(src.settings.appOverrideExe));
        cr.anyDevice        = src.settings.deviceId.empty() || src.settings.deviceId == "any";
        cr.enabled          = true;
        cr.category         = src.EffectiveCategory();
        cr.priority         = src.settings.priority;
        cr.concurrency      = src.settings.concurrency;
        cr.maxParallelInstances = std::clamp<uint8_t>(src.settings.maxParallelInstances, uint8_t{1}, uint8_t{8});
        cr.suppressTrigger  = src.settings.suppressTrigger;
        cr.exclusiveMouseLock = src.settings.exclusiveMouseLock;
        cr.releaseToAbort   = src.settings.releaseToAbort;
        cr.feedback         = src.settings.feedback;
        cr.cooldownNs       = static_cast<uint64_t>(src.settings.cooldownMs) * 1'000'000ULL;
        cr.layerGateMask    = (src.settings.layerGateMask != 0U) ? src.settings.layerGateMask : 0xFFFFFFFFU;
        cr.speedScale       = std::isfinite(src.settings.speedScale)
            ? std::clamp(src.settings.speedScale, 0.25f, 4.0f) : 1.0f;
        // Timing jitter is strictly node-local; chain-level jitter is forced Exact/0.
        cr.jitterMode       = mask::rules::JitterMode::Exact;
        cr.jitterPct        = 0U;
        cr.telemetrySlot    = src.trigger.telemetrySlot;
        cr.flowGroupId      = src.settings.flowGroupId;

        // Trigger
        cr.triggerType     = src.trigger.type;
        cr.triggerMode     = src.trigger.mode;
        if (src.trigger.type == mask::rules::TriggerType::AlwaysActive) {
            cr.triggerMode = mask::rules::TriggerMode::AlwaysActive;
        }
        if (src.trigger.mode == mask::rules::TriggerMode::AlwaysActive) {
            cr.triggerType = mask::rules::TriggerType::AlwaysActive;
        }
        cr.triggerVk       = (src.trigger.vkCode != 0U)
            ? src.trigger.vkCode
            : mask::rules::CodeStringToVk(src.trigger.codeStr);
        cr.holdThresholdMs = src.trigger.holdThresholdMs;
        cr.tappingTermMs   = (src.trigger.tappingTermMs > 0U) ? src.trigger.tappingTermMs : 200U;
        cr.chordWindowMs   = (src.trigger.chordWindowMs > 0U) ? src.trigger.chordWindowMs : 25U;
        cr.debounceMs      = src.trigger.debounceMs;
        cr.permissiveHold  = src.trigger.permissiveHold;
        cr.holdOnOtherKey  = src.trigger.holdOnOtherKey;
        cr.socdMode        = src.trigger.socdMode;

        if (cr.triggerVk != 0U) {
            SetVkBit256(snap->watchedVkMask, cr.triggerVk);
            if (cr.suppressTrigger) {
                SetVkBit256(snap->suppressedVkMask, cr.triggerVk);
            }
        }
        for (const auto& sc : src.trigger.secondaryCodes) {
            const uint16_t svk = (sc.vkCode != 0U) ? sc.vkCode : mask::rules::CodeStringToVk(sc.codeStr);
            if (svk != 0U) {
                SetVkBit256(snap->watchedVkMask, svk);
                if (cr.suppressTrigger &&
                    (cr.triggerMode == mask::rules::TriggerMode::Chord ||
                     cr.triggerMode == mask::rules::TriggerMode::Socd)) {
                    SetVkBit256(snap->suppressedVkMask, svk);
                }
            }
        }

        // Top-level ConditionGroup (up to 4)
        cr.conditionOp       = src.conditions.op;
        cr.firstConditionIdx = static_cast<uint32_t>(snap->conditions.size());
        const size_t condCnt = (std::min)(src.conditions.nodes.size(), mask::rules::kMaxConditionNodesPerGroup);
        for (size_t ci = 0U; ci < condCnt; ++ci) {
            (void)CompileSingleCondition(*snap, src.conditions.nodes[ci], compiledIdx, nextAudioSensorSlot);
        }
        cr.conditionCount = static_cast<uint32_t>(condCnt);

        // Actions
        cr.firstActionIdx = static_cast<uint32_t>(snap->actions.size());
        uint32_t loopStack[kMaxLocalStack]{};
        size_t   loopSp = 0U;
        uint32_t ifStack[kMaxLocalStack]{};
        size_t   ifSp   = 0U;

        for (const auto& an : src.actions) {
            const uint32_t actIdx = static_cast<uint32_t>(snap->actions.size());
            CompiledAction ca{};
            ca.kind = an.kind;
            ca.telemetrySlot = an.telemetrySlot;

            auto resolveJitter = [&](const std::optional<mask::rules::JitterConfig>& ov) noexcept {
                if (ov.has_value()) {
                    ca.hasJitterOverride   = true;
                    ca.effectiveJitterMode = (static_cast<uint8_t>(ov->mode) <= static_cast<uint8_t>(mask::rules::JitterMode::Gaussian))
                        ? static_cast<uint8_t>(ov->mode)
                        : static_cast<uint8_t>(mask::rules::JitterMode::Exact);
                    ca.effectiveJitterPct  = (std::min<uint8_t>)(ov->percent, uint8_t{50});
                } else {
                    ca.hasJitterOverride   = false;
                    ca.effectiveJitterMode = static_cast<uint8_t>(mask::rules::JitterMode::Exact);
                    ca.effectiveJitterPct  = 0U;
                }
            };

            switch (an.kind) {
                case mask::rules::ActionNodeKind::KeyAction: {
                    const auto& ka = an.keyAction;
                    ca.subMode = static_cast<uint8_t>(ka.mode);
                    ca.vkCode  = (ka.vkCode != 0U) ? ka.vkCode : mask::rules::CodeStringToVk(ka.codeStr);
                    ca.downNs  = MsToNsClamped(ka.downMs);
                    ca.upNs    = MsToNsClamped(ka.upMs);
                    ca.send    = ka.send;
                    resolveJitter(ka.jitterOverride);
                    if (ka.mode == mask::rules::KeyActionMode::HoldWhileHeld) {
                        cr.hasHoldWhileHeldAction = true;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::RepeatOutput: {
                    const auto& ro = an.repeatOutput;
                    ca.subMode     = static_cast<uint8_t>(ro.timingMode);
                    ca.vkCode      = (ro.vkCode != 0U) ? ro.vkCode : mask::rules::CodeStringToVk(ro.codeStr);
                    ca.downNs      = MsToNsClamped(ro.EffectiveDownMs());
                    ca.upNs        = MsToNsClamped(ro.EffectiveUpMs());
                    ca.repeatCount = ro.repeats;
                    ca.deltaX      = ro.mouseDeltaX;
                    ca.deltaY      = ro.mouseDeltaY;
                    resolveJitter(ro.jitterOverride);
                    break;
                }

                case mask::rules::ActionNodeKind::PointerDelta: {
                    const auto& pd = an.pointerDelta;
                    ca.subMode       = static_cast<uint8_t>(pd.mode);
                    ca.durationNs    = MsToNsClamped(pd.durationMs);
                    ca.smoothing     = std::isfinite(pd.smoothing) ? std::clamp(pd.smoothing, 0.0f, 1.0f) : 0.5f;
                    ca.variancePx[0] = (std::isfinite(pd.variancePx[0]) && pd.variancePx[0] >= 0.0f) ? pd.variancePx[0] : 0.0f;
                    ca.variancePx[1] = (std::isfinite(pd.variancePx[1]) && pd.variancePx[1] >= 0.0f) ? pd.variancePx[1] : 0.0f;
                    ca.deltaX        = pd.absX;
                    ca.deltaY        = pd.absY;
                    ca.auxParamA     = pd.scrollWheel;
                    ca.auxParamB     = pd.scrollPan;
                    ca.curvePointStart = static_cast<uint32_t>(snap->curvePoints.size());
                    for (const auto& pt : pd.curve) {
                        snap->curvePoints.push_back(mask::rules::Point2f{
                            std::isfinite(pt.x) ? pt.x : 0.0f,
                            std::isfinite(pt.y) ? pt.y : 0.0f
                        });
                    }
                    ca.curvePointCount = static_cast<uint32_t>(snap->curvePoints.size()) - ca.curvePointStart;
                    break;
                }

                case mask::rules::ActionNodeKind::Wait: {
                    const auto& w = an.wait;
                    ca.durationNs = MsToNsClamped(w.waitMs);
                    ca.flagA      = w.waitUntilCondition;
                    ca.auxParamA  = static_cast<int32_t>(
                        (std::min<uint32_t>)(w.timeoutMs, static_cast<uint32_t>((std::numeric_limits<int32_t>::max)())));
                    resolveJitter(w.jitterOverride);
                    if (w.waitUntilCondition) {
                        ca.conditionIndex = CompileSingleCondition(*snap, w.condition, compiledIdx, nextAudioSensorSlot);
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::LoopStart: {
                    const auto& ls = an.loopStart;
                    ca.repeatCount = ls.count;
                    ca.flagA       = ls.whileHeld;
                    ca.flagB       = ls.hasWhileCondition;
                    if (ls.hasWhileCondition) {
                        ca.conditionIndex = CompileSingleCondition(*snap, ls.whileCondition, compiledIdx, nextAudioSensorSlot);
                    }
                    if (loopSp < kMaxLocalStack) {
                        loopStack[loopSp++] = actIdx;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::LoopEnd: {
                    if (loopSp > 0U) {
                        const uint32_t startIdx = loopStack[--loopSp];
                        snap->actions[startIdx].jumpTargetA = actIdx;
                        ca.jumpTargetA = startIdx;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::IfCheck: {
                    ca.conditionIndex = CompileSingleCondition(*snap, an.ifCheck.condition, compiledIdx, nextAudioSensorSlot);
                    if (ifSp < kMaxLocalStack) {
                        ifStack[ifSp++] = actIdx;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::ElseBranch: {
                    if (ifSp > 0U) {
                        const uint32_t topIf = ifStack[ifSp - 1U];
                        if (snap->actions[topIf].jumpTargetA == kInvalidIndex) {
                            snap->actions[topIf].jumpTargetA = actIdx;
                        }
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::EndIf: {
                    if (ifSp > 0U) {
                        const uint32_t topIf = ifStack[--ifSp];
                        if (snap->actions[topIf].jumpTargetA == kInvalidIndex) {
                            snap->actions[topIf].jumpTargetA = actIdx;
                        } else {
                            const uint32_t elseIdx = snap->actions[topIf].jumpTargetA;
                            snap->actions[elseIdx].jumpTargetA = actIdx;
                        }
                        snap->actions[topIf].jumpTargetB = actIdx;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::LayerAction: {
                    ca.subMode     = static_cast<uint8_t>(an.layerAction.mode);
                    ca.targetLayer = (std::min<uint8_t>)(an.layerAction.targetLayer, mask::rules::kMaxLayerId);
                    if (an.layerAction.mode == mask::rules::LayerActionMode::Momentary) {
                        cr.hasMomentaryLayerAction = true;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::SetVar: {
                    ca.subMode              = static_cast<uint8_t>(an.setVar.op);
                    ca.isBuiltinUnlockedVar = (an.setVar.name == "__unlocked");
                    ca.varSlot              = AssignVarSlot(*snap, an.setVar.name);
                    const double v = std::isfinite(an.setVar.value) ? an.setVar.value : 0.0;
                    ca.varValueInt          = static_cast<int64_t>(std::llround(v));
                    break;
                }

                case mask::rules::ActionNodeKind::StartCooldown: {
                    ca.cooldownSlot = AssignCooldownSlot(*snap, an.startCooldown.name);
                    ca.durationNs   = static_cast<uint64_t>(an.startCooldown.durationMs) * 1'000'000ULL;
                    break;
                }

                case mask::rules::ActionNodeKind::GamepadOutput: {
                    const auto& gp = an.gamepadOutput;
                    ca.subMode    = static_cast<uint8_t>(gp.target);
                    ca.auxParamA  = static_cast<int32_t>(gp.buttonMask);
                    ca.floatVal   = std::isfinite(gp.value) ? gp.value : 0.0f;
                    ca.flagA      = gp.isHold;
                    ca.durationNs = MsToNsClamped(gp.durationMs);
                    if (gp.isHold) {
                        cr.hasHeldGamepadAction = true;
                    }
                    break;
                }

                case mask::rules::ActionNodeKind::RadialMenu: {
                    CompiledRadialMenu rm{};
                    rm.ruleIndex  = compiledIdx;
                    rm.sliceStart = static_cast<uint32_t>(snap->radialSlices.size());
                    for (const auto& sl : an.radialMenu.slices) {
                        CompiledRadialSlice cs{};
                        CopyAsciiCapped(cs.label, sizeof(cs.label), sl.label);
                        CopyAsciiCapped(cs.iconHint, sizeof(cs.iconHint), sl.iconHint);
                        cs.colorRgb = sl.colorRgb;
                        CopyAsciiCapped(cs.actionKind, sizeof(cs.actionKind), sl.actionKind);
                        CopyAsciiCapped(cs.targetId, sizeof(cs.targetId), sl.targetId);
                        snap->radialSlices.push_back(cs);
                    }
                    rm.sliceCount = static_cast<uint32_t>(snap->radialSlices.size()) - rm.sliceStart;
                    ca.radialMenuIndex = static_cast<uint32_t>(snap->radialMenus.size());
                    snap->radialMenus.push_back(rm);
                    break;
                }

                case mask::rules::ActionNodeKind::WarpToMonitor: {
                    ca.auxParamA = std::clamp<int32_t>(an.warpToMonitor.monitorIdx, 0, 7);
                    break;
                }

                case mask::rules::ActionNodeKind::SwitchProfile: {
                    ca.profileIdRef = AppendStringToPool(snap->stringPool, an.switchProfile.profileId);
                    break;
                }

                case mask::rules::ActionNodeKind::LaunchProgram:
                case mask::rules::ActionNodeKind::RunCommand: {
                    CompiledCommand cmd{};
                    cmd.ruleIndex       = compiledIdx;
                    cmd.actionIndex     = actIdx;
                    cmd.isShellCommand  = (an.kind == mask::rules::ActionNodeKind::RunCommand);
                    cmd.untrustedImport = an.command.untrustedImport;
                    cmd.commandTextRef  = AppendStringToPool(snap->stringPool, an.command.commandText);
                    ca.flagA            = an.command.untrustedImport;
                    ca.commandIndex     = static_cast<uint32_t>(snap->commands.size());
                    snap->commands.push_back(cmd);
                    break;
                }

                case mask::rules::ActionNodeKind::StopFlow: {
                    ca.subMode = (std::min<uint8_t>)(static_cast<uint8_t>(an.stopFlow.scope),
                                                     static_cast<uint8_t>(mask::rules::StopScope::AllFlows));
                    break;
                }
            }

            snap->actions.push_back(ca);
        }

        const uint32_t endOfRuleActions = static_cast<uint32_t>(snap->actions.size());
        cr.actionCount = endOfRuleActions - cr.firstActionIdx;

        // Close any unbalanced LoopStart / IfCheck safely to end of rule actions
        while (loopSp > 0U) {
            const uint32_t startIdx = loopStack[--loopSp];
            snap->actions[startIdx].jumpTargetA = endOfRuleActions;
        }
        while (ifSp > 0U) {
            const uint32_t topIf = ifStack[--ifSp];
            if (snap->actions[topIf].jumpTargetA == kInvalidIndex) {
                snap->actions[topIf].jumpTargetA = endOfRuleActions;
            } else {
                snap->actions[snap->actions[topIf].jumpTargetA].jumpTargetA = endOfRuleActions;
            }
            snap->actions[topIf].jumpTargetB = endOfRuleActions;
        }

        // Remap query helpers
        if (cr.triggerVk != 0U &&
            (cr.category == mask::rules::CategoryHint::Remap || cr.suppressTrigger)) {
            SetVkBit256(snap->remapWatchedVkMask, cr.triggerVk);
        }
        if (cr.actionCount == 0U && cr.suppressTrigger) {
            cr.isPureBlockKey = true;
        } else if (cr.actionCount == 1U) {
            const auto& a0 = snap->actions[cr.firstActionIdx];
            if (a0.kind == mask::rules::ActionNodeKind::KeyAction &&
                a0.subMode == static_cast<uint8_t>(mask::rules::KeyActionMode::Tap) &&
                a0.vkCode != 0U &&
                a0.upNs == 0ULL &&
                !a0.hasJitterOverride &&
                cr.feedback == mask::rules::FeedbackMode::None &&
                !cr.exclusiveMouseLock &&
                !cr.releaseToAbort) {
                cr.isAtomicSingleTap = true;
                cr.atomicTapVk       = a0.vkCode;
                cr.atomicTapSend     = a0.send;
                cr.atomicTapDownNs   = static_cast<uint64_t>(
                    std::llround(static_cast<double>(a0.downNs) / static_cast<double>(cr.speedScale)));
            }
            if (a0.kind == mask::rules::ActionNodeKind::KeyAction &&
                a0.subMode == static_cast<uint8_t>(mask::rules::KeyActionMode::HoldWhileHeld)) {
                cr.isPureKeyRemap       = true;
                cr.remapPrimaryTargetVk = a0.vkCode;
                cr.remapSend            = a0.send;
            }
        }

        // QMK / Kanata Trigger Primitives
        switch (cr.triggerMode) {
            case mask::rules::TriggerMode::TapHold: {
                if (cr.triggerVk != 0U) {
                    CompiledTapHold th{};
                    th.ruleIndex       = compiledIdx;
                    th.vkCode          = cr.triggerVk;
                    th.tappingTermMs   = cr.tappingTermMs;
                    th.permissiveHold  = cr.permissiveHold;
                    th.holdOnOtherKey  = cr.holdOnOtherKey;
                    th.suppressTrigger = cr.suppressTrigger;
                    th.layerGateMask   = cr.layerGateMask;
                    th.priority        = static_cast<uint8_t>(cr.priority);
                    snap->tapHolds.push_back(th);
                }
                break;
            }

            case mask::rules::TriggerMode::Tap:
            case mask::rules::TriggerMode::DoubleTap:
            case mask::rules::TriggerMode::TripleTap:
            case mask::rules::TriggerMode::TapThenHold: {
                if (cr.triggerVk != 0U) {
                    CompiledMultiTap mt{};
                    mt.ruleIndex       = compiledIdx;
                    mt.vkCode          = cr.triggerVk;
                    mt.mode            = cr.triggerMode;
                    mt.tappingTermMs   = cr.tappingTermMs;
                    mt.suppressTrigger = cr.suppressTrigger;
                    mt.layerGateMask   = cr.layerGateMask;
                    mt.priority        = static_cast<uint8_t>(cr.priority);
                    snap->multiTaps.push_back(mt);
                }
                break;
            }

            case mask::rules::TriggerMode::Chord: {
                const uint32_t start = static_cast<uint32_t>(snap->chordTriggerVks.size());
                if (cr.triggerVk != 0U) {
                    snap->chordTriggerVks.push_back(cr.triggerVk);
                }
                for (const auto& sc : src.trigger.secondaryCodes) {
                    const uint16_t svk = (sc.vkCode != 0U) ? sc.vkCode : mask::rules::CodeStringToVk(sc.codeStr);
                    if (svk == 0U) {
                        continue;
                    }
                    bool dup = false;
                    for (uint32_t i = start; i < snap->chordTriggerVks.size(); ++i) {
                        if (snap->chordTriggerVks[i] == svk) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        snap->chordTriggerVks.push_back(svk);
                    }
                }
                const uint32_t cnt = static_cast<uint32_t>(snap->chordTriggerVks.size()) - start;
                if (cnt >= 2U) {
                    CompiledChord ch{};
                    ch.ruleIndex       = compiledIdx;
                    ch.keyStartIdx     = start;
                    ch.keyCount        = cnt;
                    ch.chordWindowMs   = cr.chordWindowMs;
                    ch.suppressTrigger = cr.suppressTrigger;
                    ch.layerGateMask   = cr.layerGateMask;
                    ch.priority        = static_cast<uint8_t>(cr.priority);
                    snap->chords.push_back(ch);
                } else {
                    snap->chordTriggerVks.resize(start);
                }
                break;
            }

            case mask::rules::TriggerMode::Socd: {
                uint16_t oppVk = 0U;
                for (const auto& sc : src.trigger.secondaryCodes) {
                    const uint16_t svk = (sc.vkCode != 0U) ? sc.vkCode : mask::rules::CodeStringToVk(sc.codeStr);
                    if (svk != 0U && svk != cr.triggerVk) {
                        oppVk = svk;
                        break;
                    }
                }
                if (cr.triggerVk != 0U && oppVk != 0U) {
                    CompiledSocdPair sp{};
                    sp.ruleIndex       = compiledIdx;
                    sp.primaryVk       = cr.triggerVk;
                    sp.opposingVk      = oppVk;
                    sp.socdMode        = cr.socdMode;
                    sp.suppressTrigger = cr.suppressTrigger;
                    sp.layerGateMask   = cr.layerGateMask;
                    sp.priority        = static_cast<uint8_t>(cr.priority);
                    snap->socdPairs.push_back(sp);
                }
                break;
            }

            default:
                break;
        }

        snap->rules.push_back(cr);
    }

    // Link TapHold entries to matching Tap companion rules on the same VK (if present)
    for (auto& th : snap->tapHolds) {
        uint8_t bestPrio = 0U;
        for (const auto& mt : snap->multiTaps) {
            if (mt.mode == mask::rules::TriggerMode::Tap &&
                mt.vkCode == th.vkCode &&
                (mt.layerGateMask & th.layerGateMask) != 0U) {
                if (th.companionTapRuleIndex == kInvalidIndex || mt.priority >= bestPrio) {
                    th.companionTapRuleIndex = mt.ruleIndex;
                    bestPrio                 = mt.priority;
                }
            }
        }
    }

    snap->BuildLookup();
    return snap;
}

std::shared_ptr<const CompiledRuleSnapshot> RuleCompiler::CompileWorkspace(
    const mask::rules::RuleWorkspace& workspace,
    uint64_t generation
) {
    const mask::rules::RuleProfile effective = workspace.ResolveEffectiveProfile(workspace.activeProfileIdx);
    return Compile(effective, generation);
}

} // namespace mask::runtime

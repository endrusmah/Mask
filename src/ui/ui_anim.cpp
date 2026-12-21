#include "ui/ui_anim.hpp"

#include <algorithm>
#include <cmath>

namespace mask::ui {

namespace {

constexpr float kDefaultHoverStiff   = 440.0f;
constexpr float kDefaultHoverDamp    = 31.0f;
constexpr float kDefaultToggleStiff  = 440.0f;
constexpr float kDefaultToggleDamp   = 30.0f;
constexpr float kDefaultExpandStiff  = 360.0f;
constexpr float kDefaultExpandDamp   = 28.0f;
constexpr float kDefaultModalStiff   = 380.0f;
constexpr float kDefaultModalDamp    = 29.0f;

// Critically damped 3x natural frequency speedup: omega' = 3*omega => k' = 9*k, c' = 2*sqrt(k')
void ComputeSpringParams(bool reduced, float baseStiff, float baseDamp,
                         float& outStiff, float& outDamp) noexcept {
    if (reduced) {
        outStiff = baseStiff * 9.0f;
        outDamp  = 2.0f * std::sqrt(outStiff);
    } else {
        outStiff = baseStiff;
        outDamp  = baseDamp;
    }
}

} // namespace

bool SpringValue::Step(float dt, float stiffness, float damping) noexcept {
    if (std::fabs(value - target) <= kAnimRestEpsilon && std::fabs(velocity) <= kAnimRestEpsilon) {
        value = target;
        velocity = 0.0f;
        return false;
    }
    dt = std::clamp(dt, 0.0f, kAnimMaxDtSec);
    if (dt <= 0.0f) {
        return true;
    }

    // Sub-step at <= 4ms so even 9x reduced-motion springs stay unconditionally stable across hitches.
    constexpr float kMaxSubDt = 0.004f;
    float remaining = dt;
    while (remaining > 0.0f) {
        const float step = std::min(remaining, kMaxSubDt);
        const float accel = -stiffness * (value - target) - damping * velocity;
        velocity += accel * step;
        value += velocity * step;
        remaining -= step;
    }

    if (std::fabs(value - target) <= kAnimRestEpsilon && std::fabs(velocity) <= kAnimRestEpsilon) {
        value = target;
        velocity = 0.0f;
        return false;
    }
    return true;
}

bool SmoothValue::Step(float dt, float speed) noexcept {
    if (std::fabs(value - target) <= kAnimRestEpsilon) {
        value = target;
        return false;
    }
    dt = std::clamp(dt, 0.0f, kAnimMaxDtSec);
    if (dt <= 0.0f) {
        return true;
    }

    const float alpha = 1.0f - std::exp(-speed * dt);
    value += (target - value) * alpha;

    if (std::fabs(value - target) <= kAnimRestEpsilon) {
        value = target;
        return false;
    }
    return true;
}

UiAnimator::UiAnimator() noexcept {
    entities_.reserve(64U);
    entityIndex_.reserve(64U);
    for (auto& s : sectionExpand) {
        s.Snap(0.0f);
    }
    for (auto& s : radialSliceGlow) {
        s.Snap(0.0f);
    }
    for (auto& l : layerHighlights) {
        l.Snap(0.0f);
    }
    layerHighlights[0].Snap(1.0f);
}

double UiAnimator::NowSeconds() noexcept {
    static const double kInvFreq = []() noexcept -> double {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return (freq.QuadPart > 0) ? (1.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) * kInvFreq;
}

bool UiAnimator::IsReducedOrLowPower() const noexcept {
    return reducedMotion_ || (quality != static_cast<uint8_t>(mask::settings::AnimationQuality::Full));
}

bool UiAnimator::IsAmbientRunning(bool windowFocused, bool windowActive) const noexcept {
    return ambientEnabled_ &&
           !reducedMotion_ &&
           (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Full)) &&
           windowFocused &&
           windowActive;
}

void UiAnimator::SetQuality(uint8_t q) noexcept {
    quality = (q <= static_cast<uint8_t>(mask::settings::AnimationQuality::Off))
        ? q
        : static_cast<uint8_t>(mask::settings::AnimationQuality::Full);
    if (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        SnapAll();
    } else if (IsReducedOrLowPower()) {
        pressScale.Snap(1.0f);
        pressedAction = 0;
        pointerDown = false;
        cursorInside.Snap(0.0f);
        cursorX.Snap(cursorX.target);
        cursorY.Snap(cursorY.target);
        for (auto& rp : clickRipples) {
            rp.active = false;
            rp.progress = 1.0f;
        }
    }
}

void UiAnimator::SetReducedMotion(bool reduced) noexcept {
    if (reducedMotion_ == reduced) {
        return;
    }
    reducedMotion_ = reduced;
    if (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        SnapAll();
        return;
    }
    if (reducedMotion_) {
        pressScale.Snap(1.0f);
        pressedAction = 0;
        pointerDown = false;
        cursorInside.Snap(0.0f);
        cursorX.Snap(cursorX.target);
        cursorY.Snap(cursorY.target);
        for (auto& rp : clickRipples) {
            rp.active = false;
            rp.progress = 1.0f;
        }
    }
}

void UiAnimator::SetAmbientEnabled(bool enabled) noexcept {
    ambientEnabled_ = enabled;
}

void UiAnimator::TriggerAppOpen() noexcept {
    if (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        appOpen.Snap(1.0f);
        return;
    }
    appOpen.Snap(0.0f);
    appOpen.SetTarget(1.0f);
    animating_ = true;
}

float UiAnimator::AppOpenOffsetY(float maxSlidePx) const noexcept {
    if (reducedMotion_) {
        return 0.0f;
    }
    const float t = std::clamp(appOpen.value, 0.0f, 1.0f);
    const float inv = 1.0f - t;
    return inv * inv * maxSlidePx;
}

float UiAnimator::AppOpenAlpha() const noexcept {
    return std::clamp(appOpen.value, 0.0f, 1.0f);
}

float UiAnimator::PressAmount() const noexcept {
    return std::clamp((1.0f - pressScale.value) / 0.045f, 0.0f, 1.0f);
}

void UiAnimator::OnPointerDown(int action) noexcept {
    if (action == 0) {
        return;
    }
    pressedAction = action;
    pointerDown = true;
    if (!IsReducedOrLowPower()) {
        pressScale.SetTarget(0.955f);
        animating_ = true;
    } else {
        pressScale.Snap(1.0f);
    }
}

void UiAnimator::OnPointerUp() noexcept {
    pointerDown = false;
    if (!IsReducedOrLowPower()) {
        pressScale.SetTarget(1.0f);
        if (!pressScale.IsAtRest()) {
            animating_ = true;
        } else {
            pressedAction = 0;
        }
    } else {
        pressScale.Snap(1.0f);
        pressedAction = 0;
    }
}

D2D1_RECT_F UiAnimator::ApplySqueeze(const D2D1_RECT_F& r, int action) const noexcept {
    if (IsReducedOrLowPower() || action == 0 || action != pressedAction) {
        return r;
    }
    const float s = std::clamp(pressScale.value, 0.90f, 1.02f);
    if (std::fabs(s - 1.0f) <= 0.0005f) {
        return r;
    }
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float hw = (r.right - r.left) * 0.5f * s;
    const float hh = (r.bottom - r.top) * 0.5f * s;
    return D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
}

// -------------------------------------------------------------------------------------
//  Dynamic Entity Springs
// -------------------------------------------------------------------------------------

const EntitySprings* UiAnimator::FindEntity(uint64_t key) const noexcept {
    const auto it = entityIndex_.find(key);
    if (it == entityIndex_.end() || it->second >= entities_.size()) {
        return nullptr;
    }
    return &entities_[it->second];
}

EntitySprings& UiAnimator::EnsureEntity(uint64_t key, bool initialToggle, bool initialExpand) noexcept {
    const auto it = entityIndex_.find(key);
    if (it != entityIndex_.end() && it->second < entities_.size()) {
        return entities_[it->second];
    }
    EntitySprings entry{};
    entry.key = key;
    entry.toggle.Snap(initialToggle ? 1.0f : 0.0f);
    entry.glow.Snap(initialToggle ? 1.0f : 0.0f);
    entry.expand.Snap(initialExpand ? 1.0f : 0.0f);
    entry.scale.Snap(1.0f);

    const size_t newIdx = entities_.size();
    entities_.push_back(entry);
    entityIndex_.emplace(key, newIdx);
    return entities_[newIdx];
}

void UiAnimator::RemoveEntity(uint64_t key) noexcept {
    const auto it = entityIndex_.find(key);
    if (it == entityIndex_.end()) {
        return;
    }
    const size_t idx = it->second;
    entityIndex_.erase(it);
    const size_t last = entities_.size() - 1U;
    if (idx < last) {
        entities_[idx] = entities_[last];
        entityIndex_[entities_[idx].key] = idx;
    }
    entities_.pop_back();
}

void UiAnimator::ClearEntities() noexcept {
    entities_.clear();
    entityIndex_.clear();
    pendingDeleteId = -1;
    pendingDeleteKey_ = 0ULL;
    hasPendingDeleteKey_ = false;
}

void UiAnimator::SetEntityHoverPress(uint64_t key, float target, bool snap) noexcept {
    const float clamped = std::clamp(target, 0.0f, 1.0f);
    EntitySprings& e = EnsureEntity(key);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.hoverPress.Snap(clamped);
    } else {
        e.hoverPress.SetTarget(clamped);
        if (!e.hoverPress.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetToggle(uint64_t key, bool on, bool snap) noexcept {
    const float target = on ? 1.0f : 0.0f;
    EntitySprings& e = EnsureEntity(key);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.toggle.Snap(target);
        e.glow.Snap(target);
    } else {
        e.toggle.SetTarget(target);
        e.glow.SetTarget(target);
        if (!e.toggle.IsAtRest() || !e.glow.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetToggleGlow(uint64_t key, float glow, bool snap) noexcept {
    const float clamped = std::clamp(glow, 0.0f, 1.0f);
    EntitySprings& e = EnsureEntity(key);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.glow.Snap(clamped);
    } else {
        e.glow.SetTarget(clamped);
        if (!e.glow.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetFiring(uint64_t key, bool firing, bool snap) noexcept {
    const float target = firing ? 1.0f : 0.0f;
    EntitySprings& e = EnsureEntity(key);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.firingPulse.Snap(target);
    } else {
        e.firingPulse.SetTarget(target);
        if (!e.firingPulse.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetEntityExpanded(uint64_t key, bool expanded, bool snap) noexcept {
    const float target = expanded ? 1.0f : 0.0f;
    EntitySprings& e = EnsureEntity(key);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.expand.Snap(target);
    } else {
        e.expand.SetTarget(target);
        if (!e.expand.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetEntityReorderOffset(uint64_t key, float offsetY, bool snap) noexcept {
    EntitySprings& e = EnsureEntity(key);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.reorderOffsetY.Snap(0.0f);
    } else {
        e.reorderOffsetY.value = offsetY;
        e.reorderOffsetY.SetTarget(0.0f);
        if (!e.reorderOffsetY.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::TriggerRowAdd(uint64_t key) noexcept {
    EntitySprings& e = EnsureEntity(key);
    if (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.scale.Snap(1.0f);
        return;
    }
    e.scale.Snap(0.0f);
    e.scale.SetTarget(1.0f);
    animating_ = true;
}

void UiAnimator::TriggerRowDelete(int deleteId, uint64_t key) noexcept {
    pendingDeleteId = deleteId;
    pendingDeleteKey_ = key;
    hasPendingDeleteKey_ = true;
    EntitySprings& e = EnsureEntity(key);
    if (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        e.scale.Snap(0.0f);
        return;
    }
    e.scale.SetTarget(0.0f);
    animating_ = true;
}

bool UiAnimator::ConsumeFinishedDelete(int& outId) noexcept {
    if (pendingDeleteId < 0) {
        return false;
    }
    if (!hasPendingDeleteKey_) {
        outId = pendingDeleteId;
        pendingDeleteId = -1;
        return true;
    }
    const EntitySprings* e = FindEntity(pendingDeleteKey_);
    const bool off = (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off));
    if (off || e == nullptr || (e->scale.target <= 0.001f && e->scale.value <= 0.025f)) {
        outId = pendingDeleteId;
        RemoveEntity(pendingDeleteKey_);
        pendingDeleteId = -1;
        pendingDeleteKey_ = 0ULL;
        hasPendingDeleteKey_ = false;
        return true;
    }
    return false;
}

float UiAnimator::GetHoverPress(uint64_t key) const noexcept {
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? std::clamp(e->hoverPress.value, 0.0f, 1.0f) : 0.0f;
}

float UiAnimator::GetToggleSlide(uint64_t key, bool fallbackOn) const noexcept {
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? std::clamp(e->toggle.value, 0.0f, 1.0f) : (fallbackOn ? 1.0f : 0.0f);
}

float UiAnimator::GetToggleGlow(uint64_t key, bool fallbackOn) const noexcept {
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? std::clamp(e->glow.value, 0.0f, 1.0f) : (fallbackOn ? 1.0f : 0.0f);
}

float UiAnimator::GetFiringPulse(uint64_t key, bool fallbackFiring) const noexcept {
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? std::clamp(e->firingPulse.value, 0.0f, 1.0f) : (fallbackFiring ? 1.0f : 0.0f);
}

float UiAnimator::GetExpand(uint64_t key, bool fallbackExpanded) const noexcept {
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? std::clamp(e->expand.value, 0.0f, 1.0f) : (fallbackExpanded ? 1.0f : 0.0f);
}

float UiAnimator::GetRowScale(uint64_t key) const noexcept {
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? std::clamp(e->scale.value, 0.0f, 1.0f) : 1.0f;
}

float UiAnimator::GetReorderOffsetY(uint64_t key) const noexcept {
    if (reducedMotion_) {
        return 0.0f;
    }
    const EntitySprings* e = FindEntity(key);
    return (e != nullptr) ? e->reorderOffsetY.value : 0.0f;
}

// -------------------------------------------------------------------------------------
//  Modal / Drawer / Popover / Radial Wheel / Keymap Grid Channels
// -------------------------------------------------------------------------------------

void UiAnimator::SetNewPickerOpen(bool open, bool snap) noexcept {
    const float target = open ? 1.0f : 0.0f;
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        newPickerOpen.Snap(target);
    } else {
        newPickerOpen.SetTarget(target);
        if (!newPickerOpen.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetSettingsOpen(bool open, bool snap) noexcept {
    const float target = open ? 1.0f : 0.0f;
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        settingsOpen.Snap(target);
    } else {
        settingsOpen.SetTarget(target);
        if (!settingsOpen.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::TriggerViewTransition() noexcept {
    if (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        viewTransition.Snap(1.0f);
        return;
    }
    viewTransition.Snap(0.0f);
    viewTransition.SetTarget(1.0f);
    animating_ = true;
}

void UiAnimator::SetSettingsTab(float x, float w, bool snap) noexcept {
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        settingsTabX.Snap(x);
        settingsTabW.Snap(w);
    } else {
        settingsTabX.SetTarget(x);
        settingsTabW.SetTarget(w);
        if (!settingsTabX.IsAtRest() || !settingsTabW.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetSidebarIndicator(float y, float h, bool snap) noexcept {
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        sidebarIndY.Snap(y);
        sidebarIndH.Snap(h);
        return;
    }
    if (sidebarIndH.value <= 0.5f && sidebarIndH.target <= 0.5f && h > 0.5f) {
        sidebarIndY.Snap(y);
    } else {
        sidebarIndY.SetTarget(y);
    }
    sidebarIndH.SetTarget(h);
    if (!sidebarIndY.IsAtRest() || !sidebarIndH.IsAtRest()) {
        animating_ = true;
    }
}

void UiAnimator::SetInspectorOpen(bool open, float heightPx, bool snap) noexcept {
    const float targetH = open ? std::max(0.0f, heightPx) : 0.0f;
    const float targetA = open ? 1.0f : 0.0f;
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        inspectorDrawerH.Snap(targetH);
        inspectorDrawerAlpha.Snap(targetA);
    } else {
        inspectorDrawerH.SetTarget(targetH);
        inspectorDrawerAlpha.SetTarget(targetA);
        if (!inspectorDrawerH.IsAtRest() || !inspectorDrawerAlpha.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetPopoverOpen(bool open, uint64_t popoverKey, bool snap) noexcept {
    if (open) {
        const bool switching = (popoverKey != 0ULL && popoverKey != activePopoverKey_);
        activePopoverKey_ = popoverKey;
        if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
            popoverScale.Snap(1.0f);
            popoverAlpha.Snap(1.0f);
        } else {
            if (switching || popoverAlpha.value <= 0.02f) {
                popoverScale.Snap(0.92f);
            }
            popoverScale.SetTarget(1.0f);
            popoverAlpha.SetTarget(1.0f);
            if (!popoverScale.IsAtRest() || !popoverAlpha.IsAtRest()) {
                animating_ = true;
            }
        }
    } else {
        if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
            popoverScale.Snap(0.92f);
            popoverAlpha.Snap(0.0f);
            activePopoverKey_ = 0ULL;
        } else {
            popoverScale.SetTarget(0.94f);
            popoverAlpha.SetTarget(0.0f);
            if (!popoverScale.IsAtRest() || !popoverAlpha.IsAtRest()) {
                animating_ = true;
            } else {
                activePopoverKey_ = 0ULL;
            }
        }
    }
}

void UiAnimator::SetRadialWheelOpen(bool open, bool snap) noexcept {
    const float target = open ? 1.0f : 0.0f;
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        radialWheelOpen.Snap(target);
        if (!open) {
            for (auto& g : radialSliceGlow) {
                g.Snap(0.0f);
            }
        }
    } else {
        radialWheelOpen.SetTarget(target);
        if (!open) {
            for (auto& g : radialSliceGlow) {
                g.SetTarget(0.0f);
            }
        }
        if (!radialWheelOpen.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetRadialSelectedSlice(int sliceIndex, int totalSlices, bool snap) noexcept {
    const int count = std::clamp(totalSlices, 0, static_cast<int>(kMaxRadialSlices));
    const bool off = snap || (quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off));
    for (int i = 0; i < static_cast<int>(kMaxRadialSlices); ++i) {
        const float target = (i < count && i == sliceIndex) ? 1.0f : 0.0f;
        if (off) {
            radialSliceGlow[static_cast<size_t>(i)].Snap(target);
        } else {
            radialSliceGlow[static_cast<size_t>(i)].SetTarget(target);
            if (!radialSliceGlow[static_cast<size_t>(i)].IsAtRest()) {
                animating_ = true;
            }
        }
    }
}

void UiAnimator::SetActiveLayerMask(uint32_t layerMask, bool snap) noexcept {
    for (uint32_t i = 0U; i < static_cast<uint32_t>(kMaxLayers); ++i) {
        SetLayerHighlighted(i, (layerMask & (1ULL << i)) != 0ULL, snap);
    }
}

void UiAnimator::SetLayerHighlighted(uint32_t layerIndex, bool active, bool snap) noexcept {
    if (layerIndex >= static_cast<uint32_t>(kMaxLayers)) {
        return;
    }
    const float target = active ? 1.0f : 0.0f;
    SpringValue& sp = layerHighlights[static_cast<size_t>(layerIndex)];
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        sp.Snap(target);
    } else {
        sp.SetTarget(target);
        if (!sp.IsAtRest()) {
            animating_ = true;
        }
    }
}

float UiAnimator::GetLayerHighlight(uint32_t layerIndex) const noexcept {
    if (layerIndex >= static_cast<uint32_t>(kMaxLayers)) {
        return 0.0f;
    }
    return std::clamp(layerHighlights[static_cast<size_t>(layerIndex)].value, 0.0f, 1.0f);
}

void UiAnimator::SetListScrollTarget(float scrollY, bool snap) noexcept {
    const float clamped = std::max(0.0f, scrollY);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        listScrollSmooth.Snap(clamped);
    } else {
        listScrollSmooth.SetTarget(clamped);
        if (!listScrollSmooth.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetSeqScrollTarget(float scrollY, bool snap) noexcept {
    const float clamped = std::max(0.0f, scrollY);
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        seqScrollSmooth.Snap(clamped);
    } else {
        seqScrollSmooth.SetTarget(clamped);
        if (!seqScrollSmooth.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::ClampScrollTargets(float maxListScroll, float maxSeqScroll) noexcept {
    const float maxL = std::max(0.0f, maxListScroll);
    const float maxS = std::max(0.0f, maxSeqScroll);
    listScrollSmooth.target = std::clamp(listScrollSmooth.target, 0.0f, maxL);
    listScrollSmooth.value  = std::clamp(listScrollSmooth.value, 0.0f, maxL);
    seqScrollSmooth.target  = std::clamp(seqScrollSmooth.target, 0.0f, maxS);
    seqScrollSmooth.value   = std::clamp(seqScrollSmooth.value, 0.0f, maxS);
}

void UiAnimator::SetCursorPosition(float dipX, float dipY, bool inside, bool snap) noexcept {
    if (snap || IsReducedOrLowPower()) {
        cursorX.Snap(dipX);
        cursorY.Snap(dipY);
        cursorInside.Snap((inside && !IsReducedOrLowPower()) ? 1.0f : 0.0f);
        return;
    }
    if (inside && cursorInside.value <= 0.01f && cursorInside.target <= 0.01f) {
        cursorX.Snap(dipX);
        cursorY.Snap(dipY);
    } else if (inside) {
        cursorX.SetTarget(dipX);
        cursorY.SetTarget(dipY);
    }
    cursorInside.SetTarget(inside ? 1.0f : 0.0f);
    if (!cursorX.IsAtRest() || !cursorY.IsAtRest() || !cursorInside.IsAtRest()) {
        animating_ = true;
    }
}

void UiAnimator::TriggerRipple(float dipX, float dipY, UINT32 rgb) noexcept {
    if (IsReducedOrLowPower()) {
        return;
    }
    size_t chosen = 0U;
    float oldestProgress = -1.0f;
    for (size_t i = 0U; i < kRippleCount; ++i) {
        if (!clickRipples[i].active) {
            chosen = i;
            break;
        }
        if (clickRipples[i].progress > oldestProgress) {
            oldestProgress = clickRipples[i].progress;
            chosen = i;
        }
    }
    clickRipples[chosen] = ClickRipple{ dipX, dipY, 0.0f, rgb, true };
    animating_ = true;
}

void UiAnimator::SetSectionExpanded(size_t index, bool expanded, bool snap) noexcept {
    if (index >= kSectionCount) {
        return;
    }
    const float target = expanded ? 1.0f : 0.0f;
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        sectionExpand[index].Snap(target);
    } else {
        sectionExpand[index].SetTarget(target);
        if (!sectionExpand[index].IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SetToastVisible(bool visible, bool snap) noexcept {
    const float target = visible ? 1.0f : 0.0f;
    if (snap || quality == static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        toastSlide.Snap(target);
    } else {
        toastSlide.SetTarget(target);
        if (!toastSlide.IsAtRest()) {
            animating_ = true;
        }
    }
}

void UiAnimator::SnapAll() noexcept {
    appOpen.Snap(appOpen.target);
    pressScale.Snap(1.0f);
    pressedAction = 0;
    pointerDown = false;
    for (auto& e : entities_) {
        e.hoverPress.Snap(e.hoverPress.target);
        e.toggle.Snap(e.toggle.target);
        e.expand.Snap(e.expand.target);
        e.reorderOffsetY.Snap(0.0f);
        e.glow.Snap(e.glow.target);
        e.firingPulse.Snap(e.firingPulse.target);
        e.scale.Snap(e.scale.target);
    }
    newPickerOpen.Snap(newPickerOpen.target);
    settingsOpen.Snap(settingsOpen.target);
    viewTransition.Snap(viewTransition.target);
    settingsTabX.Snap(settingsTabX.target);
    settingsTabW.Snap(settingsTabW.target);
    inspectorDrawerH.Snap(inspectorDrawerH.target);
    inspectorDrawerAlpha.Snap(inspectorDrawerAlpha.target);
    popoverScale.Snap(popoverScale.target);
    popoverAlpha.Snap(popoverAlpha.target);
    if (popoverAlpha.target <= 0.001f) {
        activePopoverKey_ = 0ULL;
    }
    radialWheelOpen.Snap(radialWheelOpen.target);
    for (auto& rg : radialSliceGlow) {
        rg.Snap(rg.target);
    }
    for (auto& lh : layerHighlights) {
        lh.Snap(lh.target);
    }
    sidebarIndY.Snap(sidebarIndY.target);
    sidebarIndH.Snap(sidebarIndH.target);
    listScrollSmooth.Snap(listScrollSmooth.target);
    seqScrollSmooth.Snap(seqScrollSmooth.target);
    cursorX.Snap(cursorX.target);
    cursorY.Snap(cursorY.target);
    cursorInside.Snap(cursorInside.target);
    for (auto& e : sectionExpand) {
        e.Snap(e.target);
    }
    toastSlide.Snap(toastSlide.target);
    for (auto& rp : clickRipples) {
        rp.active = false;
        rp.progress = 1.0f;
    }
    animating_ = false;
    lastTickSec_ = 0.0;
}

bool UiAnimator::Tick(double nowSec, bool windowFocused, bool windowActive) noexcept {
    if (quality >= static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        SnapAll();
        return false;
    }

    float dt = 1.0f / 60.0f;
    if (lastTickSec_ > 0.0 && nowSec > lastTickSec_) {
        dt = std::clamp(static_cast<float>(nowSec - lastTickSec_), 0.0005f, kAnimMaxDtSec);
    }
    lastTickSec_ = nowSec;

    const bool reduced = IsReducedOrLowPower();
    const float speedMul = reduced ? 3.0f : 1.0f;

    float hoverStiff = 0.0f, hoverDamp = 0.0f;
    float toggleStiff = 0.0f, toggleDamp = 0.0f;
    float expandStiff = 0.0f, expandDamp = 0.0f;
    float modalStiff = 0.0f, modalDamp = 0.0f;
    ComputeSpringParams(reduced, kDefaultHoverStiff, kDefaultHoverDamp, hoverStiff, hoverDamp);
    ComputeSpringParams(reduced, kDefaultToggleStiff, kDefaultToggleDamp, toggleStiff, toggleDamp);
    ComputeSpringParams(reduced, kDefaultExpandStiff, kDefaultExpandDamp, expandStiff, expandDamp);
    ComputeSpringParams(reduced, kDefaultModalStiff, kDefaultModalDamp, modalStiff, modalDamp);

    bool transientActive = false;
    transientActive |= appOpen.Step(dt, 11.0f * speedMul);

    if (reduced) {
        pressScale.Snap(1.0f);
        pressedAction = 0;
        pointerDown = false;
        cursorX.Snap(cursorX.target);
        cursorY.Snap(cursorY.target);
        cursorInside.Snap(0.0f);
        for (auto& rp : clickRipples) {
            rp.active = false;
            rp.progress = 1.0f;
        }
    } else {
        const bool pressMoving = pressScale.Step(dt, 520.0f, 30.0f);
        transientActive |= pressMoving;
        if (!pressMoving && pressScale.target >= 0.999f) {
            pressedAction = 0;
            pointerDown = false;
        }

        transientActive |= cursorX.Step(dt, 24.0f);
        transientActive |= cursorY.Step(dt, 24.0f);
        transientActive |= cursorInside.Step(dt, cursorInside.target > 0.5f ? 16.0f : 8.0f);

        for (auto& rp : clickRipples) {
            if (!rp.active) {
                continue;
            }
            rp.progress += dt * 2.35f;
            if (rp.progress >= 1.0f) {
                rp.progress = 1.0f;
                rp.active = false;
            } else {
                transientActive = true;
            }
        }
    }

    for (auto& e : entities_) {
        transientActive |= e.hoverPress.Step(dt, hoverStiff, hoverDamp);
        transientActive |= e.toggle.Step(dt, toggleStiff, toggleDamp);
        transientActive |= e.expand.Step(dt, expandStiff, expandDamp);
        if (reduced) {
            e.reorderOffsetY.Snap(0.0f);
        } else {
            transientActive |= e.reorderOffsetY.Step(dt, expandStiff, expandDamp);
        }
        transientActive |= e.glow.Step(dt, 12.0f * speedMul);
        transientActive |= e.firingPulse.Step(dt, 14.0f * speedMul);
        transientActive |= e.scale.Step(dt, 20.0f * speedMul);
    }

    transientActive |= newPickerOpen.Step(dt, modalStiff, modalDamp);
    transientActive |= settingsOpen.Step(dt, modalStiff, modalDamp);
    transientActive |= viewTransition.Step(dt, 16.0f * speedMul);
    transientActive |= settingsTabX.Step(dt, modalStiff, modalDamp);
    transientActive |= settingsTabW.Step(dt, modalStiff, modalDamp);
    transientActive |= inspectorDrawerH.Step(dt, expandStiff, expandDamp);
    transientActive |= inspectorDrawerAlpha.Step(dt, 18.0f * speedMul);

    const bool popScaleMoving = popoverScale.Step(dt, modalStiff, modalDamp);
    const bool popAlphaMoving = popoverAlpha.Step(dt, 20.0f * speedMul);
    transientActive |= (popScaleMoving || popAlphaMoving);
    if (!popAlphaMoving && popoverAlpha.target <= 0.001f) {
        activePopoverKey_ = 0ULL;
    }

    transientActive |= radialWheelOpen.Step(dt, modalStiff, modalDamp);
    for (auto& rg : radialSliceGlow) {
        transientActive |= rg.Step(dt, 22.0f * speedMul);
    }
    for (auto& lh : layerHighlights) {
        transientActive |= lh.Step(dt, toggleStiff, toggleDamp);
    }

    float sbStiff = 0.0f, sbDamp = 0.0f;
    ComputeSpringParams(reduced, 420.0f, 31.0f, sbStiff, sbDamp);
    transientActive |= sidebarIndY.Step(dt, sbStiff, sbDamp);
    transientActive |= sidebarIndH.Step(dt, sbStiff, sbDamp);
    transientActive |= listScrollSmooth.Step(dt, 22.0f * speedMul);
    transientActive |= seqScrollSmooth.Step(dt, 22.0f * speedMul);

    for (auto& e : sectionExpand) {
        transientActive |= e.Step(dt, 14.0f * speedMul);
    }
    transientActive |= toastSlide.Step(dt, 15.0f * speedMul);

    if (pendingDeleteId >= 0) {
        transientActive = true;
    }

    const bool ambientActive = IsAmbientRunning(windowFocused, windowActive);
    if (ambientActive) {
        ambientPhase += dt;
    }

    animating_ = transientActive;
    const bool keepRunning = transientActive || ambientActive;
    if (!keepRunning) {
        lastTickSec_ = 0.0;
    }
    return keepRunning;
}

bool UiAnimator::NeedsTick(bool windowFocused, bool windowActive) const noexcept {
    if (quality >= static_cast<uint8_t>(mask::settings::AnimationQuality::Off) || !windowActive) {
        return false;
    }
    if (IsAmbientRunning(windowFocused, windowActive)) {
        return true;
    }
    return HasTransientMotion();
}

bool UiAnimator::IsAnimating(bool windowFocused, bool windowActive) const noexcept {
    return NeedsTick(windowFocused, windowActive);
}

bool UiAnimator::HasTransientMotion() const noexcept {
    if (quality >= static_cast<uint8_t>(mask::settings::AnimationQuality::Off)) {
        return false;
    }
    if (animating_ || pendingDeleteId >= 0) {
        return true;
    }
    if (!appOpen.IsAtRest() || !pressScale.IsAtRest() || !newPickerOpen.IsAtRest() ||
        !settingsOpen.IsAtRest() || !viewTransition.IsAtRest() ||
        !settingsTabX.IsAtRest() || !settingsTabW.IsAtRest() ||
        !inspectorDrawerH.IsAtRest() || !inspectorDrawerAlpha.IsAtRest() ||
        !popoverScale.IsAtRest() || !popoverAlpha.IsAtRest() ||
        !radialWheelOpen.IsAtRest() ||
        !sidebarIndY.IsAtRest() || !sidebarIndH.IsAtRest() ||
        !listScrollSmooth.IsAtRest() || !seqScrollSmooth.IsAtRest() ||
        !cursorX.IsAtRest() || !cursorY.IsAtRest() || !cursorInside.IsAtRest() ||
        !toastSlide.IsAtRest()) {
        return true;
    }
    for (const auto& rg : radialSliceGlow) {
        if (!rg.IsAtRest()) {
            return true;
        }
    }
    for (const auto& lh : layerHighlights) {
        if (!lh.IsAtRest()) {
            return true;
        }
    }
    for (const auto& e : sectionExpand) {
        if (!e.IsAtRest()) {
            return true;
        }
    }
    for (const auto& rp : clickRipples) {
        if (rp.active) {
            return true;
        }
    }
    for (const auto& e : entities_) {
        if (!e.hoverPress.IsAtRest() || !e.toggle.IsAtRest() || !e.expand.IsAtRest() ||
            !e.reorderOffsetY.IsAtRest() || !e.glow.IsAtRest() ||
            !e.firingPulse.IsAtRest() || !e.scale.IsAtRest()) {
            return true;
        }
    }
    return false;
}

} // namespace mask::ui

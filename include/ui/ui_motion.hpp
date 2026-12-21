#pragma once

// Deterministic spring & easing motion engine for the Mask v3 UI.
//
// - `Spring`: damped harmonic oscillator (unit mass) stepped with fixed 1/480 s substeps so the
//   result does not depend on frame rate.
// - `MotionSystem`: keyed springs/fades created on demand by views (`Animate(key, target)`), so
//   immediate-mode renderers can animate without owning state. Entries untouched for a few
//   frames are dropped.
// - Animation quality follows the user setting: Full = springs, Reduced = 100 ms linear,
//   Off = snap. `NeedsFrame()` is false once everything settled and no one asked for frames,
//   which is what keeps idle CPU at 0%: the window only ticks while this returns true.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace mask::ui {

enum class MotionQuality : uint8_t {
    Full    = 0,
    Reduced = 1,
    Off     = 2
};

struct SpringParams {
    float stiffness{380.0f};
    float damping{34.0f};
};

inline constexpr SpringParams kSpringPanel{380.0f, 34.0f};   // Side panels (~220 ms settle)
inline constexpr SpringParams kSpringPill{520.0f, 46.0f};    // Segmented highlight (~140 ms)
inline constexpr SpringParams kSpringPort{700.0f, 40.0f};    // Port hover radius
inline constexpr SpringParams kSpringSoft{180.0f, 26.0f};    // Gentle UI fades

/// Exponential smoothing factor used for camera pan/zoom interpolation: `1 - exp(-rate * dt)`.
[[nodiscard]] inline float ExpDecayAlpha(float rate, float dt) noexcept {
    return 1.0f - std::exp(-rate * std::max(dt, 0.0f));
}

[[nodiscard]] inline float EaseOutCubic(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

[[nodiscard]] inline float Lerp(float a, float b, float t) noexcept { return a + (b - a) * t; }

struct Spring {
    float value{0.0f};
    float velocity{0.0f};
    float target{0.0f};

    void Snap(float v) noexcept {
        value = v;
        target = v;
        velocity = 0.0f;
    }

    [[nodiscard]] bool Settled(float eps = 0.0005f) const noexcept {
        const float span = std::max(1.0f, std::fabs(target));
        return std::fabs(target - value) <= eps * span && std::fabs(velocity) <= eps * 60.0f * span;
    }

    void Step(float dt, const SpringParams& p) noexcept {
        constexpr float kSub = 1.0f / 480.0f;
        dt = std::clamp(dt, 0.0f, 0.1f);
        while (dt > 0.0f) {
            const float h = std::min(dt, kSub);
            const float accel = p.stiffness * (target - value) - p.damping * velocity;
            velocity += accel * h;
            value += velocity * h;
            dt -= h;
        }
        if (Settled()) {
            value = target;
            velocity = 0.0f;
        }
    }
};

/// FNV-1a style key builder for keyed animations: MotionKey("pill", nodeId, paramIdx).
[[nodiscard]] constexpr uint64_t MotionKey(const char* tag, uint64_t a = 0, uint64_t b = 0) noexcept {
    uint64_t h = 1469598103934665603ULL;
    for (const char* p = tag; p != nullptr && *p != '\0'; ++p) {
        h ^= static_cast<unsigned char>(*p);
        h *= 1099511628211ULL;
    }
    h ^= a + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 1099511628211ULL;
    h ^= b + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 1099511628211ULL;
    return h;
}

class MotionSystem {
public:
    /// Call once per rendered frame before any view runs.
    void BeginFrame(float dtSec, MotionQuality quality) noexcept {
        dt_ = std::clamp(dtSec, 0.0f, 0.1f);
        quality_ = quality;
        ++frame_;
        activeThisFrame_ = false;
        if (framesRequestedSec_ > 0.0f) {
            framesRequestedSec_ = std::max(0.0f, framesRequestedSec_ - dt_);
            activeThisFrame_ = true;
        }
        // Drop entries untouched for ~2 s of frames.
        if ((frame_ & 127U) == 0U) {
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (frame_ - it->second.lastFrame > 120U) {
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    /// Returns the animated value for `key` moving toward `target`. First call snaps.
    float Animate(uint64_t key, float target, const SpringParams& params = kSpringPanel) noexcept {
        auto [it, inserted] = entries_.try_emplace(key);
        Entry& e = it->second;
        e.lastFrame = frame_;
        if (inserted) {
            e.spring.Snap(target);
            e.linearFrom = target;
            return target;
        }
        if (e.spring.target != target) {
            e.linearFrom = e.spring.value;
            e.linearT = 0.0f;
            e.spring.target = target;
        }
        switch (quality_) {
        case MotionQuality::Off:
            e.spring.Snap(target);
            break;
        case MotionQuality::Reduced: {
            if (e.spring.value != target) {
                e.linearT = std::min(1.0f, e.linearT + dt_ / 0.100f);
                e.spring.value = Lerp(e.linearFrom, target, e.linearT);
                e.spring.velocity = 0.0f;
                if (e.linearT >= 1.0f) {
                    e.spring.Snap(target);
                } else {
                    activeThisFrame_ = true;
                }
            }
            break;
        }
        case MotionQuality::Full:
        default:
            if (!e.spring.Settled() || e.spring.value != target) {
                e.spring.Step(dt_, params);
                if (!e.spring.Settled() || e.spring.value != target) {
                    activeThisFrame_ = true;
                }
            }
            break;
        }
        return e.spring.value;
    }

    /// 0..1 fade toward on/off over `durationSec` (ease-out), honoring quality.
    float Fade(uint64_t key, bool on, float durationSec = 0.09f) noexcept {
        auto [it, inserted] = entries_.try_emplace(key);
        Entry& e = it->second;
        e.lastFrame = frame_;
        const float target = on ? 1.0f : 0.0f;
        if (inserted || quality_ == MotionQuality::Off) {
            e.spring.Snap(target);
            return target;
        }
        const float d = quality_ == MotionQuality::Reduced ? 0.100f : std::max(0.001f, durationSec);
        if (e.spring.value != target) {
            const float step = dt_ / d;
            e.spring.value = target > e.spring.value
                ? std::min(target, e.spring.value + step)
                : std::max(target, e.spring.value - step);
            if (e.spring.value != target) {
                activeThisFrame_ = true;
            }
        }
        e.spring.target = target;
        return quality_ == MotionQuality::Full ? EaseOutCubic(e.spring.value) : e.spring.value;
    }

    /// Time-based one-shot flash: returns 1 at `startSec` decaying to 0 over `durationSec`.
    /// Keeps frames flowing while the flash is visible.
    float Flash(float nowSec, float startSec, float durationSec = 0.16f) noexcept {
        if (quality_ == MotionQuality::Off || startSec <= 0.0f) {
            return 0.0f;
        }
        const float t = (nowSec - startSec) / std::max(0.001f, durationSec);
        if (t < 0.0f || t >= 1.0f) {
            return 0.0f;
        }
        activeThisFrame_ = true;
        return 1.0f - EaseOutCubic(t);
    }

    /// Ask for continuous frames for the next `seconds` (live pulses, loupe, camera glide).
    void RequestFrames(float seconds) noexcept {
        framesRequestedSec_ = std::max(framesRequestedSec_, seconds);
        activeThisFrame_ = true;
    }

    /// Snap a key immediately (e.g. after a layout jump that must not animate).
    void Snap(uint64_t key, float value) noexcept {
        Entry& e = entries_[key];
        e.lastFrame = frame_;
        e.spring.Snap(value);
        e.linearFrom = value;
    }

    [[nodiscard]] bool NeedsFrame() const noexcept { return activeThisFrame_ || framesRequestedSec_ > 0.0f; }
    [[nodiscard]] MotionQuality Quality() const noexcept { return quality_; }
    [[nodiscard]] float Dt() const noexcept { return dt_; }

private:
    struct Entry {
        Spring   spring{};
        float    linearFrom{0.0f};
        float    linearT{1.0f};
        uint64_t lastFrame{0};
    };

    std::unordered_map<uint64_t, Entry> entries_{};
    float         dt_{1.0f / 60.0f};
    MotionQuality quality_{MotionQuality::Full};
    uint64_t      frame_{0};
    bool          activeThisFrame_{false};
    float         framesRequestedSec_{0.0f};
};

} // namespace mask::ui

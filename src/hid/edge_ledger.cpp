// EdgeLedger: pairs sent edges with the edges Windows reports back, and counts the ones that never came.

#include "hid/edge_ledger.hpp"

#include <algorithm>
#include <memory>
#include <new>

namespace mask::hid {

namespace {
// Every writer holds guard_, so a plain read and write is enough; readers without the guard only need whole
// values. Release still publishes what was written before it, as the locked add did.
template <typename T>
void Bump(std::atomic<T>& counter, T by) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + by, std::memory_order_release);
}
} // namespace

void EdgeLedger::Reset(uint64_t repeatFloorTsc) noexcept {
    const Guard g(guard_);
    repeatFloorTsc_ = repeatFloorTsc;
    usualTsc_ = spreadTsc_ = 0ULL;
    deaf_ = false;
    head_ = tail_ = 0U;
    ring_.fill(Entry{});
    late_.fill(0U);
    osDown_.fill(false);
    arrivedTsc_.fill(1ULL);
    outstanding_.store(0U, std::memory_order_release);
    heard_.store(false, std::memory_order_release);
    quietSinceTsc_.store(0ULL, std::memory_order_relaxed);
}

void EdgeLedger::CloseLocked(Entry& e) noexcept {
    e.open = false;
    Bump(outstanding_, ~0U);
}

void EdgeLedger::LoseLocked(Entry& e, bool mayStillArrive) noexcept {
    CloseLocked(e);
    Bump<uint64_t>(lost_, 1ULL);
    if (mayStillArrive) ++late_[e.code * 2U + (e.down ? 1U : 0U)];
}

void EdgeLedger::GiveUpLocked(Entry& e) noexcept {
    if (heard_.load(std::memory_order_relaxed)) {
        deaf_ = true;
        LoseLocked(e, true);
        return;
    }
    CloseLocked(e);
    Bump<uint64_t>(confirmable_, ~0ULL);
}

void EdgeLedger::TrimLocked() noexcept {
    while (head_ != tail_ && !ring_[head_ % kCapacity].open) ++head_;
}

void EdgeLedger::MeasureLocked(uint64_t delayTsc) noexcept {
    const uint64_t d = (std::max<uint64_t>)(delayTsc, 1ULL);
    if (usualTsc_ == 0ULL) {
        usualTsc_ = d;
        spreadTsc_ = d / 2U;
        return;
    }
    // One stall must not teach that stalls are normal.
    const uint64_t sample = (std::min)(d, 2U * (usualTsc_ + 4U * spreadTsc_) + 1U);
    const uint64_t off = sample > usualTsc_ ? sample - usualTsc_ : usualTsc_ - sample;
    spreadTsc_ = spreadTsc_ - spreadTsc_ / 4U + off / 4U;
    usualTsc_ = usualTsc_ - usualTsc_ / 8U + sample / 8U;
}

void EdgeLedger::OnSent(uint8_t code, bool down, uint32_t seq, uint64_t nowTsc) noexcept {
    const Guard g(guard_);
    if (tail_ - head_ == kCapacity) {
        GiveUpLocked(ring_[head_ % kCapacity]);
        TrimLocked();
    }
    if (head_ == tail_ && !deaf_) quietSinceTsc_.store(nowTsc, std::memory_order_relaxed);
    ring_[tail_ % kCapacity] = Entry{nowTsc, seq, code, down, true};
    ++tail_;
    Bump(outstanding_, 1U);
    Bump<uint64_t>(confirmable_, 1ULL);
}

bool EdgeLedger::OnObserved(uint8_t code, bool down, uint64_t nowTsc) noexcept {
    const Guard g(guard_);
    heard_.store(true, std::memory_order_release);
    quietSinceTsc_.store(nowTsc, std::memory_order_relaxed);
    deaf_ = false;
    if (repeatFloorTsc_ != 0ULL && down && osDown_[code] &&
        nowTsc - arrivedTsc_[code * 2U + 1U] >= repeatFloorTsc_) {
        return false; // typematic repeat, not another press
    }
    // Sooner than a repeat can come, this is a new press whose release was never reported. Taking it for
    // a repeat would leave every later edge matched one tap late.
    osDown_[code] = down;
    arrivedTsc_[code * 2U + (down ? 1U : 0U)] = nowTsc;

    for (uint32_t i = head_; i != tail_; ++i) {
        Entry& hit = ring_[i % kCapacity];
        if (!hit.open || hit.code != code || hit.down != down) continue;
        // One device delivers its frames in order, so an older frame that has not shown up never will.
        // Edges inside one frame have no defined order: leave those waiting.
        for (uint32_t j = head_; j != i; ++j) {
            Entry& old = ring_[j % kCapacity];
            if (old.open && old.seq != hit.seq) LoseLocked(old, false);
        }
        MeasureLocked(nowTsc - hit.tsc);
        CloseLocked(hit);
        Bump<uint64_t>(confirmed_, 1ULL);
        TrimLocked();
        return true;
    }
    auto& late = late_[code * 2U + (down ? 1U : 0U)];
    if (late == 0U) return false;
    --late;
    Bump<uint64_t>(lost_, ~0ULL);
    Bump<uint64_t>(confirmed_, 1ULL);
    return true;
}

void EdgeLedger::Discard(uint32_t seq) noexcept {
    if (Outstanding() == 0U) return;
    const Guard g(guard_);
    for (uint32_t i = head_; i != tail_; ++i) {
        Entry& e = ring_[i % kCapacity];
        if (e.open && e.seq == seq) LoseLocked(e, false);
    }
    TrimLocked();
}

bool EdgeLedger::Withdraw(uint8_t code, bool down, uint32_t seq) noexcept {
    if (Outstanding() == 0U) return false;
    const Guard g(guard_);
    for (uint32_t i = head_; i != tail_; ++i) {
        Entry& e = ring_[i % kCapacity];
        if (!e.open || e.seq != seq || e.code != code || e.down != down) continue;
        CloseLocked(e);
        confirmable_.fetch_sub(1ULL, std::memory_order_relaxed);
        TrimLocked();
        return true;
    }
    return false;
}

EdgeLedger::Arrival EdgeLedger::ArrivalOf(uint8_t code, bool down) noexcept {
    const Guard g(guard_);
    Arrival out{arrivedTsc_[code * 2U + (down ? 1U : 0U)], usualTsc_, usualTsc_ + 4U * spreadTsc_};
    for (uint32_t i = head_; i != tail_; ++i) {
        const Entry& e = ring_[i % kCapacity];
        if (e.open && e.code == code && e.down == down) out.tsc = 0ULL;
    }
    return out;
}

void EdgeLedger::Expire(uint64_t nowTsc, uint64_t maxAgeTsc) noexcept {
    if (Outstanding() == 0U) return;
    const Guard g(guard_);
    for (uint32_t i = head_; i != tail_; ++i) {
        Entry& e = ring_[i % kCapacity];
        if (!e.open) continue;
        if (nowTsc <= e.tsc || nowTsc - e.tsc < maxAgeTsc) break;
        GiveUpLocked(e);
    }
    TrimLocked();
}

bool EdgeLedger::Silent(uint64_t nowTsc, uint64_t quietTsc) const noexcept {
    const uint64_t since = quietSinceTsc_.load(std::memory_order_relaxed);
    return Outstanding() != 0U && nowTsc > since && nowTsc - since >= quietTsc;
}

bool EdgeLedger::RunEdgeLedgerSelfTest() noexcept {
    const std::unique_ptr<EdgeLedger> p(new (std::nothrow) EdgeLedger());
    if (!p) return false;
    EdgeLedger& l = *p;
    const auto is = [&](uint64_t confirmed, uint64_t lost, uint32_t open) {
        return l.Confirmed() == confirmed && l.Lost() == lost && l.Outstanding() == open;
    };
    l.Reset(5);
    // Nobody listening: old edges are forgotten, not called lost.
    l.OnSent(3, true, 2, 1);
    l.Expire(100, 20);
    if (!is(0, 0, 0) || l.Confirmable() != 0U) return false;
    // Two taps of one key; typematic repeats while it is held must not confirm the second press.
    l.OnSent(4, true, 2, 10);
    l.OnSent(4, false, 4, 11);
    l.OnSent(4, true, 6, 12);
    if (!l.OnObserved(4, true, 15) || l.OnObserved(4, true, 20) || l.OnObserved(4, true, 22) || !is(1, 0, 2)) return false;
    if (!l.OnObserved(4, false, 23) || !l.OnObserved(4, true, 24) || !is(3, 0, 0)) return false;
    // A later frame arriving proves the older one was dropped.
    l.OnSent(5, true, 8, 30);
    l.OnSent(5, false, 10, 31);
    if (!l.OnObserved(5, false, 32) || !is(4, 1, 0)) return false;
    // Two edges in one frame may be reported in either order.
    l.OnSent(6, true, 12, 40);
    l.OnSent(7, true, 12, 40);
    if (!l.OnObserved(7, true, 41) || !l.OnObserved(6, true, 42) || !is(6, 1, 0)) return false;
    // Expired is lost; a late report takes the loss back and is counted once.
    l.OnSent(8, true, 14, 50);
    l.Expire(60, 20);
    if (!is(6, 1, 1)) return false;
    l.Expire(80, 20);
    if (!is(6, 2, 0) || !l.OnObserved(8, true, 90) || !is(7, 1, 0)) return false;
    if (l.OnObserved(9, false, 91) || !is(7, 1, 0)) return false; // nobody sent this
    // Dropped before the driver had it: lost at once. A release of a key that never went down: neither.
    l.OnSent(10, true, 16, 95);
    l.OnSent(10, false, 18, 96);
    l.Discard(16);
    if (!is(7, 2, 1) || !l.Withdraw(10, false, 18) || l.Withdraw(10, false, 18) || !is(7, 2, 0)) return false;
    // Overfilling drops the oldest into "lost", never out of the count.
    for (uint32_t i = 0; i < kCapacity + 4U; ++i) l.OnSent(1, (i & 1U) == 0U, 100U + 2U * i, 100U);
    if (!is(7, 6, kCapacity) || l.Confirmable() != 7U + 2U + kCapacity + 4U) return false;
    // A release report goes missing: the next press is a press, not a repeat, and nothing stays shifted.
    l.Reset(5);
    l.OnSent(4, true, 2, 10);
    l.OnSent(4, false, 4, 11);
    l.OnSent(4, true, 6, 12);
    return l.OnObserved(4, true, 13) && l.OnObserved(4, true, 15) && l.Outstanding() == 0U && l.Lost() == 7U &&
        l.ArrivalOf(4, true).tsc == 15U;
}

} // namespace mask::hid

// EdgeLedger: pairs sent edges with the edges Windows reports back, and counts the ones that never came.

#include "hid/edge_ledger.hpp"

#include <memory>
#include <new>

namespace mask::hid {

void EdgeLedger::Reset(bool ignoreRepeats) noexcept {
    const Guard g(guard_);
    ignoreRepeats_ = ignoreRepeats;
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
    outstanding_.fetch_sub(1U, std::memory_order_release);
}

void EdgeLedger::LoseLocked(Entry& e, bool mayStillArrive) noexcept {
    CloseLocked(e);
    lost_.fetch_add(1ULL, std::memory_order_relaxed);
    if (mayStillArrive) ++late_[e.code * 2U + (e.down ? 1U : 0U)];
}

void EdgeLedger::GiveUpLocked(Entry& e) noexcept {
    if (heard_.load(std::memory_order_relaxed)) {
        deaf_ = true;
        LoseLocked(e, true);
        return;
    }
    CloseLocked(e);
    confirmable_.fetch_sub(1ULL, std::memory_order_relaxed);
}

void EdgeLedger::TrimLocked() noexcept {
    while (head_ != tail_ && !ring_[head_ % kCapacity].open) ++head_;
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
    outstanding_.fetch_add(1U, std::memory_order_release);
    confirmable_.fetch_add(1ULL, std::memory_order_relaxed);
}

bool EdgeLedger::OnObserved(uint8_t code, bool down, uint64_t nowTsc) noexcept {
    const Guard g(guard_);
    heard_.store(true, std::memory_order_release);
    quietSinceTsc_.store(nowTsc, std::memory_order_relaxed);
    deaf_ = false;
    if (ignoreRepeats_ && down && osDown_[code]) return false; // typematic repeat, not another press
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
        CloseLocked(hit);
        confirmed_.fetch_add(1ULL, std::memory_order_relaxed);
        TrimLocked();
        return true;
    }
    auto& late = late_[code * 2U + (down ? 1U : 0U)];
    if (late == 0U) return false;
    --late;
    lost_.fetch_sub(1ULL, std::memory_order_relaxed);
    confirmed_.fetch_add(1ULL, std::memory_order_relaxed);
    return true;
}

uint64_t EdgeLedger::ArrivedTsc(uint8_t code, bool down) noexcept {
    const Guard g(guard_);
    for (uint32_t i = head_; i != tail_; ++i) {
        const Entry& e = ring_[i % kCapacity];
        if (e.open && e.code == code && e.down == down) return 0ULL;
    }
    return arrivedTsc_[code * 2U + (down ? 1U : 0U)];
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
    l.Reset(true);
    // Nobody listening: old edges are forgotten, not called lost.
    l.OnSent(3, true, 2, 1);
    l.Expire(100, 20);
    if (!is(0, 0, 0) || l.Confirmable() != 0U) return false;
    // Two taps of one key; typematic repeats while it is held must not confirm the second press.
    l.OnSent(4, true, 2, 10);
    l.OnSent(4, false, 4, 11);
    l.OnSent(4, true, 6, 12);
    if (!l.OnObserved(4, true, 20) || l.OnObserved(4, true, 21) || l.OnObserved(4, true, 22) || !is(1, 0, 2)) return false;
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
    // Overfilling drops the oldest into "lost", never out of the count.
    for (uint32_t i = 0; i < kCapacity + 4U; ++i) l.OnSent(1, (i & 1U) == 0U, 100U + 2U * i, 100U);
    return is(7, 5, kCapacity) && l.Confirmable() == 7U + 1U + kCapacity + 4U;
}

} // namespace mask::hid

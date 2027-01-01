// HidRingWriter: the shared-memory side of the frame queue. Rule numbers refer to hid_ring_contract.hpp.

#include "hid/hid_ring_writer.hpp"

#include <sddl.h>

#include <cstring>

namespace mask::hid {

namespace {

[[nodiscard]] bool Before(uint32_t a, uint32_t b) noexcept { return static_cast<int32_t>(b - a) > 0; }

} // namespace

bool HidRingWriter::Open(const wchar_t* name, uint32_t firstPosition) noexcept {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    // Administrators, the system, and the account the driver host runs as.
    if (name != nullptr && !ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr)) return false;
    const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, name != nullptr ? &sa : nullptr, PAGE_READWRITE, 0,
                                  static_cast<DWORD>(sizeof(HmRingShared)), name);
    if (sa.lpSecurityDescriptor != nullptr) LocalFree(sa.lpSecurityDescriptor);
    return OpenOn(mapping, firstPosition);
}

bool HidRingWriter::OpenOn(HANDLE mapping, uint32_t firstPosition) noexcept {
    Close();
    mapping_ = mapping;
    if (mapping_ == nullptr) return false;
    // Fails for a section of another, smaller layout.
    ring_ = static_cast<HmRingShared*>(MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(HmRingShared)));
    if (ring_ == nullptr) {
        Close();
        return false;
    }

    const uint32_t magic = Load(ring_->magic);
    if (magic == HM_RING_MAGIC) {
        if (ring_->layout != HM_RING_LAYOUT || ring_->slotCount != HM_RING_SLOTS || ring_->slotBytes != sizeof(HmRingSlot)) {
            Close();
            return false;
        }
    } else {
        // New, or its first program died while filling it in. No reader touches it before the magic.
        std::memset(ring_, 0, sizeof(*ring_));
        ring_->layout = HM_RING_LAYOUT;
        ring_->layoutCompat = HM_RING_LAYOUT_COMPAT;
        ring_->slotCount = HM_RING_SLOTS;
        ring_->slotBytes = sizeof(HmRingSlot);
        ring_->tail = ring_->cut = ring_->delivered = firstPosition;
        ring_->claim = firstPosition; // owned by nobody
        // No slot may look written: give each the position it would have had one round earlier.
        for (uint32_t i = 0; i < HM_RING_SLOTS; ++i) {
            ring_->slots[(firstPosition + i) % HM_RING_SLOTS].seq = firstPosition + i - HM_RING_SLOTS;
        }
        Store(ring_->magic, HM_RING_MAGIC);
    }
    NewSession();
    return true;
}

void HidRingWriter::Close() noexcept {
    // The session stays: a stop frame written just before this is still delivered.
    if (ring_ != nullptr) UnmapViewOfFile(ring_);
    if (mapping_ != nullptr) CloseHandle(mapping_);
    ring_ = nullptr;
    mapping_ = nullptr;
    session_ = next_ = settled_ = 0U;
    inUse_.store(false, std::memory_order_relaxed);
}

void HidRingWriter::NewSession() noexcept {
    // Behind everything anyone wrote, by one round: a frame an earlier program was writing when it died
    // carries a position that never comes up again.
    uint32_t base = Load(ring_->tail);
    const uint32_t cut = Load(ring_->cut);
    const auto claimed = static_cast<uint32_t>(std::atomic_ref<uint64_t>(ring_->claim).load(std::memory_order_acquire));
    if (Before(base, cut)) base = cut;
    if (Before(base, claimed)) base = claimed;
    if (ring_->lastSession != 0U) base += HM_RING_SLOTS;

    session_ = ring_->lastSession + 1U;
    if (session_ == 0U) session_ = 1U;
    ring_->lastSession = session_;
    next_ = settled_ = base;
    Store(ring_->tail, base);
    Store(ring_->cut, base);
    Store(ring_->session, session_); // rule 6
    inUse_.store(false, std::memory_order_relaxed);
}

void HidRingWriter::SetInUse(bool on) noexcept {
    inUse_.store(on, std::memory_order_relaxed);
}

bool HidRingWriter::Publish(const uint8_t* payload, uint32_t size) noexcept {
    const uint32_t at = next_++;
    const Sent& about = sent_[at % HM_RING_SLOTS];
    HmRingSlot& slot = ring_->slots[at % HM_RING_SLOTS];
    slot.frameSeq = about.frameSeq;
    slot.size = size;
    slot.skipped = 0U;
    std::memcpy(slot.payload, payload, size);
    Store(slot.seq, at); // rule 1
    Store(ring_->tail, at + 1U);
    if (about.overtakes) Store(ring_->cut, at); // rule 5: after the frame it leads to
    std::atomic_thread_fence(std::memory_order_seq_cst); // rule 4
    return Load(ring_->waiting) != 0U &&
           std::atomic_ref<uint32_t>(ring_->waiting).exchange(0U, std::memory_order_acq_rel) != 0U;
}

void HidRingWriter::DropPending() noexcept {
    Store(ring_->cut, next_);
}

uint32_t HidRingWriter::Finished() const noexcept {
    const uint32_t n = Load(ring_->delivered) - settled_;
    return n <= Pending() ? n : 0U; // otherwise not this session's
}

uint32_t HidRingWriter::Taken() const noexcept {
    const auto claimed = static_cast<uint32_t>(std::atomic_ref<uint64_t>(ring_->claim).load(std::memory_order_acquire));
    const uint32_t n = claimed - settled_;
    return n <= Pending() ? n : 0U;
}

const HidRingWriter::Sent& HidRingWriter::Settle(bool& skipped) noexcept {
    const uint32_t at = settled_++;
    skipped = Load(ring_->slots[at % HM_RING_SLOTS].skipped) != 0U;
    return sent_[at % HM_RING_SLOTS];
}

} // namespace mask::hid

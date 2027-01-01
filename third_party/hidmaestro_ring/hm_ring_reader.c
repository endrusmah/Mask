/* hm_ring_reader.c: see hm_ring_reader.h. The rule numbers are those of hid_ring_contract.hpp. */

#include "hm_ring_reader.h"

#include <string.h>

#if defined(_MSC_VER)
#include <windows.h>
#define RING_LOAD(p)            ReadULongAcquire((volatile ULONG *)(p))
#define RING_STORE(p, v)        WriteULongRelease((volatile ULONG *)(p), (ULONG)(v))
#define RING_LOAD64(p)          ReadULong64Acquire((volatile ULONG64 *)(p))
#define RING_SWAP(p, v)         ((uint32_t)InterlockedExchange((volatile LONG *)(p), (LONG)(v)))
#define RING_CAS(p, want, v)    ((uint32_t)InterlockedCompareExchange((volatile LONG *)(p), (LONG)(v), (LONG)(want)) == (want))
#define RING_CAS64(p, want, v)  ((uint64_t)InterlockedCompareExchange64((volatile LONG64 *)(p), (LONG64)(v), (LONG64)(want)) == (want))
#define RING_ADD(p, v)          ((uint32_t)InterlockedExchangeAdd((volatile LONG *)(p), (LONG)(v)) + (v))
#define RING_FULL_BARRIER()     MemoryBarrier()
#else
#define RING_LOAD(p)            __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define RING_STORE(p, v)        __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define RING_LOAD64(p)          __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define RING_SWAP(p, v)         __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define RING_CAS(p, want, v)    __sync_bool_compare_and_swap((p), (want), (v))
#define RING_CAS64(p, want, v)  __sync_bool_compare_and_swap((p), (want), (v))
#define RING_ADD(p, v)          __atomic_add_fetch((p), (v), __ATOMIC_SEQ_CST)
#define RING_FULL_BARRIER()     __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif

#define CLAIM(owner, position)  (((uint64_t)(owner) << 32) | (uint32_t)(position))
#define CLAIM_OWNER(c)          ((uint32_t)((c) >> 32))
#define CLAIM_POSITION(c)       ((uint32_t)(c))

/* a comes before b, across the 32-bit wrap. */
static int RingBefore(uint32_t a, uint32_t b)
{
    return (int32_t)(b - a) > 0;
}

/* This reader may take from the ring: it owns the claim and its program is still the current one. */
static int RingMine(const HmRingReader *r, uint64_t claim)
{
    return r->ring != NULL && r->session != 0 && CLAIM_OWNER(claim) == r->id
        && RING_LOAD(&r->ring->session) == r->session;
}

/* Passes over everything below `cut`: marks first, then the claim (rule 5). 0 when another reader was
 * faster. */
static int RingPass(HmRingReader *r, uint64_t claim, uint32_t cut)
{
    const uint32_t p = CLAIM_POSITION(claim);
    uint32_t i, n = cut - p;
    if (n > HM_RING_SLOTS) n = HM_RING_SLOTS;
    for (i = 0; i < n; i++) RING_STORE(&r->ring->slots[(p + i) % HM_RING_SLOTS].skipped, 1u);
    if (!RING_CAS64(&r->ring->claim, claim, CLAIM(CLAIM_OWNER(claim), cut))) return 0;
    r->next = cut;
    return 1;
}

int HmRingAttach(HmRingReader *r, void *view, size_t bytes)
{
    HmRingShared *ring = (HmRingShared *)view;
    memset(r, 0, sizeof(*r));
    if (ring == NULL || bytes < sizeof(HmRingShared)) return 0;
    if (RING_LOAD(&ring->magic) != HM_RING_MAGIC) return 0; /* also a section still being filled in */
    /* Newer programs may add to the layout and say that this one still fits. */
    if (ring->layout < HM_RING_LAYOUT || ring->layoutCompat == 0 || ring->layoutCompat > HM_RING_LAYOUT) return 0;
    if (ring->slotCount != HM_RING_SLOTS || ring->slotBytes != sizeof(HmRingSlot)) return 0;
    r->ring = ring;
    return 1;
}

int HmRingAdopt(HmRingReader *r)
{
    HmRingShared *ring = r->ring;
    uint32_t session, cut, position;
    uint64_t claim;

    if (ring == NULL) return 0;
    session = RING_LOAD(&ring->session);
    claim = RING_LOAD64(&ring->claim);
    if (session == 0) return 0;
    if (session == r->session && CLAIM_OWNER(claim) == r->id) {
        /* An older device that left at the same moment may have cleared this. */
        if (RING_LOAD(&ring->readerSession) == 0) RING_STORE(&ring->readerSession, session);
        return 0;
    }

    /* The newest reader owns the ring. One that was replaced stays out while another reads, or an old
     * device on its way out would take frames from the new one. */
    if (r->id != 0 && CLAIM_OWNER(claim) != r->id) {
        if (RING_LOAD(&ring->readerSession) != 0) { r->session = 0; return 0; }
        r->id = 0;
    }
    if (r->id == 0) {
        do { r->id = RING_ADD(&ring->lastReaderId, 1u); } while (r->id == 0);
    }
    for (;;) {
        claim = RING_LOAD64(&ring->claim);
        /* A still newer reader came meanwhile. Id 0 in the claim is nobody. */
        if (CLAIM_OWNER(claim) != 0 && RingBefore(r->id, CLAIM_OWNER(claim))) { r->session = 0; return 0; }
        position = CLAIM_POSITION(claim);
        if (RING_CAS64(&ring->claim, claim, CLAIM(r->id, position))) break;
    }

    /* Continue where the last reader stopped. What it took is not taken again, delivered or not: a
     * repeated click is as wrong as a lost one, and Mask counts what Windows never reports. */
    r->session = session;
    r->next = position;
    r->unacked = 0;
    cut = RING_LOAD(&ring->cut);
    if (RingBefore(position, cut) && !RingPass(r, CLAIM(r->id, position), cut)) { r->session = 0; return 0; }
    RING_STORE(&ring->delivered, r->next);
    RING_STORE(&ring->readerCaps, HM_RING_CAP_READER);
    RING_STORE(&ring->readerSession, session);          /* rule 6: last */
    return 1;
}

int HmRingReady(const HmRingReader *r)
{
    uint64_t claim;
    uint32_t p;
    if (r->ring == NULL || r->session == 0) return 0;
    claim = RING_LOAD64(&r->ring->claim);
    if (!RingMine(r, claim)) return 0;
    p = CLAIM_POSITION(claim);
    return RingBefore(p, RING_LOAD(&r->ring->cut)) || RING_LOAD(&r->ring->slots[p % HM_RING_SLOTS].seq) == p;
}

int HmRingTake(HmRingReader *r, uint8_t *payload, uint32_t *size, uint32_t *frameSeq)
{
    HmRingShared *ring = r->ring;
    if (ring == NULL || r->session == 0) return 0;
    for (;;) {
        const uint64_t claim = RING_LOAD64(&ring->claim);
        const uint32_t p = CLAIM_POSITION(claim);
        const uint32_t cut = RING_LOAD(&ring->cut);
        HmRingSlot *slot = &ring->slots[p % HM_RING_SLOTS];
        uint32_t bytes;

        if (!RingMine(r, claim)) return 0;
        if (RingBefore(p, cut)) {
            /* A stop overtook these. With a frame still at HID class, `delivered` follows when that
             * one is confirmed. */
            if (RingPass(r, claim, cut) && !r->unacked) RING_STORE(&ring->delivered, cut);
            continue;
        }
        if (RING_LOAD(&slot->seq) != p) return 0;
        bytes = slot->size;
        if (bytes != 0 && bytes <= HM_RING_PAYLOAD) memcpy(payload, slot->payload, bytes);
        *frameSeq = slot->frameSeq;
        if (!RING_CAS64(&ring->claim, claim, CLAIM(r->id, p + 1u))) continue;
        r->next = p + 1u;
        if (bytes == 0 || bytes > HM_RING_PAYLOAD) {
            HmRingReject(r);
            if (!r->unacked) RING_STORE(&ring->delivered, r->next);
            continue;
        }
        *size = bytes;
        r->unacked = 1;
        return 1;
    }
}

void HmRingReject(HmRingReader *r)
{
    /* Still this reader's slot: `delivered` has not passed it. */
    if (r->ring != NULL && r->session != 0)
        RING_STORE(&r->ring->slots[(r->next - 1u) % HM_RING_SLOTS].skipped, 1u);
}

void HmRingDelivered(HmRingReader *r)
{
    if (r->ring == NULL || !r->unacked) return;
    r->unacked = 0;
    /* A reader that was replaced must not move the new one's mark. */
    if (r->session != 0 && CLAIM_OWNER(RING_LOAD64(&r->ring->claim)) == r->id)
        RING_STORE(&r->ring->delivered, r->next);
}

int HmRingArm(HmRingReader *r)
{
    if (r->ring == NULL || r->session == 0) return 0;
    (void)RING_SWAP(&r->ring->waiting, 1u);
    RING_FULL_BARRIER();                                 /* rule 4; free after the swap on x64 */
    if (!HmRingReady(r)) return 0;
    RING_STORE(&r->ring->waiting, 0u);                   /* a signal already on its way does no harm */
    return 1;
}

/* Says that nobody reads, unless a newer reader has said otherwise. */
static void RingLeave(HmRingReader *r)
{
    if (r->ring != NULL && r->session != 0 && CLAIM_OWNER(RING_LOAD64(&r->ring->claim)) == r->id)
        (void)RING_CAS(&r->ring->readerSession, r->session, 0u);
    r->session = 0;
    r->unacked = 0;
}

void HmRingForget(HmRingReader *r)
{
    if (r->ring == NULL || r->session == 0) return;
    /* In the section, not only here: a device that starts on this index later must not deliver a dead
     * program's frames either. Fails, as it should, when the next program has already begun. */
    (void)RING_CAS(&r->ring->session, r->session, 0u);
    RingLeave(r);
}

void HmRingDetach(HmRingReader *r)
{
    HmRingDelivered(r);
    RingLeave(r);
    r->ring = NULL;
}

int HmRingActive(const HmRingReader *r)
{
    return r->ring != NULL && r->session != 0 && RING_LOAD(&r->ring->session) == r->session;
}

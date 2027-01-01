/*
 * hid_ring_contract.hpp: the shared-memory queue between Mask and a virtual HID driver that supports
 * it. Plain C, so the driver and Mask compile this same file.
 *
 * One section per device, Global\HIDMaestroRing<N>, made by Mask (the driver host may not create
 * Global\ sections). One writer (a Mask lane, under its slot lock), one reader (the driver, under its
 * InputLock). A driver without ring support never opens it, and Mask then keeps the one-frame section.
 *
 * POSITIONS. Every frame has a 32-bit position that counts up by one and wraps freely. Slot = position
 * mod 64. Positions are compared by signed difference, never with < or >. `frameSeq` in a slot is the
 * even SeqNo of the one-frame protocol, which the driver still puts in its acknowledgement section.
 *
 * LINES. Fields are grouped by who writes them, 128 bytes apart because the CPU fetches lines in pairs:
 *   producer  written by Mask for every frame, read by nobody in normal running
 *   consumer  written by the driver for every frame, read by Mask only when it needs room or counts
 *   control   read by both for every frame, written only when something rare happens
 *   slot      one per frame: the only line that has to travel for a frame
 *
 * ORDERING RULES (acquire/release/full are the C11 meanings; on x64 only "full" costs anything)
 *  1. Publish: the writer fills the slot with plain stores, then stores slot.seq = position with
 *     release. The reader loads slot.seq with acquire; only when it equals the wanted position may it
 *     read the rest, which is then complete.
 *  2. Take: the reader copies the slot, then moves claim.position from p to p+1 with one 64-bit
 *     compare-exchange that also checks claim.owner. If it fails the copy is thrown away. So a frame
 *     goes to exactly one reader, even while an old and a new device on the index overlap.
 *  3. Reuse: the writer writes position p only once p - 64 is below `delivered` (acquire load, against
 *     the reader's release store), so a slot never changes under a reader.
 *  4. Wakeup: the reader stores waiting = 1, then a full barrier, then looks at the slot again. The
 *     writer stores slot.seq, then a full barrier, then looks at waiting. One of the two must see the
 *     other, so a frame never lies beside a sleeping reader. The writer takes the flag back to 0 with
 *     an exchange and signals only if it was 1: one signal per sleep, none for an awake reader.
 *  5. Cut: a stop publishes its frame at position c and only then stores cut = c with release. A
 *     reader below c marks the slots in between as skipped BEFORE it moves its claim to c, and the
 *     claim before `delivered`: whoever sees `delivered` pass a slot also sees whether it was skipped.
 *     A reader that dies between the marks and the claim leaves them right: the next one is below the
 *     same cut and skips the same slots.
 *  6. Session: a writer that starts sets start and cut, then stores session with release. It writes no
 *     frame until readerSession equals its session, which the reader stores (release) only after its
 *     claim is at or past `cut`. Frames of an earlier program can therefore never follow newer ones.
 */
#ifndef HID_RING_CONTRACT_HPP
#define HID_RING_CONTRACT_HPP

#include <stddef.h>
#include <stdint.h>

#define HM_RING_MAGIC          0x474E524Du /* "MRNG" */
#define HM_RING_LAYOUT         1u          /* what this file describes */
#define HM_RING_LAYOUT_COMPAT  1u          /* the oldest reader layout that can read it */
#define HM_RING_SLOTS          64u         /* must divide 2^32 */
#define HM_RING_PAYLOAD        112u
#define HM_RING_CAP_READER     0x00000001u /* readerCaps: takes frames from this ring */

/* The driver's index is appended in decimal, as for every other section of the index. */
#define HM_RING_SECTION_NAME   L"Global\\HIDMaestroRing"

typedef struct HmRingSlot {
    uint32_t seq;                  /* position, stored last (rule 1) */
    uint32_t frameSeq;             /* even SeqNo for the acknowledgement section */
    uint32_t size;                 /* bytes of payload, 1..112 */
    uint32_t skipped;              /* 0 by the writer with every frame; 1 by a reader that passed over it */
    uint8_t  payload[HM_RING_PAYLOAD];
} HmRingSlot;

typedef struct HmRingShared {
    /* Written once, magic last. */
    uint32_t magic;
    uint32_t layout;
    uint32_t layoutCompat;
    uint32_t slotCount;
    uint32_t slotBytes;
    uint32_t reserved0[27];

    /* producer */
    uint32_t tail;                 /* next position; lets a new program continue behind an old one */
    uint32_t lastSession;          /* the highest session number used so far */
    uint32_t reserved1[30];

    /* consumer */
    uint64_t claim;                /* owner << 32 | next position to take (rule 2) */
    uint32_t delivered;            /* every position below it is with HID class, or was skipped */
    uint32_t reserved2[29];

    /* control */
    uint32_t session;              /* writer: its number, not 0. Reader: back to 0 when the program is gone */
    uint32_t cut;                  /* writer: positions below it are not to be delivered any more */
    uint32_t readerSession;        /* reader: the session it takes frames from, 0 for none */
    uint32_t readerCaps;           /* reader: HM_RING_CAP_* */
    uint32_t waiting;              /* reader 0 -> 1, writer 1 -> 0 (rule 4) */
    uint32_t lastReaderId;         /* readers number themselves here; the newest one owns the claim */
    uint32_t reserved3[26];

    HmRingSlot slots[HM_RING_SLOTS];
} HmRingShared;

typedef char HmRingCheckSlot[(sizeof(HmRingSlot) == 128) ? 1 : -1];
typedef char HmRingCheckProducer[(offsetof(HmRingShared, tail) == 128) ? 1 : -1];
typedef char HmRingCheckConsumer[(offsetof(HmRingShared, claim) == 256) ? 1 : -1];
typedef char HmRingCheckControl[(offsetof(HmRingShared, session) == 384) ? 1 : -1];
typedef char HmRingCheckSlots[(offsetof(HmRingShared, slots) == 512) ? 1 : -1];
typedef char HmRingCheckTotal[(sizeof(HmRingShared) == 512 + 64 * 128) ? 1 : -1];

#endif /* HID_RING_CONTRACT_HPP */

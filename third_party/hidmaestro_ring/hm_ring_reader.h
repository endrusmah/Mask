/*
 * hm_ring_reader.h: the driver's half of the frame queue in hid_ring_contract.hpp. Portable C (also
 * valid C++). No allocation, no waiting, no system calls: the caller owns the mapping, the lock and
 * the event.
 *
 * Every function needs the caller's lock (InputLock in driver.c), except where noted.
 */
#ifndef HM_RING_READER_H
#define HM_RING_READER_H

#include "hid/hid_ring_contract.hpp"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HmRingReader {
    HmRingShared *ring;      /* NULL: no ring, every call below does nothing */
    uint32_t      id;        /* this reader's number in claim.owner */
    uint32_t      session;   /* the session it takes from, 0 for none */
    uint32_t      next;      /* position after the last one taken or passed over */
    int           unacked;   /* something was taken that HmRingDelivered has not confirmed */
} HmRingReader;

/* Starts on a mapped view of at least `bytes`. 0 when the section is not one this code can read. */
int  HmRingAttach(HmRingReader *r, void *view, size_t bytes);
/* Joins the program's session if there is a new one. 1 when it joined just now. Worker thread only. */
int  HmRingAdopt(HmRingReader *r);
/* The next frame, for exactly one read. 0 when there is none. `payload` holds HM_RING_PAYLOAD bytes. */
int  HmRingTake(HmRingReader *r, uint8_t *payload, uint32_t *size, uint32_t *frameSeq);
/* The frame just taken was not sent after all: Mask counts it as lost. */
void HmRingReject(HmRingReader *r);
/* HID class has everything taken so far (it asked for the next report). */
void HmRingDelivered(HmRingReader *r);
/* HmRingTake would find something to do. */
int  HmRingReady(const HmRingReader *r);
/* A read is parked. 0: nothing waits, and the next frame signals the event. 1: take again instead. */
int  HmRingArm(HmRingReader *r);
/* The program is gone: nothing it left is delivered. A new program's session is joined as usual. */
void HmRingForget(HmRingReader *r);
/* The device goes. The view may be unmapped afterwards. */
void HmRingDetach(HmRingReader *r);
/* Frames come through the ring now. */
int  HmRingActive(const HmRingReader *r);

#ifdef __cplusplus
}
#endif

#endif /* HM_RING_READER_H */

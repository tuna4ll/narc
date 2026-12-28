#ifndef NARC_ABI_H
#define NARC_ABI_H

#include <stdint.h>

// shared by the kernel and userspace, errors come back as minus errno like the other syscalls
#define NARC_HANDLE_CLOSE  0x1000
#define NARC_HANDLE_DUP    0x1001
#define NARC_MEMORY_CREATE 0x1002
#define NARC_MEMORY_MAP    0x1003
#define NARC_MEMORY_UNMAP  0x1004
#define NARC_QUEUE_CREATE  0x1005
#define NARC_QUEUE_WAIT    0x1006
#define NARC_TIMER         0x1007
#define NARC_LANE_CREATE   0x1008
#define NARC_SUBMIT        0x1009

#define NARC_READ     1
#define NARC_WRITE    2
// the handle can be pushed to another process
#define NARC_TRANSFER 4
// the handle survives fork and exec, the others stay behind
#define NARC_INHERIT  8

// what one end does has to match the next thing the other end does
#define NARC_SEND   1
#define NARC_RECV   2
#define NARC_PUSH   3
#define NARC_PULL   4
// makes a new lane and gives one end to each side
#define NARC_OFFER  5
#define NARC_ACCEPT 6

#define NARC_MAX_ACTIONS 16
#define NARC_MAX_MESSAGE 65536
#define NARC_MAX_ENTRIES 1024

// buffers belong to the kernel until the event of the action arrives
struct narc_action {
    uint32_t type;
    uint32_t rights;
    uint64_t buffer;
    uint64_t length;
    int64_t handle;
    uint64_t context;
};

// result is a byte count or minus errno and handle is zero when none came
struct narc_event {
    uint64_t context;
    int64_t result;
    int64_t handle;
    uint64_t reserved;
};

// the kernel moves head and userspace moves tail, events start on the next page
struct narc_ring {
    uint32_t head;
    uint32_t tail;
    uint32_t entries;
};

#define NARC_RING_EVENTS 4096

#endif

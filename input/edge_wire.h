/* Extensions to Obelisk input protocol v1. Both processes are little endian.
 * Include after obelisk_input_protocol.h. Report buffers include their ID.
 * A missing feature snapshot is all zeros. No profile writes are supported. */
#ifndef EDGE_WIRE_H
#define EDGE_WIRE_H

enum { EDGE_ADDED = 110, EDGE_INPUT = 111, EDGE_OUTPUT = 112, EDGE_ADDED_DUALSENSE = 113 };
enum { EDGE_VENDOR = 0x054c, EDGE_PRODUCT = 0x0df2 };

struct edge_added {
    struct si_ev_added device;
    uint32_t size;
    uint8_t descriptor[512];
    uint8_t calibration[41], pairing[20], firmware[64];
};

struct edge_packet {
    uint32_t gamepad_id;
    uint8_t data[64];
};

_Static_assert(sizeof(struct edge_added) == 852, "edge_added wire layout");
_Static_assert(sizeof(struct edge_added) <= SI_MAX_PAYLOAD, "edge_added fits message");
_Static_assert(sizeof(struct edge_packet) == 68, "edge_packet wire layout");
#endif

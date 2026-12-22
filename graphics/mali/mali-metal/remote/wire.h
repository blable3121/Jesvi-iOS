/* SPDX-License-Identifier: MIT */
/* What remote_gpu.c (the PC) and phone.c (the phone) say to each other. Both are little-endian and 64-bit. */
#ifndef MM_REMOTE_WIRE_H
#define MM_REMOTE_WIRE_H
#include <stdint.h>

enum {
   WIRE_ALLOC = 1, /* a: bytes, b: WIRE_CODE | WIRE_QUIET. Answer: u64 address, 0 when there is none */
   WIRE_FREE,      /* a: address */
   WIRE_WRITE,     /* a: address, b: bytes, which follow */
   WIRE_RUN,       /* a: vertex/tiler chain, b: fragment chain, runs: how many times. Answer: struct wire_ran, then what
                      the GPU changed as struct wire_part, each with its bytes, the last one of 0 bytes */
};
enum { WIRE_CODE = 1, WIRE_QUIET = 2 /* the tiler's heap: not sent back */ };

struct wire_ask {
   uint32_t op, runs;
   uint64_t a, b;
};

struct wire_ran {
   uint32_t vertex_event, fragment_event; /* kbase's: 1 done, 0 not run */
   uint64_t best_ns, middle_ns;           /* both chains, from the submission to the last one's end */
   uint64_t vertex_ns, fragment_ns;       /* of the best run: each chain by itself */
   uint64_t vertex_gpu_ns, fragment_gpu_ns; /* from each chain's first job to its last by the GPU's clock, the best of
                                               the runs (more than one): without the kernel's part and the caches' flush */
};

struct wire_part {
   uint64_t address, bytes;
};
#endif

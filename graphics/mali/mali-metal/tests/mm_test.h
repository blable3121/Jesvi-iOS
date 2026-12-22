/* SPDX-License-Identifier: MIT */
/* mali-metal's host tests: a check counter, and the pandecode run they share. */
#ifndef MM_TEST_H
#define MM_TEST_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "mali_metal.h"

extern unsigned mm_test_failures, mm_test_checks;

#define CHECK(cond, ...)                                                                                       \
   do {                                                                                                         \
      mm_test_checks++;                                                                                         \
      if (!(cond)) {                                                                                            \
         mm_test_failures++;                                                                                    \
         fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                       \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

/* Mesa's pandecode over one job chain, in a child process (a bad pointer may crash it): every live buffer of the
 * fake GPU mapped, the decode text in *text (malloc'd). True when the child exited cleanly and the text has none of
 * pandecode's complaints ("XXX", "unknown memory", "Incomplete job", "invalid", "overrun"). */
bool mm_test_decode(struct mm_fake_gpu *gpu, uint64_t jc, char **text);
/* Prints the decode of a chain to stderr (MM_TEST_DUMP=1). */
void mm_test_dump(const char *what, const char *text);

struct NmbDevice;
/* A frame through the ABI on a backend, its submission decoded from memory(device)'s buffers (tests/test_objects.c). */
void mm_test_frame(const char *loader, struct mm_fake_gpu *(*memory)(struct NmbDevice *));

void mm_test_encoder(void);
void mm_test_objects(void);
/* tests/test_queue.c: the queue's handler cases, each in a child of this program (its path) */
extern const char *mm_test_self;
void mm_test_queue(void);
int mm_test_queue_child(int argc, char **argv);
void mm_test_drm(void);
void mm_test_hakios(void); /* HakiOS's service HakiosMali, and what each pass waits for */
void mm_test_replay(void);
void mm_test_m3(void);
void mm_test_compute(void);
void mm_test_visible(void); /* MM_VISIBLE: visible functions held, kernels of a stitched graph's shape, texture writes */
void mm_test_scratch(void);
void mm_test_n5(void);
void mm_test_n71(void);
void mm_test_n8(void);
void mm_test_n9(void);
void mm_test_n10(void);
void mm_test_n11(void);
void mm_test_n11_xr(void);
void mm_test_n12_planes(void);
void mm_test_n13_ycbcr(void);
void mm_test_p5(void);
void mm_test_pmerge(void);
void mm_test_g1_conv(void);
void mm_test_lazy(void);
void mm_test_depth(void); /* MM_DEPTH: depth and stencil attachments */
void mm_test_msaa(void); /* MM_MSAA: 4 samples a pixel, resolved at the store */
void mm_test_msaa_abi(void); /* the same through the mmd_ ABI (called by mm_test_msaa, the switch on) */
void mm_test_swizzle(void); /* Metal's texture swizzle on a texture's descriptor (the lock poster's alpha One) */
void mm_test_cube(void); /* MTLTextureTypeCube: six faces as array layers, sampled as a cube */
void mm_test_loop_blocks(void); /* the Bifrost compiler's loop-block search (mesa26-bifrost-loop-blocks) */
void mm_test_ra_livelist(void); /* the Bifrost register allocator's interference pass (mesa26-bifrost-ra-livelist) */
void mm_test_position(void); /* [[position]] at the pixel's centre (mm_air_lower_position) */
void mm_test_clip(void);     /* [[clip_distance]] vertex varyings and fragment discard */
void mm_test_array(void); /* MTLTextureType2DArray: layers of Mesa's image, a slice a pass target */
void mm_test_d32s8(void); /* Depth32Float_Stencil8 as a Depth32Float and a Stencil8 image (called by mm_test_depth_abi) */
void mm_test_depth_abi(void); /* the same through the mmd_ ABI (called by mm_test_depth, the switch on) */
void mm_test_afbc(void);
void mm_test_valhall(void); /* the Mali-G77's records (PAN_ARCH 9) */

#endif

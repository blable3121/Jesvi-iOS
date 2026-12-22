/* SPDX-License-Identifier: MIT */
/* mali-metal/tables host test harness. */
#ifndef MMT_TEST_H
#define MMT_TEST_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mmt_tables.h"

extern unsigned mmt_test_failures, mmt_test_checks;

#define CHECK(cond, ...)                                                                                       \
   do {                                                                                                         \
      mmt_test_checks++;                                                                                        \
      if (!(cond)) {                                                                                            \
         mmt_test_failures++;                                                                                   \
         fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                      \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

void mmt_test_format(void);
void mmt_test_blend(void);
void mmt_test_depth(void);
void mmt_test_sampler(void);
void mmt_test_raster(void);
void mmt_test_pass(void);
void mmt_test_mesa_cross(void);

#endif

/*
 * The kernel's side of what the loader puts into the box of /dev/hakios-drop (drop_box.c): fields of the page they share
 * (arch/arm64/kernel/loader_return.c).
 */
#ifndef _HAKIOS_DROP_BOX_H_
#define _HAKIOS_DROP_BOX_H_

#include <stdint.h>

#define DROP_WORDS      167             /* characters the computer is shown */

/* The box, by its physical address; 0: there is none (any more). What was in it is forgotten. */
void loader_drop_open(uint64_t phys, uint64_t size);
/* Bytes of the piece in it; 0: none. */
uint64_t loader_drop_full(void);
/* The piece has been read: the next one may come. */
void loader_drop_taken(void);
void loader_drop_say(const char *words);

#endif /* _HAKIOS_DROP_BOX_H_ */

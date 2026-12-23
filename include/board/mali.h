/*
 * The Mali GPU of an Exynos phone: what a program asks of the service "HakiosMali" (iokit/Kernel/BoardMali.cpp) and what
 * that service has of the driver (bsd/dev/board/mali.c).
 *
 * A program draws in passes. A pass is up to two chains of jobs in the program's own GPU memory: vertices, tiling and
 * compute (HAKIOS_MALI_VERTEX) and then pixels (HAKIOS_MALI_FRAGMENT). Passes have the numbers 1, 2, 3 ... in the order
 * they are given. A chain starts once the pass's own earlier chain is done and every pass up to `after` is. What need not
 * wait does not: the vertices of one frame are worked on beside the pixels of the last.
 */
#ifndef _SYS_HAKIOS_MALI_H_
#define _SYS_HAKIOS_MALI_H_

#include <stdint.h>

enum { HAKIOS_MALI_FRAGMENT, HAKIOS_MALI_VERTEX, HAKIOS_MALI_CHAINS };

/* What the chip says of itself: its registers as they read, for the program to take apart. */
struct hakios_mali_info {
	uint32_t gpu_id;                        /* product 31:16, revision 15:12, 11:4, 3:0 */
	uint32_t shader_present;                /* a bit a core; not one run of them (0x670077 on a Note20 Ultra) */
	uint32_t tiler_present, l2_present;
	uint32_t l2_features, core_features, tiler_features, mem_features, mmu_features;
	uint32_t max_threads, max_workgroup, max_barrier, thread_features, tls_alloc;
	uint32_t texture_features[4];
	uint32_t afbc_features;
	uint32_t passes;                        /* how many a program may have waiting at once */
};

#define HAKIOS_MALI_READ_ONLY   1u              /* the GPU may not write it */
#define HAKIOS_MALI_CODE        2u              /* shaders: the GPU runs it and may not write it; never across a 16 MB line */
#define HAKIOS_MALI_SHARED      4u              /* (the kernel's to say) the GPU asks the processors' caches first */

struct hakios_mali_pass {
	uint64_t chain[HAKIOS_MALI_CHAINS];     /* the first job's address, 0: none */
	uint64_t after[HAKIOS_MALI_CHAINS];     /* a pass's number, below this one's; 0: nothing to wait for */
};

/*
 * The service's requests: a structure in and the same one back, but for HAKIOS_MALI_OPEN (only back). With
 * HAKIOS_MALI_COHERENT in what that says, the GPU looks into the processors' caches by itself: every buffer is cached and
 * none needs care. Without it, it does not: new buffers are write-combined and need no care. A program's own memory
 * (HAKIOS_MALI_OWN) is cached: the program cleans what it wrote before a pass and what the GPU wrote after one, with DC
 * CIVAC, which programs may use. Surfaces are taken care of by the service, for the passes that name them.
 */
enum {
	HAKIOS_MALI_OPEN,                       /* struct hakios_mali_open */
	HAKIOS_MALI_BUFFER,                     /* struct hakios_mali_buffer */
	HAKIOS_MALI_FREE,                       /* struct hakios_mali_buffer: its handle. At once: the passes given before may use it still */
	HAKIOS_MALI_GIVE,                       /* struct hakios_mali_give */
	HAKIOS_MALI_WAIT,                       /* struct hakios_mali_wait */
	HAKIOS_MALI_GIVE_ALL,                   /* struct hakios_mali_give_all: several GIVEs in one call */
};

#define HAKIOS_MALI_COHERENT    1u
struct hakios_mali_open {
	struct hakios_mali_info info;
	uint32_t flags;                         /* HAKIOS_MALI_COHERENT */
	uint64_t shown;                         /* where the program finds its struct hakios_mali_shown, to read */
};

enum { HAKIOS_MALI_NEW, HAKIOS_MALI_OWN, HAKIOS_MALI_SURFACE };
struct hakios_mali_buffer {
	uint32_t kind;                          /* new memory; the program's own; an IOSurface's */
	uint32_t flags;                         /* HAKIOS_MALI_READ_ONLY, HAKIOS_MALI_CODE */
	uint64_t size;                          /* bytes; back: those there are */
	uint64_t memory;                        /* its own: where, a whole page. A surface: its ID. Back, of new memory: where it is */
	uint64_t address;                       /* back: where the GPU finds the first byte */
	uint32_t handle;                        /* back */
	uint32_t reserved;
};

/* what a pass is, for the log: the picture's size, what is drawn, whether what was there is read first, how many targets */
#define HAKIOS_MALI_WHAT(width, height, draws, loads, targets) \
	(((uint32_t)(width) + 15) / 16 & 0xff) | (((uint32_t)(height) + 15) / 16 & 0xff) << 8 | \
	((draws) < 1023 ? (uint32_t)(draws) : 1023u) << 16 | (uint32_t)((loads) != 0) << 26 | ((uint32_t)(targets) & 15) << 28
#define HAKIOS_MALI_DRAWN       0x80000000u     /* with a surface's handle: the pass draws into it */
struct hakios_mali_give {
	struct hakios_mali_pass pass;
	uint64_t surfaces;                      /* where the handles of the surfaces it uses are, uint32_t each */
	uint32_t count;
	uint32_t what;                          /* for gpu_log=1: HAKIOS_MALI_WHAT, or 0 */
	uint64_t number;                        /* back: the pass's */
};

/*
 * Passes are numbered from 1, one after another, for each program: who gives several at once knows their numbers. They
 * are taken in order until one is refused; the call itself succeeds then too, and says how many were taken.
 */
#define HAKIOS_MALI_GIVES       64u             /* at most, in one call */
struct hakios_mali_give_all {
	uint64_t gives;                         /* where they are: struct hakios_mali_give each (its number is not written back) */
	uint32_t count;
	uint32_t taken;                         /* back */
	uint32_t result;                        /* back: why the next one was not taken */
	uint32_t reserved;
};

struct hakios_mali_wait {
	uint64_t pass, microseconds;
	uint32_t result;                        /* back: HAKIOS_MALI_DONE, _LATE or _FAILED */
	uint32_t reserved;
};
enum { HAKIOS_MALI_DONE, HAKIOS_MALI_LATE, HAKIOS_MALI_FAILED };

/* The page of its own that a program may read: how far its passes have got, without a call. */
struct hakios_mali_shown {
	uint64_t done;                          /* every pass up to this is over */
	uint64_t failed;                        /* the last that ended in a fault, 0: none */
};

#ifdef KERNEL
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mali_space;                              /* a program's: its GPU memory and its passes */

void hakios_mali_init(void);                    /* boot-arg mali=1 */
void hakios_mali_quiesce(void);
extern void HakiosMaliStart(void);              /* (BoardMali.cpp) called once the GPU works */
extern bool HakiosMaliDrawn(uint32_t ticket, uint64_t milliseconds);    /* (the same) a surface's `drawn`: is it over? */

bool hakios_mali_info(struct hakios_mali_info *info);   /* false: no GPU in this run, or no more */
bool hakios_mali_coherent(void);                /* it sees the processors' caches, in memory mapped HAKIOS_MALI_SHARED */

/* first: its passes go before every other program's (the window server) */
struct mali_space *hakios_mali_space_new(int pid, const char *name, bool first, volatile struct hakios_mali_shown *shown);
void hakios_mali_space_end(struct mali_space *space);   /* no more passes: waits for what runs, what waits is dropped */
void hakios_mali_space_free(struct mali_space *space);  /* ended first, if it was not; nobody may be waiting in it */

/* GPU memory: an address (0: none left), then its pages, then hakios_mali_mapped() once for all of them */
uint64_t hakios_mali_address(struct mali_space *space, uint64_t size, uint32_t flags);
void hakios_mali_address_free(struct mali_space *space, uint64_t address, uint64_t size);
bool hakios_mali_map(struct mali_space *space, uint64_t address, uint64_t physical, uint64_t size, uint32_t flags);
void hakios_mali_mapped(struct mali_space *space, uint64_t address, uint64_t size);
void hakios_mali_unmap(struct mali_space *space, uint64_t address, uint64_t size);

/* a pass that begins only when these of other programs are over: they draw what it reads */
#define HAKIOS_MALI_OTHERS      4
struct hakios_mali_other {
	struct mali_space *space;
	uint64_t pass;
};
/* shown_over: how often what the pass draws into has been shown and has left the panel again: its pixels are held back until
 * that is `shows`, HELD_MS at most (NULL: nothing to wait for; it stays there until the pass is over) */
uint64_t hakios_mali_submit(struct mali_space *space, const struct hakios_mali_pass *pass, const struct hakios_mali_other *others,
    unsigned count, volatile const uint32_t *shown_over, uint32_t shows, uint32_t what);        /* its number; 0: not taken */
int hakios_mali_wait(struct mali_space *space, uint64_t pass, uint64_t microseconds);
uint64_t hakios_mali_done(struct mali_space *space);
uint64_t hakios_mali_given(struct mali_space *space);

#ifdef __cplusplus
}
#endif
#endif /* KERNEL */

#endif /* _SYS_HAKIOS_MALI_H_ */

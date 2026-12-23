/*
 * /dev/hakios-drop: files a computer sends over the cable while Darwin runs. The USB port is the loader's (it answers the
 * computer's commands from its own core, arch/arm64/boot/src/drop.c); it puts what comes into a box of memory, a piece at a
 * time, and here a program reads the pieces, and writes a few words that the computer is shown. What the pieces are is
 * between the computer's program and that one (tools/app-installer, components/installer).
 *
 *   read        the piece that is there, or what of it fits; 0 bytes: none came for some seconds
 *   write       at most DROP_WORDS characters: how it goes
 *
 * One program at a time has it open; while none has, the loader refuses pieces.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "drop_box.h"
#include "log.h"

extern uint64_t kvtophys(vm_offset_t va);

#define BOX_MOST                (4u << 20)
#define BOX_LEAST               (256u << 10)
#define NOTHING_MS              5000            /* a read that finds nothing for this long says so */
#define QUICK_MS                2               /* how often it looks while pieces come, and for a while after */
#define SLOW_MS                 250
#define QUICK_FOR_MS            3000

static LCK_GRP_DECLARE(drop_group, "hakios-drop");
static LCK_MTX_DECLARE(drop_lock, &drop_group);
static uint8_t *box;                            /* made when it is first opened, and kept */
static uint32_t box_size;
static uint64_t taken;                          /* how much of the piece in it has been read */
static uint64_t last_piece;                     /* when it was read, ms */
static bool is_open;

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static bool
make_box(void)
{
	vm_offset_t memory = 0;

	/* one piece of physical memory: the loader knows no other. (Late in a run a big one may not be left.) */
	for (uint32_t size = BOX_MOST; box == NULL && size >= BOX_LEAST; size /= 2) {
		if (kmem_alloc_contig(kernel_map, &memory, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			box = (uint8_t *)memory;
			box_size = size;
		}
	}
	return box != NULL;
}

static int
drop_open(__unused dev_t dev, __unused int flags, __unused int type, __unused proc_t p)
{
	int error = 0;

	lck_mtx_lock(&drop_lock);
	if (is_open) {
		error = EBUSY;
	} else if (!make_box()) {
		error = ENOMEM;
	} else {
		is_open = true;
		taken = 0;
		loader_drop_say("ready");
		loader_drop_open(kvtophys((vm_offset_t)box), box_size);
	}
	lck_mtx_unlock(&drop_lock);
	return error;
}

static int
drop_close(__unused dev_t dev, __unused int flags, __unused int type, __unused proc_t p)
{
	lck_mtx_lock(&drop_lock);
	loader_drop_open(0, 0);
	is_open = false;
	lck_mtx_unlock(&drop_lock);
	return 0;
}

static int
drop_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	const uint64_t began = now_ms();
	uint64_t full, bytes;
	int error = 0;

	lck_mtx_lock(&drop_lock);
	while ((full = loader_drop_full()) == 0) {
		const uint64_t now = now_ms(), ms = now - last_piece < QUICK_FOR_MS ? QUICK_MS : SLOW_MS;
		struct timespec ts = { 0, (long)(ms * NSEC_PER_MSEC) };

		if (now - began >= NOTHING_MS) {
			break;
		}
		error = msleep(&taken, &drop_lock, PZERO | PCATCH, "hakios-drop", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			break;
		}
		error = 0;
	}
	/* (the loader's number: no more than the box has, whatever it says) */
	full = MIN(full, box_size);
	bytes = full > taken ? MIN(full - taken, (uint64_t)MAX(uio_resid(uio), 0)) : 0;
	if (error == 0 && bytes != 0) {
		error = uiomove((caddr_t)(box + taken), (int)bytes, uio);
		taken += error == 0 ? bytes : 0;
	}
	if (full != 0) {
		last_piece = now_ms();
		if (taken >= full) {
			taken = 0;
			loader_drop_taken();
		}
	}
	lck_mtx_unlock(&drop_lock);
	return error;
}

static int
drop_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char words[DROP_WORDS + 1] = { 0 };
	const int bytes = (int)MIN(uio_resid(uio), DROP_WORDS);
	int error;

	if (bytes <= 0) {
		return 0;
	}
	error = uiomove((caddr_t)words, bytes, uio);
	if (error != 0) {
		return error;
	}
	for (int i = 0; i < bytes; i++) {
		/* (one line of the loader's protocol) */
		words[i] = words[i] == 0 || words[i] == '\n' ? 0 : words[i] < ' ' || words[i] > '~' ? '?' : words[i];
	}
	uio_setresid(uio, 0);
	lck_mtx_lock(&drop_lock);
	loader_drop_say(words);
	lck_mtx_unlock(&drop_lock);
	return 0;
}

static const struct cdevsw drop_cdevsw = {
	.d_open = drop_open, .d_close = drop_close, .d_read = drop_read, .d_write = drop_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void hakios_drop_init(void);
void
hakios_drop_init(void)
{
	const int major = cdevsw_add(-1, &drop_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-drop") == NULL) {
		hakios_say("drop: no /dev/hakios-drop: a computer cannot send files\n");
	}
}

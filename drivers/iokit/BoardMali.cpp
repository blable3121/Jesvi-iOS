/*
 * HakiosMali: the Mali GPU of an Exynos phone, for programs to draw with. The requests are include/board/mali.h's, the
 * driver is bsd/dev/board/mali.c.
 *
 * A program that opens the service has a GPU address space of its own: it reaches its own buffers and nothing of another
 * program's. A buffer is new memory, memory the program has already, or an IOSurface's. One given back is kept until every
 * pass given before that is over.
 *
 * A surface's `drawn` is the pass that last draws into it. Passes are numbered per program and surfaces belong to many,
 * so it is a ticket: a number of all programs', and in gTickets whose pass it stands for. A pass that names a surface
 * another program is still drawing into begins once that is over: the window server's, with an application's picture.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniIOSurface.h"
#include "../../bsd/sys/board/mali.h"

extern "C" void flush_dcache64(addr64_t address, unsigned count, int phys);
extern "C" void loader_log_line(const char *line);

#define BUFFER_MAX              (2ull << 30)
#define BUFFERS_MOST            65536u
#define SURFACES_MOST           1024u           /* named with one pass */
#define TICKETS                 1024u
#define CLEAN_AGAIN_MS          16              /* as BoardGPU.cpp's GPU_PUSH_AGAIN_MS, which says why */

class HakiosMali : public IOService
{
	OSDeclareDefaultStructors(HakiosMali);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMali, IOService);

struct mali_buffer {
	IOMemoryDescriptor *    memory;         /* NULL: a free place */
	IOMemoryMap *           map;            /* the program's view of new memory */
	MiniIOSurface *         surface;
	uint8_t *               kernel;         /* a surface's pixels, to take them out of the cache; NULL: never in it */
	uint64_t                address, size;  /* whole pages of the GPU's */
	uint64_t                last;           /* given back: gone once this pass is over */
	uint64_t                cleaned;        /* when */
	uint32_t                seed;           /* the surface's then */
	uint32_t                next;           /* of the free places, or of those given back: a handle, 0: the last */
	bool                    wired;          /* (prepare() was called here) */
	bool                    given_back;
};

class HakiosMaliUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosMaliUserClient);

	task_t                          fTask;
	struct mali_space *             fSpace;
	IOBufferMemoryDescriptor *      fShown;         /* struct hakios_mali_shown, the driver's to write */
	IOMemoryMap *                   fShownMap;
	IOLock *                        fLock;          /* the buffers */
	const char * volatile           fAt;            /* what the call that has fLock is at, for one that waits long for it */
	struct mali_buffer *            fBuffers;       /* handle n is fBuffers[n - 1] */
	uint32_t                        fRoom, fFree, fGone;
	uint32_t                        fCalls;         /* under way (gMaliLock) */
	bool                            fClosed;        /* no more of them (gMaliLock) */
	uint32_t                        fRefused;       /* how many buffers, for the log */

	void end(void);
	IOReturn place(const struct mali_buffer * b, uint32_t * handle);
	bool enter(struct mali_buffer * b, uint64_t from, uint64_t bytes, uint64_t shift, uint32_t flags);
	void drop(struct mali_buffer * b);
	void reap(void);
	IOReturn open(struct hakios_mali_open * ask);
	IOReturn buffer(struct hakios_mali_buffer * ask);
	IOReturn giveBack(uint32_t handle);
	IOReturn give(struct hakios_mali_give * ask);
	IOReturn giveAll(struct hakios_mali_give_all * ask);
	void ready(struct mali_buffer * b);
	void await(uint32_t ticket, struct hakios_mali_other * others, HakiosMaliUserClient ** clients, unsigned * count);

public:
	bool begin(void);                               /* (gMaliLock held) false: closed */
	void finish(void);
	bool over(uint64_t pass, uint64_t us) const { return hakios_mali_wait(fSpace, pass, us) != HAKIOS_MALI_LATE; }

	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMaliUserClient, IOUserClient);

static IOLock * gMaliLock;                      /* the tickets, and which clients are closed. Taken last */
static struct {
	uint32_t                number;
	HakiosMaliUserClient *  client;         /* NULL: over */
	uint64_t                pass;
} gTickets[TICKETS];
static uint32_t gTicket;

/* ---- the service ------------------------------------------------------------------------------------------------- */

bool
HakiosMali::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosMaliUserClient");
	setName("HakiosMali");
	registerService();
	return true;
}

void
HakiosMaliStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosMali * gpu = OSTypeAlloc(HakiosMali);

	gMaliLock = IOLockAlloc();
	if (gMaliLock == NULL || gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		IOLog("HakiosMali: cannot create the service\n");
	} else if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosMali: the service did not start\n");
	}
	OSSafeReleaseNULL(gpu);
}

/* ---- tickets ------------------------------------------------------------------------------------------------------ */

/* A ticket for a pass. The place it is written to is one whose pass is over: a ticket that is not found is over, then. */
static uint32_t
newTicket(HakiosMaliUserClient * client, uint64_t pass)
{
	uint32_t n = 0;

	IOLockLock(gMaliLock);
	for (unsigned tried = 0; tried < TICKETS; tried++) {
		n = ++gTicket != 0 ? gTicket : ++gTicket;
		if (gTickets[n % TICKETS].client == NULL || gTickets[n % TICKETS].client->over(gTickets[n % TICKETS].pass, 0)) {
			break;
		}
	}
	/* (1024 passes that draw into surfaces, all still to be drawn: one is taken for over too early, and seen half drawn) */
	gTickets[n % TICKETS].number = n;
	gTickets[n % TICKETS].client = client;
	gTickets[n % TICKETS].pass = pass;
	IOLockUnlock(gMaliLock);
	return n;
}

/* Whose pass a ticket stands for, and which: the client stays until its finish(). NULL: it is over. */
static HakiosMaliUserClient *
ofTicket(uint32_t ticket, uint64_t * pass)
{
	HakiosMaliUserClient * client = NULL;

	if (ticket == 0 || gMaliLock == NULL) {
		return NULL;
	}
	IOLockLock(gMaliLock);
	if (gTickets[ticket % TICKETS].number == ticket) {
		client = gTickets[ticket % TICKETS].client;
		*pass = gTickets[ticket % TICKETS].pass;
	}
	if (client != NULL && !client->begin()) {
		client = NULL;
	}
	IOLockUnlock(gMaliLock);
	return client;
}

bool
HakiosMaliDrawn(uint32_t ticket, uint64_t milliseconds)
{
	uint64_t pass = 0;
	HakiosMaliUserClient * client = ofTicket(ticket, &pass);
	bool done = true;

	if (client != NULL) {
		done = client->over(pass, milliseconds * 1000);
		client->finish();
	}
	return done;
}

/* ---- a program comes and goes ------------------------------------------------------------------------------------- */

bool
HakiosMaliUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

bool
HakiosMaliUserClient::start(IOService * provider)
{
	char name[32] = "";
	int pid = proc_selfpid();

	if (!IOUserClient::start(provider)) {
		return false;
	}
	/* (calls may be made side by side: a wait must not hold up another thread's pass) */
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanFalse);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);

	proc_name(pid, name, sizeof(name));
	fLock = IOLockAlloc();
	fShown = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, PAGE_SIZE,
	    PAGE_SIZE);
	if (fLock == NULL || fShown == NULL) {
		return false;
	}
	bzero(fShown->getBytesNoCopy(), PAGE_SIZE);
	fSpace = hakios_mali_space_new(pid, name, strcmp(name, "backboardd") == 0,
	    (volatile struct hakios_mali_shown *) fShown->getBytesNoCopy());
	return fSpace != NULL;
}

bool
HakiosMaliUserClient::begin(void)
{
	if (fClosed) {
		return false;
	}
	fCalls++;
	return true;
}

void
HakiosMaliUserClient::finish(void)
{
	IOLockLock(gMaliLock);
	if (--fCalls == 0 && fClosed) {
		IOLockWakeup(gMaliLock, &fCalls, false);
	}
	IOLockUnlock(gMaliLock);
}

/* The program's last pass is waited for, the calls under way end, and then nobody but this one is here. */
void
HakiosMaliUserClient::end(void)
{
	IOLockLock(gMaliLock);
	if (fClosed) {
		IOLockUnlock(gMaliLock);
		return;
	}
	fClosed = true;
	IOLockUnlock(gMaliLock);

	if (fSpace != NULL) {
		hakios_mali_space_end(fSpace);
	}
	IOLockLock(gMaliLock);
	while (fCalls != 0) {
		IOLockSleep(gMaliLock, &fCalls, THREAD_UNINT);
	}
	for (unsigned i = 0; i < TICKETS; i++) {
		if (gTickets[i].client == this) {
			gTickets[i].client = NULL;
		}
	}
	IOLockUnlock(gMaliLock);

	for (uint32_t i = 0; i < fRoom; i++) {
		if (fBuffers[i].memory != NULL) {
			drop(&fBuffers[i]);
		}
	}
	if (fSpace != NULL) {
		hakios_mali_space_free(fSpace);
		fSpace = NULL;
	}
}

IOReturn
HakiosMaliUserClient::clientClose(void)
{
	end();
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosMaliUserClient::free(void)
{
	if (gMaliLock != NULL) {
		end();                                  /* (one that did not start, or was never closed) */
	}
	if (fBuffers != NULL) {
		IODelete(fBuffers, struct mali_buffer, fRoom);
	}
	OSSafeReleaseNULL(fShownMap);
	OSSafeReleaseNULL(fShown);
	if (fLock != NULL) {
		IOLockFree(fLock);
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
	}
	IOUserClient::free();
}

/* ---- buffers ------------------------------------------------------------------------------------------------------ */

/*
 * Bytes [from, from + bytes) of a memory descriptor, wired, get addresses of the GPU's. The first byte is `shift` bytes into
 * the first of its pages.
 */
bool
HakiosMaliUserClient::enter(struct mali_buffer * b, uint64_t from, uint64_t bytes, uint64_t shift, uint32_t flags)
{
	bool good = true;

	flags |= hakios_mali_coherent() ? HAKIOS_MALI_SHARED : 0;
	b->size = (shift + bytes + 4095) & ~4095ull;
	b->address = hakios_mali_address(fSpace, b->size, flags);
	if (b->address == 0) {
		return false;
	}
	for (uint64_t at = 0; at < bytes && good;) {
		IOByteCount got = 0;
		addr64_t phys = b->memory->getPhysicalSegment((IOByteCount) (from + at), &got, kIOMemoryMapperNone);
		uint64_t to = b->address + shift + at, end = (to + MIN(got, bytes - at) + 4095) & ~4095ull;

		good = phys != 0 && got != 0 && ((phys ^ to) & 4095) == 0 &&
		    hakios_mali_map(fSpace, to & ~4095ull, phys & ~4095ull, end - (to & ~4095ull), flags);
		at += got;
	}
	hakios_mali_mapped(fSpace, b->address, b->size);
	if (!good) {
		hakios_mali_unmap(fSpace, b->address, b->size);
		hakios_mali_address_free(fSpace, b->address, b->size);
		b->address = 0;
	}
	return good;
}

/* What a buffer has is given back: all of it, or as much as there was before something failed. */
void
HakiosMaliUserClient::drop(struct mali_buffer * b)
{
	if (b->address != 0) {
		hakios_mali_unmap(fSpace, b->address, b->size);
		hakios_mali_address_free(fSpace, b->address, b->size);
	}
	OSSafeReleaseNULL(b->map);
	if (b->memory != NULL) {
		if (b->wired) {
			b->memory->complete();
		}
		b->memory->release();
	}
	if (b->surface != NULL) {
		MiniIOSurfaceDrop(b->surface);
	}
	bzero(b, sizeof(*b));
}

/* Of the buffers given back, those no pass can be using any more (fLock held). */
void
HakiosMaliUserClient::reap(void)
{
	const uint64_t done = fGone != 0 ? hakios_mali_done(fSpace) : 0;

	for (uint32_t * link = &fGone; *link != 0;) {
		const uint32_t handle = *link;
		struct mali_buffer * b = &fBuffers[handle - 1];

		if (b->last > done) {
			link = &b->next;
			continue;
		}
		*link = b->next;
		drop(b);
		b->next = fFree;
		fFree = handle;
	}
}

IOReturn
HakiosMaliUserClient::place(const struct mali_buffer * b, uint32_t * handle)
{
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(fLock);
	reap();
	if (fFree == 0) {
		const uint32_t room = fRoom != 0 ? 2 * fRoom : 256;
		struct mali_buffer * more = room <= BUFFERS_MOST ? IONewZero(struct mali_buffer, room) : NULL;

		if (more != NULL) {
			if (fBuffers != NULL) {
				memcpy(more, fBuffers, sizeof(*more) * fRoom);
				IODelete(fBuffers, struct mali_buffer, fRoom);
			}
			for (uint32_t i = fRoom; i < room; i++) {
				more[i].next = i + 1 < room ? i + 2 : 0;
			}
			fFree = fRoom + 1;
			fBuffers = more;
			fRoom = room;
		}
	}
	if (fFree != 0) {
		*handle = fFree;
		fFree = fBuffers[*handle - 1].next;
		fBuffers[*handle - 1] = *b;
	} else {
		ret = kIOReturnNoResources;
	}
	IOLockUnlock(fLock);
	return ret;
}

/* New memory: all zeros; if the GPU does not see the caches in none, and written past them by the program */
static IOMemoryDescriptor *
newMemory(uint64_t size)
{
	IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(NULL,
	    kIODirectionInOut | kIOMemoryPageable | (hakios_mali_coherent() ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
	IOMemoryMap * view;

	if (memory != NULL && memory->prepare() != kIOReturnSuccess) {
		OSSafeReleaseNULL(memory);
	}
	view = memory != NULL ? memory->map(kIOMapAnywhere | kIOMapDefaultCache) : NULL;
	if (view != NULL) {
		bzero((void *) view->getVirtualAddress(), (size_t) size);
		if (!hakios_mali_coherent()) {
			flush_dcache64(view->getVirtualAddress(), (unsigned) size, FALSE);
		}
		view->release();
	} else if (memory != NULL) {
		memory->complete();
		OSSafeReleaseNULL(memory);
	}
	return memory;
}

IOReturn
HakiosMaliUserClient::buffer(struct hakios_mali_buffer * ask)
{
	uint64_t from = 0, bytes = 0, shift = 0;
	struct mali_buffer b;
	IOReturn ret = kIOReturnNoMemory;

	bzero(&b, sizeof(b));
	if ((ask->flags & ~(HAKIOS_MALI_READ_ONLY | HAKIOS_MALI_CODE)) != 0) {
		return kIOReturnBadArgument;
	}
	if (ask->kind != HAKIOS_MALI_SURFACE) {
		if (ask->size == 0 || ask->size > BUFFER_MAX) {
			return kIOReturnBadArgument;
		}
		bytes = round_page_64(ask->size);
	}
	switch (ask->kind) {
	case HAKIOS_MALI_NEW:
		b.memory = newMemory(bytes);
		b.wired = b.memory != NULL;
		b.map = b.wired ? b.memory->createMappingInTask(fTask, 0, kIOMapAnywhere |
		    (hakios_mali_coherent() ? kIOMapDefaultCache : kIOMapWriteCombineCache)) : NULL;
		if (b.map == NULL) {
			goto no;
		}
		ask->memory = b.map->getAddress();
		break;
	case HAKIOS_MALI_OWN:
		if ((ask->memory & PAGE_MASK) != 0 || ask->memory + bytes < bytes) {
			return kIOReturnBadArgument;
		}
		/* (pages the program may only read are only read by the GPU) */
		for (int pass = 0; pass < 2 && !b.wired; pass++) {
			b.memory = IOMemoryDescriptor::withAddressRange(ask->memory, bytes, pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
			b.wired = b.memory != NULL && (ret = b.memory->prepare()) == kIOReturnSuccess;
			if (!b.wired) {
				OSSafeReleaseNULL(b.memory);
			} else if (pass == 1) {
				ask->flags |= HAKIOS_MALI_READ_ONLY;
			}
		}
		if (!b.wired) {
			goto no;
		}
		break;
	case HAKIOS_MALI_SURFACE:
		b.surface = MiniIOSurfaceCopy((uint32_t) ask->memory);
		if (b.surface == NULL) {
			return kIOReturnNotFound;
		}
		bytes = b.surface->info.allocSize;
		if (b.surface->client == NULL) {
			b.memory = b.surface->memory;           /* (the page of the surface's state is before its pixels) */
			b.kernel = b.surface->kbase + PAGE_SIZE;
			from = PAGE_SIZE;
			bytes = round_page_64(bytes);
		} else if (b.surface->snapshot != NULL) {
			b.memory = b.surface->snapshot;         /* (write-combined: MiniIOSurface.h says what it is for) */
			(void) b.surface->refreshSnapshot();
		} else {
			b.memory = b.surface->client;
			b.kernel = b.surface->kpixels;
			shift = b.surface->clientAddress & 4095;
			ask->flags |= b.surface->clientReadOnly ? HAKIOS_MALI_READ_ONLY : 0;
		}
		b.memory->retain();
		if (bytes == 0 || bytes > BUFFER_MAX) {
			goto no;
		}
		break;
	default:
		return kIOReturnBadArgument;
	}
	ret = kIOReturnNoMemory;
	if (!enter(&b, from, bytes, shift, ask->flags) || (ret = place(&b, &ask->handle)) != kIOReturnSuccess) {
		goto no;
	}
	ask->address = b.address + shift;
	ask->size = bytes;
	return kIOReturnSuccess;
no:
	drop(&b);
	if (fRefused++ < 8) {
		IOLog("HakiosMali: pid %d: no buffer of kind %u, %llu bytes: %#x\n", proc_selfpid(), ask->kind, bytes, ret);
	}
	return ret;
}

IOReturn
HakiosMaliUserClient::giveBack(uint32_t handle)
{
	IOReturn ret = kIOReturnBadArgument;

	/* (nobody is in a hurry here: what holds the lock for seconds is said) */
	for (unsigned ms = 0; !IOLockTryLock(fLock); ms++) {
		if (ms == 3000) {
			const char * at = fAt;

			char line[200];

			snprintf(line, sizeof(line), "HakiosMali: pid %d: its lock is not free for 3 s: %s; given %llu, over %llu\n", proc_selfpid(), at != NULL ? at : "?",
			    (unsigned long long) hakios_mali_given(fSpace), (unsigned long long) hakios_mali_done(fSpace));
			loader_log_line(line);
		}
		IOSleep(1);
	}
	fAt = "giving back a buffer";
	if (handle != 0 && handle <= fRoom && fBuffers[handle - 1].memory != NULL && !fBuffers[handle - 1].given_back) {
		struct mali_buffer * b = &fBuffers[handle - 1];

		b->given_back = true;
		b->last = hakios_mali_given(fSpace);
		b->next = fGone;
		fGone = handle;
		reap();
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(fLock);
	return ret;
}

/* ---- passes ------------------------------------------------------------------------------------------------------- */

/*
 * A surface is made ready for a pass (fLock held). If the pass draws into it, the display is not copying it to the panel
 * any more. What a processor's cache holds of it is in memory and out of the cache: when its seed says that somebody has
 * written it, and every CLEAN_AGAIN_MS in any case, as not everybody says so.
 */
void
HakiosMaliUserClient::ready(struct mali_buffer * b)
{
	const uint64_t now = mach_absolute_time();
	const uint32_t seed = b->surface->shared()->seed;
	uint64_t again;

	nanoseconds_to_absolutetime(CLEAN_AGAIN_MS * NSEC_PER_MSEC, &again);
	if (b->memory == b->surface->snapshot) {
		(void) b->surface->refreshSnapshot();
	} else if (hakios_mali_coherent()) {
		;                                       /* (the GPU finds it wherever it is) */
	} else if (seed != b->seed || b->cleaned == 0 || now - b->cleaned >= again) {
		flush_dcache64((addr64_t) (uintptr_t) b->kernel, b->surface->info.allocSize, FALSE);
		b->seed = seed;
		b->cleaned = now;
	}
}

/* What a surface's ticket stands for joins what a pass waits for, if it is another program's and not over. */
void
HakiosMaliUserClient::await(uint32_t ticket, struct hakios_mali_other * others, HakiosMaliUserClient ** clients, unsigned * count)
{
	uint64_t pass = 0;
	HakiosMaliUserClient * client = ofTicket(ticket, &pass);
	unsigned i = 0;

	if (client == NULL) {
		return;
	}
	if (client != this && !client->over(pass, 0)) {
		while (i < *count && clients[i] != client) {
			i++;
		}
		if (i < *count) {
			others[i].pass = MAX(others[i].pass, pass);
		} else if (i < HAKIOS_MALI_OTHERS) {
			clients[i] = client;
			others[i].space = client->fSpace;
			others[i].pass = pass;
			*count = i + 1;
			return;                         /* (it stays until the pass is given: give()) */
		} else {
			(void) client->over(pass, 1000000);     /* (more programs than a pass has room for) */
		}
	}
	client->finish();
}

IOReturn
HakiosMaliUserClient::give(struct hakios_mali_give * ask)
{
	struct hakios_mali_other others[HAKIOS_MALI_OTHERS];
	HakiosMaliUserClient * clients[HAKIOS_MALI_OTHERS];
	unsigned waits = 0;
	uint32_t few[32], * handles = few, ticket = 0;
	volatile const uint32_t * over = NULL;          /* (of a picture that waits for the panel or is on it, if the pass draws into it) */
	uint32_t shows = 0;
	IOReturn ret = kIOReturnSuccess;

	if (ask->count > SURFACES_MOST) {
		return kIOReturnBadArgument;
	}
	if (ask->count > sizeof(few) / sizeof(few[0]) && (handles = IONewData(uint32_t, ask->count)) == NULL) {
		return kIOReturnNoMemory;
	}
	if (ask->count != 0 && copyin((user_addr_t) ask->surfaces, handles, ask->count * sizeof(*handles)) != 0) {
		if (handles != few) {
			IODeleteData(handles, uint32_t, ask->count);
		}
		return kIOReturnVMError;
	}
	IOLockLock(fLock);
	for (uint32_t i = 0; i < ask->count && ret == kIOReturnSuccess; i++) {
		const uint32_t handle = handles[i] & ~HAKIOS_MALI_DRAWN;

		if (handle == 0 || handle > fRoom || fBuffers[handle - 1].surface == NULL || fBuffers[handle - 1].given_back) {
			ret = kIOReturnBadArgument;
		} else {
			fAt = "looking who else draws into a picture";
			await(fBuffers[handle - 1].surface->drawn, others, clients, &waits);
			fAt = "making a picture ready";
			ready(&fBuffers[handle - 1]);
			MiniIOSurface * s = fBuffers[handle - 1].surface;

			if ((handles[i] & HAKIOS_MALI_DRAWN) && (int32_t) (s->showsOver - s->showsAsked) < 0) {
				over = &s->showsOver;
				shows = s->showsAsked;
			}
		}
	}
	fAt = "giving the pass";
	if (ret == kIOReturnSuccess) {
		ask->number = hakios_mali_submit(fSpace, &ask->pass, others, waits, over, shows, ask->what);
		ret = ask->number != 0 ? kIOReturnSuccess : kIOReturnNotReady;
	}
	for (unsigned i = 0; i < waits; i++) {
		clients[i]->finish();
	}
	for (uint32_t i = 0; i < ask->count && ret == kIOReturnSuccess; i++) {
		if (handles[i] & HAKIOS_MALI_DRAWN) {
			ticket = ticket != 0 ? ticket : newTicket(this, ask->number);
			fBuffers[(handles[i] & ~HAKIOS_MALI_DRAWN) - 1].surface->drawn = ticket;
		}
	}
	fAt = "taking back buffers after a pass";
	reap();
	IOLockUnlock(fLock);
	if (handles != few) {
		IODeleteData(handles, uint32_t, ask->count);
	}
	return ret;
}

/* Several passes in one call: a picture of the window server has 30 to 60, and the calls alone took it a millisecond. */
IOReturn
HakiosMaliUserClient::giveAll(struct hakios_mali_give_all * ask)
{
	IOReturn ret = kIOReturnSuccess;

	if (ask->count > HAKIOS_MALI_GIVES) {
		return kIOReturnBadArgument;
	}
	for (ask->taken = 0; ask->taken < ask->count; ask->taken++) {
		struct hakios_mali_give one;

		if (copyin((user_addr_t) (ask->gives + ask->taken * sizeof(one)), &one, sizeof(one)) != 0) {
			ret = kIOReturnVMError;
			break;
		}
		if ((ret = give(&one)) != kIOReturnSuccess) {
			break;
		}
	}
	ask->result = (uint32_t) ret;
	return kIOReturnSuccess;
}

/* ---- requests ----------------------------------------------------------------------------------------------------- */

IOReturn
HakiosMaliUserClient::open(struct hakios_mali_open * ask)
{
	if (!hakios_mali_info(&ask->info)) {
		return kIOReturnNotReady;
	}
	ask->flags = hakios_mali_coherent() ? HAKIOS_MALI_COHERENT : 0;
	IOLockLock(fLock);
	if (fShownMap == NULL) {
		fShownMap = fShown->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	}
	ask->shown = fShownMap != NULL ? fShownMap->getAddress() : 0;
	IOLockUnlock(fLock);
	return ask->shown != 0 ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn
HakiosMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	/* (in the order of the selectors: OPEN, BUFFER, FREE, GIVE, WAIT, GIVE_ALL) */
	static const uint32_t sizes[] = {
		sizeof(struct hakios_mali_open), sizeof(struct hakios_mali_buffer), sizeof(struct hakios_mali_buffer),
		sizeof(struct hakios_mali_give), sizeof(struct hakios_mali_wait), sizeof(struct hakios_mali_give_all),
	};
	union {
		struct hakios_mali_open open;
		struct hakios_mali_buffer buffer;
		struct hakios_mali_give give;
		struct hakios_mali_wait wait;
		struct hakios_mali_give_all all;
	} r;
	IOReturn ret;
	bool mine;

	if (selector >= sizeof(sizes) / sizeof(sizes[0])) {
		return kIOReturnUnsupported;
	}
	if (selector != HAKIOS_MALI_OPEN && (args->structureInput == NULL || args->structureInputSize != sizes[selector])) {
		return kIOReturnBadArgument;
	}
	bzero(&r, sizeof(r));
	if (selector != HAKIOS_MALI_OPEN) {
		memcpy(&r, args->structureInput, sizes[selector]);
	}
	IOLockLock(gMaliLock);
	mine = begin();
	IOLockUnlock(gMaliLock);
	if (!mine) {
		return kIOReturnNotOpen;
	}
	switch (selector) {
	case HAKIOS_MALI_OPEN:
		ret = open(&r.open);
		break;
	case HAKIOS_MALI_BUFFER:
		ret = buffer(&r.buffer);
		break;
	case HAKIOS_MALI_FREE:
		ret = giveBack(r.buffer.handle);
		break;
	case HAKIOS_MALI_GIVE:
		ret = give(&r.give);
		break;
	case HAKIOS_MALI_GIVE_ALL:
		ret = giveAll(&r.all);
		break;
	default:
		/* (a pass that was never given is never over) */
		ret = r.wait.pass <= hakios_mali_given(fSpace) ? kIOReturnSuccess : kIOReturnBadArgument;
		if (ret == kIOReturnSuccess) {
			r.wait.result = (uint32_t) hakios_mali_wait(fSpace, r.wait.pass, r.wait.microseconds);
		}
		break;
	}
	finish();
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		args->structureOutputSize = MIN(args->structureOutputSize, sizes[selector]);
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}

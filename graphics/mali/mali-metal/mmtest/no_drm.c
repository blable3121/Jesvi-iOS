/* SPDX-License-Identifier: MIT */
/* mmtest on the Linux host: no StarbiteMali, so starbite-drm's calls all answer "no device" (the phone build links
 * the real starbite-drm instead; tools/ios27/metal2/mk-mmtest.sh). --backend fake and --reference work here. */
#include <errno.h>

#include "../src/iokit.h"
#include "xf86drm.h"

#ifndef __APPLE__ /* no IOKit either: no service answers */
void *IOServiceMatching(const char *name) { return (void *)name; }
io_service_t IOServiceGetMatchingService(mach_port_t port, void *matching) { return (void)port, (void)matching, 0; }
kern_return_t IOServiceOpen(io_service_t s, mach_port_t t, uint32_t type, io_connect_t *c) { return (void)s, (void)t, (void)type, *c = 0, -1; }
kern_return_t IOServiceClose(io_connect_t c) { return (void)c, 0; }
kern_return_t IOObjectRelease(io_object_t o) { return (void)o, 0; }
kern_return_t
IOConnectCallStructMethod(io_connect_t c, uint32_t selector, const void *in, size_t in_size, void *out, size_t *out_size)
{
   return (void)c, (void)selector, (void)in, (void)in_size, (void)out, (void)out_size, -1;
}
#endif

int
drmOpenWithType(const char *name, const char *busid, int type)
{
   (void)name, (void)busid, (void)type;
   errno = ENODEV;
   return -1;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   (void)fd, (void)request, (void)arg;
   errno = ENODEV;
   return -1;
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
   (void)fd, (void)handle;
   errno = ENODEV;
   return -1;
}

int
starbite_drm_import_host(int fd, void *addr, uint64_t size, uint32_t *handle)
{
   (void)fd, (void)addr, (void)size, (void)handle;
   errno = ENODEV;
   return -1;
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   (void)fd, (void)flags, (void)handle;
   errno = ENODEV;
   return -1;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
   (void)fd, (void)handle;
   errno = ENODEV;
   return -1;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
               uint32_t *first_signaled)
{
   (void)fd, (void)handles, (void)num_handles, (void)timeout_nsec, (void)flags, (void)first_signaled;
   errno = ENODEV;
   return -1;
}

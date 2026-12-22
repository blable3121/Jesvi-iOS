/* SPDX-License-Identifier: MIT */
/* What hakios_gpu.c calls of IOKit. Elsewhere than on Apple's systems the tests answer (tests/test_hakios.c). */
#ifndef MM_IOKIT_H
#define MM_IOKIT_H
#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#else
#include <stddef.h>
#include <stdint.h>
typedef int kern_return_t;
typedef unsigned io_object_t, io_service_t, io_connect_t, mach_port_t;
#define kIOMainPortDefault 0u
#define mach_task_self() 0u
void *IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t port, void *matching);
kern_return_t IOServiceOpen(io_service_t service, mach_port_t task, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallStructMethod(io_connect_t connect, uint32_t selector, const void *in, size_t in_size, void *out,
                                        size_t *out_size);
#endif
#endif

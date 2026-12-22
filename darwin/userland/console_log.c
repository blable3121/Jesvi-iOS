/*
 * libhakios-console.dylib: the standard error of the program it is inserted into goes to the console,
 * so into the loader's log. An application started by RunningBoard (PosterBoard, an extension) has it
 * on /dev/null, and with OS_ACTIVITY_DT_MODE=1 (boot-arg exec_env, kernel patch 0010) its os_log goes
 * there. Inserted by name: CONSOLE_LOG="NAME ..." darwin/userland/root26-darwin.sh.
 *
 * Boot-arg oslog_of=WORD: what the framework whose path ends in WORD hands to os_log in that program is
 * written there instead, whatever its level. iOS keeps Debug and Info off by the logging preferences, which
 * a program in the applications' sandbox does not see changed. The first OSLOG_FIRST of each message,
 * then one of OSLOG_EVERY: a sensor's messages come hundreds of times a second.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <os/log.h>
#include <ptrauth.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define OSLOG_FIRST     3
#define OSLOG_EVERY     400

static _Atomic(uintptr_t) from, to;     /* the framework's code */
static char wanted[64];

/* The framework may be loaded after this library: looked for at each image that comes. */
static void
image_came(const struct mach_header *header, intptr_t slide __attribute__((unused)))
{
	Dl_info where;
	unsigned long size = 0;
	size_t have;

	if (dladdr(header, &where) == 0 || where.dli_fname == NULL || (have = strlen(where.dli_fname)) < strlen(wanted) ||
	    strcmp(where.dli_fname + have - strlen(wanted), wanted) != 0 ||
	    getsegmentdata((const struct mach_header_64 *)header, "__TEXT", &size) == NULL) {
		return;
	}
	atomic_store(&to, (uintptr_t)header + size);
	atomic_store(&from, (uintptr_t)header);
}

static int
of_the_framework(const void *address)
{
	const uintptr_t a = (uintptr_t)ptrauth_strip(address, ptrauth_key_return_address);

	return a >= atomic_load(&from) && a < atomic_load(&to);
}

/* Is this message, by its format's address, to be written now? */
static int
its_turn(const char *format)
{
	static struct {
		_Atomic(const char *) format;
		atomic_uint times;
	} seen[512];
	unsigned int at = (unsigned int)((uintptr_t)format >> 2) % 512;

	for (unsigned int i = 0; i < 512; i++, at = (at + 1) % 512) {
		const char *none = NULL;

		if (atomic_load(&seen[at].format) == format || atomic_compare_exchange_strong(&seen[at].format, &none, format) ||
		    none == format) {
			const unsigned int n = atomic_fetch_add(&seen[at].times, 1);

			return n < OSLOG_FIRST || n % OSLOG_EVERY == 0;
		}
	}
	return 0;
}

/* The arguments as os_log packs them: two bytes, then for each one its kind, its size and itself. */
static void
write_message(const char *format, const uint8_t *arguments, uint32_t size)
{
	char line[900];
	int used = snprintf(line, sizeof(line), "oslog %s: %.300s |", getprogname(), format);

	for (uint32_t at = 2; arguments != NULL && at + 2 <= size && used > 0 && used < (int)sizeof(line) - 80;) {
		const uint8_t kind = arguments[at] >> 4, bytes = arguments[at + 1];
		const uint8_t *value = arguments + at + 2;

		if (at + 2 + bytes > size) {
			break;
		}
		if (kind == 2 && bytes == 8) {
			const char *text;

			memcpy(&text, value, 8);
			used += snprintf(line + used, sizeof(line) - used, " \"%.60s\"", text != NULL ? text : "(null)");
		} else if (bytes == 8) {
			double real;
			int64_t whole;

			memcpy(&real, value, 8);
			memcpy(&whole, value, 8);
			if (whole > -1000000 && whole < 1000000) {
				used += snprintf(line + used, sizeof(line) - used, " %lld", whole);
			} else {
				used += snprintf(line + used, sizeof(line) - used, " %.6g", real);
			}
		} else if (bytes == 4) {
			int32_t whole;

			memcpy(&whole, value, 4);
			used += snprintf(line + used, sizeof(line) - used, " %d", whole);
		} else {
			used += snprintf(line + used, sizeof(line) - used, " (%u bytes)", bytes);
		}
		at += 2u + bytes;
	}
	if (used > (int)sizeof(line) - 2) {
		used = (int)sizeof(line) - 2;
	}
	line[used++] = '\n';
	(void)write(2, line, (size_t)used);
}

extern void _os_log_impl(void *dso, os_log_t log, os_log_type_t type, const char *format, uint8_t *arguments, uint32_t size);

static bool
listened_type_enabled(os_log_t log __attribute__((unused)), os_log_type_t type __attribute__((unused)))
{
	return of_the_framework(__builtin_return_address(0));
}

static void
listened_impl(void *dso __attribute__((unused)), os_log_t log __attribute__((unused)), os_log_type_t type __attribute__((unused)),
    const char *format, uint8_t *arguments, uint32_t size)
{
	if (format != NULL && of_the_framework(format) && its_turn(format)) {
		write_message(format, arguments, size);
	}
}

/*
 * The first four words of a function made a jump to another one. The shared cache's images call each other
 * straight, not through a pointer, so dyld's interposing does not see it; and what else the program logs is
 * lost while it is listened to.
 */
static int
made_a_jump(const void *function, const void *target)
{
	uint32_t *at = (uint32_t *)ptrauth_strip(function, ptrauth_key_function_pointer);
	const uint64_t there = (uint64_t)ptrauth_strip(target, ptrauth_key_function_pointer);
	const vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	const vm_size_t size = (((vm_address_t)at + 16 + vm_page_size - 1) & ~(vm_address_t)(vm_page_size - 1)) - page;
	const uint32_t jump[4] = { 0x58000050 /* ldr x16, .+8 */, 0xd61f0200 /* br x16 */, (uint32_t)there, (uint32_t)(there >> 32) };

	if (vm_protect(mach_task_self(), page, size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return 0;
	}
	memcpy(at, jump, sizeof(jump));
	if (vm_protect(mach_task_self(), page, size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
		return 0;
	}
	sys_icache_invalidate(at, sizeof(jump));
	return 1;
}

__attribute__((constructor)) static void
stderr_to_console(void)
{
	char arguments[1024] = "";
	const char *word;
	size_t size = sizeof(arguments) - 1;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0 && fd != 2) {
		dup2(fd, 2);
		close(fd);
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && (word = strstr(arguments, "oslog_of=")) != NULL &&
	    sscanf(word + sizeof("oslog_of=") - 1, "%63s", wanted) == 1) {
		_dyld_register_func_for_add_image(image_came);
		dprintf(2, "oslog %s: %s is listened to: %d %d\n", getprogname(), wanted,
		    made_a_jump((const void *)_os_log_impl, (const void *)listened_impl),
		    made_a_jump((const void *)os_log_type_enabled, (const void *)listened_type_enabled));
	}
}

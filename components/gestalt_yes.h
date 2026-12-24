/*
 * MobileGestalt's yes to a few questions, in the process a library is put into (from components/island): it answers for Apple's
 * hardware, and this phone has the thing asked for all the same.
 *
 * The callers in the dyld shared cache are bound to libMobileGestalt directly, where __interpose does not reach. So
 * MGGetBoolAnswer and MGCopyAnswer themselves are made to branch here (ldr x16, #8; br x16; the address), and every other key
 * is answered by MGCopyAnswerWithError(key, NULL, NULL), which does what MGCopyAnswer does (24B119).
 *
 * One library of a process does this: SpringBoard's is the island's.
 *
 * Before this file: say(), and GESTALT_YES, the keys as an initializer.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>

extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error) __attribute__((weak_import));

static bool
gestalt_yes(CFStringRef key)
{
	const CFStringRef yes[] = GESTALT_YES;
	static bool told[sizeof(yes) / sizeof(yes[0])];

	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID()) {
		return false;
	}
	for (size_t i = 0; i < sizeof(yes) / sizeof(yes[0]); i++) {
		if (CFEqual(key, yes[i])) {
			if (!told[i]) {
				char name[64] = "?", line[128];

				told[i] = true;
				(void)CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
				snprintf(line, sizeof(line), "hakios: gestalt: %s: %s -> yes\n", getprogname(), name);
				say(line);
			}
			return true;
		}
	}
	return false;
}

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	CFTypeRef answer;
	bool yes;

	if (gestalt_yes(key)) {
		return true;
	}
	answer = MGCopyAnswerWithError(key, NULL, NULL);
	yes = answer != NULL && answer == kCFBooleanTrue;
	if (answer != NULL) {
		CFRelease(answer);
	}
	return yes;
}

static CFTypeRef
our_MGCopyAnswer(CFStringRef key)
{
	if (gestalt_yes(key)) {
		return kCFBooleanTrue;   /* (a constant: the caller's CFRelease of it does nothing) */
	}
	return MGCopyAnswerWithError(key, NULL, NULL);
}

/* the function at NAME made to branch to TO: its first four words, made writable as a copy of the page */
static bool
branch(const char *name, const void *to)
{
	void *at = dlsym(RTLD_DEFAULT, name);
	uint64_t where, target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };   /* ldr x16, #8; br x16 */
	vm_address_t page;
	vm_size_t len;
	char line[160];

	if (at == NULL) {
		snprintf(line, sizeof(line), "hakios: gestalt: no %s: left alone\n", name);
		say(line);
		return false;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		snprintf(line, sizeof(line), "hakios: gestalt: %s not writable: left alone\n", name);
		say(line);
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
}


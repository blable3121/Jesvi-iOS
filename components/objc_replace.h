/*
 * For the libraries that are put into the system's programs: a class's methods replaced, but only where they are the ones
 * known here (their names, what they take and return). SAY_WHO, a string, says whose lines they are.
 */
#pragma once

#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void say(const char *format, ...) __printflike(1, 2);
static void
say(const char *format, ...)
{
	va_list list_of;

	va_start(list_of, format);
	printf("hakios: " SAY_WHO ": ");
	vprintf(format, list_of);
	printf("\n");
	fflush(stdout);
	va_end(list_of);
}

struct method {
	const char *name, *types;               /* what it returns, then each argument: a letter each */
	IMP with;
	void *old;
};

/* Whether CLASS has M, with the arguments known here. */
static bool
is_as_known(Class class, const struct method *m)
{
	Method method = class_getInstanceMethod(class, sel_registerName(m->name));
	char has[64] = "", *type;
	unsigned n;

	if (method == NULL) {
		say("no -[%s %s]", class_getName(class), m->name);
		return false;
	}
	type = method_copyReturnType(method);
	has[0] = type[0];
	free(type);
	n = method_getNumberOfArguments(method);
	for (unsigned i = 2; i < n && i < sizeof(has); i++) {   /* (after self and _cmd) */
		type = method_copyArgumentType(method, i);
		has[i - 1] = type[0];
		free(type);
	}
	if (strcmp(has, m->types) != 0) {
		say("-[%s %s] is \"%s\", not \"%s\": left alone", class_getName(class), m->name, has, m->types);
		return false;
	}
	return true;
}

/* All COUNT methods of CLASS replaced, or none. */
static bool
replace(Class class, const struct method *m, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		if (!is_as_known(class, &m[i])) {
			return false;
		}
	}
	for (unsigned i = 0; i < count; i++) {
		Method method = class_getInstanceMethod(class, sel_registerName(m[i].name));

		*(IMP *)m[i].old = method_getImplementation(method);    /* (there before anybody can call the new one) */
		(void)method_setImplementation(method, m[i].with);
	}
	return true;
}

/*
 * Entitlement queries for the AMFI stand-in (see miniamfi.c).
 *
 * The kernel asks AMFI whether a process holds an entitlement: a key in the
 * property list that is part of the program's code signature. The real kext
 * answers from its own validated copy. Here the list embedded in the
 * signature of the running program is read directly; nothing vouches for it,
 * in keeping with a kernel that checks no signatures at all. A program
 * without a signature has no entitlements.
 */

#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSUnserialize.h>
#include <kern/cs_blobs.h>
#include <mach/kern_return.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <string.h>

extern "C" {
struct proc;
int cs_entitlements_blob_get(struct proc *p, void **out_start, size_t *out_length);

kern_return_t miniamfi_entitlement_boolean(struct proc *proc, const char *name);
kern_return_t miniamfi_entitlement_string(struct proc *proc, const char *name, const char *value);
kern_return_t miniamfi_entitlement_object(struct proc *proc, const char *name, void **object);
kern_return_t miniamfi_entitlement_present(struct proc *proc, const char *name);
}

/*
 * The lists parsed before, by their text. A program asks for its entitlements at every turn (a service opened, a port
 * looked up, a file outside its container), and SpringBoard's are a long piece of XML: parsed each time, they were a good
 * part of its time while iOS starts. A list is found by the whole of its text, so it is right whatever became of the program
 * it was read from; the least lately used one goes when there is no room. Nobody changes a dictionary given out.
 */
#define KEPT_LISTS      192
static struct kept {
	char *text;                     /* NULL: free */
	size_t length;
	OSDictionary *list;
	uint64_t used;
} kept_lists[KEPT_LISTS];
static uint64_t kept_turn;
static LCK_GRP_DECLARE(kept_group, "miniamfi");
static LCK_MTX_DECLARE(kept_lock, &kept_group);

/* the list of this text, retained, or NULL */
static OSDictionary *
kept_find(const uint8_t *text, size_t length)
{
	OSDictionary *found = NULL;

	lck_mtx_lock(&kept_lock);
	for (unsigned int i = 0; i < KEPT_LISTS && found == NULL; i++) {
		struct kept *k = &kept_lists[i];

		if (k->text != NULL && k->length == length && memcmp(k->text, text, length) == 0) {
			k->used = ++kept_turn;
			found = k->list;
			found->retain();
		}
	}
	lck_mtx_unlock(&kept_lock);
	return found;
}

/* TEXT (LENGTH bytes and a zero, from kalloc_data) and its list kept; the text is this function's from here on */
static void
kept_add(char *text, size_t length, OSDictionary *list)
{
	struct kept *place = &kept_lists[0], old;

	list->retain();
	lck_mtx_lock(&kept_lock);
	for (unsigned int i = 0; i < KEPT_LISTS && place->text != NULL; i++) {
		if (kept_lists[i].text == NULL || kept_lists[i].used < place->used) {
			place = &kept_lists[i];
		}
	}
	old = *place;
	place->text = text;
	place->length = length;
	place->list = list;
	place->used = ++kept_turn;
	lck_mtx_unlock(&kept_lock);
	if (old.text != NULL) {
		kfree_data(old.text, old.length + 1);
		old.list->release();
	}
}

/* The entitlements of a process as a dictionary, or NULL; the caller releases it, and changes nothing in it. */
static OSDictionary *
copy_entitlements(struct proc *proc)
{
	void *start = NULL;
	size_t length = 0, text_length;
	OSObject *parsed;
	OSDictionary *dict;
	char *text;

	if (proc == NULL || cs_entitlements_blob_get(proc, &start, &length) != 0 || start == NULL ||
	    length <= sizeof(CS_GenericBlob)) {
		return NULL;
	}
	/*
	 * The blob is a header followed by the text of an XML property list.
	 * The parser wants that text terminated, which in the blob it is not.
	 */
	text_length = length - sizeof(CS_GenericBlob);
	dict = kept_find(((const CS_GenericBlob *)start)->data, text_length);
	if (dict != NULL) {
		return dict;
	}
	text = (char *)kalloc_data(text_length + 1, Z_WAITOK);
	if (text == NULL) {
		return NULL;
	}
	memcpy(text, ((const CS_GenericBlob *)start)->data, text_length);
	text[text_length] = '\0';
	parsed = OSUnserializeXML(text, NULL);

	dict = OSDynamicCast(OSDictionary, parsed);
	if (dict != NULL) {
		kept_add(text, text_length, dict);
		return dict;
	}
	kfree_data(text, text_length + 1);
	if (parsed != NULL) {
		parsed->release();
	}
	return dict;
}

kern_return_t
miniamfi_entitlement_boolean(struct proc *proc, const char *name)
{
	OSDictionary *entitlements = copy_entitlements(proc);
	kern_return_t result = KERN_NOT_FOUND;

	if (entitlements != NULL) {
		if (entitlements->getObject(name) == kOSBooleanTrue) {
			result = KERN_SUCCESS;
		}
		entitlements->release();
	}
	return result;
}

/* True if the entitlement is that string, or an array that contains it. */
kern_return_t
miniamfi_entitlement_string(struct proc *proc, const char *name, const char *value)
{
	OSDictionary *entitlements = copy_entitlements(proc);
	kern_return_t result = KERN_NOT_FOUND;

	if (entitlements != NULL) {
		OSObject *object = entitlements->getObject(name);
		OSString *string = OSDynamicCast(OSString, object);
		OSArray *array = OSDynamicCast(OSArray, object);

		if (string != NULL && string->isEqualTo(value)) {
			result = KERN_SUCCESS;
		}
		for (unsigned int i = 0; array != NULL && i < array->getCount(); i++) {
			string = OSDynamicCast(OSString, array->getObject(i));
			if (string != NULL && string->isEqualTo(value)) {
				result = KERN_SUCCESS;
			}
		}
		entitlements->release();
	}
	return result;
}

/* The value itself, retained, as IOKit wants it. */
kern_return_t
miniamfi_entitlement_object(struct proc *proc, const char *name, void **object)
{
	OSDictionary *entitlements = copy_entitlements(proc);
	OSObject *value = NULL;

	if (entitlements != NULL) {
		value = entitlements->getObject(name);
		if (value != NULL) {
			value->retain();
		}
		entitlements->release();
	}
	*object = value;
	return value != NULL ? KERN_SUCCESS : KERN_NOT_FOUND;
}

/* True if the entitlement is there at all, with any value but false. */
kern_return_t
miniamfi_entitlement_present(struct proc *proc, const char *name)
{
	OSDictionary *entitlements = copy_entitlements(proc);
	kern_return_t result = KERN_NOT_FOUND;

	if (entitlements != NULL) {
		OSObject *value = entitlements->getObject(name);

		if (value != NULL && value != kOSBooleanFalse) {
			result = KERN_SUCCESS;
		}
		entitlements->release();
	}
	return result;
}

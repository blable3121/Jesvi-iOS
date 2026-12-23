/*
 * wifipw_test: what wifid does with a network's password when Settings joins it, done here the same
 * way: MobileWiFi's WiFiSecuritySetPassword() into the keychain, WiFiSecurityCopyPassword() back
 * (what Auto-Join asks before it joins a known network on its own), WiFiSecurityRemovePassword()
 * (what "Forget This Network" does). The network is a made-up one ("hakios-wifipw-test") with a
 * made-up password, neither printed in full. Signed with wifipw_test.entitlements: wifid's name
 * and its right to the system keychain, as the keychain answers a program by those.
 * MobileWiFi's own os_log lines ("__WiFiSecuritySetPassword:[...] Error result -25291") say the
 * keychain's answer; they are printed on the console as well (OS_ACTIVITY_DT_MODE).
 *
 * "wifipw_test keep": whether that lasts over a restart. The made-up password is read back; when it is not there it is
 * put there, for the next start to find. And how much wifid has kept, in numbers alone: the networks in its list of
 * known ones, and the passwords in the keychain under its service name (looked up without their secrets).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SSID	CFSTR("hakios-wifipw-test")
#define SECRET	CFSTR("not-a-real-password")

static CFStringRef (*copy_password)(CFStringRef ssid);

static void
read_back(const char *when)
{
	CFStringRef pw = copy_password(SSID);

	printf("wifipw_test: %s: WiFiSecurityCopyPassword: %s\n", when,
	    pw == NULL ? "nothing" : CFEqual(pw, SECRET) ? "THE SAME PASSWORD" : "another password");
	if (pw != NULL)
		CFRelease(pw);
}

/* A property list from FILE, or NULL */
static CFPropertyListRef
list_of(const char *file, const struct stat *st)
{
	FILE *f = fopen(file, "r");
	UInt8 *bytes = f != NULL ? malloc((size_t)st->st_size + 1) : NULL;
	size_t n = bytes != NULL ? fread(bytes, 1, (size_t)st->st_size, f) : 0;
	CFDataRef data = n != 0 ? CFDataCreate(NULL, bytes, (CFIndex)n) : NULL;
	CFPropertyListRef list = data != NULL ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;

	if (data != NULL)
		CFRelease(data);
	free(bytes);
	if (f != NULL)
		fclose(f);
	return list;
}

/* Every file of DIR that has to do with Wi-Fi: its name, size and age */
static void
wifi_files(const char *dir)
{
	DIR *d = opendir(dir);
	struct dirent *e;

	while (d != NULL && (e = readdir(d)) != NULL) {
		char path[1024];
		struct stat st;

		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (strcasestr(e->d_name, "wifi") != NULL && stat(path, &st) == 0)
			printf("wifipw_test: %s: %lld bytes, user %d, written %ld s ago\n", path, (long long)st.st_size, (int)st.st_uid,
			    (long)(time(NULL) - st.st_mtime));
	}
	if (d != NULL)
		closedir(d);
}

static void
kept(void)
{
	static const char *const lists[] = {
		"/private/var/preferences/com.apple.wifi.known-networks.plist",
		"/private/var/preferences/SystemConfiguration/com.apple.wifi.plist",
		"/private/var/preferences/SystemConfiguration/com.apple.wifi-private-mac-networks.plist",
	};
	static const char *const chains[] = { "/private/var/Keychains/keychain-2.db", "/private/var/Keychains/keychain-2.db-wal" };
	CFMutableDictionaryRef q;
	CFTypeRef found = NULL;
	OSStatus status;
	struct stat st;

	for (unsigned i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
		CFPropertyListRef list = NULL;
		CFIndex n = -1;

		if (stat(lists[i], &st) != 0) {
			printf("wifipw_test: %s: not there\n", strrchr(lists[i], '/') + 1);
			continue;
		}
		list = list_of(lists[i], &st);
		if (list != NULL && CFGetTypeID(list) == CFDictionaryGetTypeID())
			n = CFDictionaryGetCount(list);
		printf("wifipw_test: %s: %lld bytes, written %ld s ago, %ld entries\n", strrchr(lists[i], '/') + 1,
		    (long long)st.st_size, (long)(time(NULL) - st.st_mtime), (long)n);
		if (list != NULL)
			CFRelease(list);
	}
	wifi_files("/private/var/preferences");
	wifi_files("/private/var/preferences/SystemConfiguration");
	wifi_files("/private/var/root/Library/Preferences");
	wifi_files("/private/var/mobile/Library/Preferences");
	for (unsigned i = 0; i < sizeof(chains) / sizeof(chains[0]); i++) {
		if (stat(chains[i], &st) == 0)
			printf("wifipw_test: %s: %lld bytes, written %ld s ago\n", strrchr(chains[i], '/') + 1, (long long)st.st_size,
			    (long)(time(NULL) - st.st_mtime));
		else
			printf("wifipw_test: %s: not there\n", strrchr(chains[i], '/') + 1);
	}
	q = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
	CFDictionarySetValue(q, kSecAttrService, CFSTR("AirPort"));
	CFDictionarySetValue(q, kSecAttrSynchronizable, kSecAttrSynchronizableAny);
	CFDictionarySetValue(q, kSecReturnAttributes, kCFBooleanTrue);
	CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitAll);
	status = SecItemCopyMatching(q, &found);
	printf("wifipw_test: passwords of networks in the keychain: %ld (%d), the made-up one counted\n",
	    found != NULL && CFGetTypeID(found) == CFArrayGetTypeID() ? (long)CFArrayGetCount(found) : 0l, (int)status);
	if (found != NULL)
		CFRelease(found);
	CFRelease(q);
}

int
main(int argc, char **argv)
{
	void *mw;
	Boolean (*set_password)(CFStringRef ssid, CFStringRef password);
	Boolean (*remove_password)(CFStringRef ssid);
	CFMutableDictionaryRef q;
	CFTypeRef attrs = NULL;
	OSStatus status;

	if (getenv("OS_ACTIVITY_DT_MODE") == NULL) {
		/* os_log decides where it prints when the process starts */
		setenv("OS_ACTIVITY_DT_MODE", "YES", 1);
		execv(argv[0], argv);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	mw = dlopen("/System/Library/PrivateFrameworks/MobileWiFi.framework/MobileWiFi", RTLD_NOW);
	set_password = mw ? dlsym(mw, "WiFiSecuritySetPassword") : NULL;
	copy_password = mw ? dlsym(mw, "WiFiSecurityCopyPassword") : NULL;
	remove_password = mw ? dlsym(mw, "WiFiSecurityRemovePassword") : NULL;
	if (set_password == NULL || copy_password == NULL || remove_password == NULL) {
		printf("wifipw_test: MobileWiFi or its functions not found: %s\n", dlerror());
		return 1;
	}
	if (argc > 1 && strcmp(argv[1], "keep") == 0) {
		CFStringRef pw = copy_password(SSID);

		printf("wifipw_test: keep: %s\n", pw == NULL ? "nothing from an earlier start" :
		    CFEqual(pw, SECRET) ? "THE SAME PASSWORD, kept from an earlier start" : "another password");
		if (pw != NULL)
			CFRelease(pw);
		else
			printf("wifipw_test: keep: put there for the next start: %s\n", set_password(SSID, SECRET) ? "yes" : "NO");
		read_back("keep, now");
		kept();
		return 0;
	}
	read_back("before");
	printf("wifipw_test: WiFiSecuritySetPassword: %s\n", set_password(SSID, SECRET) ? "yes" : "NO");
	read_back("after");

	/* the item itself, as the keychain has it: wifid's service name, the network's name for account */
	q = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
	CFDictionarySetValue(q, kSecAttrService, CFSTR("AirPort"));
	CFDictionarySetValue(q, kSecAttrAccount, SSID);
	CFDictionarySetValue(q, kSecAttrSynchronizable, kSecAttrSynchronizableAny);
	CFDictionarySetValue(q, kSecReturnAttributes, kCFBooleanTrue);
	status = SecItemCopyMatching(q, &attrs);
	printf("wifipw_test: the item (service AirPort): %d\n", (int)status);
	if (attrs != NULL && CFGetTypeID(attrs) == CFDictionaryGetTypeID()) {
		CFTypeRef group = CFDictionaryGetValue(attrs, kSecAttrAccessGroup);
		CFTypeRef cls = CFDictionaryGetValue(attrs, kSecAttrAccessible);
		CFTypeRef sync = CFDictionaryGetValue(attrs, kSecAttrSynchronizable);
		char g[64] = "?", c[16] = "?";

		if (group != NULL && CFGetTypeID(group) == CFStringGetTypeID())
			CFStringGetCString(group, g, sizeof(g), kCFStringEncodingUTF8);
		if (cls != NULL && CFGetTypeID(cls) == CFStringGetTypeID())
			CFStringGetCString(cls, c, sizeof(c), kCFStringEncodingUTF8);
		printf("wifipw_test: its access group %s, protection class %s, synchronizable %s\n", g, c,
		    sync == NULL ? "?" : CFEqual(sync, kCFBooleanTrue) ? "yes" : "no");
	}
	if (attrs != NULL)
		CFRelease(attrs);
	CFRelease(q);

	printf("wifipw_test: WiFiSecurityRemovePassword: %s\n", remove_password(SSID) ? "yes" : "NO");
	read_back("after removing");
	return 0;
}

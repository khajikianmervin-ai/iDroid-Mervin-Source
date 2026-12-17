// SPDX-License-Identifier: GPL-3.0-or-later
// A tracking speed one process sets is what another reads back, as the Trackpad settings do.
// For a Mac: a phone has no trackpad, nor a speed for one.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static io_service_t hid_system(void) {
    return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));
}

static int speed(void) {
    io_service_t s = hid_system();
    CFDictionaryRef all = IORegistryEntryCreateCFProperty(s, CFSTR("HIDParameters"), NULL, 0);
    int v = -1;
    CFNumberRef n = all ? CFDictionaryGetValue(all, CFSTR("HIDTrackpadAcceleration")) : NULL;
    if (n) CFNumberGetValue(n, kCFNumberIntType, &v);
    if (all) CFRelease(all);
    IOObjectRelease(s);
    return v;
}

static int set_speed(int v) {
    io_service_t s = hid_system();
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &v);
    // By name: the iOS SDK, which builds the guest tests, marks it unavailable.
    kern_return_t (*set)(io_registry_entry_t, CFStringRef, CFTypeRef) = dlsym(RTLD_DEFAULT, "IORegistryEntrySetCFProperty");
    kern_return_t r = set ? set(s, CFSTR("HIDTrackpadAcceleration"), n) : KERN_FAILURE;
    CFRelease(n);
    IOObjectRelease(s);
    return r;
}

int main(int argc, char **argv) {
    if (argc > 1) return set_speed(atoi(argv[1]));
    const int was = speed();
    if (was == -1 && access("/System/Library/CoreServices/Finder.app", F_OK) != 0) {
        printf("no trackpad here\ndone\n");
        return 0;
    }
    const int want[] = {0, 0x18000, was};
    for (int i = 0; i < 3; i++) {
        pid_t p = fork();
        if (p == 0) {
            char v[16];
            snprintf(v, sizeof v, "%d", want[i]);
            execl(argv[0], argv[0], v, NULL);
            _exit(127);
        }
        int st;
        waitpid(p, &st, 0);
        const int now = speed();
        if (st != 0 || now != want[i]) {
            printf("FAILED: set %d (status %#x), read %d\n", want[i], st, now);
            return 1;
        }
    }
    printf("done\n");
    return 0;
}

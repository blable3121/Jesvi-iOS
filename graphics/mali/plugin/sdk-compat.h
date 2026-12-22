// SPDX-License-Identifier: MIT
// What the front end takes from newer headers than iPhoneOS16.5.sdk's (theos'), which this port is built with.
#pragma once
#import <Metal/Metal.h>
#if __IPHONE_OS_VERSION_MAX_ALLOWED < 170000
// iOS 17 gave MTLArgumentAccess, now only an argument's, a name for bindings too, of the same values
typedef MTLArgumentAccess MTLBindingAccess;
#define MTLBindingAccessReadOnly  MTLArgumentAccessReadOnly
#define MTLBindingAccessReadWrite MTLArgumentAccessReadWrite
#define MTLBindingAccessWriteOnly MTLArgumentAccessWriteOnly
#endif

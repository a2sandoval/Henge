// Compatibility stub: the iOS 26 and 27 SDKs removed NSURLHandle.h, but their
// NSURL.h still imports it (NSURL.h:12), so any file importing Foundation
// fails with "'Foundation/NSURLHandle.h' file not found" (CI runs #2, #3, #4:
// Xcode 27.1 / iOS 27.1 SDK and Xcode 26.6 / iOS 26.5 SDK both hit it).
// Nothing in this project uses NSURLHandle — the class has been deprecated
// since Mac OS X 10.4 / iOS 2.0 — so this header only needs to exist and
// declare the class. Every other Foundation header still comes from the SDK:
// clang falls through to the SDK framework for headers this stub doesn't have.
// If Apple restores the header, delete ios/compat entirely.
#import <Foundation/NSObject.h>

NS_ASSUME_NONNULL_BEGIN

@interface NSURLHandle : NSObject
@end

NS_ASSUME_NONNULL_END

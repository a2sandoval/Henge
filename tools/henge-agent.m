// Runs inside macOS on a Henge virtual Mac, as a LaunchAgent. It keeps the clipboard in step with the device,
// keeps the shared folder mounted, and tells the Mac when a file arrives in the shared folder.
// It talks to host/share.c at 10.0.2.4, which only exists inside Henge.
#import <AppKit/AppKit.h>
#import <UserNotifications/UserNotifications.h>
#include <CoreServices/CoreServices.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define HOST "10.0.2.4"

static int send_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w <= 0) return -1;
        c += w, n -= (size_t)w;
    }
    return 0;
}

// One request on its own connection. A plain socket: the server is ours, and URLSession refuses plain HTTP.
static NSData *request(NSString *method, NSString *path, NSData *body, int *status, unsigned long *seq) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct timeval timeout = {.tv_sec = 40};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(80)};
    inet_pton(AF_INET, HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return nil;
    }
    NSString *head = [NSString stringWithFormat:@"%@ %@ HTTP/1.1\r\nHost: " HOST "\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n", method, path,
                                                (unsigned long)body.length];
    const char *text = head.UTF8String;
    if (send_all(fd, text, strlen(text)) != 0 || (body.length && send_all(fd, body.bytes, body.length) != 0)) {
        close(fd);
        return nil;
    }
    NSMutableData *all = [NSMutableData data];
    char piece[16384];
    for (;;) {
        ssize_t got = recv(fd, piece, sizeof piece, 0);
        if (got <= 0) break;
        [all appendBytes:piece length:(NSUInteger)got];
    }
    close(fd);
    NSRange end = [all rangeOfData:[NSData dataWithBytes:"\r\n\r\n" length:4] options:0 range:NSMakeRange(0, all.length)];
    if (end.location == NSNotFound) return nil;
    NSString *headers = [[NSString alloc] initWithData:[all subdataWithRange:NSMakeRange(0, end.location)] encoding:NSUTF8StringEncoding];
    if (sscanf(headers.UTF8String, "HTTP/1.1 %d", status) != 1) return nil;
    NSRange found = [headers rangeOfString:@"X-Henge-Seq: "];
    if (found.location != NSNotFound && seq) *seq = strtoul(headers.UTF8String + NSMaxRange(found), NULL, 10);
    NSUInteger start = NSMaxRange(end);
    return [all subdataWithRange:NSMakeRange(start, all.length - start)];
}

static NSInteger lastChange;

// The device's clipboard, as it changes. The server holds each request until there is something new.
static void followDevice(void) {
    unsigned long seq = 0;
    for (BOOL first = YES;; first = NO) {
        int status = 0;
        unsigned long now = seq;
        NSData *body = request(@"GET", [NSString stringWithFormat:@"/.henge/clipboard?since=%lu", first ? ULONG_MAX >> 1 : seq], nil, &status, &now);
        if (!body) {
            sleep(5);
            continue;
        }
        BOOL news = !first && status == 200 && now != seq;
        seq = now; // what the device had before this helper started isn't news
        if (!news) continue;
        NSString *text = [[NSString alloc] initWithData:body encoding:NSUTF8StringEncoding];
        if (!text) continue;
        dispatch_async(dispatch_get_main_queue(), ^{
            NSPasteboard *board = NSPasteboard.generalPasteboard;
            [board clearContents];
            [board setString:text forType:NSPasteboardTypeString];
            lastChange = board.changeCount;
        });
    }
}

// The Mac's clipboard goes to the device, unless the app that copied it marked it as secret.
static void checkClipboard(void) {
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    if (board.changeCount == lastChange) return;
    lastChange = board.changeCount;
    if ([board.types containsObject:@"org.nspasteboard.ConcealedType"]) return;
    NSString *text = [board stringForType:NSPasteboardTypeString];
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (!data.length) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        request(@"PUT", @"/.henge/clipboard", data, &status, NULL);
    });
}

static NSString *mountPoint(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Henge"]; }

// The shared folder, at ~/Henge. mount_webdav needs an empty folder it owns, and is a no-op failure if it is mounted.
static void keepMounted(void) {
    NSString *point = mountPoint();
    [NSFileManager.defaultManager createDirectoryAtPath:point withIntermediateDirectories:YES attributes:nil error:NULL];
    struct stat folder, parent;
    if (stat(point.fileSystemRepresentation, &folder) != 0 || stat(NSHomeDirectory().fileSystemRepresentation, &parent) != 0) return;
    if (folder.st_dev != parent.st_dev) return; // already something else's volume: mounted
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/sbin/mount_webdav"];
    task.arguments = @[ @"-S", @"-v", @"Henge", @"http://" HOST "/", point ];
    task.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    [task launchAndReturnError:NULL];
}

// The shared folder, watched for files arriving from the device (docs/sharing.md).
static NSMutableSet<NSString *> *knownNames;    // names present at the last poll
static NSMutableArray<NSString *> *pendingNames; // arrived, not yet notified
static NSTimer *notifyTimer;
static BOOL baselineDone;

// A notification, through the notification center when it will take one, else osascript. The center
// needs a bundle identity this bare binary may not carry, so the osascript path is real, not vestigial.
static void postViaOsascript(NSString *body) {
    // display notification takes an AppleScript string: escape backslash and quote.
    NSString *safe = [[body stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
        stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
    task.arguments = @[@"-e", [NSString stringWithFormat:@"display notification \"%@\" with title \"Henge\"", safe]];
    task.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    [task launchAndReturnError:NULL];
}

static void notifyArrived(NSArray<NSString *> *names) {
    NSString *body;
    if (names.count == 1) {
        body = [NSString stringWithFormat:@"“%@” arrived in the Shared folder", names[0]];
    } else if (names.count <= 3) {
        body = [NSString stringWithFormat:@"%@ arrived in the Shared folder", [names componentsJoinedByString:@", "]];
    } else {
        body = [NSString stringWithFormat:@"%lu files arrived in the Shared folder", (unsigned long)names.count];
    }
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
        if (settings.authorizationStatus == UNAuthorizationStatusDenied) {
            postViaOsascript(body);
            return;
        }
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = @"Henge";
        content.body = body;
        UNNotificationRequest *request = [UNNotificationRequest requestWithIdentifier:[NSUUID UUID].UUIDString
                                                                              content:content trigger:nil];
        [center addNotificationRequest:request withCompletionHandler:^(NSError *error) {
            if (error) postViaOsascript(body);
        }];
    }];
}

// Arrivals are coalesced: several files landing at once make one notification, a couple of seconds
// after the last one, so a burst of shares does not buzz the Mac repeatedly.
static void noteNewNames(NSArray<NSString *> *names) {
    for (NSString *name in names) {
        if ([name hasPrefix:@"."]) continue;
        if (![knownNames containsObject:name]) {
            [knownNames addObject:name];
            if (![pendingNames containsObject:name]) [pendingNames addObject:name];
        }
    }
    if (!pendingNames.count) return;
    [notifyTimer invalidate];
    notifyTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:NO block:^(NSTimer *timer) {
        (void)timer;
        NSArray *batch = [pendingNames copy];
        [pendingNames removeAllObjects];
        notifyArrived(batch);
    }];
}

static void fseventsCallback(ConstFSEventStreamRef stream, void *info, size_t count, void *paths,
                             const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)stream; (void)info; (void)ids;
    char **list = paths;
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    for (size_t i = 0; i < count; i++) {
        if (!(flags[i] & (kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRenamed))) continue;
        NSString *name = [NSString stringWithUTF8String:list[i]].lastPathComponent;
        if ([name hasPrefix:@"."]) continue;
        [names addObject:name];
    }
    if (names.count) dispatch_async(dispatch_get_main_queue(), ^{ noteNewNames(names); });
}

// A poll, because FSEvents may not fire for changes the server made to a WebDAV mount: the file
// arrives from the iPad, not through the guest's filesystem. The first listing after the mount
// appears is the baseline and notifies nothing.
static void pollSharedFolder(void) {
    NSString *point = mountPoint();
    NSArray<NSString *> *items = [NSFileManager.defaultManager contentsOfDirectoryAtPath:point error:NULL];
    if (!items) return; // not mounted yet
    NSSet<NSString *> *current = [NSSet setWithArray:items];
    if (!baselineDone) {
        knownNames = [current mutableCopy];
        baselineDone = YES;
        return;
    }
    NSMutableArray<NSString *> *fresh = [NSMutableArray array];
    for (NSString *name in current) {
        if (![knownNames containsObject:name]) [fresh addObject:name];
    }
    if (fresh.count) noteNewNames(fresh);
    knownNames = [current mutableCopy];
}

static void startSharedFolderWatcher(void) {
    knownNames = [NSMutableSet set];
    pendingNames = [NSMutableArray array];
    // Notification permission, asked once. If the person says no, arrivals fall back to osascript.
    [UNUserNotificationCenter.currentNotificationCenter
        requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound)
                      completionHandler:^(BOOL granted, NSError *error) { (void)granted; (void)error; }];
    FSEventStreamContext context = {0, NULL, NULL, NULL, NULL};
    FSEventStreamRef stream = FSEventStreamCreate(NULL, &fseventsCallback, &context,
                                                  (__bridge CFArrayRef)@[mountPoint()],
                                                  kFSEventStreamEventIdSinceNow, 1.0,
                                                  kFSEventStreamCreateFlagFileEvents);
    if (stream) {
        FSEventStreamScheduleWithRunLoop(stream, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        FSEventStreamStart(stream);
    }
    [NSTimer scheduledTimerWithTimeInterval:5.0 repeats:YES block:^(NSTimer *timer) {
        (void)timer;
        pollSharedFolder();
    }];
}

int main(void) {
    @autoreleasepool {
        lastChange = NSPasteboard.generalPasteboard.changeCount;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ followDevice(); });
        keepMounted();
        startSharedFolderWatcher();
        [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) { (void)timer; checkClipboard(); }];
        [NSTimer scheduledTimerWithTimeInterval:30 repeats:YES block:^(NSTimer *timer) { (void)timer; keepMounted(); }];
        [NSRunLoop.mainRunLoop run];
    }
    return 0;
}

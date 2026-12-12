// SPDX-License-Identifier: GPL-3.0-or-later

// Removable system apps the user deletes stay deleted (tiann/iDroid #403).
//
// On an iPhone the removable system apps (Home, Watch, iTunes Store, ...) live in bundle
// containers on the Data volume, and installd deletes the bundle when the user deletes the
// app. fwprep puts them in /Applications instead (stageSystemApps, tools/fwprep/data.go),
// which iOS sees on the read-only system volume: a delete takes the app out of
// LaunchServices and off the Home Screen, but the bundle stays, and the next boot registers
// it again. So this watches the apps of /Applications that LaunchServices had once the Home
// Screen was up: one it no longer has, twice at least kDeletedSettle apart and while no
// install of ours is under way, was deleted. Its bundle's name and identifier go into
// kDeletedApps, and before the next boot `fwprep job` moves the bundle out of /Applications
// (setAsideDeletedApps). Nothing here touches the bundle itself: iOS still runs.
//
// Included by idroid-installd.m after its LSApplicationWorkspace declaration.
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <notify.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString* const kDeletedApps = @"/private/var/idroid/deleted-system-apps";
static const int64_t kDeletedSettle = 5;    // seconds an app must stay missing
static const int64_t kDeletedPoll = 60;     // seconds between checks without a notification
static const NSUInteger kDeletedAtOnce = 8; // more missing at once: LaunchServices rebuilding

static dispatch_queue_t gDeletedQueue;
// Bundle identifier -> directory name in /Applications, of the apps being watched.
static NSMutableDictionary<NSString*, NSString*>* gWatchedApps;
// Bundle identifier -> when it was first seen missing.
static NSMutableDictionary<NSString*, NSDate*>* gMissingSince;
static NSString* gTransactions;

static NSString* deletedBundleIdentifier(NSString* dir) {
  NSData* data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"Info.plist"]];
  NSDictionary* info = data ? [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable
                                                                         format:NULL error:nil] : nil;
  id ident = [info isKindOfClass:NSDictionary.class] ? info[@"CFBundleIdentifier"] : nil;
  return [ident isKindOfClass:NSString.class] && [ident length] ? ident : nil;
}

// An install of ours rebuilds LaunchServices' database: apps can be missing meanwhile.
static BOOL deletedInstallsUnderway(void) {
  for (NSString* name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:gTransactions error:nil])
    if (![name hasPrefix:@"."]) return YES;
  return NO;
}

// The line for one app, once: NAME.app, a tab, its bundle identifier.
static void recordDeletedApp(NSString* name, NSString* ident) {
  NSString* line = [NSString stringWithFormat:@"%@\t%@\n", name, ident];
  NSString* had = [NSString stringWithContentsOfFile:kDeletedApps encoding:NSUTF8StringEncoding error:nil];
  if ([[had componentsSeparatedByString:@"\n"] containsObject:[line substringToIndex:line.length - 1]]) return;
  mkdir("/private/var/idroid", 0755);
  int fd = open(kDeletedApps.fileSystemRepresentation, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0644);
  const char* bytes = line.UTF8String;
  size_t n = strlen(bytes);
  BOOL written = fd >= 0 && write(fd, bytes, n) == (ssize_t)n;
  if (fd >= 0 && close(fd) != 0) written = NO;
  if (written)
    NSLog(@"%@ (%@) was deleted: its bundle leaves /Applications before the next boot", name, ident);
  else
    NSLog(@"%@: cannot record %@ as deleted: %s", kDeletedApps, ident, strerror(errno));
}

static void checkDeletedApps(void) {
  if (deletedInstallsUnderway()) {
    [gMissingSince removeAllObjects];
    return;
  }
  LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  NSMutableArray<NSString*>* missing = [NSMutableArray array];
  for (NSString* ident in gWatchedApps)
    if (![ws applicationIsInstalled:ident]) [missing addObject:ident];
  if (missing.count > kDeletedAtOnce) {
    NSLog(@"%lu apps of /Applications missing from LaunchServices at once: not taken as deleted",
          (unsigned long)missing.count);
    [gMissingSince removeAllObjects];
    return;
  }
  NSDate* now = [NSDate date];
  NSMutableDictionary<NSString*, NSDate*>* since = [NSMutableDictionary dictionary];
  BOOL waiting = NO;
  for (NSString* ident in missing) {
    NSDate* first = gMissingSince[ident] ?: now;
    if (-first.timeIntervalSinceNow < kDeletedSettle) {
      since[ident] = first;
      waiting = YES;
      continue;
    }
    NSString* name = gWatchedApps[ident];
    // Only the bundle that was there: its own identifier, still in /Applications.
    if ([deletedBundleIdentifier([@"/Applications" stringByAppendingPathComponent:name]) isEqual:ident])
      recordDeletedApp(name, ident);
    [gWatchedApps removeObjectForKey:ident];
  }
  gMissingSince = since;
  if (waiting)
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (kDeletedSettle + 1) * NSEC_PER_SEC), gDeletedQueue, ^{
      @autoreleasepool { checkDeletedApps(); }
    });
}

// The apps of /Applications LaunchServices has now, and from then on a check at each change
// of its apps, and every kDeletedPoll seconds in case a change is not announced.
static void beginWatchingDeletedApps(void) {
  if (gWatchedApps) return;
  LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  if (![ws respondsToSelector:@selector(applicationIsInstalled:)]) return;
  gWatchedApps = [NSMutableDictionary dictionary];
  gMissingSince = [NSMutableDictionary dictionary];
  for (NSString* name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@"/Applications" error:nil]) {
    @autoreleasepool {
      if (![name.pathExtension isEqual:@"app"] || [name hasPrefix:@"."]) continue;
      NSString* ident = deletedBundleIdentifier([@"/Applications" stringByAppendingPathComponent:name]);
      if (ident && !gWatchedApps[ident] && [ws applicationIsInstalled:ident]) gWatchedApps[ident] = name;
    }
  }
  NSLog(@"watching %lu apps of /Applications for deletion", (unsigned long)gWatchedApps.count);
  static int token;
  notify_register_dispatch("com.apple.LaunchServices.ApplicationsChanged", &token, gDeletedQueue, ^(int t) {
    (void)t;
    @autoreleasepool { checkDeletedApps(); }
  });
  static dispatch_source_t timer;
  timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gDeletedQueue);
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, kDeletedPoll * NSEC_PER_SEC),
                            kDeletedPoll * NSEC_PER_SEC, 5 * NSEC_PER_SEC);
  dispatch_source_set_event_handler(timer, ^{
    @autoreleasepool { checkDeletedApps(); }
  });
  dispatch_resume(timer);
}

// Once the Home Screen is up (LaunchServices has registered every app by then): now, if it
// already is (homeReady exists: this daemon started again), else at SpringBoard's word.
static void watchDeletedApps(NSString* transactions, const char* homeReady) {
  gTransactions = transactions;
  gDeletedQueue = dispatch_queue_create("dev.idroid.deleted-apps", DISPATCH_QUEUE_SERIAL);
  static int token;
  notify_register_dispatch("com.apple.springboard.finishedstartup", &token, gDeletedQueue, ^(int t) {
    (void)t;
    @autoreleasepool { beginWatchingDeletedApps(); }
  });
  if (access(homeReady, F_OK) == 0)
    dispatch_async(gDeletedQueue, ^{
      @autoreleasepool { beginWatchingDeletedApps(); }
    });
}

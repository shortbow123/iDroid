// SPDX-License-Identifier: GPL-3.0-or-later

// The wallpaper daemon: makes the image the Android side chose the Home Screen's wallpaper.
//
// The app (app/src/.../Wallpaper.java) writes the image, Android's own wallpaper or a
// picture its user chose, to /private/var/mobile/Media/iDroidWallpaper/image.jpg (as
// image.jpg.part, renamed when whole), then writes a byte to the FIFO .wake there. This
// daemon waits on that FIFO and shows an image it has not shown yet; also once the Home
// Screen is up, for one that came while iOS was not running. What it has shown it notes in
// `shown` there (the image's size and time), so the next boot does not set it again.
//
// How it is shown: iOS 27 keeps wallpapers as posters, PosterBoard's. The call is the one
// PosterBoardServices offers the rest of the system for it, PRSExternalSystemService's
// "update the Home Screen image of this Lock Screen poster" (Shortcuts' Set Wallpaper Photo
// action, ActionKit's WFSetWallpaperAction, sets its image through the same class). It gives
// the Lock Screen's poster a Home Screen image of its own and leaves the poster itself as it
// is. The interfaces below are that framework's: their names, and the entitlements beside
// this file, are read from the firmware's shared cache (24B156), where PRSServer checks them.
//
// The image is drawn by the Photos poster extension (PhotosPosterProvider.appex), which
// fwprep keeps out of launchd's job cache until an image waits here (tools/fwprep/launchd.go,
// ensureOwnJobs). A system booted without it cannot draw the image: this daemon then leaves
// it for the next boot, and the app offers to start iOS again (Wallpaper.needsRestart).
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <notify.h>
#include <sys/stat.h>
#include <unistd.h>

@interface PRSService : NSObject
// The poster the role shows now (a PRSPosterConfiguration), synchronously.
- (id)fetchActivePosterForRole:(NSString*)role error:(NSError**)error;
@end

@interface PRSExternalSystemService : NSObject
- (void)updateHomeScreenImageForLockScreenPoster:(id)poster
                                  withImageAtURL:(NSURL*)url
                                selectLockPoster:(BOOL)select
                                      completion:(void (^)(id result, NSError* error))completion;
@end

static NSString* const kDir = @"/private/var/mobile/Media/iDroidWallpaper";
static NSString* const kImage = @"/private/var/mobile/Media/iDroidWallpaper/image.jpg";
static NSString* const kShown = @"/private/var/mobile/Media/iDroidWallpaper/shown";
// What the installer daemon writes when SpringBoard has finished starting (idroid-installd.m).
static const char kHomeReady[] = "/private/var/idroid/home-ready";
static const char kServices[] = "/System/Library/PrivateFrameworks/PosterBoardServices.framework/PosterBoardServices";
static NSString* const kPhotosExtension = @"/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex";

// A new Data volume has no posters until PosterBoard has made its store, minutes into the
// first boot: an image is tried again every kRetry seconds, kTries times; then at the next
// wake or boot.
enum { kTries = 15, kRetry = 20, kTimeout = 120 };

static dispatch_queue_t q;    // everything below is its
static bool homeUp;           // SpringBoard has finished starting
static bool busy;             // an image is being shown
static uint64_t attempt;      // counts them: an answer to an earlier one is not this one's
static NSString* tried;       // the image the tries count
static int tries;

// What names an image: its size and time (as `shown` keeps it), or nil without one.
static NSString* stampOf(NSString* path) {
  struct stat st;
  if (stat(path.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) return nil;
  return [NSString stringWithFormat:@"%lld %lld.%09ld\n", (long long)st.st_size,
                                    (long long)st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec];
}

// Did launchd read the Photos poster extension's job at this boot? (fwprep writes the cache
// before a boot only, so the file is what launchd has.)
static bool photosExtensionLoaded(void) {
  static int loaded = -1;
  if (loaded < 0) {
    NSDictionary* cache = [NSDictionary dictionaryWithContentsOfFile:@"/System/Library/xpc/launchd.plist"];
    NSDictionary* extensions = cache[@"AppExtensions"];
    loaded = [extensions isKindOfClass:NSDictionary.class] && extensions[kPhotosExtension] != nil;
    if (!loaded) NSLog(@"this boot has no Photos poster extension: the wallpaper waits for the next one");
  }
  return loaded;
}

static void check(void);

// An attempt has ended: `why` says why it failed, nil that the image is shown.
static void finished(uint64_t n, NSString* stamp, NSString* why) {
  if (!busy || n != attempt) return;  // one that timed out before
  busy = false;
  if (!why) {
    NSError* err = nil;
    if (![stamp writeToFile:kShown atomically:YES encoding:NSUTF8StringEncoding error:&err])
      NSLog(@"%@: %@", kShown, err.localizedDescription);
    NSLog(@"the Home Screen shows the wallpaper");
    check();  // a newer one may have come meanwhile
    return;
  }
  NSLog(@"cannot show the wallpaper (try %d of %d): %@", tries, kTries, why);
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kRetry * NSEC_PER_SEC), q, ^{ check(); });
}

// Asks PosterBoard to show the image (not on q: the first call waits for PosterBoard).
static void show(uint64_t n, NSString* stamp) {
  void (^done)(NSString*) = ^(NSString* why) {
    dispatch_async(q, ^{ finished(n, stamp, why); });
  };
  @try {
    static void* services;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ services = dlopen(kServices, RTLD_NOW); });
    Class serviceClass = NSClassFromString(@"PRSService"), externalClass = NSClassFromString(@"PRSExternalSystemService");
    if (!serviceClass || !externalClass ||
        ![serviceClass instancesRespondToSelector:@selector(fetchActivePosterForRole:error:)] ||
        ![externalClass instancesRespondToSelector:@selector(updateHomeScreenImageForLockScreenPoster:withImageAtURL:selectLockPoster:completion:)]) {
      done(@"PosterBoardServices does not have the calls this needs");
      return;
    }
    // The role's name is the framework's own constant; its value in 24B156 otherwise.
    NSString* role = @"PRPosterRoleLockScreen";
    void** symbol = services ? dlsym(services, "PRSPosterRoleLockScreen") : NULL;
    if (symbol && *symbol) role = (__bridge NSString*)*symbol;

    NSError* err = nil;
    PRSService* service = [[serviceClass alloc] init];
    id poster = [service fetchActivePosterForRole:role error:&err];
    if (!poster) {
      done([NSString stringWithFormat:@"no Lock Screen poster yet (%@)", err.localizedDescription ?: @"none"]);
      return;
    }
    PRSExternalSystemService* external = [[externalClass alloc] init];
    [external updateHomeScreenImageForLockScreenPoster:poster
                                        withImageAtURL:[NSURL fileURLWithPath:kImage]
                                      selectLockPoster:NO
                                            completion:^(id result, NSError* error) {
      (void)result;
      (void)external;  // its connection lives until PosterBoard has answered
      done(error ? error.description : nil);
    }];
  } @catch (NSException* e) {
    done([NSString stringWithFormat:@"%@: %@", e.name, e.reason]);
  }
}

// Shows the image if there is one this system has not shown, and it can be now.
static void check(void) {
  if (!homeUp || busy) return;
  NSString* stamp = stampOf(kImage);
  if (!stamp) return;
  NSString* shown = [NSString stringWithContentsOfFile:kShown encoding:NSUTF8StringEncoding error:nil];
  if ([stamp isEqualToString:shown]) return;
  if (![stamp isEqualToString:tried]) {
    tried = stamp;
    tries = 0;
  }
  if (tries >= kTries || !photosExtensionLoaded()) return;
  tries++;
  busy = true;
  uint64_t n = ++attempt;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    @autoreleasepool {
      show(n, stamp);
    }
  });
  // PosterBoard may never answer: the attempt ends then, so that a later image is not stuck behind it.
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kTimeout * NSEC_PER_SEC), q, ^{
    finished(n, stamp, @"PosterBoard did not answer");
  });
}

int main(void) {
  @autoreleasepool {
    q = dispatch_queue_create("dev.idroid.wallpaperd", DISPATCH_QUEUE_SERIAL);
    [NSFileManager.defaultManager createDirectoryAtPath:kDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* wake = [kDir stringByAppendingPathComponent:@".wake"];
    struct stat st;
    if (lstat(wake.fileSystemRepresentation, &st) != 0 || !S_ISFIFO(st.st_mode)) {
      unlink(wake.fileSystemRepresentation);
      mkfifo(wake.fileSystemRepresentation, 0666);
    }
    static int token;
    notify_register_dispatch("com.apple.springboard.finishedstartup", &token, q, ^(int t) {
      (void)t;
      homeUp = true;
      check();
    });
    dispatch_async(q, ^{
      if (access(kHomeReady, F_OK) == 0) homeUp = true;  // started after SpringBoard was
      check();
    });
    // Read and write: there is always a writer (this), so a read waits instead of ending.
    int fd = open(wake.fileSystemRepresentation, O_RDWR | O_CLOEXEC);
    if (fd < 0) NSLog(@"%@: %s; looking every 10 s", wake, strerror(errno));
    while (true) {
      char buf[64];
      if (fd < 0 || (read(fd, buf, sizeof buf) < 0 && errno != EINTR)) sleep(10);
      dispatch_async(q, ^{ check(); });
    }
  }
}

// SPDX-License-Identifier: GPL-3.0-or-later

// Perf: an iOS app that measures the device it runs on, a list of what it found.
//
// "Run" makes the measurements one after the other, off the main thread, and fills in the
// list as each ends; the share button hands the list on as text. What is measured:
//   processor, memory, kernel, storage   workloads.c (plain C, also runs on a computer)
//   2D drawing                           Core Graphics into a bitmap, on the processor
//   fill, triangles                      Metal into a texture (perf.metal has the pictures)
//   on screen                            both pictures onto the whole screen, a frame for
//                                        each tick of the display: the frame rate
// The values are what the device did, in units of work and time, not points against some
// other device: two runs compare (this iOS on a phone under iDroid and on an iPhone, two
// builds of ikernel, a GPU with and without hardware rendering) by their numbers.
//
// The shaders are compiled at build time into the bundle's default.metallib
// (scripts/build-perf.sh): no shader compiler runs on the device. Where there is no Metal
// device (iDroid's CPU rendering), the three Metal rows say so and the rest still runs.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <sys/sysctl.h>

#include "workloads.h"

// How long each measurement repeats its work, in seconds.
static const double kSeconds = 1.5;
static const double kScreenSeconds = 5, kScreenWarmUp = 0.5;
enum {
  kFileMegabytes = 128,
  kSide = 1024,       // the texture, and the bitmap, each way
  kFillLayers = 16,   // times the fill covers the texture
  kMeshCells = 256,   // cells each way; two triangles a cell
};

// "12.3 unit", with more digits behind the point the smaller the value; "failed" under zero.
static NSString* amount(double value, NSString* unit) {
  if (value < 0) return @"failed";
  const int digits = value >= 100 ? 0 : value >= 10 ? 1 : 2;
  return [NSString stringWithFormat:@"%.*f %@", digits, value, unit];
}

// The same with how many times one core's value the value of all cores is.
static NSString* amountOfAll(double all, double one, NSString* unit) {
  NSString* text = amount(all, unit);
  return all >= 0 && one > 0 ? [text stringByAppendingFormat:@" (%.1f×)", all / one] : text;
}

static NSString* heat(void) {
  switch (NSProcessInfo.processInfo.thermalState) {
    case NSProcessInfoThermalStateNominal: return @"Nominal";
    case NSProcessInfoThermalStateFair: return @"Fair";
    case NSProcessInfoThermalStateSerious: return @"Serious";
    case NSProcessInfoThermalStateCritical: return @"Critical";
  }
  return @"Unknown";
}

static NSString* model(void) {
  char name[128] = {0};
  size_t size = sizeof name - 1;
  if (sysctlbyname("hw.machine", name, &size, NULL, 0) != 0 || !name[0]) return @"Unknown";
  return [NSString stringWithUTF8String:name] ?: @"Unknown";
}

// --- Metal ---

// As perf.metal has it.
typedef struct {
  float time;
  uint32_t layers, columns, rows;
} Uniforms;

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static id<MTLRenderPipelineState> gFill, gMesh;
static NSString* gMetalProblem;

static id<MTLRenderPipelineState> pipeline(id<MTLLibrary> library, NSString* vertex, NSString* fragment) {
  MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [library newFunctionWithName:vertex];
  pd.fragmentFunction = [library newFunctionWithName:fragment];
  if (!pd.vertexFunction || !pd.fragmentFunction) return nil;
  // Blended over what is there: a GPU that sorts out hidden pixels cannot skip any.
  MTLRenderPipelineColorAttachmentDescriptor* colour = pd.colorAttachments[0];
  colour.pixelFormat = MTLPixelFormatBGRA8Unorm;
  colour.blendingEnabled = YES;
  colour.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
  colour.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  colour.sourceAlphaBlendFactor = MTLBlendFactorOne;
  colour.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  NSError* error = nil;
  id<MTLRenderPipelineState> state = [gDevice newRenderPipelineStateWithDescriptor:pd error:&error];
  if (!state) NSLog(@"Perf: no pipeline of %@ and %@: %@", vertex, fragment, error);
  return state;
}

// The device, its queue and the two pipelines, made once. Returns what is missing (a few
// words, for the list), or nil when Metal can be measured.
static NSString* metalProblem(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    gDevice = MTLCreateSystemDefaultDevice();
    if (!gDevice) {
      gMetalProblem = @"no Metal device";
      return;
    }
    NSError* error = nil;
    id<MTLLibrary> library = [gDevice newDefaultLibraryWithBundle:NSBundle.mainBundle error:&error];
    gQueue = [gDevice newCommandQueue];
    if (library) {
      gFill = pipeline(library, @"fill_vertex", @"fill_fragment");
      gMesh = pipeline(library, @"mesh_vertex", @"mesh_fragment");
    } else {
      NSLog(@"Perf: no shader library: %@", error);
    }
    if (!library) gMetalProblem = @"no shaders";
    else if (!gQueue) gMetalProblem = @"no command queue";
    else if (!gFill || !gMesh) gMetalProblem = @"no pipeline";
  });
  return gMetalProblem;
}

// One pass into `target`: cleared, then the fill's layers and the mesh's cells, as many of
// each as `uniforms` says (none of a picture whose count is zero).
static BOOL encodeScene(id<MTLCommandBuffer> commands, id<MTLTexture> target, Uniforms uniforms) {
  // A buffer of its own for every frame: earlier frames may still be on their way.
  id<MTLBuffer> buffer = [gDevice newBufferWithBytes:&uniforms length:sizeof uniforms options:MTLResourceStorageModeShared];
  if (!commands || !target || !buffer) return NO;
  MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
  pass.colorAttachments[0].texture = target;
  pass.colorAttachments[0].loadAction = MTLLoadActionClear;
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  pass.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.08, 1);
  id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
  if (!encoder) return NO;
  [encoder setVertexBuffer:buffer offset:0 atIndex:0];
  [encoder setFragmentBuffer:buffer offset:0 atIndex:0];
  if (uniforms.layers) {
    [encoder setRenderPipelineState:gFill];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 * uniforms.layers];
  }
  if (uniforms.columns && uniforms.rows) {
    [encoder setRenderPipelineState:gMesh];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 * uniforms.columns * uniforms.rows];
  }
  [encoder endEncoding];
  return YES;
}

// The scene of `uniforms` drawn into a texture of kSide by kSide, again and again for
// `seconds`: frames a second. Negative, with why in `problem`, when it cannot be.
static double framesASecond(Uniforms uniforms, double seconds, NSString** problem) {
  if ((*problem = metalProblem())) return -1;
  MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:kSide
                                                                               height:kSide
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  td.storageMode = MTLStorageModePrivate;
  id<MTLTexture> target = [gDevice newTextureWithDescriptor:td];
  if (!target) return *problem = @"no texture", -1;
  // Four frames go to the GPU, then the wait for the last of them: it is never idle for
  // long, and never further behind than four frames. The first four are not timed (the
  // pipeline's first use).
  enum { kBatch = 4 };
  long frames = -kBatch;
  CFTimeInterval t0 = 0, t = 0;
  do {
    @autoreleasepool {
      id<MTLCommandBuffer> last = nil;
      for (int i = 0; i < kBatch; ++i) {
        uniforms.time = (float)(frames + i) / 60;
        last = [gQueue commandBuffer];
        if (!encodeScene(last, target, uniforms)) return *problem = @"no render pass", -1;
        [last commit];
      }
      [last waitUntilCompleted];
      if (last.status != MTLCommandBufferStatusCompleted) {
        NSLog(@"Perf: the GPU's commands ended with status %lu: %@", (unsigned long)last.status, last.error);
        return *problem = @"GPU error", -1;
      }
    }
    frames += kBatch;
    t = CACurrentMediaTime();
    if (frames == 0) t0 = t;
  } while (frames == 0 || t - t0 < seconds);
  return (double)frames / (t - t0);
}

// --- Core Graphics ---

// The next of a row of numbers that look random, from 0 up to `most` (a function, so that
// several in one call's arguments each take their turn).
static CGFloat upTo(uint32_t* seed, CGFloat most) {
  *seed = *seed * 1664525u + 1013904223u;
  return (CGFloat)(*seed >> 8) / (CGFloat)(1 << 24) * most;
}

// A picture of kSide by kSide drawn by the processor, again and again for `seconds`: a
// gradient, a hundred see-through rounded boxes and ovals, fifty curves. Pictures a second.
static double scenesASecond(double seconds) {
  CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(NULL, kSide, kSide, 8, 0, space,
                                           (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Little);
  const CGFloat ends[8] = {0.10, 0.12, 0.20, 1, 0.02, 0.03, 0.06, 1};
  CGGradientRef gradient = CGGradientCreateWithColorComponents(space, ends, NULL, 2);
  double result = -1;
  if (ctx && gradient) {
    long scenes = 0;
    const CFTimeInterval t0 = CACurrentMediaTime();
    CFTimeInterval t;
    do {
      uint32_t seed = 12345;  // the same picture every time
      CGContextDrawLinearGradient(ctx, gradient, CGPointMake(0, 0), CGPointMake(kSide, kSide), 0);
      for (int i = 0; i < 100; ++i) {
        const CGFloat w = 40 + upTo(&seed, 260), h = 40 + upTo(&seed, 260);
        const CGRect box = CGRectMake(upTo(&seed, kSide - w), upTo(&seed, kSide - h), w, h);
        CGContextSetRGBFillColor(ctx, upTo(&seed, 1), upTo(&seed, 1), upTo(&seed, 1), 0.5);
        if (i % 2) {
          CGContextFillEllipseInRect(ctx, box);
        } else {
          CGPathRef path = CGPathCreateWithRoundedRect(box, 12, 12, NULL);  // (boxes are 40 at least)
          CGContextAddPath(ctx, path);
          CGContextFillPath(ctx);
          CGPathRelease(path);
        }
      }
      CGContextSetLineWidth(ctx, 3);
      for (int i = 0; i < 50; ++i) {
        CGContextSetRGBStrokeColor(ctx, upTo(&seed, 1), upTo(&seed, 1), upTo(&seed, 1), 0.9);
        CGContextMoveToPoint(ctx, upTo(&seed, kSide), upTo(&seed, kSide));
        CGContextAddCurveToPoint(ctx, upTo(&seed, kSide), upTo(&seed, kSide), upTo(&seed, kSide), upTo(&seed, kSide), upTo(&seed, kSide), upTo(&seed, kSide));
        CGContextStrokePath(ctx);
      }
      ++scenes;
    } while ((t = CACurrentMediaTime()) - t0 < seconds);
    result = (double)scenes / (t - t0);
  }
  if (gradient) CGGradientRelease(gradient);
  if (ctx) CGContextRelease(ctx);
  CGColorSpaceRelease(space);
  return result;
}

// --- The screen ---

@interface MetalView : UIView
@end

@implementation MetalView
+ (Class)layerClass {
  return CAMetalLayer.class;
}
@end

// The frame rate on the screen: a view over all of `host`, a frame of both pictures drawn
// into it at every tick of the display for which the layer has a drawable (it has none
// while the frames before are still on their way, which is what holds the rate down when
// the GPU or the way to the screen cannot keep up). On the main thread.
@interface ScreenTest : NSObject
// `done` gets the row's text: the frames a second, and the rate of the slowest hundredth of
// them; or what was missing.
- (void)runIn:(UIView*)host seconds:(double)seconds done:(void (^)(NSString* value))done;
@end

@implementation ScreenTest {
  MetalView* _view;
  CADisplayLink* _link;  // it keeps this object alive until the end
  void (^_done)(NSString*);
  double _seconds;
  CFTimeInterval _begin, _last;
  NSMutableArray<NSNumber*>* _gaps;  // seconds from each timed frame to the next
  int _missed;
}

- (void)runIn:(UIView*)host seconds:(double)seconds done:(void (^)(NSString*))done {
  NSString* problem = metalProblem();
  if (problem) {
    done(problem);
    return;
  }
  _done = [done copy];
  _seconds = seconds;
  _gaps = [NSMutableArray array];
  UIScreen* screen = host.window.windowScene.screen ?: UIScreen.mainScreen;
  _view = [[MetalView alloc] initWithFrame:host.bounds];
  _view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
  _view.contentScaleFactor = screen.nativeScale;
  CAMetalLayer* layer = (CAMetalLayer*)_view.layer;
  layer.device = gDevice;
  layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  layer.framebufferOnly = YES;
  layer.opaque = YES;
  layer.drawableSize = CGSizeMake(round(host.bounds.size.width * screen.nativeScale),
                                  round(host.bounds.size.height * screen.nativeScale));
  [host addSubview:_view];
  _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
  const float most = (float)screen.maximumFramesPerSecond;
  if (most > 60) _link.preferredFrameRateRange = CAFrameRateRangeMake(60, most, most);
  [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)tick:(CADisplayLink*)link {
  const CFTimeInterval now = CACurrentMediaTime();
  if (_begin == 0) _begin = now;
  if (now - _begin >= kScreenWarmUp + _seconds) {
    [self finish:nil];
    return;
  }
  @autoreleasepool {
    id<CAMetalDrawable> drawable = [(CAMetalLayer*)_view.layer nextDrawable];
    id<MTLCommandBuffer> commands = drawable ? [gQueue commandBuffer] : nil;
    const Uniforms uniforms = {(float)(now - _begin), 4, 96, 96};
    if (!commands || !encodeScene(commands, drawable.texture, uniforms)) {
      // (A second without a drawable each time: the layer's own patience.)
      if (++_missed >= 3) [self finish:drawable ? @"no render pass" : @"no drawable"];
      return;
    }
    [commands presentDrawable:drawable];
    [commands commit];
  }
  if (now - _begin < kScreenWarmUp) return;
  if (_last != 0) [_gaps addObject:@(now - _last)];
  _last = now;
}

- (void)finish:(NSString*)problem {
  NSString* value = problem;
  if (!value && _gaps.count < 2) value = @"no frames";
  if (!value) {
    NSArray<NSNumber*>* sorted = [_gaps sortedArrayUsingSelector:@selector(compare:)];
    double total = 0;
    for (NSNumber* gap in sorted) total += gap.doubleValue;
    const double slow = sorted[(NSUInteger)((double)(sorted.count - 1) * 0.99)].doubleValue;
    value = [NSString stringWithFormat:@"%.1f fps (1%% low %.0f)", (double)sorted.count / total, 1 / slow];
  }
  [_view removeFromSuperview];
  _view = nil;
  void (^done)(NSString*) = _done;
  CADisplayLink* link = _link;
  _done = nil;
  _link = nil;
  if (done) done(value);
  [link invalidate];  // last: this may be the end of this object
}

@end

// --- The list ---

@interface Row : NSObject
@property(nonatomic, copy) NSString* title;
@property(nonatomic, copy) NSString* value;
// What "Run" calls for the row's value, off the main thread. nil in a row that says what
// the device is.
@property(nonatomic, copy) NSString* (^measure)(void);
@property(nonatomic) BOOL running;
@property(nonatomic, strong) NSIndexPath* indexPath;
@end

@implementation Row
@end

@interface PerfViewController : UITableViewController
@end

@implementation PerfViewController {
  NSArray<NSString*>* _titles;
  NSArray<NSString*>* _footers;
  NSArray<NSArray<Row*>*>* _sections;
  Row* _heat;
  dispatch_queue_t _queue;
  BOOL _running;
}

static Row* info(NSString* title, NSString* value) {
  Row* row = [Row new];
  row.title = title;
  row.value = value;
  return row;
}

static Row* test(NSString* title, NSString* (^measure)(void)) {
  Row* row = info(title, @"–");
  row.measure = measure;
  return row;
}

- (void)viewDidLoad {
  [super viewDidLoad];
  self.title = @"Perf";
  self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Run"
                                                                            style:UIBarButtonItemStylePlain
                                                                           target:self
                                                                           action:@selector(run)];
  self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAction
                                                                                        target:self
                                                                                        action:@selector(share:)];
  self.navigationItem.leftBarButtonItem.enabled = NO;
  [self.tableView registerClass:UITableViewCell.class forCellReuseIdentifier:@"row"];
  self.tableView.allowsSelection = NO;
  _queue = dispatch_queue_create("dev.idroid.perf.measure", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));

  NSProcessInfo* process = NSProcessInfo.processInfo;
  UIScreen* screen = UIScreen.mainScreen;
  const int cores = (int)process.activeProcessorCount;
  NSString* allCores = [NSString stringWithFormat:@"%d cores", cores];
  NSString* metal = metalProblem();
  NSString* tmp = NSTemporaryDirectory();
  _heat = info(@"Thermal state", heat());
  NSArray<Row*>* device = @[
    info(@"Model", model()),
    info(@"System", process.operatingSystemVersionString),
    info(@"Processor", allCores),
    info(@"Memory", [NSByteCountFormatter stringFromByteCount:(long long)process.physicalMemory
                                                   countStyle:NSByteCountFormatterCountStyleMemory]),
    info(@"Display", [NSString stringWithFormat:@"%.0f × %.0f, %ld Hz", screen.nativeBounds.size.width,
                                                screen.nativeBounds.size.height, (long)screen.maximumFramesPerSecond]),
    info(@"Graphics", gDevice ? gDevice.name : @"No Metal device"),
    _heat,
  ];
  if (metal) NSLog(@"Perf: Metal is not measured: %@", metal);

  // One core's values, for how many times as much all cores do.
  __block double hashOfOne = -1, matrixOfOne = -1;
  NSArray<Row*>* processor = @[
    test(@"SHA-256, 1 core", ^{
      hashOfOne = perf_cpu_hash(kSeconds, 1);
      return amount(hashOfOne, @"MB/s");
    }),
    test([@"SHA-256, " stringByAppendingString:allCores], ^{
      return amountOfAll(perf_cpu_hash(kSeconds, cores), hashOfOne, @"MB/s");
    }),
    test(@"Matrix product, 1 core", ^{
      matrixOfOne = perf_cpu_matrix(kSeconds, 1);
      return amount(matrixOfOne < 0 ? -1 : matrixOfOne / 1000, @"GFLOP/s");
    }),
    test([@"Matrix product, " stringByAppendingString:allCores], ^{
      const double all = perf_cpu_matrix(kSeconds, cores);
      return amountOfAll(all < 0 ? -1 : all / 1000, matrixOfOne / 1000, @"GFLOP/s");
    }),
  ];
  NSArray<Row*>* memory = @[
    test(@"Copy", ^{
      const double rate = perf_mem_copy(kSeconds);
      return amount(rate < 0 ? -1 : rate / 1024, @"GB/s");
    }),
    test(@"Random read", ^{
      return amount(perf_mem_walk(kSeconds), @"ns");
    }),
  ];
  NSArray<Row*>* kernel = @[
    test(@"System call", ^{
      return amount(perf_sys_call(kSeconds), @"ns");
    }),
    test(@"Thread, start to join", ^{
      return amount(perf_sys_thread(kSeconds), @"µs");
    }),
    test(@"Mach message, there and back", ^{
      return amount(perf_sys_message(kSeconds), @"µs");
    }),
  ];
  NSArray<Row*>* storage = @[
    test([NSString stringWithFormat:@"Write, %d MB", kFileMegabytes], ^{
      return amount(perf_disk_write(tmp.fileSystemRepresentation, kFileMegabytes), @"MB/s");
    }),
    test([NSString stringWithFormat:@"Read, %d MB", kFileMegabytes], ^{
      return amount(perf_disk_read(tmp.fileSystemRepresentation), @"MB/s");
    }),
    test(@"Small files", ^{
      return amount(perf_disk_files(tmp.fileSystemRepresentation, kSeconds), @"files/s");
    }),
  ];
  __weak PerfViewController* weakSelf = self;
  NSArray<Row*>* graphics = @[
    test(@"2D drawing, processor", ^{
      return amount(scenesASecond(kSeconds), @"pictures/s");
    }),
    test(@"Fill, Metal", ^{
      NSString* problem = nil;
      const Uniforms fill = {0, kFillLayers, 0, 0};
      const double frames = framesASecond(fill, kSeconds, &problem);
      return problem ?: amount(frames * kSide * kSide * kFillLayers / 1e9, @"Gpixel/s");
    }),
    test(@"Triangles, Metal", ^{
      NSString* problem = nil;
      const Uniforms mesh = {0, 0, kMeshCells, kMeshCells};
      const double frames = framesASecond(mesh, kSeconds, &problem);
      return problem ?: amount(frames * 2 * kMeshCells * kMeshCells / 1e6, @"Mtri/s");
    }),
    test(@"On screen, Metal", ^{
      return [weakSelf measureScreen] ?: @"failed";
    }),
  ];

  _titles = @[@"Device", @"Processor", @"Memory", @"Kernel", @"Storage", @"Graphics"];
  _footers = @[
    @"",
    (@"More is better. SHA-256 of a megabyte, and products of two 64 × 64 matrices of doubles. In brackets: "
    @"how many times one core's value all cores reach together."),
    (@"Copy, between two buffers of 32 MB: more is better. Random read, one after the other all over 64 MB: "
    @"less is better."),
    (@"Less is better. The time of a getppid() call, of a thread made and joined, and of a message sent to "
    @"a Mach port and received from it."),
    @"More is better. A file written and synced, then read back; and files of 4 KB made, written and removed.",
    [NSString stringWithFormat:@"More is better. Fill: a %d × %d texture covered %d times with a blended pattern. "
                               @"Triangles: %d small ones a frame. On screen: both, full screen, for %.0f seconds; "
                               @"“1%% low” is the rate of the slowest hundredth of the frames.",
                               kSide, kSide, kFillLayers, 2 * kMeshCells * kMeshCells, kScreenSeconds],
  ];
  _sections = @[device, processor, memory, kernel, storage, graphics];
  for (NSUInteger s = 0; s < _sections.count; ++s)
    for (NSUInteger r = 0; r < _sections[s].count; ++r)
      _sections[s][r].indexPath = [NSIndexPath indexPathForRow:(NSInteger)r inSection:(NSInteger)s];
}

// The screen's frame rate, for the measuring queue: the test runs on the main thread, over
// the whole window, and this waits for it.
- (NSString*)measureScreen {
  __block NSString* value = nil;
  dispatch_semaphore_t ended = dispatch_semaphore_create(0);
  dispatch_async(dispatch_get_main_queue(), ^{
    UIView* host = self.navigationController.view ?: self.view;
    [[ScreenTest new] runIn:host
                    seconds:kScreenSeconds
                       done:^(NSString* text) {
                         value = text;
                         dispatch_semaphore_signal(ended);
                       }];
  });
  dispatch_semaphore_wait(ended, DISPATCH_TIME_FOREVER);
  return value;
}

- (void)show:(Row*)row {
  [self.tableView reloadRowsAtIndexPaths:@[row.indexPath] withRowAnimation:UITableViewRowAnimationNone];
}

- (void)run {
  if (_running) return;
  _running = YES;
  self.navigationItem.rightBarButtonItem.enabled = NO;
  self.navigationItem.leftBarButtonItem.enabled = NO;
  UIApplication.sharedApplication.idleTimerDisabled = YES;  // the screen stays on
  NSMutableArray<Row*>* tests = [NSMutableArray array];
  for (NSArray<Row*>* section in _sections)
    for (Row* row in section)
      if (row.measure) {
        row.value = @"–";
        [tests addObject:row];
      }
  [self.tableView reloadData];
  dispatch_async(_queue, ^{
    for (Row* row in tests) {
      dispatch_sync(dispatch_get_main_queue(), ^{
        row.running = YES;
        [self show:row];
        [self.tableView scrollToRowAtIndexPath:row.indexPath atScrollPosition:UITableViewScrollPositionNone animated:YES];
      });
      NSString* value = row.measure();
      dispatch_sync(dispatch_get_main_queue(), ^{
        row.running = NO;
        row.value = value;
        [self show:row];
      });
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      self->_running = NO;
      self->_heat.value = heat();  // a device that got hot was slowed down: the list says so
      [self show:self->_heat];
      self.navigationItem.rightBarButtonItem.enabled = YES;
      self.navigationItem.leftBarButtonItem.enabled = YES;
      UIApplication.sharedApplication.idleTimerDisabled = NO;
    });
  });
}

// The list as text.
- (void)share:(UIBarButtonItem*)button {
  NSMutableString* text = [NSMutableString stringWithString:@"Perf 1.0\n"];
  for (NSUInteger s = 0; s < _sections.count; ++s) {
    [text appendFormat:@"\n%@\n", _titles[s]];
    for (Row* row in _sections[s]) [text appendFormat:@"  %@: %@\n", row.title, row.value];
  }
  UIActivityViewController* sheet = [[UIActivityViewController alloc] initWithActivityItems:@[text] applicationActivities:nil];
  sheet.popoverPresentationController.barButtonItem = button;
  [self presentViewController:sheet animated:YES completion:nil];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView*)tableView {
  return (NSInteger)_sections.count;
}

- (NSInteger)tableView:(UITableView*)tableView numberOfRowsInSection:(NSInteger)section {
  return (NSInteger)_sections[(NSUInteger)section].count;
}

- (NSString*)tableView:(UITableView*)tableView titleForHeaderInSection:(NSInteger)section {
  return _titles[(NSUInteger)section];
}

- (NSString*)tableView:(UITableView*)tableView titleForFooterInSection:(NSInteger)section {
  NSString* footer = _footers[(NSUInteger)section];
  return footer.length ? footer : nil;
}

- (UITableViewCell*)tableView:(UITableView*)tableView cellForRowAtIndexPath:(NSIndexPath*)indexPath {
  UITableViewCell* cell = [tableView dequeueReusableCellWithIdentifier:@"row" forIndexPath:indexPath];
  Row* row = _sections[(NSUInteger)indexPath.section][(NSUInteger)indexPath.row];
  UIListContentConfiguration* content = [UIListContentConfiguration valueCellConfiguration];
  content.text = row.title;
  content.secondaryText = row.running ? nil : row.value;
  cell.contentConfiguration = content;
  if (row.running) {
    UIActivityIndicatorView* busy = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
    [busy startAnimating];
    cell.accessoryView = busy;
  } else {
    cell.accessoryView = nil;
  }
  return cell;
}

@end

// --- The app ---

// Info.plist's scene configuration names this class.
@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation SceneDelegate

- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)options {
  if (![scene isKindOfClass:UIWindowScene.class]) return;
  self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
  PerfViewController* list = [[PerfViewController alloc] initWithStyle:UITableViewStyleInsetGrouped];
  self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:list];
  [self.window makeKeyAndVisible];
}

@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AppDelegate
@end

int main(int argc, char** argv) {
  @autoreleasepool {
    return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
  }
}

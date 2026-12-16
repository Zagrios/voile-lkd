/* AppKit input over a hidden window. Drive the real event and layer paths and
 * measure the point the picture actually occupies, independently of pointerScale. */
#define main wsd_server_main
#import "../../wsd/wsd.m"
#undef main

static unsigned checks, failures;
static void check_xy(const char *what, NSPoint got, NSPoint want) {
  checks++;
  if (fabs(got.x - want.x) < 0.02 && fabs(got.y - want.y) < 0.02) return;
  failures++;
  fprintf(stderr, "%s got (%.2f,%.2f), expected (%.2f,%.2f)\n", what, got.x, got.y, want.x, want.y);
}

/* Never send synthetic events outside the test window. Simulate a screen
 * at a nonzero desktop origin even on a Mac with a single display. */
@interface TestApp : NSApplication
@property(copy) NSArray<NSWindow *> *testWindows;
@end
@implementation TestApp
- (NSArray<NSWindow *> *)orderedWindows { return self.testWindows ?: @[]; }
@end
@interface TestWindow : WsdNSWindow
@property CGFloat scale;
@end
@implementation TestWindow
- (CGFloat)backingScaleFactor { return self.scale ?: 2; }
@end

@interface TestWsdWindow : WsdWindow
@property NSPoint hover, press, releasePoint, resized;
@end
@implementation TestWsdWindow
- (BOOL)shown { return YES; }
- (void)sendEvent:(uint32_t)type payload:(const void *)payload len:(uint32_t)n extra:(NSData *)extra {
  if (type == WSD_EV_MOTION) {
    const struct wsd_ev_motion *m = payload;
    self.hover = NSMakePoint(m->x, m->y);
  } else if (type == WSD_EV_BUTTON) {
    const struct wsd_ev_button *b = payload;
    if (b->down) self.press = NSMakePoint(b->x, b->y);
    else self.releasePoint = NSMakePoint(b->x, b->y);
  } else if (type == WSD_EV_RESIZE) {
    const struct wsd_ev_resize *r = payload;
    self.resized = NSMakePoint(r->width_px, r->height_px);
  }
}
@end

static void click(TestWsdWindow *w, NSPoint view, NSPoint pixel) {
  NSPoint p = [w.view convertPoint:view toView:nil];
  NSEvent *(^event)(NSEventType) = ^(NSEventType type) {
    return [NSEvent mouseEventWithType:type location:p modifierFlags:0 timestamp:1 windowNumber:w.window.windowNumber
                               context:nil eventNumber:1 clickCount:1 pressure:0];
  };
  [w.view mouseMoved:event(NSEventTypeMouseMoved)];
  [w.view mouseDown:event(NSEventTypeLeftMouseDown)];
  [w.view mouseUp:event(NSEventTypeLeftMouseUp)];
  check_xy("hover", w.hover, pixel);
  check_xy("press", w.press, pixel);
  check_xy("release", w.releasePoint, pixel);
}

static void fullscreen_warp(TestWsdWindow *w, int x, int y, WsdScale scale) {
  CGPoint to = warp_point(w.client, x, y);
  NSPoint point = [w.window convertPointFromScreen:NSMakePoint(to.x, NSMaxY(primary_screen().frame) - to.y)];
  check_xy("warp", point, NSMakePoint(x / scale.x, w.view.bounds.size.height - y / scale.y));
  click(w, point, NSMakePoint(x, y));
}

static void region(TestWsdWindow *w, NSRect px, WsdScale scale) {
  CGRect layer = w.overlay.layer.frame;
  check_xy("layer size", NSMakePoint(layer.size.width, layer.size.height),
           NSMakePoint(px.size.width / scale.x, px.size.height / scale.y));
  check_xy("layer origin", layer.origin, NSMakePoint(px.origin.x / scale.x, w.view.bounds.size.height - NSMaxY(px) / scale.y));
  check_xy("layer scale", NSMakePoint(w.overlay.layer.contentsScale, 0), NSMakePoint(scale.x, 0));
  for (int i = 0; i <= 2; i++) {
    double u = i * .49 + .01;
    click(w, NSMakePoint(layer.origin.x + u * layer.size.width, CGRectGetMaxY(layer) - u * layer.size.height),
          NSMakePoint(px.origin.x + u * px.size.width, px.origin.y + u * px.size.height));
  }
}

int main(void) {
  @autoreleasepool {
    TestApp *app = [TestApp sharedApplication];
    g_dev = MTLCreateSystemDefaultDevice();
    TestWindow *window = [[TestWindow alloc] initWithContentRect:NSMakeRect(132, 47, 640, 360)
                                                     styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    TestWsdWindow *w = [TestWsdWindow new];
    w.window = window;
    w.view = [[WsdView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)];
    w.view.owner = w;
    w.view.wantsLayer = YES;
    w.layer = (CAMetalLayer *)w.view.layer;
    window.contentView = w.view;
    window.delegate = w;
    app.testWindows = @[window];

    NSRect px = NSMakeRect(20, 30, 480, 270);
    [w overlayAt:px];
    region(w, px, (WsdScale){2, 2});
    [w setFramePx:&(struct wsd_window_frame){1, WSD_FRAME_SIZE, 0, 0, 1280, 960}];
    region(w, px, (WsdScale){2, 2}); /* no new frame yet */
    window.scale = 1;
    if ([w respondsToSelector:@selector(windowDidChangeBackingProperties:)])
      [w windowDidChangeBackingProperties:[NSNotification notificationWithName:NSWindowDidChangeBackingPropertiesNotification
                                                                       object:window]];
    region(w, px, (WsdScale){1, 1});
    [w overlayAt:px];
    region(w, px, (WsdScale){1, 1});

    w.fullscreen = YES;
    window.scale = 2;
    /* A stale GDI buffer can outlive a Direct3D swapchain. */
    w.lastBuffer = [WsdBuffer new];
    w.lastBuffer.width = 800;
    w.lastBuffer.height = 600;
    /* The guest sees one 1920x1080 monitor at (0,0), even on a second Mac display. */
    g_display.display_width_px = 1920;
    g_display.display_height_px = 1080;
    for (NSValue *size in @[[NSValue valueWithSize:NSMakeSize(2560, 1440)], [NSValue valueWithSize:NSMakeSize(980, 1512)]]) {
      NSSize v = size.sizeValue;
      [window setFrame:NSMakeRect(1512, -500, v.width, v.height) display:NO];
      [w sendResize];
      check_xy("fullscreen", w.resized, NSMakePoint(1920, 1080));
      WsdScale scale = {1920 / v.width, 1080 / v.height};
      region(w, px, scale);
      fullscreen_warp(w, 0, 0, scale);
      fullscreen_warp(w, 960, 540, scale);
      fullscreen_warp(w, 1919, 1079, scale);
      [w removeOverlay];
      fullscreen_warp(w, 1919, 1079, scale);
      [w overlayAt:px];
      region(w, px, scale);
    }
    [w removeOverlay];
    click(w, NSMakePoint(490, 756), NSMakePoint(960, 540));
    [window close];
    printf("wsd pointer: %u checks, %u failures\n", checks, failures);
    return failures != 0;
  }
}

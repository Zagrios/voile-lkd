/* Run APP_ICON and focus changes without showing a window or touching the Dock. */
#define main wsd_server_main
#import "../../wsd/wsd.m"
#undef main

@interface TestApp : NSApplication
@property(strong) NSImage *dockIcon;
@property(weak) NSWindow *focused;
@end
@implementation TestApp
- (void)setApplicationIconImage:(NSImage *)image { self.dockIcon = image; }
- (NSWindow *)keyWindow { return self.focused; }
@end

@interface TestWindow : WsdNSWindow
@property BOOL displayed;
@end
@implementation TestWindow
- (BOOL)isKeyWindow { return NSApp.keyWindow == self; }
- (void)orderFrontRegardless { self.displayed = YES; }
- (BOOL)isVisible { return self.displayed; }
@end

/* Send the same wire message as a guest process. */
static void icon(WsdClient *client) {
  FILE *tmp = tmpfile();
  assert(tmp);
  uint32_t pixel = 0xff123456;
  ssize_t written = write(fileno(tmp), &pixel, sizeof(pixel));
  assert(written == sizeof(pixel));
  client.fdQueue = [NSMutableArray arrayWithObject:@(dup(fileno(tmp)))];
  fclose(tmp);
  struct wsd_app_icon a = {1, 1, 4, 0, 0, 4};
  [client handle:WSD_APP_ICON data:(const void *)&a len:sizeof(a)];
}

static WsdWindow *window(WsdClient *client) {
  WsdWindow *w = [WsdWindow new];
  w.window = [[TestWindow alloc] initWithContentRect:NSMakeRect(0, 0, 10, 10) styleMask:NSWindowStyleMaskBorderless
                                            backing:NSBackingStoreBuffered defer:NO];
  w.window.releasedWhenClosed = NO;
  w.windowId = 1;
  w.client = client;
  client.windows = [NSMutableDictionary dictionaryWithObject:w forKey:@1];
  return w;
}

static void focus(TestApp *app, WsdWindow *w) {
  app.focused = w.window;
  [w windowDidBecomeKey:[NSNotification notificationWithName:NSWindowDidBecomeKeyNotification object:w.window]];
}

int main(void) {
  @autoreleasepool {
    TestApp *app = [TestApp sharedApplication];
    WsdClient *launcher = [WsdClient new], *game = [WsdClient new], *helper = [WsdClient new];
    launcher.pid = 1;
    game.pid = 2;
    helper.pid = 3;
    icon(launcher);
    WsdWindow *splash = window(launcher);
    [splash orderInFront:NO]; /* visible before the app is active */
    NSImage *first = app.dockIcon;
    assert(first);
    WsdWindow *main = window(game);
    focus(app, main); /* icon not yet sent */
    assert(app.dockIcon == first);
    icon(game);
    NSImage *second = app.dockIcon;
    assert(second && second != first);
    icon(helper); /* a renderer connected after the game, without opening a window */
    assert(app.dockIcon == second);
    focus(app, splash);
    assert(app.dockIcon == first);
    focus(app, main);
    assert(app.dockIcon == second);
    struct wsd_window close = {1};
    [launcher handle:WSD_WINDOW_DESTROY data:(const void *)&close len:sizeof(close)];
    icon(launcher);
    assert(app.dockIcon == second);
    app.focused = nil;
    WsdWindow *popup = window(helper);
    ((TestWindow *)popup.window).noActivate = YES;
    [popup orderInFront:NO];
    assert(app.dockIcon == second);
    [popup.window close];
    [main.window close];
    puts("wsd application icon: ok");
  }
}

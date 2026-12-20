@import AppKit;
@import Metal;
@import MetalKit;
#import "AAPLMetalRenderer.h"

@interface TempleDelegate : NSObject <NSApplicationDelegate>
@property(strong) NSWindow *window;
@property(strong) AAPLMetalRenderer *renderer;
@end

@implementation TempleDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        NSLog(@"No Metal device available");
        exit(1);
    }
    NSRect frame = NSMakeRect(0, 0, 960, 640);
    MTKView *view = [[MTKView alloc] initWithFrame:frame device:device];
    self.renderer = [[AAPLMetalRenderer alloc] initWithMetalKitView:view];
    if (!self.renderer) exit(1);
    [self.renderer mtkView:view drawableSizeWillChange:view.drawableSize];
    view.delegate = self.renderer;
    self.window = [[NSWindow alloc] initWithContentRect:frame
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.releasedWhenClosed = NO;
    self.window.title = [@"Temple — " stringByAppendingString:device.name];
    self.window.contentView = view;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activate];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {
    return YES;
}
@end

int main(void) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) TempleDelegate *delegate = [TempleDelegate new];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}

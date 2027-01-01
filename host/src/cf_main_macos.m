/*
 * CleverFlash v1.1.0 — Native macOS Cocoa Desktop Player
 *   - Default (`CF_HAVE_WGPU`): wgpu-native via CAMetalLayer (native Apple Metal + Stage3D AGAL->WGSL)
 *   - Fallback (`!CF_HAVE_WGPU`): NSOpenGLView OpenGL 3.2/3.3 Core (`cf_gl.c`)
 * (host/src/cf_main_macos.m)
 */

#import <Cocoa/Cocoa.h>
#ifdef CF_HAVE_WGPU
#import <QuartzCore/CAMetalLayer.h>
#else
#import <OpenGL/gl3.h>
#endif
#include "cf_posix_common.inc"

static uint32_t mac_keycode_to_mask(unsigned short kc) {
  switch (kc) {
    case 123: return 1u << 0; /* Left */
    case 124: return 1u << 1; /* Right */
    case 126: return 1u << 2; /* Up */
    case 125: return 1u << 3; /* Down */
    case 49:  return 1u << 4; /* Space */
    case 36:  return 1u << 5; /* Return */
    case 13:  return 1u << 8; /* W */
    case 0:   return 1u << 9; /* A */
    case 1:   return 1u << 10; /* S */
    case 2:   return 1u << 11; /* D */
    case 6:   return 1u << 12; /* Z */
    case 7:   return 1u << 13; /* X */
    default:  return 0u;
  }
}

static uint16_t mac_key_to_flash_kc(unsigned short kc, unichar ch) {
  switch (kc) {
    case 51:  return 8u;  /* Backspace */
    case 48:  return 9u;  /* Tab */
    case 36:  return 13u; /* Return */
    case 53:  return 27u; /* Escape */
    case 49:  return 32u; /* Space */
    case 123: return 37u; /* Left */
    case 126: return 38u; /* Up */
    case 124: return 39u; /* Right */
    case 125: return 40u; /* Down */
    case 117: return 46u; /* Forward Delete */
    default:
      if (ch >= 'a' && ch <= 'z') return (uint16_t)(ch - 'a' + 'A');
      if (ch < 128u) return (uint16_t)ch;
      return 0u;
  }
}

#ifdef CF_HAVE_WGPU

@interface CfMacView : NSView
@property (strong) CAMetalLayer *metalLayer;
@end

@implementation CfMacView

- (CALayer *)makeBackingLayer {
  return [CAMetalLayer layer];
}

- (instancetype)initWithFrame:(NSRect)frameRect {
  self = [super initWithFrame:frameRect];
  if (self) {
    [self setWantsLayer:YES];
    self.metalLayer = (CAMetalLayer *)[self layer];
    [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
  }
  return self;
}

- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }

- (void)syncMetalDrawableSize {
  CGFloat scale = (self.window != nil) ? [self.window backingScaleFactor] : 1.0;
  if (scale < 1.0) scale = 1.0;
  self.metalLayer.contentsScale = scale;
  NSRect b = [self convertRectToBacking:[self bounds]];
  uint32_t nw = (uint32_t)(b.size.width > 1.0 ? b.size.width : 1.0);
  uint32_t nh = (uint32_t)(b.size.height > 1.0 ? b.size.height : 1.0);
  self.metalLayer.drawableSize = CGSizeMake((CGFloat)nw, (CGFloat)nh);
  if (nw != g_app.win_w || nh != g_app.win_h) {
    g_app.win_w = nw;
    g_app.win_h = nh;
    cf_posix_gpu_resize(nw, nh);
  }
}

- (void)setFrameSize:(NSSize)newSize {
  [super setFrameSize:newSize];
  [self syncMetalDrawableSize];
}

- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  [self syncMetalDrawableSize];
}

- (NSPoint)backingMousePoint:(NSEvent *)ev {
  NSPoint p = [self convertPoint:[ev locationInWindow] fromView:nil];
  NSPoint bp = [self convertPointToBacking:p];
  NSRect bb = [self convertRectToBacking:[self bounds]];
  bp.y = bb.size.height - bp.y;
  return bp;
}

- (void)mouseMoved:(NSEvent *)ev {
  NSPoint p = [self backingMousePoint:ev];
  g_app.mouse_x = (float)p.x; g_app.mouse_y = (float)p.y;
}
- (void)mouseDragged:(NSEvent *)ev { [self mouseMoved:ev]; }

- (void)mouseDown:(NSEvent *)ev {
  NSPoint p = [self backingMousePoint:ev];
  g_app.mouse_x = (float)p.x; g_app.mouse_y = (float)p.y;
  g_app.mouse_btns |= 1u;
  cf_mouse_push(g_app.mouse_x, g_app.mouse_y, g_app.mouse_btns);
}

- (void)mouseUp:(NSEvent *)ev {
  NSPoint p = [self backingMousePoint:ev];
  g_app.mouse_x = (float)p.x; g_app.mouse_y = (float)p.y;
  g_app.mouse_btns &= (uint8_t)~1u;
  cf_mouse_push(g_app.mouse_x, g_app.mouse_y, g_app.mouse_btns);
}

- (void)keyDown:(NSEvent *)ev {
  unsigned short kc = [ev keyCode];
  NSString *chars = [ev characters];
  unichar ch = ([chars length] > 0) ? [chars characterAtIndex:0] : 0;
  g_app.keys_mask |= mac_keycode_to_mask(kc);
  uint16_t fch = (ch >= 32u && ch < 0xF700u) ? (uint16_t)ch : 0u;
  cf_key_push(mac_key_to_flash_kc(kc, ch), fch, 0u);
}

- (void)keyUp:(NSEvent *)ev {
  unsigned short kc = [ev keyCode];
  NSString *chars = [ev characters];
  unichar ch = ([chars length] > 0) ? [chars characterAtIndex:0] : 0;
  g_app.keys_mask &= ~mac_keycode_to_mask(kc);
  cf_key_push(mac_key_to_flash_kc(kc, ch), 0u, 1u);
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
  (void)sender;
  return NSDragOperationCopy;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
  NSPasteboard *pb = [sender draggingPasteboard];
  NSURL *url = [NSURL URLFromPasteboard:pb];
  if (url && [url isFileURL]) {
    cf_posix_load_source(&g_app.sess, [[url path] UTF8String], false, NULL);
    return YES;
  }
  return NO;
}

@end

#else

@interface CfMacView : NSOpenGLView
@end

@implementation CfMacView

- (BOOL)acceptsFirstResponder { return YES; }

- (void)prepareOpenGL {
  [super prepareOpenGL];
  GLint swapInt = 1;
  [[self openGLContext] setValues:&swapInt forParameter:NSOpenGLCPSwapInterval];
  NSRect b = [self convertRectToBacking:[self bounds]];
  g_app.win_w = (uint32_t)(b.size.width > 1 ? b.size.width : 1);
  g_app.win_h = (uint32_t)(b.size.height > 1 ? b.size.height : 1);
  cf_gl_init(g_app.win_w, g_app.win_h);
  [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
}

- (void)reshape {
  [super reshape];
  [[self openGLContext] makeCurrentContext];
  NSRect b = [self convertRectToBacking:[self bounds]];
  uint32_t nw = (uint32_t)(b.size.width > 1 ? b.size.width : 1);
  uint32_t nh = (uint32_t)(b.size.height > 1 ? b.size.height : 1);
  if (nw != g_app.win_w || nh != g_app.win_h) {
    g_app.win_w = nw; g_app.win_h = nh;
    cf_gl_resize(nw, nh);
  }
}

- (NSPoint)backingMousePoint:(NSEvent *)ev {
  NSPoint p = [self convertPoint:[ev locationInWindow] fromView:nil];
  NSPoint bp = [self convertPointToBacking:p];
  NSRect bb = [self convertRectToBacking:[self bounds]];
  bp.y = bb.size.height - bp.y;
  return bp;
}

- (void)mouseMoved:(NSEvent *)ev {
  NSPoint p = [self backingMousePoint:ev];
  g_app.mouse_x = (float)p.x; g_app.mouse_y = (float)p.y;
}
- (void)mouseDragged:(NSEvent *)ev { [self mouseMoved:ev]; }

- (void)mouseDown:(NSEvent *)ev {
  NSPoint p = [self backingMousePoint:ev];
  g_app.mouse_x = (float)p.x; g_app.mouse_y = (float)p.y;
  g_app.mouse_btns |= 1u;
  cf_mouse_push(g_app.mouse_x, g_app.mouse_y, g_app.mouse_btns);
}

- (void)mouseUp:(NSEvent *)ev {
  NSPoint p = [self backingMousePoint:ev];
  g_app.mouse_x = (float)p.x; g_app.mouse_y = (float)p.y;
  g_app.mouse_btns &= (uint8_t)~1u;
  cf_mouse_push(g_app.mouse_x, g_app.mouse_y, g_app.mouse_btns);
}

- (void)keyDown:(NSEvent *)ev {
  unsigned short kc = [ev keyCode];
  NSString *chars = [ev characters];
  unichar ch = ([chars length] > 0) ? [chars characterAtIndex:0] : 0;
  g_app.keys_mask |= mac_keycode_to_mask(kc);
  uint16_t fch = (ch >= 32u && ch < 0xF700u) ? (uint16_t)ch : 0u;
  cf_key_push(mac_key_to_flash_kc(kc, ch), fch, 0u);
}

- (void)keyUp:(NSEvent *)ev {
  unsigned short kc = [ev keyCode];
  NSString *chars = [ev characters];
  unichar ch = ([chars length] > 0) ? [chars characterAtIndex:0] : 0;
  g_app.keys_mask &= ~mac_keycode_to_mask(kc);
  cf_key_push(mac_key_to_flash_kc(kc, ch), 0u, 1u);
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
  (void)sender;
  return NSDragOperationCopy;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
  NSPasteboard *pb = [sender draggingPasteboard];
  NSURL *url = [NSURL URLFromPasteboard:pb];
  if (url && [url isFileURL]) {
    [[self openGLContext] makeCurrentContext];
    cf_posix_load_source(&g_app.sess, [[url path] UTF8String], false, NULL);
    return YES;
  }
  return NO;
}

@end

#endif

@interface CfAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (strong) NSWindow *window;
@property (strong) CfMacView *view;
@end

@implementation CfAppDelegate

- (void)openSwfDialog:(id)sender {
  (void)sender;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  [panel setCanChooseFiles:YES];
  [panel setCanChooseDirectories:NO];
  if ([panel runModal] == NSModalResponseOK) {
    NSURL *url = [[panel URLs] firstObject];
    if (url) {
#ifndef CF_HAVE_WGPU
      [[self.view openGLContext] makeCurrentContext];
#endif
      cf_posix_load_source(&g_app.sess, [[url path] UTF8String], false, NULL);
    }
  }
}

- (void)windowWillClose:(NSNotification *)n {
  (void)n;
  g_app.running = false;
}

@end

int main(int argc, char **argv) {
  @autoreleasepool {
    CfPosixCli cli;
    cf_parse_cli(argc, argv, &cli);
    memset(&g_app, 0, sizeof(g_app));
    g_app.preview_flags = cli.preview_flags;
    g_app.win_w = cli.width;
    g_app.win_h = cli.height;

    bool headless = (cli.capture_path != NULL || cli.list_symbols || cli.jit_bench);
    cf_io_init(cli.base_dir, cli.offline, headless);

    if (cli.jit_bench) {
      for (uint32_t id = 0u; id < 4u; id++) {
        uint8_t *pkt = cfJitCompileDemo(id);
        if (pkt) {
          printf("JIT Demo #%u: %llu bytes\n", id, (unsigned long long)clv_bytes_len(pkt));
          clv_drop(pkt);
        }
      }
      cf_io_shutdown();
      return 0;
    }

    if (cli.list_symbols && cli.swf_path) {
      if (!cf_posix_load_source(&g_app.sess, cli.swf_path, cli.base_dir != NULL, cli.flashvars)) return 1;
      uint8_t *res = cfSessionInspectSymbols(g_app.sess.handle);
      if (res) { fwrite(clv_bytes_data(res), 1u, (size_t)clv_bytes_len(res), stdout); clv_drop(res); }
      cf_posix_session_free(&g_app.sess);
      cf_io_shutdown();
      return 0;
    }

    if (cli.capture_path) {
#ifdef CF_HAVE_WGPU
      CfWgpuSurfaceDesc sd = { CF_WGPU_SURFACE_HEADLESS, NULL, NULL, 0u };
      if (!cf_wgpu_init(&sd, cli.width, cli.height)) { cf_io_shutdown(); return 1; }
#else
      NSOpenGLPixelFormatAttribute attrs[] = {
        NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion3_2Core,
        NSOpenGLPFAColorSize, 24, NSOpenGLPFAAlphaSize, 8,
        NSOpenGLPFADepthSize, 24, NSOpenGLPFAStencilSize, 8,
        0
      };
      NSOpenGLPixelFormat *pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
      NSOpenGLContext *ctx = [[NSOpenGLContext alloc] initWithFormat:pf shareContext:nil];
      [ctx makeCurrentContext];
      if (!cf_gl_init(cli.width, cli.height)) { cf_io_shutdown(); return 1; }
#endif
      bool loaded = cli.swf_path
        ? cf_posix_load_source(&g_app.sess, cli.swf_path, cli.base_dir != NULL, cli.flashvars)
        : cf_posix_load_demo(&g_app.sess, (uint32_t)(cli.demo_id >= 0 ? cli.demo_id : 0));
      if (!loaded) { cf_posix_gpu_shutdown(); cf_io_shutdown(); return 1; }
      CfTelemetry tel;
      memset(&tel, 0, sizeof(tel));
      for (uint32_t f = 0u; f < cli.frames; f++) {
        float dt = (f == 0u) ? 0.0f : (tel.frame_rate > 0.5f ? (1000.0f / tel.frame_rate + 0.5f) : 33.8f);
        uint8_t ctrl = (!cli.play_mode && f > 0u) ? 0x02u : 0u;
        cf_posix_step(&g_app.sess, dt, -100.0f, -100.0f, 0u, ctrl, 0u, 0u, 0u, g_app.preview_flags,
                      true, false, false, &tel);
      }
      bool saved = cf_posix_gpu_save_bmp(cli.capture_path);
      cf_posix_session_free(&g_app.sess);
      cf_posix_gpu_shutdown();
      cf_io_shutdown();
      return saved ? 0 : 1;
    }

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

    CfAppDelegate *del = [[CfAppDelegate alloc] init];
    [NSApp setDelegate:del];

    NSMenu *menubar = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [menubar addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"Open .SWF..." action:@selector(openSwfDialog:) keyEquivalent:@"o"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Quit CleverFlash" action:@selector(terminate:) keyEquivalent:@"q"];
    [appItem setSubmenu:appMenu];
    [NSApp setMainMenu:menubar];

    NSRect rect = NSMakeRect(120, 120, cli.width, cli.height);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    NSWindow *win = [[NSWindow alloc] initWithContentRect:rect styleMask:style backing:NSBackingStoreBuffered defer:NO];
    [win setTitle:@"CleverFlash v1.1.0"];
    [win setAcceptsMouseMovedEvents:YES];
    [win setDelegate:del];

#ifdef CF_HAVE_WGPU
    CfMacView *view = [[CfMacView alloc] initWithFrame:rect];
    [win setContentView:view];
    [win makeFirstResponder:view];
    [win makeKeyAndOrderFront:nil];
    del.window = win;
    del.view = view;

    [view syncMetalDrawableSize];
    {
      CfWgpuSurfaceDesc sd = { CF_WGPU_SURFACE_METAL, (__bridge void *)view.metalLayer, NULL, 0u };
      if (!cf_wgpu_init(&sd, g_app.win_w, g_app.win_h)) {
        fprintf(stderr, "CleverFlash: cf_wgpu_init (Metal) failed\n");
        cf_io_shutdown();
        return 1;
      }
    }
#else
    NSOpenGLPixelFormatAttribute attrs[] = {
      NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion3_2Core,
      NSOpenGLPFADoubleBuffer,
      NSOpenGLPFAColorSize, 24, NSOpenGLPFAAlphaSize, 8,
      NSOpenGLPFADepthSize, 24, NSOpenGLPFAStencilSize, 8,
      0
    };
    NSOpenGLPixelFormat *pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
    CfMacView *view = [[CfMacView alloc] initWithFrame:rect pixelFormat:pf];
    [view setWantsBestResolutionOpenGLSurface:YES];
    [win setContentView:view];
    [win makeFirstResponder:view];
    [win makeKeyAndOrderFront:nil];
    del.window = win;
    del.view = view;

    [[view openGLContext] makeCurrentContext];
    {
      NSRect bb = [view convertRectToBacking:[view bounds]];
      g_app.win_w = (uint32_t)(bb.size.width > 1 ? bb.size.width : cli.width);
      g_app.win_h = (uint32_t)(bb.size.height > 1 ? bb.size.height : cli.height);
      if (!cf_gl_init(g_app.win_w, g_app.win_h)) { cf_io_shutdown(); return 1; }
    }
#endif
    cf_audio_init();

    if (cli.swf_path) cf_posix_load_source(&g_app.sess, cli.swf_path, cli.base_dir != NULL, cli.flashvars);
    else if (cli.demo_id >= 0) cf_posix_load_demo(&g_app.sess, (uint32_t)cli.demo_id);
    else cf_posix_load_demo(&g_app.sess, 0u);

    [NSApp activateIgnoringOtherApps:YES];
    g_app.running = true;
    double last_ms = cf_now_ms(), hud_ms = last_ms;
    int fps_frames = 0;

    while (g_app.running) {
      @autoreleasepool {
        NSEvent *ev = nil;
        while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                        untilDate:[NSDate distantPast]
                                           inMode:NSDefaultRunLoopMode
                                          dequeue:YES]) != nil) {
          [NSApp sendEvent:ev];
        }
        if (!g_app.running) break;

        double now = cf_now_ms();
        float dt = (float)(now - last_ms);
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 200.0f) dt = 200.0f;
        last_ms = now;

        if (g_app.has_movie) {
#ifndef CF_HAVE_WGPU
          [[view openGLContext] makeCurrentContext];
#endif
          float rx = g_app.mouse_x, ry = g_app.mouse_y; uint8_t btns = g_app.mouse_btns;
          cf_mouse_pop(&rx, &ry, &btns);
          float st_mx = 0.0f, st_my = 0.0f;
          cf_posix_map_mouse(rx, ry, &st_mx, &st_my);
          uint8_t ctrl = g_app.pending_ctrl; g_app.pending_ctrl = 0u;
          uint16_t kc = 0u, ch = 0u; uint8_t is_up = 0u;
          if (cf_key_pop(&kc, &ch, &is_up) && is_up) ctrl |= 0x10u;

          CfTelemetry tel;
          memset(&tel, 0, sizeof(tel));
          cf_posix_step(&g_app.sess, dt, st_mx, st_my, btns, ctrl, g_app.keys_mask, kc, ch,
                        g_app.preview_flags, true, true, !g_app.muted, &tel);
#ifndef CF_HAVE_WGPU
          [[view openGLContext] flushBuffer];
#endif

          fps_frames++;
          if (now - hud_ms >= 400.0) {
            double fps = (double)fps_frames * 1000.0 / (now - hud_ms);
            NSString *title = [NSString stringWithFormat:@"CleverFlash v1.1.0 (%s) - %s (%.0f FPS | Draws %u)",
                               cf_posix_gpu_label(), g_app.sess.label, fps, tel.draw_calls];
            [win setTitle:title];
            hud_ms = now;
            fps_frames = 0;
          }
        }
        usleep(2000);
      }
    }

    cf_audio_shutdown();
    cf_posix_session_free(&g_app.sess);
    cf_posix_gpu_shutdown();
    cf_io_shutdown();
    return 0;
  }
}

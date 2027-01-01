/*
 * CleverFlash v1.1.0 — Native Linux X11 Desktop Player
 *   - Default (`CF_HAVE_WGPU`): wgpu-native (Vulkan / GL + full Stage3D AGAL->WGSL)
 *   - Fallback (`!CF_HAVE_WGPU`): GLX OpenGL 3.3 Core (`cf_gl.c`)
 * (host/src/cf_main_linux.c)
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "cf_posix_common.inc"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <time.h>

#ifndef CF_HAVE_WGPU
#define GLX_GLXEXT_PROTOTYPES
#include <GL/glx.h>
#include <GL/glxext.h>

#ifndef GLX_CONTEXT_MAJOR_VERSION_ARB
#define GLX_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define GLX_CONTEXT_MINOR_VERSION_ARB 0x2092
#define GLX_CONTEXT_PROFILE_MASK_ARB  0x9126
#define GLX_CONTEXT_CORE_PROFILE_BIT_ARB 0x00000001
#endif

typedef GLXContext (*GlxCreateCtxAttribsFn)(Display *, GLXFBConfig, GLXContext, Bool, const int *);
#endif

static uint32_t keysym_to_mask(KeySym ks) {
  switch (ks) {
    case XK_Left:  return 1u << 0;
    case XK_Right: return 1u << 1;
    case XK_Up:    return 1u << 2;
    case XK_Down:  return 1u << 3;
    case XK_space: return 1u << 4;
    case XK_Return: return 1u << 5;
    case XK_Shift_L: case XK_Shift_R: return 1u << 6;
    case XK_Control_L: case XK_Control_R: return 1u << 7;
    case XK_w: case XK_W: return 1u << 8;
    case XK_a: case XK_A: return 1u << 9;
    case XK_s: case XK_S: return 1u << 10;
    case XK_d: case XK_D: return 1u << 11;
    case XK_z: case XK_Z: return 1u << 12;
    case XK_x: case XK_X: return 1u << 13;
    default: return 0u;
  }
}

static uint16_t keysym_to_flash_kc(KeySym ks) {
  if (ks >= XK_a && ks <= XK_z) return (uint16_t)(ks - XK_a + 'A');
  if (ks >= XK_A && ks <= XK_Z) return (uint16_t)ks;
  if (ks >= XK_0 && ks <= XK_9) return (uint16_t)ks;
  switch (ks) {
    case XK_BackSpace: return 8u;
    case XK_Tab:       return 9u;
    case XK_Return:    return 13u;
    case XK_Escape:    return 27u;
    case XK_space:     return 32u;
    case XK_Home:      return 36u;
    case XK_End:       return 35u;
    case XK_Left:      return 37u;
    case XK_Up:        return 38u;
    case XK_Right:     return 39u;
    case XK_Down:      return 40u;
    case XK_Delete:    return 46u;
    default:           return (uint16_t)(ks & 0xFFu);
  }
}

int main(int argc, char **argv) {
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

#ifdef CF_HAVE_WGPU
  /* Native wgpu-native path: headless needs no X11 display at all! */
  if (cli.capture_path) {
    CfWgpuSurfaceDesc sd = { CF_WGPU_SURFACE_HEADLESS, NULL, NULL, 0u };
    if (!cf_wgpu_init(&sd, cli.width, cli.height)) {
      fprintf(stderr, "CleverFlash: cf_wgpu_init (headless) failed\n");
      cf_io_shutdown();
      return 1;
    }
    bool loaded = false;
    if (cli.swf_path) loaded = cf_posix_load_source(&g_app.sess, cli.swf_path, cli.base_dir != NULL, cli.flashvars);
    else if (cli.demo_id >= 0) loaded = cf_posix_load_demo(&g_app.sess, (uint32_t)cli.demo_id);
    else loaded = cf_posix_load_demo(&g_app.sess, 0u);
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
    if (!saved) fprintf(stderr, "CleverFlash: failed to save BMP '%s'\n", cli.capture_path);
    else printf("Captured %s (%ux%u %s, %u frames, draws=%u)\n",
                cli.capture_path, cli.width, cli.height, cf_posix_gpu_label(), cli.frames, tel.draw_calls);
    cf_posix_session_free(&g_app.sess);
    cf_posix_gpu_shutdown();
    cf_io_shutdown();
    return saved ? 0 : 1;
  }

  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "CleverFlash: XOpenDisplay failed (set DISPLAY)\n");
    cf_io_shutdown();
    return 1;
  }
  int scr = DefaultScreen(dpy);
  Window win = XCreateSimpleWindow(
    dpy, RootWindow(dpy, scr), 0, 0, cli.width, cli.height, 0,
    BlackPixel(dpy, scr), BlackPixel(dpy, scr));
  XSelectInput(dpy, win, ExposureMask | StructureNotifyMask | KeyPressMask | KeyReleaseMask |
                         ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
  Atom wm_del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(dpy, win, &wm_del, 1);
  XStoreName(dpy, win, "CleverFlash v1.1.0");
  XMapWindow(dpy, win);
  XFlush(dpy);

  CfWgpuSurfaceDesc sd = { CF_WGPU_SURFACE_XLIB, dpy, NULL, (uint64_t)win };
  if (!cf_wgpu_init(&sd, cli.width, cli.height)) {
    fprintf(stderr, "CleverFlash: cf_wgpu_init failed\n");
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    cf_io_shutdown();
    return 1;
  }
  cf_audio_init();

  bool loaded = false;
  if (cli.swf_path) loaded = cf_posix_load_source(&g_app.sess, cli.swf_path, cli.base_dir != NULL, cli.flashvars);
  else if (cli.demo_id >= 0) loaded = cf_posix_load_demo(&g_app.sess, (uint32_t)cli.demo_id);
  else loaded = cf_posix_load_demo(&g_app.sess, 0u);
  if (!loaded) {
    cf_audio_shutdown();
    cf_posix_gpu_shutdown();
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    cf_io_shutdown();
    return 1;
  }
#else
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "CleverFlash: XOpenDisplay failed (set DISPLAY or run under Xvfb)\n");
    return 1;
  }
  int scr = DefaultScreen(dpy);
  static const int fb_attrs[] = {
    GLX_X_RENDERABLE, True,
    GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT | GLX_PBUFFER_BIT,
    GLX_RENDER_TYPE, GLX_RGBA_BIT,
    GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8,
    GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8,
    GLX_DOUBLEBUFFER, True,
    None
  };
  int ncfg = 0;
  GLXFBConfig *cfgs = glXChooseFBConfig(dpy, scr, fb_attrs, &ncfg);
  if (!cfgs || ncfg == 0) {
    fprintf(stderr, "CleverFlash: glXChooseFBConfig failed\n");
    XCloseDisplay(dpy);
    return 1;
  }
  GLXFBConfig fbcfg = cfgs[0];
  XFree(cfgs);

  GlxCreateCtxAttribsFn create_ctx = NULL;
  void (*raw_fn)(void) = glXGetProcAddressARB((const GLubyte *)"glXCreateContextAttribsARB");
  memcpy(&create_ctx, &raw_fn, sizeof(create_ctx));
  static const int ctx_attrs[] = {
    GLX_CONTEXT_MAJOR_VERSION_ARB, 3,
    GLX_CONTEXT_MINOR_VERSION_ARB, 3,
    GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB,
    None
  };
  GLXContext ctx = create_ctx ? create_ctx(dpy, fbcfg, NULL, True, ctx_attrs) : NULL;
  if (!ctx) {
    fprintf(stderr, "CleverFlash: OpenGL 3.3 Core GLX context creation failed\n");
    XCloseDisplay(dpy);
    return 1;
  }

  Window win = 0;
  GLXPbuffer pbuf = 0;
  Atom wm_del = 0;
  if (cli.capture_path) {
    int pb_attrs[] = { GLX_PBUFFER_WIDTH, (int)cli.width, GLX_PBUFFER_HEIGHT, (int)cli.height, None };
    pbuf = glXCreatePbuffer(dpy, fbcfg, pb_attrs);
    glXMakeCurrent(dpy, pbuf, ctx);
  } else {
    XVisualInfo *vi = glXGetVisualFromFBConfig(dpy, fbcfg);
    Colormap cmap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual, AllocNone);
    XSetWindowAttributes swa;
    memset(&swa, 0, sizeof(swa));
    swa.colormap = cmap;
    swa.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask | KeyReleaseMask |
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask;
    win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, cli.width, cli.height, 0,
                        vi->depth, InputOutput, vi->visual, CWColormap | CWEventMask, &swa);
    XFree(vi);
    wm_del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &wm_del, 1);
    XStoreName(dpy, win, "CleverFlash v1.1.0");
    XMapWindow(dpy, win);
    glXMakeCurrent(dpy, win, ctx);
    cf_audio_init();
  }

  if (!cf_gl_init(cli.width, cli.height)) {
    fprintf(stderr, "CleverFlash: cf_gl_init failed\n");
    return 1;
  }

  bool loaded = false;
  if (cli.swf_path) loaded = cf_posix_load_source(&g_app.sess, cli.swf_path, cli.base_dir != NULL, cli.flashvars);
  else if (cli.demo_id >= 0) loaded = cf_posix_load_demo(&g_app.sess, (uint32_t)cli.demo_id);
  else loaded = cf_posix_load_demo(&g_app.sess, 0u);
  if (!loaded) return 1;

  if (cli.capture_path) {
    CfTelemetry tel;
    memset(&tel, 0, sizeof(tel));
    for (uint32_t f = 0u; f < cli.frames; f++) {
      float dt = (f == 0u) ? 0.0f : (tel.frame_rate > 0.5f ? (1000.0f / tel.frame_rate + 0.5f) : 33.8f);
      uint8_t ctrl = (!cli.play_mode && f > 0u) ? 0x02u : 0u;
      cf_posix_step(&g_app.sess, dt, -100.0f, -100.0f, 0u, ctrl, 0u, 0u, 0u, g_app.preview_flags,
                    true, false, false, &tel);
    }
    if (!cf_posix_gpu_save_bmp(cli.capture_path)) {
      fprintf(stderr, "CleverFlash: failed to save BMP '%s'\n", cli.capture_path);
      return 1;
    }
    printf("Captured %s (%ux%u, %u frames, draws=%u)\n", cli.capture_path, cli.width, cli.height, cli.frames, tel.draw_calls);
    cf_posix_session_free(&g_app.sess);
    cf_posix_gpu_shutdown();
    cf_io_shutdown();
    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    if (pbuf) glXDestroyPbuffer(dpy, pbuf);
    XCloseDisplay(dpy);
    return 0;
  }
#endif

  g_app.running = true;
  double last_ms = cf_now_ms(), hud_ms = last_ms;
  int fps_frames = 0;
  while (g_app.running) {
    while (XPending(dpy) > 0) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      if (ev.type == ClientMessage && (Atom)ev.xclient.data.l[0] == wm_del) {
        g_app.running = false;
      } else if (ev.type == ConfigureNotify) {
        uint32_t nw = (uint32_t)(ev.xconfigure.width > 1 ? ev.xconfigure.width : 1);
        uint32_t nh = (uint32_t)(ev.xconfigure.height > 1 ? ev.xconfigure.height : 1);
        if (nw != g_app.win_w || nh != g_app.win_h) {
          g_app.win_w = nw; g_app.win_h = nh;
          cf_posix_gpu_resize(nw, nh);
        }
      } else if (ev.type == MotionNotify) {
        g_app.mouse_x = (float)ev.xmotion.x;
        g_app.mouse_y = (float)ev.xmotion.y;
      } else if (ev.type == ButtonPress) {
        g_app.mouse_x = (float)ev.xbutton.x;
        g_app.mouse_y = (float)ev.xbutton.y;
        if (ev.xbutton.button == Button1) g_app.mouse_btns |= 1u;
        else if (ev.xbutton.button == Button3) g_app.mouse_btns |= 2u;
        cf_mouse_push(g_app.mouse_x, g_app.mouse_y, g_app.mouse_btns);
      } else if (ev.type == ButtonRelease) {
        g_app.mouse_x = (float)ev.xbutton.x;
        g_app.mouse_y = (float)ev.xbutton.y;
        if (ev.xbutton.button == Button1) g_app.mouse_btns &= (uint8_t)~1u;
        else if (ev.xbutton.button == Button3) g_app.mouse_btns &= (uint8_t)~2u;
        cf_mouse_push(g_app.mouse_x, g_app.mouse_y, g_app.mouse_btns);
      } else if (ev.type == KeyPress) {
        char txt[8] = { 0 };
        KeySym ks = 0;
        int nch = XLookupString(&ev.xkey, txt, (int)sizeof(txt) - 1, &ks, NULL);
        if (ks >= XK_F1 && ks <= XK_F6) { cf_posix_load_demo(&g_app.sess, (uint32_t)(ks - XK_F1)); continue; }
        g_app.keys_mask |= keysym_to_mask(ks);
        uint16_t ch = (nch > 0 && (unsigned char)txt[0] >= 32u) ? (uint16_t)(unsigned char)txt[0] : 0u;
        cf_key_push(keysym_to_flash_kc(ks), ch, 0u);
      } else if (ev.type == KeyRelease) {
        KeySym ks = XLookupKeysym(&ev.xkey, 0);
        g_app.keys_mask &= ~keysym_to_mask(ks);
        cf_key_push(keysym_to_flash_kc(ks), 0u, 1u);
      }
    }

    double now = cf_now_ms();
    float dt = (float)(now - last_ms);
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 200.0f) dt = 200.0f;
    last_ms = now;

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
    glXSwapBuffers(dpy, win);
#endif

    fps_frames++;
    if (now - hud_ms >= 400.0) {
      double fps = (double)fps_frames * 1000.0 / (now - hud_ms);
      char title[384];
      snprintf(title, sizeof(title), "CleverFlash v1.1.0 (%s) - %s (%.0f FPS | Draws %u)",
               cf_posix_gpu_label(), g_app.sess.label, fps, tel.draw_calls);
      XStoreName(dpy, win, title);
      hud_ms = now;
      fps_frames = 0;
    }
    struct timespec slp = { 0, 2000000L };
    nanosleep(&slp, NULL);
  }

  cf_audio_shutdown();
  cf_posix_session_free(&g_app.sess);
  cf_posix_gpu_shutdown();
  cf_io_shutdown();
#ifndef CF_HAVE_WGPU
  glXMakeCurrent(dpy, None, NULL);
  glXDestroyContext(dpy, ctx);
#endif
  if (win) XDestroyWindow(dpy, win);
  XCloseDisplay(dpy);
  return 0;
}

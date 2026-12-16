// SPDX-License-Identifier: GPL-3.0-or-later
// Opt-in guest adapter for the iOS Bilibili player. The offscreen renderer
// receives decoded images on iDroid but does not submit them to the GPU.
// Select the player's own AVSampleBuffer path at controller setup so that
// foreground playback and Picture in Picture agree on the active renderer.
// The executable, class names and method encoding were checked at runtime.
// Use the public Objective-C runtime ABI without requiring an iOS SDK.
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef struct objc_method *Method;
typedef void (*IMP)(void);
extern const char *getprogname(void);
extern int strcmp(const char *, const char *);
extern Class objc_getClass(const char *);
extern SEL sel_registerName(const char *);
extern Method class_getInstanceMethod(Class, SEL);
extern Class class_getSuperclass(Class);
extern const char *method_getTypeEncoding(Method);
extern IMP method_setImplementation(Method, IMP);

typedef struct objc_object *Object;
typedef unsigned long Renderer;
typedef _Bool (*Switch)(Object, SEL, Renderer);
extern Object send_object(Object, SEL) __asm__("_objc_msgSend");
extern Renderer send_number(Object, SEL) __asm__("_objc_msgSend");
extern void send_void(Object, SEL) __asm__("_objc_msgSend");
extern unsigned char _dispatch_main_q;
extern void dispatch_async_f(void *, void *, void (*)(void *));
extern unsigned long long dispatch_time(unsigned long long, long long);
extern void dispatch_after_f(unsigned long long, void *, void *, void (*)(void *));

enum { kSampleBuffer = 0, kOffscreen = 3 };
static Switch switch_renderer;
static SEL switch_selector;

static Method own_method(Class cls, SEL selector, const char *expected) {
  if (!cls) return 0;
  Method m = class_getInstanceMethod(cls, selector);
  Class parent = class_getSuperclass(cls);
  if (!m || (parent && m == class_getInstanceMethod(parent, selector))) return 0;
  const char *signature = method_getTypeEncoding(m);
  return signature && !strcmp(signature, expected) ? m : 0;
}

static _Bool prefer_sample_buffer(Object controller, SEL selector) {
  (void)controller;
  (void)selector;
  return 1;
}

// The system video decoder can return effectively empty NV12 pictures on
// some H.264 streams. The player's own decoder rendered the same streams in
// colour in an on/off/on test. Keep the sample-buffer display path in use.
static _Bool enable_hw_codec(Object config, SEL selector) {
  (void)config;
  (void)selector;
  return 0;
}

// The player requests the current renderer again on both PiP transitions.
// On return the original layer still reports "rendering" but its pictures
// stay in the PiP host. Let the transition settle, then ask the player to
// recreate its own layer. Avoid changing background or detached players.
static void restore_display(void *context) {
  Object view = context;
  Object app = send_object((Object)objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
  if (app && send_number(app, sel_registerName("applicationState")) == 0 &&
      send_object(view, sel_registerName("window")) &&
      send_number(view, sel_registerName("getCurrentRenderer")) == kSampleBuffer) {
    switch_renderer(view, switch_selector, kOffscreen);
    switch_renderer(view, switch_selector, kSampleBuffer);
  }
  send_void(view, sel_registerName("release"));
}

static _Bool select_renderer(Object view, SEL sel, Renderer kind) {
  _Bool changed = switch_renderer(view, sel, kind);
  if (kind == kSampleBuffer) {
    dispatch_after_f(dispatch_time(0, 950000000LL), &_dispatch_main_q,
                     send_object(view, sel_registerName("retain")), restore_display);
  }
  return changed;
}

static void configure_player(void *ctx) {
  (void)ctx;
  const char *program = getprogname();
  if (!program || strcmp(program, "bili-universal")) return;
  Class player = objc_getClass("BFCPlayerControllerV2");
  Class view = objc_getClass("IJKVideoRenderer");
  if (!player || !view || !objc_getClass("IJKSampleBufferWrapView") ||
      !objc_getClass("IJKBGROffscreenWrapView")) return;
  // The name refers to the player's existing compatibility policy. No
  // device identity or system-wide Metal capabilities are changed.
  Method choice = own_method(player, sel_registerName("forceUseSampleBufferForM1Mac"), "B16@0:8");
  switch_selector = sel_registerName("switchRenderer:");
  Method change = own_method(view, switch_selector, "B24@0:8Q16");
  if (!choice || !change || !own_method(view, sel_registerName("getCurrentRenderer"), "Q16@0:8"))
    return;
  switch_renderer = (Switch)method_setImplementation(change, (IMP)select_renderer);
  method_setImplementation(choice, (IMP)prefer_sample_buffer);

  // Older player versions may have only the renderer policy above.
  Method hw = own_method(objc_getClass("IJKMediaConfigParams"), sel_registerName("enableHwCodec"), "B16@0:8");
  if (hw) method_setImplementation(hw, (IMP)enable_hw_codec);
}

// Synchronous configuration during image loading exhausted the main stack
// in CoreFoundation and malloc on build 686. Let the main queue run first.
__attribute__((constructor)) static void prepare_player(void) {
  dispatch_async_f(&_dispatch_main_q, 0, configure_player);
}

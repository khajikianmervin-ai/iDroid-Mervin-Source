// SPDX-License-Identifier: GPL-3.0-or-later
// Host-side fake Objective-C/libdispatch test for guest/video/bili-sample.c.
// Compiled as a separate translation unit alongside the production adapter.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct test_class *Class;
typedef const char *SEL;
typedef struct test_method *Method;
typedef void (*IMP)(void);
typedef struct test_object *Object;
typedef unsigned long Renderer;
typedef _Bool (*SwitchFn)(Object, SEL, Renderer);
typedef _Bool (*ChoiceFn)(Object, SEL);

enum { kSampleBuffer = 0, kOffscreen = 3 };

struct test_method { SEL selector, encoding; IMP imp; };
struct test_class { Class super; Method own[2]; int count; };
struct test_object { Object window; Renderer renderer; int retains, releases; };
struct timer_call {
  int calls; unsigned long long when; void *queue, *context; void (*work)(void *);
};

static const char *program_name;
static int failures, class_lookups, async_calls, switch_count;
static unsigned long app_state;
static void *async_queue, *async_context;
static void (*async_work)(void *);
static struct timer_call timer;
static Renderer switch_kinds[4];
static int config_present;
static struct test_class player, view_class, config_class, parent, simple_class;
static struct test_method policy, switcher, current, getter;
static struct test_object view, window, config;

static void expect(int ok, const char *what) {
  if (!ok) { fprintf(stderr, "FAIL: %s\n", what); failures++; }
}

static void inert_method(void) {}

static _Bool original_switch(Object object, SEL selector, Renderer kind) {
  expect(object == &view && !strcmp(selector, "switchRenderer:"), "original switch arguments");
  if (switch_count < 4) switch_kinds[switch_count] = kind;
  switch_count++;
  return kind == kSampleBuffer;
}

static _Bool original_getter(Object object, SEL selector) {
  expect(object == &config && !strcmp(selector, "enableHwCodec"), "original getter arguments");
  return 1;
}

uintptr_t host_msg_send(void *object, SEL selector) __asm__("_objc_msgSend");
uintptr_t host_msg_send(void *object, SEL selector) {
  if (!strcmp(selector, "sharedApplication")) return (uintptr_t)&simple_class;
  if (!strcmp(selector, "applicationState")) return app_state;
  struct test_object *obj = object;
  if (!strcmp(selector, "window")) return (uintptr_t)obj->window;
  if (!strcmp(selector, "getCurrentRenderer")) return obj->renderer;
  if (!strcmp(selector, "retain")) { obj->retains++; return (uintptr_t)obj; }
  if (!strcmp(selector, "release")) { obj->releases++; return 0; }
  expect(0, "unexpected Objective-C selector");
  return 0;
}

const char *getprogname(void) { return program_name; }

Class objc_getClass(const char *name) {
  class_lookups++;
  if (!strcmp(name, "BFCPlayerControllerV2")) return &player;
  if (!strcmp(name, "IJKVideoRenderer")) return &view_class;
  if (!strcmp(name, "IJKMediaConfigParams")) return config_present ? &config_class : NULL;
  if (!strcmp(name, "IJKSampleBufferWrapView") || !strcmp(name, "IJKBGROffscreenWrapView") ||
      !strcmp(name, "UIApplication")) return &simple_class;
  return NULL;
}

SEL sel_registerName(const char *name) { return name; }
Class class_getSuperclass(Class cls) { return cls ? cls->super : NULL; }
const char *method_getTypeEncoding(Method method) { return method ? method->encoding : NULL; }

Method class_getInstanceMethod(Class cls, SEL selector) {
  for (; cls; cls = cls->super)
    for (int i = 0; i < cls->count; i++)
      if (!strcmp(cls->own[i]->selector, selector)) return cls->own[i];
  return NULL;
}

IMP method_setImplementation(Method method, IMP imp) {
  IMP previous = method->imp; method->imp = imp; return previous;
}

unsigned char _dispatch_main_q;
void dispatch_async_f(void *queue, void *context, void (*work)(void *)) {
  async_calls++; async_queue = queue; async_context = context; async_work = work;
}
unsigned long long dispatch_time(unsigned long long base, long long delta) {
  (void)base; return (unsigned long long)delta;
}
void dispatch_after_f(unsigned long long when, void *queue, void *context,
                      void (*work)(void *)) {
  timer = (struct timer_call){timer.calls + 1, when, queue, context, work};
}

static void reset(const char *name) {
  program_name = name; class_lookups = 0; switch_count = 0; app_state = 0;
  config_present = 1; timer = (struct timer_call){0}; view = (struct test_object){0};
  config = (struct test_object){0}; parent = (struct test_class){0};
  player = (struct test_class){.own = {&policy}, .count = 1};
  view_class = (struct test_class){.own = {&switcher, &current}, .count = 2};
  config_class = (struct test_class){.own = {&getter}, .count = 1};
  policy = (struct test_method){"forceUseSampleBufferForM1Mac", "B16@0:8", (IMP)inert_method};
  switcher = (struct test_method){"switchRenderer:", "B24@0:8Q16", (IMP)original_switch};
  current = (struct test_method){"getCurrentRenderer", "Q16@0:8", (IMP)inert_method};
  getter = (struct test_method){"enableHwCodec", "B16@0:8", (IMP)original_getter};
}

static int unchanged(void) {
  return policy.imp == (IMP)inert_method && switcher.imp == (IMP)original_switch &&
         current.imp == (IMP)inert_method && getter.imp == (IMP)original_getter;
}
static void inherit(struct test_class *cls, Method method) {
  for (int i = 0; i < cls->count; i++)
    if (cls->own[i] == method) cls->own[i] = cls->own[--cls->count];
  cls->super = &parent;
  parent = (struct test_class){.own = {method}, .count = 1};
}

static void clear_calls(void) { timer = (struct timer_call){0}; switch_count = 0; }
static void configure(void) { if (async_work) async_work(async_context); }
static void reject(const char *what) { configure(); expect(unchanged(), what); }
static _Bool choose_sample_buffer(void) { return ((ChoiceFn)policy.imp)(&view, "forceUseSampleBufferForM1Mac"); }
static _Bool choose_hw_codec(void) { return ((ChoiceFn)getter.imp)(&config, "enableHwCodec"); }
static _Bool switch_to(Object target, Renderer kind) { return ((SwitchFn)switcher.imp)(target, "switchRenderer:", kind); }
static int renderer_installed(void) {
  return policy.imp != (IMP)inert_method && switcher.imp != (IMP)original_switch &&
         current.imp == (IMP)inert_method && choose_sample_buffer();
}

static void test_constructor(void) {
  expect(async_calls == 1 && async_queue == &_dispatch_main_q && !async_context && async_work &&
             class_lookups == 0,
         "constructor defers all Objective-C access to the main queue");
}

static void test_rejections(void) {
  reset(NULL); configure();
  expect(class_lookups == 0 && unchanged(), "null process name is ignored");
  reset("bili-universal-extra"); configure();
  expect(class_lookups == 0 && unchanged(), "other process name is ignored");
  struct abi_case { Method method; const char *encoding, *what; } abi[] = {
      {&policy, "B16@0:16", "wrong policy ABI is ignored"},
      {&switcher, "B24@0:8I16", "wrong switchRenderer ABI is ignored"},
      {&current, "Q8@0:8", "wrong getCurrentRenderer ABI is ignored"},
  };
  for (size_t i = 0; i < sizeof abi / sizeof abi[0]; i++) {
    reset("bili-universal"); abi[i].method->encoding = abi[i].encoding;
    reject(abi[i].what);
  }
  reset("bili-universal"); inherit(&player, &policy);
  reject("inherited policy method is ignored");
  reset("bili-universal"); inherit(&view_class, &switcher);
  reject("inherited switchRenderer is ignored");
  reset("bili-universal"); inherit(&view_class, &current);
  reject("inherited getCurrentRenderer is ignored");
}

static void test_decoder_compatibility(void) {
  struct decoder_case { int present, inherited; const char *encoding, *what; } cases[] = {
      {0, 0, "B16@0:8", "missing config class leaves decoder and renderer policy unchanged"},
      {1, 1, "B16@0:8", "inherited enableHwCodec leaves decoder and renderer policy unchanged"},
      {1, 0, "B16@0:16", "wrong enableHwCodec ABI leaves decoder and renderer policy unchanged"},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    reset("bili-universal"); config_present = cases[i].present;
    if (cases[i].inherited) inherit(&config_class, &getter);
    getter.encoding = cases[i].encoding;
    configure();
    expect(renderer_installed() && getter.imp == (IMP)original_getter, cases[i].what);
  }
}

static void expect_skipped(const char *what, unsigned long state, Object window_ptr,
                           Renderer renderer) {
  view = (struct test_object){.window = window_ptr, .renderer = renderer};
  app_state = state;
  clear_calls();
  expect(switch_to(&view, kSampleBuffer) && timer.calls == 1 && timer.work && view.retains == 1,
         "guard case schedules a retained restore");
  if (timer.work) timer.work(timer.context);
  expect(switch_count == 1 && view.retains == 1 && view.releases == 1, what);
}

static void test_success_and_callbacks(void) {
  reset("bili-universal");
  expect(getter.imp == (IMP)original_getter,
         "decoder getter is not installed before deferred setup");
  configure();
  expect(policy.imp != (IMP)inert_method && switcher.imp != (IMP)original_switch &&
             current.imp == (IMP)inert_method && getter.imp != (IMP)original_getter &&
             choose_sample_buffer() && !choose_hw_codec(),
         "valid setup installs renderer policy and decoder getter returning NO");

  view = (struct test_object){.window = &window, .renderer = kSampleBuffer};
  clear_calls();
  expect(!switch_to(&view, kOffscreen) && switch_count == 1 && switch_kinds[0] == kOffscreen &&
             timer.calls == 0 && view.retains == 0 && view.releases == 0,
         "non-sample switch returns original result without retaining or scheduling");

  clear_calls();
  expect(switch_to(&view, kSampleBuffer) && switch_count == 1 && switch_kinds[0] == kSampleBuffer &&
             timer.calls == 1 && timer.when == 950000000ULL &&
             timer.queue == &_dispatch_main_q && timer.context == &view && timer.work &&
             view.retains == 1 && view.releases == 0,
         "sample-buffer switch returns original result and defers a retained restore");
  if (timer.work) timer.work(timer.context);
  expect(switch_count == 3 && switch_kinds[1] == kOffscreen && switch_kinds[2] == kSampleBuffer &&
             timer.calls == 1 && view.retains == 1 && view.releases == 1,
         "foreground restore switches offscreen then sample and balances retains");

  expect_skipped("background restore does not switch", 1, &window, kSampleBuffer);
  expect_skipped("detached restore does not switch", 0, NULL, kSampleBuffer);
  expect_skipped("non-sample renderer restore does not switch", 0, &window, kOffscreen);
}

int main(void) {
  test_constructor(); test_rejections(); test_decoder_compatibility(); test_success_and_callbacks();
  if (failures) { fprintf(stderr, "bili-sample-test: %d failure(s)\n", failures); return 1; }
  puts("bili-sample-test: passed");
  return 0;
}

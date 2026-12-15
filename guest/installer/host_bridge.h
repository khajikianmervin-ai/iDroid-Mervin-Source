// SPDX-License-Identifier: GPL-3.0-or-later
// Interface names: nst/iOS-Runtime-Headers, BulletinBoard.framework/BBObserver.h,
// BBBulletin.h and protocols/BBObserverDelegate.h. Runtime availability is checked.
#import <Foundation/Foundation.h>

@interface IDroidBulletin : NSObject
@property(readonly) NSString *sectionID, *bulletinID, *title, *message;
@end
@interface IDroidBulletinObserver : NSObject
- (instancetype)initWithQueue:(dispatch_queue_t)queue;
- (void)setDelegate:(id)delegate;
- (void)setObserverFeed:(unsigned long long)feed;
- (void)clearBulletins:(NSArray *)identifiers inSection:(NSString *)section;
- (void)invalidate;
@end

static void hostEvent(NSDictionary *event) {
  NSData *json = [NSJSONSerialization dataWithJSONObject:event options:0 error:nil];
  if (!json.length || json.length > 4094) return;
  NSMutableData *line = [json mutableCopy];
  [line appendBytes:"\n" length:1];
  int fd = open("/dev/idroid-host-events", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return;
  ssize_t n;
  do { n = write(fd, line.bytes, line.length); } while (n < 0 && errno == EINTR);
  close(fd);
}
static NSString *hostString(id value, NSUInteger maximum) {
  if (![value isKindOfClass:NSString.class]) return @"";
  NSString *text = value;
  return text.length <= maximum ? text : [text substringToIndex:maximum];
}
static BOOL hostBundle(NSString *value) {
  if (![value isKindOfClass:NSString.class] || !value.length || value.length > 255) return NO;
  NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
      @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-"];
  return [value rangeOfCharacterFromSet:allowed.invertedSet].location == NSNotFound;
}
@interface IDroidBulletinLink : NSObject
@property(strong) IDroidBulletinObserver *observer;
@property(strong) dispatch_queue_t queue;
@property BOOL connected;
@property(copy) NSString *session;
- (void)configure:(BOOL)enabled session:(NSString *)session;
- (void)dismiss:(NSString *)bulletin bundle:(NSString *)bundle;
@end
@implementation IDroidBulletinLink
- (instancetype)init {
  if ((self = [super init])) _queue = dispatch_queue_create("dev.idroid.bulletins", DISPATCH_QUEUE_SERIAL);
  return self;
}
- (void)emit:(NSDictionary *)event {
  if (!self.session.length) return;
  NSMutableDictionary *tagged = [event mutableCopy]; tagged[@"session"] = self.session; hostEvent(tagged);
}
- (void)publish:(IDroidBulletin *)bulletin kind:(NSString *)kind {
  @try {
    if (!self.observer || !hostBundle(bulletin.sectionID) || !bulletin.bulletinID.length) return;
    [self emit:@{@"kind":kind, @"bundle":bulletin.sectionID, @"bulletin":hostString(bulletin.bulletinID, 256),
                @"title":hostString(bulletin.title, 120), @"body":hostString(bulletin.message, 500)}];
  } @catch (NSException *exception) { NSLog(@"notification interface unavailable: %@", exception.name); }
}
- (void)configure:(BOOL)enabled session:(NSString *)session {
  dispatch_async(self.queue, ^{
    @try {
      if (![self.session isEqual:session]) {
        [self.observer invalidate]; self.observer = nil; self.connected = NO;
        self.session = session;
      }
      if (!enabled) {
        [self.observer invalidate]; self.observer = nil; self.connected = NO;
        [self emit:@{@"kind":@"status", @"ok":@NO}]; return;
      }
      if (!self.observer) {
        dlopen("/System/Library/PrivateFrameworks/BulletinBoard.framework/BulletinBoard", RTLD_NOW);
        Class cls = NSClassFromString(@"BBObserver");
        if (![cls instancesRespondToSelector:@selector(initWithQueue:)] ||
            ![cls instancesRespondToSelector:@selector(setObserverFeed:)] ||
            ![cls instancesRespondToSelector:@selector(setDelegate:)]) {
          [self emit:@{@"kind":@"status", @"ok":@NO}]; return;
        }
        self.observer = [(IDroidBulletinObserver *)[cls alloc] initWithQueue:self.queue];
        [self.observer setDelegate:self];
        [self.observer setObserverFeed:1];
      }
      [self emit:@{@"kind":@"status", @"ok":@(self.connected)}];
    } @catch (NSException *exception) {
      self.observer = nil; self.connected = NO;
      [self emit:@{@"kind":@"status", @"ok":@NO}];
    }
  });
}
- (void)dismiss:(NSString *)bulletin bundle:(NSString *)bundle {
  dispatch_async(self.queue, ^{
    @try {
      if ([self.observer respondsToSelector:@selector(clearBulletins:inSection:)])
        [self.observer clearBulletins:@[bulletin] inSection:bundle];
    } @catch (NSException *exception) { NSLog(@"notification dismiss unavailable: %@", exception.name); }
  });
}
- (void)observer:(id)observer noteServerConnectionStateChanged:(BOOL)connected {
  if (observer != self.observer) return;
  self.connected = connected;
  if (!connected) {
    IDroidBulletinObserver *previous = self.observer;
    self.observer = nil;
    @try { [previous invalidate]; } @catch (NSException *exception) { }
  }
  [self emit:@{@"kind":@"status", @"ok":@(connected)}];
}
- (void)observer:(id)observer addBulletin:(IDroidBulletin *)bulletin forFeed:(unsigned long long)feed {
  if (observer != self.observer) return;
  [self publish:bulletin kind:@"notification"];
}
- (void)observer:(id)observer addBulletin:(IDroidBulletin *)bulletin forFeed:(unsigned long long)feed
    playLightsAndSirens:(BOOL)play withReply:(void (^)(BOOL))reply {
  if (observer == self.observer) [self publish:bulletin kind:@"notification"];
  if (reply) reply(NO);
}
- (void)observer:(id)observer modifyBulletin:(IDroidBulletin *)bulletin {
  if (observer != self.observer) return;
  [self publish:bulletin kind:@"notification"];
}
- (void)observer:(id)observer modifyBulletin:(IDroidBulletin *)bulletin forFeed:(unsigned long long)feed {
  if (observer != self.observer) return;
  [self publish:bulletin kind:@"notification"];
}
- (void)observer:(id)observer removeBulletin:(IDroidBulletin *)bulletin {
  if (observer != self.observer) return;
  [self publish:bulletin kind:@"remove"];
}
- (void)observer:(id)observer removeBulletin:(IDroidBulletin *)bulletin forFeed:(unsigned long long)feed {
  if (observer != self.observer) return;
  [self publish:bulletin kind:@"remove"];
}
@end

static IDroidBulletinLink *bulletinLink(void) {
  static IDroidBulletinLink *link;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ link = [IDroidBulletinLink new]; });
  return link;
}
// Accessed only by the serial quick-action control reader.
static NSString *hostSession;
static NSMutableDictionary<NSString *, NSDictionary *> *hostReplies;
static void hostReply(NSString *kind, NSString *nonce, BOOL ok, BOOL retryable) {
  NSDictionary *reply = @{ @"kind":kind, @"nonce":nonce, @"session":hostSession, @"ok":@(ok),
                           @"retryable":@(retryable) };
  if (ok) {
    if (!hostReplies) hostReplies = [NSMutableDictionary new];
    if (hostReplies.count >= 64) [hostReplies removeObjectForKey:hostReplies.allKeys.firstObject];
    hostReplies[nonce] = reply;
  }
  hostEvent(reply);
}
static void runHostRequest(void) {
  int fd = open("/dev/idroid-app-request", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  char bytes[4097]; size_t used = 0;
  while (used < sizeof bytes) {
    ssize_t n = read(fd, bytes + used, sizeof bytes - used);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    used += n;
  }
  close(fd);
  if (!used || used > 4096) return;
  id value = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:bytes length:used] options:0 error:nil];
  if (![value isKindOfClass:NSDictionary.class]) return;
  NSDictionary *request = value;
  NSString *kind = request[@"kind"], *bundle = request[@"bundle"];
  NSString *nonce = hostString(request[@"nonce"], 64);
  NSString *session = request[@"session"];
  if (!nonce.length || ![session isKindOfClass:NSString.class] || session.length != 36) return;
  if (![hostSession isEqual:session]) { hostSession = [session copy]; hostReplies = nil; }
  if (hostReplies[nonce]) { hostEvent(hostReplies[nonce]); return; }
  if ([kind isEqual:@"configure"]) {
    [bulletinLink() configure:[request[@"enabled"] isKindOfClass:NSNumber.class] && [request[@"enabled"] boolValue] session:session];
    hostReply(@"ack", nonce, YES, NO); return;
  }
  if (!hostBundle(bundle)) return;
  if ([kind isEqual:@"launch"]) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
    LSApplicationWorkspace *workspace = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
    BOOL installed = NO, ok = NO;
    @try {
      installed = [workspace applicationIsInstalled:bundle];
      ok = installed && [workspace openApplicationWithBundleID:bundle];
    } @catch (NSException *exception) { NSLog(@"launch unavailable: %@", exception.name); }
    hostReply(@"launch", nonce, ok, installed && !ok);
  } else if ([kind isEqual:@"dismiss"]) {
    NSString *bulletin = hostString(request[@"bulletin"], 256);
    if (bulletin.length) { [bulletinLink() dismiss:bulletin bundle:bundle]; hostReply(@"ack", nonce, YES, NO); }
  }
}

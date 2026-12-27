// SPDX-License-Identifier: GPL-3.0-or-later
#import "Sync.h"
#import <objc/runtime.h>

// Calls from iOS's Phone go out through Android (PhoneCalls.java), whose own call screen shows
// them, and both call logs have the calls of both. iOS's callservicesd needs a modem and does
// not run here; this daemon answers in its place, on the few of its services that an app asks
// before it lets the user dial.

@interface NSObject (SyncCalls)
+ (NSXPCInterface*)callCapabilitiesServerXPCInterface;
+ (NSXPCInterface*)callProviderManagerServerXPCInterface;
- (NSString*)uniqueProxyIdentifier;
- (id)initWithUniqueProxyIdentifier:(NSString*)identifier endpointOnCurrentDevice:(BOOL)here;
- (void)setProvider:(id)provider;
- (void)setHandle:(id)handle;
- (void)setOutgoing:(BOOL)outgoing;
- (void)setCallStatus:(int)status;
- (void)setDisconnectedReason:(int)reason;
- (void)setDateConnected:(NSDate*)date;
- (void)handleCurrentCallsChanged:(NSArray*)calls callDisconnected:(id)call;
- (id)initWithIdentifier:(NSString*)identifier;
- (void)setLocalizedName:(NSString*)name;
- (void)setBundleIdentifier:(NSString*)identifier;
- (void)setSupportsAudioOnly:(BOOL)supports;
- (void)setSupportsRecents:(BOOL)supports;
- (void)setSupportsCurrentPlatform:(BOOL)supports;
- (void)setSupportedHandleTypes:(NSSet*)types;
- (NSString*)identifier;
- (id)provider;
- (id)handle;
- (NSString*)value;
- (void)setSupportsPrimaryCalling:(BOOL)supports;
- (void)setSupportsBasebandCalling:(BOOL)supports;
- (void)setSupportsDisplayingTelephonyCalls:(BOOL)supports;
- (void)setCtCapabilitiesValid:(BOOL)valid;
- (void)setSenderIdentityCapabilitiesStateByUUID:(NSDictionary*)states;

+ (unsigned)CHCallStatusForCallWithDuration:(double)seconds isOriginated:(BOOL)originated isAnswered:(BOOL)answered;
- (NSArray*)uncoalescedRecentCallsSync;
- (void)addArrayToCallHistory:(NSArray*)calls;
- (void)deleteTheseCalls:(NSArray*)calls;
- (NSString*)uniqueId;
- (void)setUniqueId:(NSString*)identifier;
- (NSString*)callerId;
- (void)setCallerId:(NSString*)number;
- (void)setName:(NSString*)name;
- (void)setServiceProvider:(NSString*)provider;
- (NSDate*)date;
- (void)setDate:(NSDate*)date;
- (double)duration;
- (void)setDuration:(double)seconds;
- (unsigned)callStatus;
- (void)setCallType:(unsigned)type;
- (void)setMediaType:(NSInteger)type;
- (void)setHandleType:(NSInteger)type;
- (void)setMobileOriginated:(BOOL)originated;
- (void)setRead:(BOOL)read;
- (id)initWithType:(NSInteger)type value:(NSString*)value;
- (void)setRemoteParticipantHandles:(NSSet*)handles;
@end

static NSString* const kService = @"com.apple.telephonyutilities.callservicesdaemon.";
static NSString* const kTelephony = @"com.apple.coretelephony";
enum { kPhoneNumber = 2 };                                                    // TUHandle's and CHHandle's types
enum { kActive = 1, kSending = 3, kDisconnected = 6 };                       // TUCall's status
enum { kHungUp = 1 };                                                         // and its disconnectedReason
enum { kNormalCall = 1, kAudio = 1 };                                         // CHRecentCall's
enum { kIncoming = 1, kOutgoing = 2, kMissed = 8, kOutgoingUnanswered = 16 };  // its callStatus

static bool shared;  // Android has sent its calls: it takes iOS's as well

// The provider of the phone's own calls, as callservicesd describes it.
static id telephony(void) {
  id provider = [[NSClassFromString(@"TUCallProvider") alloc] initWithIdentifier:kTelephony];
  [provider setLocalizedName:@"Phone"];
  [provider setBundleIdentifier:@"com.apple.mobilephone"];
  [provider setSupportsAudioOnly:YES];
  [provider setSupportsRecents:YES];
  [provider setSupportsCurrentPlatform:YES];
  [provider setSupportedHandleTypes:[NSSet setWithObject:@(kPhoneNumber)]];
  return provider;
}

@interface SyncCallCapabilities : SyncService
@end
@implementation SyncCallCapabilities
- (void)registerClient:(id)client {}
- (void)unregisterClient:(id)client {}
- (void)callCapabilitiesState:(void (^)(id))reply {
  id state = [NSClassFromString(@"TUCallCapabilitiesState") new];
  [state setSupportsPrimaryCalling:YES];
  [state setSupportsBasebandCalling:YES];
  [state setSupportsDisplayingTelephonyCalls:YES];
  [state setCtCapabilitiesValid:YES];
  [state setSenderIdentityCapabilitiesStateByUUID:@{}];
  reply(state);
}
@end

@interface SyncCallProviders : SyncService
@end
@implementation SyncCallProviders
- (void)registerClient:(id)client {}
- (void)unregisterClient:(id)client {}
- (void)donateUserIntentForProviderWithIdentifier:(NSString*)identifier {}
- (void)donateBackgroundCallIntentForProviderWithIdentifier:(NSString*)identifier {}
- (void)defaultAppProvider:(void (^)(id))reply { reply(telephony()); }
- (void)sortedProviders:(void (^)(NSArray*))reply { reply(@[ telephony() ]); }
- (void)providersByIdentifier:(void (^)(NSDictionary*, NSDictionary*, NSDictionary*))reply {
  NSDictionary* providers = @{kTelephony : telephony()};
  reply(providers, providers, @{});
}
@end

@interface SyncCallCenter : SyncService
@end
@implementation SyncCallCenter {
  NSArray* calls;
}
// Phone, Contacts and the like may place calls, not any app.
- (bool)serves:(NSXPCConnection*)connection {
  id rights = [connection valueForEntitlement:@"com.apple.telephonyutilities.callservicesd"];
  return [rights isKindOfClass:[NSArray class]] && [rights containsObject:@"modify-calls"];
}
- (void)registerClient:(id)client {}
- (void)unregisterClient:(id)client {}
- (void)requestInitialState:(void (^)(NSArray*))reply { reply(calls ?: @[]); }
- (void)fetchCurrentCallUpdates:(void (^)(NSArray*))reply { reply(calls ?: @[]); }
- (void)fetchAnonymousXPCEndpoint:(void (^)(id, NSError*))reply { reply([self anonymous], nil); }
- (void)tellCalls:(NSArray*)now ended:(id)ended {
  calls = now;
  for (NSXPCConnection* connection in [self connections]) [connection.remoteObjectProxy handleCurrentCallsChanged:now callDisconnected:ended];
}
// The call is Android's, on a screen of its own: iOS's opens for it, and closes again.
- (id)dial:(id)request {
  NSString* number = [[request handle] value];
  if (!number.length || ![[[request provider] identifier] isEqualToString:kTelephony]) return nil;
  id call = [[NSClassFromString(@"TUProxyCall") alloc] initWithUniqueProxyIdentifier:[request uniqueProxyIdentifier]
                                                             endpointOnCurrentDevice:YES];
  [call setProvider:[request provider]];
  [call setHandle:[request handle]];
  [call setOutgoing:YES];
  [call setCallStatus:kSending];
  dispatch_async(dispatch_get_main_queue(), ^{
    tell(@{@"type" : @"dial", @"number" : number});
    [self tellCalls:@[ call ] ended:nil];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
      // One that was never connected has failed, and iOS says so.
      if (shared) {
        [call setDateConnected:[NSDate date]];
        [call setCallStatus:kActive];
        [self tellCalls:@[ call ] ended:nil];
        [call setDisconnectedReason:kHungUp];
      }
      [call setCallStatus:kDisconnected];
      [self tellCalls:@[] ended:call];
    });
  });
  return call;
}
- (void)dialWithRequest:(id)request reply:(void (^)(id, NSArray*, NSError*))reply {
  id call = [self dial:request];
  reply(call, call ? @[ call ] : @[], nil);
}
- (void)dialWithRequest:(id)request displayContext:(id)context { [self dial:request]; }
@end

// Each reads the calls once and keeps them: a new one for every look.
static id history(void) { return [NSClassFromString(@"CHManager") new]; }

// The calls of Android's log that iOS's has or had: its key for each, and iOS's.
static NSDictionary* taken(void) { return [kept() dictionaryForKey:@"calls"] ?: @{}; }

static id recentCall(NSDictionary* call, NSString* identifier) {
  NSString* number = call[@"number"];
  const bool outgoing = [call[@"outgoing"] boolValue], answered = [call[@"answered"] boolValue];
  id c = [NSClassFromString(@"CHRecentCall") new];
  [c setUniqueId:identifier];
  [c setServiceProvider:@"com.apple.Telephony"];
  [c setCallType:kNormalCall];
  [c setMediaType:kAudio];
  [c setDate:[NSDate dateWithTimeIntervalSince1970:[call[@"date"] doubleValue] / 1000]];
  [c setDuration:[call[@"duration"] doubleValue]];
  [c setCallStatus:outgoing ? (answered ? kOutgoing : kOutgoingUnanswered) : answered ? kIncoming : kMissed];
  [c setMobileOriginated:outgoing];
  [c setRead:![call[@"new"] boolValue]];
  if (number.length) {
    [c setCallerId:number];
    [c setHandleType:kPhoneNumber];
    id handle = [[NSClassFromString(@"CHHandle") alloc] initWithType:kPhoneNumber value:number];
    if (handle) [c setRemoteParticipantHandles:[NSSet setWithObject:handle]];
  }
  if ([call[@"name"] length]) [c setName:call[@"name"]];
  return c;
}

// Gone from Android; iOS's history has them still for a moment after they are deleted there.
static NSMutableSet* gone;

// Android's log, whole: what is new in it is to be in iOS's, and what has gone from it is not.
static void take(NSArray* calls) {
  NSDictionary* before = taken();
  NSMutableDictionary* now = [NSMutableDictionary new];
  NSMutableArray* added = [NSMutableArray new];
  for (NSDictionary* call in calls) {
    NSString* key = call[@"key"];
    if (!(now[key] = before[key])) {
      now[key] = [NSUUID UUID].UUIDString;
      [added addObject:recentCall(call, now[key])];
    }
  }
  if (!gone) gone = [NSMutableSet new];
  for (NSString* key in before)
    if (!now[key]) [gone addObject:before[key]];
  // First, so that none of them looks like one of iOS's own.
  [kept() setObject:now forKey:@"calls"];
  id all = history();
  if (added.count) [all addArrayToCallHistory:added];
  NSMutableArray* old = [NSMutableArray new];
  for (id call in [all uncoalescedRecentCallsSync])
    if ([gone containsObject:[call uniqueId]]) [old addObject:call];
  if (old.count) [all deleteTheseCalls:old];
}

// iOS's own calls: FaceTime's and other apps'. Android's side knows which it has.
static void give(void) {
  NSSet* androids = [NSSet setWithArray:taken().allValues];
  NSMutableArray* calls = [NSMutableArray new];
  for (id call in [history() uncoalescedRecentCallsSync]) {
    NSString* identifier = [call uniqueId];
    if (!identifier || [androids containsObject:identifier] || [gone containsObject:identifier]) continue;
    const unsigned status = [call callStatus];
    [calls addObject:@{
      @"id" : identifier,
      @"number" : [call callerId] ?: @"",
      @"date" : @((long long)([call date].timeIntervalSince1970 * 1000)),
      @"duration" : @((long long)[call duration]),
      @"outgoing" : @((bool)(status & (kOutgoing | kOutgoingUnanswered))),
      @"answered" : @((bool)(status & (kIncoming | kOutgoing))),
    }];
  }
  tell(@{@"type" : @"calls-made", @"calls" : calls});
}

static NSXPCInterface* interfaceOf(const char* protocol) {
  Protocol* p = objc_getProtocol(protocol);
  return p ? [NSXPCInterface interfaceWithProtocol:p] : nil;
}

void startCalls(void) {
  if (framework("TelephonyUtilities")) {
    [[SyncCallCapabilities new] serve:[kService stringByAppendingString:@"callcapabilities"]
                                 with:[NSClassFromString(@"TUCallCapabilitiesXPCClient") callCapabilitiesServerXPCInterface]
                              telling:nil];
    [[SyncCallProviders new] serve:[kService stringByAppendingString:@"callprovidermanager"]
                              with:[NSClassFromString(@"TUCallProviderManagerXPCClient") callProviderManagerServerXPCInterface]
                           telling:nil];
    [[SyncCallCenter new] serve:[kService stringByAppendingString:@"callstatecontroller"]
                           with:interfaceOf("TUCallCenterXPCServer")
                        telling:interfaceOf("TUCallCenterXPCClient")];
  }
  onMessage(@"calls", ^(NSDictionary* message) {
    shared = true;
    if (!framework("CallHistory")) return;
    static id watching;  // it tells of what changes
    take(message[@"calls"]);
    give();
    if (watching) return;
    watching = history();
    [watching uncoalescedRecentCallsSync];
    [[NSNotificationCenter defaultCenter] addObserverForName:@"kCallHistoryDatabaseChangedNotification"
                                                      object:nil
                                                       queue:nil
                                                  usingBlock:^(id notification) {
                                                    dispatch_async(dispatch_get_main_queue(), ^{ give(); });
                                                  }];
  });
}

// SPDX-License-Identifier: GPL-3.0-or-later
#import "Sync.h"
#include <sqlite3.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// Text messages. iOS sends and receives them through CommCenter, which drives the modem and does
// not run here. This answers for it what Messages needs: there is one SIM, a message to send goes
// to Android, and one that Android received waits here until iOS has fetched it. There are two
// services: one tells of the SIM and that a message came, the other, older one carries the
// messages themselves. What Android has had for longer goes into iOS's own store of messages
// instead, through imagent, which keeps it: with its date, and without a notification.

@interface NSObject (SyncMessages)
- (NSXPCInterface*)remoteInterface;
- (NSXPCInterface*)exportedInterface;
- (id)initWithUUID:(NSUUID*)uuid andSlot:(long)slot;
- (void)setSubscriptions:(NSArray*)subscriptions;
- (void)setSubscriptionsInUse:(NSArray*)subscriptions;
- (void)setSubscriptionsValid:(NSNumber*)valid;
- (void)setVoicePreferred:(id)subscription;
- (void)setDataPreferred:(id)subscription;
- (void)setLabel:(NSString*)label;
- (void)setLabelID:(NSString*)label;
- (void)setPhoneNumber:(NSString*)number;
- (void)setIsSimPresent:(BOOL)present;
- (void)setIsSimGood:(BOOL)good;
- (void)setUserDataPreferred:(NSNumber*)preferred;
- (void)setUserDefaultVoice:(NSNumber*)preferred;
- (void)smsMessageReceived:(id)subscription msgID:(long long)message;
- (void)mmsMessageReceived:(id)subscription msgID:(long long)message;
- (void)postSMSMessageSent:(id)subscription success:(BOOL)success messageID:(long long)message err1:(long long)first err2:(long long)second;
- (void)postMMSMessageSent:(id)subscription success:(BOOL)success messageID:(long long)message err1:(long long)first err2:(long long)second;

+ (id)sharedController;
- (id)multiplexedConnectionWithLabel:(NSString*)label capabilities:(uint64_t)capabilities context:(id)context;
- (void)connectWithCompletion:(void (^)(void))done;
- (id)remoteDaemon;
- (void)joinChatID:(NSString*)chat handleInfo:(NSArray*)people identifier:(NSString*)identifier style:(unsigned char)style groupID:(NSString*)group lastAddressedHandle:(NSString*)handle lastAddressedSIMID:(NSString*)sim joinProperties:(NSDictionary*)properties account:(NSString*)account;
- (void)storeItem:(id)item inChatGUID:(NSString*)chat;
- (void)markReadForMessageGUID:(NSString*)message callerOrigin:(long long)origin queryID:(NSString*)query;
- (void)sendMessage:(id)item toChatID:(NSString*)chat identifier:(NSString*)identifier style:(unsigned char)style account:(NSString*)account;
- (void)moveMessagesWithGUIDsToRecentlyDeleted:(NSArray*)messages deleteDate:(NSDate*)date queryID:(NSString*)query;
- (id)initWithSender:(NSString*)sender time:(NSDate*)time body:(NSAttributedString*)body attributes:(NSDictionary*)attributes fileTransferGUIDs:(NSArray*)files flags:(uint64_t)flags error:(NSError*)error guid:(NSString*)guid threadIdentifier:(NSString*)thread;
- (void)setService:(NSString*)service;
- (void)setHandle:(NSString*)handle;

+ (NSData*)encodeMessage:(id)message;
- (id)initWithDate:(NSDate*)date;
- (void)setMessageType:(int)type;
- (void)setSender:(id)sender;
- (void)addRecipient:(id)number;
- (id)addText:(NSString*)text;
- (id)addData:(NSData*)data withContentType:(NSString*)type;
- (void)setContentType:(NSString*)type;
+ (id)phoneNumberWithDigits:(NSString*)digits countryCode:(NSString*)country;
@end

#if __has_include(<xpc/xpc.h>)
#import <xpc/xpc.h>
#endif

extern xpc_connection_t idroid_xpc_create_mach_service(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");
extern xpc_object_t idroid_xpc_copy_entitlement(xpc_connection_t, const char*)
    __asm__("_xpc_connection_copy_entitlement_value");

enum { SMS = 1, MMS = 2 };                // kSmsMessageType
static const size_t APPEND = (size_t)-1;  // XPC_ARRAY_APPEND

@interface SyncTelephony : SyncService
@end
static SyncTelephony* telephony;
static id sim;                       // CTXPCServiceSubscriptionContext
// Of these the main queue tells and the older service's queue answers: under telephony's lock,
// which is not held while anything is waited for.
static NSMutableDictionary* coming;  // what iOS has yet to fetch, by the number it knows it by
static NSMutableDictionary* going;   // the numbers of the messages Android is sending
static int64_t last;

static bool isMessages(NSXPCConnection* connection) {
  return [[connection valueForEntitlement:@"com.apple.CommCenter.Messages-send"] boolValue] ||
         [[connection valueForEntitlement:@"application-identifier"] isEqual:@"com.apple.MobileSMS"];
}

@implementation SyncTelephony
- (bool)serves:(NSXPCConnection*)connection { return isMessages(connection); }
- (void)ping:(void (^)(NSError*))reply { reply(nil); }
- (void)registerForNotifications:(NSArray*)names completion:(void (^)(NSError*))reply { reply(nil); }
- (void)getSubscriptionInfo:(void (^)(id, NSError*))reply {
  id info = [NSClassFromString(@"CTXPCServiceSubscriptionInfo") new];
  [info setSubscriptions:@[ sim ]];
  [info setSubscriptionsInUse:@[ sim ]];
  [info setSubscriptionsValid:@YES];
  reply(info, nil);
}
- (void)getActiveContexts:(void (^)(id, NSError*))reply {
  id contexts = [NSClassFromString(@"CTXPCContexts") new];
  [contexts setSubscriptions:@[ sim ]];
  [contexts setVoicePreferred:sim];
  [contexts setDataPreferred:sim];
  reply(contexts, nil);
}
- (void)getSmsReadyState:(id)subscription completion:(void (^)(BOOL, NSError*))reply { reply(YES, nil); }
// The rest is about carriers and plans, and there is nothing to say about those.
- (void)forwardInvocation:(NSInvocation*)message { [self decline:message]; }
@end

// The messages themselves, as CoreTelephony reads and writes them.

static NSData* bytes(NSString* text) { return [NSData dataWithBytes:text.UTF8String length:strlen(text.UTF8String) + 1]; }

static NSData* encoded(NSDictionary* message) {
  NSMutableData* out = [NSMutableData new];
  uint32_t date = __builtin_bswap32([message[@"date"] unsignedIntValue]);  // the highest byte first
  [out appendBytes:"\x04" length:1];
  [out appendBytes:&date length:4];
  for (NSString* part in @[ message[@"from"], message[@"text"] ?: @"", @"", message[@"uuid"] ]) [out appendData:bytes(part)];
  return out;
}

// A multimedia message with its files, which Android has put where they can be read.
static NSData* encodedRich(NSDictionary* message) {
  id out = [[NSClassFromString(@"CTMessage") alloc] initWithDate:[NSDate dateWithTimeIntervalSince1970:[message[@"date"] doubleValue]]];
  [out setMessageType:MMS];
  id from = [NSClassFromString(@"CTPhoneNumber") phoneNumberWithDigits:message[@"from"] countryCode:nil];
  [out setSender:from];
  // It is not encoded without a recipient, and any other than the sender makes a group of it: the
  // phone's own number is not known here.
  [out addRecipient:from];
  [out setContentType:@"application/vnd.wap.multipart.mixed"];
  for (NSDictionary* part in message[@"parts"]) {
    NSData* data = [NSData dataWithContentsOfFile:part[@"path"]];
    if (data) [out addData:data withContentType:part[@"type"]];
  }
  if ([message[@"text"] length]) [out addText:message[@"text"]];
  return [NSClassFromString(@"CTMMSEncoder") encodeMessage:out];
}

static void sent(NSNumber* number, bool success) {
  bool mms;
  @synchronized(telephony) {
    if (!going[number]) return;
    mms = [going[number] boolValue];
    [going removeObjectForKey:number];
  }
  for (NSXPCConnection* one in telephony.connections) {
    long long n = number.longLongValue, error = success ? 0 : 1;
    if (mms) [one.remoteObjectProxy postMMSMessageSent:sim success:success messageID:n err1:error err2:0];
    else [one.remoteObjectProxy postSMSMessageSent:sim success:success messageID:n err1:error err2:0];
  }
}

static NSString* cString(const char** at, const char* end) {
  size_t length = strnlen(*at, end - *at);
  NSString* text = [[NSString alloc] initWithBytes:*at length:length encoding:NSUTF8StringEncoding];
  *at += length + (*at + length < end);
  return text ?: @"";
}

// An encoded message to send: of a text message a byte about it, the recipient and the text. A
// multimedia one is as Android sends it too, but for the headers that CommCenter puts before it:
// that it is one to send, its transaction, the version (1.2), and that the network fills in who
// it is from.
static bool send(int64_t number, int64_t type, const char* data, size_t size) {
  if (type == MMS) {
    NSString* path = [NSString stringWithFormat:@"/private/var/tmp/idroid-mms-%lld", (long long)number];
    NSMutableData* whole = [NSMutableData dataWithBytes:"\x8c\x80\x98" length:3];
    [whole appendData:bytes([NSString stringWithFormat:@"idroid%lld", (long long)number])];
    [whole appendBytes:"\x8d\x92\x89\x01\x81" length:5];
    [whole appendBytes:data length:size];
    if (![whole writeToFile:path atomically:YES]) return false;
    going[@(number)] = @YES;
    tell(@{@"type" : @"message-send", @"id" : @(number), @"pdu" : path});
    return true;
  }
  if (type != SMS || size < 2) return false;
  const char *at = data + 1, *end = data + size;
  NSString* to = cString(&at, end);
  NSString* text = cString(&at, end);
  if (!to.length) return false;
  going[@(number)] = @NO;
  tell(@{@"type" : @"message-send", @"id" : @(number), @"to" : @[ to ], @"text" : text});
  return true;
}

static void answer(xpc_object_t message, xpc_object_t reply, bool trusted) {
  const char* what = xpc_dictionary_get_string(message, "kRequest");
  if (!what) return;
  int64_t number = xpc_dictionary_get_int64(message, "kSmsMessageID");
  if (!strcmp(what, "kSmsIsMmsConfigured")) {
    xpc_dictionary_set_bool(reply, "kSmsMmsIsConfigured", true);
  } else if (!trusted) {
    return;
  } else if (!strcmp(what, "kSmsSendMessage")) {
    size_t size = 0;
    const char* data = xpc_dictionary_get_data(message, "kSmsMessageBody", &size);
    int64_t own = number && number != UINT32_MAX ? number : ++last;  // that is none, too
    xpc_dictionary_set_bool(reply, "kSmsMessageResult", data && send(own, xpc_dictionary_get_int64(message, "kSmsMessageType"), data, size));
    xpc_dictionary_set_int64(reply, "kSmsMessageID", own);
  } else if (!strcmp(what, "kSmsGetRecievedMessageIds")) {
    xpc_object_t texts = xpc_array_create(NULL, 0), rich = xpc_array_create(NULL, 0);
    for (NSNumber* one in coming) xpc_array_set_int64(coming[one][@"parts"] ? rich : texts, APPEND, one.longLongValue);
    xpc_dictionary_set_value(reply, "kSmsRecievedSmsMessageIds", texts);
    xpc_dictionary_set_value(reply, "kSmsRecievedMmsMessageIds", rich);
  } else if (!strcmp(what, "kSmsGetIncomingMessageCount")) {
    xpc_dictionary_set_int64(reply, "kSmsIncomingMessageCount", coming.count);
  } else if (!strcmp(what, "kSmsRetrieveMessage")) {
    NSDictionary* one = coming[@(number)];
    if (!one) return;
    NSData* data = one[@"body"];
    xpc_dictionary_set_data(reply, "kSmsMessageBody", data.bytes, data.length);
    xpc_dictionary_set_int64(reply, "kSmsMessageType", one[@"parts"] ? MMS : SMS);
    xpc_dictionary_set_int64(reply, "kSmsSubInstance", 1);
    xpc_dictionary_set_bool(reply, "kSmsReplyEnabled", true);
  } else if (!strcmp(what, "kSmsAcknowledgeMessage") && !xpc_dictionary_get_bool(message, "kSmsMessageIsMobileOriginated")) {
    NSDictionary* one = coming[@(number)];
    if (!one) return;
    [coming removeObjectForKey:@(number)];
    for (NSDictionary* part in one[@"parts"]) unlink([part[@"path"] UTF8String]);
    tell(@{@"type" : @"message-taken", @"ids" : @[ one[@"id"] ]});
  }
}

// imagent, which keeps iOS's messages; NULL where it is not to be had.
static id agent(void) {
  static id controller, connection;
  if (!connection && framework("IMCore")) {
    enum { CHATS = 1 << 2, SEND = 1 << 12, HISTORY = 1 << 13, READ = 1 << 18 };
    controller = [NSClassFromString(@"IMDaemonController") sharedController];
    connection = [controller multiplexedConnectionWithLabel:@"dev.idroid.sync" capabilities:CHATS | SEND | HISTORY | READ context:nil];
    [connection connectWithCompletion:^{}];
  }
  return connection ? [controller remoteDaemon] : nil;
}

static NSString* account(NSString* service) {
  NSString* suite = [@"com.apple.imservice." stringByAppendingString:service];
  NSArray* active = [[[NSUserDefaults alloc] initWithSuiteName:suite] objectForKey:@"ActiveAccounts"];
  return [active isKindOfClass:[NSArray class]] ? active.firstObject : nil;
}

// The conversation with a number, begun if there is none. One begun so is a known one: Android's
// contacts are not iOS's, which would put all of them with the unknown senders, unannounced.
static NSString* conversation(NSString* number, NSString* service) {
  NSString* chat = [@"any;-;" stringByAppendingString:number];
  [agent() joinChatID:chat handleInfo:@[ @{@"FZPersonID" : number} ] identifier:number style:'-' groupID:nil lastAddressedHandle:nil
      lastAddressedSIMID:nil joinProperties:@{} account:account(service)];
  return chat;
}

static void received(NSDictionary* message) {
  @synchronized(telephony) {
    for (NSNumber* other in coming)
      if ([coming[other][@"id"] isEqual:message[@"id"]]) return;
  }
  // Encoded now, and not when it is asked for: CoreTelephony itself asks this service for that.
  NSMutableDictionary* one = [message mutableCopy];
  one[@"body"] = message[@"parts"] ? encodedRich(message) : encoded(message);
  if (!one[@"body"]) return;
  int64_t number;
  @synchronized(telephony) {
    number = ++last;
    coming[@(number)] = one;
  }
  conversation(message[@"from"], @"SMS");
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
    for (NSXPCConnection* client in telephony.connections) {
      if (message[@"parts"]) [client.remoteObjectProxy mmsMessageReceived:sim msgID:number];
      else [client.remoteObjectProxy smsMessageReceived:sim msgID:number];
    }
  });
}

enum { FINISHED = 1, FROM_ME = 1 << 2, IS_READ = 1 << 13, SENT = 1 << 15, TO_SEND = 1 << 20 };  // IMMessageItem's flags

static id message(NSString* text, NSDate* date, NSString* service, NSString* with, NSString* guid, bool mine, uint64_t flags) {
  NSAttributedString* body = [[NSAttributedString alloc] initWithString:text attributes:@{@"__kIMMessagePartAttributeName" : @0}];
  id item = [[NSClassFromString(@"IMMessageItem") alloc] initWithSender:mine ? nil : with time:date body:body attributes:nil
      fileTransferGUIDs:nil flags:flags error:nil guid:guid threadIdentifier:nil];
  [item setService:service];
  [item setHandle:with];
  return item;
}

// Messages from before: they are put where they belong, and nothing is said of them.
static void remember(NSArray* messages) {
  id store = agent();
  if (!store || !account(@"SMS")) return;
  NSMutableArray* taken = [NSMutableArray new];
  NSMutableDictionary* chats = [NSMutableDictionary new];
  for (NSDictionary* one in messages) {
    NSString* with = one[@"with"];
    bool mine = [one[@"mine"] boolValue], read = [one[@"read"] boolValue];
    if (!chats[with]) chats[with] = conversation(with, @"SMS");
    id item = message(one[@"text"], [NSDate dateWithTimeIntervalSince1970:[one[@"date"] doubleValue]], @"SMS", with, one[@"uuid"], mine,
        mine ? FINISHED | FROM_ME | SENT : FINISHED | (read ? IS_READ : 0));
    [store storeItem:item inChatGUID:chats[with]];
    [taken addObject:one[@"id"]];
  }
  tell(@{@"type" : @"message-taken", @"ids" : taken});
}

// What has become of messages that are being watched, from iOS's store of them: those Android has
// as unread, until they are read here, and those sent for Android, until they are sent. The store
// is only looked into after it has changed.
static NSMutableSet* unread;
static NSMutableDictionary* relayed;  // Android's id of each

static void look(void) {
  static const char* path = "/private/var/mobile/Library/SMS/sms.db";
  static struct timespec seen;
  static bool waiting;
  if (waiting || (!unread.count && !relayed.count)) return;
  waiting = true;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
    waiting = false;
    look();
  });
  struct stat now;
  if (stat("/private/var/mobile/Library/SMS/sms.db-wal", &now) ||
      (now.st_mtimespec.tv_sec == seen.tv_sec && now.st_mtimespec.tv_nsec == seen.tv_nsec)) return;
  seen = now.st_mtimespec;
  sqlite3* db = NULL;
  sqlite3_stmt* find = NULL;
  if (!sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) &&
      !sqlite3_prepare_v2(db, "SELECT is_read, is_sent, error FROM message WHERE guid = ?", -1, &find, NULL)) {
    NSMutableArray* read = [NSMutableArray new];
    for (NSString* one in [unread.allObjects arrayByAddingObjectsFromArray:relayed.allKeys]) {
      sqlite3_bind_text(find, 1, one.UTF8String, -1, SQLITE_TRANSIENT);
      if (sqlite3_step(find) == SQLITE_ROW) {
        bool sent = sqlite3_column_int(find, 1), failed = sqlite3_column_int(find, 2);
        if (!relayed[one]) {
          if (sqlite3_column_int(find, 0)) [read addObject:one];
        } else if (sent || failed) {
          tell(@{@"type" : @"message-relayed", @"id" : relayed[one], @"success" : @(!failed)});
          [relayed removeObjectForKey:one];
        }
      }
      sqlite3_reset(find);
    }
    if (read.count) tell(@{@"type" : @"message-seen", @"uuids" : read});
    for (NSString* one in read) [unread removeObject:one];
  }
  sqlite3_finalize(find);
  sqlite3_close(db);
}

// Sends an iMessage for Android, from the account that iOS is signed in to.
static void relay(NSDictionary* wanted) {
  NSString* service = @"iMessage";
#ifdef IDROID_SYNC_DEBUG
  service = wanted[@"service"] ?: service;
#endif
  NSString *from = account(service), *to = wanted[@"to"], *guid = [NSUUID UUID].UUIDString;
  if (!from || !agent()) {
    tell(@{@"type" : @"message-relayed", @"id" : wanted[@"id"], @"success" : @NO, @"signedIn" : @(from != nil)});
    return;
  }
  NSString* chat = conversation(to, service);
  relayed[guid] = wanted[@"id"];
  id item = message(wanted[@"text"], [NSDate date], service, to, guid, true, FINISHED | FROM_ME | TO_SEND);
  [agent() sendMessage:item toChatID:chat identifier:to style:'-' account:from];
  look();
}

void startMessages(void) {
  if (!publicFramework("CoreTelephony")) return;
  id mux = [NSClassFromString(@"CoreTelephonyClientMux") new];
  NSString* known = [kept() stringForKey:@"sim"];
  if (!known) [kept() setObject:(known = [NSUUID UUID].UUIDString) forKey:@"sim"];
  sim = [[NSClassFromString(@"CTXPCServiceSubscriptionContext") alloc] initWithUUID:[[NSUUID alloc] initWithUUIDString:known] andSlot:1];
  if (!mux || !sim) return;
  [sim setLabel:@"Android"];
  [sim setLabelID:known];
  [sim setPhoneNumber:@""];
  [sim setIsSimPresent:YES];
  [sim setIsSimGood:YES];
  [sim setUserDataPreferred:@YES];
  [sim setUserDefaultVoice:@YES];
  coming = [NSMutableDictionary new];
  going = [NSMutableDictionary new];
  relayed = [NSMutableDictionary new];
  last = time(NULL);  // no number is used twice, also after a new start
  telephony = [SyncTelephony new];
  [telephony serve:@"com.apple.commcenter.coretelephony.xpc" with:[mux remoteInterface] telling:[mux exportedInterface]];

  // On its own queue, and never waiting for the main one: that may be waiting for imagent, or for
  // CoreTelephony here, which ask this meanwhile.
  static xpc_connection_t older;
  older = idroid_xpc_create_mach_service("com.apple.commcenter.xpc", dispatch_queue_create("dev.idroid.sync.telephony", DISPATCH_QUEUE_SERIAL), 1);
  xpc_connection_set_event_handler(older, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_object_t allowed = idroid_xpc_copy_entitlement(peer, "com.apple.CommCenter.Messages-send");
    bool trusted = allowed;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
      if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
#ifdef IDROID_SYNC_DEBUG
      char* d = xpc_copy_description(message);
      tell(@{@"type" : @"dbg-xpc", @"oldpid" : @(trusted), @"m" : [NSString stringWithUTF8String:d] ?: @"?"});
      free(d);
#endif
      // Always answered, if only with nothing: who gets no answer asks again and again.
      xpc_object_t reply = xpc_dictionary_create_reply(message);
      if (!reply) return;
      @synchronized(telephony) { answer(message, reply, trusted); }
      xpc_connection_send_message(peer, reply);
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(older);

  onMessage(@"message", ^(NSDictionary* message) { received(message); });
  onMessage(@"message-history", ^(NSDictionary* message) { remember(message[@"messages"]); });
  onMessage(@"message-unread", ^(NSDictionary* message) {
    unread = [NSMutableSet setWithArray:message[@"uuids"]];
    look();
  });
  onMessage(@"message-relay", ^(NSDictionary* message) { relay(message); });
  onMessage(@"message-read", ^(NSDictionary* message) {
    for (NSString* one in message[@"uuids"]) [agent() markReadForMessageGUID:one callerOrigin:0 queryID:nil];
  });
  onMessage(@"message-gone", ^(NSDictionary* message) {
    [agent() moveMessagesWithGUIDsToRecentlyDeleted:message[@"uuids"] deleteDate:[NSDate date] queryID:nil];
  });
  onMessage(@"message-sent", ^(NSDictionary* message) { sent(message[@"id"], [message[@"success"] boolValue]); });
}

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#import <Foundation/Foundation.h>

// The Android phone's own data for iOS, and iOS's for Android. The app (PhoneSync.java) connects
// to this daemon's socket; each message is a little-endian length and that many bytes of JSON,
// an object whose "type" says what it is about.

// Calls `handler` on the main queue for each message of a type from the app.
void onMessage(NSString* type, void (^handler)(NSDictionary* message));
// The same, but only for a message that differs from the last one of its type, also across
// restarts: what the user changes in iOS stays until Android's side changes.
void onChange(NSString* type, void (^handler)(NSDictionary* message));
// Calls `handler` on the main queue each time the app has connected.
void onConnect(void (^handler)(void));
// Sends the app a message; drops it while the app is not connected.
void tell(NSDictionary* message);

// What this daemon keeps between runs.
NSUserDefaults* kept(void);

// Loads a framework; its classes are then there for NSClassFromString().
bool framework(const char* name);         // from PrivateFrameworks
bool publicFramework(const char* name);   // from Frameworks
// A function of a loaded framework, or NULL.
void* function(const char* name);

// An XPC service of a system daemon that does not run here, in its place. Its methods are those
// of the interface it is asked through; what a subclass does not answer is refused.
@interface SyncService : NSObject <NSXPCListenerDelegate>
- (void)serve:(NSString*)name with:(NSXPCInterface*)interface telling:(NSXPCInterface*)clients;
- (bool)serves:(NSXPCConnection*)connection;  // everyone, unless a subclass says otherwise
- (NSArray*)connections;                      // of clients that are told anything
- (void)decline:(NSInvocation*)message;       // answers with an error, instead of hanging up
- (id)anonymous;                              // an endpoint of the same service without a name
@end

void startCalls(void);
void startMessages(void);

@interface NSXPCConnection (IDroidPrivate)
- (id)valueForEntitlement:(NSString*)entitlement;
@end

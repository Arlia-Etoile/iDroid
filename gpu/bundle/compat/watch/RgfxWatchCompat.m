// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

// What the bundle takes from iOS's Metal that watchOS's does not export: the error domain of
// Metal's file I/O, which a watch does not have. The bundle names it only in the errors of
// calls it does not support, so its own string stands in; the watch's bundle is linked with
// this file, and the linker takes this definition before the framework's
// (scripts/build-gpu.sh).
#import <Foundation/Foundation.h>

NSErrorDomain const MTLIOErrorDomain = @"MTLIOError";

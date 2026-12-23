// SPDX-License-Identifier: BSD-2-Clause-Patent
// Privacy-preserving GitHub Releases update checker and changelog panel for PianoStatus.
#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, PianoUpdateState) {
    PianoUpdateStateIdle = 0,
    PianoUpdateStateChecking,
    PianoUpdateStateUpToDate,
    PianoUpdateStateAvailable,
    PianoUpdateStateFailed,
};

@interface PianoReleaseEntry : NSObject
@property (nonatomic, copy) NSString *tagName;
@property (nonatomic, copy) NSString *displayVersion;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *body;
@property (nonatomic, copy) NSString *htmlURL;
@end

@interface PianoUpdateController : NSObject

@property (nonatomic, readonly) PianoUpdateState state;
@property (nonatomic, readonly, copy, nullable) NSString *latestAvailableVersion;
@property (nonatomic, copy, nullable) void (^onStateChange)(void);

- (instancetype)initWithCurrentVersion:(NSString *)currentVersion;
- (void)checkIfDue;
- (void)checkNow;
- (void)showChangelogPanel;

@end

NS_ASSUME_NONNULL_END

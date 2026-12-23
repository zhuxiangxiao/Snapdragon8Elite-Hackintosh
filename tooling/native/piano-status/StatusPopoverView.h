// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style Bento popover view controller for PianoStatus:
// Dashboard Mode with Progressive Disclosure ("Expand All Parameters") and
// inline Customize Mode.
#import <AppKit/AppKit.h>
#import "StatusFormat.h"
#import "StatusPrefs.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"

NS_ASSUME_NONNULL_BEGIN

@class PianoStatusPopoverController;

@protocol PianoStatusPopoverDelegate <NSObject>
- (void)popoverDidUpdatePrefs:(PianoStatusPrefs)prefs;
- (void)popoverDidResetDefaultPrefs;
- (void)popoverRequestOpenProjectURL;
- (void)popoverRequestShowChangelog;
- (void)popoverRequestShowAdminMenuFromView:(NSView *)anchorView;
- (void)popoverRequestSetChargeLimit:(unsigned)limitPct;
@end

@interface PianoStatusPopoverController : NSViewController

@property (nonatomic, weak, nullable) id<PianoStatusPopoverDelegate> delegate;
@property (nonatomic, weak, nullable) NSPopover *owningPopover;
@property (nonatomic, assign, getter=isCustomizeMode) BOOL customizeMode;
@property (nonatomic, assign) BOOL expandAllDetails;

- (instancetype)initWithAppVersion:(NSString *)appVersion
                        macOSLabel:(NSString *)macOSLabel
                       commitShort:(nullable NSString *)commitShort
                             prefs:(PianoStatusPrefs)prefs;

- (void)setPrefs:(PianoStatusPrefs)prefs;

- (void)updateWithCpu:(PianoCpuSample)cpu
         cpuSparkline:(const double *)cpuHistory
             cpuCount:(unsigned)cpuCount
               memory:(PianoMemSample)mem
              details:(PianoMenuDetails)details
              network:(PianoNetSample)net
          rxSparkline:(const double *)rxHistory
          txSparkline:(const double *)txHistory
             netCount:(unsigned)netCount
                power:(PianoPowerSample)power
         thermalState:(NSProcessInfoThermalState)thermalState;

- (void)updateReleaseState:(PianoUpdateState)state
             latestVersion:(nullable NSString *)latestVersion;

@end

NS_ASSUME_NONNULL_END

// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoStatus: lightweight macOS menu bar utility for Xiaomi Pad 8 Pro.
// Displays live CPU/memory/network/charging telemetry in a Retina menu bar
// item and Apple Control Center–style Bento popover, checks GitHub Releases
// for updates, and shows notices.
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import <QuartzCore/QuartzCore.h>
#import "MenuBarRenderer.h"
#import "StatusFormat.h"
#import "StatusPopoverView.h"
#import "StatusPrefs.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"
#include <math.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

#ifndef PIANO_PROJECT_NAME
#define PIANO_PROJECT_NAME "Snapdragon8Elite-Hackintosh"
#endif
#ifndef PIANO_PROJECT_REPO
#define PIANO_PROJECT_REPO "mccding/Snapdragon8Elite-Hackintosh"
#endif

static NSString *const kIdentityVersionPath = @"/Library/Application Support/piano-status/VERSION";
static NSString *const kIdentityNoticePath  = @"/Library/Application Support/piano-status/NOTICE";
static NSString *const kProjectName         = @PIANO_PROJECT_NAME;
static NSString *const kProjectRepo         = @PIANO_PROJECT_REPO;
static NSString *const kProjectURLString    = @"https://github.com/" @PIANO_PROJECT_REPO;
// piano-rotated's rotation lock: the preference Locked of its domain, which it reads again on this notification
// (drivers/PianoAuto/daemon/piano-rotated.m reloadPrefs).
#define ROTATION_DOMAIN CFSTR("com.unixnu.piano-rotated")
#define ROTATION_PREFS_CHANGED "com.unixnu.piano-rotated.prefs"

static NSString *L(NSString *key) {
    return NSLocalizedString(key, nil);
}

static NSString *readInstalledCommit(void) {
    NSString *text = [NSString stringWithContentsOfFile:kIdentityVersionPath
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
    if (!text) return nil;
    for (NSString *rawLine in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *line = [rawLine stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([line hasPrefix:@"commit="]) {
            NSString *val = [line substringFromIndex:7];
            if (val.length > 7) val = [val substringToIndex:7];
            return val.length > 0 ? val : nil;
        }
    }
    return nil;
}

static NSString *shortMacOSVersion(void) {
    NSOperatingSystemVersion v = [NSProcessInfo processInfo].operatingSystemVersion;
    NSString *num = v.patchVersion
        ? [NSString stringWithFormat:@"%ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"%ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    return [@"macOS " stringByAppendingString:num];
}

static BOOL rotationLocked(void) {
    CFPreferencesAppSynchronize(ROTATION_DOMAIN);
    Boolean valid = false;
    return CFPreferencesGetAppBooleanValue(CFSTR("Locked"), ROTATION_DOMAIN, &valid) && valid;
}

static PianoStatusPrefs defaultStatusPrefs(void) {
    PianoStatusPrefs p;
    p.showCpu = YES;
    p.showMemory = YES;
    p.showBarNetwork = YES;
    p.showPower = YES;
    p.showPowerOnBattery = NO;
    p.barNetDualStacked = NO;
    p.showPanelCompute = YES;
    p.showPanelNetwork = YES;
    p.showPanelPower = YES;
    p.expandAllDetails = NO;
    p.refreshIntervalSec = 2.0;
    p.chargeLimitPct = 0;
    return p;
}

static NSDictionary<NSString *, id> *defaultPrefsDictionary(void) {
    return @{
        kPrefShowCpu:            @YES,
        kPrefShowMemory:         @YES,
        kPrefShowBarNetwork:     @YES,
        kPrefShowPower:          @YES,
        kPrefShowPowerOnBattery: @NO,
        kPrefBarNetDualStacked:  @NO,
        kPrefShowPanelCompute:    @YES,
        kPrefShowPanelNetwork:    @YES,
        kPrefShowPanelPower:      @YES,
        kPrefExpandAllDetails:    @NO,
        kPrefRefreshIntervalSec:  @(2.0),
        kPrefChargeLimitPct:      @0,
    };
}

static PianoStatusPrefs loadStatusPrefs(NSUserDefaults *d) {
    PianoStatusPrefs p;
    p.showCpu = [d boolForKey:kPrefShowCpu];
    p.showMemory = [d boolForKey:kPrefShowMemory];
    p.showBarNetwork = [d boolForKey:kPrefShowBarNetwork];
    p.showPower = [d boolForKey:kPrefShowPower];
    p.showPowerOnBattery = [d boolForKey:kPrefShowPowerOnBattery];
    p.barNetDualStacked = [d boolForKey:kPrefBarNetDualStacked];
    p.showPanelCompute = [d boolForKey:kPrefShowPanelCompute];
    p.showPanelNetwork = [d boolForKey:kPrefShowPanelNetwork];
    p.showPanelPower = [d boolForKey:kPrefShowPanelPower];
    p.expandAllDetails = [d boolForKey:kPrefExpandAllDetails];
    p.refreshIntervalSec = piano_clamp_refresh_interval([d doubleForKey:kPrefRefreshIntervalSec]);
    NSInteger lim = [d integerForKey:kPrefChargeLimitPct];
    p.chargeLimitPct = (lim >= 50 && lim < 100) ? (unsigned)lim : 0;
    return p;
}

static void saveStatusPrefs(NSUserDefaults *d, PianoStatusPrefs p) {
    [d setBool:p.showCpu forKey:kPrefShowCpu];
    [d setBool:p.showMemory forKey:kPrefShowMemory];
    [d setBool:p.showBarNetwork forKey:kPrefShowBarNetwork];
    [d setBool:p.showPower forKey:kPrefShowPower];
    [d setBool:p.showPowerOnBattery forKey:kPrefShowPowerOnBattery];
    [d setBool:p.barNetDualStacked forKey:kPrefBarNetDualStacked];
    [d setBool:p.showPanelCompute forKey:kPrefShowPanelCompute];
    [d setBool:p.showPanelNetwork forKey:kPrefShowPanelNetwork];
    [d setBool:p.showPanelPower forKey:kPrefShowPanelPower];
    [d setBool:p.expandAllDetails forKey:kPrefExpandAllDetails];
    [d setDouble:piano_clamp_refresh_interval(p.refreshIntervalSec) forKey:kPrefRefreshIntervalSec];
    [d setInteger:(NSInteger)p.chargeLimitPct forKey:kPrefChargeLimitPct];
}

static void limitedPowerCallback(void *context);
static void *kAppearanceKVOContext = &kAppearanceKVOContext;

@interface PianoStatusApp : NSObject <NSApplicationDelegate, NSPopoverDelegate, PianoStatusPopoverDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) NSMenu *adminMenu;
@end

@implementation PianoStatusApp {
    PianoMetricsCollector *_metrics;
    PianoMenuBarRenderer *_barRenderer;
    PianoStatusPopoverController *_popoverController;
    PianoUpdateController *_updater;
    NSString *_appVersion;
    NSString *_commitShort;

    PianoStatusPrefs _prefs;
    NSString *_lastBarSignature;
    CALayer *_barContentLayer;
    PianoBarLayerState _barState;
    NSAppearanceName _lastAppearanceName;
    NSStatusBarButton *_observedButton;

    PianoCpuSample _cpu;
    PianoMemSample _mem;
    PianoNetSample _net;
    PianoMenuDetails _details;
    PianoPowerSample _power;
    NSProcessInfoThermalState _thermalState;

    double _cpuHistory[kPianoSparklineCap];
    unsigned _cpuHistoryCount;
    double _rxHistory[kPianoSparklineCap];
    double _txHistory[kPianoSparklineCap];
    unsigned _netHistoryCount;

    BOOL _popoverOpen;
    BOOL _screenAsleep;
    BOOL _sessionActive;
    uint64_t _lastPopoverCloseTick;
    NSTimer *_launchOpenTimer;
    unsigned _launchOpenStepsLeft;
    BOOL _launchOpenCustomize;
    BOOL _launchOpenExpanded;
    NSTimer *_idleTimer;
    double _idleTimerInterval;
    NSTimer *_popoverTimer;
    CFRunLoopSourceRef _limitedPowerSource;

    NSMenuItem *_updateMenuItem;
    NSMenuItem *_changelogMenuItem;
    NSMenuItem *_customizeMenuItem;
    NSMenuItem *_rotationLockMenuItem;
    NSMenuItem *_aboutMenuItem;
}

- (void)refreshSuspensionState {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    _sessionActive = session ? [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] : YES;
    _screenAsleep = CGDisplayIsAsleep(CGMainDisplayID());
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    [defaults registerDefaults:defaultPrefsDictionary()];
    _prefs = loadStatusPrefs(defaults);

    _metrics = [[PianoMetricsCollector alloc] init];
    _barRenderer = [[PianoMenuBarRenderer alloc] init];
    _appVersion = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0.0.0";
    _commitShort = readInstalledCommit();
    _thermalState = [NSProcessInfo processInfo].thermalState;

    _updater = [[PianoUpdateController alloc] initWithCurrentVersion:_appVersion];
    __weak typeof(self) weakSelf = self;
    _updater.onStateChange = ^{
        [weakSelf refreshUpdateState];
    };

    [self buildStatusBarAndPopover];
    [self buildAdminMenu];

    // Register sleep/wake and console-session observers before reading the initial state so a
    // launch-time transition during auto-login cannot be missed and leave isSuspended stuck YES.
    NSNotificationCenter *ws = [NSWorkspace sharedWorkspace].notificationCenter;
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onWillSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onDidWake:) name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionBecome:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoThermalStateDidChangeNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChange:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];

    [self refreshSuspensionState];

    // Re-apply the saved smart charge limit to PianoPower on launch.
    if (_prefs.chargeLimitPct > 0) {
        [_metrics applyChargeLimit:_prefs.chargeLimitPct];
    }

    // Baseline sample so the menu bar renders live metrics immediately.
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _power = [_metrics readPowerFull:NO];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];

    BOOL openMenu = [defaults boolForKey:@"OpenMenuAtLaunch"];
    BOOL openCust = [defaults boolForKey:@"OpenCustomizeAtLaunch"];
    BOOL openExpanded = [defaults boolForKey:@"OpenExpandedAtLaunch"];
    BOOL openAbout = [defaults boolForKey:@"OpenAboutAtLaunch"];
    if (openAbout) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self showAbout:nil];
        });
    } else if (openMenu || openCust || openExpanded) {
        _launchOpenCustomize = openCust;
        _launchOpenExpanded = openExpanded;
        _launchOpenStepsLeft = 12;
        _launchOpenTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                            target:self
                                                          selector:@selector(stepLaunchOpenPopover:)
                                                          userInfo:nil
                                                           repeats:YES];
    }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self stopAllTimersAndPowerSources];
    if (_observedButton) {
        [_observedButton removeObserver:self forKeyPath:@"effectiveAppearance" context:kAppearanceKVOContext];
        _observedButton = nil;
    }
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)buildStatusBarAndPopover {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    btn.title = @"";
    btn.imagePosition = NSImageOnly;
    if (btn) {
        btn.wantsLayer = YES;
        _barContentLayer = [CALayer layer];
        _barContentLayer.contentsGravity = kCAGravityCenter;
        _barContentLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        _barContentLayer.frame = btn.bounds;
        [btn.layer addSublayer:_barContentLayer];
        [btn addObserver:self forKeyPath:@"effectiveAppearance" options:0 context:kAppearanceKVOContext];
        _observedButton = btn;
    }
    btn.target = self;
    btn.action = @selector(togglePopover:);
    [btn sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];

    _popoverController = [[PianoStatusPopoverController alloc] initWithAppVersion:_appVersion
                                                                       macOSLabel:shortMacOSVersion()
                                                                      commitShort:_commitShort
                                                                            prefs:_prefs];
    _popoverController.delegate = self;

    self.popover = [[NSPopover alloc] init];
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.animates = YES;
    self.popover.delegate = self;
    self.popover.contentViewController = _popoverController;
    _popoverController.owningPopover = self.popover;
}

- (void)buildAdminMenu {
    self.adminMenu = [[NSMenu alloc] initWithTitle:@""];
    self.adminMenu.autoenablesItems = NO;

    _updateMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"update.check")
                                                 action:@selector(handleUpdateAction:)
                                          keyEquivalent:@""];
    _updateMenuItem.target = self;
    [self.adminMenu addItem:_updateMenuItem];

    _changelogMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"update.changelog")
                                                    action:@selector(showChangelog:)
                                             keyEquivalent:@""];
    _changelogMenuItem.target = self;
    [self.adminMenu addItem:_changelogMenuItem];

    _customizeMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"admin.customize")
                                                    action:@selector(openCustomizeFromMenu:)
                                             keyEquivalent:@""];
    _customizeMenuItem.target = self;
    [self.adminMenu addItem:_customizeMenuItem];

    _rotationLockMenuItem = [[NSMenuItem alloc] initWithTitle:L(@"admin.lockRotation")
                                                       action:@selector(toggleRotationLock:)
                                                keyEquivalent:@""];
    _rotationLockMenuItem.target = self;
    [self.adminMenu addItem:_rotationLockMenuItem];

    NSString *aboutTitle = L(@"about.menu");
    _aboutMenuItem = [[NSMenuItem alloc] initWithTitle:aboutTitle
                                                action:@selector(showAbout:)
                                         keyEquivalent:@""];
    _aboutMenuItem.target = self;
    [self.adminMenu addItem:_aboutMenuItem];

    [self.adminMenu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:L(@"app.quit")
                                                      action:@selector(quitApp:)
                                               keyEquivalent:@"q"];
    quitItem.target = self;
    [self.adminMenu addItem:quitItem];
}

#pragma mark - Sparklines & Bar Image

- (void)pushCpuSparklineSample {
    if (!_cpu.valid) return;
    piano_sparkline_push(_cpuHistory, kPianoSparklineCap, &_cpuHistoryCount,
                         piano_clamp_percent(_cpu.totalPercent));
}

- (void)pushNetSparklineSample {
    if (!_net.valid) return;
    unsigned rxCount = _netHistoryCount;
    unsigned txCount = _netHistoryCount;
    piano_sparkline_push(_rxHistory, kPianoSparklineCap, &rxCount, (double)_net.rxBytesPerSec);
    piano_sparkline_push(_txHistory, kPianoSparklineCap, &txCount, (double)_net.txBytesPerSec);
    _netHistoryCount = rxCount;
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context == kAppearanceKVOContext) {
        __weak typeof(self) weakSelf = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            PianoStatusApp *strongSelf = weakSelf;
            if (!strongSelf || [strongSelf isSuspended]) return;
            [strongSelf updateStatusBarImage];
        });
        return;
    }
    [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
}

- (void)onScreenParametersChange:(NSNotification *)notification {
    (void)notification;
    if ([self isSuspended]) return;
    [self updateStatusBarImage];
}

- (void)updateStatusBarImage {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn || !_barContentLayer) return;

    NSString *sig = [_barRenderer signatureForPrefs:_prefs
                                                cpu:_cpu
                                             memory:_mem
                                            network:_net
                                              power:_power];
    NSAppearance *appearance = btn.effectiveAppearance ?: [NSAppearance currentDrawingAppearance];
    NSAppearanceName appearanceName = appearance.name ?: @"";
    CGFloat scale = btn.window.backingScaleFactor;
    if (scale < 1.0) scale = [NSScreen mainScreen].backingScaleFactor;
    if (scale < 1.0) scale = 1.0;

    if (!piano_bar_should_render(&_barState,
                                 [sig isEqualToString:_lastBarSignature],
                                 [appearanceName isEqualToString:_lastAppearanceName],
                                 scale)) {
        return;
    }

    CGFloat newWidth = 0.0;
    CGImageRef cgImg = [_barRenderer createBarCGImageForPrefs:_prefs
                                                          cpu:_cpu
                                                       memory:_mem
                                                      network:_net
                                                        power:_power
                                                   appearance:appearance
                                                        scale:scale
                                                     outWidth:&newWidth];
    if (!cgImg) return;

    _lastBarSignature = sig;
    _lastAppearanceName = [appearanceName copy];

    if (piano_bar_commit_needs_resize(&_barState, newWidth, scale)) {
        self.statusItem.length = newWidth;
    }

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barContentLayer.contentsScale = scale;
    _barContentLayer.contents = (__bridge id)cgImg;
    [CATransaction commit];
    CGImageRelease(cgImg);
}

- (void)refreshPopoverTelemetry {
    [_popoverController updateWithCpu:_cpu
                         cpuSparkline:_cpuHistory
                             cpuCount:_cpuHistoryCount
                               memory:_mem
                              details:_details
                              network:_net
                          rxSparkline:_rxHistory
                          txSparkline:_txHistory
                             netCount:_netHistoryCount
                                power:_power
                         thermalState:_thermalState];
}

- (void)refreshUpdateState {
    switch (_updater.state) {
        case PianoUpdateStateIdle:
            _updateMenuItem.title = L(@"update.check");
            _updateMenuItem.enabled = YES;
            break;
        case PianoUpdateStateChecking:
            _updateMenuItem.title = L(@"update.checking");
            _updateMenuItem.enabled = NO;
            break;
        case PianoUpdateStateUpToDate:
            _updateMenuItem.title = L(@"update.upToDate");
            _updateMenuItem.enabled = YES;
            break;
        case PianoUpdateStateAvailable:
            _updateMenuItem.title = [NSString stringWithFormat:L(@"update.available"),
                                     _updater.latestAvailableVersion ?: @""];
            _updateMenuItem.enabled = YES;
            break;
        case PianoUpdateStateFailed:
            _updateMenuItem.title = L(@"update.failed");
            _updateMenuItem.enabled = YES;
            break;
    }
    [_popoverController updateReleaseState:_updater.state
                             latestVersion:_updater.latestAvailableVersion];
}

#pragma mark - Timers, Power Sources, and Zero-Wakeup Sleep Lifecycle

- (BOOL)isSuspended {
    PianoSuspensionState state = { _screenAsleep ? true : false, _sessionActive ? true : false };
    return piano_is_suspended(state) ? YES : NO;
}

- (void)attachLimitedPowerSource {
    if (_limitedPowerSource) return;
    _limitedPowerSource = IOPSCreateLimitedPowerNotification(limitedPowerCallback, (__bridge void *)self);
    if (_limitedPowerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    }
}

- (void)detachLimitedPowerSource {
    if (!_limitedPowerSource) return;
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    CFRelease(_limitedPowerSource);
    _limitedPowerSource = NULL;
}

- (void)stopAllTimersAndPowerSources {
    [_launchOpenTimer invalidate];
    _launchOpenTimer = nil;
    [_idleTimer invalidate];
    _idleTimer = nil;
    _idleTimerInterval = 0.0;
    [_popoverTimer invalidate];
    _popoverTimer = nil;
    [self detachLimitedPowerSource];
}

- (void)updateActiveSubscriptions {
    if ([self isSuspended]) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self stopAllTimersAndPowerSources];
        return;
    }

    [self attachLimitedPowerSource];

    if (_popoverOpen) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;

        double baseIv = piano_clamp_refresh_interval(_prefs.refreshIntervalSec);
        double openIv = baseIv < 1.0 ? baseIv : 1.0;
        if (!_popoverTimer) {
            _popoverTimer = [NSTimer timerWithTimeInterval:openIv
                                                    target:self
                                                  selector:@selector(tickPopoverOpen:)
                                                  userInfo:nil
                                                   repeats:YES];
            _popoverTimer.tolerance = 0.1 * openIv;
            [[NSRunLoop mainRunLoop] addTimer:_popoverTimer forMode:NSRunLoopCommonModes];
        }
        return;
    }

    [_popoverTimer invalidate];
    _popoverTimer = nil;

    BOOL showPowerInBar = _prefs.showPower && (!_power.sourceKnown || _power.online || _prefs.showPowerOnBattery);
    BOOL needIdleTimer = _prefs.showCpu || _prefs.showMemory || _prefs.showBarNetwork || showPowerInBar;
    double desiredIv = piano_clamp_refresh_interval(_prefs.refreshIntervalSec);

    if (needIdleTimer) {
        if (_idleTimer && fabs(_idleTimerInterval - desiredIv) > 0.05) {
            [_idleTimer invalidate];
            _idleTimer = nil;
        }
        if (!_idleTimer) {
            _idleTimerInterval = desiredIv;
            _idleTimer = [NSTimer timerWithTimeInterval:desiredIv
                                                 target:self
                                               selector:@selector(tickIdle:)
                                               userInfo:nil
                                                repeats:YES];
            _idleTimer.tolerance = 0.25 * desiredIv;
            [[NSRunLoop mainRunLoop] addTimer:_idleTimer forMode:NSDefaultRunLoopMode];
        }
    } else if (_idleTimer) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;
    }
}

- (void)onScreenSleep:(NSNotification *)n   { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onWillSleep:(NSNotification *)n     { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onScreenWake:(NSNotification *)n    { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onDidWake:(NSNotification *)n       { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onSessionResign:(NSNotification *)n { (void)n; _sessionActive = NO; [self updateActiveSubscriptions]; }
- (void)onSessionBecome:(NSNotification *)n { (void)n; _sessionActive = YES; [self resumeAfterWake]; }

- (void)resumeAfterWake {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
    if (_popoverOpen) {
        _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface];
        [self refreshPopoverTelemetry];
    }
}

- (void)applyThermalStateChange {
    _thermalState = [NSProcessInfo processInfo].thermalState;
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)onThermalChange:(NSNotification *)n {
    (void)n;
    // NSProcessInfoThermalStateDidChangeNotification may arrive on a background queue;
    // serialize ivar updates and AppKit view mutations onto the main queue.
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        [weakSelf applyThermalStateChange];
    });
}

- (void)handleLimitedPowerEvent {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    [self updateActiveSubscriptions];
    [self updateStatusBarImage];
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)tickIdle:(NSTimer *)timer {
    (void)timer;
    if ([self isSuspended] || _popoverOpen) return;
    if (_prefs.showCpu) {
        _cpu = [_metrics sampleCpu];
        [self pushCpuSparklineSample];
    }
    if (_prefs.showMemory) {
        _mem = [_metrics sampleMemory];
    }
    if (_prefs.showBarNetwork) {
        _net = [_metrics sampleNetwork];
        [self pushNetSparklineSample];
    }
    if (_prefs.showPower && (!_power.sourceKnown || _power.online || _prefs.showPowerOnBattery)) {
        BOOL known = _power.sourceKnown;
        _power = [_metrics readPowerFull:NO];
        if (!known && _power.sourceKnown) [self updateActiveSubscriptions];
    }
    [self updateStatusBarImage];
}

- (void)tickPopoverOpen:(NSTimer *)timer {
    (void)timer;
    if (!_popoverOpen || [self isSuspended]) return;
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self refreshPopoverTelemetry];
}

#pragma mark - Popover Opening & NSPopoverDelegate

- (void)presentPopoverRelativeToButton:(NSStatusBarButton *)btn {
    if (!btn || !btn.window || btn.bounds.size.width <= 0.0 || btn.bounds.size.height <= 0.0) {
        NSLog(@"PianoStatus: skipping popover show (btn=%d win=%d bounds=%.1fx%.1f)",
              btn != nil, btn.window != nil,
              (double)btn.bounds.size.width, (double)btn.bounds.size.height);
        return;
    }
    if ([self isSuspended]) {
        NSLog(@"PianoStatus: clearing stale suspension state on popover show (asleep=%d session=%d)",
              (int)_screenAsleep, (int)_sessionActive);
        PianoSuspensionState awake = piano_wake_for_user_interaction(
            (PianoSuspensionState){ _screenAsleep ? true : false, _sessionActive ? true : false });
        _screenAsleep = awake.screen_asleep ? YES : NO;
        _sessionActive = awake.session_active ? YES : NO;
    }
    // Load the content view before showRelativeToRect: so loadView and relayoutPopover set
    // preferredContentSize and owningPopover.contentSize outside presentation.
    (void)_popoverController.view;
    NSSize pref = _popoverController.preferredContentSize;
    if (pref.width > 0.0 && pref.height > 0.0 && !NSEqualSizes(self.popover.contentSize, pref)) {
        self.popover.contentSize = pref;
    }
    [NSApp activateIgnoringOtherApps:YES];
    [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    [self.popover.contentViewController.view.window makeKeyWindow];
}

- (void)stepLaunchOpenPopover:(NSTimer *)timer {
    (void)timer;
    if (_launchOpenStepsLeft == 0) {
        [_launchOpenTimer invalidate];
        _launchOpenTimer = nil;
        return;
    }
    --_launchOpenStepsLeft;

    [self refreshSuspensionState];
    NSStatusBarButton *btn = self.statusItem.button;
    if ([self isSuspended] || !btn || !btn.window || !btn.window.screen ||
        btn.bounds.size.width <= 0.0 || btn.bounds.size.height <= 0.0) {
        if (_launchOpenStepsLeft == 0) {
            [_launchOpenTimer invalidate];
            _launchOpenTimer = nil;
        }
        return;
    }

    [_launchOpenTimer invalidate];
    _launchOpenTimer = nil;
    self.popover.behavior = NSPopoverBehaviorApplicationDefined;
    self.popover.animates = NO;
    (void)_popoverController.view;
    if (_launchOpenExpanded) {
        _popoverController.expandAllDetails = YES;
    }
    _popoverController.customizeMode = _launchOpenCustomize;
    if (!self.popover.shown) {
        [self presentPopoverRelativeToButton:btn];
    }
    self.popover.animates = YES;
}

- (void)togglePopover:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;

    self.popover.behavior = NSPopoverBehaviorTransient;

    NSEvent *ev = [NSApp currentEvent];
    BOOL isRightClick = ev && (ev.type == NSEventTypeRightMouseDown ||
                               ev.type == NSEventTypeRightMouseUp ||
                               ((ev.type == NSEventTypeLeftMouseDown || ev.type == NSEventTypeLeftMouseUp) &&
                                (ev.modifierFlags & NSEventModifierFlagControl)));
    if (isRightClick) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self popoverRequestShowAdminMenuFromView:btn];
        return;
    }

    if (self.popover.shown) {
        [self.popover performClose:nil];
    } else {
        uint64_t nowTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (piano_popover_click_debounced(_lastPopoverCloseTick, nowTick, 150000000ULL)) {
            return;
        }
        [self presentPopoverRelativeToButton:btn];
    }
}

- (void)popoverWillShow:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = YES;
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleMenuDetailsForPrimaryInterface:_net.primaryInterface];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];

    [self updateStatusBarImage];
    [self refreshPopoverTelemetry];
    [self refreshUpdateState];
    [self updateActiveSubscriptions];

    [_updater checkIfDue];
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = NO;
    _lastPopoverCloseTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_popoverController.isCustomizeMode) {
        _popoverController.customizeMode = NO;
    }
    [self updateActiveSubscriptions];
}

#pragma mark - PianoStatusPopoverDelegate & Admin Actions

- (void)applyUpdatedPrefs:(PianoStatusPrefs)prefs {
    _prefs = prefs;
    _prefs.refreshIntervalSec = piano_clamp_refresh_interval(_prefs.refreshIntervalSec);
    saveStatusPrefs([NSUserDefaults standardUserDefaults], _prefs);

    if (_prefs.showCpu && !_cpu.valid) {
        _cpu = [_metrics sampleCpu];
        [self pushCpuSparklineSample];
    }
    if (_prefs.showMemory && !_mem.valid) {
        _mem = [_metrics sampleMemory];
    }
    if (_prefs.showBarNetwork && !_net.valid) {
        _net = [_metrics sampleNetwork];
        [self pushNetSparklineSample];
    }
    if (_prefs.showPower && (!_power.sourceKnown || _power.online || _prefs.showPowerOnBattery)) {
        _power = [_metrics readPowerFull:_popoverOpen];
    }

    _lastBarSignature = nil;
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
}

- (void)popoverDidUpdatePrefs:(PianoStatusPrefs)prefs {
    [self applyUpdatedPrefs:prefs];
}

- (void)popoverDidResetDefaultPrefs {
    PianoStatusPrefs defs = defaultStatusPrefs();
    [_popoverController setPrefs:defs];
    [self applyUpdatedPrefs:defs];
}

- (void)popoverRequestOpenProjectURL {
    NSURL *url = [NSURL URLWithString:kProjectURLString];
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)popoverRequestShowChangelog {
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    [_updater showChangelogPanel];
}

- (void)popoverRequestShowAdminMenuFromView:(NSView *)anchorView {
    [self refreshUpdateState];
    _rotationLockMenuItem.state = rotationLocked() ? NSControlStateValueOn : NSControlStateValueOff;
    NSPoint pt = NSMakePoint(0.0, anchorView.bounds.size.height + 4.0);
    [self.adminMenu popUpMenuPositioningItem:nil atLocation:pt inView:anchorView];
}

- (void)popoverRequestSetChargeLimit:(unsigned)limitPct {
    _prefs.chargeLimitPct = (limitPct >= 50 && limitPct < 100) ? limitPct : 0;
    saveStatusPrefs([NSUserDefaults standardUserDefaults], _prefs);
    [_metrics applyChargeLimit:_prefs.chargeLimitPct];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.8 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        self->_power = [self->_metrics readPowerFull:self->_popoverOpen];
        [self updateStatusBarImage];
        if (self->_popoverOpen) [self refreshPopoverTelemetry];
    });
}

- (void)openCustomizeFromMenu:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    (void)_popoverController.view;
    _popoverController.customizeMode = YES;
    if (!self.popover.shown) {
        [self presentPopoverRelativeToButton:btn];
    }
}

- (void)handleUpdateAction:(id)sender {
    (void)sender;
    if (_updater.state == PianoUpdateStateAvailable) {
        if (self.popover.shown) [self.popover performClose:nil];
        [_updater showChangelogPanel];
    } else {
        [_updater checkNow];
    }
}

- (void)showChangelog:(id)sender {
    (void)sender;
    [self popoverRequestShowChangelog];
}

- (void)showAbout:(id)sender {
    (void)sender;
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    NSMutableParagraphStyle *center = [[NSMutableParagraphStyle alloc] init];
    center.alignment = NSTextAlignmentCenter;
    center.lineSpacing = 3.0;
    NSDictionary *base = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: center,
    };

    NSMutableAttributedString *credits = [[NSMutableAttributedString alloc] init];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:
        [NSString stringWithFormat:@"%@\n%@\n", L(@"about.author"), L(@"about.license")] attributes:base]];

    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:L(@"about.project") attributes:base]];
    NSMutableDictionary *projLink = [base mutableCopy];
    projLink[NSLinkAttributeName] = [NSURL URLWithString:kProjectURLString];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:[NSString stringWithFormat:@"%@\n", kProjectRepo]
                                                                    attributes:projLink]];

    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:L(@"about.notices") attributes:base]];
    NSMutableDictionary *noticeLink = [base mutableCopy];
    noticeLink[NSLinkAttributeName] = [NSURL fileURLWithPath:kIdentityNoticePath];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:kIdentityNoticePath
                                                                    attributes:noticeLink]];

    NSMutableDictionary<NSAboutPanelOptionKey, id> *opts = [NSMutableDictionary dictionary];
    opts[NSAboutPanelOptionApplicationName] = kProjectName;
    opts[NSAboutPanelOptionApplicationVersion] = _appVersion;
    opts[NSAboutPanelOptionVersion] = _commitShort ?: @"";
    opts[NSAboutPanelOptionCredits] = credits;

    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:opts];
}

- (void)toggleRotationLock:(id)sender {
    (void)sender;
    CFPreferencesSetAppValue(CFSTR("Locked"), rotationLocked() ? kCFBooleanFalse : kCFBooleanTrue, ROTATION_DOMAIN);
    CFPreferencesAppSynchronize(ROTATION_DOMAIN);
    notify_post(ROTATION_PREFS_CHANGED);
}

- (void)quitApp:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

static void limitedPowerCallback(void *context) {
    PianoStatusApp *app = (__bridge PianoStatusApp *)context;
    [app handleLimitedPowerEvent];
}

int main(void) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        PianoStatusApp *delegate = [[PianoStatusApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}

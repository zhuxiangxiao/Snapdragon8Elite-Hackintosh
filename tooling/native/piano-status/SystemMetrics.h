// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics reader for PianoStatus: lightweight Mach CPU/VM counters,
// 64-bit NET_RT_IFLIST2 live network throughput + packet/IPv4 telemetry,
// GPU/display/storage/uptime state,
// and AppleSmartBattery power telemetry.
#import <Foundation/Foundation.h>
#import "StatusFormat.h"

typedef struct {
    BOOL valid;
    double totalPercent;
    double userPercent;
    double systemPercent;
} PianoCpuSample;

typedef struct {
    BOOL valid;
    uint64_t totalBytes;
    uint64_t usedBytes;
    uint64_t appBytes;
    uint64_t wiredBytes;
    uint64_t compressedBytes;
    uint64_t availableBytes;
    double usedPercent;
} PianoMemSample;

typedef NS_ENUM(NSInteger, PianoNetLinkKind) {
    PianoNetLinkNone = 0,
    PianoNetLinkWiFi,
    PianoNetLinkEthernet,
    PianoNetLinkCellular,
};

typedef struct {
    BOOL valid;
    BOOL activeLink;
    PianoNetLinkKind primaryKind;
    char primaryInterface[16];
    uint64_t rxBytesPerSec;
    uint64_t txBytesPerSec;
    uint64_t sessionRxBytes;
    uint64_t sessionTxBytes;
    uint64_t totalRxPackets;
    uint64_t totalTxPackets;
    uint64_t totalErrors;
} PianoNetSample;

typedef struct {
    unsigned cores;
    uint32_t currentKhz;
    uint32_t maxKhz;
    uint32_t ceilingKhz;
    double tempC;
    BOOL tempValid;
    BOOL valid;
} PianoClusterInfo;

enum { kPianoMaxClusters = 4 };

typedef struct {
    unsigned clusterCount;
    PianoClusterInfo clusters[kPianoMaxClusters];
    BOOL cpuModeValid;
    int cpuMode;          // kern.piano_cpu.mode: 0 boot, 1 fixed, 2 load governor
    BOOL cpuTempValid;
    double cpuTempC;      // PianoThermal TemperaturesDeciC hottest(cpu0/cpu1) / 10.0
    BOOL speedLimitValid;
    uint32_t cpuSpeedLimitPct;
    BOOL loadValid;
    double load1m;
    double load5m;
    double load15m;
    BOOL swapValid;
    uint64_t swapUsedBytes;
    uint64_t swapTotalBytes;
    BOOL pressureValid;
    int pressureLevel;    // kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical

    char primaryIpv4[24];
    char activeIfList[64];

    BOOL gpuValid;
    uint32_t gpuMaxMhz;
    uint32_t gpuCeilingMhz;
    BOOL gpuIrqActive;
    BOOL metalV2Valid;
    BOOL metalV2Enabled;
    BOOL metalV2BundlePresent;

    BOOL displayValid;
    uint32_t displayWidthPx;
    uint32_t displayHeightPx;
    uint32_t displayRefreshHz;
    BOOL backlightValid;
    int backlightPct;

    BOOL storageValid;
    uint64_t storageTotalBytes;
    uint64_t storageUsedBytes;
    uint64_t storageAvailBytes;

    BOOL uptimeValid;
    uint64_t uptimeSeconds;
    uint32_t lastResetUsbStep;   // PianoUsbHost piano-usbhost-last-step: the previous boot reset during a USB host loan (0: none; not currently published, row stays hidden)
    char kernelRelease[32];
} PianoMenuDetails;

typedef struct {
    BOOL valid;
    BOOL sourceKnown;
    BOOL online;
    BOOL charging;
    BOOL fullyCharged;
    int percent;
    int voltageMv;
    int amperageMa;
    double temperatureC;
    BOOL temperatureValid;
    unsigned timeToFullMin;
    unsigned timeToEmptyMin;
    char adapterDescription[64];

    // Charge-limit status: AppleSmartBattery per-key surface (PianoBattery.cpp:64-69);
    // charger row from PianoPower's PianoChargerText (PianoPower.cpp:1544).
    BOOL chargeLimitKnown;
    BOOL chargeLimitEnabled;
    unsigned chargeLimitStop;
    unsigned chargeLimitResume;
    char chargerText[64];
} PianoPowerSample;

NS_ASSUME_NONNULL_BEGIN

@interface PianoMetricsCollector : NSObject

- (instancetype)init;
- (PianoCpuSample)sampleCpu;
- (PianoMemSample)sampleMemory;
- (PianoNetSample)sampleNetwork;
- (PianoMenuDetails)sampleMenuDetailsForPrimaryInterface:(nullable const char *)primaryIf;
- (PianoPowerSample)readPowerFull:(BOOL)full;
- (BOOL)applyChargeLimit:(unsigned)limitPct;

@end

NS_ASSUME_NONNULL_END

// SPDX-License-Identifier: BSD-2-Clause-Patent
// CMIO publisher for the two Piano sensors (32BGRA / 420v / 420f at 15..30 fps) and optional test camera.
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <os/log.h>
#import <IOKit/IOKitLib.h>
#import <CoreGraphics/CoreGraphics.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include "../../../drivers/PianoCamera/PianoCameraABI.h"
#include "../../../drivers/PianoCamera/CameraIsp.h"
#import "Devices.h"
#include "CameraOutput.h"

static os_log_t gLog;

// ------------------------------------------------------------------------------------------------------------------ the stream
@interface PianoStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
- (instancetype)initWithWidth:(int32_t)width height:(int32_t)height sensor:(uint32_t)sensor;
@end

@implementation PianoStreamSource {
  CVPixelBufferPoolRef _outputPools[kPianoOutputFormatCount], _sourcePool;
  NSArray<CMIOExtensionStreamFormat *> *_formats;
  dispatch_source_t _timer;
  dispatch_semaphore_t _timerCancelled;
  dispatch_queue_t _outputQueue, _captureQueue;
  NSObject *_lifecycleLock;
  int32_t _nativeWidth, _nativeHeight;
  uint32_t _sensor;
  atomic_bool _running;
  atomic_uint_fast64_t _captureDropped;
  // Output queue owns all published state, scratch conversion buffer, and latest immutable source reference.
  NSUInteger _activeFormat;
  CMTime _duration, _maxDuration;
  CVPixelBufferRef _latest;
  uint8_t *_scratchBgra;
  size_t _scratchBytes;
  uint64_t _latestSequence, _latestDrops, _latestSourceNs;
  uint64_t _frame, _dropped, _repeated, _sourceFrames, _staleTicks, _discontinuities;
  uint64_t _lastPublishedSequence, _lastPresentationTicks, _lastPresentationNs, _lastDropCount, _firstDropCount;
  BOOL _configurationChanged, _stalled;
  // Capture queue owns the RAW lease, ISP buffers/state and capture counters.
  io_connect_t _connection;
  mach_vm_address_t _raw;
  mach_vm_size_t _rawSize;
  float *_work;
  size_t _workCount;
  PianoIspState _ispState;
  uint64_t _lastReadSequence, _ispTotal, _ispMax, _converted;
}

static CVReturn makePoolWithType(uint32_t width, uint32_t height, OSType pixelFormat, BOOL ioSurface, CVPixelBufferPoolRef *pool)
{
  NSMutableDictionary *attrs = [@{
    (id)kCVPixelBufferWidthKey : @(width),
    (id)kCVPixelBufferHeightKey : @(height),
    (id)kCVPixelBufferPixelFormatTypeKey : @(pixelFormat),
  } mutableCopy];
  if (ioSurface) {
    attrs[(id)kCVPixelBufferIOSurfacePropertiesKey] = @{};
    if (pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
      attrs[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
    }
  }
  return CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attrs, pool);
}

__attribute__((unused)) static CVReturn makePool(uint32_t width, uint32_t height, CVPixelBufferPoolRef *pool)
{
  return makePoolWithType(width, height, kCVPixelFormatType_32BGRA, YES, pool);
}

static OSType cvPixelFormatForFourcc(uint32_t fourcc)
{
  switch (fourcc) {
  case kPianoFourcc420v: return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  case kPianoFourcc420f: return kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  default: return kCVPixelFormatType_32BGRA;
  }
}

static NSDictionary *timeDictionary(CMTime time)
{
  return CFBridgingRelease(CMTimeCopyAsDictionary(time, kCFAllocatorDefault));
}

static BOOL validDuration(NSUInteger index, CMTime time)
{
  return CMTIME_IS_NUMERIC(time) && time.epoch == 0 && pianoOutputDurationValid((unsigned)index, time.value, time.timescale);
}

static BOOL positiveTime(CMTime time)
{
  return CMTIME_IS_NUMERIC(time) && time.epoch == 0 && pianoOutputDurationPositive(time.value, time.timescale);
}

static CMTime clampDuration(CMTime time)
{
  int64_t value = time.value;
  int32_t timescale = time.timescale;
  pianoOutputClampDuration(&value, &timescale);
  return (value == time.value && timescale == time.timescale) ? time : CMTimeMake(value, timescale);
}

- (instancetype)initWithWidth:(int32_t)width height:(int32_t)height sensor:(uint32_t)sensor
{
  if (!(self = [super init])) return nil;
  if (width <= 0 || height <= 0 || width > 1280 || height > 768 ||
      (sensor == kPianoCameraFront && (width != 816 || (height != 458 && height != 459))) ||
      (sensor == kPianoCameraRear && (width != 1020 || height != 768)) ||
      (sensor && sensor != kPianoCameraFront && sensor != kPianoCameraRear)) return nil;
  _nativeWidth = width;
  _nativeHeight = height;
  _sensor = sensor;
  _duration = _maxDuration = CMTimeMake(1, kPianoNativeFps);
  atomic_init(&_running, false);
  atomic_init(&_captureDropped, 0);
  _lifecycleLock = [NSObject new];
  _outputQueue = dispatch_queue_create("com.unixnu.PianoCamera.output", DISPATCH_QUEUE_SERIAL);
  _captureQueue = dispatch_queue_create("com.unixnu.PianoCamera.capture", DISPATCH_QUEUE_SERIAL);
  _scratchBytes = (size_t)kPianoHdWidth * kPianoHdHeight * 4u;
  _scratchBgra = malloc(_scratchBytes);
  if (!_scratchBgra) return nil;

  NSDictionary *color = @{
      (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries:
          (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
      (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction:
          (__bridge NSString *)kCMFormatDescriptionTransferFunction_sRGB,
  };
  NSMutableArray *formats = [NSMutableArray array];
  for (unsigned index = 0; index < kPianoOutputFormatCount; ++index) {
    PianoOutputFormat f = pianoOutputFormat((uint32_t)width, (uint32_t)height, index);
    OSType subtype = cvPixelFormatForFourcc(f.fourcc);
    CMFormatDescriptionRef description = NULL;
    NSMutableDictionary *extensions = [color mutableCopy];
    if (subtype != kCVPixelFormatType_32BGRA)
      extensions[(__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix] =
          (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2;
    OSStatus result = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, subtype, (int32_t)f.width, (int32_t)f.height,
                                                    (__bridge CFDictionaryRef)extensions, &description);
    if (!result) {
      [formats addObject:[CMIOExtensionStreamFormat streamFormatWithFormatDescription:description
                           maxFrameDuration:CMTimeMake(1, f.minFps) minFrameDuration:CMTimeMake(1, f.maxFps)
                           validFrameDurations:nil]];
      CFRelease(description);
      result = makePoolWithType(f.width, f.height, subtype, YES, &_outputPools[index]);
    }
    if (result) {
      os_log_error(gLog, "camera init failed sensor=%u format=%u result=%d", _sensor, index, (int)result);
      return nil;
    }
  }
  _formats = [formats copy];
  // _sourcePool stays strictly in CPU process memory (never crosses XPC / IOSurface), preventing odd-height IOSurface failures.
  if (sensor && makePoolWithType((uint32_t)width, (uint32_t)height, kCVPixelFormatType_32BGRA, NO, &_sourcePool)) {
    os_log_error(gLog, "camera source pool create failed sensor=%u %dx%d", _sensor, width, height);
    return nil;
  }
  return self;
}

- (void)dealloc
{
  if (_latest) CVPixelBufferRelease(_latest);
  if (_sourcePool) CVPixelBufferPoolRelease(_sourcePool);
  for (unsigned i = 0; i < kPianoOutputFormatCount; ++i)
    if (_outputPools[i]) CVPixelBufferPoolRelease(_outputPools[i]);
  free(_scratchBgra);
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats { return _formats; }

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex, CMIOExtensionPropertyStreamFrameDuration,
                              CMIOExtensionPropertyStreamMaxFrameDuration, nil];
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError
{
  CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
  dispatch_sync(_outputQueue, ^{
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) p.activeFormatIndex = @(self->_activeFormat);
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) p.frameDuration = timeDictionary(self->_duration);
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration]) p.maxFrameDuration = timeDictionary(self->_maxDuration);
    os_log(gLog, "camera format query sensor=%u index=%lu duration=%lld/%d max=%lld/%d", self->_sensor,
           (unsigned long)self->_activeFormat, self->_duration.value, self->_duration.timescale,
           self->_maxDuration.value, self->_maxDuration.timescale);
  });
  return p;
}

- (void)retimeOutput
{
  if (_timer) {
    uint64_t interval = (uint64_t)llround(CMTimeGetSeconds(_duration) * NSEC_PER_SEC);
    dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, interval, NSEC_PER_MSEC);
  }
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)properties error:(NSError **)outError
{
  NSNumber *index = properties.activeFormatIndex;
  NSDictionary *requested = properties.frameDuration, *requestedMax = properties.maxFrameDuration;
  __block BOOL accepted = NO;
  __block NSDictionary *changed;
  dispatch_sync(_outputQueue, ^{
    NSUInteger next = self->_activeFormat;
    if (index) {
      if (![index isKindOfClass:NSNumber.class]) return;
      if (CFNumberIsFloatType((__bridge CFNumberRef)index)) {
        double dv = index.doubleValue;
        if (!isfinite(dv) || dv < 0 || dv >= (double)kPianoOutputFormatCount || floor(dv) != dv) return;
        next = (NSUInteger)dv;
      } else {
        long long iv = index.longLongValue;
        uint64_t uv = index.unsignedLongLongValue;
        if (iv < 0 || uv >= (uint64_t)kPianoOutputFormatCount) return;
        next = (NSUInteger)uv;
      }
    }
    CMTime duration = requested ? CMTimeMakeFromDictionary((__bridge CFDictionaryRef)requested) : self->_duration;
    CMTime maximum = requestedMax ? CMTimeMakeFromDictionary((__bridge CFDictionaryRef)requestedMax) : self->_maxDuration;
    if (requested && !positiveTime(duration)) return;
    if (requestedMax && !positiveTime(maximum)) return;
    if (!requested && !validDuration(next, duration)) duration = CMTimeMake(1, kPianoNativeFps);
    if (!requestedMax && !validDuration(next, maximum)) maximum = CMTimeMake(1, kPianoNativeFps);
    if (requested && requestedMax &&
        pianoOutputCompareDurations(duration.value, duration.timescale, maximum.value, maximum.timescale) > 0) return;
    if (requested) duration = clampDuration(duration);
    if (requestedMax) maximum = clampDuration(maximum);
    if (!validDuration(next, duration) || !validDuration(next, maximum)) return;
    if (CMTimeCompare(duration, maximum) > 0) {
      if (requested && !requestedMax) maximum = duration;
      else if (requestedMax && !requested) duration = maximum;
      else return;
    }
    const BOOL different = next != self->_activeFormat || CMTimeCompare(duration, self->_duration) ||
                           CMTimeCompare(maximum, self->_maxDuration);
    self->_activeFormat = next;
    self->_duration = duration;
    self->_maxDuration = maximum;
    if (different) {
      self->_configurationChanged = YES;
      [self retimeOutput];
      changed = @{
        CMIOExtensionPropertyStreamActiveFormatIndex: [CMIOExtensionPropertyState propertyStateWithValue:@(next)],
        CMIOExtensionPropertyStreamFrameDuration: [CMIOExtensionPropertyState propertyStateWithValue:timeDictionary(duration)],
        CMIOExtensionPropertyStreamMaxFrameDuration: [CMIOExtensionPropertyState propertyStateWithValue:timeDictionary(maximum)],
      };
    }
    accepted = YES;
    os_log(gLog, "camera format set sensor=%u index=%lu duration=%lld/%d max=%lld/%d running=%u", self->_sensor,
           (unsigned long)next, duration.value, duration.timescale, maximum.value, maximum.timescale,
           atomic_load(&self->_running));
  });
  if (changed) [_stream notifyPropertiesChanged:changed];
  if (!accepted) {
    os_log_error(gLog, "camera format rejected sensor=%u index=%{public}@ duration=%{public}@ max=%{public}@",
                 _sensor, index, requested, requestedMax);
    if (outError) *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL
                     userInfo:@{NSLocalizedDescriptionKey: @"Unsupported format index or invalid frame duration (supported positive durations clamped to 15..30 fps, BGRA/420v/420f)."}];
  }
  return accepted;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client { return YES; }

- (BOOL)fillBase:(uint8_t *)base stride:(size_t)stride width:(int32_t)width height:(int32_t)height
{
  if (!base || width <= 0 || height <= 0 || !pianoOutputRowsValid(stride, (uint64_t)width * 4u, (uint32_t)height)) return NO;
  static const uint8_t bars[8][3] = {{255, 255, 255}, {0, 255, 255}, {255, 255, 0}, {0, 255, 0},
                                     {255, 0, 255}, {0, 0, 255},   {255, 0, 0},   {16, 16, 16}};
  const uint32_t shift = (uint32_t)(_frame * 8 % (uint32_t)width), sweep = (uint32_t)(_frame * 6 % (uint32_t)height);
  for (int32_t y = 0; y < height; ++y) {
    uint8_t *row = base + (size_t)y * stride;
    for (int32_t x = 0; x < width; ++x) {
      const uint8_t *c = bars[((x + shift) % (uint32_t)width) * 8 / (uint32_t)width];
      uint8_t *px = row + (size_t)x * 4;
      const int line = (uint32_t)y >= sweep && (uint32_t)y < sweep + 4;
      px[0] = line ? 255 : c[0]; px[1] = line ? 255 : c[1]; px[2] = line ? 255 : c[2]; px[3] = 255;
    }
  }
  const int32_t cell = MAX(1, MIN(48, (width - 32) / 24)), square = MIN(32, cell);
  for (int bit = 0; bit < 24; ++bit) {
    const uint8_t v = (_frame >> (23 - bit)) & 1 ? 255 : 0;
    for (int32_t y = 16; y < MIN(48, height); ++y)
      for (int32_t x = 16 + bit * cell; x < MIN(16 + bit * cell + square, width); ++x) {
        uint8_t *px = base + (size_t)y * stride + (size_t)x * 4;
        px[0] = px[1] = px[2] = v;
      }
  }
  return YES;
}

- (BOOL)fill:(CVPixelBufferRef)pb
{
  return [self fillBase:CVPixelBufferGetBaseAddress(pb)
                 stride:CVPixelBufferGetBytesPerRow(pb)
                  width:(int32_t)CVPixelBufferGetWidth(pb)
                 height:(int32_t)CVPixelBufferGetHeight(pb)];
}

static IOReturn liveCall(io_connect_t connection, uint32_t op, const void *in, size_t inSize, void *out, size_t size)
{
  size_t actual = size;
  IOReturn result = IOConnectCallStructMethod(connection, op, in, inSize, out, &actual);
  return !result && actual != size ? kIOReturnBadArgument : result;
}

static BOOL ioResult(IOReturn status, NSError **outError)
{
  if (status && outError) *outError = [NSError errorWithDomain:NSMachErrorDomain code:status userInfo:nil];
  return status == kIOReturnSuccess;
}

// The one place a sample leaves the extension (the host tests observe the flags here).
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  [_stream sendSampleBuffer:sample discontinuity:flags hostTimeInNanoseconds:ns];
}

- (void)publish:(CVPixelBufferRef)pb ticks:(uint64_t)ticks sequence:(uint64_t)sequence drops:(uint64_t)drops
{
  if (ticks <= _lastPresentationTicks) { ++_dropped; return; }
  CMTime pts = CMClockMakeHostTimeFromSystemUnits(ticks);
  CMTime ns = CMTimeConvertScale(pts, NSEC_PER_SEC, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
  if (!CMTIME_IS_NUMERIC(ns) || ns.value <= 0 || (uint64_t)ns.value <= _lastPresentationNs) { ++_dropped; return; }
  CMSampleTimingInfo timing = {_duration, pts, kCMTimeInvalid};
  CMSampleBufferRef sample = NULL;
  CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
                        kCVAttachmentMode_ShouldPropagate);
  if (CVPixelBufferIsPlanar(pb))
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
  CMVideoFormatDescriptionRef description = NULL;
  OSStatus error = CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &description);
  if (!error) {
    error = CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pb, description, &timing, &sample);
    CFRelease(description);
  }
  if (error) { ++_dropped; return; }
  const uint64_t interval = (uint64_t)llround(CMTimeGetSeconds(_duration) * NSEC_PER_SEC);
  const BOOL gap = pianoOutputDiscontinuity(_configurationChanged, _lastPresentationNs, (uint64_t)ns.value, interval);
  if (!_frame) _firstDropCount = drops;
  if (gap) {
    ++_discontinuities;
    os_log(gLog, "camera discontinuity sensor=%u seq=%llu delta_ns=%llu source_drops=%llu format_change=%u",
           _sensor, sequence, _lastPresentationNs ? (uint64_t)ns.value - _lastPresentationNs : 0, drops - _firstDropCount,
           _configurationChanged);
  }
  _lastPresentationTicks = ticks;
  _lastPresentationNs = ns.value;
  _lastDropCount = drops;
  _configurationChanged = NO;
  const BOOL repeated = _sensor && sequence == _lastPublishedSequence;
  _lastPublishedSequence = sequence;
  if (repeated) ++_repeated;
  [self deliverSample:sample
        discontinuity:gap ? CMIOExtensionStreamDiscontinuityFlagSampleDropped : CMIOExtensionStreamDiscontinuityFlagNone
             hostTime:(uint64_t)ns.value];
  CFRelease(sample);
  if (++_frame == 1)
    os_log(gLog, "camera first sample sensor=%u index=%lu seq=%llu pts_ns=%lld pool=%u", _sensor,
           (unsigned long)_activeFormat, sequence, ns.value, (unsigned)kPianoDeliveryBuffers);
  if (_frame % 30 == 0)
    os_log(gLog, "camera output sensor=%u index=%lu sent=%llu sources=%llu repeated=%llu dropped=%llu stale_ticks=%llu "
           "source_drops=%llu discontinuities=%llu duration=%lld/%d",
           _sensor, (unsigned long)_activeFormat, _frame, _sourceFrames, _repeated, _dropped, _staleTicks,
           _lastDropCount - _firstDropCount, _discontinuities, _duration.value, _duration.timescale);
}

static CVPixelBufferRef borrowPixel(CVPixelBufferPoolRef pool, unsigned threshold)
{
  CVPixelBufferRef pb = NULL;
  NSDictionary *limits = @{(__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey: @(threshold)};
  CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool, (__bridge CFDictionaryRef)limits, &pb);
  return pb;
}

- (void)tick
{
  [self tickAtSourceTime:clock_gettime_nsec_np(CLOCK_UPTIME_RAW)];
}

- (void)tickAtSourceTime:(uint64_t)now
{
  if (!atomic_load(&_running)) return;
  if (_sensor && (!_latest || !pianoOutputSourceFresh(now, _latestSourceNs))) {
    ++_staleTicks;
    if (_latest && !_stalled) {
      os_log_error(gLog, "camera source stalled sensor=%u seq=%llu age_ns=%llu repeated=%llu", _sensor,
                   _latestSequence, now >= _latestSourceNs ? now - _latestSourceNs : 0, _repeated);
      _stalled = YES;
      _configurationChanged = YES;
    }
    return;
  }
  const PianoOutputFormat fmt = pianoOutputFormat((uint32_t)_nativeWidth, (uint32_t)_nativeHeight, (unsigned)_activeFormat);
  CVPixelBufferRef delivered = borrowPixel(_outputPools[_activeFormat], kPianoDeliveryBuffers);
  if (!delivered) { ++_dropped; return; }

  BOOL initialized = NO;
  if (fmt.fourcc == kPianoFourccBGRA) {
    if (!CVPixelBufferLockBaseAddress(delivered, 0)) {
      if (!_sensor) {
        initialized = [self fill:delivered];
      } else if (!CVPixelBufferLockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly)) {
        initialized = pianoOutputScaleBGRA(CVPixelBufferGetBaseAddress(_latest), (uint32_t)_nativeWidth, (uint32_t)_nativeHeight,
                                           CVPixelBufferGetBytesPerRow(_latest), CVPixelBufferGetBaseAddress(delivered),
                                           fmt.width, fmt.height, CVPixelBufferGetBytesPerRow(delivered));
        CVPixelBufferUnlockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly);
      }
      CVPixelBufferUnlockBaseAddress(delivered, 0);
    }
  } else {
    const size_t ss = (size_t)fmt.width * 4u;
    if (_scratchBgra && (size_t)fmt.height * ss <= _scratchBytes) {
      BOOL scaled = NO;
      if (!_sensor) {
        scaled = [self fillBase:_scratchBgra stride:ss width:(int32_t)fmt.width height:(int32_t)fmt.height];
      } else if (!CVPixelBufferLockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly)) {
        scaled = pianoOutputScaleBGRA(CVPixelBufferGetBaseAddress(_latest), (uint32_t)_nativeWidth, (uint32_t)_nativeHeight,
                                      CVPixelBufferGetBytesPerRow(_latest), _scratchBgra, fmt.width, fmt.height, ss);
        CVPixelBufferUnlockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly);
      }
      if (scaled && !CVPixelBufferLockBaseAddress(delivered, 0)) {
        if (fmt.fourcc == kPianoFourcc420f)
          initialized = pianoOutputBGRAto420f(_scratchBgra, fmt.width, fmt.height, ss,
                                              CVPixelBufferGetBaseAddressOfPlane(delivered, 0),
                                              CVPixelBufferGetBytesPerRowOfPlane(delivered, 0),
                                              CVPixelBufferGetBaseAddressOfPlane(delivered, 1),
                                              CVPixelBufferGetBytesPerRowOfPlane(delivered, 1));
        else
          initialized = pianoOutputBGRAto420v(_scratchBgra, fmt.width, fmt.height, ss,
                                              CVPixelBufferGetBaseAddressOfPlane(delivered, 0),
                                              CVPixelBufferGetBytesPerRowOfPlane(delivered, 0),
                                              CVPixelBufferGetBaseAddressOfPlane(delivered, 1),
                                              CVPixelBufferGetBytesPerRowOfPlane(delivered, 1));
        CVPixelBufferUnlockBaseAddress(delivered, 0);
      }
    }
  }

  if (initialized && atomic_load(&_running)) {
    if (fmt.fourcc != kPianoFourccBGRA && !_frame)
      os_log(gLog, "camera cpu-nv12 sensor=%u fmt=%#x %ux%u Y=%zu UV=%zu complete-before-send",
             _sensor, fmt.fourcc, fmt.width, fmt.height,
             CVPixelBufferGetBytesPerRowOfPlane(delivered, 0), CVPixelBufferGetBytesPerRowOfPlane(delivered, 1));
    [self publish:delivered ticks:mach_absolute_time() sequence:_sensor ? _latestSequence : _frame + 1
            drops:_latestDrops + atomic_load(&_captureDropped)];
  } else {
    ++_dropped;
  }
  CVPixelBufferRelease(delivered);
}

static BOOL validLiveFrame(const PianoCameraLiveFrame *frame, uint32_t sensor, uint64_t mapSize, uint64_t lastSequence)
{
  if (!frame || (sensor != kPianoCameraRear && sensor != kPianoCameraFront)) return NO;
  const BOOL rear = sensor == kPianoCameraRear;
  const uint32_t rawWidth = rear ? 4080 : 3264, rawHeight = rear ? 3072 : 1836, stride = rear ? 5104 : 4080;
  return frame->version == kPianoCameraLiveVersion && frame->sensor == sensor && frame->slot < kPianoCameraSlots &&
      frame->width == rawWidth && frame->height == rawHeight && frame->stride == stride &&
      frame->bayer == (rear ? kPianoCameraGRBG : kPianoCameraBGGR) && frame->black < 1023 &&
      frame->bytes == stride * rawHeight && frame->bytes <= kPianoCameraSlotBytes && frame->sofTicks &&
      frame->sequence > lastSequence && (uint64_t)frame->slot * kPianoCameraSlotBytes + frame->bytes <= mapSize;
}

- (BOOL)convert:(const PianoCameraLiveFrame *)frame pixel:(CVPixelBufferRef)pb
{
  if (!_raw || !validLiveFrame(frame, _sensor, _rawSize, _lastReadSequence) || !pb ||
      CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA ||
      CVPixelBufferGetWidth(pb) != (size_t)_nativeWidth || CVPixelBufferGetHeight(pb) != (size_t)_nativeHeight) {
    if (atomic_load(&_captureDropped) < 5)
      os_log_error(gLog, "camera convert reject sensor=%u raw=%llu pb=%d w=%u h=%u stride=%u bayer=%u bytes=%u seq=%llu",
                   _sensor, (uint64_t)_raw, pb != NULL, frame ? frame->width : 0, frame ? frame->height : 0,
                   frame ? frame->stride : 0, frame ? frame->bayer : 0, frame ? frame->bytes : 0,
                   frame ? frame->sequence : 0);
    return NO;
  }
  if (CVPixelBufferLockBaseAddress(pb, 0)) return NO;
  uint8_t *base = CVPixelBufferGetBaseAddress(pb);
  const size_t rowBytes = CVPixelBufferGetBytesPerRow(pb);
  if (!base || !pianoOutputRowsValid(rowBytes, (uint64_t)_nativeWidth * 4u, (uint32_t)_nativeHeight)) {
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return NO;
  }
  const BOOL rear = _sensor == kPianoCameraRear;
  uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint8_t *raw = (const uint8_t *)(uintptr_t)_raw + (uint64_t)frame->slot * kPianoCameraSlotBytes;
  PianoIspConfig cfg = {
    .scale = 2u,
    .black = frame->black,
    .sensor = rear ? 1 : 2,
    .rotate180 = rear ? 1 : 0,   // Rear S5KJN1 is mounted upside-down (180 deg); front OV32D40 is upright (0 deg).
    .targetLuma = 0.195f,
    .ccm = {0},
  };
  const int rc = pianoIspPreviewBGRA(raw, frame->bytes, frame->width, frame->height, frame->stride, frame->bayer,
                                     &cfg, &_ispState, _work, _workCount,
                                     base, rowBytes * (size_t)_nativeHeight, (uint32_t)rowBytes,
                                     (uint32_t)_nativeWidth, (uint32_t)_nativeHeight);
  CVPixelBufferUnlockBaseAddress(pb, 0);
  if (rc) {
    if (atomic_load(&_captureDropped) < 5)
      os_log_error(gLog, "camera isp failed sensor=%u rc=%d", _sensor, rc);
    return NO;
  }
  const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
  _ispTotal += elapsed;
  _ispMax = MAX(_ispMax, elapsed);
  ++_converted;
  return YES;
}

// Called only with a fully converted, immutable source after its RAW lease has been returned.
- (void)acceptSource:(CVPixelBufferRef)pb sequence:(uint64_t)sequence drops:(uint64_t)drops sourceNs:(uint64_t)sourceNs
{
  dispatch_sync(_outputQueue, ^{
    if (!atomic_load(&self->_running)) return;
    if (self->_latest) CVPixelBufferRelease(self->_latest);
    self->_latest = CVPixelBufferRetain(pb);
    self->_latestSequence = sequence;
    self->_latestDrops = drops;
    self->_latestSourceNs = sourceNs;
    ++self->_sourceFrames;
    if (self->_stalled) os_log(gLog, "camera source resumed sensor=%u seq=%llu", self->_sensor, sequence);
    self->_stalled = NO;
  });
}

- (void)readLive
{
  uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 8 * NSEC_PER_SEC;
  while (atomic_load(&_running)) {
    @autoreleasepool {
      PianoCameraLiveFrame frame = {0};
      IOReturn result = liveCall(_connection, kPianoCameraLiveWait, NULL, 0, &frame, sizeof frame);
      if (result == kIOReturnTimeout && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) continue;
      if (result) {
        if (atomic_load(&_running)) {
          os_log_error(gLog, "camera RAW wait failed sensor=%u result=%#x", _sensor, result);
          PianoCameraLiveStatus state;
          liveCall(_connection, kPianoCameraLiveStop, NULL, 0, &state, sizeof state);
        }
        break;
      }
      deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + NSEC_PER_SEC;
      CVPixelBufferRef pb = borrowPixel(_sourcePool, 3);
      if (!pb) {
        CVPixelBufferCreate(kCFAllocatorDefault, _nativeWidth, _nativeHeight, kCVPixelFormatType_32BGRA, NULL, &pb);
        if (!pb && atomic_load(&_captureDropped) < 5)
          os_log_error(gLog, "camera source pixel alloc failed sensor=%u %dx%d", _sensor, _nativeWidth, _nativeHeight);
      }
      const BOOL valid = pb && [self convert:&frame pixel:pb];
      PianoCameraLiveReleaseArgs release = {kPianoCameraLiveVersion, frame.slot, frame.sequence};
      result = liveCall(_connection, kPianoCameraLiveRelease, &release, sizeof release, NULL, 0);
      if (valid && !result && atomic_load(&_running)) {
        _lastReadSequence = frame.sequence;
        [self acceptSource:pb sequence:frame.sequence drops:frame.drops sourceNs:clock_gettime_nsec_np(CLOCK_UPTIME_RAW)];
      } else {
        atomic_fetch_add(&_captureDropped, 1);
      }
      if (pb) CVPixelBufferRelease(pb);
      if (result) {
        os_log_error(gLog, "camera RAW lease release failed sensor=%u result=%#x", _sensor, result);
        PianoCameraLiveStatus state;
        liveCall(_connection, kPianoCameraLiveStop, NULL, 0, &state, sizeof state);
        break;
      }
    }
  }
}

- (BOOL)openLiveAndReturnError:(NSError **)outError
{
  if (_sensor) {
    const size_t maxW = MAX((size_t)_nativeWidth, 1020u), maxH = MAX((size_t)_nativeHeight + 1u, 768u);
    _workCount = maxW * maxH * 3u;
    _work = malloc(_workCount * sizeof(float));
    memset(&_ispState, 0, sizeof _ispState);
    const char *step = !_work ? "isp-work" : "service-open";
    IOReturn result = _work ? kIOReturnNotFound : kIOReturnNoMemory;
    if (_work) {
      io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoCamera"));
      if (service) {
        result = IOServiceOpen(service, mach_task_self(), 0, &_connection);
        IOObjectRelease(service);
      }
      os_log(gLog, "camera role open sensor=%u result=%#x", _sensor, result);
    }
    if (!result) {
      step = "abi2-start";
      PianoCameraLiveStartArgs req = {kPianoCameraLiveVersion, _sensor};
      for (unsigned attempt = 0; attempt < 15; ++attempt) {
        result = liveCall(_connection, kPianoCameraLiveStart, &req, sizeof req, NULL, 0);
        if (result != kIOReturnBusy) break;
        usleep(100000);
      }
      os_log(gLog, "camera ABI2 start sensor=%u result=%#x", _sensor, result);
    }
    const BOOL started = !result;
    if (!result) {
      step = "ring-map";
      result = IOConnectMapMemory64(_connection, kPianoCameraMemoryRing, mach_task_self(), &_raw, &_rawSize,
                                    kIOMapAnywhere | kIOMapReadOnly);
      os_log(gLog, "camera ring map sensor=%u bytes=%llu result=%#x", _sensor, _rawSize, result);
      if (!result && (!_raw || _rawSize != kPianoCameraSlots * (uint64_t)kPianoCameraSlotBytes)) {
        step = "ring-length";
        result = kIOReturnBadArgument;
      }
    }
    if (result) {
      os_log_error(gLog, "camera stream start failed sensor=%u step=%{public}s result=%#x", _sensor, step, result);
      if (started) {
        PianoCameraLiveStatus state = {0};
        [self stopLive:&state];
      }
      [self closeLive];
      return ioResult(result, outError);
    }
  }
  return YES;
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
  @synchronized (_lifecycleLock) {
    if (atomic_load(&_running)) return YES;
    _lastReadSequence = _ispTotal = _ispMax = _converted = 0;
    atomic_store(&_captureDropped, 0);
    dispatch_sync(_outputQueue, ^{
      self->_frame = self->_dropped = self->_repeated = self->_sourceFrames = self->_staleTicks = self->_discontinuities = 0;
      self->_lastPublishedSequence = self->_lastPresentationTicks = self->_lastPresentationNs = self->_lastDropCount = 0;
      self->_firstDropCount = 0;
      self->_latestSequence = self->_latestDrops = self->_latestSourceNs = 0;
      self->_stalled = self->_configurationChanged = NO;
    });
    if (![self openLiveAndReturnError:outError]) return NO;
    atomic_store(&_running, true);
    dispatch_sync(_outputQueue, ^{
      self->_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self->_outputQueue);
      self->_timerCancelled = dispatch_semaphore_create(0);
      dispatch_semaphore_t cancelled = self->_timerCancelled;
      dispatch_source_set_cancel_handler(self->_timer, ^{ dispatch_semaphore_signal(cancelled); });
      __weak PianoStreamSource *weakSelf = self;
      dispatch_source_set_event_handler(self->_timer, ^{ [weakSelf tick]; });
      [self retimeOutput];
      dispatch_resume(self->_timer);
      os_log(gLog, "camera stream start sensor=%u index=%lu duration=%lld/%d source_fps=%d", self->_sensor,
             (unsigned long)self->_activeFormat, self->_duration.value, self->_duration.timescale, kPianoNativeFps);
    });
    if (_sensor) dispatch_async(_captureQueue, ^{ [self readLive]; });
    return YES;
  }
}

- (IOReturn)stopLive:(PianoCameraLiveStatus *)state
{
  if (!_connection) return kIOReturnSuccess;
  IOReturn result = liveCall(_connection, kPianoCameraLiveStop, NULL, 0, state, sizeof *state);
  if (!result && (state->version != kPianoCameraLiveVersion || state->sensor != _sensor)) return kIOReturnBadArgument;
  return result;
}

- (void)closeLive
{
  if (_raw) IOConnectUnmapMemory64(_connection, kPianoCameraMemoryRing, mach_task_self(), _raw);
  if (_connection) IOServiceClose(_connection);
  _raw = _rawSize = _connection = 0;
  free(_work);
  _work = NULL;
  _workCount = 0;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
  @synchronized (_lifecycleLock) {
    if (!atomic_exchange(&_running, false)) return YES;
    __block dispatch_semaphore_t cancelled;
    dispatch_sync(_outputQueue, ^{
      if (self->_timer) {
        cancelled = self->_timerCancelled;
        dispatch_source_cancel(self->_timer);
      }
      self->_timer = nil;
      self->_timerCancelled = nil;
    });
    if (cancelled) dispatch_semaphore_wait(cancelled, DISPATCH_TIME_FOREVER);
    PianoCameraLiveStatus state = {0};
    IOReturn result = [self stopLive:&state];
    dispatch_sync(_captureQueue, ^{});
    dispatch_sync(_outputQueue, ^{
      if (self->_latest) CVPixelBufferRelease(self->_latest);
      self->_latest = NULL;
      os_log(gLog, "camera output stop sensor=%u sent=%llu sources=%llu repeated=%llu dropped=%llu stale_ticks=%llu "
             "source_drops=%llu discontinuities=%llu",
             self->_sensor, self->_frame, self->_sourceFrames, self->_repeated, self->_dropped, self->_staleTicks,
             self->_lastDropCount - self->_firstDropCount, self->_discontinuities);
    });
    [self closeLive];
    os_log(gLog, "camera stream stop sensor=%u result=%#x state=%u clean=%u guard=%u smmu=%#x capture_dropped=%llu kernel_drops=%llu converted=%llu isp_avg_ns=%llu isp_max_ns=%llu",
           _sensor, result, state.state, state.cleanOff, state.guardFault, state.smmuFault, (uint64_t)atomic_load(&_captureDropped),
           state.dropped, _converted, _converted ? _ispTotal / _converted : 0, _ispMax);
    if (!result && _sensor && (state.state != kPianoCameraStopped || !state.cleanOff || state.guardFault || state.smmuFault))
      result = kIOReturnIOError;
    return ioResult(result, outError);
  }
}

@end

// ------------------------------------------------------------------------------------------------------------------ the device
@interface PianoDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) PianoStreamSource *streamSource;
- (instancetype)initWithName:(NSString *)name identifier:(NSString *)identifier sensor:(uint32_t)sensor
                        width:(int32_t)width height:(int32_t)height;
@end

@implementation PianoDeviceSource
- (instancetype)initWithName:(NSString *)name identifier:(NSString *)identifier sensor:(uint32_t)sensor
                        width:(int32_t)width height:(int32_t)height
{
  if (!(self = [super init])) return nil;
  NSUUID *deviceID = [[NSUUID alloc] initWithUUIDString:identifier];
  NSString *streamIdentifier = [identifier stringByReplacingOccurrencesOfString:@"50494E4F00" withString:@"50494E4F01"];
  NSUUID *streamID = [[NSUUID alloc] initWithUUIDString:streamIdentifier];
  _device = [CMIOExtensionDevice deviceWithLocalizedName:name deviceID:deviceID legacyDeviceID:identifier source:self];
  _streamSource = [[PianoStreamSource alloc] initWithWidth:width height:height sensor:sensor];
  if (!_streamSource) return nil;
  _streamSource.stream = [CMIOExtensionStream streamWithLocalizedName:name streamID:streamID
                                  direction:CMIOExtensionStreamDirectionSource clockType:CMIOExtensionStreamClockTypeHostTime
                                     source:_streamSource];
  NSError *error = nil;
  if (![_device addStream:_streamSource.stream error:&error]) {
    os_log_error(gLog, "camera addStream failed sensor=%u code=%ld", sensor, (long)error.code);
    return nil;
  }
  return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType,
                               CMIOExtensionPropertyDeviceModel,
                               CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
                               nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError
{
  CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) p.transportType = @((uint32_t)'bltn');
  if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = @"Xiaomi Pad 8 Pro";
  if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
    [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES]
            forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
  }
  return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError { return YES; }
@end

// ---------------------------------------------------------------------------------------------------------------- the provider
@interface PianoProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) NSArray<PianoDeviceSource *> *deviceSources;
@end

@implementation PianoProviderSource
static BOOL publishTestCamera(void)
{
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoCamera"));
  if (!service) return NO;
  CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("piano-camera-pattern"), kCFAllocatorDefault, 0);
  IOObjectRelease(service);
  int flag = 0;
  const BOOL enabled = value && CFGetTypeID(value) == CFNumberGetTypeID() &&
                       CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &flag) && flag == 1;
  if (value) CFRelease(value);
  return enabled;
}

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue
{
  if (!(self = [super init])) return nil;
  _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:queue];
  // Front native output uses 816x458 (even height for full IOSurface/VideoToolbox/Vision compatibility).
  PianoDeviceSource *front = [[PianoDeviceSource alloc] initWithName:PIANO_FRONT_NAME
                                     identifier:PIANO_FRONT_ID sensor:kPianoCameraFront width:816 height:458];
  PianoDeviceSource *rear = [[PianoDeviceSource alloc] initWithName:PIANO_REAR_NAME
                                     identifier:PIANO_REAR_ID sensor:kPianoCameraRear width:1020 height:768];
  if (!front || !rear) return nil;
  const BOOL testEnabled = publishTestCamera();
  NSMutableArray *sources = [NSMutableArray arrayWithObjects:front, rear, nil];
  if (testEnabled) {
    PianoDeviceSource *pattern = [[PianoDeviceSource alloc] initWithName:PIANO_PATTERN_NAME
                                       identifier:PIANO_PATTERN_ID sensor:0 width:1280 height:720];
    if (!pattern) return nil;
    [sources addObject:pattern];
  }
  _deviceSources = [sources copy];
  os_log(gLog, "camera device policy cmio-apps3-device-policy-v2 pattern=%u real=2", testEnabled);
  for (PianoDeviceSource *source in _deviceSources) {
    NSError *error = nil;
    if (![_provider addDevice:source.device error:&error]) {
      os_log_error(gLog, "camera addDevice failed code=%ld", (long)error.code);
      return nil;
    }
    os_log(gLog, "camera added %{public}@", source.device.localizedName);
  }
  return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError
{
  os_log(gLog, "client %{public}@ connected", client.clientID);
  return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client { os_log(gLog, "client %{public}@ gone", client.clientID); }

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:CMIOExtensionPropertyProviderManufacturer, CMIOExtensionPropertyProviderName, nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError
{
  CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) p.manufacturer = @"UniXNU-piano";
  if ([properties containsObject:CMIOExtensionPropertyProviderName]) p.name = @"PianoCamera";
  return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError { return YES; }
@end

int main(void)
{
  @autoreleasepool {
    gLog = os_log_create("com.unixnu.PianoCamera", "extension");
    os_log(gLog, "PianoCamera extension starting: formats=%u fps=%d..%d", kPianoOutputFormatCount, kPianoNativeFps, kPianoCompatMaxFps);
    dispatch_queue_t control = dispatch_queue_create("com.unixnu.PianoCamera.client", DISPATCH_QUEUE_SERIAL);
    __attribute__((objc_precise_lifetime)) PianoProviderSource *source = [[PianoProviderSource alloc] initWithClientQueue:control];
    if (!source) return 1;
    [CMIOExtensionProvider startServiceWithProvider:source.provider];
    CFRunLoopRun();
  }
  return 0;
}


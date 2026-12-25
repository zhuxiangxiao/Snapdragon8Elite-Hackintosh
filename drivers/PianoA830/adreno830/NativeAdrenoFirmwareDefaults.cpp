/* SPDX-License-Identifier: MIT */
/* Empty weak defaults for the four gen80000 images (ARCHITECTURE 2.2, 3.1). In runtime ESP-loading mode (OSS build), the board
 * loads the images from EFI/UniXNU/firmware/PianoA830/ via PianoFirmware into Adreno830Board before adreno830_start(). When
 * embedded firmware is linked, strong definitions override these weak symbols. If neither runtime ESP firmware nor embedded
 * images are present, length remains 0 and NativeAdrenoFirmware::validate in S0 refuses before anything reaches GMU/CP/TZ:
 *   native_adreno_firmware_image      gen80000_gmu.bin
 *   native_adreno_sqe_firmware_image  gen80000_sqe.fw
 *   native_adreno_aqe_firmware_image  gen80000_aqe.fw
 *   native_adreno_zap_image           gen80000_zap.mbn */
#include <stdint.h>
extern "C" __attribute__((weak)) const uint8_t native_adreno_firmware_image[1]={0};
extern "C" __attribute__((weak)) const uint64_t native_adreno_firmware_image_size=0;
extern "C" __attribute__((weak)) const uint8_t native_adreno_sqe_firmware_image[1]={0};
extern "C" __attribute__((weak)) const uint64_t native_adreno_sqe_firmware_image_size=0;
extern "C" __attribute__((weak)) const uint8_t native_adreno_aqe_firmware_image[1]={0};
extern "C" __attribute__((weak)) const uint64_t native_adreno_aqe_firmware_image_size=0;
extern "C" __attribute__((weak)) const uint8_t native_adreno_zap_image[1]={0};
extern "C" __attribute__((weak)) const uint64_t native_adreno_zap_image_size=0;

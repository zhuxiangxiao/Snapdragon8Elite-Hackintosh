/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspFirmware.h: CDSP firmware reader (modem_a/b FAT split MDT via NativeUfs,
 * plus read-only VFS files for apps_std userland DSP libraries).
 */
#ifndef PIANO_CDSP_FIRMWARE_H
#define PIANO_CDSP_FIRMWARE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int piano_cdsp_fw_open(const char *path, void **handle, uint64_t *size);
int piano_cdsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void piano_cdsp_fw_close(void *handle);

#ifdef __cplusplus
}
#endif

#endif /* PIANO_CDSP_FIRMWARE_H */

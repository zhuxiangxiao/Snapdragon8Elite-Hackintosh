/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_DSP_MEMORY_H
#define PIANO_DSP_MEMORY_H

/* Reserve cdsp@9d200000 for PAS 18. Keep 32-bit DSP buffers in the
 * DarwinBoot pil-tail (0x9ee00000..0xa3400000, 70 MiB, EfiReserved, < 4 GiB).
 *   0x9ee00000 +  8 MiB -> PianoSensors (FastRPC arena)
 *   0x9f600000 +  2 MiB -> PianoAudio   (128 KiB mapped DMA buffers)
 *   0x9f800000 + 60 MiB -> PianoCdsp    (<4 GiB RPC pool)
 */
#define PIANO_CDSP_FW_BASE              0x9d200000ull  /* freed CDSP firmware carveout (25 MiB) */
#define PIANO_CDSP_FW_BYTES             0x1900000ull
#define PIANO_CDSP_DTB_BASE             0x9eb00000ull  /* q6-cdsp-dtb carveout (512 KiB) */
#define PIANO_CDSP_DTB_BYTES            0x80000ull

#define PIANO_DSP_MEMORY_BASE           0x9ee00000ull  /* pil-tail (70 MiB, below 4 GiB) */
#define PIANO_DSP_MEMORY_BYTES          0x4600000ull

#define PIANO_DSP_MEMORY_SENSORS        0x9ee00000ull  /* PianoSensors: 8 MiB FastRPC arena */
#define PIANO_DSP_MEMORY_SENSORS_BYTES  0x800000ull
#define PIANO_DSP_MEMORY_AUDIO          0x9f600000ull  /* PianoAudio: 2 MiB slice (128 KiB mapped) */
#define PIANO_DSP_MEMORY_AUDIO_BYTES    0x200000ull
#define PIANO_DSP_MEMORY_CDSP           0x9f800000ull  /* PianoCdsp: 60 MiB <4 GiB RPC pool */
#define PIANO_DSP_MEMORY_CDSP_BYTES     0x3c00000ull
#define PIANO_DSP_MEMORY_SPARE          PIANO_DSP_MEMORY_CDSP
#define PIANO_DSP_MEMORY_SPARE_BYTES    PIANO_DSP_MEMORY_CDSP_BYTES

#if defined(__cplusplus)
static_assert(PIANO_DSP_MEMORY_SENSORS == PIANO_DSP_MEMORY_BASE, "sensors starts pil-tail");
static_assert(PIANO_DSP_MEMORY_SENSORS + PIANO_DSP_MEMORY_SENSORS_BYTES == PIANO_DSP_MEMORY_AUDIO, "sensors|audio contiguous");
static_assert(PIANO_DSP_MEMORY_AUDIO + PIANO_DSP_MEMORY_AUDIO_BYTES == PIANO_DSP_MEMORY_CDSP, "audio|cdsp contiguous");
static_assert(PIANO_DSP_MEMORY_CDSP + PIANO_DSP_MEMORY_CDSP_BYTES == PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES, "exact 70 MiB pil-tail");
static_assert(PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES <= 0xa3400000ull, "stays below ramoops");
static_assert(PIANO_CDSP_FW_BASE + PIANO_CDSP_FW_BYTES <= PIANO_DSP_MEMORY_BASE, "zero overlap with cdsp@9d200000");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(PIANO_DSP_MEMORY_SENSORS == PIANO_DSP_MEMORY_BASE, "sensors starts pil-tail");
_Static_assert(PIANO_DSP_MEMORY_SENSORS + PIANO_DSP_MEMORY_SENSORS_BYTES == PIANO_DSP_MEMORY_AUDIO, "sensors|audio contiguous");
_Static_assert(PIANO_DSP_MEMORY_AUDIO + PIANO_DSP_MEMORY_AUDIO_BYTES == PIANO_DSP_MEMORY_CDSP, "audio|cdsp contiguous");
_Static_assert(PIANO_DSP_MEMORY_CDSP + PIANO_DSP_MEMORY_CDSP_BYTES == PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES, "exact 70 MiB pil-tail");
_Static_assert(PIANO_DSP_MEMORY_BASE + PIANO_DSP_MEMORY_BYTES <= 0xa3400000ull, "stays below ramoops");
_Static_assert(PIANO_CDSP_FW_BASE + PIANO_CDSP_FW_BYTES <= PIANO_DSP_MEMORY_BASE, "zero overlap with cdsp@9d200000");
#endif

#endif

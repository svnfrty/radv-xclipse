/* SPDX-License-Identifier: MIT */

#ifndef RADV_XCLIPSE_SCRATCH_H
#define RADV_XCLIPSE_SCRATCH_H

#include <stdbool.h>
#include <stdint.h>

/* Express a 256-byte compiler requirement in the queue's 1 KiB units. The
 * queue then programs that many units of WAVESIZE and allocates at the larger
 * unit, so the ring covers both possible hardware strides. */
static inline bool
radv_xclipse_scratch_bytes(uint32_t bytes_per_wave, uint32_t *queue_bytes)
{
   const uint64_t wavesize = ((uint64_t)bytes_per_wave + 255) / 256;

   /* GFX10.3 TMPRING_SIZE.WAVESIZE is bits 24:12. The shared register macros
    * also cover generations with wider fields, so use this generation's limit. */
   if (wavesize > 0x1fff)
      return false;

   *queue_bytes = (uint32_t)wavesize * 1024;
   return true;
}

/* Round a 256-byte compiler requirement up to the queue's 1 KiB unit, for hardware that reads
 * WAVESIZE in 1 KiB units (the 960). */
static inline bool
radv_xclipse_scratch_bytes_1k(uint32_t bytes_per_wave, uint32_t *queue_bytes)
{
   const uint64_t wavesize = ((uint64_t)bytes_per_wave + 1023) / 1024;

   if (wavesize > 0x1fff)
      return false;

   *queue_bytes = (uint32_t)wavesize * 1024;
   return true;
}

/* mode: ac_xclipse_scratch_stride() (1 = covering stride, 2 = 1 KiB rounding). */
static inline bool
radv_xclipse_scratch_convert(unsigned mode, uint32_t bytes_per_wave, uint32_t *queue_bytes)
{
   return mode == 2 ? radv_xclipse_scratch_bytes_1k(bytes_per_wave, queue_bytes)
                    : radv_xclipse_scratch_bytes(bytes_per_wave, queue_bytes);
}

static inline bool
radv_xclipse_scratch_allocation_fits(uint32_t queue_bytes, uint32_t waves)
{
   return (uint64_t)queue_bytes * waves <= UINT32_MAX;
}

#endif

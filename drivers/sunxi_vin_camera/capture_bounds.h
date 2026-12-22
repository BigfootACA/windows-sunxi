/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_CAPTURE_BOUNDS_H
#define SUNXI_CAPTURE_BOUNDS_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#else
#include <stdbool.h>
#include <stdint.h>
#endif
typedef struct { uint32_t width,height,stride,bytes_per_pixel; uint32_t roi_x,roi_y,roi_width,roi_height; uint64_t offset,buffer_bytes; } CAMERA_LAYOUT;
bool CameraValidatePacked(const CAMERA_LAYOUT *layout,uint64_t *required);
/*
 * Bytes the VIN DMA may write for one streamed frame (format = SUNXI_VIN_FORMAT):
 * the luma / single plane, stride_y * height, at offset 0, and for NV12/NV21
 * the interleaved chroma plane, stride_c * ceil(height / 2), right behind it
 * (*luma_bytes is its offset). Each stride must hold a row of the format
 * (RAW10 is taken as 2 bytes per pixel until its packing is measured) and fit
 * the 16-bit stride field. Every frame buffer the driver hands the DMA (an
 * IOVA range or a contiguous buffer) is at least *total_bytes long.
 */
bool CameraStreamSpan(uint32_t format,uint32_t width,uint32_t height,uint32_t stride_y,uint32_t stride_c,
                      uint64_t *luma_bytes,uint64_t *total_bytes);
#endif

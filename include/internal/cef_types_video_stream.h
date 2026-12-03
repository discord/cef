// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.


#ifndef CEF_INCLUDE_INTERNAL_CEF_TYPES_VIDEO_STREAM_H_
#define CEF_INCLUDE_INTERNAL_CEF_TYPES_VIDEO_STREAM_H_
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "include/cef_api_hash.h"
#include "include/internal/cef_types.h"
#include "include/internal/cef_types_geometry.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CEF_API_ADDED(15601)

///
/// Pixel layout of a texture delivered to a video stream.
///
typedef enum {
  ///
  /// One plane, 8 bits per channel, B, G, R, A in memory order.
  ///
  CEF_VIDEO_STREAM_FORMAT_BGRA = 0,

  ///
  /// One plane, 8 bits per channel, R, G, B, A in memory order.
  ///
  CEF_VIDEO_STREAM_FORMAT_RGBA,

  ///
  /// YUV 4:2:0, 8 bits: a Y plane, then an interleaved UV plane.
  ///
  CEF_VIDEO_STREAM_FORMAT_NV12,

  ///
  /// YUV 4:2:0, 10 bits in the high bits of 16: a Y plane, then an
  /// interleaved UV plane.
  ///
  CEF_VIDEO_STREAM_FORMAT_P010,

  CEF_VIDEO_STREAM_FORMAT_NUM_VALUES,
} cef_video_stream_format_t;

///
/// How a frame's pixel values map to colors.
///
typedef enum {
  ///
  /// sRGB for BGRA and RGBA; BT.709 limited range for NV12; BT.2020 PQ
  /// limited range for P010.
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_DEFAULT = 0,

  ///
  /// sRGB (RGB formats only).
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_SRGB,

  ///
  /// BT.709, limited range.
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_REC709,

  ///
  /// BT.601 (SMPTE 170M), limited range.
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_REC601,

  ///
  /// BT.601, full range (JPEG, and most webcams' MJPEG).
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_JPEG,

  ///
  /// BT.2020 with the PQ (SMPTE ST 2084) transfer, limited range.
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_REC2020_PQ,

  ///
  /// BT.2020 with the HLG transfer, limited range.
  ///
  CEF_VIDEO_STREAM_COLOR_SPACE_REC2020_HLG,

  CEF_VIDEO_STREAM_COLOR_SPACE_NUM_VALUES,
} cef_video_stream_color_space_t;

///
/// Clockwise rotation to display a frame upright.
///
typedef enum {
  CEF_VIDEO_STREAM_ROTATION_0 = 0,
  CEF_VIDEO_STREAM_ROTATION_90,
  CEF_VIDEO_STREAM_ROTATION_180,
  CEF_VIDEO_STREAM_ROTATION_270,
  CEF_VIDEO_STREAM_ROTATION_NUM_VALUES,
} cef_video_stream_rotation_t;

///
/// A GPU texture delivered to a video stream. CEF imports it as a GPU shared
/// image without copying the pixels.
///
typedef struct _cef_video_stream_texture_t {
  ///
  /// Size of this structure.
  ///
  size_t size;

  ///
  /// Pixel layout of the texture.
  ///
  cef_video_stream_format_t format;

  ///
  /// Color space of the pixels.
  ///
  cef_video_stream_color_space_t color_space;

  ///
  /// Full size of the texture in pixels. Both dimensions are even for NV12
  /// and P010.
  ///
  cef_size_t coded_size;

  ///
  /// Part of the texture that holds the picture. Empty means all of it.
  ///
  cef_rect_t visible_rect;

  ///
  /// Presentation time in microseconds on a monotonic clock. Pages see it as
  /// the frame's timestamp.
  ///
  int64_t timestamp_us;

  ///
  /// Rotation to display the frame upright.
  ///
  cef_video_stream_rotation_t rotation;

#if defined(OS_WIN)
  ///
  /// NT handle of a D3D11 texture created with
  /// D3D11_RESOURCE_MISC_SHARED_NTHANDLE. CEF duplicates the handle; the
  /// caller keeps ownership of its own.
  ///
  cef_shared_texture_handle_t shared_texture_handle;
#elif defined(OS_MAC)
  ///
  /// IOSurfaceRef holding the texture. CEF retains it until the texture is
  /// released.
  ///
  cef_shared_texture_handle_t io_surface;
#elif defined(OS_LINUX)
  ///
  /// Planes of the texture, usually dmabuf file descriptors. CEF duplicates
  /// the descriptors; the caller keeps ownership of its own.
  ///
  cef_accelerated_paint_native_pixmap_plane_t
      planes[kAcceleratedPaintMaxPlanes];

  ///
  /// Number of entries in |planes|: one for BGRA and RGBA, two for NV12 and
  /// P010 (the same descriptor twice when both planes share a buffer).
  ///
  int plane_count;

  ///
  /// DRM format modifier of the buffer, or DRM_FORMAT_MOD_INVALID
  /// (0x00ffffffffffffff) when the layout is implicit.
  ///
  uint64_t modifier;
#endif
} cef_video_stream_texture_t;

///
/// An I420 frame in memory delivered to a video stream: the software
/// fallback for frames that are not on the GPU. CEF copies the planes once.
///
typedef struct _cef_video_stream_i420_frame_t {
  ///
  /// Size of this structure.
  ///
  size_t size;

  ///
  /// Y plane, |y_stride| bytes per row, |coded_size.height| rows.
  ///
  const uint8_t* y;
  int y_stride;

  ///
  /// U plane, |u_stride| bytes per row, (|coded_size.height| + 1) / 2 rows.
  ///
  const uint8_t* u;
  int u_stride;

  ///
  /// V plane, |v_stride| bytes per row, (|coded_size.height| + 1) / 2 rows.
  ///
  const uint8_t* v;
  int v_stride;

  ///
  /// Full size of the frame in pixels.
  ///
  cef_size_t coded_size;

  ///
  /// Part of the frame that holds the picture. Empty means all of it.
  ///
  cef_rect_t visible_rect;

  ///
  /// Color space of the pixels. DEFAULT means BT.709 limited range.
  ///
  cef_video_stream_color_space_t color_space;

  ///
  /// Presentation time in microseconds on a monotonic clock.
  ///
  int64_t timestamp_us;

  ///
  /// Rotation to display the frame upright.
  ///
  cef_video_stream_rotation_t rotation;
} cef_video_stream_i420_frame_t;

#endif  // CEF_API_ADDED(15601)

#ifdef __cplusplus
}
#endif

#endif  // CEF_INCLUDE_INTERNAL_CEF_TYPES_VIDEO_STREAM_H_

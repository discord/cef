// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#include "cef/libcef/common/video_stream_util.h"

#include <algorithm>

namespace video_stream {

bool IsValidStreamId(std::string_view id) {
  return !id.empty() && id.size() <= kMaxStreamIdLength &&
         std::all_of(id.begin(), id.end(),
                     [](char c) { return c > ' ' && c <= '~'; });
}

media::VideoPixelFormat ToPixelFormat(cef::mojom::VideoStreamFormat format) {
  switch (format) {
    case cef::mojom::VideoStreamFormat::kBGRA:
      return media::PIXEL_FORMAT_ARGB;
    case cef::mojom::VideoStreamFormat::kRGBA:
      return media::PIXEL_FORMAT_ABGR;
    case cef::mojom::VideoStreamFormat::kNV12:
      return media::PIXEL_FORMAT_NV12;
    case cef::mojom::VideoStreamFormat::kP010:
      return media::PIXEL_FORMAT_P010LE;
  }
  return media::PIXEL_FORMAT_UNKNOWN;
}

gfx::ColorSpace ToColorSpace(cef::mojom::VideoStreamColorSpace color_space) {
  using Space = cef::mojom::VideoStreamColorSpace;
  switch (color_space) {
    case Space::kSRGB:
      return gfx::ColorSpace::CreateSRGB();
    case Space::kRec709:
      return gfx::ColorSpace::CreateREC709();
    case Space::kRec601:
      return gfx::ColorSpace::CreateREC601();
    case Space::kJpeg:
      return gfx::ColorSpace::CreateJpeg();
    case Space::kRec2020PQ:
      return gfx::ColorSpace(gfx::ColorSpace::PrimaryID::BT2020,
                             gfx::ColorSpace::TransferID::PQ,
                             gfx::ColorSpace::MatrixID::BT2020_NCL,
                             gfx::ColorSpace::RangeID::LIMITED);
    case Space::kRec2020HLG:
      return gfx::ColorSpace(gfx::ColorSpace::PrimaryID::BT2020,
                             gfx::ColorSpace::TransferID::HLG,
                             gfx::ColorSpace::MatrixID::BT2020_NCL,
                             gfx::ColorSpace::RangeID::LIMITED);
  }
  return gfx::ColorSpace();
}

media::VideoTransformation ToTransformation(
    cef::mojom::VideoStreamRotation rotation) {
  switch (rotation) {
    case cef::mojom::VideoStreamRotation::k0:
      return media::VideoTransformation(media::VIDEO_ROTATION_0);
    case cef::mojom::VideoStreamRotation::k90:
      return media::VideoTransformation(media::VIDEO_ROTATION_90);
    case cef::mojom::VideoStreamRotation::k180:
      return media::VideoTransformation(media::VIDEO_ROTATION_180);
    case cef::mojom::VideoStreamRotation::k270:
      return media::VideoTransformation(media::VIDEO_ROTATION_270);
  }
  return media::VideoTransformation();
}

}  // namespace video_stream

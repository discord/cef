// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#ifndef CEF_LIBCEF_COMMON_VIDEO_STREAM_UTIL_H_
#define CEF_LIBCEF_COMMON_VIDEO_STREAM_UTIL_H_
#pragma once

#include <string_view>

#include "cef/libcef/common/mojom/cef.mojom.h"
#include "media/base/video_transformation.h"
#include "media/base/video_types.h"
#include "ui/gfx/color_space.h"

namespace video_stream {

// The longest stream id window.createDiscordStream() takes.
inline constexpr size_t kMaxStreamIdLength = 256;

// 1 to kMaxStreamIdLength printable ASCII characters other than space.
bool IsValidStreamId(std::string_view id);

media::VideoPixelFormat ToPixelFormat(cef::mojom::VideoStreamFormat format);
gfx::ColorSpace ToColorSpace(cef::mojom::VideoStreamColorSpace color_space);
media::VideoTransformation ToTransformation(
    cef::mojom::VideoStreamRotation rotation);

}  // namespace video_stream

#endif  // CEF_LIBCEF_COMMON_VIDEO_STREAM_UTIL_H_

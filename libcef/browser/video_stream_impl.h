// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#ifndef CEF_LIBCEF_BROWSER_VIDEO_STREAM_IMPL_H_
#define CEF_LIBCEF_BROWSER_VIDEO_STREAM_IMPL_H_
#pragma once

#include <string>

#include "cef/libcef/common/mojom/cef.mojom.h"
#include "content/public/browser/render_frame_host.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"

namespace video_stream {

// Binds |receiver| to a cef::mojom::VideoStreamProvider for the current
// document in |rfh|, for window.createDiscordStream(). Registered with each
// frame's BrowserInterfaceBroker, which is replaced when a document commits,
// so the provider serves only the document whose broker bound it, and is
// destroyed with it. A subscription is made only while the document is the
// active page in the primary main frame of a browser with video streams
// enabled, and only if the client's CefVideoStreamHandler allows it; a page
// that has one isn't kept in the back/forward cache. Must be called on the UI
// thread.
void BindProvider(
    content::RenderFrameHost* rfh,
    mojo::PendingReceiver<cef::mojom::VideoStreamProvider> receiver);

// Ends the subscriptions of the current document in |rfh| when it stops being
// the active document: when it enters the back/forward cache, or starts to
// unload after another RenderFrameHost commits in its frame. Called from
// CefBrowserContentsDelegate::RenderFrameHostStateChanged. Must be called on
// the UI thread.
void FrameHostStateChanged(content::RenderFrameHost* rfh,
                           content::RenderFrameHost::LifecycleState old_state,
                           content::RenderFrameHost::LifecycleState new_state);

// Ends the subscriptions of the documents of browser |browser_id| to
// |stream_id|, for CefVideoStreamRevoke(). Must be called on the UI thread.
void Revoke(int browser_id, const std::string& stream_id);

}  // namespace video_stream

#endif  // CEF_LIBCEF_BROWSER_VIDEO_STREAM_IMPL_H_

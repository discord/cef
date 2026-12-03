// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.
//
// ---------------------------------------------------------------------------
//
// The contents of this file must follow a specific format in order to
// support the CEF translator tool. See the translator.README.txt file in the
// tools directory for more information.
//

#ifndef CEF_INCLUDE_CEF_VIDEO_STREAM_H_
#define CEF_INCLUDE_CEF_VIDEO_STREAM_H_
#pragma once

#include "include/cef_api_hash.h"
#include "include/cef_base.h"
#include "include/cef_browser.h"
#include "include/cef_frame.h"
#include "include/internal/cef_types_video_stream.h"

#if CEF_API_ADDED(15601)

///
/// Called when nothing reads a texture passed to
/// CefVideoStreamDeliverTexture() any more, so the client may reuse or free
/// it. Every page and every GPU command that read the texture has finished.
///
/*--cef(source=client,added=15601)--*/
class CefVideoStreamReleaseCallback : public virtual CefBaseRefCounted {
 public:
  ///
  /// Called once, on the browser process UI thread.
  ///
  /*--cef()--*/
  virtual void OnReleased() = 0;
};

///
/// Implement this interface to decide which documents may open video streams.
/// The methods of this class are called on the browser process UI thread.
///
/*--cef(source=client,added=15601)--*/
class CefVideoStreamHandler : public virtual CefBaseRefCounted {
 public:
  ///
  /// Called when the main frame of a browser created with
  /// CefBrowserSettings.video_streams enabled calls
  /// window.createDiscordStream(|stream_id|). |origin| is the origin the
  /// browser process committed for the frame's document, as a URL
  /// (scheme://host[:port]/). Return true to let the document receive the
  /// stream's frames until it goes or CefVideoStreamRevoke() ends them; the
  /// default refuses, and a refused track gets no frames. Not called for an
  /// opaque origin or a prerendered or cached page. Must answer synchronously.
  ///
  /*--cef()--*/
  virtual bool OnVideoStreamSubscribe(CefRefPtr<CefBrowser> browser,
                                      CefRefPtr<CefFrame> frame,
                                      const CefString& origin,
                                      const CefString& stream_id) {
    return false;
  }
};

///
/// Delivers a GPU texture to video stream |stream_id|: every page that called
/// window.createDiscordStream(|stream_id|) gets it as the next frame of that
/// MediaStream's video track. The texture is imported as a GPU shared image
/// and reaches pages without a copy. The function exists in the main world of
/// the main frame of browsers created with CefBrowserSettings.video_streams
/// enabled, and a document gets a stream's frames only once
/// CefVideoStreamHandler::OnVideoStreamSubscribe() allows it. |stream_id| is 1
/// to 256 printable ASCII characters other than space.
///
/// The client must not write to the texture until |release| is called. A
/// frame no page is open for, or that a page drops because it is behind, is
/// released without being shown. If the GPU is unavailable the texture is
/// released without being delivered.
///
/// Returns false, without calling |release|, if an argument is invalid. May be
/// called on any browser process thread after CefInitialize.
///
/*--cef(added=15601,optional_param=release)--*/
bool CefVideoStreamDeliverTexture(
    const CefString& stream_id,
    const CefVideoStreamTexture& texture,
    CefRefPtr<CefVideoStreamReleaseCallback> release);

///
/// Delivers an I420 frame in memory to video stream |stream_id|, as
/// CefVideoStreamDeliverTexture() does a texture. This is the software
/// fallback, for frames that are not on the GPU: the planes are copied once,
/// into memory shared with each page's renderer, before this function
/// returns. Returns false if an argument is invalid. May be called on any
/// browser process thread after CefInitialize.
///
/*--cef(added=15601)--*/
bool CefVideoStreamDeliverI420Frame(const CefString& stream_id,
                                    const CefVideoStreamI420Frame& frame);

///
/// Ends the subscriptions of every document in |browser| to video stream
/// |stream_id|, which CefVideoStreamHandler::OnVideoStreamSubscribe()
/// allowed: their tracks get no more frames. A later
/// window.createDiscordStream() call asks the handler again. May be called on
/// any browser process thread after CefInitialize.
///
/*--cef(added=15601)--*/
void CefVideoStreamRevoke(CefRefPtr<CefBrowser> browser,
                          const CefString& stream_id);

#endif  // CEF_API_ADDED(15601)

#endif  // CEF_INCLUDE_CEF_VIDEO_STREAM_H_

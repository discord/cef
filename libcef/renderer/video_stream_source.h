// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#ifndef CEF_LIBCEF_RENDERER_VIDEO_STREAM_SOURCE_H_
#define CEF_LIBCEF_RENDERER_VIDEO_STREAM_SOURCE_H_
#pragma once

#include <memory>

#include "base/memory/weak_ptr.h"
#include "base/task/sequenced_task_runner.h"
#include "cef/libcef/common/mojom/cef.mojom.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "third_party/blink/public/web/modules/mediastream/media_stream_video_source.h"
#include "v8/include/v8.h"

namespace video_stream {

// The video source of a MediaStream from window.createDiscordStream(): frames
// the client delivers to the stream, arriving from the browser process.
// GPU frames are imported shared images, wrapped without a copy; I420 frames
// are read from the shared memory the browser copied them into.
class VideoStreamSource : public blink::MediaStreamVideoSource {
 public:
  VideoStreamSource(
      mojo::PendingReceiver<cef::mojom::VideoStreamClient> client,
      mojo::PendingRemote<cef::mojom::VideoStreamHost> host);

  VideoStreamSource(const VideoStreamSource&) = delete;
  VideoStreamSource& operator=(const VideoStreamSource&) = delete;

  ~VideoStreamSource() override;

  // blink::MediaStreamVideoSource methods:
  base::WeakPtr<blink::MediaStreamVideoSource> GetWeakPtr() override;

 protected:
  void StartSourceImpl(
      blink::MediaStreamVideoSourceCallbacks media_stream_callbacks) override;
  void StopSourceImpl() override;

 private:
  class Receiver;

  mojo::PendingReceiver<cef::mojom::VideoStreamClient> pending_client_;
  mojo::PendingRemote<cef::mojom::VideoStreamHost> pending_host_;
  std::unique_ptr<Receiver, base::OnTaskRunnerDeleter> receiver_;
  base::WeakPtrFactory<blink::MediaStreamVideoSource> weak_factory_{this};
};

// Installs window.createDiscordStream() in |context|, a main frame's main
// world.
void InstallCreateDiscordStream(v8::Local<v8::Context> context);

}  // namespace video_stream

#endif  // CEF_LIBCEF_RENDERER_VIDEO_STREAM_SOURCE_H_

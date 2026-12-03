// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#include "cef/libcef/renderer/video_stream_source.h"

#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/logging.h"
#include "base/memory/read_only_shared_memory_region.h"
#include "base/memory/ref_counted_delete_on_sequence.h"
#include "base/numerics/checked_math.h"
#include "base/task/bind_post_task.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "cef/libcef/common/video_stream_util.h"
#include "cef/libcef/renderer/blink_glue.h"
#include "content/public/renderer/render_frame.h"
#include "gpu/command_buffer/client/client_shared_image.h"
#include "gpu/command_buffer/client/shared_image_interface.h"
#include "gpu/command_buffer/common/sync_token.h"
#include "media/base/video_frame.h"
#include "media/video/gpu_video_accelerator_factories.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "third_party/blink/public/mojom/mediastream/media_stream.mojom-shared.h"
#include "third_party/blink/public/platform/browser_interface_broker_proxy.h"
#include "third_party/blink/public/platform/platform.h"
#include "third_party/blink/public/web/web_local_frame.h"

namespace video_stream {

namespace {

constexpr char kFunctionName[] = "createDiscordStream";

// The subscription's browser end. GPU frames hold a reference until the page
// is done with them, so it outlives the source while frames are out.
class Host : public base::RefCountedDeleteOnSequence<Host> {
 public:
  Host(scoped_refptr<base::SequencedTaskRunner> task_runner,
       scoped_refptr<gpu::SharedImageInterface> sii,
       mojo::PendingRemote<cef::mojom::VideoStreamHost> host)
      : base::RefCountedDeleteOnSequence<Host>(task_runner),
        sii_(std::move(sii)),
        host_(std::move(host)) {}

  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;

  gpu::SharedImageInterface* sii() const { return sii_.get(); }

  // Runs on the owning sequence once the page's last VideoFrame for
  // |frame_id| is gone and |release_sync_token| covers its GPU reads.
  void ReleaseFrame(uint64_t frame_id,
                    scoped_refptr<gpu::ClientSharedImage> shared_image,
                    const gpu::SyncToken& release_sync_token) {
    gpu::SyncToken token = release_sync_token;
    if (sii_ && token.HasData() && !token.verified_flush()) {
      // The browser waits on it from another GPU channel.
      sii_->VerifySyncToken(token);
    }
    if (shared_image) {
      shared_image->UpdateDestructionSyncToken(token);
      shared_image.reset();
    }
    host_->ReleaseFrame(frame_id, token);
  }

 private:
  friend class base::RefCountedDeleteOnSequence<Host>;
  friend class base::DeleteHelper<Host>;
  ~Host() = default;

  const scoped_refptr<gpu::SharedImageInterface> sii_;
  mojo::Remote<cef::mojom::VideoStreamHost> host_;
};

}  // namespace

// Receives frames on the GPU factories' media task runner (a pool sequence
// without GPU) and hands them to the track on its video task runner.
class VideoStreamSource::Receiver : public cef::mojom::VideoStreamClient {
 public:
  Receiver(media::GpuVideoAcceleratorFactories* gpu_factories,
           scoped_refptr<base::SequencedTaskRunner> video_task_runner,
           blink::VideoCaptureDeliverFrameCB deliver_frame)
      : gpu_factories_(gpu_factories),
        video_task_runner_(std::move(video_task_runner)),
        deliver_frame_(std::move(deliver_frame)) {}

  Receiver(const Receiver&) = delete;
  Receiver& operator=(const Receiver&) = delete;

  ~Receiver() override = default;

  void Bind(mojo::PendingReceiver<cef::mojom::VideoStreamClient> client,
            mojo::PendingRemote<cef::mojom::VideoStreamHost> host) {
    scoped_refptr<gpu::SharedImageInterface> sii;
    if (gpu_factories_) {
      sii = base::WrapRefCounted(gpu_factories_->SharedImageInterface());
    }
    gpu_factories_ = nullptr;
    host_ = base::MakeRefCounted<Host>(
        base::SequencedTaskRunner::GetCurrentDefault(), std::move(sii),
        std::move(host));
    receiver_.Bind(std::move(client));
  }

  // cef::mojom::VideoStreamClient methods:
  void OnFrame(cef::mojom::VideoStreamFrameInfoPtr info,
               cef::mojom::VideoStreamFrameDataPtr data) override {
    scoped_refptr<media::VideoFrame> frame =
        data->is_gpu() ? WrapGpuFrame(*info, std::move(data->get_gpu()))
                       : WrapI420Frame(*info, std::move(data->get_i420()));
    if (!frame) {
      return;
    }
    frame->set_color_space(ToColorSpace(info->color_space));
    frame->metadata().transformation = ToTransformation(info->rotation);
    video_task_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(deliver_frame_, std::move(frame), base::TimeTicks::Now()));
  }

 private:
  scoped_refptr<media::VideoFrame> WrapGpuFrame(
      const cef::mojom::VideoStreamFrameInfo& info,
      cef::mojom::VideoStreamGpuFramePtr gpu_frame) {
    gpu::SharedImageInterface* sii = host_->sii();
    scoped_refptr<gpu::ClientSharedImage> shared_image;
    if (sii) {
      shared_image = sii->ImportSharedImage(std::move(gpu_frame->shared_image));
    }
    if (!shared_image) {
      // No GPU here (software compositing, or the context is gone): the frame
      // can't be shown, so give it back.
      host_->ReleaseFrame(gpu_frame->frame_id, nullptr, gpu::SyncToken());
      return nullptr;
    }
    sii->WaitSyncToken(gpu_frame->sync_token);
    const gpu::SyncToken sync_token = sii->GenVerifiedSyncToken();

    auto release = base::BindPostTaskToCurrentDefault(
        base::BindOnce(&Host::ReleaseFrame, host_, gpu_frame->frame_id,
                       shared_image));
    scoped_refptr<media::VideoFrame> frame = media::VideoFrame::WrapSharedImage(
        ToPixelFormat(gpu_frame->format), shared_image, sync_token,
        std::move(release), info.visible_rect, info.visible_rect.size(),
        info.timestamp);
    if (!frame) {
      LOG(ERROR) << "Video stream frame can't be wrapped";
    }
    return frame;
  }

  scoped_refptr<media::VideoFrame> WrapI420Frame(
      const cef::mojom::VideoStreamFrameInfo& info,
      cef::mojom::VideoStreamI420FramePtr i420) {
    base::ReadOnlySharedMemoryMapping mapping = i420->region.Map();
    if (!mapping.IsValid()) {
      return nullptr;
    }
    base::span<const uint8_t> memory = mapping.GetMemoryAsSpan<uint8_t>();
    const size_t rows = info.coded_size.height();
    const size_t uv_rows = (rows + 1) / 2;
    auto plane = [&memory](uint64_t offset, size_t stride,
                           size_t plane_rows) -> base::span<const uint8_t> {
      size_t end;
      if (!base::CheckAdd(offset, base::CheckMul(stride, plane_rows))
               .AssignIfValid(&end) ||
          end > memory.size()) {
        return {};
      }
      return memory.subspan(static_cast<size_t>(offset), stride * plane_rows);
    };
    const auto y = plane(i420->y_offset, i420->y_stride, rows);
    const auto u = plane(i420->u_offset, i420->u_stride, uv_rows);
    const auto v = plane(i420->v_offset, i420->v_stride, uv_rows);
    if (y.empty() || u.empty() || v.empty()) {
      return nullptr;
    }
    scoped_refptr<media::VideoFrame> frame =
        media::VideoFrame::WrapExternalYuvData(
            media::PIXEL_FORMAT_I420, info.coded_size, info.visible_rect,
            info.visible_rect.size(), i420->y_stride, i420->u_stride,
            i420->v_stride, y, u, v, info.timestamp);
    if (frame) {
      frame->AddDestructionObserver(
          base::DoNothingWithBoundArgs(std::move(mapping)));
    }
    return frame;
  }

  raw_ptr<media::GpuVideoAcceleratorFactories> gpu_factories_;
  const scoped_refptr<base::SequencedTaskRunner> video_task_runner_;
  const blink::VideoCaptureDeliverFrameCB deliver_frame_;
  scoped_refptr<Host> host_;
  mojo::Receiver<cef::mojom::VideoStreamClient> receiver_{this};
};

VideoStreamSource::VideoStreamSource(
    mojo::PendingReceiver<cef::mojom::VideoStreamClient> client,
    mojo::PendingRemote<cef::mojom::VideoStreamHost> host)
    : blink::MediaStreamVideoSource(
          base::SingleThreadTaskRunner::GetCurrentDefault()),
      pending_client_(std::move(client)),
      pending_host_(std::move(host)),
      receiver_(nullptr, base::OnTaskRunnerDeleter(nullptr)) {}

VideoStreamSource::~VideoStreamSource() {
  StopSourceImpl();
}

base::WeakPtr<blink::MediaStreamVideoSource> VideoStreamSource::GetWeakPtr() {
  return weak_factory_.GetWeakPtr();
}

void VideoStreamSource::StartSourceImpl(
    blink::MediaStreamVideoSourceCallbacks media_stream_callbacks) {
  // Shared images are imported where Chromium's own hardware video frames
  // are: on the GPU factories' media task runner.
  media::GpuVideoAcceleratorFactories* gpu_factories =
      blink::Platform::Current()->GetGpuFactories();
  scoped_refptr<base::SequencedTaskRunner> task_runner =
      gpu_factories ? gpu_factories->GetTaskRunner()
                    : base::ThreadPool::CreateSequencedTaskRunner({});
  receiver_ = std::unique_ptr<Receiver, base::OnTaskRunnerDeleter>(
      new Receiver(gpu_factories, base::WrapRefCounted(video_task_runner()),
                   std::move(media_stream_callbacks.deliver_frame_cb)),
      base::OnTaskRunnerDeleter(task_runner));
  task_runner->PostTask(
      FROM_HERE,
      base::BindOnce(&Receiver::Bind, base::Unretained(receiver_.get()),
                     std::move(pending_client_), std::move(pending_host_)));
  OnStartDone(blink::mojom::MediaStreamRequestResult::OK);
}

void VideoStreamSource::StopSourceImpl() {
  receiver_.reset();
}

namespace {

void CreateDiscordStream(const v8::FunctionCallbackInfo<v8::Value>& info) {
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  auto throw_type_error = [isolate](const char* message) {
    isolate->ThrowException(v8::Exception::TypeError(
        v8::String::NewFromUtf8(isolate, message).ToLocalChecked()));
  };

  if (info.Length() < 1 || !info[0]->IsString()) {
    throw_type_error("createDiscordStream: the stream id must be a string");
    return;
  }
  const std::string stream_id =
      *v8::String::Utf8Value(isolate, info[0].As<v8::String>());
  if (!IsValidStreamId(stream_id)) {
    throw_type_error(
        "createDiscordStream: the stream id must be 1 to 256 printable ASCII "
        "characters other than space");
    return;
  }

  // Only the frame's current document may ask: a function kept from a
  // document the frame has navigated away from would otherwise reach the
  // next document's broker.
  blink::WebLocalFrame* web_frame =
      blink::WebLocalFrame::FrameForContext(context);
  content::RenderFrame* render_frame =
      web_frame && web_frame->MainWorldScriptContext() == context
          ? content::RenderFrame::FromWebFrame(web_frame)
          : nullptr;
  if (!render_frame) {
    throw_type_error("createDiscordStream: the frame is detached");
    return;
  }

  mojo::PendingRemote<cef::mojom::VideoStreamClient> client;
  auto client_receiver = client.InitWithNewPipeAndPassReceiver();
  mojo::PendingRemote<cef::mojom::VideoStreamHost> host;
  auto host_receiver = host.InitWithNewPipeAndPassReceiver();
  // Through the document's own broker, which the frame replaces when another
  // document commits: the browser serves the request for this document only,
  // and drops it if this document is gone by then. A prerendered page's
  // request waits for its activation. The provider pipe can close at once:
  // Open() is delivered first.
  mojo::Remote<cef::mojom::VideoStreamProvider> provider;
  render_frame->GetBrowserInterfaceBroker().GetInterface(
      provider.BindNewPipeAndPassReceiver());
  provider->Open(stream_id, std::move(client), std::move(host_receiver));

  v8::Local<v8::Value> stream = blink_glue::CreateVideoMediaStream(
      context, std::make_unique<VideoStreamSource>(std::move(client_receiver),
                                                   std::move(host)));
  if (stream.IsEmpty()) {
    throw_type_error("createDiscordStream: the document is gone");
    return;
  }
  info.GetReturnValue().Set(stream);
}

}  // namespace

void InstallCreateDiscordStream(v8::Local<v8::Context> context) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  v8::HandleScope handle_scope(isolate);
  v8::Context::Scope context_scope(context);
  v8::Local<v8::Function> function;
  if (!v8::Function::New(context, &CreateDiscordStream, v8::Local<v8::Value>(),
                         /*length=*/1, v8::ConstructorBehavior::kThrow)
           .ToLocal(&function)) {
    return;
  }
  v8::Local<v8::String> name =
      v8::String::NewFromUtf8Literal(isolate, kFunctionName);
  function->SetName(name);
  // Read-only and non-configurable, as Electron's install() makes it, so a
  // page script can't replace it.
  if (context->Global()
          ->DefineOwnProperty(context, name, function,
                              static_cast<v8::PropertyAttribute>(
                                  v8::ReadOnly | v8::DontDelete))
          .IsNothing()) {
    LOG(ERROR) << "window." << kFunctionName << " can't be installed";
  }
}

}  // namespace video_stream

// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#include "cef/libcef/browser/video_stream_impl.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "base/barrier_closure.h"
#include "base/compiler_specific.h"
#include "base/containers/flat_map.h"
#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/logging.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/read_only_shared_memory_region.h"
#include "base/memory/ref_counted.h"
#include "base/memory/weak_ptr.h"
#include "base/no_destructor.h"
#include "base/numerics/safe_conversions.h"
#include "base/synchronization/lock.h"
#include "base/time/time.h"
#include "build/build_config.h"
#include "cef/include/cef_client.h"
#include "cef/include/cef_video_stream.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/browser_info.h"
#include "cef/libcef/browser/browser_info_manager.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/video_stream_util.h"
#include "components/viz/common/gpu/raster_context_provider.h"
#include "content/public/browser/back_forward_cache.h"
#include "content/public/browser/context_factory.h"
#include "content/public/browser/document_service.h"
#include "content/public/browser/document_user_data.h"
#include "content/public/browser/render_frame_host.h"
#include "gpu/command_buffer/client/client_shared_image.h"
#include "gpu/command_buffer/client/context_support.h"
#include "gpu/command_buffer/client/shared_image_interface.h"
#include "gpu/command_buffer/common/shared_image_usage.h"
#include "gpu/command_buffer/common/sync_token.h"
#include "media/base/format_utils.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "ui/compositor/compositor.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/gpu_memory_buffer_handle.h"
#include "url/origin.h"

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include "base/win/scoped_handle.h"
#elif BUILDFLAG(IS_MAC)
#include "ui/gfx/mac/io_surface.h"
#elif BUILDFLAG(IS_LINUX)
#include <unistd.h>

#include "base/files/scoped_file.h"
#include "base/posix/eintr_wrapper.h"
#include "ui/gfx/native_pixmap_handle.h"
#endif

namespace video_stream {

namespace {

using cef::mojom::VideoStreamColorSpace;
using cef::mojom::VideoStreamFormat;
using cef::mojom::VideoStreamRotation;

constexpr int kMaxDimension = 16384;

// GPU frames one page may hold at once. Past it the page misses frames until
// it releases one, so a page that stalls can't keep every texture the client
// has from being released.
constexpr size_t kMaxGpuFramesPerPage = 4;

class Subscriber;
class SubscriberDocument;

// Subscribers by stream id. UI thread only.
using SubscriberMap =
    std::map<std::string, std::vector<std::unique_ptr<Subscriber>>>;
SubscriberMap& Subscribers() {
  static base::NoDestructor<SubscriberMap> subscribers;
  return *subscribers;
}

// Ids with at least one subscriber, readable on any thread so a frame no page
// wants costs no copy or import.
base::Lock& OpenIdsLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}
std::set<std::string, std::less<>>& OpenIds() {
  static base::NoDestructor<std::set<std::string, std::less<>>> ids;
  return *ids;
}

bool HasSubscribers(std::string_view stream_id) {
  base::AutoLock lock(OpenIdsLock());
  return OpenIds().find(stream_id) != OpenIds().end();
}

void SetOpen(const std::string& stream_id, bool open) {
  base::AutoLock lock(OpenIdsLock());
  if (open) {
    OpenIds().insert(stream_id);
  } else {
    OpenIds().erase(stream_id);
  }
}

// A delivered texture imported as a shared image. Each page it was sent to
// holds a reference until the page releases the frame. When the last
// reference goes, the client's release callback runs once every GPU read the
// pages made has finished.
class Texture : public base::RefCounted<Texture> {
 public:
  Texture(scoped_refptr<viz::RasterContextProvider> provider,
          scoped_refptr<gpu::ClientSharedImage> shared_image,
          CefRefPtr<CefVideoStreamReleaseCallback> release)
      : provider_(std::move(provider)),
        shared_image_(std::move(shared_image)),
        release_(std::move(release)) {}

  Texture(const Texture&) = delete;
  Texture& operator=(const Texture&) = delete;

  gpu::ClientSharedImage* shared_image() const { return shared_image_.get(); }

  void AddReleaseToken(const gpu::SyncToken& token) {
    if (token.HasData()) {
      release_tokens_.push_back(token);
    }
  }

 private:
  friend class base::RefCounted<Texture>;

  ~Texture() {
    CEF_REQUIRE_UIT();
    base::OnceClosure done = base::BindOnce(
        [](scoped_refptr<gpu::ClientSharedImage> shared_image,
           CefRefPtr<CefVideoStreamReleaseCallback> release) {
          shared_image.reset();
          if (release) {
            release->OnReleased();
          }
        },
        std::move(shared_image_), std::move(release_));
    gpu::ContextSupport* support =
        provider_ ? provider_->ContextSupport() : nullptr;
    if (!support || release_tokens_.empty()) {
      std::move(done).Run();
      return;
    }
    base::RepeatingClosure barrier =
        base::BarrierClosure(release_tokens_.size(), std::move(done));
    for (const auto& token : release_tokens_) {
      support->SignalSyncToken(token, barrier);
    }
  }

  scoped_refptr<viz::RasterContextProvider> provider_;
  scoped_refptr<gpu::ClientSharedImage> shared_image_;
  CefRefPtr<CefVideoStreamReleaseCallback> release_;
  std::vector<gpu::SyncToken> release_tokens_;
};

void RemoveSubscriber(Subscriber* subscriber);

// One page's subscription to a stream.
class Subscriber : public cef::mojom::VideoStreamHost {
 public:
  Subscriber(int browser_id,
             const SubscriberDocument* document,
             std::string stream_id,
             mojo::PendingRemote<cef::mojom::VideoStreamClient> client,
             mojo::PendingReceiver<cef::mojom::VideoStreamHost> host)
      : browser_id_(browser_id),
        document_(document),
        stream_id_(std::move(stream_id)),
        client_(std::move(client)),
        receiver_(this, std::move(host)) {
    client_.set_disconnect_handler(
        base::BindOnce(&RemoveSubscriber, base::Unretained(this)));
    receiver_.set_disconnect_handler(
        base::BindOnce(&RemoveSubscriber, base::Unretained(this)));
  }

  Subscriber(const Subscriber&) = delete;
  Subscriber& operator=(const Subscriber&) = delete;

  int browser_id() const { return browser_id_; }
  const SubscriberDocument* document() const { return document_; }
  const std::string& stream_id() const { return stream_id_; }

  void SendGpuFrame(const scoped_refptr<Texture>& texture,
                    VideoStreamFormat format,
                    const gpu::SyncToken& sync_token,
                    const cef::mojom::VideoStreamFrameInfo& info) {
    if (frames_.size() >= kMaxGpuFramesPerPage) {
      return;
    }
    const uint64_t frame_id = ++next_frame_id_;
    frames_.emplace(frame_id, texture);
    client_->OnFrame(
        info.Clone(),
        cef::mojom::VideoStreamFrameData::NewGpu(
            cef::mojom::VideoStreamGpuFrame::New(
                frame_id, format, texture->shared_image()->Export(),
                sync_token)));
  }

  void SendI420Frame(const base::ReadOnlySharedMemoryRegion& region,
                     const cef::mojom::VideoStreamI420Frame& layout,
                     const cef::mojom::VideoStreamFrameInfo& info) {
    base::ReadOnlySharedMemoryRegion duplicate = region.Duplicate();
    if (!duplicate.IsValid()) {
      return;
    }
    auto frame = cef::mojom::VideoStreamI420Frame::New(
        std::move(duplicate), layout.y_offset, layout.u_offset,
        layout.v_offset, layout.y_stride, layout.u_stride, layout.v_stride);
    client_->OnFrame(info.Clone(), cef::mojom::VideoStreamFrameData::NewI420(
                                       std::move(frame)));
  }

  // cef::mojom::VideoStreamHost methods:
  void ReleaseFrame(uint64_t frame_id,
                    const gpu::SyncToken& release_sync_token) override {
    auto it = frames_.find(frame_id);
    if (it == frames_.end()) {
      auto bad_message = receiver_.GetBadMessageCallback();
      RemoveSubscriber(this);
      std::move(bad_message).Run("unknown video stream frame");
      return;
    }
    it->second->AddReleaseToken(release_sync_token);
    frames_.erase(it);
  }

 private:
  const int browser_id_;
  // The document this subscription belongs to. Only compared, never followed:
  // a removed subscriber outlives the document until its deferred destruction.
  const raw_ptr<const SubscriberDocument, DisableDanglingPtrDetection>
      document_;
  const std::string stream_id_;
  mojo::Remote<cef::mojom::VideoStreamClient> client_;
  mojo::Receiver<cef::mojom::VideoStreamHost> receiver_;
  uint64_t next_frame_id_ = 0;
  base::flat_map<uint64_t, scoped_refptr<Texture>> frames_;
};

// Removes the subscribers of the stream at |it| that |remove| matches, and
// the stream once it has none. Returns the next stream. The subscribers are
// destroyed in a task of their own: that can release textures, which runs
// client code, and this may be inside a document's or frame's teardown.
template <typename Predicate>
SubscriberMap::iterator RemoveSubscribersIf(SubscriberMap::iterator it,
                                            Predicate remove) {
  auto& list = it->second;
  auto kept =
      std::stable_partition(list.begin(), list.end(),
                            [&remove](const std::unique_ptr<Subscriber>& s) {
                              return !remove(s.get());
                            });
  if (kept != list.end()) {
    std::vector<std::unique_ptr<Subscriber>> removed(
        std::make_move_iterator(kept), std::make_move_iterator(list.end()));
    list.erase(kept, list.end());
    CEF_POST_TASK(CEF_UIT, base::DoNothingWithBoundArgs(std::move(removed)));
  }
  if (!list.empty()) {
    return std::next(it);
  }
  SetOpen(it->first, false);
  return Subscribers().erase(it);
}

void RemoveSubscriber(Subscriber* subscriber) {
  CEF_REQUIRE_UIT();
  auto it = Subscribers().find(subscriber->stream_id());
  if (it != Subscribers().end()) {
    RemoveSubscribersIf(
        it, [subscriber](const Subscriber* s) { return s == subscriber; });
  }
}

void RemoveSubscribersOf(const SubscriberDocument* document) {
  CEF_REQUIRE_UIT();
  for (auto it = Subscribers().begin(); it != Subscribers().end();) {
    it = RemoveSubscribersIf(it, [document](const Subscriber* s) {
      return s->document() == document;
    });
  }
}

// Ends a document's subscriptions when the document goes: when its frame
// commits a cross-document navigation, even one that keeps the
// RenderFrameHost, and when the frame is deleted. FrameHostStateChanged() ends
// them sooner, when the document stops being active. A renderer can't keep a
// stream across documents, nor across origins.
class SubscriberDocument
    : public content::DocumentUserData<SubscriberDocument> {
 public:
  ~SubscriberDocument() override { RemoveSubscribersOf(this); }

 private:
  explicit SubscriberDocument(content::RenderFrameHost* rfh)
      : DocumentUserData(rfh) {}

  friend DocumentUserData;
  DOCUMENT_USER_DATA_KEY_DECL();
};

DOCUMENT_USER_DATA_KEY_IMPL(SubscriberDocument);

const std::vector<std::unique_ptr<Subscriber>>* SubscribersOf(
    const std::string& stream_id) {
  auto it = Subscribers().find(stream_id);
  return it == Subscribers().end() || it->second.empty() ? nullptr
                                                         : &it->second;
}

gpu::SharedImageUsageSet TextureUsage() {
  gpu::SharedImageUsageSet usage = gpu::SHARED_IMAGE_USAGE_GLES2_READ |
                                   gpu::SHARED_IMAGE_USAGE_RASTER_READ |
                                   gpu::SHARED_IMAGE_USAGE_DISPLAY_READ;
#if BUILDFLAG(IS_MAC) || BUILDFLAG(IS_WIN)
  // IOSurfaces and DXGI textures can be promoted to overlays and imported
  // into WebGPU without a copy, as Chromium's own camera frames are.
  usage |= gpu::SHARED_IMAGE_USAGE_SCANOUT | gpu::SHARED_IMAGE_USAGE_WEBGPU_READ;
#endif
  return usage;
}

void DeliverTextureOnUIThread(
    const std::string& stream_id,
    gfx::GpuMemoryBufferHandle handle,
    VideoStreamFormat format,
    cef::mojom::VideoStreamFrameInfoPtr info,
    CefRefPtr<CefVideoStreamReleaseCallback> release) {
  CEF_REQUIRE_UIT();
  auto release_now = [&release] {
    if (release) {
      release->OnReleased();
    }
  };

  // The handle is empty if no page had the stream open at delivery.
  const auto* subscribers = SubscribersOf(stream_id);
  if (!subscribers || handle.is_null()) {
    release_now();
    return;
  }

  ui::ContextFactory* factory = content::GetContextFactory();
  scoped_refptr<viz::RasterContextProvider> provider =
      factory ? factory->SharedMainThreadRasterContextProvider() : nullptr;
  gpu::SharedImageInterface* sii =
      provider ? provider->SharedImageInterface() : nullptr;
  if (!sii) {
    LOG(WARNING) << "Video stream texture dropped: GPU compositing is off";
    release_now();
    return;
  }

  const auto si_format =
      media::VideoPixelFormatToSharedImageFormat(ToPixelFormat(format));
  CHECK(si_format.has_value());
  scoped_refptr<gpu::ClientSharedImage> shared_image = sii->CreateSharedImage(
      {*si_format, info->coded_size, ToColorSpace(info->color_space),
       TextureUsage(), "CefVideoStream"},
      std::move(handle));
  if (!shared_image) {
    LOG(ERROR) << "Video stream texture dropped: the GPU can't import a "
               << info->coded_size.ToString() << " texture in this format";
    release_now();
    return;
  }
  const gpu::SyncToken sync_token = sii->GenVerifiedSyncToken();

  auto texture = base::MakeRefCounted<Texture>(
      std::move(provider), std::move(shared_image), std::move(release));
  for (const auto& subscriber : *subscribers) {
    subscriber->SendGpuFrame(texture, format, sync_token, *info);
  }
}

void DeliverI420OnUIThread(const std::string& stream_id,
                           base::ReadOnlySharedMemoryRegion region,
                           cef::mojom::VideoStreamI420FramePtr layout,
                           cef::mojom::VideoStreamFrameInfoPtr info) {
  CEF_REQUIRE_UIT();
  if (const auto* subscribers = SubscribersOf(stream_id)) {
    for (const auto& subscriber : *subscribers) {
      subscriber->SendI420Frame(region, *layout, *info);
    }
  }
}

bool IsYuv(VideoStreamFormat format) {
  return format == VideoStreamFormat::kNV12 ||
         format == VideoStreamFormat::kP010;
}

// Validates the size, visible rectangle, rotation and color space every frame
// has, and resolves them for the renderer. |format| is null for I420.
cef::mojom::VideoStreamFrameInfoPtr ToFrameInfo(
    const cef_size_t& coded_size,
    const cef_rect_t& visible_rect,
    cef_video_stream_color_space_t color_space,
    int64_t timestamp_us,
    cef_video_stream_rotation_t rotation,
    const VideoStreamFormat* format) {
  const gfx::Size size(coded_size.width, coded_size.height);
  if (size.width() < 1 || size.height() < 1 || size.width() > kMaxDimension ||
      size.height() > kMaxDimension) {
    return nullptr;
  }
  const bool yuv = !format || IsYuv(*format);
  if (format && yuv && (size.width() % 2 || size.height() % 2)) {
    return nullptr;
  }
  gfx::Rect visible(visible_rect.x, visible_rect.y, visible_rect.width,
                    visible_rect.height);
  if (visible.IsEmpty()) {
    visible = gfx::Rect(size);
  } else if (!gfx::Rect(size).Contains(visible)) {
    return nullptr;
  }
  if (rotation < CEF_VIDEO_STREAM_ROTATION_0 ||
      rotation >= CEF_VIDEO_STREAM_ROTATION_NUM_VALUES) {
    return nullptr;
  }

  VideoStreamColorSpace space;
  switch (color_space) {
    case CEF_VIDEO_STREAM_COLOR_SPACE_DEFAULT:
      space = !yuv ? VideoStreamColorSpace::kSRGB
              : format && *format == VideoStreamFormat::kP010
                  ? VideoStreamColorSpace::kRec2020PQ
                  : VideoStreamColorSpace::kRec709;
      break;
    case CEF_VIDEO_STREAM_COLOR_SPACE_SRGB:
      if (yuv) {
        return nullptr;
      }
      space = VideoStreamColorSpace::kSRGB;
      break;
    case CEF_VIDEO_STREAM_COLOR_SPACE_REC709:
      space = VideoStreamColorSpace::kRec709;
      break;
    case CEF_VIDEO_STREAM_COLOR_SPACE_REC601:
      space = VideoStreamColorSpace::kRec601;
      break;
    case CEF_VIDEO_STREAM_COLOR_SPACE_JPEG:
      space = VideoStreamColorSpace::kJpeg;
      break;
    case CEF_VIDEO_STREAM_COLOR_SPACE_REC2020_PQ:
      space = VideoStreamColorSpace::kRec2020PQ;
      break;
    case CEF_VIDEO_STREAM_COLOR_SPACE_REC2020_HLG:
      space = VideoStreamColorSpace::kRec2020HLG;
      break;
    default:
      return nullptr;
  }

  return cef::mojom::VideoStreamFrameInfo::New(
      size, visible, base::Microseconds(timestamp_us),
      static_cast<VideoStreamRotation>(rotation), space);
}

// Takes the client's texture handle (duplicated, or retained), so the client
// may close its own once delivery returns.
bool TakeHandle(const CefVideoStreamTexture& texture,
                VideoStreamFormat format,
                gfx::GpuMemoryBufferHandle* handle) {
#if BUILDFLAG(IS_WIN)
  if (!texture.shared_texture_handle) {
    return false;
  }
  HANDLE duplicate = nullptr;
  if (!::DuplicateHandle(::GetCurrentProcess(), texture.shared_texture_handle,
                         ::GetCurrentProcess(), &duplicate, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
    PLOG(ERROR) << "Video stream texture handle can't be duplicated";
    return false;
  }
  *handle = gfx::GpuMemoryBufferHandle(
      gfx::DXGIHandle(base::win::ScopedHandle(duplicate)));
  return true;
#elif BUILDFLAG(IS_MAC)
  if (!texture.io_surface) {
    return false;
  }
  *handle = gfx::GpuMemoryBufferHandle(
      gfx::ScopedIOSurface(static_cast<IOSurfaceRef>(texture.io_surface),
                           base::scoped_policy::RETAIN));
  return true;
#elif BUILDFLAG(IS_LINUX)
  const int planes = IsYuv(format) ? 2 : 1;
  if (texture.plane_count != planes) {
    return false;
  }
  gfx::NativePixmapHandle pixmap;
  pixmap.modifier = texture.modifier;
  for (int i = 0; i < planes; ++i) {
    const auto& plane = texture.planes[i];
    if (plane.fd < 0 || plane.stride == 0 || plane.size == 0) {
      return false;
    }
    base::ScopedFD fd(HANDLE_EINTR(dup(plane.fd)));
    if (!fd.is_valid()) {
      PLOG(ERROR) << "Video stream texture plane can't be duplicated";
      return false;
    }
    pixmap.planes.emplace_back(plane.stride, plane.offset, plane.size,
                               std::move(fd));
  }
  *handle = gfx::GpuMemoryBufferHandle(std::move(pixmap));
  return true;
#else
  return false;
#endif
}

// A page with a stream isn't cached: its frozen renderer would hold frames
// it never releases, and keep the stream when restored.
constexpr content::BackForwardCache::DisabledReasonType
    kBackForwardCacheReason = 0xD15C;

// Whether the client's handler lets the document in |rfh|, at |origin|, open
// |stream_id|.
bool MaySubscribe(content::RenderFrameHost* rfh,
                  CefBrowserHostBase* browser,
                  const url::Origin& origin,
                  const std::string& stream_id) {
  if (!rfh->IsInPrimaryMainFrame() || origin.opaque()) {
    return false;
  }
  auto frame = browser->GetFrameForHost(rfh);
  auto client = browser->GetClient();
  if (!frame || !client) {
    return false;
  }
  auto handler = client->GetVideoStreamHandler();
  return handler && handler->OnVideoStreamSubscribe(
                        browser, frame, origin.GetURL().spec(), stream_id);
}

// window.createDiscordStream()'s way in, one per document. It is bound
// through the document's BrowserInterfaceBroker and destroyed with the
// document, so a request reaches the browser only while the document that
// made it is the frame's current one, and render_frame_host() and origin()
// are always that document's. A request the old document makes just before a
// navigation commits is dropped with the old broker or this provider, and one
// the new document makes is served only after its commit.
class Provider
    : public content::DocumentService<cef::mojom::VideoStreamProvider> {
 public:
  Provider(content::RenderFrameHost& rfh,
           mojo::PendingReceiver<cef::mojom::VideoStreamProvider> receiver)
      : DocumentService(rfh, std::move(receiver)) {}

  Provider(const Provider&) = delete;
  Provider& operator=(const Provider&) = delete;

  // cef::mojom::VideoStreamProvider methods:
  void Open(const std::string& stream_id,
            mojo::PendingRemote<cef::mojom::VideoStreamClient> client,
            mojo::PendingReceiver<cef::mojom::VideoStreamHost> host) override {
    CEF_REQUIRE_UIT();
    content::RenderFrameHost* rfh = &render_frame_host();
    auto browser_info = CefBrowserInfoManager::GetInstance()->GetBrowserInfo(
        rfh->GetGlobalFrameToken());
    if (!browser_info) {
      // The browser is going away.
      return;
    }
    // The renderer installs window.createDiscordStream() only where this
    // holds, so a request from anywhere else is a compromised renderer.
    if (rfh->GetParentOrOuterDocument() ||
        !browser_info->config().video_streams || !IsValidStreamId(stream_id)) {
      ReportBadMessageAndDeleteThis("video stream not allowed");
      return;
    }
    auto browser = browser_info->browser();
    if (!browser) {
      return;
    }
    // A page that isn't the primary one, prerendered (whose binding waits for
    // its activation) or cached, is refused here.
    const url::Origin committed_origin = origin();
    base::WeakPtr<Provider> self = weak_factory_.GetWeakPtr();
    if (!MaySubscribe(rfh, browser.get(), committed_origin, stream_id)) {
      return;
    }
    // The handler may have closed the browser or navigated the frame. While
    // |this| lives its document is the frame's current one, so the origin is
    // still the one the handler allowed.
    if (!self || !rfh->IsInPrimaryMainFrame()) {
      return;
    }
    content::BackForwardCache::DisableForRenderFrameHost(
        rfh, content::BackForwardCache::DisabledReason(
                 content::BackForwardCache::DisabledSource::kEmbedder,
                 kBackForwardCacheReason, "The page has a video stream.", "",
                 "VideoStream"));
    const SubscriberDocument* document =
        SubscriberDocument::GetOrCreateForCurrentDocument(rfh);
    Subscribers()[stream_id].push_back(std::make_unique<Subscriber>(
        browser->GetIdentifier(), document, stream_id, std::move(client),
        std::move(host)));
    SetOpen(stream_id, true);
  }

 private:
  base::WeakPtrFactory<Provider> weak_factory_{this};
};

}  // namespace

void BindProvider(
    content::RenderFrameHost* rfh,
    mojo::PendingReceiver<cef::mojom::VideoStreamProvider> receiver) {
  CEF_REQUIRE_UIT();
  // Owns itself: deleted when the pipe closes or the document goes.
  new Provider(*rfh, std::move(receiver));
}

void FrameHostStateChanged(content::RenderFrameHost* rfh,
                           content::RenderFrameHost::LifecycleState old_state,
                           content::RenderFrameHost::LifecycleState new_state) {
  CEF_REQUIRE_UIT();
  // A subscribed page is never cached, but it still runs its unload handlers
  // after another RenderFrameHost commits in its frame, until it is deleted.
  if (old_state != content::RenderFrameHost::LifecycleState::kActive ||
      new_state == content::RenderFrameHost::LifecycleState::kActive) {
    return;
  }
  if (const auto* document = SubscriberDocument::GetForCurrentDocument(rfh)) {
    RemoveSubscribersOf(document);
  }
}

void Revoke(int browser_id, const std::string& stream_id) {
  CEF_REQUIRE_UIT();
  auto it = Subscribers().find(stream_id);
  if (it != Subscribers().end()) {
    RemoveSubscribersIf(it, [browser_id](const Subscriber* s) {
      return s->browser_id() == browser_id;
    });
  }
}

}  // namespace video_stream

void CefVideoStreamRevoke(CefRefPtr<CefBrowser> browser,
                          const CefString& stream_id) {
  if (!CONTEXT_STATE_VALID() || !browser) {
    return;
  }
  CEF_POST_TASK(CEF_UIT,
                base::BindOnce(&video_stream::Revoke, browser->GetIdentifier(),
                               stream_id.ToString()));
}

bool CefVideoStreamDeliverTexture(
    const CefString& stream_id,
    const CefVideoStreamTexture& texture,
    CefRefPtr<CefVideoStreamReleaseCallback> release) {
  if (!CONTEXT_STATE_VALID()) {
    DCHECK(false) << "context not valid";
    return false;
  }
  const std::string id = stream_id.ToString();
  if (!video_stream::IsValidStreamId(id)) {
    return false;
  }
  if (texture.format < CEF_VIDEO_STREAM_FORMAT_BGRA ||
      texture.format >= CEF_VIDEO_STREAM_FORMAT_NUM_VALUES) {
    return false;
  }
  const auto format = static_cast<cef::mojom::VideoStreamFormat>(texture.format);
  auto info = video_stream::ToFrameInfo(
      texture.coded_size, texture.visible_rect, texture.color_space,
      texture.timestamp_us, texture.rotation, &format);
  if (!info) {
    return false;
  }

  gfx::GpuMemoryBufferHandle handle;
  const bool wanted = video_stream::HasSubscribers(id);
  if (wanted && !video_stream::TakeHandle(texture, format, &handle)) {
    return false;
  }

  // Always posted, even from the UI thread, so |release| never runs before
  // this returns.
  CEF_POST_TASK(CEF_UIT, base::BindOnce(&video_stream::DeliverTextureOnUIThread,
                                        id, std::move(handle), format,
                                        std::move(info), release));
  return true;
}

bool CefVideoStreamDeliverI420Frame(const CefString& stream_id,
                                    const CefVideoStreamI420Frame& frame) {
  if (!CONTEXT_STATE_VALID()) {
    DCHECK(false) << "context not valid";
    return false;
  }
  const std::string id = stream_id.ToString();
  if (!video_stream::IsValidStreamId(id)) {
    return false;
  }
  auto info = video_stream::ToFrameInfo(frame.coded_size, frame.visible_rect,
                                        frame.color_space, frame.timestamp_us,
                                        frame.rotation, nullptr);
  if (!info) {
    return false;
  }
  const size_t width = info->coded_size.width();
  const size_t height = info->coded_size.height();
  const size_t uv_width = (width + 1) / 2;
  const size_t uv_height = (height + 1) / 2;
  if (!frame.y || !frame.u || !frame.v || frame.y_stride < 0 ||
      frame.u_stride < 0 || frame.v_stride < 0 ||
      static_cast<size_t>(frame.y_stride) < width ||
      static_cast<size_t>(frame.u_stride) < uv_width ||
      static_cast<size_t>(frame.v_stride) < uv_width) {
    return false;
  }
  if (!video_stream::HasSubscribers(id)) {
    return true;
  }

  // Planes are packed without row padding.
  const size_t y_size = width * height;
  const size_t uv_size = uv_width * uv_height;
  base::MappedReadOnlyRegion mapped =
      base::ReadOnlySharedMemoryRegion::Create(y_size + 2 * uv_size);
  if (!mapped.IsValid()) {
    LOG(ERROR) << "Video stream frame dropped: no shared memory";
    return true;
  }
  base::span<uint8_t> dest = mapped.mapping.GetMemoryAsSpan<uint8_t>();
  auto copy_plane = [&dest](size_t offset, const uint8_t* src,
                            size_t src_stride, size_t row, size_t rows) {
    for (size_t r = 0; r < rows; ++r) {
      // SAFETY: the client vouches that each plane holds |rows| rows of
      // |src_stride| bytes, and |row| <= |src_stride| was checked.
      dest.subspan(offset + r * row, row)
          .copy_from(UNSAFE_BUFFERS(base::span(src + r * src_stride, row)));
    }
  };
  copy_plane(0, frame.y, frame.y_stride, width, height);
  copy_plane(y_size, frame.u, frame.u_stride, uv_width, uv_height);
  copy_plane(y_size + uv_size, frame.v, frame.v_stride, uv_width, uv_height);

  auto layout = cef::mojom::VideoStreamI420Frame::New(
      base::ReadOnlySharedMemoryRegion(), /*y_offset=*/0, y_size,
      y_size + uv_size, base::checked_cast<uint32_t>(width),
      base::checked_cast<uint32_t>(uv_width),
      base::checked_cast<uint32_t>(uv_width));
  CEF_POST_TASK(CEF_UIT,
                base::BindOnce(&video_stream::DeliverI420OnUIThread, id,
                               std::move(mapped.region), std::move(layout),
                               std::move(info)));
  return true;
}

// Copyright (c) 2026 Discord Inc. All rights reserved. Use of this source code
// is governed by a BSD-style license that can be found in the LICENSE file.

#include <algorithm>
#include <string>
#include <vector>

#include "include/base/cef_callback.h"
#include "include/cef_video_stream.h"
#include "include/wrapper/cef_closure_task.h"
#include "tests/ceftests/routing_test_handler.h"
#include "tests/ceftests/test_util.h"
#include "tests/ceftests/thread_helper.h"
#include "tests/gtest/include/gtest/gtest.h"

// CefVideoStreamHandler and CefBrowserSettings.video_streams are added at
// 15601; see ax_viewport_collapse_unittest.cc for why the whole file is
// guarded.
#if CEF_API_ADDED(15601)

namespace {

constexpr char kOrigin[] = "https://tests-video-stream/";
constexpr char kOneUrl[] = "https://tests-video-stream/one.html";
constexpr char kTwoUrl[] = "https://tests-video-stream/two.html";
constexpr char kOtherSiteUrl[] = "https://tests-video-stream-other/three.html";

constexpr char kStreamOne[] = "stream-one";
constexpr char kStreamTwo[] = "stream-two";

constexpr int kFrameIntervalMs = 20;

// Opens |stream_id| and sends |message| with window.testQuery() once the
// track has its first frame.
std::string OpenStreamScript(const std::string& stream_id,
                             const std::string& message) {
  return "const track = createDiscordStream('" + stream_id +
         "').getVideoTracks()[0];"
         "new MediaStreamTrackProcessor({track}).readable.getReader().read()"
         "    .then((r) => { r.value.close();"
         "                   window.testQuery({request: '" +
         message + "'}); });";
}

std::string Page(const std::string& script) {
  return "<html><body><script>" + script + "</script></body></html>";
}

// Delivers a small I420 frame to |stream_id|.
void DeliverFrame(const std::string& stream_id) {
  static const std::vector<uint8_t> y(16 * 16, 0x80);
  static const std::vector<uint8_t> uv(8 * 8, 0x80);
  CefVideoStreamI420Frame frame;
  frame.y = y.data();
  frame.y_stride = 16;
  frame.u = uv.data();
  frame.u_stride = 8;
  frame.v = uv.data();
  frame.v_stride = 8;
  frame.coded_size = {16, 16};
  frame.color_space = CEF_VIDEO_STREAM_COLOR_SPACE_DEFAULT;
  frame.timestamp_us = 0;
  frame.rotation = CEF_VIDEO_STREAM_ROTATION_0;
  EXPECT_TRUE(CefVideoStreamDeliverI420Frame(stream_id, frame));
}

// Records the handler's calls and delivers frames to the tests' streams for
// as long as the test runs.
class VideoStreamTestHandler : public RoutingTestHandler,
                               public CefVideoStreamHandler {
 public:
  struct Subscription {
    std::string url;
    std::string origin;
    std::string stream_id;
  };

  CefRefPtr<CefVideoStreamHandler> GetVideoStreamHandler() override {
    return this;
  }

  bool OnVideoStreamSubscribe(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefFrame> frame,
                              const CefString& origin,
                              const CefString& stream_id) override {
    EXPECT_UI_THREAD();
    EXPECT_TRUE(frame->IsMain());
    subscriptions_.push_back(
        {frame->GetURL(), origin.ToString(), stream_id.ToString()});
    return true;
  }

  void DestroyTest() override {
    destroyed_ = true;
    RoutingTestHandler::DestroyTest();
  }

 protected:
  void CreateVideoStreamBrowser(const std::string& url) {
    CefBrowserSettings settings;
    settings.video_streams = STATE_ENABLED;
    CreateBrowserWithSettings(url, settings);
    SetTestTimeout();
    DeliverFrames();
  }

  const std::vector<Subscription>& subscriptions() const {
    return subscriptions_;
  }

 private:
  void DeliverFrames() {
    if (destroyed_) {
      return;
    }
    DeliverFrame(kStreamOne);
    DeliverFrame(kStreamTwo);
    CefPostDelayedTask(
        TID_UI, base::BindOnce(&VideoStreamTestHandler::DeliverFrames, this),
        kFrameIntervalMs);
  }

  std::vector<Subscription> subscriptions_;
  bool destroyed_ = false;

  IMPLEMENT_REFCOUNTING(VideoStreamTestHandler);
};

// A same-origin navigation: the old document asks for a stream and navigates
// in the same task, so its request races the next document's commit. The
// request must be decided for the document that made it, never granted to
// the next one, and the next document's own request, made right after its
// commit, must get frames.
class SameOriginNavigationTestHandler : public VideoStreamTestHandler {
 public:
  void RunTest() override {
    AddResource(kOneUrl,
                Page("createDiscordStream('" + std::string(kStreamOne) +
                     "'); location.href = 'two.html';"),
                "text/html");
    AddResource(kTwoUrl, Page(OpenStreamScript(kStreamTwo, "two")),
                "text/html");
    CreateVideoStreamBrowser(kOneUrl);
  }

  bool OnQuery(CefRefPtr<CefBrowser> browser,
               CefRefPtr<CefFrame> frame,
               int64_t query_id,
               const CefString& request,
               bool persistent,
               CefRefPtr<Callback> callback) override {
    EXPECT_EQ(kTwoUrl, frame->GetURL().ToString());
    EXPECT_EQ("two", request.ToString());
    got_frame_ = true;
    callback->Success("");
    DestroyTest();
    return true;
  }

  void DestroyTest() override {
    EXPECT_TRUE(got_frame_);
    bool asked_for_two = false;
    for (const auto& subscription : subscriptions()) {
      EXPECT_EQ(kOrigin, subscription.origin);
      if (subscription.stream_id == kStreamOne) {
        // Asked, if at all, while the first document was current.
        EXPECT_EQ(kOneUrl, subscription.url);
      } else {
        EXPECT_EQ(kStreamTwo, subscription.stream_id);
        EXPECT_EQ(kTwoUrl, subscription.url);
        asked_for_two = true;
      }
    }
    EXPECT_TRUE(asked_for_two);
    VideoStreamTestHandler::DestroyTest();
  }

 private:
  bool got_frame_ = false;
};

TEST(VideoStreamTest, SameOriginNavigation) {
  CefRefPtr<SameOriginNavigationTestHandler> handler =
      new SameOriginNavigationTestHandler();
  handler->ExecuteTest();
  ReleaseAndWaitForDestructor(handler);
}

// The back/forward cache: a page that has a stream isn't kept in it, so going
// back loads it again, asks the handler again, and gets frames again rather
// than restoring a document that kept its stream. A page that opens none is
// restored from the cache, which shows the cache is on.
class BackForwardCacheTestHandler : public VideoStreamTestHandler {
 public:
  explicit BackForwardCacheTestHandler(bool open_stream)
      : open_stream_(open_stream) {}

  void RunTest() override {
    const std::string report_pageshow =
        "addEventListener('pageshow', (e) => window.testQuery("
        "    {request: e.persisted ? 'restored' : 'loaded'}));";
    AddResource(kOneUrl,
                Page(report_pageshow +
                     (open_stream_ ? OpenStreamScript(kStreamOne, "frame")
                                   : std::string())),
                "text/html");
    AddResource(kOtherSiteUrl, Page("window.testQuery({request: 'other'});"),
                "text/html");
    CreateVideoStreamBrowser(kOneUrl);
  }

  bool OnQuery(CefRefPtr<CefBrowser> browser,
               CefRefPtr<CefFrame> frame,
               int64_t query_id,
               const CefString& request,
               bool persistent,
               CefRefPtr<Callback> callback) override {
    callback->Success("");
    const std::string message = request;
    events_.push_back(message);
    if (message == "other") {
      CefPostTask(TID_UI, base::BindOnce(&CefBrowser::GoBack, browser));
      return true;
    }
    if (message == "restored") {
      // Nothing more comes from a restored page.
      DestroyTest();
      return true;
    }
    if (++first_page_events_ == (open_stream_ ? 2 : 1)) {
      // Loaded, and with its frame if it asked for one.
      if (++first_page_visits_ == 1) {
        CefPostTask(TID_UI, base::BindOnce(
                                [](CefRefPtr<CefFrame> frame) {
                                  frame->LoadURL(kOtherSiteUrl);
                                },
                                browser->GetMainFrame()));
      } else {
        DestroyTest();
      }
      first_page_events_ = 0;
    }
    return true;
  }

  void DestroyTest() override {
    if (open_stream_) {
      // Loaded again, not restored, and allowed again.
      EXPECT_EQ(2, first_page_visits_);
      EXPECT_EQ(events_.end(),
                std::find(events_.begin(), events_.end(), "restored"));
      EXPECT_EQ(2U, subscriptions().size());
      for (const auto& subscription : subscriptions()) {
        EXPECT_EQ(kOneUrl, subscription.url);
        EXPECT_EQ(kStreamOne, subscription.stream_id);
      }
    } else {
      EXPECT_NE(events_.end(),
                std::find(events_.begin(), events_.end(), "restored"));
      EXPECT_TRUE(subscriptions().empty());
    }
    VideoStreamTestHandler::DestroyTest();
  }

 private:
  const bool open_stream_;
  int first_page_events_ = 0;
  int first_page_visits_ = 0;
  std::vector<std::string> events_;
};

void RunBackForwardCacheTest(bool open_stream) {
  if (!IsBFCacheEnabled()) {
    GTEST_SKIP() << "BackForwardCache is disabled";
  }
  CefRefPtr<BackForwardCacheTestHandler> handler =
      new BackForwardCacheTestHandler(open_stream);
  handler->ExecuteTest();
  ReleaseAndWaitForDestructor(handler);
}

}  // namespace

TEST(VideoStreamTest, BackForwardCacheKeepsNoStream) {
  RunBackForwardCacheTest(/*open_stream=*/true);
}

TEST(VideoStreamTest, BackForwardCacheWithoutStream) {
  RunBackForwardCacheTest(/*open_stream=*/false);
}

#endif  // CEF_API_ADDED(15601)

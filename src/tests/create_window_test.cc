// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

// WebPageBlink::CreateWindow(), which the engine calls for window.open(): the
// webOS "attributes=" feature is page-controlled JSON and must not be able to
// take WebAppMgr down, whatever it holds.

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glib.h>
#include <json/json.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "application_description.h"
#include "mocks/temp_dir.h"
#include "palm_system_blink.h"
#include "platform_module_factory_impl.h"
#include "service_sender.h"
#include "sound_notification.h"
#include "url.h"
#include "utils.h"
#include "web_app_base_mock.h"
#include "web_app_factory_manager.h"
#include "web_app_manager.h"
#include "web_page_blink.h"
#include "web_view_factory.h"
#include "web_view_mock.h"
#include "window_types.h"

namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::AnyNumber;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Pair;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::UnorderedElementsAre;

constexpr char kAppDesc[] =
    R"({"id":"com.example.opener","defaultWindowType":"card",)"
    R"("main":"index.html","folderPath":"/usr/palm/applications/)"
    R"(com.example.opener","trustLevel":"default"})";

class NewViewFactory : public WebViewFactory {
 public:
  std::unique_ptr<WebView> CreateWebView() override {
    return std::make_unique<NiceWebViewMock>();
  }
};

// A view mock that counts how many exist, to see that one is freed.
class CountedViewMock : public WebViewMock {
 public:
  CountedViewMock() { ++instances; }
  ~CountedViewMock() override { --instances; }
  CountedViewMock(const CountedViewMock&) = delete;
  CountedViewMock& operator=(const CountedViewMock&) = delete;

  static int instances;
};

int CountedViewMock::instances = 0;

class CountedViewFactory : public WebViewFactory {
 public:
  std::unique_ptr<WebView> CreateWebView() override {
    return std::make_unique<::testing::NiceMock<CountedViewMock>>();
  }
};

// window.open() features of a sign-in window watched for its redirect.
constexpr char kWatch[] =
    R"(attributes={"redirectPrefix":"https://example.com/cb"})";

// Hands out a view and remembers which, so a test can expect calls on it.
class RecordingViewFactory : public WebViewFactory {
 public:
  explicit RecordingViewFactory(WebViewMock** view) : view_(view) {}
  std::unique_ptr<WebView> CreateWebView() override {
    auto view = std::make_unique<NiceWebViewMock>();
    *view_ = view.get();
    return view;
  }

 private:
  WebViewMock** view_;
};

// Keeps every extension a page's views are asked to load into its frames, in
// order. A view recreated after a renderer crash comes from the same factory
// and adds to the same list. A clear is not kept: the engine sets up the first
// page of a window opened on a url before WAM can clear anything, and a page
// once given the extensions keeps them, so for a sign-in window the list has
// to stay empty, not end up empty.
class ExtensionLogFactory : public WebViewFactory {
 public:
  // `clears`, if given, counts the ClearExtensions() calls on the views.
  explicit ExtensionLogFactory(std::vector<std::string>* loaded,
                               int* clears = nullptr)
      : loaded_(loaded), clears_(clears) {}
  std::unique_ptr<WebView> CreateWebView() override {
    auto view = std::make_unique<NiceWebViewMock>();
    std::vector<std::string>* loaded = loaded_;
    ON_CALL(*view, LoadExtension(_))
        .WillByDefault([loaded](const std::string& name) {
          loaded->push_back(name);
        });
    if (int* clears = clears_) {
      ON_CALL(*view, ClearExtensions()).WillByDefault([clears]() {
        ++*clears;
      });
    }
    return view;
  }

 private:
  std::vector<std::string>* loaded_;
  int* clears_;
};

// What an app's page gets: webOSSystem, and the service bridges that call the
// bus as the app.
const std::vector<std::string> kAppExtensions = {"webossystem",
                                                 "webosservicebridge"};

// What WAM requests for a sign-in window whose views were set up `views`
// times (the first Init(), then once per renderer crash). An engine that
// limits the webOS APIs to the app's own documents decides per document, so
// WAM requests the same as for any window: the provider's pages get none
// from the engine (webOS-ports/chromium158#1). On an older engine every
// document got them, so WAM requests none at all for the window.
std::vector<std::string> SignInWindowRequests(int views) {
  std::vector<std::string> requests;
#if defined(HAS_WEBOS_API_POLICY)
  for (int i = 0; i < views; ++i) {
    requests.insert(requests.end(), kAppExtensions.begin(),
                    kAppExtensions.end());
  }
#else
  static_cast<void>(views);
#endif
  return requests;
}

// What WAM leaves to the main loop (the window stopped and closed after a
// redirect) happens here.
void RunPending() {
  while (g_main_context_iteration(nullptr, FALSE)) {
  }
}

class CloseRequestCounter : public WebPageObserver {
 public:
  void WebPageClosePageRequested() override { ++requests; }
  int requests = 0;
};

using Properties = std::vector<std::pair<std::string, std::string>>;

// The application the window is created for. It takes the page and the
// description the page refers to as the real one does (WebAppBase), and
// records the window properties set on it.
// WebAppBaseMock makes both no-ops; the calls go past it on purpose.
class WindowAppMock : public WebAppBaseMock {
 public:
  void Attach(WebPageBase* page) override {
    WebAppBase::Attach(page);  // NOLINT(bugprone-parent-virtual-call)
  }
  void SetAppDescription(std::unique_ptr<ApplicationDescription> desc) override {
    // NOLINTNEXTLINE(bugprone-parent-virtual-call)
    WebAppBase::SetAppDescription(std::move(desc));
  }
  void SetWindowProperty(const std::string& name,
                         const std::string& value) override {
    properties_.emplace_back(name, value);
  }

  // Kept real: these tests are about a window being hidden and brought back.
  void SetHiddenWindow(bool hidden) override {
    WebAppBase::SetHiddenWindow(hidden);  // NOLINT(bugprone-parent-virtual-call)
  }
  void SetKeepAlive(bool keep_alive) override {
    WebAppBase::SetKeepAlive(keep_alive);  // NOLINT(bugprone-parent-virtual-call)
  }
  void ShowWindow() override { ++show_window_calls_; }
  void Resize(int width, int height) override {
    resizes_.emplace_back(width, height);
  }

  bool IsWindowed() const override { return foreground_; }
  bool IsActivated() const override { return foreground_; }
  bool IsNormal() override { return foreground_; }
  bool HideWindow() override { return hides_; }
  void SetForeground() { foreground_ = true; }
  void SetHides() { hides_ = true; }

  void SetAddedToWindowManager() { added_to_window_mgr_ = true; }
  int ShowWindowCalls() const { return show_window_calls_; }

  WebPageBase* AttachedPage() const { return Page(); }
  const Properties& WindowProperties() const { return properties_; }
  const std::vector<std::pair<int, int>>& Resizes() const { return resizes_; }

 private:
  Properties properties_;
  std::vector<std::pair<int, int>> resizes_;
  int show_window_calls_ = 0;
  bool foreground_ = false;
  bool hides_ = false;
};

class WindowAppFactoryManager : public WebAppFactoryManager {
 public:
  // With |make_apps| false no app is made, as WebAppFactoryManagerImpl does
  // for a subtype no factory plugin handles.
  WindowAppFactoryManager(std::string* win_type,
                          WindowAppMock** app,
                          bool make_apps = true)
      : win_type_(win_type), app_(app), make_apps_(make_apps) {}

  WebAppBase* CreateWebApp(const std::string& win_type,
                           const ApplicationDescription& /*desc*/,
                           const std::string& /*app_type*/) override {
    *win_type_ = win_type;
    if (!make_apps_) {
      return nullptr;
    }
    // WebAppFactoryManager hands apps over as raw pointers; the test deletes
    // the app it gets back (CloseApp()).
    *app_ = new WindowAppMock();  // NOLINT(cppcoreguidelines-owning-memory)
    return *app_;
  }
  WebAppBase* CreateWebApp(const std::string& win_type,
                           WebPageBase* /*page*/,
                           const ApplicationDescription& desc,
                           const std::string& app_type) override {
    return CreateWebApp(win_type, desc, app_type);
  }
  WebPageBase* CreateWebPage(const std::string& /*win_type*/,
                             const wam::Url& /*url*/,
                             const ApplicationDescription& /*desc*/,
                             const std::string& /*app_type*/,
                             const std::string& /*launch_params*/) override {
    return nullptr;
  }

 private:
  std::string* win_type_;
  WindowAppMock** app_;
  bool make_apps_;
};

class CreateWindowTest : public ::testing::Test {
 protected:
  void SetUp() override {
    WebAppManager::Instance()->SetPlatformModules(
        std::make_unique<PlatformModuleFactoryImpl>());
    WebAppManager::Instance()->SetWebAppFactory(
        std::make_unique<WindowAppFactoryManager>(&win_type_, &app_));
    desc_ = ApplicationDescription::FromJsonString(kAppDesc);
    ASSERT_TRUE(desc_);
    opener_ = std::make_unique<WebPageBlink>(
        wam::Url("file:///index.html"), *desc_, "{}",
        std::make_unique<NewViewFactory>());
    opener_->Init();
  }

  void TearDown() override {
    CloseWindow();
    for (WindowAppMock*& app : kept_) {
      CloseApp(app);
    }
    opener_.reset();
  }

  void CloseWindow() { CloseApp(app_); }

  static void CloseApp(WindowAppMock*& app) {
    if (app) {
      WebAppManager::Instance()->WebPageRemoved(app->AttachedPage());
      WebAppManager::Instance()->AppDeleted(app);
      delete app;  // NOLINT(cppcoreguidelines-owning-memory): made by the factory above
      app = nullptr;
    }
  }

  // Keeps the window open now aside, so that another can be opened (from it):
  // the factory only ever hands back the last. Closed with the test, or by
  // CloseApp(kept_[i]).
  WebPageBlink* KeepWindow() {
    kept_.push_back(app_);
    app_ = nullptr;
    return static_cast<WebPageBlink*>(kept_.back()->AttachedPage());
  }

  // window.open() from a page that is itself a window, as a login page does.
  void OpenFrom(WebPageBlink* page, WebViewMock** view,
                const std::vector<std::string>& features = {}) {
    const WebView* made = page->CreateWindow(
        "about:blank", std::make_unique<RecordingViewFactory>(view), 0,
        features);
    EXPECT_NE(made, nullptr);
    ASSERT_NE(app_, nullptr);
  }

  // window.open() with these features. The new window has to be created
  // regardless of what they hold.
  void Open(const std::vector<std::string>& features) {
    const WebView* view = opener_->CreateWindow(
        "about:blank", std::make_unique<NewViewFactory>(), 0, features);
    EXPECT_NE(view, nullptr);
    ASSERT_NE(app_, nullptr);
  }

  // An opener whose view the test can watch, and a window from it whose view
  // it can watch too.
  void OpenWatched(const std::vector<std::string>& features) {
    opener_ = std::make_unique<WebPageBlink>(
        wam::Url("file:///index.html"), *desc_, "{}",
        std::make_unique<RecordingViewFactory>(&opener_view_));
    opener_->Init();
    // Whatever else the page runs in its frames is of no interest here.
    EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
    const WebView* view = opener_->CreateWindow(
        "about:blank", std::make_unique<RecordingViewFactory>(&window_view_), 0,
        features);
    EXPECT_NE(view, nullptr);
    ASSERT_NE(app_, nullptr);
  }

  WebPageBlink* Window() const {
    return static_cast<WebPageBlink*>(app_->AttachedPage());
  }

  // What the opener's appinfo.json asks for: the window type when the
  // attributes name none.
  static std::string DefaultType() {
    return WebAppManager::Instance()->WindowTypeFromString("card");
  }

  std::unique_ptr<ApplicationDescription> desc_;
  std::unique_ptr<WebPageBlink> opener_;
  std::string win_type_;
  WindowAppMock* app_ = nullptr;
  std::vector<WindowAppMock*> kept_;
  WebViewMock* opener_view_ = nullptr;
  WebViewMock* window_view_ = nullptr;
};

struct ServiceCallRecord {
  std::string url;
  std::string payload;
  std::string app_id;
};

// The bus calls an app makes, in place of the bus.
class RecordingServiceSender : public ServiceSender {
 public:
  explicit RecordingServiceSender(std::vector<ServiceCallRecord>* calls)
      : calls_(calls) {}
  void PostlistRunningApps(std::vector<ApplicationInfo>& /*apps*/) override {}
  void PostWebProcessCreated(const std::string& /*app_id*/,
                             const std::string& /*instance_id*/,
                             uint32_t /*pid*/) override {}
  void ServiceCall(const std::string& url,
                   const std::string& payload,
                   const std::string& app_id) override {
    calls_->push_back({url, payload, app_id});
  }
  void CloseApp(const std::string& /*id*/) override {}

 private:
  std::vector<ServiceCallRecord>* calls_;
};

class RecordingModules : public PlatformModuleFactoryImpl {
 public:
  explicit RecordingModules(std::vector<ServiceCallRecord>* calls)
      : calls_(calls) {}

 protected:
  std::unique_ptr<ServiceSender> CreateServiceSender() override {
    return std::make_unique<RecordingServiceSender>(calls_);
  }

 private:
  std::vector<ServiceCallRecord>* calls_;
};

// PalmSystem.playSoundNotification and setAlertSound from a page's window, as
// the page's shim sends them: anything may arrive here, as any page can call
// setWindowProperty itself.
class PalmSystemSoundTest : public CreateWindowTest {
 protected:
  void SetUp() override {
    CreateWindowTest::SetUp();
    WebAppManager::Instance()->SetPlatformModules(
        std::make_unique<RecordingModules>(&calls_));
    ASSERT_NO_FATAL_FAILURE(Open({}));
    app_->SetAppId("com.example.app");
    palm_system_ = std::make_unique<PalmSystemBlink>(app_);
  }

  void TearDown() override {
    palm_system_.reset();
    CreateWindowTest::TearDown();
    WebAppManager::Instance()->SetPlatformModules(
        std::make_unique<PlatformModuleFactoryImpl>());
  }

  void SetProperty(const std::vector<std::string>& arguments) {
    palm_system_->HandleBrowserControlMessage("setWindowProperty", arguments);
  }

  std::vector<ServiceCallRecord> calls_;
  std::unique_ptr<PalmSystemBlink> palm_system_;
};

}  // namespace

TEST_F(PalmSystemSoundTest, PlayGoesToTheShell) {
  SetProperty({sound_notification::kPlayProperty,
               R"({"soundClass":"alerts","soundFile":"/a/b.mp3","duration":3000})"});

  ASSERT_EQ(calls_.size(), 1U);
  EXPECT_EQ(calls_[0].url, sound_notification::kPlayUrl);
  EXPECT_EQ(calls_[0].app_id, "com.example.app");
  Json::Value payload;
  ASSERT_TRUE(util::StringToJson(calls_[0].payload, payload));
  EXPECT_EQ(payload["appId"].asString(), "com.example.app");
  EXPECT_EQ(payload["soundClass"].asString(), "alerts");
  EXPECT_EQ(payload["soundFile"].asString(), "/a/b.mp3");
  EXPECT_EQ(payload["duration"].asInt(), 3000);
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

// A page says nothing about who it is.
TEST_F(PalmSystemSoundTest, ThePageDoesNotNameTheApp) {
  SetProperty({sound_notification::kPlayProperty,
               R"({"soundClass":"alerts","appId":"com.other"})"});

  ASSERT_EQ(calls_.size(), 1U);
  EXPECT_EQ(calls_[0].app_id, "com.example.app");
  Json::Value payload;
  ASSERT_TRUE(util::StringToJson(calls_[0].payload, payload));
  EXPECT_EQ(payload["appId"].asString(), "com.example.app");
}

TEST_F(PalmSystemSoundTest, BadRequestsComeToNothing) {
  for (const char* payload :
       {"", "[]", "null", "{", "1", R"({"soundClass":1})",
        R"({"soundClass":"a","soundFile":"../x"})",
        R"({"soundClass":"a","soundFile":"http://x/y.mp3"})"}) {
    SetProperty({sound_notification::kPlayProperty, payload});
  }
  EXPECT_TRUE(calls_.empty());
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

// What Messaging asks for on every message: no such file, so no tone either.
TEST_F(PalmSystemSoundTest, RelativeFileNowhereIsSilent) {
  SetProperty({sound_notification::kPlayProperty,
               R"({"soundClass":"alerts","soundFile":"audios/sent.mp3"})"});
  EXPECT_TRUE(calls_.empty());
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

TEST_F(PalmSystemSoundTest, MissingArgument) {
  SetProperty({sound_notification::kPlayProperty});
  SetProperty({});
  EXPECT_TRUE(calls_.empty());
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

TEST_F(PalmSystemSoundTest, SetAlertSoundSetsTheProperty) {
  SetProperty({"LuneOS_soundclass", "calendar"});
  SetProperty({sound_notification::kSoundProperty, "/usr/palm/sounds/a.mp3"});
  EXPECT_TRUE(calls_.empty());
  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_soundclass", "calendar"),
                                   Pair("LuneOS_sound", "/usr/palm/sounds/a.mp3")));
}

TEST_F(PalmSystemSoundTest, SetAlertSoundBadPathIsNoSoundFile) {
  SetProperty({sound_notification::kSoundProperty, "../../etc/shadow"});
  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_sound", "")));
}

TEST_F(PalmSystemSoundTest, OtherPropertiesAreNotTouched) {
  SetProperty({"LuneOS_other", "../x"});
  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_other", "../x")));
}

TEST_F(CreateWindowTest, NoAttributes) {
  ASSERT_NO_FATAL_FAILURE(Open({}));
  EXPECT_EQ(win_type_, DefaultType());
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

TEST_F(CreateWindowTest, PopupAlert) {
  ASSERT_NO_FATAL_FAILURE(Open({R"(attributes={"window":"popupalert"})"}));
  EXPECT_EQ(win_type_, kWtSystemUi);
  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_window", "popupalert")));
}

// The height a page asks for is in its own pixels, and the window is on the
// panel: zoomed by the page's UI scale as the page is. The Clock's alarm popup
// asks for 110; on the Q25 (1.6) a 110 px window cut off its buttons.
TEST_F(CreateWindowTest, PopupHeightIsScaledLikeThePage) {
  desc_ = ApplicationDescription::FromJsonString(
      R"({"id":"com.example.opener","defaultWindowType":"card",)"
      R"("main":"index.html","folderPath":"/usr/palm/applications/)"
      R"(com.example.opener","trustLevel":"default","uiScale":1.6})");
  ASSERT_TRUE(desc_);
  opener_ = std::make_unique<WebPageBlink>(
      wam::Url("file:///index.html"), *desc_, "{}",
      std::make_unique<NewViewFactory>());
  opener_->Init();

  const WebView* view = opener_->CreateWindow(
      "about:blank", std::make_unique<NewViewFactory>(), 110,
      {R"(attributes={"window":"popupalert"})"});
  ASSERT_NE(view, nullptr);
  ASSERT_NE(app_, nullptr);
  ASSERT_EQ(app_->Resizes().size(), 1U);
  EXPECT_EQ(app_->Resizes()[0].second, 176);
}

// Unzoomed, the height is what the page asked for; and no height, no resize.
TEST_F(CreateWindowTest, PopupHeightUnzoomed) {
  const WebView* view = opener_->CreateWindow(
      "about:blank", std::make_unique<NewViewFactory>(), 110,
      {R"(attributes={"window":"popupalert"})"});
  ASSERT_NE(view, nullptr);
  ASSERT_NE(app_, nullptr);
  ASSERT_EQ(app_->Resizes().size(), 1U);
  EXPECT_EQ(app_->Resizes()[0].second, 110);

  CloseWindow();
  ASSERT_NO_FATAL_FAILURE(Open({R"(attributes={"window":"popupalert"})"}));
  EXPECT_THAT(app_->Resizes(), IsEmpty());
}

// Calendar's reminder and a battery alert: the engine lowercases the features,
// so the file name has to come back from the disk.
TEST_F(CreateWindowTest, PopupSoundGetsItsCaseBack) {
  TempDir tones;
  ASSERT_FALSE(tones.Path().empty());
  ASSERT_TRUE(tones.WriteFile("Flurry.MP3", "x"));
  std::string lowered = tones.Path() + "/flurry.mp3";
  std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  ASSERT_NO_FATAL_FAILURE(
      Open({R"(attributes={"window":"popupalert","soundclass":"calendar",)"
            R"("sound":")" + lowered + R"("})"}));

  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_window", "popupalert"),
                                   Pair("LuneOS_soundclass", "calendar"),
                                   Pair("LuneOS_sound", tones.Path() + "/Flurry.MP3")));
}

TEST_F(CreateWindowTest, PopupSoundNotAFileNameIsDropped) {
  ASSERT_NO_FATAL_FAILURE(
      Open({R"(attributes={"window":"popupalert","sound":"../../etc/shadow"})"}));
  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_window", "popupalert")));
}

TEST_F(CreateWindowTest, AttributesBecomeWindowProperties) {
  ASSERT_NO_FATAL_FAILURE(
      Open({R"(attributes={"window":"dashboard","name":"x","height":5,)"
            R"("list":[1],"object":{"a":1},"empty":""})"}));

  EXPECT_EQ(win_type_, kWtFloating);
  // Values that have no string form (an array, an object) and empty ones are
  // left out; the others are passed on.
  EXPECT_THAT(app_->WindowProperties(),
              UnorderedElementsAre(Pair("LuneOS_window", "dashboard"),
                                   Pair("LuneOS_name", "x"),
                                   Pair("LuneOS_height", "5")));
}

// A dashboard is drawn over the shell's bar, so its page has no background of
// its own, whatever the application's appinfo.json says; other windows keep
// the opener's.
TEST_F(CreateWindowTest, DashboardIsTransparent) {
  ASSERT_FALSE(desc_->IsTransparent());

  ASSERT_NO_FATAL_FAILURE(Open({R"(attributes={"window":"dashboard"})"}));
  ASSERT_NE(app_->AttachedPage(), nullptr);
  EXPECT_TRUE(app_->AttachedPage()->GetAppDescription().IsTransparent());
  EXPECT_TRUE(app_->GetAppDescription()->IsTransparent());
  CloseWindow();

  for (const char* feature :
       {R"(attributes={"window":"card"})", R"(attributes={"name":"x"})"}) {
    SCOPED_TRACE(feature);
    ASSERT_NO_FATAL_FAILURE(Open({feature}));
    EXPECT_FALSE(app_->AttachedPage()->GetAppDescription().IsTransparent());
    CloseWindow();
  }
  // The opener's own description is left as it was.
  EXPECT_FALSE(opener_->GetAppDescription().IsTransparent());
}

// A popup alert's page goes on the shell's panel too.
TEST_F(CreateWindowTest, PopupAlertIsTransparent) {
  ASSERT_NO_FATAL_FAILURE(Open({R"(attributes={"window":"popupalert"})"}));
  ASSERT_NE(app_->AttachedPage(), nullptr);
  EXPECT_TRUE(app_->AttachedPage()->GetAppDescription().IsTransparent());
  EXPECT_TRUE(app_->GetAppDescription()->IsTransparent());
  CloseWindow();
  EXPECT_FALSE(opener_->GetAppDescription().IsTransparent());
}

TEST_F(CreateWindowTest, AttributesThatAreNotAnObject) {
  // Anything but an object is no attributes. An array parsed and then aborted
  // WebAppMgr inside jsoncpp, on the lookup of "window"; the scalars are
  // already rejected by the strict parser and are here so they stay harmless.
  for (const char* feature :
       {"attributes=[]", "attributes=[1]", "attributes=\"x\"",
        "attributes=5", "attributes=true", "attributes=null", "attributes=",
        "attributes={"}) {
    SCOPED_TRACE(feature);
    ASSERT_NO_FATAL_FAILURE(Open({feature}));
    EXPECT_EQ(win_type_, DefaultType());
    EXPECT_THAT(app_->WindowProperties(), IsEmpty());
    CloseWindow();
  }
}

TEST_F(CreateWindowTest, WindowValueThatIsNotAString) {
  ASSERT_NO_FATAL_FAILURE(Open({R"(attributes={"window":[]})"}));
  EXPECT_EQ(win_type_, DefaultType());
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

TEST_F(CreateWindowTest, LastAttributesFeatureWins) {
  ASSERT_NO_FATAL_FAILURE(
      Open({R"(attributes={"window":"popupalert"})", "attributes=[]"}));
  EXPECT_EQ(win_type_, DefaultType());
}

TEST_F(CreateWindowTest, AttributesOnlyAsTheFeatureKey) {
  // "attributes=" further into a feature is not the attributes feature; the
  // first 11 characters must not be skipped on the strength of it.
  ASSERT_NO_FATAL_FAILURE(
      Open({R"(01234567890{"window":"popupalert","a":"attributes="})"}));
  EXPECT_EQ(win_type_, DefaultType());
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
}

TEST_F(CreateWindowTest, NoAppForTheWindow) {
  WebAppManager::Instance()->SetWebAppFactory(
      std::make_unique<WindowAppFactoryManager>(&win_type_, &app_,
                                                /*make_apps=*/false));
  const int views = CountedViewMock::instances;

  const WebView* view = opener_->CreateWindow(
      "about:blank", std::make_unique<CountedViewFactory>(), 0, {});

  // No window, and nothing left behind: the page made for it, and the view
  // it took from the engine, are freed.
  EXPECT_EQ(view, nullptr);
  EXPECT_EQ(app_, nullptr);
  EXPECT_EQ(CountedViewMock::instances, views);
}

TEST_F(CreateWindowTest, PageCarriesTheInstanceIdOfItsApp) {
  ASSERT_NO_FATAL_FAILURE(Open({}));
  const WebPageBase* page = app_->AttachedPage();
  ASSERT_NE(page, nullptr);

  // A launched page has the instance id from its launch parameters; this one
  // is given its app's. A renderer crash looks the app up by it.
  EXPECT_FALSE(app_->InstanceId().empty());
  EXPECT_EQ(page->InstanceId(), app_->InstanceId());
  EXPECT_EQ(WebAppManager::Instance()->FindAppByInstanceId(page->InstanceId()),
            app_);
}

TEST_F(CreateWindowTest, RendererCrashLeavesThePageToItsApp) {
  ASSERT_NO_FATAL_FAILURE(Open({}));
  auto* page = static_cast<WebPageBlink*>(app_->AttachedPage());
  ASSERT_NE(page, nullptr);

  // The window shares its opener's renderer. When that one crashed as the
  // opener closed, the page did not find its app, deleted itself and left the
  // app owning freed memory: WebAppMgr crashed on the window's next focus
  // change. The app has to keep a live page, which CloseWindow() frees.
  page->RenderProcessCrashed();
  EXPECT_EQ(app_->AttachedPage(), page);
  EXPECT_EQ(page->InstanceId(), app_->InstanceId());
}

// Calendar: the card was closed, and the app's page, relaunched in the
// background, asks for it again.
TEST_F(CreateWindowTest, ActivateBringsBackAClosedKeepAliveWindow) {
  WebViewMock* view = nullptr;
  ASSERT_NO_FATAL_FAILURE(OpenFrom(opener_.get(), &view));
  ASSERT_NE(view, nullptr);
  EXPECT_CALL(*view, Progress()).WillRepeatedly(Return(100));
  app_->SetKeepAlive(true);
  app_->SetHiddenWindow(true);
  app_->SetAddedToWindowManager();
  app_->SetClosePageRequested(true);

  EXPECT_TRUE(app_->PrepareToActivate());

  EXPECT_FALSE(app_->GetHiddenWindow());
  EXPECT_EQ(app_->ShowWindowCalls(), 1);
  // Or its next window.close() would be taken for a duplicate.
  EXPECT_FALSE(app_->ClosePageRequested());
}

// WAM raises a launched app itself when it is relaunched.
TEST_F(CreateWindowTest, ActivateLeavesALaunchedAppThatDoesNotHandleRelaunch) {
  ASSERT_NO_FATAL_FAILURE(Open({}));
  app_->SetInstanceId("de90e74a-b86b-42c8-8785-3efd927a36430");
  app_->SetKeepAlive(true);
  app_->SetHiddenWindow(true);
  app_->SetAddedToWindowManager();

  EXPECT_FALSE(app_->PrepareToActivate());

  EXPECT_TRUE(app_->GetHiddenWindow());
  EXPECT_EQ(app_->ShowWindowCalls(), 0);
}

// A sign-in window: the opener cannot see it reach its redirect (another
// origin, and providers' Cross-Origin-Opener-Policy cuts it off), so WAM
// tells it, and the window goes before the redirect page can run.
TEST_F(CreateWindowTest, RedirectReachesTheOpener) {
  // Told at once that the window is watched: how a page knows this WAM does it.
  WebViewMock* opener_view = nullptr;
  opener_ = std::make_unique<WebPageBlink>(
      wam::Url("file:///index.html"), *desc_, "{}",
      std::make_unique<RecordingViewFactory>(&opener_view));
  opener_->Init();
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(AllOf(HasSubstr("webOSOAuthWindow"),
                                                HasSubstr(R"(state:"watching")"))))
      .Times(1);
  const WebView* view = opener_->CreateWindow(
      "about:blank", std::make_unique<RecordingViewFactory>(&window_view_), 0,
      {kWatch});
  ASSERT_NE(view, nullptr);
  ASSERT_NE(app_, nullptr);
  // The prefix is for WAM, not a window property.
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
  ::testing::Mock::VerifyAndClearExpectations(opener_view);

  WebPageBlink* window = Window();
  CloseRequestCounter closes;
  window->AddObserver(&closes);
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(HasSubstr("webOSOAuthWindow"))).Times(0);
  EXPECT_CALL(*window_view_, StopLoading()).Times(0);

  // The login pages, and a frame inside one going to the prefix: not it.
  window->DidStartNavigation("https://login.example.com/authorize?x=1", true);
  window->DidStartNavigation("https://example.com/other", true);
  window->DidStartNavigation("https://example.com/cb?code=frame", false);
  EXPECT_EQ(closes.requests, 0);
  ::testing::Mock::VerifyAndClearExpectations(opener_view);
  ::testing::Mock::VerifyAndClearExpectations(window_view_);

  // The redirect, with what would break out of the script string.
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view,
              RunJavaScriptInAllFrames(AllOf(HasSubstr(R"(state:"redirect")"),
                                  HasSubstr(R"(url:"https://example.com/cb?code=a\"b\\c\n")"),
                                  Not(HasSubstr("\n")))))
      .Times(1);
  // The opener is told at once; the window is stopped and closed only after
  // the engine's callback has returned (stopping it inside deletes the
  // navigation the engine is in the middle of, which aborts WebAppMgr).
  EXPECT_CALL(*window_view_, StopLoading()).Times(0);
  window->DidStartNavigation("https://example.com/cb?code=a\"b\\c\n", true);
  EXPECT_EQ(closes.requests, 0);
  ::testing::Mock::VerifyAndClearExpectations(opener_view);
  ::testing::Mock::VerifyAndClearExpectations(window_view_);
  EXPECT_CALL(*window_view_, StopLoading()).Times(::testing::AtLeast(1));
  RunPending();
  EXPECT_EQ(closes.requests, 1);

  // Once only, and going after the redirect is no "closed".
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view, RunJavaScriptInAllFrames(HasSubstr("webOSOAuthWindow"))).Times(0);
  window->DidStartNavigation("https://example.com/cb?code=again", true);
  RunPending();
  EXPECT_EQ(closes.requests, 1);
  window->RemoveObserver(&closes);
  CloseWindow();
}

// What the engine hands over: it lowercases the whole features string, so
// the key and the prefix arrive lowercased (seen on a device). The redirect
// is still caught, and handed on with its code as it was.
TEST_F(CreateWindowTest, FeaturesAsTheEngineLowercasesThem) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched(
      {R"(attributes={"redirectprefix":"https://tidal.com/login/auth"})"}));
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(AllOf(
                                 HasSubstr(R"(state:"redirect")"),
                                 HasSubstr(R"(url:"https://Tidal.com/Login/auth?code=AbC")"))))
      .Times(1);
  Window()->DidStartNavigation("https://Tidal.com/Login/auth?code=AbC", true);
  CloseWindow();
}

// An HTTP redirect (30x) to the prefix starts no navigation of its own; the
// url it commits to is the redirect.
TEST_F(CreateWindowTest, RedirectSeenWhenItCommits) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kWatch}));
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(AllOf(
                                 HasSubstr(R"(state:"redirect")"),
                                 HasSubstr(R"(url:"https://example.com/cb?code=c")"))))
      .Times(1);
  Window()->DidFinishNavigation("https://example.com/other", true);
  Window()->DidFinishNavigation("https://example.com/cb?code=f", false);
  Window()->DidFinishNavigation("https://example.com/cb?code=c", true);
  CloseWindow();
}

// A redirect to an address nothing listens on (http://localhost/...) fails to
// load: it is still the redirect.
TEST_F(CreateWindowTest, RedirectSeenWhenItFailsToLoad) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched(
      {R"(attributes={"redirectPrefix":"http://localhost/cb"})"}));
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(AllOf(
                                 HasSubstr(R"(state:"redirect")"),
                                 HasSubstr(R"(url:"http://localhost/cb?code=l")"))))
      .Times(1);
  Window()->LoadFailed("http://localhost/elsewhere", -102);
  // Not stopped inside the engine's failed-load callback: the device aborted.
  EXPECT_CALL(*window_view_, StopLoading()).Times(0);
  Window()->LoadFailed("http://localhost/cb?code=l", -102);
  ::testing::Mock::VerifyAndClearExpectations(window_view_);
  EXPECT_CALL(*window_view_, StopLoading()).Times(::testing::AtLeast(1));
  RunPending();
  CloseWindow();
}

TEST_F(CreateWindowTest, WindowClosedWithoutRedirect) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kWatch}));
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(AllOf(HasSubstr("webOSOAuthWindow"),
                                                 HasSubstr(R"(state:"closed")"))))
      .Times(1);
  CloseWindow();
}

TEST_F(CreateWindowTest, OpenerGoesFirst) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kWatch}));
  WebPageBlink* window = Window();
  // The page that waited for the redirect is gone: nothing to tell, and
  // nothing of it may be reached (ASan in run-sanitizers.sh).
  opener_.reset();
  opener_view_ = nullptr;
  window->DidStartNavigation("https://example.com/cb?code=x", true);
  CloseWindow();
}

// A redirect to an app's own scheme (Teams' msauth.<client>://auth) is never
// loaded: the engine aborts it, and that is where it is caught. The opener is
// told from WAM, so it does not matter that the window runs in a renderer of
// its own, out of the opener's reach.
TEST_F(CreateWindowTest, NativeSchemeRedirectSeenWhenAborted) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched(
      {R"(attributes={"redirectprefix":"msauth.com.microsoft.teams://auth"})"}));
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_,
              RunJavaScriptInAllFrames(AllOf(
                  HasSubstr(R"(state:"redirect")"),
                  HasSubstr(R"(url:"msauth.com.microsoft.teams://auth/?code=M.C5_Ab")"))))
      .Times(1);
  // Not the redirect: another app's scheme, and the login page itself.
  Window()->LoadAborted("msauth.other://auth/?code=no");
  Window()->LoadAborted("https://login.live.com/oauth20_authorize.srf");
  EXPECT_CALL(*window_view_, StopLoading()).Times(0);
  Window()->LoadAborted("msauth.com.microsoft.teams://auth/?code=M.C5_Ab");
  ::testing::Mock::VerifyAndClearExpectations(window_view_);
  EXPECT_CALL(*window_view_, StopLoading()).Times(::testing::AtLeast(1));
  RunPending();
  CloseWindow();
}

TEST_F(CreateWindowTest, OnlyAnHttpUrlOrAnAppSchemeIsWatched) {
  for (const char* prefix :
       {"", "javascript:alert(1)", "file:///usr/palm", "https://", "https:///x",
        "http://", "about:blank", "msauth.x://", "msauth.x:///auth", "://auth",
        "1app://auth", "my app://auth", "JavaScript://x", "FILE://x/y",
        "data://x", "blob://x", "chrome://settings", "view-source://x"}) {
    SCOPED_TRACE(prefix);
    ASSERT_NO_FATAL_FAILURE(OpenWatched(
        {std::string("attributes={\"redirectPrefix\":\"") + prefix + "\"}"}));
    // Neither watched nor a window property.
    EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr("webOSOAuthWindow"))).Times(0);
    EXPECT_THAT(app_->WindowProperties(), IsEmpty());
    Window()->DidStartNavigation(prefix, true);
    CloseWindow();
    ::testing::Mock::VerifyAndClearExpectations(opener_view_);
  }
}

// Spotify's developer dashboard: the page of an app just made is
// /dashboard/<its client id>, after /dashboard/create, and no prefix tells the
// two apart. A pattern does, matched from the start of the url; the features
// come lowercased, the url as it was.
constexpr char kDashboardPattern[] =
    R"json(attributes={"redirectpattern":"https://developer[.]spotify[.]com/dashboard/[0-9a-f]{32}([/?#]|$)"})json";

TEST_F(CreateWindowTest, RedirectPatternTellsTheRedirectFromThePagesBefore) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kDashboardPattern}));
  // The pattern is for WAM, not a window property.
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr("webOSOAuthWindow"))).Times(0);
  for (const char* url :
       {"https://developer.spotify.com/dashboard",
        "https://developer.spotify.com/dashboard/create",
        "https://developer.spotify.com/dashboard/0123456789abcdef0123456789abcde",
        "https://developer.spotify.com/dashboard/0123456789abcdef0123456789abcdef0",
        "https://developer.spotify.com/dashboard/0123456789abcdef0123456789abcdeg",
        "https://accounts.spotify.com/login?continue=https://developer.spotify.com/"
        "dashboard/0123456789abcdef0123456789abcdef",
        "https://evil.example/https://developer.spotify.com/dashboard/"
        "0123456789abcdef0123456789abcdef",
        "https://developer.spotify.com.evil.example/dashboard/"
        "0123456789abcdef0123456789abcdef"}) {
    SCOPED_TRACE(url);
    Window()->DidStartNavigation(url, true);
  }
  // A frame reaching it is not the window reaching it.
  Window()->DidStartNavigation(
      "https://developer.spotify.com/dashboard/0123456789abcdef0123456789abcdef",
      false);
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);

  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_,
              RunJavaScriptInAllFrames(AllOf(
                  HasSubstr(R"(state:"redirect")"),
                  HasSubstr(R"(url:"https://developer.spotify.com/dashboard/8441944613A24CA4874B640499FCA35E/settings")"))))
      .Times(1);
  EXPECT_CALL(*window_view_, StopLoading()).Times(0);
  Window()->DidStartNavigation(
      "https://developer.spotify.com/dashboard/8441944613A24CA4874B640499FCA35E/settings",
      true);
  ::testing::Mock::VerifyAndClearExpectations(window_view_);
  EXPECT_CALL(*window_view_, StopLoading()).Times(::testing::AtLeast(1));
  RunPending();
  CloseWindow();
}

TEST_F(CreateWindowTest, RedirectPatternAndPrefixBothHold) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched(
      {R"(attributes={"redirectPrefix":"https://example.com/cb","redirectPattern":"[^?]*[?]code[^&]")"
       R"(})"}));
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_,
              RunJavaScriptInAllFrames(AllOf(HasSubstr(R"(state:"redirect")"),
                                             HasSubstr(R"(url:"https://example.com/cb?code=1")"))))
      .Times(1);
  Window()->DidStartNavigation("https://example.com/cb?state=x", true);  // prefix only
  Window()->DidStartNavigation("https://other.example/cb?code=2", true); // pattern only
  Window()->DidStartNavigation("https://example.com/cb?code=1", true);
  CloseWindow();
}

// The pattern is the page's: one that does not compile, or is too long, is no
// watch and no window property; one that backtracks without end gives up at
// PCRE2's match limit instead of taking WebAppMgr with it.
TEST_F(CreateWindowTest, RedirectPatternsThatAreNoWatch) {
  for (const std::string& pattern :
       {std::string("https://x/("), std::string("https://x/[a-"),
        std::string("https://x/(?<"), std::string("https://x/\\"),
        std::string("https://x/") + std::string(600, 'a')}) {
    SCOPED_TRACE(pattern.substr(0, 40));
    Json::Value attributes;
    attributes["redirectPattern"] = pattern;
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    ASSERT_NO_FATAL_FAILURE(
        OpenWatched({"attributes=" + Json::writeString(writer, attributes)}));
    EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr("webOSOAuthWindow"))).Times(0);
    EXPECT_THAT(app_->WindowProperties(), IsEmpty());
    Window()->DidStartNavigation("https://x/" + std::string(600, 'a'), true);
    CloseWindow();
    ::testing::Mock::VerifyAndClearExpectations(opener_view_);
  }
}

TEST_F(CreateWindowTest, RedirectPatternThatBacktracksGivesUp) {
  ASSERT_NO_FATAL_FAILURE(
      OpenWatched({R"(attributes={"redirectPattern":"https://x/(a|aa)+$"})"}));
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"redirect")"))).Times(0);
  // Exponential in the a's before the "!", which fails it at the end.
  Window()->DidStartNavigation("https://x/" + std::string(60, 'a') + "!", true);
  // Longer than any redirect: not tried.
  Window()->DidStartNavigation("https://x/" + std::string(9000, 'a'), true);
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"redirect")"))).Times(1);
  Window()->DidStartNavigation("https://x/aaaa", true);
  CloseWindow();
}

// Box's login opens each step of its sign-in in a new window of its own, and
// the redirect comes in the last (seen on a VM: windows 1001 and 1002 came
// from taps in the login, and the redirect failed to load in 1002, unseen).
// Such a window is watched for the same sign-in, for the page that started it.
TEST_F(CreateWindowTest, RedirectInAWindowTheLoginOpened) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched(
      {R"(attributes={"redirectPrefix":"http://localhost/boxnet/oauth2callback"})"}));
  WebViewMock* first_view = window_view_;
  WebPageBlink* first = KeepWindow();
  CloseRequestCounter first_closes;
  first->AddObserver(&first_closes);
  WebViewMock* second_view = nullptr;
  ASSERT_NO_FATAL_FAILURE(OpenFrom(first, &second_view));
  WebPageBlink* second = KeepWindow();
  WebViewMock* third_view = nullptr;
  ASSERT_NO_FATAL_FAILURE(OpenFrom(second, &third_view));
  // The window the login opened is no window property of anything either.
  EXPECT_THAT(app_->WindowProperties(), IsEmpty());
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);

  WebPageBlink* third = Window();
  CloseRequestCounter third_closes;
  third->AddObserver(&third_closes);
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"closed")")))
      .Times(0);
  EXPECT_CALL(*opener_view_,
              RunJavaScriptInAllFrames(AllOf(
                  HasSubstr(R"(state:"redirect")"),
                  HasSubstr(R"(url:"http://localhost/boxnet/oauth2callback?state=cloud&code=X")"))))
      .Times(1);
  third->LoadFailed("http://localhost/boxnet/oauth2callback?state=cloud&code=X", -102);
  // The sign-in is over: every window of it goes, after the engine's callback.
  EXPECT_CALL(*first_view, StopLoading()).Times(::testing::AtLeast(1));
  EXPECT_CALL(*second_view, StopLoading()).Times(::testing::AtLeast(1));
  EXPECT_CALL(*third_view, StopLoading()).Times(::testing::AtLeast(1));
  RunPending();
  EXPECT_EQ(first_closes.requests, 1);
  EXPECT_EQ(third_closes.requests, 1);

  // Once only: another window of it reaching the redirect is not told again.
  first->DidStartNavigation("http://localhost/boxnet/oauth2callback?code=Y", true);
  RunPending();
  first->RemoveObserver(&first_closes);
  third->RemoveObserver(&third_closes);
  // Going after the redirect is no "closed", for any of them.
  CloseWindow();
  CloseApp(kept_[1]);
  CloseApp(kept_[0]);
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);
}

// Closing the first window - the one the sign-in page opened, which the user
// may well swipe away - is no cancelled sign-in while the login goes on in
// another; the last one going without a redirect is.
TEST_F(CreateWindowTest, ClosedWhenTheLastWindowOfTheSignInGoes) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kWatch}));
  WebPageBlink* first = KeepWindow();
  WebViewMock* second_view = nullptr;
  ASSERT_NO_FATAL_FAILURE(OpenFrom(first, &second_view));
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);

  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"closed")")))
      .Times(0);
  CloseApp(kept_[0]);
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);

  // The window outlives the one it came from, and still reports.
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"redirect")")))
      .Times(0);
  Window()->DidStartNavigation("https://example.com/elsewhere", true);
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"closed")")))
      .Times(1);
  CloseWindow();
}

// Two sign-ins of one page (a second try while the first window is still
// open) are kept apart: each ends on its own.
TEST_F(CreateWindowTest, SignInsOfOnePageKeptApart) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kWatch}));
  KeepWindow();
  WebViewMock* second_view = nullptr;
  ASSERT_NO_FATAL_FAILURE(OpenFrom(opener_.get(), &second_view, {kWatch}));
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);

  // The first going, while the second is still open, is its own sign-in
  // cancelled.
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr(R"(state:"closed")")))
      .Times(1);
  CloseApp(kept_[0]);
  ::testing::Mock::VerifyAndClearExpectations(opener_view_);

  // The second carries on, and its redirect still comes through.
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(_)).Times(AnyNumber());
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(AllOf(
                                 HasSubstr(R"(state:"redirect")"),
                                 HasSubstr(R"(url:"https://example.com/cb?code=2")"))))
      .Times(1);
  Window()->DidStartNavigation("https://example.com/cb?code=2", true);
  RunPending();
  CloseWindow();
}

// A window from a page that is no sign-in window is no sign-in window.
TEST_F(CreateWindowTest, WindowOfAnUnwatchedWindowIsNotWatched) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({}));
  WebPageBlink* first = KeepWindow();
  EXPECT_CALL(*opener_view_, RunJavaScriptInAllFrames(HasSubstr("webOSOAuthWindow"))).Times(0);
  WebViewMock* second_view = nullptr;
  ASSERT_NO_FATAL_FAILURE(OpenFrom(first, &second_view));
  Window()->DidStartNavigation("https://example.com/cb?code=x", true);
  RunPending();
  CloseWindow();
}

// A sign-in window shows the provider's pages, which called the bus as the app
// when they got the service bridges: Google's login, in the Accounts app's
// window, could list the accounts (seen on a Q25). They get none - from the
// engine where it limits the APIs to the app's own documents, otherwise
// because WAM requests none for the window (SignInWindowRequests). The
// opener, the app's own page, keeps them - WAM tells it of the redirect there.
TEST_F(CreateWindowTest, SignInWindowGetsNoWebOSObjects) {
  std::vector<std::string> opener_has;
  std::vector<std::string> window_has;
  opener_ = std::make_unique<WebPageBlink>(
      wam::Url("file:///index.html"), *desc_, "{}",
      std::make_unique<ExtensionLogFactory>(&opener_has));
  opener_->Init();
  ASSERT_NE(opener_->CreateWindow(
                "about:blank",
                std::make_unique<ExtensionLogFactory>(&window_has), 0, {kWatch}),
            nullptr);
  ASSERT_NE(app_, nullptr);
  EXPECT_EQ(window_has, SignInWindowRequests(1));
  EXPECT_EQ(opener_has, kAppExtensions);
  CloseWindow();
}

// Once watched, the window's extensions are cleared only where the engine
// gives every document them, as a second line behind not requesting them.
// With the origin policy they stay: the engine keeps them from the provider's
// pages, and a clear would take them from the window's own load-error page.
TEST_F(CreateWindowTest, SignInWindowClearedOnlyWithoutThePolicy) {
  std::vector<std::string> window_has;
  int clears = 0;
  ASSERT_NE(opener_->CreateWindow(
                "about:blank",
                std::make_unique<ExtensionLogFactory>(&window_has, &clears), 0,
                {kWatch}),
            nullptr);
  ASSERT_NE(app_, nullptr);
#if defined(HAS_WEBOS_API_POLICY)
  EXPECT_EQ(clears, 0);
#else
  EXPECT_EQ(clears, 1);
#endif
  CloseWindow();
}

// Watched for a pattern instead of a prefix (Music's sign-in): the same.
TEST_F(CreateWindowTest, PatternSignInWindowGetsNoWebOSObjects) {
  std::vector<std::string> window_has;
  ASSERT_NE(opener_->CreateWindow(
                "about:blank",
                std::make_unique<ExtensionLogFactory>(&window_has), 0,
                {R"(attributes={"redirectPattern":"https://example\\.com/cb"})"}),
            nullptr);
  ASSERT_NE(app_, nullptr);
  EXPECT_EQ(window_has, SignInWindowRequests(1));
  CloseWindow();
}

// Any other window is the app's own (dashboards, popup alerts, a second card)
// and keeps them.
TEST_F(CreateWindowTest, OtherWindowsKeepTheWebOSObjects) {
  std::vector<std::string> window_has;
  ASSERT_NE(opener_->CreateWindow(
                "about:blank",
                std::make_unique<ExtensionLogFactory>(&window_has), 0,
                {R"(attributes={"window":"dashboard"})"}),
            nullptr);
  ASSERT_NE(app_, nullptr);
  EXPECT_EQ(window_has, kAppExtensions);
  CloseWindow();
}

// A window the provider's login opens (Box, for each step) is part of the
// sign-in and gets none either.
TEST_F(CreateWindowTest, WindowTheLoginOpenedGetsNoWebOSObjects) {
  ASSERT_NO_FATAL_FAILURE(OpenWatched({kWatch}));
  WebPageBlink* login = KeepWindow();
  std::vector<std::string> window_has;
  ASSERT_NE(login->CreateWindow(
                "about:blank",
                std::make_unique<ExtensionLogFactory>(&window_has), 0, {}),
            nullptr);
  ASSERT_NE(app_, nullptr);
  EXPECT_EQ(window_has, SignInWindowRequests(1));
  CloseWindow();
}

// The view is made anew after a renderer crash, which loads the extensions
// again (Init()): not for a sign-in window - also once the page that opened it
// has gone and the window is still open.
TEST_F(CreateWindowTest, SignInWindowGetsNoneAfterARendererCrash) {
  std::vector<std::string> window_has;
  ASSERT_NE(opener_->CreateWindow(
                "about:blank",
                std::make_unique<ExtensionLogFactory>(&window_has), 0, {kWatch}),
            nullptr);
  ASSERT_NE(app_, nullptr);
  Window()->RenderProcessCrashed();
  EXPECT_EQ(window_has, SignInWindowRequests(2));

  opener_.reset();
  Window()->RenderProcessCrashed();
  EXPECT_EQ(window_has, SignInWindowRequests(3));
  CloseWindow();
}

// sam killing an app takes the app's window.open() windows with it. A noWindow
// app's card is such a window (the Clock's main.html, opened by its headless
// page): left open, it outlived its app, and the next launch of the app put a
// second card beside it.
TEST_F(CreateWindowTest, KillingTheAppClosesItsWindows) {
  ASSERT_NO_FATAL_FAILURE(Open({}));
  WebPageBlink* parent_page = KeepWindow();
  WindowAppMock* parent = kept_.back();
  // Made the app itself: a launched app has sam's instance id.
  const std::string parent_id = "2fefbe44-8fa2-4af1-9f10-6637ad0767fc0";
  parent->SetInstanceId(parent_id);
  parent_page->SetInstanceId(parent_id);
  ASSERT_FALSE(WebAppManager::IsWindowOpenInstanceId(parent_id));

  ASSERT_NO_FATAL_FAILURE(Open({}));
  const std::string window_id = app_->InstanceId();
  ASSERT_TRUE(WebAppManager::IsWindowOpenInstanceId(window_id));
  ASSERT_EQ(WebAppManager::Instance()->FindAppByInstanceId(window_id), app_);

  EXPECT_TRUE(WebAppManager::Instance()->OnKillApp(parent->AppId(), parent_id,
                                                   false));
  EXPECT_EQ(WebAppManager::Instance()->FindAppByInstanceId(parent_id), nullptr);
  EXPECT_EQ(WebAppManager::Instance()->FindAppByInstanceId(window_id), nullptr);
  EXPECT_TRUE(app_->AttachedPage()->IsClosing());
}

// With another instance of the app running, whose a window is cannot be told
// (WAM keeps no opener): the windows stay.
TEST_F(CreateWindowTest, KillingOneOfTwoInstancesLeavesTheWindows) {
  const std::string ids[] = {"2fefbe44-8fa2-4af1-9f10-6637ad0767fc0",
                             "10d48cea-f904-4b8a-870d-d2d2b63fb56b0"};
  for (const std::string& id : ids) {
    ASSERT_NO_FATAL_FAILURE(Open({}));
    WebPageBlink* page = KeepWindow();
    kept_.back()->SetInstanceId(id);
    page->SetInstanceId(id);
  }
  ASSERT_NO_FATAL_FAILURE(Open({}));
  const std::string window_id = app_->InstanceId();

  EXPECT_TRUE(WebAppManager::Instance()->OnKillApp(app_->AppId(), ids[0],
                                                   false));
  EXPECT_EQ(WebAppManager::Instance()->FindAppByInstanceId(window_id), app_);
  EXPECT_FALSE(app_->AttachedPage()->IsClosing());
}

// The running lists posted to sam.
class ListRecordingServiceSender : public ServiceSender {
 public:
  explicit ListRecordingServiceSender(
      std::vector<std::vector<std::string>>* posts)
      : posts_(posts) {}
  void PostlistRunningApps(std::vector<ApplicationInfo>& apps) override {
    std::vector<std::string> ids;
    for (const ApplicationInfo& app : apps) {
      ids.push_back(app.instance_id_);
    }
    posts_->push_back(ids);
  }
  void PostWebProcessCreated(const std::string& /*app_id*/,
                             const std::string& /*instance_id*/,
                             uint32_t /*pid*/) override {}
  void ServiceCall(const std::string& /*url*/,
                   const std::string& /*payload*/,
                   const std::string& /*app_id*/) override {}
  void CloseApp(const std::string& /*id*/) override {}

 private:
  std::vector<std::vector<std::string>>* posts_;
};

class ListRecordingModules : public PlatformModuleFactoryImpl {
 public:
  explicit ListRecordingModules(std::vector<std::vector<std::string>>* posts)
      : posts_(posts) {}

 protected:
  std::unique_ptr<ServiceSender> CreateServiceSender() override {
    return std::make_unique<ListRecordingServiceSender>(posts_);
  }

 private:
  std::vector<std::vector<std::string>>* posts_;
};

// Makes launched apps' pages, posting the running list as it does so, as the
// engine does when a page's view starts (PostWebProcessCreated()).
class PostingPageFactory : public WindowAppFactoryManager {
 public:
  using WindowAppFactoryManager::WindowAppFactoryManager;
  WebPageBase* CreateWebPage(const std::string& /*win_type*/,
                             const wam::Url& url,
                             const ApplicationDescription& desc,
                             const std::string& /*app_type*/,
                             const std::string& launch_params) override {
    WebAppManager::Instance()->PostRunningAppList();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the app owns it
    auto* page = new WebPageBlink(url, desc, launch_params,
                                  std::make_unique<NewViewFactory>());
    page->Init();
    WebAppManager::Instance()->PostRunningAppList();
    return page;
  }
};

// Every running list posted while an app launches has the app in it. Missing
// from them, it was taken by sam for closed once the shell had reported the
// app in front: sam dropped the instance, and the next launch made another.
TEST_F(CreateWindowTest, LaunchedAppIsInEveryListPosted) {
  std::vector<std::vector<std::string>> posts;
  WebAppManager::Instance()->SetPlatformModules(
      std::make_unique<ListRecordingModules>(&posts));
  WebAppManager::Instance()->SetWebAppFactory(
      std::make_unique<PostingPageFactory>(&win_type_, &app_));

  const std::string id = "d4d5716a-dee1-4441-afae-6174a5db1f960";
  int err_code = 0;
  std::string err_msg;
  EXPECT_EQ(WebAppManager::Instance()->Launch(
                kAppDesc, R"({"instanceId":")" + id + R"("})",
                "com.webos.app.home", err_code, err_msg),
            id);
  ASSERT_NE(app_, nullptr);

  ASSERT_FALSE(posts.empty());
  for (const std::vector<std::string>& post : posts) {
    EXPECT_THAT(post, testing::Contains(id));
  }

  CloseWindow();
  WebAppManager::Instance()->SetPlatformModules(
      std::make_unique<PlatformModuleFactoryImpl>());
}

namespace {

// A renderer crash takes an app's page and the windows it opened together. The
// page is loaded again and opens its windows anew; a window reloaded on its own
// has no opener to work through (Email's old mail card stayed, blank, beside
// the new one).
class CrashWithAppTest : public CreateWindowTest {
 protected:
  static constexpr int kRenderer = 4242;

  // The app itself, and a window of it, loaded by these renderers.
  void OpenAppAndWindow(int app_pid, int window_pid) {
    ASSERT_NO_FATAL_FAILURE(OpenFrom(opener_.get(), &view_));
    Load(view_, app_pid);
    app_page_ = KeepWindow();
    kept_.back()->SetInstanceId(kAppInstance);
    app_page_->SetInstanceId(kAppInstance);

    ASSERT_NO_FATAL_FAILURE(OpenFrom(opener_.get(), &view_));
    Load(view_, window_pid);
    window_id_ = app_->InstanceId();
    ASSERT_TRUE(WebAppManager::IsWindowOpenInstanceId(window_id_));
  }

  void Load(WebViewMock* view, int pid) {
    EXPECT_CALL(*view, RenderProcessPid()).WillRepeatedly(Return(pid));
    static const std::string kUrl = "file:///index.html";
    EXPECT_CALL(*view, GetUrl()).WillRepeatedly(ReturnRef(kUrl));
    Window()->LoadFinished(kUrl);
  }

  // True when the crash closed the window, which deletes its app.
  bool CrashWindow() {
    Window()->RenderProcessCrashed();
    const bool closed =
        !WebAppManager::Instance()->FindAppByInstanceId(window_id_);
    if (closed) {
      app_ = nullptr;
    }
    return closed;
  }

  static constexpr char kAppInstance[] = "2fefbe44-8fa2-4af1-9f10-6637ad0767fc0";
  WebPageBlink* app_page_ = nullptr;
  // The view made last, also by a page recreating its own after a crash.
  WebViewMock* view_ = nullptr;
  std::string window_id_;
};

TEST_F(CrashWithAppTest, TheWindowIsClosed) {
  ASSERT_NO_FATAL_FAILURE(OpenAppAndWindow(kRenderer, kRenderer));
  app_page_->RenderProcessCrashed();
  EXPECT_TRUE(CrashWindow());
  EXPECT_EQ(WebAppManager::Instance()->FindAppByInstanceId(kAppInstance),
            kept_.back());
}

// The engine tells the pages of a renderer in no given order.
TEST_F(CrashWithAppTest, TheWindowIsClosedWhenToldFirst) {
  ASSERT_NO_FATAL_FAILURE(OpenAppAndWindow(kRenderer, kRenderer));
  EXPECT_TRUE(CrashWindow());
}

// Email's mail card: closing a window that is kept alive only hides it.
TEST_F(CrashWithAppTest, AKeepAliveWindowIsClosed) {
  ASSERT_NO_FATAL_FAILURE(OpenAppAndWindow(kRenderer, kRenderer));
  app_->SetKeepAlive(true);
  app_->SetHides();
  EXPECT_TRUE(CrashWindow());
}

// A sign-in window on the provider's site has a renderer of its own; the page
// that opened it is still there.
TEST_F(CrashWithAppTest, AWindowWithItsOwnRendererStays) {
  ASSERT_NO_FATAL_FAILURE(OpenAppAndWindow(kRenderer, kRenderer + 1));
  EXPECT_FALSE(CrashWindow());
}

// An app that keeps crashing is closed in the end. Closing its windows must
// not start the count again, and they go with it then too.
TEST_F(CrashWithAppTest, TheAppsCrashesStillCount) {
  // WebAppManager remembers the renderer of an app it closed.
  constexpr int kOther = kRenderer + 2;
  ASSERT_NO_FATAL_FAILURE(OpenAppAndWindow(kOther, kOther));
  WindowAppMock* parent = kept_.back();
  parent->SetForeground();

  app_page_->RenderProcessCrashed();
  ASSERT_EQ(WebAppManager::Instance()->FindAppByInstanceId(kAppInstance), parent);
  ASSERT_TRUE(CrashWindow());

  ASSERT_NO_FATAL_FAILURE(OpenFrom(opener_.get(), &view_));
  Load(view_, kOther);
  window_id_ = app_->InstanceId();

  app_page_->RenderProcessCrashed();
  ASSERT_EQ(WebAppManager::Instance()->FindAppByInstanceId(kAppInstance), nullptr);
  kept_.pop_back();
  EXPECT_TRUE(CrashWindow());
}

}  // namespace

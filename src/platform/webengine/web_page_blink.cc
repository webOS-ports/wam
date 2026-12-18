// Copyright (c) 2014-2021 LG Electronics, Inc.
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

#include "web_page_blink.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>

#include <glib.h>
#include <json/json.h>

#include "application_description.h"
#include "blink_web_process_manager.h"
#include "blink_web_view.h"
#include "log_manager.h"
#include "palm_system_blink.h"
#include "sound_notification.h"
#include "url.h"
#include "utils.h"
#include "window_types.h"
#include "web_app_manager_config.h"
#include "web_app_manager_tracer.h"
#include "web_app_manager_utils.h"
#include "web_app_manager.h"
#include "web_app_base.h"
#include "web_page_blink_observer.h"
#include "web_page_observer.h"
#include "web_view.h"
#include "web_view_factory.h"
#include "web_view_impl.h"

/**
 * Hide dirty implementation details from
 * public API
 */

static const int kExecuteCloseCallbackTimeOutMs = 10000;
static const int kReloadTimeoutMs = 60000;

namespace {

// Whether the web engine gives the webOS APIs (webOSSystem, PalmSystem, the
// service bridges) only to the application's own documents: file: URLs in
// its folder and in the folders added with AddWebOSApiAllowedDirectory().
// A sign-in provider's page, a remote page and a third-party iframe in the
// app's window then get none, whatever WAM requests for the view. Older
// engines give them to every document the view shows; WAM then keeps its
// narrower guard for sign-in windows (oauth_no_extensions_).
#if defined(HAS_WEBOS_API_POLICY)
constexpr bool kEngineLimitsWebOSApis = true;
#else
constexpr bool kEngineLimitsWebOSApis = false;
#endif

// Folders whose documents an application on the legacy frameworks shows in
// its own windows, besides its own folder:
//
//  - Enyo 1's pages for the windows it opens for the application: the
//    dashboard (enyo.Dashboard opens $palm-system/dashboard-window/
//    dashboard.html), which needs PalmSystem to draw the shell's look and
//    tell the shell how many layers it has, and the network alerts popup
//    ($enyo-lib/networkalerts/source/networkalerts.html), which launches
//    Settings through the service bridge. The engine compares paths as
//    written, and an application names the framework as enyo/0.10 or through
//    the enyo/1.0 link to it, from its build or (launched for debugging) its
//    source.
//  - The built-in applications: Enyo 1's CrossAppUI shows another
//    application's page in a frame of the application's window - the file
//    picker (com.palm.systemui), the people picker (com.palm.app.contacts),
//    the accounts library's account screens (whichever application a
//    template names) - and that page makes its service calls through its own
//    bridge. These are part of the image, not something installed later
//    (/media/cryptofs/apps), and the engine calls the bus as this
//    application whatever the page asks for, so such a page gets no more
//    than the application that shows it.
constexpr const char* kLegacyFrameworkWebOSApiFolders[] = {
    "/usr/palm/frameworks/enyo/0.10/framework/build/palm/system/dashboard-window",
    "/usr/palm/frameworks/enyo/0.10/framework/source/palm/system/dashboard-window",
    "/usr/palm/frameworks/enyo/0.10/framework/lib/networkalerts/source",
    "/usr/palm/frameworks/enyo/1.0/framework/build/palm/system/dashboard-window",
    "/usr/palm/frameworks/enyo/1.0/framework/source/palm/system/dashboard-window",
    "/usr/palm/frameworks/enyo/1.0/framework/lib/networkalerts/source",
    "/usr/palm/applications",
};

// The zoom factor applied to applications built against the frameworks this
// distribution carries for compatibility.
//
// Mojo and Enyo 1/2 applications are fixed-pixel layouts authored for the
// ~450 css px viewport of a Palm-era handset. They cannot adapt to the panel,
// so the panel is adapted to them: the device's configd value
// com.webos.surfacemanager.devicePixelRatio reaches this process as
// WAM_LEGACY_UI_ZOOM_FACTOR and is applied as a Blink page zoom, which reflows
// the document to panel/factor css px.
//
// Applications written against the web runtime as it stands get no zoom, and
// that is not merely a default - handing them the legacy viewport is what
// breaks them. Enact is resolution independent, but only in tiers: it picks a
// screen type from window.innerWidth/innerHeight and sets the root font size
// from it, and its smallest tier is 1280x720. On sargo the 450 px legacy
// viewport puts it on that tier at 16 px/rem, and a layout built for 1280 px
// overflows and clips. At native resolution it picks a tier that fits.
//
// This used to reach Blink as --force-device-scale-factor, which Chromium
// documents as TEST ONLY on Wayland and which is wrong on this stack:
// ozone/wayland applies the factor when converting the screen size to DIP, so
// the page is laid out at panel/factor css px and rasterised at the factor,
// but the Wayland buffer is allocated at the DIP size rather than the
// device-pixel size. Only the top-left 1/factor of the render reaches it, and
// SurfaceView.qml scales that undersized surface up to fill the output, which
// puts the factor back a second time - every application exactly `factor`
// times too large with its right-hand side and bottom cropped. Page zoom
// reaches the same layout by a route that never touches the surface.
double LegacyUiZoomFactor() {
  static const double factor = []() -> double {
    const std::string value = util::GetEnvVar("WAM_LEGACY_UI_ZOOM_FACTOR");
    if (value.empty())
      return 1.0;
    char* end = nullptr;
    const double parsed = std::strtod(value.c_str(), &end);
    // A partially numeric value is a mistake, not a scale; ignore it rather
    // than acting on whatever prefix happened to parse.
    if (end == value.c_str() || (end && *end != '\0') ||
        !std::isfinite(parsed) || parsed <= 0.0) {
      return 1.0;
    }
    return parsed;
  }();
  return factor;
}

// The webOS window attributes of a window.open() call: the JSON value of its
// "attributes=" feature, e.g. window.open(url, "", 'attributes={"window":
// "popupalert"}'). Blink hands features over as "key=value" strings.
//
// Only an object is used; anything else counts as no attributes, as JSON that
// does not parse already did. The strict parser accepts an array as a whole
// document ("attributes=[]"), and jsoncpp asserts - taking WebAppMgr down -
// when a member is looked up on one.
// |text| as the contents of a JavaScript string literal in double quotes.
std::string JsStringContents(const std::string& text) {
  std::string escaped;
  escaped.reserve(text.size() + 16);
  for (const char c : text) {
    switch (c) {
      case '\\': escaped += "\\\\"; break;
      case '"': escaped += "\\\""; break;
      case '\n': escaped += "\\n"; break;
      case '\r': escaped += "\\r"; break;
      default:
        // Drop control characters rather than emit a raw byte the parser may choke on.
        if (static_cast<unsigned char>(c) >= 0x20)
          escaped += c;
        break;
    }
  }
  return escaped;
}

// A redirect pattern is the page's own: it is kept short, and a url longer
// than any redirect is not tried against it. PCRE2 (under GRegex) keeps its
// backtracking off the stack and gives up at its match limit, so a pattern
// that backtracks badly fails to match rather than taking WebAppMgr down.
constexpr size_t kMaxRedirectPatternLength = 512;
constexpr size_t kMaxWatchedUrlLength = 8192;

// A redirect pattern, compiled to match from the start of a url without regard
// to case (it came through the lowercased features too); null if it is no
// pattern or too long to be one.
std::shared_ptr<GRegex> CompileRedirectPattern(const std::string& pattern) {
  if (pattern.empty() || pattern.size() > kMaxRedirectPatternLength ||
      pattern.find('\0') != std::string::npos) {
    return nullptr;
  }
  GError* error = nullptr;
  GRegex* regex = g_regex_new(
      pattern.c_str(),
      static_cast<GRegexCompileFlags>(G_REGEX_CASELESS | G_REGEX_ANCHORED |
                                      G_REGEX_RAW),
      static_cast<GRegexMatchFlags>(0), &error);
  if (!regex) {
    g_clear_error(&error);
    return nullptr;
  }
  return std::shared_ptr<GRegex>(regex, g_regex_unref);
}

bool MatchesRedirectPattern(GRegex* regex, const std::string& url) {
  if (url.size() > kMaxWatchedUrlLength) {
    return false;
  }
  GError* error = nullptr;
  const gboolean matched =
      g_regex_match_full(regex, url.data(), static_cast<gssize>(url.size()), 0,
                         static_cast<GRegexMatchFlags>(0), nullptr, &error);
  // The match limit reached is an error, and no match.
  g_clear_error(&error);
  return matched && !error;
}

// The prefix a sign-in window's redirect is watched for must be an http(s)
// url with a host, or a url of an app's own scheme with something after the
// "://" (Teams: msauth.com.microsoft.teams://auth). Anything else - the
// engine's other schemes, javascript:, a bare scheme - is no watch at all.
bool IsWatchableRedirectPrefix(const std::string& prefix) {
  for (const char* scheme : {"https://", "http://"}) {
    const size_t length = std::char_traits<char>::length(scheme);
    if (prefix.compare(0, length, scheme) == 0) {
      return prefix.size() > length && prefix[length] != '/';
    }
  }
  // An app's own scheme: RFC 3986 scheme characters, then "://" and more.
  const size_t separator = prefix.find("://");
  if (separator == std::string::npos || separator == 0 ||
      prefix.size() <= separator + 3 || prefix[separator + 3] == '/' ||
      !std::isalpha(static_cast<unsigned char>(prefix[0]))) {
    return false;
  }
  std::string scheme = prefix.substr(0, separator);
  if (!std::all_of(std::next(scheme.begin()), scheme.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '+' || c == '-' || c == '.';
      })) {
    return false;
  }
  std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  static const char* const engine_schemes[] = {
      "file", "about", "data", "blob", "javascript", "ws", "wss", "chrome",
      "filesystem", "view-source"};
  return std::none_of(std::begin(engine_schemes), std::end(engine_schemes),
                      [&scheme](const char* engine_scheme) {
                        return scheme == engine_scheme;
                      });
}

constexpr char kAttributesFeature[] = "attributes=";
constexpr size_t kAttributesFeatureLength = sizeof(kAttributesFeature) - 1;

Json::Value WindowAttributesFromFeatures(
    const std::vector<std::string>& additional_features) {
  Json::Value window_attributes(Json::objectValue);
  for (const std::string& feature : additional_features) {
    if (feature.compare(0, kAttributesFeatureLength, kAttributesFeature) != 0) {
      continue;
    }
    Json::Value value;
    if (util::StringToJson(feature.substr(kAttributesFeatureLength), value) &&
        value.isObject()) {
      window_attributes = std::move(value);
    } else {
      window_attributes = Json::Value(Json::objectValue);
    }
  }
  return window_attributes;
}

}  // namespace

class WebPageBlinkPrivate {
 public:
  explicit WebPageBlinkPrivate(WebPageBlink* page) : page_(page) {}

  ~WebPageBlinkPrivate() = default;

  WebPageBlink* page_;
  std::unique_ptr<WebView> page_view_;
  std::unique_ptr<PalmSystemBlink> palm_system_;
};

WebPageBlink::WebPageBlink(const wam::Url& url,
                           const ApplicationDescription& desc,
                           const std::string& launch_params,
                           std::unique_ptr<WebViewFactory> factory)
    : WebPageBase(url, desc, launch_params),
      page_private_(std::make_unique<WebPageBlinkPrivate>(this)),
      trust_level_(desc.TrustLevel()),
      factory_(std::move(factory)) {}

WebPageBlink::WebPageBlink(const wam::Url& url,
                           const ApplicationDescription& desc,
                           const std::string& launch_params)
    : WebPageBlink(url, desc, launch_params, nullptr) {}

WebPageBlink::~WebPageBlink() {
  if (dom_suspend_timer_.IsRunning()) {
    dom_suspend_timer_.Stop();
  }
  if (oauth_opener_) {
    WebPageBlink* opener = oauth_opener_;
    opener->ForgetWatchedWindow(this);
    // Closed by the user, or by its own script, before any redirect - and the
    // last window of its sign-in: the login may carry on in another one.
    if (!oauth_redirected_ && !opener->SignInOpen(oauth_sign_in_)) {
      opener->NotifyOAuthWindow("closed", "");
    }
  }
  for (WebPageBlink* window : oauth_windows_) {
    window->oauth_opener_ = nullptr;
  }
}

void WebPageBlink::Init() {
  page_private_->page_view_ = CreatePageView();
  page_private_->page_view_->SetDelegate(this);
  page_private_->page_view_->Initialize(
      app_desc_.Id() + std::to_string(app_desc_.GetDisplayAffinity()),
      app_desc_.FolderPath(), app_desc_.TrustLevel(),
      app_desc_.V8SnapshotPath(), app_desc_.V8ExtraFlags(),
      app_desc_.UseNativeScroll());
  AllowErrorPageWebOSApis();
  AllowLegacyFrameworkWebOSApis();
  SetViewportSize();
  ApplyPageZoomFactor();

  page_private_->page_view_->SetVisible(false);
  page_private_->page_view_->SetUserAgent(
      page_private_->page_view_->DefaultUserAgent() + " " +
      GetWebAppManagerConfig()->GetName());

  const std::string& privileged_plugin_path =
      util::GetEnvVar("PRIVILEGED_PLUGIN_PATH");
  if (!privileged_plugin_path.empty()) {
    page_private_->page_view_->AddAvailablePluginDir(privileged_plugin_path);
  }

  page_private_->page_view_->SetAllowFakeBoldText(false);

  // FIXME: It should be permitted for backward compatibility for a limited list
  // of legacy applications only.
  page_private_->page_view_->SetAllowRunningInsecureContent(true);
  page_private_->page_view_->SetAllowScriptsToCloseWindows(true);
  page_private_->page_view_->SetAllowUniversalAccessFromFileUrls(true);
  page_private_->page_view_->SetSuppressesIncrementalRendering(true);
  page_private_->page_view_->SetDisallowScrollbarsInMainFrame(true);
  page_private_->page_view_->SetDisallowScrollingInMainFrame(true);
  page_private_->page_view_->SetDoNotTrack(app_desc_.DoNotTrack());
  page_private_->page_view_->SetJavascriptCanOpenWindows(true);
  page_private_->page_view_->SetSupportsMultipleWindows(true);
  page_private_->page_view_->SetCSSNavigationEnabled(true);
  page_private_->page_view_->SetV8DateUseSystemLocaloffset(false);
  page_private_->page_view_->SetLocalStorageEnabled(true);
  page_private_->page_view_->SetShouldSuppressDialogs(true);
  SetDisallowScrolling(app_desc_.DisallowScrollingInMainFrame());

  if (app_desc_.NetworkStableTimeout().has_value() &&
      (app_desc_.NetworkStableTimeout().value() >= 0.0)) {
    page_private_->page_view_->SetNetworkStableTimeout(
        app_desc_.NetworkStableTimeout().value());
  }

  switch (app_desc_.GetThirdPartyCookiesPolicy()) {
    case ApplicationDescription::ThirdPartyCookiesPolicy::kAllow:
      page_private_->page_view_->SetAllowThirdPartyCookies(true);
      break;
    case ApplicationDescription::ThirdPartyCookiesPolicy::kDeny:
      page_private_->page_view_->SetAllowThirdPartyCookies(false);
      break;
    default:
      page_private_->page_view_->SetAllowThirdPartyCookies(
          !(util::GetEnvVar("WAM_DEFAULT_ALLOW_THIRD_PARTY_COOKIES") == "0"));
  }

  if (app_desc_.TrustLevel() == "trusted") {
    LOG_DEBUG("[%s] trustLevel : trusted; allow load local Resources",
              AppId().c_str());
    page_private_->page_view_->SetAllowLocalResourceLoad(true);
  }

  if (app_desc_.CustomSuspendDOMTime().has_value() &&
      app_desc_.CustomSuspendDOMTime().value() > SuspendDelay()) {
    if (app_desc_.CustomSuspendDOMTime().value() > MaxCustomSuspendDelay()) {
      custom_suspend_dom_time_ = MaxCustomSuspendDelay();
    } else {
      custom_suspend_dom_time_ = app_desc_.CustomSuspendDOMTime().value();
    }
    LOG_DEBUG("[%s] set customSuspendDOMTime : %d ms", AppId().c_str(),
              custom_suspend_dom_time_);
  }

  // Selected text is webOS yellow with black letters on it - the pair Mojo's
  // global-base.css set for every application of the era - rather than the
  // blue Blink picks on its own, which belongs to no part of this system. A
  // user stylesheet rather than anything per application: every web
  // application gets it.
  //
  // Marked important, which is the only way it reaches most of them. This is a
  // user style sheet, and in the cascade an ordinary author declaration beats
  // an ordinary user one - so every framework that states a colour of its own
  // overrode this, and between them they cover nearly everything on the
  // device: ten copies of Enyo's enyo.css, one per application, say #3297FD
  // blue, some applications inline the same rule in their index.html, and
  // Enact's main.css says green or white depending on its theme. An important
  // user declaration outranks all of them, which is what makes one rule here
  // enough. Mojo's own sheet already asks for this very yellow, so nothing of
  // the era is overruled by it.
  //
  // The engine's own default carries the same pair now, so this is belt and
  // braces: it covers a runtime built without that change.
  page_private_->page_view_->AddUserStyleSheet(
      "body { -webkit-user-select: none; } :focus { outline: none } "
      "::selection { background-color: #ffea58 !important; "
      "color: #000000 !important; }");
  page_private_->page_view_->SetBackgroundColor(29, 29, 29, 0xFF);

  SetDefaultFont(DefaultFont());

  std::string language;
  GetSystemLanguage(language);
  SetPreferredLanguages(language);
  page_private_->page_view_->SetAppId(
      AppId() + std::to_string(app_desc_.GetDisplayAffinity()));
  page_private_->page_view_->SetSecurityOrigin(
      GetIdentifierForSecurityOrigin());
  UpdateHardwareResolution();
  UpdateBoardType();
  UpdateDatabaseIdentifier();
  SetupStaticUserScripts();
  SetCustomPluginIfNeeded();
  SetCustomUserScript();
  page_private_->page_view_->SetAudioGuidanceOn(IsAccessibilityEnabled());
  UpdateBackHistoryAPIDisabled();
  page_private_->page_view_->SetUseUnlimitedMediaPolicy(
      app_desc_.UseUnlimitedMediaPolicy());
  page_private_->page_view_->SetEnableBackgroundRun(
      app_desc_.IsEnableBackgroundRun());

  page_private_->page_view_->SetUseVideoDecodeAccelerator(
      app_desc_.UseVideoDecodeAccelerator());

  page_private_->page_view_->UpdatePreferences();

  LoadExtension();
}

void* WebPageBlink::GetWebContents() {
  return static_cast<void*>(page_private_->page_view_->GetWebContents());
}

void WebPageBlink::HandleBrowserControlCommand(
    const std::string& command,
    const std::vector<std::string>& arguments) {
  HandleBrowserControlMessage(command, arguments);
}

void WebPageBlink::HandleBrowserControlFunction(
    const std::string& command,
    const std::vector<std::string>& arguments,
    std::string* result) {
  *result = HandleBrowserControlMessage(command, arguments);
}

std::string WebPageBlink::HandleBrowserControlMessage(
    const std::string& command,
    const std::vector<std::string>& arguments) {
  if (!page_private_->palm_system_) {
    return std::string();
  }
  return page_private_->palm_system_->HandleBrowserControlMessage(command,
                                                                  arguments);
}

bool WebPageBlink::CanGoBack() {
  return page_private_->page_view_->CanGoBack();
}

std::string WebPageBlink::Title() {
  return page_private_->page_view_->DocumentTitle();
}

void WebPageBlink::SetFocus(bool focus) {
  page_private_->page_view_->SetFocus(focus);
}

void WebPageBlink::LoadDefaultUrl() {
  page_private_->page_view_->LoadUrl(DefaultUrl().ToString());
}

int WebPageBlink::Progress() const {
  return page_private_->page_view_->Progress();
}

bool WebPageBlink::HasBeenShown() const {
  return has_been_shown_;
}

wam::Url WebPageBlink::Url() const {
  return wam::Url(page_private_->page_view_->GetUrl());
}

void WebPageBlink::SetPreferredLanguages(const std::string& language) {
  if (page_private_->palm_system_) {
    page_private_->palm_system_->SetLocale(language);
  }

#ifndef TARGET_DESKTOP
  // just set system language for accept-language for http header,
  // navigator.language, navigator.languages even window.languagechange event
  // too
  page_private_->page_view_->SetAcceptLanguages(language);
  page_private_->page_view_->UpdatePreferences();
#endif
}

void WebPageBlink::SetDefaultFont(const std::string& font) {
  page_private_->page_view_->SetStandardFontFamily(font);
  page_private_->page_view_->SetFixedFontFamily(font);
  page_private_->page_view_->SetSerifFontFamily(font);
  page_private_->page_view_->SetSansSerifFontFamily(font);
  page_private_->page_view_->SetCursiveFontFamily(font);
  page_private_->page_view_->SetFantasyFontFamily(font);
}

void WebPageBlink::ReloadDefaultPage() {
  // When WebProcess is crashed
  // not only default page reloading,
  // need to set WebProcess setting (especially the options not using Setting or
  // preference)

  LoadDefaultUrl();
}

void WebPageBlink::AllowErrorPageWebOSApis() {
  // loaderror.html reports the network state and opens Settings through
  // webOSSystem and the service bridge, in any window, a sign-in window
  // included. It is WAM's, not the app's: its folder (and the localized
  // copies under it, see LoadErrorPage()) counts as the app's own.
  const std::string& error_page = GetWebAppManagerConfig()->GetErrorPageUrl();
  if (error_page.empty()) {
    return;
  }
  const std::string path = util::UriToLocal(error_page);
  if (path.empty()) {
    return;
  }
  const std::string folder =
      std::filesystem::path(path).parent_path().string();
  if (!folder.empty()) {
    page_private_->page_view_->AddWebOSApiAllowedDirectory(folder);
  }
}

void WebPageBlink::AllowLegacyFrameworkWebOSApis() {
  // Only an application on the legacy frameworks opens these; the page of a
  // window.open()ed window is set up with its opener's description, so a
  // dashboard has the flag of the application that opened it.
  if (!app_desc_.UsesLegacyFramework()) {
    return;
  }
  for (const char* folder : kLegacyFrameworkWebOSApiFolders) {
    page_private_->page_view_->AddWebOSApiAllowedDirectory(folder);
  }
}

std::vector<std::string> WebPageBlink::GetErrorPagePath(
    const std::string& error_page) {
  const std::string& filepath = util::UriToLocal(error_page);
  if (filepath.empty()) {
    return std::vector<std::string>();
  }
  std::string language;
  GetSystemLanguage(language);

  return util::GetErrorPagePaths(filepath, language);
}

void WebPageBlink::ReloadFailedUrl() {
  LOG_INFO(MSGID_WAM_DEBUG, 2, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           "ReloadFailedUrl: '%s'",
           WebAppManagerUtils::UrlForLog(load_failed_url_).c_str());
  page_private_->page_view_->LoadUrl(load_failed_url_);
}

void WebPageBlink::LoadErrorPage(int error_code) {
  const std::string& errorpage = GetWebAppManagerConfig()->GetErrorPageUrl();
  if (!errorpage.empty()) {
    if (HasLoadErrorPolicy(false, error_code)) {
      // has loadErrorPolicy, do not show error page
      LOG_DEBUG(
          "[%s] has own policy for Error Page, do not load Error page; send "
          "webOSLoadError event; return",
          AppId().c_str());
      return;
    }

    // search order:
    // searchPath/resources/<language>/<script>/<region>/html/fileName
    // searchPath/resources/<language>/<region>/html/fileName
    // searchPath/resources/<language>/html/fileName
    // searchPath/resources/html/fileName
    // searchPath/fileName

    // exception :
    // locale : zh-Hant-HK, zh-Hant-TW
    // searchPath/resources/zh/Hant/HK/html/fileName
    // searchPath/resources/zh/Hant/TW/html/fileName
    // es-ES has resources/es/ES/html but QLocale::bcp47Name() returns es not
    // es-ES fr-CA, pt-PT has its own localization folder and
    // QLocale::bcp47Name() returns well

    const auto& paths = GetErrorPagePath(errorpage);
    auto found =
        std::find_if(std::cbegin(paths), std::cend(paths), util::DoesPathExist);

    // finally found something!
    if (found != paths.end()) {
      // re-create it as a proper URL, so WebKit can understand it
      is_load_error_page_start_ = true;
      wam::Url error_url = wam::Url::FromLocalFile(*found);
      if (error_url.ToString().empty()) {
        LOG_ERROR(MSGID_ERROR_ERROR, 1, PMLOGKS("PATH", errorpage.c_str()),
                  "Error during conversion %s to URI", found->c_str());
        return;
      }
      wam::Url::UrlQuery query;
      query.emplace_back("errorCode", std::to_string(error_code));
      if (!load_failed_url_.empty()) {
        query.emplace_back("failedUrl", load_failed_url_);
      }
      error_url.SetQuery(query);
      LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", AppId().c_str()),
               PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
               PMLOGKFV("PID", "%d", GetWebProcessPID()), "LoadErrorPage : %s",
               WebAppManagerUtils::UrlForLog(error_url.ToString()).c_str());
      page_private_->page_view_->LoadUrl(error_url.ToString());
    } else {
      LOG_ERROR(MSGID_ERROR_ERROR, 1, PMLOGKS("PATH", errorpage.c_str()),
                "Error loading error page");
    }
  }
}

void WebPageBlink::Reload() {
  page_private_->page_view_->Reload();
}

void WebPageBlink::LoadUrl(const std::string& url) {
  page_private_->page_view_->LoadUrl(url);
}

void WebPageBlink::SetLaunchParams(const std::string& params) {
  WebPageBase::SetLaunchParams(params);
  if (page_private_->palm_system_) {
    page_private_->palm_system_->SetLaunchParams(params);
  }
}

void WebPageBlink::SetUseLaunchOptimization(bool enabled, int delay_ms) {
  if (GetWebAppManagerConfig()->IsLaunchOptimizationEnabled()) {
    page_private_->page_view_->SetUseLaunchOptimization(enabled, delay_ms);
  }
}

void WebPageBlink::SetUseAccessibility(bool enabled) {
  page_private_->page_view_->SetUseAccessibility(enabled);
}

void WebPageBlink::SetAppPreloadHint(bool is_preload) {
  page_private_->page_view_->SetAppPreloadHint(is_preload);
}

void WebPageBlink::SuspendWebPageAll() {
  LOG_INFO(MSGID_SUSPEND_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "%s", __func__);

  page_private_->page_view_->SetVisible(false);
  if (is_suspended_ || enable_background_run_) {
    return;
  }

  if (!(util::GetEnvVar("WAM_KEEP_RTC_CONNECTIONS_ON_SUSPEND") == "1")) {
    // On sending applications to background, disconnect RTC
    page_private_->page_view_->DropAllPeerConnections(
        webos::DROP_PEER_CONNECTION_REASON_PAGE_HIDDEN);
  }

  SuspendWebPageMedia();

  // suspend painting
  // set visibility : hidden
  // set send to plugin about this visibility change
  // but NOT suspend DOM and JS Execution
  /* actually suspendWebPagePaintingAndJSExecution will do this again,
   * but this visibilitychange event and paint suspend should be done ASAP
   */
  page_private_->page_view_->SuspendPaintingAndSetVisibilityHidden();

  if (IsClosing()) {
    // In app closing scenario, loading about:blank and executing onclose
    // callback should be done For that, WebPage should be resume So, do not
    // suspend here
    LOG_INFO(MSGID_SUSPEND_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()),
             "InClosing; Don't start DOMSuspendTimer");
    return;
  }

  is_suspended_ = true;
  if (ShouldStopJSOnSuspend()) {
    dom_suspend_timer_.StartWithReceiver(
        custom_suspend_dom_time_ ? custom_suspend_dom_time_ : SuspendDelay(),
        this, &WebPageBlink::SuspendWebPagePaintingAndJSExecution);
  }
  LOG_INFO(
      MSGID_SUSPEND_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
      PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
      PMLOGKFV("PID", "%d", GetWebProcessPID()),
      "DomSuspendTimer(%dms) Started",
      custom_suspend_dom_time_ ? custom_suspend_dom_time_ : SuspendDelay());
}

void WebPageBlink::ResumeWebPageAll() {
  LOG_INFO(MSGID_RESUME_ALL, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "");
  // resume painting
  // Resume DOM and JS Execution
  // set visibility : visible (dispatch visibilitychange event)
  // set send to plugin about this visibility change
  if (ShouldStopJSOnSuspend()) {
    ResumeWebPagePaintingAndJSExecution();
  }
  ResumeWebPageMedia();
  page_private_->page_view_->SetVisible(true);
}

void WebPageBlink::SuspendWebPageMedia() {
  if (is_paused_ || enable_background_run_) {
    LOG_INFO(MSGID_SUSPEND_MEDIA, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()),
             "%s; Already paused; return", __func__);
    return;
  }

  page_private_->page_view_->SuspendWebPageMedia();
  is_paused_ = true;

  LOG_INFO(MSGID_SUSPEND_MEDIA, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "");
}

void WebPageBlink::ResumeWebPageMedia() {
  if (!is_paused_) {
    LOG_INFO(MSGID_RESUME_MEDIA, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()),
             "%s; Not paused; return", __func__);
    return;
  }

  // If there is a trouble while other app loading(loading fail or other
  // unexpected cases) Set use launching time optimization false. This function
  // call ensure that case.
  SetUseLaunchOptimization(false);

  page_private_->page_view_->ResumeWebPageMedia();
  is_paused_ = false;

  LOG_INFO(MSGID_RESUME_MEDIA, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "");
}

void WebPageBlink::SuspendWebPagePaintingAndJSExecution() {
  LOG_INFO(MSGID_SUSPEND_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "%s; is_suspended_ : %s",
           __func__, is_suspended_ ? "true" : "false; will be returned");
  if (dom_suspend_timer_.IsRunning()) {
    LOG_INFO(MSGID_SUSPEND_WEBPAGE_DELAYED, 3,
             PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()),
             "DomSuspendTimer Expired; suspend DOM");
    dom_suspend_timer_.Stop();
  }

  if (enable_background_run_) {
    return;
  }

  if (!is_suspended_) {
    return;
  }

  // if we haven't finished loading the page yet, wait until it is loaded before
  // suspending
  bool const is_loading = !HasBeenShown() && Progress() < 100;
  if (is_loading) {
    LOG_INFO(MSGID_SUSPEND_WEBPAGE, 4, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()),
             PMLOGKS("URL", WebAppManagerUtils::UrlForLog(Url().ToString()).c_str()),
             "Currently loading, Do not suspend, return");
    suspend_at_load_ = true;
  } else {
    page_private_->page_view_->SuspendPaintingAndSetVisibilityHidden();
    page_private_->page_view_->SuspendWebPageDOM();
    LOG_INFO(MSGID_SUSPEND_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()), "DONE");
  }
}

void WebPageBlink::ResumeWebPagePaintingAndJSExecution() {
  LOG_INFO(MSGID_RESUME_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "%s; is_suspended_ : %s ",
           __func__, is_suspended_ ? "true" : "false; nothing to resume");
  suspend_at_load_ = false;
  if (is_suspended_) {
    if (dom_suspend_timer_.IsRunning()) {
      LOG_INFO(MSGID_SUSPEND_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
               PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
               PMLOGKFV("PID", "%d", GetWebProcessPID()),
               "DomSuspendTimer canceled by Resume");
      dom_suspend_timer_.Stop();
      page_private_->page_view_->ResumePaintingAndSetVisibilityVisible();
    } else {
      page_private_->page_view_->ResumeWebPageDOM();
      page_private_->page_view_->ResumePaintingAndSetVisibilityVisible();
      LOG_INFO(MSGID_RESUME_WEBPAGE, 3, PMLOGKS("APP_ID", AppId().c_str()),
               PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
               PMLOGKFV("PID", "%d", GetWebProcessPID()), "DONE");
    }
    is_suspended_ = false;
  }
}

std::string WebPageBlink::EscapeData(const std::string& value) {
  std::string escaped_value = value;
  util::ReplaceSubstr(escaped_value, "\\", "\\\\");
  util::ReplaceSubstr(escaped_value, "'", "\\'");
  util::ReplaceSubstr(escaped_value, "\n", "\\n");
  util::ReplaceSubstr(escaped_value, "\r", "\\r");
  return escaped_value;
}

void WebPageBlink::UpdateExtensionData(const std::string& key,
                                       const std::string& value) {
  if (!page_private_->palm_system_->IsInitialized()) {
    LOG_WARNING(MSGID_PALMSYSTEM, 3, PMLOGKS("APP_ID", AppId().c_str()),
                PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
                PMLOGKFV("PID", "%d", GetWebProcessPID()),
                "webOSSystem is not initialized. key:%s, value:%s", key.c_str(),
                value.c_str());
    return;
  }
  std::string const event_js =
      "if (typeof(webOSSystem) != 'undefined') {"
      "  webOSSystem.updateInjectionData('" +
      EscapeData(key) + "', '" + EscapeData(value) +
      "');"
      "};";
  LOG_INFO(MSGID_PALMSYSTEM, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           "Update; key:%s; value:%s", key.c_str(), value.c_str());
  EvaluateJavaScript(event_js);
}

void WebPageBlink::HandleDeviceInfoChanged(const std::string& device_info) {
  if (!page_private_->palm_system_) {
    return;
  }

  if (device_info == "LocalCountry" || device_info == "SmartServiceCountry") {
    page_private_->palm_system_->SetCountry();
  }
}

void WebPageBlink::EvaluateJavaScript(const std::string& js_code) {
  page_private_->page_view_->RunJavaScript(js_code);
}

void WebPageBlink::EvaluateJavaScriptInAllFrames(const std::string& script,
                                                 const char* /*method*/) {
  page_private_->page_view_->RunJavaScriptInAllFrames(script);
}

void WebPageBlink::CleanResources() {
  WebPageBase::CleanResources();
  LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           "StopLoading and load about:blank");
  page_private_->page_view_->StopLoading();
  page_private_->page_view_->LoadUrl(std::string("about:blank"));
}

void WebPageBlink::Close() {
  ForEachObserver(observers_, &WebPageObserver::WebPageClosePageRequested);
}

void WebPageBlink::DidFirstFrameFocused() {
  LOG_DEBUG("[%s] render process frame focused for the first time",
            AppId().c_str());
  // App load is finished, set use launching time optimization false.
  // If Launch optimization had to be done late, use delayMsForLaunchOptmization
  if (app_desc_.DelayMsForLaunchOptimization().has_value()) {
    int const delay_ms = app_desc_.DelayMsForLaunchOptimization().value();
    SetUseLaunchOptimization(false, delay_ms);
  } else {
    SetUseLaunchOptimization(false);
  }
}

void WebPageBlink::DidDropAllPeerConnections() {}

void WebPageBlink::DidSwapCompositorFrame() {
  if (observer_) {
    observer_->DidSwapPageCompositorFrame();
  }
}

void WebPageBlink::DidResumeDOM() {
  if (observer_) {
    observer_->DidResumeDOM();
  }
}

void WebPageBlink::LoadFinished(const std::string& url) {
  SetLoadedWebProcessPID(GetWebProcessPID());
  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[FINISH ]%s",
           WebAppManagerUtils::UrlForLog(url).c_str());

  if (CleaningResources()) {
    LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()),
             "cleaningResources():true; (should be about:blank) emit "
             "'didDispatchUnload'");
    ForEachObserver(observers_, &WebPageObserver::DidDispatchUnload);
    return;
  }
  HandleLoadFinished();
}

void WebPageBlink::LoadStopped() {
  loading_url_.clear();
}

void WebPageBlink::DidStartNavigation(const std::string& url,
                                      bool is_in_main_frame) {
  loading_url_ = url;

  if (is_in_main_frame && CatchOAuthRedirect(url)) {
    return;
  }

  // moved from loadStarted
  has_close_callback_ = false;
  HandleLoadStarted();
  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[START %s]%s",
           is_in_main_frame ? "m" : "s",
           WebAppManagerUtils::UrlForLog(url).c_str());
}

void WebPageBlink::DidFinishNavigation(const std::string& url,
                                       bool is_in_main_frame) {
  // The url committed: where an HTTP redirect (30x) to the prefix shows.
  if (is_in_main_frame && CatchOAuthRedirect(url)) {
    return;
  }
  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[CONNECT]%s",
           WebAppManagerUtils::UrlForLog(url).c_str());

  // The zoom set in Init() is recorded against whatever the main frame held at
  // the time, which is not yet the application's url - HostZoomMap keys a
  // file:// document by its full spec, so a level set before the navigation
  // does not carry over to it. Set it again here, where the document has
  // committed but has not yet been painted, so the first frame is already at
  // the right scale.
  if (is_in_main_frame)
    ApplyPageZoomFactor();
}

double WebPageBlink::UiScaleFactor() const {
  // An explicit uiScale in appinfo.json wins; failing that, the framework the
  // entry document loads decides.
  return app_desc_.UiScale().value_or(
      app_desc_.UsesLegacyFramework() ? LegacyUiZoomFactor() : 1.0);
}

void WebPageBlink::ApplyPageZoomFactor() {
  if (!page_private_->page_view_)
    return;

  // Applied unconditionally rather than skipped when it comes out at 1:
  // HostZoomMap is keyed by host and shared across this process, so an
  // application that wants no zoom would otherwise inherit whatever a legacy
  // application on the same host left behind.
  page_private_->page_view_->SetZoomFactor(UiScaleFactor());
}

void WebPageBlink::LoadProgressChanged(double progress) {
  bool const process_ten_percent =
      std::abs(progress - 0.1f) < std::numeric_limits<float>::epsilon();
  if (!(loading_url_.empty() && process_ten_percent)) {
    // loading_url_ is empty then net didStartNavigation yet, default(initial)
    // progress : 0.1 so loading_url_ shouldn't be empty and greater than 0.1
    LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()), "[...%3d%%]%s",
             static_cast<int>(progress * 100.0),
             WebAppManagerUtils::UrlForLog(loading_url_).c_str());
  }
}

void WebPageBlink::LoadAborted(const std::string& url) {
  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[ABORTED]%s",
           WebAppManagerUtils::UrlForLog(url).c_str());

  // A sign-in window's redirect to an app's own scheme (msauth.<client>://
  // auth?code=...) is never loaded: the engine aborts it, and this is the only
  // place it is seen.
  if (CatchOAuthRedirect(url)) {
    return;
  }
  NotifyExternalProtocolNavigation(url);
}

// A navigation to a scheme the engine cannot load is aborted before any script can see
// it: location never changes, so the page has no way to observe the URL. That matters for
// native OAuth redirects -- an app signing in through window.open() gets its authorization
// code as msauth.<client>://auth?code=..., and losing it silently means sign-in can never
// complete. Legacy webOS learns about these through BrowserServer-atlas's
// actionData("oauthRedirect"); this is the LuneOS equivalent. Hand the URL to the page as a
// DOM event, and to its opener as well, since the window that started the sign-in is the
// one waiting for the code.
//
// Reaching the opener from here only works while both share a renderer: a provider's login
// page is another site, so the window usually runs in a process of its own and the opener's
// event and property are out of its reach (SecurityError). A sign-in window should therefore
// ask for its redirect to be watched (WatchRedirectFor), which tells the opener from WAM.
void WebPageBlink::NotifyExternalProtocolNavigation(const std::string& url) {
  static const char* engine_schemes[] = {
      "http:", "https:", "file:", "about:", "data:",
      "blob:", "ws:",    "wss:",  "chrome:"};
  if (url.empty() || url.find(':') == std::string::npos)
    return;
  for (const char* scheme : engine_schemes) {
    if (url.rfind(scheme, 0) == 0)
      return;
  }

  // The URL becomes a JavaScript string literal, so escape what would break out of it.
  const std::string escaped = JsStringContents(url);

  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[EXTPROTO]%s",
           WebAppManagerUtils::UrlForLog(url).c_str());

  EvaluateJavaScript(
      "(function(){var u=\"" + escaped + "\";"
      "var f=function(w){try{w.webOSExternalProtocolUrl=u;"
      "w.dispatchEvent(new CustomEvent('webOSExternalProtocol',"
      "{detail:{url:u}}));}catch(e){}};"
      "f(window);if(window.opener){f(window.opener);}})();");
}

// A sign-in page opens its provider's login with window.open() and waits for the redirect
// back with the authorization code. The page cannot see it there: the window is another
// origin, which the same-origin policy keeps the opener's script out of, and providers
// such as Tidal send Cross-Origin-Opener-Policy, which cuts the window off from its
// opener altogether (window.closed turns true while it is still open). Legacy webOS
// hosted the login in a BrowserServer view that reported every navigation to the app;
// this is the LuneOS equivalent. A window opened with
//   window.open(url, name, 'attributes={"redirectPrefix":"https://example.com/cb"}')
// is watched from here, outside both pages: once it starts loading a url beginning with
// the prefix - or, for an app's own scheme such as msauth.<client>://auth, which the engine
// cannot load, has that load aborted - the opener gets a 'webOSOAuthWindow' event with detail
// {state: "redirect", url} and the window closes. The opener is told "watching" when the
// window is made and "closed" when it goes without a redirect. Windows the login opens
// from there are part of the same sign-in (WatchRedirectAs): "closed" comes when the last
// of them goes, and when one reaches the redirect, the others close with it.
//
// Where no prefix can tell the redirect from the pages before it, the window is
// opened with a "redirectPattern" instead or as well: a PCRE pattern the url
// must match from its start. Spotify's developer dashboard is one: the page of
// an app just made is /dashboard/<its client id>, after /dashboard/create, and
// the dashboard goes there inside the page, which starts a navigation as well:
//   'attributes={"redirectPattern":"https://developer[.]spotify[.]com/dashboard/[0-9a-f]{32}([/?#]|$)"}'
// Window features are split at commas, spaces and "=", so a pattern has none.
// A pattern that does not compile is no watch, as an unwatchable prefix is.
void WebPageBlink::WatchRedirectFor(WebPageBlink* opener,
                                    const std::string& prefix,
                                    const std::string& pattern) {
  if (!opener || opener == this || (prefix.empty() && pattern.empty()) ||
      (!prefix.empty() && !IsWatchableRedirectPrefix(prefix))) {
    return;
  }
  std::shared_ptr<GRegex> regex;
  if (!pattern.empty() && !(regex = CompileRedirectPattern(pattern))) {
    return;
  }
  StartWatching(opener, prefix, std::move(regex), ++opener->oauth_last_sign_in_);
}

// A provider's login page can go on in a window of its own: Box's opens each
// step of its sign-in in a new window, and its redirect comes in the last one.
// That window is out of the opener's sight as much as the first was, so it is
// watched as well, for the same sign-in and on behalf of the same page.
void WebPageBlink::WatchRedirectAs(const WebPageBlink& window) {
  if (!window.oauth_opener_ || window.oauth_redirected_ ||
      window.oauth_opener_ == this) {
    return;
  }
  StartWatching(window.oauth_opener_, window.oauth_redirect_prefix_,
                window.oauth_redirect_pattern_, window.oauth_sign_in_);
}

void WebPageBlink::StartWatching(WebPageBlink* opener,
                                 const std::string& prefix,
                                 std::shared_ptr<GRegex> pattern,
                                 int sign_in) {
  if (oauth_opener_) {
    oauth_opener_->ForgetWatchedWindow(this);
  }
  oauth_opener_ = opener;
  oauth_redirect_prefix_ = prefix;
  oauth_redirect_pattern_ = std::move(pattern);
  oauth_redirected_ = false;
  oauth_sign_in_ = sign_in;
  opener->oauth_windows_.push_back(this);

  // The window shows the provider's pages, not the app's. Nothing in a
  // sign-in needs webOSSystem or the service bridges there - the redirect is
  // caught here and reported to the opener (NotifyOAuthWindow), which keeps
  // its own. An engine that limits the APIs to the app's own documents
  // already gives the provider's pages none. On an older one every page in
  // the window called the bus as the app: a sign-in page, or any script it
  // loads, could read the Accounts app's database, its key manager and its
  // accounts. There the window gets none at all (oauth_no_extensions_), its
  // load-error page included.
  if (!kEngineLimitsWebOSApis) {
    oauth_no_extensions_ = true;
    ClearExtensions();
  }

  opener->NotifyOAuthWindow("watching", "");
}

bool WebPageBlink::SignInOpen(int sign_in) const {
  return std::any_of(oauth_windows_.begin(), oauth_windows_.end(),
                     [sign_in](const WebPageBlink* window) {
                       return window->oauth_sign_in_ == sign_in;
                     });
}

// A sign-in window reaching its redirect, in its main frame - starting to load it, or
// having committed or failed to load it: the opener gets the url and the window goes
// before the redirect page can run (a provider's own web app would spend the
// authorization code on its own account). Once only.
//
// The window is stopped and closed only after the engine's callback this is called from
// has returned: stopping it there deletes the navigation the engine is still in the
// middle of, which it does not allow ("Check failed: is_safe_to_delete_" in
// navigation_request.cc, from LoadFailed on a device - WebAppMgr aborted).
bool WebPageBlink::CatchOAuthRedirect(const std::string& url) {
  // Without regard to case: the prefix came through the lowercased features.
  // The url handed on is the one loaded, its code as it was.
  if (!oauth_opener_ || oauth_redirected_ ||
      url.size() < oauth_redirect_prefix_.size() ||
      !std::equal(oauth_redirect_prefix_.begin(), oauth_redirect_prefix_.end(),
                  url.begin(), [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) ==
                           std::tolower(static_cast<unsigned char>(b));
                  }) ||
      (oauth_redirect_pattern_ &&
       !MatchesRedirectPattern(oauth_redirect_pattern_.get(), url))) {
    return false;
  }
  oauth_redirected_ = true;
  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[REDIRECT]%s",
           WebAppManagerUtils::UrlForLog(url).c_str());
  oauth_opener_->NotifyOAuthWindow("redirect", url);
  // The sign-in is over: its other windows go too, and are not "closed".
  for (WebPageBlink* window : oauth_opener_->oauth_windows_) {
    if (window != this && window->oauth_sign_in_ == oauth_sign_in_ &&
        !window->oauth_redirected_) {
      window->oauth_redirected_ = true;
      window->oauth_close_timer_.StartWithReceiver(
          0, window, &WebPageBlink::CloseAfterOAuthRedirect);
    }
  }
  oauth_close_timer_.StartWithReceiver(0, this,
                                       &WebPageBlink::CloseAfterOAuthRedirect);
  return true;
}

void WebPageBlink::CloseAfterOAuthRedirect() {
  page_private_->page_view_->StopLoading();
  Close();
}

void WebPageBlink::ForgetWatchedWindow(const WebPageBlink* window) {
  oauth_windows_.erase(
      std::remove(oauth_windows_.begin(), oauth_windows_.end(), window),
      oauth_windows_.end());
}

void WebPageBlink::NotifyOAuthWindow(const std::string& state,
                                     const std::string& url) {
  if (!page_private_->page_view_) {
    return;
  }
  // To every frame of the page: the window may have been opened from an
  // iframe - Accounts loads a sign-in page (cloud-auth, musicauth) in one -
  // and it is that frame that waits for the event.
  EvaluateJavaScriptInAllFrames(
      "(function(){var d={state:\"" + JsStringContents(state) + "\",url:\"" +
      JsStringContents(url) +
      "\"};try{if(d.state===\"redirect\"){window.webOSOAuthRedirectUrl=d.url;}"
      "window.dispatchEvent(new CustomEvent('webOSOAuthWindow',{detail:d}));"
      "}catch(e){}})();",
      "NotifyOAuthWindow");
}

void WebPageBlink::LoadFailed(const std::string& url, int err_code) {
  // A redirect to an address nothing answers on (http://localhost/... for some
  // providers) fails to load; it is the redirect all the same.
  if (CatchOAuthRedirect(url)) {
    return;
  }
  LOG_INFO(MSGID_LOAD, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "[FAILED ][%d]%s",
           err_code, WebAppManagerUtils::UrlForLog(url).c_str());

  ForEachObserver(observers_, &WebPageObserver::WebPageLoadFailed, err_code);

  if (err_code == -21 /*ERR_NETWORK_CHANGED*/) {
    LoadUrl(page_private_->page_view_->GetUrl());
    return;
  }

  load_failed_url_ = url;
  HandleLoadFailed(err_code);
}

void WebPageBlink::DidErrorPageLoadedFromNetErrorHelper() {
  did_error_page_loaded_from_net_error_helper_ = true;
}

void WebPageBlink::LoadVisuallyCommitted() {
  has_been_shown_ = true;
  ForEachObserver(observers_, &WebPageObserver::FirstFrameVisuallyCommitted);
}

void WebPageBlink::RenderProcessCreated(int pid) {
  PostWebProcessCreated(pid);
}

void WebPageBlink::TitleChanged(const std::string& /*title*/) {
  ForEachObserver(observers_, &WebPageObserver::TitleChanged);
}

void WebPageBlink::NavigationHistoryChanged() {
  ForEachObserver(observers_, &WebPageObserver::NavigationHistoryChanged);
}

void WebPageBlink::ForwardEvent(void* event) {
  page_private_->page_view_->ForwardWebOSEvent(static_cast<WebOSEvent*>(event));
}

void WebPageBlink::RecreateWebView() {
  LOG_INFO(MSGID_WEBPROC_CRASH, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           "recreateWebView; initialize WebPage");
  if (!custom_plugin_path_.empty()) {
    // check setCustomPluginIfNeeded logic
    // not to set duplicated plugin path, it compares custom_plugin_path_ and
    // new one
    custom_plugin_path_.clear();  // just make it init state
  }

  Init();
  ForEachObserver(observers_, &WebPageObserver::WebViewRecreated);

  if (!is_suspended_) {
    // Remove white screen while reloading contents due to the renderer crash
    // 1. Reset state to mark next paint for notification when FMP done.
    //    It will be used to make webview visible later.
    page_private_->page_view_->ResetStateToMarkNextPaint();
    // 2. Set VisibilityState as Launching
    //    It will be used later, WebViewImpl set RenderWidgetCompositor visible,
    //    and make it keep to render the contents.
    SetVisibilityState(
        WebPageBase::WebPageVisibilityState::kWebPageVisibilityStateLaunching);
  }

  is_suspended_ = false;
}

void WebPageBlink::SetVisible(bool visible) {
  page_private_->page_view_->SetVisible(visible);
}

void WebPageBlink::SetViewportSize() {
  const auto width_override = app_desc_.WidthOverride();
  const auto height_override = app_desc_.HeightOverride();
  if (width_override.has_value() && height_override.has_value()) {
    page_private_->page_view_->SetViewportSize(width_override.value(),
                                               height_override.value());
  }
}

void WebPageBlink::NotifyMemoryPressure(
    webos::WebViewBase::MemoryPressureLevel level) {
  page_private_->page_view_->NotifyMemoryPressure(level);
}

void WebPageBlink::RenderProcessCrashed() {
  LOG_INFO(MSGID_WEBPROC_CRASH, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "is_suspended_ : %s",
           is_suspended_ ? "true" : "false");
  if (IsClosing()) {
    LOG_INFO(MSGID_WEBPROC_CRASH, 3, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             PMLOGKFV("PID", "%d", GetWebProcessPID()), "In Closing; return");
    if (close_callback_timer_.IsRunning()) {
      close_callback_timer_.Stop();
    }

    ForEachObserver(observers_, &WebPageObserver::ClosingAppProcessDidCrashed);
    return;
  }

  page_private_->palm_system_->ResetInitialized();
  RecreateWebView();
  if (!ProcessCrashed()) {
    HandleForceDeleteWebPage();
  }
}

// functions from webappmanager2
std::unique_ptr<WebView> WebPageBlink::CreatePageView() {
  if (factory_) {
    return factory_->CreateWebView();
  }
  return std::make_unique<WebViewImpl>(std::make_unique<BlinkWebView>());
}

WebView* WebPageBlink::PageView() const {
  return page_private_->page_view_.get();
}

bool WebPageBlink::Inspectable() {
  return GetWebAppManagerConfig()->IsInspectorEnabled();
}

// webOSLaunch / webOSRelaunch event:
// webOSLaunch event should be fired after DOMContentLoaded, and contains the
// launch parameters as it's detail. webOSRelaunch event should be fired when an
// app that is already running is triggered from applicationManager/launch, and
// will also contain the launch parameters as it's detail.
// IF we fire webOSLaunch immediately at handleLoadFinished(), the document may
// receive it before it has parsed all of the scripts.

// We cannot setup a generic script at page creation, because we don't know the
// launch parameters at that time. So, at load start, we'll take care of adding
// a user script.  Once that script has been added, it does not need to be added
// again -- triggering a page reload will cause it to fire the event again.

// There are a few caveats here, though:
// 1- We don't want to make a separate HTML file just for this, so we use the C
// API for adding a UserScript 2- The QT API for adding a user script only
// accepts a URL to a file, not absolute code. 3- We can't call
// WKPageGroupAddUserScript with the same argument more than once unless we want
// duplicate code to run

// So, we clear out any userscripts that may have been set, add any userscript
// files (ie Tellurium) via the QT API, then add any other userscripts that we
// might want via the C API, and then proceed.

// IF any further userscripts are desired in the future, they should be added
// here.
void WebPageBlink::AddUserScript(const std::string& script) {
  page_private_->page_view_->AddUserScript(script);
}

void WebPageBlink::AddUserScriptUrl(const wam::Url& url) {
  if (!url.IsLocalFile()) {
    LOG_DEBUG(
        "WebPageBlink: Couldn't open '%s' as user script because only file:/// "
        "URLs are supported.",
        WebAppManagerUtils::UrlForLog(url.ToString()).c_str());
    return;
  }

  const std::string& path = url.ToLocalFile();
  const std::string& file_content = util::ReadFile(path);

  if (file_content.empty()) {
    LOG_DEBUG(
        "WebPageBlink: Couldn't open '%s' as user script due to error '%s'.",
        path.c_str(),
        std::error_code(errno, std::generic_category()).message().c_str());
    return;
  }
  page_private_->page_view_->AddUserScript(file_content);
}

void WebPageBlink::SetupStaticUserScripts() {
  page_private_->page_view_->ClearUserScripts();

  // PalmSystem's sound calls: webOSSystem comes with the web engine.
  page_private_->page_view_->AddUserScript(sound_notification::PageShim());

  // Load Tellurium test framework if available, as a UserScript
  const std::string& tellurium_nub_path = TelluriumNubPath();
  if (!tellurium_nub_path.empty()) {
    LOG_DEBUG("Loading tellurium nub at %s", tellurium_nub_path.c_str());
    AddUserScriptUrl(wam::Url::FromLocalFile(tellurium_nub_path));
  }
}

void WebPageBlink::CloseVkb() {}

bool WebPageBlink::IsInputMethodActive() const {
  return page_private_->page_view_->IsInputMethodActive();
}

void WebPageBlink::SetPageProperties() {
  if (app_desc_.IsTransparent()) {
    page_private_->page_view_->SetTransparentBackground(true);
  }

  // set inspectable
  if (app_desc_.IsInspectable() || Inspectable()) {
    LOG_DEBUG(
        "[%s] inspectable : true or 'debug_system_apps' mode; "
        "setInspectablePage(true)",
        AppId().c_str());
    page_private_->page_view_->SetInspectable(true);
    page_private_->page_view_->EnableInspectablePage();
  }

  SetTrustLevel(DefaultTrustLevel());
  page_private_->page_view_->UpdatePreferences();
}

void WebPageBlink::CreatePalmSystem(WebAppBase* app) {
  page_private_->palm_system_ = std::make_unique<PalmSystemBlink>(app);
  page_private_->palm_system_->SetLaunchParams(launch_params_);
}

std::string WebPageBlink::DefaultTrustLevel() const {
  return app_desc_.TrustLevel();
}

void WebPageBlink::LoadExtension() {
  if (oauth_no_extensions_) {
    // A sign-in window on an engine that gives every document the APIs,
    // also for its view recreated after a renderer crash (Init()). See
    // oauth_no_extensions_ in web_page_blink.h.
    return;
  }
  LOG_DEBUG("WebPageBlink::loadExtension(); Extension : webossystem");
  page_private_->page_view_->LoadExtension("webossystem");
  page_private_->page_view_->LoadExtension("webosservicebridge");
}

void WebPageBlink::ClearExtensions() {
  if (page_private_ && page_private_->page_view_) {
    page_private_->page_view_->ClearExtensions();
  }
}

void WebPageBlink::SetCustomPluginIfNeeded() {
  if (!app_desc_.UseCustomPlugin()) {
    return;
  }

  std::string custom_plugin_path = app_desc_.FolderPath();
  custom_plugin_path.append("/plugins");

  if (!util::DoesPathExist(custom_plugin_path)) {
    return;
  }
  if (custom_plugin_path_ == custom_plugin_path) {
    return;
  }

  custom_plugin_path_ = std::move(custom_plugin_path);
  LOG_INFO(MSGID_WAM_DEBUG, 4, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           PMLOGKS("CUSTOM_PLUGIN_PATH", custom_plugin_path_.c_str()), "%s",
           __func__);

  page_private_->page_view_->AddCustomPluginDir(custom_plugin_path_);
  page_private_->page_view_->AddAvailablePluginDir(custom_plugin_path_);
}

void WebPageBlink::SetDisallowScrolling(bool disallow) {
  page_private_->page_view_->SetDisallowScrollbarsInMainFrame(disallow);
  page_private_->page_view_->SetDisallowScrollingInMainFrame(disallow);
}

int WebPageBlink::RenderProcessPid() const {
  return page_private_->page_view_->RenderProcessPid();
}

void WebPageBlink::DidRunCloseCallback() {
  close_callback_timer_.Stop();
  LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           "WebPageBlink::didRunCloseCallback(); onclose callback done");
  ForEachObserver(observers_, &WebPageObserver::CloseCallbackExecuted);
}

void WebPageBlink::SetHasOnCloseCallback(bool has_close_callback) {
  has_close_callback_ = has_close_callback;
}

void WebPageBlink::ExecuteCloseCallback(bool forced) {
  std::string const forced_str = forced ? "forced" : "normal";
  std::string const script =
      "window.webOSSystem._onCloseWithNotify_('" + forced_str + "');";

  EvaluateJavaScript(script);

  close_callback_timer_.StartWithReceiver(kExecuteCloseCallbackTimeOutMs, this,
                                          &WebPageBlink::TimeoutCloseCallback);
}

void WebPageBlink::TimeoutCloseCallback() {
  close_callback_timer_.Stop();
  LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           "WebPageBlink::timeoutCloseCallback(); onclose callback Timeout");
  ForEachObserver(observers_, &WebPageObserver::TimeoutExecuteCloseCallback);
}

void WebPageBlink::SetFileAccessBlocked(bool blocked) {
  // TO_DO: Need to verify when shnapshot is ready.
  webos::WebViewBase::SetFileAccessBlocked(blocked);
}

void WebPageBlink::SetAdditionalContentsScale(float scale_x, float scale_y) {
  page_private_->page_view_->SetAdditionalContentsScale(scale_x, scale_y);
}

void WebPageBlink::UpdateHardwareResolution() {
  std::string hardware_width, hardware_height;
  GetDeviceInfo("HardwareScreenWidth", hardware_width);
  GetDeviceInfo("HardwareScreenHeight", hardware_height);
  int const width = util::StrToIntWithDefault(hardware_width, 0);
  int const height = util::StrToIntWithDefault(hardware_height, 0);
  page_private_->page_view_->SetHardwareResolution(width, height);
}

void WebPageBlink::UpdateBoardType() {
  std::string board_type;
  GetDeviceInfo("boardType", board_type);
  page_private_->page_view_->SetBoardType(board_type);
}

double WebPageBlink::DevicePixelRatio() const {
  float device_pixel_ratio = 1.0;

  int app_width = 0;
  int app_height = 0;
  if (app_desc_.WidthOverride().has_value()) {
    app_width = app_desc_.WidthOverride().value();
  } else {
    app_width = CurrentUiWidth();
  }
  if (app_desc_.HeightOverride().has_value()) {
    app_height = app_desc_.HeightOverride().value();
  } else {
    app_height = CurrentUiHeight();
  }
  if (app_width == 0 || app_height == 0) {
    return device_pixel_ratio;
  }

  int device_width = 0;
  int device_height = 0;
  std::string hardware_width, hardware_height;
  if (GetDeviceInfo("HardwareScreenWidth", hardware_width) &&
      GetDeviceInfo("HardwareScreenHeight", hardware_height)) {
    device_width = util::StrToIntWithDefault(hardware_width, 0);
    device_height = util::StrToIntWithDefault(hardware_height, 0);
  } else {
    device_width = CurrentUiWidth();
    device_height = CurrentUiHeight();
  }

  float const ratio_x =
      static_cast<float>(device_width) / static_cast<float>(app_width);
  float const ratio_y =
      static_cast<float>(device_height) / static_cast<float>(app_height);
  bool const ratios_are_equal =
      std::abs(ratio_x - ratio_y) < std::numeric_limits<float>::epsilon();
  if (!ratios_are_equal) {
    // device resolution : 5120x2160 (UHD 21:9 - D9)
    // - app resolution : 1280x720 ==> 4:3 (have to take 3)
    // - app resolution : 1920x1080 ==> 2.6:2 (have to take 2)
    device_pixel_ratio = (ratio_x < ratio_y) ? ratio_x : ratio_y;
  } else {
    // device resolution : 1920x1080
    // - app resolution : 1280x720 ==> 1.5:1.5
    // - app resolution : 1920x1080 ==> 1:1
    // device resolution : 3840x2160
    // - app resolution : 1280x720 ==> 3:3
    // - app resolution : 1920x1080 ==> 2:2
    device_pixel_ratio = ratio_x;
  }
  LOG_DEBUG(
      "[%s] WebPageBlink::devicePixelRatio(); devicePixelRatio : %f; "
      "deviceWidth : %d, deviceHeight : %d, appWidth : %d, appHeight : %d",
      AppId().c_str(), device_pixel_ratio, device_width, device_height,
      app_width, app_height);
  return device_pixel_ratio;
}

void WebPageBlink::UpdateDatabaseIdentifier() {
  page_private_->page_view_->SetDatabaseIdentifier(app_id_);
}

void WebPageBlink::SetInspectorEnable() {
  LOG_DEBUG("[%s] Inspector enable", AppId().c_str());
  page_private_->page_view_->SetInspectable(true);
  page_private_->page_view_->EnableInspectablePage();
}

void WebPageBlink::SetKeepAliveWebApp(bool keep_alive) {
  LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()), "setKeepAliveWebApp(%s)",
           keep_alive ? "true" : "false");
  page_private_->page_view_->SetKeepAliveWebApp(keep_alive);
  page_private_->page_view_->UpdatePreferences();
}

void WebPageBlink::SetLoadErrorPolicy(const std::string& policy) {
  load_error_policy_ = policy;
  if (!policy.compare("event")) {
    // policy : event
    has_custom_policy_for_error_page_ = true;
  } else if (!policy.compare("default")) {
    // policy : default, WAM and blink handle all load errors
    has_custom_policy_for_error_page_ = false;
  }
}

bool WebPageBlink::DecidePolicyForErrorPage(bool is_main_frame,
                                            int error_code,
                                            const std::string& url,
                                            const std::string& error_text) {
  LOG_INFO(MSGID_WAM_DEBUG, 8, PMLOGKS("APP_ID", AppId().c_str()),
           PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
           PMLOGKFV("PID", "%d", GetWebProcessPID()),
           PMLOGKFV("STATUS_CODE", "%d", error_code),
           PMLOGKS("URL", WebAppManagerUtils::UrlForLog(url).c_str()),
           PMLOGKS("TEXT", error_text.c_str()),
           PMLOGKS("MAIN_FRAME", is_main_frame ? "true" : "false"),
           PMLOGKS("RESPONSE_POLICY", is_main_frame ? "event" : "default"), "");

  // how to WAM3 handle this response
  ApplyPolicyForErrorPage(is_main_frame, url, error_code);

  // how to blink handle this response
  // ACR requirement : even if received error response from subframe(iframe)ACR
  // app should handle that as a error
  return has_custom_policy_for_error_page_;
}

bool WebPageBlink::AcceptsVideoCapture() {
  return app_desc_.AllowVideoCapture();
}

bool WebPageBlink::AcceptsAudioCapture() {
  return app_desc_.AllowAudioCapture();
}

void WebPageBlink::KeyboardVisibilityChanged(bool visible) {
  std::string const visible_str = visible ? "true" : "false";
  std::string const javascript =
      "console.log('[WAM] fires keyboardStateChange event : " + visible_str +
      "');"
      "    var keyboardStateEvent =new CustomEvent('keyboardStateChange', { "
      "detail: { 'visibility' : " +
      visible_str +
      " } });"
      "    keyboardStateEvent.visibility = " +
      visible_str +
      ";"
      "    if(document) document.dispatchEvent(keyboardStateEvent);";
  EvaluateJavaScript(javascript);
}

void WebPageBlink::UpdateIsLoadErrorPageFinish() {
  // If currently loading finished URL is not error page,
  // is_load_error_page_finish_ will be updated
  bool const was_error_page = is_load_error_page_finish_;
  WebPageBase::UpdateIsLoadErrorPageFinish();
  if (is_load_error_page_finish_) {
    LOG_INFO(MSGID_WAM_DEBUG, 2, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()),
             "Start reload timer");
    net_error_reload_timer_.Stop();
    net_error_reload_timer_.StartWithReceiver(kReloadTimeoutMs, this,
                                              &WebPageBlink::ReloadFailedUrl);
  } else if (was_error_page) {
    LOG_INFO(MSGID_WAM_DEBUG, 2, PMLOGKS("APP_ID", AppId().c_str()),
             PMLOGKS("INSTANCE_ID", InstanceId().c_str()), "Stop reload timer");
    net_error_reload_timer_.Stop();
  }

  if (TrustLevel().compare("trusted") &&
      was_error_page != is_load_error_page_finish_) {
    if (is_load_error_page_finish_) {
      LOG_DEBUG(
          "[%s] WebPageBlink::updateIsLoadErrorPageFinish(); "
          "is_load_error_page_finish_ : %s, set trustLevel : trusted to WAM "
          "and webOSSystem_injection",
          AppId().c_str(), is_load_error_page_finish_ ? "true" : "false");
      SetTrustLevel("trusted");
      UpdateExtensionData("trustLevel", "trusted");
    }
  } else {
    SetTrustLevel(DefaultTrustLevel());
    UpdateExtensionData("trustLevel", TrustLevel());
  }
}

void WebPageBlink::ActivateRendererCompositor() {
  page_private_->page_view_->ActivateRendererCompositor();
}

void WebPageBlink::DeactivateRendererCompositor() {
  page_private_->page_view_->DeactivateRendererCompositor();
}

void WebPageBlink::SetAudioGuidanceOn(bool on) {
  page_private_->page_view_->SetAudioGuidanceOn(on);
  page_private_->page_view_->UpdatePreferences();
}

void WebPageBlink::UpdateBackHistoryAPIDisabled() {
  page_private_->page_view_->SetBackHistoryAPIDisabled(
      app_desc_.BackHistoryAPIDisabled());
}

void WebPageBlink::SetVisibilityState(WebPageVisibilityState visibility_state) {
  page_private_->page_view_->SetVisibilityState(
      static_cast<webos::WebViewBase::WebPageVisibilityState>(
          visibility_state));
}

void WebPageBlink::SetObserver(WebPageBlinkObserver* observer) {
  observer_ = observer;
}

WebView* WebPageBlink::CreateWindow(
    const std::string& new_url,
    std::unique_ptr<WebViewFactory> dedicated_factory,
    int height,
    std::vector<std::string> additional_features) {
  auto new_app_desc = std::make_unique<ApplicationDescription>(app_desc_);

  const Json::Value window_attributes =
      WindowAttributesFromFeatures(additional_features);
  const std::string window = util::JsonAsString(window_attributes["window"]);

  // A sign-in window: its redirect is watched for (WatchRedirectFor), and the
  // prefix is no window property. The engine lowercases the whole features
  // string before it gets here, so "redirectPrefix" arrives as
  // "redirectprefix" (and the url in it lowercased).
  std::string redirect_prefix =
      util::JsonAsString(window_attributes["redirectPrefix"]);
  if (redirect_prefix.empty()) {
    redirect_prefix = util::JsonAsString(window_attributes["redirectprefix"]);
  }
  std::string redirect_pattern =
      util::JsonAsString(window_attributes["redirectPattern"]);
  if (redirect_pattern.empty()) {
    redirect_pattern = util::JsonAsString(window_attributes["redirectpattern"]);
  }

  if (window == "dashboard") {
    new_app_desc->SetDefaultWindowType("floating");
    // The shell draws the entry behind a dashboard - webOS 2.2.4's pill on a
    // phone, a row of the drop-down on a tablet - as it does behind a toast,
    // and legacy dashboards are written for that, with a transparent body.
    // The opener's description says opaque for nearly every application, and
    // the page then sits on WAM's #1D1D1D (Init), a dark slab over the bar.
    new_app_desc->SetTransparent(true);
  } else if (window == "popupalert") {
    new_app_desc->SetDefaultWindowType("system_ui");
    // The same for a popup alert: the shell draws its panel (rounded, inset
    // from the screen's edges) and the page goes on it. The Clock's alarm
    // page has a transparent body for that; on #1D1D1D it was a square slab
    // over the panel's corners.
    new_app_desc->SetTransparent(true);
  }

  // Create a new page, with a factory associated with the new content.
  wam::Url const new_wam_url(new_url);
  auto new_page = std::make_unique<WebPageBlink>(
      new_wam_url, *new_app_desc, "{}", std::move(dedicated_factory));
  // Only for an engine that gives every document the APIs (see
  // StartWatching). Decided before Init(), which would load the extensions:
  // a window opened on the provider's url gets its first page set up by the
  // engine before the watch below starts, and clearing them then left that
  // page with them (seen on a Q25: Google's sign-in kept PalmServiceBridge,
  // later pages had none).
  new_page->oauth_no_extensions_ =
      !kEngineLimitsWebOSApis &&
      (!redirect_prefix.empty() || !redirect_pattern.empty() ||
       oauth_no_extensions_);
  new_page->Init();
  const WebPageBlink* page = new_page.get();

  // Create a new webApp instance for this page.
  WebAppManager* web_app_mgr = WebAppManager::Instance();
  // Inherit the type the parent was actually launched with, falling back to
  // what appinfo.json asked for. It matters for exhibition (dock) mode: those
  // applications are typically "noWindow": true, so the window the user
  // actually sees is this one, and it has to carry the dock type too rather
  // than reverting to a card.
  //
  // A type named explicitly in the window.open attributes wins over both: a
  // dashboard or popup alert asks for its type on purpose, and inheriting
  // instead turned com.palm.systemui's dashboards (a system_ui application)
  // into system_ui windows the shell never lists in the notification area.
  std::string child_win_type =
      web_app_mgr->WindowTypeFromString(new_app_desc->DefaultWindowType());
  if (window.empty()) {
    const WebAppBase* parent_app = web_app_mgr->FindAppById(app_id_);
    if (parent_app && !parent_app->WindowType().empty()) {
      child_win_type = parent_app->WindowType();
    }
  }

  WebAppBase* new_web_app = web_app_mgr->CreateWindowForAppPage(
      child_win_type, std::move(new_app_desc), "{}", app_id_,
      std::move(new_page));
  if (!new_web_app) {
    // The page went with it. No view tells the engine that no window was
    // made, rather than handing it one that nothing owns.
    LOG_WARNING(MSGID_BAD_WINDOW_TYPE, 1,
                PMLOGKS("WINDOW_TYPE", child_win_type.c_str()),
                "No app for a window this page opened");
    return nullptr;
  }

  // The height window.open() asked for (enyo.windows.openPopup's, a popup
  // alert's) is in the page's own pixels, and the page is drawn zoomed by its
  // UI scale: the window is that much taller on the panel. Unscaled, the Q25
  // (1.6) cut the Clock's 110 px alarm popup to the title, its Snooze and
  // Dismiss buttons below the window's edge.
  if (height > 0) {
    const long scaled = std::lround(height * page->UiScaleFactor());
    new_web_app->Resize(CurrentUiWidth(),
                        static_cast<int>(std::max(1L, scaled)));
  }

  if (!redirect_prefix.empty() || !redirect_pattern.empty()) {
    const_cast<WebPageBlink*>(page)->WatchRedirectFor(this, redirect_prefix,
                                                      redirect_pattern);
  } else if (oauth_opener_) {
    // A sign-in window opening one of its own (see WatchRedirectAs).
    const_cast<WebPageBlink*>(page)->WatchRedirectAs(*this);
  }

  for (auto attr = window_attributes.begin(); attr != window_attributes.end();
       ++attr) {
    std::string const attr_key = attr.name();
    std::string attr_value = util::JsonAsString(*attr);

    if (attr_key == "redirectPrefix" || attr_key == "redirectprefix" ||
        attr_key == "redirectPattern" || attr_key == "redirectpattern") {
      continue;
    }
    // Lowercased with the rest of the features: the shell needs the real name.
    if (attr_key == "sound") {
      attr_value = sound_notification::ResolvePath(attr_value, app_desc_.FolderPath());
    }
    if (!attr_key.empty() && !attr_value.empty()) {
      new_web_app->SetWindowProperty("LuneOS_" + attr_key, attr_value);
    }
  }

  return page->PageView();
}

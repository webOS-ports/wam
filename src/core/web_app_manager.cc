// Copyright (c) 2008-2021 LG Electronics, Inc.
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

#include <cstdlib>

#include "web_app_manager.h"

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>

#include <json/value.h>
#include "webos/application_installation_handler.h"
#include "webos/public/runtime.h"

#include "application_description.h"
#include "device_info.h"
#include "log_manager.h"
#include "network_status_manager.h"
#include "platform_module_factory.h"
#include "service_sender.h"
#include "util/url.h"
#include "utils.h"
#include "web_app_manager_utils.h"
#include "web_app_base.h"
#include "web_app_factory_manager_impl.h"
#include "web_app_manager_config.h"
#include "web_app_manager_service.h"
#include "web_app_manager_tracer.h"
#include "web_page_base.h"
#include "web_process_manager.h"
#include "window_types.h"

static const int kContinuousReloadingLimit = 3;

WebAppManager* WebAppManager::Instance() {
  // Never destroyed: apps and pages still reach it while the process exits.
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static WebAppManager* const instance = new WebAppManager();
  return instance;
}

WebAppManager::WebAppManager()
    : network_status_manager_(std::make_unique<NetworkStatusManager>()) {}

WebAppManager::~WebAppManager() {
  if (device_info_) {
    device_info_->Terminate();
  }
}

void WebAppManager::NotifyMemoryPressure(
    webos::WebViewBase::MemoryPressureLevel level) const {
  std::list<const WebAppBase*> const app_list = RunningApps();
  for (const WebAppBase* app : app_list) {
    // Skip memory pressure handling on preloaded apps if chromium pressure is
    // critical (when system is on low or critical) because they will be killed
    // anyway
    if (app->IsActivated() &&
        (!app->Page()->IsPreload() ||
         level != webos::WebViewBase::MEMORY_PRESSURE_CRITICAL)) {
      app->Page()->NotifyMemoryPressure(level);
    } else {
      LOG_DEBUG(
          "Skipping memory pressure handler for"
          " instanceId(%s) appId(%s) isActivated(%d) isPreload(%d) Level(%d)",
          app->InstanceId().c_str(), app->AppId().c_str(), app->IsActivated(),
          app->Page()->IsPreload(), level);
    }
  }
}

void WebAppManager::SetPlatformModules(
    std::unique_ptr<PlatformModuleFactory> factory) {
  web_app_manager_config_ = factory->GetWebAppManagerConfig();
  service_sender_ = factory->GetServiceSender();
  web_process_manager_ = factory->GetWebProcessManager();
  device_info_ = factory->GetDeviceInfo();
  device_info_->Initialize();

  LoadEnvironmentVariable();
  std::string lang;
  if (device_info_->GetSystemLanguage(lang)) {
    webos::Runtime::GetInstance()->SetLocale(lang);
  }
}

void WebAppManager::SetWebAppFactory(
    std::unique_ptr<WebAppFactoryManager> factory) {
  web_app_factory_ = std::move(factory);
}

bool WebAppManager::Run() {
  LoadEnvironmentVariable();
  return true;
}

WebAppFactoryManager* WebAppManager::GetWebAppFactory() {
  return web_app_factory_ ? web_app_factory_.get()
                          : WebAppFactoryManagerImpl::Instance();
}

void WebAppManager::LoadEnvironmentVariable() {
  suspend_delay_ = web_app_manager_config_->GetSuspendDelayTime();
  max_custom_suspend_delay_ =
      web_app_manager_config_->GetMaxCustomSuspendDelayTime();
  web_app_manager_config_->PostInitConfiguration();
}

void WebAppManager::SetUiSize(int width, int height) {
  if (device_info_) {
    device_info_->SetDisplayWidth(width);
    device_info_->SetDisplayHeight(height);
  }
}

void WebAppManager::SetHardwareKeyboard(bool present,
                                       bool slider,
                                       const std::string& layout) {
  if (device_info_) {
    device_info_->SetHardwareKeyboard(present, slider, layout);
  }
}

int WebAppManager::CurrentUiWidth() const {
  int width = 0;
  if (device_info_) {
    device_info_->GetDisplayWidth(width);
  }
  return width;
}

int WebAppManager::CurrentUiHeight() const {
  int height = 0;
  if (device_info_) {
    device_info_->GetDisplayHeight(height);
  }
  return height;
}

bool WebAppManager::GetSystemLanguage(std::string& value) const {
  if (!device_info_) {
    return false;
  }
  return device_info_->GetSystemLanguage(value);
}

bool WebAppManager::GetDeviceInfo(const std::string& name,
                                  std::string& value) const {
  if (!device_info_) {
    return false;
  }
  return device_info_->GetDeviceInfo(name, value);
}

void WebAppManager::OnRelaunchApp(const std::string& instance_id,
                                  const std::string& app_id,
                                  const std::string& args,
                                  const std::string& launching_app_id) {
  PMTRACE_FUNCTION;

  WebAppBase* app = FindAppByInstanceId(instance_id);

  // Belt and braces for the same confusion: should a caller still aim a
  // relaunch at a window.open() child - an older sam, or a cached instance id
  // - act on the app it belongs to rather than on a page that has no window
  // of its own and would swallow the request.
  if (app && IsWindowOpenInstanceId(instance_id)) {
    WebAppBase* parent = FindAppById(app_id);
    if (parent && parent != app &&
        !IsWindowOpenInstanceId(parent->InstanceId())) {
      LOG_INFO(MSGID_APP_RELAUNCH, 3, PMLOGKS("APP_ID", app_id.c_str()),
               PMLOGKS("INSTANCE_ID", instance_id.c_str()),
               PMLOGKS("PARENT_INSTANCE_ID", parent->InstanceId().c_str()),
               "relaunch aimed at a window.open() page; using the parent app");
      app = parent;
    }
  }

  if (!app) {
    LOG_WARNING(MSGID_APP_RELAUNCH, 0,
                "Failed to relaunch due to no running app");
    return;
  }

  if (app->AppId() != app_id) {
    LOG_WARNING(MSGID_APP_RELAUNCH, 0,
                "Failed to relaunch due to no running app named %s",
                app_id.c_str());
  }

  // Do not relaunch when preload args is set
  // luna-send -n 1 luna://com.webos.applicationManager/launch '{"id":<AppId>
  // "preload":<PreloadState> }'
  Json::Value json = util::StringToJson(args);

  if (!json.isObject()) {
    LOG_WARNING(MSGID_APP_RELAUNCH, 0, "Failed to parse json args: '%s'",
                args.c_str());
    return;
  }

  // if this app is KeepAlive and window.close() was once and relaunch now no
  // matter preloaded, fastswitching, launch by launch API need to clear the
  // flag if it needs
  if (app->KeepAlive() && app->ClosePageRequested()) {
    app->SetClosePageRequested(false);
  }

  if (!json["preload"].isString() && !util::JsonAsBool(json["launchedHidden"])) {
    app->Relaunch(args, launching_app_id);
  } else {
    LOG_INFO(MSGID_WAM_DEBUG, 3, PMLOGKS("APP_ID", app->AppId().c_str()),
             PMLOGKS("INSTANCE_ID", instance_id.c_str()),
             PMLOGKFV("PID", "%d", app->Page()->GetWebProcessPID()),
             "Relaunch with preload option, ignore");
  }
}

bool WebAppManager::SetInspectorEnable(const std::string& app_id) const {
  const auto found = std::find_if(
      app_list_.begin(), app_list_.end(),
      [&](const WebAppBase* app) { return app_id == app->Page()->AppId(); });
  if (found == app_list_.end()) {
    return false;
  }
  LOG_DEBUG("[%s] setInspectorEnable", app_id.c_str());
  (*found)->Page()->SetInspectorEnable();
  return true;
}

bool WebAppManager::OnKillApp(const std::string& app_id,
                              const std::string& instance_id,
                              bool force) {
  WebAppBase* app = FindAppByInstanceId(instance_id);
  if (app == nullptr || (app->AppId() != app_id)) {
    LOG_INFO(MSGID_KILL_APP, 2, PMLOGKS("APP_ID", app_id.c_str()),
             PMLOGKS("INSTANCE_ID", instance_id.c_str()),
             "App doesn't exist; return");
    return false;
  }

  // The app's windows go with it. Left open, a noWindow app's card (the
  // Clock's main.html: a window.open() of its headless page) outlived its
  // app: sam had no instance for it, so the next launch started another, and
  // the card in front made sam think the new instance was up before it was.
  // Ids, not pointers: closing the app may already take a window down.
  const std::vector<std::string> windows = WindowsOnlyOpenedBy(app);

  if (force) {
    ForceCloseAppInternal(app);
  } else {
    CloseAppInternal(app);
  }

  for (const std::string& window_id : windows) {
    if (WebAppBase* window = FindAppByInstanceId(window_id)) {
      LOG_INFO(MSGID_KILL_APP, 3, PMLOGKS("APP_ID", app_id.c_str()),
               PMLOGKS("INSTANCE_ID", window_id.c_str()),
               PMLOGKS("PARENT_INSTANCE_ID", instance_id.c_str()),
               "closing a window of the killed app");
      if (force) {
        ForceCloseAppInternal(window);
      } else {
        CloseAppInternal(window);
      }
    }
  }
  return true;
}

std::vector<std::string> WebAppManager::WindowsOnlyOpenedBy(
    const WebAppBase* app) const {
  std::vector<std::string> windows;
  if (IsWindowOpenInstanceId(app->InstanceId())) {
    return windows;
  }
  for (const WebAppBase* other : app_list_) {
    if (other == app || other->AppId() != app->AppId()) {
      continue;
    }
    if (!IsWindowOpenInstanceId(other->InstanceId())) {
      // Another instance of the app: whose the windows are is not known
      // (WAM keeps no opener), so they stay.
      return {};
    }
    windows.push_back(other->InstanceId());
  }
  return windows;
}

bool WebAppManager::CrashedWithItsApp(const WebAppBase* window) const {
  if (!IsWindowOpenInstanceId(window->InstanceId()) || !window->Page()) {
    return false;
  }
  const uint32_t pid = window->Page()->LoadedWebProcessPID();
  if (pid == 0) {
    return false;
  }
  if (pid == closed_app_renderer_pid_) {
    return true;
  }
  return std::any_of(
      app_list_.begin(), app_list_.end(), [&](const WebAppBase* app) {
        return app->AppId() == window->AppId() &&
               !IsWindowOpenInstanceId(app->InstanceId()) && app->Page() &&
               app->Page()->LoadedWebProcessPID() == pid;
      });
}

bool WebAppManager::OnPauseApp(const std::string& instance_id) {
  if (WebAppBase* app = FindAppByInstanceId(instance_id)) {
    // although, name of the handler-function as well as the code it
    // contains are not consistent, according to the "pauseApp" Luna API
    // design, a "paused" application shall be just hidden by WAM
    app->HideWindow();
    return true;
  }

  LOG_INFO(MSGID_PAUSE_APP, 1, PMLOGKS("INSTANCE_ID", instance_id.c_str()),
           "Application not found.");
  return false;
}

std::list<const WebAppBase*> WebAppManager::RunningApps() const {
  return {app_list_.begin(), app_list_.end()};
}

std::list<const WebAppBase*> WebAppManager::RunningApps(uint32_t pid) const {
  std::list<const WebAppBase*> apps;
  std::copy_if(app_list_.begin(), app_list_.end(), std::back_inserter(apps),
               [pid](const WebAppBase* app) {
                 return app->Page()->GetWebProcessPID() == pid;
               });
  return apps;
}

WebAppBase* WebAppManager::OnLaunchUrl(
    const std::string& url,
    const std::string& win_type,
    std::unique_ptr<ApplicationDescription> app_desc,
    const std::string& instance_id,
    const std::string& args,
    const std::string& launching_app_id,
    int& err_code,
    std::string& err_msg) {
  PMTRACE_FUNCTION;

  // Making the page posts the running list to sam (PostWebProcessCreated(),
  // several times as its view starts), before the app is in it. sam takes an
  // instance missing from the list for closed unless it is still launching -
  // and the shell reporting the app in front (by another of its windows) ends
  // that early: sam dropped the new instance, and the next launch started a
  // second one, two Clock cards. Held until the app is listed, then posted.
  hold_running_app_posts_ = true;

  WebAppFactoryManager* factory = GetWebAppFactory();
  WebAppBase* app =
      factory->CreateWebApp(win_type, *app_desc, app_desc->SubType());

  if (!app) {
    hold_running_app_posts_ = false;
    err_code = kErrCodeLaunchappUnsupportedType;
    err_msg = kErrUnsupportedType;
    return nullptr;
  }

  WebPageBase* page = factory->CreateWebPage(win_type, wam::Url(url), *app_desc,
                                             app_desc->SubType(), args);

  // set use launching time optimization true while app loading.
  page->SetUseLaunchOptimization(true);

  // Support background running from the app config.
  // Currently we enable this feature for specific window types.
  if (win_type == kWtFloating || win_type == kWtCard ||
      win_type == kWtSystemUi) {
    page->SetEnableBackgroundRun(app_desc->IsEnableBackgroundRun());
  }

  app->SetAppDescription(std::move(app_desc));
  app->SetAppProperties(args);
  app->SetInstanceId(instance_id);
  app->SetLaunchingAppId(launching_app_id);
  if (web_app_manager_config_->IsCheckLaunchTimeEnabled()) {
    app->StartLaunchTimer();
  }
  app->SetDisplayFirstActivateTimeoutMs(
      app->GetAppDescription()->SplashDismissTimeoutMs());
  app->Attach(page);
  app->SetPreloadState(args);

  page->Load();
  WebPageAdded(page);

  app_list_.push_back(app);
  hold_running_app_posts_ = false;
  PostRunningAppList();

  if (app_version_.contains(app->GetAppDescription()->Id())) {
    if (app_version_[app->GetAppDescription()->Id()] !=
        app->GetAppDescription()->Version()) {
      app->SetNeedReload(true);
      app_version_[app->GetAppDescription()->Id()] =
          app->GetAppDescription()->Version();
    }
  } else {
    app_version_[app->GetAppDescription()->Id()] =
        app->GetAppDescription()->Version();
  }

  LOG_INFO(MSGID_START_LAUNCHURL, 3, PMLOGKS("APP_ID", app->AppId().c_str()),
           PMLOGKS("INSTANCE_ID", app->InstanceId().c_str()),
           PMLOGKFV("PID", "%d", app->Page()->GetWebProcessPID()), "");

  return app;
}

WebAppBase* WebAppManager::CreateWindowForAppPage(const std::string& win_type,
                                           std::unique_ptr<ApplicationDescription> app_desc,
                                           const std::string& args,
                                           const std::string& launching_app_id,
                                           std::unique_ptr<WebPageBase> new_page) {

  std::string const instance_id = GenerateInstanceId();
  std::string const app_desc_id = app_desc->Id();
  std::string const app_desc_version = app_desc->Version();

  WebAppFactoryManager* factory = GetWebAppFactory();
  WebAppBase* app =
      factory->CreateWebApp(win_type, *app_desc, app_desc->SubType());

  if (app) {
    // The app owns the page from here on (Attach() below).
    WebPageBase* page = new_page.release();

    // set use launching time optimization true while app loading.
    page->SetUseLaunchOptimization(true);

    if (win_type == kWtFloating || win_type == kWtCard)
      page->SetEnableBackgroundRun(app_desc->IsEnableBackgroundRun());

    app->SetAppDescription(std::move(app_desc));
    app->SetAppProperties(args);
    app->SetInstanceId(instance_id);
    // A launched page takes its instance id from the launch parameters; this
    // one was made with none ("{}"). Without it the page is not found as the
    // app's after a renderer crash (ProcessCrashed()), and deletes itself
    // while the app still owns it.
    page->SetInstanceId(instance_id);
    app->SetLaunchingAppId(launching_app_id);
    if (web_app_manager_config_->IsCheckLaunchTimeEnabled())
      app->StartLaunchTimer();
    app->Attach(page);
    app->SetPreloadState(args);

    page->Load();
    WebPageAdded(page);

    app_list_.push_back(app);

    if (app_version_.find(app_desc_id) != app_version_.end()) {
      if (app_version_[app_desc_id] != app_desc_version) {
        app->SetNeedReload(true);
        app_version_[app_desc_id] = app_desc_version;
      }
    } else {
      app_version_[app_desc_id] = app_desc_version;
    }
  }
  return app;
}

void WebAppManager::ForceCloseAppInternal(WebAppBase* app) {
  app->SetKeepAlive(false);
  CloseAppInternal(app);
}

void WebAppManager::CloseAppInternal(WebAppBase* app,
                                     bool ignore_clean_resource) {
  WebPageBase* page = app->Page();
  if (!page) {
    LOG_ERROR(MSGID_CLOSE_APP_INTERNAL, 2,
              PMLOGKS("APP_ID", app->AppId().c_str()),
              PMLOGKS("INSTANCE_ID", app->InstanceId().c_str()),
              "No page attached; return");
    return;
  }
  if (page->IsClosing()) {
    LOG_INFO(
        MSGID_CLOSE_APP_INTERNAL, 3, PMLOGKS("APP_ID", app->AppId().c_str()),
        PMLOGKS("INSTANCE_ID", app->InstanceId().c_str()),
        PMLOGKFV("PID", "%d", page->GetWebProcessPID()), "In Closing; return");
    return;
  }

  LOG_INFO(MSGID_CLOSE_APP_INTERNAL, 3, PMLOGKS("APP_ID", app->AppId().c_str()),
           PMLOGKS("INSTANCE_ID", app->InstanceId().c_str()),
           PMLOGKFV("PID", "%d", app->Page()->GetWebProcessPID()), "");
  if (app->KeepAlive() && app->HideWindow()) {
    return;
  }

  const std::string& type = app->GetAppDescription()->DefaultWindowType();
  AppDeleted(app);
  WebPageRemoved(app->Page());
  PostRunningAppList();
  last_crashed_app_ids_ = std::unordered_map<std::string, int>();

  // Set m_isClosing flag first, this flag will be checked in web page
  // suspending
  page->SetClosing(true);
  app->DeleteSurfaceGroup();
  // Do suspend WebPage
  if (type == "overlay") {
    app->Hide(true);
  } else {
    app->OnStageDeactivated();
  }

  if (ignore_clean_resource) {
    // app_list_ holds the apps without owning them: an app is deleted here or
    // deletes itself once its page has unloaded (WebAppBase::CloseWebApp()).
    delete app;  // NOLINT(cppcoreguidelines-owning-memory)
  } else {
    if (page->IsRegisteredCloseCallback()) {
      LOG_INFO(MSGID_CLOSE_APP_INTERNAL, 3,
               PMLOGKS("APP_ID", app->AppId().c_str()),
               PMLOGKS("INSTANCE_ID", app->InstanceId().c_str()),
               PMLOGKFV("PID", "%d", app->Page()->GetWebProcessPID()),
               "CloseCallback; execute");
      app->ExecuteCloseCallback();
    } else {
      LOG_INFO(MSGID_CLOSE_APP_INTERNAL, 3,
               PMLOGKS("APP_ID", app->AppId().c_str()),
               PMLOGKS("INSTANCE_ID", app->InstanceId().c_str()),
               PMLOGKFV("PID", "%d", app->Page()->GetWebProcessPID()),
               "NO CloseCallback; load about:blank");
      app->DispatchUnload();
    }
  }
}

bool WebAppManager::CloseAllApps(uint32_t pid) {
  AppList running_apps;

  std::copy_if(app_list_.begin(), app_list_.end(),
               std::back_inserter(running_apps), [&](const WebAppBase* app) {
                 return !pid ||
                        web_process_manager_->GetWebProcessPID(app) == pid;
               });

  AppList::iterator it = running_apps.begin();
  while (it != running_apps.end()) {
    WebAppBase* app = (*it);
    ForceCloseAppInternal(app);
    // closeAppInternal will cause the app pointed to to become invalid,
    // so remove it from the list so we don't act upon it after that
    it = running_apps.erase(it);
  }

  return running_apps.empty();
}

void WebAppManager::WebPageAdded(WebPageBase* page) {
  std::string app_id = page->AppId();

  auto found = find_if(app_page_map_.begin(), app_page_map_.end(),
                       [&](const auto& item) {
                         return (item.first == app_id) && (item.second == page);
                       });

  if (found == app_page_map_.end()) {
    app_page_map_.emplace(app_id, page);
  }
}

void WebAppManager::WebPageRemoved(const WebPageBase* page) {
  auto range = app_page_map_.equal_range(page->AppId());
  auto it = range.first;
  while (it != range.second) {
    if (it->second == page) {
      it = app_page_map_.erase(it);
    } else {
      it++;
    }
  }
}

WebAppBase* WebAppManager::FindAppById(const std::string& app_id) {
  const auto found = std::find_if(
      app_list_.begin(), app_list_.end(), [&](const WebAppBase* app) {
        return app->Page() && app->AppId() == app_id;
      });
  return found != app_list_.end() ? *found : nullptr;
}

WebAppBase* WebAppManager::FindAppByInstanceId(const std::string& instance_id) {
  const auto found = std::find_if(
      app_list_.begin(), app_list_.end(), [&](const WebAppBase* app) {
        return app->Page() && app->InstanceId() == instance_id;
      });
  return found != app_list_.end() ? *found : nullptr;
}

void WebAppManager::AppDeleted(const WebAppBase* app) {
  if (!app) {
    return;
  }

  app_list_.remove_if(
      [app](const WebAppBase* listed) { return listed == app; });
}

void WebAppManager::SetSystemLanguage(const std::string& language) {
  if (!device_info_) {
    return;
  }

  device_info_->SetSystemLanguage(language);

  webos::Runtime::GetInstance()->SetLocale(language);

  for (WebAppBase* app : app_list_) {
    app->SetPreferredLanguages(language);
  }

  LOG_DEBUG("New system language: %s", language.c_str());
}

void WebAppManager::SetDeviceInfo(const std::string& name,
                                  const std::string& value) {
  if (!device_info_) {
    return;
  }

  std::string old_value;
  if (device_info_->GetDeviceInfo(name, old_value) && (old_value == value)) {
    return;
  }

  device_info_->SetDeviceInfo(name, value);
  BroadcastWebAppMessage(WebAppMessageType::kDeviceInfoChanged, name);
  LOG_DEBUG("SetDeviceInfo %s; %s to %s", name.c_str(), old_value.c_str(),
            value.c_str());
}

void WebAppManager::BroadcastWebAppMessage(WebAppMessageType type,
                                           const std::string& message) {
  for (WebAppBase* app : app_list_) {
    app->HandleWebAppMessage(type, message);
  }
}

bool WebAppManager::ProcessCrashed(const std::string& app_id,
                                   const std::string& instance_id) {
  WebAppBase* app = FindAppByInstanceId(instance_id);
  if (!app) {
    return false;
  }

  // A window.open() window works through the page that opened it (Enyo's
  // windows share its enyo.application). Reloaded on its own, next to an app
  // page that starts afresh and opens its windows again, it stays blank.
  if (CrashedWithItsApp(app)) {
    LOG_INFO(MSGID_WEBPROC_CRASH, 2, PMLOGKS("APP_ID", app_id.c_str()),
             PMLOGKS("INSTANCE_ID", instance_id.c_str()),
             "crashed with its app's page; close window");
    // Closing an app clears the crash counts. This is part of the app's crash:
    // without its count an app that keeps crashing would never be closed.
    const std::unordered_map<std::string, int> crash_counts =
        last_crashed_app_ids_;
    // Kept alive, it would only be hidden.
    app->SetKeepAlive(false);
    CloseAppInternal(app, true);
    last_crashed_app_ids_ = crash_counts;
    return true;
  }

  if (app->IsWindowed()) {
    if (app->IsActivated()) {
      last_crashed_app_ids_[app->AppId()]++;
      int const reloading_limit = app->IsNormal() ? kContinuousReloadingLimit - 1
                                            : kContinuousReloadingLimit;

      if (last_crashed_app_ids_[app->AppId()] >= reloading_limit) {
        LOG_INFO(MSGID_WEBPROC_CRASH, 4, PMLOGKS("APP_ID", app_id.c_str()),
                 PMLOGKS("INSTANCE_ID", instance_id.c_str()),
                 PMLOGKS("InForeground", "true"),
                 PMLOGKS("Reloading limit", "Close app"), "");
        if (!IsWindowOpenInstanceId(instance_id)) {
          closed_app_renderer_pid_ = app->Page()->LoadedWebProcessPID();
        }
        CloseAppInternal(app, true);
      } else {
        LOG_INFO(MSGID_WEBPROC_CRASH, 4, PMLOGKS("APP_ID", app_id.c_str()),
                 PMLOGKS("INSTANCE_ID", instance_id.c_str()),
                 PMLOGKS("InForeground", "true"),
                 PMLOGKS("Reloading limit", "OK; Reload default page"), "");
        app->Page()->ReloadDefaultPage();
      }
    } else if (app->IsMinimized()) {
      LOG_INFO(MSGID_WEBPROC_CRASH, 3, PMLOGKS("APP_ID", app_id.c_str()),
               PMLOGKS("INSTANCE_ID", instance_id.c_str()),
               PMLOGKS("InBackground", "Will be Reloaded in Relaunch"), "");
      app->SetCrashState(true);
    }
  }
  return true;
}

std::string WebAppManager::WindowTypeFromString(const std::string& str) {
  if (str == "overlay") {
    return kWtOverlay;
  }
  if (str == "popup") {
    return kWtPopup;
  }
  if (str == "minimal") {
    return kWtMinimal;
  }
  if (str == "floating") {
    return kWtFloating;
  }
  if (str == "system_ui") {
    return kWtSystemUi;
  }
  if (str == "dock") {
    return kWtDock;
  }
  return kWtCard;
}

void WebAppManager::SetForceCloseApp(const std::string& app_id,
                                     const std::string& instance_id) {
  WebAppBase* app = FindAppByInstanceId(instance_id);
  if (!app) {
    return;
  }

  if (app->IsWindowed()) {
    if (app->KeepAlive() && app->GetHiddenWindow()) {
      ForceCloseAppInternal(app);
      LOG_INFO(MSGID_FORCE_CLOSE_KEEP_ALIVE_APP, 2,
               PMLOGKS("APP_ID", app_id.c_str()),
               PMLOGKS("INSTANCE_ID", instance_id.c_str()), "");
      return;
    }
  }

  app->SetForceClose();
}

/**
 * Launch an application (webApps only, not native).
 *
 * @param appId The application ID to launch.
 * @param params The call parameters.
 * @param the ID of the application performing the launch (can be nullptr).
 * @param errMsg The error message (will be empty if this call was successful).
 *
 * @todo: this should now be moved private and be protected...leaving it for now
 * as to not break stuff and make things slightly faster for intra-sysmgr
 * mainloop launches
 */

std::string WebAppManager::Launch(const std::string& app_desc_string,
                                  const std::string& params,
                                  const std::string& launching_app_id,
                                  int& err_code,
                                  std::string& err_msg) {
  PMTRACE_FUNCTION;

#if defined(__clang__)
  LOG_DEBUG("WAM compiled with clang - Start app");
#else
  // we can`t use __GNUC__ because of clang define this macros too
  LOG_DEBUG("WAM compiled with gcc - Start app");
#endif  // defined(__clang__)

  std::unique_ptr<ApplicationDescription> desc(
      ApplicationDescription::FromJsonString(app_desc_string.c_str()));
  if (!desc) {
    return std::string();
  }

  std::string url = desc->EntryPoint();
  std::string win_type = WindowTypeFromString(desc->DefaultWindowType());
  err_msg.erase();

  // Set displayAffinity (multi display support)
  Json::Value json = util::StringToJson(params);

  if (!json.isObject()) {
    LOG_WARNING(MSGID_APP_LAUNCH, 0, "Failed to parse params: '%s'",
                params.c_str());
    return std::string();
  }

  // Exhibition (dock) mode. The shell launches an application for the dock
  // with the parameters legacy webOS used, which the ported applications
  // still look for to pick their dock face. Give such a window a type of its
  // own so the shell can host it apart from the ordinary card stack, instead
  // of it also turning up as a card behind the exhibition display.
  if (util::JsonAsBool(json["dockMode"]) &&
      util::JsonAsString(json["windowType"]) == "dockModeWindow") {
    win_type = kWtDock;
  }

  const Json::Value& affinity = json["displayAffinity"];
  if (affinity.isInt()) {
    desc->SetDisplayAffinity(affinity.asInt());
  }

  std::string instance_id = util::JsonAsString(json["instanceId"]);

  // Replace entryPoint if launching from service worker
  if (json.isMember("sw_clients_openwindow")) {
    const auto& sw_clients_openwindow = json["sw_clients_openwindow"];
    if (sw_clients_openwindow.isString()) {
      url = sw_clients_openwindow.asString();
      LOG_DEBUG("[%s] service worker clients.openWindow(%s)",
                launching_app_id.c_str(), WebAppManagerUtils::UrlForLog(url).c_str());
    }
  }

  // Check if app is already running
  if (IsRunningApp(instance_id)) {
    OnRelaunchApp(instance_id, desc->Id(), params, launching_app_id);
  } else {
    // Run as a normal app
    if (!OnLaunchUrl(url, win_type, std::move(desc), instance_id, params,
                     launching_app_id, err_code, err_msg)) {
      return std::string();
    }
  }

  return instance_id;
}

bool WebAppManager::IsRunningApp(const std::string& id) {
  return std::any_of(
      app_list_.begin(), app_list_.end(),
      [&id](const WebAppBase* app) { return app->InstanceId() == id; });
}

std::vector<ApplicationInfo> WebAppManager::List(
    bool include_system_apps) const {
  std::vector<ApplicationInfo> list;

  std::list<const WebAppBase*> const running = RunningApps();
  for (const WebAppBase* app : running) {
    // A window.open() page is not a separately launchable instance of its
    // parent app, but it shares the parent's app id. Reporting it here made
    // it a second "running instance" of that app, and sam then resolved a
    // launch of the app id to this child - whose WebAppWindow has no platform
    // window, so SetWindowHostState() silently did nothing and the app could
    // never be brought forward.
    if (IsWindowOpenInstanceId(app->InstanceId())) {
      continue;
    }
    if (!app->AppId().empty() || include_system_apps) {
      uint32_t pid = web_process_manager_->GetWebProcessPID(app);
      list.emplace_back(app->InstanceId(), app->AppId(), pid);
    }
  }

  return list;
}

Json::Value WebAppManager::GetWebProcessProfiling() {
  return web_process_manager_->GetWebProcessProfiling();
}

void WebAppManager::CloseApp(const std::string& app_id) {
  if (service_sender_) {
    service_sender_->CloseApp(app_id);
  }
}

void WebAppManager::PostRunningAppList() {
  if (!service_sender_ || hold_running_app_posts_) {
    return;
  }

  std::vector<ApplicationInfo> apps = List(true);
  service_sender_->PostlistRunningApps(apps);
}

void WebAppManager::PostWebProcessCreated(const std::string& app_id,
                                          const std::string& instance_id,
                                          uint32_t pid) {
  if (!service_sender_) {
    return;
  }

  PostRunningAppList();

  if (!web_app_manager_config_->IsPostWebProcessCreatedDisabled()) {
    service_sender_->PostWebProcessCreated(app_id, instance_id, pid);
  }
}

uint32_t WebAppManager::GetWebProcessId(const std::string& app_id,
                                        const std::string& instance_id) {
  uint32_t pid = 0;
  WebAppBase const* app = FindAppByInstanceId(instance_id);

  if (app && app->AppId() == app_id && web_process_manager_) {
    pid = web_process_manager_->GetWebProcessPID(app);
  }

  return pid;
}

bool WebAppManager::IsWindowOpenInstanceId(const std::string& instance_id) {
  // from_chars() cannot throw, unlike stoi() which aborts WebAppMgr on a UUID
  // beginning with a hex letter. Requiring the whole string to be consumed
  // also rejects a UUID that merely starts with digits ("1000abcd-...").
  long long numeric_id = 0;
  const char* const end = instance_id.data() + instance_id.size();
  const auto [last, error] =
      std::from_chars(instance_id.data(), end, numeric_id);
  return !instance_id.empty() && error == std::errc() && last == end &&
         numeric_id >= 1000;
}

std::string WebAppManager::GenerateInstanceId() {
  static int next_process_id = 1000;
  std::ostringstream stream;
  stream << (next_process_id++);

  return stream.str();
}

void WebAppManager::SetAccessibilityEnabled(bool enabled) {
  if (is_accessibility_enabled_ == enabled) {
    return;
  }

  for (WebAppBase* app : app_list_) {
    // set audion guidance on/off on settings app
    if (app->Page()) {
      app->Page()->SetAudioGuidanceOn(enabled);
    }
    app->SetUseAccessibility(enabled);
  }

  is_accessibility_enabled_ = enabled;
}

void WebAppManager::SendEventToAllAppsAndAllFrames(
    const std::string& jsscript) const {
  for (const WebAppBase* app : app_list_) {
    if (app->Page()) {
      LOG_DEBUG("[%s] send event with %s", app->AppId().c_str(),
                jsscript.c_str());
      // to send all subFrame, use this function instead of
      // evaluateJavaScriptInAllFrames()
      app->Page()->EvaluateJavaScriptInAllFrames(jsscript);
    }
  }
}

void WebAppManager::ServiceCall(const std::string& url,
                                const std::string& payload,
                                const std::string& app_id) {
  if (service_sender_) {
    service_sender_->ServiceCall(url, payload, app_id);
  }
}

void WebAppManager::UpdateNetworkStatus(const Json::Value& object) {
  NetworkStatus status;
  status.FromJsonObject(object);

  webos::Runtime::GetInstance()->SetNetworkConnected(
      status.IsInternetConnectionAvailable());
  network_status_manager_->UpdateNetworkStatus(status);

  if (status.IsInternetConnectionAvailable()) {
    for (auto& page : app_page_map_) {
      if (page.second->IsLoadErrorPageFinish()) {
        LOG_INFO(MSGID_WAM_DEBUG, 2,
                 PMLOGKS("APP_ID", page.second->AppId().c_str()),
                 PMLOGKS("INSTANCE_ID", page.second->InstanceId().c_str()),
                 "Reload failed URL '%s' on restore connection",
                 WebAppManagerUtils::UrlForLog(page.second->FailedUrl()).c_str());
        page.second->LoadUrl(page.second->FailedUrl());
      }
    }
  }
}

// Pushed in by the compositor over com.palm.webappmanager/setOrientation.
//
// LunaSysMgr kept the same value - WebAppManager::m_orientation - and served
// PalmSystem.screenOrientation from it, so this restores the property legacy
// applications read rather than inventing one. Note that on its own it is not
// enough to make Enyo dispatch onWindowRotated: enyo.sendOrientationChange is
// bound to the window's resize event and only then compares the property
// against its own last value, so a page that is never resized never asks.
bool WebAppManager::SetOrientation(const std::string& orientation) {
  // The four names legacy webOS used. Anything else is dropped rather than
  // stored, so the property never reports something no application can read.
  if (orientation != "up" && orientation != "down" && orientation != "left" &&
      orientation != "right") {
    LOG_WARNING(MSGID_TYPE_ERROR, 1, PMLOGKS("ORIENTATION", orientation.c_str()),
                "Ignoring unknown orientation");
    return false;
  }

  // Already there is a success: the caller asked for a state the device is in.
  if (orientation_ == orientation) {
    return true;
  }

  orientation_ = orientation;

  // LunaSysMgr told the page through Mojo.screenOrientationChanged(), which
  // Enyo 1 defines but deliberately leaves empty - see the note in
  // compatibility/webosGesture.js. It is called anyway because the legacy
  // frameworks error out when the callback is missing rather than unused, and
  // because anything else listening for it now gets it.
  const std::string args = "\"" + orientation_ + "\"";
  for (const WebAppBase* app : app_list_) {
    if (!app->Page()) {
      continue;
    }
    // Before the callback, so anything reading the property from inside it
    // sees the orientation being announced rather than the previous one.
    //
    // This push is what makes the property change at all. webOSSystem hands
    // the page a snapshot of its values when the page is created and
    // PalmSystem.screenOrientation reads that snapshot, so without this an
    // application launched before the device was turned keeps reporting the
    // orientation it started in - and Enyo, which compares the property
    // against its own last value on every resize, never sees a difference.
    app->Page()->UpdateExtensionData("screenOrientation", orientation_);
    app->Page()->CallLegacyMojoCallback("screenOrientationChanged", args);
  }

  return true;
}

void WebAppManager::SetDisplayRotation(int degrees) {
  degrees %= 360;
  if (degrees < 0) {
    degrees += 360;
  }
  if (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270) {
    LOG_WARNING(MSGID_TYPE_ERROR, 0, "Ignoring display rotation %d", degrees);
    return;
  }
  if (display_rotation_ == degrees) {
    return;
  }
  LOG_INFO(MSGID_TYPE_ERROR, 0, "Display rotation %d -> %d", display_rotation_,
           degrees);
  display_rotation_ = degrees;
  for (WebAppBase* app : app_list_) {
    app->DisplayRotationChanged();
  }
}

bool WebAppManager::SetAppShownWhileDeactivated(
    const std::string& instance_id,
    const std::string& app_id,
    bool shown) {
  // Either identifier will do. The compositor's surface item carries an appId
  // and no instance id, so a shell has only the former to offer, while
  // everything else on this API addresses an instance.
  WebAppBase* app = nullptr;
  if (!instance_id.empty()) {
    app = FindAppByInstanceId(instance_id);
  } else if (!app_id.empty()) {
    app = FindAppById(app_id);
  }

  if (!app) {
    LOG_INFO(MSGID_WAM_DEBUG, 2, PMLOGKS("INSTANCE_ID", instance_id.c_str()),
             PMLOGKS("APP_ID", app_id.c_str()),
             "SetAppShownWhileDeactivated: application not found");
    return false;
  }

  app->SetShownWhileDeactivated(shown);
  return true;
}

bool WebAppManager::IsEnyoApp(const std::string& app_id) {
  WebAppBase const* app = FindAppById(app_id);
  if (!app) {
    return false;
  }

  // enyoVersion is the upstream marker and nothing on this distribution sets
  // it - every appinfo.json in the image leaves it empty - so on its own this
  // answered false for every application and webruntime was never told it had
  // an Enyo application in the foreground. The framework the entry document
  // actually loads is the honest test, and it also covers Mojo, which has no
  // marker of its own at all.
  const ApplicationDescription* app_desc = app->GetAppDescription();
  return !app_desc->EnyoVersion().empty() || app_desc->UsesLegacyFramework();
}

void WebAppManager::ClearBrowsingData(const int remove_browsing_data_mask) {
  web_process_manager_->ClearBrowsingData(remove_browsing_data_mask);
}

int WebAppManager::MaskForBrowsingDataType(const char* type) {
  return web_process_manager_->MaskForBrowsingDataType(type);
}

void WebAppManager::AppInstalled(const std::string& app_id) {
  LOG_INFO(MSGID_WAM_DEBUG, 0, "App installed; id=%s", app_id.c_str());
  auto p = webos::ApplicationInstallationHandler::GetInstance();
  if (p) {
    p->OnAppInstalled(app_id);
  }
}

void WebAppManager::AppRemoved(const std::string& app_id) {
  LOG_INFO(MSGID_WAM_DEBUG, 0, "App removed; id=%s", app_id.c_str());
  auto p = webos::ApplicationInstallationHandler::GetInstance();
  if (p) {
    p->OnAppRemoved(app_id);
  }
}

std::string WebAppManager::IdentifierForSecurityOrigin(
    const std::string& identifier) {
  std::string lowcase_identifier = identifier;
  std::transform(lowcase_identifier.begin(), lowcase_identifier.end(),
                 lowcase_identifier.begin(), tolower);

  if (lowcase_identifier != identifier) {
    LOG_WARNING(MSGID_APPID_HAS_UPPERCASE, 0,
                "Application id should not contain capital letters");
  }
  return (lowcase_identifier + webos::WebViewBase::kSecurityOriginPostfix);
}

void WebAppManager::SetNotifierEnabled(const std::string& app_id,
                                       bool enabled) {
  LOG_INFO(MSGID_SET_PERMISSION, 3, PMLOGKS("type", "notification"),
           PMLOGKS("app_id", app_id.c_str()),
           PMLOGKFV("enabled", "%d", enabled), "");
  web_process_manager_->SetNotifierEnabled(app_id, enabled);
}

std::map<std::string, std::string> WebAppManager::GetAppPermissions(
    const std::string& permission) {
  return web_process_manager_->GetAppPermissions(permission);
}

void WebAppManager::SetAppPermission(const std::string& app_id,
                                     const std::string& permission,
                                     const std::string& setting) {
  LOG_INFO(MSGID_SET_PERMISSION, 3, PMLOGKS("type", permission.c_str()),
           PMLOGKS("app_id", app_id.c_str()),
           PMLOGKS("setting", setting.c_str()), "changed in Settings");
  web_process_manager_->SetAppPermission(app_id, permission, setting);
}

void WebAppManager::ResetAppPermissions(const std::string& permission) {
  LOG_INFO(MSGID_SET_PERMISSION, 2, PMLOGKS("type", permission.c_str()),
           PMLOGKS("setting", "ask"), "reset for every app");
  web_process_manager_->ResetAppPermissions(permission);
}

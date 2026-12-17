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

#ifndef CORE_WEB_APP_MANAGER_H_
#define CORE_WEB_APP_MANAGER_H_

#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "webos/webview_base.h"

class ApplicationDescription;
class DeviceInfo;
class NetworkStatusManager;
class PlatformModuleFactory;
class ServiceSender;
class WebProcessManager;
class WebAppFactoryManager;
class WebAppManagerConfig;
class WebAppBase;
class WebPageBase;

namespace Json {
class Value;
}

class ApplicationInfo {
 public:
  ApplicationInfo(const std::string& in_instance_id,
                  const std::string& in_app_id,
                  const uint32_t& in_pid)
      : instance_id_(in_instance_id), app_id_(in_app_id), pid_(in_pid) {}
  ~ApplicationInfo() = default;

  std::string instance_id_;
  std::string app_id_;
  uint32_t pid_;
};

class WebAppManager {
 public:
  enum WebAppMessageType : std::uint8_t { kDeviceInfoChanged = 1 };

  static WebAppManager* Instance();

  bool GetSystemLanguage(std::string& value) const;
  bool GetDeviceInfo(const std::string& name, std::string& value) const;
  void BroadcastWebAppMessage(WebAppMessageType type,
                              const std::string& message);

  WebProcessManager* GetWebProcessManager() {
    return web_process_manager_.get();
  }

  virtual ~WebAppManager();

  void SetPlatformModules(std::unique_ptr<PlatformModuleFactory> factory);
  void SetWebAppFactory(std::unique_ptr<WebAppFactoryManager> factory);
  bool Run();

  std::list<const WebAppBase*> RunningApps() const;
  std::list<const WebAppBase*> RunningApps(uint32_t pid) const;
  // A page created by window.open() gets a purely numeric instance id counting
  // up from 1000 (GenerateInstanceId); everything else gets a UUID from SAM.
  // Such a page is not separately launchable - it belongs to its parent app.
  static bool IsWindowOpenInstanceId(const std::string& instance_id);

  WebAppBase* FindAppById(const std::string& app_id);
  WebAppBase* FindAppByInstanceId(const std::string& instance_id);
  // The window.open() windows that would be left without an app if |app|
  // went: its app's windows, when |app| is the only instance of that app.
  // Empty for a window.open() window itself.
  std::vector<std::string> WindowsOnlyOpenedBy(const WebAppBase* app) const;
  // Whether |window|, a window.open() window whose renderer has crashed, shared
  // that renderer with its app's own page.
  bool CrashedWithItsApp(const WebAppBase* window) const;

  std::string Launch(const std::string& app_desc_string,
                     const std::string& params,
                     const std::string& launching_app_id,
                     int& err_code,
                     std::string& err_msg);

  std::vector<ApplicationInfo> List(bool include_system_apps = false) const;

  Json::Value GetWebProcessProfiling();
  int CurrentUiWidth() const;
  int CurrentUiHeight() const;
  void SetUiSize(int width, int height);

  void SetActiveInstanceId(const std::string& id) { active_instance_id_ = id; }
  const std::string& GetActiveInstanceId() const { return active_instance_id_; }

  bool OnKillApp(const std::string& app_id,
                 const std::string& instance_id,
                 bool force = false);
  bool OnPauseApp(const std::string& instance_id);

  // The shell reporting whether a window it has just taken off the foreground
  // is still on screen. See WebAppBase::IsShownWhileDeactivated().
  bool SetAppShownWhileDeactivated(const std::string& instance_id,
                                   const std::string& app_id,
                                   bool shown);
  bool SetInspectorEnable(const std::string& app_id) const;

  void SetSystemLanguage(const std::string& language);
  void SetDeviceInfo(const std::string& name, const std::string& value);
  //! What the input method reports about the physical keyboard; see
  //! DeviceInfo::SetHardwareKeyboard().
  void SetHardwareKeyboard(bool present,
                           bool slider,
                           const std::string& layout);
  WebAppManagerConfig* Config() { return web_app_manager_config_.get(); }

  static std::string WindowTypeFromString(const std::string& str);

  bool CloseAllApps(uint32_t pid = 0);
  void SetForceCloseApp(const std::string& app_id,
                        const std::string& instance_id);

  int GetSuspendDelay() const { return suspend_delay_; }
  int GetMaxCustomSuspendDelay() const { return max_custom_suspend_delay_; }
  bool ProcessCrashed(const std::string& app_id,
                      const std::string& instance_id);

  void CloseAppInternal(WebAppBase* app, bool ignore_clean_resource = false);
  void ForceCloseAppInternal(WebAppBase* app);

  void WebPageAdded(WebPageBase* page);
  void WebPageRemoved(const WebPageBase* page);

  // Creates the app for a page a running app opened. The app takes the page;
  // if no app can be made (null is returned), the page is freed.
  WebAppBase* CreateWindowForAppPage(const std::string& win_type,
                              std::unique_ptr<ApplicationDescription> app_desc,
                              const std::string& args,
                              const std::string& launching_app_id,
                              std::unique_ptr<WebPageBase> new_page);

  void AppDeleted(const WebAppBase* app);
  void PostRunningAppList();
  static std::string GenerateInstanceId();

  bool IsAccessibilityEnabled() const { return is_accessibility_enabled_; }
  void SetAccessibilityEnabled(bool enabled);
  void PostWebProcessCreated(const std::string& app_id,
                             const std::string& instance_id,
                             uint32_t pid);
  uint32_t GetWebProcessId(const std::string& app_id,
                           const std::string& instance_id);
  void SendEventToAllAppsAndAllFrames(const std::string& jsscript) const;
  void ServiceCall(const std::string& url,
                   const std::string& payload,
                   const std::string& app_id);
  void UpdateNetworkStatus(const Json::Value& object);
  void NotifyMemoryPressure(
      webos::WebViewBase::MemoryPressureLevel level) const;

  bool IsEnyoApp(const std::string& app_id);

  // The orientation the shell is currently displaying, as one of the four
  // names legacy webOS used: "up", "down", "left" or "right". Pushed in by the
  // compositor; see SetOrientation().
  const std::string& Orientation() const { return orientation_; }
  // False when the value is not one of the four names, so the caller can be
  // told it was rejected rather than silently dropped.
  bool SetOrientation(const std::string& orientation);

  // How far the compositor rotates its output relative to the panel's native
  // scanout: 0, 90, 180 or 270. This is a property of how the panel is
  // mounted, not of how the device is being held - that is Orientation().
  // Taken from the same com.webos.surfacemanager.compositorGeometry value the
  // compositor itself applies, so the two can never disagree.
  int DisplayRotation() const { return display_rotation_; }
  void SetDisplayRotation(int degrees);

  void CloseApp(const std::string& app_id);

  void ClearBrowsingData(const int remove_browsing_data_mask);
  int MaskForBrowsingDataType(const char* type);

  static void AppInstalled(const std::string& app_id);
  static void AppRemoved(const std::string& app_id);

  static std::string IdentifierForSecurityOrigin(const std::string& identifier);

  // Set notification permissions recieved from system.
  void SetNotifierEnabled(const std::string& app_id, bool enabled);
  std::map<std::string, std::string> GetAppPermissions(
      const std::string& permission);
  void SetAppPermission(const std::string& app_id,
                        const std::string& permission,
                        const std::string& setting);
  void ResetAppPermissions(const std::string& permission);

 private:
  WebAppFactoryManager* GetWebAppFactory();
  void LoadEnvironmentVariable();

  WebAppBase* OnLaunchUrl(const std::string& url,
                          const std::string& win_type,
                          std::unique_ptr<ApplicationDescription> app_desc,
                          const std::string& instance_id,
                          const std::string& args,
                          const std::string& launching_app_id,
                          int& err_code,
                          std::string& err_msg);
  void OnRelaunchApp(const std::string& instance_id,
                     const std::string& app_id,
                     const std::string& args,
                     const std::string& launching_app_id);

  WebAppManager();

  typedef std::list<WebAppBase*> AppList;

  bool IsRunningApp(const std::string& id);

  // Mappings
  AppList app_list_;
  std::unordered_multimap<std::string, WebPageBase*> app_page_map_;

  std::string active_instance_id_;

  std::unique_ptr<ServiceSender> service_sender_;
  std::unique_ptr<WebProcessManager> web_process_manager_;
  std::unique_ptr<DeviceInfo> device_info_;
  std::unique_ptr<WebAppManagerConfig> web_app_manager_config_;
  std::unique_ptr<NetworkStatusManager> network_status_manager_;
  std::unique_ptr<WebAppFactoryManager> web_app_factory_;

  std::unordered_map<std::string, int> last_crashed_app_ids_;
  // The crashed renderer of an app that was closed for crashing too often.
  uint32_t closed_app_renderer_pid_ = 0;
  // While an app is being launched, until it is in app_list_ (OnLaunchUrl()).
  bool hold_running_app_posts_ = false;

  int suspend_delay_ = 0;
  int max_custom_suspend_delay_ = 0;

  std::map<std::string, std::string> app_version_;

  bool is_accessibility_enabled_ = false;
  std::string orientation_ = "up";
  int display_rotation_ = 0;
};

#endif  // CORE_WEB_APP_MANAGER_H_

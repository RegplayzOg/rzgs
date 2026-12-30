/**
 * @file src/system_tray.cpp
 * @brief Definitions for the system tray icon and notification system.
 */
// macros
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1

  #if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #include <accctrl.h>
    #include <aclapi.h>
    #define TRAY_ICON WEB_DIR "images/apollo.ico"
    #define TRAY_ICON_PLAYING WEB_DIR "images/apollo-playing.ico"
    #define TRAY_ICON_PAUSING WEB_DIR "images/apollo-pausing.ico"
    #define TRAY_ICON_LOCKED WEB_DIR "images/apollo-locked.ico"
  #elif defined(__linux__) || defined(linux) || defined(__linux)
    #define TRAY_ICON SUNSHINE_TRAY_PREFIX "-tray"
    #define TRAY_ICON_PLAYING SUNSHINE_TRAY_PREFIX "-playing"
    #define TRAY_ICON_PAUSING SUNSHINE_TRAY_PREFIX "-pausing"
    #define TRAY_ICON_LOCKED SUNSHINE_TRAY_PREFIX "-locked"
  #elif defined(__APPLE__) || defined(__MACH__)
    #define TRAY_ICON WEB_DIR "images/logo-apollo-16.png"
    #define TRAY_ICON_PLAYING WEB_DIR "images/apollo-playing-16.png"
    #define TRAY_ICON_PAUSING WEB_DIR "images/apollo-pausing-16.png"
    #define TRAY_ICON_LOCKED WEB_DIR "images/apollo-locked-16.png"
    #include <dispatch/dispatch.h>
  #endif

  #ifndef BOOST_PROCESS_VERSION
    #define BOOST_PROCESS_VERSION 1
  #endif

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <format>
  #include <future>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <set>
  #include <string>
  #include <thread>
  #include <utility>
  #include <vector>

  // lib includes
  #include <boost/filesystem.hpp>
  #include <boost/process/v1/environment.hpp>
  #include <tray/src/tray.h>

  // local includes
  #include "config.h"
  #include "confighttp.h"
  #include "display_device.h"
  #include "logging.h"
  #include "platform/common.h"
  #include "process.h"
  #include "src/entry_handler.h"

  #ifdef _WIN32
extern "C" {
  void tray_windows_on_wake(void (*cb)(void));
  int tray_windows_wake(void);
}
  #endif

using namespace std::literals;

// system_tray namespace
namespace system_tray {
  static std::atomic tray_initialized = false;

  // Threading variables for all platforms
  static std::thread tray_thread;
  static std::atomic tray_thread_running = false;
  static std::atomic tray_thread_should_exit = false;
  static std::mutex tray_thread_mutex;

  struct notification_t {
    std::string title;
    std::string text;
    const char *icon = nullptr;
    void (*cb)() = nullptr;
  };

  struct state_t {
    std::string app;
    bool paused = false;
    std::vector<std::pair<std::string, std::string>> devices;
    std::optional<notification_t> notification;
  };

  struct view_t {
    std::string status;
    std::string stop;
    std::optional<notification_t> notification;
    std::vector<struct tray_menu> menu;
  };

  static std::mutex state_mutex;
  static state_t state;
  static std::atomic refresh_pending = false;
  static std::unique_ptr<view_t> view;

  void tray_open_ui_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening UI from system tray"sv;
    launch_ui();
  }

  void
  tray_force_stop_cb(struct tray_menu *item) {
    BOOST_LOG(info) << "Force stop from system tray"sv;
    proc::proc.terminate();
  }

  void tray_reset_display_device_config_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Resetting display device config from system tray"sv;

    std::ignore = display_device::reset_persistence();
  }

  void tray_restart_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Restarting from system tray"sv;

    proc::proc.terminate();
    platf::restart();
  }

  void tray_quit_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Quitting from system tray"sv;

    proc::proc.terminate();

  #ifdef _WIN32
    // If we're running in a service, return a special status to
    // tell it to terminate too, otherwise it will just respawn us.
    if (GetConsoleWindow() == nullptr) {
      lifetime::exit_sunshine(ERROR_SHUTDOWN_IN_PROGRESS, true);
      return;
    }
  #endif

    lifetime::exit_sunshine(0, true);
  }

  // Tray menu
  static struct tray tray = {
    .icon = TRAY_ICON,
    .tooltip = PROJECT_NAME,
    .iconPathCount = 4,
    .allIconPaths = {TRAY_ICON, TRAY_ICON_LOCKED, TRAY_ICON_PLAYING, TRAY_ICON_PAUSING},
  };

  static std::string short_name(const std::string &name, int room = 28) {
    std::string result;
    size_t fits = 0;
    int used = 0;

    for (size_t at = 0; at < name.size();) {
      const auto lead = static_cast<unsigned char>(name[at]);
      const size_t length = lead < 0xC0 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
      used += length > 2 ? 2 : 1;
      if (used > room) {
        result.resize(fits);
        while (result.ends_with(' ')) {
          result.pop_back();
        }
        return result + "\u2026";
      }

      result += lead < 0x20 ? " "s : name.substr(at, length);
      if (used < room) {
        fits = result.size();
      }
      at += length;
    }

    return result;
  }

  static std::string connected_text(const std::string &name) {
    return (name.empty() || name == "ApolloDisplay" ? "A device"s : short_name(name)) + " is connected";
  }

  static std::string status_text(const state_t &now) {
    std::set<std::string> uuids;
    for (const auto &[uuid, name] : now.devices) {
      uuids.insert(uuid);
    }

    if (uuids.empty()) {
      return "Nobody is connected";
    }
    if (uuids.size() == 1) {
      return connected_text(now.devices.back().second);
    }
    return std::format("{} devices are connected", uuids.size());
  }

  static std::unique_ptr<view_t> build_view() {
    state_t now;
    {
      std::lock_guard lock {state_mutex};
      now = state;
      state.notification.reset();
    }

    auto next = std::make_unique<view_t>();
    next->status = status_text(now);
    next->notification = std::move(now.notification);

    next->menu.push_back({.text = "Open rzgs", .cb = tray_open_ui_cb});
    next->menu.push_back({.text = "-"});
    next->menu.push_back({.text = next->status.c_str(), .disabled = 1});
    if (!config::sunshine.hide_tray_controls) {
      if (!now.app.empty()) {
        next->stop = "Stop " + short_name(now.app);
        next->menu.push_back({.text = next->stop.c_str(), .cb = tray_force_stop_cb});
      }
      next->menu.push_back({.text = "-"});
  // Currently display device settings are only supported on Windows
  #ifdef _WIN32
      next->menu.push_back({.text = "Reset the screens", .cb = tray_reset_display_device_config_cb});
  #endif
      next->menu.push_back({.text = "Restart rzgs", .cb = tray_restart_cb});
      next->menu.push_back({.text = "Quit rzgs", .cb = tray_quit_cb});
    }
    next->menu.push_back({.text = nullptr});

    tray.icon = now.app.empty() ? TRAY_ICON : now.paused ? TRAY_ICON_PAUSING : TRAY_ICON_PLAYING;
    tray.menu = next->menu.data();
    tray.notification_title = next->notification ? next->notification->title.c_str() : nullptr;
    tray.notification_text = next->notification ? next->notification->text.c_str() : nullptr;
    tray.notification_icon = next->notification ? next->notification->icon : nullptr;
    tray.notification_cb = next->notification ? next->notification->cb : nullptr;

    return next;
  }

  static void refresh_tray() {
    auto next = build_view();
    tray_update(&tray);
    view = std::move(next);
  }

  #ifdef _WIN32
  static void on_wake() {
    if (tray_thread_should_exit) {
      EndMenu();
      return;
    }
    if (tray_initialized && refresh_pending.exchange(false)) {
      refresh_tray();
    }
  }
  #endif

  template<class Edit>
  static void change_state(Edit &&edit) {
    std::lock_guard lock {state_mutex};
    edit(state);
    if (!tray_initialized) {
      state.notification.reset();
      return;
    }

    if (!refresh_pending.exchange(true)) {
  #ifdef _WIN32
      if (!tray_windows_wake()) {
        refresh_pending = false;
      }
  #endif
    }
  }

  int init_tray() {
  #ifdef _WIN32
    // If we're running as SYSTEM, Explorer.exe will not have permission to open our thread handle
    // to monitor for thread termination. If Explorer fails to open our thread, our tray icon
    // will persist forever if we terminate unexpectedly. To avoid this, we will modify our thread
    // DACL to add an ACE that allows SYNCHRONIZE access to Everyone.
    {
      PACL old_dacl;
      PSECURITY_DESCRIPTOR sd;
      auto error = GetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_dacl, nullptr, &sd);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "GetSecurityInfo() failed: "sv << error;
        return 1;
      }

      auto free_sd = util::fail_guard([sd]() {
        LocalFree(sd);
      });

      SID_IDENTIFIER_AUTHORITY sid_authority = SECURITY_WORLD_SID_AUTHORITY;
      PSID world_sid;
      if (!AllocateAndInitializeSid(&sid_authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &world_sid)) {
        error = GetLastError();
        BOOST_LOG(warning) << "AllocateAndInitializeSid() failed: "sv << error;
        return 1;
      }

      auto free_sid = util::fail_guard([world_sid]() {
        FreeSid(world_sid);
      });

      EXPLICIT_ACCESS ea {};
      ea.grfAccessPermissions = SYNCHRONIZE;
      ea.grfAccessMode = GRANT_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.ptstrName = (LPSTR) world_sid;

      PACL new_dacl;
      error = SetEntriesInAcl(1, &ea, old_dacl, &new_dacl);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetEntriesInAcl() failed: "sv << error;
        return 1;
      }

      auto free_new_dacl = util::fail_guard([new_dacl]() {
        LocalFree(new_dacl);
      });

      error = SetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetSecurityInfo() failed: "sv << error;
        return 1;
      }
    }
  #endif

    view = build_view();
    if (tray_init(&tray) < 0) {
      BOOST_LOG(warning) << "Failed to create system tray"sv;
      return 1;
    }

    BOOST_LOG(info) << "System tray created"sv;
    refresh_pending = false;
    tray_initialized = true;
    refresh_tray();
    return 0;
  }

  int process_tray_events() {
    if (!tray_initialized) {
      return 1;
    }

    if (refresh_pending.exchange(false)) {
      refresh_tray();
    }

    // Process one iteration of the tray loop with non-blocking mode (0)
    if (const int result = tray_loop(0); result != 0) {
      BOOST_LOG(warning) << "System tray loop failed"sv;
      return result;
    }

    return 0;
  }

  int end_tray() {
    if (tray_initialized) {
      {
        std::lock_guard lock {state_mutex};
        tray_initialized = false;
      }
      tray_exit();
      view.reset();
    }
    return 0;
  }

  static notification_t opens_rzgs(std::string title, std::string text, const char *icon) {
    return {std::move(title), std::move(text), icon, []() {
              launch_ui();
            }};
  }

  void update_tray_playing(std::string app_name) {
    change_state([&](state_t &now) {
      now.app = app_name;
      now.paused = false;
      now.notification = opens_rzgs(short_name(app_name) + " started", "Ready to use", TRAY_ICON_PLAYING);
    });
  }

  void update_tray_pausing(std::string app_name) {
    change_state([&](state_t &now) {
      now.app = app_name;
      now.paused = true;
      now.notification = opens_rzgs("Stream paused", short_name(app_name) + " is still running", TRAY_ICON_PAUSING);
    });
  }

  void update_tray_stopped(std::string app_name) {
    change_state([&](state_t &now) {
      now.app.clear();
      now.paused = false;
      now.notification = opens_rzgs(short_name(app_name) + " stopped", "Nothing is running now", TRAY_ICON);
    });
  }

  void
  update_tray_launch_error(std::string app_name, int exit_code) {
    change_state([&](state_t &now) {
      now.notification = {
        std::format("{} closed too fast (code {})", short_name(app_name), exit_code),
        "Click to stop the stream",
        TRAY_ICON,
        []() {
          BOOST_LOG(info) << "Force stop from notification"sv;
          proc::proc.terminate();
        }
      };
    });
  }

  void update_tray_require_pin() {
    change_state([](state_t &now) {
      now.notification = {
        "New device wants to pair",
        "Click to type its PIN",
        TRAY_ICON_LOCKED,
        []() {
          launch_ui("/pin#PIN");
        }
      };
    });
  }

  void
  update_tray_paired(std::string device_name) {
    change_state([&](state_t &now) {
      now.notification = opens_rzgs((device_name.empty() ? "New device"s : short_name(device_name)) + " is paired", "Not your device? Click to open rzgs and remove it.", TRAY_ICON);
    });
  }

  void
  update_tray_client_connected(std::string client_name) {
    change_state([&](state_t &now) {
      now.paused = false;
      now.notification = opens_rzgs(connected_text(client_name), now.app.empty() ? "Click to open rzgs"s : short_name(now.app) + " is running", TRAY_ICON);
    });
  }

  void update_tray_device_joined(std::string uuid, std::string name) {
    change_state([&](state_t &now) {
      now.paused = false;
      now.devices.emplace_back(std::move(uuid), std::move(name));
    });
  }

  void update_tray_device_left(std::string uuid) {
    change_state([&](state_t &now) {
      const auto device = std::ranges::find(now.devices, uuid, &std::pair<std::string, std::string>::first);
      if (device != now.devices.end()) {
        now.devices.erase(device);
      }
    });
  }

  // Threading functions available on all platforms
  static void tray_thread_worker(std::promise<bool> started) {
    BOOST_LOG(info) << "System tray thread started"sv;

  #ifdef _WIN32
    // Wait for the shell to be initialized before registering the tray icon.
    // This ensures the tray icon works reliably after a logoff/logon cycle.
    bool waiting = false;
    while (GetShellWindow() == nullptr && !tray_thread_should_exit) {
      if (!waiting) {
        waiting = true;
        BOOST_LOG(info) << "The tray icon will show up when the desktop is ready"sv;
        started.set_value(true);
      }
      std::this_thread::sleep_for(200ms);
    }
    if (tray_thread_should_exit) {
      if (!waiting) {
        started.set_value(false);
      }
      tray_thread_running = false;
      return;
    }
    tray_windows_on_wake(on_wake);
  #else
    constexpr bool waiting = false;
  #endif

    // Initialize the tray in this thread
    const bool ready = init_tray() == 0;
    if (!waiting) {
      started.set_value(ready);
    }
    if (!ready) {
      BOOST_LOG(error) << "Failed to initialize tray in thread"sv;
      tray_thread_running = false;
      return;
    }

    // Main tray event loop
    while (!tray_thread_should_exit) {
  #ifdef _WIN32
      if (tray_loop(1) != 0) {
        BOOST_LOG(warning) << "Tray event processing failed in thread"sv;
        break;
      }
  #else
      if (process_tray_events() != 0) {
        BOOST_LOG(warning) << "Tray event processing failed in thread"sv;
        break;
      }

      // Sleep to avoid busy waiting
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
  #endif
    }

    // Clean up the tray
    end_tray();
    tray_thread_running = false;
    BOOST_LOG(info) << "System tray thread ended"sv;
  }

  int init_tray_threaded() {
    std::lock_guard lock {tray_thread_mutex};

    if (tray_thread_running) {
      BOOST_LOG(warning) << "Tray thread is already running"sv;
      return 1;
    }
    if (tray_thread.joinable()) {
      tray_thread.join();
    }

    try {
      std::promise<bool> started;
      auto result = started.get_future();
      tray_thread_should_exit = false;
      tray_thread_running = true;
      tray_thread = std::thread(tray_thread_worker, std::move(started));

      if (result.wait_for(10s) != std::future_status::ready) {
        BOOST_LOG(warning) << "The tray icon is slow to start"sv;
        return 0;
      }
      if (!result.get()) {
        BOOST_LOG(error) << "Tray thread failed to start"sv;
        tray_thread.join();
        return 1;
      }

      BOOST_LOG(info) << "System tray thread initialized successfully"sv;
      return 0;
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Failed to create tray thread: " << e.what();
      tray_thread_running = false;
      return 1;
    }
  }

  int end_tray_threaded() {
    std::lock_guard lock {tray_thread_mutex};

    if (!tray_thread.joinable()) {
      return 0;
    }

    BOOST_LOG(info) << "Stopping system tray thread"sv;
    tray_thread_should_exit = true;
  #ifdef _WIN32
    tray_windows_wake();
  #endif
    tray_thread.join();

    BOOST_LOG(info) << "System tray thread stopped"sv;
    return 0;
  }

}  // namespace system_tray

  #ifdef BOOST_PROCESS_VERSION
    #undef BOOST_PROCESS_VERSION 1
  #endif

#endif

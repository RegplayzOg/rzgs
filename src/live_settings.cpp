#include "live_settings.h"

#include <algorithm>
#include <condition_variable>
#include <initializer_list>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "config.h"
#include "display_device.h"
#include "globals.h"
#include "httpcommon.h"
#include "input.h"
#include "logging.h"
#include "network.h"
#include "process.h"
#include "system_tray.h"
#include "upnp.h"
#include "video.h"

using namespace std::literals;

namespace live_settings {
  namespace {
    std::mutex mutex;
    std::condition_variable wake;
    std::set<std::string, std::less<>> changed;
    bool idle = false;
    bool stopping = false;
    bool tray_ready = false;

    template<class Keys>
    bool any_of(const Keys &keys, std::initializer_list<std::string_view> wanted) {
      return std::any_of(std::begin(keys), std::end(keys), [&wanted](const std::string &key) {
        return std::find(std::begin(wanted), std::end(wanted), key) != std::end(wanted);
      });
    }

    void take_over_alone(const config::keys_t &keys) {
      if (any_of(keys, {"global_prep_cmd"sv, "global_state_cmd"sv, "enable_input_only_mode"sv})) {
        proc::refresh_apps();
      }
      if (any_of(keys, {"hevc_mode"sv, "av1_mode"sv, "encoder"sv, "adapter_name"sv, "output_name"sv, "capture"sv, "qsv_slow_hevc"sv})) {
        video::request_probe();
      }
      if (any_of(keys, {"dd_config_revert_delay"sv})) {
        display_device::set_revert_delay(config::video.dd.config_revert_delay);
      }
    }

    void take_over_now(const config::keys_t &keys) {
      if (any_of(keys, {"min_log_level"sv})) {
        logging::set_min_log_level(config::sunshine.min_log_level);
      }
      if (any_of(keys, {"origin_web_ui_allowed"sv})) {
        http::origin_web_ui_allowed = net::from_enum_string(*config::nvhttp.origin_web_ui_allowed.load());
      }
      if (any_of(keys, {"mouse"sv}) && !config::input.mouse) {
        input::release_buttons();
      }
      if (any_of(keys, {"keyboard"sv}) && !config::input.keyboard) {
        input::release_keys();
      }

      {
        std::lock_guard lock {mutex};
        changed.insert(std::begin(keys), std::end(keys));
      }
      wake.notify_all();
    }

    void stream_ended() {
      {
        std::lock_guard lock {mutex};
        idle = true;
      }
      wake.notify_all();
    }

    class worker_t: public platf::deinit_t {
    public:
      worker_t() {
        config::set_hooks({take_over_alone, take_over_now, stream_ended});
        thread = std::thread {&worker_t::run, this};
      }

      ~worker_t() override {
        config::set_hooks({});
        {
          std::lock_guard lock {mutex};
          stopping = true;
        }
        wake.notify_all();
        thread.join();
      }

    private:
      void run() {
        map_ports();
        set_discovery();

        while (true) {
          std::set<std::string, std::less<>> keys;
          bool stream_over;
          {
            std::unique_lock lock {mutex};
            wake.wait(lock, [] {
              return stopping || idle || (tray_ready && !changed.empty());
            });
            if (stopping) {
              break;
            }
            stream_over = std::exchange(idle, false);
            if (tray_ready) {
              keys.swap(changed);
            }
          }

          try {
            if (stream_over) {
              config::take_over();
            }
            handle(keys, stream_over);
          } catch (const std::exception &err) {
            BOOST_LOG(error) << "Couldn't finish taking over the settings: "sv << err.what();
          }
        }

        port_mapping.reset();
        discovery.reset();
      }

      void handle(const std::set<std::string, std::less<>> &keys, bool stream_over) {
        if (!keys.empty() && video::probe_requested()) {
          probe_due = true;
        }
        if (probe_due && (stream_over || !keys.empty())) {
          if (config::alone_t alone; alone) {
            probe_due = false;
            if (video::probe_requested() && video::probe_encoders()) {
              BOOST_LOG(warning) << "Couldn't check the encoders with the new settings, trying again at the next connection"sv;
            }
          }
        }

#if defined(_WIN32) && defined(SUNSHINE_TRAY) && SUNSHINE_TRAY >= 1
        if (any_of(keys, {"system_tray"sv, "hide_tray_controls"sv, "sunshine_name"sv})) {
          system_tray::end_tray_threaded();
          if (config::sunshine.system_tray) {
            system_tray::init_tray_threaded();
          }
        }
#endif

#ifdef _WIN32
        if (any_of(keys, {"nvenc_opengl_vulkan_on_dxgi"sv})) {
          const auto config_use = config::use();
          if (nvprefs_instance.load()) {
            if (nvprefs_instance.owning_undo_file()) {
              nvprefs_instance.restore_global_profile();
            }
            nvprefs_instance.modify_global_profile();
            nvprefs_instance.unload();
          }
        }
#endif

        if (any_of(keys, {"upnp"sv, "origin_web_ui_allowed"sv})) {
          mapping_due = config::sunshine.upnp != static_cast<bool>(port_mapping) || (port_mapping && mapped_web_page != wants_web_page());
        }
        if (mapping_due && nobody_streams()) {
          mapping_due = false;
          map_ports();
        }

        if (any_of(keys, {"enable_discovery"sv})) {
          set_discovery();
        }
      }

      static bool nobody_streams() {
        return static_cast<bool>(config::alone_t {});
      }

      static bool wants_web_page() {
        return http::origin_web_ui_allowed > net::LAN;
      }

      void map_ports() {
        port_mapping.reset();
        mapped_web_page = wants_web_page();
        port_mapping = upnp::start();
      }

      void set_discovery() {
        if (!config::sunshine.enable_discovery) {
          discovery.reset();
        } else if (!discovery) {
          discovery = platf::publish::start();
        }
      }

      bool probe_due = false;
      bool mapping_due = false;
      bool mapped_web_page = false;
      std::unique_ptr<platf::deinit_t> port_mapping;
      std::unique_ptr<platf::deinit_t> discovery;
      std::thread thread;
    };
  }

  std::unique_ptr<platf::deinit_t> start() {
    return std::make_unique<worker_t>();
  }

  void tray_started() {
    {
      std::lock_guard lock {mutex};
      tray_ready = true;
    }
    wake.notify_all();
  }
}

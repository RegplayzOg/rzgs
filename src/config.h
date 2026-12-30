/**
 * @file src/config.h
 * @brief Declarations for the configuration of Sunshine.
 */
#pragma once

// standard includes
#include <atomic>
#include <bitset>
#include <chrono>
#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// local includes
#include "nvenc/nvenc_config.h"

namespace config {
  // track modified config options
  inline std::unordered_map<std::string, std::string> modified_config_settings;

  template<class T>
  class live_t {
  public:
    live_t(T initial = {}):
        value {initial} {
    }

    live_t(const live_t &other):
        value {other.load()} {
    }

    live_t &operator=(const live_t &other) {
      value.store(other.load(), std::memory_order_relaxed);
      return *this;
    }

    live_t &operator=(T other) {
      value.store(other, std::memory_order_relaxed);
      return *this;
    }

    T load() const {
      return value.load(std::memory_order_relaxed);
    }

    operator T() const {
      return load();
    }

  private:
    std::atomic<T> value;
  };

  template<class T>
  class shared_t {
  public:
    shared_t():
        shared_t(T {}) {
    }

    shared_t(T initial):
        value {std::make_shared<const T>(std::move(initial))} {
    }

    shared_t(const char *initial) requires std::same_as<T, std::string>
        :
        shared_t(T {initial}) {
    }

    shared_t(const shared_t &other):
        value {other.load()} {
    }

    shared_t &operator=(const shared_t &other) {
      value.store(other.load());
      return *this;
    }

    shared_t &operator=(T other) {
      value.store(std::make_shared<const T>(std::move(other)));
      return *this;
    }

    std::shared_ptr<const T> load() const {
      return value.load();
    }

    T copy() const {
      return *load();
    }

    operator T() const {
      return copy();
    }

    friend bool operator==(const shared_t &left, std::string_view right) requires std::same_as<T, std::string>
    {
      return *left.load() == right;
    }

    friend std::string operator+(const char *left, const shared_t &right) requires std::same_as<T, std::string>
    {
      return left + *right.load();
    }

  private:
    std::atomic<std::shared_ptr<const T>> value;
  };

  struct video_t {
    bool headless_mode;
    bool limit_framerate;
    bool double_refreshrate;
    // ffmpeg params
    int qp;  // higher == more compression and less quality

    int hevc_mode;
    int av1_mode;

    int min_threads;  // Minimum number of threads/slices for CPU encoding

    struct {
      std::string sw_preset;
      std::string sw_tune;
      std::optional<int> svtav1_preset;
    } sw;

    nvenc::nvenc_config nv;
    bool nv_realtime_hags;
    bool nv_opengl_vulkan_on_dxgi;
    bool nv_sunshine_high_power_mode;

    struct {
      int preset;
      int multipass;
      int h264_coder;
      int aq;
      int vbv_percentage_increase;
    } nv_legacy;

    struct {
      std::optional<int> qsv_preset;
      std::optional<int> qsv_cavlc;
      bool qsv_slow_hevc;
    } qsv;

    struct {
      std::optional<int> amd_usage_h264;
      std::optional<int> amd_usage_hevc;
      std::optional<int> amd_usage_av1;
      std::optional<int> amd_rc_h264;
      std::optional<int> amd_rc_hevc;
      std::optional<int> amd_rc_av1;
      std::optional<int> amd_enforce_hrd;
      std::optional<int> amd_quality_h264;
      std::optional<int> amd_quality_hevc;
      std::optional<int> amd_quality_av1;
      std::optional<int> amd_preanalysis;
      std::optional<int> amd_vbaq;
      int amd_coder;
    } amd;

    struct {
      int vt_allow_sw;
      int vt_require_sw;
      int vt_realtime;
      int vt_coder;
    } vt;

    struct {
      bool strict_rc_buffer;
    } vaapi;

    std::string capture;
    std::string encoder;
    std::string adapter_name;
    std::string output_name;

    struct dd_t {
      struct workarounds_t {
        std::chrono::milliseconds hdr_toggle_delay;  ///< Specify whether to apply HDR high-contrast color workaround and what delay to use.
      };

      enum class config_option_e {
        disabled,  ///< Disable the configuration for the device.
        verify_only,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_active,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_primary,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_only_display  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
      };

      enum class resolution_option_e {
        disabled,  ///< Do not change resolution.
        automatic,  ///< Change resolution and use the one received from Moonlight.
        manual  ///< Change resolution and use the manually provided one.
      };

      enum class refresh_rate_option_e {
        disabled,  ///< Do not change refresh rate.
        automatic,  ///< Change refresh rate and use the one received from Moonlight.
        manual  ///< Change refresh rate and use the manually provided one.
      };

      enum class hdr_option_e {
        disabled,  ///< Do not change HDR settings.
        automatic  ///< Change HDR settings and use the state requested by Moonlight.
      };

      struct mode_remapping_entry_t {
        std::string requested_resolution;
        std::string requested_fps;
        std::string final_resolution;
        std::string final_refresh_rate;

        bool operator==(const mode_remapping_entry_t &) const = default;
      };

      struct mode_remapping_t {
        std::vector<mode_remapping_entry_t> mixed;  ///< To be used when `resolution_option` and `refresh_rate_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> resolution_only;  ///< To be use when only `resolution_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> refresh_rate_only;  ///< To be use when only `refresh_rate_option` is set to `automatic`.

        bool operator==(const mode_remapping_t &) const = default;
      };

      config_option_e configuration_option;
      resolution_option_e resolution_option;
      std::string manual_resolution;  ///< Manual resolution in case `resolution_option == resolution_option_e::manual`.
      refresh_rate_option_e refresh_rate_option;
      std::string manual_refresh_rate;  ///< Manual refresh rate in case `refresh_rate_option == refresh_rate_option_e::manual`.
      hdr_option_e hdr_option;
      std::chrono::milliseconds config_revert_delay;  ///< Time to wait until settings are reverted (after stream ends/app exists).
      bool config_revert_on_disconnect;  ///< Specify whether to revert display configuration on client disconnect.
      mode_remapping_t mode_remapping;
      workarounds_t wa;
    } dd;

    int max_bitrate;  // Maximum bitrate, sets ceiling in kbps for bitrate requested from client
    double minimum_fps_target;  ///< Lowest framerate that will be used when streaming. Range 0-1000, 0 = half of client's requested framerate.

    std::string fallback_mode;
    bool isolated_virtual_display_option;
    bool ignore_encoder_probe_failure;
    std::string shared_virtual_display;
  };

  struct audio_t {
    shared_t<std::string> sink;
    shared_t<std::string> virtual_sink;
    bool stream;
    bool install_steam_drivers;
    bool keep_default;
    live_t<bool> auto_capture;
  };

  constexpr int ENCRYPTION_MODE_NEVER = 0;  // Never use video encryption, even if the client supports it
  constexpr int ENCRYPTION_MODE_OPPORTUNISTIC = 1;  // Use video encryption if available, but stream without it if not supported
  constexpr int ENCRYPTION_MODE_MANDATORY = 2;  // Always use video encryption and refuse clients that can't encrypt

  struct stream_t {
    live_t<std::chrono::milliseconds> ping_timeout;

    std::string file_apps;

    live_t<int> fec_percentage;

    // Video encryption settings for LAN and WAN streams
    int lan_encryption_mode;
    int wan_encryption_mode;
  };

  struct nvhttp_t {
    // Could be any of the following values:
    // pc|lan|wan
    shared_t<std::string> origin_web_ui_allowed;

    std::string pkey;
    std::string cert;

    shared_t<std::string> sunshine_name;

    std::string file_state;

    std::string external_ip;
  };

  struct input_t {
    shared_t<std::unordered_map<int, int>> keybindings;

    live_t<std::chrono::milliseconds> back_button_timeout;
    live_t<std::chrono::milliseconds> key_repeat_delay;
    live_t<std::chrono::duration<double>> key_repeat_period;

    shared_t<std::string> gamepad;
    live_t<bool> ds4_back_as_touchpad_click;
    live_t<bool> motion_as_ds4;
    live_t<bool> touchpad_as_ds4;
    live_t<bool> ds5_inputtino_randomize_mac;

    live_t<bool> keyboard;
    live_t<bool> mouse;
    live_t<bool> controller;

    live_t<bool> always_send_scancodes;

    live_t<bool> high_resolution_scrolling;
    live_t<bool> native_pen_touch;

    live_t<bool> enable_input_only_mode;
    live_t<bool> forward_rumble;
  };

  namespace flag {
    enum flag_e : std::size_t {
      PIN_STDIN = 0,  ///< Read PIN from stdin instead of http
      FRESH_STATE,  ///< Do not load or save state
      FORCE_VIDEO_HEADER_REPLACE,  ///< force replacing headers inside video data
      UPNP,  ///< Try Universal Plug 'n Play
      CONST_PIN,  ///< Use "universal" pin
      FLAG_SIZE  ///< Number of flags
    };
  }  // namespace flag

  struct prep_cmd_t {
    prep_cmd_t(std::string &&do_cmd, std::string &&undo_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        undo_cmd(std::move(undo_cmd)),
        elevated(std::move(elevated)) {
    }

    explicit prep_cmd_t(std::string &&do_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        elevated(std::move(elevated)) {
    }

    std::string do_cmd;
    std::string undo_cmd;
    bool elevated;

    bool operator==(const prep_cmd_t &) const = default;
  };

  struct server_cmd_t {
    server_cmd_t(std::string &&cmd_name, std::string &&cmd_val, bool &&elevated):
        cmd_name(std::move(cmd_name)),
        cmd_val(std::move(cmd_val)),
        elevated(std::move(elevated)) {
    }
    std::string cmd_name;
    std::string cmd_val;
    bool elevated;

    bool operator==(const server_cmd_t &) const = default;
  };

  struct sunshine_t {
    live_t<bool> hide_tray_controls;
    live_t<bool> enable_pairing;
    live_t<bool> enable_discovery;
    bool envvar_compatibility_mode;
    shared_t<std::string> locale;
    live_t<int> min_log_level;
    std::bitset<flag::FLAG_SIZE> flags;
    std::string credentials_file;

    std::string username;
    std::string password;
    std::string salt;

    std::string config_file;

    struct cmd_t {
      std::string name;
      int argc;
      char **argv;
    } cmd;

    std::uint16_t port;
    std::string address_family;

    std::string log_file;
    live_t<bool> notify_pre_releases;
    live_t<bool> legacy_ordering;
    live_t<bool> system_tray;
    std::vector<prep_cmd_t> prep_cmds;
    std::vector<prep_cmd_t> state_cmds;
    shared_t<std::vector<server_cmd_t>> server_cmds;
    live_t<bool> upnp;
  };

  extern video_t video;
  extern audio_t audio;
  extern stream_t stream;
  extern nvhttp_t nvhttp;
  extern input_t input;
  extern sunshine_t sunshine;

  int parse(int argc, char *argv[]);
  std::unordered_map<std::string, std::string> parse_config(const std::string_view &file_content);

  class use_t {
  public:
    use_t() = default;
    use_t(use_t &&other) noexcept;
    use_t &operator=(use_t &&other) noexcept;
    ~use_t();

    void release();

  private:
    friend use_t use();

    bool held = false;
  };

  [[nodiscard]] use_t use();

  class alone_t {
  public:
    alone_t();
    alone_t(const alone_t &) = delete;
    alone_t &operator=(const alone_t &) = delete;
    ~alone_t();

    explicit operator bool() const {
      return held;
    }

  private:
    bool held;
  };

  using keys_t = std::vector<std::string>;

  struct changes_t {
    keys_t live;
    keys_t next;
    keys_t restart;
  };

  struct hooks_t {
    std::function<void(const keys_t &)> alone;
    std::function<void(const keys_t &)> after;
    std::function<void()> idle;
  };

  enum class group_e {
    live,
    next,
    restart
  };

  void set_hooks(hooks_t hooks);
  changes_t reload(std::string_view file_content);
  void take_over();
  keys_t restart_needed();
  std::vector<std::pair<std::string, group_e>> groups();

  void override_output_name(std::optional<std::string> name);
  void override_controller(std::optional<bool> enabled, std::optional<std::string> gamepad);
}  // namespace config

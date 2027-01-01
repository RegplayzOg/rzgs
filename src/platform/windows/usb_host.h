#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace usb {
  struct driver_t {
    std::string state = "missing";
    std::string version;
    std::filesystem::path tool;
  };

  enum class removal_e {
    done,
    in_use,
    failed
  };

  struct chunk_t {
    bool key = false;
    bool value = false;
    std::uint32_t bytes = 0;
  };

  class host_t {
  public:
    virtual ~host_t() = default;
    virtual driver_t driver();
    virtual std::uint32_t system_pid();
    virtual removal_e eject(int port);
    virtual bool released(int port);
    virtual chunk_t chunk(const std::string &model);
    virtual bool set_chunk(const std::string &model, std::uint32_t bytes);
    virtual bool clear_chunk(const std::string &model, bool key);
  };

  class tool_t {
  public:
    enum class wait_e {
      exited,
      cancelled,
      timed_out
    };

    tool_t() = default;
    tool_t(const tool_t &) = delete;
    tool_t &operator=(const tool_t &) = delete;
    ~tool_t();

    bool start(const std::filesystem::path &exe, const std::vector<std::string> &args);
    wait_e wait(std::chrono::milliseconds limit, void *cancel = nullptr);
    void kill();

    std::uint32_t code() const {
      return exit_code;
    }

    const std::string &output() const {
      return text;
    }

  private:
    void drain();
    void close();

    void *process = nullptr;
    void *reader = nullptr;
    std::uint32_t exit_code = ~0U;
    std::string text;
  };

  bool valid_busid(std::string_view busid);
  bool valid_model(std::string_view model);
  std::optional<std::string> clean_name(std::string_view name);
  bool new_enough(std::string_view version);
  int attached_port(std::string_view output);
  int listed_port(std::string_view output, std::uint16_t tcp, std::string_view busid);
  std::string first_line(std::string_view output);
  std::uint32_t peer_pid(std::uintptr_t socket);
}

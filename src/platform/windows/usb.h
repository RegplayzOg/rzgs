#pragma once

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "usb_host.h"

namespace usb {
  using stream_t = boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;
  using args_t = std::multimap<std::string, std::string>;
  using reply_t = std::function<void(int status, const std::string &body)>;

  struct client_t {
    std::string id;
    bool allowed = false;
  };

  struct limits_t {
    std::chrono::milliseconds attach {30000};
    std::chrono::milliseconds settle {1500};
    std::chrono::milliseconds cleanup {6000};
    std::chrono::milliseconds goodbye {2000};
    std::chrono::milliseconds eject {4000};
    std::chrono::milliseconds keep_failed {60000};
  };

  struct options_t {
    std::filesystem::path record;
    std::function<void(bool problem, const std::string &text)> log;
    std::shared_ptr<host_t> host = std::make_shared<host_t>();
    limits_t limits;
  };

  void start(options_t options);
  void stop();
  driver_t driver();
  void set_right(const std::string &client, bool allowed);
  void status(const client_t &client, reply_t reply);
  void eject(const client_t &client, const args_t &args, reply_t reply);
  void attach(const client_t &client, const args_t &args, stream_t &stream);
  void refuse(stream_t &stream, int status, const std::string &code);
}

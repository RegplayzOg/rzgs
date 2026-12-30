#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace files {
  inline constexpr std::string_view helper_arg = "--file-helper";

  struct rights_t {
    bool read;
    bool write;
    bool open;
  };

  struct request_t {
    std::string route;
    std::multimap<std::string, std::string> args;
    std::string range;
    std::string if_range;
    std::string body;
  };

  class reply_t {
  public:
    virtual ~reply_t() = default;
    virtual void head(int status, const std::vector<std::pair<std::string, std::string>> &headers) = 0;
    virtual void body(const char *data, std::size_t size) = 0;
    virtual void flush(std::function<void(bool)> done) = 0;
    virtual void drop() = 0;
  };

  void set_log(std::function<void(const std::string &)> log);
  void start();
  void stop();
  void handle(request_t request, rights_t rights, std::shared_ptr<reply_t> reply);
  int helper_main();
}

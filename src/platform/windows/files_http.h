#pragma once

#include "files.h"

#include <Simple-Web-Server/server_http.hpp>

namespace files {
  template<class Response>
  class http_reply_t: public reply_t {
  public:
    explicit http_reply_t(std::shared_ptr<Response> response):
        response(std::move(response)) {
    }

    void head(int status, const std::vector<std::pair<std::string, std::string>> &headers) override {
      *response << "HTTP/1.1 " << SimpleWeb::status_code(static_cast<SimpleWeb::StatusCode>(status)) << "\r\n";
      for (const auto &[name, value] : headers) {
        *response << name << ": " << value << "\r\n";
      }
      *response << "\r\n";
    }

    void body(const char *data, std::size_t size) override {
      response->write(data, static_cast<std::streamsize>(size));
    }

    void flush(std::function<void(bool)> done) override {
      response->send([done = std::move(done)](const SimpleWeb::error_code &ec) {
        done(!ec);
      });
    }

    void drop() override {
      response->close_connection_after_response = true;
    }

  private:
    std::shared_ptr<Response> response;
  };

  template<class Server, class Rights>
  void add_routes(Server &server, Rights rights) {
    using response_t = typename Server::Response;
    using query_t = typename Server::Request;
    auto run = [rights](std::shared_ptr<response_t> response, std::shared_ptr<query_t> query) {
      request_t request;
      request.route = query->method + " " + query->path_match[1].str();
      for (const auto &[name, value] : query->parse_query_string()) {
        request.args.emplace(name, value);
      }
      if (auto found = query->header.find("Range"); found != query->header.end()) {
        request.range = found->second;
      }
      if (auto found = query->header.find("If-Range"); found != query->header.end()) {
        request.if_range = found->second;
      }
      request.body.resize(query->content.size());
      query->content.read(request.body.data(), static_cast<std::streamsize>(request.body.size()));
      handle(std::move(request), rights(query), std::make_shared<http_reply_t<response_t>>(std::move(response)));
    };
    server.resource["^/files/([a-z-]+)$"]["GET"] = run;
    server.resource["^/files/([a-z-]+)$"]["POST"] = run;
  }
}

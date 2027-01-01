#pragma once

#include "usb.h"

#include <Simple-Web-Server/server_http.hpp>

namespace usb {
  template<class Query>
  args_t read_args(const Query &query) {
    args_t args;
    for (const auto &[name, value] : query->parse_query_string()) {
      args.emplace(name, value);
    }
    return args;
  }

  template<class Server, class Who>
  void add_routes(Server &server, Who who) {
    using response_t = typename Server::Response;
    using query_t = typename Server::Request;

    auto answer = [](std::shared_ptr<response_t> response) {
      return [response = std::move(response)](int status, const std::string &body) {
        response->write(static_cast<SimpleWeb::StatusCode>(status), body, {{"Content-Type", "application/json"}});
      };
    };
    server.resource["^/usb/status$"]["GET"] = [who, answer](std::shared_ptr<response_t> response, std::shared_ptr<query_t> query) {
      status(who(query), answer(std::move(response)));
    };
    server.resource["^/usb/eject$"]["POST"] = [who, answer](std::shared_ptr<response_t> response, std::shared_ptr<query_t> query) {
      eject(who(query), read_args(query), answer(std::move(response)));
    };
    server.resource["^/usb/attach$"]["GET"] = [answer](std::shared_ptr<response_t> response, std::shared_ptr<query_t>) {
      response->close_connection_after_response = true;
      answer(std::move(response))(400, R"({"error":"bad_request"})");
    };
    server.on_upgrade = [who](auto &socket, std::shared_ptr<query_t> query) {
      try {
        auto wanted = query->header.find("Upgrade");
        if (query->path != "/usb/attach") {
          refuse(*socket, 404, "not_found");
        } else if (query->method != "GET" || wanted == query->header.end() || !SimpleWeb::case_insensitive_equal(wanted->second, "rz-usb")) {
          refuse(*socket, 400, "bad_request");
        } else {
          attach(who(query), read_args(query), *socket);
        }
      } catch (const std::exception &) {
        SimpleWeb::error_code ec;
        socket->lowest_layer().close(ec);
      }
    };
  }
}

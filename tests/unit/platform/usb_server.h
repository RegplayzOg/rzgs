#pragma once

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

#include <Simple-Web-Server/server_https.hpp>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <array>
#include <atomic>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <src/platform/windows/usb_http.h>

namespace usb_test {
  using namespace std::literals;
  namespace asio = boost::asio;
  namespace fs = std::filesystem;
  using tcp = asio::ip::tcp;
  using error_code = boost::system::error_code;
  using json = nlohmann::json;
  using clock_t_ = std::chrono::steady_clock;

  constexpr std::size_t IMPORT_REQUEST = 40;
  constexpr std::size_t IMPORT_REPLY = 320;

  class noise_t {
  public:
    explicit noise_t(std::uint64_t seed):
        state(seed * 0x9E3779B97F4A7C15ULL + 1) {
    }

    void fill(std::vector<char> &data) {
      for (std::size_t at = 0; at + 8 <= data.size(); at += 8) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        std::memcpy(data.data() + at, &state, 8);
      }
    }

  private:
    std::uint64_t state;
  };

  class sum_t {
  public:
    sum_t():
        context(EVP_MD_CTX_new()) {
      EVP_DigestInit_ex(context, EVP_sha256(), nullptr);
    }

    sum_t(const sum_t &) = delete;
    sum_t &operator=(const sum_t &) = delete;

    ~sum_t() {
      EVP_MD_CTX_free(context);
    }

    void add(const char *data, std::size_t size) {
      EVP_DigestUpdate(context, data, size);
    }

    std::string text() {
      std::array<unsigned char, 32> hash {};
      unsigned int size = 0;
      EVP_DigestFinal_ex(context, hash.data(), &size);
      std::string out;
      for (auto byte : hash) {
        out += "0123456789abcdef"[byte >> 4];
        out += "0123456789abcdef"[byte & 15];
      }
      return out;
    }

  private:
    EVP_MD_CTX *context;
  };

  inline std::string expected_sum(std::uint64_t seed, std::uint64_t total) {
    noise_t noise(seed);
    sum_t sum;
    std::vector<char> data(64 << 10);
    while (total > 0) {
      noise.fill(data);
      auto size = std::min<std::uint64_t>(total, data.size());
      sum.add(data.data(), size);
      total -= size;
    }
    return sum.text();
  }

  struct creds_t {
    std::string cert;
    std::string key;
  };

  inline creds_t make_creds(const std::string &name) {
    auto key = EVP_RSA_gen(2048);
    auto cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, key);
    auto subject = X509_NAME_new();
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>(name.c_str()), -1, -1, 0);
    X509_set_subject_name(cert, subject);
    X509_set_issuer_name(cert, subject);
    X509_NAME_free(subject);
    X509_sign(cert, key, EVP_sha256());
    auto text = [](auto write) {
      auto bio = BIO_new(BIO_s_mem());
      write(bio);
      char *data = nullptr;
      auto size = BIO_get_mem_data(bio, &data);
      std::string out(data, size);
      BIO_free(bio);
      return out;
    };
    creds_t creds;
    creds.cert = text([&](BIO *bio) {
      PEM_write_bio_X509(bio, cert);
    });
    creds.key = text([&](BIO *bio) {
      PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
    });
    X509_free(cert);
    EVP_PKEY_free(key);
    return creds;
  }

  class tls_socket_t: public SimpleWeb::HTTPS {
  public:
    tls_socket_t(asio::io_context &io, asio::ssl::context &context):
        SimpleWeb::HTTPS(io, context) {
    }

    virtual ~tls_socket_t() {
      error_code ec;
      shutdown(ec);
    }
  };

  class server_t: public SimpleWeb::ServerBase<tls_socket_t> {
  public:
    explicit server_t(const creds_t &creds):
        SimpleWeb::ServerBase<tls_socket_t>::ServerBase(0),
        context(asio::ssl::context::tls_server) {
      context.use_certificate_chain(asio::buffer(creds.cert));
      context.use_private_key(asio::buffer(creds.key), asio::ssl::context::pem);
      context.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert | asio::ssl::verify_client_once);
      context.set_verify_callback([](bool, asio::ssl::verify_context &) {
        return true;
      });
    }

    std::function<bool(const std::string &)> known = [](const std::string &) {
      return true;
    };

  protected:
    void accept() override {
      auto connection = create_connection(*io_service, context);
      acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if (!lock) {
          return;
        }
        if (ec != asio::error::operation_aborted) {
          accept();
        }
        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);
        if (ec) {
          return;
        }
        session->connection->socket->async_handshake(asio::ssl::stream_base::server, [this, session](const error_code &ec) {
          auto lock = session->connection->handler_runner->continue_lock();
          if (!lock || ec) {
            return;
          }
          auto cert = SSL_get1_peer_certificate(session->connection->socket->native_handle());
          auto subject = X509_get_subject_name(cert);
          auto text = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(subject, X509_NAME_get_index_by_NID(subject, NID_commonName, -1)));
          std::string name(reinterpret_cast<const char *>(ASN1_STRING_get0_data(text)), ASN1_STRING_get_length(text));
          X509_free(cert);
          session->request->userp = std::make_shared<std::string>(name);
          if (!known(name)) {
            refused = [](std::shared_ptr<Response> response, std::shared_ptr<Request>) {
              response->write(SimpleWeb::StatusCode::client_error_unauthorized);
              response->close_connection_after_response = true;
            };
            write(session, refused);
            return;
          }
          read(session);
        });
      });
    }

  private:
    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> refused;
    asio::ssl::context context;
  };

  struct answer_t {
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string body;

    json value() const {
      return json::parse(body, nullptr, false);
    }

    std::string error() const {
      auto all = value();
      return all.is_object() ? all.value("error", ""s) : ""s;
    }
  };

  class client_t {
  public:
    client_t(std::uint16_t port, const creds_t *creds):
        context(asio::ssl::context::tls_client),
        stream(io, prepare(creds)) {
      stream.next_layer().connect({asio::ip::address_v4::loopback(), port});
      stream.next_layer().set_option(tcp::no_delay(true));
      stream.handshake(asio::ssl::stream_base::client);
    }

    answer_t ask(const std::string &method, const std::string &path, const std::string &headers = "", const std::string &body = "") {
      error_code ec;
      auto length = body.empty() ? ""s : "Content-Length: " + std::to_string(body.size()) + "\r\n";
      asio::write(stream, asio::buffer(method + " " + path + " HTTP/1.1\r\nHost: pc\r\n" + headers + length + "\r\n" + body), ec);
      return read_answer();
    }

    answer_t attach(const std::string &busid, const std::string &name = "A%20stick", const std::string &kind = "storage", const std::string &more = "") {
      return ask("GET", "/usb/attach?busid=" + busid + "&name=" + name + "&kind=" + kind + more, "Connection: Upgrade\r\nUpgrade: rz-usb\r\n");
    }

    std::string import(const std::string &busid, int status = 0) {
      std::array<char, IMPORT_REQUEST> asked {};
      error_code ec;
      asio::read(stream, asio::buffer(asked), ec);
      if (ec) {
        return "";
      }
      std::string reply(status ? 8 : IMPORT_REPLY, '\0');
      reply[0] = 0x01;
      reply[1] = 0x11;
      reply[3] = 0x03;
      reply[7] = static_cast<char>(status);
      if (!status) {
        std::ranges::copy(busid, reply.begin() + 8 + 256);
      }
      asio::write(stream, asio::buffer(reply), ec);
      return std::string(asked.data() + 8);
    }

    bool echo(const std::string &text) {
      error_code ec;
      asio::write(stream, asio::buffer(text), ec);
      std::string back(text.size(), '\0');
      asio::read(stream, asio::buffer(back), ec);
      return !ec && back == text;
    }

    bool closed_within(std::chrono::milliseconds limit) {
      auto done = std::make_shared<bool>(false);
      auto data = std::make_shared<std::vector<char>>(64 << 10);
      std::function<void()> next = [&] {
        stream.async_read_some(asio::buffer(*data), [&, done, data](const error_code &ec, std::size_t) {
          if (ec) {
            *done = true;
          } else {
            next();
          }
        });
      };
      next();
      io.restart();
      auto end = clock_t_::now() + limit;
      while (!*done && clock_t_::now() < end) {
        io.run_one_for(50ms);
      }
      if (!*done) {
        error_code ec;
        stream.next_layer().close(ec);
        io.run();
        return false;
      }
      return true;
    }

    std::string exchange(std::uint64_t seed, std::uint64_t out, std::uint64_t in, std::chrono::milliseconds pause = 0ms) {
      noise_t noise(seed);
      std::vector<char> sending(64 << 10);
      std::vector<char> getting(64 << 10);
      sum_t sum;
      std::uint64_t got = 0;
      bool failed = false;
      std::function<void()> write = [&] {
        if (!out) {
          return;
        }
        noise.fill(sending);
        auto size = std::min<std::uint64_t>(out, sending.size());
        asio::async_write(stream, asio::buffer(sending, size), [&, size](const error_code &ec, std::size_t) {
          if (ec) {
            failed = true;
            return;
          }
          out -= size;
          write();
        });
      };
      std::function<void()> read = [&] {
        if (got == in) {
          return;
        }
        stream.async_read_some(asio::buffer(getting, std::min<std::uint64_t>(in - got, getting.size())), [&](const error_code &ec, std::size_t size) {
          if (ec) {
            failed = true;
            return;
          }
          sum.add(getting.data(), size);
          got += size;
          read();
        });
      };
      asio::steady_timer timer(io);
      write();
      if (pause > 0ms) {
        timer.expires_after(pause);
        timer.async_wait([&](const error_code &) {
          read();
        });
      } else {
        read();
      }
      io.restart();
      io.run();
      return failed ? "" : sum.text();
    }

    void drop() {
      error_code ec;
      stream.next_layer().close(ec);
    }

    asio::ssl::stream<tcp::socket> &raw() {
      return stream;
    }

    asio::io_context &loop() {
      return io;
    }

  private:
    asio::ssl::context &prepare(const creds_t *creds) {
      if (creds) {
        context.use_certificate_chain(asio::buffer(creds->cert));
        context.use_private_key(asio::buffer(creds->key), asio::ssl::context::pem);
      }
      return context;
    }

    answer_t read_answer() {
      answer_t answer;
      error_code ec;
      std::string head;
      char letter = 0;
      while (!head.ends_with("\r\n\r\n") && asio::read(stream, asio::buffer(&letter, 1), ec) == 1) {
        head += letter;
      }
      if (ec) {
        return answer;
      }
      std::istringstream lines(head);
      std::string line;
      std::getline(lines, line);
      answer.status = std::stoi(line.substr(9, 3));
      while (std::getline(lines, line) && line.size() > 1) {
        line.pop_back();
        auto colon = line.find(':');
        answer.headers[line.substr(0, colon)] = line.substr(colon + 2);
      }
      if (answer.headers.contains("Content-Length")) {
        answer.body.resize(std::stoul(answer.headers["Content-Length"]));
        asio::read(stream, asio::buffer(answer.body), ec);
      }
      return answer;
    }

    asio::io_context io;
    asio::ssl::context context;
    asio::ssl::stream<tcp::socket> stream;
  };

  template<class F>
  bool eventually(F check, std::chrono::milliseconds limit = 8s) {
    auto end = clock_t_::now() + limit;
    while (clock_t_::now() < end) {
      if (check()) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return check();
  }

  inline const creds_t &creds_of(const std::string &name) {
    static std::map<std::string, creds_t> all;
    auto found = all.find(name);
    if (found == all.end()) {
      found = all.emplace(name, make_creds(name)).first;
    }
    return found->second;
  }

  class place_t {
  public:
    unsigned short port() const {
      return number;
    }

    client_t connect(const std::string &name = "laptop") const {
      return client_t(number, &creds_of(name));
    }

    json status(const std::string &name = "laptop") const {
      auto client = connect(name);
      return client.ask("GET", "/usb/status").value();
    }

  protected:
    unsigned short number = 0;
  };

  class site_t: public place_t {
  public:
    site_t() = default;
    site_t(const site_t &) = delete;
    site_t &operator=(const site_t &) = delete;

    ~site_t() {
      close();
    }

    void open(usb::options_t options) {
      usb::start(std::move(options));
      server = std::make_unique<server_t>(creds_of("server"));
      server->config.port = 0;
      server->config.address = "127.0.0.1";
      server->known = [](const std::string &name) {
        return name != "stranger";
      };
      server->default_resource["GET"] = [](auto response, auto) {
        response->write(SimpleWeb::StatusCode::client_error_not_found);
      };
      server->resource["^/hello$"]["GET"] = [](auto response, auto) {
        response->write("hello");
      };
      server->resource["^/busy$"]["GET"] = [](auto response, auto) {
        std::this_thread::sleep_for(2s);
        response->write("done");
      };
      usb::add_routes(*server, [](auto request) {
        auto name = *std::static_pointer_cast<std::string>(request->userp);
        return usb::client_t {name, name != "guest"};
      });
      std::promise<unsigned short> ready;
      thread = std::thread([this, &ready] {
        server->start([&ready](unsigned short port) {
          ready.set_value(port);
        });
      });
      number = ready.get_future().get();
    }

    void close() {
      if (!server) {
        return;
      }
      usb::stop();
      server->stop();
      thread.join();
      server.reset();
    }

  private:
    std::unique_ptr<server_t> server;
    std::thread thread;
  };
}

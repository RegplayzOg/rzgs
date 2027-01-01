#ifdef _WIN32
  #include <boost/asio.hpp>
  #include <boost/asio/ssl.hpp>

  #include <gtest/gtest.h>

  #include <Simple-Web-Server/server_https.hpp>
  #include <nlohmann/json.hpp>
  #include <openssl/evp.h>
  #include <openssl/pem.h>
  #include <openssl/rsa.h>
  #include <openssl/x509.h>

  #include <atomic>
  #include <condition_variable>
  #include <fstream>
  #include <future>
  #include <iostream>
  #include <map>
  #include <mutex>
  #include <random>
  #include <set>
  #include <thread>

  #include <src/platform/windows/usb_http.h>

  #include <shellapi.h>

using namespace std::literals;

namespace {
  namespace asio = boost::asio;
  namespace fs = std::filesystem;
  using tcp = asio::ip::tcp;
  using error_code = boost::system::error_code;
  using json = nlohmann::json;
  using clock_t_ = std::chrono::steady_clock;

  constexpr char CONTROL[] = "RZ_USB_TEST_CONTROL";
  constexpr std::size_t IMPORT_REQUEST = 40;
  constexpr std::size_t IMPORT_REPLY = 320;
  constexpr std::uint64_t BIG = 220ULL << 20;

  std::string read_line(tcp::socket &socket, error_code &ec) {
    std::string line;
    char letter = 0;
    while (asio::read(socket, asio::buffer(&letter, 1), ec) == 1 && letter != '\n') {
      line += letter;
    }
    return line;
  }

  int play_tool() {
    std::array<char, 16> control {};
    if (!GetEnvironmentVariableA(CONTROL, control.data(), control.size())) {
      return 0;
    }
    SetEnvironmentVariableA(CONTROL, nullptr);
    int count = 0;
    auto words = CommandLineToArgvW(GetCommandLineW(), &count);
    std::string line = std::to_string(GetCurrentProcessId());
    for (int index = 1; index < count; ++index) {
      line += ' ';
      for (auto letter = words[index]; *letter; ++letter) {
        line += static_cast<char>(*letter);
      }
    }
    asio::io_context io;
    tcp::socket socket(io);
    error_code ec;
    socket.connect({asio::ip::address_v4::loopback(), static_cast<unsigned short>(std::atoi(control.data()))}, ec);
    asio::write(socket, asio::buffer(line + "\n"), ec);
    while (!ec) {
      auto order = read_line(socket, ec);
      if (order.starts_with("intrude ")) {
        tcp::socket other(io);
        error_code result;
        other.connect({asio::ip::address_v4::loopback(), static_cast<unsigned short>(std::stoi(order.substr(8)))}, result);
        asio::write(other, asio::buffer("hello from another program"s), result);
        char letter = 0;
        auto got = asio::read(other, asio::buffer(&letter, 1), result);
        asio::write(socket, asio::buffer((got == 0 ? "closed\n"s : "answered\n"s)), ec);
      } else if (order.starts_with("exit ")) {
        int code = std::stoi(order.substr(5));
        std::string text;
        std::array<char, 4096> part;
        error_code end;
        while (auto size = socket.read_some(asio::buffer(part), end)) {
          text.append(part.data(), size);
        }
        DWORD written = 0;
        WriteFile(GetStdHandle(code ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        ExitProcess(code);
      }
    }
    ExitProcess(99);
  }

  const int played = play_tool();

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

  std::string expected_sum(std::uint64_t seed, std::uint64_t total) {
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

  creds_t make_creds(const std::string &name) {
    auto key = EVP_EC_gen("P-256");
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

  struct place_t {
    std::uint16_t tcp = 0;
    std::string busid;

    auto operator<=>(const place_t &) const = default;
  };

  class driver_t {
  public:
    enum class mode_e {
      normal,
      fail,
      hang,
      intruder,
      silent
    };

    using traffic_t = std::function<void(tcp::socket &)>;

    driver_t():
        acceptor(io, {asio::ip::address_v4::loopback(), 0}) {
      SetEnvironmentVariableA(CONTROL, std::to_string(acceptor.local_endpoint().port()).c_str());
      traffic = [](tcp::socket &socket) {
        std::vector<char> data(64 << 10);
        error_code ec;
        while (auto size = socket.read_some(asio::buffer(data), ec)) {
          asio::write(socket, asio::buffer(data, size), ec);
          if (ec) {
            return;
          }
        }
      };
      listener = std::thread([this] {
        while (true) {
          auto socket = std::make_shared<tcp::socket>(io);
          error_code ec;
          acceptor.accept(*socket, ec);
          if (stopping || ec) {
            return;
          }
          std::lock_guard lock(mutex);
          tools.emplace_back([this, socket] {
            serve(*socket);
          });
        }
      });
    }

    ~driver_t() {
      SetEnvironmentVariableA(CONTROL, nullptr);
      stopping = true;
      {
        error_code ec;
        tcp::socket poke(io);
        poke.connect(acceptor.local_endpoint(), ec);
      }
      listener.join();
      changed.notify_all();
      std::vector<std::thread> all;
      {
        std::lock_guard lock(mutex);
        for (auto &[port, device] : devices) {
          kick(*device);
        }
        all.swap(tools);
      }
      for (auto &one : all) {
        one.join();
      }
      {
        std::lock_guard lock(mutex);
        all.swap(movers);
      }
      for (auto &one : all) {
        one.join();
      }
    }

    std::vector<std::string> calls() {
      std::lock_guard lock(mutex);
      return log;
    }

    std::size_t plugged() {
      std::lock_guard lock(mutex);
      return devices.size();
    }

    std::size_t waiting() {
      std::lock_guard lock(mutex);
      return retries.size();
    }

    std::uint32_t last_tool() {
      std::lock_guard lock(mutex);
      return tool_pid;
    }

    void pretend(int port, const place_t &place) {
      std::lock_guard lock(mutex);
      auto device = std::make_shared<device_t>();
      device->place = place;
      devices[port] = device;
    }

    void pretend_waiting(const place_t &place) {
      std::lock_guard lock(mutex);
      retries.insert(place);
    }

    bool has(int port) {
      std::lock_guard lock(mutex);
      return devices.contains(port);
    }

    void pull(int port) {
      std::lock_guard lock(mutex);
      if (auto found = devices.find(port); found != devices.end()) {
        kick(*found->second);
      }
    }

    void reap() {
      std::vector<std::thread> done;
      {
        std::lock_guard lock(mutex);
        done.swap(tools);
        for (auto &one : movers) {
          done.push_back(std::move(one));
        }
        movers.clear();
      }
      for (auto &one : done) {
        one.join();
      }
    }

    std::atomic<mode_e> mode {mode_e::normal};
    std::atomic_bool stranger_closed {false};
    std::atomic_int dropped_while_open {0};
    traffic_t traffic;

  private:
    struct device_t {
      place_t place;
      std::shared_ptr<tcp::socket> socket;
      bool detached = false;
    };

    static void kick(device_t &device) {
      if (device.socket) {
        error_code ec;
        device.socket->shutdown(tcp::socket::shutdown_both, ec);
      }
    }

    static std::string value(const std::vector<std::string> &words, const std::string &name) {
      auto found = std::ranges::find(words, name);
      return found == words.end() || found + 1 == words.end() ? ""s : *(found + 1);
    }

    void serve(tcp::socket &tool) {
      error_code ec;
      auto line = read_line(tool, ec);
      if (ec) {
        return;
      }
      std::istringstream in(line);
      std::uint32_t pid = 0;
      in >> pid;
      std::vector<std::string> words;
      for (std::string word; in >> word;) {
        words.push_back(word);
      }
      auto has = [&words](const std::string &word) {
        return std::ranges::find(words, word) != words.end();
      };
      auto call = line.substr(line.find(' ') + 1);
      {
        std::lock_guard lock(mutex);
        log.push_back(call);
        tool_pid = pid;
      }
      int code = 1;
      std::string text = "\x1b[31merror\x1b[0m: no such thing\n";
      if (has("attach") && has("--stop")) {
        std::lock_guard lock(mutex);
        retries.erase({static_cast<std::uint16_t>(std::stoi(value(words, "--tcp-port"))), value(words, "--bus-id")});
        code = 0;
        text.clear();
      } else if (has("attach")) {
        place_t place {static_cast<std::uint16_t>(std::stoi(value(words, "--tcp-port"))), value(words, "--bus-id")};
        bool proper = has("--once") && has("--terse") && value(words, "--remote") == "127.0.0.1";
        if (mode == mode_e::hang) {
          std::unique_lock lock(mutex);
          changed.wait(lock, [this] {
            return stopping.load();
          });
          return;
        }
        if (mode == mode_e::intruder) {
          asio::write(tool, asio::buffer("intrude " + std::to_string(place.tcp) + "\n"), ec);
          stranger_closed = read_line(tool, ec) == "closed";
        }
        if (proper && mode != mode_e::fail) {
          if (int port = plug(place)) {
            code = 0;
            text = std::to_string(port) + "\n";
          }
        }
      } else if (has("detach")) {
        int port = std::stoi(value(words, "--port"));
        std::lock_guard lock(mutex);
        if (auto found = devices.find(port); found != devices.end()) {
          found->second->detached = true;
          kick(*found->second);
          devices.erase(found);
          code = 0;
          text = "port " + std::to_string(port) + " is successfully detached\n";
        }
      } else if (has("port")) {
        std::lock_guard lock(mutex);
        code = 0;
        text = devices.empty() ? "" : "Imported USB devices\n====================\n";
        for (const auto &[port, device] : devices) {
          text += "Port " + std::string(port < 10 ? "0" : "") + std::to_string(port) + ": device in use at High Speed(480Mbps)\n         Some Maker : Some Thing (0000:0001)\n           -> usbip://127.0.0.1:" + std::to_string(device->place.tcp) + "/" + device->place.busid + "\n           -> remote bus/dev: 001/002\n           -> serial: \n           -> mode: zero-copy\n";
        }
      }
      asio::write(tool, asio::buffer("exit " + std::to_string(code) + "\n" + text), ec);
      tool.shutdown(tcp::socket::shutdown_both, ec);
    }

    int plug(const place_t &place) {
      auto socket = std::make_shared<tcp::socket>(io);
      error_code ec;
      socket->connect({asio::ip::address_v4::loopback(), place.tcp}, ec);
      if (ec) {
        return 0;
      }
      if (mode == mode_e::silent) {
        char letter = 0;
        asio::read(*socket, asio::buffer(&letter, 1), ec);
        return 0;
      }
      std::array<char, IMPORT_REQUEST> ask {0x01, 0x11, static_cast<char>(0x80), 0x03};
      std::ranges::copy(place.busid, ask.begin() + 8);
      asio::write(*socket, asio::buffer(ask), ec);
      std::array<char, IMPORT_REPLY> told {};
      if (ec || asio::read(*socket, asio::buffer(told, 8), ec) != 8 || told[7] != 0 || asio::read(*socket, asio::buffer(told.data() + 8, IMPORT_REPLY - 8), ec) != IMPORT_REPLY - 8) {
        return 0;
      }
      auto device = std::make_shared<device_t>();
      device->place = place;
      device->socket = socket;
      std::lock_guard lock(mutex);
      int port = 1;
      while (devices.contains(port)) {
        ++port;
      }
      devices[port] = device;
      movers.emplace_back([this, device, port, run = traffic] {
        run(*device->socket);
        char letter = 0;
        error_code ec;
        while (!ec) {
          device->socket->read_some(asio::buffer(&letter, 1), ec);
        }
        std::lock_guard lock(mutex);
        if (!device->detached) {
          ++dropped_while_open;
          retries.insert(device->place);
          devices.erase(port);
        }
      });
      return port;
    }

    asio::io_context io;
    tcp::acceptor acceptor;
    std::thread listener;
    std::atomic_bool stopping {false};
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::thread> tools;
    std::vector<std::thread> movers;
    std::vector<std::string> log;
    std::map<int, std::shared_ptr<device_t>> devices;
    std::set<place_t> retries;
    std::uint32_t tool_pid = 0;
  };

  class host_t: public usb::host_t {
  public:
    usb::driver_t driver() override {
      std::array<wchar_t, 1024> path {};
      GetModuleFileNameW(nullptr, path.data(), path.size());
      return {state, "0.9.8.1", path.data()};
    }

    std::uint32_t system_pid() override {
      return real_pid ? usb::host_t::system_pid() : GetCurrentProcessId();
    }

    usb::removal_e eject(int port) override {
      ejected = port;
      if (hold) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, 20s, [this] {
          return !hold.load();
        });
      }
      return result;
    }

    void let_go() {
      std::lock_guard lock(mutex);
      hold = false;
      changed.notify_all();
    }

    std::string state = "ready";
    bool real_pid = false;
    std::atomic_bool hold {false};
    std::atomic_int ejected {0};
    usb::removal_e result = usb::removal_e::done;

  private:
    std::mutex mutex;
    std::condition_variable changed;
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

    answer_t ask(const std::string &method, const std::string &path, const std::string &headers = "") {
      error_code ec;
      asio::write(stream, asio::buffer(method + " " + path + " HTTP/1.1\r\nHost: pc\r\n" + headers + "\r\n"), ec);
      return read_answer();
    }

    answer_t attach(const std::string &busid, const std::string &name = "A%20stick", const std::string &kind = "storage") {
      return ask("GET", "/usb/attach?busid=" + busid + "&name=" + name + "&kind=" + kind, "Connection: Upgrade\r\nUpgrade: rz-usb\r\n");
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

  std::string duplex(tcp::socket &socket, std::uint64_t seed, std::uint64_t out, std::uint64_t in, std::atomic<std::uint64_t> *sent = nullptr) {
    std::thread writer([&] {
      noise_t noise(seed);
      std::vector<char> data(64 << 10);
      auto left = out;
      error_code ec;
      while (left > 0 && !ec) {
        noise.fill(data);
        auto size = std::min<std::uint64_t>(left, data.size());
        auto wrote = asio::write(socket, asio::buffer(data, size), ec);
        left -= wrote;
        if (sent) {
          *sent += wrote;
        }
      }
    });
    sum_t sum;
    std::vector<char> data(64 << 10);
    error_code ec;
    std::uint64_t got = 0;
    while (got < in && !ec) {
      auto size = socket.read_some(asio::buffer(data, std::min<std::uint64_t>(in - got, data.size())), ec);
      sum.add(data.data(), size);
      got += size;
    }
    writer.join();
    return got == in ? sum.text() : "";
  }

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

  const creds_t &creds_of(const std::string &name) {
    static std::map<std::string, creds_t> all;
    auto found = all.find(name);
    if (found == all.end()) {
      found = all.emplace(name, make_creds(name)).first;
    }
    return found->second;
  }

  class UsbTest: public testing::Test {
  protected:
    void SetUp() override {
      folder = fs::temp_directory_path() / ("rzusb" + std::to_string(GetCurrentProcessId()));
      fs::create_directories(folder);
      record = folder / "usb_devices.json";
      host = std::make_shared<host_t>();
      driver = std::make_unique<driver_t>();
    }

    void begin(std::function<void(usb::options_t &)> change = nullptr) {
      usb::options_t options;
      options.record = record;
      options.host = host;
      options.limits.attach = 3s;
      options.log = [this](bool problem, const std::string &text) {
        std::lock_guard lock(mutex);
        if (problem) {
          problems.push_back(text);
        }
        EXPECT_EQ(text.find("stick"), text.npos);
      };
      if (change) {
        change(options);
      }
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
      port = ready.get_future().get();
    }

    void finish() {
      if (!server) {
        return;
      }
      usb::stop();
      server->stop();
      thread.join();
      server.reset();
    }

    void TearDown() override {
      finish();
      driver.reset();
      std::error_code ec;
      fs::remove_all(folder, ec);
    }

    client_t connect(const std::string &name = "laptop") {
      return client_t(port, &creds_of(name));
    }

    std::unique_ptr<client_t> plug(const std::string &busid, const std::string &name = "laptop", const std::string &kind = "storage") {
      auto client = std::make_unique<client_t>(port, &creds_of(name));
      auto answer = client->attach(busid, "A%20stick", kind);
      EXPECT_EQ(answer.status, 101) << answer.body;
      EXPECT_EQ(answer.headers["Upgrade"], "rz-usb");
      EXPECT_EQ(answer.headers["Connection"], "Upgrade");
      EXPECT_EQ(answer.headers["X-Usb-Id"].size(), 16U);
      id = answer.headers["X-Usb-Id"];
      EXPECT_EQ(client->import(busid), busid);
      return client;
    }

    json status(const std::string &name = "laptop") {
      auto client = connect(name);
      return client.ask("GET", "/usb/status").value();
    }

    bool is_ready(const std::string &wanted) {
      for (const auto &device : status()["devices"]) {
        if (device["id"] == wanted && device["state"] == "ready") {
          return true;
        }
      }
      return false;
    }

    bool clean() {
      return eventually([this] {
        return driver->plugged() == 0 && driver->waiting() == 0 && !fs::exists(record);
      });
    }

    fs::path folder;
    fs::path record;
    std::shared_ptr<host_t> host;
    std::unique_ptr<driver_t> driver;
    std::unique_ptr<server_t> server;
    std::thread thread;
    std::string id;
    unsigned short port = 0;
    std::mutex mutex;
    std::vector<std::string> problems;
  };
}

TEST(UsbRules, Busid) {
  for (auto good : {"1-2", "12-3.4.5", "1-1.1"}) {
    EXPECT_TRUE(usb::valid_busid(good)) << good;
  }
  for (auto bad : {"", "1", "1-", "-1", "1-2.", "1-2 --stop", "1-2\n", "1-2;calc", "a-b", "1--2", "1-2..3", "11111111-22222222.33333333.44444"}) {
    EXPECT_FALSE(usb::valid_busid(bad)) << bad;
  }
}

TEST(UsbRules, Names) {
  EXPECT_EQ(usb::clean_name(""), "");
  EXPECT_EQ(usb::clean_name("My \x01stick\r\n\x7f"), "My stick");
  EXPECT_EQ(usb::clean_name("a\xC2\x85z"), "az");
  EXPECT_EQ(usb::clean_name("\xFF\xFE"), std::nullopt);
  EXPECT_EQ(usb::clean_name(std::string(300, 'x'))->size(), 120U);
  std::string wide = "x";
  for (int count = 0; count < 100; ++count) {
    wide += "\xE2\x82\xAC";
  }
  auto cut = usb::clean_name(wide);
  ASSERT_TRUE(cut);
  EXPECT_EQ(cut->size(), 118U);
  EXPECT_EQ(usb::clean_name(*cut), cut);
}

TEST(UsbRules, Versions) {
  EXPECT_TRUE(usb::new_enough("0.9.8.1"));
  EXPECT_TRUE(usb::new_enough("0.9.7.6"));
  EXPECT_TRUE(usb::new_enough("1.0"));
  EXPECT_FALSE(usb::new_enough("0.9.7.5"));
  EXPECT_FALSE(usb::new_enough("0.9.7"));
  EXPECT_FALSE(usb::new_enough("abc"));
}

TEST(UsbRules, ToolText) {
  EXPECT_EQ(usb::attached_port("3\r\n"), 3);
  EXPECT_EQ(usb::attached_port("300\n"), 0);
  EXPECT_EQ(usb::attached_port("error: 3"), 0);
  EXPECT_EQ(usb::attached_port(""), 0);
  auto list = "Imported USB devices\r\n====================\r\nPort 02: device in use at High Speed(480Mbps)\r\n         Maker : Thing (0000:0001)\r\n           -> usbip://10.0.0.5:3240/1-2\r\n           -> serial: \r\nPort 31: device in use at Super Speed(5Gbps)\r\n         Maker : Thing (0000:0001)\r\n           -> usbip://127.0.0.1:50001/1-2\r\n"sv;
  EXPECT_EQ(usb::listed_port(list, 50001, "1-2"), 31);
  EXPECT_EQ(usb::listed_port(list, 3240, "1-2"), 0);
  EXPECT_EQ(usb::listed_port(list, 50001, "1-20"), 0);
  EXPECT_EQ(usb::listed_port(list, 5000, "1-2"), 0);
  EXPECT_EQ(usb::first_line("\r\n\x1b[31merror\x1b[0m: went wrong\r\nmore"), "error: went wrong");
}

TEST(UsbRules, ToolArguments) {
  std::array<wchar_t, 1024> path {};
  GetModuleFileNameW(nullptr, path.data(), path.size());
  for (auto bad : {"1-2 --stop", "\"", "a&b", "", "%PATH%", "1-2\n"}) {
    usb::tool_t tool;
    EXPECT_FALSE(tool.start(path.data(), {"attach", bad})) << bad;
  }
  usb::tool_t tool;
  EXPECT_FALSE(tool.start("usbip.exe", {"port"}));
}

TEST_F(UsbTest, StatusTellsTheTruth) {
  begin();
  auto mine = status();
  EXPECT_EQ(mine["version"], 1);
  EXPECT_EQ(mine["allowed"], true);
  EXPECT_EQ(mine["driver"], "ready");
  EXPECT_EQ(mine["driver_version"], "0.9.8.1");
  EXPECT_TRUE(mine["devices"].empty());
  auto device = plug("1-2");
  ASSERT_TRUE(eventually([&] {
    return is_ready(id);
  }));
  auto entry = status()["devices"][0];
  EXPECT_EQ(entry["busid"], "1-2");
  EXPECT_EQ(entry["name"], "A stick");
  EXPECT_EQ(entry["error"], "");
  EXPECT_TRUE(status("tablet")["devices"].empty());
  auto guest = status("guest");
  EXPECT_EQ(guest["allowed"], false);
  EXPECT_TRUE(guest["devices"].empty());
}

TEST_F(UsbTest, OtherUpgradesGetACleanAnswer) {
  begin();
  auto odd = connect().ask("GET", "/hello", "Connection: Upgrade\r\nUpgrade: h2c\r\n");
  EXPECT_EQ(odd.status, 404);
  EXPECT_EQ(odd.error(), "not_found");
  EXPECT_EQ(connect().ask("GET", "/usb/attach?busid=1-2&kind=other", "Connection: Upgrade\r\nUpgrade: websocket\r\n").status, 400);
  EXPECT_EQ(connect().ask("POST", "/usb/attach?busid=1-2&kind=other", "Connection: Upgrade\r\nUpgrade: rz-usb\r\n").status, 400);
  EXPECT_EQ(connect().ask("GET", "/usb/attach?busid=1-2&kind=other").status, 400);
  EXPECT_EQ(connect("stranger").ask("GET", "/usb/attach?busid=1-2&kind=other", "Connection: Upgrade\r\nUpgrade: rz-usb\r\n").status, 401);
  EXPECT_THROW({
    client_t nobody(port, nullptr);
    if (!nobody.attach("1-2").status) {
      throw std::runtime_error("refused");
    }
  },
               std::exception);
  auto again = connect();
  EXPECT_EQ(again.ask("GET", "/hello").body, "hello");
  EXPECT_EQ(again.ask("GET", "/hello").body, "hello");
  EXPECT_EQ(again.attach("1-2").status, 101);
  EXPECT_EQ(again.import("1-2"), "1-2");
  EXPECT_TRUE(again.echo("kept alive first"));
}

TEST_F(UsbTest, BadRequestsAreRefused) {
  begin();
  EXPECT_EQ(connect().attach("1-2%20--stop").error(), "bad_request");
  EXPECT_EQ(connect().attach("1-2&busid=1-3").error(), "bad_request");
  EXPECT_EQ(connect().attach("1-2", "ok", "keyboard").error(), "bad_request");
  EXPECT_EQ(connect().attach("1-2", "%FF%FE").error(), "bad_request");
  auto guest = connect("guest");
  auto answer = guest.attach("1-2");
  EXPECT_EQ(answer.status, 403);
  EXPECT_EQ(answer.error(), "not_allowed");
  EXPECT_TRUE(guest.closed_within(3s));
  EXPECT_TRUE(driver->calls().empty());
}

TEST_F(UsbTest, DriverMissingOrBroken) {
  host->state = "missing";
  begin();
  auto answer = connect().attach("1-2");
  EXPECT_EQ(answer.status, 503);
  EXPECT_EQ(answer.error(), "driver_missing");
  EXPECT_EQ(status()["driver"], "missing");
  EXPECT_EQ(usb::driver().state, "missing");
  finish();
  host->state = "broken";
  begin();
  EXPECT_EQ(connect().attach("1-2").error(), "driver_broken");
  EXPECT_TRUE(status()["devices"].empty());
  EXPECT_TRUE(driver->calls().empty());
}

TEST_F(UsbTest, MovesMoreThan200MegabytesBothWays) {
  std::promise<std::string> there;
  driver->traffic = [&there](tcp::socket &socket) {
    there.set_value(duplex(socket, 11, BIG, BIG));
  };
  begin();
  auto device = plug("1-2");
  auto from = clock_t_::now();
  auto here = device->exchange(22, BIG, BIG);
  auto took = std::chrono::duration<double>(clock_t_::now() - from).count();
  EXPECT_EQ(here, expected_sum(11, BIG));
  EXPECT_EQ(there.get_future().get(), expected_sum(22, BIG));
  std::cout << "moved " << (BIG >> 20) << " MB each way in " << took << " s\n";
  device->drop();
  EXPECT_TRUE(clean());
}

TEST_F(UsbTest, SlowReaderHoldsTheDriverBack) {
  constexpr std::uint64_t size = 96ULL << 20;
  std::atomic<std::uint64_t> sent {0};
  driver->traffic = [&sent](tcp::socket &socket) {
    duplex(socket, 5, size, 0, &sent);
  };
  begin();
  auto device = plug("1-2");
  std::uint64_t held = 0;
  std::thread watch([&] {
    std::this_thread::sleep_for(2500ms);
    held = sent;
  });
  auto sum = device->exchange(6, 0, size, 3s);
  watch.join();
  EXPECT_EQ(sum, expected_sum(5, size));
  EXPECT_LT(held, 24ULL << 20);
  std::cout << "driver was held at " << held / 1024 << " KB while nobody read\n";
}

TEST_F(UsbTest, GoesOnWhileTheServerIsBusy) {
  begin();
  auto device = plug("1-2");
  ASSERT_TRUE(device->echo("first"));
  auto busy = std::async(std::launch::async, [this] {
    return connect().ask("GET", "/busy").body;
  });
  std::this_thread::sleep_for(300ms);
  auto from = clock_t_::now();
  for (int count = 0; count < 200; ++count) {
    ASSERT_TRUE(device->echo("still here " + std::to_string(count)));
  }
  EXPECT_LT(clock_t_::now() - from, 1s);
  EXPECT_EQ(busy.get(), "done");
}

TEST_F(UsbTest, LaptopUnplugs) {
  begin();
  auto device = plug("3-1.4", "laptop", "phone");
  ASSERT_TRUE(eventually([&] {
    return is_ready(id);
  }));
  EXPECT_TRUE(fs::exists(record));
  device->drop();
  EXPECT_TRUE(clean());
  EXPECT_EQ(driver->dropped_while_open, 0);
  auto calls = driver->calls();
  ASSERT_EQ(calls.size(), 3U);
  EXPECT_NE(calls[0].find("--remote 127.0.0.1 --bus-id 3-1.4 --once --terse"), std::string::npos);
  EXPECT_EQ(calls[1], "detach --port 1");
  EXPECT_NE(calls[2].find("--bus-id 3-1.4 --stop"), std::string::npos);
  EXPECT_TRUE(status()["devices"].empty());
  EXPECT_TRUE(problems.empty());
}

TEST_F(UsbTest, DriverUnplugs) {
  begin();
  auto device = plug("1-2");
  ASSERT_TRUE(eventually([&] {
    return is_ready(id);
  }));
  driver->pull(1);
  EXPECT_TRUE(device->closed_within(3s));
  EXPECT_TRUE(clean());
  EXPECT_TRUE(status()["devices"].empty());
}

TEST_F(UsbTest, SamePortComesStraightBack) {
  begin();
  for (int count = 0; count < 5; ++count) {
    auto device = plug("1-2", "laptop", "phone");
    EXPECT_TRUE(device->echo("round " + std::to_string(count)));
    device->drop();
  }
  auto last = plug("1-2", "laptop", "phone");
  EXPECT_TRUE(last->echo("again"));
  auto twice = connect().attach("1-2");
  EXPECT_EQ(twice.status, 409);
  EXPECT_EQ(twice.error(), "already_connected");
  auto other = plug("1-2", "tablet");
  EXPECT_TRUE(other->echo("another laptop, same port name"));
}

TEST_F(UsbTest, ToolFails) {
  driver->mode = driver_t::mode_e::fail;
  begin();
  auto device = connect();
  EXPECT_EQ(device.attach("1-2").status, 101);
  EXPECT_TRUE(device.closed_within(3s));
  auto entry = status()["devices"][0];
  EXPECT_EQ(entry["state"], "failed");
  EXPECT_EQ(entry["error"], "driver_failed");
  EXPECT_TRUE(clean());
  EXPECT_FALSE(problems.empty());
  driver->mode = driver_t::mode_e::normal;
  auto again = plug("1-2");
  EXPECT_TRUE(again->echo("works now"));
  EXPECT_EQ(status()["devices"].size(), 1U);
}

TEST_F(UsbTest, ToolHangs) {
  driver->mode = driver_t::mode_e::hang;
  begin([](usb::options_t &options) {
    options.limits.attach = 1s;
    options.limits.settle = 300ms;
  });
  auto from = clock_t_::now();
  auto device = connect();
  EXPECT_EQ(device.attach("1-2").status, 101);
  EXPECT_TRUE(device.closed_within(3s));
  EXPECT_LT(clock_t_::now() - from, 2500ms);
  auto entry = status()["devices"][0];
  EXPECT_EQ(entry["state"], "failed");
  EXPECT_EQ(entry["error"], "timed_out");
  EXPECT_TRUE(clean());
  bool alive = false;
  for (const auto &call : driver->calls()) {
    alive |= call.find("--once") != call.npos;
  }
  EXPECT_TRUE(alive);
}

TEST_F(UsbTest, LaptopRefusesTheDevice) {
  begin();
  auto device = connect();
  EXPECT_EQ(device.attach("1-2").status, 101);
  EXPECT_EQ(device.import("1-2", 4), "1-2");
  EXPECT_TRUE(device.closed_within(3s));
  EXPECT_TRUE(eventually([this] {
    auto devices = status()["devices"];
    return devices.size() == 1 && devices[0]["error"] == "driver_failed";
  }));
  EXPECT_TRUE(clean());
}

TEST_F(UsbTest, LaptopLeavesWhileConnecting) {
  driver->mode = driver_t::mode_e::silent;
  begin();
  auto device = connect();
  EXPECT_EQ(device.attach("1-2").status, 101);
  std::this_thread::sleep_for(300ms);
  device.drop();
  EXPECT_TRUE(clean());
  EXPECT_TRUE(eventually([this] {
    return status()["devices"].empty();
  }));
}

TEST_F(UsbTest, AnotherProgramConnectsFirst) {
  driver->mode = driver_t::mode_e::intruder;
  begin();
  auto device = plug("1-2");
  EXPECT_TRUE(driver->stranger_closed);
  EXPECT_TRUE(device->echo("the real one got in"));
  device->drop();
  EXPECT_TRUE(clean());
  EXPECT_EQ(problems.size(), 1U);
}

TEST_F(UsbTest, OnlyTheSystemMayConnect) {
  host->real_pid = true;
  begin([](usb::options_t &options) {
    options.limits.attach = 1500ms;
  });
  auto device = connect();
  EXPECT_EQ(device.attach("1-2").status, 101);
  EXPECT_TRUE(device.closed_within(4s));
  EXPECT_EQ(status()["devices"][0]["state"], "failed");
  EXPECT_TRUE(clean());
}

TEST_F(UsbTest, RightRemovedDuringATransfer) {
  std::atomic<std::uint64_t> sent {0};
  driver->traffic = [&sent](tcp::socket &socket) {
    duplex(socket, 1, 4ULL << 30, 4ULL << 30, &sent);
  };
  begin();
  auto device = plug("1-2");
  auto other = plug("1-2", "tablet");
  ASSERT_TRUE(eventually([&] {
    return driver->plugged() == 2;
  }));
  std::atomic<clock_t_::rep> ended {0};
  auto moving = std::async(std::launch::async, [&] {
    auto sum = device->exchange(2, 4ULL << 30, 4ULL << 30);
    ended = clock_t_::now().time_since_epoch().count();
    return sum;
  });
  std::this_thread::sleep_for(700ms);
  auto early = sent.load();
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(ended, 0);
  EXPECT_GT(sent, early);
  auto from = clock_t_::now();
  usb::set_right("laptop", false);
  EXPECT_EQ(moving.get(), "");
  auto took = clock_t_::duration(ended.load()) - from.time_since_epoch();
  EXPECT_GT(took, 0ms);
  EXPECT_LT(took, 500ms);
  std::cout << "moved " << (sent >> 20) << " MB, then ended after " << std::chrono::duration_cast<std::chrono::microseconds>(took).count() << " us\n";
  EXPECT_TRUE(eventually([&] {
    return driver->plugged() == 1 && driver->waiting() == 0;
  }));
  auto now = status();
  EXPECT_EQ(now["allowed"], false);
  EXPECT_TRUE(now["devices"].empty());
  EXPECT_EQ(connect().attach("1-2").status, 403);
  EXPECT_EQ(status("tablet")["devices"].size(), 1U);
  usb::set_right("laptop", true);
  EXPECT_EQ(status()["allowed"], true);
}

TEST_F(UsbTest, EightAtOnceAndNotNine) {
  constexpr std::uint64_t size = 24ULL << 20;
  std::mutex sums_mutex;
  std::multiset<std::string> there;
  driver->traffic = [&](tcp::socket &socket) {
    auto sum = duplex(socket, 7, size, size);
    std::lock_guard lock(sums_mutex);
    there.insert(sum);
  };
  begin();
  std::vector<std::unique_ptr<client_t>> devices;
  for (int count = 1; count <= 8; ++count) {
    devices.push_back(plug("1-" + std::to_string(count), count % 2 ? "laptop" : "tablet"));
  }
  auto ninth = connect().attach("2-1");
  EXPECT_EQ(ninth.status, 429);
  EXPECT_EQ(ninth.error(), "too_many");
  std::vector<std::future<std::string>> moving;
  for (int count = 0; count < 8; ++count) {
    moving.push_back(std::async(std::launch::async, [&, count] {
      return devices[count]->exchange(100 + count, size, size);
    }));
  }
  auto wanted = expected_sum(7, size);
  for (auto &one : moving) {
    EXPECT_EQ(one.get(), wanted);
  }
  ASSERT_TRUE(eventually([&] {
    std::lock_guard lock(sums_mutex);
    return there.size() == 8;
  }));
  for (int count = 0; count < 8; ++count) {
    EXPECT_TRUE(there.contains(expected_sum(100 + count, size)));
  }
  devices[0]->drop();
  ASSERT_TRUE(eventually([&] {
    return driver->plugged() == 7;
  }));
  driver->traffic = nullptr;
  devices.clear();
  EXPECT_TRUE(clean());
}

TEST_F(UsbTest, StopDuringTransfers) {
  std::atomic<std::uint64_t> sent {0};
  driver->traffic = [&sent](tcp::socket &socket) {
    duplex(socket, 1, 4ULL << 30, 4ULL << 30, &sent);
  };
  begin();
  std::vector<std::unique_ptr<client_t>> devices;
  std::vector<std::future<std::string>> moving;
  for (int count = 1; count <= 4; ++count) {
    devices.push_back(plug("1-" + std::to_string(count)));
  }
  for (auto &device : devices) {
    moving.push_back(std::async(std::launch::async, [&device] {
      return device->exchange(2, 4ULL << 30, 4ULL << 30);
    }));
  }
  std::this_thread::sleep_for(700ms);
  auto early = sent.load();
  std::this_thread::sleep_for(100ms);
  EXPECT_GT(sent, early);
  auto from = clock_t_::now();
  finish();
  auto took = clock_t_::now() - from;
  EXPECT_LT(took, 4s);
  std::cout << "stopped in " << std::chrono::duration_cast<std::chrono::milliseconds>(took).count() << " ms\n";
  for (auto &one : moving) {
    EXPECT_EQ(one.get(), "");
  }
  EXPECT_EQ(driver->plugged(), 0U);
  EXPECT_EQ(driver->waiting(), 0U);
  EXPECT_FALSE(fs::exists(record));
}

TEST_F(UsbTest, StopWhileTheToolHangs) {
  driver->mode = driver_t::mode_e::hang;
  begin([](usb::options_t &options) {
    options.limits.attach = 30s;
  });
  auto device = connect();
  EXPECT_EQ(device.attach("1-2").status, 101);
  std::this_thread::sleep_for(300ms);
  auto from = clock_t_::now();
  finish();
  EXPECT_LT(clock_t_::now() - from, 5s);
  EXPECT_FALSE(fs::exists(record));
}

TEST_F(UsbTest, LeftoversAreRemovedAndOthersAreNot) {
  {
    std::ofstream out(record);
    out << R"([{"port":50001,"busid":"1-2"},{"port":50002,"busid":"1-3"},{"port":5,"busid":"1-4"},{"port":50003,"busid":"1-2 --stop-all"},7])";
  }
  driver->pretend(1, {3240, "1-2"});
  driver->pretend(2, {50001, "1-2"});
  driver->pretend(3, {50002, "9-9"});
  driver->pretend_waiting({50002, "1-3"});
  driver->pretend_waiting({3240, "5-5"});
  begin();
  EXPECT_TRUE(eventually([this] {
    return !fs::exists(record);
  }));
  EXPECT_TRUE(driver->has(1));
  EXPECT_FALSE(driver->has(2));
  EXPECT_TRUE(driver->has(3));
  EXPECT_EQ(driver->waiting(), 1U);
  for (const auto &call : driver->calls()) {
    EXPECT_EQ(call.find("--stop-all"), std::string::npos);
    EXPECT_EQ(call.find("--all"), std::string::npos);
  }
}

TEST_F(UsbTest, Eject) {
  begin();
  auto device = plug("1-2");
  auto path = "/usb/eject?id=" + id;
  ASSERT_TRUE(eventually([&] {
    return is_ready(id);
  }));
  EXPECT_EQ(connect().ask("POST", "/usb/eject?id=0011223344556677").status, 404);
  EXPECT_EQ(connect("tablet").ask("POST", path).status, 404);
  EXPECT_EQ(connect("guest").ask("POST", path).status, 403);
  host->result = usb::removal_e::in_use;
  auto busy = connect().ask("POST", path);
  EXPECT_EQ(busy.status, 409);
  EXPECT_EQ(busy.error(), "in_use");
  EXPECT_EQ(host->ejected, 1);
  EXPECT_TRUE(device->echo("still plugged in"));
  host->result = usb::removal_e::failed;
  EXPECT_EQ(connect().ask("POST", path).status, 500);
  EXPECT_TRUE(device->echo("still plugged in"));
  host->result = usb::removal_e::done;
  host->hold = true;
  auto asking = std::async(std::launch::async, [&] {
    return connect().ask("POST", path);
  });
  ASSERT_TRUE(eventually([&] {
    return host->ejected == 1;
  }));
  std::this_thread::sleep_for(200ms);
  EXPECT_TRUE(device->echo("written data still gets through"));
  EXPECT_EQ(connect().ask("POST", path).error(), "in_use");
  host->let_go();
  auto done = asking.get();
  EXPECT_EQ(done.status, 200);
  EXPECT_EQ(done.value()["ok"], true);
  EXPECT_TRUE(device->closed_within(3s));
  EXPECT_TRUE(clean());
  auto second = plug("1-3");
  ASSERT_TRUE(eventually([&] {
    return is_ready(id);
  }));
  host->result = usb::removal_e::in_use;
  EXPECT_EQ(connect().ask("POST", "/usb/eject?force=1&id=" + id).status, 200);
  EXPECT_TRUE(second->closed_within(3s));
  EXPECT_TRUE(clean());
}

TEST_F(UsbTest, StopDuringAnEject) {
  begin();
  auto device = plug("1-2");
  ASSERT_TRUE(eventually([&] {
    return is_ready(id);
  }));
  host->hold = true;
  auto asking = std::async(std::launch::async, [&] {
    return connect().ask("POST", "/usb/eject?id=" + id).status;
  });
  ASSERT_TRUE(eventually([&] {
    return host->ejected == 1;
  }));
  auto from = clock_t_::now();
  finish();
  EXPECT_LT(clock_t_::now() - from, 3s);
  asking.get();
  EXPECT_EQ(driver->plugged(), 0U);
  host->let_go();
  std::this_thread::sleep_for(300ms);
}

TEST_F(UsbTest, NothingIsLeftBehind) {
  begin();
  auto round = [this](int count) {
    auto device = plug("1-2");
    EXPECT_TRUE(device->echo("x"));
    if (count % 2) {
      device->drop();
    } else {
      EXPECT_TRUE(eventually([&] {
        return driver->plugged() == 1;
      }));
      driver->pull(1);
      EXPECT_TRUE(device->closed_within(3s));
    }
    EXPECT_TRUE(clean());
    driver->reap();
  };
  for (int count = 0; count < 6; ++count) {
    round(count);
  }
  std::this_thread::sleep_for(500ms);
  DWORD before = 0;
  GetProcessHandleCount(GetCurrentProcess(), &before);
  for (int count = 0; count < 40; ++count) {
    round(count);
  }
  std::this_thread::sleep_for(500ms);
  DWORD after = 0;
  GetProcessHandleCount(GetCurrentProcess(), &after);
  std::cout << "handles " << before << " then " << after << "\n";
  EXPECT_LE(after, before + 10);
}

TEST_F(UsbTest, ManyThingsAtOnce) {
  begin([](usb::options_t &options) {
    options.limits.attach = 5s;
  });
  std::atomic_bool over {false};
  std::atomic_int plugs {0};
  std::vector<std::thread> people;
  for (int person = 0; person < 6; ++person) {
    people.emplace_back([&, person] {
      std::mt19937 dice(person + 1);
      auto name = person % 2 ? "laptop"s : "tablet"s;
      while (!over) {
        try {
          client_t device(port, &creds_of(name));
          auto busid = "1-" + std::to_string(person + 1);
          auto answer = device.attach(busid);
          if (answer.status != 101) {
            continue;
          }
          auto moment = dice() % 5;
          if (moment == 0) {
            device.drop();
            continue;
          }
          if (device.import(busid, moment == 1 ? 4 : 0).empty()) {
            continue;
          }
          if (moment > 1 && device.echo(std::string(dice() % 200000 + 1, 'z'))) {
            ++plugs;
          }
          if (moment == 2) {
            client_t(port, &creds_of(name)).ask("POST", "/usb/eject?id=" + answer.headers["X-Usb-Id"] + (dice() % 2 ? "&force=1" : ""));
          }
        } catch (const std::exception &) {
        }
      }
    });
  }
  std::thread owner([&] {
    std::mt19937 dice(99);
    while (!over) {
      usb::set_right("laptop", false);
      std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 60));
      usb::set_right("laptop", true);
      driver->pull(static_cast<int>(dice() % 6) + 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 300));
      status("tablet");
    }
  });
  std::this_thread::sleep_for(15s);
  over = true;
  for (auto &person : people) {
    person.join();
  }
  owner.join();
  EXPECT_TRUE(clean());
  EXPECT_GT(plugs, 20);
  std::cout << "devices that worked: " << plugs << "\n";
}
#endif

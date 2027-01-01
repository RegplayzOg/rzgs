#include "usb.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <mstcpip.h>

#include <nlohmann/json.hpp>
#include <openssl/rand.h>

using namespace std::literals;

namespace usb {
  namespace {
    namespace asio = boost::asio;
    namespace fs = std::filesystem;
    using tcp = asio::ip::tcp;
    using error_code = boost::system::error_code;
    using clock_t = std::chrono::steady_clock;
    using millis_t = std::chrono::milliseconds;
    using json = nlohmann::json;
    using shared_stream_t = std::shared_ptr<stream_t>;

    constexpr std::size_t MAX_DEVICES = 8;
    constexpr std::size_t MAX_SLOTS = 16;
    constexpr std::size_t MAX_RECORDS = 64;
    constexpr std::size_t MAX_FAILED = 16;
    constexpr int SAVE_ATTEMPTS = 12;
    constexpr auto SAVE_PAUSE = 25ms;
    constexpr std::size_t BUFFER = 64 << 10;
    constexpr std::uint32_t USUAL_CHUNK = 64 << 10;
    constexpr std::uint32_t MAX_CHUNK = 1 << 20;
    constexpr std::uint32_t CHUNK_STEP = 4 << 10;
    constexpr auto DRIVER_KEEP = 3s;
    constexpr auto LOOK_EVERY = 1000ms;
    constexpr int MAX_ACCEPT_FAILURES = 100;

    std::string dump(const json &value) {
      return value.dump(-1, ' ', false, json::error_handler_t::replace);
    }

    std::string problem(const std::string &code) {
      return dump({{"error", code}});
    }

    std::string response_head(int status) {
      switch (status) {
        case 400:
          return "HTTP/1.1 400 Bad Request\r\n";
        case 403:
          return "HTTP/1.1 403 Forbidden\r\n";
        case 404:
          return "HTTP/1.1 404 Not Found\r\n";
        case 409:
          return "HTTP/1.1 409 Conflict\r\n";
        case 429:
          return "HTTP/1.1 429 Too Many Requests\r\n";
        default:
          return "HTTP/1.1 503 Service Unavailable\r\n";
      }
    }

    std::string new_id() {
      std::array<unsigned char, 8> bytes {};
      if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("no random numbers");
      }
      std::string id;
      for (auto byte : bytes) {
        id += "0123456789abcdef"[byte >> 4];
        id += "0123456789abcdef"[byte & 15];
      }
      return id;
    }

    std::string argument(const args_t &args, const std::string &name) {
      auto found = args.find(name);
      return found == args.end() ? ""s : found->second;
    }

    struct wish_t {
      std::string model;
      std::uint32_t bytes = 0;
    };

    std::optional<wish_t> transfer_wish(const args_t &args) {
      wish_t wish;
      if (!args.contains("vendor") && !args.contains("product") && !args.contains("chunk")) {
        return wish;
      }
      auto bytes = argument(args, "chunk");
      auto digits = std::ranges::all_of(bytes, [](char letter) {
        return letter >= '0' && letter <= '9';
      });
      for (const auto &name : {"vendor"s, "product"s}) {
        auto value = argument(args, name);
        std::ranges::transform(value, value.begin(), [](char letter) {
          return letter >= 'a' && letter <= 'f' ? static_cast<char>(letter - 'a' + 'A') : letter;
        });
        if (args.count(name) != 1 || value.size() != 4) {
          return std::nullopt;
        }
        wish.model += value;
      }
      if (!valid_model(wish.model) || args.count("chunk") != 1 || bytes.empty() || bytes.size() > 10 || !digits) {
        return std::nullopt;
      }
      wish.bytes = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::stoull(bytes), MAX_CHUNK)) / CHUNK_STEP * CHUNK_STEP;
      return wish;
    }

    void tune(tcp::socket &socket) {
      error_code ec;
      socket.set_option(tcp::no_delay(true), ec);
      socket.set_option(asio::socket_base::keep_alive(true), ec);
      SOCKET handle = socket.native_handle();
      for (auto [name, value] : {std::pair<int, DWORD> {TCP_KEEPIDLE, 10}, {TCP_KEEPINTVL, 5}, {TCP_KEEPCNT, 4}, {TCP_MAXRT, 30}}) {
        setsockopt(handle, IPPROTO_TCP, name, reinterpret_cast<const char *>(&value), sizeof(value));
      }
      SetHandleInformation(reinterpret_cast<HANDLE>(handle), HANDLE_FLAG_INHERIT, 0);
    }

    shared_stream_t adopt(asio::io_context &io, stream_t &old) {
      static asio::ssl::context blank(asio::ssl::context::tls_server);
      auto executor = old.get_executor();
      stream_t moved(std::move(old));
      old = stream_t(tcp::socket(executor), blank);
      error_code ec;
      auto protocol = moved.next_layer().local_endpoint(ec).protocol();
      if (ec) {
        return nullptr;
      }
      auto handle = moved.next_layer().release(ec);
      if (ec) {
        return nullptr;
      }
      tcp::socket socket(io);
      socket.assign(protocol, handle, ec);
      if (ec) {
        closesocket(handle);
        return nullptr;
      }
      auto tls = moved.native_handle();
      SSL_up_ref(tls);
      auto stream = std::make_shared<stream_t>(std::move(socket), tls);
      tune(stream->next_layer());
      return stream;
    }

    class event_t {
    public:
      event_t():
          handle(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
        if (!handle) {
          throw std::runtime_error("no event");
        }
      }

      event_t(const event_t &) = delete;
      event_t &operator=(const event_t &) = delete;

      ~event_t() {
        CloseHandle(handle);
      }

      void set() {
        SetEvent(handle);
      }

      bool wait(millis_t limit) {
        return WaitForSingleObject(handle, static_cast<DWORD>(limit.count())) == WAIT_OBJECT_0;
      }

      HANDLE get() const {
        return handle;
      }

    private:
      HANDLE handle;
    };

    class parting_t: public std::enable_shared_from_this<parting_t> {
    public:
      parting_t(asio::io_context &io, shared_stream_t stream, std::string text, millis_t limit):
          stream(std::move(stream)),
          text(std::move(text)),
          limit(limit),
          timer(io) {
      }

      void start() {
        timer.expires_after(limit);
        timer.async_wait([self = shared_from_this()](const error_code &ec) {
          if (!ec) {
            self->close();
          }
        });
        asio::async_write(*stream, asio::buffer(text), [self = shared_from_this()](const error_code &ec, std::size_t) {
          if (ec) {
            self->close();
            return;
          }
          self->stream->async_shutdown([self](const error_code &) {
            self->close();
          });
        });
      }

    private:
      void close() {
        error_code ec;
        timer.cancel();
        stream->next_layer().close(ec);
      }

      shared_stream_t stream;
      std::string text;
      millis_t limit;
      asio::steady_timer timer;
    };

    enum class cause_e {
      none,
      client,
      driver,
      asked
    };

    class pipe_t: public std::enable_shared_from_this<pipe_t> {
    public:
      pipe_t(asio::io_context &io, shared_stream_t client, tcp::acceptor acceptor, std::string head, std::uint32_t system, millis_t goodbye, std::function<void()> ended):
          io(io),
          client(std::move(client)),
          acceptor(std::move(acceptor)),
          local(io),
          timer(io),
          head(std::move(head)),
          system(system),
          goodbye(goodbye),
          ended(std::move(ended)) {
      }

      void open() {
        asio::post(io, [self = shared_from_this()] {
          self->greet();
          self->accept();
        });
      }

      void end() {
        asio::post(io, [self = shared_from_this()] {
          self->finish(cause_e::asked);
        });
      }

      void release() {
        asio::post(io, [self = shared_from_this()] {
          self->finish(cause_e::asked);
          self->close_local();
        });
      }

      bool linked() const {
        return is_linked;
      }

      cause_e cause() const {
        return ended_by;
      }

      int strangers() const {
        return refused;
      }

    private:
      void greet() {
        if (done) {
          return;
        }
        writing = true;
        asio::async_write(*client, asio::buffer(head), [self = shared_from_this()](const error_code &ec, std::size_t) {
          self->writing = false;
          if (self->done) {
            self->part();
            return;
          }
          if (ec) {
            self->finish(cause_e::client);
            return;
          }
          self->greeted = true;
          self->pull();
          self->push();
        });
      }

      void accept() {
        if (done) {
          return;
        }
        acceptor.async_accept([self = shared_from_this()](const error_code &ec, tcp::socket peer) {
          if (self->done) {
            return;
          }
          if (ec) {
            if (++self->failures > MAX_ACCEPT_FAILURES) {
              self->finish(cause_e::driver);
            } else {
              self->accept();
            }
            return;
          }
          if (peer_pid(peer.native_handle()) != self->system) {
            ++self->refused;
            error_code ignored;
            peer.close(ignored);
            self->accept();
            return;
          }
          error_code ignored;
          self->acceptor.close(ignored);
          self->local = std::move(peer);
          tune(self->local);
          self->is_linked = true;
          self->push();
        });
      }

      void pull() {
        client->async_read_some(asio::buffer(up), [self = shared_from_this()](const error_code &ec, std::size_t size) {
          if (self->done) {
            return;
          }
          if (ec || !self->is_linked) {
            self->finish(cause_e::client);
            return;
          }
          asio::async_write(self->local, asio::buffer(self->up, size), [self](const error_code &ec, std::size_t) {
            if (ec) {
              self->is_linked = false;
              self->finish(cause_e::driver);
            } else if (!self->done) {
              self->pull();
            }
          });
        });
      }

      void push() {
        if (!greeted || !is_linked || done) {
          return;
        }
        local.async_read_some(asio::buffer(down), [self = shared_from_this()](const error_code &ec, std::size_t size) {
          if (ec) {
            self->is_linked = false;
            self->finish(cause_e::driver);
            return;
          }
          if (self->done) {
            return;
          }
          self->writing = true;
          asio::async_write(*self->client, asio::buffer(self->down, size), [self](const error_code &ec, std::size_t) {
            self->writing = false;
            if (self->done) {
              self->part();
            } else if (ec) {
              self->finish(cause_e::client);
            } else {
              self->push();
            }
          });
        });
      }

      void finish(cause_e cause) {
        if (done) {
          return;
        }
        done = true;
        ended_by = cause;
        error_code ec;
        acceptor.close(ec);
        timer.expires_after(goodbye);
        timer.async_wait([self = shared_from_this()](const error_code &ec) {
          if (!ec) {
            self->close_client();
          }
        });
        if (!writing) {
          part();
        }
        if (auto tell = std::exchange(ended, nullptr)) {
          tell();
        }
      }

      void part() {
        if (!client->next_layer().is_open()) {
          return;
        }
        client->async_shutdown([self = shared_from_this()](const error_code &) {
          self->close_client();
        });
      }

      void close_client() {
        error_code ec;
        timer.cancel();
        client->next_layer().close(ec);
      }

      void close_local() {
        error_code ec;
        is_linked = false;
        if (local.is_open()) {
          local.shutdown(tcp::socket::shutdown_both, ec);
          local.close(ec);
        }
      }

      asio::io_context &io;
      shared_stream_t client;
      tcp::acceptor acceptor;
      tcp::socket local;
      asio::steady_timer timer;
      std::string head;
      std::uint32_t system;
      millis_t goodbye;
      std::function<void()> ended;
      std::array<char, BUFFER> up;
      std::array<char, BUFFER> down;
      std::atomic_bool is_linked {false};
      std::atomic<cause_e> ended_by {cause_e::none};
      std::atomic_int refused {0};
      int failures = 0;
      bool greeted = false;
      bool writing = false;
      bool done = false;
    };

    struct place_t {
      std::uint16_t tcp = 0;
      std::string busid;

      bool operator==(const place_t &) const = default;
    };

    struct written_t {
      std::string model;
      std::uint32_t bytes = 0;
      bool key = false;
    };

    class record_t {
    public:
      explicit record_t(fs::path path):
          file(std::move(path)),
          all(load()) {
      }

      std::vector<place_t> places() {
        std::lock_guard lock(mutex);
        return all.places;
      }

      std::vector<written_t> chunks() {
        std::lock_guard lock(mutex);
        return all.chunks;
      }

      bool add(const place_t &place) {
        std::lock_guard lock(mutex);
        if (std::ranges::find(all.places, place) == all.places.end()) {
          if (all.places.size() >= MAX_RECORDS) {
            all.places.erase(all.places.begin());
          }
          all.places.push_back(place);
        }
        return save();
      }

      bool remove(const place_t &place) {
        std::lock_guard lock(mutex);
        std::erase(all.places, place);
        return save();
      }

      bool clear_places() {
        std::lock_guard lock(mutex);
        all.places.clear();
        return save();
      }

      bool add(const written_t &chunk) {
        std::lock_guard lock(mutex);
        forget(chunk.model);
        if (all.chunks.size() >= MAX_RECORDS) {
          return false;
        }
        all.chunks.push_back(chunk);
        if (!save()) {
          forget(chunk.model);
          return false;
        }
        return true;
      }

      bool remove_chunk(const std::string &model) {
        std::lock_guard lock(mutex);
        forget(model);
        return save();
      }

    private:
      struct all_t {
        std::vector<place_t> places;
        std::vector<written_t> chunks;
      };

      void forget(const std::string &model) {
        std::erase_if(all.chunks, [&model](const written_t &one) {
          return one.model == model;
        });
      }

      all_t load() const {
        all_t all;
        std::ifstream in(file, std::ios::binary);
        if (!in) {
          return all;
        }
        auto value = json::parse(in, nullptr, false);
        if (!value.is_array()) {
          return all;
        }
        auto has = [](const json &entry, const char *name, json::value_t kind) {
          auto found = entry.find(name);
          return found != entry.end() && found->type() == kind;
        };
        for (const auto &entry : value) {
          if (!entry.is_object()) {
            continue;
          }
          if (has(entry, "port", json::value_t::number_unsigned) && has(entry, "busid", json::value_t::string)) {
            auto port = entry["port"].get<std::uint64_t>();
            auto busid = entry["busid"].get<std::string>();
            if (port >= 1024 && port <= 65535 && valid_busid(busid) && all.places.size() < MAX_RECORDS) {
              all.places.push_back({static_cast<std::uint16_t>(port), std::move(busid)});
            }
          } else if (has(entry, "model", json::value_t::string) && has(entry, "chunk", json::value_t::number_unsigned) && has(entry, "key", json::value_t::boolean)) {
            auto model = entry["model"].get<std::string>();
            auto bytes = entry["chunk"].get<std::uint64_t>();
            if (valid_model(model) && bytes > USUAL_CHUNK && bytes <= MAX_CHUNK && all.chunks.size() < MAX_RECORDS) {
              all.chunks.push_back({std::move(model), static_cast<std::uint32_t>(bytes), entry["key"].get<bool>()});
            }
          }
        }
        return all;
      }

      bool save() const {
        for (int attempt = 0; attempt < SAVE_ATTEMPTS && !file.empty(); ++attempt) {
          if (attempt) {
            std::this_thread::sleep_for(SAVE_PAUSE);
          }
          if (write()) {
            return true;
          }
        }
        return false;
      }

      bool write() const {
        if (all.places.empty() && all.chunks.empty()) {
          std::error_code ec;
          fs::remove(file, ec);
          return !ec;
        }
        auto value = json::array();
        for (const auto &place : all.places) {
          value.push_back({{"port", place.tcp}, {"busid", place.busid}});
        }
        for (const auto &chunk : all.chunks) {
          value.push_back({{"model", chunk.model}, {"chunk", chunk.bytes}, {"key", chunk.key}});
        }
        auto fresh = file;
        fresh += L".new";
        {
          std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
          out << dump(value);
          out.close();
          if (!out) {
            return false;
          }
        }
        return MoveFileExW(fresh.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
      }

      const fs::path file;
      std::mutex mutex;
      all_t all;
    };

    class chunks_t {
    public:
      using log_t = std::function<void(const std::string &text)>;

      chunks_t(std::shared_ptr<host_t> host, record_t &record, log_t log):
          host(std::move(host)),
          record(record),
          log(std::move(log)) {
      }

      void remember() {
        std::lock_guard lock(mutex);
        for (auto &chunk : record.chunks()) {
          auto model = chunk.model;
          mine.try_emplace(model, std::move(chunk), 0);
        }
      }

      void tidy() {
        std::lock_guard lock(mutex);
        for (auto at = mine.begin(); at != mine.end();) {
          auto one = at++;
          if (one->second.users == 0) {
            settle(one);
          }
        }
      }

      bool take(const wish_t &wish) {
        if (wish.bytes <= USUAL_CHUNK) {
          return false;
        }
        std::lock_guard lock(mutex);
        auto found = mine.find(wish.model);
        bool known = found != mine.end();
        auto now = host->chunk(wish.model);
        if (now.value && (!known || now.bytes != found->second.chunk.bytes)) {
          return false;
        }
        if (now.value && now.bytes == wish.bytes) {
          ++found->second.users;
          return true;
        }
        written_t chunk {wish.model, wish.bytes, known ? found->second.chunk.key : !now.key};
        if ((now.value && !host->clear_chunk(wish.model, false)) || !record.add(chunk)) {
          log("USB: a larger transfer size could not be prepared");
          return false;
        }
        found = mine.insert_or_assign(wish.model, use_t {chunk, known ? found->second.users : 0}).first;
        if (!host->set_chunk(wish.model, wish.bytes)) {
          log("USB: a larger transfer size could not be set");
          if (found->second.users == 0) {
            settle(found);
          }
          return false;
        }
        ++found->second.users;
        return true;
      }

      void leave(const std::string &model) {
        std::lock_guard lock(mutex);
        auto found = mine.find(model);
        if (found != mine.end() && --found->second.users <= 0) {
          settle(found);
        }
      }

    private:
      struct use_t {
        written_t chunk;
        int users = 0;
      };

      using place_in_t = std::map<std::string, use_t>::iterator;

      void settle(place_in_t one) {
        const auto &chunk = one->second.chunk;
        auto now = host->chunk(chunk.model);
        bool foreign = now.value && now.bytes != chunk.bytes;
        if (!foreign && !host->clear_chunk(chunk.model, chunk.key)) {
          log("USB: a larger transfer size could not be removed");
          return;
        }
        if (!record.remove_chunk(chunk.model)) {
          log("USB: the list of plugged in devices could not be saved");
        }
        mine.erase(one);
      }

      std::shared_ptr<host_t> host;
      record_t &record;
      log_t log;
      std::mutex mutex;
      std::map<std::string, use_t> mine;
    };

    struct device_t {
      std::string id;
      std::string client;
      std::string busid;
      std::string name;
      std::string kind;
      wish_t wish;
      std::string state = "connecting";
      std::string error;
      std::shared_ptr<pipe_t> pipe;
      event_t ended;
      clock_t::time_point failed_at;
      int port = 0;
      bool running = true;
      bool ending = false;
      bool ejecting = false;
    };

    using shared_device_t = std::shared_ptr<device_t>;

    class question_t {
    public:
      explicit question_t(reply_t reply):
          reply(std::move(reply)) {
      }

      bool answer(int status, const std::string &body) {
        reply_t once;
        {
          std::lock_guard lock(mutex);
          once = std::exchange(reply, nullptr);
        }
        if (once) {
          once(status, body);
        }
        return static_cast<bool>(once);
      }

    private:
      std::mutex mutex;
      reply_t reply;
    };

    class hub_t: public std::enable_shared_from_this<hub_t> {
    public:
      explicit hub_t(options_t options):
          options(std::move(options)),
          record(this->options.record),
          chunks(this->options.host, record, [this](const std::string &text) {
            log(true, text);
          }),
          guard(asio::make_work_guard(io)) {
      }

      ~hub_t() {
        halt();
      }

      void start() {
        thread = std::thread([this] {
          while (true) {
            try {
              io.run();
              return;
            } catch (const std::exception &e) {
              log(true, "USB: "s + e.what());
            }
          }
        });
        chunks.remember();
        launch([self = shared_from_this()] {
          self->chunks.tidy();
          self->tidy();
        });
      }

      void stop() {
        std::vector<std::shared_ptr<question_t>> asked;
        {
          std::lock_guard lock(mutex);
          closed = true;
          asked.swap(questions);
          for (const auto &device : devices) {
            end(device);
          }
        }
        for (const auto &question : asked) {
          question->answer(404, problem("not_found"));
        }
        {
          auto end = clock_t::now() + options.limits.cleanup + 1500ms;
          std::unique_lock lock(mutex);
          if (!quiet.wait_until(lock, end, [this] {
                return std::ranges::none_of(devices, [](const shared_device_t &device) {
                  return device->running;
                });
              })) {
            log(true, "USB: a device did not finish in time while stopping");
          }
          quiet.wait_until(lock, std::min(end, clock_t::now() + 1s), [this] {
            return tasks == 0;
          });
        }
        halt();
      }

      driver_t look() {
        std::lock_guard lock(driver_mutex);
        if (!looked || clock_t::now() - looked_at > DRIVER_KEEP) {
          known = options.host->driver();
          looked_at = clock_t::now();
          looked = true;
        }
        return known;
      }

      void set_right(const std::string &client, bool allowed) {
        std::lock_guard lock(mutex);
        rights[client] = allowed;
        if (allowed) {
          return;
        }
        for (const auto &device : devices) {
          if (device->client == client) {
            end(device);
          }
        }
      }

      void status(const client_t &client, reply_t reply) {
        if (auto driver = glance()) {
          reply(200, describe(client, *driver));
          return;
        }
        auto question = std::make_shared<question_t>(std::move(reply));
        if (!ask(question, [self = shared_from_this(), client, question] {
              question->answer(200, self->describe(client, self->look()));
            })) {
          question->answer(503, problem("stopping"));
        }
      }

      void eject(const client_t &client, const args_t &args, reply_t reply) {
        auto id = argument(args, "id");
        shared_device_t device;
        int port = 0;
        {
          std::unique_lock lock(mutex);
          if (!allowed(client)) {
            lock.unlock();
            reply(403, problem("not_allowed"));
            return;
          }
          auto found = std::ranges::find_if(devices, [&](const shared_device_t &one) {
            return one->id == id && one->client == client.id && one->running && !one->ending;
          });
          if (found == devices.end()) {
            lock.unlock();
            reply(404, problem("not_found"));
            return;
          }
          device = *found;
          port = device->port;
          bool force = argument(args, "force") == "1" || port == 0;
          if (!force && device->ejecting) {
            lock.unlock();
            reply(409, problem("in_use"));
            return;
          }
          if (force) {
            lock.unlock();
            reply(200, R"({"ok":true})");
            lock.lock();
            end(device);
            return;
          }
          device->ejecting = true;
        }
        auto question = std::make_shared<question_t>(std::move(reply));
        if (!ask(question, [self = shared_from_this(), device, port, question] {
              self->remove(device, port, question);
            })) {
          question->answer(404, problem("not_found"));
        }
      }

      void attach(const client_t &client, const args_t &args, stream_t &old) {
        auto stream = adopt(io, old);
        if (!stream) {
          log(true, "USB: a connection could not be taken over");
          return;
        }
        auto busid = argument(args, "busid");
        auto kind = argument(args, "kind");
        auto name = clean_name(argument(args, "name"));
        auto wish = transfer_wish(args);
        if (args.count("busid") != 1 || !valid_busid(busid) || !name || !wish || (kind != "storage" && kind != "phone" && kind != "other")) {
          refuse(std::move(stream), 400, "bad_request");
          return;
        }
        auto device = std::make_shared<device_t>();
        device->id = new_id();
        device->client = client.id;
        device->busid = busid;
        device->name = std::move(*name);
        device->kind = kind;
        if (kind == "storage") {
          device->wish = std::move(*wish);
        }
        int status = 0;
        std::string code;
        {
          std::lock_guard lock(mutex);
          std::tie(status, code) = reserve(client, device);
        }
        if (status) {
          refuse(std::move(stream), status, code);
          return;
        }
        if (!launch([self = shared_from_this(), device, stream]() mutable {
              self->mind(device, std::move(stream));
            })) {
          std::lock_guard lock(mutex);
          std::erase(devices, device);
        }
      }

      void refuse(shared_stream_t stream, int status, const std::string &code) {
        auto body = problem(code);
        auto text = response_head(status) + "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        auto parting = std::make_shared<parting_t>(io, std::move(stream), std::move(text), options.limits.goodbye);
        asio::post(io, [parting] {
          parting->start();
        });
      }

      void refuse(stream_t &old, int status, const std::string &code) {
        if (auto stream = adopt(io, old)) {
          refuse(std::move(stream), status, code);
        }
      }

    private:
      void log(bool problem, const std::string &text) const {
        if (options.log && !halted) {
          options.log(problem, text);
        }
      }

      void check_saved(bool saved) const {
        if (!saved) {
          log(true, "USB: the list of plugged in devices could not be saved");
        }
      }

      void halt() {
        guard.reset();
        io.stop();
        if (thread.joinable()) {
          thread.join();
        }
        halted = true;
      }

      bool launch(std::move_only_function<void()> work) {
        {
          std::lock_guard lock(mutex);
          if (closed) {
            return false;
          }
          ++tasks;
        }
        try {
          std::thread([self = shared_from_this(), work = std::move(work)]() mutable {
            try {
              work();
            } catch (const std::exception &e) {
              self->log(true, "USB: "s + e.what());
            }
            work = nullptr;
            self->finished();
          }).detach();
        } catch (const std::exception &) {
          finished();
          return false;
        }
        return true;
      }

      void finished() {
        std::lock_guard lock(mutex);
        --tasks;
        quiet.notify_all();
      }

      bool ask(const std::shared_ptr<question_t> &question, std::move_only_function<void()> work) {
        {
          std::lock_guard lock(mutex);
          if (closed) {
            return false;
          }
          questions.push_back(question);
        }
        bool started = launch([self = shared_from_this(), question, work = std::move(work)]() mutable {
          try {
            work();
          } catch (const std::exception &e) {
            self->log(true, "USB: "s + e.what());
          }
          question->answer(500, problem("failed"));
          self->forget(question);
        });
        if (!started) {
          forget(question);
        }
        return started;
      }

      void forget(const std::shared_ptr<question_t> &question) {
        std::lock_guard lock(mutex);
        std::erase(questions, question);
      }

      bool allowed(const client_t &client) const {
        auto found = rights.find(client.id);
        return found == rights.end() ? client.allowed : found->second;
      }

      void end(const shared_device_t &device) {
        device->ending = true;
        device->ended.set();
        if (device->pipe) {
          device->pipe->end();
        }
      }

      std::pair<int, std::string> reserve(const client_t &client, const shared_device_t &device) {
        if (closed || !allowed(client)) {
          return {403, "not_allowed"};
        }
        std::size_t live = 0;
        std::size_t slots = 0;
        for (const auto &other : devices) {
          if (!other->running) {
            continue;
          }
          ++slots;
          if (other->ending) {
            continue;
          }
          if (other->client == device->client && other->busid == device->busid) {
            return {409, "already_connected"};
          }
          ++live;
        }
        if (live >= MAX_DEVICES || slots >= MAX_SLOTS) {
          return {429, "too_many"};
        }
        std::erase_if(devices, [&](const shared_device_t &other) {
          return !other->running && other->client == device->client && other->busid == device->busid;
        });
        devices.push_back(device);
        return {0, ""};
      }

      void prune() {
        auto now = clock_t::now();
        std::size_t failed = std::ranges::count_if(devices, [](const shared_device_t &device) {
          return !device->running;
        });
        std::erase_if(devices, [&](const shared_device_t &device) {
          if (device->running || (now - device->failed_at < options.limits.keep_failed && failed <= MAX_FAILED)) {
            return false;
          }
          --failed;
          return true;
        });
      }

      std::optional<driver_t> glance() {
        std::unique_lock lock(driver_mutex, std::try_to_lock);
        if (!lock || !looked || clock_t::now() - looked_at > DRIVER_KEEP) {
          return std::nullopt;
        }
        return known;
      }

      std::string describe(const client_t &client, const driver_t &driver) {
        std::lock_guard lock(mutex);
        prune();
        bool may = allowed(client);
        auto list = json::array();
        for (const auto &device : devices) {
          if (may && device->client == client.id && (!device->ending || !device->error.empty())) {
            list.push_back({{"id", device->id}, {"busid", device->busid}, {"name", device->name}, {"state", device->state}, {"error", device->error}});
          }
        }
        return dump({{"version", 1}, {"allowed", may}, {"driver", driver.state}, {"driver_version", driver.version}, {"devices", list}});
      }

      void remove(const shared_device_t &device, int port, const std::shared_ptr<question_t> &question) {
        auto end_at = clock_t::now() + options.limits.eject;
        auto result = options.host->eject(port);
        for (auto pause = 100ms; result == removal_e::in_use && clock_t::now() + pause < end_at; pause = std::min(pause * 2, 800ms)) {
          if (device->ended.wait(pause)) {
            question->answer(404, problem("not_found"));
            return;
          }
          result = options.host->eject(port);
        }
        if (result != removal_e::done) {
          std::lock_guard lock(mutex);
          device->ejecting = false;
        }
        if (result == removal_e::in_use) {
          question->answer(409, problem("in_use"));
          return;
        }
        if (result == removal_e::failed) {
          log(true, "USB: Windows could not be asked to remove the device on port " + std::to_string(port));
          question->answer(500, problem("failed"));
          return;
        }
        question->answer(200, R"({"ok":true})");
        std::lock_guard lock(mutex);
        end(device);
      }

      bool use(const driver_t &driver, const std::vector<std::string> &args, millis_t limit, std::string &output) {
        tool_t tool;
        if (limit <= 0ms || !tool.start(driver.tool, args)) {
          return false;
        }
        auto how = tool.wait(limit);
        output = tool.output();
        return how == tool_t::wait_e::exited && tool.code() == 0;
      }

      bool undo(const driver_t &driver, const place_t &place, int port, const std::shared_ptr<pipe_t> &pipe) {
        auto end = clock_t::now() + options.limits.cleanup;
        auto left = [&end] {
          return std::min(std::chrono::duration_cast<millis_t>(end - clock_t::now()), 3000ms);
        };
        std::string output;
        bool gone = port && pipe && pipe->linked() && use(driver, {"detach", "--port", std::to_string(port)}, left(), output);
        if (pipe) {
          pipe->release();
        }
        for (int attempt = 0; attempt < 3 && !gone; ++attempt) {
          std::this_thread::sleep_for(100ms);
          if (!use(driver, {"port"}, left(), output)) {
            continue;
          }
          int still = listed_port(output, place.tcp, place.busid);
          gone = !still || use(driver, {"detach", "--port", std::to_string(still)}, left(), output);
        }
        bool quiet = use(driver, {"--tcp-port", std::to_string(place.tcp), "attach", "--remote", "127.0.0.1", "--bus-id", place.busid, "--stop"}, left(), output);
        return gone && quiet;
      }

      void tidy() {
        auto left = record.places();
        if (left.empty()) {
          return;
        }
        auto driver = look();
        if (driver.state == "missing") {
          check_saved(record.clear_places());
          return;
        }
        if (driver.state != "ready") {
          return;
        }
        for (const auto &place : left) {
          if (undo(driver, place, 0, nullptr)) {
            check_saved(record.remove(place));
          } else {
            log(true, "USB: a device left from last time could not be removed");
          }
        }
      }

      void drop(const shared_device_t &device) {
        std::lock_guard lock(mutex);
        device->running = false;
        device->ending = true;
        if (device->pipe) {
          device->pipe->release();
          device->pipe.reset();
        }
        if (device->error.empty()) {
          std::erase(devices, device);
        } else {
          device->failed_at = clock_t::now();
        }
      }

      void fail(const shared_device_t &device, const std::string &error) {
        std::lock_guard lock(mutex);
        device->state = "failed";
        device->error = error;
        end(device);
      }

      int plug(const shared_device_t &device, const driver_t &driver, const place_t &place, const std::shared_ptr<pipe_t> &pipe) {
        tool_t tool;
        if (!tool.start(driver.tool, {"--tcp-port", std::to_string(place.tcp), "attach", "--remote", "127.0.0.1", "--bus-id", place.busid, "--once", "--terse"})) {
          log(true, "USB: the driver tool could not be started");
          fail(device, "driver_failed");
          return 0;
        }
        auto how = tool.wait(options.limits.attach, device->ended.get());
        if (how != tool_t::wait_e::exited) {
          if (how == tool_t::wait_e::timed_out) {
            log(true, "USB: the driver did not finish connecting a device in time");
            fail(device, "timed_out");
          }
          pipe->release();
          if (tool.wait(options.limits.settle) != tool_t::wait_e::exited) {
            tool.kill();
            return 0;
          }
        }
        int port = tool.code() == 0 ? attached_port(tool.output()) : 0;
        auto cause = pipe->cause();
        if (how == tool_t::wait_e::timed_out || cause == cause_e::client || cause == cause_e::asked) {
          return port;
        }
        if (!port || !pipe->linked()) {
          log(true, "USB: the driver could not connect a device (code " + std::to_string(tool.code()) + "): " + first_line(tool.output()));
          fail(device, "driver_failed");
          return port;
        }
        {
          std::lock_guard lock(mutex);
          if (!device->ending) {
            device->state = "ready";
            device->port = port;
          }
        }
        log(false, "USB: a " + (device->kind == "other" ? "device"s : device->kind + " device") + " is plugged in on port " + std::to_string(port));
        return port;
      }

      void mind(const shared_device_t &device, shared_stream_t stream) {
        struct drop_t {
          hub_t &hub;
          const shared_device_t &device;

          ~drop_t() {
            hub.drop(device);
          }
        } dropping {*this, device};

        auto driver = look();
        if (driver.state != "ready") {
          refuse(std::move(stream), 503, driver.state == "missing" ? "driver_missing" : "driver_broken");
          return;
        }
        error_code ec;
        tcp::acceptor acceptor(io);
        acceptor.open(tcp::v4(), ec);
        if (!ec) {
          SOCKET handle = acceptor.native_handle();
          BOOL alone = TRUE;
          setsockopt(handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&alone), sizeof(alone));
          SetHandleInformation(reinterpret_cast<HANDLE>(handle), HANDLE_FLAG_INHERIT, 0);
          acceptor.bind({asio::ip::address_v4::loopback(), 0}, ec);
        }
        if (!ec) {
          acceptor.listen(4, ec);
        }
        auto mine = ec ? tcp::endpoint() : acceptor.local_endpoint(ec);
        if (ec) {
          log(true, "USB: no local port: " + ec.message());
          refuse(std::move(stream), 503, "driver_broken");
          return;
        }
        place_t place {mine.port(), device->busid};
        check_saved(record.add(place));
        auto head = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: rz-usb\r\nConnection: Upgrade\r\nX-Usb-Id: " + device->id + "\r\n\r\n";
        auto pipe = std::make_shared<pipe_t>(io, stream, std::move(acceptor), std::move(head), options.host->system_pid(), options.limits.goodbye, [hub = weak_from_this(), one = std::weak_ptr(device)] {
          auto self = hub.lock();
          auto device = one.lock();
          if (self && device) {
            std::lock_guard lock(self->mutex);
            device->ending = true;
            device->ended.set();
          }
        });
        bool late = false;
        {
          std::lock_guard lock(mutex);
          late = device->ending;
          if (!late) {
            device->pipe = pipe;
          }
        }
        if (late) {
          pipe.reset();
          check_saved(record.remove(place));
          refuse(std::move(stream), 403, "not_allowed");
          return;
        }
        stream.reset();
        struct chunk_hold_t {
          chunks_t &chunks;
          const std::string &model;
          bool held;

          ~chunk_hold_t() {
            if (held) {
              chunks.leave(model);
            }
          }
        } holding {chunks, device->wish.model, chunks.take(device->wish)};

        pipe->open();
        int port = plug(device, driver, place, pipe);
        while (!device->ended.wait(LOOK_EVERY)) {
          if (port && options.host->released(port)) {
            std::lock_guard lock(mutex);
            if (!device->ejecting) {
              end(device);
            }
          }
        }
        if (pipe->strangers() > 0) {
          log(true, "USB: another program on this PC tried to use a device connection and was refused");
        }
        if (undo(driver, place, port, pipe)) {
          check_saved(record.remove(place));
        } else {
          log(true, "USB: a device could not be unplugged cleanly");
        }
      }

      options_t options;
      record_t record;
      chunks_t chunks;
      asio::io_context io {1};
      asio::executor_work_guard<asio::io_context::executor_type> guard;
      std::thread thread;
      std::mutex mutex;
      std::condition_variable quiet;
      std::vector<shared_device_t> devices;
      std::vector<std::shared_ptr<question_t>> questions;
      std::unordered_map<std::string, bool> rights;
      int tasks = 0;
      bool closed = false;
      std::atomic_bool halted {false};
      std::mutex driver_mutex;
      driver_t known;
      clock_t::time_point looked_at;
      bool looked = false;
    };

    std::mutex current_mutex;
    std::shared_ptr<hub_t> current;

    std::shared_ptr<hub_t> hub() {
      std::lock_guard lock(current_mutex);
      return current;
    }
  }

  void start(options_t options) {
    auto fresh = std::make_shared<hub_t>(std::move(options));
    fresh->start();
    std::lock_guard lock(current_mutex);
    current = std::move(fresh);
  }

  void stop() {
    std::shared_ptr<hub_t> last;
    {
      std::lock_guard lock(current_mutex);
      last = std::exchange(current, nullptr);
    }
    if (last) {
      last->stop();
    }
  }

  driver_t driver() {
    auto now = hub();
    return now ? now->look() : driver_t {};
  }

  void set_right(const std::string &client, bool allowed) {
    if (auto now = hub()) {
      now->set_right(client, allowed);
    }
  }

  void status(const client_t &client, reply_t reply) {
    if (auto now = hub()) {
      now->status(client, std::move(reply));
    } else {
      reply(503, problem("stopping"));
    }
  }

  void eject(const client_t &client, const args_t &args, reply_t reply) {
    if (auto now = hub()) {
      now->eject(client, args, std::move(reply));
    } else {
      reply(404, problem("not_found"));
    }
  }

  void attach(const client_t &client, const args_t &args, stream_t &stream) {
    if (auto now = hub()) {
      now->attach(client, args, stream);
    } else {
      error_code ec;
      stream.next_layer().close(ec);
    }
  }

  void refuse(stream_t &stream, int status, const std::string &code) {
    if (auto now = hub()) {
      now->refuse(stream, status, code);
    } else {
      error_code ec;
      stream.next_layer().close(ec);
    }
  }
}

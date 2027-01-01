#if defined(_WIN32) && defined(RZ_USB_REAL)
  #include "../unit/platform/usb_server.h"
  #include "stick.h"

  #include <fstream>
  #include <iomanip>
  #include <iostream>
  #include <optional>
  #include <set>

  #include <winioctl.h>

  #include <cfgmgr32.h>
  #include <mmsystem.h>

using namespace std::literals;

namespace {
  using namespace usb_test;
  using millis_t = std::chrono::milliseconds;

  constexpr std::size_t MB = 1 << 20;
  constexpr auto RUN_LIMIT = 9min;
  constexpr wchar_t STICK_KEY[] = L"SYSTEM\\CurrentControlSet\\Control\\usbstor\\12090001";
  constexpr wchar_t STICK_VALUE[] = L"MaximumTransferLength";

  std::mutex print_mutex;
  std::atomic_int bad {0};
  std::atomic_int passed {0};
  const auto started = clock_t_::now();

  void say(const std::string &text) {
    std::lock_guard lock(print_mutex);
    std::cout << text << std::endl;
  }

  void note(const std::string &text) {
    say("      " + text);
  }

  bool check(const std::string &what, bool good, const std::string &detail = "") {
    ++(good ? passed : bad);
    say((good ? "PASS  " : "FAIL  ") + what + (good || detail.empty() ? "" : " [" + detail + "]"));
    return good;
  }

  void part(const std::string &name) {
    std::ostringstream line;
    line << "--- " << name << " (" << std::chrono::duration_cast<std::chrono::seconds>(clock_t_::now() - started).count() << " s)";
    say(line.str());
  }

  long long since(clock_t_::time_point from) {
    return std::chrono::duration_cast<millis_t>(clock_t_::now() - from).count();
  }

  std::string ms(long long value) {
    return std::to_string(value) + " ms";
  }

  struct ended_t {
    int code = -1;
    std::string text;
  };

  ended_t run(const std::string &line) {
    ended_t ended;
    auto pipe = _popen(("\"" + line + " 2>&1 <NUL\"").c_str(), "r");
    if (!pipe) {
      return ended;
    }
    std::array<char, 4096> data;
    while (auto size = fread(data.data(), 1, data.size(), pipe)) {
      ended.text.append(data.data(), size);
    }
    ended.code = _pclose(pipe);
    return ended;
  }

  std::string tool() {
    static const auto path = usb::host_t().driver().tool.string();
    return "\"" + path + "\"";
  }

  std::string in_registry() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, STICK_KEY, 0, KEY_READ, &key) != ERROR_SUCCESS) {
      return "nothing";
    }
    DWORD value = 0;
    DWORD size = sizeof(value);
    auto result = RegGetValueW(key, nullptr, STICK_VALUE, RRF_RT_REG_DWORD, nullptr, &value, &size);
    RegCloseKey(key);
    return result == ERROR_SUCCESS ? std::to_string(value) : "a key without the value";
  }

  bool registry_becomes(const std::string &wanted) {
    return eventually([&wanted] {
      return in_registry() == wanted;
    });
  }

  std::string fields(std::uint32_t chunk) {
    return chunk ? "&vendor=1209&product=0001&chunk=" + std::to_string(chunk) : "";
  }

  std::string size_name(std::uint32_t chunk) {
    return chunk ? std::to_string(chunk / 1024) + " KB" : "no size";
  }

  struct plugged_t {
    int port = 0;
    int tcp = 0;
    std::string busid;
  };

  std::vector<plugged_t> plugged() {
    std::vector<plugged_t> all;
    std::istringstream lines(run(tool() + " port").text);
    int port = 0;
    for (std::string line; std::getline(lines, line);) {
      if (line.starts_with("Port ")) {
        port = std::atoi(line.c_str() + 5);
      }
      auto at = line.find("-> usbip://127.0.0.1:");
      if (at != line.npos) {
        plugged_t one;
        one.port = port;
        one.tcp = std::atoi(line.c_str() + at + 21);
        one.busid = line.substr(line.rfind('/') + 1);
        while (!one.busid.empty() && one.busid.back() <= ' ') {
          one.busid.pop_back();
        }
        all.push_back(std::move(one));
      }
    }
    return all;
  }

  int port_of(const std::string &busid) {
    for (const auto &one : plugged()) {
      if (one.busid == busid) {
        return one.port;
      }
    }
    return 0;
  }

  class file_t {
  public:
    file_t(const std::wstring &path, DWORD access, DWORD how, DWORD flags = 0):
        handle(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, how, flags, nullptr)) {
    }

    file_t(const file_t &) = delete;
    file_t &operator=(const file_t &) = delete;

    ~file_t() {
      close();
    }

    void close() {
      if (handle != INVALID_HANDLE_VALUE) {
        CloseHandle(std::exchange(handle, INVALID_HANDLE_VALUE));
      }
    }

    explicit operator bool() const {
      return handle != INVALID_HANDLE_VALUE;
    }

    HANDLE get() const {
      return handle;
    }

  private:
    HANDLE handle;
  };

  std::string serial_at(const std::wstring &path) {
    file_t volume(path, 0, OPEN_EXISTING);
    if (!volume) {
      return {};
    }
    STORAGE_PROPERTY_QUERY query {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    std::array<char, 1024> space {};
    DWORD size = 0;
    if (!DeviceIoControl(volume.get(), IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), space.data(), space.size() - 1, &size, nullptr)) {
      return {};
    }
    auto found = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(space.data());
    if (!found->SerialNumberOffset || found->SerialNumberOffset >= size) {
      return {};
    }
    std::string serial = space.data() + found->SerialNumberOffset;
    std::erase_if(serial, [](char letter) {
      return letter <= ' ';
    });
    return serial;
  }

  wchar_t letter_of(const std::string &serial) {
    auto drives = GetLogicalDrives();
    for (int at = 3; at < 26; ++at) {
      auto letter = static_cast<wchar_t>(L'A' + at);
      if ((drives & (1U << at)) && serial_at(std::wstring(L"\\\\.\\") + letter + L":") == serial) {
        return letter;
      }
    }
    return 0;
  }

  bool give_letter(const std::string &serial) {
    std::array<wchar_t, 128> name {};
    auto search = FindFirstVolumeW(name.data(), name.size());
    bool given = false;
    for (bool more = search != INVALID_HANDLE_VALUE; more && !given; more = FindNextVolumeW(search, name.data(), name.size())) {
      std::wstring volume = name.data();
      if (serial_at(volume.substr(0, volume.size() - 1)) == serial) {
        for (wchar_t letter = L'R'; letter <= L'Z' && !given; ++letter) {
          given = SetVolumeMountPointW((std::wstring(1, letter) + L":\\").c_str(), volume.c_str());
        }
      }
    }
    if (search != INVALID_HANDLE_VALUE) {
      FindVolumeClose(search);
    }
    return given;
  }

  wchar_t wait_letter(const std::string &serial, millis_t limit = 40s) {
    auto from = clock_t_::now();
    bool helped = false;
    while (clock_t_::now() - from < limit) {
      if (auto letter = letter_of(serial)) {
        return letter;
      }
      if (!helped && since(from) > 12000) {
        helped = give_letter(serial);
        if (helped) {
          note("Windows gave it no drive letter by itself, so the test did");
        }
      }
      std::this_thread::sleep_for(20ms);
    }
    return 0;
  }

  std::wstring path_of(wchar_t letter, const std::string &name) {
    return std::wstring(1, letter) + L":\\" + std::wstring(name.begin(), name.end());
  }

  std::string error_text(DWORD error) {
    return "error " + std::to_string(error);
  }

  std::string write_file(const std::wstring &path, std::uint64_t seed, std::uint64_t size) {
    file_t file(path, GENERIC_WRITE, CREATE_ALWAYS);
    if (!file) {
      return error_text(GetLastError());
    }
    noise_t noise(seed);
    std::vector<char> data(64 << 10);
    while (size > 0) {
      noise.fill(data);
      DWORD wrote = 0;
      auto now = static_cast<DWORD>(std::min<std::uint64_t>(size, data.size()));
      if (!WriteFile(file.get(), data.data(), now, &wrote, nullptr) || wrote != now) {
        return error_text(GetLastError());
      }
      size -= now;
    }
    return "";
  }

  std::string sum_of(const std::wstring &path) {
    file_t file(path, GENERIC_READ, OPEN_EXISTING);
    if (!file) {
      return error_text(GetLastError());
    }
    sum_t sum;
    std::vector<char> data(64 << 10);
    DWORD got = 0;
    while (ReadFile(file.get(), data.data(), data.size(), &got, nullptr)) {
      if (!got) {
        return sum.text();
      }
      sum.add(data.data(), got);
    }
    return error_text(GetLastError());
  }

  std::string sum_of(const bytes_t &data, std::size_t from, std::size_t size) {
    sum_t sum;
    sum.add(reinterpret_cast<const char *>(data.data()) + from, size);
    return sum.text();
  }

  struct sample_t {
    std::string name;
    std::uint64_t seed;
    std::uint64_t size;
  };

  const std::vector<sample_t> SAMPLES {{"empty.bin", 1, 0}, {"one.bin", 2, 1}, {"almost a block.bin", 3, 511}, {"small.bin", 4, 4097}, {"middle.bin", 5, 300 << 10}, {"large.bin", 6, 5 * MB + 3}, {"largest.bin", 7, 24 * MB}};

  std::string wrong_files(wchar_t letter) {
    std::string wrong;
    for (const auto &one : SAMPLES) {
      auto found = sum_of(path_of(letter, one.name));
      if (found != expected_sum(one.seed, one.size)) {
        wrong += one.name + " " + found.substr(0, 12) + "; ";
      }
    }
    return wrong;
  }

  bool on_stick(const disk_t &disk, std::uint64_t seed, std::uint64_t size) {
    noise_t noise(seed);
    std::vector<char> first(64 << 10);
    noise.fill(first);
    auto start = std::min<std::uint64_t>(size, BLOCK);
    for (std::size_t at = 0; at + size <= disk.data.size(); at += BLOCK) {
      if (std::memcmp(disk.data.data() + at, first.data(), start) == 0) {
        return sum_of(disk.data, at, size) == expected_sum(seed, size);
      }
    }
    return false;
  }

  class room_t {
  public:
    explicit room_t(std::size_t size):
        data(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
      std::vector<char> noise(size);
      noise_t(77).fill(noise);
      std::memcpy(data, noise.data(), size);
    }

    room_t(const room_t &) = delete;
    room_t &operator=(const room_t &) = delete;

    ~room_t() {
      VirtualFree(data, 0, MEM_RELEASE);
    }

    char *get() const {
      return static_cast<char *>(data);
    }

  private:
    void *data;
  };

  std::string whole_disk(wchar_t letter, std::size_t size) {
    file_t volume(std::wstring(L"\\\\.\\") + letter + L":", GENERIC_READ, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING);
    if (!volume) {
      return error_text(GetLastError());
    }
    room_t room(MB);
    sum_t sum;
    while (size > 0) {
      DWORD got = 0;
      if (!ReadFile(volume.get(), room.get(), static_cast<DWORD>(std::min(size, MB)), &got, nullptr) || !got) {
        return error_text(GetLastError());
      }
      sum.add(room.get(), got);
      size -= got;
    }
    return sum.text();
  }

  class cable_t {
  public:
    cable_t(const site_t &site, std::shared_ptr<gadget_t> gadget, const std::string &busid, const std::string &who = "laptop", const std::string &kind = "storage", const std::string &more = ""):
        client(site.port(), &creds_of(who)),
        gadget(std::move(gadget)),
        timer_in(client.loop()),
        timer_out(client.loop()),
        busid(busid),
        who(who) {
      auto answer = client.attach(busid, "A%20stick", kind, more);
      status = answer.status;
      error = answer.error();
      id = answer.headers["X-Usb-Id"];
      if (status != 101) {
        over = true;
        return;
      }
      this->gadget->listen([this](bytes_t data) {
        leaving.push_back({clock_t_::now(), std::move(data)});
      });
      read();
      thread = std::thread([this] {
        client.loop().restart();
        client.loop().run();
      });
    }

    cable_t(const cable_t &) = delete;
    cable_t &operator=(const cable_t &) = delete;

    ~cable_t() {
      cut();
    }

    void cut(bool rude = false) {
      if (!thread.joinable()) {
        return;
      }
      asio::post(client.loop(), [this, rude] {
        error_code ec;
        if (rude) {
          client.raw().next_layer().set_option(asio::socket_base::linger(true, 0), ec);
        }
        client.raw().next_layer().close(ec);
        over = true;
        timer_in.cancel();
        timer_out.cancel();
      });
      thread.join();
    }

    bool closed() const {
      return over;
    }

    bool closed_within(millis_t limit) const {
      return eventually([this] {
        return over.load();
      },
                        limit);
    }

    void set_round_trip(millis_t whole) {
      half = whole / 2;
      waited = 0;
      waits = 0;
    }

    double round_trip() const {
      return waits ? 2.0 * waited / waits / 1000 : 0;
    }

    int status = 0;
    std::string error;
    std::string id;

  private:
    struct chunk_t {
      clock_t_::time_point since;
      bytes_t data;
    };

    void read() {
      client.raw().async_read_some(asio::buffer(room), [this](const error_code &ec, std::size_t size) {
        if (ec) {
          over = true;
          timer_in.cancel();
          return;
        }
        arrived.push_back({clock_t_::now(), bytes_t(room.begin(), room.begin() + static_cast<std::ptrdiff_t>(size))});
        if (!feeding) {
          feed();
        }
        read();
      });
    }

    bool early(const chunk_t &chunk, asio::steady_timer &timer, bool &flag, void (cable_t::*next)()) {
      auto due = chunk.since + half.load();
      if (due <= clock_t_::now()) {
        waited += std::chrono::duration_cast<std::chrono::microseconds>(clock_t_::now() - chunk.since).count();
        ++waits;
        return false;
      }
      flag = true;
      timer.expires_at(due);
      timer.async_wait([this, &flag, next](const error_code &) {
        flag = false;
        if (!over) {
          (this->*next)();
        }
      });
      return true;
    }

    void feed() {
      while (!arrived.empty() && !early(arrived.front(), timer_in, feeding, &cable_t::feed)) {
        auto chunk = std::move(arrived.front());
        arrived.pop_front();
        gadget->feed(chunk.data.data(), chunk.data.size());
        if (!sending && !resting) {
          send();
        }
      }
    }

    void send() {
      if (leaving.empty() || over || early(leaving.front(), timer_out, resting, &cable_t::send)) {
        return;
      }
      sending = true;
      auto data = std::make_shared<bytes_t>(std::move(leaving.front().data));
      leaving.pop_front();
      asio::async_write(client.raw(), asio::buffer(*data), [this, data](const error_code &ec, std::size_t) {
        sending = false;
        if (!ec) {
          send();
        }
      });
    }

    client_t client;
    std::shared_ptr<gadget_t> gadget;
    asio::steady_timer timer_in;
    asio::steady_timer timer_out;
    std::string busid;
    std::string who;
    std::deque<chunk_t> arrived;
    std::deque<chunk_t> leaving;
    std::array<std::uint8_t, 256 << 10> room;
    std::atomic<clock_t_::duration> half {clock_t_::duration::zero()};
    std::atomic<long long> waited {0};
    std::atomic<long long> waits {0};
    bool feeding = false;
    bool resting = false;
    bool sending = false;
    std::atomic_bool over {false};
    std::thread thread;
  };

  class stand_t {
  public:
    explicit stand_t(std::shared_ptr<gadget_t> gadget):
        acceptor(io, {asio::ip::address_v4::loopback(), 0}),
        socket(io),
        gadget(std::move(gadget)) {
      accept();
      thread = std::thread([this] {
        io.run();
      });
    }

    ~stand_t() {
      io.stop();
      thread.join();
    }

    int port() const {
      return number;
    }

    int visits() const {
      return count;
    }

    void hang_up() {
      asio::post(io, [this] {
        error_code ec;
        ignoring = true;
        socket.close(ec);
      });
    }

  private:
    void accept() {
      acceptor.async_accept([this](const error_code &ec, tcp::socket peer) {
        if (ec) {
          return;
        }
        ++count;
        if (!ignoring) {
          socket = std::move(peer);
          error_code ignored;
          socket.set_option(tcp::no_delay(true), ignored);
          gadget->listen([this](bytes_t data) {
            error_code ec;
            asio::write(socket, asio::buffer(data), ec);
          });
          read();
        }
        accept();
      });
    }

    void read() {
      socket.async_read_some(asio::buffer(room), [this](const error_code &ec, std::size_t size) {
        if (!ec) {
          gadget->feed(room.data(), size);
          read();
        }
      });
    }

    asio::io_context io;
    tcp::acceptor acceptor;
    tcp::socket socket;
    std::shared_ptr<gadget_t> gadget;
    std::array<std::uint8_t, 256 << 10> room;
    const int number = acceptor.local_endpoint().port();
    std::atomic_int count {0};
    std::atomic_bool ignoring {false};
    std::thread thread;
  };

  class watch_t {
  public:
    watch_t(std::string why, int port):
        why(std::move(why)),
        acceptor(io) {
      thread = std::thread([this, port] {
        auto end = clock_t_::now() + 20s;
        while (!watching && clock_t_::now() < end && !leaving) {
          error_code ec;
          acceptor.open(tcp::v4(), ec);
          acceptor.bind({asio::ip::address_v4::loopback(), static_cast<unsigned short>(port)}, ec);
          if (!ec) {
            acceptor.listen(4, ec);
          }
          if (ec) {
            error_code ignored;
            acceptor.close(ignored);
            std::this_thread::sleep_for(100ms);
            continue;
          }
          from = clock_t_::now();
          watching = true;
          accept();
          io.run();
        }
      });
    }

    ~watch_t() {
      leaving = true;
      io.stop();
      thread.join();
    }

    void report() {
      if (!check("the driver was not waiting to come back: " + why, watching && visits == 0, !watching ? "the port could not be watched" : std::to_string(visits) + " visits")) {
        return;
      }
      note("watched for " + std::to_string(since(from) / 1000) + " s");
    }

    long long age() const {
      return watching ? since(from) : 0;
    }

  private:
    void accept() {
      acceptor.async_accept([this](const error_code &ec, tcp::socket) {
        if (!ec) {
          ++visits;
          accept();
        }
      });
    }

    std::string why;
    asio::io_context io;
    tcp::acceptor acceptor;
    clock_t_::time_point from;
    std::atomic_bool watching {false};
    std::atomic_bool leaving {false};
    std::atomic_int visits {0};
    std::thread thread;
  };

  std::vector<json> recorded(const fs::path &record) {
    std::ifstream in(record, std::ios::binary);
    auto all = json::parse(in, nullptr, false);
    return all.is_array() ? all.get<std::vector<json>>() : std::vector<json> {};
  }

  int recorded_port(const fs::path &record, const std::string &busid) {
    for (const auto &one : recorded(record)) {
      if (one.value("busid", "") == busid) {
        return one.value("port", 0);
      }
    }
    return 0;
  }

  class bench_t {
  public:
    explicit bench_t(fs::path folder):
        folder(std::move(folder)),
        record(this->folder / "usb_devices.json") {
    }

    void open() {
      usb::options_t options;
      options.record = record;
      options.log = [this](bool problem, const std::string &text) {
        say((problem ? "      server says: " : "      server: ") + text);
        if (text.find("stick") != text.npos) {
          named = true;
        }
        if (problem) {
          ++problems;
        }
      };
      site.open(std::move(options));
    }

    json entry(const std::string &id, const std::string &who = "laptop") const {
      for (const auto &one : site.status(who)["devices"]) {
        if (one["id"] == id) {
          return one;
        }
      }
      return json::object();
    }

    bool ready(const cable_t &cable, const std::string &who = "laptop", millis_t limit = 35s) const {
      return eventually([&] {
        return cable.closed() || entry(cable.id, who).value("state", "") == "ready";
      },
                        limit) &&
             !cable.closed();
    }

    std::string why(const cable_t &cable, const std::string &who = "laptop") const {
      return "answer " + std::to_string(cable.status) + " " + cable.error + (cable.closed() ? ", closed" : "") + ", " + entry(cable.id, who).dump();
    }

    answer_t eject(const std::string &id, bool force = false, const std::string &who = "laptop") const {
      return site.connect(who).ask("POST", "/usb/eject?id=" + id + (force ? "&force=1" : ""));
    }

    bool let_go(const std::string &what, const std::string &serial, const std::string &busid, millis_t limit = 12s) {
      auto from = clock_t_::now();
      bool disk = eventually([&] {
        return letter_of(serial) == 0;
      },
                             limit);
      auto disk_time = since(from);
      bool port = eventually([&] {
        return port_of(busid) == 0;
      },
                             limit);
      bool written = eventually([&] {
        return recorded_port(record, busid) == 0;
      },
                                limit);
      note("disk gone after " + ms(disk_time) + ", everything after " + ms(since(from)));
      return check(what + ": the disk is gone, no port is stuck, nothing is left to clean up", disk && port && written, std::string(disk ? "" : "disk ") + (port ? "" : "port ") + (written ? "" : "record"));
    }

    fs::path folder;
    fs::path record;
    site_t site;
    std::atomic_bool named {false};
    std::atomic_int problems {0};
  };

  void format(wchar_t letter, const std::string &kind, const std::string &serial) {
    auto from = clock_t_::now();
    auto ended = run("format.com "s + static_cast<char>(letter) + ": /FS:" + kind + " /V:RZTEST /Q /Y");
    if (!check("Windows formats it as " + kind, ended.code == 0, "code " + std::to_string(ended.code) + ": " + ended.text)) {
      return;
    }
    note("took " + ms(since(from)));
    eventually([&] {
      return letter_of(serial) != 0;
    });
  }

  struct pace_t {
    double speed = 0;
    std::string error;
  };

  pace_t pace(const std::wstring &path, bool write, std::size_t most, millis_t limit) {
    file_t file(path, write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, write ? OPEN_ALWAYS : OPEN_EXISTING, FILE_FLAG_NO_BUFFERING);
    if (!file) {
      return {0, error_text(GetLastError())};
    }
    room_t room(MB);
    std::size_t moved = 0;
    auto from = clock_t_::now();
    while (moved < most && clock_t_::now() - from < limit) {
      DWORD now = 0;
      if (!(write ? WriteFile(file.get(), room.get(), MB, &now, nullptr) : ReadFile(file.get(), room.get(), MB, &now, nullptr)) || now != MB) {
        return {0, error_text(GetLastError())};
      }
      moved += now;
    }
    return {double(moved) / MB * 1000 / std::max<double>(1, since(from)), ""};
  }

  pace_t copy(const std::wstring &from, const std::wstring &to, std::uint64_t size) {
    auto start = clock_t_::now();
    if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
      return {0, error_text(GetLastError())};
    }
    file_t file(to, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    if (!file || !FlushFileBuffers(file.get())) {
      return {0, error_text(GetLastError())};
    }
    return {double(size) / MB * 1000 / std::max<double>(1, since(start)), ""};
  }

  std::string rate(const pace_t &pace) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(pace.speed < 10 ? 2 : 0) << pace.speed << " MB/s";
    return pace.error.empty() ? out.str() : pace.error;
  }

  std::string property(DEVINST node, ULONG what) {
    std::array<wchar_t, 1024> text {};
    ULONG size = sizeof(text);
    if (CM_Get_DevNode_Registry_PropertyW(node, what, nullptr, text.data(), &size, 0) != CR_SUCCESS) {
      return "-";
    }
    std::string out;
    for (auto at = text.data(); *at; ++at) {
      out += static_cast<char>(*at);
    }
    return out;
  }

  std::string seen(const disk_t &disk) {
    return "largest transfer read " + std::to_string(disk.largest_read / 1024) + " KB, write " + std::to_string(disk.largest_write / 1024) + " KB";
  }

  int stay(const fs::path &folder) {
    bench_t bench(folder);
    bench.open();
    auto disk = std::make_shared<disk_t>("RZ0000000004", 16 * MB);
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-4", "laptop", "storage", fields(MB));
    std::ofstream(folder / (bench.ready(cable) ? "ready" : "failed")) << "x";
    std::this_thread::sleep_for(2min);
    return 0;
  }

  void first_plug(bench_t &bench, std::shared_ptr<disk_t> disk, std::uint32_t chunk) {
    part("plugging in, " + size_name(chunk));
    auto driver = usb::driver();
    check("our code finds the real driver", driver.state == "ready" && !driver.version.empty(), driver.state + " " + driver.version);
    note("driver " + driver.version);
    check("the registry has nothing for this stick before", in_registry() == "nothing", in_registry());
    auto from = clock_t_::now();
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(chunk));
    check("the server accepts the stick", cable.status == 101, bench.why(cable));
    bool ready = bench.ready(cable);
    auto ready_time = since(from);
    check("the real driver passes the owner check and the state becomes ready", ready, bench.why(cable));
    if (!ready) {
      return;
    }
    note("attach to ready: " + ms(ready_time));
    check("the transfer size in the registry is the one asked for", in_registry() == (chunk ? std::to_string(chunk) : "nothing"), in_registry());
    auto entry = bench.entry(cable.id);
    check("status shows the id from the attach answer", entry.value("id", "") == cable.id && entry.value("busid", "") == "1-2" && entry.value("name", "") == "A stick", entry.dump());
    check("the real usbip.exe lists it once", plugged().size() == 1 && port_of("1-2") > 0);
    check("it is written down for a clean start later", recorded_port(bench.record, "1-2") > 0);
    auto letter = wait_letter(disk->serial, 60s);
    check("Windows shows it as a disk", letter != 0);
    if (!letter) {
      note(run("powershell -NoProfile -Command \"Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match 'USB' } | Format-Table Status, Class, FriendlyName, InstanceId -AutoSize | Out-String -Width 200; Get-Disk | Format-Table Number, SerialNumber, FriendlyName, OperationalStatus, PartitionStyle, Size -AutoSize | Out-String -Width 200\"").text);
      return;
    }
    note("attach to drive letter: " + ms(since(from)));

    part("files and eject");
    format(letter, "exFAT", disk->serial);
    std::string wrong;
    for (const auto &one : SAMPLES) {
      wrong += write_file(path_of(letter, one.name), one.seed, one.size);
    }
    check("files of 0 bytes to 24 MB are written", wrong.empty(), wrong);
    {
      file_t open(path_of(letter, "open.bin"), GENERIC_WRITE, CREATE_ALWAYS);
      std::vector<char> data(3 * MB);
      noise_t noise(42);
      noise.fill(data);
      DWORD wrote = 0;
      bool first = WriteFile(open.get(), data.data(), 2 * MB, &wrote, nullptr) && wrote == 2 * MB;
      auto asked = clock_t_::now();
      auto busy = bench.eject(cable.id);
      note("answer after " + ms(since(asked)));
      check("eject with a file open answers that it is in use", busy.status == 409 && busy.error() == "in_use", std::to_string(busy.status) + " " + busy.body);
      bool second = WriteFile(open.get(), data.data() + 2 * MB, MB, &wrote, nullptr) && wrote == MB;
      check("and the open file goes on", first && second && !cable.closed(), error_text(GetLastError()));
    }
    auto asked = clock_t_::now();
    auto done = bench.eject(cable.id);
    check("eject after closing the file works", done.status == 200 && done.value().value("ok", false), std::to_string(done.status) + " " + done.body);
    note("answer after " + ms(since(asked)));
    check("and the server then closes the connection", cable.closed_within(5s));
    bench.let_go("eject", disk->serial, "1-2");
    check("the registry has nothing for this stick after", registry_becomes("nothing"), in_registry());
    note(seen(*disk));
    std::string missing;
    for (const auto &one : SAMPLES) {
      if (one.size >= 511 && !on_stick(*disk, one.seed, one.size)) {
        missing += one.name + " ";
      }
    }
    check("every file is on the stick itself, without a flush by the test", missing.empty(), missing);
    check("the file that was open is there too", on_stick(*disk, 42, 3 * MB));
  }

  void second_plug(bench_t &bench, std::shared_ptr<disk_t> disk, std::uint32_t chunk) {
    part("plugging in again, " + size_name(chunk));
    auto from = clock_t_::now();
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(chunk));
    if (!check("it can be plugged in again", bench.ready(cable), bench.why(cable))) {
      return;
    }
    auto ready_time = since(from);
    auto letter = wait_letter(disk->serial);
    if (!check("the disk is back", letter != 0)) {
      return;
    }
    note("ready after " + ms(ready_time) + ", drive letter after " + ms(since(from)));
    auto wrong = wrong_files(letter);
    check("all files read back with the same SHA-256", wrong.empty(), wrong);
    check("the file that was open too", sum_of(path_of(letter, "open.bin")) == expected_sum(42, 3 * MB));
    auto seen = whole_disk(letter, disk->data.size());
    auto real = sum_of(disk->data, 0, disk->data.size());
    check("the whole disk read through Windows is the stick's own memory", seen == real, seen.substr(0, 16) + " " + real.substr(0, 16));
    file_t open(path_of(letter, "open.bin"), GENERIC_READ, OPEN_EXISTING);
    auto forced = bench.eject(cable.id, true);
    check("force closes it with a file open", open && forced.status == 200 && cable.closed_within(5s), std::to_string(forced.status) + " " + forced.body);
    open.close();
    bench.let_go("force", disk->serial, "1-2");
    check("nothing stays in the registry after force", registry_becomes("nothing"), in_registry());
  }

  void cut_while_writing(bench_t &bench, std::shared_ptr<disk_t> disk, std::vector<std::unique_ptr<watch_t>> &watches, std::uint32_t chunk) {
    part("connection cut in the middle of a write, " + size_name(chunk));
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(chunk));
    auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
    if (!check("plugged in for the cut", letter != 0, bench.why(cable))) {
      return;
    }
    auto port = recorded_port(bench.record, "1-2");
    std::atomic<DWORD> error {0};
    std::atomic<std::size_t> moved {0};
    std::atomic_bool over {false};
    cable.set_round_trip(4ms);
    auto before = disk->written.load();
    std::thread writer([&] {
      file_t file(path_of(letter, "cut.bin"), GENERIC_WRITE, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH);
      room_t room(MB);
      DWORD wrote = 0;
      while (moved < 64 * MB) {
        if (!file || !WriteFile(file.get(), room.get(), MB, &wrote, nullptr)) {
          error = GetLastError();
          break;
        }
        moved += wrote;
      }
      over = true;
    });
    eventually([&] {
      return over || disk->written - before > 6 * MB;
    },
               20s);
    check("the write is running", !over && disk->written - before > 6 * MB, std::to_string(moved) + " " + error_text(error));
    auto from = clock_t_::now();
    cable.cut(true);
    check("Windows ends the write with an error", eventually([&] {
                                                    return over.load();
                                                  },
                                                             20s) &&
                                                    error != 0,
          error_text(error));
    note("write ended after " + ms(since(from)) + " with " + error_text(error));
    writer.join();
    bench.let_go("cut", disk->serial, "1-2");
    check("nothing stays in the registry after the cut", registry_becomes("nothing"), in_registry());
    check("status is empty", eventually([&] {
            return bench.site.status()["devices"].empty();
          }),
          bench.site.status().dump());
    watches.push_back(std::make_unique<watch_t>("after the cut", port));
  }

  void removed_by_windows(bench_t &bench, std::shared_ptr<disk_t> disk, std::vector<std::unique_ptr<watch_t>> &watches) {
    part("removed on the Windows side");
    {
      cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2");
      auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
      if (!check("plugging in after the cut works", letter != 0, bench.why(cable))) {
        return;
      }
      auto wrong = wrong_files(letter);
      check("the older files survived the cut", wrong.empty(), wrong);
      auto port = recorded_port(bench.record, "1-2");
      auto from = clock_t_::now();
      auto ended = run(tool() + " detach --port " + std::to_string(port_of("1-2")));
      check("unplugged with usbip.exe by hand: the laptop's connection closes", ended.code == 0 && cable.closed_within(8s), ended.text);
      note("closed after " + ms(since(from)));
      bench.let_go("unplugged by hand", disk->serial, "1-2");
      watches.push_back(std::make_unique<watch_t>("after it was unplugged by hand", port));
    }
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2");
    auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
    if (!check("and plugging in again works", letter != 0, bench.why(cable))) {
      return;
    }
    auto result = usb::host_t().eject(port_of("1-2"));
    auto asked = clock_t_::now();
    check("Safely Remove takes the disk away", result == usb::removal_e::done && letter_of(disk->serial) == 0);
    check("and the server notices and closes the laptop's connection", cable.closed_within(5s), bench.why(cable));
    note("closed after " + ms(since(asked)));
    bench.let_go("Safely Remove", disk->serial, "1-2");
  }

  void two_sticks(bench_t &bench, std::shared_ptr<disk_t> disk) {
    part("two sticks");
    auto other = std::make_shared<disk_t>("RZ0000000002", 64 * MB);
    cable_t one(bench.site, std::make_shared<stick_t>(disk), "1-2");
    cable_t two(bench.site, std::make_shared<stick_t>(other), "1-3.1", "tablet");
    bool ready = bench.ready(one) && bench.ready(two, "tablet");
    auto first = ready ? wait_letter(disk->serial) : L'\0';
    auto second = ready ? wait_letter(other->serial) : L'\0';
    if (!check("two sticks from two computers at once", first && second && first != second, bench.why(one) + bench.why(two, "tablet"))) {
      return;
    }
    format(second, "FAT32", other->serial);
    auto copy = [](wchar_t letter, std::uint64_t seed) {
      return std::async(std::launch::async, [letter, seed] {
        return write_file(path_of(letter, "pair.bin"), seed, 16 * MB);
      });
    };
    auto left = copy(first, 101);
    auto right = copy(second, 102);
    check("both are written at the same time", left.get().empty() & right.get().empty());
    auto done = bench.eject(two.id, false, "tablet");
    check("ejecting one works", done.status == 200 && two.closed_within(5s), std::to_string(done.status) + " " + done.body);
    check("its file is on its own stick", on_stick(*other, 102, 16 * MB) && !on_stick(*other, 101, 16 * MB));
    check("and the other one stays", !one.closed() && sum_of(path_of(first, "pair.bin")) == expected_sum(101, 16 * MB));
    done = bench.eject(one.id);
    check("ejecting the other one works", done.status == 200 && one.closed_within(5s), std::to_string(done.status) + " " + done.body);
    check("its file is on its own stick too", on_stick(*disk, 101, 16 * MB) && !on_stick(*disk, 102, 16 * MB));
  }

  void straight_back(bench_t &bench, std::shared_ptr<disk_t> disk) {
    part("the same device comes straight back");
    std::string times;
    bool good = true;
    wchar_t letter = 0;
    auto cable = std::make_unique<cable_t>(bench.site, std::make_shared<stick_t>(disk), "1-2");
    for (int round = 0; round < 4; ++round) {
      good = good && bench.ready(*cable);
      cable->cut();
      auto from = clock_t_::now();
      cable = std::make_unique<cable_t>(bench.site, std::make_shared<stick_t>(disk), "1-2");
      good = good && cable->status == 101 && bench.ready(*cable);
      times += ms(since(from)) + " ";
      if (!good) {
        break;
      }
    }
    check("four times in a row, right after it left", good, bench.why(*cable));
    note("ready again after " + times);
    letter = good ? wait_letter(disk->serial) : L'\0';
    check("and the disk works", letter && sum_of(path_of(letter, "large.bin")) == expected_sum(6, 5 * MB + 3));
    cable->cut();
    bench.let_go("then unplugged", disk->serial, "1-2");
  }

  void server_stop(bench_t &bench, std::shared_ptr<disk_t> disk, std::vector<std::unique_ptr<watch_t>> &watches) {
    part("server stop with a stick plugged in");
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2");
    auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
    check("plugged in for the stop", letter != 0, bench.why(cable));
    auto port = recorded_port(bench.record, "1-2");
    auto from = clock_t_::now();
    bench.site.close();
    auto took = since(from);
    check("the server stops in time", took < 8000, ms(took));
    note("stopped after " + ms(took));
    check("the laptop's connection is closed", cable.closed_within(3s));
    bench.let_go("server stop", disk->serial, "1-2");
    watches.push_back(std::make_unique<watch_t>("after the server stop", port));
  }

  void killed_server(bench_t &bench, std::vector<std::unique_ptr<watch_t>> &watches) {
    part("a server that was killed");
    auto hand = std::make_shared<disk_t>("RZ0000000009", 16 * MB);
    stand_t stand(std::make_shared<stick_t>(hand));
    auto ended = run(tool() + " --tcp-port " + std::to_string(stand.port()) + " attach --remote 127.0.0.1 --bus-id 9-1 --once --terse");
    check("another device is plugged in by hand, without our server", ended.code == 0 && wait_letter(hand->serial) != 0, ended.text);

    auto folder = bench.folder / "killed";
    fs::create_directories(folder);
    std::array<wchar_t, 1024> self {};
    GetModuleFileNameW(nullptr, self.data(), self.size());
    auto line = L"\"" + std::wstring(self.data()) + L"\" --stay \"" + folder.wstring() + L"\"";
    STARTUPINFOW info {};
    info.cb = sizeof(info);
    PROCESS_INFORMATION made {};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &info, &made)) {
      check("the second server starts", false, error_text(GetLastError()));
      return;
    }
    bool there = eventually([&] {
      return fs::exists(folder / "ready") || fs::exists(folder / "failed");
    },
                            40s) &&
                 fs::exists(folder / "ready");
    check("a second server has a stick plugged in", there && wait_letter("RZ0000000004") != 0);
    TerminateProcess(made.hProcess, 1);
    WaitForSingleObject(made.hProcess, 5000);
    CloseHandle(made.hThread);
    CloseHandle(made.hProcess);
    auto record = folder / "usb_devices.json";
    auto port = recorded_port(record, "1-4");
    check("after the kill its note is still there", port != 0);
    note("usbip.exe right after the kill: port " + std::to_string(port_of("1-4")));
    check("and so is the transfer size in the registry", in_registry() == std::to_string(MB), in_registry());

    bench_t next(folder);
    next.open();
    check("the next start cleans it up", eventually([&] {
            return !fs::exists(record);
          },
                                                    20s) &&
                                                  port_of("1-4") == 0 && letter_of("RZ0000000004") == 0);
    check("the transfer size is gone from the registry too", registry_becomes("nothing"), in_registry());
    watches.push_back(std::make_unique<watch_t>("after the killed server was cleaned up", port));
    auto letter = letter_of(hand->serial);
    check("and leaves the other device alone", port_of("9-1") != 0 && letter && whole_disk(letter, hand->data.size()) == sum_of(hand->data, 0, hand->data.size()));
    next.site.close();
    check("also when that server stops", port_of("9-1") != 0);

    ended = run(tool() + " detach --port " + std::to_string(port_of("9-1")));
    check("the other device can be unplugged by hand", ended.code == 0, ended.text);
  }

  void somebody_elses_size(bench_t &bench, std::shared_ptr<disk_t> disk) {
    part("a transfer size set by somebody else");
    auto set = [](const wchar_t *name, DWORD value) {
      return RegSetKeyValueW(HKEY_LOCAL_MACHINE, STICK_KEY, name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
    };
    check("the test sets 256 KB itself", set(STICK_VALUE, 256 << 10));
    {
      disk->largest_read = 0;
      cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
      auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
      check("the stick is plugged in and the value stays", letter && in_registry() == "262144", in_registry());
      whole_disk(letter, 8 * MB);
      note(seen(*disk));
      check("eject works", bench.eject(cable.id).status == 200 && cable.closed_within(5s));
      bench.let_go("with somebody else's size", disk->serial, "1-2");
      check("and the value is still theirs", in_registry() == "262144", in_registry());
    }
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, STICK_KEY, STICK_VALUE);
    check("the test leaves another value in the key", set(L"RzTest", 1) && in_registry() == "a key without the value", in_registry());
    {
      cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
      check("our size is written next to it", bench.ready(cable) && in_registry() == std::to_string(MB), in_registry());
      cable.cut();
      bench.let_go("with another value in the key", disk->serial, "1-2");
      DWORD value = 0;
      DWORD size = sizeof(value);
      check("only our value is removed", registry_becomes("a key without the value") && RegGetValueW(HKEY_LOCAL_MACHINE, STICK_KEY, L"RzTest", RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS && value == 1, in_registry());
    }
    auto host = usb::host_t();
    check("a key that is not empty is not removed", host.clear_chunk("12090001", true) && in_registry() == "a key without the value", in_registry());
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, STICK_KEY, L"RzTest");
    check("an empty one is", host.clear_chunk("12090001", true) && in_registry() == "nothing", in_registry());
  }

  void speeds(bench_t &bench, std::shared_ptr<disk_t> disk, bool fast, std::uint32_t chunk) {
    std::string kind = (fast ? "USB 3 stick, " : "USB 2 stick, ") + size_name(chunk);
    part("speed, " + kind);
    cable_t cable(bench.site, std::make_shared<stick_t>(disk, fast), "1-2", "laptop", "storage", fields(chunk));
    auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
    if (!check("plugged in for the speed test, " + kind, letter != 0, bench.why(cable))) {
      return;
    }
    auto path = path_of(letter, "speed.bin");
    auto made = pace(path, true, 48 * MB, 30s);
    note("first write of a new file: " + rate(made));
    for (auto way : {0ms, 20ms, 60ms}) {
      cable.set_round_trip(way);
      disk->largest_read = 0;
      disk->largest_write = 0;
      auto orders = disk->orders.load();
      auto read = pace(path, false, 48 * MB, 5s);
      auto write = pace(path, true, 48 * MB, 5s);
      std::ostringstream line;
      line << "SPEED " << kind << ", " << way.count() << " ms round trip (really " << std::fixed << std::setprecision(1) << cable.round_trip() << " ms): read " << rate(read) << ", write " << rate(write) << ", " << seen(*disk) << ", " << disk->orders - orders << " orders";
      say(line.str());
      check(kind + ": reading and writing with " + std::to_string(way.count()) + " ms", read.error.empty() && write.error.empty(), read.error + write.error);
      if (way == 20ms) {
        disk->largest_read = 0;
        disk->largest_write = 0;
        auto here = (bench.folder / "copy.bin").wstring();
        constexpr std::uint64_t size = 5 * MB + 3;
        auto out = copy(path_of(letter, "large.bin"), here, size);
        auto back = copy(here, path_of(letter, "copied.bin"), size);
        say("SPEED " + kind + ", 20 ms round trip, Windows copies a 5 MB file: from the stick " + rate(out) + ", to the stick " + rate(back) + ", " + seen(*disk));
        check(kind + ": both copies are right", sum_of(here) == expected_sum(6, size) && on_stick(*disk, 6, size) && sum_of(path_of(letter, "copied.bin")) == expected_sum(6, size), out.error + back.error);
      }
    }
    auto error = write_file(path_of(letter, "slow.bin"), 60, 300 << 10);
    auto from = clock_t_::now();
    auto done = bench.eject(cable.id);
    note("eject with 60 ms: answer after " + ms(since(from)));
    check(kind + ": a file written with 60 ms is complete after eject", error.empty() && done.status == 200 && on_stick(*disk, 60, 300 << 10), error + std::to_string(done.status) + " " + done.body);
    check(kind + ": the registry is clean again", cable.closed_within(5s) && registry_becomes("nothing"), in_registry());
  }

  void phone(bench_t &bench) {
    part("a phone-like device");
    auto gadget = std::make_shared<phone_t>("RZ0000000007");
    cable_t cable(bench.site, gadget, "1-5", "laptop", "phone");
    check("it becomes ready", bench.ready(cable), bench.why(cable));
    std::wstring name = L"USB\\VID_1209&PID_0002\\RZ0000000007";
    DEVINST node = 0;
    bool there = eventually([&] {
      return CM_Locate_DevNodeW(&node, name.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
    },
                            20s);
    check("Windows enumerates it", there && gadget->largest_packet > 0);
    if (there) {
      ULONG status = 0;
      ULONG problem = 0;
      bool talks = eventually([&] {
        return gadget->questions > 1 && CM_Get_DevNode_Status(&status, &problem, node, 0) == CR_SUCCESS && (status & DN_STARTED);
      },
                              20s);
      check("the MTP driver of Windows starts and talks to it", talks && problem == 0, "problem " + std::to_string(problem) + ", questions " + std::to_string(gadget->questions));
      note("class " + property(node, CM_DRP_CLASS) + ", service " + property(node, CM_DRP_SERVICE) + ", " + property(node, CM_DRP_DEVICEDESC) + ", MTP questions " + std::to_string(gadget->questions));
    }
    auto forced = bench.eject(cable.id, true);
    check("and is unplugged again", forced.status == 200 && cable.closed_within(5s) && eventually([&] {
                                      return port_of("1-5") == 0;
                                    }),
          std::to_string(forced.status));
  }

  void comes_back_by_itself() {
    part("is the watch able to see the driver come back?");
    auto disk = std::make_shared<disk_t>("RZ0000000008", 16 * MB);
    auto stand = std::make_unique<stand_t>(std::make_shared<stick_t>(disk));
    auto location = " --tcp-port " + std::to_string(stand->port()) + " attach --remote 127.0.0.1 --bus-id 9-2";
    auto ended = run(tool() + location + " --once --terse");
    bool there = ended.code == 0 && stand->visits() == 1;
    stand->hang_up();
    auto from = clock_t_::now();
    bool back = eventually([&] {
      return stand->visits() > 1;
    },
                           45s);
    check("a device that nobody stops does come back, so the watches below mean something", there && back, ended.text);
    note("came back after " + ms(since(from)));
    run(tool() + location + " --stop");
  }

  int all() {
    std::thread([] {
      std::this_thread::sleep_for(RUN_LIMIT);
      check("the whole run ends in time", false);
      std::cout.flush();
      TerminateProcess(GetCurrentProcess(), 1);
    }).detach();
    timeBeginPeriod(1);
    auto folder = fs::temp_directory_path() / ("rzusbreal" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(folder);
    {
      bench_t bench(folder);
      std::vector<std::unique_ptr<watch_t>> watches;
      auto disk = std::make_shared<disk_t>("RZ0000000001", 192 * MB);
      auto step = [](const std::string &name, auto work) {
        try {
          work();
        } catch (const std::exception &e) {
          check(name + " runs to its end", false, e.what());
        }
      };
      bench.open();
      for (std::uint32_t chunk : {std::uint32_t(0), std::uint32_t(MB)}) {
        step("the first plug", [&] {
          first_plug(bench, disk, chunk);
        });
        step("the second plug", [&] {
          second_plug(bench, disk, chunk);
        });
        step("the cut", [&] {
          cut_while_writing(bench, disk, watches, chunk);
        });
      }
      step("the removal", [&] {
        removed_by_windows(bench, disk, watches);
      });
      step("two sticks", [&] {
        two_sticks(bench, disk);
      });
      step("coming back", [&] {
        straight_back(bench, disk);
      });
      check("the server had nothing to complain about", bench.problems == 0, std::to_string(bench.problems) + " complaints");
      check("device names stay out of the log", !bench.named);
      step("the stop", [&] {
        server_stop(bench, disk, watches);
      });
      step("the kill", [&] {
        killed_server(bench, watches);
      });
      bench.open();
      step("somebody else's size", [&] {
        somebody_elses_size(bench, disk);
      });
      for (bool fast : {false, true}) {
        for (std::uint32_t chunk : {0, 122880, 1048576}) {
          step("speed", [&] {
            speeds(bench, disk, fast, chunk);
          });
        }
      }
      step("the phone", [&] {
        phone(bench);
      });
      bench.site.close();
      step("coming back by itself", [&] {
        comes_back_by_itself();
      });
      part("at the end");
      for (auto &watch : watches) {
        eventually([&] {
          return watch->age() > 40000;
        },
                   45s);
        watch->report();
      }
      check("the list for the next start is gone", !fs::exists(bench.record) && !fs::exists(folder / "killed" / "usb_devices.json"));
      check("usbip.exe lists nothing any more", plugged().empty(), run(tool() + " port").text);
    }
    std::error_code ec;
    fs::remove_all(folder, ec);
    say("--- " + std::to_string(passed) + " passed, " + std::to_string(bad) + " failed, " + std::to_string(since(started) / 1000) + " s");
    return bad ? 1 : 0;
  }
}

int main(int count, char **words) {
  if (count == 3 && words[1] == "--stay"s) {
    return stay(words[2]);
  }
  return all();
}
#endif

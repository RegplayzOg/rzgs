#pragma once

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

namespace usb_test {
  using millis_t = std::chrono::milliseconds;

  inline constexpr std::size_t MB = 1 << 20;
  inline constexpr wchar_t STICK_KEY[] = L"SYSTEM\\CurrentControlSet\\Control\\usbstor\\12090001";
  inline constexpr wchar_t STICK_VALUE[] = L"MaximumTransferLength";

  inline std::mutex print_mutex;
  inline std::atomic_int bad {0};
  inline std::atomic_int passed {0};
  inline const auto started = clock_t_::now();

  inline void say(const std::string &text) {
    std::lock_guard lock(print_mutex);
    std::cout << text << std::endl;
  }

  inline void note(const std::string &text) {
    say("      " + text);
  }

  inline bool check(const std::string &what, bool good, const std::string &detail = "") {
    ++(good ? passed : bad);
    say((good ? "PASS  " : "FAIL  ") + what + (good || detail.empty() ? "" : " [" + detail + "]"));
    return good;
  }

  inline void part(const std::string &name) {
    std::ostringstream line;
    line << "--- " << name << " (" << std::chrono::duration_cast<std::chrono::seconds>(clock_t_::now() - started).count() << " s)";
    say(line.str());
  }

  inline long long since(clock_t_::time_point from) {
    return std::chrono::duration_cast<millis_t>(clock_t_::now() - from).count();
  }

  inline std::string ms(long long value) {
    return std::to_string(value) + " ms";
  }

  struct ended_t {
    int code = -1;
    std::string text;
  };

  inline ended_t run(const std::string &line) {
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

  inline const usb::driver_t &installed() {
    static const auto found = usb::host_t().driver();
    return found;
  }

  inline std::string tool() {
    return "\"" + installed().tool.string() + "\"";
  }

  inline std::string in_registry() {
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

  inline bool registry_becomes(const std::string &wanted) {
    return eventually([&wanted] {
      return in_registry() == wanted;
    });
  }

  inline std::string fields(std::uint32_t chunk) {
    return chunk ? "&vendor=1209&product=0001&chunk=" + std::to_string(chunk) : "";
  }

  inline std::string size_name(std::uint32_t chunk) {
    return chunk ? std::to_string(chunk / 1024) + " KB" : "no size";
  }

  struct plugged_t {
    int port = 0;
    int tcp = 0;
    std::string busid;
  };

  inline std::vector<plugged_t> plugged() {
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

  inline int port_of(const std::string &busid) {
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

  inline std::string serial_at(const std::wstring &path) {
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

  inline wchar_t letter_of(const std::string &serial) {
    auto drives = GetLogicalDrives();
    for (int at = 3; at < 26; ++at) {
      auto letter = static_cast<wchar_t>(L'A' + at);
      if ((drives & (1U << at)) && serial_at(std::wstring(L"\\\\.\\") + letter + L":") == serial) {
        return letter;
      }
    }
    return 0;
  }

  inline bool give_letter(const std::string &serial) {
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

  inline wchar_t wait_letter(const std::string &serial, millis_t limit = 40s) {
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

  inline std::wstring path_of(wchar_t letter, const std::string &name) {
    return std::wstring(1, letter) + L":\\" + std::wstring(name.begin(), name.end());
  }

  inline std::string error_text(DWORD error) {
    return "error " + std::to_string(error);
  }

  inline std::string write_file(const std::wstring &path, std::uint64_t seed, std::uint64_t size) {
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

  inline std::string sum_of(const std::wstring &path) {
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

  inline std::string sum_of(const bytes_t &data, std::size_t from, std::size_t size) {
    sum_t sum;
    sum.add(reinterpret_cast<const char *>(data.data()) + from, size);
    return sum.text();
  }

  struct sample_t {
    std::string name;
    std::uint64_t seed;
    std::uint64_t size;
  };

  inline const std::vector<sample_t> SAMPLES {{"empty.bin", 1, 0}, {"one.bin", 2, 1}, {"almost a block.bin", 3, 511}, {"small.bin", 4, 4097}, {"middle.bin", 5, 300 << 10}, {"large.bin", 6, 5 * MB + 3}, {"largest.bin", 7, 24 * MB}};

  inline std::string wrong_files(wchar_t letter) {
    std::string wrong;
    for (const auto &one : SAMPLES) {
      auto found = sum_of(path_of(letter, one.name));
      if (found != expected_sum(one.seed, one.size)) {
        wrong += one.name + " " + found.substr(0, 12) + "; ";
      }
    }
    return wrong;
  }

  inline bool on_stick(const disk_t &disk, std::uint64_t seed, std::uint64_t size) {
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

  inline std::string whole_disk(wchar_t letter, std::size_t size) {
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
    cable_t(const place_t &place, std::shared_ptr<gadget_t> gadget, const std::string &busid, const std::string &who = "laptop", const std::string &kind = "storage", const std::string &more = ""):
        client(place.port(), &creds_of(who)),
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

  inline std::vector<json> recorded(const fs::path &record) {
    std::ifstream in(record, std::ios::binary);
    auto all = json::parse(in, nullptr, false);
    return all.is_array() ? all.get<std::vector<json>>() : std::vector<json> {};
  }

  inline int recorded_port(const fs::path &record, const std::string &busid) {
    for (const auto &one : recorded(record)) {
      if (one.value("busid", "") == busid) {
        return one.value("port", 0);
      }
    }
    return 0;
  }

  class desk_t {
  public:
    desk_t(const place_t &place, fs::path record):
        record(std::move(record)),
        place(place) {
    }

    json entry(const std::string &id, const std::string &who = "laptop") const {
      for (const auto &one : place.status(who)["devices"]) {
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
      return place.connect(who).ask("POST", "/usb/eject?id=" + id + (force ? "&force=1" : ""));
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

    const fs::path record;
    const place_t &place;
  };

  inline void format(wchar_t letter, const std::string &kind, const std::string &serial) {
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

  inline std::string seen(const disk_t &disk) {
    return "largest transfer read " + std::to_string(disk.largest_read / 1024) + " KB, write " + std::to_string(disk.largest_write / 1024) + " KB";
  }

  inline void first_plug(desk_t &desk, std::shared_ptr<disk_t> disk, std::uint32_t chunk) {
    part("plugging in, " + size_name(chunk));
    auto about = desk.place.status();
    check("the server finds the real driver", about["driver"] == "ready" && !installed().version.empty() && about["driver_version"] == installed().version, about.dump());
    note("driver " + installed().version);
    check("the registry has nothing for this stick before", in_registry() == "nothing", in_registry());
    auto from = clock_t_::now();
    cable_t cable(desk.place, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(chunk));
    check("the server accepts the stick", cable.status == 101, desk.why(cable));
    bool ready = desk.ready(cable);
    auto ready_time = since(from);
    check("the real driver passes the owner check and the state becomes ready", ready, desk.why(cable));
    if (!ready) {
      return;
    }
    note("attach to ready: " + ms(ready_time));
    check("the transfer size in the registry is the one asked for", in_registry() == (chunk ? std::to_string(chunk) : "nothing"), in_registry());
    auto entry = desk.entry(cable.id);
    check("status shows the id from the attach answer", entry.value("id", "") == cable.id && entry.value("busid", "") == "1-2" && entry.value("name", "") == "A stick", entry.dump());
    check("the real usbip.exe lists it once", plugged().size() == 1 && port_of("1-2") > 0);
    check("it is written down for a clean start later", recorded_port(desk.record, "1-2") > 0);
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
      auto busy = desk.eject(cable.id);
      note("answer after " + ms(since(asked)));
      check("eject with a file open answers that it is in use", busy.status == 409 && busy.error() == "in_use", std::to_string(busy.status) + " " + busy.body);
      bool second = WriteFile(open.get(), data.data() + 2 * MB, MB, &wrote, nullptr) && wrote == MB;
      check("and the open file goes on", first && second && !cable.closed(), error_text(GetLastError()));
    }
    auto asked = clock_t_::now();
    auto done = desk.eject(cable.id);
    check("eject after closing the file works", done.status == 200 && done.value().value("ok", false), std::to_string(done.status) + " " + done.body);
    note("answer after " + ms(since(asked)));
    check("and the server then closes the connection", cable.closed_within(5s));
    desk.let_go("eject", disk->serial, "1-2");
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

  inline void second_plug(desk_t &desk, std::shared_ptr<disk_t> disk, std::uint32_t chunk) {
    part("plugging in again, " + size_name(chunk));
    auto from = clock_t_::now();
    cable_t cable(desk.place, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(chunk));
    if (!check("it can be plugged in again", desk.ready(cable), desk.why(cable))) {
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
    auto forced = desk.eject(cable.id, true);
    check("force closes it with a file open", open && forced.status == 200 && cable.closed_within(5s), std::to_string(forced.status) + " " + forced.body);
    open.close();
    desk.let_go("force", disk->serial, "1-2");
    check("nothing stays in the registry after force", registry_becomes("nothing"), in_registry());
  }

  class writer_t {
  public:
    explicit writer_t(wchar_t letter):
        thread([this, path = path_of(letter, "moving.bin")] {
          file_t file(path, GENERIC_WRITE, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH);
          room_t room(MB);
          while (!leaving) {
            DWORD wrote = 0;
            OVERLAPPED place {};
            place.Offset = static_cast<DWORD>(moved % (48 * MB));
            if (!file || !WriteFile(file.get(), room.get(), MB, &wrote, &place)) {
              error = GetLastError();
              break;
            }
            moved += wrote;
          }
          over = true;
        }) {
    }

    writer_t(const writer_t &) = delete;
    writer_t &operator=(const writer_t &) = delete;

    ~writer_t() {
      stop();
    }

    void stop() {
      leaving = true;
      if (thread.joinable()) {
        thread.join();
      }
    }

    bool runs() const {
      return eventually([this] {
               return moved > 8 * MB || over;
             }) &&
             !over;
    }

    bool ends_with_an_error() const {
      return eventually([this] {
               return over.load();
             },
                        20s) &&
             error != 0;
    }

    std::atomic<DWORD> error {0};
    std::atomic<std::uint64_t> moved {0};
    std::atomic_bool over {false};

  private:
    std::atomic_bool leaving {false};
    std::thread thread;
  };

  using watches_t = std::vector<std::unique_ptr<watch_t>>;

  inline void watch(watches_t &watches, const std::string &why, int port) {
    watches.push_back(std::make_unique<watch_t>(why, port));
  }

  inline void report(watches_t &watches) {
    for (auto &watch : watches) {
      eventually([&] {
        return watch->age() > 40000;
      },
                 45s);
      watch->report();
    }
  }

  template<class F>
  void step(const std::string &name, F work) {
    try {
      work();
    } catch (const std::exception &e) {
      check(name + " runs to its end", false, e.what());
    }
  }

  inline void end_after(std::chrono::minutes limit) {
    std::thread([limit] {
      std::this_thread::sleep_for(limit);
      check("the whole run ends in time", false);
      std::cout.flush();
      TerminateProcess(GetCurrentProcess(), 1);
    }).detach();
  }

  inline int result() {
    say("--- " + std::to_string(passed) + " passed, " + std::to_string(bad) + " failed, " + std::to_string(since(started) / 1000) + " s");
    return bad ? 1 : 0;
  }
}

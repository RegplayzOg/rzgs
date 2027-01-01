#if defined(_WIN32) && defined(RZ_USB_REAL)
  #include "pc.h"

using namespace std::literals;

namespace {
  using namespace usb_test;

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

  struct own_site_t {
    site_t site;
  };

  class bench_t: public own_site_t, public desk_t {
  public:
    explicit bench_t(const fs::path &folder):
        desk_t(site, folder / "usb_devices.json"),
        folder(folder) {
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

    const fs::path folder;
    std::atomic_bool named {false};
    std::atomic_int problems {0};
  };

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

  int stay(const fs::path &folder) {
    bench_t bench(folder);
    bench.open();
    auto disk = std::make_shared<disk_t>("RZ0000000004", 16 * MB);
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-4", "laptop", "storage", fields(MB));
    std::ofstream(folder / (bench.ready(cable) ? "ready" : "failed")) << "x";
    std::this_thread::sleep_for(2min);
    return 0;
  }

  void cut_while_writing(bench_t &bench, std::shared_ptr<disk_t> disk, watches_t &watches, std::uint32_t chunk) {
    part("connection cut in the middle of a write, " + size_name(chunk));
    cable_t cable(bench.site, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(chunk));
    auto letter = bench.ready(cable) ? wait_letter(disk->serial) : L'\0';
    if (!check("plugged in for the cut", letter != 0, bench.why(cable))) {
      return;
    }
    auto port = recorded_port(bench.record, "1-2");
    cable.set_round_trip(4ms);
    auto before = disk->written.load();
    writer_t writer(letter);
    eventually([&] {
      return writer.over || disk->written - before > 6 * MB;
    },
               20s);
    check("the write is running", !writer.over && disk->written - before > 6 * MB, std::to_string(writer.moved) + " " + error_text(writer.error));
    auto from = clock_t_::now();
    cable.cut(true);
    check("Windows ends the write with an error", writer.ends_with_an_error(), error_text(writer.error));
    note("write ended after " + ms(since(from)) + " with " + error_text(writer.error));
    writer.stop();
    bench.let_go("cut", disk->serial, "1-2");
    check("nothing stays in the registry after the cut", registry_becomes("nothing"), in_registry());
    check("status is empty", eventually([&] {
            return bench.site.status()["devices"].empty();
          }),
          bench.site.status().dump());
    watch(watches, "after the cut", port);
  }

  void removed_by_windows(bench_t &bench, std::shared_ptr<disk_t> disk, watches_t &watches) {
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
      watch(watches, "after it was unplugged by hand", port);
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

  void server_stop(bench_t &bench, std::shared_ptr<disk_t> disk, watches_t &watches) {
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
    watch(watches, "after the server stop", port);
  }

  void killed_server(bench_t &bench, watches_t &watches) {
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
    watch(watches, "after the killed server was cleaned up", port);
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
    end_after(9min);
    timeBeginPeriod(1);
    auto folder = fs::temp_directory_path() / ("rzusbreal" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(folder);
    {
      bench_t bench(folder);
      watches_t watches;
      auto disk = std::make_shared<disk_t>("RZ0000000001", 192 * MB);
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
      report(watches);
      check("the list for the next start is gone", !fs::exists(bench.record) && !fs::exists(folder / "killed" / "usb_devices.json"));
      check("usbip.exe lists nothing any more", plugged().empty(), run(tool() + " port").text);
    }
    std::error_code ec;
    fs::remove_all(folder, ec);
    return result();
  }
}

int main(int count, char **words) {
  if (count == 3 && words[1] == "--stay"s) {
    return stay(words[2]);
  }
  return all();
}
#endif

#if defined(_WIN32) && defined(RZ_USB_REAL)
  #include "pc.h"

  #include <src/crypto.h>

  #include <openssl/rand.h>
  #include <tlhelp32.h>

using namespace std::literals;

namespace {
  using namespace usb_test;
  using crypto::PERM;

  constexpr unsigned short HTTPS_PORT = 47984;
  constexpr unsigned short HTTP_PORT = 47989;
  constexpr unsigned short CONFIG_PORT = 47990;
  constexpr wchar_t SERVICE[] = L"ApolloService";
  constexpr auto ALL = static_cast<std::uint32_t>(PERM::_all);
  constexpr auto FIRST = static_cast<std::uint32_t>(PERM::_first);
  constexpr auto DEFAULT = static_cast<std::uint32_t>(PERM::_default);
  constexpr auto USB = static_cast<std::uint32_t>(PERM::usb_devices);

  struct paired_t {
    std::string name;
    std::string uuid;
    std::optional<std::uint32_t> perm;
  };

  const std::vector<paired_t> PAIRED {
    {"laptop", "00000000-0000-4000-8000-000000000001", ALL},
    {"tablet", "00000000-0000-4000-8000-000000000002", DEFAULT | USB},
    {"first", "00000000-0000-4000-8000-000000000003", FIRST},
    {"new", "00000000-0000-4000-8000-000000000004", DEFAULT},
    {"old", "00000000-0000-4000-8000-000000000005", std::nullopt}
  };

  std::string uuid_of(const std::string &name) {
    return std::ranges::find(PAIRED, name, &paired_t::name)->uuid;
  }

  std::string said(const answer_t &answer) {
    return std::to_string(answer.status) + " " + answer.body.substr(0, 300);
  }

  bool rejected(const answer_t &answer) {
    return answer.status == 200 && answer.body.find("status_code=\"401\"") != answer.body.npos;
  }

  answer_t try_to_ask(unsigned short port, const creds_t *creds, const std::string &path, const std::string &headers = "") {
    try {
      return client_t(port, creds).ask("GET", path, headers);
    } catch (const std::exception &) {
      return {};
    }
  }

  bool may_stop_everything() {
    HANDLE token = nullptr;
    TOKEN_PRIVILEGES wanted {1, {{{}, SE_PRIVILEGE_ENABLED}}};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token)) {
      return false;
    }
    bool good = LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &wanted.Privileges[0].Luid) &&
                AdjustTokenPrivileges(token, FALSE, &wanted, 0, nullptr, nullptr) &&
                GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return good;
  }

  class process_t {
  public:
    explicit process_t(DWORD id = 0):
        id(id),
        handle(id ? OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id) : nullptr) {
    }

    process_t(const process_t &) = delete;
    process_t &operator=(const process_t &) = delete;

    ~process_t() {
      if (handle) {
        CloseHandle(handle);
      }
    }

    explicit operator bool() const {
      return handle != nullptr;
    }

    bool ended_within(millis_t limit) const {
      return handle && WaitForSingleObject(handle, static_cast<DWORD>(limit.count())) == WAIT_OBJECT_0;
    }

    DWORD code() const {
      DWORD value = STILL_ACTIVE;
      GetExitCodeProcess(handle, &value);
      return value;
    }

    bool kill() const {
      return handle && TerminateProcess(handle, 1);
    }

    const DWORD id;

  private:
    HANDLE handle;
  };

  class service_t {
  public:
    service_t():
        manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)),
        service(OpenServiceW(manager, SERVICE, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS)) {
    }

    service_t(const service_t &) = delete;
    service_t &operator=(const service_t &) = delete;

    ~service_t() {
      CloseServiceHandle(service);
      CloseServiceHandle(manager);
    }

    SERVICE_STATUS_PROCESS now() const {
      SERVICE_STATUS_PROCESS status {};
      DWORD size = 0;
      QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE *>(&status), sizeof(status), &size);
      return status;
    }

    bool start() const {
      return StartServiceW(service, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    }

    void ask_to_stop() const {
      SERVICE_STATUS status {};
      ControlService(service, SERVICE_CONTROL_STOP, &status);
    }

    bool stopped_within(millis_t limit) const {
      return eventually([this] {
        return now().dwCurrentState == SERVICE_STOPPED;
      },
                        limit);
    }

    DWORD program() const {
      auto parent = now().dwProcessId;
      auto all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      PROCESSENTRY32W one {};
      one.dwSize = sizeof(one);
      DWORD found = 0;
      for (bool more = Process32FirstW(all, &one); more; more = Process32NextW(all, &one)) {
        if (parent && one.th32ParentProcessID == parent && _wcsicmp(one.szExeFile, L"sunshine.exe") == 0) {
          found = one.th32ProcessID;
        }
      }
      CloseHandle(all);
      return found;
    }

  private:
    SC_HANDLE manager;
    SC_HANDLE service;
  };

  class program_t: public place_t {
  public:
    explicit program_t(fs::path folder):
        folder(std::move(folder)),
        config(this->folder / "config") {
      number = HTTPS_PORT;
      std::array<unsigned char, 24> random {};
      RAND_bytes(random.data(), random.size());
      for (auto one : random) {
        password += static_cast<char>('a' + one % 26);
      }
    }

    bool prepare() {
      service.ask_to_stop();
      if (!service.stopped_within(30s)) {
        return false;
      }
      for (auto name : {"sunshine_state.json", "usb_devices.json", "sunshine.log", "sunshine.log.backup"}) {
        std::error_code ec;
        fs::remove(config / name, ec);
      }
      json devices = json::array();
      for (const auto &one : PAIRED) {
        json device {{"name", one.name}, {"uuid", one.uuid}, {"cert", creds_of(one.name).cert}, {"display_mode", ""}};
        if (one.perm) {
          device["perm"] = *one.perm;
        }
        devices.push_back(std::move(device));
      }
      json state {{"root", {{"uniqueid", "00000000-0000-4000-8000-0000000000FF"}, {"named_devices", devices}}}};
      std::ofstream(config / "sunshine_state.json") << state.dump(2);
      auto ended = run("\"" + (folder / "sunshine.exe").string() + "\" --creds tester " + password);
      return ended.code == 0 && saved().contains("password");
    }

    json saved() const {
      std::ifstream in(config / "sunshine_state.json");
      return json::parse(in, nullptr, false);
    }

    std::uint32_t saved_perm(const std::string &name) const {
      for (const auto &one : saved()["root"]["named_devices"]) {
        if (one["uuid"] == uuid_of(name)) {
          return one.value("perm", 0u);
        }
      }
      return 0;
    }

    bool answers(millis_t limit = 90s) const {
      return eventually([this] {
        return try_to_ask(HTTPS_PORT, &creds_of("laptop"), "/serverinfo").status == 200 && try_to_ask(CONFIG_PORT, nullptr, "/login").status == 200;
      },
                        limit);
    }

    answer_t ask(const std::string &method, const std::string &path, const json &body = nullptr) {
      if (cookie.empty()) {
        cookie = log_in();
      }
      auto text = body.is_null() ? "" : body.dump();
      auto headers = "Cookie: " + cookie + "\r\n" + (text.empty() ? "" : "Content-Type: application/json\r\n");
      return client_t(CONFIG_PORT, nullptr).ask(method, path, headers, text);
    }

    std::string log_in() const {
      json body {{"username", "tester"}, {"password", password}};
      auto text = client_t(CONFIG_PORT, nullptr).ask("POST", "/api/login", "Content-Type: application/json\r\n", body.dump()).headers["Set-Cookie"];
      return text.substr(0, text.find(';'));
    }

    json clients() {
      return ask("GET", "/api/clients/list").value();
    }

    json client(const std::string &name) {
      for (const auto &one : clients()["named_certs"]) {
        if (one["uuid"] == uuid_of(name)) {
          return one;
        }
      }
      return json::object();
    }

    bool set_right(const std::string &name, bool allowed) {
      auto one = client(name);
      auto perm = one.value("perm", std::uint32_t(0));
      one["perm"] = allowed ? perm | USB : perm & ~USB;
      return ask("POST", "/api/clients/update", one).value().value("status", false);
    }

    void new_login() {
      cookie.clear();
    }

    void keep_log() {
      std::ifstream in(config / "sunshine.log");
      for (std::string line; std::getline(in, line);) {
        while (!line.empty() && line.back() <= ' ') {
          line.pop_back();
        }
        auto text = line.substr(std::min(line.find("]: "), line.size()));
        bool problem = text.find("Warning: ") != text.npos || text.find("Error: ") != text.npos || text.find("Fatal: ") != text.npos;
        bool usb = text.find(": USB: ") != text.npos;
        if (usb) {
          usb_lines.push_back(text.substr(3));
          usb_problems += problem;
        } else if (problem) {
          other_problems.insert(text.substr(3));
        }
        named = named || line.find("A stick") != line.npos;
      }
    }

    const fs::path folder;
    const fs::path config;
    service_t service;
    std::vector<std::string> usb_lines;
    std::set<std::string> other_problems;
    int usb_problems = 0;
    bool named = false;

  private:
    std::string password;
    std::string cookie;
  };

  bool begin(program_t &program) {
    part("starting the installed rzgs");
    check("test rights", may_stop_everything());
    check("the paired devices and the login are prepared", program.prepare());
    auto from = clock_t_::now();
    check("the service starts", program.service.start(), error_text(GetLastError()));
    bool there = program.answers();
    note("answers after " + ms(since(from)));
    if (!check("the HTTPS port and the settings port answer", there)) {
      program.keep_log();
      for (const auto &line : program.other_problems) {
        note(line);
      }
      return false;
    }
    check("it runs under the service", program.service.program() != 0);
    return true;
  }

  void who_may(program_t &program) {
    part("who may see and use the USB part");
    const std::string upgrade = "Connection: Upgrade\r\nUpgrade: rz-usb\r\n";
    const std::string plug = "/usb/attach?busid=1-2&name=A%20stick&kind=storage";
    for (const auto &[path, headers] : {std::pair {"/usb/status"s, ""s}, std::pair {plug, upgrade}}) {
      auto what = path.substr(0, path.find('?'));
      auto nobody = try_to_ask(HTTPS_PORT, nullptr, path, headers);
      check(what + " without a certificate gets nothing", nobody.status == 0 || rejected(nobody), said(nobody));
      auto stranger = try_to_ask(HTTPS_PORT, &creds_of("stranger"), path, headers);
      check(what + " with an unknown certificate gets 401", rejected(stranger), said(stranger));
    }
    for (const auto &one : PAIRED) {
      bool may = one.perm.value_or(FIRST) & USB;
      auto answer = program.connect(one.name).ask("GET", "/usb/status");
      auto value = answer.value();
      check("status for \"" + one.name + "\" says " + (may ? "allowed" : "not allowed"),
            answer.status == 200 && value["allowed"] == may && value["driver"] == "ready" && value["driver_version"] == installed().version && value["devices"].empty(),
            said(answer));
      if (!may) {
        cable_t cable(program, std::make_shared<stick_t>(std::make_shared<disk_t>("RZ0000000002", 16 * MB)), "1-2", one.name);
        check("and plugging in is refused", cable.status == 403 && cable.error == "not_allowed", std::to_string(cable.status) + " " + cable.error);
      }
    }
    check("nothing was plugged in by that", plugged().empty());
  }

  void client_list(program_t &program) {
    part("the client list for the app");
    auto closed = try_to_ask(CONFIG_PORT, nullptr, "/api/clients/list");
    check("without a login there is no list", closed.status == 401 && closed.body.find("named_certs") == closed.body.npos, said(closed));
    auto list = program.clients();
    check("usb_driver is ready", list.value("usb_driver", "") == "ready", list.value("usb_driver", "nothing"));
    check("usb_driver_version is the installed one", !installed().version.empty() && list.value("usb_driver_version", "") == installed().version, list.value("usb_driver_version", "nothing") + " and " + installed().version);
    check("a first device has every right but this one", FIRST == (ALL & ~USB) && program.client("first").value("perm", 0u) == FIRST, program.client("first").dump());
    check("a device from before the rights has the same", program.client("old").value("perm", 0u) == FIRST, program.client("old").dump());
    check("a new device has the default rights, without this one", !(DEFAULT & USB) && program.client("new").value("perm", 0u) == DEFAULT, program.client("new").dump());
  }

  void right_taken(program_t &program, desk_t &desk, std::shared_ptr<disk_t> disk, watches_t &watches) {
    part("the right is taken away while a stick is in use");
    auto second = std::make_shared<disk_t>("RZ0000000003", 32 * MB);
    cable_t other(program, std::make_shared<stick_t>(second), "2-1", "tablet");
    cable_t cable(program, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
    auto letter = desk.ready(cable) ? wait_letter(disk->serial) : L'\0';
    bool both = desk.ready(other, "tablet") && letter && eventually([&] {
                  return letter_of(second->serial) != 0;
                },
                                                                    30s);
    if (!check("two devices have a stick plugged in", both, desk.why(cable) + "; " + desk.why(other, "tablet"))) {
      return;
    }
    check("each sees only its own", program.status("laptop")["devices"].size() == 1 && program.status("tablet")["devices"].size() == 1);
    auto port = recorded_port(desk.record, "1-2");
    writer_t writer(letter);
    check("a write is running", writer.runs(), error_text(writer.error));
    auto from = clock_t_::now();
    check("the app takes the right away", program.set_right("laptop", false));
    check("the connection is closed", cable.closed_within(5s));
    note("closed after " + ms(since(from)));
    check("Windows ends the write with an error", writer.ends_with_an_error(), error_text(writer.error));
    writer.stop();
    desk.let_go("right taken away", disk->serial, "1-2");
    check("nothing stays in the registry", registry_becomes("nothing"), in_registry());
    auto status = program.status();
    check("status now says not allowed", status["allowed"] == false && status["devices"].empty(), status.dump());
    {
      cable_t again(program, std::make_shared<stick_t>(disk), "1-2");
      check("plugging in again is refused", again.status == 403 && again.error == "not_allowed", std::to_string(again.status) + " " + again.error);
    }
    check("it is saved", !(program.client("laptop").value("perm", USB) & USB) && !(program.saved_perm("laptop") & USB));
    check("the other device keeps its stick", !other.closed() && desk.entry(other.id, "tablet").value("state", "") == "ready" && port_of("2-1") != 0, desk.why(other, "tablet"));
    watch(watches, "after the right was taken away", port);

    port = recorded_port(desk.record, "2-1");
    check("the app removes the other device", program.ask("POST", "/api/clients/unpair", {{"uuid", uuid_of("tablet")}}).value().value("status", false));
    check("that ends its stick too", other.closed_within(5s));
    desk.let_go("device removed", second->serial, "2-1");
    auto answer = program.connect("tablet").ask("GET", "/usb/status");
    check("and it is unknown now", rejected(answer), said(answer));
    watch(watches, "after the device was removed", port);
    check("the app gives the right back", program.set_right("laptop", true) && program.status()["allowed"] == true);
  }

  struct request_t {
    std::string name;
    std::function<answer_t()> ask;
    std::function<bool(const answer_t &)> good;
    long long worst = 0;
    int count = 0;
    std::string wrong;
  };

  void meanwhile(program_t &program, desk_t &desk, std::shared_ptr<disk_t> disk) {
    part("normal requests while a stick moves data");
    const fs::path folder = "C:\\rz-usb-files";
    fs::create_directories(folder);
    auto problem = write_file(folder / "get.bin", 91, 8 * MB);
    check("a file to fetch is ready", problem.empty(), problem);
    const std::string where = "C%3A%5Crz-usb-files";
    std::vector<char> sent(MB);
    noise_t(92).fill(sent);
    int uploads = 0;

    cable_t cable(program, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
    auto letter = desk.ready(cable) ? wait_letter(disk->serial) : L'\0';
    if (!check("plugged in", letter != 0, desk.why(cable))) {
      return;
    }
    auto get = [&program](const std::string &path) {
      return [&program, path] {
        return program.connect().ask("GET", path);
      };
    };
    auto has = [](const std::string &text) {
      return [text](const answer_t &answer) {
        return answer.status == 200 && answer.body.find(text) != answer.body.npos;
      };
    };
    std::vector<request_t> all {
      {"/serverinfo", get("/serverinfo?uniqueid=1"), has("status_code=\"200\"")},
      {"/applist", get("/applist"), has("<AppTitle>")},
      {"/usb/status", get("/usb/status"), has("\"ready\"")},
      {"/files/places", get("/files/places"), has("\"drives\"")},
      {"/files/list", get("/files/list?path=" + where), has("get.bin")},
      {"/files/get", get("/files/get?path=" + where + "%5Cget.bin"), [](const answer_t &answer) {
         sum_t sum;
         sum.add(answer.body.data(), answer.body.size());
         return answer.status == 200 && sum.text() == expected_sum(91, 8 * MB);
       }},
      {"/files/upload", [&] {
         auto number = std::to_string(++uploads);
         return program.connect().ask("POST", "/files/upload?dir=" + where + "&name=sent" + number + ".bin&id=rzusbtest" + number + "&offset=0&total=" + std::to_string(MB), "", std::string(sent.begin(), sent.end()));
       },
       has("\"have\":" + std::to_string(MB))},
      {"/api/clients/list", [&program] {
         return program.ask("GET", "/api/clients/list");
       },
       has("usb_driver")}
    };
    auto round = [&all](int times) {
      for (int i = 0; i < times; ++i) {
        for (auto &one : all) {
          auto from = clock_t_::now();
          auto answer = one.ask();
          one.worst = std::max(one.worst, since(from));
          ++one.count;
          if (!one.good(answer) && one.wrong.empty()) {
            one.wrong = said(answer);
          }
        }
      }
    };
    round(3);
    std::string quiet;
    for (auto &one : all) {
      quiet += one.name + " " + ms(one.worst) + (one.wrong.empty() ? "" : " WRONG " + one.wrong) + ", ";
      one.worst = 0;
    }
    note("without traffic, worst of 3: " + quiet);

    writer_t writer(letter);
    eventually([&] {
      return writer.moved > 4 * MB || writer.over;
    });
    auto from = clock_t_::now();
    auto before = writer.moved.load();
    while (since(from) < 10000) {
      round(1);
    }
    auto moved = writer.moved - before;
    auto took = since(from);
    check("the stick kept moving data all the time", !writer.over && moved > 20 * MB, std::to_string(moved / MB) + " MB, " + error_text(writer.error));
    note(std::to_string(moved / MB) + " MB written in " + ms(took));
    for (const auto &one : all) {
      check(one.name + " answers right, " + std::to_string(one.count) + " times", one.wrong.empty(), one.wrong);
      check(one.name + " answers in time", one.worst < 2000, ms(one.worst));
      note("slowest " + ms(one.worst));
    }
    auto open = run("curl.exe -s http://127.0.0.1:" + std::to_string(HTTP_PORT) + "/serverinfo");
    check("the plain port answers too", open.text.find("status_code=\"200\"") != open.text.npos, open.text.substr(0, 200));
    check("an uploaded file is right", sum_of((folder / "sent1.bin").wstring()) == expected_sum(92, MB));
    writer.stop();
    auto done = desk.eject(cable.id);
    check("and then it ejects", done.status == 200 && cable.closed_within(5s), said(done));
    desk.let_go("eject", disk->serial, "1-2");
    std::error_code ec;
    fs::remove_all(folder, ec);
  }

  struct ending_t {
    std::string what;
    std::function<void(program_t &)> act;
    DWORD code;
    bool comes_back;
    bool busy;
  };

  void clean_end(program_t &program, desk_t &desk, std::shared_ptr<disk_t> disk, watches_t &watches, const ending_t &ending) {
    const auto title = ending.what + (ending.busy ? " in the middle of a write" : " with a stick plugged in");
    part(title);
    cable_t cable(program, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
    auto letter = desk.ready(cable) ? wait_letter(disk->serial) : L'\0';
    check("plugged in, with its size in the registry", letter && in_registry() == std::to_string(MB), desk.why(cable) + " " + in_registry());
    auto port = recorded_port(desk.record, "1-2");
    process_t process(program.service.program());
    check("the program is found", !!process, error_text(GetLastError()));
    std::optional<writer_t> writer;
    if (ending.busy) {
      writer.emplace(letter);
      check("a write is running", writer->runs(), error_text(writer->error));
    }
    auto from = clock_t_::now();
    ending.act(program);
    bool ended = process.ended_within(25s);
    auto took = since(from);
    program.keep_log();
    check("the program ends by itself in time", ended && took < 9000, ms(took));
    check("with its normal code", process.code() == ending.code, std::to_string(process.code()));
    note("ended after " + ms(took) + " with code " + std::to_string(process.code()));
    check("the laptop's connection is closed", cable.closed_within(3s));
    if (writer) {
      check("Windows ends the write with an error", writer->ends_with_an_error(), error_text(writer->error));
      writer.reset();
    }
    desk.let_go(title, disk->serial, "1-2");
    check("nothing stays in the registry", registry_becomes("nothing"), in_registry());
    check("and no note for the next start", !fs::exists(desk.record));
    watch(watches, "after " + title, port);
    program.new_login();
    if (!ending.comes_back) {
      check("the service has stopped", program.service.stopped_within(30s));
      check("nothing is left running", program.service.program() == 0);
      program.service.start();
    }
    check("the next start answers", program.answers());
    check("with an empty list", program.status()["devices"].empty() && program.status()["allowed"] == true, program.status().dump());
  }

  void hard_kill(program_t &program, desk_t &desk, std::shared_ptr<disk_t> disk, watches_t &watches) {
    part("a hard kill in the middle of a write");
    cable_t cable(program, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
    auto letter = desk.ready(cable) ? wait_letter(disk->serial) : L'\0';
    check("plugged in for the kill", letter != 0, desk.why(cable));
    process_t process(program.service.program());
    writer_t writer(letter);
    check("a write is running", writer.runs(), error_text(writer.error));
    check("the program is killed", process.kill() && process.ended_within(5s), error_text(GetLastError()));
    auto from = clock_t_::now();
    auto port = recorded_port(desk.record, "1-2");
    check("its note is still there", port != 0);
    check("and so is the transfer size in the registry", in_registry() == std::to_string(MB), in_registry());
    program.keep_log();
    check("Windows ends the write with an error", writer.ends_with_an_error(), error_text(writer.error));
    writer.stop();
    program.new_login();
    check("the service starts it again", program.answers());
    note("answers again after " + ms(since(from)));
    check("as a new program", program.service.program() != 0 && program.service.program() != process.id);
    check("the new one cleans up: no note, no port, no disk", eventually([&] {
            return !fs::exists(desk.record) && port_of("1-2") == 0 && letter_of(disk->serial) == 0;
          },
                                                                      20s),
          std::string(fs::exists(desk.record) ? "note " : "") + std::to_string(port_of("1-2")));
    note("clean after " + ms(since(from)));
    check("no transfer size either", registry_becomes("nothing"), in_registry());
    watch(watches, "after the kill was cleaned up", port);
    cable_t again(program, std::make_shared<stick_t>(disk), "1-2", "laptop", "storage", fields(MB));
    check("and a stick works at once", desk.ready(again) && wait_letter(disk->serial) != 0, desk.why(again));
    auto done = desk.eject(again.id);
    check("and ejects", done.status == 200 && again.closed_within(5s), said(done));
    desk.let_go("eject after the kill", disk->serial, "1-2");
  }

  int all(const fs::path &folder) {
    end_after(13min);
    timeBeginPeriod(1);
    program_t program(folder);
    desk_t desk(program, program.config / "usb_devices.json");
    watches_t watches;
    auto disk = std::make_shared<disk_t>("RZ0000000001", 192 * MB);
    bool there = false;
    step("the start", [&] {
      there = begin(program);
    });
    if (!there) {
      return result();
    }
    step("the rights", [&] {
      who_may(program);
    });
    step("the client list", [&] {
      client_list(program);
    });
    step("the first plug", [&] {
      first_plug(desk, disk, MB);
    });
    step("the second plug", [&] {
      second_plug(desk, disk, MB);
    });
    step("the right", [&] {
      right_taken(program, desk, disk, watches);
    });
    step("the requests", [&] {
      meanwhile(program, desk, disk);
    });
    const std::vector<ending_t> endings {
      {"stopping the service", [](program_t &program) {
         program.service.ask_to_stop();
       },
       0,
       false,
       false},
      {"stopping the service", [](program_t &program) {
         program.service.ask_to_stop();
       },
       0,
       false,
       true},
      {"restarting from the app", [](program_t &program) {
         program.ask("POST", "/api/restart", json::object());
       },
       0,
       true,
       false},
      {"quitting from the app", [](program_t &program) {
         program.ask("POST", "/api/quit", json::object());
       },
       ERROR_SHUTDOWN_IN_PROGRESS,
       false,
       true}
    };
    for (const auto &ending : endings) {
      step(ending.what, [&] {
        clean_end(program, desk, disk, watches, ending);
      });
    }
    step("the kill", [&] {
      hard_kill(program, desk, disk, watches);
    });
    part("at the end");
    report(watches);
    program.service.ask_to_stop();
    check("the service stops", program.service.stopped_within(30s));
    program.keep_log();
    check("nothing is left: no port, no note, no transfer size", plugged().empty() && !fs::exists(desk.record) && in_registry() == "nothing", run(tool() + " port").text);
    for (const auto &line : program.usb_lines) {
      note("log: " + line);
    }
    check("the log has lines about USB", !program.usb_lines.empty());
    check("and no complaint", program.usb_problems == 0, std::to_string(program.usb_problems));
    check("device names stay out of the log", !program.named);
    for (const auto &line : program.other_problems) {
      note("other messages: " + line);
    }
    return result();
  }
}

int main(int count, char **words) {
  if (count != 2) {
    return 2;
  }
  return all(words[1]);
}
#endif

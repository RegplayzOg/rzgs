#include "files.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

#include <windows.h>

#include <initguid.h>

#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <sherrors.h>
#include <userenv.h>
#include <wincodec.h>
#include <wtsapi32.h>

#include <nlohmann/json.hpp>

using namespace std::literals;

namespace files {
  namespace {
    using json = nlohmann::json;
    using clock_t = std::chrono::steady_clock;
    using headers_t = std::vector<std::pair<std::string, std::string>>;

    constexpr std::size_t MAX_ITEMS = 20000;
    constexpr std::size_t MAX_FOUND = 300;
    constexpr std::size_t MAX_CHUNK = 8 << 20;
    constexpr std::size_t MAX_FRAME = 64 << 20;
    constexpr std::size_t MAX_JOB_PATHS = 5000;
    constexpr std::size_t READ_SIZE = 512 << 10;
    constexpr auto SEARCH_TIME = 8s;
    constexpr auto JOB_WAIT = 1200ms;
    constexpr auto JOB_KEEP = 10min;
    constexpr auto THUMB_TIME = 6s;
    constexpr auto OPEN_TIME = 10s;
    constexpr auto HELPER_IDLE = 60s;
    constexpr DWORD LOCKED_VOLUME = 0x80310000;
    constexpr std::wstring_view PART_END = L".rzpart";
    constexpr std::int64_t PART_KEEP_MS = 3LL * 24 * 60 * 60 * 1000;

    std::function<void(const std::string &)> logger;
    std::atomic_bool stopping {false};

    void log(const std::string &text) {
      if (logger) {
        logger(text);
      }
    }

    class handle_t {
    public:
      handle_t() = default;

      explicit handle_t(HANDLE value):
          value(value == INVALID_HANDLE_VALUE ? nullptr : value) {
      }

      handle_t(handle_t &&other) noexcept:
          value(std::exchange(other.value, nullptr)) {
      }

      handle_t &operator=(handle_t &&other) noexcept {
        std::swap(value, other.value);
        return *this;
      }

      ~handle_t() {
        reset();
      }

      void reset() {
        if (value) {
          CloseHandle(std::exchange(value, nullptr));
        }
      }

      HANDLE get() const {
        return value;
      }

      explicit operator bool() const {
        return value != nullptr;
      }

    private:
      HANDLE value = nullptr;
    };

    template<class T>
    class com_t {
    public:
      com_t() = default;
      com_t(const com_t &) = delete;
      com_t &operator=(const com_t &) = delete;

      ~com_t() {
        if (value) {
          value->Release();
        }
      }

      T *get() const {
        return value;
      }

      T *operator->() const {
        return value;
      }

      T **out() {
        return &value;
      }

      explicit operator bool() const {
        return value != nullptr;
      }

    private:
      T *value = nullptr;
    };

    class workers_t {
    public:
      void start(int count) {
        std::lock_guard lock(mutex);
        open = true;
        while (static_cast<int>(threads.size()) < count) {
          threads.emplace_back([this] {
            run();
          });
        }
      }

      void post(std::function<void()> task) {
        {
          std::lock_guard lock(mutex);
          if (!open) {
            return;
          }
          tasks.push_back(std::move(task));
        }
        wake.notify_one();
      }

      void stop() {
        std::deque<std::function<void()>> dropped;
        {
          std::lock_guard lock(mutex);
          open = false;
          dropped.swap(tasks);
        }
        wake.notify_all();
        for (auto &thread : threads) {
          thread.join();
        }
        threads.clear();
      }

    private:
      void run() {
        while (true) {
          std::function<void()> task;
          {
            std::unique_lock lock(mutex);
            wake.wait(lock, [this] {
              return !open || !tasks.empty();
            });
            if (!open) {
              return;
            }
            task = std::move(tasks.front());
            tasks.pop_front();
          }
          try {
            task();
          } catch (const std::exception &e) {
            log("Files: a request failed: "s + e.what());
          }
        }
      }

      std::mutex mutex;
      std::condition_variable wake;
      std::deque<std::function<void()>> tasks;
      std::vector<std::thread> threads;
      bool open = false;
    };

    workers_t &workers() {
      static auto *pool = new workers_t;
      return *pool;
    }

    workers_t &thumb_workers() {
      static auto *pool = new workers_t;
      return *pool;
    }

    workers_t &job_workers() {
      static auto *pool = new workers_t;
      return *pool;
    }

    std::wstring wide(std::string_view text) {
      if (text.empty()) {
        return {};
      }
      int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
      std::wstring out(std::max(size, 0), L'\0');
      if (size > 0) {
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out.data(), size);
      }
      return out;
    }

    std::string narrow(std::wstring_view text) {
      if (text.empty()) {
        return {};
      }
      int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
      std::string out(std::max(size, 0), '\0');
      if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
      }
      return out;
    }

    std::wstring upper(std::wstring text) {
      CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
      return text;
    }

    std::string dump(const json &value) {
      return value.dump(-1, ' ', false, json::error_handler_t::replace);
    }

    bool allowed_character(wchar_t c) {
      return c >= 32 && !wcschr(L"<>\"|?*/", c);
    }

    std::optional<std::wstring> clean_path(const std::string &text) {
      std::wstring path = wide(text);
      std::replace(path.begin(), path.end(), L'/', L'\\');
      if (path.size() < 2 || path.size() > 32000 || !std::all_of(path.begin(), path.end(), allowed_character)) {
        return std::nullopt;
      }
      bool drive = path[1] == L':' && ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'));
      bool share = path.starts_with(L"\\\\");
      if (!drive && !share) {
        return std::nullopt;
      }
      if (drive && path.size() > 2 && path[2] != L'\\') {
        return std::nullopt;
      }
      if (path.find(L':', 2) != std::wstring::npos) {
        return std::nullopt;
      }
      std::vector<std::wstring> parts;
      std::size_t at = 2;
      while (at <= path.size()) {
        std::size_t end = std::min(path.find(L'\\', at), path.size());
        std::wstring part = path.substr(at, end - at);
        if (part == L"." || part == L"..") {
          return std::nullopt;
        }
        if (!part.empty()) {
          parts.push_back(std::move(part));
        }
        at = end + 1;
      }
      if (share && parts.size() < 2) {
        return std::nullopt;
      }
      std::wstring out = drive ? std::wstring {static_cast<wchar_t>(path[0] & ~0x20), L':'} : L"\\"s;
      for (const auto &part : parts) {
        out += L"\\" + part;
      }
      if (out.size() == 2) {
        out += L"\\";
      }
      return out;
    }

    bool clean_name(const std::wstring &name) {
      if (name.empty() || name.size() > 240 || name.back() == L'.' || name.back() == L' ' || name.front() == L' ') {
        return false;
      }
      if (!std::all_of(name.begin(), name.end(), [](wchar_t c) {
            return allowed_character(c) && c != L'\\' && c != L':';
          })) {
        return false;
      }
      std::wstring stem = upper(name.substr(0, name.find(L'.')));
      while (!stem.empty() && stem.back() == L' ') {
        stem.pop_back();
      }
      for (auto device : {L"CON", L"PRN", L"AUX", L"NUL"}) {
        if (stem == device) {
          return false;
        }
      }
      return !(stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) && stem[3] >= L'0' && stem[3] <= L'9');
    }

    std::wstring raw(const std::wstring &path) {
      return path.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + path.substr(2) : L"\\\\?\\" + path;
    }

    std::wstring join(const std::wstring &folder, const std::wstring &name) {
      return folder.ends_with(L'\\') ? folder + name : folder + L"\\" + name;
    }

    std::wstring parent_of(const std::wstring &path) {
      std::size_t cut = path.find_last_of(L'\\');
      if (path[1] == L':') {
        return path.size() <= 3 ? L""s : cut == 2 ? path.substr(0, 3) :
                                                   path.substr(0, cut);
      }
      return std::count(path.begin(), path.end(), L'\\') <= 3 ? L""s : path.substr(0, cut);
    }

    std::int64_t unix_ms(FILETIME time) {
      ULARGE_INTEGER value;
      value.LowPart = time.dwLowDateTime;
      value.HighPart = time.dwHighDateTime;
      return static_cast<std::int64_t>(value.QuadPart / 10000) - 11644473600000LL;
    }

    FILETIME file_time(std::int64_t ms) {
      ULARGE_INTEGER value;
      value.QuadPart = static_cast<ULONGLONG>(ms + 11644473600000LL) * 10000;
      return {value.LowPart, value.HighPart};
    }

    std::int64_t now_ms() {
      FILETIME now;
      GetSystemTimeAsFileTime(&now);
      return unix_ms(now);
    }

    std::uint64_t join_size(DWORD high, DWORD low) {
      return static_cast<std::uint64_t>(high) << 32 | low;
    }

    template<class T>
    std::optional<T> number(const std::string &text) {
      T value {};
      auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
      if (ec != std::errc {} || end != text.data() + text.size() || text.empty()) {
        return std::nullopt;
      }
      return value;
    }

    struct failure_t {
      int status;
      std::string code;
    };

    failure_t failure(DWORD error) {
      switch (error) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_NOT_A_REPARSE_POINT:
        case ERROR_CANT_RESOLVE_FILENAME:
          return {404, "not_found"};
        case ERROR_NOT_READY:
        case ERROR_NO_MEDIA_IN_DRIVE:
        case ERROR_UNRECOGNIZED_VOLUME:
          return {404, "not_ready"};
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
        case ERROR_CANT_ACCESS_FILE:
        case ERROR_LOGON_FAILURE:
        case LOCKED_VOLUME:
          return {403, "denied"};
        case ERROR_WRITE_PROTECT:
          return {403, "read_only"};
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_USER_MAPPED_FILE:
          return {423, "in_use"};
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
          return {409, "exists"};
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
        case ERROR_FILE_TOO_LARGE:
          return {507, "disk_full"};
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:
        case ERROR_FILENAME_EXCED_RANGE:
        case ERROR_DIRECTORY:
          return {400, "bad_name"};
        case ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING:
        case ERROR_CLOUD_FILE_NETWORK_UNAVAILABLE:
        case ERROR_CLOUD_FILE_UNSUCCESSFUL:
          return {503, "cloud"};
        default:
          return {500, "failed"};
      }
    }

    void send(reply_t &reply, int status, const std::string &type, const std::string &body, headers_t extra = {}) {
      extra.emplace_back("Content-Type", type);
      extra.emplace_back("Content-Length", std::to_string(body.size()));
      extra.emplace_back("Cache-Control", "no-store");
      extra.emplace_back("X-Content-Type-Options", "nosniff");
      reply.head(status, extra);
      if (!body.empty()) {
        reply.body(body.data(), body.size());
      }
    }

    void send(reply_t &reply, const json &value, int status = 200) {
      send(reply, status, "application/json", dump(value));
    }

    void fail(reply_t &reply, int status, const std::string &code, json extra = json::object()) {
      extra["error"] = code;
      send(reply, extra, status);
    }

    void fail(reply_t &reply, DWORD error) {
      auto [status, code] = failure(error);
      if (code == "failed") {
        log("Files: Windows error " + std::to_string(error));
      }
      fail(reply, status, code, {{"windows", error}});
    }

    bool is_system() {
      static const bool value = [] {
        HANDLE opened = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &opened)) {
          return false;
        }
        handle_t token(opened);
        alignas(TOKEN_USER) std::byte space[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
        DWORD size = 0;
        return GetTokenInformation(token.get(), TokenUser, space, sizeof(space), &size) &&
               IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(space)->User.Sid, WinLocalSystemSid);
      }();
      return value;
    }

    handle_t user_token() {
      HANDLE token = nullptr;
      DWORD session = is_system() ? WTSGetActiveConsoleSessionId() : 0xFFFFFFFF;
      if (session == 0xFFFFFFFF || !WTSQueryUserToken(session, &token)) {
        return {};
      }
      return handle_t(token);
    }

    class as_user_t {
    public:
      as_user_t() {
        SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &mode);
        if (is_system()) {
          token = user_token();
          ready = token && ImpersonateLoggedOnUser(token.get());
          active = ready;
        }
      }

      as_user_t(const as_user_t &) = delete;
      as_user_t &operator=(const as_user_t &) = delete;

      ~as_user_t() {
        if (active && !RevertToSelf()) {
          std::terminate();
        }
        SetThreadErrorMode(mode, nullptr);
      }

      explicit operator bool() const {
        return ready;
      }

    private:
      handle_t token;
      DWORD mode = 0;
      bool ready = true;
      bool active = false;
    };

    bool read_exact(HANDLE pipe, void *data, std::size_t size) {
      auto *at = static_cast<char *>(data);
      while (size > 0) {
        DWORD got = 0;
        if (!ReadFile(pipe, at, static_cast<DWORD>(std::min<std::size_t>(size, 1 << 20)), &got, nullptr) || got == 0) {
          return false;
        }
        at += got;
        size -= got;
      }
      return true;
    }

    bool write_exact(HANDLE pipe, const void *data, std::size_t size) {
      auto *at = static_cast<const char *>(data);
      while (size > 0) {
        DWORD put = 0;
        if (!WriteFile(pipe, at, static_cast<DWORD>(std::min<std::size_t>(size, 1 << 20)), &put, nullptr) || put == 0) {
          return false;
        }
        at += put;
        size -= put;
      }
      return true;
    }

    bool write_frame(HANDLE pipe, std::string_view data) {
      std::string frame(sizeof(std::uint32_t), '\0');
      auto size = static_cast<std::uint32_t>(data.size());
      memcpy(frame.data(), &size, sizeof(size));
      frame += data;
      return write_exact(pipe, frame.data(), frame.size());
    }

    bool read_frame(HANDLE pipe, std::string &data) {
      std::uint32_t size = 0;
      if (!read_exact(pipe, &size, sizeof(size)) || size > MAX_FRAME) {
        return false;
      }
      data.resize(size);
      return read_exact(pipe, data.data(), size);
    }

    class helper_t {
    public:
      helper_t() = default;
      helper_t(const helper_t &) = delete;
      helper_t &operator=(const helper_t &) = delete;

      ~helper_t() {
        input.reset();
        output.reset();
      }

      bool running() const {
        return process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT;
      }

      void kill() {
        if (process) {
          TerminateProcess(process.get(), 1);
        }
        input.reset();
        output.reset();
        process.reset();
      }

      bool start() {
        input.reset();
        output.reset();
        process.reset();
        handle_t token = user_token();
        if (is_system() && !token) {
          return false;
        }
        SECURITY_ATTRIBUTES inherit {sizeof(inherit), nullptr, TRUE};
        HANDLE child_in = nullptr, our_in = nullptr, our_out = nullptr, child_out = nullptr;
        if (!CreatePipe(&child_in, &our_in, &inherit, 1 << 16)) {
          return false;
        }
        handle_t child_in_holder(child_in), our_in_holder(our_in);
        if (!CreatePipe(&our_out, &child_out, &inherit, 1 << 16)) {
          return false;
        }
        handle_t child_out_holder(child_out), our_out_holder(our_out);
        SetHandleInformation(our_in, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(our_out, HANDLE_FLAG_INHERIT, 0);

        SIZE_T space = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &space);
        std::vector<std::byte> storage(space);
        auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &space)) {
          return false;
        }
        HANDLE handed[] {child_in, child_out};
        UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handed, sizeof(handed), nullptr, nullptr);

        wchar_t exe[MAX_PATH * 4];
        DWORD length = GetModuleFileNameW(nullptr, exe, std::size(exe));
        wchar_t folder[MAX_PATH];
        GetSystemDirectoryW(folder, std::size(folder));
        std::wstring command = L"\""s + std::wstring(exe, length) + L"\" " + wide(helper_arg);
        wchar_t desktop[] = L"winsta0\\default";
        STARTUPINFOEXW info {};
        info.StartupInfo.cb = sizeof(info);
        info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        info.StartupInfo.hStdInput = child_in;
        info.StartupInfo.hStdOutput = child_out;
        info.lpAttributeList = attributes;
        DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
        PROCESS_INFORMATION made {};
        BOOL ok;
        if (token) {
          info.StartupInfo.lpDesktop = desktop;
          void *environment = nullptr;
          CreateEnvironmentBlock(&environment, token.get(), FALSE);
          ok = CreateProcessAsUserW(token.get(), exe, command.data(), nullptr, nullptr, TRUE, flags, environment, folder, &info.StartupInfo, &made);
          DWORD error = GetLastError();
          if (environment) {
            DestroyEnvironmentBlock(environment);
          }
          SetLastError(error);
        } else {
          ok = CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, flags, nullptr, folder, &info.StartupInfo, &made);
        }
        DWORD error = GetLastError();
        DeleteProcThreadAttributeList(attributes);
        if (!ok) {
          log("Files: the helper did not start, Windows error " + std::to_string(error));
          return false;
        }
        CloseHandle(made.hThread);
        process = handle_t(made.hProcess);
        input = std::move(our_in_holder);
        output = std::move(our_out_holder);
        return true;
      }

      bool send(const std::string &data) {
        return input && write_frame(input.get(), data);
      }

      template<class Keep>
      bool receive(std::string &data, Keep keep) {
        auto pause = 1ms;
        while (true) {
          DWORD ready = 0;
          if (!output || !PeekNamedPipe(output.get(), nullptr, 0, nullptr, &ready, nullptr)) {
            return false;
          }
          if (ready >= sizeof(std::uint32_t)) {
            return read_frame(output.get(), data);
          }
          if (stopping || !keep()) {
            return false;
          }
          std::this_thread::sleep_for(pause);
          pause = std::min(pause * 2, 16ms);
        }
      }

    private:
      handle_t process;
      handle_t input;
      handle_t output;
    };

    struct query_t {
      request_t request;
      rights_t rights;
      std::shared_ptr<reply_t> reply;

      std::string arg(const std::string &name) const {
        auto found = request.args.find(name);
        return found == request.args.end() ? ""s : found->second;
      }

      std::optional<std::wstring> path(const std::string &name = "path") const {
        auto cleaned = clean_path(arg(name));
        if (!cleaned) {
          fail(*reply, 400, "bad_path");
        }
        return cleaned;
      }
    };

    std::wstring known_folder(const GUID &id, HANDLE token) {
      PWSTR found = nullptr;
      std::wstring path;
      if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, token, &found)) && found) {
        path = found;
      }
      CoTaskMemFree(found);
      return path;
    }

    void places(const query_t &query) {
      struct place_t {
        const char *kind;
        const GUID &id;
      };

      static const place_t wanted[] {
        {"home", FOLDERID_Profile},
        {"desktop", FOLDERID_Desktop},
        {"downloads", FOLDERID_Downloads},
        {"documents", FOLDERID_Documents},
        {"pictures", FOLDERID_Pictures},
        {"videos", FOLDERID_Videos},
        {"music", FOLDERID_Music},
        {"onedrive", FOLDERID_SkyDrive}
      };

      handle_t token = user_token();
      std::vector<std::pair<std::string, std::wstring>> found;
      for (const auto &place : wanted) {
        if (auto path = known_folder(place.id, token.get()); !path.empty()) {
          found.emplace_back(place.kind, path);
        }
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      json list = json::array();
      for (const auto &[kind, path] : found) {
        DWORD attributes = GetFileAttributesW(raw(path).c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
          list.push_back({{"kind", kind}, {"path", narrow(path)}});
        }
      }
      json drives = json::array();
      for (wchar_t letter = L'A'; letter <= L'Z'; letter++) {
        std::wstring root {letter, L':', L'\\'};
        UINT type = GetDriveTypeW(root.c_str());
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) {
          continue;
        }
        json drive {{"path", narrow(root)}};
        drive["type"] = type == DRIVE_REMOVABLE ? "removable" : type == DRIVE_REMOTE ? "network" :
                                                              type == DRIVE_CDROM    ? "disc" :
                                                                                       "fixed";
        if (type != DRIVE_REMOTE) {
          wchar_t label[MAX_PATH + 1] {};
          if (!GetVolumeInformationW(root.c_str(), label, std::size(label), nullptr, nullptr, nullptr, nullptr, 0)) {
            DWORD error = GetLastError();
            if (error != ERROR_ACCESS_DENIED) {
              continue;
            }
          }
          drive["label"] = narrow(label);
          ULARGE_INTEGER free {}, total {};
          if (GetDiskFreeSpaceExW(root.c_str(), &free, &total, nullptr)) {
            drive["free"] = free.QuadPart;
            drive["total"] = total.QuadPart;
          }
        }
        drives.push_back(std::move(drive));
      }
      wchar_t name[256];
      DWORD length = std::size(name);
      json out;
      out["version"] = 1;
      out["pc"] = GetComputerNameExW(ComputerNameDnsHostname, name, &length) ? narrow({name, length}) : ""s;
      out["places"] = std::move(list);
      out["drives"] = std::move(drives);
      out["write"] = query.rights.write;
      out["open"] = query.rights.open;
      send(*query.reply, out);
    }

    bool is_dots(const wchar_t *name) {
      return name[0] == L'.' && (name[1] == 0 || (name[1] == L'.' && name[2] == 0));
    }

    bool is_part(std::wstring_view name) {
      return name.starts_with(L'.') && name.ends_with(PART_END);
    }

    json describe(const WIN32_FIND_DATAW &entry) {
      json item {{"n", narrow(entry.cFileName)}, {"m", unix_ms(entry.ftLastWriteTime)}};
      if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        item["d"] = 1;
      } else {
        item["s"] = join_size(entry.nFileSizeHigh, entry.nFileSizeLow);
      }
      if (entry.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
        item["h"] = 1;
      }
      if ((entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && (entry.dwReserved0 == IO_REPARSE_TAG_SYMLINK || entry.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT)) {
        item["l"] = 1;
      }
      if (entry.dwFileAttributes & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_OFFLINE)) {
        item["c"] = 1;
      }
      return item;
    }

    class finder_t {
    public:
      explicit finder_t(const std::wstring &folder) {
        find = FindFirstFileExW(raw(join(folder, L"*")).c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        error = find == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        fresh = true;
      }

      finder_t(const finder_t &) = delete;
      finder_t &operator=(const finder_t &) = delete;

      ~finder_t() {
        if (find != INVALID_HANDLE_VALUE) {
          FindClose(find);
        }
      }

      const WIN32_FIND_DATAW *next() {
        while (find != INVALID_HANDLE_VALUE && (std::exchange(fresh, false) || FindNextFileW(find, &entry))) {
          if (!is_dots(entry.cFileName) && !is_part(entry.cFileName)) {
            return &entry;
          }
        }
        return nullptr;
      }

      DWORD problem() const {
        return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
      }

    private:
      HANDLE find;
      WIN32_FIND_DATAW entry {};
      DWORD error;
      bool fresh;
    };

    DWORD folder_problem(const std::wstring &path) {
      DWORD attributes = GetFileAttributesW(raw(path).c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES) {
        return GetLastError();
      }
      return attributes & FILE_ATTRIBUTE_DIRECTORY ? ERROR_SUCCESS : ERROR_PATH_NOT_FOUND;
    }

    void list(const query_t &query) {
      auto path = query.path();
      if (!path) {
        return;
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      if (DWORD error = folder_problem(*path)) {
        fail(*query.reply, error);
        return;
      }
      finder_t finder(*path);
      if (DWORD error = finder.problem()) {
        fail(*query.reply, error);
        return;
      }
      json items = json::array();
      bool more = false;
      while (auto *entry = finder.next()) {
        if (items.size() == MAX_ITEMS) {
          more = true;
          break;
        }
        items.push_back(describe(*entry));
      }
      send(*query.reply, {{"path", narrow(*path)}, {"parent", narrow(parent_of(*path))}, {"items", std::move(items)}, {"more", more}});
    }

    void search(const query_t &query) {
      auto path = query.path();
      if (!path) {
        return;
      }
      std::wstring wanted = upper(wide(query.arg("q")));
      if (wanted.empty()) {
        fail(*query.reply, 400, "bad_name");
        return;
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      if (DWORD error = folder_problem(*path)) {
        fail(*query.reply, error);
        return;
      }
      auto end = clock_t::now() + SEARCH_TIME;
      json items = json::array();
      std::deque<std::wstring> folders {*path};
      bool more = false;
      while (!folders.empty() && !more) {
        std::wstring folder = std::move(folders.front());
        folders.pop_front();
        finder_t finder(folder);
        while (auto *entry = finder.next()) {
          if (items.size() == MAX_FOUND || stopping || clock_t::now() > end) {
            more = true;
            break;
          }
          std::wstring name = entry->cFileName;
          if (upper(name).find(wanted) != std::wstring::npos) {
            json item = describe(*entry);
            item["p"] = narrow(folder);
            items.push_back(std::move(item));
          }
          constexpr DWORD skip = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM;
          bool cloud = entry->dwReserved0 != IO_REPARSE_TAG_SYMLINK && entry->dwReserved0 != IO_REPARSE_TAG_MOUNT_POINT;
          bool skipped = (entry->dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) || ((entry->dwFileAttributes & skip) && !cloud);
          if ((entry->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !skipped) {
            folders.push_back(join(folder, name));
          }
        }
      }
      send(*query.reply, {{"path", narrow(*path)}, {"items", std::move(items)}, {"more", more}});
    }

    struct download_t {
      std::shared_ptr<reply_t> reply;
      handle_t file;
      std::uint64_t left = 0;
      std::vector<char> buffer;
    };

    void pump(const std::shared_ptr<download_t> &download) {
      DWORD wanted = static_cast<DWORD>(std::min<std::uint64_t>(download->left, download->buffer.size()));
      DWORD got = 0;
      if (!ReadFile(download->file.get(), download->buffer.data(), wanted, &got, nullptr) || got == 0) {
        download->reply->drop();
        return;
      }
      download->left -= got;
      download->reply->body(download->buffer.data(), got);
      if (download->left == 0) {
        return;
      }
      download->reply->flush([download](bool ok) {
        if (ok) {
          workers().post([download] {
            pump(download);
          });
        }
      });
    }

    struct span_t {
      std::uint64_t from;
      std::uint64_t to;
    };

    std::optional<span_t> parse_range(const std::string &text, std::uint64_t size, bool &wrong) {
      wrong = false;
      if (!text.starts_with("bytes=") || text.find(',') != std::string::npos) {
        return std::nullopt;
      }
      std::string value = text.substr(6);
      std::size_t dash = value.find('-');
      if (dash == std::string::npos) {
        return std::nullopt;
      }
      auto first = number<std::uint64_t>(value.substr(0, dash));
      auto last = number<std::uint64_t>(value.substr(dash + 1));
      if (!first && !last) {
        return std::nullopt;
      }
      if (!first) {
        wrong = *last == 0 || size == 0;
        return span_t {size - std::min(*last, size), size - 1};
      }
      if (last && *last < *first) {
        return std::nullopt;
      }
      wrong = *first >= size;
      return span_t {*first, last ? std::min(*last, size - 1) : size - 1};
    }

    void get(const query_t &query) {
      auto path = query.path();
      if (!path) {
        return;
      }
      auto download = std::make_shared<download_t>();
      {
        as_user_t user;
        if (!user) {
          fail(*query.reply, 503, "no_user");
          return;
        }
        std::wstring name = raw(*path);
        DWORD attributes = GetFileAttributesW(name.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
          fail(*query.reply, 400, "is_folder");
          return;
        }
        download->file = handle_t(CreateFileW(name.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!download->file) {
          fail(*query.reply, GetLastError());
          return;
        }
      }
      LARGE_INTEGER length {};
      FILETIME written {};
      if (GetFileType(download->file.get()) != FILE_TYPE_DISK || !GetFileSizeEx(download->file.get(), &length) || !GetFileTime(download->file.get(), nullptr, nullptr, &written)) {
        fail(*query.reply, 400, "bad_path");
        return;
      }
      auto size = static_cast<std::uint64_t>(length.QuadPart);
      std::string tag = "\"" + std::to_string(size) + "-" + std::to_string(join_size(written.dwHighDateTime, written.dwLowDateTime)) + "\"";
      bool wrong = false;
      std::optional<span_t> range;
      if (query.request.if_range.empty() || query.request.if_range == tag) {
        range = parse_range(query.request.range, size, wrong);
      }
      headers_t headers {
        {"Content-Type", "application/octet-stream"},
        {"Accept-Ranges", "bytes"},
        {"ETag", tag},
        {"Cache-Control", "no-store"},
        {"X-File-Time", std::to_string(unix_ms(written))}
      };
      if (range && wrong) {
        headers.emplace_back("Content-Range", "bytes */" + std::to_string(size));
        headers.emplace_back("Content-Length", "0");
        query.reply->head(416, headers);
        return;
      }
      std::uint64_t from = range ? range->from : 0;
      download->left = range ? range->to - range->from + 1 : size;
      if (range) {
        headers.emplace_back("Content-Range", "bytes " + std::to_string(range->from) + "-" + std::to_string(range->to) + "/" + std::to_string(size));
      }
      headers.emplace_back("Content-Length", std::to_string(download->left));
      LARGE_INTEGER seek;
      seek.QuadPart = static_cast<LONGLONG>(from);
      if (from > 0 && !SetFilePointerEx(download->file.get(), seek, nullptr, FILE_BEGIN)) {
        fail(*query.reply, GetLastError());
        return;
      }
      query.reply->head(range ? 206 : 200, headers);
      if (download->left == 0) {
        return;
      }
      download->reply = query.reply;
      download->buffer.resize(static_cast<std::size_t>(std::min<std::uint64_t>(download->left, READ_SIZE)));
      pump(download);
    }

    bool clean_id(const std::string &id) {
      return id.size() >= 8 && id.size() <= 40 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
      });
    }

    std::wstring part_path(const std::wstring &folder, const std::string &id) {
      return raw(join(folder, L"." + wide(id) + std::wstring(PART_END)));
    }

    std::mutex finished_lock;
    std::deque<std::pair<std::string, std::wstring>> finished_uploads;

    std::optional<std::wstring> finished_name(const std::string &id) {
      std::lock_guard guard(finished_lock);
      for (const auto &[known, name] : finished_uploads) {
        if (known == id) {
          return name;
        }
      }
      return std::nullopt;
    }

    void remember_upload(const std::string &id, const std::wstring &name) {
      std::lock_guard guard(finished_lock);
      finished_uploads.emplace_back(id, name);
      if (finished_uploads.size() > 256) {
        finished_uploads.pop_front();
      }
    }

    void drop_old_parts(const std::wstring &folder) {
      WIN32_FIND_DATAW entry;
      HANDLE find = FindFirstFileW(raw(join(folder, L".*" + std::wstring(PART_END))).c_str(), &entry);
      if (find == INVALID_HANDLE_VALUE) {
        return;
      }
      do {
        std::wstring name = entry.cFileName;
        if (is_part(name) && clean_id(narrow(name.substr(1, name.size() - 1 - PART_END.size()))) &&
            now_ms() - unix_ms(entry.ftLastWriteTime) > PART_KEEP_MS) {
          DeleteFileW(raw(join(folder, name)).c_str());
        }
      } while (FindNextFileW(find, &entry));
      FindClose(find);
    }

    DWORD give_name(const std::wstring &from, const std::wstring &folder, std::wstring &name) {
      std::size_t dot = name.find_last_of(L'.');
      std::wstring stem = dot == std::wstring::npos || dot == 0 ? name : name.substr(0, dot);
      std::wstring end = dot == std::wstring::npos || dot == 0 ? L""s : name.substr(dot);
      for (int attempt = 1; attempt < 1000; attempt++) {
        if (attempt > 1) {
          name = stem + L" (" + std::to_wstring(attempt) + L")" + end;
        }
        if (MoveFileExW(from.c_str(), raw(join(folder, name)).c_str(), 0)) {
          return ERROR_SUCCESS;
        }
        DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) {
          return error;
        }
      }
      return ERROR_FILE_EXISTS;
    }

    void upload(const query_t &query) {
      auto folder = query.path("dir");
      if (!folder) {
        return;
      }
      std::wstring name = wide(query.arg("name"));
      std::string id = query.arg("id");
      auto offset = number<std::int64_t>(query.arg("offset"));
      auto total = number<std::int64_t>(query.arg("total"));
      auto &body = query.request.body;
      if (!clean_name(name)) {
        fail(*query.reply, 400, "bad_name");
        return;
      }
      if (!clean_id(id) || !offset || !total || *offset < -1 || *total < 0) {
        fail(*query.reply, 400, "bad_request");
        return;
      }
      if (body.size() > MAX_CHUNK) {
        fail(*query.reply, 413, "too_large");
        return;
      }
      if (auto known = finished_name(id)) {
        send(*query.reply, {{"have", *total}, {"name", narrow(*known)}});
        return;
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      std::wstring part = part_path(*folder, id);
      if (*offset == 0) {
        if (DWORD error = folder_problem(*folder)) {
          fail(*query.reply, error);
          return;
        }
        ULARGE_INTEGER free {};
        if (GetDiskFreeSpaceExW(raw(join(*folder, L"")).c_str(), &free, nullptr, nullptr) && free.QuadPart < static_cast<ULONGLONG>(*total)) {
          fail(*query.reply, ERROR_DISK_FULL);
          return;
        }
        drop_old_parts(*folder);
      }
      handle_t file(CreateFileW(part.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, *offset == 0 ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_HIDDEN, nullptr));
      if (!file) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
          send(*query.reply, {{"have", 0}});
        } else {
          fail(*query.reply, error);
        }
        return;
      }
      LARGE_INTEGER size {};
      GetFileSizeEx(file.get(), &size);
      if (*offset == -1 || *offset > size.QuadPart) {
        send(*query.reply, {{"have", size.QuadPart}});
        return;
      }
      if (*offset + static_cast<std::int64_t>(body.size()) > *total) {
        fail(*query.reply, 400, "bad_request");
        return;
      }
      LARGE_INTEGER seek;
      seek.QuadPart = *offset;
      if (!SetFilePointerEx(file.get(), seek, nullptr, FILE_BEGIN) || !SetEndOfFile(file.get()) || !write_exact(file.get(), body.data(), body.size())) {
        fail(*query.reply, GetLastError());
        return;
      }
      std::int64_t have = *offset + static_cast<std::int64_t>(body.size());
      if (have < *total) {
        send(*query.reply, {{"have", have}});
        return;
      }
      if (auto written = number<std::int64_t>(query.arg("mtime")); written && *written > 0) {
        FILETIME time = file_time(*written);
        SetFileTime(file.get(), nullptr, nullptr, &time);
      }
      file.reset();
      SetFileAttributesW(part.c_str(), FILE_ATTRIBUTE_ARCHIVE);
      if (DWORD error = give_name(part, *folder, name)) {
        fail(*query.reply, error);
        return;
      }
      remember_upload(id, name);
      send(*query.reply, {{"have", have}, {"name", narrow(name)}});
    }

    void drop_upload(const query_t &query) {
      auto folder = query.path("dir");
      if (!folder) {
        return;
      }
      std::string id = query.arg("id");
      if (!clean_id(id)) {
        fail(*query.reply, 400, "bad_request");
        return;
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      if (!DeleteFileW(part_path(*folder, id).c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        fail(*query.reply, GetLastError());
        return;
      }
      send(*query.reply, json::object());
    }

    void make_folder(const query_t &query) {
      auto folder = query.path();
      if (!folder) {
        return;
      }
      std::wstring name = wide(query.arg("name"));
      if (!clean_name(name)) {
        fail(*query.reply, 400, "bad_name");
        return;
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      std::wstring path = join(*folder, name);
      if (!CreateDirectoryW(raw(path).c_str(), nullptr)) {
        fail(*query.reply, GetLastError());
        return;
      }
      send(*query.reply, {{"path", narrow(path)}});
    }

    void rename(const query_t &query) {
      auto path = query.path();
      if (!path) {
        return;
      }
      std::wstring name = wide(query.arg("name"));
      std::wstring folder = parent_of(*path);
      if (!clean_name(name) || folder.empty()) {
        fail(*query.reply, 400, "bad_name");
        return;
      }
      as_user_t user;
      if (!user) {
        fail(*query.reply, 503, "no_user");
        return;
      }
      std::wstring target = join(folder, name);
      if (!MoveFileExW(raw(*path).c_str(), raw(target).c_str(), 0)) {
        fail(*query.reply, GetLastError());
        return;
      }
      send(*query.reply, {{"path", narrow(target)}});
    }

    void ask_helper(const query_t &query, helper_t &helper, const json &question, std::chrono::milliseconds limit) {
      std::string answer;
      auto end = clock_t::now() + limit;
      auto keep = [end] {
        return clock_t::now() < end;
      };
      bool got = false;
      for (int attempt = 0; attempt < 2 && !got; attempt++) {
        if (!helper.running() && !helper.start()) {
          fail(*query.reply, 503, "no_user");
          return;
        }
        got = helper.send(dump(question)) && helper.receive(answer, keep);
        if (!got) {
          helper.kill();
        }
      }
      json result = got ? json::parse(answer, nullptr, false) : json();
      if (!result.is_object() || !result.value("ok", false)) {
        fail(*query.reply, 404, result.is_object() ? result.value("error", "failed"s) : "failed"s);
        return;
      }
      if (!result.contains("type")) {
        send(*query.reply, result);
        return;
      }
      std::string blob;
      if (!helper.receive(blob, keep)) {
        helper.kill();
        fail(*query.reply, 404, "failed");
        return;
      }
      send(*query.reply, 200, result.value("type", "application/octet-stream"s), blob);
    }

    void thumb(const query_t &query) {
      auto path = query.path();
      if (!path) {
        return;
      }
      static thread_local helper_t helper;
      int size = std::clamp(number<int>(query.arg("size")).value_or(256), 32, 1024);
      ask_helper(query, helper, {{"op", "thumb"}, {"path", narrow(*path)}, {"size", size}}, THUMB_TIME);
    }

    void open(const query_t &query) {
      auto path = query.path();
      if (!path) {
        return;
      }
      helper_t helper;
      ask_helper(query, helper, {{"op", "open"}, {"path", narrow(*path)}}, OPEN_TIME);
    }

    struct job_t {
      std::string id;
      std::mutex mutex;
      std::condition_variable changed;
      bool done = false;
      bool cancel = false;
      std::string error;
      std::uint64_t at = 0;
      std::uint64_t of = 0;
      clock_t::time_point finished;

      json view() const {
        json out {{"id", id}, {"done", done}, {"at", at}, {"of", of}};
        if (!error.empty()) {
          out["error"] = error;
        }
        return out;
      }
    };

    std::mutex jobs_mutex;
    std::map<std::string, std::shared_ptr<job_t>> jobs;

    void finish(job_t &job, std::string error) {
      {
        std::lock_guard lock(job.mutex);
        job.done = true;
        job.error = std::move(error);
        job.finished = clock_t::now();
      }
      job.changed.notify_all();
    }

    void run_job(const std::shared_ptr<job_t> &job, const std::string &question) {
      helper_t helper;
      if (!helper.start()) {
        finish(*job, "no_user");
        return;
      }
      if (!helper.send(question)) {
        finish(*job, "failed");
        return;
      }
      bool told = false;
      std::string answer;
      while (helper.receive(answer, [&] {
        std::lock_guard lock(job->mutex);
        if (job->cancel && !told) {
          told = true;
          helper.send(R"({"op":"cancel"})");
        }
        return true;
      })) {
        json result = json::parse(answer, nullptr, false);
        if (!result.is_object()) {
          break;
        }
        if (result.value("done", false)) {
          std::string error = result.value("ok", false) ? ""s : result.value("error", "failed"s);
          if (error == "failed") {
            log("Files: the shell gave up, code " + std::to_string(result.value("code", 0U)));
          }
          finish(*job, error);
          return;
        }
        std::lock_guard lock(job->mutex);
        job->at = result.value("at", 0ULL);
        job->of = result.value("of", 0ULL);
      }
      finish(*job, "failed");
    }

    void add_job(const query_t &query) {
      json wanted = json::parse(query.request.body, nullptr, false);
      if (!wanted.is_object() || !wanted.contains("paths") || !wanted["paths"].is_array() || !wanted.contains("op") || !wanted["op"].is_string()) {
        fail(*query.reply, 400, "bad_request");
        return;
      }
      std::string op = wanted["op"];
      bool transfer = op == "copy" || op == "move";
      if ((!transfer && op != "trash" && op != "erase") || wanted["paths"].empty() || wanted["paths"].size() > MAX_JOB_PATHS) {
        fail(*query.reply, 400, "bad_request");
        return;
      }
      json paths = json::array();
      for (const auto &entry : wanted["paths"]) {
        auto path = clean_path(entry.is_string() ? entry.get<std::string>() : ""s);
        if (!path || parent_of(*path).empty()) {
          fail(*query.reply, 400, "bad_path");
          return;
        }
        paths.push_back(narrow(*path));
      }
      json question {{"op", op}, {"paths", std::move(paths)}};
      if (transfer) {
        auto target = clean_path(wanted.value("dest", ""s));
        if (!target) {
          fail(*query.reply, 400, "bad_path");
          return;
        }
        std::wstring into = upper(join(*target, L""));
        for (const auto &path : question["paths"]) {
          std::wstring from = upper(wide(path.get<std::string>()));
          if (into.starts_with(from + L"\\")) {
            fail(*query.reply, 400, "inside_itself");
            return;
          }
          if (op == "move" && join(parent_of(from), L"") == into) {
            fail(*query.reply, 400, "same_place");
            return;
          }
        }
        question["dest"] = narrow(*target);
      }
      auto job = std::make_shared<job_t>();
      {
        static std::atomic_uint64_t counter {0};
        std::lock_guard lock(jobs_mutex);
        job->id = std::to_string(GetTickCount64()) + "-" + std::to_string(++counter);
        std::erase_if(jobs, [](const auto &entry) {
          std::lock_guard lock(entry.second->mutex);
          return entry.second->done && clock_t::now() - entry.second->finished > JOB_KEEP;
        });
        jobs[job->id] = job;
      }
      job_workers().post([job, text = dump(question)] {
        run_job(job, text);
      });
      std::unique_lock lock(job->mutex);
      job->changed.wait_for(lock, JOB_WAIT, [&] {
        return job->done;
      });
      send(*query.reply, job->view());
    }

    std::shared_ptr<job_t> find_job(const query_t &query) {
      std::lock_guard lock(jobs_mutex);
      auto found = jobs.find(query.arg("id"));
      if (found == jobs.end()) {
        fail(*query.reply, 404, "not_found");
        return nullptr;
      }
      return found->second;
    }

    void show_job(const query_t &query) {
      if (auto job = find_job(query)) {
        std::lock_guard lock(job->mutex);
        send(*query.reply, job->view());
      }
    }

    void cancel_job(const query_t &query) {
      if (auto job = find_job(query)) {
        std::lock_guard lock(job->mutex);
        job->cancel = true;
        send(*query.reply, job->view());
      }
    }

    enum class need_e {
      read,
      write,
      change,
      open
    };

    struct route_t {
      need_e need;
      void (*run)(const query_t &);
      workers_t &(*pool)();
    };

    const std::map<std::string, route_t> &routes() {
      static const std::map<std::string, route_t> table {
        {"GET places", {need_e::read, places, workers}},
        {"GET list", {need_e::read, list, workers}},
        {"GET search", {need_e::read, search, workers}},
        {"GET get", {need_e::read, get, workers}},
        {"GET thumb", {need_e::read, thumb, thumb_workers}},
        {"GET job", {need_e::read, show_job, workers}},
        {"POST upload", {need_e::write, upload, workers}},
        {"POST upload-cancel", {need_e::write, drop_upload, workers}},
        {"POST folder", {need_e::write, make_folder, workers}},
        {"POST rename", {need_e::change, rename, workers}},
        {"POST job", {need_e::change, add_job, workers}},
        {"POST job-cancel", {need_e::change, cancel_job, workers}},
        {"POST open", {need_e::open, open, workers}}
      };
      return table;
    }

    bool permitted(need_e need, rights_t rights) {
      switch (need) {
        case need_e::read:
          return rights.read;
        case need_e::write:
          return rights.write;
        case need_e::change:
          return rights.read && rights.write;
        case need_e::open:
          return rights.read && rights.open;
      }
      return false;
    }

    std::string shell_error(HRESULT hr) {
      switch (hr) {
        case HRESULT_FROM_WIN32(ERROR_CANCELLED):
        case COPYENGINE_E_USER_CANCELLED:
        case E_ABORT:
          return "cancelled";
        case COPYENGINE_E_ACCESS_DENIED_SRC:
        case COPYENGINE_E_ACCESS_DENIED_DEST:
        case COPYENGINE_E_REQUIRES_ELEVATION:
          return "denied";
        case COPYENGINE_E_SHARING_VIOLATION_SRC:
        case COPYENGINE_E_SHARING_VIOLATION_DEST:
          return "in_use";
        case COPYENGINE_E_DISK_FULL:
        case COPYENGINE_E_DISK_FULL_CLEAN:
          return "disk_full";
        case COPYENGINE_E_DEST_SUBTREE:
        case COPYENGINE_E_DEST_SAME_TREE:
          return "inside_itself";
        case COPYENGINE_E_PATH_NOT_FOUND_SRC:
        case COPYENGINE_E_PATH_NOT_FOUND_DEST:
          return "not_found";
        default:
          return HRESULT_FACILITY(hr) == FACILITY_WIN32 ? failure(HRESULT_CODE(hr)).code : "failed"s;
      }
    }

    class progress_t: public IFileOperationProgressSink, public IOperationsProgressDialog {
    public:
      progress_t(HANDLE output, std::atomic_bool &cancelled, bool recycle):
          output(output),
          cancelled(cancelled),
          recycle(recycle) {
      }

      HRESULT problem = S_OK;
      bool no_bin = false;

      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (IsEqualIID(id, IID_IUnknown) || IsEqualIID(id, IID_IFileOperationProgressSink)) {
          *out = static_cast<IFileOperationProgressSink *>(this);
        } else if (IsEqualIID(id, IID_IOperationsProgressDialog)) {
          *out = static_cast<IOperationsProgressDialog *>(this);
        } else {
          *out = nullptr;
          return E_NOINTERFACE;
        }
        return S_OK;
      }

      ULONG STDMETHODCALLTYPE AddRef() override {
        return 2;
      }

      ULONG STDMETHODCALLTYPE Release() override {
        return 1;
      }

      HRESULT STDMETHODCALLTYPE StartOperations() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem *, LPCWSTR) override {
        return gate();
      }

      HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem *, LPCWSTR, HRESULT hr, IShellItem *) override {
        return note(hr);
      }

      HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) override {
        return gate();
      }

      HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT hr, IShellItem *) override {
        return note(hr);
      }

      HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR) override {
        return gate();
      }

      HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR, HRESULT hr, IShellItem *) override {
        return note(hr);
      }

      HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem *) override {
        if (recycle && !(flags & TSF_DELETE_RECYCLE_IF_POSSIBLE)) {
          no_bin = true;
          return E_ABORT;
        }
        return gate();
      }

      HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem *, HRESULT hr, IShellItem *) override {
        return note(hr);
      }

      HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem *, LPCWSTR) override {
        return gate();
      }

      HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem *, LPCWSTR, LPCWSTR, DWORD, HRESULT hr, IShellItem *) override {
        return note(hr);
      }

      HRESULT STDMETHODCALLTYPE UpdateProgress(UINT total, UINT so_far) override {
        report(so_far, total);
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE ResetTimer() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE PauseTimer() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE ResumeTimer() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE StartProgressDialog(HWND, OPPROGDLGF) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE StopProgressDialog() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE SetOperation(SPACTION) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE SetMode(PDMODE) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE UpdateProgress(ULONGLONG at, ULONGLONG of, ULONGLONG, ULONGLONG, ULONGLONG, ULONGLONG) override {
        report(at, of);
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE UpdateLocations(IShellItem *, IShellItem *, IShellItem *) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE GetMilliseconds(ULONGLONG *elapsed, ULONGLONG *left) override {
        *elapsed = 0;
        *left = 0;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE GetOperationStatus(PDOPSTATUS *status) override {
        *status = cancelled ? PDOPS_CANCELLED : PDOPS_RUNNING;
        return S_OK;
      }

    private:
      HRESULT gate() const {
        return cancelled ? E_ABORT : S_OK;
      }

      HRESULT note(HRESULT hr) {
        if (FAILED(hr) && SUCCEEDED(problem)) {
          problem = hr;
        }
        return S_OK;
      }

      void report(ULONGLONG at, ULONGLONG of) {
        auto now = clock_t::now();
        if (of > 0 && now - reported > 200ms) {
          reported = now;
          write_frame(output, dump({{"done", false}, {"at", at}, {"of", of}}));
        }
      }

      HANDLE output;
      std::atomic_bool &cancelled;
      bool recycle;
      clock_t::time_point reported {};
    };

    json change(const json &question, HANDLE output, std::atomic_bool &cancelled) {
      auto problem = [](const std::string &code, HRESULT hr = S_OK) {
        return json {{"done", true}, {"ok", false}, {"error", code}, {"code", static_cast<unsigned>(hr)}};
      };
      std::string op = question.value("op", ""s);
      com_t<IFileOperation> operation;
      HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_IFileOperation, reinterpret_cast<void **>(operation.out()));
      if (FAILED(hr)) {
        return problem(shell_error(hr), hr);
      }
      DWORD flags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SILENT | FOFX_EARLYFAILURE;
      if (op == "trash") {
        flags |= FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE;
      } else if (op != "erase") {
        flags |= FOF_ALLOWUNDO | FOF_RENAMEONCOLLISION;
      }
      operation->SetOperationFlags(flags);
      progress_t progress(output, cancelled, op == "trash");
      operation->SetProgressDialog(&progress);
      DWORD cookie = 0;
      operation->Advise(&progress, &cookie);
      com_t<IShellItem> target;
      if (question.contains("dest")) {
        hr = SHCreateItemFromParsingName(wide(question["dest"].get<std::string>()).c_str(), nullptr, IID_IShellItem, reinterpret_cast<void **>(target.out()));
        if (FAILED(hr)) {
          return problem(shell_error(hr), hr);
        }
      }
      for (const auto &path : question["paths"]) {
        com_t<IShellItem> item;
        hr = SHCreateItemFromParsingName(wide(path.get<std::string>()).c_str(), nullptr, IID_IShellItem, reinterpret_cast<void **>(item.out()));
        if (SUCCEEDED(hr)) {
          hr = op == "copy" ? operation->CopyItem(item.get(), target.get(), nullptr, nullptr) :
               op == "move" ? operation->MoveItem(item.get(), target.get(), nullptr, nullptr) :
                              operation->DeleteItem(item.get(), nullptr);
        }
        if (FAILED(hr)) {
          return problem(shell_error(hr), hr);
        }
      }
      hr = operation->PerformOperations();
      BOOL aborted = FALSE;
      operation->GetAnyOperationsAborted(&aborted);
      operation->Unadvise(cookie);
      if (progress.no_bin) {
        return problem("no_recycle_bin");
      }
      if (cancelled && (FAILED(hr) || aborted || FAILED(progress.problem))) {
        return problem("cancelled");
      }
      if (FAILED(progress.problem)) {
        return problem(shell_error(progress.problem), progress.problem);
      }
      if (FAILED(hr) || aborted) {
        return problem(FAILED(hr) ? shell_error(hr) : "failed"s, hr);
      }
      return {{"done", true}, {"ok", true}};
    }

    bool encode(HBITMAP bitmap, std::string &out, std::string &type) {
      BITMAP info {};
      if (!GetObjectW(bitmap, sizeof(info), &info) || info.bmWidth <= 0 || info.bmHeight <= 0) {
        return false;
      }
      UINT width = info.bmWidth, height = info.bmHeight;
      std::vector<BYTE> pixels(static_cast<std::size_t>(width) * height * 4);
      BITMAPINFO header {};
      header.bmiHeader.biSize = sizeof(header.bmiHeader);
      header.bmiHeader.biWidth = static_cast<LONG>(width);
      header.bmiHeader.biHeight = -static_cast<LONG>(height);
      header.bmiHeader.biPlanes = 1;
      header.bmiHeader.biBitCount = 32;
      header.bmiHeader.biCompression = BI_RGB;
      HDC screen = GetDC(nullptr);
      int lines = GetDIBits(screen, bitmap, 0, height, pixels.data(), &header, DIB_RGB_COLORS);
      ReleaseDC(nullptr, screen);
      if (lines != static_cast<int>(height)) {
        return false;
      }
      bool clear = false, solid = false;
      for (std::size_t at = 3; at < pixels.size(); at += 4) {
        clear |= pixels[at] < 255;
        solid |= pixels[at] > 0;
      }
      bool alpha = clear && solid;
      com_t<IWICImagingFactory> factory;
      com_t<IWICBitmap> source;
      com_t<IWICFormatConverter> converted;
      com_t<IWICBitmapEncoder> encoder;
      com_t<IWICBitmapFrameEncode> frame;
      com_t<IStream> stream;
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, reinterpret_cast<void **>(factory.out()))) ||
          FAILED(factory->CreateBitmapFromMemory(width, height, alpha ? GUID_WICPixelFormat32bppPBGRA : GUID_WICPixelFormat32bppBGR, width * 4, static_cast<UINT>(pixels.size()), pixels.data(), source.out())) ||
          FAILED(factory->CreateFormatConverter(converted.out())) ||
          FAILED(converted->Initialize(source.get(), alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
          FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.out())) ||
          FAILED(factory->CreateEncoder(alpha ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg, nullptr, encoder.out())) ||
          FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
          FAILED(encoder->CreateNewFrame(frame.out(), nullptr)) ||
          FAILED(frame->Initialize(nullptr)) ||
          FAILED(frame->WriteSource(converted.get(), nullptr)) ||
          FAILED(frame->Commit()) ||
          FAILED(encoder->Commit())) {
        return false;
      }
      HGLOBAL memory = nullptr;
      STATSTG stats {};
      if (FAILED(GetHGlobalFromStream(stream.get(), &memory)) || FAILED(stream->Stat(&stats, STATFLAG_NONAME))) {
        return false;
      }
      auto *bytes = static_cast<const char *>(GlobalLock(memory));
      out.assign(bytes, static_cast<std::size_t>(stats.cbSize.QuadPart));
      GlobalUnlock(memory);
      type = alpha ? "image/png" : "image/jpeg";
      return true;
    }

    void picture(const json &question, HANDLE output) {
      com_t<IShellItemImageFactory> source;
      HBITMAP bitmap = nullptr;
      int size = question.value("size", 256);
      std::string blob, type;
      HRESULT hr = SHCreateItemFromParsingName(wide(question.value("path", ""s)).c_str(), nullptr, IID_IShellItemImageFactory, reinterpret_cast<void **>(source.out()));
      if (SUCCEEDED(hr)) {
        hr = source->GetImage({size, size}, static_cast<SIIGBF>(SIIGBF_RESIZETOFIT | SIIGBF_THUMBNAILONLY), &bitmap);
      }
      bool ok = SUCCEEDED(hr) && bitmap && encode(bitmap, blob, type);
      if (bitmap) {
        DeleteObject(bitmap);
      }
      if (!ok) {
        write_frame(output, R"({"ok":false,"error":"no_thumb"})");
        return;
      }
      write_frame(output, dump({{"ok", true}, {"type", type}}));
      write_frame(output, blob);
    }

    json launch(const json &question) {
      std::wstring path = wide(question.value("path", ""s));
      SHELLEXECUTEINFOW info {};
      info.cbSize = sizeof(info);
      info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
      info.lpFile = path.c_str();
      info.nShow = SW_SHOWNORMAL;
      if (ShellExecuteExW(&info)) {
        return {{"ok", true}};
      }
      DWORD error = GetLastError();
      return {{"ok", false}, {"error", error == ERROR_NO_ASSOCIATION ? "no_program"s : failure(error).code}};
    }
  }

  void set_log(std::function<void(const std::string &)> log) {
    logger = std::move(log);
  }

  void start() {
    stopping = false;
    workers().start(6);
    thumb_workers().start(2);
    job_workers().start(2);
  }

  void stop() {
    stopping = true;
    job_workers().stop();
    thumb_workers().stop();
    workers().stop();
  }

  void handle(request_t request, rights_t rights, std::shared_ptr<reply_t> reply) {
    auto found = routes().find(request.route);
    if (found == routes().end()) {
      fail(*reply, 404, "no_route");
      return;
    }
    const route_t &route = found->second;
    if (!permitted(route.need, rights)) {
      fail(*reply, 401, "no_permission", {{"read", rights.read}, {"write", rights.write}});
      return;
    }
    auto query = std::make_shared<query_t>(std::move(request), rights, std::move(reply));
    route.pool().post([query, run = route.run] {
      try {
        run(*query);
      } catch (const std::exception &e) {
        log("Files: a request failed: "s + e.what());
        query->reply->drop();
      }
    });
  }

  int helper_main() {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
      return 1;
    }
    static std::mutex mutex;
    static std::condition_variable wake;
    static std::deque<std::string> questions;
    static bool closed = false;
    static std::atomic_bool cancelled {false};
    std::thread([input] {
      std::string frame;
      while (read_frame(input, frame)) {
        json question = json::parse(frame, nullptr, false);
        if (question.is_object() && question.value("op", ""s) == "cancel") {
          cancelled = true;
          continue;
        }
        std::lock_guard lock(mutex);
        questions.push_back(frame);
        wake.notify_all();
      }
      cancelled = true;
      {
        std::lock_guard lock(mutex);
        closed = true;
        wake.notify_all();
      }
      std::this_thread::sleep_for(5s);
      ExitProcess(1);
    }).detach();
    while (true) {
      std::string frame;
      {
        std::unique_lock lock(mutex);
        bool ready = wake.wait_for(lock, HELPER_IDLE, [] {
          return closed || !questions.empty();
        });
        if (!ready || closed) {
          ExitProcess(0);
        }
        frame = std::move(questions.front());
        questions.pop_front();
      }
      json question = json::parse(frame, nullptr, false);
      std::string op = question.is_object() ? question.value("op", ""s) : ""s;
      if (op == "thumb") {
        picture(question, output);
      } else if (op == "open") {
        write_frame(output, dump(launch(question)));
      } else if (op == "copy" || op == "move" || op == "trash" || op == "erase") {
        write_frame(output, dump(change(question, output, cancelled)));
      } else {
        write_frame(output, R"({"ok":false,"error":"bad_request"})");
      }
    }
  }
}

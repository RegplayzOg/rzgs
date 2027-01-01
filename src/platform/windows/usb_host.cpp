#include "usb_host.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <regex>
#include <system_error>
#include <utility>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include <initguid.h>

#include <cfgmgr32.h>
#include <iphlpapi.h>
#include <knownfolders.h>
#include <shlobj.h>

using namespace std::literals;

namespace usb {
  namespace {
    namespace fs = std::filesystem;

    constexpr wchar_t ENTRY[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{199505b0-b93d-4521-a8c7-897818e0205a}_is1";
    constexpr wchar_t CHUNKS[] = L"SYSTEM\\CurrentControlSet\\Control\\usbstor";
    constexpr wchar_t CHUNK[] = L"MaximumTransferLength";
    constexpr std::size_t MAX_BUSID = 31;
    constexpr std::size_t MAX_NAME = 120;
    constexpr std::size_t MAX_OUTPUT = 256 << 10;
    constexpr int MAX_PORT = 255;
    constexpr std::array<int, 4> OLDEST {0, 9, 7, 6};
    constexpr GUID CONTROLLER {0xB4030C06, 0xDC5F, 0x4FCC, {0x87, 0xEB, 0xE5, 0x51, 0x5A, 0x09, 0x35, 0xC0}};

    std::wstring setting(const wchar_t *name) {
      std::array<wchar_t, 1024> value {};
      DWORD size = sizeof(value);
      if (RegGetValueW(HKEY_LOCAL_MACHINE, ENTRY, name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, value.data(), &size) != ERROR_SUCCESS) {
        return {};
      }
      return value.data();
    }

    class key_t {
    public:
      key_t() = default;
      key_t(const key_t &) = delete;
      key_t &operator=(const key_t &) = delete;

      ~key_t() {
        if (key) {
          RegCloseKey(key);
        }
      }

      HKEY *to() {
        return &key;
      }

      HKEY get() const {
        return key;
      }

    private:
      HKEY key = nullptr;
    };

    std::wstring chunk_path(const std::string &model) {
      return std::wstring(CHUNKS) + L'\\' + std::wstring(model.begin(), model.end());
    }

    fs::path programs() {
      PWSTR found = nullptr;
      fs::path path;
      if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &found))) {
        path = found;
      }
      CoTaskMemFree(found);
      return path;
    }

    bool inside(const fs::path &file, const fs::path &folder) {
      std::error_code ec;
      auto real = fs::canonical(file, ec);
      if (ec) {
        return false;
      }
      auto root = fs::canonical(folder, ec);
      if (ec) {
        return false;
      }
      auto at = real.begin();
      for (const auto &part : root) {
        if (at == real.end() || CompareStringOrdinal(part.c_str(), -1, at->c_str(), -1, TRUE) != CSTR_EQUAL) {
          return false;
        }
        ++at;
      }
      return at != real.end();
    }

    std::wstring controller() {
      GUID kind = CONTROLLER;
      for (int attempt = 0; attempt < 4; ++attempt) {
        ULONG size = 0;
        if (CM_Get_Device_Interface_List_SizeW(&size, &kind, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || size < 2) {
          return {};
        }
        std::wstring list(size, L'\0');
        auto result = CM_Get_Device_Interface_ListW(&kind, nullptr, list.data(), size, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (result == CR_SUCCESS) {
          return list.c_str();
        }
        if (result != CR_BUFFER_SMALL) {
          return {};
        }
      }
      return {};
    }

    std::optional<DEVINST> controller_node() {
      auto path = controller();
      if (path.empty()) {
        return std::nullopt;
      }
      std::array<wchar_t, MAX_DEVICE_ID_LEN + 1> id {};
      ULONG size = sizeof(id);
      DEVPROPTYPE type = 0;
      if (CM_Get_Device_Interface_PropertyW(path.c_str(), &DEVPKEY_Device_InstanceId, &type, reinterpret_cast<PBYTE>(id.data()), &size, 0) != CR_SUCCESS || type != DEVPROP_TYPE_STRING) {
        return std::nullopt;
      }
      DEVINST node = 0;
      if (CM_Locate_DevNodeW(&node, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        return std::nullopt;
      }
      return node;
    }

    std::vector<DEVINST> children(DEVINST parent) {
      std::vector<DEVINST> found;
      DEVINST node = 0;
      auto result = CM_Get_Child(&node, parent, 0);
      while (result == CR_SUCCESS && found.size() < 1024) {
        found.push_back(node);
        DEVINST next = 0;
        result = CM_Get_Sibling(&next, node, 0);
        node = next;
      }
      return found;
    }

    std::optional<DEVINST> plugged_node(int port) {
      auto root = controller_node();
      if (!root) {
        return std::nullopt;
      }
      for (auto hub : children(*root)) {
        for (auto node : children(hub)) {
          DWORD address = 0;
          ULONG size = sizeof(address);
          DEVPROPTYPE type = 0;
          if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_Address, &type, reinterpret_cast<PBYTE>(&address), &size, 0) == CR_SUCCESS && type == DEVPROP_TYPE_UINT32 && address == static_cast<DWORD>(port)) {
            return node;
          }
        }
      }
      return std::nullopt;
    }

    bool plain(std::string_view word) {
      return !word.empty() && std::ranges::all_of(word, [](unsigned char letter) {
        return (letter >= '0' && letter <= '9') || (letter >= 'a' && letter <= 'z') || letter == '-' || letter == '.';
      });
    }

    template<class T>
    bool number(std::string_view word, T &value) {
      auto [end, ec] = std::from_chars(word.data(), word.data() + word.size(), value);
      return !word.empty() && ec == std::errc {} && end == word.data() + word.size();
    }

    std::string_view trim(std::string_view word) {
      auto from = word.find_first_not_of(" \t\r\n");
      if (from == word.npos) {
        return {};
      }
      return word.substr(from, word.find_last_not_of(" \t\r\n") - from + 1);
    }

    template<class F>
    void each_line(std::string_view text, F use) {
      while (!text.empty()) {
        auto end = text.find('\n');
        if (!use(trim(text.substr(0, end))) || end == text.npos) {
          return;
        }
        text.remove_prefix(end + 1);
      }
    }
  }

  driver_t host_t::driver() {
    driver_t found;
    auto folder = setting(L"InstallLocation");
    bool listed = !folder.empty();
    for (wchar_t letter : setting(L"DisplayVersion")) {
      if ((letter >= L'0' && letter <= L'9') || letter == L'.') {
        found.version.push_back(static_cast<char>(letter));
      }
    }
    auto safe = programs();
    auto tool = listed ? fs::path(folder) / L"usbip.exe" : safe / L"USBip" / L"usbip.exe";
    std::error_code ec;
    if (!fs::is_regular_file(tool, ec)) {
      found.state = listed ? "broken" : "missing";
      return found;
    }
    if (!inside(tool, safe) || (!found.version.empty() && !new_enough(found.version)) || controller().empty()) {
      found.state = "broken";
      return found;
    }
    found.state = "ready";
    found.tool = tool;
    return found;
  }

  std::uint32_t host_t::system_pid() {
    return 4;
  }

  removal_e host_t::eject(int port) {
    auto node = plugged_node(port);
    if (!node) {
      return removal_e::failed;
    }
    std::array<wchar_t, MAX_PATH> name {};
    PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
    auto result = CM_Request_Device_EjectW(*node, &veto, name.data(), name.size(), 0);
    if (veto == PNP_VetoIllegalDeviceRequest) {
      veto = PNP_VetoTypeUnknown;
      result = CM_Query_And_Remove_SubTreeW(*node, &veto, name.data(), name.size(), CM_REMOVE_NO_RESTART);
    }
    if (veto == PNP_VetoAlreadyRemoved || (result == CR_SUCCESS && veto == PNP_VetoTypeUnknown)) {
      return removal_e::done;
    }
    bool unable = veto == PNP_VetoIllegalDeviceRequest || veto == PNP_VetoInsufficientPower || veto == PNP_VetoInsufficientRights;
    if (unable || (veto == PNP_VetoTypeUnknown && result != CR_REMOVE_VETOED)) {
      return removal_e::failed;
    }
    return removal_e::in_use;
  }

  bool host_t::released(int port) {
    auto node = plugged_node(port);
    ULONG status = 0;
    ULONG problem = 0;
    return node && CM_Get_DevNode_Status(&status, &problem, *node, 0) == CR_SUCCESS && (status & DN_HAS_PROBLEM) && problem == CM_PROB_HELD_FOR_EJECT;
  }

  chunk_t host_t::chunk(const std::string &model) {
    chunk_t found;
    key_t key;
    if (!valid_model(model) || RegOpenKeyExW(HKEY_LOCAL_MACHINE, chunk_path(model).c_str(), 0, KEY_QUERY_VALUE, key.to()) != ERROR_SUCCESS) {
      return found;
    }
    found.key = true;
    DWORD type = 0;
    DWORD bytes = 0;
    DWORD size = sizeof(bytes);
    auto result = RegQueryValueExW(key.get(), CHUNK, nullptr, &type, reinterpret_cast<BYTE *>(&bytes), &size);
    found.value = result != ERROR_FILE_NOT_FOUND;
    if (result == ERROR_SUCCESS && type == REG_DWORD) {
      found.bytes = bytes;
    }
    return found;
  }

  bool host_t::set_chunk(const std::string &model, std::uint32_t bytes) {
    key_t key;
    if (!valid_model(model) || RegCreateKeyExW(HKEY_LOCAL_MACHINE, chunk_path(model).c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, key.to(), nullptr) != ERROR_SUCCESS) {
      return false;
    }
    DWORD value = bytes;
    return RegSetValueExW(key.get(), CHUNK, 0, REG_DWORD, reinterpret_cast<const BYTE *>(&value), sizeof(value)) == ERROR_SUCCESS;
  }

  bool host_t::clear_chunk(const std::string &model, bool made) {
    if (!valid_model(model)) {
      return false;
    }
    {
      key_t key;
      auto result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, chunk_path(model).c_str(), 0, KEY_QUERY_VALUE | KEY_SET_VALUE, key.to());
      if (result != ERROR_SUCCESS) {
        return result == ERROR_FILE_NOT_FOUND;
      }
      result = RegDeleteValueW(key.get(), CHUNK);
      if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND) {
        return false;
      }
      DWORD keys = 0;
      DWORD values = 0;
      if (!made || RegQueryInfoKeyW(key.get(), nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS || keys || values) {
        return true;
      }
    }
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, chunk_path(model).c_str(), 0, 0);
    return true;
  }

  tool_t::~tool_t() {
    kill();
    close();
  }

  void tool_t::close() {
    if (process) {
      CloseHandle(std::exchange(process, nullptr));
    }
    if (reader) {
      CloseHandle(std::exchange(reader, nullptr));
    }
  }

  bool tool_t::start(const fs::path &exe, const std::vector<std::string> &args) {
    if (process || !exe.is_absolute() || exe.native().find(L'"') != std::wstring::npos || !std::ranges::all_of(args, plain)) {
      return false;
    }
    std::wstring command = L"\"" + exe.native() + L"\"";
    for (const auto &arg : args) {
      command += L' ';
      command.append(arg.begin(), arg.end());
    }
    SECURITY_ATTRIBUTES shared {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE from = nullptr;
    HANDLE to = nullptr;
    if (!CreatePipe(&from, &to, &shared, 64 << 10)) {
      return false;
    }
    SetHandleInformation(from, HANDLE_FLAG_INHERIT, 0);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> space(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(space.data());
    PROCESS_INFORMATION made {};
    bool ok = false;
    if (InitializeProcThreadAttributeList(list, 1, 0, &size)) {
      if (UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &to, sizeof(to), nullptr, nullptr)) {
        STARTUPINFOEXW info {};
        info.StartupInfo.cb = sizeof(info);
        info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        info.StartupInfo.hStdOutput = to;
        info.StartupInfo.hStdError = to;
        info.lpAttributeList = list;
        ok = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, exe.parent_path().c_str(), &info.StartupInfo, &made);
      }
      DeleteProcThreadAttributeList(list);
    }
    CloseHandle(to);
    if (!ok) {
      CloseHandle(from);
      return false;
    }
    CloseHandle(made.hThread);
    process = made.hProcess;
    reader = from;
    return true;
  }

  void tool_t::drain() {
    DWORD ready = 0;
    while (PeekNamedPipe(reader, nullptr, 0, nullptr, &ready, nullptr) && ready > 0) {
      std::array<char, 4096> part;
      DWORD got = 0;
      if (!ReadFile(reader, part.data(), std::min<DWORD>(ready, part.size()), &got, nullptr) || got == 0) {
        return;
      }
      text.append(part.data(), std::min<std::size_t>(got, MAX_OUTPUT - text.size()));
    }
  }

  tool_t::wait_e tool_t::wait(std::chrono::milliseconds limit, void *cancel) {
    auto end = std::chrono::steady_clock::now() + limit;
    std::array<HANDLE, 2> both {process, cancel};
    while (true) {
      auto left = std::chrono::ceil<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
      auto pause = static_cast<DWORD>(std::clamp<long long>(left.count(), 0, 50));
      auto woken = WaitForMultipleObjects(cancel ? 2 : 1, both.data(), FALSE, pause);
      drain();
      if (woken == WAIT_OBJECT_0) {
        DWORD code = ~0U;
        GetExitCodeProcess(process, &code);
        exit_code = code;
        drain();
        return wait_e::exited;
      }
      if (woken == WAIT_OBJECT_0 + 1) {
        return wait_e::cancelled;
      }
      if (woken == WAIT_FAILED || left.count() <= 0) {
        return wait_e::timed_out;
      }
    }
  }

  void tool_t::kill() {
    if (process && WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
      TerminateProcess(process, 1);
      WaitForSingleObject(process, 1000);
    }
  }

  bool valid_busid(std::string_view busid) {
    static const std::regex shape("[0-9]+-[0-9]+(\\.[0-9]+)*");
    return busid.size() <= MAX_BUSID && std::regex_match(busid.begin(), busid.end(), shape);
  }

  bool valid_model(std::string_view model) {
    return model.size() == 8 && std::ranges::all_of(model, [](unsigned char letter) {
             return (letter >= '0' && letter <= '9') || (letter >= 'A' && letter <= 'F');
           });
  }

  std::optional<std::string> clean_name(std::string_view name) {
    if (name.empty()) {
      return ""s;
    }
    if (name.size() > 4096) {
      return std::nullopt;
    }
    std::wstring wide(name.size(), L'\0');
    auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), wide.data(), static_cast<int>(wide.size()));
    if (length <= 0) {
      return std::nullopt;
    }
    wide.resize(length);
    std::erase_if(wide, [](wchar_t letter) {
      return letter < 0x20 || (letter >= 0x7F && letter <= 0x9F);
    });
    if (wide.empty()) {
      return ""s;
    }
    std::string clean(wide.size() * 3, '\0');
    clean.resize(WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), clean.data(), static_cast<int>(clean.size()), nullptr, nullptr));
    if (clean.size() > MAX_NAME) {
      auto end = MAX_NAME;
      while (end > 0 && (static_cast<unsigned char>(clean[end]) & 0xC0) == 0x80) {
        --end;
      }
      clean.resize(end);
    }
    return clean;
  }

  bool new_enough(std::string_view version) {
    for (int oldest : OLDEST) {
      auto dot = version.find('.');
      int part = 0;
      if (!version.empty() && !number(version.substr(0, dot), part)) {
        return false;
      }
      if (part != oldest) {
        return part > oldest;
      }
      version.remove_prefix(dot == version.npos ? version.size() : dot + 1);
    }
    return true;
  }

  int attached_port(std::string_view output) {
    int port = 0;
    each_line(output, [&port](std::string_view line) {
      int value = 0;
      if (number(line, value) && value > 0 && value <= MAX_PORT) {
        port = value;
      }
      return port == 0;
    });
    return port;
  }

  int listed_port(std::string_view output, std::uint16_t tcp, std::string_view busid) {
    auto wanted = "-> usbip://127.0.0.1:" + std::to_string(tcp) + "/" + std::string(busid);
    int current = 0;
    int found = 0;
    each_line(output, [&](std::string_view line) {
      if (line.starts_with("Port ")) {
        line.remove_prefix(5);
        int value = 0;
        current = number(trim(line.substr(0, line.find(':'))), value) && value > 0 && value <= MAX_PORT ? value : 0;
      } else if (current && line == wanted) {
        found = current;
      }
      return found == 0;
    });
    return found;
  }

  std::string first_line(std::string_view output) {
    std::string line;
    each_line(output, [&line](std::string_view text) {
      bool code = false;
      for (char letter : text) {
        if (letter == '\x1b') {
          code = true;
        } else if (code) {
          code = !((letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z'));
        } else if (letter >= 0x20 && letter < 0x7F && line.size() < 200) {
          line.push_back(letter);
        }
      }
      return line.empty();
    });
    return line;
  }

  std::uint32_t peer_pid(std::uintptr_t socket) {
    sockaddr_in mine {};
    sockaddr_in theirs {};
    int size = sizeof(mine);
    if (getsockname(socket, reinterpret_cast<sockaddr *>(&mine), &size) != 0 || mine.sin_family != AF_INET) {
      return 0;
    }
    size = sizeof(theirs);
    if (getpeername(socket, reinterpret_cast<sockaddr *>(&theirs), &size) != 0) {
      return 0;
    }
    std::vector<char> space;
    ULONG needed = 32 << 10;
    DWORD result = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 6 && result == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
      needed += 4096;
      space.resize(needed);
      result = GetExtendedTcpTable(space.data(), &needed, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (result != NO_ERROR) {
      return 0;
    }
    auto table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(space.data());
    for (DWORD index = 0; index < table->dwNumEntries; ++index) {
      const auto &row = table->table[index];
      if (row.dwLocalAddr == theirs.sin_addr.s_addr && row.dwRemoteAddr == mine.sin_addr.s_addr && static_cast<u_short>(row.dwLocalPort) == theirs.sin_port && static_cast<u_short>(row.dwRemotePort) == mine.sin_port) {
        return row.dwOwningPid;
      }
    }
    return 0;
  }
}

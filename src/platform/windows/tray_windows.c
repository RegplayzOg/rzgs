/**
 * @file src/platform/windows/tray_windows.c
 * @brief System tray implementation for Windows.
 */
// standard includes
#include <windows.h>
// clang-format off
// build fails if shellapi.h is included before windows.h
#include <shellapi.h>
// clang-format on
#include <dwmapi.h>
#include <math.h>
#include <oleacc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windowsx.h>

// lib includes
#include <tray/src/tray.h>

#define WM_TRAY_CALLBACK_MESSAGE (WM_USER + 1)  ///< Tray callback message.
#define WM_TRAY_WAKE_MESSAGE (WM_APP + 1)
#define WC_TRAY_CLASS_NAME L"TRAY"  ///< Tray window class name.
#define ID_TRAY_FIRST 1000  ///< First tray identifier.

#define COLOR_BACK RGB(0x16, 0x16, 0x16)
#define COLOR_HOVER RGB(0x26, 0x26, 0x26)
#define COLOR_LINE RGB(0x26, 0x26, 0x26)
#define COLOR_EDGE RGB(0x33, 0x33, 0x33)
#define COLOR_WORDS RGB(0xF2, 0xF2, 0xF2)
#define COLOR_DIM RGB(0xA6, 0xA6, 0xA6)

/**
 * @brief Icon information.
 */
struct icon_info {
  const char *path;  ///< Path to the icon
  HICON icon;  ///< Regular icon
  HICON large_icon;  ///< Large icon
  HICON notification_icon;  ///< Notification icon
};

/**
 * @brief Icon type.
 */
enum IconType {
  REGULAR = 1,  ///< Regular icon
  LARGE,  ///< Large icon
  NOTIFICATION  ///< Notification icon
};

struct menu_row {
  MSAAMENUINFO spoken;
  struct tray_menu source;
  wchar_t *words;
  wchar_t *label;
  BOOL line;
  BOOL main;
};

struct menu_look {
  UINT dpi;
  HFONT plain;
  HFONT strong;
  HBRUSH back;
  WNDPROC menu_proc;
};

static NOTIFYICONDATAW nid;
static _Atomic(HWND) tray_window;
static struct tray_menu *tray_items = NULL;
static struct menu_look look;
static BOOL menu_open = FALSE;
static ULONGLONG last_opened = 0;
static void (*notification_cb)() = 0;
static void (*wake_cb)(void) = 0;
static UINT wm_taskbarcreated;

static struct icon_info *icon_infos;
static int icon_info_count;

static wchar_t *_to_wide(const char *utf8) {
  int length = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
  wchar_t *wide = calloc(length + 1, sizeof(wchar_t));
  if (wide != NULL) {
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, length);
  }
  return wide;
}

static void _copy_wide(wchar_t *target, int size, const char *utf8) {
  wchar_t *wide = _to_wide(utf8);
  lstrcpynW(target, wide != NULL ? wide : L"", size);
  free(wide);
}

static wchar_t *_escape_label(const wchar_t *words) {
  wchar_t *label = calloc(wcslen(words) * 2 + 1, sizeof(wchar_t));
  if (label != NULL) {
    for (wchar_t *end = label; *words != 0; ++words) {
      if (*words == L'&') {
        *end++ = L'&';
      }
      *end++ = *words;
    }
  }
  return label;
}

static int _scaled(int size) {
  return MulDiv(size, look.dpi, 96);
}

static UINT _dpi_at(POINT at) {
  static HRESULT(WINAPI * get_dpi)(HMONITOR, int, UINT *, UINT *) = NULL;
  if (get_dpi == NULL) {
    HMODULE shcore = LoadLibraryExW(L"shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    get_dpi = shcore != NULL ? (void *) GetProcAddress(shcore, "GetDpiForMonitor") : NULL;
  }

  UINT across = 96;
  UINT down = 96;
  if (get_dpi == NULL || FAILED(get_dpi(MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST), 0, &across, &down))) {
    return 96;
  }
  return across;
}

static BOOL _high_contrast(void) {
  HIGHCONTRASTW contrast = {.cbSize = sizeof(contrast)};
  return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
}

static void _set_dark_menus(BOOL dark) {
  static int(WINAPI * set_mode)(int) = NULL;
  static void(WINAPI * flush_menus)(void) = NULL;
  static BOOL loaded = FALSE;
  if (!loaded) {
    loaded = TRUE;
    OSVERSIONINFOW version = {.dwOSVersionInfoSize = sizeof(version)};
    LONG(WINAPI * get_version)(OSVERSIONINFOW *) = (void *) GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    HMODULE theme = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (theme != NULL && get_version != NULL && get_version(&version) == 0 && version.dwBuildNumber >= 18362) {
      set_mode = (void *) GetProcAddress(theme, MAKEINTRESOURCEA(135));
      flush_menus = (void *) GetProcAddress(theme, MAKEINTRESOURCEA(136));
    }
  }
  if (set_mode != NULL && flush_menus != NULL) {
    set_mode(dark ? 2 : 0);
    flush_menus();
  }
}

static int CALLBACK _font_found(const LOGFONTW *font, const TEXTMETRICW *metric, DWORD type, LPARAM found) {
  *(BOOL *) found = TRUE;
  return 0;
}

static HFONT _menu_font(HDC dc, BOOL strong) {
  static const wchar_t *faces[2][2] = {
    {L"Segoe UI Variable Text", L"Segoe UI"},
    {L"Segoe UI Variable Text Semibold", L"Segoe UI Semibold"},
  };
  LOGFONTW font = {
    .lfHeight = -_scaled(14),
    .lfWeight = strong ? FW_SEMIBOLD : FW_NORMAL,
    .lfCharSet = DEFAULT_CHARSET,
    .lfQuality = CLEARTYPE_QUALITY,
  };
  BOOL found = FALSE;
  lstrcpynW(font.lfFaceName, faces[strong][0], LF_FACESIZE);
  EnumFontFamiliesExW(dc, &font, _font_found, (LPARAM) &found, 0);
  if (!found) {
    lstrcpynW(font.lfFaceName, faces[strong][1], LF_FACESIZE);
  }
  return CreateFontIndirectW(&font);
}

static void _measure_row(MEASUREITEMSTRUCT *measure) {
  const struct menu_row *row = (const struct menu_row *) measure->itemData;
  if (row->line) {
    measure->itemHeight = _scaled(9);
    measure->itemWidth = 0;
    return;
  }

  HDC dc = GetDC(NULL);
  HGDIOBJ before = SelectObject(dc, row->main ? look.strong : look.plain);
  RECT size = {0};
  DrawTextW(dc, row->words, -1, &size, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(dc, before);
  ReleaseDC(NULL, dc);

  int width = size.right + _scaled(14) * 2;
  measure->itemWidth = max(_scaled(220), min(_scaled(360), width));
  measure->itemHeight = _scaled(34);
}

static void _fill_round(HDC dc, const RECT *area, int radius, COLORREF fill, COLORREF back) {
  HBRUSH brush = CreateSolidBrush(fill);
  FillRect(dc, area, brush);
  DeleteObject(brush);

  for (int y = 0; y < radius; ++y) {
    for (int x = 0; x < radius; ++x) {
      double cover = radius + 0.5 - hypot(radius - x - 0.5, radius - y - 0.5);
      if (cover >= 1) {
        continue;
      }
      cover = max(cover, 0);
      COLORREF mixed = RGB(
        GetRValue(back) + (GetRValue(fill) - GetRValue(back)) * cover,
        GetGValue(back) + (GetGValue(fill) - GetGValue(back)) * cover,
        GetBValue(back) + (GetBValue(fill) - GetBValue(back)) * cover
      );
      SetPixelV(dc, area->left + x, area->top + y, mixed);
      SetPixelV(dc, area->right - 1 - x, area->top + y, mixed);
      SetPixelV(dc, area->left + x, area->bottom - 1 - y, mixed);
      SetPixelV(dc, area->right - 1 - x, area->bottom - 1 - y, mixed);
    }
  }
}

static void _draw_edge(HWND window, HDC dc) {
  RECT outer;
  RECT inner;
  GetWindowRect(window, &outer);
  GetClientRect(window, &inner);
  MapWindowPoints(window, NULL, (POINT *) &inner, 2);
  OffsetRect(&inner, -outer.left, -outer.top);
  OffsetRect(&outer, -outer.left, -outer.top);

  int saved = SaveDC(dc);
  ExcludeClipRect(dc, inner.left, inner.top, inner.right, inner.bottom);
  HBRUSH edge = CreateSolidBrush(COLOR_EDGE);
  FillRect(dc, &outer, edge);
  DeleteObject(edge);
  InflateRect(&outer, -1, -1);
  FillRect(dc, &outer, look.back);
  RestoreDC(dc, saved);
}

static LRESULT CALLBACK _menu_wnd_proc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
  LRESULT result = CallWindowProcW(look.menu_proc, window, msg, wparam, lparam);
  switch (msg) {
    case WM_CREATE:
      {
        BOOL dark = TRUE;
        int corners = 2;
        COLORREF edge = COLOR_EDGE;
        DwmSetWindowAttribute(window, 20, &dark, sizeof(dark));
        DwmSetWindowAttribute(window, 33, &corners, sizeof(corners));
        DwmSetWindowAttribute(window, 34, &edge, sizeof(edge));
        break;
      }
    case WM_NCPAINT:
      {
        HDC dc = GetWindowDC(window);
        _draw_edge(window, dc);
        ReleaseDC(window, dc);
        break;
      }
    case WM_PRINT:
      if (lparam & PRF_NONCLIENT) {
        _draw_edge(window, (HDC) wparam);
      }
      break;
    case WM_NCDESTROY:
      SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR) look.menu_proc);
      break;
  }
  return result;
}

static LRESULT CALLBACK _window_made(int code, WPARAM wparam, LPARAM lparam) {
  if (code == HCBT_CREATEWND) {
    HWND window = (HWND) wparam;
    wchar_t name[16];
    if (GetClassNameW(window, name, ARRAYSIZE(name)) && wcscmp(name, L"#32768") == 0) {
      look.menu_proc = (WNDPROC) SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR) _menu_wnd_proc);
    }
  }
  return CallNextHookEx(NULL, code, wparam, lparam);
}

static void _draw_row(const DRAWITEMSTRUCT *draw) {
  const struct menu_row *row = (const struct menu_row *) draw->itemData;
  int width = draw->rcItem.right - draw->rcItem.left;
  int height = draw->rcItem.bottom - draw->rcItem.top;
  RECT all = {0, 0, width, height};

  HDC dc = CreateCompatibleDC(draw->hDC);
  HBITMAP bitmap = CreateCompatibleBitmap(draw->hDC, width, height);
  HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
  FillRect(dc, &all, look.back);

  if (row->line) {
    int thick = max(1, _scaled(1));
    int top = (height - thick) / 2;
    RECT line = {_scaled(14), top, width - _scaled(14), top + thick};
    HBRUSH brush = CreateSolidBrush(COLOR_LINE);
    FillRect(dc, &line, brush);
    DeleteObject(brush);
  } else {
    if ((draw->itemState & ODS_SELECTED) && !row->source.disabled) {
      RECT hover = {_scaled(1), _scaled(1), width - _scaled(1), height - _scaled(1)};
      _fill_round(dc, &hover, _scaled(6), COLOR_HOVER, COLOR_BACK);
    }

    RECT words = {_scaled(14), 0, width - _scaled(14), height};
    HGDIOBJ old_font = SelectObject(dc, row->main ? look.strong : look.plain);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, row->source.disabled ? COLOR_DIM : COLOR_WORDS);
    DrawTextW(dc, row->words, -1, &words, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
  }

  BitBlt(draw->hDC, draw->rcItem.left, draw->rcItem.top, width, height, dc, 0, 0, SRCCOPY);
  SelectObject(dc, old_bitmap);
  DeleteObject(bitmap);
  DeleteDC(dc);
}

static void _show_menu(POINT at) {
  if (menu_open || tray_items == NULL) {
    return;
  }

  int count = 0;
  while (tray_items[count].text != NULL) {
    ++count;
  }
  struct menu_row *rows = calloc(count + 1, sizeof(struct menu_row));
  HMENU menu = CreatePopupMenu();
  if (rows == NULL || menu == NULL) {
    free(rows);
    DestroyMenu(menu);
    return;
  }

  HWND window = tray_window;
  BOOL styled = !_high_contrast();
  HDC dc = GetDC(NULL);
  look.dpi = _dpi_at(at);
  look.plain = _menu_font(dc, FALSE);
  look.strong = _menu_font(dc, TRUE);
  look.back = CreateSolidBrush(COLOR_BACK);
  ReleaseDC(NULL, dc);
  _set_dark_menus(styled);

  for (int i = 0; i < count; ++i) {
    struct menu_row *row = &rows[i];
    row->source = tray_items[i];
    row->line = strcmp(row->source.text, "-") == 0;
    row->main = i == 0;
    row->words = _to_wide(row->line ? "" : row->source.text);
    row->label = row->words != NULL ? _escape_label(row->words) : NULL;
    row->source.text = NULL;
    row->spoken.dwMSAASignature = MSAA_MENU_SIG;
    row->spoken.pszWText = row->label;
    row->spoken.cchWText = row->label != NULL ? wcslen(row->label) : 0;

    MENUITEMINFOW item = {
      .cbSize = sizeof(item),
      .fMask = MIIM_ID | MIIM_FTYPE | MIIM_STATE | MIIM_DATA | (row->line ? 0 : MIIM_STRING),
      .fType = (row->line ? MFT_SEPARATOR : MFT_STRING) | (styled ? MFT_OWNERDRAW : 0),
      .fState = (row->source.disabled ? MFS_DISABLED : MFS_ENABLED) | (row->main ? MFS_DEFAULT : 0),
      .wID = ID_TRAY_FIRST + i,
      .dwItemData = (ULONG_PTR) row,
      .dwTypeData = row->label,
    };
    InsertMenuItemW(menu, i, TRUE, &item);
  }

  if (styled) {
    MENUINFO info = {
      .cbSize = sizeof(info),
      .fMask = MIM_BACKGROUND | MIM_STYLE,
      .dwStyle = MNS_NOCHECK,
      .hbrBack = look.back,
    };
    SetMenuInfo(menu, &info);
  }

  menu_open = TRUE;
  HHOOK hook = styled ? SetWindowsHookExW(WH_CBT, _window_made, NULL, GetCurrentThreadId()) : NULL;
  SetForegroundWindow(window);
  UINT side = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
  int picked = TrackPopupMenuEx(menu, side | TPM_RIGHTBUTTON | TPM_RETURNCMD, at.x, at.y, window, NULL) - ID_TRAY_FIRST;
  PostMessageW(window, WM_NULL, 0, 0);
  if (hook != NULL) {
    UnhookWindowsHookEx(hook);
  }
  menu_open = FALSE;

  struct tray_menu chosen = {0};
  if (picked >= 0 && picked < count) {
    chosen = rows[picked].source;
  }

  DestroyMenu(menu);
  for (int i = 0; i < count; ++i) {
    free(rows[i].words);
    free(rows[i].label);
  }
  free(rows);
  DeleteObject(look.plain);
  DeleteObject(look.strong);
  DeleteObject(look.back);

  if (chosen.cb != NULL) {
    chosen.cb(&chosen);
  }
}

static void _open_main(void) {
  ULONGLONG now = GetTickCount64();
  if (tray_items == NULL || tray_items[0].cb == NULL || now - last_opened < GetDoubleClickTime()) {
    return;
  }
  last_opened = now;
  struct tray_menu chosen = tray_items[0];
  chosen.cb(&chosen);
}

static void _add_icon(void) {
  nid.uFlags &= ~NIF_INFO;
  Shell_NotifyIconW(NIM_ADD, &nid);
  nid.uVersion = NOTIFYICON_VERSION_4;
  Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

static LRESULT CALLBACK _tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_CLOSE:
      PostQuitMessage(0);
      return 0;
    case WM_TRAY_WAKE_MESSAGE:
      if (wake_cb != NULL) {
        wake_cb();
      }
      return 0;
    case WM_TRAY_CALLBACK_MESSAGE:
      switch (LOWORD(lparam)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
          _open_main();
          break;
        case WM_CONTEXTMENU:
          _show_menu((POINT) {GET_X_LPARAM(wparam), GET_Y_LPARAM(wparam)});
          break;
        case NIN_BALLOONUSERCLICK:
          if (notification_cb != NULL) {
            notification_cb();
          }
          break;
      }
      return 0;
    case WM_MEASUREITEM:
      _measure_row((MEASUREITEMSTRUCT *) lparam);
      return TRUE;
    case WM_DRAWITEM:
      _draw_row((const DRAWITEMSTRUCT *) lparam);
      return TRUE;
  }

  if (msg == wm_taskbarcreated) {
    _add_icon();
    return 0;
  }

  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

/**
 * @brief Create icon information.
 * @param path Path to the icon.
 * @return Icon information.
 */
static struct icon_info _create_icon_info(const char *path) {
  struct icon_info info = {0};
  info.path = strdup(path);

  wchar_t *wide = _to_wide(path);
  if (wide == NULL) {
    return info;
  }

  // These must be separate invocations otherwise Windows may opt to only return large or small icons.
  // MSDN does not explicitly state this anywhere, but it has been observed on some machines.
  ExtractIconExW(wide, 0, &info.large_icon, NULL, 1);
  ExtractIconExW(wide, 0, NULL, &info.icon, 1);

  info.notification_icon = LoadImageW(NULL, wide, IMAGE_ICON, GetSystemMetrics(SM_CXICON) * 2, GetSystemMetrics(SM_CYICON) * 2, LR_LOADFROMFILE);
  free(wide);
  return info;
}

/**
 * @brief Initialize icon cache.
 * @param paths Paths to the icons.
 * @param count Number of paths.
 */
static void _init_icon_cache(const char **paths, int count) {
  icon_info_count = count;
  icon_infos = malloc(sizeof(struct icon_info) * icon_info_count);

  for (int i = 0; i < count; ++i) {
    icon_infos[i] = _create_icon_info(paths[i]);
  }
}

/**
 * @brief Destroy icon cache.
 */
static void _destroy_icon_cache() {
  for (int i = 0; i < icon_info_count; ++i) {
    DestroyIcon(icon_infos[i].icon);
    DestroyIcon(icon_infos[i].large_icon);
    DestroyIcon(icon_infos[i].notification_icon);
    free((void *) icon_infos[i].path);
  }

  free(icon_infos);
  icon_infos = NULL;
  icon_info_count = 0;
}

/**
 * @brief Fetch cached icon.
 * @param icon_record Icon record.
 * @param icon_type Icon type.
 * @return Icon.
 */
static HICON _fetch_cached_icon(struct icon_info *icon_record, enum IconType icon_type) {
  switch (icon_type) {
    case REGULAR:
      return icon_record->icon;
    case LARGE:
      return icon_record->large_icon;
    case NOTIFICATION:
      return icon_record->notification_icon;
  }
  return NULL;
}

/**
 * @brief Fetch icon.
 * @param path Path to the icon.
 * @param icon_type Icon type.
 * @return Icon.
 */
static HICON _fetch_icon(const char *path, enum IconType icon_type) {
  // Find a cached icon by path
  for (int i = 0; i < icon_info_count; ++i) {
    if (strcmp(icon_infos[i].path, path) == 0) {
      return _fetch_cached_icon(&icon_infos[i], icon_type);
    }
  }

  // Expand cache, fetch, and retry
  icon_info_count += 1;
  icon_infos = realloc(icon_infos, sizeof(struct icon_info) * icon_info_count);
  icon_infos[icon_info_count - 1] = _create_icon_info(path);

  return _fetch_cached_icon(&icon_infos[icon_info_count - 1], icon_type);
}

int tray_init(struct tray *tray) {
  SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  wm_taskbarcreated = RegisterWindowMessageW(L"TaskbarCreated");

  WNDCLASSEXW wc = {
    .cbSize = sizeof(wc),
    .lpfnWndProc = _tray_wnd_proc,
    .hInstance = GetModuleHandleW(NULL),
    .lpszClassName = WC_TRAY_CLASS_NAME,
  };
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    return -1;
  }

  HWND window = CreateWindowExW(0, WC_TRAY_CLASS_NAME, NULL, 0, 0, 0, 0, 0, 0, 0, wc.hInstance, 0);
  if (window == NULL) {
    UnregisterClassW(WC_TRAY_CLASS_NAME, wc.hInstance);
    return -1;
  }
  ChangeWindowMessageFilterEx(window, wm_taskbarcreated, MSGFLT_ALLOW, NULL);
  tray_window = window;

  _init_icon_cache(tray->allIconPaths, tray->iconPathCount);

  memset(&nid, 0, sizeof(nid));
  nid.cbSize = sizeof(nid);
  nid.hWnd = window;
  nid.uID = 0;
  nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_SHOWTIP;
  nid.uCallbackMessage = WM_TRAY_CALLBACK_MESSAGE;
  nid.hIcon = _fetch_icon(tray->icon, REGULAR);
  _add_icon();

  tray_update(tray);
  return 0;
}

int tray_loop(int blocking) {
  MSG msg;
  if (blocking) {
    if (GetMessageW(&msg, NULL, 0, 0) <= 0) {
      return -1;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
    return 0;
  }

  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    if (msg.message == WM_QUIT) {
      return -1;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}

void tray_update(struct tray *tray) {
  tray_items = tray->menu;

  HICON icon = _fetch_icon(tray->icon, REGULAR);
  if (icon != NULL) {
    nid.hIcon = icon;
  }
  if (tray->tooltip != 0 && strlen(tray->tooltip) > 0) {
    _copy_wide(nid.szTip, ARRAYSIZE(nid.szTip), tray->tooltip);
    nid.uFlags |= NIF_TIP;
  }
  nid.uFlags &= ~NIF_INFO;

  QUERY_USER_NOTIFICATION_STATE notification_state;
  int has_notification = tray->notification_title != 0 && strlen(tray->notification_title) > 0 && tray->notification_text != 0 && strlen(tray->notification_text) > 0;
  if (has_notification && SHQueryUserNotificationState(&notification_state) == S_OK && notification_state == QUNS_ACCEPTS_NOTIFICATIONS) {
    nid.uFlags |= NIF_INFO;
    nid.szInfoTitle[0] = 0;
    nid.szInfo[0] = 0;
    Shell_NotifyIconW(NIM_MODIFY, &nid);

    HICON large_icon = tray->notification_icon != 0 ? _fetch_icon(tray->notification_icon, NOTIFICATION) : _fetch_icon(tray->icon, LARGE);
    if (large_icon != NULL) {
      nid.hBalloonIcon = large_icon;
      nid.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
    }
    _copy_wide(nid.szInfoTitle, ARRAYSIZE(nid.szInfoTitle), tray->notification_title);
    _copy_wide(nid.szInfo, ARRAYSIZE(nid.szInfo), tray->notification_text);
    notification_cb = tray->notification_cb;
  }

  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void tray_exit(void) {
  HWND window = tray_window;
  tray_window = NULL;
  tray_items = NULL;
  notification_cb = NULL;

  Shell_NotifyIconW(NIM_DELETE, &nid);
  DestroyWindow(window);
  UnregisterClassW(WC_TRAY_CLASS_NAME, GetModuleHandleW(NULL));
  _destroy_icon_cache();
}

void tray_windows_on_wake(void (*cb)(void)) {
  wake_cb = cb;
}

int tray_windows_wake(void) {
  HWND window = tray_window;
  return window != NULL && PostMessageW(window, WM_TRAY_WAKE_MESSAGE, 0, 0);
}

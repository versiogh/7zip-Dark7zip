// Panel.cpp

#include "StdAfx.h"

#include <windowsx.h>
#include <shellapi.h>
#include <cstdlib>
#include <cwchar>
#include <string>

#include "../../../Common/IntToString.h"
#include "../../../Common/StringConvert.h"

#include "../../../Windows/ErrorMsg.h"
#include "../../../Windows/FileName.h"
#include "../../../Windows/PropVariant.h"
#include "../../../Windows/Thread.h"

#include "../../PropID.h"

#include "resource.h"
#include "../GUI/ExtractRes.h"

#include "../Common/ArchiveName.h"
#include "../Common/CompressCall.h"
#include "../Common/ZipRegistry.h"

#include "../Agent/IFolderArchive.h"

#include "App.h"
#include "CopyDialog.h"
#include "ExtractCallback.h"
#include "FSFolder.h"
#include "FormatUtils.h"
#include "LangUtils.h"
#include "Panel.h"
#include "RootFolder.h"

#include "PropertyNameRes.h"

#include "../../../../DarkMode/lib/include/Darkmodelib.h"

using namespace NWindows;
using namespace NControl;

#ifndef _UNICODE
extern bool g_IsNT;
#endif

static const UINT_PTR kTimerID = 1;
static const UINT kTimerElapse = 1000;
static const UINT kTwoPanelsButtonOffset = 4;
static const UINT kZoomOutButtonOffset = 5;
static const UINT kZoomInButtonOffset = 6;
static const int kTwoPanelsButtonWidth = 27;
static const int kTwoPanelsButtonGap = 22;
static const int kZoomButtonWidth = 27;
static const int kZoomButtonGap = 2;
static const int kZoomLevelWidth = 22;
static const UInt32 kListZoomLevels[] = { 50, 67, 75, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300, 400 };
static const wchar_t * const kListZoomLevelLabels[] = {
    L"1", L"2", L"3", L"4", L"5", L"6", L"7",
    L"8", L"9", L"10", L"11", L"12", L"13", L"14"
};

static const wchar_t *GetListZoomLevelLabel(UInt32 zoom)
{
  for (unsigned i = 0; i < Z7_ARRAY_SIZE(kListZoomLevels); ++i)
    if (kListZoomLevels[i] == zoom)
      return kListZoomLevelLabels[i];
  return L"6";
}

static UInt32 GetAdjacentListZoom(UInt32 current, bool zoomIn)
{
  const unsigned count = sizeof(kListZoomLevels) / sizeof(kListZoomLevels[0]);
  for (unsigned i = 0; i < count; ++i)
    if (kListZoomLevels[i] == current)
    {
      if (zoomIn)
        return i + 1 < count ? kListZoomLevels[i + 1] : current;
      return i > 0 ? kListZoomLevels[i - 1] : current;
    }
  return 100;
}

static DWORD kStyles[4] = { LVS_ICON, LVS_SMALLICON, LVS_LIST, LVS_REPORT };

// Cache zoom fonts for the lifetime of the process. Reusing these handles
// avoids replacing and deleting a font while either panel or its header may
// still be painting with it.
static LOGFONTW g_ListZoomBaseLogFont;
static bool g_ListZoomBaseLogFontInitialized = false;
static HFONT g_ListZoomFonts[Z7_ARRAY_SIZE(kListZoomLevels)] = {};

HFONT GetListZoomFont(HFONT sourceFont, UInt32 zoom)
{
  unsigned index = 0;
  const unsigned count = Z7_ARRAY_SIZE(kListZoomLevels);
  for (; index < count; ++index)
    if (kListZoomLevels[index] == zoom)
      break;
  if (index == count)
    return NULL;

  if (!g_ListZoomBaseLogFontInitialized)
  {
    memset(&g_ListZoomBaseLogFont, 0, sizeof(g_ListZoomBaseLogFont));
    if (!sourceFont
        || ::GetObjectW(sourceFont, sizeof(g_ListZoomBaseLogFont),
            &g_ListZoomBaseLogFont) != sizeof(g_ListZoomBaseLogFont))
    {
      if (!::SystemParametersInfoW(SPI_GETICONTITLELOGFONT,
          sizeof(g_ListZoomBaseLogFont), &g_ListZoomBaseLogFont, 0))
        ::GetObjectW(::GetStockObject(DEFAULT_GUI_FONT),
            sizeof(g_ListZoomBaseLogFont), &g_ListZoomBaseLogFont);
    }
    g_ListZoomBaseLogFontInitialized = true;
  }

  if (!g_ListZoomFonts[index])
  {
    LOGFONTW fontInfo = g_ListZoomBaseLogFont;
    if (zoom == 100)
      fontInfo.lfWeight = FW_NORMAL;
    fontInfo.lfHeight = ::MulDiv(fontInfo.lfHeight, (int)zoom, 100);
    if (fontInfo.lfHeight == 0)
      fontInfo.lfHeight = -1;
    if (fontInfo.lfWidth != 0)
      fontInfo.lfWidth = ::MulDiv(fontInfo.lfWidth, (int)zoom, 100);
    g_ListZoomFonts[index] = ::CreateFontIndirectW(&fontInfo);
  }
  return g_ListZoomFonts[index];
}

HFONT GetCurrentListZoomFont(HFONT sourceFont)
{
  return GetListZoomFont(sourceFont, g_App.GetListZoom());
}

// static const int kCreateFolderID = 101;

extern HINSTANCE g_hInstance;

void CPanel::ReleasePanel()
{
  ClearListZoomFonts();
  Disable_Processing_Timer_Notify_StatusBar();
  // It's for unloading COM dll's: don't change it.
  CloseOpenFolders();
  _sevenZipContextMenu.Release();
  _systemContextMenu.Release();
}

CPanel::~CPanel()
{
  ClearListZoomFonts();
  CloseOpenFolders();
}

HWND CPanel::GetParent() const
{
  const HWND h = CWindow2::GetParent();
  return h ? h : _mainWindow;
}

#define kClassName L"7-Zip::Panel"


HRESULT CPanel::Create(HWND mainWindow, HWND parentWindow, UINT id,
    const UString &currentFolderPrefix,
    const UString &arcFormat,
    CPanelCallback *panelCallback, CAppState *appState,
    bool needOpenArc,
    COpenResult &openRes)
{
  _mainWindow = mainWindow;
  _processTimer = true;
  _processNotify = true;
  _processStatusBar = true;

  _panelCallback = panelCallback;
  _appState = appState;
  // _index = index;
  _baseID = id;
  _comboBoxID = _baseID + 3;
  _statusBarID = _comboBoxID + 1;

  UString cfp = currentFolderPrefix;

  if (!currentFolderPrefix.IsEmpty())
    if (currentFolderPrefix[0] == L'.')
    {
      FString cfpF;
      if (NFile::NDir::MyGetFullPathName(us2fs(currentFolderPrefix), cfpF))
        cfp = fs2us(cfpF);
    }

  RINOK(BindToPath(cfp, arcFormat, openRes))

  if (needOpenArc && !openRes.ArchiveIsOpened)
    return S_OK;

  if (!CreateEx(0, kClassName, NULL, WS_CHILD | WS_VISIBLE,
      0, 0, _xSize, 260,
      parentWindow, (HMENU)(UINT_PTR)id, g_hInstance))
    return E_FAIL;
  PanelCreated = true;

  return S_OK;
}

// extern UInt32 g_NumMessages;

LRESULT CPanel::OnMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
  // g_NumMessages++;
  switch (message)
  {
    case kShiftSelectMessage:
      OnShiftSelectMessage();
      return 0;
    case kReLoadMessage:
      RefreshListCtrl(_selectedState);
      return 0;
    case kSetFocusToListView:
      _listView.SetFocus();
      return 0;
    case kOpenItemChanged:
      return OnOpenItemChanged(lParam);
    case kRefresh_StatusBar:
      if (_processStatusBar)
        Refresh_StatusBar();
      return 0;
    #ifdef UNDER_CE
    case kRefresh_HeaderComboBox:
      LoadFullPathAndShow();
      return 0;
    #endif
    case WM_TIMER:
      OnTimer();
      return 0;
    case WM_CONTEXTMENU:
      if (OnContextMenu(HANDLE(wParam), GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)))
        return 0;
      break;
    /*
    case WM_DROPFILES:
      CompressDropFiles(HDROP(wParam));
      return 0;
    */
  }
  return CWindow2::OnMessage(message, wParam, lParam);
}

LRESULT CMyListView::OnMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
  if (message == WM_LBUTTONDBLCLK)
  {
    LVHITTESTINFO hitInfo;
    memset(&hitInfo, 0, sizeof(hitInfo));
    hitInfo.pt.x = GET_X_LPARAM(lParam);
    hitInfo.pt.y = GET_Y_LPARAM(lParam);
    ::SendMessage(*this, LVM_HITTEST, 0, (LPARAM)&hitInfo);
    if (hitInfo.flags & LVHT_NOWHERE)
    {
      _panel->OpenParentFolder();
      return 0;
    }
  }

  if (message == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL))
  {
    const int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
    int steps = wheelDelta / WHEEL_DELTA;
    while (steps != 0)
    {
      const UInt32 currentZoom = g_App.GetListZoom();
      const bool zoomIn = steps > 0;
      const UInt32 nextZoom = GetAdjacentListZoom(currentZoom, zoomIn);
      if (nextZoom == currentZoom)
        break;
      g_App.SetListZoom(nextZoom);
      steps += zoomIn ? -1 : 1;
    }
    return 0;
  }

  if (message == WM_CHAR)
  {
    UINT scanCode = (UINT)((lParam >> 16) & 0xFF);
    bool extended = ((lParam & 0x1000000) != 0);
    UINT virtualKey = MapVirtualKey(scanCode, 1);
    if (virtualKey == VK_MULTIPLY || virtualKey == VK_ADD ||
        virtualKey == VK_SUBTRACT)
      return 0;
    if ((wParam == '/' && extended)
        || wParam == '\\' || wParam == '/')
    {
      _panel->OpenDrivesFolder();
      return 0;
    }
  }
  else if (message == WM_SYSCHAR)
  {
    // For Alt+Enter Beep disabling
    UINT scanCode = (UINT)(lParam >> 16) & 0xFF;
    UINT virtualKey = MapVirtualKey(scanCode, 1);
    if (virtualKey == VK_RETURN || virtualKey == VK_MULTIPLY ||
        virtualKey == VK_ADD || virtualKey == VK_SUBTRACT)
      return 0;
  }
  /*
  else if (message == WM_SYSKEYDOWN)
  {
    // return 0;
  }
  */
  else if (message == WM_KEYDOWN)
  {
    bool alt = IsKeyDown(VK_MENU);
    bool ctrl = IsKeyDown(VK_CONTROL);
    bool shift = IsKeyDown(VK_SHIFT);
    switch (wParam)
    {
      /*
      case VK_RETURN:
      {
        if (shift && !alt && !ctrl)
        {
          _panel->OpenSelectedItems(false);
          return 0;
        }
        break;
      }
      */
      case VK_NEXT:
      {
        if (ctrl && !alt && !shift)
        {
          _panel->OpenFocusedItemAsInternal();
          return 0;
        }
        break;
      }
      case VK_PRIOR:
      if (ctrl && !alt && !shift)
      {
        _panel->OpenParentFolder();
        return 0;
      }
    }
  }
  #ifdef UNDER_CE
  else if (message == WM_KEYUP)
  {
    if (wParam == VK_F2) // it's VK_TSOFT2
    {
      // Activate Menu
      ::PostMessage(g_HWND, WM_SYSCOMMAND, SC_KEYMENU, 0);
      return 0;
    }
  }
  #endif
  else if (message == WM_SETFOCUS)
  {
    _panel->_lastFocusedIsList = true;
    _panel->_panelCallback->PanelWasFocused();
  }
  return CListView2::OnMessage(message, wParam, lParam);
}

/*
static LRESULT APIENTRY ComboBoxSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
  CWindow tempDialog(hwnd);
  CMyComboBox *w = (CMyComboBox *)(tempDialog.GetUserDataLongPtr());
  if (w == NULL)
    return 0;
  return w->OnMessage(message, wParam, lParam);
}

LRESULT CMyComboBox::OnMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
  return CallWindowProc(_origWindowProc, *this, message, wParam, lParam);
}
*/

#ifndef UNDER_CE

static LRESULT APIENTRY ComboBoxEditSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
  CWindow tempDialog(hwnd);
  CMyComboBoxEdit *w = (CMyComboBoxEdit *)(tempDialog.GetUserDataLongPtr());
  if (w == NULL)
    return 0;
  return w->OnMessage(message, wParam, lParam);
}

#endif

LRESULT CMyComboBoxEdit::OnMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
  // See MSDN / Subclassing a Combo Box / Creating a Combo-box Toolbar
  switch (message)
  {
    case WM_SYSKEYDOWN:
      switch (wParam)
      {
        case VK_F1:
        case VK_F2:
        {
          // check ALT
          if ((lParam & (1<<29)) == 0)
            break;
          bool alt = IsKeyDown(VK_MENU);
          bool ctrl = IsKeyDown(VK_CONTROL);
          bool shift = IsKeyDown(VK_SHIFT);
          if (alt && !ctrl && !shift)
          {
            _panel->_panelCallback->SetFocusToPath(wParam == VK_F1 ? 0 : 1);
            return 0;
          }
          break;
        }
      }
      break;
    case WM_KEYDOWN:
      switch (wParam)
      {
        case VK_TAB:
          // SendMessage(hwndMain, WM_ENTER, 0, 0);
          _panel->SetFocusToList();
          return 0;
        case VK_F9:
        {
          bool alt = IsKeyDown(VK_MENU);
          bool ctrl = IsKeyDown(VK_CONTROL);
          bool shift = IsKeyDown(VK_SHIFT);
          if (!alt && !ctrl && !shift)
          {
            g_App.SwitchOnOffOnePanel();
            return 0;
          }
          break;
        }
        case 'W':
        {
          bool ctrl = IsKeyDown(VK_CONTROL);
          if (ctrl)
          {
            PostMessage(g_HWND, WM_COMMAND, IDCLOSE, 0);
            return 0;
          }
          break;
        }
      }
      break;
    case WM_CHAR:
      switch (wParam)
      {
        case VK_TAB:
        case VK_ESCAPE:
          return 0;
      }
  }
  #ifndef _UNICODE
  if (g_IsNT)
    return CallWindowProcW(_origWindowProc, *this, message, wParam, lParam);
  else
  #endif
    return CallWindowProc(_origWindowProc, *this, message, wParam, lParam);
}


/*
  REBARBANDINFO in vista (_WIN32_WINNT >= 0x0600) has additional fields
  we want 2000/xp compatibility.
  so we must use reduced structure, if we compile with (_WIN32_WINNT >= 0x0600)
  Also there are additional fields, if (_WIN32_IE >= 0x0400).
    but (_WIN32_IE >= 0x0400) is expected.
  note:
  in x64 (64-bit):
  {
    (108 == REBARBANDINFO_V6_SIZE)
    (112 == sizeof(REBARBANDINFO) // for (_WIN32_WINNT <  0x0600)
    (128 == sizeof(REBARBANDINFO) // for (_WIN32_WINNT >= 0x0600)
    there is difference in sizes, because REBARBANDINFO size was
    not aligned for 8-bytes in (_WIN32_WINNT < 0x0600).
    We hope that WinVista+ support support both (108 and 112) sizes.
    But does WinXP-x64 support (108 == REBARBANDINFO_V6_SIZE)?
    {
         96   LPARAM  lParam;
        104   UINT    cxHeader;
      #if (_WIN32_WINNT >= 0x0600)
        108   RECT    rcChevronLocation;
        124   UINT    uChevronState;
      #endif
    }
*/

#if defined(_WIN32_WINNT) && (_WIN32_WINNT >= 0x0600) && defined(REBARBANDINFOA_V6_SIZE)
  #define my_compatib_REBARBANDINFO_size  REBARBANDINFO_V6_SIZE
#else
  #define my_compatib_REBARBANDINFO_size  sizeof(REBARBANDINFO)
#endif


struct ParentFolderStripColors
{
  COLORREF background;
  COLORREF backgroundHot;
  COLORREF icon;
  COLORREF edge;
};

static COLORREF ReadParentFolderStripColor(
    const std::wstring &iniPath,
    const wchar_t *section,
    const wchar_t *key,
    COLORREF fallback)
{
  wchar_t value[16] = {};
  const DWORD length = ::GetPrivateProfileStringW(
      section, key, L"", value, static_cast<DWORD>(_countof(value)), iniPath.c_str());
  if (length != 6)
    return fallback;

  wchar_t *end = nullptr;
  const unsigned long rgb = std::wcstoul(value, &end, 16);
  if (end == value || *end != L'\0' || rgb > 0xFFFFFF)
    return fallback;

  return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

static ParentFolderStripColors GetParentFolderStripColors(HWND listView)
{
  ParentFolderStripColors colors = {
    ::IsWindow(listView) ? ListView_GetBkColor(listView) : ::GetSysColor(COLOR_WINDOW),
    ::IsWindow(listView) ? ListView_GetBkColor(listView) : ::GetSysColor(COLOR_WINDOW),
    ::GetSysColor(COLOR_BTNTEXT),
    ::GetSysColor(COLOR_3DSHADOW)
  };

  wchar_t modulePath[MAX_PATH] = {};
  const DWORD pathLength = ::GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
  if (pathLength == 0 || pathLength >= _countof(modulePath))
    return colors;

  std::wstring iniPath(modulePath, pathLength);
  const size_t slash = iniPath.find_last_of(L"\\/");
  if (slash == std::wstring::npos)
    return colors;
  iniPath.resize(slash + 1);
  iniPath += L"7zDark.ini";

  const UINT mode = ::GetPrivateProfileIntW(L"main", L"mode", 1, iniPath.c_str());
  if (mode == 3) // Classic mode uses system colors.
    return colors;

  const wchar_t *section = mode == 0
      ? L"light.colors.parentFolder"
      : L"dark.colors.parentFolder";

  colors.background = ReadParentFolderStripColor(
      iniPath, section, L"background", colors.background);
  colors.backgroundHot = ReadParentFolderStripColor(
      iniPath, section, L"backgroundHot", colors.background);
  colors.icon = ReadParentFolderStripColor(
      iniPath, section, L"icon", colors.icon);
  colors.edge = ReadParentFolderStripColor(
      iniPath, section, L"edge", colors.edge);

  return colors;
}

static constexpr wchar_t kParentFolderStripHotProperty[] =
    L"Dark7zipParentFolderStripHot";
static constexpr wchar_t kParentFolderStripIgnoreNextUpProperty[] =
    L"Dark7zipParentFolderStripIgnoreNextUp";

static bool IsParentFolderStripHot(HWND hWnd)
{
  return ::GetPropW(hWnd, kParentFolderStripHotProperty) != nullptr;
}

static LRESULT CALLBACK ParentFolderStripSubclass(
    HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam,
    UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
  CPanel *panel = reinterpret_cast<CPanel *>(dwRefData);
  switch (uMsg)
  {
    case WM_LBUTTONUP:
      if (::GetPropW(hWnd, kParentFolderStripIgnoreNextUpProperty))
      {
        ::RemovePropW(hWnd, kParentFolderStripIgnoreNextUpProperty);
        return 0;
      }
      if (panel && g_App.ParentFolderClickCount == 1)
      {
        panel->OpenParentFolder();
        return 0;
      }
      break;
    case WM_LBUTTONDBLCLK:
      if (panel && g_App.ParentFolderClickCount == 1)
      {
        // The first button-up already navigated; suppress the second button-up
        // so a double-click cannot navigate up two levels in one-click mode.
        ::SetPropW(hWnd, kParentFolderStripIgnoreNextUpProperty, reinterpret_cast<HANDLE>(1));
        return 0;
      }
      if (panel && g_App.ParentFolderClickCount == 2)
      {
        panel->OpenParentFolder();
        return 0;
      }
      break;
    case WM_MOUSEMOVE:
      if (!IsParentFolderStripHot(hWnd))
      {
        TRACKMOUSEEVENT track = {};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hWnd;
        if (::TrackMouseEvent(&track))
        {
          ::SetPropW(hWnd, kParentFolderStripHotProperty, reinterpret_cast<HANDLE>(1));
          ::InvalidateRect(hWnd, nullptr, TRUE);
        }
      }
      break;
    case WM_MOUSELEAVE:
      if (IsParentFolderStripHot(hWnd))
      {
        ::RemovePropW(hWnd, kParentFolderStripHotProperty);
        ::InvalidateRect(hWnd, nullptr, TRUE);
      }
      break;
    case WM_ERASEBKGND:
      if (panel && ::IsWindow((HWND)panel->_listView))
      {
        const ParentFolderStripColors colors =
            GetParentFolderStripColors((HWND)panel->_listView);
        const COLORREF background = IsParentFolderStripHot(hWnd)
            ? colors.backgroundHot : colors.background;
        RECT rect;
        ::GetClientRect(hWnd, &rect);
        HBRUSH brush = ::CreateSolidBrush(background);
        ::FillRect((HDC)wParam, &rect, brush);
        ::DeleteObject(brush);
        return 1;
      }
      break;
    case WM_PAINT:
      if (panel && ::IsWindow((HWND)panel->_listView))
      {
        const ParentFolderStripColors colors =
            GetParentFolderStripColors((HWND)panel->_listView);
        PAINTSTRUCT ps;
        HDC hdc = ::BeginPaint(hWnd, &ps);
        RECT rect;
        ::GetClientRect(hWnd, &rect);
        const COLORREF background = IsParentFolderStripHot(hWnd)
            ? colors.backgroundHot : colors.background;
        HBRUSH brush = ::CreateSolidBrush(background);
        ::FillRect(hdc, &rect, brush);
        ::DeleteObject(brush);
        HBRUSH edgeBrush = ::CreateSolidBrush(colors.edge);
        ::FrameRect(hdc, &rect, edgeBrush);
        ::DeleteObject(edgeBrush);
        const int cx = (rect.left + rect.right) / 2;
        const int cy = (rect.top + rect.bottom) / 2;
        HPEN pen = ::CreatePen(PS_SOLID, 1, colors.icon);
        HGDIOBJ oldPen = ::SelectObject(hdc, pen);
        ::MoveToEx(hdc, cx, cy + 3, NULL);
        ::LineTo(hdc, cx, cy - 4);
        ::MoveToEx(hdc, cx - 4, cy, NULL);
        ::LineTo(hdc, cx, cy - 4);
        ::LineTo(hdc, cx + 4, cy);
        ::MoveToEx(hdc, cx - 6, cy + 6, NULL);
        ::LineTo(hdc, cx + 6, cy + 6);
        ::SelectObject(hdc, oldPen);
        ::DeleteObject(pen);
        ::EndPaint(hWnd, &ps);
        return 0;
      }
      break;
    case WM_NCDESTROY:
      ::RemovePropW(hWnd, kParentFolderStripHotProperty);
      ::RemoveWindowSubclass(hWnd, ParentFolderStripSubclass, uIdSubclass);
      break;
  }
  return ::DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

bool CPanel::OnCreate(CREATESTRUCT * /* createStruct */)
{
  // _virtualMode = false;
  // _sortIndex = 0;
  _sortID = kpidName;
  _ascending = true;
  _lastFocusedIsList = true;

  DWORD style = WS_CHILD | WS_VISIBLE; //  | WS_BORDER ; // | LVS_SHAREIMAGELISTS; //  | LVS_SHOWSELALWAYS;

  style |= LVS_SHAREIMAGELISTS;
  // style  |= LVS_AUTOARRANGE;
  style |= WS_CLIPCHILDREN;
  style |= WS_CLIPSIBLINGS;

  const UInt32 kNumListModes = Z7_ARRAY_SIZE(kStyles);
  if (_listViewMode >= kNumListModes)
    _listViewMode = kNumListModes - 1;

  style |= kStyles[_listViewMode]
    | WS_TABSTOP
    | LVS_EDITLABELS;
  if (_mySelectMode)
    style |= LVS_SINGLESEL;

  /*
  if (_virtualMode)
    style |= LVS_OWNERDATA;
  */

  DWORD exStyle;
  exStyle = WS_EX_CLIENTEDGE;

  if (!_listView.CreateEx(exStyle, style, 0, 0, 116, 260,
      *this, (HMENU)(UINT_PTR)(_baseID + 1), g_hInstance, NULL))
    return false;

  _listView.SetUnicodeFormat();
  _listView._panel = this;
  _listView.SetWindowProc();

  _listView.SetImageList(Shell_Get_SysImageList_smallIcons(true), LVSIL_SMALL);
  _listView.SetImageList(Shell_Get_SysImageList_smallIcons(false), LVSIL_NORMAL);

  // _exStyle |= LVS_EX_HEADERDRAGDROP;
  // DWORD extendedStyle = _listView.GetExtendedListViewStyle();
  // extendedStyle |= _exStyle;
  //  _listView.SetExtendedListViewStyle(extendedStyle);
  SetExtendedStyle();

  _listView.Show(SW_SHOW);
  _listView.InvalidateRect(NULL, true);
  _listView.Update();
  
  // Ensure that the common control DLL is loaded.
  INITCOMMONCONTROLSEX icex;

  icex.dwSize = sizeof(INITCOMMONCONTROLSEX);
  icex.dwICC  = ICC_BAR_CLASSES;
  InitCommonControlsEx(&icex);

  const TBBUTTON tbb[] =
  {
    // {0, 0, TBSTATE_ENABLED, BTNS_SEP, 0L, 0},
#ifdef IDB_VIEW_PARENTFOLDER
    {0, kParentFolderID, TBSTATE_ENABLED, BTNS_BUTTON, { 0, 0 }, 0, 0 },
#else
    {VIEW_PARENTFOLDER, kParentFolderID, TBSTATE_ENABLED, BTNS_BUTTON, { 0, 0 }, 0, 0 },
#endif
    // {0, 0, TBSTATE_ENABLED, BTNS_SEP, 0L, 0},
    // {VIEW_NEWFOLDER, kCreateFolderID, TBSTATE_ENABLED, BTNS_BUTTON, 0L, 0},
  };

#ifdef Z7_USE_DYN_ComCtl32Version
  if (g_ComCtl32Version >= MAKELONG(71, 4))
#endif
  {
    icex.dwSize = sizeof(INITCOMMONCONTROLSEX);
    icex.dwICC  = ICC_COOL_CLASSES | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icex);
    
    // if there is no CCS_NOPARENTALIGN, there is space of some pixels after rebar (Incorrect GetWindowRect ?)

    _headerReBar.Attach(::CreateWindowEx(WS_EX_TOOLWINDOW,
      REBARCLASSNAME,
      NULL, WS_VISIBLE | WS_BORDER | WS_CHILD |
      WS_CLIPCHILDREN | WS_CLIPSIBLINGS
      | CCS_NODIVIDER
      | CCS_NOPARENTALIGN
      | CCS_TOP
      | RBS_VARHEIGHT
      | RBS_BANDBORDERS
      ,0,0,0,0, *this, NULL, g_hInstance, NULL));
  }

  DWORD toolbarStyle =  WS_CHILD | WS_VISIBLE ;
  if (_headerReBar)
  {
    toolbarStyle |= 0
      // | WS_CLIPCHILDREN
      // | WS_CLIPSIBLINGS

      | TBSTYLE_TOOLTIPS
      | CCS_NODIVIDER
      | CCS_NORESIZE
      | TBSTYLE_FLAT
      ;
  }

  _headerToolBar.Attach(::CreateToolbarEx ((*this), toolbarStyle,
#ifdef IDB_VIEW_PARENTFOLDER
      _baseID + 2, 1,
      g_hInstance,
      IDB_VIEW_PARENTFOLDER,
#else
      _baseID + 2, 11,
      (HINSTANCE)HINST_COMMCTRL,
      IDB_VIEW_SMALL_COLOR,
#endif
      (LPCTBBUTTON)&tbb, Z7_ARRAY_SIZE(tbb),
      0, 0, 0, 0, sizeof (TBBUTTON)));

#ifdef IDB_VIEW_PARENTFOLDER
 // default button is 23x22, this will make icon off center, increase size to 24x22 to fix it
  SendMessage(_headerToolBar, TB_SETBUTTONSIZE, 0, MAKELPARAM(24, 22));
#endif

  #ifndef UNDER_CE
  // Load ComboBoxEx class
  icex.dwSize = sizeof(INITCOMMONCONTROLSEX);
  icex.dwICC = ICC_USEREX_CLASSES;
  InitCommonControlsEx(&icex);
  #endif
  
  _headerComboBox.CreateEx(0,
      #ifdef UNDER_CE
      WC_COMBOBOXW
      #else
      WC_COMBOBOXEXW
      #endif
      , NULL,
    WS_BORDER | WS_VISIBLE |WS_CHILD | CBS_DROPDOWN | CBS_AUTOHSCROLL,
      0, 0, 100, 620,
      (_headerReBar ? _headerToolBar : (HWND)*this),
      (HMENU)(UINT_PTR)(_comboBoxID),
      g_hInstance, NULL);

#ifndef UNDER_CE
  _headerComboBox.SetUnicodeFormat(true);
  _headerComboBox.SetImageList(Shell_Get_SysImageList_smallIcons(true));
  _headerComboBox.SetExtendedStyle(CBES_EX_PATHWORDBREAKPROC, CBES_EX_PATHWORDBREAKPROC);
  /*
  _headerComboBox.SetUserDataLongPtr(LONG_PTR(&_headerComboBox));
  _headerComboBox._panel = this;
  _headerComboBox._origWindowProc =
      (WNDPROC)_headerComboBox.SetLongPtr(GWLP_WNDPROC,
      LONG_PTR(ComboBoxSubclassProc));
  */
  _comboBoxEdit.Attach(_headerComboBox.GetEditControl());
  // _comboBoxEdit.SendMessage(CCM_SETUNICODEFORMAT, (WPARAM)(BOOL)TRUE, 0);
  _comboBoxEdit.SetUserDataLongPtr(LONG_PTR(&_comboBoxEdit));
  _comboBoxEdit._panel = this;
   #ifndef _UNICODE
   if (g_IsNT)
     _comboBoxEdit._origWindowProc =
      (WNDPROC)_comboBoxEdit.SetLongPtrW(GWLP_WNDPROC, LONG_PTR(ComboBoxEditSubclassProc));
   else
   #endif
     _comboBoxEdit._origWindowProc =
      (WNDPROC)_comboBoxEdit.SetLongPtr(GWLP_WNDPROC, LONG_PTR(ComboBoxEditSubclassProc));
#endif

  if (_headerReBar)
  {
    REBARINFO     rbi;
    rbi.cbSize = sizeof(REBARINFO);  // Required when using this struct.
    rbi.fMask  = 0;
    rbi.himl   = (HIMAGELIST)NULL;
    _headerReBar.SetBarInfo(&rbi);
    
    // Send the TB_BUTTONSTRUCTSIZE message, which is required for
    // backward compatibility.
    // _headerToolBar.SendMessage(TB_BUTTONSTRUCTSIZE, (WPARAM)sizeof(TBBUTTON), 0);
    SIZE size;
    _headerToolBar.GetMaxSize(&size);
    
    REBARBANDINFO rbBand;
    memset(&rbBand, 0, sizeof(rbBand));
    // rbBand.cbSize = sizeof(rbBand);  // for debug
    // rbBand.cbSize = REBARBANDINFO_V3_SIZE; // for debug
    rbBand.cbSize = my_compatib_REBARBANDINFO_size;
    rbBand.fMask = RBBIM_STYLE | RBBIM_CHILD | RBBIM_CHILDSIZE | RBBIM_SIZE;
    rbBand.fStyle = RBBS_NOGRIPPER;
    rbBand.cxMinChild = (UINT)size.cx;
    rbBand.cyMinChild = (UINT)size.cy;
    rbBand.cyChild = (UINT)size.cy;
    rbBand.cx = (UINT)size.cx;
    rbBand.hwndChild  = _headerToolBar;
    _headerReBar.InsertBand(-1, &rbBand);

    RECT rc;
    ::GetWindowRect(_headerComboBox, &rc);
    rbBand.cxMinChild = 30;
    rbBand.cyMinChild = (UINT)(rc.bottom - rc.top);
    rbBand.cx = 1000;
    rbBand.hwndChild  = _headerComboBox;
    _headerReBar.InsertBand(-1, &rbBand);
    // _headerReBar.MaximizeBand(1, false);
  }

  _statusBar.Create(WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, L"Status", (*this), _statusBarID);

  // A real child control receives double-clicks reliably, unlike the panel
  // background, and remains separate from the status bar.
  _parentFolderStrip = ::CreateWindowExW(0, L"STATIC", L"",
      WS_CHILD | WS_VISIBLE | SS_NOTIFY | WS_BORDER,
      0, 0, 0, 0, (HWND)*this, NULL, g_hInstance, NULL);
  if (::IsWindow(_parentFolderStrip))
  {
    ::SetWindowSubclass(_parentFolderStrip, ParentFolderStripSubclass, 1,
        reinterpret_cast<DWORD_PTR>(this));
    if (!g_App.ParentFolderStripEnabled)
      ::ShowWindow(_parentFolderStrip, SW_HIDE);
  }
  // _statusBar2.Create(WS_CHILD | WS_VISIBLE, L"Status", (*this), _statusBarID + 1);

  const int sizes[] = {220, 320, 420, -60, -1};
  _statusBar.SetParts(5, sizes);

  _twoPanelsButton = ::CreateWindowExW(0, L"BUTTON", L"|",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | BS_PUSHBUTTON,
      0, 0, kTwoPanelsButtonWidth, 20, (HWND)*this,
      (HMENU)(UINT_PTR)(_baseID + kTwoPanelsButtonOffset), g_hInstance, NULL);
  if (::IsWindow(_twoPanelsButton))
  {
    HFONT statusFont = (HFONT)::SendMessage((HWND)_statusBar, WM_GETFONT, 0, 0);
    if (statusFont)
      ::SendMessage(_twoPanelsButton, WM_SETFONT, (WPARAM)statusFont, FALSE);

    _twoPanelsToolTip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        (HWND)*this, NULL, g_hInstance, NULL);
    if (::IsWindow(_twoPanelsToolTip))
    {
      TOOLINFOW toolInfo = {};
      toolInfo.cbSize = sizeof(toolInfo);
      toolInfo.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
      toolInfo.hwnd = (HWND)*this;
      toolInfo.uId = (UINT_PTR)_twoPanelsButton;
      toolInfo.lpszText = _twoPanelsToolTipText;
      ::SendMessageW(_twoPanelsToolTip, TTM_ADDTOOLW, 0, (LPARAM)&toolInfo);
      UpdateTwoPanelsButtonToolTip(g_App.NumPanels > 1);
    }
  }
  _zoomOutButton = ::CreateWindowExW(0, L"BUTTON", L"-",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | BS_PUSHBUTTON,
      0, 0, kZoomButtonWidth, 20, (HWND)*this,
      (HMENU)(UINT_PTR)(_baseID + kZoomOutButtonOffset), g_hInstance, NULL);
  _zoomLevelLabel = ::CreateWindowExW(0, L"STATIC", L"6",
      WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | SS_CENTER | SS_CENTERIMAGE,
      0, 0, kZoomLevelWidth, 20, (HWND)*this,
      (HMENU)(UINT_PTR)(_baseID + 7), g_hInstance, NULL);
  if (::IsWindow(_zoomLevelLabel))
  {
    HFONT statusFont = (HFONT)::SendMessage((HWND)_statusBar, WM_GETFONT, 0, 0);
    if (statusFont)
      ::SendMessage(_zoomLevelLabel, WM_SETFONT, (WPARAM)statusFont, FALSE);
  }
  _zoomInButton = ::CreateWindowExW(0, L"BUTTON", L"+",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | BS_PUSHBUTTON,
      0, 0, kZoomButtonWidth, 20, (HWND)*this,
      (HMENU)(UINT_PTR)(_baseID + kZoomInButtonOffset), g_hInstance, NULL);

  /*
  RECT rect;
  GetClientRect(&rect);
  OnSize(0, RECT_SIZE_X(rect), RECT_SIZE_Y(rect));
  */

  SetTimer(kTimerID, kTimerElapse);

  // InitListCtrl();
  RefreshListCtrl();
  
  return true;
}

void CPanel::OnDestroy()
{
  if (::IsWindow(_twoPanelsToolTip))
  {
    ::DestroyWindow(_twoPanelsToolTip);
    _twoPanelsToolTip = NULL;
  }
  SaveListViewInfo();
  CWindow2::OnDestroy();
}

void CPanel::UpdateTwoPanelsButtonToolTip(bool dualPane)
{
  if (!::IsWindow(_twoPanelsToolTip) || !::IsWindow(_twoPanelsButton))
    return;
  const bool isFrench = (g_LangID == L"fr");
  const wchar_t *toolTip = isFrench
      ? (dualPane ? L"Panneau simple" : L"Double panneau")
      : (dualPane ? L"Single Pane" : L"Dual Pane");
  lstrcpynW(_twoPanelsToolTipText, toolTip, _countof(_twoPanelsToolTipText));
  TOOLINFOW toolInfo = {};
  toolInfo.cbSize = sizeof(toolInfo);
  toolInfo.hwnd = (HWND)*this;
  toolInfo.uId = (UINT_PTR)_twoPanelsButton;
  toolInfo.lpszText = _twoPanelsToolTipText;
  ::SendMessageW(_twoPanelsToolTip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&toolInfo);
}

void CPanel::SetParentFolderStripEnabled(bool enabled)
{
  if (::IsWindow(_parentFolderStrip))
    ::ShowWindow(_parentFolderStrip, enabled ? SW_SHOW : SW_HIDE);
  RECT rect;
  if (::IsWindow((HWND)*this) && ::GetClientRect((HWND)*this, &rect))
    ChangeWindowSize(RECT_SIZE_X(rect), RECT_SIZE_Y(rect));
}

void CPanel::ChangeWindowSize(int xSize, int ySize)
{
  if (!(HWND)*this)
    return;
  int kHeaderSize;
  int kStatusBarSize;
  // int kStatusBar2Size;
  RECT rect;
  if (_headerReBar)
    _headerReBar.GetWindowRect(&rect);
  else
    _headerToolBar.GetWindowRect(&rect);

  kHeaderSize = RECT_SIZE_Y(rect);

  _statusBar.GetWindowRect(&rect);
  kStatusBarSize = RECT_SIZE_Y(rect);
  
  // _statusBar2.GetWindowRect(&rect);
  // kStatusBar2Size = RECT_SIZE_Y(rect);
 
  int yListViewSize = MyMax(ySize - kHeaderSize - kStatusBarSize, 0);

  // Reserve the navigation strip only when the user has enabled it.
  int blankAreaHeight = 0;
  if (g_App.ParentFolderStripEnabled)
  {
    blankAreaHeight = 24;
    if (_listView.GetItemCount() > 0)
    {
      RECT firstItemRect;
      if (ListView_GetItemRect((HWND)_listView, 0, &firstItemRect, LVIR_BOUNDS))
        blankAreaHeight = RECT_SIZE_Y(firstItemRect);
    }
    blankAreaHeight = MyMin(blankAreaHeight, yListViewSize);
  }
  const int listViewHeight = yListViewSize - blankAreaHeight;

  const int kStartXPos = 32;
  if (_headerReBar)
  {
  }
  else
  {
    _headerToolBar.Move(0, 0, xSize, 0);
    _headerComboBox.Move(kStartXPos, 2,
        MyMax(xSize - kStartXPos - 10, kStartXPos), 0);
  }
  _listView.Move(0, kHeaderSize, xSize, listViewHeight);
  const int stripY = kHeaderSize + listViewHeight;
  if (::IsWindow(_parentFolderStrip))
    ::MoveWindow(_parentFolderStrip, 0, stripY, xSize, blankAreaHeight, TRUE);
  const int statusBarY = kHeaderSize + yListViewSize;
  _statusBar.Move(0, statusBarY, xSize, kStatusBarSize);

  const int buttonHeight = MyMax(kStatusBarSize - 4, 16);
  const int buttonY = statusBarY + (kStatusBarSize - buttonHeight) / 2;
  const int buttonsWidth = 2 * kZoomButtonWidth + 2 * kZoomButtonGap + kZoomLevelWidth;
  const int buttonsX = MyMax(xSize - buttonsWidth - 2, 0);
  const int twoPanelsX = MyMax(buttonsX - kTwoPanelsButtonGap - kTwoPanelsButtonWidth, 0);
  if (::IsWindow(_twoPanelsButton))
  {
    ::MoveWindow(_twoPanelsButton, twoPanelsX, buttonY,
        kTwoPanelsButtonWidth, buttonHeight, TRUE);
    ::SetWindowPos(_twoPanelsButton, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (::IsWindow(_zoomOutButton))
  {
    ::MoveWindow(_zoomOutButton, buttonsX, buttonY, kZoomButtonWidth, buttonHeight, TRUE);
    // Keep the zoom buttons above the status bar in the child-window Z order.
    ::SetWindowPos(_zoomOutButton, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (::IsWindow(_zoomLevelLabel))
  {
    ::MoveWindow(_zoomLevelLabel, buttonsX + kZoomButtonWidth + kZoomButtonGap,
        buttonY, kZoomLevelWidth, buttonHeight, TRUE);
    ::SetWindowPos(_zoomLevelLabel, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  if (::IsWindow(_zoomInButton))
  {
    ::MoveWindow(_zoomInButton,
        buttonsX + kZoomButtonWidth + 2 * kZoomButtonGap + kZoomLevelWidth,
        buttonY, kZoomButtonWidth, buttonHeight, TRUE);
    ::SetWindowPos(_zoomInButton, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  // Force a complete repaint after moving the status bar and its overlapping
  // sibling buttons. WS_CLIPSIBLINGS prevents the status bar from painting
  // over the buttons during startup and after restoring the window.
  if (::IsWindow((HWND)_statusBar))
    ::RedrawWindow((HWND)_statusBar, NULL, NULL,
        RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
  if (::IsWindow(_twoPanelsButton))
    ::RedrawWindow(_twoPanelsButton, NULL, NULL,
        RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
  if (::IsWindow(_zoomOutButton))
    ::RedrawWindow(_zoomOutButton, NULL, NULL,
        RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
  if (::IsWindow(_zoomLevelLabel))
    ::RedrawWindow(_zoomLevelLabel, NULL, NULL,
        RDW_INVALIDATE | RDW_UPDATENOW);
  if (::IsWindow(_zoomInButton))
    ::RedrawWindow(_zoomInButton, NULL, NULL,
        RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);

  // _statusBar2.MoveWindow(0, kHeaderSize + yListViewSize + kStatusBarSize, xSize, kStatusBarSize);
  // _statusBar.MoveWindow(0, 100, xSize, kStatusBarSize);
  // _statusBar2.MoveWindow(0, 200, xSize, kStatusBar2Size);
}

bool CPanel::OnSize(WPARAM /* wParam */, int xSize, int ySize)
{
  if (!(HWND)*this)
    return true;
  if (_headerReBar)
    _headerReBar.Move(0, 0, xSize, 0);
  ChangeWindowSize(xSize, ySize);
  return true;
}

bool CPanel::OnNotifyReBar(LPNMHDR header, LRESULT & /* result */)
{
  switch (header->code)
  {
    case RBN_HEIGHTCHANGE:
    {
      RECT rect;
      GetWindowRect(&rect);
      ChangeWindowSize(RECT_SIZE_X(rect), RECT_SIZE_Y(rect));
      return false;
    }
  }
  return false;
}

/*
UInt32 g_OnNotify = 0;
UInt32 g_LVIF_TEXT = 0;
UInt32 g_Time = 0;

void Print_OnNotify(const char *name)
{
  char s[256];
  DWORD tim = GetTickCount();
  sprintf(s,
      "Time = %7u ms, Notify = %9u, TEXT = %9u, %s",
      tim - g_Time,
      g_OnNotify,
      g_LVIF_TEXT,
      name);
  g_Time = tim;
  OutputDebugStringA(s);
  g_OnNotify = 0;
  g_LVIF_TEXT = 0;
}
*/

bool CPanel::OnNotify(UINT /* controlID */, LPNMHDR header, LRESULT &result)
{
  /*
  g_OnNotify++;

  if (header->hwndFrom == _listView)
  {
    if (header->code == LVN_GETDISPINFOW)
    {
      LV_DISPINFOW *dispInfo = (LV_DISPINFOW *)header;
        if ((dispInfo->item.mask & LVIF_TEXT))
          g_LVIF_TEXT++;
    }
  }
  */

  if (!_processNotify)
    return false;

  if (header->hwndFrom == _headerComboBox)
    return OnNotifyComboBox(header, result);
  else if (header->hwndFrom == _headerReBar)
    return OnNotifyReBar(header, result);
  else if (header->hwndFrom == _listView)
    return OnNotifyList(header, result);
  else if (::GetParent(header->hwndFrom) == _listView)
  {
    // NMHDR:code is UINT
    // NM_RCLICK is unsigned in windows sdk
    // NM_RCLICK is int      in MinGW
    if (header->code == (UINT)NM_RCLICK)
      return OnRightClick((MY_NMLISTVIEW_NMITEMACTIVATE *)header, result);
  }
  return false;
}

bool CPanel::OnCommand(unsigned code, unsigned itemID, LPARAM lParam, LRESULT &result)
{
  if (code == BN_CLICKED && itemID == _baseID + kTwoPanelsButtonOffset)
  {
    g_App.SwitchOnOffOnePanel();
    result = 0;
    return true;
  }

  if (code == BN_CLICKED
      && (itemID == _baseID + kZoomOutButtonOffset
          || itemID == _baseID + kZoomInButtonOffset))
  {
    const UInt32 currentZoom = g_App.GetListZoom();
    const bool zoomIn = itemID == _baseID + kZoomInButtonOffset;
    const UInt32 nextZoom = GetAdjacentListZoom(currentZoom, zoomIn);
    if (nextZoom != currentZoom)
      g_App.SetListZoom(nextZoom);
    result = 0;
    return true;
  }

  if (itemID == kParentFolderID)
  {
    OpenParentFolder();
    result = 0;
    return true;
  }
  /*
  if (itemID == kCreateFolderID)
  {
    CreateFolder();
    result = 0;
    return true;
  }
  */
  if (itemID == _comboBoxID)
  {
    if (OnComboBoxCommand(code, lParam, result))
      return true;
  }
  return CWindow2::OnCommand(code, itemID, lParam, result);
}



/*
void CPanel::MessageBox_Info(LPCWSTR message, LPCWSTR caption) const
  { ::MessageBoxW((HWND)*this, message, caption, MB_OK); }
void CPanel::MessageBox_Warning(LPCWSTR message) const
  { ::MessageBoxW((HWND)*this, message, L"7-Zip", MB_OK | MB_ICONWARNING); }
*/

void CPanel::MessageBox_Error_Caption(LPCWSTR message, LPCWSTR caption) const
  { dmlib::darkMessageBoxW((HWND)*this, message, caption, MB_OK | MB_ICONSTOP); }

void CPanel::MessageBox_Error(LPCWSTR message) const
  { MessageBox_Error_Caption(message, L"7-Zip"); }

static UString ErrorHResult_To_Message(HRESULT errorCode)
{
  if (errorCode == 0)
    errorCode = E_FAIL;
  return HResultToMessage(errorCode);
}

void CPanel::MessageBox_Error_HRESULT_Caption(HRESULT errorCode, LPCWSTR caption) const
{
  MessageBox_Error_Caption(ErrorHResult_To_Message(errorCode), caption);
}

void CPanel::MessageBox_Error_HRESULT(HRESULT errorCode) const
  { MessageBox_Error_HRESULT_Caption(errorCode, L"7-Zip"); }

void CPanel::MessageBox_Error_2Lines_Message_HRESULT(LPCWSTR message, HRESULT errorCode) const
{
  UString m = message;
  m.Add_LF();
  m += ErrorHResult_To_Message(errorCode);
  MessageBox_Error(m);
}

void CPanel::MessageBox_LastError(LPCWSTR caption) const
  { MessageBox_Error_HRESULT_Caption(GetLastError_noZero_HRESULT(), caption); }

void CPanel::MessageBox_LastError() const
  { MessageBox_LastError(L"7-Zip"); }

void CPanel::MessageBox_Error_LangID(UINT resourceID) const
  { MessageBox_Error(LangString(resourceID)); }

void CPanel::MessageBox_Error_UnsupportOperation() const
  { MessageBox_Error_LangID(IDS_OPERATION_IS_NOT_SUPPORTED); }




void CPanel::SetFocusToList()
{
  _listView.SetFocus();
  // SetCurrentPathText();
}

void CPanel::SetFocusToLastRememberedItem()
{
  if (_lastFocusedIsList)
    SetFocusToList();
  else
    _headerComboBox.SetFocus();
}

UString CPanel::GetFolderTypeID() const
{
  {
    NCOM::CPropVariant prop;
    if (_folder->GetFolderProperty(kpidType, &prop) == S_OK)
      if (prop.vt == VT_BSTR)
        return (const wchar_t *)prop.bstrVal;
  }
  return UString();
}

bool CPanel::IsFolderTypeEqTo(const char *s) const
{
  return StringsAreEqual_Ascii(GetFolderTypeID(), s);
}

bool CPanel::IsRootFolder() const { return IsFolderTypeEqTo("RootFolder"); }
bool CPanel::IsFSFolder() const { return IsFolderTypeEqTo("FSFolder"); }
bool CPanel::IsFSDrivesFolder() const { return IsFolderTypeEqTo("FSDrives"); }
bool CPanel::IsAltStreamsFolder() const { return IsFolderTypeEqTo("AltStreamsFolder"); }
bool CPanel::IsArcFolder() const
{
  return GetFolderTypeID().IsPrefixedBy_Ascii_NoCase("7-Zip");
}

bool CPanel::IsHashFolder() const
{
  if (_folder)
  {
    NCOM::CPropVariant prop;
    if (_folder->GetFolderProperty(kpidIsHash, &prop) == S_OK)
      if (prop.vt == VT_BOOL)
        return VARIANT_BOOLToBool(prop.boolVal);
  }
  return false;
}

UString CPanel::GetFsPath() const
{
  if (IsFSDrivesFolder() && !IsDeviceDrivesPrefix() && !IsSuperDrivesPrefix())
    return UString();
  return _currentFolderPrefix;
}

UString CPanel::GetDriveOrNetworkPrefix() const
{
  if (!IsFSFolder())
    return UString();
  UString drive = GetFsPath();
  drive.DeleteFrom(NFile::NName::GetRootPrefixSize(drive));
  return drive;
}

void CPanel::SetListZoom(UInt32 zoom)
{
  if (zoom < 50 || zoom > 400)
    zoom = 100;

  if (::IsWindow(_zoomOutButton))
    ::EnableWindow(_zoomOutButton, zoom > kListZoomLevels[0]);
  if (::IsWindow(_zoomInButton))
    ::EnableWindow(_zoomInButton,
        zoom < kListZoomLevels[Z7_ARRAY_SIZE(kListZoomLevels) - 1]);
  if (::IsWindow(_zoomLevelLabel))
    ::SetWindowTextW(_zoomLevelLabel, GetListZoomLevelLabel(zoom));

  HWND list = static_cast<HWND>(_listView);
  if (!::IsWindow(list))
    return;

  // Keep the original 100% appearance untouched until zoom is actually used.
  if (!_listZoomFontsInitialized && zoom == 100)
  {
    _listZoomPercent = 100;
    return;
  }

  HWND header = ListView_GetHeader(list);
  if (!_listZoomFontsInitialized)
  {
    _listZoomBaseFont = (HFONT)::SendMessage(list, WM_GETFONT, 0, 0);
    _headerZoomBaseFont = header
        ? (HFONT)::SendMessage(header, WM_GETFONT, 0, 0) : NULL;
    _listZoomFontsInitialized = true;
  }

  // Modern UI's implementation uses a stable LOGFONT description and keeps
  // generated fonts alive. Do the same here: never destroy a font that may
  // still be referenced by either panel or by a header during repaint.
  HFONT zoomFont = GetListZoomFont(_listZoomBaseFont, zoom);
  HFONT listFont = zoomFont;
  HFONT headerFont = zoomFont;

  ::SendMessage(list, WM_SETFONT, (WPARAM)listFont, FALSE);
  if (::IsWindow(header))
    ::SendMessage(header, WM_SETFONT, (WPARAM)headerFont, TRUE);

  _listZoomPercent = zoom;

  // The list-view header recalculates its height when the list-view size
  // changes. Nudge the height by one pixel and restore it to force that
  // recalculation after changing the font.
  RECT rect;
  if (::GetWindowRect(list, &rect))
  {
    POINT point = { rect.left, rect.top };
    HWND parent = ::GetParent(list);
    if (::ScreenToClient(parent, &point))
    {
      const int width = rect.right - rect.left;
      const int height = rect.bottom - rect.top;
      const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
      ::SetWindowPos(list, NULL, point.x, point.y, width, height + 1, flags);
      ::SetWindowPos(list, NULL, point.x, point.y, width, height, flags);
    }
  }

  header = ListView_GetHeader(list);
  if (::IsWindow(header))
    ::InvalidateRect(header, NULL, TRUE);
  ::InvalidateRect(list, NULL, TRUE);
  ::UpdateWindow(list);
}

void CPanel::ClearListZoomFonts()
{
  if (!_listZoomFontsInitialized)
    return;

  HWND list = static_cast<HWND>(_listView);
  if (::IsWindow(list))
  {
    ::SendMessage(list, WM_SETFONT, (WPARAM)_listZoomBaseFont, TRUE);
    HWND header = ListView_GetHeader(list);
    if (::IsWindow(header))
      ::SendMessage(header, WM_SETFONT, (WPARAM)_headerZoomBaseFont, TRUE);
  }

  if (_listZoomFont)
    ::DeleteObject(_listZoomFont);
  if (_headerZoomFont)
    ::DeleteObject(_headerZoomFont);

  _listZoomBaseFont = NULL;
  _headerZoomBaseFont = NULL;
  _listZoomFont = NULL;
  _headerZoomFont = NULL;
  _listZoomFontsInitialized = false;
  _listZoomPercent = 0;
}

void CPanel::SetListViewMode(UInt32 index)
{
  if (index >= 4)
    return;
  _listViewMode = index;
  const LONG_PTR oldStyle = _listView.GetStyle();
  const DWORD newStyle = kStyles[index];

  // DWORD tickCount1 = GetTickCount();
  if ((oldStyle & LVS_TYPEMASK) != (LONG_PTR)newStyle)
  {
    // Restore the original fonts before changing the view style. Switching
    // between icon and details views can recreate the header control; clearing
    // zoom fonts afterward may apply a stale header font to the new control.
    const bool reapplyZoom = _listZoomFontsInitialized;
    const UInt32 zoom = _listZoomPercent;
    if (reapplyZoom)
      ClearListZoomFonts();

    _listView.SetStyle((oldStyle & ~(LONG_PTR)(DWORD)LVS_TYPEMASK) | (LONG_PTR)newStyle);

    if (reapplyZoom)
      SetListZoom(zoom);
  }
  // RefreshListCtrlSaveFocused();
  /*
  DWORD tickCount2 = GetTickCount();
  char s[256];
  sprintf(s, "SetStyle = %5d",
      tickCount2 - tickCount1
      );
  OutputDebugStringA(s);
  */

}

void CPanel::ChangeFlatMode()
{
  _flatMode = !_flatMode;
  if (!_parentFolders.IsEmpty())
    _flatModeForArc = _flatMode;
  else
    _flatModeForDisk = _flatMode;
  RefreshListCtrl_SaveFocused();
}

/*
void CPanel::Change_ShowNtfsStrems_Mode()
{
  _showNtfsStrems_Mode = !_showNtfsStrems_Mode;
  if (!_parentFolders.IsEmpty())
    _showNtfsStrems_ModeForArc = _showNtfsStrems_Mode;
  else
    _showNtfsStrems_ModeForDisk = _showNtfsStrems_Mode;
  RefreshListCtrlSaveFocused();
}
*/

void CPanel::Post_Refresh_StatusBar()
{
  if (_processStatusBar)
    PostMsg(kRefresh_StatusBar);
}

void CPanel::AddToArchive()
{
  if (!Is_IO_FS_Folder())
  {
    MessageBox_Error_UnsupportOperation();
    return;
  }
  CRecordVector<UInt32> indices;
  Get_ItemIndices_Operated(indices);
  if (indices.Size() == 0)
  {
    MessageBox_Error_LangID(IDS_SELECT_FILES);
    return;
  }
  UString destCurDirPrefix = GetFsPath();
  if (IsFSDrivesFolder())
    destCurDirPrefix = ROOT_FS_FOLDER;
  UStringVector names;
  GetFilePaths(indices, names);
  UString baseName;
  const UString arcName = CreateArchiveName(names,
      false, // isHash
      NULL,  // CFileInfo *fi
      baseName);
  const HRESULT res = CompressFiles(destCurDirPrefix, arcName, L"",
      true,   // addExtension
      names,
      false,  // email
      true,   // showDialog
      false); // waitFinish
  if (res != S_OK)
  {
    if (destCurDirPrefix.Len() >= MAX_PATH)
      MessageBox_Error_LangID(IDS_MESSAGE_UNSUPPORTED_OPERATION_FOR_LONG_PATH_FOLDER);
  }
  // KillSelection();
}

// function from ContextMenu.cpp
UString GetSubFolderNameForExtract(const UString &arcPath);

static UString GetSubFolderNameForExtract2(const UString &arcPath)
{
  int slashPos = arcPath.ReverseFind_PathSepar();
  UString s;
  UString name = arcPath;
  if (slashPos >= 0)
  {
    s = arcPath.Left((unsigned)(slashPos + 1));
    name = arcPath.Ptr((unsigned)(slashPos + 1));
  }
  s += GetSubFolderNameForExtract(name);
  return s;
}


int CPanel::FindDir_InOperatedList(const CRecordVector<UInt32> &operatedIndices) const
{
  const bool *isDirVector = _isDirVector.ConstData();
  const UInt32 *indices = operatedIndices.ConstData();
  const unsigned numItems = operatedIndices.Size();
  for (unsigned i = 0; i < numItems; i++)
    if (isDirVector[indices[i]])
      return (int)i;
  return -1;
}


void CPanel::GetFilePaths(const CRecordVector<UInt32> &operatedIndices, UStringVector &paths) const
{
  paths.ClearAndReserve(operatedIndices.Size());
  UString path = GetFsPath();
  const unsigned prefixLen = path.Len();
  const UInt32 *indices = operatedIndices.ConstData();
  const unsigned numItems = operatedIndices.Size();
  // for (unsigned y = 0; y < 10000; y++, paths.Clear())
  for (unsigned i = 0; i < numItems; i++)
  {
    path.DeleteFrom(prefixLen);
    Add_ItemRelPath2_To_String(indices[i], path);
    // ODS_U(path)
    paths.AddInReserved(path);
  }
}


void CPanel::ExtractArchives()
{
  if (!_parentFolders.IsEmpty())
  {
    _panelCallback->OnCopy(false, false);
    return;
  }
  CRecordVector<UInt32> indices;
  Get_ItemIndices_Operated(indices);
  if (indices.IsEmpty() || FindDir_InOperatedList(indices) != -1)
  {
    MessageBox_Error_LangID(IDS_SELECT_FILES);
    return;
  }
  UStringVector paths;
  GetFilePaths(indices, paths);
  UString outFolder = GetFsPath();
  if (indices.Size() == 1)
    outFolder += GetSubFolderNameForExtract2(GetItemRelPath(indices[0]));
  else
    outFolder.Add_Char('*');
  outFolder.Add_PathSepar();
  CContextMenuInfo ci;
  ci.Load();
  ::ExtractArchives(paths, outFolder, true, false, ci.WriteZone);
}

static UString GetEasyExtractFileName(const UString &path)
{
  return UString(path.Ptr((unsigned)(path.ReverseFind_PathSepar() + 1)));
}

static bool IsEasyExtractArchive(const UString &path)
{
  const UString name = GetEasyExtractFileName(path);
  const int dotPos = name.ReverseFind_Dot();
  if (dotPos < 0)
    return false;
  const UString extension(name.Ptr((unsigned)dotPos));
  static const wchar_t * const kExtensions[] = {
    L".7z", L".zip", L".zipx", L".rar", L".cab", L".arj", L".lzh",
    L".chm", L".chi", L".chq", L".chw", L".hxs", L".iso", L".udf",
    L".wim", L".xar", L".msi", L".msp", L".xz", L".bz2", L".bzip2",
    L".gz", L".gzip", L".tar", L".tgz", L".tbz", L".tbz2", L".txz",
    L".taz", L".tlz", L".tzst", L".z", L".lz", L".lzma", L".lzma86",
    L".cpio", L".cramfs", L".dmg", L".ext", L".fat", L".gpt", L".hfs",
    L".ihex", L".mbr", L".nsis", L".ntfs", L".qcow2", L".rpm",
    L".squashfs", L".vdi", L".vhd", L".vhdx", L".vmdk", L".zst"
  };
  for (unsigned i = 0; i < Z7_ARRAY_SIZE(kExtensions); ++i)
    if (extension.IsEqualTo_NoCase(kExtensions[i]))
      return true;
  return false;
}

static void OpenEasyExtractFolder(const UString &folder)
{
  const DWORD attrib = ::GetFileAttributesW(folder);
  if (attrib != INVALID_FILE_ATTRIBUTES && (attrib & FILE_ATTRIBUTE_DIRECTORY) != 0)
    ::ShellExecuteW(NULL, L"open", folder, NULL, NULL, SW_SHOWNORMAL);
}

void CPanel::EasyExtract()
{
  UStringVector paths;
  if (!_parentFolders.IsEmpty())
  {
    const UString &archivePath = _parentFolders[0].VirtualPath;
    const DWORD attrib = ::GetFileAttributesW(archivePath);
    if (attrib != INVALID_FILE_ATTRIBUTES && (attrib & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
      paths.Add(archivePath);
      EasyExtractFiles(paths);
      return;
    }
    MessageBox_Error_LangID(IDS_SELECT_FILES);
    return;
  }
  CRecordVector<UInt32> indices;
  Get_ItemIndices_Operated(indices);
  if (indices.IsEmpty())
  {
    MessageBox_Error_LangID(IDS_SELECT_FILES);
    return;
  }
  UStringVector allPaths;
  GetFilePaths(indices, allPaths);
  FOR_VECTOR (i, allPaths)
  {
    const UString &path = allPaths[i];
    const DWORD attrib = ::GetFileAttributesW(path);
    if (attrib == INVALID_FILE_ATTRIBUTES || (attrib & FILE_ATTRIBUTE_DIRECTORY) != 0)
      continue;
    if (IsEasyExtractArchive(path))
      paths.Add(path);
  }
  if (paths.IsEmpty())
  {
    MessageBox_Error_LangID(IDS_SELECT_FILES);
    return;
  }
  EasyExtractFiles(paths);
}

void CPanel::EasyExtractFiles(const UStringVector &paths)
{
  if (paths.IsEmpty()) return;
  UString archiveFolder = paths[0];
  archiveFolder.DeleteFrom((unsigned)(archiveFolder.ReverseFind_PathSepar() + 1));
  UString outFolder = archiveFolder;
  if (paths.Size() == 1)
    outFolder += GetSubFolderNameForExtract2(GetEasyExtractFileName(paths[0]));
  else
    outFolder.Add_Char('*');
  outFolder.Add_PathSepar();

  CCopyDialog dialog;
  dialog.Title = L"Easy Extract";
  dialog.Static = L"Extract to:";
  dialog.Value = outFolder;
  dialog.ShowOpenOption = true;
  dialog.OpenAfter = true;
  dialog.OpenOptionText = L"Open extracted folder when done";
  dialog.Info = L"Archives to extract:";
  const unsigned maxLines = 8;
  FOR_VECTOR (i, paths)
  {
    if (i == maxLines) { dialog.Info.Add_LF(); dialog.Info += L"..."; break; }
    dialog.Info.Add_LF(); dialog.Info += GetEasyExtractFileName(paths[i]);
  }
  if (paths.Size() > 1)
  {
    dialog.Info.Add_LF(); dialog.Info.Add_LF();
    dialog.Info += L"The * character is replaced by each archive name.";
  }
  if (dialog.Create(_mainWindow) != IDOK) return;
  UString destination = dialog.Value;
  if (destination.IsEmpty()) { MessageBox_Error_LangID(IDS_SELECT_FILES); return; }
  NFile::NName::NormalizeDirPathPrefix(destination);
  CContextMenuInfo ci; ci.Load();
  ::ExtractArchives(paths, destination, false, false, ci.WriteZone, true);
  if (dialog.OpenAfter)
  {
    bool hasWildcard = false;
    for (unsigned i = 0; i < destination.Len(); ++i)
      if (destination[i] == L'*') hasWildcard = true;
    if (hasWildcard)
    {
      FOR_VECTOR (i, paths)
      {
        UString folder;
        const UString archiveName = GetSubFolderNameForExtract2(GetEasyExtractFileName(paths[i]));
        for (unsigned j = 0; j < destination.Len(); ++j)
          if (destination[j] == L'*') folder += archiveName;
          else folder += destination[j];
        NFile::NName::NormalizeDirPathPrefix(folder);
        OpenEasyExtractFolder(folder);
      }
    }
    else OpenEasyExtractFolder(destination);
  }
  if (IsFSFolder()) RefreshListCtrl();
}

/*
static void AddValuePair(UINT resourceID, UInt64 value, UString &s)
{
  AddLangString(s, resourceID);
  char sz[32];
  s += ": ";
  ConvertUInt64ToString(value, sz);
  s += sz;
  s.Add_LF();
}

// now we don't need CThreadTest, since now we call CopyTo for "test command

class CThreadTest: public CProgressThreadVirt
{
  HRESULT ProcessVirt();
public:
  CRecordVector<UInt32> Indices;
  CExtractCallbackImp *ExtractCallbackSpec;
  CMyComPtr<IFolderArchiveExtractCallback> ExtractCallback;
  CMyComPtr<IArchiveFolder> ArchiveFolder;
};

HRESULT CThreadTest::ProcessVirt()
{
  RINOK(ArchiveFolder->Extract(&Indices[0], Indices.Size(),
      true, // includeAltStreams
      false, // replaceAltStreamColon
      NExtract::NPathMode::kFullPathnames,
      NExtract::NOverwriteMode::kAskBefore,
      NULL, // path
      BoolToInt(true), // testMode
      ExtractCallback));
  if (ExtractCallbackSpec->IsOK())
  {
    UString s;
    AddValuePair(IDS_PROP_FOLDERS, ExtractCallbackSpec->NumFolders, s);
    AddValuePair(IDS_PROP_FILES, ExtractCallbackSpec->NumFiles, s);
    // AddValuePair(IDS_PROP_SIZE, ExtractCallbackSpec->UnpackSize, s);
    // AddSizePair(IDS_COMPRESSED_COLON, Stat.PackSize, s);
    s.Add_LF();
    AddLangString(s, IDS_MESSAGE_NO_ERRORS);
    FinalMessage.OkMessage.Message = s;
  }
  return S_OK;
}

static void AddSizePair(UInt32 langID, UInt64 value, UString &s)
{
  char sz[32];
  AddLangString(s, langID);
  s += L' ';
  ConvertUInt64ToString(value, sz);
  s += sz;
  ConvertUInt64ToString(value >> 20, sz);
  s += " (";
  s += sz;
  s += " MB)";
  s.Add_LF();
}
*/

void CPanel::TestArchives()
{
  CRecordVector<UInt32> indices;
  Get_ItemIndices_OperSmart(indices);
  CMyComPtr<IArchiveFolder> archiveFolder;
  _folder.QueryInterface(IID_IArchiveFolder, &archiveFolder);
  if (archiveFolder)
  {
    CCopyToOptions options;
    options.streamMode = true;
    options.showErrorMessages = true;
    options.testMode = true;

    UStringVector messages;
    HRESULT res = CopyTo(options, indices, &messages);
    if (res != S_OK)
    {
      if (res != E_ABORT)
        MessageBox_Error_HRESULT(res);
    }
    return;

    /*
    {
    CThreadTest extracter;

    extracter.ArchiveFolder = archiveFolder;
    extracter.ExtractCallbackSpec = new CExtractCallbackImp;
    extracter.ExtractCallback = extracter.ExtractCallbackSpec;
    extracter.ExtractCallbackSpec->ProgressDialog = &extracter.ProgressDialog;
    if (!_parentFolders.IsEmpty())
    {
      const CFolderLink &fl = _parentFolders.Back();
      extracter.ExtractCallbackSpec->PasswordIsDefined = fl.UsePassword;
      extracter.ExtractCallbackSpec->Password = fl.Password;
    }

    if (indices.IsEmpty())
      return;

    extracter.Indices = indices;
    
    const UString title = LangString(IDS_PROGRESS_TESTING);
    
    extracter.ProgressDialog.CompressingMode = false;
    extracter.ProgressDialog.MainWindow = GetParent();
    extracter.ProgressDialog.MainTitle = "7-Zip"; // LangString(IDS_APP_TITLE);
    extracter.ProgressDialog.MainAddTitle = title + L' ';
    
    extracter.ExtractCallbackSpec->OverwriteMode = NExtract::NOverwriteMode::kAskBefore;
    extracter.ExtractCallbackSpec->Init();
    
    if (extracter.Create(title, GetParent()) != S_OK)
      return;
    
    }
    RefreshTitleAlways();
    return;
    */
  }

  if (!IsFSFolder())
  {
    MessageBox_Error_UnsupportOperation();
    return;
  }
  UStringVector paths;
  GetFilePaths(indices, paths);
  if (paths.IsEmpty())
  {
    MessageBox_Error_LangID(IDS_SELECT_FILES);
    return;
  }
  ::TestArchives(paths);
}

LRESULT CALLBACK CPanel::ListNotifySubclass(
  HWND hWnd,
  UINT uMsg,
  WPARAM wParam,
  LPARAM lParam,
  UINT_PTR uIdSubclass,
  DWORD_PTR dwRefData
)
{
  auto* pPanelData = reinterpret_cast<CPanel*>(dwRefData);

  switch (uMsg)
  {
    case WM_NCDESTROY:
    {
      ::RemoveWindowSubclass(hWnd, CPanel::ListNotifySubclass, uIdSubclass);
      break;
    }

    case WM_NOTIFY:
    {
      if (!dmlib::isEnabled()
        || (!pPanelData->_mySelectMode
          && (!pPanelData->_markDeletedItems
            || !pPanelData->_thereAreDeletedItems)))
      {
        break;
      }

      auto* lplvcd = reinterpret_cast<LPNMLVCUSTOMDRAW>(lParam);
      if (lplvcd->nmcd.hdr.hwndFrom != static_cast<HWND>(pPanelData->_listView)
        || lplvcd->nmcd.hdr.code != NM_CUSTOMDRAW)
      {
        break;
      }

      switch (lplvcd->nmcd.dwDrawStage)
      {
        case CDDS_PREPAINT:
        {
          return CDRF_NOTIFYITEMDRAW | ::DefSubclassProc(hWnd, uMsg, wParam, lParam);
        }

        case CDDS_ITEMPREPAINT:
        {
          const auto resVal = ::DefSubclassProc(hWnd, uMsg, wParam, lParam);
          const auto realIndex = static_cast<unsigned>(lplvcd->nmcd.lItemlParam);
          lplvcd->clrTextBk = pPanelData->_listView.GetBkColor();
          if (pPanelData->_mySelectMode
              && realIndex != kParentIndex
              && pPanelData->_selectedStatusVector[realIndex])
          {
            lplvcd->clrTextBk = dmlib::getHeaderHotBackgroundColor();
          }

          if (pPanelData->_markDeletedItems
            && pPanelData->_thereAreDeletedItems
            && pPanelData->IsItem_Deleted(realIndex))
          {
            lplvcd->clrText = dmlib::getLinkTextColor();
          }
          return resVal;
        }

        default:
        {
          break;
        }
      }
      break;
    }

    default:
    {
      break;
    }
  }
  return ::DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

void CPanel::setSubclassListNotify()
{
  static constexpr UINT_PTR uIdSubclass = 42;
  if (::GetWindowSubclass(_window, ListNotifySubclass, uIdSubclass, nullptr) == FALSE)
  {
    ::SetWindowSubclass(_window, ListNotifySubclass, uIdSubclass, reinterpret_cast<DWORD_PTR>(this));
  }
}

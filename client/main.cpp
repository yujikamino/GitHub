/*
 * remote_desktop - Windows C++ client for Mac remote desktop server
 *
 * Build (MSVC + Windows SDK, no external dependencies):
 *   cmake -B build -G "Visual Studio 17 2022"
 *   cmake --build build --config Release
 *
 * Required Windows SDK libraries (all built-in):
 *   winhttp, windowscodecs, gdi32, user32, ole32, shlwapi
 */

#define UNICODE
#define _UNICODE
#define WINVER        0x0A00
#define _WIN32_WINNT  0x0A00

#include <windows.h>
#include <winhttp.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <ole2.h>

#include <string>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cstdio>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")

// ---------------------------------------------------------------------------
// Custom window messages
// ---------------------------------------------------------------------------
#define WM_FRAME_READY   (WM_APP + 1) // wParam = HGLOBAL (JPEG bytes), lParam = size
#define WM_CONNECTED     (WM_APP + 2) // authenticated OK
#define WM_DISCONNECTED  (WM_APP + 3) // connection lost
#define WM_STATUS_MSG    (WM_APP + 4) // wParam = HGLOBAL (wchar_t* msg, caller frees)

// Control IDs
#define IDC_IP_EDIT      101
#define IDC_PORT_EDIT    102
#define IDC_PIN_EDIT     103
#define IDC_CONNECT_BTN  104
#define IDC_STATUS_TEXT  105

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------
static HWND g_hwnd          = nullptr;
static HINTERNET g_hSession = nullptr;
static HINTERNET g_hConnect = nullptr;
static HINTERNET g_hWS      = nullptr;
static HBITMAP   g_hBitmap  = nullptr;
static CRITICAL_SECTION g_csBitmap;
static bool g_connected       = false;
static bool g_settingClipboard = false;
static std::wstring g_lastReceivedClip;

// Remote screen logical dimensions (received from server)
static int g_remoteW = 1920;
static int g_remoteH = 1080;

// Connect-form child windows
static HWND g_hIpEdit     = nullptr;
static HWND g_hPortEdit   = nullptr;
static HWND g_hPinEdit    = nullptr;
static HWND g_hConnectBtn = nullptr;
static HWND g_hStatusText = nullptr;

// Connection parameters (set before receive thread starts)
static wchar_t g_serverHost[256] = {};
static INTERNET_PORT g_serverPort = 3000;
static char g_pin[64] = {};

// WIC factory (initialised once in WinMain)
static IWICImagingFactory* g_pWIC = nullptr;

// ---------------------------------------------------------------------------
// JSON helpers  (minimal, no external lib)
// ---------------------------------------------------------------------------

// Extract the string value for a key in a flat JSON object.
// Returns empty string if key not found.
static std::string JsonGetString(const std::string& json, const char* key)
{
    std::string k = std::string("\"") + key + "\"";
    auto pos = json.find(k);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + k.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return {};
    auto end = json.find('"', pos + 1);
    if (end == std::string::npos) return {};
    return json.substr(pos + 1, end - pos - 1);
}

// Extract an integer value for a key.
static int JsonGetInt(const std::string& json, const char* key, int def = 0)
{
    std::string k = std::string("\"") + key + "\"";
    auto pos = json.find(k);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + k.size());
    if (pos == std::string::npos) return def;
    while (pos < json.size() && (json[pos] == ':' || json[pos] == ' ')) ++pos;
    if (pos >= json.size()) return def;
    return std::stoi(json.substr(pos));
}

// Build a simple JSON text message (single-level, string values only).
// Example: JsonBuild({{"type","mousemove"},{"x","0.5"},{"y","0.3"}})
static std::string JsonBuild(std::initializer_list<std::pair<const char*, std::string>> fields)
{
    std::string out = "{";
    bool first = true;
    for (auto& [k, v] : fields) {
        if (!first) out += ',';
        first = false;
        out += '"'; out += k; out += "\":\""; out += v; out += '"';
    }
    out += '}';
    return out;
}

// ---------------------------------------------------------------------------
// WebSocket send (thread-safe via critical section)
// ---------------------------------------------------------------------------
static CRITICAL_SECTION g_csSend;

static bool WsSendText(const std::string& msg)
{
    if (!g_hWS) return false;
    EnterCriticalSection(&g_csSend);
    DWORD written = 0;
    DWORD r = WinHttpWebSocketSend(g_hWS,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        (PVOID)msg.data(), (DWORD)msg.size());
    LeaveCriticalSection(&g_csSend);
    return r == ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------
// VK code → key name string  (matches server.js KEY_MAP expectations)
// ---------------------------------------------------------------------------
static std::string VkToKeyName(WPARAM vk)
{
    switch (vk) {
        case VK_RETURN:  return "Enter";
        case VK_BACK:    return "Backspace";
        case VK_DELETE:  return "Delete";
        case VK_TAB:     return "Tab";
        case VK_ESCAPE:  return "Escape";
        case VK_SPACE:   return " ";
        case VK_UP:      return "ArrowUp";
        case VK_DOWN:    return "ArrowDown";
        case VK_LEFT:    return "ArrowLeft";
        case VK_RIGHT:   return "ArrowRight";
        case VK_HOME:    return "Home";
        case VK_END:     return "End";
        case VK_PRIOR:   return "PageUp";
        case VK_NEXT:    return "PageDown";
        case VK_INSERT:  return "Insert";
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:     return "Shift";
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return "Control";
        case VK_MENU:  case VK_LMENU:  case VK_RMENU:      return "Alt";
        case VK_LWIN:  case VK_RWIN:                        return "Meta";
        case VK_F1:  return "F1";  case VK_F2:  return "F2";
        case VK_F3:  return "F3";  case VK_F4:  return "F4";
        case VK_F5:  return "F5";  case VK_F6:  return "F6";
        case VK_F7:  return "F7";  case VK_F8:  return "F8";
        case VK_F9:  return "F9";  case VK_F10: return "F10";
        case VK_F11: return "F11"; case VK_F12: return "F12";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_COMMA:  return ",";
        case VK_OEM_MINUS:  return "-";
        case VK_OEM_PLUS:   return "=";
        default: break;
    }
    if (vk >= 'A' && vk <= 'Z') {
        char c[2] = { (char)('a' + (vk - 'A')), 0 };
        return std::string(c);
    }
    if (vk >= '0' && vk <= '9') {
        char c[2] = { (char)vk, 0 };
        return std::string(c);
    }
    return {};
}

// ---------------------------------------------------------------------------
// JPEG → HBITMAP  (using WIC, no external library)
// ---------------------------------------------------------------------------
static HBITMAP DecodeJpeg(const BYTE* data, DWORD size)
{
    if (!g_pWIC || !data || size == 0) return nullptr;

    IStream* pStream = SHCreateMemStream(data, size);
    if (!pStream) return nullptr;

    IWICBitmapDecoder* pDecoder = nullptr;
    HRESULT hr = g_pWIC->CreateDecoderFromStream(
        pStream, nullptr, WICDecodeMetadataCacheOnDemand, &pDecoder);
    pStream->Release();
    if (FAILED(hr) || !pDecoder) return nullptr;

    IWICBitmapFrameDecode* pFrame = nullptr;
    hr = pDecoder->GetFrame(0, &pFrame);
    pDecoder->Release();
    if (FAILED(hr) || !pFrame) return nullptr;

    IWICFormatConverter* pConv = nullptr;
    hr = g_pWIC->CreateFormatConverter(&pConv);
    if (FAILED(hr)) { pFrame->Release(); return nullptr; }

    hr = pConv->Initialize(pFrame,
        GUID_WICPixelFormat24bppBGR,      // 24-bit BGR — compatible with GDI
        WICBitmapDitherTypeNone,
        nullptr, 0.0,
        WICBitmapPaletteTypeCustom);
    pFrame->Release();
    if (FAILED(hr)) { pConv->Release(); return nullptr; }

    UINT w = 0, h = 0;
    pConv->GetSize(&w, &h);
    if (w == 0 || h == 0) { pConv->Release(); return nullptr; }

    // Create a top-down DIB section
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = (LONG)w;
    bmi.bmiHeader.biHeight      = -(LONG)h; // negative = top-down
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 24;
    bmi.bmiHeader.biCompression = BI_RGB;

    BYTE* pBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, (void**)&pBits, nullptr, 0);
    if (!hBmp || !pBits) { pConv->Release(); return nullptr; }

    // Row stride must be DWORD-aligned
    UINT stride = (w * 3 + 3) & ~3u;
    pConv->CopyPixels(nullptr, stride, stride * h, pBits);
    pConv->Release();

    return hBmp;
}

// ---------------------------------------------------------------------------
// Set Windows clipboard text (UTF-16)
// ---------------------------------------------------------------------------
static void SetClipboardText(const std::wstring& text)
{
    if (!OpenClipboard(g_hwnd)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        wchar_t* p = (wchar_t*)GlobalLock(hMem);
        if (p) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(hMem);
        }
        SetClipboardData(CF_UNICODETEXT, hMem);
    }
    CloseClipboard();
}

// ---------------------------------------------------------------------------
// Get Windows clipboard text (UTF-16)
// ---------------------------------------------------------------------------
static std::wstring GetClipboardText()
{
    if (!OpenClipboard(nullptr)) return {};
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    std::wstring result;
    if (h) {
        wchar_t* p = (wchar_t*)GlobalLock(h);
        if (p) { result = p; GlobalUnlock(h); }
    }
    CloseClipboard();
    return result;
}

// ---------------------------------------------------------------------------
// UTF-16 ↔ UTF-8 helpers
// ---------------------------------------------------------------------------
static std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                        s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// ---------------------------------------------------------------------------
// Handle a text message received from the server
// ---------------------------------------------------------------------------
static void HandleTextMessage(const std::string& json)
{
    std::string type = JsonGetString(json, "type");

    if (type == "auth_ok") {
        PostMessage(g_hwnd, WM_CONNECTED, 0, 0);
        return;
    }
    if (type == "auth_fail") {
        HGLOBAL hMsg = GlobalAlloc(GMEM_MOVEABLE, 64 * sizeof(wchar_t));
        if (hMsg) {
            wchar_t* p = (wchar_t*)GlobalLock(hMsg);
            if (p) wcscpy_s(p, 64, L"Wrong PIN. Please retry.");
            GlobalUnlock(hMsg);
        }
        PostMessage(g_hwnd, WM_STATUS_MSG, (WPARAM)hMsg, 0);
        PostMessage(g_hwnd, WM_DISCONNECTED, 0, 0);
        return;
    }
    if (type == "screen_size") {
        g_remoteW = JsonGetInt(json, "width",  1920);
        g_remoteH = JsonGetInt(json, "height", 1080);
        return;
    }
    if (type == "clipboard") {
        std::string text = JsonGetString(json, "text");
        std::wstring wtext = Utf8ToWide(text);
        if (wtext != g_lastReceivedClip) {
            g_lastReceivedClip = wtext;
            g_settingClipboard = true;
            SetClipboardText(wtext);
            g_settingClipboard = false;
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// Receive thread  (blocks on WinHttpWebSocketReceive)
// ---------------------------------------------------------------------------
struct ConnectParams {
    wchar_t host[256];
    INTERNET_PORT port;
    char pin[64];
};

static DWORD WINAPI ReceiveThread(LPVOID param)
{
    // Connection is already established; g_hWS is valid.
    // Send authentication message.
    std::string authMsg = JsonBuild({{"type", "auth"}, {"pin", std::string(g_pin)}});
    WsSendText(authMsg);

    // Receive loop
    std::vector<BYTE> frameBuf;
    const DWORD CHUNK = 131072; // 128 KB per receive call
    frameBuf.reserve(CHUNK);

    std::vector<BYTE> chunk(CHUNK);

    while (true) {
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType;
        DWORD err = WinHttpWebSocketReceive(
            g_hWS, chunk.data(), (DWORD)chunk.size(), &bytesRead, &bufType);

        if (err != ERROR_SUCCESS) break; // connection closed or error

        if (bytesRead > 0) {
            frameBuf.insert(frameBuf.end(), chunk.data(), chunk.data() + bytesRead);
        }

        bool complete = (bufType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE ||
                         bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE   ||
                         bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE);

        if (!complete) continue; // partial frame, keep accumulating

        if (bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;

        if (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
            std::string json(frameBuf.begin(), frameBuf.end());
            frameBuf.clear();
            HandleTextMessage(json);
            continue;
        }

        // Binary message = JPEG frame
        if (!frameBuf.empty()) {
            DWORD jpegSize = (DWORD)frameBuf.size();
            HGLOBAL hJpeg = GlobalAlloc(GMEM_MOVEABLE, jpegSize);
            if (hJpeg) {
                void* p = GlobalLock(hJpeg);
                if (p) {
                    memcpy(p, frameBuf.data(), jpegSize);
                    GlobalUnlock(hJpeg);
                    PostMessage(g_hwnd, WM_FRAME_READY, (WPARAM)hJpeg, (LPARAM)jpegSize);
                } else {
                    GlobalFree(hJpeg);
                }
            }
            frameBuf.clear();
        }
    }

    PostMessage(g_hwnd, WM_DISCONNECTED, 0, 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Connect thread  (runs WinHTTP upgrade, then starts ReceiveThread)
// ---------------------------------------------------------------------------
static DWORD WINAPI ConnectThread(LPVOID /*param*/)
{
    auto PostStatus = [](const wchar_t* msg) {
        size_t n = (wcslen(msg) + 1) * sizeof(wchar_t);
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
        if (h) {
            wchar_t* p = (wchar_t*)GlobalLock(h);
            if (p) { memcpy(p, msg, n); GlobalUnlock(h); }
            PostMessage(g_hwnd, WM_STATUS_MSG, (WPARAM)h, 0);
        }
    };

    PostStatus(L"Connecting...");

    g_hSession = WinHttpOpen(L"RemoteDesktop/1.0",
                             WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                             WINHTTP_NO_PROXY_NAME,
                             WINHTTP_NO_PROXY_BYPASS, 0);
    if (!g_hSession) { PostStatus(L"Error: WinHttpOpen failed"); goto fail; }

    g_hConnect = WinHttpConnect(g_hSession, g_serverHost, g_serverPort, 0);
    if (!g_hConnect) { PostStatus(L"Error: Cannot reach server"); goto fail; }

    {
        HINTERNET hReq = WinHttpOpenRequest(g_hConnect, L"GET", L"/ws",
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (!hReq) { PostStatus(L"Error: WinHttpOpenRequest failed"); goto fail; }

        if (!WinHttpSetOption(hReq, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
                              nullptr, 0)) {
            WinHttpCloseHandle(hReq);
            PostStatus(L"Error: WebSocket upgrade option failed");
            goto fail;
        }

        if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                nullptr, 0, 0, 0)) {
            WinHttpCloseHandle(hReq);
            PostStatus(L"Error: Send request failed");
            goto fail;
        }

        if (!WinHttpReceiveResponse(hReq, nullptr)) {
            WinHttpCloseHandle(hReq);
            PostStatus(L"Error: No response from server");
            goto fail;
        }

        g_hWS = WinHttpWebSocketCompleteUpgrade(hReq, nullptr);
        WinHttpCloseHandle(hReq);

        if (!g_hWS) {
            PostStatus(L"Error: WebSocket upgrade failed (check server is running)");
            goto fail;
        }
    }

    PostStatus(L"Authenticating...");
    {
        HANDLE hThread = CreateThread(nullptr, 0, ReceiveThread, nullptr, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    }
    return 0;

fail:
    PostMessage(g_hwnd, WM_DISCONNECTED, 0, 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Show / hide connect form controls
// ---------------------------------------------------------------------------
static void ShowConnectForm(bool visible)
{
    int cmd = visible ? SW_SHOW : SW_HIDE;
    ShowWindow(g_hIpEdit,     cmd);
    ShowWindow(g_hPortEdit,   cmd);
    ShowWindow(g_hPinEdit,    cmd);
    ShowWindow(g_hConnectBtn, cmd);
    ShowWindow(g_hStatusText, cmd);
    // Show/hide static labels (their IDs are not stored, use GetDlgItem)
    for (int id = 110; id <= 113; ++id) {
        HWND h = GetDlgItem(g_hwnd, id);
        if (h) ShowWindow(h, cmd);
    }
}

// ---------------------------------------------------------------------------
// WndProc
// ---------------------------------------------------------------------------
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    // -----------------------------------------------------------------------
    case WM_CREATE: {
        InitializeCriticalSection(&g_csBitmap);
        InitializeCriticalSection(&g_csSend);

        int cx = 480, cy = 30, lw = 90, ew = 220, gap = 10, top = 80;

        // Row 1: Server IP
        CreateWindowEx(0, L"STATIC", L"Server IP:", WS_CHILD | WS_VISIBLE,
                       40, top, lw, cy, hwnd, (HMENU)110, nullptr, nullptr);
        g_hIpEdit = CreateWindowEx(WS_EX_CLIENTEDGE, L"EDIT", L"",
                       WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                       40 + lw + gap, top, ew, cy, hwnd, (HMENU)IDC_IP_EDIT, nullptr, nullptr);

        // Row 2: Port
        CreateWindowEx(0, L"STATIC", L"Port:", WS_CHILD | WS_VISIBLE,
                       40, top + 40, lw, cy, hwnd, (HMENU)111, nullptr, nullptr);
        g_hPortEdit = CreateWindowEx(WS_EX_CLIENTEDGE, L"EDIT", L"3000",
                       WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_NUMBER,
                       40 + lw + gap, top + 40, 80, cy, hwnd, (HMENU)IDC_PORT_EDIT, nullptr, nullptr);

        // Row 3: PIN
        CreateWindowEx(0, L"STATIC", L"PIN:", WS_CHILD | WS_VISIBLE,
                       40, top + 80, lw, cy, hwnd, (HMENU)112, nullptr, nullptr);
        g_hPinEdit = CreateWindowEx(WS_EX_CLIENTEDGE, L"EDIT", L"",
                       WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_PASSWORD,
                       40 + lw + gap, top + 80, 150, cy, hwnd, (HMENU)IDC_PIN_EDIT, nullptr, nullptr);

        // Row 4: Connect button + status
        g_hConnectBtn = CreateWindowEx(0, L"BUTTON", L"Connect",
                       WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                       40, top + 130, 120, 34, hwnd, (HMENU)IDC_CONNECT_BTN, nullptr, nullptr);
        g_hStatusText = CreateWindowEx(0, L"STATIC", L"Enter server details above.",
                       WS_CHILD | WS_VISIBLE | SS_LEFT,
                       40, top + 180, 500, cy, hwnd, (HMENU)IDC_STATUS_TEXT, nullptr, nullptr);

        // Subtitle
        CreateWindowEx(0, L"STATIC", L"Remote Desktop - Windows \u2192 Mac",
                       WS_CHILD | WS_VISIBLE | SS_CENTER,
                       0, 20, 640, 40, hwnd, (HMENU)113, nullptr, nullptr);

        SetFocus(g_hIpEdit);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_CONNECT_BTN && !g_connected) {
            // Read IP
            GetWindowText(g_hIpEdit, g_serverHost, 256);
            if (wcslen(g_serverHost) == 0) {
                SetWindowText(g_hStatusText, L"Please enter the server IP address.");
                break;
            }
            // Read port
            wchar_t portBuf[16] = {};
            GetWindowText(g_hPortEdit, portBuf, 16);
            g_serverPort = (INTERNET_PORT)_wtoi(portBuf);
            if (g_serverPort == 0) g_serverPort = 3000;
            // Read PIN (ANSI)
            wchar_t pinW[64] = {};
            GetWindowText(g_hPinEdit, pinW, 64);
            WideCharToMultiByte(CP_UTF8, 0, pinW, -1, g_pin, 64, nullptr, nullptr);

            EnableWindow(g_hConnectBtn, FALSE);
            HANDLE hThread = CreateThread(nullptr, 0, ConnectThread, nullptr, 0, nullptr);
            if (hThread) CloseHandle(hThread);
        }
        return 0;

    // -----------------------------------------------------------------------
    case WM_STATUS_MSG: {
        wchar_t* msg2 = (wchar_t*)GlobalLock((HGLOBAL)wParam);
        if (msg2) {
            SetWindowText(g_hStatusText, msg2);
            GlobalUnlock((HGLOBAL)wParam);
        }
        GlobalFree((HGLOBAL)wParam);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_CONNECTED: {
        g_connected = true;
        ShowConnectForm(false);
        // Update title
        wchar_t title[512];
        swprintf_s(title, L"Remote Desktop \u2014 %ls:%d", g_serverHost, (int)g_serverPort);
        SetWindowText(hwnd, title);
        // Start clipboard monitoring
        AddClipboardFormatListener(hwnd);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_DISCONNECTED: {
        if (g_connected) {
            RemoveClipboardFormatListener(hwnd);
        }
        g_connected = false;
        if (g_hWS) { WinHttpWebSocketClose(g_hWS, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0); WinHttpCloseHandle(g_hWS); g_hWS = nullptr; }
        if (g_hConnect) { WinHttpCloseHandle(g_hConnect); g_hConnect = nullptr; }
        if (g_hSession) { WinHttpCloseHandle(g_hSession); g_hSession = nullptr; }
        // Destroy bitmap
        EnterCriticalSection(&g_csBitmap);
        if (g_hBitmap) { DeleteObject(g_hBitmap); g_hBitmap = nullptr; }
        LeaveCriticalSection(&g_csBitmap);

        SetWindowText(hwnd, L"Remote Desktop");
        ShowConnectForm(true);
        EnableWindow(g_hConnectBtn, TRUE);
        SetWindowText(g_hStatusText, L"Disconnected. Check server and retry.");
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_FRAME_READY: {
        HGLOBAL hJpeg = (HGLOBAL)wParam;
        DWORD jpegSize = (DWORD)lParam;
        BYTE* pJpeg = (BYTE*)GlobalLock(hJpeg);
        if (pJpeg) {
            HBITMAP hNew = DecodeJpeg(pJpeg, jpegSize);
            GlobalUnlock(hJpeg);
            if (hNew) {
                EnterCriticalSection(&g_csBitmap);
                if (g_hBitmap) DeleteObject(g_hBitmap);
                g_hBitmap = hNew;
                LeaveCriticalSection(&g_csBitmap);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        GlobalFree(hJpeg);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);

        EnterCriticalSection(&g_csBitmap);
        HBITMAP hBmp = g_hBitmap;
        // Create a copy reference — safe because we hold the lock
        if (hBmp && g_connected) {
            HDC hdcMem = CreateCompatibleDC(hdc);
            HBITMAP hOld = (HBITMAP)SelectObject(hdcMem, hBmp);
            BITMAP bm; GetObject(hBmp, sizeof(bm), &bm);
            SetStretchBltMode(hdc, HALFTONE);
            StretchBlt(hdc, 0, 0, rc.right, rc.bottom,
                       hdcMem, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
            SelectObject(hdcMem, hOld);
            DeleteDC(hdcMem);
        } else {
            // Show a dark background with centred instruction text
            HBRUSH hBg = CreateSolidBrush(RGB(30, 30, 30));
            FillRect(hdc, &rc, hBg);
            DeleteObject(hBg);
        }
        LeaveCriticalSection(&g_csBitmap);

        EndPaint(hwnd, &ps);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_MOUSEMOVE: {
        if (!g_connected) break;
        RECT rc; GetClientRect(hwnd, &rc);
        if (rc.right <= 0 || rc.bottom <= 0) break;
        double relX = (double)LOWORD(lParam) / rc.right;
        double relY = (double)HIWORD(lParam) / rc.bottom;
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "{\"type\":\"mousemove\",\"x\":%.6f,\"y\":%.6f}", relX, relY);
        WsSendText(buf);
        return 0;
    }

    case WM_LBUTTONDOWN:
        if (g_connected) { SetCapture(hwnd); WsSendText("{\"type\":\"mousedown\",\"button\":\"left\"}"); }
        return 0;
    case WM_LBUTTONUP:
        if (g_connected) { ReleaseCapture(); WsSendText("{\"type\":\"mouseup\",\"button\":\"left\"}"); }
        return 0;
    case WM_RBUTTONDOWN:
        if (g_connected) WsSendText("{\"type\":\"mousedown\",\"button\":\"right\"}");
        return 0;
    case WM_RBUTTONUP:
        if (g_connected) WsSendText("{\"type\":\"mouseup\",\"button\":\"right\"}");
        return 0;
    case WM_MBUTTONDOWN:
        if (g_connected) WsSendText("{\"type\":\"mousedown\",\"button\":\"middle\"}");
        return 0;
    case WM_MBUTTONUP:
        if (g_connected) WsSendText("{\"type\":\"mouseup\",\"button\":\"middle\"}");
        return 0;

    case WM_MOUSEWHEEL: {
        if (!g_connected) break;
        int delta = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
        char buf[64];
        snprintf(buf, sizeof(buf),
                 "{\"type\":\"scroll\",\"dx\":0,\"dy\":%d}", delta);
        WsSendText(buf);
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (!g_connected) break;
        std::string key = VkToKeyName(wParam);
        if (!key.empty()) {
            // Escape single quotes / backslashes in key name for JSON safety
            std::string json = "{\"type\":\"keydown\",\"key\":\"" + key + "\"}";
            WsSendText(json);
        }
        // Suppress Alt+F4 and other system shortcuts from closing the window
        if (msg == WM_SYSKEYDOWN) return 0;
        break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        if (!g_connected) break;
        std::string key = VkToKeyName(wParam);
        if (!key.empty()) {
            std::string json = "{\"type\":\"keyup\",\"key\":\"" + key + "\"}";
            WsSendText(json);
        }
        if (msg == WM_SYSKEYUP) return 0;
        break;
    }

    // -----------------------------------------------------------------------
    case WM_CLIPBOARDUPDATE: {
        if (!g_connected || g_settingClipboard) break;
        std::wstring text = GetClipboardText();
        if (!text.empty() && text != g_lastReceivedClip) {
            std::string utf8 = WideToUtf8(text);
            // Escape special characters in JSON string
            std::string escaped;
            for (char c : utf8) {
                if (c == '"')  { escaped += "\\\""; }
                else if (c == '\\') { escaped += "\\\\"; }
                else if (c == '\n') { escaped += "\\n"; }
                else if (c == '\r') { escaped += "\\r"; }
                else if (c == '\t') { escaped += "\\t"; }
                else                { escaped += c; }
            }
            std::string json = "{\"type\":\"clipboard\",\"text\":\"" + escaped + "\"}";
            WsSendText(json);
        }
        return 0;
    }

    // -----------------------------------------------------------------------
    case WM_DESTROY:
        if (g_connected) RemoveClipboardFormatListener(hwnd);
        if (g_hWS) {
            WinHttpWebSocketClose(g_hWS, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(g_hWS); g_hWS = nullptr;
        }
        if (g_hConnect) { WinHttpCloseHandle(g_hConnect); g_hConnect = nullptr; }
        if (g_hSession) { WinHttpCloseHandle(g_hSession); g_hSession = nullptr; }
        EnterCriticalSection(&g_csBitmap);
        if (g_hBitmap) { DeleteObject(g_hBitmap); g_hBitmap = nullptr; }
        LeaveCriticalSection(&g_csBitmap);
        DeleteCriticalSection(&g_csBitmap);
        DeleteCriticalSection(&g_csSend);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// WinMain
// ---------------------------------------------------------------------------
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nCmdShow)
{
    // Initialise COM (required for WIC)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Create WIC factory
    CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                     CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_pWIC));

    // Register window class
    WNDCLASSEX wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"RemoteDesktopClient";
    wc.hIcon         = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassEx(&wc);

    // Create main window
    g_hwnd = CreateWindowEx(
        0, L"RemoteDesktopClient", L"Remote Desktop",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1280, 760,
        nullptr, nullptr, hInst, nullptr);

    if (!g_hwnd) return 1;

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    // Message loop
    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
        // Allow Tab to move focus between controls
        if (!g_connected && IsDialogMessage(g_hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    if (g_pWIC) { g_pWIC->Release(); g_pWIC = nullptr; }
    CoUninitialize();
    return (int)msg.wParam;
}

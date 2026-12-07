// ClientAgent - クライアント (Windows サービス版)
//
// 構成:
//   [サービス本体]  ClientAgent.exe /service   (LocalSystem, PC起動直後から動作)
//       ・TCP でコントローラからの接続を受け付け (認証・情報・電源操作・Ctrl+Alt+Del)
//       ・UDP で「クライアント検索」に応答
//       ・コンソールセッションに画面ヘルパーを起動し、画面取得/入力/メッセージを中継
//   [画面ヘルパー]  ClientAgent.exe /helper <pipe> <pid>   (SYSTEM 権限でユーザーセッション内に起動)
//       ・入力デスクトップ (通常画面 / サインイン画面 / ロック画面 / UAC 画面) を追従して撮影・入力
//
// コマンドライン:
//   ClientAgent.exe                     インストール状況の表示 (未インストールならインストールを確認)
//   ClientAgent.exe /install            Program Files\HamuRemote にコピーしてサービス登録 (自動で管理者昇格)
//        オプション: /quiet  /port:50631  /password:xxxx
//   ClientAgent.exe /uninstall [/quiet] サービス・ファイアウォール許可を削除
//   ClientAgent.exe /console            サービスを使わずに前面で動かす (動作確認用・要管理者)

#include "../Common/NetCommon.h"
#include "FileXfer.h"
#include "Version.h"
#include <shellapi.h>
#include <iphlpapi.h>
#include <wincodec.h>
#include <netfw.h>
#include <sddl.h>
#include <aclapi.h>
#include <wtsapi32.h>
#include <tlhelp32.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <algorithm>
#include <map>
#include <memory>

#ifdef _MSC_VER
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#endif

using namespace proto;

static const wchar_t* kAppTitle      = L"HamuRemote クライアント";
static const wchar_t* kSvcName       = L"HamuRemoteAgent";
static const wchar_t* kSvcDisplay    = L"HamuRemote クライアント";
static const wchar_t* kSvcDesc       = L"コントローラからの画面監視・リモート操作・電源操作を受け付けます。";
static const wchar_t* kFwRuleTcp     = L"HamuRemote Agent";
static const wchar_t* kFwRuleUdp     = L"HamuRemote Agent (検索)";
static const wchar_t* kRunKey        = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunValue      = L"ClassroomStudentAgent"; // 旧版 (スタートアップ版) の掃除用
// 旧名称 (StudentAgent) 版からの移行用
static const wchar_t* kOldSvcNames[] = { L"ClassroomStudentAgent", L"ClassroomClientAgent", L"ClientMonitorAgent" };
static const wchar_t* kOldFwRules[]  = { L"Classroom Student Agent", L"Classroom Student Agent (検索)",
                                         L"Classroom Client Agent", L"Classroom Client Agent (検索)",
                                         L"ClientMonitor Agent", L"ClientMonitor Agent (検索)" };
static const wchar_t* kOldDirNames[]  = { L"ClassroomMonitor", L"ClientMonitor" }; // 旧インストール先 (Program Files 配下)
static const wchar_t* kOldExeName    = L"StudentAgent.exe";
static const wchar_t* kOldIniName    = L"StudentAgent.ini";
static const wchar_t* kExeName       = L"ClientAgent.exe";
static const wchar_t* kIniName       = L"ClientAgent.ini";
static const char*    kVersion       = CLIENT_VERSION_STR;

// netfw の GUID (SDK 差異を避けるため自前で定義)
static const GUID kClsidFwPolicy2 = { 0xE2B3C97F, 0x6AE1, 0x41AC, { 0x81, 0x7A, 0xF6, 0xF9, 0x21, 0x66, 0xD7, 0xDD } };
static const GUID kIidFwPolicy2   = { 0x98325047, 0xC671, 0x4174, { 0x8D, 0x81, 0xDE, 0xFC, 0xD3, 0xF0, 0x31, 0x86 } };
static const GUID kClsidFwRule    = { 0x2C5BC43E, 0x3369, 0x4C33, { 0xAB, 0x0C, 0xBE, 0x94, 0x69, 0x67, 0x7A, 0xF4 } };
static const GUID kIidFwRule      = { 0xAF230D27, 0xBABA, 0x4E42, { 0xAC, 0xED, 0xF5, 0x24, 0xF2, 0x2C, 0xFC, 0xE2 } };

static int          g_port = DEFAULT_PORT;
static int          g_idleMinutes = 5; // これ以上入力がなければ「無操作」
static std::wstring g_password = L"classroom";
static std::wstring g_iniPath;
// プライバシーモード: 画面・入力は利用者の許可を得た接続でだけ受け付ける
static bool         g_privacy = false;
static bool         g_privacyAllowSignIn = true; // サインイン前 (利用者なし) は許可なしでリモート操作できる
static int          g_privacyTimeoutSec = 60;    // 確認メッセージに応答がなければ「許可しない」
static std::atomic<uint32_t> g_consentSeq{ 0 };
static std::atomic<bool> g_quit{ false };
static std::atomic<SOCKET> g_tcpListen{ INVALID_SOCKET };
static std::atomic<SOCKET> g_udpSock{ INVALID_SOCKET };

// ================================================================ 共通
static void LoadConfig(const std::wstring& dir)
{
    g_iniPath = dir + L"\\" + kIniName;
    if (GetFileAttributesW(g_iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        net::EnsureUnicodeIni(g_iniPath);
        net::IniSetInt(g_iniPath, L"Agent", L"Port", DEFAULT_PORT);
        net::IniSetStr(g_iniPath, L"Agent", L"Password", L"classroom");
    }
    g_port = std::clamp(net::IniGetInt(g_iniPath, L"Agent", L"Port", DEFAULT_PORT), 1, 65534);
    g_password = net::IniGetStr(g_iniPath, L"Agent", L"Password", L"classroom");
    g_idleMinutes = std::clamp(net::IniGetInt(g_iniPath, L"Agent", L"IdleMinutes", 5), 1, 1440);
    g_privacy = net::IniGetInt(g_iniPath, L"Agent", L"PrivacyMode", 0) != 0;
    g_privacyAllowSignIn = net::IniGetInt(g_iniPath, L"Agent", L"PrivacyAllowSignIn", 1) != 0;
    g_privacyTimeoutSec = std::clamp(net::IniGetInt(g_iniPath, L"Agent", L"PrivacyTimeoutSec", 60), 10, 600);
}

static bool IsElevated()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION el{};
    DWORD sz = 0;
    BOOL ok = GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &sz);
    CloseHandle(tok);
    return ok && el.TokenIsElevated;
}

static bool EnablePrivilege(const wchar_t* name)
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) &&
              GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

static void SetDpiAware()
{
    typedef BOOL(WINAPI * PFN)(HANDLE);
    HMODULE u = GetModuleHandleW(L"user32.dll");
    auto fn = reinterpret_cast<PFN>(reinterpret_cast<void*>(GetProcAddress(u, "SetProcessDpiAwarenessContext")));
    if (!fn || !fn((HANDLE)-4 /* PER_MONITOR_AWARE_V2 */))
        SetProcessDPIAware();
}

static std::wstring RandomHex(int bytes)
{
    std::vector<uint8_t> b(bytes);
    net::RandomBytes(b.data(), b.size());
    std::wstring s;
    wchar_t t[3];
    for (uint8_t v : b) { swprintf_s(t, L"%02x", v); s += t; }
    return s;
}

// ================================================================ 画面取得 (ヘルパー側)
static bool EncodeJpeg(const BYTE* bits, int w, int h, int stride, int quality, std::vector<uint8_t>& out)
{
    CPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, (void**)&f)))
        return false;
    CPtr<IStream> st;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return false;
    CPtr<IWICBitmapEncoder> enc;
    if (FAILED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(st, WICBitmapEncoderNoCache))) return false;
    CPtr<IWICBitmapFrameEncode> fr;
    CPtr<IPropertyBag2> bag;
    if (FAILED(enc->CreateNewFrame(&fr, &bag))) return false;
    PROPBAG2 opt{};
    wchar_t optName[] = L"ImageQuality";
    opt.pstrName = optName;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_R4;
    v.fltVal = std::clamp(quality, 1, 100) / 100.0f;
    bag->Write(1, &opt, &v);
    if (FAILED(fr->Initialize(bag))) return false;
    if (FAILED(fr->SetSize((UINT)w, (UINT)h))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(fr->SetPixelFormat(&pf)) || pf != GUID_WICPixelFormat24bppBGR) return false;
    if (FAILED(fr->WritePixels((UINT)h, (UINT)stride, (UINT)(stride * h), const_cast<BYTE*>(bits)))) return false;
    if (FAILED(fr->Commit()) || FAILED(enc->Commit())) return false;
    STATSTG stat{};
    if (FAILED(st->Stat(&stat, STATFLAG_NONAME))) return false;
    HGLOBAL hg = nullptr;
    if (FAILED(GetHGlobalFromStream(st, &hg))) return false;
    void* p = GlobalLock(hg);
    if (!p) return false;
    out.assign((const uint8_t*)p, (const uint8_t*)p + (size_t)stat.cbSize.QuadPart);
    GlobalUnlock(hg);
    return true;
}

static bool CaptureScreen(int maxW, int maxH, int quality, std::vector<uint8_t>& out)
{
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;
    double sc = 1.0;
    if (maxW > 0 && maxH > 0) sc = std::min(1.0, std::min((double)maxW / vw, (double)maxH / vh));
    int ow = std::max(1, (int)(vw * sc + 0.5));
    int oh = std::max(1, (int)(vh * sc + 0.5));

    HDC scr = GetDC(nullptr);
    if (!scr) return false;
    HDC full = CreateCompatibleDC(scr);
    HBITMAP fullBmp = CreateCompatibleBitmap(scr, vw, vh);
    HGDIOBJ oldFull = SelectObject(full, fullBmp);
    BitBlt(full, 0, 0, vw, vh, scr, vx, vy, SRCCOPY);

    CURSORINFO ci{ sizeof(ci) };
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor) {
        ICONINFO ii{};
        if (GetIconInfo(ci.hCursor, &ii)) {
            DrawIconEx(full, ci.ptScreenPos.x - vx - (int)ii.xHotspot, ci.ptScreenPos.y - vy - (int)ii.yHotspot,
                       ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = ow;
    bi.bmiHeader.biHeight = -oh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (dib && bits) {
        HDC dst = CreateCompatibleDC(scr);
        HGDIOBJ oldDst = SelectObject(dst, dib);
        if (ow == vw && oh == vh) {
            BitBlt(dst, 0, 0, ow, oh, full, 0, 0, SRCCOPY);
        } else {
            SetStretchBltMode(dst, HALFTONE);
            SetBrushOrgEx(dst, 0, 0, nullptr);
            StretchBlt(dst, 0, 0, ow, oh, full, 0, 0, vw, vh, SRCCOPY);
        }
        GdiFlush();
        int stride = ((ow * 3) + 3) & ~3;
        std::vector<uint8_t> jpeg;
        if (EncodeJpeg((const BYTE*)bits, ow, oh, stride, quality, jpeg)) {
            ScreenRespHdr h{ (uint16_t)vw, (uint16_t)vh, (uint16_t)ow, (uint16_t)oh };
            out.resize(sizeof(h) + jpeg.size());
            memcpy(out.data(), &h, sizeof(h));
            memcpy(out.data() + sizeof(h), jpeg.data(), jpeg.size());
            ok = true;
        }
        SelectObject(dst, oldDst);
        DeleteDC(dst);
    }
    if (dib) DeleteObject(dib);
    SelectObject(full, oldFull);
    DeleteObject(fullBmp);
    DeleteDC(full);
    ReleaseDC(nullptr, scr);
    return ok;
}

static void DoMouse(const MouseReq& m)
{
    INPUT in[2] = {};
    in[0].type = INPUT_MOUSE;
    in[0].mi.dx = m.x;
    in[0].mi.dy = m.y;
    in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    UINT n = 1;
    if (m.action == MA_DOWN || m.action == MA_UP) {
        bool down = m.action == MA_DOWN;
        DWORD fl = 0;
        switch (m.button) {
        case BTN_RIGHT:  fl = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case BTN_MIDDLE: fl = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        default:         fl = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
        }
        in[1].type = INPUT_MOUSE;
        in[1].mi.dwFlags = fl;
        n = 2;
    } else if (m.action == MA_WHEEL) {
        in[1].type = INPUT_MOUSE;
        in[1].mi.dwFlags = MOUSEEVENTF_WHEEL;
        in[1].mi.mouseData = (DWORD)(int)m.wheel;
        n = 2;
    }
    SendInput(n, in, sizeof(INPUT));
}

static void DoKey(const KeyReq& k)
{
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = k.vk;
    in.ki.wScan = k.scan;
    in.ki.dwFlags = ((k.flags & 1) ? KEYEVENTF_KEYUP : 0) | ((k.flags & 2) ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof(INPUT));
}

// 現在の入力デスクトップ (Default / Winlogon など) にスレッドを切り替える
static thread_local HDESK t_desk = nullptr;
static void SyncInputDesktop()
{
    HDESK in = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!in) return;
    wchar_t a[256] = L"", b[256] = L"";
    DWORD n = 0;
    GetUserObjectInformationW(in, UOI_NAME, a, sizeof(a), &n);
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, b, sizeof(b), &n);
    if (wcscmp(a, b) != 0 && SetThreadDesktop(in)) {
        if (t_desk) CloseDesktop(t_desk);
        t_desk = in;
    } else {
        CloseDesktop(in);
    }
}

// ================================================================ 名前付きパイプ (サービス <-> ヘルパー)
static bool PipeWriteAll(HANDLE h, const void* p, size_t n)
{
    const BYTE* c = (const BYTE*)p;
    while (n) {
        DWORD w = 0, chunk = (DWORD)std::min<size_t>(n, 1 << 20);
        if (!WriteFile(h, c, chunk, &w, nullptr) || !w) return false;
        c += w;
        n -= w;
    }
    return true;
}

static bool PipeReadAll(HANDLE h, void* p, size_t n)
{
    BYTE* c = (BYTE*)p;
    while (n) {
        DWORD r = 0, chunk = (DWORD)std::min<size_t>(n, 1 << 20);
        if (!ReadFile(h, c, chunk, &r, nullptr) || !r) return false;
        c += r;
        n -= r;
    }
    return true;
}

static bool PipeSendFrame(HANDLE h, uint32_t cmd, const void* data, uint32_t len)
{
    std::vector<uint8_t> buf(sizeof(FrameHdr) + len);
    FrameHdr hd{ MAGIC, cmd, len };
    memcpy(buf.data(), &hd, sizeof(hd));
    if (len) memcpy(buf.data() + sizeof(hd), data, len);
    return PipeWriteAll(h, buf.data(), buf.size());
}

static bool PipeRecvFrame(HANDLE h, uint32_t& cmd, std::vector<uint8_t>& data)
{
    FrameHdr hd{};
    if (!PipeReadAll(h, &hd, sizeof(hd)) || hd.magic != MAGIC || hd.len > 64u * 1024 * 1024) return false;
    cmd = hd.cmd;
    data.resize(hd.len);
    return hd.len == 0 || PipeReadAll(h, data.data(), hd.len);
}


// ================================================================ 画面ヘルパー: プライバシーモードの許可確認
//   サービスから依頼を受けて「リモートサポートを許可しますか？」を表示し、
//   許可されたら「リモート操作中」の小さな表示 (利用者がいつでも終了できる) を出す。
//   ヘルパーが入れ替わる (セッション切り替え等) と許可はすべて消える。
struct ConsentEntry {
    std::atomic<uint8_t> state{ CONSENT_WAITING };
    std::atomic<DWORD>   askThread{ 0 }; // 確認メッセージを出しているスレッド
    std::atomic<HWND>    indicator{ nullptr };
};
static std::mutex g_consentMtx;
static std::map<uint32_t, std::shared_ptr<ConsentEntry>> g_consents;
static const UINT WM_APP_INDICATOR_CLOSE = WM_APP + 1;

static std::shared_ptr<ConsentEntry> FindConsent(uint32_t id)
{
    std::lock_guard<std::mutex> lk(g_consentMtx);
    auto it = g_consents.find(id);
    return it == g_consents.end() ? nullptr : it->second;
}

static LRESULT CALLBACK IndicatorProc(HWND hw, UINT m, WPARAM w, LPARAM l)
{
    auto* e = (ConsentEntry*)GetWindowLongPtrW(hw, GWLP_USERDATA);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(hw, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        break;
    case WM_COMMAND:
        if (LOWORD(w) == IDCANCEL) { SendMessageW(hw, WM_CLOSE, 0, 0); return 0; }
        break;
    case WM_CLOSE: // 利用者が [終了] / × を押した
        if (e) {
            uint8_t g = CONSENT_GRANTED;
            e->state.compare_exchange_strong(g, (uint8_t)CONSENT_REVOKED);
        }
        DestroyWindow(hw);
        return 0;
    case WM_APP_INDICATOR_CLOSE: // コントローラ側がリモート操作を終えた
        DestroyWindow(hw);
        return 0;
    case WM_DESTROY:
        if (e) e->indicator = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

static void RunIndicator(const std::shared_ptr<ConsentEntry>& e)
{
    static std::once_flag once;
    static const wchar_t* kCls = L"HamuRemoteSupportIndicator";
    std::call_once(once, [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = IndicatorProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassW(&wc);
    });
    UINT dpi = GetDpiForSystem();
    auto Sx = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
    NONCLIENTMETRICSW ncm{ sizeof(ncm) };
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);

    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    RECT rc{ 0, 0, Sx(340), Sx(92) };
    AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    HWND hw = CreateWindowExW(exStyle, kCls, L"HamuRemote リモートサポート", style,
                              wa.right - w - Sx(12), wa.bottom - h - Sx(12), w, h,
                              nullptr, nullptr, GetModuleHandleW(nullptr), e.get());
    if (!hw) { DeleteObject(font); return; }
    HWND st = CreateWindowExW(0, L"STATIC", L"管理者がこのPCをリモート操作しています。\n終わらせるときは [終了] を押してください。",
                              WS_CHILD | WS_VISIBLE, Sx(12), Sx(10), Sx(316), Sx(40), hw, nullptr, nullptr, nullptr);
    HWND bt = CreateWindowExW(0, L"BUTTON", L"終了", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                              Sx(248), Sx(56), Sx(80), Sx(28), hw, (HMENU)(INT_PTR)IDCANCEL, nullptr, nullptr);
    SendMessageW(st, WM_SETFONT, (WPARAM)font, FALSE);
    SendMessageW(bt, WM_SETFONT, (WPARAM)font, FALSE);
    e->indicator = hw;
    if (e->state != CONSENT_GRANTED) DestroyWindow(hw); // 表示前に終了していた
    else ShowWindow(hw, SW_SHOWNOACTIVATE);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hw, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    DeleteObject(font);
}

typedef int (WINAPI* MessageBoxTimeoutW_t)(HWND, LPCWSTR, LPCWSTR, UINT, WORD, DWORD);
static const int kMsgBoxTimeout = 32000; // MessageBoxTimeoutW がタイムアウトしたときの戻り値

static void ConsentAskThread(std::shared_ptr<ConsentEntry> e, DWORD timeoutSec, std::wstring from)
{
    e->askThread = GetCurrentThreadId();
    std::wstring text = L"管理者によるリモートサポートを許可しますか？\n\n";
    if (!from.empty()) text += L"要求元: " + from + L"\n\n";
    text += L"「OK」を押すと、管理者がこのPCの画面を見て操作できるようになります。\n"
            L"許可しない場合は「キャンセル」を押してください。\n"
            L"(" + std::to_wstring(timeoutSec) + L"秒以内に応答がない場合は許可しません)";
    const wchar_t* title = L"HamuRemote - リモートサポートの確認";
    const UINT flags = MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SYSTEMMODAL | MB_SETFOREGROUND | MB_TOPMOST;
    auto fn = (MessageBoxTimeoutW_t)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "MessageBoxTimeoutW");
    int r = fn ? fn(nullptr, text.c_str(), title, flags, 0, timeoutSec * 1000)
               : MessageBoxW(nullptr, text.c_str(), title, flags);
    e->askThread = 0;
    uint8_t waiting = CONSENT_WAITING;
    if (r == IDOK) {
        if (e->state.compare_exchange_strong(waiting, (uint8_t)CONSENT_GRANTED)) RunIndicator(e);
    } else {
        e->state.compare_exchange_strong(waiting, (uint8_t)(r == kMsgBoxTimeout ? CONSENT_TIMEOUT : CONSENT_DENIED));
    }
}

static BOOL CALLBACK CloseThreadWnd(HWND hw, LPARAM)
{
    PostMessageW(hw, WM_CLOSE, 0, 0); // 確認メッセージは WM_CLOSE で「キャンセル」扱いになる
    return TRUE;
}

static void ConsentEnd(uint32_t id)
{
    std::shared_ptr<ConsentEntry> e;
    {
        std::lock_guard<std::mutex> lk(g_consentMtx);
        auto it = g_consents.find(id);
        if (it == g_consents.end()) return;
        e = it->second;
        g_consents.erase(it);
    }
    e->state = CONSENT_REVOKED;
    if (DWORD tid = e->askThread) EnumThreadWindows(tid, CloseThreadWnd, 0);
    if (HWND hw = e->indicator) PostMessageW(hw, WM_APP_INDICATOR_CLOSE, 0, 0);
}

// ================================================================ 画面ヘルパー
static void HelperConn(HANDLE pipe)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); // MTA: ウインドウを作らないので SetThreadDesktop 可
    uint32_t cmd = 0;
    std::vector<uint8_t> data;
    while (PipeRecvFrame(pipe, cmd, data)) {
        SyncInputDesktop();
        bool ok = true;
        switch (cmd) {
        case CMD_SCREEN: {
            ScreenReq rq{ 320, 240, 60, {} };
            if (data.size() >= sizeof(rq)) memcpy(&rq, data.data(), sizeof(rq));
            std::vector<uint8_t> img;
            if (CaptureScreen(rq.maxW, rq.maxH, rq.quality, img))
                ok = PipeSendFrame(pipe, cmd | RESP_FLAG, img.data(), (uint32_t)img.size());
            else
                ok = PipeSendFrame(pipe, RESP_ERROR, nullptr, 0);
            break;
        }
        case CMD_MOUSE:
            if (data.size() >= sizeof(MouseReq)) { MouseReq m; memcpy(&m, data.data(), sizeof(m)); DoMouse(m); }
            break;
        case CMD_KEY:
            if (data.size() >= sizeof(KeyReq)) { KeyReq k; memcpy(&k, data.data(), sizeof(k)); DoKey(k); }
            break;
        case CMD_IDLE: {
            LASTINPUTINFO li{ sizeof(li) };
            uint32_t idle = 0;
            if (GetLastInputInfo(&li)) idle = GetTickCount() - li.dwTime;
            ok = PipeSendFrame(pipe, cmd | RESP_FLAG, &idle, sizeof(idle));
            break;
        }
        case CMD_MESSAGE: {
            std::wstring text = net::FromUtf8(data.data(), data.size());
            ok = PipeSendFrame(pipe, cmd | RESP_FLAG, nullptr, 0);
            std::thread([text] {
                MessageBoxW(nullptr, text.c_str(), L"コントローラからのメッセージ",
                            MB_OK | MB_ICONINFORMATION | MB_SYSTEMMODAL | MB_SETFOREGROUND | MB_TOPMOST);
            }).detach();
            break;
        }
        case CMD_H_CONSENT_ASK: {
            if (data.size() >= 8) {
                uint32_t id, sec;
                memcpy(&id, data.data(), 4);
                memcpy(&sec, data.data() + 4, 4);
                std::wstring from = net::FromUtf8(data.data() + 8, data.size() - 8);
                auto e = std::make_shared<ConsentEntry>();
                {
                    std::lock_guard<std::mutex> lk(g_consentMtx);
                    g_consents[id] = e;
                }
                std::thread(ConsentAskThread, e, (DWORD)sec, from).detach();
            }
            ok = PipeSendFrame(pipe, cmd | RESP_FLAG, nullptr, 0);
            break;
        }
        case CMD_H_CONSENT_STATE: {
            uint8_t st = CONSENT_NONE;
            if (data.size() >= 4) {
                uint32_t id;
                memcpy(&id, data.data(), 4);
                if (auto e = FindConsent(id)) st = e->state;
            }
            ok = PipeSendFrame(pipe, cmd | RESP_FLAG, &st, 1);
            break;
        }
        case CMD_H_CONSENT_END: {
            if (data.size() >= 4) {
                uint32_t id;
                memcpy(&id, data.data(), 4);
                ConsentEnd(id);
            }
            ok = PipeSendFrame(pipe, cmd | RESP_FLAG, nullptr, 0);
            break;
        }
        default:
            if (CmdHasReply(cmd)) ok = PipeSendFrame(pipe, RESP_ERROR, nullptr, 0);
            break;
        }
        if (!ok) break;
    }
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    if (SUCCEEDED(hr)) CoUninitialize();
}

static int RunHelper(const std::wstring& pipeName, DWORD parentPid)
{
    SetDpiAware();
    // サービスが終了したら自分も終了
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
    if (parent) {
        std::thread([parent] { WaitForSingleObject(parent, INFINITE); ExitProcess(0); }).detach();
    }
    // SYSTEM (と /console 時の作成者) だけが接続できるパイプ
    SECURITY_ATTRIBUTES sa{ sizeof(sa) };
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &sd, nullptr)) return 1;
    sa.lpSecurityDescriptor = sd;
    std::wstring full = L"\\\\.\\pipe\\" + pipeName;
    bool first = true;
    for (;;) {
        HANDLE p = CreateNamedPipeW(full.c_str(),
                                    PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    PIPE_UNLIMITED_INSTANCES, 1 << 16, 1 << 16, 0, &sa);
        if (p == INVALID_HANDLE_VALUE) {
            if (first) return 1;
            Sleep(500);
            continue;
        }
        first = false;
        if (ConnectNamedPipe(p, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED)
            std::thread(HelperConn, p).detach();
        else
            CloseHandle(p);
    }
}

// ================================================================ サービス: ヘルパー管理
static std::mutex   g_helperMtx;
static std::wstring g_pipeName;          // 現在のヘルパーのパイプ名
static HANDLE       g_helperProc = nullptr;
static DWORD        g_helperSession = 0xFFFFFFFF;

static void KillHelper()
{
    std::lock_guard<std::mutex> lk(g_helperMtx);
    if (g_helperProc) {
        TerminateProcess(g_helperProc, 0);
        CloseHandle(g_helperProc);
        g_helperProc = nullptr;
    }
    g_pipeName.clear();
    g_helperSession = 0xFFFFFFFF;
}

static bool LaunchHelper(DWORD session)
{
    std::wstring pipe = L"HamuRemote_" + RandomHex(12);
    std::wstring exe = net::ExePath();
    std::wstring cmd = L"\"" + exe + L"\" /helper " + pipe + L" " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{ sizeof(si) };
    wchar_t desk[] = L"winsta0\\default";
    si.lpDesktop = desk;
    PROCESS_INFORMATION pi{};
    BOOL ok = FALSE;

    HANDLE tok = nullptr, dup = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &tok) &&
        DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &dup) &&
        SetTokenInformation(dup, TokenSessionId, &session, sizeof(session))) {
        // SYSTEM 権限のままユーザーセッションへ
        ok = CreateProcessAsUserW(dup, exe.c_str(), &cmd[0], nullptr, nullptr, FALSE,
                                  CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
    } else {
        // /console モード (管理者) では自分のセッションに起動
        ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    }
    if (dup) CloseHandle(dup);
    if (tok) CloseHandle(tok);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    std::lock_guard<std::mutex> lk(g_helperMtx);
    g_helperProc = pi.hProcess;
    g_pipeName = pipe;
    g_helperSession = session;
    return true;
}

static void HelperManager(HANDLE stopEv, bool consoleMode)
{
    while (WaitForSingleObject(stopEv, 0) != WAIT_OBJECT_0) {
        DWORD sid = 0;
        if (consoleMode) ProcessIdToSessionId(GetCurrentProcessId(), &sid);
        else sid = WTSGetActiveConsoleSessionId();
        if (sid != 0xFFFFFFFF) {
            bool alive, same;
            {
                std::lock_guard<std::mutex> lk(g_helperMtx);
                alive = g_helperProc && WaitForSingleObject(g_helperProc, 0) == WAIT_TIMEOUT;
                same = g_helperSession == sid;
            }
            if (!alive || !same) {
                KillHelper();
                LaunchHelper(sid);
            }
        }
        WaitForSingleObject(stopEv, 1000);
    }
    KillHelper();
}

static HANDLE OpenHelperPipe()
{
    std::wstring name;
    {
        std::lock_guard<std::mutex> lk(g_helperMtx);
        name = g_pipeName;
    }
    if (name.empty()) return INVALID_HANDLE_VALUE;
    std::wstring full = L"\\\\.\\pipe\\" + name;
    for (int i = 0; i < 20; ++i) { // ヘルパー起動直後はパイプ作成まで少し待つ
        HANDLE h = CreateFileW(full.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD e = GetLastError();
        if (e == ERROR_PIPE_BUSY) WaitNamedPipeW(full.c_str(), 1000);
        else Sleep(100);
    }
    return INVALID_HANDLE_VALUE;
}

// ================================================================ サービス: 情報・電源
static std::wstring ActiveUserName()
{
    DWORD sid = WTSGetActiveConsoleSessionId();
    if (sid == 0xFFFFFFFF) return L"";
    LPWSTR buf = nullptr;
    DWORD bytes = 0;
    std::wstring r;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSUserName, &buf, &bytes) && buf) {
        r = buf;
        WTSFreeMemory(buf);
    }
    return r;
}

static std::wstring MacForLocalAddr(const sockaddr_in& local)
{
    ULONG sz = 32 * 1024;
    std::vector<uint8_t> buf(sz);
    auto* aa = (IP_ADAPTER_ADDRESSES*)buf.data();
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG r = GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &sz);
    if (r == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        aa = (IP_ADAPTER_ADDRESSES*)buf.data();
        r = GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &sz);
    }
    if (r != NO_ERROR) return L"";
    auto fmt = [](const IP_ADAPTER_ADDRESSES* a) {
        wchar_t s[32] = L"";
        const BYTE* m = a->PhysicalAddress;
        swprintf_s(s, L"%02X-%02X-%02X-%02X-%02X-%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        return std::wstring(s);
    };
    const IP_ADAPTER_ADDRESSES* fallback = nullptr;
    for (auto* a = aa; a; a = a->Next) {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->PhysicalAddressLength != 6) continue;
        if (!fallback && a->OperStatus == IfOperStatusUp) fallback = a;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            auto* sa = (const sockaddr_in*)u->Address.lpSockaddr;
            if (sa->sin_family == AF_INET && sa->sin_addr.s_addr == local.sin_addr.s_addr) return fmt(a);
        }
    }
    return fallback ? fmt(fallback) : L"";
}

static std::string BuildInfo(const sockaddr_in& local)
{
    wchar_t host[256] = L"";
    DWORD n = 256;
    GetComputerNameExW(ComputerNameDnsHostname, host, &n);
    wchar_t ip[64] = L"";
    InetNtopW(AF_INET, &local.sin_addr, ip, 64);
    std::wstring w;
    w += L"host=" + std::wstring(host) + L"\n";
    w += L"user=" + ActiveUserName() + L"\n";
    w += L"ip=" + std::wstring(ip) + L"\n";
    w += L"mac=" + MacForLocalAddr(local) + L"\n";
    std::string r = net::ToUtf8(w);
    r += "version=";
    r += kVersion;
    r += "\nmode=service\n";
    if (g_privacy) r += "privacy=1\n";
    return r;
}

static void DoPower(PowerReq p)
{
    Sleep(500);
    EnablePrivilege(SE_SHUTDOWN_NAME);
    DWORD reason = SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;
    if (p.action == PA_LOGOFF) {
        DWORD sid = WTSGetActiveConsoleSessionId();
        if (sid != 0xFFFFFFFF) WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, sid, FALSE);
        return;
    }
    // 高速スタートアップを使わない完全シャットダウン (WOL で起動しやすい)
    DWORD fl = (p.action == PA_REBOOT) ? SHUTDOWN_RESTART : SHUTDOWN_POWEROFF;
    if (p.force) fl |= SHUTDOWN_FORCE_OTHERS | SHUTDOWN_FORCE_SELF;
    if (InitiateShutdownW(nullptr, nullptr, 0, fl, reason) != ERROR_SUCCESS) {
        UINT ew = (p.action == PA_REBOOT) ? EWX_REBOOT : EWX_POWEROFF;
        ExitWindowsEx(ew | (p.force ? EWX_FORCE : EWX_FORCEIFHUNG), reason);
    }
}

static void DoSAS()
{
    typedef VOID(WINAPI * PFN)(BOOL);
    HMODULE m = LoadLibraryW(L"sas.dll");
    if (!m) return;
    auto fn = reinterpret_cast<PFN>(reinterpret_cast<void*>(GetProcAddress(m, "SendSAS")));
    if (fn) fn(FALSE);
    FreeLibrary(m);
}

// ================================================================ サービス: 利用時間の集計 (メモリ上のみ)
//   10 秒ごとにコンソールセッションの状態を調べ、日付×ユーザーごとに
//   「操作あり / 無操作 / ロック中」の時間を積算する。サービス再起動・PC再起動で 0 から数え直す。
//   コントローラは CMD_USAGE で起動以降の累計を受け取り、boot ID で区別して上書き保存する (二重計上しない)。

// WTSSessionInfoEx の構造 (MinGW のヘッダーにないため自前で定義。SDK と同じレイアウト)
struct CmWtsInfoExLevel1 {
    ULONG SessionId;
    WTS_CONNECTSTATE_CLASS SessionState;
    LONG SessionFlags;
    WCHAR WinStationName[33];
    WCHAR UserName[21];
    WCHAR DomainName[18];
    LARGE_INTEGER LogonTime, ConnectTime, DisconnectTime, LastInputTime, CurrentTime;
    DWORD IncomingBytes, OutgoingBytes, IncomingFrames, OutgoingFrames, IncomingCompressedBytes, OutgoingCompressedBytes;
};
struct CmWtsInfoEx {
    DWORD Level;
    CmWtsInfoExLevel1 Level1;
};
const WTS_INFO_CLASS kWtsSessionInfoEx = (WTS_INFO_CLASS)25;
const LONG kWtsSessionStateLock = 0;

struct UsageBucket {
    uint32_t date = 0;      // YYYYMMDD (クライアントPCのローカル日付)
    std::wstring user;
    uint64_t activeMs = 0;  // 操作あり
    uint64_t idleMs = 0;    // ログオン中だが無操作
    uint64_t lockedMs = 0;  // ロック中
    int64_t first = 0, last = 0; // その日の最初/最後に使っていた時刻 (UNIX 秒)
};

static std::mutex g_usageMtx;
static std::vector<UsageBucket> g_usage;
static std::string g_bootId;

static int64_t UnixNow()
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

static uint32_t LocalDate()
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    return st.wYear * 10000u + st.wMonth * 100u + st.wDay;
}

// コンソールセッションのユーザー名・ロック状態・接続状態
static bool QueryConsoleSession(std::wstring& user, bool& locked)
{
    DWORD sid = WTSGetActiveConsoleSessionId();
    if (sid == 0xFFFFFFFF) return false;
    LPWSTR name = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSUserName, &name, &bytes) && name) {
        user = name;
        WTSFreeMemory(name);
    }
    if (user.empty()) return false; // サインイン画面
    locked = false;
    LPWSTR raw = nullptr;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, kWtsSessionInfoEx, &raw, &bytes) && raw) {
        auto* info = reinterpret_cast<CmWtsInfoEx*>(raw);
        bool active = true;
        if (info->Level == 1) {
            locked = info->Level1.SessionFlags == kWtsSessionStateLock;
            active = info->Level1.SessionState == WTSActive;
        }
        WTSFreeMemory(raw);
        if (!active) return false;
    }
    return true;
}

static HANDLE OpenHelperPipe();

static DWORD QueryIdleMs(HANDLE& pipe)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (pipe == INVALID_HANDLE_VALUE) pipe = OpenHelperPipe();
        if (pipe == INVALID_HANDLE_VALUE) return 0;
        uint32_t rc = 0;
        std::vector<uint8_t> d;
        if (PipeSendFrame(pipe, CMD_IDLE, nullptr, 0) && PipeRecvFrame(pipe, rc, d)) {
            uint32_t v = 0;
            if (rc == (CMD_IDLE | RESP_FLAG) && d.size() >= 4) memcpy(&v, d.data(), 4);
            return v;
        }
        CloseHandle(pipe);
        pipe = INVALID_HANDLE_VALUE;
    }
    return 0;
}

static void UsageSampler(HANDLE stopEv)
{
    HANDLE pipe = INVALID_HANDLE_VALUE;
    ULONGLONG last = GetTickCount64();
    while (WaitForSingleObject(stopEv, 10000) == WAIT_TIMEOUT) {
        ULONGLONG now = GetTickCount64();
        // スリープ・休止の間は数えない (1回の加算は最大30秒)
        uint64_t dt = std::min<ULONGLONG>(now - last, 30000);
        last = now;
        std::wstring user;
        bool locked = false;
        if (!QueryConsoleSession(user, locked)) continue;
        int kind = 0;
        if (locked) kind = 2;
        else if (QueryIdleMs(pipe) >= (DWORD)g_idleMinutes * 60000u) kind = 1;
        uint32_t date = LocalDate();
        int64_t t = UnixNow();
        std::lock_guard<std::mutex> lk(g_usageMtx);
        UsageBucket* b = nullptr;
        for (auto& x : g_usage)
            if (x.date == date && _wcsicmp(x.user.c_str(), user.c_str()) == 0) { b = &x; break; }
        if (!b) {
            g_usage.push_back(UsageBucket{});
            b = &g_usage.back();
            b->date = date;
            b->user = user;
            b->first = t;
        }
        (kind == 0 ? b->activeMs : kind == 1 ? b->idleMs : b->lockedMs) += dt;
        b->last = t;
    }
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
}

// boot=<ID>
// idle=<分>
// u<TAB>日付<TAB>ユーザー<TAB>操作あり秒<TAB>無操作秒<TAB>ロック秒<TAB>最初<TAB>最後
static std::string BuildUsage()
{
    std::string r = "boot=" + g_bootId + "\nidle=" + std::to_string(g_idleMinutes) + "\n";
    std::lock_guard<std::mutex> lk(g_usageMtx);
    for (auto& b : g_usage) {
        std::wstring user = b.user;
        for (auto& c : user) if (c == L'\t' || c == L'\n') c = L' ';
        r += "u\t" + std::to_string(b.date) + "\t" + net::ToUtf8(user) + "\t" +
             std::to_string(b.activeMs / 1000) + "\t" + std::to_string(b.idleMs / 1000) + "\t" +
             std::to_string(b.lockedMs / 1000) + "\t" + std::to_string(b.first) + "\t" + std::to_string(b.last) + "\n";
    }
    return r;
}

// ================================================================ サービス: TCP
static bool Handshake(SOCKET s)
{
    uint8_t nonce[32];
    if (!net::RandomBytes(nonce, sizeof(nonce))) return false;
    uint32_t magic = MAGIC;
    if (!net::SendAll(s, &magic, 4) || !net::SendAll(s, nonce, 32)) return false;
    uint32_t m2 = 0;
    uint8_t mac[32], expect[32];
    if (!net::RecvAll(s, &m2, 4) || m2 != MAGIC || !net::RecvAll(s, mac, 32)) return false;
    if (!net::ComputeAuth(g_password, nonce, expect, AUTH_TAG_TCP)) return false;
    uint8_t ok = net::ConstTimeEqual(mac, expect, 32) ? 1 : 0;
    net::SendAll(s, &ok, 1);
    return ok == 1;
}

static void TcpConn(SOCKET s)
{
    BOOL on = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof(on));
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char*)&on, sizeof(on));
    net::SetRecvTimeout(s, 15000);
    net::SetSendTimeout(s, 30000);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    PushCtx* push = nullptr; // ファイル受信中の状態

    // ヘルパーへ転送 (失敗したらパイプを開き直して1回だけ再試行)
    auto forward = [&](uint32_t cmd, const std::vector<uint8_t>& data, uint32_t& rc, std::vector<uint8_t>& resp) -> bool {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (pipe == INVALID_HANDLE_VALUE) pipe = OpenHelperPipe();
            if (pipe == INVALID_HANDLE_VALUE) return false;
            if (PipeSendFrame(pipe, cmd, data.data(), (uint32_t)data.size()) &&
                (!CmdHasReply(cmd) || PipeRecvFrame(pipe, rc, resp)))
                return true;
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
        return false;
    };

    // ---- プライバシーモードの許可 (この接続だけに有効)
    uint32_t consentId = 0;       // ヘルパーに確認を依頼した許可ID
    bool consentOk = false;       // 画面・入力を受け付けてよい
    bool consentNoUser = false;   // サインイン前の許可 (誰かがサインインしたら終わり)
    std::wstring consentUser;     // 許可したときのユーザー (変わったら終わり)
    auto idData = [](uint32_t id) { std::vector<uint8_t> d(4); memcpy(d.data(), &id, 4); return d; };
    auto endConsent = [&] {
        if (consentId) {
            uint32_t rc = 0;
            std::vector<uint8_t> resp;
            forward(CMD_H_CONSENT_END, idData(consentId), rc, resp);
        }
        consentId = 0;
        consentOk = consentNoUser = false;
        consentUser.clear();
    };
    auto consentValid = [&]() -> bool {
        if (!g_privacy) return true;
        if (!consentOk) return false;
        if (ActiveUserName() != consentUser) { endConsent(); return false; }
        if (consentNoUser) return true;
        uint32_t rc = 0;
        std::vector<uint8_t> resp;
        if (!forward(CMD_H_CONSENT_STATE, idData(consentId), rc, resp) || resp.empty() || resp[0] != CONSENT_GRANTED) {
            endConsent(); // 利用者が [終了] を押した / ヘルパーが入れ替わった
            return false;
        }
        return true;
    };
    auto sendText = [&](uint32_t cmd, const std::string& t) {
        return net::SendFrame(s, cmd | RESP_FLAG, t.data(), (uint32_t)t.size());
    };

    if (Handshake(s)) {
        net::SetRecvTimeout(s, 0);
        sockaddr_in local{};
        int len = sizeof(local);
        getsockname(s, (sockaddr*)&local, &len);
        uint32_t cmd = 0;
        std::vector<uint8_t> data;
        while (!g_quit && net::RecvFrame(s, cmd, data, 1024 * 1024)) {
            bool ok = true;
            switch (cmd) {
            case CMD_PING:
                ok = net::SendFrame(s, cmd | RESP_FLAG, nullptr, 0);
                break;
            case CMD_INFO: {
                std::string info = BuildInfo(local);
                ok = net::SendFrame(s, cmd | RESP_FLAG, info.data(), (uint32_t)info.size());
                break;
            }
            case CMD_POWER: {
                PowerReq p{ PA_SHUTDOWN, 1 };
                if (data.size() >= sizeof(p)) memcpy(&p, data.data(), sizeof(p));
                ok = net::SendFrame(s, cmd | RESP_FLAG, nullptr, 0);
                std::thread([p] { DoPower(p); }).detach();
                break;
            }
            case CMD_PUSH_BEGIN: case CMD_PUSH_ENTRY: case CMD_PUSH_DATA: case CMD_PUSH_CLOSE: case CMD_PUSH_END:
                ok = PushHandle(s, cmd, data, push);
                break;
            case CMD_COLLECT_START: case CMD_COLLECT_POLL: case CMD_PULL: case CMD_COLLECT_END:
                ok = CollectHandle(s, cmd, data);
                break;
            case CMD_EXEC_START: case CMD_EXEC_POLL: case CMD_EXEC_KILL: case CMD_EXEC_CLOSE:
                ok = ExecHandle(s, cmd, data);
                break;
            case CMD_SELF_UPDATE:
                ok = SelfUpdateHandle(s, cmd);
                break;
            case CMD_USAGE: {
                std::string u = BuildUsage();
                ok = net::SendFrame(s, cmd | RESP_FLAG, u.data(), (uint32_t)u.size());
                break;
            }
            case CMD_SAS:
                if (!consentValid()) { ok = net::SendFrame(s, RESP_ERROR, nullptr, 0); break; }
                ok = net::SendFrame(s, cmd | RESP_FLAG, nullptr, 0);
                DoSAS();
                break;
            case CMD_CONSENT_REQUEST: {
                std::string r;
                if (!g_privacy) r = "granted";
                else {
                    endConsent(); // 前の依頼は取り消す
                    std::wstring user = ActiveUserName();
                    if (user.empty()) {
                        if (g_privacyAllowSignIn) { consentOk = consentNoUser = true; r = "granted"; }
                        else r = "err\tサインインしている利用者がいないため、許可を求められません";
                    } else {
                        std::wstring from;
                        std::wstring req = net::FromUtf8(data.data(), data.size());
                        size_t p = req.find(L"from=");
                        if (p != std::wstring::npos) from = req.substr(p + 5, req.find(L'\n', p) == std::wstring::npos ? std::wstring::npos : req.find(L'\n', p) - p - 5);
                        if (from.size() > 100) from.resize(100);
                        consentId = ++g_consentSeq;
                        if (consentId == 0) consentId = ++g_consentSeq;
                        std::vector<uint8_t> d = idData(consentId);
                        uint32_t sec = (uint32_t)g_privacyTimeoutSec;
                        d.insert(d.end(), (uint8_t*)&sec, (uint8_t*)&sec + 4);
                        std::string f = net::ToUtf8(from);
                        d.insert(d.end(), f.begin(), f.end());
                        uint32_t rc = 0;
                        std::vector<uint8_t> resp;
                        if (forward(CMD_H_CONSENT_ASK, d, rc, resp) && rc == (CMD_H_CONSENT_ASK | RESP_FLAG)) r = "asked";
                        else { consentId = 0; r = "err\t確認メッセージを表示できませんでした"; }
                    }
                }
                ok = sendText(cmd, r);
                break;
            }
            case CMD_CONSENT_POLL: {
                std::string r = "none";
                if (!g_privacy || consentOk) r = "granted";
                else if (consentId) {
                    uint32_t rc = 0;
                    std::vector<uint8_t> resp;
                    uint8_t st = CONSENT_NONE;
                    if (forward(CMD_H_CONSENT_STATE, idData(consentId), rc, resp) && !resp.empty()) st = resp[0];
                    switch (st) {
                    case CONSENT_WAITING: r = "waiting"; break;
                    case CONSENT_GRANTED:
                        consentOk = true;
                        consentNoUser = false;
                        consentUser = ActiveUserName();
                        r = "granted";
                        break;
                    case CONSENT_DENIED:  r = "denied"; endConsent(); break;
                    case CONSENT_TIMEOUT: r = "timeout"; endConsent(); break;
                    default:              r = "none"; endConsent(); break;
                    }
                }
                ok = sendText(cmd, r);
                break;
            }
            case CMD_CONSENT_END:
                endConsent();
                ok = sendText(cmd, "ok");
                break;
            case CMD_SCREEN: case CMD_MOUSE: case CMD_KEY: case CMD_MESSAGE: {
                if (g_privacy && cmd != CMD_MESSAGE && !(cmd == CMD_SCREEN ? consentValid() : consentOk)) {
                    if (CmdHasReply(cmd)) ok = net::SendFrame(s, RESP_ERROR, nullptr, 0); // 許可がない
                    break;
                }
                uint32_t rc = 0;
                std::vector<uint8_t> resp;
                bool fw = forward(cmd, data, rc, resp);
                if (CmdHasReply(cmd)) {
                    if (fw) ok = net::SendFrame(s, rc, resp.data(), (uint32_t)resp.size());
                    else ok = net::SendFrame(s, RESP_ERROR, nullptr, 0);
                }
                break;
            }
            default:
                if (CmdHasReply(cmd)) ok = net::SendFrame(s, RESP_ERROR, nullptr, 0);
                break;
            }
            if (!ok) break;
        }
    }
    endConsent();      // 「リモート操作中」の表示を閉じる
    PushCleanup(push); // 書きかけのファイルは削除
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    closesocket(s);
}

static void TcpServer()
{
    while (!g_quit) {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) { Sleep(3000); continue; }
        BOOL excl = TRUE;
        setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof(excl));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)g_port);
        a.sin_addr.s_addr = INADDR_ANY;
        if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 16) != 0) {
            closesocket(ls);
            for (int i = 0; i < 30 && !g_quit; ++i) Sleep(100);
            continue;
        }
        g_tcpListen = ls;
        while (!g_quit) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            std::thread(TcpConn, c).detach();
        }
        if (g_tcpListen.exchange(INVALID_SOCKET) != INVALID_SOCKET) closesocket(ls);
    }
}

// ================================================================ サービス: 検索応答 (UDP)
static void DiscoveryServer()
{
    while (!g_quit) {
        SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (u == INVALID_SOCKET) { Sleep(3000); continue; }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)(g_port + 1));
        a.sin_addr.s_addr = INADDR_ANY;
        if (bind(u, (sockaddr*)&a, sizeof(a)) != 0) {
            closesocket(u);
            for (int i = 0; i < 30 && !g_quit; ++i) Sleep(100);
            continue;
        }
        g_udpSock = u;
        uint8_t buf[512];
        while (!g_quit) {
            sockaddr_in from{};
            int flen = sizeof(from);
            int n = recvfrom(u, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &flen);
            if (n == SOCKET_ERROR) {
                if (WSAGetLastError() == WSAECONNRESET) continue;
                break;
            }
            if (n < (int)sizeof(DiscReq)) continue;
            DiscReq rq;
            memcpy(&rq, buf, sizeof(rq));
            if (rq.magic != DISC_MAGIC || rq.type != DISC_REQUEST) continue;

            // 返信に使う自分側の IP を調べる (MAC 取得用)
            sockaddr_in local{};
            SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (probe != INVALID_SOCKET) {
                if (connect(probe, (sockaddr*)&from, sizeof(from)) == 0) {
                    int ll = sizeof(local);
                    getsockname(probe, (sockaddr*)&local, &ll);
                }
                closesocket(probe);
            }
            DiscReplyHdr h{};
            h.magic = DISC_MAGIC;
            h.type = DISC_REPLY;
            h.tcpPort = (uint16_t)g_port;
            net::ComputeAuth(g_password, rq.nonce, h.auth, AUTH_TAG_DISC);
            std::string info = BuildInfo(local);
            std::vector<uint8_t> out(sizeof(h) + info.size());
            memcpy(out.data(), &h, sizeof(h));
            memcpy(out.data() + sizeof(h), info.data(), info.size());
            sendto(u, (const char*)out.data(), (int)out.size(), 0, (sockaddr*)&from, sizeof(from));
        }
        if (g_udpSock.exchange(INVALID_SOCKET) != INVALID_SOCKET) closesocket(u);
    }
}

// ================================================================ サービス本体
static bool ProtectIni(const std::wstring& path);

static void RunAgent(HANDLE stopEv, bool consoleMode)
{
    LoadConfig(net::ExeDir());
    CleanupUpdateDir(); // 前回の更新で使ったファイルを片付ける
    if (!consoleMode) ProtectIni(g_iniPath); // 管理者が手で置き換えた ini も、一般ユーザーが読めないようにする
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    g_quit = false;
    std::thread tcp(TcpServer);
    std::thread disc(DiscoveryServer);
    std::thread mgr(HelperManager, stopEv, consoleMode);
    {
        std::lock_guard<std::mutex> lk(g_usageMtx);
        g_usage.clear();
        g_bootId = std::to_string(UnixNow()) + "-" + net::ToUtf8(RandomHex(4)); // 起動ごとに別の ID
    }
    std::thread usage(UsageSampler, stopEv);

    WaitForSingleObject(stopEv, INFINITE);
    g_quit = true;
    SOCKET s = g_tcpListen.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
    s = g_udpSock.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
    mgr.join();
    usage.join();
    CollectShutdown();
    ExecShutdown();
    tcp.detach();
    disc.detach();
}

static SERVICE_STATUS_HANDLE g_ssh = nullptr;
static SERVICE_STATUS g_ss{};
static HANDLE g_stopEv = nullptr;

static void ReportStatus(DWORD state, DWORD waitHint = 0)
{
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = state;
    g_ss.dwControlsAccepted = (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    g_ss.dwWin32ExitCode = NO_ERROR;
    g_ss.dwWaitHint = waitHint;
    static DWORD checkpoint = 1;
    g_ss.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    SetServiceStatus(g_ssh, &g_ss);
}

static DWORD WINAPI SvcCtrlHandler(DWORD ctrl, DWORD, LPVOID, LPVOID)
{
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        ReportStatus(SERVICE_STOP_PENDING, 5000);
        SetEvent(g_stopEv);
        return NO_ERROR;
    }
    if (ctrl == SERVICE_CONTROL_INTERROGATE) return NO_ERROR;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

static void WINAPI SvcMain(DWORD, LPWSTR*)
{
    g_ssh = RegisterServiceCtrlHandlerExW(kSvcName, SvcCtrlHandler, nullptr);
    if (!g_ssh) return;
    g_stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ReportStatus(SERVICE_START_PENDING, 3000);
    ReportStatus(SERVICE_RUNNING);
    RunAgent(g_stopEv, false);
    ReportStatus(SERVICE_STOPPED);
}

// ================================================================ インストール
static bool FirewallRule(bool add, const wchar_t* ruleName, long protocol, int port, const std::wstring& program)
{
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    {
        CPtr<INetFwPolicy2> pol;
        CPtr<INetFwRules> rules;
        if (SUCCEEDED(CoCreateInstance(kClsidFwPolicy2, nullptr, CLSCTX_INPROC_SERVER, kIidFwPolicy2, (void**)&pol)) &&
            SUCCEEDED(pol->get_Rules(&rules))) {
            BSTR name = SysAllocString(ruleName);
            for (int i = 0; i < 8; ++i)
                if (FAILED(rules->Remove(name))) break;
            if (!add) {
                ok = true;
            } else {
                CPtr<INetFwRule> rule;
                if (SUCCEEDED(CoCreateInstance(kClsidFwRule, nullptr, CLSCTX_INPROC_SERVER, kIidFwRule, (void**)&rule))) {
                    BSTR desc = SysAllocString(L"HamuRemote クライアント (コントローラPCからの接続を許可)");
                    BSTR app = SysAllocString(program.c_str());
                    BSTR ports = SysAllocString(std::to_wstring(port).c_str());
                    rule->put_Name(name);
                    rule->put_Description(desc);
                    rule->put_ApplicationName(app);
                    rule->put_Protocol(protocol);
                    rule->put_LocalPorts(ports);
                    rule->put_Direction(NET_FW_RULE_DIR_IN);
                    rule->put_Action(NET_FW_ACTION_ALLOW);
                    rule->put_Profiles(NET_FW_PROFILE2_ALL);
                    rule->put_Enabled(VARIANT_TRUE);
                    ok = SUCCEEDED(rules->Add(rule));
                    SysFreeString(desc);
                    SysFreeString(app);
                    SysFreeString(ports);
                }
            }
            SysFreeString(name);
        }
    }
    if (SUCCEEDED(hrInit)) CoUninitialize();
    if (!ok && add) {
        std::wstring args = L"advfirewall firewall add rule name=\"" + std::wstring(ruleName) +
                            L"\" dir=in action=allow protocol=" + (protocol == NET_FW_IP_PROTOCOL_UDP ? L"UDP" : L"TCP") +
                            L" localport=" + std::to_wstring(port) + L" program=\"" + program + L"\" profile=any";
        SHELLEXECUTEINFOW sei{ sizeof(sei) };
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpFile = L"netsh.exe";
        sei.lpParameters = args.c_str();
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 15000);
            DWORD code = 1;
            GetExitCodeProcess(sei.hProcess, &code);
            CloseHandle(sei.hProcess);
            ok = (code == 0);
        }
    }
    return ok;
}

static void DeleteRunValue(HKEY root)
{
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, kRunKey, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, kRunValue);
        RegCloseKey(k);
    }
}

// サービスからの Ctrl+Alt+Del (SendSAS) を許可するポリシー
static void EnableSoftwareSAS()
{
    const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
    DWORD cur = 0, sz = sizeof(cur);
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"SoftwareSASGeneration", RRF_RT_REG_DWORD, nullptr, &cur, &sz);
    DWORD v = cur | 1; // 1 = サービス, 3 = サービス+簡単操作
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, L"SoftwareSASGeneration", REG_DWORD, &v, sizeof(v));
}

// 自分以外の ClientAgent.exe (旧スタートアップ版やヘルパー) を終了させる
static void KillOtherInstances()
{
    EnablePrivilege(SE_DEBUG_NAME); // 他ユーザーのセッションで動く旧版も終了できるように
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{ sizeof(pe) };
    DWORD self = GetCurrentProcessId(), parent = 0;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (pe.th32ProcessID == self) parent = pe.th32ParentProcessID;
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        // 自分と、自分を昇格起動した親 (待機中) は残す
        if (pe.th32ProcessID == self || pe.th32ProcessID == parent || (_wcsicmp(pe.szExeFile, kExeName) != 0 && _wcsicmp(pe.szExeFile, kOldExeName) != 0)) continue;
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
        if (h) {
            TerminateProcess(h, 0);
            WaitForSingleObject(h, 3000);
            CloseHandle(h);
        }
    }
    CloseHandle(snap);
}

static void StopServiceAndWait(SC_HANDLE svc)
{
    SERVICE_STATUS st{};
    if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) return;
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 100; ++i) {
        if (QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_STOPPED) break;
        Sleep(200);
    }
}

// 旧名称版 (ClassroomMonitor / StudentAgent) のサービス・ファイアウォール許可を削除
static void RemoveLegacy(SC_HANDLE scm)
{
    if (scm) {
        for (const wchar_t* name : kOldSvcNames) {
            SC_HANDLE old = OpenServiceW(scm, name, SERVICE_ALL_ACCESS);
            if (old) {
                StopServiceAndWait(old);
                DeleteService(old);
                CloseServiceHandle(old);
            }
        }
    }
    for (const wchar_t* rule : kOldFwRules) FirewallRule(false, rule, 0, 0, L"");
}

// 設定ファイル (接続パスワード入り) を SYSTEM と Administrators だけが読み書きできるようにする。
// Program Files 配下は既定で一般ユーザーも読めるため、そのままだと利用者がパスワードを見られてしまう。
static bool ProtectIni(const std::wstring& path)
{
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return true;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr))
        return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
    DWORD rc = SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                     DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                     nullptr, nullptr, dacl, nullptr);
    LocalFree(sd);
    return rc == ERROR_SUCCESS;
}

static std::wstring OldInstallDir(const wchar_t* name)
{
    wchar_t b[MAX_PATH] = L"";
    ExpandEnvironmentStringsW((std::wstring(L"%ProgramFiles%\\") + name).c_str(), b, MAX_PATH);
    return b;
}

static std::wstring InstallDir()
{
    wchar_t b[MAX_PATH] = L"";
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\HamuRemote", b, MAX_PATH);
    return b;
}

static int DoInstall(bool quiet, int portOverride, const std::wstring* pwOverride)
{
    std::wstring src = net::ExePath(), srcDir = net::ExeDir();
    std::wstring dstDir = InstallDir(), dst = dstDir + L"\\" + kExeName;
    bool samePlace = _wcsicmp(src.c_str(), dst.c_str()) == 0;
    std::wstring err;

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) {
        if (!quiet) MessageBoxW(nullptr, L"サービスマネージャーを開けませんでした。管理者で実行してください。", kAppTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, kSvcName, SERVICE_ALL_ACCESS);
    if (svc) StopServiceAndWait(svc);
    RemoveLegacy(scm);
    KillOtherInstances();
    DeleteRunValue(HKEY_LOCAL_MACHINE); // 旧スタートアップ版の登録を削除
    DeleteRunValue(HKEY_CURRENT_USER);

    // Program Files へコピー
    CreateDirectoryW(dstDir.c_str(), nullptr);
    if (!samePlace) {
        bool copied = false;
        for (int i = 0; i < 10 && !copied; ++i) {
            copied = CopyFileW(src.c_str(), dst.c_str(), FALSE) != 0;
            if (!copied) Sleep(500);
        }
        if (!copied) err += L"・EXE のコピーに失敗しました\n";
        std::wstring srcIni = srcDir + L"\\" + kIniName, dstIni = dstDir + L"\\" + kIniName;
        if (GetFileAttributesW(srcIni.c_str()) != INVALID_FILE_ATTRIBUTES) CopyFileW(srcIni.c_str(), dstIni.c_str(), FALSE);
    }
    {
        // 旧インストール先 (Program Files\\ClassroomMonitor, Program Files\\ClientMonitor) の設定を引き継ぎ、旧ファイルを削除
        std::wstring dstIni = dstDir + L"\\" + kIniName;
        for (const wchar_t* oldName : kOldDirNames) {
            std::wstring oldDir = OldInstallDir(oldName);
            if (_wcsicmp(oldDir.c_str(), dstDir.c_str()) == 0) continue;
            const wchar_t* oldInis[] = { kIniName, kOldIniName };
            for (const wchar_t* n : oldInis) {
                std::wstring oldIni = oldDir + L"\\" + n;
                if (GetFileAttributesW(dstIni.c_str()) == INVALID_FILE_ATTRIBUTES &&
                    GetFileAttributesW(oldIni.c_str()) != INVALID_FILE_ATTRIBUTES)
                    CopyFileW(oldIni.c_str(), dstIni.c_str(), TRUE);
            }
            const wchar_t* oldFiles[] = { kExeName, kOldExeName, kIniName, kOldIniName };
            if (GetFileAttributesW(oldDir.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            for (const wchar_t* n : oldFiles) {
                std::wstring f = oldDir + L"\\" + n;
                // 旧サービスの子プロセスが終わりきるまで少し待つ
                for (int i = 0; i < 10 && !DeleteFileW(f.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND; ++i) Sleep(300);
            }
            RemoveDirectoryW(oldDir.c_str()); // 空なら削除
        }
    }
    LoadConfig(dstDir);
    if (portOverride > 0) net::IniSetInt(g_iniPath, L"Agent", L"Port", portOverride);
    if (pwOverride) net::IniSetStr(g_iniPath, L"Agent", L"Password", *pwOverride);
    LoadConfig(dstDir);
    if (!ProtectIni(g_iniPath)) err += L"・設定ファイルのアクセス権の設定に失敗しました\n";

    bool fw1 = FirewallRule(true, kFwRuleTcp, NET_FW_IP_PROTOCOL_TCP, g_port, dst);
    bool fw2 = FirewallRule(true, kFwRuleUdp, NET_FW_IP_PROTOCOL_UDP, g_port + 1, dst);
    if (!fw1 || !fw2) err += L"・ファイアウォール許可の登録に失敗しました\n";
    EnableSoftwareSAS();

    std::wstring bin = L"\"" + dst + L"\" /service";
    if (svc) {
        ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(),
                             nullptr, nullptr, nullptr, nullptr, nullptr, kSvcDisplay);
    } else {
        svc = CreateServiceW(scm, kSvcName, kSvcDisplay, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    }
    if (svc) {
        SERVICE_DESCRIPTIONW d{ const_cast<LPWSTR>(kSvcDesc) };
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &d);
        SC_ACTION acts[3] = { { SC_ACTION_RESTART, 5000 }, { SC_ACTION_RESTART, 5000 }, { SC_ACTION_RESTART, 30000 } };
        SERVICE_FAILURE_ACTIONSW fa{};
        fa.dwResetPeriod = 86400;
        fa.cActions = 3;
        fa.lpsaActions = acts;
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
        if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
            err += L"・サービスの開始に失敗しました\n";
        CloseServiceHandle(svc);
    } else {
        err += L"・サービスの登録に失敗しました\n";
    }
    CloseServiceHandle(scm);

    if (!quiet) {
        std::wstring msg;
        if (err.empty()) {
            msg = L"インストールが完了しました。\n\n"
                  L"インストール先: " + dstDir + L"\n"
                  L"ポート: TCP " + std::to_wstring(g_port) + L" / UDP " + std::to_wstring(g_port + 1) + L" (検索用)\n\n"
                  L"サービスとして動作しているので、ログオン前からコントローラPCで管理できます。\n"
                  L"接続パスワードは " + g_iniPath + L" で変更できます (変更後はサービス再起動が必要)。\n"
                  L"このファイルは管理者だけが読めるように保護しています。";
        } else {
            msg = L"インストール中に問題がありました。\n\n" + err;
        }
        MessageBoxW(nullptr, msg.c_str(), kAppTitle, MB_OK | (err.empty() ? MB_ICONINFORMATION : MB_ICONWARNING));
    }
    return err.empty() ? 0 : 1;
}

static int DoUninstall(bool quiet)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (scm) {
        SC_HANDLE svc = OpenServiceW(scm, kSvcName, SERVICE_ALL_ACCESS);
        if (svc) {
            StopServiceAndWait(svc);
            DeleteService(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    {
        SC_HANDLE m = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
        RemoveLegacy(m);
        if (m) CloseServiceHandle(m);
    }
    KillOtherInstances();
    FirewallRule(false, kFwRuleTcp, 0, 0, L"");
    FirewallRule(false, kFwRuleUdp, 0, 0, L"");
    DeleteRunValue(HKEY_LOCAL_MACHINE);
    DeleteRunValue(HKEY_CURRENT_USER);
    if (!quiet) {
        std::wstring msg = L"サービスとファイアウォール許可を削除しました。\n\nファイルを削除する場合は次のフォルダを削除してください:\n" + InstallDir();
        MessageBoxW(nullptr, msg.c_str(), kAppTitle, MB_OK | MB_ICONINFORMATION);
    }
    return 0;
}

static bool IsServiceInstalled(DWORD* state)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, kSvcName, SERVICE_QUERY_STATUS);
    bool r = svc != nullptr;
    if (svc) {
        SERVICE_STATUS st{};
        if (state && QueryServiceStatus(svc, &st)) *state = st.dwCurrentState;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return r;
}

static bool RelaunchElevated(const std::wstring& args)
{
    std::wstring exe = net::ExePath();
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return false;
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 180000);
        CloseHandle(sei.hProcess);
    }
    return true;
}

// ================================================================ エントリポイント
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; argv && i < argc; ++i) args.push_back(argv[i]);
    if (argv) LocalFree(argv);
    auto lower = [](std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; };

    // ---- サービス本体
    if (!args.empty() && lower(args[0]) == L"/service") {
        SERVICE_TABLE_ENTRYW tbl[] = { { const_cast<LPWSTR>(kSvcName), SvcMain }, { nullptr, nullptr } };
        StartServiceCtrlDispatcherW(tbl);
        return 0;
    }
    // ---- 画面ヘルパー
    // ---- 提出ウインドウ (ログオン中ユーザーの権限で起動される)
    if (!args.empty() && lower(args[0]) == L"/collectui") {
        return RunCollectUi();
    }
    if (args.size() >= 3 && lower(args[0]) == L"/helper") {
        return RunHelper(args[1], (DWORD)_wtoi(args[2].c_str()));
    }

    bool optInstall = false, optUninstall = false, optQuiet = false, optConsole = false;
    int port = 0;
    std::wstring pw;
    bool hasPw = false;
    std::wstring passthrough;
    for (auto& a : args) {
        std::wstring l = lower(a);
        if (l == L"/install") optInstall = true;
        else if (l == L"/uninstall") optUninstall = true;
        else if (l == L"/quiet" || l == L"/q") optQuiet = true;
        else if (l == L"/console") optConsole = true;
        else if (l.rfind(L"/port:", 0) == 0) port = _wtoi(a.c_str() + 6);
        else if (l.rfind(L"/password:", 0) == 0) { pw = a.substr(10); hasPw = true; }
        passthrough += L"\"" + a + L"\" ";
    }

    if (optConsole) {
        if (!IsElevated()) return RelaunchElevated(passthrough) ? 0 : 1;
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread t([ev] { RunAgent(ev, true); });
        MessageBoxW(nullptr, L"コンソールモードで動作中です。\nOK を押すと停止します。", kAppTitle, MB_OK | MB_ICONINFORMATION);
        SetEvent(ev);
        t.join();
        return 0;
    }

    if (optInstall || optUninstall) {
        if (!IsElevated()) return RelaunchElevated(passthrough) ? 0 : 1;
        return optInstall ? DoInstall(optQuiet, port, hasPw ? &pw : nullptr) : DoUninstall(optQuiet);
    }

    // ---- 引数なし: 状況表示 / インストール確認
    DWORD state = 0;
    if (IsServiceInstalled(&state)) {
        std::wstring msg = std::wstring(L"サービスはインストール済みです。\n状態: ") +
                           (state == SERVICE_RUNNING ? L"実行中" : L"停止中") +
                           L"\n\n再インストール (上書き更新) しますか？\n(アンインストールは「ClientAgent.exe /uninstall」)";
        if (MessageBoxW(nullptr, msg.c_str(), kAppTitle, MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
    } else {
        if (MessageBoxW(nullptr, L"このPCにクライアントをサービスとしてインストールしますか？\n(管理者権限が必要です)",
                        kAppTitle, MB_YESNO | MB_ICONQUESTION) != IDYES)
            return 0;
    }
    if (!IsElevated()) return RelaunchElevated(L"/install") ? 0 : 1;
    return DoInstall(false, 0, nullptr);
}

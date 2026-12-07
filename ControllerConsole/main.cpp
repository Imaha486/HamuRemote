// ControllerConsole - 監視コントローラ
//   ・クライアントPCをホスト名/IPで登録 (IP範囲の一括登録も可)
//   ・一覧表示 (列数・1ページ台数・更新周期を設定可能)。画面はコントローラ側から要求したタイミングで取得
//   ・ダブルクリックでリモート操作 (マウス・キーボード)
//   ・WOL / 再起動 / シャットダウン / メッセージを選択端末または全台に一括送信

#include "Shared.h"
#include "resource.h"
#include <commctrl.h>
#include <windowsx.h>
#include <iphlpapi.h>
#include <wincodec.h>
#include <imm.h>
#include <thread>
#include <mutex>
#include <atomic>
#include <deque>
#include <memory>
#include <algorithm>
#include <set>
#include <cwctype>
#include <limits>

#ifdef _MSC_VER
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

using namespace proto;

// ================================================================ 定数・ID
const wchar_t* kAppTitle = L"HamuRemote - コントローラ";
static const wchar_t* kMainClass = L"HamuRemoteControllerMain";
static const wchar_t* kRemoteClass = L"HamuRemoteControllerRemote";

enum {
    ID_ADD = 2001, ID_DISCOVER, ID_EDIT, ID_DELETE, ID_SELALL, ID_SELNONE, ID_REFRESH,
    ID_REMOTE, ID_MESSAGE, ID_WOL, ID_REBOOT, ID_SHUTDOWN,
    ID_PREV, ID_NEXT, ID_SETTINGS, ID_PAGELABEL, ID_STATUS, ID_LAYOUT, ID_USAGE, ID_LIST, ID_FILES, ID_EXEC, ID_UPDATE,
    // コンテキストメニュー
    IDM_REMOTE = 3001, IDM_MESSAGE, IDM_WOL, IDM_REBOOT, IDM_SHUTDOWN, IDM_LOGOFF, IDM_EDIT, IDM_DELETE,
    IDM_F_SEND, IDM_F_COLLECT, IDM_F_STATUS, IDM_X_EXEC,
    // リモートウインドウのメニュー
    IDM_R_CONTROL = 3101, IDM_R_SAS, IDM_R_CTRLESC, IDM_R_ALTTAB, IDM_R_WIN, IDM_R_MESSAGE,
};

HINSTANCE g_hInst;
HWND g_main;
static HWND g_status, g_pageLabel;
HFONT g_font, g_fontBold;
int g_dpi = 96;
Config g_cfg;
static std::wstring g_iniPath;
std::vector<std::unique_ptr<Client>> g_clients;
static int g_page = 0;
static std::vector<HWND> g_buttons;
static std::vector<TbItem> g_tbItems;
static int g_toolbarH = 0;
static HWND g_list = nullptr;       // 右側のリストビュー
static int g_listSortCol = 0;
static bool g_listSortAsc = true;
static bool g_listSyncing = false;  // リスト ⇔ タイルの選択同期中
static bool g_splitDrag = false;    // 仕切りをドラッグ中
static const UINT WM_APP_JUMP = WM_APP + 10; // lParam = Client*  リストで選んだ端末のページへ移動
static int g_dragIdx = -1;      // タイルのドラッグ開始位置 (未開始は -1)
static POINT g_dragStart{};
static bool g_dragging = false;

int S(int v) { return MulDiv(v, g_dpi, 96); }

// ================================================================ 設定の保存/読み込み
static void LoadConfig()
{
    g_iniPath = net::ExeDir() + L"\\ControllerConsole.ini";
    {
        // 旧名称 (TeacherConsole.ini) の設定を引き継ぐ
        std::wstring oldIni = net::ExeDir() + L"\\TeacherConsole.ini";
        if (GetFileAttributesW(g_iniPath.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(oldIni.c_str()) != INVALID_FILE_ATTRIBUTES)
            CopyFileW(oldIni.c_str(), g_iniPath.c_str(), TRUE);
    }
    const std::wstring& ini = g_iniPath;
    Config d;
    g_cfg.port = net::IniGetInt(ini, L"Settings", L"Port", d.port);
    g_cfg.password = net::IniGetStr(ini, L"Settings", L"Password", d.password.c_str());
    g_cfg.columns = std::clamp(net::IniGetInt(ini, L"Settings", L"Columns", d.columns), 1, 20);
    g_cfg.perPage = std::clamp(net::IniGetInt(ini, L"Settings", L"PerPage", d.perPage), 1, 400);
    g_cfg.intervalMs = std::clamp(net::IniGetInt(ini, L"Settings", L"IntervalMs", d.intervalMs), 100, 600000);
    g_cfg.quality = std::clamp(net::IniGetInt(ini, L"Settings", L"Quality", d.quality), 1, 100);
    g_cfg.remoteIntervalMs = std::clamp(net::IniGetInt(ini, L"Settings", L"RemoteIntervalMs", d.remoteIntervalMs), 30, 60000);
    g_cfg.remoteQuality = std::clamp(net::IniGetInt(ini, L"Settings", L"RemoteQuality", d.remoteQuality), 1, 100);
    g_cfg.force = net::IniGetInt(ini, L"Settings", L"ForcePower", 1) != 0;
    g_cfg.wolAddr = net::IniGetStr(ini, L"Settings", L"WolAddress", d.wolAddr.c_str());
    g_cfg.wolPort = std::clamp(net::IniGetInt(ini, L"Settings", L"WolPort", d.wolPort), 1, 65535);
    g_cfg.discUseHostname = net::IniGetInt(ini, L"Settings", L"DiscoverUseHostname", 0) != 0;
    g_cfg.listPercent = std::clamp(net::IniGetInt(ini, L"Settings", L"ListPercent", 33), 15, 60);
    g_cfg.execMode = std::clamp(net::IniGetInt(ini, L"Exec", L"Mode", 0), 0, 2);
    g_cfg.execTimeout = std::clamp(net::IniGetInt(ini, L"Exec", L"Timeout", 60), 0, 86400);
    g_cfg.execDir = net::IniGetStr(ini, L"Exec", L"Dir", L"");
    for (int i = 0; i < 20; ++i) {
        std::wstring h = net::IniGetStr(ini, L"Exec", (L"History" + std::to_wstring(i)).c_str(), L"");
        if (h.empty()) break;
        std::wstring u; // 改行は \n で保存
        for (size_t k = 0; k < h.size(); ++k) {
            if (h[k] == L'\\' && k + 1 < h.size()) { ++k; u += h[k] == L'n' ? L'\n' : h[k]; }
            else u += h[k];
        }
        g_cfg.execHistory.push_back(u);
    }
    g_cfg.mainPlacement = net::IniGetStr(ini, L"Window", L"Main", L"");
    g_cfg.layoutPlacement = net::IniGetStr(ini, L"Window", L"Layout", L"");
    g_cfg.sendUseManual = net::IniGetInt(ini, L"Transfer", L"SendUseManual", 0) != 0;
    g_cfg.sendManualPath = net::IniGetStr(ini, L"Transfer", L"SendManualPath", d.sendManualPath.c_str());
    g_cfg.sendOverwrite = net::IniGetInt(ini, L"Transfer", L"SendOverwrite", 0) != 0;
    g_cfg.collectDir = net::IniGetStr(ini, L"Transfer", L"CollectDir", L"");
    g_cfg.collectPerClient = net::IniGetInt(ini, L"Transfer", L"CollectPerClient", 1) != 0;
    {
        std::wstring m = net::IniGetStr(ini, L"Transfer", L"CollectMessage", L""), u; // 改行は \n で保存
        for (size_t i = 0; i < m.size(); ++i) {
            if (m[i] == L'\\' && i + 1 < m.size()) { ++i; u += m[i] == L'n' ? L'\n' : m[i]; }
            else u += m[i];
        }
        g_cfg.collectMsg = u;
    }

    int n = net::IniGetInt(ini, L"Clients", L"Count", 0);
    for (int i = 0; i < n; ++i) {
        std::wstring sec = L"Client" + std::to_wstring(i);
        auto c = std::make_unique<Client>();
        c->e.name = net::IniGetStr(ini, sec.c_str(), L"Name", L"");
        c->e.host = net::IniGetStr(ini, sec.c_str(), L"Host", L"");
        c->e.mac = net::IniGetStr(ini, sec.c_str(), L"Mac", L"");
        c->e.version = net::IniGetStr(ini, sec.c_str(), L"Version", L"");
        if (c->e.host.empty()) continue;
        if (c->e.name.empty()) c->e.name = c->e.host;
        g_clients.push_back(std::move(c));
    }
}

void SaveConfig()
{
    const std::wstring& ini = g_iniPath;
    DeleteFileW(ini.c_str());
    net::EnsureUnicodeIni(ini);
    net::IniSetInt(ini, L"Settings", L"Port", g_cfg.port);
    net::IniSetStr(ini, L"Settings", L"Password", g_cfg.password);
    net::IniSetInt(ini, L"Settings", L"Columns", g_cfg.columns);
    net::IniSetInt(ini, L"Settings", L"PerPage", g_cfg.perPage);
    net::IniSetInt(ini, L"Settings", L"IntervalMs", g_cfg.intervalMs);
    net::IniSetInt(ini, L"Settings", L"Quality", g_cfg.quality);
    net::IniSetInt(ini, L"Settings", L"RemoteIntervalMs", g_cfg.remoteIntervalMs);
    net::IniSetInt(ini, L"Settings", L"RemoteQuality", g_cfg.remoteQuality);
    net::IniSetInt(ini, L"Settings", L"ForcePower", g_cfg.force ? 1 : 0);
    net::IniSetStr(ini, L"Settings", L"WolAddress", g_cfg.wolAddr);
    net::IniSetInt(ini, L"Settings", L"WolPort", g_cfg.wolPort);
    net::IniSetInt(ini, L"Settings", L"DiscoverUseHostname", g_cfg.discUseHostname ? 1 : 0);
    net::IniSetInt(ini, L"Settings", L"ListPercent", g_cfg.listPercent);
    net::IniSetInt(ini, L"Exec", L"Mode", g_cfg.execMode);
    net::IniSetInt(ini, L"Exec", L"Timeout", g_cfg.execTimeout);
    net::IniSetStr(ini, L"Exec", L"Dir", g_cfg.execDir);
    for (size_t i = 0; i < g_cfg.execHistory.size(); ++i) {
        std::wstring m;
        for (wchar_t ch : g_cfg.execHistory[i]) { if (ch == L'\\') m += L"\\\\"; else if (ch == L'\n') m += L"\\n"; else if (ch != L'\r') m += ch; }
        net::IniSetStr(ini, L"Exec", (L"History" + std::to_wstring(i)).c_str(), m);
    }
    net::IniSetStr(ini, L"Window", L"Main", g_cfg.mainPlacement);
    net::IniSetStr(ini, L"Window", L"Layout", g_cfg.layoutPlacement);
    net::IniSetInt(ini, L"Transfer", L"SendUseManual", g_cfg.sendUseManual ? 1 : 0);
    net::IniSetStr(ini, L"Transfer", L"SendManualPath", g_cfg.sendManualPath);
    net::IniSetInt(ini, L"Transfer", L"SendOverwrite", g_cfg.sendOverwrite ? 1 : 0);
    net::IniSetStr(ini, L"Transfer", L"CollectDir", g_cfg.collectDir);
    net::IniSetInt(ini, L"Transfer", L"CollectPerClient", g_cfg.collectPerClient ? 1 : 0);
    {
        std::wstring m;
        for (wchar_t ch : g_cfg.collectMsg) { if (ch == L'\\') m += L"\\\\"; else if (ch == L'\n') m += L"\\n"; else if (ch != L'\r') m += ch; }
        net::IniSetStr(ini, L"Transfer", L"CollectMessage", m);
    }
    net::IniSetInt(ini, L"Clients", L"Count", (int)g_clients.size());
    for (size_t i = 0; i < g_clients.size(); ++i) {
        std::wstring sec = L"Client" + std::to_wstring(i);
        net::IniSetStr(ini, sec.c_str(), L"Name", g_clients[i]->e.name);
        net::IniSetStr(ini, sec.c_str(), L"Host", g_clients[i]->e.host);
        net::IniSetStr(ini, sec.c_str(), L"Mac", g_clients[i]->e.mac);
        net::IniSetStr(ini, sec.c_str(), L"Version", g_clients[i]->e.version);
    }
}

// ================================================================ 文字列ユーティリティ
std::wstring Trim(const std::wstring& s)
{
    size_t a = s.find_first_not_of(L" \t\r\n\x3000");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n\x3000");
    return s.substr(a, b - a + 1);
}

std::vector<std::wstring> Split(const std::wstring& s, const wchar_t* delims)
{
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;) {
        size_t p = s.find_first_of(delims, start);
        out.push_back(Trim(s.substr(start, p == std::wstring::npos ? std::wstring::npos : p - start)));
        if (p == std::wstring::npos) break;
        start = p + 1;
    }
    return out;
}

// ---- クライアントのバージョン比較 ("2.4.0" 形式)
int CompareVersion(const std::wstring& a, const std::wstring& b)
{
    auto fa = Split(a, L"."), fb = Split(b, L".");
    for (size_t i = 0; i < std::max(fa.size(), fb.size()); ++i) {
        int x = i < fa.size() ? _wtoi(fa[i].c_str()) : 0, y = i < fb.size() ? _wtoi(fb[i].c_str()) : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

std::wstring LatestKnownVersion()
{
    std::wstring best;
    for (auto& c : g_clients)
        if (!c->e.version.empty() && (best.empty() || CompareVersion(c->e.version, best) > 0)) best = c->e.version;
    return best;
}

bool IsOutdated(const Client* c)
{
    if (c->e.version.empty()) return false;
    std::wstring latest = LatestKnownVersion();
    return !latest.empty() && CompareVersion(c->e.version, latest) < 0;
}

static bool ParseMac(const std::wstring& s, uint8_t mac[6])
{
    int n = 0;
    int hi = -1;
    for (wchar_t ch : s) {
        int v;
        if (ch >= L'0' && ch <= L'9') v = ch - L'0';
        else if (ch >= L'a' && ch <= L'f') v = ch - L'a' + 10;
        else if (ch >= L'A' && ch <= L'F') v = ch - L'A' + 10;
        else continue;
        if (hi < 0) hi = v;
        else {
            if (n >= 6) return false;
            mac[n++] = (uint8_t)(hi * 16 + v);
            hi = -1;
        }
    }
    return n == 6 && hi < 0;
}

std::wstring GetDlgText(HWND dlg, int id)
{
    HWND h = GetDlgItem(dlg, id);
    int n = GetWindowTextLengthW(h);
    std::wstring s(n + 1, L'\0');
    GetWindowTextW(h, &s[0], n + 1);
    s.resize(n);
    return s;
}

// ================================================================ ネットワーク (コントローラ側)
static SOCKET ConnectHost(const std::wstring& host, int port, int timeoutMs)
{
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    ADDRINFOW* res = nullptr;
    if (GetAddrInfoW(host.c_str(), std::to_wstring(port).c_str(), &hints, &res) != 0 || !res)
        return INVALID_SOCKET;
    SOCKET result = INVALID_SOCKET;
    for (ADDRINFOW* ai = res; ai && result == INVALID_SOCKET; ai = ai->ai_next) {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        int r = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
        bool ok = (r == 0);
        if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wr, ex;
            FD_ZERO(&wr); FD_ZERO(&ex);
            FD_SET(s, &wr); FD_SET(s, &ex);
            timeval tv{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
            if (select(0, nullptr, &wr, &ex, &tv) > 0 && FD_ISSET(s, &wr)) {
                int err = 0, len = sizeof(err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len);
                ok = (err == 0);
            }
        }
        if (ok) {
            nb = 0;
            ioctlsocket(s, FIONBIO, &nb);
            BOOL nd = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof(nd));
            BOOL ka = TRUE;
            setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char*)&ka, sizeof(ka));
            result = s;
        } else {
            closesocket(s);
        }
    }
    FreeAddrInfoW(res);
    return result;
}

// 戻り値: CS_ONLINE / CS_OFFLINE / CS_AUTHFAIL
static int Authenticate(SOCKET s, const std::wstring& password)
{
    uint32_t magic = 0;
    uint8_t nonce[32], mac[32];
    if (!net::RecvAll(s, &magic, 4) || magic != MAGIC || !net::RecvAll(s, nonce, 32)) return CS_OFFLINE;
    if (!net::ComputeAuth(password, nonce, mac)) return CS_OFFLINE;
    magic = MAGIC;
    if (!net::SendAll(s, &magic, 4) || !net::SendAll(s, mac, 32)) return CS_OFFLINE;
    uint8_t ok = 0;
    if (!net::RecvAll(s, &ok, 1)) return CS_AUTHFAIL;
    return ok == 1 ? CS_ONLINE : CS_AUTHFAIL;
}

static HBITMAP DecodeJpeg(IWICImagingFactory* f, const uint8_t* p, size_t n, int& w, int& h)
{
    CPtr<IWICStream> st;
    if (FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromMemory(const_cast<BYTE*>(p), (DWORD)n))) return nullptr;
    CPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return nullptr;
    CPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, &fr))) return nullptr;
    CPtr<IWICFormatConverter> cv;
    if (FAILED(f->CreateFormatConverter(&cv))) return nullptr;
    if (FAILED(cv->Initialize(fr, GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return nullptr;
    UINT uw = 0, uh = 0;
    cv->GetSize(&uw, &uh);
    if (!uw || !uh) return nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)uw;
    bi.bmiHeader.biHeight = -(LONG)uh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hb = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hb) return nullptr;
    if (FAILED(cv->CopyPixels(nullptr, uw * 4, uw * 4 * uh, (BYTE*)bits))) {
        DeleteObject(hb);
        return nullptr;
    }
    w = (int)uw;
    h = (int)uh;
    return hb;
}

bool ScreenHidden(const Client* c)
{
    return c->privacy && c->consent != CON_GRANTED;
}

static void ClearScreen(Client* c)
{
    HBITMAP old;
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        old = c->bmp;
        c->bmp = nullptr;
    }
    if (old) DeleteObject(old);
}

static std::wstring LocalComputerName()
{
    wchar_t b[256] = L"";
    DWORD n = 256;
    GetComputerNameExW(ComputerNameDnsHostname, b, &n);
    return b;
}

static void ParseInfo(Client* c, const std::vector<uint8_t>& d)
{
    std::wstring text = net::FromUtf8(d.data(), d.size());
    bool privacy = false;
    for (auto& line : Split(text, L"\n"))
        if (line == L"privacy=1") privacy = true;
    c->privacy = privacy;
    std::lock_guard<std::mutex> lk(c->mtx);
    for (auto& line : Split(text, L"\n")) {
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == L"user") c->infoUser = v;
        else if (k == L"host") c->infoHost = v;
        else if (k == L"mac") c->infoMac = v;
        else if (k == L"ip") c->infoIp = v;
        else if (k == L"version") c->infoVersion = v;
    }
}

// 各端末ごとのワーカースレッド
static void Worker(Client* c, ClientEntry entry, Config cfg)
{
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, (void**)&wic);

    SOCKET s = INVALID_SOCKET;
    ULONGLONG lastShot = 0, lastPing = 0, lastUsage = 0;
    auto notify = [c] { PostMessageW(g_main, WM_APP_UPDATE, 0, (LPARAM)c); };
    auto disconnect = [&] {
        c->sock = INVALID_SOCKET;
        if (s != INVALID_SOCKET) {
            closesocket(s);
            s = INVALID_SOCKET;
            TransferOnDisconnect(c);
            ExecOnDisconnect(c);
        }
        // 許可は接続ごとなので、切れたら終わり
        c->consentEnd = false;
        if (c->consent.exchange(CON_NONE) != CON_NONE && c->privacy) {
            ClearScreen(c);
            PostMessageW(g_main, WM_APP_CONSENT, CR_LOST, (LPARAM)c);
        }
    };
    ULONGLONG lastConsentPoll = 0;
    const std::wstring myName = LocalComputerName();
    // 許可まわりの応答 (UTF-8 テキスト) を受け取る
    auto consentCmd = [&](uint32_t cmd, const std::string& req, std::string& resp) -> bool {
        uint32_t rc = 0;
        std::vector<uint8_t> d;
        if (!net::SendFrame(s, cmd, req.data(), (uint32_t)req.size()) || !net::RecvFrame(s, rc, d)) return false;
        resp.assign(d.begin(), d.end());
        if (rc != (cmd | RESP_FLAG)) resp = "err\tクライアントがプライバシーモードに対応していません";
        return true;
    };

    while (!c->stop) {
        if (s == INVALID_SOCKET) {
            if (c->status != CS_CONNECTING && c->status != CS_OFFLINE && c->status != CS_AUTHFAIL) {
                c->status = CS_CONNECTING;
                notify();
            }
            s = ConnectHost(entry.host, cfg.port, 1500);
            int st = CS_OFFLINE;
            if (s != INVALID_SOCKET) {
                c->sock = s;
                net::SetRecvTimeout(s, 8000);
                net::SetSendTimeout(s, 8000);
                st = Authenticate(s, cfg.password);
                if (st != CS_ONLINE) disconnect();
            }
            if (st != CS_ONLINE) {
                {
                    std::lock_guard<std::mutex> lk(c->mtx);
                    c->queue.clear(); // オフライン中のコマンドは破棄
                }
                if (c->status != st) { c->status = st; notify(); }
                WaitForSingleObject(c->wake, st == CS_AUTHFAIL ? 15000 : 4000);
                continue;
            }
            // 接続成功 → 端末情報を取得
            uint32_t rc = 0;
            std::vector<uint8_t> d;
            if (!net::SendFrame(s, CMD_INFO, nullptr, 0) || !net::RecvFrame(s, rc, d)) { disconnect(); continue; }
            if (rc == (CMD_INFO | RESP_FLAG)) {
                ParseInfo(c, d);
                PostMessageW(g_main, WM_APP_INFO, 0, (LPARAM)c);
            }
            if (ScreenHidden(c)) ClearScreen(c); // 以前の画面を残さない
            c->status = CS_ONLINE;
            lastShot = 0;
            lastPing = GetTickCount64();
            lastUsage = 0; // 接続できたらすぐに利用時間を受け取る
            notify();
        }

        // キューのコマンドを送信
        bool fail = false;
        for (;;) {
            QueuedCmd q;
            {
                std::lock_guard<std::mutex> lk(c->mtx);
                if (c->queue.empty()) break;
                q = std::move(c->queue.front());
                c->queue.pop_front();
            }
            if (!net::SendFrame(s, q.cmd, q.data.data(), (uint32_t)q.data.size())) { fail = true; break; }
            if (CmdHasReply(q.cmd)) {
                uint32_t rc = 0;
                std::vector<uint8_t> d;
                if (!net::RecvFrame(s, rc, d)) { fail = true; break; }
            }
            if (q.cmd == CMD_POWER) { fail = true; break; } // 電源操作後は切断して再接続待ちへ
        }
        if (fail) { disconnect(); continue; }

        // プライバシーモード: 利用者に許可を求める / 結果を確かめる / 許可を返す
        if (c->consentEnd.exchange(false)) {
            std::string r;
            if (!consentCmd(CMD_CONSENT_END, "", r)) { disconnect(); continue; }
            if (c->consent != CON_REQUEST) c->consent = CON_NONE;
            ClearScreen(c);
            notify();
        }
        if (c->consent == CON_REQUEST) {
            std::string r;
            if (!consentCmd(CMD_CONSENT_REQUEST, net::ToUtf8(L"from=" + myName), r)) { disconnect(); continue; }
            if (r == "granted") {
                c->consent = CON_GRANTED;
                c->refreshNow = true;
                PostMessageW(g_main, WM_APP_CONSENT, CR_GRANTED, (LPARAM)c);
            } else if (r == "asked") {
                c->consent = CON_WAITING;
                lastConsentPoll = GetTickCount64();
            } else {
                c->consent = CON_NONE;
                {
                    std::lock_guard<std::mutex> lk(c->mtx);
                    size_t tab = r.find('\t');
                    c->consentMsg = net::FromUtf8((const uint8_t*)r.data() + (tab == std::string::npos ? 0 : tab + 1),
                                                  r.size() - (tab == std::string::npos ? 0 : tab + 1));
                }
                PostMessageW(g_main, WM_APP_CONSENT, CR_ERROR, (LPARAM)c);
            }
        } else if (c->consent == CON_WAITING && GetTickCount64() - lastConsentPoll >= 700) {
            lastConsentPoll = GetTickCount64();
            std::string r;
            if (!consentCmd(CMD_CONSENT_POLL, "", r)) { disconnect(); continue; }
            if (r == "granted") {
                c->consent = CON_GRANTED;
                c->refreshNow = true;
                PostMessageW(g_main, WM_APP_CONSENT, CR_GRANTED, (LPARAM)c);
            } else if (r != "waiting") {
                c->consent = CON_NONE;
                PostMessageW(g_main, WM_APP_CONSENT, r == "denied" ? CR_DENIED : r == "timeout" ? CR_TIMEOUT : CR_LOST, (LPARAM)c);
            }
        }

        // ファイル転送 (少しずつ進める)
        bool xferBusy = false;
        if (!TransferStep(c, s, xferBusy)) { disconnect(); continue; }
        bool execBusy = false;
        if (!ExecStep(c, s, execBusy)) { disconnect(); continue; }
        xferBusy = xferBusy || execBusy;

        // 画面の要求
        bool remote = c->remoteActive;
        bool hidden = ScreenHidden(c); // プライバシーモードで許可がない間は画面を要求しない
        int interval = hidden ? 0 : remote ? cfg.remoteIntervalMs : ((c->visible || c->layoutVisible) ? cfg.intervalMs : 0);
        ULONGLONG now = GetTickCount64();
        bool force = c->refreshNow.exchange(false) && !hidden;
        if ((interval > 0 || force) && (force || lastShot == 0 || now - lastShot >= (ULONGLONG)interval)) {
            lastShot = now;
            ScreenReq rq{};
            rq.maxW = (uint16_t)std::clamp(remote ? c->remoteW.load() : std::max(c->wantW.load(), c->layoutW.load()), 16, 8192);
            rq.maxH = (uint16_t)std::clamp(remote ? c->remoteH.load() : std::max(c->wantH.load(), c->layoutH.load()), 16, 8192);
            rq.quality = (uint8_t)(remote ? cfg.remoteQuality : cfg.quality);
            uint32_t rc = 0;
            std::vector<uint8_t> d;
            if (!net::SendFrame(s, CMD_SCREEN, &rq, sizeof(rq)) || !net::RecvFrame(s, rc, d)) { disconnect(); continue; }
            if (rc == (CMD_SCREEN | RESP_FLAG) && d.size() > sizeof(ScreenRespHdr) && wic) {
                int w = 0, h = 0;
                HBITMAP hb = DecodeJpeg(wic, d.data() + sizeof(ScreenRespHdr), d.size() - sizeof(ScreenRespHdr), w, h);
                if (hb && ScreenHidden(c)) { DeleteObject(hb); hb = nullptr; } // 受信中に許可が終わった
                if (hb) {
                    HBITMAP old;
                    {
                        std::lock_guard<std::mutex> lk(c->mtx);
                        old = c->bmp;
                        c->bmp = hb;
                        c->bmpW = w;
                        c->bmpH = h;
                    }
                    if (old) DeleteObject(old);
                    notify();
                }
            } else if (rc == RESP_ERROR && c->privacy && c->consent == CON_GRANTED) {
                // 利用者が「終了」を押した / 別のユーザーに替わった → 許可が終わった
                c->consent = CON_NONE;
                ClearScreen(c);
                PostMessageW(g_main, WM_APP_CONSENT, CR_LOST, (LPARAM)c);
                notify();
            }
        }
        if (GetTickCount64() - lastPing >= 5000) {
            // 5 秒ごとに端末情報 (ログオン中のユーザー名など) を更新。生存確認も兼ねる
            lastPing = GetTickCount64();
            uint32_t rc = 0;
            std::vector<uint8_t> d;
            if (!net::SendFrame(s, CMD_INFO, nullptr, 0) || !net::RecvFrame(s, rc, d)) { disconnect(); continue; }
            if (rc == (CMD_INFO | RESP_FLAG)) {
                std::wstring before;
                { std::lock_guard<std::mutex> lk(c->mtx); before = c->infoUser; }
                ParseInfo(c, d);
                std::wstring after;
                { std::lock_guard<std::mutex> lk(c->mtx); after = c->infoUser; }
                if (before != after) notify();
            }
        }
        if (lastUsage == 0 || GetTickCount64() - lastUsage >= 60000) {
            // 利用時間 (クライアントがコントローラ不在の間も数えていた分を含む起動以降の累計) を受け取る
            lastUsage = GetTickCount64();
            uint32_t rc = 0;
            std::vector<uint8_t> d;
            if (!net::SendFrame(s, CMD_USAGE, nullptr, 0) || !net::RecvFrame(s, rc, d)) { disconnect(); continue; }
            if (rc == (CMD_USAGE | RESP_FLAG)) {
                auto* pk = new UsagePacket;
                {
                    std::lock_guard<std::mutex> lk(c->mtx);
                    pk->host = c->infoHost.empty() ? entry.host : c->infoHost;
                    pk->mac = c->infoMac;
                }
                pk->text.assign(d.begin(), d.end());
                if (!PostMessageW(g_main, WM_APP_USAGE, 0, (LPARAM)pk)) delete pk;
            }
        }

        DWORD wait = 1000;
        if (interval > 0) {
            LONGLONG remain = (LONGLONG)interval - (LONGLONG)(GetTickCount64() - lastShot);
            wait = (DWORD)std::clamp<LONGLONG>(remain, 5, 1000);
        }
        if (c->consent == CON_WAITING) wait = std::min<DWORD>(wait, 700);
        if (xferBusy) wait = 0; // 転送中は待たずに続ける
        WaitForSingleObject(c->wake, wait);
    }
    disconnect();
    if (SUCCEEDED(hrInit)) CoUninitialize();
}

static void StartWorker(Client* c)
{
    c->stop = false;
    c->status = CS_CONNECTING;
    if (!c->wake) c->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    c->th = std::thread(Worker, c, c->e, g_cfg);
}

static void StopWorker(Client* c)
{
    c->stop = true;
    if (c->wake) SetEvent(c->wake);
    SOCKET s = c->sock.load();
    if (s != INVALID_SOCKET) shutdown(s, SD_BOTH); // 受信待ちを即座に解除
    if (c->th.joinable()) c->th.join();
    std::lock_guard<std::mutex> lk(c->mtx);
    c->queue.clear();
}

static void Enqueue(Client* c, uint32_t cmd, const void* data, size_t len)
{
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        // マウス移動は直前の移動と合体させる
        if (cmd == CMD_MOUSE && len == sizeof(MouseReq) && ((const MouseReq*)data)->action == MA_MOVE &&
            !c->queue.empty() && c->queue.back().cmd == CMD_MOUSE &&
            ((const MouseReq*)c->queue.back().data.data())->action == MA_MOVE) {
            memcpy(c->queue.back().data.data(), data, len);
        } else {
            QueuedCmd q{ cmd, std::vector<uint8_t>((const uint8_t*)data, (const uint8_t*)data + len) };
            c->queue.push_back(std::move(q));
        }
    }
    SetEvent(c->wake);
}

// ================================================================ Wake on LAN
static std::set<ULONG> BroadcastTargets();
static int SendWol(const uint8_t mac[6])
{
    uint8_t pkt[102];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; ++i) memcpy(pkt + 6 + i * 6, mac, 6);

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    BOOL b = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&b, sizeof(b));
    std::set<ULONG> targets = BroadcastTargets();

    int sent = 0;
    int ports[2] = { g_cfg.wolPort, g_cfg.wolPort == 9 ? 7 : 9 };
    for (int rep = 0; rep < 2; ++rep) {
        for (ULONG t : targets) {
            for (int p : ports) {
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_port = htons((u_short)p);
                to.sin_addr.s_addr = t;
                if (sendto(s, (const char*)pkt, sizeof(pkt), 0, (sockaddr*)&to, sizeof(to)) == sizeof(pkt)) ++sent;
            }
        }
    }
    closesocket(s);
    return sent;
}

// 255.255.255.255 + 設定の送信先 + 各ネットワークアダプタのサブネット・ブロードキャスト
static std::set<ULONG> BroadcastTargets()
{
    std::set<ULONG> targets;
    IN_ADDR a{};
    if (InetPtonW(AF_INET, g_cfg.wolAddr.c_str(), &a) == 1) targets.insert(a.s_addr);
    targets.insert(INADDR_BROADCAST);

    // 各ネットワークアダプタのサブネット・ブロードキャストにも送る (NIC が複数あるコントローラPC対策)
    ULONG sz = 32 * 1024;
    std::vector<uint8_t> buf(sz);
    auto* aa = (IP_ADAPTER_ADDRESSES*)buf.data();
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG r = GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &sz);
    if (r == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        aa = (IP_ADAPTER_ADDRESSES*)buf.data();
        r = GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &sz);
    }
    if (r == NO_ERROR) {
        for (auto* ad = aa; ad; ad = ad->Next) {
            if (ad->OperStatus != IfOperStatusUp || ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* u = ad->FirstUnicastAddress; u; u = u->Next) {
                auto* sa = (const sockaddr_in*)u->Address.lpSockaddr;
                if (sa->sin_family != AF_INET || u->OnLinkPrefixLength == 0 || u->OnLinkPrefixLength > 30) continue;
                ULONG ip = ntohl(sa->sin_addr.s_addr);
                ULONG mask = 0xFFFFFFFFu << (32 - u->OnLinkPrefixLength);
                targets.insert(htonl(ip | ~mask));
            }
        }
    }
    return targets;
}

// ================================================================ レイアウト・描画
// ツールバーとステータスバーを除いた領域 (左: サムネイル / 仕切り / 右: リストビュー)
static RECT MainArea()
{
    RECT rc;
    GetClientRect(g_main, &rc);
    RECT sb{};
    if (g_status) GetWindowRect(g_status, &sb);
    rc.top += g_toolbarH;
    rc.bottom -= (sb.bottom - sb.top);
    if (rc.bottom < rc.top) rc.bottom = rc.top;
    return rc;
}

static RECT ListRect()
{
    RECT a = MainArea();
    int lw = (a.right - a.left) * g_cfg.listPercent / 100;
    return RECT{ a.right - lw, a.top, a.right, a.bottom };
}

static RECT SplitterRect()
{
    RECT l = ListRect();
    return RECT{ l.left - S(6), l.top, l.left, l.bottom };
}

static RECT GridRect()
{
    RECT a = MainArea();
    a.right = SplitterRect().left;
    if (a.right < a.left) a.right = a.left;
    return a;
}

static int PageCount()
{
    int n = (int)g_clients.size();
    return std::max(1, (n + g_cfg.perPage - 1) / g_cfg.perPage);
}

static int CaptionH() { return S(20); }

// index (ページ内位置) からタイル矩形を求める
static RECT TileRect(int slot)
{
    RECT g = GridRect();
    int cols = std::max(1, g_cfg.columns);
    int rows = std::max(1, (g_cfg.perPage + cols - 1) / cols);
    int tw = (g.right - g.left) / cols;
    int th = (g.bottom - g.top) / rows;
    int cx = slot % cols, cy = slot / cols;
    RECT r{ g.left + cx * tw, g.top + cy * th, g.left + (cx + 1) * tw, g.top + (cy + 1) * th };
    InflateRect(&r, -S(3), -S(3));
    return r;
}

static RECT ImageRect(const RECT& tile)
{
    RECT r = tile;
    r.top += CaptionH();
    InflateRect(&r, -S(2), -S(2));
    return r;
}

static void UpdateVisibility()
{
    int first = g_page * g_cfg.perPage;
    RECT img = ImageRect(TileRect(0));
    int w = std::max(16, (int)(img.right - img.left));
    int h = std::max(16, (int)(img.bottom - img.top));
    for (int i = 0; i < (int)g_clients.size(); ++i) {
        Client* c = g_clients[i].get();
        bool vis = i >= first && i < first + g_cfg.perPage && !IsIconic(g_main);
        bool was = c->visible.exchange(vis);
        c->wantW = w;
        c->wantH = h;
        if (vis && !was) { c->refreshNow = true; if (c->wake) SetEvent(c->wake); }
    }
}

static void SyncListSelection();
static void UpdateStatusBar()
{
    SyncListSelection();
    int online = 0, sel = 0, old = 0;
    for (auto& c : g_clients) {
        if (c->status == CS_ONLINE) ++online;
        if (c->selected) ++sel;
        if (IsOutdated(c.get())) ++old;
    }
    wchar_t buf[320];
    std::wstring oldText = old ? L" / 旧バージョン " + std::to_wstring(old) + L"台" : L"";
    swprintf_s(buf, L"登録 %d台 / 接続中 %d台 / 選択 %d台%s   (クリック:選択  ダブルクリック:リモート表示  右クリック:メニュー  ドラッグ:レイアウトへ配置  Ctrl+ホイール:サムネイル拡大縮小)",
               (int)g_clients.size(), online, sel, oldText.c_str());
    SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)buf);
    swprintf_s(buf, L"%d / %d ページ", g_page + 1, PageCount());
    SetWindowTextW(g_pageLabel, buf);
}

void DrawFitBitmap(HDC hdc, const RECT& box, HBITMAP bmp, int bw, int bh, RECT* outRect)
{
    int boxW = box.right - box.left, boxH = box.bottom - box.top;
    if (boxW <= 0 || boxH <= 0 || bw <= 0 || bh <= 0) return;
    double sc = std::min((double)boxW / bw, (double)boxH / bh);
    int dw = std::max(1, (int)(bw * sc)), dh = std::max(1, (int)(bh * sc));
    int dx = box.left + (boxW - dw) / 2, dy = box.top + (boxH - dh) / 2;
    HDC mem = CreateCompatibleDC(hdc);
    HGDIOBJ old = SelectObject(mem, bmp);
    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, nullptr);
    StretchBlt(hdc, dx, dy, dw, dh, mem, 0, 0, bw, bh, SRCCOPY);
    SelectObject(mem, old);
    DeleteDC(mem);
    if (outRect) *outRect = RECT{ dx, dy, dx + dw, dy + dh };
}

static void PaintGrid(HDC hdc, const RECT& clip)
{
    RECT g = GridRect();
    HBRUSH bg = CreateSolidBrush(RGB(236, 238, 242));
    FillRect(hdc, &g, bg);
    DeleteObject(bg);
    SetBkMode(hdc, TRANSPARENT);

    if (g_clients.empty()) {
        // 端末が1台もないときは、はじめ方の案内を出す
        const wchar_t* guide =
            L"端末が登録されていません\n\n"
            L"① クライアントPCに ClientAgent.exe をインストールします\n"
            L"② ツールバーの「設定」で、クライアントと同じ接続パスワードを入力します\n"
            L"③ ツールバーの「クライアント検索」を押すと、見つかった端末が自動で登録されます\n\n"
            L"(別のネットワークにある端末は「追加」で IP アドレスやホスト名を入力して登録できます)";
        SelectObject(hdc, g_font);
        SetTextColor(hdc, RGB(90, 96, 108));
        RECT calc = g;
        InflateRect(&calc, -S(24), 0);
        RECT tr = calc;
        DrawTextW(hdc, guide, -1, &calc, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
        tr.top += ((g.bottom - g.top) - (calc.bottom - calc.top)) / 2;
        DrawTextW(hdc, guide, -1, &tr, DT_CENTER | DT_WORDBREAK);
        return;
    }

    int first = g_page * g_cfg.perPage;
    for (int slot = 0; slot < g_cfg.perPage; ++slot) {
        int idx = first + slot;
        if (idx >= (int)g_clients.size()) break;
        Client* c = g_clients[idx].get();
        RECT t = TileRect(slot);
        RECT tmp;
        if (!IntersectRect(&tmp, &t, &clip)) continue;

        int st = c->status;
        COLORREF capCol = c->selected ? RGB(40, 110, 210)
                        : st == CS_ONLINE ? RGB(70, 80, 95)
                        : st == CS_AUTHFAIL ? RGB(170, 60, 50)
                        : RGB(150, 150, 155);
        HBRUSH frame = CreateSolidBrush(capCol);
        FillRect(hdc, &t, frame);
        DeleteObject(frame);

        RECT cap = t;
        cap.bottom = cap.top + CaptionH();
        std::wstring user, ip;
        {
            std::lock_guard<std::mutex> lk(c->mtx);
            user = c->infoUser;
        }
        std::wstring capText = c->e.name;
        if (c->e.name != c->e.host) capText += L" (" + c->e.host + L")";
        if (st == CS_ONLINE) capText += user.empty() ? std::wstring(L"  [サインイン前]") : L"  [" + user + L"]";
        if (st == CS_ONLINE && c->privacy) capText += L"  [プライバシー]";
        if (IsOutdated(c)) capText = L"【旧版 " + c->e.version + L"】 " + capText;
        SelectObject(hdc, g_fontBold);
        SetTextColor(hdc, RGB(255, 255, 255));
        RECT capTxt = cap;
        capTxt.left += S(5);
        capTxt.right -= S(4);
        if (c->selected) {
            DrawTextW(hdc, L"✔", -1, &capTxt, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
            capTxt.left += S(16);
        }
        DrawTextW(hdc, capText.c_str(), -1, &capTxt, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS | DT_NOPREFIX);

        RECT img = ImageRect(t);
        HBRUSH ib = CreateSolidBrush(st == CS_ONLINE ? RGB(20, 22, 26) : RGB(60, 62, 68));
        FillRect(hdc, &img, ib);
        DeleteObject(ib);

        bool drawn = false;
        if (st == CS_ONLINE) {
            std::lock_guard<std::mutex> lk(c->mtx);
            if (c->bmp) {
                DrawFitBitmap(hdc, img, c->bmp, c->bmpW, c->bmpH, nullptr);
                drawn = true;
            }
        }
        if (!drawn) {
            const wchar_t* msg = st == CS_ONLINE ? (c->consent == CON_WAITING || c->consent == CON_REQUEST ? L"オンライン\n(許可を待っています)"
                                                    : ScreenHidden(c) ? L"オンライン" : L"画面取得中...")
                               : st == CS_CONNECTING ? L"接続中..."
                               : st == CS_AUTHFAIL ? L"認証エラー\n(パスワード不一致)"
                               : L"オフライン";
            SelectObject(hdc, g_font);
            SetTextColor(hdc, RGB(200, 200, 205));
            RECT tr = img;
            RECT calc = tr;
            DrawTextW(hdc, msg, -1, &calc, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
            int th = calc.bottom - calc.top;
            tr.top += ((img.bottom - img.top) - th) / 2;
            DrawTextW(hdc, msg, -1, &tr, DT_CENTER | DT_WORDBREAK);
        }
    }
}

static int HitTest(int x, int y)
{
    POINT pt{ x, y };
    int first = g_page * g_cfg.perPage;
    for (int slot = 0; slot < g_cfg.perPage; ++slot) {
        int idx = first + slot;
        if (idx >= (int)g_clients.size()) break;
        RECT t = TileRect(slot);
        if (PtInRect(&t, pt)) return idx;
    }
    return -1;
}

static void InvalidateClient(Client* c)
{
    int first = g_page * g_cfg.perPage;
    for (int i = 0; i < (int)g_clients.size(); ++i) {
        if (g_clients[i].get() != c) continue;
        if (i >= first && i < first + g_cfg.perPage) {
            RECT t = TileRect(i - first);
            InvalidateRect(g_main, &t, FALSE);
        }
        break;
    }
}

// ================================================================ リストビュー (右側)
enum { LC_NAME, LC_IP, LC_MAC, LC_TODAY, LC_MONTH, LC_STATUS, LC_USER, LC_VER, LC_COUNT };

struct ListInfo {
    std::wstring cell[LC_COUNT];
    double key[LC_COUNT];
};
static std::map<const Client*, ListInfo> g_listInfo;

static std::wstring FmtHM(uint64_t sec)
{
    wchar_t b[32];
    swprintf_s(b, L"%llu:%02llu", (unsigned long long)(sec / 3600), (unsigned long long)((sec / 60) % 60));
    return b;
}

static void CreateList(HWND hw)
{
    g_list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS,
                             0, 0, 0, 0, hw, (HMENU)(INT_PTR)ID_LIST, g_hInst, nullptr);
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, TRUE);
    struct C { const wchar_t* t; int w; bool right; };
    const C cols[LC_COUNT] = {
        { L"端末名", 120, false }, { L"IPアドレス", 100, false }, { L"MACアドレス", 125, false },
        { L"今日の利用", 72, true }, { L"今月の利用", 72, true }, { L"状態", 72, false }, { L"ユーザー", 90, false },
        { L"バージョン", 70, false },
    };
    for (int i = 0; i < LC_COUNT; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.fmt = cols[i].right ? LVCFMT_RIGHT : LVCFMT_LEFT;
        c.cx = S(cols[i].w);
        c.pszText = const_cast<LPWSTR>(cols[i].t);
        ListView_InsertColumn(g_list, i, &c);
    }
}

static void UpdateListHeaderMark()
{
    static const wchar_t* names[LC_COUNT] = { L"端末名", L"IPアドレス", L"MACアドレス", L"今日の利用", L"今月の利用", L"状態", L"ユーザー", L"バージョン" };
    for (int i = 0; i < LC_COUNT; ++i) {
        std::wstring t = names[i];
        if (i == g_listSortCol) t += g_listSortAsc ? L" ▲" : L" ▼";
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT;
        c.pszText = &t[0];
        ListView_SetColumn(g_list, i, &c);
    }
}

// 表示内容を計算 (利用時間は記録から集計)
static void BuildListInfo()
{
    std::map<const Client*, std::pair<uint64_t, uint64_t>> usage;
    UsageActiveTotals(usage);
    const double NaN = std::numeric_limits<double>::quiet_NaN();
    g_listInfo.clear();
    for (auto& up : g_clients) {
        Client* c = up.get();
        ListInfo li;
        for (double& k : li.key) k = NaN;
        int st = c->status;
        std::wstring ip, user;
        {
            std::lock_guard<std::mutex> lk(c->mtx);
            ip = c->infoIp;
            user = c->infoUser;
        }
        IN_ADDR tmp;
        if (ip.empty() && InetPtonW(AF_INET, c->e.host.c_str(), &tmp) == 1) ip = c->e.host;
        li.cell[LC_NAME] = c->e.name;
        li.cell[LC_IP] = ip.empty() ? L"-" : ip;
        if (!ip.empty() && InetPtonW(AF_INET, ip.c_str(), &tmp) == 1) li.key[LC_IP] = (double)ntohl(tmp.s_addr);
        li.cell[LC_MAC] = c->e.mac.empty() ? L"-" : c->e.mac;
        auto it = usage.find(c);
        uint64_t today = it != usage.end() ? it->second.first : 0, month = it != usage.end() ? it->second.second : 0;
        li.cell[LC_TODAY] = FmtHM(today);
        li.key[LC_TODAY] = (double)today;
        li.cell[LC_MONTH] = FmtHM(month);
        li.key[LC_MONTH] = (double)month;
        li.cell[LC_STATUS] = st == CS_ONLINE ? L"接続中" : st == CS_AUTHFAIL ? L"認証エラー" : st == CS_CONNECTING ? L"接続試行中" : L"オフライン";
        li.key[LC_STATUS] = st == CS_ONLINE ? 0 : st == CS_CONNECTING ? 1 : st == CS_AUTHFAIL ? 2 : 3;
        li.cell[LC_USER] = st != CS_ONLINE ? L"-" : user.empty() ? L"(サインイン前)" : user;
        li.cell[LC_VER] = c->e.version.empty() ? L"-" : c->e.version + (IsOutdated(c) ? L" (旧)" : L"");
        if (!c->e.version.empty()) { // 2.4.0 → 2004000 のように数値化して並べ替え
            auto f = Split(c->e.version, L".");
            double k = 0;
            for (size_t i = 0; i < 3; ++i) k = k * 1000 + (i < f.size() ? _wtoi(f[i].c_str()) : 0);
            li.key[LC_VER] = k;
        }
        g_listInfo[c] = li;
    }
}

static int CALLBACK ListCompare(LPARAM a, LPARAM b, LPARAM)
{
    auto ia = g_listInfo.find((const Client*)a), ib = g_listInfo.find((const Client*)b);
    if (ia == g_listInfo.end() || ib == g_listInfo.end()) return 0;
    const ListInfo& x = ia->second;
    const ListInfo& y = ib->second;
    int col = g_listSortCol, r = 0;
    double kx = x.key[col], ky = y.key[col];
    if (kx == kx && ky == ky) r = kx < ky ? -1 : kx > ky ? 1 : 0;
    else if (kx == kx) r = -1; // 値なしは後ろへ
    else if (ky == ky) r = 1;
    else r = NaturalLess(x.cell[col], y.cell[col]) ? -1 : NaturalLess(y.cell[col], x.cell[col]) ? 1 : 0;
    if (!g_listSortAsc) r = -r;
    if (r == 0) r = NaturalLess(x.cell[LC_NAME], y.cell[LC_NAME]) ? -1 : NaturalLess(y.cell[LC_NAME], x.cell[LC_NAME]) ? 1 : 0;
    return r;
}

// 端末の増減に合わせて行を作り直し、文字と選択状態を更新して並べ替える
static void UpdateList()
{
    if (!g_list) return;
    BuildListInfo();
    g_listSyncing = true;
    int n = ListView_GetItemCount(g_list);
    bool rebuild = n != (int)g_clients.size();
    for (int i = 0; i < n && !rebuild; ++i) {
        LVITEMW it{};
        it.mask = LVIF_PARAM;
        it.iItem = i;
        ListView_GetItem(g_list, &it);
        if (!FindClient((Client*)it.lParam)) rebuild = true;
    }
    if (rebuild) {
        SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(g_list);
        for (size_t i = 0; i < g_clients.size(); ++i) {
            LVITEMW it{};
            it.mask = LVIF_TEXT | LVIF_PARAM;
            it.iItem = (int)i;
            it.pszText = const_cast<LPWSTR>(L"");
            it.lParam = (LPARAM)g_clients[i].get();
            ListView_InsertItem(g_list, &it);
        }
        SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
        n = ListView_GetItemCount(g_list);
    }
    wchar_t buf[256];
    for (int i = 0; i < n; ++i) {
        LVITEMW it{};
        it.mask = LVIF_PARAM;
        it.iItem = i;
        ListView_GetItem(g_list, &it);
        Client* c = (Client*)it.lParam;
        auto f = g_listInfo.find(c);
        if (f == g_listInfo.end()) continue;
        for (int col = 0; col < LC_COUNT; ++col) {
            buf[0] = 0;
            ListView_GetItemText(g_list, i, col, buf, 256);
            if (f->second.cell[col] != buf) ListView_SetItemText(g_list, i, col, const_cast<LPWSTR>(f->second.cell[col].c_str()));
        }
        UINT want = c->selected ? LVIS_SELECTED : 0;
        if ((ListView_GetItemState(g_list, i, LVIS_SELECTED) & LVIS_SELECTED) != want)
            ListView_SetItemState(g_list, i, want, LVIS_SELECTED);
    }
    ListView_SortItems(g_list, ListCompare, 0);
    g_listSyncing = false;
}

// タイルの選択状態だけをリストへ反映
static void SyncListSelection()
{
    if (!g_list) return;
    g_listSyncing = true;
    int n = ListView_GetItemCount(g_list);
    for (int i = 0; i < n; ++i) {
        LVITEMW it{};
        it.mask = LVIF_PARAM;
        it.iItem = i;
        ListView_GetItem(g_list, &it);
        Client* c = FindClient((Client*)it.lParam);
        if (!c) continue;
        UINT want = c->selected ? LVIS_SELECTED : 0;
        if ((ListView_GetItemState(g_list, i, LVIS_SELECTED) & LVIS_SELECTED) != want)
            ListView_SetItemState(g_list, i, want, LVIS_SELECTED);
    }
    g_listSyncing = false;
}

static int ClientIndex(Client* c)
{
    for (size_t i = 0; i < g_clients.size(); ++i)
        if (g_clients[i].get() == c) return (int)i;
    return -1;
}

// ================================================================ 対象選択と一括操作
std::vector<Client*> SelectedClients()
{
    std::vector<Client*> v;
    for (auto& c : g_clients)
        if (c->selected) v.push_back(c.get());
    return v;
}

// 選択がなければ全台を対象にするか確認する
static std::vector<Client*> GetTargets(const wchar_t* action)
{
    auto v = SelectedClients();
    if (!v.empty()) return v;
    if (g_clients.empty()) return v;
    wchar_t buf[256];
    swprintf_s(buf, L"端末が選択されていません。\n登録されている全 %d 台に「%s」を実行しますか？", (int)g_clients.size(), action);
    if (MessageBoxW(g_main, buf, kAppTitle, MB_YESNO | MB_ICONQUESTION) != IDYES) return {};
    for (auto& c : g_clients) v.push_back(c.get());
    return v;
}

static void DoWol(const std::vector<Client*>& targets)
{
    int ok = 0;
    std::wstring noMac;
    for (Client* c : targets) {
        uint8_t mac[6];
        if (ParseMac(c->e.mac, mac)) {
            if (SendWol(mac) > 0) ++ok;
        } else {
            if (!noMac.empty()) noMac += L", ";
            noMac += c->e.name;
        }
        Sleep(10);
    }
    std::wstring msg = std::to_wstring(ok) + L" 台に Wake on LAN パケットを送信しました。";
    if (!noMac.empty())
        msg += L"\n\nMACアドレス未登録のため送信できなかった端末:\n" + noMac +
               L"\n\n(一度クライアントに接続できるとMACは自動登録されます。編集から手入力も可能です)";
    MessageBoxW(g_main, msg.c_str(), kAppTitle, MB_OK | (noMac.empty() ? MB_ICONINFORMATION : MB_ICONWARNING));
}

static void DoPower(const std::vector<Client*>& targets, uint8_t action, bool confirm)
{
    if (targets.empty()) return;
    const wchar_t* name = action == PA_REBOOT ? L"再起動" : action == PA_LOGOFF ? L"ログオフ" : L"シャットダウン";
    if (confirm) {
        wchar_t buf[256];
        swprintf_s(buf, L"%d 台を%sします。よろしいですか？%s", (int)targets.size(), name,
                   g_cfg.force ? L"\n(強制モード: ユーザーの未保存の作業は失われます)" : L"");
        if (MessageBoxW(g_main, buf, kAppTitle, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
    }
    PowerReq p{ action, (uint8_t)(g_cfg.force ? 1 : 0) };
    int sent = 0;
    std::wstring offline;
    for (Client* c : targets) {
        if (c->status == CS_ONLINE) {
            Enqueue(c, CMD_POWER, &p, sizeof(p));
            ++sent;
        } else {
            if (!offline.empty()) offline += L", ";
            offline += c->e.name;
        }
    }
    std::wstring msg = std::to_wstring(sent) + L" 台に" + name + L"を指示しました。";
    if (!offline.empty()) msg += L"\n\n未接続のため送信しなかった端末:\n" + offline;
    SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)msg.substr(0, msg.find(L'\n')).c_str());
    if (!offline.empty()) MessageBoxW(g_main, msg.c_str(), kAppTitle, MB_OK | MB_ICONINFORMATION);
}

static std::wstring g_msgText;
static INT_PTR CALLBACK MessageDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG:
        SetDlgItemTextW(dlg, IDC_MSGTEXT, g_msgText.c_str());
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            g_msgText = GetDlgText(dlg, IDC_MSGTEXT);
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void DoMessage(const std::vector<Client*>& targets, HWND owner)
{
    if (targets.empty()) return;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_MESSAGE), owner, MessageDlgProc) != IDOK) return;
    std::wstring t = Trim(g_msgText);
    if (t.empty()) return;
    std::string u = net::ToUtf8(t);
    int sent = 0;
    for (Client* c : targets)
        if (c->status == CS_ONLINE) { Enqueue(c, CMD_MESSAGE, u.data(), u.size()); ++sent; }
    std::wstring msg = std::to_wstring(sent) + L" 台にメッセージを送信しました。";
    SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)msg.c_str());
}

// ================================================================ リモート操作ウインドウ
struct RemoteState {
    Client* c;
    bool control = false; // 開いた直後は表示のみ。ウインドウをクリックすると操作開始
    bool swallowUp = false; // 操作開始に使ったクリックのボタンアップを送らない
    RECT imgRect{};
    bool capture = false;
};

Client* FindClient(Client* p)
{
    for (auto& c : g_clients)
        if (c.get() == p) return p;
    return nullptr;
}

// プライバシーモードのクライアントに、リモート操作の許可を求める
static void RequestConsent(Client* c, HWND owner)
{
    if (c->status != CS_ONLINE) return;
    std::wstring msg;
    if (c->consent == CON_REQUEST || c->consent == CON_WAITING) {
        msg = c->e.name + L": 利用者の許可を待っています...";
    } else {
        std::wstring q = c->e.name + L" (" + c->e.host + L") はプライバシーモードです。\n\n"
                         L"クライアントにリモート接続要求メッセージを表示してよろしいですか？\n"
                         L"(利用者が許可すると、画面の表示とリモート操作ができるようになります)";
        if (MessageBoxW(owner, q.c_str(), kAppTitle, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
        c->consent = CON_REQUEST;
        if (c->wake) SetEvent(c->wake);
        msg = c->e.name + L": 利用者に許可を求めています...";
        InvalidateClient(c);
        if (c->remoteWnd) InvalidateRect(c->remoteWnd, nullptr, FALSE);
    }
    SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)msg.c_str());
}

static void OnConsentResult(Client* c, int result)
{
    std::wstring msg;
    switch (result) {
    case CR_GRANTED:
        msg = c->e.name + L": 利用者がリモート操作を許可しました";
        SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)msg.c_str());
        if (c->remoteWnd) InvalidateRect(c->remoteWnd, nullptr, FALSE);
        OpenRemote(c);
        break;
    case CR_DENIED:
    case CR_TIMEOUT:
    case CR_ERROR: {
        if (result == CR_DENIED) msg = c->e.name + L": 利用者がリモート操作を許可しませんでした。";
        else if (result == CR_TIMEOUT) msg = c->e.name + L": 利用者から応答がありませんでした。";
        else {
            std::lock_guard<std::mutex> lk(c->mtx);
            msg = c->e.name + L": 許可を求められませんでした。\n" + c->consentMsg;
        }
        SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)msg.substr(0, msg.find(L'\n')).c_str());
        if (c->remoteWnd) InvalidateRect(c->remoteWnd, nullptr, FALSE);
        MessageBoxW(c->remoteWnd ? c->remoteWnd : g_main, msg.c_str(), kAppTitle, MB_OK | MB_ICONINFORMATION);
        break;
    }
    case CR_LOST:
        msg = c->e.name + L": リモート操作の許可が終了しました";
        SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)msg.c_str());
        if (c->remoteWnd) {
            SendMessageW(c->remoteWnd, WM_APP_CONSENT, CR_LOST, (LPARAM)c); // 表示のみに戻す
            InvalidateRect(c->remoteWnd, nullptr, FALSE);
        }
        break;
    }
    InvalidateClient(c);
    LayoutOnClientUpdated(c);
}

void OpenRemote(Client* c)
{
    if (!c->remoteWnd && ScreenHidden(c)) { RequestConsent(c, g_main); return; }
    if (c->remoteWnd) {
        ShowWindow(c->remoteWnd, SW_RESTORE);
        SetForegroundWindow(c->remoteWnd);
        return;
    }
    std::wstring title = L"リモート操作 - " + c->e.name + L" (" + c->e.host + L")";
    auto* rs = new RemoteState{ c };
    HMENU menu = CreateMenu();
    HMENU sub = CreatePopupMenu();
    AppendMenuW(sub, MF_STRING, IDM_R_CONTROL, L"リモート操作中 (画面クリックで開始 / 他のウインドウへ切り替えで終了)");
    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sub, MF_STRING, IDM_R_SAS, L"Ctrl+Alt+Del を送信");
    AppendMenuW(sub, MF_STRING, IDM_R_CTRLESC, L"スタートメニューを開く (Ctrl+Esc)");
    AppendMenuW(sub, MF_STRING, IDM_R_WIN, L"Windowsキーを送信");
    AppendMenuW(sub, MF_STRING, IDM_R_ALTTAB, L"Alt+Tab を送信");
    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sub, MF_STRING, IDM_R_MESSAGE, L"メッセージ送信...");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub, L"操作");

    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int w = (wa.right - wa.left) * 3 / 4, h = (wa.bottom - wa.top) * 3 / 4;
    HWND hw = CreateWindowExW(0, kRemoteClass, title.c_str(), WS_OVERLAPPEDWINDOW,
                              wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                              nullptr, menu, g_hInst, rs);
    if (!hw) { delete rs; return; }
    c->remoteWnd = hw;
    ShowWindow(hw, SW_SHOW);
}

static bool MapToRemote(RemoteState* rs, int x, int y, uint16_t& nx, uint16_t& ny)
{
    RECT r = rs->imgRect;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 1 || h <= 1) return false;
    int px = std::clamp(x - (int)r.left, 0, w - 1);
    int py = std::clamp(y - (int)r.top, 0, h - 1);
    nx = (uint16_t)((px * 65535LL) / (w - 1));
    ny = (uint16_t)((py * 65535LL) / (h - 1));
    return true;
}

static void SendMouse(RemoteState* rs, uint8_t action, uint8_t button, int x, int y, int16_t wheel = 0)
{
    if (!rs->control || rs->c->status != CS_ONLINE || ScreenHidden(rs->c)) return;
    MouseReq m{};
    if (!MapToRemote(rs, x, y, m.x, m.y)) return;
    m.action = action;
    m.button = button;
    m.wheel = wheel;
    Enqueue(rs->c, CMD_MOUSE, &m, sizeof(m));
}

static void SendKey(Client* c, UINT vk, UINT scan, bool ext, bool up)
{
    if (ScreenHidden(c)) return;
    KeyReq k{};
    k.vk = (uint16_t)vk;
    k.scan = (uint16_t)scan;
    k.flags = (uint8_t)((up ? 1 : 0) | (ext ? 2 : 0));
    Enqueue(c, CMD_KEY, &k, sizeof(k));
}

static void SendCombo(Client* c, std::initializer_list<UINT> keys)
{
    std::vector<UINT> v(keys);
    for (UINT k : v) SendKey(c, k, MapVirtualKeyW(k, MAPVK_VK_TO_VSC), k == VK_LWIN, false);
    for (auto it = v.rbegin(); it != v.rend(); ++it) SendKey(c, *it, MapVirtualKeyW(*it, MAPVK_VK_TO_VSC), *it == VK_LWIN, true);
}

// 表示のみ ⇔ リモート操作 の切り替え
static void SetRemoteControl(HWND hw, RemoteState* rs, bool on)
{
    if (on && ScreenHidden(rs->c)) on = false; // プライバシーモードで許可がない
    if (rs->control == on) return;
    rs->control = on;
    CheckMenuItem(GetMenu(hw), IDM_R_CONTROL, on ? MF_CHECKED : MF_UNCHECKED);
    std::wstring title = std::wstring(on ? L"リモート操作中 - " : L"表示のみ - ") + rs->c->e.name + L" (" + rs->c->e.host + L")";
    if (on) title += L"   [他のウインドウに切り替えると表示のみに戻ります]";
    else title += L"   [画面をクリックするとリモート操作を開始します]";
    SetWindowTextW(hw, title.c_str());
    if (!on && GetCapture() == hw) ReleaseCapture();
    InvalidateRect(hw, nullptr, FALSE);
}

static LRESULT CALLBACK RemoteProc(HWND hw, UINT m, WPARAM w, LPARAM l)
{
    auto* rs = (RemoteState*)GetWindowLongPtrW(hw, GWLP_USERDATA);
    switch (m) {
    case WM_CREATE: {
        auto* cs = (CREATESTRUCTW*)l;
        rs = (RemoteState*)cs->lpCreateParams;
        SetWindowLongPtrW(hw, GWLP_USERDATA, (LONG_PTR)rs);
        rs->c->remoteActive = true;
        ImmAssociateContextEx(hw, nullptr, 0); // コントローラPC側のIMEを無効化 (キーをそのままクライアントPCへ送る)
        rs->control = true;
        SetRemoteControl(hw, rs, false); // タイトルを「表示のみ」にする
        return 0;
    }
    case WM_SIZE: {
        if (!rs) break;
        int cw = LOWORD(l), ch = HIWORD(l);
        if (cw > 0 && ch > 0) {
            rs->c->remoteW = cw;
            rs->c->remoteH = ch;
            rs->c->refreshNow = true;
            if (rs->c->wake) SetEvent(rs->c->wake);
        }
        InvalidateRect(hw, nullptr, FALSE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hw, &ps);
        RECT rc;
        GetClientRect(hw, &rc);
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP mb = CreateCompatibleBitmap(hdc, std::max(1, (int)rc.right), std::max(1, (int)rc.bottom));
        HGDIOBJ old = SelectObject(mem, mb);
        FillRect(mem, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        bool drawn = false;
        if (rs) {
            std::lock_guard<std::mutex> lk(rs->c->mtx);
            if (rs->c->bmp && rs->c->status == CS_ONLINE) {
                DrawFitBitmap(mem, rc, rs->c->bmp, rs->c->bmpW, rs->c->bmpH, &rs->imgRect);
                drawn = true;
            }
        }
        if (!drawn && rs) {
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, RGB(220, 220, 220));
            SelectObject(mem, g_font);
            int cs = rs->c->consent;
            const wchar_t* t = rs->c->status != CS_ONLINE ? L"接続されていません"
                             : (cs == CON_REQUEST || cs == CON_WAITING) ? L"利用者の許可を待っています..."
                             : ScreenHidden(rs->c) ? L"リモート操作の許可が終了しました。\n\n画面をクリックすると、もう一度利用者に許可を求めます。"
                             : L"画面を取得しています...";
            RECT calc = rc;
            DrawTextW(mem, t, -1, &calc, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
            RECT tr = rc;
            tr.top += ((rc.bottom - rc.top) - (calc.bottom - calc.top)) / 2;
            DrawTextW(mem, t, -1, &tr, DT_CENTER | DT_WORDBREAK);
        }
        if (rs && !rs->control && rs->c->status == CS_ONLINE && !ScreenHidden(rs->c)) {
            // 表示のみの間は上部に案内を出す
            const wchar_t* t = L"表示のみ  ―  画面をクリックするとリモート操作を開始します";
            SelectObject(mem, g_fontBold);
            RECT calc{ 0, 0, 0, 0 };
            DrawTextW(mem, t, -1, &calc, DT_CALCRECT | DT_SINGLELINE);
            int bw = calc.right + S(24), bh = calc.bottom + S(10);
            RECT band{ (rc.right - bw) / 2, S(8), (rc.right + bw) / 2, S(8) + bh };
            HBRUSH bb = CreateSolidBrush(RGB(30, 90, 200));
            FillRect(mem, &band, bb);
            DeleteObject(bb);
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, RGB(255, 255, 255));
            DrawTextW(mem, t, -1, &band, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(mb);
        DeleteDC(mem);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (rs) SendMouse(rs, MA_MOVE, 0, GET_X_LPARAM(l), GET_Y_LPARAM(l));
        return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK:
        if (rs && !rs->control) {
            // 最初のクリックは「操作開始」の合図として使い、クライアントには送らない
            if (rs->c->status == CS_ONLINE && ScreenHidden(rs->c)) { rs->swallowUp = true; RequestConsent(rs->c, hw); return 0; }
            if (rs->c->status == CS_ONLINE) SetRemoteControl(hw, rs, true);
            rs->swallowUp = true;
            return 0;
        }
        if (rs) {
            uint8_t b = (m == WM_RBUTTONDOWN || m == WM_RBUTTONDBLCLK) ? BTN_RIGHT
                      : (m == WM_MBUTTONDOWN || m == WM_MBUTTONDBLCLK) ? BTN_MIDDLE : BTN_LEFT;
            SetCapture(hw);
            SendMouse(rs, MA_DOWN, b, GET_X_LPARAM(l), GET_Y_LPARAM(l));
        }
        return 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        if (rs && rs->swallowUp) { rs->swallowUp = false; return 0; }
        if (rs) {
            uint8_t b = m == WM_RBUTTONUP ? BTN_RIGHT : m == WM_MBUTTONUP ? BTN_MIDDLE : BTN_LEFT;
            SendMouse(rs, MA_UP, b, GET_X_LPARAM(l), GET_Y_LPARAM(l));
            if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON))) ReleaseCapture();
        }
        return 0;
    case WM_ACTIVATE:
        // 他のウインドウに切り替えたら表示のみに戻す (カーソルを奪い続けないように)
        if (rs && LOWORD(w) == WA_INACTIVE) SetRemoteControl(hw, rs, false);
        break;
    case WM_MOUSEWHEEL:
        if (rs && rs->control) {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ScreenToClient(hw, &pt);
            SendMouse(rs, MA_WHEEL, 0, pt.x, pt.y, (int16_t)GET_WHEEL_DELTA_WPARAM(w));
        }
        return 0;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        if (rs && rs->control && rs->c->status == CS_ONLINE) {
            bool up = (m == WM_KEYUP || m == WM_SYSKEYUP);
            UINT scan = (UINT)((l >> 16) & 0xFF);
            bool ext = ((l >> 24) & 1) != 0;
            SendKey(rs->c, (UINT)w, scan, ext, up);
            return 0;
        }
        break;
    case WM_SYSCHAR:
        if (rs && rs->control) return 0; // Alt+文字 でメニューが開かないようにする
        break;
    case WM_COMMAND:
        if (!rs) break;
        switch (LOWORD(w)) {
        case IDM_R_CONTROL:
            SetRemoteControl(hw, rs, !rs->control);
            return 0;
        case IDM_R_SAS:     if (!ScreenHidden(rs->c)) Enqueue(rs->c, CMD_SAS, nullptr, 0); return 0;
        case IDM_R_CTRLESC: SendCombo(rs->c, { VK_CONTROL, VK_ESCAPE }); return 0;
        case IDM_R_WIN:     SendCombo(rs->c, { VK_LWIN }); return 0;
        case IDM_R_ALTTAB:  SendCombo(rs->c, { VK_MENU, VK_TAB }); return 0;
        case IDM_R_MESSAGE: DoMessage({ rs->c }, hw); return 0;
        }
        break;
    case WM_APP_CONSENT: // 許可が終わった
        if (rs) SetRemoteControl(hw, rs, false);
        return 0;
    case WM_DESTROY:
        if (rs) {
            if (rs->c->privacy && rs->c->consent != CON_NONE) {
                // リモート操作を終えたら許可を返す (クライアント側の「リモート操作中」表示も閉じる)
                rs->c->consent = CON_NONE;
                rs->c->consentEnd = true;
                ClearScreen(rs->c);
                InvalidateClient(rs->c);
                LayoutOnClientUpdated(rs->c);
            }
            rs->c->remoteActive = false;
            rs->c->remoteWnd = nullptr;
            rs->c->refreshNow = true;
            if (rs->c->wake) SetEvent(rs->c->wake);
            delete rs;
            SetWindowLongPtrW(hw, GWLP_USERDATA, 0);
        }
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

// ================================================================ ダイアログ
static INT_PTR CALLBACK SettingsDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG:
        SetDlgItemInt(dlg, IDC_PORT, g_cfg.port, FALSE);
        SetDlgItemTextW(dlg, IDC_PASSWORD, g_cfg.password.c_str());
        SetDlgItemInt(dlg, IDC_COLUMNS, g_cfg.columns, FALSE);
        SetDlgItemInt(dlg, IDC_PERPAGE, g_cfg.perPage, FALSE);
        SetDlgItemInt(dlg, IDC_INTERVAL, g_cfg.intervalMs, FALSE);
        SetDlgItemInt(dlg, IDC_QUALITY, g_cfg.quality, FALSE);
        SetDlgItemInt(dlg, IDC_REMOTEINTERVAL, g_cfg.remoteIntervalMs, FALSE);
        SetDlgItemInt(dlg, IDC_REMOTEQUALITY, g_cfg.remoteQuality, FALSE);
        CheckDlgButton(dlg, IDC_FORCE, g_cfg.force ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextW(dlg, IDC_WOLADDR, g_cfg.wolAddr.c_str());
        SetDlgItemInt(dlg, IDC_WOLPORT, g_cfg.wolPort, FALSE);
        CheckDlgButton(dlg, IDC_DISCHOST, g_cfg.discUseHostname ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            Config c = g_cfg;
            c.port = std::clamp((int)GetDlgItemInt(dlg, IDC_PORT, nullptr, FALSE), 1, 65534);
            c.password = GetDlgText(dlg, IDC_PASSWORD);
            c.columns = std::clamp((int)GetDlgItemInt(dlg, IDC_COLUMNS, nullptr, FALSE), 1, 20);
            c.perPage = std::clamp((int)GetDlgItemInt(dlg, IDC_PERPAGE, nullptr, FALSE), 1, 400);
            c.intervalMs = std::clamp((int)GetDlgItemInt(dlg, IDC_INTERVAL, nullptr, FALSE), 100, 600000);
            c.quality = std::clamp((int)GetDlgItemInt(dlg, IDC_QUALITY, nullptr, FALSE), 1, 100);
            c.remoteIntervalMs = std::clamp((int)GetDlgItemInt(dlg, IDC_REMOTEINTERVAL, nullptr, FALSE), 30, 60000);
            c.remoteQuality = std::clamp((int)GetDlgItemInt(dlg, IDC_REMOTEQUALITY, nullptr, FALSE), 1, 100);
            c.force = IsDlgButtonChecked(dlg, IDC_FORCE) == BST_CHECKED;
            c.wolAddr = Trim(GetDlgText(dlg, IDC_WOLADDR));
            if (c.wolAddr.empty()) c.wolAddr = L"255.255.255.255";
            c.wolPort = std::clamp((int)GetDlgItemInt(dlg, IDC_WOLPORT, nullptr, FALSE), 1, 65535);
            c.discUseHostname = IsDlgButtonChecked(dlg, IDC_DISCHOST) == BST_CHECKED;
            g_cfg = c;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static std::vector<ClientEntry> g_newEntries;
static INT_PTR CALLBACK AddDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG:
        g_newEntries.clear();
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            std::wstring text = GetDlgText(dlg, IDC_LINES);
            std::vector<ClientEntry> out;
            std::wstring errors;
            for (auto& raw : Split(text, L"\n")) {
                std::wstring line = Trim(raw);
                if (line.empty() || line[0] == L'#') continue;
                auto f = Split(line, L",\t");
                ClientEntry e;
                if (f.size() == 1) { e.host = f[0]; }
                else { e.name = f[0]; e.host = f[1]; if (f.size() >= 3) e.mac = f[2]; }
                if (e.host.empty()) { errors += line + L"\n"; continue; }
                // IP範囲 a.b.c.d-e
                size_t dash = e.host.find(L'-');
                size_t lastDot = e.host.rfind(L'.');
                IN_ADDR tmp;
                if (dash != std::wstring::npos && lastDot != std::wstring::npos && dash > lastDot &&
                    InetPtonW(AF_INET, e.host.substr(0, dash).c_str(), &tmp) == 1) {
                    std::wstring prefix = e.host.substr(0, lastDot + 1);
                    int a = _wtoi(e.host.substr(lastDot + 1, dash - lastDot - 1).c_str());
                    int b = _wtoi(e.host.substr(dash + 1).c_str());
                    if (a < 0 || b > 255 || a > b) { errors += line + L"\n"; continue; }
                    for (int i = a; i <= b; ++i) {
                        ClientEntry r;
                        r.host = prefix + std::to_wstring(i);
                        r.name = r.host;
                        out.push_back(r);
                    }
                    continue;
                }
                if (e.name.empty()) e.name = e.host;
                if (!e.mac.empty()) {
                    uint8_t mac[6];
                    if (!ParseMac(e.mac, mac)) { errors += line + L"  (MAC形式不正)\n"; continue; }
                }
                out.push_back(e);
            }
            if (!errors.empty()) {
                std::wstring msg = L"次の行を解釈できませんでした:\n\n" + errors;
                MessageBoxW(dlg, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            g_newEntries = out;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static ClientEntry g_editEntry;
static INT_PTR CALLBACK EditDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG:
        SetDlgItemTextW(dlg, IDC_NAME, g_editEntry.name.c_str());
        SetDlgItemTextW(dlg, IDC_HOST, g_editEntry.host.c_str());
        SetDlgItemTextW(dlg, IDC_MAC, g_editEntry.mac.c_str());
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            ClientEntry e;
            e.name = Trim(GetDlgText(dlg, IDC_NAME));
            e.host = Trim(GetDlgText(dlg, IDC_HOST));
            e.mac = Trim(GetDlgText(dlg, IDC_MAC));
            if (e.host.empty()) {
                MessageBoxW(dlg, L"ホスト名またはIPアドレスを入力してください。", kAppTitle, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            uint8_t mac[6];
            if (!e.mac.empty() && !ParseMac(e.mac, mac)) {
                MessageBoxW(dlg, L"MACアドレスの形式が正しくありません。\n例) 00-11-22-33-44-55", kAppTitle, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            if (e.name.empty()) e.name = e.host;
            g_editEntry = e;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}


// ================================================================ クライアント検索・自動登録
static void RefreshAll();
struct FoundClient {
    std::wstring host, ip, mac, user;
    bool authOk = false;
};

std::wstring NormMac(const std::wstring& s)
{
    uint8_t m[6];
    if (!ParseMac(s, m)) return L"";
    wchar_t b[16];
    swprintf_s(b, L"%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

static std::wstring FormatMac(const std::wstring& s)
{
    uint8_t m[6];
    if (!ParseMac(s, m)) return L"";
    wchar_t b[24];
    swprintf_s(b, L"%02X-%02X-%02X-%02X-%02X-%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

// 数字部分を数値として比較する (PC-2 < PC-10, 192.168.1.9 < 192.168.1.10)
bool NaturalLess(const std::wstring& a, const std::wstring& b)
{
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (iswdigit(a[i]) && iswdigit(b[j])) {
            size_t i2 = i, j2 = j;
            while (i2 < a.size() && iswdigit(a[i2])) ++i2;
            while (j2 < b.size() && iswdigit(b[j2])) ++j2;
            std::wstring na = a.substr(i, i2 - i), nb = b.substr(j, j2 - j);
            na.erase(0, std::min(na.find_first_not_of(L'0'), na.size()));
            nb.erase(0, std::min(nb.find_first_not_of(L'0'), nb.size()));
            if (na.size() != nb.size()) return na.size() < nb.size();
            if (na != nb) return na < nb;
            i = i2;
            j = j2;
        } else {
            wchar_t ca = towlower(a[i]), cb = towlower(b[j]);
            if (ca != cb) return ca < cb;
            ++i;
            ++j;
        }
    }
    return (a.size() - i) < (b.size() - j);
}

static std::vector<FoundClient> DiscoverClients(int waitMs)
{
    std::vector<FoundClient> found;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return found;
    BOOL b = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&b, sizeof(b));
    sockaddr_in any{};
    any.sin_family = AF_INET;
    bind(s, (sockaddr*)&any, sizeof(any));

    DiscReq rq{};
    rq.magic = DISC_MAGIC;
    rq.type = DISC_REQUEST;
    net::RandomBytes(rq.nonce, sizeof(rq.nonce));
    uint8_t expect[32] = {};
    net::ComputeAuth(g_cfg.password, rq.nonce, expect, AUTH_TAG_DISC);
    std::set<ULONG> targets = BroadcastTargets();
    u_short discPort = htons((u_short)(g_cfg.port + 1));

    ULONGLONG start = GetTickCount64();
    int rounds = 0;
    for (;;) {
        ULONGLONG el = GetTickCount64() - start;
        if (rounds < 3 && el >= (ULONGLONG)rounds * 700) { // 取りこぼし対策で3回送る
            for (ULONG t : targets) {
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_port = discPort;
                to.sin_addr.s_addr = t;
                sendto(s, (const char*)&rq, sizeof(rq), 0, (sockaddr*)&to, sizeof(to));
            }
            ++rounds;
        }
        if (el >= (ULONGLONG)waitMs) break;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        timeval tv{ 0, 100000 };
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) continue;
        uint8_t buf[4096];
        sockaddr_in from{};
        int fl = sizeof(from);
        int n = recvfrom(s, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
        if (n < (int)sizeof(DiscReplyHdr)) continue;
        DiscReplyHdr h;
        memcpy(&h, buf, sizeof(h));
        if (h.magic != DISC_MAGIC || h.type != DISC_REPLY) continue;
        FoundClient f;
        std::wstring text = net::FromUtf8(buf + sizeof(h), (size_t)n - sizeof(h));
        for (auto& line : Split(text, L"\n")) {
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == L"host") f.host = v;
            else if (k == L"mac") f.mac = FormatMac(v);
            else if (k == L"user") f.user = v;
        }
        wchar_t ip[64] = L"";
        InetNtopW(AF_INET, &from.sin_addr, ip, 64);
        f.ip = ip;
        if (f.host.empty()) f.host = f.ip;
        f.authOk = net::ConstTimeEqual(h.auth, expect, 32);
        // 同じ端末からの重複応答 (3回送信・複数NIC) をまとめる
        bool dup = false;
        for (auto& g : found) {
            if ((!f.mac.empty() && NormMac(g.mac) == NormMac(f.mac)) || _wcsicmp(g.host.c_str(), f.host.c_str()) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) found.push_back(f);
    }
    closesocket(s);
    return found;
}

// 既に一覧にある端末か (MAC・ホスト名・IP のどれかが一致すれば同一とみなす)
static Client* FindExisting(const FoundClient& f)
{
    std::wstring fm = NormMac(f.mac);
    for (auto& up : g_clients) {
        Client* c = up.get();
        if (!fm.empty() && NormMac(c->e.mac) == fm) return c;
        if (_wcsicmp(c->e.host.c_str(), f.host.c_str()) == 0 || _wcsicmp(c->e.host.c_str(), f.ip.c_str()) == 0) return c;
        // "pc-01.school.local" のように別の書き方で登録されている場合 (接続済みなら判定できる)
        std::lock_guard<std::mutex> lk(c->mtx);
        if ((!c->infoHost.empty() && _wcsicmp(c->infoHost.c_str(), f.host.c_str()) == 0) ||
            (!c->infoIp.empty() && c->infoIp == f.ip))
            return c;
    }
    return nullptr;
}

static void OnDiscover()
{
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)L"クライアントを検索しています...");
    UpdateWindow(g_status);
    std::vector<FoundClient> found = DiscoverClients(2500);
    SetCursor(old);

    std::sort(found.begin(), found.end(), [](const FoundClient& a, const FoundClient& b) { return NaturalLess(a.host, b.host); });
    int added = 0, already = 0;
    std::wstring badAuth, addedNames, ipChanged;
    bool changed = false;
    for (auto& f : found) {
        if (!f.authOk) {
            badAuth += L"  " + f.host + L" (" + f.ip + L")\n";
            continue;
        }
        if (Client* c = FindExisting(f)) {
            ++already;
            if (NormMac(c->e.mac).empty() && !f.mac.empty()) { c->e.mac = f.mac; changed = true; }
            // IPアドレスで登録している端末のIPが変わっていたら (DHCPなど)、新しいIPに直して接続し直す
            IN_ADDR tmp;
            if (InetPtonW(AF_INET, c->e.host.c_str(), &tmp) == 1 && c->e.host != f.ip) {
                ipChanged += L"  " + c->e.name + L": " + c->e.host + L" → " + f.ip + L"\n";
                if (c->remoteWnd) DestroyWindow(c->remoteWnd);
                StopWorker(c);
                {
                    std::lock_guard<std::mutex> lk(c->mtx);
                    if (c->bmp) { DeleteObject(c->bmp); c->bmp = nullptr; }
                }
                if (c->e.name == c->e.host) c->e.name = f.host; // 表示名が古いIPのままなら端末名にする
                c->e.host = f.ip;
                StartWorker(c);
                changed = true;
            }
            continue;
        }
        auto c = std::make_unique<Client>();
        c->e.name = f.host;
        c->e.host = g_cfg.discUseHostname ? f.host : f.ip;
        c->e.mac = f.mac;
        StartWorker(c.get());
        g_clients.push_back(std::move(c));
        ++added;
        changed = true;
    }
    if (changed) SaveConfig();
    RefreshAll();

    std::wstring msg;
    if (found.empty()) {
        msg = L"クライアントが見つかりませんでした。\n\n"
              L"・クライアントPCにサービス版クライアントがインストールされているか\n"
              L"・ポート番号がクライアントPCと同じか (検索は UDP " + std::to_wstring(g_cfg.port + 1) + L")\n"
              L"・コントローラPCと同じネットワーク(セグメント)にあるか\n"
              L"を確認してください。";
    } else {
        msg = L"見つかったクライアント: " + std::to_wstring(found.size()) + L" 台\n\n"
              L"新しく登録: " + std::to_wstring(added) + L" 台\n"
              L"登録済みのためスキップ: " + std::to_wstring(already) + L" 台\n";
        if (!ipChanged.empty())
            msg += L"\nIPアドレスが変わっていたため更新した端末:\n" + ipChanged;
        if (!badAuth.empty())
            msg += L"\nパスワードが一致しないため登録しなかった端末:\n" + badAuth +
                   L"(クライアントPCの ClientAgent.ini のパスワードを確認してください)\n";
    }
    MessageBoxW(g_main, msg.c_str(), kAppTitle, MB_OK | (badAuth.empty() && !found.empty() ? MB_ICONINFORMATION : MB_ICONWARNING));
}

// ================================================================ メインウインドウ操作
static void CloseAllRemotes()
{
    for (auto& c : g_clients)
        if (c->remoteWnd) DestroyWindow(c->remoteWnd);
}

static void RefreshAll()
{
    if (g_list) {
        RECT lr = ListRect();
        MoveWindow(g_list, lr.left, lr.top, lr.right - lr.left, lr.bottom - lr.top, TRUE);
    }
    UpdateList();
    UpdateVisibility();
    UpdateStatusBar();
    InvalidateRect(g_main, nullptr, FALSE);
    LayoutOnClientsChanged();
}

static void OnAdd()
{
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_ADDCLIENTS), g_main, AddDlgProc) != IDOK) return;
    int added = 0;
    for (auto& e : g_newEntries) {
        bool dup = false;
        for (auto& c : g_clients)
            if (_wcsicmp(c->e.host.c_str(), e.host.c_str()) == 0) { dup = true; break; }
        if (dup) continue;
        auto c = std::make_unique<Client>();
        c->e = e;
        StartWorker(c.get());
        g_clients.push_back(std::move(c));
        ++added;
    }
    SaveConfig();
    RefreshAll();
    if (added < (int)g_newEntries.size()) {
        std::wstring msg = std::to_wstring(added) + L" 台追加しました。(重複していた " +
                           std::to_wstring(g_newEntries.size() - added) + L" 台は追加していません)";
        MessageBoxW(g_main, msg.c_str(), kAppTitle, MB_OK | MB_ICONINFORMATION);
    }
}

static void EditClient(Client* c)
{
    g_editEntry = c->e;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_EDITCLIENT), g_main, EditDlgProc) != IDOK) return;
    bool hostChanged = _wcsicmp(c->e.host.c_str(), g_editEntry.host.c_str()) != 0;
    if (hostChanged) {
        if (c->remoteWnd) DestroyWindow(c->remoteWnd);
        StopWorker(c);
        {
            std::lock_guard<std::mutex> lk(c->mtx);
            if (c->bmp) { DeleteObject(c->bmp); c->bmp = nullptr; }
            c->infoUser.clear();
        }
        c->e = g_editEntry;
        StartWorker(c);
    } else {
        c->e = g_editEntry;
    }
    SaveConfig();
    RefreshAll();
}

static void OnEdit()
{
    auto sel = SelectedClients();
    if (sel.size() != 1) {
        MessageBoxW(g_main, L"編集する端末を1台だけ選択してください。", kAppTitle, MB_OK | MB_ICONINFORMATION);
        return;
    }
    EditClient(sel[0]);
}

static void DeleteClients(const std::vector<Client*>& targets)
{
    if (targets.empty()) return;
    wchar_t buf[128];
    swprintf_s(buf, L"%d 台を一覧から削除しますか？", (int)targets.size());
    if (MessageBoxW(g_main, buf, kAppTitle, MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    for (Client* c : targets) {
        if (c->remoteWnd) DestroyWindow(c->remoteWnd);
        StopWorker(c);
    }
    g_clients.erase(std::remove_if(g_clients.begin(), g_clients.end(), [&](const std::unique_ptr<Client>& p) {
        return std::find(targets.begin(), targets.end(), p.get()) != targets.end();
    }), g_clients.end());
    g_page = std::min(g_page, PageCount() - 1);
    SaveConfig();
    RefreshAll();
}

static void OnSettings()
{
    Config old = g_cfg;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_SETTINGS), g_main, SettingsDlgProc) != IDOK) return;
    SaveConfig();
    // 接続に関わる設定が変わったらワーカーを再起動
    CloseAllRemotes();
    for (auto& c : g_clients) StopWorker(c.get());
    for (auto& c : g_clients) StartWorker(c.get());
    g_page = std::min(g_page, PageCount() - 1);
    (void)old;
    RefreshAll();
}

static void OnContextMenu(int idx, POINT screenPt)
{
    Client* c = g_clients[idx].get();
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (c->status == CS_ONLINE ? 0 : MF_GRAYED), IDM_REMOTE, L"リモート操作(&R)");
    AppendMenuW(m, MF_STRING | (c->status == CS_ONLINE ? 0 : MF_GRAYED), IDM_MESSAGE, L"メッセージ送信(&M)...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_WOL, L"電源ON - Wake on LAN(&W)");
    AppendMenuW(m, MF_STRING | (c->status == CS_ONLINE ? 0 : MF_GRAYED), IDM_REBOOT, L"再起動(&B)");
    AppendMenuW(m, MF_STRING | (c->status == CS_ONLINE ? 0 : MF_GRAYED), IDM_SHUTDOWN, L"シャットダウン(&S)");
    AppendMenuW(m, MF_STRING | (c->status == CS_ONLINE ? 0 : MF_GRAYED), IDM_LOGOFF, L"ログオフ(&L)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_F_SEND, L"ファイルを送信(&F)...");
    AppendMenuW(m, MF_STRING, IDM_F_COLLECT, L"ファイルの提出を要求(&C)...");
    AppendMenuW(m, MF_STRING | (c->status == CS_ONLINE ? 0 : MF_GRAYED), IDM_X_EXEC, L"コマンドを実行(&X)...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EDIT, L"編集(&E)...");
    AppendMenuW(m, MF_STRING, IDM_DELETE, L"削除(&D)");
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, g_main, nullptr);
    DestroyMenu(m);
    std::vector<Client*> one{ c };
    switch (cmd) {
    case IDM_REMOTE:   OpenRemote(c); break;
    case IDM_MESSAGE:  DoMessage(one, g_main); break;
    case IDM_WOL:      DoWol(one); break;
    case IDM_REBOOT:   DoPower(one, PA_REBOOT, true); break;
    case IDM_SHUTDOWN: DoPower(one, PA_SHUTDOWN, true); break;
    case IDM_LOGOFF:   DoPower(one, PA_LOGOFF, true); break;
    case IDM_EDIT:     EditClient(c); break;
    case IDM_DELETE:   DeleteClients(one); break;
    case IDM_F_SEND:    OpenSendFilesDialog(c->selected ? SelectedClients() : one); break;   // 選択中のタイルなら選択中すべて
    case IDM_F_COLLECT: OpenCollectDialog(c->selected ? SelectedClients() : one); break;
    case IDM_X_EXEC:    OpenExecDialog(c->selected ? SelectedClients() : one); break;
    }
}

// レイアウトビューが開いた/閉じたときにボタンの押し込み状態を合わせる (LayoutView からも呼ぶ)
void OnLayoutWindowState(bool open)
{
    if (g_main) CheckDlgButton(g_main, ID_LAYOUT, open ? BST_CHECKED : BST_UNCHECKED);
}

// ---- ツールバーの折り返し配置 (LayoutView からも使う)
int WrapToolbar(const std::vector<TbItem>& items, int width)
{
    const int h = S(28), gapItem = S(4), gapGroup = S(12), margin = S(6), rowGap = S(4);
    int x = margin, y = margin;
    bool rowEmpty = true;
    size_t i = 0;
    while (i < items.size()) {
        size_t j = i + 1;
        while (j < items.size() && !items[j].groupStart) ++j;
        int gw = 0;
        for (size_t k = i; k < j; ++k) gw += S(items[k].width) + (k > i ? gapItem : 0);
        // まとまりが入らなければ次の行へ
        if (!rowEmpty && x + gapGroup + gw > width - margin) { x = margin; y += h + rowGap; rowEmpty = true; }
        if (!rowEmpty) x += gapGroup;
        for (size_t k = i; k < j; ++k) {
            int w = S(items[k].width);
            if (!rowEmpty && k > i && x + w > width - margin) { x = margin; y += h + rowGap; } // 1行に収まらないまとまり
            SetWindowPos(items[k].hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
            x += w + gapItem;
            rowEmpty = false;
        }
        x -= gapItem;
        i = j;
    }
    return y + h + S(6);
}

// ---- ウインドウの位置・大きさの保存/復元
std::wstring GetPlacementText(HWND hw)
{
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hw, &wp)) return L"";
    RECT r = wp.rcNormalPosition;
    wchar_t b[96];
    swprintf_s(b, L"%ld,%ld,%ld,%ld,%d", r.left, r.top, r.right, r.bottom, wp.showCmd == SW_SHOWMAXIMIZED ? 1 : 0);
    return b;
}

bool ApplyPlacementText(HWND hw, const std::wstring& text, int& showCmd)
{
    auto f = Split(text, L",");
    if (f.size() < 5) return false;
    RECT r{ _wtoi(f[0].c_str()), _wtoi(f[1].c_str()), _wtoi(f[2].c_str()), _wtoi(f[3].c_str()) };
    if (r.right - r.left < 200 || r.bottom - r.top < 150) return false;
    // モニターの構成が変わって画面外になる場合は使わない
    RECT title{ r.left, r.top, r.right, r.top + 30 };
    if (!MonitorFromRect(&title, MONITOR_DEFAULTTONULL)) return false;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    GetWindowPlacement(hw, &wp);
    wp.rcNormalPosition = r;
    wp.showCmd = SW_HIDE;
    wp.flags = 0;
    SetWindowPlacement(hw, &wp);
    showCmd = _wtoi(f[4].c_str()) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    return true;
}

static void CreateToolbar(HWND hw)
{
    struct B { int id; const wchar_t* text; int width; bool groupStart; };
    const B defs[] = {
        { ID_DISCOVER, L"クライアント検索", 120, true }, { ID_ADD, L"追加", 56, false }, { ID_EDIT, L"編集", 56, false }, { ID_DELETE, L"削除", 56, false },
        { ID_SELALL, L"全選択", 64, true }, { ID_SELNONE, L"解除", 48, false }, { ID_REFRESH, L"更新", 56, false },
        { ID_REMOTE, L"リモート操作", 96, true }, { ID_MESSAGE, L"メッセージ", 84, false }, { ID_FILES, L"ファイル転送 ▼", 108, false }, { ID_EXEC, L"コマンド実行", 96, false },
        { ID_WOL, L"電源ON", 64, true }, { ID_REBOOT, L"再起動", 64, false }, { ID_SHUTDOWN, L"シャットダウン", 104, false },
        { ID_LAYOUT, L"レイアウト", 84, true }, { ID_USAGE, L"利用時間", 72, false },
        { ID_UPDATE, L"クライアント更新", 120, true },
        { ID_PREV, L"◀", 32, true }, { ID_PAGELABEL, nullptr, 90, false }, { ID_NEXT, L"▶", 32, false },
        { ID_SETTINGS, L"設定", 56, true },
    };
    for (auto& d : defs) {
        HWND b;
        if (d.id == ID_PAGELABEL) {
            b = g_pageLabel = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE,
                                              0, 0, 10, 10, hw, (HMENU)(INT_PTR)ID_PAGELABEL, g_hInst, nullptr);
        } else {
            // 「レイアウト」は開閉の状態が分かるよう、押し込み式のボタンにする
            DWORD style = d.id == ID_LAYOUT ? (BS_AUTOCHECKBOX | BS_PUSHLIKE) : BS_PUSHBUTTON;
            b = CreateWindowExW(0, L"BUTTON", d.text, WS_CHILD | WS_VISIBLE | style,
                                0, 0, 10, 10, hw, (HMENU)(INT_PTR)d.id, g_hInst, nullptr);
            g_buttons.push_back(b);
        }
        SendMessageW(b, WM_SETFONT, (WPARAM)g_font, TRUE);
        g_tbItems.push_back(TbItem{ b, d.width, d.groupStart });
    }
    RECT rc;
    GetClientRect(hw, &rc);
    g_toolbarH = WrapToolbar(g_tbItems, rc.right);

    g_status = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                               0, 0, 0, 0, hw, (HMENU)(INT_PTR)ID_STATUS, g_hInst, nullptr);
    SendMessageW(g_status, WM_SETFONT, (WPARAM)g_font, TRUE);
}

static void ChangePage(int delta)
{
    int np = std::clamp(g_page + delta, 0, PageCount() - 1);
    if (np == g_page) return;
    g_page = np;
    RefreshAll();
}

// Ctrl+ホイール: サムネイルの大きさ (列数) を変え、画面に収まる行数から1ページの台数を決め直す
static void ZoomThumbnails(int dir)
{
    int first = g_page * g_cfg.perPage;
    int cols = std::clamp(g_cfg.columns + (dir > 0 ? -1 : 1), 1, 20);
    RECT g = GridRect();
    int gw = std::max(1, (int)(g.right - g.left)), gh = std::max(1, (int)(g.bottom - g.top));
    int tw = gw / cols;
    int th = tw * 9 / 16 + CaptionH() + S(10); // 画面は 16:9 想定
    int rows = std::clamp(gh / std::max(1, th), 1, 50);
    if (cols == g_cfg.columns && cols * rows == g_cfg.perPage) return;
    g_cfg.columns = cols;
    g_cfg.perPage = cols * rows;
    g_page = std::min(first / g_cfg.perPage, PageCount() - 1);
    SaveConfig();
    RefreshAll();
    for (auto& c : g_clients)
        if (c->visible) { c->refreshNow = true; if (c->wake) SetEvent(c->wake); }
}

static LRESULT CALLBACK MainProc(HWND hw, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE:
        g_main = hw;
        CreateToolbar(hw);
        CreateList(hw);
        UpdateListHeaderMark();
        for (auto& c : g_clients) StartWorker(c.get());
        SetTimer(hw, 1, 1000, nullptr);
        return 0;
    case WM_SIZE: {
        if (g_status) SendMessageW(g_status, WM_SIZE, 0, 0);
        if (w != SIZE_MINIMIZED) {
            int newH = WrapToolbar(g_tbItems, LOWORD(l)); // 幅が足りなければツールバーを折り返す
            if (newH != g_toolbarH) { g_toolbarH = newH; InvalidateRect(hw, nullptr, FALSE); }
        }
        RefreshAll();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)l;
        mm->ptMinTrackSize.x = S(480);
        mm->ptMinTrackSize.y = S(400);
        return 0;
    }
    case WM_APP_JUMP: {
        int idx = ClientIndex(FindClient((Client*)l));
        if (idx >= 0 && idx / g_cfg.perPage != g_page) {
            g_page = idx / g_cfg.perPage;
            RefreshAll();
        }
        return 0;
    }
    case WM_APP_CONSENT: {
        Client* c = FindClient((Client*)l);
        if (c) OnConsentResult(c, (int)w);
        return 0;
    }
    case WM_APP_USAGE: {
        auto* pk = (UsagePacket*)l;
        if (pk) { UsageMerge(*pk); delete pk; }
        return 0;
    }
    case WM_TIMER:
        UpdateList();
        UpdateStatusBar();
        UsageSaveIfDirty(false);
        return 0;
    case WM_APP_UPDATE: {
        Client* c = FindClient((Client*)l);
        if (c) {
            InvalidateClient(c);
            if (c->remoteWnd) InvalidateRect(c->remoteWnd, nullptr, FALSE);
            LayoutOnClientUpdated(c);
        }
        return 0;
    }
    case WM_APP_INFO: {
        Client* c = FindClient((Client*)l);
        if (c) {
            std::wstring mac, ver;
            {
                std::lock_guard<std::mutex> lk(c->mtx);
                mac = c->infoMac;
                ver = c->infoVersion;
            }
            uint8_t a[6], b[6];
            bool hasNew = ParseMac(mac, a);
            bool hasOld = ParseMac(c->e.mac, b);
            bool save = false;
            if (hasNew && (!hasOld || memcmp(a, b, 6) != 0)) {
                c->e.mac = mac; // MAC を自動登録 (WOL 用)
                save = true;
            }
            if (!ver.empty() && ver != c->e.version) {
                c->e.version = ver; // バージョンを記録 (電源オフでも表示できるように)
                save = true;
                InvalidateRect(hw, nullptr, FALSE); // 一番新しいバージョンが変わると他のタイルの「旧版」表示も変わる
            }
            if (save) SaveConfig();
            InvalidateClient(c);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hw, &ps);
        RECT rc;
        GetClientRect(hw, &rc);
        int W = std::max(1, (int)rc.right), H = std::max(1, (int)rc.bottom);
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP mb = CreateCompatibleBitmap(hdc, W, H);
        HGDIOBJ old = SelectObject(mem, mb);
        RECT tb{ 0, 0, W, g_toolbarH };
        FillRect(mem, &tb, GetSysColorBrush(COLOR_BTNFACE));
        PaintGrid(mem, ps.rcPaint);
        {
            RECT sp = SplitterRect();
            FillRect(mem, &sp, GetSysColorBrush(COLOR_BTNFACE));
            int cx = (sp.left + sp.right) / 2, cy = (sp.top + sp.bottom) / 2;
            HBRUSH dot = CreateSolidBrush(RGB(150, 150, 155));
            for (int k = -2; k <= 2; ++k) {
                RECT d{ cx - 1, cy + k * S(6) - 1, cx + 2, cy + k * S(6) + 2 };
                FillRect(mem, &d, dot);
            }
            DeleteObject(dot);
        }
        BitBlt(hdc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
               mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(mb);
        DeleteDC(mem);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)w, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    case WM_SETCURSOR: {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(hw, &pt);
        RECT sp = SplitterRect();
        if ((HWND)w == hw && (PtInRect(&sp, pt) || g_splitDrag)) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return TRUE;
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        // クリックで選択反転、ドラッグでレイアウトビューへ投げ込み (選択はボタンを離した時に確定)
        SetFocus(hw);
        {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            RECT sp = SplitterRect();
            if (PtInRect(&sp, pt)) { g_splitDrag = true; SetCapture(hw); return 0; }
        }
        int idx = HitTest(GET_X_LPARAM(l), GET_Y_LPARAM(l));
        if (idx >= 0) {
            g_dragIdx = idx;
            g_dragStart = POINT{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            g_dragging = false;
            SetCapture(hw);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_splitDrag) {
            RECT a = MainArea();
            int x = GET_X_LPARAM(l);
            int pct = (int)((a.right - x) * 100 / std::max(1, (int)(a.right - a.left)));
            pct = std::clamp(pct, 15, 60);
            if (pct != g_cfg.listPercent) { g_cfg.listPercent = pct; RefreshAll(); }
            return 0;
        }
        if (g_dragIdx >= 0 && (w & MK_LBUTTON) && !g_dragging) {
            int dx = abs(GET_X_LPARAM(l) - g_dragStart.x), dy = abs(GET_Y_LPARAM(l) - g_dragStart.y);
            if (dx > GetSystemMetrics(SM_CXDRAG) || dy > GetSystemMetrics(SM_CYDRAG)) g_dragging = true;
        }
        if (g_dragging) {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ClientToScreen(hw, &pt);
            HWND lw = LayoutWindow();
            HWND under = WindowFromPoint(pt);
            bool over = lw && (under == lw || IsChild(lw, under));
            SetCursor(LoadCursorW(nullptr, over ? IDC_HAND : IDC_NO));
        }
        return 0;
    case WM_LBUTTONUP: {
        if (g_splitDrag) {
            g_splitDrag = false;
            ReleaseCapture();
            SaveConfig();
            for (auto& c : g_clients)
                if (c->visible) { c->refreshNow = true; if (c->wake) SetEvent(c->wake); }
            return 0;
        }
        if (g_dragIdx < 0) return 0;
        int idx = g_dragIdx;
        g_dragIdx = -1;
        ReleaseCapture();
        if (idx >= (int)g_clients.size()) return 0;
        Client* c = g_clients[idx].get();
        if (g_dragging) {
            g_dragging = false;
            // 選択中のタイルを掴んだら選択全体、そうでなければその1台
            std::vector<Client*> list;
            if (c->selected) list = SelectedClients();
            else list.push_back(c);
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ClientToScreen(hw, &pt);
            HWND lw = LayoutWindow();
            HWND under = WindowFromPoint(pt);
            if (lw && (under == lw || IsChild(lw, under))) LayoutDropClients(list, pt);
            else if (!lw) MessageBoxW(hw, L"先に「レイアウト」ボタンでレイアウトビューを開いてから、そこへドラッグしてください。", kAppTitle, MB_OK | MB_ICONINFORMATION);
        } else {
            c->selected = !c->selected;
            InvalidateClient(c);
            UpdateStatusBar();
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)l != hw) { g_dragIdx = -1; g_dragging = false; g_splitDrag = false; }
        return 0;
    case WM_LBUTTONDBLCLK: {
        int idx = HitTest(GET_X_LPARAM(l), GET_Y_LPARAM(l));
        if (idx >= 0) {
            Client* c = g_clients[idx].get();
            c->selected = !c->selected; // 直前のクリックで反転した選択を元に戻す
            g_dragIdx = -1;
            InvalidateClient(c);
            UpdateStatusBar();
            if (c->status == CS_ONLINE) OpenRemote(c);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        int idx = HitTest(GET_X_LPARAM(l), GET_Y_LPARAM(l));
        if (idx >= 0) {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ClientToScreen(hw, &pt);
            OnContextMenu(idx, pt);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (GET_KEYSTATE_WPARAM(w) & MK_CONTROL) ZoomThumbnails(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1 : -1); // 拡大・縮小
        else ChangePage(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1);
        return 0;
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)l;
        if (nh->idFrom != ID_LIST) break;
        switch (nh->code) {
        case NM_CUSTOMDRAW: { // 旧バージョンの端末は赤字で表示
            auto* cd = (NMLVCUSTOMDRAW*)l;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                Client* c = FindClient((Client*)cd->nmcd.lItemlParam);
                if (c && IsOutdated(c)) cd->clrText = RGB(200, 30, 30);
            }
            return CDRF_DODEFAULT;
        }
        case LVN_ITEMCHANGED: {
            auto* nv = (NMLISTVIEW*)l;
            if (g_listSyncing || nv->iItem < 0 || !(nv->uChanged & LVIF_STATE)) break;
            if ((nv->uNewState & LVIS_SELECTED) == (nv->uOldState & LVIS_SELECTED)) break;
            Client* c = FindClient((Client*)nv->lParam);
            if (!c) break;
            c->selected = (nv->uNewState & LVIS_SELECTED) != 0;
            InvalidateClient(c);
            UpdateStatusBar();
            // クリックでも矢印キーでも、1台だけ選ばれたらその端末のページへ (通知の外で処理する)
            if (c->selected && ListView_GetSelectedCount(g_list) == 1) PostMessageW(hw, WM_APP_JUMP, 0, (LPARAM)c);
            break;
        }
        case NM_CLICK: {
            // 1台だけ選んだら、その端末が載っているページへ移動
            auto* na = (NMITEMACTIVATE*)l;
            if (na->iItem < 0 || ListView_GetSelectedCount(g_list) != 1) break;
            LVITEMW it{};
            it.mask = LVIF_PARAM;
            it.iItem = na->iItem;
            ListView_GetItem(g_list, &it);
            PostMessageW(hw, WM_APP_JUMP, 0, it.lParam);
            break;
        }
        case NM_DBLCLK: {
            auto* na = (NMITEMACTIVATE*)l;
            if (na->iItem < 0) break;
            LVITEMW it{};
            it.mask = LVIF_PARAM;
            it.iItem = na->iItem;
            ListView_GetItem(g_list, &it);
            Client* c = FindClient((Client*)it.lParam);
            if (c && c->status == CS_ONLINE) OpenRemote(c);
            break;
        }
        case NM_RCLICK: {
            auto* na = (NMITEMACTIVATE*)l;
            if (na->iItem < 0) break;
            LVITEMW it{};
            it.mask = LVIF_PARAM;
            it.iItem = na->iItem;
            ListView_GetItem(g_list, &it);
            int idx = ClientIndex((Client*)it.lParam);
            POINT pt;
            GetCursorPos(&pt);
            if (idx >= 0) OnContextMenu(idx, pt);
            break;
        }
        case LVN_COLUMNCLICK: {
            int col = ((NMLISTVIEW*)l)->iSubItem;
            if (col == g_listSortCol) g_listSortAsc = !g_listSortAsc;
            else { g_listSortCol = col; g_listSortAsc = !(col == LC_TODAY || col == LC_MONTH); } // 利用時間は長い順から
            UpdateListHeaderMark();
            ListView_SortItems(g_list, ListCompare, 0);
            break;
        }
        case LVN_KEYDOWN: {
            auto* nk = (NMLVKEYDOWN*)l;
            if (nk->wVKey == VK_DELETE) DeleteClients(SelectedClients());
            else if (nk->wVKey == VK_RETURN) {
                for (Client* c : SelectedClients())
                    if (c->status == CS_ONLINE) OpenRemote(c);
            }
            break;
        }
        }
        return 0;
    }
    case WM_KEYDOWN:
        switch (w) {
        case VK_PRIOR: ChangePage(-1); return 0;
        case VK_NEXT:  ChangePage(1); return 0;
        case VK_F5:    SendMessageW(hw, WM_COMMAND, ID_REFRESH, 0); return 0;
        case VK_DELETE: DeleteClients(SelectedClients()); return 0;
        case 'A':
            if (GetKeyState(VK_CONTROL) < 0) { SendMessageW(hw, WM_COMMAND, ID_SELALL, 0); return 0; }
            break;
        }
        break;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_ADD:      OnAdd(); break;
        case ID_DISCOVER: OnDiscover(); break;
        case ID_EDIT:     OnEdit(); break;
        case ID_DELETE:   DeleteClients(SelectedClients()); break;
        case ID_SELALL:   for (auto& c : g_clients) c->selected = true; RefreshAll(); break;
        case ID_SELNONE:  for (auto& c : g_clients) c->selected = false; RefreshAll(); break;
        case ID_REFRESH:
            for (auto& c : g_clients)
                if (c->visible) { c->refreshNow = true; SetEvent(c->wake); }
            break;
        case ID_REMOTE: {
            auto sel = SelectedClients();
            if (sel.empty()) {
                MessageBoxW(hw, L"リモート操作する端末を選択してください。(タイルのダブルクリックでも開けます)", kAppTitle, MB_OK | MB_ICONINFORMATION);
                break;
            }
            if (sel.size() > 4 && MessageBoxW(hw, L"選択中の端末すべてのリモート操作ウインドウを開きますか？", kAppTitle, MB_YESNO | MB_ICONQUESTION) != IDYES)
                break;
            for (Client* c : sel)
                if (c->status == CS_ONLINE) OpenRemote(c);
            break;
        }
        case ID_MESSAGE:  DoMessage(GetTargets(L"メッセージ送信"), hw); break;
        case ID_EXEC: {
            HMENU pm = CreatePopupMenu();
            AppendMenuW(pm, MF_STRING, IDM_X_EXEC, L"選択中の端末でコマンドを実行...");
            AppendMenuW(pm, MF_STRING, IDM_F_STATUS + 100, L"実行結果...");
            RECT br;
            GetWindowRect(GetDlgItem(hw, ID_EXEC), &br);
            int cmd = TrackPopupMenu(pm, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, br.left, br.bottom, 0, hw, nullptr);
            DestroyMenu(pm);
            if (cmd == IDM_X_EXEC) OpenExecDialog(GetTargets(L"コマンド実行"));
            else if (cmd == IDM_F_STATUS + 100) OpenExecResultWindow();
            break;
        }
        case ID_FILES: {
            RECT br;
            GetWindowRect(GetDlgItem(hw, ID_FILES), &br);
            HMENU pm = CreatePopupMenu();
            AppendMenuW(pm, MF_STRING, IDM_F_SEND, L"ファイルを送信 (コントローラ → クライアント)...");
            AppendMenuW(pm, MF_STRING, IDM_F_COLLECT, L"ファイルの提出を要求 (クライアント → コントローラ)...");
            AppendMenuW(pm, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(pm, MF_STRING, IDM_F_STATUS, L"転送状況...");
            int cmd = TrackPopupMenu(pm, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, br.left, br.bottom, 0, hw, nullptr);
            DestroyMenu(pm);
            if (cmd == IDM_F_SEND) OpenSendFilesDialog(GetTargets(L"ファイル送信"));
            else if (cmd == IDM_F_COLLECT) OpenCollectDialog(GetTargets(L"ファイルの提出要求"));
            else if (cmd == IDM_F_STATUS) OpenTransferWindow();
            break;
        }
        case ID_WOL:      DoWol(GetTargets(L"電源ON (WOL)")); break;
        case ID_REBOOT:   DoPower(GetTargets(L"再起動"), PA_REBOOT, true); break;
        case ID_SHUTDOWN: DoPower(GetTargets(L"シャットダウン"), PA_SHUTDOWN, true); break;
        case ID_PREV:     ChangePage(-1); break;
        case ID_NEXT:     ChangePage(1); break;
        case ID_SETTINGS: OnSettings(); break;
        case ID_LAYOUT:   // 押すたびに開く/閉じる
            if (LayoutWindow()) CloseLayoutView();
            else OpenLayoutView();
            OnLayoutWindowState(LayoutWindow() != nullptr);
            break;
        case ID_USAGE:    OpenUsageWindow(hw); break;
        case ID_UPDATE:   OpenClientUpdate(GetTargets(L"クライアント更新")); break;
        default: return DefWindowProcW(hw, m, w, l);
        }
        if (HIWORD(w) == BN_CLICKED) SetFocus(hw);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hw);
        return 0;
    case WM_DESTROY:
        KillTimer(hw, 1);
        CloseLayoutView(); // レイアウトの位置もここで記録される
        g_cfg.mainPlacement = GetPlacementText(hw);
        SaveConfig();
        UsageSaveIfDirty(true);
        CloseAllRemotes();
        // 終了時はスレッドの終了待ちをせず切り離す (プロセス終了で片付く)
        for (auto& c : g_clients) {
            c->stop = true;
            if (c->wake) SetEvent(c->wake);
        }
        for (auto& c : g_clients)
            if (c->th.joinable()) c->th.detach();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

// ================================================================ エントリポイント
static void InitDpi()
{
    typedef BOOL(WINAPI * PFN_CTX)(HANDLE);
    typedef UINT(WINAPI * PFN_DPI)();
    HMODULE u = GetModuleHandleW(L"user32.dll");
    auto setCtx = (PFN_CTX)GetProcAddress(u, "SetProcessDpiAwarenessContext");
    if (!setCtx || !setCtx((HANDLE)-2 /* DPI_AWARENESS_CONTEXT_SYSTEM_AWARE */)) SetProcessDPIAware();
    auto getDpi = (PFN_DPI)GetProcAddress(u, "GetDpiForSystem");
    if (getDpi) g_dpi = (int)getDpi();
    else {
        HDC dc = GetDC(nullptr);
        g_dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nShow)
{
    g_hInst = hInst;
    InitDpi();
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    LOGFONTW lf{};
    lf.lfHeight = -S(13);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Yu Gothic UI");
    lf.lfWeight = FW_NORMAL;
    g_font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_BOLD;
    g_fontBold = CreateFontIndirectW(&lf);

    LoadConfig();
    UsageLoad();

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = MainProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = kMainClass;
    RegisterClassExW(&wc);

    WNDCLASSEXW rc{ sizeof(rc) };
    rc.style = CS_DBLCLKS;
    rc.lpfnWndProc = RemoteProc;
    rc.hInstance = hInst;
    rc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    rc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    rc.lpszClassName = kRemoteClass;
    RegisterClassExW(&rc);

    HWND hw = CreateWindowExW(0, kMainClass, kAppTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              CW_USEDEFAULT, CW_USEDEFAULT, S(1280), S(820), nullptr, nullptr, hInst, nullptr);
    if (!hw) return 1;
    int show = SW_SHOWMAXIMIZED; // 初回は最大化。以降は前回の位置・大きさ
    if (!ApplyPlacementText(hw, g_cfg.mainPlacement, show)) show = SW_SHOWMAXIMIZED;
    if (nShow == SW_SHOWMINIMIZED || nShow == SW_SHOWMINNOACTIVE || nShow == SW_MINIMIZE) show = nShow;
    ShowWindow(hw, show);
    UpdateWindow(hw);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (UsageIsDialogMessage(&msg) || TransferIsDialogMessage(&msg) || ExecIsDialogMessage(&msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

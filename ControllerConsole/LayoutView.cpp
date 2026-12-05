// LayoutView.cpp - レイアウトビュー (部屋の配置図と端末の配置・状態表示)
//
//   編集モード : グリッド付きキャンバスに 線 / 四角 / 円 / テキスト / クライアント / 外部機器 を配置
//                範囲選択・複数移動・サイズ変更・削除・元に戻す、メイン一覧からのドラッグ＆ドロップ
//   閲覧モード : クライアントは画面と状態を表示 (クリックで情報パネル、ダブルクリックでリモート操作)
//                外部機器は PING / HTTP / HTTPS で生死確認 (ダブルクリックで URL を開く)
//
//   保存先: コントローラと同じフォルダの ControllerLayout.txt (UTF-8)

#include "Shared.h"
#include "resource.h"
#include <windowsx.h>
#include <commctrl.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <winhttp.h>
#include <shellapi.h>
#include <cmath>
#include <algorithm>
#include <map>
#include <set>

#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "shell32.lib")
#endif

using namespace proto;

namespace {

// ================================================================ 定義
enum ObjType { OT_LINE = 1, OT_RECT, OT_ELLIPSE, OT_TEXT, OT_CLIENT, OT_DEVICE };
enum AliveMethod { AM_PING = 0, AM_HTTP, AM_HTTPS };
enum Tool { T_SELECT = 0, T_LINE, T_RECT, T_ELLIPSE, T_TEXT, T_CLIENT, T_DEVICE };
enum DragMode { DM_NONE, DM_MOVE, DM_RUBBER, DM_RESIZE, DM_CREATE, DM_PAN };

enum {
    ID_L_EDIT = 4001, ID_L_SELECT, ID_L_LINE, ID_L_RECT, ID_L_ELLIPSE, ID_L_TEXT, ID_L_CLIENT, ID_L_DEVICE,
    ID_L_DELETE, ID_L_UNDO, ID_L_SNAP, ID_L_ZOOMOUT, ID_L_ZOOMIN, ID_L_FIT, ID_L_STATUS,
    ID_L_FLOORADD, ID_L_FLOORMENU, ID_L_TAB,
    IDM_FL_RENAME = 4101, IDM_FL_LEFT, IDM_FL_RIGHT, IDM_FL_DELETE, IDM_FL_ADD,
};
enum : UINT { WM_L_DEVUPDATE = WM_APP + 50 };
enum { TIMER_REDRAW = 1 };

const wchar_t* kLayoutClass = L"HamuRemoteLayoutView";
const double GRID = 20.0;
const double CLIENT_W = 140, CLIENT_H = 100;
const double DEVICE_W = 140, DEVICE_H = 60;
const int MONITOR_INTERVAL_MS = 15000;

struct LObj {
    int id = 0;
    int type = OT_RECT;
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0; // 線: 始点/終点  その他: 左上/右下
    std::wstring text;                     // テキスト
    int fontSize = 16;
    std::wstring host, mac;                // クライアントへのリンク
    std::wstring name, ip, url;            // 外部機器
    int method = AM_PING;
    bool sel = false;
};

struct DevTarget {
    int id;
    std::wstring ip, url;
    int method;
};

struct DevState {
    int alive = -1; // -1:未確認 0:応答なし 1:応答あり
    ULONGLONG checked = 0;
};

// ---- 状態 (UI スレッドのみ)
HWND g_lw = nullptr, g_lStatus = nullptr;
std::vector<HWND> g_lButtons;
int g_ltbH = 0;
std::vector<TbItem> g_ltbItems;
HWND g_tab = nullptr; // フロアのタブ
std::vector<LObj> g_objs;
std::vector<std::vector<LObj>> g_undo;

// フロア: 表示中のフロアの内容は g_objs / g_undo / g_ox... に展開しておき、切り替え時に書き戻す
struct Floor {
    std::wstring name;
    std::vector<LObj> objs;
    std::vector<std::vector<LObj>> undo;
    double ox = -40, oy = -40, zoom = 1.0;
    bool viewSaved = false;
};
std::vector<Floor> g_floors;
int g_cur = 0;
int g_nextId = 1;
bool g_editMode = true;
int g_tool = T_SELECT;
bool g_snap = true;
double g_ox = -40, g_oy = -40, g_zoom = 1.0; // キャンバス左上のワールド座標と倍率
std::wstring g_layoutPath;
int g_infoId = 0; // 閲覧モードで情報表示中のオブジェクト
bool g_redrawPending = false;

// ドラッグ
int g_drag = DM_NONE;
POINT g_dragPt0{};
double g_wx0 = 0, g_wy0 = 0, g_wxCur = 0, g_wyCur = 0;
int g_resizeId = 0, g_resizeHandle = 0; // 1: 始点/左上  2: 終点/右下
std::vector<LObj> g_dragOrig;
bool g_dragChanged = false;
double g_panOx = 0, g_panOy = 0;

// ---- 外部機器の監視スレッド
std::mutex g_devMtx;
std::vector<DevTarget> g_devTargets;
std::map<int, DevState> g_devState;
std::thread g_monThread;
std::atomic<int> g_monGen{ 0 }; // 世代番号: 古い監視スレッドは自分の世代でなくなったら終了
HANDLE g_monWake = nullptr;

// ================================================================ ユーティリティ
bool IsBox(int t) { return t != OT_LINE; }
double Snap(double v) { return g_snap ? std::round(v / GRID) * GRID : v; }

int TabHeight() { return g_tab ? S(28) : 0; }

RECT CanvasRect()
{
    RECT rc;
    GetClientRect(g_lw, &rc);
    RECT sb{};
    if (g_lStatus) GetWindowRect(g_lStatus, &sb);
    rc.top += g_ltbH + TabHeight();
    rc.bottom -= (sb.bottom - sb.top);
    if (!g_editMode) rc.right -= S(300); // 情報パネル
    if (rc.right < rc.left) rc.right = rc.left;
    if (rc.bottom < rc.top) rc.bottom = rc.top;
    return rc;
}

RECT PanelRect()
{
    RECT c = CanvasRect();
    RECT rc;
    GetClientRect(g_lw, &rc);
    return RECT{ c.right, c.top, rc.right, c.bottom };
}

int ToSX(double wx) { return CanvasRect().left + (int)std::lround((wx - g_ox) * g_zoom); }
int ToSY(double wy) { return CanvasRect().top + (int)std::lround((wy - g_oy) * g_zoom); }
double ToWX(int sx) { return (sx - CanvasRect().left) / g_zoom + g_ox; }
double ToWY(int sy) { return (sy - CanvasRect().top) / g_zoom + g_oy; }

void Normalize(LObj& o)
{
    if (!IsBox(o.type)) return;
    if (o.x1 > o.x2) std::swap(o.x1, o.x2);
    if (o.y1 > o.y2) std::swap(o.y1, o.y2);
}

LObj* FindObj(int id)
{
    for (auto& o : g_objs)
        if (o.id == id) return &o;
    return nullptr;
}

Client* ResolveClient(const LObj& o)
{
    if (o.type != OT_CLIENT) return nullptr;
    for (auto& c : g_clients)
        if (!o.host.empty() && _wcsicmp(c->e.host.c_str(), o.host.c_str()) == 0) return c.get();
    std::wstring m = NormMac(o.mac);
    if (!m.empty())
        for (auto& c : g_clients)
            if (NormMac(c->e.mac) == m) return c.get();
    return nullptr;
}

// 表示中のフロアに置かれているか
bool IsOnCurrentFloor(Client* c)
{
    for (auto& o : g_objs)
        if (o.type == OT_CLIENT && ResolveClient(o) == c) return true;
    return false;
}

// どこかのフロアに置かれていれば、そのフロア番号 (なければ -1)。1台は1か所にだけ置ける
int PlacedFloor(Client* c)
{
    if (IsOnCurrentFloor(c)) return g_cur;
    for (size_t f = 0; f < g_floors.size(); ++f) {
        if ((int)f == g_cur) continue;
        for (auto& o : g_floors[f].objs)
            if (o.type == OT_CLIENT && ResolveClient(o) == c) return (int)f;
    }
    return -1;
}

bool IsPlaced(Client* c) { return PlacedFloor(c) >= 0; }

void SetStatus(const std::wstring& t)
{
    if (g_lStatus) SendMessageW(g_lStatus, SB_SETTEXTW, 0, (LPARAM)t.c_str());
}

void Invalidate()
{
    if (g_lw) InvalidateRect(g_lw, nullptr, FALSE);
}

void PushUndo()
{
    g_undo.push_back(g_objs);
    if (g_undo.size() > 50) g_undo.erase(g_undo.begin());
}

HFONT MakeFont(int px, bool bold = false)
{
    LOGFONTW lf{};
    lf.lfHeight = -std::max(1, px);
    lf.lfWeight = bold ? FW_BOLD : FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Yu Gothic UI");
    return CreateFontIndirectW(&lf);
}

// ================================================================ 保存 / 読み込み
std::wstring Esc(const std::wstring& s)
{
    std::wstring r;
    for (wchar_t c : s) {
        if (c == L'\\') r += L"\\\\";
        else if (c == L'\t') r += L"\\t";
        else if (c == L'\n') r += L"\\n";
        else if (c == L'\r') continue;
        else r += c;
    }
    return r;
}

std::wstring Unesc(const std::wstring& s)
{
    std::wstring r;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\\' && i + 1 < s.size()) {
            wchar_t n = s[++i];
            r += n == L't' ? L'\t' : n == L'n' ? L'\n' : n;
        } else {
            r += s[i];
        }
    }
    return r;
}

std::wstring Num(double v)
{
    wchar_t b[64];
    swprintf_s(b, L"%.2f", v);
    return b;
}

void SyncDeviceTargets();

void SaveLayout()
{
    std::wstring t = L"HamuRemoteLayout\t2\n";
    t += L"view\tsnap=" + std::wstring(g_snap ? L"1" : L"0") + L"\tcurrent=" + std::to_wstring(g_cur) + L"\n";
    for (size_t f = 0; f < g_floors.size(); ++f) {
    bool cur = (int)f == g_cur;
    const auto& objs = cur ? g_objs : g_floors[f].objs;
    t += L"floor\tname=" + Esc(g_floors[f].name) + L"\tox=" + Num(cur ? g_ox : g_floors[f].ox) +
         L"\toy=" + Num(cur ? g_oy : g_floors[f].oy) + L"\tzoom=" + Num(cur ? g_zoom : g_floors[f].zoom) + L"\n";
    for (auto& o : objs) {
        t += L"obj\ttype=" + std::to_wstring(o.type) + L"\tx1=" + Num(o.x1) + L"\ty1=" + Num(o.y1) +
             L"\tx2=" + Num(o.x2) + L"\ty2=" + Num(o.y2);
        if (o.type == OT_TEXT) t += L"\ttext=" + Esc(o.text) + L"\tsize=" + std::to_wstring(o.fontSize);
        if (o.type == OT_CLIENT) t += L"\thost=" + Esc(o.host) + L"\tmac=" + Esc(o.mac);
        if (o.type == OT_DEVICE)
            t += L"\tname=" + Esc(o.name) + L"\tip=" + Esc(o.ip) + L"\turl=" + Esc(o.url) + L"\tmethod=" + std::to_wstring(o.method);
        t += L"\n";
    }
    }
    std::string u = net::ToUtf8(t);
    std::wstring tmp = g_layoutPath + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    WriteFile(h, u.data(), (DWORD)u.size(), &wr, nullptr);
    CloseHandle(h);
    MoveFileExW(tmp.c_str(), g_layoutPath.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void LoadFloorToView(int f);

void LoadLayout()
{
    g_objs.clear();
    g_floors.clear();
    g_cur = 0;
    int wantCur = 0;
    double legacyOx = -40, legacyOy = -40, legacyZoom = 1.0;
    bool legacyView = false;
    auto finish = [&]() {
        if (g_floors.empty()) g_floors.push_back(Floor{ L"1F" });
        if (legacyView && !g_floors[0].viewSaved) { // 旧形式 (フロアなし) の表示位置
            g_floors[0].ox = legacyOx; g_floors[0].oy = legacyOy; g_floors[0].zoom = legacyZoom; g_floors[0].viewSaved = true;
        }
        LoadFloorToView(std::clamp(wantCur, 0, (int)g_floors.size() - 1));
    };
    HANDLE h = CreateFileW(g_layoutPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { finish(); return; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    std::string buf((size_t)sz.QuadPart, '\0');
    DWORD rd = 0;
    if (!buf.empty()) ReadFile(h, &buf[0], (DWORD)buf.size(), &rd, nullptr);
    CloseHandle(h);
    buf.resize(rd);
    if (buf.size() >= 3 && (uint8_t)buf[0] == 0xEF && (uint8_t)buf[1] == 0xBB && (uint8_t)buf[2] == 0xBF) buf.erase(0, 3);
    std::wstring text = net::FromUtf8(buf);
    for (auto& line : Split(text, L"\n")) {
        auto f = Split(line, L"\t");
        if (f.empty()) continue;
        std::map<std::wstring, std::wstring> kv;
        for (size_t i = 1; i < f.size(); ++i) {
            size_t eq = f[i].find(L'=');
            if (eq != std::wstring::npos) kv[f[i].substr(0, eq)] = Unesc(f[i].substr(eq + 1));
        }
        auto num = [&](const wchar_t* k, double d) { auto it = kv.find(k); return it == kv.end() ? d : _wtof(it->second.c_str()); };
        if (f[0] == L"view") {
            g_snap = num(L"snap", 1) != 0;
            wantCur = (int)num(L"current", 0);
            if (kv.count(L"ox")) { // 旧形式
                legacyView = true;
                legacyOx = num(L"ox", -40); legacyOy = num(L"oy", -40); legacyZoom = std::clamp(num(L"zoom", 1.0), 0.1, 8.0);
            }
        } else if (f[0] == L"floor") {
            Floor fl;
            fl.name = kv[L"name"].empty() ? std::to_wstring(g_floors.size() + 1) + L"F" : kv[L"name"];
            fl.ox = num(L"ox", -40); fl.oy = num(L"oy", -40); fl.zoom = std::clamp(num(L"zoom", 1.0), 0.1, 8.0);
            fl.viewSaved = true;
            g_floors.push_back(fl);
        } else if (f[0] == L"obj") {
            LObj o;
            o.id = g_nextId++;
            o.type = (int)num(L"type", OT_RECT);
            if (o.type < OT_LINE || o.type > OT_DEVICE) continue;
            o.x1 = num(L"x1", 0); o.y1 = num(L"y1", 0); o.x2 = num(L"x2", 0); o.y2 = num(L"y2", 0);
            o.text = kv[L"text"];
            o.fontSize = std::clamp((int)num(L"size", 16), 4, 400);
            o.host = kv[L"host"]; o.mac = kv[L"mac"];
            o.name = kv[L"name"]; o.ip = kv[L"ip"]; o.url = kv[L"url"];
            o.method = std::clamp((int)num(L"method", AM_PING), (int)AM_PING, (int)AM_HTTPS);
            Normalize(o);
            if (g_floors.empty()) g_floors.push_back(Floor{ L"1F" });
            g_floors.back().objs.push_back(o);
        }
    }
    finish();
}

// フロアの内容を表示用に展開する / 表示中の内容をフロアへ書き戻す
void LoadFloorToView(int f)
{
    g_cur = f;
    Floor& fl = g_floors[f];
    g_objs = fl.objs;
    g_undo = fl.undo;
    g_ox = fl.ox; g_oy = fl.oy; g_zoom = fl.zoom;
    for (auto& o : g_objs) o.sel = false;
}

void StoreViewToFloor()
{
    if (g_cur < 0 || g_cur >= (int)g_floors.size()) return;
    Floor& fl = g_floors[g_cur];
    fl.objs = g_objs;
    fl.undo = g_undo;
    fl.ox = g_ox; fl.oy = g_oy; fl.zoom = g_zoom;
    fl.viewSaved = true;
}

// 変更を確定 (保存・監視対象の更新・再描画)
void Commit()
{
    SaveLayout();
    SyncDeviceTargets();
    LayoutOnClientsChanged();
}

// ================================================================ 外部機器の生死確認
bool PingAlive(const std::wstring& host)
{
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    ADDRINFOW* res = nullptr;
    if (GetAddrInfoW(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    IPAddr addr = ((sockaddr_in*)res->ai_addr)->sin_addr.s_addr;
    FreeAddrInfoW(res);
    HANDLE h = IcmpCreateFile();
    if (h == INVALID_HANDLE_VALUE) return false;
    char data[32] = "HamuRemote ping";
    std::vector<BYTE> reply(sizeof(ICMP_ECHO_REPLY) + sizeof(data) + 64);
    bool ok = false;
    for (int i = 0; i < 2 && !ok; ++i) {
        DWORD n = IcmpSendEcho(h, addr, data, sizeof(data), nullptr, reply.data(), (DWORD)reply.size(), 1000);
        ok = n > 0 && ((ICMP_ECHO_REPLY*)reply.data())->Status == IP_SUCCESS;
    }
    IcmpCloseHandle(h);
    return ok;
}

bool HttpAlive(const std::wstring& url)
{
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = L"", path[2048] = L"";
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    bool ok = false;
    HINTERNET s = WinHttpOpen(L"HamuRemote/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return false;
    WinHttpSetTimeouts(s, 3000, 3000, 3000, 3000);
    HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
    if (c) {
        bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
        HINTERNET r = WinHttpOpenRequest(c, L"GET", path[0] ? path : L"/", nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
        if (r) {
            if (https) { // 機器の自己署名証明書でも「生きている」と判定する
                DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                          SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
                WinHttpSetOption(r, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof(f));
            }
            ok = WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                 WinHttpReceiveResponse(r, nullptr); // 応答が返れば (ステータスに関係なく) 生存
            WinHttpCloseHandle(r);
        }
        WinHttpCloseHandle(c);
    }
    WinHttpCloseHandle(s);
    return ok;
}

std::wstring CheckUrl(const DevTarget& t)
{
    const wchar_t* scheme = t.method == AM_HTTPS ? L"https://" : L"http://";
    if (!t.url.empty() && _wcsnicmp(t.url.c_str(), scheme, wcslen(scheme)) == 0) return t.url;
    return scheme + t.ip + L"/";
}

void MonitorThread(int gen)
{
    while (g_monGen == gen) {
        std::vector<DevTarget> list;
        {
            std::lock_guard<std::mutex> lk(g_devMtx);
            list = g_devTargets;
        }
        for (auto& t : list) {
            if (g_monGen != gen) break;
            bool alive = false;
            if (!t.ip.empty()) alive = (t.method == AM_PING) ? PingAlive(t.ip) : HttpAlive(CheckUrl(t));
            {
                std::lock_guard<std::mutex> lk(g_devMtx);
                if (g_monGen != gen) break;
                DevState& st = g_devState[t.id];
                st.alive = alive ? 1 : 0;
                st.checked = GetTickCount64();
            }
            HWND w = g_lw;
            if (w && g_monGen == gen) PostMessageW(w, WM_L_DEVUPDATE, 0, 0);
        }
        WaitForSingleObject(g_monWake, MONITOR_INTERVAL_MS);
    }
}

void SyncDeviceTargets()
{
    // 外部機器は全フロア分を監視する (フロアを切り替えたときにすぐ状態が分かるように)
    std::vector<DevTarget> v;
    for (size_t f = 0; f < g_floors.size(); ++f)
        for (auto& o : ((int)f == g_cur ? g_objs : g_floors[f].objs))
            if (o.type == OT_DEVICE) v.push_back(DevTarget{ o.id, o.ip, o.url, o.method });
    bool changed;
    {
        std::lock_guard<std::mutex> lk(g_devMtx);
        changed = v.size() != g_devTargets.size();
        for (size_t i = 0; !changed && i < v.size(); ++i)
            changed = v[i].id != g_devTargets[i].id || v[i].ip != g_devTargets[i].ip ||
                      v[i].url != g_devTargets[i].url || v[i].method != g_devTargets[i].method;
        g_devTargets = v;
        if (changed) // 条件が変わった機器は再確認するまで「未確認」に戻す
            for (auto& t : v) g_devState[t.id].alive = -1;
    }
    if (changed && g_monWake) SetEvent(g_monWake);
}

int DevAlive(int id, ULONGLONG* checked = nullptr)
{
    std::lock_guard<std::mutex> lk(g_devMtx);
    auto it = g_devState.find(id);
    if (it == g_devState.end()) return -1;
    if (checked) *checked = it->second.checked;
    return it->second.alive;
}

// ================================================================ 端末の表示要求
void UpdateClientRequests()
{
    for (auto& c : g_clients) {
        bool vis = g_lw && !g_editMode && IsWindowVisible(g_lw) && !IsIconic(g_lw) && IsOnCurrentFloor(c.get());
        bool was = c->layoutVisible.exchange(vis);
        int w = 0, h = 0;
        if (vis) {
            // 配置オブジェクトの大きさ、情報パネル表示中ならパネルの大きさで画面を要求
            for (auto& o : g_objs)
                if (o.type == OT_CLIENT && ResolveClient(o) == c.get()) {
                    w = std::max(w, (int)((o.x2 - o.x1) * g_zoom));
                    h = std::max(h, (int)((o.y2 - o.y1) * g_zoom));
                    if (o.id == g_infoId) { w = std::max(w, S(280)); h = std::max(h, S(210)); }
                }
        }
        c->layoutW = w;
        c->layoutH = h;
        if (vis && !was) { c->refreshNow = true; if (c->wake) SetEvent(c->wake); }
    }
}

// ================================================================ 描画
COLORREF StatusColor(int st)
{
    switch (st) {
    case CS_ONLINE:   return RGB(46, 160, 90);
    case CS_AUTHFAIL: return RGB(200, 70, 60);
    case CS_CONNECTING: return RGB(200, 160, 40);
    default:          return RGB(140, 144, 150);
    }
}

const wchar_t* StatusText(int st)
{
    switch (st) {
    case CS_ONLINE:     return L"接続中";
    case CS_AUTHFAIL:   return L"認証エラー";
    case CS_CONNECTING: return L"接続試行中";
    default:            return L"オフライン";
    }
}

const wchar_t* MethodText(int m) { return m == AM_HTTP ? L"HTTP" : m == AM_HTTPS ? L"HTTPS" : L"PING"; }

RECT ObjScreenRect(const LObj& o)
{
    RECT r{ ToSX(std::min(o.x1, o.x2)), ToSY(std::min(o.y1, o.y2)), ToSX(std::max(o.x1, o.x2)), ToSY(std::max(o.y1, o.y2)) };
    return r;
}

void DrawText2(HDC dc, const std::wstring& t, RECT r, UINT fmt, COLORREF col)
{
    SetTextColor(dc, col);
    DrawTextW(dc, t.c_str(), -1, &r, fmt | DT_NOPREFIX);
}

void PaintClientObj(HDC dc, const LObj& o)
{
    RECT r = ObjScreenRect(o);
    Client* c = ResolveClient(o);
    int st = c ? c->status.load() : CS_OFFLINE;
    COLORREF col = c ? StatusColor(st) : RGB(120, 120, 120);
    int capH = std::max(2, (int)(20 * g_zoom));

    HBRUSH body = CreateSolidBrush(c && st == CS_ONLINE ? RGB(24, 26, 30) : RGB(232, 234, 238));
    FillRect(dc, &r, body);
    DeleteObject(body);
    RECT cap{ r.left, r.top, r.right, std::min(r.bottom, r.top + capH) };
    HBRUSH cb = CreateSolidBrush(col);
    FillRect(dc, &cap, cb);
    DeleteObject(cb);

    std::wstring name = c ? c->e.name : (L"未登録: " + o.host);
    int fpx = (int)(12 * g_zoom);
    if (fpx >= 5) {
        HFONT f = MakeFont(fpx, true);
        HGDIOBJ of = SelectObject(dc, f);
        RECT tr = cap;
        tr.left += 4;
        tr.right -= 2;
        DrawText2(dc, name, tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS, RGB(255, 255, 255));
        SelectObject(dc, of);
        DeleteObject(f);
    }
    RECT img{ r.left + 2, cap.bottom + 2, r.right - 2, r.bottom - 2 };
    bool drawn = false;
    if (c && st == CS_ONLINE && !g_editMode && img.right > img.left + 4 && img.bottom > img.top + 4) {
        std::lock_guard<std::mutex> lk(c->mtx);
        if (c->bmp) { DrawFitBitmap(dc, img, c->bmp, c->bmpW, c->bmpH, nullptr); drawn = true; }
    }
    if (!drawn && fpx >= 5) {
        HFONT f = MakeFont(fpx);
        HGDIOBJ of = SelectObject(dc, f);
        std::wstring t;
        if (!c) t = L"(一覧にありません)";
        else {
            t = StatusText(st);
            std::lock_guard<std::mutex> lk(c->mtx);
            if (!c->infoIp.empty()) t += L"\n" + c->infoIp;
            else t += L"\n" + c->e.host;
        }
        DrawText2(dc, t, img, DT_CENTER | DT_WORDBREAK, st == CS_ONLINE ? RGB(220, 220, 225) : RGB(80, 84, 90));
        SelectObject(dc, of);
        DeleteObject(f);
    }
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
}

void PaintDeviceObj(HDC dc, const LObj& o)
{
    RECT r = ObjScreenRect(o);
    int alive = DevAlive(o.id);
    COLORREF fill = alive == 1 ? RGB(220, 245, 228) : alive == 0 ? RGB(250, 225, 222) : RGB(240, 240, 240);
    COLORREF edge = alive == 1 ? RGB(46, 160, 90) : alive == 0 ? RGB(200, 70, 60) : RGB(150, 150, 150);
    HBRUSH b = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, std::max(1, (int)(2 * g_zoom)), edge);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, pen);
    int rr = std::max(2, (int)(10 * g_zoom));
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rr, rr);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(pen);
    int fpx = (int)(12 * g_zoom);
    if (fpx >= 5) {
        HFONT f = MakeFont(fpx);
        HGDIOBJ of = SelectObject(dc, f);
        RECT tr = r;
        InflateRect(&tr, -4, -3);
        std::wstring t = (o.name.empty() ? L"(名前なし)" : o.name) + L"\n" + o.ip + L"  [" + MethodText(o.method) + L"]";
        DrawText2(dc, t, tr, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS, RGB(40, 44, 50));
        SelectObject(dc, of);
        DeleteObject(f);
    }
}

void PaintShape(HDC dc, const LObj& o)
{
    HPEN pen = CreatePen(PS_SOLID, std::max(1, (int)(2 * g_zoom)), RGB(60, 64, 72));
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    switch (o.type) {
    case OT_LINE:
        MoveToEx(dc, ToSX(o.x1), ToSY(o.y1), nullptr);
        LineTo(dc, ToSX(o.x2), ToSY(o.y2));
        break;
    case OT_RECT: {
        RECT r = ObjScreenRect(o);
        Rectangle(dc, r.left, r.top, r.right + 1, r.bottom + 1);
        break;
    }
    case OT_ELLIPSE: {
        RECT r = ObjScreenRect(o);
        Ellipse(dc, r.left, r.top, r.right + 1, r.bottom + 1);
        break;
    }
    case OT_TEXT: {
        RECT r = ObjScreenRect(o);
        int px = (int)(o.fontSize * g_zoom);
        if (px >= 4) {
            HFONT f = MakeFont(px);
            HGDIOBJ of = SelectObject(dc, f);
            DrawText2(dc, o.text, r, DT_LEFT | DT_WORDBREAK, RGB(30, 34, 40));
            SelectObject(dc, of);
            DeleteObject(f);
        }
        if (g_editMode && o.sel) {
            HPEN dp = CreatePen(PS_DOT, 1, RGB(120, 120, 120));
            SelectObject(dc, dp);
            Rectangle(dc, r.left, r.top, r.right, r.bottom);
            SelectObject(dc, pen);
            DeleteObject(dp);
        }
        break;
    }
    }
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
}

void PaintHandle(HDC dc, int x, int y)
{
    int h = S(4);
    RECT r{ x - h, y - h, x + h + 1, y + h + 1 };
    HBRUSH b = CreateSolidBrush(RGB(255, 255, 255));
    FillRect(dc, &r, b);
    DeleteObject(b);
    HBRUSH e = CreateSolidBrush(RGB(30, 110, 230));
    FrameRect(dc, &r, e);
    DeleteObject(e);
}

void PaintSelection(HDC dc, const LObj& o)
{
    if (o.type == OT_LINE) {
        PaintHandle(dc, ToSX(o.x1), ToSY(o.y1));
        PaintHandle(dc, ToSX(o.x2), ToSY(o.y2));
        return;
    }
    RECT r = ObjScreenRect(o);
    HPEN pen = CreatePen(PS_DOT, 1, RGB(30, 110, 230));
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, r.left - 2, r.top - 2, r.right + 3, r.bottom + 3);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
    PaintHandle(dc, r.left, r.top);
    PaintHandle(dc, r.right, r.bottom);
}

void PaintInfoPanel(HDC dc)
{
    RECT p = PanelRect();
    if (p.right <= p.left) return;
    FillRect(dc, &p, GetSysColorBrush(COLOR_BTNFACE));
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(200, 200, 205));
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, p.left, p.top, nullptr);
    LineTo(dc, p.left, p.bottom);
    SelectObject(dc, op);
    DeleteObject(pen);
    SetBkMode(dc, TRANSPARENT);
    RECT r{ p.left + S(12), p.top + S(10), p.right - S(12), p.bottom - S(10) };
    LObj* o = FindObj(g_infoId);
    HGDIOBJ of = SelectObject(dc, g_font);
    if (!o) {
        DrawText2(dc, L"クライアントや外部機器をクリックすると、ここに情報が表示されます。\n\n"
                      L"・クライアント: ダブルクリックでリモート操作\n"
                      L"・外部機器: ダブルクリックで設定画面のURLを開く\n\n"
                      L"配置を変更するには「編集モード」をオンにします。",
                  r, DT_LEFT | DT_WORDBREAK, RGB(60, 60, 66));
        SelectObject(dc, of);
        return;
    }
    std::wstring head, body;
    if (o->type == OT_CLIENT) {
        Client* c = ResolveClient(*o);
        if (!c) {
            head = L"未登録のクライアント";
            body = L"ホスト: " + o->host + L"\n\nメイン画面の一覧にこの端末がありません。";
        } else {
            int st = c->status;
            head = c->e.name;
            RECT img{ r.left, r.top + S(26), r.right, r.top + S(26) + (r.right - r.left) * 3 / 4 };
            HBRUSH ib = CreateSolidBrush(RGB(20, 22, 26));
            FillRect(dc, &img, ib);
            DeleteObject(ib);
            std::wstring user, ip, mac;
            {
                std::lock_guard<std::mutex> lk(c->mtx);
                if (st == CS_ONLINE && c->bmp) DrawFitBitmap(dc, img, c->bmp, c->bmpW, c->bmpH, nullptr);
                user = c->infoUser;
                ip = c->infoIp;
            }
            mac = c->e.mac;
            body = std::wstring(L"状態: ") + StatusText(st) + L"\n";
            body += L"ホスト: " + c->e.host + L"\n";
            body += L"IPアドレス: " + (ip.empty() ? L"-" : ip) + L"\n";
            body += L"MACアドレス: " + (mac.empty() ? L"-" : mac) + L"\n";
            body += L"ユーザー: " + (st != CS_ONLINE ? L"-" : user.empty() ? L"(サインイン前)" : user) + L"\n\n";
            body += L"ダブルクリックでリモート操作";
            r.top = img.bottom + S(10);
            SelectObject(dc, g_fontBold);
            RECT hr{ p.left + S(12), p.top + S(10), p.right - S(12), p.top + S(30) };
            DrawText2(dc, head, hr, DT_SINGLELINE | DT_END_ELLIPSIS, RGB(20, 20, 24));
            SelectObject(dc, g_font);
            DrawText2(dc, body, r, DT_LEFT | DT_WORDBREAK, RGB(40, 40, 46));
            SelectObject(dc, of);
            return;
        }
    } else if (o->type == OT_DEVICE) {
        ULONGLONG checked = 0;
        int alive = DevAlive(o->id, &checked);
        head = o->name.empty() ? L"(名前なし)" : o->name;
        body = std::wstring(L"状態: ") + (alive == 1 ? L"応答あり" : alive == 0 ? L"応答なし" : L"確認中...") + L"\n";
        body += L"IPアドレス: " + o->ip + L"\n";
        body += std::wstring(L"生死確認: ") + MethodText(o->method) + L"\n";
        body += L"設定画面URL: " + (o->url.empty() ? L"http://" + o->ip + L"/" : o->url) + L"\n";
        if (checked) {
            ULONGLONG ago = (GetTickCount64() - checked) / 1000;
            body += L"最終確認: " + std::to_wstring(ago) + L" 秒前\n";
        }
        body += L"\nダブルクリックで設定画面を開く";
    } else {
        head = L"図形";
    }
    SelectObject(dc, g_fontBold);
    RECT hr = r;
    hr.bottom = hr.top + S(20);
    DrawText2(dc, head, hr, DT_SINGLELINE | DT_END_ELLIPSIS, RGB(20, 20, 24));
    SelectObject(dc, g_font);
    r.top += S(28);
    DrawText2(dc, body, r, DT_LEFT | DT_WORDBREAK, RGB(40, 40, 46));
    SelectObject(dc, of);
}

void PaintCanvas(HDC dc)
{
    RECT cr = CanvasRect();
    FillRect(dc, &cr, (HBRUSH)GetStockObject(WHITE_BRUSH));
    HRGN clip = CreateRectRgnIndirect(&cr);
    SelectClipRgn(dc, clip);

    // グリッド
    if (GRID * g_zoom >= 6) {
        HPEN minor = CreatePen(PS_SOLID, 1, RGB(236, 239, 243));
        HPEN major = CreatePen(PS_SOLID, 1, RGB(205, 211, 220));
        double wx0 = ToWX(cr.left), wy0 = ToWY(cr.top), wx1 = ToWX(cr.right), wy1 = ToWY(cr.bottom);
        long gx0 = (long)std::floor(wx0 / GRID), gx1 = (long)std::ceil(wx1 / GRID);
        long gy0 = (long)std::floor(wy0 / GRID), gy1 = (long)std::ceil(wy1 / GRID);
        for (long gx = gx0; gx <= gx1; ++gx) {
            SelectObject(dc, gx % 5 == 0 ? major : minor);
            int x = ToSX(gx * GRID);
            MoveToEx(dc, x, cr.top, nullptr);
            LineTo(dc, x, cr.bottom);
        }
        for (long gy = gy0; gy <= gy1; ++gy) {
            SelectObject(dc, gy % 5 == 0 ? major : minor);
            int y = ToSY(gy * GRID);
            MoveToEx(dc, cr.left, y, nullptr);
            LineTo(dc, cr.right, y);
        }
        SelectObject(dc, GetStockObject(BLACK_PEN));
        DeleteObject(minor);
        DeleteObject(major);
    }
    SetBkMode(dc, TRANSPARENT);

    // 図形 → 端末の順に描く (端末を上に)
    for (auto& o : g_objs)
        if (o.type <= OT_TEXT) PaintShape(dc, o);
    for (auto& o : g_objs) {
        if (o.type == OT_CLIENT) PaintClientObj(dc, o);
        else if (o.type == OT_DEVICE) PaintDeviceObj(dc, o);
        if (!g_editMode && o.id == g_infoId && o.type >= OT_CLIENT) {
            RECT r = ObjScreenRect(o);
            HPEN p = CreatePen(PS_SOLID, 3, RGB(30, 110, 230));
            HGDIOBJ op = SelectObject(dc, p);
            HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, r.left - 3, r.top - 3, r.right + 4, r.bottom + 4);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(p);
        }
    }
    if (g_editMode)
        for (auto& o : g_objs)
            if (o.sel) PaintSelection(dc, o);

    // 作成中のプレビュー / 範囲選択
    if (g_drag == DM_CREATE) {
        LObj t;
        t.type = g_tool == T_LINE ? OT_LINE : g_tool == T_ELLIPSE ? OT_ELLIPSE : OT_RECT;
        t.x1 = g_wx0; t.y1 = g_wy0; t.x2 = g_wxCur; t.y2 = g_wyCur;
        PaintShape(dc, t);
    } else if (g_drag == DM_RUBBER) {
        HPEN p = CreatePen(PS_DOT, 1, RGB(30, 110, 230));
        HGDIOBJ op = SelectObject(dc, p);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, ToSX(std::min(g_wx0, g_wxCur)), ToSY(std::min(g_wy0, g_wyCur)),
                  ToSX(std::max(g_wx0, g_wxCur)), ToSY(std::max(g_wy0, g_wyCur)));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(p);
    }
    SelectClipRgn(dc, nullptr);
    DeleteObject(clip);
}

// ================================================================ 当たり判定
double DistSeg(double px, double py, double x1, double y1, double x2, double y2)
{
    double dx = x2 - x1, dy = y2 - y1, len2 = dx * dx + dy * dy;
    double t = len2 > 0 ? std::clamp(((px - x1) * dx + (py - y1) * dy) / len2, 0.0, 1.0) : 0.0;
    double cx = x1 + t * dx - px, cy = y1 + t * dy - py;
    return std::sqrt(cx * cx + cy * cy);
}

bool HitObj(const LObj& o, double wx, double wy)
{
    double tol = 6.0 / g_zoom;
    switch (o.type) {
    case OT_LINE:
        return DistSeg(wx, wy, o.x1, o.y1, o.x2, o.y2) <= tol;
    case OT_RECT: { // 輪郭だけ (中の端末を選びやすくするため)
        bool inOuter = wx >= o.x1 - tol && wx <= o.x2 + tol && wy >= o.y1 - tol && wy <= o.y2 + tol;
        bool inInner = wx > o.x1 + tol && wx < o.x2 - tol && wy > o.y1 + tol && wy < o.y2 - tol;
        return inOuter && !inInner;
    }
    case OT_ELLIPSE: {
        double cx = (o.x1 + o.x2) / 2, cy = (o.y1 + o.y2) / 2, rx = (o.x2 - o.x1) / 2, ry = (o.y2 - o.y1) / 2;
        if (rx <= 0 || ry <= 0) return false;
        double d = std::sqrt(((wx - cx) / rx) * ((wx - cx) / rx) + ((wy - cy) / ry) * ((wy - cy) / ry));
        return std::fabs(d - 1.0) * std::min(rx, ry) <= tol;
    }
    default:
        return wx >= o.x1 && wx <= o.x2 && wy >= o.y1 && wy <= o.y2;
    }
}

// 端末 → テキスト → 図形 の優先で、上に描かれているものから探す
LObj* HitTopmost(double wx, double wy, bool devicesOnly = false)
{
    for (int pass = 0; pass < 2; ++pass)
        for (auto it = g_objs.rbegin(); it != g_objs.rend(); ++it) {
            bool dev = it->type >= OT_CLIENT;
            if ((pass == 0) != dev) continue;
            if (devicesOnly && !dev) continue;
            if (HitObj(*it, wx, wy)) return &*it;
        }
    return nullptr;
}

// 選択中1つのハンドルに当たったか
bool HitHandle(int sx, int sy, int& id, int& handle)
{
    int tol = S(6);
    for (auto& o : g_objs) {
        if (!o.sel) continue;
        int hx1 = ToSX(o.x1), hy1 = ToSY(o.y1), hx2 = ToSX(o.x2), hy2 = ToSY(o.y2);
        if (abs(sx - hx2) <= tol && abs(sy - hy2) <= tol) { id = o.id; handle = 2; return true; }
        if (abs(sx - hx1) <= tol && abs(sy - hy1) <= tol) { id = o.id; handle = 1; return true; }
    }
    return false;
}

// ================================================================ ダイアログ
LObj g_dlgObj;
std::vector<Client*> g_dlgCandidates;
std::vector<Client*> g_dlgChosen;
bool g_dlgMulti = true;

INT_PTR CALLBACK TextDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG: {
        std::wstring t;
        for (wchar_t c : g_dlgObj.text) { if (c == L'\n') t += L"\r\n"; else t += c; }
        SetDlgItemTextW(dlg, IDC_L_TEXT, t.c_str());
        SetDlgItemInt(dlg, IDC_L_FONTSIZE, g_dlgObj.fontSize, FALSE);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            std::wstring t = GetDlgText(dlg, IDC_L_TEXT), u;
            for (wchar_t c : t) if (c != L'\r') u += c;
            if (Trim(u).empty()) { MessageBoxW(dlg, L"テキストを入力してください。", kAppTitle, MB_OK | MB_ICONWARNING); return TRUE; }
            g_dlgObj.text = u;
            g_dlgObj.fontSize = std::clamp((int)GetDlgItemInt(dlg, IDC_L_FONTSIZE, nullptr, FALSE), 4, 400);
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

INT_PTR CALLBACK ClientDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG: {
        HWND lb = GetDlgItem(dlg, IDC_L_CLIENTLIST);
        if (!g_dlgMulti) {
            // 単一選択に変更 (スタイルは作成後に変えられないので、選択数で制御)
            SetWindowTextW(dlg, L"クライアントの割り当て");
        }
        for (Client* c : g_dlgCandidates) {
            std::wstring t = c->e.name;
            if (c->e.name != c->e.host) t += L"  (" + c->e.host + L")";
            SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)t.c_str());
        }
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDC_L_CLIENTLIST && HIWORD(w) == LBN_DBLCLK) {
            SendMessageW(dlg, WM_COMMAND, IDOK, 0);
            return TRUE;
        }
        if (LOWORD(w) == IDOK) {
            HWND lb = GetDlgItem(dlg, IDC_L_CLIENTLIST);
            int n = (int)SendMessageW(lb, LB_GETSELCOUNT, 0, 0);
            std::vector<int> idx(std::max(0, n));
            if (n > 0) SendMessageW(lb, LB_GETSELITEMS, n, (LPARAM)idx.data());
            if (n <= 0) { MessageBoxW(dlg, L"クライアントを選択してください。", kAppTitle, MB_OK | MB_ICONWARNING); return TRUE; }
            if (!g_dlgMulti && n > 1) { MessageBoxW(dlg, L"1台だけ選択してください。", kAppTitle, MB_OK | MB_ICONWARNING); return TRUE; }
            g_dlgChosen.clear();
            for (int i : idx)
                if (i >= 0 && i < (int)g_dlgCandidates.size()) g_dlgChosen.push_back(g_dlgCandidates[i]);
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

INT_PTR CALLBACK DeviceDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG: {
        SetDlgItemTextW(dlg, IDC_L_NAME, g_dlgObj.name.c_str());
        SetDlgItemTextW(dlg, IDC_L_IP, g_dlgObj.ip.c_str());
        SetDlgItemTextW(dlg, IDC_L_URL, g_dlgObj.url.c_str());
        HWND cb = GetDlgItem(dlg, IDC_L_METHOD);
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"PING (ICMP)");
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"HTTP (http://で応答があるか)");
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"HTTPS (https://で応答があるか)");
        SendMessageW(cb, CB_SETCURSEL, g_dlgObj.method, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            std::wstring name = Trim(GetDlgText(dlg, IDC_L_NAME)), ip = Trim(GetDlgText(dlg, IDC_L_IP));
            if (ip.empty()) { MessageBoxW(dlg, L"IPアドレス(またはホスト名)を入力してください。", kAppTitle, MB_OK | MB_ICONWARNING); return TRUE; }
            g_dlgObj.name = name;
            g_dlgObj.ip = ip;
            g_dlgObj.url = Trim(GetDlgText(dlg, IDC_L_URL));
            int sel = (int)SendDlgItemMessageW(dlg, IDC_L_METHOD, CB_GETCURSEL, 0, 0);
            g_dlgObj.method = std::clamp(sel, (int)AM_PING, (int)AM_HTTPS);
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

INT_PTR CALLBACK UrlDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG: {
        std::wstring info = (g_dlgObj.name.empty() ? std::wstring(L"(名前なし)") : g_dlgObj.name) + L"  (" + g_dlgObj.ip + L")";
        SetDlgItemTextW(dlg, IDC_L_URLINFO, info.c_str());
        std::wstring url = g_dlgObj.url.empty() ? L"http://" + g_dlgObj.ip + L"/" : g_dlgObj.url;
        SetDlgItemTextW(dlg, IDC_L_URL2, url.c_str());
        SendDlgItemMessageW(dlg, IDC_L_URL2, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(dlg, IDC_L_URL2));
        return FALSE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            std::wstring url = Trim(GetDlgText(dlg, IDC_L_URL2));
            if (url.empty()) return TRUE;
            if (url.find(L"://") == std::wstring::npos) url = L"http://" + url;
            g_dlgObj.url = url;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

// ================================================================ 操作
std::wstring g_otherFloorNames; // 直前の配置で「他のフロアに配置済み」だった端末

int PlaceClients(const std::vector<Client*>& list, double wx, double wy, int* skipped)
{
    std::vector<Client*> todo;
    int skip = 0;
    g_otherFloorNames.clear();
    for (Client* c : list) {
        int pf = PlacedFloor(c);
        if (pf >= 0 || std::find(todo.begin(), todo.end(), c) != todo.end()) {
            ++skip;
            if (pf >= 0 && pf != g_cur) g_otherFloorNames += (g_otherFloorNames.empty() ? L"" : L", ") + c->e.name + L"(" + g_floors[pf].name + L")";
        } else {
            todo.push_back(c);
        }
    }
    if (skipped) *skipped = skip;
    if (todo.empty()) return 0;
    std::sort(todo.begin(), todo.end(), [](Client* a, Client* b) { return NaturalLess(a->e.name, b->e.name); });
    PushUndo();
    for (auto& o : g_objs) o.sel = false;
    int cols = (int)std::ceil(std::sqrt((double)todo.size()));
    double sx = Snap(wx), sy = Snap(wy);
    for (size_t i = 0; i < todo.size(); ++i) {
        LObj o;
        o.id = g_nextId++;
        o.type = OT_CLIENT;
        o.x1 = sx + (i % cols) * (CLIENT_W + GRID);
        o.y1 = sy + (i / cols) * (CLIENT_H + GRID);
        o.x2 = o.x1 + CLIENT_W;
        o.y2 = o.y1 + CLIENT_H;
        o.host = todo[i]->e.host;
        o.mac = todo[i]->e.mac;
        o.sel = true;
        g_objs.push_back(o);
    }
    Commit();
    return (int)todo.size();
}

void DeleteSelected()
{
    bool any = std::any_of(g_objs.begin(), g_objs.end(), [](const LObj& o) { return o.sel; });
    if (!any) return;
    PushUndo();
    g_objs.erase(std::remove_if(g_objs.begin(), g_objs.end(), [](const LObj& o) { return o.sel; }), g_objs.end());
    Commit();
}

void Undo()
{
    if (g_undo.empty()) { SetStatus(L"元に戻せる操作はありません"); return; }
    g_objs = g_undo.back();
    g_undo.pop_back();
    Commit();
}

void SetTool(int t)
{
    g_tool = t;
    for (int id = ID_L_SELECT; id <= ID_L_DEVICE; ++id)
        CheckDlgButton(g_lw, id, (id - ID_L_SELECT) == t ? BST_CHECKED : BST_UNCHECKED);
    static const wchar_t* hints[] = {
        L"選択: クリックで選択 / Shift+クリックで追加選択 / 空き地をドラッグで範囲選択 / ドラッグで移動 / 角の□でサイズ変更 / Deleteで削除 / ダブルクリックで編集",
        L"線: ドラッグして線を引きます",
        L"四角: ドラッグして四角形を描きます",
        L"円: ドラッグして円(楕円)を描きます",
        L"テキスト: 置きたい場所をクリックします",
        L"クライアント: 置きたい場所をクリックして端末を選びます (メイン画面のタイルをドラッグ＆ドロップでもOK)",
        L"外部機器: 置きたい場所をクリックして、機器名とIPアドレスを入力します",
    };
    SetStatus(hints[std::clamp(t, 0, 6)]);
}

void SetEditMode(bool edit)
{
    g_editMode = edit;
    CheckDlgButton(g_lw, ID_L_EDIT, edit ? BST_CHECKED : BST_UNCHECKED);
    for (int id = ID_L_SELECT; id <= ID_L_UNDO; ++id) EnableWindow(GetDlgItem(g_lw, id), edit);
    if (!edit) {
        for (auto& o : g_objs) o.sel = false;
        SetStatus(L"閲覧モード: クリックで情報表示 / ダブルクリックでリモート操作・設定画面 / ドラッグでスクロール / ホイールで拡大縮小");
    } else {
        SetTool(g_tool);
    }
    g_drag = DM_NONE;
    UpdateClientRequests();
    Invalidate();
}

void Zoom(double factor, int sx, int sy)
{
    double wx = ToWX(sx), wy = ToWY(sy);
    g_zoom = std::clamp(g_zoom * factor, 0.1, 8.0);
    RECT cr = CanvasRect();
    g_ox = wx - (sx - cr.left) / g_zoom;
    g_oy = wy - (sy - cr.top) / g_zoom;
    UpdateClientRequests();
    Invalidate();
}

void FitAll()
{
    if (g_objs.empty()) { g_ox = -40; g_oy = -40; g_zoom = 1.0; Invalidate(); return; }
    double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;
    for (auto& o : g_objs) {
        x0 = std::min({ x0, o.x1, o.x2 }); y0 = std::min({ y0, o.y1, o.y2 });
        x1 = std::max({ x1, o.x1, o.x2 }); y1 = std::max({ y1, o.y1, o.y2 });
    }
    RECT cr = CanvasRect();
    double w = std::max(1.0, x1 - x0 + 80), h = std::max(1.0, y1 - y0 + 80);
    g_zoom = std::clamp(std::min((cr.right - cr.left) / w, (cr.bottom - cr.top) / h), 0.1, 4.0);
    g_ox = x0 - 40 - ((cr.right - cr.left) / g_zoom - w) / 2;
    g_oy = y0 - 40 - ((cr.bottom - cr.top) / g_zoom - h) / 2;
    UpdateClientRequests();
    Invalidate();
}

void AddClientsByDialog(double wx, double wy)
{
    g_dlgCandidates.clear();
    for (auto& c : g_clients)
        if (!IsPlaced(c.get())) g_dlgCandidates.push_back(c.get());
    if (g_dlgCandidates.empty()) {
        MessageBoxW(g_lw, L"配置できるクライアントがありません。\n(一覧の端末はすべて配置済みか、一覧が空です)", kAppTitle, MB_OK | MB_ICONINFORMATION);
        return;
    }
    g_dlgMulti = true;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_CLIENT), g_lw, ClientDlgProc) != IDOK) return;
    int skipped = 0;
    int n = PlaceClients(g_dlgChosen, wx, wy, &skipped);
    SetStatus(std::to_wstring(n) + L" 台のクライアントを配置しました");
    SetTool(T_SELECT);
}

void EditObjectProps(LObj* o)
{
    if (!o) return;
    int id = o->id;
    if (o->type == OT_TEXT) {
        g_dlgObj = *o;
        if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_TEXT), g_lw, TextDlgProc) != IDOK) return;
        PushUndo();
        o = FindObj(id);
        o->text = g_dlgObj.text;
        o->fontSize = g_dlgObj.fontSize;
        Commit();
    } else if (o->type == OT_DEVICE) {
        g_dlgObj = *o;
        if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_DEVICE), g_lw, DeviceDlgProc) != IDOK) return;
        PushUndo();
        o = FindObj(id);
        o->name = g_dlgObj.name; o->ip = g_dlgObj.ip; o->url = g_dlgObj.url; o->method = g_dlgObj.method;
        Commit();
    } else if (o->type == OT_CLIENT) {
        Client* cur = ResolveClient(*o);
        g_dlgCandidates.clear();
        if (cur) g_dlgCandidates.push_back(cur);
        for (auto& c : g_clients)
            if (c.get() != cur && !IsPlaced(c.get())) g_dlgCandidates.push_back(c.get());
        if (g_dlgCandidates.empty()) return;
        g_dlgMulti = false;
        if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_CLIENT), g_lw, ClientDlgProc) != IDOK || g_dlgChosen.empty()) return;
        PushUndo();
        o = FindObj(id);
        o->host = g_dlgChosen[0]->e.host;
        o->mac = g_dlgChosen[0]->e.mac;
        Commit();
    }
}

void OpenDeviceUrl(LObj* o)
{
    int id = o->id;
    g_dlgObj = *o;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_URL), g_lw, UrlDlgProc) != IDOK) return;
    o = FindObj(id);
    if (!o) return;
    if (o->url != g_dlgObj.url) { // 指定したURL (ポート番号など) を保存
        o->url = g_dlgObj.url;
        Commit();
    }
    ShellExecuteW(g_lw, L"open", o->url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// ================================================================ マウス (編集モード)
void EditMouseDown(int sx, int sy, bool shift)
{
    double wx = ToWX(sx), wy = ToWY(sy);
    g_dragPt0 = POINT{ sx, sy };
    g_dragChanged = false;
    if (g_tool == T_SELECT) {
        int hid, hh;
        if (HitHandle(sx, sy, hid, hh)) {
            for (auto& o : g_objs) o.sel = (o.id == hid);
            g_drag = DM_RESIZE;
            g_resizeId = hid;
            g_resizeHandle = hh;
            g_dragOrig = g_objs;
            PushUndo();
            return;
        }
        LObj* hit = HitTopmost(wx, wy);
        if (hit) {
            if (shift) hit->sel = !hit->sel;
            else if (!hit->sel) { for (auto& o : g_objs) o.sel = false; hit->sel = true; }
            g_drag = hit->sel ? DM_MOVE : DM_NONE;
            g_wx0 = wx; g_wy0 = wy;
            g_dragOrig = g_objs;
            if (g_drag == DM_MOVE) PushUndo();
        } else {
            if (!shift) for (auto& o : g_objs) o.sel = false;
            g_drag = DM_RUBBER;
            g_wx0 = g_wxCur = wx;
            g_wy0 = g_wyCur = wy;
        }
        Invalidate();
        return;
    }
    if (g_tool == T_LINE || g_tool == T_RECT || g_tool == T_ELLIPSE) {
        g_drag = DM_CREATE;
        g_wx0 = g_wxCur = Snap(wx);
        g_wy0 = g_wyCur = Snap(wy);
        return;
    }
    // クリックで置く道具
    g_drag = DM_NONE;
    ReleaseCapture();
    if (g_tool == T_TEXT) {
        g_dlgObj = LObj{};
        g_dlgObj.fontSize = 16;
        if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_TEXT), g_lw, TextDlgProc) != IDOK) return;
        PushUndo();
        LObj o = g_dlgObj;
        o.id = g_nextId++;
        o.type = OT_TEXT;
        int lines = 1 + (int)std::count(o.text.begin(), o.text.end(), L'\n');
        size_t longest = 0, cur = 0;
        for (wchar_t c : o.text) { if (c == L'\n') { longest = std::max(longest, cur); cur = 0; } else ++cur; }
        longest = std::max(longest, cur);
        o.x1 = Snap(wx); o.y1 = Snap(wy);
        o.x2 = o.x1 + std::max(GRID * 2, std::ceil(longest * o.fontSize * 1.05 / GRID) * GRID);
        o.y2 = o.y1 + std::max(GRID, std::ceil(lines * o.fontSize * 1.5 / GRID) * GRID);
        for (auto& x : g_objs) x.sel = false;
        o.sel = true;
        g_objs.push_back(o);
        Commit();
        SetTool(T_SELECT);
    } else if (g_tool == T_CLIENT) {
        AddClientsByDialog(wx, wy);
    } else if (g_tool == T_DEVICE) {
        g_dlgObj = LObj{};
        if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_DEVICE), g_lw, DeviceDlgProc) != IDOK) return;
        PushUndo();
        LObj o = g_dlgObj;
        o.id = g_nextId++;
        o.type = OT_DEVICE;
        o.x1 = Snap(wx); o.y1 = Snap(wy);
        o.x2 = o.x1 + DEVICE_W; o.y2 = o.y1 + DEVICE_H;
        for (auto& x : g_objs) x.sel = false;
        o.sel = true;
        g_objs.push_back(o);
        Commit();
        SetTool(T_SELECT);
    }
}

void EditMouseMove(int sx, int sy)
{
    double wx = ToWX(sx), wy = ToWY(sy);
    if (g_drag == DM_MOVE) {
        double dx = wx - g_wx0, dy = wy - g_wy0;
        if (g_snap) { dx = std::round(dx / GRID) * GRID; dy = std::round(dy / GRID) * GRID; }
        for (size_t i = 0; i < g_objs.size() && i < g_dragOrig.size(); ++i) {
            if (!g_objs[i].sel) continue;
            g_objs[i].x1 = g_dragOrig[i].x1 + dx; g_objs[i].x2 = g_dragOrig[i].x2 + dx;
            g_objs[i].y1 = g_dragOrig[i].y1 + dy; g_objs[i].y2 = g_dragOrig[i].y2 + dy;
        }
        g_dragChanged = g_dragChanged || dx != 0 || dy != 0;
        Invalidate();
    } else if (g_drag == DM_RESIZE) {
        LObj* o = FindObj(g_resizeId);
        if (!o) return;
        if (g_resizeHandle == 1) { o->x1 = Snap(wx); o->y1 = Snap(wy); }
        else { o->x2 = Snap(wx); o->y2 = Snap(wy); }
        g_dragChanged = true;
        Invalidate();
    } else if (g_drag == DM_RUBBER || g_drag == DM_CREATE) {
        g_wxCur = g_drag == DM_CREATE ? Snap(wx) : wx;
        g_wyCur = g_drag == DM_CREATE ? Snap(wy) : wy;
        Invalidate();
    }
    wchar_t buf[64];
    swprintf_s(buf, L"X %.0f  Y %.0f  倍率 %.0f%%", Snap(wx), Snap(wy), g_zoom * 100);
    SendMessageW(g_lStatus, SB_SETTEXTW, 1, (LPARAM)buf);
}

void EditMouseUp()
{
    if (g_drag == DM_MOVE || g_drag == DM_RESIZE) {
        if (g_drag == DM_RESIZE) {
            LObj* o = FindObj(g_resizeId);
            if (o) {
                Normalize(*o);
                if (IsBox(o->type)) { // 小さすぎるサイズは防ぐ
                    if (o->x2 - o->x1 < 10) o->x2 = o->x1 + 10;
                    if (o->y2 - o->y1 < 10) o->y2 = o->y1 + 10;
                }
            }
        }
        if (g_dragChanged) Commit();
        else if (!g_undo.empty()) g_undo.pop_back(); // 何も変わらなかった
    } else if (g_drag == DM_RUBBER) {
        double x0 = std::min(g_wx0, g_wxCur), x1 = std::max(g_wx0, g_wxCur);
        double y0 = std::min(g_wy0, g_wyCur), y1 = std::max(g_wy0, g_wyCur);
        for (auto& o : g_objs) { // 範囲に完全に入っているものを選択
            double ox0 = std::min(o.x1, o.x2), ox1 = std::max(o.x1, o.x2), oy0 = std::min(o.y1, o.y2), oy1 = std::max(o.y1, o.y2);
            if (ox0 >= x0 && ox1 <= x1 && oy0 >= y0 && oy1 <= y1) o.sel = true;
        }
        int n = (int)std::count_if(g_objs.begin(), g_objs.end(), [](const LObj& o) { return o.sel; });
        SetStatus(std::to_wstring(n) + L" 個選択中 (ドラッグで移動 / Deleteで削除 / 矢印キーで微調整)");
    } else if (g_drag == DM_CREATE) {
        double w = std::fabs(g_wxCur - g_wx0), h = std::fabs(g_wyCur - g_wy0);
        if (w + h >= GRID / 2) {
            PushUndo();
            LObj o;
            o.id = g_nextId++;
            o.type = g_tool == T_LINE ? OT_LINE : g_tool == T_ELLIPSE ? OT_ELLIPSE : OT_RECT;
            o.x1 = g_wx0; o.y1 = g_wy0; o.x2 = g_wxCur; o.y2 = g_wyCur;
            Normalize(o);
            g_objs.push_back(o);
            Commit();
        }
    }
    g_drag = DM_NONE;
    Invalidate();
}

void NudgeSelected(double dx, double dy)
{
    bool any = std::any_of(g_objs.begin(), g_objs.end(), [](const LObj& o) { return o.sel; });
    if (!any) return;
    PushUndo();
    for (auto& o : g_objs)
        if (o.sel) { o.x1 += dx; o.x2 += dx; o.y1 += dy; o.y2 += dy; }
    Commit();
}

// ================================================================ ウインドウ
void CreateLayoutToolbar(HWND hw)
{
    struct B { int id; const wchar_t* text; int width; DWORD style; bool group; };
    const DWORD chk = BS_AUTOCHECKBOX | BS_PUSHLIKE, rad = BS_AUTORADIOBUTTON | BS_PUSHLIKE, btn = BS_PUSHBUTTON;
    const B defs[] = {
        { ID_L_EDIT, L"編集モード", 84, chk, true },
        { ID_L_SELECT, L"選択", 48, rad | WS_GROUP, true }, { ID_L_LINE, L"線", 40, rad, false },
        { ID_L_RECT, L"四角", 48, rad, false }, { ID_L_ELLIPSE, L"円", 40, rad, false },
        { ID_L_TEXT, L"テキスト", 64, rad, false }, { ID_L_CLIENT, L"クライアント", 88, rad, false },
        { ID_L_DEVICE, L"外部機器", 72, rad, false },
        { ID_L_DELETE, L"削除", 48, btn | WS_GROUP, true }, { ID_L_UNDO, L"元に戻す", 72, btn, false },
        { ID_L_SNAP, L"グリッド吸着", 92, chk | WS_GROUP, true },
        { ID_L_ZOOMOUT, L"－", 32, btn, true }, { ID_L_ZOOMIN, L"＋", 32, btn, false }, { ID_L_FIT, L"全体表示", 72, btn, false },
        { ID_L_FLOORADD, L"フロア追加", 80, btn, true }, { ID_L_FLOORMENU, L"フロア ▼", 72, btn, false },
    };
    for (auto& d : defs) {
        HWND b = CreateWindowExW(0, L"BUTTON", d.text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | d.style,
                                 0, 0, 10, 10, hw, (HMENU)(INT_PTR)d.id, g_hInst, nullptr);
        SendMessageW(b, WM_SETFONT, (WPARAM)g_font, TRUE);
        g_lButtons.push_back(b);
        g_ltbItems.push_back(TbItem{ b, d.width, d.group });
    }
    // フロアの切り替えタブ (ツールバーの下)
    g_tab = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | TCS_FOCUSNEVER,
                            0, 0, 10, 10, hw, (HMENU)(INT_PTR)ID_L_TAB, g_hInst, nullptr);
    SendMessageW(g_tab, WM_SETFONT, (WPARAM)g_font, TRUE);
    g_lStatus = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                                0, 0, 0, 0, hw, (HMENU)(INT_PTR)ID_L_STATUS, g_hInst, nullptr);
    SendMessageW(g_lStatus, WM_SETFONT, (WPARAM)g_font, TRUE);
    RECT rc;
    GetClientRect(hw, &rc);
    g_ltbH = WrapToolbar(g_ltbItems, rc.right);
}

// ================================================================ フロア
void UpdateTitle()
{
    if (!g_lw) return;
    std::wstring t = L"レイアウトビュー - " + g_floors[g_cur].name + L" - HamuRemote";
    SetWindowTextW(g_lw, t.c_str());
}

void RebuildTabs()
{
    if (!g_tab) return;
    TabCtrl_DeleteAllItems(g_tab);
    for (size_t i = 0; i < g_floors.size(); ++i) {
        TCITEMW it{};
        it.mask = TCIF_TEXT;
        std::wstring t = L"  " + g_floors[i].name + L"  ";
        it.pszText = &t[0];
        TabCtrl_InsertItem(g_tab, (int)i, &it);
    }
    TabCtrl_SetCurSel(g_tab, g_cur);
    UpdateTitle();
}

void SwitchFloor(int f)
{
    if (f < 0 || f >= (int)g_floors.size() || f == g_cur) { if (g_tab) TabCtrl_SetCurSel(g_tab, g_cur); return; }
    if (GetCapture() == g_lw) ReleaseCapture();
    g_drag = DM_NONE;
    StoreViewToFloor();
    bool fresh = !g_floors[f].viewSaved;
    LoadFloorToView(f);
    g_infoId = 0;
    if (g_tab) TabCtrl_SetCurSel(g_tab, g_cur);
    UpdateTitle();
    if (fresh && !g_objs.empty()) FitAll();
    UpdateClientRequests();
    SaveLayout();
    SetStatus(L"フロア「" + g_floors[g_cur].name + L"」 (" + std::to_wstring(g_cur + 1) + L" / " + std::to_wstring(g_floors.size()) + L")");
    Invalidate();
}

std::wstring g_nameBuf;
const wchar_t* g_nameTitle = L"フロア名";
INT_PTR CALLBACK NameDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG:
        SetWindowTextW(dlg, g_nameTitle);
        SetDlgItemTextW(dlg, IDC_L_FLOORNAME, g_nameBuf.c_str());
        SendDlgItemMessageW(dlg, IDC_L_FLOORNAME, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(dlg, IDC_L_FLOORNAME));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            std::wstring t = Trim(GetDlgText(dlg, IDC_L_FLOORNAME));
            if (t.empty()) { MessageBoxW(dlg, L"フロア名を入力してください。", kAppTitle, MB_OK | MB_ICONWARNING); return TRUE; }
            g_nameBuf = t;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

bool AskFloorName(const wchar_t* title, std::wstring& name)
{
    g_nameBuf = name;
    g_nameTitle = title;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_LAYOUT_NAME), g_lw, NameDlgProc) != IDOK) return false;
    name = g_nameBuf;
    return true;
}

void AddFloor()
{
    std::wstring name = std::to_wstring(g_floors.size() + 1) + L"F";
    if (!AskFloorName(L"フロアの追加", name)) return;
    StoreViewToFloor();
    Floor fl;
    fl.name = name;
    g_floors.push_back(fl);
    g_cur = -1; // SwitchFloor で書き戻さないように
    LoadFloorToView((int)g_floors.size() - 1);
    g_infoId = 0;
    RebuildTabs();
    UpdateClientRequests();
    SaveLayout();
    SetEditMode(true); // 新しいフロアは描くところから
    SetStatus(L"フロア「" + name + L"」を追加しました。部屋の形を描いて、クライアントを配置してください。");
}

void RenameFloor()
{
    std::wstring name = g_floors[g_cur].name;
    if (!AskFloorName(L"フロア名の変更", name)) return;
    g_floors[g_cur].name = name;
    RebuildTabs();
    SaveLayout();
}

void MoveFloor(int dir)
{
    int to = g_cur + dir;
    if (to < 0 || to >= (int)g_floors.size()) return;
    StoreViewToFloor();
    std::swap(g_floors[g_cur], g_floors[to]);
    g_cur = to;
    RebuildTabs();
    SaveLayout();
}

void DeleteFloor()
{
    if (g_floors.size() <= 1) {
        MessageBoxW(g_lw, L"フロアが1つしかないため削除できません。", kAppTitle, MB_OK | MB_ICONINFORMATION);
        return;
    }
    std::wstring msg = L"フロア「" + g_floors[g_cur].name + L"」を削除しますか？\n配置した " + std::to_wstring(g_objs.size()) +
                       L" 個の図形・端末も削除されます (元に戻せません)。";
    if (MessageBoxW(g_lw, msg.c_str(), kAppTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    int del = g_cur;
    g_floors.erase(g_floors.begin() + del);
    LoadFloorToView(std::min(del, (int)g_floors.size() - 1));
    g_infoId = 0;
    RebuildTabs();
    Commit();
    Invalidate();
}

void ShowFloorMenu(POINT screenPt)
{
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_FL_ADD, L"フロアを追加...");
    AppendMenuW(m, MF_STRING, IDM_FL_RENAME, L"このフロアの名前を変更...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_cur > 0 ? 0 : MF_GRAYED), IDM_FL_LEFT, L"左へ移動");
    AppendMenuW(m, MF_STRING | (g_cur + 1 < (int)g_floors.size() ? 0 : MF_GRAYED), IDM_FL_RIGHT, L"右へ移動");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_floors.size() > 1 ? 0 : MF_GRAYED), IDM_FL_DELETE, L"このフロアを削除...");
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, g_lw, nullptr);
    DestroyMenu(m);
    switch (cmd) {
    case IDM_FL_ADD: AddFloor(); break;
    case IDM_FL_RENAME: RenameFloor(); break;
    case IDM_FL_LEFT: MoveFloor(-1); break;
    case IDM_FL_RIGHT: MoveFloor(1); break;
    case IDM_FL_DELETE: DeleteFloor(); break;
    }
}

void LayoutStatusParts()
{
    RECT rc;
    GetClientRect(g_lw, &rc);
    int parts[2] = { std::max(0, (int)rc.right - S(220)), -1 };
    SendMessageW(g_lStatus, SB_SETPARTS, 2, (LPARAM)parts);
}

LRESULT CALLBACK LayoutProc(HWND hw, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE:
        g_lw = hw;
        CreateLayoutToolbar(hw);
        RebuildTabs();
        CheckDlgButton(hw, ID_L_SNAP, g_snap ? BST_CHECKED : BST_UNCHECKED);
        // 配置済みのものがあれば閲覧モード、なければ編集モードで開く
        SetEditMode(g_objs.empty());
        return 0;
    case WM_SIZE:
        SendMessageW(g_lStatus, WM_SIZE, 0, 0);
        if (w != SIZE_MINIMIZED) {
            g_ltbH = WrapToolbar(g_ltbItems, LOWORD(l)); // 幅が足りなければ折り返す
            if (g_tab) MoveWindow(g_tab, 0, g_ltbH, LOWORD(l), TabHeight(), TRUE);
        }
        LayoutStatusParts();
        UpdateClientRequests();
        Invalidate();
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)l)->ptMinTrackSize = POINT{ S(480), S(360) };
        return 0;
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
        RECT tb{ 0, 0, W, g_ltbH };
        FillRect(mem, &tb, GetSysColorBrush(COLOR_BTNFACE));
        PaintCanvas(mem);
        if (!g_editMode) PaintInfoPanel(mem);
        BitBlt(hdc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
               mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(mb);
        DeleteDC(mem);
        EndPaint(hw, &ps);
        return 0;
    }
    case WM_TIMER:
        if (w == TIMER_REDRAW) {
            KillTimer(hw, TIMER_REDRAW);
            g_redrawPending = false;
            Invalidate();
        }
        return 0;
    case WM_L_DEVUPDATE:
        Invalidate();
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(hw);
        int sx = GET_X_LPARAM(l), sy = GET_Y_LPARAM(l);
        POINT pt{ sx, sy };
        RECT cr = CanvasRect();
        if (!PtInRect(&cr, pt)) return 0;
        SetCapture(hw);
        if (g_editMode) {
            EditMouseDown(sx, sy, (w & MK_SHIFT) != 0);
        } else {
            LObj* hit = HitTopmost(ToWX(sx), ToWY(sy), true);
            g_infoId = hit ? hit->id : 0;
            UpdateClientRequests();
            if (!hit) { // 空き地をドラッグでスクロール
                g_drag = DM_PAN;
                g_dragPt0 = pt;
                g_panOx = g_ox;
                g_panOy = g_oy;
            }
            Invalidate();
        }
        return 0;
    }
    case WM_MBUTTONDOWN: case WM_RBUTTONDOWN: {
        SetFocus(hw);
        SetCapture(hw);
        g_drag = DM_PAN;
        g_dragPt0 = POINT{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        g_panOx = g_ox;
        g_panOy = g_oy;
        return 0;
    }
    case WM_MOUSEMOVE: {
        int sx = GET_X_LPARAM(l), sy = GET_Y_LPARAM(l);
        if (g_drag == DM_PAN) {
            g_ox = g_panOx - (sx - g_dragPt0.x) / g_zoom;
            g_oy = g_panOy - (sy - g_dragPt0.y) / g_zoom;
            Invalidate();
        } else if (g_editMode) {
            EditMouseMove(sx, sy);
        }
        return 0;
    }
    case WM_LBUTTONUP: case WM_MBUTTONUP: case WM_RBUTTONUP:
        if (g_drag == DM_PAN) {
            g_drag = DM_NONE;
            UpdateClientRequests();
            SaveLayout(); // 表示位置も保存
        } else if (g_editMode && m == WM_LBUTTONUP) {
            EditMouseUp();
        }
        if (GetCapture() == hw) ReleaseCapture();
        return 0;
    case WM_LBUTTONDBLCLK: {
        int sx = GET_X_LPARAM(l), sy = GET_Y_LPARAM(l);
        POINT pt{ sx, sy };
        RECT cr = CanvasRect();
        if (!PtInRect(&cr, pt)) return 0;
        g_drag = DM_NONE;
        if (g_editMode) {
            if (g_tool == T_SELECT) EditObjectProps(HitTopmost(ToWX(sx), ToWY(sy)));
        } else {
            LObj* hit = HitTopmost(ToWX(sx), ToWY(sy), true);
            if (!hit) return 0;
            if (hit->type == OT_CLIENT) {
                Client* c = ResolveClient(*hit);
                if (c && c->status == CS_ONLINE) OpenRemote(c);
                else MessageBoxW(hw, L"このクライアントには接続できていないため、リモート操作できません。", kAppTitle, MB_OK | MB_ICONINFORMATION);
            } else if (hit->type == OT_DEVICE) {
                OpenDeviceUrl(hit);
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        ScreenToClient(hw, &pt);
        Zoom(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1.2 : 1 / 1.2, pt.x, pt.y);
        return 0;
    }
    case WM_KEYDOWN:
        if (!g_editMode) break;
        switch (w) {
        case VK_DELETE: DeleteSelected(); return 0;
        case VK_ESCAPE:
            if (g_drag != DM_NONE) { g_drag = DM_NONE; if (GetCapture() == hw) ReleaseCapture(); }
            for (auto& o : g_objs) o.sel = false;
            SetTool(T_SELECT);
            Invalidate();
            return 0;
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: {
            double step = (GetKeyState(VK_SHIFT) < 0 || !g_snap) ? 1 : GRID;
            NudgeSelected(w == VK_LEFT ? -step : w == VK_RIGHT ? step : 0, w == VK_UP ? -step : w == VK_DOWN ? step : 0);
            return 0;
        }
        case 'A':
            if (GetKeyState(VK_CONTROL) < 0) { for (auto& o : g_objs) o.sel = true; Invalidate(); return 0; }
            break;
        case 'Z':
            if (GetKeyState(VK_CONTROL) < 0) { Undo(); return 0; }
            break;
        }
        break;
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)l;
        if (nh->idFrom != ID_L_TAB) break;
        if (nh->code == TCN_SELCHANGE) {
            SwitchFloor(TabCtrl_GetCurSel(g_tab));
            SetFocus(hw);
        } else if (nh->code == NM_RCLICK) {
            // 右クリックしたタブに切り替えてからメニュー
            POINT pt;
            GetCursorPos(&pt);
            TCHITTESTINFO hti{};
            hti.pt = pt;
            ScreenToClient(g_tab, &hti.pt);
            int i = TabCtrl_HitTest(g_tab, &hti);
            if (i >= 0) SwitchFloor(i);
            ShowFloorMenu(pt);
            return TRUE;
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(w);
        switch (id) {
        case ID_L_FLOORADD: AddFloor(); break;
        case ID_L_FLOORMENU: {
            RECT br;
            GetWindowRect(GetDlgItem(hw, ID_L_FLOORMENU), &br);
            ShowFloorMenu(POINT{ br.left, br.bottom });
            break;
        }
        case ID_L_EDIT: SetEditMode(IsDlgButtonChecked(hw, ID_L_EDIT) == BST_CHECKED); break;
        case ID_L_SELECT: case ID_L_LINE: case ID_L_RECT: case ID_L_ELLIPSE: case ID_L_TEXT: case ID_L_CLIENT: case ID_L_DEVICE:
            SetTool(id - ID_L_SELECT);
            break;
        case ID_L_DELETE: DeleteSelected(); break;
        case ID_L_UNDO: Undo(); break;
        case ID_L_SNAP: g_snap = IsDlgButtonChecked(hw, ID_L_SNAP) == BST_CHECKED; SaveLayout(); break;
        case ID_L_ZOOMIN: case ID_L_ZOOMOUT: {
            RECT cr = CanvasRect();
            Zoom(id == ID_L_ZOOMIN ? 1.25 : 0.8, (cr.left + cr.right) / 2, (cr.top + cr.bottom) / 2);
            SaveLayout();
            break;
        }
        case ID_L_FIT: FitAll(); SaveLayout(); break;
        default: return DefWindowProcW(hw, m, w, l);
        }
        SetFocus(hw);
        return 0;
    }
    case WM_ACTIVATE:
    case WM_SHOWWINDOW:
        UpdateClientRequests();
        break;
    case WM_CLOSE:
        DestroyWindow(hw);
        return 0;
    case WM_DESTROY:
        SaveLayout();
        g_cfg.layoutPlacement = GetPlacementText(hw); // 次回も同じ位置・大きさで開く
        SaveConfig();
        g_lw = nullptr;
        g_lStatus = nullptr;
        g_tab = nullptr;
        OnLayoutWindowState(false); // × ボタンで閉じた場合もメインのボタン表示を戻す
        g_lButtons.clear();
        g_ltbItems.clear();
        UpdateClientRequests(); // 画面要求を止める
        ++g_monGen;
        if (g_monWake) SetEvent(g_monWake);
        if (g_monThread.joinable()) g_monThread.detach(); // 監視中の通信を待たずに閉じる
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

} // namespace

// ================================================================ 公開関数
HWND LayoutWindow() { return g_lw; }

void OpenLayoutView()
{
    if (g_lw) {
        ShowWindow(g_lw, SW_RESTORE);
        SetForegroundWindow(g_lw);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = LayoutProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.lpszClassName = kLayoutClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    g_layoutPath = net::ExeDir() + L"\\ControllerLayout.txt";
    g_undo.clear();
    LoadLayout();

    // 外部機器の監視スレッド (前回のスレッドが残っていても新しい停止フラグで動かす)
    int gen = ++g_monGen;
    if (!g_monWake) g_monWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        std::lock_guard<std::mutex> lk(g_devMtx);
        g_devTargets.clear();
        g_devState.clear();
    }
    SyncDeviceTargets();
    g_monThread = std::thread(MonitorThread, gen);

    // 初回の大きさは画面の 4/5 (ただし 1280×800 相当まで)。2回目以降は前回の位置・大きさ
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int w = std::min((int)(wa.right - wa.left) * 4 / 5, S(1280)), h = std::min((int)(wa.bottom - wa.top) * 4 / 5, S(800));
    HWND hw = CreateWindowExW(0, kLayoutClass, L"レイアウトビュー - HamuRemote", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                              nullptr, nullptr, g_hInst, nullptr);
    if (!hw) return;
    int show = SW_SHOW;
    if (!ApplyPlacementText(hw, g_cfg.layoutPlacement, show)) show = SW_SHOW;
    ShowWindow(hw, show);
    OnLayoutWindowState(true);
    if (!g_objs.empty() && !g_floors[g_cur].viewSaved) FitAll();
}

void CloseLayoutView()
{
    if (g_lw) DestroyWindow(g_lw);
}

void LayoutOnClientUpdated(Client*)
{
    if (!g_lw || g_redrawPending) return;
    g_redrawPending = true;
    SetTimer(g_lw, TIMER_REDRAW, 200, nullptr); // まとめて再描画
}

void LayoutOnClientsChanged()
{
    if (!g_lw) return;
    UpdateClientRequests();
    Invalidate();
}

bool LayoutDropClients(const std::vector<Client*>& list, POINT screenPt)
{
    if (!g_lw || list.empty()) return false;
    POINT pt = screenPt;
    ScreenToClient(g_lw, &pt);
    RECT cr = CanvasRect();
    if (!PtInRect(&cr, pt)) { pt.x = (cr.left + cr.right) / 2; pt.y = (cr.top + cr.bottom) / 2; }
    if (!g_editMode) SetEditMode(true);
    SetTool(T_SELECT);
    int skipped = 0;
    int n = PlaceClients(list, ToWX(pt.x), ToWY(pt.y), &skipped);
    std::wstring msg = std::to_wstring(n) + L" 台を配置しました";
    if (skipped) msg += L" (配置済みの " + std::to_wstring(skipped) + L" 台は追加していません)";
    if (!g_otherFloorNames.empty()) msg += L"  他のフロアに配置済み: " + g_otherFloorNames;
    SetStatus(msg);
    SetForegroundWindow(g_lw);
    Invalidate();
    return true;
}

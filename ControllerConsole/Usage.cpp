// Usage.cpp - 利用時間の記録と集計画面
//
//   クライアントはメモリ上で「起動以降の累計」を数えていて、接続のたびに丸ごと送ってくる。
//   コントローラは (端末, boot ID, 日付, ユーザー) をキーに「最新の値で上書き」するので、
//   何度受け取っても二重には数えない。記録はコントローラと同じフォルダの ControllerUsage.txt に保存する。

#include "Shared.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <cwctype>
#include <map>
#include <set>
#include <algorithm>
#include <limits>

#ifdef _MSC_VER
#pragma comment(lib, "comdlg32.lib")
#endif

namespace {

struct URec {
    std::wstring host, mac, boot, user;
    uint32_t date = 0; // YYYYMMDD
    uint64_t active = 0, idle = 0, locked = 0; // 秒
    int64_t first = 0, last = 0;               // UNIX 秒
};

std::map<std::wstring, URec> g_recs;
bool g_dirty = false;
ULONGLONG g_lastSave = 0;
ULONGLONG g_lastReceived = 0;
std::wstring g_path;
HWND g_udlg = nullptr;
int g_sortCol = 0;
bool g_sortAsc = true;
int g_lastGroup = -1;

struct Row {
    std::vector<std::wstring> cells;
    std::vector<double> keys; // 数値で並べ替える列の値 (文字列で並べる列は NaN)
};
std::vector<Row> g_rows;
std::vector<std::wstring> g_cols;

std::wstring Lower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring Key(const URec& r)
{
    return Lower(r.host) + L"|" + r.boot + L"|" + std::to_wstring(r.date) + L"|" + Lower(r.user);
}

std::wstring Clean(std::wstring s)
{
    for (auto& c : s)
        if (c == L'\t' || c == L'\n' || c == L'\r') c = L' ';
    return s;
}

// ================================================================ 保存 / 読み込み
void Save()
{
    std::wstring t = L"HamuRemoteUsage\t1\n";
    for (auto& kv : g_recs) {
        const URec& r = kv.second;
        t += Clean(r.host) + L"\t" + Clean(r.mac) + L"\t" + Clean(r.boot) + L"\t" + std::to_wstring(r.date) + L"\t" +
             Clean(r.user) + L"\t" + std::to_wstring(r.active) + L"\t" + std::to_wstring(r.idle) + L"\t" +
             std::to_wstring(r.locked) + L"\t" + std::to_wstring(r.first) + L"\t" + std::to_wstring(r.last) + L"\n";
    }
    std::string u = net::ToUtf8(t);
    std::wstring tmp = g_path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    WriteFile(h, u.data(), (DWORD)u.size(), &wr, nullptr);
    CloseHandle(h);
    MoveFileExW(tmp.c_str(), g_path.c_str(), MOVEFILE_REPLACE_EXISTING);
    g_dirty = false;
    g_lastSave = GetTickCount64();
}

// ================================================================ 日付・書式
uint32_t Today()
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    return st.wYear * 10000u + st.wMonth * 100u + st.wDay;
}

uint32_t DateAdd(uint32_t d, int days)
{
    SYSTEMTIME st{};
    st.wYear = (WORD)(d / 10000);
    st.wMonth = (WORD)((d / 100) % 100);
    st.wDay = (WORD)(d % 100);
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return d;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart += (ULONGLONG)((LONGLONG)days * 864000000000LL);
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    FileTimeToSystemTime(&ft, &st);
    return st.wYear * 10000u + st.wMonth * 100u + st.wDay;
}

std::wstring FmtDate(uint32_t d)
{
    wchar_t b[32];
    swprintf_s(b, L"%04u/%02u/%02u", d / 10000, (d / 100) % 100, d % 100);
    return b;
}

std::wstring FmtDur(uint64_t sec)
{
    wchar_t b[32];
    swprintf_s(b, L"%llu:%02llu", (unsigned long long)(sec / 3600), (unsigned long long)((sec / 60) % 60));
    return b;
}

std::wstring FmtTime(int64_t unix, bool withDate)
{
    if (unix <= 0) return L"-";
    ULARGE_INTEGER u;
    u.QuadPart = (ULONGLONG)unix * 10000000ULL + 116444736000000000ULL;
    FILETIME ft{ u.LowPart, u.HighPart }, lft;
    SYSTEMTIME st;
    FileTimeToLocalFileTime(&ft, &lft);
    FileTimeToSystemTime(&lft, &st);
    wchar_t b[48];
    if (withDate) swprintf_s(b, L"%04u/%02u/%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    else swprintf_s(b, L"%02u:%02u", st.wHour, st.wMinute);
    return b;
}

// 記録の端末名 → コントローラの一覧の表示名
std::wstring DisplayName(const URec& r)
{
    std::wstring m = NormMac(r.mac);
    for (auto& c : g_clients) {
        if (_wcsicmp(c->e.host.c_str(), r.host.c_str()) == 0) return c->e.name;
        if (!m.empty() && NormMac(c->e.mac) == m) return c->e.name;
        std::lock_guard<std::mutex> lk(c->mtx);
        if (!c->infoHost.empty() && _wcsicmp(c->infoHost.c_str(), r.host.c_str()) == 0) return c->e.name;
    }
    return r.host;
}

// ================================================================ 集計
void PeriodRange(int period, uint32_t& from, uint32_t& to)
{
    uint32_t t = Today();
    switch (period) {
    case 0: from = to = t; break;                                   // 今日
    case 1: from = to = DateAdd(t, -1); break;                      // 昨日
    case 2: from = DateAdd(t, -6); to = t; break;                   // 直近7日間
    case 3: from = (t / 100) * 100 + 1; to = t; break;              // 今月
    case 4: {                                                       // 先月
        uint32_t prev = DateAdd((t / 100) * 100 + 1, -1);
        from = (prev / 100) * 100 + 1;
        to = prev;
        break;
    }
    default: from = 0; to = 99999999; break;                        // 全期間
    }
}

struct Agg {
    std::vector<std::wstring> label;
    uint64_t active = 0, idle = 0, locked = 0;
    std::set<uint32_t> days;
    int64_t first = 0, last = 0;
};

void BuildRows(int period, int group, std::wstring& summary)
{
    uint32_t from, to;
    PeriodRange(period, from, to);
    std::map<std::wstring, Agg> agg;
    uint64_t totalActive = 0, totalIdle = 0, totalLocked = 0;
    std::set<std::wstring> hosts, users;
    for (auto& kv : g_recs) {
        const URec& r = kv.second;
        if (r.date < from || r.date > to) continue;
        std::wstring name = DisplayName(r);
        std::vector<std::wstring> label;
        switch (group) {
        case 0: label = { name }; break;
        case 1: label = { r.user }; break;
        case 2: label = { name, r.user }; break;
        default: label = { FmtDate(r.date), name, r.user }; break;
        }
        std::wstring k;
        for (auto& x : label) k += Lower(x) + L"\x1f";
        Agg& a = agg[k];
        a.label = label;
        a.active += r.active;
        a.idle += r.idle;
        a.locked += r.locked;
        a.days.insert(r.date);
        if (r.first && (!a.first || r.first < a.first)) a.first = r.first;
        a.last = std::max(a.last, r.last);
        totalActive += r.active;
        totalIdle += r.idle;
        totalLocked += r.locked;
        hosts.insert(Lower(name));
        users.insert(Lower(r.user));
    }

    const double NaN = std::numeric_limits<double>::quiet_NaN();
    g_rows.clear();
    if (group <= 2) {
        g_cols.clear();
        if (group == 0 || group == 2) g_cols.push_back(L"端末");
        if (group == 1 || group == 2) g_cols.push_back(L"ユーザー");
        for (const wchar_t* c : { L"操作あり", L"無操作", L"ロック中", L"ログオン合計", L"利用日数", L"最終利用" }) g_cols.push_back(c);
        for (auto& kv : agg) {
            const Agg& a = kv.second;
            Row r;
            r.cells = a.label;
            r.keys.assign(a.label.size(), NaN);
            uint64_t total = a.active + a.idle + a.locked;
            r.cells.push_back(FmtDur(a.active));  r.keys.push_back((double)a.active);
            r.cells.push_back(FmtDur(a.idle));    r.keys.push_back((double)a.idle);
            r.cells.push_back(FmtDur(a.locked));  r.keys.push_back((double)a.locked);
            r.cells.push_back(FmtDur(total));     r.keys.push_back((double)total);
            r.cells.push_back(std::to_wstring(a.days.size())); r.keys.push_back((double)a.days.size());
            r.cells.push_back(FmtTime(a.last, true)); r.keys.push_back((double)a.last);
            g_rows.push_back(r);
        }
    } else {
        g_cols = { L"日付", L"端末", L"ユーザー", L"操作あり", L"無操作", L"ロック中", L"最初", L"最後" };
        for (auto& kv : agg) {
            const Agg& a = kv.second;
            Row r;
            r.cells = a.label;
            r.keys.assign(a.label.size(), NaN);
            r.cells.push_back(FmtDur(a.active)); r.keys.push_back((double)a.active);
            r.cells.push_back(FmtDur(a.idle));   r.keys.push_back((double)a.idle);
            r.cells.push_back(FmtDur(a.locked)); r.keys.push_back((double)a.locked);
            r.cells.push_back(FmtTime(a.first, false)); r.keys.push_back((double)a.first);
            r.cells.push_back(FmtTime(a.last, false));  r.keys.push_back((double)a.last);
            g_rows.push_back(r);
        }
    }

    wchar_t b[512];
    swprintf_s(b, L"期間: %s ～ %s    合計  操作あり %s / 無操作 %s / ロック中 %s    端末 %d台 / ユーザー %d人\n"
                  L"※「無操作」はキーボード・マウスの入力が一定時間(既定5分)ない状態。クライアントはメモリ上で数えているため、"
                  L"コントローラへ送る前にクライアントPCを再起動した分は記録されません。",
               from == 0 ? L"最初" : FmtDate(from).c_str(), to == 99999999 ? L"現在" : FmtDate(to).c_str(),
               FmtDur(totalActive).c_str(), FmtDur(totalIdle).c_str(), FmtDur(totalLocked).c_str(),
               (int)hosts.size(), (int)users.size());
    summary = b;
}

void SortRows()
{
    int col = g_sortCol;
    bool asc = g_sortAsc;
    std::stable_sort(g_rows.begin(), g_rows.end(), [col, asc](const Row& a, const Row& b) {
        if (col >= (int)a.cells.size() || col >= (int)b.cells.size()) return false;
        bool less, greater;
        double ka = a.keys[col], kb = b.keys[col];
        if (ka == ka && kb == kb) { less = ka < kb; greater = kb < ka; }
        else { less = NaturalLess(a.cells[col], b.cells[col]); greater = NaturalLess(b.cells[col], a.cells[col]); }
        return asc ? less : greater;
    });
}

void FillList(HWND dlg)
{
    HWND lv = GetDlgItem(dlg, IDC_U_LIST);
    SendMessageW(lv, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(lv);
    while (ListView_DeleteColumn(lv, 0)) {}
    for (size_t i = 0; i < g_cols.size(); ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        bool text = g_rows.empty() ? (i < 3) : !(g_rows[0].keys[i] == g_rows[0].keys[i]);
        c.fmt = text ? LVCFMT_LEFT : LVCFMT_RIGHT;
        c.cx = S(text ? 150 : 90);
        if (g_cols[i] == L"最終利用") c.cx = S(130);
        std::wstring t = g_cols[i];
        if ((int)i == g_sortCol) t += g_sortAsc ? L" ▲" : L" ▼";
        c.pszText = &t[0];
        ListView_InsertColumn(lv, (int)i, &c);
    }
    for (size_t r = 0; r < g_rows.size(); ++r) {
        LVITEMW it{};
        it.mask = LVIF_TEXT;
        it.iItem = (int)r;
        it.pszText = &g_rows[r].cells[0][0];
        ListView_InsertItem(lv, &it);
        for (size_t c = 1; c < g_rows[r].cells.size(); ++c)
            ListView_SetItemText(lv, (int)r, (int)c, &g_rows[r].cells[c][0]);
    }
    SendMessageW(lv, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(lv, nullptr, TRUE);
}

void Refresh(HWND dlg)
{
    int period = (int)SendDlgItemMessageW(dlg, IDC_U_PERIOD, CB_GETCURSEL, 0, 0);
    int group = (int)SendDlgItemMessageW(dlg, IDC_U_GROUP, CB_GETCURSEL, 0, 0);
    if (group != g_lastGroup) { // 集計方法を変えたら並べ替えを既定に戻す
        g_lastGroup = group;
        g_sortCol = 0;
        g_sortAsc = group != 3; // 日別明細は新しい日付を上に
    }
    std::wstring summary;
    BuildRows(period, group, summary);
    if (g_sortCol >= (int)g_cols.size()) g_sortCol = 0;
    SortRows();
    FillList(dlg);
    SetDlgItemTextW(dlg, IDC_U_SUMMARY, summary.c_str());
}

std::wstring CsvField(const std::wstring& s)
{
    if (s.find_first_of(L",\"\n") == std::wstring::npos) return s;
    std::wstring r = L"\"";
    for (wchar_t c : s) { if (c == L'"') r += L"\"\""; else r += c; }
    return r + L"\"";
}

void SaveCsv(HWND dlg)
{
    wchar_t file[MAX_PATH];
    swprintf_s(file, L"利用時間_%u.csv", Today());
    OPENFILENAMEW of{};
    of.lStructSize = sizeof(of);
    of.hwndOwner = dlg;
    of.lpstrFilter = L"CSV ファイル (*.csv)\0*.csv\0すべてのファイル\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = L"csv";
    of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&of)) return;
    std::wstring t;
    for (size_t i = 0; i < g_cols.size(); ++i) t += (i ? L"," : L"") + CsvField(g_cols[i]);
    t += L"\r\n";
    for (auto& r : g_rows) {
        for (size_t i = 0; i < r.cells.size(); ++i) t += (i ? L"," : L"") + CsvField(r.cells[i]);
        t += L"\r\n";
    }
    std::string u = "\xEF\xBB\xBF" + net::ToUtf8(t); // Excel で文字化けしないよう BOM 付き UTF-8
    HANDLE h = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        MessageBoxW(dlg, L"ファイルを保存できませんでした。", kAppTitle, MB_OK | MB_ICONERROR);
        return;
    }
    DWORD wr = 0;
    WriteFile(h, u.data(), (DWORD)u.size(), &wr, nullptr);
    CloseHandle(h);
}

// ================================================================ ダイアログ
RECT g_initList{}, g_initSummary{}, g_initClose{}, g_initClient{};

RECT ChildRect(HWND dlg, int id)
{
    RECT r;
    GetWindowRect(GetDlgItem(dlg, id), &r);
    MapWindowPoints(nullptr, dlg, (POINT*)&r, 2);
    return r;
}

INT_PTR CALLBACK UsageDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        for (const wchar_t* t : { L"今日", L"昨日", L"直近7日間", L"今月", L"先月", L"全期間" })
            SendDlgItemMessageW(dlg, IDC_U_PERIOD, CB_ADDSTRING, 0, (LPARAM)t);
        for (const wchar_t* t : { L"端末ごと", L"ユーザーごと", L"端末×ユーザー", L"日別の明細" })
            SendDlgItemMessageW(dlg, IDC_U_GROUP, CB_ADDSTRING, 0, (LPARAM)t);
        SendDlgItemMessageW(dlg, IDC_U_PERIOD, CB_SETCURSEL, 0, 0);
        SendDlgItemMessageW(dlg, IDC_U_GROUP, CB_SETCURSEL, 0, 0);
        ListView_SetExtendedListViewStyle(GetDlgItem(dlg, IDC_U_LIST),
                                          LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
        GetClientRect(dlg, &g_initClient);
        g_initList = ChildRect(dlg, IDC_U_LIST);
        g_initSummary = ChildRect(dlg, IDC_U_SUMMARY);
        g_initClose = ChildRect(dlg, IDCANCEL);
        g_lastGroup = -1;
        Refresh(dlg);
        SetTimer(dlg, 1, 30000, nullptr); // 開いている間は 30 秒ごとに自動更新
        return TRUE;
    }
    case WM_SIZE: {
        if (!g_initClient.right) break;
        int dw = LOWORD(l) - g_initClient.right, dh = HIWORD(l) - g_initClient.bottom;
        MoveWindow(GetDlgItem(dlg, IDC_U_LIST), g_initList.left, g_initList.top,
                   std::max(50, (int)(g_initList.right - g_initList.left) + dw), std::max(50, (int)(g_initList.bottom - g_initList.top) + dh), TRUE);
        MoveWindow(GetDlgItem(dlg, IDC_U_SUMMARY), g_initSummary.left, g_initSummary.top + dh,
                   std::max(50, (int)(g_initSummary.right - g_initSummary.left) + dw), g_initSummary.bottom - g_initSummary.top, TRUE);
        MoveWindow(GetDlgItem(dlg, IDCANCEL), g_initClose.left + dw, g_initClose.top + dh,
                   g_initClose.right - g_initClose.left, g_initClose.bottom - g_initClose.top, TRUE);
        InvalidateRect(dlg, nullptr, TRUE);
        return TRUE;
    }
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)l)->ptMinTrackSize = POINT{ S(640), S(360) };
        return TRUE;
    case WM_TIMER:
        Refresh(dlg);
        return TRUE;
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)l;
        if (nh->idFrom == IDC_U_LIST && nh->code == LVN_COLUMNCLICK) {
            int col = ((NMLISTVIEW*)l)->iSubItem;
            if (col == g_sortCol) g_sortAsc = !g_sortAsc;
            else { g_sortCol = col; g_sortAsc = (col < 3 && !(g_rows.size() && g_rows[0].keys[col] == g_rows[0].keys[col])); }
            SortRows();
            FillList(dlg);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_U_PERIOD: case IDC_U_GROUP:
            if (HIWORD(w) == CBN_SELCHANGE) Refresh(dlg);
            return TRUE;
        case IDC_U_REFRESH:
            Refresh(dlg);
            return TRUE;
        case IDC_U_CSV:
            SaveCsv(dlg);
            return TRUE;
        case IDC_U_CLEAR:
            if (MessageBoxW(dlg, L"保存されている利用時間の記録をすべて消去しますか？\n\n"
                                 L"※接続中のクライアントからは、クライアントPCが起動してからの分が1分以内に再び送られてきます。",
                            kAppTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
                g_recs.clear();
                Save();
                Refresh(dlg);
            }
            return TRUE;
        case IDCANCEL:
            DestroyWindow(dlg);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        KillTimer(dlg, 1);
        g_udlg = nullptr;
        return TRUE;
    }
    return FALSE;
}

} // namespace

// ================================================================ 公開関数
void UsageLoad()
{
    g_path = net::ExeDir() + L"\\ControllerUsage.txt";
    g_recs.clear();
    HANDLE h = CreateFileW(g_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    std::string buf((size_t)sz.QuadPart, '\0');
    DWORD rd = 0;
    if (!buf.empty()) ReadFile(h, &buf[0], (DWORD)buf.size(), &rd, nullptr);
    CloseHandle(h);
    buf.resize(rd);
    for (auto& line : Split(net::FromUtf8(buf), L"\n")) {
        auto f = Split(line, L"\t");
        if (f.size() < 10) continue;
        URec r;
        r.host = f[0]; r.mac = f[1]; r.boot = f[2];
        r.date = (uint32_t)_wtoi(f[3].c_str());
        r.user = f[4];
        r.active = _wcstoui64(f[5].c_str(), nullptr, 10);
        r.idle = _wcstoui64(f[6].c_str(), nullptr, 10);
        r.locked = _wcstoui64(f[7].c_str(), nullptr, 10);
        r.first = _wcstoi64(f[8].c_str(), nullptr, 10);
        r.last = _wcstoi64(f[9].c_str(), nullptr, 10);
        if (r.host.empty() || !r.date) continue;
        g_recs[Key(r)] = r;
    }
}

void UsageMerge(const UsagePacket& p)
{
    std::wstring boot;
    std::vector<URec> recs;
    for (auto& line : Split(net::FromUtf8(p.text), L"\n")) {
        if (line.rfind(L"boot=", 0) == 0) { boot = line.substr(5); continue; }
        auto f = Split(line, L"\t");
        if (f.size() < 8 || f[0] != L"u") continue;
        URec r;
        r.host = p.host;
        r.mac = p.mac;
        r.date = (uint32_t)_wtoi(f[1].c_str());
        r.user = f[2];
        r.active = _wcstoui64(f[3].c_str(), nullptr, 10);
        r.idle = _wcstoui64(f[4].c_str(), nullptr, 10);
        r.locked = _wcstoui64(f[5].c_str(), nullptr, 10);
        r.first = _wcstoi64(f[6].c_str(), nullptr, 10);
        r.last = _wcstoi64(f[7].c_str(), nullptr, 10);
        if (r.date) recs.push_back(r);
    }
    if (boot.empty() || p.host.empty()) return;
    for (auto& r : recs) {
        r.boot = boot;
        URec& dst = g_recs[Key(r)];
        // 同じ起動中の累計なので、新しい値で上書きする (値が減ることはない)
        if (r.active + r.idle + r.locked >= dst.active + dst.idle + dst.locked) {
            dst = r;
            g_dirty = true;
        }
    }
    g_lastReceived = GetTickCount64();
}

void UsageSaveIfDirty(bool force)
{
    if (!g_dirty) return;
    if (force || GetTickCount64() - g_lastSave >= 60000) Save();
}

void OpenUsageWindow(HWND owner)
{
    if (g_udlg) {
        ShowWindow(g_udlg, SW_RESTORE);
        SetForegroundWindow(g_udlg);
        return;
    }
    g_udlg = CreateDialogW(g_hInst, MAKEINTRESOURCEW(IDD_USAGE), owner, UsageDlgProc);
    if (g_udlg) ShowWindow(g_udlg, SW_SHOW);
}

bool UsageIsDialogMessage(MSG* msg)
{
    return g_udlg && IsDialogMessageW(g_udlg, msg);
}

void UsageActiveTotals(std::map<const Client*, std::pair<uint64_t, uint64_t>>& out)
{
    out.clear();
    uint32_t today = Today(), monthStart = (today / 100) * 100 + 1;
    std::map<std::wstring, const Client*> byHost, byMac;
    for (auto& c : g_clients) {
        byHost[Lower(c->e.host)] = c.get();
        std::wstring m = NormMac(c->e.mac);
        if (!m.empty()) byMac[m] = c.get();
        std::lock_guard<std::mutex> lk(c->mtx);
        if (!c->infoHost.empty()) byHost[Lower(c->infoHost)] = c.get();
    }
    for (auto& kv : g_recs) {
        const URec& r = kv.second;
        if (r.date < monthStart || r.date > today) continue;
        const Client* c = nullptr;
        auto it = byHost.find(Lower(r.host));
        if (it != byHost.end()) c = it->second;
        else {
            auto im = byMac.find(NormMac(r.mac));
            if (im != byMac.end() && !im->first.empty()) c = im->second;
        }
        if (!c) continue;
        auto& v = out[c];
        v.second += r.active;
        if (r.date == today) v.first += r.active;
    }
}

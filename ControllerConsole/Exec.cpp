// Exec.cpp - コマンド実行 (コントローラ側)
//
//   選んだ端末でコマンドを実行し、出力と終了コードを受け取る。
//   実行は各端末の通信スレッドで「開始 → 0.5秒ごとに出力を取りに行く → 終わったら片付け」と進める。
//   接続していない端末では実行しない (後から勝手に実行されないように)。

#include "Shared.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>

using namespace proto;

enum ExecMode { EM_SYSTEM = 0, EM_USER = 1, EM_USERUI = 2 };

struct ExecJob {
    Client* client = nullptr;
    std::wstring clientName, cmd, dir;
    int mode = EM_SYSTEM;
    int timeout = 60;
    SYSTEMTIME started{};
    // ---- 通信スレッドのみ
    int phase = 0;
    std::string remoteId;
    ULONGLONG lastPoll = 0;
    bool killSent = false;
    // ---- 表示用 (m で保護)
    std::mutex m;
    std::string raw;   // 受け取った出力 (生バイト)
    int cp = 932;      // クライアントの OEM コードページ
    long exitCode = 0;
    bool finished = false, failed = false, truncated = false, hasExit = false;
    std::wstring status;
    std::atomic<bool> cancel{ false };
};

namespace {

HWND g_edlg = nullptr;
HFONT g_monoFont = nullptr;
std::vector<std::shared_ptr<ExecJob>> g_allExec; // 結果ウインドウ用 (メインスレッドのみ)
std::vector<Client*> g_execTargets;
std::shared_ptr<ExecJob> g_shownJob;            // 出力欄に表示中
size_t g_shownLen = (size_t)-1;

void Finish(ExecJob& j, bool failed, const std::wstring& t)
{
    std::lock_guard<std::mutex> lk(j.m);
    j.finished = true;
    j.failed = failed;
    j.status = t;
}

bool Rpc(SOCKET s, uint32_t cmd, const std::string& payload, bool& ok, std::wstring& text)
{
    if (!net::SendFrame(s, cmd, payload.data(), (uint32_t)payload.size())) return false;
    uint32_t rc = 0;
    std::vector<uint8_t> d;
    if (!net::RecvFrame(s, rc, d)) return false;
    if (rc == RESP_ERROR) { ok = false; text = L"このクライアントはコマンド実行に対応していません (クライアントを更新してください)"; return true; }
    std::wstring t = net::FromUtf8(d.data(), d.size());
    ok = t.rfind(L"ok", 0) == 0;
    size_t tab = t.find(L'\t');
    text = tab == std::wstring::npos ? L"" : t.substr(tab + 1);
    return true;
}

// 出力の文字コード: UTF-8 として正しければ UTF-8、そうでなければクライアントの OEM コードページ (日本語なら Shift_JIS)
std::wstring DecodeOutput(const std::string& raw, int cp)
{
    if (raw.empty()) return L"";
    std::wstring w;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(), nullptr, 0);
    if (n > 0) {
        w.resize(n);
        MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), &w[0], n);
    } else {
        n = MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), nullptr, 0);
        if (n <= 0) { cp = CP_ACP; n = MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), nullptr, 0); }
        w.resize(std::max(0, n));
        if (n > 0) MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), &w[0], n);
    }
    // エディットコントロール用に改行を \r\n にそろえる
    std::wstring r;
    r.reserve(w.size() + w.size() / 20);
    for (size_t i = 0; i < w.size(); ++i) {
        if (w[i] == L'\r') continue;
        if (w[i] == L'\n') r += L"\r\n";
        else if (w[i] != 0) r += w[i];
    }
    return r;
}

std::wstring ModeText(int m)
{
    return m == EM_USER ? L"ユーザー(非表示)" : m == EM_USERUI ? L"ユーザー画面で起動" : L"SYSTEM";
}

// ================================================================ 通信スレッド側
bool Step(ExecJob& j, SOCKET s, bool& busy)
{
    bool ok;
    std::wstring t;
    if (j.phase == 0) {
        if (j.cancel) { Finish(j, true, L"取り消しました"); return true; }
        std::wstring c;
        for (wchar_t ch : j.cmd) { if (ch == L'\\') c += L"\\\\"; else if (ch == L'\n') c += L"\\n"; else if (ch != L'\r') c += ch; }
        const char* mode = j.mode == EM_USER ? "user" : j.mode == EM_USERUI ? "userui" : "system";
        std::string p = std::string("mode=") + mode + "\ntimeout=" + std::to_string(j.timeout) + "\ndir=" + net::ToUtf8(j.dir) +
                        "\ncmd=" + net::ToUtf8(c) + "\n";
        if (!Rpc(s, CMD_EXEC_START, p, ok, t)) return false;
        if (!ok) { Finish(j, true, L"実行できません: " + t); return true; }
        j.remoteId = net::ToUtf8(t);
        j.phase = 1;
        j.lastPoll = 0;
        std::lock_guard<std::mutex> lk(j.m);
        j.status = j.mode == EM_USERUI ? L"起動中" : L"実行中";
        return true;
    }
    // phase 1: 中止の指示と、出力の取得
    if (j.cancel && !j.killSent) {
        j.killSent = true;
        if (!Rpc(s, CMD_EXEC_KILL, "id=" + j.remoteId, ok, t)) return false;
        std::lock_guard<std::mutex> lk(j.m);
        j.status = L"中止しています...";
    }
    if (GetTickCount64() - j.lastPoll < 500) return true;
    j.lastPoll = GetTickCount64();
    size_t have;
    {
        std::lock_guard<std::mutex> lk(j.m);
        have = j.raw.size();
    }
    std::string p = "id=" + j.remoteId + "\noffset=" + std::to_string(have) + "\n";
    if (!net::SendFrame(s, CMD_EXEC_POLL, p.data(), (uint32_t)p.size())) return false;
    uint32_t rc = 0;
    std::vector<uint8_t> d;
    if (!net::RecvFrame(s, rc, d)) return false;
    std::string resp(d.begin(), d.end());
    if (resp.rfind("err", 0) == 0) {
        size_t tab = resp.find('\t');
        Finish(j, true, net::FromUtf8(tab == std::string::npos ? resp : resp.substr(tab + 1)));
        return true;
    }
    size_t nl = resp.find('\n');
    std::string head = nl == std::string::npos ? resp : resp.substr(0, nl);
    std::map<std::string, std::string> kv;
    size_t a = 0;
    while (a <= head.size()) {
        size_t b = head.find('\t', a);
        std::string f = head.substr(a, b == std::string::npos ? std::string::npos : b - a);
        size_t eq = f.find('=');
        if (eq != std::string::npos) kv[f.substr(0, eq)] = f.substr(eq + 1);
        if (b == std::string::npos) break;
        a = b + 1;
    }
    bool done = kv["state"] == "done";
    {
        std::lock_guard<std::mutex> lk(j.m);
        if (nl != std::string::npos) j.raw.append(resp, nl + 1, std::string::npos);
        j.cp = atoi(kv["cp"].c_str()) > 0 ? atoi(kv["cp"].c_str()) : 932;
        j.truncated = kv["trunc"] == "1";
    }
    if (nl != std::string::npos && resp.size() > nl + 1) busy = true; // 出力が流れている間は間を空けずに取りに行く
    if (!done) return true;
    // 終了: 出力を読み残していないか確認してから片付ける
    if (nl != std::string::npos && resp.size() - nl - 1 >= 512 * 1024) { j.lastPoll = 0; busy = true; return true; }
    Rpc(s, CMD_EXEC_CLOSE, "id=" + j.remoteId, ok, t);
    long code = atol(kv["exit"].c_str());
    std::wstring st;
    bool failed = false;
    if (kv["killed"] == "1") { st = L"中止しました"; failed = true; }
    else if (kv["timeout"] == "1") { st = L"時間切れのため終了させました"; failed = true; }
    else if (j.mode == EM_USERUI) st = L"起動しました";
    else { st = L"完了"; failed = code != 0; }
    {
        std::lock_guard<std::mutex> lk(j.m);
        j.exitCode = code;
        j.hasExit = j.mode != EM_USERUI;
    }
    Finish(j, failed, st);
    return true;
}

// ================================================================ 実行ダイアログ
INT_PTR CALLBACK ExecDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG: {
        std::wstring t = std::to_wstring(g_execTargets.size()) + L" 台: ";
        for (size_t i = 0; i < g_execTargets.size() && i < 8; ++i) t += (i ? L", " : L"") + g_execTargets[i]->e.name;
        if (g_execTargets.size() > 8) t += L" ほか";
        SetDlgItemTextW(dlg, IDC_EX_TARGETS, (L"実行する端末: " + t).c_str());
        HWND cb = GetDlgItem(dlg, IDC_EX_CMD);
        for (auto& h : g_cfg.execHistory) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)h.c_str());
        if (!g_cfg.execHistory.empty()) SetWindowTextW(cb, g_cfg.execHistory[0].c_str());
        CheckRadioButton(dlg, IDC_EX_SYSTEM, IDC_EX_USERUI, IDC_EX_SYSTEM + std::clamp(g_cfg.execMode, 0, 2));
        SetDlgItemTextW(dlg, IDC_EX_DIR, g_cfg.execDir.c_str());
        SetDlgItemInt(dlg, IDC_EX_TIMEOUT, g_cfg.execTimeout, FALSE);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDOK: {
            std::wstring c = Trim(GetDlgText(dlg, IDC_EX_CMD));
            if (c.empty()) { MessageBoxW(dlg, L"実行するコマンドを入力してください。", kAppTitle, MB_OK | MB_ICONWARNING); return TRUE; }
            g_cfg.execMode = IsDlgButtonChecked(dlg, IDC_EX_USER) == BST_CHECKED ? EM_USER
                           : IsDlgButtonChecked(dlg, IDC_EX_USERUI) == BST_CHECKED ? EM_USERUI : EM_SYSTEM;
            g_cfg.execDir = Trim(GetDlgText(dlg, IDC_EX_DIR));
            g_cfg.execTimeout = std::clamp((int)GetDlgItemInt(dlg, IDC_EX_TIMEOUT, nullptr, FALSE), 0, 86400);
            // 履歴の先頭へ (重複は消す、20件まで)
            auto& h = g_cfg.execHistory;
            h.erase(std::remove(h.begin(), h.end(), c), h.end());
            h.insert(h.begin(), c);
            if (h.size() > 20) h.resize(20);
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

// ================================================================ 結果ウインドウ
enum { EC_CLIENT, EC_STATUS, EC_EXIT, EC_MODE, EC_CMD, EC_TIME, EC_COUNT };

std::vector<int> SelectedRows(HWND lv)
{
    std::vector<int> r;
    int i = -1;
    while ((i = ListView_GetNextItem(lv, i, LVNI_SELECTED)) >= 0) r.push_back(i);
    return r;
}

void ShowOutput(HWND dlg, bool force)
{
    auto rows = SelectedRows(GetDlgItem(dlg, IDC_ER_LIST));
    std::shared_ptr<ExecJob> j;
    if (!rows.empty() && rows[0] < (int)g_allExec.size()) j = g_allExec[rows[0]];
    std::string raw;
    int cp = 932;
    bool trunc = false, fin = false;
    if (j) {
        std::lock_guard<std::mutex> lk(j->m);
        raw = j->raw;
        cp = j->cp;
        trunc = j->truncated;
        fin = j->finished;
    }
    if (!force && j == g_shownJob && raw.size() == g_shownLen) return; // 変化なし
    g_shownJob = j;
    g_shownLen = raw.size();
    std::wstring t;
    if (j) {
        t = DecodeOutput(raw, cp);
        if (t.empty()) t = fin ? L"(出力はありません)" : L"(実行中…)";
        if (trunc) t += L"\r\n\r\n…出力が 1MB を超えたため、以降は省略しました。";
    }
    HWND ed = GetDlgItem(dlg, IDC_ER_OUTPUT);
    SetWindowTextW(ed, t.c_str());
    int len = GetWindowTextLengthW(ed);
    if (j && !fin) { SendMessageW(ed, EM_SETSEL, len, len); SendMessageW(ed, EM_SCROLLCARET, 0, 0); } // 実行中は末尾を表示
}

void RefreshExec(HWND dlg)
{
    HWND lv = GetDlgItem(dlg, IDC_ER_LIST);
    for (auto& j : g_allExec) {
        std::lock_guard<std::mutex> lk(j->m);
        if (!j->finished && !FindClient(j->client)) { j->finished = true; j->failed = true; j->status = L"端末が一覧から削除されました"; }
    }
    if (ListView_GetItemCount(lv) != (int)g_allExec.size()) {
        ListView_DeleteAllItems(lv);
        for (size_t i = 0; i < g_allExec.size(); ++i) {
            LVITEMW it{};
            it.mask = LVIF_TEXT;
            it.iItem = (int)i;
            it.pszText = const_cast<LPWSTR>(L"");
            ListView_InsertItem(lv, &it);
        }
    }
    wchar_t cur[512];
    for (size_t i = 0; i < g_allExec.size(); ++i) {
        ExecJob& j = *g_allExec[i];
        std::wstring cell[EC_COUNT];
        {
            std::lock_guard<std::mutex> lk(j.m);
            cell[EC_CLIENT] = j.clientName;
            cell[EC_STATUS] = j.status;
            cell[EC_EXIT] = j.hasExit ? std::to_wstring(j.exitCode) : L"";
        }
        cell[EC_MODE] = ModeText(j.mode);
        cell[EC_CMD] = j.cmd;
        for (auto& ch : cell[EC_CMD]) if (ch == L'\n' || ch == L'\r') ch = L' ';
        wchar_t tb[32];
        swprintf_s(tb, L"%02u:%02u:%02u", j.started.wHour, j.started.wMinute, j.started.wSecond);
        cell[EC_TIME] = tb;
        for (int c = 0; c < EC_COUNT; ++c) {
            cur[0] = 0;
            ListView_GetItemText(lv, (int)i, c, cur, 512);
            if (cell[c] != cur) ListView_SetItemText(lv, (int)i, c, const_cast<LPWSTR>(cell[c].c_str()));
        }
    }
    ShowOutput(dlg, false);
}

void LayoutExecDlg(HWND dlg)
{
    RECT rc;
    GetClientRect(dlg, &rc);
    int m = S(8), bh = S(26), W = rc.right - 2 * m;
    int bottomY = rc.bottom - m - bh;
    int avail = bottomY - m - S(6) - m;
    int listH = std::max(S(60), avail * 2 / 5);
    MoveWindow(GetDlgItem(dlg, IDC_ER_LIST), m, m, W, listH, TRUE);
    MoveWindow(GetDlgItem(dlg, IDC_ER_OUTPUT), m, m + listH + S(6), W, std::max(S(40), avail - listH), TRUE);
    int x = m;
    const int ids[3] = { IDC_ER_CANCEL, IDC_ER_SAVE, IDC_ER_CLEAR };
    const int ws[3] = { 110, 110, 110 };
    for (int i = 0; i < 3; ++i) { MoveWindow(GetDlgItem(dlg, ids[i]), x, bottomY, S(ws[i]), bh, TRUE); x += S(ws[i]) + S(6); }
    MoveWindow(GetDlgItem(dlg, IDCANCEL), rc.right - m - S(80), bottomY, S(80), bh, TRUE);
    InvalidateRect(dlg, nullptr, TRUE);
}

void SaveResults(HWND dlg)
{
    auto rows = SelectedRows(GetDlgItem(dlg, IDC_ER_LIST));
    if (rows.empty()) for (size_t i = 0; i < g_allExec.size(); ++i) rows.push_back((int)i); // 未選択なら全部
    if (rows.empty()) return;
    wchar_t file[MAX_PATH] = L"コマンド実行結果.txt";
    OPENFILENAMEW of{};
    of.lStructSize = sizeof(of);
    of.hwndOwner = dlg;
    of.lpstrFilter = L"テキスト ファイル (*.txt)\0*.txt\0すべてのファイル\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = L"txt";
    of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&of)) return;
    std::wstring t;
    for (int i : rows) {
        if (i >= (int)g_allExec.size()) continue;
        ExecJob& j = *g_allExec[i];
        std::string raw;
        int cp;
        std::wstring st, ex;
        {
            std::lock_guard<std::mutex> lk(j.m);
            raw = j.raw;
            cp = j.cp;
            st = j.status;
            ex = j.hasExit ? std::to_wstring(j.exitCode) : L"-";
        }
        t += L"===== " + j.clientName + L"  [" + st + L"  終了コード " + ex + L"]  (" + ModeText(j.mode) + L")\r\n";
        t += L"> " + j.cmd + L"\r\n";
        t += DecodeOutput(raw, cp) + L"\r\n\r\n";
    }
    std::string u = "\xEF\xBB\xBF" + net::ToUtf8(t);
    HANDLE h = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { MessageBoxW(dlg, L"保存できませんでした。", kAppTitle, MB_OK | MB_ICONERROR); return; }
    DWORD wr = 0;
    WriteFile(h, u.data(), (DWORD)u.size(), &wr, nullptr);
    CloseHandle(h);
}

INT_PTR CALLBACK ExecResDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        HWND lv = GetDlgItem(dlg, IDC_ER_LIST);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        struct C { const wchar_t* t; int w; };
        const C cols[EC_COUNT] = { { L"端末", 120 }, { L"状態", 170 }, { L"終了コード", 70 }, { L"実行方法", 110 }, { L"コマンド", 320 }, { L"開始", 64 } };
        for (int i = 0; i < EC_COUNT; ++i) {
            LVCOLUMNW c{};
            c.mask = LVCF_TEXT | LVCF_WIDTH;
            c.cx = S(cols[i].w);
            c.pszText = const_cast<LPWSTR>(cols[i].t);
            ListView_InsertColumn(lv, i, &c);
        }
        if (!g_monoFont) {
            LOGFONTW lf{};
            lf.lfHeight = -S(13);
            lf.lfCharSet = DEFAULT_CHARSET;
            lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
            wcscpy_s(lf.lfFaceName, L"MS Gothic");
            g_monoFont = CreateFontIndirectW(&lf);
        }
        SendDlgItemMessageW(dlg, IDC_ER_OUTPUT, WM_SETFONT, (WPARAM)g_monoFont, TRUE);
        SendDlgItemMessageW(dlg, IDC_ER_OUTPUT, EM_SETLIMITTEXT, 0, 0);
        LayoutExecDlg(dlg);
        RefreshExec(dlg);
        if (!g_allExec.empty()) ListView_SetItemState(lv, (int)g_allExec.size() - 1, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        SetTimer(dlg, 1, 500, nullptr);
        return TRUE;
    }
    case WM_SIZE:
        LayoutExecDlg(dlg);
        return TRUE;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)l)->ptMinTrackSize = POINT{ S(560), S(360) };
        return TRUE;
    case WM_TIMER:
        RefreshExec(dlg);
        return TRUE;
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)l;
        if (nh->idFrom == IDC_ER_LIST && nh->code == LVN_ITEMCHANGED) ShowOutput(dlg, true);
        break;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_ER_CANCEL:
            for (int i : SelectedRows(GetDlgItem(dlg, IDC_ER_LIST))) {
                if (i >= (int)g_allExec.size()) continue;
                auto& j = g_allExec[i];
                j->cancel = true;
                Client* c = FindClient(j->client);
                if (c && c->wake) SetEvent(c->wake);
            }
            return TRUE;
        case IDC_ER_SAVE:
            SaveResults(dlg);
            return TRUE;
        case IDC_ER_CLEAR:
            g_allExec.erase(std::remove_if(g_allExec.begin(), g_allExec.end(), [](const std::shared_ptr<ExecJob>& j) {
                std::lock_guard<std::mutex> lk(j->m);
                return j->finished;
            }), g_allExec.end());
            ListView_DeleteAllItems(GetDlgItem(dlg, IDC_ER_LIST));
            g_shownJob.reset();
            RefreshExec(dlg);
            ShowOutput(dlg, true);
            return TRUE;
        case IDCANCEL:
            DestroyWindow(dlg);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        KillTimer(dlg, 1);
        g_edlg = nullptr;
        g_shownJob.reset();
        return TRUE;
    }
    return FALSE;
}

} // namespace

// ================================================================ 公開関数
void OpenExecResultWindow()
{
    if (g_edlg) {
        ShowWindow(g_edlg, SW_RESTORE);
        SetForegroundWindow(g_edlg);
        RefreshExec(g_edlg);
        return;
    }
    g_edlg = CreateDialogW(g_hInst, MAKEINTRESOURCEW(IDD_EXECRES), g_main, ExecResDlgProc);
    if (g_edlg) ShowWindow(g_edlg, SW_SHOW);
}

bool ExecIsDialogMessage(MSG* msg)
{
    return g_edlg && IsDialogMessageW(g_edlg, msg);
}

void OpenExecDialog(const std::vector<Client*>& targets)
{
    if (targets.empty()) return;
    g_execTargets = targets;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_EXEC), g_main, ExecDlgProc) != IDOK) return;
    SaveConfig();
    SYSTEMTIME now;
    GetLocalTime(&now);
    for (Client* c : targets) {
        auto j = std::make_shared<ExecJob>();
        j->client = c;
        j->clientName = c->e.name;
        j->cmd = g_cfg.execHistory[0];
        j->dir = g_cfg.execDir;
        j->mode = g_cfg.execMode;
        j->timeout = g_cfg.execTimeout;
        j->started = now;
        if (c->status != CS_ONLINE) {
            j->finished = true;
            j->failed = true;
            j->status = L"未接続のため実行しませんでした";
        } else {
            j->status = L"開始待ち";
            {
                std::lock_guard<std::mutex> lk(c->mtx);
                c->execJobs.push_back(j);
            }
            if (c->wake) SetEvent(c->wake);
        }
        g_allExec.push_back(j);
    }
    OpenExecResultWindow();
    if (g_edlg) { // 新しく実行したものを選択して出力を表示
        HWND lv = GetDlgItem(g_edlg, IDC_ER_LIST);
        RefreshExec(g_edlg);
        ListView_SetItemState(lv, -1, 0, LVIS_SELECTED);
        int first = (int)(g_allExec.size() - targets.size());
        ListView_SetItemState(lv, first, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(lv, first, FALSE);
    }
}

bool ExecStep(Client* c, SOCKET s, bool& busy)
{
    busy = false;
    std::shared_ptr<ExecJob> j;
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        if (c->execJobs.empty()) return true;
        j = c->execJobs.front();
    }
    bool ok = Step(*j, s, busy);
    bool fin;
    {
        std::lock_guard<std::mutex> lk(j->m);
        fin = j->finished;
    }
    if (fin) {
        std::lock_guard<std::mutex> lk(c->mtx);
        if (!c->execJobs.empty() && c->execJobs.front() == j) c->execJobs.pop_front();
        busy = busy || !c->execJobs.empty();
    }
    return ok;
}

void ExecOnDisconnect(Client* c)
{
    std::deque<std::shared_ptr<ExecJob>> jobs;
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        jobs.swap(c->execJobs);
    }
    for (auto& j : jobs) {
        bool started = j->phase > 0;
        Finish(*j, true, started ? L"通信が切れたため結果を取得できませんでした (クライアントでは実行が続いている可能性があります)"
                                 : L"通信が切れたため実行しませんでした");
    }
}

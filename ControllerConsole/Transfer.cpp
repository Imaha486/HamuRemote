// Transfer.cpp - ファイル転送 (コントローラ側)
//
//   ・送信 (コントローラ → クライアント): 選んだファイル/フォルダを複数の端末へ。送り先はデスクトップ or 絶対パス。
//   ・提出 (クライアント → コントローラ): クライアントに提出ウインドウを出してもらい、選ばれたファイルを取りに行く。
//
//   転送は端末ごとの「ジョブ」として各端末の通信スレッド (Worker) で少しずつ進める。
//   画面の取得などと交互に行うので、転送中も一覧の表示は止まらない。
//   接続していない端末あてのジョブは、接続できた時点で始まる。

#include "Shared.h"
#include "resource.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <algorithm>
#include <winver.h>

#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "version.lib")
#endif

using namespace proto;

enum JobKind { JK_PUSH = 0, JK_COLLECT = 1, JK_UPDATE = 2 }; // JK_UPDATE は送信の一種 (送ったあと更新を起動して確認する)

struct XferItem {
    std::wstring src, rel;
    bool dir = false;
    uint64_t size = 0;
};

struct XferJob {
    int kind = JK_PUSH;
    Client* client = nullptr;   // 照合用 (削除済みかどうかは FindClient で確認)
    std::wstring clientName;
    std::wstring target;        // 送信先 or 保存先 (表示用)
    // 送信
    std::shared_ptr<const std::vector<XferItem>> items;
    std::wstring dest;          // "desktop" or 絶対パス
    bool overwrite = false;
    // 提出
    std::string id;
    std::wstring message, saveDir;
    // クライアント更新
    std::wstring targetVersion;
    bool sawDisconnect = false;
    ULONGLONG updateStarted = 0;

    // ---- Worker スレッドだけが触る
    int phase = 0;
    size_t idx = 0;
    HANDLE local = INVALID_HANDLE_VALUE;
    std::wstring localPath;
    uint64_t offset = 0;
    ULONGLONG lastPoll = 0;
    std::vector<XferItem> pulled;

    // ---- 表示用 (mtx で保護)
    std::mutex m;
    std::wstring status, detail;
    uint64_t doneBytes = 0, totalBytes = 0;
    int doneFiles = 0, totalFiles = 0, warnings = 0;
    bool finished = false, failed = false;
    std::atomic<bool> cancel{ false };
};

namespace {

HWND g_xdlg = nullptr;
std::vector<std::shared_ptr<XferJob>> g_allJobs; // 転送状況ウインドウ用 (メインスレッドのみ)
std::vector<Client*> g_dlgTargets;
std::vector<std::wstring> g_sendPaths;

const uint32_t kChunk = 256 * 1024;
const uint64_t kStepBytes = 4ull * 1024 * 1024; // 1回の処理で送受信する上限 (画面取得と交互に動かすため)

// ================================================================ 共通
void SetStatus(XferJob& j, const std::wstring& t)
{
    std::lock_guard<std::mutex> lk(j.m);
    j.status = t;
}

void Warn(XferJob& j, const std::wstring& t)
{
    std::lock_guard<std::mutex> lk(j.m);
    ++j.warnings;
    if (j.warnings <= 20) j.detail += (j.detail.empty() ? L"" : L" / ") + t;
    else if (j.warnings == 21) j.detail += L" / …";
}

void Finish(XferJob& j, bool failed, const std::wstring& t)
{
    if (j.local != INVALID_HANDLE_VALUE) { CloseHandle(j.local); j.local = INVALID_HANDLE_VALUE; }
    std::lock_guard<std::mutex> lk(j.m);
    j.finished = true;
    j.failed = failed;
    j.status = t;
}

std::wstring FmtBytes(uint64_t b)
{
    wchar_t s[64];
    if (b < 1024) swprintf_s(s, L"%llu B", (unsigned long long)b);
    else if (b < 1024 * 1024) swprintf_s(s, L"%.1f KB", b / 1024.0);
    else if (b < 1024ull * 1024 * 1024) swprintf_s(s, L"%.1f MB", b / 1048576.0);
    else swprintf_s(s, L"%.2f GB", b / 1073741824.0);
    return s;
}

std::wstring SafeName(std::wstring s)
{
    for (auto& c : s)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back();
    return s.empty() ? L"_" : s;
}

bool SafeRel(const std::wstring& in, std::wstring& out)
{
    out.clear();
    for (auto& seg : Split(in, L"\\/")) {
        if (seg.empty()) continue;
        if (seg == L"." || seg == L"..") return false;
        std::wstring t = SafeName(seg);
        out += (out.empty() ? L"" : L"\\") + t;
    }
    return !out.empty();
}

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring UniqueName(const std::wstring& path)
{
    if (!Exists(path)) return path;
    size_t slash = path.find_last_of(L'\\');
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) dot = path.size();
    std::wstring stem = path.substr(0, dot), ext = path.substr(dot);
    for (int i = 2; i < 10000; ++i) {
        std::wstring p = stem + L" (" + std::to_wstring(i) + L")" + ext;
        if (!Exists(p)) return p;
    }
    return path;
}

bool MakeDirsAbs(const std::wstring& path)
{
    int r = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
    return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS;
}

// 要求を送り "ok\t詳細" / "err\t理由" の応答を受け取る。false = 通信エラー
bool Rpc(SOCKET s, uint32_t cmd, const std::string& payload, bool& ok, std::wstring& text)
{
    if (!net::SendFrame(s, cmd, payload.data(), (uint32_t)payload.size())) return false;
    uint32_t rc = 0;
    std::vector<uint8_t> d;
    if (!net::RecvFrame(s, rc, d)) return false;
    std::wstring t = net::FromUtf8(d.data(), d.size());
    if (rc == RESP_ERROR) { ok = false; text = L"このクライアントは転送機能に対応していません (クライアントを更新してください)"; return true; }
    ok = t.rfind(L"ok", 0) == 0;
    size_t tab = t.find(L'\t');
    text = tab == std::wstring::npos ? L"" : t.substr(tab + 1);
    return true;
}

// ================================================================ 送信 (Worker スレッド)
bool StepPush(XferJob& j, SOCKET s, bool& busy)
{
    busy = true;
    bool ok;
    std::wstring t;
    const auto& items = *j.items;
    if (j.kind == JK_UPDATE && j.phase == 10) {
        // 更新を起動済み: いったん切断され、再接続してきたらバージョンを確かめる
        busy = false;
        if (j.cancel) { Finish(j, true, L"確認を取りやめました (更新自体は始まっています)"); return true; }
        if (!j.sawDisconnect) {
            if (GetTickCount64() - j.updateStarted > 180000) Finish(j, true, L"更新が始まりませんでした (3分以上切断されないため)");
            return true;
        }
        std::wstring ver;
        if (Client* c = FindClient(j.client)) {
            std::lock_guard<std::mutex> lk(c->mtx);
            ver = c->infoVersion;
        }
        if (CompareVersion(ver, j.targetVersion) == 0) Finish(j, false, L"更新完了 (" + ver + L")");
        else Finish(j, true, L"更新後のバージョンが " + (ver.empty() ? std::wstring(L"不明") : ver) + L" です (更新に失敗した可能性があります)");
        return true;
    }
    if (j.cancel) {
        if (j.phase > 0 && !Rpc(s, CMD_PUSH_END, "", ok, t)) return false;
        Finish(j, true, L"中止しました");
        return true;
    }
    if (j.phase == 0) {
        std::string p = "dest=" + net::ToUtf8(j.dest) + "\noverwrite=" + (j.overwrite ? "1" : "0") + "\n";
        if (!Rpc(s, CMD_PUSH_BEGIN, p, ok, t)) return false;
        if (!ok) {
            if (j.kind == JK_UPDATE && t.find(L"絶対パス") != std::wstring::npos)
                t = L"このクライアントは遠隔更新に対応していない古いバージョンです。今回だけリモート操作などで手動更新してください";
            Finish(j, true, (j.kind == JK_UPDATE ? L"更新できません: " : L"送れません: ") + t);
            return true;
        }
        if (j.kind != JK_UPDATE) {
            std::lock_guard<std::mutex> lk(j.m);
            j.target = t; // クライアント側で実際に使うフォルダ
        }
        j.phase = 1;
        j.idx = 0;
        SetStatus(j, L"送信中");
        return true;
    }
    if (j.phase == 1) {
        if (j.idx >= items.size()) {
            if (!Rpc(s, CMD_PUSH_END, "", ok, t)) return false;
            int files, warns;
            {
                std::lock_guard<std::mutex> lk(j.m);
                files = j.doneFiles;
                warns = j.warnings;
            }
            if (j.kind == JK_UPDATE) {
                if (files < 1) { Finish(j, true, L"更新用のファイルを送れませんでした"); return true; }
                if (!Rpc(s, CMD_SELF_UPDATE, "", ok, t)) return false;
                if (!ok) { Finish(j, true, L"更新を開始できません: " + t); return true; }
                j.phase = 10;
                j.updateStarted = GetTickCount64();
                SetStatus(j, L"更新を開始しました (クライアントの再起動待ち)");
                busy = false;
                return true;
            }
            Finish(j, false, L"完了 (" + std::to_wstring(files) + L" ファイル" + (warns ? L"、問題 " + std::to_wstring(warns) + L" 件" : L"") + L")");
            return true;
        }
        const XferItem& it = items[j.idx];
        if (it.dir) {
            if (!Rpc(s, CMD_PUSH_ENTRY, "D\t" + net::ToUtf8(it.rel), ok, t)) return false;
            if (!ok) Warn(j, t);
            ++j.idx;
            return true;
        }
        j.local = CreateFileW(it.src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (j.local == INVALID_HANDLE_VALUE) {
            Warn(j, L"読めません: " + it.src);
            std::lock_guard<std::mutex> lk(j.m);
            j.doneBytes += it.size;
            ++j.idx;
            return true;
        }
        if (!Rpc(s, CMD_PUSH_ENTRY, "F\t" + std::to_string(it.size) + "\t" + net::ToUtf8(it.rel), ok, t)) return false;
        if (!ok) {
            Warn(j, t);
            CloseHandle(j.local);
            j.local = INVALID_HANDLE_VALUE;
            std::lock_guard<std::mutex> lk(j.m);
            j.doneBytes += it.size;
            ++j.idx;
            return true;
        }
        j.phase = 2;
        j.offset = 0;
    }
    if (j.phase == 2) {
        std::vector<uint8_t> buf(kChunk);
        uint64_t sent = 0;
        while (sent < kStepBytes) {
            DWORD r = 0;
            if (!ReadFile(j.local, buf.data(), kChunk, &r, nullptr)) r = 0;
            if (r == 0) {
                CloseHandle(j.local);
                j.local = INVALID_HANDLE_VALUE;
                if (!Rpc(s, CMD_PUSH_CLOSE, "", ok, t)) return false;
                if (!ok) Warn(j, t);
                std::lock_guard<std::mutex> lk(j.m);
                if (ok) ++j.doneFiles;
                // サイズが変わっていた場合も進捗を合わせる
                uint64_t expect = (*j.items)[j.idx].size;
                if (j.offset < expect) j.doneBytes += expect - j.offset;
                ++j.idx;
                j.phase = 1;
                break;
            }
            if (!net::SendFrame(s, CMD_PUSH_DATA, buf.data(), r)) return false;
            j.offset += r;
            sent += r;
            std::lock_guard<std::mutex> lk(j.m);
            j.doneBytes += r;
        }
    }
    return true;
}

// ================================================================ 提出 (Worker スレッド)
bool StepCollect(XferJob& j, SOCKET s, bool& busy)
{
    busy = j.phase == 2;
    bool ok;
    std::wstring t;
    if (j.cancel) {
        if (j.phase > 0 && !Rpc(s, CMD_COLLECT_END, "cancel\tコントローラ側で中止されました", ok, t)) return false;
        if (j.local != INVALID_HANDLE_VALUE) { CloseHandle(j.local); j.local = INVALID_HANDLE_VALUE; DeleteFileW(j.localPath.c_str()); }
        Finish(j, true, L"中止しました");
        return true;
    }
    if (j.phase == 0) {
        std::wstring m;
        for (wchar_t c : j.message) { if (c == L'\\') m += L"\\\\"; else if (c == L'\n') m += L"\\n"; else if (c != L'\r') m += c; }
        std::string p = "id=" + j.id + "\nmsg=" + net::ToUtf8(m) + "\n";
        if (!Rpc(s, CMD_COLLECT_START, p, ok, t)) return false;
        if (!ok) { Finish(j, true, L"要求できません: " + t); return true; }
        j.phase = 1;
        j.lastPoll = GetTickCount64();
        SetStatus(j, L"クライアントの提出待ち");
        return true;
    }
    if (j.phase == 1) {
        if (GetTickCount64() - j.lastPoll < 2000) return true;
        j.lastPoll = GetTickCount64();
        if (!net::SendFrame(s, CMD_COLLECT_POLL, nullptr, 0)) return false;
        uint32_t rc = 0;
        std::vector<uint8_t> d;
        if (!net::RecvFrame(s, rc, d)) return false;
        std::wstring r = net::FromUtf8(d.data(), d.size());
        if (r == L"waiting") return true;
        if (r == L"cancelled") { Finish(j, true, L"クライアントでキャンセルされました"); return true; }
        if (r == L"closed") { Finish(j, true, L"提出せずにウインドウが閉じられました"); return true; }
        if (r.rfind(L"ready", 0) != 0) {
            size_t tab = r.find(L'\t');
            Finish(j, true, L"受け取れません: " + (tab == std::wstring::npos ? r : r.substr(tab + 1)));
            return true;
        }
        j.pulled.clear();
        uint64_t total = 0;
        int files = 0;
        for (auto& line : Split(r, L"\n")) {
            auto f = Split(line, L"\t");
            if (f.size() < 3 || (f[0] != L"D" && f[0] != L"F")) continue;
            XferItem it;
            it.dir = f[0] == L"D";
            it.size = _wcstoui64(f[1].c_str(), nullptr, 10);
            it.rel = f[2];
            total += it.size;
            if (!it.dir) ++files;
            j.pulled.push_back(it);
        }
        if (!MakeDirsAbs(j.saveDir)) { Finish(j, true, L"保存先フォルダを作れません: " + j.saveDir); return true; }
        {
            std::lock_guard<std::mutex> lk(j.m);
            j.totalBytes = total;
            j.totalFiles = files;
            j.status = L"受信中";
        }
        j.phase = 2;
        j.idx = 0;
        return true;
    }
    // phase 2: 1ファイルずつ取りに行く
    if (j.idx >= j.pulled.size()) {
        if (!Rpc(s, CMD_COLLECT_END, "done", ok, t)) return false;
        int files, warns;
        {
            std::lock_guard<std::mutex> lk(j.m);
            files = j.doneFiles;
            warns = j.warnings;
        }
        Finish(j, false, L"受け取り完了 (" + std::to_wstring(files) + L" ファイル" + (warns ? L"、問題 " + std::to_wstring(warns) + L" 件" : L"") + L")");
        return true;
    }
    const XferItem& it = j.pulled[j.idx];
    std::wstring rel;
    if (!SafeRel(it.rel, rel)) { Warn(j, L"使えない名前: " + it.rel); ++j.idx; return true; }
    if (it.dir) {
        MakeDirsAbs(j.saveDir + L"\\" + rel);
        ++j.idx;
        return true;
    }
    if (j.local == INVALID_HANDLE_VALUE) {
        std::wstring path = j.saveDir + L"\\" + rel;
        size_t slash = path.find_last_of(L'\\');
        MakeDirsAbs(path.substr(0, slash));
        j.localPath = UniqueName(path);
        j.local = CreateFileW(j.localPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        j.offset = 0;
        if (j.local == INVALID_HANDLE_VALUE) {
            Warn(j, L"保存できません: " + j.localPath);
            std::lock_guard<std::mutex> lk(j.m);
            j.doneBytes += it.size;
            ++j.idx;
            return true;
        }
    }
    uint64_t got = 0;
    while (got < kStepBytes) {
        if (j.offset >= it.size) break;
        PullReq rq{ (uint32_t)j.idx, 1024 * 1024, j.offset };
        if (!net::SendFrame(s, CMD_PULL, &rq, sizeof(rq))) return false;
        uint32_t rc = 0;
        std::vector<uint8_t> d;
        if (!net::RecvFrame(s, rc, d)) return false;
        if (rc == RESP_ERROR || d.empty()) {
            if (rc == RESP_ERROR) Warn(j, L"クライアントで読めません: " + it.rel);
            break;
        }
        DWORD w = 0;
        if (!WriteFile(j.local, d.data(), (DWORD)d.size(), &w, nullptr) || w != d.size()) {
            Warn(j, L"書き込めません: " + j.localPath);
            break;
        }
        j.offset += d.size();
        got += d.size();
        std::lock_guard<std::mutex> lk(j.m);
        j.doneBytes += d.size();
        if (j.offset >= it.size) break;
    }
    bool done = j.offset >= it.size || got < kStepBytes; // 最後まで / エラーで打ち切り
    if (done) {
        CloseHandle(j.local);
        j.local = INVALID_HANDLE_VALUE;
        std::lock_guard<std::mutex> lk(j.m);
        if (j.offset >= it.size) ++j.doneFiles;
        else j.doneBytes += it.size - j.offset;
        ++j.idx;
    }
    return true;
}

// ================================================================ ファイル選択
std::vector<std::wstring> PickPaths(HWND owner, bool folders, bool multi, const wchar_t* title)
{
    std::vector<std::wstring> out;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    DWORD opt = 0;
    dlg->GetOptions(&opt);
    dlg->SetOptions(opt | FOS_FORCEFILESYSTEM | (multi ? FOS_ALLOWMULTISELECT : 0) | (folders ? FOS_PICKFOLDERS : 0));
    dlg->SetTitle(title);
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItemArray* arr = nullptr;
        if (SUCCEEDED(dlg->GetResults(&arr))) {
            DWORD n = 0;
            arr->GetCount(&n);
            for (DWORD i = 0; i < n; ++i) {
                IShellItem* it = nullptr;
                if (SUCCEEDED(arr->GetItemAt(i, &it))) {
                    PWSTR p = nullptr;
                    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { out.push_back(p); CoTaskMemFree(p); }
                    it->Release();
                }
            }
            arr->Release();
        }
    }
    dlg->Release();
    return out;
}

std::wstring BaseName(std::wstring p)
{
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    size_t s = p.find_last_of(L"\\/");
    std::wstring n = s == std::wstring::npos ? p : p.substr(s + 1);
    if (n.size() == 2 && n[1] == L':') n = std::wstring(1, n[0]) + L"ドライブ";
    return n;
}

void ExpandLocal(const std::wstring& abs, const std::wstring& rel, std::vector<XferItem>& out, int depth)
{
    if (depth > 64 || out.size() > 100000) return;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(abs.c_str(), GetFileExInfoStandard, &fa)) return;
    XferItem it;
    it.src = abs;
    it.rel = rel;
    if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        it.dir = true;
        out.push_back(it);
        if (fa.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((abs + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            ExpandLocal(abs + L"\\" + fd.cFileName, rel + L"\\" + fd.cFileName, out, depth + 1);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    } else {
        it.size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        out.push_back(it);
    }
}

void AddJob(Client* c, std::shared_ptr<XferJob> j)
{
    j->client = c;
    j->clientName = c->e.name;
    {
        std::lock_guard<std::mutex> lk(j->m);
        j->status = c->status == CS_ONLINE ? L"順番待ち" : L"接続待ち (接続できたら開始)";
    }
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        c->jobs.push_back(j);
    }
    if (c->wake) SetEvent(c->wake);
    g_allJobs.push_back(j);
}

std::wstring TargetsText(const std::vector<Client*>& t)
{
    std::wstring s = std::to_wstring(t.size()) + L" 台: ";
    for (size_t i = 0; i < t.size() && i < 8; ++i) s += (i ? L", " : L"") + t[i]->e.name;
    if (t.size() > 8) s += L" ほか";
    return s;
}

// ================================================================ 送信ダイアログ
void RefreshSendList(HWND dlg)
{
    HWND lb = GetDlgItem(dlg, IDC_FS_LIST);
    SendMessageW(lb, LB_RESETCONTENT, 0, 0);
    for (auto& p : g_sendPaths) {
        DWORD a = GetFileAttributesW(p.c_str());
        std::wstring t = ((a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? L"[フォルダ]  " : L"") + p;
        SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)t.c_str());
    }
}

void AddSendPath(const std::wstring& p)
{
    for (auto& x : g_sendPaths)
        if (_wcsicmp(x.c_str(), p.c_str()) == 0) return;
    g_sendPaths.push_back(p);
}

void UpdateDestEnable(HWND dlg)
{
    EnableWindow(GetDlgItem(dlg, IDC_FS_PATH), IsDlgButtonChecked(dlg, IDC_FS_MANUAL) == BST_CHECKED);
}

INT_PTR CALLBACK SendDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG:
        g_sendPaths.clear();
        SetDlgItemTextW(dlg, IDC_FS_TARGETS, (L"送信先: " + TargetsText(g_dlgTargets)).c_str());
        CheckRadioButton(dlg, IDC_FS_DESKTOP, IDC_FS_MANUAL, g_cfg.sendUseManual ? IDC_FS_MANUAL : IDC_FS_DESKTOP);
        SetDlgItemTextW(dlg, IDC_FS_PATH, g_cfg.sendManualPath.c_str());
        CheckDlgButton(dlg, IDC_FS_OVERWRITE, g_cfg.sendOverwrite ? BST_CHECKED : BST_UNCHECKED);
        UpdateDestEnable(dlg);
        DragAcceptFiles(dlg, TRUE);
        return TRUE;
    case WM_DROPFILES: {
        HDROP d = (HDROP)w;
        UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            UINT len = DragQueryFileW(d, i, nullptr, 0);
            std::wstring p(len + 1, L'\0');
            DragQueryFileW(d, i, &p[0], len + 1);
            p.resize(len);
            AddSendPath(p);
        }
        DragFinish(d);
        RefreshSendList(dlg);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_FS_ADDFILE:
            for (auto& p : PickPaths(dlg, false, true, L"送信するファイルを選択")) AddSendPath(p);
            RefreshSendList(dlg);
            return TRUE;
        case IDC_FS_ADDDIR:
            for (auto& p : PickPaths(dlg, true, true, L"送信するフォルダを選択")) AddSendPath(p);
            RefreshSendList(dlg);
            return TRUE;
        case IDC_FS_REMOVE: {
            HWND lb = GetDlgItem(dlg, IDC_FS_LIST);
            int n = (int)SendMessageW(lb, LB_GETSELCOUNT, 0, 0);
            if (n > 0) {
                std::vector<int> idx(n);
                SendMessageW(lb, LB_GETSELITEMS, n, (LPARAM)idx.data());
                std::sort(idx.rbegin(), idx.rend());
                for (int i : idx)
                    if (i >= 0 && i < (int)g_sendPaths.size()) g_sendPaths.erase(g_sendPaths.begin() + i);
                RefreshSendList(dlg);
            }
            return TRUE;
        }
        case IDC_FS_DESKTOP: case IDC_FS_MANUAL:
            UpdateDestEnable(dlg);
            return TRUE;
        case IDOK: {
            if (g_sendPaths.empty()) {
                MessageBoxW(dlg, L"送信するファイルまたはフォルダを追加してください。", kAppTitle, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            bool manual = IsDlgButtonChecked(dlg, IDC_FS_MANUAL) == BST_CHECKED;
            std::wstring path = Trim(GetDlgText(dlg, IDC_FS_PATH));
            if (manual) {
                bool abs = (path.size() >= 3 && iswalpha(path[0]) && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) ||
                           (path.size() >= 3 && path[0] == L'\\' && path[1] == L'\\');
                if (!abs) {
                    MessageBoxW(dlg, L"送信先は C:\\sendfile\\ のような絶対パスで入力してください。", kAppTitle, MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
            }
            g_cfg.sendUseManual = manual;
            g_cfg.sendManualPath = path;
            g_cfg.sendOverwrite = IsDlgButtonChecked(dlg, IDC_FS_OVERWRITE) == BST_CHECKED;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    (void)l;
    return FALSE;
}

// ================================================================ 提出要求ダイアログ
std::wstring DefaultCollectDir()
{
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p)) && p) r = std::wstring(p) + L"\\HamuRemote 提出";
    if (p) CoTaskMemFree(p);
    return r;
}

INT_PTR CALLBACK CollectDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM)
{
    switch (m) {
    case WM_INITDIALOG: {
        SetDlgItemTextW(dlg, IDC_CO_TARGETS, (L"提出を求める端末: " + TargetsText(g_dlgTargets)).c_str());
        std::wstring msg = g_cfg.collectMsg.empty() ? L"提出するファイルやフォルダを、このウインドウにドラッグ＆ドロップしてください。" : g_cfg.collectMsg;
        std::wstring crlf;
        for (wchar_t c : msg) { if (c == L'\n') crlf += L"\r\n"; else crlf += c; }
        SetDlgItemTextW(dlg, IDC_CO_MSG, crlf.c_str());
        SetDlgItemTextW(dlg, IDC_CO_DIR, (g_cfg.collectDir.empty() ? DefaultCollectDir() : g_cfg.collectDir).c_str());
        CheckDlgButton(dlg, IDC_CO_PERCLIENT, g_cfg.collectPerClient ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_CO_BROWSE: {
            auto r = PickPaths(dlg, true, false, L"受け取ったファイルの保存先を選択");
            if (!r.empty()) SetDlgItemTextW(dlg, IDC_CO_DIR, r[0].c_str());
            return TRUE;
        }
        case IDOK: {
            std::wstring dir = Trim(GetDlgText(dlg, IDC_CO_DIR));
            if (dir.empty()) {
                MessageBoxW(dlg, L"保存先フォルダを選んでください。", kAppTitle, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            if (!MakeDirsAbs(dir)) {
                MessageBoxW(dlg, (L"保存先フォルダを作れません:\n" + dir).c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            std::wstring msg, t = GetDlgText(dlg, IDC_CO_MSG);
            for (wchar_t c : t) if (c != L'\r') msg += c;
            g_cfg.collectDir = dir;
            g_cfg.collectMsg = Trim(msg);
            g_cfg.collectPerClient = IsDlgButtonChecked(dlg, IDC_CO_PERCLIENT) == BST_CHECKED;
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

// ================================================================ 転送状況ウインドウ
enum { XC_CLIENT, XC_KIND, XC_STATUS, XC_PROGRESS, XC_TARGET, XC_DETAIL, XC_COUNT };
RECT g_xInitClient{}, g_xInitList{}, g_xInitBtn[4]{};
const int kXButtons[4] = { IDC_XF_CANCEL, IDC_XF_OPEN, IDC_XF_CLEAR, IDCANCEL };

RECT ChildRect(HWND dlg, int id)
{
    RECT r;
    GetWindowRect(GetDlgItem(dlg, id), &r);
    MapWindowPoints(nullptr, dlg, (POINT*)&r, 2);
    return r;
}

void RefreshXfer(HWND dlg)
{
    HWND lv = GetDlgItem(dlg, IDC_XF_LIST);
    // 一覧から削除された端末のジョブは終わらせる
    for (auto& j : g_allJobs) {
        std::lock_guard<std::mutex> lk(j->m);
        if (!j->finished && !FindClient(j->client)) { j->finished = true; j->failed = true; j->status = L"端末が一覧から削除されました"; }
    }
    int n = ListView_GetItemCount(lv);
    if (n != (int)g_allJobs.size()) {
        ListView_DeleteAllItems(lv);
        for (size_t i = 0; i < g_allJobs.size(); ++i) {
            LVITEMW it{};
            it.mask = LVIF_TEXT;
            it.iItem = (int)i;
            it.pszText = const_cast<LPWSTR>(L"");
            ListView_InsertItem(lv, &it);
        }
    }
    wchar_t cur[1024];
    for (size_t i = 0; i < g_allJobs.size(); ++i) {
        XferJob& j = *g_allJobs[i];
        std::wstring cell[XC_COUNT];
        {
            std::lock_guard<std::mutex> lk(j.m);
            cell[XC_CLIENT] = j.clientName;
            cell[XC_KIND] = j.kind == JK_PUSH ? L"送信 →" : j.kind == JK_UPDATE ? L"更新 →" : L"← 提出";
            cell[XC_STATUS] = j.status;
            if (j.totalBytes || j.totalFiles) {
                int pct = j.totalBytes ? (int)(j.doneBytes * 100 / j.totalBytes) : (j.finished ? 100 : 0);
                cell[XC_PROGRESS] = std::to_wstring(std::min(pct, 100)) + L"%  (" + FmtBytes(j.doneBytes) + L" / " + FmtBytes(j.totalBytes) +
                                    L", " + std::to_wstring(j.doneFiles) + L"/" + std::to_wstring(j.totalFiles) + L" ファイル)";
            }
            cell[XC_TARGET] = j.kind == JK_PUSH ? j.target : j.kind == JK_UPDATE ? L"バージョン " + j.targetVersion : j.saveDir;
            cell[XC_DETAIL] = j.detail;
        }
        for (int c = 0; c < XC_COUNT; ++c) {
            cur[0] = 0;
            ListView_GetItemText(lv, (int)i, c, cur, 1024);
            if (cell[c] != cur) ListView_SetItemText(lv, (int)i, c, const_cast<LPWSTR>(cell[c].c_str()));
        }
    }
}

std::vector<int> SelectedRows(HWND lv)
{
    std::vector<int> r;
    int i = -1;
    while ((i = ListView_GetNextItem(lv, i, LVNI_SELECTED)) >= 0) r.push_back(i);
    return r;
}

INT_PTR CALLBACK XferDlgProc(HWND dlg, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        HWND lv = GetDlgItem(dlg, IDC_XF_LIST);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        struct C { const wchar_t* t; int w; };
        const C cols[XC_COUNT] = { { L"端末", 110 }, { L"種類", 60 }, { L"状態", 180 }, { L"進捗", 230 }, { L"送信先 / 保存先", 220 }, { L"問題があったもの", 300 } };
        for (int i = 0; i < XC_COUNT; ++i) {
            LVCOLUMNW c{};
            c.mask = LVCF_TEXT | LVCF_WIDTH;
            c.cx = S(cols[i].w);
            c.pszText = const_cast<LPWSTR>(cols[i].t);
            ListView_InsertColumn(lv, i, &c);
        }
        GetClientRect(dlg, &g_xInitClient);
        g_xInitList = ChildRect(dlg, IDC_XF_LIST);
        for (int i = 0; i < 4; ++i) g_xInitBtn[i] = ChildRect(dlg, kXButtons[i]);
        RefreshXfer(dlg);
        SetTimer(dlg, 1, 500, nullptr);
        return TRUE;
    }
    case WM_SIZE: {
        if (!g_xInitClient.right) break;
        int dw = LOWORD(l) - g_xInitClient.right, dh = HIWORD(l) - g_xInitClient.bottom;
        MoveWindow(GetDlgItem(dlg, IDC_XF_LIST), g_xInitList.left, g_xInitList.top,
                   std::max(50, (int)(g_xInitList.right - g_xInitList.left) + dw), std::max(50, (int)(g_xInitList.bottom - g_xInitList.top) + dh), TRUE);
        for (int i = 0; i < 4; ++i) {
            RECT r = g_xInitBtn[i];
            int x = (kXButtons[i] == IDCANCEL) ? r.left + dw : r.left;
            MoveWindow(GetDlgItem(dlg, kXButtons[i]), x, r.top + dh, r.right - r.left, r.bottom - r.top, TRUE);
        }
        InvalidateRect(dlg, nullptr, TRUE);
        return TRUE;
    }
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)l)->ptMinTrackSize = POINT{ S(600), S(300) };
        return TRUE;
    case WM_TIMER:
        RefreshXfer(dlg);
        return TRUE;
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)l;
        if (nh->idFrom == IDC_XF_LIST && nh->code == NM_DBLCLK) SendMessageW(dlg, WM_COMMAND, IDC_XF_OPEN, 0);
        break;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_XF_CANCEL:
            for (int i : SelectedRows(GetDlgItem(dlg, IDC_XF_LIST))) {
                if (i >= (int)g_allJobs.size()) continue;
                auto j = g_allJobs[i];
                {
                    std::lock_guard<std::mutex> lk(j->m);
                    if (j->finished) continue;
                }
                j->cancel = true;
                Client* c = FindClient(j->client);
                bool byWorker = false;
                if (c) {
                    std::lock_guard<std::mutex> lk(c->mtx);
                    auto it = std::find(c->jobs.begin(), c->jobs.end(), j);
                    if (it == c->jobs.begin() && c->status == CS_ONLINE) byWorker = true; // 実行中: 通信スレッドが中止処理をする
                    else if (it != c->jobs.end()) c->jobs.erase(it);                     // 順番待ち・接続待ち: この場で取り消す
                }
                if (byWorker) { if (c->wake) SetEvent(c->wake); continue; }
                std::lock_guard<std::mutex> lk(j->m);
                j->finished = true;
                j->failed = true;
                j->status = L"取り消しました";
            }
            RefreshXfer(dlg);
            return TRUE;
        case IDC_XF_OPEN: {
            auto rows = SelectedRows(GetDlgItem(dlg, IDC_XF_LIST));
            if (rows.empty() || rows[0] >= (int)g_allJobs.size()) return TRUE;
            auto& j = g_allJobs[rows[0]];
            if (j->kind == JK_COLLECT && Exists(j->saveDir))
                ShellExecuteW(dlg, L"open", j->saveDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return TRUE;
        }
        case IDC_XF_CLEAR:
            g_allJobs.erase(std::remove_if(g_allJobs.begin(), g_allJobs.end(), [](const std::shared_ptr<XferJob>& j) {
                std::lock_guard<std::mutex> lk(j->m);
                return j->finished;
            }), g_allJobs.end());
            ListView_DeleteAllItems(GetDlgItem(dlg, IDC_XF_LIST));
            RefreshXfer(dlg);
            return TRUE;
        case IDCANCEL:
            DestroyWindow(dlg);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        KillTimer(dlg, 1);
        g_xdlg = nullptr;
        return TRUE;
    }
    return FALSE;
}

} // namespace

// ================================================================ 公開関数 (メインスレッド)
void OpenTransferWindow()
{
    if (g_xdlg) {
        ShowWindow(g_xdlg, SW_RESTORE);
        SetForegroundWindow(g_xdlg);
        RefreshXfer(g_xdlg);
        return;
    }
    g_xdlg = CreateDialogW(g_hInst, MAKEINTRESOURCEW(IDD_XFER), g_main, XferDlgProc);
    if (g_xdlg) ShowWindow(g_xdlg, SW_SHOW);
}

bool TransferIsDialogMessage(MSG* msg)
{
    return g_xdlg && IsDialogMessageW(g_xdlg, msg);
}

void OpenSendFilesDialog(const std::vector<Client*>& targets)
{
    if (targets.empty()) return;
    g_dlgTargets = targets;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_FILESEND), g_main, SendDlgProc) != IDOK) return;
    SaveConfig();

    // 送るものを一度だけ展開して、全端末で共有する
    auto items = std::make_shared<std::vector<XferItem>>();
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    for (auto& p : g_sendPaths) ExpandLocal(p, BaseName(p), *items, 0);
    SetCursor(old);
    uint64_t total = 0;
    int files = 0;
    for (auto& it : *items) { total += it.size; if (!it.dir) ++files; }
    std::wstring dest = g_cfg.sendUseManual ? g_cfg.sendManualPath : L"desktop";
    for (Client* c : targets) {
        auto j = std::make_shared<XferJob>();
        j->kind = JK_PUSH;
        j->items = items;
        j->dest = dest;
        j->overwrite = g_cfg.sendOverwrite;
        j->target = g_cfg.sendUseManual ? dest : L"(ログオン中ユーザーのデスクトップ)";
        j->totalBytes = total;
        j->totalFiles = files;
        AddJob(c, j);
    }
    OpenTransferWindow();
}

void OpenCollectDialog(const std::vector<Client*>& targets)
{
    if (targets.empty()) return;
    g_dlgTargets = targets;
    if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_COLLECT), g_main, CollectDlgProc) != IDOK) return;
    SaveConfig();
    for (Client* c : targets) {
        auto j = std::make_shared<XferJob>();
        j->kind = JK_COLLECT;
        uint8_t rnd[8];
        net::RandomBytes(rnd, sizeof(rnd));
        char hex[17];
        for (int i = 0; i < 8; ++i) sprintf_s(hex + i * 2, 3, "%02x", rnd[i]);
        j->id = hex;
        j->message = g_cfg.collectMsg;
        // 端末ごとに分ける場合は 保存先\端末名\ に保存 (同名ファイルは「名前 (2)」として残す)
        j->saveDir = g_cfg.collectDir;
        if (g_cfg.collectPerClient) j->saveDir += L"\\" + SafeName(c->e.name);
        AddJob(c, j);
    }
    OpenTransferWindow();
}

// ================================================================ クライアント更新
namespace {

// EXE のバージョン情報を読む (製品名・説明・バージョン "2.4.0")
bool ReadExeVersion(const std::wstring& path, std::wstring& product, std::wstring& desc, std::wstring& ver)
{
    DWORD dummy = 0, size = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!size) return false;
    std::vector<uint8_t> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return false;
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi) return false;
    wchar_t v[64];
    swprintf_s(v, L"%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS));
    ver = v;
    struct LangCp { WORD lang, cp; }* tr = nullptr;
    std::wstring sub = L"\\StringFileInfo\\041104b0\\";
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &len) && tr && len >= sizeof(LangCp)) {
        wchar_t t[64];
        swprintf_s(t, L"\\StringFileInfo\\%04x%04x\\", tr->lang, tr->cp);
        sub = t;
    }
    auto str = [&](const wchar_t* key) {
        wchar_t* p = nullptr;
        UINT n = 0;
        if (VerQueryValueW(buf.data(), (sub + key).c_str(), (void**)&p, &n) && p) return std::wstring(p);
        return std::wstring();
    };
    product = str(L"ProductName");
    desc = str(L"FileDescription");
    return true;
}

} // namespace

void OpenClientUpdate(const std::vector<Client*>& targets)
{
    if (targets.empty()) return;
    auto files = PickPaths(g_main, false, false, L"新しい ClientAgent.exe を選択");
    if (files.empty()) return;
    const std::wstring& path = files[0];
    std::wstring product, desc, ver;
    if (!ReadExeVersion(path, product, desc, ver) || (product != L"HamuRemote" && product != L"ClientMonitor") || desc.find(L"クライアント") == std::wstring::npos) {
        MessageBoxW(g_main, (L"選んだファイルは HamuRemote のクライアント (ClientAgent.exe) ではありません。\n\n" + path).c_str(),
                    kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa);
    uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;

    // 端末を振り分ける
    std::vector<Client*> todo;
    std::wstring same, older, newer;
    auto add = [](std::wstring& list, Client* c) { list += (list.empty() ? L"" : L", ") + c->e.name; };
    for (Client* c : targets) {
        const std::wstring& cv = c->e.version;
        if (!cv.empty() && CompareVersion(cv, ver) == 0) { add(same, c); continue; }
        if (!cv.empty() && CompareVersion(cv, ver) > 0) { add(newer, c); continue; }
        if (!cv.empty() && CompareVersion(cv, L"2.4.0") < 0) { add(older, c); continue; }
        todo.push_back(c);
    }
    std::wstring msg = L"HamuRemote クライアント バージョン " + ver + L" に更新します。\n\n";
    msg += L"更新する端末: " + std::to_wstring(todo.size()) + L" 台\n";
    if (!same.empty()) msg += L"\nすでに " + ver + L" のため飛ばす端末:\n  " + same + L"\n";
    if (!newer.empty()) msg += L"\n選んだファイルより新しいバージョンのため飛ばす端末:\n  " + newer + L"\n";
    if (!older.empty()) msg += L"\n遠隔更新に対応していない古いバージョン (2.4.0 より前) のため飛ばす端末:\n  " + older +
                               L"\n  → これらは今回だけ、リモート操作などで手動で更新してください。\n";
    if (todo.empty()) {
        MessageBoxW(g_main, (msg + L"\n更新できる端末がありません。").c_str(), kAppTitle, MB_OK | MB_ICONINFORMATION);
        return;
    }
    msg += L"\n・接続していない端末は「接続待ち」になり、電源が入って接続できた時点で更新します。\n"
           L"・更新中はサービスが入れ替わるため、その端末との接続が数秒～数十秒切れます。\n\nよろしいですか？";
    if (MessageBoxW(g_main, msg.c_str(), kAppTitle, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;

    auto items = std::make_shared<std::vector<XferItem>>();
    XferItem it;
    it.src = path;
    it.rel = L"ClientAgent.exe"; // 選んだファイル名に関係なくこの名前で送る
    it.size = size;
    items->push_back(it);
    for (Client* c : todo) {
        auto j = std::make_shared<XferJob>();
        j->kind = JK_UPDATE;
        j->items = items;
        j->dest = L"update";
        j->overwrite = true;
        j->targetVersion = ver;
        j->totalBytes = size;
        j->totalFiles = 1;
        AddJob(c, j);
    }
    OpenTransferWindow();
}

// ================================================================ 公開関数 (Worker スレッド)
bool TransferStep(Client* c, SOCKET s, bool& busy)
{
    busy = false;
    std::shared_ptr<XferJob> j;
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        while (!c->jobs.empty()) {
            bool fin;
            {
                std::lock_guard<std::mutex> lk2(c->jobs.front()->m);
                fin = c->jobs.front()->finished;
            }
            if (!fin) break;
            c->jobs.pop_front();
        }
        if (c->jobs.empty()) return true;
        j = c->jobs.front();
    }
    bool ok = j->kind == JK_COLLECT ? StepCollect(*j, s, busy) : StepPush(*j, s, busy);
    bool fin;
    {
        std::lock_guard<std::mutex> lk(j->m);
        fin = j->finished;
    }
    if (fin) {
        std::lock_guard<std::mutex> lk(c->mtx);
        if (!c->jobs.empty() && c->jobs.front() == j) c->jobs.pop_front();
        busy = !c->jobs.empty(); // 次のジョブをすぐ始める
    }
    return ok;
}

void TransferOnDisconnect(Client* c)
{
    std::shared_ptr<XferJob> j;
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        if (c->jobs.empty()) return;
        j = c->jobs.front();
    }
    {
        std::lock_guard<std::mutex> lk(j->m);
        if (j->finished) return;
    }
    if (j->kind == JK_UPDATE && j->phase == 10) {
        // 更新でサービスが入れ替わるための切断 (想定どおり)。再接続後にバージョンを確かめる
        j->sawDisconnect = true;
        SetStatus(*j, L"クライアントを更新中 (再接続待ち)");
        return;
    }
    if (j->kind == JK_PUSH || j->kind == JK_UPDATE) {
        if (j->phase > 0) {
            // クライアント側は書きかけを削除している。送信は失敗扱い (やり直しは再送信で)
            Finish(*j, true, L"通信が切れたため中断しました");
            std::lock_guard<std::mutex> lk(c->mtx);
            if (!c->jobs.empty() && c->jobs.front() == j) c->jobs.pop_front();
        }
    } else if (j->phase == 2) {
        // 受信中のファイルは最初から取り直す (クライアント側の提出内容は残っている)
        if (j->local != INVALID_HANDLE_VALUE) {
            CloseHandle(j->local);
            j->local = INVALID_HANDLE_VALUE;
            DeleteFileW(j->localPath.c_str());
        }
        std::lock_guard<std::mutex> lk(j->m);
        j->doneBytes -= std::min(j->doneBytes, j->offset);
        j->offset = 0;
        j->status = L"再接続待ち";
    } else if (j->phase == 1) {
        SetStatus(*j, L"再接続待ち (提出待ち)");
    }
}

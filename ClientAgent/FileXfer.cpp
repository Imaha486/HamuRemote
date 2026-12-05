// FileXfer.cpp - クライアント側のファイル転送
//
// ■ 受信 (コントローラ → クライアント)
//   サービス (SYSTEM) が受け取って書き込む。クライアントの画面には何も出さない。
//   ・送り先「デスクトップ」: ログオン中ユーザーのデスクトップ。そのユーザーになりすまして書き込む (所有者もそのユーザー)。
//     ログオンしていなければエラー。
//   ・送り先「絶対パス」   : ログオフ中でも書き込める (SYSTEM 権限)。
//   書き込み中は「名前.cmpart」に書き、完了したら本来の名前に変える。切断されたら書きかけは削除。
//
// ■ 提出 (クライアント → コントローラ)
//   コントローラの要求で、ログオン中ユーザーの権限の「提出ウインドウ」(/collectui) を起動する。
//   (SYSTEM 権限でファイル選択ダイアログを出すと、そこから管理者権限で何でも起動できてしまうため)
//   ウインドウとサービスは標準入出力のパイプでやりとりし、ユーザーが選んだファイルの一覧を受け取る。
//   ファイルの中身はコントローラが CMD_PULL で取りに来る (読み出しもユーザー権限で行う)。

#include "FileXfer.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <thread>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <map>

#ifdef _MSC_VER
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "wtsapi32.lib")
#endif

using namespace proto;

namespace {

// ================================================================ 共通
const uint32_t kMaxPull = 1024 * 1024;

bool SendText(SOCKET s, uint32_t cmd, const std::string& t)
{
    return net::SendFrame(s, cmd | RESP_FLAG, t.data(), (uint32_t)t.size());
}

bool SendOk(SOCKET s, uint32_t cmd, const std::wstring& detail = L"")
{
    return SendText(s, cmd, detail.empty() ? "ok" : "ok\t" + net::ToUtf8(detail));
}

bool SendErr(SOCKET s, uint32_t cmd, const std::wstring& msg)
{
    return SendText(s, cmd, "err\t" + net::ToUtf8(msg));
}

std::vector<std::wstring> SplitW(const std::wstring& s, wchar_t d)
{
    std::vector<std::wstring> r;
    size_t a = 0;
    for (;;) {
        size_t b = s.find(d, a);
        r.push_back(s.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a));
        if (b == std::wstring::npos) break;
        a = b + 1;
    }
    return r;
}

std::wstring Win32Msg(DWORD e)
{
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&buf, 0, nullptr);
    std::wstring r = buf ? buf : L"";
    if (buf) LocalFree(buf);
    while (!r.empty() && (r.back() == L'\r' || r.back() == L'\n' || r.back() == L'.' || r.back() == L'。')) r.pop_back();
    return r + L" (" + std::to_wstring(e) + L")";
}

// 相対パスを安全な形に (.. やドライブ指定、禁止文字は拒否)
bool SafeRelPath(const std::wstring& in, std::wstring& out)
{
    out.clear();
    std::wstring seg;
    auto flush = [&]() -> bool {
        if (seg.empty()) return true;
        if (seg == L"." || seg == L"..") return false;
        while (!seg.empty() && (seg.back() == L' ' || seg.back() == L'.')) seg.pop_back(); // 末尾の空白・ピリオドは Windows で扱えない
        if (seg.empty()) return false;
        if (!out.empty()) out += L'\\';
        out += seg;
        seg.clear();
        return true;
    };
    for (wchar_t c : in) {
        if (c == L'\\' || c == L'/') { if (!flush()) return false; continue; }
        if (c < 32 || wcschr(L"<>:\"|?*", c)) return false;
        seg += c;
    }
    return flush() && !out.empty();
}

// なりすまし (スコープを抜けると元に戻る)
struct Impersonate {
    bool on = false;
    explicit Impersonate(HANDLE tok) { if (tok) on = ImpersonateLoggedOnUser(tok) != FALSE; }
    ~Impersonate() { if (on) RevertToSelf(); }
};

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// "名前 (2).拡張子" のように空いている名前を探す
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

bool MakeDirs(const std::wstring& base, const std::wstring& rel)
{
    std::wstring p = base;
    for (auto& seg : SplitW(rel, L'\\')) {
        if (seg.empty()) continue;
        p += L"\\" + seg;
        if (!CreateDirectoryW(p.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return true;
}

HANDLE ConsoleUserToken()
{
    DWORD sid = WTSGetActiveConsoleSessionId();
    HANDLE tok = nullptr;
    if (sid == 0xFFFFFFFF || !WTSQueryUserToken(sid, &tok)) return nullptr;
    return tok;
}

std::map<std::wstring, std::wstring> ParseKv(const std::vector<uint8_t>& d)
{
    std::map<std::wstring, std::wstring> kv;
    for (auto& line : SplitW(net::FromUtf8(d.data(), d.size()), L'\n')) {
        size_t eq = line.find(L'=');
        if (eq != std::wstring::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return kv;
}

} // namespace

// ================================================================ クライアント自身の更新
static std::wstring UpdateDir()
{
    wchar_t b[MAX_PATH] = L"";
    ExpandEnvironmentStringsW(L"%ProgramData%\\HamuRemote\\Update", b, MAX_PATH);
    return b;
}

static void CleanupDir(const std::wstring& dir, bool removeDir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + L"\\" + fd.cFileName).c_str()); // 実行中なら消えないが次回消える
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (removeDir) RemoveDirectoryW(dir.c_str());
}

void CleanupUpdateDir()
{
    CleanupDir(UpdateDir(), false);
    // 旧名称 (ClientMonitor) 時代の更新用フォルダも片付ける
    wchar_t b[MAX_PATH] = L"";
    ExpandEnvironmentStringsW(L"%ProgramData%\\ClientMonitor", b, MAX_PATH);
    CleanupDir(std::wstring(b) + L"\\Update", true);
    RemoveDirectoryW(b);
}

bool SelfUpdateHandle(SOCKET s, uint32_t cmd)
{
    std::wstring exe = UpdateDir() + L"\\ClientAgent.exe";
    HANDLE f = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return SendErr(s, cmd, L"更新用のファイルが届いていません");
    char mz[2] = {};
    DWORD r = 0;
    ReadFile(f, mz, 2, &r, nullptr);
    CloseHandle(f);
    if (r != 2 || mz[0] != 'M' || mz[1] != 'Z') return SendErr(s, cmd, L"更新用のファイルが実行ファイルではありません");
    // インストーラは途中でこのサービスを止めるので、サービスとは切り離した別プロセスとして起動する
    std::wstring line = L"\"" + exe + L"\" /install /quiet";
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    BOOL inJob = FALSE;
    IsProcessInJob(GetCurrentProcess(), nullptr, &inJob);
    DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | (inJob ? CREATE_BREAKAWAY_FROM_JOB : 0);
    std::wstring dir = UpdateDir();
    BOOL ok = CreateProcessW(exe.c_str(), &line[0], nullptr, nullptr, FALSE, flags, nullptr, dir.c_str(), &si, &pi);
    if (!ok && inJob) { // ジョブから外せない場合はそのまま
        flags &= ~CREATE_BREAKAWAY_FROM_JOB;
        ok = CreateProcessW(exe.c_str(), &line[0], nullptr, nullptr, FALSE, flags, nullptr, dir.c_str(), &si, &pi);
    }
    if (!ok) return SendErr(s, cmd, L"更新を開始できませんでした: " + Win32Msg(GetLastError()));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return SendOk(s, cmd, L"更新を開始しました");
}

// ================================================================ 受信 (コントローラ → クライアント)
struct PushCtx {
    std::wstring base;          // 書き込み先フォルダ
    HANDLE token = nullptr;     // デスクトップ宛てのときのユーザートークン
    bool overwrite = false;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::wstring partPath, finalPath;
    bool writeFailed = false;
    DWORD writeError = 0;
    int files = 0;

    void AbortFile()
    {
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
            Impersonate im(token);
            DeleteFileW(partPath.c_str());
        }
    }
    ~PushCtx()
    {
        AbortFile();
        if (token) CloseHandle(token);
    }
};

void PushCleanup(PushCtx*& ctx)
{
    delete ctx;
    ctx = nullptr;
}

bool PushHandle(SOCKET s, uint32_t cmd, const std::vector<uint8_t>& data, PushCtx*& ctx)
{
    switch (cmd) {
    case CMD_PUSH_BEGIN: {
        PushCleanup(ctx);
        auto kv = ParseKv(data);
        std::wstring dest = kv[L"dest"];
        auto* c = new PushCtx;
        c->overwrite = kv[L"overwrite"] == L"1";
        if (dest == L"update") {
            // クライアント更新用のフォルダ (常に上書き)
            c->base = UpdateDir();
            c->overwrite = true;
            int r = SHCreateDirectoryExW(nullptr, c->base.c_str(), nullptr);
            if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS) {
                delete c;
                return SendErr(s, cmd, L"更新用フォルダを作れませんでした: " + Win32Msg((DWORD)r));
            }
        } else if (dest.empty() || dest == L"desktop") {
            c->token = ConsoleUserToken();
            if (!c->token) { delete c; return SendErr(s, cmd, L"ユーザーがログオンしていないため、デスクトップには送れません"); }
            PWSTR p = nullptr;
            if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, c->token, &p)) || !p) {
                if (p) CoTaskMemFree(p);
                delete c;
                return SendErr(s, cmd, L"デスクトップの場所を取得できませんでした");
            }
            c->base = p;
            CoTaskMemFree(p);
        } else {
            // 絶対パス (ドライブ指定 または \\サーバー\共有) のみ
            bool abs = (dest.size() >= 3 && iswalpha(dest[0]) && dest[1] == L':' && (dest[2] == L'\\' || dest[2] == L'/')) ||
                       (dest.size() >= 3 && dest[0] == L'\\' && dest[1] == L'\\');
            if (!abs) { delete c; return SendErr(s, cmd, L"送信先は C:\\folder\\ のような絶対パスで指定してください"); }
            for (auto& ch : dest) if (ch == L'/') ch = L'\\';
            while (dest.size() > 3 && dest.back() == L'\\') dest.pop_back();
            int r = SHCreateDirectoryExW(nullptr, dest.c_str(), nullptr);
            if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS) {
                delete c;
                return SendErr(s, cmd, L"送信先フォルダを作れませんでした: " + Win32Msg((DWORD)r));
            }
            c->base = dest;
        }
        ctx = c;
        return SendOk(s, cmd, c->base);
    }
    case CMD_PUSH_ENTRY: {
        if (!ctx) return SendErr(s, cmd, L"送信が開始されていません");
        ctx->AbortFile();
        auto f = SplitW(net::FromUtf8(data.data(), data.size()), L'\t');
        if (f.size() < 2) return SendErr(s, cmd, L"不正な要求です");
        std::wstring rel;
        if (!SafeRelPath(f.back(), rel)) return SendErr(s, cmd, L"使えない名前です: " + f.back());
        Impersonate im(ctx->token);
        if (f[0] == L"D") {
            if (!MakeDirs(ctx->base, rel)) return SendErr(s, cmd, L"フォルダを作れませんでした: " + rel + L" - " + Win32Msg(GetLastError()));
            return SendOk(s, cmd);
        }
        size_t slash = rel.find_last_of(L'\\');
        if (slash != std::wstring::npos && !MakeDirs(ctx->base, rel.substr(0, slash)))
            return SendErr(s, cmd, L"フォルダを作れませんでした: " + rel.substr(0, slash));
        ctx->finalPath = ctx->base + L"\\" + rel;
        ctx->partPath = ctx->finalPath + L".cmpart";
        ctx->file = CreateFileW(ctx->partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (ctx->file == INVALID_HANDLE_VALUE) return SendErr(s, cmd, L"書き込めません: " + rel + L" - " + Win32Msg(GetLastError()));
        ctx->writeFailed = false;
        return SendOk(s, cmd);
    }
    case CMD_PUSH_DATA:
        if (ctx && ctx->file != INVALID_HANDLE_VALUE && !ctx->writeFailed && !data.empty()) {
            DWORD w = 0;
            if (!WriteFile(ctx->file, data.data(), (DWORD)data.size(), &w, nullptr) || w != data.size()) {
                ctx->writeFailed = true;
                ctx->writeError = GetLastError();
            }
        }
        return true; // 応答なし
    case CMD_PUSH_CLOSE: {
        if (!ctx || ctx->file == INVALID_HANDLE_VALUE) return SendErr(s, cmd, L"ファイルが開かれていません");
        if (ctx->writeFailed) {
            DWORD e = ctx->writeError;
            ctx->AbortFile();
            return SendErr(s, cmd, L"書き込みに失敗しました: " + Win32Msg(e));
        }
        CloseHandle(ctx->file);
        ctx->file = INVALID_HANDLE_VALUE;
        Impersonate im(ctx->token);
        std::wstring target = ctx->overwrite ? ctx->finalPath : UniqueName(ctx->finalPath);
        DWORD fl = MOVEFILE_COPY_ALLOWED | (ctx->overwrite ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!MoveFileExW(ctx->partPath.c_str(), target.c_str(), fl)) {
            DWORD e = GetLastError();
            DeleteFileW(ctx->partPath.c_str());
            return SendErr(s, cmd, L"ファイルを確定できませんでした: " + Win32Msg(e));
        }
        ++ctx->files;
        return SendOk(s, cmd, target);
    }
    case CMD_PUSH_END: {
        int n = ctx ? ctx->files : 0;
        PushCleanup(ctx);
        return SendOk(s, cmd, std::to_wstring(n));
    }
    }
    return SendErr(s, cmd, L"不明な要求です");
}

// ================================================================ 提出 (クライアント → コントローラ): サービス側
namespace {

enum CollectStateKind { CO_NONE = 0, CO_WAITING, CO_READY, CO_CANCELLED, CO_CLOSED };

struct CollectEntry {
    std::wstring abs, rel;
    bool dir;
    uint64_t size;
};

struct CollectState {
    std::mutex m;
    std::string id;
    int state = CO_NONE;
    HANDLE proc = nullptr;     // 提出ウインドウのプロセス
    HANDLE inW = nullptr;      // 提出ウインドウの標準入力 (サービスが書く)
    HANDLE token = nullptr;    // ログオン中ユーザー
    std::vector<std::wstring> selected;
    std::vector<CollectEntry> entries;
    bool built = false;
    int curIndex = -1;
    HANDLE curFile = INVALID_HANDLE_VALUE;
    int generation = 0;
};
CollectState g_col;

void WriteToUi(const std::string& line)
{
    if (!g_col.inW) return;
    DWORD w = 0;
    WriteFile(g_col.inW, line.data(), (DWORD)line.size(), &w, nullptr);
}

// g_col.m をロックした状態で呼ぶ
void ResetCollectLocked(bool killUi)
{
    if (g_col.curFile != INVALID_HANDLE_VALUE) { CloseHandle(g_col.curFile); g_col.curFile = INVALID_HANDLE_VALUE; }
    g_col.curIndex = -1;
    if (g_col.inW) { CloseHandle(g_col.inW); g_col.inW = nullptr; }
    if (g_col.proc) {
        if (killUi) TerminateProcess(g_col.proc, 0);
        CloseHandle(g_col.proc);
        g_col.proc = nullptr;
    }
    if (g_col.token) { CloseHandle(g_col.token); g_col.token = nullptr; }
    g_col.selected.clear();
    g_col.entries.clear();
    g_col.built = false;
    g_col.state = CO_NONE;
    g_col.id.clear();
    ++g_col.generation;
}

// 提出ウインドウの標準出力を読む
void UiReader(HANDLE outR, int gen)
{
    std::string buf;
    char chunk[4096];
    std::vector<std::wstring> pending;
    bool inSubmit = false;
    for (;;) {
        DWORD r = 0;
        if (!ReadFile(outR, chunk, sizeof(chunk), &r, nullptr) || r == 0) break;
        buf.append(chunk, r);
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::wstring line = net::FromUtf8(buf.substr(0, nl));
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (line == L"SUBMIT") { inSubmit = true; pending.clear(); }
            else if (inSubmit && line.rfind(L"P\t", 0) == 0) pending.push_back(line.substr(2));
            else if (inSubmit && line == L"END") {
                inSubmit = false;
                std::lock_guard<std::mutex> lk(g_col.m);
                if (g_col.generation == gen && g_col.state == CO_WAITING) {
                    g_col.selected = pending;
                    g_col.state = CO_READY;
                }
            } else if (line == L"CANCEL") {
                std::lock_guard<std::mutex> lk(g_col.m);
                if (g_col.generation == gen && g_col.state == CO_WAITING) g_col.state = CO_CANCELLED;
            }
        }
    }
    CloseHandle(outR);
    std::lock_guard<std::mutex> lk(g_col.m);
    if (g_col.generation == gen && g_col.state == CO_WAITING) g_col.state = CO_CLOSED; // 提出せずに閉じられた
}

bool LaunchCollectUi(const std::wstring& msg, std::wstring& err)
{
    HANDLE tok = ConsoleUserToken();
    if (!tok) { err = L"ユーザーがログオンしていないため、提出を要求できません"; return false; }
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
    if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0)) {
        err = L"パイプを作れませんでした";
        if (inR) CloseHandle(inR);
        if (inW) CloseHandle(inW);
        CloseHandle(tok);
        return false;
    }
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);

    // 子プロセスに渡すハンドルを、この2つだけに限定する (ソケットなどを渡さない)
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attr = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
    HANDLE inherit[2] = { inR, outW };
    bool attrOk = InitializeProcThreadAttributeList(attr, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attr, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = inR;
    si.StartupInfo.hStdOutput = outW;
    si.StartupInfo.hStdError = outW;
    wchar_t desk[] = L"winsta0\\default";
    si.StartupInfo.lpDesktop = desk;
    if (attrOk) si.lpAttributeList = attr;

    void* env = nullptr;
    CreateEnvironmentBlock(&env, tok, FALSE);
    std::wstring exe = net::ExePath();
    std::wstring cmd = L"\"" + exe + L"\" /collectui";
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessAsUserW(tok, exe.c_str(), &cmd[0], nullptr, nullptr, TRUE,
                                   CREATE_UNICODE_ENVIRONMENT | (attrOk ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                   env, nullptr, (STARTUPINFOW*)&si, &pi);
    DWORD e = GetLastError();
    if (env) DestroyEnvironmentBlock(env);
    if (attrOk) DeleteProcThreadAttributeList(attr);
    CloseHandle(inR);
    CloseHandle(outW);
    if (!ok) {
        CloseHandle(inW);
        CloseHandle(outR);
        CloseHandle(tok);
        err = L"提出ウインドウを起動できませんでした: " + Win32Msg(e);
        return false;
    }
    CloseHandle(pi.hThread);
    int gen;
    {
        std::lock_guard<std::mutex> lk(g_col.m);
        g_col.proc = pi.hProcess;
        g_col.inW = inW;
        g_col.token = tok;
        g_col.state = CO_WAITING;
        gen = g_col.generation;
        // 最初の1行でメッセージを渡す (改行は \n に変換)
        std::wstring m;
        for (wchar_t c : msg) { if (c == L'\\') m += L"\\\\"; else if (c == L'\n') m += L"\\n"; else if (c != L'\r') m += c; }
        WriteToUi("MSG\t" + net::ToUtf8(m) + "\n");
    }
    std::thread(UiReader, outR, gen).detach();
    return true;
}

// 選ばれたファイル・フォルダを展開して一覧を作る (ユーザー権限で)
void AddTree(const std::wstring& abs, const std::wstring& rel, std::vector<CollectEntry>& out, int depth)
{
    if (out.size() >= 50000 || depth > 64) return;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(abs.c_str(), GetFileExInfoStandard, &fa)) return;
    if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        out.push_back(CollectEntry{ abs, rel, true, 0 });
        if (fa.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return; // ジャンクション等はたどらない
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((abs + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            AddTree(abs + L"\\" + fd.cFileName, rel + L"\\" + fd.cFileName, out, depth + 1);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    } else {
        out.push_back(CollectEntry{ abs, rel, false, ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow });
    }
}

std::wstring BaseName(std::wstring p)
{
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    size_t s = p.find_last_of(L"\\/");
    std::wstring n = s == std::wstring::npos ? p : p.substr(s + 1);
    if (n.size() == 2 && n[1] == L':') n = std::wstring(1, n[0]) + L"ドライブ"; // C:\ を丸ごと選んだ場合
    return n;
}

} // namespace

bool CollectHandle(SOCKET s, uint32_t cmd, const std::vector<uint8_t>& data)
{
    switch (cmd) {
    case CMD_COLLECT_START: {
        auto kv = ParseKv(data);
        std::wstring msg = kv[L"msg"], m;
        for (size_t i = 0; i < msg.size(); ++i) { // \n → 改行
            if (msg[i] == L'\\' && i + 1 < msg.size()) { ++i; m += msg[i] == L'n' ? L'\n' : msg[i]; }
            else m += msg[i];
        }
        {
            std::lock_guard<std::mutex> lk(g_col.m);
            ResetCollectLocked(true); // 前の提出要求は打ち切る
            g_col.id = net::ToUtf8(kv[L"id"]);
        }
        std::wstring err;
        if (!LaunchCollectUi(m, err)) return SendErr(s, cmd, err);
        return SendOk(s, cmd);
    }
    case CMD_COLLECT_POLL: {
        std::lock_guard<std::mutex> lk(g_col.m);
        switch (g_col.state) {
        case CO_WAITING:   return SendText(s, cmd, "waiting");
        case CO_CANCELLED: return SendText(s, cmd, "cancelled");
        case CO_CLOSED:    return SendText(s, cmd, "closed");
        case CO_READY: {
            if (!g_col.built) {
                Impersonate im(g_col.token);
                g_col.entries.clear();
                for (auto& p : g_col.selected) AddTree(p, BaseName(p), g_col.entries, 0);
                g_col.built = true;
            }
            std::wstring t = L"ready\n";
            for (auto& e : g_col.entries)
                t += (e.dir ? L"D\t0\t" : L"F\t" + std::to_wstring(e.size) + L"\t") + e.rel + L"\n";
            return SendText(s, cmd, net::ToUtf8(t));
        }
        default: return SendErr(s, cmd, L"提出の受付をしていません");
        }
    }
    case CMD_PULL: {
        PullReq rq{};
        if (data.size() < sizeof(rq)) return net::SendFrame(s, RESP_ERROR, nullptr, 0);
        memcpy(&rq, data.data(), sizeof(rq));
        std::lock_guard<std::mutex> lk(g_col.m);
        if (g_col.state != CO_READY || rq.index >= g_col.entries.size() || g_col.entries[rq.index].dir)
            return net::SendFrame(s, RESP_ERROR, nullptr, 0);
        if (g_col.curIndex != (int)rq.index) {
            if (g_col.curFile != INVALID_HANDLE_VALUE) CloseHandle(g_col.curFile);
            Impersonate im(g_col.token);
            g_col.curFile = CreateFileW(g_col.entries[rq.index].abs.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            g_col.curIndex = (int)rq.index;
        }
        if (g_col.curFile == INVALID_HANDLE_VALUE) return net::SendFrame(s, RESP_ERROR, nullptr, 0);
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)rq.offset;
        std::vector<uint8_t> buf(std::min(rq.maxLen, kMaxPull));
        DWORD r = 0;
        if (!SetFilePointerEx(g_col.curFile, li, nullptr, FILE_BEGIN) || !ReadFile(g_col.curFile, buf.data(), (DWORD)buf.size(), &r, nullptr))
            return net::SendFrame(s, RESP_ERROR, nullptr, 0);
        return net::SendFrame(s, cmd | RESP_FLAG, buf.data(), r);
    }
    case CMD_COLLECT_END: {
        std::string how(data.begin(), data.end());
        std::lock_guard<std::mutex> lk(g_col.m);
        if (how == "done") WriteToUi("DONE\n");
        else WriteToUi("FAIL\t" + (how.size() > 7 ? how.substr(7) : std::string()) + "\n");
        ResetCollectLocked(false); // ウインドウは結果を表示して残す
        return SendOk(s, cmd);
    }
    }
    return SendErr(s, cmd, L"不明な要求です");
}

void CollectShutdown()
{
    std::lock_guard<std::mutex> lk(g_col.m);
    ResetCollectLocked(true);
}

// ================================================================ 提出ウインドウ (ユーザー権限のプロセス)
namespace {

enum { IDU_LIST = 100, IDU_ADDFILE, IDU_ADDDIR, IDU_REMOVE, IDU_SUBMIT, IDU_CANCEL, IDU_MSG, IDU_STATE };
enum : UINT { WM_U_DONE = WM_APP + 1, WM_U_FAIL, WM_U_EOF };

HWND g_uw, g_uList, g_uState;
HFONT g_uFont, g_uBig;
std::vector<std::wstring> g_items;
std::wstring g_uMsg;
bool g_submitted = false, g_finished = false;
int g_udpi = 96;
std::wstring g_failText;

int U(int v) { return MulDiv(v, g_udpi, 96); }

void WriteOut(const std::string& s)
{
    DWORD w = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s.data(), (DWORD)s.size(), &w, nullptr);
}

void RefreshItems()
{
    SendMessageW(g_uList, LB_RESETCONTENT, 0, 0);
    for (auto& p : g_items) {
        DWORD a = GetFileAttributesW(p.c_str());
        std::wstring t = ((a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? L"[フォルダ]  " : L"") + p;
        SendMessageW(g_uList, LB_ADDSTRING, 0, (LPARAM)t.c_str());
    }
    EnableWindow(GetDlgItem(g_uw, IDU_SUBMIT), !g_items.empty() && !g_submitted);
}

void AddItem(const std::wstring& p)
{
    for (auto& x : g_items)
        if (_wcsicmp(x.c_str(), p.c_str()) == 0) return;
    g_items.push_back(p);
}

void PickItems(bool folders)
{
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD opt = 0;
    dlg->GetOptions(&opt);
    dlg->SetOptions(opt | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | (folders ? FOS_PICKFOLDERS : 0));
    dlg->SetTitle(folders ? L"提出するフォルダを選択" : L"提出するファイルを選択");
    if (SUCCEEDED(dlg->Show(g_uw))) {
        IShellItemArray* arr = nullptr;
        if (SUCCEEDED(dlg->GetResults(&arr))) {
            DWORD n = 0;
            arr->GetCount(&n);
            for (DWORD i = 0; i < n; ++i) {
                IShellItem* it = nullptr;
                if (SUCCEEDED(arr->GetItemAt(i, &it))) {
                    PWSTR p = nullptr;
                    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { AddItem(p); CoTaskMemFree(p); }
                    it->Release();
                }
            }
            arr->Release();
        }
    }
    dlg->Release();
    RefreshItems();
}

void SetState(const std::wstring& t)
{
    SetWindowTextW(g_uState, t.c_str());
}

void Layout()
{
    RECT rc;
    GetClientRect(g_uw, &rc);
    int m = U(12), w = rc.right - 2 * m, bh = U(30);
    MoveWindow(GetDlgItem(g_uw, IDU_MSG), m, m, w, U(48), TRUE);
    int listTop = m + U(54), listBottom = rc.bottom - m - bh - U(34);
    MoveWindow(g_uList, m, listTop, w, std::max(U(40), listBottom - listTop), TRUE);
    int y = listBottom + U(6);
    MoveWindow(GetDlgItem(g_uw, IDU_ADDFILE), m, y, U(130), bh, TRUE);
    MoveWindow(GetDlgItem(g_uw, IDU_ADDDIR), m + U(136), y, U(130), bh, TRUE);
    MoveWindow(GetDlgItem(g_uw, IDU_REMOVE), m + U(272), y, U(110), bh, TRUE);
    int y2 = rc.bottom - m - bh;
    MoveWindow(g_uState, m, y2 + U(6), w - U(250), bh, TRUE);
    MoveWindow(GetDlgItem(g_uw, IDU_SUBMIT), rc.right - m - U(236), y2, U(120), bh, TRUE);
    MoveWindow(GetDlgItem(g_uw, IDU_CANCEL), rc.right - m - U(110), y2, U(110), bh, TRUE);
}

void Submit()
{
    if (g_items.empty() || g_submitted) return;
    g_submitted = true;
    std::string out = "SUBMIT\n";
    for (auto& p : g_items) out += "P\t" + net::ToUtf8(p) + "\n";
    out += "END\n";
    WriteOut(out);
    for (int id : { IDU_ADDFILE, IDU_ADDDIR, IDU_REMOVE, IDU_SUBMIT }) EnableWindow(GetDlgItem(g_uw, id), FALSE);
    DragAcceptFiles(g_uw, FALSE);
    SetWindowTextW(GetDlgItem(g_uw, IDU_CANCEL), L"閉じる");
    SetState(L"送信しています... (このウインドウは閉じても送信は続きます)");
}

LRESULT CALLBACK UiProc(HWND hw, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: {
        g_uw = hw;
        auto mk = [&](const wchar_t* cls, const wchar_t* t, DWORD st, int id) {
            HWND h = CreateWindowExW(0, cls, t, WS_CHILD | WS_VISIBLE | st, 0, 0, 10, 10, hw, (HMENU)(INT_PTR)id, nullptr, nullptr);
            SendMessageW(h, WM_SETFONT, (WPARAM)g_uFont, TRUE);
            return h;
        };
        HWND msg = mk(L"STATIC", g_uMsg.c_str(), SS_LEFT, IDU_MSG);
        SendMessageW(msg, WM_SETFONT, (WPARAM)g_uBig, TRUE);
        g_uList = mk(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT | LBS_EXTENDEDSEL | WS_TABSTOP, IDU_LIST);
        mk(L"BUTTON", L"ファイルを追加...", BS_PUSHBUTTON | WS_TABSTOP, IDU_ADDFILE);
        mk(L"BUTTON", L"フォルダを追加...", BS_PUSHBUTTON | WS_TABSTOP, IDU_ADDDIR);
        mk(L"BUTTON", L"一覧から外す", BS_PUSHBUTTON | WS_TABSTOP, IDU_REMOVE);
        g_uState = mk(L"STATIC", L"ファイルやフォルダをこのウインドウにドラッグ＆ドロップしてください", SS_LEFT, IDU_STATE);
        mk(L"BUTTON", L"提出する", BS_DEFPUSHBUTTON | WS_TABSTOP, IDU_SUBMIT);
        mk(L"BUTTON", L"キャンセル", BS_PUSHBUTTON | WS_TABSTOP, IDU_CANCEL);
        DragAcceptFiles(hw, TRUE);
        RefreshItems();
        Layout();
        return 0;
    }
    case WM_SIZE:
        Layout();
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)l)->ptMinTrackSize = POINT{ U(480), U(320) };
        return 0;
    case WM_DROPFILES: {
        HDROP d = (HDROP)w;
        UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            UINT len = DragQueryFileW(d, i, nullptr, 0);
            std::wstring p(len + 1, L'\0');
            DragQueryFileW(d, i, &p[0], len + 1);
            p.resize(len);
            if (!g_submitted) AddItem(p);
        }
        DragFinish(d);
        RefreshItems();
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDU_ADDFILE: PickItems(false); break;
        case IDU_ADDDIR: PickItems(true); break;
        case IDU_REMOVE: {
            int n = (int)SendMessageW(g_uList, LB_GETSELCOUNT, 0, 0);
            if (n > 0) {
                std::vector<int> idx(n);
                SendMessageW(g_uList, LB_GETSELITEMS, n, (LPARAM)idx.data());
                std::sort(idx.rbegin(), idx.rend());
                for (int i : idx)
                    if (i >= 0 && i < (int)g_items.size()) g_items.erase(g_items.begin() + i);
                RefreshItems();
            }
            break;
        }
        case IDU_SUBMIT: Submit(); break;
        case IDU_CANCEL: SendMessageW(hw, WM_CLOSE, 0, 0); break;
        }
        return 0;
    case WM_U_DONE:
        g_finished = true;
        SetState(L"提出が完了しました。");
        MessageBoxW(hw, L"提出が完了しました。", L"ファイルの提出", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        DestroyWindow(hw);
        return 0;
    case WM_U_FAIL:
        g_finished = true;
        SetState(L"提出を完了できませんでした。");
        MessageBoxW(hw, (L"提出を完了できませんでした。\n" + g_failText).c_str(), L"ファイルの提出", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        DestroyWindow(hw);
        return 0;
    case WM_U_EOF:
        // サービス側が受付を終えた (別の要求で置き換え・中止など)
        if (!g_finished) {
            g_finished = true;
            if (!g_submitted)
                MessageBoxW(hw, L"ファイルの提出の受付は終了しました。", L"ファイルの提出", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            DestroyWindow(hw);
        }
        return 0;
    case WM_CLOSE:
        if (!g_submitted) {
            if (!g_items.empty() &&
                MessageBoxW(hw, L"提出せずに閉じますか？", L"ファイルの提出", MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
            WriteOut("CANCEL\n");
        }
        DestroyWindow(hw);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

void StdinReader(HWND hw)
{
    std::string buf;
    char chunk[1024];
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    for (;;) {
        DWORD r = 0;
        if (!ReadFile(in, chunk, sizeof(chunk), &r, nullptr) || r == 0) break;
        buf.append(chunk, r);
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (line == "DONE") PostMessageW(hw, WM_U_DONE, 0, 0);
            else if (line.rfind("FAIL", 0) == 0) {
                g_failText = net::FromUtf8(line.size() > 5 ? line.substr(5) : std::string());
                PostMessageW(hw, WM_U_FAIL, 0, 0);
            }
        }
    }
    // 送信が終わって結果が来ないまま切れた場合は、少し待ってから閉じる
    PostMessageW(hw, WM_U_EOF, 0, 0);
}

} // namespace

int RunCollectUi()
{
    typedef BOOL(WINAPI * PFN)(HANDLE);
    HMODULE u = GetModuleHandleW(L"user32.dll");
    auto fn = reinterpret_cast<PFN>(reinterpret_cast<void*>(GetProcAddress(u, "SetProcessDpiAwarenessContext")));
    if (!fn || !fn((HANDLE)-2)) SetProcessDPIAware();
    HDC dc = GetDC(nullptr);
    g_udpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    // 1行目: MSG\t<メッセージ>
    {
        std::string line;
        char ch;
        DWORD r;
        HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
        while (ReadFile(in, &ch, 1, &r, nullptr) && r == 1 && ch != '\n') line += ch;
        std::wstring m = net::FromUtf8(line.rfind("MSG\t", 0) == 0 ? line.substr(4) : std::string());
        for (size_t i = 0; i < m.size(); ++i) {
            if (m[i] == L'\\' && i + 1 < m.size()) { ++i; g_uMsg += m[i] == L'n' ? L"\r\n" : std::wstring(1, m[i]); }
            else g_uMsg += m[i];
        }
        if (g_uMsg.empty()) g_uMsg = L"提出するファイルやフォルダを、このウインドウにドラッグ＆ドロップしてください。";
    }

    LOGFONTW lf{};
    lf.lfHeight = -U(14);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Yu Gothic UI");
    g_uFont = CreateFontIndirectW(&lf);
    lf.lfHeight = -U(16);
    lf.lfWeight = FW_BOLD;
    g_uBig = CreateFontIndirectW(&lf);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = UiProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_INFORMATION);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"HamuRemoteCollectUi";
    RegisterClassExW(&wc);

    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int w = U(620), h = U(440);
    HWND hw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_ACCEPTFILES, wc.lpszClassName, L"ファイルの提出", WS_OVERLAPPEDWINDOW,
                              wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hw) return 1;
    // 管理者権限のエクスプローラーなどからのドロップも受けられるようにする
    ChangeWindowMessageFilterEx(hw, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hw, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hw, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
    ShowWindow(hw, SW_SHOWNORMAL);
    SetForegroundWindow(hw);
    std::thread(StdinReader, hw).detach();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (IsDialogMessageW(hw, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

// ================================================================ コマンド実行 (サービス側)
//   mode=system : サービス (SYSTEM) として画面なしで実行。ログオフ中も可。出力を取得
//   mode=user   : ログオン中ユーザーとして画面なしで実行。出力を取得
//   mode=userui : ログオン中ユーザーの画面で起動 (cmd /c start)。出力は取得しない
//   いずれも cmd.exe /c 経由。ジョブオブジェクトに入れて、中止・時間切れのときは子プロセスごと終了する。
namespace {

const size_t kExecMaxOutput = 1024 * 1024;

std::wstring Trim(const std::wstring& s)
{
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

struct ExecProc {
    std::mutex m;
    HANDLE proc = nullptr, job = nullptr, readerDone = nullptr;
    std::string out;
    bool truncated = false, done = false, timedOut = false, killed = false;
    DWORD exitCode = 0;
    ULONGLONG finishedAt = 0;
};

std::mutex g_execMtx;
std::map<std::string, std::shared_ptr<ExecProc>> g_execs;

void ExecReader(std::shared_ptr<ExecProc> ep, HANDLE outR)
{
    char buf[8192];
    for (;;) {
        DWORD r = 0;
        if (!ReadFile(outR, buf, sizeof(buf), &r, nullptr) || r == 0) break;
        std::lock_guard<std::mutex> lk(ep->m);
        if (ep->out.size() < kExecMaxOutput) {
            size_t n = std::min<size_t>(r, kExecMaxOutput - ep->out.size());
            ep->out.append(buf, n);
            if (n < r) ep->truncated = true;
        } else {
            ep->truncated = true;
        }
    }
    CloseHandle(outR);
    SetEvent(ep->readerDone);
}

void ExecMonitor(std::shared_ptr<ExecProc> ep, DWORD timeoutMs)
{
    DWORD w = WaitForSingleObject(ep->proc, timeoutMs ? timeoutMs : INFINITE);
    if (w == WAIT_TIMEOUT) {
        {
            std::lock_guard<std::mutex> lk(ep->m);
            ep->timedOut = true;
        }
        if (ep->job) TerminateJobObject(ep->job, 1);
        else TerminateProcess(ep->proc, 1);
        WaitForSingleObject(ep->proc, 5000);
    }
    // 出力を読み切るまで少し待つ (バックグラウンドに残った子プロセスがパイプを持っていても待ち続けない)
    WaitForSingleObject(ep->readerDone, 2000);
    std::lock_guard<std::mutex> lk(ep->m);
    GetExitCodeProcess(ep->proc, &ep->exitCode);
    ep->done = true;
    ep->finishedAt = GetTickCount64();
}

bool StartExec(const std::wstring& mode, const std::wstring& cmdText, std::wstring dir, DWORD timeoutSec, std::string& id, std::wstring& err)
{
    bool ui = mode == L"userui", asUser = mode == L"user" || ui;
    HANDLE tok = nullptr;
    if (asUser) {
        tok = ConsoleUserToken();
        if (!tok) { err = L"ユーザーがログオンしていないため、ユーザーとしては実行できません"; return false; }
    }
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE outR = nullptr, outW = nullptr;
    if (!CreatePipe(&outR, &outW, &sa, 0)) { if (tok) CloseHandle(tok); err = L"パイプを作れませんでした"; return false; }
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attr = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
    HANDLE inherit[2] = { outW, nul };
    bool attrOk = nul != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attr, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attr, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = outW;
    si.StartupInfo.hStdError = outW;
    wchar_t desk[] = L"winsta0\\default";
    if (asUser) si.StartupInfo.lpDesktop = desk;
    if (attrOk) si.lpAttributeList = attr;

    wchar_t comspec[MAX_PATH] = L"";
    if (!ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\cmd.exe", comspec, MAX_PATH)) wcscpy_s(comspec, L"C:\\Windows\\System32\\cmd.exe");
    // userui: start で起動するとアプリのウインドウは通常どおり表示される (cmd 自体は非表示)
    std::wstring line = ui ? L"\"" + std::wstring(comspec) + L"\" /d /c start \"\" " + cmdText
                           : L"\"" + std::wstring(comspec) + L"\" /d /s /c \"" + cmdText + L"\"";

    if (dir.empty()) {
        if (tok) {
            wchar_t prof[MAX_PATH];
            DWORD n = MAX_PATH;
            if (GetUserProfileDirectoryW(tok, prof, &n)) dir = prof;
        }
        if (dir.empty()) {
            wchar_t sys[MAX_PATH];
            GetSystemDirectoryW(sys, MAX_PATH);
            dir = sys;
        }
    }
    void* env = nullptr;
    if (tok) CreateEnvironmentBlock(&env, tok, FALSE);
    DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | (attrOk ? EXTENDED_STARTUPINFO_PRESENT : 0) | (ui ? 0 : CREATE_NO_WINDOW);
    PROCESS_INFORMATION pi{};
    BOOL ok = tok ? CreateProcessAsUserW(tok, comspec, &line[0], nullptr, nullptr, TRUE, flags, env, dir.c_str(), (STARTUPINFOW*)&si, &pi)
                  : CreateProcessW(comspec, &line[0], nullptr, nullptr, TRUE, flags, env, dir.c_str(), (STARTUPINFOW*)&si, &pi);
    DWORD e = GetLastError();
    if (env) DestroyEnvironmentBlock(env);
    if (attrOk) DeleteProcThreadAttributeList(attr);
    CloseHandle(outW);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (tok) CloseHandle(tok);
    if (!ok) {
        CloseHandle(outR);
        err = (e == ERROR_DIRECTORY ? L"作業フォルダが見つかりません: " + dir : L"起動できませんでした: " + Win32Msg(e));
        return false;
    }

    auto ep = std::make_shared<ExecProc>();
    ep->proc = pi.hProcess;
    ep->readerDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ui) {
        // 中止・時間切れでは子プロセスもまとめて終了させる
        ep->job = CreateJobObjectW(nullptr, nullptr);
        if (ep->job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(ep->job, JobObjectExtendedLimitInformation, &li, sizeof(li));
            if (!AssignProcessToJobObject(ep->job, pi.hProcess)) { CloseHandle(ep->job); ep->job = nullptr; }
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    uint8_t rnd[6];
    net::RandomBytes(rnd, sizeof(rnd));
    char hex[13];
    for (int i = 0; i < 6; ++i) sprintf_s(hex + i * 2, 3, "%02x", rnd[i]);
    id = hex;
    {
        std::lock_guard<std::mutex> lk(g_execMtx);
        // 結果を取りに来ないまま10分たったものは片付ける
        for (auto it = g_execs.begin(); it != g_execs.end();) {
            bool old;
            {
                std::lock_guard<std::mutex> lk2(it->second->m);
                old = it->second->done && GetTickCount64() - it->second->finishedAt > 600000;
            }
            if (old) {
                if (it->second->job) CloseHandle(it->second->job);
                CloseHandle(it->second->proc);
                CloseHandle(it->second->readerDone);
                it = g_execs.erase(it);
            } else {
                ++it;
            }
        }
        g_execs[id] = ep;
    }
    std::thread(ExecReader, ep, outR).detach();
    std::thread(ExecMonitor, ep, timeoutSec * 1000).detach();
    return true;
}

std::shared_ptr<ExecProc> FindExec(const std::string& id)
{
    std::lock_guard<std::mutex> lk(g_execMtx);
    auto it = g_execs.find(id);
    return it == g_execs.end() ? nullptr : it->second;
}

} // namespace

bool ExecHandle(SOCKET s, uint32_t cmd, const std::vector<uint8_t>& data)
{
    auto kv = ParseKv(data);
    std::string id = net::ToUtf8(kv[L"id"]);
    switch (cmd) {
    case CMD_EXEC_START: {
        std::wstring c, raw = kv[L"cmd"];
        for (size_t i = 0; i < raw.size(); ++i) { // \n → 改行 (cmd /c では & でつなぐ)
            if (raw[i] == L'\\' && i + 1 < raw.size()) { ++i; c += raw[i] == L'n' ? std::wstring(L" & ") : std::wstring(1, raw[i]); }
            else c += raw[i];
        }
        if (Trim(c).empty()) return SendErr(s, cmd, L"コマンドが空です");
        std::wstring err;
        std::string newId;
        DWORD timeout = (DWORD)std::clamp(_wtoi(kv[L"timeout"].c_str()), 0, 86400);
        if (!StartExec(kv[L"mode"], c, Trim(kv[L"dir"]), timeout, newId, err)) return SendErr(s, cmd, err);
        return SendOk(s, cmd, net::FromUtf8(newId));
    }
    case CMD_EXEC_POLL: {
        auto ep = FindExec(id);
        if (!ep) return SendErr(s, cmd, L"実行結果が見つかりません (クライアントが再起動した可能性があります)");
        size_t offset = (size_t)_wcstoui64(kv[L"offset"].c_str(), nullptr, 10);
        std::lock_guard<std::mutex> lk(ep->m);
        std::string r = "state=" + std::string(ep->done ? "done" : "running") + "\texit=" + std::to_string((long)ep->exitCode) +
                        "\tcp=" + std::to_string(GetOEMCP()) + "\ttrunc=" + (ep->truncated ? "1" : "0") +
                        "\ttimeout=" + (ep->timedOut ? "1" : "0") + "\tkilled=" + (ep->killed ? "1" : "0") + "\n";
        if (offset < ep->out.size()) r.append(ep->out, offset, std::min<size_t>(ep->out.size() - offset, 512 * 1024));
        return net::SendFrame(s, cmd | RESP_FLAG, r.data(), (uint32_t)r.size());
    }
    case CMD_EXEC_KILL: {
        auto ep = FindExec(id);
        if (ep) {
            {
                std::lock_guard<std::mutex> lk(ep->m);
                ep->killed = true;
            }
            if (ep->job) TerminateJobObject(ep->job, 1);
            else TerminateProcess(ep->proc, 1);
        }
        return SendOk(s, cmd);
    }
    case CMD_EXEC_CLOSE: {
        std::lock_guard<std::mutex> lk(g_execMtx);
        auto it = g_execs.find(id);
        if (it != g_execs.end()) {
            bool done;
            {
                std::lock_guard<std::mutex> lk2(it->second->m);
                done = it->second->done;
            }
            if (done) {
                if (it->second->job) CloseHandle(it->second->job);
                CloseHandle(it->second->proc);
                CloseHandle(it->second->readerDone);
                g_execs.erase(it);
            }
        }
        return SendOk(s, cmd);
    }
    }
    return SendErr(s, cmd, L"不明な要求です");
}

void ExecShutdown()
{
    std::lock_guard<std::mutex> lk(g_execMtx);
    for (auto& kv : g_execs)
        if (kv.second->job) TerminateJobObject(kv.second->job, 1);
}

// Shared.h - コントローラ内で共有するデータ・関数 (main.cpp / LayoutView.cpp)
#pragma once
#include "../Common/NetCommon.h"
#include <thread>
#include <mutex>
#include <atomic>
#include <deque>
#include <memory>
#include <map>

enum : UINT {
    WM_APP_UPDATE = WM_APP + 1, // lParam = Client*
    WM_APP_INFO   = WM_APP + 2, // lParam = Client*
    WM_APP_USAGE  = WM_APP + 3, // lParam = UsagePacket* (受け取った側で delete)
    WM_APP_CONSENT = WM_APP + 4, // wParam = ConsentResult, lParam = Client*  プライバシーモードの許可の結果
};

// プライバシーモードのクライアントへのリモート操作の許可 (Client::consent)
enum ConsentUi { CON_NONE = 0, CON_REQUEST, CON_WAITING, CON_GRANTED };
enum ConsentResult { CR_GRANTED = 0, CR_DENIED, CR_TIMEOUT, CR_ERROR, CR_LOST };

struct UsagePacket {
    std::wstring host, mac;   // クライアントが名乗ったコンピューター名 / MAC
    std::string text;         // CMD_USAGE の応答そのまま
};

enum ClientStatus { CS_CONNECTING = 0, CS_ONLINE, CS_OFFLINE, CS_AUTHFAIL };

// ================================================================ データ
struct Config {
    int port = proto::DEFAULT_PORT;
    std::wstring password = L"classroom";
    int columns = 6;
    int perPage = 24;
    int intervalMs = 3000;
    int quality = 50;
    int remoteIntervalMs = 250;
    int remoteQuality = 70;
    bool force = true;
    std::wstring wolAddr = L"255.255.255.255";
    int wolPort = 9;
    bool discUseHostname = false;
    int listPercent = 33; // 右側リストビューの幅 (%)
    // ファイル転送
    bool sendUseManual = false;
    std::wstring sendManualPath = L"C:\\sendfile\\";
    bool sendOverwrite = false;
    std::wstring collectDir;
    std::wstring collectMsg;
    bool collectPerClient = true;
    // コマンド実行
    std::vector<std::wstring> execHistory;
    int execMode = 0;      // 0:SYSTEM 1:ユーザー(非表示) 2:ユーザー画面で起動
    int execTimeout = 60;  // 秒 (0 = 無制限)
    std::wstring execDir;
    // ウインドウの位置・大きさ ("左,上,右,下,最大化")
    std::wstring mainPlacement, layoutPlacement;
};

struct XferJob; // Transfer.cpp
struct ExecJob; // Exec.cpp

struct ClientEntry {
    std::wstring name, host, mac;
    std::wstring version; // 最後に接続したときのクライアントのバージョン (電源オフでも表示できるよう保存)
};

struct QueuedCmd {
    uint32_t cmd;
    std::vector<uint8_t> data;
};

struct Client {
    ClientEntry e;            // メインスレッドのみが書き換える (ワーカーは開始時にコピー)
    bool selected = false;    // メインスレッドのみ
    HWND remoteWnd = nullptr; // メインスレッドのみ

    std::mutex mtx;           // 以下を保護
    HBITMAP bmp = nullptr;
    int bmpW = 0, bmpH = 0;
    std::wstring infoUser, infoHost, infoMac, infoIp, infoVersion;
    std::wstring lastError;
    std::wstring consentMsg;  // 許可を求められなかった理由 (CR_ERROR)
    std::deque<QueuedCmd> queue;
    std::deque<std::shared_ptr<XferJob>> jobs; // ファイル転送 (先頭から順に実行)
    std::deque<std::shared_ptr<ExecJob>> execJobs; // コマンド実行 (先頭から順に実行)

    std::atomic<int> status{ CS_CONNECTING };
    std::atomic<bool> visible{ false };
    std::atomic<bool> layoutVisible{ false }; // レイアウトビュー(閲覧モード)に配置されている
    std::atomic<int> layoutW{ 0 }, layoutH{ 0 };  // レイアウトビューの情報パネル用に要求する大きさ
    std::atomic<int> wantW{ 320 }, wantH{ 240 };
    std::atomic<bool> remoteActive{ false };
    std::atomic<int> remoteW{ 1280 }, remoteH{ 800 };
    std::atomic<bool> refreshNow{ false };
    std::atomic<bool> privacy{ false };     // クライアントがプライバシーモード (利用者の許可なしでは画面を見られない)
    std::atomic<int>  consent{ CON_NONE };  // ConsentUi
    std::atomic<bool> consentEnd{ false };  // リモート操作を終えたので許可を返す
    std::atomic<bool> stop{ false };
    std::atomic<SOCKET> sock{ INVALID_SOCKET };
    HANDLE wake = nullptr;
    std::thread th;

    ~Client()
    {
        if (bmp) DeleteObject(bmp);
        if (wake) CloseHandle(wake);
    }
};

// ---- main.cpp が持つもの
extern HINSTANCE g_hInst;
extern HWND g_main;
extern HFONT g_font, g_fontBold;
extern int g_dpi;
extern Config g_cfg;
extern std::vector<std::unique_ptr<Client>> g_clients;
extern const wchar_t* kAppTitle;

int S(int v);
std::wstring Trim(const std::wstring& s);
std::vector<std::wstring> Split(const std::wstring& s, const wchar_t* delims);
std::wstring GetDlgText(HWND dlg, int id);
std::wstring NormMac(const std::wstring& s);
bool NaturalLess(const std::wstring& a, const std::wstring& b);
void DrawFitBitmap(HDC hdc, const RECT& box, HBITMAP bmp, int bw, int bh, RECT* outRect);
void OpenRemote(Client* c);
bool ScreenHidden(const Client* c); // プライバシーモードで、利用者の許可を得ていない (画面を表示しない)
Client* FindClient(Client* p);
std::vector<Client*> SelectedClients();
int CompareVersion(const std::wstring& a, const std::wstring& b); // a<b:-1 a==b:0 a>b:1
std::wstring LatestKnownVersion();                                // 登録端末の中で一番新しいバージョン
bool IsOutdated(const Client* c);                                 // 一番新しいバージョンより古い
void SaveConfig();
void OnLayoutWindowState(bool open); // レイアウトボタンの押し込み表示

// ツールバー (ウインドウ幅に合わせて折り返す)
struct TbItem {
    HWND hwnd;
    int width;        // 96dpi 基準の幅
    bool groupStart;  // ここから新しいまとまり (折り返しはまとまり単位)
};
int WrapToolbar(const std::vector<TbItem>& items, int clientWidth); // 戻り値: ツールバーの高さ
std::wstring GetPlacementText(HWND hw);
bool ApplyPlacementText(HWND hw, const std::wstring& text, int& showCmd); // 画面外なら false

// ---- LayoutView.cpp が持つもの
void OpenLayoutView();
void CloseLayoutView();
HWND LayoutWindow();                                   // 開いていなければ nullptr
void LayoutOnClientUpdated(Client* c);                // 端末の状態・画面が更新された
void LayoutOnClientsChanged();                        // 端末の追加・削除・編集
bool LayoutDropClients(const std::vector<Client*>& list, POINT screenPt); // メイン一覧からのドロップ

// ---- Usage.cpp が持つもの (利用時間)
void UsageLoad();
void UsageMerge(const UsagePacket& p);   // メインスレッドで呼ぶ
void UsageSaveIfDirty(bool force);
void OpenUsageWindow(HWND owner);
bool UsageIsDialogMessage(MSG* msg);
// 端末ごとの「操作あり」秒数 (first=今日, second=今月)
void UsageActiveTotals(std::map<const Client*, std::pair<uint64_t, uint64_t>>& out);    // 利用時間ウインドウのキー操作用

// ---- Transfer.cpp が持つもの (ファイル転送)
void OpenSendFilesDialog(const std::vector<Client*>& targets);
void OpenCollectDialog(const std::vector<Client*>& targets);
void OpenTransferWindow();
bool TransferIsDialogMessage(MSG* msg);
bool TransferStep(Client* c, SOCKET s, bool& busy); // 通信スレッドから。false = 通信エラー
void TransferOnDisconnect(Client* c);               // 通信スレッドから

// ---- クライアント更新 (Transfer.cpp)
void OpenClientUpdate(const std::vector<Client*>& targets);

// ---- Exec.cpp が持つもの (コマンド実行)
void OpenExecDialog(const std::vector<Client*>& targets);
void OpenExecResultWindow();
bool ExecIsDialogMessage(MSG* msg);
bool ExecStep(Client* c, SOCKET s, bool& busy);     // 通信スレッドから
void ExecOnDisconnect(Client* c);                   // 通信スレッドから

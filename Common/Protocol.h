// Protocol.h - コントローラ / クライアント 共通プロトコル定義
#pragma once
#include <cstdint>

namespace proto {

constexpr uint32_t MAGIC        = 0x31534D43; // "CMS1"
constexpr uint16_t DEFAULT_PORT = 50631;
constexpr uint32_t RESP_FLAG    = 0x80000000u; // 応答フレームの cmd に付与
constexpr uint32_t RESP_ERROR   = 0xFFFFFFFFu; // エラー応答

enum Cmd : uint32_t {
    CMD_PING    = 1, // 応答あり (空)
    CMD_INFO    = 2, // 応答あり (UTF-8 "key=value\n" 形式)
    CMD_SCREEN  = 3, // 応答あり (ScreenRespHdr + JPEG)
    CMD_MOUSE   = 4, // 応答なし
    CMD_KEY     = 5, // 応答なし
    CMD_POWER   = 6, // 応答あり (空) → その後クライアントが電源操作
    CMD_MESSAGE = 7, // 応答あり (空) ペイロードは UTF-8 文字列
    CMD_SAS     = 8, // 応答あり (空) Ctrl+Alt+Del を発生させる
    CMD_USAGE   = 9, // 応答あり (UTF-8 テキスト) 起動以降の利用時間の累計
    CMD_IDLE    = 100, // 内部用 (サービス→画面ヘルパー): 無操作時間 uint32 ミリ秒

    // ---- ファイル送信 (コントローラ → クライアント)  応答は UTF-8 "ok[\t詳細]" / "err\t理由"
    CMD_PUSH_BEGIN = 20, // "dest=desktop" または "dest=<絶対パス>" / "overwrite=0|1"
    CMD_PUSH_ENTRY = 21, // "D\t相対パス" (フォルダ) / "F\tサイズ\t相対パス" (ファイルを開く)
    CMD_PUSH_DATA  = 22, // 応答なし: 開いているファイルへ追記
    CMD_PUSH_CLOSE = 23, // ファイルを閉じて確定
    CMD_PUSH_END   = 24, // 送信終了 (書きかけがあれば破棄)

    // ---- ファイル提出 (クライアント → コントローラ)
    CMD_COLLECT_START = 30, // "id=..\nmsg=.." 提出ウインドウを表示
    CMD_COLLECT_POLL  = 31, // 応答 "waiting" / "cancelled" / "closed" / "ready\n" + 一覧 / "err\t.."
    CMD_PULL          = 32, // PullReq → 応答はファイルの中身 (RESP_ERROR なら失敗)
    CMD_COLLECT_END   = 33, // "done" / "cancel" 提出の受付を終える

    // ---- コマンド実行
    CMD_EXEC_START = 40, // "mode=system|user|userui\ndir=..\ntimeout=秒\ncmd=.." → "ok\tID" / "err\t理由"
    CMD_EXEC_POLL  = 41, // "id=..\noffset=N" → "state=..\texit=..\tcp=..\t...\n" + 出力 (offset 以降の生バイト)
    CMD_EXEC_KILL  = 42, // "id=.." 中止 (子プロセスも含めて終了)
    CMD_EXEC_CLOSE = 43, // "id=.." 結果を受け取り終えたので破棄

    // ---- クライアント自身の更新
    //   CMD_PUSH_BEGIN の dest=update で更新用フォルダ (%ProgramData%\HamuRemote\Update) に ClientAgent.exe を送ってから
    CMD_SELF_UPDATE = 50, // 更新用フォルダの ClientAgent.exe /install /quiet を、サービスと切り離して起動

    // ---- プライバシーモード (ClientAgent.ini の PrivacyMode=1)
    //   画面取得・マウス・キー・Ctrl+Alt+Del は、クライアント利用者の許可を得た接続でだけ受け付ける
    CMD_CONSENT_REQUEST = 60, // "from=<コントローラPC名>" → "granted" (許可不要/サインイン前) / "asked" / "err\t理由"
    CMD_CONSENT_POLL    = 61, // → "waiting" / "granted" / "denied" / "timeout" / "none"
    CMD_CONSENT_END     = 62, // リモート操作を終えた → "ok"

    // ---- 内部用 (サービス → 画面ヘルパー)  ペイロード先頭は uint32 の許可ID
    CMD_H_CONSENT_ASK   = 110, // + uint32 タイムアウト秒 + UTF-8 要求元 → 応答 (空)。確認メッセージを表示
    CMD_H_CONSENT_STATE = 111, // → uint8 ConsentState
    CMD_H_CONSENT_END   = 112, // → 応答 (空)。「リモート操作中」表示を閉じる
};

// ---- 自動検索 (UDP ブロードキャスト)  ポート = TCPポート + 1
constexpr uint32_t DISC_MAGIC = 0x31444D43; // "CMD1"
constexpr uint8_t  DISC_REQUEST = 1;
constexpr uint8_t  DISC_REPLY   = 2;
// ※旧名称 ClientMonitor 時代の値のまま (変えると稼働中のクライアントと通信できなくなるため)
constexpr const char* AUTH_TAG_TCP  = "ClientMonitor-v1";
constexpr const char* AUTH_TAG_DISC = "ClientMonitor-disc-v1"; // 検索応答用 (TCP認証とは別物にする)

inline bool CmdHasReply(uint32_t c) { return c != CMD_MOUSE && c != CMD_KEY && c != CMD_PUSH_DATA; }

enum MouseAction : uint8_t { MA_MOVE = 1, MA_DOWN = 2, MA_UP = 3, MA_WHEEL = 4 };
enum MouseButton : uint8_t { BTN_LEFT = 0, BTN_RIGHT = 1, BTN_MIDDLE = 2 };
enum ConsentState : uint8_t { CONSENT_NONE = 0, CONSENT_WAITING = 1, CONSENT_GRANTED = 2, CONSENT_DENIED = 3, CONSENT_TIMEOUT = 4, CONSENT_REVOKED = 5 };
enum PowerAction : uint8_t { PA_SHUTDOWN = 1, PA_REBOOT = 2, PA_LOGOFF = 3 };

#pragma pack(push, 1)
struct FrameHdr {
    uint32_t magic;
    uint32_t cmd;
    uint32_t len;
};
struct ScreenReq {
    uint16_t maxW, maxH; // 0 = 等倍
    uint8_t  quality;    // JPEG 品質 1-100
    uint8_t  reserved[3];
};
struct ScreenRespHdr {
    uint16_t fullW, fullH; // クライアントPCの仮想デスクトップ全体サイズ
    uint16_t imgW, imgH;   // 送られてくる画像サイズ
};
struct MouseReq {
    uint8_t  action;
    uint8_t  button;
    int16_t  wheel;
    uint16_t x, y; // 仮想デスクトップに対する正規化座標 0-65535
};
struct KeyReq {
    uint16_t vk;
    uint16_t scan;
    uint8_t  flags; // bit0: keyup, bit1: extended
    uint8_t  reserved;
};
struct PullReq {
    uint32_t index;   // CMD_COLLECT_POLL で返した一覧の番号
    uint32_t maxLen;  // 最大読み出しバイト数
    uint64_t offset;
};
struct PowerReq {
    uint8_t action;
    uint8_t force;
};
struct DiscReq {
    uint32_t magic;
    uint8_t  type;
    uint8_t  reserved[3];
    uint8_t  nonce[32];
};
struct DiscReplyHdr {   // この後ろに UTF-8 の "key=value\n" 情報が続く
    uint32_t magic;
    uint8_t  type;
    uint8_t  reserved;
    uint16_t tcpPort;
    uint8_t  auth[32];  // HMAC(password, nonce, AUTH_TAG_DISC) : パスワード一致の確認用
};
#pragma pack(pop)

} // namespace proto

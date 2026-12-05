// FileXfer.h - クライアント側のファイル転送 (受信 / 提出) とコマンド実行
#pragma once
#include "../Common/NetCommon.h"

struct PushCtx;

// サービス (TCP 接続ごと): ファイル受信。戻り値 false = 送信失敗で切断
bool PushHandle(SOCKET s, uint32_t cmd, const std::vector<uint8_t>& data, PushCtx*& ctx);
void PushCleanup(PushCtx*& ctx); // 接続終了時 (書きかけのファイルを削除)

// サービス: ファイル提出の受付 (端末で同時に1件)
bool CollectHandle(SOCKET s, uint32_t cmd, const std::vector<uint8_t>& data);
void CollectShutdown();

// サービス: クライアント自身の更新
bool SelfUpdateHandle(SOCKET s, uint32_t cmd);
void CleanupUpdateDir();

// サービス: コマンド実行
bool ExecHandle(SOCKET s, uint32_t cmd, const std::vector<uint8_t>& data);
void ExecShutdown();

// 提出ウインドウ (ClientAgent.exe /collectui としてログオン中ユーザーの権限で起動される)
int RunCollectUi();

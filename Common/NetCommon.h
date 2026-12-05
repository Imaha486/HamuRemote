// NetCommon.h - 共通ユーティリティ (ソケット送受信・認証・文字コード・INI)
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>
#include "Protocol.h"

// 最小限の COM スマートポインタ
template <class T>
struct CPtr {
    T* p = nullptr;
    CPtr() = default;
    CPtr(const CPtr&) = delete;
    CPtr& operator=(const CPtr&) = delete;
    ~CPtr() { if (p) p->Release(); }
    T** operator&() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
};

namespace net {

bool SendAll(SOCKET s, const void* p, size_t n);
bool RecvAll(SOCKET s, void* p, size_t n);
bool SendFrame(SOCKET s, uint32_t cmd, const void* data, uint32_t len);
bool RecvFrame(SOCKET s, uint32_t& cmd, std::vector<uint8_t>& data, uint32_t maxLen = 64u * 1024u * 1024u);
void SetRecvTimeout(SOCKET s, DWORD ms);
void SetSendTimeout(SOCKET s, DWORD ms);

bool RandomBytes(void* p, size_t n);
// HMAC-SHA256( "CM:" + password , nonce || tag )  用途ごとに tag を変える
bool ComputeAuth(const std::wstring& password, const uint8_t nonce[32], uint8_t out[32],
                 const char* tag = proto::AUTH_TAG_TCP);
bool ConstTimeEqual(const uint8_t* a, const uint8_t* b, size_t n);

std::string  ToUtf8(const std::wstring& w);
std::wstring FromUtf8(const std::string& s);
std::wstring FromUtf8(const uint8_t* p, size_t n);

// INI を UTF-16LE(BOM付き) で作成しておく (日本語をそのまま保存するため)
void EnsureUnicodeIni(const std::wstring& path);
std::wstring IniGetStr(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, const wchar_t* def);
int  IniGetInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def);
void IniSetStr(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, const std::wstring& v);
void IniSetInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int v);

std::wstring ExePath();
std::wstring ExeDir();

} // namespace net

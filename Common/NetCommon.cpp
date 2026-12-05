// NetCommon.cpp
#include "NetCommon.h"
#include <bcrypt.h>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

namespace net {

bool SendAll(SOCKET s, const void* p, size_t n)
{
    const char* c = static_cast<const char*>(p);
    while (n > 0) {
        int chunk = (int)(n > 0x100000 ? 0x100000 : n);
        int r = send(s, c, chunk, 0);
        if (r <= 0) return false;
        c += r;
        n -= (size_t)r;
    }
    return true;
}

bool RecvAll(SOCKET s, void* p, size_t n)
{
    char* c = static_cast<char*>(p);
    while (n > 0) {
        int chunk = (int)(n > 0x100000 ? 0x100000 : n);
        int r = recv(s, c, chunk, 0);
        if (r <= 0) return false;
        c += r;
        n -= (size_t)r;
    }
    return true;
}

bool SendFrame(SOCKET s, uint32_t cmd, const void* data, uint32_t len)
{
    std::vector<uint8_t> buf(sizeof(proto::FrameHdr) + len);
    proto::FrameHdr h{ proto::MAGIC, cmd, len };
    memcpy(buf.data(), &h, sizeof(h));
    if (len) memcpy(buf.data() + sizeof(h), data, len);
    return SendAll(s, buf.data(), buf.size());
}

bool RecvFrame(SOCKET s, uint32_t& cmd, std::vector<uint8_t>& data, uint32_t maxLen)
{
    proto::FrameHdr h{};
    if (!RecvAll(s, &h, sizeof(h))) return false;
    if (h.magic != proto::MAGIC || h.len > maxLen) return false;
    cmd = h.cmd;
    data.resize(h.len);
    if (h.len && !RecvAll(s, data.data(), h.len)) return false;
    return true;
}

void SetRecvTimeout(SOCKET s, DWORD ms)
{
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&ms, sizeof(ms));
}

void SetSendTimeout(SOCKET s, DWORD ms)
{
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&ms, sizeof(ms));
}

bool RandomBytes(void* p, size_t n)
{
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, (PUCHAR)p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool ComputeAuth(const std::wstring& password, const uint8_t nonce[32], uint8_t out[32], const char* tag)
{
    std::string key = "CM:" + ToUtf8(password);
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG)))
        return false;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, (PUCHAR)key.data(), (ULONG)key.size(), 0))) {
        if (BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)nonce, 32, 0)) &&
            BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)tag, (ULONG)strlen(tag), 0)) &&
            BCRYPT_SUCCESS(BCryptFinishHash(h, out, 32, 0)))
            ok = true;
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool ConstTimeEqual(const uint8_t* a, const uint8_t* b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; ++i) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

std::string ToUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring FromUtf8(const uint8_t* p, size_t len)
{
    if (!len) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char*)p, (int)len, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, (const char*)p, (int)len, &w[0], n);
    return w;
}

std::wstring FromUtf8(const std::string& s)
{
    return FromUtf8((const uint8_t*)s.data(), s.size());
}

void EnsureUnicodeIni(const std::wstring& path)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const BYTE bom[2] = { 0xFF, 0xFE };
    DWORD w = 0;
    WriteFile(h, bom, 2, &w, nullptr);
    CloseHandle(h);
}

std::wstring IniGetStr(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, const wchar_t* def)
{
    std::vector<wchar_t> buf(2048);
    GetPrivateProfileStringW(sec, key, def, buf.data(), (DWORD)buf.size(), ini.c_str());
    return buf.data();
}

int IniGetInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def)
{
    return (int)GetPrivateProfileIntW(sec, key, def, ini.c_str());
}

void IniSetStr(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, const std::wstring& v)
{
    WritePrivateProfileStringW(sec, key, v.c_str(), ini.c_str());
}

void IniSetInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int v)
{
    IniSetStr(ini, sec, key, std::to_wstring(v));
}

std::wstring ExePath()
{
    std::vector<wchar_t> buf(32768);
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
    return std::wstring(buf.data(), n);
}

std::wstring ExeDir()
{
    std::wstring p = ExePath();
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

} // namespace net

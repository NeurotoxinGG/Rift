#include "Rift/Lib/Natives/Support.h"

#include <chrono>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <sddl.h>

namespace Rift::Runtime {

// Natives of the smaller modules: java.prefs, java.rmi, jdk.net and jdk.security.auth.

namespace {

Array* Longs(VmThread& t, std::initializer_list<i64> values) {
    Vm& vm = V(t);
    auto* a = static_cast<Array*>(vm.NewArray(t, vm.ArrayClass(vm.PrimitiveClass(BasicType::Long)), i32(values.size())));
    if (a)
        std::copy(values.begin(), values.end(), a->Elements<i64>());
    return a;
}

Array* Bytes(VmThread& t, const void* data, usize n) {
    Vm& vm = V(t);
    auto* a = static_cast<Array*>(vm.NewArray(t, vm.wk.byteArray, i32(n)));
    if (a)
        std::memcpy(a->Data(), data, n);
    return a;
}

// A null terminated name the class library passes as bytes.
std::string Name(Object* bytes) {
    auto* a = static_cast<Array*>(bytes);
    if (!a)
        return {};
    std::string s(reinterpret_cast<const char*>(a->Data()), usize(a->length));
    if (usize z = s.find('\0'); z != std::string::npos)
        s.resize(z);
    return s;
}

HKEY Key(const u64* a) { return reinterpret_cast<HKEY>(a[0]); }

// java.util.prefs.WindowsPreferences: the registry under HKEY_CURRENT_USER and HKEY_LOCAL_MACHINE.

u64 RegOpen(VmThread& t, const u64* a) {
    HKEY out = nullptr;
    LONG rc = RegOpenKeyExA(Key(a), Name(ArgRef(a, 1)).c_str(), 0, REGSAM(ArgInt(a, 2)), &out);
    return Ret(Longs(t, {reinterpret_cast<i64>(out), rc}));
}

u64 RegClose(VmThread&, const u64* a) { return RetInt(RegCloseKey(Key(a))); }

u64 RegCreate(VmThread& t, const u64* a) {
    HKEY out = nullptr;
    DWORD disposition = 0;
    LONG rc = RegCreateKeyExA(Key(a), Name(ArgRef(a, 1)).c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_READ,
                              nullptr, &out, &disposition);
    return Ret(Longs(t, {reinterpret_cast<i64>(out), rc, i64(disposition)}));
}

u64 RegDelete(VmThread&, const u64* a) { return RetInt(RegDeleteKeyA(Key(a), Name(ArgRef(a, 1)).c_str())); }
u64 RegFlush(VmThread&, const u64* a) { return RetInt(RegFlushKey(Key(a))); }

u64 RegQueryValue(VmThread& t, const u64* a) {
    std::string name = Name(ArgRef(a, 1));
    DWORD type = 0, size = 0;
    if (RegQueryValueExA(Key(a), name.c_str(), nullptr, &type, nullptr, &size) != ERROR_SUCCESS || type != REG_SZ)
        return 0;
    std::vector<u8> data(size + 1, 0);
    if (RegQueryValueExA(Key(a), name.c_str(), nullptr, &type, data.data(), &size) != ERROR_SUCCESS)
        return 0;
    data.resize(size);
    if (data.empty() || data.back() != 0)
        data.push_back(0);
    return Ret(Bytes(t, data.data(), data.size()));
}

u64 RegSetValue(VmThread&, const u64* a) {
    auto* data = static_cast<Array*>(ArgRef(a, 2));
    if (!data)
        return RetInt(ERROR_INVALID_PARAMETER);
    return RetInt(RegSetValueExA(Key(a), Name(ArgRef(a, 1)).c_str(), 0, REG_SZ, data->Data(), DWORD(data->length)));
}

u64 RegDeleteValue(VmThread&, const u64* a) { return RetInt(RegDeleteValueA(Key(a), Name(ArgRef(a, 1)).c_str())); }

// The subkey count, error code, value count, and longest subkey and value names.
u64 RegQueryInfo(VmThread& t, const u64* a) {
    DWORD subKeys = 0, maxSubKey = 0, values = 0, maxValueName = 0;
    LONG rc = RegQueryInfoKeyA(Key(a), nullptr, nullptr, nullptr, &subKeys, &maxSubKey, nullptr, &values, &maxValueName,
                               nullptr, nullptr, nullptr);
    return Ret(Longs(t, {i64(subKeys), rc, i64(values), i64(maxSubKey), i64(maxValueName)}));
}

u64 RegEnumKey(VmThread& t, const u64* a) {
    DWORD size = DWORD(ArgInt(a, 2)) + 1;
    std::vector<char> name(size, 0);
    if (RegEnumKeyExA(Key(a), DWORD(ArgInt(a, 1)), name.data(), &size, nullptr, nullptr, nullptr, nullptr) !=
        ERROR_SUCCESS)
        return 0;
    return Ret(Bytes(t, name.data(), size + 1));
}

u64 RegEnumValue(VmThread& t, const u64* a) {
    DWORD size = DWORD(ArgInt(a, 2)) + 1;
    std::vector<char> name(size, 0);
    if (RegEnumValueA(Key(a), DWORD(ArgInt(a, 1)), name.data(), &size, nullptr, nullptr, nullptr, nullptr) !=
        ERROR_SUCCESS)
        return 0;
    return Ret(Bytes(t, name.data(), size + 1));
}

// sun.rmi.transport.GC.maxObjectInspectionAge: milliseconds since the collector last ran.
u64 MaxObjectInspectionAge(VmThread& t, const u64*) {
    i64 last = V(t).GetHeap().LastCollection();
    if (!last)
        return RetLong(i64(GetTickCount64()));
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    auto since = now - std::chrono::steady_clock::duration(last);
    return RetLong(std::chrono::duration_cast<std::chrono::milliseconds>(since).count());
}

// jdk.net.WindowsSocketOptions.

u64 SocketError(VmThread& t, std::string_view what) {
    return Throw(t, "java/net/SocketException", std::format("{} failed: error {}", what, WSAGetLastError()));
}

u64 SetIntOption(VmThread& t, i32 fd, int level, int name, int value, std::string_view what) {
    if (setsockopt(SOCKET(fd), level, name, reinterpret_cast<const char*>(&value), sizeof(value)) != 0)
        return SocketError(t, what);
    return 0;
}

bool GetIntOption(VmThread& t, i32 fd, int level, int name, int& value, std::string_view what) {
    int len = sizeof(value);
    value = 0;
    if (getsockopt(SOCKET(fd), level, name, reinterpret_cast<char*>(&value), &len) != 0) {
        SocketError(t, what);
        return false;
    }
    return true;
}

u64 SetDontFragment(VmThread& t, const u64* a) {
    bool on = a[1] & 1, v6 = a[2] & 1;
    return v6 ? SetIntOption(t, ArgInt(a, 0), IPPROTO_IPV6, IPV6_DONTFRAG, on, "setsockopt IPV6_DONTFRAG")
              : SetIntOption(t, ArgInt(a, 0), IPPROTO_IP, IP_DONTFRAGMENT, on, "setsockopt IP_DONTFRAGMENT");
}

u64 GetDontFragment(VmThread& t, const u64* a) {
    int v = 0;
    bool v6 = a[1] & 1;
    bool ok = v6 ? GetIntOption(t, ArgInt(a, 0), IPPROTO_IPV6, IPV6_DONTFRAG, v, "getsockopt IPV6_DONTFRAG")
                 : GetIntOption(t, ArgInt(a, 0), IPPROTO_IP, IP_DONTFRAGMENT, v, "getsockopt IP_DONTFRAGMENT");
    return ok && v != 0;
}

template <int Name> u64 SetTcp(VmThread& t, const u64* a) {
    return SetIntOption(t, ArgInt(a, 0), IPPROTO_TCP, Name, ArgInt(a, 1), "setsockopt");
}

template <int Name> u64 GetTcp(VmThread& t, const u64* a) {
    int v;
    return GetIntOption(t, ArgInt(a, 0), IPPROTO_TCP, Name, v, "getsockopt") ? RetInt(v) : 0;
}

u64 True(VmThread&, const u64*) { return 1; }

// com.sun.security.auth.module.NTSystem: the user, domain and groups of the process's token.

std::string SidString(PSID sid) {
    LPSTR s = nullptr;
    if (!ConvertSidToStringSidA(sid, &s))
        return {};
    std::string r = s;
    LocalFree(s);
    return r;
}

std::vector<u8> TokenInfo(HANDLE token, TOKEN_INFORMATION_CLASS cls) {
    DWORD size = 0;
    GetTokenInformation(token, cls, nullptr, 0, &size);
    std::vector<u8> buf(size);
    if (!size || !GetTokenInformation(token, cls, buf.data(), size, &size))
        buf.clear();
    return buf;
}

u64 NtGetCurrent(VmThread& t, const u64* a) {
    Object* self = ArgRef(a, 0);
    RootScope roots(t);
    roots(self);
    HANDLE token;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_READ, TRUE, &token) &&
        !OpenProcessToken(GetCurrentProcess(), TOKEN_READ, &token))
        return 0;
    std::vector<u8> user = TokenInfo(token, TokenUser), primary = TokenInfo(token, TokenPrimaryGroup),
                    groups = TokenInfo(token, TokenGroups);
    CloseHandle(token);
    if (user.empty())
        return 0;
    PSID userSid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
    char name[256], domain[256];
    DWORD nameLen = sizeof(name), domainLen = sizeof(domain);
    SID_NAME_USE use;
    std::string userName, domainName;
    if (LookupAccountSidA(nullptr, userSid, name, &nameLen, domain, &domainLen, &use)) {
        userName = name;
        domainName = domain;
    }
    // The domain's SID is the user's without its final relative identifier.
    std::string userSidText = SidString(userSid), domainSidText = userSidText;
    if (usize dash = domainSidText.rfind('-'); dash != std::string::npos)
        domainSidText.resize(dash);
    constexpr std::string_view N = "com/sun/security/auth/module/NTSystem";
    Object* s = Str(t, userName);
    self->At<Object*>(Off(t, N, "userName")) = s;
    s = Str(t, domainName);
    self->At<Object*>(Off(t, N, "domain")) = s;
    s = Str(t, domainSidText);
    self->At<Object*>(Off(t, N, "domainSID")) = s;
    s = Str(t, userSidText);
    self->At<Object*>(Off(t, N, "userSID")) = s;
    if (!primary.empty()) {
        s = Str(t, SidString(reinterpret_cast<TOKEN_PRIMARY_GROUP*>(primary.data())->PrimaryGroup));
        self->At<Object*>(Off(t, N, "primaryGroupID")) = s;
    }
    std::vector<std::string> ids;
    if (!groups.empty()) {
        auto* g = reinterpret_cast<TOKEN_GROUPS*>(groups.data());
        for (DWORD i = 0; i < g->GroupCount; ++i)
            ids.push_back(SidString(g->Groups[i].Sid));
    }
    Array* list = StringArray(t, ids);
    self->At<Object*>(Off(t, N, "groupIDs")) = list;
    return 0;
}

// An impersonation token of the process's own, for the caller to impersonate with.
u64 NtImpersonationToken(VmThread&, const u64*) {
    HANDLE token, dup = nullptr;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_DUPLICATE, TRUE, &token) &&
        !OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &token))
        return 0;
    DuplicateToken(token, SecurityImpersonation, &dup);
    CloseHandle(token);
    return RetLong(reinterpret_cast<i64>(dup));
}

} // namespace

void RegisterModuleNatives(Natives& n) {
    constexpr std::string_view P = "java/util/prefs/WindowsPreferences";
    n.Register(P, "WindowsRegOpenKey", "(J[BI)[J", RegOpen);
    n.Register(P, "WindowsRegCloseKey", "(J)I", RegClose);
    n.Register(P, "WindowsRegCreateKeyEx", "(J[B)[J", RegCreate);
    n.Register(P, "WindowsRegDeleteKey", "(J[B)I", RegDelete);
    n.Register(P, "WindowsRegFlushKey", "(J)I", RegFlush);
    n.Register(P, "WindowsRegQueryValueEx", "(J[B)[B", RegQueryValue);
    n.Register(P, "WindowsRegSetValueEx", "(J[B[B)I", RegSetValue);
    n.Register(P, "WindowsRegDeleteValue", "(J[B)I", RegDeleteValue);
    n.Register(P, "WindowsRegQueryInfoKey", "(J)[J", RegQueryInfo);
    n.Register(P, "WindowsRegEnumKeyEx", "(JII)[B", RegEnumKey);
    n.Register(P, "WindowsRegEnumValue", "(JII)[B", RegEnumValue);
    n.Register("sun/rmi/transport/GC", "maxObjectInspectionAge", "()J", MaxObjectInspectionAge);
    constexpr std::string_view W = "jdk/net/WindowsSocketOptions";
    n.Register(W, "keepAliveOptionsSupported0", "()Z", True);
    n.Register(W, "setIpDontFragment0", "(IZZ)V", SetDontFragment);
    n.Register(W, "getIpDontFragment0", "(IZ)Z", GetDontFragment);
    n.Register(W, "setTcpKeepAliveProbes0", "(II)V", SetTcp<TCP_KEEPCNT>);
    n.Register(W, "getTcpKeepAliveProbes0", "(I)I", GetTcp<TCP_KEEPCNT>);
    n.Register(W, "setTcpKeepAliveTime0", "(II)V", SetTcp<TCP_KEEPIDLE>);
    n.Register(W, "getTcpKeepAliveTime0", "(I)I", GetTcp<TCP_KEEPIDLE>);
    n.Register(W, "setTcpKeepAliveIntvl0", "(II)V", SetTcp<TCP_KEEPINTVL>);
    n.Register(W, "getTcpKeepAliveIntvl0", "(I)I", GetTcp<TCP_KEEPINTVL>);
    constexpr std::string_view Nt = "com/sun/security/auth/module/NTSystem";
    n.Register(Nt, "getCurrent", "(Z)V", NtGetCurrent);
    n.Register(Nt, "getImpersonationToken0", "()J", NtImpersonationToken);
}

} // namespace Rift::Runtime

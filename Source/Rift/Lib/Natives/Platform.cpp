#include "Rift/Lib/Natives/Support.h"
#include "Rift/Lib/Platform/Cpu.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <winhttp.h>
#define SECURITY_WIN32
#include <security.h>
#include <urlmon.h>

namespace Rift::Runtime {

namespace {

u64 Noop(VmThread&, const u64*) { return 0; }
u64 Null(VmThread&, const u64*) { return 0; }

std::wstring Wide(std::string_view s) {
    std::u16string u = Utf8ToUtf16(s);
    return {u.begin(), u.end()};
}

std::string Narrow(std::wstring_view w) {
    return Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(w.data()), w.size()));
}

HANDLE HandleOf(VmThread& t, Object* fd) {
    return reinterpret_cast<HANDLE>(fd->At<i64>(Off(t, "java/io/FileDescriptor", "handle")));
}

u64 ThrowLastError(VmThread& t, std::string_view what, DWORD err = GetLastError()) {
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, err, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::wstring w = n && buf ? std::wstring(buf, n) : std::wstring();
    if (buf)
        LocalFree(buf);
    while (!w.empty() && (w.back() == L'\r' || w.back() == L'\n' || w.back() == L'.' || w.back() == L' '))
        w.pop_back();
    return Throw(t, "java/io/IOException", w.empty() ? std::format("{} failed", what) : Narrow(w));
}

// sun.nio.ch

// IOUtil.makePipe(blocking): two connected loopback sockets, read end in the high word and write end in the low.
u64 MakePipe(VmThread& t, const u64* a) {
    bool blocking = a[0] & 1;
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(sa);
    SOCKET writer = INVALID_SOCKET, reader = INVALID_SOCKET;
    bool ok = listener != INVALID_SOCKET && bind(listener, reinterpret_cast<sockaddr*>(&sa), len) == 0 &&
              getsockname(listener, reinterpret_cast<sockaddr*>(&sa), &len) == 0 && listen(listener, 1) == 0;
    if (ok) {
        writer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ok = writer != INVALID_SOCKET && connect(writer, reinterpret_cast<sockaddr*>(&sa), len) == 0;
    }
    if (ok) {
        reader = accept(listener, nullptr, nullptr);
        ok = reader != INVALID_SOCKET;
    }
    int err = WSAGetLastError();
    if (listener != INVALID_SOCKET)
        closesocket(listener);
    if (!ok) {
        if (writer != INVALID_SOCKET)
            closesocket(writer);
        return ThrowLastError(t, "makePipe", DWORD(err));
    }
    if (!blocking) {
        u_long nb = 1;
        ioctlsocket(reader, FIONBIO, &nb);
        ioctlsocket(writer, FIONBIO, &nb);
    }
    return RetLong(i64(u64(u32(reader)) << 32 | u32(writer)));
}

// FileKey.init(fd, info): the volume serial number and file index, which name a file on Windows.
u64 FileKeyInit(VmThread& t, const u64* a) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(HandleOf(t, ArgRef(a, 0)), &info))
        return ThrowLastError(t, "GetFileInformationByHandle");
    auto* out = static_cast<Array*>(ArgRef(a, 1));
    i32* o = out->Elements<i32>();
    o[0] = i32(info.dwVolumeSerialNumber);
    o[1] = i32(info.nFileIndexHigh);
    o[2] = i32(info.nFileIndexLow);
    return 0;
}

// FileDispatcherImpl.setDirect0(fd, path): direct I/O needs no setup on Windows; the result is the sector size
// buffers and offsets must align to, of the volume the path is on.
u64 SetDirect0(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* buffer = ArgRef(a, 1);
    auto* s = reinterpret_cast<Object*>(
        vm.Call(t, vm.Dispatch(buffer->klass, vm.Method("java/nio/CharBuffer", "toString", "()Ljava/lang/String;")),
                {Ret(buffer)}));
    if (t.exception)
        return 0;
    std::wstring path = Wide(Utf8(t, s));
    wchar_t root[MAX_PATH];
    if (!GetVolumePathNameW(path.c_str(), root, MAX_PATH))
        return ThrowLastError(t, "GetVolumePathName");
    DWORD sectorsPerCluster, bytesPerSector, freeClusters, totalClusters;
    if (!GetDiskFreeSpaceW(root, &sectorsPerCluster, &bytesPerSector, &freeClusters, &totalClusters))
        return ThrowLastError(t, "GetDiskFreeSpace");
    return RetInt(i32(bytesPerSector));
}

// jdk.internal.vm

u64 TemporaryDirectory(VmThread& t, const u64*) {
    wchar_t buf[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    return Ret(Str(t, n ? Narrow({buf, n}) : std::string(".")));
}

// VMSupport.initAgentProperties: the properties a management agent reads about how the VM was started.
u64 InitAgentProperties(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* props = ArgRef(a, 0);
    RootScope roots(t);
    roots(props);
    JMethod* set = vm.Dispatch(props->klass, vm.Method("java/util/Properties", "setProperty",
                                                       "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;"));
    for (auto [k, v] : {std::pair{"sun.jvm.args", ""}, std::pair{"sun.jvm.flags", ""}}) {
        Object* key = roots(Str(t, k));
        Object* value = roots(Str(t, v));
        vm.Call(t, set, {Ret(props), Ret(key), Ret(value)});
        if (t.exception)
            return 0;
    }
    return Ret(props);
}

u64 CpuFeatures(VmThread& t, const u64*) {
    const Lib::CpuInfo& c = Lib::Cpu();
    std::string s;
    auto add = [&](bool on, const char* name) {
        if (on)
            s += (s.empty() ? "" : ", ") + std::string(name);
    };
    add(true, "sse2");
    add(c.sse42, "sse4.2");
    add(c.popcnt, "popcnt");
    add(c.avx2, "avx");
    add(c.avx2, "avx2");
    add(c.bmi2, "bmi2");
    add(c.pclmul, "clmul");
    return Ret(Str(t, s));
}

// VectorSupport.getMaxLaneCount: lanes of the element type in the widest vector the compiler uses, 256 bits with
// AVX2 and 128 without.
u64 MaxLaneCount(VmThread& t, const u64* a) {
    RClass* c = V(t).FromMirror(ArgRef(a, 0));
    u32 size = c && c->isPrimitive ? BasicTypeSize(c->jc->elementType) : 8;
    u32 bytes = Lib::Cpu().avx2 ? 32 : 16;
    return RetInt(i32(bytes / std::max<u32>(size, 1)));
}

// Perf.attach0: Rift publishes no performance data for other processes to attach to.
u64 PerfAttach(VmThread& t, const u64*) {
    return Throw(t, "java/io/IOException", "no performance data shared by this process");
}

// JdkConsoleImpl.echo(on): sets whether the console echoes input, returning the previous setting.
u64 ConsoleEcho(VmThread& t, const u64* a) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    if (!GetConsoleMode(in, &mode))
        return ThrowLastError(t, "GetConsoleMode");
    bool old = mode & ENABLE_ECHO_INPUT;
    DWORD next = (a[0] & 1) ? mode | ENABLE_ECHO_INPUT : mode & ~DWORD(ENABLE_ECHO_INPUT);
    if (!SetConsoleMode(in, next))
        return ThrowLastError(t, "SetConsoleMode");
    return old;
}

// Continuations: ContinuationSupport reports them unsupported, so virtual threads run on threads of their own and
// these are never reached.
u64 NoContinuations(VmThread& t, const u64*) {
    return Throw(t, "java/lang/UnsupportedOperationException", "continuations are not supported");
}

// ThreadSnapshot.create: a thread's name, state and stack.
u64 CreateThreadSnapshot(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* thread = ArgRef(a, 0);
    constexpr std::string_view S = "jdk/internal/vm/ThreadSnapshot";
    RClass* c = vm.Class(S);
    if (!vm.Initialize(t, c))
        return 0;
    RootScope roots(t);
    roots(thread);
    Object* snap = roots(vm.New(t, c));
    if (!snap)
        return 0;
    auto* name = reinterpret_cast<Object*>(
        vm.Call(t, vm.Dispatch(thread->klass, vm.Method("java/lang/Thread", "getName", "()Ljava/lang/String;")),
                {Ret(thread)}));
    if (t.exception)
        return 0;
    snap->At<Object*>(Off(t, S, "name")) = name;
    Object* holder = thread->At<Object*>(Off(t, "java/lang/Thread", "holder"));
    snap->At<i32>(Off(t, S, "threadStatus")) =
        holder ? holder->At<i32>(Off(t, "java/lang/Thread$FieldHolder", "threadStatus")) : 0;
    auto* trace = reinterpret_cast<Object*>(vm.Call(
        t, vm.Dispatch(thread->klass, vm.Method("java/lang/Thread", "getStackTrace", "()[Ljava/lang/StackTraceElement;")),
        {Ret(thread)}));
    if (t.exception)
        return 0;
    snap->At<Object*>(Off(t, S, "stackTrace")) = trace;
    RClass* lockArray = vm.ArrayClass(vm.Class("jdk/internal/vm/ThreadSnapshot$ThreadLock"));
    Object* locks = vm.NewArray(t, lockArray, 0);
    snap->At<Object*>(Off(t, S, "locks")) = locks;
    snap->At<i32>(Off(t, S, "blockerTypeOrdinal")) = 0;
    return Ret(snap);
}

// RawNativeLibraries: libraries loaded for the foreign function API's SymbolLookup.libraryLookup.
u64 RawLoad(VmThread& t, const u64* a) {
    Object* impl = ArgRef(a, 0);
    std::wstring name = Wide(Utf8(t, ArgRef(a, 1)));
    HMODULE h;
    {
        Blocking b(V(t).Lock());
        h = LoadLibraryExW(name.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!h)
        return 0;
    impl->At<i64>(Off(t, "jdk/internal/loader/RawNativeLibraries$RawNativeLibraryImpl", "handle")) =
        reinterpret_cast<i64>(h);
    return 1;
}

u64 RawUnload(VmThread&, const u64* a) {
    FreeLibrary(reinterpret_cast<HMODULE>(a[1]));
    return 0;
}

// sun.net

// ResolverConfigurationImpl.loadDNSconfig0: the system's DNS search list and name servers, space separated.
u64 LoadDnsConfig(VmThread& t, const u64*) {
    Vm& vm = V(t);
    std::string search, servers;
    ULONG size = 16 << 10;
    std::vector<u8> buf(size);
    auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST;
    ULONG rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, list, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, list, &size);
    }
    auto addWord = [](std::string& to, const std::string& w) {
        if (w.empty())
            return;
        std::string padded = " " + to + " ";
        if (padded.find(" " + w + " ") == std::string::npos)
            to += (to.empty() ? "" : " ") + w;
    };
    if (rc == NO_ERROR)
        for (auto* ad = list; ad; ad = ad->Next) {
            if (ad->OperStatus != IfOperStatusUp || ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
                continue;
            if (ad->DnsSuffix && *ad->DnsSuffix)
                addWord(search, Narrow(ad->DnsSuffix));
            for (auto* s = ad->FirstDnsSuffix; s; s = s->Next)
                addWord(search, Narrow(s->String));
            for (auto* d = ad->FirstDnsServerAddress; d; d = d->Next) {
                char host[NI_MAXHOST];
                if (getnameinfo(d->Address.lpSockaddr, d->Address.iSockaddrLength, host, sizeof(host), nullptr, 0,
                                NI_NUMERICHOST) == 0) {
                    std::string h = host;
                    // Site local resolvers fec0:0:0:ffff::1-3 are placeholders, not real servers.
                    if (!h.starts_with("fec0:0:0:ffff::"))
                        addWord(servers, h);
                }
            }
        }
    constexpr std::string_view R = "sun/net/dns/ResolverConfigurationImpl";
    RClass* c = vm.Class(R);
    JClass* jc = c->jc;
    RootScope roots(t);
    Object* s1 = roots(Str(t, search));
    Object* s2 = roots(Str(t, servers));
    *reinterpret_cast<Object**>(vm.StaticAddress(vm.FindField(jc, "os_searchlist"))) = s1;
    *reinterpret_cast<Object**>(vm.StaticAddress(vm.FindField(jc, "os_nameservers"))) = s2;
    return 0;
}

// ResolverConfigurationImpl.notifyAddrChange0: blocks until an address of the machine changes.
u64 WaitAddrChange(VmThread& t, const u64*) {
    DWORD rc;
    {
        Blocking b(V(t).Lock());
        rc = ::NotifyAddrChange(nullptr, nullptr);
    }
    return RetInt(rc == NO_ERROR ? 0 : -1);
}

// A proxy bypass pattern: * matches any run of characters, case ignored.
bool Wildcard(std::string_view pat, std::string_view s) {
    usize p = 0, i = 0, star = std::string_view::npos, mark = 0;
    while (i < s.size()) {
        if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = i;
        } else if (p < pat.size() && std::tolower(u8(pat[p])) == std::tolower(u8(s[i]))) {
            ++p;
            ++i;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            i = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*')
        ++p;
    return p == pat.size();
}

// DefaultProxySelector.getSystemProxies(protocol, host): the proxies Windows' internet settings name for a URL, as
// WinHTTP works them out from a fixed setting or an autoconfiguration script; null for a direct connection.
u64 SystemProxies(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    std::string protocol = Utf8(t, ArgRef(a, 1));
    std::string host = Utf8(t, ArgRef(a, 2));
    std::wstring proxies;
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie{};
    bool haveIe = WinHttpGetIEProxyConfigForCurrentUser(&ie);
    bool autoDetect = !haveIe || ie.fAutoDetect;
    std::wstring script = haveIe && ie.lpszAutoConfigUrl ? ie.lpszAutoConfigUrl : L"";
    if (haveIe && ie.lpszProxy)
        proxies = ie.lpszProxy;
    std::wstring bypass = haveIe && ie.lpszProxyBypass ? ie.lpszProxyBypass : L"";
    for (LPWSTR p : {ie.lpszProxy, ie.lpszProxyBypass, ie.lpszAutoConfigUrl})
        if (p)
            GlobalFree(p);
    if (autoDetect || !script.empty()) {
        Blocking b(vm.Lock());
        HINTERNET session = WinHttpOpen(L"Rift", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
        if (session) {
            WINHTTP_AUTOPROXY_OPTIONS opts{};
            opts.dwFlags = script.empty() ? WINHTTP_AUTOPROXY_AUTO_DETECT : WINHTTP_AUTOPROXY_CONFIG_URL;
            opts.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
            opts.lpszAutoConfigUrl = script.empty() ? nullptr : script.c_str();
            opts.fAutoLogonIfChallenged = TRUE;
            std::wstring url = Wide(protocol + "://" + host);
            WINHTTP_PROXY_INFO info{};
            if (WinHttpGetProxyForUrl(session, url.c_str(), &opts, &info)) {
                if (info.dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && info.lpszProxy) {
                    proxies = info.lpszProxy;
                    bypass = info.lpszProxyBypass ? info.lpszProxyBypass : L"";
                } else {
                    proxies.clear();
                }
                for (LPWSTR p : {info.lpszProxy, info.lpszProxyBypass})
                    if (p)
                        GlobalFree(p);
            }
            WinHttpCloseHandle(session);
        }
    }
    if (proxies.empty())
        return 0;
    // A bypass entry, with * wildcards, or <local> for names without a dot.
    std::string by = Narrow(bypass);
    for (usize at = 0; at <= by.size();) {
        usize end = by.find_first_of("; ", at);
        std::string pat = by.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? by.size() + 1 : end + 1;
        if (pat.empty())
            continue;
        if (pat == "<local>" ? host.find('.') == std::string::npos
                             : Wildcard(pat, host))
            return 0;
    }
    // The list is "host:port" for every scheme, or "scheme=host:port" entries.
    std::vector<std::pair<std::string, i32>> found;
    std::string list = Narrow(proxies);
    for (usize at = 0; at <= list.size();) {
        usize end = list.find_first_of("; ", at);
        std::string entry = list.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? list.size() + 1 : end + 1;
        if (entry.empty())
            continue;
        if (usize eq = entry.find('='); eq != std::string::npos) {
            if (entry.substr(0, eq) != protocol)
                continue;
            entry = entry.substr(eq + 1);
        }
        if (usize scheme = entry.find("://"); scheme != std::string::npos)
            entry = entry.substr(scheme + 3);
        i32 port = protocol == "https" ? 443 : protocol == "socks" ? 1080 : 80;
        if (usize colon = entry.rfind(':'); colon != std::string::npos) {
            port = std::atoi(entry.c_str() + colon + 1);
            entry = entry.substr(0, colon);
        }
        found.push_back({entry, port});
    }
    if (found.empty())
        return 0;
    RClass* proxyClass = vm.Class("java/net/Proxy");
    RClass* typeClass = vm.Class("java/net/Proxy$Type");
    if (!vm.Initialize(t, proxyClass) || !vm.Initialize(t, typeClass))
        return 0;
    RootScope roots(t);
    auto* out = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(proxyClass), i32(found.size()))));
    if (!out)
        return 0;
    Object* type = roots(*reinterpret_cast<Object**>(vm.StaticAddress(
        vm.FindField(typeClass->jc, protocol == "socks" ? "SOCKS" : "HTTP"))));
    for (usize i = 0; i < found.size(); ++i) {
        Object* h = roots(Str(t, found[i].first));
        auto* addr = roots(reinterpret_cast<Object*>(
            vm.Call(t,
                    vm.Method("java/net/InetSocketAddress", "createUnresolved",
                              "(Ljava/lang/String;I)Ljava/net/InetSocketAddress;"),
                    {Ret(h), u64(found[i].second)})));
        if (t.exception)
            return 0;
        Object* p = roots(vm.New(t, proxyClass));
        if (!p)
            return 0;
        vm.Call(t, vm.Method("java/net/Proxy", "<init>", "(Ljava/net/Proxy$Type;Ljava/net/SocketAddress;)V"),
                {Ret(p), Ret(type), Ret(addr)});
        if (t.exception)
            return 0;
        out->Elements<Object*>()[i] = p;
    }
    return Ret(out);
}

u64 True(VmThread&, const u64*) { return 1; }

// NTLM authentication over SSPI, which secur32.dll exports as a table, loaded on first use.
const SecurityFunctionTableW* Sspi() {
    static const SecurityFunctionTableW* table = [] {
        HMODULE m = LoadLibraryW(L"secur32.dll");
        auto init = m ? reinterpret_cast<INIT_SECURITY_INTERFACE_W>(GetProcAddress(m, "InitSecurityInterfaceW")) : nullptr;
        return init ? init() : nullptr;
    }();
    return table;
}

// NTLMAuthSequence.getCredentialsHandle(user, domain, password): the user's own logon when user is null.
u64 NtlmCredentials(VmThread& t, const u64* a) {
    const SecurityFunctionTableW* sspi = Sspi();
    if (!sspi)
        return 0;
    Object* user = ArgRef(a, 1);
    std::wstring u = user ? Wide(Utf8(t, user)) : L"";
    std::wstring d = ArgRef(a, 2) ? Wide(Utf8(t, ArgRef(a, 2))) : L"";
    std::wstring p = ArgRef(a, 3) ? Wide(Utf8(t, ArgRef(a, 3))) : L"";
    SEC_WINNT_AUTH_IDENTITY_W id{};
    id.User = reinterpret_cast<unsigned short*>(u.data());
    id.UserLength = ULONG(u.size());
    id.Domain = reinterpret_cast<unsigned short*>(d.data());
    id.DomainLength = ULONG(d.size());
    id.Password = reinterpret_cast<unsigned short*>(p.data());
    id.PasswordLength = ULONG(p.size());
    id.Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE;
    auto* cred = new CredHandle{};
    TimeStamp expiry;
    wchar_t package[] = L"NTLM";
    SECURITY_STATUS ss = sspi->AcquireCredentialsHandleW(nullptr, package, SECPKG_CRED_OUTBOUND, nullptr,
                                                         user ? &id : nullptr, nullptr, nullptr, cred, &expiry);
    SecureZeroMemory(p.data(), p.size() * sizeof(wchar_t));
    if (ss != SEC_E_OK) {
        delete cred;
        return 0;
    }
    return RetLong(reinterpret_cast<i64>(cred));
}

// NTLMAuthSequence.getNextToken(credentials, lastToken, status): the next message of the handshake. The second
// step, which answers the server's challenge, ends the sequence and frees its handles.
u64 NtlmNextToken(VmThread& t, const u64* a) {
    const SecurityFunctionTableW* sspi = Sspi();
    Object* self = ArgRef(a, 0);
    auto* cred = reinterpret_cast<CredHandle*>(a[1]);
    auto* last = static_cast<Array*>(ArgRef(a, 2));
    Object* status = ArgRef(a, 3);
    RootScope roots(t);
    roots(self);
    roots(status);
    constexpr std::string_view N = "sun/net/www/protocol/http/ntlm/NTLMAuthSequence";
    auto* ctx = reinterpret_cast<CtxtHandle*>(self->At<i64>(Off(t, N, "ctxHandle")));
    CtxtHandle* next = ctx;
    if (!ctx) {
        next = new CtxtHandle{};
        self->At<i64>(Off(t, N, "ctxHandle")) = reinterpret_cast<i64>(next);
    }
    auto end = [&] {
        if (cred) {
            sspi->FreeCredentialsHandle(cred);
            delete cred;
        }
        if (next) {
            sspi->DeleteSecurityContext(next);
            delete next;
        }
        self->At<i64>(Off(t, N, "ctxHandle")) = 0;
        status->At<bool>(Off(t, "sun/net/www/protocol/http/ntlm/NTLMAuthSequence$Status", "sequenceComplete")) = true;
    };
    if (!sspi)
        return end(), 0;
    char out[4096];
    SecBuffer outBuf{sizeof(out), SECBUFFER_TOKEN, out};
    SecBufferDesc outDesc{SECBUFFER_VERSION, 1, &outBuf};
    std::vector<u8> input;
    SecBuffer inBuf{};
    SecBufferDesc inDesc{SECBUFFER_VERSION, 1, &inBuf};
    if (last) {
        input.assign(last->Data(), last->Data() + last->length);
        inBuf = {ULONG(input.size()), SECBUFFER_TOKEN, input.data()};
    }
    ULONG attrs;
    TimeStamp expiry;
    SECURITY_STATUS ss = sspi->InitializeSecurityContextW(cred, ctx, nullptr, 0, 0, SECURITY_NATIVE_DREP,
                                                          last ? &inDesc : nullptr, 0, next, &outDesc, &attrs, &expiry);
    if (ss == SEC_I_COMPLETE_NEEDED || ss == SEC_I_COMPLETE_AND_CONTINUE)
        ss = sspi->CompleteAuthToken(next, &outDesc);
    if (ss < 0)
        return end(), 0;
    Array* result = nullptr;
    if (outBuf.cbBuffer > 0) {
        Vm& vm = V(t);
        result = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.byteArray, i32(outBuf.cbBuffer))));
        if (result)
            std::memcpy(result->Data(), out, outBuf.cbBuffer);
    }
    if (last)
        end();
    return Ret(result);
}

// NTLMAuthentication.isTrustedSite0(url): whether Windows' internet settings put the URL in the intranet or
// trusted sites zone, where credentials go without asking.
u64 TrustedSite(VmThread& t, const u64* a) {
    using Create = HRESULT(WINAPI*)(IServiceProvider*, IInternetSecurityManager**, DWORD);
    static Create create = [] {
        HMODULE m = LoadLibraryW(L"urlmon.dll");
        return m ? reinterpret_cast<Create>(GetProcAddress(m, "CoInternetCreateSecurityManager")) : nullptr;
    }();
    if (!create)
        return 0;
    std::wstring url = Wide(Utf8(t, ArgRef(a, 0)));
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IInternetSecurityManager* manager = nullptr;
    if (FAILED(create(nullptr, &manager, 0)) || !manager)
        return 0;
    DWORD zone = URLZONE_INVALID;
    HRESULT hr = manager->MapUrlToZone(url.c_str(), &zone, 0);
    manager->Release();
    return SUCCEEDED(hr) && (zone == URLZONE_INTRANET || zone == URLZONE_TRUSTED);
}

// sun.nio.fs.RegistryFileTypeDetector.queryStringValue(subKey, name): both arguments are native UTF-16 strings.
u64 QueryStringValue(VmThread& t, const u64* a) {
    auto* key = reinterpret_cast<const wchar_t*>(a[0]);
    auto* name = reinterpret_cast<const wchar_t*>(a[1]);
    wchar_t value[1024];
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CLASSES_ROOT, key, name, RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS)
        return 0;
    return Ret(Str(t, Narrow(value)));
}

} // namespace

void RegisterPlatformNatives(Natives& n) {
    n.Register("sun/nio/ch/IOUtil", "makePipe", "(Z)J", MakePipe);
    n.Register("sun/nio/ch/FileKey", "init", "(Ljava/io/FileDescriptor;[I)V", FileKeyInit);
    n.Register("sun/nio/ch/FileDispatcherImpl", "setDirect0", "(Ljava/io/FileDescriptor;Ljava/nio/CharBuffer;)I",
               SetDirect0);
    n.Register("jdk/internal/vm/VMSupport", "getVMTemporaryDirectory", "()Ljava/lang/String;", TemporaryDirectory);
    n.Register("jdk/internal/vm/VMSupport", "initAgentProperties", "(Ljava/util/Properties;)Ljava/util/Properties;",
               InitAgentProperties);
    constexpr std::string_view Vs = "jdk/internal/vm/vector/VectorSupport";
    n.Register(Vs, "registerNatives", "()I", Noop);
    n.Register(Vs, "getCPUFeatures", "()Ljava/lang/String;", CpuFeatures);
    n.Register(Vs, "getMaxLaneCount", "(Ljava/lang/Class;)I", MaxLaneCount);
    n.Register("jdk/internal/misc/CDS", "dumpClassList", "(Ljava/lang/String;)V", Noop);
    n.Register("jdk/internal/misc/CDS", "dumpDynamicArchive", "(Ljava/lang/String;)V", Noop);
    n.Register("jdk/internal/perf/Perf", "attach0", "(I)Ljava/nio/ByteBuffer;", PerfAttach);
    n.Register("jdk/internal/perf/Perf", "detach", "(Ljava/nio/ByteBuffer;)V", Noop);
    n.Register("jdk/internal/io/JdkConsoleImpl", "echo", "(Z)Z", ConsoleEcho);
    constexpr std::string_view Lpa = "java/lang/invoke/LambdaProxyClassArchive";
    n.Register(Lpa, "addToArchive", "", Noop);
    n.Register(Lpa, "findFromArchive", "", Null);
    constexpr std::string_view Vt = "java/lang/VirtualThread";
    for (const char* m : {"postPinnedEvent", "endFirstTransition", "startFinalTransition", "startTransition",
                          "endTransition", "notifyJvmtiDisableSuspend", "registerNatives"})
        n.Register(Vt, m, "", Noop);
    n.Register(Vt, "takeVirtualThreadListToUnblock", "()Ljava/lang/VirtualThread;", Null);
    constexpr std::string_view Ct = "jdk/internal/vm/Continuation";
    n.Register(Ct, "doYield", "()I", NoContinuations);
    n.Register(Ct, "enterSpecial", "", NoContinuations);
    n.Register(Ct, "isPinned0", "", NoContinuations);
    n.Register(Ct, "pin", "()V", Noop);
    n.Register(Ct, "unpin", "()V", Noop);
    n.Register(Ct, "registerNatives", "()V", Noop);
    n.Register("jdk/internal/vm/ThreadSnapshot", "create", "(Ljava/lang/Thread;)Ljdk/internal/vm/ThreadSnapshot;",
               CreateThreadSnapshot);
    // Closing a shared arena: Rift lets threads finish their access rather than checking for it.
    n.Register("jdk/internal/misc/ScopedMemoryAccess", "closeScope0", "", Noop);
    n.Register("jdk/internal/loader/RawNativeLibraries", "load0", "", RawLoad);
    n.Register("jdk/internal/loader/RawNativeLibraries", "unload0", "", RawUnload);
    constexpr std::string_view Rc = "sun/net/dns/ResolverConfigurationImpl";
    n.Register(Rc, "init0", "()V", Noop);
    n.Register(Rc, "loadDNSconfig0", "()V", LoadDnsConfig);
    n.Register(Rc, "notifyAddrChange0", "()I", WaitAddrChange);
    n.Register("sun/net/spi/DefaultProxySelector", "init", "()Z", True);
    n.Register("sun/net/spi/DefaultProxySelector", "getSystemProxies",
               "(Ljava/lang/String;Ljava/lang/String;)[Ljava/net/Proxy;", SystemProxies);
    constexpr std::string_view Ntlm = "sun/net/www/protocol/http/ntlm/NTLMAuthSequence";
    n.Register(Ntlm, "initFirst", "", Noop);
    n.Register(Ntlm, "getCredentialsHandle", "", NtlmCredentials);
    n.Register(Ntlm, "getNextToken", "", NtlmNextToken);
    constexpr std::string_view Na = "sun/net/www/protocol/http/ntlm/NTLMAuthentication";
    n.Register(Na, "isTrustedSiteAvailable", "()Z", True);
    n.Register(Na, "isTrustedSite0", "(Ljava/lang/String;)Z", TrustedSite);
    n.Register("sun/nio/fs/RegistryFileTypeDetector", "queryStringValue", "(JJ)Ljava/lang/String;", QueryStringValue);
}

} // namespace Rift::Runtime

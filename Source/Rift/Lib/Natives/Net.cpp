#include "Rift/Runtime/NativeSupport.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <mutex>
#include <unordered_map>

namespace Rift::Runtime {

namespace {

void StartWinsock() {
    static const bool started = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)started;
}

u64 True(VmThread&, const u64*) { return 1; }
u64 Nop(VmThread&, const u64*) { return 0; }

u64 LocalHostName(VmThread& t, const u64*) {
    StartWinsock();
    char name[256];
    if (gethostname(name, sizeof(name)) != 0)
        std::strcpy(name, "localhost");
    return Ret(Str(t, name));
}

Object* NewAddress(VmThread& t, Object* host, const sockaddr* sa) {
    Vm& vm = V(t);
    RootScope roots(t);
    roots(host);
    bool v6 = sa->sa_family == AF_INET6;
    const char* cls = v6 ? "java/net/Inet6Address" : "java/net/Inet4Address";
    RClass* c = vm.Class(cls);
    if (!vm.Initialize(t, c))
        return nullptr;
    i32 len = v6 ? 16 : 4;
    auto* bytes = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(vm.PrimitiveClass(BasicType::Byte)), len)));
    if (!bytes)
        return nullptr;
    const void* src = v6 ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr)
                         : static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr);
    std::memcpy(bytes->Elements<u8>(), src, usize(len));
    Object* o = roots(vm.New(t, c));
    if (!o)
        return nullptr;
    if (v6)
        vm.Call(t, vm.Method(cls, "<init>", "(Ljava/lang/String;[BI)V"),
                {Ret(o), Ret(host), Ret(bytes), u64(reinterpret_cast<const sockaddr_in6*>(sa)->sin6_scope_id)});
    else
        vm.Call(t, vm.Method(cls, "<init>", "(Ljava/lang/String;[B)V"), {Ret(o), Ret(host), Ret(bytes)});
    return t.exception ? nullptr : o;
}

// characteristics: IPV4 = 1, IPV6 = 2, IPV4_FIRST = 4, IPV6_FIRST = 8 (java.net.InetAddress lookup policy).
u64 Lookup(VmThread& t, Object* hostObj, i32 characteristics) {
    StartWinsock();
    Vm& vm = V(t);
    std::string host = Utf8(t, hostObj);
    addrinfo hints{};
    hints.ai_family = (characteristics & 3) == 1 ? AF_INET : (characteristics & 3) == 2 ? AF_INET6 : AF_UNSPEC;
    hints.ai_flags = AI_CANONNAME;
    addrinfo* list = nullptr;
    int rc;
    {
        Blocking b(vm.Lock());
        rc = getaddrinfo(host.c_str(), nullptr, &hints, &list);
    }
    if (rc != 0 || !list)
        return Throw(t, "java/net/UnknownHostException", host + ": Name or service not known");
    std::vector<const sockaddr*> addrs;
    for (addrinfo* p = list; p; p = p->ai_next)
        if (p->ai_family == AF_INET || p->ai_family == AF_INET6) {
            usize len = p->ai_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
            bool dup = std::any_of(addrs.begin(), addrs.end(),
                                   [&](const sockaddr* s) { return std::memcmp(s, p->ai_addr, len) == 0; });
            if (!dup)
                addrs.push_back(p->ai_addr);
        }
    if (characteristics & 12) {
        int first = characteristics & 4 ? AF_INET : AF_INET6;
        std::stable_partition(addrs.begin(), addrs.end(), [&](const sockaddr* s) { return s->sa_family == first; });
    }
    RootScope roots(t);
    roots(hostObj);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(vm.Class("java/net/InetAddress")),
                                                      i32(addrs.size()))));
    for (usize i = 0; arr && i < addrs.size(); ++i) {
        Object* a = NewAddress(t, hostObj, addrs[i]);
        if (!a)
            break;
        arr->Elements<Object*>()[i] = a;
    }
    freeaddrinfo(list);
    return t.exception ? 0 : Ret(arr);
}

u64 Lookup4(VmThread& t, const u64* a) { return Lookup(t, ArgRef(a, 1), 1); }
u64 Lookup6(VmThread& t, const u64* a) { return Lookup(t, ArgRef(a, 1), i32(a[2])); }

u64 HostByAddr(VmThread& t, const u64* a) {
    StartWinsock();
    auto* bytes = static_cast<Array*>(ArgRef(a, 1));
    sockaddr_storage ss{};
    int len;
    if (bytes->length == 4) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&ss);
        sin->sin_family = AF_INET;
        std::memcpy(&sin->sin_addr, bytes->Elements<u8>(), 4);
        len = sizeof(sockaddr_in);
    } else {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&ss);
        sin6->sin6_family = AF_INET6;
        std::memcpy(&sin6->sin6_addr, bytes->Elements<u8>(), 16);
        len = sizeof(sockaddr_in6);
    }
    char host[NI_MAXHOST];
    int rc;
    {
        Blocking b(V(t).Lock());
        rc = getnameinfo(reinterpret_cast<sockaddr*>(&ss), len, host, sizeof(host), nullptr, 0, NI_NAMEREQD);
    }
    if (rc != 0)
        return Throw(t, "java/net/UnknownHostException", {});
    return Ret(Str(t, host));
}

u64 NotReachable(VmThread&, const u64*) { return 0; }

// InetAddress.getAddress is overridden by Inet4Address and Inet6Address; the base version returns null.
JMethod* AddressGetter(Vm& vm, Object* inet) {
    return vm.Dispatch(inet->klass, vm.Method("java/net/InetAddress", "getAddress", "()[B"));
}

// sun.nio.ch over Winsock: IPv4 TCP sockets (Net, IOUtil, SocketDispatcher) and an epoll emulation (WEPoll) on WSAPoll.
// Socket handles live in FileDescriptor.fd, as in the JDK on Windows.

constexpr i32 IosEof = -1, IosUnavailable = -2;

SOCKET SockOf(VmThread& t, Object* fd) { return SOCKET(u32(fd->At<i32>(Off(t, "java/io/FileDescriptor", "fd")))); }

u64 ThrowSocket(VmThread& t, int err, std::string_view what) {
    std::string_view cls = "java/net/SocketException";
    if (err == WSAECONNREFUSED || err == WSAETIMEDOUT || err == WSAENETUNREACH || err == WSAEHOSTUNREACH)
        cls = "java/net/ConnectException";
    else if (err == WSAEADDRINUSE || err == WSAEADDRNOTAVAIL || err == WSAEACCES)
        cls = "java/net/BindException";
    char msg[256] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(err), 0, msg, sizeof(msg),
                   nullptr);
    std::string text = msg;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '.'))
        text.pop_back();
    return Throw(t, cls, text.empty() ? std::format("{} failed: {}", what, err) : text);
}

// Fills ss for a socket of the given family: IPv4 addresses become v4-mapped on IPv6 sockets.
bool ToSockaddr(VmThread& t, Object* inet, i32 port, bool v6, sockaddr_storage& ss, int& len) {
    Vm& vm = V(t);
    std::memset(&ss, 0, sizeof(ss));
    auto* bytes = reinterpret_cast<Array*>(vm.Call(t, AddressGetter(vm, inet), {Ret(inet)}));
    if (t.exception || !bytes)
        return false;
    const u8* b = bytes->Elements<u8>();
    static constexpr u8 Mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (v6) {
        auto& sa = reinterpret_cast<sockaddr_in6&>(ss);
        sa.sin6_family = AF_INET6;
        sa.sin6_port = htons(u16(port));
        if (bytes->length == 4) {
            std::memcpy(sa.sin6_addr.s6_addr, Mapped, 12);
            std::memcpy(sa.sin6_addr.s6_addr + 12, b, 4);
        } else {
            std::memcpy(sa.sin6_addr.s6_addr, b, 16);
        }
        len = sizeof(sockaddr_in6);
        return true;
    }
    auto& sa = reinterpret_cast<sockaddr_in&>(ss);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(u16(port));
    len = sizeof(sockaddr_in);
    if (bytes->length == 4) {
        std::memcpy(&sa.sin_addr, b, 4);
        return true;
    }
    if (bytes->length == 16 && std::memcmp(b, Mapped, 12) == 0) {
        std::memcpy(&sa.sin_addr, b + 12, 4);
        return true;
    }
    Throw(t, "java/net/SocketException", "Protocol family unavailable");
    return false;
}

// Converts a socket address to an InetAddress, turning v4-mapped IPv6 addresses back into IPv4 ones.
Object* AddressOf(VmThread& t, const sockaddr_storage& ss) {
    if (ss.ss_family == AF_INET6) {
        const auto& sa6 = reinterpret_cast<const sockaddr_in6&>(ss);
        if (IN6_IS_ADDR_V4MAPPED(&sa6.sin6_addr)) {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = sa6.sin6_port;
            std::memcpy(&sa.sin_addr, sa6.sin6_addr.s6_addr + 12, 4);
            return NewAddress(t, nullptr, reinterpret_cast<const sockaddr*>(&sa));
        }
    }
    return NewAddress(t, nullptr, reinterpret_cast<const sockaddr*>(&ss));
}

u16 PortOf(const sockaddr_storage& ss) {
    return ntohs(ss.ss_family == AF_INET6 ? reinterpret_cast<const sockaddr_in6&>(ss).sin6_port
                                          : reinterpret_cast<const sockaddr_in&>(ss).sin_port);
}

u64 NetSocket(VmThread& t, const u64* a) {
    StartWinsock();
    bool v6 = a[0] & 1, stream = a[1] & 1, reuse = a[2] & 1;
    SOCKET s = WSASocketW(v6 ? AF_INET6 : AF_INET, stream ? SOCK_STREAM : SOCK_DGRAM, 0, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET)
        return ThrowSocket(t, WSAGetLastError(), "socket");
    if (v6) {
        DWORD off = 0;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof(off));
    }
    if (reuse) {
        BOOL on = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    }
    return RetInt(i32(u32(s)));
}

u64 NetBind(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    sockaddr_storage sa;
    int len;
    if (!ToSockaddr(t, ArgRef(a, 3), ArgInt(a, 4), a[1] & 1, sa, len))
        return 0;
    if (bind(s, reinterpret_cast<sockaddr*>(&sa), len) != 0) {
        return ThrowSocket(t, WSAGetLastError(), "bind");
    }
    return 0;
}

u64 NetListen(VmThread& t, const u64* a) {
    if (listen(SockOf(t, ArgRef(a, 0)), ArgInt(a, 1) > 0 ? ArgInt(a, 1) : SOMAXCONN) != 0)
        return ThrowSocket(t, WSAGetLastError(), "listen");
    return 0;
}

u64 NetConnect(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 1));
    sockaddr_storage sa;
    int len;
    if (!ToSockaddr(t, ArgRef(a, 2), ArgInt(a, 3), a[0] & 1, sa, len))
        return 0;
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        r = connect(s, reinterpret_cast<sockaddr*>(&sa), len);
        if (r != 0)
            err = WSAGetLastError();
    }
    if (r == 0)
        return RetInt(1);
    if (err == WSAEWOULDBLOCK)
        return RetInt(IosUnavailable);
    return ThrowSocket(t, err, "connect");
}

Object* NewSocketAddress(VmThread& t, const sockaddr_storage& sa) {
    Vm& vm = V(t);
    RootScope roots(t);
    Object* inet = roots(AddressOf(t, sa));
    if (!inet)
        return nullptr;
    RClass* c = vm.Class("java/net/InetSocketAddress");
    if (!vm.Initialize(t, c))
        return nullptr;
    Object* o = roots(vm.New(t, c));
    if (!o)
        return nullptr;
    vm.Call(t, vm.Method("java/net/InetSocketAddress", "<init>", "(Ljava/net/InetAddress;I)V"),
            {Ret(o), Ret(inet), u64(PortOf(sa))});
    return t.exception ? nullptr : o;
}

u64 NetAccept(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    sockaddr_storage sa{};
    int len = sizeof(sa);
    SOCKET c;
    int err = 0;
    {
        Blocking b(V(t).Lock());
        c = accept(s, reinterpret_cast<sockaddr*>(&sa), &len);
        if (c == INVALID_SOCKET)
            err = WSAGetLastError();
    }
    if (c == INVALID_SOCKET)
        return err == WSAEWOULDBLOCK ? RetInt(IosUnavailable) : ThrowSocket(t, err, "accept");
    SetHandleInformation(HANDLE(c), HANDLE_FLAG_INHERIT, 0);
    ArgRef(a, 1)->At<i32>(Off(t, "java/io/FileDescriptor", "fd")) = i32(u32(c));
    Object* isa = NewSocketAddress(t, sa);
    if (!isa)
        return 0;
    static_cast<Array*>(ArgRef(a, 2))->Elements<Object*>()[0] = isa;
    return RetInt(1);
}

u64 NetShutdown(VmThread& t, const u64* a) {
    if (shutdown(SockOf(t, ArgRef(a, 0)), ArgInt(a, 1)) != 0 && WSAGetLastError() != WSAENOTCONN)
        return ThrowSocket(t, WSAGetLastError(), "shutdown");
    return 0;
}

bool SockName(VmThread& t, const u64* a, bool peer, sockaddr_storage& sa) {
    int len = sizeof(sa);
    SOCKET s = SockOf(t, ArgRef(a, 0));
    int r = peer ? getpeername(s, reinterpret_cast<sockaddr*>(&sa), &len)
                 : getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len);
    if (r != 0) {
        ThrowSocket(t, WSAGetLastError(), peer ? "getpeername" : "getsockname");
        return false;
    }
    return true;
}

u64 NetLocalPort(VmThread& t, const u64* a) {
    sockaddr_storage sa{};
    return SockName(t, a, false, sa) ? RetInt(PortOf(sa)) : 0;
}
u64 NetRemotePort(VmThread& t, const u64* a) {
    sockaddr_storage sa{};
    return SockName(t, a, true, sa) ? RetInt(PortOf(sa)) : 0;
}
u64 NetLocalAddress(VmThread& t, const u64* a) {
    sockaddr_storage sa{};
    return SockName(t, a, false, sa) ? Ret(AddressOf(t, sa)) : 0;
}
u64 NetRemoteAddress(VmThread& t, const u64* a) {
    sockaddr_storage sa{};
    return SockName(t, a, true, sa) ? Ret(AddressOf(t, sa)) : 0;
}

u64 NetGetOption(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    int level = ArgInt(a, 2), opt = ArgInt(a, 3);
    if (level == SOL_SOCKET && opt == SO_LINGER) {
        linger l{};
        int len = sizeof(l);
        if (getsockopt(s, level, opt, reinterpret_cast<char*>(&l), &len) != 0)
            return ThrowSocket(t, WSAGetLastError(), "getsockopt");
        return RetInt(l.l_onoff ? l.l_linger : -1);
    }
    int v = 0;
    int len = sizeof(v);
    if (getsockopt(s, level, opt, reinterpret_cast<char*>(&v), &len) != 0)
        return ThrowSocket(t, WSAGetLastError(), "getsockopt");
    return RetInt(len == 1 ? *reinterpret_cast<u8*>(&v) : v);
}

u64 NetSetOption(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    int level = ArgInt(a, 2), opt = ArgInt(a, 3), arg = ArgInt(a, 4);
    int r;
    if (level == SOL_SOCKET && opt == SO_LINGER) {
        linger l{u_short(arg >= 0), u_short(arg >= 0 ? arg : 0)};
        r = setsockopt(s, level, opt, reinterpret_cast<const char*>(&l), sizeof(l));
    } else {
        r = setsockopt(s, level, opt, reinterpret_cast<const char*>(&arg), sizeof(arg));
    }
    if (r != 0)
        return ThrowSocket(t, WSAGetLastError(), "setsockopt");
    return 0;
}

u64 NetPoll(VmThread& t, const u64* a) {
    WSAPOLLFD p{SockOf(t, ArgRef(a, 0)), short(ArgInt(a, 1)), 0};
    i64 timeout = ArgLong(a, 2);
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        r = WSAPoll(&p, 1, timeout < 0 ? -1 : int(std::min<i64>(timeout, INT_MAX)));
        if (r < 0)
            err = WSAGetLastError();
    }
    if (r < 0)
        return ThrowSocket(t, err, "poll");
    return RetInt(r ? p.revents : 0);
}

u64 NetPollConnect(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    i64 timeout = ArgLong(a, 1);
    fd_set wr, ex;
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    FD_SET(s, &wr);
    FD_SET(s, &ex);
    timeval tv{long(timeout / 1000), long(timeout % 1000 * 1000)};
    int r;
    {
        Blocking b(V(t).Lock());
        r = select(0, nullptr, &wr, &ex, timeout < 0 ? nullptr : &tv);
    }
    if (r < 0)
        return ThrowSocket(t, WSAGetLastError(), "select");
    if (r == 0)
        return 0;
    if (FD_ISSET(s, &ex)) {
        int err = 0, len = sizeof(err);
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
        return ThrowSocket(t, err ? err : WSAECONNREFUSED, "connect");
    }
    return 1;
}

u64 NetAvailable(VmThread& t, const u64* a) {
    u_long n = 0;
    if (ioctlsocket(SockOf(t, ArgRef(a, 0)), FIONREAD, &n) != 0)
        return ThrowSocket(t, WSAGetLastError(), "ioctlsocket");
    return RetInt(i32(n));
}

u64 NetSendOob(VmThread& t, const u64* a) {
    char b = char(a[1]);
    int r = send(SockOf(t, ArgRef(a, 0)), &b, 1, MSG_OOB);
    if (r < 0)
        return WSAGetLastError() == WSAEWOULDBLOCK ? RetInt(IosUnavailable) : ThrowSocket(t, WSAGetLastError(), "send");
    return RetInt(r);
}

u64 ShortValue(i16 v) { return RetInt(v); }
u64 PollIn(VmThread&, const u64*) { return ShortValue(POLLIN); }
u64 PollOut(VmThread&, const u64*) { return ShortValue(POLLOUT); }
u64 PollErr(VmThread&, const u64*) { return ShortValue(POLLERR); }
u64 PollHup(VmThread&, const u64*) { return ShortValue(POLLHUP); }
u64 PollNval(VmThread&, const u64*) { return ShortValue(POLLNVAL); }
u64 PollConn(VmThread&, const u64*) { return ShortValue(POLLWRNORM); }
u64 False(VmThread&, const u64*) { return 0; }
u64 MinusOne(VmThread&, const u64*) { return RetInt(-1); }

u64 IoWrite1(VmThread& t, const u64* a) {
    char b = char(a[1]);
    int r = send(SOCKET(u32(ArgInt(a, 0))), &b, 1, 0);
    if (r < 0)
        return WSAGetLastError() == WSAEWOULDBLOCK ? RetInt(IosUnavailable) : ThrowSocket(t, WSAGetLastError(), "send");
    return RetInt(r);
}

u64 IoDrain(VmThread& t, const u64* a) {
    SOCKET s = SOCKET(u32(ArgInt(a, 0)));
    char buf[128];
    bool any = false;
    for (;;) {
        int r = recv(s, buf, sizeof(buf), 0);
        if (r > 0) {
            any = true;
            if (r < int(sizeof(buf)))
                break;
            continue;
        }
        if (r < 0 && WSAGetLastError() != WSAEWOULDBLOCK)
            return ThrowSocket(t, WSAGetLastError(), "recv");
        break;
    }
    return any;
}

u64 IoDrain1(VmThread& t, const u64* a) {
    char b;
    int r = recv(SOCKET(u32(ArgInt(a, 0))), &b, 1, 0);
    if (r < 0)
        return WSAGetLastError() == WSAEWOULDBLOCK ? RetInt(IosUnavailable) : ThrowSocket(t, WSAGetLastError(), "recv");
    return RetInt(r);
}

u64 IoConfigureBlocking(VmThread& t, const u64* a) {
    u_long nonBlocking = (a[1] & 1) ? 0 : 1;
    if (ioctlsocket(SOCKET(u32(ArgInt(a, 0))), FIONBIO, &nonBlocking) != 0)
        return ThrowSocket(t, WSAGetLastError(), "ioctlsocket");
    return 0;
}

u64 IoSetFdVal(VmThread& t, const u64* a) {
    ArgRef(a, 0)->At<i32>(Off(t, "java/io/FileDescriptor", "fd")) = ArgInt(a, 1);
    return 0;
}

u64 IoFdLimit(VmThread&, const u64*) { return RetInt(0x7fffffff); }

u64 SockRead(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        r = recv(s, reinterpret_cast<char*>(a[1]), ArgInt(a, 2), 0);
        if (r < 0)
            err = WSAGetLastError();
    }
    if (r == 0)
        return RetInt(IosEof);
    if (r > 0)
        return RetInt(r);
    if (err == WSAEWOULDBLOCK)
        return RetInt(IosUnavailable);
    if (err == WSAESHUTDOWN)
        return RetInt(IosEof);
    if (err == WSAECONNRESET || err == WSAECONNABORTED)
        return Throw(t, "java/net/SocketException", "Connection reset");
    return ThrowSocket(t, err, "recv");
}

u64 SockWrite(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        r = send(s, reinterpret_cast<const char*>(a[1]), ArgInt(a, 2), 0);
        if (r < 0)
            err = WSAGetLastError();
    }
    if (r >= 0)
        return RetInt(r);
    if (err == WSAEWOULDBLOCK)
        return RetInt(IosUnavailable);
    if (err == WSAECONNRESET || err == WSAECONNABORTED || err == WSAESHUTDOWN)
        return Throw(t, "java/io/IOException", "Connection reset by peer");
    return ThrowSocket(t, err, "send");
}

// An iovec array as IOVecWrapper lays it out: { void* base; size_t len; }.
std::vector<WSABUF> Buffers(u64 address, i32 count) {
    std::vector<WSABUF> bufs(usize(std::max(count, 0)));
    auto* iov = reinterpret_cast<const u64*>(address);
    for (i32 i = 0; i < count; ++i)
        bufs[usize(i)] = {ULONG(iov[2 * i + 1]), reinterpret_cast<char*>(iov[2 * i])};
    return bufs;
}

u64 SockReadv(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    auto bufs = Buffers(a[1], ArgInt(a, 2));
    DWORD got = 0, flags = 0;
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        r = WSARecv(s, bufs.data(), DWORD(bufs.size()), &got, &flags, nullptr, nullptr);
        if (r != 0)
            err = WSAGetLastError();
    }
    if (r == 0)
        return RetLong(got ? i64(got) : IosEof);
    if (err == WSAEWOULDBLOCK)
        return RetLong(IosUnavailable);
    if (err == WSAESHUTDOWN)
        return RetLong(IosEof);
    if (err == WSAECONNRESET || err == WSAECONNABORTED)
        return Throw(t, "java/net/SocketException", "Connection reset");
    return ThrowSocket(t, err, "WSARecv");
}

u64 SockWritev(VmThread& t, const u64* a) {
    SOCKET s = SockOf(t, ArgRef(a, 0));
    auto bufs = Buffers(a[1], ArgInt(a, 2));
    DWORD sent = 0;
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        r = WSASend(s, bufs.data(), DWORD(bufs.size()), &sent, 0, nullptr, nullptr);
        if (r != 0)
            err = WSAGetLastError();
    }
    if (r == 0)
        return RetLong(i64(sent));
    if (err == WSAEWOULDBLOCK)
        return RetLong(IosUnavailable);
    if (err == WSAECONNRESET || err == WSAECONNABORTED || err == WSAESHUTDOWN)
        return Throw(t, "java/io/IOException", "Connection reset by peer");
    return ThrowSocket(t, err, "WSASend");
}

u64 SockClose(VmThread& t, const u64* a) {
    if (closesocket(SOCKET(u32(ArgInt(a, 0)))) != 0)
        return ThrowSocket(t, WSAGetLastError(), "closesocket");
    return 0;
}

struct EPoller {
    std::mutex lock;
    std::unordered_map<SOCKET, u32> interest;
};

constexpr u32 EpollIn = 1, EpollPri = 2, EpollOut = 4, EpollErr = 8, EpollHup = 16;

u64 EpEventSize(VmThread&, const u64*) { return RetInt(16); }
u64 EpEventsOffset(VmThread&, const u64*) { return RetInt(0); }
u64 EpDataOffset(VmThread&, const u64*) { return RetInt(8); }
u64 EpCreate(VmThread&, const u64*) {
    StartWinsock();
    return RetLong(i64(reinterpret_cast<uintptr_t>(new EPoller)));
}
u64 EpClose(VmThread&, const u64* a) {
    delete reinterpret_cast<EPoller*>(a[0]);
    return 0;
}

u64 EpCtl(VmThread&, const u64* a) {
    auto* p = reinterpret_cast<EPoller*>(a[0]);
    i32 op = ArgInt(a, 1);
    SOCKET s = SOCKET(a[2]);
    std::lock_guard g(p->lock);
    if (op == 3)
        p->interest.erase(s);
    else
        p->interest[s] = u32(ArgInt(a, 3));
    return 0;
}

u64 EpWait(VmThread& t, const u64* a) {
    auto* p = reinterpret_cast<EPoller*>(a[0]);
    auto* out = reinterpret_cast<u8*>(a[1]);
    i32 max = ArgInt(a, 2), timeout = ArgInt(a, 3);
    std::vector<WSAPOLLFD> fds;
    {
        std::lock_guard g(p->lock);
        fds.reserve(p->interest.size());
        for (auto [s, ev] : p->interest) {
            short want = 0;
            if (ev & EpollIn)
                want |= POLLRDNORM;
            if (ev & EpollPri)
                want |= POLLRDBAND;
            if (ev & EpollOut)
                want |= POLLWRNORM;
            fds.push_back({s, want, 0});
        }
    }
    int r, err = 0;
    {
        Blocking b(V(t).Lock());
        if (fds.empty()) {
            if (timeout)
                Sleep(timeout < 0 ? INFINITE : DWORD(timeout));
            r = 0;
        } else {
            r = WSAPoll(fds.data(), ULONG(fds.size()), timeout);
            if (r < 0)
                err = WSAGetLastError();
        }
    }
    if (r < 0)
        return Throw(t, "java/io/IOException", std::format("WSAPoll failed: {}", err));
    i32 n = 0;
    for (const WSAPOLLFD& f : fds) {
        if (!f.revents || n == max)
            continue;
        u32 ev = 0;
        if (f.revents & (POLLRDNORM | POLLHUP))
            ev |= EpollIn;
        if (f.revents & POLLRDBAND)
            ev |= EpollPri;
        if (f.revents & POLLWRNORM)
            ev |= EpollOut;
        if (f.revents & (POLLERR | POLLNVAL))
            ev |= EpollErr;
        if (f.revents & POLLHUP)
            ev |= EpollHup;
        u8* e = out + 16 * n++;
        std::memcpy(e, &ev, 4);
        u64 s = u64(f.fd);
        std::memcpy(e + 8, &s, 8);
    }
    return RetInt(n);
}

// java.net.NetworkInterface over GetAdaptersAddresses; interfaces are named "if<index>".

struct AdapterList {
    std::vector<u8> buffer;
    AdapterList() {
        ULONG size = 16 << 10;
        for (int tries = 0; tries < 4; ++tries) {
            buffer.resize(size);
            ULONG r = GetAdaptersAddresses(AF_UNSPEC,
                                           GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_ANYCAST,
                                           nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
            if (r == ERROR_BUFFER_OVERFLOW)
                continue;
            if (r != NO_ERROR)
                buffer.clear();
            return;
        }
        buffer.clear();
    }
    IP_ADAPTER_ADDRESSES* First() {
        return buffer.empty() ? nullptr : reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    }
};

i32 IndexOf(const IP_ADAPTER_ADDRESSES* a) { return i32(a->IfIndex ? a->IfIndex : a->Ipv6IfIndex); }

template <typename F> IP_ADAPTER_ADDRESSES* FindAdapter(AdapterList& list, F&& match) {
    for (IP_ADAPTER_ADDRESSES* a = list.First(); a; a = a->Next)
        if (match(a))
            return a;
    return nullptr;
}

Object* MakeInterface(VmThread& t, IP_ADAPTER_ADDRESSES* ad) {
    Vm& vm = V(t);
    RootScope roots(t);
    RClass* c = vm.Class("java/net/NetworkInterface");
    if (!vm.Initialize(t, c))
        return nullptr;
    i32 count = 0;
    for (auto* u = ad->FirstUnicastAddress; u; u = u->Next)
        ++count;
    auto* addrs = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(vm.Class("java/net/InetAddress")), count)));
    i32 i = 0;
    for (auto* u = ad->FirstUnicastAddress; addrs && u; u = u->Next) {
        Object* a = NewAddress(t, nullptr, u->Address.lpSockaddr);
        if (!a)
            return nullptr;
        addrs->Elements<Object*>()[i++] = a;
    }
    Object* name = roots(Str(t, std::format("if{}", IndexOf(ad))));
    Object* display = roots(vm.NewString(
        t, std::u16string_view(reinterpret_cast<const char16_t*>(ad->Description), wcslen(ad->Description))));
    auto* bindings = roots(vm.NewArray(t, vm.ArrayClass(vm.Class("java/net/InterfaceAddress")), 0));
    auto* childs = roots(vm.NewArray(t, vm.ArrayClass(c), 0));
    Object* o = roots(vm.New(t, c));
    if (!o || !bindings || !childs)
        return nullptr;
    vm.Call(t, vm.Method("java/net/NetworkInterface", "<init>", "(Ljava/lang/String;I[Ljava/net/InetAddress;)V"),
            {Ret(o), Ret(name), u64(i64(IndexOf(ad))), Ret(addrs)});
    if (t.exception)
        return nullptr;
    constexpr std::string_view N = "java/net/NetworkInterface";
    o->At<Object*>(Off(t, N, "displayName")) = display;
    o->At<Object*>(Off(t, N, "bindings")) = bindings;
    o->At<Object*>(Off(t, N, "childs")) = childs;
    return o;
}

u64 IfGetAll(VmThread& t, const u64*) {
    Vm& vm = V(t);
    AdapterList list;
    std::vector<IP_ADAPTER_ADDRESSES*> adapters;
    for (IP_ADAPTER_ADDRESSES* a = list.First(); a; a = a->Next)
        adapters.push_back(a);
    RootScope roots(t);
    auto* arr = static_cast<Array*>(
        roots(vm.NewArray(t, vm.ArrayClass(vm.Class("java/net/NetworkInterface")), i32(adapters.size()))));
    for (usize i = 0; arr && i < adapters.size(); ++i) {
        Object* o = MakeInterface(t, adapters[i]);
        if (!o)
            return 0;
        arr->Elements<Object*>()[i] = o;
    }
    return Ret(arr);
}

u64 IfByName(VmThread& t, const u64* a) {
    std::string name = Utf8(t, ArgRef(a, 0));
    AdapterList list;
    auto* ad = FindAdapter(list, [&](auto* x) { return std::format("if{}", IndexOf(x)) == name; });
    return ad ? Ret(MakeInterface(t, ad)) : 0;
}

u64 IfByIndex(VmThread& t, const u64* a) {
    AdapterList list;
    auto* ad = FindAdapter(list, [&](auto* x) { return IndexOf(x) == i32(a[0]); });
    return ad ? Ret(MakeInterface(t, ad)) : 0;
}

bool HasAddress(VmThread& t, IP_ADAPTER_ADDRESSES* ad, Object* inet) {
    Vm& vm = V(t);
    u64 bytes = vm.Call(t, AddressGetter(vm, inet), {Ret(inet)});
    auto* arr = reinterpret_cast<Array*>(bytes);
    if (t.exception || !arr)
        return false;
    for (auto* u = ad->FirstUnicastAddress; u; u = u->Next) {
        const sockaddr* sa = u->Address.lpSockaddr;
        if (sa->sa_family == AF_INET && arr->length == 4 &&
            std::memcmp(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr, arr->Elements<u8>(), 4) == 0)
            return true;
        if (sa->sa_family == AF_INET6 && arr->length == 16 &&
            std::memcmp(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr, arr->Elements<u8>(), 16) == 0)
            return true;
    }
    return false;
}

u64 IfByInetAddress(VmThread& t, const u64* a) {
    AdapterList list;
    auto* ad = FindAdapter(list, [&](auto* x) { return HasAddress(t, x, ArgRef(a, 0)); });
    return ad ? Ret(MakeInterface(t, ad)) : 0;
}

u64 IfBound(VmThread& t, const u64* a) {
    AdapterList list;
    return FindAdapter(list, [&](auto* x) { return HasAddress(t, x, ArgRef(a, 0)); }) != nullptr;
}

template <typename F> u64 IfQuery(const u64* a, F&& f) {
    AdapterList list;
    auto* ad = FindAdapter(list, [&](auto* x) { return IndexOf(x) == i32(a[1]); });
    return ad ? f(ad) : 0;
}

u64 IfIsUp(VmThread&, const u64* a) { return IfQuery(a, [](auto* x) { return u64(x->OperStatus == IfOperStatusUp); }); }
u64 IfIsLoopback(VmThread&, const u64* a) {
    return IfQuery(a, [](auto* x) { return u64(x->IfType == IF_TYPE_SOFTWARE_LOOPBACK); });
}
u64 IfMulticast(VmThread&, const u64* a) {
    return IfQuery(a, [](auto* x) { return u64(!(x->Flags & IP_ADAPTER_NO_MULTICAST)); });
}
u64 IfIsP2P(VmThread&, const u64* a) { return IfQuery(a, [](auto* x) { return u64(x->IfType == IF_TYPE_PPP); }); }
u64 IfMtu(VmThread&, const u64* a) { return IfQuery(a, [](auto* x) { return RetInt(i32(x->Mtu)); }); }

u64 IfMac(VmThread& t, const u64* a) {
    AdapterList list;
    auto* ad = FindAdapter(list, [&](auto* x) { return IndexOf(x) == i32(a[2]); });
    if (!ad || ad->PhysicalAddressLength == 0)
        return 0;
    Vm& vm = V(t);
    auto* arr = vm.NewArray(t, vm.ArrayClass(vm.PrimitiveClass(BasicType::Byte)), i32(ad->PhysicalAddressLength));
    if (arr)
        std::memcpy(arr->Elements<u8>(), ad->PhysicalAddress, ad->PhysicalAddressLength);
    return Ret(arr);
}

} // namespace

void RegisterNetNatives(Natives& n) {
    n.Register("java/net/InetAddress", "isIPv4Available", "()Z", True);
    n.Register("java/net/InetAddress", "isIPv6Supported", "()Z", True);
    n.Register("java/net/InetAddress", "init", "()V", Nop);
    n.Register("java/net/Inet4Address", "init", "()V", Nop);
    n.Register("java/net/Inet6Address", "init", "()V", Nop);
    for (std::string_view impl : {"java/net/Inet4AddressImpl", "java/net/Inet6AddressImpl"}) {
        n.Register(impl, "getLocalHostName", "()Ljava/lang/String;", LocalHostName);
        n.Register(impl, "getHostByAddr", "([B)Ljava/lang/String;", HostByAddr);
        n.Register(impl, "isReachable0", "", NotReachable);
    }
    n.Register("java/net/Inet4AddressImpl", "lookupAllHostAddr", "", Lookup4);
    constexpr std::string_view Ch = "sun/nio/ch/Net";
    n.Register(Ch, "isIPv6Available0", "()Z", True);
    n.Register(Ch, "isReusePortAvailable0", "()Z", False);
    n.Register(Ch, "isExclusiveBindAvailable", "()I", MinusOne);
    n.Register(Ch, "shouldShutdownWriteBeforeClose0", "()Z", False);
    n.Register(Ch, "shouldSetBothIPv4AndIPv6Options0", "()Z", True);
    n.Register(Ch, "canIPv6SocketJoinIPv4Group0", "()Z", False);
    n.Register(Ch, "canJoin6WithIPv4Group0", "()Z", False);
    n.Register(Ch, "canUseIPv6OptionsWithIPv4LocalAddress0", "()Z", False);
    n.Register(Ch, "initIDs", "()V", Nop);
    n.Register(Ch, "socket0", "(ZZZZ)I", NetSocket);
    n.Register(Ch, "bind0", "(Ljava/io/FileDescriptor;ZZLjava/net/InetAddress;I)V", NetBind);
    n.Register(Ch, "listen", "(Ljava/io/FileDescriptor;I)V", NetListen);
    n.Register(Ch, "connect0", "(ZLjava/io/FileDescriptor;Ljava/net/InetAddress;I)I", NetConnect);
    n.Register(Ch, "accept", "(Ljava/io/FileDescriptor;Ljava/io/FileDescriptor;[Ljava/net/InetSocketAddress;)I", NetAccept);
    n.Register(Ch, "shutdown", "(Ljava/io/FileDescriptor;I)V", NetShutdown);
    n.Register(Ch, "localPort", "(Ljava/io/FileDescriptor;)I", NetLocalPort);
    n.Register(Ch, "localInetAddress", "(Ljava/io/FileDescriptor;)Ljava/net/InetAddress;", NetLocalAddress);
    n.Register(Ch, "remotePort", "(Ljava/io/FileDescriptor;)I", NetRemotePort);
    n.Register(Ch, "remoteInetAddress", "(Ljava/io/FileDescriptor;)Ljava/net/InetAddress;", NetRemoteAddress);
    n.Register(Ch, "getIntOption0", "(Ljava/io/FileDescriptor;ZII)I", NetGetOption);
    n.Register(Ch, "setIntOption0", "(Ljava/io/FileDescriptor;ZIIIZ)V", NetSetOption);
    n.Register(Ch, "poll", "(Ljava/io/FileDescriptor;IJ)I", NetPoll);
    n.Register(Ch, "pollConnect", "(Ljava/io/FileDescriptor;J)Z", NetPollConnect);
    n.Register(Ch, "available", "(Ljava/io/FileDescriptor;)I", NetAvailable);
    n.Register(Ch, "sendOOB", "(Ljava/io/FileDescriptor;B)I", NetSendOob);
    n.Register(Ch, "discardOOB", "(Ljava/io/FileDescriptor;)Z", False);
    n.Register(Ch, "pollinValue", "()S", PollIn);
    n.Register(Ch, "polloutValue", "()S", PollOut);
    n.Register(Ch, "pollerrValue", "()S", PollErr);
    n.Register(Ch, "pollhupValue", "()S", PollHup);
    n.Register(Ch, "pollnvalValue", "()S", PollNval);
    n.Register(Ch, "pollconnValue", "()S", PollConn);
    n.Register("sun/nio/ch/UnixDomainSockets", "init", "()Z", False);
    n.Register("jdk/net/WindowsSocketOptions", "keepAliveOptionsSupported0", "()Z", False);
    constexpr std::string_view Io = "sun/nio/ch/IOUtil";
    n.Register(Io, "randomBytes", "([B)Z", False);
    n.Register(Io, "write1", "(IB)I", IoWrite1);
    n.Register(Io, "drain", "(I)Z", IoDrain);
    n.Register(Io, "drain1", "(I)I", IoDrain1);
    n.Register(Io, "configureBlocking", "(IZ)V", IoConfigureBlocking);
    n.Register(Io, "setfdVal", "(Ljava/io/FileDescriptor;I)V", IoSetFdVal);
    n.Register(Io, "fdLimit", "()I", IoFdLimit);
    constexpr std::string_view Sd = "sun/nio/ch/SocketDispatcher";
    n.Register(Sd, "read0", "(Ljava/io/FileDescriptor;JI)I", SockRead);
    n.Register(Sd, "readv0", "(Ljava/io/FileDescriptor;JI)J", SockReadv);
    n.Register(Sd, "write0", "(Ljava/io/FileDescriptor;JI)I", SockWrite);
    n.Register(Sd, "writev0", "(Ljava/io/FileDescriptor;JI)J", SockWritev);
    n.Register(Sd, "close0", "(I)V", SockClose);
    constexpr std::string_view Ep = "sun/nio/ch/WEPoll";
    n.Register(Ep, "eventSize", "()I", EpEventSize);
    n.Register(Ep, "eventsOffset", "()I", EpEventsOffset);
    n.Register(Ep, "dataOffset", "()I", EpDataOffset);
    n.Register(Ep, "create", "()J", EpCreate);
    n.Register(Ep, "ctl", "(JIJI)I", EpCtl);
    n.Register(Ep, "wait", "(JJII)I", EpWait);
    n.Register(Ep, "close", "(J)V", EpClose);
    constexpr std::string_view I = "java/net/NetworkInterface";
    n.Register(I, "init", "()V", Nop);
    n.Register(I, "getAll", "", IfGetAll);
    n.Register(I, "getByName0", "", IfByName);
    n.Register(I, "getByIndex0", "", IfByIndex);
    n.Register(I, "getByInetAddress0", "", IfByInetAddress);
    n.Register(I, "boundInetAddress0", "", IfBound);
    n.Register(I, "isUp0", "", IfIsUp);
    n.Register(I, "isLoopback0", "", IfIsLoopback);
    n.Register(I, "supportsMulticast0", "", IfMulticast);
    n.Register(I, "isP2P0", "", IfIsP2P);
    n.Register(I, "getMacAddr0", "", IfMac);
    n.Register(I, "getMTU0", "", IfMtu);
    n.Register("java/net/Inet6AddressImpl", "lookupAllHostAddr", "", Lookup6);
}

} // namespace Rift::Runtime

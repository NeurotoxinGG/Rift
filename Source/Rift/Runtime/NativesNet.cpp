#include "Rift/Runtime/NativeSupport.h"

#include <winsock2.h>
#include <ws2tcpip.h>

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
    n.Register("java/net/Inet6AddressImpl", "lookupAllHostAddr", "", Lookup6);
}

} // namespace Rift::Runtime

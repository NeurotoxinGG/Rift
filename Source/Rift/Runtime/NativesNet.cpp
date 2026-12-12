#include "Rift/Runtime/NativeSupport.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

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
    u64 bytes = vm.Call(t, vm.Method("java/net/InetAddress", "getAddress", "()[B"), {Ret(inet)});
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

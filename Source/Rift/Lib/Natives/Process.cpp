#include "Rift/Lib/Natives/Support.h"

#include <windows.h>
#include <tlhelp32.h>

namespace Rift::Runtime {

namespace {

constexpr i64 InvalidHandle = -1;

std::wstring Wide(VmThread& t, Object* s) {
    if (!s)
        return {};
    std::u16string u = Utf8ToUtf16(Utf8(t, s));
    return {u.begin(), u.end()};
}

std::string Narrow(std::wstring_view w) {
    return Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(w.data()), w.size()));
}

// The system's text for a Win32 error, without the line break and full stop it ends with.
std::string ErrorText(DWORD err) {
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, err, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::wstring w = n && buf ? std::wstring(buf, n) : std::wstring();
    if (buf)
        LocalFree(buf);
    while (!w.empty() && (w.back() == L'\r' || w.back() == L'\n' || w.back() == L' ' || w.back() == L'.'))
        w.pop_back();
    return Narrow(w);
}

// Process times are in 100ns units since 1601; Java wants milliseconds since 1970.
i64 EpochMillis(const FILETIME& ft) {
    u64 v = u64(ft.dwHighDateTime) << 32 | ft.dwLowDateTime;
    return i64(v / 10000) - 11644473600000ll;
}

i64 StartTime(HANDLE h) {
    FILETIME create, exit, kernel, user;
    return GetProcessTimes(h, &create, &exit, &kernel, &user) ? EpochMillis(create) : 0;
}

// Waits for an object while the thread is safe for the collector, giving up early when it is interrupted. Returns
// false after an interrupt, which it clears and turns into InterruptedException.
bool WaitInterruptibly(VmThread& t, HANDLE h, i64 millis) {
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(millis);
    for (;;) {
        if (t.interrupted) {
            V(t).ClearInterrupt(t);
            Throw(t, "java/lang/InterruptedException");
            return false;
        }
        DWORD slice = 20;
        if (millis >= 0) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (left.count() <= 0)
                return true;
            slice = DWORD(std::min<i64>(left.count(), 20));
        }
        DWORD rc;
        {
            Blocking b(V(t).Lock());
            rc = WaitForSingleObject(h, slice);
        }
        if (rc != WAIT_TIMEOUT)
            return true;
    }
}

// java.lang.ProcessImpl (Windows)

// create(cmd, envBlock, dir, stdHandles, redirectErrorStream): stdHandles holds a handle for the child to inherit,
// or -1 for a pipe, whose parent end replaces it; on return a handle the child inherited reads -1.
u64 Create(VmThread& t, const u64* a) {
    std::wstring cmd = Wide(t, ArgRef(a, 0));
    Object* envObj = ArgRef(a, 1);
    std::wstring env = Wide(t, envObj);
    Object* dirObj = ArgRef(a, 2);
    std::wstring dir = Wide(t, dirObj);
    auto* handles = static_cast<Array*>(ArgRef(a, 3));
    bool redirect = a[4] & 1;
    i64* h = handles->Elements<i64>();

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    HANDLE child[3] = {};
    HANDLE parent[3] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    bool ownChild[3] = {};
    auto cleanup = [&] {
        for (int i = 0; i < 3; ++i) {
            if (ownChild[i])
                CloseHandle(child[i]);
            if (parent[i] != INVALID_HANDLE_VALUE)
                CloseHandle(parent[i]);
        }
    };
    for (int i = 0; i < 3; ++i) {
        if (i == 2 && redirect) {
            child[2] = child[1];
            continue;
        }
        if (h[i] == InvalidHandle) {
            HANDLE r, w;
            if (!CreatePipe(&r, &w, &sa, 4096)) {
                DWORD err = GetLastError();
                cleanup();
                return Throw(t, "java/io/IOException", std::format("CreatePipe error={}, {}", err, ErrorText(err)));
            }
            child[i] = i == 0 ? r : w;
            parent[i] = i == 0 ? w : r;
            ownChild[i] = true;
            SetHandleInformation(parent[i], HANDLE_FLAG_INHERIT, 0);
        } else {
            child[i] = reinterpret_cast<HANDLE>(h[i]);
            SetHandleInformation(child[i], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        }
    }
    si.hStdInput = child[0];
    si.hStdOutput = child[1];
    si.hStdError = child[2];

    PROCESS_INFORMATION pi{};
    BOOL ok;
    {
        Blocking b(V(t).Lock());
        ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                            envObj ? env.data() : nullptr, dirObj ? dir.c_str() : nullptr, &si, &pi);
    }
    if (!ok) {
        DWORD err = GetLastError();
        cleanup();
        return Throw(t, "java/io/IOException", std::format("CreateProcess error={}, {}", err, ErrorText(err)));
    }
    CloseHandle(pi.hThread);
    for (int i = 0; i < 3; ++i) {
        if (ownChild[i])
            CloseHandle(child[i]);
        h[i] = parent[i] == INVALID_HANDLE_VALUE ? InvalidHandle : reinterpret_cast<i64>(parent[i]);
    }
    return RetLong(reinterpret_cast<i64>(pi.hProcess));
}

u64 GetExitCodeProcess(VmThread& t, const u64* a) {
    DWORD code;
    if (!::GetExitCodeProcess(reinterpret_cast<HANDLE>(a[0]), &code)) {
        DWORD err = GetLastError();
        return Throw(t, "java/lang/InternalError", std::format("GetExitCodeProcess error={}, {}", err, ErrorText(err)));
    }
    return RetInt(i32(code));
}

u64 GetStillActive(VmThread&, const u64*) { return RetInt(STILL_ACTIVE); }

u64 WaitForInterruptibly(VmThread& t, const u64* a) {
    WaitInterruptibly(t, reinterpret_cast<HANDLE>(a[0]), -1);
    return 0;
}

u64 WaitForTimeoutInterruptibly(VmThread& t, const u64* a) {
    WaitInterruptibly(t, reinterpret_cast<HANDLE>(a[0]), std::max<i64>(ArgLong(a, 1), 0));
    return 0;
}

u64 TerminateProcess(VmThread&, const u64* a) {
    ::TerminateProcess(reinterpret_cast<HANDLE>(a[0]), 1);
    return 0;
}

u64 GetProcessId0(VmThread&, const u64* a) { return RetInt(i32(GetProcessId(reinterpret_cast<HANDLE>(a[0])))); }

u64 IsProcessAlive(VmThread&, const u64* a) {
    DWORD code;
    return ::GetExitCodeProcess(reinterpret_cast<HANDLE>(a[0]), &code) && code == STILL_ACTIVE;
}

u64 CloseHandle0(VmThread&, const u64* a) { return CloseHandle(reinterpret_cast<HANDLE>(a[0])) != 0; }

u64 OpenForAtomicAppend(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 0));
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return Throw(t, "java/io/IOException", std::format("CreateFile error={}, {}", err, ErrorText(err)));
    }
    return RetLong(reinterpret_cast<i64>(h));
}

// java.lang.ProcessHandleImpl (Windows)

// The start time of a live process, -1 for one that is gone, 0 when it cannot be told.
u64 IsAlive0(VmThread&, const u64* a) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(a[0]));
    if (!h)
        return RetLong(GetLastError() == ERROR_ACCESS_DENIED ? 0 : -1);
    DWORD code;
    i64 r = ::GetExitCodeProcess(h, &code) && code != STILL_ACTIVE ? -1 : StartTime(h);
    CloseHandle(h);
    return RetLong(r);
}

struct ProcessEntry {
    i64 pid, ppid;
};

std::vector<ProcessEntry> Snapshot() {
    std::vector<ProcessEntry> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return out;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL more = Process32FirstW(snap, &e); more; more = Process32NextW(snap, &e))
        out.push_back({i64(e.th32ProcessID), i64(e.th32ParentProcessID)});
    CloseHandle(snap);
    return out;
}

i64 StartTimeOf(i64 pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!h)
        return 0;
    i64 s = StartTime(h);
    CloseHandle(h);
    return s;
}

u64 Parent0(VmThread&, const u64* a) {
    i64 pid = ArgLong(a, 0), start = ArgLong(a, 1);
    if (start && StartTimeOf(pid) != start)
        return RetLong(-1);
    for (const ProcessEntry& e : Snapshot())
        if (e.pid == pid) {
            // A parent that started after its child is a later process that reused the id.
            i64 ps = StartTimeOf(e.ppid);
            return RetLong(ps && start && ps > start ? -1 : e.ppid);
        }
    return RetLong(-1);
}

// getProcessPids0(pid, pids, ppids, startTimes): the children of pid, or every process when pid is 0; returns how
// many there are, which may exceed the arrays.
u64 GetProcessPids0(VmThread&, const u64* a) {
    i64 pid = ArgLong(a, 0);
    auto* pids = static_cast<Array*>(ArgRef(a, 1));
    auto* ppids = static_cast<Array*>(ArgRef(a, 2));
    auto* starts = static_cast<Array*>(ArgRef(a, 3));
    i32 count = 0;
    for (const ProcessEntry& e : Snapshot()) {
        if (pid && e.ppid != pid)
            continue;
        if (count < pids->length) {
            pids->Elements<i64>()[count] = e.pid;
            if (ppids)
                ppids->Elements<i64>()[count] = e.ppid;
            if (starts)
                starts->Elements<i64>()[count] = StartTimeOf(e.pid);
        }
        ++count;
    }
    return RetInt(count);
}

u64 Destroy0(VmThread&, const u64* a) {
    i64 pid = ArgLong(a, 0), start = ArgLong(a, 1);
    HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!h)
        return 0;
    bool ok = (!start || StartTime(h) == start) && ::TerminateProcess(h, 1);
    CloseHandle(h);
    return ok;
}

u64 WaitForProcessExit0(VmThread& t, const u64* a) {
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(a[0]));
    if (!h)
        return RetInt(-1);
    {
        Blocking b(V(t).Lock());
        WaitForSingleObject(h, INFINITE);
    }
    DWORD code = 0;
    ::GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return RetInt(i32(code));
}

std::string ProcessUser(HANDLE process) {
    HANDLE token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token))
        return {};
    std::string user;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<u8> buf(size);
    if (size && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
        wchar_t name[256], domain[256];
        DWORD nn = 256, dn = 256;
        SID_NAME_USE use;
        if (LookupAccountSidW(nullptr, reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, name, &nn, domain, &dn,
                              &use))
            user = Narrow(domain) + "\\" + Narrow(name);
    }
    CloseHandle(token);
    return user;
}

// ProcessHandleImpl.Info.info0: fills in the command, start time, CPU time and user of a process. Windows does not
// report another process's arguments, so those stay null as in HotSpot.
u64 Info0(VmThread& t, const u64* a) {
    Object* info = ArgRef(a, 0);
    i64 pid = ArgLong(a, 1);
    constexpr std::string_view I = "java/lang/ProcessHandleImpl$Info";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!h)
        return 0;
    RootScope roots(t);
    roots(info);
    FILETIME create, exit, kernel, user;
    if (GetProcessTimes(h, &create, &exit, &kernel, &user)) {
        info->At<i64>(Off(t, I, "startTime")) = EpochMillis(create);
        u64 k = u64(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime;
        u64 u = u64(user.dwHighDateTime) << 32 | user.dwLowDateTime;
        info->At<i64>(Off(t, I, "totalTime")) = i64((k + u) * 100);
    }
    wchar_t image[MAX_PATH * 4];
    DWORD len = DWORD(std::size(image));
    if (QueryFullProcessImageNameW(h, 0, image, &len)) {
        Object* s = Str(t, Narrow({image, len}));
        info->At<Object*>(Off(t, I, "command")) = s;
    }
    std::string owner = ProcessUser(h);
    CloseHandle(h);
    if (!owner.empty()) {
        Object* s = Str(t, owner);
        info->At<Object*>(Off(t, I, "user")) = s;
    }
    return 0;
}

u64 Noop(VmThread&, const u64*) { return 0; }

} // namespace

void RegisterProcessNatives(Natives& n) {
    constexpr std::string_view P = "java/lang/ProcessImpl";
    n.Register(P, "create", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[JZ)J", Create);
    n.Register(P, "getExitCodeProcess", "(J)I", GetExitCodeProcess);
    n.Register(P, "getStillActive", "()I", GetStillActive);
    n.Register(P, "waitForInterruptibly", "(J)V", WaitForInterruptibly);
    n.Register(P, "waitForTimeoutInterruptibly", "(JJ)V", WaitForTimeoutInterruptibly);
    n.Register(P, "terminateProcess", "(J)V", TerminateProcess);
    n.Register(P, "getProcessId0", "(J)I", GetProcessId0);
    n.Register(P, "isProcessAlive", "(J)Z", IsProcessAlive);
    n.Register(P, "closeHandle", "(J)Z", CloseHandle0);
    n.Register(P, "openForAtomicAppend", "(Ljava/lang/String;)J", OpenForAtomicAppend);
    constexpr std::string_view H = "java/lang/ProcessHandleImpl";
    n.Register(H, "isAlive0", "(J)J", IsAlive0);
    n.Register(H, "parent0", "(JJ)J", Parent0);
    n.Register(H, "getProcessPids0", "(J[J[J[J)I", GetProcessPids0);
    n.Register(H, "destroy0", "(JJZ)Z", Destroy0);
    n.Register(H, "waitForProcessExit0", "(JZ)I", WaitForProcessExit0);
    n.Register("java/lang/ProcessHandleImpl$Info", "initIDs", "()V", Noop);
    n.Register("java/lang/ProcessHandleImpl$Info", "info0", "(J)V", Info0);
}

} // namespace Rift::Runtime

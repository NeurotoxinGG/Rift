#include <algorithm>
#include "Rift/Runtime/NativeSupport.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>

namespace Rift::Runtime {

namespace {

constexpr std::string_view D = "sun/nio/fs/WindowsNativeDispatcher";

const wchar_t* W(u64 address) { return reinterpret_cast<const wchar_t*>(address); }
HANDLE H(u64 v) { return reinterpret_cast<HANDLE>(v); }
u64 FromHandle(HANDLE h) { return u64(reinterpret_cast<uintptr_t>(h)); }

Object* WideString(VmThread& t, const wchar_t* s, usize n) {
    return V(t).NewString(t, std::u16string_view(reinterpret_cast<const char16_t*>(s), n));
}
Object* WideString(VmThread& t, const wchar_t* s) { return WideString(t, s, wcslen(s)); }

u64 Fail(VmThread& t, DWORD error = GetLastError()) {
    Vm& vm = V(t);
    RClass* c = vm.Class("sun/nio/fs/WindowsException");
    if (!vm.Initialize(t, c))
        return 0;
    RootScope roots(t);
    Object* e = roots(vm.New(t, c));
    vm.Call(t, vm.Method("sun/nio/fs/WindowsException", "<init>", "(I)V"), {Ret(e), u64(i64(i32(error)))});
    if (!t.exception)
        t.exception = e;
    return 0;
}

u64 Init(VmThread&, const u64*) { return 0; }

u64 CreateEvent(VmThread& t, const u64* a) {
    HANDLE h = CreateEventW(nullptr, a[0] & 1, a[1] & 1, nullptr);
    return h ? FromHandle(h) : Fail(t);
}

u64 CreateFile0(VmThread& t, const u64* a) {
    HANDLE h = CreateFileW(W(a[0]), DWORD(a[1]), DWORD(a[2]), reinterpret_cast<LPSECURITY_ATTRIBUTES>(a[3]),
                           DWORD(a[4]), DWORD(a[5]), nullptr);
    return h == INVALID_HANDLE_VALUE ? Fail(t) : FromHandle(h);
}

u64 CloseHandleFn(VmThread&, const u64* a) {
    CloseHandle(H(a[0]));
    return 0;
}

u64 DeleteFile0(VmThread& t, const u64* a) { return DeleteFileW(W(a[0])) ? 0 : Fail(t); }
u64 CreateDirectory0(VmThread& t, const u64* a) {
    return CreateDirectoryW(W(a[0]), reinterpret_cast<LPSECURITY_ATTRIBUTES>(a[1])) ? 0 : Fail(t);
}
u64 RemoveDirectory0(VmThread& t, const u64* a) { return RemoveDirectoryW(W(a[0])) ? 0 : Fail(t); }

u64 GetFileSizeExFn(VmThread& t, const u64* a) {
    LARGE_INTEGER size;
    return GetFileSizeEx(H(a[0]), &size) ? RetLong(size.QuadPart) : Fail(t);
}

void CopyFindData(const WIN32_FIND_DATAW& d, u64 address) {
    // Layout expected by WindowsFileAttributes.fromFindData: the raw WIN32_FIND_DATAW.
    std::memcpy(reinterpret_cast<void*>(address), &d, sizeof(d));
}

u64 FindFirstFile0(VmThread& t, const u64* a) {
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(W(a[0]), &d);
    if (h == INVALID_HANDLE_VALUE)
        return Fail(t);
    Object* obj = ArgRef(a, 1);
    std::string_view cls = "sun/nio/fs/WindowsNativeDispatcher$FirstFile";
    obj->At<i64>(Off(t, cls, "handle")) = i64(FromHandle(h));
    obj->At<i32>(Off(t, cls, "attributes")) = i32(d.dwFileAttributes);
    Object* name = WideString(t, d.cFileName);
    obj->At<Object*>(Off(t, cls, "name")) = name;
    return 0;
}

u64 FindFirstFile1(VmThread& t, const u64* a) {
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(W(a[0]), &d);
    if (h == INVALID_HANDLE_VALUE)
        return Fail(t);
    CopyFindData(d, a[1]);
    return FromHandle(h);
}

u64 FindNextFile0(VmThread& t, const u64* a) {
    WIN32_FIND_DATAW d;
    if (!FindNextFileW(H(a[0]), &d)) {
        DWORD e = GetLastError();
        return e == ERROR_NO_MORE_FILES ? 0 : Fail(t, e);
    }
    CopyFindData(d, a[1]);
    return Ret(WideString(t, d.cFileName));
}

u64 FindCloseFn(VmThread& t, const u64* a) { return FindClose(H(a[0])) ? 0 : Fail(t); }

u64 GetFileInformationByHandle0(VmThread& t, const u64* a) {
    return GetFileInformationByHandle(H(a[0]), reinterpret_cast<LPBY_HANDLE_FILE_INFORMATION>(a[1])) ? 0 : Fail(t);
}

u64 CopyFileEx0(VmThread& t, const u64* a) {
    BOOL ok;
    {
        Blocking b(V(t).Lock());
        ok = CopyFileExW(W(a[0]), W(a[1]), nullptr, nullptr, reinterpret_cast<LPBOOL>(a[3]), DWORD(a[2]));
    }
    return ok ? 0 : Fail(t);
}

u64 MoveFileEx0(VmThread& t, const u64* a) { return MoveFileExW(W(a[0]), W(a[1]), DWORD(a[2])) ? 0 : Fail(t); }

u64 GetFileAttributes0(VmThread& t, const u64* a) {
    DWORD attrs = GetFileAttributesW(W(a[0]));
    return attrs == INVALID_FILE_ATTRIBUTES ? Fail(t) : RetInt(i32(attrs));
}

u64 SetFileAttributes0(VmThread& t, const u64* a) { return SetFileAttributesW(W(a[0]), DWORD(a[1])) ? 0 : Fail(t); }

u64 GetFileAttributesEx0(VmThread& t, const u64* a) {
    return GetFileAttributesExW(W(a[0]), GetFileExInfoStandard, reinterpret_cast<void*>(a[1])) ? 0 : Fail(t);
}

u64 SetFileTime0(VmThread& t, const u64* a) {
    auto ft = [](u64 v, FILETIME& f) -> FILETIME* {
        if (i64(v) == -1)
            return nullptr;
        f.dwLowDateTime = DWORD(v);
        f.dwHighDateTime = DWORD(v >> 32);
        return &f;
    };
    FILETIME c, la, lw;
    return SetFileTime(H(a[0]), ft(a[1], c), ft(a[2], la), ft(a[3], lw)) ? 0 : Fail(t);
}

u64 SetEndOfFileFn(VmThread& t, const u64* a) { return SetEndOfFile(H(a[0])) ? 0 : Fail(t); }
u64 GetLogicalDrivesFn(VmThread& t, const u64*) {
    DWORD d = GetLogicalDrives();
    return d ? RetInt(i32(d)) : Fail(t);
}

u64 GetVolumeInformation0(VmThread& t, const u64* a) {
    wchar_t volume[MAX_PATH + 1], fs[MAX_PATH + 1];
    DWORD serial, maxLen, flags;
    if (!GetVolumeInformationW(W(a[0]), volume, MAX_PATH + 1, &serial, &maxLen, &flags, fs, MAX_PATH + 1))
        return Fail(t);
    Object* obj = ArgRef(a, 1);
    RootScope roots(t);
    roots(obj);
    std::string_view cls = "sun/nio/fs/WindowsNativeDispatcher$VolumeInformation";
    Object* fsName = roots(WideString(t, fs));
    Object* volName = roots(WideString(t, volume));
    obj->At<Object*>(Off(t, cls, "fileSystemName")) = fsName;
    obj->At<Object*>(Off(t, cls, "volumeName")) = volName;
    obj->At<i32>(Off(t, cls, "volumeSerialNumber")) = i32(serial);
    obj->At<i32>(Off(t, cls, "flags")) = i32(flags);
    return 0;
}

u64 GetDriveType0(VmThread&, const u64* a) { return RetInt(i32(GetDriveTypeW(W(a[0])))); }

u64 GetDiskFreeSpaceEx0(VmThread& t, const u64* a) {
    ULARGE_INTEGER avail, total, free;
    if (!GetDiskFreeSpaceExW(W(a[0]), &avail, &total, &free))
        return Fail(t);
    Object* obj = ArgRef(a, 1);
    std::string_view cls = "sun/nio/fs/WindowsNativeDispatcher$DiskFreeSpace";
    obj->At<i64>(Off(t, cls, "freeBytesAvailable")) = i64(avail.QuadPart);
    obj->At<i64>(Off(t, cls, "totalNumberOfBytes")) = i64(total.QuadPart);
    obj->At<i64>(Off(t, cls, "totalNumberOfFreeBytes")) = i64(free.QuadPart);
    return 0;
}

u64 GetDiskFreeSpace0(VmThread& t, const u64* a) {
    DWORD sectors, bytes, freeClusters, totalClusters;
    if (!GetDiskFreeSpaceW(W(a[0]), &sectors, &bytes, &freeClusters, &totalClusters))
        return Fail(t);
    ArgRef(a, 1)->At<i64>(Off(t, "sun/nio/fs/WindowsNativeDispatcher$DiskFreeSpace", "bytesPerSector")) = bytes;
    return 0;
}

u64 GetVolumePathName0(VmThread& t, const u64* a) {
    wchar_t buf[MAX_PATH + 1];
    return GetVolumePathNameW(W(a[0]), buf, MAX_PATH + 1) ? Ret(WideString(t, buf)) : Fail(t);
}

u64 GetFullPathName0(VmThread& t, const u64* a) {
    DWORD n = GetFullPathNameW(W(a[0]), 0, nullptr, nullptr);
    if (!n)
        return Fail(t);
    std::wstring buf(n, L'\0');
    n = GetFullPathNameW(W(a[0]), n, buf.data(), nullptr);
    return n ? Ret(WideString(t, buf.c_str(), n)) : Fail(t);
}

u64 GetFinalPathNameByHandleFn(VmThread& t, const u64* a) {
    DWORD n = GetFinalPathNameByHandleW(H(a[0]), nullptr, 0, 0);
    if (!n)
        return Fail(t);
    std::wstring buf(n, L'\0');
    n = GetFinalPathNameByHandleW(H(a[0]), buf.data(), n, 0);
    return n ? Ret(WideString(t, buf.c_str(), n)) : Fail(t);
}

u64 FormatMessageFn(VmThread& t, const u64* a) {
    wchar_t buf[1024];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(a[0]), 0, buf,
                             1024, nullptr);
    if (!n)
        return 0;
    while (n && (buf[n - 1] == L'\n' || buf[n - 1] == L'\r' || buf[n - 1] == L'.'))
        --n;
    return Ret(WideString(t, buf, n));
}

u64 LocalFreeFn(VmThread&, const u64* a) {
    LocalFree(reinterpret_cast<HLOCAL>(a[0]));
    return 0;
}

u64 CurrentProcess(VmThread&, const u64*) { return FromHandle(GetCurrentProcess()); }
u64 CurrentThreadHandle(VmThread&, const u64*) { return FromHandle(GetCurrentThread()); }

u64 CreateSymbolicLink0(VmThread& t, const u64* a) {
    return CreateSymbolicLinkW(W(a[0]), W(a[1]), DWORD(a[2]) | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) ? 0
                                                                                                              : Fail(t);
}

u64 CreateHardLink0(VmThread& t, const u64* a) { return CreateHardLinkW(W(a[0]), W(a[1]), nullptr) ? 0 : Fail(t); }

u64 GetReparsePoint(VmThread& t, const u64* a) {
    DWORD bytes;
    return DeviceIoControl(H(a[0]), FSCTL_GET_REPARSE_POINT, nullptr, 0, reinterpret_cast<void*>(a[1]), DWORD(a[2]),
                           &bytes, nullptr)
               ? 0
               : Fail(t);
}

u64 SetSparse(VmThread& t, const u64* a) {
    DWORD bytes;
    return DeviceIoControl(H(a[0]), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytes, nullptr) ? 0 : Fail(t);
}

// sun.nio.ch.FileDispatcherImpl / IOUtil for file channels.

HANDLE FdHandle(VmThread& t, Object* fd) {
    return reinterpret_cast<HANDLE>(fd->At<i64>(Off(t, "java/io/FileDescriptor", "handle")));
}

u64 ChRead0(VmThread& t, const u64* a) {
    DWORD got = 0;
    BOOL ok;
    {
        Blocking b(V(t).Lock());
        ok = ReadFile(FdHandle(t, ArgRef(a, 0)), reinterpret_cast<void*>(a[1]), DWORD(a[2]), &got, nullptr);
    }
    if (!ok) {
        DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF || e == ERROR_BROKEN_PIPE)
            return RetInt(-1);
        return Throw(t, "java/io/IOException", "Read failed");
    }
    return RetInt(got == 0 && a[2] ? -1 : i32(got));
}

u64 ChPread0(VmThread& t, const u64* a) {
    OVERLAPPED ov{};
    u64 pos = a[3];
    ov.Offset = DWORD(pos);
    ov.OffsetHigh = DWORD(pos >> 32);
    DWORD got = 0;
    if (!ReadFile(FdHandle(t, ArgRef(a, 0)), reinterpret_cast<void*>(a[1]), DWORD(a[2]), &got, &ov)) {
        DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF)
            return RetInt(-1);
        return Throw(t, "java/io/IOException", "Read failed");
    }
    return RetInt(got == 0 && a[2] ? -1 : i32(got));
}

u64 ChWrite0(VmThread& t, const u64* a) {
    DWORD put = 0;
    HANDLE h = FdHandle(t, ArgRef(a, 0));
    if (a[3] & 1)
        SetFilePointer(h, 0, nullptr, FILE_END);
    if (!WriteFile(h, reinterpret_cast<void*>(a[1]), DWORD(a[2]), &put, nullptr))
        return Throw(t, "java/io/IOException", "Write failed");
    return RetInt(i32(put));
}

u64 ChPwrite0(VmThread& t, const u64* a) {
    OVERLAPPED ov{};
    u64 pos = a[3];
    ov.Offset = DWORD(pos);
    ov.OffsetHigh = DWORD(pos >> 32);
    DWORD put = 0;
    if (!WriteFile(FdHandle(t, ArgRef(a, 0)), reinterpret_cast<void*>(a[1]), DWORD(a[2]), &put, &ov))
        return Throw(t, "java/io/IOException", "Write failed");
    return RetInt(i32(put));
}

u64 ChSeek0(VmThread& t, const u64* a) {
    LARGE_INTEGER dist, pos;
    dist.QuadPart = i64(a[1]) < 0 ? 0 : i64(a[1]);
    DWORD method = i64(a[1]) < 0 ? FILE_CURRENT : FILE_BEGIN;
    if (!SetFilePointerEx(FdHandle(t, ArgRef(a, 0)), dist, &pos, method))
        return Throw(t, "java/io/IOException", "Seek failed");
    return RetLong(pos.QuadPart);
}

u64 ChSize0(VmThread& t, const u64* a) {
    LARGE_INTEGER size;
    if (!GetFileSizeEx(FdHandle(t, ArgRef(a, 0)), &size))
        return Throw(t, "java/io/IOException", "Size failed");
    return RetLong(size.QuadPart);
}

u64 ChAvailable0(VmThread& t, const u64* a) {
    HANDLE h = FdHandle(t, ArgRef(a, 0));
    switch (GetFileType(h)) {
    case FILE_TYPE_DISK: {
        LARGE_INTEGER size, pos, zero{};
        if (!GetFileSizeEx(h, &size) || !SetFilePointerEx(h, zero, &pos, FILE_CURRENT))
            return Throw(t, "java/io/IOException", "Available failed");
        i64 left = size.QuadPart - pos.QuadPart;
        return RetInt(i32(std::clamp<i64>(left, 0, INT32_MAX)));
    }
    case FILE_TYPE_PIPE: {
        DWORD n = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &n, nullptr))
            return RetInt(0);
        return RetInt(i32(std::min<DWORD>(n, INT32_MAX)));
    }
    default:
        return RetInt(0);
    }
}

u64 ChTruncate0(VmThread& t, const u64* a) {
    HANDLE h = FdHandle(t, ArgRef(a, 0));
    LARGE_INTEGER pos;
    pos.QuadPart = i64(a[1]);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) || !SetEndOfFile(h))
        return Throw(t, "java/io/IOException", "Truncation failed");
    return 0;
}

u64 ChForce0(VmThread&, const u64*) { return 0; }
u64 ChAllocationGranularity(VmThread&, const u64*) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return RetLong(si.dwAllocationGranularity);
}
u64 ChMaxDirectTransferSize(VmThread&, const u64*) { return RetInt(INT32_MAX); }
u64 ChIsOther(VmThread& t, const u64* a) { return GetFileType(FdHandle(t, ArgRef(a, 0))) != FILE_TYPE_DISK; }

u64 ChClose0(VmThread& t, const u64* a) {
    Object* fd = ArgRef(a, 0);
    HANDLE h = FdHandle(t, fd);
    if (h && h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    fd->At<i64>(Off(t, "java/io/FileDescriptor", "handle")) = -1;
    return 0;
}

u64 ChDuplicateHandle(VmThread& t, const u64* a) {
    HANDLE out;
    if (!DuplicateHandle(GetCurrentProcess(), H(a[0]), GetCurrentProcess(), &out, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return Throw(t, "java/io/IOException", "DuplicateHandle failed");
    return FromHandle(out);
}

u64 GetNativeMap(VmThread& t, const u64* a) {
    static std::unordered_map<std::string, std::pair<void*, i64>> maps;
    std::string path = Utf8(t, ArgRef(a, 0));
    auto it = maps.find(path);
    if (it == maps.end()) {
        std::u16string w = Utf8ToUtf16(path);
        HANDLE f = CreateFileW(reinterpret_cast<const wchar_t*>(w.c_str()), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            return 0;
        LARGE_INTEGER size;
        GetFileSizeEx(f, &size);
        HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        CloseHandle(f);
        if (!m)
            return 0;
        void* view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(m);
        if (!view)
            return 0;
        it = maps.emplace(path, std::make_pair(view, i64(size.QuadPart))).first;
    }
    return Ret(NewDirectBuffer(t, it->second.first, it->second.second));
}

u64 ChLock0(VmThread&, const u64*) { return RetInt(0); }
u64 ChRelease0(VmThread&, const u64*) { return 0; }

// map0(fd, prot, position, length, isSync): a view of the file; read only, shared read-write or private copy on write.
u64 ChMap0(VmThread& t, const u64* a) {
    i32 prot = i32(a[1]);
    u64 position = a[2], length = a[3];
    DWORD protect = prot == 0 ? PAGE_READONLY : prot == 1 ? PAGE_READWRITE : PAGE_WRITECOPY;
    DWORD access = prot == 0 ? FILE_MAP_READ : prot == 1 ? FILE_MAP_WRITE : FILE_MAP_COPY;
    u64 end = position + length;
    HANDLE mapping =
        CreateFileMappingW(FdHandle(t, ArgRef(a, 0)), nullptr, protect, DWORD(end >> 32), DWORD(end), nullptr);
    if (!mapping)
        return Throw(t, "java/io/IOException", "Map failed");
    void* view = MapViewOfFile(mapping, access, DWORD(position >> 32), DWORD(position), SIZE_T(length));
    DWORD error = GetLastError();
    CloseHandle(mapping);
    if (!view)
        return error == ERROR_NOT_ENOUGH_MEMORY ? Throw(t, "java/lang/OutOfMemoryError", "Map failed")
                                                : Throw(t, "java/io/IOException", "Map failed");
    return reinterpret_cast<u64>(view);
}

u64 ChUnmap0(VmThread&, const u64* a) { return RetInt(UnmapViewOfFile(reinterpret_cast<void*>(a[0])) ? 0 : -1); }

// readv0 and writev0 take an array of {address, length} pairs.
u64 ChReadv0(VmThread& t, const u64* a) {
    auto* iov = reinterpret_cast<const u64*>(a[1]);
    i64 total = 0;
    for (i32 i = 0; i < i32(a[2]); ++i) {
        u64 args[] = {a[0], iov[i * 2], iov[i * 2 + 1]};
        i32 n = i32(ChRead0(t, args));
        if (t.exception)
            return 0;
        if (n < 0)
            return RetLong(total ? total : -1);
        total += n;
        if (u64(n) < iov[i * 2 + 1])
            break;
    }
    return RetLong(total);
}

u64 ChWritev0(VmThread& t, const u64* a) {
    auto* iov = reinterpret_cast<const u64*>(a[1]);
    i64 total = 0;
    for (i32 i = 0; i < i32(a[2]); ++i) {
        u64 args[] = {a[0], iov[i * 2], iov[i * 2 + 1], i == 0 ? a[3] : 0};
        i32 n = i32(ChWrite0(t, args));
        if (t.exception)
            return 0;
        total += n;
        if (u64(n) < iov[i * 2 + 1])
            break;
    }
    return RetLong(total);
}

// IOStatus.UNSUPPORTED: the channel copies through a buffer instead.
u64 ChTransferTo0(VmThread&, const u64*) { return RetLong(-4); }

u64 MappedIsLoaded0(VmThread&, const u64*) { return 1; }
u64 MappedNoop(VmThread&, const u64*) { return 0; }

u64 MappedForce0(VmThread& t, const u64* a) {
    if (!FlushViewOfFile(reinterpret_cast<void*>(a[1]), SIZE_T(a[2])))
        return Throw(t, "java/io/IOException", "Flush failed");
    if (Object* fd = ArgRef(a, 0))
        FlushFileBuffers(FdHandle(t, fd));
    return 0;
}

} // namespace

void RegisterNioFsNatives(Natives& n) {
    n.Register(D, "init", "()I", Init);
    n.Register(D, "CreateEvent", "", CreateEvent);
    n.Register(D, "CreateFile0", "", CreateFile0);
    n.Register(D, "CloseHandle", "", CloseHandleFn);
    n.Register(D, "DeleteFile0", "", DeleteFile0);
    n.Register(D, "CreateDirectory0", "", CreateDirectory0);
    n.Register(D, "RemoveDirectory0", "", RemoveDirectory0);
    n.Register(D, "GetFileSizeEx", "", GetFileSizeExFn);
    n.Register(D, "FindFirstFile0", "", FindFirstFile0);
    n.Register(D, "FindFirstFile1", "", FindFirstFile1);
    n.Register(D, "FindNextFile0", "", FindNextFile0);
    n.Register(D, "FindClose", "", FindCloseFn);
    n.Register(D, "GetFileInformationByHandle0", "", GetFileInformationByHandle0);
    n.Register(D, "CopyFileEx0", "", CopyFileEx0);
    n.Register(D, "MoveFileEx0", "", MoveFileEx0);
    n.Register(D, "GetFileAttributes0", "", GetFileAttributes0);
    n.Register(D, "SetFileAttributes0", "", SetFileAttributes0);
    n.Register(D, "GetFileAttributesEx0", "", GetFileAttributesEx0);
    n.Register(D, "SetFileTime0", "", SetFileTime0);
    n.Register(D, "SetEndOfFile", "", SetEndOfFileFn);
    n.Register(D, "GetLogicalDrives", "", GetLogicalDrivesFn);
    n.Register(D, "GetVolumeInformation0", "", GetVolumeInformation0);
    n.Register(D, "GetDriveType0", "", GetDriveType0);
    n.Register(D, "GetDiskFreeSpaceEx0", "", GetDiskFreeSpaceEx0);
    n.Register(D, "GetDiskFreeSpace0", "", GetDiskFreeSpace0);
    n.Register(D, "GetVolumePathName0", "", GetVolumePathName0);
    n.Register(D, "GetFullPathName0", "", GetFullPathName0);
    n.Register(D, "GetFinalPathNameByHandle", "", GetFinalPathNameByHandleFn);
    n.Register(D, "FormatMessage", "", FormatMessageFn);
    n.Register(D, "LocalFree", "", LocalFreeFn);
    n.Register(D, "GetCurrentProcess", "", CurrentProcess);
    n.Register(D, "GetCurrentThread", "", CurrentThreadHandle);
    n.Register(D, "CreateSymbolicLink0", "", CreateSymbolicLink0);
    n.Register(D, "CreateHardLink0", "", CreateHardLink0);
    n.Register(D, "DeviceIoControlGetReparsePoint", "", GetReparsePoint);
    n.Register(D, "DeviceIoControlSetSparse", "", SetSparse);

    n.Register("jdk/internal/jimage/NativeImageBuffer", "getNativeMap", "", GetNativeMap);

    constexpr std::string_view F = "sun/nio/ch/FileDispatcherImpl";
    n.Register(F, "read0", "", ChRead0);
    n.Register(F, "pread0", "", ChPread0);
    n.Register(F, "write0", "", ChWrite0);
    n.Register(F, "pwrite0", "", ChPwrite0);
    n.Register(F, "seek0", "", ChSeek0);
    n.Register(F, "size0", "", ChSize0);
    n.Register(F, "available0", "", ChAvailable0);
    n.Register(F, "truncate0", "", ChTruncate0);
    n.Register(F, "force0", "", ChForce0);
    n.Register(F, "allocationGranularity0", "", ChAllocationGranularity);
    n.Register(F, "maxDirectTransferSize0", "", ChMaxDirectTransferSize);
    n.Register(F, "isOther0", "", ChIsOther);
    n.Register(F, "close0", "", ChClose0);
    n.Register(F, "duplicateHandle", "", ChDuplicateHandle);
    n.Register(F, "lock0", "", ChLock0);
    n.Register(F, "release0", "", ChRelease0);
    n.Register(F, "map0", "", ChMap0);
    n.Register(F, "unmap0", "", ChUnmap0);
    n.Register(F, "readv0", "", ChReadv0);
    n.Register(F, "writev0", "", ChWritev0);
    n.Register(F, "transferTo0", "", ChTransferTo0);
    constexpr std::string_view M = "java/nio/MappedMemoryUtils";
    n.Register(M, "registerNatives", "()V", MappedNoop);
    n.Register(M, "isLoaded0", "", MappedIsLoaded0);
    n.Register(M, "load0", "", MappedNoop);
    n.Register(M, "unload0", "", MappedNoop);
    n.Register(M, "force0", "", MappedForce0);
}

} // namespace Rift::Runtime

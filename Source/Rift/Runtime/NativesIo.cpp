#include "Rift/Runtime/NativeSupport.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Rift::Runtime {

namespace {

std::wstring Wide(VmThread& t, Object* s) {
    std::u16string c = V(t).StringChars(s);
    return std::wstring(c.begin(), c.end());
}

Object* FromWide(VmThread& t, std::wstring_view w) {
    return V(t).NewString(t, std::u16string_view(reinterpret_cast<const char16_t*>(w.data()), w.size()));
}

std::wstring FilePath(VmThread& t, Object* file) { return Wide(t, file->At<Object*>(Off(t, "java/io/File", "path"))); }

Object* Fd(VmThread& t, Object* stream, std::string_view cls) { return stream->At<Object*>(Off(t, cls, "fd")); }

HANDLE HandleOf(VmThread& t, Object* fd) {
    return reinterpret_cast<HANDLE>(fd->At<i64>(Off(t, "java/io/FileDescriptor", "handle")));
}

void SetHandle(VmThread& t, Object* fd, HANDLE h) {
    fd->At<i64>(Off(t, "java/io/FileDescriptor", "handle")) = i64(reinterpret_cast<intptr_t>(h));
}

u64 IoError(VmThread& t, std::string_view what) { return Throw(t, "java/io/IOException", what); }

u64 Noop(VmThread&, const u64*) { return 0; }

// FileDescriptor

u64 GetHandle(VmThread&, const u64* a) {
    switch (ArgInt(a, 0)) {
    case 0:
        return RetLong(i64(reinterpret_cast<intptr_t>(GetStdHandle(STD_INPUT_HANDLE))));
    case 1:
        return RetLong(i64(reinterpret_cast<intptr_t>(GetStdHandle(STD_OUTPUT_HANDLE))));
    case 2:
        return RetLong(i64(reinterpret_cast<intptr_t>(GetStdHandle(STD_ERROR_HANDLE))));
    }
    return RetLong(-1);
}

u64 GetAppend(VmThread&, const u64*) { return 0; }

u64 Close0(VmThread& t, const u64* a) {
    Object* fd = ArgRef(a, 0);
    HANDLE h = HandleOf(t, fd);
    if (h != INVALID_HANDLE_VALUE && h) {
        int std = fd->At<i32>(Off(t, "java/io/FileDescriptor", "fd"));
        if (std < 0 || std > 2)
            CloseHandle(h);
    }
    SetHandle(t, fd, INVALID_HANDLE_VALUE);
    fd->At<i32>(Off(t, "java/io/FileDescriptor", "fd")) = -1;
    return 0;
}

// Streams

bool WriteAll(HANDLE h, const u8* p, DWORD n) {
    while (n) {
        DWORD written = 0;
        if (!WriteFile(h, p, n, &written, nullptr))
            return false;
        p += written;
        n -= written;
    }
    return true;
}

u64 FosWriteBytes(VmThread& t, const u64* a) {
    Object* fd = Fd(t, ArgRef(a, 0), "java/io/FileOutputStream");
    auto* b = static_cast<Array*>(ArgRef(a, 1));
    i32 off = ArgInt(a, 2), len = ArgInt(a, 3);
    if (!b)
        return Throw(t, "java/lang/NullPointerException");
    if (off < 0 || len < 0 || i64(off) + len > b->length)
        return Throw(t, "java/lang/IndexOutOfBoundsException");
    HANDLE h = HandleOf(t, fd);
    if (a[4] & 1)
        SetFilePointer(h, 0, nullptr, FILE_END);
    if (!WriteAll(h, b->Data() + off, DWORD(len)))
        return IoError(t, "Write error");
    return 0;
}

u64 FosWrite(VmThread& t, const u64* a) {
    Object* fd = Fd(t, ArgRef(a, 0), "java/io/FileOutputStream");
    u8 c = u8(a[1]);
    if (!WriteAll(HandleOf(t, fd), &c, 1))
        return IoError(t, "Write error");
    return 0;
}

HANDLE OpenFile(VmThread& t, Object* name, DWORD access, DWORD creation) {
    std::wstring path = Wide(t, name);
    return CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       creation, FILE_ATTRIBUTE_NORMAL, nullptr);
}

u64 NotFound(VmThread& t, Object* name) {
    return Throw(t, "java/io/FileNotFoundException", Utf8(t, name) + " (The system cannot find the file specified)");
}

u64 FosOpen0(VmThread& t, const u64* a) {
    bool append = a[2] & 1;
    HANDLE h = OpenFile(t, ArgRef(a, 1), GENERIC_WRITE, append ? OPEN_ALWAYS : CREATE_ALWAYS);
    if (h == INVALID_HANDLE_VALUE)
        return NotFound(t, ArgRef(a, 1));
    Object* fd = Fd(t, ArgRef(a, 0), "java/io/FileOutputStream");
    SetHandle(t, fd, h);
    fd->At<u8>(Off(t, "java/io/FileDescriptor", "append")) = append;
    return 0;
}

u64 FisOpen0(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 1));
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
        return Throw(t, "java/io/FileNotFoundException", Utf8(t, ArgRef(a, 1)) + " (Is a directory)");
    HANDLE h = OpenFile(t, ArgRef(a, 1), GENERIC_READ, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE)
        return NotFound(t, ArgRef(a, 1));
    SetHandle(t, Fd(t, ArgRef(a, 0), "java/io/FileInputStream"), h);
    return 0;
}

i32 ReadInto(VmThread& t, HANDLE h, u8* p, i32 len) {
    DWORD got = 0;
    BOOL ok;
    {
        Blocking b(V(t).Lock());
        ok = ReadFile(h, p, DWORD(len), &got, nullptr);
    }
    if (!ok) {
        DWORD e = GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF)
            return -1;
        IoError(t, "Read error");
        return -1;
    }
    return got == 0 && len > 0 ? -1 : i32(got);
}

u64 FisReadBytes(VmThread& t, const u64* a) {
    Object* fd = Fd(t, ArgRef(a, 0), "java/io/FileInputStream");
    auto* b = static_cast<Array*>(ArgRef(a, 1));
    i32 off = ArgInt(a, 2), len = ArgInt(a, 3);
    if (!b)
        return Throw(t, "java/lang/NullPointerException");
    if (off < 0 || len < 0 || i64(off) + len > b->length)
        return Throw(t, "java/lang/IndexOutOfBoundsException");
    if (len == 0)
        return 0;
    return RetInt(ReadInto(t, HandleOf(t, fd), b->Data() + off, len));
}

u64 FisRead0(VmThread& t, const u64* a) {
    u8 c;
    i32 n = ReadInto(t, HandleOf(t, Fd(t, ArgRef(a, 0), "java/io/FileInputStream")), &c, 1);
    return RetInt(n <= 0 ? -1 : c);
}

u64 FisLength0(VmThread& t, const u64* a) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(HandleOf(t, Fd(t, ArgRef(a, 0), "java/io/FileInputStream")), &size))
        return IoError(t, "length failed");
    return RetLong(size.QuadPart);
}

u64 FisPosition0(VmThread& t, const u64* a) {
    LARGE_INTEGER zero{}, pos{};
    SetFilePointerEx(HandleOf(t, Fd(t, ArgRef(a, 0), "java/io/FileInputStream")), zero, &pos, FILE_CURRENT);
    return RetLong(pos.QuadPart);
}

u64 FisSkip0(VmThread& t, const u64* a) {
    HANDLE h = HandleOf(t, Fd(t, ArgRef(a, 0), "java/io/FileInputStream"));
    LARGE_INTEGER zero{}, cur{}, dist{}, end{};
    SetFilePointerEx(h, zero, &cur, FILE_CURRENT);
    dist.QuadPart = ArgLong(a, 1);
    if (!SetFilePointerEx(h, dist, &end, FILE_CURRENT))
        return IoError(t, "skip failed");
    return RetLong(end.QuadPart - cur.QuadPart);
}

u64 FisAvailable0(VmThread& t, const u64* a) {
    HANDLE h = HandleOf(t, Fd(t, ArgRef(a, 0), "java/io/FileInputStream"));
    if (GetFileType(h) != FILE_TYPE_DISK) {
        DWORD avail = 0;
        if (PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr))
            return RetInt(i32(avail));
        return 0;
    }
    LARGE_INTEGER zero{}, cur{}, size{};
    SetFilePointerEx(h, zero, &cur, FILE_CURRENT);
    GetFileSizeEx(h, &size);
    return RetInt(i32(std::min<i64>(size.QuadPart - cur.QuadPart, INT32_MAX)));
}

u64 FisIsRegularFile0(VmThread& t, const u64* a) {
    return GetFileType(HandleOf(t, ArgRef(a, 1))) == FILE_TYPE_DISK;
}

// RandomAccessFile

Object* RafFd(VmThread& t, const u64* a) { return Fd(t, ArgRef(a, 0), "java/io/RandomAccessFile"); }

u64 RafOpen0(VmThread& t, const u64* a) {
    i32 mode = ArgInt(a, 2);
    bool write = mode & 2;
    HANDLE h = OpenFile(t, ArgRef(a, 1), GENERIC_READ | (write ? GENERIC_WRITE : 0), write ? OPEN_ALWAYS : OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE)
        return NotFound(t, ArgRef(a, 1));
    SetHandle(t, RafFd(t, a), h);
    return 0;
}

u64 RafRead0(VmThread& t, const u64* a) {
    u8 c;
    i32 n = ReadInto(t, HandleOf(t, RafFd(t, a)), &c, 1);
    return RetInt(n <= 0 ? -1 : c);
}

u64 RafReadBytes0(VmThread& t, const u64* a) {
    auto* b = static_cast<Array*>(ArgRef(a, 1));
    i32 off = ArgInt(a, 2), len = ArgInt(a, 3);
    if (off < 0 || len < 0 || i64(off) + len > b->length)
        return Throw(t, "java/lang/IndexOutOfBoundsException");
    if (!len)
        return 0;
    return RetInt(ReadInto(t, HandleOf(t, RafFd(t, a)), b->Data() + off, len));
}

u64 RafWrite0(VmThread& t, const u64* a) {
    u8 c = u8(a[1]);
    return WriteAll(HandleOf(t, RafFd(t, a)), &c, 1) ? 0 : IoError(t, "Write error");
}

u64 RafWriteBytes0(VmThread& t, const u64* a) {
    auto* b = static_cast<Array*>(ArgRef(a, 1));
    i32 off = ArgInt(a, 2), len = ArgInt(a, 3);
    if (off < 0 || len < 0 || i64(off) + len > b->length)
        return Throw(t, "java/lang/IndexOutOfBoundsException");
    return WriteAll(HandleOf(t, RafFd(t, a)), b->Data() + off, DWORD(len)) ? 0 : IoError(t, "Write error");
}

u64 RafGetFilePointer(VmThread& t, const u64* a) {
    LARGE_INTEGER zero{}, pos{};
    SetFilePointerEx(HandleOf(t, RafFd(t, a)), zero, &pos, FILE_CURRENT);
    return RetLong(pos.QuadPart);
}

u64 RafSeek0(VmThread& t, const u64* a) {
    LARGE_INTEGER pos{};
    pos.QuadPart = ArgLong(a, 1);
    SetFilePointerEx(HandleOf(t, RafFd(t, a)), pos, nullptr, FILE_BEGIN);
    return 0;
}

u64 RafLength0(VmThread& t, const u64* a) {
    LARGE_INTEGER size{};
    GetFileSizeEx(HandleOf(t, RafFd(t, a)), &size);
    return RetLong(size.QuadPart);
}

u64 RafSetLength0(VmThread& t, const u64* a) {
    HANDLE h = HandleOf(t, RafFd(t, a));
    LARGE_INTEGER zero{}, cur{}, len{};
    SetFilePointerEx(h, zero, &cur, FILE_CURRENT);
    len.QuadPart = ArgLong(a, 1);
    SetFilePointerEx(h, len, nullptr, FILE_BEGIN);
    SetEndOfFile(h);
    if (cur.QuadPart > len.QuadPart)
        cur = len;
    SetFilePointerEx(h, cur, nullptr, FILE_BEGIN);
    return 0;
}

// WinNTFileSystem

u64 Canonicalize0(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 1));
    wchar_t buf[32768];
    DWORD n = GetFullPathNameW(path.c_str(), 32768, buf, nullptr);
    if (!n)
        return a[1];
    std::wstring full(buf, n);
    // Normalize the case of existing components through the long path name.
    wchar_t lbuf[32768];
    DWORD m = GetLongPathNameW(full.c_str(), lbuf, 32768);
    if (m && m < 32768)
        full.assign(lbuf, m);
    return Ret(FromWide(t, full));
}

u64 GetBooleanAttributes0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return 0;
    i32 r = 0x01;
    r |= (attrs & FILE_ATTRIBUTE_DIRECTORY) ? 0x04 : 0x02;
    if (attrs & FILE_ATTRIBUTE_HIDDEN)
        r |= 0x08;
    return RetInt(r);
}

u64 CheckAccess0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return 0;
    if ((ArgInt(a, 2) & 2) && (attrs & FILE_ATTRIBUTE_READONLY) && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    return 1;
}

i64 FileTimeMillis(const FILETIME& ft) {
    u64 v = (u64(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return i64(v / 10000) - 11644473600000LL;
}

u64 GetLastModifiedTime0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d))
        return 0;
    return RetLong(FileTimeMillis(d.ftLastWriteTime));
}

u64 GetLength0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d))
        return 0;
    return RetLong(i64((u64(d.nFileSizeHigh) << 32) | d.nFileSizeLow));
}

u64 CreateFileExclusively0(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 1));
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS)
            return 0;
        return IoError(t, "Could not create file");
    }
    CloseHandle(h);
    return 1;
}

u64 List0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
        path += L'\\';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            return 0;
        return Ret(StringArray(t, {}));
    }
    std::vector<std::wstring> names;
    do {
        std::wstring n = fd.cFileName;
        if (n != L"." && n != L"..")
            names.push_back(n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    Vm& vm = V(t);
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.stringArray, i32(names.size()))));
    for (usize i = 0; arr && i < names.size(); ++i)
        arr->Elements<Object*>()[i] = FromWide(t, names[i]);
    return Ret(arr);
}

u64 CreateDirectory0(VmThread& t, const u64* a) {
    return CreateDirectoryW(FilePath(t, ArgRef(a, 1)).c_str(), nullptr) != 0;
}

u64 SetLastModifiedTime0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    u64 v = u64(ArgLong(a, 2) + 11644473600000LL) * 10000;
    FILETIME ft{DWORD(v), DWORD(v >> 32)};
    BOOL ok = SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
    return ok != 0;
}

u64 SetReadOnly0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && SetFileAttributesW(path.c_str(), attrs | FILE_ATTRIBUTE_READONLY);
}

u64 SetPermission0(VmThread&, const u64*) { return 1; }

u64 Delete0(VmThread& t, const u64* a) {
    std::wstring path = FilePath(t, ArgRef(a, 1));
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return 0;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        return RemoveDirectoryW(path.c_str()) != 0;
    return DeleteFileW(path.c_str()) != 0;
}

u64 Rename0(VmThread& t, const u64* a) {
    return MoveFileW(FilePath(t, ArgRef(a, 1)).c_str(), FilePath(t, ArgRef(a, 2)).c_str()) != 0;
}

u64 ListRoots0(VmThread&, const u64*) { return RetInt(i32(GetLogicalDrives())); }

u64 GetSpace0(VmThread& t, const u64* a) {
    ULARGE_INTEGER avail{}, total{}, free{};
    if (!GetDiskFreeSpaceExW(FilePath(t, ArgRef(a, 1)).c_str(), &avail, &total, &free))
        return 0;
    switch (ArgInt(a, 2)) {
    case 0:
        return RetLong(i64(total.QuadPart));
    case 1:
        return RetLong(i64(free.QuadPart));
    default:
        return RetLong(i64(avail.QuadPart));
    }
}

u64 GetNameMax0(VmThread&, const u64*) { return RetInt(255); }

u64 GetDriveDirectory(VmThread& t, const u64* a) {
    wchar_t buf[MAX_PATH];
    wchar_t drive[] = {wchar_t(L'A' + ArgInt(a, 1) - 1), L':', 0};
    DWORD n = GetFullPathNameW(drive, MAX_PATH, buf, nullptr);
    if (!n)
        return 0;
    std::wstring p(buf + 2, n - 2);
    return Ret(FromWide(t, p));
}

u64 TtyStatus(VmThread&, const u64*) { return 0; }

u64 EnvironmentBlock(VmThread& t, const u64*) {
    wchar_t* env = GetEnvironmentStringsW();
    const wchar_t* p = env;
    while (*p)
        p += wcslen(p) + 1;
    std::wstring block(env, usize(p - env) + 1);
    FreeEnvironmentStringsW(env);
    return Ret(FromWide(t, block));
}

u64 CurrentPid(VmThread&, const u64*) { return RetLong(GetCurrentProcessId()); }

} // namespace

void RegisterIoNatives(Natives& n) {
    n.Register("java/io/FileDescriptor", "initIDs", "()V", Noop);
    n.Register("java/io/FileDescriptor", "getHandle", "(I)J", GetHandle);
    n.Register("java/io/FileDescriptor", "getAppend", "(I)Z", GetAppend);
    n.Register("java/io/FileDescriptor", "close0", "()V", Close0);
    n.Register("java/io/FileDescriptor", "sync0", "()V", Noop);

    n.Register("java/io/FileOutputStream", "initIDs", "()V", Noop);
    n.Register("java/io/FileOutputStream", "open0", "(Ljava/lang/String;Z)V", FosOpen0);
    n.Register("java/io/FileOutputStream", "write", "(IZ)V", FosWrite);
    n.Register("java/io/FileOutputStream", "writeBytes", "([BIIZ)V", FosWriteBytes);

    n.Register("java/io/FileInputStream", "initIDs", "()V", Noop);
    n.Register("java/io/FileInputStream", "open0", "(Ljava/lang/String;)V", FisOpen0);
    n.Register("java/io/FileInputStream", "read0", "()I", FisRead0);
    n.Register("java/io/FileInputStream", "readBytes", "([BII)I", FisReadBytes);
    n.Register("java/io/FileInputStream", "length0", "()J", FisLength0);
    n.Register("java/io/FileInputStream", "position0", "()J", FisPosition0);
    n.Register("java/io/FileInputStream", "skip0", "(J)J", FisSkip0);
    n.Register("java/io/FileInputStream", "available0", "()I", FisAvailable0);
    n.Register("java/io/FileInputStream", "isRegularFile0", "(Ljava/io/FileDescriptor;)Z", FisIsRegularFile0);

    n.Register("java/io/RandomAccessFile", "initIDs", "()V", Noop);
    n.Register("java/io/RandomAccessFile", "open0", "(Ljava/lang/String;I)V", RafOpen0);
    n.Register("java/io/RandomAccessFile", "read0", "()I", RafRead0);
    n.Register("java/io/RandomAccessFile", "readBytes0", "([BII)I", RafReadBytes0);
    n.Register("java/io/RandomAccessFile", "write0", "(I)V", RafWrite0);
    n.Register("java/io/RandomAccessFile", "writeBytes0", "([BII)V", RafWriteBytes0);
    n.Register("java/io/RandomAccessFile", "getFilePointer", "()J", RafGetFilePointer);
    n.Register("java/io/RandomAccessFile", "seek0", "(J)V", RafSeek0);
    n.Register("java/io/RandomAccessFile", "length0", "()J", RafLength0);
    n.Register("java/io/RandomAccessFile", "setLength0", "(J)V", RafSetLength0);

    constexpr std::string_view F = "java/io/WinNTFileSystem";
    n.Register(F, "initIDs", "()V", Noop);
    n.Register(F, "canonicalize0", "(Ljava/lang/String;)Ljava/lang/String;", Canonicalize0);
    n.Register(F, "getBooleanAttributes0", "(Ljava/io/File;)I", GetBooleanAttributes0);
    n.Register(F, "checkAccess0", "(Ljava/io/File;I)Z", CheckAccess0);
    n.Register(F, "getLastModifiedTime0", "(Ljava/io/File;)J", GetLastModifiedTime0);
    n.Register(F, "getLength0", "(Ljava/io/File;)J", GetLength0);
    n.Register(F, "setPermission0", "(Ljava/io/File;IZZ)Z", SetPermission0);
    n.Register(F, "createFileExclusively0", "(Ljava/lang/String;)Z", CreateFileExclusively0);
    n.Register(F, "list0", "(Ljava/io/File;)[Ljava/lang/String;", List0);
    n.Register(F, "createDirectory0", "(Ljava/io/File;)Z", CreateDirectory0);
    n.Register(F, "setLastModifiedTime0", "(Ljava/io/File;J)Z", SetLastModifiedTime0);
    n.Register(F, "setReadOnly0", "(Ljava/io/File;)Z", SetReadOnly0);
    n.Register(F, "delete0", "(Ljava/io/File;Z)Z", Delete0);
    n.Register(F, "rename0", "(Ljava/io/File;Ljava/io/File;)Z", Rename0);
    n.Register(F, "listRoots0", "()I", ListRoots0);
    n.Register(F, "getSpace0", "(Ljava/io/File;I)J", GetSpace0);
    n.Register(F, "getNameMax0", "(Ljava/lang/String;)I", GetNameMax0);
    n.Register(F, "getDriveDirectory", "(I)Ljava/lang/String;", GetDriveDirectory);

    n.Register("java/io/Console", "ttyStatus", "()I", TtyStatus);
    n.Register("java/lang/ProcessEnvironment", "environmentBlock", "()Ljava/lang/String;", EnvironmentBlock);
    n.Register("java/lang/ProcessHandleImpl", "initNative", "()V", Noop);
    n.Register("java/lang/ProcessHandleImpl", "getCurrentPid0", "()J", CurrentPid);
}

} // namespace Rift::Runtime

#include "Rift/Lib/Natives/Support.h"

#include <fstream>

#include <windows.h>
#include <aclapi.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winscard.h>

namespace Rift::Runtime {

// Natives of the tool modules: jdk.attach, jdk.management.agent, jdk.jpackage and java.smartcardio.

namespace {

std::wstring Wide(VmThread& t, Object* s) {
    std::string u = Utf8(t, s);
    int n = MultiByteToWideChar(CP_UTF8, 0, u.data(), int(u.size()), nullptr, 0);
    std::wstring w(usize(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.data(), int(u.size()), w.data(), n);
    return w;
}

std::string Narrow(std::wstring_view w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(usize(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string ErrorText(DWORD code) {
    char* text = nullptr;
    DWORD n = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<char*>(&text), 0, nullptr);
    std::string s = n ? std::string(text, n) : std::format("error {}", code);
    if (text)
        LocalFree(text);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

u64 IoFail(VmThread& t, std::string_view what, DWORD code = GetLastError()) {
    return Throw(t, "java/io/IOException", std::format("{}: {}", what, ErrorText(code)));
}

Array* Bytes(VmThread& t, const void* data, usize n) {
    Vm& vm = V(t);
    auto* a = static_cast<Array*>(vm.NewArray(t, vm.wk.byteArray, i32(n)));
    if (a && n)
        std::memcpy(a->Data(), data, n);
    return a;
}

// jdk.attach: attaching to a HotSpot VM runs a stub in a thread of the target process that calls the VM's
// JVM_EnqueueOperation with the operation the data block names; replies come back over a named pipe.

constexpr usize LibLength = 16, FuncLength = 32, CmdLength = 20, ArgLength = 1024, PipeLength = 256, MaxArgs = 3;

struct DataBlock {
    decltype(&GetModuleHandleA) getModuleHandle;
    decltype(&GetProcAddress) getProcAddress;
    char jvmLib[LibLength];
    char func1[FuncLength];
    char func2[FuncLength];
    char cmd[CmdLength + 1];
    char arg[MaxArgs][ArgLength + 1];
    char pipename[PipeLength + 1];
};

constexpr u32 OpenJvmFailed = 200, NoEnqueueFunction = 201;
decltype(&GetModuleHandleA) RemoteGetModuleHandle;
decltype(&GetProcAddress) RemoteGetProcAddress;

u64 AttachInit(VmThread&, const u64*) {
    // kernel32 sits at the same address in every process of a boot, so these are the target's too.
    HMODULE kernel = GetModuleHandleA("kernel32");
    RemoteGetModuleHandle = reinterpret_cast<decltype(&GetModuleHandleA)>(GetProcAddress(kernel, "GetModuleHandleA"));
    RemoteGetProcAddress = reinterpret_cast<decltype(&GetProcAddress)>(GetProcAddress(kernel, "GetProcAddress"));
    return 0;
}

// The stub: DWORD stub(DataBlock* d), position independent.
u64 GenerateStub(VmThread& t, const u64*) {
    std::vector<u8> c;
    auto emit = [&](std::initializer_list<u8> bytes) { c.insert(c.end(), bytes); };
    auto imm32 = [&](u32 v) { emit({u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)}); };
    auto jump8 = [&](u8 op) {
        emit({op, 0});
        return c.size() - 1;
    };
    auto land = [&](usize at) { c[at] = u8(c.size() - (at + 1)); };
    emit({0x53});                               // push rbx
    emit({0x48, 0x83, 0xEC, 0x30});             // sub rsp, 48
    emit({0x48, 0x89, 0xCB});                   // mov rbx, rcx
    emit({0x48, 0x8D, 0x8B});                   // lea rcx, [rbx + jvmLib]
    imm32(offsetof(DataBlock, jvmLib));
    emit({0xFF, 0x13});                         // call [rbx]  GetModuleHandleA
    emit({0x48, 0x85, 0xC0});                   // test rax, rax
    usize noJvm = jump8(0x74);                  // jz noJvm
    emit({0x48, 0x89, 0x44, 0x24, 0x28});       // mov [rsp+40], rax
    emit({0x48, 0x89, 0xC1});                   // mov rcx, rax
    emit({0x48, 0x8D, 0x93});                   // lea rdx, [rbx + func1]
    imm32(offsetof(DataBlock, func1));
    emit({0xFF, 0x53, 0x08});                   // call [rbx+8]  GetProcAddress
    emit({0x48, 0x85, 0xC0});                   // test rax, rax
    usize found = jump8(0x75);                  // jnz found
    emit({0x48, 0x8B, 0x4C, 0x24, 0x28});       // mov rcx, [rsp+40]
    emit({0x48, 0x8D, 0x93});                   // lea rdx, [rbx + func2]
    imm32(offsetof(DataBlock, func2));
    emit({0xFF, 0x53, 0x08});                   // call [rbx+8]
    emit({0x48, 0x85, 0xC0});                   // test rax, rax
    usize noFunc = jump8(0x74);                 // jz noFunc
    land(found);
    emit({0x48, 0x8D, 0x8B});                   // lea rcx, [rbx + cmd]
    imm32(offsetof(DataBlock, cmd));
    emit({0x48, 0x8D, 0x93});                   // lea rdx, [rbx + arg0]
    imm32(offsetof(DataBlock, arg));
    emit({0x4C, 0x8D, 0x83});                   // lea r8, [rbx + arg1]
    imm32(offsetof(DataBlock, arg) + ArgLength + 1);
    emit({0x4C, 0x8D, 0x8B});                   // lea r9, [rbx + arg2]
    imm32(offsetof(DataBlock, arg) + 2 * (ArgLength + 1));
    emit({0x4C, 0x8D, 0x93});                   // lea r10, [rbx + pipename]
    imm32(offsetof(DataBlock, pipename));
    emit({0x4C, 0x89, 0x54, 0x24, 0x20});       // mov [rsp+32], r10
    emit({0xFF, 0xD0});                         // call rax  JVM_EnqueueOperation
    usize done1 = jump8(0xEB);                  // jmp done
    land(noJvm);
    emit({0xB8});                               // mov eax, OpenJvmFailed
    imm32(OpenJvmFailed);
    usize done2 = jump8(0xEB);
    land(noFunc);
    emit({0xB8});                               // mov eax, NoEnqueueFunction
    imm32(NoEnqueueFunction);
    land(done1);
    land(done2);
    emit({0x48, 0x83, 0xC4, 0x30});             // add rsp, 48
    emit({0x5B, 0xC3});                         // pop rbx; ret
    return Ret(Bytes(t, c.data(), c.size()));
}

u64 OpenTargetProcess(VmThread& t, const u64* a) {
    DWORD pid = DWORD(ArgInt(a, 0));
    if (pid == GetCurrentProcessId()) {
        HANDLE self = GetCurrentProcess();
        DuplicateHandle(self, self, self, &self, PROCESS_ALL_ACCESS, FALSE, 0);
        return RetLong(reinterpret_cast<i64>(self));
    }
    HANDLE h = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!h) {
        DWORD error = GetLastError();
        if (error == ERROR_INVALID_PARAMETER)
            return Throw(t, "java/io/IOException", std::format("no such process {}", pid));
        return IoFail(t, std::format("OpenProcess(pid={}) failed", pid), error);
    }
    BOOL targetWow = FALSE, selfWow = FALSE;
    IsWow64Process(h, &targetWow);
    IsWow64Process(GetCurrentProcess(), &selfWow);
    if (targetWow != selfWow) {
        CloseHandle(h);
        return Throw(t, "com/sun/tools/attach/AttachNotSupportedException",
                     "Unable to attach to 32-bit process running under WOW64");
    }
    return RetLong(reinterpret_cast<i64>(h));
}

u64 CloseHandleNative(VmThread&, const u64* a) {
    CloseHandle(reinterpret_cast<HANDLE>(ArgLong(a, 0)));
    return 0;
}

u64 CreatePipe(VmThread& t, const u64* a) {
    i32 version = ArgInt(a, 0);
    std::wstring name = Wide(t, ArgRef(a, 1));
    DWORD access = (version == 1 ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_DUPLEX) | FILE_FLAG_FIRST_PIPE_INSTANCE;
    HANDLE h = CreateNamedPipeW(name.c_str(), access, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 128, 8192, 0,
                                nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return IoFail(t, "CreateNamedPipe failed");
    return RetLong(reinterpret_cast<i64>(h));
}

u64 ConnectPipe(VmThread& t, const u64* a) {
    HANDLE h = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    BOOL ok;
    {
        Blocking b(V(t).Lock());
        ok = ConnectNamedPipe(h, nullptr);
    }
    if (!ok && GetLastError() != ERROR_PIPE_CONNECTED)
        return IoFail(t, "ConnectNamedPipe failed");
    return 0;
}

u64 ReadPipe(VmThread& t, const u64* a) {
    HANDLE h = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    auto* buffer = static_cast<Array*>(ArgRef(a, 1));
    i32 off = ArgInt(a, 2), len = ArgInt(a, 3);
    std::vector<u8> data(usize(std::max(len, 0)));
    DWORD n = 0;
    BOOL ok;
    {
        Blocking b(V(t).Lock());
        ok = ReadFile(h, data.data(), DWORD(data.size()), &n, nullptr);
    }
    if (!ok) {
        DWORD error = GetLastError();
        if (error == ERROR_BROKEN_PIPE)
            return RetInt(-1);
        return IoFail(t, "ReadFile failed", error);
    }
    if (n == 0)
        return RetInt(-1);
    std::memcpy(buffer->Elements<u8>() + off, data.data(), n);
    return RetInt(i32(n));
}

u64 WritePipe(VmThread& t, const u64* a) {
    HANDLE h = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    auto* buffer = static_cast<Array*>(ArgRef(a, 1));
    i32 off = ArgInt(a, 2), len = ArgInt(a, 3);
    std::vector<u8> data(buffer->Elements<u8>() + off, buffer->Elements<u8>() + off + len);
    usize done = 0;
    DWORD error = 0;
    {
        Blocking b(V(t).Lock());
        while (done < data.size() && !error) {
            DWORD n = 0;
            if (!WriteFile(h, data.data() + done, DWORD(data.size() - done), &n, nullptr))
                error = GetLastError();
            done += n;
        }
    }
    return error ? IoFail(t, "WriteFile failed", error) : 0;
}

void CopyText(char* to, usize capacity, const std::string& s) {
    usize n = std::min(s.size(), capacity - 1);
    std::memcpy(to, s.data(), n);
    to[n] = 0;
}

// Runs the stub in the target with the operation, and waits for it to queue.
u64 Enqueue(VmThread& t, const u64* a) {
    HANDLE process = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    auto* stub = static_cast<Array*>(ArgRef(a, 1));
    i32 version = ArgInt(a, 2);
    Object* cmd = ArgRef(a, 3);
    Object* pipe = ArgRef(a, 4);
    auto* args = static_cast<Array*>(ArgRef(a, 5));
    auto data = std::make_unique<DataBlock>();
    std::memset(data.get(), 0, sizeof(DataBlock));
    data->getModuleHandle = RemoteGetModuleHandle;
    data->getProcAddress = RemoteGetProcAddress;
    CopyText(data->jvmLib, LibLength, "jvm");
    CopyText(data->func1, FuncLength, "JVM_EnqueueOperation");
    CopyText(data->func2, FuncLength, "_JVM_EnqueueOperation@20");
    if (version == 1 && cmd) {
        CopyText(data->cmd, CmdLength + 1, Utf8(t, cmd));
        for (i32 i = 0; args && i < args->length && i < i32(MaxArgs); ++i)
            if (Object* arg = args->Elements<Object*>()[i])
                CopyText(data->arg[i], ArgLength + 1, Utf8(t, arg));
    }
    CopyText(data->pipename, PipeLength + 1, Utf8(t, pipe));
    void* code = VirtualAllocEx(process, nullptr, usize(stub->length), MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    void* block = VirtualAllocEx(process, nullptr, sizeof(DataBlock), MEM_COMMIT, PAGE_READWRITE);
    auto release = [&] {
        if (code)
            VirtualFreeEx(process, code, 0, MEM_RELEASE);
        if (block)
            VirtualFreeEx(process, block, 0, MEM_RELEASE);
    };
    if (!code || !block || !WriteProcessMemory(process, code, stub->Data(), usize(stub->length), nullptr) ||
        !WriteProcessMemory(process, block, data.get(), sizeof(DataBlock), nullptr)) {
        DWORD error = GetLastError();
        release();
        return IoFail(t, "writing to the target process failed", error);
    }
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(code), block, 0,
                                       nullptr);
    if (!thread) {
        DWORD error = GetLastError();
        release();
        return IoFail(t, "CreateRemoteThread failed", error);
    }
    DWORD exit = 0;
    {
        Blocking b(V(t).Lock());
        WaitForSingleObject(thread, INFINITE);
    }
    GetExitCodeThread(thread, &exit);
    CloseHandle(thread);
    release();
    if (exit == 0)
        return 0;
    if (exit == OpenJvmFailed)
        return Throw(t, "java/io/IOException", "jvm.dll not loaded by target process");
    if (exit == NoEnqueueFunction)
        return Throw(t, "java/io/IOException",
                     "Unable to enqueue operation: the target VM does not support attach mechanism");
    return Throw(t, "com/sun/tools/attach/AttachOperationFailedException",
                 std::format("Remote thread failed for unknown reason ({})", exit));
}

u64 TempPath(VmThread& t, const u64*) {
    wchar_t path[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, path);
    return n ? Ret(Str(t, Narrow({path, n}))) : 0;
}

u64 VolumeFlags(VmThread& t, const u64* a) {
    std::wstring root = Wide(t, ArgRef(a, 0));
    DWORD flags = 0;
    if (!GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0))
        return IoFail(t, "GetVolumeInformation failed");
    return RetLong(i64(flags));
}

u64 EnumProcessIds(VmThread&, const u64* a) {
    auto* out = static_cast<Array*>(ArgRef(a, 0));
    i32 max = std::min(ArgInt(a, 1), out->length);
    std::vector<DWORD> pids(usize(std::max(max, 0)));
    DWORD bytes = 0;
    if (!EnumProcesses(pids.data(), DWORD(pids.size() * sizeof(DWORD)), &bytes))
        return RetInt(0);
    i32 n = i32(bytes / sizeof(DWORD));
    for (i32 i = 0; i < n; ++i)
        out->Elements<i32>()[i] = i32(pids[usize(i)]);
    return RetInt(n);
}

u64 LibraryLoadedByProcess(VmThread& t, const u64* a) {
    std::wstring lib = Wide(t, ArgRef(a, 0));
    DWORD pid = DWORD(ArgInt(a, 1));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    MODULEENTRY32W m{};
    m.dwSize = sizeof(m);
    bool found = false;
    for (BOOL ok = Module32FirstW(snap, &m); ok && !found; ok = Module32NextW(snap, &m))
        found = _wcsicmp(m.szModule, lib.c_str()) == 0;
    CloseHandle(snap);
    return found;
}

// jdk.management.agent.FileSystemImpl: whether a file's ACL lets only its owner in.

u64 IsSecuritySupported(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 0));
    wchar_t root[MAX_PATH];
    if (!GetVolumePathNameW(path.c_str(), root, MAX_PATH))
        return IoFail(t, "GetVolumePathName failed");
    DWORD flags = 0;
    if (!GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0))
        return IoFail(t, "GetVolumeInformation failed");
    return (flags & FS_PERSISTENT_ACLS) != 0;
}

u64 IsAccessUserOnly(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 0));
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD rc = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                     &owner, nullptr, &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS)
        return IoFail(t, "GetNamedSecurityInfo failed", rc);
    // A null DACL lets everyone in.
    bool userOnly = dacl != nullptr;
    for (DWORD i = 0; userOnly && i < dacl->AceCount; ++i) {
        ACE_HEADER* ace;
        if (!GetAce(dacl, i, reinterpret_cast<void**>(&ace)))
            continue;
        if (ace->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            PSID sid = &reinterpret_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart;
            userOnly = EqualSid(sid, owner);
        }
    }
    LocalFree(sd);
    return userOnly;
}

// jdk.jpackage: branding the launcher executable.

u64 RebrandLock(VmThread& t, const u64* a) {
    std::wstring exe = Wide(t, ArgRef(a, 0));
    return RetLong(reinterpret_cast<i64>(BeginUpdateResourceW(exe.c_str(), FALSE)));
}

u64 RebrandUnlock(VmThread&, const u64* a) { return EndUpdateResourceW(reinterpret_cast<HANDLE>(ArgLong(a, 0)), FALSE); }

#pragma pack(push, 2)
struct IconDirEntry {
    BYTE width, height, colors, reserved;
    WORD planes, bitCount;
    DWORD bytes, offset;
};
struct GroupIconEntry {
    BYTE width, height, colors, reserved;
    WORD planes, bitCount;
    DWORD bytes;
    WORD id;
};
#pragma pack(pop)

// Replaces the launcher's icon with an .ico file's images: one RT_ICON per image and the group that lists them.
u64 IconSwap(VmThread& t, const u64* a) {
    HANDLE update = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    std::wstring path = Wide(t, ArgRef(a, 1));
    std::ifstream in(path, std::ios::binary);
    std::vector<u8> ico((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (ico.size() < 6)
        return RetInt(1);
    WORD count = *reinterpret_cast<const WORD*>(ico.data() + 4);
    if (ico.size() < 6 + usize(count) * sizeof(IconDirEntry))
        return RetInt(1);
    std::vector<u8> group(6 + usize(count) * sizeof(GroupIconEntry));
    std::memcpy(group.data(), ico.data(), 6);
    for (WORD i = 0; i < count; ++i) {
        auto* e = reinterpret_cast<const IconDirEntry*>(ico.data() + 6 + i * sizeof(IconDirEntry));
        if (usize(e->offset) + e->bytes > ico.size())
            return RetInt(1);
        WORD id = WORD(i + 1);
        if (!UpdateResourceW(update, MAKEINTRESOURCEW(3), MAKEINTRESOURCEW(id), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                             ico.data() + e->offset, e->bytes))
            return RetInt(1);
        auto* g = reinterpret_cast<GroupIconEntry*>(group.data() + 6 + i * sizeof(GroupIconEntry));
        *g = {e->width, e->height, e->colors, e->reserved, e->planes, e->bitCount, e->bytes, id};
    }
    // The launcher's group icon is resource 1, its first.
    return RetInt(UpdateResourceW(update, MAKEINTRESOURCEW(14), MAKEINTRESOURCEW(1), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                                  group.data(), DWORD(group.size()))
                      ? 0
                      : 1);
}

// A VS_VERSIONINFO tree: each node a header, a padded key, a padded value and its children.
struct VersionNode {
    std::wstring key;
    std::vector<u8> value;
    bool text = false;
    std::vector<VersionNode> children;

    void Pad(std::vector<u8>& out) const {
        while (out.size() % 4)
            out.push_back(0);
    }
    void Write(std::vector<u8>& out) const {
        Pad(out);
        usize start = out.size();
        out.resize(out.size() + 6);
        const u8* k = reinterpret_cast<const u8*>(key.c_str());
        out.insert(out.end(), k, k + (key.size() + 1) * 2);
        Pad(out);
        out.insert(out.end(), value.begin(), value.end());
        for (const VersionNode& c : children)
            c.Write(out);
        auto* header = reinterpret_cast<WORD*>(out.data() + start);
        header[0] = WORD(out.size() - start);
        header[1] = WORD(text ? value.size() / 2 : value.size());
        header[2] = text ? 1 : 0;
    }
};

std::vector<u8> TextValue(const std::wstring& s) {
    const u8* p = reinterpret_cast<const u8*>(s.c_str());
    return {p, p + (s.size() + 1) * 2};
}

// Writes the launcher's version resource from key and value pairs; FIXEDFILEINFO_FileVersion sets the numeric
// version, the rest become strings of the English (US) Unicode table.
u64 VersionSwap(VmThread& t, const u64* a) {
    HANDLE update = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    auto* props = static_cast<Array*>(ArgRef(a, 1));
    VS_FIXEDFILEINFO fixed{};
    fixed.dwSignature = VS_FFI_SIGNATURE;
    fixed.dwStrucVersion = VS_FFI_STRUCVERSION;
    fixed.dwFileFlagsMask = VS_FFI_FILEFLAGSMASK;
    fixed.dwFileOS = VOS_NT_WINDOWS32;
    fixed.dwFileType = VFT_APP;
    VersionNode table{L"040904B0"};
    for (i32 i = 0; props && i + 1 < props->length; i += 2) {
        Object* k = props->Elements<Object*>()[i];
        Object* v = props->Elements<Object*>()[i + 1];
        if (!k || !v)
            continue;
        std::wstring key = Wide(t, k), value = Wide(t, v);
        if (key == L"FIXEDFILEINFO_FileVersion" || key == L"FIXEDFILEINFO_FILE_VERSION") {
            u32 part[4] = {};
            swscanf_s(value.c_str(), L"%u.%u.%u.%u", &part[0], &part[1], &part[2], &part[3]);
            fixed.dwFileVersionMS = fixed.dwProductVersionMS = part[0] << 16 | (part[1] & 0xFFFF);
            fixed.dwFileVersionLS = fixed.dwProductVersionLS = part[2] << 16 | (part[3] & 0xFFFF);
            continue;
        }
        table.children.push_back({key, TextValue(value), true});
    }
    VersionNode strings{L"StringFileInfo"};
    strings.text = true;
    strings.children.push_back(std::move(table));
    strings.children.back().text = true;
    DWORD translation = 0x04B00409;
    VersionNode var{L"Translation", {reinterpret_cast<u8*>(&translation), reinterpret_cast<u8*>(&translation) + 4}};
    VersionNode vars{L"VarFileInfo"};
    vars.text = true;
    vars.children.push_back(var);
    VersionNode root{L"VS_VERSION_INFO",
                     {reinterpret_cast<u8*>(&fixed), reinterpret_cast<u8*>(&fixed) + sizeof(fixed)}};
    root.children.push_back(std::move(strings));
    root.children.push_back(std::move(vars));
    std::vector<u8> out;
    root.Write(out);
    return RetInt(UpdateResourceW(update, MAKEINTRESOURCEW(16), MAKEINTRESOURCEW(VS_VERSION_INFO),
                                  MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), out.data(), DWORD(out.size()))
                      ? 0
                      : 1);
}

// The installer's MSI package, embedded as a binary resource of the bootstrapper.
u64 EmbedMsi(VmThread& t, const u64* a) {
    HANDLE update = reinterpret_cast<HANDLE>(ArgLong(a, 0));
    std::wstring path = Wide(t, ArgRef(a, 1));
    std::ifstream in(path, std::ios::binary);
    std::vector<u8> msi((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (msi.empty())
        return RetInt(1);
    return RetInt(UpdateResourceW(update, MAKEINTRESOURCEW(10), L"msi", MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL), msi.data(),
                                  DWORD(msi.size()))
                      ? 0
                      : 1);
}

u64 ShortPath(VmThread& t, const u64* a) {
    std::wstring path = Wide(t, ArgRef(a, 0));
    DWORD n = GetShortPathNameW(path.c_str(), nullptr, 0);
    if (!n)
        return 0;
    std::wstring out(n, L'\0');
    n = GetShortPathNameW(path.c_str(), out.data(), n);
    return n ? Ret(Str(t, Narrow({out.data(), n}))) : 0;
}

// java.smartcardio: PC/SC through winscard. Failures throw PCSCException with the PC/SC code.

u64 PcscFail(VmThread& t, LONG code) {
    Vm& vm = V(t);
    constexpr std::string_view E = "sun/security/smartcardio/PCSCException";
    if (!vm.Initialize(t, vm.Class(E)))
        return 0;
    RootScope roots(t);
    Object* e = roots(vm.New(t, vm.Class(E)));
    if (!e)
        return 0;
    vm.Call(t, vm.Method(E, "<init>", "(I)V"), {Ret(e), u64(u32(code))});
    if (!t.exception)
        vm.ThrowObject(t, e);
    return 0;
}

#define PCSC_CHECK(call)                                                                                              \
    if (LONG rc_ = (call); rc_ != SCARD_S_SUCCESS)                                                                    \
    return PcscFail(t, rc_)

u64 EstablishContext(VmThread& t, const u64* a) {
    SCARDCONTEXT context = 0;
    PCSC_CHECK(SCardEstablishContext(DWORD(ArgInt(a, 0)), nullptr, nullptr, &context));
    return RetLong(i64(context));
}

std::vector<std::string> MultiString(const char* p) {
    std::vector<std::string> out;
    for (; p && *p; p += std::strlen(p) + 1)
        out.emplace_back(p);
    return out;
}

u64 ListReaders(VmThread& t, const u64* a) {
    SCARDCONTEXT context = SCARDCONTEXT(ArgLong(a, 0));
    DWORD size = 0;
    LONG rc = SCardListReadersA(context, nullptr, nullptr, &size);
    if (rc == SCARD_E_NO_READERS_AVAILABLE)
        return Ret(StringArray(t, {}));
    PCSC_CHECK(rc);
    std::vector<char> names(size + 1, 0);
    rc = SCardListReadersA(context, nullptr, names.data(), &size);
    if (rc == SCARD_E_NO_READERS_AVAILABLE)
        return Ret(StringArray(t, {}));
    PCSC_CHECK(rc);
    return Ret(StringArray(t, MultiString(names.data())));
}

u64 Connect(VmThread& t, const u64* a) {
    std::string reader = Utf8(t, ArgRef(a, 1));
    SCARDHANDLE card = 0;
    DWORD protocol = 0;
    PCSC_CHECK(SCardConnectA(SCARDCONTEXT(ArgLong(a, 0)), reader.c_str(), DWORD(ArgInt(a, 2)), DWORD(ArgInt(a, 3)),
                             &card, &protocol));
    return RetLong(i64(card));
}

u64 Transmit(VmThread& t, const u64* a) {
    SCARDHANDLE card = SCARDHANDLE(ArgLong(a, 0));
    DWORD protocol = DWORD(ArgInt(a, 1));
    auto* buffer = static_cast<Array*>(ArgRef(a, 2));
    i32 off = ArgInt(a, 3), len = ArgInt(a, 4);
    std::vector<u8> command(buffer->Elements<u8>() + off, buffer->Elements<u8>() + off + len);
    SCARD_IO_REQUEST send{protocol, sizeof(SCARD_IO_REQUEST)};
    std::vector<u8> reply(8192 + 2);
    DWORD size = DWORD(reply.size());
    LONG rc;
    {
        Blocking b(V(t).Lock());
        rc = SCardTransmit(card, &send, command.data(), DWORD(command.size()), nullptr, reply.data(), &size);
    }
    PCSC_CHECK(rc);
    return Ret(Bytes(t, reply.data(), size));
}

// SCardStatus: the card's ATR; status gets the state and protocol.
u64 Status(VmThread& t, const u64* a) {
    SCARDHANDLE card = SCARDHANDLE(ArgLong(a, 0));
    auto* status = static_cast<Array*>(ArgRef(a, 1));
    char reader[512];
    DWORD readerLength = sizeof(reader), state = 0, protocol = 0, atrLength = 36;
    u8 atr[36];
    PCSC_CHECK(SCardStatusA(card, reader, &readerLength, &state, &protocol, atr, &atrLength));
    if (status && status->length >= 2) {
        status->Elements<u8>()[0] = u8(state);
        status->Elements<u8>()[1] = u8(protocol);
    }
    return Ret(Bytes(t, atr, atrLength));
}

u64 Disconnect(VmThread& t, const u64* a) {
    PCSC_CHECK(SCardDisconnect(SCARDHANDLE(ArgLong(a, 0)), DWORD(ArgInt(a, 1))));
    return 0;
}

// SCardGetStatusChange: waits for the readers' states to differ from the current ones given, returning for each
// reader its current and new state.
u64 GetStatusChange(VmThread& t, const u64* a) {
    SCARDCONTEXT context = SCARDCONTEXT(ArgLong(a, 0));
    DWORD timeout = DWORD(ArgLong(a, 1));
    auto* current = static_cast<Array*>(ArgRef(a, 2));
    auto* names = static_cast<Array*>(ArgRef(a, 3));
    i32 n = names ? names->length : 0;
    std::vector<std::string> readers;
    for (i32 i = 0; i < n; ++i)
        readers.push_back(Utf8(t, names->Elements<Object*>()[i]));
    std::vector<SCARD_READERSTATEA> states(static_cast<usize>(n));
    for (i32 i = 0; i < n; ++i) {
        states[usize(i)].szReader = readers[usize(i)].c_str();
        states[usize(i)].dwCurrentState = current && i < current->length ? DWORD(current->Elements<i32>()[i]) : 0;
    }
    LONG rc;
    {
        Blocking b(V(t).Lock());
        rc = SCardGetStatusChangeA(context, timeout, states.data(), DWORD(n));
    }
    PCSC_CHECK(rc);
    Vm& vm = V(t);
    auto* out = static_cast<Array*>(vm.NewArray(t, vm.ArrayClass(vm.PrimitiveClass(BasicType::Int)), n * 2));
    for (i32 i = 0; out && i < n; ++i) {
        out->Elements<i32>()[i * 2] = i32(states[usize(i)].dwCurrentState);
        out->Elements<i32>()[i * 2 + 1] = i32(states[usize(i)].dwEventState);
    }
    return Ret(out);
}

u64 BeginTransaction(VmThread& t, const u64* a) {
    PCSC_CHECK(SCardBeginTransaction(SCARDHANDLE(ArgLong(a, 0))));
    return 0;
}

u64 EndTransaction(VmThread& t, const u64* a) {
    PCSC_CHECK(SCardEndTransaction(SCARDHANDLE(ArgLong(a, 0)), DWORD(ArgInt(a, 1))));
    return 0;
}

u64 Control(VmThread& t, const u64* a) {
    SCARDHANDLE card = SCARDHANDLE(ArgLong(a, 0));
    DWORD code = DWORD(ArgInt(a, 1));
    auto* in = static_cast<Array*>(ArgRef(a, 2));
    std::vector<u8> command(in->Elements<u8>(), in->Elements<u8>() + in->length);
    std::vector<u8> reply(8192);
    DWORD size = 0;
    PCSC_CHECK(SCardControl(card, code, command.data(), DWORD(command.size()), reply.data(), DWORD(reply.size()), &size));
    return Ret(Bytes(t, reply.data(), size));
}

} // namespace

void RegisterToolNatives(Natives& n) {
    constexpr std::string_view Vmi = "sun/tools/attach/VirtualMachineImpl";
    n.Register(Vmi, "init", "()V", AttachInit);
    n.Register(Vmi, "generateStub", "()[B", GenerateStub);
    n.Register(Vmi, "openProcess", "(I)J", OpenTargetProcess);
    n.Register(Vmi, "closeProcess", "(J)V", CloseHandleNative);
    n.Register(Vmi, "createPipe", "(ILjava/lang/String;)J", CreatePipe);
    n.Register(Vmi, "closePipe", "(J)V", CloseHandleNative);
    n.Register(Vmi, "connectPipe", "(J)V", ConnectPipe);
    n.Register(Vmi, "readPipe", "(J[BII)I", ReadPipe);
    n.Register(Vmi, "writePipe", "(J[BII)V", WritePipe);
    n.Register(Vmi, "enqueue", "", Enqueue);
    constexpr std::string_view Api = "sun/tools/attach/AttachProviderImpl";
    n.Register(Api, "tempPath", "()Ljava/lang/String;", TempPath);
    n.Register(Api, "volumeFlags", "(Ljava/lang/String;)J", VolumeFlags);
    n.Register(Api, "enumProcesses", "([II)I", EnumProcessIds);
    n.Register(Api, "isLibraryLoadedByProcess", "(Ljava/lang/String;I)Z", LibraryLoadedByProcess);
    constexpr std::string_view Fs = "jdk/internal/agent/FileSystemImpl";
    n.Register(Fs, "init0", "()V", [](VmThread&, const u64*) -> u64 { return 0; });
    n.Register(Fs, "isSecuritySupported0", "(Ljava/lang/String;)Z", IsSecuritySupported);
    n.Register(Fs, "isAccessUserOnly0", "(Ljava/lang/String;)Z", IsAccessUserOnly);
    constexpr std::string_view Rb = "jdk/jpackage/internal/ExecutableRebrander";
    n.Register(Rb, "lockResource", "(Ljava/lang/String;)J", RebrandLock);
    n.Register(Rb, "unlockResource", "(J)Z", RebrandUnlock);
    n.Register(Rb, "iconSwap", "(JLjava/lang/String;)I", IconSwap);
    n.Register(Rb, "versionSwap", "(J[Ljava/lang/String;)I", VersionSwap);
    n.Register("jdk/jpackage/internal/WinExeBundler", "embedMSI", "(JLjava/lang/String;)I", EmbedMsi);
    n.Register("jdk/jpackage/internal/ShortPathUtils", "getShortPath", "(Ljava/lang/String;)Ljava/lang/String;", ShortPath);
    constexpr std::string_view P = "sun/security/smartcardio/PCSC";
    n.Register(P, "SCardEstablishContext", "(I)J", EstablishContext);
    n.Register(P, "SCardListReaders", "(J)[Ljava/lang/String;", ListReaders);
    n.Register(P, "SCardConnect", "(JLjava/lang/String;II)J", Connect);
    n.Register(P, "SCardTransmit", "(JI[BII)[B", Transmit);
    n.Register(P, "SCardStatus", "(J[B)[B", Status);
    n.Register(P, "SCardDisconnect", "(JI)V", Disconnect);
    n.Register(P, "SCardGetStatusChange", "(JJ[I[Ljava/lang/String;)[I", GetStatusChange);
    n.Register(P, "SCardBeginTransaction", "(J)V", BeginTransaction);
    n.Register(P, "SCardEndTransaction", "(JI)V", EndTransaction);
    n.Register(P, "SCardControl", "(JI[B)[B", Control);
}

} // namespace Rift::Runtime

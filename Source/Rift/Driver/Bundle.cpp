#include "Rift/Driver/Bundle.h"

#include "Rift/Archive/Deflate.h"
#include "Rift/Archive/ZipArchive.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/Link/Linker.h"
#include "Rift/Link/PeImage.h"
#include "Rift/Runtime/LinkedImage.h"
#include "Rift/Runtime/Image.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Jit.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Support/BootTrace.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Rift::Driver {

namespace {

constexpr char Magic[8] = {'R', 'I', 'F', 'T', 'A', 'P', 'P', '2'};

void Put32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(u8(v >> (8 * i)));
}
void Put16(std::vector<u8>& out, u16 v) {
    out.push_back(u8(v));
    out.push_back(u8(v >> 8));
}
void Put64(std::vector<u8>& out, u64 v) {
    Put32(out, u32(v));
    Put32(out, u32(v >> 32));
}
void PutBytes(std::vector<u8>& out, std::span<const u8> b) {
    Put64(out, b.size());
    out.insert(out.end(), b.begin(), b.end());
}
void PutStr(std::vector<u8>& out, std::string_view s) { PutBytes(out, {reinterpret_cast<const u8*>(s.data()), s.size()}); }

struct Reader {
    std::span<const u8> in;
    usize pos = 0;
    bool ok = true;
    u64 Get64() {
        if (in.size() - pos < 8)
            return ok = false, 0;
        u64 v;
        std::memcpy(&v, in.data() + pos, 8);
        pos += 8;
        return v;
    }
    std::span<const u8> Bytes() {
        u64 n = Get64();
        if (!ok || in.size() - pos < n)
            return ok = false, std::span<const u8>{};
        auto b = in.subspan(pos, usize(n));
        pos += usize(n);
        return b;
    }
    std::string Str() {
        auto b = Bytes();
        return {b.begin(), b.end()};
    }
};

template <typename T> T Read(std::span<const u8> b, usize at) {
    T v{};
    if (at + sizeof(T) <= b.size())
        std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

template <typename T> void Write(std::vector<u8>& b, usize at, T v) { std::memcpy(b.data() + at, &v, sizeof(T)); }

u32 AlignUp(u32 v, u32 a) { return (v + a - 1) / a * a; }

} // namespace

std::vector<u8> Bundle::Serialize() const {
    std::vector<u8> out(Magic, Magic + 8);
    PutStr(out, mainClass);
    Put64(out, defines.size());
    for (auto& d : defines)
        PutStr(out, d);
    Put64(out, arguments.size());
    for (auto& a : arguments)
        PutStr(out, a);
    u64 hash = 1469598103934665603ull;
    for (auto& [name, data] : jars)
        for (u8 b : data)
            hash = (hash ^ b) * 1099511628211ull;
    Put64(out, hash);
    Put64(out, jars.size());
    for (auto& [name, data] : jars) {
        PutStr(out, name);
        PutBytes(out, data);
    }
    PutBytes(out, image);
    if (!heap.empty())
        PutBytes(out, heap);
    return out;
}

bool Bundle::Deserialize(std::span<const u8> bytes, std::string& error) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), Magic, 8) != 0) {
        error = "not a Rift bundle";
        return false;
    }
    Reader r{bytes, 8};
    mainClass = r.Str();
    for (u64 n = r.Get64(); n-- && r.ok;)
        defines.push_back(r.Str());
    for (u64 n = r.Get64(); n-- && r.ok;)
        arguments.push_back(r.Str());
    jarHash = r.Get64();
    for (u64 n = r.Get64(); n-- && r.ok;) {
        std::string name = r.Str();
        jarViews.push_back({name, r.Bytes()});
    }
    imageView = r.Bytes();
    if (r.ok && r.pos < bytes.size())
        heapView = r.Bytes();
    if (!r.ok)
        error = "corrupt bundle";
    return r.ok;
}

std::vector<u8> JarOfDirectory(const std::string& dir) {
    namespace fs = std::filesystem;
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); ++it) {
        if (!it->is_regular_file())
            continue;
        // Built executables and images are not part of the program, and a directory often holds them.
        std::string ext = it->path().extension().string();
        if (ext == ".exe" || ext == ".rimg" || ext == ".pdb")
            continue;
        std::ifstream in(it->path(), std::ios::binary);
        files.emplace_back(fs::relative(it->path(), dir).generic_string(),
                           std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    }
    return JarOf(files);
}

std::vector<u8> JarOf(const std::vector<std::pair<std::string, std::vector<u8>>>& files) {
    std::vector<u8> out, central;
    u16 count = 0;
    DeflateEncoder encoder(9);
    std::vector<u8> packed;
    for (const auto& [name, data] : files) {
        u32 crc = Crc32(data.data(), data.size());
        u32 offset = u32(out.size());
        packed.clear();
        encoder.Reset();
        encoder.Write(data, packed);
        encoder.Finish(packed);
        bool deflated = packed.size() < data.size();
        const std::vector<u8>& body = deflated ? packed : data;
        u16 method = deflated ? 8 : 0;
        Put32(out, 0x04034b50);
        Put16(out, 20);
        Put16(out, 0);
        Put16(out, method);
        Put32(out, 0);
        Put32(out, crc);
        Put32(out, u32(body.size()));
        Put32(out, u32(data.size()));
        Put16(out, u16(name.size()));
        Put16(out, 0);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), body.begin(), body.end());
        Put32(central, 0x02014b50);
        Put16(central, 20);
        Put16(central, 20);
        Put16(central, 0);
        Put16(central, method);
        Put32(central, 0);
        Put32(central, crc);
        Put32(central, u32(body.size()));
        Put32(central, u32(data.size()));
        Put16(central, u16(name.size()));
        Put16(central, 0);
        Put16(central, 0);
        Put16(central, 0);
        Put16(central, 0);
        Put32(central, 0);
        Put32(central, offset);
        central.insert(central.end(), name.begin(), name.end());
        ++count;
    }
    u32 centralAt = u32(out.size());
    out.insert(out.end(), central.begin(), central.end());
    Put32(out, 0x06054b50);
    Put16(out, 0);
    Put16(out, 0);
    Put16(out, count);
    Put16(out, count);
    Put32(out, u32(central.size()));
    Put32(out, centralAt);
    Put16(out, 0);
    return out;
}

#ifdef _WIN32
// Built executables are the runtime alone with the program added: riftrt beside this executable, or this one.
std::filesystem::path RuntimeBase() {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::filesystem::path runtime = std::filesystem::path(self).parent_path() / "riftrt.exe";
    std::error_code ec;
    return std::filesystem::is_regular_file(runtime, ec) ? runtime : std::filesystem::path(self);
}
#endif

bool WriteExecutable(const std::string& path, std::span<const u8> payload, std::string& error) {
#ifdef _WIN32
    std::ifstream in(RuntimeBase(), std::ios::binary);
    std::vector<u8> exe((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    u32 pe = Read<u32>(exe, 0x3c);
    if (Read<u32>(exe, pe) != 0x4550) {
        error = "runtime executable is not a PE file";
        return false;
    }
    usize fileHeader = pe + 4;
    u16 sections = Read<u16>(exe, fileHeader + 2);
    u16 optSize = Read<u16>(exe, fileHeader + 16);
    usize opt = fileHeader + 20;
    if (Read<u16>(exe, opt) != 0x20b) {
        error = "runtime executable is not PE32+";
        return false;
    }
    u32 sectionAlign = Read<u32>(exe, opt + 32), fileAlign = Read<u32>(exe, opt + 36);
    u32 headersSize = Read<u32>(exe, opt + 60);
    usize table = opt + optSize;
    usize newHeader = table + usize(sections) * 40;
    if (newHeader + 40 > headersSize) {
        error = "no room for another section header";
        return false;
    }
    u32 nextVa = 0;
    for (u16 i = 0; i < sections; ++i) {
        usize h = table + usize(i) * 40;
        nextVa = std::max(nextVa, AlignUp(Read<u32>(exe, h + 12) + std::max(Read<u32>(exe, h + 8), Read<u32>(exe, h + 16)),
                                          sectionAlign));
    }
    // Any signature or debug data past the last section stays where it is; the section goes after it.
    exe.resize(AlignUp(u32(exe.size()), fileAlign), 0);
    u32 raw = u32(exe.size());
    u32 rawSize = AlignUp(u32(payload.size()), fileAlign);
    exe.insert(exe.end(), payload.begin(), payload.end());
    exe.resize(usize(raw) + rawSize, 0);
    std::memcpy(exe.data() + newHeader, ".rift\0\0\0", 8);
    Write<u32>(exe, newHeader + 8, u32(payload.size()));
    Write<u32>(exe, newHeader + 12, nextVa);
    Write<u32>(exe, newHeader + 16, rawSize);
    Write<u32>(exe, newHeader + 20, raw);
    Write<u32>(exe, newHeader + 24, 0);
    Write<u32>(exe, newHeader + 28, 0);
    Write<u32>(exe, newHeader + 32, 0);
    Write<u32>(exe, newHeader + 36, 0x40000040); // initialized data, readable
    Write<u16>(exe, fileHeader + 2, u16(sections + 1));
    Write<u32>(exe, opt + 56, AlignUp(nextVa + u32(payload.size()), sectionAlign)); // SizeOfImage
    Write<u32>(exe, opt + 64, 0);                                                    // checksum
    Write<u32>(exe, opt + 112 + 4 * 8, 0); // the certificate table no longer covers the file
    Write<u32>(exe, opt + 112 + 4 * 8 + 4, 0);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(exe.data()), std::streamsize(exe.size()));
    if (!out) {
        error = "cannot write " + path;
        return false;
    }
    return true;
#else
    error = "executables are only written on Windows";
    return false;
#endif
}

bool WriteLinkedExecutable(const std::string& path, Link::Linker& linker, std::span<const u8> payload,
                           std::span<const u8> classes, std::string& error) {
#ifdef _WIN32
    std::ifstream in(RuntimeBase(), std::ios::binary);
    std::vector<u8> exe((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Link::PeImage pe;
    if (!pe.Load(exe, error))
        return false;
    std::vector<Link::PeSection> sections(3);
    sections[0].name = ".rtext";
    sections[0].kind = Link::PeSection::Code;
    sections[0].bytes = std::move(linker.text);
    sections[1].name = ".rgot";
    sections[1].kind = Link::PeSection::ReadWrite;
    sections[1].zeroTail = linker.slotCount * 8;
    sections[2].name = ".rift";
    sections[2].bytes.assign(payload.begin(), payload.end());
    if (!classes.empty()) {
        sections.emplace_back().name = ".rcls";
        sections.back().bytes.assign(classes.begin(), classes.end());
    }
    if (!pe.Plan(sections, error))
        return false;
    linker.text = std::move(sections[0].bytes);
    linker.Patch(sections[0].rva, sections[1].rva);
    sections[0].bytes = std::move(linker.text);
    return pe.Write(path, sections, error);
#else
    (void)path, (void)linker, (void)payload, (void)classes;
    error = "executables are only written on Windows";
    return false;
#endif
}

std::span<const u8> EmbeddedPayload() { return EmbeddedSection(".rift"); }

std::span<const u8> EmbeddedSection(std::string_view name) {
#ifdef _WIN32
    auto* base = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
    u32 pe = *reinterpret_cast<const u32*>(base + 0x3c);
    const u8* fileHeader = base + pe + 4;
    u16 sections = *reinterpret_cast<const u16*>(fileHeader + 2);
    u16 optSize = *reinterpret_cast<const u16*>(fileHeader + 16);
    const u8* table = fileHeader + 20 + optSize;
    for (u16 i = 0; i < sections; ++i) {
        const u8* h = table + usize(i) * 40;
        char want[8] = {};
        std::memcpy(want, name.data(), std::min<usize>(name.size(), 8));
        if (std::memcmp(h, want, 8) == 0)
            return {base + *reinterpret_cast<const u32*>(h + 12), *reinterpret_cast<const u32*>(h + 8)};
    }
#endif
    return {};
}

int RunBundle(std::span<const u8> payload, int argc, char** argv) {
    BootMark("bundle");
    Bundle b;
    std::string err;
    if (!b.Deserialize(payload, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    SymbolTable symbols;
    ClassPath cp(symbols);
    // Classes load from the executable's class table; the bundled class files remain for resources and for
    // anything the table lacks.
    FrozenClasses frozen;
    if (std::span<const u8> table = EmbeddedSection(".rcls"); !table.empty() && !std::getenv("RIFT_NO_CLASS_TABLE")) {
        if (frozen.Open(table, symbols))
            cp.SetFrozen(&frozen);
        else
            std::fprintf(stderr, "warning: unusable class table; loading class files\n");
    }
    // The class library classes come with the executable; an installed JDK only supplies what the build never
    // saw, such as classes named by reflection alone.
    bool bundledLibrary = std::any_of(b.jarViews.begin(), b.jarViews.end(),
                                      [](const auto& j) { return j.first == LibraryJarName; });
    std::string lib = std::getenv("RIFT_NO_JDK") ? std::string() : AutoDetectJdk();
    if (!bundledLibrary && (lib.empty() || !AddEntry(cp, lib, true))) {
        std::fprintf(stderr, "no Java class library found; set JAVA_HOME\n");
        return 1;
    }
    // The class library opens class path jars itself for resources, so they live in a cache folder named by the
    // bundle's contents and are written there once.
    BootMark("class library");
    namespace fs = std::filesystem;
    u64 hash = b.jarHash;
    std::error_code ec;
    fs::path cache = fs::temp_directory_path(ec) / std::format("rift-{:016x}", hash);
    fs::create_directories(cache, ec);
    std::vector<std::string> entries;
    std::string javaHome;
    for (usize i = 0; i < b.jarViews.size(); ++i) {
        auto& [name, data] = b.jarViews[i];
        fs::path file = cache / std::format("{}-{}", i, name);
        if (fs::file_size(file, ec) != data.size()) {
            fs::path part = file;
            part += ".part";
            std::ofstream out(part, std::ios::binary);
            out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
            out.close();
            fs::rename(part, file, ec);
        }
        std::string path = file.string();
        if (name == HomeJarName) {
            fs::path home = cache / "home";
            if (!fs::exists(home / ".done", ec)) {
                ZipArchive zip;
                if (zip.Open(path)) {
                    for (const ZipEntry& e : zip.Entries()) {
                        std::vector<u8> bytes;
                        if (!zip.Extract(e, bytes))
                            continue;
                        fs::path out = home / std::string(e.name);
                        fs::create_directories(out.parent_path(), ec);
                        std::ofstream(out, std::ios::binary)
                            .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
                    }
                    std::ofstream(home / ".done") << "1";
                }
            }
            javaHome = home.string();
            continue;
        }
        if (!cp.AddJar(path, err, name == LibraryJarName)) {
            std::fprintf(stderr, "%s: %s\n", name.c_str(), err.c_str());
            return 1;
        }
        if (name != LibraryJarName)
            entries.push_back(path);
    }
    if (bundledLibrary && !lib.empty())
        AddEntry(cp, lib, true);
    BootMark("jars");
    Universe universe(cp, symbols);
    JClass* mainClass = universe.Lookup(b.mainClass);
    if (!mainClass) {
        std::fprintf(stderr, "main class not found: %s\n", b.mainClass.c_str());
        return 1;
    }
    std::vector<std::string> args = b.arguments;
    for (int i = 1; i < argc; ++i)
        args.push_back(argv[i]);
    Runtime::Vm vm(universe, cp, entries);
    if (!javaHome.empty())
        vm.SetProperty("java.home", javaHome);
    // Foreign calls bind their arguments with the class library's compiled interpreter rather than bytecode it
    // spins per call shape, which a closed world could only interpret; the common shapes skip both.
    vm.SetProperty("jdk.internal.foreign.DowncallLinker.USE_SPEC", "false");
    vm.SetProperty("jdk.internal.foreign.UpcallLinker.USE_SPEC", "false");
    for (const std::string& d : b.defines) {
        usize eq = d.find('=');
        vm.SetProperty(d.substr(0, eq), eq == std::string::npos ? "" : d.substr(eq + 1));
    }
    std::span<const u8> imageBytes = b.imageView;
    // rift build runs the executable once with this set, to save the heap archive it then embeds.
    if (const char* dump = std::getenv("RIFT_DUMP_HEAP"))
        vm.SetDumpHeap(dump);
    else if (!b.heapView.empty() && !std::getenv("RIFT_NO_HEAP_ARCHIVE"))
        vm.SetHeapArchive(b.heapView);
    vm.SetBootHook([&vm, imageBytes, payload](Runtime::VmThread& t) {
        Runtime::Image image;
        std::string why;
        if (imageBytes.empty())
            return true;
        if (Runtime::LinkedImage::Is(imageBytes)) {
            Runtime::LinkedImage linked;
            std::span<const u8> text = EmbeddedSection(".rtext"), table = EmbeddedSection(".rgot");
            if (!linked.Parse(imageBytes, why) || text.empty() || table.empty()) {
                std::fprintf(stderr, "image: %s\n", why.empty() ? "missing sections" : why.c_str());
                return false;
            }
            vm.Interp().GetJit().AddLinked(linked, text.data(),
                                           reinterpret_cast<u64*>(const_cast<u8*>(table.data())));
            vm.Interp().SetClosedWorld();
            BootMark("image");
            (void)t;
            return true;
        }
        if (!image.Deserialize(imageBytes, why)) {
            std::fprintf(stderr, "image: %s\n", why.c_str());
            return false;
        }
        // The code views point into the executable's mapped payload, which lives as long as the process.
        vm.Interp().GetJit().AddImage(std::move(image));
        BootMark("image");
        (void)t;
        return true;
    });
    Runtime::ExitProcessNow(vm.Run(mainClass, args));
}

} // namespace Rift::Driver

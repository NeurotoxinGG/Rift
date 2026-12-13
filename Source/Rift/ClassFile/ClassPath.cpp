#include <fstream>
#include "Rift/ClassFile/ClassPath.h"

#include "Rift/Support/File.h"

#include <cstring>
#include <filesystem>

namespace Rift {

bool ClassPath::AddJar(const std::string& path, std::string& error, bool library) {
    auto zip = std::make_unique<ZipArchive>();
    if (!zip->Open(path)) {
        error = zip->Error();
        return false;
    }
    m_jars.push_back({std::move(zip), library});
    return true;
}

bool ClassPath::AddJarMemory(std::vector<u8> data, std::string& error, bool library) {
    auto zip = std::make_unique<ZipArchive>();
    if (!zip->OpenMemory(std::move(data))) {
        error = zip->Error();
        return false;
    }
    m_jars.push_back({std::move(zip), library});
    return true;
}

bool ClassPath::AddJImage(const std::string& path, std::string& error, bool library) {
    auto image = std::make_unique<JImage>();
    if (!image->Open(path)) {
        error = image->Error();
        return false;
    }
    m_images.push_back({std::move(image), library});
    return true;
}

bool ClassPath::AddDirectory(const std::string& path, bool library) {
    m_directories.push_back({path, library});
    return true;
}

void ClassPath::ForEachLibraryFile(const std::function<void(std::string_view)>& f) const {
    for (const auto& [image, library] : m_images)
        if (library)
            image->ForEach([&](std::string_view n) {
                if (n != "module-info.class")
                    f(n);
            });
}

void ClassPath::ForEachLibraryModuleFile(
    const std::function<void(std::string_view, std::string_view)>& f) const {
    for (const auto& [image, library] : m_images)
        if (library)
            image->ForEachInModule([&](std::string_view n, std::string_view m) { f(n, m); });
}

void ClassPath::ForEachLibraryModuleInfo(
    const std::function<void(std::string_view, std::span<const u8>)>& f) const {
    for (const auto& [image, library] : m_images)
        if (library)
            image->ForEachModuleInfo([&](std::string_view m, const std::vector<u8>& b) { f(m, b); });
}

void ClassPath::ForEachApplicationResource(
    const std::function<void(std::string_view, std::span<const u8>)>& f) const {
    for (const auto& [jar, library] : m_jars)
        if (!library)
            for (const ZipEntry& e : jar->Entries()) {
                std::vector<u8> bytes;
                if (!e.name.ends_with(".class") && !e.name.ends_with("/") && jar->Extract(e, bytes))
                    f(e.name, bytes);
            }
    for (const auto& [dir, library] : m_directories) {
        if (library)
            continue;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file() || it->path().extension() == ".class")
                continue;
            std::ifstream in(it->path(), std::ios::binary);
            std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            f(std::filesystem::relative(it->path(), dir).generic_string(), bytes);
        }
    }
}

void ClassPath::ForEachClassName(const std::function<void(std::string_view)>& f, bool includeLibrary) const {
    for (const auto& [image, library] : m_images)
        if (includeLibrary || !library)
            image->ForEach([&](std::string_view n) {
                if (n.ends_with(".class") && n != "module-info.class")
                    f(n.substr(0, n.size() - 6));
            });
    for (const auto& [jar, library] : m_jars)
        if (includeLibrary || !library)
            for (const ZipEntry& e : jar->Entries())
                if (e.name.size() > 6 && e.name.ends_with(".class") &&
                    e.name.find("META-INF/") == std::string_view::npos && e.name != "module-info.class")
                    f(e.name.substr(0, e.name.size() - 6));
    for (const auto& [dir, library] : m_directories) {
        if (!includeLibrary && library)
            continue;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file() || it->path().extension() != ".class")
                continue;
            std::string rel = std::filesystem::relative(it->path(), dir).generic_string();
            if (rel != "module-info.class")
                f(std::string_view(rel).substr(0, rel.size() - 6));
        }
    }
}

const u8* ClassPath::Store(std::vector<u8>& bytes) {
    m_rawBytes += bytes.size();
    auto* p = static_cast<u8*>(m_arena.Allocate(bytes.size(), 8));
    std::memcpy(p, bytes.data(), bytes.size());
    return p;
}

const ClassFile* ClassPath::Define(std::vector<u8> bytes, std::string& error, bool library) {
    const u8* stored = Store(bytes);
    ClassFileError err;
    const ClassFile* cf = m_parser.Parse({stored, bytes.size()}, err);
    if (!cf) {
        error = err.message;
        return nullptr;
    }
    // A name looked up before and not found may be defined now.
    auto [it, fresh] = m_loaded.emplace(cf->name.id, cf);
    if (!fresh && it->second) {
        error = "duplicate class " + std::string(m_symbols.Str(cf->name));
        return nullptr;
    }
    it->second = cf;
    if (library)
        m_libraryClasses.insert(cf->name.id);
    return cf;
}

const ClassFile* ClassPath::Load(Symbol name) {
    if (auto it = m_loaded.find(name.id); it != m_loaded.end())
        return it->second;
    if (m_frozen) {
        bool library = false;
        if (const ClassFile* cf = m_frozen->Load(name, m_arena, library)) {
            if (library)
                m_libraryClasses.insert(name.id);
            ++m_fromTable;
            m_loaded.emplace(name.id, cf);
            return cf;
        }
    }
    std::string file(m_symbols.Str(name));
    file += ".class";
    std::vector<u8> bytes;
    bool library = false;
    bool found = Read(file, bytes, library);
    if (found && library)
        m_libraryClasses.insert(name.id);
    const ClassFile* cf = nullptr;
    m_lastError.clear();
    if (found) {
        ++m_parsed;
        const u8* stored = Store(bytes);
        ClassFileError err;
        cf = m_parser.Parse({stored, bytes.size()}, err);
        if (!cf)
            m_lastError = file + ": " + err.message;
        else if (cf->name != name)
            cf = nullptr, m_lastError = file + ": class name mismatch";
    }
    m_loaded.emplace(name.id, cf);
    return cf;
}

bool ClassPath::Read(const std::string& file, std::vector<u8>& bytes, bool& library) {
    bool found = false;
    library = false;
    for (const auto& image : m_images)
        if ((found = image.value->Read(file, bytes))) {
            library = image.library;
            break;
        }
    for (usize i = 0; !found && i < m_jars.size(); ++i) {
        const auto& jar = m_jars[i].value;
        if (const ZipEntry* e = jar->Find(file)) {
            found = jar->Extract(*e, bytes);
            library = m_jars[i].library;
            break;
        }
    }
    for (usize i = 0; !found && i < m_directories.size(); ++i)
        if ((found = ReadFile(m_directories[i].value + "/" + file, bytes)))
            library = m_directories[i].library;
    return found;
}

} // namespace Rift

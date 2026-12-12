#include "Rift/ClassFile/ClassPath.h"

#include "Rift/Support/File.h"

#include <cstring>

namespace Rift {

bool ClassPath::AddJar(const std::string& path, std::string& error) {
    auto zip = std::make_unique<ZipArchive>();
    if (!zip->Open(path)) {
        error = zip->Error();
        return false;
    }
    m_jars.push_back(std::move(zip));
    return true;
}

bool ClassPath::AddJImage(const std::string& path, std::string& error) {
    auto image = std::make_unique<JImage>();
    if (!image->Open(path)) {
        error = image->Error();
        return false;
    }
    m_images.push_back(std::move(image));
    return true;
}

bool ClassPath::AddDirectory(const std::string& path) {
    m_directories.push_back(path);
    return true;
}

const u8* ClassPath::Store(std::vector<u8>& bytes) {
    auto* p = static_cast<u8*>(m_arena.Allocate(bytes.size(), 8));
    std::memcpy(p, bytes.data(), bytes.size());
    return p;
}

const ClassFile* ClassPath::Load(Symbol name) {
    if (auto it = m_loaded.find(name.id); it != m_loaded.end())
        return it->second;
    std::string file(m_symbols.Str(name));
    file += ".class";
    std::vector<u8> bytes;
    bool found = false;
    for (const auto& image : m_images)
        if ((found = image->Read(file, bytes)))
            break;
    for (usize i = 0; !found && i < m_jars.size(); ++i) {
        const auto& jar = m_jars[i];
        if (const ZipEntry* e = jar->Find(file)) {
            found = jar->Extract(*e, bytes);
            break;
        }
    }
    for (usize i = 0; !found && i < m_directories.size(); ++i)
        found = ReadFile(m_directories[i] + "/" + file, bytes);
    const ClassFile* cf = nullptr;
    m_lastError.clear();
    if (found) {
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

} // namespace Rift

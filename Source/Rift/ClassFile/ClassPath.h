#pragma once

#include "Rift/Archive/JImage.h"
#include "Rift/Archive/ZipArchive.h"
#include "Rift/ClassFile/ClassFileParser.h"
#include "Rift/Support/Arena.h"

#include <memory>
#include <unordered_map>

namespace Rift {

class ClassPath {
public:
    explicit ClassPath(SymbolTable& symbols) : m_symbols(symbols), m_parser(m_arena, symbols) {}

    bool AddJar(const std::string& path, std::string& error);
    bool AddDirectory(const std::string& path);
    bool AddJImage(const std::string& path, std::string& error);

    const ClassFile* Load(Symbol internalName);
    const ClassFile* Load(std::string_view internalName) { return Load(m_symbols.Intern(internalName)); }

    template <typename F> void ForEachClassName(F&& f) const {
        for (const auto& image : m_images)
            image->ForEach([&](std::string_view n) {
                if (n.ends_with(".class") && n != "module-info.class")
                    f(n.substr(0, n.size() - 6));
            });
        for (const auto& jar : m_jars)
            for (const ZipEntry& e : jar->Entries())
                if (e.name.size() > 6 && e.name.ends_with(".class") && e.name.find("META-INF/") == std::string_view::npos)
                    f(e.name.substr(0, e.name.size() - 6));
    }

    SymbolTable& Symbols() { return m_symbols; }
    const std::string& LastError() const { return m_lastError; }
    usize ArenaBytes() const { return m_arena.BytesAllocated(); }

private:
    const u8* Store(std::vector<u8>& bytes);

    SymbolTable& m_symbols;
    Arena m_arena{1 << 20};
    ClassFileParser m_parser;
    std::vector<std::unique_ptr<JImage>> m_images;
    std::vector<std::unique_ptr<ZipArchive>> m_jars;
    std::vector<std::string> m_directories;
    std::unordered_map<u32, const ClassFile*> m_loaded;
    std::string m_lastError;
};

} // namespace Rift

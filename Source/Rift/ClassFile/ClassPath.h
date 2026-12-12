#pragma once

#include "Rift/Archive/JImage.h"
#include "Rift/Archive/ZipArchive.h"
#include "Rift/ClassFile/ClassFileParser.h"
#include "Rift/Support/Arena.h"

#include <functional>
#include <memory>
#include <unordered_map>

namespace Rift {

class ClassPath {
public:
    explicit ClassPath(SymbolTable& symbols) : m_symbols(symbols), m_parser(m_arena, symbols) {}

    bool AddJar(const std::string& path, std::string& error, bool library = false);
    bool AddDirectory(const std::string& path, bool library = false);
    bool AddJImage(const std::string& path, std::string& error, bool library = false);

    const ClassFile* Load(Symbol internalName);
    const ClassFile* Load(std::string_view internalName) { return Load(m_symbols.Intern(internalName)); }

    // Visits internal class names; library sources are skipped unless includeLibrary.
    void ForEachClassName(const std::function<void(std::string_view)>& f, bool includeLibrary = true) const;

    SymbolTable& Symbols() { return m_symbols; }
    const std::string& LastError() const { return m_lastError; }
    usize ArenaBytes() const { return m_arena.BytesAllocated(); }

private:
    const u8* Store(std::vector<u8>& bytes);

    SymbolTable& m_symbols;
    Arena m_arena{1 << 20};
    ClassFileParser m_parser;
    template <typename T> struct Source {
        T value;
        bool library;
    };

    std::vector<Source<std::unique_ptr<JImage>>> m_images;
    std::vector<Source<std::unique_ptr<ZipArchive>>> m_jars;
    std::vector<Source<std::string>> m_directories;
    std::unordered_map<u32, const ClassFile*> m_loaded;
    std::string m_lastError;
};

} // namespace Rift

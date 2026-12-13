#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Rift::Link {
class Linker;
}

namespace Rift::Driver {

// A program packed into a Rift executable: its class path, launch settings and ahead-of-time image.
struct Bundle {
    std::string mainClass;
    std::vector<std::string> defines;   // key=value system properties
    std::vector<std::string> arguments; // passed before the command line's own
    // Built bundles own their contents; loaded ones view them inside the executable.
    std::vector<std::pair<std::string, std::vector<u8>>> jars;
    std::vector<u8> image;
    std::vector<u8> heap; // the class library's booted objects, saved by the executable itself
    std::vector<std::pair<std::string, std::span<const u8>>> jarViews;
    std::span<const u8> imageView;
    std::span<const u8> heapView;
    u64 jarHash = 0; // of the jars, computed when built, so loading need not read them

    std::vector<u8> Serialize() const;
    bool Deserialize(std::span<const u8> bytes, std::string& error);
};

// Packs a directory of class and resource files into an uncompressed jar.
std::vector<u8> JarOfDirectory(const std::string& dir);
// A stored (uncompressed) jar of the given files.
std::vector<u8> JarOf(const std::vector<std::pair<std::string, std::vector<u8>>>& files);
// The bundled jar holding the class library classes the program can use.
constexpr const char* LibraryJarName = "rift-jdk.jar";
// The bundled files of the class library's home that the library reads, such as time zones and security settings.
constexpr const char* HomeJarName = "rift-home.jar";
// Writes a copy of the running executable with payload as an added .rift section.
bool WriteExecutable(const std::string& path, std::span<const u8> payload, std::string& error);
// Writes the runtime with the linker's code and address table as sections of their own, and payload.
// classes is a frozen class table (see FrozenClasses), its own section so it is read in place.
bool WriteLinkedExecutable(const std::string& path, Link::Linker& linker, std::span<const u8> payload,
                           std::span<const u8> classes, std::string& error);
// The .rift section of the running executable, or empty.
std::span<const u8> EmbeddedPayload();
// A section of the running executable, by name.
std::span<const u8> EmbeddedSection(std::string_view name);
// Runs the bundled program with the command line's arguments.
int RunBundle(std::span<const u8> payload, int argc, char** argv);

} // namespace Rift::Driver

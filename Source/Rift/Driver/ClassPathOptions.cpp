#include "Rift/Driver/ClassPathOptions.h"

#include "Rift/Cli/Diagnostics.h"
#include "Rift/Cli/Progress.h"

#include <cstdlib>
#include <filesystem>

namespace Rift::Driver {

namespace fs = std::filesystem;

std::vector<Cli::OptionSpec> ClassPathOptionSpecs() {
    return {
        {.name = "class-path", .shortName = 0, .kind = Cli::OptionKind::List, .valueName = "paths",
         .help = "Jars, directories or jimages to load classes from (';'-separated)"},
        {.name = "cp", .kind = Cli::OptionKind::List, .valueName = "paths", .help = "Alias for --class-path"},
        {.name = "classpath", .kind = Cli::OptionKind::List, .valueName = "paths", .help = "Alias for --class-path"},
        {.name = "jdk", .kind = Cli::OptionKind::Value, .valueName = "path",
         .help = "JDK home, lib/modules or rt.jar to use as the class library", .defaultValue = "auto"},
    };
}

std::vector<std::string> SplitPathList(std::string_view list) {
    std::vector<std::string> out;
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
#endif
    while (!list.empty()) {
        usize i = list.find(sep);
        std::string_view part = list.substr(0, i);
        if (!part.empty())
            out.emplace_back(part);
        if (i == std::string_view::npos)
            break;
        list.remove_prefix(i + 1);
    }
    return out;
}

std::string FindJdkLibrary(std::string_view home) {
    fs::path p(home);
    std::error_code ec;
    if (fs::is_regular_file(p, ec))
        return p.generic_string();
    for (const char* rel : {"lib/modules", "jre/lib/rt.jar", "lib/rt.jar"})
        if (fs::is_regular_file(p / rel, ec))
            return (p / rel).generic_string();
    return {};
}

namespace {

std::string AutoDetectJdk() {
    if (const char* home = std::getenv("JAVA_HOME"))
        if (std::string lib = FindJdkLibrary(home); !lib.empty())
            return lib;
#ifdef _WIN32
    std::error_code ec;
    std::string best;
    for (const char* root : {"C:/Program Files/Java", "C:/Program Files/Eclipse Adoptium", "C:/Program Files/Zulu"})
        for (const auto& e : fs::directory_iterator(root, ec))
            if (std::string lib = FindJdkLibrary(e.path().generic_string()); !lib.empty() && lib > best)
                best = lib;
    return best;
#else
    return {};
#endif
}

bool AddEntry(ClassPath& cp, const std::string& path, bool library) {
    std::string err;
    std::error_code ec;
    bool ok;
    if (path.ends_with("modules") && fs::is_regular_file(path, ec))
        ok = cp.AddJImage(path, err, library);
    else if (path.ends_with(".jar") || path.ends_with(".zip"))
        ok = cp.AddJar(path, err, library);
    else if (fs::is_directory(path, ec))
        ok = cp.AddDirectory(path, library);
    else
        ok = false, err = "no such file or directory";
    if (!ok)
        Cli::Diagnostics::Get().Error(std::format("cannot open class path entry '{}': {}", path, err));
    return ok;
}

} // namespace

bool ConfigureClassPath(const Cli::Args& args, ClassPath& cp, std::vector<std::string>* userEntries) {
    std::string_view jdk = args.Get("jdk", "auto");
    std::string lib = jdk == "auto" ? AutoDetectJdk() : FindJdkLibrary(jdk);
    if (lib.empty()) {
        Cli::Diagnostics::Get().Error(jdk == "auto" ? "no JDK found" : std::format("no class library in '{}'", jdk));
        Cli::Diagnostics::Get().Help("pass --jdk <path> or set JAVA_HOME");
        return false;
    }
    if (!AddEntry(cp, lib, true))
        return false;
    bool verbose = args.Has("verbose");
    if (verbose)
        Cli::Status("Library", lib, Cli::Theme::Note);
    for (std::string_view opt : {"class-path", "cp", "classpath"})
        for (const std::string& list : args.List(opt))
            for (const std::string& e : SplitPathList(list)) {
                if (!AddEntry(cp, e, false))
                    return false;
                if (userEntries)
                    userEntries->push_back(e);
            }
    return true;
}

} // namespace Rift::Driver

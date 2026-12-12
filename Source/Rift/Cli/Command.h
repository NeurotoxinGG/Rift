#pragma once

#include "Rift/Support/Types.h"

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Rift::Cli {

enum class OptionKind : u8 { Flag, Value, List };

struct OptionSpec {
    std::string_view name;
    char shortName = 0;
    OptionKind kind = OptionKind::Flag;
    std::string_view valueName = {};
    std::string_view help = {};
    std::string_view defaultValue = {};
    std::span<const std::string_view> choices = {};
};

struct PositionalSpec {
    std::string_view name;
    std::string_view help;
    bool required = true;
    bool variadic = false;
};

class Args {
public:
    bool Has(std::string_view name) const;
    std::string_view Get(std::string_view name, std::string_view fallback = {}) const;
    u64 GetUInt(std::string_view name, u64 fallback) const;
    std::span<const std::string> List(std::string_view name) const;
    std::span<const std::string> Positionals() const { return m_positionals; }
    std::span<const std::string> Rest() const { return m_rest; }

private:
    friend class App;
    struct Entry {
        std::string_view name;
        std::vector<std::string> values;
    };
    Entry* Find(std::string_view name);
    const Entry* Find(std::string_view name) const;
    std::vector<Entry> m_entries;
    std::vector<std::string> m_positionals;
    std::vector<std::string> m_rest;
};

struct CommandSpec {
    std::string_view name;
    std::string_view summary;
    std::string_view description = {};
    std::vector<OptionSpec> options = {};
    std::vector<PositionalSpec> positionals = {};
    std::vector<std::string_view> examples = {};
    std::function<int(const Args&)> run;
    bool hidden = false;
    bool acceptsRest = false;
};

class App {
public:
    App(std::string_view name, std::string_view version, std::string_view about)
        : m_name(name), m_version(version), m_about(about) {}

    void AddGlobal(OptionSpec spec) { m_globals.push_back(spec); }
    void Add(CommandSpec spec) { m_commands.push_back(std::move(spec)); }
    int Run(int argc, char** argv);

    const Args& Globals() const { return m_globalArgs; }

private:
    const CommandSpec* FindCommand(std::string_view name) const;
    bool Parse(const CommandSpec* cmd, std::vector<std::string>& argv, usize start, Args& out);
    void PrintHelp() const;
    void PrintCommandHelp(const CommandSpec& cmd) const;
    void PrintOptions(std::string& out, std::span<const OptionSpec> options) const;
    std::string Suggest(std::string_view word, std::span<const std::string_view> candidates) const;
    bool ExpandArgFiles(std::vector<std::string>& argv);

    std::string_view m_name;
    std::string_view m_version;
    std::string_view m_about;
    std::vector<OptionSpec> m_globals;
    std::vector<CommandSpec> m_commands;
    Args m_globalArgs;
};

} // namespace Rift::Cli

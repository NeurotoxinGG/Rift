#include "Rift/Cli/Command.h"

#include "Rift/Cli/Diagnostics.h"
#include "Rift/Support/File.h"

#include <algorithm>
#include <charconv>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace Rift::Cli {

namespace {

u32 EditDistance(std::string_view a, std::string_view b) {
    std::vector<u32> row(b.size() + 1);
    for (u32 j = 0; j <= b.size(); ++j)
        row[j] = j;
    for (u32 i = 1; i <= a.size(); ++i) {
        u32 prev = row[0];
        row[0] = i;
        for (u32 j = 1; j <= b.size(); ++j) {
            u32 cur = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, prev + (a[i - 1] != b[j - 1])});
            prev = cur;
        }
    }
    return row[b.size()];
}

#ifdef _WIN32
std::vector<std::string> WideArgv() {
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> out;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(usize(n > 0 ? n - 1 : 0), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        out.push_back(std::move(s));
    }
    LocalFree(wargv);
    return out;
}
#endif

} // namespace

Args::Entry* Args::Find(std::string_view name) {
    for (Entry& e : m_entries)
        if (e.name == name)
            return &e;
    return nullptr;
}

const Args::Entry* Args::Find(std::string_view name) const { return const_cast<Args*>(this)->Find(name); }

bool Args::Has(std::string_view name) const { return Find(name) != nullptr; }

std::string_view Args::Get(std::string_view name, std::string_view fallback) const {
    const Entry* e = Find(name);
    return e && !e->values.empty() ? std::string_view(e->values.back()) : fallback;
}

u64 Args::GetUInt(std::string_view name, u64 fallback) const {
    std::string_view s = Get(name);
    u64 v = fallback;
    if (!s.empty())
        std::from_chars(s.data(), s.data() + s.size(), v);
    return v;
}

std::span<const std::string> Args::List(std::string_view name) const {
    const Entry* e = Find(name);
    return e ? std::span<const std::string>(e->values) : std::span<const std::string>{};
}

const CommandSpec* App::FindCommand(std::string_view name) const {
    for (const CommandSpec& c : m_commands)
        if (c.name == name)
            return &c;
    return nullptr;
}

std::string App::Suggest(std::string_view word, std::span<const std::string_view> candidates) const {
    std::string_view best;
    u32 bestDist = 3;
    for (std::string_view c : candidates) {
        u32 d = EditDistance(word, c);
        if (d < bestDist || (d == bestDist && c.starts_with(word))) {
            bestDist = d;
            best = c;
        }
    }
    return std::string(best);
}

bool App::ExpandArgFiles(std::vector<std::string>& argv) {
    std::vector<std::string> out;
    for (usize i = 0; i < argv.size(); ++i) {
        if (i == 0 || argv[i].size() < 2 || argv[i][0] != '@') {
            out.push_back(std::move(argv[i]));
            continue;
        }
        std::vector<u8> bytes;
        std::string path = argv[i].substr(1);
        if (!ReadFile(path, bytes)) {
            Diagnostics::Get().Error(std::format("cannot read argument file '{}'", path));
            return false;
        }
        std::string cur;
        bool quoted = false, any = false;
        for (u8 c : bytes) {
            if (c == '"') {
                quoted = !quoted;
                any = true;
            } else if (!quoted && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
                if (any || !cur.empty())
                    out.push_back(std::move(cur));
                cur.clear();
                any = false;
            } else {
                cur += char(c);
            }
        }
        if (any || !cur.empty())
            out.push_back(std::move(cur));
    }
    argv = std::move(out);
    return true;
}

bool App::Parse(const CommandSpec* cmd, std::vector<std::string>& argv, usize start, Args& out) {
    auto findLong = [&](std::string_view name) -> const OptionSpec* {
        if (cmd)
            for (const OptionSpec& o : cmd->options)
                if (o.name == name)
                    return &o;
        for (const OptionSpec& o : m_globals)
            if (o.name == name)
                return &o;
        return nullptr;
    };
    auto findShort = [&](char c) -> const OptionSpec* {
        if (cmd)
            for (const OptionSpec& o : cmd->options)
                if (o.shortName == c)
                    return &o;
        for (const OptionSpec& o : m_globals)
            if (o.shortName == c)
                return &o;
        return nullptr;
    };
    auto store = [&](const OptionSpec& o, std::string value) {
        if (!o.choices.empty() && o.kind != OptionKind::Flag &&
            std::find(o.choices.begin(), o.choices.end(), value) == o.choices.end()) {
            std::string list;
            for (std::string_view c : o.choices)
                list += (list.empty() ? "" : ", ") + std::string(c);
            Diagnostics::Get().Error(std::format("invalid value '{}' for --{}", value, o.name));
            Diagnostics::Get().Help(std::format("possible values: {}", list));
            return false;
        }
        Args::Entry* e = out.Find(o.name);
        if (!e)
            e = &out.m_entries.emplace_back(Args::Entry{o.name, {}});
        if (o.kind == OptionKind::Flag)
            e->values.assign(1, "true");
        else if (o.kind == OptionKind::Value)
            e->values.assign(1, std::move(value));
        else
            e->values.push_back(std::move(value));
        return true;
    };
    auto unknown = [&](std::string_view spelled) {
        Diagnostics::Get().Error(std::format("unknown option '{}'", spelled));
        std::vector<std::string> names;
        if (cmd)
            for (const OptionSpec& o : cmd->options)
                names.push_back("--" + std::string(o.name));
        for (const OptionSpec& o : m_globals)
            names.push_back("--" + std::string(o.name));
        std::vector<std::string_view> views(names.begin(), names.end());
        std::string s = Suggest(spelled.substr(0, spelled.find('=')), views);
        if (!s.empty())
            Diagnostics::Get().Help(std::format("did you mean '{}'?", s));
        return false;
    };
    for (usize i = start; i < argv.size(); ++i) {
        std::string& a = argv[i];
        if (a == "--") {
            for (++i; i < argv.size(); ++i)
                (cmd && cmd->acceptsRest ? out.m_rest : out.m_positionals).push_back(argv[i]);
            break;
        }
        if (a.starts_with("--")) {
            usize eq = a.find('=');
            std::string_view name = std::string_view(a).substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
            const OptionSpec* o = findLong(name);
            if (!o)
                return unknown(a);
            if (o->kind == OptionKind::Flag) {
                if (eq != std::string::npos) {
                    Diagnostics::Get().Error(std::format("option '--{}' takes no value", name));
                    return false;
                }
                if (!store(*o, {}))
                    return false;
                continue;
            }
            std::string value;
            if (eq != std::string::npos)
                value = a.substr(eq + 1);
            else if (i + 1 < argv.size())
                value = argv[++i];
            else {
                Diagnostics::Get().Error(std::format("option '--{}' requires a value", name));
                return false;
            }
            if (!store(*o, std::move(value)))
                return false;
            continue;
        }
        if (a.size() > 2 && a[0] == '-' && a[1] != '-') {
            usize eq = a.find('=');
            std::string_view name = std::string_view(a).substr(1, eq == std::string::npos ? std::string::npos : eq - 1);
            if (const OptionSpec* o = findLong(name); o && name.size() > 1 && o->kind != OptionKind::Flag) {
                std::string value;
                if (eq != std::string::npos)
                    value = a.substr(eq + 1);
                else if (i + 1 < argv.size())
                    value = argv[++i];
                else {
                    Diagnostics::Get().Error(std::format("option '-{}' requires a value", name));
                    return false;
                }
                if (!store(*o, std::move(value)))
                    return false;
                continue;
            }
        }
        if (a.size() > 1 && a[0] == '-' && !(a[1] >= '0' && a[1] <= '9')) {
            for (usize k = 1; k < a.size(); ++k) {
                const OptionSpec* o = findShort(a[k]);
                if (!o)
                    return unknown(std::format("-{}", a[k]));
                if (o->kind == OptionKind::Flag) {
                    if (!store(*o, {}))
                        return false;
                    continue;
                }
                std::string value;
                if (k + 1 < a.size())
                    value = a.substr(k + 1);
                else if (i + 1 < argv.size())
                    value = argv[++i];
                else {
                    Diagnostics::Get().Error(std::format("option '-{}' requires a value", a[k]));
                    return false;
                }
                if (!store(*o, std::move(value)))
                    return false;
                break;
            }
            continue;
        }
        out.m_positionals.push_back(a);
    }
    if (cmd) {
        usize required = 0;
        bool variadic = false;
        for (const PositionalSpec& p : cmd->positionals) {
            required += p.required;
            variadic |= p.variadic;
        }
        if (out.m_positionals.size() < required) {
            for (usize k = out.m_positionals.size(); k < cmd->positionals.size(); ++k)
                if (cmd->positionals[k].required) {
                    Diagnostics::Get().Error(std::format("missing required argument <{}>", cmd->positionals[k].name));
                    break;
                }
            Diagnostics::Get().Help(std::format("run '{} help {}' for usage", m_name, cmd->name));
            return false;
        }
        if (!variadic && out.m_positionals.size() > cmd->positionals.size()) {
            Diagnostics::Get().Error(std::format("unexpected argument '{}'", out.m_positionals[cmd->positionals.size()]));
            return false;
        }
    }
    return true;
}

void App::PrintOptions(std::string& out, std::span<const OptionSpec> options) const {
    std::vector<std::string> lefts;
    u32 width = 0;
    for (const OptionSpec& o : options) {
        std::string left = o.shortName ? std::format("-{}, ", o.shortName) : "    ";
        left += "--";
        left += o.name;
        if (o.kind != OptionKind::Flag)
            left += std::format(" <{}>", o.valueName.empty() ? "value" : o.valueName);
        width = std::max(width, u32(left.size()));
        lefts.push_back(std::move(left));
    }
    for (usize i = 0; i < options.size(); ++i) {
        const OptionSpec& o = options[i];
        out += "  ";
        out += PaintOut(Theme::Option, lefts[i]);
        out.append(width - lefts[i].size() + 3, ' ');
        out += o.help;
        if (!o.choices.empty()) {
            std::string list;
            for (std::string_view c : o.choices)
                list += (list.empty() ? "" : "|") + std::string(c);
            out += PaintOut(Theme::Muted, std::format(" [{}]", list));
        }
        if (!o.defaultValue.empty())
            out += PaintOut(Theme::Muted, std::format(" (default: {})", o.defaultValue));
        if (o.kind == OptionKind::List)
            out += PaintOut(Theme::Muted, " (repeatable)");
        out += '\n';
    }
}

void App::PrintHelp() const {
    std::string out;
    out += PaintOut(Theme::Heading, m_name);
    out += ' ';
    out += PaintOut(Theme::Muted, m_version);
    out += "\n";
    out += m_about;
    out += "\n\n";
    out += PaintOut(Theme::Heading, "Usage:");
    out += std::format(" {} ", m_name);
    out += PaintOut(Theme::Accent, "<command>");
    out += PaintOut(Theme::Option, " [options]");
    out += "\n\n";
    out += PaintOut(Theme::Heading, "Commands:") + "\n";
    u32 width = 4;
    for (const CommandSpec& c : m_commands)
        if (!c.hidden)
            width = std::max(width, u32(c.name.size()));
    for (const CommandSpec& c : m_commands) {
        if (c.hidden)
            continue;
        out += "  ";
        out += PaintOut(Theme::Accent, c.name);
        out.append(width - c.name.size() + 3, ' ');
        out += c.summary;
        out += '\n';
    }
    out += "  ";
    out += PaintOut(Theme::Accent, "help");
    out.append(width - 4 + 3, ' ');
    out += "Show help for a command\n\n";
    out += PaintOut(Theme::Heading, "Global options:") + "\n";
    PrintOptions(out, m_globals);
    Out(out);
}

void App::PrintCommandHelp(const CommandSpec& cmd) const {
    std::string out;
    out += cmd.summary;
    out += "\n\n";
    out += PaintOut(Theme::Heading, "Usage:");
    out += std::format(" {} ", m_name);
    out += PaintOut(Theme::Accent, cmd.name);
    if (!cmd.options.empty())
        out += PaintOut(Theme::Option, " [options]");
    for (const PositionalSpec& p : cmd.positionals)
        out += p.required ? std::format(" <{}>{}", p.name, p.variadic ? "..." : "")
                          : std::format(" [{}]{}", p.name, p.variadic ? "..." : "");
    if (cmd.acceptsRest)
        out += " [-- <args>...]";
    out += "\n";
    if (!cmd.description.empty()) {
        out += '\n';
        out += cmd.description;
        out += '\n';
    }
    if (!cmd.positionals.empty()) {
        out += '\n';
        out += PaintOut(Theme::Heading, "Arguments:") + "\n";
        u32 width = 0;
        for (const PositionalSpec& p : cmd.positionals)
            width = std::max(width, u32(p.name.size() + 2));
        for (const PositionalSpec& p : cmd.positionals) {
            std::string left = std::format("<{}>", p.name);
            out += "  ";
            out += PaintOut(Theme::Accent, left);
            out.append(width - left.size() + 3, ' ');
            out += p.help;
            out += '\n';
        }
    }
    if (!cmd.options.empty()) {
        out += '\n';
        out += PaintOut(Theme::Heading, "Options:") + "\n";
        PrintOptions(out, cmd.options);
    }
    if (!cmd.examples.empty()) {
        out += '\n';
        out += PaintOut(Theme::Heading, "Examples:") + "\n";
        for (std::string_view e : cmd.examples)
            out += "  " + PaintOut(Theme::Muted, "$ ") + std::string(e) + "\n";
    }
    Out(out);
}

int App::Run(int argc, char** argv) {
    std::vector<std::string> args;
#ifdef _WIN32
    (void)argc;
    (void)argv;
    args = WideArgv();
#else
    args.assign(argv, argv + argc);
#endif
    ColorMode color = ColorMode::Auto;
    for (usize i = 1; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--color=always" || (a == "--color" && i + 1 < args.size() && args[i + 1] == "always"))
            color = ColorMode::Always;
        else if (a == "--color=never" || (a == "--color" && i + 1 < args.size() && args[i + 1] == "never"))
            color = ColorMode::Never;
    }
    Terminal::Get().Init(color);
    int code = [&] {
        if (!ExpandArgFiles(args))
            return 2;
        usize i = 1;
        while (i < args.size() && args[i].starts_with("-")) {
            if (args[i] == "--version" || args[i] == "-V") {
                Out(std::format("{} {}\n", m_name, m_version));
                return 0;
            }
            if (args[i] == "--help" || args[i] == "-h") {
                PrintHelp();
                return 0;
            }
            const OptionSpec* g = nullptr;
            std::string_view a = args[i];
            for (const OptionSpec& o : m_globals)
                if ((a.starts_with("--") && a.substr(2, a.find('=') - 2) == o.name) ||
                    (a.size() == 2 && a[1] == o.shortName))
                    g = &o;
            if (!g)
                break;
            i += g->kind != OptionKind::Flag && a.find('=') == std::string_view::npos ? 2 : 1;
        }
        if (i >= args.size()) {
            PrintHelp();
            return 2;
        }
        std::string_view name = args[i];
        if (name == "help") {
            if (i + 1 < args.size()) {
                if (const CommandSpec* c = FindCommand(args[i + 1])) {
                    PrintCommandHelp(*c);
                    return 0;
                }
                Diagnostics::Get().Error(std::format("unknown command '{}'", args[i + 1]));
                return 2;
            }
            PrintHelp();
            return 0;
        }
        const CommandSpec* cmd = FindCommand(name);
        if (!cmd) {
            Diagnostics::Get().Error(std::format("unknown command '{}'", name));
            std::vector<std::string_view> names;
            for (const CommandSpec& c : m_commands)
                names.push_back(c.name);
            std::string s = Suggest(name, names);
            if (!s.empty())
                Diagnostics::Get().Help(std::format("did you mean '{}'?", s));
            else
                Diagnostics::Get().Help(std::format("run '{} --help' to list commands", m_name));
            return 2;
        }
        for (usize k = i + 1; k < args.size() && args[k] != "--"; ++k)
            if (args[k] == "--help" || args[k] == "-h") {
                PrintCommandHelp(*cmd);
                return 0;
            }
        std::vector<std::string> globalsOnly(args.begin(), args.begin() + i);
        if (!Parse(nullptr, globalsOnly, 1, m_globalArgs))
            return 2;
        Args parsed;
        if (!Parse(cmd, args, i + 1, parsed))
            return 2;
        for (auto& e : parsed.m_entries)
            for (const OptionSpec& o : m_globals)
                if (o.name == e.name)
                    m_globalArgs.m_entries.push_back(e);
        return cmd->run(parsed);
    }();
    Terminal::Get().Flush();
    return code;
}

} // namespace Rift::Cli

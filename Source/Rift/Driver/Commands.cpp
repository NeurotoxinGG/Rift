#include "Rift/Driver/Commands.h"

#include "Rift/Archive/ZipArchive.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/Cli/Progress.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/ClassFile/Opcodes.h"
#include "Rift/Driver/AnalyzeCommand.h"
#include "Rift/Driver/BuildCommand.h"
#include "Rift/Driver/RunCommand.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/Driver/Highlight.h"
#include "Rift/HIR/GraphBuilder.h"
#include "Rift/HIR/Printer.h"
#include "Rift/HIR/Verifier.h"
#include "Rift/Opt/Pipeline.h"
#include "Rift/R6/SelfTest.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>

namespace Rift::Driver {

namespace {

using namespace Cli;
using Clock = std::chrono::steady_clock;

double SecondsSince(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

std::vector<OptionSpec> WithClassPath(std::vector<OptionSpec> extra) {
    std::vector<OptionSpec> out = ClassPathOptionSpecs();
    out.insert(out.end(), extra.begin(), extra.end());
    return out;
}

const OptionSpec IncludeLibrary{.name = "include-library", .help = "Also process classes of the JDK class library"};
const OptionSpec Optimize{.name = "opt", .shortName = 'O', .help = "Run the canonicalizer on each graph"};

std::vector<std::string> CollectClasses(const ClassPath& cp, bool includeLibrary) {
    std::vector<std::string> names;
    cp.ForEachClassName([&](std::string_view n) { names.emplace_back(n); }, includeLibrary);
    return names;
}

void ReportGrouped(const std::map<std::string, u32>& reasons, std::string_view what) {
    if (reasons.empty())
        return;
    std::vector<std::pair<std::string, u32>> sorted(reasons.begin(), reasons.end());
    std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second > b.second; });
    Table t({"count", std::string(what)}, {Table::Align::Right, Table::Align::Left});
    for (usize i = 0; i < sorted.size() && i < 25; ++i)
        t.Row({PaintErr(Theme::Number, FormatCount(sorted[i].second)), sorted[i].first});
    t.Print(Stream::Err);
    if (sorted.size() > 25)
        Err(PaintErr(Theme::Muted, std::format("  ... {} more\n", sorted.size() - 25)));
}

int VerifyJar(const Args& args) {
    Table table({"archive", "entries", "size", "bad", "time"},
                {Table::Align::Left, Table::Align::Right, Table::Align::Right, Table::Align::Right,
                 Table::Align::Right});
    u32 totalBad = 0;
    for (const std::string& path : args.Positionals()) {
        auto start = Clock::now();
        ZipArchive zip;
        if (!zip.Open(path)) {
            Diagnostics::Get().Error(std::format("{}: {}", path, zip.Error()));
            continue;
        }
        Progress progress;
        Task* task = progress.Add(std::format("Verifying {}", path), zip.Entries().size(), "entries");
        std::vector<u8> buf;
        u64 bytes = 0;
        u32 bad = 0;
        for (const ZipEntry& e : zip.Entries()) {
            if (!zip.Extract(e, buf)) {
                ++bad;
                Diagnostics::Get().Error(std::format("corrupt entry '{}'", e.name), {path});
            }
            bytes += buf.size();
            task->Advance();
        }
        bad ? task->Fail(std::format("{} corrupt", bad)) : task->Finish(FormatBytes(bytes));
        progress.Stop();
        totalBad += bad;
        table.Row({PaintOut(Theme::Path, path), FormatCount(zip.Entries().size()), FormatBytes(bytes),
                   bad ? PaintOut(Theme::Error, FormatCount(bad)) : PaintOut(Theme::Success, "0"),
                   FormatDuration(SecondsSince(start))});
    }
    if (!args.Has("quiet"))
        table.Print();
    return totalBad || Diagnostics::Get().Errors() ? 1 : 0;
}

int Parse(const Args& args) {
    auto start = Clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    if (!ConfigureClassPath(args, cp))
        return 1;
    auto names = CollectClasses(cp, args.Has("include-library"));
    Progress progress;
    Task* task = progress.Add("Parsing", names.size(), "classes");
    u64 methods = 0, codeBytes = 0;
    u32 failed = 0, badCode = 0;
    for (const std::string& name : names) {
        task->SetMessage(name);
        const ClassFile* cf = cp.Load(name);
        task->Advance();
        if (!cf) {
            ++failed;
            Diagnostics::Get().Error(cp.LastError());
            continue;
        }
        for (const MethodInfo& m : cf->methods) {
            ++methods;
            if (!m.code)
                continue;
            u32 len = u32(m.code->bytecode.size());
            codeBytes += len;
            for (u32 pc = 0; pc < len;) {
                u32 n = InstructionLength(m.code->bytecode.data(), pc, len);
                if (!n) {
                    ++badCode;
                    Diagnostics::Get().Error(std::format("malformed bytecode in {}.{} at pc {}", name,
                                                         symbols.Str(m.name), pc));
                    break;
                }
                pc += n;
            }
        }
    }
    failed ? task->Fail(std::format("{} failed", failed)) : task->Finish(std::format("{} classes", FormatCount(names.size())));
    progress.Stop();
    if (!args.Has("quiet")) {
        Table t({"metric", "value"}, {Table::Align::Left, Table::Align::Right});
        t.Row({"classes", FormatCount(names.size())});
        t.Row({"methods", FormatCount(methods)});
        t.Row({"bytecode", FormatBytes(codeBytes)});
        t.Row({"symbols", FormatCount(symbols.Size())});
        t.Row({"metadata", FormatBytes(cp.ArenaBytes())});
        t.Row({"time", FormatDuration(SecondsSince(start))});
        t.Print();
    }
    return failed || badCode ? 1 : 0;
}

int Link(const Args& args) {
    auto start = Clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    if (!ConfigureClassPath(args, cp))
        return 1;
    Universe universe(cp, symbols);
    auto names = CollectClasses(cp, args.Has("include-library"));
    Progress progress;
    Task* task = progress.Add("Linking", names.size(), "classes");
    u32 linked = 0;
    for (const std::string& n : names) {
        task->SetMessage(n);
        linked += universe.Lookup(n) != nullptr;
        task->Advance();
    }
    usize errors = universe.Errors().size();
    errors ? task->Fail(std::format("{}/{} linked", FormatCount(linked), FormatCount(names.size())))
           : task->Finish(std::format("{} classes", FormatCount(linked)));
    progress.Stop();
    std::map<std::string, u32> reasons;
    for (const std::string& e : universe.Errors()) {
        if (args.Has("verbose"))
            Diagnostics::Get().Error(e);
        usize colon = e.find(": ");
        std::string key = colon == std::string::npos ? e : e.substr(0, colon);
        if (key.starts_with("cannot link") && colon != std::string::npos) {
            std::string detail = e.substr(colon + 2);
            key = "cannot link: " + detail.substr(0, detail.rfind(' '));
        }
        ++reasons[key];
    }
    ReportGrouped(reasons, "link error");
    if (!args.Has("quiet")) {
        Table t({"metric", "value"}, {Table::Align::Left, Table::Align::Right});
        t.Row({"linked", std::format("{}/{}", FormatCount(linked), FormatCount(names.size()))});
        t.Row({"universe classes", FormatCount(universe.Classes().size())});
        t.Row({"fields", FormatCount(universe.FieldCount())});
        t.Row({"methods", FormatCount(universe.MethodCount())});
        t.Row({"errors", errors ? PaintOut(Theme::Error, FormatCount(errors)) : PaintOut(Theme::Success, "0")});
        t.Row({"time", FormatDuration(SecondsSince(start))});
        t.Print();
    }
    return errors ? 1 : 0;
}

int Hir(const Args& args) {
    SymbolTable symbols;
    ClassPath cp(symbols);
    if (!ConfigureClassPath(args, cp))
        return 1;
    Universe universe(cp, symbols);
    std::string className(args.Positionals()[0]);
    std::replace(className.begin(), className.end(), '.', '/');
    JClass* c = universe.Lookup(className);
    if (!c) {
        for (const std::string& e : universe.Errors())
            Diagnostics::Get().Error(e);
        return 1;
    }
    std::string_view only = args.Get("method");
    u32 shown = 0;
    bool synthetic = args.Has("synthetic");
    std::vector<JClass*> classes{c};
    for (usize ci = 0; ci < classes.size(); ++ci) {
    for (JMethod& m : classes[ci]->methods) {
        if (!m.info->code || (ci == 0 && !only.empty() && symbols.Str(m.name) != only))
            continue;
        ++shown;
        std::string err;
        auto g = HIR::BuildGraph(universe, &m, {}, err);
        if (!g) {
            Diagnostics::Get().Error(err);
            continue;
        }
        if (args.Has("opt")) {
            Opt::PipelineStats st;
            Opt::Optimize(*g, st);
        }
        std::vector<std::string> errors;
        if (!HIR::Verify(*g, errors))
            for (const std::string& e : errors)
                Diagnostics::Get().Error(std::format("verifier: {}", e));
        std::string text = HIR::Print(*g);
        Out(Terminal::Get().Colors(Stream::Out) ? HighlightHir(text) : text);
        Out("\n");
    }
    if (synthetic)
        for (JClass* g : universe.SyntheticClasses())
            if (std::find(classes.begin(), classes.end(), g) == classes.end())
                classes.push_back(g);
    }
    if (!shown)
        Diagnostics::Get().Error(only.empty() ? std::format("'{}' has no methods with code", className)
                                              : std::format("no method '{}' with code in '{}'", only, className));
    return Diagnostics::Get().Errors() ? 1 : 0;
}

u64 LiveValues(const HIR::Graph& g) {
    u64 n = 0;
    for (HIR::BlockId b = 0; b < g.BlockCount(); ++b) {
        if (g.B(b).dead)
            continue;
        n += g.B(b).params.size();
        g.ForEachValue(b, [&](HIR::ValueId) { ++n; });
    }
    return n;
}

u64 LiveBlocks(const HIR::Graph& g) {
    u64 n = 0;
    for (HIR::BlockId b = 0; b < g.BlockCount(); ++b)
        n += !g.B(b).dead;
    return n;
}

int HirCheck(const Args& args) {
    auto start = Clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    if (!ConfigureClassPath(args, cp))
        return 1;
    Universe universe(cp, symbols);
    auto names = CollectClasses(cp, args.Has("include-library"));
    Progress progress;
    Task* task = progress.Add("Building HIR", names.size(), "classes");
    u64 built = 0, values = 0, blocks = 0;
    u32 failed = 0, invalid = 0;
    std::map<std::string, u32> reasons;
    bool verbose = args.Has("verbose");
    bool optimize = args.Has("opt");
    bool trace = args.Has("trace");
    Opt::PipelineStats st;
    u64 optValues = 0, optBlocks = 0;
    u32 generated = 0;
    auto checkClass = [&](JClass* c) {
        std::string_view name = symbols.Str(c->name);
        for (JMethod& m : c->methods) {
            if (!m.info->code)
                continue;
            if (trace)
                std::fprintf(stderr, "%.*s.%s%s\n", int(name.size()), name.data(), symbols.Str(m.name).data(),
                             symbols.Str(m.desc).data());
            std::string err;
            auto g = HIR::BuildGraph(universe, &m, {}, err);
            if (!g) {
                ++failed;
                if (verbose)
                    Diagnostics::Get().Error(err);
                usize colon = err.find(": ", err.find(" @"));
                std::string why = colon == std::string::npos ? err : err.substr(colon + 2);
                ++reasons[why.substr(0, why.find(' ', why.find(' ') + 1))];
                continue;
            }
            ++built;
            values += LiveValues(*g);
            blocks += LiveBlocks(*g);
            if (optimize) {
                Opt::Optimize(*g, st);
                optValues += LiveValues(*g);
                optBlocks += LiveBlocks(*g);
            }
            std::vector<std::string> errors;
            if (!HIR::Verify(*g, errors)) {
                ++invalid;
                Diagnostics::Get().Error(std::format("verifier failed for {}.{}{}: {}", name, symbols.Str(m.name),
                                                     symbols.Str(m.desc), errors[0]));
            }
        }
    };
    for (const std::string& name : names) {
        task->SetMessage(name);
        task->Advance();
        if (JClass* c = universe.Lookup(name))
            checkClass(c);
        else
            ++reasons["class did not link"];
    }
    for (; generated < universe.SyntheticClasses().size(); ++generated)
        checkClass(universe.SyntheticClasses()[generated]);
    invalid || failed ? task->Fail(std::format("{} methods, {} failed", FormatCount(built), FormatCount(failed)))
                      : task->Finish(std::format("{} methods", FormatCount(built)));
    progress.Stop();
    ReportGrouped(reasons, "failure");
    if (!args.Has("quiet")) {
        double secs = SecondsSince(start);
        Table t({"metric", "value"}, {Table::Align::Left, Table::Align::Right});
        t.Row({"methods built", FormatCount(built)});
        t.Row({"generated classes", FormatCount(generated)});
        t.Row({"failed", failed ? PaintOut(Theme::Warning, FormatCount(failed)) : PaintOut(Theme::Success, "0")});
        t.Row({"invalid", invalid ? PaintOut(Theme::Error, FormatCount(invalid)) : PaintOut(Theme::Success, "0")});
        auto delta = [](u64 before, u64 after) {
            return std::format("{} -> {} ({:+.1f}%)", FormatCount(before), FormatCount(after),
                               before ? (double(after) - double(before)) * 100.0 / double(before) : 0.0);
        };
        if (optimize) {
            t.Row({"values", delta(values, optValues)});
            t.Row({"blocks", delta(blocks, optBlocks)});
            t.Row({"constants folded", FormatCount(st.canon.folded)});
            t.Row({"simplified", FormatCount(st.canon.simplified)});
            t.Row({"guards removed", FormatCount(u64(st.canon.guardsRemoved) + st.gvn.guardsEliminated)});
            t.Row({"class inits removed", FormatCount(st.gvn.classInitsEliminated)});
            t.Row({"values numbered", FormatCount(st.gvn.valuesNumbered)});
            t.Row({"conditions folded", FormatCount(st.gvn.conditionsFolded)});
            t.Row({"branches folded", FormatCount(st.canon.branchesFolded)});
            t.Row({"params removed", FormatCount(st.canon.paramsRemoved)});
            t.Row({"dead removed", FormatCount(st.canon.deadRemoved)});
            t.Row({"blocks merged", FormatCount(st.canon.blocksMerged)});
        } else {
            t.Row({"values", FormatCount(values)});
            t.Row({"blocks", FormatCount(blocks)});
        }
        t.Row({"throughput", std::format("{} methods/s", FormatRate(double(built) / secs))});
        t.Row({"time", FormatDuration(secs)});
        t.Print();
    }
    return failed || invalid ? 1 : 0;
}

} // namespace

void RegisterCommands(App& app) {
    app.Add({.name = "verify-jar",
             .summary = "Decompress every entry of jar files and check their CRCs",
             .positionals = {{.name = "jar", .help = "Jar or zip files to verify", .variadic = true}},
             .examples = {"rift verify-jar client.jar"},
             .run = VerifyJar});
    app.Add({.name = "parse",
             .summary = "Parse all class files on the class path",
             .options = WithClassPath({IncludeLibrary}),
             .examples = {"rift parse -cp app.jar", "rift parse --include-library"},
             .run = Parse});
    app.Add({.name = "link",
             .summary = "Load and link all classes into the closed-world universe",
             .options = WithClassPath({IncludeLibrary}),
             .examples = {"rift link -cp \"client.jar;libs/*.jar\""},
             .run = Link});
    app.Add({.name = "hir",
             .summary = "Print the HIR graphs of a class",
             .options = WithClassPath({{.name = "method", .shortName = 'm', .kind = OptionKind::Value,
                                        .valueName = "name", .help = "Only print methods with this name"},
                                       Optimize,
                                       {.name = "synthetic", .shortName = 's',
                                        .help = "Also print classes generated while building"}}),
             .positionals = {{.name = "class", .help = "Class name, e.g. java.lang.String or net/minecraft/Foo"}},
             .examples = {"rift hir -cp Out/Smoke Hello -m sum"},
             .run = Hir});
    app.Add({.name = "hir-check",
             .summary = "Build and verify the HIR of every method on the class path",
             .options = WithClassPath({IncludeLibrary, Optimize,
                                       {.name = "trace", .help = "Print each method before processing it"}}),
             .examples = {"rift hir-check -cp client.jar", "rift hir-check --include-library"},
             .run = HirCheck});
    app.Add({.name = "analyze",
             .summary = "Find all code reachable from a main class with points-to analysis",
             .options = WithClassPath({{.name = "natives", .help = "List the reachable native methods"},
                                       {.name = "no-runtime-roots", .help = "Only analyze from main"},
                                       {.name = "opt", .shortName = 'O',
                                        .help = "Apply the results and reoptimize every reachable method"}}),
             .positionals = {{.name = "main", .help = "Main class, e.g. net.minecraft.client.main.Main"}},
             .examples = {"rift analyze -cp Out/Smoke Hello", "rift analyze @Out/mc.args net.minecraft.client.main.Main"},
             .run = Analyze});
    app.Add({.name = "r6-test",
             .summary = "Compile and run the R6 code generator self test",
             .options = {{.name = "verbose", .shortName = 'v', .help = "Print each function and its code size"}},
             .examples = {"rift r6-test"},
             .run = [](const Args& args) { return R6::RunSelfTest(args.Has("verbose")); }});
    app.Add({.name = "build",
             .summary = "Compile a program ahead of time into an image",
             .options = WithClassPath({{.name = "output", .shortName = 'o', .kind = Cli::OptionKind::Value,
                                        .valueName = "file", .help = "Image (.rimg) or executable (.exe) to write",
                                        .defaultValue = "app.rimg"},
                                       {.name = "define", .shortName = 'D', .kind = Cli::OptionKind::List,
                                        .valueName = "key=value", .help = "Bake a system property into an executable"},
                                       {.name = "reflect", .kind = Cli::OptionKind::List, .valueName = "file",
                                        .help = "Reachability rules for classes the program loads by computed names"},
                                       {.name = "methods", .kind = Cli::OptionKind::List, .valueName = "file",
                                        .help = "Also compile the methods a run with RIFT_RECORD=file listed"}}),
             .positionals = {{.name = "main", .help = "Main class"}},
             .examples = {"rift build -cp Out/Smoke Hello -o hello.exe",
                          "rift build @Out/mc.args net.minecraft.client.main.Main -o mc.exe -- --version 1.8.9"},
             .run = Build,
             .acceptsRest = true});
    app.Add({.name = "run",
             .summary = "Run a program on the Rift runtime",
             .options = WithClassPath({{.name = "define", .shortName = 'D', .kind = Cli::OptionKind::List,
                                        .valueName = "key=value", .help = "Set a system property"},
                                       {.name = "image", .kind = Cli::OptionKind::Value, .valueName = "file",
                                        .help = "Install the methods of an image built by rift build"}}),
             .positionals = {{.name = "main", .help = "Main class"}},
             .examples = {"rift run -cp Out/Smoke Hello",
                          "rift run @Out/mc.args net.minecraft.client.main.Main -- --version 1.8.9"},
             .run = Run,
             .acceptsRest = true});
}

} // namespace Rift::Driver

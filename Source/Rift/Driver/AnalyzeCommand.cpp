#include "Rift/Driver/AnalyzeCommand.h"

#include "Rift/Analysis/PointsTo.h"
#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/Cli/Progress.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/HIR/Verifier.h"
#include "Rift/Opt/Pipeline.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <map>

namespace Rift::Driver {

using namespace Cli;

int Analyze(const Args& args) {
    auto start = std::chrono::steady_clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    if (!ConfigureClassPath(args, cp))
        return 1;
    Universe universe(cp, symbols);
    std::string mainName(args.Positionals()[0]);
    std::replace(mainName.begin(), mainName.end(), '.', '/');
    JClass* mainClass = universe.Lookup(mainName);
    if (!mainClass) {
        for (const std::string& e : universe.Errors())
            Diagnostics::Get().Error(e);
        return 1;
    }
    Analysis::PointsTo pta(universe);
    std::string err;
    if (!pta.AddMain(mainClass, err)) {
        Diagnostics::Get().Error(err);
        return 1;
    }
    if (!args.Has("no-runtime-roots"))
        pta.AddRuntimeRoots();
    {
        Progress progress;
        Task* task = progress.Add("Analyzing", 0, "methods");
        pta.Run([&](const Analysis::PointsToStats& s) {
            task->Set(s.methods);
            task->SetMessage(std::format("{} types, {} nodes", FormatCount(s.instantiated), FormatCount(s.nodes)));
        });
        auto s = pta.Stats();
        task->Set(s.methods);
        task->Finish(std::format("{} methods reachable", FormatCount(s.methods)));
        progress.Stop();
    }
    auto s = pta.Stats();
    Analysis::ApplyStats applied;
    u64 after = 0;
    if (args.Has("opt")) {
        applied = pta.Apply();
        Opt::PipelineStats ps;
        for (const auto& m : pta.Methods())
            if (m->graph)
                Opt::Optimize(*m->graph, ps);
        for (const auto& m : pta.Methods())
            if (m->graph) {
                std::vector<std::string> errors;
                if (!HIR::Verify(*m->graph, errors))
                    Diagnostics::Get().Error(std::format("verifier failed for {}.{}: {}", symbols.Str(m->method->owner->name),
                                                         symbols.Str(m->method->name), errors[0]));
                for (HIR::BlockId b = 0; b < m->graph->BlockCount(); ++b)
                    if (!m->graph->B(b).dead)
                        m->graph->ForEachValue(b, [&](HIR::ValueId) { ++after; });
            }
    }
    if (args.Has("natives")) {
        std::vector<std::string> names;
        for (JMethod* m : pta.ReachedNatives())
            names.push_back(std::format("{}.{}{}", symbols.Str(m->owner->name), symbols.Str(m->name),
                                        symbols.Str(m->desc)));
        std::sort(names.begin(), names.end());
        for (const std::string& n : names)
            Out(n + "\n");
    }
    if (args.Has("verbose")) {
        std::map<std::string, u32> grouped;
        for (const std::string& e : pta.Errors())
            ++grouped[e.substr(e.find(": ") == std::string::npos ? 0 : e.find(": ") + 2)];
        for (auto& [why, n] : grouped)
            Diagnostics::Get().Warning(std::format("{} x {}", n, why));
    }
    if (!args.Has("quiet")) {
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        Table t({"metric", "value"}, {Table::Align::Left, Table::Align::Right});
        t.Row({"reachable methods", FormatCount(s.methods)});
        t.Row({"  with code", FormatCount(s.withCode)});
        t.Row({"  native", FormatCount(s.natives)});
        t.Row({"  failed to build", s.buildFailures ? PaintOut(Theme::Warning, FormatCount(s.buildFailures))
                                                    : PaintOut(Theme::Success, "0")});
        t.Row({"instantiated types", FormatCount(s.instantiated)});
        t.Row({"loaded classes", FormatCount(universe.Classes().size())});
        t.Row({"flow nodes", FormatCount(s.nodes)});
        t.Row({"flow edges", FormatCount(s.edges)});
        t.Row({"type entries", FormatCount(s.typeEntries)});
        t.Row({"saturated nodes", FormatCount(s.saturated)});
        t.Row({"class objects", FormatCount(s.classObjects)});
        t.Row({"reflective roots", FormatCount(s.reflectiveRoots)});
        t.Row({"open reflection sites", FormatCount(s.openReflectionSites)});
        t.Row({"dynamic class loads", s.dynamicLoads ? PaintOut(Theme::Warning, FormatCount(s.dynamicLoads))
                                                     : PaintOut(Theme::Success, "0")});
        t.Row({"propagations", FormatCount(s.propagations)});
        t.Row({"virtual call sites", FormatCount(s.virtualSites)});
        auto pct = [&](u32 n) {
            return std::format("{} ({:.1f}%)", FormatCount(n), s.virtualSites ? n * 100.0 / s.virtualSites : 0.0);
        };
        t.Row({"  unreached", pct(s.deadSites)});
        t.Row({"  monomorphic", pct(s.monomorphic)});
        t.Row({"  bimorphic", pct(s.bimorphic)});
        t.Row({"  polymorphic", pct(s.polymorphic)});
        if (args.Has("opt")) {
            t.Row({"devirtualized", FormatCount(applied.devirtualized)});
            t.Row({"exact stamps", FormatCount(applied.stampsTightened)});
            t.Row({"values after opt", FormatCount(after)});
        }
        t.Row({"time", FormatDuration(secs)});
        t.Print();
    }
    return 0;
}

} // namespace Rift::Driver

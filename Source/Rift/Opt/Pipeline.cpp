#include "Rift/Opt/Pipeline.h"

namespace Rift::Opt {

namespace {

void Add(CanonicalizeStats& to, const CanonicalizeStats& s) {
    to.folded += s.folded;
    to.simplified += s.simplified;
    to.guardsRemoved += s.guardsRemoved;
    to.branchesFolded += s.branchesFolded;
    to.paramsRemoved += s.paramsRemoved;
    to.deadRemoved += s.deadRemoved;
    to.blocksMerged += s.blocksMerged;
}

void Add(GvnStats& to, const GvnStats& s) {
    to.valuesNumbered += s.valuesNumbered;
    to.guardsEliminated += s.guardsEliminated;
    to.classInitsEliminated += s.classInitsEliminated;
    to.conditionsFolded += s.conditionsFolded;
}

} // namespace

void Optimize(HIR::Graph& g, PipelineStats& stats) {
    Add(stats.canon, Canonicalize(g));
    Add(stats.gvn, GlobalValueNumbering(g));
    Add(stats.canon, Canonicalize(g));
}

} // namespace Rift::Opt

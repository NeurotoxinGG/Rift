#pragma once

#include "Rift/HIR/Graph.h"

namespace Rift::Opt {

struct WidenStats {
    u32 conversions = 0;
    u32 distributed = 0;
};

// Integer value ranges, with counted loop induction variables bounded inside their loop bodies.
class IntRanges {
public:
    explicit IntRanges(const HIR::Graph& g);
    ~IntRanges();
    IntRanges(const IntRanges&) = delete;
    IntRanges& operator=(const IntRanges&) = delete;

    // The range of the I32 value v where it is used in block at.
    void Get(HIR::ValueId v, HIR::BlockId at, i64& lo, i64& hi) const;

private:
    struct Impl;
    Impl* m_impl;
};

// Turns sign extensions of int additions that cannot overflow into additions of the extended operand, so index and
// address arithmetic in loops shares one extended induction variable; distributes long shifts and multiplies by
// constants over additions of constants.
WidenStats WidenConversions(HIR::Graph& g);
// Rewrites long add trees as sums of distinct terms times constants when that takes fewer operations. Returns the
// trees rewritten.
u32 LinearizeSums(HIR::Graph& g);
// Replaces iv % c, for a non-negative induction variable counting up by one and a positive constant c, with a
// remainder carried around the loop that wraps to zero. Returns the remainders rewritten.
u32 ModuloInductions(HIR::Graph& g);

} // namespace Rift::Opt

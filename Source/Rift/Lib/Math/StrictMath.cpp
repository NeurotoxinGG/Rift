#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Math/FdLibm.h"

#include <cmath>

using namespace Rift;
using namespace Rift::Lib;

namespace {

f64 Sqrt(f64 x) { return std::sqrt(x); }

} // namespace

namespace Rift::Lib {

// Math delegates these to StrictMath in the JDK; both get the fdlibm results.
#define RIFT_MATH1(name, fn)                                                                                         \
    Entry<fn>("java/lang/StrictMath", name, "(D)D", PureLeaf), Entry<fn>("java/lang/Math", name, "(D)D", PureLeaf)
#define RIFT_MATH2(name, fn)                                                                                         \
    Entry<fn>("java/lang/StrictMath", name, "(DD)D", PureLeaf), Entry<fn>("java/lang/Math", name, "(DD)D", PureLeaf)

std::span<const LibIntrinsic> MathIntrinsics() {
    static const LibIntrinsic table[] = {
        RIFT_MATH1("sin", FdLibm::Sin),
        RIFT_MATH1("cos", FdLibm::Cos),
        RIFT_MATH1("tan", FdLibm::Tan),
        RIFT_MATH1("asin", FdLibm::Asin),
        RIFT_MATH1("acos", FdLibm::Acos),
        RIFT_MATH1("atan", FdLibm::Atan),
        RIFT_MATH1("exp", FdLibm::Exp),
        RIFT_MATH1("log", FdLibm::Log),
        RIFT_MATH1("log10", FdLibm::Log10),
        RIFT_MATH1("log1p", FdLibm::Log1p),
        RIFT_MATH1("expm1", FdLibm::Expm1),
        RIFT_MATH1("cbrt", FdLibm::Cbrt),
        RIFT_MATH1("sinh", FdLibm::Sinh),
        RIFT_MATH1("cosh", FdLibm::Cosh),
        RIFT_MATH1("tanh", FdLibm::Tanh),
        RIFT_MATH1("asinh", FdLibm::Asinh),
        RIFT_MATH1("acosh", FdLibm::Acosh),
        RIFT_MATH1("atanh", FdLibm::Atanh),
        RIFT_MATH2("atan2", FdLibm::Atan2),
        RIFT_MATH2("pow", FdLibm::Pow),
        RIFT_MATH2("hypot", FdLibm::Hypot),
        RIFT_MATH2("IEEEremainder", FdLibm::IeeeRemainder),
        Entry<Sqrt>("java/lang/StrictMath", "sqrt", "(D)D", PureLeaf | Inlinable),
    };
    return table;
}

#undef RIFT_MATH1
#undef RIFT_MATH2

} // namespace Rift::Lib

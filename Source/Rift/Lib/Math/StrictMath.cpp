#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Math/FdLibm.h"

#include <cmath>

using namespace Rift;
using namespace Rift::Lib;

namespace {

f64 Sqrt(f64 x) { return std::sqrt(x); }

// HotSpot implements these Math methods with Intel libm stubs rather than delegating to StrictMath; the C runtime's
// versions agree with those far more often than fdlibm does (for cbrt fdlibm is the closer one).
f64 Sin(f64 x) { return std::sin(x); }
f64 Cos(f64 x) { return std::cos(x); }
f64 Tan(f64 x) { return std::tan(x); }
f64 Exp(f64 x) { return std::exp(x); }
f64 Log(f64 x) { return std::log(x); }
f64 Log10(f64 x) { return std::log10(x); }
f64 Pow(f64 x, f64 y) { return std::pow(x, y); }
f64 Tanh(f64 x) { return std::tanh(x); }
f64 Sinh(f64 x) { return std::sinh(x); }

} // namespace

namespace Rift::Lib {

// Math delegates the rest to StrictMath in the JDK; both get the fdlibm results.
#define RIFT_STRICT1(name, fn) Entry<fn>("java/lang/StrictMath", name, "(D)D", PureLeaf)
#define RIFT_STRICT2(name, fn) Entry<fn>("java/lang/StrictMath", name, "(DD)D", PureLeaf)
#define RIFT_MATH1(name, fn) RIFT_STRICT1(name, fn), Entry<fn>("java/lang/Math", name, "(D)D", PureLeaf)
#define RIFT_MATH2(name, fn) RIFT_STRICT2(name, fn), Entry<fn>("java/lang/Math", name, "(DD)D", PureLeaf)
#define RIFT_HOTSPOT1(name, strict, fast)                                                                            \
    RIFT_STRICT1(name, strict), Entry<fast>("java/lang/Math", name, "(D)D", PureLeaf)

std::span<const LibIntrinsic> MathIntrinsics() {
    static const LibIntrinsic table[] = {
        RIFT_HOTSPOT1("sin", FdLibm::Sin, Sin),
        RIFT_HOTSPOT1("cos", FdLibm::Cos, Cos),
        RIFT_HOTSPOT1("tan", FdLibm::Tan, Tan),
        RIFT_MATH1("asin", FdLibm::Asin),
        RIFT_MATH1("acos", FdLibm::Acos),
        RIFT_MATH1("atan", FdLibm::Atan),
        RIFT_HOTSPOT1("exp", FdLibm::Exp, Exp),
        RIFT_HOTSPOT1("log", FdLibm::Log, Log),
        RIFT_HOTSPOT1("log10", FdLibm::Log10, Log10),
        RIFT_MATH1("log1p", FdLibm::Log1p),
        RIFT_MATH1("expm1", FdLibm::Expm1),
        RIFT_MATH1("cbrt", FdLibm::Cbrt),
        RIFT_HOTSPOT1("sinh", FdLibm::Sinh, Sinh),
        RIFT_MATH1("cosh", FdLibm::Cosh),
        RIFT_HOTSPOT1("tanh", FdLibm::Tanh, Tanh),
        RIFT_MATH1("asinh", FdLibm::Asinh),
        RIFT_MATH1("acosh", FdLibm::Acosh),
        RIFT_MATH1("atanh", FdLibm::Atanh),
        RIFT_MATH2("atan2", FdLibm::Atan2),
        RIFT_STRICT2("pow", FdLibm::Pow),
        Entry<Pow>("java/lang/Math", "pow", "(DD)D", PureLeaf),
        RIFT_MATH2("hypot", FdLibm::Hypot),
        RIFT_MATH2("IEEEremainder", FdLibm::IeeeRemainder),
        Entry<Sqrt>("java/lang/StrictMath", "sqrt", "(D)D", PureLeaf | Inlinable),
    };
    return table;
}

#undef RIFT_STRICT1
#undef RIFT_STRICT2
#undef RIFT_MATH1
#undef RIFT_MATH2
#undef RIFT_HOTSPOT1

} // namespace Rift::Lib

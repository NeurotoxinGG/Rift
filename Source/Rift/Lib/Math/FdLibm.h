#pragma once

// StrictMath: fdlibm, bit for bit.

#include "Rift/Support/Types.h"

namespace Rift::Lib::FdLibm {

double Sin(double x);
double Cos(double x);
double Tan(double x);
double Asin(double x);
double Acos(double x);
double Atan(double x);
double Atan2(double y, double x);
double Exp(double x);
double Log(double x);
double Log10(double x);
double Log1p(double x);
double Expm1(double x);
double Cbrt(double x);
double Pow(double x, double y);
double Hypot(double x, double y);
double Sinh(double x);
double Cosh(double x);
double Tanh(double x);
double Asinh(double x);
double Acosh(double x);
double Atanh(double x);
double IeeeRemainder(double x, double p);

} // namespace Rift::Lib::FdLibm

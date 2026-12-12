// Port of fdlibm 5.3 as carried by java.lang.FdLibm: StrictMath results bit for bit.

#include "Rift/Lib/Math/FdLibm.h"

#include <bit>
#include <cmath>
#include <limits>

#if defined(_MSC_VER) && !defined(__clang__)
#pragma fp_contract(off)
#elif defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

namespace Rift::Lib::FdLibm {

namespace {

inline i64 JDouble_doubleToRawLongBits(double x) { return std::bit_cast<i64>(x); }
inline double JDouble_longBitsToDouble(i64 x) { return std::bit_cast<double>(x); }
inline bool JDouble_isNaN(double x) { return x != x; }
inline bool JDouble_isFinite(double x) { return std::isfinite(x); }
constexpr double JDouble_POSITIVE_INFINITY = std::numeric_limits<double>::infinity();
constexpr double JDouble_NaN = std::numeric_limits<double>::quiet_NaN();
constexpr double JDouble_MAX_VALUE = 0x1.fffffffffffffp1023;
constexpr double JDouble_MIN_NORMAL = 0x1.0p-1022;
constexpr double JMath_PI = 3.141592653589793;
inline double JMath_abs(double x) { return std::fabs(x); }
inline double JMath_sqrt(double x) { return std::sqrt(x); }
inline double JMath_floor(double x) { return std::floor(x); }
inline double JMath_scalb(double x, int n) { return std::scalbn(x, n); }
inline double JMath_powerOfTwoD(int n) { return std::bit_cast<double>(i64(n + 1023) << 52); }
inline int JInteger_compareUnsigned(int a, int b) { return u32(a) < u32(b) ? -1 : u32(a) == u32(b) ? 0 : 1; }
inline int JLong_compareUnsigned(i64 a, i64 b) { return u64(a) < u64(b) ? -1 : u64(a) == u64(b) ? 0 : 1; }

// Not constexpr, so dividing by it yields an infinity or NaN at run time instead of a compile error.
double Zero = 0.0;

struct Impl {

    static constexpr double Inf = JDouble_POSITIVE_INFINITY;
    static constexpr double TWO24    = 0x1.0p24;
    static constexpr double TWO54    = 0x1.0p54;
    static constexpr double Huge     = 1.0e+300;
    static constexpr int SIGN_BIT        = 0x80000000;
    static constexpr int EXP_BITS        = 0x7ff00000;
    static constexpr int EXP_SIGNIF_BITS = 0x7fffffff;
    static int __LO(double x) {
        i64 transducer = JDouble_doubleToRawLongBits(x);
        return (int)transducer;
    }
    static double __LO(double x, int low) {
        i64 transX = JDouble_doubleToRawLongBits(x);
        return JDouble_longBitsToDouble((transX & 0xFFFFFFFF00000000LL) |
                                       (low    & 0x00000000FFFFFFFFLL));
    }
    static int __HI(double x) {
        i64 transducer = JDouble_doubleToRawLongBits(x);
        return (int)(transducer >> 32);
    }
    static double __HI(double x, int high) {
        i64 transX = JDouble_doubleToRawLongBits(x);
        return JDouble_longBitsToDouble((transX & 0x00000000FFFFFFFFLL) |
                                       ( ((i64)high)) << 32 );
    }
    static double __HI_LO(int high, int low) {
        return JDouble_longBitsToDouble(((i64)high << 32) |
                                       (low & 0xffffffffLL));
    }
    struct Sin {
        static double compute(double x) {
            double y[2] = {};
            double z = 0.0;
            int n, ix;
            ix = __HI(x);
            ix &= EXP_SIGNIF_BITS;
            if (ix <= 0x3fe921fb) {
                return __kernel_sin(x, z, 0);
            } else if (ix >= EXP_BITS) {
                return x - x;
            } else {
                n = RemPio2::__ieee754_rem_pio2(x, y);
                switch(n & 3) {
                case 0: return  Sin::__kernel_sin(y[0], y[1], 1);
                case 1: return  Cos::__kernel_cos(y[0], y[1]);
                case 2: return -Sin::__kernel_sin(y[0], y[1], 1);
                default:
                    return -Cos::__kernel_cos(y[0], y[1]);
                }
            }
        }
        static constexpr double
            S1  = -0x1.5555555555549p-3,
            S2  =  0x1.111111110f8a6p-7,
            S3  = -0x1.a01a019c161d5p-13,
            S4  =  0x1.71de357b1fe7dp-19,
            S5  = -0x1.ae5e68a2b9cebp-26,
            S6  =  0x1.5d93a5acfd57cp-33;
        static double __kernel_sin(double x, double y, int iy) {
            double z, r, v;
            int ix;
            ix = __HI(x) & EXP_SIGNIF_BITS;
            if (ix < 0x3e400000) {
                if ((int)x == 0)
                    return x;
            }
            z       =  x*x;
            v       =  z*x;
            r       =  S2 + z*(S3 + z*(S4 + z*(S5 + z*S6)));
            if (iy == 0) {
                return x + v*(S1 + z*r);
            } else {
                return x - ((z*(0.5*y - v*r) - y) - v*S1);
            }
        }
    };
    struct Cos {
        static double compute(double x) {
            double y[2] = {};
            double z = 0.0;
            int n, ix;
            ix = __HI(x);
            ix &= EXP_SIGNIF_BITS;
            if (ix <= 0x3fe921fb) {
                return __kernel_cos(x, z);
            } else if (ix >= EXP_BITS) {
                return x - x;
            } else {
                n = RemPio2::__ieee754_rem_pio2(x,y);
                switch (n & 3) {
                case 0: return  Cos::__kernel_cos(y[0], y[1]);
                case 1: return -Sin::__kernel_sin(y[0], y[1],1);
                case 2: return -Cos::__kernel_cos(y[0], y[1]);
                default:
                    return  Sin::__kernel_sin(y[0], y[1], 1);
                }
            }
        }
        static constexpr double
            C1  =  0x1.555555555554cp-5,
            C2  = -0x1.6c16c16c15177p-10,
            C3  =  0x1.a01a019cb159p-16,
            C4  = -0x1.27e4f809c52adp-22,
            C5  =  0x1.1ee9ebdb4b1c4p-29,
            C6  = -0x1.8fae9be8838d4p-37;
        static double __kernel_cos(double x, double y) {
            double a, hz, z, r, qx = 0.0;
            int ix;
            ix = __HI(x) & EXP_SIGNIF_BITS;
            if (ix < 0x3e400000) {
                if (((int)x) == 0) {
                    return 1.0;
                }
            }
            z  = x*x;
            r  = z*(C1 + z*(C2 + z*(C3 + z*(C4 + z*(C5 + z*C6)))));
            if (ix < 0x3FD33333) {
                return 1.0 - (0.5*z - (z*r - x*y));
            } else {
                if (ix > 0x3fe90000) {
                    qx = 0.28125;
                } else {
                    qx = __HI_LO(ix - 0x00200000, 0);
                }
                hz = 0.5*z - qx;
                a  = 1.0 - qx;
                return a - (hz - (z*r - x*y));
            }
        }
    };
    struct Tan {
        static double compute(double x) {
            double y[2] = {};
            double z = 0.0;
            int n, ix;
            ix = __HI(x);
            ix &= EXP_SIGNIF_BITS;
            if (ix <= 0x3fe921fb) {
                return __kernel_tan(x, z, 1);
            } else if (ix >= EXP_BITS) {
                return x - x;
            } else {
                n = RemPio2::__ieee754_rem_pio2(x, y);
                return __kernel_tan(y[0], y[1], 1 - ((n & 1) << 1));
            }
        }
        static constexpr double
            pio4  =  0x1.921fb54442d18p-1,
            pio4lo=  0x1.1a62633145c07p-55;
        static constexpr double T[] = {
             0x1.5555555555563p-2,
             0x1.111111110fe7ap-3,
             0x1.ba1ba1bb341fep-5,
             0x1.664f48406d637p-6,
             0x1.226e3e96e8493p-7,
             0x1.d6d22c9560328p-9,
             0x1.7dbc8fee08315p-10,
             0x1.344d8f2f26501p-11,
             0x1.026f71a8d1068p-12,
             0x1.47e88a03792a6p-14,
             0x1.2b80f32f0a7e9p-14,
            -0x1.375cbdb605373p-16,
             0x1.b2a7074bf7ad4p-16,
        };
        static double __kernel_tan(double x, double y, int iy) {
            double z, r, v, w, s;
            int ix, hx;
            hx = __HI(x);
            ix = hx & EXP_SIGNIF_BITS;
            if (ix < 0x3e300000) {
                if ((int)x == 0) {
                    if (((ix | __LO(x)) | (iy + 1)) == 0) {
                        return 1.0 / JMath_abs(x);
                    } else {
                        if (iy == 1) {
                            return x;
                        } else {
                            double a, t;
                            z = w = x + y;
                            z= __LO(z, 0);
                            v = y - (z - x);
                            t = a = -1.0 / w;
                            t = __LO(t, 0);
                            s = 1.0 + t * z;
                            return t + a * (s + t * v);
                        }
                    }
                }
            }
            if (ix >= 0x3FE59428) {
                if ( hx < 0) {
                    x = -x;
                    y = -y;
                }
                z = pio4 - x;
                w = pio4lo - y;
                x = z + w;
                y = 0.0;
            }
            z       =  x*x;
            w       =  z*z;
            r =    T[1] + w*(T[3] + w*(T[5] + w*(T[7] + w*(T[9]  + w*T[11]))));
            v = z*(T[2] + w*(T[4] + w*(T[6] + w*(T[8] + w*(T[10] + w*T[12])))));
            s = z*x;
            r = y + z*(s*(r + v) + y);
            r += T[0]*s;
            w = x + r;
            if (ix >= 0x3FE59428) {
                v = (double)iy;
                return (double)(1-((hx >> 30) & 2))*(v - 2.0*(x - (w*w/(w + v) - r)));
            }
            if (iy == 1) {
                return w;
            } else {
                double a,t;
                z = w;
                z = __LO(z, 0);
                v = r - (z - x);
                t = a  = -1.0/w;
                t = __LO(t, 0);
                s = 1.0 + t*z;
                return t + a*(s + t*v);
            }
        }
    };
    struct RemPio2 {
        static constexpr int two_over_pi[] = {
            0xA2F983, 0x6E4E44, 0x1529FC, 0x2757D1, 0xF534DD, 0xC0DB62,
            0x95993C, 0x439041, 0xFE5163, 0xABDEBB, 0xC561B7, 0x246E3A,
            0x424DD2, 0xE00649, 0x2EEA09, 0xD1921C, 0xFE1DEB, 0x1CB129,
            0xA73EE8, 0x8235F5, 0x2EBB44, 0x84E99C, 0x7026B4, 0x5F7E41,
            0x3991D6, 0x398353, 0x39F49C, 0x845F8B, 0xBDF928, 0x3B1FF8,
            0x97FFDE, 0x05980F, 0xEF2F11, 0x8B5A0A, 0x6D1F6D, 0x367ECF,
            0x27CB09, 0xB74F46, 0x3F669E, 0x5FEA2D, 0x7527BA, 0xC7EBE5,
            0xF17B3D, 0x0739F7, 0x8A5292, 0xEA6BFB, 0x5FB11F, 0x8D5D08,
            0x560330, 0x46FC7B, 0x6BABF0, 0xCFBC20, 0x9AF436, 0x1DA9E3,
            0x91615E, 0xE61B08, 0x659985, 0x5F14A0, 0x68408D, 0xFFD880,
            0x4D7327, 0x310606, 0x1556CA, 0x73A8C9, 0x60E27B, 0xC08C6B,
        };
        static constexpr int npio2_hw[] = {
            0x3FF921FB, 0x400921FB, 0x4012D97C, 0x401921FB, 0x401F6A7A, 0x4022D97C,
            0x4025FDBB, 0x402921FB, 0x402C463A, 0x402F6A7A, 0x4031475C, 0x4032D97C,
            0x40346B9C, 0x4035FDBB, 0x40378FDB, 0x403921FB, 0x403AB41B, 0x403C463A,
            0x403DD85A, 0x403F6A7A, 0x40407E4C, 0x4041475C, 0x4042106C, 0x4042D97C,
            0x4043A28C, 0x40446B9C, 0x404534AC, 0x4045FDBB, 0x4046C6CB, 0x40478FDB,
            0x404858EB, 0x404921FB,
        };
        static constexpr double
            invpio2 =  0x1.45f306dc9c883p-1,
            pio2_1  =  0x1.921fb544p0,
            pio2_1t =  0x1.0b4611a626331p-34,
            pio2_2  =  0x1.0b4611a6p-34,
            pio2_2t =  0x1.3198a2e037073p-69,
            pio2_3  =  0x1.3198a2ep-69,
            pio2_3t =  0x1.b839a252049c1p-104;
        static int __ieee754_rem_pio2(double x, double* y) {
            double z = 0.0, w, t, r, fn;
            double tx[3] = {};
            int e0, i, j, nx, n, ix, hx;
            hx = __HI(x);
            ix = hx & EXP_SIGNIF_BITS;
            if (ix <= 0x3fe921fb) {
                y[0] = x;
                y[1] = 0;
                return 0;
            }
            if (ix < 0x4002d97c) {
                if (hx > 0) {
                    z = x - pio2_1;
                    if (ix != 0x3ff921fb) {
                        y[0] = z - pio2_1t;
                        y[1] = (z - y[0]) - pio2_1t;
                    } else {
                        z -= pio2_2;
                        y[0] = z - pio2_2t;
                        y[1] = (z-y[0])-pio2_2t;
                    }
                    return 1;
                } else {
                    z = x + pio2_1;
                    if (ix != 0x3ff921fb) {
                        y[0] = z + pio2_1t;
                        y[1] = (z - y[0]) + pio2_1t;
                    } else {
                        z += pio2_2;
                        y[0] = z + pio2_2t;
                        y[1] = (z - y[0]) + pio2_2t;
                    }
                    return -1;
                }
            }
            if (ix <= 0x413921fb) {
                t  = JMath_abs(x);
                n  = (int) (t*invpio2 + 0.5);
                fn = (double)n;
                r  = t - fn*pio2_1;
                w  = fn*pio2_1t;
                if (n < 32 && ix != npio2_hw[n - 1]) {
                    y[0] = r - w;
                } else {
                    j = ix >> 20;
                    y[0] = r - w;
                    i = j - (((__HI(y[0])) >> 20) & 0x7ff);
                    if (i > 16) {
                        t  = r;
                        w  = fn*pio2_2;
                        r  = t - w;
                        w  = fn*pio2_2t - ((t - r) - w);
                        y[0] = r - w;
                        i = j - (((__HI(y[0])) >> 20) & 0x7ff);
                        if (i > 49)  {
                            t  = r;
                            w  = fn*pio2_3;
                            r  = t - w;
                            w  = fn*pio2_3t - ((t - r) - w);
                            y[0] = r - w;
                        }
                    }
                }
                y[1] = (r - y[0]) - w;
                if (hx < 0) {
                    y[0] = -y[0];
                    y[1] = -y[1];
                    return -n;
                } else {
                    return n;
                }
            }
            if (ix >= EXP_BITS) {
                y[0] = y[1] = x - x;
                return 0;
            }
            z = __LO(z, __LO(x));
            e0 = (ix >> 20) - 1046;
            z = __HI(z, ix - (e0 << 20));
            for (i=0; i < 2; i++) {
                tx[i] = (double)((int)(z));
                z     = (z - tx[i])*TWO24;
            }
            tx[2] = z;
            nx = 3;
            while (tx[nx - 1] == 0.0) {
                nx--;
            }
            n = KernelRemPio2::__kernel_rem_pio2(tx, y, e0, nx, 2, two_over_pi);
            if (hx < 0) {
                y[0] = -y[0];
                y[1] = -y[1];
                return -n;
            }
            return n;
        }
    };
    struct KernelRemPio2 {
        static constexpr int init_jk[] = {2, 3, 4, 6};
        static constexpr double PIo2[] = {
            0x1.921fb4p0,
            0x1.4442dp-24,
            0x1.846988p-48,
            0x1.8cc516p-72,
            0x1.01b838p-96,
            0x1.a25204p-120,
            0x1.382228p-145,
            0x1.9f31dp-169,
        };
        static constexpr double
            twon24  = 0x1.0p-24;
        static int __kernel_rem_pio2(double* x, double* y, int e0, int nx, int prec, const int* ipio2) {
            int jz, jx, jv, jp, jk, carry, n, i, j, k, m, q0, ih;
            int iq[20] = {};
            double z,fw;
            double f[20] = {};
            double fq[20] = {};
            double q[20] = {};
            jk = init_jk[prec];
            jp = jk;
            jx = nx - 1;
            jv = (e0 - 3)/24;
            if (jv < 0) {
                jv = 0;
            }
            q0 =  e0 - 24*(jv + 1);
            j = jv - jx;
            m = jx + jk;
            for (i = 0; i <= m; i++, j++) {
                f[i] = (j < 0) ? 0.0 : (double) ipio2[j];
            }
            for (i=0; i <= jk; i++) {
                for(j = 0, fw = 0.0; j <= jx; j++) {
                    fw += x[j]*f[jx + i - j];
                }
                q[i] = fw;
            }
            jz = jk;
            while(true) {
                for(i=0, j=jz, z=q[jz]; j > 0; i++, j--) {
                    fw    =  (double)((int)(twon24* z));
                    iq[i] =  (int)(z - TWO24*fw);
                    z     =  q[j - 1] + fw;
                }
                z  = JMath_scalb(z, q0);
                z -= 8.0*JMath_floor(z*0.125);
                n  = (int) z;
                z -= (double)n;
                ih = 0;
                if (q0 > 0) {
                    i  = (iq[jz - 1] >> (24 - q0));
                    n += i;
                    iq[jz - 1] -= i << (24 - q0);
                    ih = iq[jz - 1] >> (23 - q0);
                } else if (q0 == 0) {
                    ih = iq[jz-1]>>23;
                } else if (z >= 0.5) {
                    ih=2;
                }
                if (ih > 0) {
                    n += 1;
                    carry = 0;
                    for (i=0; i < jz; i++) {
                        j = iq[i];
                        if (carry == 0) {
                            if (j != 0) {
                                carry = 1;
                                iq[i] = 0x1000000 - j;
                            }
                        } else {
                            iq[i] = 0xffffff - j;
                        }
                    }
                    if (q0 > 0) {
                        switch(q0) {
                        case 1:
                            iq[jz-1] &= 0x7fffff;
                            break;
                        case 2:
                            iq[jz-1] &= 0x3fffff;
                            break;
                        }
                    }
                    if (ih == 2) {
                        z = 1.0 - z;
                        if (carry != 0) {
                            z -= JMath_scalb(1.0, q0);
                        }
                    }
                }
                if (z == 0.0) {
                    j = 0;
                    for (i = jz - 1; i >= jk; i--) {
                        j |= iq[i];
                    }
                    if (j == 0) {
                        for(k=1; iq[jk - k] == 0; k++);
                        for(i = jz + 1; i <= jz + k; i++) {
                            f[jx + i] = (double) ipio2[jv + i];
                            for (j=0, fw = 0.0; j <= jx; j++) {
                                fw += x[j]*f[jx + i - j];
                            }
                            q[i] = fw;
                        }
                        jz += k;
                        continue;
                    } else {
                        break;
                    }
                } else {
                    break;
                }
            }
            if (z == 0.0) {
                jz -= 1;
                q0 -= 24;
                while (iq[jz] == 0) {
                    jz--;
                    q0-=24;
                }
            } else {
                z = JMath_scalb(z, -q0);
                if (z >= TWO24) {
                    fw = (double)((int)(twon24*z));
                    iq[jz] = (int)(z - TWO24*fw);
                    jz += 1;
                    q0 += 24;
                    iq[jz] = (int) fw;
                } else {
                    iq[jz] = (int) z;
                }
            }
            fw = JMath_scalb(1.0, q0);
            for(i = jz; i>=0; i--) {
                q[i] = fw*(double)iq[i];
                fw *= twon24;
            }
            for(i = jz; i>=0; i--) {
                for (fw = 0.0, k = 0; k <= jp && k <= jz-i; k++) {
                    fw += PIo2[k]*q[i + k];
                }
                fq[jz - i] = fw;
            }
            switch(prec) {
            case 0:
                fw = 0.0;
                for (i = jz; i >=0; i--) {
                    fw += fq[i];
                }
                y[0] = (ih == 0)? fw: -fw;
                break;
            case 1:
            case 2:
                fw = 0.0;
                for (i = jz; i>=0; i--) {
                    fw += fq[i];
                }
                y[0] = (ih == 0) ? fw: -fw;
                fw = fq[0] - fw;
                for (i = 1; i <= jz; i++) {
                    fw += fq[i];
                }
                y[1] = (ih == 0)? fw: -fw;
                break;
            case 3:
                for (i = jz; i > 0; i--) {
                    fw      = fq[i - 1] + fq[i];
                    fq[i]  += fq[i - 1] - fw;
                    fq[i - 1] = fw;
                }
                for (i = jz; i>1; i--) {
                    fw      = fq[i - 1] + fq[i];
                    fq[i]  += fq[i - 1] - fw;
                    fq[i-1] = fw;
                }
                for (fw = 0.0, i = jz; i >= 2; i--) {
                    fw += fq[i];
                }
                if (ih == 0) {
                    y[0] =  fq[0];
                    y[1] =  fq[1];
                    y[2] =  fw;
                } else {
                    y[0] = -fq[0];
                    y[1] = -fq[1];
                    y[2] = -fw;
                }
            }
            return n & 7;
        }
    };
    struct Asin {
        static constexpr double
            pio2_hi = 0x1.921fb54442d18p0,
            pio2_lo = 0x1.1a62633145c07p-54,
            pio4_hi = 0x1.921fb54442d18p-1,
            pS0 =  0x1.5555555555555p-3,
            pS1 = -0x1.4d61203eb6f7dp-2,
            pS2 =  0x1.9c1550e884455p-3,
            pS3 = -0x1.48228b5688f3bp-5,
            pS4 =  0x1.9efe07501b288p-11,
            pS5 =  0x1.23de10dfdf709p-15,
            qS1 = -0x1.33a271c8a2d4bp1,
            qS2 =  0x1.02ae59c598ac8p1,
            qS3 = -0x1.6066c1b8d0159p-1,
            qS4 =  0x1.3b8c5b12e9282p-4;
        static double compute(double x) {
            double t = 0, w, p, q, c, r, s;
            int hx, ix;
            hx = __HI(x);
            ix = hx & EXP_SIGNIF_BITS;
            if (ix >= 0x3ff00000) {
                if(((ix - 0x3ff00000) | __LO(x)) == 0) {
                    return x*pio2_hi + x*pio2_lo;
                }
                return (x - x)/(x - x);
            } else if (ix < 0x3fe00000) {
                if (ix < 0x3e400000) {
                    if (Huge + x > 1.0) {
                        return x;
                    }
                } else {
                    t = x*x;
                }
                p = t*(pS0 + t*(pS1 + t*(pS2 + t*(pS3 + t*(pS4 + t*pS5)))));
                q = 1.0 + t*(qS1 + t*(qS2 + t*(qS3 + t*qS4)));
                w = p/q;
                return x + x*w;
            }
            w = 1.0 - JMath_abs(x);
            t = w*0.5;
            p = t*(pS0 + t*(pS1 + t*(pS2 + t*(pS3 + t*(pS4 + t*pS5)))));
            q = 1.0 + t*(qS1 + t*(qS2 + t*(qS3 + t*qS4)));
            s = JMath_sqrt(t);
            if (ix >= 0x3FEF3333) {
                w = p/q;
                t = pio2_hi - (2.0*(s + s*w) - pio2_lo);
            } else {
                w  = s;
                w  = __LO(w, 0);
                c  = (t - w*w)/(s + w);
                r  = p/q;
                p  = 2.0*s*r - (pio2_lo - 2.0*c);
                q  = pio4_hi - 2.0*w;
                t  = pio4_hi - (p - q);
            }
            return (hx > 0) ? t : -t;
        }
    };
    struct Acos {
        static constexpr double
            pio2_hi =  0x1.921fb54442d18p0,
            pio2_lo =  0x1.1a62633145c07p-54,
            pS0     =  0x1.5555555555555p-3,
            pS1     = -0x1.4d61203eb6f7dp-2,
            pS2     =  0x1.9c1550e884455p-3,
            pS3     = -0x1.48228b5688f3bp-5,
            pS4     =  0x1.9efe07501b288p-11,
            pS5     =  0x1.23de10dfdf709p-15,
            qS1     = -0x1.33a271c8a2d4bp1,
            qS2     =  0x1.02ae59c598ac8p1,
            qS3     = -0x1.6066c1b8d0159p-1,
            qS4     =  0x1.3b8c5b12e9282p-4;
        static double compute(double x) {
            double z, p, q, r, w, s, c, df;
            int hx, ix;
            hx = __HI(x);
            ix = hx & EXP_SIGNIF_BITS;
            if (ix >= 0x3ff00000) {
                if (((ix - 0x3ff00000) | __LO(x)) == 0) {
                    if (hx > 0) {
                        return 0.0;
                    }else {
                        return JMath_PI + 2.0*pio2_lo;
                    }
                }
                return (x - x)/(x - x);
            }
            if (ix < 0x3fe00000) {
                if (ix <= 0x3c600000) {
                    return pio2_hi + pio2_lo;
                }
                z = x*x;
                p = z*(pS0 + z*(pS1 + z*(pS2 + z*(pS3 + z*(pS4 + z*pS5)))));
                q = 1.0 + z*(qS1 + z*(qS2 + z*(qS3 + z*qS4)));
                r = p/q;
                return pio2_hi - (x - (pio2_lo - x*r));
            } else if (hx < 0) {
                z = (1.0 + x)*0.5;
                p = z*(pS0 + z*(pS1 + z*(pS2 + z*(pS3 + z*(pS4 + z*pS5)))));
                q = 1.0 + z*(qS1 + z*(qS2 + z*(qS3 + z*qS4)));
                s = JMath_sqrt(z);
                r = p/q;
                w = r*s - pio2_lo;
                return JMath_PI - 2.0*(s+w);
            } else {
                z = (1.0 - x)*0.5;
                s = JMath_sqrt(z);
                df = s;
                df = __LO(df, 0);
                c  = (z - df*df)/(s + df);
                p = z*(pS0 + z*(pS1 + z*(pS2 + z*(pS3 + z*(pS4 + z*pS5)))));
                q = 1.0 + z*(qS1 + z*(qS2 + z*(qS3 + z*qS4)));
                r = p/q;
                w = r*s + c;
                return 2.0*(df + w);
            }
        }
    };
    struct Atan {
        static constexpr double atanhi[] = {
            0x1.dac670561bb4fp-2,
            0x1.921fb54442d18p-1,
            0x1.f730bd281f69bp-1,
            0x1.921fb54442d18p0,
        };
        static constexpr double atanlo[] = {
            0x1.a2b7f222f65e2p-56,
            0x1.1a62633145c07p-55,
            0x1.007887af0cbbdp-56,
            0x1.1a62633145c07p-54,
        };
        static constexpr double aT[] = {
             0x1.555555555550dp-2,
            -0x1.999999998ebc4p-3,
             0x1.24924920083ffp-3,
            -0x1.c71c6fe231671p-4,
             0x1.745cdc54c206ep-4,
            -0x1.3b0f2af749a6dp-4,
             0x1.10d66a0d03d51p-4,
            -0x1.dde2d52defd9ap-5,
             0x1.97b4b24760debp-5,
            -0x1.2b4442c6a6c2fp-5,
             0x1.0ad3ae322da11p-6,
        };
        static double compute(double x) {
            double w, s1, s2, z;
            int ix, hx, id;
            hx = __HI(x);
            ix = hx & EXP_SIGNIF_BITS;
            if (ix >= 0x44100000) {
                if (ix > EXP_BITS ||
                    (ix == EXP_BITS && (__LO(x) != 0))) {
                    return x+x;
                }
                if (hx > 0) {
                    return atanhi[3] + atanlo[3];
                } else {
                    return -atanhi[3] - atanlo[3];
                }
            } if (ix < 0x3fdc0000) {
                if (ix < 0x3e200000) {
                    if (Huge + x > 1.0) {
                        return x;
                    }
                }
                id = -1;
            } else {
                x = JMath_abs(x);
                if (ix < 0x3ff30000) {
                    if (ix < 0x3fe60000) {
                        id = 0;
                        x = (2.0*x - 1.0)/(2.0 + x);
                    } else {
                        id = 1;
                        x  = (x - 1.0)/(x + 1.0);
                    }
                } else {
                    if (ix < 0x40038000) {
                        id = 2;
                        x  = (x - 1.5)/(1.0 + 1.5*x);
                    } else {
                        id = 3;
                        x  = -1.0/x;
                    }
                }
            }
            z = x*x;
            w = z*z;
            s1 = z*(aT[0] + w*(aT[2] + w*(aT[4] + w*(aT[6] + w*(aT[8] + w*aT[10])))));
            s2 = w*(aT[1] + w*(aT[3] + w*(aT[5] + w*(aT[7] + w*aT[9]))));
            if (id < 0) {
                return x - x*(s1 + s2);
            } else {
                z = atanhi[id] - ((x*(s1+s2) - atanlo[id]) - x);
                return (hx < 0) ? -z: z;
            }
        }
    };
    struct Atan2 {
        static constexpr double
            tiny    = 1.0e-300,
            pi_o_4  = 0x1.921fb54442d18p-1,
            pi_o_2  = 0x1.921fb54442d18p0,
            pi_lo   = 0x1.1a62633145c07p-53;
        static double compute(double y, double x) {
            double z;
            int k, m, hx, hy, ix, iy;
             int lx, ly;
            hx = __HI(x);
            ix = hx & EXP_SIGNIF_BITS;
            lx = __LO(x);
            hy = __HI(y);
            iy = hy & EXP_SIGNIF_BITS;
            ly = __LO(y);
            if (JDouble_isNaN(x) || JDouble_isNaN(y))
                return x + y;
            if (((hx - 0x3ff00000) | lx) == 0)
                return Atan::compute(y);
            m = ((hy >> 31) & 1)|((hx >> 30) & 2);
            if ((iy | ly) == 0) {
                switch(m) {
                case 0:
                case 1: return y;
                case 2: return  JMath_PI + tiny;
                case 3: return -JMath_PI - tiny;
                }
            }
            if ((ix | lx) == 0) {
                return (hy < 0)?  -pi_o_2 - tiny : pi_o_2 + tiny;
            }
            if (ix == EXP_BITS) {
                if (iy == EXP_BITS) {
                    switch(m) {
                    case 0: return  pi_o_4 + tiny;
                    case 1: return -pi_o_4 - tiny;
                    case 2: return  3.0*pi_o_4 + tiny;
                    case 3: return -3.0*pi_o_4 - tiny;
                    }
                } else {
                    switch(m) {
                    case 0: return  0.0;
                    case 1: return -0.0;
                    case 2: return  JMath_PI + tiny;
                    case 3: return -JMath_PI - tiny;
                    }
                }
            }
            if (iy == EXP_BITS) {
                return (hy < 0)? -pi_o_2 - tiny : pi_o_2 + tiny;
            }
            k = (iy - ix) >> 20;
            if (k > 60) {
                z = pi_o_2+0.5*pi_lo;
            } else if (hx < 0 && k < -60) {
                z = 0.0;
            } else {
                z = Atan::compute(JMath_abs(y/x));
            }
            switch (m) {
            case 0:  return  z;
            case 1:  return -z;
            case 2:  return  JMath_PI - (z - pi_lo);
            default: return (z - pi_lo) - JMath_PI;
            }
        }
    };
    struct Sqrt {
        static double compute(double x) { return std::sqrt(x); }
    };
    struct Cbrt {
        static constexpr int B1 = 715094163;
        static constexpr int B2 = 696219795;
        static constexpr double C =  0x1.15f15f15f15f1p-1;
        static constexpr double D = -0x1.691de2532c834p-1;
        static constexpr double E =  0x1.6a0ea0ea0ea0fp0;
        static constexpr double F =  0x1.9b6db6db6db6ep0;
        static constexpr double G =  0x1.6db6db6db6db7p-2;
        static double compute(double x) {
            double  t = 0.0;
            double sign;
            if (x == 0.0 || !JDouble_isFinite(x))
                return x;
            sign = (x < 0.0) ? -1.0:  1.0;
            x = JMath_abs(x);
            if (x < 0x1.0p-1022) {
                t = 0x1.0p54;
                t *= x;
                t = __HI(t, __HI(t)/3 + B2);
            } else {
                int hx = __HI(x);
                t = __HI(t, hx/3 + B1);
            }
            double  r, s, w;
            r = t * t/x;
            s = C + r*t;
            t *= G + F/(s + E + D/s);
            t = __LO(t, 0);
            t = __HI(t, __HI(t) + 0x00000001);
            s = t * t;
            r = x / s;
            w = t + t;
            r = (r - t)/(w + r);
            t = t + t*r;
            return sign * t;
        }
    };
    struct Hypot {
        static constexpr double TWO_MINUS_600 = 0x1.0p-600;
        static constexpr double TWO_PLUS_600  = 0x1.0p+600;
        static double compute(double x, double y) {
            double a = JMath_abs(x);
            double b = JMath_abs(y);
            if (!JDouble_isFinite(a) || !JDouble_isFinite(b)) {
                if (a == Inf || b == Inf)
                    return Inf;
                else
                    return a + b;
            }
            if (b > a) {
                double tmp = a;
                a = b;
                b = tmp;
            }
            int ha = __HI(a);
            int hb = __HI(b);
            if ((ha - hb) > 0x3c00000) {
                return a + b;
            }
            int k = 0;
            if (a > 0x1.00000ffffffffp500) {
                ha -= 0x25800000;
                hb -= 0x25800000;
                a = a * TWO_MINUS_600;
                b = b * TWO_MINUS_600;
                k += 600;
            }
            double t1, t2;
            if (b < 0x1.0p-500) {
                if (b < JDouble_MIN_NORMAL) {
                    if (b == 0.0)
                        return a;
                    t1 = 0x1.0p1022;
                    b *= t1;
                    a *= t1;
                    k -= 1022;
                } else {
                    ha += 0x25800000;
                    hb += 0x25800000;
                    a = a * TWO_PLUS_600;
                    b = b * TWO_PLUS_600;
                    k -= 600;
                }
            }
            double w = a - b;
            if (w > b) {
                t1 = 0;
                t1 = __HI(t1, ha);
                t2 = a - t1;
                w  = JMath_sqrt(t1*t1 - (b*(-b) - t2 * (a + t1)));
            } else {
                double y1, y2;
                a  = a + a;
                y1 = 0;
                y1 = __HI(y1, hb);
                y2 = b - y1;
                t1 = 0;
                t1 = __HI(t1, ha + 0x00100000);
                t2 = a - t1;
                w  = JMath_sqrt(t1*y1 - (w*(-w) - (t1*y2 + t2*b)));
            }
            if (k != 0) {
                return JMath_powerOfTwoD(k) * w;
            } else
                return w;
        }
    };
    struct Pow {
        static double compute(double x, double y) {
            double z;
            double r, s, t, u, v, w;
            int i, j, k, n;
            if (y == 0.0)
                return 1.0;
            if (JDouble_isNaN(x) || JDouble_isNaN(y))
                return x + y;
            double y_abs = JMath_abs(y);
            double x_abs   = JMath_abs(x);
            if (y == 2.0) {
                return x * x;
            } else if (y == 0.5) {
                if (x >= -JDouble_MAX_VALUE)
                    return JMath_sqrt(x + 0.0);
            } else if (y_abs == 1.0) {
                return (y == 1.0) ? x : 1.0 / x;
            } else if (y_abs == Inf) {
                if (x_abs == 1.0)
                    return  y - y;
                else if (x_abs > 1.0)
                    return (y >= 0) ? y : 0.0;
                else
                    return (y < 0) ? -y : 0.0;
            }
            int hx = __HI(x);
            int ix = hx & EXP_SIGNIF_BITS;
            int y_is_int  = 0;
            if (hx < 0) {
                if (y_abs >= 0x1.0p53)
                    y_is_int = 2;
                else if (y_abs >= 1.0) {
                    i64 y_abs_as_long = (i64) y_abs;
                    if ( ((double) y_abs_as_long) == y_abs) {
                        y_is_int = 2 -  (int)(y_abs_as_long & 0x1LL);
                    }
                }
            }
            if (x_abs == 0.0 ||
                x_abs == Inf ||
                x_abs == 1.0) {
                z = x_abs;
                if (y < 0.0)
                    z = 1.0/z;
                if (hx < 0) {
                    if (((ix - 0x3ff00000) | y_is_int) == 0) {
                        z = (z-z)/(z-z);
                    } else if (y_is_int == 1)
                        z = -1.0 * z;
                }
                return z;
            }
            n = (hx >> 31) + 1;
            if ((n | y_is_int) == 0)
                return (x - x)/(x - x);
            s = 1.0;
            if ( (n | (y_is_int - 1)) == 0)
                s = -1.0;
            double p_h, p_l, t1, t2;
            if (y_abs > 0x1.00000ffffffffp31) {
                double INV_LN2   =  0x1.71547652b82fep0;
                double INV_LN2_H =  0x1.71547p+0;
                double INV_LN2_L =  0x1.94ae0bf85ddf4p-22;
                if (x_abs < 0x1.fffff00000000p-1)
                    return (y < 0.0) ? s * Inf : s * 0.0;
                if (x_abs > 0x1.00000ffffffffp0)
                    return (y > 0.0) ? s * Inf : s * 0.0;
                t = x_abs - 1.0;
                w = (t * t) * (0.5 - t * (0.3333333333333333333333 - t * 0.25));
                u = INV_LN2_H * t;
                v =  t * INV_LN2_L - w * INV_LN2;
                t1 = u + v;
                t1 =__LO(t1, 0);
                t2 = v - (t1 - u);
            } else {
                double CP      =  0x1.ec709dc3a03fdp-1;
                double CP_H    =  0x1.ec709ep-1;
                double CP_L    = -0x1.e2fe0145b01f5p-28;
                double z_h, z_l, ss, s2, s_h, s_l, t_h, t_l;
                n = 0;
                if (ix < 0x00100000) {
                    x_abs *= 0x1.0p53;
                    n -= 53;
                    ix = __HI(x_abs);
                }
                n  += ((ix) >> 20) - 0x3ff;
                j  = ix & 0x000fffff;
                ix = j | 0x3ff00000;
                if (j <= 0x3988E)
                    k = 0;
                else if (j < 0xBB67A)
                    k = 1;
                else {
                    k = 0;
                    n += 1;
                    ix -= 0x00100000;
                }
                x_abs = __HI(x_abs, ix);
                double DP_H    = 0x1.2b8034p-1;
                double DP_L    = 0x1.cfdeb43cfd006p-27;
                double L1      =  0x1.3333333333303p-1;
                double L2      =  0x1.b6db6db6fabffp-2;
                double L3      =  0x1.55555518f264dp-2;
                double L4      =  0x1.17460a91d4101p-2;
                double L5      =  0x1.d864a93c9db65p-3;
                double L6      =  0x1.a7e284a454eefp-3;
                double BP_k = 1.0 + 0.5*k;
                u = x_abs - BP_k;
                v = 1.0 / (x_abs + BP_k);
                ss = u * v;
                s_h = ss;
                s_h = __LO(s_h, 0);
                t_h = 0.0;
                t_h = __HI(t_h, ((ix >> 1) | 0x20000000) + 0x00080000 + (k << 18) );
                t_l = x_abs - (t_h - BP_k);
                s_l = v * ((u - s_h * t_h) - s_h * t_l);
                s2 = ss * ss;
                r = s2 * s2* (L1 + s2 * (L2 + s2 * (L3 + s2 * (L4 + s2 * (L5 + s2 * L6)))));
                r += s_l * (s_h + ss);
                s2  = s_h * s_h;
                t_h = 3.0 + s2 + r;
                t_h = __LO(t_h, 0);
                t_l = r - ((t_h - 3.0) - s2);
                u = s_h * t_h;
                v = s_l * t_h + t_l * ss;
                p_h = u + v;
                p_h = __LO(p_h, 0);
                p_l = v - (p_h - u);
                z_h = CP_H * p_h;
                z_l = CP_L * p_h + p_l * CP + DP_L*k;
                t = (double)n;
                t1 = (((z_h + z_l) + DP_H*k) + t);
                t1 = __LO(t1, 0);
                t2 = z_l - (((t1 - t) - DP_H*k) - z_h);
            }
            double y1  = y;
            y1 = __LO(y1, 0);
            p_l = (y - y1) * t1 + y * t2;
            p_h = y1 * t1;
            z = p_l + p_h;
            j = __HI(z);
            i = __LO(z);
            if (j >= 0x40900000) {
                if (((j - 0x40900000) | i)!=0)
                    return s * Inf;
                else {
                    double OVT     =  8.0085662595372944372e-0017;
                    if (p_l + OVT > z - p_h)
                        return s * Inf;
                }
            } else if ((j & EXP_SIGNIF_BITS) >= 0x4090cc00 ) {
                if (((j - 0xc090cc00) | i)!=0)
                    return s * 0.0;
                else {
                    if (p_l <= z - p_h)
                        return s * 0.0;
                }
            }
            double P1      =  0x1.555555555553ep-3;
            double P2      = -0x1.6c16c16bebd93p-9;
            double P3      =  0x1.1566aaf25de2cp-14;
            double P4      = -0x1.bbd41c5d26bf1p-20;
            double P5      =  0x1.6376972bea4d0p-25;
            double LG2     =  0x1.62e42fefa39efp-1;
            double LG2_H   =  0x1.62e43p-1;
            double LG2_L   = -0x1.05c610ca86c39p-29;
            i = j & EXP_SIGNIF_BITS;
            k = (i >> 20) - 0x3ff;
            n = 0;
            if (i > 0x3fe00000) {
                n = j + (0x00100000 >> (k + 1));
                k = ((n & EXP_SIGNIF_BITS) >> 20) - 0x3ff;
                t = 0.0;
                t = __HI(t, (n & ~(0x000fffff >> k)) );
                n = ((n & 0x000fffff) | 0x00100000) >> (20 - k);
                if (j < 0)
                    n = -n;
                p_h -= t;
            }
            t = p_l + p_h;
            t = __LO(t, 0);
            u = t * LG2_H;
            v = (p_l - (t - p_h)) * LG2 + t * LG2_L;
            z = u + v;
            w = v - (z - u);
            t  = z * z;
            t1  = z - t * (P1 + t * (P2 + t * (P3 + t * (P4 + t * P5))));
            r  = (z * t1)/(t1 - 2.0) - (w + z * w);
            z  = 1.0 - (r - z);
            j  = __HI(z);
            j += (n << 20);
            if ((j >> 20) <= 0)
                z = JMath_scalb(z, n);
            else {
                int z_hi = __HI(z);
                z_hi += (n << 20);
                z = __HI(z, z_hi);
            }
            return s * z;
        }
    };
    struct Exp {
        static constexpr double huge    = 1.0e+300;
        static constexpr double twom1000=     0x1.0p-1000;
        static constexpr double o_threshold=  0x1.62e42fefa39efp9;
        static constexpr double u_threshold= -0x1.74910d52d3051p9;
        static constexpr double ln2HI   =     0x1.62e42feep-1;
        static constexpr double ln2LO[] ={  0x1.a39ef35793c76p-33,
                                                 -0x1.a39ef35793c76p-33};
        static constexpr double invln2 =      0x1.71547652b82fep0;
        static constexpr double P1   =  0x1.555555555553ep-3;
        static constexpr double P2   = -0x1.6c16c16bebd93p-9;
        static constexpr double P3   =  0x1.1566aaf25de2cp-14;
        static constexpr double P4   = -0x1.bbd41c5d26bf1p-20;
        static constexpr double P5   =  0x1.6376972bea4d0p-25;
        static double compute(double x) {
            double y;
            double hi = 0.0;
            double lo = 0.0;
            double c;
            double t;
            int k = 0;
            int xsb;
             int hx;
            hx  = __HI(x);
            xsb = (hx >> 31) & 1;
            hx &= EXP_SIGNIF_BITS;
            if (hx >= 0x40862E42) {
                if (hx >= 0x7ff00000) {
                    if (((hx & 0xfffff) | __LO(x)) != 0)
                        return x + x;
                    else
                        return (xsb == 0) ? x : 0.0;
                }
                if (x > o_threshold)
                    return huge * huge;
                if (x < u_threshold)
                    return twom1000 * twom1000;
            }
            if (hx > 0x3fd62e42) {
                if(hx < 0x3FF0A2B2) {
                    hi = x - ln2HI*(1 - 2*xsb);
                    lo=ln2LO[xsb];
                    k = 1 - xsb - xsb;
                } else {
                    k  = (int)(invln2 * x + 0.5 * (1 - 2*xsb)   );
                    t  = k;
                    hi = x - t*ln2HI;
                    lo = t*ln2LO[0];
                }
                x  = hi - lo;
            } else if (hx < 0x3e300000)  {
                if (huge + x > 1.0)
                    return 1.0 + x;
            } else {
                k = 0;
            }
            t  = x * x;
            c  = x - t*(P1 + t*(P2 + t*(P3 + t*(P4 + t*P5))));
            if (k == 0)
                return 1.0 - ((x*c)/(c - 2.0) - x);
            else
                y = 1.0 - ((lo - (x*c)/(2.0 - c)) - hi);
            if(k >= -1021) {
                y = __HI(y, __HI(y) + (k << 20));
                return y;
            } else {
                y = __HI(y, __HI(y) + ((k + 1000) << 20));
                return y * twom1000;
            }
        }
    };
    struct Log {
        static constexpr double
            ln2_hi = 0x1.62e42feep-1,
            ln2_lo = 0x1.a39ef35793c76p-33,
            Lg1    = 0x1.5555555555593p-1,
            Lg2    = 0x1.999999997fa04p-2,
            Lg3    = 0x1.2492494229359p-2,
            Lg4    = 0x1.c71c51d8e78afp-3,
            Lg5    = 0x1.7466496cb03dep-3,
            Lg6    = 0x1.39a09d078c69fp-3,
            Lg7    = 0x1.2f112df3e5244p-3;
        static double compute(double x) {
            double hfsq, f, s, z, R, w, t1, t2, dk;
            int k, hx, i, j;
             int lx;
            hx = __HI(x);
            lx = __LO(x);
            k=0;
            if (hx < 0x00100000) {
                if (((hx & EXP_SIGNIF_BITS) | lx) == 0) {
                    return -TWO54/ Zero;
                }
                if (hx < 0) {
                    return (x - x)/ Zero;
                }
                k -= 54;
                x *= TWO54;
                hx = __HI(x);
            }
            if (hx >= EXP_BITS) {
                return x + x;
            }
            k += (hx >> 20) - 1023;
            hx &= 0x000fffff;
            i = (hx + 0x95f64) & 0x100000;
            x =__HI(x, hx | (i ^ 0x3ff00000));
            k += (i >> 20);
            f = x - 1.0;
            if ((0x000fffff & (2 + hx)) < 3) {
                if (f == 0.0) {
                    if (k == 0) {
                        return 0.0;
                    } else {
                        dk = (double)k;
                        return dk*ln2_hi + dk*ln2_lo;
                    }
                }
                R = f*f*(0.5 - 0.33333333333333333*f);
                if (k == 0) {
                    return f - R;
                } else {
                    dk = (double)k;
                    return dk*ln2_hi - ((R - dk*ln2_lo) - f);
                }
            }
            s = f/(2.0 + f);
            dk = (double)k;
            z = s*s;
            i = hx - 0x6147a;
            w = z*z;
            j = 0x6b851 - hx;
            t1= w*(Lg2 + w*(Lg4 + w*Lg6));
            t2= z*(Lg1 + w*(Lg3 + w*(Lg5 + w*Lg7)));
            i |= j;
            R = t2 + t1;
            if (i > 0) {
                hfsq = 0.5*f*f;
                if (k == 0) {
                    return f-(hfsq - s*(hfsq + R));
                } else {
                    return dk*ln2_hi - ((hfsq - (s*(hfsq + R) + dk*ln2_lo)) - f);
                }
            } else {
                if (k == 0) {
                    return f - s*(f - R);
                } else {
                    return dk*ln2_hi - ((s*(f - R) - dk*ln2_lo) - f);
                }
            }
        }
    };
    struct Log10 {
        static constexpr double ivln10    = 0x1.bcb7b1526e50ep-2;
        static constexpr double log10_2hi = 0x1.34413509f6p-2;
        static constexpr double log10_2lo = 0x1.9fef311f12b36p-42;
        static double compute(double x) {
            double y, z;
            int i, k;
            int hx = __HI(x);
            int lx = __LO(x);
            k=0;
            if (hx < 0x00100000) {
                if (((hx & EXP_SIGNIF_BITS) | lx) == 0) {
                    return -TWO54/ Zero;
                }
                if (hx < 0) {
                    return (x - x)/ Zero;
                }
                k -= 54;
                x *= TWO54;
                hx = __HI(x);
            }
            if (hx >= EXP_BITS) {
                return x + x;
            }
            k += (hx >> 20) - 1023;
            i  = (int)((unsigned)(k  & SIGN_BIT) >> 31);
            hx = (hx & 0x000fffff) | ((0x3ff - i) << 20);
            y  = (double)(k + i);
            x = __HI(x, hx);
            z  = y * log10_2lo + ivln10 * Log::compute(x);
            return  z + y * log10_2hi;
        }
    };
    struct Log1p {
        static constexpr double ln2_hi = 0x1.62e42feep-1;
        static constexpr double ln2_lo = 0x1.a39ef35793c76p-33;
        static constexpr double Lp1    = 0x1.5555555555593p-1;
        static constexpr double Lp2    = 0x1.999999997fa04p-2;
        static constexpr double Lp3    = 0x1.2492494229359p-2;
        static constexpr double Lp4    = 0x1.c71c51d8e78afp-3;
        static constexpr double Lp5    = 0x1.7466496cb03dep-3;
        static constexpr double Lp6    = 0x1.39a09d078c69fp-3;
        static constexpr double Lp7    = 0x1.2f112df3e5244p-3;
        static double compute(double x) {
            double hfsq, f=0, c=0, s, z, R, u;
            int k, hx, hu=0, ax;
            hx = __HI(x);
            ax = hx & EXP_SIGNIF_BITS;
            k = 1;
            if (hx < 0x3FDA827A) {
                if (ax >= 0x3ff00000) {
                    if (x == -1.0)
                        return -Inf;
                    else
                        return JDouble_NaN;
                }
                if (ax < 0x3e200000) {
                    if (TWO54 + x > 0.0
                       && ax < 0x3c900000)
                        return x;
                    else
                        return x - x*x*0.5;
                }
                if (hx > 0 || hx <= 0xbfd2bec3) {
                    k=0;
                    f=x;
                    hu=1;
                }
            }
            if (hx >= EXP_BITS) {
                return x + x;
            }
            if (k != 0) {
                if (hx < 0x43400000) {
                    u  = 1.0 + x;
                    hu = __HI(u);
                    k  = (hu >> 20) - 1023;
                    c  = (k > 0)? 1.0 - (u-x) : x-(u-1.0);
                    c /= u;
                } else {
                    u  = x;
                    hu = __HI(u);
                    k  = (hu >> 20) - 1023;
                    c  = 0;
                }
                hu &= 0x000fffff;
                if (hu < 0x6a09e) {
                    u = __HI(u, hu | 0x3ff00000);
                } else {
                    k += 1;
                    u = __HI(u, hu | 0x3fe00000);
                    hu = (0x00100000 - hu) >> 2;
                }
                f = u - 1.0;
            }
            hfsq = 0.5*f*f;
            if (hu == 0) {
                if (f == 0.0) {
                    if (k == 0) {
                        return 0.0;
                    } else {
                        c += k * ln2_lo;
                        return k * ln2_hi + c;
                    }
                }
                R = hfsq * (1.0 - 0.66666666666666666*f);
                if (k == 0) {
                    return f - R;
                } else {
                    return k * ln2_hi - ((R-(k * ln2_lo+c)) - f);
                }
            }
            s = f/(2.0 + f);
            z = s * s;
            R = z * (Lp1 + z * (Lp2 + z * (Lp3 + z * (Lp4 + z * (Lp5 + z * (Lp6 + z*Lp7))))));
            if (k == 0) {
                return f - (hfsq - s*(hfsq + R));
            } else {
                return k * ln2_hi - ((hfsq - (s*(hfsq + R) + (k * ln2_lo+c))) - f);
            }
        }
    };
    struct Expm1 {
        static constexpr double huge        =  1.0e+300;
        static constexpr double tiny        =  1.0e-300;
        static constexpr double o_threshold =  0x1.62e42fefa39efp9;
        static constexpr double ln2_hi      =  0x1.62e42feep-1;
        static constexpr double ln2_lo      =  0x1.a39ef35793c76p-33;
        static constexpr double invln2      =  0x1.71547652b82fep0;
        static constexpr double Q1          = -0x1.11111111110f4p-5;
        static constexpr double Q2          =  0x1.a01a019fe5585p-10;
        static constexpr double Q3          = -0x1.4ce199eaadbb7p-14;
        static constexpr double Q4          =  0x1.0cfca86e65239p-18;
        static constexpr double Q5          = -0x1.afdb76e09c32dp-23;
        static double compute(double x) {
            double y, hi, lo, c=0, t, e, hxs, hfx, r1;
            int k, xsb;
             int hx;
            hx  = __HI(x);
            xsb = hx & SIGN_BIT;
            hx &= EXP_SIGNIF_BITS;
            if (hx >= 0x4043687A) {
                if (hx >= 0x40862E42) {
                    if (hx >= 0x7ff00000) {
                        if (((hx & 0xfffff) | __LO(x)) != 0) {
                            return x + x;
                        } else {
                            return (xsb == 0)? x : -1.0;
                        }
                    }
                    if (x > o_threshold) {
                        return huge*huge;
                    }
                }
                if (xsb != 0) {
                    if (x + tiny < 0.0) {
                        return tiny - 1.0;
                    }
                }
            }
            if (hx > 0x3fd62e42) {
                if (hx < 0x3FF0A2B2) {
                    if (xsb == 0) {
                        hi = x - ln2_hi;
                        lo = ln2_lo;
                        k =  1;
                    } else {
                        hi = x + ln2_hi;
                        lo = -ln2_lo;
                        k = -1;
                    }
                } else {
                    k  = (int)(invln2*x + ((xsb == 0) ? 0.5 : -0.5));
                    t  = k;
                    hi = x - t*ln2_hi;
                    lo = t*ln2_lo;
                }
                x  = hi - lo;
                c  = (hi - x) - lo;
            } else if (hx < 0x3c900000) {
                t = huge + x;
                return x - (t - (huge + x));
            } else {
                k = 0;
            }
            hfx = 0.5*x;
            hxs = x*hfx;
            r1 = 1.0 + hxs*(Q1 + hxs*(Q2 + hxs*(Q3 + hxs*(Q4 + hxs*Q5))));
            t  = 3.0 - r1*hfx;
            e  = hxs *((r1 - t)/(6.0 - x*t));
            if (k == 0) {
                return x - (x*e - hxs);
            } else {
                e  = (x*(e - c) - c);
                e -= hxs;
                if (k == -1) {
                    return 0.5*(x - e) - 0.5;
                }
                if (k == 1) {
                    if (x < -0.25) {
                        return -2.0*(e - (x + 0.5));
                    } else {
                        return 1.0 + 2.0*(x - e);
                    }
                }
                if (k <= -2 || k > 56) {
                    y = 1.0 - (e - x);
                    y = __HI(y, __HI(y) + (k << 20));
                    return y - 1.0;
                }
                t = 1.0;
                if (k < 20) {
                    t = __HI(t, 0x3ff00000 - (0x200000 >> k));
                    y = t - ( e - x);
                    y = __HI(y, __HI(y) + (k << 20));
                } else {
                    t = __HI(t, ((0x3ff - k) << 20));
                    y = x - (e + t);
                    y += 1.0;
                    y = __HI(y, __HI(y) + (k << 20));
                }
            }
            return y;
        }
    };
    struct Sinh {
        static constexpr double shuge = 1.0e307;
        static double compute(double x) {
            double t, w, h;
            int ix, jx;
             int lx;
            jx = __HI(x);
            ix = jx & EXP_SIGNIF_BITS;
            if (ix >= EXP_BITS) {
                return x + x;
            }
            h = 0.5;
            if (jx < 0) {
                h = -h;
            }
            if (ix < 0x40360000) {
                if (ix < 0x3e300000)
                    if (shuge + x > 1.0) {
                        return x;
                    }
                t = Expm1::compute(JMath_abs(x));
                if (ix < 0x3ff00000) {
                    return h*(2.0 * t - t*t/(t + 1.0));
                }
                return h*(t + t/(t + 1.0));
            }
            if (ix < 0x40862E42) {
                return h*Exp::compute(JMath_abs(x));
            }
            lx = __LO(x);
            if (ix < 0x408633CE ||
                ((ix == 0x408633ce) &&
                 (JLong_compareUnsigned(lx, 0x8fb9f87d) <= 0 ))) {
                w = Exp::compute(0.5 * JMath_abs(x));
                t = h * w;
                return t * w;
            }
            return x * shuge;
        }
    };
    struct Cosh {
        static constexpr double huge = 1.0e300;
        static double compute(double x) {
            double t, w;
            int ix;
             int lx;
            ix = __HI(x);
            ix &= EXP_SIGNIF_BITS;
            if (ix >= EXP_BITS) {
                return x*x;
            }
            if (ix < 0x3fd62e43) {
                t = Expm1::compute(JMath_abs(x));
                w = 1.0 + t;
                if (ix < 0x3c800000) {
                    return w;
                }
                return 1.0 + (t * t)/(w + w);
            }
            if (ix < 0x40360000) {
                t = Exp::compute(JMath_abs(x));
                return 0.5*t + 0.5/t;
            }
            if (ix < 0x40862E42) {
                return 0.5*Exp::compute(JMath_abs(x));
            }
            lx = __LO(x);
            if (ix<0x408633CE ||
                ((ix == 0x408633ce) &&
                 (JInteger_compareUnsigned(lx, 0x8fb9f87d) <= 0))) {
                w = Exp::compute(0.5*JMath_abs(x));
                t = 0.5*w;
                return t*w;
            }
            return huge*huge;
        }
    };
    struct Tanh {
        static constexpr double tiny = 1.0e-300;
        static double compute(double x) {
            double t, z;
            int jx, ix;
            jx = __HI(x);
            ix = jx & EXP_SIGNIF_BITS;
            if (ix >= EXP_BITS) {
                if (jx >= 0) {
                    return 1.0/x + 1.0;
                } else {
                    return 1.0/x - 1.0;
                }
            }
            if (ix < 0x40360000) {
                if (ix<0x3c800000)
                    return x*(1.0 + x);
                if (ix>=0x3ff00000) {
                    t = Expm1::compute(2.0*JMath_abs(x));
                    z = 1.0 - 2.0/(t + 2.0);
                } else {
                    t = Expm1::compute(-2.0*JMath_abs(x));
                    z= -t/(t + 2.0);
                }
            } else {
                z = 1.0 - tiny;
            }
            return (jx >= 0)? z: -z;
        }
    };
    struct IEEEremainder {
        static double compute(double x, double p) {
            int hx, hp;
             int sx, lx, lp;
            double p_half;
            hx = __HI(x);
            lx = __LO(x);
            hp = __HI(p);
            lp = __LO(p);
            sx = hx & SIGN_BIT;
            hp &= EXP_SIGNIF_BITS;
            hx &= EXP_SIGNIF_BITS;
            if ((hp | lp) == 0) {
                return (x*p)/(x*p);
            }
            if ((hx >= EXP_BITS) ||
                ((hp >= EXP_BITS) &&
                 (((hp - EXP_BITS) | lp) != 0)))
                return (x*p)/(x*p);
            if (hp <= 0x7fdfffff) {
                x = __ieee754_fmod(x, p + p);
            }
            if (((hx - hp) | (lx - lp)) == 0) {
                return 0.0*x;
            }
            x  = JMath_abs(x);
            p  = JMath_abs(p);
            if (hp < 0x00200000) {
                if (x + x > p) {
                    x -= p;
                    if (x + x >= p) {
                        x -= p;
                    }
                }
            } else {
                p_half = 0.5*p;
                if (x > p_half) {
                    x -= p;
                    if (x >= p_half) {
                        x -= p;
                    }
                }
            }
            return __HI(x, __HI(x)^sx);
        }
        static double __ieee754_fmod(double x, double y) {
            int n, hx, hy, hz, ix, iy, sx;
             int lx, ly, lz;
            hx = __HI(x);
            lx = __LO(x);
            hy = __HI(y);
            ly = __LO(y);
            sx = hx & SIGN_BIT;
            hx ^= sx;
            hy &= EXP_SIGNIF_BITS;
            if ((hy | ly) == 0 || (hx >= EXP_BITS)||
               ((hy | ((int)((unsigned)(ly | -ly) >> 31))) > EXP_BITS))
                return (x*y)/(x*y);
            if (hx <= hy) {
                if ((hx < hy) || (JInteger_compareUnsigned(lx, ly) < 0)) {
                    return x;
                }
                if (lx == ly) {
                    return signedZero(sx);
                }
            }
            ix = ilogb(hx, lx);
            iy = ilogb(hy, ly);
            if (ix >= -1022)
                hx = 0x00100000 | (0x000fffff & hx);
            else {
                n = -1022 - ix;
                if (n <= 31) {
                    hx = (hx << n) | ((int)((unsigned)lx >> (32 - n)));
                    lx <<= n;
                } else {
                    hx = lx << (n - 32);
                    lx = 0;
                }
            }
            if (iy >= -1022)
                hy = 0x00100000 | (0x000fffff & hy);
            else {
                n = -1022 - iy;
                if (n <= 31) {
                    hy = (hy << n)|((int)((unsigned)ly >> (32 - n)));
                    ly <<= n;
                } else {
                    hy = ly << (n - 32);
                    ly = 0;
                }
            }
            n = ix - iy;
            while (n-- != 0) {
                hz = hx - hy;
                lz = lx - ly;
                if (JInteger_compareUnsigned(lx, ly) < 0) {
                    hz -= 1;
                }
                if (hz < 0){
                    hx = hx + hx +((int)((unsigned)lx >> 31));
                    lx = lx + lx;
                } else {
                    if ((hz | lz) == 0) {
                        return signedZero(sx);
                    }
                    hx = hz + hz + ((int)((unsigned)lz >> 31));
                    lx = lz + lz;
                }
            }
            hz = hx - hy;
            lz = lx - ly;
            if (JInteger_compareUnsigned(lx, ly) < 0) {
                hz -= 1;
            }
            if (hz >= 0) {
                hx = hz;
                lx = lz;
            }
            if ((hx | lx) == 0) {
                return signedZero(sx);
            }
            while (hx < 0x00100000) {
                hx = hx + hx + ((int)((unsigned)lx >> 31));
                lx = lx + lx;
                iy -= 1;
            }
            if (iy >= -1022) {
                hx = ((hx - 0x00100000) | ((iy + 1023) << 20));
                x = __HI_LO(hx | sx, lx);
            } else {
                n = -1022 - iy;
                if (n <= 20) {
                    lx = ((int)((unsigned)lx >> n))|(hx << (32 - n));
                    hx >>= n;
                } else if (n <= 31) {
                    lx = (hx << (32 - n))|((int)((unsigned)lx >> n));
                    hx = sx;
                } else {
                    lx = hx >>(n - 32);
                    hx = sx;
                }
                x = __HI_LO(hx | sx, lx);
                x *= 1.0;
            }
            return x;
        }
        static double signedZero(int sign) {
            return +0.0 * ( (double)sign);
        }
        static int ilogb(int hz, int lz) {
            int iz, i;
            if (hz < 0x00100000) {
                if (hz == 0) {
                    for (iz = -1043, i = lz; i > 0; i <<= 1) {
                        iz -= 1;
                    }
                } else {
                    for (iz = -1022, i = (hz << 11); i > 0; i <<= 1) {
                        iz -= 1;
                    }
                }
            } else {
                iz = (hz >> 20) - 1023;
            }
            return iz;
        }
    };
    struct Asinh {
        static constexpr double ln2 = 6.93147180559945286227e-01;
        static constexpr double huge = 1.0e300;
        static double compute(double x) {
            double t, w;
            int hx, ix;
            hx = __HI(x);
            ix = hx & 0x7fffffff;
            if (ix >= 0x7ff00000) {
                return x + x;
            }
            if (ix < 0x3e300000) {
                if (huge + x > 1.0) {
                    return x;
                }
            }
            if (ix > 0x41b00000) {
                w = Log::compute(JMath_abs(x)) + ln2;
            } else if (ix > 0x40000000) {
                t = JMath_abs(x);
                w = Log::compute(2.0 * t + 1.0 / (Sqrt::compute(x * x + 1.0) + t));
            } else {
                t = x * x;
                w = Log1p::compute(JMath_abs(x) + t / (1.0 + Sqrt::compute(1.0 + t)));
            }
            return hx > 0 ? w : -w;
        }
    };
    struct Acosh {
        static constexpr double ln2 = 6.93147180559945286227e-01;
        static double compute(double x) {
            double t;
            int hx;
            hx = __HI(x);
            if (hx < 0x3ff00000) {
                return (x - x) / (x - x);
            } else if (hx >= 0x41b00000) {
                if (hx >= 0x7ff00000) {
                    return x + x;
                } else {
                    return Log::compute(x) + ln2;
                }
            } else if (((hx - 0x3ff00000) | __LO(x)) == 0) {
                return 0.0;
            } else if (hx > 0x40000000) {
                t = x * x;
                return Log::compute(2.0 * x - 1.0 / (x + Sqrt::compute(t - 1.0)));
            } else {
                t = x - 1.0;
                return Log1p::compute(t + Sqrt::compute(2.0 * t + t * t));
            }
        }
    };
    struct Atanh {
        static double compute(double x) {
            double t;
            int hx,ix;
            int lx;
            hx = __HI(x);
            lx = __LO(x);
            ix = hx & 0x7fffffff;
            if ((ix | ((int)((unsigned)(lx | (-lx)) >> 31))) > 0x3ff00000) {
                return (x - x) / (x - x);
            }
            if (ix == 0x3ff00000) {
                return x / Zero;
            }
            if (ix < 0x3e300000 && (Huge + x) > 0.0) {
                return x;
            }
            x = __HI(x, ix);
            if (ix < 0x3fe00000) {
                t = x + x;
                t = 0.5 * Log1p::compute(t + t * x / (1.0 - x));
            } else {
                t = 0.5 * Log1p::compute((x + x) / (1.0 - x));
            }
            return hx >= 0 ? t : -t;
        }
    };

};

} // namespace

double Sin(double x) { return Impl::Sin::compute(x); }
double Cos(double x) { return Impl::Cos::compute(x); }
double Tan(double x) { return Impl::Tan::compute(x); }
double Asin(double x) { return Impl::Asin::compute(x); }
double Acos(double x) { return Impl::Acos::compute(x); }
double Atan(double x) { return Impl::Atan::compute(x); }
double Atan2(double y, double x) { return Impl::Atan2::compute(y, x); }
double Exp(double x) { return Impl::Exp::compute(x); }
double Log(double x) { return Impl::Log::compute(x); }
double Log10(double x) { return Impl::Log10::compute(x); }
double Log1p(double x) { return Impl::Log1p::compute(x); }
double Expm1(double x) { return Impl::Expm1::compute(x); }
double Cbrt(double x) { return Impl::Cbrt::compute(x); }
double Pow(double x, double y) { return Impl::Pow::compute(x, y); }
double Hypot(double x, double y) { return Impl::Hypot::compute(x, y); }
double Sinh(double x) { return Impl::Sinh::compute(x); }
double Cosh(double x) { return Impl::Cosh::compute(x); }
double Tanh(double x) { return Impl::Tanh::compute(x); }
double Asinh(double x) { return Impl::Asinh::compute(x); }
double Acosh(double x) { return Impl::Acosh::compute(x); }
double Atanh(double x) { return Impl::Atanh::compute(x); }
double IeeeRemainder(double x, double p) { return Impl::IEEEremainder::compute(x, p); }

} // namespace Rift::Lib::FdLibm

#include "Rift/R6/SelfTest.h"

#include "Rift/R6/CodeGen.h"
#include "Rift/R6/CodeHeap.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>

namespace Rift::R6 {

using namespace MIR;

namespace {

u64 Six(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f; }
u64 Clobber(u64 x) { return x ^ 0x5a5a; }

struct Case {
    const char* name;
    std::function<void(Function&)> build;
    std::vector<std::pair<std::vector<u64>, u64>> runs; // args -> expected
};

u64 D(double d) { return std::bit_cast<u64>(d); }
u64 Fl(float f) { return std::bit_cast<u32>(f); }

// Shorthands over a function under construction.
struct B {
    Function& f;
    BlockId b;
    ValueId args = None;
    ValueId Arg(u32 i, Ty t = Ty::I64) {
        auto& in = f;
        ValueId v = in.Emit(b, Op::Load, t, {args}, i64(i) * 8);
        in.I(v).mem = t == Ty::I32 ? MIR::Mem::I32 : t == Ty::F64 ? MIR::Mem::F64 : t == Ty::F32 ? MIR::Mem::F32 : MIR::Mem::U64;
        return v;
    }
    ValueId C(i64 v, Ty t = Ty::I64) { return f.Emit(b, Op::Const, t, {}, v); }
    ValueId Op2(Op op, Ty t, ValueId x, ValueId y) { return f.Emit(b, op, t, {x, y}); }
    ValueId Op1(Op op, Ty t, ValueId x) { return f.Emit(b, op, t, {x}); }
    ValueId Cmp(Cond c, ValueId x, ValueId y, bool fl = false) {
        ValueId v = f.Emit(b, fl ? Op::FCmp : Op::Cmp, Ty::I32, {x, y});
        f.I(v).cond = c;
        return v;
    }
};

B Start(Function& f) {
    BlockId b = f.NewBlock();
    B s{f, b};
    f.Emit(b, Op::Thread, Ty::I64);
    s.args = f.Emit(b, Op::Args, Ty::I64);
    return s;
}

std::vector<Case> Cases() {
    std::vector<Case> cs;
    cs.push_back({"add", [](Function& f) {
                      B s = Start(f);
                      f.Ret(s.b, s.Op2(Op::Add, Ty::I64, s.Arg(0), s.Arg(1)));
                  },
                  {{{3, 4}, 7}, {{~0ull, 1}, 0}}});
    cs.push_back({"arith32", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::I32), b = s.Arg(1, Ty::I32);
                      ValueId m = s.Op2(Op::Mul, Ty::I32, a, b);
                      ValueId x = s.Op2(Op::Xor, Ty::I32, m, s.C(0x55, Ty::I32));
                      ValueId y = s.Op2(Op::Sub, Ty::I32, x, a);
                      f.Ret(s.b, s.Op1(Op::SExt32, Ty::I64, y));
                  },
                  {{{6, 7}, u64(i64((42 ^ 0x55) - 6))}, {{u64(u32(-3)), 5}, u64(i64(i32(-15 ^ 0x55) + 3))}}});
    cs.push_back({"sum-loop", [](Function& f) {
                      B s = Start(f);
                      ValueId n = s.Arg(0);
                      BlockId loop = f.NewBlock(), exit = f.NewBlock();
                      ValueId i = f.AddParam(loop, Ty::I64), acc = f.AddParam(loop, Ty::I64);
                      ValueId r = f.AddParam(exit, Ty::I64);
                      f.Jump(s.b, loop, {s.C(0), s.C(0)});
                      B l{f, loop};
                      ValueId acc2 = l.Op2(Op::Add, Ty::I64, acc, i);
                      ValueId i2 = l.Op2(Op::Add, Ty::I64, i, l.C(1));
                      ValueId c = l.Cmp(Cond::Lt, i2, n);
                      f.Branch(loop, c, loop, exit, {i2, acc2}, {acc2});
                      f.Ret(exit, r);
                  },
                  {{{10}, 45}, {{1}, 0}, {{100000}, 4999950000ull}}});
    cs.push_back({"swap-cycle", [](Function& f) {
                      // Rotates three parameters n times: exercises parallel move cycles.
                      B s = Start(f);
                      ValueId n = s.Arg(0);
                      BlockId loop = f.NewBlock(), exit = f.NewBlock();
                      ValueId a = f.AddParam(loop, Ty::I64), b = f.AddParam(loop, Ty::I64),
                              c = f.AddParam(loop, Ty::I64), k = f.AddParam(loop, Ty::I64);
                      f.Jump(s.b, loop, {s.C(1), s.C(2), s.C(3), n});
                      B l{f, loop};
                      ValueId k2 = l.Op2(Op::Sub, Ty::I64, k, l.C(1));
                      ValueId done = l.Cmp(Cond::Eq, k2, l.C(0));
                      ValueId packed = l.Op2(Op::Add, Ty::I64, l.Op2(Op::Mul, Ty::I64, b, l.C(100)),
                                             l.Op2(Op::Add, Ty::I64, l.Op2(Op::Mul, Ty::I64, c, l.C(10)), a));
                      f.Branch(loop, done, exit, loop, {packed}, {b, c, a, k2});
                      ValueId r = f.AddParam(exit, Ty::I64);
                      f.Ret(exit, r);
                  },
                  {{{1}, 231}, {{2}, 312}, {{3}, 123}, {{4}, 231}}});
    cs.push_back({"divrem", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::I32), b = s.Arg(1, Ty::I32);
                      ValueId q = s.Op2(Op::SDiv, Ty::I32, a, b), r = s.Op2(Op::SRem, Ty::I32, a, b);
                      ValueId hi = s.Op2(Op::Shl, Ty::I64, s.Op1(Op::SExt32, Ty::I64, q), s.C(32));
                      ValueId lo = s.Op2(Op::And, Ty::I64, s.Op1(Op::SExt32, Ty::I64, r), s.C(0xffffffff));
                      f.Ret(s.b, s.Op2(Op::Or, Ty::I64, hi, lo));
                  },
                  {{{17, 5}, (3ull << 32) | 2},
                   {{u64(u32(-17)), 5}, (u64(u32(-3)) << 32) | u32(-2)},
                   {{0x80000000u, u64(u32(-1))}, 0x80000000ull << 32}}});
    cs.push_back({"div64-min", [](Function& f) {
                      B s = Start(f);
                      f.Ret(s.b, s.Op2(Op::SDiv, Ty::I64, s.Arg(0), s.Arg(1)));
                  },
                  {{{u64(INT64_MIN), ~0ull}, u64(INT64_MIN)}, {{100, u64(-7)}, u64(-14)}}});
    cs.push_back({"shifts", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::I32), n = s.Arg(1, Ty::I32);
                      ValueId x = s.Op2(Op::Sar, Ty::I32, a, n);
                      ValueId y = s.Op2(Op::Shr, Ty::I32, a, n);
                      ValueId z = s.Op2(Op::Shl, Ty::I32, a, n);
                      ValueId sum = s.Op2(Op::Add, Ty::I32, s.Op2(Op::Add, Ty::I32, x, y), z);
                      f.Ret(s.b, s.Op1(Op::SExt32, Ty::I64, sum));
                  },
                  {{{u64(u32(-256)), 36}, u64(i64(i32(-16 + (0xffffff00u >> 4) + (-256 << 4))))}}});
    cs.push_back({"float", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::F64), b = s.Arg(1, Ty::F64);
                      ValueId m = s.Op2(Op::FMul, Ty::F64, a, b);
                      ValueId r = s.Op1(Op::FSqrt, Ty::F64, m);
                      ValueId g = s.Op2(Op::FSub, Ty::F64, r, s.Op1(Op::FNeg, Ty::F64, a));
                      f.Ret(s.b, s.Op1(Op::FToBits, Ty::I64, g));
                  },
                  {{{D(2.0), D(8.0)}, D(6.0)}}});
    cs.push_back({"f2i", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::F64);
                      ValueId i = s.Op1(Op::FToI, Ty::I32, a);
                      ValueId l = s.Op1(Op::FToI, Ty::I64, a);
                      f.Ret(s.b, s.Op2(Op::Add, Ty::I64, s.Op1(Op::SExt32, Ty::I64, i), l));
                  },
                  {{{D(3.7)}, 6},
                   {{D(std::numeric_limits<double>::quiet_NaN())}, 0},
                   {{D(1e30)}, u64(INT32_MAX) + u64(INT64_MAX)},
                   {{D(-1e30)}, u64(i64(INT32_MIN)) + u64(INT64_MIN)},
                   {{D(-5e9)}, u64(i64(INT32_MIN)) + u64(-5000000000ll)}}});
    cs.push_back({"i2f-f2f", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::I32);
                      ValueId fl = s.Op1(Op::IToF, Ty::F32, a);
                      ValueId h = s.Op2(Op::FDiv, Ty::F32, fl, s.C(i64(Fl(4.0f)), Ty::F32));
                      ValueId d = s.Op1(Op::FToF, Ty::F64, h);
                      f.Ret(s.b, s.Op1(Op::FToBits, Ty::I64, d));
                  },
                  {{{10}, D(2.5)}, {{u64(u32(-6))}, D(-1.5)}}});
    cs.push_back({"fcmp", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::F64), b = s.Arg(1, Ty::F64);
                      ValueId r = s.C(0);
                      Cond cs[] = {Cond::Eq, Cond::Ne, Cond::Lt, Cond::Le, Cond::Gt, Cond::Ge, Cond::Unordered};
                      for (u32 i = 0; i < 7; ++i) {
                          ValueId c = s.Op1(Op::SExt32, Ty::I64, s.Cmp(cs[i], a, b, true));
                          r = s.Op2(Op::Or, Ty::I64, r, s.Op2(Op::Shl, Ty::I64, c, s.C(i)));
                      }
                      f.Ret(s.b, r);
                  },
                  {{{D(1), D(1)}, 0b0101001},
                   {{D(1), D(2)}, 0b0001110},
                   {{D(2), D(1)}, 0b0110010},
                   {{D(std::numeric_limits<double>::quiet_NaN()), D(1)}, 0b1000010}}});
    cs.push_back({"fbranch", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0, Ty::F64), b = s.Arg(1, Ty::F64);
                      BlockId t = f.NewBlock(), e = f.NewBlock(), t2 = f.NewBlock(), e2 = f.NewBlock();
                      f.Branch(s.b, s.Cmp(Cond::Eq, a, b, true), t, e);
                      B bt{f, t}, be{f, e};
                      f.Branch(t, bt.Cmp(Cond::Ne, a, b, true), e2, t2);
                      f.Branch(e, be.Cmp(Cond::Ne, a, b, true), e2, t2);
                      B b2{f, t2}, b3{f, e2};
                      f.Ret(t2, b2.C(1));
                      f.Ret(e2, b3.C(2));
                  },
                  {{{D(1), D(1)}, 1}, {{D(1), D(3)}, 2}, {{D(std::numeric_limits<double>::quiet_NaN()), D(1)}, 2}}});
    cs.push_back({"call6", [](Function& f) {
                      B s = Start(f);
                      std::vector<ValueId> a;
                      for (u32 i = 0; i < 6; ++i)
                          a.push_back(s.Arg(i));
                      ValueId r = f.EmitN(s.b, Op::Call, Ty::I64, a, i64(reinterpret_cast<intptr_t>(&Six)));
                      f.Ret(s.b, s.Op2(Op::Add, Ty::I64, r, a[0]));
                  },
                  {{{1, 1, 1, 1, 1, 1}, 22}, {{1, 2, 3, 4, 5, 6}, 1 + 4 + 9 + 16 + 25 + 36 + 1}}});
    cs.push_back({"pressure", [](Function& f) {
                      // Twenty values live across calls: forces callee-saved registers and spills.
                      B s = Start(f);
                      std::vector<ValueId> v;
                      ValueId x = s.Arg(0);
                      for (u32 i = 0; i < 20; ++i)
                          v.push_back(s.Op2(Op::Mul, Ty::I64, x, s.C(i + 1)));
                      ValueId c = f.Emit(s.b, Op::Call, Ty::I64, {x}, i64(reinterpret_cast<intptr_t>(&Clobber)));
                      ValueId fv = s.Op1(Op::IToF, Ty::F64, x);
                      std::vector<ValueId> fs;
                      for (u32 i = 0; i < 18; ++i)
                          fs.push_back(s.Op2(Op::FAdd, Ty::F64, fv, s.Op1(Op::IToF, Ty::F64, s.C(i))));
                      ValueId c2 = f.Emit(s.b, Op::Call, Ty::I64, {c}, i64(reinterpret_cast<intptr_t>(&Clobber)));
                      ValueId acc = c2;
                      for (ValueId e : v)
                          acc = s.Op2(Op::Add, Ty::I64, acc, e);
                      ValueId fa = s.Op1(Op::IToF, Ty::F64, s.C(0));
                      for (ValueId e : fs)
                          fa = s.Op2(Op::FAdd, Ty::F64, fa, e);
                      f.Ret(s.b, s.Op2(Op::Add, Ty::I64, acc, s.Op1(Op::FToI, Ty::I64, fa)));
                  },
                  {{{3}, 3 + 3 * 210 + (18 * 3 + 153)}}});
    cs.push_back({"switch", [](Function& f) {
                      B s = Start(f);
                      ValueId k = s.Arg(0, Ty::I32), a1 = s.Arg(1), c77 = s.C(77);
                      ValueId sw = f.Emit(s.b, Op::Switch, Ty::Void, {k});
                      (void)sw;
                      BlockId def = f.NewBlock();
                      ValueId dp = f.AddParam(def, Ty::I64);
                      f.AddSucc(s.b, def, {a1});
                      i32 keys[] = {1, 5, -3, 100};
                      for (u32 i = 0; i < 4; ++i) {
                          BlockId t = f.NewBlock();
                          f.B(s.b).switchKeys.push_back(keys[i]);
                          if (i == 2) {
                              ValueId p = f.AddParam(t, Ty::I64);
                              f.AddSucc(s.b, t, {c77});
                              f.Ret(t, p);
                          } else {
                              f.AddSucc(s.b, t, {});
                              B bt{f, t};
                              f.Ret(t, bt.C(i * 10));
                          }
                      }
                      f.Ret(def, dp);
                  },
                  {{{1, 9}, 0}, {{5, 9}, 10}, {{u64(u32(-3)), 9}, 77}, {{100, 9}, 30}, {{7, 9}, 9}}});
    cs.push_back({"memory", [](Function& f) {
                      B s = Start(f);
                      ValueId buf = f.Emit(s.b, Op::StackAddr, Ty::I64, {}, 64);
                      ValueId a = s.Arg(0), i = s.Arg(1);
                      ValueId st = f.Emit(s.b, Op::Store, Ty::Void, {buf, i, a}, 8);
                      f.I(st).scale = 8;
                      f.I(st).mem = MIR::Mem::U64;
                      ValueId st2 = f.Emit(s.b, Op::Store, Ty::Void, {buf, s.C(0x1234, Ty::I32)}, 0);
                      f.I(st2).mem = MIR::Mem::U16;
                      ValueId l = f.Emit(s.b, Op::Load, Ty::I64, {buf, i}, 8);
                      f.I(l).scale = 8;
                      ValueId l2 = f.Emit(s.b, Op::Load, Ty::I32, {buf}, 0);
                      f.I(l2).mem = MIR::Mem::I8;
                      ValueId l3 = f.Emit(s.b, Op::Load, Ty::I32, {s.args}, 0);
                      f.I(l3).mem = MIR::Mem::U8;
                      ValueId sum = s.Op2(Op::Add, Ty::I64, l, s.Op1(Op::SExt32, Ty::I64, l2));
                      f.Ret(s.b, s.Op2(Op::Add, Ty::I64, sum, s.Op1(Op::SExt32, Ty::I64, l3)));
                  },
                  {{{0x1ff, 3}, 0x1ff + 0x34 + 0xff}}});
    cs.push_back({"select", [](Function& f) {
                      B s = Start(f);
                      ValueId a = s.Arg(0), b = s.Arg(1);
                      ValueId c = s.Cmp(Cond::Below, a, b);
                      ValueId m = f.Emit(s.b, Op::Select, Ty::I64, {c, a, b});
                      ValueId fa = s.Op1(Op::IToF, Ty::F64, a), fb = s.Op1(Op::IToF, Ty::F64, b);
                      ValueId fm = f.Emit(s.b, Op::Select, Ty::F64, {s.Cmp(Cond::Gt, fa, fb, true), fa, fb});
                      f.Ret(s.b, s.Op2(Op::Add, Ty::I64, m, s.Op1(Op::FToI, Ty::I64, fm)));
                  },
                  {{{3, 9}, 12}, {{9, 3}, 12}, {{u64(-1), 2}, 4}}});
    return cs;
}

} // namespace

int RunSelfTest(bool verbose) {
    CodeHeap heap;
    u32 failed = 0, total = 0;
    for (Case& c : Cases()) {
        Function f;
        f.name = c.name;
        c.build(f);
        std::vector<u8> code;
        std::string error;
        CodeStats stats;
        if (!Generate(f, code, error, &stats)) {
            std::printf("FAIL %s: %s\n", c.name, error.c_str());
            ++failed;
            continue;
        }
        if (verbose) {
            std::printf("%s", f.Print().c_str());
            std::printf("; %zu bytes, %u spills, frame %u\n", code.size(), stats.spills, stats.frameSize);
        }
        auto entry = reinterpret_cast<Entry>(heap.Install(code));
        for (auto& [args, expect] : c.runs) {
            ++total;
            u64 got = entry(nullptr, args.data());
            if (got != expect) {
                std::printf("FAIL %s: got %#llx expected %#llx\n", c.name, (unsigned long long)got,
                            (unsigned long long)expect);
                ++failed;
            }
        }
    }
    std::printf("r6 self test: %u/%u passed\n", total - failed, total);
    return failed ? 1 : 0;
}

} // namespace Rift::R6

#pragma once

#include "Rift/Lib/Natives/Support.h"

#include <bit>
#include <initializer_list>

// Natives of java.desktop, written for Rift: the AWT display side, Java2D's software loops and surfaces, fonts,
// images, sound and printing.
namespace Rift::Runtime {

// A new object of class cls, built by its constructor of descriptor desc with the given arguments; null with the
// exception pending when that fails.
inline Object* NewObject(VmThread& t, std::string_view cls, std::string_view desc, std::initializer_list<u64> args) {
    Vm& vm = V(t);
    RClass* c = vm.Class(cls);
    if (!c || !vm.Initialize(t, c))
        return nullptr;
    RootScope roots(t);
    Object* o = roots(vm.New(t, c));
    if (!o)
        return nullptr;
    std::vector<u64> av{reinterpret_cast<u64>(o)};
    av.insert(av.end(), args.begin(), args.end());
    vm.Call(t, vm.Method(cls, "<init>", desc), av.data(), u32(av.size()));
    return t.exception ? nullptr : o;
}

void RegisterAwtNatives(Natives& n);
void RegisterJava2dNatives(Natives& n);

} // namespace Rift::Runtime

#include "Rift/Universe/SpeciesGenerator.h"

#include "Rift/ClassFile/ClassFile.h"
#include "Rift/ClassFile/ClassWriter.h"

#include <format>
#include <optional>

namespace Rift {

namespace {

constexpr std::string_view Bmh = "java/lang/invoke/BoundMethodHandle";
constexpr std::string_view SpeciesData = "java/lang/invoke/BoundMethodHandle$SpeciesData";
constexpr std::string_view SpeciesDataDesc = "Ljava/lang/invoke/BoundMethodHandle$SpeciesData;";
constexpr std::string_view MtLf = "Ljava/lang/invoke/MethodType;Ljava/lang/invoke/LambdaForm;";
constexpr std::string_view BmhDesc = "Ljava/lang/invoke/BoundMethodHandle;";
constexpr std::string_view Types = "LIJFD";

std::string_view FieldDesc(char t) {
    switch (t) {
    case 'I': return "I";
    case 'J': return "J";
    case 'F': return "F";
    case 'D': return "D";
    default: return "Ljava/lang/Object;";
    }
}

BasicType Basic(char t) {
    switch (t) {
    case 'I': return BasicType::Int;
    case 'J': return BasicType::Long;
    case 'F': return BasicType::Float;
    case 'D': return BasicType::Double;
    default: return BasicType::Object;
    }
}

std::string FieldName(char t, usize i) { return std::format("arg{}{}", t, i); }

} // namespace

std::string SpeciesName(std::string_view types) { return std::string(Bmh) + "$Species_" + std::string(types); }

std::vector<u8> SpeciesBytes(std::string_view types) {
    std::string name = SpeciesName(types);
    ClassWriter w(name, Bmh, AccFinal | AccSuper);
    w.AddField(AccStatic, "BMH_SPECIES", SpeciesDataDesc);
    std::string fieldsDesc;
    for (usize i = 0; i < types.size(); ++i) {
        w.AddField(AccFinal, FieldName(types[i], i), FieldDesc(types[i]));
        fieldsDesc += FieldDesc(types[i]);
    }
    {
        CodeWriter& c = w.BeginMethod(AccFinal, "speciesData", std::string("()") + std::string(SpeciesDataDesc));
        c.Field(Bc::GetStatic, name, "BMH_SPECIES", SpeciesDataDesc);
        c.Return(BasicType::Object);
        w.EndMethod(1);
    }
    std::string ctorDesc = "(" + std::string(MtLf) + fieldsDesc + ")V";
    {
        CodeWriter& c = w.BeginMethod(AccPrivate, "<init>", ctorDesc);
        u16 slot = 3;
        for (usize i = 0; i < types.size(); ++i) {
            c.Load(BasicType::Object, 0);
            c.Load(Basic(types[i]), slot);
            c.Field(Bc::PutField, name, FieldName(types[i], i), FieldDesc(types[i]));
            slot += u16(SlotCount(Basic(types[i])));
        }
        c.Load(BasicType::Object, 0);
        c.Load(BasicType::Object, 1);
        c.Load(BasicType::Object, 2);
        c.Invoke(Bc::InvokeSpecial, Bmh, "<init>", "(" + std::string(MtLf) + ")V");
        c.Return(BasicType::Void);
        w.EndMethod(slot);
    }
    {
        CodeWriter& c = w.BeginMethod(AccStatic, "make", "(" + std::string(MtLf) + fieldsDesc + ")" + std::string(BmhDesc));
        c.TypeOp(Bc::New, name);
        c.Dup();
        c.Load(BasicType::Object, 0);
        c.Load(BasicType::Object, 1);
        u16 slot = 2;
        for (char t : types) {
            c.Load(Basic(t), slot);
            slot += u16(SlotCount(Basic(t)));
        }
        c.Invoke(Bc::InvokeSpecial, name, "<init>", ctorDesc);
        c.Return(BasicType::Object);
        w.EndMethod(slot);
    }
    // copyWithExtendL/I/J/F/D (transforms 0 to 4) and copyWith (5): SPECIES.transformHelper(n).invokeBasic(mt, lf,
    // fields..., extra).
    for (i32 which = 0; which < 6; ++which) {
        std::optional<char> extra = which < 5 ? std::optional<char>(Types[usize(which)]) : std::nullopt;
        std::string tname = extra ? std::string("copyWithExtend") + *extra : "copyWith";
        std::string tdesc = "(" + std::string(MtLf) + (extra ? std::string(FieldDesc(*extra)) : "") + ")" +
                            std::string(BmhDesc);
        CodeWriter& c = w.BeginMethod(AccFinal, tname, tdesc);
        c.Field(Bc::GetStatic, name, "BMH_SPECIES", SpeciesDataDesc);
        c.PushInt(which);
        c.Invoke(Bc::InvokeVirtual, SpeciesData, "transformHelper", "(I)Ljava/lang/invoke/MethodHandle;");
        c.Load(BasicType::Object, 1);
        c.Load(BasicType::Object, 2);
        std::string helper = "(Ljava/lang/Object;Ljava/lang/Object;";
        for (usize i = 0; i < types.size(); ++i) {
            c.Load(BasicType::Object, 0);
            c.Field(Bc::GetField, name, FieldName(types[i], i), FieldDesc(types[i]));
            helper += FieldDesc(types[i]);
        }
        u16 locals = 3;
        if (extra) {
            c.Load(Basic(*extra), 3);
            helper += FieldDesc(*extra);
            locals += u16(SlotCount(Basic(*extra)));
        }
        helper += ")Ljava/lang/Object;";
        c.Invoke(Bc::InvokeVirtual, "java/lang/invoke/MethodHandle", "invokeBasic", helper);
        c.TypeOp(Bc::CheckCast, Bmh);
        c.Return(BasicType::Object);
        w.EndMethod(locals);
    }
    return w.Finish();
}

std::vector<std::string> PregeneratedSpecies() {
    std::vector<std::string> out, level{""};
    for (u32 len = 1; len <= 2; ++len) {
        std::vector<std::string> next;
        for (const std::string& s : level)
            for (char t : Types)
                next.push_back(s + t);
        out.insert(out.end(), next.begin(), next.end());
        level = std::move(next);
    }
    for (u32 len = 3; len <= 10; ++len)
        out.push_back(std::string(len, 'L'));
    return out;
}

} // namespace Rift

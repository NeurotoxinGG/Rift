#pragma once

#include "Rift/ClassFile/ConstantPool.h"

#include <span>

namespace Rift {

enum AccessFlags : u16 {
    AccPublic = 0x0001,
    AccPrivate = 0x0002,
    AccProtected = 0x0004,
    AccStatic = 0x0008,
    AccFinal = 0x0010,
    AccSynchronized = 0x0020,
    AccSuper = 0x0020,
    AccVolatile = 0x0040,
    AccBridge = 0x0040,
    AccTransient = 0x0080,
    AccVarargs = 0x0080,
    AccNative = 0x0100,
    AccInterface = 0x0200,
    AccAbstract = 0x0400,
    AccStrict = 0x0800,
    AccSynthetic = 0x1000,
    AccAnnotation = 0x2000,
    AccEnum = 0x4000,
    AccModule = 0x8000,
};

using Blob = std::span<const u8>;

struct ExceptionHandler {
    u16 startPc;
    u16 endPc;
    u16 handlerPc;
    Symbol catchType;
};

struct LineNumber {
    u16 pc;
    u16 line;
};

// A local variable table entry: the name of slot for pcs [startPc, startPc + length).
struct LocalVariable {
    u16 startPc;
    u16 length;
    u16 slot;
    u16 reserved;
    Symbol name;
};

struct Code {
    u16 maxStack = 0;
    u16 maxLocals = 0;
    Blob bytecode;
    std::span<const ExceptionHandler> handlers;
    std::span<const LineNumber> lines;
    std::span<const LocalVariable> locals;
};

struct MethodParameter {
    Symbol name;
    u16 access;
};

struct FieldInfo {
    u16 access;
    u16 constantValue;
    Symbol name;
    Symbol desc;
    Symbol signature;
    Blob annotations;
    Blob typeAnnotations;
};

// The attributes few methods have, kept apart so a method costs little without them.
struct MethodExtras {
    std::span<const Symbol> exceptions;
    std::span<const MethodParameter> parameters;
    Blob annotations;
    Blob parameterAnnotations;
    Blob annotationDefault;
    Blob typeAnnotations;
};

struct MethodInfo {
    u16 access;
    Symbol name;
    Symbol desc;
    Symbol signature;
    const Code* code;
    const MethodExtras* extras;

    const MethodExtras& Extras() const {
        static constexpr MethodExtras none{};
        return extras ? *extras : none;
    }
};

struct BootstrapMethod {
    u16 handle;
    std::span<const u16> arguments;
};

struct InnerClass {
    Symbol inner;
    Symbol outer;
    Symbol name;
    u16 access;
};

struct RecordComponent {
    Symbol name;
    Symbol desc;
    Symbol signature;
    Blob annotations;
};

struct ClassFile {
    u16 minor;
    u16 major;
    u16 access;
    Symbol name;
    Symbol super;
    std::span<const Symbol> interfaces;
    ConstantPool pool;
    std::span<const FieldInfo> fields;
    std::span<const MethodInfo> methods;
    std::span<const BootstrapMethod> bootstrapMethods;
    std::span<const InnerClass> innerClasses;
    std::span<const Symbol> nestMembers;
    std::span<const Symbol> permittedSubclasses;
    std::span<const RecordComponent> recordComponents;
    Symbol signature;
    Symbol sourceFile;
    Symbol nestHost;
    Symbol enclosingClass;
    Symbol enclosingMethodName;
    Symbol enclosingMethodDesc;
    Blob annotations;
    Blob invisibleAnnotations;
    Blob typeAnnotations;
    bool isRecord;

    bool IsInterface() const { return access & AccInterface; }
    const MethodInfo* FindMethod(Symbol name, Symbol desc) const;
    const FieldInfo* FindField(Symbol name, Symbol desc) const;
};

} // namespace Rift

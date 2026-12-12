#pragma once

#include "Rift/ClassFile/ClassFile.h"
#include "Rift/ClassFile/Descriptor.h"
#include "Rift/Support/Arena.h"

#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace Rift {

class ClassPath;
struct JClass;

enum class ClassState : u8 { Loading, Linked, Error };

struct JField {
    JClass* owner;
    Symbol name;
    Symbol desc;
    u16 access;
    BasicType type;
    u32 id;
    const FieldInfo* info;

    bool IsStatic() const { return access & AccStatic; }
    bool IsVolatile() const { return access & AccVolatile; }
    bool IsFinal() const { return access & AccFinal; }
};

struct JMethod {
    JClass* owner;
    Symbol name;
    Symbol desc;
    u16 access;
    u16 argSlots;
    u32 id;
    BasicType returnType;
    bool signaturePolymorphic;
    const MethodInfo* info;

    bool IsStatic() const { return access & AccStatic; }
    bool IsAbstract() const { return access & AccAbstract; }
    bool IsNative() const { return access & AccNative; }
    bool IsPrivate() const { return access & AccPrivate; }
    bool IsFinal() const { return access & AccFinal; }
    bool IsSynchronized() const { return access & AccSynchronized; }
};

struct JClass {
    Symbol name;
    u16 access;
    ClassState state;
    BasicType elementType;
    u8 dimensions;
    bool isPrimitive;
    u32 id;
    u32 depth;
    const ClassFile* file;
    JClass* super;
    JClass* component;
    JClass* arrayOf;
    std::span<JClass*> interfaces;
    std::span<JField> fields;
    std::span<JMethod> methods;

    bool IsInterface() const { return access & AccInterface; }
    bool IsAbstract() const { return access & AccAbstract; }
    bool IsArray() const { return dimensions != 0; }
    bool IsFinal() const { return access & AccFinal; }
    JField* DeclaredField(Symbol n, Symbol d);
    JMethod* DeclaredMethod(Symbol n, Symbol d);
};

struct WellKnown {
    Symbol javaLangObject;
    Symbol javaLangClass;
    Symbol javaLangString;
    Symbol javaLangThrowable;
    Symbol javaLangCloneable;
    Symbol javaIoSerializable;
    Symbol javaLangInvokeMethodHandle;
    Symbol javaLangInvokeVarHandle;
    Symbol init;
    Symbol clinit;
};

class Universe {
public:
    Universe(ClassPath& classPath, SymbolTable& symbols);

    JClass* Lookup(Symbol name);
    JClass* Lookup(std::string_view name);
    JClass* FindLoaded(Symbol name) const;
    JClass* FindLoadedDescriptor(std::string_view desc) const;
    JClass* ArrayOf(JClass* component);
    JClass* Primitive(BasicType t) { return m_primitives[u32(t)]; }
    JClass* FromDescriptor(std::string_view desc);

    JField* ResolveField(JClass* c, Symbol name, Symbol desc);
    JMethod* ResolveMethod(JClass* c, Symbol name, Symbol desc);
    JMethod* ResolveInterfaceMethod(JClass* c, Symbol name, Symbol desc);
    JMethod* LookupVirtual(JClass* receiver, const JMethod* resolved);

    bool IsSubclassOf(const JClass* sub, const JClass* super) const;
    bool IsAssignable(const JClass* from, const JClass* to) const;
    bool SamePackage(const JClass* a, const JClass* b) const;
    bool Overrides(const JMethod* m, const JMethod* base) const;

    SymbolTable& Symbols() { return m_symbols; }
    const WellKnown& Names() const { return m_names; }
    JClass* Object() const { return m_object; }
    std::span<JClass* const> Classes() const { return m_classes; }
    u32 FieldCount() const { return m_fieldCount; }
    u32 MethodCount() const { return m_methodCount; }

    const std::vector<std::string>& Errors() const { return m_errors; }
    void Error(std::string msg) { m_errors.push_back(std::move(msg)); }

private:
    JClass* NewClass(Symbol name);
    JClass* Load(Symbol name);
    bool Link(JClass* c, const ClassFile* cf);
    JMethod* MaximallySpecific(JClass* c, Symbol name, Symbol desc);

    ClassPath& m_classPath;
    SymbolTable& m_symbols;
    Arena m_arena{1 << 20};
    WellKnown m_names;
    std::unordered_map<u32, JClass*> m_byName;
    std::vector<JClass*> m_classes;
    JClass* m_primitives[u32(BasicType::Array) + 1] = {};
    JClass* m_object = nullptr;
    u32 m_fieldCount = 0;
    u32 m_methodCount = 0;
    std::vector<std::string> m_errors;
};

} // namespace Rift

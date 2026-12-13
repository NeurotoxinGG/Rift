#pragma once

#include "Rift/ClassFile/ClassFile.h"
#include "Rift/ClassFile/Descriptor.h"
#include "Rift/Support/Arena.h"

#include <functional>
#include <optional>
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
    // The number of a copy compiled for more precise argument types (see Opt::Specialize); 0 for the method itself.
    u16 clone = 0;
    const MethodInfo* info;
    // A JNI native's binding once its first call resolved it, read without the VM lock (see Natives::CallBound).
    void* jni = nullptr;
    // The frame record a native method's calls show in stack traces, made at its first call (see NativeFrame).
    const void* nativeFrame = nullptr;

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
    // No other class can be a subtype: a final class, or an array of primitives or of such classes.
    bool IsLeaf() const {
        if (IsArray())
            return component && (component->isPrimitive || component->IsLeaf());
        return IsFinal() && !IsInterface();
    }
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

    // The value of a primitive static final field that can no longer change (its class is initialized), as a
    // canonical HIR constant; set by a running VM for the code it compiles.
    std::function<std::optional<u64>(const JField*)> constantStatic;
    // Whether c has already been initialized in the process the code being compiled runs in.
    std::function<bool(JClass*)> initialized;
    // Whether a static final field holds the same reference from now on; set by a running VM.
    std::function<bool(const JField*)> stableStatic;
    // Closed-world facts of the whole-program analysis, set for ahead-of-time compiles: the one exact class of
    // every non-null value a field, a method's result or a parameter (receiver first) can hold, else null.
    std::function<JClass*(const JField*)> exactField;
    std::function<JClass*(const JMethod*)> exactReturn;
    std::function<JClass*(const JMethod*, u32)> exactParam;
    // Every class the receiver of the virtual call at bci in a method can have, when the analysis knows few.
    std::function<std::vector<JClass*>(const JMethod*, u32)> siteReceivers;

    JClass* Lookup(Symbol name);
    usize ArenaBytes() const { return m_arena.BytesAllocated(); }
    JClass* Lookup(std::string_view name);
    // The class if it is loaded already; never loads.
    JClass* Loaded(std::string_view name);
    JClass* FindLoaded(Symbol name) const;
    JClass* FindLoadedDescriptor(std::string_view desc) const;
    JClass* ArrayOf(JClass* component);
    JClass* Primitive(BasicType t) { return m_primitives[u32(t)]; }
    JClass* FromDescriptor(std::string_view desc);
    // Loads and links a compiler-generated class.
    JClass* DefineClass(std::vector<u8> bytes, std::string& error, bool library = false);
    // Lowers an invokedynamic site once; later calls return the cached target.
    JMethod* InvokeDynamicTarget(JClass* caller, u16 cpIndex, std::string& error);
    u32 NextSyntheticId() { return m_syntheticId++; }
    JClass* SpinCallSiteClass(std::string_view name);
    std::span<JClass* const> SyntheticClasses() const { return m_synthetic; }
    // False when initializing c and its supertypes runs no code.
    bool NeedsInitialization(JClass* c);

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
    std::unordered_map<u64, JMethod*> m_indySites;
    u32 m_syntheticId = 0;
    bool m_defining = false;
    std::vector<JClass*> m_synthetic;
    std::vector<i8> m_needsInit;
};

} // namespace Rift

#pragma once

#include "Rift/ClassFile/ConstantPool.h"
#include "Rift/ClassFile/Descriptor.h"
#include "Rift/ClassFile/Opcodes.h"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Rift {

class ClassWriter;

class CodeWriter {
public:
    struct Label {
        u32 id;
    };

    explicit CodeWriter(ClassWriter& cw) : m_cw(cw) {}

    Label NewLabel();
    void Bind(Label l);
    void Op(Bc op, i32 stackDelta);
    void Branch(Bc op, Label target);

    void PushInt(i32 v);
    void PushString(std::string_view s);
    void PushLong(i64 v);
    void Box(BasicType t);
    void Unbox(BasicType t, std::string_view wrapper);
    // Corrects the tracked stack depth where control does not fall through, as after a goto.
    void SetDepth(i32 depth) { m_depth = depth; }
    void PushFloat(f32 v);
    void PushDouble(f64 v);
    void PushNull() { Op(Bc::AConstNull, 1); }
    void Load(BasicType t, u16 slot);
    void Store(BasicType t, u16 slot);
    void Return(BasicType t);
    void Pop(BasicType t) { Op(IsWide(t) ? Bc::Pop2 : Bc::Pop, -i32(SlotCount(t))); }
    void Invoke(Bc op, std::string_view owner, std::string_view name, std::string_view desc, bool isInterface = false);
    void Field(Bc op, std::string_view owner, std::string_view name, std::string_view desc);
    void TypeOp(Bc op, std::string_view className);
    void Dup() { Op(Bc::Dup, 1); }
    void Ldc(u16 index, bool wide);

    // Converts the stack top between descriptor types: widening, boxing, unboxing and casts.
    bool Convert(const TypeDesc& from, const TypeDesc& to);

    u16 MaxStack() const { return u16(m_maxStack); }
    const std::vector<u8>& Bytes() const { return m_code; }
    bool Finish();

private:
    friend class ClassWriter;
    void U1(u8 v) { m_code.push_back(v); }
    void U2(u16 v) {
        m_code.push_back(u8(v >> 8));
        m_code.push_back(u8(v));
    }
    void Adjust(i32 delta) {
        m_depth += delta;
        if (m_depth > m_maxStack)
            m_maxStack = m_depth;
    }

    ClassWriter& m_cw;
    std::vector<u8> m_code;
    std::vector<u32> m_labels;
    std::vector<std::pair<u32, u32>> m_fixups;
    i32 m_depth = 0;
    i32 m_maxStack = 0;
};

class ClassWriter {
public:
    ClassWriter(std::string_view name, std::string_view super, u16 access);

    void AddInterface(std::string_view name) { m_interfaces.push_back(Class(name)); }
    void AddField(u16 access, std::string_view name, std::string_view desc);
    // The writer must outlive the returned code; EndMethod copies it into the class.
    CodeWriter& BeginMethod(u16 access, std::string_view name, std::string_view desc);
    void EndMethod(u16 maxLocals);
    void AddAbstractMethod(u16 access, std::string_view name, std::string_view desc);

    u16 Utf8(std::string_view s);
    u16 Class(std::string_view name);
    u16 String(std::string_view s);
    u16 Int(i32 v);
    u16 Long(i64 v);
    u16 Float(f32 v);
    u16 Double(f64 v);
    u16 NameAndType(std::string_view name, std::string_view desc);
    u16 FieldRef(std::string_view owner, std::string_view name, std::string_view desc);
    u16 MethodRef(std::string_view owner, std::string_view name, std::string_view desc, bool isInterface);

    std::vector<u8> Finish();
    std::string_view Name() const { return m_name; }

private:
    u16 Add(CpTag tag, std::string key, const std::vector<u8>& payload);

    struct Member {
        u16 access;
        u16 name;
        u16 desc;
        std::vector<u8> attributes;
        u16 attributeCount;
    };

    std::string m_name;
    u16 m_access;
    u16 m_this;
    u16 m_super;
    std::vector<u16> m_interfaces;
    std::vector<u8> m_pool;
    u16 m_poolCount = 1;
    std::unordered_map<std::string, u16> m_poolIndex;
    std::vector<Member> m_fields;
    std::vector<Member> m_methods;
    CodeWriter* m_code = nullptr;
    std::vector<std::unique_ptr<CodeWriter>> m_codes;
};

} // namespace Rift

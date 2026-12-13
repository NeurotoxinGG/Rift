#include "Rift/Opt/Kernels.h"

#include "Rift/Universe/Universe.h"

namespace Rift::Opt {

namespace {

struct Entry {
    std::string_view owner, name, desc;
    Kernel kernel;
};

constexpr Entry Entries[] = {
    {"jdk/internal/util/ArraysSupport", "vectorizedHashCode", "(Ljava/lang/Object;IIII)I", Kernel::HashCode},
    {"jdk/internal/util/ArraysSupport", "vectorizedMismatch", "(Ljava/lang/Object;JLjava/lang/Object;JII)I",
     Kernel::Mismatch},
    {"java/lang/StringLatin1", "indexOfChar0", "([BIII)I", Kernel::Latin1IndexOfChar},
    {"java/lang/StringLatin1", "indexOf0", "([BI[BII)I", Kernel::Latin1IndexOf},
    {"java/lang/StringLatin1", "indexOf0", "([B[B)I", Kernel::Latin1IndexOfAll},
    {"java/lang/StringLatin1", "equals0", "([B[B)Z", Kernel::Latin1Equals},
    {"java/lang/StringLatin1", "compareTo0", "([B[B)I", Kernel::Latin1CompareTo},
    {"java/lang/StringUTF16", "indexOfChar0", "([BIII)I", Kernel::Utf16IndexOfChar},
    {"java/lang/StringUTF16", "indexOf0", "([BI[BII)I", Kernel::Utf16IndexOf},
    {"java/lang/StringUTF16", "indexOf0", "([B[B)I", Kernel::Utf16IndexOfAll},
    {"java/lang/StringUTF16", "indexOfLatin1_0", "([BI[BII)I", Kernel::Utf16IndexOfLatin1},
    {"java/lang/StringUTF16", "indexOfLatin1_0", "([B[B)I", Kernel::Utf16IndexOfLatin1All},
    {"java/lang/StringCoding", "countPositives0", "([BII)I", Kernel::CountPositives},
    {"java/lang/StringLatin1", "inflate0", "([BI[BII)V", Kernel::Inflate},
    {"java/lang/StringLatin1", "inflate0", "([BI[CII)V", Kernel::Inflate},
    {"java/lang/StringUTF16", "compress0", "([BI[BII)I", Kernel::Compress},
    {"java/lang/StringUTF16", "compress0", "([CI[BII)I", Kernel::Compress},
};

} // namespace

bool FindKernel(Universe& u, const JMethod* m, Kernel& out) {
    if (!m->IsStatic())
        return false;
    SymbolTable& s = u.Symbols();
    std::string_view name = s.Str(m->name);
    for (const Entry& e : Entries)
        if (e.name == name && e.desc == s.Str(m->desc) && e.owner == s.Str(m->owner->name)) {
            out = e.kernel;
            return true;
        }
    return false;
}

} // namespace Rift::Opt

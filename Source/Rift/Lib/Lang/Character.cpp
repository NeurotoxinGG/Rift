#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Lang/CharProps.h"

using namespace Rift;
using namespace Rift::Lib;

namespace {

enum : u32 {
    Unassigned = 0,
    UppercaseLetter = 1,
    OtherLetter = 5,
    TitlecaseLetter = 3,
    DecimalDigit = 9,
    SpaceSeparator = 12,
    ParagraphSeparator = 14,
};

template <u32 Flag> bool HasI(i32 cp) { return CharHas(cp, Flag); }
template <u32 Flag> bool HasC(u16 c) { return CharHas(c, Flag); }

template <typename C> bool IsLetter(C c) {
    u32 t = CharType(CharRec(i32(c)));
    return t >= UppercaseLetter && t <= OtherLetter;
}
template <typename C> bool IsDigit(C c) {
    if (u32(i32(c) - '0') < 10u)
        return true;
    return i32(c) >= 0x80 && CharType(CharRec(i32(c))) == DecimalDigit;
}
template <typename C> bool IsLetterOrDigit(C c) {
    u32 t = CharType(CharRec(i32(c)));
    return (t >= UppercaseLetter && t <= OtherLetter) || t == DecimalDigit;
}
template <typename C> bool IsTitleCase(C c) { return CharType(CharRec(i32(c))) == TitlecaseLetter; }
template <typename C> bool IsSpaceChar(C c) {
    u32 t = CharType(CharRec(i32(c)));
    return t >= SpaceSeparator && t <= ParagraphSeparator;
}
template <typename C> bool IsDefined(C c) { return CharType(CharRec(i32(c))) != Unassigned; }
template <typename C> bool IsWhitespace(C c) { return CharIsWhitespace(i32(c)); }
template <typename C> bool IsLower(C c) {
    if (u32(i32(c)) < 0x80)
        return u32(i32(c) - 'a') < 26u;
    return CharHas(i32(c), CfLower);
}
template <typename C> bool IsUpper(C c) {
    if (u32(i32(c)) < 0x80)
        return u32(i32(c) - 'A') < 26u;
    return CharHas(i32(c), CfUpper);
}
template <typename C> i32 GetType(C c) { return i32(CharType(CharRec(i32(c)))); }
template <typename C> i32 Directionality(C c) { return CharDirectionality(CharRec(i32(c))); }
template <typename C> i32 NumericValue(C c) { return CharNumericValue(CharRec(i32(c))); }
template <typename C> i32 Digit(C c, i32 radix) { return CharDigit(i32(c), radix); }

i32 ToLowerI(i32 cp) { return CharToLower(cp); }
i32 ToUpperI(i32 cp) { return CharToUpper(cp); }
i32 ToTitleI(i32 cp) { return CharToTitle(cp); }
u16 ToLowerC(u16 c) { return u16(CharToLower(c)); }
u16 ToUpperC(u16 c) { return u16(CharToUpper(c)); }
u16 ToTitleC(u16 c) { return u16(CharToTitle(c)); }

} // namespace

namespace Rift::Lib {

#define RIFT_CHAR_PRED(name, fn)                                                                                     \
    Entry<fn<u16>>(C, name, "(C)Z", PureLeaf), Entry<fn<i32>>(C, name, "(I)Z", PureLeaf)
#define RIFT_CHAR_FLAG(name, flag)                                                                                   \
    Entry<HasC<flag>>(C, name, "(C)Z", PureLeaf), Entry<HasI<flag>>(C, name, "(I)Z", PureLeaf)

std::span<const LibIntrinsic> CharacterIntrinsics() {
    constexpr const char* C = "java/lang/Character";
    static const LibIntrinsic table[] = {
        RIFT_CHAR_PRED("isLetter", IsLetter),
        RIFT_CHAR_PRED("isDigit", IsDigit),
        RIFT_CHAR_PRED("isLetterOrDigit", IsLetterOrDigit),
        RIFT_CHAR_PRED("isTitleCase", IsTitleCase),
        RIFT_CHAR_PRED("isSpaceChar", IsSpaceChar),
        RIFT_CHAR_PRED("isDefined", IsDefined),
        RIFT_CHAR_PRED("isWhitespace", IsWhitespace),
        RIFT_CHAR_PRED("isLowerCase", IsLower),
        RIFT_CHAR_PRED("isUpperCase", IsUpper),
        RIFT_CHAR_FLAG("isJavaIdentifierStart", CfJavaStart),
        RIFT_CHAR_FLAG("isJavaIdentifierPart", CfJavaPart),
        RIFT_CHAR_FLAG("isUnicodeIdentifierStart", CfUnicodeStart),
        RIFT_CHAR_FLAG("isUnicodeIdentifierPart", CfUnicodePart),
        RIFT_CHAR_FLAG("isIdentifierIgnorable", CfIgnorable),
        RIFT_CHAR_FLAG("isMirrored", CfMirrored),
        Entry<HasI<CfAlphabetic>>(C, "isAlphabetic", "(I)Z", PureLeaf),
        Entry<HasI<CfIdeographic>>(C, "isIdeographic", "(I)Z", PureLeaf),
        Entry<HasI<CfEmoji>>(C, "isEmoji", "(I)Z", PureLeaf),
        Entry<HasI<CfEmojiPresentation>>(C, "isEmojiPresentation", "(I)Z", PureLeaf),
        Entry<HasI<CfEmojiModifier>>(C, "isEmojiModifier", "(I)Z", PureLeaf),
        Entry<HasI<CfEmojiModifierBase>>(C, "isEmojiModifierBase", "(I)Z", PureLeaf),
        Entry<HasI<CfEmojiComponent>>(C, "isEmojiComponent", "(I)Z", PureLeaf),
        Entry<HasI<CfExtendedPictographic>>(C, "isExtendedPictographic", "(I)Z", PureLeaf),
        Entry<GetType<u16>>(C, "getType", "(C)I", PureLeaf),
        Entry<GetType<i32>>(C, "getType", "(I)I", PureLeaf),
        Entry<Directionality<u16>>(C, "getDirectionality", "(C)B", PureLeaf),
        Entry<Directionality<i32>>(C, "getDirectionality", "(I)B", PureLeaf),
        Entry<NumericValue<u16>>(C, "getNumericValue", "(C)I", PureLeaf),
        Entry<NumericValue<i32>>(C, "getNumericValue", "(I)I", PureLeaf),
        Entry<Digit<u16>>(C, "digit", "(CI)I", PureLeaf),
        Entry<Digit<i32>>(C, "digit", "(II)I", PureLeaf),
        Entry<ToLowerC>(C, "toLowerCase", "(C)C", PureLeaf | TableOnly),
        Entry<ToLowerI>(C, "toLowerCase", "(I)I", PureLeaf | TableOnly),
        Entry<ToUpperC>(C, "toUpperCase", "(C)C", PureLeaf | TableOnly),
        Entry<ToUpperI>(C, "toUpperCase", "(I)I", PureLeaf | TableOnly),
        Entry<ToTitleC>(C, "toTitleCase", "(C)C", PureLeaf | TableOnly),
        Entry<ToTitleI>(C, "toTitleCase", "(I)I", PureLeaf | TableOnly),
    };
    return table;
}

#undef RIFT_CHAR_PRED
#undef RIFT_CHAR_FLAG

} // namespace Rift::Lib

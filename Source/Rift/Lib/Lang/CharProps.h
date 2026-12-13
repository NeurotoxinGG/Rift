#pragma once

// Unicode properties of code points with java.lang.Character semantics.

#include "Rift/Support/Types.h"

namespace Rift::Lib {

struct CharRecord {
    u32 props; // type:5, directionality+1:5, then the CharFlag bits
    u8 digit;  // Character.digit(cp, 36) + 1
    u8 numeric;
    u16 caseIndex;
};

struct CharCase {
    i32 lower, upper, title;
};

enum CharFlag : u32 {
    CfLower = 1u << 10,
    CfUpper = 1u << 11,
    CfAlphabetic = 1u << 12,
    CfIdeographic = 1u << 13,
    CfWhitespace = 1u << 14,
    CfJavaStart = 1u << 15,
    CfJavaPart = 1u << 16,
    CfUnicodeStart = 1u << 17,
    CfUnicodePart = 1u << 18,
    CfIgnorable = 1u << 19,
    CfMirrored = 1u << 20,
    CfEmoji = 1u << 21,
    CfEmojiPresentation = 1u << 22,
    CfEmojiModifier = 1u << 23,
    CfEmojiModifierBase = 1u << 24,
    CfEmojiComponent = 1u << 25,
    CfExtendedPictographic = 1u << 26,
};

// Record of a code point; values outside [0, 0x10ffff] get the record of an unassigned code point.
const CharRecord& CharRec(i32 cp);
const CharCase& CharCaseOf(const CharRecord& r);
i32 CharNumericValue(const CharRecord& r);

RIFT_INLINE u32 CharType(const CharRecord& r) { return r.props & 31; }
RIFT_INLINE i32 CharDirectionality(const CharRecord& r) { return i32((r.props >> 5) & 31) - 1; }
RIFT_INLINE bool CharHas(i32 cp, u32 flag) { return (CharRec(cp).props & flag) != 0; }

RIFT_INLINE i32 CharDigit(i32 cp, i32 radix) {
    if (u32(cp - '0') < 10u) {
        i32 d = cp - '0';
        return d < radix && radix >= 2 && radix <= 36 ? d : -1;
    }
    i32 d = i32(CharRec(cp).digit) - 1;
    return d >= 0 && d < radix && radix >= 2 && radix <= 36 ? d : -1;
}

RIFT_INLINE i32 CharToLower(i32 cp) {
    if (u32(cp) < 0x80)
        return cp + (u32(cp - 'A') < 26u ? 32 : 0);
    return cp + CharCaseOf(CharRec(cp)).lower;
}

RIFT_INLINE i32 CharToUpper(i32 cp) {
    if (u32(cp) < 0x80)
        return cp - (u32(cp - 'a') < 26u ? 32 : 0);
    return cp + CharCaseOf(CharRec(cp)).upper;
}

RIFT_INLINE i32 CharToTitle(i32 cp) { return cp + CharCaseOf(CharRec(cp)).title; }

RIFT_INLINE bool CharIsWhitespace(i32 cp) {
    if (u32(cp) < 0x80)
        return (cp >= 9 && cp <= 13) || (cp >= 28 && cp <= 32);
    return CharHas(cp, CfWhitespace);
}

} // namespace Rift::Lib

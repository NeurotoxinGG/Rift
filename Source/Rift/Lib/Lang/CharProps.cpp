#include "Rift/Lib/Lang/CharProps.h"

namespace Rift::Lib {

namespace {

#include "Rift/Lib/Lang/CharTables.inc"

} // namespace

const CharRecord& CharRec(i32 cp) {
    u32 c = u32(cp) <= 0x10ffff ? u32(cp) : 0x10ffffu;
    return CharRecords[CharStage2[(u32(CharStage1[c >> CharBlockShift]) << CharBlockShift) | (c & ((1u << CharBlockShift) - 1))]];
}

const CharCase& CharCaseOf(const CharRecord& r) { return CharCases[r.caseIndex]; }

i32 CharNumericValue(const CharRecord& r) { return CharNumeric[r.numeric]; }

} // namespace Rift::Lib

#include "Rift/Lib/Natives/Support.h"

#include <windows.h>

namespace Rift::Runtime {

// sun.util.locale.provider.HostLocaleProviderAdapterImpl: locale data from Windows' regional settings, for the HOST
// locale provider. Patterns are returned in Windows' notation; the Java side converts them.

namespace {

std::wstring Tag(VmThread& t, Object* s) {
    std::u16string u = Utf8ToUtf16(Utf8(t, s));
    return {u.begin(), u.end()};
}

Object* WStr(VmThread& t, std::wstring_view w) {
    return V(t).NewString(t, std::u16string_view(reinterpret_cast<const char16_t*>(w.data()), w.size()));
}

// A locale string, empty when Windows has none.
std::wstring Info(const std::wstring& tag, LCTYPE type) {
    wchar_t buf[256];
    int n = GetLocaleInfoEx(tag.c_str(), type, buf, 256);
    return n > 0 ? std::wstring(buf, usize(n - 1)) : std::wstring();
}

i32 InfoNumber(const std::wstring& tag, LCTYPE type, i32 fallback) {
    DWORD v = 0;
    int n = GetLocaleInfoEx(tag.c_str(), type | LOCALE_RETURN_NUMBER, reinterpret_cast<wchar_t*>(&v),
                            sizeof(v) / sizeof(wchar_t));
    return n > 0 ? i32(v) : fallback;
}

std::wstring CalendarInfo(const std::wstring& tag, CALID cal, CALTYPE type) {
    wchar_t buf[256];
    int n = GetCalendarInfoEx(tag.c_str(), cal, nullptr, type, buf, 256, nullptr);
    return n > 0 ? std::wstring(buf, usize(n - 1)) : std::wstring();
}

CALID CalendarOf(const std::wstring& tag) { return CALID(InfoNumber(tag, LOCALE_ICALENDARTYPE, CAL_GREGORIAN)); }

// Fills the array the Java side passed with the strings for its slots, skipping ones Windows lacks.
u64 FillArray(VmThread& t, Array* out, const std::vector<std::pair<i32, std::wstring>>& items) {
    RootScope roots(t);
    roots(out);
    for (const auto& [index, s] : items) {
        if (s.empty() || index >= out->length)
            continue;
        Object* str = WStr(t, s);
        if (!str)
            return 0;
        out->Elements<Object*>()[index] = str;
    }
    return Ret(out);
}

u64 AmPm(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    return FillArray(t, static_cast<Array*>(ArgRef(a, 1)), {{0, Info(tag, LOCALE_S1159)}, {1, Info(tag, LOCALE_S2359)}});
}

u64 Eras(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    return FillArray(t, static_cast<Array*>(ArgRef(a, 1)), {{1, CalendarInfo(tag, CalendarOf(tag), CAL_SERASTRING)}});
}

template <bool Short> u64 Months(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    std::vector<std::pair<i32, std::wstring>> items;
    for (i32 i = 0; i < 12; ++i)
        items.push_back({i, Info(tag, (Short ? LOCALE_SABBREVMONTHNAME1 : LOCALE_SMONTHNAME1) + LCTYPE(i))});
    return FillArray(t, static_cast<Array*>(ArgRef(a, 1)), items);
}

// Java numbers weekdays from Sunday at index 1; Windows' first day name is Monday's.
template <bool Short> u64 Weekdays(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    std::vector<std::pair<i32, std::wstring>> items;
    for (i32 day = 1; day <= 7; ++day) {
        LCTYPE windows = LCTYPE((day + 5) % 7);
        items.push_back({day, Info(tag, (Short ? LOCALE_SABBREVDAYNAME1 : LOCALE_SDAYNAME1) + windows)});
    }
    return FillArray(t, static_cast<Array*>(ArgRef(a, 1)), items);
}

u64 CalendarId(VmThread& t, const u64* a) { return RetInt(i32(CalendarOf(Tag(t, ArgRef(a, 0))))); }

// getCalendarDataValue(tag, type): the first day of the week (type 0) or the first week rule (type 1), as Windows
// numbers them.
u64 CalendarDataValue(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    i32 type = ArgInt(a, 1);
    return RetInt(InfoNumber(tag, type == 0 ? LOCALE_IFIRSTDAYOFWEEK : LOCALE_IFIRSTWEEKOFYEAR, -1));
}

// getCalendarDisplayStrings(tag, calendar, field, style): era, month, weekday or am/pm names, short or long.
u64 CalendarDisplayStrings(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    CALID cal = CALID(ArgInt(a, 1));
    i32 field = ArgInt(a, 2), style = ArgInt(a, 3);
    bool shortStyle = (style & 0x7fff) == 1;
    std::vector<std::wstring> names;
    switch (field) {
    case 0: // ERA
        names = {L"", CalendarInfo(tag, cal, shortStyle ? CAL_SABBREVERASTRING : CAL_SERASTRING)};
        break;
    case 2: // MONTH
        for (CALTYPE i = 0; i < 12; ++i)
            names.push_back(CalendarInfo(tag, cal, (shortStyle ? CAL_SABBREVMONTHNAME1 : CAL_SMONTHNAME1) + i));
        break;
    case 7: // DAY_OF_WEEK, from Sunday at index 1
        names.push_back(L"");
        for (i32 day = 1; day <= 7; ++day)
            names.push_back(CalendarInfo(tag, cal, (shortStyle ? CAL_SABBREVDAYNAME1 : CAL_SDAYNAME1) + CALTYPE((day + 5) % 7)));
        break;
    case 9: // AM_PM
        names = {Info(tag, LOCALE_S1159), Info(tag, LOCALE_S2359)};
        break;
    default:
        return 0;
    }
    Vm& vm = V(t);
    RootScope roots(t);
    auto* out = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.stringArray, i32(names.size()))));
    for (usize i = 0; out && i < names.size(); ++i)
        if (!names[i].empty())
            out->Elements<Object*>()[i] = WStr(t, names[i]);
    return Ret(out);
}

// getDateTimePattern(dateStyle, timeStyle, tag): styles FULL 0, LONG 1, MEDIUM 2, SHORT 3, none -1.
u64 DateTimePattern(VmThread& t, const u64* a) {
    i32 dateStyle = ArgInt(a, 0), timeStyle = ArgInt(a, 1);
    std::wstring tag = Tag(t, ArgRef(a, 2));
    std::wstring pattern;
    if (dateStyle >= 0)
        pattern = Info(tag, dateStyle <= 1 ? LOCALE_SLONGDATE : LOCALE_SSHORTDATE);
    if (timeStyle >= 0) {
        std::wstring time = Info(tag, timeStyle <= 2 ? LOCALE_STIMEFORMAT : LOCALE_SSHORTTIME);
        pattern = pattern.empty() ? time : pattern + L" " + time;
    }
    return Ret(WStr(t, pattern));
}

u64 CharInfo(VmThread& t, const u64* a, LCTYPE type) {
    std::wstring s = Info(Tag(t, ArgRef(a, 0)), type);
    return s.empty() ? u64(u16(a[1])) : u64(u16(s[0]));
}

template <LCTYPE Type> u64 CharOf(VmThread& t, const u64* a) { return CharInfo(t, a, Type); }

template <LCTYPE Type> u64 StringOf(VmThread& t, const u64* a) {
    std::wstring s = Info(Tag(t, ArgRef(a, 0)), Type);
    return s.empty() ? a[1] : Ret(WStr(t, s));
}

// The zero of the locale's own digits, when it substitutes them for ASCII ones.
u64 ZeroDigit(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    std::wstring digits = Info(tag, LOCALE_SNATIVEDIGITS);
    if (InfoNumber(tag, LOCALE_IDIGITSUBSTITUTION, 1) == 2 && !digits.empty())
        return u64(u16(digits[0]));
    return u64(u16(a[1]));
}

u64 IsNativeDigit(VmThread& t, const u64* a) {
    return InfoNumber(Tag(t, ArgRef(a, 0)), LOCALE_IDIGITSUBSTITUTION, 1) == 2;
}

// getNumberPattern(style, tag): NUMBER 0, CURRENCY 1, PERCENT 2, INTEGER 3, in DecimalFormat notation, from the
// locale's grouping, fraction digits and negative format.
u64 NumberPattern(VmThread& t, const u64* a) {
    i32 style = ArgInt(a, 0);
    std::wstring tag = Tag(t, ArgRef(a, 1));
    std::wstring grouping = Info(tag, style == 1 ? LOCALE_SMONGROUPING : LOCALE_SGROUPING);
    i32 group = grouping.empty() ? 3 : grouping[0] - L'0';
    i32 digits = InfoNumber(tag, style == 1 ? LOCALE_ICURRDIGITS : LOCALE_IDIGITS, 2);
    std::wstring integer = group > 0 ? L"#," + std::wstring(usize(std::max(group - 1, 0)), L'#') + L"0" : L"0";
    std::wstring number;
    switch (style) {
    case 1: {
        // Windows' positive currency formats: 0 "$1", 1 "1$", 2 "$ 1", 3 "1 $".
        std::wstring amount = integer + (digits > 0 ? L"." + std::wstring(usize(digits), L'0') : L"");
        switch (InfoNumber(tag, LOCALE_ICURRENCY, 0)) {
        case 1:
            number = amount + L"¤";
            break;
        case 2:
            number = L"¤ " + amount;
            break;
        case 3:
            number = amount + L" ¤";
            break;
        default:
            number = L"¤" + amount;
            break;
        }
        break;
    }
    case 2:
        number = integer + L"%";
        break;
    case 3:
        number = integer;
        break;
    default:
        number = integer + L".###";
        break;
    }
    return Ret(WStr(t, number));
}

// getDefaultLocale(category): the user's display (0) or format (1) locale, as a BCP 47 tag.
u64 DefaultLocale(VmThread& t, const u64* a) {
    wchar_t name[LOCALE_NAME_MAX_LENGTH];
    int n;
    if (ArgInt(a, 0) == 0) {
        n = LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT), name, LOCALE_NAME_MAX_LENGTH, 0);
    } else {
        n = GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH);
    }
    return n > 0 ? Ret(WStr(t, std::wstring_view(name, usize(n - 1)))) : Ret(Str(t, "en-US"));
}

// getDisplayString(tag, key, value): currency names (0, 1) and the names of a language (2), script (3) or region
// (4) given in value, in the language of tag.
u64 DisplayString(VmThread& t, const u64* a) {
    std::wstring tag = Tag(t, ArgRef(a, 0));
    i32 key = ArgInt(a, 1);
    std::wstring value = Tag(t, ArgRef(a, 2));
    std::wstring s;
    switch (key) {
    case 0:
        s = Info(tag, LOCALE_SNATIVECURRNAME);
        break;
    case 1:
        s = Info(tag, LOCALE_SCURRENCY);
        break;
    case 2:
        s = Info(value, LOCALE_SLOCALIZEDLANGUAGENAME);
        break;
    case 3:
        s = Info(value, LOCALE_SSCRIPTS);
        break;
    case 4:
        s = Info(value, LOCALE_SLOCALIZEDCOUNTRYNAME);
        break;
    default:
        break;
    }
    return s.empty() ? 0 : Ret(WStr(t, s));
}

} // namespace

void RegisterHostLocaleNatives(Natives& n) {
    constexpr std::string_view H = "sun/util/locale/provider/HostLocaleProviderAdapterImpl";
    n.Register(H, "getAmPmStrings", "", AmPm);
    n.Register(H, "getEras", "", Eras);
    n.Register(H, "getMonths", "", Months<false>);
    n.Register(H, "getShortMonths", "", Months<true>);
    n.Register(H, "getWeekdays", "", Weekdays<false>);
    n.Register(H, "getShortWeekdays", "", Weekdays<true>);
    n.Register(H, "getCalendarID", "", CalendarId);
    n.Register(H, "getCalendarDataValue", "", CalendarDataValue);
    n.Register(H, "getCalendarDisplayStrings", "", CalendarDisplayStrings);
    n.Register(H, "getDateTimePattern", "", DateTimePattern);
    n.Register(H, "getDecimalSeparator", "", CharOf<LOCALE_SDECIMAL>);
    n.Register(H, "getGroupingSeparator", "", CharOf<LOCALE_STHOUSAND>);
    n.Register(H, "getMinusSign", "", CharOf<LOCALE_SNEGATIVESIGN>);
    n.Register(H, "getMonetaryDecimalSeparator", "", CharOf<LOCALE_SMONDECIMALSEP>);
    n.Register(H, "getPercent", "", CharOf<LOCALE_SPERCENT>);
    n.Register(H, "getPerMill", "", CharOf<LOCALE_SPERMILLE>);
    n.Register(H, "getZeroDigit", "", ZeroDigit);
    n.Register(H, "isNativeDigit", "", IsNativeDigit);
    n.Register(H, "getCurrencySymbol", "", StringOf<LOCALE_SCURRENCY>);
    n.Register(H, "getInternationalCurrencySymbol", "", StringOf<LOCALE_SINTLSYMBOL>);
    n.Register(H, "getInfinity", "", StringOf<LOCALE_SPOSINFINITY>);
    n.Register(H, "getNaN", "", StringOf<LOCALE_SNAN>);
    n.Register(H, "getNumberPattern", "", NumberPattern);
    n.Register(H, "getDefaultLocale", "", DefaultLocale);
    n.Register(H, "getDisplayString", "", DisplayString);
}

} // namespace Rift::Runtime

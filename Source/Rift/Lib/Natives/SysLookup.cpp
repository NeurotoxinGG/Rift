#include "Rift/Lib/Natives/Support.h"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <cwchar>

namespace Rift::Runtime {

// The JDK's syslookup library, which Rift provides itself: the C runtime's printf and scanf families are inline
// functions on Windows, exported by no DLL, so SystemLookup finds them in this table, in the order of
// SystemLookup.WindowsFallbackSymbols.

namespace {

using Fp = int (*)(FILE*, const char*, ...);
using Fw = int (*)(FILE*, const wchar_t*, ...);
using P = int (*)(const char*, ...);
using Pw = int (*)(const wchar_t*, ...);
using Sn = int (*)(char*, size_t, const char*, ...);
using S = int (*)(char*, const char*, ...);
using Ss = int (*)(const char*, const char*, ...);
using Sw = int (*)(wchar_t*, size_t, const wchar_t*, ...);
using Ssw = int (*)(const wchar_t*, const wchar_t*, ...);
using Vf = int (*)(FILE*, const char*, va_list);
using Vfw = int (*)(FILE*, const wchar_t*, va_list);
using V_ = int (*)(const char*, va_list);
using Vw = int (*)(const wchar_t*, va_list);
using Vsn = int (*)(char*, size_t, const char*, va_list);
using Vsns = int (*)(char*, size_t, size_t, const char*, va_list);
using Vs = int (*)(char*, const char*, va_list);
using Vss = int (*)(const char*, const char*, va_list);
using Vsw = int (*)(wchar_t*, size_t, const wchar_t*, va_list);
using Vssw = int (*)(const wchar_t*, const wchar_t*, va_list);
using Tm = tm* (*)(const time_t*);

const void* const Funcs[] = {
    reinterpret_cast<const void*>(static_cast<Fp>(fprintf)),
    reinterpret_cast<const void*>(static_cast<Fp>(fprintf_s)),
    reinterpret_cast<const void*>(static_cast<Fp>(fscanf)),
    reinterpret_cast<const void*>(static_cast<Fp>(fscanf_s)),
    reinterpret_cast<const void*>(static_cast<Fw>(fwprintf)),
    reinterpret_cast<const void*>(static_cast<Fw>(fwprintf_s)),
    reinterpret_cast<const void*>(static_cast<Fw>(fwscanf)),
    reinterpret_cast<const void*>(static_cast<Fw>(fwscanf_s)),
    reinterpret_cast<const void*>(static_cast<P>(printf)),
    reinterpret_cast<const void*>(static_cast<P>(printf_s)),
    reinterpret_cast<const void*>(static_cast<P>(scanf)),
    reinterpret_cast<const void*>(static_cast<P>(scanf_s)),
    reinterpret_cast<const void*>(static_cast<Sn>(snprintf)),
    reinterpret_cast<const void*>(static_cast<S>(sprintf)),
    reinterpret_cast<const void*>(static_cast<Sn>(sprintf_s)),
    reinterpret_cast<const void*>(static_cast<Ss>(sscanf)),
    reinterpret_cast<const void*>(static_cast<Ss>(sscanf_s)),
    reinterpret_cast<const void*>(static_cast<Sw>(swprintf)),
    reinterpret_cast<const void*>(static_cast<Sw>(swprintf_s)),
    reinterpret_cast<const void*>(static_cast<Ssw>(swscanf)),
    reinterpret_cast<const void*>(static_cast<Ssw>(swscanf_s)),
    reinterpret_cast<const void*>(static_cast<Vf>(vfprintf)),
    reinterpret_cast<const void*>(static_cast<Vf>(vfprintf_s)),
    reinterpret_cast<const void*>(static_cast<Vf>(vfscanf)),
    reinterpret_cast<const void*>(static_cast<Vf>(vfscanf_s)),
    reinterpret_cast<const void*>(static_cast<Vfw>(vfwprintf)),
    reinterpret_cast<const void*>(static_cast<Vfw>(vfwprintf_s)),
    reinterpret_cast<const void*>(static_cast<Vfw>(vfwscanf)),
    reinterpret_cast<const void*>(static_cast<Vfw>(vfwscanf_s)),
    reinterpret_cast<const void*>(static_cast<V_>(vprintf)),
    reinterpret_cast<const void*>(static_cast<V_>(vprintf_s)),
    reinterpret_cast<const void*>(static_cast<V_>(vscanf)),
    reinterpret_cast<const void*>(static_cast<V_>(vscanf_s)),
    reinterpret_cast<const void*>(static_cast<Vsn>(vsnprintf)),
    reinterpret_cast<const void*>(static_cast<Vsns>(vsnprintf_s)),
    reinterpret_cast<const void*>(static_cast<Vs>(vsprintf)),
    reinterpret_cast<const void*>(static_cast<Vsn>(vsprintf_s)),
    reinterpret_cast<const void*>(static_cast<Vss>(vsscanf)),
    reinterpret_cast<const void*>(static_cast<Vss>(vsscanf_s)),
    reinterpret_cast<const void*>(static_cast<Vsw>(vswprintf)),
    reinterpret_cast<const void*>(static_cast<Vsw>(vswprintf_s)),
    reinterpret_cast<const void*>(static_cast<Vssw>(vswscanf)),
    reinterpret_cast<const void*>(static_cast<Vssw>(vswscanf_s)),
    reinterpret_cast<const void*>(static_cast<Vw>(vwprintf)),
    reinterpret_cast<const void*>(static_cast<Vw>(vwprintf_s)),
    reinterpret_cast<const void*>(static_cast<Vw>(vwscanf)),
    reinterpret_cast<const void*>(static_cast<Vw>(vwscanf_s)),
    reinterpret_cast<const void*>(static_cast<Pw>(wprintf)),
    reinterpret_cast<const void*>(static_cast<Pw>(wprintf_s)),
    reinterpret_cast<const void*>(static_cast<Pw>(wscanf)),
    reinterpret_cast<const void*>(static_cast<Pw>(wscanf_s)),
    reinterpret_cast<const void*>(static_cast<Tm>(gmtime)),
};

} // namespace

const void* SysLookupSymbol(std::string_view name) { return name == "funcs" ? Funcs : nullptr; }

} // namespace Rift::Runtime

#include "Rift/Driver/Reachability.h"
#include "Rift/Support/Types.h"

namespace Rift::Driver {

std::vector<ReachabilityRule> ParseReachability(std::string_view text) {
    std::vector<ReachabilityRule> rules;
    std::string trigger;
    for (usize at = 0; at < text.size();) {
        usize end = text.find('\n', at);
        if (end == std::string_view::npos)
            end = text.size();
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        if (usize hash = line.find('#'); hash != std::string_view::npos)
            line = line.substr(0, hash);
        auto word = [&]() {
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r'))
                line.remove_prefix(1);
            usize n = 0;
            while (n < line.size() && line[n] != ' ' && line[n] != '\t' && line[n] != '\r')
                ++n;
            std::string w(line.substr(0, n));
            line.remove_prefix(n);
            return w;
        };
        std::string action = word(), target = word();
        if (action.empty() || target.empty())
            continue;
        for (char& c : target)
            if (c == '.')
                c = '/';
        if (action == "if")
            trigger = target;
        else
            rules.push_back({trigger, action, target});
    }
    return rules;
}

std::string_view BuiltinReachability() {
    return R"(
# Protocol handlers come by name from the protocol: those of the schemes reachable code names.
if java/net/URL
protocols sun/net/www/protocol

# Security providers make their services by the class names in their service tables.
if java/security/Provider
services sun/security/provider/SunEntries
services sun/security/rsa/SunRsaSignEntries
services sun/security/ec/SunEC
services sun/security/ssl/SunJSSE
services com/sun/crypto/provider/SunJCE
services sun/security/mscapi/SunMSCAPI
strings sun/security/jca/ProviderConfig

# Locale data and providers by name.
if sun/util/locale/provider/LocaleProviderAdapter
package sun/util/locale/provider
package sun/util/cldr
package sun/util/resources
package sun/util/resources/cldr
package sun/text/resources
package sun/text/resources/cldr
# The other locales' data, in executables built with "module jdk.localedata".
package sun/util/resources/cldr/provider
package sun/util/resources/cldr/ext
package sun/text/resources/cldr/ext
package sun/util/resources/ext
package sun/text/resources/ext

# Method handles run by interpreting lambda forms, whose names call the invoke package's methods by member name.
if java/lang/invoke/LambdaForm
named java/lang/invoke
# Array element accessors are named by concatenation.
statics java/lang/invoke/MethodHandleImpl$ArrayAccessor

# Charsets by name: StandardCharsets prefixes the package to short names.
if java/nio/charset/Charset
package sun/nio/cs

# LWJGL picks its memory accessor by name.
if org/lwjgl/MemoryUtil
class org/lwjgl/MemoryUtilSun$AccessorUnsafe
class org/lwjgl/MemoryUtilSun$AccessorReflectFast
class org/lwjgl/MemoryUtil$AccessorJNI
class org/lwjgl/MemoryUtil$AccessorReflect

# log4j makes plugins through static factories it finds by annotation, and pattern converters through newInstance.
if org/apache/logging/log4j/core/pattern/PatternParser
statics org/apache/logging/log4j/core/pattern

# Certificate extensions by the class names in the extension table.
if sun/security/x509/OIDMap
strings sun/security/x509/OIDMap

# XML factories fall back to the class library's implementation by name.
if javax/xml/parsers/DocumentBuilderFactory
strings javax/xml/parsers/DocumentBuilderFactory
if javax/xml/parsers/SAXParserFactory
strings javax/xml/parsers/SAXParserFactory
if javax/xml/transform/TransformerFactory
strings javax/xml/transform/TransformerFactory
if javax/xml/stream/XMLInputFactory
strings javax/xml/stream/XMLInputFactory
if javax/xml/xpath/XPathFactory
strings javax/xml/xpath/XPathFactory

# Platform socket options and network interfaces, which natives make.
if jdk/net/ExtendedSocketOptions
methods jdk/net/WindowsSocketOptions
if java/net/NetworkInterface
methods java/net/NetworkInterface

# Preferences make their platform's factory by name.
if java/util/prefs/Preferences
class java/util/prefs/WindowsPreferencesFactory

# AWT's message bundle.
if java/awt/Toolkit
class sun/awt/resources/awt

# JNA's native dispatch calls back into these through JNI.
if com/sun/jna/Native
methods com/sun/jna/Native
methods com/sun/jna/Pointer
methods com/sun/jna/Structure
methods com/sun/jna/CallbackReference
methods com/sun/jna/IntegerType
methods com/sun/jna/PointerType
methods com/sun/jna/WString
methods com/sun/jna/NativeMapped
)";
}

} // namespace Rift::Driver

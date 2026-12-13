#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace Rift::Driver {

// What a closed-world build cannot see by itself: classes the class library and common libraries load by computed
// names. A block of rules applies once its trigger class has reachable code.
//   if <class>          starts a block; a rule before any if always applies
//   class <class>       the class's constructors are roots
//   methods <class>     every method of the class is a root
//   statics <class>     every static method of the class is a root
//   package <pkg>       constructors of every class in the package; <pkg>/* takes subpackages too
//   strings <class>     classes the class names in its strings, such as a provider's service table, as with class
//   proxy <i1>,<i2>     a dynamic proxy class implementing the interfaces in order
// Lines starting with # are comments.
struct ReachabilityRule {
    std::string trigger;
    std::string action;
    std::string target;
};

std::vector<ReachabilityRule> ParseReachability(std::string_view text);
// The rules Rift carries for the class library and the libraries it targets.
std::string_view BuiltinReachability();

} // namespace Rift::Driver

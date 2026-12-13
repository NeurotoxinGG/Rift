#pragma once

#include "Rift/Support/Types.h"
#include "Rift/Support/Symbol.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Rift {

class Universe;
struct JClass;

// Closed-world dynamic proxies: a build defines the proxy classes the program can ask for, and the runtime hands out
// the one with the same interfaces when the class library defines a proxy class.
inline constexpr std::string_view ProxyPrefix = "$RiftProxy";

// The name of the proxy class for the interfaces in order: the same at build time and at run time.
std::string ProxyName(Universe& u, std::span<JClass* const> interfaces);
// The proxy class implementing the interfaces in order, made once per list.
// The class file of the proxy class for the interfaces in order.
std::vector<u8> ProxyBytes(Universe& u, std::span<JClass* const> interfaces);
// When bytes is given, it receives the class file of a class made by this call.
JClass* ProxyClass(Universe& u, std::span<JClass* const> interfaces, std::string& error,
                   std::vector<u8>* bytes = nullptr);

// The interfaces, as internal names, a proxy class file implements, if it is a proxy class.
bool ProxyInterfaces(std::span<const u8> classBytes, std::vector<std::string>& interfaces);

// Runtime-visible annotation types named in an annotations attribute, nested ones included.
// With parameters, the attribute is a parameter annotations attribute: an annotation list for each parameter.
void AnnotationTypes(const JClass& owner, std::span<const u8> attribute, std::vector<Symbol>& types,
                     bool parameters = false);

} // namespace Rift

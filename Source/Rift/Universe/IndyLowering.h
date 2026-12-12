#pragma once

#include "Rift/Support/Types.h"

#include <string>

namespace Rift {

class Universe;
struct JClass;
struct JMethod;

// Turns an invokedynamic call site into a call of a generated static method with the site's descriptor.
JMethod* LowerInvokeDynamic(Universe& u, JClass* caller, u16 cpIndex, std::string& error);

} // namespace Rift

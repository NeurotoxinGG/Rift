#pragma once

namespace Rift::Runtime {
class Natives;
}

namespace Rift::Lib {

// Installs the library's C++ implementations of Java methods.
void RegisterStdLib(Runtime::Natives& n);

} // namespace Rift::Lib

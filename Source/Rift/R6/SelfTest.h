#pragma once

namespace Rift::R6 {

// Compiles and runs a set of hand-built MIR functions, checking their results. Returns a process exit code.
int RunSelfTest(bool verbose);

} // namespace Rift::R6

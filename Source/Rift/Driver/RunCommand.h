#pragma once

namespace Rift::Cli {
class Args;
}

namespace Rift::Driver {

int Run(const Cli::Args& args);

} // namespace Rift::Driver

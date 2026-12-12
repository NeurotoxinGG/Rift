#pragma once

#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Cli/Command.h"

#include <string>
#include <vector>

namespace Rift::Driver {

std::vector<Cli::OptionSpec> ClassPathOptionSpecs();

// Resolves --jdk (or JAVA_HOME / installed JDKs) and -cp entries into the class path.
bool ConfigureClassPath(const Cli::Args& args, ClassPath& cp, std::vector<std::string>* userEntries = nullptr);

std::vector<std::string> SplitPathList(std::string_view list);
std::string FindJdkLibrary(std::string_view jdkHome);
std::string AutoDetectJdk();
bool AddEntry(ClassPath& cp, const std::string& path, bool library);

} // namespace Rift::Driver

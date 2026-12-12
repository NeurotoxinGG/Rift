#pragma once

#include "Rift/Support/Types.h"

#include <string>
#include <string_view>
#include <vector>

namespace Rift {

bool ReadFile(const std::string& path, std::vector<u8>& out);
bool WriteFile(const std::string& path, const void* data, usize size);

} // namespace Rift

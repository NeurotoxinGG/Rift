#pragma once

#include "Rift/Support/Types.h"

#include <string>
#include <string_view>
#include <vector>

namespace Rift {

// Bound method handle species: java/lang/invoke/BoundMethodHandle$Species_<types>, one field per bound value of
// basic type L, I, J, F or D. The class library spins them at run time; a closed world defines them at build time,
// laid out as the class library's own generator lays them out.
std::string SpeciesName(std::string_view types);
std::vector<u8> SpeciesBytes(std::string_view types);
// The species a build compiles ahead of time: every pair of types, and longer all-reference ones. Others are
// defined at run time and run by the runtime itself (Natives::CallSpun).
std::vector<std::string> PregeneratedSpecies();

} // namespace Rift

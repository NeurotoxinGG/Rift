#pragma once

#include "Rift/Support/Types.h"

#include <string>

namespace Rift {

// With RIFT_SAMPLE set, samples the calling thread's instruction pointer every millisecond and, at SamplerReport,
// writes the hottest native functions and their callers to stderr. Inclusive counts walk up to 24 frames.
void StartSampler();
void SamplerReport();
// Whether samples are being taken, and naming generated code for the report while they are.
bool Sampling();
void SamplerNameCode(const void* start, usize size, std::string name);

} // namespace Rift

#pragma once

namespace Rift {

// With RIFT_SAMPLE set, samples the calling thread's instruction pointer every millisecond and, at SamplerReport,
// writes the hottest native functions and their callers to stderr. Inclusive counts walk up to 24 frames.
void StartSampler();
void SamplerReport();

} // namespace Rift

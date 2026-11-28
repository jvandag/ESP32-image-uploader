#pragma once
// A desktop does not have ESP32 memory regions or DMA-capability flags. The
// production driver still asks for MALLOC_CAP_DMA, but this fake allocator can
// satisfy it with ordinary host malloc. Hardware DMA suitability is not tested.
#include <cstdlib>
constexpr int MALLOC_CAP_DMA = 1;
inline void* heap_caps_malloc(size_t size, int) { return std::malloc(size); }

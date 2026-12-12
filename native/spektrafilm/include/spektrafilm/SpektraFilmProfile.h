// Bench-only per-dispatch GPU timestamps. Compiled in only when
// SPEKTRA_FILM_PROFILE is defined (standalone bench builds); the app never
// defines it, so record() is unchanged there.
#pragma once

#ifdef SPEKTRA_FILM_PROFILE
#include <vulkan/vulkan.h>

#include <string>
#include <vector>

namespace spektra_prof {

inline VkQueryPool pool = VK_NULL_HANDLE;
inline uint32_t capacity = 0;
inline uint32_t next = 0;
inline std::vector<std::string> labels;
inline std::string pending;

inline void begin(VkCommandBuffer cmd) {
    next = 0;
    labels.clear();
    pending.clear();
    if (!pool) return;
    vkCmdResetQueryPool(cmd, pool, 0, capacity);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, next++);
    labels.emplace_back("start");
}

inline void mark(VkCommandBuffer cmd, const char* fallback, int line) {
    if (!pool || next >= capacity) return;
    std::string label = pending.empty()
                            ? std::string(fallback) + ":" + std::to_string(line)
                            : pending;
    pending.clear();
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool,
                        next++);
    labels.push_back(std::move(label));
}

}  // namespace spektra_prof
#endif

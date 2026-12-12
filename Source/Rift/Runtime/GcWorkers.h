#pragma once

#include "Rift/Support/Types.h"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace Rift::Runtime {

// Threads the collector runs its parallel phases on. The calling thread takes part as worker 0.
class GcWorkers {
public:
    explicit GcWorkers(u32 count);
    ~GcWorkers();
    GcWorkers(const GcWorkers&) = delete;
    GcWorkers& operator=(const GcWorkers&) = delete;

    u32 Count() const { return m_count; }
    // Runs f(worker) on every worker and returns when all are done.
    void Run(const std::function<void(u32)>& f);

private:
    void Loop(u32 index);

    u32 m_count;
    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_start;
    std::condition_variable m_done;
    const std::function<void(u32)>* m_task = nullptr;
    u64 m_generation = 0;
    u32 m_running = 0;
    bool m_exit = false;
};

} // namespace Rift::Runtime

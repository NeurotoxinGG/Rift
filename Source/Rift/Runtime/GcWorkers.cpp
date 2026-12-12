#include "Rift/Runtime/GcWorkers.h"

namespace Rift::Runtime {

GcWorkers::GcWorkers(u32 count) : m_count(count ? count : 1) {
    for (u32 i = 1; i < m_count; ++i)
        m_threads.emplace_back([this, i] { Loop(i); });
}

GcWorkers::~GcWorkers() {
    {
        std::lock_guard lock(m_mutex);
        m_exit = true;
    }
    m_start.notify_all();
    for (std::thread& t : m_threads)
        t.join();
}

void GcWorkers::Run(const std::function<void(u32)>& f) {
    if (m_count == 1) {
        f(0);
        return;
    }
    {
        std::lock_guard lock(m_mutex);
        m_task = &f;
        m_running = m_count - 1;
        ++m_generation;
    }
    m_start.notify_all();
    f(0);
    std::unique_lock lock(m_mutex);
    m_done.wait(lock, [this] { return m_running == 0; });
    m_task = nullptr;
}

void GcWorkers::Loop(u32 index) {
    u64 seen = 0;
    while (true) {
        const std::function<void(u32)>* task;
        {
            std::unique_lock lock(m_mutex);
            m_start.wait(lock, [&] { return m_exit || m_generation != seen; });
            if (m_exit)
                return;
            seen = m_generation;
            task = m_task;
        }
        (*task)(index);
        std::lock_guard lock(m_mutex);
        if (--m_running == 0)
            m_done.notify_one();
    }
}

} // namespace Rift::Runtime

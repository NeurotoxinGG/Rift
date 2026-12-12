#pragma once

#include "Rift/Cli/Style.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <thread>
#include <vector>

namespace Rift::Cli {

class Progress;

class Task {
public:
    void Advance(u64 n = 1) { m_current.fetch_add(n, std::memory_order_relaxed); }
    void Set(u64 n) { m_current.store(n, std::memory_order_relaxed); }
    void SetTotal(u64 n) { m_total.store(n, std::memory_order_relaxed); }
    void SetMessage(std::string_view msg);
    void Finish(std::string_view summary = {});
    void Fail(std::string_view summary = {});
    u64 Current() const { return m_current.load(std::memory_order_relaxed); }

private:
    friend class Progress;
    using Clock = std::chrono::steady_clock;

    std::string m_label;
    std::string m_unit;
    std::string m_message;
    std::string m_summary;
    std::atomic<u64> m_current = 0;
    std::atomic<u64> m_total = 0;
    Clock::time_point m_start;
    Clock::time_point m_end;
    std::atomic<u8> m_state = 0;
    Progress* m_owner = nullptr;
    bool m_printed = false;
};

class Progress : public LiveRegion {
public:
    Progress();
    ~Progress() override;

    Task* Add(std::string_view label, u64 total = 0, std::string_view unit = {});
    void Stop();

    void Clear() override;
    void Redraw() override;

private:
    friend class Task;
    void Loop();
    std::string RenderLine(const Task& t, u32 width, u32 labelWidth) const;
    std::string RenderDone(const Task& t) const;
    void FlushFinished();

    std::vector<std::unique_ptr<Task>> m_tasks;
    std::mutex m_tasksLock;
    std::thread m_thread;
    std::mutex m_waitLock;
    std::condition_variable m_wake;
    bool m_stop = false;
    bool m_live = false;
    u32 m_drawn = 0;
    u32 m_frame = 0;
};

// Cargo-style right-aligned status verb: "   Compiling foo".
void Status(std::string_view verb, std::string_view message, Style style = Theme::Success);

class Table {
public:
    enum class Align : u8 { Left, Right };

    explicit Table(std::vector<std::string> headers, std::vector<Align> align = {});
    void Row(std::vector<std::string> cells);
    void Print(Stream s = Stream::Out) const;

private:
    std::vector<std::string> m_headers;
    std::vector<Align> m_align;
    std::vector<std::vector<std::string>> m_rows;
};

} // namespace Rift::Cli

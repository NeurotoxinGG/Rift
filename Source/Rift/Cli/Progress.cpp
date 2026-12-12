#include "Rift/Cli/Progress.h"

#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

namespace Rift::Cli {

namespace {

constexpr const char* SpinnerUnicode[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
constexpr const char* SpinnerAscii[] = {"|", "/", "-", "\\"};
constexpr const char* Eighths[] = {"", "▏", "▎", "▍", "▌", "▋", "▊", "▉"};

std::atomic<bool> g_cursorHidden = false;

#ifdef _WIN32
BOOL WINAPI OnCtrl(DWORD type) {
    if ((type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) && g_cursorHidden) {
        DWORD written;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), "\x1b[?25h\n", 7, &written, nullptr);
    }
    return FALSE;
}
#endif

void InstallCursorGuard() {
    static bool installed = false;
    if (installed)
        return;
    installed = true;
#ifdef _WIN32
    SetConsoleCtrlHandler(OnCtrl, TRUE);
#endif
}

std::string Truncate(std::string_view s, u32 width) {
    if (DisplayWidth(s) <= width)
        return std::string(s);
    std::string out;
    u32 w = 0;
    for (usize i = 0; i < s.size() && w + 1 < width;) {
        u8 c = u8(s[i]);
        usize n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        out.append(s.substr(i, n));
        i += n;
        ++w;
    }
    return out + (Terminal::Get().Unicode() ? "…" : ".");
}

} // namespace

void Task::SetMessage(std::string_view msg) {
    std::lock_guard lock(m_owner->m_tasksLock);
    m_message.assign(msg);
}

void Task::Finish(std::string_view summary) {
    {
        std::lock_guard lock(m_owner->m_tasksLock);
        m_summary.assign(summary);
        m_end = Clock::now();
        m_state = 1;
    }
    m_owner->m_wake.notify_one();
    if (!m_owner->m_live) {
        std::lock_guard lock(Terminal::Get().Lock());
        m_owner->FlushFinished();
    }
}

void Task::Fail(std::string_view summary) {
    {
        std::lock_guard lock(m_owner->m_tasksLock);
        m_summary.assign(summary);
        m_end = Clock::now();
        m_state = 2;
    }
    m_owner->m_wake.notify_one();
    if (!m_owner->m_live) {
        std::lock_guard lock(Terminal::Get().Lock());
        m_owner->FlushFinished();
    }
}

Progress::Progress() {
    Terminal& t = Terminal::Get();
    m_live = t.IsTty(Stream::Err) && t.Colors(Stream::Err);
    if (!m_live)
        return;
    InstallCursorGuard();
    t.Attach(this);
    t.RawWrite(Stream::Err, "\x1b[?25l");
    g_cursorHidden = true;
    m_thread = std::thread([this] { Loop(); });
}

Progress::~Progress() { Stop(); }

Task* Progress::Add(std::string_view label, u64 total, std::string_view unit) {
    auto task = std::make_unique<Task>();
    task->m_label.assign(label);
    task->m_unit.assign(unit);
    task->m_total = total;
    task->m_start = Task::Clock::now();
    task->m_owner = this;
    Task* raw = task.get();
    std::lock_guard lock(m_tasksLock);
    m_tasks.push_back(std::move(task));
    return raw;
}

void Progress::Stop() {
    if (m_thread.joinable()) {
        {
            std::lock_guard lock(m_waitLock);
            m_stop = true;
        }
        m_wake.notify_one();
        m_thread.join();
    }
    Terminal& t = Terminal::Get();
    std::lock_guard lock(t.Lock());
    if (m_live) {
        Clear();
        for (auto& task : m_tasks)
            if (!task->m_state)
                task->m_state = 1, task->m_end = Task::Clock::now();
        FlushFinished();
        t.RawWrite(Stream::Err, "\x1b[?25h");
        g_cursorHidden = false;
        t.Detach(this);
        m_live = false;
    } else {
        FlushFinished();
    }
    std::fflush(stderr);
}

void Progress::Loop() {
    std::unique_lock wait(m_waitLock);
    while (!m_stop) {
        m_wake.wait_for(wait, std::chrono::milliseconds(66));
        std::lock_guard lock(Terminal::Get().Lock());
        Clear();
        Redraw();
        ++m_frame;
    }
}

void Progress::Clear() {
    if (!m_live || !m_drawn)
        return;
    std::string s = std::format("\x1b[{}F\x1b[J", m_drawn);
    Terminal::Get().RawWrite(Stream::Err, s);
    m_drawn = 0;
}

void Progress::FlushFinished() {
    std::lock_guard lock(m_tasksLock);
    for (auto& t : m_tasks)
        if (t->m_state && !t->m_printed) {
            t->m_printed = true;
            Terminal::Get().RawWrite(Stream::Err, RenderDone(*t));
        }
}

void Progress::Redraw() {
    if (!m_live)
        return;
    FlushFinished();
    std::lock_guard lock(m_tasksLock);
    u32 width = std::max(40u, Terminal::Get().Width()) - 1;
    u32 labelWidth = 0;
    for (auto& t : m_tasks)
        if (!t->m_state)
            labelWidth = std::max(labelWidth, DisplayWidth(t->m_label));
    std::string out;
    u32 lines = 0;
    for (auto& t : m_tasks) {
        if (t->m_state)
            continue;
        out += RenderLine(*t, width, labelWidth);
        out += '\n';
        ++lines;
    }
    Terminal::Get().RawWrite(Stream::Err, out);
    std::fflush(stderr);
    m_drawn = lines;
}

std::string Progress::RenderLine(const Task& t, u32 width, u32 labelWidth) const {
    bool uni = Terminal::Get().Unicode();
    u64 cur = t.m_current.load(std::memory_order_relaxed);
    u64 total = t.m_total.load(std::memory_order_relaxed);
    double elapsed = std::chrono::duration<double>(Task::Clock::now() - t.m_start).count();
    double rate = elapsed > 0.05 ? double(cur) / elapsed : 0;
    const char* spin = uni ? SpinnerUnicode[m_frame % std::size(SpinnerUnicode)]
                           : SpinnerAscii[m_frame % std::size(SpinnerAscii)];
    std::string label = t.m_label;
    label.append(labelWidth - DisplayWidth(label), ' ');
    std::string head = PaintErr(Theme::Accent, spin) + " " + PaintErr(Style::Attr(Style::Bold), label) + " ";
    std::string tail;
    std::string unit = t.m_unit.empty() ? "" : " " + t.m_unit;
    if (total) {
        double frac = std::min(1.0, double(cur) / double(total));
        std::string stats = std::format(" {:>3.0f}%", frac * 100);
        std::string counts = std::format("  {}/{}{}", FormatCount(cur), FormatCount(total), unit);
        std::string speed = rate > 0 ? std::format("  {}/s", FormatRate(rate)) : "";
        std::string eta = rate > 0 && cur < total ? std::format("  eta {}", FormatDuration(double(total - cur) / rate))
                                                  : "";
        u32 fixed = DisplayWidth(head) + u32(stats.size() + counts.size() + speed.size() + eta.size());
        u32 barWidth = width > fixed + 10 ? std::min(40u, width - fixed) : 10;
        u32 eighths = u32(frac * barWidth * 8);
        std::string bar, empty;
        if (uni) {
            for (u32 i = 0; i < eighths / 8; ++i)
                bar += "█";
            bar += Eighths[eighths % 8];
            for (u32 i = eighths / 8 + (eighths % 8 ? 1 : 0); i < barWidth; ++i)
                empty += "─";
        } else {
            bar.assign(eighths / 8, '#');
            empty.assign(barWidth - eighths / 8, '.');
        }
        tail = PaintErr(Theme::Bar, bar) + PaintErr(Theme::BarEmpty, empty) + PaintErr(Theme::Number, stats) +
               PaintErr(Theme::Muted, counts + speed + eta);
    } else {
        std::string counts = cur ? std::format("{}{}", FormatCount(cur), unit) : "";
        std::string speed = rate > 0 && cur ? std::format("  {}/s", FormatRate(rate)) : "";
        tail = PaintErr(Theme::Number, counts) + PaintErr(Theme::Muted, speed);
    }
    std::string line = head + tail;
    if (!t.m_message.empty()) {
        u32 used = DisplayWidth(line);
        if (used + 4 < width)
            line += PaintErr(Theme::Muted, "  " + Truncate(t.m_message, width - used - 2));
    }
    return line;
}

std::string Progress::RenderDone(const Task& t) const {
    bool uni = Terminal::Get().Unicode();
    bool ok = t.m_state == 1;
    double secs = std::chrono::duration<double>(t.m_end - t.m_start).count();
    std::string mark = ok ? (uni ? "✓" : "ok") : (uni ? "✗" : "!!");
    std::string out = PaintErr(ok ? Theme::Success : Theme::Error, mark) + " " +
                      PaintErr(Style::Attr(Style::Bold), t.m_label);
    std::string detail = t.m_summary;
    if (detail.empty() && t.m_current)
        detail = std::format("{}{}", FormatCount(t.m_current), t.m_unit.empty() ? "" : " " + t.m_unit);
    if (!detail.empty())
        out += "  " + detail;
    out += PaintErr(Theme::Muted, std::format("  {}", FormatDuration(secs)));
    return out + "\n";
}

void Status(std::string_view verb, std::string_view message, Style style) {
    std::string v(verb);
    if (v.size() < 12)
        v.insert(0, 12 - v.size(), ' ');
    Err(PaintErr(style | Style::Bold, v) + " " + std::string(message) + "\n");
}

Table::Table(std::vector<std::string> headers, std::vector<Align> align)
    : m_headers(std::move(headers)), m_align(std::move(align)) {
    m_align.resize(m_headers.size(), Align::Left);
}

void Table::Row(std::vector<std::string> cells) {
    cells.resize(m_headers.size());
    m_rows.push_back(std::move(cells));
}

void Table::Print(Stream s) const {
    std::vector<u32> widths(m_headers.size());
    for (usize c = 0; c < m_headers.size(); ++c) {
        widths[c] = DisplayWidth(m_headers[c]);
        for (const auto& r : m_rows)
            widths[c] = std::max(widths[c], DisplayWidth(r[c]));
    }
    bool uni = Terminal::Get().Unicode();
    std::string sep = Paint(s, Theme::Muted, uni ? " │ " : " | ");
    auto cell = [&](const std::string& text, usize c) {
        u32 pad = widths[c] - DisplayWidth(text);
        return m_align[c] == Align::Right ? std::string(pad, ' ') + text : text + std::string(pad, ' ');
    };
    std::string out;
    for (usize c = 0; c < m_headers.size(); ++c) {
        if (c)
            out += sep;
        out += Paint(s, Theme::Heading, cell(m_headers[c], c));
    }
    out += '\n';
    for (usize c = 0; c < m_headers.size(); ++c) {
        if (c)
            out += Paint(s, Theme::Muted, uni ? "─┼─" : "-+-");
        std::string line;
        for (u32 k = 0; k < widths[c]; ++k)
            line += uni ? "─" : "-";
        out += Paint(s, Theme::Muted, line);
    }
    out += '\n';
    for (const auto& r : m_rows) {
        for (usize c = 0; c < r.size(); ++c) {
            if (c)
                out += sep;
            out += cell(r[c], c);
        }
        out += '\n';
    }
    Terminal::Get().Write(s, out);
}

} // namespace Rift::Cli

#pragma once

#include "Rift/Cli/Style.h"

#include <atomic>
#include <string>
#include <string_view>

namespace Rift::Cli {

enum class Severity : u8 { Error, Warning, Note, Help };

struct Location {
    std::string_view file;
    u32 line = 0;
    std::string_view context;
};

class Diagnostics {
public:
    static Diagnostics& Get();

    void Report(Severity sev, std::string_view message, const Location& loc = {});
    void Error(std::string_view m, const Location& loc = {}) { Report(Severity::Error, m, loc); }
    void Warning(std::string_view m, const Location& loc = {}) { Report(Severity::Warning, m, loc); }
    void Note(std::string_view m, const Location& loc = {}) { Report(Severity::Note, m, loc); }
    void Help(std::string_view m) { Report(Severity::Help, m); }

    u32 Errors() const { return m_errors; }
    u32 Warnings() const { return m_warnings; }
    void SetWarningLimit(u32 n) { m_limit = n; }
    void Summary();

private:
    std::atomic<u32> m_errors = 0;
    std::atomic<u32> m_warnings = 0;
    std::atomic<u32> m_suppressed = 0;
    u32 m_limit = 50;
};

} // namespace Rift::Cli

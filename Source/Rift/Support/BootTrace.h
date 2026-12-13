#pragma once

namespace Rift {

// With RIFT_BOOT_TRACE set, prints the milliseconds since the first mark and the mark's name to stderr.
void BootMark(const char* what);

// Times a phase that recurs (class loading) for the marks: only the outermost of nested scopes counts.
class BootTimer {
public:
    BootTimer();
    ~BootTimer();

private:
    double m_start;
};

} // namespace Rift

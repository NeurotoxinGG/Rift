#include "Rift/Cli/Diagnostics.h"

namespace Rift::Cli {

Diagnostics& Diagnostics::Get() {
    static Diagnostics d;
    return d;
}

void Diagnostics::Report(Severity sev, std::string_view message, const Location& loc) {
    if (sev == Severity::Error)
        ++m_errors;
    else if (sev == Severity::Warning && ++m_warnings > m_limit) {
        ++m_suppressed;
        return;
    }
    static constexpr const char* labels[] = {"error", "warning", "note", "help"};
    static constexpr Style styles[] = {Theme::Error, Theme::Warning, Theme::Note, Theme::Success};
    std::string out = PaintErr(styles[u8(sev)], labels[u8(sev)]);
    out += PaintErr(Style::Attr(Style::Bold), ": ");
    out += PaintErr(Style::Attr(Style::Bold), message);
    out += '\n';
    if (!loc.file.empty()) {
        out += PaintErr(Theme::Muted, "  --> ");
        out += PaintErr(Theme::Path, loc.file);
        if (loc.line)
            out += PaintErr(Theme::Muted, std::format(":{}", loc.line));
        out += '\n';
    }
    if (!loc.context.empty()) {
        out += PaintErr(Theme::Muted, "   | ");
        out += loc.context;
        out += '\n';
    }
    Err(out);
}

void Diagnostics::Summary() {
    if (m_suppressed)
        Err(PaintErr(Theme::Muted, std::format("  ... {} more warnings suppressed\n", FormatCount(m_suppressed))));
    if (!m_errors && !m_warnings)
        return;
    std::string out;
    if (m_errors)
        out += PaintErr(Theme::Error, std::format("{} error{}", FormatCount(m_errors), m_errors == 1 ? "" : "s"));
    if (m_errors && m_warnings)
        out += PaintErr(Theme::Muted, ", ");
    if (m_warnings)
        out += PaintErr(Theme::Warning,
                        std::format("{} warning{}", FormatCount(m_warnings), m_warnings == 1 ? "" : "s"));
    Err(out + "\n");
}

} // namespace Rift::Cli

#include "Rift/Cli/Style.h"

#include <cmath>

namespace Rift::Cli {

namespace {

u8 To256(Rgb c) {
    auto level = [](u8 v) { return v < 48 ? 0 : v < 115 ? 1 : (v - 35) / 40; };
    u8 r = u8(level(c.r)), g = u8(level(c.g)), b = u8(level(c.b));
    if (r == g && g == b) {
        u32 avg = (u32(c.r) + c.g + c.b) / 3;
        if (avg > 8 && avg < 238)
            return u8(232 + (avg - 8) / 10);
    }
    return u8(16 + 36 * r + 6 * g + b);
}

} // namespace

std::string Paint(Stream s, Style style, std::string_view text) {
    Terminal& t = Terminal::Get();
    if (!t.Colors(s) || (!style.hasFg && !style.attrs))
        return std::string(text);
    std::string out = "\x1b[";
    bool first = true;
    auto add = [&](std::string_view code) {
        if (!first)
            out += ';';
        out += code;
        first = false;
    };
    if (style.attrs & Style::Bold)
        add("1");
    if (style.attrs & Style::Dim)
        add("2");
    if (style.attrs & Style::Italic)
        add("3");
    if (style.attrs & Style::Underline)
        add("4");
    if (style.hasFg) {
        if (t.Depth() == ColorDepth::TrueColor)
            add(std::format("38;2;{};{};{}", style.fg.r, style.fg.g, style.fg.b));
        else
            add(std::format("38;5;{}", To256(style.fg)));
    }
    out += 'm';
    out += text;
    out += "\x1b[0m";
    return out;
}

u32 DisplayWidth(std::string_view text) {
    u32 width = 0;
    for (usize i = 0; i < text.size();) {
        u8 c = u8(text[i]);
        if (c == 0x1b && i + 1 < text.size() && text[i + 1] == '[') {
            i += 2;
            while (i < text.size() && !(text[i] >= 0x40 && text[i] <= 0x7e))
                ++i;
            ++i;
            continue;
        }
        if (c < 0x80)
            i += 1;
        else if (c < 0xe0)
            i += 2;
        else if (c < 0xf0)
            i += 3;
        else
            i += 4;
        ++width;
    }
    return width;
}

std::string FormatCount(u64 n) {
    std::string digits = std::to_string(n);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3);
    for (usize i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0)
            out += ',';
        out += digits[i];
    }
    return out;
}

std::string FormatBytes(u64 bytes) {
    static constexpr const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(bytes);
    u32 u = 0;
    while (v >= 1024 && u < 4)
        v /= 1024, ++u;
    return u == 0 ? std::format("{} B", bytes) : std::format("{:.1f} {}", v, units[u]);
}

std::string FormatDuration(double seconds) {
    if (seconds < 0.001)
        return std::format("{:.0f}µs", seconds * 1e6);
    if (seconds < 1)
        return std::format("{:.0f}ms", seconds * 1e3);
    if (seconds < 60)
        return std::format("{:.2f}s", seconds);
    u32 total = u32(seconds);
    if (total < 3600)
        return std::format("{}m{:02}s", total / 60, total % 60);
    return std::format("{}h{:02}m", total / 3600, total / 60 % 60);
}

std::string FormatRate(double perSecond) {
    if (perSecond >= 1e6)
        return std::format("{:.1f}M", perSecond / 1e6);
    if (perSecond >= 1e4)
        return std::format("{:.0f}k", perSecond / 1e3);
    if (perSecond >= 1e3)
        return std::format("{:.1f}k", perSecond / 1e3);
    return std::format("{:.0f}", perSecond);
}

} // namespace Rift::Cli

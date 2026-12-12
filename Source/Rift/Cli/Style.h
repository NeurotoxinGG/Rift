#pragma once

#include "Rift/Cli/Terminal.h"

#include <format>
#include <string>
#include <string_view>

namespace Rift::Cli {

struct Rgb {
    u8 r, g, b;
};

struct Style {
    enum : u8 { Bold = 1, Dim = 2, Italic = 4, Underline = 8 };

    Rgb fg{};
    bool hasFg = false;
    u8 attrs = 0;

    static constexpr Style Fg(u8 r, u8 g, u8 b, u8 attrs = 0) { return {{r, g, b}, true, attrs}; }
    static constexpr Style Attr(u8 attrs) { return {{}, false, attrs}; }
    constexpr Style operator|(u8 extra) const { return {fg, hasFg, u8(attrs | extra)}; }
};

namespace Theme {
inline constexpr Style Error = Style::Fg(0xf0, 0x5d, 0x5e, Style::Bold);
inline constexpr Style Warning = Style::Fg(0xf5, 0xc2, 0x42, Style::Bold);
inline constexpr Style Note = Style::Fg(0x6c, 0xb6, 0xff, Style::Bold);
inline constexpr Style Success = Style::Fg(0x5f, 0xd7, 0x87, Style::Bold);
inline constexpr Style Accent = Style::Fg(0xc3, 0x8b, 0xff);
inline constexpr Style Heading = Style::Fg(0xff, 0xff, 0xff, Style::Bold);
inline constexpr Style Muted = Style::Fg(0x8a, 0x8f, 0x98);
inline constexpr Style Path = Style::Fg(0x7d, 0xcf, 0xd8);
inline constexpr Style Number = Style::Fg(0xf0, 0xa8, 0x6c);
inline constexpr Style Option = Style::Fg(0x6c, 0xb6, 0xff);
inline constexpr Style Bar = Style::Fg(0xc3, 0x8b, 0xff);
inline constexpr Style BarEmpty = Style::Fg(0x3a, 0x3f, 0x4b);
} // namespace Theme

std::string Paint(Stream s, Style style, std::string_view text);
inline std::string PaintErr(Style style, std::string_view text) { return Paint(Stream::Err, style, text); }
inline std::string PaintOut(Style style, std::string_view text) { return Paint(Stream::Out, style, text); }

// Display width of UTF-8 text, ignoring ANSI escape sequences.
u32 DisplayWidth(std::string_view text);

std::string FormatCount(u64 n);
std::string FormatBytes(u64 bytes);
std::string FormatDuration(double seconds);
std::string FormatRate(double perSecond);

} // namespace Rift::Cli

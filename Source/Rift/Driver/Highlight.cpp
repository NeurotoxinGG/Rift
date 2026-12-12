#include "Rift/Driver/Highlight.h"

#include "Rift/Cli/Style.h"

#include <cctype>

namespace Rift::Driver {

namespace {

using namespace Cli;

constexpr Style ValueStyle = Style::Fg(0xe5, 0xc0, 0x7b);
constexpr Style BlockStyle = Style::Fg(0x61, 0xaf, 0xef, Style::Bold);
constexpr Style OpStyle = Style::Fg(0xc6, 0x78, 0xdd);
constexpr Style TermStyle = Style::Fg(0xe0, 0x6c, 0x75, Style::Bold);
constexpr Style TypeStyle = Style::Fg(0x56, 0xb6, 0xc2);
constexpr Style StringStyle = Style::Fg(0x98, 0xc3, 0x79);

bool IsTypeName(std::string_view w) {
    for (std::string_view t : {"void", "bool", "i8", "u16", "i16", "i32", "i64", "f32", "f64", "ref"})
        if (w == t)
            return true;
    return false;
}

bool IsTerminatorName(std::string_view w) {
    for (std::string_view t : {"Jump", "Branch", "Switch", "TryJump", "Return", "Throw", "Unreachable"})
        if (w == t)
            return true;
    return false;
}

void Line(std::string& out, std::string_view line) {
    if (line.starts_with("method ")) {
        out += PaintOut(Theme::Heading, line);
        return;
    }
    usize comment = std::string_view::npos;
    bool inString = false;
    for (usize i = 0; i < line.size(); ++i) {
        if (line[i] == '"')
            inString = !inString;
        else if (line[i] == ';' && !inString && (i == 0 || line[i - 1] == ' ')) {
            comment = i;
            break;
        }
    }
    std::string_view code = line.substr(0, comment);
    bool seenOp = false;
    for (usize i = 0; i < code.size();) {
        char c = code[i];
        if (c == '"') {
            usize end = code.find('"', i + 1);
            end = end == std::string_view::npos ? code.size() : end + 1;
            out += PaintOut(StringStyle, code.substr(i, end - i));
            i = end;
            continue;
        }
        if (std::isalnum(u8(c)) || c == '_' || c == '@' || c == '-' || c == '/' || c == '$' || c == '<' ||
            c == '[' || c == '.' || c == '(' && i > 0 && std::isalpha(u8(code[i - 1]))) {
            usize j = i;
            while (j < code.size() && code[j] != ' ' && code[j] != ',' && code[j] != ':' &&
                   !(code[j] == '(' && j > i && (code[i] == 'b')) && code[j] != ')' && code[j] != '=')
                ++j;
            if (j == i)
                j = i + 1;
            std::string_view w = code.substr(i, j - i);
            bool digitsAfter = w.size() > 1 && std::isdigit(u8(w[1]));
            if ((w[0] == 'v') && digitsAfter)
                out += PaintOut(ValueStyle, w);
            else if (w[0] == 'b' && digitsAfter)
                out += PaintOut(BlockStyle, w);
            else if (w[0] == '@')
                out += PaintOut(Theme::Muted, w);
            else if (IsTypeName(w))
                out += PaintOut(TypeStyle, w);
            else if (!seenOp && std::isupper(u8(w[0]))) {
                out += PaintOut(IsTerminatorName(w) ? TermStyle : OpStyle, w);
                seenOp = true;
            } else if (std::isdigit(u8(w[0])) || (w[0] == '-' && w.size() > 1))
                out += PaintOut(Theme::Number, w);
            else
                out += PaintOut(Theme::Path, w);
            i = j;
            continue;
        }
        out += c;
        ++i;
    }
    if (comment != std::string_view::npos)
        out += PaintOut(Theme::Muted, line.substr(comment));
}

} // namespace

std::string HighlightHir(std::string_view text) {
    std::string out;
    out.reserve(text.size() * 2);
    while (!text.empty()) {
        usize nl = text.find('\n');
        Line(out, text.substr(0, nl));
        out += '\n';
        if (nl == std::string_view::npos)
            break;
        text.remove_prefix(nl + 1);
    }
    return out;
}

} // namespace Rift::Driver

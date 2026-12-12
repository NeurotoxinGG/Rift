#include "Rift/Cli/Terminal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

namespace Rift::Cli {

namespace {

bool EnvSet(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::strcmp(v, "0") != 0;
}

#ifdef _WIN32
bool IsMinttyPipe(HANDLE h) {
    if (GetFileType(h) != FILE_TYPE_PIPE)
        return false;
    char buf[sizeof(FILE_NAME_INFO) + MAX_PATH * sizeof(WCHAR)] = {};
    auto* info = reinterpret_cast<FILE_NAME_INFO*>(buf);
    if (!GetFileInformationByHandleEx(h, FileNameInfo, info, sizeof(buf) - sizeof(WCHAR)))
        return false;
    std::wstring_view name(info->FileName, info->FileNameLength / sizeof(WCHAR));
    return (name.find(L"msys-") != std::wstring_view::npos || name.find(L"cygwin-") != std::wstring_view::npos) &&
           name.find(L"-pty") != std::wstring_view::npos;
}

bool DetectTty(DWORD which) {
    HANDLE h = GetStdHandle(which);
    if (h == INVALID_HANDLE_VALUE || !h)
        return false;
    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
        return true;
    }
    return IsMinttyPipe(h);
}
#endif

} // namespace

Terminal& Terminal::Get() {
    static Terminal t;
    return t;
}

void Terminal::Init(ColorMode mode) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    m_outTty = DetectTty(STD_OUTPUT_HANDLE);
    m_errTty = DetectTty(STD_ERROR_HANDLE);
#else
    m_outTty = isatty(1);
    m_errTty = isatty(2);
#endif
    const char* term = std::getenv("TERM");
    bool dumb = term && std::strcmp(term, "dumb") == 0;
    bool force = EnvSet("FORCE_COLOR") || EnvSet("CLICOLOR_FORCE");
    bool disable = std::getenv("NO_COLOR") != nullptr;
    auto decide = [&](bool tty) {
        if (mode == ColorMode::Always)
            return true;
        if (mode == ColorMode::Never)
            return false;
        if (force)
            return true;
        return tty && !dumb && !disable;
    };
    m_outColor = decide(m_outTty);
    m_errColor = decide(m_errTty);
    const char* colorterm = std::getenv("COLORTERM");
    if (!m_outColor && !m_errColor)
        m_depth = ColorDepth::None;
    else if (colorterm && (std::strstr(colorterm, "truecolor") || std::strstr(colorterm, "24bit")))
        m_depth = ColorDepth::TrueColor;
    else if (std::getenv("WT_SESSION") || (term && std::strstr(term, "256")))
        m_depth = ColorDepth::TrueColor;
    else
        m_depth = ColorDepth::Ansi256;
#ifdef _WIN32
    m_unicode = std::getenv("WT_SESSION") || std::getenv("TERM_PROGRAM") || term || m_outTty || m_errTty;
#endif
    if (dumb)
        m_unicode = false;
}

u32 Terminal::Width() const {
    if (const char* c = std::getenv("COLUMNS"))
        if (int n = std::atoi(c); n > 20)
            return u32(n);
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &info))
        return u32(info.srWindow.Right - info.srWindow.Left + 1);
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info))
        return u32(info.srWindow.Right - info.srWindow.Left + 1);
#endif
    return 100;
}

void Terminal::RawWrite(Stream s, std::string_view text) {
    std::FILE* f = s == Stream::Out ? stdout : stderr;
    std::fwrite(text.data(), 1, text.size(), f);
}

void Terminal::Write(Stream s, std::string_view text) {
    std::lock_guard lock(m_lock);
    if (s == Stream::Out && !m_live) {
        m_outBuffer.append(text);
        if (m_outBuffer.size() > 64 * 1024)
            Flush();
        return;
    }
    if (m_live) {
        m_live->Clear();
        if (!m_outBuffer.empty()) {
            RawWrite(Stream::Out, m_outBuffer);
            m_outBuffer.clear();
            std::fflush(stdout);
        }
        RawWrite(s, text);
        std::fflush(s == Stream::Out ? stdout : stderr);
        m_live->Redraw();
        return;
    }
    RawWrite(s, text);
}

void Terminal::Flush() {
    std::lock_guard lock(m_lock);
    if (!m_outBuffer.empty()) {
        RawWrite(Stream::Out, m_outBuffer);
        m_outBuffer.clear();
    }
    std::fflush(stdout);
    std::fflush(stderr);
}

void Terminal::Attach(LiveRegion* region) {
    std::lock_guard lock(m_lock);
    Flush();
    m_live = region;
}

void Terminal::Detach(LiveRegion* region) {
    std::lock_guard lock(m_lock);
    if (m_live == region)
        m_live = nullptr;
}

} // namespace Rift::Cli

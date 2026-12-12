#pragma once

#include "Rift/Support/Types.h"

#include <mutex>
#include <string>
#include <string_view>

namespace Rift::Cli {

enum class ColorMode : u8 { Auto, Always, Never };
enum class ColorDepth : u8 { None, Basic, Ansi256, TrueColor };
enum class Stream : u8 { Out, Err };

class LiveRegion;

class Terminal {
public:
    static Terminal& Get();

    void Init(ColorMode mode);

    bool IsTty(Stream s) const { return s == Stream::Out ? m_outTty : m_errTty; }
    bool Colors(Stream s) const { return s == Stream::Out ? m_outColor : m_errColor; }
    ColorDepth Depth() const { return m_depth; }
    bool Unicode() const { return m_unicode; }
    u32 Width() const;

    void Write(Stream s, std::string_view text);
    void Flush();

    // A live region (progress bars) owns the bottom lines of stderr; writes are routed around it.
    void Attach(LiveRegion* region);
    void Detach(LiveRegion* region);
    std::recursive_mutex& Lock() { return m_lock; }
    void RawWrite(Stream s, std::string_view text);

private:
    Terminal() = default;

    bool m_outTty = false;
    bool m_errTty = false;
    bool m_outColor = false;
    bool m_errColor = false;
    bool m_unicode = true;
    ColorDepth m_depth = ColorDepth::None;
    LiveRegion* m_live = nullptr;
    std::recursive_mutex m_lock;
    std::string m_outBuffer;
};

class LiveRegion {
public:
    virtual ~LiveRegion() = default;
    virtual void Clear() = 0;
    virtual void Redraw() = 0;
};

inline void Out(std::string_view s) { Terminal::Get().Write(Stream::Out, s); }
inline void Err(std::string_view s) { Terminal::Get().Write(Stream::Err, s); }

} // namespace Rift::Cli

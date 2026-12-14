#pragma once
#include <cstdlib>
namespace Diag {
enum class SwitchMode { Off, On, Ab };
// Host stub: honours NAME=0 / NAME=1 / NAME=ab like the real switch reader.
inline SwitchMode ReadSwitch(const char* name, SwitchMode d) {
    const char* v = std::getenv(name);
    if (!v) return d;
    if (v[0] == '0') return SwitchMode::Off;
    if (v[0] == 'a') return SwitchMode::Ab;
    return SwitchMode::On;
}
inline bool AbArmOn() { return false; }
inline void NoteGuestWrite() {}
} // namespace Diag

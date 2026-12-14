#include <cstdio>
#include <cstdlib>
#include "common/logging/log.h"
void assert_fail_impl() { std::puts("assert"); std::abort(); }
[[noreturn]] void unreachable_impl() { std::puts("unreachable"); std::abort(); }
namespace Common::Log {
void VLog(Class, Level, const char*, int, const char*, fmt::string_view f, fmt::format_args a) {
    std::puts(fmt::vformat(f, a).c_str());
}
}

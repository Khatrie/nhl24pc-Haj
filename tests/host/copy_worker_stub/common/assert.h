#pragma once
#include <cstdlib>
#define ASSERT_MSG(c, ...) do { if (!(c)) std::abort(); } while (0)
#define ASSERT(c) do { if (!(c)) std::abort(); } while (0)

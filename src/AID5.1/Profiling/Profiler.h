#pragma once

#include "../ThirdParty/tracy/public/tracy/Tracy.hpp"

inline void NameProfileThread(const char* name) {
#ifdef TRACY_ENABLE
    tracy::SetThreadName(name);
#else
    (void)name;
#endif
}

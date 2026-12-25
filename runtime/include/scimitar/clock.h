// The guest clock (rdtsc in runtime.h) standing still, for test_console.cpp.
#pragma once

namespace scimitar {

// Stands the clock still, and lets it go on from there; the sound output is
// silent and asks the guest for nothing meanwhile.
void set_clock_stopped(bool stopped);
bool clock_stopped();

}  // namespace scimitar

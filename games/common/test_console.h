// The hook for test_console.cpp, which only test builds contain.
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace scimitar {
struct Context;
}

namespace shell {

struct TestConsole {
    void (*tick)(scimitar::Context& c, uint64_t frame) = nullptr;  // the main thread, before it reads the pad
    std::vector<std::string> held;                                 // controls held (the main thread's)
    std::mutex lock;
    std::string shot;  // the file for the next presented frame; empty once written
};
extern TestConsole* g_test_console;  // null without one

}  // namespace shell

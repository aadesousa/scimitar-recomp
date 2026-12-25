// A console for driving the game in tests: compiled into test builds only, never
// into the app. With SCIMITAR_CONSOLE=port the game stands still (its clock and
// sound too) unless a command runs it. One client at a time on 127.0.0.1, a
// command per line, a reply line each:
//   step N [control...]     run N frames with the pad's controls held (SCIMITAR_PAD's names)
//   shot FILE               the next presented frame, as a PPM; with the next step
//   call FN [arg...]        call a guest function (symbol or 0xaddress) as the next frame begins: eax
//   read ADDR N             N bytes, in hex
//   write ADDR HEX          bytes
//   alloc N               zeroed guest memory
//   scan WORD [WORD...]   where the words occur, aligned (objects by vtable)
//   sym NAME                its address
//   quit
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

#include "game.h"
#include "scimitar/guest_heap.h"
#include "scimitar/guest_memory.h"
#include "scimitar/image_loader.h"
#include "scimitar/clock.h"
#include "scimitar/runtime.h"
#include "test_console.h"

#include <csignal>
#include <execinfo.h>
#include <unistd.h>

namespace {
// Where the game died: the fault address and the native stack, whose names are
// those of the translated functions.
void on_crash(int sig, siginfo_t* si, void*) {
    char b[96];
    int n = std::snprintf(b, sizeof b, "CRASH: signal %d at %p\n", sig, si->si_addr);
    write(2, b, (size_t)n);
    void* f[64];
    backtrace_symbols_fd(f, backtrace(f, 64), 2);
    signal(sig, SIG_DFL);
    raise(sig);
}
struct CrashReport {
    CrashReport() {
        struct sigaction a {};
        a.sa_sigaction = on_crash;
        a.sa_flags = SA_SIGINFO;
        for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE}) sigaction(s, &a, nullptr);
    }
} g_crash_report;
}  // namespace

namespace shell {
namespace {

using namespace scimitar;

int g_client = -1, g_server = -1;
std::string g_in;
bool g_running = false;
uint64_t g_until = 0;

void reply(const std::string& s) {
    const std::string line = s + "\n";
    if (g_client >= 0) (void)!::write(g_client, line.data(), line.size());
}

std::string next_line() {
    for (;;) {
        const size_t n = g_in.find('\n');
        if (g_client >= 0 && n != std::string::npos) {
            const std::string line = g_in.substr(0, n);
            g_in.erase(0, n + 1);
            return line;
        }
        if (g_client < 0) {
            g_in.clear();
            g_client = accept(g_server, nullptr, nullptr);
            const int on = 1;
            setsockopt(g_client, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
            continue;
        }
        char b[65536];
        const ssize_t got = ::read(g_client, b, sizeof b);
        if (got <= 0) close(g_client), g_client = -1;
        else g_in.append(b, (size_t)got);
    }
}

uint32_t value(const std::string& s) {
    if (s.empty()) return 0;
    if (s[0] == '_') return guest_symbol(s.c_str());
    if (s.find('.') != std::string::npos) {
        const float f = std::strtof(s.c_str(), nullptr);
        uint32_t u;
        std::memcpy(&u, &f, 4);
        return u;
    }
    return (uint32_t)std::strtoll(s.c_str(), nullptr, 0);
}

// A call into the game, made by the engine's thread as its frame begins
// (EngineLoop::BeginEngineFrame), where the engine runs its own queued commands
// and no worker updates the world: from the main thread it would race them.
struct Call {
    uint32_t fn = 0, eax = 0;
    std::vector<uint32_t> args;
    std::atomic<int> state{0};  // 1 asked, 2 made
} g_call;
GuestFn g_begin_frame;

void begin_frame(Context& c) {
    if (g_call.state == 1) {
        const Context saved = c;
        const uint32_t n = (uint32_t)g_call.args.size();
        c.esp = (c.esp - 4 * n - 64) & ~15u;
        for (uint32_t k = 0; k < n; k++) c.mem->write<uint32_t>(c.esp + 4 * k, g_call.args[k]);
        c.esp -= 4;
        c.mem->write<uint32_t>(c.esp, 0xfffffff0);
        find_function(g_call.fn)->fn(c);
        g_call.eax = c.eax;
        c = saved;
        g_call.state = 2;
    }
    g_begin_frame(c);
}

// One command; true once it lets the game run.
bool command(Context& c, TestConsole& t, const std::string& line, uint64_t frame) {
    std::istringstream in(line);
    std::string op, w;
    in >> op;
    std::vector<std::string> a;
    while (in >> w) a.push_back(w);
    char b[128];
    if (op == "step" && !a.empty()) {
        g_until = frame + std::strtoull(a[0].c_str(), nullptr, 0);
        t.held.assign(a.begin() + 1, a.end());
        return true;
    }
    if (op == "shot" && !a.empty()) {
        std::lock_guard<std::mutex> l(t.lock);
        t.shot = a[0];
        reply("ok");
    } else if (op == "call" && !a.empty()) {
        const uint32_t fn = value(a[0]);
        if (!find_function(fn)) return reply("error: not a function"), false;
        g_call.fn = fn;
        g_call.args.clear();
        for (size_t k = 1; k < a.size(); k++) g_call.args.push_back(value(a[k]));
        g_call.state = 1;
        return true;  // the game runs until the engine thread has made it
    } else if (op == "read" && a.size() == 2) {
        const uint32_t p = value(a[0]), n = value(a[1]);
        bool there = false;  // else reading it would end the game
        for (const auto& [start, len] : c.mem->committed())
            if (p >= start && (uint64_t)p + n <= (uint64_t)start + len) there = true;
        if (!there) return reply("error: nothing there"), false;
        std::string s;
        for (uint32_t k = 0; k < n; k++) std::snprintf(b, 3, "%02x", c.mem->read<uint8_t>(p + k)), s += b;
        reply(s);
    } else if (op == "write" && a.size() == 2) {
        const uint32_t p = value(a[0]);
        for (size_t k = 0; k + 1 < a[1].size(); k += 2)
            c.mem->write<uint8_t>(p + (uint32_t)k / 2, (uint8_t)std::strtoul(a[1].substr(k, 2).c_str(), nullptr, 16));
        reply("ok");
    } else if (op == "sym" && !a.empty()) {
        std::snprintf(b, sizeof b, "0x%08x", guest_symbol(a[0].c_str()));
        reply(b);
    } else if (op == "scan" && !a.empty()) {
        std::string s;
        std::vector<uint32_t> want;
        for (const std::string& x : a) want.push_back(value(x));
        for (const auto& [start, len] : c.mem->committed()) {
            const uint8_t* p = c.mem->ptr(start);
            for (uint64_t k = 0; k + 4 <= len; k += 4) {
                uint32_t v;
                std::memcpy(&v, p + k, 4);
                for (uint32_t x : want)
                    if (v == x) std::snprintf(b, sizeof b, "%x:%x ", start + (uint32_t)k, v), s += b;
            }
        }
        reply(s.empty() ? "none" : s);
    } else if (op == "alloc" && !a.empty()) {
        const uint32_t n = value(a[0]), p = heap::alloc(*c.mem, n);
        for (uint32_t k = 0; k < n; k++) c.mem->write<uint8_t>(p + k, 0);
        std::snprintf(b, sizeof b, "0x%08x", p);
        reply(b);
    } else if (op == "quit") {
        reply("bye");
        std::_Exit(0);
    } else {
        reply("error: what?");
    }
    return false;
}

TestConsole g_console;

void tick(Context& c, uint64_t frame) {
    TestConsole& t = g_console;
    if (g_server < 0) {
        const int port = std::atoi(std::getenv("SCIMITAR_CONSOLE"));
        g_server = socket(AF_INET, SOCK_STREAM, 0);
        const int on = 1;
        setsockopt(g_server, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        sockaddr_in at{};
        at.sin_family = AF_INET, at.sin_port = htons((uint16_t)port), at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(g_server, (sockaddr*)&at, sizeof at) || listen(g_server, 1)) {
            game::log("console: port %d: %s\n", port, std::strerror(errno));
            std::_Exit(1);
        }
        auto* entry = const_cast<FuncEntry*>(find_function(guest_symbol("__ZN8scimitar10EngineLoop16BeginEngineFrameEv")));
        g_begin_frame = entry->fn;
        entry->fn = begin_frame;
        game::log("console: waiting on port %d\n", port);
    }
    if (g_call.state == 1) return;
    if (g_call.state == 2) {
        char b[16];
        std::snprintf(b, sizeof b, "0x%08x", g_call.eax);
        g_call.state = 0;
        g_running = false;
        reply(b);
    }
    if (g_running) {
        {
            std::lock_guard<std::mutex> l(t.lock);
            if (frame < g_until || !t.shot.empty()) return;
        }
        g_running = false;
        t.held.clear();
        reply("frame " + std::to_string(frame));
    }
    set_clock_stopped(true);
    while (!command(c, t, next_line(), frame)) {}
    set_clock_stopped(false);
    g_running = true;
}

[[maybe_unused]] const bool g_installed = [] {
    if (std::getenv("SCIMITAR_CONSOLE")) g_console.tick = tick, g_test_console = &g_console;
    return true;
}();

}  // namespace
}  // namespace shell

// Brotherhood's vibration (iOS plays it on the phone, haptics_ios.mm).
//
// The game rumbles in two ways. A few places call Pad::Rumble, which
// shell_common.mm reads from the pad. Everything else is in the sound banks:
// about 170 motion effects (played by the same events as the sounds) and some
// 250 sounds that also feed the motion bus. Wwise (2010.1) mixes those and
// hands them to a motion device, of which the Mac release has none, nor the
// plug-in that generates the effects, so none of it ever plays there.
//
// Both are here, as the game's own AK::IAkPlugin objects (vtables of host
// functions, in guest memory):
//
//   Rumble device (company 0, plug-in 406): the mixed motion of each audio
//     frame, whose peaks become the two motors' speeds.
//   Motion generator (type 5, company 0, plug-in 405): an effect's two curves,
//     one per motor, over its period; with an envelope over it or repeated.
//
// SoundWwiseManager adds the device for the player's controller while the
// game's vibration flag is on. The flag follows the launcher's switch, not the
// option in the save: the Mac release hides that option, so a save that has it
// off could not turn it on again.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#if __APPLE__
#include <TargetConditionals.h>
#endif

#include "game.h"
#include "motion.h"
#include "scimitar/guest_heap.h"
#include "scimitar/image_loader.h"
#include "scimitar/imports.h"
#include "scimitar/runtime.h"

namespace acb {
namespace {

using namespace scimitar;

constexpr uint32_t kSuccess = 1, kFail = 2, kNoMoreData = 17, kDataReady = 45;  // AKRESULT
constexpr uint32_t kCompany = 0, kGenerator = 405, kRumbleDevice = 406, kMotionSource = 5;
constexpr uint32_t kStereo = 3;  // front left and right: the heavy and the light motor
// AkAudioFormat's second word: 32-bit float, not interleaved, two channels.
constexpr uint32_t kStereoFloat = kStereo | 32u << 18 | 8u << 24 | 1u << 29 | 1u << 31;

bool tracing() {
    static const bool on = std::getenv("SCIMITAR_TRACE_RUMBLE") != nullptr;
    return on;
}
bool enabled() {
#if TARGET_OS_IPHONE
    static const bool on = [] {
        const char* v = std::getenv("SCIMITAR_VIBRATION");
        return !v || std::strcmp(v, "0") != 0;
    }();
#else
    static const bool on = tracing();
#endif
    return on;
}

// ---- what the device last received ----

struct Motors {
    float strong = 0, light = 0;
    void raise(float s, float l) { strong = std::max(strong, s), light = std::max(light, l); }
};
std::mutex g_lock;
Motors g_mixing;          // the audio thread's current frame
Motors g_last, g_unread;  // the last whole frame, and the peak since take_motion read it
bool g_fresh = false;
std::chrono::steady_clock::time_point g_at;

// ---- objects ----

// A guest object: its vtable, then nothing the game looks at.
uint32_t make_object(Context& c, uint32_t vtable) {
    const uint32_t p = heap::alloc(*c.mem, 16);
    if (p) c.mem->write<uint32_t>(p, vtable);
    return p;
}
uint32_t make_vtable(Context& c, std::initializer_list<GuestFn> fns) {
    const uint32_t t = heap::alloc(*c.mem, 4 * (uint32_t)fns.size());
    uint32_t at = t;
    for (GuestFn f : fns) c.mem->write<uint32_t>(at, register_host_function(f, "motion")), at += 4;
    return t;
}
void returns_success(Context& c) { shim_return(c, kSuccess); }
void returns_zero(Context& c) { shim_return(c, 0); }
void returns_one(Context& c) { shim_return(c, 1); }
void returns_zero_f32(Context& c) { shim_return_f32(c, 0); }
// GetPluginInfo(AkPluginInfo&): type, can work in place, asynchronous.
void plugin_info(Context& c, uint32_t type) {
    const uint32_t info = arg32(c, 1);
    c.mem->write<uint32_t>(info, type);
    c.mem->write<uint8_t>(info + 4, 1);
    c.mem->write<uint8_t>(info + 5, 0);
    shim_return(c, kSuccess);
}

// ---- the generator's parameters ----

struct Point {
    float time, value;
    uint32_t shape;  // to the next point: 9 holds the value, 4 is a line
};
struct Effect {
    float period = 0, stretch = 1, duration = 0, attack = 0, decay = 0, sustain = 0, release = 0, level_db = 0;
    uint16_t kind = 0;  // 0: the curves once per loop, 1: under the envelope, 2: for `duration`
    std::vector<Point> curve[2];

    float cycle() const { return std::max(period * stretch, 0.001f); }
    float length() const { return kind == 1 ? attack + decay + sustain + release : kind == 2 ? duration : cycle(); }
    float at(int motor, float t) const {
        const std::vector<Point>& p = curve[motor];
        if (p.empty()) return 0;
        const float x = std::fmod(t, cycle()) / (stretch > 0 ? stretch : 1);
        size_t i = 0;
        while (i + 1 < p.size() && p[i + 1].time <= x) i++;
        float v = p[i].value;
        if (p[i].shape != 9 && i + 1 < p.size() && p[i + 1].time > p[i].time)
            v += (p[i + 1].value - v) * std::clamp((x - p[i].time) / (p[i + 1].time - p[i].time), 0.0f, 1.0f);
        if (kind == 1) v *= envelope(t);
        return std::clamp(v, 0.0f, 1.0f);  // (NaN stays out: the bank's values are finite, see parse)
    }
    float envelope(float t) const {
        const float level = std::pow(10.0f, level_db / 20);
        if (t < attack) return t / attack;
        if ((t -= attack) < decay) return 1 + (level - 1) * t / decay;
        if ((t -= decay) < sustain) return level;
        t -= sustain;
        return t < release ? level * (1 - t / release) : 0;
    }
};

// The bank's block: eight floats, the kind, the number of curves, and for each
// curve its number of points and the points, all packed.
bool parse(const GuestMemory& m, uint32_t block, uint32_t size, Effect* out) {
    std::vector<uint8_t> b(std::min(size, 65536u));
    for (size_t i = 0; i < b.size(); i++) b[i] = m.read<uint8_t>(block + (uint32_t)i);
    size_t at = 0;
    const auto get = [&](void* to, size_t n) {
        if (at + n > b.size()) return false;
        std::memcpy(to, &b[at], n), at += n;
        return true;
    };
    Effect e;
    float f[8];
    uint16_t curves;
    if (!get(f, sizeof f) || !get(&e.kind, 2) || !get(&curves, 2)) return false;
    for (float v : f)
        if (!std::isfinite(v)) return false;
    e.period = f[0], e.stretch = f[1], e.duration = f[2], e.attack = f[3], e.decay = f[4], e.sustain = f[5];
    e.release = f[6], e.level_db = f[7];
    for (int k = 0; k < curves; k++) {
        uint16_t points;
        if (!get(&points, 2)) return false;
        for (int i = 0; i < points; i++) {
            Point p;
            if (!get(&p.time, 4) || !get(&p.value, 4) || !get(&p.shape, 4)) return false;
            if (!std::isfinite(p.time) || !std::isfinite(p.value)) return false;
            if (k < 2) e.curve[k].push_back(p);
        }
    }
    *out = e;
    return true;
}

std::unordered_map<uint32_t, Effect> g_params;  // by guest object, under g_lock
uint32_t g_params_vtable;

uint32_t make_params(Context& c, const Effect& e) {
    const uint32_t p = make_object(c, g_params_vtable);
    std::lock_guard<std::mutex> l(g_lock);
    if (p) g_params[p] = e;
    return p;
}
void create_params(Context& c) { shim_return(c, make_params(c, {})); }
void params_clone(Context& c) {
    Effect e;
    {
        std::lock_guard<std::mutex> l(g_lock);
        const auto it = g_params.find(arg32(c, 0));
        if (it != g_params.end()) e = it->second;
    }
    shim_return(c, make_params(c, e));
}
bool set_block(Context& c, uint32_t self, uint32_t block, uint32_t size) {
    Effect e;
    const bool ok = block && size && parse(*c.mem, block, size, &e);
    if (block && size && !ok) game::log("vibration: an effect of %u bytes is not understood\n", size);
    std::lock_guard<std::mutex> l(g_lock);
    if (ok) g_params[self] = e;
    return ok || !size;
}
void params_init(Context& c) {  // (allocator, block, size)
    set_block(c, arg32(c, 0), arg32(c, 2), arg32(c, 3));
    shim_return(c, kSuccess);
}
void params_set_block(Context& c) {  // (block, size)
    set_block(c, arg32(c, 0), arg32(c, 1), arg32(c, 2));
    shim_return(c, kSuccess);
}
void params_term(Context& c) {
    const uint32_t self = arg32(c, 0);
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_params.erase(self);
    }
    heap::release(*c.mem, self);
    shim_return(c, kSuccess);
}

// ---- the generator ----

struct Playing {
    Effect effect;
    double rate = 375;
    uint64_t frame = 0;
    double end = 0;  // seconds; 0: until StopLooping
};
std::unordered_map<uint32_t, Playing> g_playing;  // under g_lock
uint32_t g_generator_vtable;

void create_generator(Context& c) {
    const uint32_t p = make_object(c, g_generator_vtable);
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (p) g_playing[p] = {};
    }
    shim_return(c, p);
}
void generator_init(Context& c) {  // (allocator, context, parameters, AkAudioFormat&)
    const uint32_t self = arg32(c, 0), context = arg32(c, 2), params = arg32(c, 3), format = arg32(c, 4);
    // IAkSourcePluginContext::GetNumLoops(): 0 is forever.
    const int loops = context ? (int16_t)call_virtual(c, context, 2, {}) : 1;
    c.mem->write<uint32_t>(format + 4, kStereoFloat);
    std::lock_guard<std::mutex> l(g_lock);
    Playing& p = g_playing[self];
    const auto it = g_params.find(params);
    if (it != g_params.end()) p.effect = it->second;
    if (const uint32_t rate = c.mem->read<uint32_t>(format)) p.rate = rate;
    p.frame = 0;
    p.end = loops > 0 ? loops * (double)p.effect.length() : 0;
    if (tracing()) game::log("vibration: effect of %.2f s, kind %u, loops %d, at %.0f Hz\n", p.effect.length(), p.effect.kind, loops, p.rate);
    shim_return(c, it != g_params.end() ? kSuccess : kFail);
}
void generator_term(Context& c) {
    const uint32_t self = arg32(c, 0);
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_playing.erase(self);
    }
    heap::release(*c.mem, self);
    shim_return(c, kSuccess);
}
void generator_reset(Context& c) {
    std::lock_guard<std::mutex> l(g_lock);
    g_playing[arg32(c, 0)].frame = 0;
    shim_return(c, kSuccess);
}
void generator_info(Context& c) { plugin_info(c, kMotionSource); }
// AkAudioBuffer: +0 the samples (channel after channel, each of the maximum
// length), +4 the channel mask, +8 the state, +12 the most frames, +14 the valid ones.
void generator_execute(Context& c) {
    const uint32_t buffer = arg32(c, 1);
    const uint32_t data = c.mem->read<uint32_t>(buffer), room = c.mem->read<uint16_t>(buffer + 12);
    std::lock_guard<std::mutex> l(g_lock);
    Playing& p = g_playing[arg32(c, 0)];
    uint32_t n = room;
    bool last = false;
    if (p.end > 0) {
        const uint64_t frames = (uint64_t)std::ceil(p.end * p.rate);
        const uint64_t left = frames > p.frame ? frames - p.frame : 0;
        if (left <= n) n = (uint32_t)left, last = true;
    }
    const float length = std::max(p.effect.length(), 0.001f);
    for (uint32_t i = 0; i < n; i++) {
        const float t = std::fmod((float)((double)(p.frame + i) / p.rate), length);
        for (int k = 0; k < 2; k++) c.mem->write<float>(data + 4 * (k * room + i), p.effect.at(k, t));
    }
    p.frame += n;
    c.mem->write<uint16_t>(buffer + 14, (uint16_t)n);
    c.mem->write<uint32_t>(buffer + 8, last ? kNoMoreData : kDataReady);
    shim_return(c, 0);
}
void generator_duration(Context& c) {  // milliseconds
    std::lock_guard<std::mutex> l(g_lock);
    shim_return_f32(c, (float)(1000 * g_playing[arg32(c, 0)].end));
}
void generator_stop_looping(Context& c) {
    std::lock_guard<std::mutex> l(g_lock);
    Playing& p = g_playing[arg32(c, 0)];
    const double length = std::max(p.effect.length(), 0.001f);
    const double end = (std::floor(p.frame / p.rate / length) + 1) * length;
    p.end = p.end > 0 ? std::min(p.end, end) : end;
    shim_return(c, kSuccess);
}

// ---- the device ----

uint32_t g_device_vtable;

void create_device(Context& c) {
    static bool logged = false;
    if (!logged || tracing()) game::log("vibration: the sound engine took the rumble device\n");
    logged = true;
    shim_return(c, make_object(c, g_device_vtable));
}
void device_term(Context& c) {
    heap::release(*c.mem, arg32(c, 0));
    std::lock_guard<std::mutex> l(g_lock);
    g_mixing = g_last = g_unread = {}, g_fresh = false;
    shim_return(c, kSuccess);
}
void device_info(Context& c) { plugin_info(c, 4); }
// The largest sample of each channel of a mixed buffer.
Motors peaks(const GuestMemory& m, uint32_t buffer) {
    const uint32_t data = m.read<uint32_t>(buffer), mask = m.read<uint32_t>(buffer + 4);
    const uint32_t room = m.read<uint16_t>(buffer + 12), n = std::min<uint32_t>(m.read<uint16_t>(buffer + 14), room);
    float peak[2] = {0, 0};
    const int channels = (mask & kStereo) == kStereo ? 2 : 1;
    for (int k = 0; data && k < channels; k++)
        for (uint32_t i = 0; i < n; i++) peak[k] = std::max(peak[k], std::fabs(m.read<float>(data + 4 * (k * room + i))));
    if (channels == 1) peak[1] = peak[0];
    return {std::min(peak[0], 1.0f), std::min(peak[1], 1.0f)};
}
// A sound on the motion bus, already without its high notes: mostly the heavy motor.
void device_audio(Context& c) {
    const Motors p = peaks(*c.mem, arg32(c, 1));
    const float v = std::max(p.strong, p.light);
    std::lock_guard<std::mutex> l(g_lock);
    g_mixing.raise(v, 0.5f * v);
    shim_return(c, 0);
}
void device_feedback(Context& c) {
    const Motors p = peaks(*c.mem, arg32(c, 1));
    std::lock_guard<std::mutex> l(g_lock);
    g_mixing.raise(p.strong, p.light);
    shim_return(c, 0);
}
// Once per audio frame, after its buffers.
void device_render(Context& c) {
    std::lock_guard<std::mutex> l(g_lock);
    g_last = g_mixing;
    g_unread.raise(g_mixing.strong, g_mixing.light);
    g_mixing = {};
    g_fresh = true;
    g_at = std::chrono::steady_clock::now();
    shim_return(c, 0);
}
void device_format(Context& c) { shim_return(c, kStereo); }

void register_plugins(Context& c) {
    static bool done = false;
    if (done || !enabled()) return;
    done = true;
    g_params_vtable = make_vtable(c, {returns_zero, returns_zero, returns_success /* SetParam */, params_clone,
                                      params_init, params_term, params_set_block});
    g_generator_vtable = make_vtable(c, {returns_zero, returns_zero, generator_term, generator_reset, generator_info,
                                         generator_execute, generator_init, generator_duration, generator_stop_looping,
                                         returns_success /* Seek */});
    g_device_vtable = make_vtable(
        c, {returns_zero, returns_zero, device_term, returns_success /* Reset */, device_info, returns_zero,
            returns_success /* Init */, device_audio, device_feedback, device_render, returns_zero /* CommandTick */,
            returns_zero /* Stop */, returns_zero_f32 /* GetPeak */, returns_zero /* IsStarving */,
            returns_one /* IsActive */, device_format});
    const uint32_t source = call_guest(
        c, guest_symbol("__ZN13CAkEffectsMgr14RegisterPluginE12AkPluginTypejjPFPN2AK9IAkPluginEPNS1_17IAkPluginMemAllocEEPFPNS1_14IAkPluginParamES5_E"),
        {kMotionSource, kCompany, kGenerator, register_host_function(create_generator, "motion generator"),
         register_host_function(create_params, "motion parameters")});
    const uint32_t device = call_guest(
        c, guest_symbol("__ZN2AK12MotionEngine20RegisterMotionDeviceEjjPFPNS_9IAkPluginEPNS_17IAkPluginMemAllocEE"),
        {kCompany, kRumbleDevice, register_host_function(create_device, "rumble device")});
    game::log("vibration: the sound engine's %s\n",
              source == kSuccess && device == kSuccess ? "motion is connected" : "motion could not be connected");
}

// ---- the game's vibration flag ----

uint32_t rumble_flag() {
    static const uint32_t at = guest_symbol("__ZN8scimitar3Pad16ms_RumbleEnabledE");
    return at;
}
// Whether the game world stands still, as SoundWwiseManager decides it
// (UpdateWorldPauseStatus): the pause menu, the map. The game means to clear the
// flag then (SystemStateManager::OnGamePause), but nothing calls that.
bool world_paused(Context& c) {
    static const uint32_t get = guest_symbol("__ZN8scimitar13EngineContext30GetFirstNonPersistentGameWorldEv");
    const uint32_t world = call_guest(c, get, {});
    const bool paused = world && (int32_t)c.mem->read<uint32_t>(world + 0x974) > 0;
    static bool was = false;
    if (paused != was && tracing()) game::log("vibration: %s\n", paused ? "paused" : "resumed");
    return was = paused;
}

}  // namespace

bool take_motion(Context& c, float* strong, float* light) {
    *strong = *light = 0;
    if (!enabled()) return true;
    // SCIMITAR_TEST_RUMBLE_OFF=1: as a save with the option off, once, 300 frames in.
    static int until_off = std::getenv("SCIMITAR_TEST_RUMBLE_OFF") ? 300 : 0;
    if (until_off && !--until_off) c.mem->write<uint8_t>(rumble_flag(), 0);
    if (!c.mem->read<uint8_t>(rumble_flag())) {
        c.mem->write<uint8_t>(rumble_flag(), 1);
        game::log("vibration: the save has it off; the launcher's switch counts\n");
    }
    const bool paused = world_paused(c);
    std::lock_guard<std::mutex> l(g_lock);
    if (std::chrono::steady_clock::now() - g_at > std::chrono::milliseconds(200)) g_last = g_unread = {}, g_fresh = false;
    const Motors& m = g_fresh ? g_unread : g_last;
    *strong = m.strong, *light = m.light;
    if (g_fresh) g_unread = {}, g_fresh = false;
    return !paused;
}

}  // namespace acb

namespace scimitar::overrides {

// AKRESULT AK::SoundEngine::RegisterPlugin(type, company, id, create, createParams):
// before the game's first plug-in, and so before any bank loads, those above.
void ov__ZN2AK11SoundEngine14RegisterPluginE12AkPluginTypejjPFPNS_9IAkPluginEPNS_17IAkPluginMemAllocEEPFPNS_14IAkPluginParamES5_E(
    Context& c) {
    static const uint32_t add = guest_symbol(
        "__ZN13CAkEffectsMgr14RegisterPluginE12AkPluginTypejjPFPN2AK9IAkPluginEPNS1_17IAkPluginMemAllocEEPFPNS1_14IAkPluginParamES5_E");
    const uint32_t a[] = {arg32(c, 0), arg32(c, 1), arg32(c, 2), arg32(c, 3), arg32(c, 4)};
    acb::register_plugins(c);
    shim_return(c, call_guest(c, add, {a[0], a[1], a[2], a[3], a[4]}));
}

// void scimitar::SoundWwiseManager::SetControllerIdForRumble(long id): every
// update, with -1 while the vibration flag is off. As the game's, but a pad the
// game has no controller number for (255) is player 0 too.
void ov__ZN8scimitar17SoundWwiseManager24SetControllerIdForRumbleEl(Context& c) {
    static const uint32_t add = guest_symbol("__ZN2AK12MotionEngine21AddPlayerMotionDeviceEhjjPv"),
                          remove = guest_symbol("__ZN2AK12MotionEngine24RemovePlayerMotionDeviceEhjj"),
                          listen = guest_symbol("__ZN2AK12MotionEngine17SetPlayerListenerEhh");
    const uint32_t at = arg32(c, 0) + 0xf8, had = c.mem->read<uint32_t>(at);
    uint32_t id = arg32(c, 1);
    if (id != ~0u && id > 3) id = 0;
    if (!acb::enabled()) id = ~0u;
    if (id != had) {
        if (had <= 3) call_guest(c, remove, {had, acb::kCompany, acb::kRumbleDevice});
        c.mem->write<uint32_t>(at, id);
        if (id <= 3) {
            call_guest(c, add, {id, acb::kCompany, acb::kRumbleDevice, 0});
            call_guest(c, listen, {id, 2});
        }
    }
    shim_return(c, 0);
}

}  // namespace scimitar::overrides

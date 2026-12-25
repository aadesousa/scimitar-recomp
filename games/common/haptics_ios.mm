// The game's rumble, played on the phone itself with Core Haptics (haptics_ios.h).
//
// One looping continuous haptic runs while either motor does; its intensity and
// sharpness follow the two. Everything happens on a queue of its own, so that
// starting the engine never holds up a frame.
#import <CoreHaptics/CoreHaptics.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "game.h"
#include "haptics_ios.h"

namespace shell {
namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::atomic<int64_t> g_last_call{0};

// Used on `queue` only.
struct Haptics {
    dispatch_queue_t queue = dispatch_queue_create("scimitar.haptics", DISPATCH_QUEUE_SERIAL);
    CHHapticEngine* engine = nil;
    id<CHHapticAdvancedPatternPlayer> player = nil;
    dispatch_source_t watchdog = nil;
    int64_t retry_at = 0;  // after a failure, not before this time
    bool playing = false;
};
Haptics& haptics() {
    static Haptics* h = new Haptics;  // never destroyed: the queue may outlive main
    return *h;
}

void failed(Haptics& h, const char* what, NSError* error) {
    static bool logged = false;
    if (!logged) game::log("vibration: %s: %s\n", what, error.localizedDescription.UTF8String ?: "unknown error");
    logged = true;
    h.engine = nil, h.player = nil, h.playing = false;
    h.retry_at = now_ms() + 2000;
}

void stop(Haptics& h) {
    if (h.playing) [h.player stopAtTime:CHHapticTimeImmediate error:nil];
    h.playing = false;
}

bool prepare(Haptics& h) {
    if (h.player) return true;
    if (now_ms() < h.retry_at) return false;
    NSError* error = nil;
    CHHapticEngine* engine = [[CHHapticEngine alloc] initAndReturnError:&error];
    if (!engine) return failed(h, "no haptic engine", error), false;
    engine.playsHapticsOnly = YES;  // leaves the game's sound alone
    // The system stops the engine (in the background, on a call) or resets it:
    // the next rumble makes a new one.
    dispatch_queue_t queue = h.queue;
    __weak CHHapticEngine* weak = engine;
    void (^drop)(void) = ^{
        dispatch_async(queue, ^{
            Haptics& now = haptics();
            if (now.engine && now.engine == weak) now.engine = nil, now.player = nil, now.playing = false;
        });
    };
    engine.stoppedHandler = ^(CHHapticEngineStoppedReason) { drop(); };
    engine.resetHandler = drop;
    if (![engine startAndReturnError:&error]) return failed(h, "the haptic engine did not start", error), false;
    CHHapticEvent* event = [[CHHapticEvent alloc]
        initWithEventType:CHHapticEventTypeHapticContinuous
               parameters:@[
                   [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1],
                   [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticSharpness value:0.5]
               ]
             relativeTime:0
                 duration:10];
    CHHapticPattern* pattern = [[CHHapticPattern alloc] initWithEvents:@[ event ] parameters:@[] error:&error];
    id<CHHapticAdvancedPatternPlayer> player = pattern ? [engine createAdvancedPlayerWithPattern:pattern error:&error] : nil;
    if (!player) return failed(h, "no haptic player", error), false;
    player.loopEnabled = YES;
    h.engine = engine, h.player = player;
    return true;
}

void play(Haptics& h, float strong, float light) {
    if (strong <= 0 && light <= 0) return stop(h);
    if (!prepare(h)) return;
    NSError* error = nil;
    if (!h.playing && ![h.player startAtTime:CHHapticTimeImmediate error:&error])
        return failed(h, "the haptic did not start", error);
    static bool logged = false;
    if (!logged) game::log("vibration: the phone's haptics started\n"), logged = true;
    h.playing = true;
    // The left motor is heavy and dull, the right one light and sharp.
    // The phone's motor is far smaller than a pad's: the weak half is lifted, or it is not felt.
    const float intensity = std::pow(std::max(strong, 0.7f * light), 0.6f);
    const float sharpness = 0.5f * light / (strong + light) - 0.25f;  // added to the event's 0.5
    NSArray* parameters = @[
        [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                        value:intensity
                                                 relativeTime:0],
        [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticSharpnessControl
                                                        value:sharpness
                                                 relativeTime:0]
    ];
    if (![h.player sendParameters:parameters atTime:CHHapticTimeImmediate error:&error])
        return failed(h, "the haptic did not change", error);
    // The game stops calling when it is suspended or loading: end the haptic then.
    if (!h.watchdog) {
        h.watchdog = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, h.queue);
        dispatch_source_set_timer(h.watchdog, DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(h.watchdog, ^{
            Haptics& now = haptics();
            if (now.playing && now_ms() - g_last_call.load() < 300) return;
            stop(now);
            dispatch_source_cancel(now.watchdog);
            now.watchdog = nil;
        });
        dispatch_resume(h.watchdog);
    }
}

}  // namespace

void vibrate(float strong, float light) {
    static const bool on = [] {
        const char* v = std::getenv("SCIMITAR_VIBRATION");
        const bool wanted = !v || std::strcmp(v, "0") != 0;
        const bool able = CHHapticEngine.capabilitiesForHardware.supportsHaptics;
        game::log("vibration: %s\n", !wanted ? "off" : able ? "on" : "this device has none");
        return wanted && able;
    }();
    if (!on) return;
    // In 32 steps, so that only real changes reach the haptic engine.
    const auto step = [](float v) { return v > 0 ? std::ceil(std::min(v, 1.0f) * 32) / 32 : 0.0f; };  // NaN: 0
    strong = step(strong), light = step(light);
    static float last_strong = 0, last_light = 0;
    static int64_t sent = 0;
    const int64_t now = now_ms();
    const bool stalled = now - g_last_call.exchange(now) >= 300;  // the watchdog may have ended the haptic
    const bool active = strong > 0 || light > 0;
    // A running haptic is sent again now and then, in case the engine was dropped.
    if (strong == last_strong && light == last_light && !(active && (stalled || now - sent >= 500))) return;
    last_strong = strong, last_light = light, sent = now;
    dispatch_async(haptics().queue, ^{ play(haptics(), strong, light); });
}

}  // namespace shell

// The launcher's "Test vibration" (Launcher.swift): a strong and then a light
// buzz, half a second each, whatever the switch says. Returns what to tell the player.
extern "C" const char* scimitar_test_vibration(void) {
    using namespace shell;
    if (!CHHapticEngine.capabilitiesForHardware.supportsHaptics) return "This device cannot vibrate.";
    Haptics& h = haptics();
    __block bool ok = false;
    dispatch_sync(h.queue, ^{
        h.retry_at = 0;
        g_last_call = now_ms() + 1000;  // holds the watchdog off
        play(h, 1, 0);
        ok = h.playing;
    });
    game::log("vibration: test %s\n", ok ? "played" : "failed");
    if (!ok) return "The phone refused to vibrate. The reason is in the log file in this app's folder.";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), h.queue, ^{ play(haptics(), 0, 0.8f); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1000 * NSEC_PER_MSEC), h.queue, ^{ stop(haptics()); });
    return "Playing now. If you felt nothing, turn on Settings > Accessibility > Touch > Vibration.";
}

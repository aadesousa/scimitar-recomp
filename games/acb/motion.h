// Brotherhood's vibration from the sound engine (motion.cpp).
#pragma once

namespace scimitar {
struct Context;
}

namespace acb {

// The two motors' speeds (0 to 1) the sound engine asked for since the last
// call, for game::Info::rumble; once per frame on the game's main thread.
// False while the game is paused.
bool take_motion(scimitar::Context& c, float* strong, float* light);

}  // namespace acb

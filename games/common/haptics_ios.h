// iOS: the game's rumble on the phone itself, for controllers without motors.
#pragma once

namespace shell {

// The two motors' speeds, 0 to 1, once per frame (one thread). Nothing happens
// with SCIMITAR_VIBRATION=0 or on a device without haptics (an iPad), and the
// vibration ends by itself when the calls stop.
void vibrate(float strong, float light);

}  // namespace shell

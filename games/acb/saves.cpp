// Brotherhood's saves and the downloadable content they need.
//
// A save records the content packs that were active when it was written (a bit
// mask, SaveGame +0x18), and the game refuses to load one that needs a pack it
// does not have. The packs a release has built in are in its forges' metadata:
//
//   bit 1  The Copernicus Conspiracy     Windows release only
//   bit 2  The Da Vinci Disappearance    Windows and Mac releases
//
// So no Windows save loads in the Mac release. The replacement lets a save that
// needs the Copernicus Conspiracy load without it. Bit 2 is off until a Uplay
// reward turns it on (PlayerProgressionManager::HandleRewardsChangeEvent, then
// remembered in SAVES/OPTIONS), which cannot happen offline; a save made with
// it shows the player has it, so it is turned on as the reward would.
#include "game.h"
#include "scimitar/image_loader.h"
#include "scimitar/imports.h"
#include "scimitar/runtime.h"

namespace scimitar::overrides {

// bool scimitar::SaveGame::IsSaveGameValidForDLC()
void ov__ZN8scimitar8SaveGame21IsSaveGameValidForDLCEv(Context& c) {
    constexpr uint32_t kCopernicus = 1u << 1, kDaVinci = 1u << 2;
    constexpr uint32_t kSavePacks = 0x18, kActivePacks = 0x3e4;
    static const uint32_t instance = guest_symbol("__ZN8scimitar9SingletonINS_14ContentManagerEE11ms_InstanceE"),
                          activate = guest_symbol("__ZN8scimitar14ContentManager12ActivateDLC4Ev");
    const uint32_t manager = c.mem->read<uint32_t>(instance);
    const uint32_t needed = c.mem->read<uint32_t>(arg32(c, 0) + kSavePacks);
    const uint32_t active = c.mem->read<uint32_t>(manager + kActivePacks);
    uint32_t missing = needed & ~active;
    if (missing) game::log("save needs content packs 0x%x, active 0x%x\n", needed, active);
    if (missing & kDaVinci) call_guest(c, activate, {manager});
    missing &= ~(kDaVinci | kCopernicus);
    shim_return(c, missing == 0);
}

}  // namespace scimitar::overrides

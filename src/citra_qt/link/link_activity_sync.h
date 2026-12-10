// Play time exchange between this PC and the 3DS (3DS Link), the same in Azahar-Link and
// melonDS-Link. Every device has one folder in "activity" (pc-<id>, 3ds-<id>) that only it
// writes; the others hold copies. The 3DS decides: a PC that is "mine" gives it its own
// folder (and copies of others it has), and - with "Copy all data to my PCs" on the 3DS -
// gets every folder the 3DS has. A PC that is someone else's exchanges nothing.
// Format and rules: docs/pc-activity.md in the 3DS-Link repository.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Link::ActivitySync {

/// one request to the 3DS: false when the connection failed (or is ending) - the exchange
/// then stops at once
using Transport = std::function<bool(uint16_t cmd, const std::vector<uint8_t>& in,
                                     uint16_t& status, std::vector<uint8_t>& out)>;

struct Config {
    std::string root;      ///< the local "activity" folder
    std::string pc_id;     ///< this PC: 16 hex digits
    std::string pc_name;   ///< shown on the 3DS
    bool send_to_3ds = true; ///< "Send play time to the 3DS"
    std::string tag;       ///< "azahar" / "melonds" (several emulators connected at once)
    /// where this PC notes what of its own files each 3DS already has (size and hash at the
    /// last upload that worked); empty: everything of its own goes every time
    std::string state_file;
    /// true while a game runs here: then nothing is exchanged (it would take WiFi and the
    /// connection from the game) - checked again between files
    std::function<bool()> busy;
};

/// a new connection: asked and compared again
void Reset();
/// the 3DS this PC is connected to (its console id, 0 = not known / an older 3DS app); a
/// session played with it counts as its play time in the dashboard
uint64_t ConsoleId();
/// something changed on this PC (a game ended): exchanged again soon
void MarkDirty();
/// From its own thread while connected (not the one asking for events: a transfer may take
/// a while), as often as it likes - it waits by itself. Returns lines for the log.
std::vector<std::string> Step(const Transport& t, const Config& c);

} // namespace Link::ActivitySync

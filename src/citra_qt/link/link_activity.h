// Play time on this PC (3DS Link): every session of a game is written to
// %APPDATA%\3DS-Link\activity\pc-<id>\azahar.bin, shared with melonDS-Link (melonds.bin) and read by
// Dashboard-Link. Format: docs/pc-activity.md in the 3DS-Link repository.

#pragma once

#include <string>
#include <vector>
#include "common/common_types.h"

namespace Link::Activity {

/// Recording on/off ("Record play time on this PC", on by default).
void SetEnabled(bool on);
bool Enabled();

/// The game runs (first start or after a pause). The same game after a pause goes on in the
/// same session.
void Resume(u64 title_id, const std::string& name);
/// The game running now (0 = none / paused): told to the 3DS (LINK_CMD_PLAYING).
u64 PlayingTid();
/// The 3DS's answer: 1 = it notes the game in its own Activity Log (played with the 3DS is the
/// 3DS's play time - this PC counts nothing then), 0 = this PC counts it, -1 = not known yet.
/// The answer belongs to that game (an answer for another one does not count); kEveryGame:
/// for all (an older 3DS app that does not note games: this PC counts them).
constexpr u64 kEveryGame = ~0ull;
void Set3dsLogs(u64 title_id, int logs);

/// The game's icon (SMDH): kept in icons/<title id>.smdh (once) for the dashboard.
void NoteIcon(u64 title_id, const std::vector<u8>& smdh);
/// Paused: the time stops counting.
void Pause();
/// The game ended: the session is closed.
void End();

/// %APPDATA%\3DS-Link\activity (created when needed): pc-<id> for each PC (this one writes
/// only its own), 3ds-<console id> for each 3DS.
std::string Folder();

/// Writes dashboard.html (Dashboard-Link with everything in "activity" inside) next to
/// "activity" and opens it in the browser. Returns an error text, empty when it worked.
std::string OpenDashboard();

/// "Send play time to the 3DS" (on by default): this PC's folder goes to the 3DS when it
/// is connected (link_activity_sync.h)
void SetSend(bool on);
/// what the exchange with the 3DS needs to know about this PC
struct SyncInfo {
    std::string root, pc_id, pc_name;
    bool send = true;
};
SyncInfo SyncConfig();

} // namespace Link::Activity

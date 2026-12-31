// Copyright Azahar-Link contributors
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// 3DS Link: the save of a game (and its extdata) from the 3DS into Azahar.
//
// Step 1 of the save sync: only READS from the 3DS, nothing is ever written there.
// Before Azahar's own save is replaced, both it and the copy from the 3DS are kept
// in <user>/Azahar-Link/Backups/<title id>/<time>/. The new files are written next to
// the old ones first and only then swapped in, so a failure leaves the old save.

#pragma once

#include <functional>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Link {

struct SaveImportResult {
    enum class Outcome {
        Imported,  // save (and extdata, if any) taken from the 3DS
        KeptPC,    // the user chose the PC save: Azahar keeps it, it goes to the 3DS next
        NoSave,    // the 3DS has no save for this title: nothing changed
        Failed,    // something went wrong: Azahar's save is unchanged
    };
    Outcome outcome = Outcome::Failed;
    std::string message; // for the user
    std::string backup_dir;
};

/// Blocking: call it from a worker thread. `progress` gets short texts for the user.
/// `extdata_id`: from the game's header (0 = unknown: guessed from the title id).
/// `ask`: when Azahar's save changed since it was last the same as the 3DS's (played on the
/// PC), or there is no record of that, it gets a question for the user (lines, the last
/// two the choices) and returns 0 = keep the PC save, 1 = take the 3DS save, -1 = cancel.
/// Without it the 3DS save is taken.
SaveImportResult ImportSaveFrom3DS(u64 program_id, u64 extdata_id,
                                   const std::function<void(const std::string&)>& progress,
                                   const std::function<int(const std::string&)>& ask = {});

/// A save backup that can go back (to Azahar and the 3DS).
struct SaveBackup {
    std::string save_dir;  // the save files
    std::string ext_dir;   // the extdata files ("user"), empty if the backup has none
    std::string label;     // for the list on the 3DS: date, time, where it came from
};
/// The backups of a game, newest first, each save only once.
std::vector<SaveBackup> ListBackups(u64 program_id);
/// Puts a backup back: the 3DS's save is loaded first (and kept as a backup), then the
/// backup goes into Azahar and is written to the 3DS. Blocking. Empty = done, else why not.
std::string RestoreBackup(u64 program_id, u64 extdata_id, const SaveBackup& backup,
                          const std::function<void(const std::string&)>& progress);

struct SaveExportResult {
    enum class Outcome {
        Written,     // the 3DS has Azahar's save now (checked, committed)
        NothingToDo, // Azahar's save is what the 3DS has
        NoBaseline,  // the save was not loaded from the 3DS: nothing to compare with
        Conflict,    // the save on the 3DS changed since it was loaded: nothing written
        Failed,      // something went wrong (see the message for what the 3DS has now)
        Changing,    // Azahar's save changed while it was read (the game saves): nothing
                     // written, try again in a moment
        Protected,   // this title's save is never written to the 3DS: nothing written
    };
    Outcome outcome = Outcome::Failed;
    std::string message;
    std::string backup_dir;
};

/// Step 2 of the save sync: Azahar's save (and extdata) back to the 3DS. Only allowed if the
/// 3DS still has exactly what was loaded from it. Before writing, the 3DS state is kept as a
/// backup; after writing, every file is checked on the 3DS before the save is committed
/// (savedata changes only count from that moment). Blocking.
/// `make_backup` false: no backup folder (while playing, after the first write of a session -
/// the 3DS state before is the save written last time).
SaveExportResult ExportSaveTo3DS(u64 program_id, u64 extdata_id,
                                 const std::function<void(const std::string&)>& progress,
                                 bool make_backup = true);

/// The save of this title is never written to the 3DS (write back, live writes, restored
/// backups): only loaded from it.
bool SaveWriteProtected(u64 program_id);

/// Changes whenever a file of Azahar's copy of the save or extdata changes (names, sizes,
/// times): to notice that the game saved.
u64 SaveFingerprint(u64 program_id, u64 extdata_id);

/// A Game Boy (Color) game of the Virtual Console: its save is one file sav.dat, the memory of the
/// cartridge (and 16 bytes for its clock).
bool IsVirtualConsoleGameBoy(u64 program_id);

/// The system data archives (Mii graphics CFL_Res, shared fonts, region and country data,
/// ...) that Azahar lacks are copied from the 3DS's CTR-NAND, as they are stored there.
/// Blocking. Returns the number of titles copied; `message` is set when something was
/// copied or went wrong.
int CopySystemDataFrom3DS(std::string& message);

/// "Take from the 3DS > system data": the console's own data (SecureInfo, LocalFriendCodeSeed,
/// movable.sed from its CTR-NAND, otp.bin from Luma's backup on the SD card) and its settings
/// (user name, birthday, language, country) into Azahar - as Azahar's own "Set Up System
/// Files" does. What Azahar had is kept in Backups/system/<time>. Only while no game runs.
/// Blocking. Returns the report (one line per item).
std::string CopyConsoleDataFrom3DS();

/// Folder with the backups of all games.
std::string BackupRoot();

/// Besides the newest 20 backups of a game, the first backup of each of the last
/// `backup_days` days with backups is kept (setting, default 7).
extern int backup_days;
/// How many of the newest backups of a game are kept (setting, default 3).
extern int backup_keep;

} // namespace Link

// Copyright Azahar-Link contributors
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// 3DS Link in Azahar's main window: the "3DS Link" menu, a status bar entry
// and the messages of the client. Its settings live in their own file
// (azahar-link.ini in Azahar's config folder), so Azahar's config stays untouched.

#pragma once

#include <QObject>
#include <QImage>
#include <QStringList>
#include "common/common_types.h"
#include <atomic>
#include <optional>

#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <string>
#include <thread>
#include <mutex>
#include <vector>
#include "citra_qt/link/link_client.h"
#include "citra_qt/link/link_save.h"

class GameList;
class QAction;
class QLabel;
class QMainWindow;
class QMenu;
class QSettings;
class QTimer;
class QWidget;

namespace Link {

class Osd;

class LinkUi : public QObject {
    Q_OBJECT

public:
    explicit LinkUi(QMainWindow* window);
    ~LinkUi() override;

    /// Called before a game boots. If the 3DS is connected, offers to load the game's
    /// save from it (read only). Returns false if the user cancelled the start.
    static bool BeforeBoot(QWidget* parent, const QString& filename);

    /// Called after a game stopped: writes its save back to the 3DS if that is switched on
    /// and the save was loaded from the 3DS when the game started.
    static void AfterShutdown(QWidget* parent);
    /// Before a game is stopped: Game Boy games of the Virtual Console keep an in-game save in
    /// memory and write it to their save file up to about 63 s (of game time) later. Ended before
    /// that, the save was lost - so the game runs on (fast, silent) until it is written.
    static void FinishGameSave(QWidget* parent, u64 program_id);
    /// FinishGameSave is at work: nothing else may stop, pause or start a game
    static bool FinishingGameSave();
    /// the game crashed or ended itself meanwhile: no waiting any more
    static void AbortGameSave();
    /// full screen with OpenGL: without G-Sync / FreeSync, if set (link_fullscreen.h)
    static void FullscreenShown(QWidget* w);
    static void FullscreenLeft(QWidget* w); ///< before leaving it

private:
    void OnConnect();
    /// the saved 3DS (name, address); the addresses a found 3DS may have; the last address
    std::vector<std::pair<QString, QString>> Saved3DS() const;
    std::vector<std::string> KnownHosts() const;
    std::vector<std::string> KnownConsoles() const;
    void RememberHost(const QString& host);
    void ConnectAutomatically();
    void EditSaved3DS();
    void OnDisconnect();
    void OnAutoConnect(bool on);
    void Poll();
    void UpdateLibrary();
    void HandleRemote();
    void LiveWrite();
    void FinishLiveWrite();
    void Retranslate();  // the texts again (language changed)
    void ShowHelp();     // "Features and controls"
    void Console();      // pauses, battery hints, status and black on the picture
    void ShowNote(const QString& text); // on the picture while a game runs, else the status bar
    QWidget* RenderWidget();
    // the clock (3DS Link > Clock)
    void BuildClockMenu(QMenu* m);
    void SetJump(int hours);
    bool JumpNeutralForConnect();
    void ApplyClockOption(bool on);
    static QString JumpText(int hours);
    int jump_hours = 0;       // time jump of the game clock, hours (0 = real time)
    QString shown_display;    // (in the log)
    int penalty_step = 0;     // "remove the lock": 1 = step 1 done (clock behind)
    int penalty_days = 3;
    bool WindowBig();    // fullscreen or a big window: the status may show

    // texts of the menu (for another language)
    std::vector<std::pair<QAction*, const char*>> texts;
    std::vector<std::pair<QMenu*, const char*>> menus;
    std::vector<std::function<void()>> relabel;
    // connection / picture on the PC (as in melonDS-Link)
    bool pause_on_loss = true;
    bool no_vrr = true;
    bool pause_on_lid = true;
    bool blackout = false;
    int status_mode = 0;      // 0 off, 1 always, 2 moving, 3.. every 5/10/20/30/60 min, 8 wandering
    bool status_battery = true, status_wifi = true, status_big_only = true;
    bool status_ff = false; // fast forward from the 3DS as a line below them
    bool paused_by_loss = false, paused_by_lid = false;
    bool lid_only = false;       // closed during the game, not with the menu open
    bool paused_by_menu = false; // the 3DS Link menu is open (its setting on the 3DS)
    State last_state = State::Disconnected;
    int battery_warned = 101;  // lowest battery hint given (101 = none)
    qint64 status_shown_at = 0;
    uint32_t status_conn = 0;
    std::unique_ptr<Osd> osd;
    QWidget* osd_render = nullptr;

    QMainWindow* window;
    QSettings* settings;
    QAction* connect_action;
    QAction* disconnect_action;
    QAction* auto_action;
    QAction* use_saved_action = nullptr;
    QLabel* status_label;
    QTimer* timer;
    GameList* game_list = nullptr;
    QAction* stop_action = nullptr;
    std::map<u64, std::string> library_names; // program id -> name in the 3DS list
    bool game_running = false;
    std::string game_title;               // the running game (for screenshot names)
    void TakeScreenshot(int mode);
    bool option_clock = true;
    /// how a game's save is handled when it starts: 0 ask, 1 always from the 3DS, 2 never
    static int save_mode;
    static std::optional<u64> link_user_offset; // of the 3DS, for the next boot
    static LinkUi* instance;
    static bool write_back;     // write the save back when the game stops (off by default)
    static bool write_ask;      // ask before that
    static bool write_live;     // also whenever the game saves (while playing)
    static bool live_ok;        // writes while playing go on for this game
    static bool live_wrote;     // something was written while playing (backup made)
    uint32_t live_connection = 0; // the connection the write going on began with
    static u64 live_fp;         // Azahar's save files as last seen
    static qint64 live_changed_at, live_last_write;
    qint64 live_checked_at = 0;
    std::thread live_thread;
    std::atomic<bool> live_busy{false};
    SaveExportResult live_result;
    // the game that runs, if its save came from the 3DS
    static u64 loaded_program_id;
    static u64 loaded_extdata_id;
    // save backups the 3DS asked for (list sent with a token; a restore names its index)
    std::mutex bak_mutex;
    uint32_t bak_token = 0;
    std::vector<SaveBackup> bak_entries;
    u64 bak_program_id = 0, bak_extdata_id = 0;
    std::atomic<bool> restoring{false};
    // background jobs that use this object (backup list, restore): joined before it goes
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers;
    void StartWorker(std::function<void()> job);
    void ReapWorkers(); // the finished ones (GUI thread)
    // messages are shown one after the other, each for a few seconds
    QStringList queued;
    qint64 shown_until = 0;
    void ShowQueued();
};

} // namespace Link

// Copyright Azahar-Link contributors
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <thread>
#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QInputDialog>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QStatusBar>
#include <QTimer>
#include <QUrl>

#include <set>
#include <QFileInfo>
#include <QStandardItemModel>
#include "citra_qt/game_list.h"
#include "citra_qt/game_list_p.h"
#include "citra_qt/uisettings.h"
#include "citra_qt/bootmanager.h"
#include "citra_qt/link/link_client.h"
#include "citra_qt/link/link_fullscreen.h"
#include "citra_qt/link/link_osd.h"
#include "citra_qt/link/link_save.h"
#include "citra_qt/link/link_activity.h"
#include "citra_qt/link/link_ui.h"
#include <QDateTime>
#include <QFile>
#include <QRegularExpression>
#include "citra_qt/util/util.h"
#include <memory>
#include <QImage>
#include "core/frontend/framebuffer_layout.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QTableWidget>
#include <QScreen>
#include <QTextBrowser>
#include <QVBoxLayout>
#include <ctime>
#include <QDateTime>
#include <QRegularExpression>
#include <memory>
#include <fmt/format.h>
#include "core/hle/service/cfg/cfg.h"
#include "core/hle/service/hid/hid.h"
#include "common/file_util.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/perf_stats.h"
#include "core/hle/kernel/shared_page.h"
#include "core/file_sys/title_metadata.h"
#include "core/hle/service/am/am.h"
#include "core/loader/loader.h"

namespace Link {

namespace {
// "14:32" (for the 3DS's status line)
std::string ClockNow() {
    const std::time_t now = std::time(nullptr);
    char text[8];
    std::strftime(text, sizeof(text), "%H:%M", std::localtime(&now));
    return text;
}

QString Q(const char* key) {
    return QString::fromStdString(Text(key));
}

// text for the 3DS tab: no tabs or line breaks inside the fields
std::string Field(const QString& s) {
    std::string out = s.toStdString();
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return out;
}

void CollectGames(QStandardItem* parent, std::set<QString>& seen, std::string& out,
                  std::map<u64, std::string>& names) {
    for (int r = 0; r < parent->rowCount(); ++r) {
        QStandardItem* item = parent->child(r, 0);
        if (!item) {
            continue;
        }
        const QString path = item->data(GameListItemPath::FullPathRole).toString();
        // an encrypted game cannot run in Azahar: not in the 3DS list (if it is installed on
        // the 3DS, it shows there as "only on this 3DS")
        const bool encrypted = item->data(GameListItemPath::TitleRole).toString() ==
                               QObject::tr("Unsupported encrypted application");
        if (!path.isEmpty() && !seen.count(path) && !encrypted) {
            seen.insert(path);
            const u64 tid = item->data(GameListItemPath::ProgramIdRole).toULongLong();
            QString name = item->data(GameListItemPath::TitleRole).toString();
            if (name.isEmpty()) {
                name = QFileInfo(path).completeBaseName();
            }
            out += fmt::format("{:016X}\t{}\t{}\n", tid, Field(path), Field(name));
            if (tid) {
                names[tid] = Field(name);
            }
        }
        if (item->hasChildren()) {
            CollectGames(item, seen, out, names);
        }
    }
}
} // namespace

// Azahar's game list goes to the 3DS tab of the app
void LinkUi::UpdateLibrary() {
    if (!game_list) {
        return;
    }
    std::set<QString> seen;
    std::string text;
    std::map<u64, std::string> names;
    QStandardItemModel* model = game_list->GetModel();
    if (model) {
        CollectGames(model->invisibleRootItem(), seen, text, names);
    }
    library_names = std::move(names);
    Get().SetLibrary(text);
}

void LinkUi::FullscreenShown(QWidget* w) {
    if (instance && instance->no_vrr &&
        Settings::GetWorkingGraphicsAPI() == Settings::GraphicsAPI::OpenGL) {
        Fullscreen::KeepComposed(w);
    }
}

void LinkUi::FullscreenLeft(QWidget* w) {
    Fullscreen::Leave(w);
}

LinkUi::LinkUi(QMainWindow* window_) : QObject(window_), window(window_) {
    instance = this;
    game_list = window->findChild<GameList*>();
    stop_action = window->findChild<QAction*>(QStringLiteral("action_Stop"));
    if (game_list) {
        connect(game_list, &GameList::PopulatingCompleted, this, [this] {
            Log("game list: Azahar has read it (" + SinceStart() + ")");
            UpdateLibrary();
        });
        QTimer::singleShot(0, this, [this] { UpdateLibrary(); }); // in case it is done already
    }
    // the link's settings (azahar-link.ini, before: 3ds-link.ini - renamed once)
    const std::string config_dir = FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir);
    const std::string path = config_dir + "azahar-link.ini";
    if (!FileUtil::Exists(path) && FileUtil::Exists(config_dir + "3ds-link.ini")) {
        const bool ok = FileUtil::Rename(config_dir + "3ds-link.ini", path);
        Link::Log(std::string("folder: config/3ds-link.ini -> azahar-link.ini: ") +
                  (ok ? "ok" : "failed"));
    }
    settings = new QSettings(QString::fromStdString(path), QSettings::IniFormat, this);

    // the language of the link's texts (3DS Link > Language; until chosen: Azahar's)
    SetLanguage(settings->value(QStringLiteral("language")).toString().toStdString());

    // The menu goes right before "Help". Same groups as in melonDS-Link: connect, the
    // actions, folders - then the settings by topic - then language, debug, help.
    QMenu* menu = new QMenu(Q("menu"), window);
    menus.push_back({menu, "menu"});
    QMenu* help = window->menuBar()->findChild<QMenu*>(QStringLiteral("menu_Help"));
    if (help) {
        window->menuBar()->insertMenu(help->menuAction(), menu);
    } else {
        window->menuBar()->addMenu(menu);
    }
    const auto add_action = [this](QMenu* m, const char* key) {
        QAction* a = m->addAction(Q(key));
        texts.push_back({a, key});
        return a;
    };
    const auto add_menu = [this](QMenu* m, const char* key) {
        QMenu* sub = m->addMenu(Q(key));
        menus.push_back({sub, key});
        return sub;
    };
    // a setting that is on or off, stored under `name`
    const auto add_check = [this, add_action](QMenu* m, const char* key, const char* name,
                                              auto apply, bool def = true) {
        QAction* a = add_action(m, key);
        a->setCheckable(true);
        const bool on = settings->value(QString::fromLatin1(name), def).toBool();
        a->setChecked(on);
        apply(on);
        connect(a, &QAction::toggled, this, [this, name, apply](bool value) {
            settings->setValue(QString::fromLatin1(name), value);
            apply(value);
        });
        return a;
    };

    connect_action = add_action(menu, "connect");
    disconnect_action = add_action(menu, "disconnect");
    menu->addSeparator();
    {
        // the folders (as in melonDS-Link)
        QMenu* folders = add_menu(menu, "folders");
        const auto add_folder = [this, add_action, folders](const char* key, auto dir) {
            QAction* a = add_action(folders, key);
            connect(a, &QAction::triggered, this, [dir] {
                const QString d = QString::fromStdString(dir());
                QDir().mkpath(d);
                QDesktopServices::openUrl(QUrl::fromLocalFile(d));
            });
        };
        add_folder("folder_backups", [] { return BackupRoot(); });
        add_folder("folder_screenshots", [] { return LinkDir("Screenshots"); });
        add_folder("folder_debug", [] { return LinkDir("Debug"); });
        add_folder("folder_playtime", [] { return Activity::Folder(); });
    }

    // the settings, by topic
    menu->addSeparator();
    QMenu* conn_menu = add_menu(menu, "group_connection");
    QMenu* take_menu = add_menu(menu, "group_take");
    QMenu* clock_menu = add_menu(menu, "group_clock");
    QMenu* video_menu = add_menu(menu, "group_video");
    QMenu* pc_menu = add_menu(menu, "group_pc");
    QMenu* save_menu = add_menu(menu, "group_saves");
    QMenu* play_menu = add_menu(menu, "group_playtime");
    QAction* dash_action = add_action(play_menu, "open_dashboard");
    connect(dash_action, &QAction::triggered, this, [this] {
        const std::string err = Activity::OpenDashboard();
        if (!err.empty()) {
            QMessageBox::warning(window, Q("open_dashboard"), QString::fromStdString(err));
        }
    });
    play_menu->addSeparator();
    add_check(play_menu, "opt_playtime", "playtime", [](bool on) { Activity::SetEnabled(on); });
    add_check(play_menu, "opt_playtime_send", "playtime_send", [](bool on) { Activity::SetSend(on); });

    // defaults like melonDS Link: the save comes from the 3DS when a game starts and goes
    // back whenever the game saves and when it stops, without questions. Earlier versions
    // started more carefully; their settings are switched over once.
    if (settings->value(QStringLiteral("defaults_version"), 0).toInt() < 2) {
        settings->setValue(QStringLiteral("write_back"), true);
        settings->setValue(QStringLiteral("write_live"), true);
        settings->setValue(QStringLiteral("write_ask"), false);
        settings->setValue(QStringLiteral("save_mode"), 1);
        settings->setValue(QStringLiteral("defaults_version"), 2);
    }

    // connection: on start, pauses, what comes from the 3DS on every connect
    auto_action = add_check(conn_menu, "autoconnect", "autoconnect", [](bool) {}, false);
    use_saved_action = add_check(conn_menu, "opt_use_saved", "use_saved", [this](bool) {
        if (use_saved_action) {
            Get().SetKnownHosts(KnownHosts(), KnownConsoles());
        }
    }, false);
    QAction* edit_saved = add_action(conn_menu, "edit_saved");
    connect(edit_saved, &QAction::triggered, this, [this] { EditSaved3DS(); });
    add_check(conn_menu, "opt_find3ds", "find_3ds", [](bool on) { Get().option_find = on; },
              false);
    add_check(conn_menu, "opt_pause_loss", "pause_on_loss", [this](bool on) { pause_on_loss = on; });
    add_check(conn_menu, "opt_pause_lid", "pause_on_lid", [this](bool on) {
        pause_on_lid = on;
        // not paused when closed: the 3DS stays awake and the game runs on
        Get().SetOptions(on ? 0 : LINK_OPT_KEEP_AWAKE);
    });
    add_check(conn_menu, "opt_blackout", "black_when_closed", [this](bool on) { blackout = on; },
              false);
    conn_menu->addSeparator();
    add_check(conn_menu, "opt_pc_input", "pc_input",
              [](bool on) { Service::HID::LinkController::SetPcInputAllowed(on); });
    // the clock: time jump (like RTChanger on the 3DS), "remove the lock", 3DS clock
    jump_hours = settings->value(QStringLiteral("time_jump_days"), 0).toInt() * 24 +
                 settings->value(QStringLiteral("time_jump_hours"), 0).toInt();
    penalty_step = settings->value(QStringLiteral("penalty_step"), 0).toInt();
    penalty_days = std::max(1, settings->value(QStringLiteral("penalty_days"), 3).toInt());
    SharedPage::SetLinkTimeJump(static_cast<s64>(jump_hours) * 3600);
    Get().SetTimeJump(static_cast<int64_t>(jump_hours) * 3600);
    connect(clock_menu, &QMenu::aboutToShow, this, [this, clock_menu] { BuildClockMenu(clock_menu); });
    clock_menu->addAction(QString()); // (filled when it opens)
    // taken from the 3DS on every connect
    add_check(take_menu, "opt_clock", "clock", [this](bool on) { ApplyClockOption(on); });
    add_check(take_menu, "opt_miis", "miis", [](bool on) { Get().option_miis = on; });
    QAction* mii_action = add_action(take_menu, "miisync");
    connect(mii_action, &QAction::triggered, this, [] { Get().RequestMiiSync(); });
    connect(take_menu, &QMenu::aboutToShow, this,
            [mii_action] { mii_action->setEnabled(Get().GetState() == State::Connected); });
    add_check(take_menu, "opt_sys", "systemdata", [](bool on) { Get().option_system_data = on; });
    // by hand: the console's own data and its settings (as Azahar's "Set Up System Files")
    take_menu->addSeparator();
    QAction* console_action = add_action(take_menu, "take_console");
    connect(console_action, &QAction::triggered, this, [this] {
        if (Get().GetState() != State::Connected) {
            QMessageBox::information(window, Q("take_console"), Q("take_console_none"));
            return;
        }
        if (Core::System::GetInstance().IsPoweredOn()) {
            QMessageBox::information(window, Q("take_console"), Q("take_console_running"));
            return;
        }
        if (QMessageBox::question(window, Q("take_console"), Q("take_console_ask")) !=
            QMessageBox::Yes) {
            return;
        }
        StartWorker([this] {
            const std::string report = CopyConsoleDataFrom3DS();
            QMetaObject::invokeMethod(window, [this, report] {
                QMessageBox::information(window, Q("take_console"),
                                         Q("take_console_done") + QStringLiteral("\n\n") +
                                             QString::fromStdString(report));
            });
        });
    });

    // the picture on the 3DS
    {
        // how the picture goes: video (H.264, the New 3DS's decoder) or tiles (any 3DS)
        QMenu* method = add_menu(video_menu, "video_method");
        auto* group = new QActionGroup(method);
        const bool h264 = settings->value(QStringLiteral("h264"), true).toBool();
        for (const bool v : {true, false}) {
            QAction* a = add_action(method, v ? "video_method_h264" : "video_method_tiles");
            a->setCheckable(true);
            a->setChecked(v == h264);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, v] {
                settings->setValue(QStringLiteral("h264"), v);
                Get().option_h264 = v;
            });
        }
        Get().option_h264 = h264;
        // (the former "Tiles: 20 a second for 30 fps games too" is gone: the rate adapts)
        Get().option_tile20 = false;
    }
    {
        // sharper / balanced / smoother - for both methods. Only the bottom screen: exact
        // (tiles) or as ever (video), unless smoother
        QMenu* tq = add_menu(video_menu, "top_quality");
        auto* group = new QActionGroup(tq);
        const int cur = std::clamp(settings->value(QStringLiteral("top_quality"), 1).toInt(), 0, 2);
        static const char* const keys[3] = {"top_quality_0", "top_quality_1", "top_quality_2"};
        for (int i = 0; i < 3; i++) {
            QAction* a = add_action(tq, keys[i]);
            a->setCheckable(true);
            a->setChecked(i == cur);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, i] {
                settings->setValue(QStringLiteral("top_quality"), i);
                Get().top_quality = i;
            });
        }
        Get().top_quality = cur;
    }
    video_menu->addSeparator();
    {
        // WiFi priority of the picture (the 3DS's buttons are always the top class)
        QMenu* prio = add_menu(video_menu, "wifi_prio");
        auto* group = new QActionGroup(prio);
        const int cur = std::clamp(settings->value(QStringLiteral("wifi_prio"), 0).toInt(), 0, 2);
        static const char* const keys[3] = {"wifi_prio_0", "wifi_prio_1", "wifi_prio_2"};
        for (const int i : {0, 2, 1}) { // from the highest to the lowest
            QAction* a = add_action(prio, keys[i]);
            a->setCheckable(true);
            a->setChecked(i == cur);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, i] {
                settings->setValue(QStringLiteral("wifi_prio"), i);
                Get().wifi_prio = i;
            });
        }
        Get().wifi_prio = cur;
    }

#ifdef _WIN32
    // OpenGL full screen without G-Sync / FreeSync (with Vulkan always so: no exclusive mode)
    add_check(pc_menu, "opt_novrr", "fullscreen_no_vrr", [this](bool on) {
        no_vrr = on;
        for (QWidget* w : QApplication::topLevelWidgets()) {
            if (w->isFullScreen() && (w == window || qobject_cast<GRenderWindow*>(w))) {
                on ? FullscreenShown(w) : FullscreenLeft(w); // at once
            }
        }
    });
#endif
    // the picture on the PC: the 3DS battery and WiFi
    {
        status_mode = std::clamp(settings->value(QStringLiteral("status_mode"), 0).toInt(), 0, 8);
        status_battery = settings->value(QStringLiteral("status_battery"), true).toBool();
        status_wifi = settings->value(QStringLiteral("status_wifi"), true).toBool();
        status_ff = settings->value(QStringLiteral("status_ff"), false).toBool();
        status_big_only = settings->value(QStringLiteral("status_big_only"), true).toBool();
        QMenu* sm = add_menu(pc_menu, "status_menu");
        connect(sm, &QMenu::aboutToShow, this, [this, sm] {
            sm->clear();
            auto* group = new QActionGroup(sm);
            // menu order; 8 = wandering over a bigger area (the same numbers as melonDS-Link)
            static const int order[] = {0, 1, 2, 8, 3, 4, 5, 6, 7};
            static const int mins[] = {5, 10, 20, 30, 60};
            for (const int m : order) {
                const QString label =
                    m == 0   ? Q("status_off")
                    : m == 1 ? Q("status_always")
                    : m == 2 ? Q("status_moving")
                    : m == 8 ? Q("status_wander")
                             : Q("status_every").replace(QStringLiteral("%1"),
                                                         QString::number(mins[m - 3]));
                QAction* a = sm->addAction(label);
                a->setCheckable(true);
                a->setChecked(m == status_mode);
                group->addAction(a);
                connect(a, &QAction::triggered, this, [this, m] {
                    status_mode = m;
                    settings->setValue(QStringLiteral("status_mode"), m);
                });
                if (m == 8) {
                    sm->addSeparator();
                }
            }
            sm->addSeparator();
            const auto line = [this, sm](const char* key, bool& value, const char* name) {
                QAction* a = sm->addAction(Q(key));
                a->setCheckable(true);
                a->setChecked(value);
                connect(a, &QAction::toggled, this, [this, &value, name](bool on) {
                    value = on;
                    settings->setValue(QString::fromLatin1(name), on);
                });
            };
            line("status_show_battery", status_battery, "status_battery");
            line("status_show_wifi", status_wifi, "status_wifi");
            line("osd_ff", status_ff, "status_ff");
            sm->addSeparator();
            line("status_big_only", status_big_only, "status_big_only");
        });
    }

    // saves and backups
    {
        QMenu* start_menu = add_menu(save_menu, "opt_save");
        QActionGroup* save_group = new QActionGroup(start_menu);
        save_mode = settings->value(QStringLiteral("save_mode"), 1).toInt();
        int mode = 0;
        for (const char* key : {"opt_save_ask", "opt_save_always", "opt_save_never"}) {
            QAction* a = add_action(start_menu, key);
            a->setCheckable(true);
            a->setChecked(mode == save_mode);
            save_group->addAction(a);
            connect(a, &QAction::triggered, this, [this, mode] {
                save_mode = mode;
                settings->setValue(QStringLiteral("save_mode"), mode);
            });
            mode++;
        }
    }
    add_check(save_menu, "opt_write", "write_back", [](bool on) { write_back = on; });
    add_check(save_menu, "opt_write_live", "write_live", [](bool on) { write_live = on; });
    add_check(save_menu, "opt_write_ask", "write_ask", [](bool on) { write_ask = on; });
    save_menu->addSeparator();
    QAction* repair_action = add_action(save_menu, "repair");
    connect(repair_action, &QAction::triggered, this, [this] {
        const u64 tid = settings->value(QStringLiteral("last_title"), 0).toULongLong();
        if (tid == 0) {
            QMessageBox::information(window, Q("write_title"), Q("repair_none"));
            return;
        }
        const QString name = QStringLiteral("%1").arg(tid, 16, 16, QLatin1Char('0')).toUpper();
        if (QMessageBox::question(window, Q("write_title"),
                                  Q("repair_ask").replace(QStringLiteral("%1"), name)) !=
            QMessageBox::Yes) {
            return;
        }
        const LinkArchiveReq ar = {LINK_ARCHIVE_USER_SAVEDATA,
                                   LINK_MEDIA_SD,
                                   static_cast<uint32_t>(tid & 0xFFFFFFFF),
                                   static_cast<uint32_t>(tid >> 32),
                                   0,
                                   0};
        uint16_t status = 0;
        bool sent = false;
        {
            // (never waits here, and never held while a box below is open: a save may be on its
            // way to the 3DS, and its end is waited for in this thread)
            std::unique_lock<std::mutex> arc_lock(Get().arc_session, std::try_to_lock);
            if (!arc_lock.owns_lock()) {
                QMessageBox::information(window, Q("write_title"), Q("repair_busy"));
                return;
            }
            sent = Get().ArcSimple(LINK_CMD_SECUREDEL, ar, "", status);
        }
        Log(fmt::format("repair: secure value of {:016X}: {} (3DS code 0x{:08X})", tid,
                        sent ? status : 999, Get().LastArcResult()));
        if (sent && status == LINK_OK) {
            QMessageBox::information(window, Q("write_title"), Q("repair_done"));
        } else {
            QMessageBox::warning(
                window, Q("write_title"),
                Q("repair_failed")
                    .replace(QStringLiteral("%1"), QString::number(sent ? status : 999)));
        }
    });
    save_menu->addSeparator();
    {
        // backups: how many of the newest, and for how many days played the first one
        backup_keep = std::max(1, settings->value(QStringLiteral("backup_keep"), 3).toInt());
        backup_days = settings->value(QStringLiteral("backup_days"), 7).toInt();
        QAction* keep = save_menu->addAction(QString());
        QAction* days = save_menu->addAction(QString());
        const auto label = [keep, days] {
            keep->setText(Q("opt_backup_keep").replace(QStringLiteral("%1"),
                                                       QString::number(backup_keep)));
            days->setText(Q("opt_backup_days").replace(QStringLiteral("%1"),
                                                       QString::number(backup_days)));
        };
        label();
        relabel.push_back(label);
        connect(keep, &QAction::triggered, this, [this, label] {
            bool ok = false;
            const int n = QInputDialog::getInt(window, Q("backups_title"),
                                               Q("opt_backup_keep_ask"), backup_keep, 1, 1000,
                                               1, &ok);
            if (ok) {
                backup_keep = n;
                settings->setValue(QStringLiteral("backup_keep"), n);
                label();
            }
        });
        connect(days, &QAction::triggered, this, [this, label] {
            bool ok = false;
            const int n = QInputDialog::getInt(window, Q("backups_title"),
                                               Q("opt_backup_days_ask"), backup_days, 0, 3650,
                                               1, &ok);
            if (ok) {
                backup_days = n;
                settings->setValue(QStringLiteral("backup_days"), n);
                label();
            }
        });
    }

    {
        // which messages Azahar shows (all by default; errors always)
        static const struct {
            Note note;
            const char* name;
            const char* key;
        } kNotes[] = {
            {Note::Connection, "no_note_connection", "notes_connection"},
            {Note::Save, "no_note_save", "notes_save"},
            {Note::Pause, "no_note_pause", "notes_pause"},
            {Note::Battery, "no_note_battery", "notes_battery"},
            {Note::Screenshot, "no_note_screenshot", "notes_screenshot"},
        };
        for (const auto& n : kNotes) {
            SetNoteShown(n.note, !settings->value(QString::fromLatin1(n.name), false).toBool());
        }
        QMenu* notes = add_menu(menu, "notes_menu");
        connect(notes, &QMenu::aboutToShow, this, [this, notes] {
            notes->clear();
            for (const auto& n : kNotes) {
                QAction* a = notes->addAction(Q(n.key));
                a->setCheckable(true);
                a->setChecked(NoteShown(n.note));
                const Note note = n.note;
                const char* name = n.name;
                connect(a, &QAction::toggled, this, [this, note, name](bool on) {
                    SetNoteShown(note, on);
                    settings->setValue(QString::fromLatin1(name), !on);
                });
            }
        });
    }

    menu->addSeparator();
    {
        QMenu* lang = add_menu(menu, "language");
        connect(lang, &QMenu::aboutToShow, this, [this, lang] {
            lang->clear();
            auto* group = new QActionGroup(lang);
            for (const auto& [code, name] :
                 {std::pair<const char*, const char*>{"en", "English"}, {"de", "Deutsch"}}) {
                QAction* a = lang->addAction(QString::fromUtf8(name));
                a->setCheckable(true);
                a->setChecked(Language() == code);
                group->addAction(a);
                const std::string c = code;
                connect(a, &QAction::triggered, this, [this, c] {
                    SetLanguage(c);
                    settings->setValue(QStringLiteral("language"), QString::fromStdString(c));
                    Retranslate();
                });
            }
        });
    }
    {
        // Debug: the log on/off (on by default) - as in melonDS-Link
        QMenu* debug = add_menu(menu, "debug");
        add_check(debug, "log_write", "log", [](bool on) { SetLogging(on); });
    }
    QAction* help_action = add_action(menu, "help");
    connect(help_action, &QAction::triggered, this, [this] { ShowHelp(); });
    disconnect_action->setEnabled(false);

    connect(connect_action, &QAction::triggered, this, &LinkUi::OnConnect);
    connect(disconnect_action, &QAction::triggered, this, &LinkUi::OnDisconnect);
    connect(auto_action, &QAction::toggled, this, &LinkUi::OnAutoConnect);

    status_label = new QLabel(window);
    status_label->setContentsMargins(4, 0, 4, 0);
    status_label->setVisible(false);
    window->statusBar()->addPermanentWidget(status_label);

    timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &LinkUi::Poll);
    timer->start(250);

    // the addresses connected to before (a 3DS found on the network among them is taken), and a
    // 3DS found at a new address: remembered for the next start
    Get().SetKnownHosts(KnownHosts(), KnownConsoles());
    Get().on_host_found = [this](const std::string& found, const std::string& console) {
        QMetaObject::invokeMethod(
            this,
            [this, found, console] {
                if (!console.empty()) {
                    QStringList ids = settings->value(QStringLiteral("known_3ds_consoles")).toStringList();
                    if (!ids.contains(QString::fromStdString(console))) {
                        ids << QString::fromStdString(console);
                        settings->setValue(QStringLiteral("known_3ds_consoles"), ids);
                    }
                }
                RememberHost(QString::fromStdString(found));
            },
            Qt::QueuedConnection);
    };
    Log("menu ready (" + SinceStart() + ")");
    if (auto_action->isChecked()) {
        // (a time jump: asked once the window is there)
        QTimer::singleShot(0, this, [this] {
            if (JumpNeutralForConnect()) {
                ConnectAutomatically();
            }
        });
    }
}

LinkUi::~LinkUi() {
    if (live_thread.joinable()) {
        live_thread.join();
    }
    // a restore under way finishes (a save half put in place is worse than a slow exit)
    for (Worker& w : workers) {
        if (w.thread.joinable()) {
            w.thread.join();
        }
    }
    workers.clear();
    // before the renderer and the HID service go away
    Get().Disconnect();
}

void LinkUi::StartWorker(std::function<void()> job) {
    ReapWorkers();
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread t([job = std::move(job), done] {
        job();
        *done = true;
    });
    workers.push_back(Worker{std::move(t), std::move(done)});
}

void LinkUi::ReapWorkers() {
    for (auto it = workers.begin(); it != workers.end();) {
        if (*it->done) {
            it->thread.join();
            it = workers.erase(it);
        } else {
            ++it;
        }
    }
}

int LinkUi::save_mode = 0;
bool LinkUi::write_live = false;
bool LinkUi::live_ok = false;
bool LinkUi::live_wrote = false;
u64 LinkUi::live_fp = 0;
qint64 LinkUi::live_changed_at = 0;
qint64 LinkUi::live_last_write = 0;
std::optional<u64> LinkUi::link_user_offset;
LinkUi* LinkUi::instance = nullptr;
bool LinkUi::write_back = false;
bool LinkUi::write_ask = true;
u64 LinkUi::loaded_program_id = 0;
u64 LinkUi::loaded_extdata_id = 0;

// a game starts or ends (both can wait in their own event loop and show questions): requests
// from the 3DS wait meanwhile - a second start or a restore must not run inside it
static int g_boot_or_end_active = 0;

namespace {
// without a Cancel button, but Esc still closed it - with the work going on behind it
class BusyDialog : public QProgressDialog {
public:
    using QProgressDialog::QProgressDialog;
    void reject() override {}

protected:
    void closeEvent(QCloseEvent* event) override {
        event->ignore();
    }
};

struct BootOrEndGuard {
    BootOrEndGuard() {
        ++g_boot_or_end_active;
    }
    ~BootOrEndGuard() {
        --g_boot_or_end_active;
    }
};
} // namespace

namespace {
bool g_finishing_save = false;
bool g_finishing_abort = false;
} // namespace

bool LinkUi::FinishingGameSave() {
    return g_finishing_save;
}

void LinkUi::AbortGameSave() {
    g_finishing_abort = true;
}

void LinkUi::FinishGameSave(QWidget* parent, u64 program_id) {
    Core::System& system = Core::System::GetInstance();
    if (g_finishing_save || !system.IsPoweredOn() || !IsVirtualConsoleGameBoy(program_id)) {
        return;
    }
    BootOrEndGuard guard;
    g_finishing_save = true;
    g_finishing_abort = false;

    const bool was_muted = Settings::values.audio_muted;
    const bool was_temporary = Settings::is_temporary_frame_limit;
    const double was_limit = Settings::temporary_frame_limit;
    Settings::values.audio_muted = true;
    Settings::temporary_frame_limit = 0; // as fast as the PC can
    Settings::is_temporary_frame_limit = true;

    BusyDialog progress(Q("vc_saving"), QString(), 0, 0, parent);
    progress.setWindowTitle(Q("write_title"));
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setMinimumDuration(0);
    progress.setCancelButton(nullptr);
    progress.setMinimumWidth(420);
    progress.show();
    Get().SetStatusText(Text("vc_saving"));

    using Clock = std::chrono::steady_clock;
    constexpr s64 GameTimeUs = 70'000'000; // (it writes every 63 s; nothing to write: until then)
    const auto began = Clock::now();
    const s64 game_began = system.CoreTiming().GetGlobalTimeUs().count();
    const u64 before = SaveFingerprint(program_id, 0);
    u64 last = before;
    auto changed_at = began, moved_at = began;
    s64 game_last = game_began;
    const char* how = "nothing to write";
    system.frame_limiter.SetFrameAdvancing(false); // (ended from a menu: it is paused)
    while (system.CoreTiming().GetGlobalTimeUs().count() - game_began < GameTimeUs) {
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto now = Clock::now();
        if (g_finishing_abort || !system.IsPoweredOn()) {
            how = "the game ended itself";
            break;
        }
        if (const u64 fp = SaveFingerprint(program_id, 0); fp != last) {
            last = fp;
            changed_at = now;
        } else if (last != before && now - changed_at > std::chrono::milliseconds(500)) {
            how = "written"; // (the save and its secure value, complete)
            break;
        }
        if (const s64 t = system.CoreTiming().GetGlobalTimeUs().count(); t != game_last) {
            game_last = t;
            moved_at = now;
        }
        if (now - began > std::chrono::seconds(90) || now - moved_at > std::chrono::seconds(5)) {
            how = "gave up"; // (too slow, or the game stands still)
            break;
        }
    }
    Log(fmt::format("save: {:016X} ended - waited until the game wrote its save: {}, {:.1f} s "
                    "({:.1f} s of the game)",
                    program_id, how, std::chrono::duration<double>(Clock::now() - began).count(),
                    (system.CoreTiming().GetGlobalTimeUs().count() - game_began) / 1e6));

    Settings::temporary_frame_limit = was_limit;
    Settings::is_temporary_frame_limit = was_temporary;
    Settings::values.audio_muted = was_muted;
    Get().SetStatusText("");
    g_finishing_save = false;
}

void LinkUi::AfterShutdown(QWidget* parent) {
    BootOrEndGuard guard;
    // the 3DS hears at once that this game ended, and its last picture is not sent again.
    // (Poll only compared "running" now and then: a game started from the 3DS while another
    // ran - the same one again too - was never reported, and the 3DS kept waiting for it)
    VideoCore::GetLinkCapture().Forget();
    Get().GameEnded();
    if (instance && instance->game_running) {
        instance->game_running = false;
        instance->game_title.clear();
        Get().SetGameName("");
    }
    if (instance) {
        instance->FinishLiveWrite(); // a write while playing must be done first
        // a time jump is still on: before playing on the 3DS, undo it / remove the lock
        if (instance->jump_hours != 0 && Get().GetState() == State::Connected) {
            QMessageBox::information(parent, Q("group_clock"),
                                     Q("jump_reminder").replace(QStringLiteral("%1"),
                                                                JumpText(instance->jump_hours)));
        }
    }
    const u64 program_id = loaded_program_id;
    const u64 extdata_id = loaded_extdata_id;
    loaded_program_id = 0;
    const bool live_session = live_ok;
    live_ok = false;
    // (the log: after a game started from the 3DS while another ran, the last save of that
    // one was not written back once - the next start then asked which save counts)
    Log(fmt::format("game ended: program {:016X}, write back {}, live {}, connected {}", program_id,
                    write_back, live_session, Get().GetState() == State::Connected));
    if (program_id == 0 || !write_back) {
        return;
    }
    if (Get().GetState() != State::Connected) {
        QMessageBox::warning(parent, Q("write_title"), Q("write_no_3ds"));
        return;
    }
    if (write_ask && !(write_live && live_session) &&
        QMessageBox::question(parent, Q("write_title"), Q("write_ask")) !=
                         QMessageBox::Yes) {
        return;
    }

    BusyDialog progress(Q("write_checking"), QString(), 0, 0, parent);
    progress.setWindowTitle(Q("write_title"));
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(0);
    progress.setCancelButton(nullptr);
    progress.setMinimumWidth(420);
    progress.show();

    SaveExportResult result;
    QEventLoop loop;
    std::thread worker([&] {
        result = ExportSaveTo3DS(
            program_id, extdata_id,
            [&progress, told = false](const std::string& text) mutable {
                if (!told && text != Text("write_checking")) {
                    told = true; // the 3DS shows it in its status line
                    Get().SetStatusText(Text("save_writing_3ds"));
                }
                QMetaObject::invokeMethod(
                    &progress,
                    [&progress, label = QString::fromStdString(text)] {
                        progress.setLabelText(label);
                    },
                    Qt::QueuedConnection);
            },
            !live_wrote); // after writes while playing, the 3DS state before is already kept
        live_wrote = false;
        if (result.outcome == SaveExportResult::Outcome::Written) {
            Get().SetStatusText(Format(Text("save_written_3ds"), ClockNow()));
        } else if (result.outcome != SaveExportResult::Outcome::NothingToDo &&
                   result.outcome != SaveExportResult::Outcome::Protected) {
            Get().SetStatusText(Text("save_not_written_3ds"));
        }
        QMetaObject::invokeMethod(&loop, "quit", Qt::QueuedConnection);
    });
    loop.exec();
    worker.join();
    QCoreApplication::processEvents();
    progress.hide(); // (close() is refused, see BusyDialog)

    const QString message = QString::fromStdString(result.message);
    switch (result.outcome) {
    case SaveExportResult::Outcome::Written:
    case SaveExportResult::Outcome::NothingToDo:
        if (instance && NoteShown(Note::Save)) {
            instance->ShowNote(message);
        }
        break;
    case SaveExportResult::Outcome::Protected:
        if (instance) {
            instance->ShowNote(message);
        }
        break;
    case SaveExportResult::Outcome::NoBaseline:
    case SaveExportResult::Outcome::Conflict:
    case SaveExportResult::Outcome::Changing:
        QMessageBox::warning(parent, Q("write_title"), message);
        break;
    case SaveExportResult::Outcome::Failed:
    default:
        QMessageBox::critical(parent, Q("write_title"),
                              Q("write_failed").replace(QStringLiteral("%1"), message));
        break;
    }
}

// the version of the game's update Azahar would use (installed in its SD card), -1: none
// encrypted: installed, but its content is encrypted - Azahar cannot use it (the game then runs
// without it)
static int PcUpdateVersion(u64 update_tid, const std::string& game_path, bool& encrypted) {
    (void)game_path;
    encrypted = false;
    const std::string tmd_path =
        Service::AM::GetTitleMetadataPath(Service::FS::MediaType::SDMC, update_tid);
    if (!FileUtil::Exists(tmd_path)) {
        return -1;
    }
    FileSys::TitleMetadata tmd;
    if (tmd.Load(tmd_path) != Loader::ResultStatus::Success) {
        return -1;
    }
    // the NCCH header of content 0: flags[7] bit 2 = no encryption
    FileUtil::IOFile app(
        Service::AM::GetTitleContentPath(Service::FS::MediaType::SDMC, update_tid, 0), "rb");
    std::array<u8, 0x200> header{};
    if (app.IsOpen() && app.ReadBytes(header.data(), header.size()) == header.size() &&
        std::memcmp(header.data() + 0x100, "NCCH", 4) == 0 && (header[0x18F] & 0x4) == 0) {
        encrypted = true;
    }
    return tmd.GetTitleVersion();
}

bool LinkUi::BeforeBoot(QWidget* parent, const QString& filename) {
    if (g_boot_or_end_active > 0) {
        return false; // (another start, or a save on its way to the 3DS, is not finished)
    }
    BootOrEndGuard guard;
    if (instance && instance->restoring) {
        // a backup is being put back (asked for on the 3DS): the game would take its save in
        // the middle of it
        QMessageBox::information(parent, Q("save_progress_title"), Q("restore_busy"));
        return false;
    }
    if (Get().GetState() != State::Connected || save_mode == 2) {
        return true;
    }
    u64 program_id = 0;
    u64 extdata_id = 0;
    const auto loader = Loader::GetLoader(filename.toStdString());
    if (!loader || loader->ReadProgramId(program_id) != Loader::ResultStatus::Success ||
        program_id == 0) {
        return true;
    }
    if (loader->ReadExtdataId(extdata_id) != Loader::ResultStatus::Success) {
        extdata_id = 0;
    }

    if (save_mode == 0) {
        QMessageBox ask(QMessageBox::Question, Q("save_ask_title"), Q("save_ask"),
                        QMessageBox::NoButton, parent);
        QPushButton* load = ask.addButton(Q("save_ask_load"), QMessageBox::AcceptRole);
        QPushButton* pc = ask.addButton(Q("save_ask_pc"), QMessageBox::RejectRole);
        ask.addButton(QMessageBox::Cancel);
        ask.setDefaultButton(load);
        ask.exec();
        if (ask.clickedButton() == pc) {
            return true;
        }
        if (ask.clickedButton() != load) {
            return false; // cancelled: no start
        }
    }

    // the game's update on the 3DS and on the PC: a save written by a newer version can be a
    // problem for an older one - say so before the save goes back and forth
    if ((program_id >> 32) == 0x00040000) {
        const u64 update_tid = (program_id & 0xFFFFFFFFull) | 0x0004000E00000000ull;
        uint16_t on_3ds = 0;
        const int known = Get().TitleVersion(update_tid, on_3ds);
        bool pc_encrypted = false;
        const int on_pc = PcUpdateVersion(update_tid, filename.toStdString(), pc_encrypted);
        bool differ = known == 1 && (on_pc != on_3ds || pc_encrypted);
        if (known == 0 && on_pc >= 0 && !pc_encrypted) {
            // no update on the 3DS: only worth a word if the game itself is there
            std::vector<uint64_t> sd, card;
            uint16_t st = 0;
            differ = Get().Titles(sd, card, st) && st == LINK_OK &&
                     (std::find(sd.begin(), sd.end(), program_id) != sd.end() ||
                      std::find(card.begin(), card.end(), program_id) != card.end());
        }
        if (known >= 0) {
            Log(fmt::format("update {:016X}: 3DS {}, PC {}", update_tid,
                            known == 1 ? fmt::format("v{}", on_3ds) : std::string("none"),
                            on_pc >= 0 ? fmt::format("v{}{}", on_pc, pc_encrypted ? " (encrypted)" : "")
                                       : std::string("none")));
        }
        if (differ) {
            const QString v3 = known == 1 ? QStringLiteral("v%1").arg(on_3ds) : Q("update_none");
            const QString vp = on_pc < 0         ? Q("update_none")
                               : pc_encrypted ? Q("update_encrypted").arg(on_pc)
                                              : QStringLiteral("v%1").arg(on_pc);
            if (QMessageBox::question(parent, Q("update_differ_title"),
                                      Q("update_differ").arg(v3, vp)) != QMessageBox::Yes) {
                return false;
            }
        }
    }

    BusyDialog progress(Q("save_reading"), QString(), 0, 0, parent);
    progress.setWindowTitle(Q("save_progress_title"));
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(0);
    progress.setCancelButton(nullptr);
    progress.setMinimumWidth(420);
    progress.show();

    std::string game_title;
    loader->ReadTitle(game_title, true);
    if (game_title.empty()) {
        game_title = fmt::format("{:016X}", program_id);
    }

    SaveImportResult result;
    SaveExportResult kept_write;
    QEventLoop loop;
    std::thread worker([&] {
        const auto show = [&progress](const std::string& text) {
            QMetaObject::invokeMethod(
                &progress,
                [&progress, label = QString::fromStdString(text)] {
                    progress.setLabelText(label);
                },
                Qt::QueuedConnection);
        };
        // played on the PC since the last sync: the question comes on the 3DS
        const auto ask = [&](const std::string& question) -> int {
            Client& c = Get();
            static std::atomic<uint32_t> next_id{
                static_cast<uint32_t>(QDateTime::currentMSecsSinceEpoch())};
            const uint32_t id = next_id++;
            show(Text("ask_on_3ds"));
            if (!c.Ask(id, game_title + "\n\n" + question)) {
                return -1; // the question did not get there: asked on the PC instead
            }
            const auto t0 = std::chrono::steady_clock::now();
            while (true) {
                int choice = 0;
                if (c.TakeAnswer(id, choice)) {
                    return choice == 0 ? 0 : 1;
                }
                if (c.GetState() != State::Connected) {
                    return -1;
                }
                if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(10)) {
                    c.CancelAsk(id); // nobody answers: nothing is replaced
                    return -1;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        };
        result = ImportSaveFrom3DS(program_id, extdata_id, show, ask);
        if (result.outcome == SaveImportResult::Outcome::KeptPC) {
            // the PC save goes to the 3DS right away (the 3DS state is in the backups)
            kept_write = ExportSaveTo3DS(program_id, extdata_id, show, false);
        }
        QMetaObject::invokeMethod(&loop, "quit", Qt::QueuedConnection);
    });
    loop.exec();
    worker.join();
    QCoreApplication::processEvents(); // drop the last label updates before closing
    progress.hide();                   // (close() is refused, see BusyDialog)

    QString message = QString::fromStdString(result.message);
    if (result.outcome == SaveImportResult::Outcome::KeptPC) {
        if (kept_write.outcome == SaveExportResult::Outcome::Written ||
            kept_write.outcome == SaveExportResult::Outcome::NothingToDo) {
            message = Q("save_kept_pc_done");
        } else {
            QMessageBox::warning(parent, Q("write_title"),
                                 Q("write_failed").replace(
                                     QStringLiteral("%1"),
                                     QString::fromStdString(kept_write.message)));
        }
    }
    switch (result.outcome) {
    case SaveImportResult::Outcome::KeptPC:
    case SaveImportResult::Outcome::Imported:
        loaded_program_id = program_id; // its save may go back to the 3DS when it stops
        loaded_extdata_id = extdata_id;
        live_ok = true;
        live_wrote = false;
        live_fp = SaveFingerprint(program_id, extdata_id);
        live_changed_at = 0;
        live_last_write = 0;
        if (instance) {
            instance->settings->setValue(QStringLiteral("last_title"),
                                         static_cast<qulonglong>(program_id));
        }
        if (instance && NoteShown(Note::Save)) {
            instance->ShowNote(message);
        }
        return true;
    case SaveImportResult::Outcome::NoSave:
        QMessageBox::information(parent, Q("save_failed_title"), message);
        return true;
    case SaveImportResult::Outcome::Failed:
    default:
        return QMessageBox::question(parent, Q("save_failed_title"),
                                     Q("save_failed").replace(QStringLiteral("%1"), message)) ==
               QMessageBox::Yes;
    }
}

// the saved 3DS ("3DS Link > Connection > Saved 3DS...": "name|address" each)
std::vector<std::pair<QString, QString>> LinkUi::Saved3DS() const {
    std::vector<std::pair<QString, QString>> out;
    for (const QString& e : settings->value(QStringLiteral("saved_3ds")).toStringList()) {
        const int bar = e.lastIndexOf(QLatin1Char('|'));
        const QString ip = (bar >= 0 ? e.mid(bar + 1) : e).trimmed();
        if (!ip.isEmpty()) {
            out.emplace_back(bar >= 0 ? e.left(bar) : QString(), ip);
        }
    }
    return out;
}

// the addresses a 3DS found on the network may be: the saved ones (if used) and the last one
std::vector<std::string> LinkUi::KnownHosts() const {
    std::vector<std::string> out;
    const QString last = settings->value(QStringLiteral("host")).toString();
    if (!last.isEmpty()) {
        out.push_back(last.toStdString());
    }
    if (use_saved_action && use_saved_action->isChecked()) {
        for (const auto& [name, ip] : Saved3DS()) {
            if (std::find(out.begin(), out.end(), ip.toStdString()) == out.end()) {
                out.push_back(ip.toStdString());
            }
        }
    }
    return out;
}

// the 3DS consoles found on the network before ("3ds-<id>"): only those are taken by the search
std::vector<std::string> LinkUi::KnownConsoles() const {
    std::vector<std::string> out;
    for (const QString& c : settings->value(QStringLiteral("known_3ds_consoles")).toStringList()) {
        out.push_back(c.toStdString());
    }
    return out;
}

void LinkUi::RememberHost(const QString& host) {
    settings->setValue(QStringLiteral("host"), host);
    Get().SetKnownHosts(KnownHosts(), KnownConsoles());
}

// on start (setting): the saved 3DS in turn if they are used, else the last address
void LinkUi::ConnectAutomatically() {
    std::vector<std::string> list;
    if (use_saved_action && use_saved_action->isChecked()) {
        for (const auto& [name, ip] : Saved3DS()) {
            list.push_back(ip.toStdString());
        }
    }
    // the address that worked last first (if it is one of them)
    const std::string last = settings->value(QStringLiteral("host")).toString().toStdString();
    if (const auto it = std::find(list.begin(), list.end(), last); it != list.end()) {
        std::rotate(list.begin(), it, std::next(it));
    }
    if (list.empty()) {
        if (last.empty()) {
            return;
        }
        list.push_back(last);
    }
    Get().SetKnownHosts(KnownHosts(), KnownConsoles());
    Get().Connect(list.front(), list);
}

void LinkUi::OnConnect() {
    bool ok = false;
    const QString last = settings->value(QStringLiteral("host")).toString();
    const QString host = QInputDialog::getText(window, Q("ask_ip_title"), Q("ask_ip"),
                                               QLineEdit::Normal, last, &ok)
                             .trimmed();
    if (!ok || host.isEmpty()) {
        return;
    }
    RememberHost(host);
    if (!JumpNeutralForConnect()) {
        return;
    }
    Get().Connect(host.toStdString());
}

// the list of saved 3DS: a name and an address each
void LinkUi::EditSaved3DS() {
    QDialog dlg(window);
    dlg.setWindowTitle(Q("edit_saved_title"));
    auto* layout = new QVBoxLayout(&dlg);
    auto* intro = new QLabel(Q("edit_saved_intro"), &dlg);
    intro->setWordWrap(true);
    layout->addWidget(intro);
    auto* table = new QTableWidget(0, 2, &dlg);
    table->setHorizontalHeaderLabels({Q("saved_name"), Q("saved_ip")});
    table->horizontalHeader()->setStretchLastSection(true);
    table->verticalHeader()->setVisible(false);
    for (const auto& [name, ip] : Saved3DS()) {
        const int r = table->rowCount();
        table->insertRow(r);
        table->setItem(r, 0, new QTableWidgetItem(name));
        table->setItem(r, 1, new QTableWidgetItem(ip));
    }
    layout->addWidget(table);
    auto* row_buttons = new QDialogButtonBox(&dlg);
    QPushButton* add = row_buttons->addButton(Q("saved_add"), QDialogButtonBox::ActionRole);
    QPushButton* remove = row_buttons->addButton(Q("saved_remove"), QDialogButtonBox::ActionRole);
    layout->addWidget(row_buttons);
    auto* ok_cancel = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    layout->addWidget(ok_cancel);
    connect(add, &QPushButton::clicked, &dlg, [table] {
        const int r = table->rowCount();
        table->insertRow(r);
        table->setItem(r, 0, new QTableWidgetItem(QString()));
        table->setItem(r, 1, new QTableWidgetItem(QString()));
        table->editItem(table->item(r, 0));
    });
    connect(remove, &QPushButton::clicked, &dlg, [table] {
        if (table->currentRow() >= 0) {
            table->removeRow(table->currentRow());
        }
    });
    connect(ok_cancel, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(ok_cancel, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    dlg.resize(460, 300);
    if (dlg.exec() != QDialog::Accepted) {
        return;
    }
    QStringList list;
    for (int r = 0; r < table->rowCount(); r++) {
        const QString name = table->item(r, 0) ? table->item(r, 0)->text().trimmed() : QString();
        const QString ip = table->item(r, 1) ? table->item(r, 1)->text().trimmed() : QString();
        if (!ip.isEmpty()) {
            list << QString(name).remove(QLatin1Char('|')) + QLatin1Char('|') + ip;
        }
    }
    settings->setValue(QStringLiteral("saved_3ds"), list);
    Get().SetKnownHosts(KnownHosts(), KnownConsoles());
}

// the clock of the 3DS for Azahar's games (3DS Link > Clock)
void LinkUi::ApplyClockOption(bool on) {
    option_clock = on;
    // the user time offset of the 3DS, kept from the last connect, so games started
    // without the 3DS see the same raw clock too; off: Azahar's own offset again
    const QVariant stored = settings->value(QStringLiteral("user_time_offset"));
    if (on && stored.isValid()) {
        link_user_offset = static_cast<u64>(stored.toULongLong());
    } else {
        link_user_offset.reset();
    }
    Service::CFG::SetLinkUserTimeOffset(link_user_offset);
}

// "1 day", "+2 days", "-3 days"
QString LinkUi::JumpText(int hours) {
    const int days = std::abs(hours) / 24;
    const int rest = std::abs(hours) % 24;
    QStringList parts;
    if (days != 0) {
        parts << Q(days == 1 ? "jump_day" : "jump_days")
                     .replace(QStringLiteral("%1"), QString::number(days));
    }
    if (rest != 0) {
        parts << Q(rest == 1 ? "jump_hour" : "jump_hours")
                     .replace(QStringLiteral("%1"), QString::number(rest));
    }
    return (hours > 0 ? QStringLiteral("+") : QStringLiteral("-")) + parts.join(QLatin1Char(' '));
}

// the game clock jumps: at once, also in the game that runs; noted for the next start and
// shown on the 3DS
void LinkUi::SetJump(int hours) {
    hours = std::clamp(hours, -3650 * 24, 3650 * 24);
    if (hours == jump_hours) {
        return;
    }
    jump_hours = hours;
    settings->setValue(QStringLiteral("time_jump_days"), hours / 24);
    settings->setValue(QStringLiteral("time_jump_hours"), hours % 24);
    SharedPage::SetLinkTimeJump(static_cast<s64>(hours) * 3600);
    Get().SetTimeJump(static_cast<int64_t>(hours) * 3600);
    Log("clock: time jump " + std::to_string(hours) + " hours");
    ShowNote(hours == 0 ? Q("jump_real")
                        : Q("jump_now").replace(QStringLiteral("%1"), JumpText(hours)));
}

// connecting with a time jump: undo it first (the 3DS would get saves of another day)
bool LinkUi::JumpNeutralForConnect() {
    if (jump_hours == 0) {
        return true;
    }
    if (QMessageBox::question(window, Q("group_clock"),
                              Q("jump_connect").replace(QStringLiteral("%1"), JumpText(jump_hours))) !=
        QMessageBox::Yes) {
        return false;
    }
    penalty_step = 0;
    settings->setValue(QStringLiteral("penalty_step"), 0);
    SetJump(0);
    return true;
}

void LinkUi::BuildClockMenu(QMenu* m) {
    m->clear();
    QAction* info = m->addAction(jump_hours == 0 ? Q("jump_none")
                                                : Q("jump_info").replace(QStringLiteral("%1"),
                                                                         JumpText(jump_hours)));
    info->setEnabled(false);
    m->addSeparator();
    connect(m->addAction(Q("jump_fwd")), &QAction::triggered, this, [this] { SetJump(jump_hours + 24); });
    connect(m->addAction(Q("jump_back")), &QAction::triggered, this, [this] { SetJump(jump_hours - 24); });
    connect(m->addAction(Q("jump_fwdh")), &QAction::triggered, this, [this] { SetJump(jump_hours + 1); });
    connect(m->addAction(Q("jump_backh")), &QAction::triggered, this, [this] { SetJump(jump_hours - 1); });
    connect(m->addAction(Q("jump_set")), &QAction::triggered, this, [this] {
        bool ok = false;
        const int d = QInputDialog::getInt(window, Q("group_clock"), Q("jump_set_ask"), jump_hours / 24,
                                           -3650, 3650, 1, &ok);
        if (ok) {
            SetJump(d * 24);
        }
    });
    QAction* real = m->addAction(Q("jump_reset"));
    real->setEnabled(jump_hours != 0);
    connect(real, &QAction::triggered, this, [this] {
        penalty_step = 0;
        settings->setValue(QStringLiteral("penalty_step"), 0);
        SetJump(0);
    });
    m->addSeparator();
    // "remove the lock" (the game's penalty after a jump back): N days behind the real time,
    // start the game once (the lock appears), then back to the real time - the lock is gone
    if (penalty_step == 0) {
        QAction* a = m->addAction(Q("penalty_1").replace(QStringLiteral("%1"), QString::number(penalty_days)));
        connect(a, &QAction::triggered, this, [this] {
            if (QMessageBox::question(window, Q("group_clock"),
                                      Q("penalty_1_ask").replace(QStringLiteral("%1"),
                                                                 QString::number(penalty_days))) !=
                QMessageBox::Yes) {
                return;
            }
            penalty_step = 1;
            settings->setValue(QStringLiteral("penalty_step"), 1);
            SetJump(-penalty_days * 24);
        });
    } else {
        QAction* a = m->addAction(Q("penalty_2"));
        connect(a, &QAction::triggered, this, [this] {
            penalty_step = 0;
            settings->setValue(QStringLiteral("penalty_step"), 0);
            SetJump(0);
            ShowNote(Q("penalty_done"));
        });
    }
    QAction* days = m->addAction(Q("penalty_days").replace(QStringLiteral("%1"), QString::number(penalty_days)));
    connect(days, &QAction::triggered, this, [this] {
        bool ok = false;
        const int d = QInputDialog::getInt(window, Q("group_clock"), Q("penalty_days_ask"),
                                           penalty_days, 1, 30, 1, &ok);
        if (ok) {
            penalty_days = d;
            settings->setValue(QStringLiteral("penalty_days"), d);
        }
    });
}

void LinkUi::OnDisconnect() {
    Get().Disconnect();
}

void LinkUi::OnAutoConnect(bool on) {
    settings->setValue(QStringLiteral("autoconnect"), on);
}

// the texts again, in the language just chosen
void LinkUi::Retranslate() {
    for (auto& [a, key] : texts) {
        a->setText(Q(key));
    }
    for (auto& [m, key] : menus) {
        m->setTitle(Q(key));
    }
    for (auto& f : relabel) {
        f();
    }
}

void LinkUi::ShowHelp() {
    // "# heading" and "- point" lines into a simple page (as in melonDS-Link)
    QString html;
    bool in_list = false;
    for (const QString& line : Q("help_text").split(QLatin1Char('\n'))) {
        if (line.startsWith(QStringLiteral("# "))) {
            if (in_list) {
                html += QStringLiteral("</ul>");
                in_list = false;
            }
            html += QStringLiteral("<h3>") + line.mid(2).toHtmlEscaped() + QStringLiteral("</h3>");
        } else if (line.startsWith(QStringLiteral("- "))) {
            if (!in_list) {
                html += QStringLiteral("<ul>");
                in_list = true;
            }
            html += QStringLiteral("<li>") + line.mid(2).toHtmlEscaped() + QStringLiteral("</li>");
        }
    }
    if (in_list) {
        html += QStringLiteral("</ul>");
    }
    QDialog dlg(window);
    dlg.setWindowTitle(Q("help_title"));
    dlg.resize(680, 620);
    auto* lay = new QVBoxLayout(&dlg);
    auto* view = new QTextBrowser(&dlg);
    view->setHtml(html);
    lay->addWidget(view);
    auto* bb = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(bb);
    dlg.exec();
}

// Azahar's picture: the render window of the game (the main window holds it, or it is a
// window of its own)
QWidget* LinkUi::RenderWidget() {
    return window->findChild<GRenderWindow*>();
}

bool LinkUi::WindowBig() {
    QWidget* r = RenderWidget();
    QWidget* top = r && r->isVisible() ? r->window() : window;
    // fullscreen, maximised, or at least three quarters of the screen wide or high
    if (top->isFullScreen() || top->isMaximized()) {
        return true;
    }
    QScreen* scr = top->screen();
    if (!scr) {
        return true;
    }
    const QRect area = scr->availableGeometry();
    const QRect mine = top->frameGeometry();
    return mine.width() >= area.width() * 3 / 4 || mine.height() >= area.height() * 3 / 4;
}

// a message: on the picture while a game runs (the status bar is gone in fullscreen),
// otherwise in the status bar
void LinkUi::ShowNote(const QString& text) {
    QWidget* r = RenderWidget();
    if (osd && r == osd_render && r->isVisible() && Core::System::GetInstance().IsPoweredOn()) {
        osd->AddMessage(text);
        return;
    }
    queued.append(text);
}

// the console and the running game, as in melonDS-Link: pause when the 3DS goes away or is
// closed (and continue when it is back), battery hints, battery/WiFi and black on the picture
void LinkUi::Console() {
    if (g_finishing_save) {
        return; // (it must run on now, whatever the 3DS does)
    }
    Client& client = Get();
    Core::System& system = Core::System::GetInstance();
    const State st = client.GetState();
    const Client::ConsoleState cs = client.GetConsoleState();
    const bool running = system.IsPoweredOn();
    const bool paused = running && system.frame_limiter.IsFrameAdvancing();
    const auto pause = [this] { QMetaObject::invokeMethod(window, "OnPauseGame"); };
    const auto resume = [this] {
        QMetaObject::invokeMethod(window, "OnResumeGame", Q_ARG(bool, false));
    };

    // the picture's boxes: made for the render window of the moment
    QWidget* r = RenderWidget();
    if (r != osd_render) {
        osd.reset(r ? new Osd(r) : nullptr);
        osd_render = r;
    }

    // the 3DS went away (app closed, WiFi gone) in the middle of a game: pause, so nothing
    // happens without a controller. Not when disconnected on purpose; closed: see below
    if (last_state == State::Connected && st == State::Connecting && pause_on_loss &&
        running && !paused && !cs.lid_closed) {
        pause();
        paused_by_loss = true;
        if (NoteShown(Note::Pause)) {
            ShowNote(Q("pause_loss"));
        }
    }
    // the 3DS Link menu is open and the 3DS says: pause the game meanwhile (no message)
    {
        const bool want = st == State::Connected && client.MenuPause();
        if (want && !paused_by_menu && running && (!paused || paused_by_loss || paused_by_lid)) {
            // (also when it is paused already since the 3DS was away: closing the menu then
            // continues the game)
            if (!paused) {
                pause();
            }
            paused_by_menu = true;
        } else if (!want && paused_by_menu) {
            paused_by_menu = false;
            if (st != State::Connected && pause_on_loss) {
                paused_by_loss = true; // gone while in the menu: stays paused like a loss
            } else if (st == State::Connected) {
                paused_by_loss = false; // the menu was closed on the 3DS: back in the game
            }
            if (!paused_by_lid && !paused_by_loss && running && paused) {
                resume();
            }
        }
    }
    if (st == State::Disconnected) {
        paused_by_loss = paused_by_lid = false;
    }
    last_state = st;
    // back in the game on the 3DS: continue
    if (client.TakeResumeRequest() && paused_by_loss) {
        paused_by_loss = false;
        if (running && paused && !paused_by_menu && !paused_by_lid) {
            resume();
            if (NoteShown(Note::Pause)) {
                ShowNote(Q("pause_resumed"));
            }
        }
    }
    // closed: pause (setting) - the 3DS says so before it goes to sleep
    if (pause_on_lid && cs.lid_closed && st != State::Disconnected && running && !paused_by_lid &&
        (!paused || paused_by_menu || paused_by_loss)) {
        // (closed with the 3DS Link menu open: paused already, but closed all the same - black)
        lid_only = !paused && !paused_by_menu;
        if (!paused) {
            pause();
        }
        paused_by_lid = true;
        if (NoteShown(Note::Pause)) {
            ShowNote(Q("pause_lid"));
        }
    }
    if (paused_by_lid && !cs.lid_closed && st == State::Connected && client.StateKnown()) {
        paused_by_lid = false;
        if (lid_only) {
            paused_by_loss = false; // (from the menu: until the 3DS is back in the game)
        }
        if (running && paused && !paused_by_menu && !paused_by_loss) {
            resume();
            if (NoteShown(Note::Pause)) {
                ShowNote(Q("pause_resumed"));
            }
        }
    }

    // battery hints at 30/20/10 % (on the PC and on the 3DS)
    if (cs.battery >= 0 && st == State::Connected) {
        if (cs.charging || cs.battery > battery_warned + 5) {
            battery_warned = 101;
        }
        for (const int th : {30, 20, 10}) {
            if (!cs.charging && cs.battery <= th && battery_warned > th) {
                const int level = cs.battery <= 10 ? 10 : cs.battery <= 20 ? 20 : 30;
                battery_warned = level;
                if (NoteShown(Note::Battery)) {
                    const char* key = level <= 10 ? "battery_10" : level <= 20 ? "battery_20" : "battery_30";
                    ShowNote(Q(key).replace(QStringLiteral("%1"), QString::number(cs.battery)));
                    const std::string t3 = Format(Text(level <= 10 ? "battery_10_3ds" : "battery_low_3ds"),
                                                  std::to_string(cs.battery), "");
                    std::thread([t3] { Get().SetStatusText(t3); }).detach();
                }
                break;
            }
        }
    }

    if (!osd) {
        return;
    }
    // battery/WiFi in the top right corner: always (fixed or moving, kind to OLEDs) or for a
    // few seconds every 5..60 minutes; only in fullscreen or a big window (setting)
    int shown = 0;
    if (cs.known && st == State::Connected && running) {
        if (status_mode == 1 || status_mode == 2) {
            shown = status_mode;
        } else if (status_mode == 8) {
            shown = 3;
        } else if (status_mode >= 3) {
            static const int mins[] = {5, 10, 20, 30, 60};
            const qint64 now_s = QDateTime::currentSecsSinceEpoch();
            if (client.ConnectionCount() != status_conn ||
                now_s - status_shown_at >= mins[status_mode - 3] * 60) {
                status_conn = client.ConnectionCount();
                status_shown_at = now_s;
            }
            if (now_s - status_shown_at < 6) {
                shown = 2;
            }
        }
        if (shown && status_big_only && !WindowBig()) {
            shown = 0;
        }
    }
    QStringList lines;
    const bool status_shown = shown != 0;
    if (jump_hours != 0 && running && (!status_big_only || WindowBig())) {
        // a time jump is on: always a line (fixed), so it is not forgotten
        lines.append(Q("jump_info").replace(QStringLiteral("%1"), JumpText(jump_hours)));
        if (!shown) {
            shown = 1;
        }
    }
    if (status_shown) {
        if (status_battery) {
            QString bat = cs.battery >= 0 ? QStringLiteral("%1 %").arg(cs.battery) : QStringLiteral("?");
            if (cs.charging) {
                bat += QStringLiteral(" ") + Q("status_charging");
            }
            lines.append(Q("osd_battery").replace(QStringLiteral("%1"), bat));
        }
        if (status_wifi) {
            static const char* const keys[] = {"wifi0", "wifi1", "wifi2", "wifi3"};
            const QString w = cs.wifi >= 0 ? Q(keys[cs.wifi]) : QStringLiteral("?");
            lines.append(Q("osd_wifi").replace(QStringLiteral("%1"), w));
        }
    }
    // fast forward from the 3DS (setting): below the others, so they keep their place
    int extra = 0;
    if (const int ff = client.FastForward(); status_ff && ff != 0 && running && !paused &&
                                             st == State::Connected &&
                                             (!status_big_only || WindowBig())) {
        lines.append(Q(ff == 2 ? "osd_ff_mute" : "osd_ff"));
        extra = lines.size() > 1 ? 1 : 0;
        if (!shown) {
            shown = 1;
        }
    }
    osd->SetStatus(lines, shown, extra);
    // closed and paused: everything black if wanted (nothing lit on an OLED)
    osd->SetBlackout(blackout && paused_by_lid && running && paused);
    osd->Update();
}

void LinkUi::ShowQueued() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (queued.isEmpty() || now < shown_until) {
        return;
    }
    window->statusBar()->showMessage(queued.takeFirst(), 7000);
    shown_until = now + 7000;
}

// While playing: when the game saved (Azahar's save files changed and then stayed the same
// for a few seconds), the save goes to the 3DS in the background - the same checked write
// as when the game stops. On a conflict or error it stops for this game.
void LinkUi::LiveWrite() {
    if (live_thread.joinable() && !live_busy) {
        live_thread.join();
        const SaveExportResult r = live_result;
        if (r.outcome == SaveExportResult::Outcome::Written) {
            live_wrote = true;
            if (NoteShown(Note::Save)) {
                ShowNote(Q("live_done"));
            }
        } else if (r.outcome == SaveExportResult::Outcome::Changing) {
            // the game saved while it was read: again once it is quiet (nothing written)
            live_changed_at = QDateTime::currentMSecsSinceEpoch();
        } else if (r.outcome == SaveExportResult::Outcome::Failed &&
                   (r.message.find(Text("save_conn_lost")) != std::string::npos ||
                    Get().GetState() != State::Connected ||
                    Get().ConnectionCount() != live_connection)) {
            // the connection broke meanwhile (the 3DS was closed, the WiFi): again once it is back
            live_changed_at = QDateTime::currentMSecsSinceEpoch();
        } else if (r.outcome == SaveExportResult::Outcome::Protected) {
            live_ok = false; // never for this game (said once)
            queued.append(QString::fromStdString(r.message));
        } else if (r.outcome != SaveExportResult::Outcome::NothingToDo) {
            live_ok = false; // nothing more while playing; the end of the game asks again
            queued.append(Q("live_stopped").replace(QStringLiteral("%1"),
                                                    QString::fromStdString(r.message)));
        }
    }
    if (!write_back || !write_live || !live_ok || loaded_program_id == 0 || live_busy ||
        Get().GetState() != State::Connected || !Core::System::GetInstance().IsPoweredOn()) {
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - live_checked_at < 2000) {
        return;
    }
    live_checked_at = now;
    const u64 fp = SaveFingerprint(loaded_program_id, loaded_extdata_id);
    if (fp != live_fp) {
        live_fp = fp; // changed: wait until it stays like this
        live_changed_at = now;
        return;
    }
    if (live_changed_at == 0 || now - live_changed_at < 5000 || now - live_last_write < 20000) {
        return;
    }
    live_changed_at = 0;
    live_last_write = now;
    live_busy = true;
    live_connection = Get().ConnectionCount();
    const u64 pid = loaded_program_id, ext = loaded_extdata_id;
    const bool backup = !live_wrote; // the first write of a session keeps the 3DS state
    live_thread = std::thread([this, pid, ext, backup] {
        live_result = ExportSaveTo3DS(
            pid, ext,
            [told = false](const std::string& step) mutable {
                // once, when something is really written (not for the first check)
                if (!told && step != Text("write_checking")) {
                    told = true;
                    Get().SetStatusText(Text("save_writing_3ds"));
                }
            },
            backup);
        if (live_result.outcome == SaveExportResult::Outcome::Written) {
            Get().SetStatusText(Format(Text("save_written_3ds"), ClockNow()));
        }
        live_busy = false;
    });
}

void LinkUi::FinishLiveWrite() {
    if (live_thread.joinable()) {
        live_thread.join();
        if (live_result.outcome == SaveExportResult::Outcome::Written) {
            live_wrote = true;
        }
        live_busy = false;
    }
}

// wishes from the 3DS: start a game from the list, end the game, send the list again
void LinkUi::HandleRemote() {
    static bool busy = false; // starting a game can show dialogs (and run this timer again)
    if (busy || g_boot_or_end_active > 0) {
        return; // (the requests stay queued)
    }
    Client& client = Get();
    Core::System& system = Core::System::GetInstance();
    if (client.TakeLibraryRequest() && game_list) {
        game_list->PopulateAsync(UISettings::values.game_dirs); // then UpdateLibrary
        client.ResendLibrary();
    }
    if (client.TakeStopRequest() && system.IsPoweredOn() && stop_action) {
        busy = true;
        stop_action->trigger();
        busy = false;
    }
    std::string bak_path;
    if (client.TakeBackupListRequest(bak_path)) {
        // the backups of a game in the 3DS list: sent from a worker
        StartWorker([this, bak_path] {
            u64 pid = 0, ext = 0;
            const auto loader = Loader::GetLoader(bak_path);
            if (!loader || loader->ReadProgramId(pid) != Loader::ResultStatus::Success) {
                pid = 0;
            }
            if (loader && loader->ReadExtdataId(ext) != Loader::ResultStatus::Success) {
                ext = 0;
            }
            std::vector<SaveBackup> list;
            if (pid != 0) {
                list = ListBackups(pid);
            }
            if (list.size() > 14) {
                list.resize(14); // what the 3DS shows
            }
            uint32_t token = 0;
            std::string text = bak_path;
            {
                std::scoped_lock lock{bak_mutex};
                token = ++bak_token;
                bak_entries = list;
                bak_program_id = pid;
                bak_extdata_id = ext;
            }
            for (const SaveBackup& b : list) {
                text += "\n" + b.label;
            }
            Get().SendBackupList(token, text);
        });
    }
    int bak_index = 0;
    uint32_t bak_tok = 0;
    if (client.TakeRestoreRequest(bak_path, bak_index, bak_tok)) {
        SaveBackup entry;
        u64 pid = 0, ext = 0;
        {
            std::scoped_lock lock{bak_mutex};
            if (bak_tok == bak_token && bak_index >= 0 &&
                bak_index < static_cast<int>(bak_entries.size())) {
                entry = bak_entries[bak_index];
                pid = bak_program_id;
                ext = bak_extdata_id;
            }
        }
        if (system.IsPoweredOn() || live_busy || restoring || pid == 0) {
            const std::string why = pid == 0 ? Text("restore_gone") : Text("restore_running");
            std::thread([why] { Get().SetStatusText(why); }).detach();
            window->statusBar()->showMessage(QString::fromStdString(why), 7000);
        } else {
            restoring = true;
            StartWorker([this, entry, pid, ext] {
                const std::string err = RestoreBackup(pid, ext, entry, [](const std::string&) {});
                Client& c = Get();
                if (err.empty()) {
                    c.SetStatusText(Text("restore_done3ds"));
                    c.NotifyUser(Text("restore_done"));
                } else {
                    c.SetStatusText(Text("restore_failed") + ": " + err);
                    c.NotifyUser(Text("restore_failed") + ": " + err);
                }
                restoring = false;
            });
        }
    }
    std::string path;
    // a game to start waits while a backup is being loaded (the game would take its save
    // from the 3DS in the middle of it)
    static std::string launch_waiting;
    if (client.TakeLaunchRequest(path)) {
        launch_waiting = path;
    }
    if (!launch_waiting.empty() && !restoring) {
        path = launch_waiting;
        launch_waiting.clear();
        const QString game = QString::fromStdString(path);
        if (!game_list || !QFileInfo::exists(game)) {
            Log("3DS: cannot start " + path + " (not found)");
            client.LaunchFailed();
            return;
        }
        busy = true;
        if (system.IsPoweredOn() && stop_action) {
            Log("3DS: another game - ending the running one first");
            stop_action->trigger(); // the 3DS asked before switching
            Log(std::string("3DS: running one ended: ") + (system.IsPoweredOn() ? "no" : "yes"));
        }
        emit game_list->GameChosen(game);
        busy = false;
        if (!system.IsPoweredOn()) {
            client.LaunchFailed(); // cancelled or failed: the 3DS stops waiting
        }
    }
}

void LinkUi::TakeScreenshot(int mode) {
    // one at a time: a new request while one is open replaces it in the renderer, which then
    // writes into the image of the dropped one (quick screenshots crashed Azahar)
    static std::atomic<bool> pending{false};
    static std::atomic<s64> pending_since{0};
    const s64 now_ms = QDateTime::currentMSecsSinceEpoch();
    if (pending.load() && now_ms - pending_since.load() < 5000) {
        return;
    }
    pending = true;
    pending_since = now_ms;
    auto& renderer = Core::System::GetInstance().GPU().Renderer();
    const u32 scale = renderer.GetResolutionScaleFactor();
    const auto layout = Layout::FrameLayoutFromResolutionScale(scale, false);
    auto image = std::make_shared<QImage>(QSize(layout.width, layout.height), QImage::Format_RGB32);
    const std::string game = game_title;
    renderer.RequestScreenshot(
        image->bits(),
        [image, layout, mode, game](bool invert_y) {
            pending = false;
            // encoding a PNG takes a moment: not on the render thread
            std::thread([image, layout, mode, game, invert_y] {
                const QImage full = GetMirroredImage(*image, false, invert_y);
                const auto part = [&full](const Common::Rectangle<u32>& r) {
                    return full.copy(static_cast<int>(r.left), static_cast<int>(r.top),
                                     static_cast<int>(r.GetWidth()), static_cast<int>(r.GetHeight()));
                };
                const QString dir = QString::fromStdString(LinkDir("Screenshots"));
                QDir().mkpath(dir);
                const QString stem =
                    QString::fromStdString(game.empty() ? std::string("Azahar") : game)
                        .replace(QRegularExpression(QStringLiteral("[\\/:*?\"<>|]")), QStringLiteral("_")) +
                    QStringLiteral(" ") +
                    QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss"));
                QString base = stem;
                // two in one second: " (2)" and so on
                const auto taken = [&dir](const QString& b) {
                    return QFile::exists(dir + QStringLiteral("/") + b + QStringLiteral(".png")) ||
                           QFile::exists(dir + QStringLiteral("/") + b + QStringLiteral(" top.png"));
                };
                for (int n = 2; taken(base) && n < 100; n++) {
                    base = stem + QStringLiteral(" (%1)").arg(n);
                }
                QString name = base + QStringLiteral(".png");
                bool ok = !full.isNull();
                if (ok && mode == LINK_SHOT_TOP) {
                    ok = part(layout.top_screen).save(dir + QStringLiteral("/") + name, "PNG");
                } else if (ok && mode == LINK_SHOT_BOTTOM) {
                    ok = part(layout.bottom_screen).save(dir + QStringLiteral("/") + name, "PNG");
                } else if (ok && mode == LINK_SHOT_SEPARATE) {
                    ok = part(layout.top_screen).save(dir + QStringLiteral("/") + base + QStringLiteral(" top.png"), "PNG") &&
                         part(layout.bottom_screen).save(dir + QStringLiteral("/") + base + QStringLiteral(" bottom.png"), "PNG");
                    name = base + QStringLiteral(" top/bottom.png");
                } else if (ok) {
                    ok = full.save(dir + QStringLiteral("/") + name, "PNG");
                }
                Client& c = Get();
                if (ok) {
                    c.NotifyUser(QString::fromStdString(Text("shot_saved")).arg(name).toStdString(),
                                 Note::Screenshot);
                    c.SetStatusText(Text("shot_saved_3ds"));
                } else {
                    c.NotifyUser(Text("shot_failed"));
                }
            }).detach();
        },
        layout);
}

void LinkUi::Poll() {
    Client& client = Get();
    ReapWorkers();
    HandleRemote();
    LiveWrite();

    // the running game, for the 3DS app
    Core::System& system = Core::System::GetInstance();
    const bool running = system.IsPoweredOn();
    if (running != game_running) {
        game_running = running;
        std::string title;
        if (running) {
            // the name the 3DS list shows, so the 3DS knows it is the game it picked
            u64 pid = 0;
            system.GetAppLoader().ReadProgramId(pid);
            const auto it = library_names.find(pid);
            if (it != library_names.end()) {
                title = it->second;
            } else {
                system.GetAppLoader().ReadTitle(title, true);
            }
        }
        client.SetGameName(title);
        game_title = title;
        shown_display.clear();
    }
    // the screen the game is on, for the log: at 30 pictures a second, 60 Hz without G-Sync /
    // FreeSync shows one picture longer about every 6 s (a 3DS makes 59.83 a second)
    if (running) {
        const QScreen* const scr = window->screen();
        if (scr) {
            const QString now = QStringLiteral("%1, %2 x %3, %4 Hz")
                                    .arg(scr->name())
                                    .arg(qRound(scr->size().width() * scr->devicePixelRatio()))
                                    .arg(qRound(scr->size().height() * scr->devicePixelRatio()))
                                    .arg(scr->refreshRate(), 0, 'f', 2);
            if (now != shown_display) {
                shown_display = now;
                Log("display: " + now.toStdString());
            }
        }
    }

    // a screenshot asked for on the 3DS (as in melonDS-Link): Azahar's own screenshot at its
    // internal resolution, top screen above the bottom one; saved in Azahar-Link/Screenshots
    int shot_mode = 0;
    if (client.TakeScreenshotRequest(shot_mode) && running) {
        TakeScreenshot(shot_mode);
    }

    // the 3DS clock: Azahar's clock offset is set so its games see the same time
    int64_t delta = 0;
    if (client.TakeConsoleClock(delta) && option_clock) {
        // Azahar's console clock (kernel/shared_page.cpp) is the UTC time + 1 h in daylight
        // saving time + the offset, counted from 1 Jan 2000 in local time (std::mktime) -
        // which adds the time zone. The same sums here, so the offset makes it the 3DS clock.
        const std::time_t now = std::time(nullptr);
        const std::tm* local = std::localtime(&now);
        const int64_t dst = (local && local->tm_isdst > 0) ? 3600 : 0;
        std::tm epoch_tm{};
        epoch_tm.tm_mday = 1;
        epoch_tm.tm_year = 100;
        epoch_tm.tm_isdst = 0;
        const int64_t zone = 946684800LL - static_cast<int64_t>(std::mktime(&epoch_tm));
        const int64_t offset = delta - dst - zone;
        uint64_t user_offset = 0;
        const bool has_user_offset = client.UserTimeOffset(user_offset);
        const std::optional<u64> new_user_offset =
            has_user_offset ? std::optional<u64>(user_offset) : std::nullopt;
        const bool offset_changes = new_user_offset != link_user_offset;
        link_user_offset = new_user_offset;
        Service::CFG::SetLinkUserTimeOffset(new_user_offset);
        if (new_user_offset) {
            settings->setValue(QStringLiteral("user_time_offset"),
                               static_cast<qulonglong>(*new_user_offset));
        }
        const bool clock_changes =
            Settings::values.init_clock.GetValue() != Settings::InitClock::SystemTime ||
            std::abs(Settings::values.init_time_offset.GetValue() - offset) > 2 ||
            (offset_changes && system.IsPoweredOn());
        if (clock_changes) {
            Settings::values.init_clock = Settings::InitClock::SystemTime;
            Settings::values.init_time_offset = offset;
            const QString when = QDateTime::fromSecsSinceEpoch(
                                     QDateTime::currentSecsSinceEpoch() + delta, Qt::UTC)
                                     .toString(QStringLiteral("dd.MM.yyyy HH:mm"));
            const std::string key = system.IsPoweredOn() ? "clock_restart" : "clock_set";
            queued.append(Q(key.c_str()).replace(QStringLiteral("%1"), when));
        }
    }

    std::string msg;
    while (client.PopMessage(msg)) {
        ShowNote(QString::fromStdString(msg));
    }
    ShowQueued();
    Console();

    const State state = client.GetState();
    disconnect_action->setEnabled(state != State::Disconnected);
    const QString jump = jump_hours == 0 ? QString()
                                        : Q("jump_info").replace(QStringLiteral("%1"), JumpText(jump_hours));
    if (state == State::Disconnected) {
        status_label->setText(jump);
        status_label->setVisible(!jump.isEmpty());
        return;
    }

    QString text;
    if (state == State::Connecting) {
        text = Q("status_connecting");
        const std::string hint = client.ConnectHint();
        if (!hint.empty()) {
            text += QStringLiteral(" ") + QString::fromStdString(hint);
        }
    } else {
        const Client::ConsoleState console = client.GetConsoleState();
        text = console.lid_closed ? Q("status_closed") : Q("status_on");
        if (console.battery >= 0) {
            text += QStringLiteral(" · ") +
                    Q("battery").replace(QStringLiteral("%1"), QString::number(console.battery));
            if (console.charging) {
                text += QStringLiteral(" (") + Q("charging") + QStringLiteral(")");
            }
        }
    }
    if (!jump.isEmpty()) {
        text += QStringLiteral(" · ") + jump;
    }
    status_label->setText(text);
    status_label->setVisible(true);
}

} // namespace Link

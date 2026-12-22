// Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>
#include <QString>
#include <discord_rpc.h>
#include <fmt/format.h>
#include "citra_qt/discord_icons.h"
#include "citra_qt/discord_impl.h"
#include "citra_qt/uisettings.h"
#include "common/common_types.h"
#include "core/core.h"
#include "core/loader/loader.h"
#include "core/loader/smdh.h"

namespace DiscordRPC {

namespace {
s64 Now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// a title as the table of icons has it: letters and digits only, without accents and case
std::u16string IconKey(QString title) {
    title.remove(QChar(0x2122)); // TM, (R), (C)
    title.remove(QChar(0x00AE));
    title.remove(QChar(0x00A9));
    std::u16string out;
    for (const QChar c : title.normalized(QString::NormalizationForm_KD).toCaseFolded()) {
        if (c.isLetterOrNumber()) {
            out += static_cast<char16_t>(c.unicode());
        }
    }
    return out;
}

// the icon by the game's title (big pictures, but only the better known games)
std::string IconUrlByTitle(const Core::System& system) {
    std::vector<u8> data;
    if (system.GetAppLoader().ReadIcon(data, true) != Loader::ResultStatus::Success ||
        !Loader::IsValidSMDH(data)) {
        return {};
    }
    Loader::SMDH smdh;
    std::memcpy(&smdh, data.data(), sizeof(smdh));
    const auto text = [](const auto& title) {
        const auto end = std::find(title.begin(), title.end(), u'\0');
        return QString::fromUtf16(title.data(), static_cast<int>(end - title.begin()));
    };
    constexpr auto Language = Loader::SMDH::TitleLanguage::English;
    for (const QString& title :
         {text(smdh.GetLongTitle(Language)), text(smdh.GetShortTitle(Language))}) {
        const std::u16string key = IconKey(title);
        const auto it = std::find_if(GAME_ICONS.begin(), GAME_ICONS.end(),
                                     [&key](const auto& icon) { return icon.first == key; });
        if (!key.empty() && it != GAME_ICONS.end()) {
            return std::string(GAME_ICONS_URL) + it->second;
        }
    }
    return {};
}

// the icon by the title id: nearly every game of the eShop, Virtual Console too (48x48)
std::string IconUrlByTitleId(const Core::System& system) {
    u64 id = 0;
    if (system.GetAppLoader().ReadProgramId(id) != Loader::ResultStatus::Success ||
        (id >> 32) != 0x00040000 || (id & 0xFF) != 0) {
        return {};
    }
    const u32 low = static_cast<u32>(id);
    const auto it = std::lower_bound(TITLE_ICONS.begin(), TITLE_ICONS.end(), low);
    if (it == TITLE_ICONS.end() || (*it & 0xFFFFFF00) != low) {
        return {};
    }
    return fmt::format("{}{}/{:016X}/icon.jpg", TITLE_ICONS_URL, TITLE_ICON_FOLDERS[*it & 0xFF],
                       id);
}

// Azahar Link: the game's icon as on the HOME Menu. Discord can only show pictures from the
// internet, so public collections are used; empty if they do not have the game.
std::string IconUrl(const Core::System& system) {
    const std::string url = IconUrlByTitle(system);
    return url.empty() ? IconUrlByTitleId(system) : url;
}
} // namespace

DiscordImpl::DiscordImpl(const Core::System& system_) : system{system_} {
    DiscordEventHandlers handlers{};

    // The number is the client ID for Citra, it's used for images and the
    // application name
    Discord_Initialize("1345366770436800533", &handlers, 1, nullptr);
}

DiscordImpl::~DiscordImpl() {
    Discord_ClearPresence();
    Discord_Shutdown();
}

void DiscordImpl::Pause() {
    Discord_ClearPresence();
}

void DiscordImpl::Update(bool is_powered_on) {
    // (the time goes on when only the settings changed)
    if (start_time == 0 || is_powered_on != was_powered_on) {
        start_time = Now();
        was_powered_on = is_powered_on;
    }
    if (!is_powered_on && UISettings::values.discord_hide_idle.GetValue()) {
        Discord_ClearPresence();
        return;
    }
    // Discord takes 128 characters. Counted in characters, not bytes: cut in the middle of one
    // (Japanese titles have 3 bytes per character), Discord would not take the text at all.
    auto truncate = [](const std::string& str) {
        QString text = QString::fromStdString(str);
        if (text.size() > 128) {
            text.truncate(125);
            text.append(QStringLiteral("..."));
        }
        return text.toStdString();
    };

    std::string title;
    std::string name;
    std::string cover;
    const bool show_game = UISettings::values.discord_show_game.GetValue();
    const bool only_game = show_game && UISettings::values.discord_only_game.GetValue();
    if (is_powered_on && show_game) {
        system.GetAppLoader().ReadTitle(title, true);
        name = truncate(title);
        title = truncate("Playing: " + title);
        // Azahar Link: the cover from GameTDB by the product code (CTR-P-AXCE -> AXCE), in the
        // language of its region (E: US, J: JA, K: KO, P/D/F/...: EN); Discord loads the URL
        if (UISettings::values.discord_show_cover.GetValue()) {
            if (UISettings::values.discord_game_icon.GetValue()) {
                cover = IconUrl(system);
            }
            std::string code;
            if (cover.empty() &&
                system.GetAppLoader().ReadProductCode(code) == Loader::ResultStatus::Success &&
                code.size() == 10 && code.compare(0, 4, "CTR-") == 0 &&
                (code[4] == 'P' || code[4] == 'N') && code.compare(6, 4, "CTAP") != 0) {
                const std::string id4 = code.substr(6, 4);
                bool ok = true;
                for (const char c : id4) {
                    ok = ok && ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'));
                }
                const char region = id4[3];
                const char* lang = region == 'E' ? "US" : region == 'J' ? "JA" : region == 'K' ? "KO" : "EN";
                if (ok) {
                    cover = std::string("https://art.gametdb.com/3ds/box/") + lang + "/" + id4 + ".png";
                }
            }
        }
    }

    DiscordRichPresence presence{};
    presence.largeImageKey = cover.empty() ? "logo" : cover.c_str();
    presence.largeImageText = cover.empty() ? "An open source emulator for the Nintendo 3DS" : title.c_str();
    if (is_powered_on && only_game && !name.empty()) {
        // only the game: Discord shows its name in place of the application's ("Playing
        // Pokémon X"), without the Azahar logo and without a second line
        presence.name = name.c_str();
        presence.largeImageText = name.c_str();
    } else {
        if (!cover.empty()) {
            presence.smallImageKey = "logo";
            presence.smallImageText = "Azahar";
        }
        if (is_powered_on && show_game) {
            presence.state = title.c_str();
        }
    }
    if (UISettings::values.discord_show_time.GetValue()) {
        presence.startTimestamp = start_time;
    }
    Discord_UpdatePresence(&presence);
}
} // namespace DiscordRPC

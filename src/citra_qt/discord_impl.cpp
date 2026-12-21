// Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <chrono>
#include <string>
#include <discord_rpc.h>
#include "citra_qt/discord_impl.h"
#include "citra_qt/uisettings.h"
#include "common/common_types.h"
#include "core/core.h"
#include "core/loader/loader.h"

namespace DiscordRPC {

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
    s64 start_time = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    auto truncate = [](const std::string& str, std::size_t maxLen = 128) -> std::string {
        if (str.length() <= maxLen) {
            return str;
        }
        return str.substr(0, maxLen - 3) + "...";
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
            std::string code;
            if (system.GetAppLoader().ReadProductCode(code) == Loader::ResultStatus::Success &&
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
    presence.startTimestamp = start_time;
    Discord_UpdatePresence(&presence);
}
} // namespace DiscordRPC

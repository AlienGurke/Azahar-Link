// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cstring>
#include <vector>
#include "common/common_types.h"
#include "common/settings.h"
#include "core/loader/loader.h"
#include "core/loader/smdh.h"
#include "video_core/utils.h"

namespace Loader {

bool IsValidSMDH(std::span<const u8> smdh_data) {
    if (smdh_data.size() < sizeof(Loader::SMDH)) {
        return false;
    }

    u32 magic;
    std::memcpy(&magic, smdh_data.data(), sizeof(u32));

    return FileUtil::MakeMagic('S', 'M', 'D', 'H') == magic;
}

bool SMDH::IsValid() const {
    return FileUtil::MakeMagic('S', 'M', 'D', 'H') == magic;
}

std::vector<u16> SMDH::GetIcon(bool large) const {
    u32 size;
    const u8* icon_data;

    if (large) {
        size = 48;
        icon_data = large_icon.data();
    } else {
        size = 24;
        icon_data = small_icon.data();
    }

    std::vector<u16> icon(size * size);
    for (u32 x = 0; x < size; ++x) {
        for (u32 y = 0; y < size; ++y) {
            u32 coarse_y = y & ~7;
            const u8* pixel = icon_data + VideoCore::GetMortonOffset(x, y, 2) + coarse_y * size * 2;
            icon[x + size * y] = (pixel[1] << 8) + pixel[0];
        }
    }
    return icon;
}

std::array<char16_t, 0x40> SMDH::GetShortTitle(Loader::SMDH::TitleLanguage language) const {
    return titles[static_cast<int>(language)].short_title;
}

std::array<char16_t, 0x80> SMDH::GetLongTitle(Loader::SMDH::TitleLanguage language) const {
    return titles[static_cast<int>(language)].long_title;
}

std::u16string SMDH::GetDisplayTitle(Loader::SMDH::TitleLanguage language) const {
    constexpr std::size_t MaxLength = 60;
    const auto text = [](const auto& title) {
        return std::u16string{title.begin(), std::find(title.begin(), title.end(), u'\0')};
    };
    const auto words = [](const std::u16string& s) {
        std::vector<std::u16string> out;
        bool in_word = false;
        for (const char16_t c : s) {
            if (c == u' ' || c == u'\n' || c == u'\r' || c == u'\t') {
                in_word = false;
                continue;
            }
            if (!in_word) {
                out.emplace_back();
                in_word = true;
            }
            out.back() += c;
        }
        return out;
    };
    const std::u16string short_text = text(GetShortTitle(language));
    const auto short_words = words(short_text);
    const auto long_words = words(text(GetLongTitle(language)));
    if (!Settings::values.full_game_names.GetValue() || short_words.empty() ||
        long_words.size() <= short_words.size()) {
        return short_text;
    }
    // ("FBI - Open source title manager": homebrew, a description and not the name)
    const std::u16string dash = u"-";
    if (std::count(long_words.begin(), long_words.end(), dash) >
        std::count(short_words.begin(), short_words.end(), dash)) {
        return short_text;
    }
    std::size_t found = 0;
    std::u16string joined;
    for (const auto& word : long_words) {
        if (found < short_words.size() && word == short_words[found]) {
            ++found;
        }
        if (!joined.empty()) {
            joined += u' ';
        }
        joined += word;
    }
    return found == short_words.size() && joined.size() <= MaxLength ? joined : short_text;
}

std::vector<SMDH::GameRegion> SMDH::GetRegions() const {
    constexpr u32 REGION_COUNT = 7;
    std::vector<GameRegion> result;
    for (u32 region = 0; region < REGION_COUNT; ++region) {
        if (region_lockout & (1 << region)) {
            result.push_back(static_cast<GameRegion>(region));
        }
    }

    return result;
}

} // namespace Loader

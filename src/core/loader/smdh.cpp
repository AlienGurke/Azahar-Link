// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cstring>
#include <string_view>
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
    // a word of a title, ready for comparing
    struct Word {
        std::u16string text; // small letters (A-Z), without TM/(R) and the marks at its end
        bool caps = true;    // only A-Z ("SMD")
        bool dash = false;   // a dash on its own
        bool dots = false;   // ended with dots ("Paper...")
        bool colon = false;
        bool small = false; // begins with a-z
    };
    const auto text = [](const auto& title) {
        return std::u16string{title.begin(), std::find(title.begin(), title.end(), u'\0')};
    };
    const auto split = [](const std::u16string& s, std::u16string& line) {
        std::vector<Word> out;
        std::size_t i = 0;
        constexpr std::u16string_view Space = u" \n\r\t";
        while ((i = s.find_first_not_of(Space, i)) != s.npos) {
            const std::size_t end = std::min(s.find_first_of(Space, i), s.size());
            line += (line.empty() ? u"" : u" ") + s.substr(i, end - i);
            Word word;
            word.small = s[i] >= u'a' && s[i] <= u'z';
            for (; i < end; ++i) {
                if (s[i] != 0x2122 && s[i] != 0x00AE) {
                    word.text += s[i];
                }
            }
            word.dash = word.text == u"-" || word.text == u"\u2013";
            while (!word.text.empty()) {
                const char16_t last = word.text.back();
                if (last == u'.' || last == 0x2026) {
                    word.dots = true;
                } else if (last == u':') {
                    word.colon = true;
                } else if (last != u',') {
                    break;
                }
                word.text.pop_back();
            }
            for (char16_t& c : word.text) {
                if (c >= u'A' && c <= u'Z') {
                    c += 32;
                } else {
                    word.caps = false;
                }
            }
            out.push_back(std::move(word));
        }
        return out;
    };
    const auto is_and = [](const Word& word) {
        for (const std::u16string_view a : {u"&", u"and", u"und", u"et", u"e", u"y"}) {
            if (word.text == a) {
                return true;
            }
        }
        return false;
    };

    const std::u16string short_text = text(GetShortTitle(language));
    std::u16string short_line, long_line;
    const std::vector<Word> a = split(short_text, short_line);
    const std::vector<Word> b = split(text(GetLongTitle(language)), long_line);
    const auto is_dash = [](const Word& word) { return word.dash; };
    // ("FBI - Open source title manager": homebrew, a description and not the name)
    if (!Settings::values.full_game_names.GetValue() || a.empty() || b.empty() ||
        long_line.size() > MaxLength ||
        std::count_if(b.begin(), b.end(), is_dash) > std::count_if(a.begin(), a.end(), is_dash)) {
        return short_text;
    }
    bool cut = false;
    std::size_t j = 0;
    for (const Word& x : a) {
        if (x.dash) {
            continue;
        }
        if (x.text.empty()) {
            cut = true;
            continue;
        }
        const std::size_t len = x.text.size();
        std::size_t hit = 0;
        for (; j < b.size() && hit == 0; j += std::max<std::size_t>(hit, 1)) {
            const Word& y = b[j];
            const bool begins = y.text.starts_with(x.text);
            if (y.text == x.text || (is_and(x) && is_and(y))) {
                hit = 1;
            } else if (begins && (x.dots || (x.caps && len >= 3))) {
                hit = 1;
                cut = true;
            } else if (x.caps && len >= 2 && len <= 5 && j + len <= b.size()) {
                std::size_t k = 0;
                while (k < len && !b[j + k].text.empty() && b[j + k].text[0] == x.text[k]) {
                    ++k;
                }
                if (k == len) {
                    hit = len;
                    cut = true;
                }
            }
            // ("Checkpoint: save manager": a description)
            if (hit == 1 && y.colon && !x.colon && j + 1 < b.size() && b[j + 1].small) {
                return short_text;
            }
        }
        if (hit == 0) {
            return short_text;
        }
    }
    return b.size() > a.size() || cut ? long_line : short_text;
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

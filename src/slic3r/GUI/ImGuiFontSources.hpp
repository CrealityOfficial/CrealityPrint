#pragma once

#include <imgui/imgui.h>
#include <string>

namespace Slic3r::GUI {

// User-supplied names can use a different script from the interface language.
class ImGuiFontSources
{
    static constexpr ImWchar common_ranges[] = {
        0x0020, 0x024F, // Basic Latin, Latin-1 and Latin Extended-A/B
        0x0300, 0x036F, // Combining diacritical marks
        0x0370, 0x03FF, // Greek and Coptic
        0x0400, 0x052F, // Cyrillic and Cyrillic Supplement
        0x1E00, 0x1EFF, // Latin Extended Additional (including Vietnamese)
        0
    };

    ImFontAtlas& atlas;
    const ImWchar* language;
    const std::string harmony_regular;
    const std::string harmony_bold;

public:
    std::string regular;
    std::string bold;

    ImGuiFontSources(ImFontAtlas& atlas, const ImWchar* language, const std::string& directory)
        : atlas(atlas), language(language),
          harmony_regular(directory + "HarmonyOS_Sans_SC_Regular.ttf"),
          harmony_bold(directory + "HarmonyOS_Sans_SC_Bold.ttf"),
          regular(harmony_regular), bold(harmony_bold)
    {
        if (language == atlas.GetGlyphRangesKorean()) {
            regular = directory + "NanumGothic-Regular.ttf";
            bold = directory + "NanumGothic-Bold.ttf";
        } else if (language == atlas.GetGlyphRangesThai()) {
            regular = directory + "NotoSansThai-Regular.ttf";
            bold = directory + "NotoSansThai-Bold.ttf";
        }
    }

    void add_ranges(ImFontAtlas::GlyphRangesBuilder& builder) const
    {
        builder.AddRanges(language);
        builder.AddRanges(atlas.GetGlyphRangesDefault());
        builder.AddRanges(common_ranges);
    }

    ImFont* add(float size, ImFontConfig config, const ImWchar* ranges, bool is_bold) const
    {
        const auto& primary = is_bold ? bold : regular;
        const auto& fallback = is_bold ? harmony_bold : harmony_regular;
        ImFont* font = atlas.AddFontFromFileTTF(primary.c_str(), size, &config, ranges);
        if (primary == fallback)
            return font;
        if (!font)
            return atlas.AddFontFromFileTTF(fallback.c_str(), size, &config, ranges);

        // ImGui keeps existing glyphs. Limit the merge to avoid adding an entire CJK atlas.
        config.MergeMode = true;
        config.DstFont = font;
        atlas.AddFontFromFileTTF(fallback.c_str(), size, &config, common_ranges);
        return font;
    }
};

} // namespace Slic3r::GUI

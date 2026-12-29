#include "slic3r/GUI/ImGuiFontSources.hpp"

#include <iostream>
#include <string_view>

static bool check_fonts(const char* directory, const char* locale, const ImWchar* language,
                        std::u32string_view native_text)
{
    ImFontAtlas atlas;
    atlas.Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight;
    Slic3r::GUI::ImGuiFontSources fonts(atlas, language, directory);
    ImFontAtlas::GlyphRangesBuilder builder;
    fonts.add_ranges(builder);
    ImVector<ImWchar> ranges;
    builder.BuildRanges(&ranges);
    ImFontConfig config;
    config.OversampleH = config.OversampleV = 1;
    for (float size : {15.f, 18.f}) {
        config.PixelSnapH = size == 18.f;
        if (!fonts.add(size, config, ranges.Data, false) || !fonts.add(size, config, ranges.Data, true))
            return false;
    }
    if (!atlas.Build() || atlas.Fonts.Size != 4)
        return false;

    // Include the full Turkish alphabet, the reported names and other shared scripts.
    const std::u32string samples =
        U"ABCÇDEFGĞHIİJKLMNOÖPRSŞTUÜVYZÂÎÛ abcçdefgğhıijklmnoöprsştuüvyzâîû "
        U"Şeffaf Turuncu Şeffaf Yeşil Tuvalet kağıdı "
        U"Łódź Příliš žluťoučký Tiếng Việt Αθήνα Привіт Москва";
    for (const ImFont* font : atlas.Fonts) {
        for (char32_t c : samples + std::u32string(native_text)) {
            if (!font->FindGlyphNoFallback(static_cast<ImWchar>(c))) {
                std::cerr << locale << ": missing U+" << std::hex << static_cast<unsigned>(c) << '\n';
                return false;
            }
        }
    }
    std::cout << locale << " OK " << atlas.TexWidth << 'x' << atlas.TexHeight << '\n';
    return true;
}

int main(int argc, char** argv)
{
    if (argc != 2)
        return 1;
    ImFontAtlas atlas;
    return check_fonts(argv[1], "en", atlas.GetGlyphRangesEnglish(), U"English") &&
           check_fonts(argv[1], "ko", atlas.GetGlyphRangesKorean(), U"한국어") &&
           check_fonts(argv[1], "th", atlas.GetGlyphRangesThai(), U"ภาษาไทย") &&
           check_fonts(argv[1], "zh", atlas.GetGlyphRangesChineseSimplifiedCommon(), U"简体中文") ? 0 : 1;
}

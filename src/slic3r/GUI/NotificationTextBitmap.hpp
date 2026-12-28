#ifndef slic3r_NotificationTextBitmap_hpp_
#define slic3r_NotificationTextBitmap_hpp_

#include "GLTexture.hpp"
#include <imgui/imgui.h>
#include <wx/dcmemory.h>
#include <wx/image.h>
#include <algorithm>
#include <cmath>
#include <string_view>

namespace Slic3r::GUI {

// A mask for the visible lines of one notification. The main ImGui atlas is
// shared by every canvas and must not be rebuilt to display user-supplied names.
class NotificationTextBitmap
{
public:
    struct Line {
        size_t end; // UTF-8 byte offset in the original paragraph
        wxString text;
        int width;
    };

    ~NotificationTextBitmap() { release_texture(); }

    void layout(std::string_view text, int size, int first_width, int width)
    {
        if (m_text == text && m_size == size && m_first_width == first_width && m_width == width)
            return;
        m_text.assign(text.data(), text.size());
        m_size = size;
        m_first_width = first_width;
        m_width = width;
        m_first_visible = std::string::npos;
        m_lines.clear();
        wxFontInfo info(wxSize(0, size));
        info.Family(wxFONTFAMILY_SWISS);
#if defined(_WIN32) || defined(__linux__)
        // Both faces are registered at startup by Label::initSysFont().
        m_hangul_font = wxFont(info.FaceName("NanumGothic"));
        info.FaceName("HarmonyOS Sans SC");
#else
        m_hangul_font = wxFont(info);
#endif
        m_font = wxFont(info);
        wxMemoryDC dc;
        dc.SetFont(m_font);

        // Search on UTF-8 character boundaries. Measure only a line-sized
        // prefix even when an imported object name is many thousands of bytes.
        std::vector<size_t> offsets;
        for (size_t i = 0; i < text.size(); ++i)
            if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80)
                offsets.push_back(i);
        offsets.push_back(text.size());
        for (size_t begin = 0; begin + 1 < offsets.size();) {
            const int available = m_lines.empty() ? first_width : width;
            const auto substring = [&](size_t end) {
                return wxString::FromUTF8(text.data() + offsets[begin], offsets[end] - offsets[begin]);
            };
            size_t lo = begin + 1, hi = lo;
            while (hi + 1 < offsets.size() && line_width(dc, substring(hi)) <= available) {
                lo = hi;
                hi = std::min(offsets.size() - 1, begin + 2 * (hi - begin));
            }
            while (lo < hi) {
                const size_t mid = lo + (hi - lo + 1) / 2;
                if (line_width(dc, substring(mid)) <= available)
                    lo = mid;
                else
                    hi = mid - 1;
            }
            wxString line = substring(lo);
            m_lines.push_back({offsets[lo], line, line_width(dc, line)});
            begin = lo;
        }
    }

    const std::vector<Line>& lines() const { return m_lines; }

    bool draw(ImVec2 origin, float row_height, size_t row_limit, ImU32 color)
    {
        ImDrawList* list = ImGui::GetWindowDrawList();
        const int count = int(std::min(row_limit, m_lines.size()));
        const int first = std::max(0, int(std::floor((list->GetClipRectMin().y - origin.y) / row_height)));
        const int end = std::min(count, int(std::ceil((list->GetClipRectMax().y - origin.y) / row_height)));
        if (first >= end)
            return true;

        if (m_first_visible != size_t(first) || m_end_visible != end || m_row_height != row_height) {
            release_texture();
            m_first_visible = std::string::npos;
            int width = 1;
            for (int i = first; i < end; ++i)
                width = std::max(width, m_lines[i].width);
            const int height = int(std::ceil((end - first) * row_height));
            // Enforce the shared budget even while old notifications await removal.
            const size_t pixel_budget = std::min(size_t(256 * 1024), (2 * 1024 * 1024 - s_live_bytes) / 4);
            if (pixel_budget == 0)
                return false;
            double scale = 1.;
            while (std::ceil(width * scale) * std::ceil(height * scale) > pixel_budget ||
                   std::max(width, height) * scale > 1024)
                scale *= 0.5;
            const int w = int(std::ceil(width * scale)), h = int(std::ceil(height * scale));
            wxBitmap bitmap(w, h, 24);
            if (!bitmap.IsOk())
                return false;
            wxMemoryDC dc(bitmap);
            dc.SetBackground(*wxBLACK_BRUSH);
            dc.Clear();
            dc.SetUserScale(scale, scale);
            dc.SetFont(m_font);
            dc.SetTextForeground(*wxWHITE);
            for (int i = first; i < end; ++i)
                line_width(dc, m_lines[i].text, row_height, (i - first) * row_height);
            dc.SelectObject(wxNullBitmap);
            wxImage image = bitmap.ConvertToImage();
            if (!image.IsOk())
                return false;
            std::vector<unsigned char> pixels(size_t(w) * h * 4, 255);
            for (size_t i = 0; i < size_t(w) * h; ++i)
                pixels[4 * i + 3] = image.GetData()[3 * i];
            if (!m_texture.load_from_raw_data(pixels, w, h, false, false))
                return false;
            m_texture_bytes = pixels.size();
            s_live_bytes += m_texture_bytes;
            m_first_visible = first;
            m_end_visible = end;
            m_row_height = row_height;
            m_extent = ImVec2(float(w / scale), float(h / scale));
        }
        const ImVec2 top(origin.x, origin.y + first * row_height);
        list->AddImage((ImTextureID)(intptr_t)m_texture.get_id(), top,
            ImVec2(top.x + m_extent.x, top.y + m_extent.y), ImVec2(0, 0), ImVec2(1, 1), color);
        return true;
    }

private:
    static bool is_hangul(wxUniChar c)
    {
        const auto u = c.GetValue();
        return (u >= 0xac00 && u <= 0xd7ff) || (u >= 0x1100 && u <= 0x11ff) ||
               (u >= 0x3130 && u <= 0x318f) || (u >= 0xa960 && u <= 0xa97f) ||
               (u >= 0xffa0 && u <= 0xffdc);
    }

    // Use identical font runs for wrapping and painting. NanumGothic maps
    // U+005C to a won sign, so it must only draw the Hangul in a mixed path.
    int line_width(wxDC& dc, const wxString& line, float row_height = 0, float top = 0) const
    {
        int x = 0;
        for (auto begin = line.begin(); begin != line.end();) {
            const bool korean = is_hangul(*begin);
            auto end = begin;
            do { ++end; } while (end != line.end() && is_hangul(*end) == korean);
            const wxString run(begin, end);
            dc.SetFont(korean ? m_hangul_font : m_font);
            if (row_height > 0)
                dc.DrawText(run, x, wxRound(top + std::max(0.f, (row_height - dc.GetCharHeight()) * .5f)));
            x += dc.GetTextExtent(run).x;
            begin = end;
        }
        return x;
    }

    void release_texture()
    {
        // Notification rendering and destruction both run on the GUI thread.
        s_live_bytes -= m_texture_bytes;
        m_texture_bytes = 0;
        m_texture.reset();
    }

    inline static size_t s_live_bytes = 0;
    size_t m_texture_bytes = 0;
    std::string m_text;
    int m_size = 0, m_first_width = 0, m_width = 0;
    wxFont m_font, m_hangul_font;
    std::vector<Line> m_lines;
    GLTexture m_texture;
    size_t m_first_visible = std::string::npos;
    int m_end_visible = 0;
    float m_row_height = 0;
    ImVec2 m_extent;
};

} // namespace Slic3r::GUI
#endif

#include "ui_icons.h"

#include <algorithm>
#include <gdiplus.h>
#include <iterator>
#include <map>

namespace {

constexpr wchar_t kFluentFace[] = L"Segoe Fluent Icons";
constexpr wchar_t kMdl2Face[] = L"Segoe MDL2 Assets";
constexpr wchar_t kSymbolFace[] = L"Segoe UI Symbol";
constexpr wchar_t kTextFace[] = L"Segoe UI";

struct IconFallback {
    wchar_t glyph, symbol, ascii;
};

constexpr IconFallback kFallbacks[] = {
    { L'\uE70F', L'\u270E', L'/' }, // Edit
    { L'\uE710', L'+', L'+' },
    { L'\uE713', L'\u2699', L'*' },
    { L'\uE72B', L'\u2190', L'<' },
    { L'\uE72C', L'\u21BB', L'R' },
    { L'\uE738', L'\u2212', L'-' },
    { L'\uE74D', L'\u00D7', L'X' },
    { L'\uE74E', L'\u2193', L'S' }, // Save
    { L'\uE768', L'\u25B6', L'>' },
    { L'\uE769', L'\u25A0', L'#' },
    { L'\uE76B', L'\u2039', L'<' },
    { L'\uE76C', L'\u203A', L'>' },
    { L'\uE7A7', L'\u21B6', L'<' }, // Previous station
    { L'\uE892', L'\u23EE', L'<' },
    { L'\uE893', L'\u23ED', L'>' },
    { L'\uE8A7', L'\u2197', L'^' },
    { L'\uE8B7', L'\u25A3', L'D' },
    { L'\uE8BB', L'\u00D7', L'X' },
    { L'\uE8C8', L'\u25AB', L'C' }, // Copy
    { L'\uE8D6', L'\u266A', L'M' },
    { L'\uE8EE', L'\u21B6', L'<' },
    { L'\uE8FD', L'\u2261', L'=' },
    { L'\uE946', L'\u2139', L'i' },
    { L'\uE95E', L'\u266B', L'M' },
    { L'\uE995', L'\u226A', L'V' }, // Volume
    { L'\uE9E9', L'\u2261', L'=' }, // Equalizer
    { L'\uEA3B', L'\u25CF', L'*' },
    { L'\uEA3F', L'\u25CB', L'o' },
    { L'\uEB9F', L'\u25A7', L'A' }, // Artwork
};

HFONT CreateIconFont(HDC dc, const wchar_t* family, int height, bool exact)
{
    const HFONT font = CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, family);
    if (!font || !exact) return font;
    const HGDIOBJ old = SelectObject(dc, font);
    wchar_t face[LF_FACESIZE]{};
    const bool matches = old && GetTextFaceW(dc, ARRAYSIZE(face), face) &&
        CompareStringOrdinal(face, -1, family, -1, TRUE) == CSTR_EQUAL;
    if (old) SelectObject(dc, old);
    if (matches) return font;
    DeleteObject(font);
    return nullptr;
}

struct IconFonts {
    IconFonts(HDC dc, int height)
        : fluent(CreateIconFont(dc, kFluentFace, height, true)),
          mdl2(CreateIconFont(dc, kMdl2Face, height, true)),
          symbol(CreateIconFont(dc, kSymbolFace, height, true)),
          text(CreateIconFont(dc, kTextFace, height, false)) {}
    IconFonts(const IconFonts&) = delete;
    IconFonts& operator=(const IconFonts&) = delete;
    ~IconFonts()
    {
        for (HFONT font : { fluent, mdl2, symbol, text }) if (font) DeleteObject(font);
    }

    HFONT fluent, mdl2, symbol, text;
};

struct ResolvedIcon {
    HFONT font;
    const wchar_t* family;
    wchar_t glyph;
};

IconFallback FindFallback(wchar_t glyph)
{
    const auto found = std::find_if(std::begin(kFallbacks), std::end(kFallbacks),
        [glyph](const auto& entry) { return entry.glyph == glyph; });
    return found == std::end(kFallbacks) ? IconFallback{ glyph, L'?', L'?' } : *found;
}

bool HasGlyph(HDC dc, HFONT font, wchar_t glyph)
{
    if (!font) return false;
    const HGDIOBJ old = SelectObject(dc, font);
    if (!old) return false;
    WORD index = 0;
    const DWORD count = GetGlyphIndicesW(dc, &glyph, 1, &index, GGI_MARK_NONEXISTING_GLYPHS);
    SelectObject(dc, old);
    return count == 1 && index != 0 && index != 0xffff;
}

ResolvedIcon ResolveIcon(HDC dc, const IconFonts& fonts, wchar_t glyph)
{
    if (HasGlyph(dc, fonts.fluent, glyph)) return { fonts.fluent, kFluentFace, glyph };
    if (HasGlyph(dc, fonts.mdl2, glyph)) return { fonts.mdl2, kMdl2Face, glyph };
    const auto fallback = FindFallback(glyph);
    if (HasGlyph(dc, fonts.symbol, fallback.symbol)) return { fonts.symbol, kSymbolFace, fallback.symbol };
    const HFONT text = fonts.text ? fonts.text : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    return { text, kTextFace, fallback.ascii };
}

const IconFonts& FontsAtSize(HDC dc, int height)
{
    // Keep reusable font handles for each UI drawing thread and DPI-scaled size.
    thread_local std::map<int, IconFonts> fonts;
    height = (std::max)(1, height);
    return fonts.try_emplace(height, dc, height).first->second;
}

}

void DrawUiIcon(HDC dc, RECT bounds, wchar_t glyph, int pixelHeight, COLORREF ink)
{
    if (!dc || !glyph || IsRectEmpty(&bounds)) return;
    const auto icon = ResolveIcon(dc, FontsAtSize(dc, pixelHeight), glyph);
    const auto oldFont = SelectObject(dc, icon.font);
    const int oldMode = SetBkMode(dc, TRANSPARENT);
    const COLORREF oldColor = SetTextColor(dc, ink);
    DrawTextW(dc, &icon.glyph, 1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SetTextColor(dc, oldColor);
    SetBkMode(dc, oldMode);
    if (oldFont) SelectObject(dc, oldFont);
}

int MeasureUiIconWidth(HDC dc, wchar_t glyph, int pixelHeight)
{
    if (!dc || !glyph) return 0;
    const auto icon = ResolveIcon(dc, FontsAtSize(dc, pixelHeight), glyph);
    const auto oldFont = SelectObject(dc, icon.font);
    SIZE size{};
    GetTextExtentPoint32W(dc, &icon.glyph, 1, &size);
    if (oldFont) SelectObject(dc, oldFont);
    return size.cx;
}

void DrawUiIcon(Gdiplus::Graphics& graphics, const RECT& bounds, wchar_t glyph, float pixelHeight, COLORREF ink)
{
    if (!glyph || IsRectEmpty(&bounds) || pixelHeight <= 0) return;
    const auto fallback = FindFallback(glyph);
    ResolvedIcon icon{ nullptr, kTextFace, fallback.ascii };
    if (const HDC dc = CreateCompatibleDC(nullptr)) {
        icon = ResolveIcon(dc, FontsAtSize(dc, static_cast<int>(pixelHeight)), glyph);
        DeleteDC(dc);
    }
    Gdiplus::StringFormat format;
    format.SetAlignment(Gdiplus::StringAlignmentCenter);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    const Gdiplus::RectF area(static_cast<float>(bounds.left), static_cast<float>(bounds.top),
        static_cast<float>(bounds.right - bounds.left), static_cast<float>(bounds.bottom - bounds.top));
    const Gdiplus::SolidBrush brush(Gdiplus::Color(255, GetRValue(ink), GetGValue(ink), GetBValue(ink)));
    const Gdiplus::FontFamily family(icon.family);
    if (family.GetLastStatus() == Gdiplus::Ok) {
        const Gdiplus::Font font(&family, pixelHeight, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        if (font.GetLastStatus() == Gdiplus::Ok &&
            graphics.DrawString(&icon.glyph, 1, &font, area, &format, &brush) == Gdiplus::Ok) return;
    }
    const Gdiplus::Font font(Gdiplus::FontFamily::GenericSansSerif(), pixelHeight,
        Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    graphics.DrawString(&fallback.ascii, 1, &font, area, &format, &brush);
}

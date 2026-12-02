#pragma once

#include <windows.h>

namespace Gdiplus { class Graphics; }

void DrawUiIcon(HDC dc, RECT bounds, wchar_t glyph, int pixelHeight, COLORREF ink);
int MeasureUiIconWidth(HDC dc, wchar_t glyph, int pixelHeight);
void DrawUiIcon(Gdiplus::Graphics& graphics, const RECT& bounds, wchar_t glyph, float pixelHeight, COLORREF ink);

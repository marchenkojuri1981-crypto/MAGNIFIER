#include "system_pointer.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace {

// Рисует указатель дважды на прозрачной чёрной картинке: целиком и только его маску.
// По этим двум картинкам видно всё: где указатель прозрачен, где закрашивает экран,
// а где переворачивает его цвет.
bool DrawPointer(HICON icon, int width, int height, int hotspot_x, int hotspot_y, PointerLayers& out) {
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // строки идут сверху вниз
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) {
        return false;
    }

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (dib && bits) {
        const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
        const size_t bytes = count * sizeof(uint32_t);
        std::vector<uint32_t> normal(count);
        std::vector<uint32_t> mask(count);

        HGDIOBJ old_bitmap = SelectObject(dc, dib);
        std::memset(bits, 0, bytes);
        if (DrawIconEx(dc, 0, 0, icon, width, height, 0, nullptr, DI_NORMAL)) {
            GdiFlush();
            std::memcpy(normal.data(), bits, bytes);

            std::memset(bits, 0, bytes);
            const bool have_mask = DrawIconEx(dc, 0, 0, icon, width, height, 0, nullptr, DI_MASK) != FALSE;
            GdiFlush();
            if (have_mask) {
                std::memcpy(mask.data(), bits, bytes);
            }

            ok = PointerLayersFromDrawnIcon(width, height, normal.data(), have_mask ? mask.data() : nullptr,
                hotspot_x, hotspot_y, out);
        }
        SelectObject(dc, old_bitmap);
    }

    if (dib) {
        DeleteObject(dib);
    }
    DeleteDC(dc);
    return ok;
}

} // namespace

bool ReadPointerWithGdi(HCURSOR cursor, PointerLayers& out) {
    if (!cursor) {
        return false;
    }

    // Работаем с копией: программа, которой принадлежит указатель, может уничтожить его
    // в любой момент. Если копию сделать не удалось, пробуем сам указатель.
    HICON copy = CopyIcon(cursor);
    HICON icon = copy ? copy : cursor;

    bool ok = false;
    ICONINFO info{};
    if (GetIconInfo(icon, &info)) {
        int width = 0;
        int height = 0;
        BITMAP bitmap{};
        if (info.hbmColor && GetObjectW(info.hbmColor, sizeof(bitmap), &bitmap) != 0) {
            width = bitmap.bmWidth;
            height = bitmap.bmHeight;
        } else if (info.hbmMask && GetObjectW(info.hbmMask, sizeof(bitmap), &bitmap) != 0) {
            // У одноцветного указателя картинка одна, двойной высоты: сверху маска «И»,
            // под ней маска «исключающее или».
            width = bitmap.bmWidth;
            height = info.hbmColor ? bitmap.bmHeight : bitmap.bmHeight / 2;
        }
        if (info.hbmColor) {
            DeleteObject(info.hbmColor);
        }
        if (info.hbmMask) {
            DeleteObject(info.hbmMask);
        }

        if (width > 0 && height > 0 && width <= kPointerMaxSide && height <= kPointerMaxSide) {
            ok = DrawPointer(icon, width, height, static_cast<int>(info.xHotspot), static_cast<int>(info.yHotspot), out);
        }
    }

    if (copy) {
        DestroyIcon(copy);
    }
    return ok;
}

// Проверки, которым нужна настоящая Windows (годится и Wine): чтение указателя мыши через GDI,
// отрисовка указателя и плашек через Direct3D, получение формы указателя при захвате экрана.
//
// Запуск без параметров; код возврата 0 — всё сошлось, 1 — есть ошибки. В GitHub Actions итоги
// дополнительно выводятся заметками на страницу запуска (строки «::notice::» и «::error::»).
// Сообщения программы — на английском: консоль сборочной машины кириллицу не показывает.

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "capture_engine.h"
#include "magnifier_window.h"
#include "monitor_manager.h"
#include "pointer_layers.h"
#include "system_pointer.h"

using Microsoft::WRL::ComPtr;

namespace {

int g_checks = 0;
int g_failures = 0;
bool g_actions = false;

// Знаки, которые GitHub Actions понимает в своих командах по-особому.
std::string Escaped(const std::string& text) {
    std::string out;
    for (const char symbol : text) {
        if (symbol == '%') {
            out += "%25";
        } else if (symbol == '\n') {
            out += "%0A";
        } else if (symbol == '\r') {
            out += "%0D";
        } else {
            out += symbol;
        }
    }
    return out;
}

void Fail(const char* expression, int line, const std::string& details) {
    ++g_failures;
    std::printf("FAILED line %d: %s %s\n", line, expression, details.c_str());
    if (g_actions && g_failures <= 8) {
        std::printf("::error title=pointer test::line %d: %s %s\n", line, Escaped(expression).c_str(),
            Escaped(details).c_str());
    }
}

#define CHECK(condition)                                  \
    do {                                                  \
        ++g_checks;                                       \
        if (!(condition)) {                               \
            Fail(#condition, __LINE__, std::string());    \
        }                                                 \
    } while (false)

#define CHECK_MSG(condition, details)                     \
    do {                                                  \
        ++g_checks;                                       \
        if (!(condition)) {                               \
            Fail(#condition, __LINE__, (details));        \
        }                                                 \
    } while (false)

void Note(const std::string& text) {
    std::printf("%s\n", text.c_str());
    if (g_actions) {
        std::printf("::notice title=pointer test::%s\n", Escaped(text).c_str());
    }
}

void Warn(const std::string& text) {
    std::printf("WARNING: %s\n", text.c_str());
    if (g_actions) {
        std::printf("::warning title=pointer test::%s\n", Escaped(text).c_str());
    }
}

int Blue(uint32_t pixel) { return static_cast<int>(pixel & 0xFF); }
int Green(uint32_t pixel) { return static_cast<int>((pixel >> 8) & 0xFF); }
int Red(uint32_t pixel) { return static_cast<int>((pixel >> 16) & 0xFF); }
int Alpha(uint32_t pixel) { return static_cast<int>(pixel >> 24); }

std::string Hex(uint32_t pixel) {
    char buffer[16]{};
    std::snprintf(buffer, sizeof(buffer), "%08X", static_cast<unsigned>(pixel));
    return buffer;
}

bool Near(int value, int expected, int tolerance) {
    return value >= expected - tolerance && value <= expected + tolerance;
}

bool NearColor(uint32_t pixel, int red, int green, int blue, int tolerance) {
    return Near(Red(pixel), red, tolerance) && Near(Green(pixel), green, tolerance) &&
        Near(Blue(pixel), blue, tolerance);
}

struct Stats {
    int opaque{0};
    int partial{0};
    int clear{0};
    int invert{0};
};

Stats CountPixels(const PointerLayers& layers) {
    Stats stats;
    for (size_t i = 0; i < layers.color.size(); ++i) {
        const int alpha = Alpha(layers.color[i]);
        const bool inverts = layers.HasInvert() && (layers.invert[i] & 0x00FFFFFFu) != 0;
        if (alpha == 255) {
            ++stats.opaque;
        } else if (alpha != 0) {
            ++stats.partial;
        } else if (inverts) {
            ++stats.invert;
        } else {
            ++stats.clear;
        }
    }
    return stats;
}

std::string Describe(const PointerLayers& layers) {
    const Stats stats = CountPixels(layers);
    return std::to_string(layers.width) + "x" + std::to_string(layers.height) +
        " hot " + std::to_string(layers.hotspot_x) + "," + std::to_string(layers.hotspot_y) +
        " opaque " + std::to_string(stats.opaque) + " partial " + std::to_string(stats.partial) +
        " invert " + std::to_string(stats.invert) + " clear " + std::to_string(stats.clear);
}

uint32_t ColorAt(const PointerLayers& layers, int x, int y) {
    return layers.color[static_cast<size_t>(y) * static_cast<size_t>(layers.width) + static_cast<size_t>(x)];
}

uint32_t InvertAt(const PointerLayers& layers, int x, int y) {
    if (!layers.HasInvert()) {
        return 0;
    }
    return layers.invert[static_cast<size_t>(y) * static_cast<size_t>(layers.width) + static_cast<size_t>(x)];
}

// ---------------------------------------------------------------------------------------------
// Указатели для проверок
// ---------------------------------------------------------------------------------------------

// Картинка указателя с собственной прозрачностью (строки сверху вниз, цвет на прозрачность
// не умножен): белый непрозрачный квадрат в середине, над ним полупрозрачная красная полоса,
// под ним полупрозрачная чёрная «тень», остальное прозрачно.
std::vector<uint32_t> AlphaCursorPixels(int side) {
    std::vector<uint32_t> pixels(static_cast<size_t>(side) * static_cast<size_t>(side), 0);
    for (int y = 0; y < side; ++y) {
        for (int x = side / 4; x < side * 3 / 4; ++x) {
            uint32_t value = 0;
            if (y >= side / 8 && y < side / 4) {
                value = 0x80FF0000u;
            } else if (y >= side / 4 && y < side * 3 / 4) {
                value = 0xFFFFFFFFu;
            } else if (y >= side * 3 / 4 && y < side * 7 / 8) {
                value = 0x60000000u;
            }
            pixels[static_cast<size_t>(y) * static_cast<size_t>(side) + static_cast<size_t>(x)] = value;
        }
    }
    return pixels;
}

void Put16(std::vector<uint8_t>& out, unsigned value) {
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void Put32(std::vector<uint8_t>& out, uint32_t value) {
    Put16(out, value & 0xFFFF);
    Put16(out, value >> 16);
}

// Загружает указатель из файла .cur с картинкой 32 бита на точку и пустой маской «И». Так
// устроены указатели, которые Windows создаёт сама, когда в «Специальных возможностях» меняют
// размер или цвет указателя. Именно их прежняя версия лупы рисовала на чёрном квадрате.
HCURSOR LoadAlphaCursorFromFile(int side, int hot_x, int hot_y) {
    const std::vector<uint32_t> pixels = AlphaCursorPixels(side);
    const uint32_t image_bytes = static_cast<uint32_t>(side) * static_cast<uint32_t>(side) * 4u;
    const uint32_t mask_bytes = (static_cast<uint32_t>(side + 31) / 32u) * 4u * static_cast<uint32_t>(side);

    std::vector<uint8_t> file;
    Put16(file, 0);
    Put16(file, 2); // это указатель, а не значок
    Put16(file, 1);
    file.push_back(static_cast<uint8_t>(side >= 256 ? 0 : side));
    file.push_back(static_cast<uint8_t>(side >= 256 ? 0 : side));
    file.push_back(0);
    file.push_back(0);
    Put16(file, static_cast<unsigned>(hot_x));
    Put16(file, static_cast<unsigned>(hot_y));
    Put32(file, 40u + image_bytes + mask_bytes);
    Put32(file, 22);

    Put32(file, 40);
    Put32(file, static_cast<uint32_t>(side));
    Put32(file, static_cast<uint32_t>(side) * 2u); // высота вместе с маской
    Put16(file, 1);
    Put16(file, 32);
    Put32(file, 0);
    Put32(file, image_bytes + mask_bytes);
    Put32(file, 0);
    Put32(file, 0);
    Put32(file, 0);
    Put32(file, 0);
    for (int y = side - 1; y >= 0; --y) { // в файле строки идут снизу вверх
        for (int x = 0; x < side; ++x) {
            Put32(file, pixels[static_cast<size_t>(y) * static_cast<size_t>(side) + static_cast<size_t>(x)]);
        }
    }
    file.insert(file.end(), mask_bytes, 0); // маска «И» пуста

    wchar_t directory[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, directory) == 0) {
        return nullptr;
    }
    const std::wstring path = std::wstring(directory) + L"em_pointer_test_" + std::to_wstring(GetCurrentProcessId()) +
        L"_" + std::to_wstring(side) + L".cur";
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    DWORD written = 0;
    const BOOL stored = WriteFile(handle, file.data(), static_cast<DWORD>(file.size()), &written, nullptr);
    CloseHandle(handle);

    HCURSOR cursor = nullptr;
    if (stored && written == file.size()) {
        cursor = static_cast<HCURSOR>(LoadImageW(nullptr, path.c_str(), IMAGE_CURSOR, 0, 0, LR_LOADFROMFILE));
    }
    DeleteFileW(path.c_str());
    return cursor;
}

HBITMAP MakeColorBitmap(int side, const std::vector<uint32_t>& pixels) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = side;
    info.bmiHeader.biHeight = -side;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap && bits) {
        std::memcpy(bits, pixels.data(), pixels.size() * sizeof(uint32_t));
    }
    return bitmap;
}

HCURSOR MakeCursor(HBITMAP mask, HBITMAP color, int hot_x, int hot_y) {
    if (!mask) {
        return nullptr;
    }
    ICONINFO info{};
    info.fIcon = FALSE;
    info.xHotspot = static_cast<DWORD>(hot_x);
    info.yHotspot = static_cast<DWORD>(hot_y);
    info.hbmMask = mask;
    info.hbmColor = color;
    return static_cast<HCURSOR>(CreateIconIndirect(&info));
}

// Тот же указатель с прозрачностью, но созданный в памяти.
HCURSOR MakeAlphaCursor(int side, int hot_x, int hot_y) {
    HBITMAP color = MakeColorBitmap(side, AlphaCursorPixels(side));
    const std::vector<uint8_t> empty(static_cast<size_t>((side + 15) / 16 * 2) * static_cast<size_t>(side), 0);
    HBITMAP mask = CreateBitmap(side, side, 1, 1, empty.data());
    HCURSOR cursor = color ? MakeCursor(mask, color, hot_x, hot_y) : nullptr;
    if (color) {
        DeleteObject(color);
    }
    if (mask) {
        DeleteObject(mask);
    }
    return cursor;
}

constexpr int kSmallSide = 32;

// Одноцветный указатель 32x32 из четырёх четвертей: чёрная, белая, прозрачная, переворот цвета.
HCURSOR MakeMonoCursor(int hot_x, int hot_y) {
    std::vector<uint8_t> bits(static_cast<size_t>(4 * kSmallSide * 2), 0);
    for (int y = 0; y < kSmallSide; ++y) {
        uint8_t* and_row = bits.data() + static_cast<size_t>(y) * 4;
        uint8_t* xor_row = bits.data() + static_cast<size_t>(y + kSmallSide) * 4;
        if (y >= kSmallSide / 2) {
            and_row[0] = and_row[1] = and_row[2] = and_row[3] = 0xFF;
        }
        xor_row[2] = xor_row[3] = 0xFF;
    }
    HBITMAP mask = CreateBitmap(kSmallSide, kSmallSide * 2, 1, 1, bits.data());
    HCURSOR cursor = MakeCursor(mask, nullptr, hot_x, hot_y);
    if (mask) {
        DeleteObject(mask);
    }
    return cursor;
}

// Цветной указатель 32x32 без собственной прозрачности, с маской: синяя четверть, чёрная
// четверть, прозрачная четверть и четверть, переворачивающая цвет экрана.
HCURSOR MakeMaskedCursor(int hot_x, int hot_y) {
    std::vector<uint32_t> pixels(static_cast<size_t>(kSmallSide) * kSmallSide, 0);
    std::vector<uint8_t> mask_bits(static_cast<size_t>(4 * kSmallSide), 0);
    for (int y = 0; y < kSmallSide; ++y) {
        for (int x = 0; x < kSmallSide; ++x) {
            uint32_t value = 0;
            if (y < kSmallSide / 2 && x < kSmallSide / 2) {
                value = 0x000000FFu;
            } else if (y >= kSmallSide / 2 && x >= kSmallSide / 2) {
                value = 0x00FFFFFFu;
            }
            pixels[static_cast<size_t>(y) * kSmallSide + static_cast<size_t>(x)] = value;
        }
        if (y >= kSmallSide / 2) {
            uint8_t* row = mask_bits.data() + static_cast<size_t>(y) * 4;
            row[0] = row[1] = row[2] = row[3] = 0xFF;
        }
    }
    HBITMAP color = MakeColorBitmap(kSmallSide, pixels);
    HBITMAP mask = CreateBitmap(kSmallSide, kSmallSide, 1, 1, mask_bits.data());
    HCURSOR cursor = color ? MakeCursor(mask, color, hot_x, hot_y) : nullptr;
    if (color) {
        DeleteObject(color);
    }
    if (mask) {
        DeleteObject(mask);
    }
    return cursor;
}

void PumpMessages() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// Передвигает указатель так, как это делает настоящая мышь. На машине без мыши (сборочный
// сервер) Windows не показывает указатель вовсе, пока не получит хотя бы одно такое движение.
void MoveMouse(int x, int y) {
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = std::max(2, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    const int height = std::max(2, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = static_cast<LONG>((static_cast<long long>(x - left) * 65535) / (width - 1));
    input.mi.dy = static_cast<LONG>((static_cast<long long>(y - top) * 65535) / (height - 1));
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &input, sizeof(input));
}

bool PointerShown() {
    CURSORINFO info{};
    info.cbSize = sizeof(info);
    return GetCursorInfo(&info) && (info.flags & CURSOR_SHOWING) && info.hCursor;
}

// Добивается, чтобы система показывала указатель: без этого часть проверок невозможна.
bool WakePointer() {
    POINT position{};
    GetCursorPos(&position);
    for (int attempt = 0; attempt < 20 && !PointerShown(); ++attempt) {
        MoveMouse(position.x + (attempt % 2 ? 6 : -6), position.y + (attempt % 2 ? 3 : -3));
        PumpMessages();
        Sleep(50);
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
    return PointerShown();
}

// ---------------------------------------------------------------------------------------------
// 1. Чтение указателя через GDI
// ---------------------------------------------------------------------------------------------

// Проверяет слои, полученные из указателя AlphaCursorPixels. Главное здесь — прозрачные углы
// и края: на их месте прежняя версия рисовала чёрный квадрат.
void CheckAlphaLayers(const std::string& how, const PointerLayers& layers, int side, int hot_x, int hot_y) {
    const int width = layers.width;
    const int height = layers.height;
    auto at = [&](double fx, double fy) {
        const int x = std::min(width - 1, static_cast<int>(fx * width));
        const int y = std::min(height - 1, static_cast<int>(fy * height));
        return ColorAt(layers, x, y);
    };

    CHECK_MSG(!layers.HasInvert(), how);
    CHECK_MSG(Alpha(at(0.0, 0.0)) == 0, how + " corner " + Hex(at(0.0, 0.0)));
    CHECK_MSG(Alpha(at(0.999, 0.0)) == 0, how + " corner " + Hex(at(0.999, 0.0)));
    CHECK_MSG(Alpha(at(0.0, 0.999)) == 0, how + " corner " + Hex(at(0.0, 0.999)));
    CHECK_MSG(Alpha(at(0.999, 0.999)) == 0, how + " corner " + Hex(at(0.999, 0.999)));
    CHECK_MSG(Alpha(at(0.1, 0.5)) == 0, how + " side " + Hex(at(0.1, 0.5)));
    CHECK_MSG(at(0.5, 0.5) == 0xFFFFFFFFu, how + " centre " + Hex(at(0.5, 0.5)));

    // Полупрозрачные точки: цвет должен быть уже умножен на непрозрачность.
    const uint32_t band = at(0.5, 3.0 / 16.0);
    CHECK_MSG(Near(Alpha(band), 0x80, 2) && Near(Red(band), 0x80, 3) && Green(band) <= 3 && Blue(band) <= 3,
        how + " band " + Hex(band));
    const uint32_t shadow = at(0.5, 13.0 / 16.0);
    CHECK_MSG(Near(Alpha(shadow), 0x60, 2) && Red(shadow) <= 3 && Green(shadow) <= 3 && Blue(shadow) <= 3,
        how + " shadow " + Hex(shadow));

    if (width == side && height == side) {
        const Stats stats = CountPixels(layers);
        CHECK_MSG(stats.opaque == (side / 2) * (side / 2), how + " " + Describe(layers));
        CHECK_MSG(stats.partial == 2 * (side / 2) * (side / 8), how + " " + Describe(layers));
        CHECK_MSG(stats.invert == 0, how + " " + Describe(layers));
        CHECK_MSG(layers.hotspot_x == hot_x && layers.hotspot_y == hot_y, how + " " + Describe(layers));
    }
}

void TestGdiPointers() {
    std::string summary = "GDI pointer reading:";

    // Указатели с собственной прозрачностью и пустой маской.
    const int sides[] = {32, 48, 64, 128, 256};
    for (const int side : sides) {
        for (int from_file = 0; from_file < 2; ++from_file) {
            const std::string how = std::string(from_file ? "cur-file " : "in-memory ") + std::to_string(side);
            const int hot_x = side / 8;
            const int hot_y = side / 4 + 1;
            HCURSOR cursor = from_file ? LoadAlphaCursorFromFile(side, hot_x, hot_y) : MakeAlphaCursor(side, hot_x, hot_y);
            CHECK_MSG(cursor != nullptr, how);
            if (!cursor) {
                continue;
            }
            PointerLayers layers;
            const bool read = ReadPointerWithGdi(cursor, layers);
            CHECK_MSG(read, how);
            if (read) {
                CheckAlphaLayers(how, layers, side, hot_x, hot_y);
                if (layers.width != side || layers.height != side) {
                    summary += " [" + how + " resized to " + std::to_string(layers.width) + "x" +
                        std::to_string(layers.height) + "]";
                }
            }
            DestroyCursor(cursor);
        }
    }
    summary += " alpha cursors with empty mask 32..256 ok;";

    // Одноцветный указатель: чёрное, белое, прозрачное, переворот.
    if (HCURSOR cursor = MakeMonoCursor(7, 9)) {
        PointerLayers layers;
        const bool read = ReadPointerWithGdi(cursor, layers);
        CHECK(read);
        if (read) {
            CHECK_MSG(layers.width == kSmallSide && layers.height == kSmallSide, Describe(layers));
            if (layers.width == kSmallSide && layers.height == kSmallSide) {
                CHECK_MSG(ColorAt(layers, 4, 4) == 0xFF000000u, Hex(ColorAt(layers, 4, 4)));
                CHECK_MSG(ColorAt(layers, 28, 4) == 0xFFFFFFFFu, Hex(ColorAt(layers, 28, 4)));
                CHECK_MSG(ColorAt(layers, 4, 28) == 0 && InvertAt(layers, 4, 28) == 0, Hex(ColorAt(layers, 4, 28)));
                CHECK_MSG(ColorAt(layers, 28, 28) == 0 && InvertAt(layers, 28, 28) == 0xFFFFFFFFu,
                    Hex(ColorAt(layers, 28, 28)) + " " + Hex(InvertAt(layers, 28, 28)));
                const Stats stats = CountPixels(layers);
                CHECK_MSG(stats.opaque == 512 && stats.invert == 256 && stats.clear == 256 && stats.partial == 0,
                    Describe(layers));
                CHECK_MSG(layers.hotspot_x == 7 && layers.hotspot_y == 9, Describe(layers));
            }
            summary += " mono " + Describe(layers) + ";";
        }
        DestroyCursor(cursor);
    } else {
        CHECK_MSG(false, "mono cursor was not created");
    }

    // Цветной указатель без собственной прозрачности, с маской.
    if (HCURSOR cursor = MakeMaskedCursor(3, 5)) {
        PointerLayers layers;
        const bool read = ReadPointerWithGdi(cursor, layers);
        CHECK(read);
        if (read) {
            CHECK_MSG(layers.width == kSmallSide && layers.height == kSmallSide, Describe(layers));
            if (layers.width == kSmallSide && layers.height == kSmallSide) {
                CHECK_MSG(ColorAt(layers, 4, 4) == 0xFF0000FFu, Hex(ColorAt(layers, 4, 4)));
                CHECK_MSG(ColorAt(layers, 28, 4) == 0xFF000000u, Hex(ColorAt(layers, 28, 4)));
                CHECK_MSG(ColorAt(layers, 4, 28) == 0 && InvertAt(layers, 4, 28) == 0, Hex(ColorAt(layers, 4, 28)));
                CHECK_MSG(ColorAt(layers, 28, 28) == 0 && InvertAt(layers, 28, 28) == 0xFFFFFFFFu,
                    Hex(ColorAt(layers, 28, 28)) + " " + Hex(InvertAt(layers, 28, 28)));
                CHECK_MSG(layers.hotspot_x == 3 && layers.hotspot_y == 5, Describe(layers));
            }
            summary += " masked colour " + Describe(layers) + ";";
        }
        DestroyCursor(cursor);
    } else {
        CHECK_MSG(false, "masked colour cursor was not created");
    }

    // Указатели самой системы: что бы в ней ни стояло, это не должен быть сплошной прямоугольник.
    struct SystemCursor {
        const char* name;
        LPCWSTR id;
    };
    const SystemCursor system_cursors[] = {
        {"arrow", IDC_ARROW}, {"ibeam", IDC_IBEAM}, {"wait", IDC_WAIT}, {"cross", IDC_CROSS},
        {"uparrow", IDC_UPARROW}, {"sizenwse", IDC_SIZENWSE}, {"sizewe", IDC_SIZEWE}, {"sizeall", IDC_SIZEALL},
        {"no", IDC_NO}, {"hand", IDC_HAND}, {"appstarting", IDC_APPSTARTING}, {"help", IDC_HELP},
    };
    summary += " system:";
    for (const SystemCursor& item : system_cursors) {
        HCURSOR cursor = LoadCursorW(nullptr, item.id);
        CHECK_MSG(cursor != nullptr, item.name);
        if (!cursor) {
            continue;
        }
        PointerLayers layers;
        const bool read = ReadPointerWithGdi(cursor, layers);
        CHECK_MSG(read, item.name);
        if (!read) {
            continue;
        }
        const Stats stats = CountPixels(layers);
        const int area = layers.width * layers.height;
        CHECK_MSG(layers.width >= 8 && layers.width <= 1024 && layers.height >= 8 && layers.height <= 1024,
            std::string(item.name) + " " + Describe(layers));
        CHECK_MSG(stats.opaque + stats.partial + stats.invert > 0, std::string(item.name) + " is empty");
        CHECK_MSG(stats.opaque < area * 9 / 10, std::string(item.name) + " is a solid block: " + Describe(layers));
        CHECK_MSG(layers.hotspot_x >= 0 && layers.hotspot_x < layers.width &&
            layers.hotspot_y >= 0 && layers.hotspot_y < layers.height, std::string(item.name) + " " + Describe(layers));
        summary += std::string(" ") + item.name + " " + std::to_string(layers.width) + "x" +
            std::to_string(layers.height) + "/" + std::to_string(stats.opaque) + "/" +
            std::to_string(stats.partial) + "/" + std::to_string(stats.invert);
    }
    summary += " (size/opaque/partial/invert)";
    Note(summary);
}

// ---------------------------------------------------------------------------------------------
// 2. Отрисовка через Direct3D
// ---------------------------------------------------------------------------------------------

// Цвет «рабочего экрана» в проверках: красный 200, зелёный 100, синий 50.
constexpr uint32_t kBackground = 0xFFC86432u;
constexpr int kFrameWidth = 256;
constexpr int kFrameHeight = 144;

bool CreateDevice(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& context, std::string& kind) {
    const D3D_DRIVER_TYPE types[] = {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP};
    const char* names[] = {"hardware", "WARP"};
    for (int i = 0; i < 2; ++i) {
        const HRESULT hr = D3D11CreateDevice(nullptr, types[i], nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
        if (SUCCEEDED(hr)) {
            kind = names[i];
            return true;
        }
    }
    return false;
}

ComPtr<ID3D11Texture2D> MakeSolidTexture(ID3D11Device* device, int width, int height, uint32_t pixel) {
    const std::vector<uint32_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height), pixel);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels.data();
    data.SysMemPitch = static_cast<UINT>(width) * 4u;
    ComPtr<ID3D11Texture2D> texture;
    device->CreateTexture2D(&desc, &data, &texture);
    return texture;
}

// Указатель 8x8 из четырёх четвертей: белая непрозрачная, полупрозрачная красная, переворот
// цвета, прозрачная.
PointerLayers MakeTestPointer(int hot_x, int hot_y) {
    PointerLayers layers;
    layers.width = 8;
    layers.height = 8;
    layers.hotspot_x = hot_x;
    layers.hotspot_y = hot_y;
    layers.color.assign(64, 0);
    layers.invert.assign(64, 0);
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            const size_t index = static_cast<size_t>(y) * 8 + static_cast<size_t>(x);
            if (y < 4 && x < 4) {
                layers.color[index] = 0xFFFFFFFFu;
            } else if (y < 4) {
                layers.color[index] = 0x80800000u;
            } else if (x < 4) {
                layers.invert[index] = 0xFFFFFFFFu;
            }
        }
    }
    return layers;
}

struct RenderCase {
    int width;   // размер окна лупы
    int height;
    int scale;   // во сколько раз увеличен рабочий экран
    int badge;   // ожидаемая сторона плашки
};

struct Rendered {
    std::vector<uint32_t> pixels;
    SIZE size{};
    bool ok{false};

    uint32_t At(int x, int y) const {
        if (x < 0 || y < 0 || x >= size.cx || y >= size.cy) {
            return 0x00123456u;
        }
        return pixels[static_cast<size_t>(y) * static_cast<size_t>(size.cx) + static_cast<size_t>(x)];
    }
};

void TestRendering() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    std::string kind;
    if (!CreateDevice(device, context, kind)) {
        // Под Wine без видеодрайвера Direct3D недоступен. На сборочной машине он обязан быть.
        if (g_actions) {
            CHECK_MSG(false, "Direct3D 11 device was not created");
        } else {
            Warn("rendering: Direct3D 11 is not available here - skipped");
        }
        return;
    }

    ComPtr<ID3D11Texture2D> frame_texture = MakeSolidTexture(device.Get(), kFrameWidth, kFrameHeight, kBackground);
    CHECK(frame_texture != nullptr);
    if (!frame_texture) {
        return;
    }
    CaptureFrame frame{};
    frame.texture = frame_texture.Get();

    MagnifierWindow window;
    const bool initialized = window.Initialize(nullptr, device.Get(), context.Get());
    CHECK(initialized);
    if (!initialized) {
        return;
    }

    const RenderCase cases[] = {
        {1280, 720, 10, 400},
        {1920, 1080, 10, 400},
        {2560, 1440, 10, 533},
        {3840, 2160, 20, 800},
        {7680, 4320, 40, 1600},
    };

    std::string summary = "Direct3D rendering (" + kind + "):";
    for (const RenderCase& item : cases) {
        SetWindowPos(window.hwnd(), nullptr, 0, 0, item.width, item.height,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
        RECT client{};
        GetClientRect(window.hwnd(), &client);
        const std::string name = std::to_string(item.width) + "x" + std::to_string(item.height);
        if (client.right - client.left != item.width || client.bottom - client.top != item.height) {
            Warn("rendering: a window of " + name + " cannot be created here - this size is skipped");
            continue;
        }

        const int s = item.scale;
        ViewState state{};
        state.source_region = RECT{0, 0, item.width / s, item.height / s};
        state.zoom = static_cast<float>(s);
        state.cursor_visible = true;

        CapturedPointer separate; // Windows рисует указатель отдельно от картинки
        separate.drawn_by_system = true;
        CapturedPointer unknown;  // кто рисует указатель, неизвестно

        auto render = [&](const ViewState& view, const CapturedPointer& captured, const PointerLayers* layers) {
            Rendered result;
            result.ok = window.RenderToPixels(frame, view, captured, layers, result.pixels, result.size);
            CHECK_MSG(result.ok, name);
            CHECK_MSG(!result.ok || (result.size.cx == item.width && result.size.cy == item.height), name);
            return result;
        };
        auto expect = [&](const Rendered& image, int x, int y, int red, int green, int blue, int tolerance,
                          const char* what, int line) {
            ++g_checks;
            const uint32_t pixel = image.At(x, y);
            if (!NearColor(pixel, red, green, blue, tolerance)) {
                Fail(what, line, name + " at " + std::to_string(x) + "," + std::to_string(y) + ": got " + Hex(pixel) +
                    ", expected about " + std::to_string(red) + "," + std::to_string(green) + "," + std::to_string(blue));
            }
        };
#define EXPECT_PIXEL(image, x, y, red, green, blue, tolerance, what) \
    expect((image), (x), (y), (red), (green), (blue), (tolerance), (what), __LINE__)

        const ULONGLONG started = GetTickCount64();

        // 1. Обычный случай: все четыре вида точек и точные границы указателя.
        {
            const PointerLayers pointer = MakeTestPointer(0, 0);
            state.cursor_x = 10.0f;
            state.cursor_y = 10.0f;
            const Rendered image = render(state, separate, &pointer);
            if (image.ok) {
                EXPECT_PIXEL(image, 12 * s, 12 * s, 255, 255, 255, 2, "opaque white");
                EXPECT_PIXEL(image, 16 * s, 12 * s, 228, 50, 25, 3, "half-transparent red over the screen");
                EXPECT_PIXEL(image, 12 * s, 16 * s, 55, 155, 205, 2, "inverted screen colour");
                EXPECT_PIXEL(image, 16 * s, 16 * s, 200, 100, 50, 2, "transparent part");
                EXPECT_PIXEL(image, 10 * s, 12 * s, 255, 255, 255, 2, "first column of the pointer");
                EXPECT_PIXEL(image, 10 * s - 1, 12 * s, 200, 100, 50, 2, "just left of the pointer");
                EXPECT_PIXEL(image, 12 * s, 10 * s, 255, 255, 255, 2, "first row of the pointer");
                EXPECT_PIXEL(image, 12 * s, 10 * s - 1, 200, 100, 50, 2, "just above the pointer");
                EXPECT_PIXEL(image, 18 * s + 1, 12 * s, 200, 100, 50, 2, "just right of the pointer");
                EXPECT_PIXEL(image, item.width - 3, 3, 200, 100, 50, 2, "far from the pointer");
            }
        }

        // 2. Неизвестно, нет ли указателя на самой картинке: переворот заменяется чёрным
        //    с белой каймой, чтобы двойной переворот не сделал указатель невидимым.
        {
            const PointerLayers pointer = MakeTestPointer(0, 0);
            const Rendered image = render(state, unknown, &pointer);
            if (image.ok) {
                EXPECT_PIXEL(image, 12 * s, 12 * s, 255, 255, 255, 2, "opaque white");
                EXPECT_PIXEL(image, 16 * s, 12 * s, 228, 50, 25, 3, "half-transparent red over the screen");
                EXPECT_PIXEL(image, 12 * s, 16 * s, 0, 0, 0, 2, "inverting part drawn black");
                EXPECT_PIXEL(image, 16 * s, 16 * s, 200, 100, 50, 2, "transparent part");
                EXPECT_PIXEL(image, 10 * s - s / 2, 15 * s + s / 2, 255, 255, 255, 24, "white rim on the left");
                EXPECT_PIXEL(image, 14 * s + s / 2, 16 * s + s / 2, 255, 255, 255, 24, "white rim on the right");
                EXPECT_PIXEL(image, 12 * s, 18 * s + s / 2, 255, 255, 255, 24, "white rim below");
            }
        }

        // 3. Дополнительное увеличение указателя: он растёт вокруг точки, на которую указывает.
        {
            const PointerLayers pointer = MakeTestPointer(4, 4);
            ViewState view = state;
            view.cursor_x = 50.0f;
            view.cursor_y = 40.0f;
            window.SetPointerScale(2.0f);
            const Rendered image = render(view, separate, &pointer);
            window.SetPointerScale(1.0f);
            if (image.ok) {
                EXPECT_PIXEL(image, 46 * s, 36 * s, 255, 255, 255, 2, "scaled: opaque white");
                EXPECT_PIXEL(image, 54 * s, 36 * s, 228, 50, 25, 3, "scaled: half-transparent red");
                EXPECT_PIXEL(image, 46 * s, 44 * s, 55, 155, 205, 2, "scaled: inverted screen colour");
                EXPECT_PIXEL(image, 54 * s, 44 * s, 200, 100, 50, 2, "scaled: transparent part");
                EXPECT_PIXEL(image, 42 * s, 36 * s, 255, 255, 255, 2, "scaled: first column");
                EXPECT_PIXEL(image, 42 * s - 1, 36 * s, 200, 100, 50, 2, "scaled: just left of the pointer");
                EXPECT_PIXEL(image, 58 * s + 1, 36 * s, 200, 100, 50, 2, "scaled: just right of the pointer");
            }
        }

        // 4. Указатель наполовину за краем показанной части экрана: видимая часть рисуется.
        {
            const PointerLayers pointer = MakeTestPointer(0, 0);
            ViewState view = state;
            view.cursor_x = -2.0f;
            view.cursor_y = 30.0f;
            const Rendered image = render(view, separate, &pointer);
            if (image.ok) {
                EXPECT_PIXEL(image, s, 32 * s, 255, 255, 255, 2, "edge: opaque white");
                EXPECT_PIXEL(image, 4 * s, 32 * s, 228, 50, 25, 3, "edge: half-transparent red");
                EXPECT_PIXEL(image, 7 * s, 32 * s, 200, 100, 50, 2, "edge: beyond the pointer");
            }
        }

        // 5. Обращение цветов: картинка перевёрнута, а указатель остаётся самим собой.
        {
            const PointerLayers pointer = MakeTestPointer(0, 0);
            ViewState view = state;
            view.invert_colors = true;
            const Rendered image = render(view, separate, &pointer);
            if (image.ok) {
                EXPECT_PIXEL(image, item.width - 3, 3, 55, 155, 205, 2, "inverted view: screen");
                EXPECT_PIXEL(image, 12 * s, 12 * s, 255, 255, 255, 2, "inverted view: opaque white");
                EXPECT_PIXEL(image, 16 * s, 12 * s, 155, 77, 102, 3, "inverted view: half-transparent red");
                EXPECT_PIXEL(image, 12 * s, 16 * s, 200, 100, 50, 2, "inverted view: inverting part");
            }
        }

        // 6. Указатель целиком за краем: рисовать нечего.
        {
            const PointerLayers pointer = MakeTestPointer(0, 0);
            ViewState view = state;
            view.cursor_x = 5000.0f;
            view.cursor_y = 5000.0f;
            const Rendered image = render(view, separate, &pointer);
            if (image.ok) {
                EXPECT_PIXEL(image, item.width / 2, item.height / 2, 200, 100, 50, 2, "pointer is off screen");
                EXPECT_PIXEL(image, item.width - 2, item.height - 2, 200, 100, 50, 2, "pointer is off screen");
            }
        }

        // 7. Плашка занимает одну и ту же долю экрана при любом разрешении.
        {
            const PointerLayers pointer = MakeTestPointer(0, 0);
            ViewState view = state;
            view.cursor_x = 5000.0f;
            view.cursor_y = 5000.0f;
            const ULONGLONG badge_started = GetTickCount64();
            window.SetStatusBadge(L"100%", 600000);
            const ULONGLONG badge_ms = GetTickCount64() - badge_started;
            const Rendered image = render(view, separate, &pointer);
            window.SetStatusBadge(L"", 0);
            if (image.ok) {
                const int side = item.badge;
                const int top = item.height - side;
                EXPECT_PIXEL(image, 3, item.height - 4, 0, 0, 0, 2, "badge: bottom left corner");
                EXPECT_PIXEL(image, side - 4, top + 3, 0, 0, 0, 2, "badge: top right corner");
                EXPECT_PIXEL(image, side + 3, top + 3, 200, 100, 50, 2, "badge: just right of it");
                EXPECT_PIXEL(image, side - 4, top - 4, 200, 100, 50, 2, "badge: just above it");

                // Надпись должна занимать заметную часть плашки: шрифт растёт вместе с ней.
                int text_left = side;
                int text_right = -1;
                for (int y = top; y < item.height; ++y) {
                    for (int x = 0; x < side; ++x) {
                        const uint32_t pixel = image.At(x, y);
                        if (Red(pixel) > 200 && Green(pixel) > 200 && Blue(pixel) > 200) {
                            text_left = std::min(text_left, x);
                            text_right = std::max(text_right, x);
                        }
                    }
                }
                const int text_width = text_right >= text_left ? text_right - text_left + 1 : 0;
                const std::string text_details = name + ": text is " + std::to_string(text_width) + " of " +
                    std::to_string(side) + " wide";
                if (g_actions) {
                    CHECK_MSG(text_width >= side * 6 / 10 && text_width <= side, text_details);
                } else if (text_width < side * 6 / 10) {
                    Warn("badge " + text_details + " (no suitable font here?)");
                }
                summary += " " + name + " x" + std::to_string(s) + " badge " + std::to_string(side) + " text " +
                    std::to_string(text_width) + " (" + std::to_string(badge_ms) + " ms)";
            }
        }

        summary += " [" + std::to_string(GetTickCount64() - started) + " ms];";
#undef EXPECT_PIXEL
    }

    // 8. Выбор изображения настоящего указателя: форма от захвата экрана, пока она относится
    //    к текущему указателю; иначе короткое ожидание и запасной путь через GDI.
    SetWindowPos(window.hwnd(), nullptr, 0, 0, 1280, 720, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
    // На машине, где мышью никто не двигал, указатель может быть ещё не показан вовсе.
    WakePointer();
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    CURSORINFO cursor_info{};
    cursor_info.cbSize = sizeof(cursor_info);
    if (GetCursorInfo(&cursor_info) && (cursor_info.flags & CURSOR_SHOWING) && cursor_info.hCursor) {
        ViewState state{};
        state.source_region = RECT{0, 0, 128, 72};
        state.zoom = 10.0f;
        state.cursor_visible = true;
        state.cursor_x = 10.0f;
        state.cursor_y = 10.0f;

        CapturedPointer captured;
        captured.layers = MakeTestPointer(0, 0);
        captured.serial = 7;
        captured.cursor = cursor_info.hCursor;
        captured.drawn_by_system = true;

        // Здесь же проверяется и обычный показ кадра (окно при этом остаётся невидимым).
        CHECK(window.PresentFrame(frame, state, captured));
        CHECK(window.CurrentPointerSource() == PointerSource::Capture);
        CHECK(!window.NeedsRedraw());

        std::vector<uint32_t> pixels;
        SIZE size{};
        CHECK(window.RenderToPixels(frame, state, captured, nullptr, pixels, size));
        CHECK(window.CurrentPointerSource() == PointerSource::Capture);
        if (size.cx == 1280 && pixels.size() == static_cast<size_t>(1280) * 720) {
            CHECK_MSG(NearColor(pixels[static_cast<size_t>(120) * 1280 + 120], 255, 255, 255, 2),
                Hex(pixels[static_cast<size_t>(120) * 1280 + 120]));
        }

        // Указатель в системе «сменился»: форма от захвата устарела.
        HCURSOR other = LoadCursorW(nullptr, IDC_NO);
        if (other == cursor_info.hCursor) {
            other = LoadCursorW(nullptr, IDC_CROSS);
        }
        captured.cursor = other;
        std::string selection_details;
        // Что система говорит об указателе прямо сейчас: нужно, чтобы понять причину неудачи.
        auto pointer_now = [&]() {
            CURSORINFO now{};
            now.cbSize = sizeof(now);
            const bool got = GetCursorInfo(&now) != FALSE;
            PointerLayers layers;
            const bool readable = got && now.hCursor && ReadPointerWithGdi(now.hCursor, layers);
            return std::string("pointer now: ") + (got ? "" : "no info, ") +
                ((now.flags & CURSOR_SHOWING) ? "shown" : "hidden") +
                (now.hCursor == cursor_info.hCursor ? ", same handle" : ", other handle") +
                (readable ? ", readable " + Describe(layers) : ", not readable");
        };
        CHECK(window.RenderToPixels(frame, state, captured, nullptr, pixels, size));
        CHECK_MSG(window.CurrentPointerSource() == PointerSource::Capture, pointer_now());
        Sleep(400);
        CHECK_MSG(window.NeedsRedraw(), pointer_now());
        CHECK(window.RenderToPixels(frame, state, captured, nullptr, pixels, size));
        // Дальше два исхода, и оба задуманы. Обычно указатель читается через GDI. Если же
        // прочитать его нельзя (под Wine указатель чужой программы недоступен), лупа продолжает
        // рисовать устаревшую форму: это лучше, чем остаться без указателя вовсе.
        PointerLayers through_gdi;
        const bool readable = ReadPointerWithGdi(cursor_info.hCursor, through_gdi);
        CHECK_MSG(window.CurrentPointerSource() == (readable ? PointerSource::Gdi : PointerSource::Capture),
            pointer_now());
        CHECK(!window.NeedsRedraw());
        selection_details = readable ? "stale shape replaced through GDI" : "stale shape kept (GDI cannot read this pointer here)";

        // Пришла новая форма для текущего указателя.
        captured.serial = 8;
        captured.cursor = cursor_info.hCursor;
        CHECK(window.RenderToPixels(frame, state, captured, nullptr, pixels, size));
        CHECK(window.CurrentPointerSource() == PointerSource::Capture);

        // Указатель скрыт программой либо находится на другом экране.
        state.cursor_visible = false;
        CHECK(window.RenderToPixels(frame, state, captured, nullptr, pixels, size));
        if (size.cx == 1280 && pixels.size() == static_cast<size_t>(1280) * 720) {
            CHECK_MSG(NearColor(pixels[static_cast<size_t>(120) * 1280 + 120], 200, 100, 50, 2),
                Hex(pixels[static_cast<size_t>(120) * 1280 + 120]));
        }
        summary += " source selection ok: " + selection_details;
    } else {
        summary += " source selection skipped: the system shows no pointer here";
    }

    Note(summary);
}

// ---------------------------------------------------------------------------------------------
// 3. Форма указателя при захвате экрана (Desktop Duplication)
// ---------------------------------------------------------------------------------------------
//
// Эта часть ничего не «проваливает»: захват экрана есть не на всякой машине (под Wine его нет
// вовсе). Она сообщает, что получилось, и предупреждает, если полученная форма выглядит неверно.

HCURSOR g_window_cursor = nullptr;

LRESULT CALLBACK CursorWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_SETCURSOR && g_window_cursor) {
        SetCursor(g_window_cursor);
        return TRUE;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void TestCapture() {
    MonitorManager monitors;
    const MonitorInfo* primary = nullptr;
    for (const MonitorInfo& monitor : monitors.Monitors()) {
        if (monitor.primary) {
            primary = &monitor;
        }
    }
    if (!primary) {
        Note("Screen capture: no monitor here - skipped");
        return;
    }

    CaptureEngine capture;
    if (!capture.InitializeForMonitor(*primary)) {
        Note("Screen capture: Desktop Duplication is not available here - the pointer shape from capture was not checked");
        return;
    }

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = &CursorWindowProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = L"ElectronicMagnifierPointerTest";
    // Окно того же цвета, что и «рабочий экран» в проверках отрисовки: красный 200, зелёный 100,
    // синий 50. На таком фоне видно всё: и прозрачность, и переворот цвета.
    HBRUSH background = CreateSolidBrush(RGB(200, 100, 50));
    window_class.hbrBackground = background;
    RegisterClassExW(&window_class);

    const int centre_x = (primary->bounds.left + primary->bounds.right) / 2;
    const int centre_y = (primary->bounds.top + primary->bounds.bottom) / 2;
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        window_class.lpszClassName, L"", WS_POPUP | WS_VISIBLE,
        centre_x - 200, centre_y - 200, 400, 400, nullptr, nullptr, window_class.hInstance, nullptr);
    if (!hwnd) {
        Note("Screen capture: the test window was not created - skipped");
        return;
    }

    struct Probe {
        const char* name;
        HCURSOR cursor;
        bool synthetic_alpha;
        bool owned;
    };
    const int alpha_side = 64;
    std::vector<Probe> probes = {
        {"arrow", LoadCursorW(nullptr, IDC_ARROW), false, false},
        {"ibeam", LoadCursorW(nullptr, IDC_IBEAM), false, false},
        {"hand", LoadCursorW(nullptr, IDC_HAND), false, false},
        {"alpha64", LoadAlphaCursorFromFile(alpha_side, 8, 17), true, true},
        {"mono", MakeMonoCursor(7, 9), false, true},
    };

    MoveMouse(centre_x, centre_y);
    PumpMessages();
    const bool showing = WakePointer();

    std::string summary = std::string("Screen capture: Desktop Duplication works; the system pointer is ") +
        (showing ? "shown" : "hidden") + ".";

    // Ставит в окне проверки заданный указатель и ждёт, пока захват экрана передаст его форму.
    auto wait_for_shape = [&](HCURSOR cursor) {
        g_window_cursor = cursor;
        const uint64_t before = capture.Pointer().serial;
        const ULONGLONG deadline = GetTickCount64() + 2500;
        int step = 0;
        while (GetTickCount64() < deadline) {
            MoveMouse(centre_x + ((step++ % 2) ? 9 : -9), centre_y);
            PumpMessages();
            if (capture.NeedsReinitialize() && !capture.Reinitialize()) {
                Sleep(50);
                continue;
            }
            capture.AcquireFrame();
            const CapturedPointer& pointer = capture.Pointer();
            if (pointer.serial != before && pointer.cursor == cursor) {
                return true;
            }
        }
        return false;
    };

    int received = 0;
    for (const Probe& probe : probes) {
        if (!probe.cursor) {
            continue;
        }
        const bool got = wait_for_shape(probe.cursor);

        PointerLayers from_gdi;
        const bool gdi_ok = ReadPointerWithGdi(probe.cursor, from_gdi);
        summary += std::string(" ") + probe.name + ": ";
        if (!got) {
            summary += "no shape from capture";
            if (gdi_ok) {
                summary += " (GDI " + Describe(from_gdi) + ")";
            }
            summary += ";";
            continue;
        }
        ++received;
        const CapturedPointer& pointer = capture.Pointer();
        const PointerLayers& layers = pointer.layers;
        const Stats stats = CountPixels(layers);
        summary += "capture type " + std::to_string(pointer.shape_type) + " " + Describe(layers) +
            (pointer.drawn_by_system ? " drawn-separately" : " not-separate");
        if (gdi_ok) {
            summary += " | GDI " + Describe(from_gdi);
        }
        summary += ";";

        const int area = layers.width * layers.height;
        if (stats.opaque + stats.partial + stats.invert == 0) {
            Warn(std::string("capture: the shape of ") + probe.name + " is empty");
        }
        if (stats.opaque >= area * 9 / 10) {
            Warn(std::string("capture: the shape of ") + probe.name + " is a solid block: " + Describe(layers));
        }
        if (probe.synthetic_alpha && layers.width == alpha_side && layers.height == alpha_side) {
            const uint32_t corner = ColorAt(layers, 0, 0);
            const uint32_t centre = ColorAt(layers, alpha_side / 2, alpha_side / 2);
            const uint32_t band = ColorAt(layers, alpha_side / 2, alpha_side * 3 / 16);
            const uint32_t shadow = ColorAt(layers, alpha_side / 2, alpha_side * 13 / 16);
            const bool good = Alpha(corner) == 0 && centre == 0xFFFFFFFFu &&
                Near(Alpha(band), 0x80, 2) && Near(Red(band), 0x80, 3) && Green(band) <= 3 && Blue(band) <= 3 &&
                Near(Alpha(shadow), 0x60, 2) && Red(shadow) <= 3;
            if (good) {
                summary += " [alpha64 pixels exact]";
            } else {
                Warn("capture: alpha64 pixels differ: corner " + Hex(corner) + " centre " + Hex(centre) +
                    " band " + Hex(band) + " shadow " + Hex(shadow));
            }
        }
    }
    summary += " Shapes received: " + std::to_string(received) + " of " + std::to_string(probes.size()) + ".";

    // Сквозная проверка: настоящий кадр захвата и настоящий указатель, нарисованные окном лупы
    // так же, как это делает сама программа. Показанная часть экрана — 256x144 точки вокруг
    // указателя, увеличенные в 5 раз.
    MagnifierWindow magnifier;
    if (received > 0 && magnifier.Initialize(nullptr, capture.Device(), capture.Context())) {
        SetWindowPos(magnifier.hwnd(), nullptr, 0, 0, 1280, 720, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);

        struct Expected {
            int u; // точка изображения указателя
            int v;
            int red;
            int green;
            int blue;
            const char* what;
        };
        auto end_to_end = [&](const Probe& probe, bool mono) {
            const std::string name = probe.name;
            if (!probe.cursor || !wait_for_shape(probe.cursor)) {
                summary += " [end-to-end " + name + ": no shape]";
                return;
            }
            // Мышь больше не двигаем: даём системе дорисовать экран и забираем свежие кадры.
            for (int i = 0; i < 12; ++i) {
                PumpMessages();
                capture.AcquireFrame();
            }
            POINT position{};
            GetCursorPos(&position);
            const CapturedPointer& pointer = capture.Pointer();
            if (!capture.HasFrame() || pointer.cursor != probe.cursor) {
                summary += " [end-to-end " + name + ": no frame or the pointer has changed]";
                return;
            }

            ViewState state{};
            const int left = position.x - primary->bounds.left - 128;
            const int top = position.y - primary->bounds.top - 72;
            state.source_region = RECT{left, top, left + 256, top + 144};
            state.zoom = 5.0f;
            state.cursor_visible = true;
            state.cursor_x = static_cast<float>(position.x - primary->bounds.left);
            state.cursor_y = static_cast<float>(position.y - primary->bounds.top);

            std::vector<uint32_t> pixels;
            SIZE size{};
            if (!magnifier.RenderToPixels(capture.LastFrame(), state, pointer, nullptr, pixels, size) ||
                size.cx != 1280 || size.cy != 720) {
                Warn("end-to-end " + name + ": the frame was not drawn");
                return;
            }
            auto at = [&](int x, int y) {
                return pixels[static_cast<size_t>(y) * 1280 + static_cast<size_t>(x)];
            };
            const uint32_t far_pixel = at(6, 6);
            if (!NearColor(far_pixel, 200, 100, 50, 8)) {
                summary += " [end-to-end " + name + ": the test window is not in the captured frame, got " +
                    Hex(far_pixel) + "]";
                return;
            }

            std::vector<Expected> expected;
            if (mono) {
                expected = {
                    {4, 4, 0, 0, 0, "black part"},
                    {28, 4, 255, 255, 255, "white part"},
                    {4, 28, 200, 100, 50, "transparent part"},
                };
                // Точки, переворачивающие цвет. Если Windows рисует указатель отдельно от картинки,
                // цвет экрана под ними должен быть перевёрнут ровно один раз.
                if (pointer.drawn_by_system) {
                    expected.push_back({28, 28, 55, 155, 205, "inverting part"});
                } else {
                    expected.push_back({28, 28, 0, 0, 0, "inverting part (drawn black)"});
                }
            } else {
                expected = {
                    {2, 2, 200, 100, 50, "transparent corner"},
                    {61, 61, 200, 100, 50, "opposite transparent corner"},
                    {32, 32, 255, 255, 255, "opaque centre"},
                    {32, 12, 228, 50, 25, "half-transparent band"},
                    {32, 52, 125, 62, 31, "shadow"},
                };
            }

            std::string problems;
            for (const Expected& item : expected) {
                const int x = (128 - pointer.layers.hotspot_x + item.u) * 5 + 2;
                const int y = (72 - pointer.layers.hotspot_y + item.v) * 5 + 2;
                const uint32_t pixel = at(x, y);
                if (!NearColor(pixel, item.red, item.green, item.blue, 8)) {
                    problems += std::string(" ") + item.what + " is " + Hex(pixel) + ";";
                }
            }
            const char* source = magnifier.CurrentPointerSource() == PointerSource::Capture ? "capture"
                : magnifier.CurrentPointerSource() == PointerSource::Gdi ? "GDI" : "none";
            if (problems.empty()) {
                summary += " [end-to-end " + name + " ok, shape from " + source + "]";
            } else {
                Warn("end-to-end " + name + " (shape from " + source + "):" + problems);
            }
        };
        end_to_end(probes[3], false);
        end_to_end(probes[4], true);
    }
    Note(summary);

    g_window_cursor = nullptr;
    DestroyWindow(hwnd);
    PumpMessages();
    UnregisterClassW(window_class.lpszClassName, window_class.hInstance);
    DeleteObject(background);
    for (const Probe& probe : probes) {
        if (probe.owned && probe.cursor) {
            DestroyCursor(probe.cursor);
        }
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    char value[16]{};
    const DWORD length = GetEnvironmentVariableA("GITHUB_ACTIONS", value, sizeof(value));
    g_actions = length > 0 && length < sizeof(value) && std::strcmp(value, "true") == 0;

    // Как и сама лупа, проверка видит настоящие точки экрана, без пересчёта под масштаб.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    TestGdiPointers();
    TestRendering();
    TestCapture();

    if (g_failures != 0) {
        std::printf("pointer_windows_test: %d of %d check(s) failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("pointer_windows_test: all %d checks passed\n", g_checks);
    return 0;
}

// Проверка разбора форм указателя мыши (src/pointer_layers.*). От Windows не зависит:
// собирается любым компилятором C++20 и запускается где угодно.
//
//   g++ -std=c++20 -Wall -Wextra -I src tests/pointer_layers_test.cpp src/pointer_layers.cpp -o pointer_layers_test

#include "pointer_layers.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            ++g_failures;                                                             \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition);        \
        }                                                                             \
    } while (false)

constexpr uint32_t kBlack = 0xFF000000u;
constexpr uint32_t kWhite = 0xFFFFFFFFu;

uint32_t At(const std::vector<uint32_t>& pixels, int width, int x, int y) {
    return pixels[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
}

void PutPixel(std::vector<uint8_t>& bytes, size_t offset, uint32_t pixel) {
    bytes[offset + 0] = static_cast<uint8_t>(pixel & 0xFF);
    bytes[offset + 1] = static_cast<uint8_t>((pixel >> 8) & 0xFF);
    bytes[offset + 2] = static_cast<uint8_t>((pixel >> 16) & 0xFF);
    bytes[offset + 3] = static_cast<uint8_t>(pixel >> 24);
}

// Одноцветный указатель шириной 10 точек (не кратно 8) с запасом в строке.
void TestMonochrome() {
    const int width = 10;
    const int height = 2;
    const int pitch = 4;
    // Строка 0: точки 0..9 = чёрная, белая, прозрачная, переворот, затем прозрачные.
    // Строка 1: последняя точка (9) — переворот, остальные чёрные.
    std::vector<uint8_t> data(static_cast<size_t>(pitch) * height * 2, 0);
    // Маска «И», строка 0: 0 0 1 1 1 1 1 1 | 1 1
    data[0] = 0x3F;
    data[1] = 0xC0;
    // Маска «И», строка 1: 0 0 0 0 0 0 0 0 | 0 1
    data[pitch + 0] = 0x00;
    data[pitch + 1] = 0x40;
    // Маска «исключающее или», строка 0: 0 1 0 1 0 0 0 0 | 0 0
    data[2 * pitch + 0] = 0x50;
    // Маска «исключающее или», строка 1: 0 ... | 0 1
    data[3 * pitch + 1] = 0x40;
    // Мусор в неиспользуемых байтах строки не должен влиять на результат.
    data[2] = 0xFF;
    data[3] = 0xFF;

    PointerLayers layers;
    CHECK(PointerLayersFromShape(kPointerShapeMonochrome, width, height * 2, pitch, data.data(), data.size(), 3, 1, layers));
    CHECK(layers.width == width);
    CHECK(layers.height == height);
    CHECK(layers.hotspot_x == 3 && layers.hotspot_y == 1);
    CHECK(layers.HasInvert());
    CHECK(At(layers.color, width, 0, 0) == kBlack);
    CHECK(At(layers.color, width, 1, 0) == kWhite);
    CHECK(At(layers.color, width, 2, 0) == 0);
    CHECK(At(layers.color, width, 3, 0) == 0);
    CHECK((At(layers.invert, width, 3, 0) & 0xFFFFFF) == 0xFFFFFF);
    CHECK((At(layers.invert, width, 2, 0) & 0xFFFFFF) == 0);
    CHECK((At(layers.invert, width, 0, 0) & 0xFFFFFF) == 0);
    for (int x = 4; x < width; ++x) {
        CHECK(At(layers.color, width, x, 0) == 0);
        CHECK((At(layers.invert, width, x, 0) & 0xFFFFFF) == 0);
    }
    for (int x = 0; x < 9; ++x) {
        CHECK(At(layers.color, width, x, 1) == kBlack);
    }
    CHECK(At(layers.color, width, 9, 1) == 0);
    CHECK((At(layers.invert, width, 9, 1) & 0xFFFFFF) == 0xFFFFFF);

    // Указатель без переворачивающих точек: второй слой не создаётся.
    std::vector<uint8_t> plain(8, 0);
    plain[0] = 0x80; // «И»: первая точка прозрачна
    plain[4] = 0x40; // «исключающее или»: вторая точка белая
    PointerLayers simple;
    CHECK(PointerLayersFromShape(kPointerShapeMonochrome, 8, 2, 4, plain.data(), plain.size(), 0, 0, simple));
    CHECK(!simple.HasInvert());
    CHECK(At(simple.color, 8, 0, 0) == 0);
    CHECK(At(simple.color, 8, 1, 0) == kWhite);
    CHECK(At(simple.color, 8, 2, 0) == kBlack);
}

void TestColor() {
    // Цвет уже умножен на непрозрачность: картинка берётся как есть.
    {
        std::vector<uint8_t> data(2 * 2 * 4 + 8, 0); // шаг строки 12 байт при ширине 2
        const int pitch = 12;
        PutPixel(data, 0, 0xFFFFFFFFu);
        PutPixel(data, 4, 0x80404040u);
        PutPixel(data, pitch + 0, 0x00000000u);
        PutPixel(data, pitch + 4, 0x40000000u);
        PointerLayers layers;
        CHECK(PointerLayersFromShape(kPointerShapeColor, 2, 2, pitch, data.data(), data.size(), 0, 0, layers));
        CHECK(!layers.HasInvert());
        CHECK(At(layers.color, 2, 0, 0) == 0xFFFFFFFFu);
        CHECK(At(layers.color, 2, 1, 0) == 0x80404040u);
        CHECK(At(layers.color, 2, 0, 1) == 0);
        CHECK(At(layers.color, 2, 1, 1) == 0x40000000u);
    }
    // Цвет не умножен (ярче, чем позволяет непрозрачность): умножаем сами.
    {
        std::vector<uint8_t> data(2 * 1 * 4, 0);
        PutPixel(data, 0, 0x80FFFFFFu);
        PutPixel(data, 4, 0x00FFFFFFu);
        PointerLayers layers;
        CHECK(PointerLayersFromShape(kPointerShapeColor, 2, 1, 8, data.data(), data.size(), 0, 0, layers));
        CHECK(At(layers.color, 2, 0, 0) == 0x80808080u);
        CHECK(At(layers.color, 2, 1, 0) == 0);
    }
    // Прозрачности нет вовсе: указатель не должен пропасть, всё не чёрное непрозрачно.
    {
        std::vector<uint8_t> data(2 * 1 * 4, 0);
        PutPixel(data, 0, 0x00112233u);
        PutPixel(data, 4, 0x00000000u);
        PointerLayers layers;
        CHECK(PointerLayersFromShape(kPointerShapeColor, 2, 1, 8, data.data(), data.size(), 0, 0, layers));
        CHECK(At(layers.color, 2, 0, 0) == 0xFF112233u);
        CHECK(At(layers.color, 2, 1, 0) == 0);
    }
}

void TestMaskedColor() {
    std::vector<uint8_t> data(4 * 1 * 4, 0);
    PutPixel(data, 0, 0x00123456u);  // закрашивает экран
    PutPixel(data, 4, 0xFF000000u);  // экран не меняется
    PutPixel(data, 8, 0xFFFFFFFFu);  // переворачивает
    PutPixel(data, 12, 0xFF00FF00u); // переворачивает только зелёный
    PointerLayers layers;
    CHECK(PointerLayersFromShape(kPointerShapeMaskedColor, 4, 1, 16, data.data(), data.size(), 1, 0, layers));
    CHECK(layers.HasInvert());
    CHECK(At(layers.color, 4, 0, 0) == 0xFF123456u);
    CHECK(At(layers.color, 4, 1, 0) == 0);
    CHECK(At(layers.color, 4, 2, 0) == 0);
    CHECK(At(layers.color, 4, 3, 0) == 0);
    CHECK((At(layers.invert, 4, 0, 0) & 0xFFFFFF) == 0);
    CHECK((At(layers.invert, 4, 1, 0) & 0xFFFFFF) == 0);
    CHECK((At(layers.invert, 4, 2, 0) & 0xFFFFFF) == 0xFFFFFF);
    CHECK((At(layers.invert, 4, 3, 0) & 0xFFFFFF) == 0x00FF00);
}

void TestRejectsBadInput() {
    std::vector<uint8_t> data(64, 0xFF);
    PointerLayers layers;
    layers.width = 7; // признак того, что при отказе результат не трогают
    CHECK(!PointerLayersFromShape(kPointerShapeMonochrome, 8, 3, 1, data.data(), data.size(), 0, 0, layers)); // нечётная высота
    CHECK(!PointerLayersFromShape(kPointerShapeMonochrome, 16, 2, 1, data.data(), data.size(), 0, 0, layers)); // шаг меньше строки
    CHECK(!PointerLayersFromShape(kPointerShapeMonochrome, 8, 200, 1, data.data(), data.size(), 0, 0, layers)); // данных меньше, чем нужно
    CHECK(!PointerLayersFromShape(kPointerShapeColor, 4, 4, 15, data.data(), data.size(), 0, 0, layers));
    CHECK(!PointerLayersFromShape(kPointerShapeColor, 4, 5, 16, data.data(), data.size(), 0, 0, layers));
    CHECK(!PointerLayersFromShape(kPointerShapeColor, 0, 4, 16, data.data(), data.size(), 0, 0, layers));
    CHECK(!PointerLayersFromShape(kPointerShapeColor, 4, 0, 16, data.data(), data.size(), 0, 0, layers));
    CHECK(!PointerLayersFromShape(kPointerShapeColor, kPointerMaxSide + 1, 1, (kPointerMaxSide + 1) * 4, data.data(), data.size(), 0, 0, layers));
    CHECK(!PointerLayersFromShape(kPointerShapeColor, 4, 4, 16, nullptr, 64, 0, 0, layers));
    CHECK(!PointerLayersFromShape(3, 4, 4, 16, data.data(), data.size(), 0, 0, layers)); // неизвестный вид
    CHECK(layers.width == 7);
    // Ровно столько данных, сколько нужно, — последняя строка без запаса.
    CHECK(PointerLayersFromShape(kPointerShapeColor, 3, 4, 16, data.data(), 16 * 3 + 12, 0, 0, layers));
    CHECK(layers.width == 3 && layers.height == 4);

    const uint32_t pixel = 0;
    CHECK(!PointerLayersFromDrawnIcon(0, 1, &pixel, nullptr, 0, 0, layers));
    CHECK(!PointerLayersFromDrawnIcon(1, 1, nullptr, nullptr, 0, 0, layers));
    CHECK(!PointerLayersFromDrawnIcon(kPointerMaxSide + 1, 1, &pixel, nullptr, 0, 0, layers));
}

// Тот самый случай с чёрным квадратом: у указателя есть собственная прозрачность, а его маска
// пуста («закрашивать всё»). Прежний код верил маске и получал непрозрачный чёрный квадрат.
void TestDrawnIconWithAlphaAndEmptyMask() {
    const int width = 4;
    const int height = 4;
    std::vector<uint32_t> normal(static_cast<size_t>(width) * height, 0);
    std::vector<uint32_t> mask(normal.size(), 0); // вся маска чёрная: «закрашивать всё»
    normal[5] = 0xFFFFFFFFu;  // белая непрозрачная точка
    normal[6] = 0x80000000u;  // полупрозрачная тень
    normal[9] = 0x40202020u;  // полупрозрачная серая, цвет уже умножен

    PointerLayers layers;
    CHECK(PointerLayersFromDrawnIcon(width, height, normal.data(), mask.data(), 1, 2, layers));
    CHECK(layers.hotspot_x == 1 && layers.hotspot_y == 2);
    CHECK(!layers.HasInvert());
    int opaque = 0;
    int transparent = 0;
    for (const uint32_t pixel : layers.color) {
        if ((pixel >> 24) == 255) {
            ++opaque;
        }
        if (pixel == 0) {
            ++transparent;
        }
    }
    CHECK(opaque == 1);       // а не все 16, как раньше
    CHECK(transparent == 13); // углы картинки прозрачны: квадрата нет
    CHECK(layers.color[5] == 0xFFFFFFFFu);
    CHECK(layers.color[6] == 0x80000000u);
    CHECK(layers.color[9] == 0x40202020u);
}

void TestDrawnIconWithMask() {
    const int width = 4;
    const int height = 1;
    // точка 0: закрашена красным; 1: прозрачна; 2: переворачивает; 3: закрашена чёрным
    const std::vector<uint32_t> normal = {0x00FF0000u, 0x00000000u, 0x00FFFFFFu, 0x00000000u};
    const std::vector<uint32_t> mask = {0x00000000u, 0x00FFFFFFu, 0x00FFFFFFu, 0x00000000u};
    PointerLayers layers;
    CHECK(PointerLayersFromDrawnIcon(width, height, normal.data(), mask.data(), 0, 0, layers));
    CHECK(layers.color[0] == 0xFFFF0000u);
    CHECK(layers.color[1] == 0);
    CHECK(layers.color[2] == 0);
    CHECK(layers.color[3] == kBlack);
    CHECK(layers.HasInvert());
    CHECK((layers.invert[2] & 0xFFFFFF) == 0xFFFFFF);
    CHECK((layers.invert[0] & 0xFFFFFF) == 0);
    CHECK((layers.invert[1] & 0xFFFFFF) == 0);

    // Маску нарисовать не удалось: чёрное считаем прозрачным, остальное непрозрачным.
    PointerLayers without_mask;
    CHECK(PointerLayersFromDrawnIcon(width, height, normal.data(), nullptr, 0, 0, without_mask));
    CHECK(without_mask.color[0] == 0xFFFF0000u);
    CHECK(without_mask.color[1] == 0);
    CHECK(without_mask.color[2] == kWhite);
    CHECK(without_mask.color[3] == 0);
    CHECK(!without_mask.HasInvert());
}

void TestFlattenInvert() {
    // 3x3: в центре переворачивающая точка, слева от неё непрозрачная красная,
    // справа слабо переворачивающая (почти не видна — становится прозрачной).
    PointerLayers layers;
    layers.width = 3;
    layers.height = 3;
    layers.hotspot_x = 1;
    layers.hotspot_y = 1;
    layers.color.assign(9, 0);
    layers.invert.assign(9, 0);
    layers.color[3] = 0xFFFF0000u;
    layers.invert[4] = 0xFFFFFFFFu;
    layers.invert[5] = 0xFF101010u;

    const PointerLayers flat = FlattenInvert(layers);
    CHECK(flat.width == 5 && flat.height == 5);
    CHECK(flat.hotspot_x == 2 && flat.hotspot_y == 2);
    CHECK(!flat.HasInvert());
    CHECK(At(flat.color, 5, 2, 2) == kBlack);       // переворот стал чёрной точкой
    CHECK(At(flat.color, 5, 1, 2) == 0xFFFF0000u);  // соседняя непрозрачная точка не тронута
    CHECK(At(flat.color, 5, 3, 2) == kWhite);       // слабый переворот — прозрачный сосед, получил кайму
    for (int y = 1; y <= 3; ++y) {
        for (int x = 1; x <= 3; ++x) {
            if ((x == 2 && y == 2) || (x == 1 && y == 2)) {
                continue;
            }
            CHECK(At(flat.color, 5, x, y) == kWhite); // кайма вокруг
        }
    }
    for (int i = 0; i < 5; ++i) {
        CHECK(At(flat.color, 5, i, 0) == 0); // дальше каймы ничего нет
        CHECK(At(flat.color, 5, i, 4) == 0);
        CHECK(At(flat.color, 5, 0, i) == 0);
        CHECK(At(flat.color, 5, 4, i) == 0);
    }

    // Переворачивающая точка на самом краю: кайма помещается за счёт выросшей картинки.
    PointerLayers edge;
    edge.width = 1;
    edge.height = 1;
    edge.color.assign(1, 0);
    edge.invert.assign(1, 0xFFFFFFFFu);
    const PointerLayers edge_flat = FlattenInvert(edge);
    CHECK(edge_flat.width == 3 && edge_flat.height == 3);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            CHECK(At(edge_flat.color, 3, x, y) == ((x == 1 && y == 1) ? kBlack : kWhite));
        }
    }

    // Без переворачивающих точек ничего не меняется.
    PointerLayers plain;
    plain.width = 1;
    plain.height = 1;
    plain.color.assign(1, 0xFF010203u);
    const PointerLayers same = FlattenInvert(plain);
    CHECK(same.width == 1 && same.height == 1 && same.color[0] == 0xFF010203u);
}

// Сверяем наши два прохода рисования с правилом, по которому указатель рисует сама Windows:
//   экран = (экран И маска_И) ИСКЛЮЧАЮЩЕЕ_ИЛИ цвет.
// Проход 1 (переворот): итог = слой * (1 - экран) + экран * (1 - слой).
// Проход 2 (цвет):      итог = слой + экран * (1 - непрозрачность слоя).
void TestBlendMatchesWindowsRule() {
    const int width = 8;
    const int height = 4;
    const int pitch = 2;
    std::vector<uint8_t> data(static_cast<size_t>(pitch) * height * 2, 0);
    // Все четыре сочетания битов в каждой строке.
    for (int y = 0; y < height; ++y) {
        data[static_cast<size_t>(y) * pitch] = 0x33;            // «И»:            0 0 1 1 0 0 1 1
        data[static_cast<size_t>(y + height) * pitch] = 0x55;   // «искл. или»:    0 1 0 1 0 1 0 1
    }
    PointerLayers layers;
    CHECK(PointerLayersFromShape(kPointerShapeMonochrome, width, height * 2, pitch, data.data(), data.size(), 0, 0, layers));
    CHECK(layers.HasInvert());

    const uint32_t screens[] = {0x000000u, 0xFFFFFFu, 0xFF0000u, 0x00FF00u, 0x0000FFu, 0xFFFF00u};
    for (const uint32_t screen : screens) {
        for (int x = 0; x < width; ++x) {
            const bool and_bit = ((0x33 >> (7 - x)) & 1) != 0;
            const bool xor_bit = ((0x55 >> (7 - x)) & 1) != 0;
            const uint32_t expected = ((and_bit ? screen : 0u) ^ (xor_bit ? 0xFFFFFFu : 0u)) & 0xFFFFFFu;

            uint32_t result = 0;
            for (int channel = 0; channel < 3; ++channel) {
                const int shift = channel * 8;
                double value = ((screen >> shift) & 0xFF) / 255.0;
                const double invert = ((layers.invert[static_cast<size_t>(x)] >> shift) & 0xFF) / 255.0;
                value = invert * (1.0 - value) + value * (1.0 - invert);
                const double color = ((layers.color[static_cast<size_t>(x)] >> shift) & 0xFF) / 255.0;
                const double alpha = (layers.color[static_cast<size_t>(x)] >> 24) / 255.0;
                value = color + value * (1.0 - alpha);
                result |= static_cast<uint32_t>(value * 255.0 + 0.5) << shift;
            }
            CHECK(result == expected);
        }
    }
}

} // namespace

int main() {
    TestMonochrome();
    TestColor();
    TestMaskedColor();
    TestRejectsBadInput();
    TestDrawnIconWithAlphaAndEmptyMask();
    TestDrawnIconWithMask();
    TestFlattenInvert();
    TestBlendMatchesWindowsRule();

    if (g_failures != 0) {
        std::printf("pointer_layers_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("pointer_layers_test: all checks passed\n");
    return 0;
}

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Изображение указателя мыши, подготовленное к рисованию поверх увеличенной картинки.
//
// Windows рисует указатель двумя способами сразу: часть точек закрашивает экран (с прозрачностью
// или без), а часть «переворачивает» цвет того, что под ними (так устроен, например, текстовый
// указатель в виде буквы I). Поэтому изображение хранится двумя слоями одного размера.
//
// Точка — 32 бита в порядке байтов B, G, R, A (как в 32-битной картинке Windows и в текстуре
// DXGI_FORMAT_B8G8R8A8_UNORM), то есть число 0xAARRGGBB.
//
// Этот файл не зависит от Windows: разбор форм указателя проверяется обычными тестами.
struct PointerLayers {
    int width{0};
    int height{0};
    // Точка изображения, которая совпадает с положением указателя на экране.
    int hotspot_x{0};
    int hotspot_y{0};
    // Закрашивающие точки. Цвет уже умножен на непрозрачность (A = 0 — точка прозрачна).
    std::vector<uint32_t> color;
    // Переворачивающие точки: цвет экрана под точкой складывается с её цветом по правилу
    // «исключающее или» (белая точка переворачивает цвет полностью, чёрная ничего не меняет).
    // Пусто, если таких точек в указателе нет.
    std::vector<uint32_t> invert;

    bool Empty() const { return width <= 0 || height <= 0 || color.empty(); }
    bool HasInvert() const { return !invert.empty(); }
};

// Виды формы указателя, как их называет Desktop Duplication (DXGI_OUTDUPL_POINTER_SHAPE_TYPE).
constexpr int kPointerShapeMonochrome = 1;
constexpr int kPointerShapeColor = 2;
constexpr int kPointerShapeMaskedColor = 4;

// Наибольшая сторона указателя, с которой программа согласна работать.
constexpr int kPointerMaxSide = 4096;

// Разбирает форму указателя в том виде, в каком её отдаёт Desktop Duplication
// (IDXGIOutputDuplication::GetFramePointerShape). height для одноцветного указателя —
// удвоенная высота: сверху маска «И», под ней маска «исключающее или».
bool PointerLayersFromShape(int type, int width, int height, int pitch,
    const uint8_t* data, size_t size, int hotspot_x, int hotspot_y, PointerLayers& out);

// Разбирает указатель, нарисованный средствами GDI на чёрной прозрачной картинке:
// normal — результат DrawIconEx(DI_NORMAL), mask — результат DrawIconEx(DI_MASK)
// (можно передать nullptr, если маску нарисовать не удалось).
bool PointerLayersFromDrawnIcon(int width, int height, const uint32_t* normal, const uint32_t* mask,
    int hotspot_x, int hotspot_y, PointerLayers& out);

// Вариант указателя без переворачивающих точек: они становятся чёрными с белой каймой в одну
// точку, поэтому указатель виден на любом фоне. Картинка вырастает на точку с каждой стороны.
// Нужен, когда переворачивать цвет нельзя: указатель уже есть на захваченной картинке, и второй
// переворот поверх первого сделал бы его невидимым.
PointerLayers FlattenInvert(const PointerLayers& layers);

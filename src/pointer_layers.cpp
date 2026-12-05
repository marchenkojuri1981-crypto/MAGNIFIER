#include "pointer_layers.h"

#include <utility>

namespace {

constexpr uint32_t kOpaque = 0xFF000000u;
constexpr uint32_t kOpaqueBlack = 0xFF000000u;
constexpr uint32_t kOpaqueWhite = 0xFFFFFFFFu;
constexpr uint32_t kColorBits = 0x00FFFFFFu;
// Точка заметно переворачивает цвет экрана, если хотя бы один её канал не темнее половины.
constexpr uint32_t kStrongInvert = 0x80;

uint32_t ReadPixel(const uint8_t* bytes) {
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
        (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}

uint32_t Blue(uint32_t pixel) { return pixel & 0xFF; }
uint32_t Green(uint32_t pixel) { return (pixel >> 8) & 0xFF; }
uint32_t Red(uint32_t pixel) { return (pixel >> 16) & 0xFF; }
uint32_t Alpha(uint32_t pixel) { return pixel >> 24; }

uint32_t Premultiply(uint32_t pixel) {
    const uint32_t alpha = Alpha(pixel);
    if (alpha == 255) {
        return pixel;
    }
    if (alpha == 0) {
        return 0;
    }
    const uint32_t blue = (Blue(pixel) * alpha + 127) / 255;
    const uint32_t green = (Green(pixel) * alpha + 127) / 255;
    const uint32_t red = (Red(pixel) * alpha + 127) / 255;
    return (alpha << 24) | (red << 16) | (green << 8) | blue;
}

// Цвет ярче, чем позволяет непрозрачность, бывает только у картинки, где цвет на неё ещё
// не умножен. Windows отдаёт указатели и так и так, поэтому проверяем сами.
bool HasStraightAlpha(const std::vector<uint32_t>& pixels) {
    for (const uint32_t pixel : pixels) {
        const uint32_t alpha = Alpha(pixel);
        if (Blue(pixel) > alpha || Green(pixel) > alpha || Red(pixel) > alpha) {
            return true;
        }
    }
    return false;
}

bool HasAnyAlpha(const std::vector<uint32_t>& pixels) {
    for (const uint32_t pixel : pixels) {
        if (Alpha(pixel) != 0) {
            return true;
        }
    }
    return false;
}

void MakePremultiplied(std::vector<uint32_t>& pixels) {
    if (!HasAnyAlpha(pixels)) {
        // Прозрачности в картинке нет вовсе. Чтобы указатель не пропал целиком, считаем
        // непрозрачным всё, что не чёрное.
        for (uint32_t& pixel : pixels) {
            pixel = (pixel & kColorBits) != 0 ? (kOpaque | pixel) : 0;
        }
        return;
    }
    if (!HasStraightAlpha(pixels)) {
        return;
    }
    for (uint32_t& pixel : pixels) {
        pixel = Premultiply(pixel);
    }
}

bool ValidSize(int width, int height) {
    return width > 0 && height > 0 && width <= kPointerMaxSide && height <= kPointerMaxSide;
}

void Begin(PointerLayers& out, int width, int height, int hotspot_x, int hotspot_y) {
    out.width = width;
    out.height = height;
    out.hotspot_x = hotspot_x;
    out.hotspot_y = hotspot_y;
    out.color.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0);
    out.invert.clear();
}

void SetInvert(PointerLayers& out, size_t index, uint32_t color) {
    if (out.invert.empty()) {
        out.invert.assign(out.color.size(), 0);
    }
    out.invert[index] = kOpaque | (color & kColorBits);
}

bool IsStrongInvert(uint32_t pixel) {
    return Blue(pixel) >= kStrongInvert || Green(pixel) >= kStrongInvert || Red(pixel) >= kStrongInvert;
}

// Одноцветный указатель: две маски по одному биту на точку, одна под другой.
//   «И» = 0, «искл. или» = 0 — чёрная точка;      «И» = 0, «искл. или» = 1 — белая точка;
//   «И» = 1, «искл. или» = 0 — экран не меняется;  «И» = 1, «искл. или» = 1 — цвет экрана переворачивается.
bool FromMonochrome(int width, int double_height, int pitch, const uint8_t* data, size_t size,
    int hotspot_x, int hotspot_y, PointerLayers& out) {
    if (double_height < 2 || (double_height % 2) != 0) {
        return false;
    }
    const int height = double_height / 2;
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    const size_t stride = static_cast<size_t>(pitch);
    if (stride < row_bytes || size < stride * static_cast<size_t>(double_height - 1) + row_bytes) {
        return false;
    }

    Begin(out, width, height, hotspot_x, hotspot_y);
    for (int y = 0; y < height; ++y) {
        const uint8_t* and_row = data + stride * static_cast<size_t>(y);
        const uint8_t* xor_row = data + stride * static_cast<size_t>(y + height);
        for (int x = 0; x < width; ++x) {
            const uint8_t bit = static_cast<uint8_t>(0x80u >> (x & 7));
            const bool keeps_screen = (and_row[x >> 3] & bit) != 0;
            const bool lit = (xor_row[x >> 3] & bit) != 0;
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            if (!keeps_screen) {
                out.color[index] = lit ? kOpaqueWhite : kOpaqueBlack;
            } else if (lit) {
                SetInvert(out, index, kColorBits);
            }
        }
    }
    return true;
}

// Цветной указатель. В обычном четвёртый байт точки — непрозрачность. В «цветном с маской»
// четвёртый байт — признак: 0 — точка закрашивает экран своим цветом, иначе её цвет
// складывается с цветом экрана по правилу «исключающее или».
bool FromColor(bool masked, int width, int height, int pitch, const uint8_t* data, size_t size,
    int hotspot_x, int hotspot_y, PointerLayers& out) {
    const size_t row_bytes = static_cast<size_t>(width) * 4;
    const size_t stride = static_cast<size_t>(pitch);
    if (stride < row_bytes || size < stride * static_cast<size_t>(height - 1) + row_bytes) {
        return false;
    }

    Begin(out, width, height, hotspot_x, hotspot_y);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = data + stride * static_cast<size_t>(y);
        for (int x = 0; x < width; ++x) {
            const uint32_t pixel = ReadPixel(row + static_cast<size_t>(x) * 4);
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            if (!masked) {
                out.color[index] = pixel;
            } else if (Alpha(pixel) == 0) {
                out.color[index] = kOpaque | pixel;
            } else if ((pixel & kColorBits) != 0) {
                SetInvert(out, index, pixel);
            }
        }
    }
    if (!masked) {
        MakePremultiplied(out.color);
    }
    return true;
}

} // namespace

bool PointerLayersFromShape(int type, int width, int height, int pitch,
    const uint8_t* data, size_t size, int hotspot_x, int hotspot_y, PointerLayers& out) {
    if (!data || pitch <= 0 || width <= 0 || height <= 0 || width > kPointerMaxSide) {
        return false;
    }

    PointerLayers result;
    bool ok = false;
    if (type == kPointerShapeMonochrome) {
        ok = height <= kPointerMaxSide * 2 &&
            FromMonochrome(width, height, pitch, data, size, hotspot_x, hotspot_y, result);
    } else if (type == kPointerShapeColor || type == kPointerShapeMaskedColor) {
        ok = height <= kPointerMaxSide &&
            FromColor(type == kPointerShapeMaskedColor, width, height, pitch, data, size, hotspot_x, hotspot_y, result);
    }
    if (!ok) {
        return false;
    }
    out = std::move(result);
    return true;
}

bool PointerLayersFromDrawnIcon(int width, int height, const uint32_t* normal, const uint32_t* mask,
    int hotspot_x, int hotspot_y, PointerLayers& out) {
    if (!normal || !ValidSize(width, height)) {
        return false;
    }

    PointerLayers result;
    Begin(result, width, height, hotspot_x, hotspot_y);
    const size_t count = result.color.size();

    bool has_alpha = false;
    for (size_t i = 0; i < count && !has_alpha; ++i) {
        has_alpha = Alpha(normal[i]) != 0;
    }

    if (has_alpha) {
        // Указатель с собственной прозрачностью: GDI нарисовало его на прозрачном фоне,
        // и в четвёртом байте каждой точки осталась её непрозрачность. Маска не нужна.
        result.color.assign(normal, normal + count);
        MakePremultiplied(result.color);
    } else {
        // Указатель без прозрачности: что закрашивать, а что нет, говорит маска.
        // Белая точка маски — экран под ней остаётся (и, возможно, переворачивается).
        for (size_t i = 0; i < count; ++i) {
            const uint32_t color = normal[i] & kColorBits;
            const bool keeps_screen = mask ? (mask[i] & kColorBits) != 0 : color == 0;
            if (!keeps_screen) {
                result.color[i] = kOpaque | color;
            } else if (color != 0 && mask) {
                SetInvert(result, i, color);
            }
        }
    }

    out = std::move(result);
    return true;
}

PointerLayers FlattenInvert(const PointerLayers& layers) {
    if (layers.Empty() || !layers.HasInvert()) {
        return layers;
    }

    PointerLayers out;
    out.width = layers.width + 2;
    out.height = layers.height + 2;
    out.hotspot_x = layers.hotspot_x + 1;
    out.hotspot_y = layers.hotspot_y + 1;

    const size_t out_width = static_cast<size_t>(out.width);
    const size_t out_height = static_cast<size_t>(out.height);
    out.color.assign(out_width * out_height, 0);
    std::vector<uint8_t> inverting(out.color.size(), 0);

    for (int y = 0; y < layers.height; ++y) {
        for (int x = 0; x < layers.width; ++x) {
            const size_t from = static_cast<size_t>(y) * static_cast<size_t>(layers.width) + static_cast<size_t>(x);
            const size_t to = (static_cast<size_t>(y) + 1) * out_width + static_cast<size_t>(x) + 1;
            if (IsStrongInvert(layers.invert[from])) {
                inverting[to] = 1;
                out.color[to] = kOpaqueBlack;
            } else {
                out.color[to] = layers.color[from];
            }
        }
    }

    // Белая кайма: все прозрачные соседи переворачивающих точек. Сами переворачивающие точки
    // лежат не ближе точки от края, поэтому соседи всегда внутри картинки.
    for (size_t y = 1; y + 1 < out_height; ++y) {
        for (size_t x = 1; x + 1 < out_width; ++x) {
            if (!inverting[y * out_width + x]) {
                continue;
            }
            for (size_t ny = y - 1; ny <= y + 1; ++ny) {
                for (size_t nx = x - 1; nx <= x + 1; ++nx) {
                    const size_t neighbour = ny * out_width + nx;
                    if (!inverting[neighbour] && Alpha(out.color[neighbour]) == 0) {
                        out.color[neighbour] = kOpaqueWhite;
                    }
                }
            }
        }
    }
    return out;
}

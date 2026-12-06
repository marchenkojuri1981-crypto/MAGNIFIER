#include "view_follow.h"

#include <algorithm>
#include <cmath>

float FollowStep(float offset, float dead_zone, float rigid_step, float smoothing) {
    if (!(dead_zone >= 0.0f)) {
        dead_zone = 0.0f;
    }
    // Насколько цель вышла за край спокойной зоны (со знаком). Сюда же попадает «не число».
    float excess = 0.0f;
    if (offset > dead_zone) {
        excess = offset - dead_zone;
    } else if (offset < -dead_zone) {
        excess = offset + dead_zone;
    } else {
        return 0.0f;
    }

    const float distance = std::abs(excess);
    // Небольшой выход за край вид отрабатывает целиком за один такт. Большой — долями, но не
    // медленнее rigid_step за такт: иначе конец пути растягивался бы до бесконечности.
    const float glide = distance * std::clamp(smoothing, 0.0f, 1.0f);
    const float step = std::min(distance, std::max(rigid_step, glide));
    return excess > 0.0f ? step : -step;
}

ViewRegion RegionAround(float center_x, float center_y, float zoom, long frame_width, long frame_height) {
    ViewRegion region;
    if (frame_width <= 0 || frame_height <= 0) {
        return region;
    }
    if (!(zoom >= 1.0f)) {
        zoom = 1.0f; // меньше единицы показывать нечего; сюда же попадает «не число»
    }

    const auto side = [zoom](long frame_side) {
        const long wanted = std::lround(static_cast<double>(frame_side) / static_cast<double>(zoom));
        return std::clamp(wanted, 1L, frame_side);
    };
    const long width = side(frame_width);
    const long height = side(frame_height);

    const auto origin = [](float center, long size, long frame_side) {
        if (!std::isfinite(center)) {
            center = static_cast<float>(frame_side) / 2.0f;
        }
        const long wanted = std::lround(static_cast<double>(center) - static_cast<double>(size) / 2.0);
        return std::clamp(wanted, 0L, frame_side - size);
    };
    region.left = origin(center_x, width, frame_width);
    region.top = origin(center_y, height, frame_height);
    region.right = region.left + width;
    region.bottom = region.top + height;
    return region;
}

bool FocusAlreadyInView(float center_x, float center_y, float view_width, float view_height,
    float left, float top, float right, float bottom) {
    if (!(view_width > 0.0f) || !(view_height > 0.0f)) {
        return false; // сюда же попадает «не число»
    }
    const bool inside = center_x >= left && center_x < right && center_y >= top && center_y < bottom;
    const bool fits = (right - left) <= view_width && (bottom - top) <= view_height;
    return inside && !fits;
}

bool PointerOnFocusInView(float pointer_x, float pointer_y, float center_x, float center_y,
    float view_width, float view_height, float left, float top, float right, float bottom) {
    if (!(view_width > 0.0f) || !(view_height > 0.0f)) {
        return false; // сюда же попадает «не число»
    }
    const bool on_element = pointer_x >= left && pointer_x < right && pointer_y >= top && pointer_y < bottom;
    const bool visible = std::abs(pointer_x - center_x) <= view_width / 2.0f &&
        std::abs(pointer_y - center_y) <= view_height / 2.0f;
    return on_element && visible;
}

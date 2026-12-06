// Проверка расчётов слежения вида (src/view_follow.*). От Windows не зависит:
// собирается любым компилятором C++20 и запускается где угодно.
//
//   g++ -std=c++20 -Wall -Wextra -I src tests/view_follow_test.cpp src/view_follow.cpp -o view_follow_test

#include "view_follow.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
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

// Те же значения, что в программе (src/app.cpp и src/app.h).
constexpr float kDeadZone = 16.0f;
constexpr float kRigid = 12.0f;
constexpr float kSmoothing = 0.45f;

float Step(float offset) {
    return FollowStep(offset, kDeadZone, kRigid, kSmoothing);
}

// Прежнее правило: цель дальше спокойной зоны — вид проходит долю пути до самой цели.
float OldStep(float offset) {
    return std::abs(offset) > kDeadZone ? offset * kSmoothing : 0.0f;
}

void TestStepBasics() {
    // Внутри спокойной зоны и на её краю вид стоит.
    CHECK(Step(0.0f) == 0.0f);
    CHECK(Step(15.9f) == 0.0f);
    CHECK(Step(-15.9f) == 0.0f);
    CHECK(Step(kDeadZone) == 0.0f);
    CHECK(Step(-kDeadZone) == 0.0f);

    // Небольшой выход за край отрабатывается целиком: цель остаётся ровно на краю.
    CHECK(Step(17.0f) == 1.0f);
    CHECK(Step(-17.0f) == -1.0f);
    CHECK(Step(kDeadZone + kRigid) == kRigid);
    CHECK(Step(-(kDeadZone + kRigid)) == -kRigid);

    // Чуть больше — вид идёт с наибольшей «жёсткой» скоростью.
    CHECK(Step(kDeadZone + 20.0f) == kRigid);
    // Далёкая цель — доля расстояния до края зоны.
    CHECK(std::abs(Step(kDeadZone + 1000.0f) - 450.0f) < 0.001f);
    CHECK(std::abs(Step(-(kDeadZone + 1000.0f)) + 450.0f) < 0.001f);

    // Шаг растёт вместе с расстоянием, не бывает больше выхода за край (вид не проскакивает
    // цель и не загоняет её вглубь зоны) и одинаков в обе стороны.
    float previous = 0.0f;
    for (int i = 0; i <= 4000; ++i) {
        const float excess = static_cast<float>(i) * 0.25f;
        const float step = Step(kDeadZone + excess);
        CHECK(step >= previous);
        CHECK(step <= excess + 0.0001f);
        CHECK(step >= 0.0f);
        CHECK(Step(-(kDeadZone + excess)) == -step);
        previous = step;
    }

    // Негодные значения ничего не ломают.
    CHECK(Step(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(FollowStep(5.0f, -3.0f, kRigid, kSmoothing) == 5.0f);            // зона не бывает отрицательной
    CHECK(FollowStep(5.0f, std::numeric_limits<float>::quiet_NaN(), kRigid, kSmoothing) == 5.0f);
    CHECK(FollowStep(1016.0f, kDeadZone, kRigid, 7.0f) == 1000.0f);        // доля не больше единицы
    CHECK(FollowStep(1016.0f, kDeadZone, kRigid, -1.0f) == kRigid);        // и не меньше нуля
    CHECK(FollowStep(1016.0f, kDeadZone, 0.0f, 0.0f) == 0.0f);
}

// Указатель медленно идёт в одну сторону: так ведут мышь по строкам меню, читая их.
// Вид должен идти за ним шаг в шаг, а указатель — стоять на одном месте экрана лупы.
void TestSlowPointerHasNoJerks() {
    for (const int speed : {1, 2, 3, 5, 8, 12}) {
        float center = 500.0f;
        float old_center = 500.0f;
        float pointer = 500.0f;
        float largest_old_step = 0.0f;
        int old_stalls = 0;
        for (int tick = 0; tick < 400; ++tick) {
            pointer += static_cast<float>(speed);
            const float before = center;
            center += Step(pointer - center);
            const float old_step = OldStep(pointer - old_center);
            old_center += old_step;

            // Первые такты указатель ещё идёт к краю спокойной зоны.
            if (tick >= 40) {
                CHECK(center - before == static_cast<float>(speed)); // шаг вида равен шагу указателя
                CHECK(pointer - center == kDeadZone);                // указатель стоит на краю зоны
                largest_old_step = std::max(largest_old_step, old_step);
                if (old_step == 0.0f) {
                    ++old_stalls;
                }
            }
        }
        // Проверка действительно различает правила: прежнее на малых скоростях чередовало
        // остановки вида с прыжками в несколько раз больше шага указателя.
        if (speed <= 3) {
            CHECK(old_stalls > 100);
            CHECK(largest_old_step > 2.0f * static_cast<float>(speed));
        }
    }
}

// Указатель идёт неровно и по обеим осям: то стоит, то делает шаги разной величины.
void TestIrregularPointer() {
    const int pattern_x[] = {0, 1, 0, 2, 1, 0, 0, 3, 1, 1, 0, 4, 0, 1, 2, 0};
    const int pattern_y[] = {1, 0, 0, 1, 2, 0, 1, 0, 0, 3, 1, 0, 0, 2, 0, 1};
    float center_x = 300.0f;
    float center_y = 300.0f;
    float pointer_x = 300.0f;
    float pointer_y = 300.0f;
    for (int tick = 0; tick < 600; ++tick) {
        const float move_x = static_cast<float>(pattern_x[tick % 16]);
        const float move_y = static_cast<float>(pattern_y[tick % 16]);
        pointer_x += move_x;
        pointer_y += move_y;
        const float step_x = Step(pointer_x - center_x);
        const float step_y = Step(pointer_y - center_y);
        center_x += step_x;
        center_y += step_y;
        if (tick >= 100) {
            CHECK(step_x == move_x);
            CHECK(step_y == move_y);
            CHECK(pointer_x - center_x == kDeadZone);
            CHECK(pointer_y - center_y == kDeadZone);
        }
    }
}

// Быстрое движение: вид отстаёт, но не больше, чем раньше, а после остановки мыши догоняет её,
// не проскакивая, и замирает.
void TestFastPointerAndStop() {
    for (const int speed : {20, 40, 120}) {
        float center = 1000.0f;
        float pointer = 1000.0f;
        float largest_lag = 0.0f;
        for (int tick = 0; tick < 200; ++tick) {
            pointer += static_cast<float>(speed);
            center += Step(pointer - center);
            CHECK(center <= pointer - kDeadZone + 0.001f); // вид не обгоняет край зоны
            largest_lag = std::max(largest_lag, pointer - center);
        }
        // Установившееся отставание: выход за край зоны, который вид проходит за такт, равен
        // скорости указателя.
        CHECK(largest_lag <= kDeadZone + static_cast<float>(speed) / kSmoothing + 1.0f);

        int ticks_to_rest = 0;
        for (int tick = 0; tick < 200; ++tick) {
            const float step = Step(pointer - center);
            if (step == 0.0f) {
                break;
            }
            CHECK(step > 0.0f);
            center += step;
            ++ticks_to_rest;
        }
        CHECK(ticks_to_rest <= 12);
        CHECK(pointer - center == kDeadZone);
        CHECK(Step(pointer - center) == 0.0f);
    }
}

// Цель далеко (вид переходит от каретки к мыши или к окну с фокусом): вид доходит за
// несколько тактов, каждый шаг короче предыдущего, цель оказывается на краю зоны.
void TestFarTarget() {
    for (const float distance : {200.0f, 1500.0f, -1500.0f, 7000.0f}) {
        float center = 4000.0f;
        const float target = center + distance;
        float previous_step = std::numeric_limits<float>::max();
        int ticks = 0;
        for (; ticks < 100; ++ticks) {
            const float step = Step(target - center);
            if (step == 0.0f) {
                break;
            }
            CHECK(std::abs(step) <= previous_step + 0.001f);
            previous_step = std::abs(step);
            center += step;
        }
        CHECK(ticks <= 16);
        CHECK(std::abs(std::abs(target - center) - kDeadZone) < 0.01f);
    }
}

// Смена направления: вид стоит, пока указатель идёт обратно через спокойную зону.
void TestReversal() {
    float center = 100.0f;
    float pointer = 100.0f;
    for (int tick = 0; tick < 60; ++tick) {
        pointer += 2.0f;
        center += Step(pointer - center);
    }
    CHECK(pointer - center == kDeadZone);
    const float resting = center;
    for (int tick = 0; tick < 16; ++tick) { // 32 точки назад — вся ширина зоны
        pointer -= 2.0f;
        center += Step(pointer - center);
        CHECK(center == resting);
    }
    pointer -= 2.0f;
    center += Step(pointer - center);
    CHECK(center == resting - 2.0f);
}

void TestRegion() {
    const long frames[][2] = {{1920, 1080}, {2560, 1440}, {3840, 2160}, {7680, 4320}, {1366, 768}, {1280, 1024}};
    const float zooms[] = {1.0f, 1.25f, 1.5f, 2.0f, 2.25f, 3.5f, 4.0f, 7.75f, 12.0f};
    for (const auto& frame : frames) {
        const long frame_w = frame[0];
        const long frame_h = frame[1];
        for (const float zoom : zooms) {
            const long width = std::lround(static_cast<double>(frame_w) / zoom);
            const long height = std::lround(static_cast<double>(frame_h) / zoom);
            long previous_left = -1;
            // Центр проходит весь кадр с дробным шагом: размер показываемой части не меняется.
            for (float center = -50.0f; center < static_cast<float>(frame_w) + 50.0f; center += 0.37f) {
                const ViewRegion region = RegionAround(center, center * 0.5f, zoom, frame_w, frame_h);
                CHECK(region.right - region.left == width);
                CHECK(region.bottom - region.top == height);
                CHECK(region.left >= 0 && region.right <= frame_w);
                CHECK(region.top >= 0 && region.bottom <= frame_h);
                CHECK(region.left >= previous_left); // вид не идёт назад, когда центр идёт вперёд
                previous_left = region.left;

                // Вдали от краёв кадра показываемая часть стоит вокруг центра с точностью до точки.
                const double middle = static_cast<double>(region.left) + static_cast<double>(width) / 2.0;
                if (region.left > 0 && region.right < frame_w) {
                    CHECK(std::abs(middle - static_cast<double>(center)) <= 0.51);
                }
            }
            // Края кадра.
            CHECK(RegionAround(0.0f, 0.0f, zoom, frame_w, frame_h).left == 0);
            CHECK(RegionAround(0.0f, 0.0f, zoom, frame_w, frame_h).top == 0);
            CHECK(RegionAround(static_cast<float>(frame_w), static_cast<float>(frame_h), zoom, frame_w, frame_h).right == frame_w);
            CHECK(RegionAround(static_cast<float>(frame_w), static_cast<float>(frame_h), zoom, frame_w, frame_h).bottom == frame_h);
        }
    }

    // Центр сдвинулся на точку — показываемая часть сдвинулась ровно на точку (вдали от краёв):
    // указатель на экране лупы не дрожит, когда вид идёт за ним шаг в шаг.
    for (const float zoom : {2.0f, 2.25f, 3.5f, 4.0f}) {
        long previous = RegionAround(600.0f, 400.0f, zoom, 1920, 1080).left;
        for (int i = 1; i <= 300; ++i) {
            const long left = RegionAround(600.0f + static_cast<float>(i), 400.0f, zoom, 1920, 1080).left;
            CHECK(left == previous + 1);
            previous = left;
        }
    }

    // Точное увеличение: на экране 1920×1080 при масштабе 4 показывается ровно 480×270 точек.
    const ViewRegion exact = RegionAround(960.3f, 540.7f, 4.0f, 1920, 1080);
    CHECK(exact.right - exact.left == 480 && exact.bottom - exact.top == 270);
    CHECK(exact.left == 720 && exact.top == 406);

    // Негодные значения.
    const ViewRegion whole = RegionAround(100.0f, 100.0f, 0.0f, 1920, 1080);
    CHECK(whole.left == 0 && whole.top == 0 && whole.right == 1920 && whole.bottom == 1080);
    const ViewRegion nan_zoom = RegionAround(100.0f, 100.0f, std::numeric_limits<float>::quiet_NaN(), 1920, 1080);
    CHECK(nan_zoom.right - nan_zoom.left == 1920 && nan_zoom.bottom - nan_zoom.top == 1080);
    const ViewRegion nan_center = RegionAround(std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(), 4.0f, 1920, 1080);
    CHECK(nan_center.left == 720 && nan_center.right == 1200);
    CHECK(nan_center.top == 405 && nan_center.bottom == 675);
    const ViewRegion empty = RegionAround(10.0f, 10.0f, 2.0f, 0, 1080);
    CHECK(empty.left == 0 && empty.right == 0 && empty.top == 0 && empty.bottom == 0);
    const ViewRegion huge_zoom = RegionAround(5.0f, 5.0f, 100000.0f, 1920, 1080);
    CHECK(huge_zoom.right - huge_zoom.left == 1 && huge_zoom.bottom - huge_zoom.top == 1);
}

void TestFocusAlreadyInView() {
    // Экран 1920×1080, увеличение 2: на экране лупы помещается 960×540 точек.
    const float view_w = 960.0f;
    const float view_h = 540.0f;

    // Развёрнутое окно больше показываемой части, вид внутри него: вести вид к его середине
    // незачем — пользователь и так смотрит на это окно.
    CHECK(FocusAlreadyInView(300.0f, 800.0f, view_w, view_h, -8.0f, -8.0f, 1928.0f, 1048.0f));
    // То же окно, но вид сейчас за его пределами (окно не во весь экран): вести.
    CHECK(!FocusAlreadyInView(300.0f, 800.0f, view_w, view_h, 700.0f, 100.0f, 1900.0f, 1000.0f));
    // Окно не помещается только по одной оси.
    CHECK(FocusAlreadyInView(500.0f, 300.0f, view_w, view_h, 100.0f, 200.0f, 1400.0f, 600.0f));
    CHECK(FocusAlreadyInView(500.0f, 300.0f, view_w, view_h, 400.0f, 0.0f, 900.0f, 900.0f));

    // Небольшое окно (сообщение, кнопка) помещается целиком: вид ставится на его середину,
    // даже если центр вида уже внутри, — так оно будет видно всё.
    CHECK(!FocusAlreadyInView(500.0f, 300.0f, view_w, view_h, 400.0f, 250.0f, 800.0f, 450.0f));
    CHECK(!FocusAlreadyInView(500.0f, 300.0f, view_w, view_h, 0.0f, 0.0f, 960.0f, 540.0f)); // ровно помещается

    // Границы: левая и верхняя входят в окно, правая и нижняя — нет.
    CHECK(FocusAlreadyInView(100.0f, 100.0f, view_w, view_h, 100.0f, 100.0f, 1500.0f, 900.0f));
    CHECK(!FocusAlreadyInView(1500.0f, 100.0f, view_w, view_h, 100.0f, 100.0f, 1500.0f, 900.0f));
    CHECK(!FocusAlreadyInView(100.0f, 900.0f, view_w, view_h, 100.0f, 100.0f, 1500.0f, 900.0f));

    // При большом увеличении «не помещается» почти любое окно.
    CHECK(FocusAlreadyInView(500.0f, 300.0f, 160.0f, 90.0f, 400.0f, 250.0f, 800.0f, 450.0f));

    // Негодные значения: ответ «вести», как было всегда.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!FocusAlreadyInView(nan, 300.0f, view_w, view_h, -8.0f, -8.0f, 1928.0f, 1048.0f));
    CHECK(!FocusAlreadyInView(300.0f, 300.0f, nan, view_h, -8.0f, -8.0f, 1928.0f, 1048.0f));
    CHECK(!FocusAlreadyInView(300.0f, 300.0f, view_w, 0.0f, -8.0f, -8.0f, 1928.0f, 1048.0f));
    CHECK(!FocusAlreadyInView(300.0f, 300.0f, view_w, view_h, nan, -8.0f, 1928.0f, 1048.0f));
    CHECK(!FocusAlreadyInView(300.0f, 300.0f, view_w, view_h, 1928.0f, 1048.0f, -8.0f, -8.0f)); // вывернутое окно
}

void TestPointerOnFocusInView() {
    // Экран 1920×1080, увеличение 2: показано 960×540 точек вокруг центра (600, 400).
    const float view_w = 960.0f;
    const float view_h = 540.0f;
    const float cx = 600.0f;
    const float cy = 400.0f;

    // Щёлкнули по списку 400×300: указатель на нём и виден — вид остаётся с указателем.
    CHECK(PointerOnFocusInView(650.0f, 420.0f, cx, cy, view_w, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    // Фокус ушёл на другой элемент (Tab): указатель не на нём — вид ведём.
    CHECK(!PointerOnFocusInView(650.0f, 420.0f, cx, cy, view_w, view_h, 1000.0f, 300.0f, 1300.0f, 600.0f));
    // Указатель на элементе, но сам за пределами показываемой части: пользователь смотрит
    // не на него (работает с клавиатуры) — вид ведём.
    CHECK(!PointerOnFocusInView(1500.0f, 420.0f, cx, cy, view_w, view_h, 1400.0f, 300.0f, 1800.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 900.0f, cx, cy, view_w, view_h, 500.0f, 700.0f, 900.0f, 1000.0f));

    // Границы элемента: левая и верхняя входят, правая и нижняя — нет.
    CHECK(PointerOnFocusInView(500.0f, 300.0f, cx, cy, view_w, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(900.0f, 420.0f, cx, cy, view_w, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 600.0f, cx, cy, view_w, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    // Край показываемой части ещё считается видимым.
    CHECK(PointerOnFocusInView(cx + 480.0f, cy, cx, cy, view_w, view_h, 0.0f, 0.0f, 1920.0f, 1080.0f));
    CHECK(!PointerOnFocusInView(cx + 481.0f, cy, cx, cy, view_w, view_h, 0.0f, 0.0f, 1920.0f, 1080.0f));
    CHECK(PointerOnFocusInView(cx, cy - 270.0f, cx, cy, view_w, view_h, 0.0f, 0.0f, 1920.0f, 1080.0f));
    CHECK(!PointerOnFocusInView(cx, cy - 271.0f, cx, cy, view_w, view_h, 0.0f, 0.0f, 1920.0f, 1080.0f));

    // Негодные значения: ответ «вести», как было всегда.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!PointerOnFocusInView(nan, 420.0f, cx, cy, view_w, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 420.0f, nan, cy, view_w, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 420.0f, cx, cy, nan, view_h, 500.0f, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 420.0f, cx, cy, view_w, 0.0f, 500.0f, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 420.0f, cx, cy, view_w, view_h, nan, 300.0f, 900.0f, 600.0f));
    CHECK(!PointerOnFocusInView(650.0f, 420.0f, cx, cy, view_w, view_h, 900.0f, 600.0f, 500.0f, 300.0f)); // вывернутый
}

void TestInputOrigin() {
    const unsigned long long window = 1000;

    InputOrigin nothing;
    CHECK(!nothing.MouseDriven(5000, window));

    // Мышь только что двигалась, клавиш не нажимали: управляет мышь — пока не прошло время.
    InputOrigin mouse;
    mouse.NoteMouse(10000);
    CHECK(mouse.MouseDriven(10000, window));
    CHECK(mouse.MouseDriven(10400, window)); // через 0,4 с открывается вложенное меню
    CHECK(mouse.MouseDriven(11000, window));
    CHECK(!mouse.MouseDriven(11001, window));
    CHECK(mouse.MouseDriven(9990, window)); // отметка чуть «из будущего» — не устарела

    // После мыши нажали клавишу: дальше управляет клавиатура, хотя мышь двигалась только что —
    // даже в то же самое мгновение по часам.
    InputOrigin then_key = mouse;
    then_key.NoteKey();
    CHECK(!then_key.MouseDriven(10000, window));
    CHECK(!then_key.MouseDriven(10060, window));
    // Мышь двинулась снова — снова управляет мышь.
    then_key.NoteMouse(10100);
    CHECK(then_key.MouseDriven(10110, window));

    // Клавиша была раньше мыши.
    InputOrigin key_first;
    key_first.NoteKey();
    CHECK(!key_first.MouseDriven(20010, window));
    key_first.NoteMouse(20000);
    CHECK(key_first.MouseDriven(20010, window));
    key_first.NoteMouse(20500);
    CHECK(key_first.MouseDriven(21000, window));
    CHECK(!key_first.MouseDriven(22000, window));

    // Отметка времени «ноль» ничем не особенна (сразу после включения компьютера).
    InputOrigin at_zero;
    at_zero.NoteMouse(0);
    CHECK(at_zero.MouseDriven(500, window));
    CHECK(!at_zero.MouseDriven(1500, window));
}

} // namespace

int main() {
    TestStepBasics();
    TestSlowPointerHasNoJerks();
    TestIrregularPointer();
    TestFastPointerAndStop();
    TestFarTarget();
    TestReversal();
    TestRegion();
    TestFocusAlreadyInView();
    TestPointerOnFocusInView();
    TestInputOrigin();

    if (g_failures != 0) {
        std::printf("view_follow_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("view_follow_test: all checks passed\n");
    return 0;
}

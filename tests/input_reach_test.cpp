// Что видит программа без прав администратора, пока активно окно программы с такими правами.
//
// Лупа обычно запущена без прав администратора. Windows не показывает таким программам ввод,
// предназначенный окнам администратора (Диспетчер задач, редактор реестра, установщики): иначе
// любая программа могла бы подсматривать вводимые там пароли. Из-за этого лупа версии 0.3,
// узнававшая о движении мыши только от перехватчика, «замирала» на окне Диспетчера задач.
// Эта программа на настоящей Windows измеряет, что именно остаётся доступным:
//
//   * сама она должна быть запущена от имени администратора (так её запускает GitHub Actions)
//     и создаёт «окно администратора»;
//   * свою копию она запускает с обычными правами. Копия («наблюдатель») делает то же, что лупа:
//     ставит перехватчики мыши и клавиатуры, занимает сочетание клавиш, опрашивает положение
//     указателя, слушает сообщения о фокусе и каретке;
//   * затем программа имитирует движение мыши, щелчки, нажатия клавиш и сочетание — сначала над
//     окном наблюдателя (для сравнения), потом над окном администратора.
//
// Код возврата 1 — только если не подтвердилось то, на чём держится исправление версии 0.4:
// положение указателя должно оставаться видимым и тогда, когда перехватчик мыши молчит.
// Остальное программа просто сообщает; в GitHub Actions — заметками на странице запуска.
// Сообщения — на английском: консоль сборочной машины кириллицу не показывает.

#include "input_reach.h"

#include <windows.h>
#include <sddl.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kAdminClass[] = L"EmInputReachAdmin";
constexpr wchar_t kObserverClass[] = L"EmInputReachObserver";
constexpr wchar_t kBystanderClass[] = L"EmInputReachBystander";
constexpr wchar_t kObserverSwitch[] = L"--observer";
constexpr wchar_t kBystanderSwitch[] = L"--bystander";

constexpr UINT kMsgPhase = WM_APP + 1;  // wparam — номер этапа; 0 — пауза между этапами
constexpr UINT kMsgFinish = WM_APP + 2; // наблюдателю: записать итоги и выйти
// Наблюдателю: удерживать указатель в прямоугольнике (wparam: 0 — перестать, 2 — в окне
// администратора, 3 — в окне посторонней обычной программы). Так лупа не пускает указатель
// на свой экран.
constexpr UINT kMsgConfine = WM_APP + 3;
// Наблюдателю: самому переставить указатель в точку (lparam — координаты).
constexpr UINT kMsgPlace = WM_APP + 4;

constexpr int kHotkeyId = 1;
// Клавиши, на которые не откликается ни одна программа.
constexpr WORD kProbeKey = VK_F13;
constexpr WORD kHotkeyKey = VK_F14;

constexpr int kPhaseCount = 6; // этап 0 — пауза, 1…5 — измерения
constexpr int kEscapeAttempts = 10;
constexpr int kMoveCount = 24;
constexpr int kKeyPresses = 2;
constexpr int kHotkeyPresses = 2;
constexpr int kButtonPresses = 2;

constexpr DWORD kIntegrityMedium = 0x2000;
constexpr DWORD kIntegrityHigh = 0x3000;

// Окна стоят рядом и помещаются на экране 1024×768 — таком, как у сборочной машины.
constexpr RECT kAdminRect{ 20, 20, 420, 270 };
constexpr RECT kObserverRect{ 440, 20, 840, 270 };
constexpr RECT kBystanderRect{ 20, 300, 420, 550 };

// Прямоугольник внутри окна, в котором наблюдатель удерживает указатель.
RECT ConfineRect(const RECT& window) {
    return RECT{ window.left + 40, window.top + 40, window.right - 40, window.bottom - 40 };
}

bool g_actions = false;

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

void Note(const std::string& text) {
    std::printf("%s\n", text.c_str());
    if (g_actions) {
        std::printf("::notice title=input reach::%s\n", Escaped(text).c_str());
    }
}

void Warn(const std::string& text) {
    std::printf("WARNING: %s\n", text.c_str());
    if (g_actions) {
        std::printf("::warning title=input reach::%s\n", Escaped(text).c_str());
    }
}

void Error(const std::string& text) {
    std::printf("FAILED: %s\n", text.c_str());
    if (g_actions) {
        std::printf("::error title=input reach::%s\n", Escaped(text).c_str());
    }
}

// Уровень целостности процесса: 0x2000 — обычная программа, 0x3000 — от имени администратора.
DWORD IntegrityLevel() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return 0;
    }
    DWORD level = 0;
    DWORD size = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
    std::vector<BYTE> buffer(size);
    if (size != 0 && GetTokenInformation(token, TokenIntegrityLevel, buffer.data(), size, &size)) {
        const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buffer.data());
        const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
        if (count != 0) {
            level = *GetSidSubAuthority(label->Label.Sid, static_cast<DWORD>(count - 1));
        }
    }
    CloseHandle(token);
    return level;
}

std::string IntegrityName(DWORD level) {
    std::string name = level >= 0x4000 ? "System" : level >= kIntegrityHigh ? "High" : level >= kIntegrityMedium ? "Medium" : "Low";
    return name + " (" + std::to_string(level) + ")";
}

// Обрабатывает сообщения заданное время: окна обеих копий должны оставаться «живыми».
void Pump(DWORD milliseconds) {
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                return;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (GetTickCount64() >= deadline) {
            return;
        }
        Sleep(2);
    }
}

// ---------------------------------------------------------------------------------------------
// Наблюдатель: обычная программа, которая делает то же, что лупа.
// ---------------------------------------------------------------------------------------------

struct PhaseCounters {
    long hook_moves{0};        // перехватчик мыши: движения
    long hook_buttons{0};      // перехватчик мыши: нажатия левой кнопки
    long hook_keys{0};         // перехватчик клавиатуры: нажатия проверочных клавиш
    long hotkeys{0};           // сработавшее сочетание клавиш (RegisterHotKey)
    long polled_moves{0};      // движение, замеченное опросом GetCursorPos
    long cursor_failures{0};   // GetCursorPos не ответила
    long async_key{0};         // GetAsyncKeyState видела клавишу нажатой (число опросов)
    long async_button{0};      // GetAsyncKeyState видела левую кнопку нажатой
    long input_times{0};       // GetLastInputInfo сообщила о новом вводе
    long focus_events{0};      // сообщения о фокусе из окна администратора
    long caret_events{0};      // сообщения о каретке из окна администратора
    long caret_seen{0};        // GetGUIThreadInfo показала каретку окна администратора
    long foreground{0};        // активное окно в начале этапа: 1 — своё, 2 — администратора
    long confine_ok{0};        // ClipCursor ответила «удалось»
    long confine_failed{0};    // ClipCursor ответила отказом
    long confine_error{0};     // код последнего отказа
    long inside{0};            // опросов, когда указатель был внутри прямоугольника удержания
    long outside{0};           // опросов, когда указатель оказался снаружи
    long place_ok{0};          // SetCursorPos переставила указатель
    long place_failed{0};      // SetCursorPos не сработала
    long place_error{0};
    // ForegroundAboveUs — так лупа узнаёт, что активно окно администратора. Число опросов:
    long admin_seen{0};        // активно окно администратора, ответ «да» (верно)
    long admin_missed{0};      // активно окно администратора, ответ «нет»
    long ordinary_ok{0};       // активно окно обычной программы, ответ «нет» (верно)
    long ordinary_alarm{0};    // активно окно обычной программы, ответ «да»
};

PhaseCounters g_counters[kPhaseCount];
int g_phase = 0;
HWND g_observer_window = nullptr;
HWND g_admin_window = nullptr;
DWORD g_admin_pid = 0;
POINT g_last_cursor{};
bool g_have_cursor = false;
DWORD g_last_input_time = 0;
std::wstring g_result_path;
ULONGLONG g_observer_deadline = 0;
bool g_confine = false;
RECT g_confine_rect{};

LRESULT CALLBACK ObserverMouseProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0) {
        if (wparam == WM_MOUSEMOVE) {
            ++g_counters[g_phase].hook_moves;
        } else if (wparam == WM_LBUTTONDOWN) {
            ++g_counters[g_phase].hook_buttons;
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

LRESULT CALLBACK ObserverKeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0 && (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        if (info && (info->vkCode == kProbeKey || info->vkCode == kHotkeyKey)) {
            ++g_counters[g_phase].hook_keys;
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

void CALLBACK ObserverWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG id_object, LONG, DWORD, DWORD) {
    if (!hwnd) {
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != g_admin_pid) {
        return;
    }
    if (event == EVENT_OBJECT_FOCUS) {
        ++g_counters[g_phase].focus_events;
    } else if (event == EVENT_OBJECT_LOCATIONCHANGE && id_object == OBJID_CARET) {
        ++g_counters[g_phase].caret_events;
    }
}

void ObserverPoll() {
    PhaseCounters& counters = g_counters[g_phase];

    // Как лупа: ограничение ставится заново на каждом такте.
    if (g_confine) {
        if (ClipCursor(&g_confine_rect)) {
            ++counters.confine_ok;
        } else {
            ++counters.confine_failed;
            counters.confine_error = static_cast<long>(GetLastError());
        }
    }

    POINT cursor{};
    if (GetCursorPos(&cursor)) {
        if (g_confine) {
            const bool within = cursor.x >= g_confine_rect.left && cursor.x < g_confine_rect.right &&
                cursor.y >= g_confine_rect.top && cursor.y < g_confine_rect.bottom;
            ++(within ? counters.inside : counters.outside);
        }
        if (g_have_cursor && (cursor.x != g_last_cursor.x || cursor.y != g_last_cursor.y)) {
            ++counters.polled_moves;
        }
        g_last_cursor = cursor;
        g_have_cursor = true;
    } else {
        ++counters.cursor_failures;
    }

    if ((GetAsyncKeyState(kProbeKey) & 0x8000) != 0) {
        ++counters.async_key;
    }
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        ++counters.async_button;
    }

    LASTINPUTINFO last_input{};
    last_input.cbSize = sizeof(last_input);
    if (GetLastInputInfo(&last_input) && last_input.dwTime != g_last_input_time) {
        g_last_input_time = last_input.dwTime;
        ++counters.input_times;
    }

    // Так лупа узнаёт, что активно окно администратора и на перехватчики полагаться нельзя.
    // Сверяем ответ с тем, какое окно активно на самом деле; прочие окна (консоль сборочной
    // машины и т. п.) в счёт не идут.
    if (const HWND foreground = GetForegroundWindow()) {
        const bool above = ForegroundAboveUs();
        DWORD pid = 0;
        GetWindowThreadProcessId(foreground, &pid);
        wchar_t class_name[64]{};
        GetClassNameW(foreground, class_name, 64);
        if (pid == g_admin_pid) {
            ++(above ? counters.admin_seen : counters.admin_missed);
        } else if (foreground == g_observer_window || std::wcscmp(class_name, kBystanderClass) == 0) {
            ++(above ? counters.ordinary_alarm : counters.ordinary_ok);
        }
    }

    // Так лупа ищет системную каретку: у потока активного окна.
    GUITHREADINFO gui{};
    gui.cbSize = sizeof(gui);
    if (GetGUIThreadInfo(0, &gui) && gui.hwndCaret) {
        DWORD pid = 0;
        GetWindowThreadProcessId(gui.hwndCaret, &pid);
        if (pid == g_admin_pid) {
            ++counters.caret_seen;
        }
    }
}

void ObserverWriteResults(bool hooks_installed, bool hotkey_registered) {
    std::ostringstream out;
    RECT rect{};
    const bool rect_ok = g_admin_window && GetWindowRect(g_admin_window, &rect) != FALSE;
    out << "env integrity=" << IntegrityLevel() << " hooks=" << (hooks_installed ? 1 : 0) << " hotkey="
        << (hotkey_registered ? 1 : 0) << " rect=" << (rect_ok ? 1 : 0) << "\n";
    for (int phase = 0; phase < kPhaseCount; ++phase) {
        const PhaseCounters& c = g_counters[phase];
        out << "p" << phase << " hook_moves=" << c.hook_moves << " hook_buttons=" << c.hook_buttons
            << " hook_keys=" << c.hook_keys << " hotkeys=" << c.hotkeys << " polled_moves=" << c.polled_moves
            << " cursor_failures=" << c.cursor_failures << " async_key=" << c.async_key
            << " async_button=" << c.async_button << " input_times=" << c.input_times
            << " focus_events=" << c.focus_events << " caret_events=" << c.caret_events
            << " caret_seen=" << c.caret_seen << " foreground=" << c.foreground
            << " confine_ok=" << c.confine_ok << " confine_failed=" << c.confine_failed
            << " confine_error=" << c.confine_error << " inside=" << c.inside << " outside=" << c.outside
            << " place_ok=" << c.place_ok << " place_failed=" << c.place_failed
            << " place_error=" << c.place_error << " admin_seen=" << c.admin_seen
            << " admin_missed=" << c.admin_missed << " ordinary_ok=" << c.ordinary_ok
            << " ordinary_alarm=" << c.ordinary_alarm << "\n";
    }
    const std::string text = out.str();
    HANDLE file = CreateFileW(g_result_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        CloseHandle(file);
    }
}

LRESULT CALLBACK ObserverWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case kMsgPhase: {
        g_phase = (wparam < static_cast<WPARAM>(kPhaseCount)) ? static_cast<int>(wparam) : 0;
        const HWND foreground = GetForegroundWindow();
        g_counters[g_phase].foreground = foreground == hwnd ? 1 : (foreground && foreground == g_admin_window) ? 2 : 0;
        return 0;
    }
    case kMsgConfine:
        g_confine = wparam != 0;
        if (g_confine) {
            g_confine_rect = ConfineRect(wparam == 2 ? kAdminRect : kBystanderRect);
        } else {
            ClipCursor(nullptr);
        }
        return 0;
    case kMsgPlace: {
        const POINT wanted{ static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam)) };
        SetLastError(0);
        const BOOL accepted = SetCursorPos(wanted.x, wanted.y);
        const DWORD error = GetLastError();
        POINT actual{};
        GetCursorPos(&actual);
        if (accepted && actual.x == wanted.x && actual.y == wanted.y) {
            ++g_counters[g_phase].place_ok;
        } else {
            ++g_counters[g_phase].place_failed;
            g_counters[g_phase].place_error = static_cast<long>(error);
        }
        return 0;
    }
    case kMsgFinish:
        ClipCursor(nullptr);
        PostQuitMessage(0);
        return 0;
    case WM_HOTKEY:
        if (wparam == static_cast<WPARAM>(kHotkeyId)) {
            ++g_counters[g_phase].hotkeys;
        }
        return 0;
    case WM_TIMER:
        ObserverPoll();
        if (GetTickCount64() >= g_observer_deadline) {
            PostQuitMessage(0); // администратор так и не дал команду закончить
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH)));
        EndPaint(hwnd, &paint);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

int RunObserver(const std::wstring& result_path, HWND admin_window) {
    g_result_path = result_path;
    g_admin_window = admin_window;
    GetWindowThreadProcessId(admin_window, &g_admin_pid);
    g_observer_deadline = GetTickCount64() + 90000;

    WNDCLASSW window_class{};
    window_class.lpfnWndProc = ObserverWndProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.lpszClassName = kObserverClass;
    RegisterClassW(&window_class);

    // Перехватчики и сочетание — до появления окна: администратор начинает, как только его увидит.
    const HHOOK mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, ObserverMouseProc, nullptr, 0);
    const HHOOK keyboard_hook = SetWindowsHookExW(WH_KEYBOARD_LL, ObserverKeyboardProc, nullptr, 0);
    const HWINEVENTHOOK focus_hook = SetWinEventHook(EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, nullptr,
        ObserverWinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    const HWINEVENTHOOK caret_hook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
        ObserverWinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    g_observer_window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kObserverClass, L"observer",
        WS_POPUP, kObserverRect.left, kObserverRect.top, kObserverRect.right - kObserverRect.left,
        kObserverRect.bottom - kObserverRect.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_observer_window) {
        return 2;
    }
    // Как у лупы: то же сочетание модификаторов, окно-получатель.
    const bool hotkey_registered = RegisterHotKey(g_observer_window, kHotkeyId, MOD_CONTROL | MOD_ALT, kHotkeyKey) != FALSE;
    SetTimer(g_observer_window, 1, 10, nullptr);
    ShowWindow(g_observer_window, SW_SHOWNOACTIVATE);
    UpdateWindow(g_observer_window);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ObserverWriteResults(mouse_hook && keyboard_hook && focus_hook && caret_hook, hotkey_registered);
    if (hotkey_registered) {
        UnregisterHotKey(g_observer_window, kHotkeyId);
    }
    if (mouse_hook) {
        UnhookWindowsHookEx(mouse_hook);
    }
    if (keyboard_hook) {
        UnhookWindowsHookEx(keyboard_hook);
    }
    if (focus_hook) {
        UnhookWinEvent(focus_hook);
    }
    if (caret_hook) {
        UnhookWinEvent(caret_hook);
    }
    DestroyWindow(g_observer_window);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Посторонняя обычная программа: просто окно, которое можно сделать активным. Нужна для
// сравнения: лупа всегда работает «за спиной» у активной программы.
// ---------------------------------------------------------------------------------------------

LRESULT CALLBACK BystanderWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case kMsgFinish:
        PostQuitMessage(0);
        return 0;
    case WM_TIMER:
        if (GetTickCount64() >= g_observer_deadline) {
            PostQuitMessage(0);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));
        EndPaint(hwnd, &paint);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

int RunBystander() {
    g_observer_deadline = GetTickCount64() + 90000;
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = BystanderWndProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.lpszClassName = kBystanderClass;
    RegisterClassW(&window_class);
    const HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kBystanderClass, L"bystander", WS_POPUP,
        kBystanderRect.left, kBystanderRect.top, kBystanderRect.right - kBystanderRect.left,
        kBystanderRect.bottom - kBystanderRect.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
        return 2;
    }
    SetTimer(window, 1, 500, nullptr);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DestroyWindow(window);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Администратор: создаёт окно, запускает наблюдателя и имитирует ввод.
// ---------------------------------------------------------------------------------------------

HWND g_admin_buttons[2]{};

LRESULT CALLBACK AdminWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void SendMouse(DWORD flags, LONG x = 0, LONG y = 0) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flags;
    if ((flags & MOUSEEVENTF_ABSOLUTE) != 0) {
        input.mi.dx = MulDiv(x, 65535, std::max(GetSystemMetrics(SM_CXSCREEN) - 1, 1));
        input.mi.dy = MulDiv(y, 65535, std::max(GetSystemMetrics(SM_CYSCREEN) - 1, 1));
    }
    SendInput(1, &input, sizeof(input));
}

void MoveMouseTo(LONG x, LONG y) {
    SendMouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, x, y);
}

void SendKey(WORD key, bool down) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = key;
    input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
}

// Делает окно активным так, как это делает пользователь: щелчком по нему.
bool ActivateByClick(HWND window, const RECT& rect) {
    MoveMouseTo(rect.left + 30, rect.bottom - 30);
    Pump(80);
    SendMouse(MOUSEEVENTF_LEFTDOWN);
    Pump(40);
    SendMouse(MOUSEEVENTF_LEFTUP);
    Pump(350);
    if (GetForegroundWindow() != window) {
        SetForegroundWindow(window);
        Pump(350);
    }
    return GetForegroundWindow() == window;
}

void MoveAcross(const RECT& rect) {
    const LONG y = rect.top + 60;
    const LONG first = rect.left + 40;
    const LONG last = rect.right - 40;
    for (int i = 0; i < kMoveCount; ++i) {
        MoveMouseTo(first + (last - first) * i / (kMoveCount - 1), y + (i % 2) * 6);
        Pump(25);
    }
}

void PressButtonsAndKeys(const RECT& rect) {
    MoveMouseTo(rect.left + 60, rect.bottom - 40);
    Pump(60);
    for (int i = 0; i < kButtonPresses; ++i) {
        SendMouse(MOUSEEVENTF_LEFTDOWN);
        Pump(150);
        SendMouse(MOUSEEVENTF_LEFTUP);
        Pump(100);
    }
    for (int i = 0; i < kKeyPresses; ++i) {
        SendKey(kProbeKey, true);
        Pump(150);
        SendKey(kProbeKey, false);
        Pump(100);
    }
    for (int i = 0; i < kHotkeyPresses; ++i) {
        SendKey(VK_CONTROL, true);
        Pump(20);
        SendKey(VK_MENU, true);
        Pump(20);
        SendKey(kHotkeyKey, true);
        Pump(60);
        SendKey(kHotkeyKey, false);
        Pump(20);
        SendKey(VK_MENU, false);
        Pump(20);
        SendKey(VK_CONTROL, false);
        Pump(150);
    }
}

// Наблюдатель удерживает указатель в прямоугольнике внутри окна и сам переставляет его, а мы
// пробуем вывести указатель наружу. Так проверяется, действует ли «не пускать указатель на экран
// лупы», пока активно это окно.
void TryToEscape(HWND observer, const RECT& window, WPARAM which) {
    const RECT confine = ConfineRect(window);
    MoveMouseTo((confine.left + confine.right) / 2, (confine.top + confine.bottom) / 2);
    Pump(80);
    PostMessageW(observer, kMsgConfine, which, 0);
    Pump(150);
    for (int i = 0; i < kEscapeAttempts; ++i) {
        MoveMouseTo(confine.left + 20 + i * 10, confine.bottom + 150); // далеко под окном
        Pump(60);
        MoveMouseTo(confine.left + 20 + i * 10, confine.top + 20);
        Pump(40);
    }
    for (int i = 0; i < 3; ++i) {
        const LONG x = confine.left + 30 + i * 40;
        const LONG y = confine.top + 30 + i * 20;
        PostMessageW(observer, kMsgPlace, 0, MAKELPARAM(x, y));
        Pump(80);
    }
    PostMessageW(observer, kMsgConfine, 0, 0);
    Pump(150);
}

// Запускает копию программы; lower — с обычными правами вместо прав администратора.
bool SpawnCopy(const std::wstring& command_line, bool lower, PROCESS_INFORMATION& process, std::string& failure) {
    std::vector<wchar_t> buffer(command_line.begin(), command_line.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);

    if (!lower) {
        if (!CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
            failure = "CreateProcess failed, error " + std::to_string(GetLastError());
            return false;
        }
        return true;
    }

    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
            TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &token)) {
        failure = "OpenProcessToken failed, error " + std::to_string(GetLastError());
        return false;
    }
    HANDLE primary = nullptr;
    bool started = false;
    PSID medium = nullptr;
    if (!DuplicateTokenEx(token, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &primary)) {
        failure = "DuplicateTokenEx failed, error " + std::to_string(GetLastError());
    } else if (!ConvertStringSidToSidW(L"S-1-16-8192", &medium)) {
        failure = "ConvertStringSidToSid failed, error " + std::to_string(GetLastError());
    } else {
        TOKEN_MANDATORY_LABEL label{};
        label.Label.Attributes = SE_GROUP_INTEGRITY;
        label.Label.Sid = medium;
        if (!SetTokenInformation(primary, TokenIntegrityLevel, &label,
                static_cast<DWORD>(sizeof(label)) + GetLengthSid(medium))) {
            failure = "SetTokenInformation(TokenIntegrityLevel) failed, error " + std::to_string(GetLastError());
        } else if (!CreateProcessAsUserW(primary, nullptr, buffer.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                       &startup, &process)) {
            failure = "CreateProcessAsUser failed, error " + std::to_string(GetLastError());
        } else {
            started = true;
        }
    }
    if (medium) {
        LocalFree(medium);
    }
    if (primary) {
        CloseHandle(primary);
    }
    CloseHandle(token);
    return started;
}

std::map<std::string, long> ReadResults(const std::wstring& path) {
    std::map<std::string, long> values;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return values;
    }
    std::string text;
    char chunk[4096];
    DWORD read = 0;
    while (ReadFile(file, chunk, sizeof(chunk), &read, nullptr) && read != 0) {
        text.append(chunk, read);
    }
    CloseHandle(file);

    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string section;
        words >> section;
        std::string word;
        while (words >> word) {
            const size_t equals = word.find('=');
            if (equals != std::string::npos) {
                values[section + "." + word.substr(0, equals)] = std::atol(word.c_str() + equals + 1);
            }
        }
    }
    return values;
}

std::string YesNo(bool value) {
    return value ? "yes" : "NO";
}

int RunAdmin() {
    const DWORD integrity = IntegrityLevel();

    DWORD enable_lua = 0;
    DWORD size = sizeof(enable_lua);
    const bool have_lua = RegGetValueW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", L"EnableLUA", RRF_RT_REG_DWORD,
        nullptr, &enable_lua, &size) == ERROR_SUCCESS;

    WNDCLASSW window_class{};
    window_class.lpfnWndProc = AdminWndProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.lpszClassName = kAdminClass;
    RegisterClassW(&window_class);
    const HWND admin = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kAdminClass, L"administrator",
        WS_POPUP | WS_CLIPCHILDREN, kAdminRect.left, kAdminRect.top, kAdminRect.right - kAdminRect.left,
        kAdminRect.bottom - kAdminRect.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!admin) {
        Warn("inconclusive: could not create a window, error " + std::to_string(GetLastError()));
        return 0;
    }
    for (int i = 0; i < 2; ++i) {
        g_admin_buttons[i] = CreateWindowExW(0, L"BUTTON", i == 0 ? L"one" : L"two", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            250 + i * 70, 190, 60, 28, admin, nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    ShowWindow(admin, SW_SHOW);
    UpdateWindow(admin);
    Pump(200);

    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    const std::wstring result_path = std::wstring(temp_dir) + L"em-input-reach-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
    DeleteFileW(result_path.c_str());
    const std::wstring command_line = L"\"" + std::wstring(module_path) + L"\" " + kObserverSwitch + L" " +
        std::to_wstring(reinterpret_cast<UINT_PTR>(admin)) + L" \"" + result_path + L"\"";

    PROCESS_INFORMATION process{};
    std::string failure;
    bool lowered = integrity >= kIntegrityHigh;
    if (lowered && !SpawnCopy(command_line, true, process, failure)) {
        Warn("could not start the observer with ordinary rights (" + failure + "); running it with the same rights");
        lowered = false;
    }
    if (!lowered && !process.hProcess && !SpawnCopy(command_line, false, process, failure)) {
        Warn("inconclusive: could not start the observer: " + failure);
        DestroyWindow(admin);
        return 0;
    }

    HWND observer = nullptr;
    for (int attempt = 0; attempt < 150 && !observer; ++attempt) {
        Pump(100);
        observer = FindWindowW(kObserverClass, nullptr);
        if (!observer && WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0) {
            break;
        }
    }
    if (!observer) {
        Warn("inconclusive: the observer did not show its window");
        TerminateProcess(process.hProcess, 3);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        DestroyWindow(admin);
        return 0;
    }
    Pump(300);

    // Этап 1 — для сравнения: активно окно обычной программы, указатель над ним.
    const bool observer_active = ActivateByClick(observer, kObserverRect);
    PostMessageW(observer, kMsgPhase, 1, 0);
    Pump(150);
    MoveAcross(kObserverRect);
    PressButtonsAndKeys(kObserverRect);
    Pump(300);
    PostMessageW(observer, kMsgPhase, 0, 0);
    Pump(150);

    // Этап 2 — активно окно администратора, указатель над ним. Заодно в окне меняется фокус
    // и двигается каретка: так лупа узнаёт, куда смотреть при работе с клавиатуры.
    const bool admin_active = ActivateByClick(admin, kAdminRect);
    PostMessageW(observer, kMsgPhase, 2, 0);
    Pump(150);
    MoveAcross(kAdminRect);
    PressButtonsAndKeys(kAdminRect);
    for (int i = 0; i < 4; ++i) {
        SetFocus(g_admin_buttons[i % 2]);
        Pump(80);
    }
    SetFocus(admin);
    if (CreateCaret(admin, nullptr, 2, 18)) {
        ShowCaret(admin);
        for (int i = 0; i < 4; ++i) {
            SetCaretPos(30 + i * 25, 120);
            Pump(80);
        }
    }
    Pump(300);
    PostMessageW(observer, kMsgPhase, 0, 0);
    Pump(150);

    // Этап 3 — окно администратора по-прежнему активно, но указатель над окном обычной программы.
    const bool admin_still_active = GetForegroundWindow() == admin;
    PostMessageW(observer, kMsgPhase, 3, 0);
    Pump(150);
    MoveAcross(kObserverRect);
    Pump(300);
    PostMessageW(observer, kMsgPhase, 0, 0);
    Pump(150);

    // Этап 4 — окно администратора активно: удаётся ли удержать указатель в прямоугольнике
    // и переставить его.
    const bool admin_active_again = ActivateByClick(admin, kAdminRect);
    PostMessageW(observer, kMsgPhase, 4, 0);
    Pump(150);
    TryToEscape(observer, kAdminRect, 2);
    PostMessageW(observer, kMsgPhase, 0, 0);
    Pump(150);

    // Этап 5 — то же при активном окне посторонней обычной программы, для сравнения: так лупа
    // работает всегда.
    bool bystander_active = false;
    PROCESS_INFORMATION bystander_process{};
    std::string bystander_failure;
    const std::wstring bystander_command = L"\"" + std::wstring(module_path) + L"\" " + kBystanderSwitch;
    if (SpawnCopy(bystander_command, lowered, bystander_process, bystander_failure)) {
        HWND bystander = nullptr;
        for (int attempt = 0; attempt < 100 && !bystander; ++attempt) {
            Pump(100);
            bystander = FindWindowW(kBystanderClass, nullptr);
        }
        if (bystander) {
            Pump(200);
            bystander_active = ActivateByClick(bystander, kBystanderRect);
            PostMessageW(observer, kMsgPhase, 5, 0);
            Pump(150);
            TryToEscape(observer, kBystanderRect, 3);
            PostMessageW(observer, kMsgPhase, 0, 0);
            Pump(150);
            PostMessageW(bystander, kMsgFinish, 0, 0);
        }
        if (WaitForSingleObject(bystander_process.hProcess, 5000) != WAIT_OBJECT_0) {
            TerminateProcess(bystander_process.hProcess, 3);
        }
        CloseHandle(bystander_process.hThread);
        CloseHandle(bystander_process.hProcess);
    } else {
        Warn("could not start the bystander program: " + bystander_failure);
    }

    DestroyCaret();
    PostMessageW(observer, kMsgFinish, 0, 0);
    if (WaitForSingleObject(process.hProcess, 15000) != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, 3);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    DestroyWindow(admin);

    std::map<std::string, long> r = ReadResults(result_path);
    DeleteFileW(result_path.c_str());
    if (r.empty()) {
        Warn("inconclusive: the observer left no results");
        return 0;
    }

    const DWORD observer_integrity = static_cast<DWORD>(r["env.integrity"]);
    Note("environment: this process " + IntegrityName(integrity) + ", EnableLUA " +
        (have_lua ? std::to_string(enable_lua) : std::string("unknown")) + "; observer " + IntegrityName(observer_integrity) +
        ", hooks installed " + YesNo(r["env.hooks"] != 0) + ", hotkey registered " + YesNo(r["env.hotkey"] != 0) +
        ", can read the admin window rectangle " + YesNo(r["env.rect"] != 0));

    const auto describe = [&r](const std::string& phase, bool with_keys) {
        std::string text = "mouse hook saw " + std::to_string(r[phase + ".hook_moves"]) + " of " + std::to_string(kMoveCount) +
            " moves, position polling saw " + std::to_string(r[phase + ".polled_moves"]) + " moves";
        if (with_keys) {
            text += "; mouse hook saw " + std::to_string(r[phase + ".hook_buttons"]) + " of " + std::to_string(kButtonPresses) +
                " clicks; keyboard hook saw " + std::to_string(r[phase + ".hook_keys"]) + " of " +
                std::to_string(kKeyPresses + kHotkeyPresses) + " key presses; hotkey fired " +
                std::to_string(r[phase + ".hotkeys"]) + " of " + std::to_string(kHotkeyPresses) +
                " times; GetAsyncKeyState saw the key " + YesNo(r[phase + ".async_key"] != 0) + ", the mouse button " +
                YesNo(r[phase + ".async_button"] != 0);
        }
        text += "; last-input time changed " + std::to_string(r[phase + ".input_times"]) + " times";
        return text;
    };
    Note("1. ordinary window active (" + YesNo(observer_active && r["p1.foreground"] == 1) + "), pointer over it: " +
        describe("p1", true));
    Note("2. ADMIN window active (" + YesNo(admin_active && r["p2.foreground"] == 2) + "), pointer over it: " +
        describe("p2", true) + "; focus events from the admin window " + std::to_string(r["p2.focus_events"]) +
        ", caret events " + std::to_string(r["p2.caret_events"]) + ", caret readable " + YesNo(r["p2.caret_seen"] != 0));
    Note("3. ADMIN window active (" + YesNo(admin_still_active && r["p3.foreground"] == 2) +
        "), pointer over an ordinary window: " + describe("p3", false));

    const auto confinement = [&r](const std::string& phase) {
        std::string text = "ClipCursor accepted " + std::to_string(r[phase + ".confine_ok"]) + " times, refused " +
            std::to_string(r[phase + ".confine_failed"]);
        if (r[phase + ".confine_failed"] != 0) {
            text += " (error " + std::to_string(r[phase + ".confine_error"]) + ")";
        }
        text += "; while we pushed the pointer out " + std::to_string(kEscapeAttempts) + " times it was seen inside " +
            std::to_string(r[phase + ".inside"]) + " times, OUTSIDE " + std::to_string(r[phase + ".outside"]) +
            "; SetCursorPos worked " + std::to_string(r[phase + ".place_ok"]) + " of 3 times";
        if (r[phase + ".place_failed"] != 0) {
            text += " (error " + std::to_string(r[phase + ".place_error"]) + ")";
        }
        return text;
    };
    Note("4. ADMIN window active (" + YesNo(admin_active_again && r["p4.foreground"] == 2) +
        "), keeping the pointer inside a rectangle: " + confinement("p4"));
    Note("5. another ordinary program active (" + YesNo(bystander_active) +
        "), keeping the pointer inside a rectangle: " + confinement("p5"));

    const bool control_ok = r["p1.hook_moves"] > 0 && r["p1.polled_moves"] > 0;
    if (!control_ok) {
        Warn("inconclusive: simulated input did not reach even an ordinary window on this desktop");
        return 0;
    }
    if (!lowered || observer_integrity >= integrity) {
        Warn("inconclusive: the observer runs with the same rights as the admin window, so nothing is hidden from it");
        return 0;
    }
    if (r["p2.hook_moves"] > 0) {
        Warn("inconclusive: the mouse hook still works over the admin window here (input isolation seems to be off)");
        return 0;
    }
    if (r["p2.polled_moves"] == 0) {
        Error("the mouse hook is silent over the admin window AND position polling saw no movement there");
        return 1;
    }
    Note("confirmed: over the admin window the mouse hook is silent, but position polling still sees the pointer move (" +
        std::to_string(r["p2.polled_moves"]) + " moves seen)");

    // По этому признаку лупа понимает, что щелчков сейчас не видит. Ошибка в любую сторону — это
    // неверное поведение: вид либо дёргался бы после щелчков в окне администратора, либо
    // перестал бы идти за фокусом в обычных окнах.
    long seen = 0;
    long missed = 0;
    long quiet = 0;
    long alarms = 0;
    for (int phase = 0; phase < kPhaseCount; ++phase) {
        const std::string name = "p" + std::to_string(phase);
        seen += r[name + ".admin_seen"];
        missed += r[name + ".admin_missed"];
        quiet += r[name + ".ordinary_ok"];
        alarms += r[name + ".ordinary_alarm"];
    }
    const std::string counts = "with the admin window active it answered yes " + std::to_string(seen) + " of " +
        std::to_string(seen + missed) + " times; with an ordinary window active it answered yes " +
        std::to_string(alarms) + " of " + std::to_string(quiet + alarms) + " times";
    if (seen + missed < 20 || quiet + alarms < 20) {
        Warn("recognising an active admin window: too few checks to judge (" + counts + ")");
        return 0;
    }
    // Один-два расхождения возможны в самый момент смены активного окна; ошибка в правиле
    // давала бы неверный ответ всегда.
    if (missed * 20 > seen + missed || alarms * 20 > quiet + alarms) {
        Error("recognising an active admin window failed: " + counts);
        return 1;
    }
    Note("confirmed: an active admin window is recognised: " + counts);
    return 0;
}

} // namespace

int main() {
    g_actions = GetEnvironmentVariableW(L"GITHUB_ACTIONS", nullptr, 0) != 0;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 4 && std::wcscmp(argv[1], kObserverSwitch) == 0) {
        const HWND admin = reinterpret_cast<HWND>(static_cast<UINT_PTR>(std::wcstoull(argv[2], nullptr, 10)));
        return RunObserver(argv[3], admin);
    }
    if (argv && argc >= 2 && std::wcscmp(argv[1], kBystanderSwitch) == 0) {
        return RunBystander();
    }
    return RunAdmin();
}

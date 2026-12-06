// Проверка на настоящей Windows (годится и Wine): что сообщает система, когда указатель мыши идёт
// по строкам меню и выпадающего списка, и чему лупа это приписывает — мыши или клавиатуре.
//
// В версии 0.3 картинка в меню и списках дёргалась: каждая строка под указателем «получает
// фокус», и лупа в режиме Auto уводила вид к середине меню, стоило мыши на мгновение
// остановиться. С версии 0.4 смена фокуса, вызванная мышью, вид не уводит. Здесь проверяется
// сама основа этого решения — на настоящих меню и списке, тем же кодом слежения, что в лупе
// (TrackingManager, InputManager):
//
//   * программа запускает свою копию («сцену») с окном, меню и выпадающим списком;
//   * имитирует клавиши и движение мыши и смотрит, какие сообщения о фокусе пришли
//     и с какой отметкой: «из-за мыши» или нет.
//
// Код возврата 1 — если смена фокуса от движения мыши не отнесена к мыши либо смена фокуса от
// клавиш отнесена к мыши. В GitHub Actions итоги выводятся заметками на странице запуска.
// Сообщения — на английском: консоль сборочной машины кириллицу не показывает.

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "input_manager.h"
#include "tracking_manager.h"

namespace {

constexpr wchar_t kStageClass[] = L"EmFocusStage";
constexpr wchar_t kWatcherClass[] = L"EmFocusWatcher";
constexpr wchar_t kStageSwitch[] = L"--stage";
constexpr UINT kMsgFinish = WM_APP + 20;
constexpr UINT kMsgShowMenu = WM_APP + 21;

constexpr RECT kStageRect{ 60, 60, 460, 400 };
constexpr POINT kMenuCorner{ 260, 110 }; // левый верхний угол меню на экране
constexpr int kItemCount = 8;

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
        std::printf("::notice title=focus test::%s\n", Escaped(text).c_str());
    }
}

void Warn(const std::string& text) {
    std::printf("WARNING: %s\n", text.c_str());
    if (g_actions) {
        std::printf("::warning title=focus test::%s\n", Escaped(text).c_str());
    }
}

void Error(const std::string& text) {
    std::printf("FAILED: %s\n", text.c_str());
    if (g_actions) {
        std::printf("::error title=focus test::%s\n", Escaped(text).c_str());
    }
}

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
// Сцена: окно с меню и выпадающим списком в отдельном процессе (за своим процессом лупа
// не следит).
// ---------------------------------------------------------------------------------------------

HMENU g_stage_menu = nullptr;
ULONGLONG g_stage_deadline = 0;

void ShowStageMenu(HWND hwnd) {
    SetForegroundWindow(hwnd);
    TrackPopupMenu(g_stage_menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_LEFTBUTTON, kMenuCorner.x, kMenuCorner.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
}

LRESULT CALLBACK StageWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_CONTEXTMENU:
    case kMsgShowMenu:
        ShowStageMenu(hwnd);
        return 0;
    case kMsgFinish:
        PostQuitMessage(0);
        return 0;
    case WM_TIMER:
        if (GetTickCount64() >= g_stage_deadline) {
            PostQuitMessage(0);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        EndPaint(hwnd, &paint);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

int RunStage() {
    g_stage_deadline = GetTickCount64() + 120000;
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = StageWndProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.lpszClassName = kStageClass;
    RegisterClassW(&window_class);
    const HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kStageClass, L"stage", WS_POPUP | WS_CLIPCHILDREN,
        kStageRect.left, kStageRect.top, kStageRect.right - kStageRect.left, kStageRect.bottom - kStageRect.top,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
        return 2;
    }
    const HWND combo = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
        20, 20, 150, 260, window, nullptr, GetModuleHandleW(nullptr), nullptr);
    g_stage_menu = CreatePopupMenu();
    for (int i = 0; i < kItemCount; ++i) {
        const std::wstring text = L"Item number " + std::to_wstring(i + 1);
        AppendMenuW(g_stage_menu, MF_STRING, static_cast<UINT_PTR>(100 + i), text.c_str());
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }
    SendMessageW(combo, CB_SETCURSEL, 0, 0);
    SetTimer(window, 1, 500, nullptr);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DestroyMenu(g_stage_menu);
    DestroyWindow(window);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Наблюдение: тот же код слежения, что в лупе.
// ---------------------------------------------------------------------------------------------

struct Seen {
    int stage{0};
    RECT rect{};
    bool by_mouse{false};
    bool same_window{false};
};

std::vector<Seen> g_seen;
int g_stage = 0;
TrackingManager* g_tracking = nullptr;

LRESULT CALLBACK WatcherWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == TrackingManager::kAsyncResultMessage && g_tracking) {
        g_tracking->DispatchAsyncResults();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool IsModifier(DWORD vk) {
    switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU:
    case VK_LWIN: case VK_RWIN:
        return true;
    default:
        return false;
    }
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

POINT g_pointer{};

// Ведёт указатель к точке несколькими шагами, как рука.
void GlideTo(LONG x, LONG y) {
    const POINT from = g_pointer;
    for (int step = 1; step <= 5; ++step) {
        SendMouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, from.x + (x - from.x) * step / 5, from.y + (y - from.y) * step / 5);
        Pump(20);
    }
    g_pointer = POINT{ x, y };
}

void Click() {
    SendMouse(MOUSEEVENTF_LEFTDOWN);
    Pump(40);
    SendMouse(MOUSEEVENTF_LEFTUP);
}

void Tap(WORD key) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = key;
    SendInput(1, &input, sizeof(input));
    Pump(40);
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
}

struct StageTotals {
    int total{0};
    int by_mouse{0};
    int same_window{0};
    RECT last{};
};

StageTotals Totals(int stage) {
    StageTotals totals;
    for (const Seen& seen : g_seen) {
        if (seen.stage == stage) {
            ++totals.total;
            totals.by_mouse += seen.by_mouse ? 1 : 0;
            totals.same_window += seen.same_window ? 1 : 0;
            totals.last = seen.rect;
        }
    }
    return totals;
}

std::string Size(const RECT& rect) {
    return std::to_string(rect.right - rect.left) + "x" + std::to_string(rect.bottom - rect.top);
}

std::string Describe(int stage) {
    const StageTotals totals = Totals(stage);
    std::string text = std::to_string(totals.total) + " focus changes, " + std::to_string(totals.by_mouse) +
        " attributed to the mouse";
    if (totals.total != 0) {
        text += "; reported rectangle " + Size(totals.last);
    }
    return text;
}

// Наводит указатель на строки списка или меню: rows — номера строк, count — сколько их всего.
void PointAtRows(const RECT& list, int count, const std::vector<int>& rows, LONG margin) {
    const LONG x = list.left + (list.right - list.left) / 2;
    const LONG height = list.bottom - list.top - 2 * margin;
    for (const int row : rows) {
        GlideTo(x, list.top + margin + height * (2 * row + 1) / (2 * count));
        Pump(300);
    }
}

int RunWatcher() {
    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(module_path) + L"\" " + kStageSwitch;
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        Warn("inconclusive: could not start the stage program, error " + std::to_string(GetLastError()));
        return 0;
    }
    HWND stage = nullptr;
    for (int attempt = 0; attempt < 150 && !stage; ++attempt) {
        Pump(100);
        stage = FindWindowW(kStageClass, nullptr);
    }
    const auto finish = [&process](HWND window) {
        if (window) {
            PostMessageW(window, kMsgFinish, 0, 0);
        }
        if (WaitForSingleObject(process.hProcess, 5000) != WAIT_OBJECT_0) {
            TerminateProcess(process.hProcess, 3);
        }
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    };
    if (!stage) {
        Warn("inconclusive: the stage program did not show its window");
        finish(nullptr);
        return 0;
    }

    WNDCLASSW window_class{};
    window_class.lpfnWndProc = WatcherWndProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = kWatcherClass;
    RegisterClassW(&window_class);
    const HWND watcher = CreateWindowExW(0, kWatcherClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);

    TrackingManager tracking;
    InputManager input;
    g_tracking = &tracking;
    tracking.SetMode(TrackingMode::Auto);
    tracking.SetFocusCallback([](const FocusChange& change) {
        g_seen.push_back(Seen{ g_stage, change.rect, change.by_mouse, change.same_window });
    });
    // Как в лупе (App::OnKeyEvent): нажатие клавиши отмечается; автоповтор зажатого Shift, Ctrl
    // или Alt новым нажатием не считается.
    input.SetKeyCallback([&tracking](WPARAM msg, LPARAM data) -> bool {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
        const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        if (info && down && (!IsModifier(info->vkCode) || (GetAsyncKeyState(static_cast<int>(info->vkCode)) & 0x8000) == 0)) {
            tracking.NoteKeyPress();
        }
        return false;
    });
    tracking.Start(watcher);
    input.Start();
    Pump(300);

    GetCursorPos(&g_pointer);

    // 1. Окно сцены делается активным щелчком.
    g_stage = 1;
    GlideTo(kStageRect.left + 40, kStageRect.bottom - 40);
    Click();
    Pump(500);
    const bool stage_active = GetForegroundWindow() == stage;
    g_stage = 0;
    Pump(1300); // «недавно двигали мышь» успевает устареть

    // 2. Меню открыто клавишей и пройдено стрелками.
    g_stage = 2;
    Tap(VK_APPS);
    HWND menu = nullptr;
    for (int attempt = 0; attempt < 15 && !menu; ++attempt) {
        Pump(100);
        menu = FindWindowW(L"#32768", nullptr);
    }
    bool menu_by_key = menu != nullptr;
    if (!menu) {
        PostMessageW(stage, kMsgShowMenu, 0, 0);
        for (int attempt = 0; attempt < 15 && !menu; ++attempt) {
            Pump(100);
            menu = FindWindowW(L"#32768", nullptr);
        }
    }
    RECT menu_rect{};
    if (menu) {
        Pump(300);
        GetWindowRect(menu, &menu_rect);
        for (int i = 0; i < 4; ++i) {
            Tap(VK_DOWN);
            Pump(200);
        }
        Pump(300);
    }
    g_stage = 0;

    if (menu) {
        // 3. Указатель идёт по строкам меню, задерживаясь на каждой.
        g_stage = 3;
        PointAtRows(menu_rect, kItemCount, { 5, 6, 7, 3, 2, 1 }, 3);
        Pump(300);
        g_stage = 0;

        // 4. Указатель стоит полторы секунды, затем снова стрелки.
        Pump(1500);
        g_stage = 4;
        for (int i = 0; i < 3; ++i) {
            Tap(VK_DOWN);
            Pump(200);
        }
        Pump(300);
        g_stage = 0;

        Tap(VK_ESCAPE);
        Pump(500);
    }

    // 5. Выпадающий список открыт щелчком, указатель идёт по его строкам.
    const HWND combo = FindWindowExW(stage, nullptr, L"ComboBox", nullptr);
    RECT combo_rect{};
    HWND list = nullptr;
    RECT list_rect{};
    if (combo && GetWindowRect(combo, &combo_rect)) {
        g_stage = 5;
        GlideTo((combo_rect.left + combo_rect.right) / 2, (combo_rect.top + combo_rect.bottom) / 2);
        Pump(100);
        Click();
        for (int attempt = 0; attempt < 15 && !list; ++attempt) {
            Pump(100);
            const HWND candidate = FindWindowW(L"ComboLBox", nullptr);
            if (candidate && IsWindowVisible(candidate)) {
                list = candidate;
            }
        }
        Pump(300);
        g_stage = 0;
        if (list) {
            // 7. Указатель идёт по строкам списка.
            g_stage = 7;
            GetWindowRect(list, &list_rect);
            PointAtRows(list_rect, kItemCount, { 2, 3, 4, 6, 5, 1 }, 1);
            Pump(300);
            g_stage = 0;
        }

        if (list) {
            // 6. Указатель стоит, список проходят стрелками.
            Pump(1500);
            g_stage = 6;
            for (int i = 0; i < 3; ++i) {
                Tap(VK_DOWN);
                Pump(200);
            }
            Pump(300);
            g_stage = 0;
        }
        Tap(VK_ESCAPE);
        Pump(400);
    }

    input.Stop();
    tracking.Stop();
    g_tracking = nullptr;
    finish(stage);
    if (watcher) {
        DestroyWindow(watcher);
    }

    Note(std::string("stage window activated by a click (") + (stage_active ? "yes" : "NO") + "): " + Describe(1));
    if (!menu) {
        Warn("the menu did not open: nothing to check for menus");
    } else {
        Note(std::string("menu ") + Size(menu_rect) + (menu_by_key ? " opened with the keyboard" : " opened on request") +
            ", arrow keys: " + Describe(2));
        Note("menu, pointer moved over 6 rows: " + Describe(3));
        Note("menu, pointer resting, arrow keys again: " + Describe(4));
    }
    if (!list) {
        Warn("the drop-down list did not open: nothing to check for lists");
    } else {
        Note("drop-down list " + Size(list_rect) + " opened by a click: " + Describe(5));
        Note("drop-down list, pointer moved over 6 rows: " + Describe(7));
        Note("drop-down list, pointer resting, arrow keys: " + Describe(6));
    }

    int failures = 0;
    for (const int stage_number : { 1, 3, 5, 7 }) {
        const StageTotals totals = Totals(stage_number);
        if (totals.by_mouse != totals.total) {
            ++failures;
            Error("step " + std::to_string(stage_number) + ": " + std::to_string(totals.total - totals.by_mouse) +
                " focus changes caused by the mouse were NOT attributed to the mouse");
        }
    }
    for (const int stage_number : { 2, 4, 6 }) {
        const StageTotals totals = Totals(stage_number);
        if (totals.by_mouse != 0) {
            ++failures;
            Error("step " + std::to_string(stage_number) + ": " + std::to_string(totals.by_mouse) +
                " focus changes caused by the keyboard were attributed to the mouse");
        }
    }
    if (failures == 0) {
        const int keyed = Totals(2).total + Totals(4).total + Totals(6).total;
        const auto conclude = [](const char* what, int changes) {
            if (changes == 0) {
                Warn(std::string("this Windows reported no focus changes while the pointer moved over ") + what);
            } else {
                Note(std::string("confirmed: moving the pointer over ") + what + " changes the focus (" +
                    std::to_string(changes) + " changes), and every such change is attributed to the mouse");
            }
        };
        if (menu) {
            conclude("menu rows", Totals(3).total);
        }
        if (list) {
            conclude("drop-down list rows", Totals(7).total);
        }
        Note(std::to_string(keyed) + " focus changes made with the keyboard, none attributed to the mouse");
    }
    return failures == 0 ? 0 : 1;
}

} // namespace

int main() {
    g_actions = GetEnvironmentVariableW(L"GITHUB_ACTIONS", nullptr, 0) != 0;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2 && std::wcscmp(argv[1], kStageSwitch) == 0) {
        return RunStage();
    }
    return RunWatcher();
}

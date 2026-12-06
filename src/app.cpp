#include "app.h"

#include "capture_engine.h"
#include "config.h"
#include "hotkey_manager.h"
#include "input_manager.h"
#include "input_reach.h"
#include "logger.h"
#include "magnifier_window.h"
#include "monitor_manager.h"
#include "settings_dialog.h"
#include "tracking_manager.h"
#include "tray_icon.h"
#include "version.h"
#include "view_follow.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <shellapi.h>
#include <windowsx.h>
#include <dbt.h>
#include <wtsapi32.h>

namespace {
// Имя класса не меняем: по нему копии программы (в том числе прежних версий) находят друг друга.
constexpr wchar_t kAppWindowClass[] = L"ElectronicMagnifierMessageWindow";
// Ключи командной строки, с которыми программа перезапускает саму себя.
constexpr wchar_t kRestartSwitch[] = L"--restarted";
constexpr wchar_t kCenterSwitch[] = L"--center=";

constexpr UINT_PTR kTimerId = 1;
constexpr UINT kUpdateIntervalMs = 16;
constexpr float kZoomStep = 0.25f;
constexpr float kMinZoom = 1.0f;
constexpr float kMaxZoom = 12.0f;
constexpr ULONGLONG kCaretFollowTimeoutMs = 600;
constexpr ULONGLONG kMouseFollowTimeoutMs = 160;
constexpr ULONGLONG kFocusFollowTimeoutMs = 900;
constexpr ULONGLONG kBypassDurationMs = 5000;
constexpr ULONGLONG kBypassHoldThresholdMs = 500;
constexpr ULONGLONG kInactivityRestartMs = 60000;
constexpr ULONGLONG kStatusBadgeDurationMs = 2000;
constexpr float kPreviousCenterRecordThreshold = 160.0f;
constexpr ULONGLONG kPreviousCenterRecordCooldownMs = 500;
constexpr float kClickLimitPixelsPerSecond = 50.0f;
// Сдвиг цели не больше этого (в точках рабочего экрана за такт) вид повторяет точь-в-точь.
constexpr float kFollowRigidPixels = 12.0f;
constexpr ULONGLONG kEndHoldThresholdMs = 1000;
constexpr ULONGLONG kEndIgnoreCursorMs = 500;

// Как часто включённая, но не работающая лупа пробует запуститься (нет монитора, нет захвата).
constexpr ULONGLONG kStartRetryMs = 1500;
constexpr ULONGLONG kStartRetrySlowMs = 4000;
constexpr int kStartRetryFastCount = 4;
constexpr ULONGLONG kQuickRetryMs = 300;
// Windows присылает о смене мониторов несколько оповещений подряд: ждём, пока они утихнут.
constexpr ULONGLONG kDisplaySettleMs = 700;
// Захват прервался: сначала пробуем возобновить его, не трогая окно лупы.
constexpr ULONGLONG kCaptureRetryMs = 500;
constexpr ULONGLONG kCaptureRetryUnavailableMs = 300000;
constexpr int kCaptureRetryLimit = 4;
constexpr ULONGLONG kDesktopCheckMs = 500;
constexpr ULONGLONG kSuspendFlagMaxMs = 20000;
constexpr ULONGLONG kConfigSaveDelayMs = 1000;
constexpr ULONGLONG kForcedCenterWaitMs = 400;
constexpr ULONGLONG kWindowSweepMs = 250;
constexpr ULONGLONG kHookCheckMs = 1000;
constexpr LONG kHookLagMs = 3000;
constexpr ULONGLONG kHookReinstallMinMs = 10000;
constexpr ULONGLONG kAppFlagsTtlMs = 1000;
constexpr ULONGLONG kTrayMenuReopenGuardMs = 200;
constexpr ULONGLONG kRestartHandoverMs = 15000;
constexpr int kFirstFrameAttempts = 8;
// Захват не возобновляется даже после полной пересборки лупы: паузы между пересборками растут
// до этого предела.
constexpr ULONGLONG kCaptureRestartMaxDelayMs = 30000;
constexpr float kMinPointerScale = 0.5f;
constexpr float kMaxPointerScale = 8.0f;
constexpr int kPointerReportLimit = 6;
constexpr int kEndReleaseChecks = 3;
// О пробуждении Windows сообщает дважды подряд: второе оповещение пропускаем.
constexpr ULONGLONG kResumeRepeatMs = 10000;
// Значок в области уведомлений не создался: пробуем снова, всё реже.
constexpr ULONGLONG kTrayRetryFirstMs = 3000;
constexpr ULONGLONG kTrayRetryMaxMs = 300000;

enum TrayCommand : UINT {
    kCmdToggleMagnifier = 40001,
    kCmdSettings,
    kCmdClose,
};

// Программы, для которых в коде есть особые правила слежения.
enum ForegroundApp : unsigned {
    kAppWhatsApp = 1u << 0,
    kAppTelegram = 1u << 1,
    kAppPutty = 1u << 2,
};

// Сколько прошло с момента since. Отметки времени ставят и перехватчики ввода, поэтому since
// может оказаться чуть позже, чем now, взятое в начале обработки: тогда это ноль, а не «вечность».
ULONGLONG Elapsed(ULONGLONG now, ULONGLONG since) {
    return now > since ? now - since : 0;
}

bool PointInRect(const RECT& rect, const POINT& pt) {
    return pt.x >= rect.left && pt.x < rect.right && pt.y >= rect.top && pt.y < rect.bottom;
}

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool SameMonitor(const MonitorInfo& a, const MonitorInfo& b) {
    return a.handle == b.handle && SameRect(a.bounds, b.bounds) && a.primary == b.primary &&
        a.device_name == b.device_name;
}

bool SameView(const ViewState& a, const ViewState& b) {
    return SameRect(a.source_region, b.source_region) && a.zoom == b.zoom &&
        a.cursor_visible == b.cursor_visible && a.invert_colors == b.invert_colors &&
        a.cursor_x == b.cursor_x && a.cursor_y == b.cursor_y;
}

bool KeyDown(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool IsModifierKey(DWORD vk) {
    switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_CAPITAL:
        return true;
    default:
        return false;
    }
}

// «\\.\DISPLAY2», «\\\\.\\DISPLAY2» (как в примере из README) и «display2» — один и тот же монитор.
std::wstring DisplayToken(const std::wstring& name) {
    const size_t slash = name.find_last_of(L"\\/");
    std::wstring token = slash == std::wstring::npos ? name : name.substr(slash + 1);
    std::transform(token.begin(), token.end(), token.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towupper(ch)); });
    return token;
}

std::wstring MonitorDescription(const MonitorInfo& monitor) {
    return monitor.device_name + L" (" + std::to_wstring(monitor.bounds.right - monitor.bounds.left) + L"x" +
        std::to_wstring(monitor.bounds.bottom - monitor.bounds.top) + L")";
}

// Всё, по чему можно опознать программу окна: путь к её exe, заголовок и класс окна.
std::wstring WindowIdentity(HWND hwnd) {
    std::wstring identity;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0) {
        if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t path[MAX_PATH * 4]{};
            DWORD size = static_cast<DWORD>(std::size(path));
            if (QueryFullProcessImageNameW(process, 0, path, &size) != 0 && size > 0) {
                identity.append(path, size);
            }
            CloseHandle(process);
        }
    }
    identity.push_back(L'\n');

    wchar_t title[256]{};
    const int title_length = GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
    if (title_length > 0) {
        identity.append(title, static_cast<size_t>(title_length));
    }
    identity.push_back(L'\n');

    wchar_t class_name[256]{};
    const int class_length = GetClassNameW(hwnd, class_name, static_cast<int>(std::size(class_name)));
    if (class_length > 0) {
        identity.append(class_name, static_cast<size_t>(class_length));
    }

    std::transform(identity.begin(), identity.end(), identity.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return identity;
}

// Окна других запущенных копий лупы. Версии до 0.2 создавали окно только для сообщений
// (HWND_MESSAGE), новая — обычное скрытое окно, поэтому ищем среди тех и других.
std::vector<HWND> FindOtherInstanceWindows() {
    const DWORD current_pid = GetCurrentProcessId();
    std::vector<HWND> windows;
    for (HWND parent : { static_cast<HWND>(nullptr), HWND_MESSAGE }) {
        HWND hwnd = nullptr;
        for (int guard = 0; guard < 64; ++guard) {
            hwnd = FindWindowExW(parent, hwnd, kAppWindowClass, nullptr);
            if (!hwnd) {
                break;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != current_pid && std::find(windows.begin(), windows.end(), hwnd) == windows.end()) {
                windows.push_back(hwnd);
            }
        }
    }
    return windows;
}

// true — других копий лупы не осталось.
bool CloseOtherInstances() {
    std::vector<HWND> others = FindOtherInstanceWindows();
    if (others.empty()) {
        return true;
    }

    for (HWND window : others) {
        SendMessageTimeoutW(window, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, nullptr);
    }

    const ULONGLONG deadline = GetTickCount64() + 3000;
    while (GetTickCount64() < deadline) {
        others = FindOtherInstanceWindows();
        if (others.empty()) {
            return true;
        }
        Sleep(30);
    }

    // Прежняя копия зависла. Если её оставить, у неё останутся сочетания клавиш, перехват ввода
    // и окно поверх всех остальных.
    for (HWND window : others) {
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (pid == 0) {
            continue;
        }
        if (HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)) {
            if (TerminateProcess(process, 0)) {
                WaitForSingleObject(process, 2000);
            }
            CloseHandle(process);
        }
    }

    if (FindOtherInstanceWindows().empty()) {
        Logger::Error(L"Прежняя копия лупы не ответила на просьбу закрыться и была завершена принудительно");
        return true;
    }
    Logger::Error(L"Прежнюю копию лупы закрыть не удалось: вероятно, она запущена от имени администратора");
    return false;
}

const wchar_t* TrackingModeLabel(TrackingMode mode) {
    switch (mode) {
    case TrackingMode::Auto: return L"Auto";
    case TrackingMode::Caret: return L"Caret";
    case TrackingMode::Mouse: return L"Mouse";
    case TrackingMode::Focus: return L"Focus";
    case TrackingMode::Manual: return L"Manual";
    }
    return L"";
}
} // namespace

App::App() = default;

App::~App() {
    Shutdown();
}

int App::Run() {
    if (!Initialize()) {
        Shutdown();
        return -1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    Shutdown();
    return static_cast<int>(msg.wParam);
}

bool App::Initialize() {
    instance_ = GetModuleHandleW(nullptr);
    ParseCommandLine();

    if (!quiet_start_) {
        Logger::Info(L"Запуск Electronic Magnifier " EM_VERSION);
    }

    if (!RegisterMessageWindow()) {
        Logger::Failure(L"Не удалось создать служебное окно программы", static_cast<long>(GetLastError()));
        return false;
    }

    config_ = std::make_unique<Config>();
    monitors_ = std::make_unique<MonitorManager>();
    capture_ = std::make_unique<CaptureEngine>();
    magnifier_ = std::make_unique<MagnifierWindow>();
    tracking_ = std::make_unique<TrackingManager>();
    input_ = std::make_unique<InputManager>();
    hotkeys_ = std::make_unique<HotkeyManager>();
    tray_ = std::make_unique<TrayIcon>();
    settings_ = std::make_unique<SettingsDialog>();

    if (!InitializeComponents()) {
        return false;
    }

    ready_ = true;
    return true;
}

void App::ParseCommandLine() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return;
    }

    const size_t center_prefix = std::wcslen(kCenterSwitch);
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == kRestartSwitch) {
            quiet_start_ = true;
            launched_quietly_ = true;
        } else if (arg.compare(0, center_prefix, kCenterSwitch) == 0) {
            const wchar_t* text_x = arg.c_str() + center_prefix;
            wchar_t* end = nullptr;
            const long x = std::wcstol(text_x, &end, 10);
            if (end != text_x && *end == L',') {
                const wchar_t* text_y = end + 1;
                const long y = std::wcstol(text_y, &end, 10);
                if (end != text_y) {
                    restore_center_ = FloatPoint{ static_cast<float>(x), static_cast<float>(y) };
                }
            }
        }
    }
    LocalFree(argv);
}

void App::Shutdown() {
    ready_ = false;
    FlushConfig();

    if (magnifier_active_) {
        StopMagnifier();
    }

    if (message_window_) {
        KillTimer(message_window_, kTimerId);
    }
    ReleaseCursorBlocking();

    if (input_) {
        input_->Stop();
    }
    if (tracking_) {
        tracking_->Stop();
    }
    if (hotkeys_ && message_window_) {
        hotkeys_->UnregisterAll(message_window_);
    }
    if (tray_) {
        tray_->Destroy();
    }
    if (tray_menu_) {
        DestroyMenu(tray_menu_);
        tray_menu_ = nullptr;
    }
    if (session_notifications_ && message_window_) {
        WTSUnRegisterSessionNotification(message_window_);
        session_notifications_ = false;
    }

    settings_.reset();
    tray_.reset();
    hotkeys_.reset();
    input_.reset();
    tracking_.reset();
    magnifier_.reset();
    capture_.reset();
    monitors_.reset();
    config_.reset();

    if (message_window_) {
        // Окно уничтожается последним: по нему новая копия программы узнаёт, что прежняя
        // уже освободила сочетания клавиш и значок.
        SetWindowLongPtrW(message_window_, GWLP_USERDATA, 0);
        DestroyWindow(message_window_);
        message_window_ = nullptr;
    }
}

bool App::InitializeComponents() {
    zoom_ = std::clamp(config_->Data().zoom, kMinZoom, kMaxZoom);
    tracking_mode_ = config_->Data().mode;
    cursor_block_enabled_ = config_->Data().block_cursor;
    invert_colors_ = config_->Data().invert_colors;
    pointer_scale_ = config_->Data().pointer_scale;
    if (!(pointer_scale_ > 0.0f)) {
        pointer_scale_ = 1.0f; // ноль, отрицательное число или вовсе не число
    }
    pointer_scale_ = std::clamp(pointer_scale_, kMinPointerScale, kMaxPointerScale);
    last_caret_target_tick_ = 0;
    last_user_activity_tick_ = GetTickCount64();
    status_overlay_dirty_ = true;
    has_putty_anchor_ = false;
    putty_anchor_source_ = {};
    GetCursorPos(&mouse_position_);

    // Сначала показываем картинку и только потом просим закрыться прежнюю копию программы:
    // при плановом перезапуске её окно остаётся на экране, пока не готово новое, и экран
    // лупы не мигает. Перехват ввода и сочетания клавиш включаются уже после этого.
    magnifier_enabled_ = true;
    const bool started = TryStartMagnifier(!quiet_start_);
    for (int attempt = 0; started && !has_presented_ && attempt < kFirstFrameAttempts; ++attempt) {
        RenderFrame(GetTickCount64());
    }
    if (quiet_start_ && !started && !FindOtherInstanceWindows().empty()) {
        // Плановый перезапуск, а показать картинку новая копия не может. Прежняя копия при
        // этом работает — её не трогаем и уходим сами: она подождёт и продолжит как раньше.
        Logger::Error(L"Плановый перезапуск отменён: новая копия лупы не смогла начать работу, прежняя остаётся");
        return false;
    }
    if (!CloseOtherInstances()) {
        // Двум копиям работать вместе нельзя: сочетания клавиш остались бы у прежней, а окна
        // лупы спорили бы за экран. Уступаем прежней копии и говорим об этом пользователю.
        const bool tell_user = !quiet_start_;
        if (magnifier_active_) {
            StopMagnifier();
        }
        if (tell_user) {
            MessageBoxW(nullptr,
                L"Лупа уже запущена, и закрыть прежнюю копию не удалось — вероятно, она запущена "
                L"от имени администратора.\n\nЗакройте её сочетанием Ctrl+Alt+Z (или программой "
                L"STOP-magnifier, запущенной от имени администратора) и запустите лупу снова.",
                L"Electronic Magnifier", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        }
        return false;
    }

    tracking_->SetMode(tracking_mode_);
    tracking_->SetCaretCallback([this](const POINT& pt) {
        caret_position_ = pt;
        const ULONGLONG now = GetTickCount64();
        last_caret_tick_ = now;
        caret_since_focus_ = true;
        MarkUserActivity();
        if (forced_center_deadline_ != 0) {
            if (now <= forced_center_deadline_) {
                CenterOnCaretNow(true);
            } else {
                forced_center_deadline_ = 0;
            }
        }
    });
    tracking_->SetMouseCallback([this](const POINT& pt) {
        NoteMouseMoved(pt);
    });
    tracking_->SetFocusCallback([this](const FocusChange& change) {
        focus_rect_ = change.rect;
        focus_by_mouse_ = change.by_mouse;
        // К только что появившемуся окну вид идёт всегда; внутри прежнего — только если нужно.
        focus_in_view_ = change.same_window && ViewAlreadyInside(change.rect);
        // Щелчков в окне программы, запущенной от имени администратора, лупа не видит и отнести
        // смену фокуса к мыши не может. Там щелчок узнаётся иначе: фокус получил элемент, на
        // котором стоит указатель, и указатель этот у пользователя перед глазами.
        focus_under_pointer_ = !change.by_mouse && PointerOnFocus(change.rect) && ForegroundAboveUs();
        caret_since_focus_ = false;
        mouse_since_focus_ = false;
        last_focus_tick_ = GetTickCount64();
        MarkUserActivity();
    });
    tracking_->SetWheelCallback([this](int delta) -> bool {
        MarkUserActivity();
        // Состояние клавиш спрашиваем у Windows, а не ведём сами: собственный учёт сбивается,
        // если отпускание клавиши до программы не дошло (окно администратора, экран блокировки).
        if (!KeyDown(VK_CONTROL) || !KeyDown(VK_MENU)) {
            return false;
        }
        float steps = static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA);
        if (std::abs(steps) < std::numeric_limits<float>::epsilon()) {
            return true;
        }
        ChangeZoom(kZoomStep * steps);
        return true;
    });
    tracking_->SetClickCallback([this](const POINT& pt) {
        OnMouseLeftClick(pt);
    });
    tracking_->Start(message_window_);

    input_->SetKeyCallback([this](WPARAM msg, LPARAM data) -> bool {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
        return info ? OnKeyEvent(msg, info->vkCode) : false;
    });
    input_->Start();

    hotkeys_->SetHandler([this](HotkeyAction action) {
        MarkUserActivity();
        switch (action) {
        case HotkeyAction::ToggleMagnifier:
            ToggleMagnifier();
            break;
        case HotkeyAction::ZoomIn:
            ChangeZoom(kZoomStep);
            break;
        case HotkeyAction::ZoomOut:
            ChangeZoom(-kZoomStep);
            break;
        case HotkeyAction::SwitchMode:
            CycleTrackingMode();
            break;
        case HotkeyAction::ToggleInvert:
            ToggleInvertColors();
            break;
        case HotkeyAction::ToggleMousePassThrough:
            cursor_block_enabled_ = !cursor_block_enabled_;
            config_->Data().block_cursor = cursor_block_enabled_;
            SaveConfigNow();
            if (!cursor_block_enabled_) {
                ReleaseCursorBlocking();
            }
            UpdateTray();
            break;
        case HotkeyAction::OpenSettings:
            OnSettingsRequested();
            break;
        case HotkeyAction::ShowCurrentTime:
            ShowCurrentTimeBadge();
            break;
        case HotkeyAction::ForceRestart:
            ForceRestart();
            break;
        case HotkeyAction::Quit:
            RequestExit();
            break;
        }
    });
    hotkeys_->RegisterDefaults(message_window_);

    if (!tray_->Create(message_window_)) {
        // Так бывает при автозапуске, пока не загрузился Проводник: значок появится позже —
        // по его сообщению TaskbarCreated или при одной из повторных попыток.
        Logger::Info(L"Значок в области уведомлений пока не создан: панель задач ещё не готова");
        next_tray_attempt_tick_ = GetTickCount64() + kTrayRetryFirstMs;
    }
    tray_menu_ = CreatePopupMenu();
    if (tray_menu_) {
        AppendMenuW(tray_menu_, MF_STRING, kCmdToggleMagnifier, L"Magnifier on\tCtrl+Alt+M");
        AppendMenuW(tray_menu_, MF_STRING, kCmdSettings, L"Settings...\tCtrl+Alt+O");
        AppendMenuW(tray_menu_, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(tray_menu_, MF_STRING, kCmdClose, L"Close\tCtrl+Alt+Z");
    }

    SetTimer(message_window_, kTimerId, kUpdateIntervalMs, nullptr);

    HWND foreground = GetForegroundWindow();
    DWORD thread_id = 0;
    if (foreground) {
        thread_id = GetWindowThreadProcessId(foreground, nullptr);
    }
    last_keyboard_layout_ = GetKeyboardLayout(thread_id);

    UpdateStatusOverlay();
    UpdateTray();
    if (!started && !quiet_start_) {
        NotifyWaiting();
    }
    quiet_start_ = false;
    return true;
}

bool App::OnKeyEvent(WPARAM msg, DWORD vk) {
    const bool key_down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    const bool key_up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
    if (!key_down && !key_up) {
        return false;
    }
    MarkUserActivity();
    const ULONGLONG now = GetTickCount64();

    // С этого нажатия компьютером управляет клавиатура: смена фокуса после него — уже не
    // следствие движения мыши. Автоповтор зажатого Shift, Ctrl или Alt новым нажатием не
    // считается: внутри перехватчика GetAsyncKeyState показывает состояние ДО этого события.
    if (key_down && tracking_ && (!IsModifierKey(vk) || !KeyDown(static_cast<int>(vk)))) {
        tracking_->NoteKeyPress();
    }

    if (vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL) {
        if (key_down) {
            // Внутри перехватчика GetAsyncKeyState показывает состояние клавиши ДО этого
            // события. Так новое нажатие отличается от автоповтора, даже если отпускание
            // когда-то до нас не дошло и control_down_ остался выставленным.
            if (!control_down_ || !KeyDown(VK_CONTROL)) {
                control_down_ = true;
                control_press_tick_ = now;
            }
        } else if (control_down_) {
            control_down_ = false;
            if (Elapsed(now, control_press_tick_) >= kBypassHoldThresholdMs) {
                cursor_bypass_until_ = now + kBypassDurationMs;
                bypass_active_ = true;
                ReleaseCursorBlocking();
            }
        }
        // Сами нажатия и отпускания Ctrl от Windows никогда не скрываем: иначе система
        // считает клавишу зажатой и после того, как её отпустили.
        return false;
    }

    if (vk == VK_END) {
        if (key_down && !end_key_down_) {
            end_key_down_ = true;
            end_press_tick_ = now;
            end_alignment_active_ = false;
            end_ignore_inputs_until_ = 0;
            has_putty_anchor_ = false;
        } else if (key_up && end_key_down_) {
            end_key_down_ = false;
            end_alignment_active_ = false;
            end_ignore_inputs_until_ = now + kEndIgnoreCursorMs;
        }
    }

    if ((vk == VK_LWIN || vk == VK_RWIN) && key_up) {
        if (tracking_ && FollowsCaret() && tracking_->RequestCaretRefresh()) {
            CenterOnCaretNow();
        }
        return false;
    }

    if (!key_down || IsModifierKey(vk)) {
        return false;
    }

    if (vk == 'Z' && KeyDown(VK_CONTROL) && KeyDown(VK_MENU)) {
        RequestExit();
        return true;
    }

    // Вид переходит к каретке только там, где это задумано: в режимах Auto и Caret, а также
    // в программах с принудительным слежением. И только к каретке, положение которой известно
    // сейчас: «последнее известное» место устаревает и уводит картинку в сторону.
    const bool force = ShouldForceCaretOnKey(vk);
    if (tracking_ && (force || FollowsCaret())) {
        if (force) {
            // Программа обработает нажатие и сдвинет каретку уже после нас: ещё некоторое
            // время каждое сообщение о каретке ставит вид на неё (см. обработчик каретки).
            forced_center_deadline_ = now + kForcedCenterWaitMs;
            tracking_->FollowCaretUntil(forced_center_deadline_);
        }
        const bool caret_known = tracking_->RequestCaretRefresh();
        if (caret_known && !force) {
            CenterOnCaretNow();
        }
    }
    return false;
}

bool App::SelectMonitors(std::wstring& failure) {
    monitors_selected_ = false;
    monitors_->Refresh();
    const auto& list = monitors_->Monitors();
    if (list.size() < 2) {
        failure = L"Подключён только один монитор: для лупы нужен второй.";
        return false;
    }

    auto find_by_name = [&](const std::wstring& name) -> int {
        if (name.empty()) {
            return -1;
        }
        const std::wstring token = DisplayToken(name);
        for (size_t i = 0; i < list.size(); ++i) {
            if (DisplayToken(list[i].device_name) == token) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    // Основной экран под лупу не отдаём никогда: на нём работают.
    auto usable_for_magnifier = [&](int index) {
        return index >= 0 && !list[static_cast<size_t>(index)].primary;
    };

    const std::wstring wanted_magnifier = config_->Data().magnifier_monitor;
    int magnifier = find_by_name(wanted_magnifier);
    if (!usable_for_magnifier(magnifier)) {
        magnifier = -1;
    }
    if (magnifier < 0 && wanted_magnifier.empty()) {
        // В настройках экран лупы не задан: как и в прежних версиях, это монитор №2.
        magnifier = find_by_name(L"DISPLAY2");
        if (!usable_for_magnifier(magnifier)) {
            magnifier = -1;
        }
    }
    if (magnifier < 0) {
        int candidate = -1;
        int candidates = 0;
        for (size_t i = 0; i < list.size(); ++i) {
            if (!list[i].primary) {
                ++candidates;
                if (candidate < 0) {
                    candidate = static_cast<int>(i);
                }
            }
        }
        if (candidates == 0) {
            failure = L"Нет монитора, который можно отдать под лупу: основной экран лупа не занимает.";
            return false;
        }
        if (candidates > 1 && !wanted_magnifier.empty()) {
            // Занять наугад один из рабочих мониторов было бы хуже, чем подождать.
            failure = L"Экран лупы (" + wanted_magnifier +
                L") не подключён или стал основным, а подходящих мониторов несколько. "
                L"Укажите нужный в config.json (параметр magnifierMonitor).";
            return false;
        }
        // Не основной монитор всего один (или выбор ещё не сделан) — берём его.
        magnifier = candidate;
    }

    int source = find_by_name(config_->Data().source_monitor);
    if (source == magnifier) {
        source = -1;
    }
    if (source < 0) {
        for (size_t i = 0; i < list.size(); ++i) {
            if (static_cast<int>(i) != magnifier && list[i].primary) {
                source = static_cast<int>(i);
                break;
            }
        }
    }
    if (source < 0) {
        for (size_t i = 0; i < list.size(); ++i) {
            if (static_cast<int>(i) != magnifier) {
                source = static_cast<int>(i);
                break;
            }
        }
    }
    if (source < 0) {
        failure = L"Нет монитора, с которого можно брать изображение.";
        return false;
    }

    source_monitor_ = list[static_cast<size_t>(source)];
    magnifier_monitor_ = list[static_cast<size_t>(magnifier)];
    monitors_selected_ = true;

    // В настройки мониторы записываются только один раз, пока там пусто. Дальше это выбор
    // пользователя: временная замена (монитор отключили) его не затирает.
    bool config_changed = false;
    if (config_->Data().source_monitor.empty()) {
        config_->Data().source_monitor = source_monitor_.device_name;
        config_changed = true;
    }
    if (config_->Data().magnifier_monitor.empty()) {
        config_->Data().magnifier_monitor = magnifier_monitor_.device_name;
        config_changed = true;
    }
    if (config_changed) {
        SaveConfigNow();
    }
    return true;
}

bool App::ConfigureForCurrentMonitors() {
    if (!capture_->InitializeForMonitor(source_monitor_)) {
        return false;
    }

    if (magnifier_) {
        magnifier_->Shutdown();
    }
    magnifier_ = std::make_unique<MagnifierWindow>();
    if (!magnifier_->Initialize(nullptr, capture_->Device(), capture_->Context())) {
        return false;
    }
    magnifier_->SetPointerScale(pointer_scale_);
    // Окно показывается здесь же и без активации: фокус остаётся у программы пользователя.
    return magnifier_->AttachToMonitor(magnifier_monitor_);
}

bool App::TryStartMagnifier(bool announce) {
    const ULONGLONG now = GetTickCount64();

    std::wstring failure;
    bool ok = SelectMonitors(failure);
    if (ok && !ConfigureForCurrentMonitors()) {
        ok = false;
        failure = L"Не удалось начать захват экрана или создать окно лупы (подробности в журнале).";
    }
    if (!ok) {
        ++start_failures_;
        const bool slow = start_failures_ > kStartRetryFastCount || ScreenUnavailable(now);
        next_start_attempt_tick_ = now + (slow ? kStartRetrySlowMs : kStartRetryMs);
        ReportStartFailure(failure);
        return false;
    }

    const bool recovered = !start_failure_.empty();
    start_failure_.clear();
    start_failures_ = 0;
    magnifier_active_ = true;
    capture_failures_ = 0;
    capture_retry_tick_ = 0;
    capture_waits_for_screen_ = false;
    capture_unconfirmed_ = false;
    has_presented_ = false;
    if (restore_center_) {
        current_center_x_ = restore_center_->x;
        current_center_y_ = restore_center_->y;
        has_center_ = true;
        restore_center_.reset();
    }

    if (announce) {
        ShowVersionThenTimeOnStartup();
    }
    // Первый кадр рисуем сразу, не дожидаясь таймера: окно уже на экране.
    RenderFrame(now);

    next_window_sweep_tick_ = now + kWindowSweepMs;
    EnforceMagnifierMonitorExclusivity();
    ApplyCursorBlocking();

    if (!quiet_start_) {
        Logger::Info(std::wstring(recovered ? L"Лупа снова работает" : L"Лупа включена") +
            L": рабочий экран " + MonitorDescription(source_monitor_) +
            L", экран лупы " + MonitorDescription(magnifier_monitor_));
    }
    UpdateTray();
    return true;
}

void App::StopMagnifier() {
    magnifier_active_ = false;
    has_presented_ = false;
    if (magnifier_) {
        if (magnifier_->hwnd()) {
            ShowWindow(magnifier_->hwnd(), SW_HIDE);
        }
        magnifier_->ShowLayoutOverlay(L"", 0);
    }
    ReleaseCursorBlocking();
    queued_status_message_.reset();
    queued_status_duration_ = 0;
    ShowStatusMessage(L"", 0);
    UpdateTray();
}

void App::ReportStartFailure(const std::wstring& reason) {
    magnifier_active_ = false;
    if (magnifier_ && magnifier_->hwnd()) {
        ShowWindow(magnifier_->hwnd(), SW_HIDE);
    }
    ReleaseCursorBlocking();
    if (reason != start_failure_) {
        start_failure_ = reason;
        Logger::Error(L"Лупа ждёт. " + reason);
    }
    UpdateTray();
}

void App::NotifyWaiting() {
    if (tray_ && !start_failure_.empty()) {
        tray_->ShowNotification(L"Electronic Magnifier: лупа ждёт",
            start_failure_ + L" Лупа включится сама, как только это станет возможно.");
    }
}

void App::Update() {
    if (!ready_) {
        return;
    }
    const ULONGLONG now = GetTickCount64();

    if (tracking_) {
        tracking_->DispatchAsyncResults();
    }
    PollMousePosition();
    FlushDeferredWork(now);
    RetryTrayIcon(now);
    ProcessDisplayChange(now);
    CheckHooksHealth(now);
    CheckInactivity(now);
    CheckKeyboardLayout();
    CheckEndKeyReleased(now);

    if (!magnifier_enabled_) {
        return;
    }

    if (!magnifier_active_) {
        // Лупа включена, но работать пока не может (нет второго монитора, нет доступа
        // к экрану): пробуем снова, пока не получится.
        if (now >= next_start_attempt_tick_) {
            TryStartMagnifier(false);
        }
        return;
    }

    // Handle queued status badge sequencing
    if (queued_status_message_ && status_overlay_end_tick_ != 0 && now >= status_overlay_end_tick_) {
        ShowStatusMessage(*queued_status_message_, queued_status_duration_);
        queued_status_message_.reset();
        queued_status_duration_ = 0;
    }

    if (now >= next_window_sweep_tick_) {
        next_window_sweep_tick_ = now + kWindowSweepMs;
        EnforceMagnifierMonitorExclusivity();
    }

    RenderFrame(now);
    if (magnifier_active_) {
        ApplyCursorBlocking();
    }
}

void App::RenderFrame(ULONGLONG now) {
    if (!magnifier_active_ || !capture_ || !magnifier_) {
        return;
    }

    std::optional<CaptureFrame> frame;
    if (!capture_->NeedsReinitialize()) {
        frame = capture_->AcquireFrame();
        if (!frame.has_value() && capture_->NeedsReinitialize()) {
            if (capture_unconfirmed_) {
                // Захват только что возобновили, а он оборвался, не дав ни одного кадра. Это
                // неудавшаяся попытка, а не новая потеря: следующая будет после паузы, и попытки
                // считаются. Иначе захват пересоздавался бы на каждом такте, десятки раз
                // в секунду, а картинка стояла бы.
                CaptureAttemptFailed(now);
                return;
            }
            // Захват прервался только что: причину выясняем заново, а не по памяти.
            desktop_check_tick_ = 0;
            capture_retry_tick_ = 0;
            capture_failures_ = 0;
            capture_waits_for_screen_ = false;
        }
    }
    if (!frame.has_value() && capture_->NeedsReinitialize()) {
        if (!RecoverCapture(now)) {
            return;
        }
        frame = capture_->AcquireFrame();
        if (!frame.has_value() && capture_->NeedsReinitialize()) {
            CaptureAttemptFailed(now);
            return;
        }
    }
    if (frame.has_value()) {
        capture_restart_streak_ = 0;
        if (capture_unconfirmed_) {
            capture_unconfirmed_ = false;
            capture_failures_ = 0;
            Logger::Info(L"Захват экрана возобновлён");
        }
    }

    UpdateViewState();

    // Рисуем не только когда изменился рабочий экран, но и когда изменились масштаб, место
    // обзора или плашка. Иначе на неподвижном экране они не появлялись бы вовсе.
    const bool view_changed = !has_presented_ || !SameView(view_state_, presented_view_);
    if (!frame.has_value() && !view_changed && !magnifier_->NeedsRedraw()) {
        return;
    }
    if (!frame.has_value() && !capture_->HasFrame()) {
        return;
    }

    if (!magnifier_->PresentFrame(frame.has_value() ? frame.value() : capture_->LastFrame(), view_state_,
            capture_->Pointer())) {
        return; // показать кадр не удалось: на следующем такте попробуем снова
    }
    presented_view_ = view_state_;
    has_presented_ = true;
    ReportPointerSource();
}

// Записывает в журнал, откуда лупа берёт изображение указателя мыши и каково оно. Это первое,
// что нужно знать, если указатель на лупе выглядит не так, как на рабочем экране.
void App::ReportPointerSource() {
    if (launched_quietly_ || pointer_reports_ >= kPointerReportLimit) {
        return;
    }
    const PointerSource source = magnifier_->CurrentPointerSource();
    if (source == PointerSource::None || source == reported_pointer_source_) {
        return;
    }
    reported_pointer_source_ = source;
    ++pointer_reports_;

    const CapturedPointer& captured = capture_->Pointer();
    std::wstring origin = L"форма прочитана запасным способом, через GDI";
    if (source == PointerSource::Capture) {
        origin = L"форма получена от Windows вместе с кадрами захвата экрана, ";
        switch (captured.shape_type) {
        case kPointerShapeMonochrome: origin += L"одноцветная"; break;
        case kPointerShapeColor: origin += L"цветная с прозрачностью"; break;
        case kPointerShapeMaskedColor: origin += L"цветная с маской"; break;
        default: origin += L"вид " + std::to_wstring(captured.shape_type); break;
        }
    }
    Logger::Info(L"Указатель мыши на лупе: " + origin + L" (" + magnifier_->PointerDescription() +
        L"); на рабочем экране Windows рисует его " +
        (captured.drawn_by_system ? L"отдельно от картинки" : L"на самой картинке либо это пока неизвестно"));
}

void App::CaptureAttemptFailed(ULONGLONG now) {
    capture_unconfirmed_ = false;
    if (ScreenUnavailable(now)) {
        // Экран закрыт (блокировка, запрос UAC, сон). Это не сбой: окно лупы не трогаем и ждём.
        capture_waits_for_screen_ = true;
        capture_failures_ = 0;
        capture_retry_tick_ = now + kCaptureRetryUnavailableMs;
        return;
    }

    capture_retry_tick_ = now + kCaptureRetryMs;
    if (++capture_failures_ < kCaptureRetryLimit) {
        return;
    }

    // Простое возобновление не помогает (отключили монитор, перезапустился видеодрайвер):
    // убираем окно и собираем всё заново, начиная с выбора мониторов. Если и это раз за разом
    // не даёт ни одного кадра, паузы растут: незачем дёргать экран и засорять журнал.
    capture_failures_ = 0;
    const ULONGLONG delay = std::min<ULONGLONG>(kQuickRetryMs << std::min(capture_restart_streak_, 7),
        kCaptureRestartMaxDelayMs);
    ++capture_restart_streak_;
    StopMagnifier();
    ReportStartFailure(L"Захват экрана прервался и пока не возобновляется.");
    next_start_attempt_tick_ = now + delay;
}

bool App::RecoverCapture(ULONGLONG now) {
    // Экран блокировки, запрос UAC, сон: в это время захват запрещён самой Windows. Окно лупы
    // не трогаем и просто ждём — как только экран вернётся, картинка оживёт без мигания.
    const bool unavailable = ScreenUnavailable(now);
    if (unavailable != capture_waits_for_screen_) {
        capture_waits_for_screen_ = unavailable;
        capture_failures_ = 0;
        // Пока экран закрыт, пробуем изредка — только на случай, если признак «экран закрыт»
        // ошибается. Экран открылся — пробуем сразу.
        capture_retry_tick_ = unavailable ? now + kCaptureRetryUnavailableMs : 0;
    }
    if (now < capture_retry_tick_) {
        return false;
    }

    if (capture_->Reinitialize()) {
        // Удалось ли возобновить захват на самом деле, покажет первый кадр. До него захват
        // считается неподтверждённым, а счёт неудач не сбрасывается (см. RenderFrame).
        capture_unconfirmed_ = true;
        capture_retry_tick_ = 0;
        capture_waits_for_screen_ = false;
        has_presented_ = false;
        return true;
    }

    if (unavailable) {
        capture_retry_tick_ = now + kCaptureRetryUnavailableMs;
        return false;
    }

    CaptureAttemptFailed(now);
    return false;
}

void App::UpdateViewState() {
    if (!monitors_selected_) {
        return;
    }

    auto desc = capture_->FrameDesc();
    if (desc.Width == 0 || desc.Height == 0) {
        return;
    }

    auto now = GetTickCount64();

    view_state_.cursor_visible = false;
    view_state_.invert_colors = invert_colors_;
    view_state_.cursor_x = 0.0f;
    view_state_.cursor_y = 0.0f;

    auto screen_to_source = [&](const POINT& pt) -> std::optional<FloatPoint> {
        return ScreenToSource(pt);
    };

    auto rect_center_to_source = [&](const RECT& rect) -> std::optional<FloatPoint> {
        POINT center{};
        center.x = rect.left + (rect.right - rect.left) / 2;
        center.y = rect.top + (rect.bottom - rect.top) / 2;
        return screen_to_source(center);
    };

    if (!end_key_down_ && now >= end_ignore_inputs_until_) {
        has_putty_anchor_ = false;
    }

    bool inputs_suppressed = (now < end_ignore_inputs_until_) || end_alignment_active_;

    // Перехватчик мыши сообщает, куда указатель «хотел» попасть, — ещё до того, как Windows
    // остановила его у края экрана или у границы, за которую он не пускается. Поэтому у края
    // такая точка оказывается за пределами экрана, и указатель на лупе пропадал. Настоящее
    // положение спрашиваем у системы — и заодно замечаем движение, о котором перехватчик
    // не сообщил (см. PollMousePosition). Больше всего такого движения приходится именно на
    // этот момент: перед ним программа ждала очередной кадр экрана.
    PollMousePosition();

    auto mouse_source = screen_to_source(mouse_position_);
    if (mouse_source) {
        view_state_.cursor_visible = true;
        view_state_.cursor_x = mouse_source->x;
        view_state_.cursor_y = mouse_source->y;
    }

    // Пока смотреть не на что (первый кадр после включения), вид встаёт туда, где указатель,
    // а если указатель на другом экране — в центр рабочего экрана.
    FloatPoint target{ desc.Width / 2.0f, desc.Height / 2.0f };
    if (!has_center_ && mouse_source) {
        target = *mouse_source;
    }
    bool have_target = false;
    bool target_is_caret = false;

    auto use_caret = [&]() {
        if (inputs_suppressed) {
            return false;
        }
        target_is_caret = false;
        if (Elapsed(now, last_caret_tick_) > kCaretFollowTimeoutMs) {
            return false;
        }
        auto caret_source = screen_to_source(caret_position_);
        if (!caret_source) {
            return false;
        }
        target = *caret_source;
        // Shift right to include caret width
        target.x += 4.0f;
        have_target = true;
        target_is_caret = true;
        last_caret_target_tick_ = now;
        return true;
    };

    auto use_mouse = [&]() {
        if (inputs_suppressed) {
            return false;
        }
        if (Elapsed(now, last_mouse_tick_) > kMouseFollowTimeoutMs) {
            return false;
        }
        if (tracking_mode_ == TrackingMode::Auto && last_mouse_tick_ <= last_caret_target_tick_) {
            return false;
        }
        if (!mouse_source) {
            return false;
        }
        target = *mouse_source;
        have_target = true;
        if (tracking_mode_ == TrackingMode::Auto) {
            last_caret_target_tick_ = 0;
        }
        return true;
    };

    auto use_focus = [&]() {
        if (inputs_suppressed) {
            return false;
        }
        if (Elapsed(now, last_focus_tick_) > kFocusFollowTimeoutMs) {
            return false;
        }
        if (tracking_mode_ == TrackingMode::Auto) {
            // В режиме Auto вид идёт за фокусом, только если фокус сменили с клавиатуры (Tab,
            // стрелки, Alt+Tab) или сама программа. Пока пользователь работает мышью, фокус
            // меняется от одного её движения: каждая строка меню или выпадающего списка под
            // указателем «получает фокус». Раньше стоило указателю на мгновение остановиться,
            // как вид уезжал к середине меню, а при следующем движении мыши возвращался —
            // картинка дёргалась. Незачем вести вид и к середине большого окна, если фокус
            // сменился внутри него, а вид и так уже в этом окне.
            if (focus_by_mouse_ || focus_in_view_ || focus_under_pointer_) {
                return false;
            }
            // После смены фокуса пользователь двинул мышь или в окне нашлась каретка: вид отдан
            // им. Раньше, стоило мыши или каретке на мгновение затихнуть, вид уезжал от них
            // к середине окна.
            if (mouse_since_focus_) {
                return false;
            }
            if (caret_since_focus_ && screen_to_source(caret_position_)) {
                return false;
            }
        }
        auto focus_source = rect_center_to_source(focus_rect_);
        if (focus_source) {
            target = *focus_source;
            have_target = true;
            return true;
        }
        return false;
    };

    switch (tracking_mode_) {
    case TrackingMode::Auto:
        if (!use_caret()) {
            if (!use_mouse()) {
                use_focus();
            }
        }
        break;
    case TrackingMode::Caret:
        use_caret();
        break;
    case TrackingMode::Mouse:
        use_mouse();
        break;
    case TrackingMode::Focus:
        use_focus();
        break;
    case TrackingMode::Manual:
        have_target = false;
        break;
    }

    float frame_width = static_cast<float>(desc.Width);
    float frame_height = static_cast<float>(desc.Height);
    float view_width = frame_width / zoom_;
    float view_height = frame_height / zoom_;
    view_width = std::min(view_width, frame_width);
    view_height = std::min(view_height, frame_height);
    float half_w = view_width / 2.0f;
    float half_h = view_height / 2.0f;

    if (end_key_down_ || end_alignment_active_) {
        if (auto rect = ForegroundWindowRectIf(kAppPutty)) {
            POINT bottom_left{};
            bottom_left.x = rect->left;
            bottom_left.y = std::max(rect->top, rect->bottom - 1);
            if (auto bottom_left_source = screen_to_source(bottom_left)) {
                putty_anchor_source_ = *bottom_left_source;
                has_putty_anchor_ = true;
            }
        }
    }

    if (end_key_down_) {
        if (!end_alignment_active_ && Elapsed(now, end_press_tick_) >= kEndHoldThresholdMs && has_putty_anchor_) {
            end_alignment_active_ = true;
        }
    } else if (end_alignment_active_) {
        end_alignment_active_ = false;
    }

    bool putty_alignment_applied = false;
    if (end_alignment_active_ && has_putty_anchor_) {
        float desired_left = std::clamp(putty_anchor_source_.x, 0.0f, frame_width - view_width);
        float desired_bottom = std::clamp(putty_anchor_source_.y, view_height, frame_height);
        current_center_x_ = desired_left + half_w;
        current_center_y_ = desired_bottom - half_h;
        has_center_ = true;
        putty_alignment_applied = true;
        messenger_zone_active_ = false;
    }

    if (!putty_alignment_applied) {
        if (!has_center_) {
            SnapCenterTo(target.x, target.y, now);
        } else if (have_target) {
            if (target_is_caret) {
                SnapCenterTo(target.x, target.y, now, true);
            } else {
                float dx = target.x - current_center_x_;
                float dy = target.y - current_center_y_;
                // Пока цель в спокойной зоне вокруг центра, вид стоит. Вышла за край — вид идёт
                // за ней шаг в шаг (см. FollowStep), а не рывками, как раньше.
                const float step_x = FollowStep(dx, dead_zone_pixels_, kFollowRigidPixels, smoothing_factor_);
                const float step_y = FollowStep(dy, dead_zone_pixels_, kFollowRigidPixels, smoothing_factor_);
                if (step_x != 0.0f || step_y != 0.0f) {
                    float distance = std::sqrt(dx * dx + dy * dy);
                    if (distance >= kPreviousCenterRecordThreshold) {
                        if (!has_previous_center_ || Elapsed(now, previous_center_saved_tick_) >= kPreviousCenterRecordCooldownMs) {
                            previous_center_x_ = current_center_x_;
                            previous_center_y_ = current_center_y_;
                            has_previous_center_ = true;
                            previous_center_saved_tick_ = now;
                        }
                    }
                    float new_center_x = current_center_x_ + step_x;
                    float new_center_y = current_center_y_ + step_y;
                    ApplyClickMovementLimit(new_center_x, new_center_y, now);
                    current_center_x_ = new_center_x;
                    current_center_y_ = new_center_y;
                }
            }
        }
    }

    if (messenger_zone_active_) {
        float min_allowed_x = std::max(messenger_zone_source_.left, half_w);
        float max_allowed_x = std::min(messenger_zone_source_.right, frame_width - half_w);
        float min_allowed_y = std::max(messenger_zone_source_.top, half_h);
        float max_allowed_y = std::min(messenger_zone_source_.bottom, frame_height - half_h);
        if (min_allowed_x <= max_allowed_x && min_allowed_y <= max_allowed_y) {
            current_center_x_ = std::clamp(current_center_x_, min_allowed_x, max_allowed_x);
            current_center_y_ = std::clamp(current_center_y_, min_allowed_y, max_allowed_y);
        } else {
            messenger_zone_active_ = false;
        }
    }

    current_center_x_ = std::clamp(current_center_x_, half_w, frame_width - half_w);
    current_center_y_ = std::clamp(current_center_y_, half_h, frame_height - half_h);

    const ViewRegion region = RegionAround(current_center_x_, current_center_y_, zoom_,
        static_cast<long>(desc.Width), static_cast<long>(desc.Height));
    view_state_.source_region.left = region.left;
    view_state_.source_region.top = region.top;
    view_state_.source_region.right = region.right;
    view_state_.source_region.bottom = region.bottom;
    view_state_.zoom = zoom_;
}

// Указатель мыши сдвинулся. Сюда приходят и сообщения перехватчика мыши, и движение,
// замеченное по положению указателя (PollMousePosition).
void App::NoteMouseMoved(const POINT& pt) {
    const bool moved = pt.x != mouse_position_.x || pt.y != mouse_position_.y;
    mouse_position_ = pt;
    last_mouse_tick_ = GetTickCount64();
    mouse_since_focus_ = true;
    if (moved) {
        click_lock_active_ = false;
    }
    if (messenger_zone_active_) {
        int dx = std::abs(pt.x - messenger_anchor_.x);
        int dy = std::abs(pt.y - messenger_anchor_.y);
        if (dx > 10 || dy > 10) {
            messenger_zone_active_ = false;
        }
    }
    MarkUserActivity();
}

// Замечает движение мыши по положению указателя, а не только по сообщениям перехватчика.
//
// Пока активно окно программы, запущенной от имени администратора (Диспетчер задач — всегда
// такое), Windows не сообщает о мыши и клавишах перехватчикам программ без этих прав. Раньше
// вид в это время стоял на месте, пока такое окно не закроют или не сменят. Положение же
// указателя узнать можно всегда.
void App::PollMousePosition() {
    POINT actual{};
    if (!GetCursorPos(&actual)) {
        return; // экран блокировки, запрос UAC
    }
    if (actual.x == mouse_position_.x && actual.y == mouse_position_.y) {
        return;
    }
    NoteMouseMoved(actual);
    if (tracking_) {
        tracking_->NoteMouseActivity();
    }
}

void App::ApplyCursorBlocking() {
    bool wanted = cursor_block_enabled_ && magnifier_active_ && monitors_selected_;
    if (wanted && bypass_active_) {
        if (GetTickCount64() >= cursor_bypass_until_) {
            bypass_active_ = false;
        } else {
            wanted = false;
        }
    }
    if (!wanted) {
        ReleaseCursorBlocking();
        return;
    }

    // Повторяется на каждом такте: Windows сама снимает ограничение при смене активного окна.
    RECT bounds = source_monitor_.bounds;
    ClipCursor(&bounds);
    cursor_clip_applied_ = true;
}

void App::ReleaseCursorBlocking() {
    // Снимаем только своё ограничение. Чужое (игра, удалённый рабочий стол) не трогаем.
    if (cursor_clip_applied_) {
        ClipCursor(nullptr);
        cursor_clip_applied_ = false;
    }
}

void App::HandleTrayMessage(WPARAM wparam, LPARAM lparam) {
    // Значок зарегистрирован в «версии 4» (NOTIFYICON_VERSION_4): событие лежит в младшем
    // слове lparam, номер значка — в старшем, координаты значка — в wparam.
    if (HIWORD(lparam) != TrayIcon::kIconId) {
        return;
    }
    switch (LOWORD(lparam)) {
    case WM_CONTEXTMENU:   // правая кнопка мыши или клавиша контекстного меню
    case NIN_SELECT:       // щелчок левой кнопкой
    case NIN_KEYSELECT: {  // Enter или пробел на значке
        // Щелчок по значку при открытом меню сначала закрывает меню, а потом приходит сюда:
        // без этой проверки меню тут же открывалось бы снова.
        if (tray_menu_open_ || Elapsed(GetTickCount64(), tray_menu_closed_tick_) < kTrayMenuReopenGuardMs) {
            break;
        }
        POINT pt{ GET_X_LPARAM(wparam), GET_Y_LPARAM(wparam) };
        if ((pt.x == 0 && pt.y == 0) || !MonitorFromPoint(pt, MONITOR_DEFAULTTONULL)) {
            GetCursorPos(&pt);
        }
        MarkUserActivity();
        ShowTrayMenuAt(pt);
        break;
    }
    default:
        break;
    }
}

void App::ShowTrayMenuAt(const POINT& screen_point) {
    if (!tray_menu_) {
        return;
    }
    CheckMenuItem(tray_menu_, kCmdToggleMagnifier,
        MF_BYCOMMAND | (magnifier_enabled_ ? MF_CHECKED : MF_UNCHECKED));

    // Без SetForegroundWindow меню не закрывается щелчком мимо него.
    SetForegroundWindow(message_window_);
    tray_menu_open_ = true;
    TrackPopupMenuEx(tray_menu_, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, screen_point.x, screen_point.y, message_window_, nullptr);
    tray_menu_open_ = false;
    tray_menu_closed_tick_ = GetTickCount64();
    PostMessageW(message_window_, WM_NULL, 0, 0);
}

void App::CycleTrackingMode() {
    TrackingMode next = TrackingMode::Auto;
    switch (tracking_mode_) {
    case TrackingMode::Auto: next = TrackingMode::Caret; break;
    case TrackingMode::Caret: next = TrackingMode::Mouse; break;
    case TrackingMode::Mouse: next = TrackingMode::Focus; break;
    case TrackingMode::Focus: next = TrackingMode::Manual; break;
    case TrackingMode::Manual: next = TrackingMode::Auto; break;
    }
    SetTrackingMode(next);
}

void App::SetTrackingMode(TrackingMode mode) {
    tracking_mode_ = mode;
    tracking_->SetMode(mode);
    config_->Data().mode = mode;
    SaveConfigNow();
    ShowStatusMessage(TrackingModeLabel(mode), kStatusBadgeDurationMs);
    UpdateTray();
}

void App::ChangeZoom(float delta) {
    float new_zoom = std::clamp(zoom_ + delta, kMinZoom, kMaxZoom);
    if (std::abs(new_zoom - zoom_) < 0.001f) {
        return;
    }
    zoom_ = new_zoom;
    config_->Data().zoom = zoom_;
    // Место обзора не сбрасываем: масштаб меняется вокруг того, на что пользователь смотрит.
    //
    // Функция вызывается и из перехватчика колеса мыши, а там нельзя делать ничего долгого.
    // Поэтому запись на диск, плашка с процентами и подсказка значка выполняются из Update().
    config_dirty_ = true;
    config_dirty_tick_ = GetTickCount64();
    zoom_feedback_pending_ = true;
}

void App::UpdateTray() {
    if (!tray_) {
        return;
    }
    std::wstring status = L"Magnifier " EM_VERSION L": ";
    if (magnifier_enabled_ && !magnifier_active_) {
        // Подсказка значка вмещает около 120 знаков: причина ожидания важнее масштаба и режима.
        status += L"WAIT";
        if (!start_failure_.empty()) {
            status += L" | ";
            status += start_failure_;
        }
        tray_->SetTooltip(status);
        return;
    }

    status += magnifier_active_ ? L"ON" : L"OFF";
    status += L" | Zoom ";
    wchar_t zoom_buffer[16]{};
    std::swprintf(zoom_buffer, std::size(zoom_buffer), L"%.2f", static_cast<double>(zoom_));
    status += zoom_buffer;
    status += L" | Mode ";
    status += TrackingModeLabel(tracking_mode_);
    if (invert_colors_) {
        status += L" | INV";
    }
    tray_->SetTooltip(status);
}

void App::CheckKeyboardLayout() {
    HWND foreground = GetForegroundWindow();
    DWORD thread_id = 0;
    if (foreground) {
        thread_id = GetWindowThreadProcessId(foreground, nullptr);
    }
    HKL layout = GetKeyboardLayout(thread_id);
    if (!layout) {
        return;
    }
    if (layout == last_keyboard_layout_) {
        return;
    }
    last_keyboard_layout_ = layout;

    std::wstring code = LayoutCodeFromHKL(layout);
    if (code.empty()) {
        return;
    }

    if (magnifier_ && magnifier_active_) {
        magnifier_->ShowLayoutOverlay(code, 2000);
    }
}

std::wstring App::LayoutCodeFromHKL(HKL layout) const {
    if (!layout) {
        return L"";
    }

    LANGID lang = LOWORD(reinterpret_cast<UINT_PTR>(layout));
    wchar_t locale_name[LOCALE_NAME_MAX_LENGTH]{};
    if (LCIDToLocaleName(MAKELCID(lang, SORT_DEFAULT), locale_name, LOCALE_NAME_MAX_LENGTH, 0) == 0) {
        wchar_t layout_name[KL_NAMELENGTH]{};
        if (GetKeyboardLayoutNameW(layout_name)) {
            return std::wstring(layout_name, layout_name + 2);
        }
        return L"";
    }

    wchar_t iso639[16]{};
    if (GetLocaleInfoEx(locale_name, LOCALE_SISO639LANGNAME, iso639, ARRAYSIZE(iso639)) > 0) {
        std::wstring result = iso639;
        for (auto& ch : result) {
            ch = static_cast<wchar_t>(std::towupper(ch));
        }
        if (result.size() > 4) {
            result.resize(4);
        }
        return result;
    }

    std::wstring fallback = locale_name;
    for (auto& ch : fallback) {
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    if (fallback.size() > 4) {
        fallback.resize(4);
    }
    return fallback;
}

bool App::RegisterMessageWindow() {
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.lpfnWndProc = &App::MessageWndProc;
    cls.hInstance = instance_;
    cls.lpszClassName = kAppWindowClass;
    RegisterClassExW(&cls);

    // Обычное скрытое окно, а не окно «только для сообщений» (HWND_MESSAGE), как было раньше:
    // оповещения Windows о смене мониторов, сне и перезапуске Проводника получают только
    // обычные окна верхнего уровня. На экране и в панели задач оно не появляется.
    message_window_ = CreateWindowExW(
        WS_EX_TOOLWINDOW, kAppWindowClass, L"Electronic Magnifier", WS_POPUP, 0, 0, 0, 0,
        nullptr, nullptr, instance_, this);
    if (!message_window_) {
        return false;
    }

    taskbar_created_message_ = RegisterWindowMessageW(L"TaskbarCreated");
    // Если лупа запущена от имени администратора, Windows не пропускает к её окну сообщения
    // программ без таких прав, в том числе Проводника. Два сообщения разрешаем явно: о том,
    // что Проводник перезапустился (иначе значок лупы не вернулся бы), и о щелчках по значку.
    if (taskbar_created_message_ != 0) {
        ChangeWindowMessageFilterEx(message_window_, taskbar_created_message_, MSGFLT_ALLOW, nullptr);
    }
    ChangeWindowMessageFilterEx(message_window_, TrayIcon::kCallbackMessage, MSGFLT_ALLOW, nullptr);
    session_notifications_ = WTSRegisterSessionNotification(message_window_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    return true;
}

LRESULT CALLBACK App::MessageWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) {
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    if (self->taskbar_created_message_ != 0 && msg == self->taskbar_created_message_) {
        // Проводник запустился или перезапустился: прежний значок пропал вместе с ним.
        if (self->tray_) {
            self->tray_->Recreate();
        }
        return 0;
    }

    switch (msg) {
    case WM_HOTKEY:
        self->OnHotkey(static_cast<int>(wparam));
        return 0;
    case WM_TIMER:
        if (wparam == kTimerId) {
            self->Update();
        }
        return 0;
    case TrackingManager::kAsyncResultMessage:
        if (self->tracking_) {
            self->tracking_->DispatchAsyncResults();
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case kCmdToggleMagnifier:
            self->ToggleMagnifier();
            break;
        case kCmdSettings:
            self->OnSettingsRequested();
            break;
        case kCmdClose:
            self->RequestExit();
            break;
        default:
            break;
        }
        return 0;
    case TrayIcon::kCallbackMessage:
        self->HandleTrayMessage(wparam, lparam);
        return 0;
    case WM_POWERBROADCAST:
        if (wparam == PBT_APMSUSPEND) {
            self->OnSystemSuspend();
        } else if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
            self->OnSystemResume();
        }
        return TRUE;
    case WM_WTSSESSION_CHANGE:
        self->OnSessionChange(wparam);
        return 0;
    case WM_DISPLAYCHANGE:
        self->OnDisplayConfigurationChanged();
        return 0;
    case WM_DEVICECHANGE:
        if (wparam == DBT_DEVNODES_CHANGED) {
            self->OnDisplayConfigurationChanged();
        }
        return TRUE;
    case WM_SETTINGCHANGE:
        if (wparam == SPI_SETWORKAREA) {
            // Панель задач переехала или изменила размер: рабочая область мониторов другая.
            self->OnDisplayConfigurationChanged();
        }
        return 0;
    case WM_ENDSESSION:
        if (wparam) {
            self->FlushConfig();
            self->ReleaseCursorBlocking();
        }
        return 0;
    case WM_CLOSE:
        // Так просит закрыться новая копия программы (и так закрывает нас Windows).
        self->RequestExit();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void App::OnHotkey(int id) {
    if (!hotkeys_) {
        return;
    }
    hotkeys_->HandleHotkey(static_cast<WPARAM>(id));
}

void App::OnSettingsRequested() {
    MarkUserActivity();
    if (settings_open_ || !settings_) {
        return;
    }
    settings_open_ = true;
    settings_->Show(instance_, nullptr);
    settings_open_ = false;
    MarkUserActivity();
}

void App::ToggleMagnifier() {
    MarkUserActivity();
    if (magnifier_enabled_) {
        magnifier_enabled_ = false;
        StopMagnifier();
        ClearCenterHistory();
        start_failure_.clear();
        start_failures_ = 0;
        Logger::Info(L"Лупа выключена пользователем");
        UpdateTray();
        return;
    }

    magnifier_enabled_ = true;
    start_failure_.clear();
    start_failures_ = 0;
    if (!TryStartMagnifier(true)) {
        // Пользователь включил лупу и ничего не увидел: объясняем почему.
        NotifyWaiting();
    }
    UpdateTray();
}

void App::ToggleInvertColors() {
    MarkUserActivity();
    invert_colors_ = !invert_colors_;
    config_->Data().invert_colors = invert_colors_;
    SaveConfigNow();
    ShowStatusMessage(invert_colors_ ? L"Invert On" : L"Invert Off", kStatusBadgeDurationMs);
    UpdateTray();
}

void App::ShowCurrentTimeBadge() {
    SYSTEMTIME current_time{};
    GetLocalTime(&current_time);

    wchar_t buffer[8]{};
    if (std::swprintf(buffer, std::size(buffer), L"%02u:%02u",
            static_cast<unsigned>(current_time.wHour), static_cast<unsigned>(current_time.wMinute)) < 0) {
        return;
    }

    ShowStatusMessage(buffer, kStatusBadgeDurationMs);
}

void App::EnsureMagnifierTopmost() {
    if (!magnifier_ || !magnifier_->hwnd()) {
        return;
    }

    SetWindowPos(magnifier_->hwnd(), HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER);
}

void App::EnforceMagnifierMonitorExclusivity() {
    if (!magnifier_active_ || !monitors_selected_ || !magnifier_ || !magnifier_->hwnd()) {
        return;
    }
    if (!magnifier_monitor_.handle || !source_monitor_.handle) {
        return;
    }

    EnsureMagnifierTopmost();

    RECT desired = magnifier_monitor_.bounds;
    RECT current_rect{};
    if (GetWindowRect(magnifier_->hwnd(), &current_rect)) {
        if (!SameRect(current_rect, desired)) {
            SetWindowPos(
                magnifier_->hwnd(),
                HWND_TOPMOST,
                desired.left,
                desired.top,
                desired.right - desired.left,
                desired.bottom - desired.top,
                SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER | SWP_NOSENDCHANGING);
        }
    }

    struct ExclusivityContext {
        HMONITOR magnifier_monitor;
        RECT source_bounds;
        RECT source_work;
        HWND magnifier_hwnd;
        HWND shell_hwnd;
        DWORD process_id;
    } context{
        magnifier_monitor_.handle,
        source_monitor_.bounds,
        source_monitor_.work_area,
        magnifier_->hwnd(),
        GetShellWindow(),
        GetCurrentProcessId()
    };

    EnumWindows([](HWND hwnd, LPARAM param) -> BOOL {
        const auto* ctx = reinterpret_cast<const ExclusivityContext*>(param);
        if (!IsWindow(hwnd)) {
            return TRUE;
        }
        // Окно лупы и рабочий стол Проводника (он растянут на все мониторы сразу) не двигаем.
        if (hwnd == ctx->magnifier_hwnd || hwnd == ctx->shell_hwnd) {
            return TRUE;
        }
        if (GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return TRUE;
        }

        LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if (style & WS_CHILD) {
            return TRUE;
        }

        LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (ex_style & WS_EX_TOOLWINDOW) {
            return TRUE;
        }

        // Свёрнутое окно переносить бессмысленно: оно переедет, когда его развернут.
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
            return TRUE;
        }

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == ctx->process_id) {
            return TRUE;
        }

        HMONITOR window_monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
        if (window_monitor != ctx->magnifier_monitor) {
            return TRUE;
        }

        RECT window_rect{};
        if (!GetWindowRect(hwnd, &window_rect)) {
            return TRUE;
        }

        RECT target_area = ctx->source_work;
        if (IsRectEmpty(&target_area)) {
            target_area = ctx->source_bounds;
        }

        int width = window_rect.right - window_rect.left;
        int height = window_rect.bottom - window_rect.top;
        int area_width = target_area.right - target_area.left;
        int area_height = target_area.bottom - target_area.top;

        int new_left = target_area.left;
        int new_top = target_area.top;

        if (area_width > 0 && width < area_width) {
            new_left = std::clamp(static_cast<int>(window_rect.left), static_cast<int>(target_area.left),
                static_cast<int>(target_area.right) - width);
        }
        if (area_height > 0 && height < area_height) {
            new_top = std::clamp(static_cast<int>(window_rect.top), static_cast<int>(target_area.top),
                static_cast<int>(target_area.bottom) - height);
        }

        // SWP_ASYNCWINDOWPOS: если чужая программа зависла, лупа не зависает вместе с ней.
        SetWindowPos(hwnd, nullptr, new_left, new_top, 0, 0,
            SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&context));
}

void App::RequestExit() {
    // Лупа больше не «включена»: иначе до выхода из цикла сообщений она попыталась бы
    // запуститься снова.
    magnifier_enabled_ = false;
    StopMagnifier();
    PostQuitMessage(0);
}

void App::ForceRestart() {
    MarkUserActivity();
    RestartApplication(false);
}

void App::RestartApplication(bool automatic) {
    if (restart_pending_) {
        return;
    }
    FlushConfig();

    wchar_t module_path[MAX_PATH]{};
    DWORD length = GetModuleFileNameW(nullptr, module_path, ARRAYSIZE(module_path));
    if (length == 0 || length >= ARRAYSIZE(module_path)) {
        MarkUserActivity();
        return;
    }

    std::wstring command = L"\"";
    command += module_path;
    command += L"\"";
    if (automatic) {
        // Плановый перезапуск должен пройти незаметно: без плашки с часами и с того же места.
        command += L" ";
        command += kRestartSwitch;
        if (has_center_) {
            command += L" ";
            command += kCenterSwitch;
            command += std::to_wstring(std::lround(current_center_x_));
            command += L",";
            command += std::to_wstring(std::lround(current_center_y_));
        }
    }
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');

    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    // Без этого флага Windows на несколько секунд показывает указатель «идёт запуск программы».
    startup_info.dwFlags = STARTF_FORCEOFFFEEDBACK;
    PROCESS_INFORMATION process_info{};

    if (!CreateProcessW(module_path, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup_info, &process_info)) {
        Logger::Failure(L"Не удалось перезапустить лупу", static_cast<long>(GetLastError()));
        MarkUserActivity();
        return;
    }
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);

    // Сами не закрываемся: новая копия сначала покажет свою картинку и только потом попросит
    // нас закрыться (WM_CLOSE). Поэтому экран лупы при перезапуске не мигает. Если новая копия
    // так и не объявится, продолжаем работать как ни в чём не бывало.
    restart_pending_ = true;
    restart_deadline_tick_ = GetTickCount64() + kRestartHandoverMs;
}

void App::MarkUserActivity() {
    last_user_activity_tick_ = GetTickCount64();
}

void App::CheckInactivity(ULONGLONG now) {
    if (restart_pending_) {
        if (now >= restart_deadline_tick_) {
            restart_pending_ = false;
            last_user_activity_tick_ = now;
            Logger::Error(L"Перезапуск не состоялся: новая копия лупы не дала о себе знать. Прежняя продолжает работать");
        }
        return;
    }
    if (last_user_activity_tick_ == 0) {
        last_user_activity_tick_ = now;
        return;
    }

    // Плановый перезапуск имеет смысл, только когда лупа действительно работает. Выключенную
    // он включал бы обратно, а на экране блокировки новая копия не смогла бы начать захват.
    const bool operational = magnifier_enabled_ && magnifier_active_ && capture_ && !capture_->NeedsReinitialize() &&
        !tray_menu_open_ && !settings_open_ && !ScreenUnavailable(now);
    if (!operational) {
        last_user_activity_tick_ = now;
        return;
    }

    if (Elapsed(now, last_user_activity_tick_) < kInactivityRestartMs) {
        return;
    }
    // О клавишах и щелчках в окне программы, запущенной от имени администратора, лупа не знает
    // (см. PollMousePosition), но когда пользователь последний раз что-то нажимал или двигал,
    // Windows сообщает всегда. Перезапускаться, пока он работает в таком окне, незачем.
    LASTINPUTINFO last_input{};
    last_input.cbSize = sizeof(last_input);
    if (GetLastInputInfo(&last_input)) {
        const DWORD idle_ms = GetTickCount() - last_input.dwTime;
        if (idle_ms < kInactivityRestartMs) {
            last_user_activity_tick_ = now - idle_ms;
            return;
        }
    }
    RestartApplication(true);
}

void App::CheckHooksHealth(ULONGLONG now) {
    if (now < next_hook_check_tick_ || !input_ || !tracking_) {
        return;
    }
    next_hook_check_tick_ = now + kHookCheckMs;
    if (ScreenUnavailable(now)) {
        return;
    }

    // Windows молча снимает перехват клавиатуры и мыши, если программа однажды слишком долго
    // на него не отвечала. Признак: ввод в системе идёт, а до перехватчиков он не доходит.
    LASTINPUTINFO last_input{};
    last_input.cbSize = sizeof(last_input);
    if (!GetLastInputInfo(&last_input)) {
        return;
    }
    const DWORD keyboard_tick = input_->LastHookTick();
    const DWORD mouse_tick = tracking_->LastMouseHookTick();
    const DWORD hook_tick = static_cast<LONG>(keyboard_tick - mouse_tick) >= 0 ? keyboard_tick : mouse_tick;
    const LONG lag = static_cast<LONG>(last_input.dwTime - hook_tick);
    if (lag <= kHookLagMs || Elapsed(now, last_hook_reinstall_tick_) < kHookReinstallMinMs) {
        return;
    }
    // Пока активно окно программы, запущенной от имени администратора, перехватчики молчат
    // по правилам Windows, а не потому, что сняты: ставить их заново незачем.
    if (ForegroundAboveUs()) {
        return;
    }

    last_hook_reinstall_tick_ = now;
    input_->Reinstall();
    tracking_->ReinstallMouseHook();
    Logger::Info(L"Перехват клавиатуры и мыши не получал событий при активном вводе и установлен заново "
        L"(так бывает и в норме: после работы в окне, запущенном от имени администратора)");
}

// Отпускание клавиши End могло до программы не дойти: Windows сняла перехват клавиатуры,
// появился экран блокировки или запрос UAC. Тогда лупа считала бы клавишу зажатой и держала вид
// прижатым к углу окна PuTTY, не слушаясь ни мыши, ни каретки, пока End не нажмут снова.
// Поэтому состояние клавиши сверяется с самой Windows. Несколько проверок подряд нужны, чтобы
// не спутать отпущенную клавишу с мгновением сразу после нажатия, когда Windows ещё не успела
// отметить её нажатой.
void App::CheckEndKeyReleased(ULONGLONG now) {
    if (!end_key_down_ || KeyDown(VK_END)) {
        end_release_checks_ = 0;
        return;
    }
    if (++end_release_checks_ < kEndReleaseChecks) {
        return;
    }
    end_release_checks_ = 0;
    end_key_down_ = false;
    end_alignment_active_ = false;
    end_ignore_inputs_until_ = now + kEndIgnoreCursorMs;
}

// Значок в области уведомлений не создался при запуске (Проводник был занят или ещё не
// загрузился). Пробуем снова, всё реже: каждая попытка — это обращение к Проводнику.
void App::RetryTrayIcon(ULONGLONG now) {
    if (!tray_ || tray_->Created() || now < next_tray_attempt_tick_) {
        return;
    }
    tray_retry_delay_ms_ = tray_retry_delay_ms_ == 0
        ? kTrayRetryFirstMs
        : std::min<ULONGLONG>(tray_retry_delay_ms_ * 2, kTrayRetryMaxMs);
    next_tray_attempt_tick_ = now + tray_retry_delay_ms_;
    if (!FindWindowW(L"Shell_TrayWnd", nullptr)) {
        return; // панели задач сейчас нет вовсе
    }
    if (tray_->Create(message_window_)) {
        tray_retry_delay_ms_ = 0;
        Logger::Info(L"Значок в области уведомлений создан");
        UpdateTray();
    }
}

void App::FlushDeferredWork(ULONGLONG now) {
    if (zoom_feedback_pending_) {
        zoom_feedback_pending_ = false;
        if (magnifier_ && magnifier_active_) {
            wchar_t text[16]{};
            std::swprintf(text, std::size(text), L"%d%%", static_cast<int>(std::lround(zoom_ * 100.0f)));
            magnifier_->ShowLayoutOverlay(text, 1000);
        }
        UpdateTray();
    }
    if (config_dirty_ && Elapsed(now, config_dirty_tick_) >= kConfigSaveDelayMs) {
        FlushConfig();
    }
}

void App::SaveConfigNow() {
    config_dirty_ = true;
    FlushConfig();
}

void App::FlushConfig() {
    if (!config_dirty_ || !config_) {
        return;
    }
    config_dirty_ = false;
    bool saved = false;
    try {
        saved = config_->Save();
    } catch (const std::exception&) {
        saved = false;
    }
    if (!saved) {
        Logger::Error(L"Не удалось сохранить настройки в config.json");
    }
}

void App::ProcessDisplayChange(ULONGLONG now) {
    if (display_change_tick_ == 0 || Elapsed(now, display_change_tick_) < kDisplaySettleMs) {
        return;
    }
    display_change_tick_ = 0;
    desktop_check_tick_ = 0;

    if (!magnifier_enabled_) {
        return; // при включении мониторы всё равно выбираются заново
    }
    if (!magnifier_active_) {
        // Лупа как раз ждёт монитор: пробуем сразу, а не по расписанию.
        start_failures_ = 0;
        next_start_attempt_tick_ = now;
        return;
    }

    const MonitorInfo old_source = source_monitor_;
    const MonitorInfo old_magnifier = magnifier_monitor_;
    std::wstring failure;
    if (!SelectMonitors(failure)) {
        Logger::Info(L"Мониторы изменились: лупа приостановлена");
        StopMagnifier();
        ReportStartFailure(failure);
        next_start_attempt_tick_ = now + kStartRetryMs;
        return;
    }
    if (SameMonitor(old_source, source_monitor_) && SameMonitor(old_magnifier, magnifier_monitor_)) {
        return; // для лупы ничего не изменилось
    }

    Logger::Info(L"Мониторы изменились: лупа настраивается заново");
    if (!SameRect(old_source.bounds, source_monitor_.bounds)) {
        ClearCenterHistory();
    }
    TryStartMagnifier(false);
}

bool App::ScreenUnavailable(ULONGLONG now) {
    if (suspended_) {
        if (Elapsed(now, suspend_tick_) < kSuspendFlagMaxMs) {
            return true;
        }
        suspended_ = false; // оповещение о пробуждении не пришло: вечно его не ждём
    }

    // На экране блокировки и при запросе UAC Windows переключается на защищённый рабочий
    // стол, открыть который обычная программа не может.
    if (now >= desktop_check_tick_) {
        desktop_check_tick_ = now + kDesktopCheckMs;
        const HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        desktop_accessible_ = desktop != nullptr;
        if (desktop) {
            CloseDesktop(desktop);
        }
    }
    return !desktop_accessible_;
}

void App::ShowStatusMessage(const std::wstring& text, ULONGLONG duration_ms) {
    pending_status_message_ = text;
    pending_status_duration_ = duration_ms;
    status_overlay_dirty_ = true;
    UpdateStatusOverlay();
}

void App::QueueStatusMessage(const std::wstring& text, ULONGLONG duration_ms) {
    queued_status_message_ = text;
    queued_status_duration_ = duration_ms;
}

void App::ShowVersionThenTimeOnStartup() {
    // Show current time for 2 seconds on startup badge
    SYSTEMTIME current_time{};
    GetLocalTime(&current_time);
    wchar_t time_buf[8]{};
    if (std::swprintf(time_buf, std::size(time_buf), L"%02u:%02u",
            static_cast<unsigned>(current_time.wHour), static_cast<unsigned>(current_time.wMinute)) >= 0) {
        queued_status_message_.reset();
        queued_status_duration_ = 0;
        ShowStatusMessage(time_buf, 2000);
    }
}

std::optional<FloatPoint> App::ScreenToSource(const POINT& pt) const {
    if (!monitors_selected_) {
        return std::nullopt;
    }
    if (!PointInRect(source_monitor_.bounds, pt)) {
        return std::nullopt;
    }
    return SourceFromScreen(pt);
}

// То же, что ScreenToSource, но для любой точки: в том числе за пределами рабочего экрана.
FloatPoint App::SourceFromScreen(const POINT& pt) const {
    const RECT& bounds = source_monitor_.bounds;

    // Программа работает в физических пикселях (Per-Monitor DPI Aware), а кадр захвата — это
    // те же пиксели монитора, поэтому масштаб Windows (125 %, 150 %…) здесь не участвует.
    // Отношение размеров кадра и монитора равно единице; оно учитывается только на случай,
    // если Windows всё же отдаёт программе границы монитора в других единицах.
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    const auto& desc = capture_->FrameDesc();
    const LONG width = bounds.right - bounds.left;
    const LONG height = bounds.bottom - bounds.top;
    if (desc.Width != 0 && desc.Height != 0 && width > 0 && height > 0) {
        const float ratio_x = static_cast<float>(desc.Width) / static_cast<float>(width);
        const float ratio_y = static_cast<float>(desc.Height) / static_cast<float>(height);
        // У повёрнутого монитора отношения сторон разные: такой случай не пересчитываем.
        if (std::abs(ratio_x - ratio_y) < 0.02f && ratio_x > 0.2f && ratio_x < 5.0f) {
            scale_x = ratio_x;
            scale_y = ratio_y;
        }
    }

    FloatPoint converted{};
    converted.x = static_cast<float>(pt.x - bounds.left) * scale_x;
    converted.y = static_cast<float>(pt.y - bounds.top) * scale_y;
    return converted;
}

// Размер части рабочего экрана, показываемой сейчас на экране лупы (в точках кадра).
// false — показывать пока нечего.
bool App::CurrentViewSize(float& width, float& height) const {
    if (!has_center_ || !monitors_selected_ || !capture_) {
        return false;
    }
    const auto& desc = capture_->FrameDesc();
    if (desc.Width == 0 || desc.Height == 0) {
        return false;
    }
    const float frame_width = static_cast<float>(desc.Width);
    const float frame_height = static_cast<float>(desc.Height);
    width = std::min(frame_width / zoom_, frame_width);
    height = std::min(frame_height / zoom_, frame_height);
    return true;
}

// true — вести вид к этому окну незачем: оно не помещается на экране лупы целиком, а вид уже
// внутри него (см. FocusAlreadyInView).
bool App::ViewAlreadyInside(const RECT& rect) const {
    float view_width = 0.0f;
    float view_height = 0.0f;
    if (!CurrentViewSize(view_width, view_height)) {
        return false;
    }
    const FloatPoint top_left = SourceFromScreen(POINT{ rect.left, rect.top });
    const FloatPoint bottom_right = SourceFromScreen(POINT{ rect.right, rect.bottom });
    return FocusAlreadyInView(current_center_x_, current_center_y_, view_width, view_height,
        top_left.x, top_left.y, bottom_right.x, bottom_right.y);
}

// true — указатель мыши стоит на этом элементе и сам виден на экране лупы
// (см. PointerOnFocusInView).
bool App::PointerOnFocus(const RECT& rect) const {
    float view_width = 0.0f;
    float view_height = 0.0f;
    if (!CurrentViewSize(view_width, view_height)) {
        return false;
    }
    const auto pointer = ScreenToSource(mouse_position_);
    if (!pointer) {
        return false; // указатель на другом экране
    }
    const FloatPoint top_left = SourceFromScreen(POINT{ rect.left, rect.top });
    const FloatPoint bottom_right = SourceFromScreen(POINT{ rect.right, rect.bottom });
    return PointerOnFocusInView(pointer->x, pointer->y, current_center_x_, current_center_y_,
        view_width, view_height, top_left.x, top_left.y, bottom_right.x, bottom_right.y);
}

void App::OnMouseLeftClick(const POINT& pt) {
    mouse_position_ = pt;
    last_click_position_ = pt;
    last_click_tick_ = GetTickCount64();
    has_last_click_ = true;
    click_lock_active_ = true;
    messenger_zone_active_ = false;
    MarkUserActivity();

    if (auto converted = ScreenToSource(pt)) {
        last_click_source_ = converted;
    } else {
        last_click_source_.reset();
    }

    if (monitors_selected_ && IsMessengerProcess()) {
        RECT base_rect = source_monitor_.bounds;
        if (auto window_rect = ForegroundWindowRectIf(kAppWhatsApp | kAppTelegram)) {
            base_rect = *window_rect;
        }

        LONG window_width = base_rect.right - base_rect.left;
        LONG window_height = base_rect.bottom - base_rect.top;
        if (window_width > 0 && window_height > 0) {
            RECT zone = base_rect;
            LONG horizontal_trim = IsWhatsAppProcess()
                ? static_cast<LONG>(std::lround(static_cast<double>(window_width) * 0.28))
                : static_cast<LONG>(std::lround(static_cast<double>(window_width) * 0.18));
            zone.left = std::min(zone.left + horizontal_trim, zone.right - 1);

            LONG zone_height = std::max<LONG>(static_cast<LONG>(std::lround(static_cast<double>(window_height) * 0.45)), 1);
            zone.top = std::max(zone.bottom - zone_height, zone.top);

            const RECT& monitor_bounds = source_monitor_.bounds;
            zone.left = std::max(zone.left, monitor_bounds.left);
            zone.top = std::max(zone.top, monitor_bounds.top);
            zone.right = std::min(zone.right, monitor_bounds.right);
            zone.bottom = std::min(zone.bottom, monitor_bounds.bottom);

            if (zone.right > zone.left && zone.bottom > zone.top &&
                pt.x >= zone.left && pt.x < zone.right &&
                pt.y >= zone.top && pt.y < zone.bottom) {
                POINT zone_top_left{ zone.left, zone.top };
                POINT zone_bottom_right{ zone.right - 1, zone.bottom - 1 };
                auto top_left = ScreenToSource(zone_top_left);
                auto bottom_right = ScreenToSource(zone_bottom_right);
                if (top_left && bottom_right) {
                    messenger_zone_source_ = { top_left->x, top_left->y, bottom_right->x, bottom_right->y };
                    messenger_zone_active_ = true;
                    messenger_anchor_ = pt;
                }
            }
        }
    }
}

unsigned App::ForegroundAppFlags() const {
    const HWND foreground = GetForegroundWindow();
    if (!foreground) {
        return 0;
    }
    // Ответ нужен при каждом нажатии клавиши и щелчке, а чтобы его получить, приходится
    // открывать чужой процесс. Поэтому он запоминается на секунду.
    const ULONGLONG now = GetTickCount64();
    if (foreground == app_flags_window_ && Elapsed(now, app_flags_tick_) < kAppFlagsTtlMs) {
        return app_flags_;
    }

    const std::wstring identity = WindowIdentity(foreground);
    unsigned flags = 0;
    if (identity.find(L"whatsapp") != std::wstring::npos) {
        flags |= kAppWhatsApp;
    }
    if (identity.find(L"telegram") != std::wstring::npos) {
        flags |= kAppTelegram;
    }
    if (identity.find(L"putty") != std::wstring::npos) {
        flags |= kAppPutty;
    }

    app_flags_window_ = foreground;
    app_flags_tick_ = now;
    app_flags_ = flags;
    return flags;
}

std::optional<RECT> App::ForegroundWindowRectIf(unsigned flags) const {
    if ((ForegroundAppFlags() & flags) == 0) {
        return std::nullopt;
    }
    HWND foreground = GetForegroundWindow();
    RECT rect{};
    if (!foreground || !GetWindowRect(foreground, &rect)) {
        return std::nullopt;
    }
    return rect;
}

bool App::IsPuttyProcess() const {
    return (ForegroundAppFlags() & kAppPutty) != 0;
}

bool App::IsMessengerProcess() const {
    return (ForegroundAppFlags() & (kAppWhatsApp | kAppTelegram)) != 0;
}

bool App::IsWhatsAppProcess() const {
    return (ForegroundAppFlags() & kAppWhatsApp) != 0;
}

bool App::IsTelegramProcess() const {
    return (ForegroundAppFlags() & kAppTelegram) != 0;
}

bool App::ShouldForceCaretOnKey(DWORD vk) const {
    if (!magnifier_active_) {
        return false;
    }

    auto is_text_input_key = [](DWORD code) -> bool {
        if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) {
            return true;
        }
        if (code >= VK_NUMPAD0 && code <= VK_NUMPAD9) {
            return true;
        }
        switch (code) {
        case VK_SPACE:
        case VK_BACK:
        case VK_DELETE:
        case VK_RETURN:
        case VK_TAB:
        case VK_OEM_1:
        case VK_OEM_PLUS:
        case VK_OEM_COMMA:
        case VK_OEM_MINUS:
        case VK_OEM_PERIOD:
        case VK_OEM_2:
        case VK_OEM_3:
        case VK_OEM_4:
        case VK_OEM_5:
        case VK_OEM_6:
        case VK_OEM_7:
        case VK_OEM_8:
        case VK_OEM_102:
        case VK_DECIMAL:
        case VK_ADD:
        case VK_SUBTRACT:
        case VK_MULTIPLY:
        case VK_DIVIDE:
            return true;
        default:
            return false;
        }
    };

    auto is_arrow_key = [](DWORD code) -> bool {
        return code == VK_LEFT || code == VK_RIGHT || code == VK_UP || code == VK_DOWN;
    };

    // Сначала дешёвая проверка клавиши и только потом вопрос о том, какая программа активна.
    const bool text_key = is_text_input_key(vk);
    const bool arrow_key = is_arrow_key(vk);
    if (!text_key && !arrow_key) {
        return false;
    }

    const unsigned app = ForegroundAppFlags();
    if (text_key && (app & (kAppWhatsApp | kAppTelegram)) != 0) {
        return true;
    }
    if (arrow_key && (app & kAppPutty) != 0) {
        return true;
    }
    return false;
}

void App::ApplyClickMovementLimit(float& x, float& y, ULONGLONG now) {
    if (!click_lock_active_ || !has_last_click_) {
        return;
    }

    if (!last_click_source_) {
        auto converted = ScreenToSource(last_click_position_);
        if (converted) {
            last_click_source_ = converted;
        } else {
            click_lock_active_ = false;
            return;
        }
    }

    float elapsed_ms = static_cast<float>(Elapsed(now, last_click_tick_));

    float limit = kClickLimitPixelsPerSecond * (elapsed_ms / 1000.0f);
    if (limit <= 0.0f) {
        x = last_click_source_->x;
        y = last_click_source_->y;
        return;
    }

    float min_x = last_click_source_->x - limit;
    float max_x = last_click_source_->x + limit;
    float min_y = last_click_source_->y - limit;
    float max_y = last_click_source_->y + limit;

    x = std::clamp(x, min_x, max_x);
    y = std::clamp(y, min_y, max_y);
}

void App::SnapCenterTo(float x, float y, ULONGLONG now, bool ignore_click_limit) {
    if (!ignore_click_limit) {
        ApplyClickMovementLimit(x, y, now);
    }
    if (!has_center_) {
        current_center_x_ = x;
        current_center_y_ = y;
        has_center_ = true;
        return;
    }

    float dx = x - current_center_x_;
    float dy = y - current_center_y_;
    float distance = std::sqrt(dx * dx + dy * dy);
    if (distance >= kPreviousCenterRecordThreshold) {
        if (!has_previous_center_ || Elapsed(now, previous_center_saved_tick_) >= kPreviousCenterRecordCooldownMs) {
            previous_center_x_ = current_center_x_;
            previous_center_y_ = current_center_y_;
            has_previous_center_ = true;
            previous_center_saved_tick_ = now;
        }
    }

    current_center_x_ = x;
    current_center_y_ = y;
    has_center_ = true;
}

bool App::FollowsCaret() const {
    return tracking_mode_ == TrackingMode::Auto || tracking_mode_ == TrackingMode::Caret;
}

void App::CenterOnCaretNow(bool ignore_tracking_mode) {
    if (!magnifier_active_ || !monitors_selected_) {
        return;
    }

    if (!ignore_tracking_mode && !FollowsCaret()) {
        return;
    }

    // Ставим вид только на каретку, о которой только что сообщили. Положение, оставшееся от
    // другого окна или с прошлого запуска, уводило картинку в случайное место экрана.
    const ULONGLONG now = GetTickCount64();
    if (last_caret_tick_ == 0 || Elapsed(now, last_caret_tick_) > kCaretFollowTimeoutMs) {
        return;
    }

    auto desc = capture_->FrameDesc();
    if (desc.Width == 0 || desc.Height == 0) {
        return;
    }

    auto caret_source = ScreenToSource(caret_position_);
    if (!caret_source) {
        return;
    }
    caret_source->x += 4.0f;

    float frame_width = static_cast<float>(desc.Width);
    float frame_height = static_cast<float>(desc.Height);
    float view_width = std::min(frame_width / zoom_, frame_width);
    float view_height = std::min(frame_height / zoom_, frame_height);
    float half_w = view_width / 2.0f;
    float half_h = view_height / 2.0f;

    SnapCenterTo(caret_source->x, caret_source->y, now, true);
    last_caret_target_tick_ = now;

    current_center_x_ = std::clamp(current_center_x_, half_w, frame_width - half_w);
    current_center_y_ = std::clamp(current_center_y_, half_h, frame_height - half_h);
}

void App::RestorePreviousCenter() {
    if (!has_previous_center_) {
        return;
    }

    if (!has_center_) {
        current_center_x_ = previous_center_x_;
        current_center_y_ = previous_center_y_;
        has_center_ = true;
    } else {
        std::swap(current_center_x_, previous_center_x_);
        std::swap(current_center_y_, previous_center_y_);
    }

    previous_center_saved_tick_ = GetTickCount64();
}

void App::ClearCenterHistory() {
    has_center_ = false;
    has_previous_center_ = false;
    previous_center_saved_tick_ = 0;
    has_last_click_ = false;
    click_lock_active_ = false;
    last_click_tick_ = 0;
    last_click_source_.reset();
    messenger_zone_active_ = false;
}

void App::UpdateStatusOverlay() {
    if (!magnifier_) {
        return;
    }

    std::wstring next_text = status_overlay_text_;
    ULONGLONG duration = 0;
    bool has_new_text = false;

    if (!magnifier_active_) {
        // Окна лупы на экране нет: плашку показывать негде, а её текстуру — не на чем создавать.
        pending_status_message_.reset();
        pending_status_duration_ = 0;
        next_text.clear();
        has_new_text = (status_overlay_text_ != next_text);
    } else if (pending_status_message_) {
        next_text = *pending_status_message_;
        duration = pending_status_duration_;
        pending_status_message_.reset();
        pending_status_duration_ = 0;
        has_new_text = true;
    }

    if (!has_new_text) {
        if (!status_overlay_dirty_) {
            return;
        }
        if (next_text == status_overlay_text_) {
            status_overlay_dirty_ = false;
            return;
        }
    }

    status_overlay_text_ = next_text;
    status_overlay_dirty_ = false;

    ULONGLONG effective_duration = 0;
    if (!status_overlay_text_.empty()) {
        if (has_new_text) {
            effective_duration = duration != 0 ? duration : kStatusBadgeDurationMs;
        }
    }

    magnifier_->SetStatusBadge(status_overlay_text_, effective_duration);
    if (effective_duration > 0) {
        status_overlay_end_tick_ = GetTickCount64() + effective_duration;
    } else if (status_overlay_text_.empty()) {
        status_overlay_end_tick_ = 0;
    }
}

void App::OnDisplayConfigurationChanged() {
    if (!ready_) {
        return;
    }
    // О смене мониторов Windows сообщает несколькими оповещениями подряд, и в первые мгновения
    // список мониторов ещё меняется. Поэтому только запоминаем момент, а разбираемся
    // в ProcessDisplayChange(), когда оповещения утихнут.
    display_change_tick_ = GetTickCount64();
}

void App::OnSystemSuspend() {
    suspended_ = true;
    suspend_tick_ = GetTickCount64();
    FlushConfig();
    ReleaseCursorBlocking();
    Logger::Info(L"Компьютер уходит в сон");
}

void App::OnSystemResume() {
    const ULONGLONG now = GetTickCount64();
    // О пробуждении Windows сообщает дважды: второе оповещение пропускаем. По одному флагу
    // suspended_ этого не понять: после долгого сна его раньше успевает сбросить
    // ScreenUnavailable(), и тогда терялось бы и первое оповещение.
    if (!suspended_ && last_resume_tick_ != 0 && Elapsed(now, last_resume_tick_) < kResumeRepeatMs) {
        return;
    }
    suspended_ = false;
    last_resume_tick_ = now;
    last_user_activity_tick_ = now;
    desktop_check_tick_ = 0;
    capture_retry_tick_ = 0;
    next_start_attempt_tick_ = now + kQuickRetryMs;
    // После сна мониторы могли смениться, даже если оповещение об этом не пришло.
    display_change_tick_ = now;
    Logger::Info(L"Компьютер проснулся");
}

void App::OnSessionChange(WPARAM reason) {
    // Состояние «экран заблокирован» по этим оповещениям не ведётся: потерянное оповещение
    // оставило бы лупу остановленной навсегда. Доступность экрана определяет ScreenUnavailable().
    // Оповещение лишь подсказывает, что проверить её стоит прямо сейчас.
    if (reason == WTS_SESSION_UNLOCK || reason == WTS_CONSOLE_CONNECT || reason == WTS_REMOTE_CONNECT) {
        desktop_check_tick_ = 0;
        capture_retry_tick_ = 0;
        next_start_attempt_tick_ = 0;
        MarkUserActivity();
    }
}

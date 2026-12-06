#include "tracking_manager.h"

#include "logger.h"

#include <oleauto.h>
#include <oleacc.h>
#include <shellscalingapi.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <system_error>

using Microsoft::WRL::ComPtr;

namespace {

// Идентификаторы UI Automation записаны числами: в заголовках MinGW части из них нет,
// а сами значения закреплены в документации Windows и не меняются.
constexpr int kUiaTextPatternId = 10014;
constexpr int kUiaTextPattern2Id = 10024;
constexpr int kUiaIsReadOnlyAttributeId = 40015;
constexpr int kUiaEditControlTypeId = 50004;

// Сколько ждать после события, прежде чем спрашивать программу: ей нужно время, чтобы
// обработать нажатие и передвинуть каретку.
constexpr ULONGLONG kKeyProbeDelayMs = 40;
constexpr ULONGLONG kFocusProbeDelayMs = 80;
constexpr ULONGLONG kTextProbeDelayMs = 30;

// Если у окна каретки не нашлось, по одним только нажатиям клавиш переспрашиваем не чаще
// этого интервала: иначе, например, удержание клавиши в игре превращается в поток запросов к ней.
constexpr ULONGLONG kMissBackoffMs = 400;

constexpr DWORD kUiaConnectionTimeoutMs = 1000;
constexpr DWORD kUiaTransactionTimeoutMs = 1500;
constexpr ULONGLONG kAutomationRetryMs = 30000;

// Сколько после действия мышью смена фокуса считается его следствием. Запас нужен на меню:
// вложенное меню Windows открывает через 0,4 с после того, как указатель остановился на строке.
constexpr ULONGLONG kMouseDrivenMs = 1000;

constexpr ULONGLONG kWorkerStuckMs = 4000;
constexpr ULONGLONG kWorkerRestartMinIntervalMs = 15000;
constexpr DWORD kWorkerStopWaitMs = 300;

// Место системной каретки на экране, в настоящих точках экрана.
// info — ответ GetGUIThreadInfo(thread_id) с непустым hwndCaret.
//
// Положение каретки Windows сообщает в координатах окна, в котором она стоит. Трудность — в
// окнах программ, которые не знают о масштабе экрана (125 %, 150 %, 200 % — обычное дело для
// экранов 4K и 8K): Windows показывает такие окна растянутыми, а координаты внутри них считает
// в их собственных, «нерастянутых» единицах. Лупа видит настоящие точки, поэтому расстояние от
// угла окна до каретки нужно умножить на то, во сколько раз окно растянуто, — иначе вид
// встаёт левее и выше каретки, и тем дальше, чем дальше она от угла окна.
POINT SystemCaretScreenPoint(DWORD thread_id, const GUITHREADINFO& info) {
    RECT caret = info.rcCaret;
    double stretch = 1.0;

    const DPI_AWARENESS awareness = GetAwarenessFromDpiAwarenessContext(GetWindowDpiAwarenessContext(info.hwndCaret));
    if (awareness == DPI_AWARENESS_UNAWARE || awareness == DPI_AWARENESS_SYSTEM_AWARE) {
        // Спрашиваем каретку ещё раз, ненадолго встав на место такой же программы: тогда
        // ответ заведомо в единицах самого окна, а не пересчитан системой под лупу.
        const DPI_AWARENESS_CONTEXT previous = SetThreadDpiAwarenessContext(
            awareness == DPI_AWARENESS_UNAWARE ? DPI_AWARENESS_CONTEXT_UNAWARE : DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
        if (previous) {
            GUITHREADINFO raw{};
            raw.cbSize = sizeof(raw);
            const bool same_caret = GetGUIThreadInfo(thread_id, &raw) && raw.hwndCaret == info.hwndCaret;
            SetThreadDpiAwarenessContext(previous);

            const UINT window_dpi = GetDpiForWindow(info.hwndCaret);
            UINT monitor_dpi_x = 0;
            UINT monitor_dpi_y = 0;
            const HMONITOR monitor = MonitorFromWindow(info.hwndCaret, MONITOR_DEFAULTTONEAREST);
            if (same_caret && window_dpi != 0 && monitor &&
                GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &monitor_dpi_x, &monitor_dpi_y) == S_OK &&
                monitor_dpi_x != 0) {
                caret = raw.rcCaret;
                stretch = static_cast<double>(monitor_dpi_x) / static_cast<double>(window_dpi);
            }
        }
    }

    POINT point{0, 0};
    ClientToScreen(info.hwndCaret, &point); // угол окна — в настоящих точках экрана
    point.x += std::lround(caret.left * stretch);
    point.y += std::lround(caret.top * stretch);
    return point;
}

// Окно относится к программе, с которой пользователь сейчас работает?
bool BelongsToForeground(HWND hwnd) {
    const HWND foreground = GetForegroundWindow();
    if (!hwnd || !foreground) {
        return false;
    }
    if (hwnd == foreground || GetAncestor(hwnd, GA_ROOT) == foreground) {
        return true;
    }
    const HWND owner = GetAncestor(hwnd, GA_ROOTOWNER);
    return owner && owner == GetAncestor(foreground, GA_ROOTOWNER);
}

// Chrome, Edge, Electron, WebView2. Они сообщают о каретке через MSAA, и этого ответа достаточно:
// обращение к ним через UI Automation включает в них медленный «режим специальных возможностей».
bool IsChromiumWindow(HWND hwnd) {
    wchar_t name[64]{};
    const int length = GetClassNameW(hwnd, name, static_cast<int>(sizeof(name) / sizeof(name[0])));
    return length > 0 && std::wcsncmp(name, L"Chrome_", 7) == 0;
}

// Способ 2: каретка, которую программа рисует сама и описывает объектом MSAA.
bool MsaaCaretPoint(HWND hwnd, bool from_event, LONG id_child, POINT& point) {
    if (!hwnd) {
        return false;
    }

    ComPtr<IAccessible> accessible;
    VARIANT child;
    VariantInit(&child);
    if (from_event) {
        const HRESULT hr = AccessibleObjectFromEvent(hwnd, static_cast<DWORD>(OBJID_CARET),
            static_cast<DWORD>(id_child), accessible.GetAddressOf(), &child);
        if (FAILED(hr) || !accessible) {
            VariantClear(&child);
            return false;
        }
        if (child.vt != VT_I4) {
            VariantClear(&child);
            child.vt = VT_I4;
            child.lVal = CHILDID_SELF;
        }
    } else {
        const HRESULT hr = AccessibleObjectFromWindow(hwnd, static_cast<DWORD>(OBJID_CARET),
            IID_IAccessible, reinterpret_cast<void**>(accessible.GetAddressOf()));
        if (FAILED(hr) || !accessible) {
            return false;
        }
        child.vt = VT_I4;
        child.lVal = CHILDID_SELF;
    }

    // Спрятанная каретка (поле ввода потеряло фокус) — это «каретки нет».
    VARIANT state;
    VariantInit(&state);
    const bool invisible = SUCCEEDED(accessible->get_accState(child, &state)) &&
        state.vt == VT_I4 && (state.lVal & STATE_SYSTEM_INVISIBLE) != 0;
    VariantClear(&state);
    if (invisible) {
        return false;
    }

    LONG left = 0;
    LONG top = 0;
    LONG width = 0;
    LONG height = 0;
    const HRESULT hr = accessible->accLocation(&left, &top, &width, &height, child);
    // Только S_OK: стандартный объект Windows для окна без каретки отвечает S_FALSE и нулями.
    if (hr != S_OK || (width <= 0 && height <= 0)) {
        return false;
    }

    point.x = left;
    point.y = top;
    return true;
}

// Берёт один прямоугольник из ответа GetBoundingRectangles: первый или последний.
bool RangeRect(IUIAutomationTextRange* range, bool last, double rect[4]) {
    SAFEARRAY* rects = nullptr;
    if (FAILED(range->GetBoundingRectangles(&rects)) || !rects) {
        return false;
    }

    bool ok = false;
    VARTYPE type = VT_EMPTY;
    LONG lower = 0;
    LONG upper = -1;
    if (SafeArrayGetDim(rects) == 1 &&
        SUCCEEDED(SafeArrayGetVartype(rects, &type)) && type == VT_R8 &&
        SUCCEEDED(SafeArrayGetLBound(rects, 1, &lower)) &&
        SUCCEEDED(SafeArrayGetUBound(rects, 1, &upper))) {
        const LONG count = upper - lower + 1;
        if (count >= 4) {
            double* data = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(rects, reinterpret_cast<void**>(&data))) && data) {
                const LONG first = last ? (count / 4 - 1) * 4 : 0;
                for (int i = 0; i < 4; ++i) {
                    rect[i] = data[first + i];
                }
                SafeArrayUnaccessData(rects);
                // Прямоугольник без ширины и высоты ничего не говорит о положении.
                ok = rect[2] > 0.0 || rect[3] > 0.0;
            }
        }
    }
    SafeArrayDestroy(rects);
    return ok;
}

// Переводит «пустую» текстовую область (каретку) в точку на экране.
bool CaretRangeToPoint(IUIAutomationTextRange* caret, POINT& point) {
    double rect[4]{};

    // Часть программ отдаёт прямоугольник прямо для каретки.
    if (RangeRect(caret, false, rect)) {
        point.x = static_cast<LONG>(std::lround(rect[0]));
        point.y = static_cast<LONG>(std::lround(rect[1]));
        return true;
    }

    // Обычно у пустой области прямоугольника нет. Тогда берём символ рядом с кареткой.
    ComPtr<IUIAutomationTextRange> expanded;
    if (SUCCEEDED(caret->Clone(&expanded)) && expanded &&
        SUCCEEDED(expanded->ExpandToEnclosingUnit(TextUnit_Character)) &&
        RangeRect(expanded.Get(), false, rect)) {
        // Если взятый символ начинается левее каретки (каретка стоит в конце текста),
        // каретка находится у его правого края, иначе — у левого.
        int order = 0;
        const bool symbol_before_caret =
            SUCCEEDED(expanded->CompareEndpoints(TextPatternRangeEndpoint_Start, caret, TextPatternRangeEndpoint_Start, &order)) &&
            order < 0;
        point.x = static_cast<LONG>(std::lround(symbol_before_caret ? rect[0] + rect[2] : rect[0]));
        point.y = static_cast<LONG>(std::lround(rect[1]));
        return true;
    }

    // Некоторые программы в конце текста область не расширяют: берём символ перед кареткой.
    ComPtr<IUIAutomationTextRange> previous;
    int moved = 0;
    if (SUCCEEDED(caret->Clone(&previous)) && previous &&
        SUCCEEDED(previous->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, -1, &moved)) &&
        moved != 0 && RangeRect(previous.Get(), true, rect)) {
        point.x = static_cast<LONG>(std::lround(rect[0] + rect[2]));
        point.y = static_cast<LONG>(std::lround(rect[1]));
        return true;
    }

    return false;
}

// Каретку показываем только в тексте, который можно редактировать. Иначе «кареткой»
// оказывается, например, место последнего щелчка на веб-странице или начало документа.
bool IsEditableText(IUIAutomationElement* element, IUIAutomationTextRange* range) {
    VARIANT value;
    VariantInit(&value);
    const HRESULT hr = range->GetAttributeValue(kUiaIsReadOnlyAttributeId, &value);
    if (SUCCEEDED(hr) && value.vt == VT_BOOL) {
        const bool read_only = value.boolVal != VARIANT_FALSE;
        VariantClear(&value);
        return !read_only;
    }
    VariantClear(&value);

    // Программа не сообщает, можно ли менять текст: доверяем только обычным полям ввода.
    CONTROLTYPEID type = 0;
    return SUCCEEDED(element->get_CurrentControlType(&type)) && type == kUiaEditControlTypeId;
}

// Способ 3: UI Automation. Спрашиваем только элемент с фокусом ввода и ничего не ищем по дереву:
// поиск по дереву и медленный, и находит посторонний текст.
bool UiaCaretPoint(IUIAutomation* automation, POINT& point) {
    ComPtr<IUIAutomationElement> focused;
    if (FAILED(automation->GetFocusedElement(&focused)) || !focused) {
        return false;
    }

    ComPtr<IUIAutomationTextRange> caret;

    ComPtr<IUIAutomationTextPattern2> pattern2;
    if (SUCCEEDED(focused->GetCurrentPatternAs(kUiaTextPattern2Id, IID_PPV_ARGS(&pattern2))) && pattern2) {
        BOOL active = FALSE;
        if (FAILED(pattern2->GetCaretRange(&active, &caret))) {
            caret.Reset();
        }
    }

    if (!caret) {
        // Старый вариант интерфейса: каретка — это выделение нулевой длины. Настоящее выделение
        // не подходит: по нему нельзя понять, на каком из его концов стоит каретка.
        ComPtr<IUIAutomationTextPattern> pattern;
        if (SUCCEEDED(focused->GetCurrentPatternAs(kUiaTextPatternId, IID_PPV_ARGS(&pattern))) && pattern) {
            ComPtr<IUIAutomationTextRangeArray> selection;
            int length = 0;
            if (SUCCEEDED(pattern->GetSelection(&selection)) && selection &&
                SUCCEEDED(selection->get_Length(&length)) && length == 1) {
                ComPtr<IUIAutomationTextRange> range;
                int order = 1;
                if (SUCCEEDED(selection->GetElement(0, &range)) && range &&
                    SUCCEEDED(range->CompareEndpoints(TextPatternRangeEndpoint_Start, range.Get(), TextPatternRangeEndpoint_End, &order)) &&
                    order == 0) {
                    caret = range;
                }
            }
        }
    }

    if (!caret || !IsEditableText(focused.Get(), caret.Get())) {
        return false;
    }
    return CaretRangeToPoint(caret.Get(), point);
}

// Поиск каретки в рабочем потоке. Объект живёт только в этом потоке.
class CaretFinder {
public:
    // event_window и event_child — подсказка из события «каретка сдвинулась», если оно было.
    // explicit_signal: программа сама сообщила об изменении (а не просто нажата клавиша).
    bool Find(HWND event_window, LONG event_child, bool explicit_signal, POINT& point) {
        const HWND foreground = GetForegroundWindow();
        if (!foreground) {
            return false;
        }
        DWORD process_id = 0;
        GetWindowThreadProcessId(foreground, &process_id);
        if (process_id == GetCurrentProcessId()) {
            return false; // собственные окна лупы: меню значка, окно с подсказкой
        }

        // Способ 1 ещё раз: с момента запроса прошло время, системная каретка могла появиться.
        GUITHREADINFO info{};
        info.cbSize = sizeof(info);
        const bool have_info = GetGUIThreadInfo(0, &info) != FALSE;
        if (have_info && info.hwndCaret) {
            point = SystemCaretScreenPoint(0, info);
            miss_window_ = nullptr;
            return true;
        }

        const HWND focus = (have_info && info.hwndFocus) ? info.hwndFocus : foreground;
        const ULONGLONG now = GetTickCount64();
        if (!explicit_signal && focus == miss_window_ && now - miss_tick_ < kMissBackoffMs) {
            return false;
        }

        bool found = false;
        if (event_window && BelongsToForeground(event_window)) {
            found = MsaaCaretPoint(event_window, true, event_child, point);
            if (found) {
                caret_window_ = event_window;
            }
        }
        if (!found) {
            found = MsaaCaretPoint(focus, false, CHILDID_SELF, point);
        }
        // Chrome и программы на его движке сообщают о каретке от имени вложенного окна, а фокус
        // ввода держат на главном. Поэтому спрашиваем ещё и окно, которое сообщало о каретке
        // в прошлый раз, если оно по-прежнему относится к активной программе.
        if (!found && caret_window_ && caret_window_ != focus) {
            if (IsWindow(caret_window_) && BelongsToForeground(caret_window_)) {
                found = MsaaCaretPoint(caret_window_, false, CHILDID_SELF, point);
            } else if (!IsWindow(caret_window_)) {
                caret_window_ = nullptr;
            }
        }
        if (!found && !IsChromiumWindow(focus)) {
            if (IUIAutomation* automation = Automation()) {
                found = UiaCaretPoint(automation, point);
            }
        }

        if (found) {
            miss_window_ = nullptr;
        } else {
            miss_window_ = focus;
            miss_tick_ = now;
        }
        return found;
    }

private:
    IUIAutomation* Automation() {
        if (automation_) {
            return automation_.Get();
        }
        const ULONGLONG now = GetTickCount64();
        if (automation_retry_tick_ != 0 && now < automation_retry_tick_) {
            return nullptr;
        }

        // CUIAutomation8 (Windows 8 и новее) умеет ограничивать время ожидания ответа.
        HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation_));
        if (FAILED(hr) || !automation_) {
            automation_.Reset();
            hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation_));
        }
        if (FAILED(hr) || !automation_) {
            automation_.Reset();
            automation_retry_tick_ = now + kAutomationRetryMs;
            Logger::Failure(L"UI Automation недоступна: каретка в программах без системной каретки может не находиться", hr);
            return nullptr;
        }

        ComPtr<IUIAutomation2> automation2;
        if (SUCCEEDED(automation_.As(&automation2)) && automation2) {
            automation2->put_ConnectionTimeout(kUiaConnectionTimeoutMs);
            automation2->put_TransactionTimeout(kUiaTransactionTimeoutMs);
        }
        return automation_.Get();
    }

    ComPtr<IUIAutomation> automation_;
    ULONGLONG automation_retry_tick_{0};
    HWND miss_window_{};
    ULONGLONG miss_tick_{0};
    HWND caret_window_{};
};

} // namespace

// Общее состояние потока окна и рабочего потока. Живёт, пока жив хотя бы один из них:
// поток, застрявший в вызове к зависшей программе, бросается как есть и дорабатывает сам.
struct TrackingManager::WorkerShared {
    std::mutex mutex;
    std::condition_variable wake;
    bool stop{false};

    // Не больше одного ожидающего запроса каждого вида.
    bool pending[kProbeKindCount]{};
    ULONGLONG due[kProbeKindCount]{};
    HWND caret_event_window{};
    LONG caret_event_child{0};

    // Нужен только последний ответ: положение каретки сейчас.
    bool has_result{false};
    bool result_forced{false};
    POINT result_point{};
    HWND notify_window{};
    bool notify_posted{false};

    std::atomic<ULONGLONG> probe_started{0};
    HANDLE finished{CreateEventW(nullptr, TRUE, FALSE, nullptr)};

    ~WorkerShared() {
        if (finished) {
            CloseHandle(finished);
        }
    }
};

TrackingManager* TrackingManager::instance_ = nullptr;

TrackingManager::TrackingManager() = default;
TrackingManager::~TrackingManager() {
    Stop();
}

void TrackingManager::Start(HWND notify_window) {
    instance_ = this;
    notify_window_ = notify_window;
    last_mouse_hook_tick_ = GetTickCount();

    StartWorker();

    caret_hook_ = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
        &TrackingManager::WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    focus_hook_ = SetWinEventHook(EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, nullptr,
        &TrackingManager::WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    text_selection_hook_ = SetWinEventHook(EVENT_OBJECT_TEXTSELECTIONCHANGED, EVENT_OBJECT_TEXTSELECTIONCHANGED, nullptr,
        &TrackingManager::WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    mouse_hook_ = SetWindowsHookExW(WH_MOUSE_LL, &TrackingManager::MouseProc, nullptr, 0);
    if (!mouse_hook_) {
        Logger::Failure(L"Не удалось установить перехват мыши", static_cast<long>(GetLastError()));
    }
}

void TrackingManager::Stop() {
    if (caret_hook_) {
        UnhookWinEvent(caret_hook_);
        caret_hook_ = nullptr;
    }
    if (focus_hook_) {
        UnhookWinEvent(focus_hook_);
        focus_hook_ = nullptr;
    }
    if (text_selection_hook_) {
        UnhookWinEvent(text_selection_hook_);
        text_selection_hook_ = nullptr;
    }
    if (mouse_hook_) {
        UnhookWindowsHookEx(mouse_hook_);
        mouse_hook_ = nullptr;
    }
    StopWorker(true);
    if (instance_ == this) {
        instance_ = nullptr;
    }
}

void TrackingManager::ReinstallMouseHook() {
    if (mouse_hook_) {
        UnhookWindowsHookEx(mouse_hook_);
        mouse_hook_ = nullptr;
    }
    mouse_hook_ = SetWindowsHookExW(WH_MOUSE_LL, &TrackingManager::MouseProc, nullptr, 0);
    last_mouse_hook_tick_ = GetTickCount();
}

void TrackingManager::StartWorker() {
    worker_shared_ = std::make_shared<WorkerShared>();
    worker_shared_->notify_window = notify_window_;
    worker_started_tick_ = GetTickCount64();
    try {
        worker_ = std::thread(&TrackingManager::WorkerMain, worker_shared_);
    } catch (const std::system_error&) {
        worker_shared_.reset();
        Logger::Error(L"Не удалось запустить поток поиска каретки: работает только системная каретка");
    }
}

void TrackingManager::StopWorker(bool wait) {
    if (!worker_shared_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(worker_shared_->mutex);
        worker_shared_->stop = true;
        worker_shared_->notify_window = nullptr;
    }
    worker_shared_->wake.notify_all();

    if (worker_.joinable()) {
        if (wait && worker_shared_->finished &&
            WaitForSingleObject(worker_shared_->finished, kWorkerStopWaitMs) == WAIT_OBJECT_0) {
            worker_.join();
        } else {
            // Поток ждёт ответа чужой программы. Он завершится сам, как только дождётся.
            worker_.detach();
        }
    }
    worker_shared_.reset();
}

void TrackingManager::WorkerMain(std::shared_ptr<WorkerShared> shared) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        CaretFinder finder;
        for (;;) {
            bool due_now[kProbeKindCount]{};
            HWND event_window = nullptr;
            LONG event_child = 0;
            {
                std::unique_lock<std::mutex> lock(shared->mutex);
                for (;;) {
                    if (shared->stop) {
                        break;
                    }
                    const ULONGLONG now = GetTickCount64();
                    bool any_due = false;
                    bool any_waiting = false;
                    ULONGLONG earliest = 0;
                    for (int kind = 0; kind < kProbeKindCount; ++kind) {
                        if (!shared->pending[kind]) {
                            continue;
                        }
                        if (shared->due[kind] <= now) {
                            any_due = true;
                        } else if (!any_waiting || shared->due[kind] < earliest) {
                            any_waiting = true;
                            earliest = shared->due[kind];
                        }
                    }
                    if (any_due) {
                        break;
                    }
                    if (any_waiting) {
                        shared->wake.wait_for(lock, std::chrono::milliseconds(earliest - now));
                    } else {
                        shared->wake.wait(lock);
                    }
                }
                if (shared->stop) {
                    break;
                }

                const ULONGLONG now = GetTickCount64();
                for (int kind = 0; kind < kProbeKindCount; ++kind) {
                    if (shared->pending[kind] && shared->due[kind] <= now) {
                        due_now[kind] = true;
                        shared->pending[kind] = false;
                    }
                }
                if (due_now[kProbeCaretEvent]) {
                    event_window = shared->caret_event_window;
                    event_child = shared->caret_event_child;
                }
            }

            const bool explicit_signal = due_now[kProbeCaretEvent] || due_now[kProbeFocus] || due_now[kProbeTextChange];
            POINT point{};
            shared->probe_started.store(GetTickCount64());
            const bool found = finder.Find(event_window, event_child, explicit_signal, point);
            shared->probe_started.store(0);

            if (found) {
                std::lock_guard<std::mutex> lock(shared->mutex);
                if (shared->stop) {
                    break;
                }
                shared->has_result = true;
                shared->result_point = point;
                // Ответ на нажатие клавиши или на движение каретки передаём всегда. Ответ на смену
                // фокуса или выделения — только если каретка действительно оказалась в новом месте.
                if (due_now[kProbeCaretEvent] || due_now[kProbeKeyPress]) {
                    shared->result_forced = true;
                }
                if (!shared->notify_posted && shared->notify_window) {
                    shared->notify_posted = PostMessageW(shared->notify_window, kAsyncResultMessage, 0, 0) != FALSE;
                }
            }
        }
    }
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    if (shared->finished) {
        SetEvent(shared->finished);
    }
}

void TrackingManager::RequestProbe(ProbeKind kind, HWND hwnd, LONG id_child, ULONGLONG delay_ms) {
    if (!worker_shared_) {
        return;
    }
    const ULONGLONG now = GetTickCount64();

    // Рабочий поток может надолго застрять в вызове к зависшей программе. Ждать его нельзя
    // (мы внутри перехватчика), поэтому бросаем его и заводим новый.
    const ULONGLONG started = worker_shared_->probe_started.load();
    if (started != 0 && now > started && now - started > kWorkerStuckMs &&
        now - worker_started_tick_ > kWorkerRestartMinIntervalMs) {
        Logger::Error(L"Поиск каретки завис в чужой программе: запущен новый поток поиска");
        StopWorker(false);
        StartWorker();
        if (!worker_shared_) {
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lock(worker_shared_->mutex);
        const ULONGLONG due = now + delay_ms;
        // Уже ожидающий запрос не откладываем: иначе при автоповторе клавиши он не выполнится никогда.
        if (!worker_shared_->pending[kind] || due < worker_shared_->due[kind]) {
            worker_shared_->due[kind] = due;
        }
        worker_shared_->pending[kind] = true;
        if (kind == kProbeCaretEvent) {
            worker_shared_->caret_event_window = hwnd;
            worker_shared_->caret_event_child = id_child;
        }
    }
    worker_shared_->wake.notify_one();
}

void TrackingManager::DispatchAsyncResults() {
    if (!worker_shared_) {
        return;
    }

    POINT point{};
    bool forced = false;
    bool have_result = false;
    {
        std::lock_guard<std::mutex> lock(worker_shared_->mutex);
        worker_shared_->notify_posted = false;
        if (worker_shared_->has_result) {
            have_result = true;
            point = worker_shared_->result_point;
            forced = worker_shared_->result_forced;
            worker_shared_->has_result = false;
            worker_shared_->result_forced = false;
        }
    }
    if (have_result) {
        EmitCaret(point, !forced);
    }
}

void TrackingManager::EmitCaret(const POINT& point, bool only_if_changed) {
    if (only_if_changed && has_caret_ && point.x == last_caret_point_.x && point.y == last_caret_point_.y) {
        return;
    }
    has_caret_ = true;
    last_caret_point_ = point;
    if (caret_callback_) {
        caret_callback_(point);
    }
}

// Способ 1: системная каретка Windows. thread_id == 0 означает поток активного окна.
bool TrackingManager::EmitSystemCaret(DWORD thread_id, bool foreground_only) {
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    // Без hwndCaret каретки нет: rcCaret тогда заполнен нулями и указывает на угол окна.
    if (!GetGUIThreadInfo(thread_id, &info) || !info.hwndCaret) {
        return false;
    }
    // Каретка есть, но в окне, с которым пользователь сейчас не работает: туда вид не уводим.
    if (foreground_only && !BelongsToForeground(info.hwndCaret)) {
        return true;
    }

    EmitCaret(SystemCaretScreenPoint(thread_id, info), false);
    return true;
}

bool TrackingManager::MouseDriven() const {
    return input_origin_.MouseDriven(GetTickCount64(), kMouseDrivenMs);
}

bool TrackingManager::RequestCaretRefresh() {
    if (EmitSystemCaret(0, false)) {
        return true;
    }
    RequestProbe(kProbeKeyPress, nullptr, 0, kKeyProbeDelayMs);
    return false;
}

void TrackingManager::OnCaretMoved(HWND hwnd, LONG id_child, DWORD event_thread) {
    if (event_thread != 0 && EmitSystemCaret(event_thread, true)) {
        return;
    }
    // Системной каретки у этого потока нет: программа рисует каретку сама (Chrome, Edge,
    // Electron…) и сообщает о ней через MSAA. Это вызов в чужой процесс — его делает рабочий поток.
    if (hwnd && FollowsCaret() && BelongsToForeground(hwnd)) {
        RequestProbe(kProbeCaretEvent, hwnd, id_child, 0);
    }
}

void CALLBACK TrackingManager::WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD eventThread, DWORD) {
    TrackingManager* self = instance_;
    if (!self) {
        return;
    }

    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        if (idObject == OBJID_CARET) {
            self->OnCaretMoved(hwnd, idChild, eventThread);
        }
    } else if (event == EVENT_OBJECT_FOCUS) {
        // Фокус меняется и тогда, когда указатель мыши просто идёт по строкам меню или
        // выпадающего списка: каждая строка под ним «получает фокус».
        const bool by_mouse = self->MouseDriven();
        if (hwnd) {
            FocusChange change;
            change.by_mouse = by_mouse;
            const HWND root = GetAncestor(hwnd, GA_ROOT);
            change.same_window = root && root == self->last_focus_root_;
            self->last_focus_root_ = root;
            if (self->focus_callback_ && GetWindowRect(hwnd, &change.rect)) {
                self->focus_callback_(change);
            }
        }
        // В режиме Auto после действия мышью каретку не ищем: вид всё равно остаётся с мышью,
        // а поиск — это запросы к чужой программе на каждую строку меню под указателем.
        const bool skip_probe = by_mouse && self->mode_ == TrackingMode::Auto;
        if (!skip_probe && self->FollowsCaret() && (!hwnd || BelongsToForeground(hwnd))) {
            self->RequestProbe(kProbeFocus, nullptr, 0, kFocusProbeDelayMs);
        }
    } else if (event == EVENT_OBJECT_TEXTSELECTIONCHANGED) {
        if (self->FollowsCaret() && (!hwnd || BelongsToForeground(hwnd))) {
            self->RequestProbe(kProbeTextChange, nullptr, 0, kTextProbeDelayMs);
        }
    }
}

LRESULT CALLBACK TrackingManager::MouseProc(int code, WPARAM wparam, LPARAM lparam) {
    TrackingManager* self = instance_;
    if (code >= 0 && self) {
        self->last_mouse_hook_tick_ = GetTickCount();
        // Любое событие мыши: движение, кнопки, колесо.
        self->input_origin_.NoteMouse(GetTickCount64());

        auto* mouse = reinterpret_cast<MSLLHOOKSTRUCT*>(lparam);
        if (!mouse) {
            return CallNextHookEx(nullptr, code, wparam, lparam);
        }

        if (wparam == WM_MOUSEMOVE && self->mouse_callback_) {
            self->mouse_callback_(mouse->pt);
        } else if (wparam == WM_LBUTTONDOWN && self->click_callback_) {
            self->click_callback_(mouse->pt);
        } else if (wparam == WM_MOUSEWHEEL && self->wheel_callback_) {
            int delta = static_cast<short>(HIWORD(mouse->mouseData));
            if (delta != 0) {
                if (self->wheel_callback_(delta)) {
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

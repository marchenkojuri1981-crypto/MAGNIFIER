#pragma once

#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <windows.h>

#include "view_follow.h"

enum class TrackingMode {
    Auto,
    Caret,
    Mouse,
    Focus,
    Manual,
};

struct TrackingState {
    POINT caret{};
    POINT mouse{};
    RECT focus{};
    TrackingMode mode{TrackingMode::Auto};
};

// Смена фокуса ввода.
struct FocusChange {
    RECT rect{};             // окно, получившее фокус (у многих программ — всё окно целиком)
    bool by_mouse{false};    // фокус сменился из-за действий мышью (см. MouseDriven)
    bool same_window{false}; // фокус остался в том же окне верхнего уровня, что и в прошлый раз
};

// Следит за кареткой, мышью и фокусом.
//
// Каретку ищем тремя способами, от дешёвого к дорогому:
//   1. системная каретка Windows (GetGUIThreadInfo) — сразу, без обращения к чужой программе;
//   2. объект каретки MSAA (OBJID_CARET) — так о ней сообщают Chrome, Edge и программы на их движке;
//   3. UI Automation (TextPattern) — для программ на Qt, XAML, WPF и т.п.
// Способы 2 и 3 — это вызовы в чужой процесс: они могут длиться долго или зависнуть вместе
// с чужой программой. Поэтому они выполняются в отдельном рабочем потоке, а не в потоке,
// который обслуживает перехват клавиатуры и мыши и рисует картинку.
class TrackingManager {
public:
    using CaretCallback = std::function<void(const POINT&)>;
    using MouseCallback = std::function<void(const POINT&)>;
    using FocusCallback = std::function<void(const FocusChange&)>;
    using WheelCallback = std::function<bool(int)>;
    using ClickCallback = std::function<void(const POINT&)>;

    // Этим сообщением рабочий поток будит окно приложения, когда нашёл каретку.
    static constexpr UINT kAsyncResultMessage = WM_APP + 2;

    TrackingManager();
    ~TrackingManager();

    // notify_window получает kAsyncResultMessage; в ответ нужно вызвать DispatchAsyncResults().
    void Start(HWND notify_window);
    void Stop();

    void SetCaretCallback(CaretCallback cb) { caret_callback_ = std::move(cb); }
    void SetMouseCallback(MouseCallback cb) { mouse_callback_ = std::move(cb); }
    void SetFocusCallback(FocusCallback cb) { focus_callback_ = std::move(cb); }
    void SetWheelCallback(WheelCallback cb) { wheel_callback_ = std::move(cb); }
    void SetClickCallback(ClickCallback cb) { click_callback_ = std::move(cb); }

    void SetMode(TrackingMode mode) { mode_ = mode; }
    TrackingMode Mode() const { return mode_; }

    // До указанного момента (GetTickCount64) за кареткой нужно следить в любом режиме: так
    // приложение просит о слежении для программ, где вид ставится на каретку принудительно.
    void FollowCaretUntil(ULONGLONG tick) { follow_caret_until_ = tick; }

    // Вызывается при нажатии клавиши, прямо из перехватчика клавиатуры, поэтому ничего долгого
    // не делает. Возвращает true, если у активного окна есть системная каретка: её положение
    // уже передано через CaretCallback. Иначе поиск продолжит рабочий поток, и ответ, если
    // каретка найдётся, придёт через CaretCallback чуть позже.
    bool RequestCaretRefresh();

    // Передаёт в CaretCallback то, что нашёл рабочий поток. Вызывать из потока окна.
    void DispatchAsyncResults();

    // Приложение сообщает о вводе, которого перехватчик мыши не видит: о движении указателя,
    // замеченном по его положению, и о нажатиях клавиш.
    void NoteMouseActivity() { input_origin_.NoteMouse(GetTickCount64()); }
    void NoteKeyPress() { input_origin_.NoteKey(GetTickCount64()); }
    // true — пользователь прямо сейчас работает мышью: последним его действием было движение
    // мыши, щелчок или прокрутка, и клавиш он после этого не нажимал.
    bool MouseDriven() const;

    // Windows молча снимает перехват мыши, если поток однажды слишком долго не отвечал.
    // По этим двум функциям приложение замечает это и ставит перехват заново.
    DWORD LastMouseHookTick() const { return last_mouse_hook_tick_; }
    void ReinstallMouseHook();

private:
    enum ProbeKind : int {
        kProbeCaretEvent,   // программа сообщила, что её каретка сдвинулась
        kProbeFocus,        // сменился фокус
        kProbeTextChange,   // изменилось выделение текста
        kProbeKeyPress,     // пользователь нажал клавишу
        kProbeKindCount,
    };

    struct WorkerShared;

    bool FollowsCaret() const {
        return mode_ == TrackingMode::Auto || mode_ == TrackingMode::Caret || GetTickCount64() < follow_caret_until_;
    }
    bool EmitSystemCaret(DWORD thread_id, bool foreground_only);
    void EmitCaret(const POINT& point, bool only_if_changed);
    void OnCaretMoved(HWND hwnd, LONG id_child, DWORD event_thread);
    void RequestProbe(ProbeKind kind, HWND hwnd, LONG id_child, ULONGLONG delay_ms);
    void StartWorker();
    void StopWorker(bool wait);
    static void WorkerMain(std::shared_ptr<WorkerShared> shared);

    static void CALLBACK WinEventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD eventThread, DWORD eventTime);
    static LRESULT CALLBACK MouseProc(int code, WPARAM wparam, LPARAM lparam);

    static TrackingManager* instance_;

    HWINEVENTHOOK caret_hook_{};
    HWINEVENTHOOK focus_hook_{};
    HWINEVENTHOOK text_selection_hook_{};
    HHOOK mouse_hook_{};
    DWORD last_mouse_hook_tick_{0};

    CaretCallback caret_callback_;
    MouseCallback mouse_callback_;
    FocusCallback focus_callback_;
    WheelCallback wheel_callback_;
    ClickCallback click_callback_;

    TrackingMode mode_{TrackingMode::Auto};
    ULONGLONG follow_caret_until_{0};
    InputOrigin input_origin_;
    HWND last_focus_root_{};

    HWND notify_window_{};
    std::shared_ptr<WorkerShared> worker_shared_;
    std::thread worker_;
    ULONGLONG worker_started_tick_{0};

    bool has_caret_{false};
    POINT last_caret_point_{};
};

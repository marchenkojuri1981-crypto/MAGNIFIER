#pragma once

#include <memory>
#include <string>
#include <vector>
#include <optional>
#include <windows.h>
#include "magnifier_window.h"
#include "monitor_manager.h"

class Config;
class MonitorManager;
class CaptureEngine;
class MagnifierWindow;
class TrackingManager;
class InputManager;
class HotkeyManager;
class TrayIcon;
class SettingsDialog;
enum class HotkeyAction;
enum class TrackingMode;
struct FloatPoint {
    float x;
    float y;
};

struct FloatRect {
    float left;
    float top;
    float right;
    float bottom;
};

class App {
public:
    App();
    ~App();

    int Run();

private:
    bool Initialize();
    void Shutdown();
    void ParseCommandLine();
    bool InitializeComponents();

    // Включает лупу: выбирает мониторы, начинает захват, показывает окно. При неудаче лупа
    // остаётся «включённой, но ждущей»: попытка повторяется из Update(), пока не получится.
    // announce: показать плашку с часами (при запуске и ручном включении, но не при тихом
    // восстановлении).
    bool TryStartMagnifier(bool announce);
    void StopMagnifier();
    void ReportStartFailure(const std::wstring& reason);
    void NotifyWaiting();
    bool SelectMonitors(std::wstring& failure);
    bool ConfigureForCurrentMonitors();

    void Update();
    void RenderFrame(ULONGLONG now);
    bool RecoverCapture(ULONGLONG now);
    // Очередная попытка возобновить захват экрана не удалась.
    void CaptureAttemptFailed(ULONGLONG now);
    void ReportPointerSource();
    void CheckEndKeyReleased(ULONGLONG now);
    void RetryTrayIcon(ULONGLONG now);
    void UpdateViewState();
    void NoteMouseMoved(const POINT& pt);
    void PollMousePosition();
    void ApplyCursorBlocking();
    void ReleaseCursorBlocking();
    void HandleTrayMessage(WPARAM wparam, LPARAM lparam);
    void ShowTrayMenuAt(const POINT& screen_point);
    void CycleTrackingMode();
    void SetTrackingMode(TrackingMode mode);
    void ChangeZoom(float delta);
    void UpdateTray();
    void CheckKeyboardLayout();
    std::wstring LayoutCodeFromHKL(HKL layout) const;
    void ToggleInvertColors();
    void ShowCurrentTimeBadge();
    void ForceRestart();
    void RestartApplication(bool automatic);
    void MarkUserActivity();
    void CheckInactivity(ULONGLONG now);
    void CheckHooksHealth(ULONGLONG now);
    void FlushDeferredWork(ULONGLONG now);
    void SaveConfigNow();
    void FlushConfig();
    void ProcessDisplayChange(ULONGLONG now);
    // Экран сейчас недоступен программам: экран блокировки, запрос UAC, сон.
    bool ScreenUnavailable(ULONGLONG now);
    void UpdateStatusOverlay();
    void ShowStatusMessage(const std::wstring& text, ULONGLONG duration_ms);
    void QueueStatusMessage(const std::wstring& text, ULONGLONG duration_ms);
    void ShowVersionThenTimeOnStartup();
    std::optional<FloatPoint> ScreenToSource(const POINT& pt) const;
    FloatPoint SourceFromScreen(const POINT& pt) const;
    bool CurrentViewSize(float& width, float& height) const;
    bool ViewAlreadyInside(const RECT& rect) const;
    bool PointerOnFocus(const RECT& rect) const;
    void OnMouseLeftClick(const POINT& pt);
    // Возвращает true, если нажатие нужно скрыть от остальных программ.
    bool OnKeyEvent(WPARAM msg, DWORD vk);
    void ApplyClickMovementLimit(float& x, float& y, ULONGLONG now);
    void RestorePreviousCenter();
    void ClearCenterHistory();
    void CenterOnCaretNow(bool ignore_tracking_mode = false);
    bool FollowsCaret() const;
    void SnapCenterTo(float x, float y, ULONGLONG now, bool ignore_click_limit = false);
    void EnforceMagnifierMonitorExclusivity();
    void EnsureMagnifierTopmost();
    void RequestExit();
    // Какая из программ с особыми правилами сейчас активна (набор флагов ForegroundApp).
    unsigned ForegroundAppFlags() const;
    std::optional<RECT> ForegroundWindowRectIf(unsigned flags) const;
    bool IsPuttyProcess() const;
    bool IsMessengerProcess() const;
    bool IsWhatsAppProcess() const;
    bool IsTelegramProcess() const;
    bool ShouldForceCaretOnKey(DWORD vk) const;
    void OnDisplayConfigurationChanged();
    void OnSystemSuspend();
    void OnSystemResume();
    void OnSessionChange(WPARAM reason);

    bool RegisterMessageWindow();
    static LRESULT CALLBACK MessageWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    void OnHotkey(int id);
    void OnSettingsRequested();
    void ToggleMagnifier();

    HWND message_window_{};
    HINSTANCE instance_{};
    UINT taskbar_created_message_{0};
    bool session_notifications_{false};

    std::unique_ptr<Config> config_;
    std::unique_ptr<MonitorManager> monitors_;
    std::unique_ptr<CaptureEngine> capture_;
    std::unique_ptr<MagnifierWindow> magnifier_;
    std::unique_ptr<TrackingManager> tracking_;
    std::unique_ptr<InputManager> input_;
    std::unique_ptr<HotkeyManager> hotkeys_;
    std::unique_ptr<TrayIcon> tray_;
    std::unique_ptr<SettingsDialog> settings_;
    HMENU tray_menu_{};
    bool tray_menu_open_{false};
    ULONGLONG tray_menu_closed_tick_{0};
    ULONGLONG next_tray_attempt_tick_{0};
    ULONGLONG tray_retry_delay_ms_{0};
    bool settings_open_{false};

    // magnifier_enabled_ — чего хочет пользователь (Ctrl+Alt+M, меню значка).
    // magnifier_active_ — лупа действительно работает: окно показано, захват настроен.
    // Включённая, но не работающая лупа ждёт монитор или доступ к экрану и запускается сама.
    bool magnifier_enabled_{false};
    bool magnifier_active_{false};
    bool ready_{false};
    ULONGLONG next_start_attempt_tick_{0};
    int start_failures_{0};
    std::wstring start_failure_;
    // Программу запустила её же прежняя копия (плановый перезапуск): стартуем незаметно
    // и с того же места на экране.
    bool quiet_start_{false};
    // То же, но не сбрасывается после запуска: такая копия не повторяет в журнале то, что уже
    // записала прежняя.
    bool launched_quietly_{false};
    std::optional<FloatPoint> restore_center_;

    // Выбранные мониторы хранятся копиями: список мониторов может поменяться в любой момент.
    bool monitors_selected_{false};
    MonitorInfo source_monitor_{};
    MonitorInfo magnifier_monitor_{};
    ULONGLONG display_change_tick_{0};
    bool suspended_{false};
    ULONGLONG suspend_tick_{0};
    ULONGLONG last_resume_tick_{0};
    ULONGLONG desktop_check_tick_{0};
    bool desktop_accessible_{true};

    ULONGLONG capture_retry_tick_{0};
    int capture_failures_{0};
    bool capture_waits_for_screen_{false};
    // Захват возобновлён, но ни одного кадра ещё не дал: удалось ли возобновление, неизвестно.
    bool capture_unconfirmed_{false};
    // Сколько раз подряд пришлось собирать лупу заново из-за захвата, так и не дождавшись кадра.
    int capture_restart_streak_{0};

    ViewState view_state_{};
    ViewState presented_view_{};
    bool has_presented_{false};
    POINT mouse_position_{};
    POINT caret_position_{};
    RECT focus_rect_{};
    // Фокус сменился из-за действий мышью — либо сменился внутри окна, которое не помещается
    // на экране лупы и в котором вид уже находится. В режиме Auto вид за таким фокусом не идёт.
    bool focus_by_mouse_{false};
    bool focus_in_view_{false};
    // Фокус получил элемент под указателем мыши, пока активно окно программы, запущенной от
    // имени администратора: щелчков там лупа не видит, и это, скорее всего, был щелчок.
    bool focus_under_pointer_{false};
    // После последней смены фокуса сообщили о каретке; двигалась мышь. Тогда вид отдан им.
    bool caret_since_focus_{false};
    bool mouse_since_focus_{false};

    float zoom_{2.0f};
    float pointer_scale_{1.0f};
    PointerSource reported_pointer_source_{PointerSource::None};
    int pointer_reports_{0};
    TrackingMode tracking_mode_{};
    ULONGLONG last_caret_tick_{0};
    ULONGLONG last_caret_target_tick_{0};
    ULONGLONG last_mouse_tick_{0};
    ULONGLONG last_focus_tick_{0};
    // Нажата клавиша, по которой вид обязан встать на каретку (WhatsApp, Telegram, PuTTY).
    // До этого момента каждое сообщение о положении каретки сразу ставит вид на неё.
    ULONGLONG forced_center_deadline_{0};

    bool cursor_block_enabled_{true};
    bool cursor_clip_applied_{false};
    ULONGLONG cursor_bypass_until_{0};
    bool bypass_active_{false};
    float current_center_x_{0.0f};
    float current_center_y_{0.0f};
    bool has_center_{false};
    float previous_center_x_{0.0f};
    float previous_center_y_{0.0f};
    bool has_previous_center_{false};
    ULONGLONG previous_center_saved_tick_{0};
    float dead_zone_pixels_{16.0f};
    float smoothing_factor_{0.45f};
    ULONGLONG control_press_tick_{0};
    bool control_down_{false};
    HKL last_keyboard_layout_{nullptr};
    bool invert_colors_{false};
    ULONGLONG last_user_activity_tick_{0};
    bool restart_pending_{false};
    ULONGLONG restart_deadline_tick_{0};
    ULONGLONG next_hook_check_tick_{0};
    ULONGLONG last_hook_reinstall_tick_{0};
    ULONGLONG next_window_sweep_tick_{0};
    // Отложенная работа: её нельзя делать внутри перехватчика мыши (диск, значок в трее).
    bool config_dirty_{false};
    ULONGLONG config_dirty_tick_{0};
    bool zoom_feedback_pending_{false};
    std::wstring status_overlay_text_;
    bool status_overlay_dirty_{true};
    std::optional<std::wstring> pending_status_message_;
    ULONGLONG pending_status_duration_{0};
    // Sequencing for status badges
    ULONGLONG status_overlay_end_tick_{0};
    std::optional<std::wstring> queued_status_message_;
    ULONGLONG queued_status_duration_{0};
    POINT last_click_position_{};
    ULONGLONG last_click_tick_{0};
    bool has_last_click_{false};
    bool click_lock_active_{false};
    std::optional<FloatPoint> last_click_source_;
    bool messenger_zone_active_{false};
    FloatRect messenger_zone_source_{};
    POINT messenger_anchor_{};
    bool end_key_down_{false};
    int end_release_checks_{0};
    bool end_alignment_active_{false};
    ULONGLONG end_press_tick_{0};
    ULONGLONG end_ignore_inputs_until_{0};
    bool has_putty_anchor_{false};
    FloatPoint putty_anchor_source_{};

    // Ответ ForegroundAppFlags() запоминается ненадолго: он нужен при каждом нажатии клавиши.
    mutable HWND app_flags_window_{};
    mutable ULONGLONG app_flags_tick_{0};
    mutable unsigned app_flags_{0};
};

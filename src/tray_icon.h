#pragma once

#include <windows.h>
#include <shellapi.h>
#include <string>

class TrayIcon {
public:
    // Номер значка и сообщение, которым Windows сообщает о щелчках по нему.
    static constexpr UINT kIconId = 1;
    static constexpr UINT kCallbackMessage = WM_APP + 1;

    TrayIcon();
    ~TrayIcon();

    bool Create(HWND hwnd);
    // Значок сейчас есть в области уведомлений.
    bool Created() const { return created_; }
    // После перезапуска Проводника значок пропадает — его нужно добавить заново.
    bool Recreate();
    void Destroy();
    void ShowNotification(const std::wstring& title, const std::wstring& message);
    void SetTooltip(const std::wstring& text);

private:
    NOTIFYICONDATAW nid_{};
    HWND hwnd_{};
    bool created_{false};
    std::wstring tooltip_{L"Electronic Magnifier"};
};

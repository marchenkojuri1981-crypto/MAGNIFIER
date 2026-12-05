#include "tray_icon.h"

#include "resource.h"

TrayIcon::TrayIcon() = default;
TrayIcon::~TrayIcon() {
    Destroy();
}

bool TrayIcon::Create(HWND hwnd) {
    hwnd_ = hwnd;

    nid_ = {};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd;
    nid_.uID = kIconId;
    // NIF_SHOWTIP: значок работает в «версии 4», а в ней без этого флага подсказка не показывается.
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid_.uCallbackMessage = kCallbackMessage;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    HICON icon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
    if (!icon) {
        icon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    nid_.hIcon = icon;
    lstrcpynW(nid_.szTip, tooltip_.c_str(), ARRAYSIZE(nid_.szTip));

    created_ = Shell_NotifyIconW(NIM_ADD, &nid_) == TRUE;
    if (!created_) {
        // Занятый Проводник (например, сразу после входа в систему) может не успеть ответить,
        // хотя значок на самом деле добавил. Тогда изменение значка проходит — значит, он есть.
        created_ = Shell_NotifyIconW(NIM_MODIFY, &nid_) == TRUE;
    }
    if (created_) {
        nid_.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid_);
    }
    return created_;
}

bool TrayIcon::Recreate() {
    if (!hwnd_) {
        return false;
    }
    if (created_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        created_ = false;
    }
    return Create(hwnd_);
}

void TrayIcon::Destroy() {
    if (created_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        created_ = false;
    }
}

void TrayIcon::ShowNotification(const std::wstring& title, const std::wstring& message) {
    if (!created_) {
        return;
    }
    // Подсказку передаём заново вместе с сообщением: иначе в «версии 4» значок может
    // остаться без неё.
    nid_.uFlags = NIF_INFO | NIF_TIP | NIF_SHOWTIP;
    lstrcpynW(nid_.szTip, tooltip_.c_str(), ARRAYSIZE(nid_.szTip));
    lstrcpynW(nid_.szInfoTitle, title.c_str(), ARRAYSIZE(nid_.szInfoTitle));
    lstrcpynW(nid_.szInfo, message.c_str(), ARRAYSIZE(nid_.szInfo));
    nid_.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void TrayIcon::SetTooltip(const std::wstring& text) {
    if (text == tooltip_) {
        return; // Проводник лишний раз не беспокоим: это вызов в другой процесс
    }
    tooltip_ = text;
    if (!created_) {
        return;
    }
    nid_.uFlags = NIF_TIP | NIF_SHOWTIP;
    lstrcpynW(nid_.szTip, tooltip_.c_str(), ARRAYSIZE(nid_.szTip));
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

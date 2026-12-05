#include "input_manager.h"

#include "logger.h"

InputManager* InputManager::instance_ = nullptr;

InputManager::InputManager() = default;
InputManager::~InputManager() {
    Stop();
}

void InputManager::Start() {
    instance_ = this;
    last_hook_tick_ = GetTickCount();
    keyboard_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &InputManager::KeyboardProc, nullptr, 0);
    if (!keyboard_hook_) {
        Logger::Failure(L"Не удалось установить перехват клавиатуры", static_cast<long>(GetLastError()));
    }
}

void InputManager::Stop() {
    if (keyboard_hook_) {
        UnhookWindowsHookEx(keyboard_hook_);
        keyboard_hook_ = nullptr;
    }
    if (instance_ == this) {
        instance_ = nullptr;
    }
}

void InputManager::Reinstall() {
    if (keyboard_hook_) {
        UnhookWindowsHookEx(keyboard_hook_);
        keyboard_hook_ = nullptr;
    }
    keyboard_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &InputManager::KeyboardProc, nullptr, 0);
    last_hook_tick_ = GetTickCount();
}

LRESULT CALLBACK InputManager::KeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0 && instance_) {
        instance_->last_hook_tick_ = GetTickCount();
        if (instance_->key_callback_ && instance_->key_callback_(wparam, lparam)) {
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

#pragma once

#include <functional>
#include <windows.h>

using KeyCallback = std::function<bool(WPARAM, LPARAM)>;

class InputManager {
public:
    InputManager();
    ~InputManager();

    void Start();
    void Stop();

    void SetKeyCallback(KeyCallback cb) { key_callback_ = std::move(cb); }

    // Windows молча снимает перехват клавиатуры, если поток однажды слишком долго не отвечал.
    // По этим двум функциям приложение замечает это и ставит перехват заново.
    DWORD LastHookTick() const { return last_hook_tick_; }
    void Reinstall();

private:
    static LRESULT CALLBACK KeyboardProc(int code, WPARAM wparam, LPARAM lparam);

    static InputManager* instance_;
    HHOOK keyboard_hook_{};
    DWORD last_hook_tick_{0};
    KeyCallback key_callback_;
};

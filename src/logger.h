#pragma once

#include <string>

// Журнал работы: %APPDATA%\ElectronicMagnifier\magnifier.log (и вывод в отладчик).
// Писать сюда нужно только о смене состояния (запуск, остановка, ошибка, восстановление),
// а не о каждом кадре. Одинаковые сообщения, идущие подряд, сворачиваются: сначала до одного
// в минуту, затем всё реже.
class Logger {
public:
    static void Info(const std::wstring& message);
    static void Error(const std::wstring& message);
    // Ошибка вызова Windows вместе с её кодом (HRESULT или GetLastError).
    static void Failure(const std::wstring& what, long code);
    static std::wstring FilePath();
};

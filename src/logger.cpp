#include "logger.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

namespace {

// Одинаковое сообщение пишется не чаще раза в минуту, а если оно продолжает повторяться —
// всё реже, вплоть до раза в час. После десяти минут тишины счёт начинается заново.
constexpr ULONGLONG kRepeatWindowMs = 60000;
constexpr ULONGLONG kMaxRepeatWindowMs = 3600000;
constexpr ULONGLONG kQuietResetMs = 600000;
constexpr LONGLONG kMaxLogBytes = 512 * 1024;
constexpr size_t kRecentLimit = 24;

struct RecentMessage {
    std::wstring text;
    ULONGLONG tick{0};       // когда сообщение последний раз записано
    ULONGLONG last_seen{0};  // когда оно последний раз встретилось
    ULONGLONG window{kRepeatWindowMs};
    unsigned suppressed{0};
};

std::mutex g_mutex;
std::vector<RecentMessage> g_recent;
std::wstring g_path;
bool g_path_resolved = false;

const std::wstring& ResolvePath() {
    if (!g_path_resolved) {
        g_path_resolved = true;
        wchar_t appdata[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata)) && appdata[0] != L'\0') {
            std::wstring directory = std::wstring(appdata) + L"\\ElectronicMagnifier";
            CreateDirectoryW(directory.c_str(), nullptr);
            g_path = directory + L"\\magnifier.log";
        }
    }
    return g_path;
}

HANDLE OpenForAppend(const std::wstring& path) {
    return CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void AppendToFile(const std::wstring& line) {
    const std::wstring& path = ResolvePath();
    if (path.empty()) {
        return;
    }

    HANDLE file = OpenForAppend(path);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > kMaxLogBytes) {
        // Файл не должен расти бесконечно: старую часть оставляем рядом под именем .old.
        CloseHandle(file);
        const std::wstring old_path = path + L".old";
        MoveFileExW(path.c_str(), old_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        file = OpenForAppend(path);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
        size.QuadPart = 0;
        GetFileSizeEx(file, &size);
    }

    DWORD written = 0;
    if (size.QuadPart == 0) {
        // Метка UTF-8, чтобы Блокнот показывал русский текст правильно.
        const unsigned char bom[] = {0xEF, 0xBB, 0xBF};
        WriteFile(file, bom, sizeof(bom), &written, nullptr);
    }

    const int length = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
    if (length > 0) {
        std::string utf8(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), utf8.data(), length, nullptr, nullptr);
        WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
    CloseHandle(file);
}

void Output(const wchar_t* prefix, const std::wstring& message) {
    std::lock_guard<std::mutex> lock(g_mutex);

    const ULONGLONG now = GetTickCount64();
    unsigned repeats = 0;
    bool known = false;
    for (auto& recent : g_recent) {
        if (recent.text == message) {
            known = true;
            const bool new_episode = now - recent.last_seen > kQuietResetMs;
            recent.last_seen = now;
            if (new_episode) {
                recent.window = kRepeatWindowMs;
            } else if (now - recent.tick < recent.window) {
                ++recent.suppressed;
                return;
            } else {
                recent.window = std::min(recent.window * 4, kMaxRepeatWindowMs);
            }
            repeats = recent.suppressed;
            recent.suppressed = 0;
            recent.tick = now;
            break;
        }
    }
    if (!known) {
        if (g_recent.size() >= kRecentLimit) {
            g_recent.erase(g_recent.begin());
        }
        RecentMessage entry;
        entry.text = message;
        entry.tick = now;
        entry.last_seen = now;
        g_recent.push_back(std::move(entry));
    }

    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t stamp[40]{};
    std::swprintf(stamp, sizeof(stamp) / sizeof(stamp[0]), L"%04u-%02u-%02u %02u:%02u:%02u.%03u",
        static_cast<unsigned>(time.wYear), static_cast<unsigned>(time.wMonth), static_cast<unsigned>(time.wDay),
        static_cast<unsigned>(time.wHour), static_cast<unsigned>(time.wMinute), static_cast<unsigned>(time.wSecond),
        static_cast<unsigned>(time.wMilliseconds));

    std::wstring line = stamp;
    line += L" ";
    line += prefix;
    line += L" ";
    line += message;
    if (repeats > 0) {
        line += L" (до этого повторилось ещё " + std::to_wstring(repeats) + L" раз)";
    }
    line += L"\r\n";

    OutputDebugStringW(line.c_str());
    AppendToFile(line);
}

} // namespace

void Logger::Info(const std::wstring& message) {
    Output(L"[INFO] ", message);
}

void Logger::Error(const std::wstring& message) {
    Output(L"[ERROR]", message);
}

void Logger::Failure(const std::wstring& what, long code) {
    wchar_t buffer[32]{};
    std::swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L" (код 0x%08lX)", static_cast<unsigned long>(code));
    Output(L"[ERROR]", what + buffer);
}

std::wstring Logger::FilePath() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return ResolvePath();
}

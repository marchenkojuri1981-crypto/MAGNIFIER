#include "input_reach.h"

#include <windows.h>

namespace {

// Уровень прав процесса, как его понимает Windows («уровень целостности»): 0x2000 — обычная
// программа, 0x3000 — запущенная от имени администратора, 0x4000 — системная.
bool IntegrityLevel(HANDLE process, DWORD& level) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) {
        return false;
    }
    // Ответ — заголовок и сразу за ним сам идентификатор; места с запасом.
    union {
        TOKEN_MANDATORY_LABEL label;
        BYTE bytes[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    } buffer{};
    DWORD size = 0;
    const bool read = GetTokenInformation(token, TokenIntegrityLevel, &buffer, sizeof(buffer), &size) != FALSE;
    const DWORD error = GetLastError();
    CloseHandle(token);
    if (!read) {
        SetLastError(error);
        return false;
    }

    const PSID sid = buffer.label.Label.Sid;
    if (!sid || !IsValidSid(sid)) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }
    const UCHAR count = *GetSidSubAuthorityCount(sid);
    if (count == 0) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }
    level = *GetSidSubAuthority(sid, static_cast<DWORD>(count) - 1);
    return true;
}

DWORD OwnIntegrityLevel() {
    static const DWORD own = [] {
        DWORD level = SECURITY_MANDATORY_MEDIUM_RID;
        IntegrityLevel(GetCurrentProcess(), level);
        return level;
    }();
    return own;
}

} // namespace

bool ForegroundAboveUs() {
    const HWND foreground = GetForegroundWindow();
    if (!foreground) {
        return false;
    }
    DWORD process_id = 0;
    GetWindowThreadProcessId(foreground, &process_id);
    if (process_id == 0 || process_id == GetCurrentProcessId()) {
        return false;
    }

    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (!process) {
        // Отказ в доступе — тоже ответ: программа закрыта от нас, значит, прав у неё больше.
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD level = 0;
    const bool known = IntegrityLevel(process, level);
    const DWORD error = GetLastError();
    CloseHandle(process);
    if (!known) {
        return error == ERROR_ACCESS_DENIED;
    }
    return level > OwnIntegrityLevel();
}

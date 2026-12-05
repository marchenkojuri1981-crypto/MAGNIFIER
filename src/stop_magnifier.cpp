#include <algorithm>
#include <cwctype>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>
#include <windows.h>
#include <tlhelp32.h>

namespace {

std::wstring ToLower(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

bool IsMagnifierProcessName(const std::wstring& image_name) {
    if (image_name.empty()) {
        return false;
    }
    static constexpr std::wstring_view kPrefix = L"electronicmagnifier";
    static constexpr std::wstring_view kSuffix = L".exe";

    std::wstring lowered = ToLower(image_name);
    if (!lowered.ends_with(kSuffix)) {
        return false;
    }
    return lowered.rfind(kPrefix, 0) == 0;
}

std::vector<DWORD> EnumerateTargetProcesses() {
    std::vector<DWORD> result;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return result;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (IsMagnifierProcessName(entry.szExeFile)) {
                result.push_back(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return result;
}

bool TerminateProcessById(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (!process) {
        return false;
    }

    bool terminated = false;
    if (TerminateProcess(process, 0)) {
        WaitForSingleObject(process, 3000);
        terminated = true;
    }

    CloseHandle(process);
    return terminated;
}

} // namespace

int main() {
    const auto targets = EnumerateTargetProcesses();
    if (targets.empty()) {
        std::wcout << L"No running ElectronicMagnifier processes were found.\n";
        return 0;
    }

    bool success = true;
    for (DWORD pid : targets) {
        if (TerminateProcessById(pid)) {
            std::wcout << L"Terminated ElectronicMagnifier process with PID " << pid << L".\n";
        } else {
            std::wcerr << L"Failed to terminate ElectronicMagnifier process with PID " << pid << L".\n";
            success = false;
        }
    }

    return success ? 0 : 1;
}

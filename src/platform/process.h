#pragma once
#ifdef _WIN32
#include "platform/windows_compat.h"
#include <conio.h>
#include <string>
#include <vector>

// Quote one argument according to the Windows C runtime command-line rules.
inline std::string torch_quote_arg(const std::string& arg) {
    std::string result = "\"";
    size_t slashes = 0;
    for (char c : arg) {
        if (c == '\\') { ++slashes; continue; }
        if (c == '"') result.append(slashes * 2 + 1, '\\');
        else result.append(slashes, '\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, '\\');
    return result + '"';
}
inline int torch_spawn(const std::vector<std::string>& args, bool wait) {
    if (args.empty()) return -1;
    std::string command;
    for (const auto& arg : args) {
        if (!command.empty()) command += ' ';
        command += torch_quote_arg(arg);
    }
    STARTUPINFOA startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &startup, &process)) return -1;
    CloseHandle(process.hThread);
    if (!wait) { CloseHandle(process.hProcess); return 0; }
    DWORD code = 1;
    if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0)
        GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}
inline int torch_read_stdin() {
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (input == INVALID_HANDLE_VALUE || input == nullptr) return EOF;
    if (GetFileType(input) == FILE_TYPE_PIPE) {
        DWORD available = 0;
        if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr) || !available) return EOF;
        char c;
        DWORD read = 0;
        return ReadFile(input, &c, 1, &read, nullptr) && read == 1 ? static_cast<unsigned char>(c) : EOF;
    }
    if (GetFileType(input) == FILE_TYPE_CHAR && _isatty(0)) {
        if (!_kbhit()) return EOF;
        return _getch();
    }
    return getchar();
}
#endif

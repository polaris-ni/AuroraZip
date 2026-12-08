#include "credentials.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

namespace {

constexpr std::size_t kPasswordFileLimit = 64 * 1024;

void wipe(std::string &text) {
    if (!text.empty()) {
        az::crypto::secure_wipe(text.data(), text.size());
    }
}

auto from_text(std::string_view text, std::shared_ptr<az::SecureBuffer> &out) -> bool {
    try {
        out = std::make_shared<az::SecureBuffer>(text);
        return true;
    } catch (const std::bad_alloc &) {
        return false;
    }
}

#ifdef _WIN32
auto prompt_console(std::wstring &wide) -> bool {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (input == INVALID_HANDLE_VALUE || GetConsoleMode(input, &mode) == 0) {
        return false;
    }
    const DWORD quiet = mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT);
    SetConsoleMode(input, quiet);
    wide.clear();
    bool ok = true;
    for (;;) {
        wchar_t ch = 0;
        DWORD read = 0;
        if (ReadConsoleW(input, &ch, 1, &read, nullptr) == 0 || read == 0) {
            ok = false;
            break;
        }
        if (ch == L'\r' || ch == L'\n') {
            break;
        }
        if (ch == L'\b') {
            if (!wide.empty()) {
                wide.pop_back();
            }
            continue;
        }
        wide.push_back(ch);
    }
    SetConsoleMode(input, mode);
    std::fputc('\n', stderr);
    return ok;
}

auto wide_to_utf8(const std::wstring &wide) -> std::string {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                           nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string text(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), text.data(), needed, nullptr, nullptr);
    return text;
}
#endif

}  // namespace

auto az::cli::load_password_file(const std::string &path, std::shared_ptr<SecureBuffer> &out, std::string &error)
    -> bool {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        error = "cannot read password file '" + path + "': " + ec.message();
        return false;
    }
    if (size > kPasswordFileLimit) {
        error = "password file is larger than 64 KiB";
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot open password file '" + path + "'";
        return false;
    }
    std::string text;
    text.resize(static_cast<std::size_t>(size));
    if (!text.empty()) {
        input.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (!input) {
            error = "cannot read password file '" + path + "'";
            wipe(text);
            return false;
        }
    }
    if (!text.empty() && text.back() == '\n') {
        text.pop_back();
        if (!text.empty() && text.back() == '\r') {
            text.pop_back();
        }
    }
    const bool ok = from_text(text, out);
    wipe(text);
    if (!ok) {
        error = "cannot allocate a password buffer";
    }
    return ok;
}

auto az::cli::prompt_password(std::shared_ptr<SecureBuffer> &out, std::string &error) -> bool {
    std::fputs("Password: ", stderr);
#ifdef _WIN32
    std::wstring wide;
    if (prompt_console(wide)) {
        std::string text = wide_to_utf8(wide);
        const bool ok = from_text(text, out);
        wipe(text);
        if (!ok) {
            error = "cannot allocate a password buffer";
        }
        return ok;
    }
#else
    termios old{};
    const bool tty = isatty(STDIN_FILENO) != 0 && tcgetattr(STDIN_FILENO, &old) == 0;
    termios quiet = old;
    if (tty) {
        quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
    }
#endif
    std::string text;
    const bool read = static_cast<bool>(std::getline(std::cin, text));
#ifndef _WIN32
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old);
        std::fputc('\n', stderr);
    }
#endif
    if (!read) {
        error = "cannot read a password from stdin";
        return false;
    }
    const bool ok = from_text(text, out);
    wipe(text);
    if (!ok) {
        error = "cannot allocate a password buffer";
    }
    return ok;
}

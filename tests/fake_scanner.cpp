/// @file tests/fake_scanner.cpp
/// @brief Deterministic stand-in for MpCmdRun.exe in utest_scan.
///
/// The verdict is encoded in the first byte of the scanned file so the test can drive
/// every branch (clean/threat/failure/timeout) without a real antivirus installation:
/// `C` = exit 0, `T` = exit 2, `F` = exit 3, `H` = hang until the harness kills us.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

int main(int argc, char **argv) {
    std::string file;
    for (int index = 1; index + 1 < argc; ++index) {
        if (std::strcmp(argv[index], "-File") == 0) {
            file = argv[index + 1];
            break;
        }
    }
    if (file.empty()) {
        return 3;
    }
    std::FILE *handle = std::fopen(file.c_str(), "rb");
    if (handle == nullptr) {
        return 3;
    }
    const int first = std::fgetc(handle);
    std::fclose(handle);
    switch (first) {
    case 'C':
        return 0;
    case 'T':
        return 2;
    case 'H':
        std::this_thread::sleep_for(std::chrono::seconds(30));
        return 0;
    default:
        return 3;
    }
}

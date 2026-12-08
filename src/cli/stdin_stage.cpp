#include "stdin_stage.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

auto process_id() -> long {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(getpid());
#endif
}

}  // namespace

az::cli::StagedStdin::~StagedStdin() {
    if (!path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
}

auto az::cli::StagedStdin::stage(std::string &error) -> bool {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        error = "cannot locate the temporary directory";
        return false;
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = (dir / ("aurorazip-stdin-" + std::to_string(process_id()) + "-" + std::to_string(stamp) + ".tmp")).string();

    std::ofstream output(path_, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "cannot create a temporary file for stdin";
        path_.clear();
        return false;
    }
    char buffer[64 * 1024];
    while (std::cin) {
        std::cin.read(buffer, sizeof(buffer));
        const std::streamsize got = std::cin.gcount();
        if (got <= 0) {
            break;
        }
        output.write(buffer, got);
        if (!output) {
            error = "cannot write the stdin stream to a temporary file";
            break;
        }
    }
    if (error.empty() && !std::cin.eof()) {
        error = "cannot read the stdin stream";
    }
    output.close();
    if (!error.empty()) {
        std::filesystem::remove(path_, ec);
        path_.clear();
        return false;
    }
    return true;
}

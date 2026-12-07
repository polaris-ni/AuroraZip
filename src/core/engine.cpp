/// @file src/core/engine.cpp
/// @brief Engine bootstrap.

#include "az/engine.h"

#include <mutex>
#include <string>

#include "az/codec/codec.h"
#include "az/format/registry.h"

namespace az {
namespace {

std::once_flag g_init_once;

}  // namespace

void engine_init() {
    std::call_once(g_init_once, [] {
        codec::register_builtins();    // product code: store (and future first-party codecs)
        codec::register_thirdparty();  // battle-tested libs: deflate/bzip2/zstd/lz4 when linked
        codec::register_lzma();        // 7z SDK LZMA1 single stream (TASK.md T1.3) when linked
        format::register_builtin_containers();  // container factories as they land (TASK.md T1.3+)
    });
}

auto engine_codecs() -> std::string {
    engine_init();
    std::string out;
    for (const auto &name : codec::Registry::instance().names()) {
        if (!out.empty()) {
            out += ", ";
        }
        out += name;
    }
    return out;
}

}  // namespace az

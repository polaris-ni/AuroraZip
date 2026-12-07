/// @file src/core/format/deb.cpp
/// @brief Debian package reader: an `ar` archive presented under the `deb` row (TASK.md T1.6).
///
/// A `.deb` is a GNU/SysV `ar` archive with three members: `debian-binary`,
/// `control.tar.*` and `data.tar.*`. The listing is exactly those members, with their sizes,
/// timestamps and modes, and the member bytes are handed out untransformed -- the tar inside
/// is the caller's next step, the same way 7-Zip and libarchive present a `.deb`.
///
/// The parser itself lives in `ar.cpp` (GNU `//` tables, BSD `#1/` names, symbol-table skip)
/// and both rows share it; this file only supplies the `deb` identity, so metadata says
/// `deb` while the bytes are read by one implementation. Because `ar` magic alone is
/// ambiguous with a static library, `probe()` maps `.deb` by extension and lets `ar.cpp`
/// serve everything else with an `ar` signature.

#include <utility>

#include "az/format/registry.h"
#include "az/logger.h"

#include "ar_records.h"

namespace az::format::deb {

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(
            Format::Deb, [](const OpenOptions &options) { return ar::open_archive(options, Format::Deb); });
        !reg) {
        log::error(log::Channel::Format, "deb reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::deb

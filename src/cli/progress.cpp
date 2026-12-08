#include "progress.h"

#include <cstdio>

#include "az/events.h"
#include "az/logger.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

constexpr int kBarWidth = 24;

}  // namespace

auto az::cli::stderr_is_terminal() -> bool {
#ifdef _WIN32
    return _isatty(_fileno(stderr)) != 0;
#else
    return isatty(STDERR_FILENO) != 0;
#endif
}

az::cli::ProgressReporter::ProgressReporter(bool bar, bool log_events) : bar_(bar), log_events_(log_events) {}

void az::cli::ProgressReporter::on_event(const az_event_info *event, void *user) {
    if (event == nullptr || user == nullptr) {
        return;
    }
    static_cast<ProgressReporter *>(user)->handle(*event);
}

void az::cli::ProgressReporter::handle(const az_event_info &event) {
    const AzEventKind kind = static_cast<AzEventKind>(event.kind);
    if (log_events_) {
        char line[512] = {};
        std::snprintf(line, sizeof(line), "event kind=%s done=%.0f total=%.0f item=%s message=%s",
                      az::to_slug(kind), event.done, event.total, event.item != nullptr ? event.item : "",
                      event.message != nullptr ? event.message : "");
        log::Logger::instance().write(log::Level::Info, log::Channel::Task, line);
    }
    if (!bar_) {
        return;
    }
    switch (kind) {
        case AzEventKind::Progress:
            paint(event.done, event.total, event.item);
            break;
        case AzEventKind::Finished:
        case AzEventKind::Cancelled:
        case AzEventKind::Error:
            finish();
            break;
        default:
            break;
    }
}

void az::cli::ProgressReporter::paint(double done, double total, const char *item) {
    const auto now = std::chrono::steady_clock::now();
    if (painted_ && now - last_paint_ < std::chrono::milliseconds{100}) {
        return;
    }
    last_paint_ = now;
    painted_ = true;

    int percent = 0;
    if (total > 0.0) {
        const double ratio = done / total;
        percent = static_cast<int>(ratio * 100.0);
        if (percent < 0) {
            percent = 0;
        }
        if (percent > 100) {
            percent = 100;
        }
    }
    const int filled = percent * kBarWidth / 100;
    char bar[kBarWidth + 1] = {};
    for (int i = 0; i < kBarWidth; ++i) {
        bar[i] = i < filled ? '#' : ' ';
    }
    std::fprintf(stderr, "\r  [%s] %3d%%  %.60s", bar, percent, item != nullptr ? item : "");
    std::fflush(stderr);
}

void az::cli::ProgressReporter::finish() {
    if (painted_) {
        std::fputc('\n', stderr);
        std::fflush(stderr);
        painted_ = false;
    }
}

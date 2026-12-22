#include "messages.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <system_error>

namespace alacout::detail {

Messages::Messages(MessageSink sink, bool verbose)
    : sink_(std::move(sink)), verbose_(verbose), owner_(std::this_thread::get_id()) {}

void Messages::report(MessageLevel level, std::string text) {
    if (!sink_) {
        if (level == MessageLevel::info && !verbose_) return;
        const std::scoped_lock lock(mutex_);
        std::FILE* out = (level == MessageLevel::info) ? stdout : stderr;
        const char* prefix = (level == MessageLevel::error) ? "Error: "
                           : (level == MessageLevel::warning) ? "Warning: " : "";
        std::fprintf(out, "%s%s\n", prefix, text.c_str());
        return;
    }
    if (std::this_thread::get_id() == owner_) {
        sink_(level, text);
        return;
    }
    const std::scoped_lock lock(mutex_);
    pending_.emplace_back(level, std::move(text));
}

void Messages::flush() {
    if (!sink_) return;
    std::vector<std::pair<MessageLevel, std::string>> queued;
    {
        const std::scoped_lock lock(mutex_);
        queued.swap(pending_);
    }
    for (const auto& [level, text] : queued) {
        sink_(level, text);
    }
}

void run_parallel(std::size_t count, const Config& cfg,
                  const std::function<void(std::size_t)>& body) {
    if (count == 0) return;
    if (cfg.parallel_for) {
        cfg.parallel_for(count, body);
        return;
    }
    unsigned threads = cfg.max_threads;
    if (threads == 0) threads = std::thread::hardware_concurrency();
    if (threads <= 1 || count <= 1) {
        for (std::size_t i = 0; i < count; ++i) body(i);
        return;
    }
    threads = static_cast<unsigned>(std::min<std::size_t>(threads, count));

    std::atomic<std::size_t> next{0};
    std::mutex exc_mu;
    std::exception_ptr first_exc;
    std::vector<std::thread> workers;
    workers.reserve(threads - 1);

    auto worker = [&]() {
        try {
            while (true) {
                const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= count) break;
                body(i);
            }
        } catch (...) {
            const std::scoped_lock lock(exc_mu);
            if (!first_exc) first_exc = std::current_exception();
        }
    };

    try {
        for (unsigned t = 1; t < threads; ++t) workers.emplace_back(worker);
    } catch (const std::system_error&) { // NOLINT(bugprone-empty-catch)
        // fewer threads than asked for is fine, the calling one always works
    }
    worker();
    for (auto& w : workers) w.join();
    if (first_exc) std::rethrow_exception(first_exc);
}

} // namespace alacout::detail

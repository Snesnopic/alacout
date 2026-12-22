#ifndef ALACOUT_MESSAGES_HPP
#define ALACOUT_MESSAGES_HPP

#include "alacout.hpp"

#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace alacout::detail {

class Messages {
public:
    explicit Messages(MessageSink sink = {}, bool verbose = false);
    Messages(const Messages&) = delete;
    Messages& operator=(const Messages&) = delete;

    void report(MessageLevel level, std::string text);
    void flush();

private:
    MessageSink sink_;
    bool verbose_ = false;
    std::thread::id owner_;
    std::mutex mutex_;
    std::vector<std::pair<MessageLevel, std::string>> pending_;
};

void run_parallel(std::size_t count, const Config& cfg, const std::function<void(std::size_t)>& body);

} // namespace alacout::detail

#endif // ALACOUT_MESSAGES_HPP

#pragma once

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace ieg::testing {

// Captures every log line (the message part, e.g. "event=started ...") of every gateway logger
// at the configured level (info by default; debug lines such as a loss-free summary are not
// seen). The component loggers copy the default logger's sinks when they are first used, so the
// capture must be installed before that: a test file that uses it declares
// `[[maybe_unused]] const bool installed = LogCapture::install();` at namespace scope (static
// initialization, before main()). Installing only adds a sink; levels are unchanged.
class LogCapture
{
public:
    // False if the sink could not be added (then log assertions fail, nothing else).
    static bool install() noexcept
    {
        try {
            static const bool installed = [] {
                spdlog::default_logger()->sinks().push_back(sink());
                return true;
            }();
            return installed;
        } catch (...) {
            return false;
        }
    }

    static void clear() { sink()->clear(); }

    [[nodiscard]] static std::vector<std::string> lines() { return sink()->lines(); }

    [[nodiscard]] static bool contains(std::string_view fragment) { return count(fragment) > 0; }

    [[nodiscard]] static std::size_t count(std::string_view fragment)
    {
        std::size_t found = 0;
        for (const auto& line : lines()) {
            found += line.find(fragment) != std::string::npos ? 1U : 0U;
        }
        return found;
    }

    // Lines containing every fragment.
    [[nodiscard]] static std::vector<std::string>
    matching(std::initializer_list<std::string_view> fragments)
    {
        std::vector<std::string> result;
        for (const auto& line : lines()) {
            bool all = true;
            for (const auto fragment : fragments) {
                all = all && line.find(fragment) != std::string::npos;
            }
            if (all) {
                result.push_back(line);
            }
        }
        return result;
    }

    [[nodiscard]] static bool wait_for(std::string_view fragment, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!contains(fragment)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return true;
    }

private:
    class Sink final : public spdlog::sinks::base_sink<std::mutex>
    {
    public:
        [[nodiscard]] std::vector<std::string> lines()
        {
            const std::lock_guard lock(lines_mutex_);
            return lines_;
        }

        void clear()
        {
            const std::lock_guard lock(lines_mutex_);
            lines_.clear();
        }

    protected:
        void sink_it_(const spdlog::details::log_msg& message) override
        {
            const std::lock_guard lock(lines_mutex_);
            lines_.emplace_back(message.payload.data(), message.payload.size());
        }
        void flush_() override {}

    private:
        std::mutex lines_mutex_;
        std::vector<std::string> lines_;
    };

    static std::shared_ptr<Sink> sink()
    {
        static const auto instance = std::make_shared<Sink>();
        return instance;
    }
};

} // namespace ieg::testing

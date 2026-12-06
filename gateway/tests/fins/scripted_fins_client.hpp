#pragma once

// IFinsClient fake that returns scripted results in order, for retry-policy (and later
// acquisition-source) tests without sockets.

#include "ieg/fins/fins_client.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ieg::fins::testing {

class ScriptedFinsClient final : public IFinsClient
{
public:
    struct Call
    {
        std::uint16_t start{};
        std::size_t count{};

        friend bool operator==(const Call&, const Call&) = default;
    };

    void push_success(std::vector<std::uint16_t> words)
    {
        script_.push_back(Step{.error = std::nullopt, .words = std::move(words)});
    }

    void push_failure(FinsErrorKind kind, std::optional<std::uint16_t> end_code = std::nullopt)
    {
        script_.push_back(Step{.error = FinsError{.kind = kind,
                                                  .end_code = end_code,
                                                  .system_errno = std::nullopt,
                                                  .detail = "scripted"},
                               .words = {}});
    }

    [[nodiscard]] OpenResult open() override
    {
        open_ = true;
        return OpenResult::success(std::monostate{});
    }

    [[nodiscard]] bool is_open() const noexcept override { return open_; }

    [[nodiscard]] DmReadResult read_dm_words(std::uint16_t start,
                                             std::span<std::uint16_t> out) override
    {
        calls_.push_back(Call{.start = start, .count = out.size()});
        if (script_.empty()) {
            return DmReadResult::failure(FinsError{.kind = FinsErrorKind::Timeout,
                                                   .end_code = std::nullopt,
                                                   .system_errno = std::nullopt,
                                                   .detail = "script exhausted"});
        }
        auto step = std::move(script_.front());
        script_.pop_front();
        if (step.error) {
            return DmReadResult::failure(std::move(*step.error));
        }
        if (step.words.size() != out.size()) {
            return DmReadResult::failure(FinsError{.kind = FinsErrorKind::MalformedResponse,
                                                   .end_code = std::nullopt,
                                                   .system_errno = std::nullopt,
                                                   .detail = "scripted word count mismatch"});
        }
        std::ranges::copy(step.words, out.begin());
        ++sid_;
        return DmReadResult::success(DmReadInfo{.start = start,
                                                .count = static_cast<std::uint16_t>(out.size()),
                                                .sid = sid_,
                                                .discarded_datagrams = 0});
    }

    void close() noexcept override { open_ = false; }

    [[nodiscard]] const std::vector<Call>& calls() const noexcept { return calls_; }

private:
    struct Step
    {
        std::optional<FinsError> error;
        std::vector<std::uint16_t> words;
    };

    std::deque<Step> script_;
    std::vector<Call> calls_;
    bool open_{false};
    std::uint8_t sid_{0};
};

} // namespace ieg::fins::testing

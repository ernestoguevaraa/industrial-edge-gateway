// Benchmarks of the SQLite store-and-forward path (docs/MVP3_PERFORMANCE.md). Not a test: built
// only with -DGATEWAY_BUILD_BENCHMARKS=ON, never run by CTest or CI.
//
//   ieg-store-bench <scenario> key=value...
//
// Every measured run prints one JSON object on stdout; bench/run-store-bench.sh runs the standard
// set and bench/report.py aggregates the repetitions. Payloads are generated before the clock
// starts, latencies go to preallocated vectors, nothing is logged inside a measured loop.

#include "ieg/domain/telemetry.hpp"
#include "ieg/mqtt/mqtt_publisher.hpp"
#include "ieg/persistence/message_store.hpp"

#include <MQTTAsync.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using ieg::persistence::MessageId;
using ieg::persistence::MessageStoreOptions;
using ieg::persistence::NewMessage;
using ieg::persistence::OverflowPolicy;
using ieg::persistence::SqliteMessageStore;
using ieg::persistence::StoreTimestamp;
using ieg::persistence::SyncMode;

// ---- Arguments ----------------------------------------------------------------------------------

class Args
{
public:
    Args(int argc, char** argv)
    {
        const std::span<char*> all{argv, static_cast<std::size_t>(argc)};
        for (const std::string_view arg : all.subspan(2)) {
            const auto eq = arg.find('=');
            if (eq == std::string_view::npos) {
                throw std::invalid_argument("expected key=value, got " + std::string{arg});
            }
            values_[std::string{arg.substr(0, eq)}] = std::string{arg.substr(eq + 1)};
        }
    }

    [[nodiscard]] std::string text(const std::string& key, const std::string& fallback = {}) const
    {
        const auto it = values_.find(key);
        return it == values_.end() ? fallback : it->second;
    }

    [[nodiscard]] std::int64_t number(const std::string& key, std::int64_t fallback) const
    {
        const auto it = values_.find(key);
        return it == values_.end() ? fallback : std::stoll(it->second);
    }

    [[nodiscard]] SyncMode sync() const
    {
        return text("sync", "full") == "normal" ? SyncMode::Normal : SyncMode::Full;
    }

private:
    std::map<std::string, std::string> values_;
};

// ---- Messages -----------------------------------------------------------------------------------

constexpr std::array<std::string_view, 2> kAssets{"site01.line01.press01", "site01.line01.oven01"};
constexpr std::array<std::string_view, 5> kTags{"state", "pressure", "cycle_time",
                                                "production_count", "temperature"};

struct Message
{
    std::string topic;
    std::string payload;
};

// Telemetry shaped like the gateway's (topic about 43 bytes, compact JSON payload about 204 bytes
// with the defaults; payload_bytes pads the JSON to a larger size). `value` carries the sequence
// number, so a receiver can check order and completeness.
std::vector<Message> make_messages(std::size_t count, std::string_view prefix,
                                   std::size_t payload_bytes)
{
    std::vector<Message> messages;
    messages.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto asset = kAssets.at(i % kAssets.size());
        const auto tag = kTags.at(i % kTags.size());
        std::string topic = std::format("{}/{}/{}", prefix, asset, tag);
        std::ranges::replace(topic, '.', '/');
        std::string payload =
            std::format(R"({{"asset":"{}","tag":"{}","value":{},"unit":"bar","quality":"GOOD",)"
                        R"("source_timestamp":"2026-11-27T21:01:54.553Z",)"
                        R"("edge_timestamp":"2026-11-27T21:01:55.114Z","protocol":"opcua"}})",
                        asset, tag, i);
        constexpr std::size_t kPadOverhead = 9; // ,"pad":"" around the padding
        if (payload.size() + kPadOverhead < payload_bytes) {
            payload.insert(payload.size() - 1,
                           R"(,"pad":")" +
                               std::string(payload_bytes - payload.size() - kPadOverhead, 'x') +
                               "\"");
        }
        messages.push_back(Message{.topic = std::move(topic), .payload = std::move(payload)});
    }
    return messages;
}

StoreTimestamp now_ms()
{
    return std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
}

// ---- Measurement helpers ------------------------------------------------------------------------

double micros(Clock::duration duration)
{
    return std::chrono::duration<double, std::micro>(duration).count();
}

struct Percentiles
{
    double p50{};
    double p95{};
    double p99{};
    double max{};
};

Percentiles percentiles(std::vector<double> values)
{
    if (values.empty()) {
        return {};
    }
    std::ranges::sort(values);
    const auto at = [&](double q) {
        const auto index = static_cast<std::size_t>(q * static_cast<double>(values.size() - 1));
        return values[index];
    };
    return Percentiles{.p50 = at(0.50), .p95 = at(0.95), .p99 = at(0.99), .max = values.back()};
}

std::string json(const Percentiles& p, std::string_view prefix)
{
    return std::format(R"("{0}_p50_us":{1:.1f},"{0}_p95_us":{2:.1f},"{0}_p99_us":{3:.1f},)"
                       R"("{0}_max_us":{4:.1f})",
                       prefix, p.p50, p.p95, p.p99, p.max);
}

struct CpuUsage
{
    double user_s{};
    double system_s{};
    long max_rss_kib{};
};

CpuUsage cpu_usage()
{
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    const auto seconds = [](const timeval& tv) {
        return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
    };
    return CpuUsage{.user_s = seconds(usage.ru_utime),
                    .system_s = seconds(usage.ru_stime),
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): glibc's rusage
                    .max_rss_kib = usage.ru_maxrss};
}

std::string cpu_json(const CpuUsage& before, const CpuUsage& after)
{
    return std::format(R"("cpu_user_s":{:.3f},"cpu_system_s":{:.3f},"max_rss_kib":{})",
                       after.user_s - before.user_s, after.system_s - before.system_s,
                       after.max_rss_kib);
}

std::uintmax_t size_of(const fs::path& path)
{
    std::error_code error;
    const auto size = fs::file_size(path, error);
    return error ? 0 : size;
}

std::string files_json(const fs::path& db)
{
    const auto main = size_of(db);
    const auto wal = size_of(db.string() + "-wal");
    const auto shm = size_of(db.string() + "-shm");
    return std::format(R"("db_bytes":{},"wal_bytes":{},"shm_bytes":{},"files_bytes":{})", main, wal,
                       shm, main + wal + shm);
}

// page_count, freelist_count and page_size of a closed store, read with SQLite directly.
std::string pages_json(const fs::path& db)
{
    sqlite3* raw = nullptr;
    // immutable: no locking and no -shm file (the store is closed cleanly, without a WAL).
    const std::string uri = "file:" + db.string() + "?mode=ro&immutable=1";
    if (sqlite3_open_v2(uri.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) !=
        SQLITE_OK) {
        sqlite3_close(raw);
        return R"("pages":null)";
    }
    const auto pragma = [raw](const char* sql) {
        sqlite3_stmt* statement = nullptr;
        std::int64_t value = -1;
        if (sqlite3_prepare_v2(raw, sql, -1, &statement, nullptr) == SQLITE_OK &&
            sqlite3_step(statement) == SQLITE_ROW) {
            value = sqlite3_column_int64(statement, 0);
        }
        sqlite3_finalize(statement);
        return value;
    };
    const auto result = std::format(R"("page_size":{},"page_count":{},"freelist_count":{})",
                                    pragma("PRAGMA page_size"), pragma("PRAGMA page_count"),
                                    pragma("PRAGMA freelist_count"));
    sqlite3_close(raw);
    return result;
}

void emit(std::string_view scenario, const std::string& fields)
{
    std::cout << std::format(R"({{"scenario":"{}",{}}})", scenario, fields) << '\n' << std::flush;
}

fs::path fresh_store(const Args& args, std::string_view name)
{
    const fs::path dir = args.text("dir", ".");
    fs::create_directories(dir);
    const fs::path path = dir / std::format("{}-{}.db", name, ::getpid());
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        fs::remove(path.string() + suffix);
    }
    return path;
}

void remove_store(const fs::path& path)
{
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        fs::remove(path.string() + suffix);
    }
}

MessageStoreOptions store_options(const fs::path& path, const Args& args)
{
    return MessageStoreOptions{
        .path = path,
        .max_messages = static_cast<std::size_t>(args.number("max_messages", 1'000'000)),
        .max_bytes = static_cast<std::uint64_t>(args.number("max_bytes", 1LL << 30)),
        .overflow = args.text("overflow", "drop_oldest") == "reject_new"
                        ? OverflowPolicy::RejectNew
                        : OverflowPolicy::DropOldest,
        .sync = args.sync()};
}

std::vector<NewMessage> as_batch(std::span<const Message> messages, StoreTimestamp at)
{
    std::vector<NewMessage> batch;
    batch.reserve(messages.size());
    for (const auto& message : messages) {
        batch.push_back(
            NewMessage{.topic = message.topic, .payload = message.payload, .created_at = at});
    }
    return batch;
}

void fill(SqliteMessageStore& store, std::span<const Message> messages, std::size_t batch_size)
{
    for (std::size_t i = 0; i < messages.size(); i += batch_size) {
        const auto chunk = messages.subspan(i, std::min(batch_size, messages.size() - i));
        const auto batch = as_batch(chunk, now_ms());
        static_cast<void>(store.enqueue_batch(batch));
    }
}

// ---- Scenarios ----------------------------------------------------------------------------------

// Target rate (messages/s) for `seconds`. mode=single: one enqueue() per message when it arrives.
// mode=batch: as the store-and-forward consumer spills (StoreForwardOptions defaults): one
// enqueue_batch() when 500 messages are pending or the oldest has waited 1 s. Reports the call
// latency and the persistence latency of each message (arrival -> committed).
void scenario_rate(const Args& args)
{
    const auto rate = args.number("rate", 100);
    const auto seconds = args.number("seconds", 15);
    const bool batch_mode = args.text("mode", "batch") == "batch";
    const std::size_t spill_batch = static_cast<std::size_t>(args.number("spill_batch", 500));
    const auto spill_interval = std::chrono::milliseconds{args.number("spill_interval_ms", 1000)};
    const auto total = static_cast<std::size_t>(rate * seconds);
    const auto messages = make_messages(total, "bench", 204);
    const auto path = fresh_store(args, "rate");
    SqliteMessageStore store{store_options(path, args)};
    const auto period = std::chrono::nanoseconds{1'000'000'000 / rate};

    std::vector<double> call_us;
    std::vector<double> persist_us;
    call_us.reserve(total);
    persist_us.reserve(total);
    std::vector<Clock::time_point> arrivals(total);
    const auto cpu_before = cpu_usage();
    const auto start = Clock::now() + std::chrono::milliseconds{50};
    std::size_t pending_from = 0;
    std::size_t calls = 0;
    for (std::size_t i = 0; i < total; ++i) {
        arrivals[i] = start + period * static_cast<std::int64_t>(i);
        std::this_thread::sleep_until(arrivals[i]);
        if (!batch_mode) {
            const auto before = Clock::now();
            static_cast<void>(store.enqueue(messages[i].topic, messages[i].payload, now_ms()));
            const auto after = Clock::now();
            call_us.push_back(micros(after - before));
            persist_us.push_back(micros(after - arrivals[i]));
            ++calls;
            continue;
        }
        const bool last = i + 1 == total;
        const bool due = i + 1 - pending_from >= spill_batch ||
                         Clock::now() - arrivals[pending_from] >= spill_interval;
        if (due || last) {
            const auto chunk = std::span{messages}.subspan(pending_from, i + 1 - pending_from);
            const auto batch = as_batch(chunk, now_ms());
            const auto before = Clock::now();
            static_cast<void>(store.enqueue_batch(batch));
            const auto after = Clock::now();
            call_us.push_back(micros(after - before));
            for (std::size_t j = pending_from; j <= i; ++j) {
                persist_us.push_back(micros(after - arrivals[j]));
            }
            pending_from = i + 1;
            ++calls;
        }
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const auto cpu_after = cpu_usage();
    emit("rate",
         std::format(R"("sync":"{}","mode":"{}","target_rate":{},"messages":{},"calls":{},)"
                     R"("seconds":{:.3f},"achieved_rate":{:.1f},{},{},{},{})",
                     args.text("sync", "full"), batch_mode ? "batch" : "single", rate, total, calls,
                     elapsed, static_cast<double>(total) / elapsed,
                     json(percentiles(call_us), "call"), json(percentiles(persist_us), "persist"),
                     cpu_json(cpu_before, cpu_after), files_json(path)));
    remove_store(path);
}

// As fast as possible: `messages` messages in calls of `batch` (1 = enqueue()).
void scenario_max(const Args& args)
{
    const auto batch_size = static_cast<std::size_t>(args.number("batch", 500));
    const auto total = static_cast<std::size_t>(args.number("messages", 20'000));
    const auto messages = make_messages(total, "bench", 204);
    const auto path = fresh_store(args, "max");
    SqliteMessageStore store{store_options(path, args)};
    std::vector<double> call_us;
    call_us.reserve(total / batch_size + 1);
    const auto cpu_before = cpu_usage();
    const auto start = Clock::now();
    for (std::size_t i = 0; i < total; i += batch_size) {
        const auto chunk = std::span{messages}.subspan(i, std::min(batch_size, total - i));
        const auto before = Clock::now();
        if (batch_size == 1) {
            static_cast<void>(store.enqueue(chunk[0].topic, chunk[0].payload, now_ms()));
        } else {
            const auto batch = as_batch(chunk, now_ms());
            static_cast<void>(store.enqueue_batch(batch));
        }
        call_us.push_back(micros(Clock::now() - before));
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const auto cpu_after = cpu_usage();
    emit("max", std::format(R"("sync":"{}","batch":{},"messages":{},"seconds":{:.3f},)"
                            R"("messages_per_s":{:.1f},"transactions_per_s":{:.1f},{},{},{})",
                            args.text("sync", "full"), batch_size, total, elapsed,
                            static_cast<double>(total) / elapsed,
                            static_cast<double>(call_us.size()) / elapsed,
                            json(percentiles(call_us), "call"), cpu_json(cpu_before, cpu_after),
                            files_json(path)));
    remove_store(path);
}

// A backlog of `backlog` messages (written beforehand, not measured), reopened (measured: the
// open includes the integrity check), then drained as the consumer replays: peek(batch) and
// acknowledge(ids) until empty.
void scenario_replay(const Args& args)
{
    const auto backlog = static_cast<std::size_t>(args.number("backlog", 10'000));
    const auto batch_size = static_cast<std::size_t>(args.number("batch", 100));
    const auto path = fresh_store(args, "replay");
    {
        auto options = store_options(path, args);
        options.sync = SyncMode::Normal; // preparation only
        SqliteMessageStore store{options};
        fill(store, make_messages(backlog, "bench", 204), 500);
    }
    const auto open_start = Clock::now();
    SqliteMessageStore store{store_options(path, args)};
    const double open_ms = micros(Clock::now() - open_start) / 1000.0;
    std::vector<double> peek_us;
    std::vector<double> ack_us;
    const auto cpu_before = cpu_usage();
    const auto start = Clock::now();
    std::size_t drained = 0;
    while (true) {
        const auto before = Clock::now();
        const auto batch = store.peek(batch_size);
        const auto peeked = Clock::now();
        if (batch.empty()) {
            break;
        }
        std::vector<MessageId> ids;
        ids.reserve(batch.size());
        for (const auto& message : batch) {
            ids.push_back(message.id);
        }
        drained += store.acknowledge(ids);
        peek_us.push_back(micros(peeked - before));
        ack_us.push_back(micros(Clock::now() - peeked));
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const auto cpu_after = cpu_usage();
    emit("replay",
         std::format(R"("sync":"{}","backlog":{},"batch":{},"drained":{},"open_ms":{:.1f},)"
                     R"("seconds":{:.3f},"messages_per_s":{:.1f},{},{},{},{})",
                     args.text("sync", "full"), backlog, batch_size, drained, open_ms, elapsed,
                     static_cast<double>(drained) / elapsed, json(percentiles(peek_us), "peek"),
                     json(percentiles(ack_us), "ack"), cpu_json(cpu_before, cpu_after),
                     files_json(path)));
    remove_store(path);
}

// Physical size through a store's life cycle, with the logical limits of the configuration
// (max_messages, max_bytes) and the given overflow policy and payload size.
void scenario_physical(const Args& args)
{
    const auto max_messages = static_cast<std::size_t>(args.number("max_messages", 100'000));
    const auto payload = static_cast<std::size_t>(args.number("payload", 204));
    const auto per_message = 43 + payload;
    const auto max_bytes = static_cast<std::uint64_t>(args.number("max_bytes", 64LL << 20));
    const auto to_limit = std::min<std::size_t>(max_messages, max_bytes / per_message + 1);
    const auto messages = make_messages(to_limit * 2, "bench", payload);
    const auto path = fresh_store(args, "physical");
    const auto phase = [&](SqliteMessageStore& store, std::string_view name, double seconds) {
        const auto stats = store.stats();
        emit("physical",
             std::format(R"("overflow":"{}","payload":{},"phase":"{}","messages":{},)"
                         R"("logical_bytes":{},"max_messages":{},"max_bytes":{},)"
                         R"("evicted":{},"rejected":{},"phase_seconds":{:.2f},{})",
                         args.text("overflow", "drop_oldest"), payload, name, stats.messages,
                         stats.bytes, stats.max_messages, stats.max_bytes, stats.evicted,
                         stats.rejected, seconds, files_json(path)));
    };
    const auto timed = [](auto&& work) {
        const auto start = Clock::now();
        work();
        return std::chrono::duration<double>(Clock::now() - start).count();
    };
    const auto drain = [](SqliteMessageStore& store) {
        while (true) {
            const auto batch = store.peek(100);
            if (batch.empty()) {
                return;
            }
            std::vector<MessageId> ids;
            ids.reserve(batch.size());
            for (const auto& message : batch) {
                ids.push_back(message.id);
            }
            store.acknowledge(ids);
        }
    };
    const std::span all{messages};
    auto options = store_options(path, args);
    options.max_messages = max_messages;
    options.max_bytes = max_bytes;
    {
        SqliteMessageStore store{options};
        phase(store, "empty", 0);
        double s = timed([&] { fill(store, all.first(to_limit / 2), 500); });
        phase(store, "half", s);
        s = timed([&] { fill(store, all.subspan(to_limit / 2, to_limit - to_limit / 2), 500); });
        phase(store, "limit", s);
        s = timed([&] { fill(store, all.subspan(to_limit, to_limit), 500); });
        phase(store, "beyond_limit", s); // one more limit's worth: evicted or rejected
        s = timed([&] { drain(store); });
        phase(store, "drained", s);
        s = timed([&] { fill(store, all.first(to_limit), 500); });
        phase(store, "refilled", s);
        s = timed([&] { drain(store); });
        phase(store, "drained_again", s);
        s = timed([&] { fill(store, all.first(to_limit / 2), 500); });
        phase(store, "half_again", s);
    }
    emit("physical", std::format(R"("overflow":"{}","payload":{},"phase":"closed",{},{})",
                                 args.text("overflow", "drop_oldest"), payload, files_json(path),
                                 pages_json(path)));
    const auto open_start = Clock::now();
    {
        SqliteMessageStore reopened{options};
        const double open_s = std::chrono::duration<double>(Clock::now() - open_start).count();
        phase(reopened, "reopened", open_s);
    }
    remove_store(path);
}

// Storage that cannot grow (RLIMIT_FSIZE: every file of this process is limited to its current
// size): what still works. Writes until the store fails, then tries replay (peek +
// acknowledge) and new writes under the same limit, then without it.
void scenario_fulldisk(const Args& args)
{
    const auto backlog = static_cast<std::size_t>(args.number("backlog", 20'000));
    const auto messages = make_messages(backlog * 3, "bench", 204);
    const auto path = fresh_store(args, "fulldisk");
    static_cast<void>(std::signal(SIGXFSZ, SIG_IGN)); // a too large write then fails with EFBIG
    rlimit previous{};
    getrlimit(RLIMIT_FSIZE, &previous);
    SqliteMessageStore store{store_options(path, args)};
    fill(store, std::span{messages}.first(backlog), 500);
    const auto limit_bytes = std::max(size_of(path), size_of(path.string() + "-wal"));
    rlimit limited = previous;
    limited.rlim_cur = static_cast<rlim_t>(limit_bytes);
    setrlimit(RLIMIT_FSIZE, &limited);
    const auto attempt = [&](std::string_view what, auto&& work) {
        std::string outcome = "ok";
        try {
            work();
        } catch (const std::exception& error) {
            outcome = error.what();
            std::ranges::replace(outcome, '"', '\'');
        }
        emit("fulldisk", std::format(R"("step":"{}","outcome":"{}","messages":{},{})", what,
                                     outcome, store.size(), files_json(path)));
        return outcome == "ok";
    };
    std::size_t written = backlog;
    bool full = false;
    while (!full && written < messages.size()) {
        const auto chunk = std::span{messages}.subspan(written, 500);
        full = !attempt("write_until_full", [&] {
            const auto batch = as_batch(chunk, now_ms());
            static_cast<void>(store.enqueue_batch(batch));
        });
        if (!full) {
            written += chunk.size();
        }
    }
    attempt("peek_while_full", [&] { static_cast<void>(store.peek(100)); });
    attempt("acknowledge_100_while_full", [&] {
        std::vector<MessageId> ids;
        for (const auto& message : store.peek(100)) {
            ids.push_back(message.id);
        }
        store.acknowledge(ids);
    });
    attempt("drain_5000_while_full", [&] {
        for (int i = 0; i < 50; ++i) {
            std::vector<MessageId> ids;
            for (const auto& message : store.peek(100)) {
                ids.push_back(message.id);
            }
            store.acknowledge(ids);
        }
    });
    attempt("write_500_after_drain_while_full", [&] {
        const auto batch = as_batch(std::span{messages}.subspan(written, 500), now_ms());
        static_cast<void>(store.enqueue_batch(batch));
    });
    setrlimit(RLIMIT_FSIZE, &previous);
    attempt("write_500_space_restored", [&] {
        const auto batch = as_batch(std::span{messages}.subspan(written + 500, 500), now_ms());
        static_cast<void>(store.enqueue_batch(batch));
    });
    remove_store(path);
}

// The storage's own durability floor: write 4 KiB at the end of a file and fdatasync(), `count`
// times (what a synchronous commit costs at least).
void scenario_fsync(const Args& args)
{
    const auto count = static_cast<std::size_t>(args.number("count", 500));
    const auto path = fresh_store(args, "fsync");
    const int fd = ::creat(path.c_str(), 0600);
    if (fd < 0) {
        throw std::runtime_error("cannot create " + path.string());
    }
    const std::string block(4096, 'x');
    std::vector<double> sync_us;
    sync_us.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (::write(fd, block.data(), block.size()) != static_cast<ssize_t>(block.size())) {
            break;
        }
        const auto before = Clock::now();
        ::fdatasync(fd);
        sync_us.push_back(micros(Clock::now() - before));
    }
    ::close(fd);
    emit("fsync",
         std::format(R"("count":{},{})", sync_us.size(), json(percentiles(sync_us), "fdatasync")));
    remove_store(path);
}

// MqttPublisher::encode() (topic + JSON, the work per live point), no network.
void scenario_encode(const Args& args)
{
    const auto count = static_cast<std::size_t>(args.number("count", 200'000));
    const ieg::mqtt::MqttPublisher publisher{ieg::mqtt::MqttPublisherOptions{
        .host = "127.0.0.1", .port = 1883, .topic_prefix = "industrial", .client_id = "bench"}};
    ieg::domain::TelemetryPoint point;
    point.asset = "site01.line01.press01";
    point.tag = "pressure";
    point.unit = "bar";
    point.protocol = "opcua";
    point.quality = ieg::domain::DataQuality::Good;
    point.source_timestamp = std::chrono::system_clock::now();
    point.edge_timestamp = std::chrono::system_clock::now();
    std::size_t bytes = 0;
    const auto start = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        point.value = static_cast<double>(i) * 0.25;
        bytes += publisher.encode(point).message.payload.size();
    }
    const double total_us = micros(Clock::now() - start);
    emit("encode", std::format(R"("count":{},"ns_per_point":{:.0f},"points_per_s":{:.0f},)"
                               R"("payload_bytes_avg":{})",
                               count, total_us * 1000.0 / static_cast<double>(count),
                               static_cast<double>(count) / (total_us / 1e6), bytes / count));
}

// MqttPublisher alone against a broker: `messages` publish_encoded() calls one after another, as
// the consumer replays (QoS 1, each waits for its PUBACK). The MQTT/PUBACK bound of a replay.
void scenario_mqtt(const Args& args)
{
    const auto total = static_cast<std::size_t>(args.number("messages", 20'000));
    const auto messages = make_messages(total, "bench-mqtt", 204);
    ieg::mqtt::MqttPublisher publisher{ieg::mqtt::MqttPublisherOptions{
        .host = args.text("host", "127.0.0.1"),
        .port = static_cast<std::uint16_t>(args.number("port", 1883)),
        .topic_prefix = "bench",
        .client_id = std::format("ieg-bench-{}", ::getpid())}};
    std::mutex mutex;
    std::condition_variable changed;
    bool connected = false;
    publisher.start([&](const ieg::output::PublisherStatus& status) {
        {
            const std::lock_guard lock(mutex);
            connected = status.state == ieg::output::PublisherState::Connected;
        }
        changed.notify_all();
    });
    {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, std::chrono::seconds{10}, [&] { return connected; })) {
            throw std::runtime_error("publisher did not connect");
        }
    }
    std::vector<double> publish_us;
    publish_us.reserve(total);
    std::size_t delivered = 0;
    // Rate of each chunk of 10000 publishes: shows whether the rate changes during the run.
    constexpr std::size_t kChunk = 10'000;
    std::string chunk_rates;
    const auto cpu_before = cpu_usage();
    const auto start = Clock::now();
    auto chunk_start = start;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto before = Clock::now();
        const auto result = publisher.publish_encoded(messages[i].topic, messages[i].payload);
        const auto after = Clock::now();
        publish_us.push_back(micros(after - before));
        delivered += result.status == ieg::output::PublishStatus::Delivered ? 1 : 0;
        if ((i + 1) % kChunk == 0) {
            chunk_rates +=
                std::format("{}{:.0f}", chunk_rates.empty() ? "" : ",",
                            kChunk / std::chrono::duration<double>(after - chunk_start).count());
            chunk_start = after;
        }
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const auto cpu_after = cpu_usage();
    publisher.stop();
    emit("mqtt", std::format(R"("messages":{},"delivered":{},"seconds":{:.3f},)"
                             R"("messages_per_s":{:.1f},"chunk_rates":[{}],{},{})",
                             total, delivered, elapsed, static_cast<double>(delivered) / elapsed,
                             chunk_rates, json(percentiles(publish_us), "publish"),
                             cpu_json(cpu_before, cpu_after)));
}

// Writes a backlog for the end-to-end replay benchmark (bench/e2e-replay.sh): `messages`
// messages on bench/... topics whose JSON "value" is the sequence number 0..messages-1.
void scenario_prefill(const Args& args)
{
    const fs::path path = args.text("path");
    const auto total = static_cast<std::size_t>(args.number("messages", 10'000));
    remove_store(path);
    auto options = store_options(path, args);
    options.max_messages = 100'000;
    options.max_bytes = 64ULL << 20;
    SqliteMessageStore store{options};
    fill(store, make_messages(total, "bench", 204), 500);
    emit("prefill", std::format(R"("messages":{},{})", store.size(), files_json(path)));
}

// Receiver of the end-to-end benchmark: subscribes (QoS 1) to bench/# and industrial/# and, when
// it gets SIGTERM, writes "<receive unix ns> <topic> <payload>" lines to `out`.

// Set by the signal handler, so it can only be a global.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
volatile std::sig_atomic_t g_stop = 0;

struct Received
{
    std::int64_t unix_ns;
    std::string topic;
    std::string payload;
};

struct Receiver
{
    std::mutex mutex;
    std::vector<Received> received;
};

int on_message(void* context, char* topic, int /*topic_length*/, MQTTAsync_message* message)
{
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    auto& receiver = *static_cast<Receiver*>(context);
    {
        const std::lock_guard lock(receiver.mutex);
        receiver.received.push_back(
            Received{.unix_ns = now,
                     .topic = topic,
                     .payload = std::string{static_cast<const char*>(message->payload),
                                            static_cast<std::size_t>(message->payloadlen)}});
    }
    MQTTAsync_freeMessage(&message);
    MQTTAsync_free(topic);
    return 1;
}

void scenario_subscribe(const Args& args)
{
    const std::string uri =
        std::format("tcp://{}:{}", args.text("host", "127.0.0.1"), args.number("port", 1883));
    const std::string out = args.text("out", "received.txt");
    Receiver receiver;
    receiver.received.reserve(400'000);
    MQTTAsync client = nullptr;
    const std::string client_id = std::format("ieg-bench-sub-{}", ::getpid());
    if (MQTTAsync_create(&client, uri.c_str(), client_id.c_str(), MQTTCLIENT_PERSISTENCE_NONE,
                         nullptr) != MQTTASYNC_SUCCESS) {
        throw std::runtime_error("cannot create the MQTT client");
    }
    if (MQTTAsync_setCallbacks(client, &receiver, nullptr, &on_message, nullptr) !=
        MQTTASYNC_SUCCESS) {
        throw std::runtime_error("cannot set the MQTT callbacks");
    }
    std::atomic<int> ready{0};
    MQTTAsync_connectOptions connect = MQTTAsync_connectOptions_initializer;
    connect.cleansession = 1;
    connect.context = &ready;
    connect.onSuccess = [](void* context, MQTTAsync_successData* /*data*/) {
        static_cast<std::atomic<int>*>(context)->store(1);
    };
    connect.onFailure = [](void* context, MQTTAsync_failureData* /*data*/) {
        static_cast<std::atomic<int>*>(context)->store(-1);
    };
    if (MQTTAsync_connect(client, &connect) != MQTTASYNC_SUCCESS) {
        throw std::runtime_error("cannot start connecting to " + uri);
    }
    const auto deadline = Clock::now() + std::chrono::seconds{10};
    while (ready.load() == 0 && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    if (ready.load() != 1) {
        throw std::runtime_error("subscriber did not connect to " + uri);
    }
    std::string bench_topics = "bench/#";
    std::string live_topics = "industrial/#";
    std::array<char*, 2> topics{bench_topics.data(), live_topics.data()};
    std::array<int, 2> qos{1, 1};
    MQTTAsync_responseOptions response = MQTTAsync_responseOptions_initializer;
    if (MQTTAsync_subscribeMany(client, 2, topics.data(), qos.data(), &response) !=
        MQTTASYNC_SUCCESS) {
        throw std::runtime_error("cannot subscribe");
    }
    static_cast<void>(std::signal(SIGTERM, [](int) { g_stop = 1; }));
    static_cast<void>(std::signal(SIGINT, [](int) { g_stop = 1; }));
    std::cout << "subscribed\n" << std::flush;
    std::size_t reported = 0;
    while (g_stop == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        std::size_t count = 0;
        {
            const std::lock_guard lock(receiver.mutex);
            count = receiver.received.size();
        }
        if (count != reported) {
            std::ofstream(out + ".count") << count << '\n';
            reported = count;
        }
    }
    MQTTAsync_destroy(&client);
    std::ofstream file(out);
    const std::lock_guard lock(receiver.mutex);
    for (const auto& received : receiver.received) {
        file << received.unix_ns << ' ' << received.topic << ' ' << received.payload << '\n';
    }
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::cerr << "usage: ieg-store-bench <rate|max|replay|physical|fulldisk|fsync|encode|mqtt|"
                     "prefill|subscribe> key=value...\n";
        return 2;
    }
    try {
        const std::string scenario = argv[1];
        const Args args{argc, argv};
        if (scenario == "rate") {
            scenario_rate(args);
        } else if (scenario == "max") {
            scenario_max(args);
        } else if (scenario == "replay") {
            scenario_replay(args);
        } else if (scenario == "physical") {
            scenario_physical(args);
        } else if (scenario == "fulldisk") {
            scenario_fulldisk(args);
        } else if (scenario == "fsync") {
            scenario_fsync(args);
        } else if (scenario == "encode") {
            scenario_encode(args);
        } else if (scenario == "mqtt") {
            scenario_mqtt(args);
        } else if (scenario == "prefill") {
            scenario_prefill(args);
        } else if (scenario == "subscribe") {
            scenario_subscribe(args);
        } else {
            std::cerr << "unknown scenario " << scenario << '\n';
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

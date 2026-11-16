// make_gateway_runtime() with the "persistence" section: opening the store, startup errors and
// the quarantine of unusable store files (design D4, D18). No network activity: the runtime is
// built but never started.

#include "ieg/persistence/message_store.hpp"
#include "ieg/runtime/gateway_runtime.hpp"
#include "runtime/log_capture.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace ieg::runtime {
namespace {

using LogCapture = ieg::testing::LogCapture;

[[maybe_unused]] const bool log_capture_installed = LogCapture::install();

config::GatewayConfig config_with(const std::filesystem::path& store, bool enabled)
{
    config::GatewayConfig config;
    config.opcua = config::OpcUaConfig{.endpoint = "opc.tcp://127.0.0.1:4840",
                                       .subscription_interval = std::chrono::milliseconds{1000}};
    config.mqtt.host = "127.0.0.1";
    config.mqtt.port = 1883;
    config.mqtt.topic_prefix = "industrial";
    config.mqtt.client_id = "ieg-factory-test";
    config.assets = {{.asset = "site01.line01.press01",
                      .nodes = {{.node_id = "ns=2;s=P", .tag = "pressure", .unit = "bar"}}}};
    config.persistence.enabled = enabled;
    config.persistence.path = store.string();
    return config;
}

// Runs SQL on a database file outside any store (to create foreign or newer files).
void execute_sql(const std::filesystem::path& path, const char* sql)
{
    sqlite3* db = nullptr;
    const bool opened = sqlite3_open(path.c_str(), &db) == SQLITE_OK;
    const bool executed = opened && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    if (!executed) {
        throw std::runtime_error(std::string{"cannot execute "} + sql);
    }
}

class PersistenceFactory : public ::testing::Test
{
protected:
    void SetUp() override
    {
        directory_ = std::filesystem::temp_directory_path() /
                     ("ieg-factory-" + std::to_string(::getpid()) + "-" +
                      ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(directory_);
        std::filesystem::create_directories(directory_);
        LogCapture::clear();
    }

    void TearDown() override
    {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    [[nodiscard]] std::filesystem::path store() const { return directory_ / "store.db"; }

    // Files in the test directory whose name starts with "store.db.quarantined-".
    [[nodiscard]] std::vector<std::filesystem::path> quarantined() const
    {
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator{directory_}) {
            if (entry.path().filename().string().starts_with("store.db.quarantined-")) {
                files.push_back(entry.path());
            }
        }
        return files;
    }

    // The StartupError message of make_gateway_runtime(), or "" if it succeeded.
    static std::string startup_error(const config::GatewayConfig& config)
    {
        try {
            const auto runtime = make_gateway_runtime(config);
        } catch (const StartupError& error) {
            return error.what();
        }
        return {};
    }

    [[nodiscard]] persistence::MessageStoreOptions store_options() const
    {
        return persistence::MessageStoreOptions{.path = store(),
                                                .max_messages = 100,
                                                .max_bytes = 100'000,
                                                .overflow = persistence::OverflowPolicy::DropOldest,
                                                .sync = persistence::SyncMode::Normal};
    }

    // After an unusable file was put at store(): make_gateway_runtime() moves it aside (logging
    // `kind`) and opens a new, empty store there.
    [[nodiscard]] ::testing::AssertionResult quarantined_and_replaced(const char* kind) const
    {
        {
            const auto runtime = make_gateway_runtime(config_with(store(), true));
            if (runtime->stats().backlog_messages != 0) {
                return ::testing::AssertionFailure() << "the new store is not empty";
            }
        } // never started; destroying the runtime closes the new store
        if (quarantined().size() != 1) {
            return ::testing::AssertionFailure() << quarantined().size() << " quarantined files";
        }
        if (LogCapture::matching({"event=store_quarantined", kind}).size() != 1) {
            return ::testing::AssertionFailure() << "no store_quarantined log with " << kind;
        }
        const persistence::SqliteMessageStore replacement{store_options()};
        if (!replacement.empty()) {
            return ::testing::AssertionFailure() << "the replacement store is not empty";
        }
        return ::testing::AssertionSuccess();
    }

private:
    std::filesystem::path directory_;
};

TEST_F(PersistenceFactory, DisabledPersistenceCreatesNoStoreFile)
{
    const auto runtime = make_gateway_runtime(config_with(store(), false));
    ASSERT_NE(runtime, nullptr);
    EXPECT_FALSE(std::filesystem::exists(store()));
    EXPECT_FALSE(LogCapture::contains("event=store_opened"));
}

TEST_F(PersistenceFactory, EnabledPersistenceOpensTheStoreAndLogsIt)
{
    {
        persistence::SqliteMessageStore backlog{store_options()};
        backlog.enqueue("industrial/old", "{}");
    }
    {
        const auto runtime = make_gateway_runtime(config_with(store(), true));
        ASSERT_NE(runtime, nullptr);
        EXPECT_EQ(runtime->stats().backlog_messages, 1U);
        EXPECT_EQ(LogCapture::matching({"event=store_opened", store().string(),
                                        "backlog_messages=1", "overflow=drop_oldest", "sync=full"})
                      .size(),
                  1U);
    }
    // The runtime closed the store: the file can be opened again at once.
    const persistence::SqliteMessageStore reopened{store_options()};
    EXPECT_EQ(reopened.size(), 1U);
}

TEST_F(PersistenceFactory, MissingDirectoryIsAStartupErrorNamingThePath)
{
    const auto missing = store().parent_path() / "missing" / "store.db";
    const auto error = startup_error(config_with(missing, true));
    EXPECT_NE(error.find(missing.string()), std::string::npos) << error;
    EXPECT_NE(error.find("CannotOpen"), std::string::npos) << error;
}

TEST_F(PersistenceFactory, StoreHeldByAnotherInstanceIsAStartupErrorAndIsNotMovedAside)
{
    persistence::SqliteMessageStore holder{store_options()};
    holder.enqueue("industrial/kept", "{}");
    const auto error = startup_error(config_with(store(), true));
    EXPECT_NE(error.find("(Busy)"), std::string::npos) << error;
    EXPECT_TRUE(quarantined().empty());
    EXPECT_EQ(holder.size(), 1U);
}

TEST_F(PersistenceFactory, FileThatIsNotADatabaseIsQuarantinedAndReplaced)
{
    std::ofstream{store(), std::ios::binary} << std::string(4096, 'x');
    EXPECT_TRUE(quarantined_and_replaced("kind=Corrupt"));
}

TEST_F(PersistenceFactory, ForeignDatabaseIsQuarantinedAndReplaced)
{
    execute_sql(store(), "CREATE TABLE other (x INTEGER)");
    EXPECT_TRUE(quarantined_and_replaced("kind=Incompatible"));
}

TEST_F(PersistenceFactory, StoreOfANewerSchemaVersionIsQuarantinedAndReplaced)
{
    execute_sql(store(), "CREATE TABLE pending_messages (id INTEGER); PRAGMA user_version = 99");
    EXPECT_TRUE(quarantined_and_replaced("kind=Incompatible"));
}

} // namespace
} // namespace ieg::runtime

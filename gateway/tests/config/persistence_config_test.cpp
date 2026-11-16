// Optional "persistence" section (store-and-forward, MVP 3): defaults, every key, validation.

#include "ieg/config/config_loader.hpp"
#include "ieg/persistence/message_store.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace ieg::config {
namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::SizeIs;
using ::testing::UnorderedElementsAre;

// A valid OPC UA configuration of 13 lines; "persistence:" follows on line 14.
constexpr std::string_view kBase = "opcua:\n"
                                   "  endpoint: \"opc.tcp://localhost:4840\"\n"
                                   "  subscription_interval_ms: 1000\n"
                                   "mqtt:\n"
                                   "  host: localhost\n"
                                   "  port: 1883\n"
                                   "  qos: 1\n"
                                   "  topic_prefix: industrial\n"
                                   "assets:\n"
                                   "  - asset: site01.line01.press01\n"
                                   "    nodes:\n"
                                   "      - node_id: \"ns=2;s=Press01.Pressure\"\n"
                                   "        tag: pressure\n";

// kBase plus "persistence:" and `body`, whose lines ('\n'-separated) are indented by two spaces.
std::string with_persistence(std::string_view body)
{
    std::string yaml = std::string{kBase} + "persistence:\n";
    std::size_t start = 0;
    while (start < body.size()) {
        const auto end = std::min(body.find('\n', start), body.size());
        yaml += std::format("  {}\n", body.substr(start, end - start));
        start = end + 1;
    }
    return yaml;
}

std::vector<std::string> errors_for(const std::string& yaml)
{
    try {
        (void)parse_config(yaml);
    } catch (const ConfigError& error) {
        return error.errors();
    }
    ADD_FAILURE() << "expected ConfigError for:\n" << yaml;
    return {};
}

constexpr std::uint64_t kMiB = std::uint64_t{1024} * 1024;

// ---- Defaults and valid configurations ------------------------------------------------------

TEST(PersistenceConfig, AbsentSectionMeansDisabledWithDocumentedDefaults)
{
    const auto config = parse_config(std::string{kBase});
    EXPECT_EQ(config.persistence, PersistenceConfig{});
    EXPECT_FALSE(config.persistence.enabled);
    EXPECT_EQ(config.persistence.path, "");
    EXPECT_EQ(config.persistence.max_messages, 100'000U);
    EXPECT_EQ(config.persistence.max_bytes, 64U * kMiB);
    EXPECT_EQ(config.persistence.overflow, StoreOverflow::DropOldest);
    EXPECT_EQ(config.persistence.sync, StoreSync::Full);
}

TEST(PersistenceConfig, DefaultsEqualTheMessageStoreDefaults)
{
    const PersistenceConfig config;
    const persistence::MessageStoreOptions store;
    EXPECT_EQ(config.max_messages, store.max_messages);
    EXPECT_EQ(config.max_bytes, store.max_bytes);
    EXPECT_EQ(store.overflow, persistence::OverflowPolicy::DropOldest);
    EXPECT_EQ(store.sync, persistence::SyncMode::Full);
}

TEST(PersistenceConfig, ParsesEveryKey)
{
    const auto config = parse_config(with_persistence("enabled: true\n"
                                                      "path: /var/lib/ieg/store.db\n"
                                                      "max_messages: 5000\n"
                                                      "max_bytes: 1048576\n"
                                                      "overflow: reject_new\n"
                                                      "sync: normal"));
    const PersistenceConfig expected{.enabled = true,
                                     .path = "/var/lib/ieg/store.db",
                                     .max_messages = 5000,
                                     .max_bytes = kMiB,
                                     .overflow = StoreOverflow::RejectNew,
                                     .sync = StoreSync::Normal};
    EXPECT_EQ(config.persistence, expected);
}

TEST(PersistenceConfig, KeysOtherThanPathAreIndividuallyOptional)
{
    const auto config = parse_config(with_persistence("enabled: true\n"
                                                      "path: store.db\n"
                                                      "sync: normal"));
    PersistenceConfig expected;
    expected.enabled = true;
    expected.path = "store.db";
    expected.sync = StoreSync::Normal;
    EXPECT_EQ(config.persistence, expected);
}

TEST(PersistenceConfig, KeepsThePathVerbatim)
{
    // No resolution or expansion: relative paths are relative to the working directory.
    for (const std::string path : {"data/store.db", "./store.db", "/srv/edge gateway/store.db",
                                   "~/store.db", "C:store.db"}) {
        const auto config =
            parse_config(with_persistence(std::format("enabled: true\npath: \"{}\"", path)));
        EXPECT_EQ(config.persistence.path, path);
    }
}

TEST(PersistenceConfig, DisabledSectionNeedsNoPath)
{
    const auto config = parse_config(with_persistence("enabled: false\nmax_messages: 10"));
    EXPECT_FALSE(config.persistence.enabled);
    EXPECT_EQ(config.persistence.path, "");
    EXPECT_EQ(config.persistence.max_messages, 10U);

    // Without "enabled" the section is disabled as well, even with a path.
    const auto implicit = parse_config(with_persistence("path: /var/lib/ieg/store.db"));
    EXPECT_FALSE(implicit.persistence.enabled);
    EXPECT_EQ(implicit.persistence.path, "/var/lib/ieg/store.db");
}

TEST(PersistenceConfig, AcceptsTheYamlCoreSchemaBooleans)
{
    for (const std::string spelling : {"true", "True", "TRUE"}) {
        const auto config =
            parse_config(with_persistence(std::format("enabled: {}\npath: s.db", spelling)));
        EXPECT_TRUE(config.persistence.enabled) << spelling;
    }
    for (const std::string spelling : {"false", "False", "FALSE"}) {
        const auto config = parse_config(with_persistence(std::format("enabled: {}", spelling)));
        EXPECT_FALSE(config.persistence.enabled) << spelling;
    }
}

TEST(PersistenceConfig, AcceptsTheLimitBoundaries)
{
    const auto low = parse_config(with_persistence("max_messages: 1\nmax_bytes: 1024"));
    EXPECT_EQ(low.persistence.max_messages, 1U);
    EXPECT_EQ(low.persistence.max_bytes, 1024U);
    const auto high =
        parse_config(with_persistence("max_messages: 100000000\nmax_bytes: 1099511627776"));
    EXPECT_EQ(high.persistence.max_messages, 100'000'000U);
    EXPECT_EQ(high.persistence.max_bytes, std::uint64_t{1} << 40U);
}

// ---- Invalid configurations -----------------------------------------------------------------

TEST(PersistenceConfig, EnabledRequiresAPath)
{
    EXPECT_THAT(errors_for(with_persistence("enabled: true\nmax_messages: 10")),
                ElementsAre(AllOf(HasSubstr("persistence: missing required key 'path'"),
                                  HasSubstr("required when 'enabled' is true"))));
}

TEST(PersistenceConfig, RejectsValuesThatAreNotAnUnquotedBoolean)
{
    for (const std::string value : {"yes", "no", "on", "off", "1", "0", "\"true\"", "'false'",
                                    "[true]", "{}", "~", "enabled"}) {
        EXPECT_THAT(errors_for(with_persistence("enabled: " + value + "\npath: s.db")),
                    ElementsAre(AllOf(HasSubstr("persistence.enabled"),
                                      HasSubstr("expected true or false"))))
            << value;
    }
}

TEST(PersistenceConfig, RejectsEmptyNullOrNonStringPath)
{
    // R"("a\0b")" is a YAML double-quoted scalar containing a NUL character.
    for (const std::string value : {"\"\"", "~", "[a, b]", "{file: s.db}", R"("a\0b")"}) {
        EXPECT_THAT(errors_for(with_persistence("enabled: true\npath: " + value)),
                    ElementsAre(HasSubstr("persistence.path")))
            << value;
    }
    EXPECT_THAT(errors_for(with_persistence(R"(path: "a\0b")")),
                ElementsAre(HasSubstr("persistence.path: must not contain NUL characters")));
    // Also validated when disabled.
    EXPECT_THAT(errors_for(with_persistence("enabled: false\npath: \"\"")),
                ElementsAre(HasSubstr("persistence.path: must not be empty")));
}

TEST(PersistenceConfig, RejectsLimitsOutOfRangeOrNotIntegers)
{
    for (const std::string value : {"0", "-1", "100000001", "\"1000\"", "1e3", "10k"}) {
        EXPECT_THAT(errors_for(with_persistence("max_messages: " + value)),
                    ElementsAre(AllOf(HasSubstr("persistence.max_messages"),
                                      HasSubstr("between 1 and 100000000"))))
            << value;
    }
    for (const std::string value : {"0", "1023", "1099511627777", "\"65536\"", "64MiB"}) {
        EXPECT_THAT(
            errors_for(with_persistence("max_bytes: " + value)),
            ElementsAre(AllOf(HasSubstr("persistence.max_bytes"), HasSubstr("1 KiB to 1 TiB"))))
            << value;
    }
}

TEST(PersistenceConfig, RejectsUnknownOverflowPolicyAndSyncMode)
{
    EXPECT_THAT(
        errors_for(with_persistence("overflow: drop_newest\nsync: off")),
        UnorderedElementsAre(
            AllOf(HasSubstr("persistence.overflow: invalid value 'drop_newest'"),
                  HasSubstr("drop_oldest, reject_new")),
            AllOf(HasSubstr("persistence.sync: invalid value 'off'"), HasSubstr("full, normal"))));
}

TEST(PersistenceConfig, RejectsUnknownKeysAndANonMappingSection)
{
    EXPECT_THAT(errors_for(with_persistence("enabled: false\nfile: s.db")),
                ElementsAre(AllOf(HasSubstr("persistence: unknown key 'file'"),
                                  HasSubstr("enabled, path, max_messages, max_bytes, overflow, "
                                            "sync"))));
    EXPECT_THAT(errors_for(std::string{kBase} + "persistence: true\n"),
                ElementsAre(HasSubstr("persistence: expected a mapping, got a scalar")));
    EXPECT_THAT(errors_for(std::string{kBase} + "persistence:\n"),
                ElementsAre(HasSubstr("persistence: expected a mapping, got null")));
}

TEST(PersistenceConfig, ReportsEveryProblemAtOnceWithItsLine)
{
    const auto errors = errors_for(with_persistence("enabled: yes\n" // line 15
                                                    "path: \"\"\n"   // line 16
                                                    "max_messages: 0\n"
                                                    "max_bytes: 10\n"
                                                    "overflow: newest\n"
                                                    "sync: always\n"
                                                    "size: 1")); // line 21
    ASSERT_THAT(errors, SizeIs(7));
    EXPECT_THAT(errors, ::testing::Contains(HasSubstr("<memory>:15:")));
    EXPECT_THAT(errors, ::testing::Contains(HasSubstr("<memory>:16:")));
    EXPECT_THAT(errors, ::testing::Contains(HasSubstr("<memory>:21:")));
}

TEST(PersistenceConfig, RepositoryExamplesDoNotEnablePersistence)
{
    EXPECT_EQ(load_config_file(IEG_EXAMPLE_CONFIG_PATH).persistence, PersistenceConfig{});
    EXPECT_EQ(load_config_file(IEG_MIXED_EXAMPLE_CONFIG_PATH).persistence, PersistenceConfig{});
}

TEST(PersistenceConfig, PersistenceExampleEnablesTheStoreWithTheDefaultLimits)
{
    const auto config = load_config_file(IEG_PERSISTENCE_EXAMPLE_CONFIG_PATH);
    PersistenceConfig expected;
    expected.enabled = true;
    expected.path = "/var/lib/ieg/store.db";
    EXPECT_EQ(config.persistence, expected);
    // Otherwise the MVP 1 demo configuration.
    const auto demo = load_config_file(IEG_EXAMPLE_CONFIG_PATH);
    EXPECT_EQ(config.opcua, demo.opcua);
    EXPECT_EQ(config.mqtt.topic_prefix, demo.mqtt.topic_prefix);
    EXPECT_EQ(config.assets.size(), demo.assets.size());
}

} // namespace
} // namespace ieg::config

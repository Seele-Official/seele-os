#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

#include "io/char_device.h"
#include "util/interface.h"
#include <gtest/gtest.h>

namespace {

class AlphaInterface {
public:
    virtual int alpha() const noexcept = 0;
    uint64_t alpha_pad = 0x1111;

protected:
    ~AlphaInterface() = default;
};

class BetaInterface {
public:
    virtual int beta() const noexcept = 0;
    uint64_t beta_pad = 0x2222;

protected:
    ~BetaInterface() = default;
};

class UnimplementedInterface {
public:
    virtual void unused() noexcept = 0;

protected:
    ~UnimplementedInterface() = default;
};

class CompositeObject final : public Implements<AlphaInterface, BetaInterface> {
public:
    int alpha() const noexcept override {
        return 42;
    }

    int beta() const noexcept override {
        return 99;
    }
};

static_assert(interface_type<AlphaInterface>);
static_assert(!interface_type<const AlphaInterface>);
static_assert(!interface_type<volatile AlphaInterface>);
static_assert(!interface_type<Queryable>);
static_assert(!interface_type<int>);

TEST(InterfaceTest, MultipleInheritanceCastAndIdentity) {
    EXPECT_EQ(interface_id<AlphaInterface>, interface_id<const AlphaInterface>);
    EXPECT_EQ(interface_id<AlphaInterface>, interface_id<volatile AlphaInterface>);
    EXPECT_NE(interface_id<AlphaInterface>, interface_id<BetaInterface>);
    EXPECT_NE(interface_id<AlphaInterface>, interface_id<Queryable>);

    CompositeObject obj_storage{};
    Queryable* obj = &obj_storage;
    const Queryable* const_obj = &obj_storage;

    auto* alpha = interface_cast<AlphaInterface>(obj);
    auto* beta = interface_cast<BetaInterface>(obj);
    ASSERT_NE(alpha, nullptr);
    ASSERT_NE(beta, nullptr);

    // Non-zero secondary base offset must be adjusted properly (verified by
    // calling virtual methods and reading subobject fields under UBSan).
    EXPECT_NE(reinterpret_cast<void*>(alpha), reinterpret_cast<void*>(beta));
    EXPECT_EQ(alpha->alpha(), 42);
    EXPECT_EQ(beta->beta(), 99);
    EXPECT_EQ(alpha->alpha_pad, uint64_t{0x1111});
    EXPECT_EQ(beta->beta_pad, uint64_t{0x2222});

    // Self-query to Queryable and const-preserving casts.
    EXPECT_EQ(interface_cast<Queryable>(obj), obj);
    EXPECT_EQ(interface_cast<Queryable>(const_obj), const_obj);
    EXPECT_EQ(interface_cast<const AlphaInterface>(obj), alpha);
    EXPECT_EQ(interface_cast<BetaInterface>(const_obj)->beta(), 99);
    EXPECT_EQ(interface_cast<const BetaInterface>(const_obj)->beta(), 99);

    EXPECT_EQ(interface_cast<UnimplementedInterface>(obj), nullptr);
    EXPECT_EQ(interface_cast<AlphaInterface>(static_cast<Queryable*>(nullptr)), nullptr);
    EXPECT_EQ(interface_cast<AlphaInterface>(static_cast<const Queryable*>(nullptr)), nullptr);
}

class MockLogSink {
public:
    virtual void write_sync(std::string_view data) noexcept = 0;
    virtual void flush() noexcept = 0;
    virtual void write_emergency(std::string_view data) noexcept = 0;
    virtual void enter_panic() noexcept = 0;

protected:
    ~MockLogSink() = default;
};

class SinkOnlyDevice final : public Implements<MockLogSink> {
public:
    void write_sync(std::string_view data) noexcept override {
        sync_out.append(data.data(), data.size());
    }

    void flush() noexcept override {
        ++flush_count;
    }

    void write_emergency(std::string_view data) noexcept override {
        emergency_out.append(data.data(), data.size());
    }

    void enter_panic() noexcept override {
        panicked = true;
    }

    std::string sync_out;
    std::string emergency_out;
    int flush_count = 0;
    bool panicked = false;
};

class CharOnlyDevice final : public Implements<io::CharDevice> {
public:
    [[nodiscard]] Result<std::size_t> read(std::span<char> buffer) noexcept override {
        if(buffer.empty()) {
            return std::size_t{0};
        }
        buffer[0] = 'z';
        return std::size_t{1};
    }

    [[nodiscard]] Result<std::size_t> write(std::span<const char> data) noexcept override {
        stream_out.append(data.data(), data.size());
        return data.size();
    }

    std::string stream_out;
};

class DualConsoleDevice final : public Implements<MockLogSink, io::CharDevice> {
public:
    void write_sync(std::string_view data) noexcept override {
        sync_out.append(data.data(), data.size());
    }

    void flush() noexcept override {}

    void write_emergency(std::string_view data) noexcept override {
        emergency_out.append(data.data(), data.size());
    }

    void enter_panic() noexcept override {}

    [[nodiscard]] Result<std::size_t> read(std::span<char> buffer) noexcept override {
        if(buffer.empty()) {
            return std::size_t{0};
        }
        buffer[0] = 'x';
        return std::size_t{1};
    }

    [[nodiscard]] Result<std::size_t> write(std::span<const char> data) noexcept override {
        stream_out.append(data.data(), data.size());
        return data.size();
    }

    std::string sync_out;
    std::string emergency_out;
    std::string stream_out;
};

TEST(InterfaceTest, MockLogSinkAndCharDeviceOrthogonal) {
    SinkOnlyDevice sink_only{};
    CharOnlyDevice char_only{};
    DualConsoleDevice dual{};

    EXPECT_NE(interface_cast<MockLogSink>(&sink_only), nullptr);
    EXPECT_EQ(interface_cast<io::CharDevice>(&sink_only), nullptr);

    EXPECT_EQ(interface_cast<MockLogSink>(&char_only), nullptr);
    EXPECT_NE(interface_cast<io::CharDevice>(&char_only), nullptr);

    auto* sink = interface_cast<MockLogSink>(&dual);
    auto* chars = interface_cast<io::CharDevice>(&dual);
    ASSERT_NE(sink, nullptr);
    ASSERT_NE(chars, nullptr);
    EXPECT_NE(reinterpret_cast<void*>(sink), reinterpret_cast<void*>(chars));

    sink->write_sync("log");
    sink->write_emergency("panic");
    const char payload[] = {'u', 's', 'e', 'r'};
    const auto written = chars->write(payload);
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(*written, std::size_t{4});
    char rx = '\0';
    const auto received = chars->read(std::span<char>{&rx, 1});
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(*received, std::size_t{1});

    EXPECT_EQ(dual.sync_out, "log");
    EXPECT_EQ(dual.emergency_out, "panic");
    EXPECT_EQ(dual.stream_out, "user");
    EXPECT_EQ(rx, 'x');
}

}  // namespace

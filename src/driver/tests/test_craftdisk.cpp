#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <sisl/logging/logging.h>
#include <sisl/options/options.h>

#include <craft/client.hpp>
#include <craft/local.hpp>
#include <sisl/async/light_task.hpp>

#include "ublkpp/craft_disk.hpp"
#include "ublkpp/lib/ublk_disk.hpp"
#include "ublkpp/raid.hpp"
#include "metrics/ublk_craft_metrics.hpp"
#include "raid/raid0/raid0_impl.hpp"           // raid0::SuperBlock, to check what RAID0 wrote on a craft leg
#include "tests/mock_ublksrv/mock_ublksrv.hpp" // drive async_iov over a real io_uring, no kernel/ublk module

SISL_LOGGING_INIT(ublk_drivers, ublk_raid)

SISL_OPTIONS_ENABLE(logging)

// A craft_disk built over an in-process reference cluster self-sizes from what login reports -- no kernel, no
// server, no /dev/ublkbN. This exercises the whole assembly path (make_local_cluster -> make_client -> login ->
// derive geometry) and asserts the disk's advertised geometry matches the volume it logged into.
TEST(CraftDisk, LocalAssemblesAndSelfSizes) {
    auto const vol = boost::uuids::random_generator()();
    constexpr uint64_t k_capacity = uint64_t{64} << 20; // 64 MiB
    constexpr uint32_t k_page = 4096;

    auto disk = ublkpp::make_craft_disk_local(vol, /*n=*/3, k_page, k_capacity);
    ASSERT_TRUE(disk);

    EXPECT_EQ(disk->block_size(), k_page);   // from lba_size(client)
    EXPECT_EQ(disk->capacity(), k_capacity); // from capacity(client); 64 MiB is a whole multiple of max_sectors
    EXPECT_FALSE(disk->id().empty());        // the volume uuid string
}

// A non-power-of-two page size can never come back from login here, but a caller passing a bad size to the
// builder should fail construction rather than produce a broken device.
TEST(CraftDisk, RejectsBadPageSize) {
    auto const vol = boost::uuids::random_generator()();
    EXPECT_THROW((void)ublkpp::make_craft_disk_local(vol, 3, /*page_size=*/4000, uint64_t{64} << 20),
                 std::runtime_error);
}

namespace {
// Port 1 on loopback has no listener, so a connect is refused immediately rather than hanging.
std::vector< craft::replica_endpoint > dead_members(std::optional< craft::auth_credential > cred) {
    std::vector< craft::replica_endpoint > members;
    for (int i = 0; i < 3; ++i) {
        members.push_back({.id = boost::uuids::random_generator()(), .addr = "127.0.0.1:1", .credential = cred});
    }
    return members;
}

std::string login_failure(std::vector< craft::replica_endpoint > members) {
    try {
        (void)ublkpp::make_craft_disk_tcp(std::move(members), boost::uuids::random_generator()());
    } catch (std::runtime_error const& e) { return e.what(); }
    return {};
}
} // namespace

// An empty username is refused by craft_client before it connects, so AUTH_FAILED (rather than the unreachable
// replicas) proves the credential reached the transport through make_craft_disk_tcp.
TEST(CraftDisk, TcpForwardsCredential) {
    auto const err = login_failure(dead_members(craft::auth_credential{.username = "", .password = "p"}));
    EXPECT_NE(err.find("AUTH_FAILED"), std::string::npos) << err;
}

TEST(CraftDisk, TcpWithoutCredentialSkipsAuth) {
    auto const err = login_failure(dead_members(std::nullopt));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(err.find("AUTH_FAILED"), std::string::npos) << err;
}

// Drive the on-ring CRAFT transport through the REAL ublk_disk path AT DEPTH. MockUblksrv owns an io_uring and
// exposes it as the queue's ring_ptr, which async_iov hands to each CRAFT verb; it starts async_iov for N tags
// before polling, so every leg's delivery SQE sits on that ring at once and is reaped by the mock's
// run_queue_loop-shaped poll (the _on_complete dispatch that tells craft's cqe_awaitable from ublkpp's own
// cqe_state). That depth -- many scattered IOs in flight together -- is exactly what QD=1 cannot produce and
// what CRAFT's correctness is emergent from. Round-trip every block to prove data integrity too.
TEST(CraftDisk, OnRingDepthWriteReadRoundTrip) {
    auto const vol = boost::uuids::random_generator()();
    constexpr uint32_t k_page = 4096;
    constexpr uint64_t k_capacity = uint64_t{64} << 20;
    constexpr int N = 8;                         // tags in flight at once == queue depth
    constexpr uint32_t k_sectors = k_page / 512; // 8 sectors per 4 KiB block

    auto disk = ublkpp::make_craft_disk_local(vol, /*n=*/3, k_page, k_capacity);
    ASSERT_TRUE(disk);

    // q_depth = N: submit_io starts async_iov (inline, to its first suspend) without driving the ring, so all N
    // tags are pending before the first poll.
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/N, /*nr_queues=*/1);

    // ── writes: distinct pattern per block, all N submitted BEFORE polling (3*N replica legs on the ring) ──
    for (int i = 0; i < N; ++i) {
        auto* buf = static_cast< uint8_t* >(mock.io_buf(i));
        std::memset(buf, static_cast< int >(0x10 + i), k_page);
        auto const r = mock.submit_io(i, UBLK_IO_OP_WRITE, static_cast< uint64_t >(i) * k_sectors, k_sectors, buf);
        ASSERT_TRUE(r.has_value()) << "submit write tag " << i;
    }
    auto const wc = mock.poll(N, std::chrono::milliseconds{4000});
    ASSERT_EQ(wc.size(), static_cast< std::size_t >(N)) << "every write must complete over the ring";
    for (auto const& c : wc)
        EXPECT_GT(c.result, 0) << "write tag " << c.tag << " succeeded";

    // ── reads: zero each buffer first (a stale write pattern must not masquerade as a read hit), then verify ──
    for (int i = 0; i < N; ++i) {
        auto* buf = static_cast< uint8_t* >(mock.io_buf(i));
        std::memset(buf, 0, k_page);
        auto const r = mock.submit_io(i, UBLK_IO_OP_READ, static_cast< uint64_t >(i) * k_sectors, k_sectors, buf);
        ASSERT_TRUE(r.has_value()) << "submit read tag " << i;
    }
    auto const rc = mock.poll(N, std::chrono::milliseconds{4000});
    ASSERT_EQ(rc.size(), static_cast< std::size_t >(N)) << "every read must complete over the ring";
    for (int i = 0; i < N; ++i) {
        auto const* buf = static_cast< uint8_t const* >(mock.io_buf(i));
        std::vector< uint8_t > const want(k_page, static_cast< uint8_t >(0x10 + i));
        EXPECT_EQ(0, std::memcmp(buf, want.data(), k_page)) << "block " << i << " reads back its written bytes";
    }

    // Drain any still-detached legs (a read fires keep_alives at the replicas it did not serve) before the mock's
    // io_uring is exited, so no queued SQE outlives its coroutine frame. All delays are 0, so this returns at once.
    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// A replica move on a live disk: the slot's member is swapped, it is untrusted until it reports that it caught up,
// then serves again. The in-process cluster can only re-point a slot at one of its own replicas, which is enough to
// drive the whole swap path (TCP builds a new proxy instead; craft_client tests that builder).
TEST(CraftDisk, ReplaceMemberOnALiveDisk) {
    auto disk = ublkpp::make_craft_disk_local(boost::uuids::random_generator()(), 3, 4096, uint64_t{64} << 20);
    auto states = ublkpp::craft_disk::member_states(*disk);
    ASSERT_EQ(states.size(), 3u);
    for (auto const& s : states)
        EXPECT_TRUE(s.caught_up);

    auto const moved = states[2].id;
    ASSERT_FALSE(ublkpp::craft_disk::replace_member(*disk, moved, {.id = moved, .addr = "local"}));
    states = ublkpp::craft_disk::member_states(*disk);
    EXPECT_EQ(states[2].id, moved);
    // The in-process replica already holds every write, so it may report its commit point (and be trusted again)
    // as soon as any keep_alive lands; the routing gate itself is covered by craft_client's tests. Here, check that
    // an idle probe drives the new member back to caught-up.
    for (int i = 0; i < 200 && !ublkpp::craft_disk::member_states(*disk)[2].caught_up; ++i) {
        disk->probe_tick(nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_TRUE(ublkpp::craft_disk::member_states(*disk)[2].caught_up);
}

// The swap with IO in flight (Copilot review on #17): data written before the swap reads back after it, writes
// queued on the ring when the member is replaced complete successfully, and writes issued after the swap read back.
TEST(CraftDisk, ReplaceMemberWithIoInFlight) {
    constexpr uint32_t k_page = 4096;
    constexpr int N = 4;
    constexpr uint32_t k_sectors = k_page / 512;
    auto disk = ublkpp::make_craft_disk_local(boost::uuids::random_generator()(), 3, k_page, uint64_t{64} << 20);
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/N, /*nr_queues=*/1);

    auto write_blocks = [&](int first, uint8_t pattern, bool poll) {
        for (int i = 0; i < N; ++i) {
            auto* buf = static_cast< uint8_t* >(mock.io_buf(i));
            std::memset(buf, pattern + i, k_page);
            ASSERT_TRUE(
                mock.submit_io(i, UBLK_IO_OP_WRITE, static_cast< uint64_t >(first + i) * k_sectors, k_sectors, buf)
                    .has_value());
        }
        if (!poll) return;
        auto const c = mock.poll(N, std::chrono::milliseconds{4000});
        ASSERT_EQ(c.size(), static_cast< std::size_t >(N));
        for (auto const& e : c)
            EXPECT_GT(e.result, 0) << "write tag " << e.tag;
    };
    auto check_blocks = [&](int first, uint8_t pattern) {
        for (int i = 0; i < N; ++i) {
            auto* buf = static_cast< uint8_t* >(mock.io_buf(i));
            std::memset(buf, 0, k_page);
            ASSERT_TRUE(
                mock.submit_io(i, UBLK_IO_OP_READ, static_cast< uint64_t >(first + i) * k_sectors, k_sectors, buf)
                    .has_value());
        }
        auto const c = mock.poll(N, std::chrono::milliseconds{4000});
        ASSERT_EQ(c.size(), static_cast< std::size_t >(N));
        for (int i = 0; i < N; ++i) {
            std::vector< uint8_t > const want(k_page, static_cast< uint8_t >(pattern + i));
            EXPECT_EQ(0, std::memcmp(mock.io_buf(i), want.data(), k_page)) << "block " << first + i;
        }
    };

    write_blocks(0, 0x20, /*poll=*/true); // before the swap

    // Queue N writes on the ring WITHOUT polling, then swap member 2 while they are outstanding.
    write_blocks(N, 0x40, /*poll=*/false);
    auto const moved = ublkpp::craft_disk::member_states(*disk)[2].id;
    ASSERT_FALSE(ublkpp::craft_disk::replace_member(*disk, moved, {.id = moved, .addr = "local"}));
    auto const queued = mock.poll(N, std::chrono::milliseconds{4000});
    ASSERT_EQ(queued.size(), static_cast< std::size_t >(N)) << "IO queued across the swap completes";
    for (auto const& e : queued)
        EXPECT_GT(e.result, 0) << "queued write tag " << e.tag;

    write_blocks(2 * N, 0x60, /*poll=*/true); // after the swap

    check_blocks(0, 0x20);
    check_blocks(N, 0x40);
    check_blocks(2 * N, 0x60);
    (void)mock.poll(1 << 20, std::chrono::milliseconds{100}); // drain detached keep_alive legs
}

TEST(CraftDisk, ReplaceMemberErrors) {
    auto disk = ublkpp::make_craft_disk_local(boost::uuids::random_generator()(), 3, 4096, uint64_t{64} << 20);
    auto const states = ublkpp::craft_disk::member_states(*disk);
    auto const stranger = boost::uuids::random_generator()();
    EXPECT_EQ(ublkpp::craft_disk::replace_member(*disk, stranger, {.id = states[0].id, .addr = "local"}),
              std::make_error_condition(std::errc::no_such_device));
    EXPECT_EQ(ublkpp::craft_disk::replace_member(*disk, states[0].id, {.id = stranger, .addr = "local"}),
              std::make_error_condition(std::errc::operation_not_supported))
        << "the in-process cluster has no replica with that id";
    EXPECT_EQ(ublkpp::craft_disk::replace_member(*disk, states[0].id, {.id = states[1].id, .addr = "local"}),
              std::make_error_condition(std::errc::invalid_argument))
        << "member 1 would be in the set twice";
}

// ── sync_iov: the blocking path RAID uses to read and write its superblocks while it assembles an array ──

namespace {
constexpr uint32_t k_blk = 4096;

ublkpp::disk_handle local_disk() {
    return ublkpp::make_craft_disk_local(boost::uuids::random_generator()(), /*n=*/3, k_blk, uint64_t{64} << 20);
}

// The error a call returned; a call that unexpectedly succeeded gives "no error", which fails the comparison
// instead of reading .error() off a value.
std::error_condition error_of(auto const& res) { return res.has_value() ? std::error_condition{} : res.error(); }
} // namespace

TEST(CraftDisk, SyncWriteReadRoundTrip) {
    auto disk = local_disk();
    std::vector< uint8_t > const data(k_blk, 0xA5);
    std::vector< uint8_t > buf(data);
    iovec iov{.iov_base = buf.data(), .iov_len = k_blk};
    auto const w = disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, 3 * k_blk);
    ASSERT_TRUE(w.has_value()) << w.error().message();
    EXPECT_EQ(w.value(), k_blk);

    std::fill(buf.begin(), buf.end(), 0);
    auto const r = disk->sync_iov(UBLK_IO_OP_READ, &iov, 1, 3 * k_blk);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(r.value(), k_blk);
    EXPECT_EQ(buf, data);
}

TEST(CraftDisk, SyncVectoredRoundTrip) {
    auto disk = local_disk();
    std::vector< uint8_t > a(k_blk, 0x11), b(k_blk, 0x22);
    iovec w_iovs[2] = {{.iov_base = a.data(), .iov_len = k_blk}, {.iov_base = b.data(), .iov_len = k_blk}};
    auto const w = disk->sync_iov(UBLK_IO_OP_WRITE, w_iovs, 2, 8 * k_blk);
    ASSERT_TRUE(w.has_value()) << w.error().message();
    EXPECT_EQ(w.value(), 2 * k_blk);

    std::vector< uint8_t > ra(k_blk, 0), rb(k_blk, 0);
    iovec r_iovs[2] = {{.iov_base = ra.data(), .iov_len = k_blk}, {.iov_base = rb.data(), .iov_len = k_blk}};
    auto const r = disk->sync_iov(UBLK_IO_OP_READ, r_iovs, 2, 8 * k_blk);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(r.value(), 2 * k_blk);
    EXPECT_EQ(ra, a);
    EXPECT_EQ(rb, b);
}

// What RAID0 relies on to tell a fresh leg from one it already initialised: a never-written block reads as zeros.
TEST(CraftDisk, SyncReadNeverWrittenIsZero) {
    auto disk = local_disk();
    std::vector< uint8_t > buf(k_blk, 0xFF);
    iovec iov{.iov_base = buf.data(), .iov_len = k_blk};
    auto const r = disk->sync_iov(UBLK_IO_OP_READ, &iov, 1, 0);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(r.value(), k_blk);
    EXPECT_EQ(buf, std::vector< uint8_t >(k_blk, 0));
}

TEST(CraftDisk, SyncOpsWithoutData) {
    auto disk = local_disk();
    auto const flush = disk->sync_iov(UBLK_IO_OP_FLUSH, nullptr, 0, 0);
    ASSERT_TRUE(flush.has_value()) << flush.error().message();
    EXPECT_EQ(flush.value(), 0U);

    std::vector< uint8_t > buf(k_blk, 0);
    iovec iov{.iov_base = buf.data(), .iov_len = k_blk};
    auto const unsupported = std::make_error_condition(std::errc::operation_not_supported);
    auto const invalid = std::make_error_condition(std::errc::invalid_argument);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_DISCARD, &iov, 1, 0)), unsupported);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE_ZEROES, &iov, 1, 0)), unsupported);
    EXPECT_EQ(error_of(disk->sync_iov(0xFF, &iov, 1, 0)), invalid);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, -1)), invalid);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 0, 0)), invalid);
    iovec empty{.iov_base = buf.data(), .iov_len = 0};
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &empty, 1, 0)), invalid);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_READ, &empty, 1, 0)), invalid);
}

// Nothing bounds sync_iov's callers the way the kernel bounds async_iov, so the disk itself refuses IO past its end.
TEST(CraftDisk, SyncStaysInsideTheVolume) {
    auto disk = local_disk();
    auto const end = static_cast< off_t >(disk->capacity());
    std::vector< uint8_t > buf(2 * k_blk, 0x5A);
    iovec one{.iov_base = buf.data(), .iov_len = k_blk};
    iovec two{.iov_base = buf.data(), .iov_len = 2 * k_blk};
    auto const invalid = std::make_error_condition(std::errc::invalid_argument);

    auto const last = disk->sync_iov(UBLK_IO_OP_WRITE, &one, 1, end - k_blk);
    ASSERT_TRUE(last.has_value()) << "the last block is inside: " << last.error().message();
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &two, 1, end - k_blk)), invalid) << "straddles the end";
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &one, 1, end)), invalid) << "starts at the end";
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_READ, &one, 1, end)), invalid) << "starts at the end";
}

// Nor does anything bound a sync caller's length (RAID0 forwards whatever it is given), and a replica drops the
// connection over an oversized request, so the disk refuses more than max_tx() up front. The largest whole number
// of blocks within max_tx() goes through; one block more is refused, before anything is sent.
TEST(CraftDisk, SyncRefusesMoreThanMaxTx) {
    auto disk = local_disk();
    uint64_t const fits = disk->max_tx() / k_blk * k_blk;
    ASSERT_GT(fits, 0U);
    std::vector< uint8_t > buf(fits + k_blk, 0x3C);
    iovec max{.iov_base = buf.data(), .iov_len = fits};
    iovec over{.iov_base = buf.data(), .iov_len = fits + k_blk};
    auto const invalid = std::make_error_condition(std::errc::invalid_argument);

    auto const w = disk->sync_iov(UBLK_IO_OP_WRITE, &max, 1, 0);
    ASSERT_TRUE(w.has_value()) << w.error().message();
    EXPECT_EQ(w.value(), fits);
    auto const r = disk->sync_iov(UBLK_IO_OP_READ, &max, 1, 0);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(r.value(), fits);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &over, 1, 0)), invalid) << "one block over max_tx";
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_READ, &over, 1, 0)), invalid) << "one block over max_tx";
}

// A multi-partition CRAFT volume: the UBD stripes a RAID0 over one craft disk per partition. Building it reads each
// leg's superblock (zeros on a fresh volume) and writes a new one -- before sync_iov existed, the base class aborted
// right there (block_hammer BH-016). I/O striped across the legs round-trips, and an array reopened over the same
// legs loads the superblocks the first one wrote.
TEST(CraftDisk, Raid0OverCraftLegs) {
    constexpr uint32_t k_stripe = 64 * 1024;
    auto const uuid = boost::uuids::random_generator()();
    std::vector< ublkpp::disk_handle > const legs{local_disk(), local_disk(), local_disk()};

    auto raid = ublkpp::make_raid0_disk(uuid, k_stripe, std::vector< ublkpp::disk_handle >(legs));
    ASSERT_TRUE(raid);

    // One write across the boundary between the first two legs' stripes.
    std::vector< uint8_t > data(2 * k_blk);
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast< uint8_t >(i * 7);
    std::vector< uint8_t > buf(data);
    iovec iov{.iov_base = buf.data(), .iov_len = buf.size()};
    off_t const addr = k_stripe - k_blk;
    auto const w = raid->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, addr);
    ASSERT_TRUE(w.has_value()) << w.error().message();
    EXPECT_EQ(w.value(), data.size());

    // Each leg holds the superblock RAID0 wrote at its head, naming the array and the leg's place in it.
    for (uint16_t i = 0; i < legs.size(); ++i) {
        ublkpp::raid0::SuperBlock sb{};
        iovec sb_iov{.iov_base = &sb, .iov_len = sizeof(sb)};
        auto const r = legs[i]->sync_iov(UBLK_IO_OP_READ, &sb_iov, 1, 0);
        ASSERT_TRUE(r.has_value()) << "leg " << i << ": " << r.error().message();
        EXPECT_EQ(0, std::memcmp(sb.header.uuid, uuid.data, sizeof(sb.header.uuid))) << "leg " << i;
        EXPECT_EQ(be16toh(sb.header.version), ublkpp::raid0::k_sb_version) << "leg " << i;
        EXPECT_EQ(be16toh(sb.fields.stripe_off), i);
        EXPECT_EQ(be32toh(sb.fields.stripe_size), k_stripe) << "leg " << i;
    }

    raid.reset();
    raid = ublkpp::make_raid0_disk(uuid, k_stripe, std::vector< ublkpp::disk_handle >(legs));
    ASSERT_TRUE(raid);
    std::fill(buf.begin(), buf.end(), 0);
    auto const r = raid->sync_iov(UBLK_IO_OP_READ, &iov, 1, addr);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(buf, data);
}

// A CRAFT leg's max_tx comes from its volume and can be smaller than a RAID0 stripe. An IO inside one stripe goes
// entirely to one leg, so the array must not advertise more than that leg accepts (it used to advertise
// leg max_tx * legs). An IO of the array's full max_tx, placed inside one stripe, then round-trips on that leg.
TEST(CraftDisk, Raid0CapsMaxTxToASmallCraftLeg) {
    constexpr uint32_t k_stripe = 64 * 1024;
    constexpr uint32_t k_leg_max_tx = 16 * 1024;
    auto small_leg = [] {
        return ublkpp::make_craft_disk_local(boost::uuids::random_generator()(), /*n=*/3, k_blk, uint64_t{64} << 20,
                                             k_leg_max_tx);
    };
    std::vector< ublkpp::disk_handle > const legs{small_leg(), small_leg(), small_leg()};
    auto const leg_max_tx = legs[0]->max_tx();
    ASSERT_GT(leg_max_tx, 0U);
    ASSERT_LT(leg_max_tx, k_stripe) << "the leg must take less than one stripe for this test to mean anything";

    auto raid =
        ublkpp::make_raid0_disk(boost::uuids::random_generator()(), k_stripe, std::vector< ublkpp::disk_handle >(legs));
    ASSERT_TRUE(raid);
    EXPECT_EQ(raid->max_tx(), leg_max_tx);

    std::vector< uint8_t > data(raid->max_tx());
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast< uint8_t >(i * 13);
    std::vector< uint8_t > buf(data);
    iovec iov{.iov_base = buf.data(), .iov_len = buf.size()};
    auto const w = raid->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, 0); // array offset 0 = the start of leg 0's stripe
    ASSERT_TRUE(w.has_value()) << w.error().message();
    std::fill(buf.begin(), buf.end(), 0);
    auto const r = raid->sync_iov(UBLK_IO_OP_READ, &iov, 1, 0);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(buf, data);
}

int main(int argc, char* argv[]) {
    int parsed_argc = argc;
    ::testing::InitGoogleTest(&parsed_argc, argv);
    SISL_OPTIONS_LOAD(parsed_argc, argv, logging);
    sisl::logging::SetLogger(std::string(argv[0]));
    return RUN_ALL_TESTS();
}

// The CRAFT gauges are sampled when the metrics are gathered (a scrape), not on the IO path.
TEST(CraftDiskMetrics, GaugesAreSampledAtGather) {
    ublkpp::UblkCraftMetrics::snapshot cur{
        .commit_lsn = 41, .all_committed_lsn = 7, .members = 3, .members_catching_up = 1};
    ublkpp::UblkCraftMetrics m{"vol-parent", "craft-metrics-test-1", [&] { return cur; }};
    auto gauge = [&](std::string const& desc) -> int64_t {
        auto const j = m.get_result_in_json(true);
        return j.at("Gauges").at(desc).get< int64_t >();
    };
    EXPECT_EQ(gauge("CRAFT client commit frontier (highest quorum-durable dLSN, -1 if none)"), 41);
    EXPECT_EQ(gauge("Lowest commit_lsn across the CRAFT members (-1 if none)"), 7);
    EXPECT_EQ(gauge("Number of CRAFT members"), 3);
    EXPECT_EQ(gauge("CRAFT members still catching up (reads route around them)"), 1);
    cur = {.commit_lsn = 42, .all_committed_lsn = 42, .members = 3, .members_catching_up = 0};
    EXPECT_EQ(gauge("CRAFT members still catching up (reads route around them)"), 0) << "re-sampled on each gather";
    EXPECT_EQ(gauge("Lowest commit_lsn across the CRAFT members (-1 if none)"), 42);
}

// A disk built with a parent id reports through the farm; one built without one registers nothing.
TEST(CraftDiskMetrics, ADiskWithAParentIdRegistersItsGauges) {
    auto const vol = boost::uuids::random_generator()();
    auto const id = boost::uuids::to_string(vol);
    auto has_entity = [&] {
        return sisl::MetricsFarm::getInstance().get_result_in_json_string().find(id) != std::string::npos;
    };
    {
        auto disk = ublkpp::make_craft_disk_local(vol, 3, 4096, uint64_t{64} << 20);
        EXPECT_FALSE(has_entity());
    }
    {
        auto disk = ublkpp::make_craft_disk_local(vol, 3, 4096, uint64_t{64} << 20, craft::wire::k_default_max_tx,
                                                  ublkpp::k_craft_default_token, "vol-parent");
        EXPECT_TRUE(has_entity());
    }
    EXPECT_FALSE(has_entity()) << "deregistered with the disk";
}

// ── re-login: a session that ends under the device ──

namespace {
constexpr uint32_t k_rl_page = 4096;
constexpr uint32_t k_rl_sectors = k_rl_page / 512;
constexpr uint64_t k_rl_capacity = uint64_t{64} << 20;
constexpr uint64_t k_rival_token = 0xBADC0DEULL;

// Another client logs in to the same in-process cluster: the disk's session ends, and its next op fails STALE_TERM
// (a lease logout or a stand-in looks the same to the disk).
craft::client_handle end_session(craft::local_cluster_handle const& cluster) {
    auto rival = craft::make_client(craft::backends(cluster));
    EXPECT_TRUE(sisl::async::sync_get(craft::login(rival, k_rival_token)).has_value());
    return rival;
}

int write_block(ublkpp::MockUblksrv& mock, int tag, uint64_t blk, uint8_t pattern) {
    auto* buf = static_cast< uint8_t* >(mock.io_buf(tag));
    std::memset(buf, pattern, k_rl_page);
    EXPECT_TRUE(mock.submit_io(tag, UBLK_IO_OP_WRITE, blk * k_rl_sectors, k_rl_sectors, buf).has_value());
    auto const c = mock.poll(1, std::chrono::milliseconds{10000});
    EXPECT_EQ(c.size(), 1u);
    return c.empty() ? 0 : c.front().result;
}

bool block_reads_back(ublkpp::MockUblksrv& mock, int tag, uint64_t blk, uint8_t pattern) {
    auto* buf = static_cast< uint8_t* >(mock.io_buf(tag));
    std::memset(buf, 0, k_rl_page);
    EXPECT_TRUE(mock.submit_io(tag, UBLK_IO_OP_READ, blk * k_rl_sectors, k_rl_sectors, buf).has_value());
    auto const c = mock.poll(1, std::chrono::milliseconds{10000});
    if (c.size() != 1 || c.front().result <= 0) return false;
    std::vector< uint8_t > const want(k_rl_page, pattern);
    return std::memcmp(buf, want.data(), k_rl_page) == 0;
}
} // namespace

// With a policy that allows it, the IO that hit the ended session is held, the disk logs in again, and the IO
// completes in the new session: the application sees no error.
TEST(CraftDisk, SessionEndedLogsInAgainAndIssuesTheHeldIO) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    std::atomic< int > asked{0};
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] { return ++asked, true; }));
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);

    EXPECT_GT(write_block(mock, 0, 0, 0x31), 0);
    auto rival = end_session(cluster);

    EXPECT_GT(write_block(mock, 1, 1, 0x32), 0) << "held, then written in the new session";
    EXPECT_EQ(asked.load(), 1);
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 1u);
    EXPECT_TRUE(block_reads_back(mock, 2, 0, 0x31)) << "the first session's write";
    EXPECT_TRUE(block_reads_back(mock, 3, 1, 0x32)) << "the held write";

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// The session ends while the last member is down: the write's legs come back [STALE_TERM, STALE_TERM, REPLICA_DOWN].
// The client reports STALE_TERM for it (craft_client 0.9.0), so the disk still logs in again -- with the two members
// that are up, a quorum -- and the write completes.
TEST(CraftDisk, SessionEndedWithTheLastMemberDownLogsInAgain) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    std::atomic< int > asked{0};
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] { return ++asked, true; }));
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);

    EXPECT_GT(write_block(mock, 0, 0, 0x91), 0);
    craft::set_replica_up(cluster, 2, false);
    auto rival = end_session(cluster);

    EXPECT_GT(write_block(mock, 1, 1, 0x92), 0) << "held, then written by the two members that are up";
    EXPECT_EQ(asked.load(), 1);
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 1u);
    EXPECT_TRUE(block_reads_back(mock, 2, 0, 0x91));
    EXPECT_TRUE(block_reads_back(mock, 3, 1, 0x92));

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// Without a policy nothing changes: the ended session fails the IO with EIO, as before.
TEST(CraftDisk, SessionEndedWithoutAPolicyFailsTheIO) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);

    EXPECT_GT(write_block(mock, 0, 0, 0x41), 0);
    auto rival = end_session(cluster);
    EXPECT_EQ(write_block(mock, 1, 1, 0x42), -EIO);
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 0u);

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// A policy that declines (another host owns the volume now) fails the held IO, and does not take the volume back:
// the other client keeps its session. Within the backoff, the next STALE_TERM fails at once without asking again.
TEST(CraftDisk, SessionEndedPolicyDeclinesFailsTheIOAndKeepsTheOtherOwner) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    std::atomic< int > asked{0};
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] { return ++asked, false; }));
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);

    EXPECT_GT(write_block(mock, 0, 0, 0x51), 0);
    auto rival = end_session(cluster);
    EXPECT_EQ(write_block(mock, 1, 1, 0x52), -EIO);
    EXPECT_EQ(asked.load(), 1);
    EXPECT_EQ(write_block(mock, 2, 2, 0x53), -EIO);
    EXPECT_EQ(asked.load(), 1) << "within the backoff: not asked again";
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 0u);

    auto b = std::vector< uint8_t >(k_rl_page, 0x54);
    sisl::sg_list sg;
    sg.size = b.size();
    sg.iovs.push_back(iovec{b.data(), b.size()});
    EXPECT_TRUE(sisl::async::sync_get(craft::write(rival, 3 * k_rl_page, k_rl_page, sg)).has_value())
        << "the other client still owns the volume";

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// sync_iov is admitted like async_iov: while a re-login holds IO it issues nothing (with no ring to be held on, it
// fails at once), and once the disk has logged in again it reads and writes in the new session.
TEST(CraftDisk, SyncIoWhileAReloginHoldsFailsAtOnce) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    // Declared before the disk, so they outlive its destructor, which joins the re-login thread that reads them.
    std::atomic< bool > asked{false};
    std::atomic< bool > decide{false};
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] {
        asked = true; // the re-login holds IO until the policy answers
        while (!decide)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        return true;
    }));
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);
    std::vector< ublkpp::MockUblksrv::Completion > done;
    bool held = false; // the write the re-login holds has been submitted
    // On every exit, a failed ASSERT included: answer the policy, then reap the held write before the mock (and its
    // ring) goes away. The held write completes only once the re-login is done with the policy and the gate.
    struct finish_on_exit {
        std::atomic< bool >& decide;
        bool const& held;
        std::vector< ublkpp::MockUblksrv::Completion > const& done;
        ublkpp::MockUblksrv& mock;
        ~finish_on_exit() {
            decide = true;
            if (!held || !done.empty()) return;
            auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
            while (mock.poll(1, std::chrono::milliseconds{10}).empty() && std::chrono::steady_clock::now() < deadline) {
            }
        }
    } const finish{decide, held, done, mock};

    EXPECT_GT(write_block(mock, 0, 0, 0x61), 0);
    auto rival = end_session(cluster);

    // This write fails STALE_TERM and starts a re-login, which holds it while the policy decides.
    auto* held_buf = static_cast< uint8_t* >(mock.io_buf(1));
    std::memset(held_buf, 0x62, k_rl_page);
    ASSERT_TRUE(mock.submit_io(1, UBLK_IO_OP_WRITE, 1 * k_rl_sectors, k_rl_sectors, held_buf).has_value());
    held = true;
    auto reap_until = [&](auto pred) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!pred() && std::chrono::steady_clock::now() < deadline) {
            auto const c = mock.poll(1, std::chrono::milliseconds{10});
            done.insert(done.end(), c.begin(), c.end());
        }
        return pred();
    };
    ASSERT_TRUE(reap_until([&] { return asked.load(); })) << "the write started a re-login";

    std::vector< uint8_t > buf(k_rl_page, 0x63);
    iovec iov{.iov_base = buf.data(), .iov_len = k_rl_page};
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, 2 * k_rl_page)),
              std::make_error_condition(std::errc::io_error))
        << "nothing issued while the re-login holds IO";

    decide = true;
    ASSERT_TRUE(reap_until([&] { return !done.empty(); })) << "the held write completes";
    EXPECT_EQ(done.front().tag, 1);
    EXPECT_GT(done.front().result, 0);
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 1u);

    std::fill(buf.begin(), buf.end(), 0xFF);
    auto const r = disk->sync_iov(UBLK_IO_OP_READ, &iov, 1, 2 * k_rl_page);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(buf, std::vector< uint8_t >(k_rl_page, 0)) << "the refused write never reached the volume";
    std::fill(buf.begin(), buf.end(), 0x64);
    auto const w = disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, 2 * k_rl_page);
    ASSERT_TRUE(w.has_value()) << w.error().message();
    EXPECT_TRUE(block_reads_back(mock, 2, 2, 0x64)) << "a sync write in the new session";
    EXPECT_TRUE(block_reads_back(mock, 3, 1, 0x62)) << "the held write";

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// A sync request that finds the session ended starts the re-login itself, as async_iov does: it still fails (it has
// no ring to be held on), but a sync-only caller, such as RAID assembly, then works in the new session.
TEST(CraftDisk, SyncIoSessionEndedStartsARelogin) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    std::atomic< int > asked{0}; // declared before the disk, which joins the re-login thread that reads it
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] { return ++asked, true; }));

    std::vector< uint8_t > buf(k_rl_page, 0x71);
    iovec iov{.iov_base = buf.data(), .iov_len = k_rl_page};
    ASSERT_TRUE(disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, 0).has_value());
    auto rival = end_session(cluster);

    std::fill(buf.begin(), buf.end(), 0x72);
    EXPECT_EQ(error_of(disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, k_rl_page)),
              std::make_error_condition(std::errc::io_error))
        << "the request that met the ended session fails";
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (ublkpp::craft_disk::relogins(*disk) == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    ASSERT_EQ(ublkpp::craft_disk::relogins(*disk), 1u) << "it started a re-login";
    EXPECT_EQ(asked.load(), 1);

    // The count rises just before the re-login lowers its hold, and a sync request refused under the hold issues
    // nothing, so retry briefly until the hold is gone.
    auto w = disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, k_rl_page);
    while (!w.has_value() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        w = disk->sync_iov(UBLK_IO_OP_WRITE, &iov, 1, k_rl_page);
    }
    ASSERT_TRUE(w.has_value()) << "a sync write in the new session: " << w.error().message();
    std::fill(buf.begin(), buf.end(), 0);
    auto const r = disk->sync_iov(UBLK_IO_OP_READ, &iov, 1, k_rl_page);
    ASSERT_TRUE(r.has_value()) << r.error().message();
    EXPECT_EQ(buf, std::vector< uint8_t >(k_rl_page, 0x72));
    std::fill(buf.begin(), buf.end(), 0);
    ASSERT_TRUE(disk->sync_iov(UBLK_IO_OP_READ, &iov, 1, 0).has_value());
    EXPECT_EQ(buf, std::vector< uint8_t >(k_rl_page, 0x71)) << "the first session's write";
}

namespace {
// One blk-mq queue: its own MockUblksrv (its own io_uring) on its own thread, over the SHARED disk, like a ublk queue
// thread. It keeps reaping its ring whenever it waits for completions -- a real queue loop does, and a re-login needs
// the client's leftover legs on every ring to finish.
struct queue_run {
    int writes_before{0}; // phase 1: completed before the session ended
    int writes_during{0}; // phase 2: in flight as it ended
    int writes_after{0};  // phase 3: issued after it ended
    int reads_ok{0};      // every phase's blocks that read back
    int errors{0};
};

void run_queue(std::shared_ptr< ublkpp::ublk_disk > disk, int qi, int n, std::barrier<>& step, queue_run& out) {
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/n, /*nr_queues=*/1);
    auto const blk = [&](int phase_no, int i) { return static_cast< uint64_t >(phase_no * 1000 + qi * n + i); };
    auto const pattern = [&](int phase_no, int i) { return static_cast< uint8_t >(0x20 * phase_no + qi * n + i); };
    auto const submit_writes = [&](int phase_no) {
        for (int i = 0; i < n; ++i) {
            auto* buf = static_cast< uint8_t* >(mock.io_buf(i));
            std::memset(buf, pattern(phase_no, i), k_rl_page);
            if (!mock.submit_io(i, UBLK_IO_OP_WRITE, blk(phase_no, i) * k_rl_sectors, k_rl_sectors, buf)) ++out.errors;
        }
    };
    auto const reap_writes = [&] {
        int ok = 0;
        int done = 0;
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (done < n && std::chrono::steady_clock::now() < deadline) {
            for (auto const& c : mock.poll(n - done, std::chrono::milliseconds{50})) {
                ++done;
                if (c.result > 0) ++ok;
            }
        }
        return ok;
    };

    submit_writes(1);
    out.writes_before = reap_writes();
    step.arrive_and_wait(); // 1: the first session's writes are done everywhere
    submit_writes(2);
    step.arrive_and_wait(); // 2: these are in flight everywhere; the session ends now, while every queue reaps
    out.writes_during = reap_writes();
    step.arrive_and_wait(); // 3
    submit_writes(3);
    out.writes_after = reap_writes();
    step.arrive_and_wait(); // 4
    for (int phase_no : {1, 2, 3}) {
        for (int i = 0; i < n; ++i) {
            auto* buf = static_cast< uint8_t* >(mock.io_buf(i));
            std::memset(buf, 0, k_rl_page);
            if (!mock.submit_io(i, UBLK_IO_OP_READ, blk(phase_no, i) * k_rl_sectors, k_rl_sectors, buf)) {
                ++out.errors;
                continue;
            }
            auto const c = mock.poll(1, std::chrono::milliseconds{10000});
            std::vector< uint8_t > const want(k_rl_page, pattern(phase_no, i));
            if (c.size() == 1 && c.front().result > 0 && std::memcmp(buf, want.data(), k_rl_page) == 0) ++out.reads_ok;
        }
    }
    (void)mock.poll(1 << 20, std::chrono::milliseconds{100}); // drain detached legs before this ring exits
}
} // namespace

// blk-mq: the session ends while several queues -- each its own ring and thread -- have writes in flight, and more
// come after. ONE re-login serves them all: the policy is asked once, every write that hit the ended session wakes on
// its own queue's ring and is issued again, and everything written before, during and after reads back. A write in
// flight as the session ended completes in it, or is held and issued again in the new one: either way it succeeds.
TEST(CraftDisk, SessionEndedAcrossQueuesOneReloginServesThemAll) {
    constexpr int k_queues = 4;
    constexpr int k_depth = 8;
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    std::atomic< int > asked{0};
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] {
        ++asked;
        std::this_thread::sleep_for(std::chrono::milliseconds{50}); // let every queue's writes pile up on the hold
        return true;
    }));

    std::barrier<> step{k_queues + 1};
    std::vector< queue_run > runs(k_queues);
    std::vector< std::thread > threads;
    for (int qi = 0; qi < k_queues; ++qi)
        threads.emplace_back(run_queue, disk, qi, k_depth, std::ref(step), std::ref(runs[qi]));

    step.arrive_and_wait(); // 1: phase 1 done everywhere
    step.arrive_and_wait(); // 2: phase 2 submitted everywhere, not reaped
    auto rival = end_session(cluster);
    step.arrive_and_wait(); // 3: phase 2 done everywhere
    step.arrive_and_wait(); // 4: phase 3 done everywhere
    for (auto& t : threads)
        t.join();

    for (int qi = 0; qi < k_queues; ++qi) {
        EXPECT_EQ(runs[qi].errors, 0) << "queue " << qi;
        EXPECT_EQ(runs[qi].writes_before, k_depth) << "queue " << qi;
        EXPECT_EQ(runs[qi].writes_during, k_depth) << "queue " << qi << ": in flight as the session ended";
        EXPECT_EQ(runs[qi].writes_after, k_depth) << "queue " << qi;
        EXPECT_EQ(runs[qi].reads_ok, 3 * k_depth) << "queue " << qi;
    }
    EXPECT_EQ(asked.load(), 1) << "one re-login for every queue";
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 1u);
}

// The re-login's own login fails (no member reachable): the held IO fails EIO, and within the backoff a STALE_TERM
// fails at once without asking the policy again. Once the backoff has passed, the next STALE_TERM tries again and
// succeeds.
TEST(CraftDisk, ReloginLoginFailsThenTriesAgainAfterTheBackoff) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    std::atomic< int > asked{0};
    // The first time it is asked, every member goes down before the login: the write failed STALE_TERM (it reached
    // them), and the re-login's own login then finds nobody.
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] {
        if (++asked == 1)
            for (std::size_t i = 0; i < 3; ++i)
                craft::set_replica_up(cluster, i, false);
        return true;
    }));
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);

    EXPECT_GT(write_block(mock, 0, 0, 0x71), 0);
    auto rival = end_session(cluster);
    EXPECT_EQ(write_block(mock, 1, 1, 0x72), -EIO) << "nothing to log in to";
    EXPECT_EQ(asked.load(), 1);
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 0u);

    for (std::size_t i = 0; i < 3; ++i)
        craft::set_replica_up(cluster, i, true);
    EXPECT_EQ(write_block(mock, 2, 2, 0x73), -EIO) << "within the backoff: fails at once";
    EXPECT_EQ(asked.load(), 1);

    std::this_thread::sleep_for(std::chrono::milliseconds{5200});
    EXPECT_GT(write_block(mock, 3, 3, 0x74), 0) << "after the backoff: logs in again";
    EXPECT_EQ(asked.load(), 2);
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 1u);
    EXPECT_TRUE(block_reads_back(mock, 0, 0, 0x71));
    EXPECT_TRUE(block_reads_back(mock, 1, 3, 0x74));

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

// A replica move while a re-login holds IO: the swap does not wait for the re-login (only its login excludes a swap),
// the held write then completes in the new session, and the swapped member serves again once it has caught up.
TEST(CraftDisk, ReplaceMemberWhileAReloginHoldsIO) {
    auto const vol = boost::uuids::random_generator()();
    auto cluster = craft::make_local_cluster(vol, 3, k_rl_page, k_rl_capacity);
    auto disk = ublkpp::make_craft_disk_local(cluster, vol);
    std::atomic< int > asked{0};
    std::atomic< bool > go{false};
    std::atomic< bool > answered{false};
    // Holds the re-login at the policy, with the IO held, until the test lets it go.
    ASSERT_FALSE(ublkpp::craft_disk::set_relogin_policy(*disk, [&] {
        ++asked;
        while (!go.load())
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        answered.store(true);
        return true;
    }));
    ublkpp::MockUblksrv mock(disk, /*q_depth=*/4, /*nr_queues=*/1);
    // On any way out, a fatal assertion's too: let the policy go and wait until it has answered, reaping the held IO
    // meanwhile, before the ring and what the policy captured are destroyed (~CraftDisk then joins a finished thread).
    struct release_on_exit {
        std::atomic< int >& asked;
        std::atomic< bool >& go;
        std::atomic< bool >& answered;
        ublkpp::MockUblksrv& mock;
        ~release_on_exit() {
            go.store(true);
            for (int i = 0; i < 5000 && asked.load() > 0 && !answered.load(); ++i)
                (void)mock.poll(1 << 20, std::chrono::milliseconds{2});
            (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
        }
    } const release{asked, go, answered, mock};

    EXPECT_GT(write_block(mock, 0, 0, 0x81), 0);
    auto rival = end_session(cluster);

    auto* buf = static_cast< uint8_t* >(mock.io_buf(1));
    std::memset(buf, 0x82, k_rl_page);
    ASSERT_TRUE(mock.submit_io(1, UBLK_IO_OP_WRITE, 1 * k_rl_sectors, k_rl_sectors, buf).has_value());
    std::vector< ublkpp::MockUblksrv::Completion > done;
    for (int i = 0; i < 5000 && asked.load() == 0; ++i) // keep reaping until the re-login reaches the policy
        for (auto const& c : mock.poll(1, std::chrono::milliseconds{2}))
            done.push_back(c);
    ASSERT_EQ(asked.load(), 1) << "the re-login is holding the write";
    ASSERT_TRUE(done.empty()) << "the write is held, not completed";

    auto const moved = ublkpp::craft_disk::member_states(*disk)[2].id;
    auto const t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(ublkpp::craft_disk::replace_member(*disk, moved, {.id = moved, .addr = "local"}));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds{1}) << "the swap does not wait for the hold";

    go.store(true);
    for (int i = 0; i < 5000 && done.empty(); ++i)
        for (auto const& c : mock.poll(1, std::chrono::milliseconds{2}))
            done.push_back(c);
    ASSERT_EQ(done.size(), 1u);
    EXPECT_EQ(done.front().tag, 1);
    EXPECT_GT(done.front().result, 0) << "the held write completed in the new session";
    EXPECT_EQ(ublkpp::craft_disk::relogins(*disk), 1u);
    EXPECT_EQ(ublkpp::craft_disk::member_states(*disk)[2].id, moved);

    EXPECT_GT(write_block(mock, 2, 2, 0x83), 0) << "IO keeps going after both";
    EXPECT_TRUE(block_reads_back(mock, 0, 0, 0x81));
    EXPECT_TRUE(block_reads_back(mock, 1, 1, 0x82));
    EXPECT_TRUE(block_reads_back(mock, 3, 2, 0x83));
    for (int i = 0; i < 200 && !ublkpp::craft_disk::member_states(*disk)[2].caught_up; ++i) {
        disk->probe_tick(mock.queue(0));
        (void)mock.poll(1 << 20, std::chrono::milliseconds{10});
    }
    EXPECT_TRUE(ublkpp::craft_disk::member_states(*disk)[2].caught_up) << "the swapped member serves again";

    (void)mock.poll(1 << 20, std::chrono::milliseconds{100});
}

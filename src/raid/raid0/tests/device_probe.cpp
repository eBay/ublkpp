#include "test_raid0_common.hpp"

// max_discard_sectors is propagated from child devices (min * stripe count)
TEST(Raid0, MaxDiscardSectorsPropagated) {
    constexpr uint32_t k_child_max_discard = 1000; // sectors
    // Extra parens protect the comma inside the brace-init from being treated as a macro
    // argument separator, while keeping the expression self-contained inside the []lambda.
    auto device_a = CREATE_DISK((TestParams{.capacity = Gi, .max_discard_sectors = k_child_max_discard}));
    auto device_b = CREATE_DISK((TestParams{.capacity = Gi, .max_discard_sectors = k_child_max_discard * 2}));

    auto raid_device = ublkpp::make_raid0_disk(boost::uuids::random_generator()(), 32 * Ki,
                                               std::vector< std::shared_ptr< ublk_disk > >{device_a, device_b});

    // min child (1000) * 2 stripes = 2000 sectors
    EXPECT_EQ(raid_device->max_discard_sectors(), k_child_max_discard * 2u);
}

// Three-stripe case: verifies min-child selection and multiplication with stripe count > 2.
// device_c has the tightest limit; result must be min(1000,2000,500) * 3 = 1500 sectors.
TEST(Raid0, MaxDiscardSectorsPropagatedThreeStripes) {
    auto device_a = CREATE_DISK((TestParams{.capacity = Gi, .max_discard_sectors = 1000u}));
    auto device_b = CREATE_DISK((TestParams{.capacity = Gi, .max_discard_sectors = 2000u}));
    auto device_c = CREATE_DISK((TestParams{.capacity = Gi, .max_discard_sectors = 500u}));

    auto raid_device =
        ublkpp::make_raid0_disk(boost::uuids::random_generator()(), 32 * Ki,
                                std::vector< std::shared_ptr< ublk_disk > >{device_a, device_b, device_c});

    // min child (500) * 3 stripes = 1500 sectors
    EXPECT_EQ(raid_device->max_discard_sectors(), 500u * 3u);
}

// Brief: Test that RAID0 devices correctly report paramaters based on Devices A and B
//
// Construct a RAID0 device with 3 Identical underlying devices that match on every
// parameter. The final RAID0 parameters should be equivalent to the underlying
// devices themselves with the capacity being 3x the device size.
TEST(Raid0, IdenticalDeviceProbing) {
    auto device_a = CREATE_DISK(TestParams{.capacity = Gi});
    auto device_b = CREATE_DISK(TestParams{.capacity = Gi});
    auto device_c = CREATE_DISK(TestParams{.capacity = Gi});

    auto raid_device =
        ublkpp::make_raid0_disk(boost::uuids::random_generator()(), 32 * Ki,
                                std::vector< std::shared_ptr< ublk_disk > >{device_a, device_b, device_c});
    // Aligned to max_tx size
    EXPECT_EQ(raid_device->capacity(), (3 * Gi) - (512 * Ki));
    EXPECT_STREQ(raid_device->id().c_str(), "RAID0");

    // CanDiscard and DirectIO `true` be default.
    EXPECT_EQ(raid_device->can_discard(), true);
    EXPECT_EQ(raid_device->direct_io(), true);
}

// Brief: A leg whose capacity is not a multiple of the stripe size must not inflate the array size.
//
// RAID0 can only stripe across whole stripes present on every leg. The trailing partial stripe on
// each leg (leg_capacity % stripe_size) is unusable and must be discarded BEFORE multiplying by the
// leg count. Pre-fix the reported capacity carried (remainder * leg_count) of phantom space, so a
// top-of-device read mapped to a per-leg offset past the end of the backing device (observed on a
// 50-leg RAID10 of 3 TiB legs after raid1 SuperBlock v2 dropped the alignment that had masked this).
TEST(Raid0, PartialStripeLegNotOverReported) {
    constexpr uint64_t leg_cap = Gi + 64 * Ki; // 4 KiB-aligned, but NOT a 128 KiB stripe multiple
    constexpr uint32_t stripe = 128 * Ki;
    constexpr size_t n = 8;

    std::vector< std::shared_ptr< ublk_disk > > disks;
    for (size_t i = 0; i < n; ++i) {
        disks.push_back(CREATE_DISK(TestParams{.capacity = leg_cap}));
    }

    auto raid_device = ublkpp::make_raid0_disk(boost::uuids::random_generator()(), stripe, std::move(disks));

    // safe_max = leg_count * usable_stripes_per_leg * stripe, where
    //   usable_stripes_per_leg = floor(leg_cap / stripe) - 1   (the -1 reserves the head stripe
    //   for our superblock). This is the largest size that keeps every per-leg offset within the
    //   backing device. The final max_sectors alignment in the ctor is 512 KiB here (capped by
    //   DEF_BUF_SIZE at raid0.cpp:97, regardless of leg max_io or count) and both the pre- and
    //   post-fix totals are 512 KiB-aligned, so that step is a no-op and the value is exact.
    uint64_t const safe_max = n * ((leg_cap / stripe) - 1) * stripe;
    // Pre-fix this returned n * (leg_cap - stripe) = 8,589,410,304, which is (64 KiB * 8) too large
    // and would route reads past the end of each leg.
    EXPECT_EQ(raid_device->capacity(), safe_max);
}

// Brief: A leg smaller than two stripes is rejected, never over-reported.
//
// The H3 floor runs before the H2 guard, so a sub-2-stripe leg is floored to zero usable stripes
// and H2 throws. This pins the ordering: the floor must not let construction underflow the unsigned
// dev_sectors subtraction or expose a degenerate (phantom) capacity for a too-small device.
TEST(Raid0, LegSmallerThanTwoStripesThrows) {
    constexpr uint64_t leg_cap = 100 * Ki; // smaller than a single 128 KiB stripe
    constexpr uint32_t stripe = 128 * Ki;

    std::vector< std::shared_ptr< ublk_disk > > disks;
    disks.push_back(CREATE_DISK(TestParams{.capacity = leg_cap}));
    disks.push_back(CREATE_DISK(TestParams{.capacity = leg_cap}));

    EXPECT_THROW(ublkpp::make_raid0_disk(boost::uuids::random_generator()(), stripe, std::move(disks)),
                 std::runtime_error);
}

// ── max_tx: the array must never hand a leg more than the leg's own max_tx ──
//
// An L-byte IO can give one leg up to floor(L / stride) * stripe + min(stripe, L % stride) bytes (worst case: it
// starts on that leg's stripe boundary). The pre-fix cap was leg_max_tx * legs, which is only safe when a leg's
// max_tx is a whole number of stripes. A CRAFT leg's max_tx comes from its volume and need not be.
namespace {
// A fresh leg (no superblock yet) that accepts at most `max_io` bytes per IO.
std::shared_ptr< ublk_disk > fresh_leg(uint32_t max_io) {
    auto device =
        std::make_shared< ::testing::StrictMock< ublkpp::TestDisk > >(TestParams{.capacity = Gi, .max_io = max_io});
    EXPECT_SB_OP(UBLK_IO_OP_READ, device, false)
    EXPECT_SB_OP(UBLK_IO_OP_WRITE, device, false)
    return device;
}

std::shared_ptr< ublk_disk > raid0_of(size_t legs, uint32_t stripe, uint32_t leg_max_io) {
    std::vector< std::shared_ptr< ublk_disk > > disks;
    for (size_t i = 0; i < legs; ++i)
        disks.push_back(fresh_leg(leg_max_io));
    return ublkpp::make_raid0_disk(boost::uuids::random_generator()(), stripe, std::move(disks));
}

// A leg that accepts any sync IO: reads return zeros (so every superblock reads as fresh) and writes succeed. Used
// where a nested array's superblock IO passes through to the leaves, which exact-call expectations can't follow.
std::shared_ptr< ublk_disk > lenient_leg(uint64_t capacity, uint32_t max_io) {
    auto device =
        std::make_shared< ::testing::NiceMock< ublkpp::TestDisk > >(TestParams{.capacity = capacity, .max_io = max_io});
    ON_CALL(*device, sync_iov(_, _, _, _))
        .WillByDefault([](uint8_t op, iovec* iovecs, uint32_t nr_vecs, off_t) -> io_result {
            if (UBLK_IO_OP_READ == op)
                for (uint32_t i = 0; i < nr_vecs; ++i)
                    memset(iovecs[i].iov_base, 0, iovecs[i].iov_len);
            return ublkpp::iovec_len(iovecs, iovecs + nr_vecs);
        });
    return device;
}

// The most bytes any one leg receives from a `len`-byte IO, over every 4 KiB-aligned start across two strides.
uint64_t worst_leg_share(uint64_t stride, uint32_t stripe, uint64_t len) {
    uint64_t worst = 0;
    for (uint64_t addr = 0; addr < 2 * stride; addr += 4 * Ki)
        for (auto const& [leg, sub] : ublkpp::raid0::merged_subcmds(stride, stripe, addr, len))
            worst = std::max(worst, sub.second);
    return worst;
}
} // namespace

// A leg max_tx below one stripe: an IO inside a single stripe goes entirely to one leg, so the array can take no
// more than the leg does (pre-fix: 3 * 16 KiB = 48 KiB).
TEST(Raid0, MaxTxLegSmallerThanStripe) {
    auto raid_device = raid0_of(3, 64 * Ki, 16 * Ki);
    EXPECT_EQ(raid_device->max_tx(), 16 * Ki);
}

// A leg max_tx that is not a whole number of stripes (pre-fix: 2 * 96 KiB = 192 KiB, which an IO starting on leg
// 0's stripe boundary splits 128 KiB / 64 KiB). The cap is 1 * stride (128 KiB) + 96 KiB % 64 KiB = 160 KiB.
TEST(Raid0, MaxTxLegNotStripeMultiple) {
    auto raid_device = raid0_of(2, 64 * Ki, 96 * Ki);
    EXPECT_EQ(raid_device->max_tx(), 160 * Ki);
}

// Lowering the max IO must not shrink the array: the capacity is still rounded to the pre-cap max_sectors
// (leg max_tx * legs = 192 KiB here), so an existing array keeps every block it had. 2 x 1 GiB legs with 64 KiB
// stripes give (1 GiB - 64 KiB superblock stripe) * 2 = 2 GiB - 128 KiB, a multiple of 192 KiB. Rounding to the new
// 160 KiB cap instead would give 2 GiB - 192 KiB and cut 64 KiB off the end.
TEST(Raid0, MaxTxCapKeepsCapacity) {
    auto raid_device = raid0_of(2, 64 * Ki, 96 * Ki);
    EXPECT_EQ(raid_device->max_tx(), 160 * Ki);
    EXPECT_EQ(raid_device->capacity(), 2 * Gi - 128 * Ki);
}

// A leg max_tx that isn't a whole number of blocks (4608 B = 9 sectors) makes the pre-cap rounding unit 27 sectors
// for 3 legs, so the rounded size would end inside a 4 KiB block that no valid request can reach. The size is then
// rounded down to whole blocks: (1 GiB - 64 KiB) * 3 = 6291072 sectors, to 27 sectors -> 6291054 (3 KiB into a
// block), to 8 sectors -> 6291048.
TEST(Raid0, MaxTxCapSizeEndsOnABlock) {
    auto raid_device = raid0_of(3, 64 * Ki, 4608);
    EXPECT_EQ(raid_device->max_tx(), 4608U);
    EXPECT_EQ(raid_device->capacity() % raid_device->block_size(), 0U);
    EXPECT_EQ(raid_device->capacity(), uint64_t{6291048} << ublkpp::SECTOR_SHIFT);
}

// The same holds for a RAID0 whose legs are RAID0s: the parent rounds its capacity using each child's pre-cap max
// IO (192 KiB), not the child's capped max IO (160 KiB). Each child: 2 x (1 GiB + 128 KiB) legs with 64 KiB stripes
// is (1 GiB + 64 KiB) * 2 = 2 GiB + 128 KiB, rounded to 192 KiB = 2 GiB + 64 KiB. The parent of three children:
// (2 GiB + 64 KiB - 64 KiB superblock stripe) * 3 = 6 GiB, rounded to min(512 KiB, 192 KiB * 3) = 512 KiB, so it
// stays 6 GiB. Rounding with the children's capped 160 KiB (to 480 KiB) would give 6 GiB - 96 KiB.
TEST(Raid0, MaxTxCapKeepsNestedCapacity) {
    constexpr uint32_t k_stripe = 64 * Ki;
    auto child = [] {
        auto disks = std::vector< std::shared_ptr< ublk_disk > >{lenient_leg(Gi + 128 * Ki, 96 * Ki),
                                                                 lenient_leg(Gi + 128 * Ki, 96 * Ki)};
        auto raid = ublkpp::make_raid0_disk(boost::uuids::random_generator()(), k_stripe, std::move(disks));
        EXPECT_EQ(raid->max_tx(), 160 * Ki);
        EXPECT_EQ(raid->capacity(), 2 * Gi + 64 * Ki);
        return raid;
    };
    auto parent = ublkpp::make_raid0_disk(boost::uuids::random_generator()(), k_stripe,
                                          std::vector< std::shared_ptr< ublk_disk > >{child(), child(), child()});
    EXPECT_EQ(parent->capacity(), 6 * Gi);
    // The parent's own cap comes from the children's real max IO: 2 * 192 KiB + 160 KiB % 64 KiB = 416 KiB.
    EXPECT_EQ(parent->max_tx(), 416 * Ki);
}

// A leg max_tx that is a whole number of stripes keeps the old cap, leg_max_tx * legs.
TEST(Raid0, MaxTxLegWholeStripes) {
    auto raid_device = raid0_of(3, 32 * Ki, 128 * Ki);
    EXPECT_EQ(raid_device->max_tx(), 384 * Ki);
}

// For each geometry, an IO of the array's max_tx never hands a leg more than the leg's max_tx, at any 4 KiB-aligned
// start; and one more sector would, so the cap is as large as it can safely be. Every case stays under the array's
// 512 KiB default cap, which would otherwise hide the tightness check.
TEST(Raid0, MaxTxNeverOverfillsALeg) {
    struct geometry {
        size_t legs;
        uint32_t stripe;
        uint32_t leg_max_io;
    };
    for (auto const g :
         {geometry{3, 64 * Ki, 16 * Ki}, geometry{2, 64 * Ki, 96 * Ki}, geometry{4, 32 * Ki, 40 * Ki},
          geometry{3, 128 * Ki, 4 * Ki}, geometry{2, 32 * Ki, 100 * Ki}, geometry{4, 16 * Ki, 64 * Ki}}) {
        SCOPED_TRACE(fmt::format("legs={} stripe={}KiB leg_max_io={}KiB", g.legs, g.stripe / Ki, g.leg_max_io / Ki));
        auto raid_device = raid0_of(g.legs, g.stripe, g.leg_max_io);
        uint64_t const stride = static_cast< uint64_t >(g.stripe) * g.legs;
        uint64_t const max_io = raid_device->max_tx();
        ASSERT_LT(max_io, 512 * Ki);
        EXPECT_LE(worst_leg_share(stride, g.stripe, max_io), g.leg_max_io);
        EXPECT_GT(worst_leg_share(stride, g.stripe, max_io + 512), g.leg_max_io);
    }
}

// The cap uses the stripe size from the on-disk superblock, not the caller's. Both legs already carry a 128 KiB
// stripe superblock while the caller asks for 32 KiB; with 96 KiB legs the cap is 96 KiB. The caller's stripe
// would give 3 * 64 KiB = 192 KiB, which 128 KiB stripes could land entirely on one leg.
TEST(Raid0, MaxTxUsesOnDiskStripe) {
    auto existing_leg = [](uint16_t stripe_off) {
        auto device = std::make_shared< ::testing::StrictMock< ublkpp::TestDisk > >(
            TestParams{.capacity = Gi, .max_io = 96 * Ki});
        // No write expectation: a current-version superblock is loaded as-is.
        EXPECT_CALL(*device, sync_iov(UBLK_IO_OP_READ, _, _, _))
            .Times(1)
            .WillOnce([stripe_off](uint8_t, iovec* iovecs, uint32_t, off_t) -> io_result {
                auto sb = normal_superblock;
                sb.fields.stripe_off = htobe16(stripe_off);
                memcpy(iovecs->iov_base, &sb, sizeof(ublkpp::raid0::SuperBlock));
                return sizeof(ublkpp::raid0::SuperBlock);
            });
        return device;
    };
    auto raid_device =
        ublkpp::make_raid0_disk(boost::uuids::string_generator()(test_uuid), 32 * Ki,
                                std::vector< std::shared_ptr< ublk_disk > >{existing_leg(0), existing_leg(1)});
    EXPECT_EQ(raid_device->max_tx(), 96 * Ki);
}

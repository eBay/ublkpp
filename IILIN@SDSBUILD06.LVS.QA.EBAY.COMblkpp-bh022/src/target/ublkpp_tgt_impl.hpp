#pragma once

#include <atomic>
#include <filesystem>
#include <memory>

#include <boost/uuid/uuid.hpp>

#include "metrics/ublk_io_metrics.hpp"

#include <ublksrv.h>

struct ublksrv_ctrl_dev;
struct ublksrv_dev;
struct ublksrv_dev_data;
struct ublksrv_tgt_type;

namespace ublkpp {

class ublk_disk;

// Header-visible prefix of the queue's private_data. Kept as a base of ublkpp_queue_state
// (defined in ublkpp_tgt.cpp) purely so the disk layers can reach the volume's metrics without
// linking against the target, which would drag libublksrv into unit tests that stub it.
struct ublkpp_queue_base {
    UblkIOMetrics* metrics{nullptr};
};

// Volume-level metrics for the queue's target, or nullptr if the queue is not one of ours
// (unit tests drive disks without a target). Lets any layer in the stack record into the one
// per-volume counter set: a short completion is detected and converted to -EIO by whichever
// layer sees it first, so the layer that detects it is the only one that can count it.
inline UblkIOMetrics* volume_metrics(ublksrv_queue const* q) noexcept {
    if (!q || !q->private_data) return nullptr;
    return static_cast< ublkpp_queue_base* >(q->private_data)->metrics;
}

struct ublkpp_tgt_impl {
    bool device_added{false};
    bool device_recovering{false};
    boost::uuids::uuid volume_uuid;
    std::filesystem::path device_path;
    // Owned by us. Atomic to allow the probe tick handler (queue thread) and begin_shutdown()
    // / try_drain() (main thread or another queue thread) to access it concurrently without UB.
    std::atomic< std::shared_ptr< ublk_disk > > device;
    std::unique_ptr< ublksrv_tgt_type const > tgt_type;

    // Owned by libublksrv
    ublksrv_ctrl_dev* ctrl_dev{nullptr};
    ublksrv_dev const* ublk_dev{nullptr};

    // == Metrics ==
    UblkIOMetrics metrics;

    // == ======= ==
    // Owned by us
    std::unique_ptr< ublksrv_dev_data > dev_data;
    std::vector< std::thread > queue_handlers;

    // Shutdown drain: set by begin_shutdown(); gates __handle_io_async so no new I/O reaches
    // the backing device. When the last in-flight op decrements the metrics counter to zero,
    // the thread that wins the CAS on _device_reset_done assigns device = {} exactly once,
    // flushing the RAID-1 dirty bitmap and writing clean_unmount=1 before process exit.
    // _drain_complete is set and notified (notify_all) by both device = {} call sites
    // (idle path in begin_shutdown and non-idle path in try_drain) so wait_for_drain()
    // unblocks in the idle case without special-casing.
    std::atomic< bool > _shutting_down{false};
    std::atomic< bool > _device_reset_done{false};
    std::atomic< bool > _drain_complete{false};

    // Removal gate: set by destroy() before it waits for in-flight I/O ahead of STOP_DEV. Without it, steady traffic
    // would keep the counters above zero and removal would never start. New ops then fail with -EIO, completed so
    // STOP_DEV isn't held up by them (the shutdown gate's drop leaves them owned by this server, which would hold it
    // up); the device is going away, and STOP_DEV fails them the same way.
    std::atomic< bool > _removing{false};

    // What __handle_io_async does with a new op: the shutdown gate (drop) wins over the removal gate (fail).
    enum class io_gate { serve, drop, fail };
    io_gate gate() const;

    ublkpp_tgt_impl(boost::uuids::uuid const& vol_id, std::shared_ptr< ublk_disk > d);
    ~ublkpp_tgt_impl();
    void destroy();
    // Assigns device = {} if all counters are zero and the CAS has not fired yet.
    // Called by queue threads after decrementing counters; exposed for testing.
    void try_drain();
};

} // namespace ublkpp

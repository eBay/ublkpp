#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include <sisl/metrics/metrics.hpp>

struct ublksrv_queue;

namespace ublkpp {

// Top-level I/O metrics - tracks queue depth and operation counts at the ublkpp target layer
//
// Constructor parameters:
//   uuid: The volume/target UUID for this ublkpp target instance.
struct UblkIOMetrics : public sisl::MetricsGroup {
    explicit UblkIOMetrics(std::string const& uuid);
    ~UblkIOMetrics();

    std::atomic< uint64_t > _queued_reads{0};
    std::atomic< uint64_t > _queued_writes{0};
    // Tracks UBLK_IO_OP_DISCARD (op=3) and UBLK_IO_OP_WRITE_ZEROES (op=5). Both ops call
    // device->async_iov just like reads/writes, so they must participate in the idle gate.
    std::atomic< uint64_t > _queued_other{0};
    std::atomic< uint64_t > _read_bytes_total{0};
    std::atomic< uint64_t > _write_bytes_total{0};
    std::atomic< uint64_t > _read_errors{0};
    std::atomic< uint64_t > _write_errors{0};
    // Positive completions whose byte count differed from the request. These are converted to
    // -EIO before reaching the kernel (a positive short READ res would be treated as a
    // front-aligned partial completion, silently misplacing the unfilled range).
    std::atomic< uint64_t > _read_shorts{0};
    std::atomic< uint64_t > _write_shorts{0};

    void record_queue_depth_change(ublksrv_queue const* q, uint8_t op, bool is_increment);
    // Test-only: same counter dispatch as record_queue_depth_change but without the
    // ublksrv_queue null guard and without histogram observation. Allows unit tests to verify
    // the op→counter mapping (op 0→reads, 1→writes, 3/5→other) without a live queue.
    void apply_op_for_test(uint8_t op, bool is_increment);
    void record_io_bytes(uint8_t op, uint32_t bytes);
    void record_io_latency(uint8_t op, uint64_t microseconds);
    void record_io_error(uint8_t op);
    void record_io_short(uint8_t op);

    // Returns true when all in-flight op counters are zero (reads, writes, and other ops).
    //
    // FLUSH note: UBLK_IO_OP_FLUSH completes instantly (result=0) and never dereferences
    // device*, so it is exempted from all counters. A FLUSH completing while
    // _shutting_down=true cannot produce a spurious drain signal.
    //
    // TOCTOU between loads: between reading _queued_reads and _queued_writes, a new op could
    // increment then decrement one of them (rejected at gate). This produces a false negative
    // (sees non-zero when all are effectively zero), not a false positive — the op never
    // touches device*. False negatives just defer device.reset() to the last decrementer's
    // own drain check; never lost. The CAS on _device_reset_done is the real safeguard
    // against double-execution.
    //
    // Memory ordering: all counter RMWs and these loads are seq_cst so all participate in
    // the C++ total order S alongside begin_shutdown's seq_cst store. Formal guarantee: if
    // an op's increment precedes begin_shutdown's store in S, these loads (sequenced after
    // the store in begin_shutdown's thread) see the increment. If the store precedes the
    // increment in S, the gate check (sequenced after the increment) sees _shutting_down=true
    // and rejects without touching device*. No UAF in either case.
    bool all_idle() const {
        return _queued_reads.load(std::memory_order_seq_cst) == 0 &&
            _queued_writes.load(std::memory_order_seq_cst) == 0 && _queued_other.load(std::memory_order_seq_cst) == 0;
    }

    // Blocks until all_idle(), checking every `poll`, and calls `still_waiting(waited)` every `report_every` while it
    // waits. Called before STOP_DEV: the kernel waits there for every request the server holds, which only a queue
    // thread can complete, so an op stuck in the backing device must be waited for here, where a signal can still
    // end the process, and not inside STOP_DEV, where it can't.
    void wait_until_idle(std::chrono::milliseconds poll, std::chrono::milliseconds report_every,
                         std::function< void(std::chrono::milliseconds waited) > const& still_waiting) const;
};

} // namespace ublkpp

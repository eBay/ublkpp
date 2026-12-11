#include "ublk_io_metrics.hpp"

#include <thread>

#include <ublksrv.h>

// Lock op-code values so a silent ublksrv ABI change surfaces at compile time.
// If these fire, update record_queue_depth_change and apply_op_for_test to match.
static_assert(UBLK_IO_OP_READ == 0, "UBLK_IO_OP_READ value changed");
static_assert(UBLK_IO_OP_WRITE == 1, "UBLK_IO_OP_WRITE value changed");
static_assert(UBLK_IO_OP_FLUSH == 2, "UBLK_IO_OP_FLUSH value changed");
static_assert(UBLK_IO_OP_DISCARD == 3, "UBLK_IO_OP_DISCARD value changed");
static_assert(UBLK_IO_OP_WRITE_ZEROES == 5, "UBLK_IO_OP_WRITE_ZEROES value changed");

namespace ublkpp {

UblkIOMetrics::UblkIOMetrics(std::string const& uuid) : sisl::MetricsGroup{"ublk_io_metrics", uuid} {
    REGISTER_HISTOGRAM(ublk_read_queue_distribution, "Read queue depth distribution",
                       HistogramBucketsType(ExponentialOfTwoBuckets));
    REGISTER_HISTOGRAM(ublk_write_queue_distribution, "Write queue depth distribution",
                       HistogramBucketsType(ExponentialOfTwoBuckets));
    REGISTER_COUNTER(read_bytes_total, "Total bytes read", "ublk_read_bytes_total");
    REGISTER_COUNTER(write_bytes_total, "Total bytes written", "ublk_write_bytes_total");
    REGISTER_COUNTER(read_errors_total, "Total read IO errors", "ublk_read_errors_total");
    REGISTER_COUNTER(write_errors_total, "Total write IO errors", "ublk_write_errors_total");
    REGISTER_COUNTER(read_shorts_total, "Total short read completions converted to errors", "ublk_read_shorts_total");
    REGISTER_COUNTER(write_shorts_total, "Total short write completions converted to errors",
                     "ublk_write_shorts_total");
    REGISTER_HISTOGRAM(ublk_read_latency_us, "Read IO latency in microseconds",
                       HistogramBucketsType(ExponentialOfTwoBuckets));
    REGISTER_HISTOGRAM(ublk_write_latency_us, "Write IO latency in microseconds",
                       HistogramBucketsType(ExponentialOfTwoBuckets));
    register_me_to_farm();
}

UblkIOMetrics::~UblkIOMetrics() { deregister_me_from_farm(); }

void UblkIOMetrics::apply_op_for_test(uint8_t op, bool is_increment) {
    if (op == 0) { // UBLK_IO_OP_READ
        if (is_increment) {
            _queued_reads.fetch_add(1, std::memory_order_seq_cst);
        } else {
            _queued_reads.fetch_sub(1, std::memory_order_seq_cst);
        }
    } else if (op == 1) { // UBLK_IO_OP_WRITE
        if (is_increment) {
            _queued_writes.fetch_add(1, std::memory_order_seq_cst);
        } else {
            _queued_writes.fetch_sub(1, std::memory_order_seq_cst);
        }
    } else if (op == 3 || op == 5) { // UBLK_IO_OP_DISCARD, UBLK_IO_OP_WRITE_ZEROES
        if (is_increment) {
            _queued_other.fetch_add(1, std::memory_order_seq_cst);
        } else {
            _queued_other.fetch_sub(1, std::memory_order_seq_cst);
        }
    }
}

void UblkIOMetrics::record_queue_depth_change(ublksrv_queue const* q, uint8_t op, bool is_increment) {
    if (!q || !q->private_data) return;

    // TRACKED OPS (must be exhaustive for ops that call device->async_iov()):
    //   READ=0, WRITE=1, DISCARD=3, WRITE_ZEROES=5 → incremented here, counted by all_idle()
    //   FLUSH=2 → completes synchronously (result=0), never touches device*, not counted
    // If a new op calls device->async_iov() but is absent from this switch, all_idle() will
    // return true while it is still in-flight, allowing device = {} to fire prematurely.
    // Add it here AND in apply_op_for_test() and lock its constant above with static_assert.
    //
    // UBLK_IO_OP_READ = 0, UBLK_IO_OP_WRITE = 1
    //
    // seq_cst: makes these RMWs participate in the C++ total order S alongside the seq_cst
    // store in begin_shutdown(). Under the C++ abstract machine, seq_cst operations on
    // different objects are formally ordered via S — either this increment precedes
    // begin_shutdown's store in S (begin_shutdown's counter read sees it) or the store
    // precedes the increment in S (the gate check that follows sees _shutting_down=true).
    // acq_rel alone does not participate in S and gives no formal cross-variable guarantee.
    // On x86, seq_cst compiles to the same lock xadd as acq_rel; no performance difference.
    if (op == 0) { // UBLK_IO_OP_READ
        if (is_increment) {
            auto const depth = _queued_reads.fetch_add(1, std::memory_order_seq_cst) + 1;
            HISTOGRAM_OBSERVE(*this, ublk_read_queue_distribution, depth);
        } else {
            _queued_reads.fetch_sub(1, std::memory_order_seq_cst);
        }
    } else if (op == 1) { // UBLK_IO_OP_WRITE
        if (is_increment) {
            auto const depth = _queued_writes.fetch_add(1, std::memory_order_seq_cst) + 1;
            HISTOGRAM_OBSERVE(*this, ublk_write_queue_distribution, depth);
        } else {
            _queued_writes.fetch_sub(1, std::memory_order_seq_cst);
        }
    } else if (op == 3 || op == 5) { // UBLK_IO_OP_DISCARD, UBLK_IO_OP_WRITE_ZEROES
        if (is_increment) {
            _queued_other.fetch_add(1, std::memory_order_seq_cst);
        } else {
            _queued_other.fetch_sub(1, std::memory_order_seq_cst);
        }
    }
}

void UblkIOMetrics::record_io_bytes(uint8_t op, uint32_t bytes) {
    if (op == 0) { // UBLK_IO_OP_READ
        _read_bytes_total.fetch_add(bytes, std::memory_order_relaxed);
        COUNTER_INCREMENT(*this, read_bytes_total, bytes);
    } else if (op == 1) { // UBLK_IO_OP_WRITE
        _write_bytes_total.fetch_add(bytes, std::memory_order_relaxed);
        COUNTER_INCREMENT(*this, write_bytes_total, bytes);
    }
}

void UblkIOMetrics::record_io_latency(uint8_t op, uint64_t microseconds) {
    if (op == 0) { // UBLK_IO_OP_READ
        HISTOGRAM_OBSERVE(*this, ublk_read_latency_us, microseconds);
    } else if (op == 1) { // UBLK_IO_OP_WRITE
        HISTOGRAM_OBSERVE(*this, ublk_write_latency_us, microseconds);
    }
}

void UblkIOMetrics::record_io_error(uint8_t op) {
    if (op == 0) { // UBLK_IO_OP_READ
        _read_errors.fetch_add(1, std::memory_order_relaxed);
        COUNTER_INCREMENT(*this, read_errors_total, 1);
    } else if (op == 1) { // UBLK_IO_OP_WRITE
        _write_errors.fetch_add(1, std::memory_order_relaxed);
        COUNTER_INCREMENT(*this, write_errors_total, 1);
    }
}

void UblkIOMetrics::record_io_short(uint8_t op) {
    if (op == 0) { // UBLK_IO_OP_READ
        _read_shorts.fetch_add(1, std::memory_order_relaxed);
        COUNTER_INCREMENT(*this, read_shorts_total, 1);
    } else if (op == 1) { // UBLK_IO_OP_WRITE
        _write_shorts.fetch_add(1, std::memory_order_relaxed);
        COUNTER_INCREMENT(*this, write_shorts_total, 1);
    }
}

void UblkIOMetrics::wait_until_idle(
    std::chrono::milliseconds poll, std::chrono::milliseconds report_every,
    std::function< void(std::chrono::milliseconds waited) > const& still_waiting) const {
    auto const start = std::chrono::steady_clock::now();
    auto next_report = start + report_every;
    while (!all_idle()) {
        std::this_thread::sleep_for(poll);
        auto const now = std::chrono::steady_clock::now();
        if (now >= next_report) {
            if (still_waiting) still_waiting(std::chrono::duration_cast< std::chrono::milliseconds >(now - start));
            next_report = now + report_every;
        }
    }
}

} // namespace ublkpp

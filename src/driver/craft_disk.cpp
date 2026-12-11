#include "ublkpp/craft_disk.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <liburing.h>

#include <boost/uuid/uuid_io.hpp>
#include <sisl/logging/logging.h>
#include <sisl/options/options.h> // nr_hw_queues / qdepth (ublkpp_tgt's group) -- the client's aggregate IO bound
#include <ublksrv.h>              // ublksrv_queue, ublk_io_data, ublksrv_get_op

#include <ublkpp/lib/ublk_disk.hpp>

#include <craft/client.hpp> // client_handle + make_client + the free-function verbs + capacity/lba_size/term observers
#include <craft/local.hpp>  // make_local_cluster + backends
#include <craft/tcp.hpp>    // make_tcp_cluster + backends

#include <sisl/async/cqe_state.hpp>  // cqe_awaitable: a held IO waits on its own ring for the re-login's outcome
#include <sisl/async/light_task.hpp> // sisl::async::sync_get (login off the reactor)

#include "lib/common.hpp"  // ilog2, SECTOR_SHIFT
#include "lib/logging.hpp" // DLOG*
#include "metrics/ublk_craft_metrics.hpp"

namespace ublkpp {

// ── on-ring CRAFT completion: THE RING TRAVELS WITH THE VERB ──
//
// async_iov awaits the CRAFT verb DIRECTLY -- craft::read/write return freestanding tasks
// (sisl::async::light_task), co_await-able from this disk_task frame -- and hands the verb THIS QUEUE'S ring
// (craft_client >= 0.3.0: `q` sits right after the handle, the ublk parameter order). The op starts INLINE on
// the ublk queue thread: dLSN reservation, quorum broadcast, and transport serialize all run there before the
// first suspension. Every reply then arrives as a CQE on the ring we passed -- the mem transport times out on
// it, the TCP transport recvs on it -- so run_queue_loop reaps them and dispatches the foreign (_on_complete)
// cqe_states, resuming craft's transport coroutines ON THIS QUEUE'S THREAD. When the verb finishes it resumes
// this frame inline (a light_task resumes its awaiter on the completing thread -- the contract documented on
// the verbs in craft/client.hpp), and disk_task's continuation carries the result up to ublksrv_complete_io.
// No shim coroutine, no detach, no rendezvous state: the continuation chain IS the completion path, and no CQE
// ever needs attributing to a tag.
//
// The ring is therefore PART OF EVERY CALL, not session state: there is nothing to bind, and no client-wide
// ring for a second queue to collide with. AFFINITY IS OUR CONTRACT, exactly as it is with a raw io_uring: a
// ring is passed only from the thread that owns and reaps it, which is what a ublk queue thread already is. So
// nr_hw_queues > 1 just works -- each queue drives CRAFT on its own ring (the client opens one connection per
// (ring, replica), the nr_hw_queues x N grid, lazily at that ring's first verb), and one op's whole leg chain
// (broadcast legs, read failovers, the keep_alives it spawns) rides the ring it was called with. Client-wide
// state (the dLSN tracker, the route map) is shared across queues by design; only the transport is per ring.
//
// Exception edge (unchanged in kind from the shim design): the resume chain runs under the transport thunk's
// noexcept boundary, so nothing between here and ublksrv_complete_io may throw -- craft errors travel as
// values, and the post-await code below is allocation-free.
namespace {

// ublk speaks in 512-byte sectors regardless of the device's logical block size.
constexpr uint32_t k_sector_shift = SECTOR_SHIFT;

// The verbs read and write the caller's buffers in place, so only the iovec DESCRIPTORS are copied.
sisl::sg_list to_sg_list(iovec const* iovecs, uint32_t nr_vecs) {
    sisl::sg_list sgs;
    sgs.size = 0;
    sgs.iovs.reserve(nr_vecs); // inline up to 4; more allocates once instead of growing
    for (uint32_t i = 0; i < nr_vecs; ++i) {
        sgs.iovs.push_back(iovecs[i]);
        sgs.size += iovecs[i].iov_len;
    }
    return sgs;
}

class CraftDisk : public ublk_disk {
public:
    // `client` is already logged in (so capacity/lba_size are known). `transport` is the opaque cluster handle
    // that owns the replicas + the transport; it is held as a keep-alive and must outlive the client (see the
    // member order below).
    // Builds the backend for a member that replaces `old_id` (a replica move), from the same transport.
    using backend_maker = std::function< std::shared_ptr< craft::craft_replica >(craft::peer_id_t const& old_id,
                                                                                 craft::replica_endpoint const&) >;

    // A non-empty `parent_id` (the volume) turns on this disk's Prometheus metrics, as for RAID1.
    CraftDisk(std::shared_ptr< void > transport, craft::client_handle client, craft::volume_id_t vol_id,
              uint64_t client_token, backend_maker make_backend, std::string const& parent_id = {}) :
            ublk_disk(),
            _transport(std::move(transport)),
            _client(std::move(client)),
            _token(client_token),
            _make_backend(std::move(make_backend)),
            _id_str(boost::uuids::to_string(vol_id)) {
        if (!_client) throw std::runtime_error("craft_disk: null client");

        // Self-size EVERYTHING from what login reported -- no out-of-band geometry. lba_size, capacity, AND max_tx
        // are the volume's, conveyed once via login; nothing here re-picks them (see craft::max_tx).
        auto const page_size = craft::lba_size(_client);
        auto const capacity = craft::capacity(_client);
        auto const max_tx = craft::max_tx(_client);
        if (page_size == 0 || (page_size & (page_size - 1)) != 0)
            throw std::runtime_error("craft_disk: lba_size from login is not a power of two");
        if (max_tx < (1u << k_sector_shift)) throw std::runtime_error("craft_disk: max_tx from login too small");
        if (capacity < (1u << k_sector_shift)) throw std::runtime_error("craft_disk: capacity from login too small");

        // CRAFT reads/writes through its own datapath, never the kernel page cache.
        _direct_io = true;

        auto const bs_shift = static_cast< uint8_t >(std::countr_zero(page_size));
        auto& p = *params();
        p.basic.logical_bs_shift = bs_shift;
        p.basic.physical_bs_shift = bs_shift;
        // craft::max_tx(client) is ALREADY the max DATA transfer whose wire reply fits the volume's message bound
        // -- craft_client accounts for the read-reply framing (extent table + data), so the disk just caps to it.
        // max_sectors also cannot exceed the ublk per-tag buffer (ublkpp --max_io_size), which the kernel EINVAL's.
        p.basic.max_sectors = std::min(p.basic.max_sectors, static_cast< uint32_t >(max_tx >> k_sector_shift));
        p.basic.dev_sectors = capacity >> k_sector_shift;
        // Trim to whole logical blocks -- the real device-size constraint. Rounding to max_sectors (as before)
        // silently drops up to a full max IO of capacity whenever it is not a power-of-two divisor of the size.
        uint32_t const sectors_per_block = page_size >> k_sector_shift;
        p.basic.dev_sectors -= (p.basic.dev_sectors % sectors_per_block);

        // DISCARD/WRITE_ZEROES map onto a CRAFT zero write but need exact ublk_param_discard geometry; disabled
        // for this first cut (also rejected defensively in async_iov). TODO: thin zero-write mapping.
        p.types &= ~UBLK_PARAM_TYPE_DISCARD;

        if (!parent_id.empty()) { // GCOVR_EXCL_BR_LINE -- needs a metrics registry; not built in unit tests
            // LCOV_EXCL_START
            _metrics = std::make_unique< UblkCraftMetrics >(parent_id, _id_str, [this] { return metrics_sample(); });
            // LCOV_EXCL_STOP
        }

        DLOGI("craft_disk [vol={}] sectors={} lbs={} max_sectors={} term={}", _id_str, p.basic.dev_sectors, page_size,
              p.basic.max_sectors, craft::term(_client))
    }

    ~CraftDisk() override {
        // A re-login still running owns a gate held IO waits on; the target drains its IO before dropping the disk,
        // so by now nothing waits, but the thread may still be finishing.
        std::thread t;
        {
            std::lock_guard lk{_relogin_mtx};
            t = std::move(_relogin_thread);
        }
        if (t.joinable()) t.join();
    }

    std::string id() const noexcept override { return _id_str; }

    prepare_result prepare(ublksrv_queue const*, int const) override {
        // Nothing to bind: the ring travels with each verb (see the note above), so every queue is served by the
        // same client with no per-queue setup. All prepare does is SIZE the queue's ring for the on-ring data
        // path. The peak delivery-SQE count of one in-flight IO is NOT the replica count: a WRITE is one dLSN
        // broadcast to N replicas (N legs), but the client splits a READ into one sub-read PER horizon segment --
        // up to max_tx/page_size of them -- and issue_plan sends every sub-read to the SAME replica (unicast), so
        // a fully-split read puts max_tx/page_size legs on the ring at once. That read ceiling dominates N, so we
        // size to it (an extra *N would exceed IORING_MAX_ENTRIES at a deep qd, since
        // tgt_ring_depth = qd*(max_sqes_per_io+1)+1). SQ-full still degrades gracefully (ring_delay falls back to
        // inline completion), so this is a "keep it on the ring" ceiling, not a correctness bound. (init_queue
        // also reserves the per-IO cqe_state pool to this.) Called once per queue, plus once as prepare(nullptr,
        // 0) from init_tgt on the setup thread -- the answer is the same either way.
        auto const& bp = params()->basic;
        uint32_t const page = uint32_t{1} << bp.logical_bs_shift; // == lba_size(_client)
        uint64_t const max_io_bytes = static_cast< uint64_t >(bp.max_sectors) << k_sector_shift;
        return prepare_result{.fds = {}, .max_sqes_per_io = std::max< size_t >(1, max_io_bytes / page)};
    }

    disk_task< int > async_iov(ublksrv_queue const* q, ublk_io_data const* data, iovec* iovecs, uint32_t nr_vecs,
                               uint64_t addr) override {
        auto const op = ublksrv_get_op(data->iod);
        if (op == UBLK_IO_OP_FLUSH) co_return 0; // CRAFT IO is durable once acked (quorum-appended)
        if (op == UBLK_IO_OP_DISCARD || op == UBLK_IO_OP_WRITE_ZEROES) co_return -ENOTSUP; // TODO: CRAFT zero write

        bool const is_read = (op == UBLK_IO_OP_READ);

        // Copy the iovec DESCRIPTORS into an sg_list before the first co_await. iov_base points into the kernel-
        // mapped ublk IO buffer and stays valid until ublksrv_complete_io, so the client reads/writes it in place.
        auto sgs = to_sg_list(iovecs, nr_vecs);
        uint64_t const len = sgs.size;

        // Read everything we need off the queue BEFORE the first co_await: `data` belongs to the queue and must
        // not be touched once the client has us suspended. That is the tag (tracing only) and THIS QUEUE'S ring,
        // which we hand to the verb -- we are on the queue thread here, the one that owns and reaps it, which is
        // exactly the affinity craft asks of the caller.
        int const tag = data->tag;
        auto* const ring = q->ring_ptr;

        DLOGT("craft io start [tag:{:#x}] {} addr={} len={}", tag, is_read ? "RD" : "WR", addr, len)
        // A session that ends under us (STALE_TERM: a lease logout, a stand-in, another client's login) is
        // re-established in place when the caller's policy allows it (set_relogin_policy): the IO is held, the
        // client logs in again once it is quiet, and the IO is issued again in the new session. See relogin().
        int retries = 0;
        for (;;) {
            if (_holding.load(std::memory_order_seq_cst)) {
                auto const held = co_await hold(ring);
                if (held == hold_outcome::failed) {
                    DLOGE("craft io -EIO  [tag:{:#x}] {} addr={} len={}: the session ended and was not re-established",
                          tag, is_read ? "RD" : "WR", addr, len)
                    co_return -EIO;
                }
                if (held == hold_outcome::no_sqe) {
                    DLOGE("craft io -EIO  [tag:{:#x}] {} addr={} len={}: no SQE to wait for the re-login", tag,
                          is_read ? "RD" : "WR", addr, len)
                    co_return -EIO;
                }
                continue; // relogged in (or the hold ended before we got to it): check again, then issue
            }
            // Each attempt gets its own copy of the descriptors; they all point at the same ublk buffer. Copied
            // before the attempt is counted, and without letting a throw out: a retry runs in a verb's completion,
            // under the transport's noexcept boundary, and an attempt counted but never issued would keep any
            // re-login from ever seeing the client quiet.
            sisl::sg_list attempt;
            try {
                attempt = sgs;
            } catch (...) {
                DLOGE("craft io -EIO  [tag:{:#x}] {} addr={} len={}: cannot copy the descriptors", tag,
                      is_read ? "RD" : "WR", addr, len)
                co_return -EIO;
            }
            // Dekker with relogin(): it raises _holding and then waits for _inflight to drain, so either it sees
            // this verb counted or this verb sees the hold. Both seq_cst.
            _inflight.fetch_add(1, std::memory_order_seq_cst);
            if (_holding.load(std::memory_order_seq_cst)) {
                _inflight.fetch_sub(1, std::memory_order_seq_cst);
                continue;
            }
            // Await the verb directly (see the on-ring completion note above): runs inline to its first suspension,
            // puts its legs on `ring`, and resumes here on this queue's thread when the reply CQEs finish it.
            auto const res = is_read ? co_await craft::read(_client, ring, addr, len, std::move(attempt))
                                     : co_await craft::write(_client, ring, addr, len, std::move(attempt));

            if (res.has_value()) {
                _inflight.fetch_sub(1, std::memory_order_seq_cst);
                DLOGT("craft io done  [tag:{:#x}] {} result={}", tag, is_read ? "RD" : "WR", res.value())
                co_return static_cast< int >(res.value());
            }
            if (res.error() == std::make_error_condition(std::errc::invalid_argument)) {
                _inflight.fetch_sub(1, std::memory_order_seq_cst);
                DLOGD("craft io EINVAL [tag:{:#x}] {} addr={} len={}", tag, is_read ? "RD" : "WR", addr, len)
                co_return -EINVAL; // misaligned addr/len
            }
            // Issue it again after a re-login: one this failure started, or one already holding (the session's
            // other ops fail as it ends, not all with STALE_TERM). Bounded, so a session that keeps ending fails.
            // Decided while this attempt still counts in _inflight: a re-login can't finish before it has joined,
            // or its old-session error would start a second one (STALE_TERM) or fail the IO although the session
            // came back (another error).
            bool const pending = retries < k_relogin_retries && relogin_pending(res.error());
            _inflight.fetch_sub(1, std::memory_order_seq_cst);
            if (pending) {
                ++retries;
                DLOGD("craft io held [tag:{:#x}] {} addr={} len={} err=[{}]: re-login pending", tag,
                      is_read ? "RD" : "WR", addr, len, res.error().message())
                continue;
            }
            DLOGE("craft io -EIO  [tag:{:#x}] {} addr={} len={} err=[{}]", tag, is_read ? "RD" : "WR", addr, len,
                  res.error().message())
            co_return -EIO; // term fenced / no quorum / replica down / timed out -- the error message says which
        }
    }

    // Blocking IO for the synchronous callers: RAID superblocks (and RAID1's bitmap), read and written while an
    // array is assembled, before any ublk queue exists -- e.g. a RAID0 striped over one craft disk per partition.
    // It uses the client's RINGLESS verbs (the blocking tier: they complete on a craft transport thread, never the
    // caller's) and waits with sync_get, as login does. Do not call it on a ublk queue thread: that queue would
    // stall for the whole round trip.
    io_result sync_iov(uint8_t op, iovec* iovecs, uint32_t nr_vecs, off_t addr) noexcept override {
        if (op == UBLK_IO_OP_FLUSH) return 0; // durable once acked, as in async_iov
        // TODO: CRAFT zero write, as in async_iov.
        if (op == UBLK_IO_OP_DISCARD || op == UBLK_IO_OP_WRITE_ZEROES)
            return std::unexpected(std::make_error_condition(std::errc::operation_not_supported));
        if ((op != UBLK_IO_OP_READ && op != UBLK_IO_OP_WRITE) || addr < 0)
            return std::unexpected(std::make_error_condition(std::errc::invalid_argument));

        bool const is_read = (op == UBLK_IO_OP_READ);
        try {
            auto sgs = to_sg_list(iovecs, nr_vecs);
            uint64_t const len = sgs.size;
            auto const off = static_cast< uint64_t >(addr);
            // Nothing to transfer, past the end of the volume, or more than one request may carry. The kernel bounds
            // async_iov by both; nothing bounds these internal callers (Raid0Disk::sync_iov forwards any length), and
            // craft_client checks only alignment and len != 0. An oversized request would reach a replica that drops
            // the connection over it, so refuse it here.
            if (0 == len || off > capacity() || len > capacity() - off) {
                DLOGE("craft_disk [vol={}] sync {} addr={} len={}: empty or outside the volume ({}B)", _id_str,
                      is_read ? "RD" : "WR", off, len, capacity())
                return std::unexpected(std::make_error_condition(std::errc::invalid_argument));
            }
            if (len > max_tx()) {
                DLOGE("craft_disk [vol={}] sync {} addr={} len={}: larger than max_tx ({}B)", _id_str,
                      is_read ? "RD" : "WR", off, len, max_tx())
                return std::unexpected(std::make_error_condition(std::errc::invalid_argument));
            }

            // Admitted as a verb is (async_iov's Dekker with relogin()): a re-login logs in again only once no verb
            // counts in _inflight, so it never logs in under this one. A sync caller has no ring to wait on, so it
            // is not held through a re-login: one already holding IO fails this request at once.
            _inflight.fetch_add(1, std::memory_order_seq_cst);
            struct admitted {
                std::atomic< uint32_t >& inflight;
                ~admitted() { inflight.fetch_sub(1, std::memory_order_seq_cst); }
            } const counted{_inflight};
            if (_holding.load(std::memory_order_seq_cst)) {
                DLOGE("craft_disk [vol={}] sync {} addr={} len={}: a re-login holds IO", _id_str, is_read ? "RD" : "WR",
                      off, len)
                return std::unexpected(std::make_error_condition(std::errc::io_error));
            }

            auto const res = is_read ? sisl::async::sync_get(craft::read(_client, off, len, std::move(sgs)))
                                     : sisl::async::sync_get(craft::write(_client, off, len, std::move(sgs)));
            if (res.has_value()) return res.value();
            if (res.error() == std::make_error_condition(std::errc::invalid_argument)) {
                DLOGD("craft sync EINVAL {} addr={} len={}", is_read ? "RD" : "WR", off, len)
                return std::unexpected(std::make_error_condition(std::errc::invalid_argument)); // misaligned
            }
            // A session that ended under this request (STALE_TERM) starts a re-login, when the policy allows one,
            // as async_iov does. Started while this request still counts in _inflight, so the re-login can't finish
            // before it leaves. This request still fails (no ring to be held on); later ones run in the new session.
            (void)relogin_pending(res.error());
            DLOGE("craft_disk [vol={}] sync {} addr={} len={} failed: {}", _id_str, is_read ? "RD" : "WR", off, len,
                  res.error().message())
            return std::unexpected(std::make_error_condition(std::errc::io_error));
        } catch (std::exception const& e) { // LCOV_EXCL_START -- sync_get rethrows what the verb threw;
            // sync_iov is noexcept, so nothing may escape it: log the exception and return io_error.
            DLOGE("craft_disk [vol={}] sync {} addr={} threw: {}", _id_str, is_read ? "RD" : "WR", addr, e.what())
        } catch (...) {
            DLOGE("craft_disk [vol={}] sync {} addr={} threw a non-standard exception", _id_str, is_read ? "RD" : "WR",
                  addr)
        }
        return std::unexpected(std::make_error_condition(std::errc::io_error));
        // LCOV_EXCL_STOP
    }

    void probe_tick(ublksrv_queue const* q) noexcept override {
        // Idle queue: no read/write to piggyback the commit watermark on. Drive a keep_alive at every leg (one
        // outstanding each) so the session does not expire -- the client's timer-less liveness mechanism. Fire it
        // on THIS queue's ring: the legs are detached, so this never blocks the queue thread, and they complete
        // as foreign CQEs that our own run_queue_loop reaps. The one-outstanding-per-leg collapse is client-wide,
        // not per queue, so with several idle queues whichever gets there first fires the leg on its own ring and
        // the rest find it already outstanding. A null ring is craft's blocking tier (the ringless overload
        // passes exactly that), so a caller without a queue still drives liveness, just off-ring.
        // Not while a re-login holds IO: the client must stay quiet until it logs in again. Admitted as a verb is
        // (async_iov's Dekker with relogin()), so a re-login that saw the client quiet never overlaps keep_alives
        // fired after its check; once fired, their legs are detached legs, which it waits for.
        if (_holding.load(std::memory_order_seq_cst)) return;
        _inflight.fetch_add(1, std::memory_order_seq_cst);
        if (!_holding.load(std::memory_order_seq_cst)) craft::drive_keepalives(_client, q ? q->ring_ptr : nullptr);
        _inflight.fetch_sub(1, std::memory_order_seq_cst);
    }

    void set_relogin_policy(craft_disk::relogin_policy policy) {
        std::lock_guard lk{_relogin_mtx};
        _policy = std::move(policy);
    }

    uint64_t relogins() const { return _relogins.load(std::memory_order_relaxed); }

    std::error_condition replace_member(craft::peer_id_t const& old_id, craft::replica_endpoint const& member) {
        // Not concurrently with a re-login's login (craft's contract): wait for it. From the start, so the members
        // it validates against are the ones it swaps in.
        std::lock_guard admin{_admin_mtx};
        // Validate against the client's members BEFORE building a backend: the TCP maker re-points the transport's
        // slot, so a swap the client then rejects would leave the transport and the client disagreeing.
        auto const ids = craft::member_ids(_client);
        if (std::find(ids.begin(), ids.end(), old_id) == ids.end())
            return std::make_error_condition(std::errc::no_such_device);
        for (auto const& id : ids)
            if (id == member.id && id != old_id) return std::make_error_condition(std::errc::invalid_argument);
        // The TCP maker parses member.addr ("host:port") and throws on a malformed one; replace_member reports
        // errors as codes only (craft_disk.hpp), and its caller is a health-check thread, so a bad address from
        // the control plane must not escape as an exception (std::terminate would take the whole device down).
        auto backend = std::shared_ptr< craft::craft_replica >{};
        try {
            backend = _make_backend ? _make_backend(old_id, member) : nullptr;
        } catch (std::exception const& e) {
            DLOGE("craft_disk [vol={}] replace member {}: cannot build a backend for {}: {}", _id_str,
                  boost::uuids::to_string(old_id), member.addr, e.what())
            return std::make_error_condition(std::errc::invalid_argument);
        }
        if (!backend) return std::make_error_condition(std::errc::operation_not_supported);
        auto const err = craft::replace_member(_client, old_id, std::move(backend));
        if (err) {
            DLOGW("craft_disk [vol={}] replace member {} -> {} ({}) failed: {}", _id_str,
                  boost::uuids::to_string(old_id), boost::uuids::to_string(member.id), member.addr, err.message())
        } else {
            DLOGI("craft_disk [vol={}] replaced member {} -> {} ({})", _id_str, boost::uuids::to_string(old_id),
                  boost::uuids::to_string(member.id), member.addr)
        }
        return err;
    }

    // The client's route is replaced by a login, and read here without craft's own synchronization: so not while a
    // re-login's login (or a swap) runs, which hold _admin_mtx.
    std::vector< craft_disk::member_state > member_states() const {
        std::lock_guard admin{_admin_mtx};
        return member_states_locked();
    }

    // What the metrics report (each observer is safe while IO is in flight; the route's, only under _admin_mtx).
    // commit_lsn is the tracker's atomic frontier, which a login resets in place; all_committed_lsn and the members'
    // states read the route, which a login replaces.
    UblkCraftMetrics::snapshot metrics_sample() const {
        UblkCraftMetrics::snapshot s;
        s.commit_lsn = craft::commit_lsn(_client);
        std::lock_guard admin{_admin_mtx};
        s.all_committed_lsn = craft::all_committed_lsn(_client);
        for (auto const& m : member_states_locked()) {
            ++s.members;
            if (!m.caught_up) ++s.members_catching_up;
        }
        return s;
    }

private:
    std::vector< craft_disk::member_state > member_states_locked() const {
        std::vector< craft_disk::member_state > out;
        auto const ids = craft::member_ids(_client);
        for (std::size_t i = 0; i < ids.size(); ++i)
            out.push_back({ids[i], craft::route_caught_up(_client, i)});
        return out;
    }

    // ── re-login: re-establish a session that ended under the device, without failing its IO ──
    //
    // A verb fails STALE_TERM -> relogin_pending() raises _holding and starts relogin() on its own thread. From then
    // on async_iov issues nothing: new IO and the IO that failed wait in hold(), each on its own queue's ring
    // (sync_iov, with no ring to wait on, fails at once).
    // relogin() waits until the client is quiet (no verb running, no detached leg; the queues keep reaping), asks the
    // policy, logs in, then lowers _holding and writes the gate's eventfd. Every held IO wakes on its own queue thread
    // and is issued again in the new session -- a write too: the login that ended the old session kept it or declared
    // it Empty, so writing it again is a plain retry. Without a policy, or when it declines or the login fails, the
    // held IO fails EIO, and for k_relogin_backoff a STALE_TERM fails at once instead of starting another try.
    static constexpr int k_relogin_retries = 2;
    static constexpr auto k_quiet_timeout = std::chrono::seconds{30};
    static constexpr auto k_relogin_backoff = std::chrono::seconds{5};

    // One re-login's outcome. Held IO polls fd on its own ring; relogin() sets ok, then writes fd once (it stays
    // readable, so a poll added after the write completes at once). The last holder closes it.
    struct relogin_gate {
        int fd{-1};
        std::atomic< bool > ok{false};
        relogin_gate() : fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
        ~relogin_gate() {
            if (fd >= 0) ::close(fd);
        }
        relogin_gate(relogin_gate const&) = delete;
        relogin_gate& operator=(relogin_gate const&) = delete;
    };

    enum class hold_outcome { relogged_in, failed, no_sqe };

    // Wait on this queue's ring until the current re-login ends. relogged_in also when there is none any more.
    sisl::async::light_task< hold_outcome > hold(::io_uring* ring) {
        std::shared_ptr< relogin_gate > gate;
        {
            std::lock_guard lk{_relogin_mtx};
            gate = _gate;
        }
        if (!gate) co_return hold_outcome::relogged_in; // it ended between the check and here
        auto* sqe = ::io_uring_get_sqe(ring);
        if (!sqe) {
            (void)::io_uring_submit(ring);
            sqe = ::io_uring_get_sqe(ring);
        }
        if (!sqe) co_return hold_outcome::no_sqe;
        sisl::async::cqe_awaitable ev;
        ::io_uring_prep_poll_add(sqe, gate->fd, POLLIN);
        ::io_uring_sqe_set_data64(sqe, sisl::async::encode_managed_user_data(&ev));
        (void)co_await ev;
        co_return gate->ok.load(std::memory_order_acquire) ? hold_outcome::relogged_in : hold_outcome::failed;
    }

    // After a failed verb: is a re-login holding IO now? Starts one on STALE_TERM, if allowed.
    bool relogin_pending(std::error_condition const& err) {
        std::lock_guard lk{_relogin_mtx};
        if (_holding.load(std::memory_order_seq_cst)) return true;
        if (err != craft::make_error_condition(craft::craft_error::STALE_TERM)) return false;
        if (!_policy) return false;
        if (std::chrono::steady_clock::now() < _retry_after) return false;
        // This runs in a verb's completion, under the transport's noexcept boundary: nothing may escape. A failure
        // to start the re-login (no memory, no thread) undoes the hold and backs off, and the IO fails as without a
        // policy. No IO can be waiting on the gate yet: hold() takes it under this mutex.
        try {
            auto gate = std::make_shared< relogin_gate >();
            if (gate->fd < 0) {
                DLOGE("craft_disk [vol={}] session ended; cannot re-login: eventfd: {}", _id_str, errno)
                _retry_after = std::chrono::steady_clock::now() + k_relogin_backoff;
                return false;
            }
            // _holding is lowered only under this mutex, after the thread's last use of it, so a finished thread
            // joins at once.
            if (_relogin_thread.joinable()) _relogin_thread.join();
            _gate = std::move(gate);
            // Raised before the thread starts: it checks for quiet at once, and a verb must not slip past the hold.
            _holding.store(true, std::memory_order_seq_cst);
            DLOGW("craft_disk [vol={}] session ended (term {}): holding IO to log in again", _id_str,
                  craft::term(_client))
            _relogin_thread = std::thread([this] { relogin(); });
            return true;
        } catch (std::exception const& e) {
            DLOGE("craft_disk [vol={}] session ended; cannot start a re-login: {}", _id_str, e.what())
        } catch (...) { DLOGE("craft_disk [vol={}] session ended; cannot start a re-login", _id_str) }
        _gate.reset();
        _holding.store(false, std::memory_order_seq_cst);
        _retry_after = std::chrono::steady_clock::now() + k_relogin_backoff;
        return false;
    }

    void relogin() {
        bool ok = false;
        auto const deadline = std::chrono::steady_clock::now() + k_quiet_timeout;
        bool quiet = false;
        while (std::chrono::steady_clock::now() < deadline) {
            if (_inflight.load(std::memory_order_seq_cst) == 0 && craft::detached_legs(_client) == 0) {
                quiet = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        if (!quiet) {
            DLOGE("craft_disk [vol={}] not quiet after {}s (verbs {}, detached legs {}); not logging in again", _id_str,
                  k_quiet_timeout.count(), _inflight.load(), craft::detached_legs(_client))
        } else {
            bool approved = false;
            // Nothing may escape this thread (std::terminate): copying the policy can throw too (its callable's copy).
            // The copy is taken under the mutex and called without it, so a slow policy holds nothing up.
            try {
                craft_disk::relogin_policy policy;
                {
                    std::lock_guard lk{_relogin_mtx};
                    policy = _policy;
                }
                approved = policy && policy();
            } catch (std::exception const& e) {
                DLOGE("craft_disk [vol={}] re-login policy threw: {}", _id_str, e.what())
            } catch (...) {
                DLOGE("craft_disk [vol={}] re-login policy threw a non-standard exception: counted as declined",
                      _id_str)
            }
            if (!approved) {
                DLOGW("craft_disk [vol={}] re-login declined: failing the held IO", _id_str)
            } else {
                std::lock_guard admin{_admin_mtx};
                auto const old_term = craft::term(_client);
                try {
                    auto const st = sisl::async::sync_get(craft::login(_client, _token));
                    ok = st.has_value();
                    if (ok) {
                        _relogins.fetch_add(1, std::memory_order_relaxed);
                        DLOGI("craft_disk [vol={}] logged in again: term {} -> {}", _id_str, old_term,
                              craft::term(_client))
                    } else {
                        DLOGE("craft_disk [vol={}] re-login failed: {}", _id_str, st.error().message())
                    }
                } catch (std::exception const& e) {
                    DLOGE("craft_disk [vol={}] re-login threw: {}", _id_str, e.what())
                } catch (...) { DLOGE("craft_disk [vol={}] re-login threw a non-standard exception", _id_str) }
            }
        }
        std::shared_ptr< relogin_gate > gate;
        {
            std::lock_guard lk{_relogin_mtx};
            gate = std::move(_gate);
            gate->ok.store(ok, std::memory_order_release); // the login's effects happen-before a holder that sees it
            if (!ok) _retry_after = std::chrono::steady_clock::now() + k_relogin_backoff;
            _holding.store(false, std::memory_order_seq_cst);
        }
        uint64_t const one = 1;
        if (::write(gate->fd, &one, sizeof(one)) != static_cast< ssize_t >(sizeof(one)))
            DLOGE("craft_disk [vol={}] cannot wake the held IO: eventfd write: {}", _id_str, errno)
    }

    // TEARDOWN ORDER (members destroyed in reverse of declaration): _client first (releases its replica refs),
    // then _transport (the cluster handle drains the transport's worker pools while it still owns every replica).
    std::shared_ptr< void > _transport; // opaque cluster keep-alive; must outlive _client
    craft::client_handle _client;
    uint64_t const _token;       // the session-ownership token a re-login presents again
    backend_maker _make_backend; // null: the transport cannot add a member
    std::string _id_str;

    std::atomic< bool > _holding{false};   // a re-login holds IO (see relogin_pending)
    std::atomic< uint32_t > _inflight{0};  // verbs running (async_iov, sync_iov, probe_tick's keep_alives)
    std::atomic< uint64_t > _relogins{0};  // successful re-logins
    std::mutex _relogin_mtx;               // _gate, _policy, _retry_after, _relogin_thread; lowering _holding
    std::shared_ptr< relogin_gate > _gate; // the running re-login's; null when none
    craft_disk::relogin_policy _policy;    // null: never log in again (STALE_TERM fails the IO)
    std::chrono::steady_clock::time_point _retry_after{};
    std::thread _relogin_thread;
    // A re-login's login vs replace_member (craft: not concurrent), and both vs the route's observers
    // (member_states(), metrics_sample()). mutable: the observers are const.
    mutable std::mutex _admin_mtx;
    // Declared last, so destroyed first: its gather callback reads _client.
    std::unique_ptr< UblkCraftMetrics > _metrics;
};

// craft::make_client's `max_inflight` is the AGGREGATE in-flight bound across every queue, so a blk-mq driver
// owes it nr_hw_queues x qdepth. It is not just a statistic: it sizes the dLSN tracker's winner-scan tripwire,
// and a read whose unresolved-dLSN window exceeds that cap is FENCED rather than served -- undersize it and
// deep-queue reads can fail spuriously. Both options belong to ublkpp_tgt's group, which a unit test or the fio
// engine does not enable (there are no ublk queues there either); fall back to craft's own default in that case.
constexpr uint32_t k_default_max_inflight = 128; // == craft::make_client's default

uint32_t aggregate_inflight() {
    if (!SISL_OPTIONS.count("nr_hw_queues") || !SISL_OPTIONS.count("qdepth")) return k_default_max_inflight;
    auto const queues = uint32_t{SISL_OPTIONS["nr_hw_queues"].as< uint16_t >()};
    auto const qdepth = uint32_t{SISL_OPTIONS["qdepth"].as< uint16_t >()};
    if (queues == 0 || qdepth == 0) return k_default_max_inflight;
    return queues * qdepth;
}

// Log the client in on the setup thread (off any reactor), or throw. Returns the logged-in handle.
craft::client_handle login_or_throw(craft::client_handle client, uint64_t token, char const* what) {
    auto const st = sisl::async::sync_get(craft::login(client, token));
    if (!st.has_value()) throw std::runtime_error(fmt::format("{}: login failed: {}", what, st.error().message()));
    return client;
}

} // namespace

// ── factories: fold the builder in, log in, then hand the disk a logged-in client + the cluster keep-alive ──

disk_handle make_craft_disk_local(craft::volume_id_t vol_id, uint32_t n, uint32_t page_size, uint64_t capacity,
                                  uint32_t max_tx, uint64_t client_token, std::string const& parent_id) {
    // `max_tx` configures the in-process volume here; the disk reads it back via craft::max_tx(client) after
    // login, so the device geometry is single-sourced from the client, never re-picked.
    return make_craft_disk_local(craft::make_local_cluster(vol_id, n, page_size, capacity, max_tx), vol_id,
                                 client_token, parent_id);
}

disk_handle make_craft_disk_local(std::shared_ptr< craft::local_cluster > cluster, craft::volume_id_t vol_id,
                                  uint64_t client_token, std::string const& parent_id) {
    if (!cluster) throw std::runtime_error("make_craft_disk_local: null cluster");
    auto client = login_or_throw(craft::make_client(craft::backends(cluster), /*leader=*/0, aggregate_inflight()),
                                 client_token, "make_craft_disk_local");
    // The in-process cluster has a fixed set of replicas: a "new" member can only be one of them (re-pointing a
    // slot at it), which is what the reference model can serve. Weak: the disk already owns the cluster.
    std::weak_ptr< craft::local_cluster > weak = cluster;
    auto make_backend = [weak](craft::peer_id_t const&,
                               craft::replica_endpoint const& m) -> std::shared_ptr< craft::craft_replica > {
        auto c = weak.lock();
        if (!c) return nullptr;
        for (auto const& b : craft::backends(c))
            if (craft::backend_id(b) == m.id) return b;
        return nullptr;
    };
    return std::make_shared< CraftDisk >(std::static_pointer_cast< void >(cluster), std::move(client), vol_id,
                                         client_token, std::move(make_backend), parent_id);
}

disk_handle make_craft_disk_tcp(std::vector< craft::replica_endpoint > members, craft::volume_id_t vol_id,
                                uint64_t client_token, std::string const& parent_id) {
    // No max_tx here: the SERVER's volume defines it, and the disk reads it via craft::max_tx(client) after login.
    auto cluster = craft::make_tcp_cluster(members, vol_id);
    auto client = login_or_throw(craft::make_client(craft::backends(cluster), /*leader=*/0, aggregate_inflight()),
                                 client_token, "make_craft_disk_tcp");
    std::weak_ptr< craft::tcp_cluster > weak = cluster;
    auto make_backend = [weak](craft::peer_id_t const& old_id,
                               craft::replica_endpoint const& m) -> std::shared_ptr< craft::craft_replica > {
        auto c = weak.lock();
        return c ? craft::replace_tcp_member(c, old_id, m) : nullptr;
    };
    return std::make_shared< CraftDisk >(std::static_pointer_cast< void >(cluster), std::move(client), vol_id,
                                         client_token, std::move(make_backend), parent_id);
}

namespace craft_disk {

std::error_condition replace_member(ublk_disk& disk, craft::peer_id_t const& old_id,
                                    craft::replica_endpoint const& member) {
    auto* const cd = dynamic_cast< CraftDisk* >(&disk);
    if (!cd) return std::make_error_condition(std::errc::invalid_argument);
    return cd->replace_member(old_id, member);
}

std::error_condition set_relogin_policy(ublk_disk& disk, relogin_policy policy) {
    auto* const cd = dynamic_cast< CraftDisk* >(&disk);
    if (!cd) return std::make_error_condition(std::errc::invalid_argument);
    cd->set_relogin_policy(std::move(policy));
    return {};
}

uint64_t relogins(ublk_disk const& disk) {
    auto const* const cd = dynamic_cast< CraftDisk const* >(&disk);
    return cd ? cd->relogins() : 0;
}

std::vector< member_state > member_states(ublk_disk const& disk) {
    auto const* const cd = dynamic_cast< CraftDisk const* >(&disk);
    return cd ? cd->member_states() : std::vector< member_state >{};
}

} // namespace craft_disk

} // namespace ublkpp

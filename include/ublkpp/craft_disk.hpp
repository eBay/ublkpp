#pragma once

// craft_disk: a ublkpp leaf disk (ublkpp::ublk_disk) that exposes a CRAFT volume as a ublk block device
// (/dev/ublkbN). It drives a craft_client (login / dLSN-stamped quorum writes / horizon reads) over a set of
// replicas that the factory assembles for you -- either an in-process reference cluster (no servers, no wire)
// or a set of remote replica servers over TCP.
//
// The disk OWNS its transport + client and self-configures its geometry from what login reports (capacity /
// block size), so a consumer names only the transport + volume and gets a device back. Construction throws
// std::runtime_error on failure (bad geometry, login failure), matching ublkpp's other leaf-disk factories.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include <ublkpp/drivers.hpp> // disk_handle

#include <craft/types.hpp> // craft::volume_id_t, craft::replica_endpoint
#include <craft/wire.hpp>  // craft::wire::k_default_max_tx (the single-sourced volume max-transfer default)

namespace craft {
class local_cluster; // <craft/local.hpp>
} // namespace craft

namespace ublkpp {

// A caller-chosen session-ownership token (see CRAFT's client_token). Any unique value; admission is the
// transport's job, so the token is just the owner identity.
inline constexpr uint64_t k_craft_default_token = 0xC0FFEEULL;

// In-process REFERENCE cluster: `n` replicas serving `vol_id` at `page_size` bytes/block, `capacity` bytes,
// entirely in this process (no servers, no wire). The self-contained path -- ideal for bringing up a device
// against the model. Links craft_reference. `max_tx` configures the reference volume's max transfer; the disk
// self-sizes its geometry from craft::max_tx(client) after login, so it is single-sourced from the volume.
disk_handle make_craft_disk_local(craft::volume_id_t vol_id, uint32_t n = 3, uint32_t page_size = 4096,
                                  uint64_t capacity = uint64_t{1} << 30,
                                  uint32_t max_tx = craft::wire::k_default_max_tx,
                                  uint64_t client_token = k_craft_default_token, std::string const& parent_id = {});

// The same, over an in-process cluster the caller already built (craft::make_local_cluster), so several clients can
// share it -- e.g. a test where another client's login ends this disk's session. `vol_id` names the disk.
disk_handle make_craft_disk_local(std::shared_ptr< craft::local_cluster > cluster, craft::volume_id_t vol_id,
                                  uint64_t client_token = k_craft_default_token, std::string const& parent_id = {});

// REMOTE replica servers over TCP. `members` are the {peer id, "host:port"} endpoints (index 0 is the leader
// you first log in to); ALL geometry (capacity / block size / max transfer) comes from the server's login
// response, so there is no max_tx to pass -- the server's volume defines it. A member's `credential` makes every
// connection to it AUTH first, fail-closed; a refusal is final for this disk, so re-create it from fresh attach info.
// A non-empty `parent_id` (normally the volume id) turns on the disk's Prometheus metrics (ublk_craft_*, entity = the
// disk's vol_id): commit frontier, lowest member commit_lsn, member count, and members still catching up.
disk_handle make_craft_disk_tcp(std::vector< craft::replica_endpoint > members, craft::volume_id_t vol_id,
                                uint64_t client_token = k_craft_default_token, std::string const& parent_id = {});

namespace craft_disk {

// A replica move while the device serves IO: member `old_id` is replaced by `member` (its id, "host:port" and
// credential), keeping the same slot. Writes issued from now on reach the new member; it serves reads only once it
// has caught up through server-side resync (until then reads route around it). IO in flight to the old member
// finishes there. Safe to call from any thread while the queues run, but not concurrently with itself for the same
// disk. Never throws; errors are returned:
//   invalid_argument        `disk` is not a craft disk, `member` is already another member, or `member.addr` is not
//                           a valid "host:port" for the TCP transport;
//   no_such_device          `old_id` is not a member;
//   operation_not_supported the disk's transport cannot reach a new endpoint (the in-process reference cluster only
//                           knows its own replicas).
std::error_condition replace_member(ublk_disk& disk, craft::peer_id_t const& old_id,
                                    craft::replica_endpoint const& member);

// Whether to take the volume back after the session ended under the device. Called on a craft disk's own thread, with
// IO held, once per re-login attempt; it may block (e.g. ask the control plane whether this host still owns the
// volume). true: log in again. A throw counts as false.
using relogin_policy = std::function< bool() >;

// Re-establish a session that ends under a live device instead of failing its IO. When a verb fails STALE_TERM (a
// lease logout, a stand-in, or another client's login), the disk holds new and failed IO, waits until the client is
// quiet, asks `policy`, logs in again with its token, and issues the held IO again in the new session -- a write
// too, as a retry. If `policy` declines, the login fails, or the client does not go quiet within 30 s, the held IO
// fails EIO, and for the next 5 s a STALE_TERM fails at once. Without a policy (the default) STALE_TERM fails the
// IO as before. The BM accepts any client's login, so `policy` is what keeps this disk from taking the volume back
// from a host it moved to. Any thread. invalid_argument if `disk` is not a craft disk.
std::error_condition set_relogin_policy(ublk_disk& disk, relogin_policy policy);

// Successful re-logins since the disk was built (0 if `disk` is not a craft disk).
uint64_t relogins(ublk_disk const& disk);

// One entry per member slot: the member's id and whether it has caught up (serves reads for everything it should).
// Empty if `disk` is not a craft disk. For resync status reporting. Waits for a re-login's login or a member swap in
// progress (both replace what it reads), as the disk's metrics do.
struct member_state {
    craft::peer_id_t id;
    bool caught_up{false};
};
std::vector< member_state > member_states(ublk_disk const& disk);

} // namespace craft_disk

} // namespace ublkpp

// WebTransport (RNA) layer for the clean C11 host.
//
// The engine's rbx_wasm_rna_* imports are implemented here.  Host-to-engine
// notifications (on_connect_success, on_receive_ring_slot, ...) go through a
// signal callback that the host wires to its embind/deferred-call bridge; no
// wasm table index or guest address is hardcoded in this layer.
#ifndef WEBLOX_WEBTRANSPORT_H
#define WEBLOX_WEBTRANSPORT_H

#include "host.h"

#include <stdbool.h>
#include <stddef.h>

typedef void (*wt_signal_fn)(const char* name, const u32* args, u32 argc);

bool wt_init(void);
void wt_shutdown(void);

// Drive QUIC/h3 I/O and feed received data into the engine's receive ring.
void wt_pump(void);

// Start a connection from host code, the same client the engine's
// `rbx_wasm_rna_connect_js` import starts.  The engine's network thread is
// the only caller in a real client (measured 2026-12-03), so this is the way
// to exercise the gated join without that thread.  Returns false when no
// backend or no free slot.  Events go through wt_set_signal().
bool wt_connect(const char* url);

// Install the host-to-engine callback sink (usually embind deferred calls).
void wt_set_signal(wt_signal_fn fn);

u32 wt_active_connections(void);

// Cumulative datagram counters.  `[gap]` prints their delta since the last
// present so a spike can be tied to replication traffic rather than guessed at.
typedef struct {
  unsigned long long datagrams_in;
  unsigned long long bytes_in;
  unsigned long long datagrams_out;
  unsigned long long bytes_out;
} weblox_wt_dgram_stats;

void weblox_wt_get_dgram_stats(weblox_wt_dgram_stats* out);

// Print the [net] health line(s): per-connection stream/ring totals and a
// WARNING for any server stream whose data has stopped reaching the engine.
void weblox_wt_net_report(void);

// Strip the one-byte WebTransport datagram prefix.  Returns 1 when `data` is a
// framed RbxTransport datagram, 0 when it is too short or the prefix is not the
// CONNECT stream's zero.  `payload`/`payload_len` are optional outputs.
int weblox_wt_datagram_payload(const unsigned char* data, size_t len,
                               const unsigned char** payload,
                               size_t* payload_len);

// Framing regression check, run by `weblox --self-test`.
int weblox_wt_datagram_selftest(void);

// Compare a peer certificate SHA-256 (lowercase hex) with pins from joinScript.
bool wt_pin_matches(u32 connection_id, const unsigned char* digest, size_t len);

// Run queued host-to-engine transport callbacks whose owner is the calling
// thread.  WebClient.js runs every rbx_wasm_rna_on_* callback in the realm
// that created the transport (usually the WasmRna worker), not on main; a
// worker services this from its wait loop and harness loop.
void weblox_wt_dispatch_pending(void);

// Serialise guest ring access (the engine reads/writes the receive ring's
// head/tail counters) against `wt_pump`'s writes into the same ring.  The
// engine's callbacks run on its WasmRna worker; without this, main can write a
// slot while the owner callback copies the counters.
void weblox_wt_lock(void);
void weblox_wt_unlock(void);

#endif

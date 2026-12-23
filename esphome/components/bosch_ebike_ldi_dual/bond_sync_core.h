#pragma once

// The bond sync protocol logic (see esphome/SHARED_IDENTITY.md, "Automatic sync
// between bridges"): what to send when, which received entries to apply, how a
// local change is recognized and recorded.
//
// Like bond_sync_proto.h this file has no ESPHome and no NimBLE includes. Every
// outside effect (the bond store, the network, the clock, the preference, the
// log) goes through the small CoreHost interface below, so tests/esphome/ can
// run the real logic on a host with fakes behind that interface and let several
// bridges talk to each other. BondSync (bond_sync.cpp) is the implementation of
// CoreHost on the device. Duplicated in the sibling component (the two cannot
// share source files); keep both copies identical apart from the namespace.

#include "bond_sync_proto.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <new>
#include <string>

namespace esphome {
namespace bosch_ebike_ldi_dual {
namespace bond_sync {

enum class ApplyResult : uint8_t {
  APPLIED,   // done
  DEFERRED,  // that bike is connected: try again later
  FAILED,    // a store operation failed: try again a few times
  INVALID,   // the entry cannot be used on this bridge: drop it
};

enum class Level : uint8_t { DEBUG, INFO, WARN, ERROR };

// What the bridge component provides for the bond store. All methods run on the
// ESPHome main loop task, never on the NimBLE host task.
class StoreHost {
 public:
  virtual ~StoreHost() = default;
  // True once the NimBLE host has synced; before that the store must not be
  // touched.
  virtual bool sync_ready() = 0;
  // Every bond in the store that has both records, with its slot (NO_SLOT if
  // it has none). False if the store cannot be read now.
  virtual bool sync_collect(std::vector<LocalBike> &out) = 0;
  // Writes one bike's records into the store (not its slot).
  virtual ApplyResult sync_write(const Entry &e) = 0;
  // Deletes one bike's bond and its slot assignment. APPLIED if it is gone,
  // also when there was nothing to delete.
  virtual ApplyResult sync_remove(const uint8_t *addr) = 0;
  // Number of eBike slots this component has (1 = no slot handling needed).
  virtual int sync_slots() = 0;
  // Puts the bikes into the slots the table resolves to (two-bike component).
  virtual ApplyResult sync_assign_slots(const std::vector<SlotAssign> &assign) = 0;
  // After a batch of writes/deletes: refresh advertising (the whitelist).
  virtual void sync_done() = 0;
  // A link exists that is not encrypted yet, so a pairing may be under way.
  virtual bool sync_pairing_in_progress() = 0;
};

// What the protocol logic needs on top: network, clock, persistence, log.
class CoreHost : public StoreHost {
 public:
  // Wall clock in seconds since 1970, 0 if there is none or it is not valid.
  virtual uint32_t sync_unix_time() = 0;
  // A time source is configured (its time may not be valid yet).
  virtual bool sync_has_time_source() = 0;
  virtual void sync_random(uint8_t *out, size_t len) = 0;
  virtual size_t sync_peer_count() = 0;
  // IPv4 address (network order) of peer `i`, 0 while it is not resolved.
  virtual uint32_t sync_peer_ip(size_t i) = 0;
  // False if there is no socket or the send failed.
  virtual bool sync_send(uint32_t ip, const uint8_t *data, size_t len) = 0;
  // `flush`: write to flash now, not at the next ESPHome flash interval.
  virtual void sync_save(const Table &t, bool flush) = 0;
  virtual void sync_log(Level level, const char *msg) = 0;
};

// Wrap-safe "has `at` passed".
inline bool due(uint32_t now, uint32_t at) { return (int32_t) (now - at) >= 0; }

// "At most once per period per sender", for log lines and replies; a small
// table, the oldest sender is forgotten first.
class RateTable {
 public:
  bool allow(uint32_t ip, uint32_t now, uint32_t period_ms) {
    S *slot = nullptr;
    for (S &s : this->s_) {
      if (s.used && s.ip == ip) {
        slot = &s;
        break;
      }
    }
    if (slot != nullptr) {
      if (!due(now, slot->at + period_ms)) return false;
    } else {
      for (S &s : this->s_) {
        if (!s.used) {
          slot = &s;
          break;
        }
      }
      if (slot == nullptr) {
        slot = &this->s_[0];
        for (S &s : this->s_) {
          if (now - s.at > now - slot->at) slot = &s;
        }
      }
    }
    slot->used = true;
    slot->ip = ip;
    slot->at = now;
    return true;
  }

 private:
  struct S {
    uint32_t ip{0};
    uint32_t at{0};
    bool used{false};
  };
  S s_[4];
};

class Core {
 public:
  // Wait before the first look at the store after mark_dirty(): a pairing
  // writes its records over a second or so after the encryption event.
  static constexpr uint32_t DIRTY_DELAY_MS = 3000;
  // A changed store must be seen twice this far apart before it is committed.
  static constexpr uint32_t CONFIRM_MS = 1500;
  // A bridge without saved state keeps a local change to itself for up to this
  // many resend intervals, to hear the others first (see join_waiting_()).
  static constexpr uint32_t JOIN_INTERVALS = 3;
  // After a re-pairing request or a connection that dropped while pairing, a
  // vanished bond is not recorded as deleted for this long: the pairing may
  // still complete and bring the bond back. Longer than the Security Manager's
  // own 30 s pairing timeout, which also covers a confirmation on the bike's
  // display. While a link that is not encrypted yet exists, the hold goes on.
  static constexpr uint32_t PAIRING_HOLD_MS = 35 * 1000;
  static constexpr uint32_t LINK_HOLD_CAP_MS = 120 * 1000;
  static constexpr uint32_t REPLY_MIN_MS = 5 * 1000;
  static constexpr uint32_t LOG_LIMIT_MS = 60 * 1000;
  static constexpr uint32_t APPLY_DEFER_RETRY_MS = 500;
  static constexpr uint32_t APPLY_FAIL_RETRY_MS = 10 * 1000;
  static constexpr uint8_t APPLY_MAX_FAILURES = 3;
  static constexpr uint32_t NO_PEER_RETRY_MS = 2000;
  // A received generation this close to the top of the u32 range is refused:
  // no change could be made above it any more.
  static constexpr uint32_t GEN_LIMIT = UINT32_MAX - (1u << 20);
  static constexpr uint32_t TIME_AHEAD_S = 24 * 3600;
  static constexpr uint32_t TIME_WARN_MS = 10 * 60 * 1000;

  Core(CoreHost *host, uint8_t kind) : host_(host), kind_(kind) {}

  void set_identity(const uint8_t *mac) { std::memcpy(this->own_mac_, mac, 6); }
  void set_key(const uint8_t *key) { std::memcpy(this->key_, key, KEY_LEN); }
  void set_interval_ms(uint32_t ms) { this->interval_ms_ = ms; }
  // The persisted table, if there was one. A bridge without (first boot with
  // sync, an erased flash, a preference layout from another firmware) counts
  // as "fresh".
  void load(const Table &t, bool loaded) {
    this->table_ = t;
    this->loaded_ = loaded;
    this->fresh_ = !loaded;
  }
  // The static `bonds:` import ran at this boot: whatever it left in the store
  // is the seed (generation 0, zero origin), not a local change.
  void note_seeded() { this->seeded_ = true; }
  // The bond store may have changed. Safe from the NimBLE host task: it only
  // sets a flag; loop() does the work.
  void mark_dirty() { this->dirty_.store(true); }
  // A pairing is under way or just failed (re-pairing request, a connection
  // that dropped before encryption): hold back recording a deletion for a
  // moment. Safe from the NimBLE host task.
  void note_pairing_activity(uint32_t now) {
    // One word, 0 = no hold: the deadline wraps like millis() does, and a
    // separate "is set" flag could not be told apart from an old deadline.
    uint32_t d = now + PAIRING_HOLD_MS;
    this->hold_deadline_.store(d == 0 ? 1 : d);
  }
  // An explicit deletion (clear_bonding) is not a failed pairing: no hold.
  void clear_pairing_hold() { this->hold_deadline_.store(0); }

  const Table &table() const { return this->table_; }
  uint32_t clock() const { return this->table_.clock; }
  bool baseline_done() const { return this->baseline_done_; }
  bool heard_peer() const { return this->heard_; }
  size_t pending_count() const { return this->pending_.size(); }
  bool local_check_pending() const { return this->dirty_.load() || this->check_scheduled_ || this->candidate_valid_; }

  // Records the store as the starting point on the first boot (not a change).
  // Called by the component before it reads datagrams.
  void ensure_baseline(uint32_t now);
  // One authenticated-or-not datagram from `src_ip` (network order).
  void on_datagram(uint32_t now, uint32_t src_ip, const char *src_text, const uint8_t *data, size_t len);
  // `online`: the socket exists, so sending is possible. `link`: the network
  // connection is up (it can drop and come back with the socket staying).
  void loop(uint32_t now, bool online, bool link);

 protected:
  enum class Check : uint8_t { UNCHANGED, PENDING, COMMITTED, NOT_READY };
  struct Buffers {
    uint8_t plain[MAX_PAYLOAD];
    uint8_t tx[MAX_DATAGRAM];
  };

  void log_(Level level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
  bool buffers_();
  void request_check_(uint32_t now, uint32_t delay_ms);
  Check check_local_change_(uint32_t now, std::vector<LocalBike> &cur);
  bool join_waiting_(uint32_t now);
  bool hold_active_(uint32_t now, uint32_t &remaining);
  bool gen_ok_(uint32_t gen) const { return gen <= GEN_LIMIT; }
  bool peer_behind_(uint32_t hdr_clock, const std::vector<Entry> &remote) const;
  void process_pending_(uint32_t now);
  void assign_slots_(uint32_t now);
  size_t build_(uint32_t now, const std::vector<LocalBike> &cur);
  unsigned send_all_(uint32_t now, const std::vector<LocalBike> &cur);
  void send_state_(uint32_t now, bool local_change);
  void save_(bool flush) { this->host_->sync_save(this->table_, flush); }
  size_t live_count_() const;

  CoreHost *host_;
  uint8_t kind_;
  uint8_t own_mac_[6]{};
  uint8_t key_[KEY_LEN]{};
  uint32_t interval_ms_{60000};
  std::unique_ptr<Buffers> buf_;

  Table table_;
  bool loaded_{false};
  bool fresh_{false};
  bool heard_{false};
  bool seeded_{false};
  bool baseline_done_{false};
  bool boot_set_{false};
  uint32_t boot_at_{0};
  bool join_logged_{false};
  bool join_over_{false};  // latched: millis() wraps, the boot deadline must not come back
  uint32_t time_warn_at_{0};
  bool time_warn_used_{false};
  std::vector<std::array<uint8_t, ADDR_LEN>> conflict_warned_;

  // A changed store must be seen twice, CONFIRM_MS apart, before it counts, so
  // a half-written bond (our record there, peer record not yet) in the middle
  // of a pairing is not recorded or sent.
  std::atomic<bool> dirty_{false};
  std::atomic<uint32_t> hold_deadline_{0};
  bool link_hold_set_{false};
  uint32_t link_hold_since_{0};
  bool check_scheduled_{false};
  uint32_t check_at_{0};
  bool candidate_valid_{false};
  uint32_t candidate_fp_{0};
  uint32_t candidate_since_{0};

  uint32_t next_send_at_{0};
  bool next_send_set_{false};
  bool was_online_{false};

  // Received entries that beat ours and wait to be applied (deferred while their
  // bike is connected, or while a local change has to be recorded first).
  std::vector<Entry> pending_;
  std::string pending_src_;
  uint32_t pending_retry_at_{0};
  uint8_t pending_failures_{0};
  bool pending_defer_logged_{false};
  bool slots_dirty_{false};
  uint32_t slots_retry_at_{0};

  RateTable auth_log_, kind_log_, clock_log_, ahead_log_, payload_log_, reply_limit_;
  uint32_t oversize_log_at_{0};
  bool oversize_log_used_{false};
};

// ---- Implementation ---------------------------------------------------------

inline void Core::log_(Level level, const char *fmt, ...) {
  char msg[192];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  this->host_->sync_log(level, msg);
}

inline bool Core::buffers_() {
  if (!this->buf_) this->buf_.reset(new (std::nothrow) Buffers());
  return (bool) this->buf_;
}

inline size_t Core::live_count_() const {
  size_t n = 0;
  for (const Meta &m : this->table_.e) n += m.tomb ? 0 : 1;
  return n;
}

inline void Core::request_check_(uint32_t now, uint32_t delay_ms) {
  uint32_t at = now + delay_ms;
  // Never push an earlier check back.
  if (!this->check_scheduled_ || !due(at, this->check_at_)) {
    this->check_scheduled_ = true;
    this->check_at_ = at;
  }
}

// Fingerprint of what the store holds (addresses and record hashes), to see
// that a changed store is still the same change a moment later.
inline uint32_t store_fingerprint(std::vector<LocalBike> cur) {
  std::sort(cur.begin(), cur.end(),
            [](const LocalBike &a, const LocalBike &b) { return std::memcmp(a.addr, b.addr, ADDR_LEN) < 0; });
  uint32_t h = 2166136261u;
  for (const LocalBike &b : cur) {
    uint32_t r = record_hash(b.peer, b.our);
    h = fnv1(b.addr, ADDR_LEN, h);
    h = fnv1(reinterpret_cast<const uint8_t *>(&r), sizeof r, h);
  }
  return h;
}

// A bridge without saved state that pairs a bike before it has heard from the
// others would give it a generation that may be older than what the others
// hold, and the pairing would then lose everywhere. So its first local change
// waits for the first datagram of an authenticated peer that has finished
// joining itself (which moves the clock above everything that peer knows), or
// for JOIN_INTERVALS resend intervals without one, and is recorded then. Two
// bridges that are both new only wait for each other's timeout: with erased
// flash on several bridges at once, only `time_id` makes the order right.
inline bool Core::join_waiting_(uint32_t now) {
  if (this->join_over_ || !this->fresh_ || this->heard_) {
    this->join_over_ = true;
    return false;
  }
  if (due(now, this->boot_at_ + JOIN_INTERVALS * this->interval_ms_)) {
    this->join_over_ = true;
    return false;
  }
  return true;
}

inline bool Core::hold_active_(uint32_t now, uint32_t &remaining) {
  // A link that is not encrypted yet may still turn into a bond.
  if (this->host_->sync_pairing_in_progress()) {
    // Capped: a link that never encrypts must not block incoming entries for
    // as long as it lasts. 2 min is well above the 30 s SM timeout.
    if (!this->link_hold_set_) {
      this->link_hold_set_ = true;
      this->link_hold_since_ = now;
    }
    if (now - this->link_hold_since_ < LINK_HOLD_CAP_MS) {
      remaining = 1000;
      return true;
    }
  } else {
    this->link_hold_set_ = false;
  }
  const uint32_t d = this->hold_deadline_.load();
  if (d == 0) return false;
  if (due(now, d)) {
    // Over. Cleared, or the deadline would come round again when millis() wraps.
    uint32_t expect = d;
    this->hold_deadline_.compare_exchange_strong(expect, 0);
    return false;
  }
  remaining = d - now;
  return true;
}

// Does the sender hold less than we do? Then it gets our state right away, so
// a bridge that just joined or came back learns it within a moment instead of
// at the next resend. "Less" = a lower clock, an entry of ours it lacks (not a
// tombstone: a bridge that never knew a bike has no use for its tombstone), or
// an older version of one.
inline bool Core::peer_behind_(uint32_t hdr_clock, const std::vector<Entry> &remote) const {
  if (hdr_clock < this->table_.clock) return true;
  for (const Meta &m : this->table_.e) {
    const Entry *r = nullptr;
    for (const Entry &e : remote)
      if (std::memcmp(e.meta.addr, m.addr, ADDR_LEN) == 0) r = &e;
    if (r == nullptr) {
      if (!m.tomb) return true;
      continue;
    }
    if (compare_version(m, r->meta) > 0) return true;
  }
  return false;
}

inline void Core::ensure_baseline(uint32_t now) {
  if (this->baseline_done_ || !this->host_->sync_ready()) return;
  if (!this->boot_set_) {
    this->boot_set_ = true;
    this->boot_at_ = now;
  }
  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) return;
  static const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
  if (!this->loaded_ || this->seeded_) {
    if (!this->loaded_ && !this->seeded_ && !cur.empty()) {
      // First boot with sync on a bridge that already has bonds, or the saved
      // state was lost (flash erased, or it is of another layout than this
      // firmware's). Either way those bonds are all we know about.
      this->log_(Level::WARN,
                 "Bond sync: no saved sync state, but the store holds %u bond(s); taking them as the starting point "
                 "(generation 0, they lose against anything the other bridges hold)",
                 (unsigned) cur.size());
    }
    // The store as it is becomes generation 0, which every real change beats.
    // It is not a change and does not move the clock, so several fresh bridges
    // flashed with the same seed do not fight over it. A seed has a zero origin;
    // bonds that were there before get this bridge's MAC, which beats a seed.
    baseline(this->table_, cur, this->seeded_ ? zero : this->own_mac_);
    this->save_(true);
    this->loaded_ = true;
    this->log_(Level::INFO, "Bond sync: starting with %u bike(s), clock %u", (unsigned) cur.size(),
               (unsigned) this->table_.clock);
  } else if (differs(this->table_, cur)) {
    // The store differs from what was recorded before the reboot; the normal
    // check decides whether that is a change.
    this->request_check_(now, 0);
  }
  this->baseline_done_ = true;
  this->next_send_set_ = true;
  this->next_send_at_ = now;
}

inline Core::Check Core::check_local_change_(uint32_t now, std::vector<LocalBike> &cur) {
  if (!this->host_->sync_collect(cur)) {
    this->request_check_(now, 1000);
    return Check::NOT_READY;
  }
  // A bond that comes back after its deletion was recorded (a late write of the
  // stack, or a delete that did not reach the store) is not a pairing: delete
  // it again instead of turning the tombstone into a live record.
  uint32_t remaining = 0;
  const bool holding = this->hold_active_(now, remaining);
  // (not while a pairing may be under way: the bond that shows up could be its)
  auto left = leftovers(this->table_, cur);
  if (holding && !left.empty()) {
    this->request_check_(now, remaining < 1000 ? 1000 : remaining);
    left.clear();
  }
  if (!left.empty()) {
    bool removed = false;
    for (const auto &a : left) {
      if (this->host_->sync_remove(a.data()) == ApplyResult::APPLIED) removed = true;
    }
    if (removed) {
      this->host_->sync_done();
      if (!this->host_->sync_collect(cur)) {
        this->request_check_(now, 1000);
        return Check::NOT_READY;
      }
    }
  }
  if (!differs(this->table_, cur)) {
    this->candidate_valid_ = false;
    return Check::UNCHANGED;
  }
  const uint32_t fp = store_fingerprint(cur);
  if (!this->candidate_valid_ || this->candidate_fp_ != fp) {
    this->candidate_valid_ = true;
    this->candidate_fp_ = fp;
    this->candidate_since_ = now;
    this->request_check_(now, CONFIRM_MS);
    return Check::PENDING;
  }
  if (!due(now, this->candidate_since_ + CONFIRM_MS)) {
    this->request_check_(now, CONFIRM_MS);
    return Check::PENDING;
  }
  if (this->join_waiting_(now)) {
    if (!this->join_logged_) {
      this->join_logged_ = true;
      this->log_(Level::INFO, "Bond sync: waiting to hear from a peer before recording a local change");
    }
    this->request_check_(now, 1000);
    return Check::PENDING;
  }
  if (would_tombstone(this->table_, cur) && holding) {
    // Pairing on the bike's display can take a while; a bond that vanished
    // during a re-pairing attempt is not a deletion yet.
    this->request_check_(now, remaining < 1000 ? 1000 : remaining);
    return Check::PENDING;
  }
  // A real local change: the bikes that changed get a new version, remembered
  // before anything is sent.
  commit_local(this->table_, cur, this->own_mac_, this->host_->sync_unix_time());
  this->join_over_ = true;
  this->candidate_valid_ = false;
  this->save_(true);
  return Check::COMMITTED;
}

// ---- Receive ----------------------------------------------------------------

inline void Core::on_datagram(uint32_t now, uint32_t src_ip, const char *src, const uint8_t *data, size_t len) {
  if (!this->baseline_done_ || !this->buffers_()) return;
  Header hdr;
  size_t plen = 0;
  OpenResult r = open(this->key_, data, len, hdr, this->buf_->plain, sizeof this->buf_->plain, plen);
  if (r == OpenResult::BAD_TAG) {
    // Wrong key on one bridge, or somebody probing the port. Rate limited so
    // that a flood cannot fill the log.
    if (this->auth_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s failed authentication (different key on that bridge?)", src);
    return;
  }
  if (r == OpenResult::BAD_VERSION) {
    // A bridge on another firmware version, typically during a rollout.
    if (this->auth_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::INFO, "Datagram from %s uses another sync protocol version; update that bridge", src);
    return;
  }
  if (r != OpenResult::OK) {
    this->log_(Level::DEBUG, "Dropped datagram from %s (reason %u)", src, (unsigned) r);
    return;
  }
  if (std::memcmp(hdr.mac, this->own_mac_, 6) == 0) return;  // our own, e.g. we are in our peer list
  if (hdr.kind != this->kind_) {
    if (this->kind_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s comes from a %s bridge; single and dual bridges do not sync with each other",
                 src, hdr.kind == KIND_SINGLE ? "single-bike" : "dual-bike");
    return;
  }
  std::vector<Entry> entries;
  if (!parse_payload(this->buf_->plain, plen, entries)) {
    if (this->payload_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s has an invalid bond list", src);
    return;
  }
  // Every key holder is trusted, and the clock is a maximum: whatever clock a
  // peer has, ours follows it, so nobody is cut off by a clock that is wrong.
  // Only a generation at the very top of the range is refused (no change could
  // be made above it). A wall clock far in the future spreads the same way and
  // only weakens the wall-clock ordering until the real time catches up; that is
  // worth a line in the log.
  bool ok = this->gen_ok_(hdr.clock);
  for (const Entry &e : entries) ok = ok && this->gen_ok_(e.meta.gen);
  if (!ok) {
    if (this->clock_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s ignored: its generation is at the end of the number range", src);
    return;
  }
  const uint32_t unix_now = this->host_->sync_unix_time();
  if (unix_now != 0) {
    uint32_t top = hdr.clock;
    for (const Entry &e : entries) top = std::max(top, e.meta.gen);
    if (top > (uint64_t) unix_now + TIME_AHEAD_S && this->ahead_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN,
                 "Datagram from %s carries a generation more than a day ahead of our clock (a wrong clock on a bridge "
                 "that has time_id? it spreads to all bridges and only weakens the wall-clock ordering)",
                 src);
  }

  // An authenticated peer that has settled itself is there: a local change that
  // was waiting for this can be recorded now (its generation will be above
  // everything this peer knows). A peer that is still joining knows no more
  // than we do and does not count.
  if (!this->heard_ && !(hdr.flags & FLAG_FRESH)) {
    this->heard_ = true;
    if (this->candidate_valid_) this->request_check_(now, 0);
  }
  const bool behind = this->peer_behind_(hdr.clock, entries);

  // Whatever the sender has seen, our next change is above it.
  bool moved = this->table_.observe_gen(hdr.clock);
  for (const Entry &e : entries) moved |= this->table_.observe_gen(e.meta.gen);
  if (moved) this->save_(false);

  // Keep the entries that beat what we hold (or what is already waiting).
  bool any = false;
  for (const Entry &e : entries) {
    if (!remote_wins(this->table_.find(e.meta.addr), e.meta)) continue;
    bool replaced = false;
    for (Entry &p : this->pending_) {
      if (std::memcmp(p.meta.addr, e.meta.addr, ADDR_LEN) != 0) continue;
      // A replayed or reordered datagram carries a lower or equal version and
      // changes nothing: a version is only ever applied if it is greater than
      // the one held, so a replay cannot undo anything.
      if (compare_version(p.meta, e.meta) < 0) p = e;
      replaced = true;
    }
    if (!replaced) this->pending_.push_back(e);
    any = true;
  }
  if (any) {
    this->pending_src_ = src;
    this->pending_retry_at_ = now;
    this->pending_failures_ = 0;
    this->pending_defer_logged_ = false;
  }

  if (behind && this->reply_limit_.allow(src_ip, now, REPLY_MIN_MS)) {
    std::vector<LocalBike> cur;
    if (this->host_->sync_collect(cur)) {
      const size_t n = this->build_(now, cur);
      if (n > 0 && this->host_->sync_send(src_ip, this->buf_->tx, n))
        this->log_(Level::DEBUG, "Bond sync: replied to %s with clock %u", src, (unsigned) this->table_.clock);
    }
  }
}

// ---- Merging received entries -----------------------------------------------

inline void Core::assign_slots_(uint32_t now) {
  if (this->host_->sync_slots() < 2) return;
  ApplyResult r = this->host_->sync_assign_slots(resolve_slots(this->table_, this->host_->sync_slots()));
  this->slots_dirty_ = r == ApplyResult::DEFERRED || r == ApplyResult::FAILED;
  this->slots_retry_at_ = now + APPLY_DEFER_RETRY_MS;
}

inline void Core::process_pending_(uint32_t now) {
  if (this->slots_dirty_ && due(now, this->slots_retry_at_)) this->assign_slots_(now);
  if (this->pending_.empty() || !due(now, this->pending_retry_at_)) return;

  // A local change that has not been recorded yet counts first: applying
  // received entries now would silently discard it (or, mid-pairing, act on a
  // store that is half written). Its check is already scheduled; the entries
  // wait for it, and are compared with the recorded version afterwards.
  if (this->local_check_pending()) return;

  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) {
    this->pending_retry_at_ = now + APPLY_DEFER_RETRY_MS;
    return;
  }
  auto in_store = [&cur](const uint8_t *addr) -> LocalBike * {
    for (LocalBike &b : cur)
      if (std::memcmp(b.addr, addr, ADDR_LEN) == 0) return &b;
    return nullptr;
  };

  unsigned merged = 0;
  bool deferred = false, failed = false, store_changed = false, table_changed = false;
  std::vector<std::array<uint8_t, ADDR_LEN>> applied;
  for (size_t i = 0; i < this->pending_.size();) {
    Entry &e = this->pending_[i];
    Meta *l = this->table_.find(e.meta.addr);
    // The comparison is made again: the table may have moved on while the entry waited.
    if (!remote_wins(l, e.meta)) {
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    ApplyResult r = ApplyResult::APPLIED;
    bool wrote = false;
    LocalBike *have = in_store(e.meta.addr);
    if (!e.meta.tomb && e.meta.gen == 0 && have != nullptr && record_hash(have->peer, have->our) != e.meta.vhash) {
      // Generation 0 is "what the bridge happened to hold" (a seed, or bonds from
      // before sync), not a pairing anybody made: nothing says which of two
      // different records is the working one, and overwriting the local one could
      // replace a bond that works with one that does not. Both bridges keep
      // theirs until the bike is paired again on one of them, which gets a real
      // generation and wins everywhere.
      bool known = false;
      for (const auto &a : this->conflict_warned_)
        if (std::memcmp(a.data(), e.meta.addr, ADDR_LEN) == 0) known = true;
      if (!known) {
        std::array<uint8_t, ADDR_LEN> a;
        std::memcpy(a.data(), e.meta.addr, ADDR_LEN);
        this->conflict_warned_.push_back(a);
        this->log_(Level::WARN,
                   "Bond sync: the bond for bike %02x:%02x:%02x:%02x:%02x:%02x differs between bridges; re-pair the "
                   "bike once to resolve",
                   e.meta.addr[6], e.meta.addr[5], e.meta.addr[4], e.meta.addr[3], e.meta.addr[2], e.meta.addr[1]);
      }
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    if (e.meta.tomb) {
      // Always asked, also when the table has no live entry for the bike: a
      // bond can sit in the store without one (a leftover, or one that was
      // never recorded), and the remove call also drops a slot assignment.
      r = this->host_->sync_remove(e.meta.addr);
      wrote = r == ApplyResult::APPLIED && have != nullptr;
    } else if (have != nullptr && record_hash(have->peer, have->our) == e.meta.vhash) {
      // The store already holds exactly these records (every bridge that was
      // upgraded from the same shared bonds): only the version moves.
    } else if ((l == nullptr || l->tomb) && this->live_count_() >= MAX_RECORDS) {
      this->log_(Level::WARN, "Bond sync: more bikes than the bond store holds, ignoring a received bond");
      r = ApplyResult::INVALID;
    } else {
      r = this->host_->sync_write(e);
      wrote = r == ApplyResult::APPLIED;
    }
    if (r == ApplyResult::DEFERRED) {
      deferred = true;
      i++;
      continue;
    }
    if (r == ApplyResult::FAILED) {
      failed = true;
      i++;
      continue;
    }
    if (r == ApplyResult::INVALID) {
      this->log_(Level::ERROR, "Bond sync: a received entry cannot be used on this bridge, ignored");
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    // Applied: the received version is ours now.
    if (e.meta.tomb) {
      // The hash of the record that was removed goes into the tombstone: a copy
      // of exactly that record that turns up without a slot is a leftover.
      Meta tm = e.meta;
      tm.hash = have != nullptr ? record_hash(have->peer, have->our) : (l != nullptr ? l->hash : 0);
      if (l != nullptr) {
        *l = tm;
        table_changed = true;
      } else if (!this->table_.tombstone_would_be_trimmed(tm)) {
        this->table_.e.push_back(tm);
        table_changed = true;
      }  // else: a tombstone of a bike we never had, older than the ones we keep: nothing to remember
    } else {
      if (l != nullptr) {
        *l = e.meta;
      } else {
        this->table_.e.push_back(e.meta);
      }
      table_changed = true;
      std::array<uint8_t, ADDR_LEN> a;
      std::memcpy(a.data(), e.meta.addr, ADDR_LEN);
      applied.push_back(a);
    }
    if (wrote) {
      store_changed = true;
      merged++;
    }
    this->pending_.erase(this->pending_.begin() + i);
  }

  if (store_changed) {
    // What the store holds now is what this bridge compares against from here
    // on, so the next check sees "no change" and nothing is re-sent as newer.
    std::vector<LocalBike> after;
    if (this->host_->sync_collect(after)) {
      for (const auto &a : applied) {
        Meta *m = this->table_.find(a.data());
        for (const LocalBike &b : after) {
          if (m != nullptr && std::memcmp(b.addr, a.data(), ADDR_LEN) == 0) {
            uint32_t h = record_hash(b.peer, b.our);
            if (h != m->vhash) this->log_(Level::WARN, "Bond sync: the stored bond differs from the received one after writing");
            m->hash = h;
          }
        }
      }
    }
  } else {
    // Records adopted without a write: the hash is that of the store.
    for (const auto &a : applied) {
      Meta *m = this->table_.find(a.data());
      LocalBike *b = in_store(a.data());
      if (m != nullptr && b != nullptr) m->hash = record_hash(b->peer, b->our);
    }
  }
  if (table_changed || store_changed) {
    this->table_.trim_tombstones();
    this->assign_slots_(now);
    this->host_->sync_done();
    this->candidate_valid_ = false;
    this->save_(true);
  }
  if (merged > 0)
    this->log_(Level::INFO, "Bond sync: merged %u bike(s) from %s, clock %u", merged, this->pending_src_.c_str(),
               (unsigned) this->table_.clock);

  if (deferred) {
    if (!this->pending_defer_logged_) {
      this->log_(Level::INFO, "Bond sync: waiting for a connected bike before applying its bond");
      this->pending_defer_logged_ = true;
    }
    this->pending_retry_at_ = now + APPLY_DEFER_RETRY_MS;
  } else if (failed) {
    if (++this->pending_failures_ >= APPLY_MAX_FAILURES) {
      this->log_(Level::ERROR, "Bond sync: giving up after %u failed attempts (the next datagram retries)",
                 (unsigned) this->pending_failures_);
      this->pending_.clear();
    } else {
      this->pending_retry_at_ = now + APPLY_FAIL_RETRY_MS;
    }
  }
}

// ---- Send -------------------------------------------------------------------

// Builds the datagram for the current table and store into buf_->tx; returns
// its length, 0 if it cannot be sent.
inline size_t Core::build_(uint32_t now, const std::vector<LocalBike> &cur) {
  if (!this->buffers_()) return 0;
  size_t plen = serialize_payload(build_entries(this->table_, cur), this->buf_->plain, sizeof this->buf_->plain);
  if (plen == 0) {
    // At most once a minute: this repeats on every resend tick.
    if (!this->oversize_log_used_ || due(now, this->oversize_log_at_ + LOG_LIMIT_MS)) {
      this->oversize_log_used_ = true;
      this->oversize_log_at_ = now;
      this->log_(Level::WARN, "Not sending: more than %u bonds or %u deleted bikes do not fit one datagram",
                 (unsigned) MAX_RECORDS, (unsigned) MAX_TOMBSTONES);
    }
    return 0;
  }
  uint8_t nonce[NONCE_LEN];
  this->host_->sync_random(nonce, sizeof nonce);
  const uint8_t flags = this->fresh_ && !this->join_over_ ? FLAG_FRESH : 0;
  return seal(this->key_, this->kind_, flags, this->own_mac_, this->table_.clock, nonce, this->buf_->plain, plen,
              this->buf_->tx, sizeof this->buf_->tx);
}

inline unsigned Core::send_all_(uint32_t now, const std::vector<LocalBike> &cur) {
  const size_t n = this->build_(now, cur);
  if (n == 0) return 0;
  unsigned sent = 0;
  for (size_t i = 0; i < this->host_->sync_peer_count(); i++) {
    const uint32_t ip = this->host_->sync_peer_ip(i);
    if (ip == 0) continue;
    if (this->host_->sync_send(ip, this->buf_->tx, n)) sent++;
  }
  return sent;
}

inline void Core::send_state_(uint32_t now, bool local_change) {
  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) return;
  const unsigned sent = this->send_all_(now, cur);
  if (local_change)
    this->log_(Level::INFO, "Bond sync: local change, clock %u, sent to %u peer(s)", (unsigned) this->table_.clock, sent);
  // Nobody reachable yet (still resolving): look again soon instead of
  // waiting a whole interval.
  this->next_send_at_ = now + (sent == 0 && this->host_->sync_peer_count() > 0 ? NO_PEER_RETRY_MS : this->interval_ms_);
  this->next_send_set_ = true;
}

// ---- Main loop --------------------------------------------------------------

inline void Core::loop(uint32_t now, bool online, bool link) {
  if (!this->baseline_done_) return;

  // Latch the end of the join wait as soon as it is over (it is also what the
  // "fresh" flag in our datagrams is made from), not at the next local change.
  this->join_waiting_(now);

  // The network just came up (or came back): say hello at once. Peers that hold
  // newer state answer within seconds (see peer_behind_()) instead of at their
  // next resend, and ours reaches them the same way.
  if (link && !this->was_online_) {
    this->next_send_set_ = true;
    this->next_send_at_ = now;
  }
  this->was_online_ = link;

  // With time_id the generations follow the wall clock; until the time is known
  // they are counters, which is worth a line now and then.
  if (this->host_->sync_has_time_source() && this->host_->sync_unix_time() == 0 &&
      (!this->time_warn_used_ || due(now, this->time_warn_at_ + TIME_WARN_MS))) {
    this->time_warn_used_ = true;
    this->time_warn_at_ = now;
    this->log_(Level::WARN, "Bond sync: time_id is set but the time is not valid yet; changes get counter generations");
  }
  {  // the hold is over: clear it, so that it cannot come round again with millis()
    uint32_t rem = 0;
    this->hold_active_(now, rem);
  }

  if (this->dirty_.exchange(false)) this->request_check_(now, DIRTY_DELAY_MS);
  if (this->check_scheduled_ && due(now, this->check_at_)) {
    this->check_scheduled_ = false;
    std::vector<LocalBike> cur;
    if (this->check_local_change_(now, cur) == Check::COMMITTED) {
      if (online) {
        this->send_state_(now, true);
      } else {
        // No network yet: the periodic tick sends as soon as there is a socket.
        this->log_(Level::INFO, "Bond sync: local change, clock %u (not sent, network is down)",
                   (unsigned) this->table_.clock);
        this->next_send_at_ = now;
        this->next_send_set_ = true;
      }
    }
  }

  this->process_pending_(now);

  if (online && this->next_send_set_ && due(now, this->next_send_at_)) {
    // The periodic tick also catches changes nobody flagged (the stack
    // evicting a bond on its own, for instance). A change that is waiting to be
    // confirmed, or to be recorded after a join, is not part of what goes out
    // (build_entries leaves such a bike out), but the rest still does: that also
    // is how a bridge that is holding its first change tells the others it is
    // there, so they answer with their state. Deferred entries do not hold the
    // tick back either.
    std::vector<LocalBike> cur;
    Check c = this->check_local_change_(now, cur);
    if (c == Check::COMMITTED) {
      this->send_state_(now, true);
    } else if (c == Check::NOT_READY) {
      this->next_send_at_ = now + CONFIRM_MS;
    } else {
      this->send_state_(now, false);
    }
  }
}

}  // namespace bond_sync
}  // namespace bosch_ebike_ldi_dual
}  // namespace esphome

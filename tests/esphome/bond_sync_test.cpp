// Host test of the bond sync (esphome/components/*/bond_sync_proto.h and
// bond_sync_core.h): the wire format, and the real protocol logic with several
// bridges talking to each other over a simulated LAN. The bond store, the
// network, the clock and the log are fakes behind bond_sync::CoreHost; the
// merge, the change detection and the scheduling are the code that runs on the
// device. Run: tests/esphome/run_bond_sync_test.sh
//
// Usage: bond_sync_test [fixture_from_python.bin out_cpp_packet.bin]
#include "bosch_ebike_ldi_dual/bond_sync_core.h"

#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>

using namespace esphome::bosch_ebike_ldi_dual::bond_sync;

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static const uint8_t MAC_A[6] = {0x24,0x6f,0x28,0,0,0x01}, MAC_B[6] = {0x24,0x6f,0x28,0,0,0x02}, MAC_C[6] = {0x24,0x6f,0x28,0,0,0x03};
static const uint8_t ZERO[6] = {0,0,0,0,0,0};
static const uint8_t KEY[32] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32};

// ---- Fixtures ----------------------------------------------------------------

// A bike's bond: records with the identity address {0, a1 x6}; `fill` makes the keys.
static LocalBike mkbike(uint8_t slot, uint8_t a1, uint8_t fill) {
  LocalBike b; b.slot = slot;
  std::memset(b.peer, fill, BLOB_LEN); std::memset(b.our, fill ^ 0x5a, BLOB_LEN);
  b.peer[0] = 0; std::memset(b.peer + 1, a1, 6); std::memcpy(b.our, b.peer, ADDR_LEN);
  std::memcpy(b.addr, b.peer, ADDR_LEN);
  return b;
}
static const uint8_t *addr_of(uint8_t a1) { static LocalBike b[256]; b[a1] = mkbike(0, a1, 0); return b[a1].addr; }
static Entry rec_entry(uint32_t gen, const uint8_t *origin, const LocalBike &b) {
  Entry e; std::memset(&e, 0, sizeof e);
  e.meta.gen = gen; std::memcpy(e.meta.origin, origin, 6); std::memcpy(e.meta.addr, b.addr, ADDR_LEN);
  e.meta.slot = b.slot; std::memcpy(e.peer, b.peer, BLOB_LEN); std::memcpy(e.our, b.our, BLOB_LEN);
  e.meta.hash = e.meta.vhash = record_hash(b.peer, b.our);
  return e;
}
static Entry tomb_entry(uint32_t gen, const uint8_t *origin, const uint8_t *addr) {
  Entry e; std::memset(&e, 0, sizeof e);
  e.meta.gen = gen; std::memcpy(e.meta.origin, origin, 6); std::memcpy(e.meta.addr, addr, ADDR_LEN);
  e.meta.tomb = 1; e.meta.slot = NO_SLOT;
  return e;
}

// ---- The simulated LAN -------------------------------------------------------

struct Bridge;
struct World {
  uint32_t now = 5000;            // ms; does not start at 0 so that wrap-safe compares are exercised
  void jump(uint32_t ms) { now += ms; }   // time passes with nobody looking (millis() wraps after 49.7 days)
  uint32_t unix_base = 1800000000;  // wall clock at now == 0, for bridges with a time source
  std::vector<Bridge *> bridges;
  struct Pkt { uint32_t dst, src; std::vector<uint8_t> data; };
  std::deque<Pkt> q;
  std::vector<std::vector<uint8_t>> sent_log;   // every datagram ever sent (for replay tests)
  void step(uint32_t ms);
};

struct Bridge : CoreHost {
  World &w; uint32_t ip; uint8_t mac[6]; int slots; int cap = 3;
  uint8_t kind = KIND_DUAL;
  std::vector<LocalBike> store; std::set<std::string> connected;   // connected bikes, by address bytes
  Table saved; bool saved_valid = false; int flushes = 0, saves = 0, done_calls = 0, removes = 0, writes = 0, sends = 0;
  bool online = true, has_time = false, time_valid = true, pairing_link = false; int64_t time_off = 0; std::vector<uint32_t> peer_ips;
  std::vector<std::pair<Level, std::string>> logs;
  Core core;
  Bridge(World &world, uint32_t ip_, const uint8_t *m, int n = 2) : w(world), ip(ip_), slots(n), core(this, KIND_DUAL) {
    std::memcpy(mac, m, 6); world.bridges.push_back(this);
    core.set_identity(mac); core.set_key(KEY);
  }
  void configure() { core.set_identity(mac); core.set_key(KEY); }
  static std::string k(const uint8_t *a) { return std::string((const char *) a, ADDR_LEN); }
  LocalBike *in_store(const uint8_t *addr) { for (auto &b : store) if (!std::memcmp(b.addr, addr, ADDR_LEN)) return &b; return nullptr; }
  // The static `bonds:` import, a pairing, a deletion: change the store and say so like the component does.
  void set_bond(const LocalBike &b) { LocalBike *o = in_store(b.addr); if (o) *o = b; else store.push_back(b); core.mark_dirty(); }
  void drop_bond(const uint8_t *addr) { LocalBike *o = in_store(addr); if (o) store.erase(store.begin() + (o - store.data())); core.mark_dirty(); }
  // Boot: the table from the preference (if any), then the loop starts.
  void boot(bool loaded_from_pref) { core.load(saved, loaded_from_pref && saved_valid); }
  size_t count_logs(const char *needle, int level = -1) const {
    size_t n = 0; for (auto &l : logs) if (l.second.find(needle) != std::string::npos && (level < 0 || (int) l.first == level)) n++; return n; }
  // CoreHost
  bool sync_ready() override { return true; }
  bool sync_collect(std::vector<LocalBike> &out) override { out = store; return true; }
  ApplyResult sync_write(const Entry &e) override {
    if (connected.count(k(e.meta.addr))) return ApplyResult::DEFERRED;
    LocalBike *o = in_store(e.meta.addr);
    if (!o && (int) store.size() >= cap) return ApplyResult::INVALID;   // no eviction, like the real store
    LocalBike nb; std::memcpy(nb.addr, e.meta.addr, ADDR_LEN); nb.slot = o ? o->slot : NO_SLOT;
    std::memcpy(nb.peer, e.peer, BLOB_LEN); std::memcpy(nb.our, e.our, BLOB_LEN);
    if (o) *o = nb; else store.push_back(nb);
    writes++; return ApplyResult::APPLIED;
  }
  ApplyResult sync_remove(const uint8_t *addr) override {
    LocalBike *o = in_store(addr);
    if (!o) return ApplyResult::APPLIED;
    if (connected.count(k(addr))) return ApplyResult::DEFERRED;
    store.erase(store.begin() + (o - store.data())); removes++; return ApplyResult::APPLIED;
  }
  int sync_slots() override { return slots; }
  ApplyResult sync_assign_slots(const std::vector<SlotAssign> &a) override {
    for (auto &s : a) { LocalBike *o = in_store(s.addr); if (!o || o->slot == s.slot) continue;
      if (connected.count(k(s.addr))) return ApplyResult::DEFERRED;
      o->slot = s.slot; }
    return ApplyResult::APPLIED;
  }
  void sync_done() override { done_calls++; }
  bool sync_pairing_in_progress() override { return pairing_link; }
  uint32_t sync_unix_time() override { return has_time && time_valid ? (uint32_t) ((int64_t) w.unix_base + w.now / 1000 + time_off) : 0; }
  bool sync_has_time_source() override { return has_time; }
  void sync_random(uint8_t *out, size_t n) override { static uint32_t ctr = 1; for (size_t i = 0; i < n; i++) out[i] = (uint8_t) (ctr++ * 131 + i); }
  size_t sync_peer_count() override { return peer_ips.size(); }
  uint32_t sync_peer_ip(size_t i) override { return peer_ips[i]; }
  bool sync_send(uint32_t dst, const uint8_t *d, size_t n) override {
    if (!online) return false;
    w.q.push_back({dst, ip, std::vector<uint8_t>(d, d + n)}); w.sent_log.push_back(w.q.back().data); sends++; return true; }
  void sync_save(const Table &t, bool flush) override { saved = t; saved_valid = true; saves++; if (flush) flushes++; }
  void sync_log(Level l, const char *m) override { logs.push_back({l, m}); }
  // What BondSync::loop() does.
  void tick() {
    core.ensure_baseline(w.now);
    if (!core.baseline_done()) return;
    core.loop(w.now, online, online);
  }
};

void World::step(uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += 100) {
    now += 100;
    for (int rounds = 0; rounds < 8 && !q.empty(); rounds++) {   // replies are delivered in the same tick
      std::deque<Pkt> cur; cur.swap(q);
      for (auto &p : cur)
        for (Bridge *b : bridges)
          if (b->ip == p.dst && b->online) b->core.on_datagram(now, p.src, "peer", p.data.data(), p.data.size());
    }
    for (Bridge *b : bridges) b->tick();
  }
}

// A cluster: full mesh of peers, all booted.
struct Cluster {
  World w; std::vector<std::unique_ptr<Bridge>> b;
  Cluster(std::initializer_list<const uint8_t *> macs, bool time = false) {
    uint32_t ip = 1;
    for (const uint8_t *m : macs) { b.emplace_back(new Bridge(w, ip++, m)); b.back()->has_time = time; }
    for (auto &x : b) for (auto &y : b) if (x != y) x->peer_ips.push_back(y->ip);
    for (auto &x : b) { x->saved_valid = true; x->boot(true); }   // settled bridges: they have saved state
  }
  Bridge &operator[](size_t i) { return *b[i]; }
};

static bool same_world(Bridge &x, Bridge &y) {
  if (x.store.size() != y.store.size()) return false;
  for (auto &b : x.store) { LocalBike *o = y.in_store(b.addr); if (!o || std::memcmp(o->peer, b.peer, BLOB_LEN) || std::memcmp(o->our, b.our, BLOB_LEN) || o->slot != b.slot) return false; }
  const Table &a = x.core.table(), &c = y.core.table();
  for (auto &m : a.e) { const Meta *o = c.find(m.addr); if (!o) { if (!m.tomb) return false; continue; }
    if (o->gen != m.gen || std::memcmp(o->origin, m.origin, 6) || o->tomb != m.tomb) return false; }
  return true;
}
static const Meta *meta(Bridge &b, uint8_t a1) { return b.core.table().find(addr_of(a1)); }
static size_t tombs(Bridge &b) { size_t n = 0; for (auto &m : b.core.table().e) n += m.tomb; return n; }

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  CHECK(MAX_RECORDS == 4 && MAX_TOMBSTONES == 8 && HEADER_LEN == 29 && RECORD_ENTRY_LEN == 161 && ENTRY_META_LEN == 18);

  // ===== Wire format =====
  LocalBike b1 = mkbike(0, 0x10, 0xa1), b2 = mkbike(1, 0x20, 0xb2);
  std::vector<Entry> es = {rec_entry(3, MAC_A, b1), rec_entry(5, MAC_B, b2), tomb_entry(4, MAC_C, addr_of(0x30))};
  std::vector<Entry> esr = {es[2], es[1], es[0]};
  uint8_t p1[MAX_PAYLOAD], p1r[MAX_PAYLOAD];
  size_t n1 = serialize_payload(es, p1, sizeof p1), n1r = serialize_payload(esr, p1r, sizeof p1r);
  CHECK(n1 == 1 + 2 * 161 + 18); CHECK(n1 == n1r && !std::memcmp(p1, p1r, n1));   // canonical order
  std::vector<Entry> back; CHECK(parse_payload(p1, n1, back) && back.size() == 3);
  CHECK(back[0].meta.gen == 3 && !std::memcmp(back[0].meta.origin, MAC_A, 6) && back[0].meta.hash == record_hash(b1.peer, b1.our) && back[0].meta.slot == 0);
  CHECK(back[0].meta.vhash == back[0].meta.hash);
  CHECK(back[2].meta.tomb == 1 && back[2].meta.gen == 4);
  CHECK(!parse_payload(p1, n1 - 1, back)); CHECK(!parse_payload(p1, n1 + 1, back));
  { uint8_t bad[MAX_PAYLOAD + 8];
    std::memcpy(bad, p1, n1); bad[0] = 13; CHECK(!parse_payload(bad, n1, back));
    std::memcpy(bad, p1, n1); bad[1 + 10] = 2; CHECK(!parse_payload(bad, n1, back));                       // flags
    std::memcpy(bad, p1, n1); bad[1 + 11] ^= 1; CHECK(!parse_payload(bad, n1, back));                      // entry address != record address
    std::memcpy(bad, p1, n1); std::memcpy(bad + 1, bad + 1 + 161, 18); CHECK(!parse_payload(bad, n1, back)); }   // duplicate address
  { std::vector<Entry> none; uint8_t pe[8]; CHECK(serialize_payload(none, pe, sizeof pe) == 1 && pe[0] == 0 && parse_payload(pe, 1, back) && back.empty()); }
  { std::vector<Entry> five; for (int i = 0; i < 5; i++) five.push_back(rec_entry(1, MAC_A, mkbike(0, 0x40 + i, i)));
    CHECK(serialize_payload(five, p1, sizeof p1) == 0);
    std::vector<Entry> nine; for (int i = 0; i < 9; i++) nine.push_back(tomb_entry(1, MAC_A, addr_of(0x50 + i)));
    CHECK(serialize_payload(nine, p1, sizeof p1) == 0);
    std::vector<Entry> full; for (int i = 0; i < 4; i++) full.push_back(rec_entry(1, MAC_A, mkbike(0, 0x40 + i, i)));
    for (int i = 0; i < 8; i++) full.push_back(tomb_entry(1, MAC_A, addr_of(0x50 + i)));
    size_t nf = serialize_payload(full, p1, sizeof p1); CHECK(nf == MAX_PAYLOAD);
    uint8_t nn[NONCE_LEN] = {0}; uint8_t pk[MAX_DATAGRAM];
    size_t lf = seal(KEY, KIND_DUAL, 0, MAC_A, 1, nn, p1, nf, pk, sizeof pk); CHECK(lf > 0 && lf <= MAX_DATAGRAM); }
  uint8_t nonce[NONCE_LEN]; for (int i = 0; i < 12; i++) nonce[i] = 0xc0 + i;
  uint8_t pl[MAX_PAYLOAD]; std::vector<Entry> two = {rec_entry(3, MAC_A, b1), rec_entry(5, MAC_B, b2)};
  size_t pn = serialize_payload(two, pl, sizeof pl);
  uint8_t pkt[MAX_DATAGRAM];
  size_t len = seal(KEY, KIND_DUAL, 0, MAC_A, 7, nonce, pl, pn, pkt, sizeof pkt);
  CHECK(len == HEADER_LEN + pn + TAG_LEN); CHECK(len == 29 + 1 + 2 * 161 + 16);
  CHECK(!std::memcmp(pkt, "EBS1", 4) && pkt[4] == VERSION && VERSION == 2 && pkt[5] == KIND_DUAL && pkt[6] == 0 && !std::memcmp(pkt + 7, MAC_A, 6) && pkt[13] == 7 && !std::memcmp(pkt + 17, nonce, 12));
  CHECK(std::memcmp(pkt + HEADER_LEN, pl, pn) != 0);
  Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0;
  CHECK(open(KEY, pkt, len, h, out, sizeof out, on) == OpenResult::OK);
  CHECK(on == pn && !std::memcmp(out, pl, pn) && h.clock == 7 && h.kind == KIND_DUAL && !std::memcmp(h.mac, MAC_A, 6));
  CHECK(seal(KEY, KIND_DUAL, 0, MAC_A, 1, nonce, pl, pn, pkt, 10) == 0);
  CHECK(seal(KEY, KIND_DUAL, 0, MAC_A, 1, nonce, pl, MAX_PAYLOAD + 1, pkt, sizeof pkt) == 0);
  len = seal(KEY, KIND_DUAL, 0, MAC_A, 7, nonce, pl, pn, pkt, sizeof pkt);
  int tampered = 0;
  for (size_t i = 0; i < len; i++) {   // every byte of header, ciphertext and tag is authenticated
    uint8_t t[MAX_DATAGRAM]; std::memcpy(t, pkt, len); t[i] ^= 0x01;
    OpenResult r = open(KEY, t, len, h, out, sizeof out, on);
    if (i < 4) CHECK(r == OpenResult::BAD_MAGIC);
    else if (i == 4) CHECK(r == OpenResult::BAD_VERSION);
    else { CHECK(r == OpenResult::BAD_TAG); if (r == OpenResult::BAD_TAG) tampered++; }
  }
  CHECK(tampered == (int) len - 5);
  uint8_t k2[32]; std::memcpy(k2, KEY, 32); k2[31] ^= 1;
  CHECK(open(k2, pkt, len, h, out, sizeof out, on) == OpenResult::BAD_TAG);
  CHECK(open(KEY, pkt, 10, h, out, sizeof out, on) == OpenResult::TOO_SHORT);
  CHECK(open(KEY, pkt, HEADER_LEN + TAG_LEN, h, out, sizeof out, on) == OpenResult::TOO_SHORT);
  { std::vector<uint8_t> big(MAX_DATAGRAM + 1, 0); std::memcpy(big.data(), pkt, 5);
    CHECK(open(KEY, big.data(), big.size(), h, out, sizeof out, on) == OpenResult::TOO_LONG); }
  CHECK(open(KEY, pkt, len - 1, h, out, sizeof out, on) == OpenResult::BAD_TAG);
  uint8_t kb[32];
  CHECK(parse_key_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1F", kb) && kb[31] == 0x1f && kb[1] == 1);
  CHECK(!parse_key_hex("00", kb)); CHECK(!parse_key_hex(nullptr, kb));
  CHECK(!parse_key_hex("zz0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", kb));

  // ===== Version order and table rules =====
  {
    Meta a{}, b{}; a.gen = 3; b.gen = 3; std::memcpy(a.origin, MAC_A, 6); std::memcpy(b.origin, MAC_B, 6);
    CHECK(compare_version(a, b) < 0 && compare_version(b, a) > 0 && compare_version(a, a) == 0);
    b.gen = 2; CHECK(compare_version(a, b) > 0);
    CHECK(remote_wins(nullptr, a)); CHECK(!remote_wins(&a, a)); CHECK(remote_wins(&b, a) && !remote_wins(&a, b));
    // equal (gen, origin): tombstone beats a record, then the greater record hash
    Meta r1{}, r2{}, t1{}; r1.vhash = 5; r2.vhash = 9; t1.tomb = 1;
    CHECK(compare_version(r1, r2) < 0 && compare_version(r2, r1) > 0 && compare_version(r2, t1) < 0 && compare_version(t1, t1) == 0);
    // `hash` (the store) is not part of the order
    r1.hash = 100; r2.hash = 1; r2.vhash = 5; CHECK(compare_version(r1, r2) == 0);
  }
  { Table t; CHECK(t.next_gen() == 1 && t.next_gen() == 2); CHECK(!t.observe_gen(1) && t.observe_gen(9) && t.clock == 9 && t.next_gen() == 10);
    CHECK(t.next_gen(1000) == 1000 && t.next_gen(1000) == 1001 && t.next_gen(5) == 1002);       // hybrid: max(clock + 1, unix)
    t.clock = UINT32_MAX - 1; CHECK(t.next_gen() == UINT32_MAX && t.next_gen() == UINT32_MAX);   // saturates, never wraps
  }
  {   // local change detection
    Table t; std::vector<LocalBike> store = {mkbike(0, 0x10, 0xa1)};
    baseline(t, store, ZERO);
    CHECK(t.clock == 0 && t.e.size() == 1 && t.e[0].gen == 0 && zero_origin(t.e[0].origin));   // seed: no clock bump
    CHECK(!differs(t, store));
    store.push_back(mkbike(1, 0x20, 0xb2)); CHECK(differs(t, store)); CHECK(commit_local(t, store, MAC_A) == 1);
    CHECK(t.clock == 1 && t.find(addr_of(0x20))->gen == 1 && t.find(addr_of(0x10))->gen == 0);   // only the new bike bumped
    CHECK(!differs(t, store));
    store[0].peer[30] ^= 1; CHECK(differs(t, store)); CHECK(commit_local(t, store, MAC_A) == 1 && t.find(addr_of(0x10))->gen == 2 && t.find(addr_of(0x20))->gen == 1);
    store[1].slot = 0; CHECK(!differs(t, store));                                               // a slot change is no change
    store.erase(store.begin()); CHECK(differs(t, store) && commit_local(t, store, MAC_A) == 1);   // vanished -> tombstone
    CHECK(t.find(addr_of(0x10))->tomb == 1 && t.find(addr_of(0x10))->gen == 3 && !differs(t, store));
    store.push_back(mkbike(0, 0x10, 0x33)); CHECK(differs(t, store) && commit_local(t, store, MAC_A) == 1 && t.find(addr_of(0x10))->tomb == 0 && t.find(addr_of(0x10))->gen == 4);
    store.push_back(mkbike(NO_SLOT, 0x77, 1)); CHECK(!differs(t, store));                      // an unknown bond without a slot is not synced
    CHECK(commit_local(t, store, MAC_A, 5000) == 0);
    store.erase(store.begin() + 1);                                                              // bike 0x10 deleted again: tombstone with the wall clock
    CHECK(commit_local(t, store, MAC_A, 5000) == 1 && t.find(addr_of(0x10))->gen == 5000);
    // a leftover without a slot of a deleted bike is not a pairing
    store.push_back(mkbike(NO_SLOT, 0x10, 0x33));
    CHECK(!differs(t, store) && commit_local(t, store, MAC_A) == 0 && t.find(addr_of(0x10))->tomb == 1);
    CHECK(leftovers(t, store).size() == 1);
    store.back().slot = 0; CHECK(differs(t, store));                                              // with a slot it is a real re-pairing
    // tombstone cap: oldest dropped first
    Table c; std::vector<LocalBike> s2; for (int i = 0; i < 10; i++) { s2 = {mkbike(0, 0x60 + i, i)}; commit_local(c, s2, MAC_A); s2.clear(); commit_local(c, s2, MAC_A); }
    size_t tb = 0; for (auto &m : c.e) tb += m.tomb; CHECK(tb == MAX_TOMBSTONES);
    CHECK(c.find(addr_of(0x60)) == nullptr && c.find(addr_of(0x69)) != nullptr);
    Meta old = tomb_entry(1, MAC_A, addr_of(0x90)).meta, nw = tomb_entry(900, MAC_A, addr_of(0x91)).meta;
    CHECK(c.tombstone_would_be_trimmed(old) && !c.tombstone_would_be_trimmed(nw));
  }
  {   // slot resolution
    Table t;
    auto add = [&](uint8_t a1, uint32_t gen, const uint8_t *o, uint8_t slot) { Meta x{}; std::memcpy(x.addr, addr_of(a1), ADDR_LEN); x.gen = gen; std::memcpy(x.origin, o, 6); x.slot = slot; t.e.push_back(x); };
    add(0x10, 2, MAC_A, 0); add(0x20, 2, MAC_B, 0);
    auto r = resolve_slots(t, 2);
    CHECK(r.size() == 2); for (auto &a : r) { if (!std::memcmp(a.addr, addr_of(0x20), 7)) CHECK(a.slot == 0); else CHECK(a.slot == 1); }
    add(0x30, 9, MAC_C, 1);
    r = resolve_slots(t, 2); int ns = 0; for (auto &a : r) { if (!std::memcmp(a.addr, addr_of(0x30), 7)) CHECK(a.slot == 1); if (!std::memcmp(a.addr, addr_of(0x20), 7)) CHECK(a.slot == 0); if (a.slot == NO_SLOT) ns++; }
    CHECK(ns == 1);
    Meta tomb{}; std::memcpy(tomb.addr, addr_of(0x40), 7); tomb.tomb = 1; tomb.gen = 99; tomb.slot = NO_SLOT; t.e.push_back(tomb);
    CHECK(resolve_slots(t, 2).size() == 3); CHECK(resolve_slots(t, 1).size() == 3);   // tombstones take no slot
  }

  // ===== The protocol, several bridges =====
  {   // a pairing reaches the others without a reflash, within seconds
    Cluster c({MAC_A, MAC_B, MAC_C});
    c.w.step(2000);
    CHECK(c[0].core.baseline_done() && c[0].core.clock() == 0);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(c[1].store.size() == 1 && c[2].store.size() == 1 && same_world(c[0], c[1]) && same_world(c[0], c[2]));
    CHECK(c[0].count_logs("local change, clock 1, sent to 2 peer(s)", (int) Level::INFO) == 1);
    CHECK(c[1].count_logs("merged 1 bike(s)") == 1 && c[1].done_calls >= 1);
    int sends = c[0].sends; c.w.step(61000);
    CHECK(c[0].sends > sends && same_world(c[0], c[1]) && c[0].core.clock() == 1 && c[1].core.clock() == 1);   // resend repeats, changes nothing
    CHECK(c[1].count_logs("merged") == 1);
    for (Bridge *x : {&c[0], &c[1], &c[2]}) for (auto &l : x->logs) CHECK(l.second.find("a1a1a1") == std::string::npos);   // no key material in the log
  }
  {   // two bikes paired concurrently on two bridges: both survive on both; slot conflict resolved identically, no version bump
    Cluster c({MAC_A, MAC_B});
    c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c[1].set_bond(mkbike(0, 0x20, 0xb2)); c.w.step(15000);
    CHECK(c[0].store.size() == 2 && c[1].store.size() == 2 && same_world(c[0], c[1]));
    CHECK(c[0].in_store(addr_of(0x20))->slot == 0 && c[0].in_store(addr_of(0x10))->slot == 1);   // B's bike has the greater (gen, origin): keeps slot 0
    CHECK(c[0].core.clock() == 1 && c[1].core.clock() == 1 && meta(c[0], 0x10)->slot == 0);
    CHECK(!differs(c[0].core.table(), c[0].store) && !differs(c[1].core.table(), c[1].store));
    c.w.step(120000); CHECK(same_world(c[0], c[1]) && c[0].core.clock() == 1);
  }
  {   // three bikes, two slots: the oldest has no slot, on every bridge
    Cluster c({MAC_A, MAC_B, MAC_C}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[1].set_bond(mkbike(1, 0x20, 2)); c[2].set_bond(mkbike(0, 0x30, 3)); c[2].cap = 4; c[0].cap = 4; c[1].cap = 4;
    c.w.step(20000);
    CHECK(same_world(c[0], c[1]) && same_world(c[1], c[2]) && c[0].store.size() == 3);
    int none = 0; for (auto &b : c[0].store) none += b.slot == NO_SLOT; CHECK(none == 1 && c[0].in_store(addr_of(0x10))->slot == NO_SLOT);
  }
  {   // same bike re-paired on two bridges at once: greater (gen, origin) wins; a later change beats an earlier one
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c[1].set_bond(mkbike(0, 0x10, 0xd1)); c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xd1 && meta(c[0], 0x10)->gen == 2);   // equal gen: B's MAC is higher
    c[0].set_bond(mkbike(0, 0x10, 0xe1)); c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xe1 && meta(c[1], 0x10)->gen == 3);
    // replaying an old datagram changes nothing
    std::vector<uint8_t> old = c.w.sent_log[2];
    int w0 = c[1].writes + c[0].writes;
    c[1].core.on_datagram(c.w.now, c[0].ip, "replay", old.data(), old.size()); c.w.step(5000);
    CHECK(c[1].store[0].peer[20] == 0xe1 && c[1].writes + c[0].writes == w0);
  }
  {   // delete vs older record, delete vs newer re-pairing, an offline bridge
    Cluster c({MAC_A, MAC_B, MAC_C}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[2].online = false;
    c[0].drop_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && c[2].store.size() == 1);   // C was offline
    c[2].online = true; c.w.step(70000);
    CHECK(c[2].store.empty() && same_world(c[0], c[2]) && same_world(c[0], c[1]));
    c[1].set_bond(mkbike(0, 0x10, 0x77)); c.w.step(15000);                               // newer than the tombstone
    CHECK(c[0].store.size() == 1 && c[0].store[0].peer[20] == 0x77 && meta(c[0], 0x10)->tomb == 0 && same_world(c[0], c[2]));
  }
  {   // clearing every bond on one bridge clears them on all
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[0].set_bond(mkbike(1, 0x20, 2)); c.w.step(15000);
    CHECK(c[1].store.size() == 2);
    c[0].store.clear(); c[0].core.mark_dirty(); c.w.step(15000);
    CHECK(c[1].store.empty() && tombs(c[1]) == 2 && same_world(c[0], c[1]));
  }

  // ===== Joining: a bridge without saved state must not lose against stale versions =====
  {
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    // Run the clock of the old cluster up to 50
    for (int i = 0; i < 25; i++) { c[0].set_bond(mkbike(0, 0x10, i)); c.w.step(8000); c[0].drop_bond(addr_of(0x10)); c.w.step(8000); }
    c[0].set_bond(mkbike(0, 0x10, 0xaa)); c.w.step(10000);
    CHECK(c[0].core.clock() >= 50 && c[1].store.size() == 1 && c[1].store[0].peer[20] == 0xaa);
    const uint32_t old_gen = meta(c[1], 0x10)->gen;
    // A new bridge F (erased flash) starts off the network, and the bike is paired with it
    World &w = c.w;
    Bridge F(w, 9, MAC_C); F.peer_ips = {1, 2}; F.online = false; F.boot(false);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    w.step(2000);
    F.set_bond(mkbike(0, 0x10, 0xbb)); w.step(30000);
    CHECK(F.core.clock() == 0 && !F.core.heard_peer() && F.count_logs("waiting to hear from a peer") == 1);   // held back, nothing recorded
    CHECK(c[0].store[0].peer[20] == 0xaa);
    F.online = true; w.step(15000);
    CHECK(F.core.heard_peer() && c[0].store[0].peer[20] == 0xbb && c[1].store[0].peer[20] == 0xbb && F.store[0].peer[20] == 0xbb);
    CHECK(meta(F, 0x10)->gen > old_gen && meta(c[0], 0x10)->gen == meta(F, 0x10)->gen);
    CHECK(F.sends >= 1 && c[0].count_logs("merged 1 bike(s)") >= 1);
  }
  {   // ... and learns the state within seconds, without waiting for the peers' resend
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    Bridge F(c.w, 9, MAC_C); F.peer_ips = {1, 2}; F.boot(false);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    c.w.step(3000);
    CHECK(F.store.size() == 1 && F.core.heard_peer() && F.count_logs("merged 1 bike(s)") == 1);   // the periodic interval is 60 s
  }
  {   // alone for three intervals: the change is recorded then
    Cluster c({MAC_A}); c[0].peer_ips = {7}; c[0].saved_valid = false; c[0].boot(false); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(100000);
    CHECK(c[0].core.clock() == 0 && c[0].count_logs("waiting to hear") == 1);
    c.w.step(100000);
    CHECK(c[0].core.clock() == 1 && meta(c[0], 0x10)->gen == 1);
  }
  {   // two NEW bridges do not release each other: a datagram of a bridge that is still joining does not count
    Cluster c({MAC_A, MAC_B}); for (auto &x : c.b) { x->saved_valid = false; x->boot(false); }
    c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(100000);
    CHECK(c[0].core.clock() == 0 && !c[0].core.heard_peer() && c[1].store.empty());
    c.w.step(100000);
    CHECK(c[0].core.clock() == 1 && c[1].store.size() == 1 && c[1].core.heard_peer());   // then the first one settles and the second hears it
    c[1].set_bond(mkbike(0, 0x20, 0xb2)); c.w.step(10000);
    CHECK(c[0].store.size() == 2);                                                        // settled bridges record at once
  }
  {   // millis() wraps after 49.7 days: neither the join wait nor the pairing hold may come back
    Cluster c({MAC_A, MAC_B}); c[0].saved_valid = false; c[0].boot(false);
    c.w.now = 0xFFFFFFFFu - 30000;                                        // the boot deadline (3 intervals) lies across the wrap
    c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(20000);
    CHECK(c[0].core.heard_peer() && meta(c[1], 0x10) != nullptr);
    c[0].core.note_pairing_activity(c.w.now); c.w.step(40000);               // the hold (35 s) ends after the wrap
    c.w.jump(0x80000000u);                                                    // half a wrap later: a deadline that was kept would be "in the future" again
    c.w.step(2000);
    CHECK(!c[0].core.local_check_pending());
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(15000);
    CHECK(c[0].store[0].peer[20] == 0xb1 && same_world(c[0], c[1]));        // not blocked by a stale hold
    Cluster d({MAC_A}); d[0].peer_ips = {7}; d[0].saved_valid = false; d[0].boot(false); d.w.now = 0xFFFFFFFFu - 100000; d.w.step(2000);
    d[0].set_bond(mkbike(0, 0x10, 0xa1)); d.w.step(200000);
    CHECK(d[0].core.clock() == 1);                                            // joined by timeout, across the wrap
    d.w.jump(0x80000000u); d.w.step(2000);
    d[0].set_bond(mkbike(0, 0x10, 0xa2)); d.w.step(10000);
    CHECK(d[0].core.clock() == 2);                                            // no new wait for a peer
  }
  {   // with a time source the generation is the wall clock: a fresh bridge wins even when it never waited
    Cluster c({MAC_A, MAC_B}, true); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(meta(c[0], 0x10)->gen >= c.w.unix_base && meta(c[0], 0x10)->gen == meta(c[1], 0x10)->gen);
    // concurrent change on B, later by the clock but a lower MAC: the later one wins (no tie-break by MAC)
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(7000); c[0].set_bond(mkbike(0, 0x10, 0xc1)); c[1].online = false; c.w.step(7000); c[1].online = true; c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // a saved state that is gone on a bridge with bonds says so, and the bonds are only the starting point
    Cluster c({MAC_A}); World &w = c.w; Bridge F(w, 9, MAC_B); F.store = {mkbike(0, 0x10, 0x01)}; F.boot(false); w.step(2000);
    CHECK(F.count_logs("no saved sync state", (int) Level::WARN) == 1 && meta(F, 0x10)->gen == 0 && !std::memcmp(meta(F, 0x10)->origin, MAC_B, 6));
    CHECK(F.core.clock() == 0);
  }

  // ===== Item: tombstones for bonds the table does not know =====
  {   // a bike bonded here but not in the table (a leftover) is deleted by a winning tombstone
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[1].store.push_back(mkbike(NO_SLOT, 0x10, 0x01));                     // never recorded: no table entry
    c[0].set_bond(mkbike(0, 0x10, 0x01)); c.w.step(10000); c[0].drop_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && c[1].removes >= 1);
  }
  {   // the table says deleted but a bond without a slot is in the store: removed, never turned into a live record again
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0x01)); c.w.step(10000); c[0].drop_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1);
    uint32_t clk = c[1].core.clock(); uint32_t gen = meta(c[1], 0x10)->gen;
    c[1].store.push_back(mkbike(NO_SLOT, 0x10, 0x01)); c[1].core.mark_dirty(); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && meta(c[1], 0x10)->gen == gen && c[1].core.clock() == clk && c[0].store.empty());
  }
  {   // a new pairing without a slot (two-bike component, address not resolved yet) is a pairing, not a leftover; and no purge during a hold
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0x01)); c.w.step(10000); c[0].drop_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && meta(c[1], 0x10)->hash != 0);
    c[1].set_bond(mkbike(NO_SLOT, 0x10, 0x09)); c.w.step(15000);
    CHECK(meta(c[1], 0x10)->tomb == 0 && c[1].store.size() == 1 && c[0].store.size() == 1 && c[0].store[0].peer[20] == 0x09);
    c[0].drop_bond(addr_of(0x10)); c.w.step(15000);
    c[1].core.note_pairing_activity(c.w.now); c[1].store.push_back(mkbike(NO_SLOT, 0x10, 0x09)); c[1].core.mark_dirty(); c.w.step(10000);
    CHECK(c[1].store.size() == 1);                                           // hold: the leftover is not purged yet
    c.w.step(40000);
    CHECK(c[1].store.empty());
  }
  {   // a tombstone that would be trimmed at once is neither stored nor saved nor does it touch advertising
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    Bridge &B = c[1];
    for (int i = 0; i < 8; i++) { c[0].set_bond(mkbike(0, 0x60 + i, i)); c.w.step(8000); c[0].drop_bond(addr_of(0x60 + i)); c.w.step(8000); }
    CHECK(tombs(B) == 8 && tombs(c[0]) == 8);
    int flush0 = B.flushes, done0 = B.done_calls;
    std::vector<Entry> old = {tomb_entry(1, MAC_C, addr_of(0xe0))};
    uint8_t pay[MAX_PAYLOAD]; size_t pn2 = serialize_payload(old, pay, sizeof pay);
    uint8_t nn[NONCE_LEN] = {9}; uint8_t pk[MAX_DATAGRAM];
    size_t l2 = seal(KEY, KIND_DUAL, 0, MAC_C, 1, nn, pay, pn2, pk, sizeof pk);
    B.core.on_datagram(c.w.now, 77, "x", pk, l2); c.w.step(2000);
    CHECK(B.core.table().find(addr_of(0xe0)) == nullptr && B.flushes == flush0 && B.done_calls == done0 && tombs(B) == 8);
  }

  // ===== Item: local changes are recorded before received entries are applied; pairing hold =====
  {   // a pairing that has not been recorded yet is not overwritten by a datagram that arrives meanwhile
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(500);                  // dirty, not yet looked at
    c[1].set_bond(mkbike(0, 0x10, 0xd1));                                   // B changes the same bike; its datagram reaches A in the same second
    c.w.step(30000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xd1 && c[0].count_logs("sent to") >= 2);
    // the loser's change was recorded (gen 2 from A, gen 2 from B), then B won on the MAC: both bridges recorded their own change first
    CHECK(meta(c[0], 0x10)->gen == 3);   // B had seen A's gen 2 before it recorded its own change: Lamport, so gen 3
  }
  {   // REPEAT_PAIRING: the bond vanishes while the user pairs again; no tombstone goes out, the new bond replaces the old
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].core.note_pairing_activity(c.w.now); c[0].drop_bond(addr_of(0x10)); c.w.step(6000);
    CHECK(meta(c[0], 0x10)->tomb == 0 && c[1].store.size() == 1);
    c[0].set_bond(mkbike(0, 0x10, 0xe1)); c.w.step(15000);
    CHECK(c[1].store[0].peer[20] == 0xe1 && meta(c[1], 0x10)->tomb == 0 && tombs(c[1]) == 0 && tombs(c[0]) == 0);
    // a pairing that never completes: the deletion is recorded when the hold is over
    c[0].core.note_pairing_activity(c.w.now); c[0].drop_bond(addr_of(0x10)); c.w.step(30000);
    CHECK(meta(c[0], 0x10)->tomb == 0);                                    // still within the 35 s
    c.w.step(15000);
    CHECK(meta(c[0], 0x10)->tomb == 1 && c[1].store.empty());
    // an explicit delete (clear_bonding) has no hold and is recorded after the usual delay
    c[0].set_bond(mkbike(0, 0x10, 0xf1)); c.w.step(10000);
    c[0].core.note_pairing_activity(c.w.now); c[0].core.clear_pairing_hold(); c[0].drop_bond(addr_of(0x10)); c.w.step(6000);
    CHECK(meta(c[0], 0x10)->tomb == 1 && c[1].store.empty());
    // a link that is not encrypted yet keeps the hold going past the 35 s
    c[0].set_bond(mkbike(0, 0x10, 0xf2)); c.w.step(10000);
    c[0].pairing_link = true; c[0].core.note_pairing_activity(c.w.now); c[0].drop_bond(addr_of(0x10)); c.w.step(80000);
    CHECK(meta(c[0], 0x10)->tomb == 0 && c[1].store.size() == 1);
    c[0].pairing_link = false; c.w.step(8000);
    CHECK(meta(c[0], 0x10)->tomb == 1 && c[1].store.empty());
  }
  {   // a deferred entry (bike connected) does not stop the periodic resend, and is applied when the bike disconnects
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].connected.insert(Bridge::k(addr_of(0x10)));
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);
    CHECK(c[1].store[0].peer[20] == 0xa1 && c[1].core.pending_count() == 1);
    int s0 = c[1].sends; c.w.step(130000);
    CHECK(c[1].sends >= s0 + 2 && c[1].store[0].peer[20] == 0xa1);
    c[1].connected.clear(); c.w.step(2000);
    CHECK(c[1].store[0].peer[20] == 0xc1 && c[1].core.pending_count() == 0 && same_world(c[0], c[1]));
  }
  {   // more bikes than the store holds: the extra one is ignored, nothing is evicted
    Cluster c({MAC_A, MAC_B}); c.w.step(2000); c[0].cap = 5; c[1].cap = 2;
    c[0].set_bond(mkbike(0, 0x10, 1)); c[0].set_bond(mkbike(1, 0x20, 2)); c[0].set_bond(mkbike(1, 0x30, 3)); c.w.step(20000);
    CHECK(c[1].store.size() == 2 && c[1].removes == 0 && c[1].count_logs("cannot be used", (int) Level::ERROR) >= 1);
  }

  // ===== Generation 0 never overwrites a different local bond =====
  auto upgraded = [](Cluster &c) { for (auto &x : c.b) { x->saved_valid = false; x->boot(false); } };
  {   // two bridges upgraded with different keys for the bike: both keep theirs, the one that would have lost says so;
      // a real re-pairing on one of them resolves it for both
    Cluster c({MAC_A, MAC_B}); upgraded(c);
    c[0].store = {mkbike(0, 0x10, 0x01)}; c[1].store = {mkbike(0, 0x10, 0x02)};
    c.w.step(15000);
    CHECK(c[0].store[0].peer[20] == 0x01 && c[1].store[0].peer[20] == 0x02 && c[0].writes == 0 && c[1].writes == 0);
    CHECK(c[0].count_logs("differs between bridges", (int) Level::WARN) == 1 && c[0].core.clock() == 0 && c[1].core.clock() == 0);
    c.w.step(130000);
    CHECK(c[0].count_logs("differs between bridges") == 1 && c[0].store[0].peer[20] == 0x01);   // once, not at every resend
    c.w.step(60000);                                                          // both have finished joining (three intervals)
    c[0].set_bond(mkbike(0, 0x10, 0x03)); c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0x03 && meta(c[1], 0x10)->gen == 1);
  }
  {   // a seed against bonds from before sync: the same, nothing is overwritten; a seed on an empty bridge is taken
    Cluster c({MAC_A, MAC_B, MAC_C}); upgraded(c);
    c[0].store = {mkbike(0, 0x10, 0x01)}; c[1].store = {mkbike(0, 0x10, 0x02)}; c[1].core.note_seeded();
    c.w.step(15000);
    CHECK(c[0].store[0].peer[20] == 0x01 && c[1].store[0].peer[20] == 0x02 && c[0].writes + c[1].writes == 0);
    CHECK(c[2].store.size() == 1 && c[2].core.clock() == 0 && meta(c[2], 0x10)->gen == 0);       // the empty bridge took one of them
    // identical seeds on three bridges write nothing
    Cluster d({MAC_A, MAC_B, MAC_C}); upgraded(d); for (auto &x : d.b) { x->store = {mkbike(0, 0x10, 0x01)}; x->core.note_seeded(); }
    d.w.step(15000); CHECK(d[0].writes + d[1].writes + d[2].writes == 0 && d[0].core.clock() == 0 && d[0].done_calls + d[1].done_calls + d[2].done_calls == 0);
  }

  // ===== Datagram checks =====
  {
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    uint8_t bad[MAX_DATAGRAM]; std::vector<uint8_t> good = c.w.sent_log.back(); std::memcpy(bad, good.data(), good.size()); bad[good.size() - 1] ^= 1;
    c[1].core.on_datagram(c.w.now, 5, "x", bad, good.size()); c[1].core.on_datagram(c.w.now + 100, 5, "x", bad, good.size());
    CHECK(c[1].count_logs("failed authentication") == 1);                  // once a minute per sender
    c[1].core.on_datagram(c.w.now + 61000, 5, "x", bad, good.size());
    CHECK(c[1].count_logs("failed authentication") == 2);
    // a datagram of a bridge of the other kind (single-bike component)
    std::vector<Entry> e1 = {rec_entry(9, MAC_C, mkbike(0, 0x55, 5))}; uint8_t pay[MAX_PAYLOAD]; size_t pn2 = serialize_payload(e1, pay, sizeof pay);
    uint8_t nn[NONCE_LEN] = {1}; uint8_t pk[MAX_DATAGRAM];
    size_t l2 = seal(KEY, KIND_SINGLE, 0, MAC_C, 9, nn, pay, pn2, pk, sizeof pk);
    c[1].core.on_datagram(c.w.now, 6, "x", pk, l2); c[1].core.on_datagram(c.w.now + 10, 6, "x", pk, l2);
    CHECK(c[1].count_logs("single and dual bridges do not sync", (int) Level::WARN) == 1 && c[1].core.table().find(addr_of(0x55)) == nullptr && c[1].core.clock() == 1);
    // our own datagram is ignored
    l2 = seal(KEY, KIND_DUAL, 0, c[1].mac, 9, nn, pay, pn2, pk, sizeof pk); c[1].core.on_datagram(c.w.now, 6, "x", pk, l2);
    CHECK(c[1].core.table().find(addr_of(0x55)) == nullptr && c[1].core.clock() == 1);
    // no "too far ahead" refusal (the clock is a maximum, so nobody is cut off); only the end of the number range
    std::vector<Entry> far = {rec_entry(1 + (1u << 24) + 1, MAC_C, mkbike(0, 0x55, 5))}; pn2 = serialize_payload(far, pay, sizeof pay);
    l2 = seal(KEY, KIND_DUAL, 0, MAC_C, 5, nn, pay, pn2, pk, sizeof pk); c[1].core.on_datagram(c.w.now, 6, "x", pk, l2);
    CHECK(c[1].core.clock() == 2 + (1u << 24));
    far = {rec_entry(UINT32_MAX - (1u << 20) + 1, MAC_C, mkbike(0, 0x56, 5))}; pn2 = serialize_payload(far, pay, sizeof pay);
    l2 = seal(KEY, KIND_DUAL, 0, MAC_C, 5, nn, pay, pn2, pk, sizeof pk); c[1].core.on_datagram(c.w.now, 6, "x", pk, l2); c[1].core.on_datagram(c.w.now + 10, 6, "x", pk, l2);
    CHECK(c[1].core.clock() == 2 + (1u << 24) && c[1].count_logs("end of the number range", (int) Level::WARN) == 1);
    far = {rec_entry(UINT32_MAX - (1u << 20), MAC_C, mkbike(0, 0x56, 5))}; pn2 = serialize_payload(far, pay, sizeof pay);
    l2 = seal(KEY, KIND_DUAL, 0, MAC_C, 5, nn, pay, pn2, pk, sizeof pk); c[1].core.on_datagram(c.w.now, 6, "x", pk, l2);
    CHECK(c[1].core.clock() == UINT32_MAX - (1u << 20));
  }
  {   // a time source that is not valid never makes a bridge drop datagrams; it says so now and then; a clock a day ahead is taken and noted
    Cluster c({MAC_A}, true); c[0].time_valid = false; c.w.step(2000);
    uint8_t pay[MAX_PAYLOAD], nn[NONCE_LEN] = {1}, pk[MAX_DATAGRAM];
    std::vector<Entry> e = {rec_entry(3, MAC_C, mkbike(0, 0x56, 5))}; size_t pn2 = serialize_payload(e, pay, sizeof pay);
    size_t l2 = seal(KEY, KIND_DUAL, 0, MAC_C, 5, nn, pay, pn2, pk, sizeof pk);
    c[0].core.on_datagram(c.w.now, 6, "x", pk, l2); c.w.step(2000);
    CHECK(c[0].store.size() == 1 && c[0].core.clock() == 5);
    CHECK(c[0].count_logs("time is not valid yet", (int) Level::WARN) == 1); c.w.step(300000); CHECK(c[0].count_logs("time is not valid yet") == 1);
    c.w.step(300000); CHECK(c[0].count_logs("time is not valid yet") == 2);                  // once per 10 minutes
    c[0].time_valid = true;
    uint32_t u = c.w.unix_base + c.w.now / 1000;
    e = {rec_entry(u + 86400 + 100, MAC_C, mkbike(0, 0x57, 5))}; pn2 = serialize_payload(e, pay, sizeof pay);
    l2 = seal(KEY, KIND_DUAL, 0, MAC_C, u + 86400 + 100, nn, pay, pn2, pk, sizeof pk); c[0].core.on_datagram(c.w.now, 6, "x", pk, l2); c.w.step(2000);
    CHECK(c[0].core.clock() == u + 86400 + 100 && c[0].count_logs("more than a day ahead", (int) Level::WARN) == 1 && c[0].in_store(addr_of(0x57)) != nullptr);
  }
  {   // a clock that jumps ahead and back: the later pairing on another bridge still wins (Lamport catch-up)
    Cluster c({MAC_A, MAC_B}, true); c.w.step(2000);
    c[0].time_off = 10000000;                                                // A's RTC is 115 days ahead
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(c[1].store.size() == 1 && meta(c[1], 0x10)->gen > c.w.unix_base + 9000000);
    c[0].time_off = 0;                                                       // and back to the real time
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xb1 && meta(c[0], 0x10)->gen == meta(c[1], 0x10)->gen);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);                    // later still, from the bridge with the repaired clock
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // some bridges with a time source, some without: the counter-only one follows the wall-clock one, and its later change still wins
    Cluster c({MAC_A, MAC_B}); c[0].has_time = true; c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(meta(c[1], 0x10)->gen >= c.w.unix_base);
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xb1);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // the tombstone/record order that the merge uses, as a table of decisions
    struct Case { uint32_t lg; const uint8_t *lo; uint32_t rg; const uint8_t *ro; bool wins; };
    Case cs[] = {{1, MAC_A, 2, MAC_A, true}, {2, MAC_A, 1, MAC_C, false}, {2, MAC_A, 2, MAC_B, true}, {2, MAC_B, 2, MAC_A, false}, {2, MAC_A, 2, MAC_A, false}};
    for (auto &x : cs) { Meta l{}, r{}; l.gen = x.lg; r.gen = x.rg; std::memcpy(l.origin, x.lo, 6); std::memcpy(r.origin, x.ro, 6); CHECK(remote_wins(&l, r) == x.wins); }
  }

  // ===== Cross-check with Python's cryptography (optional) =====
  if (argc >= 3) {
    std::ifstream f(argv[1], std::ios::binary);
    std::vector<uint8_t> pyp((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(!pyp.empty());
    OpenResult r = open(KEY, pyp.data(), pyp.size(), h, out, sizeof out, on);
    CHECK(r == OpenResult::OK);
    CHECK(h.clock == 0x01020304 && h.kind == KIND_DUAL && !std::memcmp(h.mac, MAC_B, 6));
    std::vector<Entry> got; CHECK(parse_payload(out, on, got) && got.size() == 3);
    if (got.size() == 3) {
      CHECK(got[0].meta.gen == 3 && !std::memcmp(got[0].meta.origin, MAC_A, 6) && got[0].meta.slot == 0 && got[0].peer[20] == 0xa1);
      CHECK(got[2].meta.tomb == 1 && got[2].meta.gen == 4);
    }
    uint8_t pl2[MAX_PAYLOAD]; size_t pn2 = serialize_payload(es, pl2, sizeof pl2);
    uint8_t outp[MAX_DATAGRAM]; size_t ol = seal(KEY, KIND_DUAL, 0, MAC_B, 0x01020304, nonce, pl2, pn2, outp, sizeof outp);
    std::ofstream o(argv[2], std::ios::binary); o.write((const char *) outp, ol);
  }
  std::printf("%d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}

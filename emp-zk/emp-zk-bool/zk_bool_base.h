#ifndef EMP_ZK_BOOL_BASE_H__
#define EMP_ZK_BOOL_BASE_H__

// The emp-zk-bool proof engine — a standalone class (no emp-tool Backend
// inheritance, no global pointer) wrapped by ZKBoolContext (zk_context.h) and
// owned by ZKBoolSession (zk_session.h). Single-threaded; one BoolIO* drives both
// the gate-level bool stream and Ferret's OT-extension data.
//
// Layout:
//   - zk_bool_base.h     — ZKBoolBase: shared state, the typed gate / I-O surface
//                          (public_block/xor_block + the virtual and_block /
//                          not_block / feed_bits / reveal_bits), and the AND-gate
//                          batch correctness-check entry point with virtual hooks
//                          for the role-specific check and aggregator.
//   - zk_bool_prover.h   — ZKBoolProver: ALICE-side methods (auth_compute_and,
//                          authenticated_bits_input, verify_output, finalize_macs,
//                          hooks) and the gate/I-O overrides routing to them.
//   - zk_bool_verifier.h — symmetric for the verifier.
//
// The triple-generation state and methods live directly on the engine
// hierarchy: shared state on the base, prover-specific methods in ZKBoolProver,
// verifier-specific in ZKBoolVerifier — the party split is by subclass, so no
// method carries runtime party dispatch (`if (party == ALICE) … else …`).

#include <emp-tool/emp-tool.h>
#include "emp-ot/emp-ot.h"

#include "emp-zk/emp-zk-bool/zk_wire.h"
#include "emp-zk/emp-zk-bool/bool_io.h"
#include "emp-zk/emp-zk-bool/polynomial.h"
#include <memory>
#include <string_view>

namespace emp {
using namespace std;

// The f2k wire type: an authenticated F(2^128) value (val, mac). Same
// storage as the sVOLE carrier; named for its role as a circuit wire.
using F2kAuthValue = AuthValueF2k;

// The emp-zk-bool proof engine: a standalone class (no emp-tool Backend, no
// global pointer) wrapped by ZKBoolContext (zk_context.h) and owned by
// ZKBoolSession (zk_session.h). It works purely in raw `block`s and never names
// the typed circuit layer, so it sits below ZKBoolContext / ZKInt in the include
// order. Party-specific gate and I/O behaviour is virtual on its own vtable: the
// prover /
// verifier subclasses implement and_block / not_block / feed_bits / reveal_bits.
class ZKBoolBase {
public:
  static constexpr int64_t CHECK_SZ = 1024 * 1024;

  int party;            // ALICE (prover) or BOB (verifier)

  // ---- Shared state ---------------------------------------------------
  block delta;          // Ferret global secret. Prover side just stores it.
  int64_t gid = 0;      // Number of AND gates issued.
  block pub_label[2];   // Labels for PUBLIC-input bits.

  // Fiat–Shamir seeds of the AND-gate and f2k batch checks: the transcript
  // digest under a per-check domain and this proof's session id (zero on a
  // channel without a session root).
  static constexpr std::string_view kAndCheckDomain = "emp-zk:bool:and-check";
  static constexpr std::string_view kF2kCheckDomain = "emp-zk:bool:f2k-check";
  block check_sid = zero_block;

  // Permutation proofs (including those inside a RAM, ROM or set) that hold
  // records their check has not checked yet. ZKPermProof keeps the count, and
  // ZKBoolSession::finalize() requires it to be zero.
  int64_t unchecked_perm_proofs = 0;

  // AND-gate triple buffer (ALICE-side: cleartext+MAC; BOB-side: keys only).
  int64_t check_cnt = 0;
  std::vector<block> andgate_out_buffer;
  std::vector<block> andgate_left_buffer;
  std::vector<block> andgate_right_buffer;

  // ---- f2k wire support (lazily initialised on first f2k op) ----------
  // The second wire type: authenticated F(2^128) values, sharing this
  // backend's Δ and its one Ferret. f2k_vole streams fresh authenticated
  // values for f2k_mul; the left/right mac buffers (and, on the prover, the
  // val buffers) feed the batch multiplication check (f2k_check_manage). The
  // polynomial-product variant lives in ZKPermProof, its sole caller.
  // Conversion from bits is a local Σ·Xⁱ map (same Δ), so only
  // multiplication is interactive.
  bool f2k_ready = false;
  F2kVOLE<AuthValueF2k> *f2k_vole = nullptr;
  int64_t f2k_buffer_sz = 0;
  int64_t f2k_authval_cnt = 0, f2k_check_cnt = 0;
  std::vector<AuthValueF2k> f2k_auth_buffer;       // pre-drawn VOLE values
  std::vector<block> f2k_left_val, f2k_left_mac;   // vals: prover only
  std::vector<block> f2k_rght_val, f2k_rght_mac;
  // Dedicated VOLE buffer for f2k_input (committing a cleartext field
  // element). Kept separate from the mul buffer so that f2k_check, which
  // takes the last f2k_check_cnt VOLE draws to be the mul outputs, stays
  // right. Allocated and filled on the first f2k_input, refilled when
  // exhausted.
  std::vector<AuthValueF2k> f2k_in_buffer;
  int64_t f2k_in_cnt = 0;

  GaloisFieldPacking pack;
  BoolIO  *io  = nullptr;
  PRG prg;
  SilentFerret *ferret = nullptr;
  PolyProof  *polyproof = nullptr;

  // Output-MAC accumulator. Hash + scratch buffer; finalize at teardown.
  Hash auth_hash;
  vector<block> auth_tmp;

  // ---- Lifecycle ------------------------------------------------------

  // `expected_cots` sizes the SilentFerret prepay: pass the number of COTs the
  // proof will draw (≈ AND gates + authenticated inputs + check overhead) and
  // begin() ships ALL correction traffic + malicious checks up front, so the
  // whole proof's COT consumption is wire-free. 0 (the default) uses the
  // per-round streaming begin() — safe for an unknown circuit size, at the cost
  // of one COT-correction burst per ~15M-COT round.
  ZKBoolBase(int p, BoolIO *io_, int64_t expected_cots = 0)
      : party(p), io(io_) {
    // Before any traffic: a BoolIO with the wrong flag would send on the
    // verifier or receive on the prover.
    expecting(io_ != nullptr, "ZKBoolBase: io channel must not be null");
    expecting(io_->sender == (p == ALICE),
              "ZKBoolBase: the BoolIO's sender flag must be true on the prover "
              "and false on the verifier");
    ferret = new SilentFerret(3 - p, io_, /*malicious=*/true);
    delta = ferret->Delta;           // Δ sampled in Ferret's ctor
    // One persistent SilentFerret streaming session for the whole proof. COTs
    // are drawn lazily, one per AND gate, straight from the streaming interface
    // (its leftover buffer); no separate pre-drawn COT pool is kept. Closed in
    // the destructor.
    if (expected_cots > 0) ferret->begin(expected_cots);
    else                   ferret->begin();
    // Both parties draw the check session id here, at the same point of setup.
    if (io_->has_session_root()) check_sid = io_->next_session_id().value();

    // Buffers for the QuickSilver AND-gate batch check (left/right inputs +
    // output MAC, folded once per CHECK_SZ gates with an FS-derived chi). Each
    // gate draws its fresh COT from ferret->next_n() at gate time.
    andgate_out_buffer.resize(CHECK_SZ);
    andgate_left_buffer.resize(CHECK_SZ);
    andgate_right_buffer.resize(CHECK_SZ);

    // Public-input label table — known to both parties by design.
    // PRP(1) key, distinct from ZKFpExec's PRP(0), so the two public
    // outputs live in disjoint pseudorandom domains. Both labels start
    // LSB-cleared; the prover's ctor then sets the LSB of pub_label[1], and
    // the verifier's xors zdelta into it.
    pub_label[0] = makeBlock(0, 0);
    pub_label[1] = bit0_mask;
    PRP(makeBlock(0, 1)).permute_block(pub_label, 2);
    pub_label[0] = clear_lsb(pub_label[0]);
    pub_label[1] = clear_lsb(pub_label[1]);

    polyproof = new PolyProof(p, io_, ferret);
  }

  virtual ~ZKBoolBase() {
    delete polyproof;   // PolyProof::batch_check draws COTs via next_n — session still open
    // f2k machinery (only allocated if some f2k op ran). The leftover
    // f2k batch check already happened in the subclass dtor — it needs
    // the live vtable and the open Ferret session — so here we only
    // free, ahead of the Ferret that the f2k VOLE draws from. delete
    // nullptr is a no-op when f2k was unused.
    delete f2k_vole;
    ferret->end();      // close the persistent streaming session (final round + chi-fold check)
    delete ferret;
  }

  // ---- Helper bit ops -------------------------------------------------
  // The authenticated-bit format keeps the cleartext bit in the LSB and
  // the MAC in the upper 127 bits. clear_lsb / with_lsb / xor_delta_if
  // express that as named ops rather than ad-hoc choice[]/minusone tricks.
  static block clear_lsb(block b) {
    return b & makeBlock(0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFEULL);
  }
  // Branchless: bool → 0 or 1 directly.
  static block with_lsb(block b, bool v) {
    return clear_lsb(b) ^ makeBlock(0, static_cast<int64_t>(v));
  }
  // Branchless: -(int64_t)cond is 0 or all-ones; ANDing delta with that
  // mask gives delta or zero, which is then XORed unconditionally.
  block xor_delta_if(block b, bool cond) const {
    const int64_t m = -static_cast<int64_t>(cond);
    return b ^ (delta & makeBlock(m, m));
  }

  // ---- Gate surface (what ZKBoolContext's gate ops route to) ----------
  // Shared, non-virtual: public constants and XOR are party-agnostic.
  block public_block(bool b) const { return pub_label[b]; }
  block xor_block(block l, block r) const { return l ^ r; }
  uint64_t num_and() const { return gid; }

  // Party-specific gates / I-O, implemented by the prover / verifier subclass.
  virtual block and_block(block l, block r) = 0;
  virtual block not_block(block in) = 0;
  virtual void feed_bits(block *out, int from_party, const bool *in, size_t n) = 0;
  virtual void reveal_bits(bool *out, int to_party, const block *in, size_t n) = 0;

  // The Fiat–Shamir seed of one batch check (see kAndCheckDomain). Call it
  // after io->flush(), so that both parties' transcripts hold the same bytes.
  block check_seed(std::string_view domain) const {
    return RO(domain, check_sid).absorb(io->io->get_digest()).squeeze_block();
  }

  // ---- AND-gate batch correctness check (single-threaded) ------------
  //
  // Derives a Fiat-Shamir seed from the io hash, runs the role-specific
  // reduction over the check_cnt buffered triples in one pass, then
  // hands off to the role-specific aggregator that does the network
  // exchange + compare. Fires once per CHECK_SZ buffered ANDs.
  void andgate_correctness_check_manage() {
    io->flush();
    block seed = check_seed(kAndCheckDomain);
    // ALICE writes (A0, A1) into sum[0..1]; BOB writes B into sum[0].
    block sum[2] = { zero_block, zero_block };
    andgate_correctness_check(sum, check_cnt, seed);
    andgate_correctness_aggregate(sum);
    io->flush();
  }

  // Reduction over the buffered triples. ALICE writes the (Δ⁰, Δ¹)
  // coefficients into ret[0..1]; BOB writes its check polynomial into
  // ret[0].
  virtual void andgate_correctness_check(block *ret, int64_t task_n,
                                         block chi_seed) = 0;

  // Trailing role-specific aggregation: ALICE packs + sends `A_star`,
  // BOB receives and verifies with cmpBlock.
  virtual void andgate_correctness_aggregate(block *sum) = 0;

  // ---- f2k wire ops ---------------------------------------------------
  //
  // Authenticated F(2^128) arithmetic on (val, mac) block pairs. Linear
  // ops (f2k_add_const) are local; f2k_mul is interactive and buffers its
  // triples for the batch check (f2k_check_manage), which fires once per
  // f2k_buffer_sz multiplications and again at teardown. (The degree-N
  // product variant lives in ZKPermProof.)

  // Allocate the f2k stream + buffers on first use; pure-bool proofs never
  // pay for it. The f2k VOLE draws its COTs from this backend's Ferret, so
  // its values sit under the same Δ as the bits. It must not have a Ferret
  // of its own: that one would take its Δ from the verifier separately, and
  // under two different Δs the masks of the f2k batch check stop canceling,
  // so the check value would give the verifier the prover's values.
  void f2k_init() {
    if (f2k_ready) return;
    f2k_vole = new F2kVOLE<AuthValueF2k>(party, io, /*malicious=*/true,
                                         tuning::ferret_b10, ferret);
    f2k_buffer_sz = f2k_vole->chunk_aligned_buf_sz();
    f2k_auth_buffer.resize(f2k_buffer_sz);
    f2k_left_mac.resize(f2k_buffer_sz);
    f2k_rght_mac.resize(f2k_buffer_sz);
    if (party == ALICE) {              // the verifier holds no cleartext
      f2k_left_val.resize(f2k_buffer_sz);
      f2k_rght_val.resize(f2k_buffer_sz);
    }
    f2k_in_cnt = f2k_buffer_sz;        // sentinel: fill on first f2k_input
    f2k_ready = true;
    f2k_pre_buffer_refill();
  }

  // Commit a cleartext F(2^128) value as an authenticated wire (the f2k
  // analogue of authenticated-bit input). `v` is the cleartext on the
  // prover; the verifier's `v` argument is ignored and its returned val
  // lane is zero. Draws a fresh VOLE pair from the dedicated input buffer
  // and ships the masking difference so the wire carries `v` under the
  // shared Δ: mac_A == key_B ^ v·Δ. Party-agnostic signature.
  F2kAuthValue f2k_input(block v) {
    f2k_init();
    if (f2k_in_cnt == f2k_buffer_sz) {
      if (f2k_in_buffer.empty()) f2k_in_buffer.resize(f2k_buffer_sz);
      f2k_vole->run(f2k_in_buffer.data(), f2k_buffer_sz);
      f2k_in_cnt = 0;
    }
    AuthValueF2k r = f2k_in_buffer[f2k_in_cnt++];
    if (party == ALICE) {
      block diff = v ^ r.val;
      io->send_data(&diff, sizeof(block));
      return AuthValueF2k{ v, r.mac };
    }
    block diff;
    io->recv_data(&diff, sizeof(block));
    gfmul(delta, diff, &diff);
    return AuthValueF2k{ zero_block, r.mac ^ diff };
  }

  // Bulk-refill the pre-drawn VOLE buffer (one chunk-aligned run, so no
  // leftover) and reset the consume cursor.
  void f2k_pre_buffer_refill() {
    f2k_vole->run(f2k_auth_buffer.data(), f2k_buffer_sz);
    f2k_authval_cnt = 0;
  }

  // Pack a cleartext F(2^128) value v into the MAC layout the polynomial
  // product expects: commit the 128 bits of v (low limb first) as
  // prover-owned authenticated bits, one COT each, and pack them as Σ vᵢ·Xⁱ.
  // The verifier's v is ignored.
  block f2k_pack_v(block v) {
    const uint64_t limb[2] = { (uint64_t)_mm_extract_epi64(v, 0),
                               (uint64_t)_mm_extract_epi64(v, 1) };
    bool bits[128];
    for (int i = 0; i < 128; ++i)
      bits[i] = ((limb[i / 64] >> (i % 64)) & 1) != 0;
    block packbuf[128], m;
    feed_bits(packbuf, ALICE, bits, 128);
    pack.packing(&m, packbuf);
    return m;
  }

  // Bundle a (cleartext-field, mac) pair into an f2k wire. The cleartext
  // val is meaningful only on the prover; the verifier's val lane is
  // forced to zero. This is the bit→f2k conversion's output shape — the
  // mac is already Σ wireᵢ·Xⁱ — so callers can hand the same code path the
  // wire on both sides without a party branch.
  F2kAuthValue f2k_wire(block val, block mac) const {
    return AuthValueF2k{ party == ALICE ? val : zero_block, mac };
  }

  // Local linear f2k ops (no VOLE, no communication, party-agnostic): the
  // val/mac lanes are both linear in the wire, so scaling by a *public*
  // field constant or adding two wires is just the same gfmul / XOR on each
  // share. Used to collapse a multi-block element into one via a public
  // random linear combination Σ cⱼ·Bⱼ before the permutation product.
  F2kAuthValue f2k_mul_const(const F2kAuthValue &a, block c) const {
    F2kAuthValue r;
    gfmul(c, a.val, &r.val);
    gfmul(c, a.mac, &r.mac);
    return r;
  }
  F2kAuthValue f2k_add(const F2kAuthValue &a, const F2kAuthValue &b) const {
    return AuthValueF2k{ a.val ^ b.val, a.mac ^ b.mac };
  }

  // Role-specific f2k arithmetic + batch check (implemented by the
  // prover / verifier subclasses). Wires are F2kAuthValue (val, mac).
  virtual void f2k_add_const(F2kAuthValue &out, const F2kAuthValue &in,
                             block c) = 0;
  virtual void f2k_mul(F2kAuthValue &out, const F2kAuthValue &a,
                       const F2kAuthValue &b) = 0;
  virtual block f2k_mul_v(int64_t N, const block *vals) = 0;
  virtual void f2k_check_manage() = 0;
};

} // namespace emp

#include "emp-zk/emp-zk-bool/zk_bool_prover.h"
#include "emp-zk/emp-zk-bool/zk_bool_verifier.h"

#endif

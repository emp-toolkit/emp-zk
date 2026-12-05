# EMP-zk
![build](https://github.com/emp-toolkit/emp-zk/workflows/build/badge.svg)
[![CodeQL](https://github.com/emp-toolkit/emp-zk/actions/workflows/codeql.yml/badge.svg)](https://github.com/emp-toolkit/emp-zk/actions/workflows/codeql.yml)

<img src="https://raw.githubusercontent.com/emp-toolkit/emp-readme/main/art/logo-full.jpg" width=300px/>

emp-zk implements zero-knowledge proofs: a prover convinces a verifier that a
circuit accepts the prover's secret witness, and reveals nothing else. The
protocols follow [Wolverine](https://eprint.iacr.org/2020/925),
[Quicksilver](https://eprint.iacr.org/2021/076) and
[Mystique](https://eprint.iacr.org/2021/730):

- **`emp-zk-bool`**: proofs for Boolean circuits. A `ZKBoolSession` runs the
  proof, and circuit values are emp-tool's types over its context: `ZKBit`,
  the runtime-width `ZKUInt` / `ZKInt`, and the fixed-width `Int_T<…, N>`. The
  correlated OTs come from emp-ot's `SilentFerret`.
- **`emp-zk-arith`**: proofs over the prime field p = 2⁶¹ − 1 (`IntFp`), with
  private inputs, multiplication, inner products and polynomial relations,
  and conversion between Boolean and arithmetic values (edabits). Matrix
  multiplication and SIS are tested examples (`test/arith/`).
- **RAM, ROM and set membership** (`ZKRam`, `ZKROM`, `ZKSet`) and a
  permutation proof, built on the Boolean session.

## Requirements

- CMake ≥ 3.21 (emp-tool needs ≥ 3.25)
- A C++20 compiler
- OpenSSL ≥ 3.0
- [emp-tool](https://github.com/emp-toolkit/emp-tool) and
  [emp-ot](https://github.com/emp-toolkit/emp-ot) ≥ 1.0

## Build and install

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cmake --install build      # respects CMAKE_INSTALL_PREFIX
```

If emp-tool / emp-ot are in sibling source trees rather than installed, point
CMake at their build directories:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
    -Demp-tool_DIR=/path/to/emp-tool/build \
    -Demp-ot_DIR=/path/to/emp-ot/build
cmake --build build -j
```

## Consuming from another CMake project

After `cmake --install build`:

```cmake
find_package(emp-zk 1.0 REQUIRED)
target_link_libraries(my-app PRIVATE emp-zk::emp-zk)
```

The `emp-zk::emp-zk` target transitively pulls in `emp-ot::emp-ot` and
`emp-tool::emp-tool`.

## Test

```bash
ctest --test-dir build --output-on-failure
```

Tests under `test/bool/`, `test/arith/`, and `test/ram-zk/` exercise each
module: Boolean and arithmetic ZK, polynomial and inner-product proofs, a
SHA-256 circuit, edabit bool↔arith conversion, and RAM / ROM / set-membership
ZK. `test/bool/cheat.cpp` runs a cheating prover against each Boolean check,
and `test/ram-zk/cheat.cpp` against the RAM, ROM, set and permutation proofs.
Two-party tests are driven by the top-level `./run` wrapper, which starts
both parties on localhost and passes any further arguments to both. It fails
if either party fails, and stops both after `EMP_RUN_TIMEOUT` seconds (default
120; ctest allows 600); set it higher for long benchmark runs.

For a two-machine run, set the port with `EMP_PORT` and point party 2 at
party 1 with `EMP_PEER_IP` (only the party id is positional):

```bash
# host A (party 1)
EMP_PORT=12345 ./build/test_bool_example 1
# host B (party 2)
EMP_PORT=12345 EMP_PEER_IP=<host-A-address> ./build/test_bool_example 2
```

## Security

Research software; there has been no independent security audit. Please report
vulnerabilities by email to Xiao Wang (wangxiao1254@gmail.com).

- **Boolean soundness.** Each check of the Boolean core accepts a cheating
  prover with probability about 2⁻¹²⁶. That covers every AND-gate and f2k
  multiplication batch of a `ZKBoolSession`, every batch of the `zkp_*`
  polynomial gadgets, and the digest of revealed values. The
  global key Δ carries 127 bits of entropy, and a false value leaves an error of
  degree at most 2 in Δ. The AND-gate and f2k checks take their challenges from
  the transcript (Fiat–Shamir), so a prover that evaluates the hash q times adds
  about q·2⁻¹²⁸.
- **Memory soundness.** A permutation proof (`ZKPermProof`, and the RAM, ROM
  and set built on it) over |A| records accepts a false claim with
  probability about q·|A|·2⁻¹²⁸ + 2⁻¹²⁷, plus about q·2⁻¹²⁸ + 5·2⁻¹²⁷ for each
  batch of its product check, where q counts the prover's evaluations of the
  transcript hash (Fiat–Shamir); the terms in 2⁻¹²⁷ come from guessing Δ, which
  a prover cannot test offline. `ZKRam` and `ZKROM` allow at most `T`
  accesses and `ZKSet` at most `max_queries` queries; both bounds are
  enforced. Each of them must run its `check()` before
  `ZKBoolSession::finalize()`, which aborts otherwise. That includes a `ZKSet`
  or a read/write `ZKRam` that was never used, since a set adds its setup
  records at construction.
- **Arithmetic soundness is field-bounded, not 128-bit.** `emp-zk-arith` works
  over the prime field p = 2⁶¹ − 1, so its single-field consistency checks have
  soundness error on the order of 2⁻⁶¹.
- **Malicious mode is selective-abort, with provisional output.** A cheating
  prover is caught at the session's closing checks (`ZKBoolSession::finalize()`
  on the Boolean side; the arithmetic side settles its checks at teardown), and
  revealed values are provisional until finalization succeeds — do not act on a
  revealed value across a trust boundary before that point.
- There is no systematic constant-time guarantee.

## [Acknowledgement, Reference, and Questions](https://github.com/emp-toolkit/emp-readme/blob/main/README.md#citation)

Please send email to Xiao Wang (wangxiao1254@gmail.com).

## License

Licensed under the Apache License, Version 2.0 — see [LICENSE](LICENSE).

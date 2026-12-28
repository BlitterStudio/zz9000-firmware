# ZZ9000 crypto and TLS acceleration

Copyright (C) 2024-2026, Dimitris Panokostas / BlitterStudio

The ZZ9000 firmware provides mailbox crypto operations for an Amiga host. It
runs the supported primitives on the Zynq Cortex-A9 and exchanges data through
shared buffers. The SDK exposes the service directly and the AmiSSL provider
uses it for TLS where the installed firmware advertises the required feature.

The current firmware service is version `0x00020000` and occupies opcodes
`0x0800` through `0x0805`. Its implementations use the firmware crypto code and
BearSSL routines for AES-GCM, P-256, ECDSA, RSA verification, and modular
exponentiation.

## Available operations

Query `ZZ9K_SERVICE_CRYPTO` before submitting work. The service descriptor
advertises `ZZ9K_CAP_CRYPTO`; its flags identify optional primitives that a
caller must gate individually.

| Operation | SDK entry point | Firmware support | Service flag when applicable |
|---|---|---|---|
| Hash and HMAC | `zz9k_crypto_hash()` | SHA-1, SHA-256, HMAC-SHA-1, HMAC-SHA-256 | None |
| MAC | `zz9k_crypto_hash()` | Poly1305 with a 32-byte key | None |
| Stream cipher | `zz9k_crypto_stream()` | ChaCha20 | None |
| AEAD | `zz9k_crypto_aead()` | ChaCha20-Poly1305, AES-128-GCM, AES-256-GCM | `ZZ9K_SERVICE_FLAG_CRYPTO_AES_GCM` for AES-GCM |
| Key exchange | `zz9k_crypto_kx()` | X25519, P-256 ECDH, P-256 public-key generation | `ZZ9K_SERVICE_FLAG_CRYPTO_X25519`, `ZZ9K_SERVICE_FLAG_CRYPTO_P256`, `ZZ9K_SERVICE_FLAG_CRYPTO_P256_KEYGEN` |
| Signature verification | `zz9k_crypto_verify()` | ECDSA P-256/SHA-256 and RSA PKCS#1 v1.5/SHA-256 | `ZZ9K_SERVICE_FLAG_CRYPTO_ECDSA_P256`, `ZZ9K_SERVICE_FLAG_CRYPTO_RSA_2048` |
| Modular exponentiation | `zz9k_crypto_modpow()` | `base^exp mod modulus` for a modulus of up to 4096 bits, on ARM core 1 only | `ZZ9K_SERVICE_FLAG_CRYPTO_MODPOW` |

`ZZ9K_SERVICE_FLAG_CRYPTO_RSA_2048` is the compatibility flag name. The
firmware verification path accepts RSA moduli and signatures up to 4096 bits.
It expects a SHA-256 digest, an RSA public key encoded as modulus followed by a
four-byte big-endian exponent, and a signature as wide as the modulus.

The SDK ABI also names SHA-384, SHA-512, and BLAKE2S hash algorithms. Current
firmware returns `ZZ9K_STATUS_UNSUPPORTED` for them. Do not use the ABI enum as
a support list.

## Calling the service

Use the descriptor builders in `include/zz9k/crypto.h` and the transport API
in `host/include/zz9k/host.h`. Amiga callers use the equivalent `ZZ9K*` library
vectors from `amiga/include/clib/zz9k_protos.h`.

1. Open the board, then call `zz9k_query_service()` with
   `ZZ9K_SERVICE_CRYPTO`. Check the capability and the operation-specific
   service flags.
2. Allocate shared buffers with `zz9k_alloc_shared()`. Fill the input, key,
   nonce, AAD, and destination buffers, then build a descriptor that references
   their handles and offsets.
3. Submit the descriptor with `zz9k_crypto_hash()`, `zz9k_crypto_stream()`,
   `zz9k_crypto_aead()`, `zz9k_crypto_kx()`, `zz9k_crypto_verify()`, or
   `zz9k_crypto_modpow()`.
   Read `ZZ9KCryptoResult` for byte count, algorithm, and flags. Verification
   returns its boolean result through `valid`.
4. Free every shared buffer and close the context when it is no longer needed.

For independent hash, stream, or AEAD records, use
`zz9k_crypto_hash_batch()`, `zz9k_crypto_stream_batch()`, or
`zz9k_crypto_aead_batch()` instead of issuing synchronous requests one at a
time. The batch APIs take `count`, `max_in_flight`, and `timeout_ticks`.
`ZZ9K_CRYPTO_BATCH_MAX_IN_FLIGHT` is `16U` in the host API.

### Descriptor rules

| Operation | Inputs and output |
|---|---|
| ChaCha20 | 32-byte key, 12-byte nonce, and a caller-supplied counter. Source and destination are the same length. |
| ChaCha20-Poly1305 | 32-byte key and 12-byte nonce. Encryption appends a 16-byte tag; decryption reads the appended tag. |
| AES-GCM | 16-byte AES-128 or 32-byte AES-256 key and a 12-byte nonce. Encryption appends a 16-byte tag; decryption reads the appended tag. `zz9k_crypto_build_aes_gcm_desc()` encodes the selected AES algorithm in the AEAD flags. |
| X25519 | 32-byte scalar, 32-byte peer point, and 32-byte shared-secret output. The firmware rejects an all-zero shared secret. |
| P-256 ECDH | 32-byte private scalar, 65-byte uncompressed peer point (`0x04 || X || Y`), and 32-byte shared-X-coordinate output. |
| P-256 key generation | Set `ZZ9K_CRYPTO_KX_FLAG_KEYGEN`; the 32-byte scalar produces a 65-byte uncompressed public point. Gate this operation on `ZZ9K_SERVICE_FLAG_CRYPTO_P256_KEYGEN`. |
| ECDSA P-256 verification | A 32-byte SHA-256 digest, a 65-byte uncompressed public point, and a raw 64-byte `r || s` signature. |
| Modular exponentiation | Base and result of `mod_length` bytes, exponent of `exp_length` bytes, modulus of `mod_length` bytes, all big-endian unsigned. Both lengths run from 1 to `ZZ9K_CRYPTO_MODPOW_MAX_BYTES` (512). The modulus must be odd and greater than 1 and the base lower than the modulus, or the card answers `ZZ9K_STATUS_BAD_REQUEST`. `flags` must be 0, or the card answers `ZZ9K_STATUS_UNSUPPORTED`. The result buffer may overlap the inputs. Gate this operation on `ZZ9K_SERVICE_FLAG_CRYPTO_MODPOW`. |

The AEAD descriptor carries its algorithm in bits 8 through 15 of `flags`.
A zero algorithm field selects ChaCha20-Poly1305. Set only
`ZZ9K_CRYPTO_AEAD_FLAG_DECRYPT` in addition to the algorithm field.

### Modular exponentiation

`zz9k_crypto_modpow()` computes `dst = base^exp mod modulus`. The first user is
an SRP-6a pairing with a 3072-bit group, where the exponentiations are the
costly step. `zz9k_crypto_build_modpow_desc()` builds the descriptor from the
handles, offsets, and lengths of the four buffers and checks the handles and
length limits. The card checks the values.

The firmware runs the operation on ARM core 1 only and never on core 0. It
answers `ZZ9K_STATUS_BUSY` when core 1 cannot take it: core 1 is down or held
by an ARM app, the request is not the last in its mailbox batch, or the task
queue is full. A caller that sees `BUSY` retries later or computes the result
itself. The run time depends only on `mod_length` and `exp_length`, not on the
values, because the firmware uses the BearSSL constant-time `br_i31_modpow_opt`
routine. A 4096-bit modulus with a 4096-bit exponent can take a few
seconds, so `zz9k_crypto_modpow()` waits up to
`ZZ9K_CRYPTO_MODPOW_TIMEOUT_TICKS` (30 seconds) for the reply.

`zz9k-cryptobench` checks the operation against Python `pow()` results for the
3072-bit SRP group of RFC 5054 with 256, 512, and 1024-bit exponents, then
times it. It runs at most 8 iterations per exponent size and exits with a
non-zero status on a wrong result or a failed call. On a Zorro III card in an
A4000 with a 68060 (firmware `ab165fd6`, `zz9k.library` 2.45), each call took,
including the round trip:

| 3072-bit modulus, exponent | ms per call |
|---|---:|
| 256 bits | 88 |
| 512 bits | 166 |
| 1024 bits | 322 |

For comparison, BoingCast's 68060 assembler needs about 10.9 s for the two
exponentiations of its SRP proof (512-bit and 1025-bit exponents), which take
about 0.5 s together on the card.

## Performance results

These are recorded hardware measurements, not source-derived results. They
were collected on a 68060 with an EClock of 709 kHz.

### Board offload

These figures were recorded with the completion IRQ armed. A raw round-trip
probe measured 225 to 339 µs, with a 279 µs average.

| Metric | Result |
|---|---:|
| `SDK ping` | 0.28 ms/call, 3342 calls/s |
| ChaCha20-Poly1305 synchronous break-even | 64 B |
| ChaCha20-Poly1305 synchronous, 16 KB | 8550 KiB/s |
| AES-128-GCM synchronous, 16 KB | 3588 KiB/s |
| AES-128-GCM batch, 16 KB | 3969 KiB/s |
| X25519 | 3.15 ms/op, 250 times the software rate |
| P-256 ECDH | 8.91 ms/op |
| P-256 key generation | 6.26 ms/op |
| ECDSA P-256 verification | 15.90 ms/op |
| RSA-2048 verification | 6.51 ms/op |

64-byte batched records reached 578 KiB/s, against 162 KiB/s synchronous.
An earlier `zz9k-cryptobench` run with 16 iterations per size, made before the
synchronous wait was fixed, recorded `SDK ping pipe` at 11,193 calls/s and
pipelined ChaCha20-Poly1305 at 16 KB at about 9,539 KiB/s.

### Software baselines

`zz9k-cryptobench` timed the SDK software fallback on the m68k with 16
iterations per size:

| Record | ChaCha20-Poly1305 KiB/s | AES-128-GCM KiB/s |
|---|---:|---:|
| 64 B | 96 | 7 |
| 256 B | 146 | 9 |
| 1 KB | 161 | 10 |
| 4 KB | 158 | 10 |
| 16 KB | 162 | 10 |

| Primitive | Software m68k |
|---|---:|
| X25519 | 790.75 ms/op |
| P-256 ECDH | 9593 ms/op |
| ECDSA P-256 verification | 19123 ms/op |
| RSA-2048 PKCS#1 verification, `e=65537` | 1379 ms/op |

## AmiSSL provider results

The built-in AmiSSL provider is documented in
[zz9k-amissl-provider.md](zz9k-amissl-provider.md). The recorded 68060
application tests used wall-clock seconds, where lower is better. They compare
the drop-in library with offload enabled, that same library with
`ENV:ZZ9K_DISABLE_OFFLOAD` set, and the Aminet AmiSSL `os3-68060` build.

| Workload | Drop-in, offload enabled | Drop-in, offload disabled | Stock AmiSSL `os3-68060` |
|---|---:|---:|---:|
| IBrowse, `https://www.google.com/` | 12.95 | 15.36 | 15.18 |
| DOpus, SFTP transfer | 7.00 | 7.06 | 7.84 |

A separate recorded run used an `os3-68020` library on a 68060 and measured an
approximately 2.5x crypto slowdown. Use the library built for the target CPU.

## Status

The firmware implements the service, including AES-GCM, X25519, P-256 ECDH and
key generation, ECDSA P-256 verification, RSA PKCS#1 SHA-256 verification, and
modular exponentiation. The service catalog advertises the corresponding crypto
feature flags. An FPGA AES core is not implemented.

End-to-end hardware remeasurement of the P-256 and certificate-verification
browsing path through the AmiSSL provider has not been recorded.

## Related source

| Path | Contents |
|---|---|
| `include/zz9k/crypto.h` | Crypto descriptor builders and size constants. |
| `include/zz9k/abi.h` | Crypto opcodes, descriptors, algorithms, and service flags. |
| `host/include/zz9k/host.h` | Host transport calls and `ZZ9K_CRYPTO_BATCH_MAX_IN_FLIGHT`. |
| `amiga/include/clib/zz9k_protos.h` | Amiga library vectors. |
| `tools/zz9k-cryptobench.c` | Record and handshake benchmark program. |
| `tools/zz9k-handshake-model.h` | Parameterized offload cost and speedup calculator. |
| `tests/crypto_soft_test.c` | Software crypto reference tests. |
| `tests/cryptobench_logic_test.c` | Benchmark helper tests. |
| `amiga/provider/` | AmiSSL provider and its board offload backend. |

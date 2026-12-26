# Firmware repair plan

This plan covers the review of `b1fe263`. Firmware changes and host tests are complete. Unchecked items require real boards. No device has been flashed or read for this work.

For each change, add regression tests, document the affected functions and update the README. Run `pio run` and `pio run -e heltec_v3` after code changes. Require both to exit successfully. Record hardware results separately from build and host test results.

## 1. Bound compression and packet encoding

Files include `compression.cpp`, `compression.h`, `crypto.cpp` and `protocol.cpp`.

- [x] Pass output capacity into the compressor. Check space before writing each token or two-byte literal. Reject incomplete decompression and oversized input. Keep scratch buffers bounded on both boards.
- [x] Make `encodePacket()` reject bodies over 152 bytes. Propagate failure to every caller before queueing, transmitting or showing success. Land the size-based routing in step 5 before release.
- [x] Run host tests with AddressSanitizer and UndefinedBehaviorSanitizer. Cover empty input, exact capacity, one byte short, a 16-byte sender name, 600 uppercase characters and 151/152/153-byte packet bodies. Require exact round trips or explicit failure with no partial sends.

## 2. Make radio startup and frequency hopping recoverable

Files include `main.cpp`, `settings.cpp`, `input.cpp`, `display.cpp` and `mesh.cpp`.

- [x] Validate radio startup, channel allocation, channel count and slot bounds before indexing or taking a remainder. Build replacement tables before freeing the old ones. Handle invalid configurations and allocation failures in the UI.
- [x] Use one synchronization routine for boot, key changes and radio settings changes. Track the desired slot separately from the tuned slot. Retry busy retunes after RX/TX finishes. Report synchronization only once tuning succeeds.
- [x] Replace boot polling, HELLO reply delays and synchronous HELLO transmit waits with deadlines and radio completion events. Preserve channel-zero rendezvous, cold start and reply staggering. Generate timestamps at send time.
- [x] Simulate failed radio initialization, failed allocation, busy retunes, timeout and a bandwidth change that shrinks the channel table. Verify return to the correct simulated channel after rendezvous TX.
- [ ] Verify input and dashboard responsiveness on hardware during discovery and retuning.

## 3. Serialize BLE operations and protect LoRa service

Files include `ble.cpp`, `mesh.cpp`, `globals.h` and `main.cpp`.

- [x] Give one worker ownership of outbound client operations. Reuse a disconnected NimBLE client after disconnect completes. Refresh peer-specific services when changing peers. Coordinate scans and advertising with the worker and pass queued copies of peer data and status across tasks.
- [x] Queue ACKs with priority. Remove the blocking call from `sendAck()`. Preserve the correct next hop on LoRa fallback. Handle a full queue or failed connection explicitly and avoid duplicate broadcast fallback.
- [x] Alternate two simulated peers over 100 client operations, including failed connections and writes. Verify one allocation, ACK priority and unicast fallback without duplicate broadcasts.
- [ ] Repeat on hardware over at least 100 cycles. Check idle client count and free heap with `/settings`, continued scans, LoRa RX and fallback during interrupted writes.

## 4. Restore discovery and validate synchronization

Files include `ble.cpp`, `mesh.cpp`, `util.cpp` and `config.h`.

- [x] Use a new beacon marker such as `TDE5` and a four-byte name. The 31-byte budget includes 3 flag bytes, 2 manufacturer field bytes, 4 marker bytes, 4 seed bytes and 18 encrypted bytes. Share layout constants across encoder and decoder, assert the size at compile time and check NimBLE return values.
- [x] Version the HELLO sync fields and include the radio fingerprint. Use the same compatibility checks for advertisements, GATT and LoRa HELLOs. Reject invalid slots, incompatible settings and stale queued sync data. Ignore sync when hopping is disabled. Allow legacy discovery without accepting unverified timing.
- [x] Test old and new beacon layouts, malformed HELLOs, differing settings and matching peers. Confirm that only compatible peers change the epoch.
- [ ] Check the transmitted advertisement with an independent scanner. Expect the 26-byte manufacturer field to start with `TDE5`.

## 5. Choose fragmentation by encoded size and preserve complete messages

Files include `delivery.cpp`, `mesh.cpp`, `input.cpp`, `config.h` and `crypto.cpp`.

- [x] Prepare the encrypted payload once. Send up to 152 encoded bytes as DATA. Otherwise use up to eight fragments, each carrying 140 hex characters plus a 12-character header. Reject larger payloads explicitly. Treat 600 input bytes as an input ceiling, not a guaranteed delivery size.
- [x] Share sizing checks across chat, `/frag`, `/store` and emergency sends. Preserve emergency priority and type. Reject an oversized emergency with a visible error until the protocol supports fragmented emergencies. Keep failed input available for editing.
- [x] Reserve one logical queue entry for the complete envelope and generate its fragments on demand. Validate consistent sender, destination, base ID, count and index. Compute the completion mask in a wider integer before narrowing. Handle duplicate, missing, reordered and expired fragments.
- [x] Reproduce the review's 29-character uppercase and 55-character English cases. Test one through eight fragments, a ninth fragment, insufficient queue space and fragmentation disabled. Require complete delivery or a visible error.

## 6. Correct delivery status and leaf behavior

Files include `mesh.cpp`, `util.cpp` and `delivery.cpp`.

- [x] Validate and decode local DATA and emergency messages before recording acceptance or scheduling ACKs. Re-ACK accepted duplicates without displaying them twice. Match direct ACKs to the expected source, destination and message ID. Keep group ACK suppression.
- [x] Distinguish fragment receipt from successful message assembly. ACK a part only after accepting it. Require confirmation of successful reassembly and decoding before showing the whole message as delivered. Version any new receipt format. Treat legacy fragment ACKs as part receipts only.
- [x] Process local ACKs, compatible HELLOs and locally addressed replies before leaf forwarding restrictions. Prevent ordinary forwarding by leaves and retain the documented emergency exception.
- [x] Test decode failure, lost ACKs, duplicate retries, wrong-source ACKs, failed assembly and relay/leaf combinations. Confirm no false delivery indication. These checks do not authenticate senders under the current protocol.

## 7. Preserve retries across reboot

Files include `delivery.cpp`, `config.h`, `mesh.cpp` and `input.cpp`.

- [x] Persist a complete logical message with its type, destination, stable ID, encrypted payload and fragmentation metadata. Retry the full set when an assembly may have expired. Prevent overlapping retries from timers and HELLO events. Clear only the matching record after confirmed delivery.
- [x] Version the NVS schema. Preserve compatible legacy records and flag ambiguous partial records for review. Never resend a fragment as DATA. Handle full storage and failed writes without reporting success.
- [x] Simulate a reboot with a pending fragmented message. Check retry from part zero, duplicate retry triggers, receipt matching, legacy records and full or failed storage.
- [ ] Reboot a physical sender midway, wait past the assembly timeout, reconnect and verify one complete display and removal of only the acknowledged record. Repeat with a full queue and legacy NVS data.

## 8. Verify the release and update documentation

- [x] Reconcile README defaults, command behavior, input and encoded limits, packet layout, CRC position, ACK semantics, retry timing and upgrade instructions with the tested firmware.
- [ ] Test two T-Decks with FHSS, both board types on a matching fixed channel, BLE disabled, and a three-node route with a relay and a leaf. Exercise direct, group, emergency and stored messages during BLE scans and connection failures.
- [ ] Upgrade a test pair together before a wider rollout. Test mixed versions for safe discovery and accurate delivery status. Keep previous firmware images and a backup of test NVS data for rollback. Record board builds, test results and unresolved hardware failures before release.


## Verification record

| Check | Result |
|---|---|
| `pio run` | Passed for T-Deck with FHSS and BLE |
| `pio run -e heltec_v3` | Passed for fixed-channel Heltec with BLE |
| `pio run -e tdeck_fixed -e heltec_v3_lora` | Both bench variants passed |
| `python3 tests/run_host.py` | Passed under AddressSanitizer and UndefinedBehaviorSanitizer with hopping and BLE, fixed-channel BLE, and fixed-channel LoRa with fragmentation disabled |
| Physical devices | No board serial ports detected. Awaiting bench verification and private NVS backups |

The host suite simulates the clock, flash, radio, BLE and hardware callbacks. It substitutes a byte-preserving adapter for mbedTLS. It checks firmware logic, including a three-node route, without measuring RF behavior, actual encryption, task timing or flash durability. The previous local application binaries are in `rollback/b1fe263/` and ignored by Git. Keep the matching NVS backup with each original application before upgrading.

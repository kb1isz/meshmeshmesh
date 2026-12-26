// Complete-message admission, fragment receipts and durable unicast retries.
// All message and NVS state belongs to the main loop.
#include "globals.h"

namespace {
constexpr size_t MAX_ENVELOPE = FRAG_PART_CHARS * MAX_FRAGMENTS;
static_assert(MAX_FRAGMENTS <= 8, "Reassembly uses a byte mask");

// Keep a short receipt history after freeing the assembly. A lost final ACK
// must not force the receiver to display or assemble the same message twice.
struct Completed {
  uint32_t source, destination, base;
  uint8_t count;
  uint16_t checksums[MAX_FRAGMENTS];
};
Completed completed[16] = {};
uint8_t completedNext;

// The header is six bytes rendered as twelve hex characters.
bool fragmentHeader(const String &body, uint8_t &count, uint8_t &index, uint32_t &base) {
  uint8_t header[6];
  size_t len;
  if (body.length() <= FRAG_HEADER_CHARS || body.length() > MAX_BODY_LEN || body.length() % 2 ||
      !hexToBytes(body.substring(0, FRAG_HEADER_CHARS), header, sizeof(header), len) || len != 6)
    return false;
  count = header[0];
  index = header[1];
  base = readU32(header, 2);
  return count && count <= MAX_FRAGMENTS && index < count && base && base <= UINT32_MAX - index;
}

uint16_t partChecksum(const String &part) {
  return crc16Ccitt(reinterpret_cast<const uint8_t *>(part.c_str()), part.length());
}

// Write one versioned blob per stable slot. NVS replaces a key atomically.
// Version, packet type, fragment count, retries, destination, base ID, payload.
// A one-byte tombstone prevents old indexed records from being resurrected.
constexpr uint8_t STORE_VERSION = 2;
bool storeAvailable = false;
constexpr size_t STORE_HEADER = 12;
String slotKey(uint8_t slot) { return "v2_" + String(slot); }

bool writeRecord(uint8_t slot, const StoredMessage &record) {
  if (!storeAvailable || slot >= STORE_FORWARD_MAX_MESSAGES) return false;
  uint8_t data[STORE_HEADER + MAX_ENVELOPE] = {};
  size_t len = 1;
  if (record.active) {
    if (!record.body.length() || record.body.length() > MAX_ENVELOPE) return false;
    data[0] = STORE_VERSION;
    data[1] = record.fragmentCount ? PACKET_TYPE_FRAGMENT : PACKET_TYPE_DATA;
    data[2] = record.fragmentCount;
    data[3] = record.attempts;
    writeU32(data, 4, record.destination);
    writeU32(data, 8, record.messageId);
    memcpy(data + STORE_HEADER, record.body.c_str(), record.body.length());
    len = STORE_HEADER + record.body.length();
  }
  if (!preferences.begin("store_fwd", false)) return false;
  const bool ok = preferences.putBytes(slotKey(slot).c_str(), data, len) == len;
  preferences.end();
  return ok;
}

// Validate the full envelope before admitting it to the persistent queue.
bool validStored(const StoredMessage &record) {
  const size_t size = record.body.length();
  if (!record.destination || !record.messageId || size <= 2 * AES_BLOCK_LEN ||
      size > MAX_ENVELOPE || size % 2) return false;
  if (record.fragmentCount) {
    if (!ENABLE_MESSAGE_FRAGMENTATION ||
        record.fragmentCount != (size + FRAG_PART_CHARS - 1) / FRAG_PART_CHARS ||
        record.messageId > UINT32_MAX - (record.fragmentCount - 1)) return false;
  } else if (size > MAX_BODY_LEN) return false;
  for (size_t i = 0; i < size; ++i) if (fromHexNibble(record.body[i]) < 0) return false;
  return true;
}

// Legacy slots omitted the packet type. Quarantine possible fragments and
// undecodable records. Do not erase old keys during migration.
bool readRecord(uint8_t i, StoredMessage &record, bool &legacy) {
  const String key = slotKey(i);
  legacy = !preferences.isKey(key.c_str());
  if (legacy) {
    if (i >= preferences.getUChar("count", 0)) return true;
    const String prefix = "s" + String(i);
    record.destination = preferences.getUInt((prefix + "_d").c_str(), 0);
    record.messageId = preferences.getUInt((prefix + "_m").c_str(), 0);
    record.attempts = preferences.getUChar((prefix + "_a").c_str(), 0);
    record.body = preferences.getString((prefix + "_b").c_str(), "");
    uint8_t count, index;
    uint32_t base;
    String sender, text;
    if (fragmentHeader(record.body, count, index, base) ||
        !decryptPayload(record.body, sender, text)) return false;
    if (record.body.length() > MAX_BODY_LEN)
      record.fragmentCount = (record.body.length() + FRAG_PART_CHARS - 1) / FRAG_PART_CHARS;
  } else {
    // ESP32 Arduino String::concat reads the trailing null as well.
    uint8_t data[STORE_HEADER + MAX_ENVELOPE + 1] = {};
    const size_t len = preferences.getBytesLength(key.c_str());
    if (!len || len >= sizeof(data) || preferences.getBytes(key.c_str(), data, len) != len) return false;
    if (len == 1 && !data[0]) return true;
    if (len <= STORE_HEADER || data[0] != STORE_VERSION ||
        data[1] != (data[2] ? PACKET_TYPE_FRAGMENT : PACKET_TYPE_DATA)) return false;
    record.fragmentCount = data[2];
    record.attempts = data[3];
    record.destination = readU32(data, 4);
    record.messageId = readU32(data, 8);
    if (!record.body.concat(reinterpret_cast<const char *>(data + STORE_HEADER), len - STORE_HEADER))
      return false;
  }
  record.active = validStored(record);
  record.nextRetryAt = millis() + STORE_FORWARD_RETRY_MS;
  return record.active;
}

// Assign a slot only after the full record was written successfully.
bool persistNew(PendingMessage &msg, bool queued) {
  if (!storeAvailable) { statusLine = "store unavailable"; return false; }
  for (uint8_t i = 0; i < STORE_FORWARD_MAX_MESSAGES; ++i) {
    auto &record = storedMessages[i];
    if (record.active || record.needsReview) continue;
    record.destination = msg.destination;
    record.messageId = msg.messageId;
    record.fragmentCount = msg.fragmentCount;
    record.body = msg.body;
    record.active = true;
    record.queued = queued;
    record.nextRetryAt = millis() + STORE_FORWARD_RETRY_MS;
    if (record.body != msg.body || !writeRecord(i, record)) {
      record = StoredMessage();
      statusLine = "store write failed";
      return false;
    }
    msg.storedSlotIndex = i;
    return true;
  }
  statusLine = "store full";
  return false;
}
} // namespace

// One pending slot reserves every part. No fragment reaches either transport
// until the complete encrypted message fits and admission has succeeded.
bool queueOutgoing(String body, bool forceFragment, bool emergency, bool storeOnly) {
  if (emergency && !ENABLE_EMERGENCY_MSG) { statusLine = "SOS disabled"; return false; }
  body.trim();
  if (!body.length() || body.length() > MAX_LONG_CHAT_TEXT_LEN) {
    statusLine = "input must be 1..600 bytes";
    return false;
  }
  PendingMessage msg;
  msg.active = true;
  msg.isEmergency = emergency;
  if (!emergency && (chatTab == ChatTab::Direct || storeOnly)) {
    if (!selectedDirectNode && !storeOnly) selectDirectChat(firstDirectNode());
    if (!selectedDirectNode || (storeOnly && chatTab != ChatTab::Direct)) {
      statusLine = "select a direct node";
      return false;
    }
    msg.destination = selectedDirectNode;
  }
  if (!storeOnly && pendingQueueCount >= TX_QUEUE_DEPTH) {
    statusLine = "message queue full";
    return false;
  }
  msg.body = encryptedPayloadFor(body);
  if (!msg.body.length() || msg.body.length() > MAX_ENVELOPE) {
    statusLine = "cannot encode, shorten text";
    return false;
  }
  if (forceFragment || msg.body.length() > MAX_BODY_LEN) {
    if (emergency || !ENABLE_MESSAGE_FRAGMENTATION) {
      statusLine = emergency ? "SOS too large, shorten text" : "fragmentation disabled";
      return false;
    }
    msg.fragmentCount = (msg.body.length() + FRAG_PART_CHARS - 1) / FRAG_PART_CHARS;
  }
  const uint8_t ids = msg.fragmentCount ? msg.fragmentCount : 1;
  if (!nextMessageId || nextMessageId > UINT32_MAX - ids) nextMessageId = 1;
  msg.messageId = nextMessageId;
  nextMessageId += ids;
  if (storeOnly && !ENABLE_STORE_FORWARD) { statusLine = "storage disabled"; return false; }
  // Make direct fragmented sends restartable even during their first attempt.
  if (storeOnly || (ENABLE_STORE_FORWARD && msg.destination && msg.fragmentCount)) {
    if (!persistNew(msg, !storeOnly)) return false;
  }
  if (!storeOnly && !enqueuePendingMessage(msg)) {
    if (msg.storedSlotIndex < STORE_FORWARD_MAX_MESSAGES) {
      storedMessages[msg.storedSlotIndex].queued = false;
      statusLine = "stored for later delivery";
      return true;
    }
    statusLine = "message queue full";
    return false;
  }
  if (emergency) {
    ++packetStats.emergencyTx;
    addGroupEntry("*** EMERGENCY ***: " + body, COLOR_ALERT, msg.messageId, true, false);
  } else if (msg.destination) {
    addDirectEntry(msg.destination, nodeDisplayName(msg.destination),
                   (storeOnly ? "stored: " : "me [queued]: ") + body, YELLOW, msg.messageId, true, false);
  } else addGroupEntry("me [all]: " + body, COLOR_ORANGE, msg.messageId, true, false);
  statusLine = storeOnly ? "message stored" : "message queued";
  appPrintln(statusLine);
  return true;
}

// Build a fragment lazily from the stable envelope, preserving IDs across retries.
String currentWireBody(const PendingMessage &msg) {
  if (!msg.fragmentCount) return msg.body;
  if (msg.fragmentIndex >= msg.fragmentCount) return "";
  uint8_t header[6] = {msg.fragmentCount, msg.fragmentIndex};
  writeU32(header, 2, msg.messageId);
  const size_t start = msg.fragmentIndex * FRAG_PART_CHARS;
  const String part = msg.body.substring(start, start + FRAG_PART_CHARS);
  if (start >= msg.body.length() ||
      part.length() != min(size_t(FRAG_PART_CHARS), size_t(msg.body.length() - start))) return "";
  const String result = bytesToHex(header, sizeof(header)) + part;
  return result.length() == FRAG_HEADER_CHARS + part.length() ? result : String();
}

// Expire inactive assemblies, allowing slow links to make continued progress.
void serviceFragments() {
  for (auto &slot : fragmentAssemblies) {
    if (slot.active && millis() - slot.startedAt > FRAGMENT_TIMEOUT_MS) {
      slot = FragmentAssembly();
      ++packetStats.fragTimeout;
    }
  }
}

// Reject conflicting duplicates and acknowledge completion only after decoding.
Receipt handleFragment(const Packet &packet) {
  uint8_t total, index;
  uint32_t base;
  if (!ENABLE_MESSAGE_FRAGMENTATION || !fragmentHeader(packet.body, total, index, base) ||
      base + index != packet.messageId ||
      (index + 1 < total && packet.body.length() != MAX_BODY_LEN)) return Receipt::Rejected;
  const String part = packet.body.substring(FRAG_HEADER_CHARS);
  if (part.length() + FRAG_HEADER_CHARS != packet.body.length()) return Receipt::Rejected;
  for (unsigned i = 0; i < part.length(); ++i) if (fromHexNibble(part[i]) < 0) return Receipt::Rejected;
  for (const auto &done : completed) {
    if (done.source != packet.source || done.base != base) continue;
    return done.destination == packet.destination && done.count == total &&
           done.checksums[index] == partChecksum(part) ? Receipt::Complete : Receipt::Rejected;
  }
  serviceFragments();
  FragmentAssembly *slot = nullptr;
  for (auto &entry : fragmentAssemblies) {
    if (entry.active && entry.source == packet.source && entry.messageId == base) {
      if (entry.destination != packet.destination || entry.total != total) return Receipt::Rejected;
      slot = &entry;
      break;
    }
    if (!entry.active && !slot) slot = &entry;
  }
  if (!slot) return Receipt::Rejected;
  if (!slot->active) {
    slot->active = true;
    slot->source = packet.source;
    slot->destination = packet.destination;
    slot->messageId = base;
    slot->total = total;
  }
  const uint8_t bit = 1u << index;
  if (slot->received & bit) return slot->parts[index] == part ? Receipt::Part : Receipt::Rejected;
  slot->parts[index] = part;
  if (slot->parts[index] != part) return Receipt::Rejected;
  slot->received |= bit;
  slot->startedAt = millis();
  ++packetStats.fragRx;
  if (slot->received != static_cast<uint8_t>((1u << total) - 1u)) return Receipt::Part;

  String envelope, sender, text;
  for (uint8_t i = 0; i < total; ++i) {
    if (!envelope.concat(slot->parts[i])) { *slot = FragmentAssembly(); return Receipt::Rejected; }
  }
  if (!decryptPayload(envelope, sender, text)) {
    ++packetStats.decryptFail;
    *slot = FragmentAssembly();
    return Receipt::Rejected;
  }
  Completed &done = completed[completedNext++ % 16];
  done.source = packet.source;
  done.destination = packet.destination;
  done.base = base;
  done.count = total;
  for (uint8_t i = 0; i < total; ++i) done.checksums[i] = partChecksum(slot->parts[i]);
  *slot = FragmentAssembly();
  const String line = sender.substring(0, 12) + ": " + text;
  if (!packet.destination) addGroupEntry(line, WHITE);
  else addDirectEntry(packet.source, sender, line, MAGENTA);
#ifdef BOARD_HELTEC_V3
  appPrintln(line);
#endif
  ++packetStats.fragAssembled;
  statusLine = "message assembled";
  drawUi();
  return Receipt::Complete;
}

// Migrate independent slots, so a power loss leaves either version readable.
void loadStoredMessages() {
  if (!ENABLE_STORE_FORWARD) return;
  storeAvailable = preferences.begin("store_fwd", false);
  if (!storeAvailable) { addLine("store unavailable"); return; }
  bool migrate[STORE_FORWARD_MAX_MESSAGES] = {};
  for (uint8_t i = 0; i < STORE_FORWARD_MAX_MESSAGES; ++i) {
    auto &record = storedMessages[i];
    record = StoredMessage();
    if (!readRecord(i, record, migrate[i])) record.needsReview = true;
  }
  preferences.end();
  for (uint8_t i = 0; i < STORE_FORWARD_MAX_MESSAGES; ++i) {
    auto &record = storedMessages[i];
    if (migrate[i] && record.active && !writeRecord(i, record)) record.needsReview = true;
    if (record.needsReview) addLine("review stored slot " + String(i));
  }
}

// A HELLO cannot queue a second copy of an outstanding attempt.
void triggerStoredMessageRetry(uint32_t nodeId) {
  for (auto &record : storedMessages)
    if (record.active && !record.queued && record.destination == nodeId) record.nextRetryAt = millis();
}

// Rebuild the whole transfer, including part zero, after a reboot or timeout.
void retryStoredMessages() {
  if (!ENABLE_STORE_FORWARD || pendingQueueCount >= TX_QUEUE_DEPTH) return;
  for (uint8_t i = 0; i < STORE_FORWARD_MAX_MESSAGES; ++i) {
    auto &record = storedMessages[i];
    if (!record.active || record.queued || record.needsReview ||
        record.attempts >= STORE_FORWARD_MAX_RETRIES || timeBefore(record.nextRetryAt)) continue;
    record.nextRetryAt = millis() + STORE_FORWARD_RETRY_MS;
    RouteEntry route;
    if (!findRoute(record.destination, route)) continue;
    // Do not send old ciphertext into a different network after a key change.
    String sender, text;
    if (!decryptPayload(record.body, sender, text)) {
      statusLine = "stored message key mismatch";
      continue;
    }
    PendingMessage msg;
    msg.active = true;
    msg.destination = record.destination;
    msg.messageId = record.messageId;
    msg.body = record.body;
    msg.fragmentCount = record.fragmentCount;
    msg.storedSlotIndex = i;
    if (msg.body != record.body || !enqueuePendingMessage(msg)) continue;
    record.queued = true;
    ++packetStats.storedSent;
    return;
  }
}

// Never clear an unrelated slot. Retain exhausted records for manual review.
void finishStoredMessage(bool delivered) {
  if (!ENABLE_STORE_FORWARD || !pending.destination) return;
  const uint8_t index = pending.storedSlotIndex;
  if (index >= STORE_FORWARD_MAX_MESSAGES) {
    if (!delivered && persistNew(pending, false)) statusLine = "stored for later";
    return;
  }
  auto &record = storedMessages[index];
  if (!record.active || record.messageId != pending.messageId ||
      record.destination != pending.destination || record.body != pending.body) return;
  record.queued = false;
  if (!delivered) {
    ++record.attempts;
    record.nextRetryAt = millis() + STORE_FORWARD_RETRY_MS;
    statusLine = record.attempts >= STORE_FORWARD_MAX_RETRIES ? "stored retries exhausted" : "stored for retry";
  }
  const StoredMessage empty;
  if (!writeRecord(index, delivered ? empty : record)) {
    record.needsReview = true;
    statusLine = "store update failed";
  } else if (delivered) record = StoredMessage();
}

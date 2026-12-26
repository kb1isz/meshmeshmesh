// ============================================================================
// mesh.cpp — Mesh routing, transmit queues, ACK handling, and packet dispatch
// ============================================================================
#include "globals.h"

void noteTx(uint8_t type) {
  packetStats.tx++;
  if (type == PACKET_TYPE_DATA) packetStats.dataTx++;
  else if (type == PACKET_TYPE_ACK) packetStats.ackTx++;
  else if (type == PACKET_TYPE_HELLO) packetStats.helloTx++;
  else if (type == PACKET_TYPE_RREQ) packetStats.rreqTx++;
  else if (type == PACKET_TYPE_RREP) packetStats.rrepTx++;
}

void noteRx(uint8_t type) {
  packetStats.rx++;
  if (type == PACKET_TYPE_DATA) packetStats.dataRx++;
  else if (type == PACKET_TYPE_ACK) packetStats.ackRx++;
  else if (type == PACKET_TYPE_HELLO) packetStats.helloRx++;
  else if (type == PACKET_TYPE_RREQ) packetStats.rreqRx++;
  else if (type == PACKET_TYPE_RREP) packetStats.rrepRx++;
}

// --- Transmit queue helpers ---

bool enqueueLoRaPacket(const uint8_t *encoded, size_t len, uint8_t type) {
  if (!radioStarted || len == 0 || len > MAX_PACKET_LEN) return false;
  portENTER_CRITICAL(&loraQueueMux);
  if (loraQueueCount >= TX_QUEUE_DEPTH) { portEXIT_CRITICAL(&loraQueueMux); statusLine = "LoRa queue full"; return false; }

  if (type == PACKET_TYPE_ACK) {
    loraQueueHead = (loraQueueHead + TX_QUEUE_DEPTH - 1) % TX_QUEUE_DEPTH;
    LoRaTxJob &job = loraQueue[loraQueueHead];
    memcpy(job.encoded, encoded, len);
    job.len = len; job.type = type; job.active = true;
  } else {
    LoRaTxJob &job = loraQueue[loraQueueTail];
    memcpy(job.encoded, encoded, len);
    job.len = len; job.type = type; job.active = true;
    loraQueueTail = (loraQueueTail + 1) % TX_QUEUE_DEPTH;
  }
  loraQueueCount++;
  portEXIT_CRITICAL(&loraQueueMux);
  statusLine = "queued LoRa";
  return true;
}

bool dequeueLoRaPacket(LoRaTxJob &job) {
  portENTER_CRITICAL(&loraQueueMux);
  if (loraQueueCount == 0) { portEXIT_CRITICAL(&loraQueueMux); return false; }
  job = loraQueue[loraQueueHead];
  loraQueue[loraQueueHead].active = false;
  loraQueueHead = (loraQueueHead + 1) % TX_QUEUE_DEPTH;
  loraQueueCount--;
  portEXIT_CRITICAL(&loraQueueMux);
  return true;
}

void scheduleLoRaBackoff(uint32_t minMs, uint32_t maxMs) {
  if (maxMs < minMs) maxMs = minMs;
  loraClearChannelAt = millis() + random(minMs, maxMs + 1);
  loraBackoffActive = true;
}

// FHSS TX gating: one packet per slot, and if we received in the previous
// slot we stay silent to give other devices (especially booters) a clean window.
#if ENABLE_FREQ_HOPPING
static bool hopTxAllowed() {
  if (!hopCount) return false;
  // Rule 1: no TX if we already transmitted this slot
  if (hopSlot == hopLastTxSlot) return false;
  // Rule 2: no TX if we received a valid packet in the previous slot
  if (hopLastRxSlot != 0xFF) {
    const uint8_t nextSlot = static_cast<uint8_t>((hopLastRxSlot + 1) % hopCount);
    if (hopSlot == nextSlot) return false;
  }
  return true;
}
#endif

bool loraClearToSend() {
  if (!radioStarted || radioTransmitting) return false;
  const bool hadPendingRx = radioPacketReceived;
  radioPacketReceived = false;
  const int state = radio.scanChannel();
  if (radioPacketReceived) { /* ISR fired during scan */ }
  else { radioPacketReceived = hadPendingRx; }
  if (state == RADIOLIB_CHANNEL_FREE) { loraBackoffActive = false; return true; }
  radio.startReceive();
  if (state == RADIOLIB_PREAMBLE_DETECTED || state == RADIOLIB_LORA_DETECTED) {
    scheduleLoRaBackoff(LORA_CCA_BUSY_MIN_MS, LORA_CCA_BUSY_MAX_MS);
    statusLine = "channel busy; backoff"; drawBottom();
    return false;
  }
  statusLine = "CAD err " + String(state) + "; sending"; drawBottom();
  loraBackoffActive = false;
  return true;
}

bool startLoRaJob(const LoRaTxJob &job) {
  if (!radioStarted || radioTransmitting || !job.active || job.len == 0 || job.len > MAX_PACKET_LEN) return false;
  radioPacketReceived = false;
  const int state = radio.startTransmit(job.encoded, job.len);
  if (state != RADIOLIB_ERR_NONE) { radio.startReceive(); statusLine = "LoRa tx failed: " + String(state); return false; }
  loraTx = job;
  loraTx.startedAt = millis();
  loraTx.active = true;
  radioTransmitting = true;
  return true;
}

void serviceLoRaTransmit() {
  if (!radioStarted) return;
  if (!radioTransmitting) {
    if (radioPacketReceived || !radioOnNetwork()) return;
    if (loraQueueCount == 0) { loraBackoffActive = false; return; }
    if (!loraBackoffActive) {
      portENTER_CRITICAL(&loraQueueMux);
      const bool isAck = (loraQueueCount > 0 && loraQueue[loraQueueHead].active
                          && loraQueue[loraQueueHead].type == PACKET_TYPE_ACK);
      portEXIT_CRITICAL(&loraQueueMux);
      if (isAck) { scheduleLoRaBackoff(5, 15); }
      else { scheduleLoRaBackoff(LORA_CCA_INITIAL_MIN_MS, LORA_CCA_INITIAL_MAX_MS); }
      return;
    }
    if (timeBefore(loraClearChannelAt)) return;

#if ENABLE_FREQ_HOPPING
    // One TX per slot, and no TX in the slot after an RX.
    if (!hopTxAllowed()) return;
#endif
    if (!loraClearToSend()) return;
    LoRaTxJob next;
    if (dequeueLoRaPacket(next)) startLoRaJob(next);
    return;
  }
  if (!loraTx.active) { radioTransmitting = false; return; }
  const bool timedOut = millis() - loraTx.startedAt > max(LORA_TX_TIMEOUT_MS, hopIntervalMs / 2 + 500u);
  if (!radioPacketReceived && !timedOut) return;
  radioPacketReceived = false;
  const int state = radio.finishTransmit();
  radioTransmitting = false;
  if (state == RADIOLIB_ERR_NONE && !timedOut) { noteTx(loraTx.type); statusLine = "LoRa sent";
#if ENABLE_FREQ_HOPPING
    if (loraTx.trackSlot) hopLastTxSlot = hopSlot;
#endif
  }
  else statusLine = timedOut ? "LoRa tx timeout" : "LoRa tx failed: " + String(state);
  loraTx.active = false;
  radio.startReceive();
}

void serviceRadio() {
  if (!radioStarted || radioTransmitting || !radioPacketReceived) return;
  radioPacketReceived = false;
  uint8_t buffer[MAX_PACKET_LEN];
  const int state = radio.readData(buffer, sizeof(buffer));
  if (state == RADIOLIB_ERR_NONE) {
    const size_t packetLen = radio.getPacketLength();
    // Skip false ISR triggers (noise at ~-111 RSSI) that cause readData()
    // to return ERR_NONE but getPacketLength() returns 0.
    if (packetLen == 0 || packetLen > sizeof(buffer)) {
      radio.startReceive();
      return;
    }
    Packet packet;
    const bool decoded = decodePacket(buffer, packetLen, packet);
    if (decoded) {
      noteRx(packet.type);
      packet.rssi = static_cast<int16_t>(radio.getRSSI());
      handleIncoming(packet, (radio.getTimeOnAir(packetLen) + 999) / 1000);
#if ENABLE_FREQ_HOPPING
      // Track the slot where we received a valid packet.
      // If we RX in slot N, we skip TX in slot N+1 to give other
      // devices a clean window (especially booters on the rendezvous channel).
      hopLastRxSlot = hopSlot;
#endif
    }
  }
  radio.startReceive();
}

bool transmitPacketFrom(uint8_t type, uint32_t source, uint32_t destination, uint32_t messageId, uint8_t ttl, uint32_t nextHop, const String &body) {
  uint8_t encoded[MAX_PACKET_LEN];
  const size_t len = encodePacket(type, source, destination, messageId, ttl, nextHop, body, encoded);
  if (!len) { statusLine = "packet too large"; return false; }
  bool sentBle = false;
  if (nextHop != BROADCAST_NODE) {
    BleNode bleNode;
    const bool bleReachable = findBleNode(nextHop, bleNode);
    if (bleReachable) sentBle = enqueueBlePacket(nextHop, encoded, len, type, true);
    if (sentBle) return true;
    if (bleReachable) statusLine = "BLE busy; queued LoRa";
  }
  if (nextHop == BROADCAST_NODE) {
    sentBle = hasBleTargets() && enqueueBlePacket(BROADCAST_NODE, encoded, len, type);
    if (sentBle && type == PACKET_TYPE_DATA) statusLine = "queued BLE + LoRa";
  }
  // A packet received just before a slot transition still needs an ACK.
  // serviceLoRaTransmit waits for the retune before starting a queued job.
  if (!radioStarted || (ENABLE_FREQ_HOPPING && !hoppingSynced)) return sentBle;
  return enqueueLoRaPacket(encoded, len, type) || sentBle;
}

bool transmitPacket(uint8_t type, uint32_t destination, uint32_t messageId, uint8_t ttl, uint32_t nextHop, const String &body) {
  return transmitPacketFrom(type, localNodeId, destination, messageId, ttl, nextHop, body);
}

// Route replies through the same priority queues as all other traffic.
void sendAck(const Packet &packet, bool complete) {
  RouteEntry route;
  const uint32_t nextHop = findRoute(packet.source, route) ? route.nextHop : packet.previousHop;
  if (!transmitPacket(PACKET_TYPE_ACK, packet.source, packet.messageId, MESH_DEFAULT_TTL,
                      nextHop, complete ? "F1" : "")) statusLine = "ACK queue full";
}

// Versioned sync suffix. Use the epoch slot, even during a channel-zero visit.
static String helloBody(bool authoritative) {
  const bool synced = ENABLE_FREQ_HOPPING && authoritative && hoppingSynced;
  const uint32_t nt = synced ? hopNetworkTime() : 0;
  String name = deviceName.substring(0, 10);
  name.replace("/", "_");
  return name + (synced ? "//5S//" : "//5D//") + String(hopNetworkSlot(nt)) +
         "//" + String(nt) + "//" + String(radioSettingsFingerprint());
}

// Construct timing data only when a transport is ready to start the send.
size_t encodeHello(bool authoritative, uint8_t *out) {
  return encodePacket(PACKET_TYPE_HELLO, localNodeId, BROADCAST_NODE, esp_random(), 1,
                      BROADCAST_NODE, helloBody(authoritative), out);
}

// A queued BLE HELLO is regenerated when dispatched to the client worker.
void queueBleHelloTo(uint32_t target, bool authoritative) {
  if (!ENABLE_BLE_MESH || target == localNodeId || !hasBleTargets()) return;
  uint8_t bytes[MAX_PACKET_LEN];
  const size_t len = encodeHello(authoritative, bytes);
  if (len) enqueueBlePacket(target, bytes, len, PACKET_TYPE_HELLO);
}

void queueBleHelloBroadcast(bool authoritative) {
  queueBleHelloTo(BROADCAST_NODE, authoritative);
}

// Start an asynchronous HELLO. serviceLoRaTransmit owns the IRQ and timeout.
bool sendHelloImmediate(bool trackSlot, bool authoritative) {
  if (!radioStarted || radioTransmitting || radioPacketReceived) return false;
  LoRaTxJob job;
  job.active = true;
  job.type = PACKET_TYPE_HELLO;
  job.trackSlot = trackSlot;
  job.len = encodeHello(authoritative, job.encoded);
  if (!job.len || !startLoRaJob(job)) return false;
  lastHelloAt = millis();
  return true;
}

static bool replyPending = false;
static uint32_t replyDue, lastReplyAt;

// Invalidate old reply timers when the network changes.
void resetHelloSchedule() {
  replyPending = false;
  lastReplyAt = millis() - hopIntervalMs;
  lastHelloAt = millis() - HELLO_INTERVAL_MS;
}

// A discovery probe can schedule one staggered reply per interval.
static void scheduleHelloReply(uint32_t peer) {
  const uint32_t now = millis();
  if (!hoppingSynced || replyPending || now - lastReplyAt < hopIntervalMs) return;
  const uint32_t spread = 50 + (localNodeId % 17) * 65 + random(0, 31);
  replyDue = now + min(hopIntervalMs / 2, spread);
  replyPending = true;
  BleNode node;
  if (findBleNode(peer, node)) queueBleHelloTo(peer, true);
}

// Keep the loop responsive during backoff, discovery and transmit.
void serviceBeacon() {
  if (!radioOnNetwork()) return;
  if (replyPending && !timeBefore(replyDue)) {
    if (sendHelloImmediate(true, true)) {
      lastReplyAt = millis();
      replyPending = false;
    }
    return;
  }
  if (millis() - lastHelloAt >= HELLO_INTERVAL_MS && sendHelloImmediate(true, hoppingSynced))
    queueBleHelloBroadcast(hoppingSynced);
}

void sendRouteRequest(uint32_t target) {
  if (target == BROADCAST_NODE) return;
  if (!transmitPacket(PACKET_TYPE_RREQ, target, esp_random(), MESH_DEFAULT_TTL + 1, BROADCAST_NODE, "")) {
    statusLine = "route request deferred";
    return;
  }
  lastRouteDiscoveryAt = millis();
  if (routeDiscoveryStartedAt == 0) routeDiscoveryStartedAt = lastRouteDiscoveryAt;
  statusLine = "discover " + nodeIdHex(target).substring(4);
  aodvLine = "RREQ " + nodeIdHex(target).substring(4);
  drawBottom();
}

void sendRouteReply(uint32_t target, uint32_t requestId) {
  RouteEntry route;
  if (findRoute(target, route)) {
    if (!transmitPacket(PACKET_TYPE_RREP, target, requestId, MESH_DEFAULT_TTL + 1, route.nextHop, "")) return;
    aodvLine = "RREP to " + nodeIdHex(target).substring(4);
  }
}

void queueRelay(const Packet &packet) {
  if (packet.ttl <= 1 || packet.destination != BROADCAST_NODE) return;
  relay.active = true;
  relay.type = packet.type;
  relay.source = packet.source;
  relay.destination = packet.destination;
  relay.messageId = packet.messageId;
  relay.ttl = packet.ttl - 1;
  relay.body = packet.body;
  relay.isEmergency = packet.type == PACKET_TYPE_EMERGENCY;
  relay.dueAt = millis() + (relay.isEmergency ? 50 : random(250, 900));
}

void serviceRelay() {
  if (!relay.active || timeBefore(relay.dueAt)) return;
  if (!relay.isEmergency && getNodeRole() == NodeRole::Leaf) { relay.active = false; return; }
  if (transmitPacketFrom(relay.type, relay.source, relay.destination, relay.messageId, relay.ttl, BROADCAST_NODE, relay.body)) {
    packetStats.forwarded++;
    statusLine = relay.isEmergency ? "emergency relay" : "relayed ttl " + String(relay.ttl);
    aodvLine = "flood relay " + nodeIdHex(relay.source).substring(4);
    drawBottom();
  }
  relay.active = false;
}

void forwardRouteReply(const Packet &packet) {
  RouteEntry route;
  if (packet.ttl <= 1 || !findRoute(packet.destination, route)) return;
  if (transmitPacketFrom(PACKET_TYPE_RREP, packet.source, packet.destination, packet.messageId, packet.ttl - 1, route.nextHop, packet.body)) {
    packetStats.forwarded++;
    aodvLine = "fwd RREP " + nodeIdHex(packet.source).substring(4);
  }
}

void forwardUnicast(const Packet &packet) {
  RouteEntry route;
  if (packet.ttl <= 1 || !findRoute(packet.destination, route)) return;
  if (transmitPacketFrom(packet.type, packet.source, packet.destination, packet.messageId, packet.ttl - 1, route.nextHop, packet.body)) {
    packetStats.forwarded++;
    aodvLine = "fwd unicast " + nodeIdHex(packet.destination).substring(4);
  }
}

// Suppress replies only during the current backoff window. A later duplicate
// is a new request for an ACK. Part acknowledgments never suppress completion.
static void noteGroupAckHeard(const Packet &ack) {
  const bool complete = ack.body == "F1";
  for (auto &job : groupAckJobs)
    if (job.active && job.dataSource == ack.destination && job.messageId == ack.messageId &&
        (complete || !job.complete)) job.active = false;
  auto &heard = heardAcks[heardAckNext++ % 32];
  heard.active = true;
  heard.complete = complete;
  heard.dataSource = ack.destination;
  heard.messageId = ack.messageId;
  heard.lastSeenAt = millis();
}

void scheduleGroupAck(const Packet &packet, bool complete) {
  const uint32_t now = millis();
  for (const auto &heard : heardAcks)
    if (heard.active && heard.dataSource == packet.source && heard.messageId == packet.messageId &&
        (heard.complete || !complete) && now - heard.lastSeenAt < GROUP_ACK_DELAY_MAX_MS) return;
  GroupAckJob *slot = nullptr;
  for (auto &job : groupAckJobs) {
    if (job.active && job.dataSource == packet.source && job.messageId == packet.messageId) {
      job.complete |= complete;
      return;
    }
    if (!job.active && !slot) slot = &job;
  }
  if (!slot) { statusLine = "group ACK queue full"; return; }
  slot->active = true;
  slot->complete = complete;
  slot->dataSource = packet.source;
  slot->messageId = packet.messageId;
  slot->dueAt = now + random(GROUP_ACK_DELAY_MIN_MS, GROUP_ACK_DELAY_MAX_MS + 1);
}

void serviceGroupAcks() {
  for (auto &job : groupAckJobs) {
    if (!job.active || timeBefore(job.dueAt)) continue;
    job.active = false;
    if (!transmitPacket(PACKET_TYPE_ACK, job.dataSource, job.messageId, MESH_DEFAULT_TTL,
                        BROADCAST_NODE, job.complete ? "F1" : "")) statusLine = "ACK queue full";
  }
}

// A pending entry holds the full envelope, including all unsent fragments.
bool enqueuePendingMessage(const PendingMessage &msg) {
  if (pendingQueueCount >= TX_QUEUE_DEPTH) return false;
  const uint8_t slot = msg.isEmergency ?
      (pendingQueueHead + TX_QUEUE_DEPTH - 1) % TX_QUEUE_DEPTH : pendingQueueTail;
  pendingQueue[slot] = msg;
  if (pendingQueue[slot].body != msg.body) return false;
  if (msg.isEmergency) pendingQueueHead = slot;
  else pendingQueueTail = (pendingQueueTail + 1) % TX_QUEUE_DEPTH;
  ++pendingQueueCount;
  return true;
}

bool dequeuePendingMessage(PendingMessage &msg) {
  if (pendingQueueCount == 0) return false;
  msg = std::move(pendingQueue[pendingQueueHead]);
  pendingQueue[pendingQueueHead] = PendingMessage();
  pendingQueueHead = (pendingQueueHead + 1) % TX_QUEUE_DEPTH;
  pendingQueueCount--;
  return true;
}

// A packet may wait longer than the nominal ACK timeout for a free slot,
// a BLE worker or a fallback. Do not create a backlog of its own retries.
static bool awaitingTransport(uint32_t id, uint8_t type) {
  auto matches = [id, type](const LoRaTxJob &job) {
    return job.active && job.type == type && readU32(job.encoded, 4) == localNodeId &&
           readU32(job.encoded, 12) == id;
  };
  if (matches(loraTx)) return true;
  for (const auto &job : loraQueue) if (matches(job)) return true;
  return awaitingBleTransport(id, type);
}

// Count retries per wire packet. Never burn through the retry budget while
// the radio is parked on the discovery channel or a route is being sought.
void servicePending() {
  if (!pending.active) {
    if (!dequeuePendingMessage(pending)) return;
    routeDiscoveryStartedAt = 0;
  }
  const uint32_t now = millis();
  const uint32_t timeout = pending.isEmergency ? EMERGENCY_ACK_TIMEOUT_MS : CHAT_ACK_TIMEOUT_MS;
  const uint8_t limit = pending.isEmergency ? EMERGENCY_MAX_RETRIES : CHAT_MAX_RETRIES;
  const uint8_t type = pending.isEmergency ? PACKET_TYPE_EMERGENCY :
                       pending.fragmentCount ? PACKET_TYPE_FRAGMENT : PACKET_TYPE_DATA;
  if (pending.attempts && awaitingTransport(pending.messageId + pending.fragmentIndex, type)) {
    pending.lastSentAt = now;
    return;
  }
  if (pending.attempts && now - pending.lastSentAt < timeout) return;
  if (pending.attempts >= limit ||
      (routeDiscoveryStartedAt && now - routeDiscoveryStartedAt >= ROUTE_DISCOVERY_TIMEOUT_MS)) {
    statusLine = "delivery failed";
    markMessageFailed(pending.messageId);
    finishStoredMessage(false);
    pending.active = false;
    routeDiscoveryStartedAt = 0;
    drawUi();
    return;
  }
  RouteEntry route;
  uint32_t nextHop = BROADCAST_NODE;
  if (pending.destination) {
    if (!findRoute(pending.destination, route)) {
      if (!radioOnNetwork() && !hasBleTargets()) return;
      if (now - lastRouteDiscoveryAt >= ROUTE_DISCOVERY_INTERVAL_MS) sendRouteRequest(pending.destination);
      return;
    }
    routeDiscoveryStartedAt = 0;
    nextHop = route.nextHop;
  }
  BleNode peer;
  const bool useBle = nextHop ? findBleNode(nextHop, peer) : hasBleTargets();
  if (!radioOnNetwork() && !useBle) return;
  const String body = currentWireBody(pending);
  if (!body.length() || !transmitPacket(type, pending.destination,
       pending.messageId + pending.fragmentIndex, MESH_DEFAULT_TTL, nextHop, body)) return;
  ++pending.attempts;
  pending.lastSentAt = now;
  if (pending.destination) updateMessageTransport(pending.messageId, useBle);
  drawUi();
}

void handleRouteRequest(const Packet &packet) {
  updateRoute(packet.source, packet.previousHop, static_cast<uint8_t>(MESH_DEFAULT_TTL + 2 - packet.ttl));
  const bool duplicate = isDuplicate(packet.source, packet.messageId);
  if (packet.destination == localNodeId) {
    sendRouteReply(packet.source, packet.messageId);
    aodvLine = "RREQ hit " + nodeIdHex(packet.source).substring(4);
    return;
  }
  if (!duplicate && packet.ttl > 1 &&
      transmitPacketFrom(PACKET_TYPE_RREQ, packet.source, packet.destination, packet.messageId, packet.ttl - 1, BROADCAST_NODE, packet.body)) {
    packetStats.forwarded++;
    aodvLine = "fwd RREQ " + nodeIdHex(packet.destination).substring(4);
  }
}

void handleRouteReply(const Packet &packet) {
  updateRoute(packet.source, packet.previousHop, static_cast<uint8_t>(MESH_DEFAULT_TTL + 2 - packet.ttl));
  if (packet.destination == localNodeId) {
    statusLine = "route " + nodeIdHex(packet.source).substring(4);
    aodvLine = "route ready " + nodeIdHex(packet.source).substring(4);
    // We now have a route to this node (possibly multi-hop) — mark as online
    // and trigger any stored messages destined for it
    updateContactSeen(packet.source, "", packet.rssi);
    triggerStoredMessageRetry(packet.source);
    drawBottom();
    return;
  }
  forwardRouteReply(packet);
}

// Strict decimal fields prevent malformed or overflowing values becoming zero.
static bool decimalField(const String &value, uint32_t &out) {
  if (!value.length() || value.length() > 10) return false;
  out = 0;
  for (size_t i = 0; i < value.length(); ++i) {
    const unsigned digit = value[i] - '0';
    if (digit > 9 || out > (UINT32_MAX - digit) / 10) return false;
    out = out * 10 + digit;
  }
  return true;
}

// Legacy HELLOs provide a name and route only. Both transports use this parser.
static void receiveHello(const Packet &packet, uint32_t age) {
  const String &body = packet.body;
  const int first = body.indexOf("//");
  const String name = body.substring(0, first < 0 ? 10 : min(first, 10));
  updateContactSeen(packet.source, name, packet.rssi);
  triggerStoredMessageRetry(packet.source);
  statusLine = "heard " + name;
  if (!ENABLE_FREQ_HOPPING || first <= 0 || first > 10) return;
  const int second = body.indexOf("//", first + 2);
  if (second != first + 4) return;
  const int third = body.indexOf("//", second + 2);
  if (third < 0) return;
  const int fourth = body.indexOf("//", third + 2);
  if (fourth < 0) return;
  uint32_t slot, nt, fingerprint;
  if (!decimalField(body.substring(second + 2, third), slot) || slot >= hopCount ||
      !decimalField(body.substring(third + 2, fourth), nt) ||
      !decimalField(body.substring(fourth + 2), fingerprint) ||
      fingerprint != radioSettingsFingerprint()) return;
  const String state = body.substring(first + 2, second);
  if (state == "5S") applyHopSync(slot, nt, fingerprint, age);
  if (state == "5D" && !slot && !nt) scheduleHelloReply(packet.source);
}

// All roles consume control traffic addressed to this node.
void handleIncoming(const Packet &packet, uint32_t age) {
  updateRoute(packet.previousHop, packet.previousHop, 1);
  if (packet.source != packet.previousHop) updateRoute(packet.source, packet.previousHop, 2);
  const bool leaf = getNodeRole() == NodeRole::Leaf;
  if (packet.type == PACKET_TYPE_HELLO) {
    receiveHello(packet, age);
    drawBottom();
    return;
  }
  if (packet.type == PACKET_TYPE_RREQ) {
    if (!leaf || packet.destination == localNodeId) handleRouteRequest(packet);
    return;
  }
  if (packet.type == PACKET_TYPE_RREP) {
    if (!leaf || packet.destination == localNodeId) handleRouteReply(packet);
    return;
  }

  if (packet.type == PACKET_TYPE_ACK) {
    if (packet.body.length() && packet.body != "F1") return;
    if (packet.destination != localNodeId) {
      if (packet.nextHop == BROADCAST_NODE) noteGroupAckHeard(packet);
      else if (!leaf) forwardUnicast(packet);
      return;
    }
    if (!pending.active || !pending.attempts ||
        packet.messageId != pending.messageId + pending.fragmentIndex ||
        (pending.destination && pending.destination != packet.source)) return;
    if (pending.fragmentCount && packet.body != "F1") {
      // A legacy/part-only ACK for the last part cannot confirm delivery.
      if (pending.fragmentIndex + 1 < pending.fragmentCount) {
        ++pending.fragmentIndex;
        pending.attempts = 0;
      }
      return;
    }
    if (!pending.fragmentCount && packet.body.length()) return;
    statusLine = pending.isEmergency ? "EMERGENCY delivered" : "delivered";
    markMessageAcked(pending.messageId);
    finishStoredMessage(true);
    pending.active = false;
    drawUi();
    return;
  }

  if (packet.type == PACKET_TYPE_FRAGMENT || packet.type == PACKET_TYPE_DATA ||
      packet.type == PACKET_TYPE_EMERGENCY) {
    const bool emergency = packet.type == PACKET_TYPE_EMERGENCY;
    if (packet.destination && packet.destination != localNodeId) {
      if (!leaf || emergency) forwardUnicast(packet);
      return;
    }
    bool complete = false;
    if (packet.type == PACKET_TYPE_FRAGMENT) {
      const Receipt result = handleFragment(packet);
      if (result == Receipt::Rejected) return;
      complete = result == Receipt::Complete;
    } else {
      String sender, text;
      if (!decryptPayload(packet.body, sender, text)) {
        ++packetStats.decryptFail;
        statusLine = "message decode failed";
        drawBottom();
        return;
      }
      // Only successfully decoded messages enter the duplicate history.
      if (!isDuplicate(packet.source, packet.messageId)) {
        const String line = emergency ? "*** EMERGENCY from " + sender.substring(0, 8) + " ***: " + text
                                      : sender.substring(0, 12) + ": " + text;
        if (emergency) { ++packetStats.emergencyRx; addGroupEntry(line, COLOR_ALERT); }
        else if (!packet.destination) addGroupEntry(line, WHITE);
        else addDirectEntry(packet.source, sender, line, MAGENTA);
#ifdef BOARD_HELTEC_V3
        appPrintln(line);
#endif
        statusLine = emergency ? "EMERGENCY received" : "message received";
        drawUi();
      }
    }
    if (packet.destination) sendAck(packet, complete);
    else {
      scheduleGroupAck(packet, complete);
      if (!leaf || emergency) queueRelay(packet);
    }
    return;
  }

#if ENABLE_GPS_TELEMETRY
  if (packet.type == PACKET_TYPE_POSITION) {
    handlePositionData(packet);
    return;
  }
#endif

  if (packet.type == PACKET_TYPE_CONTACT_QUERY) {
    // Reply with our device name
    transmitPacket(PACKET_TYPE_CONTACT_REPLY, packet.source, packet.messageId, 1, BROADCAST_NODE,
                   deviceName.substring(0, 16));
    return;
  }

  if (packet.type == PACKET_TYPE_CONTACT_REPLY) {
    // Learn about the responding node
    addContact(packet.source, packet.body.substring(0, min(static_cast<int>(packet.body.length()), 16)), packet.rssi);
    updateRoute(packet.previousHop, packet.previousHop, 1);
    statusLine = "contact " + packet.body.substring(0, min(static_cast<int>(packet.body.length()), 12));
    drawBottom();
    return;
  }

}

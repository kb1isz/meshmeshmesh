// BLE mesh. Only loop() owns routing, scan/advertising state, counters and
// Arduino Strings. NimBLE callbacks and the worker exchange bounded copies.
// GATT writes are unpaired. Treat incoming data as untrusted application input.
#include "globals.h"

namespace {
constexpr uint32_t CLIENT_COOLDOWN_MS = 2000;
constexpr size_t ADV_PREFIX = 8;      // four marker bytes and four seed bytes
constexpr size_t ADV_NAME = 4;
constexpr size_t NAME_OFFSET = 12;    // after id, state, slot, time and fingerprint
constexpr size_t CRC_OFFSET = NAME_OFFSET + ADV_NAME;
constexpr size_t ADV_PLAIN = CRC_OFFSET + 2;
constexpr size_t ADV_TOTAL = ADV_PREFIX + ADV_PLAIN;
static_assert(3 + 2 + ADV_TOTAL <= 31, "Legacy BLE advertisement too large");

struct Received {
  uint8_t bytes[MAX_PACKET_LEN];
  size_t len;
  char address[18];
  uint8_t addressType;
  uint32_t at;
};
enum class Result : uint8_t { Sent, ConnectFailed, WriteFailed, Expired };
QueueHandle_t received, requests, results;
BleTxJob inFlight;
uint32_t lastBleAdvRefreshAt;
bool workerReady;

// Copy the value before returning control to NimBLE. A full RX queue withholds
// the mesh ACK so the sender can retry.
class PacketCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *characteristic, NimBLEConnInfo &info) override {
    const std::string value = characteristic->getValue();
    if (value.size() < HEADER_LEN + 2 || value.size() > MAX_PACKET_LEN) return;
    Received rx = {};
    rx.len = value.size();
    memcpy(rx.bytes, value.data(), rx.len);
    const NimBLEAddress address = info.getAddress();
    strlcpy(rx.address, address.toString().c_str(), sizeof(rx.address));
    rx.addressType = address.getType();
    rx.at = millis();
    xQueueSend(received, &rx, 0);
  }
} callbacks;

// Reuse one client. A previous disconnect may still be in progress, in which
// case the job takes the fallback path instead of allocating another client.
Result writePeer(const BleTxJob &job) {
  static NimBLEClient *client = nullptr;
  if (!client) client = NimBLEDevice::createClient();
  if (!client) return Result::ConnectFailed;
  if (NimBLEDevice::getDisconnectedClient() != client) {
    if (client->isConnected()) client->disconnect();
    return Result::ConnectFailed;
  }
  client->setConnectTimeout(BLE_CONNECT_TIMEOUT_MS);
  // Drop cached remote attributes when reconnecting, including on peer changes.
  if (!client->connect(NimBLEAddress(std::string(job.address), job.addressType), true, false, true))
    return Result::ConnectFailed;
  Result result = Result::WriteFailed;
  auto *service = client->getService(NimBLEUUID(BLE_MESH_SERVICE_UUID));
  auto *characteristic = service ? service->getCharacteristic(NimBLEUUID(BLE_MESH_PACKET_UUID)) : nullptr;
  if (job.type == PACKET_TYPE_HELLO && millis() - job.queuedAt >= BLE_ADV_REFRESH_MS)
    result = Result::Expired;
  else if (characteristic && characteristic->writeValue(job.encoded, job.len, true))
    result = Result::Sent;
  client->disconnect();
  return result;
}

// The only blocking client operations live on this worker. There is exactly
// one outstanding request and a single result slot.
void bleTransmitTask(void *) {
  BleTxJob job;
  for (;;) {
    if (xQueueReceive(requests, &job, portMAX_DELAY) != pdTRUE) continue;
    const Result result = writePeer(job);
    xQueueOverwrite(results, &result);
  }
}

// Old TDE4 advertisements use their original nonce domain for discovery only.
bool cryptBeacon(const uint8_t *header, const uint8_t *input, size_t len, uint8_t *out) {
  uint8_t nonce[AES_BLOCK_LEN] = {'T','D','A',header[3]};
  memcpy(nonce + 4, header + 4, 4);
  uint8_t key[AES_KEY_LEN];
  deriveEncryptionKey(key);
  const bool ok = aesCtrCrypt(key, nonce, input, len, out);
  memset(key, 0, sizeof(key));
  return ok;
}
} // namespace

// Look up a BLE node by its mesh node ID.
// Only returns nodes that are still within the BLE_NODE_TTL_MS window
// and have a valid BLE address string.
bool findBleNode(uint32_t nodeId, BleNode &out) {
#if !ENABLE_BLE_MESH
  (void)nodeId; (void)out;
  return false;
#endif
  const uint32_t now = millis();
  for (const auto &node : bleNodes) {
    if (node.active && node.nodeId == nodeId && now - node.lastSeenAt <= BLE_NODE_TTL_MS && node.address.length() > 0) {
      out = node;
      return true;
    }
  }
  return false;
}

// Update or create a BLE node entry from a scan result. Also creates a 1-hop
// route entry to this node so the transmitter can try BLE before LoRa.
void updateBleNode(uint32_t nodeId, const String &name, int rssi, const String &address, uint8_t addressType) {
#if !ENABLE_BLE_MESH
  (void)nodeId; (void)name; (void)rssi; (void)address; (void)addressType;
  return;
#endif
  if (nodeId == 0 || nodeId == localNodeId) return;

  BleNode *slot = nullptr;
  bool isNewNode = true;
  for (auto &node : bleNodes) {
    if (node.active && node.nodeId == nodeId) { slot = &node; isNewNode = false; break; }
    if (!node.active && slot == nullptr) slot = &node;
  }
  if (slot == nullptr) slot = &bleNodes[0];
  if (slot->active && slot->nodeId != nodeId) isNewNode = true;

  slot->active = true;
  slot->nodeId = nodeId;
  slot->name = name.substring(0, 16);
  slot->address = address;
  slot->addressType = addressType;
  slot->rssi = rssi;
  slot->lastSeenAt = millis();
  updateRoute(nodeId, nodeId, 1);
  bleLine = "BLE " + nodeIdHex(nodeId).substring(4) + " " + String(rssi) + "dBm";
  if (isNewNode) {
    if (!hoppingSynced) {
      queueBleHelloTo(nodeId, false);
    }
  }
}

// Decode both historical lengths without interpreting a legacy name as a
// fingerprint. Only the current marker is eligible for synchronization.
static bool receiveBeacon(const std::string &data, uint32_t &id, String &name, uint32_t age) {
  const auto *header = reinterpret_cast<const uint8_t *>(data.data());
  if (data.size() != ADV_TOTAL && data.size() != ADV_TOTAL + 2) return false;
  const bool legacy = memcmp(header, "TDE4", 4) == 0;
  if (!legacy && (data.size() != ADV_TOTAL || memcmp(header, "TDE5", 4))) return false;
  const size_t len = data.size() - ADV_PREFIX;
  uint8_t plain[ADV_PLAIN + 2];
  if (!cryptBeacon(header, header + ADV_PREFIX, len, plain)) return false;
  if (crc16Ccitt(plain, len - 2) != (plain[len - 2] | (plain[len - 1] << 8))) return false;
  id = readU32(plain, 0);
  if (!id || id == localNodeId) return false;
  const size_t start = legacy ? len - 8 : NAME_OFFSET;
  for (size_t i = start; i < len - 2 && plain[i]; ++i) name += char(plain[i]);
  if (!legacy && plain[4] == 'S' && age <= BLE_SCAN_DURATION_MS + 100)
    applyHopSync(plain[5], readU32(plain, 6), plain[10] | (plain[11] << 8), 0);
  return true;
}

// Refresh only while the main loop owns the BLE controller.
void configureBleAdvertisement() {
  if (!ENABLE_BLE_MESH || !bleScan || bleTxBusy || bleScanInProgress) return;
  lastBleAdvRefreshAt = millis();
  uint8_t plain[ADV_PLAIN] = {};
  const uint32_t nt = hoppingSynced ? hopNetworkTime() : 0;
  writeU32(plain, 0, localNodeId);
  plain[4] = hoppingSynced ? 'S' : 'D';
  plain[5] = hopNetworkSlot(nt);
  writeU32(plain, 6, nt);
  const uint16_t fingerprint = radioSettingsFingerprint();
  plain[10] = fingerprint & 255;
  plain[11] = fingerprint >> 8;
  memcpy(plain + NAME_OFFSET, deviceName.c_str(), min(ADV_NAME, size_t(deviceName.length())));
  const uint16_t crc = crc16Ccitt(plain, CRC_OFFSET);
  plain[CRC_OFFSET] = crc & 255;
  plain[CRC_OFFSET + 1] = crc >> 8;
  uint8_t data[ADV_TOTAL] = {'T','D','E','5'};
  writeU32(data, 4, esp_random());
  NimBLEAdvertisementData adv;
  auto *server = NimBLEDevice::getAdvertising();
  bleReady = server && server->stop() && cryptBeacon(data, plain, sizeof(plain), data + ADV_PREFIX) &&
             adv.setFlags(0x06) && adv.setManufacturerData(data, sizeof(data)) &&
             server->setAdvertisementData(adv) && server->start();
  bleLine = bleReady ? "BLE advertising" : "BLE advertising failed";
}

// Create queues before publishing the GATT service. Worker failure leaves
// LoRa available and prevents accepting outbound jobs that cannot be drained.
void setupBleLocation() {
  if (!ENABLE_BLE_MESH) { bleLine = "BLE disabled"; return; }
  received = xQueueCreate(4, sizeof(Received));
  requests = xQueueCreate(1, sizeof(BleTxJob));
  results = xQueueCreate(1, sizeof(Result));
  bleLine = "BLE init failed";
  if (!received || !requests || !results || !NimBLEDevice::init(deviceName.c_str())) return;
  if (!NimBLEDevice::setMTU(185)) return;
  bleServer = NimBLEDevice::createServer();
  if (!bleServer) return;
  bleServer->advertiseOnDisconnect(false);
  auto *service = bleServer->createService(NimBLEUUID(BLE_MESH_SERVICE_UUID));
  if (!service) return;
  blePacketCharacteristic = service->createCharacteristic(NimBLEUUID(BLE_MESH_PACKET_UUID),
      NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  if (!blePacketCharacteristic) return;
  blePacketCharacteristic->setCallbacks(&callbacks);
  if (!bleServer->start()) return;
  bleScan = NimBLEDevice::getScan();
  if (!bleScan) return;
  bleScan->setActiveScan(false);
  bleScan->setInterval(100);
  bleScan->setWindow(50);
  lastBleScanAt = millis() - BLE_SCAN_INTERVAL_MS + random(0, 3000);
  workerReady = xTaskCreatePinnedToCore(bleTransmitTask, "ble_tx", 6144, nullptr, 1, nullptr, 0) == pdPASS;
  configureBleAdvertisement();
  if (!workerReady) bleLine = "BLE worker failed";
}

// Always finish processing a scan even if an ACK arrived while scanning.
void serviceBleLocation() {
  if (!bleScan || bleTxBusy) return;
  const uint32_t now = millis();
  if (!bleScanInProgress) {
    if (now - lastBleAdvRefreshAt >= BLE_ADV_REFRESH_MS) configureBleAdvertisement();
    if (now - lastBleScanAt < BLE_SCAN_INTERVAL_MS || now - lastBleTxAt < BLE_TX_SETTLE_MS) return;
    lastBleScanAt = bleScanStartedAt = now;
    ++packetStats.bleScans;
    auto *advertising = NimBLEDevice::getAdvertising();
    if (!advertising || !advertising->stop()) { bleLine = "BLE stop failed"; return; }
    bleScanInProgress = bleScan->start(BLE_SCAN_DURATION_MS, false, true);
    if (!bleScanInProgress) configureBleAdvertisement();
    return;
  }
  if (bleScan->isScanning()) return;
  bleScanInProgress = false;
  const auto scan = bleScan->getResults();
  for (int i = 0; i < scan.getCount(); ++i) {
    const auto *device = scan.getDevice(i);
    if (!device) continue;
    uint32_t id = 0;
    String name;
    for (int j = 0; j < device->getManufacturerDataCount(); ++j) {
      if (!receiveBeacon(device->getManufacturerData(j), id, name, now - bleScanStartedAt)) continue;
      updateBleNode(id, name.length() ? name : nodeIdHex(id), device->getRSSI(),
                    String(device->getAddress().toString().c_str()), device->getAddressType());
      ++packetStats.bleSeen;
      break;
    }
  }
  bleScan->clearResults();
  configureBleAdvertisement();
}

// Expand a broadcast once. Only a unicast selected instead of LoRa may fall
// back. Broadcast route requests and group ACKs already have a LoRa copy.
bool enqueueBlePacket(uint32_t target, const uint8_t *encoded, size_t len, uint8_t type, bool fallback) {
  if (!bleReady || !workerReady || !len || len > MAX_PACKET_LEN) return false;
  if (target == BROADCAST_NODE) {
    bool queued = false;
    for (const auto &node : bleNodes)
      if (node.active && node.nodeId && millis() - node.lastSeenAt <= BLE_NODE_TTL_MS)
        queued |= enqueueBlePacket(node.nodeId, encoded, len, type, false);
    return queued;
  }
  BleNode peer;
  if (!findBleNode(target, peer)) return false;
  if (bleQueueCount == TX_QUEUE_DEPTH) { bleLine = "BLE queue full"; return false; }
  uint8_t index = bleQueueTail;
  if (type == PACKET_TYPE_ACK) {
    bleQueueHead = (bleQueueHead + TX_QUEUE_DEPTH - 1) % TX_QUEUE_DEPTH;
    index = bleQueueHead;
  } else bleQueueTail = (bleQueueTail + 1) % TX_QUEUE_DEPTH;
  BleTxJob &job = bleQueue[index];
  strlcpy(job.address, peer.address.c_str(), sizeof(job.address));
  job.addressType = peer.addressType;
  job.type = type;
  job.target = target;
  job.len = len;
  job.fallback = fallback;
  job.queuedAt = millis();
  memcpy(job.encoded, encoded, len);
  ++bleQueueCount;
  return true;
}

bool hasBleTargets() { return activeBleNodeCount() != 0; }

// The main loop owns both the queue and the snapshot sent to the worker.
bool awaitingBleTransport(uint32_t id, uint8_t type) {
  auto matches = [id, type](const BleTxJob &job) {
    return job.type == type && readU32(job.encoded, 4) == localNodeId && readU32(job.encoded, 12) == id;
  };
  if (bleTxBusy && matches(inFlight)) return true;
  for (uint8_t i = 0; i < bleQueueCount; ++i)
    if (matches(bleQueue[(bleQueueHead + i) % TX_QUEUE_DEPTH])) return true;
  return false;
}

// Apply worker results on the main loop, including any LoRa fallback.
static void finishBleJob(Result result) {
  bleTxBusy = false;
  lastBleTxAt = millis();
  configureBleAdvertisement();
  if (result == Result::Sent) {
    ++packetStats.bleTx;
    noteTx(inFlight.type);
    return;
  }
  if (result == Result::ConnectFailed) ++packetStats.bleConnectFail;
  else ++packetStats.bleWriteFail;
  bleLine = "BLE send failed";
  if (inFlight.fallback)
    bleLine = enqueueLoRaPacket(inFlight.encoded, inFlight.len, inFlight.type)
        ? "LoRa fallback" : "LoRa fallback failed";
}

void serviceBleTransmit() {
  if (!workerReady) return;
  if (bleTxBusy) {
    Result result;
    if (xQueueReceive(results, &result, 0) == pdTRUE) finishBleJob(result);
    return;
  }
  if (!bleQueueCount || bleScanInProgress || millis() - lastBleTxAt < CLIENT_COOLDOWN_MS) return;
  inFlight = bleQueue[bleQueueHead];
  bleQueueHead = (bleQueueHead + 1) % TX_QUEUE_DEPTH;
  --bleQueueCount;
  if (inFlight.type == PACKET_TYPE_HELLO) {
    inFlight.len = encodeHello(hoppingSynced, inFlight.encoded);
    inFlight.queuedAt = millis();
    if (!inFlight.len) return;
  }
  bleTxBusy = true;
  auto *advertising = NimBLEDevice::getAdvertising();
  if (!advertising || !advertising->stop() || xQueueSend(requests, &inFlight, 0) != pdTRUE)
    finishBleJob(Result::ConnectFailed);
}

// The BLE address belongs to the previous hop, including for relayed packets.
void serviceBlePacket() {
  Received rx;
  if (!received || xQueueReceive(received, &rx, 0) != pdTRUE) return;
  Packet packet;
  if (!decodePacket(rx.bytes, rx.len, packet)) { bleLine = "BLE decode failed"; return; }
  updateBleNode(packet.previousHop, nodeDisplayName(packet.previousHop), 0, String(rx.address), rx.addressType);
  ++packetStats.bleRx;
  noteRx(packet.type);
  packet.rssi = 0;
  handleIncoming(packet, millis() - rx.at);
}

// Count active (non-expired) BLE-discovered nodes.
uint8_t activeBleNodeCount() {
#if !ENABLE_BLE_MESH
  return 0;
#else
  uint8_t count = 0;
  const uint32_t now = millis();
  for (const auto &node : bleNodes)
    if (node.active && now - node.lastSeenAt <= BLE_NODE_TTL_MS) count++;
  return count;
#endif
}

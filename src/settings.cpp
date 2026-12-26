// ============================================================================
// settings.cpp — Radio parameter management, settings UI, and touch handling
// ============================================================================
#include "globals.h"

const float BANDWIDTH_OPTIONS[] = {7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125.0, 250.0, 500.0};
const uint8_t BANDWIDTH_OPTION_COUNT = sizeof(BANDWIDTH_OPTIONS) / sizeof(BANDWIDTH_OPTIONS[0]);

float normalizedBandwidth(float requested) {
  float best = BANDWIDTH_OPTIONS[0];
  float bestDelta = fabs(requested - best);
  for (uint8_t i = 0; i < BANDWIDTH_OPTION_COUNT; ++i) {
    const float delta = fabs(requested - BANDWIDTH_OPTIONS[i]);
    if (delta < bestDelta) { best = BANDWIDTH_OPTIONS[i]; bestDelta = delta; }
  }
  return best;
}

uint8_t bandwidthIndex(float bandwidth) {
  uint8_t best = 0;
  float bestDelta = fabs(bandwidth - BANDWIDTH_OPTIONS[0]);
  for (uint8_t i = 1; i < BANDWIDTH_OPTION_COUNT; ++i) {
    const float delta = fabs(bandwidth - BANDWIDTH_OPTIONS[i]);
    if (delta < bestDelta) { best = i; bestDelta = delta; }
  }
  return best;
}

bool validRadioSettings(const RadioSettings &settings) {
  return settings.frequency >= 150.0 && settings.frequency <= 960.0 &&
         settings.bandwidth == normalizedBandwidth(settings.bandwidth) &&
         settings.spreadingFactor >= 5 && settings.spreadingFactor <= 12 &&
         settings.codingRate >= 5 && settings.codingRate <= 8 &&
         settings.txPower >= -9 && settings.txPower <= 22;
}

void loadRadioSettings() {
  if (preferences.begin("lora", false)) {
    radioSettings.frequency = preferences.isKey("freq") ? preferences.getFloat("freq", RADIO_FREQ_MHZ) : RADIO_FREQ_MHZ;
    radioSettings.bandwidth = preferences.isKey("bw") ? preferences.getFloat("bw", 125.0) : 125.0;
    radioSettings.spreadingFactor = preferences.isKey("sf") ? preferences.getUChar("sf", 10) : 10;
    radioSettings.codingRate = preferences.isKey("cr") ? preferences.getUChar("cr", 6) : 6;
    radioSettings.txPower = preferences.isKey("pwr") ? preferences.getChar("pwr", 22) : 22;
#if ENABLE_NODE_ROLES
    nodeRole = preferences.getUChar("role", static_cast<uint8_t>(NodeRole::Relay)) == static_cast<uint8_t>(NodeRole::Leaf)
                 ? NodeRole::Leaf : NodeRole::Relay;
#endif
    preferences.end();
  } else { radioSettings = RadioSettings{}; }
  if (!validRadioSettings(radioSettings)) radioSettings = RadioSettings{};

  if (preferences.begin("identity", false)) {
    deviceName = preferences.isKey("name") ? preferences.getString("name", defaultDeviceName()) : defaultDeviceName();
    encryptionKey = preferences.isKey("key") ? preferences.getString("key", "change-me") : "change-me";
    preferences.end();
  } else {
    deviceName = defaultDeviceName();
    encryptionKey = "change-me";
  }
  deviceName.trim(); encryptionKey.trim();
  if (deviceName.length() == 0) deviceName = defaultDeviceName();
  if (encryptionKey.length() == 0) encryptionKey = "change-me";
}

void saveRadioSettings() {
  preferences.begin("lora", false);
  preferences.putFloat("freq", radioSettings.frequency);
  preferences.putFloat("bw", radioSettings.bandwidth);
  preferences.putUChar("sf", radioSettings.spreadingFactor);
  preferences.putUChar("cr", radioSettings.codingRate);
  preferences.putChar("pwr", radioSettings.txPower);
#if ENABLE_NODE_ROLES
  preferences.putUChar("role", static_cast<uint8_t>(nodeRole));
#endif
  preferences.end();
  preferences.begin("identity", false);
  preferences.putString("name", deviceName);
  preferences.putString("key", encryptionKey);
  preferences.end();
}

// A failed setup must never leave old timing active on a new radio.
static void resetHopping();

bool applyRadioSettings(bool /*boot*/) {
  if (radioTransmitting) return false;
  hoppingSynced = false;
  hopSlot = 0xFF;
  radioPacketReceived = false;
  const int state = radio.begin(radioSettings.frequency, radioSettings.bandwidth,
                                radioSettings.spreadingFactor, radioSettings.codingRate,
                                LORA_SYNC_WORD, radioSettings.txPower);
  if (state != RADIOLIB_ERR_NONE) {
    radioStarted = false; radioTransmitting = false; loraTx.active = false;
    loraQueueHead = loraQueueTail = loraQueueCount = 0;
    statusLine = "radio init failed: " + String(state); addLine(statusLine); drawUi();
    return false;
  }
  radioStarted = true; radioTransmitting = false; loraTx.active = false;
  loraQueueHead = loraQueueTail = loraQueueCount = 0;
  // Hardware CRC disabled — our protocol embeds a CRC-16/CCITT in the last 2
  // bytes of every packet (encodePacket/decodePacket). Enabling SX1262 hardware
  // CRC causes readData() to return ERR_WRONG_MODEM (-7) on mismatch, which
  // prevents our software decode from ever seeing the bytes.
  radio.setDio1Action(onRadioPacketReceived);
  if (radio.setCRC(false) != RADIOLIB_ERR_NONE || radio.startReceive() != RADIOLIB_ERR_NONE) {
    radioStarted = false;
    statusLine = "radio RX init failed";
    return false;
  }
  statusLine = "ready " + settingsSummary();

  // Compute dynamic hop interval based on max packet airtime.
  // One TX per slot: 2× airtime for TX + guard time. Clamped to minimum 2000ms.
  const uint32_t airtime = (radio.getTimeOnAir(MAX_PACKET_LEN) + 999) / 1000;
  hopIntervalMs = max(static_cast<uint32_t>(2000), airtime * 2);
  hopLastTxSlot = 0xFF;
  hopLastRxSlot = 0xFF;
#if ENABLE_FREQ_HOPPING
  if (!buildHopChannels()) {
    radioStarted = false;
    statusLine = "invalid hop table";
    addLine(statusLine);
    return false;
  }
#endif
  resetHopping();
  return true;
}

void setupRadio() { SPI.begin(BOARD_SPI_SCK, BOARD_SPI_MISO, BOARD_SPI_MOSI); applyRadioSettings(true); }

void openSettingsScreen() {
  draftSettings = radioSettings;
  draftFrequencyText = String(radioSettings.frequency, 1);
  draftDeviceName = deviceName; draftEncryptionKey = encryptionKey;
  settingsTab = SettingsTab::LoRa; selectedSettingsRow = 0;
  screenMode = ScreenMode::Settings; statusLine = "edit settings";
  drawSettingsScreen();
}

void closeSettingsScreen() { screenMode = ScreenMode::Chat; statusLine = "ready " + settingsSummary(); clearScreen(); drawUi(); }
void closeMeshScreen() { screenMode = ScreenMode::Chat; clearScreen(); drawUi(); }

void cycleDraftOption(uint8_t row) {
  switch (row) {
  case 1: draftSettings.bandwidth = BANDWIDTH_OPTIONS[(bandwidthIndex(draftSettings.bandwidth) + 1) % BANDWIDTH_OPTION_COUNT]; break;
  case 2: draftSettings.spreadingFactor = draftSettings.spreadingFactor >= 12 ? 5 : draftSettings.spreadingFactor + 1; break;
  case 3: draftSettings.codingRate = draftSettings.codingRate >= 8 ? 5 : draftSettings.codingRate + 1; break;
  case 4: draftSettings.txPower = draftSettings.txPower >= 22 ? -9 : draftSettings.txPower + 1; break;
  default: break;
  }
}

void saveDraftSettings() {
  if (hasPendingMessages() || radioTransmitting || bleTxBusy) { statusLine = "finish pending send first"; drawSettingsScreen(); return; }
  draftSettings.frequency = draftFrequencyText.toFloat();
  draftSettings.bandwidth = normalizedBandwidth(draftSettings.bandwidth);
  draftDeviceName.trim(); draftEncryptionKey.trim();
  if (!validRadioSettings(draftSettings)) { statusLine = "invalid settings"; drawSettingsScreen(); return; }
  if (draftDeviceName.length() == 0 || draftEncryptionKey.length() == 0) {
    statusLine = "name/key required"; settingsTab = SettingsTab::Security; drawSettingsScreen(); return;
  }
  const RadioSettings previous = radioSettings;
  const String previousDeviceName = deviceName;
  const String previousEncryptionKey = encryptionKey;
  radioSettings = draftSettings;
  deviceName = draftDeviceName.substring(0, 16);
  encryptionKey = draftEncryptionKey.substring(0, 32);
  if (!applyRadioSettings(false)) {
    radioSettings = previous;
    deviceName = previousDeviceName;
    encryptionKey = previousEncryptionKey;
    applyRadioSettings(false);
    statusLine = "radio rejected settings"; drawSettingsScreen(); return;
  }
  saveRadioSettings(); configureBleAdvertisement();
  addLine("saved: " + settingsSummary()); closeSettingsScreen();
}

bool applyCommandSettings(const RadioSettings &updated, const String &label) {
  if (hasPendingMessages() || radioTransmitting || bleTxBusy) { statusLine = "finish pending send first"; drawBottom(); drawSettingsScreen(); return true; }
  if (!validRadioSettings(updated)) { statusLine = "invalid setting"; drawBottom(); drawSettingsScreen(); return true; }
  const RadioSettings previous = radioSettings;
  radioSettings = updated;
  if (!applyRadioSettings(false)) { radioSettings = previous; applyRadioSettings(false); drawUi(); return true; }
  saveRadioSettings(); addLine(label + ": " + settingsSummary()); drawUi();
  return true;
}

void openFrequencyEntryScreen() { keypadFrequencyText = draftFrequencyText; screenMode = ScreenMode::FrequencyEntry; drawFrequencyEntryScreen(); }
void acceptFrequencyEntry() { if (keypadFrequencyText.length() > 0) draftFrequencyText = keypadFrequencyText; screenMode = ScreenMode::Settings; selectedSettingsRow = 0; drawSettingsScreen(); }
void cancelFrequencyEntry() { screenMode = ScreenMode::Settings; selectedSettingsRow = 0; drawSettingsScreen(); }

void serviceTouch() {
#ifdef BOARD_HELTEC_V3
  return;
#else
  if (!touchReady) return;
  const TouchPoints &points = touch.getTouchPoints();
  if (!points.hasPoints()) { touchWasPressed = false; return; }
  if (touchWasPressed || millis() - lastTouchAt < 180) return;
  const TouchPoint &point = points.getPoint(0);
  touchWasPressed = true; lastTouchAt = millis();
  handleTouchPoint(point.x, point.y);
#endif
}

void handleTouchPoint(int16_t x, int16_t y) {
  if (screenMode == ScreenMode::Chat) {
    if (y <= 22) { if (x >= 248 && x <= 276) { screenMode = ScreenMode::Mesh; drawMeshScreen(); return; } if (x >= 282 && x <= 314) openSettingsScreen(); return; }
    if (y >= 24 && y <= 44 && x <= 240) {
      if (x < 94) selectGroupChat();
      else if (x < 208) { if (selectedDirectNode == 0) selectDirectChat(firstDirectNode()); else selectDirectChat(selectedDirectNode); }
      else selectNextDirectChat();
      drawUi(); return;
    }
    return;
  }
  if (screenMode == ScreenMode::Mesh) { if (y <= 22 && x >= 270) closeMeshScreen(); return; }
  if (screenMode == ScreenMode::FrequencyEntry) {
    if (y >= 198 && y <= 224) { if (x < 160) cancelFrequencyEntry(); else acceptFrequencyEntry(); return; }
    if (y >= 66 && y < 194) {
      const int16_t col = constrain((x - 14) / 98, 0, 2), row = constrain((y - 66) / 32, 0, 3);
      const char keys[] = {'1','2','3','4','5','6','7','8','9','.','0','\b'};
      const char key = keys[row * 3 + col];
      if (key == '\b') { if (keypadFrequencyText.length() > 0) keypadFrequencyText.remove(keypadFrequencyText.length() - 1); }
      else if ((key >= '0' && key <= '9') || key == '.') { if (keypadFrequencyText.length() < 7) keypadFrequencyText += key; }
      drawFrequencyEntryScreen();
    }
    return;
  }
  if (y >= 26 && y <= 50) { settingsTab = x < 160 ? SettingsTab::LoRa : SettingsTab::Security; selectedSettingsRow = 0; drawSettingsScreen(); return; }
  if (y >= 200 && y <= 228) { if (x < 160) closeSettingsScreen(); else saveDraftSettings(); return; }
  if (settingsTab == SettingsTab::LoRa) {
    const int16_t rowY[] = {64, 92, 120, 148, 176};
    for (uint8_t row = 0; row < 5; ++row) {
      if (y >= rowY[row] && y < rowY[row] + 24) {
        selectedSettingsRow = row;
        if (row == 0) openFrequencyEntryScreen(); else { cycleDraftOption(row); drawSettingsScreen(); }
        return;
      }
    }
  } else {
    if (y >= 76 && y < 100) { selectedSettingsRow = 0; drawSettingsScreen(); return; }
    if (y >= 108 && y < 132) { selectedSettingsRow = 1; drawSettingsScreen(); return; }
  }
}

// ============================================================================
// Frequency hopping. hopSlot is always the physical channel (0xff if unknown).
// Offset and deadlines use unsigned millisecond arithmetic across timer wrap.
static bool epochKnown = false;
static uint32_t rendezvousAt, nextProbeAt;
static bool announceEpoch = false;
static uint32_t lastVisit = UINT32_MAX;

// Restart discovery after boot or settings changes, without blocking the UI.
static void resetHopping() {
  hoppingSynced = epochKnown = announceEpoch = false;
  hopSlot = 0xFF;
  hopEpochOffset = 0;
  lastVisit = UINT32_MAX;
  rendezvousAt = nextProbeAt = millis();
  resetHelloSchedule();
  if (ENABLE_FREQ_HOPPING) statusLine = "FHSS discovery";
}

// Build off to the side. Cap very narrow channels to the representable index
// range and distribute them across the band rather than wrapping a byte count.
bool buildHopChannels() {
  const float width = radioSettings.bandwidth / 1000.0f;
  const float band = HOP_BAND_MAX_MHZ - HOP_BAND_MIN_MHZ;
  if (!(width > 0 && band >= 2 * width && HOP_BAND_MIN_MHZ >= 150 &&
        HOP_BAND_MAX_MHZ <= 960)) return false;
  const uint8_t count = static_cast<uint8_t>(min(255.0f, band / width));
  float *channels = static_cast<float *>(malloc(count * sizeof(float)));
  if (!channels) return false;
  const float spacing = band / width > 255 ? band / count : width;
  for (unsigned i = 0; i < count; ++i)
    channels[i] = HOP_BAND_MIN_MHZ + (i + 0.5f) * spacing;

  uint8_t key[AES_KEY_LEN];
  deriveEncryptionKey(key);
  uint32_t seed = (uint32_t(key[0]) << 24) | (uint32_t(key[1]) << 16) |
                  (uint32_t(key[2]) << 8) | key[3];
  memset(key, 0, sizeof(key));
  for (unsigned i = count - 1; i > 0; --i) {
    seed = seed * 1103515245u + 12345u;
    const unsigned j = seed % (i + 1);
    const float tmp = channels[i];
    channels[i] = channels[j];
    channels[j] = tmp;
  }
  free(hopChannels);
  hopChannels = channels;
  hopCount = count;
  hopSlot = 0xFF;
  return true;
}

// Network time remains valid while a physical retune is deferred.
uint32_t hopNetworkTime() { return millis() + hopEpochOffset; }

uint8_t hopNetworkSlot(uint32_t nt) {
  return hopCount && hopIntervalMs ? (nt / hopIntervalMs) % hopCount : 0;
}

// Only compatible, internally consistent timing can establish an epoch.
// Transport age advances the sender timestamp, including LoRa airtime.
bool applyHopSync(uint8_t slot, uint32_t nt, uint16_t fingerprint, uint32_t age) {
  if (!ENABLE_FREQ_HOPPING || !radioStarted || !hopChannels || !hopCount ||
      !hopIntervalMs || epochKnown || fingerprint != radioSettingsFingerprint() ||
      slot >= hopCount || slot != hopNetworkSlot(nt) || age >= hopIntervalMs) return false;
  hopEpochOffset = nt + age - millis();
  epochKnown = true;
  return true;
}

// Commit the channel only once the SX1262 is back in receive mode.
static bool tuneSlot(uint8_t slot) {
  if (!radioStarted || !hopChannels || slot >= hopCount || radioTransmitting || radioPacketReceived)
    return false;
  if (slot == hopSlot) return true;
  hopSlot = 0xFF;
  if (radio.setFrequency(hopChannels[slot]) != RADIOLIB_ERR_NONE ||
      radio.startReceive() != RADIOLIB_ERR_NONE) {
    hoppingSynced = false;
    statusLine = "retune failed, retrying";
    return false;
  }
  hopSlot = slot;
  return true;
}

// Schedule one rendezvous probe per interval. The normal TX completion path
// services HELLOs too, so a busy radio can defer any transition safely.
void serviceHopping() {
  if (!ENABLE_FREQ_HOPPING || !radioStarted || !hopChannels || !hopCount || !hopIntervalMs) return;
  if (radioTransmitting || radioPacketReceived) return;
  const uint32_t now = millis();
  if (!epochKnown) {
    if (!tuneSlot(0)) return;
    if (now - rendezvousAt >= HOP_RENDEZVOUS_TIMEOUT_MS) {
      hopEpochOffset = 0u - now;
      epochKnown = announceEpoch = true;
    } else {
      if (!timeBefore(nextProbeAt) && sendHelloImmediate(false, false)) {
        nextProbeAt = now + hopIntervalMs;
        queueBleHelloBroadcast(false);
      }
      return;
    }
  }
  const uint32_t nt = hopNetworkTime();
  const uint8_t desired = hopNetworkSlot(nt);
  const uint32_t interval = nt / hopIntervalMs;
  if (hoppingSynced && lastVisit != interval && desired == localNodeId % hopCount) {
    if (!tuneSlot(0)) return;
    if (sendHelloImmediate(false, true)) {
      lastVisit = interval;
      return;  // Return to the desired slot after TX completion.
    }
  }
  if (!tuneSlot(desired)) return;
  if (!hoppingSynced) {
    hoppingSynced = true;
    lastHopSyncAt = now;
    lastVisit = interval;
    statusLine = "FHSS synced";
    drawBottom();
  }
  if (announceEpoch && sendHelloImmediate(true, true)) {
    announceEpoch = false;
    queueBleHelloBroadcast(true);
  }
}

// Only start data transmissions when the radio matches the current epoch.
bool radioOnNetwork() {
  return radioStarted && (!ENABLE_FREQ_HOPPING ||
      (hoppingSynced && hopChannels && hopSlot < hopCount && hopSlot == hopNetworkSlot(hopNetworkTime())));
}

// Persistent chat, contacts, telemetry and node roles.
#include "globals.h"

// ============================================================================
//  Feature global definitions (declared extern in globals.h)
// ============================================================================
FragmentAssembly fragmentAssemblies[4];
StoredMessage storedMessages[STORE_FORWARD_MAX_MESSAGES];
ContactEntry contacts[16];
PositionData lastPosition;
NodeRole nodeRole = NodeRole::Relay;
uint32_t lastPositionBeaconAt = 0;
uint32_t lastContactDiscoveryAt = 0;
uint32_t lastHistorySaveAt = 0;

// ============================================================================
//  3. Persistent Chat History
// ============================================================================

void saveChatHistory() {
#if ENABLE_PERSISTENT_HISTORY
  // Save group chat buffer
  preferences.begin("chat_hist", false);
  preferences.putUChar("gc_count", groupChat.count);
  for (uint8_t i = 0; i < groupChat.count; ++i) {
    const String key = "gc_t" + String(static_cast<int>(i));
    preferences.putString(key.c_str(), groupChat.entries[i].text);
  }

  // Save direct chat buffers (up to 6)
  preferences.putUChar("dc_count", 0);
  uint8_t dcCount = 0;
  for (auto &dc : directChats) {
    if (dc.active) {
      const String prefix = "dc" + String(static_cast<int>(dcCount));
      preferences.putUInt((prefix + "_id").c_str(), dc.nodeId);
      preferences.putString((prefix + "_name").c_str(), dc.name);
      preferences.putUChar((prefix + "_cnt").c_str(), dc.buffer.count);
      for (uint8_t j = 0; j < dc.buffer.count; ++j) {
        const String key = prefix + "_t" + String(static_cast<int>(j));
        preferences.putString(key.c_str(), dc.buffer.entries[j].text);
      }
      dcCount++;
    }
  }
  preferences.putUChar("dc_count", dcCount);
  preferences.end();
  lastHistorySaveAt = millis();
#else
  // No-op
#endif
}

void loadChatHistory() {
#if ENABLE_PERSISTENT_HISTORY
  preferences.begin("chat_hist", true);  // read-only

  // Restore group chat
  const uint8_t gcCount = preferences.getUChar("gc_count", 0);
  for (uint8_t i = 0; i < gcCount; ++i) {
    const String key = "gc_t" + String(static_cast<int>(i));
    const String text = preferences.getString(key.c_str(), "");
    if (text.length() > 0) {
      addGroupEntry(text, WHITE);
    }
  }

  // Restore direct chats
  const uint8_t dcCount = preferences.getUChar("dc_count", 0);
  for (uint8_t i = 0; i < dcCount; ++i) {
    const String prefix = "dc" + String(static_cast<int>(i));
    const uint32_t nodeId = preferences.getUInt((prefix + "_id").c_str(), 0);
    const String name = preferences.getString((prefix + "_name").c_str(), "");
    const uint8_t cnt = preferences.getUChar((prefix + "_cnt").c_str(), 0);
    if (nodeId != 0) {
      DirectChat *dc = getDirectChat(nodeId, name);
      if (dc != nullptr) {
        for (uint8_t j = 0; j < cnt; ++j) {
          const String key = prefix + "_t" + String(static_cast<int>(j));
          const String text = preferences.getString(key.c_str(), "");
          if (text.length() > 0) {
            ChatEntry entry;
            entry.text = text;
            entry.color = WHITE;
            addEntryToBuffer(dc->buffer, entry);
          }
        }
      }
    }
  }

  preferences.end();
#else
  // No-op
#endif
}

// ============================================================================
//  4. Contact List / Presence
// ============================================================================

void addContact(uint32_t nodeId, const String &name, int16_t rssi) {
#if ENABLE_CONTACTS
  if (nodeId == 0 || nodeId == BROADCAST_NODE) return;

  // Check if contact already exists
  for (auto &contact : contacts) {
    if (contact.active && contact.nodeId == nodeId) {
      contact.lastSeenAt = millis();
      contact.lastRssi = rssi;
      contact.online = true;
      if (name.length() > 0) contact.name = name;
      return;
    }
  }

  // Find free slot
  ContactEntry *slot = nullptr;
  for (auto &contact : contacts) {
    if (!contact.active) { slot = &contact; break; }
  }
  if (slot == nullptr) return;  // Contact list full

  slot->active = true;
  slot->nodeId = nodeId;
  slot->name = name.length() > 0 ? name : nodeIdHex(nodeId).substring(4);
  slot->lastSeenAt = millis();
  slot->lastRssi = rssi;
  slot->online = true;
#else
  (void)nodeId;
  (void)name;
  (void)rssi;
#endif
}

void updateContactSeen(uint32_t nodeId, const String &name, int16_t rssi) {
#if ENABLE_CONTACTS
  // Update last-seen for matching contact
  for (auto &contact : contacts) {
    if (contact.active && contact.nodeId == nodeId) {
      contact.lastSeenAt = millis();
      contact.lastRssi = rssi;
      contact.online = true;
      if (name.length() > 0) contact.name = name;
      return;
    }
  }
  // Not found — add as new contact
  addContact(nodeId, name, rssi);
#else
  (void)nodeId;
  (void)name;
  (void)rssi;
#endif
}

bool findContact(uint32_t nodeId, ContactEntry &out) {
#if ENABLE_CONTACTS
  for (auto &contact : contacts) {
    if (contact.active && contact.nodeId == nodeId) {
      out = contact;
      return true;
    }
  }
  return false;
#else
  (void)nodeId;
  (void)out;
  return false;
#endif
}

void serviceContactDiscovery() {
#if ENABLE_CONTACTS
  const uint32_t now = millis();
  // Periodically send contact queries via broadcast
  if (now - lastContactDiscoveryAt > HELLO_INTERVAL_MS * 3) {
    lastContactDiscoveryAt = now;
    // Broadcast a contact query to discover nodes
    transmitPacket(PACKET_TYPE_CONTACT_QUERY, BROADCAST_NODE, esp_random(), 1, BROADCAST_NODE,
                   deviceName.substring(0, 16));
  }

  // Mark contacts as offline after 2x route TTL without contact
  for (auto &contact : contacts) {
    if (!contact.active) continue;
    if (now - contact.lastSeenAt > ROUTE_TTL_MS * 2) {
      contact.online = false;
    }
  }
#else
  // No-op
#endif
}

// ============================================================================
//  6. GPS Position Sharing (ifdef-guarded, disabled by default)
// ============================================================================
#if ENABLE_GPS_TELEMETRY

// Placeholder I2C GPS handling — requires hardware-specific implementation
// for modules like NEO-6M, NEO-8M, BN-220, etc.
// The GPS fix acquisition and NMEA parsing would go here.

void serviceGps() {
  // TODO: Read from I2C GPS module (e.g., using TinyGPS++ library)
  // For now, this is a stub that clears the valid flag if no update received recently.
  const uint32_t now = millis();
  if (lastPosition.valid && now - lastPosition.updatedAt > GPS_FIX_INTERVAL_MS * 6) {
    lastPosition.valid = false;
  }
}

void sendPosition() {
  // Format: "lat:xx.xxxxxx,lon:yyy.yyyyyy,alt:####"
  // Encrypted like a regular chat message
  if (!lastPosition.valid) return;

  char buf[64];
  snprintf(buf, sizeof(buf), "lat:%.6f,lon:%.6f,alt:%.0f",
           lastPosition.latitude, lastPosition.longitude, lastPosition.altitude);

  String posBody = bytesToHex(reinterpret_cast<const uint8_t *>(buf), strlen(buf));
  transmitPacket(PACKET_TYPE_POSITION, BROADCAST_NODE, esp_random(), 1, BROADCAST_NODE, posBody);
  packetStats.positionTx++;
  lastPositionBeaconAt = millis();
}

void handlePositionData(const Packet &packet) {
  // Decode position data from a received packet
  const String &body = packet.body;
  if (body.length() < 10) return;

  // The body is a hex-encoded string like "lat:xx.xxxxxx,lon:yyy.yyyyyy,alt:####"
  uint8_t binary[64];
  size_t binLen = 0;
  if (!hexToBytes(body, binary, sizeof(binary), binLen)) return;

  String decoded;
  for (size_t i = 0; i < binLen; ++i) decoded += static_cast<char>(binary[i]);

  // Parse position data
  PositionData pos;
  pos.valid = true;
  pos.updatedAt = millis();

  // Parse "lat:xxx,lon:yyy,alt:zzz"
  // Using simple substring extraction
  int latIdx = decoded.indexOf("lat:");
  int lonIdx = decoded.indexOf("lon:");
  int altIdx = decoded.indexOf("alt:");

  if (latIdx >= 0 && lonIdx >= 0) {
    pos.latitude = decoded.substring(latIdx + 4, lonIdx - 1).toFloat();
    pos.longitude = decoded.substring(lonIdx + 4, altIdx >= 0 ? altIdx - 1 : decoded.length()).toFloat();
  }
  if (altIdx >= 0) {
    pos.altitude = decoded.substring(altIdx + 4).toFloat();
  }

  packetStats.positionRx++;
  statusLine = "pos from " + nodeIdHex(packet.source).substring(4);
  drawBottom();
}

void servicePositionBeacon() {
  if (millis() - lastPositionBeaconAt > POSITION_BROADCAST_INTERVAL_MS) {
    sendPosition();
  }
}
#endif  // ENABLE_GPS_TELEMETRY

// ============================================================================
//  7. Node Roles (Relay / Leaf)
// ============================================================================

NodeRole getNodeRole() {
  return nodeRole;
}

void setNodeRole(NodeRole role) {
  nodeRole = role;
  saveRadioSettings();  // Persist role preference alongside radio settings
  statusLine = role == NodeRole::Relay ? "role: relay" : "role: leaf";
  drawBottom();
}

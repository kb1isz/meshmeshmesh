// Use the firmware itself for all state transitions. Only I/O is substituted.
#include "hardware.h"
#include "main.cpp"
#include "crypto.cpp"
#include "protocol.cpp"
#include "util.cpp"
#include "features.cpp"
#include "delivery.cpp"
#include "ble.cpp"
#include "mesh.cpp"
#include "input.cpp"
static bool failAllocation;
static void *allocateTable(size_t n) { return failAllocation ? nullptr : malloc(n); }
#define malloc allocateTable
#include "settings.cpp"
#undef malloc

void clearScreen() {} void flushDisplay() {} void drawUi() {} void drawBottom() {}
void drawSettingsScreen() {} void drawMeshScreen() {} void drawFrequencyEntryScreen() {}
void drawBootScreen(const String &) {}

// Exercise exact fit and failure with sentinel bytes beyond the limit.
static void encodingTests() {
  uint8_t packed[1300] = {};
  char plain[620];
  String literal(600,'A');
  assert(!smaz_compress("",0,packed,0));
  assert(smaz_compress(literal.data(),600,packed,1200)==1200);
  assert(smaz_decompress(packed,1200,plain,601)==600 && plain==literal);
  assert(!smaz_decompress(packed,1200,plain,600));
  assert(!smaz_decompress(packed,1199,plain,sizeof(plain)));
  packed[1199]=17;
  assert(!smaz_compress(literal.data(),600,packed,1199) && packed[1199]==17);
  assert(!smaz_compress("the",3,packed,0));
  deviceName="ABCDEFGHIJKLMNOP";
  assert(!encryptedPayloadFor(literal).length());
  String sender,text;
  assert(decryptPayload(encryptedPayloadFor("Hello"),sender,text) && sender==deviceName && text=="Hello");
  deviceName="Node-12345678";
  for (unsigned len : {151,152,153}) {
    uint8_t wire[MAX_PACKET_LEN]={};
    const auto n=encodePacket(1,5,0,1,1,0,String(len,'B'),wire);
    if (len==153) assert(!n && !wire[0]);
    else assert(n==HEADER_LEN+len+2 && wire[16]==len && readU32(wire,4)==5);
  }
  for (String sample : {"MEET AT THE TRAILHEAD AT NOON","Meet at the trailhead at noon. Bring water and a radio."}) {
    assert(encryptedPayloadFor(sample).length()>MAX_BODY_LEN);
    assert(queueOutgoing(sample)==bool(ENABLE_MESSAGE_FRAGMENTATION));
    if (ENABLE_MESSAGE_FRAGMENTATION) {
      PendingMessage msg;
      assert(dequeuePendingMessage(msg) && msg.fragmentCount==2);
      assert(decryptPayload(msg.body,sender,text) && text==sample);
    }
    assert(!queueOutgoing(sample,false,true));
  }
  assert(!queueOutgoing(String(260,'X'))); // needs nine parts
  pendingQueueCount=TX_QUEUE_DEPTH;
  assert(!queueOutgoing("hello") && pendingQueueCount==TX_QUEUE_DEPTH);
  pendingQueueCount=0;
  assert(queueOutgoing("hello") && queueOutgoing("SOS",false,true));
  PendingMessage msg;
  assert(dequeuePendingMessage(msg) && msg.isEmergency);
  assert(dequeuePendingMessage(msg) && !msg.isEmergency);
  inputLine="/emergency MEET AT THE TRAILHEAD AT NOON";
  handleInputChar('\r'); handleInputChar('\n');
  assert(inputLine.startsWith("/emergency") && !pendingQueueCount);
}

// Drive channel changes and interrupts with an explicit clock.
static void timingTests() {
  radio.failInit=true;
  assert(!applyRadioSettings(true));
  serviceHopping();
  assert(!radioOnNetwork());
  radio.failInit=false;
  assert(applyRadioSettings(true));
  if (!ENABLE_FREQ_HOPPING) {
    assert(radioOnNetwork() && !applyHopSync(0,0,radioSettingsFingerprint(),0));
    return;
  }
  assert(hopCount==208);
  auto *original=hopChannels;
  failAllocation=true;
  assert(!applyRadioSettings(false) && original==hopChannels && !radioStarted);
  failAllocation=false;
  radioSettings.bandwidth=500;
  assert(applyRadioSettings(false) && hopCount==52);
  const uint16_t fp=radioSettingsFingerprint();
  Packet hello;
  hello.type=PACKET_TYPE_HELLO; hello.source=hello.previousHop=7;
  nodeRole=NodeRole::Leaf;
  for (String s : {"Peer//S//1//2000","Peer//5S//1//oops//123","Peer//5S//999//0//0"}) {
    hello.body=s; handleIncoming(hello); assert(!epochKnown);
  }
  assert(!applyHopSync(1,2000,fp^1,0));
  assert(!applyHopSync(2,2000,fp,0));
  hello.body="Peer//5S//1//2000//"+String(fp);
  handleIncoming(hello,hopIntervalMs); assert(!epochKnown);
  handleIncoming(hello); assert(epochKnown && !hoppingSynced);
  radioPacketReceived=true; serviceHopping(); assert(!hoppingSynced);
  radioPacketReceived=false;
  radio.failTune=true; serviceHopping(); assert(!hoppingSynced);
  radio.failTune=false; serviceHopping(); assert(hoppingSynced && hopSlot==1);
  localNodeId=2;
  nowMs+=hopIntervalMs;
  serviceHopping(); assert(hopSlot==0 && radioTransmitting);
  radioPacketReceived=true; serviceLoRaTransmit(); serviceHopping();
  assert(!radioTransmitting && hopSlot==2 && radio.frequency==hopChannels[2]);
  nowMs=UINT32_MAX-500;
  assert(applyRadioSettings(false));
  serviceHopping(); assert(radioTransmitting && hopSlot==0);
  nowMs+=HOP_RENDEZVOUS_TIMEOUT_MS;
  serviceLoRaTransmit(); serviceHopping(); assert(hoppingSynced && radioTransmitting);
  radioPacketReceived=true; serviceLoRaTransmit();
}

static void bleTests() {
  setupBleLocation();
  if (!ENABLE_BLE_MESH) { assert(!bleReady); return; }
  assert(bleReady);
  localNodeId=9;
  configureBleAdvertisement();
  auto beacon=advData.payload;
  assert(beacon.size()==26 && beacon.substr(0,4)=="TDE5");
  localNodeId=2;
  resetHopping();
  uint32_t id=0;
  String name;
  auto old=beacon;
  old[3]='4';
  assert(receiveBeacon(old,id,name,0) && !epochKnown);
  old.resize(28);
  uint16_t crc=crc16Ccitt((const uint8_t*)old.data()+8,18);
  old[26]=char(crc); old[27]=char(crc>>8);
  assert(receiveBeacon(old,id,name,0) && !epochKnown);
  assert(receiveBeacon(beacon,id,name,2000) && !epochKnown);
  radioSettings.codingRate++;
  assert(receiveBeacon(beacon,id,name,0) && !epochKnown);
  radioSettings.codingRate--;
  name="";
  assert(receiveBeacon(beacon,id,name,0) && id==9 && name=="Node");
  assert(epochKnown==bool(ENABLE_FREQ_HOPPING));
  serviceHopping();
  BleTxJob job;
  for (int i=0;i<100;++i) {
    strlcpy(job.address,i%2 ? "01:02:03:04:05:06" : "01:02:03:04:05:07",18);
    client.failConnect=(i%11==0);
    characteristic.failWrite=(i%7==0);
    const Result result=writePeer(job);
    assert(result==(client.failConnect ? Result::ConnectFailed :
           characteristic.failWrite ? Result::WriteFailed : Result::Sent));
    assert(client.peer==job.address && !client.connected && NimBLEDevice::allocations==1);
  }
  client.failConnect=characteristic.failWrite=false;
  job.type=PACKET_TYPE_HELLO;
  assert(writePeer(job)==Result::Expired);
  updateBleNode(9,"Peer",-20,job.address,0);
  bleQueueHead=bleQueueTail=bleQueueCount=0;
  assert(transmitPacket(PACKET_TYPE_DATA,7,111,3,9,"body"));
  assert(transmitPacket(PACKET_TYPE_ACK,7,222,3,9,""));
  assert(bleQueueCount==2 && bleQueue[bleQueueHead].type==PACKET_TYPE_ACK);
  serviceBleTransmit();
  assert(bleTxBusy);
  finishBleJob(Result::WriteFailed);
  LoRaTxJob copy;
  assert(dequeueLoRaPacket(copy) && readU32(copy.encoded,18)==9 && copy.type==PACKET_TYPE_ACK);
  bleQueueHead=bleQueueTail=bleQueueCount=0;
  assert(transmitPacket(PACKET_TYPE_DATA,0,333,3,0,"group"));
  inFlight=bleQueue[bleQueueHead]; finishBleJob(Result::ConnectFailed);
  assert(loraQueueCount==1 && dequeueLoRaPacket(copy));
  for(auto &node:bleNodes) node=BleNode();
  bleQueueHead=bleQueueTail=bleQueueCount=0;
}

// Out-of-order, repeated and malformed parts must not create false receipts.
static void assemblyTests() {
  if (!ENABLE_MESSAGE_FRAGMENTATION) return;
  for (unsigned n=1;n<=8;++n) {
    String text((n-1)*35+3,'X');
    assert(queueOutgoing(text,true));
    PendingMessage msg;
    assert(dequeuePendingMessage(msg) && msg.fragmentCount==n);
    Packet p;
    p.source=17;
    for (int i=n-1;i>=0;--i) {
      msg.fragmentIndex=i;
      p.messageId=msg.messageId+i;
      p.body=currentWireBody(msg);
      assert(p.body.size()<=152);
      auto expected=i ? Receipt::Part : Receipt::Complete;
      assert(handleFragment(p)==expected);
      assert(handleFragment(p)==expected);
      p.destination=2;
      assert(handleFragment(p)==Receipt::Rejected);
      p.destination=0;
    }
    assert(packetStats.fragAssembled==n);
  }
  PendingMessage msg;
  assert(queueOutgoing(String(40,'X')) && dequeuePendingMessage(msg));
  Packet p; p.source=17; p.messageId=msg.messageId; p.body=currentWireBody(msg);
  assert(handleFragment(p)==Receipt::Part);
  p.body[14]='Z'; assert(handleFragment(p)==Receipt::Rejected);
  nowMs+=FRAGMENT_TIMEOUT_MS+1; serviceFragments();
  assert(packetStats.fragTimeout);
  ++p.messageId; msg.fragmentIndex=1; p.body=currentWireBody(msg);
  assert(handleFragment(p)==Receipt::Part);
  p.source=18; p.body="010001000000FF"; p.messageId=1;
  assert(handleFragment(p)==Receipt::Rejected);
}

static void deliveryTests() {
  serviceHopping();
  nodeRole=NodeRole::Leaf;
  Packet p; p.type=PACKET_TYPE_DATA; p.source=p.previousHop=17;
  p.destination=localNodeId; p.messageId=678; p.ttl=3;
  p.body="FF"; handleIncoming(p);
  assert(!loraQueueCount);
  p.body=encryptedPayloadFor("hello");
  handleIncoming(p); handleIncoming(p);
  assert(getDirectChat(17,"")->buffer.count==1 && loraQueueCount==2);
  p.destination=0; p.messageId++;
  handleIncoming(p); assert(!relay.active);
  p.type=PACKET_TYPE_EMERGENCY; ++p.messageId;
  handleIncoming(p); assert(relay.active && relay.isEmergency);
  relay.active=false;
  nodeRole=NodeRole::Relay; p.type=PACKET_TYPE_DATA; ++p.messageId;
  handleIncoming(p); assert(relay.active);
  nodeRole=NodeRole::Leaf;
  pending.active=true; pending.messageId=90; pending.destination=17; pending.attempts=1;
  p.type=PACKET_TYPE_ACK; p.destination=localNodeId; p.messageId=90; p.body="";
  p.source=19; handleIncoming(p); assert(pending.active);
  p.source=17; handleIncoming(p); assert(!pending.active);
  if (!ENABLE_MESSAGE_FRAGMENTATION) return;

  // Power cycle a partially sent direct message, then trigger simultaneous retries.
  selectDirectChat(17);
  assert(queueOutgoing(String(45,'X')));
  assert(dequeuePendingMessage(pending) && pending.fragmentCount==2);
  const auto base=pending.messageId;
  pending=PendingMessage();
  for (auto &record:storedMessages) record=StoredMessage();
  nowMs+=FRAGMENT_TIMEOUT_MS+1;
  loadStoredMessages();
  triggerStoredMessageRetry(17); retryStoredMessages();
  triggerStoredMessageRetry(17); retryStoredMessages();
  assert(pendingQueueCount==1 && dequeuePendingMessage(pending));
  assert(pending.fragmentCount==2 && pending.fragmentIndex==0 && pending.messageId==base);
  p.messageId=base; pending.attempts=1; handleIncoming(p);
  assert(pending.active && pending.fragmentIndex==1);
  ++p.messageId; pending.attempts=1; handleIncoming(p);
  assert(pending.active && storedMessages[0].active);
  p.body="F1"; handleIncoming(p);
  assert(!pending.active && !storedMessages[0].active);
  loadStoredMessages(); assert(!storedMessages[0].active);
  preferences.fail=true;
  assert(!queueOutgoing("hello",false,false,true));
  preferences.fail=false;
  preferences.data.clear();
  preferences.putUChar("count",2);
  for (String key : {"s0","s1"}) {
    preferences.putUInt(key+"_d",17); preferences.putUInt(key+"_m",222);
  }
  preferences.putString("s0_b",encryptedPayloadFor("Hello"));
  preferences.putString("s1_b",currentWireBody(pending));
  loadStoredMessages();
  assert(storedMessages[0].active && preferences.isKey("v2_0"));
  assert(storedMessages[1].needsReview && !storedMessages[1].active);
  for (auto &r:storedMessages) r.active=true;
  assert(!queueOutgoing("hello",false,false,true));
}

// Pass encoded packets through three node identities with independent routes.
// The middle node must preserve the source, change the next hop and drop TTL.
static void routeTests() {
  LoRaTxJob job;
  while (dequeueLoRaPacket(job)) {}
  auto selectNode = [](uint32_t id, NodeRole role) {
    localNodeId=id;
    nodeRole=role;
    for (auto &route : routes) route=RouteEntry();
  };
  auto take = [&](uint32_t id, NodeRole role) {
    selectNode(id,role);
    assert(dequeueLoRaPacket(job));
    Packet packet;
    assert(decodePacket(job.encoded,job.len,packet));
    return packet;
  };
  selectNode(31,NodeRole::Leaf);
  serviceHopping();
  updateRoute(33,32,2);
  selectDirectChat(33);
  assert(queueOutgoing("hello"));
  servicePending();
  assert(pending.attempts==1 && loraQueueCount==1);
  nowMs+=CHAT_ACK_TIMEOUT_MS;
  servicePending();
  assert(pending.attempts==1 && loraQueueCount==1);
  serviceHopping();
  auto data=take(32,NodeRole::Leaf);
  updateRoute(33,33,1);
  handleIncoming(data); assert(!loraQueueCount);
  nodeRole=NodeRole::Relay;
  handleIncoming(data);
  data=take(33,NodeRole::Leaf);
  assert(data.ttl==MESH_DEFAULT_TTL-1 && data.source==31 && data.previousHop==32);
  handleIncoming(data);
  auto ack=take(32,NodeRole::Relay);
  updateRoute(31,31,1);
  handleIncoming(ack);
  ack=take(31,NodeRole::Leaf);
  assert(ack.source==33 && ack.previousHop==32);
  handleIncoming(ack);
  assert(!pending.active && !loraQueueCount);
}

// A part ACK from a second receiver must not cancel the completion ACK.
static void groupTests() {
  for (auto &job : groupAckJobs) job=GroupAckJob();
  Packet packet;
  packet.source=44; packet.messageId=333;
  scheduleGroupAck(packet,true);
  Packet ack; ack.type=PACKET_TYPE_ACK; ack.destination=44; ack.source=45;
  ack.messageId=333; ack.previousHop=45;
  handleIncoming(ack); assert(groupAckJobs[0].active);
  ack.body="F1"; handleIncoming(ack); assert(!groupAckJobs[0].active);
  nowMs+=GROUP_ACK_DELAY_MAX_MS;
  scheduleGroupAck(packet,true);
  assert(groupAckJobs[0].active);
}

int main() {
  localNodeId=2;
  loadStoredMessages();
  encodingTests(); timingTests(); bleTests(); assemblyTests(); deliveryTests(); routeTests(); groupTests();
  free(hopChannels);
  puts("Firmware regression tests passed");
}

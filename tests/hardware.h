// Host-only doubles for firmware state-machine tests. No RF, flash or crypto
// is emulated at the physical level. The crypto adapter preserves byte lengths.
#pragma once
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <map>
#include <string>
#include <vector>
using std::min;
using std::max;

struct String : std::string {
  using std::string::string;
  using std::string::operator=;
  String(const std::string &s) : std::string(s) {}
  template<class N, class = std::enable_if_t<std::is_arithmetic_v<N>>>
  explicit String(N n) : std::string(std::to_string(n)) {}
  String(float f, int) : std::string(std::to_string(f)) {}
  String substring(size_t i, size_t j = npos) const { return i >= size() ? "" : substr(i, j-i); }
  bool startsWith(const String &s) const { return find(s) == 0; }
  bool endsWith(const String &s) const { return size() >= s.size() && substr(size()-s.size()) == s; }
  int indexOf(const String &s, unsigned i = 0) const { return int(find(s,i)); }
  int indexOf(char c) const { return int(find(c)); }
  void remove(size_t i) { erase(i); }
  void replace(const String &s, const String &v) {
    while (find(s) != npos) std::string::replace(find(s),s.size(),v);
  }
  void trim() { erase(0,find_first_not_of(" \t\n\r")); erase(find_last_not_of(" \t\n\r")+1); }
  void toLowerCase() { for (auto &c : *this) c = tolower((unsigned char)c); }
  float toFloat() const { return atof(c_str()); }
  int toInt() const { return atoi(c_str()); }
  bool reserve(size_t n) { std::string::reserve(n); return true; }
  bool concat(const String &s) { append(s); return true; }
  bool concat(const char *s, size_t n) { append(s,n); return true; }
};

// Use deterministic clocks and explicit completion events.
uint32_t nowMs = 10000;
uint32_t millis() { return nowMs; }
void delay(unsigned n) { nowMs += n; }
uint32_t esp_random() { static uint32_t id = 100; return ++id; }
void esp_fill_random(void *out, size_t n) { memset(out, 42, n); }
void randomSeed(unsigned) {}
long random(long a, long) { return a; }
bool isPrintable(char c) { return isprint((unsigned char)c); }
int analogRead(int) { return 0; }
void pinMode(int,int) {}
void digitalWrite(int,int) {}
#ifndef __APPLE__
size_t strlcpy(char *d,const char *s,size_t n) { return snprintf(d,n,"%s",s); }
#endif
enum { WHITE=1, BLACK=0, SSD1306_WHITE=1, SSD1306_BLACK=0, SSD1306_SWITCHCAPVCC,
       Vext, OUTPUT, LOW, HIGH, SDA_OLED, SCL_OLED, RST_OLED, SS, DIO0, RST_LoRa,
       BUSY_LoRa, SCK, MISO, MOSI, RADIOLIB_ERR_NONE=0, RADIOLIB_CHANNEL_FREE,
       RADIOLIB_PREAMBLE_DETECTED, RADIOLIB_LORA_DETECTED };
struct Device {
  template<class... Args> Device(Args...) {}
  template<class... Args> bool begin(Args...) { return true; }
  void setRotation(int) {} void display() {} void fillScreen(int) {} void setTextSize(int) {}
  void setTextColor(int,int=0) {} void setCursor(int,int) {}
  void fillRect(int,int,int,int,int) {} void drawFastHLine(int,int,int,int) {}
  void drawFastVLine(int,int,int,int) {} void drawCircle(int,int,int,int) {}
  void drawLine(int,int,int,int,int) {} void fillRoundRect(int,int,int,int,int,int) {}
  void drawRoundRect(int,int,int,int,int,int) {}
  template<class T> void print(T) {} void println(String) {}
  operator bool() const { return true; }
  int available() { return 0; } int read() { return 0; }
  unsigned getFreeHeap() { return 100000; }
  uint64_t getEfuseMac() { return 1; }
} ESP, Wire, Serial, Serial0, SPI;
using Adafruit_SSD1306 = Device;
using Module = Device;

struct SX1262 {
  SX1262(Module *) {}
  bool failInit=false, failTune=false;
  float frequency=0;
  template<class... Args> int begin(Args...) { return failInit ? -1 : 0; }
  int setFrequency(float f) { if (failTune) return -1; frequency=f; return 0; }
  void setDio1Action(void(*)()) {}
  int setCRC(bool) { return 0; }
  uint32_t getTimeOnAir(size_t n) { return n*5000; }
  int scanChannel() { return RADIOLIB_CHANNEL_FREE; }
  int startReceive() { return 0; } int startTransmit(const uint8_t*,size_t) { return 0; }
  int finishTransmit() { return 0; } int readData(uint8_t*,size_t) { return 0; }
  int getPacketLength() { return 0; } int getRSSI() { return 0; }
};

// Key/value storage survives simulated reboots. Tests may fail writes.
struct Preferences {
  std::map<String,String> data;
  bool fail=false;
  bool begin(const char*,bool) { return true; }
  void end() {}
  bool isKey(String key) { return data.count(key); }
  String getString(String k,String d) { return isKey(k) ? data[k] : d; }
  uint32_t getUInt(String k,uint32_t d) { return isKey(k) ? data[k].toInt() : d; }
  uint8_t getUChar(String k,uint8_t d) { return getUInt(k,d); }
  char getChar(String,char d) { return d; }
  float getFloat(String,float d) { return d; }
  void putString(String k,String v) { data[k]=v; }
  void putUInt(String k,uint32_t v) { data[k]=String(v); }
  void putUChar(String k,uint8_t v) { putUInt(k,v); }
  void putChar(String,char) {} void putFloat(String,float) {}
  size_t getBytesLength(String k) { return data[k].size(); }
  size_t getBytes(String k,void *out,size_t n) { memcpy(out,data[k].data(),n); return n; }
  size_t putBytes(String k,const void *v,size_t n) {
    if (fail) return 0;
    data[k]=String((const char*)v,n); return n;
  }
};

using mbedtls_aes_context = int;
using mbedtls_sha256_context = int;
void mbedtls_sha256_init(int*) {} void mbedtls_sha256_free(int*) {}
void mbedtls_sha256_starts_ret(int*,int) {}
void mbedtls_sha256_update_ret(int*,const uint8_t*,size_t) {}
void mbedtls_sha256_finish_ret(int*,uint8_t *key) { memset(key,1,32); }
void mbedtls_aes_init(int*) {} void mbedtls_aes_free(int*) {}
int mbedtls_aes_setkey_enc(int*,const uint8_t*,int) { return 0; }
int mbedtls_aes_crypt_ctr(int*,size_t n,size_t*,uint8_t*,uint8_t*,const uint8_t *p,uint8_t *q) {
  memmove(q,p,n); return 0;
}

#define IRAM_ATTR
using portMUX_TYPE=int;
constexpr int portMUX_INITIALIZER_UNLOCKED=0, pdTRUE=1, pdPASS=1, portMAX_DELAY=-1;
void portENTER_CRITICAL(int*) {} void portEXIT_CRITICAL(int*) {}
void vTaskDelay(int) {} int pdMS_TO_TICKS(int n) { return n; }
using QueueHandle_t=int;
int xQueueCreate(int,int) { return 1; }
int xQueueSend(int,const void*,int) { return 1; }
int xQueueReceive(int,void*,int) { return 0; }
void xQueueOverwrite(int,const void*) {}
int xTaskCreatePinnedToCore(void(*)(void*),const char*,int,void*,int,void*,int) { return 1; }

// NimBLE records advertisements and client lifecycle without running a worker.
using NimBLEUUID=String;
namespace NIMBLE_PROPERTY { enum {WRITE=1, WRITE_NR=2}; }
struct NimBLEAddress {
  std::string value;
  NimBLEAddress(std::string s="",int=0):value(s){}
  std::string toString() const { return value; }
  int getType() const { return 0; }
};
struct NimBLEConnInfo { NimBLEAddress getAddress() { return {}; } };
struct NimBLECharacteristic;
struct NimBLECharacteristicCallbacks { virtual void onWrite(NimBLECharacteristic*,NimBLEConnInfo&)=0; };
struct NimBLECharacteristic {
  bool failWrite=false;
  std::string getValue() { return ""; }
  void setCallbacks(NimBLECharacteristicCallbacks*) {}
  bool writeValue(const uint8_t*,size_t,bool response) { return response && !failWrite; }
} characteristic;
struct Service {
  NimBLECharacteristic *createCharacteristic(String,int) { return &characteristic; }
  NimBLECharacteristic *getCharacteristic(String) { return &characteristic; }
} service;
struct NimBLEServer {
  void advertiseOnDisconnect(bool) {}
  Service *createService(String) { return &service; }
  bool start() { return true; }
} server;
struct NimBLEClient {
  bool connected=false, failConnect=false;
  String peer;
  void setConnectTimeout(int) {}
  bool connect(NimBLEAddress addr,bool refresh,bool,bool) {
    assert(refresh && !connected); peer=addr.value; return connected=!failConnect;
  }
  Service *getService(String) { return &service; }
  bool isConnected() { return connected; }
  void disconnect() { connected=false; }
} client;
struct NimBLEAdvertisementData {
  std::string payload;
  bool setFlags(int) { return true; }
  bool setManufacturerData(const uint8_t *p,size_t n) { payload.assign((const char*)p,n); return n+5<=31; }
} advData;
struct Advertising {
  bool stop() { return true; } bool start() { return true; }
  bool setAdvertisementData(NimBLEAdvertisementData v) { advData=v; return true; }
} advertising;
struct ScanResult {
  int getCount() const { return 0; }
  const ScanResult *getDevice(int) const { return this; }
  int getManufacturerDataCount() const { return 0; }
  std::string getManufacturerData(int) const { return ""; }
  NimBLEAddress getAddress() const { return {}; }
  int getAddressType() const { return 0; } int getRSSI() const { return 0; }
};
struct NimBLEScan {
  bool start(int,bool,bool) { return true; }
  bool isScanning() { return false; }
  void setActiveScan(bool) {} void setInterval(int) {} void setWindow(int) {}
  ScanResult getResults() { return {}; } void clearResults() {}
} scanner;
namespace NimBLEDevice {
  int allocations=0;
  unsigned getCreatedClientCount() { return allocations; }
  bool init(String) { return true; } bool setMTU(int) { return true; }
  NimBLEClient *createClient() { ++allocations; return &client; }
  NimBLEClient *getDisconnectedClient() { return client.connected ? nullptr : &client; }
  NimBLEServer *createServer() { return &server; }
  NimBLEScan *getScan() { return &scanner; }
  Advertising *getAdvertising() { return &advertising; }
}
int constrain(int x,int low,int high) { return std::clamp(x,low,high); }

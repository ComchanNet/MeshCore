// Atalaya's MQTT brokers in the device's own slots.
#define WITH_MQTT_BRIDGE 1
#define PROGMEM
#include <gtest/gtest.h>
#include <string>
#include "helpers/atalaya/AtalayaBrokerSlots.h"

using namespace atalaya;

static std::string id(int i) { char s[kUuidSize]; snprintf(s, sizeof(s), "%08x-3f55-4b3e-9d0c-6a1f5f0f7b11", i); return s; }
static std::string broker(int i, const std::string& url, const std::string& auth = "{\"kind\":\"none\"}") {
  return "{\"brokerId\":\"" + id(i) + "\",\"url\":\"" + url + "\",\"auth\":" + auth + "}";
}
static std::string token(const std::string& audience) { return "{\"kind\":\"token\",\"audience\":\"" + audience + "\"}"; }

struct Device {
  MQTTPrefs prefs;
  SlotOwners owners;
  BrokerPlan plan;
  BrokerSet want;
  int slots = 6, active = 5;
  Device() {
    memset((void*)&prefs, 0, sizeof(prefs));
    memset(&owners, 0, sizeof(owners));
    for (int i = 0; i < 6; i++) clearSlot(prefs, i);
    strcpy(prefs.mqtt_iata, "SEA");
  }
  void sync(const std::string& brokers, const char* region = "AUS") {
    JsonDocument doc;
    ASSERT_EQ(deserializeJson(doc, std::string("{\"region\":\"") + region + "\",\"brokers\":[" + brokers + "]}"), DeserializationError::Ok);
    readBrokers(doc.as<JsonObjectConst>(), want);
    planBrokers(want, slots, active, prefs, owners, plan);
  }
  void preset(int i, const char* name) { strcpy(prefs.mqtt_slot_preset[i], name); }
};

TEST(Brokers, ComparesAddresses) {
  auto canonical = [](const char* url, int port = 0) { char s[160]; canonicalUrl(url, port, s, sizeof(s)); return std::string(s); };
  EXPECT_EQ(canonical("WSS://Mqtt.Example.org/"), "wss://mqtt.example.org:443");
  EXPECT_EQ(canonical("wss://mqtt.example.org:443"), "wss://mqtt.example.org:443");
  EXPECT_EQ(canonical("wss://mqtt.example.org/Mqtt"), "wss://mqtt.example.org:443/Mqtt");
  EXPECT_EQ(canonical("mqtt://[::1]"), "mqtt://[::1]:1883");
  EXPECT_EQ(canonical("mqtts://[::1]:99"), "mqtts://[::1]:99");
  EXPECT_EQ(canonical("mqtt.example.org", 8883), "mqtts://mqtt.example.org:8883");
  EXPECT_EQ(canonical("ws://h", 8080), "ws://h:8080");
}

TEST(Brokers, FillsEmptySlotsBesideTheOwners) {
  Device d;
  d.preset(0, "analyzer-us");
  d.sync(broker(1, "mqtts://a.example:8883", "{\"kind\":\"password\",\"username\":\"u\",\"password\":\"p\"}") + "," +
         broker(2, "wss://mqtt.meshmapper.net/mqtt", token("mqtt.meshmapper.net")) + "," +
         broker(3, "wss://other.example/mqtt", token("other")));
  EXPECT_EQ(d.plan.changed, 0b1110);
  EXPECT_STREQ(d.prefs.mqtt_slot_preset[0], "analyzer-us");
  EXPECT_STREQ(d.prefs.mqtt_slot_preset[1], "custom");
  EXPECT_STREQ(d.prefs.mqtt_slot_host[1], "mqtts://a.example:8883");
  EXPECT_STREQ(d.prefs.mqtt_slot_username[1], "u");
  EXPECT_STREQ(d.prefs.mqtt_slot_password[1], "p");
  EXPECT_STREQ(d.prefs.mqtt_slot_iata[1], "AUS");
  EXPECT_STREQ(d.prefs.mqtt_slot_preset[2], "meshmapper");   // with its own certificate
  EXPECT_STREQ(d.prefs.mqtt_slot_host[2], "");
  EXPECT_STREQ(d.prefs.mqtt_slot_audience[3], "other");
  EXPECT_STREQ(d.prefs.mqtt_iata, "SEA");
  for (int b = 0; b < 3; b++) { EXPECT_EQ(d.plan.slot[b], b + 1); EXPECT_EQ(d.plan.error[b], nullptr); }

  // The same again, in another order: nothing to write.
  d.sync(broker(3, "wss://other.example/mqtt", token("other")) + "," +
         broker(2, "wss://mqtt.meshmapper.net/mqtt", token("mqtt.meshmapper.net")) + "," +
         broker(1, "mqtts://a.example:8883", "{\"kind\":\"password\",\"username\":\"u\",\"password\":\"p\"}"));
  EXPECT_EQ(d.plan.changed, 0);
  EXPECT_EQ(d.plan.slot[0], 3);

  // Only what differs, and what is no longer wanted.
  d.sync(broker(3, "wss://other.example/mqtt", token("changed")));
  EXPECT_EQ(d.plan.changed, 0b1110);
  EXPECT_STREQ(d.prefs.mqtt_slot_audience[3], "changed");
  EXPECT_TRUE(slotEmpty(d.prefs, 1));
  EXPECT_STREQ(d.prefs.mqtt_slot_password[1], "");
  d.sync("");
  EXPECT_EQ(d.plan.changed, 0b1000);
  EXPECT_STREQ(d.prefs.mqtt_slot_preset[0], "analyzer-us");
  for (auto& s : d.owners.slot) EXPECT_STREQ(s.broker, "");
}

TEST(Brokers, LeavesASlotItsOwnerChanged) {
  Device d;
  d.sync(broker(1, "ws://a.example"));
  d.prefs.mqtt_slot_packet_filter[0] = 0x10;   // the filter is the owner's to choose
  d.sync(broker(1, "ws://b.example"));
  EXPECT_STREQ(d.prefs.mqtt_slot_host[0], "ws://b.example");
  EXPECT_EQ(d.prefs.mqtt_slot_packet_filter[0], 0x10);
  strcpy(d.prefs.mqtt_slot_host[0], "ws://mine.example");
  d.sync(broker(1, "ws://b.example"));
  EXPECT_STREQ(d.prefs.mqtt_slot_host[0], "ws://mine.example");
  EXPECT_EQ(d.plan.slot[0], 1);
  d.sync("");
  EXPECT_STREQ(d.prefs.mqtt_slot_host[0], "ws://mine.example");
  EXPECT_TRUE(slotEmpty(d.prefs, 1));
}

TEST(Brokers, DoesNotPublishTwiceToOneTheOwnerSetUp) {
  Device d;
  d.preset(4, "analyzer-eu");
  d.sync(broker(1, "wss://mqtt-eu-v1.letsmesh.net/mqtt", token("mqtt-eu-v1.letsmesh.net")));
  EXPECT_EQ(d.plan.changed, 0);
  EXPECT_EQ(d.plan.slot[0], 4);
  // Set up by hand after Atalaya had put it into a slot: Atalaya's goes.
  Device e;
  e.sync(broker(1, "ws://a.example"));
  e.preset(3, "custom");
  strcpy(e.prefs.mqtt_slot_host[3], "a.example");
  e.prefs.mqtt_slot_port[3] = 80;
  e.sync(broker(1, "ws://a.example"));
  EXPECT_EQ(e.plan.changed, 0);   // a bare host is mqtt://, another address
  strcpy(e.prefs.mqtt_slot_host[3], "ws://A.example/");
  e.sync(broker(1, "ws://a.example"));
  EXPECT_EQ(e.plan.changed, 0b0001);
  EXPECT_EQ(e.plan.slot[0], 3);
}

TEST(Brokers, SaysWhyOneFindsNoPlace) {
  Device d;
  d.active = 2;
  d.preset(5, "analyzer-us");
  const std::string longer(60, 'x');
  d.sync(broker(1, "ws://" + longer) + "," + broker(2, "ws://b") + "," + broker(3, "ws://c") + "," +
         broker(4, "ws://d", "{\"kind\":\"token\"}") + "," + broker(5, "ws://e", "{\"kind\":\"password\",\"username\":\"u\",\"password\":\"" + longer + longer + "\"}") +
         "," + broker(6, "ws://f", "{\"kind\":\"magic\"}"));
  EXPECT_STREQ(d.plan.error[0], "The address is too long for this device.");
  EXPECT_EQ(d.plan.error[1], nullptr);
  EXPECT_STREQ(d.plan.error[2], "All of this device's MQTT slots are in use.");
  EXPECT_STREQ(d.plan.error[3], "This device needs the token's audience.");
  EXPECT_STREQ(d.plan.error[4], "The password is too long for this device.");
  EXPECT_NE(d.plan.error[5], nullptr);
  EXPECT_EQ(d.plan.changed, 0b0001);
  d.sync(broker(2, "ws://b"), "TEST");
  EXPECT_NE(d.plan.error[0], nullptr);
  EXPECT_TRUE(slotEmpty(d.prefs, 0));
}

TEST(Brokers, ReportsAsTheProtocolAsks) {
  BrokerReport r;
  r.count = 1;
  strcpy(r.entry[0].id, id(1).c_str());
  r.entry[0].state = BrokerReport::Error;
  strcpy(r.entry[0].error, "no");
  r.entry[0].published = 7;
  JsonDocument doc;
  writeBrokerReport(doc.to<JsonArray>(), r);
  std::string s;
  serializeJson(doc, s);
  EXPECT_EQ(s, "[{\"brokerId\":\"" + id(1) + "\",\"state\":\"error\",\"error\":\"no\",\"published\":7}]");
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

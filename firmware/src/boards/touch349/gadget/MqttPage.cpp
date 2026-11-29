#ifdef BOARD_TOUCH349

#include "MqttPage.h"
#include <WiFi.h>
#include <PubSubClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include "Settings.h"
#include "Vfd.h"
#include "Theme.h"
#include "../../../core/net.h"

using namespace vfd;

static constexpr int MAX_TILES = 6;
static constexpr uint32_t RECONNECT_MS = 5000;

static WiFiClient s_net_client;
static PubSubClient s_mqtt(s_net_client);
static MqttTile s_tiles[MAX_TILES];
static int s_tile_count = 0;
static int s_scroll_offset = 0;
static uint32_t s_last_attempt_ms = 0;
static String s_client_id;
static String s_host, s_user, s_pass;
static uint16_t s_port = 1883;
static QueueHandle_t s_connect_requests = nullptr;
static QueueHandle_t s_connect_results = nullptr;
static volatile bool s_connecting = false;
static bool s_connect_worker_ready = false;
static bool s_config_pending = false;
static bool s_reconnect_pending = false;
static bool s_was_connected = false;

static String sanitizeValue(const uint8_t *payload, unsigned int len)
{
  String out;
  out.reserve(min<unsigned int>(len, 32));
  for (unsigned int i = 0; i < len && out.length() < 32; i++) {
    char c = (char)payload[i];
    if (c == '\r' || c == '\n') break;
    if (c >= 32 && c < 127) out += c;
  }
  out.trim();
  return out.length() ? out : String("--");
}

static void onMqttMessage(char *topic, uint8_t *payload, unsigned int length)
{
  String val = sanitizeValue(payload, length);
  Serial.printf("mqtt: received %s = %s\n", topic, val.c_str());
  for (int i = 0; i < s_tile_count; i++) {
    if (s_tiles[i].topic == topic) {
      s_tiles[i].value = val;
      s_tiles[i].updated_ms = millis();
      s_tiles[i].has_value = true;
    }
  }
}

static void disconnectMqtt()
{
  if (s_connecting) {
    s_reconnect_pending = true;
    return;
  }
  if (s_mqtt.connected()) {
    Serial.printf("mqtt: disconnecting from %s:%u\n",
                  s_host.c_str(), (unsigned)s_port);
    s_mqtt.disconnect();
  }
  s_was_connected = false;
}

static void subscribeAll()
{
  for (int i = 0; i < s_tile_count; i++) {
    if (s_tiles[i].topic.length()) {
      s_mqtt.subscribe(s_tiles[i].topic.c_str());
    }
  }
}

static void applyConfigNow()
{
  disconnectMqtt();

  s_tile_count = min(settings::mqttTopicCount(), MAX_TILES);
  for (int i = 0; i < s_tile_count; i++) {
    const auto &cfg = settings::mqttTopic(i);
    bool same_topic = (s_tiles[i].topic == cfg.topic) && (s_tiles[i].label == cfg.label);
    s_tiles[i].label = cfg.label;
    s_tiles[i].topic = cfg.topic;
    if (!same_topic) {
      s_tiles[i].value = "";
      s_tiles[i].has_value = false;
      s_tiles[i].updated_ms = 0;
    }
  }
  s_scroll_offset = 0;

  s_host = settings::mqttHost();
  s_port = settings::mqttPort();
  s_user = settings::mqttUser();
  s_pass = settings::mqttPass();
  if (s_host.length() && s_port > 0) {
    s_mqtt.setServer(s_host.c_str(), s_port);
    s_mqtt.setCallback(onMqttMessage);
    s_mqtt.setBufferSize(512);
    s_mqtt.setSocketTimeout(1);
    s_net_client.setConnectionTimeout(1000);
  }
  s_last_attempt_ms = 0;
  s_config_pending = false;
}

void MqttPage_ApplyConfig()
{
  s_config_pending = true;
}

static void mqttConnectionTask(void *)
{
  bool request;
  for (;;) {
    if (xQueueReceive(s_connect_requests, &request, portMAX_DELAY) != pdTRUE || !request) continue;
    bool ok = s_user.length()
                ? s_mqtt.connect(s_client_id.c_str(), s_user.c_str(), s_pass.c_str())
                : s_mqtt.connect(s_client_id.c_str());
    xQueueSend(s_connect_results, &ok, portMAX_DELAY);
    s_connecting = false;
  }
}

void MqttPage_Begin()
{
  uint64_t chip = ESP.getEfuseMac();
  char buf[32];
  snprintf(buf, sizeof(buf), "phosphor-%04x%08x",
           (unsigned)(uint16_t)(chip >> 32), (unsigned)(uint32_t)chip);
  s_client_id = buf;
  s_connect_requests = xQueueCreate(1, sizeof(bool));
  s_connect_results = xQueueCreate(1, sizeof(bool));
  if (!s_connect_requests || !s_connect_results) {
    Serial.println("mqtt: could not create connection queues");
  } else if (xTaskCreatePinnedToCore(mqttConnectionTask, "mqtt_connect", 6144, nullptr, 1, nullptr, 0) != pdPASS) {
    Serial.println("mqtt: could not start connection task");
  } else {
    s_connect_worker_ready = true;
  }
  MqttPage_ApplyConfig();
}

static void startMqttConnect()
{
  if (!s_connect_worker_ready || !s_connect_requests) {
    return;
  }
  bool request = true;
  s_connecting = true;
  if (xQueueSend(s_connect_requests, &request, 0) != pdTRUE) {
    s_connecting = false;
    Serial.println("mqtt: connection request queue is full");
  }
}

static void ensureConnected()
{
  if (s_connecting) return;

  bool connected;
  if (s_connect_results && xQueueReceive(s_connect_results, &connected, 0) == pdTRUE) {
    s_was_connected = connected;
    if (connected) {
      Serial.printf("mqtt: connected to %s:%u\n", s_host.c_str(), (unsigned)s_port);
      subscribeAll();
    } else {
      Serial.printf("mqtt: connection failed (state %d)\n", s_mqtt.state());
    }
  }

  if (s_config_pending) applyConfigNow();
  if (s_reconnect_pending) {
    s_reconnect_pending = false;
    disconnectMqtt();
    s_last_attempt_ms = 0;
  }

  if (!Net_Connected() || !s_host.length() || !s_port) return;

  if (s_mqtt.connected()) {
    s_was_connected = true;
    s_mqtt.loop();
    return;
  }
  if (s_was_connected) {
    Serial.printf("mqtt: disconnected from %s:%u\n",
                  s_host.c_str(), (unsigned)s_port);
    s_was_connected = false;
  }

  uint32_t now = millis();
  if (s_last_attempt_ms && now - s_last_attempt_ms < RECONNECT_MS) return;
  s_last_attempt_ms = now;

  Serial.printf("mqtt: connecting to %s:%u\n", s_host.c_str(), (unsigned)s_port);
  startMqttConnect();
}

void MqttPage_Tick()
{
  ensureConnected();
}

bool MqttPage_Connected()
{
  return s_was_connected;
}

int MqttPage_TileCount()
{
  return s_tile_count;
}

const MqttTile &MqttPage_Tile(int i)
{
  static MqttTile empty;
  if (i < 0 || i >= s_tile_count) return empty;
  return s_tiles[i];
}

void MqttPage_Tap(int x, int y)
{
  (void)x;
  (void)y;
  if (s_tile_count > 3) {
    s_scroll_offset = (s_scroll_offset + 3) % s_tile_count;
  }
}

void MqttPage_Hold()
{
  s_last_attempt_ms = 0;
  s_reconnect_pending = true;
}

void MqttPage_Draw()
{
  clear();

  // Top bar: title + broker status + broker host
  text("MQTT", 18, 12, 3, 2, LIT_INK);
  bool conn = MqttPage_Connected();
  const char *st = !Net_Connected()
                     ? L("NO WIFI", "WIFI YOK")
                     : (conn ? L("LIVE", "BAĞLI") : L("RETRY", "BEKLİYOR"));
  text(st, 125, 14, 2, conn ? LIT_INK : HOT_INK);

  String host_info = settings::mqttHost();
  if (host_info.length()) {
    host_info += ":" + String(settings::mqttPort());
    text(host_info.c_str(), 230, 14, 2, DIM_INK);
  }
  rect(18, 34, 604, 1, GHOST);

  if (s_tile_count == 0) {
    text(L("NO MQTT TOPICS CONFIGURED", "MQTT KONUSU AYARLANMAMIŞ"), 18, 66, 2, DIM_INK);
    text(L("OPEN /settings IN BROWSER TO ADD TOPICS", "KONU EKLEMEK İÇİN /settings SAYFASINI AÇ"), 18, 94, 2, GHOST_INK);
    return;
  }

  // Up to 3 metric cards across the 640x172 strip
  int shown = min(3, s_tile_count - s_scroll_offset);
  if (shown <= 0) {
    s_scroll_offset = 0;
    shown = min(3, s_tile_count);
  }

  const int gap = 12;
  const int card_w = (604 - gap * (shown - 1)) / shown;
  const int card_y = 44;
  const int card_h = 98;

  for (int i = 0; i < shown; i++) {
    const MqttTile &t = s_tiles[s_scroll_offset + i];
    int x = 18 + i * (card_w + gap);
    bool stale = t.has_value && (millis() - t.updated_ms > 120000UL);

    frame(x, card_y, card_w, card_h, t.has_value ? DIM : GHOST);
    text(t.label.c_str(), x + 10, card_y + 8, 2, DIM_INK);

    String val = t.has_value ? t.value : String("--");
    int scale = val.length() <= 7 ? 3 : 2;
    text(val.c_str(), x + 10, card_y + 36, scale, 2, t.has_value ? (stale ? DIM_INK : LIT_INK) : GHOST_INK);

    String age = L("waiting", "bekleniyor");
    if (t.has_value) {
      uint32_t sec = (millis() - t.updated_ms) / 1000;
      age = String(sec) + "s";
    }
    text(age.c_str(), x + 10, card_y + card_h - 20, 2, GHOST_INK);
  }

  // Footer hint
  const char *foot = s_tile_count > 3
                       ? L("TAP: NEXT TILES · HOLD: RECONNECT", "DOKUN: DİĞER KARTLAR · BASILI TUT: YENİDEN BAĞLAN")
                       : L("HOLD: RECONNECT BROKER", "BASILI TUT: BROKERA YENİDEN BAĞLAN");
  text(foot, 18, 150, 2, GHOST_INK);
}

String MqttPage_StatusJson()
{
  String json = "{\"mqtt_connected\":";
  json += MqttPage_Connected() ? "true" : "false";
  json += ",\"mqtt_topics\":[";
  for (int i = 0; i < s_tile_count; i++) {
    if (i) json += ",";
    String v = s_tiles[i].value;
    v.replace("\\", "");
    v.replace("\"", "'");
    json += "{\"label\":\"" + s_tiles[i].label + "\",\"topic\":\"" + s_tiles[i].topic + "\",\"value\":\"" + v + "\"}";
  }
  json += "]}";
  return json;
}

#endif
#ifdef BOARD_TOUCH349

#include "SlimProto.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include "Radio.h"
#include "Settings.h"

static constexpr uint16_t SLIMPROTO_PORT = 3483;
static constexpr size_t MAX_PACKET_SIZE = 2048;
static constexpr size_t MAX_PLAYLIST_TRACKS = 48;
static constexpr size_t STAT_PAYLOAD_SIZE = 53;
static constexpr size_t HELO_FIXED_SIZE = 36;

enum class CommandType : uint8_t { PlayTrack, PlayPlaylistIndex, Pause, Resume, Stop, Next, Previous };

struct PlayerCommand {
  CommandType type;
  char track_id[32];
  uint32_t playlist_index;
};

static QueueHandle_t command_queue = nullptr;
static TaskHandle_t client_task_handle = nullptr;
static volatile bool enabled = false;
static volatile bool connected = false;
static uint8_t packet_buffer[MAX_PACKET_SIZE];
static uint8_t packet_header[2];
static size_t packet_header_size = 0;
static size_t packet_size = 0;
static size_t packet_received = 0;
static bool remote_track_active = false;
static bool stream_connected_reported = false;
static volatile bool track_ended_pending = false;
static RadioState last_radio_state = RadioState::Off;
static uint32_t last_status_ms = 0;
static uint32_t next_status_poll_ms = 0;
static bool status_poll_failed = false;
static uint32_t playback_elapsed_ms = 0;
static uint32_t playback_started_ms = 0;
static bool playback_clock_running = false;
static portMUX_TYPE player_status_mux = portMUX_INITIALIZER_UNLOCKED;
static SlimProtoPlayerStatus player_status = {};
static bool player_status_valid = false;
static SlimProtoPlaylistTrack *playlist_cache = nullptr;
static SemaphoreHandle_t playlist_mutex = nullptr;
static bool playlist_cache_valid = false;
static uint32_t playlist_cache_count = 0;
static uint32_t playlist_total_count = 0;
static int32_t playlist_current_index = -1;
static uint32_t playlist_revision = 0;
static double playlist_timestamp = -1.0;
static char player_name[64] = "Phosphor";

static void put32(uint8_t *out, uint32_t value)
{
  out[0] = (uint8_t)(value >> 24);
  out[1] = (uint8_t)(value >> 16);
  out[2] = (uint8_t)(value >> 8);
  out[3] = (uint8_t)value;
}

static uint32_t get32(const uint8_t *in)
{
  return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8) | in[3];
}

static uint32_t currentPlaybackMs()
{
  return playback_elapsed_ms + (playback_clock_running ? millis() - playback_started_ms : 0);
}

static void startPlaybackClock()
{
  if (!playback_clock_running) {
    playback_started_ms = millis();
    playback_clock_running = true;
  }
}

static void pausePlaybackClock()
{
  if (playback_clock_running) {
    playback_elapsed_ms += millis() - playback_started_ms;
    playback_clock_running = false;
  }
}

static void resetPlaybackClock()
{
  playback_elapsed_ms = 0;
  playback_started_ms = 0;
  playback_clock_running = false;
}

static String configuredHost()
{
  String host = settings::lyrionHost();
  host.trim();
  if (host.startsWith("http://")) host.remove(0, 7);
  else if (host.startsWith("https://")) host.remove(0, 8);
  int end = host.indexOf('/');
  if (end >= 0) host.remove(end);
  int colon = host.indexOf(':');
  if (colon >= 0) host.remove(colon);
  return host;
}

static String apiUrl()
{
  String host = settings::lyrionHost();
  host.trim();
  String base = host.startsWith("http://") || host.startsWith("https://") ? host : "http://" + host;
  int path = base.indexOf('/', base.indexOf("://") + 3);
  if (path >= 0) base.remove(path);
  if (base.indexOf(':', base.indexOf("://") + 3) < 0) base += ":" + String(settings::lyrionPort());
  return base + "/jsonrpc.js";
}

static String lyrionPlayerId()
{
  String player_id = WiFi.macAddress();
  player_id.toLowerCase();
  return player_id;
}

static bool sendMessage(WiFiClient &client, const char *opcode, const uint8_t *payload, size_t length)
{
  uint8_t header[8];
  memcpy(header, opcode, 4);
  put32(header + 4, (uint32_t)length);
  if (client.write(header, sizeof(header)) != sizeof(header)) return false;
  return !length || client.write(payload, length) == length;
}

static bool sendHello(WiFiClient &client)
{
  static const char capabilities[] =
    "Model=Phosphor,AccuratePlayPoints=1,HasDigitalOut=1,HasPolarityInversion=1,"
    "Firmware=1.0,ModelName=Phosphor,MaxSampleRate=48000,mp3,aac,pcm,wav";
  uint8_t payload[HELO_FIXED_SIZE + sizeof(capabilities) - 1] = {};
  payload[0] = 12;
  const char *hostname = WiFi.getHostname();
  strlcpy(player_name, hostname && hostname[0] ? hostname : "Phosphor", sizeof(player_name));
  uint8_t mac[6] = {};
  String address = WiFi.macAddress();
  unsigned values[6] = {};
  if (sscanf(address.c_str(), "%x:%x:%x:%x:%x:%x",
             &values[0], &values[1], &values[2], &values[3], &values[4], &values[5]) == 6) {
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)values[i];
  }
  memcpy(payload + 2, mac, sizeof(mac));
  payload[34] = 'e';
  payload[35] = 'n';
  memcpy(payload + HELO_FIXED_SIZE, capabilities, sizeof(capabilities) - 1);
  return sendMessage(client, "HELO", payload, sizeof(payload));
}

static bool sendStatus(WiFiClient &client, const char *event)
{
  uint8_t payload[STAT_PAYLOAD_SIZE] = {};
  uint32_t elapsed = currentPlaybackMs();
  memcpy(payload, event, 4);
  payload[23] = 0xFF;
  payload[24] = 0xFF;
  put32(payload + 25, millis());
  put32(payload + 37, elapsed / 1000);
  put32(payload + 43, elapsed);
  return sendMessage(client, "STAT", payload, sizeof(payload));
}

static bool sendPlayerName(WiFiClient &client, const char *name)
{
  uint8_t payload[66] = {};
  payload[0] = 0;
  size_t name_length = strnlen(name, sizeof(payload) - 2);
  memcpy(payload + 1, name, name_length);
  return sendMessage(client, "SETD", payload, name_length + 2);
}

static bool queueCommand(CommandType type, const char *track_id = nullptr, uint32_t playlist_index = 0)
{
  if (!enabled || !command_queue) return false;
  PlayerCommand command = {};
  command.type = type;
  command.playlist_index = playlist_index;
  if (track_id) {
    size_t length = strnlen(track_id, sizeof(command.track_id));
    if (!length || length >= sizeof(command.track_id)) return false;
    for (size_t i = 0; i < length; i++) {
      if (track_id[i] < '0' || track_id[i] > '9') return false;
    }
    memcpy(command.track_id, track_id, length);
  }
  return xQueueSend(command_queue, &command, 0) == pdTRUE;
}

static bool postCommand(const PlayerCommand &command)
{
  const char *cli = nullptr;
  char request[256];
  String player_id = lyrionPlayerId();
  if (command.type == CommandType::PlayTrack) {
    snprintf(request, sizeof(request),
             "{\"id\":1,\"method\":\"slim.request\",\"params\":[\"%s\","
             "[\"playlistcontrol\",\"cmd:load\",\"track_id:%s\"]]}",
             player_id.c_str(), command.track_id);
  } else if (command.type == CommandType::PlayPlaylistIndex) {
    snprintf(request, sizeof(request),
             "{\"id\":1,\"method\":\"slim.request\",\"params\":[\"%s\","
             "[\"playlist\",\"index\",%u]]}",
             player_id.c_str(), (unsigned)command.playlist_index);
  } else {
    switch (command.type) {
      case CommandType::Pause: cli = "[\"pause\",1]"; break;
      case CommandType::Resume: cli = "[\"pause\",0]"; break;
      case CommandType::Stop: cli = "[\"stop\"]"; break;
      case CommandType::Next: cli = "[\"playlist\",\"jump\",\"+1\"]"; break;
      case CommandType::Previous: cli = "[\"playlist\",\"jump\",\"-1\"]"; break;
      default: return false;
    }
    snprintf(request, sizeof(request),
             "{\"id\":1,\"method\":\"slim.request\",\"params\":[\"%s\",%s]}",
             player_id.c_str(), cli);
  }

  HTTPClient http;
  http.setTimeout(3000);
  String url = apiUrl();
  if (!http.begin(url)) {
    Serial.println("slimproto: could not open Lyrion API");
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  int status = http.POST((uint8_t *)request, strlen(request));
  http.end();
  if (status != HTTP_CODE_OK) {
    Serial.printf("slimproto: Lyrion command failed (%d)\n", status);
    return false;
  }
  return true;
}

static bool requestPlayerStatus(int start, int count, JsonDocument &doc, const char **error)
{
  char request[176];
  String player_id = lyrionPlayerId();
  snprintf(request, sizeof(request),
           "{\"id\":1,\"method\":\"slim.request\",\"params\":[\"%s\","
           "[\"status\",%d,%d,\"tags:ald\"]]}",
           player_id.c_str(), start, count);

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(5000);
  http.setReuse(false);
  String url = apiUrl();
  if (!http.begin(client, url)) {
    *error = "could not open Lyrion API";
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  int status = http.POST((uint8_t *)request, strlen(request));
  if (status != HTTP_CODE_OK) {
    String response = status > 0 ? http.getString() : String();
    http.end();
    response = response.substring(0, 160);
    static uint32_t last_error_log_ms = 0;
    if (!last_error_log_ms || millis() - last_error_log_ms >= 10000) {
      Serial.printf("slimproto: Lyrion status HTTP %d (%s; start=%d count=%d) request=%s%s%s\n",
                    status, HTTPClient::errorToString(status).c_str(), start, count,
                    request,
                    response.length() ? ": " : "", response.c_str());
      last_error_log_ms = millis();
    }
    *error = "Lyrion status request failed";
    return false;
  }
  String response = http.getString();
  http.end();
  DeserializationError result = deserializeJson(doc, response);
  if (result) {
    *error = "invalid Lyrion status response";
    return false;
  }
  if (doc["result"].isNull()) {
    *error = "Lyrion status response has no result";
    return false;
  }
  return true;
}

static bool pollPlayerStatus(const char **error)
{
  JsonDocument doc;
  if (!requestPlayerStatus(0, 1, doc, error)) return false;

  JsonObjectConst result = doc["result"].as<JsonObjectConst>();
  SlimProtoPlayerStatus next = {};
  strlcpy(next.mode, result["mode"] | "stop", sizeof(next.mode));
  next.playlist_tracks = result["playlist_tracks"] | 0U;
  next.volume = result["mixer volume"] | -1;
  next.playlist_index = -1;
  next.elapsed_milliseconds = (uint32_t)((result["time"] | 0.0) * 1000.0 + 0.5);

  JsonVariantConst index_value = result["playlist_cur_index"];
  if (index_value.is<const char *>()) {
    const char *index_text = index_value.as<const char *>();
    if (index_text && index_text[0]) next.playlist_index = atoi(index_text);
  } else if (index_value.is<int>()) {
    next.playlist_index = index_value.as<int>();
  }

  double next_playlist_timestamp = result["playlist_timestamp"] | 0.0;
  if (!playlist_mutex || !playlist_cache) {
    *error = "Lyrion playlist cache is unavailable";
    return false;
  }
  if (xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    *error = "Lyrion playlist cache is busy";
    return false;
  }
  bool refresh_playlist = !playlist_cache_valid ||
                          playlist_timestamp != next_playlist_timestamp ||
                          playlist_total_count != next.playlist_tracks;
  xSemaphoreGive(playlist_mutex);

  if (refresh_playlist && next.playlist_tracks) {
    doc.clear();
    if (!requestPlayerStatus(0, (int)MAX_PLAYLIST_TRACKS, doc, error)) return false;
    JsonArrayConst rows = doc["result"]["playlist_loop"].as<JsonArrayConst>();
    if (xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
      *error = "Lyrion playlist cache is busy";
      return false;
    }
    memset(playlist_cache, 0, MAX_PLAYLIST_TRACKS * sizeof(*playlist_cache));
    playlist_cache_count = 0;
    for (JsonObjectConst row : rows) {
      if (playlist_cache_count >= MAX_PLAYLIST_TRACKS) break;
      SlimProtoPlaylistTrack &track = playlist_cache[playlist_cache_count++];
      long track_id = row["id"] | -1L;
      if (track_id < 0) continue;
      snprintf(track.track_id, sizeof(track.track_id), "%ld", track_id);
      strlcpy(track.title, row["title"] | "", sizeof(track.title));
      strlcpy(track.artist, row["artist"] | "", sizeof(track.artist));
      double duration_seconds = row["duration"] | 0.0;
      track.duration_seconds = (uint32_t)duration_seconds;
      track.duration_milliseconds = (uint32_t)(duration_seconds * 1000.0 + 0.5);
    }
    playlist_cache_valid = true;
    playlist_total_count = next.playlist_tracks;
    playlist_current_index = next.playlist_index;
    playlist_timestamp = next_playlist_timestamp;
    playlist_revision++;
    xSemaphoreGive(playlist_mutex);
  } else {
    if (xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
      *error = "Lyrion playlist cache is busy";
      return false;
    }
    if (refresh_playlist) {
      memset(playlist_cache, 0, MAX_PLAYLIST_TRACKS * sizeof(*playlist_cache));
      playlist_cache_count = 0;
      playlist_cache_valid = true;
      playlist_timestamp = next_playlist_timestamp;
      playlist_revision++;
    }
    playlist_current_index = next.playlist_index;
    playlist_total_count = next.playlist_tracks;
    xSemaphoreGive(playlist_mutex);
  }

  SlimProtoPlaylistTrack current_track = {};
  bool has_current_track = false;
  if (next.playlist_index >= 0 && (uint32_t)next.playlist_index < MAX_PLAYLIST_TRACKS) {
    if (xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
      *error = "Lyrion playlist cache is busy";
      return false;
    }
    if (playlist_cache_valid && (uint32_t)next.playlist_index < playlist_cache_count) {
      current_track = playlist_cache[next.playlist_index];
      has_current_track = true;
    }
    xSemaphoreGive(playlist_mutex);
  }
  if (!has_current_track && next.playlist_index >= 0 &&
      (uint32_t)next.playlist_index < next.playlist_tracks) {
    doc.clear();
    if (!requestPlayerStatus(next.playlist_index, 1, doc, error)) return false;
    JsonArrayConst rows = doc["result"]["playlist_loop"].as<JsonArrayConst>();
    if (rows.size()) {
      JsonObjectConst row = rows[0];
      long track_id = row["id"] | -1L;
      if (track_id >= 0) {
        snprintf(current_track.track_id, sizeof(current_track.track_id), "%ld", track_id);
        strlcpy(current_track.title, row["title"] | "", sizeof(current_track.title));
        strlcpy(current_track.artist, row["artist"] | "", sizeof(current_track.artist));
        double duration_seconds = row["duration"] | 0.0;
        current_track.duration_seconds = (uint32_t)duration_seconds;
        current_track.duration_milliseconds = (uint32_t)(duration_seconds * 1000.0 + 0.5);
        has_current_track = true;
      }
    }
  }
  if (has_current_track) {
    strlcpy(next.track_id, current_track.track_id, sizeof(next.track_id));
    strlcpy(next.title, current_track.title, sizeof(next.title));
    strlcpy(next.artist, current_track.artist, sizeof(next.artist));
    next.duration_seconds = current_track.duration_seconds;
    next.duration_milliseconds = current_track.duration_milliseconds;
    next.has_track = true;
  }

  static uint32_t logged_track_count = UINT32_MAX;
  static int32_t logged_track_index = INT32_MIN;
  static char logged_track_title[sizeof(next.title)] = {};
  if (next.playlist_tracks != logged_track_count ||
      next.playlist_index != logged_track_index ||
      strcmp(next.title, logged_track_title) != 0) {
    Serial.printf("slimproto: status queue=%u current=%ld title=%s\n",
                  (unsigned)next.playlist_tracks, (long)next.playlist_index,
                  next.title[0] ? next.title : "(unavailable)");
    logged_track_count = next.playlist_tracks;
    logged_track_index = next.playlist_index;
    strlcpy(logged_track_title, next.title, sizeof(logged_track_title));
  }

  portENTER_CRITICAL(&player_status_mux);
  player_status = next;
  player_status_valid = true;
  portEXIT_CRITICAL(&player_status_mux);
  return true;
}

static bool makeStreamUrl(const uint8_t *packet, size_t length, char *out, size_t out_size)
{
  static constexpr size_t REQUEST_OFFSET = 28;
  if (length <= REQUEST_OFFSET) return false;
  size_t request_length = length - REQUEST_OFFSET;
  if (request_length >= 512) return false;
  char request[512];
  memcpy(request, packet + REQUEST_OFFSET, request_length);
  request[request_length] = 0;

  const char *line = strstr(request, "GET ");
  if (!line) return false;
  line += 4;
  const char *end = strchr(line, ' ');
  if (!end || end == line) return false;

  char path[384];
  size_t path_length = (size_t)(end - line);
  if (path_length >= sizeof(path)) return false;
  memcpy(path, line, path_length);
  path[path_length] = 0;
  if (strncmp(path, "http://", 7) == 0) {
    char *uri = strstr(path + 7, "/");
    if (!uri) return false;
    memmove(path, uri, strlen(uri) + 1);
  } else if (path[0] != '/') {
    return false;
  }

  String host = configuredHost();
  if (!host.length()) return false;
  uint16_t port = ((uint16_t)packet[22] << 8) | packet[23];
  if (!port) port = settings::lyrionPort();
  int written = snprintf(out, out_size, "http://%s:%u%s", host.c_str(), port, path);
  return written > 0 && (size_t)written < out_size;
}

static void handleStreamCommand(WiFiClient &client, const uint8_t *packet, size_t length)
{
  if (length < 28) return;
  char command = (char)packet[4];
  switch (command) {
    case 's': {
      char url[256];
      if (!makeStreamUrl(packet, length, url, sizeof(url))) {
        Serial.println("slimproto: invalid stream request");
        sendStatus(client, "STMn");
        break;
      }
      sendStatus(client, "STMf");
      resetPlaybackClock();
      remote_track_active = true;
      stream_connected_reported = false;
      track_ended_pending = false;
      last_radio_state = RadioState::Off;
      portENTER_CRITICAL(&player_status_mux);
      player_status = {};
      player_status_valid = false;
      portEXIT_CRITICAL(&player_status_mux);
      Radio_PlayFileUrl(url);
      Serial.println("slimproto: received server stream request");
      break;
    }
    case 'p':
      if (!Radio_Paused()) Radio_PauseToggle();
      pausePlaybackClock();
      sendStatus(client, "STMp");
      break;
    case 'u':
      if (Radio_Paused()) Radio_PauseToggle();
      startPlaybackClock();
      sendStatus(client, "STMr");
      break;
    case 'a': {
      uint32_t interval_ms = get32(packet + 18);
      Radio_SkipAheadMs(interval_ms);
      playback_elapsed_ms = UINT32_MAX - playback_elapsed_ms < interval_ms
        ? UINT32_MAX
        : playback_elapsed_ms + interval_ms;
      Serial.printf("slimproto: skipping ahead %lu ms\n", (unsigned long)interval_ms);
      break;
    }
    case 'q':
    case 'f':
      pausePlaybackClock();
      remote_track_active = false;
      stream_connected_reported = false;
      track_ended_pending = false;
      Radio_Stop();
      if (command == 'f') sendStatus(client, "STMf");
      resetPlaybackClock();
      break;
    case 't':
      sendStatus(client, "STMt");
      break;
    default:
      Serial.printf("slimproto: unsupported stream command %c\n", command);
      break;
  }
}

static void handlePacket(WiFiClient &client, const uint8_t *packet, size_t length)
{
  if (length < 4) return;
  if (memcmp(packet, "strm", 4) == 0) {
    handleStreamCommand(client, packet, length);
  } else if (memcmp(packet, "audg", 4) == 0 && length >= 22) {
      if (packet[12]) {
        uint32_t gain = get32(packet + 14);
        uint64_t volume = (gain * 100ULL) / 65536ULL;
        Radio_SetVolume((int)(volume > 100 ? 100 : volume));
      } else {
        Radio_SetVolume(100);
      }
  } else if (memcmp(packet, "setd", 4) == 0 && length >= 5 && packet[4] == 0) {
    if (length > 5) {
      size_t name_length = min(length - 5, sizeof(player_name) - 1);
      memcpy(player_name, packet + 5, name_length);
      player_name[name_length] = 0;
    }
    sendPlayerName(client, player_name);
  }
}

static void readPackets(WiFiClient &client)
{
  while (client.available() > 0) {
    if (packet_header_size < sizeof(packet_header)) {
      int value = client.read();
      if (value < 0) return;
      packet_header[packet_header_size++] = (uint8_t)value;
      if (packet_header_size == sizeof(packet_header)) {
        packet_size = ((size_t)packet_header[0] << 8) | packet_header[1];
        packet_received = 0;
        if (packet_size < 4 || packet_size > sizeof(packet_buffer)) {
          Serial.printf("slimproto: invalid packet size %u\n", (unsigned)packet_size);
          client.stop();
          return;
        }
      }
    } else {
      int value = client.read();
      if (value < 0) return;
      packet_buffer[packet_received++] = (uint8_t)value;
      if (packet_received == packet_size) {
        handlePacket(client, packet_buffer, packet_size);
        packet_header_size = 0;
        packet_size = 0;
        packet_received = 0;
      }
    }
  }
}

static bool trackDurationElapsed()
{
  SlimProtoPlayerStatus status = {};
  if (!SlimProto_GetPlayerStatus(&status) || !status.duration_milliseconds ||
      strcmp(status.mode, "play") != 0) {
    return false;
  }
  return status.elapsed_milliseconds >= status.duration_milliseconds;
}

static void notifyEndOfStream(WiFiClient &client, bool stop_radio)
{
  if (stop_radio) Radio_Stop();
  pausePlaybackClock();
  const uint8_t normal_disconnect = 0;
  bool disconnect_sent = sendMessage(client, "DSCO", &normal_disconnect, sizeof(normal_disconnect));
  bool decoder_ready_sent = sendStatus(client, "STMd");
  if (!disconnect_sent || !decoder_ready_sent) {
    Serial.printf("slimproto: end notification failed (DSCO=%d STMd=%d)\n",
                  disconnect_sent, decoder_ready_sent);
  } else {
    Serial.println("slimproto: stream ended; notified Lyrion");
  }
  track_ended_pending = last_radio_state == RadioState::Playing;
  remote_track_active = false;
}

static void updatePlayback(WiFiClient &client)
{
  if (!remote_track_active) return;
  RadioState current = Radio_State();
  if (current == RadioState::Playing && last_radio_state != RadioState::Playing) {
    startPlaybackClock();
    Radio_RampVolume(220);
    if (!stream_connected_reported) {
      sendStatus(client, "STMc");
      stream_connected_reported = true;
    }
    sendStatus(client, "STMs");
    last_status_ms = millis();
  } else if (current == RadioState::Playing && trackDurationElapsed()) {
    SlimProtoPlayerStatus status = {};
    SlimProto_GetPlayerStatus(&status);
    Serial.printf("slimproto: server duration reached (%lu/%lu ms); forcing end notification\n",
                  (unsigned long)status.elapsed_milliseconds,
                  (unsigned long)status.duration_milliseconds);
    notifyEndOfStream(client, true);
  } else if (current == RadioState::Off && last_radio_state != RadioState::Off) {
    notifyEndOfStream(client, false);
  } else if (current == RadioState::Failed) {
    pausePlaybackClock();
    sendStatus(client, "STMn");
    remote_track_active = false;
    stream_connected_reported = false;
  } else if (current == RadioState::Playing && millis() - last_status_ms >= 1000) {
    sendStatus(client, "STMt");
    last_status_ms = millis();
  }
  last_radio_state = current;
}

static void clientTask(void *)
{
  WiFiClient client;
  uint32_t next_connect_ms = 0;
  Serial.println("slimproto: worker ready");
  for (;;) {
    if (!enabled) {
      if (client.connected()) client.stop();
      connected = false;
      remote_track_active = false;
      stream_connected_reported = false;
      track_ended_pending = false;
      resetPlaybackClock();
      packet_header_size = packet_size = packet_received = 0;
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (!client.connected()) {
      connected = false;
      packet_header_size = packet_size = packet_received = 0;
      if (WiFi.status() == WL_CONNECTED && (int32_t)(millis() - next_connect_ms) >= 0) {
        next_connect_ms = millis() + 5000;
        String host = configuredHost();
        if (host.length() && client.connect(host.c_str(), SLIMPROTO_PORT)) {
          client.setTimeout(1000);
          if (sendHello(client)) {
            connected = true;
            Serial.printf("slimproto: connected to %s:%u\n", host.c_str(), SLIMPROTO_PORT);
          } else {
            client.stop();
          }
        } else if (host.length()) {
          Serial.printf("slimproto: connection to %s:%u failed\n", host.c_str(), SLIMPROTO_PORT);
        }
      }
    }

    if (connected && client.connected()) {
      readPackets(client);
      updatePlayback(client);
    }
    if (!client.connected()) {
      connected = false;
      client.stop();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

bool SlimProto_Begin()
{
  if (client_task_handle) return true;
  if (!playlist_mutex) playlist_mutex = xSemaphoreCreateMutex();
  if (!playlist_mutex) {
    Serial.println("slimproto: could not create playlist mutex");
    return false;
  }
  if (!playlist_cache) {
    playlist_cache = static_cast<SlimProtoPlaylistTrack *>(
      heap_caps_calloc(MAX_PLAYLIST_TRACKS, sizeof(*playlist_cache),
                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (!playlist_cache) {
    Serial.println("slimproto: could not allocate playlist cache");
    return false;
  }
  if (!command_queue) command_queue = xQueueCreate(4, sizeof(PlayerCommand));
  if (!command_queue) {
    Serial.println("slimproto: could not create command queue");
    return false;
  }
  if (xTaskCreatePinnedToCore(clientTask, "slimproto", 6144, nullptr, 1, &client_task_handle, 0) != pdPASS) {
    client_task_handle = nullptr;
    Serial.println("slimproto: could not start client task");
    return false;
  }
  return true;
}

void SlimProto_SetEnabled(bool value)
{
  enabled = value;
  if (!value) {
    next_status_poll_ms = 0;
    status_poll_failed = false;
    track_ended_pending = false;
    if (command_queue) xQueueReset(command_queue);
    portENTER_CRITICAL(&player_status_mux);
    player_status = {};
    player_status_valid = false;
    portEXIT_CRITICAL(&player_status_mux);
    if (playlist_mutex && xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      playlist_cache_valid = false;
      playlist_cache_count = 0;
      playlist_total_count = 0;
      playlist_current_index = -1;
      playlist_timestamp = -1.0;
      playlist_revision++;
      xSemaphoreGive(playlist_mutex);
    }
  }
}

void SlimProto_Tick()
{
  if (!enabled || !connected) {
    next_status_poll_ms = 0;
    status_poll_failed = false;
    return;
  }

  PlayerCommand command;
  if (command_queue && xQueueReceive(command_queue, &command, 0) == pdTRUE) {
    if (enabled && connected && !postCommand(command)) {
      Serial.println("slimproto: command was not delivered");
    }
    return;
  }

  if (!next_status_poll_ms || (int32_t)(millis() - next_status_poll_ms) >= 0) {
    next_status_poll_ms = millis() + 1500;
    const char *error = nullptr;
    if (!pollPlayerStatus(&error)) {
      if (!status_poll_failed) {
        Serial.printf("slimproto: player status poll failed: %s\n", error ? error : "unknown error");
      }
      status_poll_failed = true;
    } else {
      status_poll_failed = false;
    }
  }
}

bool SlimProto_IsConnected() { return connected; }
bool SlimProto_GetPlayerStatus(SlimProtoPlayerStatus *status)
{
  if (!status) return false;
  portENTER_CRITICAL(&player_status_mux);
  *status = player_status;
  bool valid = player_status_valid;
  portEXIT_CRITICAL(&player_status_mux);
  return valid;
}
bool SlimProto_GetPlaylistInfo(uint32_t *count, int32_t *current_index, uint32_t *revision)
{
  if (!playlist_mutex || xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  bool valid = playlist_cache_valid;
  if (count) *count = playlist_cache_count;
  if (current_index) *current_index = playlist_current_index;
  if (revision) *revision = playlist_revision;
  xSemaphoreGive(playlist_mutex);
  return valid;
}
bool SlimProto_GetPlaylistTrack(uint32_t index, SlimProtoPlaylistTrack *track)
{
  if (!track || !playlist_mutex || xSemaphoreTake(playlist_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  bool valid = playlist_cache_valid && index < playlist_cache_count;
  if (valid) *track = playlist_cache[index];
  xSemaphoreGive(playlist_mutex);
  return valid;
}
bool SlimProto_PlayTrack(const char *track_id) { return queueCommand(CommandType::PlayTrack, track_id); }
bool SlimProto_PlayPlaylistIndex(uint32_t index)
{
  if (index >= MAX_PLAYLIST_TRACKS) return false;
  return queueCommand(CommandType::PlayPlaylistIndex, nullptr, index);
}
bool SlimProto_TakeTrackEnded()
{
  bool ended = track_ended_pending;
  track_ended_pending = false;
  return ended;
}

bool SlimProto_Control(SlimProtoControl control)
{
  switch (control) {
    case SlimProtoControl::Pause: return queueCommand(CommandType::Pause);
    case SlimProtoControl::Resume: return queueCommand(CommandType::Resume);
    case SlimProtoControl::Stop: return queueCommand(CommandType::Stop);
    case SlimProtoControl::Next: return queueCommand(CommandType::Next);
    case SlimProtoControl::Previous: return queueCommand(CommandType::Previous);
  }
  return false;
}

#endif

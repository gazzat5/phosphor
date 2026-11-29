#ifdef BOARD_TOUCH349

#include "MusicPlayer.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <SD_MMC.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include "Radio.h"
#include "Settings.h"
#include "SlimProto.h"
#include "Theme.h"
#include "Vfd.h"

using namespace vfd;

static constexpr int LOCAL_TRACK_LIMIT = 128;
static constexpr int SERVER_TRACK_LIMIT = 48;
static constexpr int TRACK_TITLE_LEN = 88;
static constexpr int TRACK_ARTIST_LEN = 48;
static constexpr int TRACK_PATH_LEN = 192;

struct PlayerTrack {
  char id[32];
  char title[TRACK_TITLE_LEN];
  char artist[TRACK_ARTIST_LEN];
  char path[TRACK_PATH_LEN];
  uint32_t duration;
};

static PlayerTrack *local_tracks = nullptr;
static PlayerTrack *server_tracks = nullptr;
static PlayerTrack *server_playlist = nullptr;
static int local_count = 0, server_count = 0;
static int server_playlist_count = 0;
static int32_t server_playlist_current_index = -1;
static uint32_t server_playlist_revision = UINT32_MAX;
static int selected = 0, scroll = 0;
static bool server_mode = false;
static bool shuffle_enabled = false;
static bool card_mounted = false, card_checked = false;
static bool auto_advance = false;
static bool was_active = false;
static char message[64] = "INSERT SD CARD";

static bool ensureTrackStorage()
{
  if (local_tracks && server_tracks && server_playlist) return true;

  PlayerTrack *local = static_cast<PlayerTrack *>(
    heap_caps_calloc(LOCAL_TRACK_LIMIT, sizeof(PlayerTrack), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  PlayerTrack *server = static_cast<PlayerTrack *>(
    heap_caps_calloc(SERVER_TRACK_LIMIT, sizeof(PlayerTrack), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  PlayerTrack *playlist = static_cast<PlayerTrack *>(
    heap_caps_calloc(SERVER_TRACK_LIMIT, sizeof(PlayerTrack), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!local || !server || !playlist) {
    heap_caps_free(local);
    heap_caps_free(server);
    heap_caps_free(playlist);
    strlcpy(message, "NOT ENOUGH PSRAM", sizeof(message));
    Serial.println("music: could not allocate PSRAM for track catalogs");
    return false;
  }
  local_tracks = local;
  server_tracks = server;
  server_playlist = playlist;
  return true;
}

static int flatText(const char *s, int x, int y, int p, uint16_t color)
{
  return vfd::text(s, x, y, p, Ink{ color });
}

static uint16_t blendColor(uint16_t base, uint16_t tint, uint8_t amount)
{
  uint16_t inverse = 255 - amount;
  uint16_t red = ((((base >> 11) & 0x1F) * inverse) + (((tint >> 11) & 0x1F) * amount)) / 255;
  uint16_t green = ((((base >> 5) & 0x3F) * inverse) + (((tint >> 5) & 0x3F) * amount)) / 255;
  uint16_t blue = (((base & 0x1F) * inverse) + ((tint & 0x1F) * amount)) / 255;
  return (red << 11) | (green << 5) | blue;
}

static PlayerTrack *tracks()
{
  if (!server_mode) return local_tracks;
  return server_playlist_count ? server_playlist : server_tracks;
}

static int trackCount()
{
  if (!server_mode) return local_count;
  return server_playlist_count ? server_playlist_count : server_count;
}

static void syncLyrionPlaylist()
{
  if (!server_mode || !server_playlist) return;
  uint32_t count = 0, revision = 0;
  int32_t current_index = -1;
  if (!SlimProto_GetPlaylistInfo(&count, &current_index, &revision)) return;

  if (revision != server_playlist_revision) {
    uint32_t copy_count = min(count, (uint32_t)SERVER_TRACK_LIMIT);
    for (uint32_t i = 0; i < copy_count; i++) {
      SlimProtoPlaylistTrack remote_track = {};
      if (!SlimProto_GetPlaylistTrack(i, &remote_track)) return;
      PlayerTrack &track = server_playlist[i];
      memset(&track, 0, sizeof(track));
      strlcpy(track.id, remote_track.track_id, sizeof(track.id));
      strlcpy(track.title, remote_track.title, sizeof(track.title));
      strlcpy(track.artist, remote_track.artist, sizeof(track.artist));
      track.duration = remote_track.duration_seconds;
    }
    server_playlist_count = (int)copy_count;
    server_playlist_revision = revision;
    Serial.printf("music: Lyrion UI queue synced: %u tracks, current=%ld\n",
                  (unsigned)copy_count, (long)current_index);
  }

  if (current_index != server_playlist_current_index) {
    server_playlist_current_index = current_index;
    if (current_index >= 0 && current_index < server_playlist_count) {
      selected = current_index;
      scroll = max(0, selected - 2);
    }
  }
}

static bool isMp3(const String &name)
{
  String lower = name;
  lower.toLowerCase();
  return lower.endsWith(".mp3");
}

static void addLocalTrack(const String &path)
{
  if (local_count >= LOCAL_TRACK_LIMIT) return;
  PlayerTrack &track = local_tracks[local_count++];
  memset(&track, 0, sizeof(track));
  strlcpy(track.path, path.c_str(), sizeof(track.path));
  String title = path.substring(path.lastIndexOf('/') + 1);
  int dot = title.lastIndexOf('.');
  if (dot > 0) title.remove(dot);
  strlcpy(track.title, title.c_str(), sizeof(track.title));
}

static void indexDirectory(File &dir, const String &path, int depth)
{
  if (depth > 4 || local_count >= LOCAL_TRACK_LIMIT) return;
  File entry = dir.openNextFile();
  while (entry && local_count < LOCAL_TRACK_LIMIT) {
    String name = entry.name();
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    if (name.length()) {
      String child = path == "/" ? "/" + name : path + "/" + name;
      if (entry.isDirectory()) {
        File subdir = SD_MMC.open(child.c_str());
        if (subdir) indexDirectory(subdir, child, depth + 1);
      } else if (isMp3(name)) {
        addLocalTrack(child);
      }
    }
    entry.close();
    if (local_count >= LOCAL_TRACK_LIMIT) break;
    entry = dir.openNextFile();
  }
}

static bool mountCard()
{
  if (card_mounted) return true;
  SD_MMC.setPins(41, 39, 40);
  card_mounted = SD_MMC.begin("/sdcard", true, false);
  card_checked = true;
  if (!card_mounted) {
    Serial.println("music: SD_MMC mount failed");
    strlcpy(message, "SD CARD NOT FOUND", sizeof(message));
  }
  return card_mounted;
}

static void indexLocal()
{
  local_count = 0;
  selected = scroll = 0;
  if (!ensureTrackStorage()) return;
  if (!mountCard()) return;
  File root = SD_MMC.open("/");
  if (!root || !root.isDirectory()) {
    strlcpy(message, "SD CARD READ ERROR", sizeof(message));
    Serial.println("music: SD_MMC root open failed");
    return;
  }
  indexDirectory(root, "/", 0);
  root.close();
  if (local_count) {
    snprintf(message, sizeof(message), "%d MP3 FILES", local_count);
    Serial.printf("music: indexed %d MP3 files\n", local_count);
  } else {
    strlcpy(message, "NO MP3 FILES FOUND", sizeof(message));
  }
}

static bool loadLyrion()
{
  server_count = 0;
  selected = scroll = 0;
  if (!ensureTrackStorage()) return false;
  String host = settings::lyrionHost();
  host.trim();
  if (!host.length()) {
    strlcpy(message, "SET SERVER IN /SETTINGS", sizeof(message));
    return false;
  }
  String base = host.startsWith("http://") ? host : "http://" + host;
  while (base.endsWith("/")) base.remove(base.length() - 1);
  if (base.indexOf(':', 7) < 0) base += ":" + String(settings::lyrionPort());
  String url = base + "/jsonrpc.js";
  HTTPClient http;
  http.setTimeout(3000);
  if (!http.begin(url)) {
    strlcpy(message, "SERVER URL ERROR", sizeof(message));
    Serial.printf("music: invalid Lyrion URL %s\n", url.c_str());
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  int status = http.POST("{\"id\":1,\"method\":\"slim.request\",\"params\":[\"\",[\"titles\",0,48,\"tags:aldtygu\"]]}");
  if (status != HTTP_CODE_OK) {
    snprintf(message, sizeof(message), "SERVER HTTP %d", status);
    Serial.printf("music: Lyrion request failed (%d)\n", status);
    http.end();
    return false;
  }
  String response = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, response);
  if (err) {
    strlcpy(message, "BAD SERVER RESPONSE", sizeof(message));
    Serial.printf("music: Lyrion JSON error: %s\n", err.c_str());
    return false;
  }
  JsonArrayConst rows = doc["result"]["titles_loop"].as<JsonArrayConst>();
  for (JsonObjectConst row : rows) {
    if (server_count >= SERVER_TRACK_LIMIT) break;
    const char *fileUrl = row["url"] | "";
    if (fileUrl[0] && strncmp(fileUrl, "file://", 7) != 0) continue;
    long id = row["id"].as<long>();
    if (id < 0) continue;
    PlayerTrack &track = server_tracks[server_count];
    memset(&track, 0, sizeof(track));
    snprintf(track.id, sizeof(track.id), "%ld", id);
    strlcpy(track.title, row["title"] | "UNTITLED", sizeof(track.title));
    strlcpy(track.artist, row["artist"] | "", sizeof(track.artist));
    track.duration = row["duration"] | 0;
    server_count++;
  }
  if (server_count) {
    snprintf(message, sizeof(message), "%d SERVER TRACKS", server_count);
    Serial.printf("music: loaded %d Lyrion tracks from %s\n", server_count, url.c_str());
    return true;
  }
  strlcpy(message, "NO PLAYABLE TRACKS", sizeof(message));
  return false;
}

static void playSelected()
{
  int count = trackCount();
  if (count <= 0) {
    auto_advance = false;
    return;
  }
  selected = constrain(selected, 0, count - 1);
  PlayerTrack &track = tracks()[selected];
  auto_advance = true;
  was_active = false;
  if (server_mode) {
    bool queued = server_playlist_count ?
                  SlimProto_PlayPlaylistIndex((uint32_t)selected) :
                  SlimProto_PlayTrack(track.id);
    if (!queued) {
      auto_advance = false;
      strlcpy(message, "SERVER COMMAND QUEUE FULL", sizeof(message));
      return;
    }
  } else {
    Radio_PlayFile(track.path);
  }
  strlcpy(message, server_mode ? "SENDING TO SERVER" : "LOADING TRACK", sizeof(message));
}

static void selectTrack(int index, bool play)
{
  int count = trackCount();
  if (!count) return;
  selected = (index + count) % count;
  if (selected < scroll) scroll = selected;
  if (selected >= scroll + 3) scroll = selected - 2;
  if (play) playSelected();
}

static void selectNextTrack(bool play)
{
  int count = trackCount();
  if (!count) return;
  int next = selected + 1;
  if (shuffle_enabled && count > 1) {
    next = (int)(esp_random() % (uint32_t)(count - 1));
    if (next >= selected) next++;
  }
  selectTrack(next, play);
}

static void sourceToggle()
{
  Radio_Stop();
  auto_advance = false;
  server_mode = !server_mode;
  server_playlist_count = 0;
  server_playlist_current_index = -1;
  server_playlist_revision = UINT32_MAX;
  if (server_mode) {
    bool ready = SlimProto_Begin();
    if (ready) loadLyrion();
    else strlcpy(message, "PLAYER TASK ERROR", sizeof(message));
    SlimProto_SetEnabled(ready);
  } else {
    SlimProto_SetEnabled(false);
    indexLocal();
  }
}

static void iconMusic(int x, int y, uint16_t color)
{
  rect(x + 4, y + 3, 40, 42, theme::def().pal.bg);
  frame(x + 4, y + 3, 40, 42, color);
  rect(x + 10, y + 10, 28, 3, color);
  rect(x + 10, y + 18, 28, 3, color);
  rect(x + 10, y + 26, 28, 3, color);
  rect(x + 10, y + 34, 20, 3, color);
}

static void drawButton(int x, int y, int w, const char *label, bool active = false)
{
  const theme::Palette &palette = theme::def().pal;
  uint16_t fill = active ? blendColor(palette.bg, palette.kelp, 176)
                         : blendColor(palette.bg, palette.ghost, 144);
  rect(x, y, w, 20, fill);
  frame(x, y, w, 20, palette.halo);
  flatText(label, x + (w - textWidth(label, 1)) / 2, y + 6, 1, active ? palette.lit : palette.dim);
}

static void drawPlayer(const DateTime &)
{
  const theme::Palette &palette = theme::def().pal;
  uint16_t panel = blendColor(palette.bg, palette.ghost, 112);
  uint16_t raised_panel = blendColor(palette.bg, palette.ghost, 176);
  SlimProtoPlayerStatus remote_status = {};
  bool have_remote_status = server_mode && SlimProto_GetPlayerStatus(&remote_status);
  bool have_remote_track = have_remote_status && remote_status.has_track && remote_status.title[0];
  clear(palette.bg);
  rect(0, 0, W, H, palette.bg);
  rect(8, 6, 624, 24, panel);
  frame(8, 6, 624, 24, palette.halo);
  flatText("WINAMP 2.95", 16, 13, 2, palette.lit);
  flatText(server_mode ? "LYRION" : "LOCAL", 153, 14, 1, palette.hot);
  drawButton(390, 8, 100, shuffle_enabled ? "SHUFFLE ON" : "SHUFFLE", shuffle_enabled);
  drawButton(500, 8, 122, server_mode ? "SOURCE: LYRION" : "SOURCE: LOCAL", server_mode);

  rect(12, 35, 228, 40, raised_panel);
  frame(12, 35, 228, 40, palette.halo);
  PlayerTrack *list = tracks();
  int count = trackCount();
  const char *status;
  if (server_mode && have_remote_status) {
    if (!strcmp(remote_status.mode, "pause")) {
      status = "PAUSED";
    } else if (!strcmp(remote_status.mode, "play")) {
      RadioState state = Radio_State();
      status = state == RadioState::Playing ? "PLAYING" :
               state == RadioState::Failed ? "ERROR" : "BUFFERING";
    } else {
      status = "STOPPED";
    }
  } else {
    status = Radio_State() == RadioState::Failed ? "ERROR" :
             server_mode && !SlimProto_IsConnected() ? "CONNECTING" :
             Radio_Paused() ? "PAUSED" :
             Radio_State() == RadioState::Playing ? "PLAYING" :
             Radio_State() == RadioState::Connecting ? "CONNECTING" : "STOPPED";
  }
  const char *display_title = have_remote_track ? remote_status.title :
                              count ? list[selected].title : "";
  const char *display_artist = have_remote_track ? remote_status.artist :
                               count ? list[selected].artist : "";
  flatText(status, 20, 42, 1, palette.lit);
  char index[20];
  snprintf(index, sizeof(index), "%02d / %02d", count ? selected + 1 : 0, count);
  flatText(index, 175, 42, 1, palette.hot);
  if (display_title[0]) {
    flatText(display_title, 20, 56, 1, palette.lit);
    flatText(display_artist, 20, 66, 1, palette.dim);
  } else {
    flatText(message, 20, 57, 1, palette.hot);
  }

  rect(250, 35, 378, 40, raised_panel);
  frame(250, 35, 378, 40, palette.halo);
  if (display_title[0]) {
    flatText(display_title, 260, 43, 2, palette.lit);
    flatText(display_artist[0] ? display_artist : (server_mode ? "LYRION LIBRARY" : "SD CARD"), 260, 61, 1, palette.dim);
  } else {
    flatText(server_mode ? settings::lyrionHost().c_str() : "/ MUSIC", 260, 49, 1, palette.dim);
  }

  rect(12, 82, 616, 61, panel);
  frame(12, 82, 616, 61, palette.halo);
  if (!count) {
    flatText(message, 24, 107, 2, palette.hot);
    if (!server_mode && card_checked && !card_mounted) {
      flatText("INSERT FAT32 TF CARD", 24, 127, 1, palette.dim);
    } else if (server_mode && !settings::lyrionHost().length()) {
      flatText("SET LYRION HOST IN /SETTINGS", 24, 127, 1, palette.dim);
    }
  } else {
    for (int row = 0; row < 3; row++) {
      int i = scroll + row;
      if (i >= count) break;
      int y = 86 + row * 18;
      bool selected_track = i == selected;
      bool playing_track = have_remote_track && list[i].id[0] &&
                           strcmp(list[i].id, remote_status.track_id) == 0;
      if (selected_track) rect(16, y, 608, 17, blendColor(palette.bg, palette.kelp, 176));
      else if (playing_track) rect(16, y, 608, 17, blendColor(palette.bg, palette.halo, 112));
      char line[120];
      snprintf(line, sizeof(line), "%02d  %.64s%s%.28s", i + 1, list[i].title,
               list[i].artist[0] ? "  -  " : "", list[i].artist);
      flatText(line, 22, y + 5, 1, selected_track || playing_track ? palette.lit : palette.dim);
    }
  }

  drawButton(12, 147, 42, "|<");
  drawButton(58, 147, 54, Radio_Paused() ? "RESUME" : "PLAY", Radio_State() == RadioState::Playing || Radio_Paused());
  drawButton(116, 147, 48, "PAUSE", Radio_Paused());
  drawButton(168, 147, 42, "STOP");
  drawButton(214, 147, 42, ">|");

  uint8_t bands[RADIO_BANDS];
  Radio_Levels(bands);
  for (int i = 0; i < 14; i++) {
    int h = bands[i] * 2;
    rect(273 + i * 10, 166 - h, 6, h, i > 9 ? palette.hot : palette.lit);
  }
  flatText(message, 422, 153, 1, palette.dim);
  char vol[12];
  int volume = server_mode && have_remote_status && remote_status.volume >= 0 ?
               remote_status.volume : Radio_Volume();
  snprintf(vol, sizeof(vol), "VOL %02d", volume);
  flatText(vol, 552, 153, 1, palette.lit);
}

static void musicEnter()
{
  auto_advance = false;
  was_active = false;
  if (server_mode) {
    server_playlist_count = 0;
    server_playlist_current_index = -1;
    server_playlist_revision = UINT32_MAX;
    bool ready = SlimProto_Begin();
    if (ready) loadLyrion();
    else strlcpy(message, "PLAYER TASK ERROR", sizeof(message));
    SlimProto_SetEnabled(ready);
  } else {
    indexLocal();
  }
}

static void musicExit()
{
  auto_advance = false;
  Radio_Stop();
  SlimProto_SetEnabled(false);
}

static bool musicGesture(Gesture g, int x, int y)
{
  if (g == Gesture::LongPress) {
    sourceToggle();
    return true;
  }
  if (g == Gesture::SwipeUp || g == Gesture::SwipeDown) {
    selectTrack(selected + (g == Gesture::SwipeUp ? 1 : -1), false);
    return true;
  }
  if (g != Gesture::Tap) return false;
  if (y <= 31 && x >= 390 && x < 490) {
    shuffle_enabled = !shuffle_enabled;
    strlcpy(message, shuffle_enabled ? "SHUFFLE ON" : "SHUFFLE OFF", sizeof(message));
  } else if (y <= 31 && x >= 490) {
    sourceToggle();
  } else if (y >= 147) {
    if (x < 56) {
      if (server_mode) {
        SlimProto_Control(SlimProtoControl::Previous);
      } else {
        selectTrack(selected - 1, true);
      }
    }
    else if (x < 114) {
      if (server_mode) {
        if (Radio_Paused()) SlimProto_Control(SlimProtoControl::Resume);
        else if (auto_advance && Radio_State() != RadioState::Off) SlimProto_Control(SlimProtoControl::Pause);
        else playSelected();
      } else if (Radio_Paused()) Radio_PauseToggle();
      else if (auto_advance && Radio_State() != RadioState::Off) Radio_PauseToggle();
      else playSelected();
    } else if (x < 166) {
      if (server_mode) {
        SlimProto_Control(SlimProtoControl::Pause);
      } else if (Radio_State() == RadioState::Playing || Radio_State() == RadioState::Connecting) {
        Radio_PauseToggle();
      }
    } else if (x < 212) {
      auto_advance = false;
      if (server_mode) SlimProto_Control(SlimProtoControl::Stop);
      else Radio_Stop();
      strlcpy(message, "STOPPED", sizeof(message));
    } else if (x < 258) {
      if (server_mode) {
        SlimProto_Control(SlimProtoControl::Next);
      } else {
        selectNextTrack(true);
      }
    }
  } else if (y >= 82 && y <= 143 && trackCount()) {
    int row = constrain((y - 86) / 18, 0, 2);
    selectTrack(scroll + row, true);
  }
  return true;
}

static void musicTick()
{
  if (server_mode) SlimProto_Tick();
  syncLyrionPlaylist();
  RadioState state = Radio_State();
  if (server_mode) {
    bool track_ended = SlimProto_TakeTrackEnded();
    if (track_ended && auto_advance) {
      SlimProtoPlayerStatus remote_status = {};
      bool have_remote_status = SlimProto_GetPlayerStatus(&remote_status);
      was_active = false;
      if (have_remote_status && remote_status.playlist_tracks > 1) {
        auto_advance = false;
      } else {
        selectNextTrack(true);
        return;
      }
    }
  }
  if (state == RadioState::Playing) {
    was_active = true;
  } else if (state == RadioState::Failed && auto_advance) {
    auto_advance = false;
    strlcpy(message, "PLAYBACK FAILED", sizeof(message));
  } else if (state == RadioState::Off && was_active && auto_advance) {
    was_active = false;
    selectNextTrack(true);
  }
}

static uint32_t musicFrameMs() { return 100; }

const App APP_MUSIC = {
  "music", "MUSIC", "MÜZİK", iconMusic, true, true,
  musicEnter, musicExit, drawPlayer, musicGesture, musicTick, musicFrameMs,
  nullptr, nullptr, nullptr
};

#endif

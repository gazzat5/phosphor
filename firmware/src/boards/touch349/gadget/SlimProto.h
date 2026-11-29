#pragma once

#include <Arduino.h>

enum class SlimProtoControl : uint8_t { Pause, Resume, Stop, Next, Previous };

struct SlimProtoPlayerStatus {
  bool has_track;
  char mode[8];
  char track_id[32];
  char title[88];
  char artist[48];
  uint32_t duration_seconds;
  uint32_t duration_milliseconds;
  uint32_t elapsed_milliseconds;
  uint32_t playlist_tracks;
  int32_t playlist_index;
  int volume;
};

struct SlimProtoPlaylistTrack {
  char track_id[32];
  char title[88];
  char artist[48];
  uint32_t duration_seconds;
  uint32_t duration_milliseconds;
};

bool SlimProto_Begin();
void SlimProto_SetEnabled(bool enabled);
void SlimProto_Tick();
bool SlimProto_IsConnected();
bool SlimProto_GetPlayerStatus(SlimProtoPlayerStatus *status);
bool SlimProto_GetPlaylistInfo(uint32_t *count, int32_t *current_index, uint32_t *revision);
bool SlimProto_GetPlaylistTrack(uint32_t index, SlimProtoPlaylistTrack *track);
bool SlimProto_PlayTrack(const char *track_id);
bool SlimProto_PlayPlaylistIndex(uint32_t index);
bool SlimProto_Control(SlimProtoControl control);
bool SlimProto_TakeTrackEnded();

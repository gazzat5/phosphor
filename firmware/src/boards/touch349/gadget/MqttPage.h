#pragma once

#include <Arduino.h>

struct MqttTile {
  String label;
  String topic;
  String value;
  uint32_t updated_ms = 0;
  bool has_value = false;
};

void MqttPage_Begin();
void MqttPage_ApplyConfig();   // call when settings change
void MqttPage_Tick();
void MqttPage_Draw();
void MqttPage_Tap(int x, int y);
void MqttPage_Hold();
bool MqttPage_Connected();
int MqttPage_TileCount();
const MqttTile &MqttPage_Tile(int i);
String MqttPage_StatusJson();
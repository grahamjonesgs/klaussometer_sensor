#ifndef NETWORK_H
#define NETWORK_H

#include "globals.h"

bool setupWifi();
// Attempts up to MQTT_RETRIES connects; returns false on failure (never restarts).
bool mqttReconnect();
void mqttSendFloat(const char* topic, float value);
void debugMessage(const char* message, bool retain);

#endif // NETWORK_H

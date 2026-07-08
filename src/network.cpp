#include "network.h"
#include "ota.h"
#include <WiFi.h>

// Per-attempt association timeout. Polled every WIFI_POLL_MS so the common
// case proceeds as soon as the link is up (saves battery), while a slow
// router boot after a power cut still gets a full window per attempt.
static constexpr uint32_t WIFI_ATTEMPT_TIMEOUT_MS = 5000;
static constexpr uint32_t WIFI_POLL_MS            = 250;

bool setupWifi() {
    bool wasConnected = (WiFi.status() == WL_CONNECTED);
    if (!wasConnected) {
        debugMessage("WiFi is not OK, reconnecting", false);
        WiFi.mode(WIFI_STA);
        WiFi.enableSTA(true);
        for (int attempt = 1; attempt <= WIFI_RETRIES && WiFi.status() != WL_CONNECTED; attempt++) {
            snprintf(debugBuf, sizeof(debugBuf), "Attempt %d to connect to WiFi...", attempt);
            debugMessage(debugBuf, false);
            WiFi.disconnect();
            WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
            uint32_t deadline = millis() + WIFI_ATTEMPT_TIMEOUT_MS;
            while (WiFi.status() != WL_CONNECTED && (long)(millis() - deadline) < 0) {
                delay(WIFI_POLL_MS);
            }
        }
        if (WiFi.status() != WL_CONNECTED) {
            snprintf(debugBuf, sizeof(debugBuf), "WiFi connection failed after %d retries.", WIFI_RETRIES);
            debugMessage(debugBuf, false);
            return false;
        }
        Serial.print("WiFi connected. IP: ");
        Serial.println(WiFi.localIP());
    }

    if (!boardConfig.isBatteryPowered) {
        static bool webServerStarted = false;
        if (!webServerStarted) {
            setupOtaWeb();
            webServerStarted = true;
        }
    }
    return true;
}

// Returns false after MQTT_RETRIES failed attempts instead of restarting:
// a restart loop during a broker outage would drain battery boards flat and
// would keep a gateway from queueing ESP-NOW packets. Callers decide how to
// back off (deep sleep on battery, retry next cycle on mains).
bool mqttReconnect() {
    for (int attempt = 1; attempt <= MQTT_RETRIES && !mqttClient.connected(); attempt++) {
        debugMessage("Connecting to MQTT broker...", false);
        if (mqttClient.connect(MQTT_SERVER, MQTT_PORT)) {
            debugMessage("MQTT link OK", false);
            return true;
        }
        debugMessage("[Error] MQTT not connected", false);
        if (attempt < MQTT_RETRIES) delay(3000);
    }
    if (!mqttClient.connected()) {
        snprintf(debugBuf, sizeof(debugBuf), "[Error] MQTT connection failed after %d retries.", MQTT_RETRIES);
        debugMessage(debugBuf, false);
        return false;
    }
    return true;
}

void mqttSendFloat(const char* topic, float value) {
    mqttClient.beginMessage(topic);
    mqttClient.printf("%.2f", value);
    mqttClient.endMessage();
}

void debugMessage(const char* message, bool retain) {
    char fullMessageBuffer[256];
    snprintf(fullMessageBuffer, sizeof(fullMessageBuffer), "V%s | %s", FIRMWARE_VERSION, message);

    if (DEBUG_MQTT) {
        mqttClient.beginMessage(debugTopic, retain);
        mqttClient.printf("%s", fullMessageBuffer);
        mqttClient.endMessage();
    }

    if (DEBUG_SERIAL) {
        Serial.println(fullMessageBuffer);
    }
}

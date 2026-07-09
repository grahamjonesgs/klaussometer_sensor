#include "espnow.h"
#include "globals.h"
#include "network.h"
#include <esp_now.h>
#include <esp_wifi.h>
#include <WiFi.h>
#include <math.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

// ── Gateway receiver ──────────────────────────────────────────────────────

// Received packets are queued by the ESP-NOW callback (WiFi task) and drained
// by handleEspNowReceived() on the main task. A queue (rather than a single
// buffer) prevents packet loss when several battery nodes transmit within one
// loop iteration, or while the loop is blocked in a slow sensor read. Packets
// also stay queued while MQTT is down and are forwarded once the broker
// connection returns — the sender's MAC-level ACK does not guarantee MQTT
// delivery, so buffering here closes part of that gap.
static constexpr int ESPNOW_RX_QUEUE_LEN = 8;
static EspNowPayload    rxQueue[ESPNOW_RX_QUEUE_LEN];
static volatile uint8_t rxHead    = 0; // written by the receive callback
static volatile uint8_t rxTail    = 0; // written by the main loop
static volatile uint32_t rxDropped = 0;
static portMUX_TYPE     rxMux     = portMUX_INITIALIZER_UNLOCKED;

// Watchdog + re-init state. lastRxMs is stamped by the receive callback
// (aligned 32-bit write — atomic on ESP32); reinitRequested is set from the
// WiFi event callback. Both are consumed on the main task.
static volatile uint32_t lastRxMs        = 0;
static volatile bool     reinitRequested = false;

// Broker status as last seen by the main loop; reported to senders in the
// application-level ACK. The RX callback must not touch mqttClient directly
// (ArduinoMqttClient is not thread-safe against the main loop).
static volatile bool gwMqttUp = false;

// Reply to a sensor with an application-level ACK. Runs in the WiFi task
// (called from the receive callback) — esp_now_send only queues the frame
// to the driver, so this is safe and keeps ACK latency at a few ms.
static void sendAckTo(const uint8_t* mac, uint16_t seq, uint8_t status) {
    if (!esp_now_is_peer_exist(mac)) {
        esp_now_peer_info_t peer = {};
        memcpy(peer.peer_addr, mac, 6);
        peer.channel = 0; // current channel
        peer.encrypt = false;
        if (esp_now_add_peer(&peer) != ESP_OK) {
            return; // peer table full (20 max) — sender will use its fallback
        }
    }
    EspNowAck ack = {};
    ack.magic  = ESPNOW_ACK_MAGIC;
    ack.seq    = seq;
    ack.status = status;
    esp_now_send(mac, (const uint8_t*)&ack, sizeof(ack));
}

// Runs in the WiFi task context — keep it short; copy, advance head, ACK.
static void onDataReceived(const uint8_t* mac, const uint8_t* data, int len) {
    if ((size_t)len != sizeof(EspNowPayload)) return;
    uint8_t status;
    portENTER_CRITICAL(&rxMux);
    uint8_t next = (uint8_t)((rxHead + 1) % ESPNOW_RX_QUEUE_LEN);
    if (next == rxTail) {
        rxDropped++; // queue full — drop this packet, report from main loop
        status = ESPNOW_ACK_QUEUE_FULL;
    } else {
        memcpy(&rxQueue[rxHead], data, sizeof(EspNowPayload));
        rxHead = next;
        status = gwMqttUp ? ESPNOW_ACK_OK : ESPNOW_ACK_MQTT_DOWN;
    }
    portEXIT_CRITICAL(&rxMux);
    lastRxMs = millis(); // RX callback is alive — feed the watchdog

    uint16_t seq;
    memcpy(&seq, data + offsetof(EspNowPayload, bootCount), sizeof(seq));
    sendAckTo(mac, seq, status);
}

// Tear down and bring the ESP-NOW receiver back up. Called after WiFi events
// that may have desynced the ESP-NOW driver, or when the RX watchdog expires.
// Runs on the main task so it is safe to call esp_now_deinit/init here.
static void reinitEspNowReceiver() {
    esp_now_deinit();
    lastRxMs = millis(); // pace watchdog retries even if the init below fails
    if (esp_now_init() != ESP_OK) {
        Serial.println("ESP-NOW: gateway re-init failed");
        return;
    }
    esp_now_register_recv_cb(onDataReceived);
    Serial.printf("ESP-NOW: gateway receiver re-initialised (channel %u)\n",
                  (unsigned)WiFi.channel());
}

// WiFi event callback — fires on the WiFi/system event task. Keep it short:
// just flag that a re-init is needed; the main loop will act on it.
static void onWifiEvent(WiFiEvent_t event) {
    switch (event) {
        case SYSTEM_EVENT_STA_CONNECTED:
        case SYSTEM_EVENT_STA_GOT_IP:
            reinitRequested = true;
            break;
        default:
            break;
    }
}

bool initEspNowGateway() {
    // WiFi must already be in WIFI_STA mode (done by setupWifi)
    if (esp_now_init() != ESP_OK) {
        Serial.println("ESP-NOW: gateway init failed");
        return false; // caller retries next cycle
    }
    esp_now_register_recv_cb(onDataReceived);
    WiFi.onEvent(onWifiEvent);
    lastRxMs = millis();
    Serial.println("ESP-NOW: gateway ready");
    return true;
}

// Call regularly from loop(). Handles deferred re-init requests from the WiFi
// event task and the RX watchdog. Cheap when nothing needs doing.
void espNowGatewayTick() {
    if (reinitRequested) {
        reinitRequested = false;
        Serial.println("ESP-NOW: WiFi reconnect detected — re-initialising receiver");
        reinitEspNowReceiver();
        return;
    }
    if (ESPNOW_RX_WATCHDOG_S > 0 && lastRxMs != 0) {
        uint32_t elapsed = millis() - lastRxMs; // unsigned wraparound safe
        if (elapsed > ESPNOW_RX_WATCHDOG_S * 1000UL) {
            Serial.printf("ESP-NOW: RX watchdog expired after %us — re-initialising\n",
                          (unsigned)(elapsed / 1000UL));
            reinitEspNowReceiver();
        }
    }
}

// Forward one dequeued packet to MQTT.
static void publishEspNowPacket(EspNowPayload& pkt) {
    pkt.roomName[sizeof(pkt.roomName) - 1] = '\0'; // guard against missing terminator

    char topic[TOPIC_BUF_LEN];

    if (!isnan(pkt.temperature)) {
        snprintf(topic, sizeof(topic), "%s%s%s", MQTT_TOPIC_USER, pkt.roomName, MQTT_TEMP_TOPIC);
        mqttSendFloat(topic, pkt.temperature);
    }
    if (!isnan(pkt.humidity)) {
        snprintf(topic, sizeof(topic), "%s%s%s", MQTT_TOPIC_USER, pkt.roomName, MQTT_HUMID_TOPIC);
        mqttSendFloat(topic, pkt.humidity);
    }
    if (pkt.batteryVolts > 0.0f) {
        snprintf(topic, sizeof(topic), "%s%s%s", MQTT_TOPIC_USER, pkt.roomName, MQTT_BATTERY_TOPIC);
        mqttSendFloat(topic, pkt.batteryVolts);
    }

    // Debug message published to the remote node's own debug topic
    // Add a timestamp (local time) so the retained debug message shows when
    // the packet was received by the gateway.
    char tsBuf[32];
    time_t now = time(nullptr);
    // Before the first NTP sync time() returns seconds since boot, not a real
    // date — treat anything before ~2020 as "no valid time yet".
    if (now > (time_t)1577836800) { // 2020-01-01 00:00:00 UTC
        struct tm timeinfo;
        localtime_r(&now, &timeinfo);
        strftime(tsBuf, sizeof(tsBuf), "%d/%m/%y %H:%M:%S", &timeinfo);
    } else {
        strncpy(tsBuf, "Time N/A", sizeof(tsBuf));
        tsBuf[sizeof(tsBuf) - 1] = '\0';
    }

    snprintf(debugBuf, sizeof(debugBuf),
             "%s | V%s | ESP-NOW [%s] T:%.1f H:%.0f%% Bat:%.2fV Boot:%u Success:%u GwCh:%u",
             tsBuf,
             FIRMWARE_VERSION,
             pkt.roomName, pkt.temperature, pkt.humidity,
             pkt.batteryVolts, pkt.bootCount, pkt.successCount,
             (unsigned)WiFi.channel());
    Serial.println(debugBuf);

    char dbgTopic[TOPIC_BUF_LEN];
    snprintf(dbgTopic, sizeof(dbgTopic), "%s%s%s", MQTT_TOPIC_USER, pkt.roomName, MQTT_DEBUG_TOPIC);
    mqttClient.beginMessage(dbgTopic, /*retain=*/true);
    mqttClient.print(debugBuf);
    mqttClient.endMessage();
}

void handleEspNowReceived() {
    // Refresh the broker-status flag the RX callback reports in its ACKs,
    // then hold queued packets while MQTT is down; forwarded on reconnect.
    gwMqttUp = mqttClient.connected();
    if (!gwMqttUp) return;

    static uint32_t reportedDrops = 0;
    if (rxDropped != reportedDrops) {
        snprintf(debugBuf, sizeof(debugBuf), "ESP-NOW: RX queue overflow — %u packet(s) dropped",
                 (unsigned)(rxDropped - reportedDrops));
        debugMessage(debugBuf, false);
        reportedDrops = rxDropped;
    }

    while (true) {
        EspNowPayload pkt;
        portENTER_CRITICAL(&rxMux);
        bool hasPkt = (rxHead != rxTail);
        if (hasPkt) {
            memcpy(&pkt, &rxQueue[rxTail], sizeof(EspNowPayload));
            rxTail = (uint8_t)((rxTail + 1) % ESPNOW_RX_QUEUE_LEN);
        }
        portEXIT_CRITICAL(&rxMux);
        if (!hasPkt) return;

        publishEspNowPacket(pkt);
    }
}

// ── Battery node sender ───────────────────────────────────────────────────

static volatile bool espNowSendDone = false;
static volatile bool espNowSendOk   = false;

static volatile bool     espNowAckReceived = false;
static volatile uint8_t  espNowAckStatus   = 0;
static volatile uint16_t espNowAckSeq      = 0;

static void onDataSent(const uint8_t* mac, esp_now_send_status_t status) {
    espNowSendOk   = (status == ESP_NOW_SEND_SUCCESS);
    espNowSendDone = true;
}

// Runs in the WiFi task on the battery node — records the gateway's
// application-level ACK. Status/seq are written before the flag so the
// polling loop never reads half-updated values.
static void onAckReceived(const uint8_t* mac, const uint8_t* data, int len) {
    if ((size_t)len != sizeof(EspNowAck)) return;
    if (memcmp(mac, ESPNOW_GATEWAY_MAC, 6) != 0) return;
    EspNowAck ack;
    memcpy(&ack, data, sizeof(ack));
    if (ack.magic != ESPNOW_ACK_MAGIC) return;
    espNowAckStatus   = ack.status;
    espNowAckSeq      = ack.seq;
    espNowAckReceived = true;
}

// Sender tuning (internal — not board-config tunables). A radio ACK normally
// arrives within ~10 ms, so a short per-channel timeout keeps a full
// 13-channel scan under ~2 s. The gateway replies with its application-level
// ACK straight from its receive callback, so that too arrives within a few ms.
static constexpr uint8_t  ESPNOW_MAX_CHANNEL        = 13;
static constexpr uint32_t ESPNOW_SCAN_TIMEOUT_MS    = 150;
static constexpr uint32_t ESPNOW_APP_ACK_TIMEOUT_MS = 300;

// One transmission burst on a single channel. On radio ACK, waits briefly for
// the gateway's application-level ACK and maps its status to a send result.
static EspNowSendResult trySendOnChannel(const EspNowPayload& payload, uint8_t channel,
                                         int attempts, uint32_t timeoutMs) {
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);

    for (int attempt = 1; attempt <= attempts; attempt++) {
        espNowSendDone    = false;
        espNowSendOk      = false;
        espNowAckReceived = false;
        if (esp_now_send(ESPNOW_GATEWAY_MAC, (const uint8_t*)&payload, sizeof(payload)) != ESP_OK) {
            // Queueing failed — no callback will fire, skip the ACK wait
            Serial.printf("ESP-NOW: esp_now_send error (ch %u, attempt %d)\n", channel, attempt);
        } else {
            // Block until radio ACK or timeout
            uint32_t deadline = millis() + timeoutMs;
            while (!espNowSendDone && (long)(millis() - deadline) < 0) {
                delay(1);
            }
        }
        if (espNowSendOk) {
            // Frame reached the gateway's radio — now wait for its firmware
            // to confirm the packet was queued for MQTT forwarding.
            uint32_t deadline = millis() + ESPNOW_APP_ACK_TIMEOUT_MS;
            while (!espNowAckReceived && (long)(millis() - deadline) < 0) {
                delay(1);
            }
            if (espNowAckReceived && espNowAckSeq == payload.bootCount) {
                switch (espNowAckStatus) {
                    case ESPNOW_ACK_OK:         return ESPNOW_SEND_OK;
                    case ESPNOW_ACK_MQTT_DOWN:  return ESPNOW_SEND_OK_QUEUED;
                    case ESPNOW_ACK_QUEUE_FULL: return ESPNOW_SEND_QUEUE_FULL;
                    default:                    return ESPNOW_SEND_NO_APP_ACK;
                }
            }
            return ESPNOW_SEND_NO_APP_ACK;
        }
        if (attempt < attempts) delay(200); // brief pause before retry
    }
    return ESPNOW_SEND_FAIL;
}

EspNowSendResult espNowSend(const EspNowPayload& payload, uint8_t& channel) {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    delay(100);

    if (esp_now_init() != ESP_OK) {
        Serial.println("ESP-NOW: sender init failed");
        return ESPNOW_SEND_FAIL;
    }
    esp_now_register_send_cb(onDataSent);
    esp_now_register_recv_cb(onAckReceived);

    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, ESPNOW_GATEWAY_MAC, 6);
    peer.channel = 0; // 0 = follow the current radio channel (lets the scan below retune)
    peer.encrypt = false;
    esp_now_add_peer(&peer);

    EspNowSendResult result = trySendOnChannel(payload, channel, 3, ESPNOW_SEND_TIMEOUT_MS);
    if (result == ESPNOW_SEND_FAIL) {
        // No radio ACK — the gateway may have moved channel (router reboot,
        // DFS, or in mesh networks the sensor may associate with a node on a
        // different channel than the gateway). A quick all-channel scan costs
        // ~2 s at most — far cheaper than the WiFi+MQTT fallback.
        Serial.printf("ESP-NOW: no ACK on cached channel %u — scanning all channels\n", channel);
        for (uint8_t ch = 1; ch <= ESPNOW_MAX_CHANNEL; ch++) {
            if (ch == channel) continue;
            EspNowSendResult r = trySendOnChannel(payload, ch, 1, ESPNOW_SCAN_TIMEOUT_MS);
            if (r != ESPNOW_SEND_FAIL) {
                Serial.printf("ESP-NOW: gateway found on channel %u\n", ch);
                channel = ch; // caller re-caches in RTC memory
                result  = r;
                break;
            }
        }
    }

    if (result == ESPNOW_SEND_OK) {
        Serial.printf("ESP-NOW: send OK (channel %u)\n", channel);
    } else {
        Serial.printf("ESP-NOW: send result %d (channel %u)\n", (int)result, channel);
    }

    esp_now_deinit();
    return result;
}

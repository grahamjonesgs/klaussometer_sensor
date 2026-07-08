#ifndef ESPNOW_H
#define ESPNOW_H

#include <stdint.h>

// Payload transmitted by a battery node to the ESP-NOW gateway.
// All sensor fields are present in every packet; NAN signals "not available".
struct __attribute__((packed)) EspNowPayload {
    char     roomName[16];   // BoardConfig.roomName, null-terminated
    float    temperature;    // °C  (NAN if unavailable)
    float    humidity;       // %RH (NAN if unavailable)
    float    batteryVolts;   // V   (0.0 if unavailable)
    uint16_t bootCount;
    uint16_t successCount;
};

// ── Gateway (receiver) ────────────────────────────────────────────────────
// Call initEspNowGateway() once after WiFi is connected (before MQTT is
// required — received packets are queued until the broker connection is up).
// Returns false if the ESP-NOW driver failed to initialise; retry next cycle.
// Call handleEspNowReceived() regularly from loop() to forward queued
// packets to MQTT — safe to call even when no packet has arrived.
// Call espNowGatewayTick() regularly from loop() to run the RX watchdog and
// re-initialise the ESP-NOW receiver after WiFi reconnect events.
bool initEspNowGateway();
void handleEspNowReceived();
void espNowGatewayTick();

// ── Battery node (sender) ─────────────────────────────────────────────────
// Sends the payload to ESPNOW_GATEWAY_MAC on the given channel, blocking
// until an ACK arrives or ESPNOW_SEND_TIMEOUT_MS elapses (3 attempts). If
// the cached channel gets no ACK, all 2.4 GHz channels are scanned with a
// short timeout; on success `channel` is updated to the discovered channel
// so the caller can re-cache it in RTC memory. Cleans up esp_now on return.
// channel: in — WiFi channel cached in RTC memory; out — channel that worked.
// Returns true if any send attempt received a MAC-level ACK from the gateway.
bool espNowSend(const EspNowPayload& payload, uint8_t& channel);

#endif // ESPNOW_H

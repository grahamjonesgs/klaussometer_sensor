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

// Application-level ACK sent by the gateway back to the battery node after a
// payload arrives. The radio's MAC-level ACK only proves the frame reached
// the gateway's WiFi hardware; this packet confirms the gateway firmware
// accepted it into the MQTT forwarding queue. Distinguished from
// EspNowPayload by size, so old/new firmware mixes are ignored cleanly —
// flash the gateway BEFORE the battery nodes.
struct __attribute__((packed)) EspNowAck {
    uint32_t magic;   // ESPNOW_ACK_MAGIC — guards against foreign packets
    uint16_t seq;     // echo of EspNowPayload.bootCount
    uint8_t  status;  // EspNowAckStatus
};

static constexpr uint32_t ESPNOW_ACK_MAGIC = 0x4B414C4B; // "KLAK"

enum EspNowAckStatus : uint8_t {
    ESPNOW_ACK_OK         = 0, // queued on the gateway, broker connected
    ESPNOW_ACK_MQTT_DOWN  = 1, // queued; broker currently down, forwarded when it returns
    ESPNOW_ACK_QUEUE_FULL = 2, // dropped — gateway RX queue overflowed
};

// Outcome of one espNowSend() call, from the sender's point of view.
enum EspNowSendResult : uint8_t {
    ESPNOW_SEND_OK,         // gateway confirmed: queued and broker connected
    ESPNOW_SEND_OK_QUEUED,  // gateway holds the packet; forwards when broker returns
    ESPNOW_SEND_NO_APP_ACK, // radio ACK but no gateway confirmation (old gateway fw, wedged RX, or lost reply)
    ESPNOW_SEND_QUEUE_FULL, // gateway received but dropped the packet
    ESPNOW_SEND_FAIL,       // no radio ACK on any channel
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
// until a radio ACK arrives or ESPNOW_SEND_TIMEOUT_MS elapses (3 attempts),
// then waits briefly for the gateway's application-level ACK confirming the
// packet was queued for MQTT. If the cached channel gets no radio ACK, all
// 2.4 GHz channels are scanned with a short timeout; whenever a radio ACK is
// obtained, `channel` is updated so the caller can re-cache it in RTC memory.
// Cleans up esp_now on return.
// channel: in — WiFi channel cached in RTC memory; out — channel that worked.
EspNowSendResult espNowSend(const EspNowPayload& payload, uint8_t& channel);

#endif // ESPNOW_H

#include "globals.h"
#include "espnow.h"
#include "ir_ac.h"
#include "network.h"
#include "ota.h"
#include "sensors.h"
#include <WiFi.h>

// Global definitions (extern-declared in globals.h)
RTC_DATA_ATTR int      bootCount        = 0;
RTC_DATA_ATTR int      successCount     = 0;
RTC_DATA_ATTR float    lastVolts        = 0.0f;
RTC_DATA_ATTR uint8_t  rtcWifiChannel   = 0;        // ESP-NOW WiFi channel; 0 = not yet discovered
RTC_DATA_ATTR uint32_t secondsSinceOta  = ESPNOW_OTA_INTERVAL_S; // force OTA check on first boot
RTC_DATA_ATTR uint32_t rtcLastSleepS    = 0; // actual duration of the previous deep sleep

BoardConfig boardConfig;
char macAddress[18];

char temperatureTopic[TOPIC_BUF_LEN];
char humidityTopic[TOPIC_BUF_LEN];
char debugTopic[TOPIC_BUF_LEN];
char batteryTopic[TOPIC_BUF_LEN];
char co2Topic[TOPIC_BUF_LEN];
char pm1Topic[TOPIC_BUF_LEN];
char pm25Topic[TOPIC_BUF_LEN];
char pm10Topic[TOPIC_BUF_LEN];
char jsyVoltageTopic[TOPIC_BUF_LEN];
char jsyCurrentTopic[TOPIC_BUF_LEN];
char jsyPowerTopic[TOPIC_BUF_LEN];
char jsyPfTopic[TOPIC_BUF_LEN];
char jsyFreqTopic[TOPIC_BUF_LEN];
char jsyEnergyTopic[TOPIC_BUF_LEN];
char jsyDailyEnergyTopic[TOPIC_BUF_LEN];
char acCommandTopic[TOPIC_BUF_LEN];

WiFiClient espClient;
MqttClient mqttClient(espClient);
WebServer  webServer(80);
DHT*       dht = nullptr;

unsigned long lastReadingTime = 0;
float         lastTemp        = 0.0f;
float         lastHumid       = 0.0f;
char          lastReadingTimeStr[50] = "N/A";
char          debugBuf[256];
char          batteryMessage[256] = "";

Pms5003Data lastPmsData   = {};
Scd41Data   lastScd41Data = {};
Jsy194gData lastJsyData   = {};

static double        dayStartEnergy = -1.0; // -1 = not yet initialised (first boot)
static int           lastTmYday     = -1;   // -1 = not yet initialised (first boot)
// Sentinel: first PMS read fires after PMS5003_WARMUP_MS (not a full interval) from boot
static unsigned long lastPmsReadMs  = 0UL - (PMS5003_READ_INTERVAL_MS - PMS5003_WARMUP_MS);
static bool          pmsPoweredOn   = true; // true on boot (sensor starts powered)

// NTP settings (used only in loop)
static const char* const ntpServer = "pool.ntp.org";

// Mains boards: wait this long before retrying after a WiFi or MQTT
// connection failure, instead of a full timeToSleep cycle. Keeps recovery
// fast when this board boots before the router/broker after a power cut.
static constexpr unsigned long CONNECT_RETRY_WAIT_MS = 15000UL;

// ---------------------------------------------------------------------------

void loadBoardConfig() {
    strncpy(macAddress, WiFi.macAddress().c_str(), sizeof(macAddress) - 1);
    macAddress[sizeof(macAddress) - 1] = '\0';
    snprintf(debugBuf, sizeof(debugBuf), "Board MAC Address: %s", macAddress);
    Serial.println(debugBuf); // debugMessage not yet usable (no MQTT topic set)
    boardConfig = getBoardConfig(macAddress);

    // Always-present topics
    snprintf(temperatureTopic, sizeof(temperatureTopic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_TEMP_TOPIC);
    snprintf(humidityTopic,    sizeof(humidityTopic),    "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_HUMID_TOPIC);
    snprintf(debugTopic,       sizeof(debugTopic),       "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_DEBUG_TOPIC);
    snprintf(batteryTopic,     sizeof(batteryTopic),     "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_BATTERY_TOPIC);

    // Sensor-specific topics
    if (boardConfig.sensors & SENSOR_SCD41) {
        snprintf(co2Topic, sizeof(co2Topic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_CO2_TOPIC);
    }
    if (boardConfig.sensors & SENSOR_PMS5003) {
        snprintf(pm1Topic,  sizeof(pm1Topic),  "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_PM1_TOPIC);
        snprintf(pm25Topic, sizeof(pm25Topic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_PM25_TOPIC);
        snprintf(pm10Topic, sizeof(pm10Topic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_PM10_TOPIC);
    }
    if (boardConfig.sensors & SENSOR_IR_AC) {
        snprintf(acCommandTopic, sizeof(acCommandTopic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_IR_AC_TOPIC);
    }

    if (boardConfig.sensors & SENSOR_JSY194G) {
        snprintf(jsyVoltageTopic, sizeof(jsyVoltageTopic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_VOLTAGE_TOPIC);
        snprintf(jsyCurrentTopic, sizeof(jsyCurrentTopic), "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_CURRENT_TOPIC);
        snprintf(jsyPowerTopic,   sizeof(jsyPowerTopic),   "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_POWER_TOPIC);
        snprintf(jsyPfTopic,      sizeof(jsyPfTopic),      "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_PF_TOPIC);
        snprintf(jsyFreqTopic,    sizeof(jsyFreqTopic),    "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_FREQ_TOPIC);
        snprintf(jsyEnergyTopic,       sizeof(jsyEnergyTopic),       "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_ENERGY_TOPIC);
        snprintf(jsyDailyEnergyTopic,  sizeof(jsyDailyEnergyTopic),  "%s%s%s", MQTT_TOPIC_USER, boardConfig.roomName, MQTT_JSY_DAILY_ENERGY_TOPIC);
    }

    // Create DHT object now that the correct pin is known
    if (boardConfig.sensors & SENSOR_DHT) {
        dht = new DHT(boardConfig.dhtDataPin, boardConfig.dhtType);
    }
}

void deepSleep(int sleepSeconds) {
    rtcLastSleepS = (uint32_t)sleepSeconds; // used for OTA interval accounting
    esp_sleep_enable_timer_wakeup((uint64_t)sleepSeconds * MICROSECONDS_IN_SECOND);
    snprintf(debugBuf, sizeof(debugBuf), "Entering deep sleep for %d seconds...", sleepSeconds);
    debugMessage(debugBuf, false);
    WiFi.disconnect();
    esp_deep_sleep_start();
}

// ---------------------------------------------------------------------------

void setup() {
    bootCount++;
    Serial.begin(115200);
    loadBoardConfig();

    // Validate configuration — warn about combinations that cannot work correctly
    if (boardConfig.isBatteryPowered && (boardConfig.sensors & SENSOR_PMS5003)) {
        Serial.println("CONFIG WARNING: PMS5003 is not supported on battery-powered boards. "
                       "The sensor requires a 30-second warm-up that is incompatible with deep sleep. "
                       "Remove SENSOR_PMS5003 from this board's config.");
    }
    if (boardConfig.isBatteryPowered && (boardConfig.sensors & SENSOR_JSY194G)) {
        Serial.println("CONFIG WARNING: JSY-MK-194G is not supported on battery-powered boards. "
                       "Modbus RTU over UART is incompatible with deep sleep wake cycles. "
                       "Remove SENSOR_JSY194G from this board's config.");
    }

    if (boardConfig.sensors & SENSOR_DHT) {
        if (boardConfig.dhtGndPin > 0) {
            pinMode(boardConfig.dhtGndPin, OUTPUT);
            digitalWrite(boardConfig.dhtGndPin, LOW);    // GPIO as GND substitute
        }
        if (boardConfig.dhtPowerPin > 0) {
            pinMode(boardConfig.dhtPowerPin, OUTPUT);
            digitalWrite(boardConfig.dhtPowerPin, HIGH); // Power on early to warm up
        }
        dht->begin();
    }

    if (boardConfig.sensors & SENSOR_PMS5003) {
        Serial2.begin(9600, SERIAL_8N1, boardConfig.pmsRxPin, boardConfig.pmsTxPin);
        if (boardConfig.pmsPowerPin >= 0) {
            pinMode(boardConfig.pmsPowerPin, OUTPUT);
            digitalWrite(boardConfig.pmsPowerPin, HIGH);
        }
    }

    if (boardConfig.sensors & SENSOR_SCD41) {
        initScd41(boardConfig.i2cSdaPin, boardConfig.i2cSclPin);
    }

    if (boardConfig.sensors & SENSOR_SHT40) {
        initSht40(boardConfig.i2cSdaPin, boardConfig.i2cSclPin);
    }

    if (boardConfig.sensors & SENSOR_JSY194G) {
        Serial1.begin(9600, SERIAL_8N1, boardConfig.jsyRxPin, boardConfig.jsyTxPin);
        if (boardConfig.jsyDePin >= 0) {
            pinMode(boardConfig.jsyDePin, OUTPUT);
            digitalWrite(boardConfig.jsyDePin, LOW); // Default: receive mode
        }
    }

    if (boardConfig.sensors & SENSOR_IR_AC) {
        initIrAc(boardConfig.irTxPin);
    }

    mqttClient.setUsernamePassword(MQTT_USER, MQTT_PASSWORD);

    // Set MQTT message callback once — fires whenever a subscribed message arrives
    if (boardConfig.sensors & SENSOR_IR_AC) {
        mqttClient.onMessage([](int /*messageSize*/) {
            static const char* const modeNames[] = { "cool", "heat", "auto", "fan", "dry" };
            static const char* const fanNames[]  = { "auto", "low",  "med",  "high", "turbo" };

            // Read topic and payload
            String topic = mqttClient.messageTopic();
            char payload[128] = {};
            int i = 0;
            while (mqttClient.available() && i < (int)sizeof(payload) - 1) {
                payload[i++] = (char)mqttClient.read();
            }

            snprintf(debugBuf, sizeof(debugBuf), "IR: received on %s: \"%s\"",
                     topic.c_str(), payload);
            debugMessage(debugBuf, false);

            // ── AC command ───────────────────────────────────────────────────
            if (topic == acCommandTopic) {
                // Persistent AC state — updated incrementally by each message
                static bool    acPower = false;
                static uint8_t acTemp  = 24;
                static AcMode  acMode  = AC_MODE_COOL;
                static AcFan   acFan   = AC_FAN_AUTO;

                if (parseSamsungAcPayload(payload, acPower, acTemp, acMode, acFan)) {
                    sendSamsungAcCommand(acPower, acTemp, acMode, acFan);
                    snprintf(debugBuf, sizeof(debugBuf),
                             "IR AC: sending - power=%s temp=%u C mode=%s fan=%s",
                             acPower ? "on" : "off", acTemp,
                             modeNames[acMode], fanNames[acFan]);
                    debugMessage(debugBuf, false);
                } else {
                    snprintf(debugBuf, sizeof(debugBuf),
                             "IR AC: payload not parsed — no valid fields in \"%s\"", payload);
                    debugMessage(debugBuf, false);
                }
            }
        });
    }
}

void loop() {
    // ── ESP-NOW sender path (battery boards using ESP-NOW) ──────────────────
    // Reads sensors, transmits via ESP-NOW, optionally checks OTA, then sleeps.
    // This path never connects to WiFi for sensor data, saving ~95% of battery.
    if (boardConfig.isBatteryPowered && boardConfig.useEspNow) {
        EspNowPayload payload = {};
        strncpy(payload.roomName, boardConfig.roomName, sizeof(payload.roomName) - 1);
        payload.temperature  = NAN;
        payload.humidity     = NAN;
        payload.batteryVolts = 0.0f;
        payload.bootCount    = (uint16_t)bootCount;
        payload.successCount = (uint16_t)successCount;

        bool dhtOk = true;
        if (boardConfig.sensors & SENSOR_DHT) {
            SensorData reading = readDhtSensor();
            if (reading.success) {
                payload.temperature = reading.temperature;
                payload.humidity    = reading.humidity;
                successCount++;
                payload.successCount = (uint16_t)successCount;
            } else {
                dhtOk = false;
            }
        }

        if (boardConfig.sensors & SENSOR_SHT40) {
            SensorData reading = readSht40();
            if (reading.success) {
                payload.temperature = reading.temperature;
                payload.humidity    = reading.humidity;
                successCount++;
                payload.successCount = (uint16_t)successCount;
            } else {
                dhtOk = false; // reuse flag — causes short retry sleep on failure
            }
        }

        if (boardConfig.battPin > 0) {
            payload.batteryVolts = readBatteryVoltage();
        }

        // Connect to WiFi when channel is unknown (first ever boot) or it is
        // time for an OTA check. Both cases read the current channel from the
        // AP association and cache it in RTC memory so subsequent boots skip WiFi.
        // Accumulate the previous sleep's real duration (a failed read/send
        // sleeps ESPNOW_RETRY_SLEEP_S, not timeToSleep).
        secondsSinceOta += rtcLastSleepS;
        bool otaDue    = (secondsSinceOta >= ESPNOW_OTA_INTERVAL_S);
        bool needsWifi = (rtcWifiChannel == 0) || otaDue;
        if (needsWifi) {
            if (setupWifi()) {
                uint8_t ch = (uint8_t)WiFi.channel();
                if (ch > 0) {
                    rtcWifiChannel = ch;
                    Serial.printf("ESP-NOW: WiFi channel cached: %u\n", ch);
                }
                if (otaDue) {
                    checkForUpdates();
                    secondsSinceOta = 0;
                }
            }
            WiFi.disconnect(true); // true = also disable WiFi radio
        }

        bool espNowOk = true; // not a failure if channel not yet known (first boot)
        if (rtcWifiChannel > 0) {
            uint8_t channel = rtcWifiChannel;
            EspNowSendResult sendResult = espNowSend(payload, channel);
            // ESPNOW_SEND_OK_QUEUED counts as delivered: the gateway holds the
            // packet and forwards it as soon as its broker connection returns.
            espNowOk = (sendResult == ESPNOW_SEND_OK || sendResult == ESPNOW_SEND_OK_QUEUED);
            if (channel != rtcWifiChannel) {
                // Gateway was found by the channel scan — cache the new channel
                rtcWifiChannel = channel;
                Serial.printf("ESP-NOW: channel re-cached: %u\n", channel);
            }
            if (!espNowOk) {
                if (sendResult == ESPNOW_SEND_FAIL) {
                    // No radio ACK on any channel — the gateway is down or out
                    // of range. Clear the cached channel so the next boot
                    // reconnects to WiFi and rediscovers it.
                    rtcWifiChannel = 0;
                    Serial.println("ESP-NOW: send failed — attempting WiFi/MQTT fallback");
                } else {
                    // Radio reached the gateway but its firmware did not confirm
                    // delivery (queue full, wedged receiver, or pre-ACK firmware).
                    // The channel is proven correct — keep it cached and deliver
                    // this reading via WiFi instead.
                    Serial.printf("ESP-NOW: gateway did not confirm delivery (result %d) — WiFi/MQTT fallback\n",
                                  (int)sendResult);
                }
                // espNowSend() uses esp_wifi_set_channel() which corrupts the TCP stack;
                // a full radio reset is needed before regular WiFi/MQTT will work reliably.
                WiFi.mode(WIFI_OFF);
                delay(500);
                if (setupWifi()) {
                    if (sendResult == ESPNOW_SEND_FAIL) {
                        // Only re-learn the channel from our own association when
                        // it is actually unknown; a confirmed-good ESP-NOW channel
                        // beats the AP channel (they can differ on mesh networks).
                        uint8_t ch = (uint8_t)WiFi.channel();
                        if (ch > 0) {
                            rtcWifiChannel = ch;
                            Serial.printf("ESP-NOW: WiFi channel re-cached: %u\n", ch);
                        }
                    }
                    mqttClient.stop(); // close any stale socket before opening a fresh one
                    if (mqttReconnect()) {
                        if (!isnan(payload.temperature))
                            mqttSendFloat(temperatureTopic, payload.temperature);
                        if (!isnan(payload.humidity))
                            mqttSendFloat(humidityTopic, payload.humidity);
                        if (payload.batteryVolts > 0.0f)
                            mqttSendFloat(batteryTopic, payload.batteryVolts);
                        snprintf(debugBuf, sizeof(debugBuf),
                                 "ESP-NOW fallback via WiFi | T:%.1f H:%.0f%% Bat:%.2fV Boot:%u",
                                 payload.temperature, payload.humidity, payload.batteryVolts, bootCount);
                        debugMessage(debugBuf, true);
                        espNowOk = true; // data delivered — sleep normal interval
                    }
                    mqttClient.flush(); // ensure all messages are transmitted before closing
                    mqttClient.stop(); // close MQTT socket cleanly before radio goes down
                    WiFi.disconnect(true);
                }
            }
        } else {
            Serial.println("ESP-NOW: channel not yet known — skipping send this boot");
        }

        // Retry sooner if DHT read or ESP-NOW send failed; otherwise normal interval
        int sleepSecs = (dhtOk && espNowOk) ? boardConfig.timeToSleep : ESPNOW_RETRY_SLEEP_S;
        deepSleep(sleepSecs);
        return; // deepSleep() does not return; this line is for clarity
    }

    // ── Normal path (mains boards and WiFi-connected battery boards) ─────────
    // For mains-powered devices, wait until the next reading time.
    // Skip the wait on the very first run (lastReadingTime == 0).
    if (!boardConfig.isBatteryPowered && lastReadingTime > 0) {
        unsigned long nextReadingTime = lastReadingTime + (boardConfig.timeToSleep * 1000UL);
        while ((long)(millis() - nextReadingTime) < 0) {
            mqttClient.poll(); // process incoming subscribed messages (e.g. IR AC commands)
            if (boardConfig.isEspNowGateway) {
                handleEspNowReceived();
                espNowGatewayTick();
            }
            // Power on PMS5003 early so laser stabilizes before its scheduled read
            if ((boardConfig.sensors & SENSOR_PMS5003) && boardConfig.pmsPowerPin >= 0) {
                unsigned long nextPmsRead = lastPmsReadMs + PMS5003_READ_INTERVAL_MS;
                unsigned long pmsOnAt     = nextPmsRead   - PMS5003_WARMUP_MS;
                if ((long)(millis() - pmsOnAt) >= 0 && !pmsPoweredOn) {
                    digitalWrite(boardConfig.pmsPowerPin, HIGH);
                    pmsPoweredOn = true;
                }
            }
            webServer.handleClient();
            delay(WEB_SERVER_POLL_INTERVAL_MS);
        }
    }

    if (!setupWifi()) {
        if (boardConfig.isBatteryPowered) {
            deepSleep(boardConfig.timeToSleep);
        } else {
            debugMessage("Failed to connect to WiFi, retrying shortly...", false);
            // Retry sooner than a full cycle — after a power cut this board
            // typically boots before the router/AP has finished coming up.
            lastReadingTime = millis() - (boardConfig.timeToSleep * 1000UL) + CONNECT_RETRY_WAIT_MS;
            return;
        }
    }

    // OTA: check on first boot, then every 5 minutes
    static bool          otaChecked      = false;
    static unsigned long lastOtaCheckMs  = 0;
    if (!otaChecked || millis() - lastOtaCheckMs >= OTA_CHECK_INTERVAL_MS) {
        checkForUpdates();
        otaChecked     = true;
        lastOtaCheckMs = millis();
    }

    // ESP-NOW gateway: initialise once WiFi is up — deliberately before the
    // MQTT connect so packets arriving while the broker is still unreachable
    // (e.g. both rebooting after a power cut) are queued rather than lost.
    if (boardConfig.isEspNowGateway) {
        static bool espNowReady = false;
        if (!espNowReady) {
            espNowReady = initEspNowGateway();
        }
    }

    if (!mqttClient.connected()) {
        if (!mqttReconnect()) {
            if (boardConfig.isBatteryPowered) {
                deepSleep(boardConfig.timeToSleep);
            }
            debugMessage("MQTT broker unreachable, retrying shortly...", false);
            // Retry sooner than a full cycle; queued ESP-NOW packets are held
            // by handleEspNowReceived() until the broker connection returns.
            lastReadingTime = millis() - (boardConfig.timeToSleep * 1000UL) + CONNECT_RETRY_WAIT_MS;
            return;
        }
        // Re-subscribe after every (re)connect — subscriptions are lost on disconnect
        if (boardConfig.sensors & SENSOR_IR_AC) {
            mqttClient.subscribe(acCommandTopic);
        }
    }

    // NTP: configure once — the ESP32 NTP client resyncs automatically in the background
    static bool ntpStarted = false;
    if (!ntpStarted) {
        configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, ntpServer);
        ntpStarted = true;
    }

    // Get current time from NTP
    char timeBuffer[50];
    struct tm timeinfo;
    bool timeValid = getLocalTime(&timeinfo);
    if (!timeValid) {
        strncpy(timeBuffer, "Time Error", sizeof(timeBuffer) - 1);
    } else {
        strftime(timeBuffer, sizeof(timeBuffer) - 1, "%d/%m/%y %H:%M:%S", &timeinfo);
    }

    // Stamp start of this cycle so the next wait interval is measured from here,
    // not from after sensor reads complete (avoids cumulative drift).
    if (!boardConfig.isBatteryPowered) {
        lastReadingTime = millis();
    }

    // Read DHT sensor if present
    if (boardConfig.sensors & SENSOR_DHT) {
        SensorData reading = readDhtSensor();
        if (!reading.success) {
            snprintf(debugBuf, sizeof(debugBuf), "%s DHT read failed after %d retries.", timeBuffer, DHT_RETRIES);
            debugMessage(debugBuf, true);
            if (boardConfig.isBatteryPowered) {
                deepSleep(boardConfig.timeToSleep);
            }
            // On mains boards: log and continue — other sensors (SCD41 etc.) are still read
        } else {
            successCount++;
            lastTemp  = reading.temperature;
            lastHumid = reading.humidity;
            strncpy(lastReadingTimeStr, timeBuffer, sizeof(lastReadingTimeStr) - 1);
            lastReadingTimeStr[sizeof(lastReadingTimeStr) - 1] = '\0';
            // Only publish DHT temp/humidity if SCD41 is absent; SCD41 is more accurate
            if (!(boardConfig.sensors & SENSOR_SCD41)) {
                mqttSendFloat(temperatureTopic, reading.temperature);
                mqttSendFloat(humidityTopic,    reading.humidity);
            }
        }
    }

    // Read SHT40 sensor if present
    if (boardConfig.sensors & SENSOR_SHT40) {
        SensorData reading = readSht40();
        if (!reading.success) {
            snprintf(debugBuf, sizeof(debugBuf), "%s SHT40 read failed.", timeBuffer);
            debugMessage(debugBuf, true);
            if (boardConfig.isBatteryPowered) {
                deepSleep(boardConfig.timeToSleep);
            }
        } else {
            successCount++;
            lastTemp  = reading.temperature;
            lastHumid = reading.humidity;
            strncpy(lastReadingTimeStr, timeBuffer, sizeof(lastReadingTimeStr) - 1);
            lastReadingTimeStr[sizeof(lastReadingTimeStr) - 1] = '\0';
            mqttSendFloat(temperatureTopic, reading.temperature);
            mqttSendFloat(humidityTopic,    reading.humidity);
        }
    }

    // Read and publish battery voltage
    // Skip if voltage rose since last reading — indicates board is charging/plugged in.
    batteryMessage[0] = '\0';
    if (boardConfig.isBatteryPowered && boardConfig.battPin > 0) {
        float prevVolts = lastVolts;  // RTC value from previous wake (0 on first boot)
        lastVolts = readBatteryVoltage();
        bool likelyCharging = (prevVolts > 0.0f) && (lastVolts - prevVolts > BATT_RISING_DELTA_V);
        if (!likelyCharging) {
            snprintf(batteryMessage, sizeof(batteryMessage), " | Bat: %.2fV", lastVolts);
            mqttSendFloat(batteryTopic, lastVolts);
        }
    }

    // Send temperature/humidity summary debug message
    if ((boardConfig.sensors & SENSOR_DHT) || (boardConfig.sensors & SENSOR_SHT40)) {
        char mqttMessage[256];
        snprintf(mqttMessage, sizeof(mqttMessage), "%s | T: %.1f | H: %.0f%s | Boot: %d | Success: %d",
                 timeBuffer, lastTemp, lastHumid, batteryMessage, bootCount, successCount);
        debugMessage(mqttMessage, true);
    }

    // Read PMS5003 on its own 5-minute cycle to preserve laser lifespan
    if ((boardConfig.sensors & SENSOR_PMS5003) &&
            (millis() - lastPmsReadMs >= PMS5003_READ_INTERVAL_MS)) {
        Pms5003Data pms = readPms5003();
        lastPmsReadMs = millis(); // reset interval regardless of success/fail
        if (!pms.success) {
            debugMessage("PMS5003 read failed.", false);
        } else {
            lastPmsData = pms;
            mqttSendFloat(pm1Topic,  pms.pm1);
            mqttSendFloat(pm25Topic, pms.pm25);
            mqttSendFloat(pm10Topic, pms.pm10);
            snprintf(debugBuf, sizeof(debugBuf),
                     "%s | PM1: %.0f | PM2.5: %.0f | PM10: %.0f | CF1 PM1: %.0f | CF1 PM2.5: %.0f | CF1 PM10: %.0f",
                     timeBuffer, pms.pm1, pms.pm25, pms.pm10, pms.pm1Std, pms.pm25Std, pms.pm10Std);
            debugMessage(debugBuf, false);
        }
        // Power off after read to preserve laser lifespan
        if (boardConfig.pmsPowerPin >= 0 && !boardConfig.isBatteryPowered) {
            digitalWrite(boardConfig.pmsPowerPin, LOW);
            pmsPoweredOn = false;
        }
    }

    // Read SCD41 CO2 sensor if present
    if (boardConfig.sensors & SENSOR_SCD41) {
        Scd41Data scd = readScd41();
        if (!scd.success) {
            debugMessage("SCD41 read failed.", false);
        } else {
            lastScd41Data = scd;
            mqttSendFloat(co2Topic, scd.co2);
            // SCD41 is preferred for temperature and humidity; also used as fallback if no DHT
            lastTemp  = scd.temperature;
            lastHumid = scd.humidity;
            strncpy(lastReadingTimeStr, timeBuffer, sizeof(lastReadingTimeStr) - 1);
            lastReadingTimeStr[sizeof(lastReadingTimeStr) - 1] = '\0';
            mqttSendFloat(temperatureTopic, scd.temperature);
            mqttSendFloat(humidityTopic,    scd.humidity);
            snprintf(debugBuf, sizeof(debugBuf), "%s | CO2: %.0f ppm | T: %.1f | H: %.0f",
                     timeBuffer, scd.co2, scd.temperature, scd.humidity);
            debugMessage(debugBuf, false);
        }
    }

    // Read JSY-MK-194G AC power meter if present
    if (boardConfig.sensors & SENSOR_JSY194G) {
        Jsy194gData jsy = readJsy194g();
        if (!jsy.success) {
            debugMessage("JSY-MK-194G read failed.", false);
        } else {
            lastJsyData = jsy;
            mqttSendFloat(jsyVoltageTopic, jsy.voltage);
            mqttSendFloat(jsyCurrentTopic, jsy.current);
            mqttSendFloat(jsyPowerTopic,   jsy.power);
            mqttSendFloat(jsyPfTopic,      jsy.powerFactor);
            mqttSendFloat(jsyFreqTopic,    jsy.frequency);
            mqttSendFloat(jsyEnergyTopic,  jsy.energy);

            // Daily kWh delta — only published when NTP time is valid
            float dailyKwh = 0.0f;
            if (timeValid) {
                int todayYday = timeinfo.tm_yday;
                if (lastTmYday == -1 || todayYday != lastTmYday) {
                    dayStartEnergy = jsy.energy;
                    lastTmYday     = todayYday;
                }
                dailyKwh = jsy.energy - dayStartEnergy;
                if (dailyKwh < 0.0f) dailyKwh = 0.0f; // guard against meter reset/rollover
                mqttSendFloat(jsyDailyEnergyTopic, dailyKwh);
            }
            snprintf(debugBuf, sizeof(debugBuf),
                     "%s | V: %.1fV | I: %.2fA | P: %.1fW | PF: %.2f | F: %.1fHz | E: %.3fkWh | Day: %.3fkWh",
                     timeBuffer, jsy.voltage, jsy.current, jsy.power, jsy.powerFactor, jsy.frequency, jsy.energy, dailyKwh);
            debugMessage(debugBuf, false);
        }
    }

    // Process any ESP-NOW packets that arrived during this cycle's sensor reads
    if (boardConfig.isEspNowGateway) {
        handleEspNowReceived();
        espNowGatewayTick();
    }

    if (boardConfig.isBatteryPowered) {
        delay(1000); // Allow messages to transmit before sleeping
        deepSleep(boardConfig.timeToSleep);
    }
}

/*
 * SMS Gateway for ESP32 with SIM800
 * Integrated with ServerBootShutdownManagement project
 * 
 * This device connects to MQTT broker and provides SMS send/receive capabilities
 * through the automation platform.
 * 
 * Hardware: LilyGo T-Call SIM800
 * MQTT Topics: sms/gateway/*
 * 
 * Features:
 * - Self-recovery and error handling
 * - Reset detection and announcement
 * - WiFi failure SMS notifications
 * - Watchdog timer
 * - Robust connection management
 */

// TINY_GSM_MODEM_SIM800 is defined in build_flags in platformio.ini
#define TINY_GSM_RX_BUFFER 1024
// #define DUMP_AT_COMMANDS  // Uncomment for AT command debugging

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <Wire.h>
#include "TinyGsmClient.h"
// #include "SparkFunBME280.h"  // Optional: Uncomment if using BME280 sensor
#include "config.h"
#include "passwords.h"
#include "esp_task_wdt.h"

// Hardware Serial for SIM800 (must be declared before modem initialization)
HardwareSerial serialGsm(1);
#define SerialAT serialGsm

#ifdef DUMP_AT_COMMANDS
#include "StreamDebugger.h"
StreamDebugger debugger(serialGsm, Serial);
TinyGsm modem(debugger);
#else
TinyGsm modem(serialGsm);
#endif

// RTC memory for reset detection
RTC_DATA_ATTR int bootCount = 0;
RTC_DATA_ATTR unsigned long lastResetTime = 0;
RTC_DATA_ATTR bool wasRunning = false;

// MQTT Client
WiFiClient espClient;
PubSubClient mqttClient(espClient);

// State variables
bool modemConnected = false;
bool wifiConnected = false;
bool mqttConnected = false;
bool lastMqttConnected = false; // Track previous MQTT connection state
bool gsmInitialized = false;
String smsNumber = "";
String smsText = "";
bool smsReceived = false;
bool smsSent = false;
bool voiceCallActive = false;

// Device Watchdog
struct WatchdogDevice {
    String name;
    unsigned long interval;
    unsigned long lastHeartbeat;
    unsigned long offlineSince;   // millis when marked offline; 0 while online
    unsigned long lastLostSmsMs;  // last "connection lost" text; 0 if never
    bool isOnline;
    bool isActive;
    bool lostSmsSent;             // lost-text already sent for this outage
};
WatchdogDevice watchdogDevices[MAX_WATCHDOG_DEVICES];
unsigned long lastWatchdogCheck = 0;
// Recovery text is queued in the MQTT callback and sent from loop(), so sendSMS
// does not run inside the callback and stall heartbeat handling.
String watchdogRecoverySms;

// Connection tracking
unsigned long lastWifiCheck = 0;
unsigned long lastStatusPublish = 0;
unsigned long lastMqttAttempt = 0;
int wifiReconnectAttempts = 0;
int mqttReconnectAttempts = 0;

// OTA state. begin() runs only after STA has an IP; handle() runs from loop().
bool otaReady = false;
bool otaInProgress = false;

// BME280 sensor (optional - not currently used)
// To enable BME280 support:
// 1. Uncomment the library in platformio.ini
// 2. Uncomment the include and variable below
// #include "SparkFunBME280.h"
// BME280 mySensor;
bool isEnvSensor = false;

// Emergency notification phone number (set in passwords.h)
// If not defined in passwords.h, define it here as empty string
#ifndef EMERGENCY_PHONE_NUMBER
#define EMERGENCY_PHONE_NUMBER ""
#endif

// Helper function to check if emergency SMS is enabled
bool isEmergencySMSEnabled() {
    return EMERGENCY_SMS_ENABLED && strlen(EMERGENCY_PHONE_NUMBER) > 0;
}

// Forward declarations
void publishWatchdogStatus();
void publishError(String errorType, String errorMessage);
void publishFleetStatus();
String getTimestamp();
bool sendSMS(String phoneNumber, String message);

// Helper function to get emergency phone number as String
String getEmergencyPhoneNumber() {
    return String(EMERGENCY_PHONE_NUMBER);
}

// IP5306 boost keep-on (LilyGo T-Call). Without this the 5 V rail can drop and the SIM800 stays silent.
#define IP5306_ADDR 0x75
#define IP5306_REG_SYS_CTL0 0x00

bool probeModemAt(uint32_t timeoutMs) {
    while (SerialAT.available()) {
        SerialAT.read();
    }
    SerialAT.print("AT\r\n");
    String resp;
    const uint32_t start = millis();
    while (millis() - start < timeoutMs) {
        esp_task_wdt_reset();
        while (SerialAT.available()) {
            resp += static_cast<char>(SerialAT.read());
            if (resp.indexOf("OK") >= 0) {
                return true;
            }
        }
        delay(20);
    }
    return false;
}

void keepIp5306On() {
    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.beginTransmission(IP5306_ADDR);
    Wire.write(IP5306_REG_SYS_CTL0);
    Wire.write(0x37);  // boost keep-on
    const uint8_t err = Wire.endTransmission();
    if (err == 0) {
        Serial.println("[GSM] IP5306 boost keep-on");
    } else {
        Serial.printf("[GSM] IP5306 not found (%u)\n", err);
    }
}

// LilyGo pulse: PWRKEY low for 1 s, then release high. Leaving it low holds the key down.
void pulsePwrKey() {
    digitalWrite(MODEM_PWKEY, HIGH);
    delay(100);
    digitalWrite(MODEM_PWKEY, LOW);
    delay(1200);
    digitalWrite(MODEM_PWKEY, HIGH);
}

/**
 * Initialize and power on GSM module.
 * After OTA the modem is often already running. Pulsing PWRKEY then toggles it off,
 * so AT is probed first and the key is pulsed only when there is no answer.
 */
bool GSM_ON(uint32_t time_delay) {
    (void)time_delay;
    Serial.println("[GSM] Initializing modem...");

    pinMode(MODEM_RST, OUTPUT);
    pinMode(MODEM_PWKEY, OUTPUT);
    pinMode(MODEM_POWER_ON, OUTPUT);

    digitalWrite(MODEM_RST, HIGH);
    digitalWrite(MODEM_POWER_ON, HIGH);
    digitalWrite(MODEM_PWKEY, HIGH);
    keepIp5306On();

    SerialAT.begin(SERIAL_GSM_BAUD, SERIAL_8N1, MODEM_RX, MODEM_TX);
    delay(300);

    Serial.println("[GSM] Probing modem already running...");
    for (int i = 0; i < 4; ++i) {
        if (probeModemAt(800)) {
            Serial.println("[GSM] Modem already on");
            gsmInitialized = true;
            return true;
        }
    }

    Serial.println("[GSM] No answer, pulsing PWRKEY");
    pulsePwrKey();
    for (int i = 0; i < 10; ++i) {
        esp_task_wdt_reset();
        delay(500);
        if (probeModemAt(800)) {
            const String info = modem.getModemInfo();
            Serial.print("[GSM] Modem detected: ");
            Serial.println(info.length() > 0 ? info : "AT ok");
            gsmInitialized = true;
            return true;
        }
        Serial.print(".");
    }

    Serial.println();
    Serial.println("[GSM] ERROR: Modem not responding!");
    gsmInitialized = false;
    return false;
}

// Forward declarations for SMS functions
String readSMS(int index);
String getSenderID(int index);
int newMessageIndex(int startIndex);
bool deleteSMS(int index);

/**
 * Delete SMS message by index using AT command
 */
bool deleteSMS(int index) {
    if (index <= 0 || !gsmInitialized) return false;
    
    SerialAT.print("AT+CMGD=");
    SerialAT.print(index);
    SerialAT.print(",0\r");  // Delete without confirmation
    delay(500);
    
    // Wait for OK response
    String response = "";
    unsigned long startTime = millis();
    while (millis() - startTime < 2000) {
        if (SerialAT.available()) {
            char c = SerialAT.read();
            response += c;
            if (response.indexOf("OK") >= 0) {
                return true;
            }
            if (response.indexOf("ERROR") >= 0) {
                return false;
            }
        }
    }
    return false;
}

/**
 * Clear all SMS messages from buffer
 * Uses AT+CMGDA command to delete all messages at once (if supported)
 * Falls back to individual deletion if needed
 */
void clearSMSBuffer() {
    if (!gsmInitialized) return;
    
    Serial.println("[GSM] Clearing SMS buffer...");
    
    // Try to delete all SMS messages at once using AT+CMGDA
    SerialAT.print("AT+CMGDA=\"DEL ALL\"\r");
    delay(1000);
    
    // Check response
    String response = "";
    unsigned long startTime = millis();
    while (millis() - startTime < 3000) {
        if (SerialAT.available()) {
            char c = SerialAT.read();
            response += c;
            if (response.indexOf("OK") >= 0) {
                Serial.println(" All SMS messages deleted");
                return;
            }
            if (response.indexOf("ERROR") >= 0) {
                // AT+CMGDA not supported, try individual deletion
                break;
            }
        }
    }
    
    // Fallback: Delete messages individually
    Serial.print(" Using individual deletion");
    int deletedCount = 0;
    int maxAttempts = 20; // Limit to prevent infinite loop
    
    for (int i = 1; i <= maxAttempts; i++) {
        // Check if message exists by trying to read it
        String testSMS = readSMS(i);
        if (testSMS.length() > 0) {
            if (deleteSMS(i)) {
                deletedCount++;
                Serial.print(".");
            } else {
                break; // No more messages or error
            }
        } else {
            break; // No more messages
        }
        delay(200); // Small delay between deletions
    }
    
    if (deletedCount > 0) {
        Serial.print(" Cleared ");
        Serial.print(deletedCount);
        Serial.println(" messages");
    } else {
        Serial.println(" No messages to clear");
    }
}

/**
 * Power off GSM module
 */
void GSM_OFF() {
    Serial.println("[GSM] Powering off modem...");
    pinMode(MODEM_PWKEY, OUTPUT);
    pinMode(MODEM_POWER_ON, OUTPUT);
    pinMode(MODEM_RST, OUTPUT);

    digitalWrite(MODEM_PWKEY, HIGH); // turn off modem
    digitalWrite(MODEM_POWER_ON, LOW); // turn off modem PSU
    digitalWrite(MODEM_RST, HIGH); // Keep IRQ high
    gsmInitialized = false;
    modemConnected = false;
}

/**
 * Get current timestamp string
 */
String getTimestamp() {
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo)) {
        return "N/A";
    }
    
    char currentTime[50];
    strftime(currentTime, 50, "%Y-%m-%dT%H:%M:%S%z", &timeinfo);
    return String(currentTime);
}

/**
 * Publish timestamp to MQTT
 */
void publishTimestamp(const char* topic) {
    if (!mqttConnected) return;
    
    String timestamp = getTimestamp();
    mqttClient.publish(topic, timestamp.c_str());
}

/**
 * Read SMS message by index using AT+CMGR command
 * Returns the SMS text, or empty string on error
 */
String readSMS(int index) {
    if (index <= 0 || !gsmInitialized) return "";
    
    // Set SMS to text mode if not already
    SerialAT.print("AT+CMGF=1\r");
    delay(500);
    while (SerialAT.available()) SerialAT.read(); // Clear buffer
    
    // Read SMS at index
    SerialAT.print("AT+CMGR=");
    SerialAT.print(index);
    SerialAT.print("\r");
    delay(1000);
    
    // Read response
    String response = "";
    unsigned long startTime = millis();
    while (millis() - startTime < 5000) {
        if (SerialAT.available()) {
            char c = SerialAT.read();
            response += c;
            if (response.indexOf("OK") >= 0 || response.indexOf("ERROR") >= 0) {
                break;
            }
        }
    }
    
    // Parse SMS text from response
    // Format: +CMGR: "REC UNREAD","+1234567890","","22/01/25,15:30:00+00"\r\n<message text>\r\nOK
    int textStart = response.indexOf("\r\n");
    if (textStart >= 0) {
        textStart += 2; // Skip \r\n
        int textEnd = response.lastIndexOf("\r\nOK");
        if (textEnd > textStart) {
            return response.substring(textStart, textEnd);
        }
    }
    
    return "";
}

/**
 * Get sender phone number from SMS at index using AT+CMGR command
 * Returns the phone number, or empty string on error
 */
String getSenderID(int index) {
    if (index <= 0 || !gsmInitialized) return "";
    
    // Set SMS to text mode if not already
    SerialAT.print("AT+CMGF=1\r");
    delay(500);
    while (SerialAT.available()) SerialAT.read(); // Clear buffer
    
    // Read SMS at index
    SerialAT.print("AT+CMGR=");
    SerialAT.print(index);
    SerialAT.print("\r");
    delay(1000);
    
    // Read response
    String response = "";
    unsigned long startTime = millis();
    while (millis() - startTime < 5000) {
        if (SerialAT.available()) {
            char c = SerialAT.read();
            response += c;
            if (response.indexOf("OK") >= 0 || response.indexOf("ERROR") >= 0) {
                break;
            }
        }
    }
    
    // Parse sender from response
    // Format: +CMGR: "REC UNREAD","+1234567890","","22/01/25,15:30:00+00"
    int senderStart = response.indexOf("\",\"");
    if (senderStart >= 0) {
        senderStart += 3; // Skip ",""
        int senderEnd = response.indexOf("\",\"", senderStart);
        if (senderEnd > senderStart) {
            return response.substring(senderStart, senderEnd);
        }
    }
    
    return "";
}

/**
 * Find index of new/unread SMS message
 * Uses AT+CMGL to list messages and finds first unread one
 * Returns message index (>0) if found, 0 if none
 */
int newMessageIndex(int startIndex) {
    if (!gsmInitialized) return 0;
    
    // Set SMS to text mode
    SerialAT.print("AT+CMGF=1\r");
    delay(500);
    while (SerialAT.available()) SerialAT.read(); // Clear buffer
    
    // List all unread messages (status "REC UNREAD")
    SerialAT.print("AT+CMGL=\"REC UNREAD\"\r");
    delay(1000);
    
    // Read response
    String response = "";
    unsigned long startTime = millis();
    while (millis() - startTime < 5000) {
        if (SerialAT.available()) {
            char c = SerialAT.read();
            response += c;
            if (response.indexOf("OK") >= 0 || response.indexOf("ERROR") >= 0) {
                break;
            }
        }
    }
    
    // Parse first message index from response
    // Format: +CMGL: <index>,"REC UNREAD","+1234567890",...
    int cmglPos = response.indexOf("+CMGL:");
    if (cmglPos >= 0) {
        cmglPos += 7; // Skip "+CMGL: "
        int commaPos = response.indexOf(",", cmglPos);
        if (commaPos > cmglPos) {
            String indexStr = response.substring(cmglPos, commaPos);
            int index = indexStr.toInt();
            if (index > 0) {
                return index;
            }
        }
    }
    
    return 0;
}

/**
 * Send SMS via GSM modem (with error handling)
 */
bool sendSMS(String phoneNumber, String message) {
    if (voiceCallActive) {
        Serial.println("[SMS] skipped: voice call in progress");
        return false;
    }
    if (!gsmInitialized) {
        Serial.println("[SMS] ERROR: GSM not initialized!");
        return false;
    }
    
    Serial.print("[SMS] Sending to ");
    Serial.print(phoneNumber);
    Serial.print(": ");
    Serial.println(message);
    
    // Check if modem is ready
    if (!modem.testAT()) {
        Serial.println("[SMS] ERROR: Modem not responding to AT commands");
        return false;
    }
    
    // Wait for network registration
    Serial.println("[SMS] Waiting for network...");
    unsigned long networkStart = millis();
    while (!modem.waitForNetwork(5000)) {
        esp_task_wdt_reset();
        if (millis() - networkStart > GSM_NETWORK_WAIT_TIMEOUT) {
            Serial.println("[SMS] ERROR: Network registration timeout");
            return false;
        }
        Serial.print(".");
    }
    Serial.println(" OK");
    
    // Send SMS. This blocks; callers must not be on the every-flap path.
    esp_task_wdt_reset();
    bool result = modem.sendSMS(phoneNumber, message);
    
    if (result) {
        Serial.println("[SMS] SMS sent successfully");
    } else {
        Serial.println("[SMS] ERROR: Failed to send SMS");
    }
    
    return result;
}

enum VoicePhase { VOICE_IDLE = 0, VOICE_DIAL, VOICE_RING, VOICE_HANGUP, VOICE_GAP };

struct VoiceCall {
    VoicePhase phase;
    String number;
    String buf;
    String lastState;
    bool alarm;
    bool commandSent;
    bool stopAfterHangup;
    bool startNextAfterHangup;
    int times;
    int attempt;
    unsigned long phaseStart;
};

VoiceCall voice = {VOICE_IDLE, "", "", "", false, false, false, false, 1, 1, 0};

void publishCallStatus(const char* state, const String& detail) {
    const String key = String(state) + "|" + detail;
    if (voice.lastState == key) return;
    voice.lastState = key;
    Serial.print("[CALL] ");
    Serial.println(detail);
    if (!mqttConnected) return;
    StaticJsonDocument<384> doc;
    doc["state"] = state;
    doc["to"] = voice.number;
    doc["attempt"] = voice.attempt;
    doc["times"] = voice.times;
    doc["alarm"] = voice.alarm;
    doc["detail"] = detail;
    doc["timestamp"] = getTimestamp();
    char buffer[384];
    serializeJson(doc, buffer);
    mqttClient.publish(MQTT_TOPIC_CALL_STATUS, buffer);
}

String normalizeCallNumber(String raw) {
    String out;
    raw.trim();
    for (unsigned int i = 0; i < raw.length(); i++) {
        const char c = raw.charAt(i);
        if (c >= '0' && c <= '9') out += c;
        else if (c == '+' && out.length() == 0) out += c;
    }
    if (out.length() > 0 && out.charAt(0) != '+') out = "+" + out;
    return out;
}

void finishVoice(const char* state, const String& detail) {
    publishCallStatus(state, detail);
    voice.phase = VOICE_IDLE;
    voice.commandSent = false;
    voice.stopAfterHangup = false;
    voice.startNextAfterHangup = false;
    voice.buf = "";
    voiceCallActive = false;
}

void beginVoice(String number, bool alarm) {
    voice.number = number;
    voice.alarm = alarm;
    voice.times = alarm ? CALL_ALARM_TIMES : 1;
    voice.attempt = 1;
    voice.stopAfterHangup = false;
    voice.buf = "";
    voice.lastState = "";
    voice.commandSent = false;
    voiceCallActive = true;
    if (voice.phase != VOICE_IDLE) {
        voice.startNextAfterHangup = true;
        voice.phase = VOICE_HANGUP;
        voice.phaseStart = millis();
    } else {
        voice.startNextAfterHangup = false;
        voice.phase = VOICE_DIAL;
        voice.phaseStart = millis();
    }
}

void requestHangup() {
    voice.startNextAfterHangup = false;
    voice.stopAfterHangup = true;
    voice.alarm = false;
    voiceCallActive = true;
    if (voice.phase != VOICE_HANGUP) {
        voice.phase = VOICE_HANGUP;
        voice.commandSent = false;
        voice.buf = "";
        voice.phaseStart = millis();
    }
}

void serviceVoiceCall() {
    if (voice.phase == VOICE_IDLE) return;
    esp_task_wdt_reset();
    while (SerialAT.available()) {
        voice.buf += (char)SerialAT.read();
        if (voice.buf.length() > 220) voice.buf.remove(0, voice.buf.length() - 220);
    }
    const unsigned long now = millis();
    const bool remoteEnded = voice.buf.indexOf("NO CARRIER") >= 0 ||
                             voice.buf.indexOf("BUSY") >= 0 ||
                             voice.buf.indexOf("NO ANSWER") >= 0;

    switch (voice.phase) {
        case VOICE_DIAL: {
            if (!gsmInitialized || voice.number.length() < 4) {
                finishVoice("error", "GSM not ready or number missing");
                return;
            }
            if (!voice.commandSent) {
                while (SerialAT.available()) SerialAT.read();
                voice.buf = "";
                SerialAT.print("ATD");
                SerialAT.print(voice.number);
                SerialAT.print(";\r");
                voice.commandSent = true;
                voice.phaseStart = now;
                const String detail = voice.alarm
                    ? ("Dialing " + String(voice.attempt) + " of " + String(voice.times))
                    : "Dialing";
                publishCallStatus("dialing", detail);
            }
            if (voice.buf.indexOf("OK") >= 0) {
                voice.phase = VOICE_RING;
                voice.commandSent = false;
                voice.buf = "";
                voice.phaseStart = now;
                const String detail = voice.alarm
                    ? ("Ringing " + String(voice.attempt) + " of " + String(voice.times))
                    : "In call";
                publishCallStatus("ringing", detail);
            } else if (voice.buf.indexOf("ERROR") >= 0 || (now - voice.phaseStart > 15000)) {
                finishVoice("error", "Dial failed");
            }
            break;
        }
        case VOICE_RING: {
            const unsigned long limit = voice.alarm ? (unsigned long)CALL_ALARM_RING_MS : (unsigned long)CALL_ONCE_MAX_MS;
            if (remoteEnded || (now - voice.phaseStart >= limit)) {
                voice.phase = VOICE_HANGUP;
                voice.commandSent = false;
                voice.buf = "";
                voice.phaseStart = now;
            }
            break;
        }
        case VOICE_HANGUP: {
            if (!voice.commandSent) {
                SerialAT.print("ATH\r");
                voice.commandSent = true;
                voice.phaseStart = now;
            }
            if (voice.buf.indexOf("OK") >= 0 || voice.buf.indexOf("ERROR") >= 0 || (now - voice.phaseStart > 3000)) {
                if (voice.startNextAfterHangup) {
                    voice.startNextAfterHangup = false;
                    voice.attempt = 1;
                    voice.phase = VOICE_DIAL;
                    voice.commandSent = false;
                    voice.buf = "";
                    voice.phaseStart = now;
                } else if (voice.stopAfterHangup || !voice.alarm || voice.attempt >= voice.times) {
                    finishVoice("hungup", voice.alarm ? "Alarm finished, hung up" : "Hung up");
                } else {
                    voice.phase = VOICE_GAP;
                    voice.commandSent = false;
                    voice.buf = "";
                    voice.phaseStart = now;
                    publishCallStatus("hungup", "Hung up " + String(voice.attempt) + " of " + String(voice.times));
                }
            }
            break;
        }
        case VOICE_GAP: {
            if (now - voice.phaseStart >= (unsigned long)CALL_ALARM_GAP_MS) {
                voice.attempt++;
                voice.phase = VOICE_DIAL;
                voice.commandSent = false;
                voice.buf = "";
                voice.phaseStart = now;
            }
            break;
        }
        default:
            break;
    }
}

/**
 * Setup WiFi connection with timeout and retries
 */
bool setup_wifi() {
    Serial.println();
    Serial.print("[WiFi] Connecting to ");
    Serial.println(ssid);

    WiFi.mode(WIFI_STA);
    WiFi.setHostname(OTA_HOSTNAME);
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid, password);

    unsigned long startTime = millis();
    int attempts = 0;
    
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
        
        // Check timeout
        if (millis() - startTime > WIFI_CONNECT_TIMEOUT) {
            Serial.println();
            Serial.println("[WiFi] ERROR: Connection timeout!");
            wifiConnected = false;
            return false;
        }
        
        // Check for too many attempts
        attempts++;
        if (attempts > 100) { // 50 seconds max
            Serial.println();
            Serial.println("[WiFi] ERROR: Too many connection attempts!");
            wifiConnected = false;
            return false;
        }
    }

    Serial.println();
    Serial.println("[WiFi] Connected!");
    Serial.print("[WiFi] IP address: ");
    Serial.println(WiFi.localIP());
    Serial.print("[WiFi] RSSI: ");
    Serial.print(WiFi.RSSI());
    Serial.println(" dBm");
    
    wifiConnected = true;
    wifiReconnectAttempts = 0;
    return true;
}

/**
 * Keep wifiConnected in sync with the WiFi stack (e.g. ESP32 auto-reconnect after AP/router power returns).
 * Without this, wifiConnected can stay false until the next slow periodic check, so the MQTT path never runs
 * and the device spams "MQTT broker unavailable" until a full reboot.
 */
void syncWifiLinkState() {
    if (WiFi.status() == WL_CONNECTED) {
        if (!wifiConnected) {
            Serial.println("[WiFi] Reconnected (link / auto-reconnect)!");
            wifiConnected = true;
            wifiReconnectAttempts = 0;
        }
    } else {
        if (wifiConnected) {
            Serial.println("[WiFi] WARNING: Link lost (sync)!");
            wifiConnected = false;
        }
    }
}

/**
 * Check and reconnect WiFi if needed
 */
bool checkAndReconnectWiFi() {
    if (WiFi.status() == WL_CONNECTED) {
        if (!wifiConnected) {
            Serial.println("[WiFi] Reconnected!");
            wifiConnected = true;
            wifiReconnectAttempts = 0;
        }
        return true;
    }
    
    // WiFi disconnected
    if (wifiConnected) {
        Serial.println("[WiFi] WARNING: Connection lost!");
        wifiConnected = false;
    }
    
    // Attempt reconnection
    if (wifiReconnectAttempts < WIFI_RECONNECT_ATTEMPTS) {
        Serial.print("[WiFi] Attempting reconnection (");
        Serial.print(wifiReconnectAttempts + 1);
        Serial.print("/");
        Serial.print(WIFI_RECONNECT_ATTEMPTS);
        Serial.println(")...");
        
        wifiReconnectAttempts++;
        bool success = setup_wifi();
        
        if (success) {
            // Notify via SMS if emergency number is set
            if (isEmergencySMSEnabled()) {
                String message = "SMS Gateway: WiFi reconnected after failure. IP: " + WiFi.localIP().toString();
                sendSMS(getEmergencyPhoneNumber(), message);
            }
            return true;
        }
    } else {
        // Max attempts reached - send emergency SMS
        if (isEmergencySMSEnabled() && gsmInitialized) {
            Serial.println("[WiFi] CRITICAL: WiFi unavailable - sending emergency SMS");
            String message = "SMS Gateway ALERT: WiFi unavailable! Device running on GSM only. Attempts: " + String(wifiReconnectAttempts);
            sendSMS(getEmergencyPhoneNumber(), message);
            // Reset counter to avoid spam
            wifiReconnectAttempts = 0;
        }
    }
    
    return false;
}

/**
 * MQTT message callback
 */
void mqttCallback(char* topic, byte* message, unsigned int length) {
    if (otaInProgress) {
        Serial.println("[MQTT] command ignored: OTA in progress");
        return;
    }

    Serial.print("[MQTT] Message on topic: ");
    Serial.print(topic);
    Serial.print(": ");
    
    String messageTemp;
    for (int i = 0; i < length; i++) {
        Serial.print((char)message[i]);
        messageTemp += (char)message[i];
    }
    Serial.println();

    // Check if this is a send command
    if (String(topic) == String(MQTT_TOPIC_COMMAND_SEND)) {
        // Parse JSON payload
        StaticJsonDocument<512> doc;
        DeserializationError error = deserializeJson(doc, messageTemp);
        
        if (error) {
            Serial.print("[MQTT] ERROR: JSON parsing failed: ");
            Serial.println(error.c_str());
            return;
        }

        // Extract phone number and message text
        if (doc.containsKey("to") && doc.containsKey("text")) {
            smsNumber = doc["to"].as<String>();
            
            // Add '+' prefix if missing (stripped by Node-RED for MQTT compatibility)
            if (smsNumber.length() > 0 && smsNumber.charAt(0) != '+') {
                smsNumber = "+" + smsNumber;
            }
            
            smsText = doc["text"].as<String>();
            
            Serial.print("[MQTT] Sending SMS to: ");
            Serial.println(smsNumber);
            
            // Send SMS via modem
            bool result = sendSMS(smsNumber, smsText);
            
            // Publish response
            StaticJsonDocument<256> response;
            response["success"] = result;
            response["to"] = smsNumber;
            response["timestamp"] = getTimestamp();
            
            char responseBuffer[256];
            serializeJson(response, responseBuffer);
            
            if (mqttConnected) {
                mqttClient.publish(MQTT_TOPIC_SEND_RESPONSE, responseBuffer);
                publishTimestamp(MQTT_TOPIC_SEND_TIMESTAMP);
            }
            
            smsSent = true;
        } else {
            Serial.println("[MQTT] ERROR: Invalid JSON - missing 'to' or 'text' field");
        }
    }
    else if (String(topic) == String(MQTT_TOPIC_COMMAND_CALL)) {
        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, messageTemp)) {
            Serial.println("[CALL] ERROR: JSON parsing failed");
            return;
        }
        String action = doc["action"] | "";
        action.toLowerCase();
        if (action == "hangup") {
            requestHangup();
            return;
        }
        const String number = normalizeCallNumber(doc["to"].as<String>());
        if (number.length() < 4) {
            if (mqttConnected) {
                mqttClient.publish(MQTT_TOPIC_CALL_STATUS, "{\"state\":\"error\",\"detail\":\"Phone number missing\"}");
            }
            return;
        }
        beginVoice(number, action == "alarm");
    }
    
    // Watchdog: Enroll/Update
    else if (String(topic) == String(MQTT_TOPIC_WATCHDOG_ENROLL)) {
        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, messageTemp) == DeserializationError::Ok && doc.containsKey("name")) {
            String name = doc["name"].as<String>();
            unsigned long interval = doc["interval"] | 60;
            
            bool found = false;
            int emptyIdx = -1;
            for (int i = 0; i < MAX_WATCHDOG_DEVICES; i++) {
                if (watchdogDevices[i].isActive && watchdogDevices[i].name == name) {
                    found = true;
                    // Devices re-enroll on their status cadence so a gateway reboot
                    // recovers the RAM-only watch list. Same interval = silent no-op.
                    if (watchdogDevices[i].interval == interval) {
                        break;
                    }
                    watchdogDevices[i].interval = interval;
                    String msg = "Watchdog: Device [" + name + "] updated. Interval: " + String(interval) + "s";
                    Serial.println("[WATCHDOG] " + msg);
                    if (isEmergencySMSEnabled() && gsmInitialized) sendSMS(getEmergencyPhoneNumber(), msg);
                    publishWatchdogStatus();
                    break;
                }
                if (!watchdogDevices[i].isActive && emptyIdx == -1) emptyIdx = i;
            }
            
            if (!found && emptyIdx != -1) {
                watchdogDevices[emptyIdx].name = name;
                watchdogDevices[emptyIdx].interval = interval;
                watchdogDevices[emptyIdx].lastHeartbeat = millis();
                watchdogDevices[emptyIdx].offlineSince = 0;
                watchdogDevices[emptyIdx].lastLostSmsMs = 0;
                watchdogDevices[emptyIdx].isOnline = false;
                watchdogDevices[emptyIdx].isActive = true;
                watchdogDevices[emptyIdx].lostSmsSent = false;
                String msg = "Watchdog: Device [" + name + "] enrolled. Interval: " + String(interval) + "s";
                Serial.println("[WATCHDOG] " + msg);
                if (isEmergencySMSEnabled() && gsmInitialized) sendSMS(getEmergencyPhoneNumber(), msg);
                publishWatchdogStatus();
            }
        }
    }
    // Watchdog: Delete
    else if (String(topic) == String(MQTT_TOPIC_WATCHDOG_DELETE)) {
        StaticJsonDocument<128> doc;
        if (deserializeJson(doc, messageTemp) == DeserializationError::Ok && doc.containsKey("name")) {
            String name = doc["name"].as<String>();
            Serial.print("[WATCHDOG] Delete request for: ");
            Serial.println(name);
            for (int i = 0; i < MAX_WATCHDOG_DEVICES; i++) {
                if (watchdogDevices[i].isActive && watchdogDevices[i].name == name) {
                    watchdogDevices[i].isActive = false;
                    String msg = "Watchdog: Device [" + name + "] deleted and unmonitored.";
                    Serial.println("[WATCHDOG] " + msg);
                    if (isEmergencySMSEnabled() && gsmInitialized) sendSMS(getEmergencyPhoneNumber(), msg);
                    publishWatchdogStatus();
                    break;
                }
            }
        }
    }
    // Watchdog: Heartbeat
    else if (String(topic) == String(MQTT_TOPIC_WATCHDOG_HEARTBEAT)) {
        StaticJsonDocument<128> doc;
        if (deserializeJson(doc, messageTemp) == DeserializationError::Ok && doc.containsKey("name")) {
            String name = doc["name"].as<String>();
            for (int i = 0; i < MAX_WATCHDOG_DEVICES; i++) {
                if (watchdogDevices[i].isActive && watchdogDevices[i].name == name) {
                    watchdogDevices[i].lastHeartbeat = millis();
                    Serial.print("[WATCHDOG] Heartbeat from: ");
                    Serial.println(name);
                    if (!watchdogDevices[i].isOnline) {
                        const bool alerted = watchdogDevices[i].lostSmsSent;
                        watchdogDevices[i].isOnline = true;
                        watchdogDevices[i].offlineSince = 0;
                        watchdogDevices[i].lostSmsSent = false;
                        String msg = "Watchdog: Device [" + name + "] is ONLINE/CONNECTED";
                        Serial.println("[WATCHDOG] " + msg);
                        // First heartbeat after enroll is silent. Text only when a lost SMS
                        // was already sent for this outage.
                        if (alerted) {
                            watchdogRecoverySms = msg;
                        }
                    }
                    publishWatchdogStatus();
                    break;
                }
            }
        }
    }
    
}

/**
 * Reconnect to MQTT broker with retries
 */
bool reconnectMQTT() {
    if (mqttClient.connected()) {
        mqttConnected = true;
        mqttReconnectAttempts = 0;
        return true;
    }
    
    // Check if WiFi is available
    if (!wifiConnected || WiFi.status() != WL_CONNECTED) {
        Serial.println("[MQTT] ERROR: WiFi not connected, cannot connect to MQTT");
        return false;
    }
    
    // Rate limit reconnection attempts
    if (millis() - lastMqttAttempt < MQTT_RECONNECT_DELAY) {
        return false;
    }
    lastMqttAttempt = millis();
    
    int mqttAttemptCountBeforeThisTry = mqttReconnectAttempts;
    
    Serial.print("[MQTT] Attempting connection");
    if (mqttReconnectAttempts > 0) {
        Serial.print(" (attempt ");
        Serial.print(mqttReconnectAttempts + 1);
        Serial.print("/");
        Serial.print(MQTT_RECONNECT_ATTEMPTS);
        Serial.print(")");
    }
    Serial.println("...");
    
    // Drop any stale TCP session so connect() can succeed after a brownout or long broker outage
    // (otherwise WiFi can be "up" but PubSubClient keeps failing until reboot).
    mqttClient.disconnect();
    espClient.stop();
    delay(50);
    
    // Attempt to connect with credentials
    bool connected = false;
    if (strlen(mqtt_username) > 0 && strlen(mqtt_password) > 0) {
        connected = mqttClient.connect(DEVICE_ID, mqtt_username, mqtt_password);
    } else {
        connected = mqttClient.connect(DEVICE_ID);
    }
    
    if (connected) {
        Serial.println("[MQTT] Connected!");
        mqttConnected = true;
        mqttReconnectAttempts = 0;
        
        // Subscribe to command topics
        if (mqttClient.subscribe(MQTT_TOPIC_COMMAND_SEND)) {
            Serial.println("[MQTT] Subscribed to command SEND");
        } else {
            Serial.println("[MQTT] ERROR: Failed to subscribe to command SEND");
        }

        if (mqttClient.subscribe(MQTT_TOPIC_COMMAND_CALL)) {
            Serial.println("[MQTT] Subscribed to command CALL");
        } else {
            Serial.println("[MQTT] ERROR: Failed to subscribe to command CALL");
        }

        if (mqttClient.subscribe(MQTT_TOPIC_WATCHDOG_ENROLL)) {
            Serial.println("[MQTT] Subscribed to Watchdog ENROLL");
        } else {
            Serial.println("[MQTT] ERROR: Failed to subscribe to Watchdog ENROLL");
        }

        if (mqttClient.subscribe(MQTT_TOPIC_WATCHDOG_DELETE)) {
            Serial.println("[MQTT] Subscribed to Watchdog DELETE");
        } else {
            Serial.println("[MQTT] ERROR: Failed to subscribe to Watchdog DELETE");
        }

        if (mqttClient.subscribe(MQTT_TOPIC_WATCHDOG_HEARTBEAT)) {
            Serial.println("[MQTT] Subscribed to Watchdog HEARTBEAT");
        } else {
            Serial.println("[MQTT] ERROR: Failed to subscribe to Watchdog HEARTBEAT");
        }
        
        Serial.println("[MQTT] Subscription process complete");
        
        publishFleetStatus();
        
        // Notify via SMS when recovering after at least one failed connect (skip on clean first connect at boot)
        if (mqttAttemptCountBeforeThisTry > 0 && isEmergencySMSEnabled() && gsmInitialized) {
            String message = "SMS Gateway: MQTT connection restored. Device back online.";
            sendSMS(getEmergencyPhoneNumber(), message);
        }
        
        return true;
    } else {
        Serial.print("[MQTT] ERROR: Connection failed, rc=");
        Serial.print(mqttClient.state());
        Serial.println();
        
        mqttReconnectAttempts++;
        mqttConnected = false;
        
        // If max attempts reached, send SMS notification
        if (mqttReconnectAttempts >= MQTT_RECONNECT_ATTEMPTS && 
            isEmergencySMSEnabled() && 
            gsmInitialized) {
            Serial.println("[MQTT] CRITICAL: MQTT unavailable - sending emergency SMS");
            String message = "SMS Gateway ALERT: MQTT broker unavailable! Attempts: " + String(mqttReconnectAttempts);
            sendSMS(getEmergencyPhoneNumber(), message);
            mqttReconnectAttempts = 0; // Reset to avoid spam
        }
        
        return false;
    }
}

/**
 * Publish reset announcement to MQTT
 */
void announceReset() {
    if (!mqttConnected) {
        Serial.println("[RESET] MQTT not connected, cannot announce reset");
        return;
    }
    
    StaticJsonDocument<256> resetInfo;
    resetInfo["boot_count"] = bootCount;
    resetInfo["reset_type"] = (bootCount == 1) ? "cold_boot" : "watchdog_reset";
    resetInfo["timestamp"] = getTimestamp();
    resetInfo["last_reset_time"] = (lastResetTime > 0) ? lastResetTime : 0;
    resetInfo["was_running"] = wasRunning;
    
    char buffer[256];
    serializeJson(resetInfo, buffer);
    
    if (mqttClient.publish(MQTT_TOPIC_RESET, buffer)) {
        Serial.println("[RESET] Reset announcement published to MQTT");
    } else {
        Serial.println("[RESET] ERROR: Failed to publish reset announcement");
    }
}

/**
 * Publish error to MQTT
 */
void publishError(String errorType, String errorMessage) {
    if (!mqttConnected) return;
    
    StaticJsonDocument<256> errorInfo;
    errorInfo["type"] = errorType;
    errorInfo["message"] = errorMessage;
    errorInfo["timestamp"] = getTimestamp();
    
    char buffer[256];
    serializeJson(errorInfo, buffer);
    
    mqttClient.publish(MQTT_TOPIC_ERROR, buffer);
    // No SMS here. Watchdog timeouts used to text from this function as well as
    // from the watchdog check, so one flap produced two messages and then a third
    // when the device heartbeated again.
}

/**
 * Publish watchdog status to MQTT
 */
void publishWatchdogStatus() {
    if (!mqttConnected) return;
    
    Serial.println("[WATCHDOG] Publishing status...");
    StaticJsonDocument<1024> doc;
    JsonArray array = doc.to<JsonArray>();
    
    unsigned long now = millis();
    for (int i = 0; i < MAX_WATCHDOG_DEVICES; i++) {
        if (watchdogDevices[i].isActive) {
            JsonObject device = array.createNestedObject();
            device["name"] = watchdogDevices[i].name;
            device["interval"] = watchdogDevices[i].interval;
            device["online"] = watchdogDevices[i].isOnline;
            device["age"] = (now - watchdogDevices[i].lastHeartbeat) / 1000;
        }
    }
    
    char buffer[1024];
    serializeJson(doc, buffer);
    if (mqttClient.publish(MQTT_TOPIC_WATCHDOG_STATUS, buffer)) {
        Serial.println("[WATCHDOG] Status published successfully");
    } else {
        Serial.println("[WATCHDOG] ERROR: Failed to publish status");
    }
}

void publishOtaStatus(const char* state, const char* detail) {
    if (!mqttClient.connected()) {
        return;
    }
    char payload[256];
    snprintf(
        payload,
        sizeof(payload),
        "{\"device\":\"%s\",\"fw\":\"%s\",\"state\":\"%s\",\"detail\":\"%s\"}",
        DEVICE_ID,
        FIRMWARE_VERSION,
        state,
        detail);
    mqttClient.publish(MQTT_TOPIC_OTA_STATUS, payload, false);
}

void publishOtaProgress(unsigned int progress, unsigned int total) {
    if (!mqttClient.connected()) {
        return;
    }
    char payload[192];
    const unsigned int pct = total > 0 ? (progress * 100U) / total : 0U;
    snprintf(
        payload,
        sizeof(payload),
        "{\"device\":\"%s\",\"progress\":%u,\"total\":%u,\"percent\":%u}",
        DEVICE_ID,
        progress,
        total,
        pct);
    mqttClient.publish(MQTT_TOPIC_OTA_PROGRESS, payload, false);
}

/**
 * Fleet status on sms/gateway/status. Includes device, fw, ip, and ota_port
 * so device_fleet.py can OTA. wifi/mqtt/gsm stay for the dashboard.
 */
void publishFleetStatus() {
    if (!mqttClient.connected()) {
        return;
    }
    const IPAddress ip = WiFi.localIP();
    const String timestamp = getTimestamp();
    char payload[512];
    snprintf(
        payload,
        sizeof(payload),
        "{\"device\":\"%s\",\"fw\":\"%s\",\"ip\":\"%u.%u.%u.%u\",\"ota_port\":%u,"
        "\"wifi\":\"%s\",\"mqtt\":\"connected\",\"gsm\":\"%s\","
        "\"uptime_s\":%lu,\"rssi\":%d,\"boot_count\":%d,\"timestamp\":\"%s\"}",
        DEVICE_ID,
        FIRMWARE_VERSION,
        ip[0],
        ip[1],
        ip[2],
        ip[3],
        static_cast<unsigned>(OTA_PORT),
        wifiConnected ? "connected" : "disconnected",
        gsmInitialized ? "initialized" : "not_initialized",
        static_cast<unsigned long>(millis() / 1000UL),
        WiFi.RSSI(),
        bootCount,
        timestamp.c_str());
    mqttClient.publish(MQTT_TOPIC_STATUS, payload, false);
    mqttClient.publish(MQTT_TOPIC_STATUS_TIMESTAMP, timestamp.c_str(), false);
    lastStatusPublish = millis();
}

void configureOta() {
    ArduinoOTA.setHostname(OTA_HOSTNAME);
    ArduinoOTA.setPort(OTA_PORT);
#ifndef OTA_PASSWORD
#define OTA_PASSWORD ""
#endif
    if (strlen(OTA_PASSWORD) > 0) {
        ArduinoOTA.setPassword(OTA_PASSWORD);
        Serial.println("[OTA] Password protection enabled");
    }
    ArduinoOTA.onStart([]() {
        otaInProgress = true;
        Serial.println("[OTA] start");
        publishOtaStatus("started", "sketch");
        esp_task_wdt_reset();
    });
    ArduinoOTA.onEnd([]() {
        Serial.println("[OTA] end");
        publishOtaStatus("completed", "rebooting");
        otaInProgress = false;
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        esp_task_wdt_reset();
        static unsigned int lastPct = 101;
        const unsigned int pct = total > 0 ? (progress * 100U) / total : 0U;
        if (pct != lastPct && (pct % 10U == 0U || pct == 100U)) {
            lastPct = pct;
            publishOtaProgress(progress, total);
            Serial.printf("[OTA] %u%%\n", pct);
        }
    });
    ArduinoOTA.onError([](ota_error_t error) {
        otaInProgress = false;
        char detail[32];
        snprintf(detail, sizeof(detail), "error_%u", static_cast<unsigned>(error));
        Serial.printf("[OTA] error %u\n", error);
        publishOtaStatus("error", detail);
    });
}

// ArduinoOTA.begin() before STA has an IP leaves port 3232 closed; bind once online.
void ensureOta() {
    if (WiFi.status() != WL_CONNECTED) {
        if (otaReady) {
            ArduinoOTA.end();
            otaReady = false;
        }
        return;
    }
    if (otaReady) {
        return;
    }
    ArduinoOTA.begin();
    otaReady = true;
    const IPAddress ip = WiFi.localIP();
    Serial.printf(
        "[OTA] listening on %u.%u.%u.%u:%u\n",
        ip[0],
        ip[1],
        ip[2],
        ip[3],
        static_cast<unsigned>(OTA_PORT));
}


/**
 * Setup function
 */
void setup() {
    // Initialize serial
    Serial.begin(SERIAL_DEBUG_BAUD);
    delay(1000);
    
    Serial.println();
    Serial.println("========================================");
    Serial.printf("SMS Gateway %s (%s)\n", FIRMWARE_VERSION, DEVICE_ID);
    Serial.println("========================================");
    if (strcmp(mqtt_client_id, DEVICE_ID) != 0) {
        Serial.println("[BOOT] passwords.h mqtt_client_id ignored; MQTT client id is DEVICE_ID");
    }
    
    // Increment boot count
    bootCount++;
    wasRunning = (bootCount > 1);
    lastResetTime = millis();
    
    Serial.print("[BOOT] Boot count: ");
    Serial.println(bootCount);
    
    // Setup watchdog timer
    esp_task_wdt_init(WATCHDOG_TIMEOUT, true);
    esp_task_wdt_add(NULL);
    Serial.println("[BOOT] Watchdog timer enabled");
    
    // Initialize GSM module first (needed for emergency SMS)
    Serial.println("[BOOT] Initializing GSM module...");
    if (!GSM_ON(GSM_INIT_DELAY)) {
        Serial.println("[BOOT] WARNING: GSM initialization failed, continuing anyway...");
    } else {
        Serial.println("[BOOT] GSM module initialized");
    }
    
    // Wait a bit for GSM to stabilize
    delay(2000);
    
    // Setup WiFi
    Serial.println("[BOOT] Setting up WiFi...");
    if (!setup_wifi()) {
        Serial.println("[BOOT] ERROR: WiFi setup failed!");
        
        // Send emergency SMS if WiFi fails
        if (isEmergencySMSEnabled() && gsmInitialized) {
            Serial.println("[BOOT] Sending emergency SMS about WiFi failure...");
            String message = "SMS Gateway ALERT: WiFi connection failed on boot! Device may be offline.";
            sendSMS(getEmergencyPhoneNumber(), message);
        }
        
        // Continue anyway - might recover later
    }
    
    mqttClient.setServer(mqtt_server, mqtt_port);
    mqttClient.setCallback(mqttCallback);
    mqttClient.setKeepAlive(60);
    mqttClient.setSocketTimeout(5);
    mqttClient.setBufferSize(768);
    configureOta();

    if (wifiConnected) {
        Serial.println("[BOOT] Setting up MQTT...");
        reconnectMQTT();
        ensureOta();
    } else {
        Serial.println("[BOOT] WiFi down — MQTT and OTA start after the link returns");
    }
    
    // Initialize NTP for timestamps
    Serial.println("[BOOT] Configuring NTP...");
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER);
    delay(2000); // Wait for NTP sync
    
    // Announce reset if MQTT is connected
    if (mqttConnected) {
        announceReset();
        publishFleetStatus();
    } else if (gsmInitialized && isEmergencySMSEnabled()) {
        // Send SMS about reset if MQTT unavailable
        String message = "SMS Gateway: Device reset (boot #" + String(bootCount) + "). MQTT unavailable.";
        sendSMS(getEmergencyPhoneNumber(), message);
    }
    
    // Clear old SMS messages (optional - helps prevent buffer overflow)
    if (gsmInitialized) {
        clearSMSBuffer();
    }
    
    Serial.println("========================================");
    Serial.println("SMS Gateway Ready!");
    Serial.println("========================================");
    Serial.println();
    
    // Send "Device Online" SMS notification after successful initialization
    if (gsmInitialized && isEmergencySMSEnabled()) {
        Serial.println("[BOOT] Sending 'Device Online' SMS notification...");
        
        String message = "SMS Gateway: Device is ONLINE\n";
        message += "Boot #" + String(bootCount) + "\n";
        
        if (wifiConnected) {
            message += "WiFi: Connected\n";
            message += "IP: " + WiFi.localIP().toString() + "\n";
        } else {
            message += "WiFi: Disconnected\n";
        }
        
        if (mqttConnected) {
            message += "MQTT: Connected\n";
        } else {
            message += "MQTT: Disconnected\n";
        }
        
        message += "GSM: " + String(gsmInitialized ? "Ready" : "Not Ready");
        
        if (sendSMS(getEmergencyPhoneNumber(), message)) {
            Serial.println("[BOOT] 'Device Online' SMS sent successfully");
        } else {
            Serial.println("[BOOT] WARNING: Failed to send 'Device Online' SMS");
        }
    }
}

/**
 * Main loop
 */
void loop() {
    // Feed watchdog
    esp_task_wdt_reset();

    // Match WiFi flags to the stack as soon as the link is back (not only on the 60s WiFi check)
    syncWifiLinkState();
    ensureOta();
    if (WiFi.status() == WL_CONNECTED) {
        ArduinoOTA.handle();
    }
    if (otaInProgress) {
        if (voice.phase != VOICE_IDLE) requestHangup();
        serviceVoiceCall();
        delay(10);
        return;
    }

    // Check WiFi connection
    unsigned long now = millis();
    if (now - lastWifiCheck > WIFI_CHECK_INTERVAL) {
        lastWifiCheck = now;
        checkAndReconnectWiFi();
    }
    
    // Maintain MQTT connection
    if (wifiConnected) {
        bool currentMqttConnected = mqttClient.connected();
        
        // Detect disconnect
        if (!currentMqttConnected && lastMqttConnected) {
            Serial.println("[MQTT] WARNING: Connection lost!");
            if (isEmergencySMSEnabled() && gsmInitialized) {
                String message = "SMS Gateway ALERT: MQTT connection lost! Attempting recovery...";
                sendSMS(getEmergencyPhoneNumber(), message);
            }
        }
        
        if (!currentMqttConnected) {
            reconnectMQTT();
        } else {
            mqttClient.loop();
        }
        
        lastMqttConnected = mqttClient.connected();
    }
    
    // Publish periodic status
    if (mqttConnected && (now - lastStatusPublish > STATUS_PUBLISH_INTERVAL)) {
        publishFleetStatus();
    }
    
    serviceVoiceCall();

    // Check for new SMS messages. AT reads would tear down an active voice call.
    if (gsmInitialized && voice.phase == VOICE_IDLE) {
        int index = newMessageIndex(0);
        if (index > 0) {
            String SMS = readSMS(index);
            String ID = getSenderID(index);
            
            Serial.println("[SMS] New message received!");
            Serial.print("[SMS] From: ");
            Serial.println(ID);
            Serial.print("[SMS] Text: ");
            Serial.println(SMS);
            
            // Publish received SMS to MQTT
            if (mqttConnected) {
                mqttClient.publish(MQTT_TOPIC_RECEIVE_FROM, ID.c_str());
                mqttClient.publish(MQTT_TOPIC_RECEIVE_TEXT, SMS.c_str());
                publishTimestamp(MQTT_TOPIC_RECEIVE_TIMESTAMP);
            } else {
                Serial.println("[SMS] WARNING: MQTT not connected, SMS not published");
            }
            
            smsReceived = true;
            
            // Delete the SMS after reading (prevents buffer overflow)
            if (deleteSMS(index)) {
                Serial.println("[SMS] Message deleted from buffer");
            } else {
                Serial.println("[SMS] WARNING: Failed to delete message (may remain in buffer)");
            }
        }
    }
    
    // Check watchdog devices
    if (now - lastWatchdogCheck > 10000) { // Check every 10 seconds
        lastWatchdogCheck = now;
        for (int i = 0; i < MAX_WATCHDOG_DEVICES; i++) {
            if (watchdogDevices[i].isActive && watchdogDevices[i].isOnline) {
                if (now - watchdogDevices[i].lastHeartbeat > (watchdogDevices[i].interval * 2000UL)) {
                    watchdogDevices[i].isOnline = false;
                    watchdogDevices[i].offlineSince = now;
                    watchdogDevices[i].lostSmsSent = false;
                    String msg = "Watchdog: Device [" + watchdogDevices[i].name + "] heartbeat late (" + String(watchdogDevices[i].interval * 2) + "s). SMS waits for a sustained outage.";
                    Serial.println("[WATCHDOG] " + msg);
                    publishError("WatchdogTimeout", "Connection lost for " + watchdogDevices[i].name);
                    publishWatchdogStatus();
                }
            } else if (watchdogDevices[i].isActive && !watchdogDevices[i].isOnline &&
                       watchdogDevices[i].offlineSince != 0 && !watchdogDevices[i].lostSmsSent) {
                const bool graceElapsed =
                    (now - watchdogDevices[i].offlineSince) >= WATCHDOG_SMS_OFFLINE_GRACE_MS;
                const bool cooldownElapsed = watchdogDevices[i].lastLostSmsMs == 0 ||
                    (now - watchdogDevices[i].lastLostSmsMs) >= WATCHDOG_SMS_COOLDOWN_MS;
                if (graceElapsed && cooldownElapsed && isEmergencySMSEnabled() && gsmInitialized) {
                    String msg = "Watchdog ALERT: Device [" + watchdogDevices[i].name +
                                 "] connection LOST (offline " +
                                 String(WATCHDOG_SMS_OFFLINE_GRACE_MS / 60000UL) + " min)";
                    Serial.println("[WATCHDOG] " + msg);
                    if (sendSMS(getEmergencyPhoneNumber(), msg)) {
                        watchdogDevices[i].lostSmsSent = true;
                        watchdogDevices[i].lastLostSmsMs = now;
                    } else {
                        Serial.println("[WATCHDOG] lost SMS failed; will retry after cooldown");
                        // Still start the cooldown so a modem error cannot text every 10 s.
                        watchdogDevices[i].lastLostSmsMs = now;
                    }
                }
            }
        }
        
        // Always publish status periodically if check triggered
        publishWatchdogStatus();
    }

    if (watchdogRecoverySms.length() > 0) {
        String msg = watchdogRecoverySms;
        watchdogRecoverySms = "";
        if (isEmergencySMSEnabled() && gsmInitialized) {
            sendSMS(getEmergencyPhoneNumber(), msg);
        }
    }
    
    // Small delay to prevent watchdog issues
    delay(100);
}

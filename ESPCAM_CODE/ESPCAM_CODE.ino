#include <WiFi.h>
#include <WebSocketsClient.h>
#include "esp_camera.h"
#include <Preferences.h>
#include <ArduinoJson.h>
#include <SD_MMC.h>


#define CAMERA_MODEL_AI_THINKER
#define PWDN_GPIO_NUM       32
#define RESET_GPIO_NUM      -1
#define XCLK_GPIO_NUM        0
#define SIOD_GPIO_NUM       26
#define SIOC_GPIO_NUM       27
#define Y9_GPIO_NUM         35
#define Y8_GPIO_NUM         34
#define Y7_GPIO_NUM         39
#define Y6_GPIO_NUM         36
#define Y5_GPIO_NUM         21
#define Y4_GPIO_NUM         19
#define Y3_GPIO_NUM         18
#define Y2_GPIO_NUM          5
#define VSYNC_GPIO_NUM      25
#define HREF_GPIO_NUM       23
#define PCLK_GPIO_NUM       22


#define FLASH_LED_PIN       4    
#define PIR_SENSOR_PIN      14   


const char* DEFAULT_SSID = "i98";
const char* DEFAULT_PASS = "12345678";
const char* WS_SERVER_IP = "animaux-securiser.onrender.com";
const uint16_t WS_SERVER_PORT = 443;
const char* WS_PATH = "/";


#define WIFI_CONNECT_TIMEOUT_MS 6000
#define WIFI_RECONNECT_INTERVAL 30000
#define HEARTBEAT_INTERVAL      15000
#define PIR_COOLDOWN            10000


#define LED_STATUS_ON           HIGH   
#define LED_STATUS_OFF          LOW
#define LED_FLASH_ON            LOW   
#define LED_FLASH_OFF           HIGH


Preferences preferences;
WebSocketsClient webSocket;
bool is_registered = false;
bool security_active = false;  
unsigned long lastHeartbeat = 0;
unsigned long pir_delay = 0;
unsigned long reconnect_attempt = 0;
unsigned long wifi_reconnect_attempt = 0;


void saveNetworkConfig(const char* ssid, const char* password) {
    preferences.begin("config", false);
    preferences.putString("ssid", ssid);
    preferences.putString("pass", password);
    preferences.end();
    Serial.printf("Config réseau sauvegardée: SSID='%s'\n", ssid);
}

void saveSecurityState(bool state) {
    preferences.begin("config", false);
    preferences.putBool("security", state);
    preferences.end();
    Serial.printf("Sécurité sauvegardée: %s\n", state ? "ACTIVÉE" : "DÉSACTIVÉE");
}

void loadConfig() {
    preferences.begin("config", true);
    security_active = preferences.getBool("security", true); 
    preferences.end();
    Serial.printf("Sécurité chargée: %s\n", security_active ? "ACTIVÉE" : "DÉSACTIVÉE");
}


bool attemptWiFiConnect(const char* ssid, const char* password, bool isDefault) {
    WiFi.disconnect(true);
    delay(100);
    WiFi.setScanMethod(WIFI_FAST_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(ssid, password);

    Serial.printf("\nTentative WiFi (%s): %s...", isDefault ? "DEFAUT" : "SAUVÉ", ssid);

    if (WiFi.waitForConnectResult(WIFI_CONNECT_TIMEOUT_MS) == WL_CONNECTED) {
        Serial.println(" CONNECTÉ !");
        Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
        WiFi.setAutoReconnect(true);
        return true;
    } else {
        Serial.printf(" ÉCHEC\n");
        return false;
    }
}

void connectWiFi() {
    preferences.begin("config", true);
    String saved_ssid = preferences.getString("ssid", "");
    String saved_pass = preferences.getString("pass", "");
    preferences.end();

    bool connected = false;

    if (saved_ssid.length() > 0 && saved_ssid != DEFAULT_SSID) {
        connected = attemptWiFiConnect(saved_ssid.c_str(), saved_pass.c_str(), false);
    }

    if (!connected) {
        Serial.println("Retour au réseau par défaut...");
        connected = attemptWiFiConnect(DEFAULT_SSID, DEFAULT_PASS, true);
    }

    if (!connected) {
        Serial.println("ÉCHEC TOTAL WiFi. Mode dégradé.");
    }
}

void checkAndReconnectWiFi() {
    if (WiFi.status() != WL_CONNECTED && (millis() - wifi_reconnect_attempt > WIFI_RECONNECT_INTERVAL)) {
        Serial.println("WiFi perdu. Reconnexion...");
        connectWiFi();
        wifi_reconnect_attempt = millis();
    }
}


bool initCamera() {
    camera_config_t config;
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer = LEDC_TIMER_0;
    config.pin_d0 = Y2_GPIO_NUM;
    config.pin_d1 = Y3_GPIO_NUM;
    config.pin_d2 = Y4_GPIO_NUM;
    config.pin_d3 = Y5_GPIO_NUM;
    config.pin_d4 = Y6_GPIO_NUM;
    config.pin_d5 = Y7_GPIO_NUM;
    config.pin_d6 = Y8_GPIO_NUM;
    config.pin_d7 = Y9_GPIO_NUM;
    config.pin_xclk = XCLK_GPIO_NUM;
    config.pin_pclk = PCLK_GPIO_NUM;
    config.pin_vsync = VSYNC_GPIO_NUM;
    config.pin_href = HREF_GPIO_NUM;
    config.pin_sscb_sda = SIOD_GPIO_NUM;
    config.pin_sscb_scl = SIOC_GPIO_NUM;
    config.pin_pwdn = PWDN_GPIO_NUM;
    config.pin_reset = RESET_GPIO_NUM;
    config.xclk_freq_hz = 10000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size = FRAMESIZE_VGA;
    config.jpeg_quality = 25;
    config.fb_count = 1;
    config.grab_mode = CAMERA_GRAB_LATEST;

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("Échec init caméra: 0x%x\n", err);
        return false;
    }
    Serial.println("Caméra initialisée");
    return true;
}


bool initSD() {
    if (!SD_MMC.begin("/sdcard", true)) {
        Serial.println("Échec montage SD");
        return false;
    }
    uint8_t cardType = SD_MMC.cardType();
    if (cardType == CARD_NONE) {
        Serial.println("Aucune carte SD détectée");
        return false;
    }
    Serial.printf("SD OK: %s, %llu Mo\n",
                  cardType == CARD_SDHC ? "SDHC" : "SDSC",
                  SD_MMC.cardSize() / (1024 * 1024));
    return true;
}


void sendJson(const JsonDocument& doc) {
    if (webSocket.isConnected()) {
        String output;
        serializeJson(doc, output);
        webSocket.sendTXT(output);
        Serial.printf("TX: %s\n", output.c_str());
    }
}

void registerClient() {
    StaticJsonDocument<100> doc;
    doc["type"] = "register";
    doc["device"] = "esp32-cam";
    sendJson(doc);
}

void sendAlert(const char* message) {
    StaticJsonDocument<200> doc;
    doc["type"] = "alert";
    doc["device"] = "esp32-cam";
    doc["message"] = message;
    sendJson(doc);
}

void sendCommandResponse(bool success, const char* message) {
    StaticJsonDocument<200> doc;
    doc["type"] = "command_response";
    doc["success"] = success;
    doc["message"] = message;
    sendJson(doc);
}


void captureAndSendImage() {
    digitalWrite(FLASH_LED_PIN, LED_FLASH_ON);  
    delay(400);

    camera_fb_t * fb = esp_camera_fb_get();
    if (!fb) {
        Serial.println("ÉCHEC capture image");
        sendCommandResponse(false, "Erreur capture");
        digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);
        delay(1000);
        return;
    }

    if (webSocket.isConnected() && is_registered) {
        webSocket.sendBIN(fb->buf, fb->len);
        Serial.printf("Photo envoyée: %u bytes\n", fb->len);
        sendAlert("Mouvement détecté !");
    } else {
        String filename = "/CAPTURE_" + String(millis()) + ".jpg";
        File file = SD_MMC.open(filename, FILE_WRITE);
        if (file) {
            file.write(fb->buf, fb->len);
            file.close();
            Serial.printf("Sauvegardé SD: %s\n", filename.c_str());
        } else {
            Serial.println("Échec écriture SD");
        }
    }

    digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);  
    esp_camera_fb_return(fb);
    
}


void handleWebSocketEvent(WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            Serial.println("[WS] Déconnecté du serveur");
            is_registered = false;
            updateConnectionLED();
            break;

        case WStype_CONNECTED:
            Serial.printf("[WS] Connecté à wss://%s:%d%s\n", WS_SERVER_IP, WS_SERVER_PORT, WS_PATH);
            registerClient();
            updateConnectionLED();
            break;

        case WStype_TEXT:
            {
                String text = (char*)payload;
                Serial.printf("[WS] Reçu: %s\n", text.c_str());

                StaticJsonDocument<1024> doc;
                DeserializationError error = deserializeJson(doc, payload);
                if (error) {
                    Serial.printf("Erreur JSON: %s\n", error.c_str());
                    sendCommandResponse(false, "JSON invalide");
                    return;
                }

                const char* msgType = doc["type"] | "";

                
                if (strcmp(msgType, "security_config") == 0) {
                    Serial.println("security_config reçu");
                    serializeJsonPretty(doc, Serial);  

                    JsonObject params = doc["params"];
                    if (!params) {
                        sendCommandResponse(false, "params manquant");
                        return;
                    }

                    bool alarmEnabled = params["alarmEnabled"] | false;
                    if (params.containsKey("enabled")) alarmEnabled = params["enabled"];
                    if (params.containsKey("security")) alarmEnabled = params["security"];

                    Serial.printf("alarmEnabled = %s\n", alarmEnabled ? "TRUE" : "FALSE");

                    security_active = alarmEnabled;
                    saveSecurityState(security_active);
                    sendCommandResponse(true, security_active ? "PIR ACTIVÉ" : "PIR DÉSACTIVÉ");
                }

                
                else if (strcmp(msgType, "network_config") == 0) {
                    JsonObject params = doc["params"];
                    if (!params) {
                        sendCommandResponse(false, "params manquant");
                        return;
                    }
                    const char* ssid = params["ssid"] | "";
                    const char* pass = params["password"] | "";

                    if (strlen(ssid) == 0 || strlen(pass) == 0) {
                        sendCommandResponse(false, "SSID/pass vide");
                        return;
                    }

                    saveNetworkConfig(ssid, pass);
                    sendCommandResponse(true, "WiFi appliqué. Redémarrage...");
                    delay(2000);
                    ESP.restart();
                }

                
                else if (strcmp(msgType, "registered") == 0) {
                    is_registered = true;
                    Serial.println("Enregistrement confirmé");
                    updateConnectionLED();
                }
                else if (strcmp(msgType, "pong") == 0) {
                    lastHeartbeat = millis();
                }
                else if (strcmp(msgType, "capture_request") == 0) {
                    Serial.println("Capture manuelle demandée");
                    captureAndSendImage();
                    sendCommandResponse(true, "Capture effectuée");
                }
            }
            break;

        default:
            break;
    }
}


void connectWebSocket() {
    if (WiFi.status() != WL_CONNECTED) return;

    if (!webSocket.isConnected() && (millis() - reconnect_attempt > 10000)) {
        webSocket.disconnect();
        delay(100);
        webSocket.beginSSL(WS_SERVER_IP, WS_SERVER_PORT, WS_PATH);
        webSocket.onEvent(handleWebSocketEvent);
        webSocket.setReconnectInterval(10000);
        webSocket.enableHeartbeat(HEARTBEAT_INTERVAL, 3000, 2);
        Serial.println("Tentative connexion WSS...");
        reconnect_attempt = millis();
    }
}


void checkPIR() {
    static unsigned long lastDebug = 0;
    if (millis() - lastDebug > 5000) {
        Serial.printf("PIR: security=%s, cooldown=%lu ms\n",
                      security_active ? "ON" : "OFF",
                      (millis() < pir_delay) ? (pir_delay - millis()) : 0);
        lastDebug = millis();
    }

    if (!security_active || (millis() < pir_delay)) return;

    if (digitalRead(PIR_SENSOR_PIN) == HIGH) {
        Serial.println("MOUVEMENT DÉTECTÉ !");
        captureAndSendImage();
        pir_delay = millis() + PIR_COOLDOWN;
    }
}


void updateConnectionLED() {
    bool ws_ok = webSocket.isConnected() && is_registered;
    digitalWrite(FLASH_LED_PIN, ws_ok ? LED_STATUS_ON : LED_STATUS_OFF);
}


void setup() {
    Serial.begin(115200);
    delay(1000);
    Serial.println("\n=== ESP32-CAM SÉCURITÉ ===");

    
    pinMode(FLASH_LED_PIN, OUTPUT);
    digitalWrite(FLASH_LED_PIN, LED_STATUS_OFF);

    pinMode(PIR_SENSOR_PIN, INPUT_PULLDOWN);

   
    pir_delay = 0;
    lastHeartbeat = 0;
    reconnect_attempt = 0;
    wifi_reconnect_attempt = 0;

    loadConfig();
 
    if (!initCamera()) {
        Serial.println("CAMÉRA HS → CLIGNOTEMENT FLASH");
        while(1) {
            digitalWrite(FLASH_LED_PIN, LED_STATUS_ON);
            delay(200);
            digitalWrite(FLASH_LED_PIN, LED_STATUS_OFF);
            delay(200);
        }
    }

    
    if (!initSD()) {
        Serial.println("SD indisponible (Mode dégradé)");
    }

    WiFi.mode(WIFI_STA);
    delay(200);
    connectWiFi();
    updateConnectionLED();
    
}


void loop() {
    checkAndReconnectWiFi();

    if (WiFi.status() == WL_CONNECTED) {
        webSocket.loop();
        connectWebSocket();

        if (webSocket.isConnected() && !is_registered) {
            registerClient();
        }

        if (webSocket.isConnected() && (millis() - lastHeartbeat > HEARTBEAT_INTERVAL)) {
            webSocket.sendTXT("{\"type\":\"ping\"}");
            lastHeartbeat = millis();
        }
    }

       
        checkPIR();
        
    updateConnectionLED();
    delay(50);

}
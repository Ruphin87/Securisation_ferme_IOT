#include <WiFi.h>
#include <WebSocketsClient.h>
#include "esp_camera.h"
#include <Preferences.h>
#include <ArduinoJson.h>
#include <SD_MMC.h>
#include "base64.h" 


#define CAMERA_MODEL_AI_THINKER
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22

#define FLASH_LED_PIN 4
#define PIR_SENSOR_PIN 13


const char* DEFAULT_SSID = "Redmi Note 9";
const char* DEFAULT_PASS = "henry94@ENI";


const char* WS_SERVER_IP = "animaux-securiser.onrender.com";
const uint16_t WS_SERVER_PORT = 443;
const char* WS_PATH = "/";

#define WIFI_CONNECT_TIMEOUT_MS 10000
#define WIFI_RECONNECT_INTERVAL 30000
#define HEARTBEAT_INTERVAL 15000
#define PIR_COOLDOWN 10000
#define WS_RECONNECT_INTERVAL 15000
#define STARTUP_STABILIZATION 5000

#define LED_FLASH_ON LOW
#define LED_FLASH_OFF HIGH
#define MIN_JPEG_SIZE 500


Preferences preferences;
WebSocketsClient webSocket;

bool is_registered = false;
bool security_active = false;
unsigned long lastHeartbeat = 0;
unsigned long pir_delay = 0;
unsigned long reconnect_attempt = 0;
unsigned long wifi_reconnect_attempt = 0;
unsigned long startup_time = 0;
uint8_t wifi_retry_count = 0;
bool ws_stable = false;
bool camera_healthy = true;
bool sd_available = false;
unsigned long last_ws_stable = 0;
unsigned long last_camera_check = 0;


void connectWiFi();
void connectWebSocket();
bool initCamera();
void reinitialisation();


void saveNetworkConfig(const char* ssid, const char* password) {
    preferences.begin("config", false);
    preferences.putString("ssid", ssid);
    preferences.putString("pass", password);
    preferences.end();
}

void saveSecurityState(bool state) {
    preferences.begin("config", false);
    preferences.putBool("security", state);
    preferences.end();
}

void loadConfig() {
    preferences.begin("config", false);
    security_active = preferences.getBool("security", false);
    preferences.end();
}


bool attemptWiFiConnect(const char* ssid, const char* password, bool isDefault) {
    WiFi.disconnect(false);
    delay(150);
    WiFi.setScanMethod(WIFI_FAST_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(ssid, password);

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < WIFI_CONNECT_TIMEOUT_MS) {
        delay(100);
    }

    if (WiFi.status() == WL_CONNECTED) {
        WiFi.setAutoReconnect(true);
        wifi_retry_count = 0;
        return true;
    } else {
        return false;
    }
}

void connectWiFi() {
    if (wifi_retry_count >= 5) {
        delay(60000);
        wifi_retry_count = 0;
    }

    preferences.begin("config", true);
    String saved_ssid = preferences.getString("ssid", "");
    String saved_pass = preferences.getString("pass", "");
    preferences.end();

    bool connected = false;

    if (saved_ssid.length() > 0 && saved_ssid != DEFAULT_SSID) {
        connected = attemptWiFiConnect(saved_ssid.c_str(), saved_pass.c_str(), false);
    }

    if (!connected) {
        connected = attemptWiFiConnect(DEFAULT_SSID, DEFAULT_PASS, true);
    }

    if (!connected) {
        wifi_retry_count++;
    }
}

void checkAndReconnectWiFi() {
    if (WiFi.status() != WL_CONNECTED && (millis() - wifi_reconnect_attempt > WIFI_RECONNECT_INTERVAL)) {
        is_registered = false;
        ws_stable = false;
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
    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size = FRAMESIZE_VGA;
    config.jpeg_quality = 25; 
    config.fb_count = 1;
    config.grab_mode = CAMERA_GRAB_LATEST;
    
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        return false;
    }
    
    return true;
}

void checkCameraHealth() {
    if (millis() - last_camera_check < 60000) return;
    last_camera_check = millis();

    camera_fb_t * fb = esp_camera_fb_get();
    if (fb) {
        if (fb->len > MIN_JPEG_SIZE) { 
            camera_healthy = true;
        } else {
            camera_healthy = false;
        }
        esp_camera_fb_return(fb);
    } else {
        camera_healthy = false;
        if (initCamera()) {
            camera_healthy = true;
        }
    }
}


bool initSD() {
    SD_MMC.end();
    delay(200);
    if (SD_MMC.begin("/sdcard", true)) {
        uint8_t cardType = SD_MMC.cardType();
        if (cardType == CARD_NONE) {
            return false;
        }
        return true;
    } else {
        return false;
    }
}


void sendJson(const JsonDocument& doc) {
    if (webSocket.isConnected() && is_registered) {
        String output;
        serializeJson(doc, output);
        webSocket.sendTXT(output);
    }
}

void registerClient() {
    StaticJsonDocument<100> doc;
    doc["type"] = "register";
    doc["device"] = "esp32-cam";
    if (webSocket.isConnected()) {
        String output;
        serializeJson(doc, output);
        webSocket.sendTXT(output);
    }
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


void captureAndSendImage(const char* triggerType = "PIR_Motion") {
    
    digitalWrite(FLASH_LED_PIN, LED_FLASH_ON); 
    delay(500);
   
   
    camera_fb_t * fb = esp_camera_fb_get();
     digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);

    if (!fb || fb->len < MIN_JPEG_SIZE) {
        sendCommandResponse(false, "Erreur capture/Image invalide");
        if (fb) esp_camera_fb_return(fb);
        reinitialisation(); 
        return;
    }
    
    if (webSocket.isConnected()) {
        
        String base64String = base64::encode(fb->buf, fb->len);
        
        if (base64String.length() > 0) {
            
            DynamicJsonDocument doc(base64String.length() + 200); 
            doc["type"] = "image_data"; 
            doc["data"] = base64String; 
            doc["trigger"] = triggerType;
            doc["success"] = true;
            
            String json;
            serializeJson(doc, json);
            
            webSocket.sendTXT(json); 
            
            sendCommandResponse(true, "Image Base64 envoyée.");

        } else {
            sendCommandResponse(false, "Erreur lors de l'encodage Base64.");
        }
    } else { 
       
        if (sd_available) {
            String filename = "/IMG_" + String(millis()) + ".jpg";
            File file = SD_MMC.open(filename, FILE_WRITE);
            if (file) {
                file.write(fb->buf, fb->len);
                file.close();
                sendCommandResponse(true, "Image sauvegarde sur SD");
            } else {
                sendCommandResponse(false, "Échec écriture SD");
            }
        } else {
            sendCommandResponse(false, "WS déconnecté, image non envoyée/sauvegardée.");
        }
    } 

   
    esp_camera_fb_return(fb);
}



void reinitialisation() {
    esp_camera_deinit();
    camera_healthy = initCamera();
    is_registered = false;
    ws_stable = false;
    connectWiFi();
    connectWebSocket();
}

void handleWebSocketEvent(WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            is_registered = false;
            ws_stable = false;
            break;

        case WStype_CONNECTED:
            delay(500);
            registerClient();
            lastHeartbeat = millis();
            break;

        case WStype_TEXT: {
            StaticJsonDocument<1024> doc;
            DeserializationError error = deserializeJson(doc, payload);
            
            if (error) return;
            
            const char* msgType = doc["type"] | "";

            if (strcmp(msgType, "security_config") == 0) {
                JsonObject params = doc["params"];
                if (!params) return;
                
                bool alarmEnabled = params["alarmEnabled"] | params["enabled"] | params["security"] | false;
                
                security_active = alarmEnabled;
                saveSecurityState(security_active);
                
                if (security_active) {
                    pir_delay = millis() + PIR_COOLDOWN;
                    sendCommandResponse(true, "PIR ACTIVÉ (Cooldown 10s)");
                } else {
                    sendCommandResponse(true, "PIR DÉSACTIVÉ");
                }
            }
            else if (strcmp(msgType, "network_config") == 0) {
                JsonObject params = doc["params"];
                if (!params) return;
                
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
                ws_stable = true;
                last_ws_stable = millis();
            }
            else if (strcmp(msgType, "pong") == 0) {
                lastHeartbeat = millis();
            }
            else if (strcmp(msgType, "capture_request") == 0) {
                captureAndSendImage("Manual_Request");
            }
            break;
        }

        case WStype_ERROR:
            is_registered = false;
            ws_stable = false;
            break;

        default:
            break;
    }
}

void connectWebSocket() {
    if (WiFi.status() != WL_CONNECTED) return;
    
    if (!webSocket.isConnected() && (millis() - reconnect_attempt > WS_RECONNECT_INTERVAL)) {
        webSocket.disconnect();
        delay(300);
        webSocket.beginSSL(WS_SERVER_IP, WS_SERVER_PORT, WS_PATH, "", ""); 
        webSocket.onEvent(handleWebSocketEvent);
        webSocket.setReconnectInterval(WS_RECONNECT_INTERVAL);
        webSocket.enableHeartbeat(HEARTBEAT_INTERVAL, 5000, 2);
        reconnect_attempt = millis();
    }
}

void checkPIR() {
    if (!security_active) return;
    if (millis() < pir_delay) return;
    if (!is_registered) return;
      
    int pirValue = digitalRead(PIR_SENSOR_PIN);

    if (pirValue == HIGH) {
        sendAlert("Mouvement détecté par PIR");
        delay(800);
        captureAndSendImage("PIR_Motion");
        pir_delay = millis() + PIR_COOLDOWN;
    }
}

void setup() {
    Serial.begin(115200);
    delay(500);

    startup_time = millis();

    pinMode(FLASH_LED_PIN, OUTPUT);
    digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);
    pinMode(PIR_SENSOR_PIN, INPUT_PULLDOWN); 

    pir_delay = millis() + (PIR_COOLDOWN * 2);

    loadConfig();

    WiFi.mode(WIFI_STA);
    WiFi.persistent(false);
    delay(200);
    connectWiFi();
    
    camera_healthy = initCamera();
    if (!camera_healthy) {}

    sd_available = initSD();
    if (!sd_available) {}

    delay(STARTUP_STABILIZATION);
}

void loop() {
    webSocket.loop();
    checkAndReconnectWiFi();
    connectWebSocket();
    
    if (webSocket.isConnected() && !is_registered && (millis() - reconnect_attempt > 5000)) {
        registerClient();
        reconnect_attempt = millis();
    }

    if (webSocket.isConnected() && is_registered && (millis() - lastHeartbeat > HEARTBEAT_INTERVAL)) {
        StaticJsonDocument<50> doc;
        doc["type"] = "ping";
        sendJson(doc);
        lastHeartbeat = millis();
    }

    checkPIR();
    checkCameraHealth();

    delay(20);
}
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <MFRC522.h>
#include <SPI.h>

#define LED_OK_PIN      15
#define LED_ERROR_PIN   4
#define FIL_DETECT_PIN  34
#define BUZZER_PIN      14
#define RELAY_LAMP      25
#define RFID_SERVO_PIN  27
#define ON_OFF_BUTTON   35
#define SS_PIN          21
#define RST_PIN         22


const char* DEFAULT_SSID = "i98";
const char* DEFAULT_PASS = "12345678";
const char* WS_SERVER_IP = "animaux-securiser.onrender.com";
const uint16_t WS_SERVER_PORT = 443;
const char* WS_PATH = "/";


#define WIFI_CONNECT_TIMEOUT_MS 6000
#define WIFI_CHANNEL            6

struct Config {
  char ssid[64];
  char pass[64];
};
Config deviceConfig;

Preferences preferences;
WebSocketsClient webSocket;
Servo rfidServo;
MFRC522 mfrc522(SS_PIN, RST_PIN);

byte authorizedUID[4] = {0xC3, 0x9B, 0xB5, 0x1A};

bool security_active = false;
bool is_registered = false;
bool system_powered = true;
unsigned long lastHeartbeat = 0;
unsigned long intrusion_delay = 0;
unsigned long reconnect_attempt = 0;
unsigned long wifi_reconnect_attempt = 0;

const unsigned long WIFI_RECONNECT_INTERVAL = 30000;
const unsigned long HEARTBEAT_INTERVAL = 15000;


void saveNetworkConfig() {
    preferences.begin("config", false);
    preferences.putString("ssid", deviceConfig.ssid);
    preferences.putString("pass",deviceConfig.pass);
    preferences.end();
    Serial.printf("Config réseau sauvegardée");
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
    String savedSSID = preferences.getString("ssid", DEFAULT_SSID);
    String savedPASS = preferences.getString("pass", DEFAULT_PASS);
    savedSSID.toCharArray(deviceConfig.ssid, sizeof(deviceConfig.ssid));
    savedPASS.toCharArray(deviceConfig.pass, sizeof(deviceConfig.pass));
    preferences.end();
    Serial.printf("Sécurité chargée: %s\n", security_active ? "ACTIVÉE" : "DÉSACTIVÉE");
}


bool attemptWiFiConnect(const char* ssid, const char* password, bool isDefault) {
    WiFi.disconnect(true);
    delay(100);

    WiFi.setScanMethod(WIFI_FAST_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(ssid, password, WIFI_CHANNEL);

    Serial.printf("\nTentative WiFi (%s): %s...", isDefault ? "DEFAUT" : "SAUVÉ", ssid);

    if (WiFi.waitForConnectResult(WIFI_CONNECT_TIMEOUT_MS) == WL_CONNECTED) {
        Serial.println("\nWiFi connecté !");
        Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
        WiFi.setAutoReconnect(true);
        digitalWrite(LED_OK_PIN, HIGH);
        digitalWrite(LED_ERROR_PIN, LOW);
        return true;
    } else {
        Serial.printf("\nÉchec connexion à %s\n", ssid);
        digitalWrite(LED_OK_PIN, LOW);
        digitalWrite(LED_ERROR_PIN, HIGH);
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
        Serial.println("Échec total WiFi. Mode dégradé.");
    }
}

void checkAndReconnectWiFi() {
    if (WiFi.status() != WL_CONNECTED && (millis() - wifi_reconnect_attempt > WIFI_RECONNECT_INTERVAL)) {
        Serial.println("WiFi perdu. Reconnexion...");
        connectWiFi();
        wifi_reconnect_attempt = millis();
    }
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
    doc["device"] = "esp32-standard";
    sendJson(doc);
    Serial.println("Enregistrement envoyé...");
}

void sendAlert(const char* message) {
    StaticJsonDocument<200> doc;
    doc["type"] = "alert";
    doc["device"] = "esp32-standard";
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


void handleWebSocketEvent(WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            Serial.println("[WS] Déconnecté");
            is_registered = false;
            digitalWrite(LED_OK_PIN, LOW);
            sendCommandResponse(true, "ESP32 non connecté au serveur");
            digitalWrite(LED_ERROR_PIN, HIGH);
            break;

        case WStype_CONNECTED:
            Serial.printf("[WS] Connecté à wss://%s:%d\n", WS_SERVER_IP, WS_SERVER_PORT);
            registerClient();
            sendCommandResponse(true, "ESP32 connecté au serveur");
            digitalWrite(LED_OK_PIN, HIGH);
            digitalWrite(LED_ERROR_PIN, LOW);
            break;

        case WStype_TEXT:
            {
                String text = (char*)payload;
                Serial.printf("[WS] Reçu: %s\n", text.c_str());

                StaticJsonDocument<512> doc;
                DeserializationError error = deserializeJson(doc, payload, length);
                if (error) {
                    sendCommandResponse(false, "Erreur JSON");
                    return;
                }

                const char* msgType = doc["type"] | "";

               
                if (strcmp(msgType, "network_config") == 0) {
                    JsonObject params = doc["params"];
                if (params.containsKey("ssid") && params.containsKey("pass")) {
                    String ssid = params["ssid"] | "";
                    String pass = params["password"] | "";
                  if (ssid.length() > 0) {
                    ssid.toCharArray(deviceConfig.ssid, sizeof(deviceConfig.ssid));
                    pass.toCharArray(deviceConfig.pass, sizeof(deviceConfig.pass));
                    saveNetworkConfig();
                    sendCommandResponse(true, "Nouveau WiFi appliqué. Redémarrage...");
                    connectWiFi();
                  }

                }else{
                    Serial.println("Parametre Manquant");
                }

                }

                
                else if (strcmp(msgType, "security_config") == 0) {
                    JsonObject params = doc["params"];
                    if (!params) {
                        sendCommandResponse(false, "Objet 'params' manquant");
                        return;
                    }

                    bool alarmEnabled = false;
                    if (params.containsKey("alarmEnabled")) {
                        alarmEnabled = params["alarmEnabled"] | false;
                    } else if (params.containsKey("state")) {
                        const char* state = params["state"] | "";
                        alarmEnabled = (strcmp(state, "active") == 0);
                    }

                    security_active = alarmEnabled;
                    saveSecurityState(security_active);
                    sendCommandResponse(true, security_active ? "Sécurité activée" : "Sécurité désactivée");
                }

               
                else if (strcmp(msgType, "turn_on_light") == 0) {
                    digitalWrite(BUZZER_PIN, HIGH);
                    digitalWrite(RELAY_LAMP, LOW);
                    delay(1000);
                    digitalWrite(BUZZER_PIN, LOW);
                    digitalWrite(RELAY_LAMP, HIGH);
                    sendCommandResponse(true, "Buzzer et lampe activé");
                }

            
                else if (strcmp(msgType, "registered") == 0) {
                    is_registered = true;
                    Serial.println("Enregistrement confirmé");
                }

               
                else if (strcmp(msgType, "pong") == 0) {
                    lastHeartbeat = millis();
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
        Serial.println("Connexion WSS → port 443");
        reconnect_attempt = millis();
    }
}


void checkFilDetection() {
    if (!security_active || (millis() < intrusion_delay)){return; } 

    

    if (digitalRead(FIL_DETECT_PIN) == HIGH) {
        Serial.println("INTRUSION FIL DÉTECTÉE !");
        sendAlert("Intrusion détectée par fil de sécurité");
        digitalWrite(RELAY_LAMP, LOW);
          for(int i=0; i<8; i++){
           digitalWrite(BUZZER_PIN, HIGH);
           delay(80);
           digitalWrite(BUZZER_PIN, LOW);
           delay(80);
        }
        delay(5000);
        digitalWrite(RELAY_LAMP, HIGH);
        
        intrusion_delay = millis() + 10000;
    }
    
}


void checkRFID() {
    if (!mfrc522.PICC_IsNewCardPresent() || !mfrc522.PICC_ReadCardSerial()) return;

    Serial.print("UID détecté : ");
    printUID(mfrc522.uid.uidByte, mfrc522.uid.size);

    if (isAuthorized(mfrc522.uid.uidByte)) {
        digitalWrite(LED_OK_PIN, HIGH);
        digitalWrite(LED_ERROR_PIN, LOW);
        rfidServo.write(90);
        delay(13000);
        rfidServo.write(0);
        delay(13000);
        digitalWrite(LED_OK_PIN, LOW);
    } else {
        digitalWrite(LED_ERROR_PIN, HIGH);
        delay(3000);
        sendAlert("Accès non autorisé (PORTE)");
        digitalWrite(LED_ERROR_PIN, LOW);
        delay(200);
          for(int i=0; i<8; i++){
           digitalWrite(BUZZER_PIN, HIGH);
           delay(80);
           digitalWrite(BUZZER_PIN, LOW);
           delay(80);
        }
        digitalWrite(RELAY_LAMP, LOW);
        delay(3000);
        digitalWrite(RELAY_LAMP, HIGH);
        delay(3000);
        
    }

    mfrc522.PICC_HaltA();
    delay(400);
}

void printUID(byte *uid, byte size) {
    for (byte i = 0; i < size; i++) {
        Serial.print(uid[i] < 0x10 ? " 0" : " ");
        Serial.print(uid[i], HEX);
    }
    Serial.println();
}

bool isAuthorized(byte *uid) {
    for (byte i = 0; i < 4; i++) {
        if (uid[i] != authorizedUID[i]) return false;
    }
    return true;
}


void checkPowerButton() {
    static bool lastState = HIGH;
    bool currentState = digitalRead(ON_OFF_BUTTON);
    if (currentState == LOW && lastState == HIGH) {
        delay(50);
        if (digitalRead(ON_OFF_BUTTON) == LOW) {
            //system_powered = !system_powered;
            Serial.printf("Système: %s\n", system_powered ? "ALLUMÉ" : "ÉTEINT");
            if (!system_powered) {
                rfidServo.write(0);
                digitalWrite(LED_OK_PIN, LOW);
                digitalWrite(LED_ERROR_PIN, LOW);
                digitalWrite(BUZZER_PIN, LOW);
            } else {
                //digitalWrite(LED_OK_PIN, HIGH);
            }
        }
    }
    lastState = currentState;
}


void setup() {
    Serial.begin(115200);
    delay(1000);
    Serial.println("\n=== ESP32-STANDARD SÉCURITÉ (FINAL) ===");

    pinMode(LED_OK_PIN, OUTPUT);
    pinMode(LED_ERROR_PIN, OUTPUT);
    pinMode(FIL_DETECT_PIN, INPUT_PULLDOWN);
    pinMode(ON_OFF_BUTTON, INPUT);
    pinMode(BUZZER_PIN, OUTPUT);
    pinMode(RELAY_LAMP, OUTPUT);
    digitalWrite(BUZZER_PIN, LOW);
    digitalWrite(RELAY_LAMP, HIGH);

    rfidServo.attach(RFID_SERVO_PIN);
    rfidServo.write(0);

    SPI.begin();
    mfrc522.PCD_Init();

    loadConfig();
    connectWiFi();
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

        checkPowerButton();
        checkFilDetection();
        checkRFID();

    delay(50);
}
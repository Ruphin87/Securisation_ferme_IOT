#include <WiFi.h>
#include <WebSocketsClient.h> // Assurez-vous d'utiliser une version compatible WSS (e.g. library 'WebSockets' par Markus Sattler)
#include "esp_camera.h"
#include <Preferences.h>
#include <ArduinoJson.h>
#include <SD_MMC.h>
// #include <WiFiClientSecure.h> // Inclus par la librairie WebSockets pour SSL

// Modèle de carte
#define CAMERA_MODEL_AI_THINKER

// Broches de la caméra (AI-THINKER)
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

// Broches périphériques
#define FLASH_LED_PIN       4       
#define PIR_SENSOR_PIN      13      

// Configuration par défaut
const char* DEFAULT_SSID = "i98";
const char* DEFAULT_PASS = "12345678";

// --- Configuration du Serveur WebSocket (WSS) ---
// Utilisation du port standard 443 pour HTTPS/WSS
const char* WS_SERVER_HOST = "animaux-securiser.onrender.com"; // Nom d'hôte
const uint16_t WS_SERVER_PORT = 443;
const char* WS_PATH = "/";
// ------------------------------------------------

// Intervalles et délais
#define WIFI_CONNECT_TIMEOUT_MS 15000 // Augmenté pour plus de fiabilité
#define WIFI_RECONNECT_INTERVAL 30000
#define HEARTBEAT_INTERVAL      15000
#define PIR_COOLDOWN            10000
#define WS_RECONNECT_INTERVAL   15000
#define STARTUP_STABILIZATION   5000    // Délai stabilisation au démarrage
#define WS_STABILITY_CHECK      3000    // Temps de stabilité WS requis avant d'autoriser le PIR

// États du Flash/LED (HIGH = allumé, car LED sur la broche 4 est souvent active LOW)
// ATTENTION: La broche 4 (LED Flash) est souvent Active LOW. Nous utilisons ici HIGH/LOW par convention Arduino,
// mais il faudra peut-être inverser LED_FLASH_ON / LED_FLASH_OFF sur certaines cartes.
#define LED_FLASH_ON            HIGH    
#define LED_FLASH_OFF           LOW

// Instances et variables globales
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
bool camera_healthy = true;     // État santé caméra
bool sd_available = false;      // État carte SD
unsigned long last_ws_stable = 0;
unsigned long last_camera_check = 0;


/**
 * @brief Sauvegarde la configuration WiFi dans la mémoire non volatile.
 * @param ssid Le SSID du réseau.
 * @param password Le mot de passe du réseau.
 */
void saveNetworkConfig(const char* ssid, const char* password) {
    preferences.begin("config", false);
    preferences.putString("ssid", ssid);
    preferences.putString("pass", password);
    preferences.end();
    Serial.printf("Config réseau sauvegardée: SSID='%s'\n", ssid);
}

/**
 * @brief Sauvegarde l'état d'activation de la sécurité.
 * @param state État de la sécurité (true/false).
 */
void saveSecurityState(bool state) {
    preferences.begin("config", false);
    preferences.putBool("security", state);
    preferences.end();
    Serial.printf("Sécurité sauvegardée: %s\n", state ? "ACTIVÉE" : "DÉSACTIVÉE");
}

/**
 * @brief Charge les configurations depuis la mémoire non volatile.
 */
void loadConfig() {
    preferences.begin("config", true);
    // Charger l'état de la sécurité (par défaut, activée)
    security_active = preferences.getBool("security", true); 
    preferences.end();
    Serial.printf("Sécurité chargée: %s\n", security_active ? "ACTIVÉE" : "DÉSACTIVÉE");
}


/**
 * @brief Tente de se connecter au réseau WiFi spécifié.
 * @param ssid SSID du réseau.
 * @param password Mot de passe du réseau.
 * @param isDefault Indique si c'est la configuration par défaut.
 * @return true si connecté, false sinon.
 */
bool attemptWiFiConnect(const char* ssid, const char* password, bool isDefault) {
    WiFi.disconnect(true);
    delay(200);
    WiFi.setScanMethod(WIFI_FAST_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(ssid, password);

    Serial.printf("\nTentative WiFi (%s): %s...", isDefault ? "DEFAUT" : "SAUVÉ", ssid);

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < WIFI_CONNECT_TIMEOUT_MS) {
        delay(100);
        Serial.print(".");
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println(" CONNECTÉ !");
        Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
        WiFi.setAutoReconnect(true);
        wifi_retry_count = 0;
        return true;
    } else {
        Serial.printf(" ÉCHEC (status: %d)\n", WiFi.status());
        return false;
    }
}

/**
 * @brief Gère la connexion WiFi en priorisant la config sauvegardée.
 */
void connectWiFi() {
    if (wifi_retry_count >= 5) {
        Serial.println("Trop de tentatives WiFi. Pause 60s...");
        delay(60000);
        wifi_retry_count = 0;
    }

    preferences.begin("config", true);
    String saved_ssid = preferences.getString("ssid", "");
    String saved_pass = preferences.getString("pass", "");
    preferences.end();

    bool connected = false;

    // 1. Tente la connexion avec la configuration sauvegardée
    if (saved_ssid.length() > 0 && saved_ssid != DEFAULT_SSID) {
        connected = attemptWiFiConnect(saved_ssid.c_str(), saved_pass.c_str(), false);
    }

    // 2. Si échec ou pas de config sauvegardée, utilise la configuration par défaut
    if (!connected) {
        Serial.println("Retour au réseau par défaut...");
        connected = attemptWiFiConnect(DEFAULT_SSID, DEFAULT_PASS, true);
        // Si la connexion par défaut fonctionne, on la sauvegarde pour la prochaine fois
        if (connected) {
            saveNetworkConfig(DEFAULT_SSID, DEFAULT_PASS);
        }
    }

    if (!connected) {
        wifi_retry_count++;
        Serial.printf("ÉCHEC TOTAL WiFi (tentative %d/5)\n", wifi_retry_count);
    }
}

/**
 * @brief Vérifie l'état du WiFi et tente de se reconnecter si nécessaire.
 */
void checkAndReconnectWiFi() {
    if (WiFi.status() != WL_CONNECTED && (millis() - wifi_reconnect_attempt > WIFI_RECONNECT_INTERVAL)) {
        Serial.println("WiFi perdu. Reconnexion...");
        is_registered = false;
        ws_stable = false;
        connectWiFi();
        wifi_reconnect_attempt = millis();
    }
}


/**
 * @brief Initialise la caméra OV2640.
 * @return true si l'initialisation est réussie, false sinon.
 */
bool initCamera() {
    // Désactiver la caméra si déjà initialisée pour un redémarrage propre
    esp_camera_deinit();
    delay(100);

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
    config.xclk_freq_hz = 20000000;  // Fréquence XCLK
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size = FRAMESIZE_VGA;
    config.jpeg_quality = 25;        // Qualité JPEG (10-63, plus bas = meilleur)
    config.fb_count = 2;             // Double buffer pour stabilité
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;

    // Tentatives multiples d'initialisation
    esp_err_t err;
    for (int retry = 0; retry < 3; retry++) {
        err = esp_camera_init(&config);
        if (err == ESP_OK) {
            Serial.println("✓ Caméra initialisée");
            
            // Configuration du capteur pour meilleure stabilité (OV2640/OV7725)
            sensor_t * s = esp_camera_sensor_get();
            if (s) {
                // S'assurer que les paramètres sont cohérents avec le capteur
                s->set_brightness(s, 0);     // -2 à 2
                s->set_contrast(s, 0);       // -2 à 2
                s->set_saturation(s, 0);     // -2 à 2
                s->set_whitebal(s, 1);       // Balance des blancs auto
                s->set_awb_gain(s, 1);       // Auto White Balance gain
                s->set_wb_mode(s, 0);        // Mode balance blancs auto
                s->set_exposure_ctrl(s, 1);  // Auto exposure
                s->set_aec2(s, 0);           // AEC DSP
                s->set_ae_level(s, 0);       // -2 à 2
                s->set_aec_value(s, 300);    // 0 à 1200
                s->set_gain_ctrl(s, 1);      // Auto gain
                s->set_agc_gain(s, 0);       // 0 à 30
                s->set_gainceiling(s, (gainceiling_t)0);
                s->set_bpc(s, 0);            // Black pixel correction
                s->set_wpc(s, 1);            // White pixel correction
                s->set_raw_gma(s, 1);        // Gamma correction
                s->set_lenc(s, 1);           // Lens correction
                s->set_hmirror(s, 0);        // Horizontal mirror
                s->set_vflip(s, 0);          // Vertical flip
                s->set_dcw(s, 1);            // DCW (scaling)
                s->set_colorbar(s, 0);       // Pas de barre de couleur test
            }
            
            // Première capture de test pour stabiliser
            camera_fb_t * test_fb = esp_camera_fb_get();
            if (test_fb) {
                esp_camera_fb_return(test_fb);
                delay(100);
                Serial.println("✓ Test capture OK");
            }
            
            return true;
        }
        
        Serial.printf("Tentative %d/3 caméra échouée: 0x%x\n", retry + 1, err);
        delay(500);
    }
    
    Serial.printf("✗ ÉCHEC init caméra après 3 tentatives: 0x%x\n", err);
    return false;
}


/**
 * @brief Initialise la carte SD (via SD_MMC).
 * @return true si l'initialisation est réussie, false sinon.
 */
bool initSD() {
    // Démonter la carte si déjà montée
    SD_MMC.end();
    delay(200);
    
    // Tentatives multiples de montage
    for (int retry = 0; retry < 3; retry++) {
        // SD_MMC.begin utilise les broches par défaut de l'ESP32-CAM (GPIO 14, 15, 2, 4, 12, 13)
        // Le mode 1-bit est généralement plus stable sur l'ESP32-CAM.
        if (SD_MMC.begin("/sdcard", false, true)) {  
            uint8_t cardType = SD_MMC.cardType();
            
            if (cardType == CARD_NONE) {
                Serial.println("✗ Aucune carte SD détectée");
                delay(500);
                continue;
            }
            
            uint64_t cardSize = SD_MMC.cardSize() / (1024 * 1024);
            uint64_t totalBytes = SD_MMC.totalBytes() / (1024 * 1024);
            uint64_t usedBytes = SD_MMC.usedBytes() / (1024 * 1024);
            
            Serial.printf("✓ SD OK: %s, %llu Mo (utilisé: %llu Mo / %llu Mo)\n",
                          cardType == CARD_SDHC ? "SDHC" : (cardType == CARD_SD ? "SDSC" : "MMC"),
                          cardSize, usedBytes, totalBytes);
            
            // Test d'écriture
            File testFile = SD_MMC.open("/test.txt", FILE_WRITE);
            if (testFile) {
                testFile.println("ESP32-CAM Test");
                testFile.close();
                SD_MMC.remove("/test.txt");
                Serial.println("✓ Test écriture SD OK");
                sd_available = true; // Met à jour l'état global
                return true;
            } else {
                Serial.println("✗ Échec test écriture SD (Vérifiez les permissions)");
            }
        }
        
        Serial.printf("Tentative %d/3 montage SD échouée\n", retry + 1);
        delay(500);
    }
    
    Serial.println("✗ ÉCHEC montage SD après 3 tentatives");
    sd_available = false; // Met à jour l'état global
    return false;
}

/**
 * @brief Envoie un document JSON via WebSocket.
 * @param doc Document JsonDocument à sérialiser et envoyer.
 */
void sendJson(const JsonDocument& doc) {
    if (webSocket.isConnected() && is_registered) {
        String output;
        serializeJson(doc, output);
        webSocket.sendTXT(output);
        Serial.printf("[WS] → %s\n", output.c_str());
    }
}

/**
 * @brief Enregistre le client auprès du serveur WebSocket.
 */
void registerClient() {
    StaticJsonDocument<100> doc;
    doc["type"] = "register";
    doc["device"] = "esp32-cam";
    
    if (webSocket.isConnected()) {
        String output;
        serializeJson(doc, output);
        webSocket.sendTXT(output);
        Serial.printf("[WS] → %s\n", output.c_str());
    }
}

/**
 * @brief Envoie une alerte de mouvement.
 * @param message Message d'alerte.
 */
void sendAlert(const char* message) {
    StaticJsonDocument<200> doc;
    doc["type"] = "alert";
    doc["device"] = "esp32-cam";
    doc["message"] = message;
    sendJson(doc);
}

/**
 * @brief Envoie une réponse de commande au serveur.
 * @param success Statut de la commande.
 * @param message Message de réponse.
 */
void sendCommandResponse(bool success, const char* message) {
    StaticJsonDocument<200> doc;
    doc["type"] = "command_response";
    doc["success"] = success;
    doc["message"] = message;
    sendJson(doc);
}


/**
 * @brief Capture une image et l'envoie via WebSocket ou la sauvegarde sur SD.
 */
void captureAndSendImage() {
    static unsigned long last_capture = 0;
    
    // Éviter captures trop rapprochées
    if (millis() - last_capture < 2000) {
        Serial.println("⚠ Capture trop rapide, ignorée");
        return;
    }

    // Flash temporaire (éclairage pour la capture)
    digitalWrite(FLASH_LED_PIN, LED_FLASH_ON);  
    delay(100); // Temps pour que le flash éclaire

    // Capture avec retry
    camera_fb_t * fb = NULL;
    int capture_retry = 0;
    
    while (capture_retry < 3 && fb == NULL) {
        fb = esp_camera_fb_get();
        
        if (!fb) {
            Serial.printf("✗ Échec capture (tentative %d/3)\n", capture_retry + 1);
            capture_retry++;
            delay(100);
        }
    }
    
    digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);

    if (!fb) {
        Serial.println("✗ ÉCHEC TOTAL capture image");
        sendCommandResponse(false, "Erreur capture après 3 tentatives");
        return;
    }

    // Vérifier la validité de l'image
    if (fb->len < 100) {
        Serial.printf("✗ Image corrompue (taille: %u bytes)\n", fb->len);
        esp_camera_fb_return(fb);
        sendCommandResponse(false, "Image corrompue");
        return;
    }

    Serial.printf("✓ Capture OK: %u bytes\n", fb->len);
    last_capture = millis();

    bool sent = false;

    // Envoi WebSocket
    if (webSocket.isConnected() && is_registered && ws_stable) {
        Serial.println("→ Envoi via WebSocket...");
        
        // Découper en chunks si trop gros (>60KB)
      /* if (fb->len > 60000) {
            const size_t chunkSize = 50000;
            size_t offset = 0;
            
            // Envoyer un message JSON pour signaler le début de l'envoi d'image
            StaticJsonDocument<100> startDoc;
            startDoc["type"] = "image_start";
            startDoc["length"] = fb->len;
            sendJson(startDoc);
            
            while (offset < fb->len) {
                size_t remaining = fb->len - offset;
                size_t toSend = (remaining > chunkSize) ? chunkSize : remaining;
                
                // Le dernier chunk est envoyé avec 'sendBIN' standard
                // La librairie WebSocketsClient gère le fait que les BINs
                // sont fragmentés par défaut si l'image est trop grosse.
                bool chunk_sent = webSocket.sendBIN(fb->buf + offset, toSend);
                
                if (!chunk_sent) {
                    Serial.printf("✗ Échec envoi chunk à offset %u\n", offset);
                    break;
                }
                
                offset += toSend;
                // delay(50); // Mettre une pause peut entraîner des timeouts, à tester
            }
            
            if (offset >= fb->len) {
                sent = true;
                Serial.println("✓ Image envoyée (mode chunks)");
            }
        } else {*/
            // Envoi direct (pour les petites images)
            sent = webSocket.sendBIN(fb->buf, fb->len);
            if (sent) {
                Serial.println("✓ Image envoyée (direct)");
            }
       // }
        
       // if (sent) {
       //     sendAlert("Mouvement détecté !");
       // }
    }

    // Sauvegarde SD si échec WebSocket ou mode dégradé (sans WS/stable)
    if (!sent && sd_available) { // Vérifie explicitement si la SD est disponible
        Serial.println("→ Sauvegarde SD...");
        
        String filename = "/CAP_" + String(millis()) + ".jpg";
        File file = SD_MMC.open(filename, FILE_WRITE);
        
        if (file) {
            size_t written = file.write(fb->buf, fb->len);
            file.close();
            
            if (written == fb->len) {
                Serial.printf("✓ Sauvegardé: %s (%u bytes)\n", filename.c_str(), written);
            } else {
                Serial.printf("✗ Écriture partielle: %u/%u bytes\n", written, fb->len);
            }
        } else {
            Serial.println("✗ Échec ouverture fichier SD");
        }
    }

    esp_camera_fb_return(fb);
}


/**
 * @brief Gère les événements WebSocket (connexion, déconnexion, messages texte).
 * @param type Type d'événement.
 * @param payload Données reçues.
 * @param length Longueur des données.
 */
void handleWebSocketEvent(WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            Serial.println("\n[WS] ✗ Déconnecté du serveur");
            is_registered = false;
            ws_stable = false;
            break;

        case WStype_CONNECTED:
            Serial.printf("\n[WS] ✓ Connecté à wss://%s:%d%s\n", WS_SERVER_HOST, WS_SERVER_PORT, WS_PATH);
            delay(500); // Stabilisation
            registerClient();
            digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);
            lastHeartbeat = millis();
            break;

        case WStype_TEXT:
            {
                String text = (char*)payload;
                Serial.printf("[WS] ← %s\n", text.c_str());

                StaticJsonDocument<1024> doc;
                DeserializationError error = deserializeJson(doc, payload);
                if (error) {
                    Serial.printf("✗ Erreur JSON: %s\n", error.c_str());
                    sendCommandResponse(false, "JSON invalide");
                    return;
                }

                const char* msgType = doc["type"] | "";

                
                if (strcmp(msgType, "security_config") == 0) {
                    Serial.println("CONFIGURATION SÉCURITÉ REÇUE");

                    JsonObject params = doc["params"];
                    if (!params) {
                        sendCommandResponse(false, "params manquant");
                        return;
                    }

                    // Logique pour déterminer l'état de l'alarme à partir de différents champs
                    bool alarmEnabled = params["alarmEnabled"] | false;
                    if (params.containsKey("enabled")) alarmEnabled = params["enabled"];
                    if (params.containsKey("security")) alarmEnabled = params["security"];

                    Serial.printf("Alarme: %s\n", alarmEnabled ? "✓ ACTIVÉE" : "✗ DÉSACTIVÉE");

                    security_active = alarmEnabled;
                    saveSecurityState(security_active);
                    
                    // Reset PIR cooldown pour éviter trigger immédiat à l'activation
                    if (security_active) {
                        pir_delay = millis() + PIR_COOLDOWN;
                        Serial.printf("Cooldown PIR: 10 secondes\n\n");
                    } else {
                        Serial.println();
                    }
                    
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
                    ws_stable = true;
                    last_ws_stable = millis();
                    Serial.println(" ENREGISTRÉ - SYSTÈME ACTIF ");
                    unsigned long remaining_cooldown = (pir_delay > millis()) ? (pir_delay - millis()) / 1000 : 0;
                    Serial.printf("Le PIR va s'activer dans %lu secondes...\n\n", remaining_cooldown);
                }
                else if (strcmp(msgType, "pong") == 0) {
                    lastHeartbeat = millis();
                    Serial.println("[WS] ← pong");
                }
                else if (strcmp(msgType, "capture_request") == 0) {
                    Serial.println("\n[CAPTURE MANUELLE DEMANDÉE]");
                    captureAndSendImage();
                    sendCommandResponse(true, "Capture effectuée");
                }
            }
            break;

        case WStype_ERROR:
             {
                uint8_t * text = (uint8_t *)""; // L'API ne donne pas toujours les détails de l'erreur dans payload
                // Si la librairie fournit un message d'erreur, l'utiliser ici:
                // String errorMsg = (char*)payload; 
                Serial.printf("\n[WS] ✗ Erreur WebSocket\n");
                is_registered = false;
                ws_stable = false;
             }
            break;
        case WStype_BIN:
            // Ne rien faire pour les messages binaires entrants (non attendus dans ce cas)
            Serial.printf("[WS] ← Données binaires reçues (%zu bytes)\n", length);
            break;

        default:
            break;
    }
}


/**
 * @brief Tente de connecter le WebSocket si déconnecté.
 */
void connectWebSocket() {
    if (WiFi.status() != WL_CONNECTED) return;

    if (!webSocket.isConnected() && (millis() - reconnect_attempt > WS_RECONNECT_INTERVAL)) {
        Serial.println("\n[WS] Tentative de connexion...");
        webSocket.disconnect();
        delay(500);
        
        // Connexion sécurisée (WSS) sur le port 443
        // La librairie WebSocketsClient doit supporter SSL/TLS pour fonctionner avec le port 443.
        Serial.printf("[WS] Connexion à wss://%s:%d%s\n", WS_SERVER_HOST, WS_SERVER_PORT, WS_PATH);
        webSocket.beginSSL(WS_SERVER_HOST, WS_SERVER_PORT, WS_PATH, "", "");
        webSocket.onEvent(handleWebSocketEvent);
        
        // Déjà appelé dans setup, mais on le remet pour s'assurer
        webSocket.enableHeartbeat(HEARTBEAT_INTERVAL, 5000, 2); 
        
        reconnect_attempt = millis();
    }
}


/**
 * @brief Vérifie l'état du capteur PIR et déclenche la capture si nécessaire.
 */
void checkPIR() {
    // Attendre stabilisation système au démarrage
    if (millis() - startup_time < STARTUP_STABILIZATION) {
        return;
    }

    // Vérifier que la caméra fonctionne
    if (!camera_healthy) {
        static unsigned long lastWarning = 0;
        if (millis() - lastWarning > 30000) {
            Serial.println("⚠ PIR désactivé - Caméra HS");
            lastWarning = millis();
        }
        return;
    }

    // Vérifier que la connexion WS est stable et enregistrée
    // Si la WS n'est pas stable, on ne prend pas de capture pour éviter de surcharger
    if (!ws_stable || !webSocket.isConnected() || !is_registered) {
        return;
    }

    // Vérifier que la connexion WS est stable depuis au moins WS_STABILITY_CHECK
    if (millis() - last_ws_stable < WS_STABILITY_CHECK) {
        return;
    }

    // Affichage de l'état du système (pour debug)
    static unsigned long lastDebug = 0;
    if (millis() - lastDebug > 30000) {
        Serial.println("\n--- État Système ---");
        Serial.printf("PIR Sécurité: %s\n", security_active ? "✓ ACTIVÉE" : "✗ DÉSACTIVÉE");
        Serial.printf("Cooldown: %s\n", (millis() < pir_delay) ? String((pir_delay - millis()) / 1000) + "s" : "0s (prêt)");
        Serial.printf("WebSocket: %s\n", webSocket.isConnected() && ws_stable ? "✓ Stable" : "✗ Instable");
        Serial.printf("Caméra: %s\n", camera_healthy ? "✓ OK" : "✗ HS");
        Serial.printf("SD: %s\n", sd_available ? "✓ OK" : "✗ HS");
        Serial.println("-------------------\n");
        lastDebug = millis();
    }

    // Si sécurité inactive ou en cooldown, on sort
    if (!security_active || (millis() < pir_delay)) return;

    // Détection de mouvement
    if (digitalRead(PIR_SENSOR_PIN) == HIGH) {
        Serial.println("MOUVEMENT DÉTECTÉ ! ");
        captureAndSendImage();
        pir_delay = millis() + PIR_COOLDOWN;
        Serial.printf("Prochain trigger PIR possible dans %lu secondes\n\n", PIR_COOLDOWN / 1000);
    }
}


/**
 * @brief Fonction de vérification périodique de la santé de la caméra.
 */
void checkCameraHealth() {
    if (millis() - last_camera_check < 60000) return; // Vérif toutes les 60s
    
    last_camera_check = millis();
    
    camera_fb_t * fb = esp_camera_fb_get();
    if (fb) {
        if (fb->len > 100) {
            camera_healthy = true;
            Serial.println("✓ Caméra OK (Check Health)");
        } else {
            camera_healthy = false;
            Serial.println("✗ Caméra renvoie image corrompue (Check Health)");
        }
        esp_camera_fb_return(fb);
    } else {
        camera_healthy = false;
        Serial.println("✗ Caméra ne répond pas (Check Health)");
        
        // Tentative de réinitialisation si échec
        Serial.println("→ Tentative réinitialisation caméra...");
        if (initCamera()) {
            camera_healthy = true;
            Serial.println("✓ Caméra réinitialisée (Check Health)");
        }
    }
}


/**
 * @brief Configuration initiale.
 */
void setup() {
    Serial.begin(115200);
    delay(1000);
    Serial.println("\n=== ESP32-CAM SÉCURITÉ V3 (CORRIGÉ) ===");

    startup_time = millis();
    
    // Initialisation des broches
    pinMode(FLASH_LED_PIN, OUTPUT);
    digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);
    pinMode(PIR_SENSOR_PIN, INPUT_PULLDOWN);

    // Initialisation des états globaux
    pir_delay = millis() + (PIR_COOLDOWN * 2); // 20s cooldown au démarrage
    lastHeartbeat = 0;
    reconnect_attempt = 0;
    wifi_reconnect_attempt = 0;
    wifi_retry_count = 0;
    ws_stable = false;
    camera_healthy = true;
    sd_available = false;
    last_camera_check = 0;

    // 1. Charger la configuration PIR
    loadConfig();
    
    // 2. Initialiser la caméra (critique)
    if (!initCamera()) {
        Serial.println("✗ CAMÉRA HS → CLIGNOTEMENT FLASH FATAL");
        camera_healthy = false;
        // Boucle infinie si la caméra ne peut pas s'initialiser
        while(1) {
            digitalWrite(FLASH_LED_PIN, LED_FLASH_ON);
            delay(200);
            digitalWrite(FLASH_LED_PIN, LED_FLASH_OFF);
            delay(200);
        }
    }
    camera_healthy = true; // Si on arrive ici, la caméra est OK

    // 3. Initialiser la SD (optionnel)
    delay(500); // Pause importante entre caméra et SD
    sd_available = initSD();
    if (!sd_available) {
        Serial.println("⚠ Mode sans SD (Images uniquement via WebSocket)");
    }
    
    // 4. Initialiser le WiFi
    WiFi.mode(WIFI_STA);
    WiFi.persistent(false); // Évite de polluer la mémoire NVS de la librairie WiFi
    delay(200);
    connectWiFi();
    
    // 5. Initialisation WebSocket
    webSocket.onEvent(handleWebSocketEvent);
    webSocket.enableHeartbeat(HEARTBEAT_INTERVAL, 5000, 2); // Activer Heartbeat

    // 6. Délai de stabilisation final
    Serial.println("Stabilisation 5s...");
    delay(STARTUP_STABILIZATION);
    Serial.println("✓ Système prêt");
}


/**
 * @brief Boucle principale.
 */
void loop() {
    // Gestion WiFi
    checkAndReconnectWiFi();

    if (WiFi.status() == WL_CONNECTED) {
        // Gestion WebSocket
        webSocket.loop();
        connectWebSocket();

        // Ré-enregistrement si connecté mais pas enregistré
        if (webSocket.isConnected() && !is_registered && (millis() - reconnect_attempt > 5000)) {
            registerClient();
            reconnect_attempt = millis(); // Utiliser reconnect_attempt pour l'intervalle de ré-enregistrement
        }

        // Heartbeat (déjà géré par webSocket.loop() si enableHeartbeat est activé)
        // La librairie se charge d'envoyer le PING/PONG. Nous gardons lastHeartbeat pour la logique custom si besoin.
        if (webSocket.isConnected() && (millis() - lastHeartbeat > HEARTBEAT_INTERVAL * 2)) {
             Serial.println("⚠ Heartbeat perdu. Déconnexion forcée pour reconnexion.");
             webSocket.disconnect();
             ws_stable = false;
             is_registered = false;
        }

        // Vérification PIR seulement si tout est stable
        if (security_active) {
            checkPIR();
        }
    }

    // Vérification périodique santé caméra
    checkCameraHealth();

    delay(10); // Délai réduit pour meilleure réactivité
}
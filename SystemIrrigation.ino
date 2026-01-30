#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include "time.h" 

// ==========================================
// 1. CREDENTIALS CONFIGURATION
// ==========================================
const char* WIFI_SSID = "UCB-IoT";       // WIFI SSID HERE
const char* WIFI_PASS = "password";      // YOUR PASSWORD HERE

const char* MQTT_BROKER = "a250fg572lqga2-ats.iot.us-east-1.amazonaws.com"; 
const char* CLIENT_ID = "IrrigationPumpSystem_ESP32"; 

// --- CERTIFICATES (Kept in plain text) ---
const char AMAZON_ROOT_CA1[] PROGMEM = R"EOF(
-----BEGIN CERTIFICATE-----
-----END CERTIFICATE-----
)EOF";

const char CERTIFICATE[] PROGMEM = R"KEY(
-----BEGIN CERTIFICATE-----
-----END CERTIFICATE-----
)KEY";

const char PRIVATE_KEY[] PROGMEM = R"KEY(
-----BEGIN RSA PRIVATE KEY-----
-----END RSA PRIVATE KEY-----
)KEY";

// Shadow Topics
const char* UPDATE_TOPIC = "$aws/things/SistemaBombaRiego_ESP32/shadow/update";       
const char* UPDATE_DELTA_TOPIC = "$aws/things/SistemaBombaRiego_ESP32/shadow/update/delta"; 

// ==========================================
// 2. HARDWARE AND TIMING
// ==========================================
#define SOIL_MOISTURE_PIN 32
#define PUMP_RELAY_PIN    33

const long SENSOR_READ_INTERVAL_MS = 15000; // Read every 15s
const long FAILSAFE_TIMEOUT_MS = 60000;     // 60s without network -> AUTO mode
const int SENSOR_DRY_VALUE = 4095;
const int SENSOR_WET_VALUE = 1700;

// ==========================================
// 3. CLASSES (OOP)
// ==========================================

// --- Actuator: Pump ---
class WaterPump {
private:
    int pin;
    String state;
public:
    WaterPump(int p) : pin(p), state("OFF") {}
    void begin() { pinMode(pin, OUTPUT); off(); }
    void on() { digitalWrite(pin, HIGH); state = "ON"; }
    void off() { digitalWrite(pin, LOW); state = "OFF"; }
    String getState() { return state; }
};

// --- Sensor: Soil Moisture ---
class SoilSensor {
private:
    int pin;
    float currentHumidity;
public:
    SoilSensor(int p) : pin(p), currentHumidity(0.0) {}
    
    float read() {
        long raw = analogRead(pin);
        // Map raw values to percentage (0-100)
        long mapped = map(raw, SENSOR_DRY_VALUE, SENSOR_WET_VALUE, 0, 100);
        currentHumidity = constrain(mapped, 0, 100);
        return currentHumidity;
    }
    
    // 0=Very Dry, 1=Dry, 2=Wet, 3=Saturated
    int getRange() {
        if (currentHumidity <= 25) return 0;
        if (currentHumidity <= 50) return 1;
        if (currentHumidity <= 75) return 2;
        return 3;
    }
    
    float getValue() { return currentHumidity; }
};

// --- Controller: Business Logic ---
class IrrigationController {
public:
    String mode = "AUTO";
    String pumpState = "OFF";
    int humidityThreshold = 20;
    
private:
    WaterPump& pump;
    SoilSensor& sensor;
    unsigned long lastConnectionTime = 0;
    int lastReportedRange = -1;

public:
    IrrigationController(WaterPump& p, SoilSensor& s) : pump(p), sensor(s) {
        lastConnectionTime = millis();
    }

    void updateLogic(bool isConnected) {
        float humidity = sensor.read();

        // FAILSAFE: If network exists, reset counter. If not, count time.
        if (isConnected) {
            lastConnectionTime = millis();
        } else {
            if (millis() - lastConnectionTime > FAILSAFE_TIMEOUT_MS) {
                if (mode != "AUTO") {
                    Serial.println("![FAILSAFE] No network for 1 min. Forcing AUTO mode.");
                    mode = "AUTO";
                }
            }
        }

        // IRRIGATION LOGIC
        if (mode == "MANUAL") {
            if (pumpState == "ON") pump.on(); 
            else pump.off();
        } 
        else if (mode == "AUTO") {
            if (humidity < humidityThreshold) {
                pump.on();
                pumpState = "ON";
            } else {
                pump.off();
                pumpState = "OFF";
            }
        }
    }

    bool hasRangeChanged() {
        int currentRange = sensor.getRange();
        if (currentRange != lastReportedRange) {
            lastReportedRange = currentRange;
            return true;
        }
        return false;
    }
    
    void syncRange() { lastReportedRange = sensor.getRange(); }
};

// ==========================================
// 4. GLOBAL OBJECTS
// ==========================================
WaterPump pump(PUMP_RELAY_PIN);
SoilSensor sensor(SOIL_MOISTURE_PIN);
IrrigationController controller(pump, sensor);

WiFiClientSecure wiFiClient;
PubSubClient client(wiFiClient);
StaticJsonDocument<512> doc;
char outputBuffer[512];

// ==========================================
// 5. AWS & NETWORK FUNCTIONS
// ==========================================

void publishShadowState() {
    doc.clear();
    JsonObject state = doc.createNestedObject("state");
    JsonObject reported = state.createNestedObject("reported");
    
    reported["pumpState"] = pump.getState();
    reported["mode"] = controller.mode;
    reported["humidityThreshold"] = controller.humidityThreshold;
    reported["humidity"] = sensor.getValue();

    serializeJson(doc, outputBuffer);
    if(client.connected()) {
        client.publish(UPDATE_TOPIC, outputBuffer);
        Serial.println("[AWS] Shadow Reported.");
    }
}

void callback(char* topic, byte* payload, unsigned int length) {
    Serial.println("\n--- AWS Delta Received ---");
    doc.clear();
    deserializeJson(doc, payload, length);
    JsonObject state = doc["state"];
    
    if (state.containsKey("mode")) controller.mode = state["mode"].as<String>();
    if (state.containsKey("humidityThreshold")) controller.humidityThreshold = state["humidityThreshold"];

    // Only accept pump change if we are in MANUAL mode
    if (state.containsKey("pumpState")) {
        if (controller.mode == "MANUAL") {
            controller.pumpState = state["pumpState"].as<String>();
        } else {
            Serial.println("[WARN] Pump command ignored (Mode is AUTO)");
        }
    }

    Serial.println("State updated. Applying logic...");
    controller.updateLogic(true); 
    controller.syncRange(); 
    publishShadowState();
    Serial.println("--------------------------");
}

void setupWiFi() {
    delay(10);
    Serial.print("\nConnecting to WiFi: ");
    Serial.println(WIFI_SSID);

    WiFi.begin(WIFI_SSID, WIFI_PASS);
    
    // Connection attempt with limit (not infinite blocking)
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
        delay(500); Serial.print(".");
        attempts++;
    }
    
    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("\nWiFi Connected!");
        Serial.print("Synchronizing time...");
        configTime(0, 0, "pool.ntp.org");
        time_t now = time(nullptr);
        int retries = 0;
        // Wait max 5 seconds for time
        while (now < 8 * 3600 * 2 && retries < 10) { 
            delay(500); Serial.print(".");
            now = time(nullptr);
            retries++;
        }
        Serial.println(now < 8 * 3600 * 2 ? "\n[WARN] NTP Failed" : "\nTime OK.");
    } else {
        Serial.println("\n[ERROR] WiFi Failed.");
    }
}

void setupAWS() {
    wiFiClient.setCACert(AMAZON_ROOT_CA1);
    wiFiClient.setCertificate(CERTIFICATE);
    wiFiClient.setPrivateKey(PRIVATE_KEY);
    client.setServer(MQTT_BROKER, 8883);
    client.setCallback(callback);
}

void attemptReconnectAWS() {
    Serial.print("[AWS] Connecting MQTT...");
    if (client.connect(CLIENT_ID)) {
        Serial.println(" OK!");
        client.subscribe(UPDATE_DELTA_TOPIC);
        
        controller.updateLogic(true);
        controller.syncRange();
        publishShadowState();
    } else {
        Serial.print(" Failed, rc=");
        Serial.println(client.state());
    }
}

// ==========================================
// 6. MAIN ARDUINO
// ==========================================

void setup() {
    Serial.begin(115200);
    pump.begin();
    setupWiFi();
    setupAWS();
}

void loop() {
    // A. CONNECTION VERIFICATION
    bool wifiReady = (WiFi.status() == WL_CONNECTED);
    bool awsReady = client.connected();
    bool systemOnline = wifiReady && awsReady;

    static unsigned long lastConnectAttempt = 0;
    
    // NON-BLOCKING reconnection management
    if (!systemOnline) {
        if (millis() - lastConnectAttempt > 10000) { // Retry every 10s
            lastConnectAttempt = millis();
            
            if (!wifiReady) {
                Serial.println("[NET] WiFi lost. Retrying...");
                WiFi.disconnect();
                WiFi.begin(WIFI_SSID, WIFI_PASS); 
            } else if (!awsReady) {
                Serial.println("[NET] WiFi OK. Reconnecting AWS...");
                attemptReconnectAWS();
            }
        }
    } else {
        client.loop(); 
    }

    // B. SYSTEM LOGIC (Always active)
    static unsigned long lastLogicUpdate = 0;
    if (millis() - lastLogicUpdate > SENSOR_READ_INTERVAL_MS) {
        lastLogicUpdate = millis();
        
        controller.updateLogic(systemOnline);
        
        Serial.printf("[SYSTEM] Mode: %s | Pump: %s | Hum: %.1f%% | Threshold: %d\n", 
                      controller.mode.c_str(), pump.getState().c_str(), sensor.getValue(), controller.humidityThreshold);

        if (controller.hasRangeChanged() && systemOnline) {
            Serial.println("Range changed. Reporting...");
            publishShadowState();
        }
    }
}
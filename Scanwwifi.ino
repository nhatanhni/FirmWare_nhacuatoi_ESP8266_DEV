#include <ESP8266WiFi.h>
#include <PubSubClient.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <ArduinoJson.h>
#include <TimeLib.h>

// ========== CẤU HÌNH THIẾT BỊ ==========
// QUAN TRỌNG: Thay đổi serial này cho mỗi thiết bị khác nhau
const char* DEVICE_SERIAL = "NhaCuaToi_2827388041";

// Cấu hình MQTT Server
const char* brokerAddress = "nhacuatoi.com.vn";
const int brokerPort = 8004;
const char* username = "adminMq";
const char* passwordMQTT = "Admin@!@#123";

// Cấu hình HotSpot
const char* hotspotSSID = "NhaCuaToi_Setup";
const char* hotspotPassword = "nhacuatoi";

// Cấu hình thời gian
const char* ntpServer = "pool.ntp.org";

// ========== ĐỊNH NGHĨA CHÂN KẾT NỐI ==========
const int PIN_RELAY = 0;              // GPIO 0 - Chân điều khiển relay (LƯU Ý: GPIO 0 phải HIGH khi boot!)

// ========== KHOẢNG THỜI GIAN KIỂM TRA (Tối ưu cho ESP8266) ==========
const unsigned long INTERVAL_WIFI_CHECK = 20000;       // Kiểm tra WiFi mỗi 20 giây
const unsigned long INTERVAL_STATUS_SEND = 90000;      // Gửi status mỗi 90 giây
const unsigned long INTERVAL_MQTT_CHECK = 30000;       // Kiểm tra MQTT mỗi 30 giây

// ========== BIẾN TOÀN CỤC ==========
WiFiClient espClient;
PubSubClient client(espClient);
ESP8266WebServer server(80);

// Biến quản lý WiFi
String storedSSID = "";
String storedPassword = "";
bool wifiConnected = false;
bool hotspotMode = false;
unsigned long lastWiFiCheck = 0;
int wifiReconnectAttempt = 0;
const int MAX_WIFI_RECONNECT = 3;

// ========== QUẢN LÝ NHIỀU WIFI ==========
const int MAX_WIFI_NETWORKS = 5;  // LƯU TỐI ĐA 5 WIFI

struct WiFiCredential {
    String ssid;
    String password;
};

WiFiCredential savedNetworks[MAX_WIFI_NETWORKS];
int savedNetworkCount = 0;
int currentNetworkIndex = -1;

// Biến quản lý thời gian
unsigned long currentMillis = 0;
unsigned long lastStatusSend = 0;
unsigned long lastMQTTCheck = 0;

// Biến quản lý lỗi
int consecutiveFailures = 0;
const int MAX_CONSECUTIVE_FAILURES = 3;

String st;
String content;
int statusCode;

// ========== HÀM SETUP ==========
void setup() {
    Serial.begin(115200);
    delay(100);
    
    // Khởi tạo chân GPIO
    pinMode(PIN_RELAY, OUTPUT);
    digitalWrite(PIN_RELAY, HIGH);  // Tắt relay ban đầu (LOW = ON, HIGH = OFF)
    
    // Khởi tạo EEPROM - COPY TỪ CODE CŨ
    EEPROM.begin(512);
    delay(10);
    
    Serial.println("\n=== KHOI DONG THIET BI ESP8266 ===");
    Serial.println("Reset reason: " + ESP.getResetReason());
    
    // Đọc tất cả WiFi đã lưu từ EEPROM
    loadSavedNetworks();
    
    Serial.println("Serial: " + String(DEVICE_SERIAL));
    Serial.println("Saved WiFi networks: " + String(savedNetworkCount));
    for (int i = 0; i < savedNetworkCount; i++) {
        Serial.println("  [" + String(i) + "] " + savedNetworks[i].ssid);
    }
    
    // Lấy WiFi đầu tiên làm mặc định
    if (savedNetworkCount > 0) {
        storedSSID = savedNetworks[0].ssid;
        storedPassword = savedNetworks[0].password;
    }
    
    // Cấu hình WiFi tối ưu cho ESP8266
    configureWiFiForStability();
    
    // Thử kết nối lần lượt các WiFi đã lưu
    if (savedNetworkCount > 0) {
        bool connected = connectToSavedNetworks();
        if (connected) {
            wifiConnected = true;
            setupMQTT();
            configTime(0, 0, ntpServer);
            Serial.println("Ket noi WiFi thanh cong!");
            Serial.println("Network: " + savedNetworks[currentNetworkIndex].ssid);
            Serial.println("IP: " + WiFi.localIP().toString());
            Serial.println("RSSI: " + String(WiFi.RSSI()) + " dBm");
        } else {
            Serial.println("Khong ket noi duoc WiFi nao, khoi dong HotSpot...");
            startHotSpot();
        }
    } else {
        Serial.println("Chua co thong tin WiFi, khoi dong HotSpot...");
        startHotSpot();
    }
    
    // Đợi kết nối ổn định
    unsigned long waitStart = millis();
    while (WiFi.status() != WL_CONNECTED && !hotspotMode && (millis() - waitStart < 20000)) {
        delay(100);
        server.handleClient();
        yield();
    }
    
    // Khởi tạo lastWiFiCheck để bắt đầu kiểm tra ngay
    if (hotspotMode) {
        lastWiFiCheck = millis() - INTERVAL_WIFI_CHECK;
        Serial.println("\n[INFO] HotSpot mode: Will auto-check WiFi every " + String(INTERVAL_WIFI_CHECK/1000) + " seconds");
    }
    
    // Gửi status đầu tiên sau khi kết nối
    if (wifiConnected) {
        delay(3000);
        sendDeviceStatus();
    }
    
    Serial.println("=== KHOI DONG HOAN TAT ===\n");
}

// ========== VÒNG LẶP CHÍNH ==========
void loop() {
    currentMillis = millis();
    
    // ========== LUỒNG 1: CHẾ ĐỘ HOTSPOT ==========
    if (hotspotMode) {
        // Kiểm tra WiFi định kỳ để tự động kết nối lại
        if (currentMillis - lastWiFiCheck >= INTERVAL_WIFI_CHECK) {
            lastWiFiCheck = currentMillis;
            tryAutoReconnectFromHotspot();
        }
        
        // Xử lý web server
        server.handleClient();
        yield();
        delay(10);
        return;
    }
    
    // ========== LUỒNG 2: CHẾ ĐỘ BÌNH THƯỜNG (CÓ WIFI) ==========
    
    // Kiểm tra và duy trì kết nối
    checkWiFiConnection();
    checkMQTTConnection();
    
    // Xử lý MQTT nếu đã kết nối
    if (wifiConnected && client.connected()) {
        client.loop();
    }
    
    // Gửi status định kỳ
    if (currentMillis - lastStatusSend >= INTERVAL_STATUS_SEND) {
        lastStatusSend = currentMillis;
        if (wifiConnected && client.connected()) {
            sendDeviceStatus();
        }
    }
    
    // Xử lý web server
    server.handleClient();
    
    yield();
    delay(10);
}

// ========== GỬI DỮ LIỆU QUA MQTT ==========
void sendDeviceStatus() {
    if (!client.connected()) return;
    
    String payload = "{";
    payload += "\"serial\":\"" + String(DEVICE_SERIAL) + "\",";
    payload += "\"status\":\"online\",";
    payload += "\"relayState\":\"" + String(digitalRead(PIN_RELAY) == LOW ? "ON" : "OFF") + "\",";
    payload += "\"uptime\":" + String(millis() / 1000) + ",";
    payload += "\"timestamp\":\"" + getTimeStamp() + "\"";
    payload += "}";
    
    String statusTopic = String(DEVICE_SERIAL) + "_status";
    client.publish(statusTopic.c_str(), payload.c_str());
    
    Serial.println("Status sent: " + String(digitalRead(PIN_RELAY) == LOW ? "Relay ON" : "Relay OFF"));
}

// ========== CẤU HÌNH WIFI TỐI ƯU CHO ESP8266 ==========
void configureWiFiForStability() {
    Serial.println("*** Configuring WiFi for ESP8266 stability ***");
    
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
    Serial.println("- WiFi Sleep: DISABLED");
    
    // BỎ persistent(false) - để ESP8266 tự quản lý!
    WiFi.setAutoReconnect(true);
    Serial.println("- Auto Reconnect: ENABLED");
    
    WiFi.mode(WIFI_STA);
    WiFi.disconnect(true);
    delay(500);
    Serial.println("- WiFi Mode: STATION");
    
    WiFi.setOutputPower(20.5);  // Max power cho ESP8266
    Serial.println("- TX Power: MAX (20.5dBm)");
    
    Serial.println("*** WiFi Configuration Complete ***\n");
}

// ========== KẾT NỐI WIFI VỚI RETRY THÔNG MINH ==========
bool connectWiFiWithRetry(const char* ssid, const char* password, int maxRetries) {
    Serial.println("\n*** Connecting to WiFi: " + String(ssid) + " ***");
    
    for (int attempt = 1; attempt <= maxRetries; attempt++) {
        Serial.println("Attempt " + String(attempt) + "/" + String(maxRetries));
        
        WiFi.begin(ssid, password);
        
        unsigned long startTime = millis();
        while (WiFi.status() != WL_CONNECTED && (millis() - startTime) < 10000) {
            delay(500);
            Serial.print(".");
            yield();
        }
        
        if (WiFi.status() == WL_CONNECTED) {
            Serial.println("\n*** WiFi Connected! ***");
            return true;
        }
        
        Serial.println("\nAttempt " + String(attempt) + " failed");
        Serial.println("WiFi Status: " + String(WiFi.status()));
        
        if (attempt < maxRetries) {
            WiFi.disconnect(true);
            delay(1000);
        }
    }
    
    Serial.println("*** WiFi Connection Failed after " + String(maxRetries) + " attempts ***\n");
    return false;
}

// ========== TỰ ĐỘNG KẾT NỐI TỪ HOTSPOT MODE ==========
void tryAutoReconnectFromHotspot() {
    Serial.println("\n=== [HOTSPOT MODE] Auto-checking saved WiFi networks ===");
    
    loadSavedNetworks();
    
    if (savedNetworkCount == 0) {
        Serial.println("[INFO] No saved WiFi found. HotSpot still active.\n");
        return;
    }
    
    Serial.println("Found " + String(savedNetworkCount) + " saved network(s). Trying to reconnect...");
    Serial.println("[INFO] HotSpot remains active during connection attempt\n");
    
    // SCAN WIFI TRUỚC ĐỂ PHÁT HIỆN CÁC MẠNG MỚI BẬT
    Serial.println("Scanning for available networks...");
    int n = WiFi.scanNetworks();
    Serial.println("Found " + String(n) + " network(s)");
    
    WiFi.mode(WIFI_AP_STA);
    delay(100);
    
    bool connected = connectToSavedNetworksQuick();
    
    if (connected) {
        wifiConnected = true;
        hotspotMode = false;
        wifiReconnectAttempt = 0;
        
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        
        setupMQTT();
        configTime(0, 0, ntpServer);
        
        Serial.println("\n*** [SUCCESS] WiFi Connected! HotSpot disabled. ***");
        Serial.println("Connected to: " + savedNetworks[currentNetworkIndex].ssid);
        Serial.println("IP: " + WiFi.localIP().toString());
        Serial.println("RSSI: " + String(WiFi.RSSI()) + " dBm");
    } else {
        Serial.println("[FAILED] No network available. HotSpot still active.");
        Serial.println("Will retry in " + String(INTERVAL_WIFI_CHECK/1000) + " seconds...\n");
        
        WiFi.mode(WIFI_AP);
        delay(100);
    }
}

// ========== QUẢN LÝ WIFI ==========
void checkWiFiConnection() {
    if (currentMillis - lastWiFiCheck < INTERVAL_WIFI_CHECK) return;
    lastWiFiCheck = currentMillis;
    
    if (WiFi.status() == WL_CONNECTED) {
        int rssi = WiFi.RSSI();
        if (rssi < -85) {
            Serial.println("! WARNING: Weak signal (RSSI: " + String(rssi) + " dBm)");
        }
        
        if (wifiReconnectAttempt > 0) {
            Serial.println("WiFi reconnected successfully!");
            wifiReconnectAttempt = 0;
            consecutiveFailures = 0;
        }
        
        wifiConnected = true;
        return;
    }
    
    // MẤT KẾT NỐI WIFI
    if (wifiConnected) {
        wifiConnected = false;
        Serial.println("\n!!! WiFi DISCONNECTED !!!");
    }
    
    wifiReconnectAttempt++;
    
    if (wifiReconnectAttempt > MAX_WIFI_RECONNECT) {
        Serial.println("\n*** Max reconnect attempts reached ***");
        Serial.println("*** Starting HotSpot mode ***\n");
        startHotSpot();
        wifiReconnectAttempt = 0;
    } else {
        Serial.println("Trying to reconnect (attempt " + String(wifiReconnectAttempt) + "/" + String(MAX_WIFI_RECONNECT) + ")...");
        delay(1000);
        reconnectWiFi();
    }
}

void reconnectWiFi() {
    if (savedNetworkCount == 0) {
        Serial.println("Reloading WiFi credentials from EEPROM...");
        loadSavedNetworks();
        
        if (savedNetworkCount == 0) {
            Serial.println("No WiFi credentials found in EEPROM");
            return;
        }
    }
    
    wifiReconnectAttempt++;
    Serial.println("\n*** WiFi Reconnect Attempt #" + String(wifiReconnectAttempt) + " ***");
    Serial.println("Trying all saved networks...");
    
    WiFi.disconnect(true);
    delay(1000);
    
    WiFi.mode(WIFI_STA);
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
    WiFi.setAutoReconnect(true);
    
    bool connected = connectToSavedNetworks();
    
    if (connected) {
        wifiConnected = true;
        wifiReconnectAttempt = 0;
        consecutiveFailures = 0;
        Serial.println("*** Reconnect Successful! ***");
        Serial.println("Connected to: " + savedNetworks[currentNetworkIndex].ssid);
    } else {
        Serial.println("*** Reconnect Failed - No network available ***");
        
        if (wifiReconnectAttempt >= MAX_WIFI_RECONNECT) {
            Serial.println("Max reconnect attempts reached, starting HotSpot");
            startHotSpot();
            wifiReconnectAttempt = 0;
        }
    }
}

// ========== QUẢN LÝ MQTT ==========
void setupMQTT() {
    if (WiFi.status() != WL_CONNECTED) return;
    
    client.setServer(brokerAddress, brokerPort);
    client.setCallback(mqttCallback);
    client.setKeepAlive(60);
    
    Serial.println("MQTT Client configured");
    reconnectMQTT();
}

void reconnectMQTT() {
    int attempts = 0;
    while (!client.connected() && attempts < 5) {
        attempts++;
        Serial.println("Connecting to MQTT... (attempt " + String(attempts) + ")");
        
        if (WiFi.status() != WL_CONNECTED) {
            Serial.println("WiFi disconnected, cannot connect to MQTT");
            break;
        }
        
        String clientId = String(DEVICE_SERIAL);
        
        if (client.connect(clientId.c_str(), username, passwordMQTT)) {
            Serial.println("MQTT connected!");
            
            client.subscribe(DEVICE_SERIAL);
            String cmdTopic = String(DEVICE_SERIAL) + "_cmd";
            client.subscribe(cmdTopic.c_str());
            
            consecutiveFailures = 0;
            break;
        } else {
            Serial.println("MQTT failed, rc=" + String(client.state()));
            
            for (int i = 0; i < 50; i++) {
                delay(100);
                server.handleClient();
                yield();
            }
        }
    }
}

void checkMQTTConnection() {
    if (currentMillis - lastMQTTCheck < INTERVAL_MQTT_CHECK) return;
    lastMQTTCheck = currentMillis;
    
    if (wifiConnected && !client.connected()) {
        Serial.println("MQTT disconnected, reconnecting...");
        reconnectMQTT();
        
        if (!client.connected()) {
            consecutiveFailures++;
            if (consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
                performReset("MQTT connection lost");
            }
        } else {
            consecutiveFailures = 0;
        }
    }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
    String message = "";
    for (unsigned int i = 0; i < length; i++) {
        message += (char)payload[i];
    }
    
    Serial.println("MQTT received: " + String(topic) + " = " + message);
    
    // Xử lý lệnh điều khiển relay
    if (message.equals("ON")) {
        digitalWrite(PIN_RELAY, LOW);  // LOW = ON
        Serial.println("Relay ON");
        sendDeviceStatus();
    } else if (message.equals("OFF")) {
        digitalWrite(PIN_RELAY, HIGH);  // HIGH = OFF
        Serial.println("Relay OFF");
        sendDeviceStatus();
    } else if (message.equals("STATUS") || message.equals("GET_STATUS")) {
        sendDeviceStatus();
    } else if (message.equals("REBOOT")) {
        Serial.println("REBOOTING...");
        clearWiFiConfig();
        delay(1000);
        ESP.restart();
    }
}

// ========== HOTSPOT & WEB SERVER ==========
void startHotSpot() {
    hotspotMode = true;
    setupAP();
    createWebServer();
    server.begin();
    Serial.println("Server started");
}

void setupAP() {
    WiFi.mode(WIFI_AP);
    delay(100);
    WiFi.softAP(DEVICE_SERIAL, hotspotPassword);
    Serial.println("HotSpot started!");
    Serial.println("SSID: " + String(DEVICE_SERIAL));
    Serial.println("Password: " + String(hotspotPassword));
    Serial.println("IP: " + WiFi.softAPIP().toString());
}

void createWebServer() {
    server.on("/", []() {
        IPAddress ip = WiFi.softAPIP();
        String ipStr = String(ip[0]) + '.' + String(ip[1]) + '.' + String(ip[2]) + '.' + String(ip[3]);
        content = "<!DOCTYPE html><html><head>";
        content += "<meta charset='UTF-8'>";
        content += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
        content += "<style>";
        content += "body{font-family:Arial;margin:0;padding:20px;background:#f0f0f0}";
        content += ".container{max-width:500px;margin:0 auto;background:white;padding:20px;border-radius:10px;box-shadow:0 2px 10px rgba(0,0,0,0.1)}";
        content += "h2{color:#333;text-align:center}";
        content += "input,select{width:100%;padding:10px;margin:8px 0;border:1px solid #ddd;border-radius:5px;box-sizing:border-box}";
        content += "button{width:100%;padding:12px;background:#4CAF50;color:white;border:none;border-radius:5px;cursor:pointer;font-size:16px}";
        content += "button:hover{background:#45a049}";
        content += ".info{background:#e3f2fd;padding:10px;border-radius:5px;margin:10px 0}";
        content += ".network{padding:8px;margin:5px 0;background:#f9f9f9;border-left:3px solid #4CAF50;cursor:pointer}";
        content += ".network:hover{background:#e8e8e8}";
        content += "</style></head><body>";
        content += "<div class='container'>";
        content += "<h2>⚡ Cấu hình WiFi</h2>";
        content += "<div class='info'>Thiết bị: " + String(DEVICE_SERIAL) + "</div>";
        content += "<div class='info'>IP HotSpot: " + ipStr + "</div>";
        
        content += "<h3>Mạng WiFi 2.4GHz khả dụng:</h3>";
        int n = WiFi.scanNetworks();
        for (int i = 0; i < n; i++) {
            content += "<div class='network' onclick='document.getElementById(\"ssid\").value=\"" + WiFi.SSID(i) + "\"'>";
            content += WiFi.SSID(i) + " (" + String(WiFi.RSSI(i)) + " dBm)";
            content += "</div>";
        }
        
        content += "<form action='/save' method='POST'>";
        content += "<input type='text' id='ssid' name='ssid' placeholder='Tên WiFi (SSID)' required>";
        content += "<input type='password' name='pass' placeholder='Mật khẩu WiFi' required>";
        content += "<button type='submit'>💾 Lưu và Kết nối</button>";
        content += "</form>";
        content += "</div></body></html>";
        
        server.send(200, "text/html", content);
    });
    
    server.on("/save", HTTP_POST, []() {
        String ssid = server.arg("ssid");
        String pass = server.arg("pass");
        
        if (ssid.length() > 0 && pass.length() > 0) {
            Serial.println("\n========================================");
            Serial.println(">>> WEB: RECEIVED WIFI CONFIG <<<");
            Serial.println("SSID: [" + ssid + "]");
            Serial.println("Pass: [" + pass + "]");
            Serial.println("========================================\n");
            
            // LƯU VÀO EEPROM - TÌM VỊ TRÍ TRỐNG HOẶC GHI ĐÈ
            Serial.println(">>> SAVING TO EEPROM <<<");
            
            // Kiểm tra xem WiFi đã tồn tại chưa
            int saveSlot = -1;
            for (int i = 0; i < savedNetworkCount; i++) {
                if (savedNetworks[i].ssid == ssid) {
                    saveSlot = i;  // Cập nhật WiFi cũ
                    Serial.println("Updating existing WiFi at slot " + String(i));
                    break;
                }
            }
            
            // Nếu chưa tồn tại, tìm slot trống
            if (saveSlot == -1) {
                if (savedNetworkCount < MAX_WIFI_NETWORKS) {
                    saveSlot = savedNetworkCount;
                    Serial.println("Adding new WiFi to slot " + String(saveSlot));
                } else {
                    saveSlot = 0;  // Ghi đè slot đầu tiên nếu đầy
                    Serial.println("EEPROM full! Overwriting slot 0");
                }
            }
            
            // Tính địa chỉ base cho slot này (mỗi WiFi 96 bytes)
            int baseAddr = saveSlot * 96;
            
            // Xóa vùng này
            Serial.println("Clearing slot " + String(saveSlot));
            for (int i = 0; i < 96; ++i) {
                EEPROM.write(baseAddr + i, 0);
            }
            
            // Ghi SSID
            Serial.println("Writing SSID:");
            for (unsigned int i = 0; i < ssid.length() && i < 32; ++i) {
                EEPROM.write(baseAddr + i, ssid[i]);
                Serial.print("Written: ");
                Serial.println(ssid[i]);
            }
            
            // Ghi Password
            Serial.println("Writing Password:");
            for (unsigned int i = 0; i < pass.length() && i < 64; ++i) {
                EEPROM.write(baseAddr + 32 + i, pass[i]);
                Serial.print("Written: ");
                Serial.println(pass[i]);
            }
            
            // COMMIT DUY NHẤT 1 LẦN
            EEPROM.commit();
            Serial.println("✓ EEPROM COMMITTED to slot " + String(saveSlot));
            
            content = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
            content += "</head><body style='font-family:Arial;text-align:center;padding:50px'>";
            content += "<h2>✅ Đã lưu WiFi #" + String(saveSlot + 1) + ": " + ssid + "</h2>";
            content += "<p>Tổng: " + String(min(savedNetworkCount + 1, MAX_WIFI_NETWORKS)) + "/" + String(MAX_WIFI_NETWORKS) + " WiFi</p>";
            content += "<p>Khởi động lại...</p>";
            content += "</body></html>";
            
            server.send(200, "text/html", content);
            
            delay(1000);
            
            Serial.println("Restarting ESP8266...");
            ESP.reset();  // DÙNG ESP.reset() THAY VÌ ESP.restart()!
        } else {
            server.send(400, "text/html", "<h2>Lỗi: Thông tin không hợp lệ</h2>");
        }
    });
}

// ========== HÀM HỖ TRỢ ==========
String getTimeStamp() {
    time_t now = time(nullptr);
    now += 7 * 3600;  // UTC+7
    struct tm *timeinfo = localtime(&now);
    
    char buffer[50];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", timeinfo);
    return String(buffer);
}

void performReset(String reason) {
    Serial.println("=== SYSTEM RESET ===");
    Serial.println("Reason: " + reason);
    
    if (client.connected()) {
        String msg = "{\"serial\":\"" + String(DEVICE_SERIAL) + "\",\"event\":\"reset\",\"reason\":\"" + reason + "\"}";
        client.publish("DashboardMQTT", msg.c_str());
        delay(2000);
    }
    
    digitalWrite(PIN_RELAY, HIGH);
    delay(2000);
    ESP.restart();
}

void clearWiFiConfig() {
    // Xóa tất cả 5 WiFi (5 x 96 = 480 bytes)
    for (int i = 0; i < 480; ++i) {
        EEPROM.write(i, 0);
    }
    EEPROM.commit();
    Serial.println("All WiFi configs cleared from EEPROM (5 slots)");
}

// ========== QUẢN LÝ WIFI - HỖ TRỢ 5 WIFI ==========
void loadSavedNetworks() {
    savedNetworkCount = 0;
    
    Serial.println(">>> Loading WiFi from EEPROM <<<");
    
    // Mỗi WiFi chiếm 96 bytes (SSID 32 + Pass 64)
    for (int net = 0; net < MAX_WIFI_NETWORKS; net++) {
        int baseAddr = net * 96;
        
        // Đọc SSID
        String esid = "";
        for (int i = 0; i < 32; ++i) {
            char c = EEPROM.read(baseAddr + i);
            if (c != 0 && c != 255) esid += c;
        }
        esid.trim();
        
        // Đọc Password
        String epass = "";
        for (int i = 0; i < 64; ++i) {
            char c = EEPROM.read(baseAddr + 32 + i);
            if (c != 0 && c != 255) epass += c;
        }
        epass.trim();
        
        if (esid.length() > 0) {
            savedNetworks[savedNetworkCount].ssid = esid;
            savedNetworks[savedNetworkCount].password = epass;
            savedNetworkCount++;
            Serial.println("✓ [" + String(savedNetworkCount) + "] " + esid);
        }
    }
    
    Serial.println("Total saved networks: " + String(savedNetworkCount));
}

bool connectToSavedNetworks() {
    Serial.println("\n*** Trying to connect to saved networks ***");
    
    for (int i = 0; i < savedNetworkCount; i++) {
        Serial.println("\nTrying network [" + String(i) + "]: " + savedNetworks[i].ssid);
        
        bool connected = connectWiFiWithRetry(
            savedNetworks[i].ssid.c_str(), 
            savedNetworks[i].password.c_str(), 
            1
        );
        
        if (connected) {
            currentNetworkIndex = i;
            Serial.println("*** Successfully connected to: " + savedNetworks[i].ssid + " ***");
            return true;
        }
        
        Serial.println("Failed to connect to: " + savedNetworks[i].ssid);
        delay(500);
    }
    
    Serial.println("\n*** Failed to connect to any saved network ***");
    currentNetworkIndex = -1;
    return false;
}

bool connectToSavedNetworksQuick() {
    for (int i = 0; i < savedNetworkCount; i++) {
        Serial.println("[Quick Check] Trying: " + savedNetworks[i].ssid);
        
        WiFi.begin(savedNetworks[i].ssid.c_str(), savedNetworks[i].password.c_str());
        
        unsigned long startTime = millis();
        int dots = 0;
        // TĂNG THỜI GIAN CHỞ TỪ 5S LÊN 12S
        while (WiFi.status() != WL_CONNECTED && (millis() - startTime) < 12000) {
            if (dots % 10 == 0) Serial.print(".");
            dots++;
            delay(100);
            server.handleClient();
        }
        
        if (WiFi.status() == WL_CONNECTED) {
            currentNetworkIndex = i;
            Serial.println("\n[Quick Check] ✓ Connected to: " + savedNetworks[i].ssid);
            Serial.println("IP: " + WiFi.localIP().toString());
            return true;
        }
        
        Serial.println("\n[Quick Check] × Failed: " + savedNetworks[i].ssid + " (timeout 12s)");
        WiFi.disconnect();
        delay(500);
    }
    
    currentNetworkIndex = -1;
    return false;
}

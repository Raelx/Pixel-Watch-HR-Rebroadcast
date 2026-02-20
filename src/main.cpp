#include <Arduino.h>
#include <NimBLEDevice.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ElegantOTA.h>

// --- Configuration ---
// Service and Characteristic UUIDs for Heart Rate (Standard)
static BLEUUID serviceUUID("180D");
static BLEUUID charUUID("2A37");
// Address of the Pixel Watch
static std::string targetDeviceAddress = ""; 

// --- Web & Network ---
WebServer server(80);
DNSServer dnsServer;
const int MAX_LOG_SIZE = 8192;
String webLogBuffer = "";

void webPrintf(const char* format, ...) {
    char loc_buf[256];
    char * temp = loc_buf;
    va_list arg;
    va_list copy;
    va_start(arg, format);
    va_copy(copy, arg);
    int len = vsnprintf(temp, sizeof(loc_buf), format, copy);
    va_end(copy);
    if(len < 0) {
        va_end(arg);
        return;
    };
    if(len >= sizeof(loc_buf)){
        temp = (char*)malloc(len+1);
        if(temp == NULL) {
            va_end(arg);
            return;
        }
        vsnprintf(temp, len+1, format, arg);
    }
    va_end(arg);
    
    Serial.print(temp);
    
    webLogBuffer += temp;
    if (webLogBuffer.length() > MAX_LOG_SIZE) {
        webLogBuffer.remove(0, webLogBuffer.length() - MAX_LOG_SIZE);
    }
    
    if(temp != loc_buf){
        free(temp);
    }
}

void webPrintln(const char* msg = "") {
    webPrintf("%s\n", msg);
}

void webPrint(const char* msg) {
    webPrintf("%s", msg);
}

const char* index_html = R"rawliteral(
<!DOCTYPE HTML><html>
<head>
  <title>Pixel HR Rebroadcast</title>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <style>
    body { font-family: Arial, sans-serif; margin: 20px; background-color: #121212; color: #fff; }
    h2 { color: #4CAF50; }
    h3 { color: #bbb; }
    a.button { display: inline-block; padding: 10px 20px; background-color: #4CAF50; color: white; text-decoration: none; border-radius: 5px; margin-bottom: 20px; font-weight: bold;}
    textarea { width: 100%; height: 60vh; background-color: #1e1e1e; color: #00FF00; border: 1px solid #333; font-family: monospace; padding: 10px; box-sizing: border-box; border-radius: 5px;}
  </style>
</head>
<body>
  <h2>Pixel HR Rebroadcaster</h2>
  <a href="/update" class="button">OTA Update Firmware</a>
  <h3>System Logs</h3>
  <textarea id="logArea" readonly></textarea>
  <script>
    function fetchLogs() {
      fetch('/logs')
        .then(response => response.text())
        .then(data => {
          let ta = document.getElementById('logArea');
          let isScrolledToBottom = ta.scrollHeight - ta.clientHeight <= ta.scrollTop + 1;
          ta.value = data;
          if(isScrolledToBottom) ta.scrollTop = ta.scrollHeight;
        })
        .catch(err => console.log('Fetch error', err));
    }
    setInterval(fetchLogs, 2000);
    fetchLogs();
  </script>
</body>
</html>
)rawliteral";


// --- Global Variables ---
// Client (Connecting to Watch)
static BLEAddress *pServerAddress = nullptr;
static boolean doConnect = false;
static boolean connectedToWatch = false;
static boolean doScan = false;
static BLERemoteCharacteristic* pRemoteCharacteristic;
static BLEClient*  pClient = nullptr;

// Server (Rebroadcasting to Phone/Bike Computer)
static BLEServer* pLocalServer = nullptr;
static BLECharacteristic* pLocalCharacteristic = nullptr;
static boolean deviceConnectedToUs = false;

// Flags for hr measurement
const int HR_VALUE_FORMAT_MASK = 1;

// --- Server Callbacks ---
class MyServerCallbacks: public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) {
        deviceConnectedToUs = true;
        webPrintln("Device connected to our Rebroadcast Server");
    };

    void onDisconnect(BLEServer* pServer) {
        deviceConnectedToUs = false;
        webPrintln("Device disconnected from our Rebroadcast Server");
        // Restart advertising so others can connect
        pServer->getAdvertising()->start(); 
    }
};

// --- Client Logic ---
void notifyCallback(
  BLERemoteCharacteristic* pBLERemoteCharacteristic,
  uint8_t* pData,
  size_t length,
  bool isNotify) {
    if (length > 1) {
        uint8_t flags = pData[0];
        int heartRate;
        if (flags & HR_VALUE_FORMAT_MASK) {
             // 16 bit
             heartRate = pData[1] + (pData[2] << 8);
        } else {
             // 8 bit
             heartRate = pData[1];
        }
        webPrintf("Heart Rate: %d bpm\n", heartRate);

        // --- REBROADCAST LOGIC ---
        if (pLocalServer && pLocalCharacteristic) {
            pLocalCharacteristic->setValue(pData, length);
            pLocalCharacteristic->notify();
        }
    }
}

class MyClientCallback : public BLEClientCallbacks {
  void onConnect(BLEClient* pclient) {
      webPrintln("Connected to Pixel Watch");
      connectedToWatch = true;
  }

  void onDisconnect(BLEClient* pclient) {
    connectedToWatch = false;
    webPrintln("Disconnected from Pixel Watch");
  }
};

bool connectToWatchFunc() {
    webPrintf("Forming a connection to %s\n", pServerAddress->toString().c_str());
    
    if(!pClient) {
        pClient = BLEDevice::createClient();
        pClient->setClientCallbacks(new MyClientCallback());
    }

    if(!pClient->connect(*pServerAddress)) {
        webPrintln("Failed to connect");
        return false;
    }
    webPrintln(" - Connected to server");

    BLERemoteService* pRemoteService = pClient->getService(serviceUUID);
    if (pRemoteService == nullptr) {
      webPrintf("Failed to find our service UUID: %s\n", serviceUUID.toString().c_str());
      pClient->disconnect();
      return false;
    }

    pRemoteCharacteristic = pRemoteService->getCharacteristic(charUUID);
    if (pRemoteCharacteristic == nullptr) {
      webPrintf("Failed to find our characteristic UUID: %s\n", charUUID.toString().c_str());
      pClient->disconnect();
      return false;
    }

    if(pRemoteCharacteristic->canNotify())
      pRemoteCharacteristic->registerForNotify(notifyCallback);

    return true;
}

// --- Scan Logic ---
class MyAdvertisedDeviceCallbacks: public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice* advertisedDevice) {
    webPrintf("BLE Advertised Device found: %s\n", advertisedDevice->toString().c_str());

    bool found = false;
    
    if (advertisedDevice->haveServiceUUID() && advertisedDevice->isAdvertisingService(serviceUUID)) {
       found = true; 
    }
    if (targetDeviceAddress.length() > 0) {
        if (advertisedDevice->getAddress().equals(BLEAddress(targetDeviceAddress))) {
            found = true;
            webPrintln("Found Pixel Watch by Address!");
        }
    }

    if (found) {
      webPrintln("Stop Scan. Connect to Watch."); 
      advertisedDevice->getScan()->stop();
      if(pServerAddress) delete pServerAddress;
      pServerAddress = new BLEAddress(advertisedDevice->getAddress());
      doConnect = true;
      doScan = true;
    }
  }
};

void setup() {
  Serial.begin(115200);
  
  // Initialize AP & Web Server before BLE
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP("Pixel-HR-Repeater", ""); 
  delay(1000); // Give the radio time to start the AP
  dnsServer.start(53, "*", WiFi.softAPIP());

  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html", index_html);
  });
  
  server.on("/logs", HTTP_GET, []() {
    server.send(200, "text/plain", webLogBuffer);
  });
  
  server.onNotFound([]() {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString(), true);
    server.send(302, "text/plain", "");
  });

  ElegantOTA.begin(&server);
  server.begin();

  webPrintln("========================================");
  webPrintln("Starting Pixel Watch HR Rebroadcast...");
  webPrintf("WiFi AP IP Address: %s\n", WiFi.softAPIP().toString().c_str());
  webPrintln("========================================");
  
  // Wait 3 seconds to ensure Wi-Fi network is fully broadcast before sharing the RF antenna
  delay(3000); 

  BLEDevice::init("Pixel-HR-Repeater");

  // --- SERVER SETUP (Rebroadcast) ---
  pLocalServer = BLEDevice::createServer();
  pLocalServer->setCallbacks(new MyServerCallbacks());

  BLEService *pService = pLocalServer->createService(serviceUUID);
  pLocalCharacteristic = pService->createCharacteristic(
                      charUUID,
                      NIMBLE_PROPERTY::NOTIFY
                    );

  pService->start();

  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(serviceUUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->setName("Pixel-HR-Repeater");
  pAdvertising->start();
  webPrintln("Rebroadcast Server Started. Advertising as 'Pixel-HR-Repeater'...");

  // --- CLIENT SETUP (Watch Connection) ---
  BLESecurity *pSecurity = new BLESecurity();
  pSecurity->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_BOND); 
  pSecurity->setCapability(ESP_IO_CAP_IO); 
  pSecurity->setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK); 
  
  BLEScan* pBLEScan = BLEDevice::getScan();
  pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
  pBLEScan->setInterval(100);
  pBLEScan->setWindow(50);
  pBLEScan->setActiveScan(true);
  pBLEScan->start(5, false);
}

void loop() {
  // Web server & OTA tasks
  dnsServer.processNextRequest();
  server.handleClient();
  ElegantOTA.loop();

  if (doConnect == true) {
    if (connectToWatchFunc()) {
      webPrintln("We are now connected to the BLE Server.");
    } else {
      webPrintln("We have failed to connect to the server; there is nothin more we will do.");
    }
    doConnect = false;
  }

  if (!connectedToWatch) {
      if(!BLEDevice::getScan()->isScanning()){
        webPrintln("Scanning for Watch...");
        // Fast, non-blocking scans (2 seconds max) so we return to handling Wi-Fi
        BLEDevice::getScan()->start(2, false); 
      }
  }
  
  static uint32_t lastPrint = 0;
  if (millis() - lastPrint > 2000) {
      webPrint("."); 
      if (deviceConnectedToUs) webPrint(" [Client Connected]");
      webPrintln();
      lastPrint = millis();
  }
  
  delay(10);
}

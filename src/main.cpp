#include <Arduino.h>
#include <NimBLEDevice.h>

// --- Buzzer ---
#define BUZZER_PIN 3
#define BUZZER_CHANNEL 0
#define BUZZER_RESOLUTION 8

void playTone(uint32_t frequency, uint32_t durationMs) {
  ledcSetup(BUZZER_CHANNEL, frequency, BUZZER_RESOLUTION);
  ledcAttachPin(BUZZER_PIN, BUZZER_CHANNEL);
  ledcWrite(BUZZER_CHANNEL, 128); // 50% duty cycle
  delay(durationMs);
  ledcWrite(BUZZER_CHANNEL, 0);   // silence
  ledcDetachPin(BUZZER_PIN);
}

void connectionBeep() {
  // Ascending two-note chirp near resonant frequency for max volume
  // A6 (1760 Hz) -> C7 (2093 Hz)
  playTone(1760, 120);
  delay(40);
  playTone(2093, 200);
}


// --- Configuration ---
// Service and Characteristic UUIDs for Heart Rate (Standard)
static BLEUUID serviceUUID("180D");
static BLEUUID charUUID("2A37");
// Address of the Pixel Watch (from your log)
// Set to "" to connect to ANY Heart Rate Monitor (first found)
static std::string targetDeviceAddress = ""; 

// Garmin Varia BLE UUIDs
static BLEUUID radarServiceUUID("6A4E3200-667B-11E3-949A-0800200C9A66");
static BLEUUID radarDataCharUUID("6A4E3203-667B-11E3-949A-0800200C9A66");

// Radar Alert Timing
#define BEEP_INTERVAL_MS 500      // Interval between beeps for medium threat
#define BEEP_INTERVAL_FAST_MS 250 // Interval between beeps for high threat

// --- Global Variables ---
// Watch Client (Connecting to Watch)
static BLEAddress *pServerAddress = nullptr;
static boolean doConnect = false;
static boolean connectedToWatch = false;
static boolean doScan = false;
static BLERemoteCharacteristic* pRemoteCharacteristic;
static BLEClient*  pClient = nullptr;

// Radar Client (Connecting to Garmin Varia)
static BLEAddress *pRadarAddress = nullptr;
static boolean doConnectRadar = false;
static boolean connectedToRadar = false;
static NimBLEClient* pRadarClient = nullptr;
static NimBLERemoteCharacteristic* pRadarDataChar = nullptr;

// Radar State
uint8_t currentThreatLevel = 0;
unsigned long lastRadarBeepTime = 0;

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
      Serial.println("Device connected to our Rebroadcast Server");
    };

    void onDisconnect(BLEServer* pServer) {
      deviceConnectedToUs = false;
      Serial.println("Device disconnected from our Rebroadcast Server");
      // Restart advertising so others can connect
      pServer->getAdvertising()->start(); 
    }
};

// --- Radar Logic ---

static void radarNotifyCallback(
    BLERemoteCharacteristic* pBLERemoteCharacteristic,
    uint8_t* pData,
    size_t length,
    bool isNotify) {
    
    // Format: 1 + 3*i bytes where i is number of threats
    if (length < 1) return;
    
    uint8_t numThreats = (length - 1) / 3;
    
    if (numThreats == 0) {
        currentThreatLevel = 0;
        return;
    }
    
    // Process the first (closest/most critical) threat
    // byte_1: Speed, byte_2: Distance, byte_3: Threat level in bits 6-7
    currentThreatLevel = (pData[3] >> 6) & 0x03; 
    
    // Serial.printf("Radar Threat Level: %d\n", currentThreatLevel);
}

class MyRadarClientCallback : public NimBLEClientCallbacks {
    void onConnect(NimBLEClient* pclient) {
        connectedToRadar = true;
        Serial.println("Connected to Garmin Varia!");
    }

    void onDisconnect(NimBLEClient* pclient) {
        connectedToRadar = false;
        currentThreatLevel = 0;
        Serial.println("Disconnected from Garmin Varia");
    }
};

bool connectToRadarFunc() {
    Serial.print("Connecting to Radar at ");
    Serial.println(pRadarAddress->toString().c_str());

    if (!pRadarClient) {
        pRadarClient = NimBLEDevice::createClient();
        pRadarClient->setClientCallbacks(new MyRadarClientCallback());
    }

    if (!pRadarClient->connect(*pRadarAddress)) {
        Serial.println("Failed to connect to Radar");
        return false;
    }

    NimBLERemoteService* pRemoteService = pRadarClient->getService(radarServiceUUID);
    if (pRemoteService == nullptr) {
        Serial.println("Failed to find radar service");
        pRadarClient->disconnect();
        return false;
    }

    pRadarDataChar = pRemoteService->getCharacteristic(radarDataCharUUID);
    if (pRadarDataChar == nullptr) {
        Serial.println("Failed to find radar characteristic");
        pRadarClient->disconnect();
        return false;
    }

    if (pRadarDataChar->canNotify()) {
        pRadarDataChar->registerForNotify(radarNotifyCallback);
    }

    return true;
}

// --- Watch Client Logic ---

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
        Serial.printf("Heart Rate: %d bpm\n", heartRate);

        // --- REBROADCAST LOGIC ---
        if (pLocalServer && pLocalCharacteristic) {
            // We can just forward the raw data packet exactly as received
            // because we are implementing the exact same service/characteristic.
            pLocalCharacteristic->setValue(pData, length);
            pLocalCharacteristic->notify();
            // Serial.println("Rebroadcasted value"); 
        }
    }
}

class MyClientCallback : public BLEClientCallbacks {
  void onConnect(BLEClient* pclient) {
      Serial.println("Connected to Pixel Watch");
      connectedToWatch = true;
      connectionBeep();
  }

  void onDisconnect(BLEClient* pclient) {
    connectedToWatch = false;
    Serial.println("Disconnected from Pixel Watch");
  }
};

bool connectToWatchFunc() {
    Serial.print("Forming a connection to ");
    Serial.println(pServerAddress->toString().c_str());
    
    if(!pClient) {
        pClient = BLEDevice::createClient();
        pClient->setClientCallbacks(new MyClientCallback());
    }

    // Connect
    if(!pClient->connect(*pServerAddress)) {
        Serial.println("Failed to connect");
        return false;
    }
    Serial.println(" - Connected to server");

    // Get Service
    BLERemoteService* pRemoteService = pClient->getService(serviceUUID);
    if (pRemoteService == nullptr) {
      Serial.print("Failed to find our service UUID: ");
      Serial.println(serviceUUID.toString().c_str());
      pClient->disconnect();
      return false;
    }

    // Get Characteristic
    pRemoteCharacteristic = pRemoteService->getCharacteristic(charUUID);
    if (pRemoteCharacteristic == nullptr) {
      Serial.print("Failed to find our characteristic UUID: ");
      Serial.println(charUUID.toString().c_str());
      pClient->disconnect();
      return false;
    }

    // Register Notification
    if(pRemoteCharacteristic->canNotify())
      pRemoteCharacteristic->registerForNotify(notifyCallback);

    return true;
}

// --- Scan Logic ---
class MyAdvertisedDeviceCallbacks: public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice* advertisedDevice) {
    // Check for Heart Rate Service
    if (!connectedToWatch && advertisedDevice->haveServiceUUID() && advertisedDevice->isAdvertisingService(serviceUUID)) {
       Serial.println("Found Heart Rate Device!");
       advertisedDevice->getScan()->stop();
       if(pServerAddress) delete pServerAddress;
       pServerAddress = new BLEAddress(advertisedDevice->getAddress());
       doConnect = true;
    }

    // Check for Garmin Radar Service
    if (!connectedToRadar && advertisedDevice->haveServiceUUID() && advertisedDevice->isAdvertisingService(radarServiceUUID)) {
        Serial.println("Found Garmin Varia Radar!");
        advertisedDevice->getScan()->stop();
        if(pRadarAddress) delete pRadarAddress;
        pRadarAddress = new NimBLEAddress(advertisedDevice->getAddress());
        doConnectRadar = true;
    }
  }
};

void setup() {
  Serial.begin(115200);
  Serial.println("Starting Pixel Watch HR Rebroadcast...");

  // Buzzer pin setup
  pinMode(BUZZER_PIN, OUTPUT);
  
  // 1. Initialize BLE Device with a name for our Rebroadcast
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
  pAdvertising->setName("Pixel-HR-Repeater"); // Ensure name is in advertisement
  pAdvertising->start();
  Serial.println("Rebroadcast Server Started. Advertising as 'Pixel-HR-Repeater'...");


  // --- CLIENT SETUP (Watch Connection) ---
  // Security for Bonding
  BLESecurity *pSecurity = new BLESecurity();
  pSecurity->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_BOND); 
  pSecurity->setCapability(ESP_IO_CAP_IO); 
  pSecurity->setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK); 
  
  // Start Scanning
  BLEScan* pBLEScan = BLEDevice::getScan();
  pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
  pBLEScan->setInterval(1349);
  pBLEScan->setWindow(449);
  pBLEScan->setActiveScan(true);
  // Scan for 5 seconds
  pBLEScan->start(5, false);
}

void loop() {
  // --- State-change detection for connect/disconnect audio & cleanup ---
  static boolean prevConnectedToWatch = false;

  if (!prevConnectedToWatch && connectedToWatch) {
    connectionBeep();
  }

  if (prevConnectedToWatch && !connectedToWatch) {
    pClient = nullptr;
  }
  prevConnectedToWatch = connectedToWatch;

  // --- Radar Connection Logic ---
  if (doConnectRadar) {
    if (connectToRadarFunc()) {
      Serial.println("We are now connected to the Radar.");
    }
    doConnectRadar = false;
  }

  // --- Watch Connection Logic ---
  if (doConnect) {
    if (connectToWatchFunc()) {
      Serial.println("We are now connected to the BLE Server.");
    }
    doConnect = false;
  }

  // --- Non-blocking Radar Buzzer Alerts ---
  if (connectedToRadar && currentThreatLevel > 0) {
    unsigned long currentTime = millis();
    unsigned long interval = (currentThreatLevel >= 2) ? BEEP_INTERVAL_FAST_MS : BEEP_INTERVAL_MS;
    uint32_t freq = (currentThreatLevel >= 2) ? 2093 : 1760; // Higher freq for high threat

    if (currentTime - lastRadarBeepTime >= interval) {
      playTone(freq, 150);
      lastRadarBeepTime = currentTime;
    }
  }

  // --- Consolidated Scanning ---
  // If either device is not connected, scan periodically
  if (!connectedToWatch || !connectedToRadar) {
      if(!BLEDevice::getScan()->isScanning()){
        // Only log if we aren't connected to either, to keep serial clean
        if (!connectedToWatch && !connectedToRadar) {
          Serial.println("Scanning for Watch and Radar...");
        } else if (!connectedToWatch) {
          Serial.println("Scanning for Watch...");
        } else {
          Serial.println("Scanning for Radar...");
        }
        BLEDevice::getScan()->start(5, false);
      }
  }
  
  // Simple Heartbeat
  static uint32_t lastPrint = 0;
  if (millis() - lastPrint > 5000) {
      Serial.print("."); 
      if (deviceConnectedToUs) Serial.print(" [Watch Rebroadcasting]");
      if (connectedToRadar) Serial.print(" [Radar Connected]");
      Serial.println();
      lastPrint = millis();
  }
  
  delay(10); // Small delay for stability
}

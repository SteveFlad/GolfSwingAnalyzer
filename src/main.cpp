/**
 * Golf Swing Analyzer - ESP32 Firmware with BLE Support
 * 
 * Hardware:
 * - Board: XIAO ESP32S3
 * - Sensor: ICM-20948 9-DOF IMU (GY-ICM20948V2)
 * - Connection: I2C (SDA=GPIO5, SCL=GPIO6)
 * 
 * Uses Adafruit ICM20X library with Madgwick filter for quaternion calculation
 * Outputs quaternion data via USB Serial and BLE GATT
 * Format: Q0:w Q1:x Q2:y Q3:z
 */

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_ICM20X.h>
#include <Adafruit_ICM20948.h>
#include <Adafruit_Sensor.h>
#include <NimBLEDevice.h>

// Create sensor object
Adafruit_ICM20948 icm;

// BLE Objects
NimBLEServer* pServer = nullptr;
NimBLECharacteristic* pCharacteristic = nullptr;
NimBLEAdvertising* pAdvertising = nullptr;
bool deviceConnected = false;
bool oldDeviceConnected = false;
bool calibrationMode = false;
unsigned long lastAdvWatchdogMs = 0;
unsigned long lastBleHeartbeatMs = 0;

void setCalibrationMode(bool enabled) {
  calibrationMode = enabled;
  Serial.print("Calibration mode ");
  Serial.println(enabled ? "enabled" : "disabled");
}

class CalibrationCharacteristicCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo& connInfo) override {
    NimBLEAttValue value = characteristic->getValue();
    std::string command(value.c_str(), value.size());

    if (command.find("CAL_START") != std::string::npos) {
      setCalibrationMode(true);
    } else if (command.find("CAL_STOP") != std::string::npos) {
      setCalibrationMode(false);
    }
  }
};

static CalibrationCharacteristicCallbacks calibrationCallbacks;

bool startAdvertisingWithRetry(const char* context, int attempts = 30, int delayMs = 200) {
  if (!pAdvertising) {
    Serial.print("BLE start skipped (");
    Serial.print(context);
    Serial.println("): advertiser null");
    return false;
  }

  for (int i = 1; i <= attempts; i++) {
    // Prefer the advertising instance start, then fallback to global helper.
    bool started = pAdvertising->start();
    if (!started) {
      started = NimBLEDevice::startAdvertising();
    }
    if (started) {
      Serial.print("BLE advertising start (");
      Serial.print(context);
      Serial.print(") attempt ");
      Serial.print(i);
      Serial.print("/");
      Serial.print(attempts);
      Serial.println(": OK");
      return true;
    }
    delay(delayMs);
  }

  Serial.print("BLE advertising start (");
  Serial.print(context);
  Serial.println("): FAILED");
  return false;
}

// BLE UUIDs (match Python ble_capture.py)
#define SERVICE_UUID        "12345678-1234-1234-1234-123456789abc"
#define CHARACTERISTIC_UUID "87654321-4321-4321-4321-cba987654321"
#define DEVICE_NAME         "GolfSwingAnalyzer"

// I2C configuration for XIAO ESP32S3
#define SDA_PIN 5
#define SCL_PIN 6
#define LED_PIN 21

// Configuration
#define SERIAL_BAUD 115200
#define SAMPLE_RATE_HZ 100
static const char* FW_BUILD_TAG = "BLE_FIX_2026_09_06_01";

// Madgwick filter variables
float q0 = 1.0f, q1 = 0.0f, q2 = 0.0f, q3 = 0.0f;
float beta = 0.5f;  // Filter gain (increased for faster response)
unsigned long lastUpdate = 0;
int sampleCount = 0;

void blinkLED(int times, int delayMs = 100) {
  for (int i = 0; i < times; i++) {
    digitalWrite(LED_PIN, HIGH);
    delay(delayMs);
    digitalWrite(LED_PIN, LOW);
    delay(delayMs);
  }
}

// Madgwick AHRS algorithm update (6DOF - no magnetometer)
void MadgwickQuaternionUpdate(float ax, float ay, float az, float gx, float gy, float gz, float dt) {
  float recipNorm;
  float s0, s1, s2, s3;
  float qDot1, qDot2, qDot3, qDot4;
  float _2q0, _2q1, _2q2, _2q3, _4q0, _4q1, _4q2, _8q1, _8q2, q0q0, q1q1, q2q2, q3q3;

  // Rate of change of quaternion from gyroscope
  qDot1 = 0.5f * (-q1 * gx - q2 * gy - q3 * gz);
  qDot2 = 0.5f * (q0 * gx + q2 * gz - q3 * gy);
  qDot3 = 0.5f * (q0 * gy - q1 * gz + q3 * gx);
  qDot4 = 0.5f * (q0 * gz + q1 * gy - q2 * gx);

  // Compute feedback only if accelerometer measurement valid (avoids NaN in accelerometer normalisation)
  if (!((ax == 0.0f) && (ay == 0.0f) && (az == 0.0f))) {
    // Normalise accelerometer measurement
    recipNorm = 1.0f / sqrt(ax * ax + ay * ay + az * az);
    ax *= recipNorm;
    ay *= recipNorm;
    az *= recipNorm;

    // Auxiliary variables to avoid repeated arithmetic
    _2q0 = 2.0f * q0;
    _2q1 = 2.0f * q1;
    _2q2 = 2.0f * q2;
    _2q3 = 2.0f * q3;
    _4q0 = 4.0f * q0;
    _4q1 = 4.0f * q1;
    _4q2 = 4.0f * q2;
    _8q1 = 8.0f * q1;
    _8q2 = 8.0f * q2;
    q0q0 = q0 * q0;
    q1q1 = q1 * q1;
    q2q2 = q2 * q2;
    q3q3 = q3 * q3;

    // Gradient decent algorithm corrective step
    s0 = _4q0 * q2q2 + _2q2 * ax + _4q0 * q1q1 - _2q1 * ay;
    s1 = _4q1 * q3q3 - _2q3 * ax + 4.0f * q0q0 * q1 - _2q0 * ay - _4q1 + _8q1 * q1q1 + _8q1 * q2q2 + _4q1 * az;
    s2 = 4.0f * q0q0 * q2 + _2q0 * ax + _4q2 * q3q3 - _2q3 * ay - _4q2 + _8q2 * q1q1 + _8q2 * q2q2 + _4q2 * az;
    s3 = 4.0f * q1q1 * q3 - _2q1 * ax + 4.0f * q2q2 * q3 - _2q2 * ay;
    
    recipNorm = 1.0f / sqrt(s0 * s0 + s1 * s1 + s2 * s2 + s3 * s3);
    s0 *= recipNorm;
    s1 *= recipNorm;
    s2 *= recipNorm;
    s3 *= recipNorm;

    // Apply feedback step
    qDot1 -= beta * s0;
    qDot2 -= beta * s1;
    qDot3 -= beta * s2;
    qDot4 -= beta * s3;
  }

  // Integrate rate of change of quaternion to yield quaternion
  q0 += qDot1 * dt;
  q1 += qDot2 * dt;
  q2 += qDot3 * dt;
  q3 += qDot4 * dt;

  // Normalise quaternion
  recipNorm = 1.0f / sqrt(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
  q0 *= recipNorm;
  q1 *= recipNorm;
  q2 *= recipNorm;
  q3 *= recipNorm;
}

void setup() {
  // Initialize LED
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  
  // Initialize Serial
  Serial.begin(SERIAL_BAUD);
  delay(2000);
  
  Serial.println("========================================");
  Serial.println("Golf Swing Analyzer - ESP32 Firmware");
  Serial.print("FW Build: ");
  Serial.println(FW_BUILD_TAG);
  Serial.println("Board: XIAO ESP32S3");
  Serial.println("Sensor: ICM-20948 (Adafruit Library)");
  Serial.println("Mode: USB Serial + BLE GATT");
  Serial.println("========================================");
  
  // Initialize BLE
  Serial.println("Initializing BLE...");
  NimBLEDevice::init(DEVICE_NAME);
  NimBLEDevice::setDeviceName(DEVICE_NAME);
  NimBLEDevice::setPower(9);
  
  // Create BLE Server
  pServer = NimBLEDevice::createServer();
  
  // Configure connection parameters for stability
  NimBLEDevice::setMTU(185);  // Reasonable MTU for stable connection (3 notifications per interval)
  
  // Create BLE Service
  NimBLEService *pService = pServer->createService(SERVICE_UUID);
  
  // Create BLE Characteristic
  pCharacteristic = pService->createCharacteristic(
                      CHARACTERISTIC_UUID,
                      NIMBLE_PROPERTY::READ |
                      NIMBLE_PROPERTY::WRITE |
                      NIMBLE_PROPERTY::NOTIFY
                    );
  pCharacteristic->setCallbacks(&calibrationCallbacks);
  
  // Start advertising with optimized connection parameters
  pAdvertising = NimBLEDevice::getAdvertising();
  pAdvertising->enableScanResponse(true);

  // Keep primary advertisement compact: service UUID only.
  // Device name remains available via NimBLEDevice::setDeviceName().
  bool nameSetOk = true;
  bool serviceSetOk = pAdvertising->addServiceUUID(SERVICE_UUID);
  bool prefSetOk = pAdvertising->setPreferredParams(0x10, 0x20);
  // Set advertising interval (units of 0.625ms). Keep within BLE valid range.
  // 0x20 = 20ms minimum, 0x40 = 40ms maximum.
  pAdvertising->setMinInterval(0x20);
  pAdvertising->setMaxInterval(0x40);

  bool advStarted = startAdvertisingWithRetry("setup");
  
  Serial.print("BLE MAC Address: ");
  Serial.println(NimBLEDevice::getAddress().toString().c_str());
  Serial.print("BLE Device Name: ");
  Serial.println(DEVICE_NAME);
  Serial.print("BLE Name payload set: ");
  Serial.println(nameSetOk ? "OK" : "FAILED");
  Serial.print("BLE Service UUID set: ");
  Serial.println(serviceSetOk ? "OK" : "FAILED");
  Serial.print("BLE Preferred params set: ");
  Serial.println(prefSetOk ? "OK" : "FAILED");
  Serial.print("BLE Advertising start: ");
  Serial.println(advStarted ? "OK" : "FAILED");
  if (advStarted) {
    Serial.println("BLE Advertising started - device is discoverable");
  } else {
    Serial.println("BLE Advertising did not start - device is NOT discoverable");
  }
  blinkLED(3, 100);
  
  // Initialize I2C
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);
  
  Serial.println("Initializing ICM-20948...");
  blinkLED(2);
  
  // Try to initialize sensor
  if (!icm.begin_I2C(0x68, &Wire)) {
    // Try alternate address
    if (!icm.begin_I2C(0x69, &Wire)) {
      Serial.println("========================================");
      Serial.println("ERROR: Failed to find ICM-20948!");
      Serial.println("Check wiring:");
      Serial.println("  SDA → GPIO5 (D4)");
      Serial.println("  SCL → GPIO6 (D5)");
      Serial.println("  VCC → 3.3V");
      Serial.println("  GND → GND");
      Serial.println("========================================");
      while (1) {
        blinkLED(5, 50);
        delay(1000);
      }
    }
  }
  
  Serial.println("ICM-20948 found!");
  
  // Configure sensor ranges  
  Serial.println("Configuring sensor...");
  icm.setAccelRange(ICM20948_ACCEL_RANGE_16_G);  // Try higher range for golf swings
  Serial.print("Accelerometer range: ±");
  switch (icm.getAccelRange()) {
    case ICM20948_ACCEL_RANGE_2_G: Serial.println("2G"); break;
    case ICM20948_ACCEL_RANGE_4_G: Serial.println("4G"); break;
    case ICM20948_ACCEL_RANGE_8_G: Serial.println("8G"); break;
    case ICM20948_ACCEL_RANGE_16_G: Serial.println("16G"); break;
  }
  
  icm.setGyroRange(ICM20948_GYRO_RANGE_2000_DPS);  // Try higher range for golf swings
  Serial.print("Gyroscope range: ±");
  switch (icm.getGyroRange()) {
    case ICM20948_GYRO_RANGE_250_DPS: Serial.println("250 dps"); break;
    case ICM20948_GYRO_RANGE_500_DPS: Serial.println("500 dps"); break;
    case ICM20948_GYRO_RANGE_1000_DPS: Serial.println("1000 dps"); break;
    case ICM20948_GYRO_RANGE_2000_DPS: Serial.println("2000 dps"); break;
  }
  
  // Set data rate
  icm.setAccelRateDivisor(10);  // ~100Hz
  icm.setGyroRateDivisor(10);   // ~100Hz
  
  Serial.println("Testing sensor readings...");
  delay(500);  // Give sensor time to stabilize
  
  // Test readings
  for (int i = 0; i < 3; i++) {
    sensors_event_t accel, gyro, mag, temp;
    if (icm.getEvent(&accel, &gyro, &temp, &mag)) {
      Serial.print("  Test ");
      Serial.print(i+1);
      Serial.print(": AX=");
      Serial.print(accel.acceleration.x, 2);
      Serial.print(" AY=");
      Serial.print(accel.acceleration.y, 2);
      Serial.print(" AZ=");
      Serial.print(accel.acceleration.z, 2);
      Serial.print(" | GX=");
      Serial.print(gyro.gyro.x, 2);
      Serial.print(" GY=");
      Serial.print(gyro.gyro.y, 2);
      Serial.print(" GZ=");
      Serial.println(gyro.gyro.z, 2);
    }
    delay(100);
  }
  
  Serial.println("========================================");
  Serial.println("READY! Streaming quaternions...");
  Serial.println("Format: Q0:w Q1:x Q2:y Q3:z");
  Serial.println("========================================");
  
  digitalWrite(LED_PIN, HIGH);
  lastUpdate = millis();
}

void loop() {
  sensors_event_t accel, gyro, mag, temp;

  while (Serial.available() > 0) {
    String command = Serial.readStringUntil('\n');
    command.trim();
    if (command == "CAL_START") {
      setCalibrationMode(true);
    } else if (command == "CAL_STOP") {
      setCalibrationMode(false);
    }
  }

  // Poll connection count from NimBLE server for robust state tracking.
  deviceConnected = pServer && (pServer->getConnectedCount() > 0);

  if (millis() - lastBleHeartbeatMs > 10000) {
    lastBleHeartbeatMs = millis();
    Serial.print("BLE heartbeat: connected=");
    Serial.print(deviceConnected ? "1" : "0");
    Serial.print(" advertising=");
    Serial.println((pAdvertising && pAdvertising->isAdvertising()) ? "1" : "0");
  }

  // Watchdog: some hosts can leave advertising halted after failed connection attempts.
  if (!deviceConnected && pAdvertising && (millis() - lastAdvWatchdogMs > 5000)) {
    lastAdvWatchdogMs = millis();
    if (!pAdvertising->isAdvertising()) {
      bool restarted = startAdvertisingWithRetry("watchdog", 8, 150);
      Serial.print("BLE advertising watchdog restart: ");
      Serial.println(restarted ? "OK" : "FAILED");
    }
  }
  
  // Handle BLE connection state changes
  if (!deviceConnected && oldDeviceConnected) {
    Serial.println("BLE Client Disconnected");
    delay(200); // Give BLE stack time to clean up before re-advertising
    if (pAdvertising && !pAdvertising->isAdvertising()) {
      startAdvertisingWithRetry("disconnect", 8, 150);
      Serial.println("BLE Advertising restarted");
    }
    oldDeviceConnected = deviceConnected;
  }
  if (deviceConnected && !oldDeviceConnected) {
    Serial.println("BLE Client Connected!");
    oldDeviceConnected = deviceConnected;
  }
  
  // Read sensor data with error checking
  bool success = icm.getEvent(&accel, &gyro, &temp, &mag);
  
  if (!success) {
    // If read failed, skip this iteration
    delay(10);
    return;
  }
  
  unsigned long now = millis();
  float dt = (now - lastUpdate) / 1000.0f;
  lastUpdate = now;
  
  // Get accelerometer data (m/s²)
  float ax = accel.acceleration.x;
  float ay = accel.acceleration.y;
  float az = accel.acceleration.z;
  
  // Get gyroscope data (rad/s)
  float gx = gyro.gyro.x;
  float gy = gyro.gyro.y;
  float gz = gyro.gyro.z;
  
  // Check if we got valid data (not all zeros)
  if (ax == 0.0f && ay == 0.0f && az == 0.0f && 
      gx == 0.0f && gy == 0.0f && gz == 0.0f) {
    // All zeros - bad read, skip this sample
    delay(10);
    return;
  }
  
  // Debug: Print raw sensor data every 100 samples
  sampleCount++;
  if (sampleCount % 200 == 0) {
    Serial.print("[FW ");
    Serial.print(FW_BUILD_TAG);
    Serial.print("] BLE connected=");
    Serial.print(deviceConnected ? "1" : "0");
    Serial.print(" advertising=");
    Serial.println((pAdvertising && pAdvertising->isAdvertising()) ? "1" : "0");
  }

  if (sampleCount % 100 == 0) {
    Serial.print("[DEBUG] Accel: ");
    Serial.print(ax, 2); Serial.print(" ");
    Serial.print(ay, 2); Serial.print(" ");
    Serial.print(az, 2);
    Serial.print(" | Gyro: ");
    Serial.print(gx, 2); Serial.print(" ");
    Serial.print(gy, 2); Serial.print(" ");
    Serial.println(gz, 2);
  }
  
  // Calibration mode streams raw accelerometer and gyroscope samples.
  if (calibrationMode) {
    char rawBuffer[160];
    snprintf(rawBuffer, sizeof(rawBuffer),
             "RAW AX:%.4f AY:%.4f AZ:%.4f GX:%.4f GY:%.4f GZ:%.4f",
             ax, ay, az, gx, gy, gz);

    Serial.println(rawBuffer);

    if (deviceConnected && sampleCount % 2 == 0) {
      pCharacteristic->setValue(rawBuffer);
      pCharacteristic->notify();
      delay(2);
    }
    return;
  }

  // Update quaternion using Madgwick filter
  if (dt > 0.001f && dt < 1.0f) {  // Valid time delta
    MadgwickQuaternionUpdate(ax, ay, az, gx, gy, gz, dt);
    
    // Format quaternion data
    char buffer[100];
    snprintf(buffer, sizeof(buffer), "Q0:%.4f Q1:%.4f Q2:%.4f Q3:%.4f", q0, q1, q2, q3);
    
    // Send to USB Serial
    Serial.println(buffer);
    
    // Send to BLE if client is connected (rate limited)
    if (deviceConnected) {
      // Only send every other sample to stay within BLE connection interval (50Hz instead of 100Hz)
      if (sampleCount % 2 == 0) {
        pCharacteristic->setValue(buffer);
        pCharacteristic->notify();
        // Small delay after notification to let BLE stack process
        delay(2);
      }
      // Blink LED to show BLE activity
      if (sampleCount % 20 == 0) {
        digitalWrite(LED_PIN, !digitalRead(LED_PIN));
      }
    } else {
      digitalWrite(LED_PIN, HIGH);  // Solid LED when no BLE client
    }
  }
  
  delay(10);  // Target 100Hz sample rate
}

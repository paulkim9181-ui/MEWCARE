#include "Arduino.h"
#include "HX711.h"
#include "Audio.h"
#include "SD_MMC.h"
#include "FS.h"
#include <ESP32Servo.h>

// 1. Load Cell Pins
const int LOADCELL_DOUT_PIN = 21;
const int LOADCELL_SCK_PIN  = 47;

// 2. Speaker (MAX98357A I2S Amp) Pins
#define I2S_LRC  41
#define I2S_BCLK 42
#define I2S_DOUT 1

// 3. Built-in MicroSD Card (SD_MMC 1-bit mode) Pins
#define SD_MMC_CMD 38
#define SD_MMC_CLK 39
#define SD_MMC_D0  40

// 4. Servo Pin (MG996R)
const int SERVO_PIN = 14;

HX711 scale;
Audio audio;
Servo myServo;

// --- CALIBRATION & WEIGHT SETTINGS (OUNCES) ---
// Replace 11906.8 with your exact calibration factor: (Raw Reading) / (Known Weight in oz)
float CALIBRATION_FACTOR_OZ = 11906.8; 
const float TARGET_CHANGE_OZ = 0.5; // Target amount to dispense/take per "TIME" cycle

// --- CONTINUOUS SERVO DIRECTION & SPEED ---
// 90 = stop | 75 = slow reverse (normal run) | 105 = slow forward (opposite)
const int SERVO_RUN_ANGLE = 115; 
const int SERVO_UNJAM_FWD = 75; // Quick opposite pulse to break jam
const int SERVO_UNJAM_REV = 125;  // Quick forward pulse to shake loose

// --- JAM DETECTION & VIBRATION SETTINGS ---
const float MIN_PROGRESS_OZ = 0.05;          // Weight must change by 0.05 oz...
const unsigned long STALL_TIMEOUT_MS = 3000; // ...within every 3.0 seconds
const int MAX_UNJAM_RETRIES = 2;             // Shake up to 2 times before giving up
const int VIBRATE_PULSES = 6;                // 6 pulses = 3 full back-and-forth shakes
const unsigned long VIBRATE_PULSE_MS = 150;  // 150ms per direction pulse

bool servoRunning = false;
bool sdReady = false;

// Anti-Jam Vibration State Variables
bool unjamming = false;
int unjamRetriesUsed = 0;
int vibrateStep = 0;
unsigned long lastVibrateSwitch = 0;

// Weight & Stall Tracking Variables
float cycleStartWeightOz = 0.0;
float totalTakenOz = 0.0;
float lastProgressWeightOz = 0.0;
unsigned long lastProgressTime = 0;

// Non-blocking Weight Timer
unsigned long lastWeightCheck = 0;

void stopServoCompletely() {
  servoRunning = false;
  unjamming = false;
  if (myServo.attached()) {
    myServo.write(90); // Neutral stop signal
    delay(50);
    myServo.detach();
  }
  // Force GPIO 18 firmly to 0V so electrical noise cannot trigger the MG996R
  pinMode(SERVO_PIN, OUTPUT);
  digitalWrite(SERVO_PIN, LOW);
}

void startUnjamVibration() {
  unjamming = true;
  vibrateStep = 0;
  lastVibrateSwitch = millis();
  myServo.write(SERVO_UNJAM_FWD); // Start first opposite shake immediately
}

void setup() {
  // Clamp GPIO 18 LOW immediately at boot so servo stays completely still
  pinMode(SERVO_PIN, OUTPUT);
  digitalWrite(SERVO_PIN, LOW);

  Serial.begin(115200);
  unsigned long startWait = millis();
  while (!Serial && millis() - startWait < 3000) {
    delay(10);
  }
  Serial.println("\n=== SYSTEM STARTING ===");

  // 1. Configure Servo Timer (keep pin clamped LOW until "TIME")
  ESP32PWM::allocateTimer(2);
  myServo.setPeriodHertz(50);

  // 2. Initialize Built-In MicroSD Card
  SD_MMC.setPins(SD_MMC_CLK, SD_MMC_CMD, SD_MMC_D0);
  if (SD_MMC.begin("/sdcard", true)) {
    sdReady = true;
    Serial.println("OK: Built-in SD_MMC mounted!");
  } else {
    Serial.println("ERROR: Built-in SD_MMC mount failed!");
  }

  // 3. Initialize MAX98357A Audio at MAX Volume (21) & Play Immediately
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  audio.setVolume(16);
  if (sdReady && SD_MMC.exists("/CC.mp3")) {
    Serial.println("Playing /CC.mp3 at max volume (21)...");
    audio.connecttoFS(SD_MMC, "/CC.mp3");
  }

  // 4. Initialize & Tare Load Cell in Ounces
  scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);
  Serial.println("Taring load cell... keep it empty.");
  delay(1000);
  if (scale.is_ready()) {
    scale.set_scale(CALIBRATION_FACTOR_OZ);
    scale.tare();
    Serial.println("OK: Load cell tared to 0.00 oz!");
  } else {
    Serial.println("ERROR: HX711 not ready!");
  }

  Serial.println("READY: Type TIME in Serial Monitor to run servo (Auto-Vibrate Jam Protection Active).");
}

void loop() {
  // 1. Speaker runs continuously from the start
  if (sdReady) {
    audio.loop();
  }

  // 2. Listen for "TIME" command from Serial Monitor
  if (Serial.available() > 0) {
    String command = Serial.readStringUntil('\n');
    command.trim();

    if (command.equalsIgnoreCase("TIME")) {
      if (!servoRunning) {
        if (scale.is_ready()) {
          cycleStartWeightOz = scale.get_units(3);
        }
        // Reset jam/stall counters at the start of every cycle
        lastProgressWeightOz = cycleStartWeightOz;
        lastProgressTime = millis();
        unjamming = false;
        unjamRetriesUsed = 0;

        Serial.println("\n>>> 'TIME' received!");
        Serial.print("Starting weight: ");
        Serial.print(cycleStartWeightOz, 2);
        Serial.println(" oz — Servo running until 2.50 oz...");
        
        myServo.attach(SERVO_PIN, 500, 2400);
        myServo.write(SERVO_RUN_ANGLE);
        servoRunning = true;
      } else {
        Serial.println("Servo is already running!");
      }
    }
  }

  // 3. Handle Non-Blocking Anti-Jam Vibration Pulses (when unjamming == true)
  if (servoRunning && unjamming) {
    if (millis() - lastVibrateSwitch >= VIBRATE_PULSE_MS) {
      lastVibrateSwitch = millis();
      vibrateStep++;

      if (vibrateStep < VIBRATE_PULSES) {
        // Alternate rapidly between opposite (115) and forward (65) to shake loose
        if (vibrateStep % 2 == 0) {
          myServo.write(SERVO_UNJAM_FWD);
        } else {
          myServo.write(SERVO_UNJAM_REV);
        }
      } else {
        // Finished vibrating -> resume normal dispensing speed and reset stall timer
        unjamming = false;
        lastProgressTime = millis();
        myServo.write(SERVO_RUN_ANGLE);
        Serial.println(">>> Vibration complete — resuming normal dispensing...");
      }
    }
  }

  // 4. Check Load Cell every 150ms for target weight AND jam detection
  if (millis() - lastWeightCheck >= 150) {
    lastWeightCheck = millis();

    if (scale.is_ready()) {
      float currentWeightOz = scale.get_units(1);
      float amountTakenThisCycle = abs(currentWeightOz - cycleStartWeightOz);

      if (servoRunning) {
        if (!unjamming) {
          Serial.print("Current: ");
          Serial.print(currentWeightOz, 2);
          Serial.print(" oz | Taken this cycle: ");
          Serial.print(amountTakenThisCycle, 2);
          Serial.println(" oz");
        }

        // A. Target Reached (2.50 oz) — stops immediately even mid-vibration
        if (amountTakenThisCycle >= TARGET_CHANGE_OZ) {
          stopServoCompletely();
          delay(150);

          float finalWeightOz = scale.is_ready() ? scale.get_units(5) : currentWeightOz;
          float finalTakenOz = abs(finalWeightOz - cycleStartWeightOz);
          totalTakenOz += finalTakenOz;

          Serial.println("========================================");
          Serial.println(">>> TARGET REACHED! Servo stopped.");
          Serial.print("Amount taken this cycle: ");
          Serial.print(finalTakenOz, 2);
          Serial.println(" oz");
          Serial.print("Total taken across all cycles: ");
          Serial.print(totalTakenOz, 2);
          Serial.println(" oz");
          Serial.println("Type TIME to run again.");
          Serial.println("========================================\n");
        }
        // B. Jam / Stall Detection (only check while not already vibrating)
        else if (!unjamming) {
          if (abs(currentWeightOz - lastProgressWeightOz) >= MIN_PROGRESS_OZ) {
            // Weight changed -> reset stall timer & retry counter
            lastProgressWeightOz = currentWeightOz;
            lastProgressTime = millis();
            unjamRetriesUsed = 0;
          } else if (millis() - lastProgressTime >= STALL_TIMEOUT_MS) {
            if (unjamRetriesUsed < MAX_UNJAM_RETRIES) {
              unjamRetriesUsed++;
              Serial.print("!!! JAM DETECTED — Vibrating servo to clear (Attempt ");
              Serial.print(unjamRetriesUsed);
              Serial.print("/");
              Serial.print(MAX_UNJAM_RETRIES);
              Serial.println(")...");
              startUnjamVibration();
            } else {
              // Still jammed after vibrating twice -> stop completely to protect motor
              stopServoCompletely();
              delay(150);

              float partialTakenOz = scale.is_ready() ? abs(scale.get_units(5) - cycleStartWeightOz) : amountTakenThisCycle;
              totalTakenOz += partialTakenOz;

              Serial.println("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!");
              Serial.println("!!! JAM PERSISTS AFTER VIBRATION — Servo stopped to protect motor.");
              Serial.print("Partial amount taken before stop: ");
              Serial.print(partialTakenOz, 2);
              Serial.println(" oz");
              Serial.println("Clear jam manually and type TIME to resume.");
              Serial.println("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
            }
          }
        }
      } else {
        Serial.print("Idle weight: ");
        Serial.print(currentWeightOz, 2);
        Serial.println(" oz");
      }
    }
  }
}

void audio_eof_mp3(const char *info) {
  if (sdReady) {
    audio.connecttoFS(SD_MMC, "/CC.mp3");
  }
}

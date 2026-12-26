#include <ESP32Servo.h>
#include <WiFi.h>
#include <esp_now.h>
#include "esp_wifi.h"
#include <string.h>
#include <MyLD2410.h>

//KAYLA_VARIABLES_START

// -------------------- Pin assignments --------------------
const int RADAR_RX = 16;
const int RADAR_TX = 17;

const int GBOX = 18;
const int ESTOP = 19;

const int STOPPER_PIN = 21;
const int X_PIN = 22;
const int Y_PIN = 23;

const int MOTOR_PWM_PIN = 25;

const int GBOX_F = 26;
const int GBOX_B = 27;

// -------------------- Servo objects --------------------
Servo stopperServo;
Servo xServo;
Servo yServo;

// -------------------- HLK-LD2410C --------------------
HardwareSerial radarSerial(2);
MyLD2410 radar(radarSerial);

const int HUMAN_MIN_DISTANCE = 200;  // 2.5m
const int HUMAN_MAX_DISTANCE = 500;  // 4.5m

struct SensorStatus {
  uint8_t msgType;  // 2 = HLK radar presence status
  bool inRange;     // true = READY, false = IDLE (paused)
  int distanceCm;   // latest valid distance in cm (0 when IDLE)
};

struct ResumePermission {
  uint8_t msgType;     // 3 = ESP1 resume gate command
  bool allowResume;    // true after 5s countdown completes on ESP1
};

const unsigned long READY_DEBOUNCE_MS = 3000;  // 3 sec
const unsigned long IDLE_DEBOUNCE_MS = 5000;   // 5 sec

bool humanPresent = true;
bool hlkDetected = true;
bool esp1AllowResume = true;
bool radarReady = false;

unsigned long inRangeSinceMs = 0;
unsigned long outRangeSinceMs = 0;

// -------------------- Motor PWM configuration --------------------
const int PWM_FREQ = 20000;
const int PWM_RESOLUTION = 8;

// PWM targets for each difficulty
const int EASY_PWM = 110;
const int MEDIUM_PWM = 135;
const int HARD_PWM = 255;

// Motor ramp configuration
const int RAMP_STEP = 5;
const unsigned long RAMP_INTERVAL_MS = 50;

int currentPWM = 0;
int targetPWM = 0;
unsigned long lastRampTime = 0;

// -------------------- Servo positions --------------------
const int STOPPER_CLOSED = 95;
const int STOPPER_OPEN = 140;
const int CENTER_X = 100;   //calibrated 100, 85 Kanan, 115 Kiri
const int CENTER_Y = 135;   //calibrated 135, turun 150

const unsigned long STOPPER_OPEN_TIME = 500;

int glideCurrentX = CENTER_X;
int glideCurrentY = CENTER_Y;
int targetServoX = CENTER_X;
int targetServoY = CENTER_Y;

const int SERVO_GLIDE_STEP = 2;
const unsigned long SERVO_GLIDE_INTERVAL_MS = 20;
unsigned long lastServoGlideTime = 0;

// -------------------- Gearbox Feeder --------------------
const int FEEDER_MAX_PWM = 255; // Manual cap (0..255)
const int GBOX_PWM_FREQ = 20000;
const int GBOX_PWM_RES = 8;

const unsigned long FEED_BURST_MS = 125;
const unsigned long PRIME_BURST_MS = 100;
const unsigned long SETTLE_MS = 200;
const unsigned long MIN_BALL_INTERVAL_MS = 800;
const unsigned long MAX_BALL_INTERVAL_MS = 15000;

bool feederBurstActive = false;
unsigned long feederBurstStartedAt = 0;
unsigned long currentFeederBurstMs = 0;

// -------------------- Difficulty modes --------------------
enum Difficulty {
  MODE_STOP,
  MODE_EASY,
  MODE_MEDIUM,
  MODE_HARD,
  MODE_CUSTOM
};

Difficulty currentMode = MODE_STOP;

// -------------------- System states --------------------
bool estopActive = false;
bool stopperIsOpen = false;

// -------------------- Timing intervals --------------------
unsigned long ballInterval = 3000;
unsigned long servoInterval = 2000;

unsigned long lastBallTime = 0;
unsigned long stopperOpenedAt = 0;
unsigned long lastServoMove = 0;

// -------------------- Custom mode settings --------------------
bool customRandomX = false;
bool customRandomY = false;
int customTargetPWM = 180;
int customServoX = CENTER_X;
int customServoY = CENTER_Y;

// -------------------- ESP-NOW configuration --------------------
uint8_t macESP1[] = {
  0x54, 0x5A, 0xA6, 0x6D, 0x6E, 0x70
};

struct ControlData {
  char mode[16];
  bool isRunning;
  bool isEmergency;

  int speed;
  int interval;

  bool randomize;
  int servoX;
  int servoY;
  char direction[16];
};

ControlData data_ku;
esp_now_peer_info_t peerInfo = {};

//KAYLA_VARIABLES_END

//KAYLA_SERVO_START

//feeder
void setFeederBurst(bool active, unsigned long durationMs = 0, unsigned long now = 0) {
  if (!active || durationMs == 0 || FEEDER_MAX_PWM <= 0) {
    feederBurstActive = false;
    ledcWrite(GBOX, 0);
    digitalWrite(GBOX_F, LOW);
    digitalWrite(GBOX, LOW);
    return;
  }
  feederBurstActive = true;
  feederBurstStartedAt = now;
  currentFeederBurstMs = durationMs;
  digitalWrite(GBOX, HIGH);
  digitalWrite(GBOX_F, HIGH);
  ledcWrite(GBOX, (uint8_t)constrain(FEEDER_MAX_PWM, 0, 255));
}

unsigned long calcFeederBurstMs(unsigned long intervalMs) {
  if (intervalMs <= SETTLE_MS + 150) {
    return (intervalMs > 250) ? (intervalMs / 3) : 100;
  }
  unsigned long maxBeforeSettle = intervalMs - SETTLE_MS;
  unsigned long burst = min(FEED_BURST_MS, maxBeforeSettle);
  return max(burst, 150UL);
}

void triggerFeederCycle(unsigned long now, bool primeFirst) {
  unsigned long clampedInterval = constrain(ballInterval, MIN_BALL_INTERVAL_MS, MAX_BALL_INTERVAL_MS);
  unsigned long burst = calcFeederBurstMs(clampedInterval);
  if (primeFirst) {
    burst = max(burst, min(PRIME_BURST_MS, clampedInterval - min(SETTLE_MS, clampedInterval / 2)));
  }
  setFeederBurst(true, burst, now);
}

//feeder n stopper sync
void updateFeederAndStopper() {
  bool allowed = (currentMode != MODE_STOP) && !estopActive && data_ku.isRunning && canActuateFromRadar();
  if (!allowed) {
    setFeederBurst(false);
    if (stopperIsOpen) {
      stopperServo.write(STOPPER_CLOSED);
      stopperIsOpen = false;
    }
    return;
  }

  unsigned long now = millis();

  if (stopperIsOpen && (now - stopperOpenedAt >= STOPPER_OPEN_TIME)) {
    stopperServo.write(STOPPER_CLOSED);
    stopperIsOpen = false;
  }

  if (feederBurstActive && (now - feederBurstStartedAt >= currentFeederBurstMs)) {
    setFeederBurst(false);
  }

  unsigned long clampedInterval = constrain(ballInterval, MIN_BALL_INTERVAL_MS, MAX_BALL_INTERVAL_MS);
  if (!stopperIsOpen && (now - lastBallTime >= clampedInterval)) {
    setFeederBurst(false);
    stopperServo.write(STOPPER_OPEN);
    stopperIsOpen = true;
    stopperOpenedAt = now;
    lastBallTime = now;

    triggerFeederCycle(now, false);
  }
}

void applyCustomServoOrientation(const ControlData &pkt) {
  if (estopActive) return;
  if (strcmp(pkt.mode, "custom") != 0) return;

  customServoX = constrain(pkt.servoX, 85, 115);
  customServoY = constrain(pkt.servoY, 135, 150);

  if (!customRandomX) {
    targetServoX = customServoX;
  }
  if (!customRandomY) {
    targetServoY = customServoY;
  }
}

// Control X/Y servo orientation based on difficulty
void updateOrientation() {
  if (currentMode == MODE_STOP || estopActive || !canActuateFromRadar()) {
    return;
  }

  if (currentMode == MODE_CUSTOM && !customRandomX && !customRandomY) {
    return;
  }

  unsigned long now = millis();

  if (now - lastServoMove < servoInterval) {
    return;
  }

  lastServoMove = now;

  if (currentMode == MODE_EASY) {
    targetServoX = CENTER_X;
    targetServoY = CENTER_Y;
  } else if (currentMode == MODE_MEDIUM) {
    targetServoX = random(85, 116);
    targetServoY = CENTER_Y;
  } else if (currentMode == MODE_HARD) {
    targetServoX = random(85, 116);
    targetServoY = random(135, 151);
  } else if (currentMode == MODE_CUSTOM) {
    if (customRandomX) {
      targetServoX = random(85, 116);
    }
    if (customRandomY) {
      targetServoY = random(135, 151);
    }
  }
}

void updateServoGlide() {
  if (estopActive) {
    return;
  }

  unsigned long now = millis();
  if (now - lastServoGlideTime < SERVO_GLIDE_INTERVAL_MS) {
    return;
  }
  lastServoGlideTime = now;

  int clampedTargetX = constrain(targetServoX, 85, 115);
  int clampedTargetY = constrain(targetServoY, 135, 150);

  int nextX = glideCurrentX;
  int nextY = glideCurrentY;

  if (nextX < clampedTargetX) {
    nextX = min(nextX + SERVO_GLIDE_STEP, clampedTargetX);
  } else if (nextX > clampedTargetX) {
    nextX = max(nextX - SERVO_GLIDE_STEP, clampedTargetX);
  }

  if (nextY < clampedTargetY) {
    nextY = min(nextY + SERVO_GLIDE_STEP, clampedTargetY);
  } else if (nextY > clampedTargetY) {
    nextY = max(nextY - SERVO_GLIDE_STEP, clampedTargetY);
  }

  if (nextX != glideCurrentX) {
    glideCurrentX = nextX;
    xServo.write(glideCurrentX);
  }

  if (nextY != glideCurrentY) {
    glideCurrentY = nextY;
    yServo.write(glideCurrentY);
  }
}

//KAYLA_SERVO_END

//KAYLA_MOTOR_START

// Set the desired PWM target without changing current PWM immediately
void setMotorTarget(int pwm) {
  targetPWM = constrain(pwm, 0, 255);
}

// Immediately set the PWM output to zero
// Used for emergency stopping
void stopMotorImmediate() {
  currentPWM = 0;
  targetPWM = 0;

  analogWrite(MOTOR_PWM_PIN, 0);
}

// Gradually adjust the actual PWM toward its target
void updateMotorPWM() {
  // E-STOP must override normal motor control
  if (estopActive) {
    stopMotorImmediate();
    return;
  }

  int effectiveTarget = (currentMode != MODE_STOP && !canActuateFromRadar()) ? 0 : targetPWM;

  unsigned long now = millis();

  if (now - lastRampTime >= RAMP_INTERVAL_MS) {
    lastRampTime = now;

    if (currentPWM < effectiveTarget) {
      currentPWM = min(currentPWM + RAMP_STEP, effectiveTarget);
    } else if (currentPWM > effectiveTarget) {
      currentPWM = max(currentPWM - RAMP_STEP, effectiveTarget);
    }

    analogWrite(MOTOR_PWM_PIN, currentPWM);
  }
}

//KAYLA_MOTOR_END

//KAYLA_SENSOR_START
// [DBG] Remove this block when tidying up
void dbgLogRadarFrame(int movDist, int statDist, int activeDist) {
  static unsigned long lastDbgMs = 0;
  unsigned long now = millis();
  if (now - lastDbgMs >= 400) {
    lastDbgMs = now;
    Serial.printf("[DBG][HLK] mov=%d stat=%d active=%d | present=%d hlkDet=%d allowRes=%d run=%d\n",
                  movDist, statDist, activeDist,
                  humanPresent, hlkDetected, esp1AllowResume, data_ku.isRunning);
  }
}

void updateHumanPresence() {
  unsigned long now = millis();

  if (!radarReady) {
    static unsigned long lastRadarRetryMs = 0;
    if (now - lastRadarRetryMs >= 2000) {
      lastRadarRetryMs = now;
      if (radar.begin()) {
        radarReady = true;
        Serial.println("HLK-LD2410C READY (late init).");
      }
    }
    return;
  }

  if (!radar.check()) return;

  int activeDist = 0;
  int movDist = 0;
  int statDist = 0;

  if (radar.movingTargetDetected()) {
    movDist = radar.movingTargetDistance();
    if (movDist >= HUMAN_MIN_DISTANCE && movDist <= HUMAN_MAX_DISTANCE) {
      activeDist = movDist;
    }
  }

  if (radar.stationaryTargetDetected()) {
    statDist = radar.stationaryTargetDistance();
    if (statDist >= HUMAN_MIN_DISTANCE && statDist <= HUMAN_MAX_DISTANCE) {
      if (activeDist == 0 || statDist < activeDist) {
        activeDist = statDist;
      }
    }
  }

  dbgLogRadarFrame(movDist, statDist, activeDist);

  bool validHit = (activeDist > 0);

  if (validHit) {
    outRangeSinceMs = 0;
    if (!humanPresent) {
      if (inRangeSinceMs == 0) inRangeSinceMs = now;
      if (now - inRangeSinceMs >= READY_DEBOUNCE_MS) {
        humanPresent = true;
        hlkDetected = true;
        inRangeSinceMs = 0;
        Serial.printf("[HLK] USER READY (%d cm)\n", activeDist);
        applyRadarPauseState(false);
        sendRadarStatusToESP1(true, activeDist);
      }
    } else if (!esp1AllowResume && data_ku.isRunning && !estopActive) {
      static unsigned long lastResyncMs = 0;
      hlkDetected = true;
      if (now - lastResyncMs >= 2000) {
        lastResyncMs = now;
        Serial.printf("[HLK] RE-SYNC READY (%d cm) while allowResume=0\n", activeDist);
        sendRadarStatusToESP1(true, activeDist);
      }
    }
  } else {
    inRangeSinceMs = 0;
    if (humanPresent) {
      if (outRangeSinceMs == 0) outRangeSinceMs = now;
      if (now - outRangeSinceMs >= IDLE_DEBOUNCE_MS) {
        humanPresent = false;
        outRangeSinceMs = 0;
        Serial.printf("[HLK] USER IDLE (%d cm)\n", activeDist);
        applyRadarPauseState(true);
        sendRadarStatusToESP1(false, 0);
      }
    }
  }
}

void setupRadar() {
  radarSerial.begin(
    LD2410_BAUD_RATE,
    SERIAL_8N1,
    RADAR_RX,
    RADAR_TX);

  Serial.println("HLK-LD2410C Boot up...");
  delay(300);

  radarReady = false;
  for (int attempt = 0; attempt < 3; attempt++) {
    if (radar.begin()) {
      radarReady = true;
      break;
    }
    delay(200);
  }

  if (radarReady) {
    Serial.println("HLK-LD2410C READY.");
  } else {
    Serial.println("HLK-LD2410C ERROR - Radar not detected (will retry in loop).");
  }
}
//KAYLA_SENSOR_END

//KAYLA_MODE_START

// Stop normal operation and return the mechanism to its default positions
void stopSystem() {
  currentMode = MODE_STOP;

  // Motor ramps down to zero through updateMotorPWM()
  setMotorTarget(0);

  setFeederBurst(false);

  stopperServo.write(STOPPER_CLOSED);
  stopperIsOpen = false;

  targetServoX = CENTER_X;
  targetServoY = CENTER_Y;

  Serial.println("Mode STOP. Motor ramping down.");
}


// Configure the machine according to the selected difficulty
void setMode(Difficulty mode, bool startRunning = true) {
  if (estopActive) {
    Serial.println("E-STOP active. Enter RESET first.");
    return;
  }

  if (mode == MODE_STOP) {
    stopSystem();
    return;
  }

  currentMode = mode;

  switch (mode) {
    case MODE_EASY:
      ballInterval = 3000;
      servoInterval = 2000;
      customRandomX = false;
      customRandomY = false;
      setMotorTarget(startRunning ? EASY_PWM : 0);
      break;

    case MODE_MEDIUM:
      ballInterval = 2000;
      servoInterval = 1500;
      customRandomX = true;
      customRandomY = false;
      setMotorTarget(startRunning ? MEDIUM_PWM : 0);
      break;

    case MODE_HARD:
      ballInterval = 1200;
      servoInterval = 1000;
      customRandomX = true;
      customRandomY = true;
      setMotorTarget(startRunning ? HARD_PWM : 0);
      break;

    case MODE_CUSTOM:
      customRandomX = data_ku.randomize;
      customRandomY = data_ku.randomize;
      if (data_ku.interval > 0) {
        ballInterval = (unsigned long)data_ku.interval * 1000UL;
      }
      if (data_ku.speed >= 0) {
        customTargetPWM = map(constrain(data_ku.speed, 10, 100), 0, 100, 0, 255);
      }
      setMotorTarget(startRunning ? customTargetPWM : 0);
      break;

    case MODE_STOP:
    default:
      setMotorTarget(0);
      break;
  }

  // Reset the stopper and servo positions when changing modes
  stopperServo.write(STOPPER_CLOSED);
  stopperIsOpen = false;

  if (mode == MODE_CUSTOM) {
    customServoX = constrain(data_ku.servoX, 85, 115);
    customServoY = constrain(data_ku.servoY, 135, 150);
    if (!customRandomX) targetServoX = customServoX;
    if (!customRandomY) targetServoY = customServoY;
  } else {
    targetServoX = CENTER_X;
    targetServoY = CENTER_Y;
  }

  // Restart the timing intervals for the selected mode
  unsigned long now = millis();
  lastBallTime = now;
  lastServoMove = now;

  if (startRunning) {
    triggerFeederCycle(now, true);
  }else{
    setFeederBurst(false);
  }

  Serial.println("Difficulty mode updated.");
}

//KAYLA_MODE_END

//KAYLA_EMERGENCY_START

// Control the relay used by the E-STOP circuit
void setRelay(bool enabled) {
  digitalWrite(ESTOP, enabled ? LOW : HIGH);
}


// Emergency stop: cut relay power and immediately set PWM to zero
void emergencyStop() {
  estopActive = true;

  setRelay(false);
  stopSystem();
  stopMotorImmediate();

  Serial.println("EMERGENCY STOP ACTIVATED.");
}


// Reset the E-STOP state without automatically restarting the machine
void resetEStop() {
  setRelay(true);
  estopActive = false;

  stopSystem();

  Serial.println("E-STOP reset.");
  Serial.println("Select EASY, MEDIUM, or HARD to start.");
}
//KAYLA_EMERGENCY_END

//KAYLA_SERIAL_START
// Read and process commands from the Serial Monitor
void handleCommands() {
  if (!Serial.available()) {
    return;
  }

  String command = Serial.readStringUntil('\n');
  command.trim();
  command.toUpperCase();

  // Emergency commands are processed before the E-STOP state check
  if (command == "ESTOP") {
    emergencyStop();
    return;
  }

  if (command == "RESET") {
    resetEStop();
    return;
  }

  if (estopActive) {
    Serial.println("E-STOP active. Enter RESET first.");
    return;
  }

  // -------------------- Difficulty commands --------------------
  if (command == "EASY") {
    setMode(MODE_EASY);
  } else if (command == "MEDIUM") {
    setMode(MODE_MEDIUM);
  } else if (command == "HARD") {
    setMode(MODE_HARD);
  } else if (command == "STOP") {
    stopSystem();
  }

  // -------------------- Custom mode command --------------------
  // Format:
  // CUSTOM <ball interval ms> <servo interval ms> <random X 0/1> <random Y 0/1>
  // Example: CUSTOM 2500 1500 1 0
  else if (command.startsWith("CUSTOM ")) {
    unsigned long newBallInterval;
    unsigned long newServoInterval;
    int randomX;
    int randomY;

    int parsed = sscanf(
      command.c_str(),
      "CUSTOM %lu %lu %d %d",
      &newBallInterval,
      &newServoInterval,
      &randomX,
      &randomY);

    if (parsed == 4 && newBallInterval >= 500 && newBallInterval <= 10000 && newServoInterval >= 300 && newServoInterval <= 10000 && (randomX == 0 || randomX == 1) && (randomY == 0 || randomY == 1)) {

      ballInterval = newBallInterval;
      servoInterval = newServoInterval;

      customRandomX = (randomX == 1);
      customRandomY = (randomY == 1);

      setMode(MODE_CUSTOM);

      Serial.print("Ball interval: ");
      Serial.print(ballInterval);
      Serial.println(" ms");

      Serial.print("Servo interval: ");
      Serial.print(servoInterval);
      Serial.println(" ms");

      Serial.print("Random X: ");
      Serial.println(customRandomX ? "ON" : "OFF");

      Serial.print("Random Y: ");
      Serial.println(customRandomY ? "ON" : "OFF");
    } else {
      Serial.println(
        "Format: CUSTOM <ball_ms> <servo_ms> <randomX 0/1> <randomY 0/1>");
      Serial.println("Ball interval: 500-10000 ms");
      Serial.println("Servo interval: 300-10000 ms");
    }
  }

  // -------------------- Manual servo testing --------------------
  else if (command.startsWith("S ")) {
    int angle = command.substring(2).toInt();
    stopperServo.write(constrain(angle, 0, 90));
  } else if (command.startsWith("X ")) {
    int angle = command.substring(2).toInt();
    xServo.write(constrain(angle, 0, 180));
  } else if (command.startsWith("Y ")) {
    int angle = command.substring(2).toInt();
    yServo.write(constrain(angle, 0, 180));
  }

  else {
    Serial.println(
      "Commands: EASY, MEDIUM, HARD, CUSTOM, STOP, ESTOP, RESET");
  }
}

//KAYLA_SERIAL_END

//KAYLA_ESPNOW_START

//1. Callback Kirim
void sendRadarStatusToESP1(bool inRange, int distCm) {
  SensorStatus pkt = {2, inRange, distCm};
  esp_now_send(macESP1, (uint8_t *)&pkt, sizeof(pkt));
}

bool canActuateFromRadar() {
  return hlkDetected && esp1AllowResume;
}

void applyRadarPauseState(bool paused) {
  if (paused) {
    hlkDetected = false;
    esp1AllowResume = false;
    setFeederBurst(false);
    stopperServo.write(STOPPER_CLOSED);
    stopperIsOpen = false;
  } else {
    // Player is in range again; remain paused until ESP1 finishes its 5s countdown
    hlkDetected = true;
    setFeederBurst(false);
    stopperServo.write(STOPPER_CLOSED);
    stopperIsOpen = false;
  }
}

// 2. Callback Penerimaan (ESP2)
void cb_terima(const esp_now_recv_info_t *info, const uint8_t *dataDiterima, int panjang) {
  if (panjang == sizeof(ResumePermission)) {
    ResumePermission cmd;
    memcpy(&cmd, dataDiterima, sizeof(cmd));
    if (cmd.msgType == 3) {
      Serial.printf("[DBG][ESP2] ResumePermission allow=%d (hlkDet=%d run=%d)\n",
                    cmd.allowResume, hlkDetected, data_ku.isRunning);
      esp1AllowResume = cmd.allowResume;
      if (esp1AllowResume && hlkDetected && !estopActive && currentMode != MODE_STOP && data_ku.isRunning) {
        unsigned long now = millis();
        lastBallTime = now;
        lastServoMove = now;
        triggerFeederCycle(now, false);
      } else if (!esp1AllowResume) {
        setFeederBurst(false);
        setMotorTarget(0);
        stopperServo.write(STOPPER_CLOSED);
        stopperIsOpen = false;
      }
    }
    return;
  }
  if (panjang != sizeof(data_ku)) {
    Serial.println("ESP2 [ERROR] - Ukuran data tidak cocok!");
    return;
  }

  memcpy(&data_ku, dataDiterima, sizeof(data_ku));

  if (data_ku.isEmergency) {
    if (!estopActive) {
      emergencyStop();
      hlkDetected = false;
      esp1AllowResume = false;
      Serial.println("\nESP2 - ESTOP Aktif");
    }
    return;
  } else {
    if (estopActive) {
      setRelay(true);
      estopActive = false;
      Serial.println("\nESP2 - RESET ESTOP");
    }
  }

  //Tangani Normal Start / Stop biasa
  Serial.println("----------------------------------------");
  Serial.print("ESP2 - Mode: ");
  Serial.print(data_ku.mode);
  Serial.print(" | State: ");
  Serial.println(data_ku.isRunning ? "RUNNING" : "STOPPED");
  Serial.println("----------------------------------------");

  Difficulty targetMode = MODE_STOP;
  if (strcmp(data_ku.mode, "easy") == 0 || strcmp(data_ku.mode, "beginner") == 0) {
    targetMode = MODE_EASY;
  } else if (strcmp(data_ku.mode, "medium") == 0 || strcmp(data_ku.mode, "intermediate") == 0) {
    targetMode = MODE_MEDIUM;
  } else if (strcmp(data_ku.mode, "hard") == 0 || strcmp(data_ku.mode, "advanced") == 0) {
    targetMode = MODE_HARD;
  } else if (strcmp(data_ku.mode, "custom") == 0) {
    targetMode = MODE_CUSTOM;
  }

  if (targetMode == MODE_CUSTOM) {
    customRandomX = data_ku.randomize;
    customRandomY = data_ku.randomize;
    applyCustomServoOrientation(data_ku);
  }

  if (!data_ku.isRunning) {
    if (targetMode != MODE_CUSTOM) {
      targetServoX = CENTER_X;
      targetServoY = CENTER_Y;
      setMode(MODE_STOP, false);
    } else {
      currentMode = MODE_CUSTOM;
      setMotorTarget(0);
      setFeederBurst(false);
      stopperServo.write(STOPPER_CLOSED);
      stopperIsOpen = false;
    }
    return;
  }
  
  setMode(targetMode, true);
}

//KAYLA_ESPNOW_END

//KAYLA_SETUP_START

void setup() {
  Serial.begin(115200);

  // -------------------- Wi-Fi / ESP-NOW initialization --------------------
  WiFi.mode(WIFI_STA);

  // Set ESP2 to Wi-Fi channel 6
  esp_wifi_set_channel(
    6,
    WIFI_SECOND_CHAN_NONE);

  Serial.print("ESP2 MAC: ");
  Serial.println(Network.macAddress());

  if (esp_now_init() != ESP_OK) {
    Serial.println("Gagal Inisialisasi ESP-NOW");
    return;
  }

  esp_now_register_recv_cb(cb_terima);

  // Configure ESP1 as the ESP-NOW peer
  memset(&peerInfo, 0, sizeof(peerInfo));

  memcpy(
    peerInfo.peer_addr,
    macESP1,
    6);

  peerInfo.channel = 6;
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Gagal Menambah Peer ESP1");
    return;
  }

  Serial.println("ESP-NOW ESP2 READY");

  // -------------------- HLK-LD2410C initialization --------------------
  setupRadar();


  // -------------------- Pin configuration --------------------
  pinMode(GBOX, OUTPUT);
  pinMode(GBOX_F, OUTPUT);
  pinMode(ESTOP, OUTPUT);
  pinMode(MOTOR_PWM_PIN, OUTPUT);

  // -------------------- Servo initialization --------------------
  stopperServo.attach(STOPPER_PIN, 500, 2400);
  xServo.attach(X_PIN);
  yServo.attach(Y_PIN);

  stopperServo.write(STOPPER_CLOSED);
  xServo.write(CENTER_X);
  yServo.write(CENTER_Y);

  //Machine do not start at ESTOP
  setRelay(true);
  ledcAttach(GBOX, GBOX_PWM_FREQ, GBOX_PWM_RES);
  ledcWrite(GBOX, 0);

  // -------------------- PWM initialization --------------------
  analogWriteFrequency(MOTOR_PWM_PIN, PWM_FREQ);
  analogWriteResolution(MOTOR_PWM_PIN, PWM_RESOLUTION);
  analogWrite(MOTOR_PWM_PIN, 0);

  randomSeed(esp_random());

  Serial.println("Ping Pong Launcher - ESP32-2");
  Serial.println("select EASY / MEDIUM / HARD / CUSTOM.");
}

//KAYLA_SETUP_END

//KAYLA_LOOP_START

void loop() {
  handleCommands();
  updateHumanPresence();
  updateMotorPWM();
  updateFeederAndStopper();
  updateOrientation();
  updateServoGlide();
}

//KAYLA_LOOP_END

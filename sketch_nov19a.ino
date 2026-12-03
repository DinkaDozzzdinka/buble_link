#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Adafruit_NeoPixel.h>
#include <ESP32Servo.h>
#include <atomic>
#include <cstring>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "Config.h"

static_assert(DEVICE_ID == 1 || DEVICE_ID == 2, "DEVICE_ID must be 1 or 2");
static_assert(sizeof(MQTT_GROUP) <= 48, "MQTT_GROUP is too long");
static_assert(LIGHT_BUTTON_PIN != BUBBLE_BUTTON_PIN, "Buttons need distinct GPIO pins");

constexpr unsigned long DEBOUNCE_MS = 30;
constexpr unsigned long LIGHT_MS = 3000;
constexpr unsigned long OPENING_MS = 4000;
constexpr unsigned long OPEN_SETTLE_MS = 100;
constexpr unsigned long MOTOR_MS = 3000;
constexpr unsigned long CLOSING_MS = 1500;
constexpr unsigned long SERVO_UPDATE_MS = 20;
constexpr unsigned long MQTT_RETRY_MS = 5000;
constexpr unsigned long SEND_MAX_AGE_MS = 1000;

constexpr uint8_t LIGHT_BUTTON = 1;
constexpr uint8_t BUBBLE_BUTTON = 2;
constexpr uint8_t BOTH_BUTTONS = LIGHT_BUTTON | BUBBLE_BUTTON;
constexpr char LIGHT_MESSAGE[] = "COLOR_CHANGE";
constexpr char BUBBLE_MESSAGE[] = "BUBBLES_START";

enum class Command : uint8_t { Light, Bubbles };
enum class Cycle { Idle, Opening, LidOpen, MotorRunning, Closing };

struct OutgoingCommand {
  Command command;
  unsigned long queuedAt;
};

void sendCommand(Command command);
void handleCommand(Command command, unsigned long now);

Adafruit_NeoPixel ring(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);
Servo lidServo;
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

QueueHandle_t incomingQueue = nullptr;
QueueHandle_t outgoingQueue = nullptr;
std::atomic<bool> mqttReady{false};

char receiveTopic[80];
char sendTopic[80];
char clientId[24];

uint8_t lastButtons = BOTH_BUTTONS;
uint8_t stableButtons = BOTH_BUTTONS;
unsigned long buttonsChangedAt = 0;

Cycle cycle = Cycle::Idle;
unsigned long stageStartedAt = 0;
unsigned long servoUpdatedAt = 0;
bool servoReady = false;

bool lightOn = false;
unsigned long lightStartedAt = 0;

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  if (strcmp(topic, receiveTopic) != 0) {
    return;
  }

  Command command;
  if (length == sizeof(LIGHT_MESSAGE) - 1 &&
      memcmp(payload, LIGHT_MESSAGE, length) == 0) {
    command = Command::Light;
  } else if (length == sizeof(BUBBLE_MESSAGE) - 1 &&
             memcmp(payload, BUBBLE_MESSAGE, length) == 0) {
    command = Command::Bubbles;
  } else {
    return;
  }

  if (xQueueSend(incomingQueue, &command, 0) != pdTRUE) {
    Serial.println("RX queue full");
  }
}

void networkTask(void*) {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    Serial.print("WIFI DISCONNECT REASON=");
    Serial.println(info.wifi_sta_disconnected.reason);
  },
  ARDUINO_EVENT_WIFI_STA_DISCONNECTED
  );
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setSocketTimeout(2);
  mqtt.setCallback(onMqttMessage);

  unsigned long lastAttemptAt = millis() - MQTT_RETRY_MS;

  for (;;) {
    if (WiFi.status() != WL_CONNECTED || !mqtt.connected()) {
      if (mqttReady.exchange(false)) {
        xQueueReset(outgoingQueue);
        Serial.println("MQTT OFFLINE");
      }

      if (WiFi.status() == WL_CONNECTED &&
          millis() - lastAttemptAt >= MQTT_RETRY_MS) {
        lastAttemptAt = millis();
        if (mqtt.connect(clientId) && mqtt.subscribe(receiveTopic)) {
          mqttReady.store(true);
          Serial.printf("MQTT READY device=%d RX=%s TX=%s\n",
                        DEVICE_ID, receiveTopic, sendTopic);
        } else {
          Serial.printf("MQTT CONNECT/SUBSCRIBE FAILED state=%d\n", mqtt.state());
          mqtt.disconnect();
        }
      }
    }

    if (mqttReady.load() && mqtt.loop()) {
      OutgoingCommand event;
      if (xQueueReceive(outgoingQueue, &event, 0) == pdTRUE &&
          millis() - event.queuedAt < SEND_MAX_AGE_MS) {
        const char* payload = event.command == Command::Light
            ? LIGHT_MESSAGE : BUBBLE_MESSAGE;
        Serial.printf("TX %s %s\n",
                      mqtt.publish(sendTopic, payload, false) ? "OK" : "FAILED",
                      payload);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void sendCommand(Command command) {
  if (!mqttReady.load()) {
    Serial.println("TX SKIPPED: wait for MQTT READY");
    return;
  }

  const OutgoingCommand event{command, millis()};
  if (xQueueSend(outgoingQueue, &event, 0) != pdTRUE) {
    Serial.println("TX queue full");
  }
}

uint8_t readButtonPress(unsigned long now) {
  const uint8_t reading =
      (digitalRead(LIGHT_BUTTON_PIN) == LOW ? LIGHT_BUTTON : 0) |
      (digitalRead(BUBBLE_BUTTON_PIN) == LOW ? BUBBLE_BUTTON : 0);

  if (reading != lastButtons) {
    lastButtons = reading;
    buttonsChangedAt = now;
  }

  if (reading == stableButtons || now - buttonsChangedAt < DEBOUNCE_MS) {
    return 0;
  }

  const uint8_t pressed = reading & ~stableButtons;
  stableButtons = reading;

  if (reading == BOTH_BUTTONS) {
    Serial.println("BOTH BUTTON INPUTS LOW");
    return 0;
  }

  return pressed;
}

bool updateLid(int from, int to, unsigned long durationMs, unsigned long now) {
  const unsigned long elapsed = now - stageStartedAt;
  if (elapsed >= durationMs) {
    lidServo.write(to);
    return true;
  }

  if (now - servoUpdatedAt >= SERVO_UPDATE_MS) {
    const float fraction = static_cast<float>(elapsed) / durationMs;
    const float progress = fraction * fraction * (3.0f - 2.0f * fraction);
    lidServo.write(from + static_cast<int>((to - from) * progress));
    servoUpdatedAt = now;
  }

  return false;
}

void handleCommand(Command command, unsigned long now) {
  if (command == Command::Light) {
    Serial.println("RX COLOR_CHANGE");
    ring.fill(ring.Color(0, 255, 0));
    ring.show();
    lightStartedAt = now;
    lightOn = true;
    return;
  }

  Serial.println("RX BUBBLES_START");
  if (cycle != Cycle::Idle || !servoReady) {
    Serial.println("BUBBLES SKIPPED: busy or servo PWM unavailable");
    return;
  }

  stageStartedAt = now;
  servoUpdatedAt = now;
  cycle = Cycle::Opening;
  Serial.println("SERVO OPEN");
}

void updateOutputs(unsigned long now) {
  if (lightOn && now - lightStartedAt >= LIGHT_MS) {
    ring.clear();
    ring.show();
    lightOn = false;
  }

  switch (cycle) {
    case Cycle::Idle:
      break;

    case Cycle::Opening:
      if (updateLid(CLOSED_POSITION, OPEN_POSITION, OPENING_MS, now)) {
        stageStartedAt = now;
        cycle = Cycle::LidOpen;
        Serial.println("SERVO OPEN DONE");
      }
      break;

    case Cycle::LidOpen:
      if (now - stageStartedAt >= OPEN_SETTLE_MS) {
        digitalWrite(MOTOR_PIN, HIGH);
        stageStartedAt = now;
        cycle = Cycle::MotorRunning;
        Serial.println("MOTOR ON");
      }
      break;

    case Cycle::MotorRunning:
      if (now - stageStartedAt >= MOTOR_MS) {
        digitalWrite(MOTOR_PIN, LOW);
        stageStartedAt = now;
        servoUpdatedAt = now;
        cycle = Cycle::Closing;
        Serial.println("MOTOR OFF; SERVO CLOSE");
      }
      break;

    case Cycle::Closing:
      if (updateLid(OPEN_POSITION, CLOSED_POSITION, CLOSING_MS, now)) {
        cycle = Cycle::Idle;
        Serial.println("SERVO CLOSE DONE");
      }
      break;
  }
}

void setup() {
  pinMode(MOTOR_PIN, OUTPUT);
  digitalWrite(MOTOR_PIN, LOW);
  pinMode(LIGHT_BUTTON_PIN, INPUT_PULLUP);
  pinMode(BUBBLE_BUTTON_PIN, INPUT_PULLUP);

  Serial.begin(115200);
  Serial.printf("BOOT BubbleLink device=%d\n", DEVICE_ID);

  ring.begin();
  ring.setBrightness(25);
  ring.clear();
  ring.show();

  lidServo.setPeriodHertz(50);
  lidServo.attach(SERVO_PIN, 1000, 2000);
  servoReady = lidServo.attached();
  if (servoReady) {
    lidServo.write(CLOSED_POSITION);
  } else {
    Serial.println("SERVO PWM SETUP FAILED");
  }

  if (WIFI_SSID[0] == '\0' || strcmp(WIFI_SSID, "YOUR_WIFI_2_4_GHZ") == 0) {
    Serial.println("CONFIG: set WIFI_SSID and WIFI_PASSWORD in Config.h");
    return;
  }

  incomingQueue = xQueueCreate(8, sizeof(Command));
  outgoingQueue = xQueueCreate(8, sizeof(OutgoingCommand));
  if (incomingQueue == nullptr || outgoingQueue == nullptr) {
    Serial.println("MQTT START FAILED: queue allocation");
    return;
  }

  snprintf(sendTopic, sizeof(sendTopic), "bubblelink/%s/dev%d_to_dev%d",
           MQTT_GROUP, DEVICE_ID, 3 - DEVICE_ID);
  snprintf(receiveTopic, sizeof(receiveTopic), "bubblelink/%s/dev%d_to_dev%d",
           MQTT_GROUP, 3 - DEVICE_ID, DEVICE_ID);
  snprintf(clientId, sizeof(clientId), "BL%d-%012llX", DEVICE_ID,
           static_cast<unsigned long long>(ESP.getEfuseMac()));

  // Wi-Fi/MQTT выполняются отдельно, чтобы сетевой таймаут не задержал мотор.
  if (xTaskCreate(networkTask, "BubbleLinkMQTT", 8192, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("MQTT START FAILED: network task");
  }
}

void loop() {
  const unsigned long now = millis();
  static unsigned long lastWifiLogAt = 0;
  if (now - lastWifiLogAt >= 3000) {
  lastWifiLogAt = now;
  Serial.print("WIFI STATUS=");
  Serial.println(static_cast<int>(WiFi.status()));
  }
  updateOutputs(now);

  const uint8_t press = readButtonPress(now);
  if (press == LIGHT_BUTTON) {
    sendCommand(Command::Light);
  } else if (press == BUBBLE_BUTTON) {
    sendCommand(Command::Bubbles);
  }

  if (Serial.available()) {
    const int key = Serial.read();
    if (key == '1') {
      sendCommand(Command::Light);
    } else if (key == '2') {
      sendCommand(Command::Bubbles);
    }
  }

  Command received;
  if (incomingQueue != nullptr && xQueueReceive(incomingQueue, &received, 0) == pdTRUE) {
    handleCommand(received, millis());
  }
}